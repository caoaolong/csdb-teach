#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"
#include "page.h"
#include "pager.h"
#include "record.h"
#include "schema.h"
#include "wal.h"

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
    unsigned short mask = (unsigned short)(row[1] | ((unsigned short)row[2] << 8));
    size_t pos = 0;
    out[0] = '\0';
    for (int i = 0; i < (int)s->ncols; i++)
    {
        const gcol_def_t *c = &s->cols[i];
        if (i > 0)
        {
            if (pos + 1 >= cap)
            {
                return -1;
            }
            out[pos++] = ',';
        }
        if (mask & (1u << i))
        {
            continue; /* NULL 输出空字段 */
        }
        char raw[1025];
        size_t w = c->width;
        if (w >= sizeof(raw))
        {
            w = sizeof(raw) - 1;
        }
        memcpy(raw, row + c->off, w);
        raw[w] = '\0';
        char esc[2060];
        csv_escape(raw, esc, sizeof(esc));
        size_t el = strlen(esc);
        if (pos + el + 1 > cap)
        {
            return -1;
        }
        memcpy(out + pos, esc, el);
        pos += el;
        out[pos] = '\0';
    }
    return 0;
}

int schema_store(pager_t *pg, uint32_t meta_page, const table_schema_t *s)
{
    if (meta_page == 0 || s == NULL)
    {
        return -1;
    }
    return pager_write(pg, (int64_t)meta_page * (int64_t)PAGE_SIZE + TABLE_SCHEMA_OFF,
                       s, sizeof(*s));
}

int schema_load(pager_t *pg, uint32_t meta_page, table_schema_t *out)
{
    if (meta_page == 0 || out == NULL)
    {
        return -1;
    }
    if (pager_read(pg, (int64_t)meta_page * (int64_t)PAGE_SIZE + TABLE_SCHEMA_OFF,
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
            if (pager_get(pg, last, &p) != 0)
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
    if (pager_get(pg, page, &pp) != 0)
    {
        return -1;
    }
    page_hdr_t post_page = *page_hdr(pp);
    if (!reused)
    {
        post_page.n_slots = (uint16_t)(post_page.n_slots + 1);
    }
    db_header_t post = *hdr;
    if (!reused)
    {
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
    }

    /* 先写 WAL：整行 + 数据页页头 + 元数据页（无索引，不需要索引 WAL） */
    if (wal_cell(db_path, txn_id, off, row, hdr->row_size) != 0 ||
        wal_cell(db_path, txn_id, (int64_t)page * (int64_t)PAGE_SIZE, &post_page,
                 sizeof(post_page)) != 0 ||
        wal_head(db_path, txn_id, hdr->meta_page, &post, sizeof(post)) != 0)
    {
        return -2;
    }

    if (pager_write(pg, off, row, hdr->row_size) != 0)
    {
        return -1;
    }
    if (pager_get(pg, page, &pp) != 0)
    {
        return -1;
    }
    *page_hdr(pp) = post_page;
    if (pager_mark_dirty(pg, page) != 0)
    {
        return -1;
    }
    *hdr = post;
    if (db_header_store(pg, hdr) != 0 || pager_flush(pg) != 0)
    {
        return -1;
    }
    if (txn_id == 0 && wal_checkpoint(db_path) != 0)
    {
        return -2;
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
        if (pager_get(pg, page, &p) != 0)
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