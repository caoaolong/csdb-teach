#define _POSIX_C_SOURCE 200809L /* fseeko/ftello */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "engine.h"
#include "pager.h"
#include "page.h"
#include "txn.h"
#include "wal.h"

typedef struct
{
    uint32_t page_no;
    unsigned char *img; /* PAGE_SIZE 字节修改前镜像 */
} undo_entry_t;

static int g_active = 0;
static uint32_t g_txn_id = 0;
static uint32_t g_init_npage = 0;
static char g_path[PATH_CAP];

static undo_entry_t *g_undo = NULL;
static size_t g_n = 0;
static size_t g_cap = 0;

static void undo_clear(void)
{
    for (size_t i = 0; i < g_n; i++)
    {
        free(g_undo[i].img);
    }
    g_n = 0;
    /* 保留容量缓冲，避免每个事务重新分配 */
}

static uint32_t count_pages(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (fp == NULL)
    {
        return 0;
    }
    if (fseeko(fp, 0, SEEK_END) != 0)
    {
        fclose(fp);
        return 0;
    }
    long long sz = ftello(fp);
    fclose(fp);
    if (sz < 0 || sz % (long long)PAGE_SIZE != 0)
    {
        return 0;
    }
    return (uint32_t)(sz / (long long)PAGE_SIZE);
}

int txn_active(void)
{
    return g_active;
}

uint32_t txn_id(void)
{
    return g_txn_id;
}

int txn_begin(const char *db_path)
{
    if (db_path == NULL || db_path[0] == '\0')
    {
        return -1;
    }
    if (g_active)
    {
        return 1;
    }
    uint32_t npage = count_pages(db_path);
    if (npage == 0)
    {
        return -1;
    }

    /* 进程内单调即可；跨进程恢复只看最后一个 BEGIN 段 */
    uint32_t id = (uint32_t)(time(NULL) & 0x7fffffffu);
    if (id == 0)
    {
        id = 1;
    }
    if (wal_begin(db_path, id, npage) != 0)
    {
        return -1;
    }
    wal_attach_txn(id);

    snprintf(g_path, sizeof(g_path), "%s", db_path);
    g_txn_id = id;
    g_init_npage = npage;
    g_active = 1;
    undo_clear();
    return 0;
}

int txn_capture_page(const char *db_path, uint32_t page_no,
                     const unsigned char *before)
{
    if (!g_active || before == NULL)
    {
        return 0;
    }
    if (db_path != NULL && g_path[0] != '\0' &&
        strcmp(db_path, g_path) != 0)
    {
        return 0; /* 别的库文件：本教学版服务进程只开一个库，忽略 */
    }
    for (size_t i = 0; i < g_n; i++)
    {
        if (g_undo[i].page_no == page_no)
        {
            return 0; /* 本事务已捕获过该页的最初镜像 */
        }
    }

    unsigned char *img = (unsigned char *)malloc(PAGE_SIZE);
    if (img == NULL)
    {
        return -1;
    }
    memcpy(img, before, PAGE_SIZE);

    /* 先持久化撤销前像（fsync），再允许后续修改帧落盘 */
    if (wal_undo_page(g_path, g_txn_id, page_no, img) != 0)
    {
        free(img);
        return -1;
    }

    if (g_n == g_cap)
    {
        size_t ncap = g_cap == 0 ? 32 : g_cap * 2;
        undo_entry_t *g = (undo_entry_t *)realloc(g_undo, ncap * sizeof(*g));
        if (g == NULL)
        {
            free(img);
            return -1;
        }
        g_undo = g;
        g_cap = ncap;
    }
    g_undo[g_n].page_no = page_no;
    g_undo[g_n].img = img;
    g_n++;
    return 0;
}

int txn_commit(const char *db_path)
{
    if (!g_active)
    {
        return 1;
    }
    const char *path = (db_path != NULL && db_path[0] != '\0') ? db_path : g_path;

    /* 各语句的数据页已 pager_flush + fsync；COMMIT 帧是提交点 */
    if (wal_commit(path, g_txn_id) != 0)
    {
        fprintf(stderr, "COMMIT 日志写入失败，事务仍处于活动状态\n");
        return -1;
    }
    (void)wal_checkpoint(path);

    undo_clear();
    wal_attach_txn(0);
    g_active = 0;
    g_txn_id = 0;
    g_init_npage = 0;
    g_path[0] = '\0';
    return 0;
}

int txn_rollback(const char *db_path)
{
    if (!g_active)
    {
        return 1;
    }
    const char *path = (db_path != NULL && db_path[0] != '\0') ? db_path : g_path;
    int rc = 0;

    /* 1. 整页还原事务内改过的既有页（新页交给截断） */
    pager_t *pg = pager_open(path, 1);
    if (pg == NULL)
    {
        fprintf(stderr, "回滚：打开数据文件失败\n");
        rc = -1;
    }
    else
    {
        for (size_t i = 0; i < g_n; i++)
        {
            if (g_undo[i].page_no >= g_init_npage)
            {
                continue; /* 事务中新分配的页：截断回收 */
            }
            if (pager_restore_page(pg, g_undo[i].page_no, g_undo[i].img) != 0)
            {
                fprintf(stderr, "回滚：还原第 %u 页失败\n", g_undo[i].page_no);
                rc = -1;
                break;
            }
        }
        if (rc == 0 && pager_flush(pg) != 0)
        {
            fprintf(stderr, "回滚：刷盘失败\n");
            rc = -1;
        }
        pager_close(pg);
    }

    /* 2. 截断事务期间增长的文件（即使上面失败也尝试，尽量回到原页数） */
    if (wal_truncate_db(path, g_init_npage) != 0)
    {
        rc = -1;
    }

    /* 3. ABORT + CHECKPOINT 封口；若 ABORT 没写成，崩溃恢复会按 UNDO_PAGE 重做撤销 */
    if (wal_abort(path, g_txn_id) != 0)
    {
        fprintf(stderr, "回滚：ABORT 日志写入失败（重启后将自动撤销）\n");
        rc = -1;
    }
    (void)wal_checkpoint(path);

    undo_clear();
    wal_attach_txn(0);
    g_active = 0;
    g_txn_id = 0;
    g_init_npage = 0;
    g_path[0] = '\0';
    return rc;
}
