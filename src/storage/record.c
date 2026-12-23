#define _POSIX_C_SOURCE 200809L /* fseeko 需要 */

#include <stdio.h>
#include <string.h>

#include "engine.h"
#include "record.h"

_Static_assert(sizeof(db_header_t) == 56, "db_header_t must be 56 bytes");
_Static_assert(sizeof(student_t) == 280, "student_t must be 280 bytes");
_Static_assert((size_t)FREE_NEXT_OFF + sizeof(int64_t) <= sizeof(student_t),
               "free link must fit in a row");
_Static_assert(PAGE_BODY_SIZE / 280u >= 1u, "page must hold at least one student row");

uint32_t db_rows_per_page(uint32_t row_size)
{
    if (row_size == 0 || row_size > PAGE_BODY_SIZE)
    {
        return 0;
    }
    return PAGE_BODY_SIZE / row_size;
}

long long db_slot_to_off(uint32_t page_no, uint16_t slot, uint32_t row_size)
{
    uint32_t rpp = db_rows_per_page(row_size);
    if (rpp == 0 || slot >= rpp)
    {
        return -1;
    }
    return (long long)page_no * (long long)PAGE_SIZE + (long long)PAGE_BODY_OFF +
           (long long)slot * (long long)row_size;
}

int db_off_to_slot(long long off, uint32_t row_size, uint32_t *page_out, uint16_t *slot_out)
{
    uint32_t rpp = db_rows_per_page(row_size);
    if (rpp == 0 || off < (long long)PAGE_SIZE)
    {
        return -1;
    }
    uint32_t page = (uint32_t)(off / (long long)PAGE_SIZE);
    long long in_page = off % (long long)PAGE_SIZE;
    if (in_page < (long long)PAGE_BODY_OFF)
    {
        return -1;
    }
    long long rem = in_page - (long long)PAGE_BODY_OFF;
    if (rem % (long long)row_size != 0)
    {
        return -1;
    }
    long long slot = rem / (long long)row_size;
    if (slot < 0 || slot >= (long long)rpp)
    {
        return -1;
    }
    *page_out = page;
    *slot_out = (uint16_t)slot;
    return 0;
}

int db_header_load(pager_t *pg, db_header_t *out)
{
    if (out->meta_page == 0)
    {
        fprintf(stderr, "表元数据页号未设置\n");
        return -1;
    }
    if (pg->read(pg, (int64_t)out->meta_page * (int64_t)PAGE_SIZE + PAGE_BODY_OFF,
                   out, sizeof(*out)) != 0)
    {
        return -1;
    }
    if (out->version == DB_TABLE_VERSION)
    {
        if (out->row_size != sizeof(student_t))
        {
            fprintf(stderr, "表元数据损坏或版本不支持: 页 %u\n", out->meta_page);
            return -1;
        }
    }
    else if (out->version == DB_TABLE_VERSION_SCHEMA)
    {
        /* 通用表 v2：row_size>0 为旧定长行兼容布局；row_size==0 为 Phase 4 变长行 */
        if (out->row_size != 0 &&
            (out->row_size < 16 || out->row_size > PAGE_BODY_SIZE))
        {
            fprintf(stderr, "表元数据损坏（通用表行宽非法）: 页 %u\n", out->meta_page);
            return -1;
        }
    }
    else
    {
        fprintf(stderr, "表元数据损坏或版本不支持: 页 %u\n", out->meta_page);
        return -1;
    }
    return 0;
}

int db_header_store(pager_t *pg, const db_header_t *hdr)
{
    if (hdr->meta_page == 0)
    {
        fprintf(stderr, "表元数据页号未设置\n");
        return -1;
    }
    return pg->write(pg, (int64_t)hdr->meta_page * (int64_t)PAGE_SIZE + PAGE_BODY_OFF,
                       hdr, sizeof(*hdr));
}

int db_data_page_new(pager_t *pg, db_header_t *hdr, uint32_t *page_out)
{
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
    if (pg->init_page(pg, page, PT_DATA, 0) != 0)
    {
        return -1;
    }
    unsigned char *p = NULL;
    if (pg->get(pg, page, &p) != 0)
    {
        return -1;
    }
    page_hdr_t *h = page_hdr(p);
    h->prev_page = hdr->data_last;
    h->next_page = 0;
    if (pg->mark_dirty(pg, page) != 0)
    {
        return -1;
    }
    if (hdr->data_last != 0)
    {
        if (pg->lock_x(pg, hdr->data_last) != 0)
        {
            return -1;
        }
        unsigned char *last = NULL;
        if (pg->get(pg, hdr->data_last, &last) != 0)
        {
            return -1;
        }
        page_hdr(last)->next_page = page;
        if (pg->mark_dirty(pg, hdr->data_last) != 0)
        {
            return -1;
        }
    }
    else
    {
        hdr->data_first = page;
    }
    hdr->data_last = page;
    if (db_header_store(pg, hdr) != 0)
    {
        return -1;
    }
    *page_out = page;
    return 0;
}

/* 槽位入链：链指针写槽位 [8,16)，头指针指向本槽 */
int db_free_push(pager_t *pg, db_header_t *hdr, int64_t slot_off)
{
    int64_t head = (int64_t)hdr->free_slot_head;
    if (pg->write(pg, slot_off + FREE_NEXT_OFF, &head, sizeof(head)) != 0)
    {
        return -1;
    }
    hdr->free_slot_head = (uint64_t)slot_off;
    return db_header_store(pg, hdr);
}

/* 头指针出链：返回槽位偏移；空链返回 1 */
int db_free_pop(pager_t *pg, db_header_t *hdr, int64_t *slot_out)
{
    if (hdr->free_slot_head == 0)
    {
        return 1;
    }
    int64_t slot = (int64_t)hdr->free_slot_head;
    if (slot < (int64_t)PAGE_SIZE)
    {
        return -1;
    }
    int64_t next = 0;
    if (pg->read(pg, slot + FREE_NEXT_OFF, &next, sizeof(next)) != 0)
    {
        return -1;
    }
    hdr->free_slot_head = (uint64_t)next;
    if (db_header_store(pg, hdr) != 0)
    {
        return -1;
    }
    *slot_out = slot;
    return 0;
}

int db_free_page_pop(pager_t *pg, db_header_t *hdr, uint32_t *page_out)
{
    if (hdr->free_page_head == 0)
    {
        return 1;
    }
    uint32_t page = hdr->free_page_head;
    unsigned char *p = NULL;
    if (pg->get(pg, page, &p) != 0)
    {
        return -1;
    }
    page_hdr_t *h = page_hdr(p);
    if (h->page_type != PT_FREE)
    {
        return -1;
    }
    hdr->free_page_head = h->next_page;
    if (db_header_store(pg, hdr) != 0)
    {
        return -1;
    }
    *page_out = page;
    return 0;
}

int db_free_page_push(pager_t *pg, db_header_t *hdr, uint32_t page_no)
{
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
    memset(p, 0, PAGE_SIZE);
    h->page_no = page_no;
    h->page_type = PT_FREE;
    h->next_page = hdr->free_page_head;
    if (pg->mark_dirty(pg, page_no) != 0)
    {
        return -1;
    }
    hdr->free_page_head = page_no;
    return db_header_store(pg, hdr);
}

void db_print_row(const student_t *r)
{
    char buf[1024];
    if (db_row_to_csv(r, buf, sizeof(buf)) == 0)
    {
        printf("%s\n", buf);
    }
}

int db_row_to_csv(const student_t *r, char *out, size_t cap)
{
    char e[256];
    int n = snprintf(out, cap, "%lld,", (long long)r->id);
    if (n < 0 || (size_t)n >= cap)
    {
        return -1;
    }
    size_t pos = (size_t)n;
    const char *texts[] = {r->student_no, r->name, r->gender, r->major,
                           r->grade, r->course, r->email, r->phone};
    /* 文本列输出顺序：sn,name,gender | major,grade,course | email,phone */
    for (size_t i = 0; i < 3; i++)
    {
        csv_escape(texts[i], e, sizeof(e));
        n = snprintf(out + pos, cap - pos, "%s,", e);
        if (n < 0 || (size_t)n >= cap - pos)
        {
            return -1;
        }
        pos += (size_t)n;
    }
    n = snprintf(out + pos, cap - pos, "%d,", (int)r->age);
    if (n < 0 || (size_t)n >= cap - pos)
    {
        return -1;
    }
    pos += (size_t)n;
    for (size_t i = 3; i < 6; i++)
    {
        csv_escape(texts[i], e, sizeof(e));
        n = snprintf(out + pos, cap - pos, "%s,", e);
        if (n < 0 || (size_t)n >= cap - pos)
        {
            return -1;
        }
        pos += (size_t)n;
    }
    n = snprintf(out + pos, cap - pos, "%d,", (int)r->score);
    if (n < 0 || (size_t)n >= cap - pos)
    {
        return -1;
    }
    pos += (size_t)n;
    csv_escape(texts[6], e, sizeof(e));
    n = snprintf(out + pos, cap - pos, "%s,", e);
    if (n < 0 || (size_t)n >= cap - pos)
    {
        return -1;
    }
    pos += (size_t)n;
    csv_escape(texts[7], e, sizeof(e));
    n = snprintf(out + pos, cap - pos, "%s", e);
    if (n < 0 || (size_t)n >= cap - pos)
    {
        return -1;
    }
    return 0;
}
