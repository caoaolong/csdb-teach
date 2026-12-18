#define _POSIX_C_SOURCE 200809L /* fseeko / ftello */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "engine.h"
#include "pager.h"
#include "redo.h"
#include "txn.h"

typedef struct
{
    int64_t page_no; /* -1 = 空槽 */
    int dirty;
    unsigned char data[PAGE_SIZE];
    /* 首次载入时的干净镜像：事务第一次标脏时取它做撤销前像 */
    unsigned char clean[PAGE_SIZE];
} pager_frame_t;

struct pager
{
    FILE *fp;
    int writable;
    txn_t *txn; /* 所属事务（可 NULL）：标脏时交给它捕获撤销前像 */
    int no_redo; /* 1 = 不写 redo（import 重建临时库时用，完成后原子替换/重置日志） */
    uint32_t npage;
    int cursor; /* 轮转淘汰游标（CLOCK 简化） */
    char path[PATH_CAP];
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

/* 整页 FNV-1a 32，checksum 字段本身按 0 计 */
static uint32_t page_checksum(const unsigned char *p)
{
    uint32_t h = 2166136261u;
    size_t off = offsetof(page_hdr_t, checksum);
    for (size_t i = 0; i < PAGE_SIZE; i++)
    {
        unsigned char c = (i >= off && i < off + sizeof(uint32_t)) ? 0 : p[i];
        h ^= c;
        h *= 16777619u;
    }
    return h;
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
    /* 写入协议：数据页落盘前先追加 REDO_PAGE 并 fsync，记录里只取差异字节段 */
    if (!pg->no_redo)
    {
        uint32_t tid = (pg->txn != NULL && txn_is_active(pg->txn))
                           ? txn_get_id(pg->txn)
                           : 0;
        uint64_t lsn = 0;
        if (redo_append_page(pg->path, tid, (uint32_t)fr->page_no, fr->clean,
                             fr->data, &lsn) != 0)
        {
            fprintf(stderr, "写 redo 日志失败（页 %lld）\n", (long long)fr->page_no);
            return -1;
        }
        page_hdr(fr->data)->page_lsn = lsn;
    }
    page_hdr(fr->data)->checksum = page_checksum(fr->data);
    if (fseeko(pg->fp, fr->page_no * (off_t)PAGE_SIZE, SEEK_SET) != 0)
    {
        return -1;
    }
    if (fwrite(fr->data, PAGE_SIZE, 1, pg->fp) != 1)
    {
        return -1;
    }
    fr->dirty = 0;
    /* 已落盘内容成为下一次差异记录与撤销捕获的基准干净镜像 */
    memcpy(fr->clean, fr->data, PAGE_SIZE);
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
    /* 轮转淘汰：优先空槽；全满时淘汰游标所指帧（先刷脏）。
     * 早先版本恒踢 0 号帧，而 0 号页正是元数据页，等于每次都把最热的页踢掉。 */
    for (int n = 0; n < PAGER_CACHE_CAP; n++)
    {
        int i = (pg->cursor + n) % PAGER_CACHE_CAP;
        if (pg->frames[i].page_no < 0)
        {
            pg->cursor = (i + 1) % PAGER_CACHE_CAP;
            return &pg->frames[i];
        }
    }
    int i = pg->cursor;
    if (flush_frame(pg, &pg->frames[i]) != 0)
    {
        return NULL;
    }
    pg->frames[i].page_no = -1;
    pg->cursor = (i + 1) % PAGER_CACHE_CAP;
    return &pg->frames[i];
}

pager_t *pager_open(const char *path, int writable)
{
    return pager_open_txn(path, writable, NULL);
}

pager_t *pager_open_txn(const char *path, int writable, txn_t *txn)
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
    pg->txn = txn;
    snprintf(pg->path, sizeof(pg->path), "%s", path);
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
    snprintf(pg->path, sizeof(pg->path), "%s", path);
    frames_init(pg);
    unsigned char zero[PAGE_SIZE];
    memset(zero, 0, sizeof(zero));
    if (fwrite(zero, PAGE_SIZE, 1, pg->fp) != 1)
    {
        fclose(pg->fp);
        free(pg);
        return NULL;
    }
    pg->npage = 1;
    return pg;
}

void pager_disable_redo(pager_t *pg)
{
    if (pg != NULL)
    {
        pg->no_redo = 1;
    }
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
        if (fseeko(pg->fp, 0, SEEK_END) != 0 ||
            fwrite(zero, PAGE_SIZE, 1, pg->fp) != 1)
        {
            return -1;
        }
        pg->npage++;
    }
    return 0;
}

int pager_grow(pager_t *pg, uint32_t *page_out)
{
    if (pg == NULL || !pg->writable || page_out == NULL)
    {
        return -1;
    }
    uint32_t no = pg->npage;
    if (pager_ensure(pg, no + 1) != 0)
    {
        return -1;
    }
    *page_out = no;
    return 0;
}

int pager_init_page(pager_t *pg, uint32_t page_no, uint16_t type, uint16_t level)
{
    unsigned char *p = NULL;
    if (pager_get(pg, page_no, &p) != 0)
    {
        return -1;
    }
    memset(p, 0, PAGE_SIZE);
    page_hdr_t *h = page_hdr(p);
    h->page_no = page_no;
    h->page_type = type;
    h->level = level;
    h->n_slots = 0;
    h->free_off = (uint16_t)PAGE_BODY_OFF;
    h->prev_page = 0;
    h->next_page = 0;
    return pager_mark_dirty(pg, page_no);
}

const char *page_type_name(uint16_t type)
{
    switch (type)
    {
    case PT_FREE:
        return "free";
    case PT_META:
        return "meta";
    case PT_DATA:
        return "data";
    case PT_IDX_LEAF:
        return "index-leaf";
    case PT_IDX_INNER:
        return "index-inner";
    default:
        return "unknown";
    }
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
        /* 页校验：存量 0 跳过（旧文件/扩零页） */
        {
            page_hdr_t *h = page_hdr(fr->data);
            if (h->checksum != 0 && h->checksum != page_checksum(fr->data))
            {
                fprintf(stderr, "页校验失败: 页 %u checksum %u != %u\n", page_no,
                        h->checksum, page_checksum(fr->data));
                return -1;
            }
        }
        fr->page_no = (int64_t)page_no;
        fr->dirty = 0;
        memcpy(fr->clean, fr->data, PAGE_SIZE);
    }
    *page_out = fr->data;
    return 0;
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
    page_hdr_t *h = page_hdr(fr->data);
    if ((h->page_type == PT_IDX_LEAF || h->page_type == PT_IDX_INNER) &&
        h->n_slots <= IDX_REC_CAP)
    {
        h->frag_bytes = (uint16_t)((IDX_REC_CAP - h->n_slots) * IDX_REC_SIZE);
    }
    /* 事务内第一次改这页：把载入时的干净镜像交给 undo 日志（模块内去重） */
    if (pg->txn != NULL && txn_capture_page(pg->txn, pg->path, page_no, fr->clean) != 0)
    {
        fprintf(stderr, "写撤销日志失败（事务将中止）\n");
        return -1;
    }
    fr->dirty = 1;
    return 0;
}

int pager_restore_page(pager_t *pg, uint32_t page_no, const unsigned char *image)
{
    if (pg == NULL || image == NULL || !pg->writable)
    {
        return -1;
    }
    unsigned char *page = NULL;
    if (pager_get(pg, page_no, &page) != 0)
    {
        return -1;
    }
    memcpy(page, image, PAGE_SIZE);
    /* 还原页自带旧 checksum；flush_frame 会按当前内容重算，这里仅标脏 */
    return pager_mark_dirty(pg, page_no);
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
