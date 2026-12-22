#define _POSIX_C_SOURCE 200809L /* fseeko/ftello */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "engine.h"
#include "lock.h"
#include "pager.h"
#include "page.h"
#include "redo.h"
#include "txn.h"
#include "undo.h"

/* 活动事务登记：v6 起允许多个会话并行持有事务（最多 TXN_REG_MAX 个） */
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

/* 保存点：名称、创建时的文件页数、创建后首次改页时保存的页前像 */
#define TXN_SP_MAX 32
#define TXN_SP_NAME_MAX 32

typedef struct
{
    uint32_t page_no;
    uint16_t kind;   /* 0 = 整页；1 = 行片段 */
    uint16_t offset;
    uint32_t len;
    unsigned char *img;
} sp_page_t;

struct txn_savepoint
{
    char name[TXN_SP_NAME_MAX];
    uint32_t npage;
    sp_page_t *pages;
    size_t n;
    size_t cap;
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

static void savepoint_free(txn_savepoint_t *sp)
{
    if (sp == NULL)
    {
        return;
    }
    for (size_t i = 0; i < sp->n; i++)
    {
        free(sp->pages[i].img);
    }
    free(sp->pages);
    memset(sp, 0, sizeof(*sp));
}

static void savepoints_clear(txn_t *t)
{
    if (t == NULL)
    {
        return;
    }
    for (size_t i = 0; i < t->nsavepoints; i++)
    {
        savepoint_free(&t->savepoints[i]);
    }
    free(t->savepoints);
    t->savepoints = NULL;
    t->nsavepoints = 0;
    t->capsavepoints = 0;
}

static int savepoint_find(const txn_t *t, const char *name)
{
    if (t == NULL || name == NULL || name[0] == '\0')
    {
        return -1;
    }
    for (size_t i = t->nsavepoints; i > 0; i--)
    {
        if (strcmp(t->savepoints[i - 1].name, name) == 0)
        {
            return (int)(i - 1);
        }
    }
    return -1;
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

static int mgr_id_in_use(const txn_mgr_t *m, uint32_t id)
{
    for (size_t i = 0; i < m->count; i++)
    {
        if (m->slots[i] != NULL && m->slots[i]->id == id)
        {
            return 1;
        }
    }
    return 0;
}

static uint32_t mgr_next_id(const txn_mgr_t *m)
{
    static uint32_t seed = 0;
    if (seed == 0)
    {
        seed = (uint32_t)(time(NULL) & 0x7fffffffu);
        if (seed == 0)
        {
            seed = 1;
        }
    }
    for (;;)
    {
        seed++;
        if (seed == 0)
        {
            seed = 1;
        }
        if (!mgr_id_in_use(m, seed))
        {
            return seed;
        }
    }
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
    if (m->count >= TXN_REG_MAX)
    {
        return 1; /* 活动事务槽位已满 */
    }
    uint32_t npage = count_pages(db_path);
    if (npage == 0)
    {
        return -1;
    }

    uint32_t id = mgr_next_id(m);
    if (redo_txn_begin(db_path, id, npage) != 0)
    {
        return -1;
    }

    txn_t *t = (txn_t *)calloc(1, sizeof(*t));
    if (t == NULL)
    {
        (void)redo_txn_abort(db_path, id);
        return -1;
    }
    snprintf(t->path, sizeof(t->path), "%s", db_path);
    t->id = id;
    t->init_npage = npage;
    t->grew = 0;
    t->grow_npage = 0;
    t->active = 1;
    t->mgr = m;
    t->commit = txn_commit;
    t->rollback = txn_rollback;
    t->capture_page = txn_capture_page;
    t->capture_row = txn_capture_row;
    t->is_active = txn_is_active;
    t->get_id = txn_get_id;
    t->savepoint = txn_savepoint;
    t->rollback_to = txn_rollback_to_savepoint;
    t->release_savepoint = txn_release_savepoint;
    if (mgr_add(m, t) != 0)
    {
        free(t);
        (void)redo_txn_abort(db_path, id);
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

    int have_undo = 0;
    for (size_t i = 0; i < t->n; i++)
    {
        if (t->undo[i].kind == 0 && t->undo[i].page_no == page_no)
        {
            have_undo = 1; /* 本事务已捕获过该页的最初镜像 */
            break;
        }
    }
    if (!have_undo)
    {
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
        t->undo[t->n].kind = 0;
        t->undo[t->n].offset = 0;
        t->undo[t->n].len = PAGE_SIZE;
        t->undo[t->n].img = img;
        t->n++;
    }

    /* 活动保存点：每个保存点各自保存“创建后第一次改页前”的镜像（仅内存）。
     * 新分配的页（page_no >= 保存点时页数）不需要前像，回滚时直接截断。 */
    for (size_t s = 0; s < t->nsavepoints; s++)
    {
        txn_savepoint_t *sp = &t->savepoints[s];
        if (page_no >= sp->npage)
        {
            continue;
        }
        int found = 0;
        for (size_t i = 0; i < sp->n; i++)
        {
            if (sp->pages[i].kind == 0 && sp->pages[i].page_no == page_no)
            {
                found = 1;
                break;
            }
        }
        if (found)
        {
            continue;
        }
        unsigned char *spimg = (unsigned char *)malloc(PAGE_SIZE);
        if (spimg == NULL)
        {
            return -1;
        }
        memcpy(spimg, before, PAGE_SIZE);
        if (sp->n == sp->cap)
        {
            size_t ncap = sp->cap == 0 ? 8 : sp->cap * 2;
            sp_page_t *g = (sp_page_t *)realloc(sp->pages, ncap * sizeof(*g));
            if (g == NULL)
            {
                free(spimg);
                return -1;
            }
            sp->pages = g;
            sp->cap = ncap;
        }
        sp->pages[sp->n].page_no = page_no;
        sp->pages[sp->n].kind = 0;
        sp->pages[sp->n].offset = 0;
        sp->pages[sp->n].len = PAGE_SIZE;
        sp->pages[sp->n].img = spimg;
        sp->n++;
    }
    return 0;
}

int txn_capture_row(txn_t *t, const char *db_path, uint32_t page_no,
                    uint32_t page_off, const unsigned char *before, uint32_t len)
{
    if (t == NULL || !t->active || before == NULL || len == 0 ||
        len > PAGE_SIZE || page_off + len > PAGE_SIZE)
    {
        return 0;
    }
    if (db_path != NULL && t->path[0] != '\0' && strcmp(db_path, t->path) != 0)
    {
        return 0;
    }
    int have_undo = 0;
    for (size_t i = 0; i < t->n; i++)
    {
        if (t->undo[i].kind == 1 && t->undo[i].page_no == page_no &&
            t->undo[i].offset == (uint16_t)page_off && t->undo[i].len == len)
        {
            have_undo = 1;
            break;
        }
    }
    if (!have_undo)
    {
        unsigned char *img = (unsigned char *)malloc(len);
        if (img == NULL)
        {
            return -1;
        }
        memcpy(img, before, len);
        if (undo_append_row(t->path, t->id, page_no, page_off, img, len) != 0)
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
        t->undo[t->n].kind = 1;
        t->undo[t->n].offset = (uint16_t)page_off;
        t->undo[t->n].len = len;
        t->undo[t->n].img = img;
        t->n++;
    }

    for (size_t s = 0; s < t->nsavepoints; s++)
    {
        txn_savepoint_t *sp = &t->savepoints[s];
        if (page_no >= sp->npage)
        {
            continue;
        }
        int found = 0;
        for (size_t i = 0; i < sp->n; i++)
        {
            if (sp->pages[i].kind == 1 && sp->pages[i].page_no == page_no &&
                sp->pages[i].offset == (uint16_t)page_off && sp->pages[i].len == len)
            {
                found = 1;
                break;
            }
        }
        if (found)
        {
            continue;
        }
        unsigned char *spimg = (unsigned char *)malloc(len);
        if (spimg == NULL)
        {
            return -1;
        }
        memcpy(spimg, before, len);
        if (sp->n == sp->cap)
        {
            size_t ncap = sp->cap == 0 ? 8 : sp->cap * 2;
            sp_page_t *g = (sp_page_t *)realloc(sp->pages, ncap * sizeof(*g));
            if (g == NULL)
            {
                free(spimg);
                return -1;
            }
            sp->pages = g;
            sp->cap = ncap;
        }
        sp->pages[sp->n].page_no = page_no;
        sp->pages[sp->n].kind = 1;
        sp->pages[sp->n].offset = (uint16_t)page_off;
        sp->pages[sp->n].len = len;
        sp->pages[sp->n].img = spimg;
        sp->n++;
    }
    return 0;
}

int txn_savepoint(txn_t *t, const char *name)
{
    if (t == NULL || !t->active || name == NULL || name[0] == '\0')
    {
        return 1;
    }
    if (t->nsavepoints >= TXN_SP_MAX)
    {
        return 1;
    }
    uint32_t npage = count_pages(t->path);
    if (npage == 0)
    {
        return -1;
    }
    if (t->nsavepoints == t->capsavepoints)
    {
        size_t ncap = t->capsavepoints == 0 ? 4 : t->capsavepoints * 2;
        txn_savepoint_t *g = (txn_savepoint_t *)realloc(t->savepoints, ncap * sizeof(*g));
        if (g == NULL)
        {
            return -1;
        }
        t->savepoints = g;
        t->capsavepoints = ncap;
    }
    txn_savepoint_t *sp = &t->savepoints[t->nsavepoints];
    memset(sp, 0, sizeof(*sp));
    snprintf(sp->name, sizeof(sp->name), "%.31s", name);
    sp->npage = npage;
    t->nsavepoints++;
    return 0;
}

int txn_rollback_to_savepoint(txn_t *t, const char *name)
{
    if (t == NULL || !t->active || name == NULL || name[0] == '\0')
    {
        return 1;
    }
    int idx = savepoint_find(t, name);
    if (idx < 0)
    {
        return 1;
    }
    txn_savepoint_t *sp = &t->savepoints[idx];
    int rc = 0;

    /* 1. 整页还原该保存点之后改过的既存页；新页靠下面的截断回收 */
    pager_t *pg = pager_open(t->path, 1);
    if (pg == NULL)
    {
        fprintf(stderr, "回滚到保存点：打开数据文件失败\n");
        rc = -1;
    }
    else
    {
        pg->no_lock = 1; /* 还原页由本事务自己持有 X 锁，不重复请求锁 */
        /* 先应用整页前像，再应用行片段前像（同一事务可能既改行又做页结构修改） */
        for (size_t i = 0; i < sp->n && rc == 0; i++)
        {
            if (sp->pages[i].kind != 0 || sp->pages[i].page_no >= sp->npage)
            {
                continue;
            }
            if (pg->restore_page(pg, sp->pages[i].page_no, sp->pages[i].img) != 0)
            {
                fprintf(stderr, "回滚到保存点：还原第 %u 页失败\n", sp->pages[i].page_no);
                rc = -1;
            }
        }
        for (size_t i = 0; i < sp->n && rc == 0; i++)
        {
            if (sp->pages[i].kind != 1 || sp->pages[i].page_no >= sp->npage)
            {
                continue;
            }
            if (pg->restore_row(pg, sp->pages[i].page_no, sp->pages[i].offset,
                                sp->pages[i].img, sp->pages[i].len) != 0)
            {
                fprintf(stderr, "回滚到保存点：还原第 %u 页行片段失败\n",
                        sp->pages[i].page_no);
                rc = -1;
            }
        }
        if (rc == 0 && pg->flush(pg) != 0)
        {
            fprintf(stderr, "回滚到保存点：刷盘失败\n");
            rc = -1;
        }
        pg->close(pg);
    }

    /* 2. 截断保存点之后新增长的文件页。
     *    若本事务在保存点之后才开始扩展文件，扩展起点可能晚于保存点页数（期间别的
     *    事务可能已提交增长），只截到本事务的增长起点，避免误删已提交页。 */
    uint32_t trunc_to = sp->npage;
    if (t->grew && t->grow_npage > trunc_to)
    {
        trunc_to = t->grow_npage;
    }
    uint32_t cur_npage = count_pages(t->path);
    if (cur_npage > trunc_to && db_truncate_pages(t->path, trunc_to) != 0)
    {
        rc = -1;
    }
    if (rc != 0)
    {
        return rc;
    }

    /* 3. 保留命中的保存点本身，丢弃其后创建的保存点 */
    for (size_t i = (size_t)idx + 1; i < t->nsavepoints; i++)
    {
        savepoint_free(&t->savepoints[i]);
    }
    t->nsavepoints = (size_t)idx + 1;
    return 0;
}

int txn_release_savepoint(txn_t *t, const char *name)
{
    if (t == NULL || !t->active || name == NULL || name[0] == '\0')
    {
        return 1;
    }
    int idx = savepoint_find(t, name);
    if (idx < 0)
    {
        return 1;
    }
    /* RELEASE 销毁命名保存点及其后创建的所有保存点 */
    for (size_t i = (size_t)idx; i < t->nsavepoints; i++)
    {
        savepoint_free(&t->savepoints[i]);
    }
    t->nsavepoints = (size_t)idx;
    return 0;
}

int txn_commit(txn_t *t)
{
    if (t == NULL || !t->active)
    {
        return 1;
    }

    /* 各语句结束时已写页级 REDO_PAGE；提交前再确保脏页日志齐全，再写提交点 */
    if (pager_log_path(t->path) != 0)
    {
        fprintf(stderr, "COMMIT 前写 REDO 日志失败，事务仍处于活动状态\n");
        return -1;
    }
    if (redo_txn_commit(t->path, t->id) != 0)
    {
        fprintf(stderr, "COMMIT 日志写入失败，事务仍处于活动状态\n");
        return -1;
    }
    /* COMMIT 只保证 redo 提交点持久化，不强制刷数据页；
     * 已提交事务不再需要 undo：只删除本事务的 undo 记录，其它活动事务前像保留。 */
    (void)undo_remove_txn(t->path, t->id);
    /* 严格 2PL：提交成功后一次性释放本事务持有的全部页锁 */
    lock_mgr_default()->release_owner(lock_mgr_default(), t->id);
    /* 脏页数 / redo 日志超过阈值时才触发独立 checkpoint（否则脏页留在缓冲池） */
    (void)redo_maybe_checkpoint(t->path);

    savepoints_clear(t);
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
        pg->no_lock = 1; /* 回滚还原由本事务自己持有锁，不再请求锁 */
        uint32_t new_start = t->grew ? t->grow_npage : 0xFFFFFFFFu;
        /* 先整页、后行片段：整页前像可能包含本事务先前的行修改 */
        for (size_t i = 0; i < t->n && rc == 0; i++)
        {
            if (t->undo[i].kind != 0)
            {
                continue;
            }
            if (new_start != 0xFFFFFFFFu && t->undo[i].page_no >= new_start)
            {
                continue; /* 事务中新分配的页：截断回收 */
            }
            if (pg->restore_page(pg, t->undo[i].page_no, t->undo[i].img) != 0)
            {
                fprintf(stderr, "回滚：还原第 %u 页失败\n", t->undo[i].page_no);
                rc = -1;
            }
        }
        for (size_t i = 0; i < t->n && rc == 0; i++)
        {
            if (t->undo[i].kind != 1)
            {
                continue;
            }
            if (new_start != 0xFFFFFFFFu && t->undo[i].page_no >= new_start)
            {
                continue;
            }
            if (pg->restore_row(pg, t->undo[i].page_no, t->undo[i].offset,
                                t->undo[i].img, t->undo[i].len) != 0)
            {
                fprintf(stderr, "回滚：还原第 %u 页行片段失败\n", t->undo[i].page_no);
                rc = -1;
            }
        }
        if (rc == 0 && pg->flush(pg) != 0)
        {
            fprintf(stderr, "回滚：刷盘失败\n");
            rc = -1;
        }
        pg->close(pg);
    }

    /* 2. 只截断本事务扩展出来的新页（其它并发事务此前提交的增长页保留） */
    if (t->grew)
    {
        uint32_t cur_npage = count_pages(t->path);
        if (cur_npage > t->grow_npage &&
            db_truncate_pages(t->path, t->grow_npage) != 0)
        {
            rc = -1;
        }
    }

    /* 3. ABORT 封口并只清理本事务 undo；若 ABORT 没写成，崩溃恢复会按 undo 前像重做撤销 */
    if (redo_txn_abort(t->path, t->id) != 0)
    {
        fprintf(stderr, "回滚：ABORT 日志写入失败（重启后将自动撤销）\n");
        rc = -1;
    }
    (void)undo_remove_txn(t->path, t->id);
    lock_mgr_default()->release_owner(lock_mgr_default(), t->id);
    (void)redo_checkpoint(t->path);

    savepoints_clear(t);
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