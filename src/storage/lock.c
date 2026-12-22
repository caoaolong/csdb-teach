#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gate.h"
#include "lock.h"

typedef struct
{
    char *db;
    uint32_t page_no;
    uint32_t slot; /* LOCK_SLOT_NONE = 页锁；否则为行锁 */
    uint32_t owner;
    int mode;
} lock_entry_t;

typedef struct
{
    char *db;
    uint32_t page_no;
    uint32_t slot;
    uint32_t owner;
    int mode;
} lock_waiter_t;

typedef struct
{
    pthread_mutex_t mu;
    pthread_cond_t cv;
    lock_entry_t *entries;
    size_t nentries;
    size_t capentries;
    lock_waiter_t *waiters;
    size_t nwaiters;
    size_t capwaiters;
    uint32_t next_owner;
    int timeout_ms;
    char last_error[160];
} lock_state_t;

static lock_state_t g_state;
static lock_mgr_t g_lock_mgr;
static pthread_once_t g_lock_once = PTHREAD_ONCE_INIT;

static void set_error_locked(const char *msg)
{
    snprintf(g_state.last_error, sizeof(g_state.last_error), "%s", msg);
}

static void clear_error_locked(void)
{
    g_state.last_error[0] = '\0';
}

static int path_same(const char *a, const char *b)
{
    return (a != NULL && b != NULL && strcmp(a, b) == 0);
}

static lock_entry_t *find_entry_locked(const char *db, uint32_t page_no, uint32_t slot,
                                       uint32_t owner)
{
    for (size_t i = 0; i < g_state.nentries; i++)
    {
        lock_entry_t *e = &g_state.entries[i];
        if (e->owner == owner && e->page_no == page_no && e->slot == slot &&
            path_same(e->db, db))
        {
            return e;
        }
    }
    return NULL;
}

static int modes_conflict(int a, int b)
{
    return (a == LOCK_SHARED || a == LOCK_EXCLUSIVE) &&
           (b == LOCK_SHARED || b == LOCK_EXCLUSIVE) &&
           (a == LOCK_EXCLUSIVE || b == LOCK_EXCLUSIVE);
}

/* 新请求 (slot,mode) 与已有锁条目 e 是否冲突；页 S 与行锁兼容，页 X 排斥整页 */
static int key_conflicts(int req_slot, int req_mode, const lock_entry_t *e)
{
    if (req_slot == (int)LOCK_SLOT_NONE || e->slot == LOCK_SLOT_NONE)
    {
        if (req_slot == (int)LOCK_SLOT_NONE && e->slot == LOCK_SLOT_NONE)
        {
            return modes_conflict(req_mode, e->mode);
        }
        /* 页锁与行锁：只有页 X 与行锁冲突 */
        int page_mode = req_slot == (int)LOCK_SLOT_NONE ? req_mode : e->mode;
        return page_mode == LOCK_EXCLUSIVE;
    }
    if (req_slot != (int)e->slot)
    {
        return 0; /* 不同行互不冲突 */
    }
    return modes_conflict(req_mode, e->mode);
}

/* 检查 owner 请求 (page,slot,mode) 是否与其它持有者冲突（调用方持有 mu） */
static int conflicts_with_others_locked(const char *db, uint32_t page_no,
                                        uint32_t slot, uint32_t owner, int mode)
{
    for (size_t i = 0; i < g_state.nentries; i++)
    {
        const lock_entry_t *e = &g_state.entries[i];
        if (e->owner == owner || e->page_no != page_no || !path_same(e->db, db))
        {
            continue;
        }
        if (key_conflicts((int)slot, mode, e))
        {
            return 1;
        }
    }
    return 0;
}

/* wait-for graph：owner 当前正在等待的锁（没有返回 NULL；调用方持有 mu） */
static const lock_waiter_t *waiter_of_locked(uint32_t owner)
{
    for (size_t i = 0; i < g_state.nwaiters; i++)
    {
        if (g_state.waiters[i].owner == owner)
        {
            return &g_state.waiters[i];
        }
    }
    return NULL;
}

/* 从 cur 出发沿 wait-for 边 DFS，是否能到达 target（形成环） */
static int dfs_reaches_locked(uint32_t cur, uint32_t target, int depth)
{
    if (cur == target)
    {
        return 1;
    }
    if (depth > 64)
    {
        return 0;
    }
    const lock_waiter_t *w = waiter_of_locked(cur);
    if (w == NULL)
    {
        return 0;
    }
    for (size_t i = 0; i < g_state.nentries; i++)
    {
        const lock_entry_t *e = &g_state.entries[i];
        if (e->owner == cur || e->page_no != w->page_no || !path_same(e->db, w->db))
        {
            continue;
        }
        if (!key_conflicts((int)w->slot, w->mode, e))
        {
            continue;
        }
        if (dfs_reaches_locked(e->owner, target, depth + 1))
        {
            return 1;
        }
    }
    return 0;
}

/* 当前 requester 请求 (db,page,slot,mode) 是否会与已有等待关系构成环 */
static int would_deadlock_locked(const char *db, uint32_t page_no, uint32_t slot,
                                 uint32_t requester, int mode)
{
    for (size_t i = 0; i < g_state.nentries; i++)
    {
        const lock_entry_t *e = &g_state.entries[i];
        if (e->owner == requester || e->page_no != page_no || !path_same(e->db, db))
        {
            continue;
        }
        if (!key_conflicts((int)slot, mode, e))
        {
            continue;
        }
        if (dfs_reaches_locked(e->owner, requester, 0))
        {
            return 1;
        }
    }
    return 0;
}

static int add_entry_locked(const char *db, uint32_t page_no, uint32_t slot,
                            uint32_t owner, int mode)
{
    if (g_state.nentries == g_state.capentries)
    {
        size_t ncap = g_state.capentries == 0 ? 64 : g_state.capentries * 2;
        lock_entry_t *g = (lock_entry_t *)realloc(g_state.entries, ncap * sizeof(*g));
        if (g == NULL)
        {
            return -1;
        }
        g_state.entries = g;
        g_state.capentries = ncap;
    }
    char *dup = (char *)malloc(strlen(db) + 1);
    if (dup == NULL)
    {
        return -1;
    }
    memcpy(dup, db, strlen(db) + 1);
    lock_entry_t *e = &g_state.entries[g_state.nentries++];
    e->db = dup;
    e->page_no = page_no;
    e->slot = slot;
    e->owner = owner;
    e->mode = mode;
    return 0;
}

static int add_waiter_locked(const char *db, uint32_t page_no, uint32_t slot,
                             uint32_t owner, int mode)
{
    if (g_state.nwaiters == g_state.capwaiters)
    {
        size_t ncap = g_state.capwaiters == 0 ? 16 : g_state.capwaiters * 2;
        lock_waiter_t *g = (lock_waiter_t *)realloc(g_state.waiters, ncap * sizeof(*g));
        if (g == NULL)
        {
            return -1;
        }
        g_state.waiters = g;
        g_state.capwaiters = ncap;
    }
    char *dup = (char *)malloc(strlen(db) + 1);
    if (dup == NULL)
    {
        return -1;
    }
    memcpy(dup, db, strlen(db) + 1);
    lock_waiter_t *w = &g_state.waiters[g_state.nwaiters++];
    w->db = dup;
    w->page_no = page_no;
    w->slot = slot;
    w->owner = owner;
    w->mode = mode;
    return 0;
}

static void remove_waiter_locked(uint32_t owner)
{
    for (size_t i = 0; i < g_state.nwaiters; i++)
    {
        if (g_state.waiters[i].owner != owner)
        {
            continue;
        }
        free(g_state.waiters[i].db);
        for (size_t j = i + 1; j < g_state.nwaiters; j++)
        {
            g_state.waiters[j - 1] = g_state.waiters[j];
        }
        g_state.nwaiters--;
        return;
    }
}

static void deadline_after_ms(struct timespec *out, int ms)
{
    clock_gettime(CLOCK_REALTIME, out);
    out->tv_sec += ms / 1000;
    out->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (out->tv_nsec >= 1000000000L)
    {
        out->tv_sec++;
        out->tv_nsec -= 1000000000L;
    }
}

static int mgr_acquire_common(lock_mgr_t *mgr, const char *db, uint32_t page_no,
                              uint32_t slot, uint32_t owner, int mode)
{
    (void)mgr;
    if (db == NULL || db[0] == '\0' || owner == 0 ||
        (mode != LOCK_SHARED && mode != LOCK_EXCLUSIVE))
    {
        return -1;
    }

    pthread_mutex_lock(&g_state.mu);

    lock_entry_t *own = find_entry_locked(db, page_no, slot, owner);
    if (own != NULL)
    {
        if (own->mode == mode || own->mode == LOCK_EXCLUSIVE)
        {
            pthread_mutex_unlock(&g_state.mu);
            return LOCK_OK;
        }
        /* S -> X 升级：若还有其它持有者，升级必然互相等待，按死锁处理 */
        if (conflicts_with_others_locked(db, page_no, slot, owner, mode))
        {
            set_error_locked("锁升级冲突（死锁），当前事务被选为牺牲者并回滚");
            pthread_mutex_unlock(&g_state.mu);
            return LOCK_DEADLOCK;
        }
        own->mode = mode;
        pthread_mutex_unlock(&g_state.mu);
        return LOCK_OK;
    }

    if (!conflicts_with_others_locked(db, page_no, slot, owner, mode))
    {
        int rc = add_entry_locked(db, page_no, slot, owner, mode);
        pthread_mutex_unlock(&g_state.mu);
        return rc == 0 ? LOCK_OK : -1;
    }

    /* 冲突：先做死锁检测，再把本请求登记进等待队列（每个 owner 只登记一条） */
    if (would_deadlock_locked(db, page_no, slot, owner, mode))
    {
        set_error_locked("检测到死锁，当前事务被选为牺牲者并回滚");
        pthread_mutex_unlock(&g_state.mu);
        return LOCK_DEADLOCK;
    }
    remove_waiter_locked(owner);
    if (add_waiter_locked(db, page_no, slot, owner, mode) != 0)
    {
        pthread_mutex_unlock(&g_state.mu);
        return -1;
    }

    int timeout_ms = g_state.timeout_ms;
    struct timespec deadline;
    deadline_after_ms(&deadline, timeout_ms);

    for (;;)
    {
        if (!conflicts_with_others_locked(db, page_no, slot, owner, mode))
        {
            remove_waiter_locked(owner);
            int rc = add_entry_locked(db, page_no, slot, owner, mode);
            pthread_mutex_unlock(&g_state.mu);
            return rc == 0 ? LOCK_OK : -1;
        }
        if (timeout_ms <= 0)
        {
            remove_waiter_locked(owner);
            set_error_locked("锁等待超时（目标页正被其他会话锁定）");
            pthread_mutex_unlock(&g_state.mu);
            return LOCK_WAIT_TIMEOUT;
        }

        /* 让出存储闸门：持锁事务的 COMMIT/ROLLBACK 或其它请求可以继续执行。
         * 注意锁表互斥量 mu 在等待期间必须释放，否则释放锁的线程无法进锁表。 */
        pthread_mutex_unlock(&g_state.mu);
        engine_gate_leave_for_wait();
        pthread_mutex_lock(&g_state.mu);

        if (!conflicts_with_others_locked(db, page_no, slot, owner, mode))
        {
            /* 让出闸门期间锁已释放：先重新拿回闸门，再在下一轮把锁真正加到表里 */
            pthread_mutex_unlock(&g_state.mu);
            engine_gate_reenter_after_wait();
            pthread_mutex_lock(&g_state.mu);
            continue;
        }

        int rc = pthread_cond_timedwait(&g_state.cv, &g_state.mu, &deadline);
        pthread_mutex_unlock(&g_state.mu);
        engine_gate_reenter_after_wait();
        pthread_mutex_lock(&g_state.mu);

        if (rc == ETIMEDOUT && conflicts_with_others_locked(db, page_no, slot, owner, mode))
        {
            remove_waiter_locked(owner);
            set_error_locked("锁等待超时（目标页正被其他会话锁定）");
            pthread_mutex_unlock(&g_state.mu);
            return LOCK_WAIT_TIMEOUT;
        }
    }
}

static int mgr_acquire(lock_mgr_t *mgr, const char *db, uint32_t page_no,
                       uint32_t owner, int mode)
{
    return mgr_acquire_common(mgr, db, page_no, LOCK_SLOT_NONE, owner, mode);
}

static int mgr_acquire_row(lock_mgr_t *mgr, const char *db, uint32_t page_no,
                           uint16_t slot, uint32_t owner, int mode)
{
    return mgr_acquire_common(mgr, db, page_no, (uint32_t)slot, owner, mode);
}

static void release_entries_locked(uint32_t owner, const char *db_path, int by_path)
{
    size_t w = 0;
    int removed = 0;
    for (size_t i = 0; i < g_state.nentries; i++)
    {
        int match = g_state.entries[i].owner == owner;
        if (by_path)
        {
            match = match && path_same(g_state.entries[i].db, db_path);
        }
        if (match)
        {
            free(g_state.entries[i].db);
            removed = 1;
            continue;
        }
        g_state.entries[w++] = g_state.entries[i];
    }
    g_state.nentries = w;
    if (removed)
    {
        pthread_cond_broadcast(&g_state.cv);
    }
}

static void mgr_release_owner(lock_mgr_t *mgr, uint32_t owner)
{
    (void)mgr;
    pthread_mutex_lock(&g_state.mu);
    release_entries_locked(owner, NULL, 0);
    pthread_mutex_unlock(&g_state.mu);
}

static void mgr_release_owner_path(lock_mgr_t *mgr, uint32_t owner, const char *db_path)
{
    (void)mgr;
    if (db_path == NULL)
    {
        return;
    }
    pthread_mutex_lock(&g_state.mu);
    release_entries_locked(owner, db_path, 1);
    pthread_mutex_unlock(&g_state.mu);
}

static uint32_t mgr_new_owner(lock_mgr_t *mgr)
{
    (void)mgr;
    pthread_mutex_lock(&g_state.mu);
    for (;;)
    {
        g_state.next_owner++;
        if (g_state.next_owner == 0 || g_state.next_owner >= 0x70000000u)
        {
            g_state.next_owner = 0x20000001u;
        }
        int used = 0;
        for (size_t i = 0; i < g_state.nentries; i++)
        {
            if (g_state.entries[i].owner == g_state.next_owner)
            {
                used = 1;
                break;
            }
        }
        if (!used)
        {
            break;
        }
    }
    uint32_t id = g_state.next_owner;
    pthread_mutex_unlock(&g_state.mu);
    return id;
}

static int mgr_held_count(const lock_mgr_t *mgr)
{
    (void)mgr;
    pthread_mutex_lock(&g_state.mu);
    int n = (int)g_state.nentries;
    pthread_mutex_unlock(&g_state.mu);
    return n;
}

static int mgr_waiter_count(const lock_mgr_t *mgr)
{
    (void)mgr;
    pthread_mutex_lock(&g_state.mu);
    int n = (int)g_state.nwaiters;
    pthread_mutex_unlock(&g_state.mu);
    return n;
}

static int mgr_has_other_holder(const lock_mgr_t *mgr, const char *db_path,
                                uint32_t page_no, uint32_t owner)
{
    (void)mgr;
    if (db_path == NULL)
    {
        return 0;
    }
    pthread_mutex_lock(&g_state.mu);
    int found = 0;
    for (size_t i = 0; i < g_state.nentries; i++)
    {
        const lock_entry_t *e = &g_state.entries[i];
        if (e->owner != owner && e->page_no == page_no && path_same(e->db, db_path))
        {
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_state.mu);
    return found;
}

static int mgr_has_any_holder(const lock_mgr_t *mgr, const char *db_path,
                              uint32_t page_no)
{
    (void)mgr;
    if (db_path == NULL)
    {
        return 0;
    }
    pthread_mutex_lock(&g_state.mu);
    int found = 0;
    for (size_t i = 0; i < g_state.nentries; i++)
    {
        const lock_entry_t *e = &g_state.entries[i];
        if (e->page_no != page_no || !path_same(e->db, db_path))
        {
            continue;
        }
        /* 只保护“正在等锁的事务”持有的页帧：该线程已让出存储闸门，
         * 栈上可能仍保留页指针；普通执行线程的页帧允许正常淘汰。 */
        if (waiter_of_locked(e->owner) != NULL)
        {
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_state.mu);
    return found;
}

static void mgr_set_timeout(lock_mgr_t *mgr, int ms)
{
    (void)mgr;
    pthread_mutex_lock(&g_state.mu);
    g_state.timeout_ms = (ms < 0) ? 0 : ms;
    pthread_mutex_unlock(&g_state.mu);
}

static int mgr_get_timeout(const lock_mgr_t *mgr)
{
    (void)mgr;
    pthread_mutex_lock(&g_state.mu);
    int ms = g_state.timeout_ms;
    pthread_mutex_unlock(&g_state.mu);
    return ms;
}

static void mgr_reset(lock_mgr_t *mgr)
{
    (void)mgr;
    pthread_mutex_lock(&g_state.mu);
    for (size_t i = 0; i < g_state.nentries; i++)
    {
        free(g_state.entries[i].db);
    }
    for (size_t i = 0; i < g_state.nwaiters; i++)
    {
        free(g_state.waiters[i].db);
    }
    g_state.nentries = 0;
    g_state.nwaiters = 0;
    clear_error_locked();
    pthread_cond_broadcast(&g_state.cv);
    pthread_mutex_unlock(&g_state.mu);
}

static const char *mgr_last_error(const lock_mgr_t *mgr)
{
    (void)mgr;
    return g_state.last_error;
}

static void mgr_clear_error(lock_mgr_t *mgr)
{
    (void)mgr;
    pthread_mutex_lock(&g_state.mu);
    clear_error_locked();
    pthread_mutex_unlock(&g_state.mu);
}

static void lock_mgr_init_once(void)
{
    memset(&g_state, 0, sizeof(g_state));
    memset(&g_lock_mgr, 0, sizeof(g_lock_mgr));
    pthread_mutex_init(&g_state.mu, NULL);
    pthread_cond_init(&g_state.cv, NULL);
    g_state.timeout_ms = 1000;
    g_state.next_owner = 0x20000000u;
    g_lock_mgr.acquire = mgr_acquire;
    g_lock_mgr.acquire_row = mgr_acquire_row;
    g_lock_mgr.release_owner = mgr_release_owner;
    g_lock_mgr.release_owner_path = mgr_release_owner_path;
    g_lock_mgr.new_owner = mgr_new_owner;
    g_lock_mgr.held_count = mgr_held_count;
    g_lock_mgr.waiter_count = mgr_waiter_count;
    g_lock_mgr.has_other_holder = mgr_has_other_holder;
    g_lock_mgr.has_any_holder = mgr_has_any_holder;
    g_lock_mgr.set_timeout_ms = mgr_set_timeout;
    g_lock_mgr.get_timeout_ms = mgr_get_timeout;
    g_lock_mgr.reset = mgr_reset;
    g_lock_mgr.last_error = mgr_last_error;
    g_lock_mgr.clear_error = mgr_clear_error;
}

lock_mgr_t *lock_mgr_default(void)
{
    pthread_once(&g_lock_once, lock_mgr_init_once);
    return &g_lock_mgr;
}

const char *lock_mgr_last_error(void)
{
    return lock_mgr_default()->last_error(lock_mgr_default());
}

void lock_mgr_clear_error(void)
{
    lock_mgr_default()->clear_error(lock_mgr_default());
}