#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <io.h>
typedef SOCKET csock_t;
#define CSOCK_INVALID INVALID_SOCKET
#define csock_close closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <sys/select.h>
typedef int csock_t;
#define CSOCK_INVALID (-1)
#define csock_close close
#endif

#include "cache_cmd.h"
#include "cache_persist.h"
#include "cache_server.h"
#include "cache_repl.h"
#include "cache_util.h"

static cache_server_t *g_cache_server = NULL;

static int server_listen(cache_server_t *self);
static int server_run(cache_server_t *self);
static void server_destroy(cache_server_t *self);
static void srv_memory_sub(cache_server_t *s, size_t bytes);

static void cache_sleep_ms(int ms)
{
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec req;
    req.tv_sec = ms / 1000;
    req.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&req, NULL);
#endif
}


/* ---------- 客户端输出缓冲（调用者持有 out_mu） ---------- */

static void client_flush_locked(cache_client_t *c)
{
    if (c == NULL || c->out == NULL || c->out->len == 0)
    {
        return;
    }
    size_t sent = 0;
    size_t len = c->out->len;
    while (sent < len)
    {
        int n = (int)send(c->fd, c->out->buf + sent, (int)(len - sent), 0);
        if (n < 0)
        {
#if !defined(_WIN32)
            if (errno == EINTR)
            {
                continue;
            }
#endif
            break;
        }
        if (n == 0)
        {
            break;
        }
        sent += (size_t)n;
    }
    if (sent > 0)
    {
        if (sent < len)
        {
            memmove(c->out->buf, c->out->buf + sent, len - sent);
        }
        c->out->len = len - sent;
        c->out->buf[c->out->len] = '\0';
    }
    if (sent < len)
    {
        /* 对端断开：关闭读端让客户端线程退出 */
#if defined(_WIN32)
        shutdown(c->fd, SD_BOTH);
#else
        shutdown(c->fd, SHUT_RDWR);
#endif
    }
}

static void client_flush(cache_client_t *c)
{
    pthread_mutex_lock(&c->out_mu);
    client_flush_locked(c);
    pthread_mutex_unlock(&c->out_mu);
}

void cache_client_send_push(cache_client_t *target, const void *data, size_t len)
{
    if (target == NULL || data == NULL || len == 0)
    {
        return;
    }
    pthread_mutex_lock(&target->out_mu);
    sds_cat(target->out, data, len);
    client_flush_locked(target);
    pthread_mutex_unlock(&target->out_mu);
}

void cache_client_reply_error(cache_client_t *c, const char *fmt, ...)
{
    char stackbuf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(stackbuf, sizeof(stackbuf), fmt, ap);
    va_end(ap);
    c->w.error(&c->w, "%s", stackbuf);
}

/* ---------- 发布订阅字典的清理回调 ---------- */

static void pub_client_list_free(void *p)
{
    list_t *l = (list_t *)p;
    if (l != NULL)
    {
        list_destroy(l);
    }
}

/* ---------- 客户端登记 / 注销 ---------- */

static void client_register(cache_server_t *s, cache_client_t *c)
{
    c->prev = NULL;
    c->next = s->clients;
    if (s->clients != NULL)
    {
        s->clients->prev = c;
    }
    s->clients = c;
    c->in_client_list = 1;
    s->connected_clients++;
    s->stat_connections++;
}

static void pub_unsubscribe_all(cache_server_t *s, cache_client_t *c)
{
    if (c->channels != NULL)
    {
        list_node_t *n = c->channels->head;
        while (n != NULL)
        {
            list_node_t *next = n->next;
            sds_t *ch = (sds_t *)n->value;
            list_t *clients = (list_t *)s->pub_channels->find(s->pub_channels, ch);
            if (clients != NULL)
            {
                list_node_t *cn = clients->head;
                while (cn != NULL)
                {
                    list_node_t *cnext = cn->next;
                    if (cn->value == (void *)c)
                    {
                        list_del_node(clients, cn);
                    }
                    cn = cnext;
                }
                if (clients->len == 0)
                {
                    s->pub_channels->del(s->pub_channels, ch);
                }
            }
            list_del_node(c->channels, n);
            sds_free(ch);
            n = next;
        }
    }
    if (c->patterns != NULL)
    {
        list_node_t *n = c->patterns->head;
        while (n != NULL)
        {
            list_node_t *next = n->next;
            sds_t *pat = (sds_t *)n->value;
            list_t *clients = (list_t *)s->pub_patterns->find(s->pub_patterns, pat);
            if (clients != NULL)
            {
                list_node_t *cn = clients->head;
                while (cn != NULL)
                {
                    list_node_t *cnext = cn->next;
                    if (cn->value == (void *)c)
                    {
                        list_del_node(clients, cn);
                    }
                    cn = cnext;
                }
                if (clients->len == 0)
                {
                    s->pub_patterns->del(s->pub_patterns, pat);
                }
            }
            list_del_node(c->patterns, n);
            sds_free(pat);
            n = next;
        }
    }
    c->sub_count = 0;
}

static void client_unregister(cache_server_t *s, cache_client_t *c)
{
    pub_unsubscribe_all(s, c);
    if (!c->in_client_list)
    {
        return;
    }
    if (c->prev != NULL)
    {
        c->prev->next = c->next;
    }
    else
    {
        s->clients = c->next;
    }
    if (c->next != NULL)
    {
        c->next->prev = c->prev;
    }
    c->prev = c->next = NULL;
    c->in_client_list = 0;
    if (s->connected_clients > 0)
    {
        s->connected_clients--;
    }
}

static void client_free_struct(cache_client_t *c)
{
    if (c == NULL)
    {
        return;
    }
    if (c->multi != NULL)
    {
        for (int i = 0; i < c->multi_len; i++)
        {
            resp_free_argv(c->multi[i].argc, c->multi[i].argv);
        }
        free(c->multi);
    }
    if (c->watch_keys != NULL)
    {
        for (int i = 0; i < c->watch_len; i++)
        {
            sds_free(c->watch_keys[i]);
        }
        free(c->watch_keys);
        free(c->watch_dbs);
    }
    if (c->channels != NULL)
    {
        list_destroy(c->channels);
    }
    if (c->patterns != NULL)
    {
        list_destroy(c->patterns);
    }
    resp_reader_free(&c->reader);
    sds_free(c->out);
    pthread_mutex_destroy(&c->out_mu);
    free(c);
}

static cache_client_t *client_create(cache_server_t *s, int fd)
{
    cache_client_t *c = (cache_client_t *)calloc(1, sizeof(cache_client_t));
    if (c == NULL)
    {
        return NULL;
    }
    c->server = s;
    c->fd = fd;
    pthread_mutex_init(&c->out_mu, NULL);
    c->id = ++s->next_client_id;
    c->db = 0;
    c->resp = 2;
    c->authenticated = (s->requirepass[0] == '\0');
    c->created_ms = cache_mstime();
    c->last_cmd_ms = c->created_ms;
    c->out = sds_new_len(0);
    c->channels = list_new(NULL, NULL, NULL);
    c->patterns = list_new(NULL, NULL, NULL);
    if (c->out == NULL || c->channels == NULL || c->patterns == NULL)
    {
        client_free_struct(c);
        return NULL;
    }
    resp_writer_init(&c->w, c->out, 2);
    resp_reader_init(&c->reader);
    return c;
}

/* ---------- 客户端线程 ---------- */

static void *cache_client_thread(void *arg)
{
    cache_client_t *c = (cache_client_t *)arg;
    cache_server_t *s = c->server;
    unsigned char buf[16384];
    int quit = 0;
    while (!quit)
    {
        int n = (int)recv(c->fd, (char *)buf, (int)sizeof(buf), 0);
        if (n <= 0)
        {
            break;
        }
        if (resp_reader_feed(&c->reader, buf, (size_t)n) != 0)
        {
            break;
        }
        for (;;)
        {
            sds_t **argv = NULL;
            int argc = 0;
            char err[160];
            err[0] = '\0';
            int rc = resp_reader_next(&c->reader, &argv, &argc, err, sizeof(err));
            if (rc == 0)
            {
                break;
            }
            if (rc < 0)
            {
                pthread_mutex_lock(&s->lock);
                c->w.error(&c->w, "ERR Protocol error: %s", err[0] ? err : "invalid request");
                pthread_mutex_unlock(&s->lock);
                client_flush(c);
                quit = 1;
                break;
            }
            pthread_mutex_lock(&s->lock);
            s->dispatch(s, c, argc, argv);
            int close_after = (c->flags & CACHE_CLIENT_CLOSE_AFTER_REPLY) != 0;
            pthread_mutex_unlock(&s->lock);
            resp_free_argv(argc, argv);
            client_flush(c);
            if (close_after)
            {
                quit = 1;
                break;
            }
        }
    }
    pthread_mutex_lock(&s->lock);
    client_unregister(s, c);
    pthread_mutex_unlock(&s->lock);
    csock_close(c->fd);
    client_free_struct(c);
    return NULL;
}

/* ---------- 接受连接线程 ---------- */

static void *cache_accept_thread(void *arg)
{
    cache_server_t *s = (cache_server_t *)arg;
    for (;;)
    {
        if (s->stop)
        {
            break;
        }
        struct sockaddr_in addr;
        socklen_t alen = sizeof(addr);
        csock_t fd = accept((csock_t)s->listen_fd, (struct sockaddr *)&addr, &alen);
        if (fd == CSOCK_INVALID)
        {
            if (s->stop)
            {
                break;
            }
            cache_sleep_ms(10);
            continue;
        }
        cache_client_t *c = NULL;
        pthread_mutex_lock(&s->lock);
        c = client_create(s, (int)fd);
        if (c != NULL)
        {
            client_register(s, c);
        }
        pthread_mutex_unlock(&s->lock);
        if (c == NULL)
        {
            csock_close(fd);
            continue;
        }
        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 16u * 1024u * 1024u);
        int crc = pthread_create(&th, &attr, cache_client_thread, c);
        pthread_attr_destroy(&attr);
        if (crc != 0)
        {
            pthread_mutex_lock(&s->lock);
            client_unregister(s, c);
            pthread_mutex_unlock(&s->lock);
            csock_close(fd);
            client_free_struct(c);
            continue;
        }
        pthread_detach(th);
    }
    return NULL;
}

/* ---------- 定期任务：主动过期 / 渐进 rehash / AOF 刷盘 ---------- */

static void cache_fsync_file(FILE *fp)
{
    if (fp == NULL)
    {
        return;
    }
    fflush(fp);
#if defined(_WIN32)
    _commit(_fileno(fp));
#else
    fsync(fileno(fp));
#endif
}

static void active_expire_db(cache_server_t *s, int dbidx, uint64_t now, int *expired_total)
{
    cache_db_t *db = s->dbs[dbidx];
    if (db == NULL || db->expires->count(db->expires) == 0)
    {
        return;
    }
    int rounds = 0;
    while (rounds++ < 16)
    {
        unsigned long nsamples = db->expires->count(db->expires);
        if (nsamples > 20)
        {
            nsamples = 20;
        }
        int expired = 0;
        for (unsigned long i = 0; i < nsamples; i++)
        {
            dict_entry_t *de = db->expires->random(db->expires);
            if (de == NULL)
            {
                break;
            }
            uint64_t when = (uint64_t)(uintptr_t)de->val;
            if (when != 0 && when <= now)
            {
                sds_t *key = (sds_t *)de->key;
                /* 先按 key 内容标记 WATCH，再删除（删除会释放 key sds） */
                s->touch_key(s, dbidx, key);
                dict_entry_t *mde = db->dict->find_entry(db->dict, key);
                size_t old_sz = mde != NULL ? cache_obj_key_mem_usage((const sds_t *)mde->key,
                                                                      (const cache_obj_t *)mde->val)
                                            : 0;
                if (mde != NULL && s->repl_feed != NULL)
                {
                    sds_t delcmd = {3, 4, "DEL"};
                    sds_t *delargs[2] = {&delcmd, (sds_t *)mde->key};
                    s->repl_feed(s, dbidx, 2, delargs);
                }
                if (cache_db_raw_delete(db, key))
                {
                    srv_memory_sub(s, old_sz);
                }
                s->stat_expired++;
                expired++;
                (*expired_total)++;
            }
        }
        if (expired * 4 <= (int)nsamples)
        {
            break; /* 过期比例 <= 25%，本轮结束 */
        }
    }
}

static void *cache_cron_thread(void *arg)
{
    cache_server_t *s = (cache_server_t *)arg;
    int ticks = 0;
    while (!s->stop)
    {
        cache_sleep_ms(100);
        if (s->stop)
        {
            break;
        }
        pthread_mutex_lock(&s->lock);
        uint64_t now = cache_mstime();
        int expired_total = 0;
        for (int i = 0; i < s->dbnum; i++)
        {
            active_expire_db(s, i, now, &expired_total);
            cache_db_t *db = s->dbs[i];
            if (db != NULL)
            {
                db->dict->rehash_ms(db->dict, 1);
                db->expires->rehash_ms(db->expires, 1);
            }
        }
        if (s->aof != NULL && s->appendfsync == CACHE_AOF_FSYNC_EVERYSEC && s->aof_fsync_dirty)
        {
            cache_fsync_file(s->aof);
            s->aof_fsync_dirty = 0;
        }
        /* 开启 maxmemory 时每约 3 秒重算一次内存计数，纠正增量计量误差 */
        if (++ticks >= 30)
        {
            ticks = 0;
            if (s->maxmemory > 0 && !s->loading)
            {
                s->memory_recount(s);
            }
        }
        pthread_mutex_unlock(&s->lock);
    }
    return NULL;
}

/* ---------- 服务端辅助方法 ---------- */

static int dbidx_valid(cache_server_t *s, int dbidx)
{
    return s != NULL && dbidx >= 0 && dbidx < s->dbnum && s->dbs[dbidx] != NULL;
}

/* ---------- 内存计量与 maxmemory 淘汰 ---------- */

enum
{
    CACHE_EVICT_NOEVICTION = 0,
    CACHE_EVICT_ALLKEYS_LRU,
    CACHE_EVICT_ALLKEYS_RANDOM,
    CACHE_EVICT_VOLATILE_LRU,
    CACHE_EVICT_VOLATILE_RANDOM,
    CACHE_EVICT_VOLATILE_TTL
};

static int policy_ci_eq(const char *a, const char *lower_literal)
{
    if (a == NULL || lower_literal == NULL)
    {
        return 0;
    }
    while (*a != '\0' && *lower_literal != '\0')
    {
        char c = *a;
        if (c >= 'A' && c <= 'Z')
        {
            c = (char)(c - 'A' + 'a');
        }
        if (c != *lower_literal)
        {
            return 0;
        }
        a++;
        lower_literal++;
    }
    return *a == '\0' && *lower_literal == '\0';
}

static int evict_policy_parse(const char *policy)
{
    if (policy == NULL || policy_ci_eq(policy, "noeviction"))
    {
        return CACHE_EVICT_NOEVICTION;
    }
    if (policy_ci_eq(policy, "allkeys-lru"))
    {
        return CACHE_EVICT_ALLKEYS_LRU;
    }
    if (policy_ci_eq(policy, "allkeys-random"))
    {
        return CACHE_EVICT_ALLKEYS_RANDOM;
    }
    if (policy_ci_eq(policy, "volatile-lru"))
    {
        return CACHE_EVICT_VOLATILE_LRU;
    }
    if (policy_ci_eq(policy, "volatile-random"))
    {
        return CACHE_EVICT_VOLATILE_RANDOM;
    }
    if (policy_ci_eq(policy, "volatile-ttl"))
    {
        return CACHE_EVICT_VOLATILE_TTL;
    }
    return -1;
}

int cache_evict_policy_valid(const char *policy)
{
    return evict_policy_parse(policy) >= 0;
}

static unsigned long long memory_base_bytes(cache_server_t *s)
{
    return (unsigned long long)sizeof(*s) + 1024ULL;
}

static void srv_memory_add(cache_server_t *s, size_t bytes)
{
    if (s == NULL)
    {
        return;
    }
    s->used_memory += (unsigned long long)bytes;
    if (s->used_memory > s->used_memory_peak)
    {
        s->used_memory_peak = s->used_memory;
    }
}

static void srv_memory_sub(cache_server_t *s, size_t bytes)
{
    if (s == NULL)
    {
        return;
    }
    if (s->used_memory > (unsigned long long)bytes)
    {
        s->used_memory -= (unsigned long long)bytes;
    }
    else
    {
        s->used_memory = 0;
    }
}

static void srv_memory_recount(cache_server_t *s)
{
    if (s == NULL)
    {
        return;
    }
    unsigned long long total = memory_base_bytes(s);
    for (int i = 0; i < s->dbnum; i++)
    {
        cache_db_t *db = s->dbs != NULL ? s->dbs[i] : NULL;
        if (db == NULL)
        {
            continue;
        }
        dict_iter_t it;
        dict_iter_init(db->dict, &it);
        dict_entry_t *de;
        while ((de = dict_iter_next(&it)) != NULL)
        {
            total += (unsigned long long)cache_obj_key_mem_usage((const sds_t *)de->key,
                                                                 (const cache_obj_t *)de->val);
        }
        dict_iter_release(&it);
    }
    s->used_memory = total;
    if (total > s->used_memory_peak)
    {
        s->used_memory_peak = total;
    }
}

/* 删除一个顶层 key 并同步内存计数、AOF、WATCH（调用者持有全局锁） */
static void evict_remove_key(cache_server_t *s, int dbidx, const sds_t *key)
{
    cache_db_t *db = s->dbs[dbidx];
    dict_entry_t *de = db->dict->find_entry(db->dict, key);
    if (de == NULL)
    {
        return;
    }
    sds_t *stored = (sds_t *)de->key;
    size_t sz = cache_obj_key_mem_usage(stored, (const cache_obj_t *)de->val);
    s->touch_key(s, dbidx, stored);
    if (s->aof != NULL && !s->loading)
    {
        sds_t cmd;
        cmd.len = 3;
        cmd.alloc = 4;
        cmd.buf = "DEL";
        sds_t *args[2] = {&cmd, stored};
        s->aof_feed(s, dbidx, 2, args);
    }
    if (s->repl_feed != NULL && !s->repl_mode && !s->loading)
    {
        sds_t cmd;
        cmd.len = 3;
        cmd.alloc = 4;
        cmd.buf = "DEL";
        sds_t *args[2] = {&cmd, stored};
        s->repl_feed(s, dbidx, 2, args);
    }
    cache_db_raw_delete(db, stored);
    srv_memory_sub(s, sz);
}

/*
 * 按策略挑选并删除一个 key：
 *   返回 1 已淘汰一个 key；返回 2 顺手清理了一个已过期 key；返回 0 没有可淘汰的 key
 */
static int evict_one_key(cache_server_t *s, int policy)
{
    uint64_t now = cache_mstime();
    int volatile_only = (policy == CACHE_EVICT_VOLATILE_LRU ||
                         policy == CACHE_EVICT_VOLATILE_RANDOM ||
                         policy == CACHE_EVICT_VOLATILE_TTL);

    if (policy == CACHE_EVICT_ALLKEYS_RANDOM || policy == CACHE_EVICT_VOLATILE_RANDOM)
    {
        unsigned long long total = 0;
        for (int i = 0; i < s->dbnum; i++)
        {
            cache_db_t *db = s->dbs[i];
            if (db == NULL)
            {
                continue;
            }
            dict_t *src = volatile_only ? db->expires : db->dict;
            total += (unsigned long long)src->count(src);
        }
        if (total == 0)
        {
            return 0;
        }
        unsigned long long pick = cache_rand64() % total;
        for (int i = 0; i < s->dbnum; i++)
        {
            cache_db_t *db = s->dbs[i];
            if (db == NULL)
            {
                continue;
            }
            dict_t *src = volatile_only ? db->expires : db->dict;
            unsigned long long n = (unsigned long long)src->count(src);
            if (pick >= n)
            {
                pick -= n;
                continue;
            }
            dict_entry_t *de = src->random(src);
            if (de == NULL)
            {
                return 0;
            }
            sds_t *key = (sds_t *)de->key;
            if (volatile_only)
            {
                uint64_t when = (uint64_t)(uintptr_t)de->val;
                if (when != 0 && when <= now)
                {
                    evict_remove_key(s, i, key);
                    s->stat_expired++;
                    return 2;
                }
            }
            evict_remove_key(s, i, key);
            s->stat_evicted++;
            return 1;
        }
        return 0;
    }

    /* LRU / TTL：每个库抽样 maxmemory-samples 个，取全局最优 */
    int samples = s->maxmemory_samples;
    if (samples < 1)
    {
        samples = 5;
    }
    if (samples > 64)
    {
        samples = 64;
    }
    int best_db = -1;
    sds_t *best_key = NULL;
    uint64_t best_metric = 0; /* LRU: 空闲毫秒（越大越该淘汰）；TTL: 过期时间（越小越该淘汰） */

    for (int i = 0; i < s->dbnum; i++)
    {
        cache_db_t *db = s->dbs[i];
        if (db == NULL)
        {
            continue;
        }
        dict_t *src = volatile_only ? db->expires : db->dict;
        if (src->count(src) == 0)
        {
            continue;
        }
        for (int j = 0; j < samples; j++)
        {
            dict_entry_t *de = src->random(src);
            if (de == NULL)
            {
                break;
            }
            sds_t *key = (sds_t *)de->key;
            uint64_t metric = 0;
            if (policy == CACHE_EVICT_VOLATILE_TTL)
            {
                uint64_t when = (uint64_t)(uintptr_t)de->val;
                if (when == 0)
                {
                    continue;
                }
                if (when <= now)
                {
                    evict_remove_key(s, i, key);
                    s->stat_expired++;
                    return 2;
                }
                metric = when; /* 越小越先过期 */
                if (best_key == NULL || metric < best_metric)
                {
                    best_metric = metric;
                    best_db = i;
                    best_key = key;
                }
                continue;
            }
            /* LRU 族 */
            cache_obj_t *obj = NULL;
            if (volatile_only)
            {
                uint64_t when = (uint64_t)(uintptr_t)de->val;
                if (when != 0 && when <= now)
                {
                    evict_remove_key(s, i, key);
                    s->stat_expired++;
                    return 2;
                }
                obj = cache_db_raw_get(db, key);
            }
            else
            {
                obj = (cache_obj_t *)de->val;
            }
            if (obj == NULL)
            {
                continue;
            }
            metric = obj->lru <= now ? now - obj->lru : 0; /* 空闲越久越大 */
            if (best_key == NULL || metric > best_metric)
            {
                best_metric = metric;
                best_db = i;
                best_key = key;
            }
        }
    }
    if (best_key == NULL || best_db < 0)
    {
        return 0;
    }
    evict_remove_key(s, best_db, best_key);
    s->stat_evicted++;
    return 1;
}

/* 内存超限时按 maxmemory-policy 淘汰，返回 1 表示当前已不超限（或无需限制） */
static int srv_evict_if_needed(cache_server_t *s)
{
    if (s == NULL)
    {
        return 1;
    }
    if (s->maxmemory <= 0 || s->loading)
    {
        return 1;
    }
    unsigned long long limit = (unsigned long long)s->maxmemory;
    if (s->used_memory <= limit)
    {
        return 1;
    }
    int policy = evict_policy_parse(s->maxmemory_policy);
    if (policy <= CACHE_EVICT_NOEVICTION)
    {
        return 0;
    }
    if (s->evicting)
    {
        return s->used_memory <= limit;
    }
    s->evicting = 1;
    for (;;)
    {
        if (s->used_memory <= limit)
        {
            break;
        }
        int rc = evict_one_key(s, policy);
        if (rc == 0)
        {
            break;
        }
    }
    s->evicting = 0;
    return s->used_memory <= limit;
}

static int srv_expire_if_needed(cache_server_t *s, int dbidx, const sds_t *key)
{
    if (!dbidx_valid(s, dbidx) || key == NULL)
    {
        return 0;
    }
    cache_db_t *db = s->dbs[dbidx];
    uint64_t when = cache_db_get_expire(db, key);
    if (when == 0 || when > cache_mstime())
    {
        return 0;
    }
    s->touch_key(s, dbidx, key);
    dict_entry_t *de = db->dict->find_entry(db->dict, key);
    if (de != NULL)
    {
        srv_memory_sub(s, cache_obj_key_mem_usage((const sds_t *)de->key,
                                                  (const cache_obj_t *)de->val));
        if (s->repl_feed != NULL)
        {
            sds_t delcmd = {3, 4, "DEL"};
            sds_t *delargs[2] = {&delcmd, (sds_t *)de->key};
            s->repl_feed(s, dbidx, 2, delargs);
        }
    }
    cache_db_raw_delete(db, key);
    s->stat_expired++;
    return 1;
}

static cache_obj_t *srv_lookup_key_read(cache_server_t *s, int dbidx, const sds_t *key)
{
    if (!dbidx_valid(s, dbidx) || key == NULL)
    {
        return NULL;
    }
    if (srv_expire_if_needed(s, dbidx, key))
    {
        s->stat_misses++;
        return NULL;
    }
    cache_obj_t *obj = cache_db_raw_get(s->dbs[dbidx], key);
    if (obj == NULL)
    {
        s->stat_misses++;
        return NULL;
    }
    s->stat_hits++;
    cache_obj_touch(obj);
    return obj;
}

static cache_obj_t *srv_lookup_key_write(cache_server_t *s, int dbidx, const sds_t *key)
{
    if (!dbidx_valid(s, dbidx) || key == NULL)
    {
        return NULL;
    }
    srv_expire_if_needed(s, dbidx, key);
    cache_obj_t *obj = cache_db_raw_get(s->dbs[dbidx], key);
    if (obj != NULL)
    {
        cache_obj_touch(obj);
    }
    return obj;
}

static int srv_db_add(cache_server_t *s, int dbidx, sds_t *key, cache_obj_t *obj)
{
    if (!dbidx_valid(s, dbidx) || key == NULL || obj == NULL)
    {
        return -1;
    }
    cache_db_t *db = s->dbs[dbidx];
    dict_entry_t *old = db->dict->find_entry(db->dict, key);
    if (old != NULL)
    {
        size_t old_sz = cache_obj_key_mem_usage((const sds_t *)old->key,
                                                (const cache_obj_t *)old->val);
        if (cache_db_raw_set(db, key, obj) != 1)
        {
            return -1;
        }
        srv_memory_sub(s, old_sz);
        srv_memory_add(s, cache_obj_key_mem_usage((const sds_t *)old->key, obj));
        s->touch_key(s, dbidx, (const sds_t *)old->key);
        return 1;
    }
    if (cache_db_raw_add(db, key, obj) != 1)
    {
        return -1;
    }
    srv_memory_add(s, cache_obj_key_mem_usage(key, obj));
    s->touch_key(s, dbidx, key);
    return 0;
}

static int srv_db_set(cache_server_t *s, int dbidx, sds_t *key, cache_obj_t *obj)
{
    if (!dbidx_valid(s, dbidx) || key == NULL || obj == NULL)
    {
        return -1;
    }
    cache_db_t *db = s->dbs[dbidx];
    dict_entry_t *old = db->dict->find_entry(db->dict, key);
    int existed = old != NULL;
    size_t old_sz = existed ? cache_obj_key_mem_usage((const sds_t *)old->key,
                                                      (const cache_obj_t *)old->val)
                            : 0;
    const sds_t *stored_key = existed ? (const sds_t *)old->key : key;
    if (cache_db_raw_set(db, key, obj) != 1)
    {
        return -1;
    }
    if (existed)
    {
        srv_memory_sub(s, old_sz);
    }
    srv_memory_add(s, cache_obj_key_mem_usage(stored_key, obj));
    s->touch_key(s, dbidx, stored_key);
    return existed ? 1 : 0;
}

static int srv_db_delete(cache_server_t *s, int dbidx, const sds_t *key)
{
    if (!dbidx_valid(s, dbidx) || key == NULL)
    {
        return 0;
    }
    cache_db_t *db = s->dbs[dbidx];
    dict_entry_t *de = db->dict->find_entry(db->dict, key);
    if (de == NULL)
    {
        /* 不存在也清一次过期项（防御） */
        cache_db_remove_expire(db, key);
        return 0;
    }
    size_t old_sz = cache_obj_key_mem_usage((const sds_t *)de->key,
                                            (const cache_obj_t *)de->val);
    s->touch_key(s, dbidx, key);
    int rc = cache_db_raw_delete(db, key);
    if (rc)
    {
        srv_memory_sub(s, old_sz);
    }
    return rc;
}

static cache_obj_t *srv_db_take(cache_server_t *s, int dbidx, const sds_t *key, uint64_t *expire_out)
{
    if (!dbidx_valid(s, dbidx) || key == NULL)
    {
        return NULL;
    }
    cache_db_t *db = s->dbs[dbidx];
    dict_entry_t *de = db->dict->find_entry(db->dict, key);
    if (de == NULL)
    {
        return NULL;
    }
    size_t old_sz = cache_obj_key_mem_usage((const sds_t *)de->key,
                                            (const cache_obj_t *)de->val);
    cache_obj_t *taken = cache_db_take(db, key, expire_out);
    if (taken != NULL)
    {
        srv_memory_sub(s, old_sz);
    }
    return taken;
}

static void srv_touch_key(cache_server_t *s, int dbidx, const sds_t *key)
{
    if (s == NULL || key == NULL)
    {
        return;
    }
    for (cache_client_t *c = s->clients; c != NULL; c = c->next)
    {
        if ((c->flags & CACHE_CLIENT_DIRTY_CAS) != 0)
        {
            continue;
        }
        for (int i = 0; i < c->watch_len; i++)
        {
            if (c->watch_dbs[i] == dbidx && sds_eq(c->watch_keys[i], key))
            {
                c->flags |= CACHE_CLIENT_DIRTY_CAS;
                break;
            }
        }
    }
}

static void srv_touch_all_keys(cache_server_t *s, int dbidx)
{
    if (s == NULL)
    {
        return;
    }
    for (cache_client_t *c = s->clients; c != NULL; c = c->next)
    {
        for (int i = 0; i < c->watch_len; i++)
        {
            if (c->watch_dbs[i] == dbidx)
            {
                c->flags |= CACHE_CLIENT_DIRTY_CAS;
                break;
            }
        }
    }
}

static void srv_notify_blocked(cache_server_t *s)
{
    if (s != NULL)
    {
        pthread_cond_broadcast(&s->block_cv);
    }
}

static void prop_clear(cache_server_t *s)
{
    if (s->prop_argv != NULL)
    {
        for (int i = 0; i < s->prop_argc; i++)
        {
            sds_free(s->prop_argv[i]);
        }
        free(s->prop_argv);
        s->prop_argv = NULL;
    }
    s->prop_argc = 0;
}

static void prop_push_owned(cache_server_t *s, sds_t *item)
{
    if (item == NULL)
    {
        return;
    }
    sds_t **na = (sds_t **)realloc(s->prop_argv, (size_t)(s->prop_argc + 1) * sizeof(sds_t *));
    if (na == NULL)
    {
        sds_free(item);
        return;
    }
    s->prop_argv = na;
    s->prop_argv[s->prop_argc++] = item;
}

/* ---------- 主从复制：积压缓冲与命令传播 ---------- */

void cache_repl_generate_id(char out[41])
{
    static const char hex[] = "0123456789abcdef";
    uint64_t x = (uint64_t)time(NULL);
#if defined(_WIN32)
    x ^= (uint64_t)GetTickCount64() * 2654435761ULL;
#else
    x ^= (uint64_t)getpid() * 2654435761ULL;
#endif
    x ^= (uint64_t)rand() * 11400714819323198485ULL;
    x ^= (uint64_t)(uintptr_t)&x;
    if (x == 0)
    {
        x = 0x9e3779b97f4a7c15ULL;
    }
    for (int i = 0; i < 40; i++)
    {
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        uint64_t v = x * 2685821657736338717ULL;
        out[i] = hex[(v >> 60) & 0xF];
    }
    out[40] = '\0';
}

void cache_repl_append_cmd(sds_t *buf, int argc, sds_t **argv)
{
    if (buf == NULL || argc <= 0 || argv == NULL)
    {
        return;
    }
    char hdr[64];
    int n = snprintf(hdr, sizeof(hdr), "*%d\r\n", argc);
    if (n > 0)
    {
        sds_cat(buf, hdr, (size_t)n);
    }
    for (int i = 0; i < argc; i++)
    {
        sds_t *a = argv[i];
        size_t alen = a != NULL ? a->len : 0;
        n = snprintf(hdr, sizeof(hdr), "$%zu\r\n", alen);
        if (n > 0)
        {
            sds_cat(buf, hdr, (size_t)n);
        }
        if (alen > 0)
        {
            sds_cat(buf, a->buf, alen);
        }
        sds_cat(buf, "\r\n", 2);
    }
}

long long cache_repl_cmd_bytes(int argc, sds_t **argv)
{
    if (argc <= 0)
    {
        return 0;
    }
    char hdr[64];
    long long total = snprintf(hdr, sizeof(hdr), "*%d\r\n", argc);
    for (int i = 0; i < argc; i++)
    {
        size_t alen = argv[i] != NULL ? argv[i]->len : 0;
        total += snprintf(hdr, sizeof(hdr), "$%zu\r\n", alen);
        total += (long long)alen + 2;
    }
    return total;
}

static int repl_sock_send_all(int fd, const char *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len)
    {
        int chunk = (int)(len - sent);
        if (chunk > 1024 * 1024)
        {
            chunk = 1024 * 1024;
        }
        int n = (int)send((csock_t)fd, buf + sent, chunk, 0);
#if defined(_WIN32)
        if (n == SOCKET_ERROR)
        {
            return -1;
        }
#else
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return -1;
        }
#endif
        if (n <= 0)
        {
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

/* 把复制流写入积压缓冲并推进主库偏移（调用者持有 s->lock） */
static void repl_backlog_append_locked(cache_server_t *s, const char *data, size_t len)
{
    if (len == 0 || s->repl_backlog == NULL)
    {
        return;
    }
    if (s->repl_backlog->len == 0)
    {
        s->repl_backlog_first_offset = s->master_repl_offset;
    }
    sds_cat(s->repl_backlog, data, len);
    long long limit = s->repl_backlog_size > 0 ? s->repl_backlog_size : 1048576;
    if ((long long)s->repl_backlog->len > limit)
    {
        size_t drop = s->repl_backlog->len - (size_t)limit;
        memmove(s->repl_backlog->buf, s->repl_backlog->buf + drop,
                s->repl_backlog->len - drop);
        s->repl_backlog->len -= drop;
        s->repl_backlog->buf[s->repl_backlog->len] = '\0';
        s->repl_backlog_first_offset += (long long)drop;
    }
    s->master_repl_offset += (long long)len;
}

/* 把复制流分发给在线副本，并暂存给正在后台全量同步的副本（调用者持有 s->lock） */
static void repl_fanout_locked(cache_server_t *s, const char *data, size_t len)
{
    for (cache_client_t *c = s->clients; c != NULL; c = c->next)
    {
        if ((c->flags & CACHE_CLIENT_REPLICA) == 0 || !c->repl_online)
        {
            continue;
        }
        if (repl_sock_send_all(c->fd, data, len) == 0)
        {
            c->repl_sent_offset = s->master_repl_offset;
        }
        else
        {
            c->repl_online = 0;
#if defined(_WIN32)
            shutdown((csock_t)c->fd, SD_BOTH);
#else
            shutdown(c->fd, SHUT_RDWR);
#endif
        }
    }
    cache_repl_sync_queue(s, data, len);
}

void cache_repl_sync_queue(cache_server_t *s, const char *buf, size_t len)
{
    if (s == NULL || buf == NULL || len == 0)
    {
        return;
    }
    for (cache_repl_sync_job_t *j = s->repl_sync_jobs; j != NULL; j = j->next)
    {
        if (j->pending != NULL)
        {
            sds_cat(j->pending, buf, len);
        }
    }
}

void cache_repl_request_ack(cache_server_t *s)
{
    if (s == NULL || s->loading || s->repl_mode || s->repl_backlog == NULL)
    {
        return;
    }
    sds_t *buf = sds_new_len(0);
    if (buf == NULL)
    {
        return;
    }
    sds_t cmd;
    cmd.len = 8;
    cmd.alloc = 9;
    cmd.buf = "REPLCONF";
    sds_t sub;
    sub.len = 6;
    sub.alloc = 7;
    sub.buf = "GETACK";
    sds_t star;
    star.len = 1;
    star.alloc = 2;
    star.buf = "*";
    sds_t *args[3] = {&cmd, &sub, &star};
    cache_repl_append_cmd(buf, 3, args);
    if (buf->len > 0)
    {
        repl_backlog_append_locked(s, buf->buf, buf->len);
        repl_fanout_locked(s, buf->buf, buf->len);
    }
    sds_free(buf);
}

static void srv_repl_feed(cache_server_t *s, int dbidx, int argc, sds_t **argv)
{
    if (s == NULL || s->loading || s->repl_mode || argc <= 0 || argv == NULL ||
        s->repl_backlog == NULL)
    {
        return;
    }
    sds_t *buf = sds_new_len(0);
    if (buf == NULL)
    {
        return;
    }
    if (dbidx != s->repl_selected_db)
    {
        char dbstr[32];
        int dn = snprintf(dbstr, sizeof(dbstr), "%d", dbidx);
        sds_t dbarg;
        dbarg.len = (size_t)dn;
        dbarg.alloc = (size_t)dn + 1;
        dbarg.buf = dbstr;
        sds_t selcmd;
        selcmd.len = 6;
        selcmd.alloc = 7;
        selcmd.buf = "SELECT";
        sds_t *selargs[2] = {&selcmd, &dbarg};
        cache_repl_append_cmd(buf, 2, selargs);
    }
    cache_repl_append_cmd(buf, argc, argv);
    if (buf->len == 0)
    {
        sds_free(buf);
        return;
    }
    s->repl_selected_db = dbidx;
    repl_backlog_append_locked(s, buf->buf, buf->len);
    repl_fanout_locked(s, buf->buf, buf->len);
    sds_free(buf);
}

static void srv_prop_begin(cache_server_t *s, int dbidx)
{
    prop_clear(s);
    s->prop_dbidx = dbidx;
}

static void srv_prop_add(cache_server_t *s, const char *arg)
{
    prop_push_owned(s, sds_from_cstr(arg));
}

static void srv_prop_add_ll(cache_server_t *s, long long v)
{
    char num[32];
    int n = snprintf(num, sizeof(num), "%lld", v);
    prop_push_owned(s, sds_new(num, (size_t)n));
}

static void srv_prop_add_sds(cache_server_t *s, const sds_t *arg)
{
    prop_push_owned(s, sds_dup(arg));
}

/* ---------- 生命周期 ---------- */

static int server_init(cache_server_t *self, const char *target_path, const char *cache_dir, int port)
{
    if (self == NULL || target_path == NULL || port <= 0 || port > 65535)
    {
        return -1;
    }
    cache_seed_random();
    memset(self, 0, sizeof(*self));
    self->port = port;
    snprintf(self->host, sizeof(self->host), "127.0.0.1");
    snprintf(self->target_path, sizeof(self->target_path), "%s", target_path);

    if (cache_dir != NULL && cache_dir[0] != '\0')
    {
        snprintf(self->dir, sizeof(self->dir), "%s", cache_dir);
    }
    else
    {
        char base[1010];
        snprintf(base, sizeof(base), "%s", target_path);
        size_t blen = strlen(base);
        while (blen > 1 && (base[blen - 1] == '/' || base[blen - 1] == '\\'))
        {
            base[--blen] = '\0';
        }
        snprintf(self->dir, sizeof(self->dir), "%s.redis", base);
    }
    size_t dlen = strlen(self->dir);
    while (dlen > 1 && (self->dir[dlen - 1] == '/' || self->dir[dlen - 1] == '\\'))
    {
        self->dir[--dlen] = '\0';
    }
    char sep = '/';
#if defined(_WIN32)
    sep = '\\';
#endif
    snprintf(self->rdb_path, sizeof(self->rdb_path), "%s%ccache.rdb", self->dir, sep);
    snprintf(self->aof_path, sizeof(self->aof_path), "%s%ccache.aof", self->dir, sep);

    if (cache_mkdir_p(self->dir) != 0)
    {
        fprintf(stderr, "缓存数据目录创建失败: %s\n", self->dir);
        return -1;
    }

    self->dbnum = CACHE_DEFAULT_DBS;
    self->dbs = (cache_db_t **)calloc((size_t)self->dbnum, sizeof(cache_db_t *));
    if (self->dbs == NULL)
    {
        return -1;
    }
    for (int i = 0; i < self->dbnum; i++)
    {
        self->dbs[i] = cache_db_new();
        if (self->dbs[i] == NULL)
        {
            return -1;
        }
    }

    self->appendonly = 1;
    self->appendfsync = CACHE_AOF_FSYNC_EVERYSEC;
    snprintf(self->dbfilename, sizeof(self->dbfilename), "cache.rdb");
    snprintf(self->appendfilename, sizeof(self->appendfilename), "cache.aof");
    self->requirepass[0] = '\0';
    self->maxmemory = 0;
    snprintf(self->maxmemory_policy, sizeof(self->maxmemory_policy), "noeviction");
    self->maxmemory_samples = 5;
    self->used_memory = memory_base_bytes(self);
    self->used_memory_peak = self->used_memory;
    self->save_points[0] = '\0';
    self->timeout_sec = 0;

    /* 主从复制默认状态 */
    cache_repl_generate_id(self->repl_id);
    self->master_repl_offset = 0;
    self->repl_backlog = sds_new_len(0);
    self->repl_backlog_first_offset = 0;
    self->repl_backlog_size = 1024 * 1024;
    self->repl_selected_db = -1;
    self->repl_mode = 0;
    self->master_host[0] = '\0';
    self->master_port = 0;
    self->repl_epoch = 0;
    self->master_repl_id[0] = '\0';
    self->master_link_status = 0;
    self->master_sync_in_progress = 0;
    self->master_last_io_ms = 0;
    self->replica_read_only = 1;
    self->masterauth[0] = '\0';
    self->repl_thread_running = 0;
    self->repl_sync_jobs = NULL;
    if (self->repl_backlog == NULL)
    {
        return -1;
    }

    pthread_mutex_init(&self->lock, NULL);
    pthread_cond_init(&self->block_cv, NULL);
    self->stop = 0;
    self->listen_fd = -1;
    self->clients = NULL;
    self->next_client_id = 0;
    self->connected_clients = 0;
    self->blocked_clients = 0;
    self->start_time_ms = cache_mstime();
    self->lastsave = time(NULL);
    self->aof = NULL;
    self->aof_selected_db = -1;

    self->pub_channels = dict_new_sds(pub_client_list_free);
    self->pub_patterns = dict_new_sds(pub_client_list_free);
    self->scripts = dict_new_sds(sds_free_ptr);
    if (self->pub_channels == NULL || self->pub_patterns == NULL || self->scripts == NULL)
    {
        return -1;
    }

    self->init = server_init;
    self->listen = server_listen;
    self->run = server_run;
    self->destroy = server_destroy;
    self->dispatch = cache_cmd_dispatch;
    self->lookup_key_read = srv_lookup_key_read;
    self->lookup_key_write = srv_lookup_key_write;
    self->expire_if_needed = srv_expire_if_needed;
    self->db_add = srv_db_add;
    self->db_set = srv_db_set;
    self->db_delete = srv_db_delete;
    self->db_take = srv_db_take;
    self->touch_key = srv_touch_key;
    self->touch_all_keys = srv_touch_all_keys;
    self->notify_blocked = srv_notify_blocked;
    self->memory_add = srv_memory_add;
    self->memory_sub = srv_memory_sub;
    self->memory_recount = srv_memory_recount;
    self->evict_if_needed = srv_evict_if_needed;
    self->repl_feed = srv_repl_feed;
    self->prop_begin = srv_prop_begin;
    self->prop_add = srv_prop_add;
    self->prop_add_ll = srv_prop_add_ll;
    self->prop_add_sds = srv_prop_add_sds;
    self->rdb_save = cache_persist_rdb_save;
    self->rdb_load = cache_persist_rdb_load;
    self->aof_rewrite = cache_persist_aof_rewrite;
    self->aof_load = cache_persist_aof_load;
    self->aof_feed = cache_persist_aof_feed;
    self->aof_open = cache_persist_aof_open;

    /* 启动恢复：AOF 优先，其次 RDB 快照；随后打开 AOF 追加 */
    uint64_t aof_size = 0;
    if (self->appendonly && cache_file_exists(self->aof_path) &&
        cache_file_size(self->aof_path, &aof_size) == 0 && aof_size > 0)
    {
        if (self->aof_load(self) != 0)
        {
            fprintf(stderr, "缓存 AOF 恢复失败: %s\n", self->aof_path);
            return -1;
        }
    }
    else if (cache_file_exists(self->rdb_path))
    {
        if (self->rdb_load(self) != 0)
        {
            fprintf(stderr, "缓存 RDB 快照恢复失败: %s\n", self->rdb_path);
            return -1;
        }
    }
    if (self->appendonly)
    {
        self->aof_open(self);
    }
    /* 加载完成后按实际数据集建立内存计数 */
    self->memory_recount(self);
    /* 读取上次 REPLICAOF 保存的副本配置，启动后自动恢复主从 */
    cache_repl_load_config(self);
    return 0;
}

static int server_listen(cache_server_t *self)
{
    if (self == NULL)
    {
        return -1;
    }
#if defined(_WIN32)
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        fprintf(stderr, "缓存服务初始化 Winsock 失败\n");
        return -1;
    }
#endif
    csock_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == CSOCK_INVALID)
    {
        fprintf(stderr, "缓存服务创建 socket 失败\n");
        return -1;
    }
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, sizeof(opt));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((unsigned short)self->port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
    {
        fprintf(stderr, "缓存服务监听端口失败: %d\n", self->port);
        csock_close(fd);
        return -1;
    }
    if (listen(fd, 128) != 0)
    {
        fprintf(stderr, "缓存服务 listen 失败: %d\n", self->port);
        csock_close(fd);
        return -1;
    }
    self->listen_fd = (int)fd;
    return 0;
}

static int server_run(cache_server_t *self)
{
    if (self == NULL || self->listen_fd < 0)
    {
        return -1;
    }
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u * 1024u * 1024u);
    int rc = pthread_create(&self->accept_thread, &attr, cache_accept_thread, self);
    pthread_attr_destroy(&attr);
    if (rc != 0)
    {
        fprintf(stderr, "缓存服务启动接受线程失败\n");
        return -1;
    }
    pthread_detach(self->accept_thread);
    rc = pthread_create(&self->cron_thread, NULL, cache_cron_thread, self);
    if (rc != 0)
    {
        fprintf(stderr, "缓存服务启动定时线程失败\n");
        return -1;
    }
    pthread_detach(self->cron_thread);
    self->threads_running = 1;
    /* 副本复制线程：常驻轮询 repl_mode，未配置主库时睡眠不连接 */
    pthread_t rt;
    if (pthread_create(&rt, NULL, cache_replica_thread_main, self) == 0)
    {
        pthread_detach(rt);
    }
    return 0;
}

static void server_destroy(cache_server_t *self)
{
    if (self == NULL)
    {
        return;
    }
    self->stop = 1;
    if (self->listen_fd >= 0)
    {
        csock_close((csock_t)self->listen_fd);
        self->listen_fd = -1;
    }
    pthread_cond_broadcast(&self->block_cv);
    cache_sleep_ms(150);
    if (self->repl_thread_running)
    {
        for (int i = 0; i < 40 && self->repl_thread_running; i++)
        {
            cache_sleep_ms(50);
        }
    }
    /* 等待后台全量同步线程退出（它们看到 stop 后会自行摘链并释放） */
    for (int i = 0; i < 120; i++)
    {
        pthread_mutex_lock(&self->lock);
        int pending_jobs = self->repl_sync_jobs != NULL;
        pthread_mutex_unlock(&self->lock);
        if (!pending_jobs)
        {
            break;
        }
        cache_sleep_ms(50);
    }
    if (self->aof != NULL)
    {
        cache_fsync_file(self->aof);
        fclose(self->aof);
        self->aof = NULL;
    }
    if (self->dbs != NULL)
    {
        for (int i = 0; i < self->dbnum; i++)
        {
            cache_db_free(self->dbs[i]);
        }
        free(self->dbs);
        self->dbs = NULL;
    }
    if (self->pub_channels != NULL)
    {
        self->pub_channels->destroy(self->pub_channels);
    }
    if (self->pub_patterns != NULL)
    {
        self->pub_patterns->destroy(self->pub_patterns);
    }
    if (self->scripts != NULL)
    {
        self->scripts->destroy(self->scripts);
    }
    prop_clear(self);
    if (self->repl_backlog != NULL)
    {
        sds_free(self->repl_backlog);
        self->repl_backlog = NULL;
    }
    pthread_mutex_destroy(&self->lock);
    pthread_cond_destroy(&self->block_cv);
}

cache_server_t *cache_server_new(void)
{
    return (cache_server_t *)calloc(1, sizeof(cache_server_t));
}

int cache_server_start(const char *target_path, const char *cache_dir, int port)
{
    if (g_cache_server != NULL)
    {
        return 0;
    }
#if !defined(_WIN32)
    signal(SIGPIPE, SIG_IGN);
#endif
    cache_server_t *s = cache_server_new();
    if (s == NULL)
    {
        return -1;
    }
    if (server_init(s, target_path, cache_dir, port) != 0)
    {
        free(s);
        return -1;
    }
    if (server_listen(s) != 0)
    {
        server_destroy(s);
        free(s);
        return -1;
    }
    if (server_run(s) != 0)
    {
        server_destroy(s);
        free(s);
        return -1;
    }
    g_cache_server = s;
    fprintf(stderr, "缓存服务(Redis 兼容): redis://127.0.0.1:%d（数据目录 %s，RESP2/RESP3，默认 %d 库）\n",
            port, s->dir, s->dbnum);
    fflush(stderr);
    return 0;
}

cache_server_t *cache_server_default(void)
{
    return g_cache_server;
}

void cache_server_wait(void)
{
    for (;;)
    {
        if (g_cache_server != NULL && g_cache_server->stop)
        {
            break;
        }
        cache_sleep_ms(200);
    }
}

void cache_server_stop(void)
{
    cache_server_t *s = g_cache_server;
    if (s == NULL)
    {
        return;
    }
    g_cache_server = NULL;
    if (s->destroy != NULL)
    {
        s->destroy(s);
    }
    else
    {
        server_destroy(s);
    }
    free(s);
}