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
#include "cache_util.h"

static cache_server_t *g_cache_server = NULL;

static int server_listen(cache_server_t *self);
static int server_run(cache_server_t *self);
static void server_destroy(cache_server_t *self);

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
                cache_db_raw_delete(db, key);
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
        pthread_mutex_unlock(&s->lock);
    }
    return NULL;
}

/* ---------- 服务端辅助方法 ---------- */

static int dbidx_valid(cache_server_t *s, int dbidx)
{
    return s != NULL && dbidx >= 0 && dbidx < s->dbnum && s->dbs[dbidx] != NULL;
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
    if (cache_db_raw_get(db, key) != NULL)
    {
        /* 已存在则覆盖（调用方应预先查询；这里兜底保证不泄漏） */
        cache_db_raw_set(db, key, obj);
        s->touch_key(s, dbidx, key);
        return 1;
    }
    if (cache_db_raw_add(db, key, obj) != 1)
    {
        return -1;
    }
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
    int existed = cache_db_raw_get(db, key) != NULL;
    if (cache_db_raw_set(db, key, obj) != 1)
    {
        return -1;
    }
    s->touch_key(s, dbidx, key);
    return existed ? 1 : 0;
}

static int srv_db_delete(cache_server_t *s, int dbidx, const sds_t *key)
{
    if (!dbidx_valid(s, dbidx) || key == NULL)
    {
        return 0;
    }
    cache_db_t *db = s->dbs[dbidx];
    if (cache_db_raw_get(db, key) == NULL)
    {
        /* 不存在也清一次过期项（防御） */
        cache_db_remove_expire(db, key);
        return 0;
    }
    s->touch_key(s, dbidx, key);
    return cache_db_raw_delete(db, key);
}

static cache_obj_t *srv_db_take(cache_server_t *s, int dbidx, const sds_t *key, uint64_t *expire_out)
{
    if (!dbidx_valid(s, dbidx) || key == NULL)
    {
        return NULL;
    }
    return cache_db_take(s->dbs[dbidx], key, expire_out);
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
    self->save_points[0] = '\0';
    self->timeout_sec = 0;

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