#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"
#include "record.h"
#include "stmt.h"

typedef enum
{
    COL_TEXT,
    COL_INT32,
} col_type_t;

typedef struct
{
    const char *name;
    size_t off;
    size_t size;
    col_type_t type;
} col_info_t;

static const col_info_t COLS[] = {
    {"id", offsetof(student_t, id), sizeof(((student_t *)0)->id), COL_INT32},
    {"student_no", offsetof(student_t, student_no), sizeof(((student_t *)0)->student_no), COL_TEXT},
    {"name", offsetof(student_t, name), sizeof(((student_t *)0)->name), COL_TEXT},
    {"gender", offsetof(student_t, gender), sizeof(((student_t *)0)->gender), COL_TEXT},
    {"age", offsetof(student_t, age), sizeof(((student_t *)0)->age), COL_INT32},
    {"major", offsetof(student_t, major), sizeof(((student_t *)0)->major), COL_TEXT},
    {"grade", offsetof(student_t, grade), sizeof(((student_t *)0)->grade), COL_TEXT},
    {"course", offsetof(student_t, course), sizeof(((student_t *)0)->course), COL_TEXT},
    {"score", offsetof(student_t, score), sizeof(((student_t *)0)->score), COL_INT32},
    {"email", offsetof(student_t, email), sizeof(((student_t *)0)->email), COL_TEXT},
    {"phone", offsetof(student_t, phone), sizeof(((student_t *)0)->phone), COL_TEXT},
};
#define NCOL (sizeof(COLS) / sizeof(COLS[0]))

static const col_info_t *find_col(const char *name)
{
    for (size_t i = 0; i < NCOL; i++)
    {
        if (strcmp(name, COLS[i].name) == 0)
        {
            return &COLS[i];
        }
    }
    return NULL;
}

void stmt_usage_cols(void)
{
    fprintf(stderr, "可用列: id(禁改), student_no, name, gender, age, major, grade, course, score, email, phone\n");
}

int stmt_col_index(const char *name)
{
    for (size_t i = 0; i < NCOL; i++)
    {
        if (strcmp(name, COLS[i].name) == 0)
        {
            return (int)i;
        }
    }
    return -1;
}

const char *stmt_col_name(int idx)
{
    if (idx < 0 || (size_t)idx >= NCOL)
    {
        return NULL;
    }
    return COLS[idx].name;
}

int stmt_col_is_int(int idx)
{
    if (idx < 0 || (size_t)idx >= NCOL)
    {
        return 0;
    }
    return COLS[idx].type == COL_INT32;
}

/* ---------- v7.0 第3步：执行期列名解析 ---------- */

static int resolve_col(const row_desc_t *d, const char *name, const char *ctx,
                       int *out, char *err, size_t cap)
{
    int c = row_desc_col_index(d, name);
    if (c < 0)
    {
        snprintf(err, cap, "SQL 错误：%s未知列 %s", ctx, name);
        return 1;
    }
    *out = c;
    return 0;
}

static int lex_int64(const char *s, int64_t *out)
{
    if (s == NULL || s[0] == '\0')
    {
        return 1;
    }
    char *end = NULL;
    long long v = strtoll(s, &end, 10);
    if (end == s || *end != '\0')
    {
        return 1;
    }
    *out = (int64_t)v;
    return 0;
}

static int lex_double(const char *s, double *out)
{
    if (s == NULL || s[0] == '\0')
    {
        return 1;
    }
    char *end = NULL;
    double v = strtod(s, &end);
    if (end == s || *end != '\0')
    {
        return 1;
    }
    *out = v;
    return 0;
}

int stmt_resolve_pred(const row_desc_t *d, const stmt_pred_t *in, stmt_pred_t *out,
                      char *err, size_t cap)
{
    if (d == NULL || in == NULL || out == NULL)
    {
        return 1;
    }
    if (out != in)
    {
        *out = *in;
    }
    int c = 0;
    if (resolve_col(d, in->col_name, "AND/OR ", &c, err, cap) != 0)
    {
        return 1;
    }
    uint8_t kind = d->cols[c].kind;
    if (in->op == FILT_LIKE && kind != ROW_COL_TEXT)
    {
        snprintf(err, cap, "SQL 错误：LIKE 只支持文本列");
        return 1;
    }
    out->col = c;
    out->ival = 0;
    if (kind == ROW_COL_INT)
    {
        int64_t v = 0;
        if (!in->val_num || lex_int64(in->sval, &v) != 0)
        {
            snprintf(err, cap, "SQL 错误：列 %s 需要整数，当前: %s", in->col_name, in->sval);
            return 1;
        }
        out->ival = v;
    }
    else if (kind == ROW_COL_DECIMAL)
    {
        double dv = 0.0;
        if (!in->val_num || lex_double(in->sval, &dv) != 0)
        {
            snprintf(err, cap, "SQL 错误：列 %s 需要数字，当前: %s", in->col_name, in->sval);
            return 1;
        }
    }
    return 0;
}

int stmt_resolve(stmt_t *st, const row_desc_t *d, char *err, size_t errcap)
{
    if (err != NULL && errcap > 0)
    {
        err[0] = '\0';
    }
    if (st == NULL || d == NULL)
    {
        return 1;
    }
    int c = -1;
    for (int i = 0; i < st->nproj; i++)
    {
        if (resolve_col(d, st->proj_name[i], "", &c, err, errcap) != 0)
        {
            return 1;
        }
        st->proj[i] = c;
    }
    if (st->nsel > 0)
    {
        for (int i = 0; i < st->nsel; i++)
        {
            if (!st->sel_is_agg[i])
            {
                if (resolve_col(d, st->sel_col_name[i], "", &c, err, errcap) != 0)
                {
                    return 1;
                }
                st->sel_ref[i] = c;
            }
        }
    }
    for (int i = 0; i < st->nagg; i++)
    {
        if (st->agg_col_name[i][0] == '\0')
        {
            st->agg_col[i] = -1;
            continue;
        }
        if (resolve_col(d, st->agg_col_name[i], "", &c, err, errcap) != 0)
        {
            return 1;
        }
        if ((st->agg_func[i] == AGG_SUM || st->agg_func[i] == AGG_AVG) &&
            !ROW_COL_IS_NUMERIC(d->cols[c].kind))
        {
            snprintf(err, errcap, "SQL 错误：SUM/AVG 只支持数值列");
            return 1;
        }
        st->agg_col[i] = c;
    }
    if (st->has_group)
    {
        if (resolve_col(d, st->group_col_name, "GROUP BY ", &c, err, errcap) != 0)
        {
            return 1;
        }
        st->group_col = c;
    }
    if (st->is_filter && st->where_root < 0)
    {
        if (resolve_col(d, st->filter_col_name, "WHERE ", &c, err, errcap) != 0)
        {
            return 1;
        }
        uint8_t kind = d->cols[c].kind;
        if (st->filter_op == FILT_LIKE && kind != ROW_COL_TEXT)
        {
            snprintf(err, errcap, "SQL 错误：LIKE 只支持文本列");
            return 1;
        }
        st->filter_col = c;
        st->filter_int = 0;
        if (kind == ROW_COL_INT)
        {
            int64_t v = 0;
            if (!st->filter_val_num || lex_int64(st->filter_str, &v) != 0)
            {
                snprintf(err, errcap, "SQL 错误：列 %s 需要整数，当前: %s",
                         st->filter_col_name, st->filter_str);
                return 1;
            }
            st->filter_int = v;
        }
        else if (kind == ROW_COL_DECIMAL)
        {
            double dv = 0.0;
            if (!st->filter_val_num || lex_double(st->filter_str, &dv) != 0)
            {
                snprintf(err, errcap, "SQL 错误：列 %s 需要数字，当前: %s",
                         st->filter_col_name, st->filter_str);
                return 1;
            }
        }
    }
    if (st->has_pred2)
    {
        stmt_pred_t rp;
        if (stmt_resolve_pred(d, &st->pred2, &rp, err, errcap) != 0)
        {
            return 1;
        }
        st->pred2 = rp;
    }
    if (st->having.active)
    {
        stmt_having_t *h = &st->having;
        if (h->col_name[0] == '\0')
        {
            h->col = -1;
        }
        else
        {
            if (resolve_col(d, h->col_name, "HAVING ", &c, err, errcap) != 0)
            {
                return 1;
            }
            if ((h->func == AGG_SUM || h->func == AGG_AVG) &&
                !ROW_COL_IS_NUMERIC(d->cols[c].kind))
            {
                snprintf(err, errcap, "SQL 错误：SUM/AVG 只支持数值列");
                return 1;
            }
            h->col = c;
        }
        int is_mm = (h->func == AGG_MIN || h->func == AGG_MAX);
        h->text_val = (is_mm && h->col >= 0 && d->cols[h->col].kind == ROW_COL_TEXT) ? 1 : 0;
        if (h->text_val)
        {
            snprintf(h->sval, sizeof(h->sval), "%s", h->raw_val);
        }
        else
        {
            if (!h->raw_is_num || lex_double(h->raw_val, &h->dval) != 0)
            {
                snprintf(err, errcap, "SQL 错误：HAVING 阈值须为数字");
                return 1;
            }
        }
    }
    for (int i = 0; i < st->norder; i++)
    {
        stmt_order_t *o = &st->order[i];
        if (o->order_is_agg)
        {
            o->col = -1;
            if (o->agg_col_name[0] == '\0')
            {
                o->order_agg_col = -1;
                continue;
            }
            if (resolve_col(d, o->agg_col_name, "ORDER BY ", &c, err, errcap) != 0)
            {
                return 1;
            }
            if ((o->order_agg_func == AGG_SUM || o->order_agg_func == AGG_AVG) &&
                !ROW_COL_IS_NUMERIC(d->cols[c].kind))
            {
                snprintf(err, errcap, "SQL 错误：SUM/AVG 只支持数值列");
                return 1;
            }
            o->order_agg_col = c;
        }
        else
        {
            if (resolve_col(d, o->col_name, "ORDER BY ", &c, err, errcap) != 0)
            {
                return 1;
            }
            o->col = c;
            o->order_agg_col = -1;
        }
    }
    return 0;
}

/* id 字符串校验（delete/insert 要求 id > 0） */
static int check_qid(const char *id_str, int positive, int64_t *out)
{
    int64_t qid = 0;
    if (!parse_id(id_str, &qid) || (positive && qid <= 0))
    {
        fprintf(stderr, "ID 非法: %s\n", id_str);
        return 1;
    }
    *out = qid;
    return 0;
}

int stmt_parse_query(const char *id_str, stmt_t *out)
{
    memset(out, 0, sizeof(*out));
    out->type = STMT_QUERY;
    out->has_where = 1;
    return check_qid(id_str, 0, &out->qid);
}

int stmt_parse_query_all(stmt_t *out)
{
    memset(out, 0, sizeof(*out));
    out->type = STMT_QUERY;
    out->has_where = 0;
    out->qid = 0;
    return 0;
}

int stmt_parse_range(int64_t lo, int has_hi, int64_t hi, int limit, stmt_t *out)
{
    if (limit < 0)
    {
        fprintf(stderr, "LIMIT 非法: %d\n", limit);
        return 1;
    }
    memset(out, 0, sizeof(*out));
    out->type = STMT_QUERY;
    out->has_where = 1;
    out->is_range = 1;
    out->qid = lo;
    out->has_hi = has_hi;
    out->qid_hi = hi;
    out->limit = limit;
    return 0;
}

int stmt_parse_delete(const char *id_str, stmt_t *out)
{
    memset(out, 0, sizeof(*out));
    out->type = STMT_DELETE;
    return check_qid(id_str, 1, &out->qid);
}

int stmt_parse_update_raw(const char *id_str, const char *column,
                          const char *value, int is_null, stmt_t *out)
{
    memset(out, 0, sizeof(*out));
    out->type = STMT_UPDATE;
    if (check_qid(id_str, 1, &out->qid) != 0)
    {
        return 1;
    }
    snprintf(out->upd_col_name, sizeof(out->upd_col_name), "%s", column != NULL ? column : "");
    snprintf(out->upd_val, sizeof(out->upd_val), "%s", value != NULL ? value : "");
    out->upd_is_null = is_null ? 1 : 0;
    return 0;
}

int stmt_parse_update(const char *id_str, const char *column,
                      const char *value, stmt_t *out)
{
    memset(out, 0, sizeof(*out));
    out->type = STMT_UPDATE;
    if (check_qid(id_str, 1, &out->qid) != 0)
    {
        return 1;
    }
    const col_info_t *col = find_col(column);
    if (col == NULL)
    {
        fprintf(stderr, "未知列: %s\n", column);
        stmt_usage_cols();
        return 1;
    }
    if (strcmp(column, "id") == 0)
    {
        fprintf(stderr, "id 列禁止修改（会破坏索引顺序）\n");
        return 1;
    }
    if (col->size > sizeof(out->assign.val))
    {
        fprintf(stderr, "内部错误：列宽超出缓冲\n");
        return 1;
    }
    out->assign.off = col->off;
    out->assign.size = col->size;
    if (col->type == COL_INT32)
    {
        char *end = NULL;
        long v = strtol(value, &end, 10);
        if (end == value || *end != '\0')
        {
            fprintf(stderr, "列 %s 需要整数，当前: %s\n", column, value);
            return 1;
        }
        if (v > INT32_MAX || v < INT32_MIN)
        {
            fprintf(stderr, "列 %s 数值越界: %s\n", column, value);
            return 1;
        }
        int32_t i32 = (int32_t)v;
        memset(out->assign.val, 0, col->size);
        memcpy(out->assign.val, &i32, col->size);
    }
    else
    {
        memset(out->assign.val, 0, col->size);
        strncpy((char *)out->assign.val, value, col->size - 1);
    }
    return 0;
}

/* 列序与 import.c 的表头一致 */
enum
{
    C_ID = 0,
    C_STUDENT_NO = 1,
    C_NAME = 2,
    C_GENDER = 3,
    C_AGE = 4,
    C_MAJOR = 5,
    C_GRADE = 6,
    C_COURSE = 7,
    C_SCORE = 8,
    C_EMAIL = 9,
    C_PHONE = 10,
    C_NCOL = 11
};

static void set_text(char *dst, size_t cap, const char *v)
{
    strncpy(dst, v, cap - 1);
    dst[cap - 1] = '\0';
}

static int strict_i32(const char *v, const char *col, int32_t *out)
{
    char *end = NULL;
    long x = strtol(v, &end, 10);
    if (end == v || *end != '\0')
    {
        fprintf(stderr, "列 %s 需要整数，当前: %s\n", col, v);
        return 0;
    }
    if (x > INT32_MAX || x < INT32_MIN)
    {
        fprintf(stderr, "列 %s 数值越界: %s\n", col, v);
        return 0;
    }
    *out = (int32_t)x;
    return 1;
}

int stmt_parse_insert(const char *csv_line, stmt_t *out)
{
    memset(out, 0, sizeof(*out));
    out->type = STMT_INSERT;
    size_t len = strlen(csv_line);
    char v[256];
    student_t *nr = (student_t *)out->row;

    int64_t qid = 0;
    if (!csv_value(csv_line, len, C_ID, v, sizeof(v)) ||
        !parse_id(v, &qid) || qid <= 0)
    {
        fprintf(stderr, "ID 非法: %s\n", v);
        return 1;
    }
    memset(nr, 0, sizeof(*nr));
    nr->id = qid;
    out->qid = qid;
    if (!csv_value(csv_line, len, C_STUDENT_NO, v, sizeof(v)))
    {
        goto missing;
    }
    set_text(nr->student_no, sizeof(nr->student_no), v);
    if (!csv_value(csv_line, len, C_NAME, v, sizeof(v)))
    {
        goto missing;
    }
    set_text(nr->name, sizeof(nr->name), v);
    if (!csv_value(csv_line, len, C_GENDER, v, sizeof(v)))
    {
        goto missing;
    }
    set_text(nr->gender, sizeof(nr->gender), v);
    if (!csv_value(csv_line, len, C_AGE, v, sizeof(v)))
    {
        goto missing;
    }
    if (!strict_i32(v, "age", &nr->age))
    {
        return 1;
    }
    if (!csv_value(csv_line, len, C_MAJOR, v, sizeof(v)))
    {
        goto missing;
    }
    set_text(nr->major, sizeof(nr->major), v);
    if (!csv_value(csv_line, len, C_GRADE, v, sizeof(v)))
    {
        goto missing;
    }
    set_text(nr->grade, sizeof(nr->grade), v);
    if (!csv_value(csv_line, len, C_COURSE, v, sizeof(v)))
    {
        goto missing;
    }
    set_text(nr->course, sizeof(nr->course), v);
    if (!csv_value(csv_line, len, C_SCORE, v, sizeof(v)))
    {
        goto missing;
    }
    if (!strict_i32(v, "score", &nr->score))
    {
        return 1;
    }
    if (!csv_value(csv_line, len, C_EMAIL, v, sizeof(v)))
    {
        goto missing;
    }
    set_text(nr->email, sizeof(nr->email), v);
    if (!csv_value(csv_line, len, C_PHONE, v, sizeof(v)))
    {
        goto missing;
    }
    set_text(nr->phone, sizeof(nr->phone), v);
    out->has_row = 1;
    return 0;

missing:
    fprintf(stderr, "CSV 行缺少列（需要 %d 列：id,student_no,name,gender,age,major,grade,course,score,email,phone）\n", C_NCOL);
    return 1;
}
