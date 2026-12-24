#define _POSIX_C_SOURCE 200809L /* fseeko / ftello */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bufpool.h"
#include "engine.h"
#include "lock.h"
#include "page.h"
#include "redo.h"

/* 整页 FNV-1a 32，checksum 字段本身按 0 计（与 pager.c / redo.c 一致） */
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

static int path_equal(const char *a, const char *b)
{
    return (a != NULL && b != NULL && strcmp(a, b) == 0);
}

static int frame_log(bufpool_t *pool, bufpool_frame_t *fr)
{
    (void)pool;
    if (fr == NULL || !fr->in_use || !fr->dirty)
    {
        return 0;
    }
    /* 自上次 log/写盘以来内容没变：无需重复写 REDO_PAGE */
    if (memcmp(fr->data, fr->clean, PAGE_SIZE) == 0)
    {
        return 0;
    }
    if (fr->no_redo)
    {
        return 0;
    }
    uint64_t lsn = 0;
    /* WAL 规则：先追加 REDO_PAGE 并 fsync（redo_append_page 内部 fsync），
     * 之后才允许把数据页写回磁盘。 */
    if (redo_append_page(fr->path, fr->txn_id, (uint32_t)fr->page_no, fr->clean,
                         fr->data, &lsn) != 0)
    {
        fprintf(stderr, "写 redo 日志失败（页 %lld）\n", (long long)fr->page_no);
        return -1;
    }
    page_hdr_t *h = page_hdr(fr->data);
    h->page_lsn = lsn;
    h->checksum = page_checksum(fr->data);
    memcpy(fr->clean, fr->data, PAGE_SIZE);
    return 0;
}

static int frame_write(bufpool_frame_t *fr, FILE *fp)
{
    if (fr == NULL || !fr->in_use || !fr->dirty)
    {
        return 0;
    }
    if (fseeko(fp, fr->page_no * (off_t)PAGE_SIZE, SEEK_SET) != 0)
    {
        return -1;
    }
    if (fwrite(fr->data, PAGE_SIZE, 1, fp) != 1)
    {
        return -1;
    }
    fr->dirty = 0;
    return 0;
}

static bufpool_frame_t *pool_find(bufpool_t *pool, const char *path, uint32_t page_no)
{
    if (pool == NULL || path == NULL)
    {
        return NULL;
    }
    for (int i = 0; i < BUFPOOL_FRAMES; i++)
    {
        bufpool_frame_t *fr = &pool->frames[i];
        if (fr->in_use && fr->page_no == (int64_t)page_no &&
            path_equal(fr->path, path))
        {
            fr->ref = 1;
            return fr;
        }
    }
    return NULL;
}

static int flush_one_frame(bufpool_t *pool, bufpool_frame_t *fr)
{
    if (!fr->in_use || !fr->dirty)
    {
        return 0;
    }
    if (frame_log(pool, fr) != 0)
    {
        return -1;
    }
    FILE *fp = fopen(fr->path, "r+b");
    if (fp == NULL)
    {
        fprintf(stderr, "刷出脏页时打开数据文件失败: %s\n", fr->path);
        return -1;
    }
    int rc = frame_write(fr, fp);
    if (rc == 0 && (fflush(fp) != 0 || file_fsync(fp) != 0))
    {
        rc = -1;
    }
    fclose(fp);
    return rc;
}

static int frame_protected(bufpool_frame_t *fr)
{
    if (fr == NULL || !fr->in_use)
    {
        return 0;
    }
    if (fr->pinned > 0)
    {
        return 1;
    }
    /* 等锁线程临时让出存储闸门时，它已加锁的页帧不能被淘汰 */
    return lock_mgr_default()->has_any_holder(lock_mgr_default(), fr->path,
                                              (uint32_t)fr->page_no);
}

static bufpool_frame_t *pool_acquire(bufpool_t *pool, const char *path, uint32_t page_no)
{
    if (pool == NULL || path == NULL)
    {
        return NULL;
    }
    /* 先找空槽 */
    for (int i = 0; i < BUFPOOL_FRAMES; i++)
    {
        bufpool_frame_t *fr = &pool->frames[i];
        if (!fr->in_use)
        {
            memset(fr, 0, sizeof(*fr));
            fr->in_use = 1;
            fr->page_no = (int64_t)page_no;
            snprintf(fr->path, sizeof(fr->path), "%s", path);
            fr->ref = 1;
            return fr;
        }
    }
    /* CLOCK 淘汰：优先淘汰访问位为 0 的帧；脏帧必须先按 WAL 写 redo 再刷盘 */
    for (int scanned = 0; scanned < BUFPOOL_FRAMES * 2; scanned++)
    {
        int i = pool->cursor;
        pool->cursor = (pool->cursor + 1) % BUFPOOL_FRAMES;
        bufpool_frame_t *fr = &pool->frames[i];
        if (frame_protected(fr))
        {
            fr->ref = 0;
            continue;
        }
        if (fr->ref)
        {
            fr->ref = 0;
            continue;
        }
        if (flush_one_frame(pool, fr) != 0)
        {
            return NULL;
        }
        memset(fr, 0, sizeof(*fr));
        fr->in_use = 1;
        fr->page_no = (int64_t)page_no;
        snprintf(fr->path, sizeof(fr->path), "%s", path);
        fr->ref = 1;
        return fr;
    }
    /* 两圈仍全部带访问位（极端情况）：找一帧未被 pin/加锁的强制刷出 */
    for (int scanned = 0; scanned < BUFPOOL_FRAMES; scanned++)
    {
        int i = pool->cursor;
        pool->cursor = (pool->cursor + 1) % BUFPOOL_FRAMES;
        bufpool_frame_t *fr = &pool->frames[i];
        if (frame_protected(fr))
        {
            continue;
        }
        if (flush_one_frame(pool, fr) != 0)
        {
            return NULL;
        }
        memset(fr, 0, sizeof(*fr));
        fr->in_use = 1;
        fr->page_no = (int64_t)page_no;
        snprintf(fr->path, sizeof(fr->path), "%s", path);
        fr->ref = 1;
        return fr;
    }
    fprintf(stderr, "缓冲池无可用帧（%d 帧均被持锁/等待中的事务占用）\n", BUFPOOL_FRAMES);
    return NULL;
}

static int pool_claim(bufpool_t *pool, const char *path, uint32_t page_no, uint32_t txn_id)
{
    bufpool_frame_t *fr = pool_find(pool, path, page_no);
    if (fr == NULL)
    {
        return 0; /* 尚未进缓冲池的页不可能有未写 redo 的修改 */
    }
    if (fr->dirty && fr->txn_id != txn_id &&
        memcmp(fr->data, fr->clean, PAGE_SIZE) != 0)
    {
        /* 帧里还留着上一个写者尚未落 redo 的差异段：先按它的 txn_id 写出去
         * （no_redo 帧的 frame_log 是不记日志的空操作） */
        if (frame_log(pool, fr) != 0)
        {
            return -1;
        }
    }
    fr->txn_id = txn_id;
    return 0;
}

static int pool_log_path(bufpool_t *pool, const char *path)
{
    if (pool == NULL || path == NULL)
    {
        return -1;
    }
    /* 先为每个脏页写 REDO_PAGE（fsync），不写数据页，也不改变脏状态 */
    for (int i = 0; i < BUFPOOL_FRAMES; i++)
    {
        bufpool_frame_t *fr = &pool->frames[i];
        if (fr->in_use && fr->dirty && path_equal(fr->path, path))
        {
            if (frame_log(pool, fr) != 0)
            {
                return -1;
            }
        }
    }
    return 0;
}

static int pool_flush_path(bufpool_t *pool, const char *path)
{
    if (pool == NULL || path == NULL)
    {
        return -1;
    }
    int any_dirty = 0;
    for (int i = 0; i < BUFPOOL_FRAMES; i++)
    {
        bufpool_frame_t *fr = &pool->frames[i];
        if (fr->in_use && fr->dirty && path_equal(fr->path, path))
        {
            any_dirty = 1;
            break;
        }
    }
    if (!any_dirty)
    {
        return 0;
    }
    FILE *fp = fopen(path, "r+b");
    if (fp == NULL)
    {
        fprintf(stderr, "刷出数据页时打开文件失败: %s\n", path);
        return -1;
    }
    int rc = 0;
    for (int i = 0; i < BUFPOOL_FRAMES; i++)
    {
        bufpool_frame_t *fr = &pool->frames[i];
        if (!fr->in_use || !fr->dirty || !path_equal(fr->path, path))
        {
            continue;
        }
        if (frame_log(pool, fr) != 0 || frame_write(fr, fp) != 0)
        {
            rc = -1;
            break;
        }
    }
    if (rc == 0 && (fflush(fp) != 0 || file_fsync(fp) != 0))
    {
        rc = -1;
    }
    fclose(fp);
    return rc;
}

static int pool_dirty_count(bufpool_t *pool, const char *path)
{
    if (pool == NULL || path == NULL)
    {
        return -1;
    }
    int n = 0;
    for (int i = 0; i < BUFPOOL_FRAMES; i++)
    {
        bufpool_frame_t *fr = &pool->frames[i];
        if (fr->in_use && fr->dirty && path_equal(fr->path, path))
        {
            n++;
        }
    }
    return n;
}

/* 分批刷出脏页：本次最多刷 max_pages 页，写前保证 REDO_PAGE 已落盘（WAL）。 */
static int pool_flush_batch(bufpool_t *pool, const char *path, int max_pages,
                            int *remaining_out)
{
    if (pool == NULL || path == NULL)
    {
        return -1;
    }
    if (max_pages <= 0)
    {
        max_pages = 1;
    }
    int total = pool_dirty_count(pool, path);
    if (remaining_out != NULL)
    {
        *remaining_out = total;
    }
    if (total <= 0)
    {
        return 0;
    }
    FILE *fp = fopen(path, "r+b");
    if (fp == NULL)
    {
        fprintf(stderr, "刷出数据页时打开文件失败: %s\n", path);
        return -1;
    }
    int rc = 0;
    int written = 0;
    int remaining = total;
    for (int i = 0; i < BUFPOOL_FRAMES && written < max_pages; i++)
    {
        bufpool_frame_t *fr = &pool->frames[i];
        if (!fr->in_use || !fr->dirty || !path_equal(fr->path, path))
        {
            continue;
        }
        if (frame_log(pool, fr) != 0 || frame_write(fr, fp) != 0)
        {
            rc = -1;
            break;
        }
        written++;
        remaining--;
    }
    if (rc == 0 && written > 0 && (fflush(fp) != 0 || file_fsync(fp) != 0))
    {
        rc = -1;
    }
    fclose(fp);
    if (rc == 0)
    {
        remaining = pool_dirty_count(pool, path);
    }
    if (remaining_out != NULL)
    {
        *remaining_out = remaining;
    }
    return rc;
}

static int pool_flush_all(bufpool_t *pool)
{
    if (pool == NULL)
    {
        return -1;
    }
    int rc = 0;
    /* 按路径分组，避免同一文件反复打开；帧数很少，直接对每个脏帧单独刷 */
    for (int i = 0; i < BUFPOOL_FRAMES; i++)
    {
        bufpool_frame_t *fr = &pool->frames[i];
        if (fr->in_use && fr->dirty)
        {
            if (flush_one_frame(pool, fr) != 0)
            {
                rc = -1;
            }
        }
    }
    return rc;
}

static void pool_invalidate(bufpool_t *pool, const char *path, uint32_t keep_npage,
                            int truncate_only)
{
    if (pool == NULL || path == NULL)
    {
        return;
    }
    for (int i = 0; i < BUFPOOL_FRAMES; i++)
    {
        bufpool_frame_t *fr = &pool->frames[i];
        if (!fr->in_use || !path_equal(fr->path, path))
        {
            continue;
        }
        if (truncate_only && fr->page_no < (int64_t)keep_npage)
        {
            continue;
        }
        memset(fr, 0, sizeof(*fr));
        fr->page_no = -1;
        fr->in_use = 0;
    }
}

static int bufpool_atexit_registered = 0;

static void bufpool_atexit(void)
{
    (void)pool_flush_all(bufpool_default());
}

bufpool_t *bufpool_default(void)
{
    static bufpool_t g_pool;
    if (!g_pool.ready)
    {
        memset(&g_pool, 0, sizeof(g_pool));
        for (int i = 0; i < BUFPOOL_FRAMES; i++)
        {
            g_pool.frames[i].page_no = -1;
        }
        g_pool.cursor = 0;
        g_pool.find = pool_find;
        g_pool.acquire = pool_acquire;
        g_pool.log_frame = frame_log;
        g_pool.claim = pool_claim;
        g_pool.log_path = pool_log_path;
        g_pool.flush_path = pool_flush_path;
        g_pool.dirty_count = pool_dirty_count;
        g_pool.flush_batch = pool_flush_batch;
        g_pool.flush_all = pool_flush_all;
        g_pool.invalidate = pool_invalidate;
        g_pool.ready = 1;
        if (!bufpool_atexit_registered)
        {
            atexit(bufpool_atexit);
            bufpool_atexit_registered = 1;
        }
    }
    return &g_pool;
}