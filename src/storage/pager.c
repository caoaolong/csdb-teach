#define _POSIX_C_SOURCE 200809L /* fseeko / ftello */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "engine.h"
#include "pager.h"

_Static_assert(sizeof(page_header_t) == PAGE_HEADER_SIZE,
               "page_header_t must be 32 bytes");

typedef struct
{
    int64_t page_no; /* -1 = 空槽 */
    int dirty;
    unsigned char data[PAGE_SIZE];
} pager_frame_t;

static void fill_page_header(unsigned char *page, uint32_t page_no, uint16_t type,
                             uint32_t table_id, uint32_t index_id, uint16_t level)
{
    page_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, PAGE_MAGIC, sizeof(hdr.magic));
    hdr.type = type;
    hdr.level = level;
    hdr.page_no = page_no;
    hdr.table_id = table_id;
    hdr.index_id = index_id;
    hdr.slot_count = 0;
    memcpy(page, &hdr, sizeof(hdr));
}

struct pager
{
    FILE *fp;
    int writable;
    uint32_t npage;
    pager_frame_t frames[PAGER_CACHE_CAP];
};

static void frames_init(pager_t *pg)
{
    for (int i = 0; i < PAGER_CACHE_CAP; i++)
    {
        pg->frames[i].page_no = -1;
        pg->frames[i].dirty = 0;
    }
}

static int refresh_npage(pager_t *pg)
{
    if (fseeko(pg->fp, 0, SEEK_END) != 0)
    {
        return -1;
    }
    long long sz = ftello(pg->fp);
    if (sz < 0)
    {
        return -1;
    }
    if (sz % (long long)PAGE_SIZE != 0)
    {
        fprintf(stderr, "数据文件大小不是页对齐\n");
        return -1;
    }
    pg->npage = (uint32_t)(sz / (long long)PAGE_SIZE);
    return 0;
}

static int flush_frame(pager_t *pg, pager_frame_t *fr)
{
    if (!fr->dirty || fr->page_no < 0)
    {
        return 0;
    }
    if (!pg->writable)
    {
        return -1;
    }
    if (fseeko(pg->fp, fr->page_no * (off_t)PAGE_SIZE, SEEK_SET) != 0)
    {
        return -1;
    }
    if (fwrite(fr->data, PAGE_SIZE, 1, pg->fp) != 1)
    {
        return -1;
    }
    fr->dirty = 0;
    return 0;
}

static pager_frame_t *find_frame(pager_t *pg, uint32_t page_no)
{
    for (int i = 0; i < PAGER_CACHE_CAP; i++)
    {
        if (pg->frames[i].page_no == (int64_t)page_no)
        {
            return &pg->frames[i];
        }
    }
    return NULL;
}

static pager_frame_t *evict_slot(pager_t *pg)
{
    /* 教学用：优先空槽，否则踢 0 号（先刷脏） */
    for (int i = 0; i < PAGER_CACHE_CAP; i++)
    {
        if (pg->frames[i].page_no < 0)
        {
            return &pg->frames[i];
        }
    }
    if (flush_frame(pg, &pg->frames[0]) != 0)
    {
        return NULL;
    }
    pg->frames[0].page_no = -1;
    return &pg->frames[0];
}

pager_t *pager_open(const char *path, int writable)
{
    pager_t *pg = (pager_t *)calloc(1, sizeof(*pg));
    if (pg == NULL)
    {
        return NULL;
    }
    pg->fp = fopen(path, writable ? "r+b" : "rb");
    if (pg->fp == NULL)
    {
        free(pg);
        return NULL;
    }
    pg->writable = writable ? 1 : 0;
    frames_init(pg);
    if (refresh_npage(pg) != 0 || pg->npage < 1)
    {
        fclose(pg->fp);
        free(pg);
        return NULL;
    }
    return pg;
}

pager_t *pager_create(const char *path)
{
    pager_t *pg = (pager_t *)calloc(1, sizeof(*pg));
    if (pg == NULL)
    {
        return NULL;
    }
    pg->fp = fopen(path, "w+b");
    if (pg->fp == NULL)
    {
        free(pg);
        return NULL;
    }
    pg->writable = 1;
    frames_init(pg);
    unsigned char zero[PAGE_SIZE];
    memset(zero, 0, sizeof(zero));
    fill_page_header(zero, 0, PAGE_TYPE_META, 0, 0, 0);
    if (fwrite(zero, PAGE_SIZE, 1, pg->fp) != 1)
    {
        fclose(pg->fp);
        free(pg);
        return NULL;
    }
    pg->npage = 1;
    return pg;
}

void pager_close(pager_t *pg)
{
    if (pg == NULL)
    {
        return;
    }
    if (pg->writable)
    {
        (void)pager_flush(pg);
    }
    fclose(pg->fp);
    free(pg);
}

uint32_t pager_npage(const pager_t *pg)
{
    return pg != NULL ? pg->npage : 0;
}

int pager_ensure(pager_t *pg, uint32_t page_count)
{
    if (pg == NULL || !pg->writable)
    {
        return -1;
    }
    while (pg->npage < page_count)
    {
        unsigned char zero[PAGE_SIZE];
        memset(zero, 0, sizeof(zero));
        fill_page_header(zero, pg->npage, PAGE_TYPE_FREE, 0, 0, 0);
        if (fseeko(pg->fp, 0, SEEK_END) != 0 ||
            fwrite(zero, PAGE_SIZE, 1, pg->fp) != 1)
        {
            return -1;
        }
        pg->npage++;
    }
    return 0;
}

int pager_get(pager_t *pg, uint32_t page_no, unsigned char **page_out)
{
    if (pg == NULL || page_out == NULL)
    {
        return -1;
    }
    if (page_no >= pg->npage)
    {
        fprintf(stderr, "页号越界: %u (npage=%u)\n", page_no, pg->npage);
        return -1;
    }
    pager_frame_t *fr = find_frame(pg, page_no);
    if (fr == NULL)
    {
        fr = evict_slot(pg);
        if (fr == NULL)
        {
            return -1;
        }
        if (fseeko(pg->fp, (off_t)page_no * (off_t)PAGE_SIZE, SEEK_SET) != 0 ||
            fread(fr->data, PAGE_SIZE, 1, pg->fp) != 1)
        {
            perror("读页失败");
            return -1;
        }
        fr->page_no = (int64_t)page_no;
        fr->dirty = 0;
    }
    *page_out = fr->data;
    return 0;
}

int pager_format_page(pager_t *pg, uint32_t page_no, uint16_t type,
                      uint32_t table_id, uint32_t index_id, uint16_t level)
{
    if (pg == NULL || !pg->writable)
    {
        return -1;
    }
    if (pager_ensure(pg, page_no + 1) != 0)
    {
        return -1;
    }
    unsigned char *page = NULL;
    if (pager_get(pg, page_no, &page) != 0)
    {
        return -1;
    }
    fill_page_header(page, page_no, type, table_id, index_id, level);
    return pager_mark_dirty(pg, page_no);
}

int pager_read_page_header(pager_t *pg, uint32_t page_no, page_header_t *out)
{
    if (pg == NULL || out == NULL)
    {
        return -1;
    }
    unsigned char *page = NULL;
    if (pager_get(pg, page_no, &page) != 0)
    {
        return -1;
    }
    memcpy(out, page, sizeof(*out));
    if (memcmp(out->magic, PAGE_MAGIC, sizeof(out->magic)) != 0 ||
        out->page_no != page_no)
    {
        return -1;
    }
    return 0;
}

int pager_write_page_header(pager_t *pg, const page_header_t *hdr)
{
    if (pg == NULL || hdr == NULL || !pg->writable)
    {
        return -1;
    }
    if (memcmp(hdr->magic, PAGE_MAGIC, sizeof(hdr->magic)) != 0)
    {
        return -1;
    }
    unsigned char *page = NULL;
    if (pager_get(pg, hdr->page_no, &page) != 0)
    {
        return -1;
    }
    memcpy(page, hdr, sizeof(*hdr));
    return pager_mark_dirty(pg, hdr->page_no);
}

int pager_set_slot_count(pager_t *pg, uint32_t page_no, uint16_t slot_count)
{
    page_header_t hdr;
    if (pager_read_page_header(pg, page_no, &hdr) != 0)
    {
        return -1;
    }
    hdr.slot_count = slot_count;
    return pager_write_page_header(pg, &hdr);
}

int pager_mark_dirty(pager_t *pg, uint32_t page_no)
{
    if (pg == NULL || !pg->writable)
    {
        return -1;
    }
    pager_frame_t *fr = find_frame(pg, page_no);
    if (fr == NULL)
    {
        return -1;
    }
    fr->dirty = 1;
    return 0;
}

int pager_flush(pager_t *pg)
{
    if (pg == NULL)
    {
        return -1;
    }
    for (int i = 0; i < PAGER_CACHE_CAP; i++)
    {
        if (flush_frame(pg, &pg->frames[i]) != 0)
        {
            return -1;
        }
    }
    if (fflush(pg->fp) != 0)
    {
        return -1;
    }
    if (pg->writable && file_fsync(pg->fp) != 0)
    {
        return -1;
    }
    return 0;
}

int pager_read(pager_t *pg, int64_t off, void *buf, size_t len)
{
    if (pg == NULL || buf == NULL || len == 0 || off < 0)
    {
        return -1;
    }
    uint32_t page_no = (uint32_t)((uint64_t)off / PAGE_SIZE);
    uint32_t page_off = (uint32_t)((uint64_t)off % PAGE_SIZE);
    if ((uint64_t)page_off + len > PAGE_SIZE)
    {
        fprintf(stderr, "pager_read: 跨页或越界（教学格式行不应跨页）\n");
        return -1;
    }
    unsigned char *page = NULL;
    if (pager_get(pg, page_no, &page) != 0)
    {
        return -1;
    }
    memcpy(buf, page + page_off, len);
    return 0;
}

int pager_write(pager_t *pg, int64_t off, const void *buf, size_t len)
{
    if (pg == NULL || buf == NULL || len == 0 || off < 0 || !pg->writable)
    {
        return -1;
    }
    uint32_t page_no = (uint32_t)((uint64_t)off / PAGE_SIZE);
    uint32_t page_off = (uint32_t)((uint64_t)off % PAGE_SIZE);
    if ((uint64_t)page_off + len > PAGE_SIZE)
    {
        fprintf(stderr, "pager_write: 跨页或越界（教学格式行不应跨页）\n");
        return -1;
    }
    if (pager_ensure(pg, page_no + 1) != 0)
    {
        return -1;
    }
    unsigned char *page = NULL;
    if (pager_get(pg, page_no, &page) != 0)
    {
        return -1;
    }
    memcpy(page + page_off, buf, len);
    return pager_mark_dirty(pg, page_no);
}
