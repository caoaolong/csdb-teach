#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vrow.h"

/* ======================= 槽目录辅助 ======================= */

static vrow_slot_t *vslot(unsigned char *page, uint16_t i)
{
    return (vrow_slot_t *)(void *)(page + PAGE_BODY_OFF + (size_t)i * VROW_SLOT_SIZE);
}

static const vrow_slot_t *vslot_c(const unsigned char *page, uint16_t i)
{
    return (const vrow_slot_t *)(const void *)(page + PAGE_BODY_OFF +
                                               (size_t)i * VROW_SLOT_SIZE);
}

static int vrow_put_err(char *err, size_t errcap, const char *msg)
{
    if (err != NULL && errcap > 0)
    {
        snprintf(err, errcap, "%s", msg);
    }
    return 1;
}

/* ======================= 溢出页 ======================= */

int ovf_write(pager_t *pg, db_header_t *hdr, const unsigned char *data, size_t len,
              uint32_t *first_out)
{
    if (pg == NULL || hdr == NULL || data == NULL || first_out == NULL ||
        !pg->writable || len == 0 || len > VROW_MAX_COL_BYTES)
    {
        return -1;
    }
    uint32_t first = 0;
    uint32_t prev = 0;
    size_t off = 0;
    while (off < len)
    {
        size_t chunk = len - off;
        if (chunk > PAGE_BODY_SIZE)
        {
            chunk = PAGE_BODY_SIZE;
        }
        uint32_t page = 0;
        int rc = db_free_page_pop(pg, hdr, &page);
        if (rc < 0)
        {
            return -1;
        }
        if (rc == 1 && pg->grow(pg, &page) != 0)
        {
            return -1;
        }
        if (pg->init_page(pg, page, PT_OVERFLOW, 0) != 0)
        {
            return -1;
        }
        unsigned char *p = NULL;
        if (pg->get(pg, page, &p) != 0)
        {
            return -1;
        }
        page_hdr_t *h = page_hdr(p);
        h->n_slots = (uint16_t)chunk;              /* 本页有效字节数 */
        h->reserved = (off == 0) ? (uint32_t)len : 0; /* 首页存整列总长度 */
        h->next_page = 0;
        memcpy(p + PAGE_BODY_OFF, data + off, chunk);
        if (pg->mark_dirty(pg, page) != 0)
        {
            return -1;
        }
        if (prev != 0)
        {
            unsigned char *pp = NULL;
            if (pg->get(pg, prev, &pp) != 0)
            {
                return -1;
            }
            page_hdr(pp)->next_page = page;
            if (pg->mark_dirty(pg, prev) != 0)
            {
                return -1;
            }
        }
        else
        {
            first = page;
        }
        prev = page;
        off += chunk;
    }
    *first_out = first;
    return 0;
}

int ovf_total_len(pager_t *pg, uint32_t first_page, uint32_t *len_out)
{
    if (pg == NULL || first_page == 0 || len_out == NULL)
    {
        return -1;
    }
    unsigned char *p = NULL;
    if (pg->get(pg, first_page, &p) != 0)
    {
        return -1;
    }
    const page_hdr_t *h = page_hdr_c(p);
    if (h->page_no != first_page || h->page_type != PT_OVERFLOW)
    {
        return -1;
    }
    uint32_t total = h->reserved;
    if (total == 0 || total > VROW_MAX_COL_BYTES)
    {
        return -1;
    }
    *len_out = total;
    return 0;
}

int ovf_read(pager_t *pg, uint32_t first_page, unsigned char *out, size_t out_len)
{
    if (pg == NULL || first_page == 0 || out == NULL)
    {
        return -1;
    }
    uint32_t total = 0;
    if (ovf_total_len(pg, first_page, &total) != 0 || out_len < total)
    {
        return -1;
    }
    uint32_t copied = 0;
    uint32_t page = first_page;
    uint32_t guard = 0;
    while (page != 0)
    {
        if (++guard > 100000u)
        {
            return -1; /* 溢出链成环 */
        }
        unsigned char *p = NULL;
        if (pg->get(pg, page, &p) != 0)
        {
            return -1;
        }
        const page_hdr_t *h = page_hdr_c(p);
        if (h->page_no != page || h->page_type != PT_OVERFLOW)
        {
            return -1;
        }
        uint32_t used = h->n_slots;
        if (used == 0 || used > PAGE_BODY_SIZE || copied + used > total)
        {
            return -1;
        }
        memcpy(out + copied, p + PAGE_BODY_OFF, used);
        copied += used;
        page = h->next_page;
    }
    return copied == total ? 0 : -1;
}

int ovf_free(pager_t *pg, db_header_t *hdr, uint32_t first_page)
{
    if (pg == NULL || hdr == NULL || first_page == 0)
    {
        return -1;
    }
    uint32_t page = first_page;
    uint32_t guard = 0;
    while (page != 0)
    {
        if (++guard > 100000u)
        {
            return -1;
        }
        unsigned char *p = NULL;
        if (pg->get(pg, page, &p) != 0)
        {
            return -1;
        }
        const page_hdr_t *h = page_hdr_c(p);
        if (h->page_no != page || h->page_type != PT_OVERFLOW)
        {
            return -1;
        }
        uint32_t next = h->next_page;
        if (db_free_page_push(pg, hdr, page) != 0)
        {
            return -1;
        }
        page = next;
    }
    return 0;
}

/* ======================= 列值校验 / 规范化 ======================= */

/* 校验并规范化一列文本值；成功 0 且 *out 为堆缓冲（NUL 结尾）。 */
static int vrow_normalize(const gcol_def_t *c, const char *v,
                          unsigned char **out, size_t *outlen,
                          char *err, size_t errcap)
{
    *out = NULL;
    *outlen = 0;
    size_t need = 0;
    int rc = schema_normalize_value(c, v, NULL, 0, &need, err, errcap);
    if (rc != 0)
    {
        return rc;
    }
    if (need > VROW_MAX_COL_BYTES)
    {
        return vrow_put_err(err, errcap, "字符串值超过 64KB 上限");
    }
    char *buf = (char *)malloc(need + 1);
    if (buf == NULL)
    {
        return -1;
    }
    size_t got = 0;
    rc = schema_normalize_value(c, v, buf, need + 1, &got, err, errcap);
    if (rc != 0)
    {
        free(buf);
        return rc;
    }
    *out = (unsigned char *)buf;
    *outlen = got;
    return 0;
}

/* ======================= 行记录 v2 编解码 ======================= */

static void vrow_free_norm(unsigned char **bufs, int n)
{
    for (int i = 0; i < n; i++)
    {
        free(bufs[i]);
        bufs[i] = NULL;
    }
}

int row_v2_encode(pager_t *pg, db_header_t *hdr, const table_schema_t *s,
                  const char *const *vals, uint32_t null_mask, int nvals,
                  unsigned char **row_out, uint32_t *row_len_out,
                  char *err, size_t errcap)
{
    if (pg == NULL || hdr == NULL || s == NULL || row_out == NULL ||
        row_len_out == NULL || s->magic != TABLE_SCHEMA_MAGIC)
    {
        return -1;
    }
    *row_out = NULL;
    *row_len_out = 0;
    int ncols = (int)s->ncols;
    if (ncols <= 0 || ncols > GEN_MAX_COLS)
    {
        return -1;
    }
    if (nvals != ncols)
    {
        if (err != NULL && errcap > 0)
        {
            snprintf(err, errcap, "列数不匹配：表有 %d 列，VALUES 给了 %d 个", ncols, nvals);
        }
        return 1;
    }

    unsigned char *norm[GEN_MAX_COLS];
    size_t norm_len[GEN_MAX_COLS];
    int is_null[GEN_MAX_COLS];
    memset(norm, 0, sizeof(norm));
    memset(norm_len, 0, sizeof(norm_len));
    memset(is_null, 0, sizeof(is_null));

    int rc = 0;
    int normalized = 0;
    for (int i = 0; i < ncols; i++)
    {
        const gcol_def_t *c = &s->cols[i];
        if ((null_mask & (1u << i)) != 0)
        {
            if ((c->flags & GCOL_F_NOT_NULL) != 0)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列 %s 为 NOT NULL，不能插入 NULL", c->name);
                }
                rc = 1;
                break;
            }
            is_null[i] = 1;
            continue;
        }
        const char *v = (vals != NULL) ? vals[i] : NULL;
        if (v == NULL)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 缺少值", c->name);
            }
            rc = 1;
            break;
        }
        int nrc = vrow_normalize(c, v, &norm[i], &norm_len[i], err, errcap);
        if (nrc != 0)
        {
            rc = (nrc > 0) ? 1 : -1;
            break;
        }
        normalized = i + 1;
    }
    if (rc != 0)
    {
        vrow_free_norm(norm, normalized);
        return rc;
    }

    size_t bm_len = ((size_t)ncols + 7u) / 8u;
    size_t hdr_len = VROW_HDR_FIXED + bm_len + (size_t)ncols * 4u;
    if (hdr_len > VROW_MAX_ROW_BYTES)
    {
        vrow_free_norm(norm, ncols);
        return -1;
    }
    unsigned char *row = (unsigned char *)malloc(VROW_MAX_ROW_BYTES);
    if (row == NULL)
    {
        vrow_free_norm(norm, ncols);
        return -1;
    }
    memset(row, 0, hdr_len);
    row[0] = 1; /* alive */
    row[1] = 0; /* flags */
    row[2] = (unsigned char)ncols;

    size_t data_off = hdr_len;
    for (int i = 0; i < ncols; i++)
    {
        if (is_null[i])
        {
            row[VROW_HDR_FIXED + (size_t)i / 8u] |= (unsigned char)(1u << (i % 8));
            /* NULL 列描述符保持 0 */
            continue;
        }
        size_t len = norm_len[i];
        uint32_t desc = 0;
        if (len <= VROW_INLINE_MAX && len <= VROW_DESC_LEN_MASK &&
            data_off <= VROW_DESC_OFF_MASK &&
            data_off + len <= VROW_MAX_ROW_BYTES)
        {
            if (len > 0)
            {
                memcpy(row + data_off, norm[i], len);
            }
            desc = (uint32_t)(((uint32_t)len << VROW_DESC_LEN_SHIFT) | (uint32_t)data_off);
            data_off += len;
        }
        else
        {
            uint32_t first = 0;
            if (ovf_write(pg, hdr, norm[i], len, &first) != 0)
            {
                free(row);
                vrow_free_norm(norm, ncols);
                return -1;
            }
            desc = VROW_DESC_OVERFLOW | first;
        }
        memcpy(row + VROW_HDR_FIXED + bm_len + (size_t)i * 4u, &desc, 4);
    }
    vrow_free_norm(norm, ncols);
    *row_out = row;
    *row_len_out = (uint32_t)data_off;
    return 0;
}

void row_v2_free(vrow_row_t *r)
{
    if (r == NULL)
    {
        return;
    }
    for (int i = 0; i < r->ncols && i < GEN_MAX_COLS; i++)
    {
        free(r->cols[i].owned);
        r->cols[i].owned = NULL;
    }
    r->ncols = 0;
}

int row_v2_decode(pager_t *pg, const table_schema_t *s, const unsigned char *row,
                  uint32_t row_len, vrow_row_t *out)
{
    if (s == NULL || row == NULL || out == NULL)
    {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    int ncols = (int)s->ncols;
    if (ncols <= 0 || ncols > GEN_MAX_COLS || row_len < VROW_HDR_FIXED)
    {
        return -1;
    }
    if (row[0] != 1 || row[2] != (unsigned char)ncols)
    {
        return -1;
    }
    size_t bm_len = ((size_t)ncols + 7u) / 8u;
    size_t hdr_len = VROW_HDR_FIXED + bm_len + (size_t)ncols * 4u;
    if (hdr_len > row_len)
    {
        return -1;
    }
    out->ncols = ncols;
    for (int i = 0; i < ncols; i++)
    {
        vrow_col_t *col = &out->cols[i];
        if ((row[VROW_HDR_FIXED + (size_t)i / 8u] & (1u << (i % 8))) != 0)
        {
            col->is_null = 1;
            continue;
        }
        uint32_t d = 0;
        memcpy(&d, row + VROW_HDR_FIXED + bm_len + (size_t)i * 4u, 4);
        if ((d & VROW_DESC_OVERFLOW) != 0)
        {
            uint32_t first = d & VROW_DESC_PAGE_MASK;
            uint32_t total = 0;
            if (first == 0 || pg == NULL || ovf_total_len(pg, first, &total) != 0)
            {
                row_v2_free(out);
                return -1;
            }
            unsigned char *buf = (unsigned char *)malloc((size_t)total + 1u);
            if (buf == NULL)
            {
                row_v2_free(out);
                return -1;
            }
            if (ovf_read(pg, first, buf, total) != 0)
            {
                free(buf);
                row_v2_free(out);
                return -1;
            }
            buf[total] = '\0';
            col->data = buf;
            col->len = total;
            col->owned = buf;
        }
        else
        {
            uint32_t off = d & VROW_DESC_OFF_MASK;
            uint32_t len = (d >> VROW_DESC_LEN_SHIFT) & VROW_DESC_LEN_MASK;
            if ((uint64_t)off + len > row_len)
            {
                row_v2_free(out);
                return -1;
            }
            col->data = row + off;
            col->len = len;
            col->owned = NULL;
        }
    }
    return 0;
}

typedef struct
{
    char *buf;
    size_t len;
    size_t cap;
} vrow_sb_t;

static int vsb_reserve(vrow_sb_t *sb, size_t add)
{
    if (sb->len + add + 1 <= sb->cap)
    {
        return 0;
    }
    size_t ncap = (sb->cap == 0) ? 128 : sb->cap;
    while (ncap < sb->len + add + 1)
    {
        if (ncap > (size_t)1 << 30)
        {
            return -1;
        }
        ncap *= 2;
    }
    char *np = (char *)realloc(sb->buf, ncap);
    if (np == NULL)
    {
        return -1;
    }
    sb->buf = np;
    sb->cap = ncap;
    return 0;
}

static int vsb_putc(vrow_sb_t *sb, char ch)
{
    if (vsb_reserve(sb, 1) != 0)
    {
        return -1;
    }
    sb->buf[sb->len++] = ch;
    sb->buf[sb->len] = '\0';
    return 0;
}

static int vsb_put_field(vrow_sb_t *sb, const unsigned char *data, uint32_t len)
{
    int need_q = 0;
    for (uint32_t i = 0; i < len; i++)
    {
        unsigned char ch = data[i];
        if (ch == ',' || ch == '"' || ch == '\r' || ch == '\n')
        {
            need_q = 1;
            break;
        }
    }
    if (need_q && vsb_putc(sb, '"') != 0)
    {
        return -1;
    }
    for (uint32_t i = 0; i < len; i++)
    {
        unsigned char ch = data[i];
        if (ch == '"' && vsb_putc(sb, '"') != 0)
        {
            return -1;
        }
        if (vsb_putc(sb, (char)ch) != 0)
        {
            return -1;
        }
    }
    if (need_q && vsb_putc(sb, '"') != 0)
    {
        return -1;
    }
    return 0;
}

int row_v2_to_csv(const table_schema_t *s, const vrow_row_t *r, char **csv_out)
{
    if (s == NULL || r == NULL || csv_out == NULL)
    {
        return -1;
    }
    *csv_out = NULL;
    vrow_sb_t sb;
    memset(&sb, 0, sizeof(sb));
    if (vsb_reserve(&sb, 64) != 0)
    {
        return -1;
    }
    sb.buf[0] = '\0';
    int ncols = (int)s->ncols;
    for (int i = 0; i < ncols && i < r->ncols; i++)
    {
        if (i > 0 && vsb_putc(&sb, ',') != 0)
        {
            free(sb.buf);
            return -1;
        }
        const vrow_col_t *c = &r->cols[i];
        if (c->is_null)
        {
            continue; /* NULL 输出空字段 */
        }
        if (vsb_put_field(&sb, c->data, c->len) != 0)
        {
            free(sb.buf);
            return -1;
        }
    }
    *csv_out = sb.buf;
    return 0;
}

int vrow_row_overflow_heads(const table_schema_t *s, const unsigned char *row,
                            uint32_t row_len, uint32_t *heads, int max_heads)
{
    if (s == NULL || row == NULL || heads == NULL || max_heads < 0)
    {
        return -1;
    }
    int ncols = (int)s->ncols;
    if (ncols <= 0 || ncols > GEN_MAX_COLS || row_len < VROW_HDR_FIXED)
    {
        return -1;
    }
    if (row[0] != 1 || row[2] != (unsigned char)ncols)
    {
        return -1;
    }
    size_t bm_len = ((size_t)ncols + 7u) / 8u;
    size_t hdr_len = VROW_HDR_FIXED + bm_len + (size_t)ncols * 4u;
    if (hdr_len > row_len)
    {
        return -1;
    }
    int n = 0;
    for (int i = 0; i < ncols; i++)
    {
        uint32_t d = 0;
        memcpy(&d, row + VROW_HDR_FIXED + bm_len + (size_t)i * 4u, 4);
        if ((d & VROW_DESC_OVERFLOW) != 0)
        {
            uint32_t first = d & VROW_DESC_PAGE_MASK;
            if (first == 0)
            {
                return -1;
            }
            if (n < max_heads)
            {
                heads[n] = first;
            }
            n++;
        }
    }
    return n;
}

/* ======================= slotted 数据页 ======================= */

typedef struct
{
    uint16_t n_slots;
    int free_idx;
    uint32_t total_live;
    uint32_t target_n;
} vpage_stat_t;

static int vpage_stat(const unsigned char *page, vpage_stat_t *st)
{
    const page_hdr_t *h = page_hdr_c(page);
    if (h->page_type != PT_DATA)
    {
        return -1;
    }
    uint32_t n = h->n_slots;
    if (n > PAGE_BODY_SIZE / VROW_SLOT_SIZE)
    {
        return -1;
    }
    int free_idx = -1;
    uint32_t live = 0;
    for (uint32_t i = 0; i < n; i++)
    {
        const vrow_slot_t *sl = vslot_c(page, (uint16_t)i);
        if (sl->len == 0)
        {
            if (free_idx < 0)
            {
                free_idx = (int)i;
            }
            continue;
        }
        if (sl->off < PAGE_BODY_OFF || (uint32_t)sl->off + sl->len > PAGE_SIZE)
        {
            return -1;
        }
        live += sl->len;
    }
    st->n_slots = (uint16_t)n;
    st->free_idx = free_idx;
    st->total_live = live;
    st->target_n = n + (free_idx < 0 ? 1u : 0u);
    return 0;
}

int vpage_init(pager_t *pg, uint32_t page_no)
{
    if (pg == NULL || !pg->writable)
    {
        return -1;
    }
    if (pg->lock_x(pg, page_no) != 0)
    {
        return -1;
    }
    unsigned char *p = NULL;
    if (pg->get(pg, page_no, &p) != 0)
    {
        return -1;
    }
    page_hdr_t *h = page_hdr(p);
    if (h->page_no != page_no || h->page_type != PT_DATA)
    {
        uint32_t prev = h->prev_page;
        uint32_t next = h->next_page;
        memset(p, 0, PAGE_SIZE);
        h->page_no = page_no;
        h->page_type = PT_DATA;
        h->level = 0;
        h->prev_page = prev;
        h->next_page = next;
    }
    h->n_slots = 0;
    h->free_off = (uint16_t)PAGE_SIZE; /* 行区从页尾向左增长 */
    h->frag_bytes = 0;
    return pg->mark_dirty(pg, page_no);
}

int vpage_find_free(pager_t *pg, uint32_t page_no, uint32_t need)
{
    if (pg == NULL || need == 0 || need > VROW_MAX_ROW_BYTES)
    {
        return -1;
    }
    unsigned char *p = NULL;
    if (pg->get(pg, page_no, &p) != 0)
    {
        return -1;
    }
    vpage_stat_t st;
    if (vpage_stat(p, &st) != 0)
    {
        return -1;
    }
    uint32_t dir_end = PAGE_BODY_OFF + st.target_n * VROW_SLOT_SIZE;
    if (dir_end >= PAGE_SIZE)
    {
        return 0;
    }
    uint32_t max_avail = PAGE_SIZE - dir_end;
    if (st.total_live >= max_avail)
    {
        return 0;
    }
    return (need <= max_avail - st.total_live) ? 1 : 0;
}

/* 页内整理：把存活行按槽序重新紧凑到页尾；target_n 为整理后的槽数（可 +1 追加槽）。 */
static int vpage_compact(unsigned char *page, uint16_t target_n)
{
    page_hdr_t *h = page_hdr(page);
    uint16_t old_n = h->n_slots;
    if (target_n < old_n || target_n > PAGE_BODY_SIZE / VROW_SLOT_SIZE)
    {
        return -1;
    }
    unsigned char tmp[PAGE_BODY_SIZE];
    uint32_t live = 0;
    for (uint16_t i = 0; i < old_n; i++)
    {
        vrow_slot_t *sl = vslot(page, i);
        if (sl->len == 0)
        {
            continue;
        }
        if (sl->off < PAGE_BODY_OFF || (uint32_t)sl->off + sl->len > PAGE_SIZE ||
            live + sl->len > PAGE_BODY_SIZE)
        {
            return -1;
        }
        memcpy(tmp + live, page + sl->off, sl->len);
        live += sl->len;
    }
    uint32_t dir_end = PAGE_BODY_OFF + (uint32_t)target_n * VROW_SLOT_SIZE;
    if (dir_end + live > PAGE_SIZE)
    {
        return -1;
    }
    uint32_t start = PAGE_SIZE - live;
    uint32_t pos = 0;
    for (uint16_t i = 0; i < target_n; i++)
    {
        vrow_slot_t *sl = vslot(page, i);
        if (i < old_n && sl->len > 0)
        {
            uint32_t len = sl->len;
            sl->off = (uint16_t)(start + pos);
            pos += len;
        }
        else
        {
            sl->off = 0;
            sl->len = 0;
        }
    }
    if (live > 0)
    {
        memcpy(page + start, tmp, live);
    }
    h->n_slots = target_n;
    h->free_off = (uint16_t)start;
    h->frag_bytes = 0;
    return 0;
}

int vpage_insert(pager_t *pg, uint32_t page_no, const unsigned char *row, uint32_t len,
                 uint16_t *slot_out, int *reused_out)
{
    if (pg == NULL || row == NULL || len == 0 || len > VROW_MAX_ROW_BYTES || !pg->writable)
    {
        return -1;
    }
    unsigned char *p = NULL;
    if (pg->get(pg, page_no, &p) != 0)
    {
        return -1;
    }
    page_hdr_t *h = page_hdr(p);
    vpage_stat_t st;
    if (vpage_stat(p, &st) != 0)
    {
        return -1;
    }
    uint32_t dir_end = PAGE_BODY_OFF + st.target_n * VROW_SLOT_SIZE;
    if (dir_end >= PAGE_SIZE)
    {
        return 1;
    }
    uint32_t max_avail = PAGE_SIZE - dir_end;
    if (st.total_live > max_avail || len > max_avail - st.total_live)
    {
        return 1; /* 整理后仍放不下：本页已满 */
    }
    uint32_t old_dir_end = PAGE_BODY_OFF + (uint32_t)st.n_slots * VROW_SLOT_SIZE;
    uint32_t gap = (h->free_off > old_dir_end) ? (uint32_t)h->free_off - old_dir_end : 0;
    uint16_t slot_idx = (st.free_idx >= 0) ? (uint16_t)st.free_idx : st.n_slots;
    int need_compact = (st.free_idx >= 0) ? (len > gap) : (len + VROW_SLOT_SIZE > gap);
    if (need_compact)
    {
        if (vpage_compact(p, (uint16_t)st.target_n) != 0)
        {
            return -1;
        }
    }
    else if (st.free_idx < 0)
    {
        h->n_slots = (uint16_t)st.target_n;
        vrow_slot_t *ns = vslot(p, slot_idx);
        ns->off = 0;
        ns->len = 0;
    }
    uint32_t new_dir_end = PAGE_BODY_OFF + (uint32_t)h->n_slots * VROW_SLOT_SIZE;
    if ((uint32_t)h->free_off < new_dir_end + len)
    {
        return -1;
    }
    uint16_t off = (uint16_t)((uint32_t)h->free_off - len);
    memcpy(p + off, row, len);
    vrow_slot_t *sl = vslot(p, slot_idx);
    sl->off = off;
    sl->len = (uint16_t)len;
    h->free_off = off;
    h->frag_bytes = 0;
    if (pg->mark_dirty(pg, page_no) != 0)
    {
        return -1;
    }
    if (slot_out != NULL)
    {
        *slot_out = slot_idx;
    }
    if (reused_out != NULL)
    {
        *reused_out = (st.free_idx >= 0) ? 1 : 0;
    }
    return 0;
}

int vpage_delete(pager_t *pg, uint32_t page_no, uint16_t slot)
{
    if (pg == NULL || !pg->writable)
    {
        return -1;
    }
    unsigned char *p = NULL;
    if (pg->get(pg, page_no, &p) != 0)
    {
        return -1;
    }
    page_hdr_t *h = page_hdr(p);
    if (h->page_type != PT_DATA || slot >= h->n_slots)
    {
        return -1;
    }
    vrow_slot_t *sl = vslot(p, slot);
    sl->off = 0;
    sl->len = 0;
    return pg->mark_dirty(pg, page_no);
}

int vrow_scan_begin(vrow_scan_t *it, pager_t *pg, const db_header_t *hdr,
                    const table_schema_t *s)
{
    if (it == NULL || pg == NULL || hdr == NULL || s == NULL)
    {
        return -1;
    }
    memset(it, 0, sizeof(*it));
    it->pg = pg;
    it->hdr = hdr;
    it->s = s;
    if (hdr->row_size != 0 || s->row_size != 0)
    {
        it->done = 1;
        return 0;
    }
    it->page = hdr->data_first;
    it->slot = 0;
    it->done = (it->page == 0) ? 1 : 0;
    return 0;
}

int vrow_scan_next(vrow_scan_t *it, const unsigned char **row_out, uint32_t *len_out,
                   uint32_t *page_out, uint16_t *slot_out)
{
    if (it == NULL || row_out == NULL || len_out == NULL)
    {
        return -1;
    }
    while (!it->done && it->page != 0)
    {
        if (++it->pages_visited > 1000000u)
        {
            return -1;
        }
        unsigned char *p = NULL;
        if (it->pg->get(it->pg, it->page, &p) != 0)
        {
            return -1;
        }
        const page_hdr_t *h = page_hdr_c(p);
        if (h->page_no != it->page || h->page_type != PT_DATA)
        {
            return -1;
        }
        uint32_t n = h->n_slots;
        if (n > PAGE_BODY_SIZE / VROW_SLOT_SIZE)
        {
            return -1;
        }
        uint32_t next = h->next_page;
        while (it->slot < n)
        {
            uint16_t idx = it->slot++;
            const vrow_slot_t *sl = vslot_c(p, idx);
            if (sl->len == 0)
            {
                continue;
            }
            uint32_t off = sl->off;
            uint32_t len = sl->len;
            if (off < PAGE_BODY_OFF || off + len > PAGE_SIZE)
            {
                return -1;
            }
            if (p[off] != 1)
            {
                continue; /* 墓碑行 */
            }
            *row_out = p + off;
            *len_out = len;
            if (page_out != NULL)
            {
                *page_out = it->page;
            }
            if (slot_out != NULL)
            {
                *slot_out = idx;
            }
            return 0;
        }
        it->page = next;
        it->slot = 0;
        if (next == 0)
        {
            it->done = 1;
        }
    }
    it->done = 1;
    return 1;
}