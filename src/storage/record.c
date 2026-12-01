#define _POSIX_C_SOURCE 200809L /* fseeko 需要 */

#include <string.h>

#include "engine.h"
#include "record.h"

_Static_assert(sizeof(db_header_t) == 32, "db_header_t must be 32 bytes");
_Static_assert(sizeof(student_t) == 280, "student_t must be 280 bytes");
_Static_assert((size_t)FREE_NEXT_OFF + sizeof(int64_t) <= sizeof(student_t),
               "free link must fit in a row");

long long db_row_offset(uint64_t rid, uint32_t row_size)
{
    return (long long)(sizeof(db_header_t) + rid * (uint64_t)row_size);
}

int db_read_header(FILE *fp, db_header_t *out)
{
    if (fread(out, sizeof(*out), 1, fp) != 1)
    {
        return -1;
    }
    if (memcmp(out->magic, DB_MAGIC, DB_MAGIC_LEN) != 0 || out->version != DB_VERSION)
    {
        return -1;
    }
    return 0;
}

/* 槽位入链：链指针写槽位 [8,16)，头指针指向本槽 */
int db_free_push(FILE *fp, int64_t slot_off)
{
    db_header_t hdr;
    if (fseeko(fp, 0, SEEK_SET) != 0 || db_read_header(fp, &hdr) != 0)
    {
        return -1;
    }
    int64_t head = (int64_t)hdr.free_head;
    if (fseeko(fp, slot_off + FREE_NEXT_OFF, SEEK_SET) != 0 ||
        fwrite(&head, sizeof(head), 1, fp) != 1)
    {
        return -1;
    }
    hdr.free_head = (uint64_t)slot_off;
    if (fseeko(fp, 0, SEEK_SET) != 0 || fwrite(&hdr, sizeof(hdr), 1, fp) != 1)
    {
        return -1;
    }
    return 0;
}

/* 头指针出链：返回槽位偏移；空链返回 1 */
int db_free_pop(FILE *fp, int64_t *slot_out)
{
    db_header_t hdr;
    if (fseeko(fp, 0, SEEK_SET) != 0 || db_read_header(fp, &hdr) != 0)
    {
        return -1;
    }
    if (hdr.free_head == 0)
    {
        return 1;
    }
    int64_t slot = (int64_t)hdr.free_head;
    if (slot < (int64_t)sizeof(db_header_t))
    {
        return -1;
    }
    int64_t next = 0;
    if (fseeko(fp, slot + FREE_NEXT_OFF, SEEK_SET) != 0 ||
        fread(&next, sizeof(next), 1, fp) != 1)
    {
        return -1;
    }
    hdr.free_head = (uint64_t)next;
    if (fseeko(fp, 0, SEEK_SET) != 0 || fwrite(&hdr, sizeof(hdr), 1, fp) != 1)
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
