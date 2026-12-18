#define _POSIX_C_SOURCE 200809L /* fseeko/ftello */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "engine.h"
#include "pager.h"
#include "page.h"
#include "redo.h"
#include "txn.h"
#include "undo.h"

/* 活动事务登记（教学版只允许一个，登记用于拒绝并发第二个事务） */
#define TXN_REG_MAX 8
struct txn_mgr
{
    txn_t *slots[TXN_REG_MAX];
    size_t count;

    int (*begin)(struct txn_mgr *mgr, const char *db_path, txn_t **out);
    void (*remove)(struct txn_mgr *mgr, txn_t *txn);
    int (*has_active)(const txn_mgr_t *mgr);
    txn_t *(*current)(txn_mgr_t *mgr);
};

static int mgr_add(txn_mgr_t *m, txn_t *t)
{
    if (m == NULL || t == NULL || m->count >= TXN_REG_MAX)
    {
        return -1;
    }
    m->slots[m->count++] = t;
    return 0;
}

static void mgr_remove(txn_mgr_t *m, txn_t *t)
{
    if (m == NULL)
    {
        return;
    }
    for (size_t i = 0; i < m->count; i++)
    {
        if (m->slots[i] == t)
        {
            m->slots[i] = m->slots[m->count - 1];
            m->count--;
            return;
        }
    }
}

static int mgr_has_active(const txn_mgr_t *m)
{
    return (m != NULL && m->count > 0) ? 1 : 0;
}

static txn_t *mgr_current(txn_mgr_t *m)
{
    return (m != NULL && m->count > 0) ? m->slots[0] : NULL;
}

static void undo_clear(txn_t *t)
{
    for (size_t i = 0; i < t->n; i++)
    {
        free(t->undo[i].img);
    }
    t->n = 0;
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

int txn_is_active(const txn_t *t)
{
    return (t != NULL && t->active) ? 1 : 0;
}

uint32_t txn_get_id(const txn_t *t)
{
    return (t != NULL && t->active) ? t->id : 0;
}

static int mgr_begin(txn_mgr_t *m, const char *db_path, txn_t **out)
{
    if (out != NULL)
    {
        *out = NULL;
    }
    if (m == NULL || db_path == NULL || db_path[0] == '\0' || out == NULL)
    {
        return -1;
    }
    if (m->has_active(m))
    {
        return 1; /* 已有活动事务 */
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
    if (redo_txn_begin(db_path, id, npage) != 0)
    {
        return -1;
    }

    txn_t *t = (txn_t *)calloc(1, sizeof(*t));
    if (t == NULL)
    {
        (void)redo_txn_abort(db_path, id);
        (void)redo_checkpoint(db_path);
        return -1;
    }
    snprintf(t->path, sizeof(t->path), "%s", db_path);
    t->id = id;
    t->init_npage = npage;
    t->active = 1;
    t->mgr = m;
    t->commit = txn_commit;
    t->rollback = txn_rollback;
    t->capture_page = txn_capture_page;
    t->is_active = txn_is_active;
    t->get_id = txn_get_id;
    if (mgr_add(m, t) != 0)
    {
        free(t);
        (void)redo_txn_abort(db_path, id);
        (void)redo_checkpoint(db_path);
        return 1;
    }
    *out = t;
    return 0;
}

static txn_mgr_t g_txn_mgr = {
    .slots = {NULL},
    .count = 0,
    .begin = mgr_begin,
    .remove = mgr_remove,
    .has_active = mgr_has_active,
    .current = mgr_current,
};

int txn_begin(const char *db_path, txn_t **out)
{
    return g_txn_mgr.begin(&g_txn_mgr, db_path, out);
}

int txn_capture_page(txn_t *t, const char *db_path, uint32_t page_no,
                     const unsigned char *before)
{
    if (t == NULL || !t->active || before == NULL)
    {
        return 0;
    }
    if (db_path != NULL && t->path[0] != '\0' &&
        strcmp(db_path, t->path) != 0)
    {
        return 0; /* 别的库文件：本教学版服务进程只开一个库，忽略 */
    }
    for (size_t i = 0; i < t->n; i++)
    {
        if (t->undo[i].page_no == page_no)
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

    /* 先持久化撤销前像（undo 文件 fsync），再允许后续修改帧落盘 */
    if (undo_append(t->path, t->id, page_no, img) != 0)
    {
        free(img);
        return -1;
    }

    if (t->n == t->cap)
    {
        size_t ncap = t->cap == 0 ? 32 : t->cap * 2;
        undo_entry_t *g = (undo_entry_t *)realloc(t->undo, ncap * sizeof(*g));
        if (g == NULL)
        {
            free(img);
            return -1;
        }
        t->undo = g;
        t->cap = ncap;
    }
    t->undo[t->n].page_no = page_no;
    t->undo[t->n].img = img;
    t->n++;
    return 0;
}

int txn_commit(txn_t *t)
{
    if (t == NULL || !t->active)
    {
        return 1;
    }

    /* 各语句的数据页已按协议先写 REDO_PAGE 再落盘；COMMIT 记录是提交点 */
    if (redo_txn_commit(t->path, t->id) != 0)
    {
        fprintf(stderr, "COMMIT 日志写入失败，事务仍处于活动状态\n");
        return -1;
    }
    /* 无活动事务：写 CHECKPOINT、压缩 redo 并清空 undo */
    (void)redo_checkpoint(t->path);

    undo_clear(t);
    free(t->undo);
    if (t->mgr != NULL)
    {
        t->mgr->remove(t->mgr, t);
    }
    t->active = 0;
    free(t);
    return 0;
}

int txn_rollback(txn_t *t)
{
    if (t == NULL || !t->active)
    {
        return 1;
    }
    int rc = 0;

    /* 1. 整页还原事务内改过的既有页（新页交给截断）。
     *    回滚用的 pager 不绑定事务：还原动作本身不需要再捕获前像。 */
    pager_t *pg = pager_open(t->path, 1);
    if (pg == NULL)
    {
        fprintf(stderr, "回滚：打开数据文件失败\n");
        rc = -1;
    }
    else
    {
        for (size_t i = 0; i < t->n; i++)
        {
            if (t->undo[i].page_no >= t->init_npage)
            {
                continue; /* 事务中新分配的页：截断回收 */
            }
            if (pg->restore_page(pg, t->undo[i].page_no, t->undo[i].img) != 0)
            {
                fprintf(stderr, "回滚：还原第 %u 页失败\n", t->undo[i].page_no);
                rc = -1;
                break;
            }
        }
        if (rc == 0 && pg->flush(pg) != 0)
        {
            fprintf(stderr, "回滚：刷盘失败\n");
            rc = -1;
        }
        pg->close(pg);
    }

    /* 2. 截断事务期间增长的文件（即使上面失败也尝试，尽量回到原页数） */
    if (db_truncate_pages(t->path, t->init_npage) != 0)
    {
        rc = -1;
    }

    /* 3. ABORT + CHECKPOINT 封口；若 ABORT 没写成，崩溃恢复会按 undo 前像重做撤销 */
    if (redo_txn_abort(t->path, t->id) != 0)
    {
        fprintf(stderr, "回滚：ABORT 日志写入失败（重启后将自动撤销）\n");
        rc = -1;
    }
    (void)redo_checkpoint(t->path);

    undo_clear(t);
    free(t->undo);
    if (t->mgr != NULL)
    {
        t->mgr->remove(t->mgr, t);
    }
    t->active = 0;
    free(t);
    return rc;
}