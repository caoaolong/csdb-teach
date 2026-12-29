#define _POSIX_C_SOURCE 200809L /* fseeko 需要 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>

#include "btree.h"
#include "catalog.h"
#include "engine.h"
#include "lock.h"
#include "exec.h"
#include "page.h"
#include "pager.h"
#include "record.h"
#include "rowview.h"
#include "schema.h"
#include "stmt.h"
#include "txn.h"
#include "redo.h"

/* 打开库并按表名载入该表元数据（表块 → db_header_t 视图）并生成统一行视图描述符；
 * pager 绑定事务句柄。学生表与通用 schema 表在这里收敛成同一 row_desc_t。 */
static pager_t *open_table(const char *db_path, txn_t *txn, const char *table,
                           int writable, db_header_t *hdr, row_desc_t *desc)
{
    pager_t *pg = pager_open_txn(db_path, writable, txn);
    if (pg == NULL)
    {
        perror("打开数据文件失败");
        return NULL;
    }
    db_lib_t lib;
    if (db_lib_load(pg, &lib) != 0)
    {
        pg->close(pg);
        return NULL;
    }
    db_table_t tbl;
    int rc = db_table_lookup(pg, &lib, table, &tbl);
    if (rc != 0)
    {
        fprintf(stderr, rc == 1 ? "表不存在: %s\n" : "表目录损坏\n", table);
        pg->close(pg);
        return NULL;
    }
    memset(hdr, 0, sizeof(*hdr));
    *hdr = tbl.hdr;
    if (desc != NULL && row_desc_load(pg, hdr, desc) != 0)
    {
        fprintf(stderr, "表结构损坏或版本不支持: %s\n", table);
        pg->close(pg);
        return NULL;
    }
    return pg;
}

/* 自动提交 DML：调用方未提供事务时创建隐式事务，保证 undo / 页锁完整；
 * EXEC_END 统一提交或回滚隐式事务并返回原结果码。 */
#define EXEC_END(impl, code, ok)                                      \
    do                                                               \
    {                                                                \
        int _rc = (code);                                            \
        if ((impl) != NULL)                                          \
        {                                                            \
            if (ok)                                                  \
            {                                                        \
                if ((impl)->commit(impl) != 0)                       \
                {                                                    \
                    _rc = -2;                                        \
                }                                                    \
            }                                                        \
            else                                                     \
            {                                                        \
                (void)(impl)->rollback(impl);                        \
            }                                                        \
        }                                                            \
        return _rc;                                                  \
    } while (0)

/* 默认表名（语句未给 FROM 表名时使用） */
#define DEFAULT_TABLE "students"

static int resolve_where_conds(const row_desc_t *d, const stmt_t *st, stmt_cond_t *out,
                               char *err, size_t cap);
static int where_stmt_match(const stmt_t *st, const row_desc_t *d,
                            const unsigned char *row, const stmt_cond_t *resolved);
static int where_wexpr_match(const row_desc_t *d, const unsigned char *row,
                             const stmt_wexpr_t *nodes, int root,
                             const stmt_cond_t *conds);

static pager_t *open_db(const char *db_path, txn_t *txn, const stmt_t *st,
                        int writable, db_header_t *hdr, row_desc_t *desc)
{
    const char *table = (st != NULL && st->table[0] != '\0') ? st->table : DEFAULT_TABLE;
    return open_table(db_path, txn, table, writable, hdr, desc);
}

/* 点查定位：0 命中；1 未找到；-1 索引缺失/损坏 */
static int locate(pager_t *pg, const db_header_t *hdr, int64_t qid, row_loc_t *loc)
{
    int rc = btree_lookup(pg, hdr, qid, loc);
    if (rc == 1 && hdr->index_root == 0 && hdr->row_count > 0)
    {
        fprintf(stderr, "索引缺失（根页为空），请执行 index 子命令重建\n");
        return -1;
    }
    return rc;
}

/* 通用表没有 int 主键列 id 时，依赖主键的访问路径直接报错 */
static int require_pk(const row_desc_t *d)
{
    int pk = row_desc_pk_col(d);
    if (pk < 0)
    {
        fprintf(stderr, "表没有 int 类型的主键列 id\n");
    }
    return pk;
}

static int emit_row(const row_desc_t *d, const unsigned char *row, exec_row_cb cb, void *ctx)
{
    if (cb != NULL)
    {
        row_view_t rv;
        rv.desc = d;
        rv.row = row;
        return cb(&rv, ctx);
    }
    if (!d->is_schema)
    {
        db_print_row((const student_t *)(const void *)row);
        return 0;
    }
    char csv[16384];
    if (row_view_to_csv(d, row, csv, sizeof(csv)) != 0)
    {
        return -1;
    }
    printf("%s\n", csv);
    return 0;
}

/* ORDER BY 收集缓冲：原始行字节按 row_size 连续存放；比较统一走 row_view_cmp */
typedef struct
{
    unsigned char *v;
    size_t n;
    size_t cap;
    uint32_t row_size;
    row_desc_t desc; /* 拷贝一份：内层 exec 返回后其局部描述符已失效 */
    int has_desc;
} row_vec_t;

static int vec_collect(const row_view_t *rv, void *ctx)
{
    row_vec_t *vec = (row_vec_t *)ctx;
    if (!vec->has_desc)
    {
        vec->desc = *rv->desc;
        vec->has_desc = 1;
        vec->row_size = rv->desc->row_size;
    }
    if (vec->n >= vec->cap)
    {
        size_t ncap = vec->cap == 0 ? 64 : vec->cap * 2;
        unsigned char *g = (unsigned char *)realloc(vec->v, ncap * vec->row_size);
        if (g == NULL)
        {
            return -1;
        }
        vec->v = g;
        vec->cap = ncap;
    }
    memcpy(vec->v + vec->n * vec->row_size, rv->row, vec->row_size);
    vec->n++;
    return 0;
}

static const row_desc_t *g_sort_desc;
static const stmt_order_t *g_sort_order;
static int g_sort_norder;

static int cmp_row_bytes(const void *pa, const void *pb)
{
    for (int i = 0; i < g_sort_norder; i++)
    {
        int c = row_view_cmp(g_sort_desc, (const unsigned char *)pa, (const unsigned char *)pb,
                             g_sort_order[i].col);
        if (c != 0)
        {
            return g_sort_order[i].desc ? -c : c;
        }
    }
    return 0;
}

/* SQL LIKE：% 匹配任意长度（含空），_ 匹配一个 UTF-8 字符；其余按字符精确匹配 */
static size_t utf8_char_len(const char *s)
{
    unsigned char c = (unsigned char)*s;
    if (c < 0x80) return 1;
    if ((c >> 5) == 0x6) return 2;
    if ((c >> 4) == 0xE) return 3;
    if ((c >> 3) == 0x1E) return 4;
    return 1;
}

static int like_match(const char *s, const char *pat)
{
    if (*pat == '%')
    {
        while (pat[1] == '%')
        {
            pat++;
        }
        pat++;
        while (*s != '\0')
        {
            if (like_match(s, pat))
            {
                return 1;
            }
            s += utf8_char_len(s);
        }
        return like_match(s, pat); /* % 匹配空串 */
    }
    if (*pat == '_')
    {
        if (*s == '\0')
        {
            return 0;
        }
        return like_match(s + utf8_char_len(s), pat + 1);
    }
    if (*pat == '\0')
    {
        return *s == '\0';
    }
    size_t ls = utf8_char_len(s);
    size_t lp = utf8_char_len(pat);
    if (ls != lp || memcmp(s, pat, ls) != 0)
    {
        return 0;
    }
    return like_match(s + ls, pat + lp);
}

static int apply_filter_op(int cmp, filter_op_t op)
{
    switch (op)
    {
    case FILT_EQ: return cmp == 0;
    case FILT_NE: return cmp != 0;
    case FILT_GT: return cmp > 0;
    case FILT_GE: return cmp >= 0;
    case FILT_LT: return cmp < 0;
    case FILT_LE: return cmp <= 0;
    case FILT_LIKE: return 0; /* LIKE 在 pred_match_value 中单独处理 */
    case FILT_IN: return 0;   /* IN 在 pred_match_cond 中单独处理 */
    case FILT_IS_NULL: return 0;     /* IS NULL 在 pred_match_cond 中单独处理 */
    case FILT_IS_NOT_NULL: return 0; /* IS NOT NULL 在 pred_match_cond 中单独处理 */
    }
    return 0;
}

/* 通用谓词求值：按行视图列类型，整型比数值，文本比 strcmp；NULL 不匹配任何谓词 */
static int pred_match_value(const row_desc_t *d, const unsigned char *row, int idx,
                            filter_op_t op, int64_t ival, const char *sval)
{
    if (d == NULL || idx < 0 || idx >= d->ncols || row_view_is_null(d, row, idx))
    {
        return 0;
    }
    char buf[1100];
    if (op == FILT_LIKE)
    {
        if (row_view_get_text(d, row, idx, buf, sizeof(buf)) != 0)
        {
            return 0;
        }
        return like_match(buf, sval);
    }
    if (d->cols[idx].kind == ROW_COL_INT)
    {
        int64_t v = 0;
        if (row_view_get_int(d, row, idx, &v) != 0)
        {
            return 0;
        }
        int cmp = (v > ival) - (v < ival);
        return apply_filter_op(cmp, op);
    }
    if (d->cols[idx].kind == ROW_COL_DECIMAL)
    {
        double v = 0.0;
        if (row_view_get_decimal(d, row, idx, &v) != 0)
        {
            return 0;
        }
        char *end = NULL;
        double t = strtod(sval, &end);
        if (end == sval || *end != '\0')
        {
            return 0;
        }
        int cmp = (v > t) - (v < t);
        return apply_filter_op(cmp, op);
    }
    if (row_view_get_text(d, row, idx, buf, sizeof(buf)) != 0)
    {
        return 0;
    }
    int cmp = row_text_cmp(buf, sval);
    return apply_filter_op(cmp, op);
}

static int pred_match_cond(const row_desc_t *d, const unsigned char *row, const stmt_cond_t *c)
{
    if (c == NULL)
    {
        return 0;
    }
    if (c->rhs_is_col)
    {
        if (c->col < 0 || c->rhs_col < 0 ||
            row_view_is_null(d, row, c->col) || row_view_is_null(d, row, c->rhs_col))
        {
            return 0;
        }
        if (d->cols[c->col].kind == ROW_COL_INT && d->cols[c->rhs_col].kind == ROW_COL_INT)
        {
            int64_t a = 0, b = 0;
            if (row_view_get_int(d, row, c->col, &a) != 0 ||
                row_view_get_int(d, row, c->rhs_col, &b) != 0)
            {
                return 0;
            }
            int cmp = (a > b) - (a < b);
            return apply_filter_op(cmp, c->op);
        }
        char a[1100], b[1100];
        if (row_view_get_text(d, row, c->col, a, sizeof(a)) != 0 ||
            row_view_get_text(d, row, c->rhs_col, b, sizeof(b)) != 0)
        {
            return 0;
        }
        return apply_filter_op(row_text_cmp(a, b), c->op);
    }
    if (c->op == FILT_IS_NULL)
    {
        return c->col >= 0 && row_view_is_null(d, row, c->col);
    }
    if (c->op == FILT_IS_NOT_NULL)
    {
        return c->col >= 0 && !row_view_is_null(d, row, c->col);
    }
    if (c->op == FILT_IN)
    {
        if (c->col < 0 || row_view_is_null(d, row, c->col))
        {
            return 0;
        }
        for (int i = 0; i < c->in_n; i++)
        {
            if (d->cols[c->col].kind == ROW_COL_INT)
            {
                if (pred_match_value(d, row, c->col, FILT_EQ, c->in_num[i], c->in_vals[i]))
                {
                    return 1;
                }
            }
            else if (pred_match_value(d, row, c->col, FILT_EQ, 0, c->in_vals[i]))
            {
                return 1;
            }
        }
        return 0;
    }
    return pred_match_value(d, row, c->col, c->op, c->ival, c->sval);
}

static int filter_match(const row_desc_t *d, const unsigned char *row, const stmt_t *st)
{
    return pred_match_value(d, row, st->filter_col, st->filter_op, st->filter_int, st->filter_str);
}

/* 首条件求值（OR 全扫用）：过滤走谓词，区间走界，点查走等值（主键列） */
static int first_cond_match(const row_desc_t *d, const unsigned char *row, const stmt_t *st, int pk)
{
    if (st->is_filter)
    {
        return filter_match(d, row, st);
    }
    int64_t id = 0;
    if (row_view_get_int(d, row, pk, &id) != 0)
    {
        return 0;
    }
    if (st->is_range)
    {
        if (id < st->qid)
        {
            return 0;
        }
        if (st->has_hi && id > st->qid_hi)
        {
            return 0;
        }
        return 1;
    }
    return id == st->qid;
}

/* AND 第二谓词过滤转发：v7.0 第3步起第二谓词列名在回调拿到首行描述符后解析一次 */
typedef struct
{
    exec_row_cb cb;
    void *ctx;
    const stmt_pred_t *pred;
    stmt_pred_t rp;
    int resolved;
    int bad;
} pred_ctx_t;

static int pred_collect(const row_view_t *rv, void *ctx)
{
    pred_ctx_t *c = (pred_ctx_t *)ctx;
    if (!c->resolved)
    {
        char err[192];
        if (stmt_resolve_pred(rv->desc, c->pred, &c->rp, err, sizeof(err)) != 0)
        {
            fprintf(stderr, "%s\n", err);
            c->bad = 1;
            return -1;
        }
        c->resolved = 1;
    }
    if (!pred_match_value(rv->desc, rv->row, c->rp.col, c->rp.op, c->rp.ival, c->rp.sval))
    {
        return 0;
    }
    return emit_row(rv->desc, rv->row, c->cb, c->ctx);
}

static double elapsed_ms(const struct timespec *t0)
{
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (t1.tv_sec - t0->tv_sec) * 1000.0 + (t1.tv_nsec - t0->tv_nsec) / 1e6;
}

int exec_query(const char *db_path, txn_t *txn, const stmt_t *st, struct timespec t0)
{
    return exec_query_cb(db_path, txn, st, t0, NULL, NULL);
}

int exec_scan(const char *db_path, txn_t *txn, const stmt_t *st, struct timespec t0)
{
    return exec_scan_cb(db_path, txn, st, t0, NULL, NULL);
}

static const char *join_qual_name(const stmt_t *st, int idx)
{
    if (idx <= 0)
    {
        return (st->table_alias[0] != '\0') ? st->table_alias : st->table;
    }
    int j = idx - 1;
    return (st->join_alias[j][0] != '\0') ? st->join_alias[j] : st->join_table[j];
}

typedef struct
{
    const char *db_path;
    txn_t *txn;
    const stmt_t *st;
    stmt_t rs;
    stmt_cond_t wconds[STMT_MAX_CONDS];
    pager_t *pg[STMT_MAX_JOINS + 1];
    db_header_t hdr[STMT_MAX_JOINS + 1];
    row_desc_t tdesc[STMT_MAX_JOINS + 1];
    row_desc_t jdesc;
    int col0[STMT_MAX_JOINS + 1];
    unsigned char *jrow;
    exec_row_cb cb;
    void *ctx;
    uint64_t matched;
    uint64_t emitted;
    int rc;
} join_ctx_t;

static int join_where_ok(join_ctx_t *jc, const unsigned char *row)
{
    const stmt_t *st = &jc->rs;
    if (st->where_root >= 0)
    {
        return where_stmt_match(st, &jc->jdesc, row, jc->wconds);
    }
    if (st->is_filter)
    {
        return filter_match(&jc->jdesc, row, st);
    }
    if (st->has_where)
    {
        int pk = row_desc_col_index(&jc->jdesc, "id");
        int64_t id = 0;
        if (pk < 0 || row_view_get_int(&jc->jdesc, row, pk, &id) != 0)
        {
            return 0;
        }
        if (st->is_range)
        {
            if (id < st->qid)
            {
                return 0;
            }
            if (st->has_hi && id > st->qid_hi)
            {
                return 0;
            }
            return 1;
        }
        return id == st->qid;
    }
    return 1;
}

static int join_emit_if_ok(join_ctx_t *jc)
{
    if (!join_where_ok(jc, jc->jrow))
    {
        return 0;
    }
    jc->matched++;
    if (jc->st->offset > 0 && jc->matched <= (uint64_t)jc->st->offset)
    {
        return 0;
    }
    if (jc->st->limit > 0 && jc->emitted >= (uint64_t)jc->st->limit)
    {
        return 1;
    }
    if (emit_row(&jc->jdesc, jc->jrow, jc->cb, jc->ctx) != 0)
    {
        jc->rc = -2;
        return -1;
    }
    jc->emitted++;
    if (jc->st->limit > 0 && jc->emitted >= (uint64_t)jc->st->limit)
    {
        return 1;
    }
    return 0;
}

static int join_on_match(join_ctx_t *jc, int join_i, int prefix_cols)
{
    row_desc_t part = jc->jdesc;
    part.ncols = prefix_cols;
    stmt_cond_t resolved[STMT_MAX_CONDS];
    memset(resolved, 0, sizeof(resolved));
    stmt_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.nconds = jc->st->on_nconds;
    memcpy(tmp.conds, jc->st->on_conds, sizeof(tmp.conds));
    char err[192];
    if (resolve_where_conds(&part, &tmp, resolved, err, sizeof(err)) != 0)
    {
        fprintf(stderr, "%s\n", err);
        jc->rc = -1;
        return -1;
    }
    int root = jc->st->join_on_root[join_i];
    if (root < 0)
    {
        return 1;
    }
    return where_wexpr_match(&jc->jdesc, jc->jrow, jc->st->on_wexpr, root, resolved);
}

static int join_walk(join_ctx_t *jc, int join_i);

static int join_scan_right(join_ctx_t *jc, int join_i)
{
    int ti = join_i + 1;
    pager_t *pg = jc->pg[ti];
    db_header_t *hdr = &jc->hdr[ti];
    uint32_t page = hdr->data_first;
    int matched = 0;
    while (page != 0)
    {
        unsigned char *p = NULL;
        if (pg->get(pg, page, &p) != 0)
        {
            jc->rc = -2;
            return -1;
        }
        page_hdr_t *h = page_hdr(p);
        uint32_t next = h->next_page;
        for (uint32_t s = 0; s < h->n_slots; s++)
        {
            const unsigned char *row = p + page_slot_off(s, hdr->row_size);
            if (!row_view_alive(&jc->tdesc[ti], row))
            {
                continue;
            }
            if (pg->lock_row(pg, page, (uint16_t)s, LOCK_SHARED) != 0)
            {
                jc->rc = -1;
                return -1;
            }
            if (row_join_put(&jc->jdesc, jc->jrow, jc->col0[ti], &jc->tdesc[ti], row, 0) != 0)
            {
                jc->rc = -2;
                return -1;
            }
            int prefix = jc->col0[ti] + jc->tdesc[ti].ncols;
            int on = join_on_match(jc, join_i, prefix);
            if (on < 0)
            {
                return -1;
            }
            if (!on)
            {
                continue;
            }
            matched = 1;
            int wr = join_walk(jc, join_i + 1);
            if (wr != 0)
            {
                return wr;
            }
        }
        page = next;
    }
    if (!matched && jc->st->join_left[join_i])
    {
        if (row_join_put(&jc->jdesc, jc->jrow, jc->col0[ti], &jc->tdesc[ti], NULL, 1) != 0)
        {
            jc->rc = -2;
            return -1;
        }
        return join_walk(jc, join_i + 1);
    }
    return 0;
}

static int join_walk(join_ctx_t *jc, int join_i)
{
    if (join_i >= jc->st->njoins)
    {
        return join_emit_if_ok(jc);
    }
    return join_scan_right(jc, join_i);
}

static int exec_join_cb(const char *db_path, txn_t *txn, const stmt_t *st, struct timespec t0,
                        exec_row_cb cb, void *ctx)
{
    join_ctx_t jc;
    memset(&jc, 0, sizeof(jc));
    jc.db_path = db_path;
    jc.txn = txn;
    jc.st = st;
    jc.cb = cb;
    jc.ctx = ctx;
    jc.rs = *st;

    const char *tname = (st->table[0] != '\0') ? st->table : DEFAULT_TABLE;
    jc.pg[0] = open_table(db_path, txn, tname, 0, &jc.hdr[0], &jc.tdesc[0]);
    if (jc.pg[0] == NULL)
    {
        return -2;
    }
    if (row_desc_join_begin(&jc.jdesc, &jc.tdesc[0], join_qual_name(st, 0)) != 0)
    {
        jc.pg[0]->close(jc.pg[0]);
        fprintf(stderr, "JOIN 列数超过上限\n");
        return -1;
    }
    jc.col0[0] = 0;
    for (int i = 0; i < st->njoins; i++)
    {
        jc.col0[i + 1] = jc.jdesc.ncols;
        jc.pg[i + 1] = open_table(db_path, txn, st->join_table[i], 0, &jc.hdr[i + 1], &jc.tdesc[i + 1]);
        if (jc.pg[i + 1] == NULL)
        {
            for (int k = 0; k <= i; k++)
            {
                if (jc.pg[k] != NULL)
                {
                    jc.pg[k]->close(jc.pg[k]);
                }
            }
            return -2;
        }
        if (row_desc_join_add(&jc.jdesc, &jc.tdesc[i + 1], join_qual_name(st, i + 1)) != 0)
        {
            for (int k = 0; k <= i + 1; k++)
            {
                jc.pg[k]->close(jc.pg[k]);
            }
            fprintf(stderr, "JOIN 列数超过上限\n");
            return -1;
        }
    }
    jc.jrow = (unsigned char *)calloc(1, jc.jdesc.row_size ? jc.jdesc.row_size : 1);
    if (jc.jrow == NULL)
    {
        for (int k = 0; k <= st->njoins; k++)
        {
            jc.pg[k]->close(jc.pg[k]);
        }
        return -2;
    }
    char rerr[192];
    if (stmt_resolve(&jc.rs, &jc.jdesc, rerr, sizeof(rerr)) != 0)
    {
        fprintf(stderr, "%s\n", rerr);
        jc.rc = -1;
        goto done;
    }
    if (jc.rs.where_root >= 0 &&
        resolve_where_conds(&jc.jdesc, &jc.rs, jc.wconds, rerr, sizeof(rerr)) != 0)
    {
        fprintf(stderr, "%s\n", rerr);
        jc.rc = -1;
        goto done;
    }

    uint32_t page = jc.hdr[0].data_first;
    while (page != 0 && jc.rc == 0)
    {
        unsigned char *p = NULL;
        if (jc.pg[0]->get(jc.pg[0], page, &p) != 0)
        {
            jc.rc = -2;
            break;
        }
        page_hdr_t *h = page_hdr(p);
        uint32_t next = h->next_page;
        for (uint32_t s = 0; s < h->n_slots; s++)
        {
            const unsigned char *row = p + page_slot_off(s, jc.hdr[0].row_size);
            if (!row_view_alive(&jc.tdesc[0], row))
            {
                continue;
            }
            if (jc.pg[0]->lock_row(jc.pg[0], page, (uint16_t)s, LOCK_SHARED) != 0)
            {
                jc.rc = -1;
                break;
            }
            memset(jc.jrow, 0, jc.jdesc.row_size);
            if (row_join_put(&jc.jdesc, jc.jrow, 0, &jc.tdesc[0], row, 0) != 0)
            {
                jc.rc = -2;
                break;
            }
            int wr = join_walk(&jc, 0);
            if (wr < 0)
            {
                break;
            }
            if (wr > 0)
            {
                page = 0;
                break;
            }
        }
        if (page == 0)
        {
            break;
        }
        page = next;
    }
    fprintf(stderr, "查询用时: %.3f ms (JOIN 扫描 %llu 行)\n", elapsed_ms(&t0),
            (unsigned long long)jc.emitted);
done:
    free(jc.jrow);
    for (int k = 0; k <= st->njoins; k++)
    {
        if (jc.pg[k] != NULL)
        {
            jc.pg[k]->close(jc.pg[k]);
        }
    }
    return jc.rc;
}

int exec_query_cb(const char *db_path, txn_t *txn, const stmt_t *st, struct timespec t0,
                  exec_row_cb cb, void *ctx)
{
    /* ORDER BY（非点查）：先全收集再排序限量（统一行视图按行宽拷贝原始行） */
    if (st->has_order && !(st->has_where && !st->is_range && !st->is_filter && !st->has_pred2))
    {
        row_vec_t vec;
        memset(&vec, 0, sizeof(vec));
        stmt_t inner = *st;
        inner.has_order = 0;
        inner.norder = 0;
        inner.limit = 0;
        inner.offset = 0;
        int rc = exec_query_cb(db_path, txn, &inner, t0, vec_collect, &vec);
        if (rc == 0 && vec.n > 0)
        {
            /* 收集到的行带有描述符：按目标表 schema 解析 ORDER BY 列名（支持多列、每列独立 ASC/DESC） */
            stmt_t rs = *st;
            char rerr[192];
            if (stmt_resolve(&rs, &vec.desc, rerr, sizeof(rerr)) != 0)
            {
                fprintf(stderr, "%s\n", rerr);
                free(vec.v);
                return -1;
            }
            g_sort_desc = &vec.desc;
            g_sort_order = rs.order;
            g_sort_norder = rs.norder;
            if (vec.n > 1)
            {
                qsort(vec.v, vec.n, vec.row_size, cmp_row_bytes);
            }
            uint64_t n = vec.n;
            uint64_t start = (st->offset > 0) ? (uint64_t)st->offset : 0;
            if (start > n)
            {
                start = n;
            }
            uint64_t end = n;
            if (st->limit > 0 && end > start + (uint64_t)st->limit)
            {
                end = start + (uint64_t)st->limit;
            }
            for (uint64_t i = start; i < end; i++)
            {
                if (emit_row(&vec.desc, vec.v + (size_t)i * vec.row_size, cb, ctx) != 0)
                {
                    rc = -2;
                    break;
                }
            }
        }
        free(vec.v);
        return rc;
    }
    /* OR 复合：无索引候选路径，全表双谓词求值 */
    if (st->has_pred2 && st->or_flag)
    {
        return exec_scan_all_cb(db_path, txn, st, t0, cb, ctx);
    }
    /* AND 复合：基础路径出候选行，再过第二谓词 */
    if (st->has_pred2)
    {
        stmt_t base = *st;
        base.has_pred2 = 0;
        pred_ctx_t pc;
        pc.cb = cb;
        pc.ctx = ctx;
        pc.pred = &st->pred2;
        pc.resolved = 0;
        pc.bad = 0;
        int rc = exec_query_cb(db_path, txn, &base, t0, pred_collect, &pc);
        return (pc.bad || rc < 0) ? -1 : ((rc == 1) ? 0 : rc);
    }
    if (st->njoins > 0)
    {
        return exec_join_cb(db_path, txn, st, t0, cb, ctx);
    }
    if (!st->has_where)
    {
        return exec_scan_all_cb(db_path, txn, st, t0, cb, ctx);
    }
    if (st->is_range)
    {
        return exec_range_cb(db_path, txn, st, t0, cb, ctx);
    }
    if (st->is_filter)
    {
        return exec_scan_all_cb(db_path, txn, st, t0, cb, ctx);
    }

    db_header_t hdr;
    row_desc_t desc;
    pager_t *pg = open_db(db_path, txn, st, 0, &hdr, &desc);
    if (pg == NULL)
    {
        return -2;
    }
    int pk = require_pk(&desc);
    if (pk < 0)
    {
        pg->close(pg);
        return -1;
    }
    row_loc_t loc;
    int rc = locate(pg, &hdr, st->qid, &loc);
    if (rc == 1)
    {
        pg->close(pg);
        fprintf(stderr, "查询用时: %.3f ms (索引未命中)\n", elapsed_ms(&t0));
        fprintf(stderr, "未找到 ID 为 %lld 的行\n", (long long)st->qid);
        return 1;
    }
    if (rc < 0)
    {
        pg->close(pg);
        return -1;
    }

    /* 读取前持行 S 锁：挡住其他事务对同一行的未提交写（防脏读） */
    if (pg->lock_row(pg, loc.page, loc.slot, LOCK_SHARED) != 0)
    {
        pg->close(pg);
        return -1;
    }
    unsigned char rec[PAGE_BODY_SIZE];
    if (hdr.row_size > sizeof(rec))
    {
        pg->close(pg);
        return -2;
    }
    long long off = db_slot_to_off(loc.page, loc.slot, hdr.row_size);
    if (off < 0 || pg->read(pg, off, rec, hdr.row_size) != 0)
    {
        pg->close(pg);
        return -2;
    }
    int64_t got = 0;
    if (row_view_get_int(&desc, rec, pk, &got) != 0 || got != st->qid)
    {
        /* 索引与数据不一致：回退全表扫描 */
        pg->close(pg);
        fprintf(stderr, "索引与数据不一致，回退全表扫描，请重建索引\n");
        return exec_scan_cb(db_path, txn, st, t0, cb, ctx);
    }
    int erc = emit_row(&desc, rec, cb, ctx);
    pg->close(pg);
    fprintf(stderr, "查询用时: %.3f ms (B+ 树 %u 层, 叶页 %u 槽 %u)\n",
            elapsed_ms(&t0), hdr.index_height, loc.page, (unsigned)loc.slot);
    return (erc != 0) ? -2 : 0;
}

int exec_scan_cb(const char *db_path, txn_t *txn, const stmt_t *st, struct timespec t0,
                 exec_row_cb cb, void *ctx)
{
    db_header_t hdr;
    row_desc_t desc;
    pager_t *pg = open_db(db_path, txn, st, 0, &hdr, &desc);
    if (pg == NULL)
    {
        return -2;
    }
    int pk = require_pk(&desc);
    if (pk < 0)
    {
        pg->close(pg);
        return -1;
    }
    uint32_t page = hdr.data_first;
    int found = 0;
    while (page != 0 && !found)
    {
        unsigned char *p = NULL;
        if (pg->get(pg, page, &p) != 0)
        {
            pg->close(pg);
            return -2;
        }
        page_hdr_t *h = page_hdr(p);
        uint32_t next = h->next_page;
        for (uint32_t s = 0; s < h->n_slots; s++)
        {
            const unsigned char *row = p + page_slot_off(s, hdr.row_size);
            if (!row_view_alive(&desc, row))
            {
                continue;
            }
            int64_t id = 0;
            if (row_view_get_int(&desc, row, pk, &id) != 0)
            {
                continue;
            }
            if (id == st->qid)
            {
                if (pg->lock_row(pg, page, (uint16_t)s, LOCK_SHARED) != 0)
                {
                    pg->close(pg);
                    return -1;
                }
                int erc = emit_row(&desc, row, cb, ctx);
                pg->close(pg);
                if (erc != 0)
                {
                    return -2;
                }
                found = 1;
                break;
            }
        }
        if (found)
        {
            break;
        }
        page = next;
    }
    if (!found)
    {
        pg->close(pg);
    }
    fprintf(stderr, "查询用时: %.3f ms (定长扫描)\n", elapsed_ms(&t0));
    if (!found)
    {
        fprintf(stderr, "未找到 ID 为 %lld 的行\n", (long long)st->qid);
        return 1;
    }
    return 0;
}

int exec_scan_all_cb(const char *db_path, txn_t *txn, const stmt_t *st, struct timespec t0,
                     exec_row_cb cb, void *ctx)
{
    db_header_t hdr;
    row_desc_t desc;
    pager_t *pg = open_db(db_path, txn, st, 0, &hdr, &desc);
    if (pg == NULL)
    {
        return -2;
    }
    int pk = row_desc_pk_col(&desc);
    /* 仅 OR 全扫的首条件需要用主键列判等/区间；普通全扫描与过滤扫描不依赖主键 */
    if ((st->has_pred2 && st->or_flag) && pk < 0)
    {
        require_pk(&desc);
        pg->close(pg);
        return -1;
    }
    /* v7.0 第3步：过滤列/第二谓词列名按目标表 schema 解析 */
    stmt_t rs = *st;
    char rerr[192];
    if (stmt_resolve(&rs, &desc, rerr, sizeof(rerr)) != 0)
    {
        fprintf(stderr, "%s\n", rerr);
        pg->close(pg);
        return -1;
    }
    stmt_cond_t wconds[STMT_MAX_CONDS];
    memset(wconds, 0, sizeof(wconds));
    if (rs.where_root >= 0 &&
        resolve_where_conds(&desc, &rs, wconds, rerr, sizeof(rerr)) != 0)
    {
        fprintf(stderr, "%s\n", rerr);
        pg->close(pg);
        return -1;
    }
    const stmt_t *sst = &rs;
    uint32_t page = hdr.data_first;
    uint64_t matched = 0;
    uint64_t emitted = 0;
    int rc = 0;
    while (page != 0)
    {
        unsigned char *p = NULL;
        if (pg->get(pg, page, &p) != 0)
        {
            pg->close(pg);
            return -2;
        }
        page_hdr_t *h = page_hdr(p);
        uint32_t next = h->next_page;
        for (uint32_t s = 0; s < h->n_slots; s++)
        {
            if (sst->limit > 0 && emitted >= (uint64_t)sst->limit)
            {
                break;
            }
            const unsigned char *row = p + page_slot_off(s, hdr.row_size);
            if (!row_view_alive(&desc, row))
            {
                continue;
            }
            if (pg->lock_row(pg, page, (uint16_t)s, LOCK_SHARED) != 0)
            {
                pg->close(pg);
                return -1;
            }
            if (sst->has_pred2 && sst->or_flag)
            {
                if (!first_cond_match(&desc, row, sst, pk) &&
                    !pred_match_value(&desc, row, sst->pred2.col, sst->pred2.op,
                                      sst->pred2.ival, sst->pred2.sval))
                {
                    continue;
                }
            }
            else if (sst->where_root >= 0)
            {
                if (!where_stmt_match(sst, &desc, row, wconds))
                {
                    continue;
                }
            }
            else if (sst->is_filter && !filter_match(&desc, row, sst))
            {
                continue;
            }
            matched++;
            if (sst->offset > 0 && matched <= (uint64_t)sst->offset)
            {
                continue;
            }
            rc = emit_row(&desc, row, cb, ctx);
            if (rc != 0)
            {
                pg->close(pg);
                return -2;
            }
            emitted++;
        }
        if (sst->limit > 0 && emitted >= (uint64_t)sst->limit)
        {
            break;
        }
        page = next;
    }
    pg->close(pg);
    if (sst->is_filter)
    {
        fprintf(stderr, "查询用时: %.3f ms (过滤扫描 %llu 行)\n", elapsed_ms(&t0),
                (unsigned long long)emitted);
    }
    else
    {
        fprintf(stderr, "查询用时: %.3f ms (全表扫描 %llu 行)\n", elapsed_ms(&t0),
                (unsigned long long)emitted);
    }
    return 0;
}

int exec_range_cb(const char *db_path, txn_t *txn, const stmt_t *st, struct timespec t0,
                  exec_row_cb cb, void *ctx)
{
    db_header_t hdr;
    row_desc_t desc;
    pager_t *pg = open_db(db_path, txn, st, 0, &hdr, &desc);
    if (pg == NULL)
    {
        return -2;
    }
    int pk = require_pk(&desc);
    if (pk < 0)
    {
        pg->close(pg);
        return -1;
    }
    uint64_t emitted = 0;
    uint64_t seen = 0;
    int rc = 0;
    if (!st->has_hi || st->qid_hi >= st->qid)
    {
        uint32_t leaf = 0, idx = 0;
        int src = btree_seek(pg, &hdr, st->qid, &leaf, &idx);
        if (src < 0)
        {
            rc = -1;
        }
        else if (src == 0)
        {
            uint32_t page = leaf;
            int stop = 0;
            while (page != 0 && !stop && rc == 0)
            {
                unsigned char *p = NULL;
                if (pg->get(pg, page, &p) != 0)
                {
                    rc = -2;
                    break;
                }
                page_hdr_t *h = page_hdr(p);
                if (h->page_no != page || h->page_type != PT_IDX_LEAF)
                {
                    fprintf(stderr, "索引页损坏，请重建\n");
                    rc = -1;
                    break;
                }
                uint32_t next = h->next_page;
                uint32_t n = h->n_slots;
                if (n > IDX_REC_CAP)
                {
                    fprintf(stderr, "索引页损坏，请重建\n");
                    rc = -1;
                    break;
                }
                /* 先整页拷出条目：读行可能驱逐叶页缓存帧 */
                idx_rec_t recs[IDX_REC_CAP];
                uint32_t start = idx;
                if (n > 0)
                {
                    memcpy(recs, p + PAGE_BODY_OFF, (size_t)n * sizeof(recs[0]));
                }
                for (uint32_t s = start; s < n; s++)
                {
                    idx_rec_t rec = recs[s];
                    if (st->has_hi && rec.key > st->qid_hi)
                    {
                        stop = 1;
                        break;
                    }
                    if (st->limit > 0 && emitted >= (uint64_t)st->limit)
                    {
                        stop = 1;
                        break;
                    }
                    if (pg->lock_row(pg, rec.page, rec.slot, LOCK_SHARED) != 0)
                    {
                        rc = -1;
                        break;
                    }
                    long long off = db_slot_to_off(rec.page, rec.slot, hdr.row_size);
                    unsigned char rec_row[PAGE_BODY_SIZE];
                    if (off < 0 || hdr.row_size > sizeof(rec_row) ||
                        pg->read(pg, off, rec_row, hdr.row_size) != 0)
                    {
                        rc = -2;
                        break;
                    }
                    int64_t got = 0;
                    if (row_view_get_int(&desc, rec_row, pk, &got) != 0 || got != rec.key)
                    {
                        fprintf(stderr, "索引与数据不一致，请重建索引\n");
                        rc = -1;
                        break;
                    }
                    seen++;
                    if (st->offset > 0 && seen <= (uint64_t)st->offset)
                    {
                        continue;
                    }
                    if (emit_row(&desc, rec_row, cb, ctx) != 0)
                    {
                        rc = -2;
                        break;
                    }
                    emitted++;
                }
                idx = 0;
                page = next;
            }
        }
    }
    pg->close(pg);
    if (rc == 0)
    {
        fprintf(stderr, "查询用时: %.3f ms (范围扫描 %llu 行)\n", elapsed_ms(&t0),
                (unsigned long long)emitted);
    }
    return rc;
}


/* ---------- 聚合 / GROUP BY / HAVING ---------- */

typedef struct
{
    int func;        /* agg_func_t */
    int col;         /* 列下标；-1 = COUNT(*) */
    int kind;        /* row_col_kind_t；-1 表示无列（COUNT(*)） */
    uint64_t n;      /* 累计行数（COUNT / AVG 分母） */
    int64_t sum;     /* SUM/AVG 整数和（INT 列） */
    double dsum;     /* SUM/AVG 小数和（DECIMAL 列） */
    int has_mm;      /* MIN/MAX 是否已有值 */
    int64_t imin, imax; /* INT 列 MIN/MAX */
    double dmin, dmax;  /* DECIMAL 列 MIN/MAX（数值比较） */
    char smin[1100], smax[1100]; /* 文本列 MIN/MAX；DECIMAL 存原始文本用于输出 */
} agg_acc_t;

#define AGG_MAX_METRICS (STMT_MAX_COLS + 1) /* SELECT 最多 16 项 + HAVING 额外一项 */

typedef struct
{
    agg_acc_t a[AGG_MAX_METRICS];
    int n;
    int having_idx; /* HAVING 左值对应的指标下标；-1 表示无 HAVING */
} agg_ctx_t;

static int agg_col_kind(const row_desc_t *d, int col)
{
    if (d == NULL || col < 0 || col >= d->ncols)
    {
        return -1;
    }
    return d->cols[col].kind;
}

static int agg_col_is_int(const row_desc_t *d, int col)
{
    return agg_col_kind(d, col) == ROW_COL_INT;
}

static int agg_col_is_num(const row_desc_t *d, int col)
{
    int k = agg_col_kind(d, col);
    return k == ROW_COL_INT || k == ROW_COL_DECIMAL;
}

static double agg_dec_field(const row_desc_t *d, const unsigned char *row, int col)
{
    double v = 0.0;
    if (row_view_get_decimal(d, row, col, &v) != 0)
    {
        return 0.0;
    }
    return v;
}

static int64_t agg_int_field(const row_desc_t *d, const unsigned char *row, int col)
{
    int64_t v = 0;
    if (row_view_get_int(d, row, col, &v) != 0)
    {
        return 0;
    }
    return v;
}

static int agg_same_metric(const agg_acc_t *a, int func, int col)
{
    return a->func == func && a->col == col;
}

/* 取一个指标：优先复用 SELECT 中同函数同参数的累加器，否则追加（给 HAVING） */
static int agg_metric(agg_ctx_t *c, const row_desc_t *d, int func, int col)
{
    for (int i = 0; i < c->n; i++)
    {
        if (agg_same_metric(&c->a[i], func, col))
        {
            return i;
        }
    }
    if (c->n >= AGG_MAX_METRICS)
    {
        return -1;
    }
    int i = c->n++;
    memset(&c->a[i], 0, sizeof(c->a[i]));
    c->a[i].func = func;
    c->a[i].col = col;
    c->a[i].kind = (col >= 0) ? agg_col_kind(d, col) : -1;
    return i;
}

/* 累加一行（行视图）：NULL 值不参与 COUNT(col)/SUM/AVG/MIN/MAX；COUNT(*) 统计所有行 */
static int agg_accum_row(const row_view_t *rv, void *ctx)
{
    const row_desc_t *d = rv->desc;
    const unsigned char *row = rv->row;
    agg_ctx_t *c = (agg_ctx_t *)ctx;
    for (int i = 0; i < c->n; i++)
    {
        agg_acc_t *a = &c->a[i];
        if (a->col >= 0 && row_view_is_null(d, row, a->col))
        {
            continue;
        }
        a->n++;
        if (a->func == AGG_SUM || a->func == AGG_AVG)
        {
            if (a->kind == ROW_COL_DECIMAL)
            {
                a->dsum += agg_dec_field(d, row, a->col);
            }
            else
            {
                a->sum += agg_int_field(d, row, a->col);
            }
        }
        else if (a->func == AGG_MIN || a->func == AGG_MAX)
        {
            if (a->kind == ROW_COL_INT)
            {
                int64_t v = agg_int_field(d, row, a->col);
                if (!a->has_mm)
                {
                    a->imin = a->imax = v;
                    a->has_mm = 1;
                }
                else if (v < a->imin) a->imin = v;
                else if (v > a->imax) a->imax = v;
            }
            else if (a->kind == ROW_COL_DECIMAL)
            {
                double v = agg_dec_field(d, row, a->col);
                char field[1100];
                const char *s = (row_view_get_text(d, row, a->col, field, sizeof(field)) == 0)
                                    ? field
                                    : "";
                if (!a->has_mm)
                {
                    a->dmin = a->dmax = v;
                    snprintf(a->smin, sizeof(a->smin), "%s", s);
                    snprintf(a->smax, sizeof(a->smax), "%s", s);
                    a->has_mm = 1;
                }
                else
                {
                    if (v < a->dmin)
                    {
                        a->dmin = v;
                        snprintf(a->smin, sizeof(a->smin), "%s", s);
                    }
                    if (v > a->dmax)
                    {
                        a->dmax = v;
                        snprintf(a->smax, sizeof(a->smax), "%s", s);
                    }
                }
            }
            else
            {
                char field[1100];
                const char *s = (row_view_get_text(d, row, a->col, field, sizeof(field)) == 0)
                                    ? field
                                    : "";
                if (!a->has_mm)
                {
                    snprintf(a->smin, sizeof(a->smin), "%s", s);
                    snprintf(a->smax, sizeof(a->smax), "%s", s);
                    a->has_mm = 1;
                }
                else
                {
                    if (strcmp(s, a->smin) < 0)
                        snprintf(a->smin, sizeof(a->smin), "%s", s);
                    if (strcmp(s, a->smax) > 0)
                        snprintf(a->smax, sizeof(a->smax), "%s", s);
                }
            }
        }
    }
    return 0;
}

/* 单个聚合指标最终值（CSV 单元；空集 SUM/AVG/MIN/MAX 为空串） */
static void agg_finalize_cell(const agg_acc_t *a, char *cell, size_t cap)
{
    cell[0] = '\0';
    switch (a->func)
    {
    case AGG_COUNT:
        snprintf(cell, cap, "%llu", (unsigned long long)a->n);
        break;
    case AGG_SUM:
        if (a->n > 0)
        {
            if (a->kind == ROW_COL_DECIMAL)
                snprintf(cell, cap, "%.2f", a->dsum);
            else
                snprintf(cell, cap, "%lld", (long long)a->sum);
        }
        break;
    case AGG_AVG:
        if (a->n > 0)
        {
            double sum = (a->kind == ROW_COL_DECIMAL) ? a->dsum : (double)a->sum;
            snprintf(cell, cap, "%.2f", sum / (double)a->n);
        }
        break;
    case AGG_MIN:
    case AGG_MAX:
        if (a->has_mm)
        {
            if (a->kind == ROW_COL_INT)
            {
                int64_t v = (a->func == AGG_MIN) ? a->imin : a->imax;
                snprintf(cell, cap, "%lld", (long long)v);
            }
            else
            {
                const char *s = (a->func == AGG_MIN) ? a->smin : a->smax;
                char esc[2200];
                csv_escape(s, esc, sizeof(esc));
                snprintf(cell, cap, "%s", esc);
            }
        }
        break;
    default:
        break;
    }
}

/* HAVING 谓词求值；无 HAVING 恒真 */
static int agg_having_ok(const agg_ctx_t *c, const stmt_t *st)
{
    const stmt_having_t *h = &st->having;
    if (!h->active || c->having_idx < 0)
    {
        return 1;
    }
    const agg_acc_t *a = &c->a[c->having_idx];
    if (h->text_val)
    {
        const char *s = (h->func == AGG_MAX) ? a->smax : a->smin;
        return apply_filter_op(strcmp(s, h->sval), h->op);
    }
    double v = 0.0;
    switch (h->func)
    {
    case AGG_COUNT: v = (double)a->n; break;
    case AGG_SUM:
        v = (a->kind == ROW_COL_DECIMAL) ? a->dsum : (double)a->sum;
        break;
    case AGG_AVG:
        if (a->n > 0)
        {
            v = (a->kind == ROW_COL_DECIMAL) ? a->dsum / (double)a->n
                                             : (double)a->sum / (double)a->n;
        }
        break;
    case AGG_MIN:
    case AGG_MAX:
        if (a->kind == ROW_COL_DECIMAL)
            v = (h->func == AGG_MIN) ? a->dmin : a->dmax;
        else
            v = (double)((h->func == AGG_MIN) ? a->imin : a->imax);
        break;
    default: break;
    }
    int cmp = (v > h->dval) - (v < h->dval);
    return apply_filter_op(cmp, h->op);
}

static void group_key_cell(const row_desc_t *d, const unsigned char *r, int col, char *cell, size_t cap)
{
    if (row_view_cell_csv(d, r, col, cell, cap) != 0)
    {
        cell[0] = '\0';
    }
}

/* 按 SELECT 项顺序拼一行：分组列取键值，其余取聚合结果 */
static int agg_format_row(const stmt_t *st, const agg_ctx_t *c, const row_desc_t *d,
                          const unsigned char *key_row, char *out, size_t cap,
                          uint64_t *nullmask_out)
{
    size_t pos = 0;
    uint64_t nullmask = 0;
    int nitems = st->nsel > 0 ? st->nsel : st->nagg;
    for (int i = 0; i < nitems; i++)
    {
        char cell[2200];
        cell[0] = '\0';
        int isnull = 0;
        if (st->nsel > 0 && !st->sel_is_agg[i])
        {
            int col = st->sel_ref[i];
            if (key_row != NULL && d != NULL && col >= 0 && col < d->ncols)
            {
                if (row_view_is_null(d, key_row, col))
                {
                    isnull = 1;
                }
                else
                {
                    group_key_cell(d, key_row, col, cell, sizeof(cell));
                }
            }
            else
            {
                isnull = 1;
            }
        }
        else
        {
            int mi = (st->nsel > 0) ? st->sel_ref[i] : i;
            if (mi >= 0 && mi < c->n)
            {
                const agg_acc_t *a = &c->a[mi];
                agg_finalize_cell(a, cell, sizeof(cell));
                if (a->func != AGG_COUNT && a->n == 0)
                {
                    isnull = 1;
                }
            }
            else
            {
                isnull = 1;
            }
        }
        if (isnull)
        {
            nullmask |= (uint64_t)1u << i;
        }
        int n = snprintf(out + pos, cap - pos, "%s%s", i > 0 ? "," : "", cell);
        if (n < 0 || (size_t)n >= cap - pos)
        {
            return -2;
        }
        pos += (size_t)n;
    }
    if (nullmask_out != NULL)
    {
        *nullmask_out = nullmask;
    }
    return 0;
}

static int group_key_equal(const row_desc_t *d, const unsigned char *a, const unsigned char *b, int col)
{
    return row_view_cmp(d, a, b, col) == 0;
}

/* 初始化指标：SELECT 聚合 + HAVING 额外聚合 */
static void agg_ctx_init(agg_ctx_t *c, const stmt_t *st, const row_desc_t *d)
{
    memset(c, 0, sizeof(*c));
    c->having_idx = -1;
    for (int i = 0; i < st->nagg && i < AGG_MAX_METRICS; i++)
    {
        int mi = agg_metric(c, d, st->agg_func[i], st->agg_col[i]);
        (void)mi;
    }
    if (st->having.active)
    {
        c->having_idx = agg_metric(c, d, st->having.func, st->having.col);
    }
}

static int agg_find_metric(const agg_ctx_t *c, int func, int col)
{
    for (int i = 0; i < c->n; i++)
    {
        if (c->a[i].func == func && c->a[i].col == col)
        {
            return i;
        }
    }
    return -1;
}

static double agg_metric_num(const agg_acc_t *a, int func)
{
    switch (func)
    {
    case AGG_COUNT: return (double)a->n;
    case AGG_SUM:
        return (a->kind == ROW_COL_DECIMAL) ? a->dsum : (double)a->sum;
    case AGG_AVG:
        if (a->n == 0)
        {
            return 0.0;
        }
        return (a->kind == ROW_COL_DECIMAL) ? a->dsum / (double)a->n
                                            : (double)a->sum / (double)a->n;
    case AGG_MIN:
    case AGG_MAX:
        if (a->kind == ROW_COL_DECIMAL)
            return (func == AGG_MIN) ? a->dmin : a->dmax;
        return (double)((func == AGG_MIN) ? a->imin : a->imax);
    default:        return 0.0;
    }
}

/* 分组输出记录：CSV 行 + 多列排序键（v7.0 第3步支持多列 ORDER BY，每列独立 ASC/DESC） */
typedef struct
{
    int is_str;
    double num;
    char str[1100];
} group_sort_key_t;

typedef struct
{
    char csv[4096];
    uint64_t nullmask;
    group_sort_key_t keys[STMT_MAX_ORDER];
} group_rec_t;

static int g_group_norder;
static int g_group_desc[STMT_MAX_ORDER];

static int cmp_group_rec(const void *pa, const void *pb)
{
    const group_rec_t *a = (const group_rec_t *)pa;
    const group_rec_t *b = (const group_rec_t *)pb;
    for (int i = 0; i < g_group_norder; i++)
    {
        int c;
        if (a->keys[i].is_str && b->keys[i].is_str)
        {
            c = strcmp(a->keys[i].str, b->keys[i].str);
        }
        else
        {
            c = (a->keys[i].num > b->keys[i].num) - (a->keys[i].num < b->keys[i].num);
        }
        if (c != 0)
        {
            return g_group_desc[i] ? -c : c;
        }
    }
    return 0;
}

int exec_aggregate_cb_mask(const char *db_path, txn_t *txn, const stmt_t *st, struct timespec t0,
                           exec_csv_row_mask_cb cb, void *ctx)
{
    if (st == NULL || (!st->is_aggregate && !st->has_group))
    {
        return -1;
    }

    /* 目标表描述符：即使候选行为空（空集聚合）也可用于按 schema 解析列名 */
    db_header_t hdr0;
    row_desc_t desc;
    if (st->njoins > 0)
    {
        const char *left = (st->table[0] != '\0') ? st->table : DEFAULT_TABLE;
        const char *qual = (st->table_alias[0] != '\0') ? st->table_alias : left;
        row_desc_t one;
        pager_t *pg0 = open_table(db_path, txn, left, 0, &hdr0, &one);
        if (pg0 == NULL || row_desc_join_begin(&desc, &one, qual) != 0)
        {
            if (pg0 != NULL) pg0->close(pg0);
            return -2;
        }
        pg0->close(pg0);
        for (int i = 0; i < st->njoins; i++)
        {
            const char *jq = (st->join_alias[i][0] != '\0') ? st->join_alias[i] : st->join_table[i];
            pager_t *pgj = open_table(db_path, txn, st->join_table[i], 0, &hdr0, &one);
            if (pgj == NULL || row_desc_join_add(&desc, &one, jq) != 0)
            {
                if (pgj != NULL) pgj->close(pgj);
                return -2;
            }
            pgj->close(pgj);
        }
    }
    else
    {
        pager_t *pg0 = open_db(db_path, txn, st, 0, &hdr0, &desc);
        if (pg0 == NULL)
        {
            return -2;
        }
        pg0->close(pg0);
    }

    /* v7.0 第3步：列名按目标表 schema 解析（分组列 / 聚合参数 / HAVING / 多列 ORDER BY / 普通列项） */
    stmt_t rs = *st;
    char rerr[192];
    if (stmt_resolve(&rs, &desc, rerr, sizeof(rerr)) != 0)
    {
        fprintf(stderr, "%s\n", rerr);
        return -1;
    }
    const stmt_t *sst = &rs;

    /* 先吃掉全部候选行：清排序/限量/投影，避免扫描提前截断（统一行视图按行宽收集） */
    row_vec_t vec;
    memset(&vec, 0, sizeof(vec));
    stmt_t inner = *st;
    inner.has_order = 0;
    inner.norder = 0;
    inner.limit = 0;
    inner.offset = 0;
    inner.nproj = 0;

    int rc = exec_query_cb(db_path, txn, &inner, t0, vec_collect, &vec);
    if (rc == 1)
    {
        rc = 0; /* 点查无命中：按空集处理 */
    }
    if (rc != 0)
    {
        free(vec.v);
        return rc;
    }
    if (vec.has_desc)
    {
        desc = vec.desc;
    }

    int emitted = 0;
    char line[4096];
#define VEC_ROW(vv, idx) ((vv).v + (size_t)(idx) * (vv).row_size)

    if (sst->has_group)
    {
        /* 先按分组键排序连续分段，计算全部组并过滤 HAVING，再按最终排序键排序、LIMIT */
        if (vec.n > 1)
        {
            stmt_order_t gorder;
            memset(&gorder, 0, sizeof(gorder));
            gorder.col = sst->group_col;
            g_sort_desc = &desc;
            g_sort_order = &gorder;
            g_sort_norder = 1;
            qsort(vec.v, vec.n, vec.row_size, cmp_row_bytes);
        }

        size_t cap_groups = vec.n > 0 ? vec.n : 1;
        group_rec_t *groups = calloc(cap_groups, sizeof(group_rec_t));
        if (groups == NULL)
        {
            free(vec.v);
            return -1;
        }
        size_t ngroups = 0;

        for (size_t i = 0; i < vec.n; )
        {
            size_t j = i + 1;
            while (j < vec.n &&
                   group_key_equal(&desc, VEC_ROW(vec, i), VEC_ROW(vec, j), sst->group_col))
            {
                j++;
            }
            agg_ctx_t c;
            agg_ctx_init(&c, sst, &desc);
            for (size_t k = i; k < j; k++)
            {
                row_view_t rv;
                rv.desc = &desc;
                rv.row = VEC_ROW(vec, k);
                agg_accum_row(&rv, &c);
            }
            if (agg_having_ok(&c, sst))
            {
                group_rec_t *r = &groups[ngroups];
                memset(r, 0, sizeof(*r));
                if (agg_format_row(sst, &c, &desc, VEC_ROW(vec, i), r->csv, sizeof(r->csv),
                                   &r->nullmask) != 0)
                {
                    free(groups);
                    free(vec.v);
                    return -2;
                }

                for (int oi = 0; oi < sst->norder; oi++)
                {
                    const stmt_order_t *o = &sst->order[oi];
                    group_sort_key_t *k = &r->keys[oi];
                    if (o->order_is_agg)
                    {
                        int mi = agg_find_metric(&c, o->order_agg_func, o->order_agg_col);
                        const agg_acc_t *m = (mi >= 0) ? &c.a[mi] : NULL;
                        int text_metric = m != NULL &&
                                          (m->func == AGG_MIN || m->func == AGG_MAX) &&
                                          m->kind == ROW_COL_TEXT;
                        if (text_metric)
                        {
                            k->is_str = 1;
                            snprintf(k->str, sizeof(k->str), "%s",
                                     m->func == AGG_MIN ? m->smin : m->smax);
                        }
                        else if (m != NULL)
                        {
                            k->num = agg_metric_num(m, o->order_agg_func);
                        }
                    }
                    else if (agg_col_is_int(&desc, o->col))
                    {
                        k->num = (double)agg_int_field(&desc, VEC_ROW(vec, i), o->col);
                    }
                    else if (agg_col_is_num(&desc, o->col))
                    {
                        k->num = agg_dec_field(&desc, VEC_ROW(vec, i), o->col);
                    }
                    else
                    {
                        k->is_str = 1;
                        if (row_view_get_text(&desc, VEC_ROW(vec, i), o->col,
                                              k->str, sizeof(k->str)) != 0)
                        {
                            k->str[0] = '\0';
                        }
                    }
                }
                ngroups++;
            }
            i = j;
        }

        g_group_norder = sst->has_order ? sst->norder : 0;
        for (int i = 0; i < g_group_norder; i++)
        {
            g_group_desc[i] = sst->order[i].desc;
        }
        if (ngroups > 1 && g_group_norder > 0)
        {
            qsort(groups, ngroups, sizeof(groups[0]), cmp_group_rec);
        }

        int limit = sst->limit > 0 ? sst->limit : 0;
        for (size_t i = 0; i < ngroups; i++)
        {
            if (limit > 0 && emitted >= limit)
            {
                break;
            }
            if (cb != NULL && cb(groups[i].csv, groups[i].nullmask, ctx) != 0)
            {
                free(groups);
                free(vec.v);
                return -2;
            }
            emitted++;
        }
        free(groups);
    }
    else
    {
        /* 无 GROUP BY：整体一组；空集也输出一行（COUNT=0，其余 NULL），除非 HAVING 过滤 */
        agg_ctx_t c;
        agg_ctx_init(&c, sst, &desc);
        for (size_t i = 0; i < vec.n; i++)
        {
            row_view_t rv;
            rv.desc = &desc;
            rv.row = VEC_ROW(vec, i);
            agg_accum_row(&rv, &c);
        }
        uint64_t nullmask = 0;
        if (agg_having_ok(&c, sst) &&
            agg_format_row(sst, &c, &desc, vec.n > 0 ? VEC_ROW(vec, 0) : NULL,
                           line, sizeof(line), &nullmask) == 0)
        {
            if (cb != NULL && cb(line, nullmask, ctx) != 0)
            {
                free(vec.v);
                return -2;
            }
        }
    }
#undef VEC_ROW

    free(vec.v);
    return 0;
}

typedef struct
{
    exec_csv_row_cb cb;
    void *ctx;
} agg_legacy_ctx_t;

static int agg_legacy_cb(const char *csv, uint64_t nullmask, void *ctx)
{
    (void)nullmask;
    agg_legacy_ctx_t *l = (agg_legacy_ctx_t *)ctx;
    return (l->cb != NULL) ? l->cb(csv, l->ctx) : 0;
}

int exec_aggregate_cb(const char *db_path, txn_t *txn, const stmt_t *st, struct timespec t0,
                      exec_csv_row_cb cb, void *ctx)
{
    agg_legacy_ctx_t l;
    l.cb = cb;
    l.ctx = ctx;
    return exec_aggregate_cb_mask(db_path, txn, st, t0, agg_legacy_cb, &l);
}

int exec_update(const char *db_path, txn_t *txn, const stmt_t *st)
{
    txn_t *impl = NULL;
    txn_t *use = txn;
    if (use == NULL)
    {
        if (txn_begin(db_path, &impl) != 0)
        {
            return -2;
        }
        use = impl;
    }
    db_header_t hdr;
    row_desc_t desc;
    pager_t *pg = open_db(db_path, use, st, 1, &hdr, &desc);
    if (pg == NULL)
    {
        EXEC_END(impl, -2, 0);
    }
    pg->nowait = st->nowait;

    /* ---- v7.0 第4步：通用表 UPDATE（行级写 + 主键索引同步） ---- */
    if (desc.is_schema)
    {
        int pkcol = require_pk(&desc);
        if (pkcol < 0)
        {
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        int ucol = row_desc_col_index(&desc, st->upd_col_name);
        if (ucol < 0)
        {
            fprintf(stderr, "SQL 错误：未知列 %s\n", st->upd_col_name);
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        table_schema_t sch;
        if (schema_load(pg, hdr.meta_page, &sch) != 0)
        {
            fprintf(stderr, "表结构定义损坏\n");
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        row_loc_t loc;
        int rc = locate(pg, &hdr, st->qid, &loc);
        if (rc == 1)
        {
            pg->close(pg);
            fprintf(stderr, "未找到 ID 为 %lld 的行\n", (long long)st->qid);
            EXEC_END(impl, 1, 0);
        }
        if (rc < 0)
        {
            pg->close(pg);
            EXEC_END(impl, -1, 0);
        }
        /* 行级写锁：等锁期间不持页 X 锁，同页其它行仍可并发修改 */
        if (pg->lock_row(pg, loc.page, loc.slot, LOCK_EXCLUSIVE) != 0)
        {
            pg->close(pg);
            EXEC_END(impl, -1, 0);
        }
        long long off = db_slot_to_off(loc.page, loc.slot, hdr.row_size);
        unsigned char cur[PAGE_BODY_SIZE];
        unsigned char next[PAGE_BODY_SIZE];
        if (off < 0 || hdr.row_size > sizeof(cur) ||
            pg->read(pg, off, cur, hdr.row_size) != 0)
        {
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        int64_t curid = 0;
        if (!row_view_alive(&desc, cur) ||
            row_view_get_int(&desc, cur, pkcol, &curid) != 0 || curid != st->qid)
        {
            pg->close(pg);
            fprintf(stderr, "索引与数据不一致，请重建索引\n");
            EXEC_END(impl, 1, 0);
        }
        memcpy(next, cur, hdr.row_size);
        char verr[192];
        verr[0] = '\0';
        if (schema_encode_cell(&sch, ucol, st->upd_val, st->upd_is_null, next,
                               verr, sizeof(verr)) != 0)
        {
            fprintf(stderr, "SQL 错误：%s\n", verr);
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        /* 改主键列 id：新值须为正整数且不与他人冲突，稍后同步删除旧 key / 插入新 key */
        int pk_changed = 0;
        int64_t newid = st->qid;
        if (ucol == pkcol)
        {
            if (row_view_get_int(&desc, next, pkcol, &newid) != 0 || newid <= 0)
            {
                fprintf(stderr, "主键列 id 必须为正整数\n");
                pg->close(pg);
                EXEC_END(impl, -2, 0);
            }
            pk_changed = (newid != st->qid);
            if (pk_changed)
            {
                row_loc_t dup;
                int lrc = btree_lookup(pg, &hdr, newid, &dup);
                if (lrc == 0)
                {
                    fprintf(stderr, "主键已存在: %lld\n", (long long)newid);
                    pg->close(pg);
                    EXEC_END(impl, -2, 0);
                }
                if (lrc < 0)
                {
                    pg->close(pg);
                    EXEC_END(impl, -1, 0);
                }
            }
        }
        /* 整行行级写（行 X 锁 + 行片段 UNDO_ROW）；随后同步主键索引 key */
        if (pg->write_row(pg, loc.page, loc.slot, page_slot_off(loc.slot, hdr.row_size),
                          next, hdr.row_size) != 0)
        {
            perror("更新失败");
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        if (pk_changed &&
            (btree_delete(pg, &hdr, st->qid) != 0 ||
             btree_insert(pg, &hdr, newid, loc) != 0))
        {
            fprintf(stderr, "更新失败\n");
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        if (pg->log_dirty(pg) != 0)
        {
            perror("更新失败");
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        pg->close(pg);
        EXEC_END(impl, 0, 1);
    }

    /* 学生表固定布局：延迟字段先按学生表列定义校验并编码成 assign */
    const stmt_t *ust = st;
    stmt_t legacy;
    if (st->upd_col_name[0] != '\0')
    {
        char idbuf[32];
        snprintf(idbuf, sizeof(idbuf), "%lld", (long long)st->qid);
        if (stmt_parse_update(idbuf, st->upd_col_name,
                              st->upd_is_null ? "NULL" : st->upd_val, &legacy) != 0)
        {
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        ust = &legacy;
    }

    row_loc_t loc;
    int rc = locate(pg, &hdr, ust->qid, &loc);
    if (rc == 1)
    {
        pg->close(pg);
        fprintf(stderr, "未找到 ID 为 %lld 的行\n", (long long)ust->qid);
        EXEC_END(impl, 1, 0);
    }
    if (rc < 0)
    {
        pg->close(pg);
        EXEC_END(impl, -1, 0);
    }

    /* 行级写锁：同页其他行仍可被并发修改；等锁期间不持页 X 锁 */
    if (pg->lock_row(pg, loc.page, loc.slot, LOCK_EXCLUSIVE) != 0)
    {
        pg->close(pg);
        EXEC_END(impl, -1, 0);
    }
    long long off = db_slot_to_off(loc.page, loc.slot, hdr.row_size);
    student_t cur;
    if (off < 0 || pg->read(pg, off, &cur, sizeof(cur)) != 0)
    {
        pg->close(pg);
        EXEC_END(impl, -2, 0);
    }
    if (cur.id != ust->qid)
    {
        pg->close(pg);
        fprintf(stderr, "索引与数据不一致，请重建索引\n");
        EXEC_END(impl, 1, 0);
    }

    /* 只改非主键列，索引不受影响；走行级写路径（行 X 锁 + UNDO_ROW），不取页 X 锁 */
    uint32_t page_off = page_slot_off(loc.slot, hdr.row_size) + (uint32_t)ust->assign.off;
    if (pg->write_row(pg, loc.page, loc.slot, page_off,
                      ust->assign.val, ust->assign.size) != 0 ||
        pg->log_dirty(pg) != 0)
    {
        perror("更新失败");
        pg->close(pg);
        EXEC_END(impl, -2, 0);
    }
    pg->close(pg);
    EXEC_END(impl, 0, 1);
}

int exec_delete(const char *db_path, txn_t *txn, const stmt_t *st)
{
    txn_t *impl = NULL;
    txn_t *use = txn;
    if (use == NULL)
    {
        if (txn_begin(db_path, &impl) != 0)
        {
            return -2;
        }
        use = impl;
    }
    db_header_t hdr;
    row_desc_t desc;
    pager_t *pg = open_db(db_path, use, st, 1, &hdr, &desc);
    if (pg == NULL)
    {
        EXEC_END(impl, -2, 0);
    }
    pg->nowait = st->nowait;

    /* ---- v7.0 第4步：通用表 DELETE（行级墓碑写 + 主键索引删除） ---- */
    if (desc.is_schema)
    {
        if (require_pk(&desc) < 0)
        {
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        row_loc_t gloc;
        int grc = locate(pg, &hdr, st->qid, &gloc);
        if (grc == 1)
        {
            pg->close(pg);
            fprintf(stderr, "未找到 ID 为 %lld 的行（或已被删除）\n", (long long)st->qid);
            EXEC_END(impl, 1, 0);
        }
        if (grc < 0)
        {
            pg->close(pg);
            EXEC_END(impl, -1, 0);
        }
        if (pg->lock_row(pg, gloc.page, gloc.slot, LOCK_EXCLUSIVE) != 0)
        {
            pg->close(pg);
            EXEC_END(impl, -1, 0);
        }
        long long goff = db_slot_to_off(gloc.page, gloc.slot, hdr.row_size);
        unsigned char gcur[PAGE_BODY_SIZE];
        if (goff < 0 || hdr.row_size > sizeof(gcur) ||
            pg->read(pg, goff, gcur, hdr.row_size) != 0)
        {
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        int pkcol = row_desc_pk_col(&desc);
        int64_t curid = 0;
        if (!row_view_alive(&desc, gcur) ||
            row_view_get_int(&desc, gcur, pkcol, &curid) != 0 || curid != st->qid)
        {
            pg->close(pg);
            fprintf(stderr, "索引与数据不一致，请重建索引\n");
            EXEC_END(impl, 1, 0);
        }
        /* 行级墓碑与空闲链后继：[0,8)=墓碑哨兵（row[0]≠1 即非存活），[8,16)=原空闲链头 */
        int64_t tomb = TOMBSTONE_ID;
        int64_t old_head = (int64_t)hdr.free_slot_head;
        unsigned char tbuf[16];
        memcpy(tbuf, &tomb, 8);
        memcpy(tbuf + 8, &old_head, 8);
        if (pg->write_row(pg, gloc.page, gloc.slot,
                          page_slot_off(gloc.slot, hdr.row_size), tbuf, sizeof(tbuf)) != 0)
        {
            fprintf(stderr, "删除失败\n");
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        hdr.free_slot_head = (uint64_t)goff;
        if (db_header_store(pg, &hdr) != 0 ||
            btree_delete(pg, &hdr, st->qid) != 0 ||
            pg->log_dirty(pg) != 0)
        {
            fprintf(stderr, "删除失败\n");
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        pg->close(pg);
        EXEC_END(impl, 0, 1);
    }

    row_loc_t loc;
    int rc = locate(pg, &hdr, st->qid, &loc);
    if (rc == 1)
    {
        pg->close(pg);
        fprintf(stderr, "未找到 ID 为 %lld 的行（或已被删除）\n", (long long)st->qid);
        EXEC_END(impl, 1, 0);
    }
    if (rc < 0)
    {
        pg->close(pg);
        EXEC_END(impl, -1, 0);
    }

    /* v6.3 行级删除：先取该行 X 锁再读行内容（防脏读；与同页其它行的并发更新互不阻塞） */
    if (pg->lock_row(pg, loc.page, loc.slot, LOCK_EXCLUSIVE) != 0)
    {
        pg->close(pg);
        EXEC_END(impl, -1, 0);
    }

    long long off = db_slot_to_off(loc.page, loc.slot, hdr.row_size);
    student_t cur;
    if (off < 0 || pg->read(pg, off, &cur, sizeof(cur)) != 0)
    {
        pg->close(pg);
        EXEC_END(impl, -2, 0);
    }
    if (cur.id != st->qid)
    {
        pg->close(pg);
        fprintf(stderr, "索引与数据不一致，请重建索引\n");
        EXEC_END(impl, 1, 0);
    }

    /* 墓碑与空闲槽链后继都走行级写路径（行 X 锁 + 行片段 UNDO_ROW），不取数据页 X 锁、
     * 不捕获整页前像；只有表头空闲链指针写入元数据页仍持元数据页 X 锁。 */
    uint32_t page_off = page_slot_off(loc.slot, hdr.row_size);
    int64_t tomb = TOMBSTONE_ID;
    int64_t old_head = (int64_t)hdr.free_slot_head;
    if (pg->write_row(pg, loc.page, loc.slot, page_off, &tomb, sizeof(tomb)) != 0 ||
        pg->write_row(pg, loc.page, loc.slot, page_off + (uint32_t)FREE_NEXT_OFF,
                      &old_head, sizeof(old_head)) != 0)
    {
        fprintf(stderr, "删除失败\n");
        pg->close(pg);
        EXEC_END(impl, -2, 0);
    }
    hdr.free_slot_head = (uint64_t)off;
    if (db_header_store(pg, &hdr) != 0 ||
        btree_delete(pg, &hdr, st->qid) != 0 ||
        pg->log_dirty(pg) != 0)
    {
        fprintf(stderr, "删除失败\n");
        pg->close(pg);
        EXEC_END(impl, -2, 0);
    }
    pg->close(pg);
    EXEC_END(impl, 0, 1);
}

/* ---- 扩展 UPDATE/DELETE：通用条件 / 多赋值 / ORDER BY / LIMIT ---- */

typedef struct
{
    uint32_t page;
    uint16_t slot;
    unsigned char *row;
} where_cand_t;

static int resolve_where_conds(const row_desc_t *d, const stmt_t *st, stmt_cond_t *out,
                               char *err, size_t cap)
{
    for (int i = 0; i < st->nconds; i++)
    {
        const stmt_cond_t *in = &st->conds[i];
        int col = row_desc_col_index(d, in->col_name);
        if (col < 0)
        {
            snprintf(err, cap, "未知列: %s", in->col_name);
            return -1;
        }
        out[i] = *in;
        out[i].col = col;
        out[i].ival = 0;
        out[i].rhs_col = -1;
        if (in->op == FILT_LIKE && d->cols[col].kind != ROW_COL_TEXT)
        {
            snprintf(err, cap, "LIKE 只支持文本列: %s", in->col_name);
            return -1;
        }
        if (in->op == FILT_IS_NULL || in->op == FILT_IS_NOT_NULL)
        {
            continue;
        }
        if (in->rhs_is_col)
        {
            int rc = row_desc_col_index(d, in->rhs_name);
            if (rc < 0)
            {
                snprintf(err, cap, "未知列: %s", in->rhs_name);
                return -1;
            }
            out[i].rhs_col = rc;
            continue;
        }
        if (in->op == FILT_IN)
        {
            if (d->cols[col].kind == ROW_COL_INT)
            {
                for (int k = 0; k < in->in_n; k++)
                {
                    char *end = NULL;
                    errno = 0;
                    long long v = strtoll(in->in_vals[k], &end, 10);
                    if (in->in_vals[k][0] == '\0' || end == in->in_vals[k] || *end != '\0' ||
                        errno == ERANGE)
                    {
                        snprintf(err, cap, "列 %s 需要 int64 整数，当前: %s", in->col_name,
                                 in->in_vals[k]);
                        return -1;
                    }
                    out[i].in_num[k] = (int64_t)v;
                }
            }
            continue;
        }
        if (d->cols[col].kind == ROW_COL_INT)
        {
            char *end = NULL;
            errno = 0;
            long long v = strtoll(in->sval, &end, 10);
            if (in->sval[0] == '\0' || end == in->sval || *end != '\0' || errno == ERANGE)
            {
                snprintf(err, cap, "列 %s 需要 int64 整数，当前: %s", in->col_name, in->sval);
                return -1;
            }
            out[i].ival = (int64_t)v;
        }
    }
    return 0;
}

static int where_conds_match(const row_desc_t *d, const unsigned char *row,
                             const stmt_cond_t *conds, const unsigned char *cond_or, int n)
{
    if (n <= 0)
    {
        return 1;
    }
    int cur = 0;
    for (int i = 0; i < n; i++)
    {
        int m = pred_match_cond(d, row, &conds[i]);
        if (i == 0)
        {
            cur = m;
        }
        else if (cond_or[i])
        {
            cur = cur || m;
        }
        else
        {
            cur = cur && m;
        }
    }
    return cur;
}

static int where_wexpr_match(const row_desc_t *d, const unsigned char *row,
                             const stmt_wexpr_t *nodes, int root,
                             const stmt_cond_t *conds)
{
    if (root < 0)
    {
        return 1;
    }
    const stmt_wexpr_t *n = &nodes[root];
    switch (n->kind)
    {
    case WEX_LEAF:
        if (n->cond_index < 0)
        {
            return 0;
        }
        return pred_match_cond(d, row, &conds[n->cond_index]);
    case WEX_AND:
        return where_wexpr_match(d, row, nodes, n->left, conds) &&
               where_wexpr_match(d, row, nodes, n->right, conds);
    case WEX_OR:
        return where_wexpr_match(d, row, nodes, n->left, conds) ||
               where_wexpr_match(d, row, nodes, n->right, conds);
    case WEX_NOT:
        return !where_wexpr_match(d, row, nodes, n->left, conds);
    }
    return 0;
}

static int where_stmt_match(const stmt_t *st, const row_desc_t *d,
                           const unsigned char *row, const stmt_cond_t *resolved)
{
    if (st != NULL && st->where_root >= 0 && st->nwexpr > 0)
    {
        return where_wexpr_match(d, row, st->wexpr, st->where_root, resolved);
    }
    return where_conds_match(d, row, resolved, st != NULL ? st->cond_or : NULL,
                             st != NULL ? st->nconds : 0);
}

static int where_cand_cmp(const void *pa, const void *pb)
{
    const where_cand_t *a = (const where_cand_t *)pa;
    const where_cand_t *b = (const where_cand_t *)pb;
    return cmp_row_bytes(a->row, b->row);
}

static int resolve_order_cols(const row_desc_t *d, const stmt_t *st, stmt_order_t *out,
                              int *nout, char *err, size_t cap)
{
    *nout = 0;
    if (!st->has_order)
    {
        return 0;
    }
    if (st->norder > STMT_MAX_ORDER)
    {
        snprintf(err, cap, "ORDER BY 项过多");
        return -1;
    }
    for (int i = 0; i < st->norder; i++)
    {
        out[i] = st->order[i];
        int col = row_desc_col_index(d, out[i].col_name);
        if (col < 0)
        {
            snprintf(err, cap, "ORDER BY 未知列: %s", out[i].col_name);
            return -1;
        }
        out[i].col = col;
        *nout = i + 1;
    }
    return 0;
}

/* 扫描收集满足 WHERE 的行副本与位置 */
static int collect_where_cands(pager_t *pg, const db_header_t *hdr, const row_desc_t *d,
                               const stmt_cond_t *conds, const unsigned char *cond_or,
                               int nconds, where_cand_t **out, int *nout)
{
    *out = NULL;
    *nout = 0;
    where_cand_t *arr = NULL;
    int n = 0;
    int cap = 0;
    uint32_t page = hdr->data_first;
    uint32_t guard = 0;
    while (page != 0)
    {
        if (++guard > 100000u)
        {
            free(arr);
            return -1;
        }
        unsigned char *p = NULL;
        if (pg->get(pg, page, &p) != 0)
        {
            free(arr);
            return -1;
        }
        const page_hdr_t *h = page_hdr_c(p);
        uint32_t next = h->next_page;
        for (uint32_t s = 0; s < h->n_slots; s++)
        {
            const unsigned char *row = p + page_slot_off(s, hdr->row_size);
            if (!row_view_alive(d, row))
            {
                continue;
            }
            if (!where_conds_match(d, row, conds, cond_or, nconds))
            {
                continue;
            }
            if (n >= cap)
            {
                int ncap = (cap == 0) ? 64 : cap * 2;
                where_cand_t *g = (where_cand_t *)realloc(arr, (size_t)ncap * sizeof(*arr));
                if (g == NULL)
                {
                    free(arr);
                    return -1;
                }
                arr = g;
                cap = ncap;
            }
            arr[n].row = (unsigned char *)malloc(hdr->row_size);
            if (arr[n].row == NULL)
            {
                for (int i = 0; i < n; i++) free(arr[i].row);
                free(arr);
                return -1;
            }
            arr[n].page = page;
            arr[n].slot = (uint16_t)s;
            memcpy(arr[n].row, row, hdr->row_size);
            n++;
        }
        page = next;
    }
    *out = arr;
    *nout = n;
    return 0;
}

static void free_where_cands(where_cand_t *arr, int n)
{
    if (arr == NULL)
    {
        return;
    }
    for (int i = 0; i < n; i++)
    {
        free(arr[i].row);
    }
    free(arr);
}

/* 学生表固定布局：按 row_desc 偏移写入一个赋值 */
static int legacy_set_cell(const row_desc_t *d, unsigned char *row, int col,
                           const char *val, int is_null, char *err, size_t cap)
{
    if (col < 0 || col >= d->ncols)
    {
        snprintf(err, cap, "未知列");
        return -1;
    }
    const row_col_t *c = &d->cols[col];
    if (c->kind == ROW_COL_INT)
    {
        if (is_null)
        {
            snprintf(err, cap, "列 %s 需要整数，当前: NULL", c->name);
            return -1;
        }
        char *end = NULL;
        long long v = strtoll(val, &end, 10);
        if (val[0] == '\0' || end == val || *end != '\0' || v > INT32_MAX || v < INT32_MIN)
        {
            snprintf(err, cap, "列 %s 需要整数，当前: %s", c->name, val);
            return -1;
        }
        if (c->width == 8)
        {
            int64_t x = (int64_t)v;
            memcpy(row + c->off, &x, 8);
        }
        else
        {
            int32_t x = (int32_t)v;
            memcpy(row + c->off, &x, 4);
        }
        return 0;
    }
    const char *v = is_null ? "NULL" : val;
    size_t len = strlen(v);
    if (len >= (size_t)c->width)
    {
        len = (size_t)c->width - 1;
    }
    memset(row + c->off, 0, c->width);
    memcpy(row + c->off, v, len);
    return 0;
}

/* 文本字面量全量替换（MySQL REPLACE(col, from, to) 的最小实现） */
static int exec_replace_text(const char *src, const char *from, const char *to,
                             char *out, size_t cap)
{
    size_t fl = strlen(from);
    size_t tl = strlen(to);
    size_t pos = 0;
    const char *p = src;
    if (fl == 0)
    {
        size_t n = strlen(src);
        if (n + 1 > cap) return -1;
        memcpy(out, src, n + 1);
        return 0;
    }
    while (*p != '\0')
    {
        const char *hit = strstr(p, from);
        const char *seg_end = (hit != NULL) ? hit : p + strlen(p);
        size_t seg = (size_t)(seg_end - p);
        if (pos + seg + 1 > cap) return -1;
        memcpy(out + pos, p, seg);
        pos += seg;
        if (hit == NULL) break;
        if (pos + tl + 1 > cap) return -1;
        memcpy(out + pos, to, tl);
        pos += tl;
        p = hit + fl;
    }
    out[pos] = '\0';
    return 0;
}

int exec_update_where(const char *db_path, txn_t *txn, const stmt_t *st, exec_where_out_t *out)
{
    if (out != NULL)
    {
        memset(out, 0, sizeof(*out));
    }
    txn_t *impl = NULL;
    txn_t *use = txn;
    if (use == NULL)
    {
        if (txn_begin(db_path, &impl) != 0)
        {
            if (out) snprintf(out->err, sizeof(out->err), "开启隐式事务失败");
            return -2;
        }
        use = impl;
    }
    int final_rc = 0;
    pager_t *pg = NULL;
    where_cand_t *cands = NULL;
    int ncand = 0;
    db_header_t hdr;
    row_desc_t desc;
    table_schema_t sch;
    int is_schema = 0;
    int pkcol = -1;
    char errbuf[256];
    errbuf[0] = '\0';

    pg = open_table(db_path, use, st->table[0] ? st->table : DEFAULT_TABLE, 1, &hdr, &desc);
    if (pg == NULL)
    {
        snprintf(errbuf, sizeof(errbuf), "表不存在或打开数据文件失败: %s", st->table);
        final_rc = -2;
        goto done;
    }
    pg->nowait = st->nowait;
    is_schema = desc.is_schema;
    pkcol = row_desc_pk_col(&desc);
    if (is_schema && schema_load(pg, hdr.meta_page, &sch) != 0)
    {
        snprintf(errbuf, sizeof(errbuf), "表结构定义损坏");
        final_rc = -2;
        goto done;
    }

    stmt_cond_t conds[STMT_MAX_CONDS];
    memset(conds, 0, sizeof(conds));
    if (resolve_where_conds(&desc, st, conds, errbuf, sizeof(errbuf)) != 0)
    {
        final_rc = -2;
        goto done;
    }

    int ucol[STMT_MAX_UPD];
    const char *uval[STMT_MAX_UPD];
    int unull[STMT_MAX_UPD];
    int repcol[STMT_MAX_UPD];
    int nupd = st->nupd > 0 ? st->nupd : 1;
    for (int i = 0; i < nupd; i++)
    {
        const char *cn = (st->nupd > 0) ? st->upd_cols[i] : st->upd_col_name;
        const char *cv = (st->nupd > 0) ? st->upd_vals[i] : st->upd_val;
        int nullf = (st->nupd > 0) ? st->upd_nulls[i] : st->upd_is_null;
        int deff = (st->nupd > 0) ? st->upd_defaults[i] : 0;
        repcol[i] = -1;
        if (st->nupd > 0 && st->upd_replace[i])
        {
            repcol[i] = row_desc_col_index(&desc, st->upd_rep_cols[i]);
            if (repcol[i] < 0)
            {
                snprintf(errbuf, sizeof(errbuf), "未知列: %s", st->upd_rep_cols[i]);
                final_rc = -2;
                goto done;
            }
        }
        int col = row_desc_col_index(&desc, cn);
        if (col < 0)
        {
            snprintf(errbuf, sizeof(errbuf), "未知列: %s", cn);
            final_rc = -2;
            goto done;
        }
        if (!is_schema && col == 0)
        {
            snprintf(errbuf, sizeof(errbuf), "id 列禁止修改（会破坏索引顺序）");
            final_rc = -2;
            goto done;
        }
        if (deff)
        {
            if (!is_schema || !sch.cols[col].has_default)
            {
                snprintf(errbuf, sizeof(errbuf), "列 %s 没有默认值", cn);
                final_rc = -2;
                goto done;
            }
            uval[i] = sch.cols[col].dflt;
            unull[i] = 0;
        }
        else
        {
            uval[i] = cv;
            unull[i] = nullf;
        }
        ucol[i] = col;
    }

    stmt_order_t ord[STMT_MAX_ORDER];
    int norder = 0;
    if (resolve_order_cols(&desc, st, ord, &norder, errbuf, sizeof(errbuf)) != 0)
    {
        final_rc = -2;
        goto done;
    }

    if (collect_where_cands(pg, &hdr, &desc, conds, st->cond_or, st->nconds,
                            &cands, &ncand) != 0)
    {
        snprintf(errbuf, sizeof(errbuf), "扫描数据失败");
        final_rc = -2;
        goto done;
    }
    if (out) out->matched = ncand;

    if (norder > 0 && ncand > 1)
    {
        g_sort_desc = &desc;
        g_sort_order = ord;
        g_sort_norder = norder;
        qsort(cands, (size_t)ncand, sizeof(cands[0]), where_cand_cmp);
    }
    int limit = (st->limit > 0 && st->limit < ncand) ? st->limit : ncand;
    char repold[PAGE_BODY_SIZE];
    char repnew[PAGE_BODY_SIZE];
    for (int i = 0; i < limit; i++)
    {
        row_loc_t loc;
        loc.page = cands[i].page;
        loc.slot = cands[i].slot;
        if (pg->lock_row(pg, loc.page, loc.slot, LOCK_EXCLUSIVE) != 0)
        {
            snprintf(errbuf, sizeof(errbuf), "%s", lock_mgr_last_error()[0] ? lock_mgr_last_error() : "加锁失败");
            final_rc = -1;
            goto done;
        }
        long long off = db_slot_to_off(loc.page, loc.slot, hdr.row_size);
        unsigned char cur[PAGE_BODY_SIZE];
        unsigned char next[PAGE_BODY_SIZE];
        if (off < 0 || hdr.row_size > sizeof(cur) ||
            pg->read(pg, off, cur, hdr.row_size) != 0)
        {
            snprintf(errbuf, sizeof(errbuf), "读取行失败");
            final_rc = -2;
            goto done;
        }
        if (!row_view_alive(&desc, cur) ||
            !where_stmt_match(st, &desc, cur, conds))
        {
            continue;
        }
        memcpy(next, cur, hdr.row_size);
        for (int j = 0; j < nupd; j++)
        {
            const char *useval = uval[j];
            int usenull = unull[j];
            if (repcol[j] >= 0)
            {
                const char *oldsrc = "";
                if (!row_view_is_null(&desc, cur, repcol[j]))
                {
                    if (row_view_get_text(&desc, cur, repcol[j], repold, sizeof(repold)) != 0)
                    {
                        snprintf(errbuf, sizeof(errbuf), "读取 REPLACE 源列失败");
                        final_rc = -2;
                        goto done;
                    }
                    oldsrc = repold;
                }
                if (exec_replace_text(oldsrc, st->upd_rep_from[j], st->upd_rep_to[j],
                                      repnew, sizeof(repnew)) != 0)
                {
                    snprintf(errbuf, sizeof(errbuf), "REPLACE 结果过长");
                    final_rc = -2;
                    goto done;
                }
                useval = repnew;
                usenull = 0;
            }
            if (is_schema)
            {
                char e2[192];
                e2[0] = '\0';
                if (schema_encode_cell(&sch, ucol[j], useval != NULL ? useval : "",
                                       usenull, next, e2, sizeof(e2)) != 0)
                {
                    snprintf(errbuf, sizeof(errbuf), "%s",
                             e2[0] ? e2 : "列值非法");
                    final_rc = -2;
                    goto done;
                }
            }
            else if (legacy_set_cell(&desc, next, ucol[j], useval ? useval : "",
                                     usenull, errbuf, sizeof(errbuf)) != 0)
            {
                final_rc = -2;
                goto done;
            }
        }
        int pk_changed = 0;
        int64_t old_id = 0;
        int64_t new_id = 0;
        if (pkcol >= 0)
        {
            if (row_view_get_int(&desc, cur, pkcol, &old_id) != 0 ||
                row_view_get_int(&desc, next, pkcol, &new_id) != 0)
            {
                snprintf(errbuf, sizeof(errbuf), "主键值非法");
                final_rc = -2;
                goto done;
            }
            if (new_id <= 0)
            {
                snprintf(errbuf, sizeof(errbuf), "主键列 id 必须为正整数");
                final_rc = -2;
                goto done;
            }
            pk_changed = (new_id != old_id);
            if (pk_changed)
            {
                row_loc_t dup;
                int lrc = btree_lookup(pg, &hdr, new_id, &dup);
                if (lrc == 0)
                {
                    snprintf(errbuf, sizeof(errbuf), "主键已存在: %lld", (long long)new_id);
                    final_rc = -2;
                    goto done;
                }
                if (lrc < 0)
                {
                    snprintf(errbuf, sizeof(errbuf), "索引查找失败");
                    final_rc = -1;
                    goto done;
                }
            }
        }
        if (pg->write_row(pg, loc.page, loc.slot, page_slot_off(loc.slot, hdr.row_size),
                          next, hdr.row_size) != 0)
        {
            snprintf(errbuf, sizeof(errbuf), "更新失败");
            final_rc = -2;
            goto done;
        }
        if (pk_changed)
        {
            if (btree_delete(pg, &hdr, old_id) != 0 ||
                btree_insert(pg, &hdr, new_id, loc) != 0)
            {
                snprintf(errbuf, sizeof(errbuf), "主键索引同步失败");
                final_rc = -2;
                goto done;
            }
        }
        if (out) out->affected++;
    }
    if (out != NULL && out->affected > 0 && pg->log_dirty(pg) != 0)
    {
        snprintf(errbuf, sizeof(errbuf), "更新失败");
        final_rc = -2;
        goto done;
    }

done:
    free_where_cands(cands, ncand);
    if (pg != NULL)
    {
        pg->close(pg);
    }
    if (impl != NULL)
    {
        if (final_rc == 0)
        {
            if (impl->commit(impl) != 0)
            {
                final_rc = -2;
                if (out && out->err[0] == '\0') snprintf(out->err, sizeof(out->err), "提交隐式事务失败");
            }
        }
        else
        {
            (void)impl->rollback(impl);
        }
    }
    if (out != NULL && final_rc != 0)
    {
        snprintf(out->err, sizeof(out->err), "%s", errbuf[0] ? errbuf : "更新失败");
    }
    return final_rc;
}

int exec_delete_where(const char *db_path, txn_t *txn, const stmt_t *st, exec_where_out_t *out)
{
    if (out != NULL)
    {
        memset(out, 0, sizeof(*out));
    }
    txn_t *impl = NULL;
    txn_t *use = txn;
    if (use == NULL)
    {
        if (txn_begin(db_path, &impl) != 0)
        {
            if (out) snprintf(out->err, sizeof(out->err), "开启隐式事务失败");
            return -2;
        }
        use = impl;
    }
    int final_rc = 0;
    pager_t *pg = NULL;
    where_cand_t *cands = NULL;
    int ncand = 0;
    db_header_t hdr;
    row_desc_t desc;
    int pkcol = -1;
    char errbuf[256];
    errbuf[0] = '\0';

    pg = open_table(db_path, use, st->table[0] ? st->table : DEFAULT_TABLE, 1, &hdr, &desc);
    if (pg == NULL)
    {
        snprintf(errbuf, sizeof(errbuf), "表不存在或打开数据文件失败: %s", st->table);
        final_rc = -2;
        goto done;
    }
    pg->nowait = st->nowait;
    pkcol = row_desc_pk_col(&desc);

    stmt_cond_t conds[STMT_MAX_CONDS];
    memset(conds, 0, sizeof(conds));
    if (resolve_where_conds(&desc, st, conds, errbuf, sizeof(errbuf)) != 0)
    {
        final_rc = -2;
        goto done;
    }
    stmt_order_t ord[STMT_MAX_ORDER];
    int norder = 0;
    if (resolve_order_cols(&desc, st, ord, &norder, errbuf, sizeof(errbuf)) != 0)
    {
        final_rc = -2;
        goto done;
    }
    if (collect_where_cands(pg, &hdr, &desc, conds, st->cond_or, st->nconds,
                            &cands, &ncand) != 0)
    {
        snprintf(errbuf, sizeof(errbuf), "扫描数据失败");
        final_rc = -2;
        goto done;
    }
    if (out) out->matched = ncand;
    if (norder > 0 && ncand > 1)
    {
        g_sort_desc = &desc;
        g_sort_order = ord;
        g_sort_norder = norder;
        qsort(cands, (size_t)ncand, sizeof(cands[0]), where_cand_cmp);
    }
    int limit = (st->limit > 0 && st->limit < ncand) ? st->limit : ncand;
    for (int i = 0; i < limit; i++)
    {
        row_loc_t loc;
        loc.page = cands[i].page;
        loc.slot = cands[i].slot;
        if (pg->lock_row(pg, loc.page, loc.slot, LOCK_EXCLUSIVE) != 0)
        {
            snprintf(errbuf, sizeof(errbuf), "%s", lock_mgr_last_error()[0] ? lock_mgr_last_error() : "加锁失败");
            final_rc = -1;
            goto done;
        }
        long long off = db_slot_to_off(loc.page, loc.slot, hdr.row_size);
        unsigned char cur[PAGE_BODY_SIZE];
        if (off < 0 || hdr.row_size > sizeof(cur) ||
            pg->read(pg, off, cur, hdr.row_size) != 0)
        {
            snprintf(errbuf, sizeof(errbuf), "读取行失败");
            final_rc = -2;
            goto done;
        }
        if (!row_view_alive(&desc, cur) ||
            !where_stmt_match(st, &desc, cur, conds))
        {
            continue;
        }
        int64_t old_id = 0;
        if (pkcol >= 0 && row_view_get_int(&desc, cur, pkcol, &old_id) != 0)
        {
            snprintf(errbuf, sizeof(errbuf), "主键值非法");
            final_rc = -2;
            goto done;
        }
        int64_t tomb = TOMBSTONE_ID;
        int64_t old_head = (int64_t)hdr.free_slot_head;
        unsigned char tbuf[16];
        memcpy(tbuf, &tomb, 8);
        memcpy(tbuf + 8, &old_head, 8);
        if (pg->write_row(pg, loc.page, loc.slot, page_slot_off(loc.slot, hdr.row_size),
                          tbuf, hdr.row_size < 16 ? hdr.row_size : 16) != 0)
        {
            snprintf(errbuf, sizeof(errbuf), "删除失败");
            final_rc = -2;
            goto done;
        }
        hdr.free_slot_head = (uint64_t)off;
        if (db_header_store(pg, &hdr) != 0 ||
            (pkcol >= 0 && btree_delete(pg, &hdr, old_id) != 0))
        {
            snprintf(errbuf, sizeof(errbuf), "删除失败");
            final_rc = -2;
            goto done;
        }
        if (out) out->affected++;
    }
    if (out != NULL && out->affected > 0 && pg->log_dirty(pg) != 0)
    {
        snprintf(errbuf, sizeof(errbuf), "删除失败");
        final_rc = -2;
        goto done;
    }

done:
    free_where_cands(cands, ncand);
    if (pg != NULL)
    {
        pg->close(pg);
    }
    if (impl != NULL)
    {
        if (final_rc == 0)
        {
            if (impl->commit(impl) != 0)
            {
                final_rc = -2;
                if (out && out->err[0] == '\0') snprintf(out->err, sizeof(out->err), "提交隐式事务失败");
            }
        }
        else
        {
            (void)impl->rollback(impl);
        }
    }
    if (out != NULL && final_rc != 0)
    {
        snprintf(out->err, sizeof(out->err), "%s", errbuf[0] ? errbuf : "删除失败");
    }
    return final_rc;
}
int exec_insert(const char *db_path, txn_t *txn, const stmt_t *st, exec_insert_out_t *out)
{
    txn_t *impl = NULL;
    txn_t *use = txn;
    if (use == NULL)
    {
        if (txn_begin(db_path, &impl) != 0)
        {
            return -2;
        }
        use = impl;
    }
    db_header_t hdr;
    row_desc_t desc;
    pager_t *pg = open_db(db_path, use, st, 1, &hdr, &desc);
    if (pg == NULL)
    {
        EXEC_END(impl, -2, 0);
    }
    if (desc.is_schema)
    {
        fprintf(stderr, "通用表 INSERT 请走 schema 插入路径\n");
        pg->close(pg);
        EXEC_END(impl, -2, 0);
    }
    pg->nowait = st->nowait;

    /* 判重 */
    row_loc_t dup;
    int rc = btree_lookup(pg, &hdr, st->qid, &dup);
    if (rc == 0)
    {
        pg->close(pg);
        fprintf(stderr, "ID 已存在: %lld\n", (long long)st->qid);
        EXEC_END(impl, 1, 0);
    }
    if (rc < 0)
    {
        pg->close(pg);
        EXEC_END(impl, -1, 0);
    }

    uint32_t rpp = db_rows_per_page(hdr.row_size);
    int reused = 0;
    int64_t slot_off = -1;
    uint32_t page = 0;
    uint16_t slot = 0;
    uint64_t old_count = hdr.row_count;

    /* 优先复用空闲槽，否则追加到最后一个数据页（满了就新开一页） */
    int frc = db_free_pop(pg, &hdr, &slot_off);
    if (frc < 0)
    {
        pg->close(pg);
        EXEC_END(impl, -2, 0);
    }
    if (frc == 0)
    {
        if (db_off_to_slot(slot_off, hdr.row_size, &page, &slot) != 0)
        {
            pg->close(pg);
            EXEC_END(impl, -1, 0);
        }
        reused = 1;
    }
    else
    {
        uint32_t last = hdr.data_last;
        uint32_t used = 0;
        if (last != 0)
        {
            unsigned char *p = NULL;
            if (pg->get(pg, last, &p) != 0)
            {
                pg->close(pg);
                EXEC_END(impl, -2, 0);
            }
            used = page_hdr(p)->n_slots;
        }
        if (last == 0 || used >= rpp)
        {
            if (db_data_page_new(pg, &hdr, &last) != 0)
            {
                pg->close(pg);
                EXEC_END(impl, -2, 0);
            }
            used = 0;
        }
        page = last;
        slot = (uint16_t)used;
    }

    long long off = db_slot_to_off(page, slot, hdr.row_size);
    if (off < 0)
    {
        pg->close(pg);
        EXEC_END(impl, -1, 0);
    }

    if (reused)
    {
        /* v6.3：复用空闲槽走行级写路径——只取该槽的行 X 锁并记整行 UNDO_ROW，
         * 不取数据页 X 锁、不改页头（槽数不变）；空闲链指针已由 db_free_pop 写回元数据页。 */
        if (pg->lock_row(pg, page, slot, LOCK_EXCLUSIVE) != 0)
        {
            pg->close(pg);
            EXEC_END(impl, -1, 0);
        }
        int64_t probe = 0;
        if (pg->read(pg, off, &probe, sizeof(probe)) != 0)
        {
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        if (probe != TOMBSTONE_ID)
        {
            /* 空闲链读到脏数据（例如并发事务刚回滚恢复该槽）：拒绝覆盖，避免损坏原行 */
            fprintf(stderr, "空闲槽状态异常（槽位已被占用或空闲链损坏）\n");
            pg->close(pg);
            EXEC_END(impl, 1, 0);
        }
        uint32_t page_off = page_slot_off(slot, hdr.row_size);
        /* 前 16 字节（行头/空闲链指针区）与尾部分开写：与 DELETE 的 16 字节行片段撤销
         * 区间不重叠，保证同事务 删除→复用插入→回滚 能完整还原原行 */
        if (pg->write_row(pg, page, slot, page_off, st->row, 16) != 0 ||
            pg->write_row(pg, page, slot, page_off + 16, st->row + 16,
                          sizeof(student_t) - 16) != 0)
        {
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
    }
    else
    {
        /* 追加新槽：要改数据页页头（槽数 +1）与表头（行数/末页指针），仍持页 X 锁 */
        unsigned char *pp = NULL;
        if (pg->get(pg, page, &pp) != 0)
        {
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        page_hdr_t post_page = *page_hdr(pp);
        post_page.n_slots = (uint16_t)(post_page.n_slots + 1);
        /* 先准备数据页新页头与表头新计数：脏页保留在缓冲池，先写 REDO_PAGE */
        db_header_t post = hdr;
        post.row_count = old_count + 1;
        if (hdr.data_last == 0)
        {
            post.data_first = page;
            post.data_last = page;
        }
        else
        {
            post.data_last = page;
        }

        if (pg->write(pg, off, st->row, sizeof(student_t)) != 0)
        {
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        if (pg->get(pg, page, &pp) != 0)
        {
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        *page_hdr(pp) = post_page;
        if (pg->mark_dirty(pg, page) != 0)
        {
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
        hdr = post;
        if (db_header_store(pg, &hdr) != 0)
        {
            pg->close(pg);
            EXEC_END(impl, -2, 0);
        }
    }
    row_loc_t loc;
    loc.page = page;
    loc.slot = slot;
    if (btree_insert(pg, &hdr, st->qid, loc) != 0 || pg->log_dirty(pg) != 0)
    {
        /* 锁冲突（含 NOWAIT）时索引未写：不提示“重建索引”，由上层透出锁错误并回滚事务 */
        if (lock_mgr_last_error()[0] != '\0')
        {
            fprintf(stderr, "插入失败：%s\n", lock_mgr_last_error());
        }
        else
        {
            fprintf(stderr, "插入成功但索引更新失败，请重建索引\n");
        }
        pg->close(pg);
        EXEC_END(impl, -2, 0);
    }
    pg->close(pg);

    if (out != NULL)
    {
        out->reused = reused;
        out->write_off = off;
        out->old_count = old_count;
    }
    EXEC_END(impl, 0, 1);
}
