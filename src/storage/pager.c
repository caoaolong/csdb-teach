#define _POSIX_C_SOURCE 200809L /* fseeko / ftello */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "bufpool.h"
#include "engine.h"
#include "lock.h"
#include "pager.h"
#include "page.h"
#include "redo.h"
#include "txn.h"

static void pager_bind_ops(pager_t *pg)
{
    pg->close = pager_close;
    pg->disable_redo = pager_disable_redo;
    pg->get = pager_get;
    pg->mark_dirty = pager_mark_dirty;
    pg->lock_x = pager_lock_x;
    pg->lock_row = pager_lock_row;
    pg->write_row = pager_write_row;
    pg->restore_row = pager_restore_row;
    pg->flush = pager_flush;
    pg->log_dirty = pager_log_dirty;
    pg->ensure = pager_ensure;
    pg->grow = pager_grow;
    pg->init_page = pager_init_page;
    pg->restore_page = pager_restore_page;
    pg->get_npage = pager_npage;
    pg->read = pager_read;
    pg->write = pager_write;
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

/* 整页 FNV-1a 32，checksum 字段本身按 0 计（与 redo.c / bufpool.c 一致） */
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
    /* 共享缓冲池的页刷盘可能走另一条 FILE* 句柄；关闭 stdio 缓冲避免读到旧页数据 */
    setvbuf(pg->fp, NULL, _IONBF, 0);
    pg->writable = writable ? 1 : 0;
    pg->txn = txn;
    pg->lock_owner = lock_mgr_default()->new_owner(lock_mgr_default());
    pg->pool = bufpool_default();
    snprintf(pg->path, sizeof(pg->path), "%s", path);
    if (refresh_npage(pg) != 0 || pg->npage < 1)
    {
        fclose(pg->fp);
        free(pg);
        return NULL;
    }
    pager_bind_ops(pg);
    return pg;
}

pager_t *pager_create(const char *path)
{
    /* 重建同名文件：先丢弃旧文件在缓冲池中的页帧（不刷盘） */
    bufpool_default()->invalidate(bufpool_default(), path, 0, 0);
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
    setvbuf(pg->fp, NULL, _IONBF, 0);
    pg->writable = 1;
    pg->lock_owner = lock_mgr_default()->new_owner(lock_mgr_default());
    pg->pool = bufpool_default();
    snprintf(pg->path, sizeof(pg->path), "%s", path);
    unsigned char zero[PAGE_SIZE];
    memset(zero, 0, sizeof(zero));
    if (fwrite(zero, PAGE_SIZE, 1, pg->fp) != 1)
    {
        fclose(pg->fp);
        free(pg);
        return NULL;
    }
    pg->npage = 1;
    pager_bind_ops(pg);
    return pg;
}

void pager_disable_redo(pager_t *pg)
{
    if (pg != NULL)
    {
        pg->no_redo = 1;
    }
}

static uint32_t pager_lock_owner(const pager_t *pg)
{
    if (pg == NULL)
    {
        return 0;
    }
    if (pg->txn != NULL && pg->txn->is_active != NULL &&
        pg->txn->is_active(pg->txn))
    {
        return pg->txn->get_id(pg->txn);
    }
    return pg->lock_owner; /* 自动提交 / DDL：本 pager 句柄独有的临时 owner */
}

/* 页帧当前写者（与 mark_dirty_common 的归属口径一致：事务内=txn_id，否则 0=自动提交） */
static uint32_t pager_writer_id(const pager_t *pg)
{
    if (pg != NULL && pg->txn != NULL && pg->txn->is_active != NULL &&
        pg->txn->is_active(pg->txn))
    {
        return pg->txn->get_id(pg->txn);
    }
    return 0;
}

/* 修改页字节之前先“认领”缓冲池页帧：把上一个写者尚未落 redo 的差异段按它自己的
 * txn_id 写出，避免同页多事务写入时差异段被归属到最后一个写者（v6.3）。 */
static int pager_claim(pager_t *pg, uint32_t page_no)
{
    if (pg == NULL || pg->pool == NULL)
    {
        return 0;
    }
    return pg->pool->claim(pg->pool, pg->path, page_no, pager_writer_id(pg));
}

static int pager_lock_page(pager_t *pg, uint32_t page_no, int mode)
{
    if (pg == NULL || pg->no_lock)
    {
        return 0;
    }
    lock_mgr_t *lm = lock_mgr_default();
    int rc = lm->acquire_ex(lm, pg->path, page_no, LOCK_SLOT_NONE,
                            pager_lock_owner(pg), mode, pg->nowait);
    return rc == 0 ? 0 : -1;
}

/* 只对数据/索引页加读锁；元数据页（目录/表块/schema）读不加锁，写时再加 X 锁 */
static int page_needs_read_lock(uint16_t type)
{
    return type == PT_DATA || type == PT_IDX_LEAF || type == PT_IDX_INNER;
}

void pager_close(pager_t *pg)
{
    if (pg == NULL)
    {
        return;
    }
    /* 非事务句柄使用唯一临时 owner，语句结束时只释放本句柄请求的页锁；
     * 事务句柄的锁由 COMMIT/ROLLBACK 统一释放（严格 2PL）。 */
    if (!pg->no_lock && pg->lock_owner != 0 &&
        pager_lock_owner(pg) == pg->lock_owner)
    {
        lock_mgr_t *lm = lock_mgr_default();
        lm->release_owner_path(lm, pg->lock_owner, pg->path);
    }
    /* 只释放句柄：脏页留在共享缓冲池中，由淘汰 / CHECKPOINT / 显式 flush 刷盘 */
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
    /* 增长文件用伪页锁串行化：避免并发 rollback 截断别的已提交事务新页 */
    if (pager_lock_page(pg, LOCK_PAGE_EXTENT, LOCK_EXCLUSIVE) != 0)
    {
        return -1;
    }
    uint32_t owner = pager_lock_owner(pg);
    if (owner != 0 && pg->txn != NULL && pg->txn->is_active != NULL &&
        pg->txn->is_active(pg->txn) && !pg->txn->grew)
    {
        uint32_t start = pg->npage;
        if (redo_txn_grow(pg->path, owner, start) != 0)
        {
            return -1;
        }
        pg->txn->grew = 1;
        pg->txn->grow_npage = start;
    }
    uint32_t no = pg->npage;
    if (pg->ensure(pg, no + 1) != 0)
    {
        return -1;
    }
    *page_out = no;
    return 0;
}

int pager_init_page(pager_t *pg, uint32_t page_no, uint16_t type, uint16_t level)
{
    if (pg == NULL || pg->lock_x(pg, page_no) != 0)
    {
        return -1;
    }
    unsigned char *p = NULL;
    if (pg->get(pg, page_no, &p) != 0)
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
    return pg->mark_dirty(pg, page_no);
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
    bufpool_t *pool = pg->pool;
    bufpool_frame_t *fr = pool->find(pool, pg->path, page_no);
    if (fr == NULL)
    {
        fr = pool->acquire(pool, pg->path, page_no);
        if (fr == NULL)
        {
            return -1;
        }
        if (fseeko(pg->fp, (off_t)page_no * (off_t)PAGE_SIZE, SEEK_SET) != 0 ||
            fread(fr->data, PAGE_SIZE, 1, pg->fp) != 1)
        {
            perror("读页失败");
            memset(fr, 0, sizeof(*fr));
            fr->page_no = -1;
            fr->in_use = 0;
            return -1;
        }
        /* 页校验：存量 0 跳过（旧文件/扩零页） */
        {
            page_hdr_t *h = page_hdr(fr->data);
            if (h->checksum != 0 && h->checksum != page_checksum(fr->data))
            {
                fprintf(stderr, "页校验失败: 页 %u checksum %u != %u\n", page_no,
                        h->checksum, page_checksum(fr->data));
                memset(fr, 0, sizeof(*fr));
                fr->page_no = -1;
                fr->in_use = 0;
                return -1;
            }
        }
        fr->dirty = 0;
        fr->no_redo = 0;
        fr->txn_id = 0;
        memcpy(fr->clean, fr->data, PAGE_SIZE);
    }
    int need_lock = page_needs_read_lock(page_hdr(fr->data)->page_type);
    if (need_lock)
    {
        /* 等锁期间会临时让出存储闸门；pinned 防止该帧被其它线程淘汰 */
        fr->pinned++;
        int lrc = pager_lock_page(pg, page_no, LOCK_SHARED);
        fr->pinned--;
        if (lrc != 0)
        {
            return -1;
        }
    }
    *page_out = fr->data;
    return 0;
}

int pager_lock_x(pager_t *pg, uint32_t page_no)
{
    if (pg == NULL || !pg->writable)
    {
        return -1;
    }
    return pager_lock_page(pg, page_no, LOCK_EXCLUSIVE);
}

int pager_lock_row(pager_t *pg, uint32_t page_no, uint16_t slot, int mode)
{
    if (pg == NULL)
    {
        return -1;
    }
    if (pg->no_lock)
    {
        return 0;
    }
    lock_mgr_t *lm = lock_mgr_default();
    /* 行锁等待期间会释放存储闸门；pinned 保护调用方可能仍持有的页指针 */
    bufpool_frame_t *fr = pg->pool->find(pg->pool, pg->path, page_no);
    if (fr != NULL)
    {
        fr->pinned++;
    }
    int rc = lm->acquire_ex(lm, pg->path, page_no, (uint32_t)slot,
                            pager_lock_owner(pg), mode, pg->nowait);
    if (fr != NULL)
    {
        fr->pinned--;
    }
    return rc == 0 ? 0 : -1;
}

/* 标脏公共逻辑：capture_full=1 时捕获整页前像（结构修改）；
 * capture_full=0 时不捕获整页（行级改写已单独捕获 UNDO_ROW）。 */
static int mark_dirty_common(pager_t *pg, uint32_t page_no, int capture_full)
{
    bufpool_t *pool = pg->pool;
    bufpool_frame_t *fr = pool->find(pool, pg->path, page_no);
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
    /* 事务内第一次改这页：把载入/上次日志后的干净镜像交给 undo 日志（模块内去重） */
    if (capture_full && pg->txn != NULL && pg->txn->is_active(pg->txn) &&
        pg->txn->capture_page(pg->txn, pg->path, page_no, fr->clean) != 0)
    {
        fprintf(stderr, "写撤销日志失败（事务将中止）\n");
        return -1;
    }
    fr->dirty = 1;
    fr->txn_id = pager_writer_id(pg);
    fr->no_redo = pg->no_redo;
    /* 死锁牺牲者代价评估：事务内每修改一行/一页记 1 分（COMMIT/ROLLBACK 释放锁时清零）；
     * 非事务句柄（自动提交/DDL 的临时 owner）不记代价。 */
    if (!pg->no_lock && fr->txn_id != 0)
    {
        lock_mgr_t *lm = lock_mgr_default();
        lm->add_cost(lm, fr->txn_id, 1);
    }
    return 0;
}

int pager_mark_dirty(pager_t *pg, uint32_t page_no)
{
    if (pg == NULL || !pg->writable)
    {
        return -1;
    }
    if (pg->lock_x(pg, page_no) != 0)
    {
        return -1;
    }
    return mark_dirty_common(pg, page_no, 1);
}

int pager_write_row(pager_t *pg, uint32_t page_no, uint16_t slot,
                    uint32_t page_off, const void *buf, size_t len)
{
    if (pg == NULL || buf == NULL || len == 0 || page_off + len > PAGE_SIZE ||
        !pg->writable)
    {
        return -1;
    }
    if (pg->lock_row(pg, page_no, slot, LOCK_EXCLUSIVE) != 0)
    {
        return -1;
    }
    if (pg->ensure(pg, page_no + 1) != 0)
    {
        return -1;
    }
    unsigned char *page = NULL;
    if (pg->get(pg, page_no, &page) != 0)
    {
        return -1;
    }
    if (pager_claim(pg, page_no) != 0)
    {
        return -1;
    }
    if (pg->txn != NULL && pg->txn->is_active(pg->txn) &&
        pg->txn->capture_row != NULL &&
        pg->txn->capture_row(pg->txn, pg->path, page_no, page_off,
                             page + page_off, (uint32_t)len) != 0)
    {
        fprintf(stderr, "写行撤销日志失败（事务将中止）\n");
        return -1;
    }
    memcpy(page + page_off, buf, len);
    return mark_dirty_common(pg, page_no, 0);
}

int pager_restore_row(pager_t *pg, uint32_t page_no, uint32_t page_off,
                      const unsigned char *image, uint32_t len)
{
    if (pg == NULL || image == NULL || len == 0 || page_off + len > PAGE_SIZE ||
        !pg->writable)
    {
        return -1;
    }
    if (pg->ensure(pg, page_no + 1) != 0)
    {
        return -1;
    }
    unsigned char *page = NULL;
    if (pg->get(pg, page_no, &page) != 0)
    {
        return -1;
    }
    if (pager_claim(pg, page_no) != 0)
    {
        return -1;
    }
    memcpy(page + page_off, image, len);
    return mark_dirty_common(pg, page_no, 0);
}

int pager_restore_page(pager_t *pg, uint32_t page_no, const unsigned char *image)
{
    if (pg == NULL || image == NULL || !pg->writable)
    {
        return -1;
    }
    if (pg->lock_x(pg, page_no) != 0)
    {
        return -1;
    }
    unsigned char *page = NULL;
    if (pg->get(pg, page_no, &page) != 0)
    {
        return -1;
    }
    if (pager_claim(pg, page_no) != 0)
    {
        return -1;
    }
    memcpy(page, image, PAGE_SIZE);
    /* 还原页自带旧 checksum；写盘/写 redo 前会按当前内容重算，这里仅标脏 */
    return pg->mark_dirty(pg, page_no);
}

int pager_flush(pager_t *pg)
{
    if (pg == NULL)
    {
        return -1;
    }
    if (!pg->writable)
    {
        return 0;
    }
    return pg->pool->flush_path(pg->pool, pg->path);
}

int pager_log_dirty(pager_t *pg)
{
    if (pg == NULL)
    {
        return -1;
    }
    if (!pg->writable || pg->no_redo)
    {
        return 0;
    }
    return pg->pool->log_path(pg->pool, pg->path);
}

int pager_log_path(const char *db_path)
{
    if (db_path == NULL || db_path[0] == '\0')
    {
        return -1;
    }
    bufpool_t *pool = bufpool_default();
    return pool->log_path(pool, db_path);
}

int pager_flush_path(const char *db_path)
{
    if (db_path == NULL || db_path[0] == '\0')
    {
        return -1;
    }
    bufpool_t *pool = bufpool_default();
    return pool->flush_path(pool, db_path);
}

int pager_dirty_count(const char *db_path)
{
    if (db_path == NULL || db_path[0] == '\0')
    {
        return 0;
    }
    bufpool_t *pool = bufpool_default();
    int n = pool->dirty_count(pool, db_path);
    return n > 0 ? n : 0;
}

int pager_flush_path_batch(const char *db_path, int max_pages, int *remaining_out)
{
    if (db_path == NULL || db_path[0] == '\0')
    {
        return -1;
    }
    bufpool_t *pool = bufpool_default();
    return pool->flush_batch(pool, db_path, max_pages, remaining_out);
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
    if (pg->get(pg, page_no, &page) != 0)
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
    if (pg->lock_x(pg, page_no) != 0)
    {
        return -1;
    }
    if (pg->ensure(pg, page_no + 1) != 0)
    {
        return -1;
    }
    unsigned char *page = NULL;
    if (pg->get(pg, page_no, &page) != 0)
    {
        return -1;
    }
    if (pager_claim(pg, page_no) != 0)
    {
        return -1;
    }
    memcpy(page + page_off, buf, len);
    return pg->mark_dirty(pg, page_no);
}