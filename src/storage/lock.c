#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32) && !defined(__CYGWIN__)
#include <windows.h>
#endif

#include "lock.h"

typedef struct
{
    char *db;
    uint32_t page_no;
    uint32_t owner;
    int mode;
} lock_entry_t;

typedef struct
{
    char *db;
    uint32_t page_no;
    uint32_t owner;
    int mode;
} lock_waiter_t;

typedef struct
{
    lock_entry_t *entries;
    size_t nentries;
    size_t capentries;
    lock_waiter_t *waiters;
    size_t nwaiters;
    size_t capwaiters;
    int timeout_ms;
    char last_error[160];
} lock_state_t;

static lock_state_t g_state;
static lock_mgr_t g_lock_mgr;
static int g_lock_ready = 0;

static void sleep_ms(int ms)
{
#if defined(_WIN32) && !defined(__CYGWIN__)
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
#endif
}

static int path_same(const char *a, const char *b)
{
    return (a != NULL && b != NULL && strcmp(a, b) == 0);
}

static void set_error(const char *msg)
{
    snprintf(g_state.last_error, sizeof(g_state.last_error), "%s", msg);
}

static const char *mgr_last_error(const lock_mgr_t *m)
{
    (void)m;
    return g_state.last_error;
}

static void mgr_clear_error(lock_mgr_t *m)
{
    (void)m;
    g_state.last_error[0] = '\0';
}

static lock_entry_t *find_entry(const char *db, uint32_t page_no, uint32_t owner)
{
    for (size_t i = 0; i < g_state.nentries; i++)
    {
        lock_entry_t *e = &g_state.entries[i];
        if (e->owner == owner && e->page_no == page_no && path_same(e->db, db))
        {
            return e;
        }
    }
    return NULL;
}

/* 检查 owner 请求 (page, mode) 是否与其它持有者冲突 */
static int conflicts_with_others(const char *db, uint32_t page_no,
                                 uint32_t owner, int mode)
{
    for (size_t i = 0; i < g_state.nentries; i++)
    {
        const lock_entry_t *e = &g_state.entries[i];
        if (e->owner == owner || e->page_no != page_no || !path_same(e->db, db))
        {
            continue;
        }
        if (mode == LOCK_EXCLUSIVE || e->mode == LOCK_EXCLUSIVE)
        {
            return 1;
        }
    }
    return 0;
}

static int add_entry(const char *db, uint32_t page_no, uint32_t owner, int mode)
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
    e->owner = owner;
    e->mode = mode;
    return 0;
}

static int push_waiter(const char *db, uint32_t page_no, uint32_t owner, int mode)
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
    w->owner = owner;
    w->mode = mode;
    return 0;
}

static void pop_waiter(size_t idx)
{
    if (idx >= g_state.nwaiters)
    {
        return;
    }
    free(g_state.waiters[idx].db);
    for (size_t i = idx; i + 1 < g_state.nwaiters; i++)
    {
        g_state.waiters[i] = g_state.waiters[i + 1];
    }
    g_state.nwaiters--;
}

static int mgr_acquire(lock_mgr_t *mgr, const char *db, uint32_t page_no,
                       uint32_t owner, int mode)
{
    (void)mgr;
    if (db == NULL || db[0] == '\0' ||
        (mode != LOCK_SHARED && mode != LOCK_EXCLUSIVE))
    {
        return -1;
    }
    lock_entry_t *own = find_entry(db, page_no, owner);
    if (own != NULL)
    {
        if (own->mode == mode || own->mode == LOCK_EXCLUSIVE)
        {
            return LOCK_OK;
        }
        /* S -> X 升级：若还有其它持有者，则升级会互相等待形成死锁，直接报错 */
        if (conflicts_with_others(db, page_no, owner, mode))
        {
            set_error("锁升级冲突（死锁），请回滚或重试事务");
            return LOCK_WAIT_TIMEOUT;
        }
        own->mode = mode;
        return LOCK_OK;
    }

    if (!conflicts_with_others(db, page_no, owner, mode))
    {
        return add_entry(db, page_no, owner, mode) == 0 ? LOCK_OK : -1;
    }

    /* 冲突：登记等待者并轮询，直到超时（或其它线程释放锁） */
    size_t wi = g_state.nwaiters;
    if (push_waiter(db, page_no, owner, mode) != 0)
    {
        return -1;
    }
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int elapsed = 0;
    for (;;)
    {
        if (!conflicts_with_others(db, page_no, owner, mode))
        {
            pop_waiter(wi);
            return add_entry(db, page_no, owner, mode) == 0 ? LOCK_OK : -1;
        }
        if (elapsed >= g_state.timeout_ms)
        {
            break;
        }
        int sleep_for = g_state.timeout_ms - elapsed;
        if (sleep_for > 10)
        {
            sleep_for = 10;
        }
        if (sleep_for < 1)
        {
            sleep_for = 1;
        }
        sleep_ms(sleep_for);
        clock_gettime(CLOCK_MONOTONIC, &now);
        elapsed = (int)((now.tv_sec - t0.tv_sec) * 1000 +
                        (now.tv_nsec - t0.tv_nsec) / 1000000L);
    }
    pop_waiter(wi);
    set_error("锁等待超时（目标页正被其他会话锁定）");
    return LOCK_WAIT_TIMEOUT;
}

static void mgr_release_owner(lock_mgr_t *mgr, uint32_t owner)
{
    (void)mgr;
    size_t w = 0;
    for (size_t i = 0; i < g_state.nentries; i++)
    {
        if (g_state.entries[i].owner == owner)
        {
            free(g_state.entries[i].db);
            continue;
        }
        g_state.entries[w++] = g_state.entries[i];
    }
    g_state.nentries = w;
}

static void mgr_release_owner_path(lock_mgr_t *mgr, uint32_t owner, const char *db_path)
{
    (void)mgr;
    if (db_path == NULL)
    {
        return;
    }
    size_t w = 0;
    for (size_t i = 0; i < g_state.nentries; i++)
    {
        if (g_state.entries[i].owner == owner && path_same(g_state.entries[i].db, db_path))
        {
            free(g_state.entries[i].db);
            continue;
        }
        g_state.entries[w++] = g_state.entries[i];
    }
    g_state.nentries = w;
}

static int mgr_held_count(const lock_mgr_t *mgr)
{
    (void)mgr;
    return (int)g_state.nentries;
}

static int mgr_waiter_count(const lock_mgr_t *mgr)
{
    (void)mgr;
    return (int)g_state.nwaiters;
}

static int mgr_has_other_holder(const lock_mgr_t *mgr, const char *db_path,
                                uint32_t page_no, uint32_t owner)
{
    (void)mgr;
    if (db_path == NULL)
    {
        return 0;
    }
    for (size_t i = 0; i < g_state.nentries; i++)
    {
        const lock_entry_t *e = &g_state.entries[i];
        if (e->owner != owner && e->page_no == page_no && path_same(e->db, db_path))
        {
            return 1;
        }
    }
    return 0;
}

static void mgr_set_timeout(lock_mgr_t *mgr, int ms)
{
    (void)mgr;
    g_state.timeout_ms = (ms < 0) ? 0 : ms;
}

static int mgr_get_timeout(const lock_mgr_t *mgr)
{
    (void)mgr;
    return g_state.timeout_ms;
}

static void mgr_reset(lock_mgr_t *mgr)
{
    (void)mgr;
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
    g_state.last_error[0] = '\0';
}

lock_mgr_t *lock_mgr_default(void)
{
    if (!g_lock_ready)
    {
        memset(&g_state, 0, sizeof(g_state));
        memset(&g_lock_mgr, 0, sizeof(g_lock_mgr));
        g_state.timeout_ms = 100;
        g_lock_mgr.acquire = mgr_acquire;
        g_lock_mgr.release_owner = mgr_release_owner;
        g_lock_mgr.release_owner_path = mgr_release_owner_path;
        g_lock_mgr.held_count = mgr_held_count;
        g_lock_mgr.waiter_count = mgr_waiter_count;
        g_lock_mgr.has_other_holder = mgr_has_other_holder;
        g_lock_mgr.set_timeout_ms = mgr_set_timeout;
        g_lock_mgr.get_timeout_ms = mgr_get_timeout;
        g_lock_mgr.reset = mgr_reset;
        g_lock_mgr.last_error = mgr_last_error;
        g_lock_mgr.clear_error = mgr_clear_error;
        g_lock_ready = 1;
    }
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