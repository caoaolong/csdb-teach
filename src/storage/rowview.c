#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"
#include "page.h"
#include "rowview.h"

static void set_col(row_desc_t *d, int i, const char *name, uint8_t kind, int nullable,
                    size_t off, size_t width)
{
    row_col_t *c = &d->cols[i];
    memset(c, 0, sizeof(*c));
    snprintf(c->name, sizeof(c->name), "%s", name);
    c->kind = kind;
    c->nullable = (uint8_t)(nullable ? 1 : 0);
    c->off = (uint16_t)off;
    c->width = (uint16_t)width;
}

void row_desc_student(row_desc_t *d)
{
    memset(d, 0, sizeof(*d));
    d->is_schema = 0;
    d->row_size = (uint32_t)sizeof(student_t);
    d->ncols = 11;
    set_col(d, 0, "id", ROW_COL_INT, 0, offsetof(student_t, id), sizeof(((student_t *)0)->id));
    set_col(d, 1, "student_no", ROW_COL_TEXT, 0, offsetof(student_t, student_no), SN_LEN);
    set_col(d, 2, "name", ROW_COL_TEXT, 0, offsetof(student_t, name), NAME_LEN);
    set_col(d, 3, "gender", ROW_COL_TEXT, 0, offsetof(student_t, gender), GENDER_LEN);
    set_col(d, 4, "age", ROW_COL_INT, 0, offsetof(student_t, age), sizeof(((student_t *)0)->age));
    set_col(d, 5, "major", ROW_COL_TEXT, 0, offsetof(student_t, major), MAJOR_LEN);
    set_col(d, 6, "grade", ROW_COL_TEXT, 0, offsetof(student_t, grade), GRADE_LEN);
    set_col(d, 7, "course", ROW_COL_TEXT, 0, offsetof(student_t, course), COURSE_LEN);
    set_col(d, 8, "score", ROW_COL_INT, 0, offsetof(student_t, score), sizeof(((student_t *)0)->score));
    set_col(d, 9, "email", ROW_COL_TEXT, 0, offsetof(student_t, email), EMAIL_LEN);
    set_col(d, 10, "phone", ROW_COL_TEXT, 0, offsetof(student_t, phone), PHONE_LEN);
}

int row_desc_schema(row_desc_t *d, const table_schema_t *s)
{
    if (d == NULL || s == NULL || s->ncols == 0 || s->ncols > GEN_MAX_COLS)
    {
        return -1;
    }
    memset(d, 0, sizeof(*d));
    d->is_schema = 1;
    d->row_size = s->row_size;
    d->ncols = (int)s->ncols;
    for (int i = 0; i < d->ncols; i++)
    {
        const gcol_def_t *c = &s->cols[i];
        uint8_t kind = ROW_COL_TEXT;
        if (GCOL_IS_INT(c->type))
        {
            kind = ROW_COL_INT;
        }
        else if (c->type == GCOL_DECIMAL)
        {
            kind = ROW_COL_DECIMAL;
        }
        set_col(d, i, c->name, kind, !c->not_null, c->off, c->width);
    }
    return 0;
}

int row_desc_load(pager_t *pg, const db_header_t *hdr, row_desc_t *d)
{
    if (hdr == NULL || d == NULL)
    {
        return -1;
    }
    if (hdr->version == DB_TABLE_VERSION_SCHEMA)
    {
        table_schema_t s;
        if (pg == NULL || schema_load(pg, hdr->meta_page, &s) != 0)
        {
            return -1;
        }
        if (s.row_size != hdr->row_size)
        {
            return -1;
        }
        return row_desc_schema(d, &s);
    }
    row_desc_student(d);
    if (hdr->row_size != d->row_size)
    {
        return -1;
    }
    return 0;
}

static int name_eq_ci(const char *a, const char *b)
{
    if (a == NULL || b == NULL)
    {
        return 0;
    }
    while (*a != '\0' && *b != '\0')
    {
        unsigned char ca = (unsigned char)*a;
        unsigned char cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z')
        {
            ca = (unsigned char)(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z')
        {
            cb = (unsigned char)(cb - 'A' + 'a');
        }
        if (ca != cb)
        {
            return 0;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static const char *bare_col_name(const char *name)
{
    const char *dot = (name != NULL) ? strrchr(name, '.') : NULL;
    return (dot != NULL) ? dot + 1 : name;
}

int row_desc_col_index(const row_desc_t *d, const char *name)
{
    if (d == NULL || name == NULL)
    {
        return -1;
    }
    for (int i = 0; i < d->ncols; i++)
    {
        if (name_eq_ci(d->cols[i].name, name))
        {
            return i;
        }
    }
    if (strchr(name, '.') != NULL)
    {
        return -1;
    }
    int hit = -1;
    for (int i = 0; i < d->ncols; i++)
    {
        if (name_eq_ci(bare_col_name(d->cols[i].name), name))
        {
            if (hit >= 0)
            {
                return -1;
            }
            hit = i;
        }
    }
    return hit;
}

static void join_set_null(unsigned char *row, int col, int is_null)
{
    uint64_t mask = 0;
    memcpy(&mask, row + 1, 8);
    if (is_null)
    {
        mask |= (1ull << col);
    }
    else
    {
        mask &= ~(1ull << col);
    }
    memcpy(row + 1, &mask, 8);
}

static int join_append_cols(row_desc_t *out, const row_desc_t *src, const char *qual)
{
    if (out == NULL || src == NULL)
    {
        return -1;
    }
    uint32_t off = out->row_size;
    if (out->ncols == 0)
    {
        off = ROW_JOIN_HDR;
    }
    for (int i = 0; i < src->ncols; i++)
    {
        if (out->ncols >= ROWVIEW_MAX_COLS)
        {
            return -1;
        }
        row_col_t *c = &out->cols[out->ncols];
        memset(c, 0, sizeof(*c));
        if (qual != NULL && qual[0] != '\0')
        {
            snprintf(c->name, sizeof(c->name), "%s.%s", qual, bare_col_name(src->cols[i].name));
        }
        else
        {
            snprintf(c->name, sizeof(c->name), "%s", src->cols[i].name);
        }
        c->kind = src->cols[i].kind;
        c->nullable = 1;
        c->width = src->cols[i].width;
        c->off = (uint16_t)off;
        off += c->width;
        out->ncols++;
    }
    out->row_size = off;
    return 0;
}

int row_desc_join_begin(row_desc_t *out, const row_desc_t *src, const char *qual)
{
    if (out == NULL || src == NULL)
    {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->is_schema = 1;
    out->null_wide = 1;
    out->row_size = ROW_JOIN_HDR;
    return join_append_cols(out, src, qual);
}

int row_desc_join_add(row_desc_t *out, const row_desc_t *src, const char *qual)
{
    return join_append_cols(out, src, qual);
}

int row_join_put(const row_desc_t *jd, unsigned char *jrow, int col0,
                 const row_desc_t *sd, const unsigned char *srow, int as_null)
{
    if (jd == NULL || jrow == NULL || sd == NULL || col0 < 0)
    {
        return -1;
    }
    jrow[0] = 1;
    for (int i = 0; i < sd->ncols; i++)
    {
        int dc = col0 + i;
        if (dc < 0 || dc >= jd->ncols)
        {
            return -1;
        }
        const row_col_t *dst = &jd->cols[dc];
        memset(jrow + dst->off, 0, dst->width);
        int is_null = as_null || srow == NULL || row_view_is_null(sd, srow, i);
        join_set_null(jrow, dc, is_null);
        if (!is_null)
        {
            if (sd->is_schema)
            {
                size_t n = sd->cols[i].width;
                if (n > dst->width)
                {
                    n = dst->width;
                }
                memcpy(jrow + dst->off, srow + sd->cols[i].off, n);
            }
            else
            {
                char txt[1100];
                if (row_view_get_text(sd, srow, i, txt, sizeof(txt)) != 0)
                {
                    return -1;
                }
                size_t n = strlen(txt);
                if (n > dst->width)
                {
                    n = dst->width;
                }
                memcpy(jrow + dst->off, txt, n);
            }
        }
    }
    return 0;
}

int row_desc_pk_col(const row_desc_t *d)
{
    if (d == NULL)
    {
        return -1;
    }
    int col = row_desc_col_index(d, "id");
    if (col < 0 || d->cols[col].kind != ROW_COL_INT)
    {
        return -1;
    }
    return col;
}

int row_view_alive(const row_desc_t *d, const unsigned char *row)
{
    if (d == NULL || row == NULL)
    {
        return 0;
    }
    if (d->is_schema)
    {
        return row[0] == 1;
    }
    int64_t id = 0;
    if (d->ncols <= 0 || d->cols[0].kind != ROW_COL_INT || d->cols[0].width != 8)
    {
        return 0;
    }
    memcpy(&id, row + d->cols[0].off, 8);
    return id > 0;
}

int row_view_is_null(const row_desc_t *d, const unsigned char *row, int col)
{
    if (d == NULL || row == NULL || col < 0 || col >= d->ncols)
    {
        return 1;
    }
    if (!d->is_schema)
    {
        return 0;
    }
    if (d->null_wide)
    {
        uint64_t mask = 0;
        memcpy(&mask, row + 1, 8);
        return (mask & (1ull << col)) ? 1 : 0;
    }
    unsigned int mask = (unsigned int)row[1] | ((unsigned int)row[2] << 8) |
                        ((unsigned int)row[3] << 16) | ((unsigned int)row[4] << 24);
    return (mask & (1u << col)) ? 1 : 0;
}

int row_view_get_int(const row_desc_t *d, const unsigned char *row, int col, int64_t *out)
{
    if (d == NULL || row == NULL || col < 0 || col >= d->ncols)
    {
        return -1;
    }
    if (row_view_is_null(d, row, col))
    {
        return 1;
    }
    const row_col_t *c = &d->cols[col];
    if (!d->is_schema)
    {
        if (c->kind != ROW_COL_INT)
        {
            return -1;
        }
        if (c->width == 8)
        {
            int64_t v = 0;
            memcpy(&v, row + c->off, 8);
            if (out != NULL)
            {
                *out = v;
            }
            return 0;
        }
        if (c->width == 4)
        {
            int32_t v = 0;
            memcpy(&v, row + c->off, 4);
            if (out != NULL)
            {
                *out = (int64_t)v;
            }
            return 0;
        }
        return -1;
    }
    /* 通用表：整数以十进制文本存于定长列 */
    if (c->kind != ROW_COL_INT)
    {
        return -1;
    }
    char raw[32];
    size_t w = c->width;
    if (w >= sizeof(raw))
    {
        return -1;
    }
    memcpy(raw, row + c->off, w);
    raw[w] = '\0';
    if (raw[0] == '\0')
    {
        return -1;
    }
    char *end = NULL;
    long long v = strtoll(raw, &end, 10);
    if (end == raw || *end != '\0')
    {
        return -1;
    }
    if (out != NULL)
    {
        *out = (int64_t)v;
    }
    return 0;
}

int row_view_get_text(const row_desc_t *d, const unsigned char *row, int col, char *out, size_t cap)
{
    if (d == NULL || row == NULL || out == NULL || cap == 0 || col < 0 || col >= d->ncols)
    {
        return -1;
    }
    if (row_view_is_null(d, row, col))
    {
        out[0] = '\0';
        return 1;
    }
    const row_col_t *c = &d->cols[col];
    if (!d->is_schema && c->kind == ROW_COL_INT)
    {
        int64_t v = 0;
        if (row_view_get_int(d, row, col, &v) != 0)
        {
            out[0] = '\0';
            return -1;
        }
        snprintf(out, cap, "%lld", (long long)v);
        return 0;
    }
    size_t w = c->width;
    if (w >= cap)
    {
        return -1;
    }
    memcpy(out, row + c->off, w);
    out[w] = '\0';
    return 0;
}

int row_desc_col_is_numeric(const row_desc_t *d, int col)
{
    return d != NULL && col >= 0 && col < d->ncols && ROW_COL_IS_NUMERIC(d->cols[col].kind);
}

/* 定长文本槽里的十进制数解析成 double：槽内可能带 0 填充，只取到首个 NUL/空白 */
static int parse_dec_slot(const unsigned char *p, size_t width, double *out)
{
    char raw[64];
    if (width >= sizeof(raw))
    {
        return -1;
    }
    memcpy(raw, p, width);
    raw[width] = '\0';
    char *end = NULL;
    double v = strtod(raw, &end);
    if (end == raw)
    {
        return -1;
    }
    while (*end == ' ' || *end == '\t')
    {
        end++;
    }
    if (*end != '\0')
    {
        return -1;
    }
    if (out != NULL)
    {
        *out = v;
    }
    return 0;
}

int row_view_get_decimal(const row_desc_t *d, const unsigned char *row, int col, double *out)
{
    if (d == NULL || row == NULL || col < 0 || col >= d->ncols)
    {
        return -1;
    }
    if (row_view_is_null(d, row, col))
    {
        return 1;
    }
    const row_col_t *c = &d->cols[col];
    if (c->kind == ROW_COL_INT)
    {
        int64_t v = 0;
        if (row_view_get_int(d, row, col, &v) != 0)
        {
            return -1;
        }
        if (out != NULL)
        {
            *out = (double)v;
        }
        return 0;
    }
    if (c->kind == ROW_COL_DECIMAL || d->is_schema)
    {
        return parse_dec_slot(row + c->off, c->width, out);
    }
    /* 学生表文本列不是数值列 */
    char buf[1100];
    if (row_view_get_text(d, row, col, buf, sizeof(buf)) != 0)
    {
        return -1;
    }
    char *end = NULL;
    double v = strtod(buf, &end);
    if (end == buf || *end != '\0')
    {
        return -1;
    }
    if (out != NULL)
    {
        *out = v;
    }
    return 0;
}

static int text_cmp_width(const unsigned char *a, size_t wa, const unsigned char *b, size_t wb)
{
    size_t n = (wa > wb) ? wa : wb;
    for (size_t i = 0; i < n; i++)
    {
        unsigned char ca = (i < wa) ? a[i] : 0;
        unsigned char cb = (i < wb) ? b[i] : 0;
        if (ca != cb)
        {
            return (ca > cb) ? 1 : -1;
        }
    }
    return 0;
}

static int dt_digits(const char *s, int n)
{
    for (int i = 0; i < n; i++)
    {
        if (!isdigit((unsigned char)s[i]))
        {
            return 0;
        }
    }
    return 1;
}

/* 把日期/时间收成可按字节比较的形式：YYYY-MM-DD HH:MM:SS，小数秒补到 9 位。
 * 只有日期时补 00:00:00。 */
int row_datetime_norm(const char *in, char *out, size_t cap)
{
    if (in == NULL || out == NULL || cap < 20)
    {
        return -1;
    }
    const char *s = in;
    while (*s == ' ' || *s == '\t')
    {
        s++;
    }
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t'))
    {
        n--;
    }
    if (n < 10 || s[4] != '-' || s[7] != '-' || !dt_digits(s, 4) ||
        !dt_digits(s + 5, 2) || !dt_digits(s + 8, 2))
    {
        return -1;
    }
    char frac[10];
    memset(frac, '0', 9);
    frac[9] = '\0';
    int hh = 0, mm = 0, ss = 0;
    if (n == 10)
    {
        /* 纯日期 */
    }
    else
    {
        if (n < 19 || (s[10] != ' ' && s[10] != 'T') || s[13] != ':' || s[16] != ':' ||
            !dt_digits(s + 11, 2) || !dt_digits(s + 14, 2) || !dt_digits(s + 17, 2))
        {
            return -1;
        }
        hh = (s[11] - '0') * 10 + (s[12] - '0');
        mm = (s[14] - '0') * 10 + (s[15] - '0');
        ss = (s[17] - '0') * 10 + (s[18] - '0');
        if (hh > 23 || mm > 59 || ss > 59)
        {
            return -1;
        }
        if (n > 19)
        {
            if (s[19] != '.' || n == 20)
            {
                return -1;
            }
            int fi = 0;
            for (size_t i = 20; i < n; i++)
            {
                if (!isdigit((unsigned char)s[i]) || fi >= 9)
                {
                    return -1;
                }
                frac[fi++] = s[i];
            }
        }
    }
    int mon = (s[5] - '0') * 10 + (s[6] - '0');
    int day = (s[8] - '0') * 10 + (s[9] - '0');
    if (mon < 1 || mon > 12 || day < 1 || day > 31)
    {
        return -1;
    }
    snprintf(out, cap, "%.4s-%.2s-%.2s %02d:%02d:%02d.%s",
             s, s + 5, s + 8, hh, mm, ss, frac);
    return 0;
}

int row_text_cmp(const char *a, const char *b)
{
    char na[40], nb[40];
    if (a == NULL) a = "";
    if (b == NULL) b = "";
    if (row_datetime_norm(a, na, sizeof(na)) == 0 &&
        row_datetime_norm(b, nb, sizeof(nb)) == 0)
    {
        return strcmp(na, nb);
    }
    return strcmp(a, b);
}

int row_view_cmp(const row_desc_t *d, const unsigned char *ra, const unsigned char *rb, int col)
{
    if (d == NULL || ra == NULL || rb == NULL || col < 0 || col >= d->ncols)
    {
        return 0;
    }
    int na = row_view_is_null(d, ra, col);
    int nb = row_view_is_null(d, rb, col);
    if (na || nb)
    {
        return (na < nb) ? 1 : ((na > nb) ? -1 : 0); /* NULL 最小 */
    }
    const row_col_t *c = &d->cols[col];
    if (c->kind == ROW_COL_INT)
    {
        int64_t va = 0, vb = 0;
        if (row_view_get_int(d, ra, col, &va) != 0 || row_view_get_int(d, rb, col, &vb) != 0)
        {
            return text_cmp_width(ra + c->off, c->width, rb + c->off, c->width);
        }
        return (va > vb) - (va < vb);
    }
    if (c->kind == ROW_COL_DECIMAL)
    {
        double da = 0.0, db = 0.0;
        if (parse_dec_slot(ra + c->off, c->width, &da) == 0 &&
            parse_dec_slot(rb + c->off, c->width, &db) == 0)
        {
            return (da > db) - (da < db);
        }
        return text_cmp_width(ra + c->off, c->width, rb + c->off, c->width);
    }
    {
        char ta[1100], tb[1100];
        if (row_view_get_text(d, ra, col, ta, sizeof(ta)) == 0 &&
            row_view_get_text(d, rb, col, tb, sizeof(tb)) == 0)
        {
            return row_text_cmp(ta, tb);
        }
        return text_cmp_width(ra + c->off, c->width, rb + c->off, c->width);
    }
}

int row_view_cell_csv(const row_desc_t *d, const unsigned char *row, int col, char *out, size_t cap)
{
    if (d == NULL || row == NULL || out == NULL || cap == 0 || col < 0 || col >= d->ncols)
    {
        return -1;
    }
    out[0] = '\0';
    if (row_view_is_null(d, row, col))
    {
        return 0; /* NULL → 空字段 */
    }
    const row_col_t *c = &d->cols[col];
    if (c->kind == ROW_COL_INT)
    {
        int64_t v = 0;
        if (row_view_get_int(d, row, col, &v) != 0)
        {
            return -1;
        }
        int n = snprintf(out, cap, "%lld", (long long)v);
        return (n < 0 || (size_t)n >= cap) ? -1 : 0;
    }
    char raw[PAGE_BODY_SIZE + 64];
    if (row_view_get_text(d, row, col, raw, sizeof(raw)) != 0)
    {
        return -1;
    }
    if (strlen(raw) * 2 + 3 > cap)
    {
        return -1;
    }
    csv_escape(raw, out, cap);
    return 0;
}

int row_view_to_csv(const row_desc_t *d, const unsigned char *row, char *out, size_t cap)
{
    if (d == NULL || row == NULL || out == NULL || cap == 0)
    {
        return -1;
    }
    size_t pos = 0;
    out[0] = '\0';
    for (int i = 0; i < d->ncols; i++)
    {
        char cell[PAGE_BODY_SIZE * 2 + 64];
        if (row_view_cell_csv(d, row, i, cell, sizeof(cell)) != 0)
        {
            return -1;
        }
        int n = snprintf(out + pos, cap - pos, "%s%s", i > 0 ? "," : "", cell);
        if (n < 0 || (size_t)n >= cap - pos)
        {
            return -1;
        }
        pos += (size_t)n;
    }
    return 0;
}