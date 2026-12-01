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

static void print_esc(const char *s)
{
    char e[256];
    csv_escape(s, e, sizeof(e));
    fputs(e, stdout);
}

void db_print_row(const student_t *r)
{
    printf("%lld,", (long long)r->id);
    print_esc(r->student_no);
    putchar(',');
    print_esc(r->name);
    putchar(',');
    print_esc(r->gender);
    printf(",%d,", (int)r->age);
    print_esc(r->major);
    putchar(',');
    print_esc(r->grade);
    putchar(',');
    print_esc(r->course);
    printf(",%d,", (int)r->score);
    print_esc(r->email);
    putchar(',');
    print_esc(r->phone);
    putchar('\n');
}
