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
        if (c->type == GCOL_INT)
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

int row_desc_col_index(const row_desc_t *d, const char *name)
{
    if (d == NULL || name == NULL)
    {
        return -1;
    }
    for (int i = 0; i < d->ncols; i++)
    {
        const char *a = d->cols[i].name;
        const char *b = name;
        while (*a != '\0' && *b != '\0')
        {
            unsigned char ca = (unsigned char)*a;
            unsigned char cb = (unsigned char)*b;
            if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
            if (ca != cb)
            {
                break;
            }
            a++;
            b++;
        }
        if (*a == '\0' && *b == '\0')
        {
            return i;
        }
    }
    return -1;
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
    return text_cmp_width(ra + c->off, c->width, rb + c->off, c->width);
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