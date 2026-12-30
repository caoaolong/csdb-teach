#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET rsock_t;
#define RSOCK_INVALID INVALID_SOCKET
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>
typedef int rsock_t;
#define RSOCK_INVALID (-1)
#endif

#include "cache_cmd.h"
#include "cache_db.h"
#include "cache_persist.h"
#include "cache_repl.h"
#include "cache_util.h"

/* ============================================================
 * 主库侧命令：REPLICAOF / SLAVEOF / REPLCONF / PSYNC
 * ============================================================ */

static void repl_reply_ok(cache_client_t *c)
{
    c->w.simple(&c->w, "OK");
}

static int repl_send_raw(int fd, const void *data, size_t len)
{
    const char *p = (const char *)data;
    size_t sent = 0;
    while (sent < len)
    {
        int chunk = (int)(len - sent);
        if (chunk > 1024 * 1024)
        {
            chunk = 1024 * 1024;
        }
        int n = (int)send((rsock_t)fd, p + sent, chunk, 0);
#if defined(_WIN32)
        if (n == SOCKET_ERROR)
        {
            if (WSAGetLastError() == WSAEINTR)
            {
                continue;
            }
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

static int repl_send_ack(rsock_t fd, long long off)
{
    char num[32];
    int nl = snprintf(num, sizeof(num), "%lld", off);
    char ack[128];
    int an = snprintf(ack, sizeof(ack),
                      "*3\r\n$8\r\nREPLCONF\r\n$3\r\nACK\r\n$%d\r\n%s\r\n", nl, num);
    if (an <= 0 || an >= (int)sizeof(ack))
    {
        return -1;
    }
    return repl_send_raw((int)fd, ack, (size_t)an);
}

/* ---------- 副本配置持久化（<cache_dir>/replica.conf） ---------- */

static void repl_conf_path(cache_server_t *s, char *out, size_t cap)
{
    snprintf(out, cap, "%s/replica.conf", s->dir);
}

void cache_repl_persist_config(cache_server_t *s)
{
    if (s == NULL || s->dir[0] == '\0')
    {
        return;
    }
    char path[1280];
    repl_conf_path(s, path, sizeof(path));
    if (!s->repl_mode)
    {
        remove(path);
        return;
    }
    char tmp[1300];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *fp = fopen(tmp, "wb");
    if (fp == NULL)
    {
        return;
    }
    fprintf(fp, "host %s\n", s->master_host);
    fprintf(fp, "port %d\n", s->master_port);
    if (s->masterauth[0] != '\0')
    {
        fprintf(fp, "masterauth %s\n", s->masterauth);
    }
    fflush(fp);
    fclose(fp);
    remove(path);
    if (rename(tmp, path) != 0)
    {
        remove(tmp);
    }
}

void cache_repl_load_config(cache_server_t *s)
{
    if (s == NULL || s->dir[0] == '\0')
    {
        return;
    }
    char path[1280];
    repl_conf_path(s, path, sizeof(path));
    FILE *fp = fopen(path, "rb");
    if (fp == NULL)
    {
        return;
    }
    char host[128];
    char auth[128];
    host[0] = '\0';
    auth[0] = '\0';
    int port = 0;
    char line[256];
    while (fgets(line, sizeof(line), fp) != NULL)
    {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r' ||
                         line[n - 1] == ' ' || line[n - 1] == '\t'))
        {
            line[--n] = '\0';
        }
        if (strncmp(line, "host ", 5) == 0)
        {
            snprintf(host, sizeof(host), "%s", line + 5);
        }
        else if (strncmp(line, "port ", 5) == 0)
        {
            port = atoi(line + 5);
        }
        else if (strncmp(line, "masterauth ", 11) == 0)
        {
            snprintf(auth, sizeof(auth), "%s", line + 11);
        }
    }
    fclose(fp);
    if (host[0] != '\0' && port > 0 && port <= 65535)
    {
        snprintf(s->master_host, sizeof(s->master_host), "%s", host);
        s->master_port = port;
        if (auth[0] != '\0')
        {
            snprintf(s->masterauth, sizeof(s->masterauth), "%s", auth);
        }
        s->repl_mode = 1;
        s->master_repl_id[0] = '\0';
        s->master_link_status = 0;
        s->master_sync_in_progress = 0;
        s->master_last_io_ms = 0;
        s->repl_epoch++;
    }
}

/* ---------- 后台全量同步任务 ---------- */

static cache_client_t *repl_find_client_locked(cache_server_t *s, unsigned long id)
{
    for (cache_client_t *c = s->clients; c != NULL; c = c->next)
    {
        if (c->id == id && c->in_client_list)
        {
            return c;
        }
    }
    return NULL;
}

static void repl_sync_unlink_locked(cache_server_t *s, cache_repl_sync_job_t *job)
{
    cache_repl_sync_job_t **pp = &s->repl_sync_jobs;
    while (*pp != NULL)
    {
        if (*pp == job)
        {
            *pp = job->next;
            job->next = NULL;
            return;
        }
        pp = &(*pp)->next;
    }
}

static void repl_sync_cleanup_job(cache_repl_sync_job_t *job)
{
    if (job == NULL)
    {
        return;
    }
    if (job->snapshot != NULL)
    {
        sds_free(job->snapshot);
    }
    if (job->pending != NULL)
    {
        sds_free(job->pending);
    }
    if (job->close_fd && job->fd >= 0)
    {
#if defined(_WIN32)
        closesocket((rsock_t)job->fd);
#else
        close((int)job->fd);
#endif
    }
    free(job);
}

static void *repl_sync_worker_main(void *arg)
{
    cache_repl_sync_job_t *job = (cache_repl_sync_job_t *)arg;
    cache_server_t *s = job->s;
    int ok = 1;
    char hdr[128];
    int hn = snprintf(hdr, sizeof(hdr), "+FULLRESYNC %s %lld\r\n$%zu\r\n",
                      job->replid, job->start_offset, job->snapshot->len);
    if (hn <= 0 || hn >= (int)sizeof(hdr) ||
        repl_send_raw(job->fd, hdr, (size_t)hn) != 0 ||
        repl_send_raw(job->fd, job->snapshot->buf, job->snapshot->len) != 0)
    {
        ok = 0;
    }
    while (ok)
    {
        sds_t *chunk = NULL;
        pthread_mutex_lock(&s->lock);
        if (s->stop || repl_find_client_locked(s, job->client_id) == NULL)
        {
            repl_sync_unlink_locked(s, job);
            pthread_mutex_unlock(&s->lock);
            ok = 0;
            break;
        }
        if (job->pending->len > 0)
        {
            chunk = job->pending;
            job->pending = sds_new_len(0);
            if (job->pending == NULL)
            {
                job->pending = chunk;
                chunk = NULL;
                repl_sync_unlink_locked(s, job);
                pthread_mutex_unlock(&s->lock);
                ok = 0;
                break;
            }
        }
        else
        {
            cache_client_t *c = repl_find_client_locked(s, job->client_id);
            c->flags |= CACHE_CLIENT_REPLICA;
            c->repl_online = 1;
            c->repl_syncing = 0;
            c->repl_sent_offset = s->master_repl_offset;
            c->repl_last_ack_ms = cache_mstime();
            repl_sync_unlink_locked(s, job);
            pthread_mutex_unlock(&s->lock);
            break;
        }
        pthread_mutex_unlock(&s->lock);
        if (chunk != NULL)
        {
            if (repl_send_raw(job->fd, chunk->buf, chunk->len) != 0)
            {
                sds_free(chunk);
                ok = 0;
                break;
            }
            sds_free(chunk);
        }
    }
    if (!ok)
    {
        pthread_mutex_lock(&s->lock);
        repl_sync_unlink_locked(s, job);
        cache_client_t *c = repl_find_client_locked(s, job->client_id);
        if (c != NULL)
        {
            c->repl_syncing = 0;
            c->repl_online = 0;
            c->flags &= ~CACHE_CLIENT_REPLICA;
        }
        pthread_mutex_unlock(&s->lock);
    }
    repl_sync_cleanup_job(job);
    return NULL;
}

static void cmd_replicaof(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc != 3 || argv == NULL)
    {
        cache_reply_arity(c, "replicaof");
        return;
    }
    if (sds_eq_case_cstr(argv[1], "no"))
    {
        if (!sds_eq_case_cstr(argv[2], "one"))
        {
            cache_reply_syntax(c);
            return;
        }
        s->repl_mode = 0;
        s->repl_epoch++;
        s->master_link_status = 0;
        s->master_sync_in_progress = 0;
        s->master_host[0] = '\0';
        s->master_port = 0;
        s->master_repl_id[0] = '\0';
        cache_repl_generate_id(s->repl_id);
        if (s->repl_backlog != NULL && s->repl_backlog->len == 0)
        {
            s->repl_backlog_first_offset = s->master_repl_offset;
        }
        cache_repl_persist_config(s);
        repl_reply_ok(c);
        return;
    }
    long long port = 0;
    if (!cache_sds_to_ll(argv[2], &port) || port <= 0 || port > 65535)
    {
        c->w.error(&c->w, "ERR Invalid master port");
        return;
    }
    if (argv[1]->len == 0 || argv[1]->len >= sizeof(s->master_host))
    {
        c->w.error(&c->w, "ERR Invalid master host");
        return;
    }
    memcpy(s->master_host, argv[1]->buf, argv[1]->len);
    s->master_host[argv[1]->len] = '\0';
    s->master_port = (int)port;
    s->repl_mode = 1;
    s->repl_epoch++;
    s->master_repl_id[0] = '\0';
    s->master_link_status = 0;
    s->master_sync_in_progress = 0;
    s->master_last_io_ms = 0;
    cache_repl_persist_config(s);
    repl_reply_ok(c);
}

static void cmd_replconf(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc < 3)
    {
        cache_reply_arity(c, "replconf");
        return;
    }
    if (sds_eq_case_cstr(argv[1], "listening-port"))
    {
        long long p = 0;
        if (cache_sds_to_ll(argv[2], &p) && p >= 0 && p <= 65535)
        {
            c->repl_listening_port = (int)p;
        }
        repl_reply_ok(c);
        return;
    }
    if (sds_eq_case_cstr(argv[1], "capa") || sds_eq_case_cstr(argv[1], "ip-address"))
    {
        repl_reply_ok(c);
        return;
    }
    if (sds_eq_case_cstr(argv[1], "ack"))
    {
        long long off = 0;
        if (argc >= 3 && cache_sds_to_ll(argv[2], &off))
        {
            if (off > c->repl_ack_offset)
            {
                c->repl_ack_offset = off;
            }
            c->repl_last_ack_ms = cache_mstime();
            if (s->notify_blocked != NULL)
            {
                s->notify_blocked(s);
            }
        }
        /* REPLCONF ACK 不需要回复 */
        return;
    }
    repl_reply_ok(c);
}

static void cmd_psync(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc != 3)
    {
        cache_reply_arity(c, "psync");
        return;
    }
    long long offset = -1;
    if (!cache_sds_to_ll(argv[2], &offset))
    {
        offset = -1;
    }
    int partial = 0;
    long long slice_from = 0;
    size_t slice_len = 0;
    if (s->repl_backlog != NULL && offset >= 0 && offset <= s->master_repl_offset &&
        offset >= s->repl_backlog_first_offset && sds_eq_cstr(argv[1], s->repl_id))
    {
        partial = 1;
        slice_from = offset - s->repl_backlog_first_offset;
        if (slice_from < 0 || slice_from > (long long)s->repl_backlog->len)
        {
            partial = 0;
        }
        else
        {
            slice_len = (size_t)(s->master_repl_offset - offset);
            if ((size_t)slice_from + slice_len > s->repl_backlog->len)
            {
                slice_len = s->repl_backlog->len - (size_t)slice_from;
            }
        }
    }

    if (partial)
    {
        char hdr[64];
        int hn = snprintf(hdr, sizeof(hdr), "+CONTINUE\r\n");
        if (repl_send_raw(c->fd, hdr, (size_t)hn) != 0 ||
            (slice_len > 0 &&
             repl_send_raw(c->fd, s->repl_backlog->buf + slice_from, slice_len) != 0))
        {
            c->repl_online = 0;
            return;
        }
        c->flags |= CACHE_CLIENT_REPLICA;
        c->repl_online = 1;
        c->repl_ack_offset = offset;
        c->repl_sent_offset = s->master_repl_offset;
        c->repl_last_ack_ms = cache_mstime();
        return;
    }

    if (c->repl_syncing)
    {
        c->w.error(&c->w, "ERR PSYNC already in progress");
        return;
    }
    sds_t *snap = cache_persist_rdb_serialize(s);
    if (snap == NULL)
    {
        c->w.error(&c->w, "ERR Failed to create snapshot for full resync");
        return;
    }
    cache_repl_sync_job_t *job = (cache_repl_sync_job_t *)calloc(1, sizeof(*job));
    if (job == NULL)
    {
        sds_free(snap);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    job->s = s;
    job->snapshot = snap;
    job->pending = sds_new_len(0);
    job->start_offset = s->master_repl_offset;
    snprintf(job->replid, sizeof(job->replid), "%s", s->repl_id);
    job->client_id = c->id;
    int dupfd;
#if defined(_WIN32)
    dupfd = c->fd;
    job->close_fd = 0;
#else
    dupfd = dup((int)c->fd);
    job->close_fd = 1;
#endif
    if (dupfd < 0 || job->pending == NULL)
    {
        if (dupfd >= 0 && job->close_fd)
        {
#if defined(_WIN32)
            closesocket((rsock_t)dupfd);
#else
            close(dupfd);
#endif
        }
        sds_free(snap);
        sds_free(job->pending);
        free(job);
        c->w.error(&c->w, "ERR Failed to prepare full resync");
        return;
    }
    job->fd = dupfd;
#if !defined(_WIN32)
    /* 防止慢/失联副本让后台发送线程永久阻塞（超时后放弃本次全量同步） */
    struct timeval tv;
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    setsockopt(dupfd, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof(tv));
#endif
    job->next = s->repl_sync_jobs;
    s->repl_sync_jobs = job;
    c->repl_syncing = 1;
    c->repl_ack_offset = job->start_offset;
    c->repl_last_ack_ms = cache_mstime();

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512u * 1024u);
    int trc = pthread_create(&th, &attr, repl_sync_worker_main, job);
    pthread_attr_destroy(&attr);
    if (trc != 0)
    {
        repl_sync_unlink_locked(s, job);
        c->repl_syncing = 0;
        repl_sync_cleanup_job(job);
        c->w.error(&c->w, "ERR Failed to start full sync worker");
        return;
    }
    pthread_detach(th);
}

const cache_cmd_def_t cache_cmd_table_repl[] = {
    {"replicaof", 3, CMD_ADMIN | CMD_NOSCRIPT, cmd_replicaof},
    {"slaveof", 3, CMD_ADMIN | CMD_NOSCRIPT, cmd_replicaof},
    {"replconf", -3, CMD_ADMIN | CMD_NOSCRIPT, cmd_replconf},
    {"psync", 3, CMD_ADMIN | CMD_NOSCRIPT, cmd_psync},
    {NULL, 0, 0, NULL},
};

/* ============================================================
 * 副本侧：连接主库、握手、全量/部分同步、应用复制流
 * ============================================================ */

typedef struct repl_conn
{
    rsock_t fd;
    unsigned char *buf;
    size_t len;
    size_t cap;
    size_t pos;
} repl_conn_t;

static int rc_fill(repl_conn_t *r, int timeout_ms)
{
    if (r->pos > 0)
    {
        if (r->len > r->pos)
        {
            memmove(r->buf, r->buf + r->pos, r->len - r->pos);
        }
        r->len -= r->pos;
        r->pos = 0;
    }
    if (r->len >= r->cap)
    {
        size_t ncap = r->cap == 0 ? 16384 : r->cap * 2;
        unsigned char *nb = (unsigned char *)realloc(r->buf, ncap);
        if (nb == NULL)
        {
            return -1;
        }
        r->buf = nb;
        r->cap = ncap;
    }
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(r->fd, &rfds);
    struct timeval tv;
    if (timeout_ms < 0)
    {
        timeout_ms = 0;
    }
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int sel = select((int)r->fd + 1, &rfds, NULL, NULL, &tv);
    if (sel < 0)
    {
#if !defined(_WIN32)
        if (errno == EINTR)
        {
            return 0;
        }
#endif
        return -1;
    }
    if (sel == 0)
    {
        return 0;
    }
    int n = (int)recv(r->fd, (char *)r->buf + r->len, (int)(r->cap - r->len), 0);
    if (n <= 0)
    {
        return -1;
    }
    r->len += (size_t)n;
    return n;
}

static int rc_read_line(repl_conn_t *r, char *out, size_t cap, int timeout_ms)
{
    for (;;)
    {
        for (size_t i = r->pos; i + 1 < r->len; i++)
        {
            if (r->buf[i] == '\r' && r->buf[i + 1] == '\n')
            {
                size_t n = i - r->pos;
                if (n >= cap)
                {
                    n = cap - 1;
                }
                memcpy(out, r->buf + r->pos, n);
                out[n] = '\0';
                r->pos = i + 2;
                return 0;
            }
        }
        int f = rc_fill(r, timeout_ms);
        if (f <= 0)
        {
            return -1;
        }
    }
}

static int rc_read_exact(repl_conn_t *r, unsigned char *dst, size_t n, int timeout_ms)
{
    size_t done = 0;
    while (done < n)
    {
        if (r->pos >= r->len)
        {
            int f = rc_fill(r, timeout_ms);
            if (f <= 0)
            {
                return -1;
            }
        }
        size_t avail = r->len - r->pos;
        size_t take = n - done < avail ? n - done : avail;
        memcpy(dst + done, r->buf + r->pos, take);
        r->pos += take;
        done += take;
    }
    return 0;
}

static int rc_send_cmd(rsock_t fd, int argc, const char **strs)
{
    sds_t *buf = sds_new_len(0);
    if (buf == NULL)
    {
        return -1;
    }
    sds_t views[8];
    sds_t *argv[8];
    int n = argc < 8 ? argc : 8;
    for (int i = 0; i < n; i++)
    {
        views[i].len = strlen(strs[i]);
        views[i].alloc = views[i].len + 1;
        views[i].buf = (char *)strs[i];
        argv[i] = &views[i];
    }
    cache_repl_append_cmd(buf, n, argv);
    int rc = repl_send_raw((int)fd, buf->buf, buf->len);
    sds_free(buf);
    return rc;
}

#if defined(_WIN32)
static int rc_set_nonblocking(rsock_t fd, int on)
{
    u_long v = on ? 1 : 0;
    return ioctlsocket(fd, FIONBIO, &v) == 0 ? 0 : -1;
}
#else
static int rc_set_nonblocking(rsock_t fd, int on)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0)
    {
        return -1;
    }
    if (on)
    {
        fl |= O_NONBLOCK;
    }
    else
    {
        fl &= ~O_NONBLOCK;
    }
    return fcntl(fd, F_SETFL, fl) == 0 ? 0 : -1;
}
#endif

static void rc_close(rsock_t fd);

static rsock_t rc_connect(const char *host, int port, int timeout_ms)
{
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    const char *iphost = host;
    if (strcmp(host, "localhost") == 0)
    {
        iphost = "127.0.0.1";
    }
    if (inet_pton(AF_INET, iphost, &addr.sin_addr) != 1)
    {
        return RSOCK_INVALID;
    }
    rsock_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == RSOCK_INVALID)
    {
        return RSOCK_INVALID;
    }
    rc_set_nonblocking(fd, 1);
    int cr = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    int ok = 0;
    if (cr == 0)
    {
        ok = 1;
    }
    else
    {
        int err = 0;
#if defined(_WIN32)
        err = WSAGetLastError();
        int inprog = (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS);
#else
        err = errno;
        int inprog = (err == EINPROGRESS || err == EWOULDBLOCK || err == EINTR);
#endif
        if (inprog)
        {
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(fd, &wfds);
            struct timeval tv;
            tv.tv_sec = timeout_ms / 1000;
            tv.tv_usec = (timeout_ms % 1000) * 1000;
            int sel = select((int)fd + 1, NULL, &wfds, NULL, &tv);
            if (sel > 0)
            {
                int soerr = 0;
                socklen_t slen = sizeof(soerr);
                getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&soerr, &slen);
                if (soerr == 0)
                {
                    ok = 1;
                }
            }
        }
    }
    if (!ok)
    {
        rc_close(fd);
        return RSOCK_INVALID;
    }
    rc_set_nonblocking(fd, 0);
    return fd;
}

static void rc_close(rsock_t fd)
{
    if (fd != RSOCK_INVALID)
    {
#if defined(_WIN32)
        closesocket(fd);
#else
        close(fd);
#endif
    }
}

static void replica_mark_fail(cache_server_t *s, int epoch, int keep_replid)
{
    pthread_mutex_lock(&s->lock);
    if (s->repl_mode && s->repl_epoch == epoch)
    {
        s->master_link_status = 0;
        s->master_sync_in_progress = 0;
        if (!keep_replid)
        {
            s->master_repl_id[0] = '\0';
        }
    }
    pthread_mutex_unlock(&s->lock);
}

/* 一次完整的复制会话；结束后由外层循环重试 */
static void replica_session(cache_server_t *s, int epoch, const char *host, int port,
                            const char *auth)
{
    rsock_t fd = rc_connect(host, port, 1000);
    if (fd == RSOCK_INVALID)
    {
        replica_mark_fail(s, epoch, 1);
        return;
    }
    repl_conn_t rc;
    memset(&rc, 0, sizeof(rc));
    rc.fd = fd;
    rc.cap = 16384;
    rc.buf = (unsigned char *)malloc(rc.cap);
    if (rc.buf == NULL)
    {
        rc_close(fd);
        replica_mark_fail(s, epoch, 1);
        return;
    }

    char line[256];
    int ok = 1;
    if (auth != NULL && auth[0] != '\0')
    {
        const char *args[2] = {"AUTH", auth};
        if (rc_send_cmd(fd, 2, args) != 0 || rc_read_line(&rc, line, sizeof(line), 5000) != 0 ||
            line[0] != '+')
        {
            ok = 0;
        }
    }
    if (ok)
    {
        char pstr[16];
        snprintf(pstr, sizeof(pstr), "%d", s->port);
        const char *args[3] = {"REPLCONF", "listening-port", pstr};
        if (rc_send_cmd(fd, 3, args) != 0 || rc_read_line(&rc, line, sizeof(line), 5000) != 0 ||
            line[0] != '+')
        {
            ok = 0;
        }
    }
    if (ok)
    {
        const char *args[5] = {"REPLCONF", "capa", "eof", "capa", "psync2"};
        if (rc_send_cmd(fd, 5, args) != 0 || rc_read_line(&rc, line, sizeof(line), 5000) != 0 ||
            line[0] != '+')
        {
            ok = 0;
        }
    }

    char reqid[41];
    long long reqoff = -1;
    if (ok)
    {
        pthread_mutex_lock(&s->lock);
        if (s->repl_mode && s->repl_epoch == epoch && s->master_repl_id[0] != '\0')
        {
            snprintf(reqid, sizeof(reqid), "%s", s->master_repl_id);
            reqoff = s->master_repl_offset;
        }
        else
        {
            snprintf(reqid, sizeof(reqid), "?");
            reqoff = -1;
        }
        s->master_sync_in_progress = 1;
        pthread_mutex_unlock(&s->lock);
    }
    if (ok)
    {
        char ostr[32];
        snprintf(ostr, sizeof(ostr), "%lld", reqoff);
        const char *args[3] = {"PSYNC", reqid, ostr};
        if (rc_send_cmd(fd, 3, args) != 0 ||
            rc_read_line(&rc, line, sizeof(line), 8000) != 0)
        {
            ok = 0;
        }
    }

    if (ok && strncmp(line, "+FULLRESYNC", 11) == 0)
    {
        char newid[64];
        long long moff = 0;
        newid[0] = '\0';
        if (sscanf(line + 11, " %63s %lld", newid, &moff) != 2)
        {
            ok = 0;
        }
        if (ok)
        {
            if (rc_read_line(&rc, line, sizeof(line), 8000) != 0 || line[0] != '$')
            {
                ok = 0;
            }
        }
        size_t rdb_len = 0;
        if (ok)
        {
            rdb_len = (size_t)strtoull(line + 1, NULL, 10);
            if (rdb_len == 0)
            {
                ok = 0;
            }
        }
        unsigned char *rdb = NULL;
        if (ok)
        {
            rdb = (unsigned char *)malloc(rdb_len);
            if (rdb == NULL || rc_read_exact(&rc, rdb, rdb_len, 8000) != 0)
            {
                ok = 0;
            }
        }
        if (ok)
        {
            pthread_mutex_lock(&s->lock);
            if (!s->repl_mode || s->repl_epoch != epoch || s->stop)
            {
                ok = 0;
            }
            else
            {
                for (int i = 0; i < s->dbnum; i++)
                {
                    cache_db_t *old = s->dbs[i];
                    s->dbs[i] = cache_db_new();
                    if (old != NULL)
                    {
                        cache_db_free(old);
                    }
                    if (s->touch_all_keys != NULL)
                    {
                        s->touch_all_keys(s, i);
                    }
                }
                s->loading = 1;
                int lrc = cache_persist_rdb_load_buffer(s, rdb, rdb_len);
                s->loading = 0;
                if (lrc != 0)
                {
                    ok = 0;
                }
                else
                {
                    if (s->memory_recount != NULL)
                    {
                        s->memory_recount(s);
                    }
                    if (s->aof_rewrite != NULL)
                    {
                        s->aof_rewrite(s);
                    }
                    snprintf(s->master_repl_id, sizeof(s->master_repl_id), "%s", newid);
                    s->master_repl_offset = moff;
                    s->master_link_status = 1;
                    s->master_sync_in_progress = 0;
                    s->master_last_io_ms = cache_mstime();
                    s->repl_selected_db = -1;
                }
            }
            pthread_mutex_unlock(&s->lock);
        }
        if (rdb != NULL)
        {
            free(rdb);
        }
    }
    else if (ok && strncmp(line, "+CONTINUE", 9) == 0)
    {
        if (line[9] == ' ')
        {
            const char *nid = line + 10;
            pthread_mutex_lock(&s->lock);
            if (s->repl_mode && s->repl_epoch == epoch && nid[0] != '\0')
            {
                snprintf(s->master_repl_id, sizeof(s->master_repl_id), "%s", nid);
            }
            pthread_mutex_unlock(&s->lock);
        }
        pthread_mutex_lock(&s->lock);
        if (s->repl_mode && s->repl_epoch == epoch)
        {
            s->master_link_status = 1;
            s->master_sync_in_progress = 0;
            s->master_last_io_ms = cache_mstime();
        }
        else
        {
            ok = 0;
        }
        pthread_mutex_unlock(&s->lock);
    }
    else
    {
        ok = 0;
    }

    if (!ok)
    {
        rc_close(fd);
        free(rc.buf);
        replica_mark_fail(s, epoch, 1);
        return;
    }

    /* 应用复制流 */
    resp_reader_t reader;
    resp_reader_init(&reader);
    cache_client_t fc;
    memset(&fc, 0, sizeof(fc));
    fc.server = s;
    fc.fd = -1;
    fc.resp = 2;
    fc.authenticated = 1;
    fc.flags = CACHE_CLIENT_MASTER;
    fc.db = 0;
    fc.out = sds_new_len(0);
    if (fc.out == NULL)
    {
        resp_reader_free(&reader);
        rc_close(fd);
        free(rc.buf);
        replica_mark_fail(s, epoch, 1);
        return;
    }
    resp_writer_init(&fc.w, fc.out, 2);
    uint64_t last_ack_ms = cache_mstime();
    int stream_ok = 1;
    while (stream_ok && !s->stop)
    {
        if (rc.pos >= rc.len)
        {
            int f = rc_fill(&rc, 200);
            if (f < 0)
            {
                break;
            }
            if (f == 0)
            {
                uint64_t now = cache_mstime();
                if (now - last_ack_ms >= 1000)
                {
                    long long off = 0;
                    pthread_mutex_lock(&s->lock);
                    off = s->master_repl_offset;
                    pthread_mutex_unlock(&s->lock);
                    if (repl_send_ack(fd, off) != 0)
                    {
                        break;
                    }
                    last_ack_ms = now;
                }
                continue;
            }
        }
        if (rc.len > rc.pos)
        {
            if (resp_reader_feed(&reader, rc.buf + rc.pos, rc.len - rc.pos) != 0)
            {
                break;
            }
            rc.pos = rc.len;
        }
        for (;;)
        {
            sds_t **argv = NULL;
            int argc = 0;
            char err[160];
            int pr = resp_reader_next(&reader, &argv, &argc, err, sizeof(err));
            if (pr == 0)
            {
                break;
            }
            if (pr < 0)
            {
                stream_ok = 0;
                break;
            }
            pthread_mutex_lock(&s->lock);
            if (!s->repl_mode || s->repl_epoch != epoch || s->stop)
            {
                pthread_mutex_unlock(&s->lock);
                resp_free_argv(argc, argv);
                stream_ok = 0;
                break;
            }
            sds_clear(fc.out);
            fc.w.last_error = 0;
            int want_ack = (argc >= 2 && sds_eq_case_cstr(argv[0], "replconf") &&
                            sds_eq_case_cstr(argv[1], "getack"));
            s->dispatch(s, &fc, argc, argv);
            int cmd_bytes = (int)cache_repl_cmd_bytes(argc, argv);
            resp_free_argv(argc, argv);
            s->master_repl_offset += cmd_bytes;
            s->master_last_io_ms = cache_mstime();
            int send_fail = 0;
            uint64_t now = cache_mstime();
            if (want_ack || now - last_ack_ms >= 1000)
            {
                if (repl_send_ack(fd, s->master_repl_offset) != 0)
                {
                    send_fail = 1;
                }
                last_ack_ms = now;
            }
            pthread_mutex_unlock(&s->lock);
            if (send_fail)
            {
                stream_ok = 0;
                break;
            }
        }
    }

    resp_reader_free(&reader);
    sds_free(fc.out);
    rc_close(fd);
    free(rc.buf);
    pthread_mutex_lock(&s->lock);
    if (s->repl_mode && s->repl_epoch == epoch)
    {
        s->master_link_status = 0;
        s->master_sync_in_progress = 0;
    }
    pthread_mutex_unlock(&s->lock);
}

void *cache_replica_thread_main(void *arg)
{
    cache_server_t *s = (cache_server_t *)arg;
    if (s == NULL)
    {
        return NULL;
    }
    pthread_mutex_lock(&s->lock);
    s->repl_thread_running = 1;
    pthread_mutex_unlock(&s->lock);

    while (!s->stop)
    {
        pthread_mutex_lock(&s->lock);
        int mode = s->repl_mode;
        int epoch = s->repl_epoch;
        char host[128];
        char auth[128];
        int port = s->master_port;
        snprintf(host, sizeof(host), "%s", s->master_host);
        snprintf(auth, sizeof(auth), "%s", s->masterauth);
        pthread_mutex_unlock(&s->lock);

        if (!mode || host[0] == '\0' || port <= 0)
        {
#if defined(_WIN32)
            Sleep(100);
#else
            struct timespec ts;
            ts.tv_sec = 0;
            ts.tv_nsec = 100 * 1000000L;
            nanosleep(&ts, NULL);
#endif
            continue;
        }
        replica_session(s, epoch, host, port, auth);
#if defined(_WIN32)
        Sleep(200);
#else
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = 200 * 1000000L;
        nanosleep(&ts, NULL);
#endif
    }

    pthread_mutex_lock(&s->lock);
    s->repl_thread_running = 0;
    pthread_mutex_unlock(&s->lock);
    return NULL;
}