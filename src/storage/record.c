#define _POSIX_C_SOURCE 200809L /* fseeko 需要 */

#include <stdio.h>
#include <string.h>

#include "engine.h"
#include "record.h"

_Static_assert(sizeof(db_header_t) == 64, "db_header_t must be 64 bytes");
_Static_assert(sizeof(student_t) == 280, "student_t must be 280 bytes");
_Static_assert((size_t)FREE_NEXT_OFF + sizeof(int64_t) <= sizeof(student_t),
               "free link must fit in a row");
_Static_assert((PAGE_SIZE - PAGE_HEADER_SIZE) / 280u >= 1u,
               "page payload must hold at least one student row");

uint32_t db_rows_per_page(uint32_t row_size)
{
    if (row_size == 0 || row_size > PAGE_SIZE - PAGE_HEADER_SIZE)
    {
        return 0;
    }
    return (PAGE_SIZE - PAGE_HEADER_SIZE) / row_size;
}

long long db_row_offset(uint64_t rid, uint32_t row_size)
{
    uint32_t rpp = db_rows_per_page(row_size);
    if (rpp == 0)
    {
        return -1;
    }
    uint64_t page = 1ull + rid / rpp;
    uint64_t slot = rid % rpp;
    return (long long)(page * (uint64_t)PAGE_SIZE + PAGE_HEADER_SIZE +
                       slot * (uint64_t)row_size);
}

uint32_t db_data_page_count(uint64_t row_count, uint32_t row_size)
{
    uint32_t rpp = db_rows_per_page(row_size);
    if (rpp == 0)
    {
        return 0;
    }
    return (uint32_t)((row_count + rpp - 1) / rpp);
}

long long db_file_size_for_rows(uint64_t row_count, uint32_t row_size)
{
    if (db_rows_per_page(row_size) == 0)
    {
        return -1;
    }
    uint64_t data_pages = db_data_page_count(row_count, row_size);
    return (long long)((1ull + data_pages) * (uint64_t)PAGE_SIZE);
}

int db_read_header(FILE *fp, db_header_t *out)
{
    /* Page 0 先是 32B 页头，db_header_t 紧随其后 */
    if (fseeko(fp, (off_t)PAGE_HEADER_SIZE, SEEK_SET) != 0 ||
        fread(out, sizeof(*out), 1, fp) != 1)
    {
        return -1;
    }
    if (memcmp(out->magic, DB_MAGIC, DB_MAGIC_LEN) != 0 || out->version != DB_VERSION)
    {
        return -1;
    }
    return 0;
}

int db_header_load(pager_t *pg, db_header_t *out)
{
    if (pager_read(pg, PAGE_HEADER_SIZE, out, sizeof(*out)) != 0)
    {
        return -1;
    }
    if (memcmp(out->magic, DB_MAGIC, DB_MAGIC_LEN) != 0 || out->version != DB_VERSION)
    {
        return -1;
    }
    return 0;
}

int db_header_store(pager_t *pg, const db_header_t *hdr)
{
    return pager_write(pg, PAGE_HEADER_SIZE, hdr, sizeof(*hdr));
}

/* 槽位入链：链指针写槽位 [8,16)，头指针指向本槽 */
int db_free_push(pager_t *pg, int64_t slot_off)
{
    db_header_t hdr;
    if (db_header_load(pg, &hdr) != 0)
    {
        return -1;
    }
    int64_t head = (int64_t)hdr.free_head;
    if (pager_write(pg, slot_off + FREE_NEXT_OFF, &head, sizeof(head)) != 0)
    {
        return -1;
    }
    hdr.free_head = (uint64_t)slot_off;
    return db_header_store(pg, &hdr);
}

/* 头指针出链：返回槽位偏移；空链返回 1 */
int db_free_pop(pager_t *pg, int64_t *slot_out)
{
    db_header_t hdr;
    if (db_header_load(pg, &hdr) != 0)
    {
        return -1;
    }
    if (hdr.free_head == 0)
    {
        return 1;
    }
    int64_t slot = (int64_t)hdr.free_head;
    if (slot < (int64_t)PAGE_SIZE)
    {
        return -1;
    }
    int64_t next = 0;
    if (pager_read(pg, slot + FREE_NEXT_OFF, &next, sizeof(next)) != 0)
    {
        return -1;
    }
    hdr.free_head = (uint64_t)next;
    if (db_header_store(pg, &hdr) != 0)
    {
        return -1;
    }
    *slot_out = slot;
    return 0;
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
