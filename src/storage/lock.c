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
    int victim; /* 死锁代价评估选出的牺牲者：唤醒后该 owner 的请求返回 LOCK_DEADLOCK */
} lock_waiter_t;

typedef struct
{
    uint32_t owner;
    uint32_t cost; /* 已修改行/页数，越大越“贵” → 死锁时越不容易被回滚 */
} lock_owner_cost_t;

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
    lock_owner_cost_t *costs;
    size_t ncosts;
    size_t capcosts;
    lock_stats_t stats;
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

static int add_entry_locked(const char *db, uint32_t page_no, uint32_t slot,
                            uint32_t owner, int mode)
{
    /* 已有自己的同键条目：只做 S -> X 升级（不新增条目、不重复复制 db 字符串） */
    lock_entry_t *own = find_entry_locked(db, page_no, slot, owner);
    if (own != NULL)
    {
        own->mode = mode;
        return 0;
    }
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
    w->victim = 0;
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

/* 单调毫秒时钟（统计等锁耗时用） */
static unsigned long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ULL + (unsigned long long)ts.tv_nsec / 1000000ULL;
}

static uint32_t cost_of_locked(uint32_t owner)
{
    for (size_t i = 0; i < g_state.ncosts; i++)
    {
        if (g_state.costs[i].owner == owner)
        {
            return g_state.costs[i].cost;
        }
    }
    return 0;
}

static void cost_add_locked(uint32_t owner, uint32_t cost)
{
    if (owner == 0 || cost == 0)
    {
        return;
    }
    for (size_t i = 0; i < g_state.ncosts; i++)
    {
        if (g_state.costs[i].owner == owner)
        {
            g_state.costs[i].cost += cost;
            return;
        }
    }
    if (g_state.ncosts == g_state.capcosts)
    {
        size_t ncap = g_state.capcosts == 0 ? 16 : g_state.capcosts * 2;
        lock_owner_cost_t *g = (lock_owner_cost_t *)realloc(g_state.costs, ncap * sizeof(*g));
        if (g == NULL)
        {
            return;
        }
        g_state.costs = g;
        g_state.capcosts = ncap;
    }
    g_state.costs[g_state.ncosts].owner = owner;
    g_state.costs[g_state.ncosts].cost = cost;
    g_state.ncosts++;
}

static void cost_clear_locked(uint32_t owner)
{
    for (size_t i = 0; i < g_state.ncosts; i++)
    {
        if (g_state.costs[i].owner == owner)
        {
            g_state.costs[i] = g_state.costs[g_state.ncosts - 1];
            g_state.ncosts--;
            return;
        }
    }
}

/* wait-for 环搜索：从持锁者 cur 出发，沿它自己的等待边向下找，直到撞上 requester。
 * 找到时 members[0..*n-1] 是环上的持锁者（不含 requester），返回 1。 */
static int cycle_dfs_locked(uint32_t cur, uint32_t requester, uint32_t *members,
                            int *n, int depth)
{
    if (*n >= 64 || depth > 64)
    {
        return 0;
    }
    members[(*n)++] = cur;
    const lock_waiter_t *w = waiter_of_locked(cur);
    if (w == NULL)
    {
        (*n)--;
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
        if (e->owner == requester)
        {
            return 1; /* 环闭合 */
        }
        if (cycle_dfs_locked(e->owner, requester, members, n, depth + 1))
        {
            return 1;
        }
    }
    (*n)--;
    return 0;
}

/* 请求 requester 要 (db,page,slot,mode)，若构成等待环则把环上成员写入 members
 * （members[0]=requester，不含重复），返回环上成员数；无环返回 0。 */
static int find_cycle_locked(const char *db, uint32_t page_no, uint32_t slot,
                             uint32_t requester, int mode, uint32_t *members)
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
        uint32_t rest[64];
        int n = 0;
        if (cycle_dfs_locked(e->owner, requester, rest, &n, 0))
        {
            members[0] = requester;
            /* 去重后拷入 */
            int total = 1;
            for (int k = 0; k < n && total < 65; k++)
            {
                int dup = 0;
                for (int j = 0; j < total; j++)
                {
                    if (members[j] == rest[k])
                    {
                        dup = 1;
                        break;
                    }
                }
                if (!dup)
                {
                    members[total++] = rest[k];
                }
            }
            return total;
        }
    }
    return 0;
}

static int mgr_acquire_common(lock_mgr_t *mgr, const char *db, uint32_t page_no,
                              uint32_t slot, uint32_t owner, int mode, int nowait)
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
        /* S -> X 升级：若没有其它持有者立即升级；还有其它持有者（例如别的会话读索引页
         * 留下的页 S）时，与普通冲突一样进入等待队列，等它们释放后再升级——不再直接
         * 判死锁，真正的环由下面的 wait-for 环搜索来判定。 */
        if (!conflicts_with_others_locked(db, page_no, slot, owner, mode))
        {
            own->mode = mode;
            pthread_mutex_unlock(&g_state.mu);
            return LOCK_OK;
        }
    }

    if (!conflicts_with_others_locked(db, page_no, slot, owner, mode))
    {
        int rc = add_entry_locked(db, page_no, slot, owner, mode);
        pthread_mutex_unlock(&g_state.mu);
        return rc == 0 ? LOCK_OK : -1;
    }

    /* NOWAIT：冲突时立即失败，不登记等待者、不让出闸门 */
    if (nowait)
    {
        g_state.stats.nowait_denied++;
        set_error_locked("NOWAIT：目标行/页正被其他会话锁定，立即返回");
        pthread_mutex_unlock(&g_state.mu);
        return LOCK_WAIT_NOWAIT;
    }

    /* 冲突：先做死锁检测，再把本请求登记进等待队列（每个 owner 只登记一条）。
     * 代价评估：环上代价最小的事务当牺牲者；代价相同则请求者自己牺牲（原有行为）。 */
    uint32_t members[66];
    int nmembers = find_cycle_locked(db, page_no, slot, owner, mode, members);
    if (nmembers > 0)
    {
        g_state.stats.deadlocks++;
        uint32_t victim = owner;
        uint32_t best = cost_of_locked(owner);
        for (int k = 1; k < nmembers; k++)
        {
            uint32_t c = cost_of_locked(members[k]);
            if (c < best)
            {
                best = c;
                victim = members[k];
            }
        }
        if (victim == owner)
        {
            set_error_locked("检测到死锁，当前事务被选为牺牲者并回滚");
            pthread_mutex_unlock(&g_state.mu);
            return LOCK_DEADLOCK;
        }
        /* 牺牲者是环上另一个事务：标记它的等待者为 victim 并唤醒，它自己醒来返回
         * LOCK_DEADLOCK 并回滚；本请求者继续走下面的等锁流程。 */
        for (size_t i = 0; i < g_state.nwaiters; i++)
        {
            if (g_state.waiters[i].owner == victim)
            {
                g_state.waiters[i].victim = 1;
                break;
            }
        }
        g_state.stats.victim_aborts++;
        pthread_cond_broadcast(&g_state.cv);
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
    g_state.stats.waits++;
    unsigned long long wait_start = mono_ms();

    for (;;)
    {
        /* 等待期间被代价评估选为牺牲者：唤醒后以 LOCK_DEADLOCK 结束等待 */
        const lock_waiter_t *myw = waiter_of_locked(owner);
        if (myw != NULL && myw->victim)
        {
            remove_waiter_locked(owner);
            g_state.stats.wait_ms += mono_ms() - wait_start;
            set_error_locked("检测到死锁，当前事务被选为牺牲者并回滚");
            pthread_mutex_unlock(&g_state.mu);
            return LOCK_DEADLOCK;
        }
        if (!conflicts_with_others_locked(db, page_no, slot, owner, mode))
        {
            remove_waiter_locked(owner);
            int rc = add_entry_locked(db, page_no, slot, owner, mode);
            g_state.stats.wait_ms += mono_ms() - wait_start;
            pthread_mutex_unlock(&g_state.mu);
            return rc == 0 ? LOCK_OK : -1;
        }
        if (timeout_ms <= 0)
        {
            remove_waiter_locked(owner);
            g_state.stats.timeouts++;
            g_state.stats.wait_ms += mono_ms() - wait_start;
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
            g_state.stats.timeouts++;
            g_state.stats.wait_ms += mono_ms() - wait_start;
            set_error_locked("锁等待超时（目标页正被其他会话锁定）");
            pthread_mutex_unlock(&g_state.mu);
            return LOCK_WAIT_TIMEOUT;
        }
    }
}

static int mgr_acquire_ex(lock_mgr_t *mgr, const char *db, uint32_t page_no,
                          uint32_t slot, uint32_t owner, int mode, int nowait)
{
    return mgr_acquire_common(mgr, db, page_no, slot, owner, mode, nowait != 0);
}

static int mgr_acquire(lock_mgr_t *mgr, const char *db, uint32_t page_no,
                       uint32_t owner, int mode)
{
    return mgr_acquire_common(mgr, db, page_no, LOCK_SLOT_NONE, owner, mode, 0);
}

static int mgr_acquire_row(lock_mgr_t *mgr, const char *db, uint32_t page_no,
                           uint16_t slot, uint32_t owner, int mode)
{
    return mgr_acquire_common(mgr, db, page_no, (uint32_t)slot, owner, mode, 0);
}

static void mgr_add_cost(lock_mgr_t *mgr, uint32_t owner, uint32_t cost)
{
    (void)mgr;
    pthread_mutex_lock(&g_state.mu);
    cost_add_locked(owner, cost);
    pthread_mutex_unlock(&g_state.mu);
}

static uint32_t mgr_get_cost(const lock_mgr_t *mgr, uint32_t owner)
{
    (void)mgr;
    pthread_mutex_lock(&g_state.mu);
    uint32_t c = cost_of_locked(owner);
    pthread_mutex_unlock(&g_state.mu);
    return c;
}

static void mgr_stats(const lock_mgr_t *mgr, lock_stats_t *out)
{
    (void)mgr;
    if (out == NULL)
    {
        return;
    }
    pthread_mutex_lock(&g_state.mu);
    *out = g_state.stats;
    pthread_mutex_unlock(&g_state.mu);
}

static void mgr_reset_stats(lock_mgr_t *mgr)
{
    (void)mgr;
    pthread_mutex_lock(&g_state.mu);
    memset(&g_state.stats, 0, sizeof(g_state.stats));
    pthread_mutex_unlock(&g_state.mu);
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
        if (!by_path)
        {
            cost_clear_locked(owner); /* 整个 owner 结束：代价记账一起清掉 */
        }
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
    g_state.ncosts = 0;
    memset(&g_state.stats, 0, sizeof(g_state.stats));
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
    g_lock_mgr.acquire_ex = mgr_acquire_ex;
    g_lock_mgr.acquire = mgr_acquire;
    g_lock_mgr.acquire_row = mgr_acquire_row;
    g_lock_mgr.add_cost = mgr_add_cost;
    g_lock_mgr.get_cost = mgr_get_cost;
    g_lock_mgr.stats = mgr_stats;
    g_lock_mgr.reset_stats = mgr_reset_stats;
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