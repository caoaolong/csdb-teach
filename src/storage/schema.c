#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "btree.h"
#include "engine.h"
#include "lock.h"
#include "page.h"
#include "pager.h"
#include "record.h"
#include "rowview.h"
#include "schema.h"
#include "redo.h"

/* 行宽下限：空闲槽链的 next 指针借用行内 [8,16)，行宽小于 16 会越界到下一槽 */
#define GEN_ROW_MIN 16

static int dec_width(int p, int s)
{
    /* 整数位 p-s（至少 1 位 0）+ 小数点（s>0）+ 小数 s 位 + 符号位 */
    return p + 1 + (s > 0 ? 1 : 0);
}

void schema_type_name(const gcol_def_t *c, char *out, size_t cap)
{
    switch ((gcol_type_t)c->type)
    {
    case GCOL_DECIMAL:
        snprintf(out, cap, "decimal(%u,%u)", (unsigned)c->arg1, (unsigned)c->arg2);
        break;
    case GCOL_INT:
        snprintf(out, cap, "int");
        break;
    case GCOL_VARCHAR:
        snprintf(out, cap, "varchar(%u)", (unsigned)c->arg1);
        break;
    case GCOL_CHAR:
        snprintf(out, cap, "char(%u)", (unsigned)c->arg1);
        break;
    case GCOL_DATE:
        snprintf(out, cap, "date");
        break;
    default:
        snprintf(out, cap, "unknown");
        break;
    }
}

int schema_from_coldefs(table_schema_t *out, const gcol_def_t *defs, int ncols,
                        char *err, size_t errcap)
{
    if (out == NULL || defs == NULL)
    {
        return -1;
    }
    if (ncols <= 0 || ncols > GEN_MAX_COLS)
    {
        if (err != NULL && errcap > 0)
        {
            snprintf(err, errcap, "列数须在 1..%d 之间", GEN_MAX_COLS);
        }
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->magic = TABLE_SCHEMA_MAGIC;
    out->version = 1;
    out->ncols = (uint8_t)ncols;
    out->row_hdr = GEN_ROW_HDR;

    uint32_t off = GEN_ROW_HDR;
    for (int i = 0; i < ncols; i++)
    {
        gcol_def_t c;
        memset(&c, 0, sizeof(c));
        c = defs[i];
        c.name[GEN_NAME_LEN - 1] = '\0';
        c.dflt[GEN_DEFAULT_LEN - 1] = '\0';
        if (c.name[0] == '\0')
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "第 %d 列缺少列名", i + 1);
            }
            return -1;
        }
        for (int j = 0; j < i; j++)
        {
            if (strcmp(out->cols[j].name, c.name) == 0)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列名重复: %s", c.name);
                }
                return -1;
            }
        }
        /* v7.0 主键约定：名为 id 的列必须是 int，并被视为主键（强制 NOT NULL） */
        if (strcmp(c.name, "id") == 0)
        {
            if (c.type != GCOL_INT)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "主键列 id 必须是 int 类型（列 id 的类型为 %s）",
                             c.type == GCOL_DECIMAL ? "decimal"
                             : c.type == GCOL_VARCHAR ? "varchar"
                             : c.type == GCOL_CHAR ? "char"
                             : c.type == GCOL_DATE ? "date" : "其他");
                }
                return -1;
            }
            c.not_null = 1;
        }
        int w = 0;
        switch ((gcol_type_t)c.type)
        {
        case GCOL_DECIMAL:
            if (c.arg1 < 1 || c.arg1 > 18 || c.arg2 > c.arg1)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列 %s 的 decimal 精度非法（要求 1<=p<=18, 0<=s<=p）",
                             c.name);
                }
                return -1;
            }
            w = dec_width((int)c.arg1, (int)c.arg2);
            break;
        case GCOL_INT:
            c.arg1 = 0;
            c.arg2 = 0;
            w = 11; /* INT32_MIN 到 INT32_MAX 最长 11 字符（含负号） */
            break;
        case GCOL_VARCHAR:
        case GCOL_CHAR:
            if (c.arg1 < 1 || c.arg1 > 1024)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列 %s 的长度非法 %u", c.name, (unsigned)c.arg1);
                }
                return -1;
            }
            c.arg2 = 0;
            w = (int)c.arg1;
            break;
        case GCOL_DATE:
            c.arg1 = 0;
            c.arg2 = 0;
            w = 10;
            break;
        default:
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 的类型不支持", c.name);
            }
            return -1;
        }
        if (off + (uint32_t)w > PAGE_BODY_SIZE)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "行宽超出单页容量（列太多或 varchar 太长）");
            }
            return -1;
        }
        c.width = (uint16_t)w;
        c.off = (uint16_t)off;
        out->cols[i] = c;
        off += (uint32_t)w;
    }
    if (off < GEN_ROW_MIN)
    {
        off = GEN_ROW_MIN;
    }
    out->row_size = (uint16_t)off;
    return 0;
}

int schema_col_index(const table_schema_t *s, const char *name)
{
    if (s == NULL || name == NULL)
    {
        return -1;
    }
    for (int i = 0; i < (int)s->ncols; i++)
    {
        if (strcmp(s->cols[i].name, name) == 0)
        {
            return i;
        }
    }
    return -1;
}

int schema_pk_col(const table_schema_t *s)
{
    int col = schema_col_index(s, "id");
    if (col < 0 || s->cols[col].type != GCOL_INT)
    {
        return -1;
    }
    return col;
}

/* 十进制文本按 decimal(p,s) 规范化到 out（如 '800' -> '800.00'，'7369' -> '7369'）。
 * 成功 0；非法返回 -1。 */
static int parse_decimal(const char *text, int p, int s, char *out, size_t cap)
{
    const char *q = text;
    while (*q == ' ' || *q == '\t')
    {
        q++;
    }
    int neg = 0;
    if (*q == '-')
    {
        neg = 1;
        q++;
    }
    else if (*q == '+')
    {
        q++;
    }
    const char *ip = q;
    while (isdigit((unsigned char)*q))
    {
        q++;
    }
    size_t ilen = (size_t)(q - ip);
    if (ilen == 0)
    {
        return -1;
    }
    const char *fp = NULL;
    size_t flen = 0;
    if (*q == '.')
    {
        q++;
        fp = q;
        while (isdigit((unsigned char)*q))
        {
            q++;
        }
        flen = (size_t)(q - fp);
    }
    if (*q != '\0')
    {
        return -1;
    }
    if ((int)ilen > p - s)
    {
        return -1;
    }
    if ((int)flen > s)
    {
        /* 多出的低位必须全为 0（教学版不做四舍五入） */
        if (flen > (size_t)s)
        {
            for (size_t i = (size_t)s; i < flen; i++)
            {
                if (fp[i] != '0')
                {
                    return -1;
                }
            }
        }
    }
    /* 输出：符号 + 整数位 + '.' + s 位小数 */
    size_t pos = 0;
    int n = snprintf(out + pos, cap - pos, "%s%.*s", neg ? "-" : "", (int)ilen, ip);
    if (n < 0 || (size_t)n >= cap - pos)
    {
        return -1;
    }
    pos += (size_t)n;
    if (s > 0)
    {
        n = snprintf(out + pos, cap - pos, ".");
        if (n < 0 || (size_t)n >= cap - pos)
        {
            return -1;
        }
        pos += (size_t)n;
        for (int i = 0; i < s; i++)
        {
            char ch = (i < (int)flen) ? fp[i] : '0';
            if (pos + 1 >= cap)
            {
                return -1;
            }
            out[pos++] = ch;
        }
    }
    if (pos >= cap)
    {
        return -1;
    }
    out[pos] = '\0';
    return 0;
}

static int valid_date(const char *v, char *out, size_t cap)
{
    size_t n = strlen(v);
    if (n < 10)
    {
        return -1;
    }
    if (v[4] != '-' || v[7] != '-')
    {
        return -1;
    }
    for (int i = 0; i < 10; i++)
    {
        if (i == 4 || i == 7)
        {
            continue;
        }
        if (!isdigit((unsigned char)v[i]))
        {
            return -1;
        }
    }
    if (n > 10)
    {
        /* 允许 'YYYY-MM-DD 00:00:00' 形式，取日期部分 */
        if (v[10] != ' ')
        {
            return -1;
        }
    }
    int mon = (v[5] - '0') * 10 + (v[6] - '0');
    int day = (v[8] - '0') * 10 + (v[9] - '0');
    if (mon < 1 || mon > 12 || day < 1 || day > 31)
    {
        return -1;
    }
    if (cap < 11)
    {
        return -1;
    }
    memcpy(out, v, 10);
    out[10] = '\0';
    return 0;
}

int schema_encode_cell(const table_schema_t *s, int col, const char *val, int is_null,
                       unsigned char *row, char *err, size_t errcap)
{
    if (s == NULL || row == NULL || s->magic != TABLE_SCHEMA_MAGIC ||
        col < 0 || col >= (int)s->ncols)
    {
        if (err != NULL && errcap > 0)
        {
            snprintf(err, errcap, "列下标非法");
        }
        return -1;
    }
    const gcol_def_t *c = &s->cols[col];
    unsigned char *dst = row + c->off;
    unsigned short mask = (unsigned short)(row[1] | ((unsigned short)row[2] << 8));
    if (is_null)
    {
        if (c->not_null)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 为 NOT NULL，不能设为 NULL", c->name);
            }
            return -1;
        }
        mask = (unsigned short)(mask | (1u << col));
        memset(dst, 0, c->width);
        row[1] = (unsigned char)(mask & 0xffu);
        row[2] = (unsigned char)((mask >> 8) & 0xffu);
        return 0;
    }
    if (val == NULL)
    {
        if (err != NULL && errcap > 0)
        {
            snprintf(err, errcap, "列 %s 缺少值", c->name);
        }
        return -1;
    }
    char tmp[128];
    switch ((gcol_type_t)c->type)
    {
    case GCOL_DECIMAL:
        if (parse_decimal(val, (int)c->arg1, (int)c->arg2, tmp, sizeof(tmp)) != 0)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 的值 %s 不符合 decimal(%u,%u)",
                         c->name, val, (unsigned)c->arg1, (unsigned)c->arg2);
            }
            return -1;
        }
        break;
    case GCOL_INT:
    {
        char *end = NULL;
        long long x = strtoll(val, &end, 10);
        if (end == val || *end != '\0' || x > INT32_MAX || x < INT32_MIN)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 需要整数，当前: %s", c->name, val);
            }
            return -1;
        }
        snprintf(tmp, sizeof(tmp), "%lld", x);
        break;
    }
    case GCOL_VARCHAR:
    case GCOL_CHAR:
        snprintf(tmp, sizeof(tmp), "%s", val);
        break;
    case GCOL_DATE:
        if (valid_date(val, tmp, sizeof(tmp)) != 0)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 需要日期 YYYY-MM-DD，当前: %s", c->name, val);
            }
            return -1;
        }
        break;
    default:
        return -1;
    }
    size_t len = strlen(tmp);
    if (len > c->width)
    {
        if (err != NULL && errcap > 0)
        {
            snprintf(err, errcap, "列 %s 的值过长（上限 %u 字节）: %s", c->name,
                     (unsigned)c->width, val);
        }
        return -1;
    }
    memcpy(dst, tmp, len);
    memset(dst + len, 0, c->width - len);
    mask = (unsigned short)(mask & ~(1u << col));
    row[1] = (unsigned char)(mask & 0xffu);
    row[2] = (unsigned char)((mask >> 8) & 0xffu);
    return 0;
}

int schema_encode_row(const table_schema_t *s, const char *const *vals,
                      unsigned short null_mask, int nvals,
                      unsigned char *row, size_t row_cap, char *err, size_t errcap)
{
    if (s == NULL || row == NULL || s->magic != TABLE_SCHEMA_MAGIC)
    {
        return -1;
    }
    if (row_cap < s->row_size)
    {
        return -1;
    }
    if (nvals != (int)s->ncols)
    {
        if (err != NULL && errcap > 0)
        {
            snprintf(err, errcap, "列数不匹配：表有 %u 列，VALUES 给了 %d 个",
                     (unsigned)s->ncols, nvals);
        }
        return -1;
    }
    memset(row, 0, s->row_size);
    row[0] = 1; /* 存活标志 */

    for (int i = 0; i < (int)s->ncols; i++)
    {
        const gcol_def_t *c = &s->cols[i];
        unsigned char *dst = row + c->off;
        int is_null = (null_mask & (1u << i)) ? 1 : 0;
        if (is_null)
        {
            if (c->not_null)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列 %s 为 NOT NULL，不能插入 NULL", c->name);
                }
                return -1;
            }
            /* NULL：位图标记，列区保持全 0 */
            continue;
        }
        const char *v = (vals != NULL) ? vals[i] : NULL;
        if (v == NULL)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 缺少值", c->name);
            }
            return -1;
        }
        char tmp[128];
        switch ((gcol_type_t)c->type)
        {
        case GCOL_DECIMAL:
            if (parse_decimal(v, (int)c->arg1, (int)c->arg2, tmp, sizeof(tmp)) != 0)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列 %s 的值 %s 不符合 decimal(%u,%u)",
                             c->name, v, (unsigned)c->arg1, (unsigned)c->arg2);
                }
                return -1;
            }
            break;
        case GCOL_INT:
        {
            char *end = NULL;
            long long x = strtoll(v, &end, 10);
            if (end == v || *end != '\0' || x > INT32_MAX || x < INT32_MIN)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列 %s 需要整数，当前: %s", c->name, v);
                }
                return -1;
            }
            snprintf(tmp, sizeof(tmp), "%lld", x);
            break;
        }
        case GCOL_VARCHAR:
        case GCOL_CHAR:
            snprintf(tmp, sizeof(tmp), "%s", v);
            break;
        case GCOL_DATE:
            if (valid_date(v, tmp, sizeof(tmp)) != 0)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列 %s 需要日期 YYYY-MM-DD，当前: %s", c->name, v);
                }
                return -1;
            }
            break;
        default:
            return -1;
        }
        size_t len = strlen(tmp);
        if (len > c->width)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 的值过长（上限 %u 字节）: %s", c->name,
                         (unsigned)c->width, v);
            }
            return -1;
        }
        memcpy(dst, tmp, len);
        memset(dst + len, 0, c->width - len);
    }

    row[1] = (unsigned char)(null_mask & 0xffu);
    row[2] = (unsigned char)((null_mask >> 8) & 0xffu);
    return 0;
}

int schema_row_to_csv(const table_schema_t *s, const unsigned char *row,
                      char *out, size_t cap)
{
    if (s == NULL || row == NULL || out == NULL || cap == 0)
    {
        return -1;
    }
    /* v7.0：统一由行视图格式化（与学生表共用同一套 NULL/整数/文本转义规则） */
    row_desc_t d;
    if (row_desc_schema(&d, s) != 0)
    {
        return -1;
    }
    return row_view_to_csv(&d, row, out, cap);
}

int schema_store(pager_t *pg, uint32_t meta_page, const table_schema_t *s)
{
    if (meta_page == 0 || s == NULL)
    {
        return -1;
    }
    return pg->write(pg, (int64_t)meta_page * (int64_t)PAGE_SIZE + TABLE_SCHEMA_OFF,
                       s, sizeof(*s));
}

int schema_load(pager_t *pg, uint32_t meta_page, table_schema_t *out)
{
    if (meta_page == 0 || out == NULL)
    {
        return -1;
    }
    if (pg->read(pg, (int64_t)meta_page * (int64_t)PAGE_SIZE + TABLE_SCHEMA_OFF,
                   out, sizeof(*out)) != 0)
    {
        return -1;
    }
    if (out->magic != TABLE_SCHEMA_MAGIC || out->version != 1 ||
        out->ncols == 0 || out->ncols > GEN_MAX_COLS)
    {
        return -1;
    }
    return 0;
}

int genrow_insert(const char *db_path, uint32_t txn_id, pager_t *pg, db_header_t *hdr,
                  const table_schema_t *s, const char *const *vals,
                  unsigned short null_mask, int nvals,
                  gen_insert_out_t *out, char *err, size_t errcap)
{
    if (pg == NULL || hdr == NULL || s == NULL)
    {
        return -1;
    }
    unsigned char row[PAGE_BODY_SIZE];
    if (s->row_size > PAGE_BODY_SIZE)
    {
        return -1;
    }
    if (schema_encode_row(s, vals, null_mask, nvals, row, sizeof(row), err, errcap) != 0)
    {
        return 1;
    }
    if (hdr->row_size != s->row_size)
    {
        if (err != NULL && errcap > 0)
        {
            snprintf(err, errcap, "表 schema 与元数据行宽不一致（%u vs %u）",
                     (unsigned)hdr->row_size, (unsigned)s->row_size);
        }
        return -1;
    }

    /* v7.0 主键索引：名为 id 的 int 列是主键。先校验并判重，再分配槽位/写行，
     * 最后把 (key -> page,slot) 插入内嵌 B+ 树（与 hdr->index_root/index_height 同步落盘）。 */
    int pk = schema_pk_col(s);
    int64_t key = 0;
    if (pk >= 0)
    {
        row_desc_t d;
        if (row_desc_schema(&d, s) != 0)
        {
            return -1;
        }
        if (row_view_get_int(&d, row, pk, &key) != 0 || row_view_is_null(&d, row, pk))
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "主键列 id 不能为 NULL");
            }
            return 1;
        }
        if (key <= 0)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "主键列 id 必须为正整数");
            }
            return 1;
        }
        row_loc_t dup;
        int lrc = btree_lookup(pg, hdr, key, &dup);
        if (lrc == 0)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "主键已存在: %lld", (long long)key);
            }
            return 1;
        }
        if (lrc < 0)
        {
            return -1;
        }
    }

    uint32_t rpp = db_rows_per_page(hdr->row_size);
    int reused = 0;
    int64_t slot_off = -1;
    uint32_t page = 0;
    uint16_t slot = 0;
    uint64_t old_count = hdr->row_count;

    /* 优先复用空闲槽，否则追加到最后一个数据页（满了就新开一页） */
    int frc = db_free_pop(pg, hdr, &slot_off);
    if (frc < 0)
    {
        return -1;
    }
    if (frc == 0)
    {
        if (db_off_to_slot(slot_off, hdr->row_size, &page, &slot) != 0)
        {
            return -1;
        }
        reused = 1;
    }
    else
    {
        uint32_t last = hdr->data_last;
        uint32_t used = 0;
        if (last != 0)
        {
            unsigned char *p = NULL;
            if (pg->get(pg, last, &p) != 0)
            {
                return -1;
            }
            used = page_hdr(p)->n_slots;
        }
        if (last == 0 || used >= rpp)
        {
            if (db_data_page_new(pg, hdr, &last) != 0)
            {
                return -1;
            }
            used = 0;
        }
        page = last;
        slot = (uint16_t)used;
    }

    long long off = db_slot_to_off(page, slot, hdr->row_size);
    if (off < 0)
    {
        return -1;
    }

    unsigned char *pp = NULL;
    if (reused)
    {
        /* v7.0 第4步：复用空闲槽走行级写路径——只取该槽的行 X 锁并记整行 UNDO_ROW，
         * 不取数据页 X 锁、不改页头（槽数不变）；空闲链指针已由 db_free_pop 写回元数据页。 */
        if (pg->lock_row(pg, page, slot, LOCK_EXCLUSIVE) != 0)
        {
            return -1;
        }
        unsigned char probe = 0;
        if (pg->read(pg, off, &probe, 1) != 0)
        {
            return -1;
        }
        if (probe == 1)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "空闲槽状态异常（槽位已被占用或空闲链损坏）");
            }
            return 1;
        }
        /* 分两段写：前 16 字节（行头/空闲链指针区）与尾部列区。DELETE 只改过前 16 字节，
         * 分开写可让同事务 删除→复用→回滚 的前像按不重叠区间各自还原（整行写会因
         * 重叠区间的撤销记录顺序覆盖导致还原出的仍是墓碑）。 */
        uint32_t slot_off = page_slot_off(slot, hdr->row_size);
        if (pg->write_row(pg, page, slot, slot_off, row, 16) != 0)
        {
            return -1;
        }
        if (hdr->row_size > 16 &&
            pg->write_row(pg, page, slot, slot_off + 16, row + 16, hdr->row_size - 16) != 0)
        {
            return -1;
        }
    }
    else
    {
        if (pg->get(pg, page, &pp) != 0)
        {
            return -1;
        }
        page_hdr_t post_page = *page_hdr(pp);
        post_page.n_slots = (uint16_t)(post_page.n_slots + 1);
        db_header_t post = *hdr;
        post.row_count = old_count + 1;
        if (post.data_last == 0)
        {
            post.data_first = page;
            post.data_last = page;
        }
        else
        {
            post.data_last = page;
        }

        if (pg->write(pg, off, row, hdr->row_size) != 0)
        {
            return -1;
        }
        if (pg->get(pg, page, &pp) != 0)
        {
            return -1;
        }
        *page_hdr(pp) = post_page;
        if (pg->mark_dirty(pg, page) != 0)
        {
            return -1;
        }
        *hdr = post;
        if (db_header_store(pg, hdr) != 0)
        {
            return -1;
        }
    }
    if (pk >= 0)
    {
        row_loc_t loc;
        loc.page = page;
        loc.slot = slot;
        if (btree_insert(pg, hdr, key, loc) != 0)
        {
            return -1;
        }
    }
    if (pg->log_dirty(pg) != 0)
    {
        return -1;
    }
    if (txn_id == 0)
    {
        (void)redo_maybe_checkpoint(db_path);
    }

    if (out != NULL)
    {
        out->row_count_before = old_count;
        out->reused = reused;
        out->write_off = off;
    }
    return 0;
}

int genrow_scan_csv(pager_t *pg, const db_header_t *hdr, const table_schema_t *s,
                    int limit, gen_csv_cb cb, void *ctx)
{
    if (pg == NULL || hdr == NULL || s == NULL || cb == NULL)
    {
        return -1;
    }
    if (hdr->row_size != s->row_size || hdr->row_size == 0)
    {
        return -1;
    }
    uint32_t page = hdr->data_first;
    uint32_t rpp = db_rows_per_page(hdr->row_size);
    int emitted = 0;
    uint32_t guard = 0;
    while (page != 0)
    {
        if (++guard > 100000u)
        {
            return -1; /* 页链成环 */
        }
        unsigned char *p = NULL;
        if (pg->get(pg, page, &p) != 0)
        {
            return -1;
        }
        const page_hdr_t *h = page_hdr_c(p);
        if (h->page_type != PT_DATA)
        {
            return -1;
        }
        uint32_t n = h->n_slots;
        if (n > rpp)
        {
            return -1;
        }
        for (uint32_t i = 0; i < n; i++)
        {
            const unsigned char *row = p + PAGE_BODY_OFF + (size_t)i * hdr->row_size;
            if (row[0] != 1)
            {
                continue; /* 墓碑/空闲槽 */
            }
            char line[2048];
            if (schema_row_to_csv(s, row, line, sizeof(line)) != 0)
            {
                return -1;
            }
            if (cb(line, ctx) != 0)
            {
                return 0; /* 回调提前结束视为成功 */
            }
            emitted++;
            if (limit > 0 && emitted >= limit)
            {
                return 0;
            }
        }
        page = h->next_page;
    }
    return 0;
}