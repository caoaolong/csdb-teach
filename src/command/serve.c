#include <errno.h>
#include <ctype.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#else
#include <dirent.h>
#include <unistd.h>
#endif

#include "catalog.h"
#include "engine.h"
#include "exec.h"
#include "gate.h"
#include "graphql.h"
#include "lock.h"
#include "mongoose.h"
#include "record.h"
#include "schema.h"
#include "serve.h"
#include "sql.h"
#include "stmt.h"
#include "txn.h"
#include "redo.h"
#include "vrow.h"

/* ---- 会话表（v4.6）----------------------------------------------
 * HTTP 请求体可带可选 "session" 字段；不带则落默认会话 ""，行为与旧版一致。
 * 每个会话持有自己的事务句柄（txn_t*），BEGIN 后只有同会话的
 * COMMIT/ROLLBACK/写语句能看到它。教学版同一时刻仍只允许一个活动事务。 */
#define SESS_MAX 64
#define SESS_ID_MAX 64

typedef struct
{
    char id[SESS_ID_MAX];
    char current_db[64]; /* 当前库名；空串表示未选择（或使用启动时的 --db 默认库） */
    txn_t *txn;
    unsigned long last_used;
    pthread_mutex_t mu; /* 同一会话的请求串行；不同会话可并发 */
} session_slot_t;

static session_slot_t g_sessions[SESS_MAX];
static size_t g_session_n = 0;
static unsigned long g_session_tick = 0;
static pthread_mutex_t g_sessions_mu = PTHREAD_MUTEX_INITIALIZER;

/* 取或建会话；id 为 NULL 按默认会话 ""；会话表满返回 NULL */
static session_slot_t *session_get(const char *id)
{
    if (id == NULL)
    {
        id = "";
    }
    pthread_mutex_lock(&g_sessions_mu);
    for (size_t i = 0; i < g_session_n; i++)
    {
        if (strcmp(g_sessions[i].id, id) == 0)
        {
            g_sessions[i].last_used = ++g_session_tick;
            session_slot_t *hit = &g_sessions[i];
            pthread_mutex_unlock(&g_sessions_mu);
            return hit;
        }
    }
    if (g_session_n >= SESS_MAX)
    {
        pthread_mutex_unlock(&g_sessions_mu);
        return NULL;
    }
    session_slot_t *s = &g_sessions[g_session_n++];
    memset(s, 0, sizeof(*s));
    pthread_mutex_init(&s->mu, NULL);
    snprintf(s->id, sizeof(s->id), "%s", id);
    s->last_used = ++g_session_tick;
    pthread_mutex_unlock(&g_sessions_mu);
    return s;
}

/* 旧式学生表 SQL INSERT：把解析器收集的原始值列表还原成 CSV，再走原有校验 */
static int legacy_insert_from_vals(const stmt_t *st, stmt_t *out)
{
    char csv[GEN_MAX_COLS * 140];
    size_t pos = 0;
    csv[0] = '\0';
    for (int i = 0; i < st->nins; i++)
    {
        const char *v = (st->ins_null & (1u << i)) ? "NULL" : st->ins_vals[i];
        int n = snprintf(csv + pos, sizeof(csv) - pos, "%s%s", i > 0 ? "," : "", v);
        if (n < 0 || (size_t)n >= sizeof(csv) - pos)
        {
            return 1;
        }
        pos += (size_t)n;
    }
    memset(out, 0, sizeof(*out));
    if (stmt_parse_insert(csv, out) != 0)
    {
        return 1;
    }
    snprintf(out->table, sizeof(out->table), "%s", st->table);
    return 0;
}

/* 异步 SQL/GraphQL 任务：事件循环收包后入队，工作线程执行并通过 mg_wakeup
 * 把任务指针送回事件循环，事件循环在连接上发送响应并释放任务。 */
typedef struct sql_job
{
    struct server_t *server;
    unsigned long conn_id;
    int is_gql;
    char *sql;
    char *vars;
    char *session;
    int status;
    char *resp;
    struct sql_job *next;
} sql_job_t;

/* HTTP 服务器对象 */
#define RECOVERED_DB_MAX 64

typedef struct server_t
{
    struct mg_mgr mgr;
    char db_dir[PATH_CAP]; /* 工作目录：所有数据库映射为 <目录>/<库名>.csdb */
    char initial_db[64];   /* 可选 --db 初始默认库；空串表示会话需先 USE */
    char recovered[RECOVERED_DB_MAX][64]; /* 本进程已做 redo 恢复的库名 */
    int recovered_n;
    int port;
    char addr[64];
    int mgr_initialized;
    int listening;

    /* 工作线程池（固定 WORKER_POOL_SIZE 个线程，队列 FIFO） */
    pthread_mutex_t q_mu;
    pthread_cond_t q_cv;
    sql_job_t *q_head;
    sql_job_t *q_tail;
    int pool_started;
    int pool_stop;

    int (*init)(struct server_t *server, const char *work_dir, const char *initial_db, int port);
    int (*listen)(struct server_t *server);
    int (*run)(struct server_t *server);
    void (*destroy)(struct server_t *server);
    void (*handle_http)(struct server_t *server, struct mg_connection *c,
                        struct mg_http_message *hm);
    void (*reply_json)(struct server_t *server, struct mg_connection *c,
                       int status, const char *body);
    char *(*exec_sql)(struct server_t *server, const char *sql,
                      const char *session_id);
    char *(*exec_graphql)(struct server_t *server, const char *query,
                          const char *vars_json, const char *session_id);
} server_t;

static int server_init(server_t *server, const char *work_dir, const char *initial_db, int port);
static int server_listen(server_t *server);
static int server_run(server_t *server);
static void server_destroy(server_t *server);
static void server_handle_http(server_t *server, struct mg_connection *c,
                               struct mg_http_message *hm);
static void server_reply_json(server_t *server, struct mg_connection *c,
                              int status, const char *body);
static char *server_exec_sql(server_t *server, const char *sql,
                             const char *session_id);
static char *server_exec_graphql(server_t *server, const char *query,
                                 const char *vars_json, const char *session_id);
static int db_path_of_name(server_t *server, const char *name, char *out, size_t cap);
static int resolve_db_path(server_t *server, const session_slot_t *sess,
                           char *out, size_t cap);
static const char *effective_db_name(const server_t *server, const session_slot_t *sess);
static int server_ensure_recovered(server_t *server, const char *name, const char *path);

/* ---- 轻量 JSON 解析（动态分配，支持完整转义） ------------------------- */

static int json_hex_val(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int jbuf_reserve(char **buf, size_t *cap, size_t need)
{
    if (need <= *cap)
    {
        return 0;
    }
    size_t nc = (*cap != 0) ? *cap : 64;
    while (nc < need)
    {
        nc *= 2;
    }
    char *g = (char *)realloc(*buf, nc);
    if (g == NULL)
    {
        return -1;
    }
    *buf = g;
    *cap = nc;
    return 0;
}

static int jbuf_putn(char **buf, size_t *len, size_t *cap, const char *s, size_t n)
{
    if (jbuf_reserve(buf, cap, *len + n + 1) != 0)
    {
        return -1;
    }
    memcpy(*buf + *len, s, n);
    *len += n;
    (*buf)[*len] = '\0';
    return 0;
}

/* 从 b[*pos]（必须是 "）解出一个 JSON 字符串；成功 0，*out 由调用方 free */
static int json_parse_string_alloc(const char *b, size_t len, size_t *pos, char **out)
{
    size_t i = *pos;
    if (i >= len || b[i] != '"')
    {
        return -1;
    }
    i++;
    char *buf = (char *)malloc(64);
    if (buf == NULL)
    {
        return -1;
    }
    buf[0] = '\0';
    size_t blen = 0;
    size_t bcap = 64;
    while (i < len)
    {
        unsigned char c = (unsigned char)b[i];
        if (c == '"')
        {
            *pos = i + 1;
            *out = buf;
            return 0;
        }
        if (c == '\\')
        {
            i++;
            if (i >= len)
            {
                free(buf);
                return -1;
            }
            char e = b[i++];
            if (e == 'u')
            {
                if (i + 4 > len)
                {
                    free(buf);
                    return -1;
                }
                unsigned cp = 0;
                for (int k = 0; k < 4; k++)
                {
                    int hv = json_hex_val((unsigned char)b[i + k]);
                    if (hv < 0)
                    {
                        free(buf);
                        return -1;
                    }
                    cp = (cp << 4) | (unsigned)hv;
                }
                i += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF)
                {
                    unsigned lo = 0;
                    int ok = (i + 6 <= len && b[i] == '\\' && b[i + 1] == 'u');
                    if (ok)
                    {
                        for (int k = 0; k < 4; k++)
                        {
                            int hv = json_hex_val((unsigned char)b[i + 2 + k]);
                            if (hv < 0)
                            {
                                ok = 0;
                                break;
                            }
                            lo = (lo << 4) | (unsigned)hv;
                        }
                    }
                    if (ok && lo >= 0xDC00 && lo <= 0xDFFF)
                    {
                        cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                        i += 6;
                    }
                    else
                    {
                        cp = 0xFFFDu;
                    }
                }
                else if (cp >= 0xDC00 && cp <= 0xDFFF)
                {
                    cp = 0xFFFDu;
                }
                unsigned char utf8[4];
                size_t un = 0;
                if (cp <= 0x7F)
                {
                    utf8[0] = (unsigned char)cp;
                    un = 1;
                }
                else if (cp <= 0x7FF)
                {
                    utf8[0] = (unsigned char)(0xC0 | (cp >> 6));
                    utf8[1] = (unsigned char)(0x80 | (cp & 0x3F));
                    un = 2;
                }
                else if (cp <= 0xFFFF)
                {
                    utf8[0] = (unsigned char)(0xE0 | (cp >> 12));
                    utf8[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
                    utf8[2] = (unsigned char)(0x80 | (cp & 0x3F));
                    un = 3;
                }
                else
                {
                    utf8[0] = (unsigned char)(0xF0 | (cp >> 18));
                    utf8[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
                    utf8[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
                    utf8[3] = (unsigned char)(0x80 | (cp & 0x3F));
                    un = 4;
                }
                if (jbuf_putn(&buf, &blen, &bcap, (const char *)utf8, un) != 0)
                {
                    free(buf);
                    return -1;
                }
                continue;
            }
            char ch;
            switch (e)
            {
            case '"':
                ch = '"';
                break;
            case '\\':
                ch = '\\';
                break;
            case '/':
                ch = '/';
                break;
            case 'b':
                ch = '\b';
                break;
            case 'f':
                ch = '\f';
                break;
            case 'n':
                ch = '\n';
                break;
            case 'r':
                ch = '\r';
                break;
            case 't':
                ch = '\t';
                break;
            default:
                free(buf);
                return -1;
            }
            if (jbuf_putn(&buf, &blen, &bcap, &ch, 1) != 0)
            {
                free(buf);
                return -1;
            }
            continue;
        }
        if (c < 0x20)
        {
            free(buf);
            return -1;
        }
        char ch = (char)c;
        if (jbuf_putn(&buf, &blen, &bcap, &ch, 1) != 0)
        {
            free(buf);
            return -1;
        }
        i++;
    }
    free(buf);
    return -1;
}

/* 跳过 JSON 值（字符串/对象/数组/字面量）；*pos 指向值后的位置 */
static int json_skip_value(const char *b, size_t len, size_t *pos)
{
    size_t i = *pos;
    while (i < len && (b[i] == ' ' || b[i] == '\t' || b[i] == '\r' || b[i] == '\n'))
    {
        i++;
    }
    if (i >= len)
    {
        return -1;
    }
    char c = b[i];
    if (c == '"')
    {
        char *tmp = NULL;
        int rc = json_parse_string_alloc(b, len, &i, &tmp);
        free(tmp);
        if (rc != 0)
        {
            return -1;
        }
        *pos = i;
        return 0;
    }
    if (c == '{' || c == '[')
    {
        int depth = 0;
        int in_str = 0;
        int esc = 0;
        for (; i < len; i++)
        {
            char d = b[i];
            if (in_str)
            {
                if (esc)
                    esc = 0;
                else if (d == '\\')
                    esc = 1;
                else if (d == '"')
                    in_str = 0;
            }
            else if (d == '"')
            {
                in_str = 1;
            }
            else if (d == '{' || d == '[')
            {
                depth++;
            }
            else if (d == '}' || d == ']')
            {
                depth--;
                if (depth == 0)
                {
                    *pos = i + 1;
                    return 0;
                }
            }
        }
        return -1;
    }
    while (i < len && b[i] != ',' && b[i] != '}' && b[i] != ']' && b[i] != ' ' &&
           b[i] != '\t' && b[i] != '\r' && b[i] != '\n')
    {
        i++;
    }
    if (i >= len)
    {
        return -1;
    }
    *pos = i;
    return 0;
}

/* 提取顶层对象中的字符串字段：
 * 0=找到（*out 由调用方 free），1=无此键/非字符串，-1=畸形 */
static int extract_json_str_alloc(const char *body, size_t len, const char *key, char **out)
{
    if (body == NULL || key == NULL || out == NULL)
    {
        return -1;
    }
    *out = NULL;
    size_t i = 0;
    while (i < len && (body[i] == ' ' || body[i] == '\t' || body[i] == '\r' || body[i] == '\n'))
    {
        i++;
    }
    if (i >= len || body[i] != '{')
    {
        return -1;
    }
    i++;
    for (;;)
    {
        while (i < len && (body[i] == ' ' || body[i] == '\t' || body[i] == '\r' || body[i] == '\n'))
        {
            i++;
        }
        if (i >= len)
        {
            return -1;
        }
        if (body[i] == '}')
        {
            return 1;
        }
        char *k = NULL;
        if (json_parse_string_alloc(body, len, &i, &k) != 0)
        {
            return -1;
        }
        while (i < len && (body[i] == ' ' || body[i] == '\t' || body[i] == '\r' || body[i] == '\n'))
        {
            i++;
        }
        if (i >= len || body[i] != ':')
        {
            free(k);
            return -1;
        }
        i++;
        while (i < len && (body[i] == ' ' || body[i] == '\t' || body[i] == '\r' || body[i] == '\n'))
        {
            i++;
        }
        if (strcmp(k, key) == 0)
        {
            free(k);
            if (i < len && body[i] == '"')
            {
                char *v = NULL;
                if (json_parse_string_alloc(body, len, &i, &v) != 0)
                {
                    return -1;
                }
                *out = v;
                return 0;
            }
            return 1;
        }
        free(k);
        if (json_skip_value(body, len, &i) != 0)
        {
            return -1;
        }
        while (i < len && (body[i] == ' ' || body[i] == '\t' || body[i] == '\r' || body[i] == '\n'))
        {
            i++;
        }
        if (i >= len)
        {
            return -1;
        }
        if (body[i] == ',')
        {
            i++;
            continue;
        }
        if (body[i] == '}')
        {
            return 1;
        }
        return -1;
    }
}

/* 提取 {"<key>":{...}} 的对象原文；0=命中，1=无此键，-1=畸形 */
static int extract_json_object(const char *body, size_t len, const char *key,
                               char *out, size_t cap)
{
    char needle[32];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    size_t klen = strlen(needle);
    const char *p = NULL;
    for (size_t i = 0; i + klen < len; i++)
    {
        if (memcmp(body + i, needle, klen) == 0)
        {
            p = body + i + klen;
            break;
        }
    }
    if (p == NULL)
    {
        return 1;
    }
    const char *end = body + len;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ':'))
    {
        p++;
    }
    if (p >= end || *p != '{')
    {
        return -1;
    }
    const char *start = p;
    int depth = 0;
    int in_str = 0;
    int esc = 0;
    for (const char *q = p; q < end; q++)
    {
        char c = *q;
        if (in_str)
        {
            if (esc)
                esc = 0;
            else if (c == '\\')
                esc = 1;
            else if (c == '"')
                in_str = 0;
        }
        else if (c == '"')
        {
            in_str = 1;
        }
        else if (c == '{')
        {
            depth++;
        }
        else if (c == '}')
        {
            depth--;
            if (depth == 0)
            {
                size_t n = (size_t)(q - start + 1);
                if (n >= cap)
                {
                    return -1;
                }
                memcpy(out, start, n);
                out[n] = '\0';
                return 0;
            }
        }
    }
    return -1;
}

static void server_reply_json(server_t *server, struct mg_connection *c,
                              int status, const char *body)
{
    (void)server;
    if (c == NULL || body == NULL)
    {
        return;
    }

    mg_http_reply(c, status,
                  "Content-Type: application/json\r\n"
                  "Access-Control-Allow-Origin: *\r\n",
                  "%s", body);
}

#define WORKER_POOL_SIZE 16

static char *dup_cstr(const char *s)
{
    if (s == NULL)
    {
        return NULL;
    }
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p != NULL)
    {
        memcpy(p, s, n);
    }
    return p;
}

static void job_free(sql_job_t *job)
{
    if (job == NULL)
    {
        return;
    }
    free(job->sql);
    free(job->vars);
    free(job->session);
    free(job->resp);
    free(job);
}

static void pool_enqueue(server_t *server, sql_job_t *job)
{
    pthread_mutex_lock(&server->q_mu);
    job->next = NULL;
    if (server->q_tail != NULL)
    {
        server->q_tail->next = job;
    }
    else
    {
        server->q_head = job;
    }
    server->q_tail = job;
    pthread_cond_signal(&server->q_cv);
    pthread_mutex_unlock(&server->q_mu);
}

static void *worker_main(void *arg)
{
    server_t *server = (server_t *)arg;
    for (;;)
    {
        pthread_mutex_lock(&server->q_mu);
        while (server->q_head == NULL && !server->pool_stop)
        {
            pthread_cond_wait(&server->q_cv, &server->q_mu);
        }
        if (server->q_head == NULL && server->pool_stop)
        {
            pthread_mutex_unlock(&server->q_mu);
            break;
        }
        sql_job_t *job = server->q_head;
        server->q_head = job->next;
        if (server->q_head == NULL)
        {
            server->q_tail = NULL;
        }
        pthread_mutex_unlock(&server->q_mu);

        char *resp = job->is_gql
                         ? server_exec_graphql(server, job->sql, job->vars, job->session)
                         : server_exec_sql(server, job->sql, job->session);
        if (resp == NULL)
        {
            job->status = 500;
            job->resp = dup_cstr(job->is_gql
                                     ? "{\"errors\":[{\"message\":\"out of memory\"}]}"
                                     : "{\"ok\":0,\"error\":\"out of memory\"}");
        }
        else
        {
            job->status = 200;
            job->resp = resp;
        }
        if (!mg_wakeup(&server->mgr, job->conn_id, &job, sizeof(job)))
        {
            /* 连接已断开/管道未就绪：直接丢弃响应 */
            job_free(job);
        }
    }
    return NULL;
}

static int pool_start(server_t *server)
{
    if (server->pool_started)
    {
        return 0;
    }
    server->pool_stop = 0;
    server->q_head = NULL;
    server->q_tail = NULL;
    for (int i = 0; i < WORKER_POOL_SIZE; i++)
    {
        pthread_t tid;
        if (pthread_create(&tid, NULL, worker_main, server) != 0)
        {
            return 1;
        }
        pthread_detach(tid);
    }
    server->pool_started = 1;
    return 0;
}

static void pool_stop(server_t *server)
{
    if (!server->pool_started)
    {
        return;
    }
    pthread_mutex_lock(&server->q_mu);
    server->pool_stop = 1;
    pthread_cond_broadcast(&server->q_cv);
    pthread_mutex_unlock(&server->q_mu);
    server->pool_started = 0;
}

static void server_handle_http(server_t *server, struct mg_connection *c,
                               struct mg_http_message *hm)
{
    if (server == NULL || c == NULL || hm == NULL)
    {
        return;
    }

    /* CORS 预检 */
    if (mg_match(hm->method, mg_str("OPTIONS"), NULL))
    {
        mg_http_reply(c, 204,
                      "Access-Control-Allow-Origin: *\r\n"
                      "Access-Control-Allow-Methods: POST, GET, OPTIONS\r\n"
                      "Access-Control-Allow-Headers: Content-Type\r\n",
                      "");
        return;
    }
    if (mg_match(hm->uri, mg_str("/health"), NULL))
    {
        server->reply_json(server, c, 200,
                           "{\"ok\":1,\"service\":\"csdb\"}");
        return;
    }

    int is_gql = mg_match(hm->uri, mg_str("/graphql"), NULL) ? 1 : 0;
    if (!is_gql && !mg_match(hm->uri, mg_str("/sql"), NULL))
    {
        server->reply_json(server, c, 404,
                           "{\"ok\":0,\"error\":\"only POST /sql or /graphql\"}");
        return;
    }
    if (!mg_match(hm->method, mg_str("POST"), NULL))
    {
        server->reply_json(server, c, 405,
                           is_gql ? "{\"errors\":[{\"message\":\"use POST\"}]}"
                                  : "{\"ok\":0,\"error\":\"use POST\"}");
        return;
    }

    /* SQL 文本动态分配：不再受固定 4096 字节缓冲限制（pig.sql 单条 INSERT 可达 16KB+） */
    char *sql_alloc = NULL;
    if (extract_json_str_alloc(hm->body.buf, hm->body.len,
                               is_gql ? "query" : "sql", &sql_alloc) != 0 ||
        sql_alloc == NULL || sql_alloc[0] == '\0')
    {
        free(sql_alloc);
        server->reply_json(server, c, 400,
                           is_gql ? "{\"errors\":[{\"message\":\"missing query\"}]}"
                                  : "{\"ok\":0,\"error\":\"missing sql\"}");
        return;
    }

    /* 可选会话 id：不带则落默认会话（行为与旧版一致） */
    char *session_alloc = NULL;
    int has_session = (extract_json_str_alloc(hm->body.buf, hm->body.len, "session",
                                              &session_alloc) == 0 &&
                       session_alloc != NULL && session_alloc[0] != '\0');
    if (has_session && strlen(session_alloc) >= 64)
    {
        free(sql_alloc);
        free(session_alloc);
        server->reply_json(server, c, 400,
                           is_gql ? "{\"errors\":[{\"message\":\"session too long\"}]}"
                                  : "{\"ok\":0,\"error\":\"session too long\"}");
        return;
    }
    if (!has_session)
    {
        free(session_alloc);
        session_alloc = NULL;
    }

    char vars[2048];
    const char *vars_arg = NULL;
    if (is_gql)
    {
        int vrc = extract_json_object(hm->body.buf, hm->body.len, "variables",
                                      vars, sizeof(vars));
        if (vrc < 0)
        {
            free(sql_alloc);
            free(session_alloc);
            server->reply_json(server, c, 400,
                               "{\"errors\":[{\"message\":\"invalid variables\"}]}");
            return;
        }
        if (vrc == 0)
        {
            vars_arg = vars;
        }
    }

    sql_job_t *job = (sql_job_t *)calloc(1, sizeof(*job));
    if (job == NULL)
    {
        free(sql_alloc);
        free(session_alloc);
        server->reply_json(server, c, 500,
                           is_gql ? "{\"errors\":[{\"message\":\"out of memory\"}]}"
                                  : "{\"ok\":0,\"error\":\"out of memory\"}");
        return;
    }
    job->server = server;
    job->conn_id = c->id;
    job->is_gql = is_gql;
    job->sql = sql_alloc; /* 接管所有权 */
    job->vars = is_gql ? dup_cstr(vars_arg) : NULL;
    job->session = session_alloc; /* 接管所有权（NULL 表示默认会话） */
    if (job->sql == NULL || (is_gql && vars_arg != NULL && job->vars == NULL))
    {
        job_free(job);
        server->reply_json(server, c, 500,
                           is_gql ? "{\"errors\":[{\"message\":\"out of memory\"}]}"
                                  : "{\"ok\":0,\"error\":\"out of memory\"}");
        return;
    }
    /* 交给工作线程异步执行；结果通过 mg_wakeup 回到事件循环再回复连接 */
    pool_enqueue(server, job);
}

static void server_on_event(struct mg_connection *c, int ev, void *ev_data)
{
    if (c == NULL || c->fn_data == NULL)
    {
        return;
    }
    server_t *server = (server_t *)c->fn_data;

    if (ev == MG_EV_WAKEUP)
    {
        struct mg_str *data = (struct mg_str *)ev_data;
        if (data != NULL && data->len == sizeof(sql_job_t *))
        {
            sql_job_t *job = NULL;
            memcpy(&job, data->buf, sizeof(job));
            if (job != NULL)
            {
                if (server->reply_json != NULL)
                {
                    server->reply_json(server, c, job->status ? job->status : 200,
                                       job->resp != NULL ? job->resp : "{}");
                }
                job_free(job);
            }
        }
        return;
    }
    if (ev != MG_EV_HTTP_MSG)
    {
        return;
    }
    if (server->handle_http == NULL)
    {
        return;
    }
    server->handle_http(server, c, (struct mg_http_message *)ev_data);
}

static int path_is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int path_is_file(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int ends_with_csdb(const char *path)
{
    size_t n = strlen(path);
    if (n < 5)
    {
        return 0;
    }
    const char *ext = path + n - 5;
    return ext[0] == '.' &&
           (ext[1] == 'c' || ext[1] == 'C') &&
           (ext[2] == 's' || ext[2] == 'S') &&
           (ext[3] == 'd' || ext[3] == 'D') &&
           (ext[4] == 'b' || ext[4] == 'B');
}

static int server_init(server_t *server, const char *work_dir, const char *initial_db, int port)
{
    if (server == NULL || work_dir == NULL || work_dir[0] == '\0' ||
        port <= 0 || port > 65535)
    {
        return 1;
    }

    server->port = port;
    server->addr[0] = '\0';
    server->mgr_initialized = 0;
    server->listening = 0;
    server->recovered_n = 0;
    server->initial_db[0] = '\0';

    /* 工作目录：所有库都映射为 <目录>/<库名>.csdb */
    if (strlen(work_dir) >= sizeof(server->db_dir))
    {
        fprintf(stderr, "工作目录路径过长\n");
        return 1;
    }
    snprintf(server->db_dir, sizeof(server->db_dir), "%s", work_dir);
    size_t dlen = strlen(server->db_dir);
    while (dlen > 1 && (server->db_dir[dlen - 1] == '/' || server->db_dir[dlen - 1] == '\\'))
    {
        if (dlen == 3 && server->db_dir[1] == ':')
        {
            break; /* 保留 Windows 盘符根路径 D:\ */
        }
        server->db_dir[--dlen] = '\0';
    }
    if (path_is_dir(server->db_dir))
    {
        /* 已存在目录 */
    }
    else if (ends_with_csdb(server->db_dir))
    {
        fprintf(stderr, "服务参数应为工作目录，而不是数据库文件路径: %s\n", work_dir);
        return 1;
    }
    else
    {
        if (path_is_file(server->db_dir))
        {
            fprintf(stderr, "服务参数不是目录: %s\n", work_dir);
            return 1;
        }
#ifdef _WIN32
        int mk = _mkdir(server->db_dir);
#else
        int mk = mkdir(server->db_dir, 0755);
#endif
        if (mk != 0 && !path_is_dir(server->db_dir))
        {
            fprintf(stderr, "创建或访问工作目录失败: %s (%s)\n", server->db_dir, strerror(errno));
            return 1;
        }
    }

    if (initial_db != NULL && initial_db[0] != '\0')
    {
        if (!db_table_name_ok(initial_db) || strlen(initial_db) >= sizeof(server->initial_db))
        {
            fprintf(stderr, "初始数据库名非法: %s\n", initial_db);
            return 1;
        }
        snprintf(server->initial_db, sizeof(server->initial_db), "%s", initial_db);
        char ipath[PATH_CAP + 128];
        if (db_path_of_name(server, server->initial_db, ipath, sizeof(ipath)) != 0 ||
            !path_is_file(ipath))
        {
            fprintf(stderr, "初始数据库不存在: %s\n", ipath);
            return 1;
        }
        if (server_ensure_recovered(server, server->initial_db, ipath) != 0)
        {
            fprintf(stderr, "恢复初始数据库失败: %s\n", ipath);
            return 1;
        }
    }

    server->init = server_init;
    server->listen = NULL;
    server->run = NULL;
    server->destroy = NULL;
    server->handle_http = server_handle_http;
    server->reply_json = server_reply_json;
    server->exec_sql = server_exec_sql;
    server->exec_graphql = server_exec_graphql;

    pthread_mutex_init(&server->q_mu, NULL);
    pthread_cond_init(&server->q_cv, NULL);
    mg_mgr_init(&server->mgr);
    server->mgr_initialized = 1;
    if (!mg_wakeup_init(&server->mgr))
    {
        fprintf(stderr, "初始化异步唤醒通道失败\n");
        return 1;
    }
    if (pool_start(server) != 0)
    {
        fprintf(stderr, "启动工作线程池失败\n");
        return 1;
    }

    snprintf(server->addr, sizeof(server->addr), "http://127.0.0.1:%d", port);
    mg_log_set(MG_LL_ERROR);

    server->listen = server_listen;
    server->run = server_run;
    server->destroy = server_destroy;
    return 0;
}

static int server_listen(server_t *server)
{
    if (server == NULL || !server->mgr_initialized)
    {
        return 1;
    }
    if (server->listening)
    {
        return 0;
    }

    if (mg_http_listen(&server->mgr, server->addr, server_on_event, server) == NULL)
    {
        fprintf(stderr, "监听端口失败: %d\n", server->port);
        return 1;
    }

    server->listening = 1;
    return 0;
}

static int server_run(server_t *server)
{
    if (server == NULL || !server->listening)
    {
        return 1;
    }

    if (server->initial_db[0] != '\0')
    {
        fprintf(stderr, "csdb 服务已启动: %s (dir=%s, default-db=%s)\n",
                server->addr, server->db_dir, server->initial_db);
    }
    else
    {
        fprintf(stderr, "csdb 服务已启动: %s (dir=%s, 未指定默认库，请先 USE <库名>)\n",
                server->addr, server->db_dir);
    }
    fprintf(stderr, "接口: POST /sql {\"sql\":\"SELECT * FROM students WHERE id = 1\"}\n");
    fprintf(stderr, "      POST /graphql {\"query\":\"{ student(id: 1) { id name } }\"}\n");
    fprintf(stderr, "      另支持 SHOW DATABASES / SHOW TABLES\n");
    fprintf(stderr, "服务运行中；按 Ctrl+C 停止（或执行 Stop-Process -Name csdbm -Force）\n");
    fflush(stderr);

    for (;;)
    {
        mg_mgr_poll(&server->mgr, 1000);
    }

    return 0;
}

static void server_destroy(server_t *server)
{
    if (server == NULL)
    {
        return;
    }

    if (server->mgr_initialized)
    {
        pool_stop(server);
        mg_mgr_free(&server->mgr);
        server->mgr_initialized = 0;
    }
    pthread_mutex_destroy(&server->q_mu);
    pthread_cond_destroy(&server->q_cv);
    server->listening = 0;
}

/* 启动HTTP服务：work_dir 为工作目录，initial_db 可为 NULL/空串（会话需先 USE） */
int serve_http(const char *work_dir, const char *initial_db, int port)
{
    server_t server;
    memset(&server, 0, sizeof(server));
    server.init = server_init;

    if (server.init(&server, work_dir, initial_db, port) != 0)
    {
        return 1;
    }

    if (server.listen(&server) != 0)
    {
        server.destroy(&server);
        return 1;
    }

    int rc = server.run(&server);
    server.destroy(&server);
    return rc;
}

/* ===== SQL / GraphQL execution ===== */

typedef struct
{
    char *buf;
    size_t len;
    size_t cap;
    int count;
} rows_t;

static int rows_push(rows_t *r, const char *csv)
{
    size_t need = strlen(csv);
    /* JSON 转义最坏 x6 + 引号逗号 */
    size_t want = r->len + need * 6 + 4;
    if (want > r->cap)
    {
        size_t ncap = r->cap == 0 ? 4096 : r->cap * 2;
        while (ncap < want)
        {
            ncap *= 2;
        }
        char *g = (char *)realloc(r->buf, ncap);
        if (g == NULL)
        {
            return -1;
        }
        r->buf = g;
        r->cap = ncap;
    }
    if (r->count > 0)
    {
        r->buf[r->len++] = ',';
    }
    r->buf[r->len++] = '"';
    for (const unsigned char *p = (const unsigned char *)csv; *p != '\0'; p++)
    {
        if (*p == '"' || *p == '\\')
        {
            r->buf[r->len++] = '\\';
            r->buf[r->len++] = (char)*p;
        }
        else if (*p == '\n')
        {
            r->buf[r->len++] = '\\';
            r->buf[r->len++] = 'n';
        }
        else if (*p == '\r')
        {
            r->buf[r->len++] = '\\';
            r->buf[r->len++] = 'r';
        }
        else if (*p < 0x20)
        {
            r->len += (size_t)snprintf(r->buf + r->len, r->cap - r->len, "\\u%04x", *p);
        }
        else
        {
            r->buf[r->len++] = (char)*p;
        }
    }
    r->buf[r->len++] = '"';
    r->buf[r->len] = '\0';
    r->count++;
    return 0;
}

/* SQL 投影收集：nproj=0 整行，否则只拼所选列；DISTINCT 按最终投影 CSV 去重 */
typedef struct
{
    rows_t rows;
    const stmt_t *st;
    char **seen;
    size_t nseen;
    size_t seen_cap;
} sql_collect_t;

static int distinct_is_dup(sql_collect_t *c, const char *csv)
{
    if (c->st == NULL || !c->st->distinct)
    {
        return 0;
    }
    for (size_t i = 0; i < c->nseen; i++)
    {
        if (strcmp(c->seen[i], csv) == 0)
        {
            return 1;
        }
    }
    if (c->nseen == c->seen_cap)
    {
        size_t ncap = c->seen_cap == 0 ? 16 : c->seen_cap * 2;
        char **g = (char **)realloc(c->seen, ncap * sizeof(char *));
        if (g == NULL)
        {
            return -1;
        }
        c->seen = g;
        c->seen_cap = ncap;
    }
    c->seen[c->nseen] = (char *)malloc(strlen(csv) + 1);
    if (c->seen[c->nseen] == NULL)
    {
        return -1;
    }
    strcpy(c->seen[c->nseen], csv);
    c->nseen++;
    return 0;
}

static int sql_collect_row(const void *row, void *ctx)
{
    sql_collect_t *c = (sql_collect_t *)ctx;
    const student_t *r = (const student_t *)row;
    char csv[1024];
    if (c->st == NULL || c->st->nproj == 0)
    {
        if (db_row_to_csv(r, csv, sizeof(csv)) != 0)
        {
            return -1;
        }
    }
    else
    {
        size_t pos = 0;
        csv[0] = '\0';
        for (int i = 0; i < c->st->nproj; i++)
        {
            char cell[256];
            char e[256];
            switch (c->st->proj[i])
            {
            case 0: snprintf(cell, sizeof(cell), "%lld", (long long)r->id); break;
            case 4: snprintf(cell, sizeof(cell), "%d", (int)r->age); break;
            case 8: snprintf(cell, sizeof(cell), "%d", (int)r->score); break;
            case 1: csv_escape(r->student_no, e, sizeof(e)); snprintf(cell, sizeof(cell), "%s", e); break;
            case 2: csv_escape(r->name, e, sizeof(e)); snprintf(cell, sizeof(cell), "%s", e); break;
            case 3: csv_escape(r->gender, e, sizeof(e)); snprintf(cell, sizeof(cell), "%s", e); break;
            case 5: csv_escape(r->major, e, sizeof(e)); snprintf(cell, sizeof(cell), "%s", e); break;
            case 6: csv_escape(r->grade, e, sizeof(e)); snprintf(cell, sizeof(cell), "%s", e); break;
            case 7: csv_escape(r->course, e, sizeof(e)); snprintf(cell, sizeof(cell), "%s", e); break;
            case 9: csv_escape(r->email, e, sizeof(e)); snprintf(cell, sizeof(cell), "%s", e); break;
            case 10: csv_escape(r->phone, e, sizeof(e)); snprintf(cell, sizeof(cell), "%s", e); break;
            default: cell[0] = '\0'; break;
            }
            int n = snprintf(csv + pos, sizeof(csv) - pos, "%s%s", i > 0 ? "," : "", cell);
            if (n < 0 || (size_t)n >= sizeof(csv) - pos)
            {
                return -1;
            }
            pos += (size_t)n;
        }
    }

    /* DISTINCT + LIMIT：执行器不能先截断原始行；去重得到 N 个结果后跳过后续 */
    if (c->st->distinct && c->st->limit > 0 &&
        (size_t)c->rows.count >= (size_t)c->st->limit)
    {
        return 0;
    }

    int dup = distinct_is_dup(c, csv);
    if (dup < 0)
    {
        return -1;
    }
    if (dup)
    {
        return 0;
    }
    return rows_push(&c->rows, csv);
}

static void sql_collect_free(sql_collect_t *c)
{
    if (c->seen != NULL)
    {
        for (size_t i = 0; i < c->nseen; i++)
        {
            free(c->seen[i]);
        }
        free(c->seen);
    }
    free(c->rows.buf);
}

/* 聚合/分组多行结果适配到 rows_t */
static int agg_csv_push(const char *csv, void *ctx)
{
    return rows_push((rows_t *)ctx, csv);
}

/* ---- EXPLAIN 计划文本与聚合列名 ---- */

static const char *filter_op_sym(filter_op_t op)
{
    switch (op)
    {
    case FILT_EQ: return "=";
    case FILT_NE: return "!=";
    case FILT_GT: return ">";
    case FILT_GE: return ">=";
    case FILT_LT: return "<";
    case FILT_LE: return "<=";
    case FILT_LIKE: return "LIKE";
    }
    return "?";
}

/* 谓词值：整型直接打印，文本加单引号 */
static void pred_value_text(char *buf, size_t cap, int col,
                            int64_t ival, const char *sval)
{
    if (stmt_col_is_int(col))
    {
        snprintf(buf, cap, "%lld", (long long)ival);
    }
    else
    {
        snprintf(buf, cap, "'%s'", sval != NULL ? sval : "");
    }
}

static void agg_label_parts(int func, int col, char *out, size_t cap)
{
    const char *fn = "AGG";
    switch (func)
    {
    case AGG_COUNT: fn = "COUNT"; break;
    case AGG_SUM:   fn = "SUM"; break;
    case AGG_AVG:   fn = "AVG"; break;
    case AGG_MIN:   fn = "MIN"; break;
    case AGG_MAX:   fn = "MAX"; break;
    default: break;
    }
    if (col < 0)
    {
        snprintf(out, cap, "%s(*)", fn);
    }
    else
    {
        snprintf(out, cap, "%s(%s)", fn, stmt_col_name(col));
    }
}

static void agg_label(const stmt_t *st, int i, char *out, size_t cap)
{
    agg_label_parts(st->agg_func[i], st->agg_col[i], out, cap);
}

/* 依据语句字段生成计划行；返回 0 成功，-1 内存不足 */
static int explain_build(const stmt_t *st, rows_t *r)
{
    char line[640];
    char val[300];

    /* 访问路径（与 exec_query_cb 的分发顺序一致） */
    if (st->has_pred2 && st->or_flag)
    {
        if (rows_push(r, "SCAN full table (OR combined predicates)") != 0) return -1;
    }
    else if (st->is_filter)
    {
        pred_value_text(val, sizeof(val), st->filter_col, st->filter_int, st->filter_str);
        snprintf(line, sizeof(line), "SCAN filter on %s %s %s",
                 stmt_col_name(st->filter_col), filter_op_sym(st->filter_op), val);
        if (rows_push(r, line) != 0) return -1;
    }
    else if (st->is_range)
    {
        if (st->has_hi)
        {
            snprintf(line, sizeof(line),
                     "INDEX range scan on primary key (id >= %lld AND id <= %lld)",
                     (long long)st->qid, (long long)st->qid_hi);
        }
        else
        {
            snprintf(line, sizeof(line),
                     "INDEX range scan on primary key (id >= %lld)",
                     (long long)st->qid);
        }
        if (rows_push(r, line) != 0) return -1;
    }
    else if (st->has_where)
    {
        snprintf(line, sizeof(line),
                 "INDEX point lookup on primary key (id = %lld)",
                 (long long)st->qid);
        if (rows_push(r, line) != 0) return -1;
    }
    else
    {
        if (rows_push(r, "SCAN full table") != 0) return -1;
    }

    /* AND/OR 第二谓词 */
    if (st->has_pred2)
    {
        pred_value_text(val, sizeof(val), st->pred2.col,
                        st->pred2.ival, st->pred2.sval);
        snprintf(line, sizeof(line), "FILTER %s %s %s %s",
                 st->or_flag ? "OR" : "AND",
                 stmt_col_name(st->pred2.col),
                 filter_op_sym(st->pred2.op), val);
        if (rows_push(r, line) != 0) return -1;
    }

    /* GROUP BY / HAVING */
    if (st->has_group)
    {
        snprintf(line, sizeof(line), "GROUP BY %s", stmt_col_name(st->group_col));
        if (rows_push(r, line) != 0) return -1;
    }
    if (st->having.active)
    {
        char hl[96];
        agg_label_parts(st->having.func, st->having.col, hl, sizeof(hl));
        if (st->having.text_val)
        {
            snprintf(line, sizeof(line), "HAVING %s %s '%s'", hl,
                     filter_op_sym(st->having.op), st->having.sval);
        }
        else
        {
            snprintf(line, sizeof(line), "HAVING %s %s %g", hl,
                     filter_op_sym(st->having.op), st->having.dval);
        }
        if (rows_push(r, line) != 0) return -1;
    }

    /* 聚合 */
    if (st->is_aggregate)
    {
        size_t pos = 0;
        line[0] = '\0';
        int n = snprintf(line, sizeof(line), "AGGREGATE ");
        pos += (n > 0) ? (size_t)n : 0;
        for (int i = 0; i < st->nagg && pos < sizeof(line); i++)
        {
            char lab[96];
            agg_label(st, i, lab, sizeof(lab));
            n = snprintf(line + pos, sizeof(line) - pos, "%s%s",
                         i > 0 ? ", " : "", lab);
            if (n < 0) break;
            pos += (size_t)n;
        }
        if (rows_push(r, line) != 0) return -1;
    }
    else if (st->nproj > 0)
    {
        size_t pos = 0;
        line[0] = '\0';
        int n = snprintf(line, sizeof(line), "PROJECT ");
        pos += (n > 0) ? (size_t)n : 0;
        for (int i = 0; i < st->nproj && pos < sizeof(line); i++)
        {
            n = snprintf(line + pos, sizeof(line) - pos, "%s%s",
                         i > 0 ? ", " : "", stmt_col_name(st->proj[i]));
            if (n < 0) break;
            pos += (size_t)n;
        }
        if (rows_push(r, line) != 0) return -1;
    }
    else
    {
        if (rows_push(r, "PROJECT *") != 0) return -1;
    }

    if (st->distinct)
    {
        if (rows_push(r, "DISTINCT projected rows") != 0) return -1;
    }

    if (st->has_order)
    {
        if (st->order_is_agg)
        {
            char ol[96];
            agg_label_parts(st->order_agg_func, st->order_agg_col, ol, sizeof(ol));
            snprintf(line, sizeof(line), "ORDER BY %s %s", ol,
                     st->order_desc ? "DESC" : "ASC");
        }
        else
        {
            snprintf(line, sizeof(line), "ORDER BY %s %s",
                     stmt_col_name(st->order_col), st->order_desc ? "DESC" : "ASC");
        }
        if (rows_push(r, line) != 0) return -1;
    }
    if (st->limit > 0)
    {
        snprintf(line, sizeof(line), "LIMIT %d", st->limit);
        if (rows_push(r, line) != 0) return -1;
    }
    return 0;
}

/* Phase 7：动态版聚合列名 JSON（避免固定 1024 栈缓冲溢出） */
static char *agg_columns_json_alloc(const stmt_t *st)
{
    int n = st->nsel > 0 ? st->nsel : st->nagg;
    if (n < 1)
    {
        n = 1;
    }
    size_t cap = 64u + (size_t)n * 160u;
    char *out = (char *)malloc(cap);
    if (out == NULL)
    {
        return NULL;
    }
    size_t pos = 0;
    out[pos++] = '[';
    out[pos] = '\0';
    for (int i = 0; i < n; i++)
    {
        char lab[128];
        if (st->nsel > 0 && !st->sel_is_agg[i])
        {
            snprintf(lab, sizeof(lab), "%s", stmt_col_name(st->sel_ref[i]));
        }
        else
        {
            int ai = (st->nsel > 0) ? st->sel_ref[i] : i;
            if (ai < 0 || ai >= st->nagg)
            {
                snprintf(lab, sizeof(lab), "?");
            }
            else
            {
                agg_label(st, ai, lab, sizeof(lab));
            }
        }
        int w = snprintf(out + pos, cap - pos, "%s\"%s\"", i > 0 ? "," : "", lab);
        if (w < 0 || (size_t)w >= cap - pos)
        {
            free(out);
            return NULL;
        }
        pos += (size_t)w;
    }
    int w = snprintf(out + pos, cap - pos, "]");
    if (w < 0 || (size_t)w >= cap - pos)
    {
        free(out);
        return NULL;
    }
    return out;
}

/* columns_json 形如 ["Database"]；为 NULL 时不输出 columns 字段 */
static char *json_ok_cols(rows_t *r, const char *extra, const char *columns_json)
{
    /* {"ok":1,"columns":[...],"rows":[...],"count":N,"extra":"..."} */
    size_t xlen = (extra != NULL) ? strlen(extra) * 2 + 16 : 0;
    size_t clen = (columns_json != NULL) ? strlen(columns_json) + 16 : 0;
    size_t cap = 64 + r->len + xlen + clen;
    char *out = (char *)malloc(cap);
    if (out == NULL)
    {
        return NULL;
    }
    if (columns_json != NULL && extra != NULL)
    {
        snprintf(out, cap,
                 "{\"ok\":1,\"columns\":%s,\"rows\":[%s],\"count\":%d,\"extra\":\"%s\"}",
                 columns_json, (r->buf != NULL) ? r->buf : "", r->count, extra);
    }
    else if (columns_json != NULL)
    {
        snprintf(out, cap, "{\"ok\":1,\"columns\":%s,\"rows\":[%s],\"count\":%d}",
                 columns_json, (r->buf != NULL) ? r->buf : "", r->count);
    }
    else if (extra != NULL)
    {
        snprintf(out, cap, "{\"ok\":1,\"rows\":[%s],\"count\":%d,\"extra\":\"%s\"}",
                 (r->buf != NULL) ? r->buf : "", r->count, extra);
    }
    else
    {
        snprintf(out, cap, "{\"ok\":1,\"rows\":[%s],\"count\":%d}",
                 (r->buf != NULL) ? r->buf : "", r->count);
    }
    return out;
}

static char *json_ok(rows_t *r, const char *extra)
{
    return json_ok_cols(r, extra, NULL);
}

static const char *effective_db_name(const server_t *server, const session_slot_t *sess)
{
    if (sess != NULL && sess->current_db[0] != '\0')
    {
        return sess->current_db;
    }
    if (server != NULL && server->initial_db[0] != '\0')
    {
        return server->initial_db;
    }
    return NULL;
}

/* 当前会话的库解析为工作目录下的 <库名>.csdb；未选库返回 -1 */
static int resolve_db_path(server_t *server, const session_slot_t *sess,
                           char *out, size_t cap)
{
    const char *cur = effective_db_name(server, sess);
    if (cur == NULL || cur[0] == '\0')
    {
        return -1;
    }
    int n = snprintf(out, cap, "%s/%s.csdb", server->db_dir, cur);
    if (n < 0 || (size_t)n >= cap)
    {
        return -1;
    }
    return 0;
}

/* 按库名拼工作目录下的 .csdb 路径 */
static int db_path_of_name(server_t *server, const char *name, char *out, size_t cap)
{
    if (name == NULL || !db_table_name_ok(name))
    {
        return -1;
    }
    int n = snprintf(out, cap, "%s/%s.csdb", server->db_dir, name);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

static int server_is_recovered(const server_t *server, const char *name)
{
    for (int i = 0; i < server->recovered_n; i++)
    {
        if (strcmp(server->recovered[i], name) == 0)
        {
            return 1;
        }
    }
    return 0;
}

static void server_mark_recovered(server_t *server, const char *name)
{
    if (server_is_recovered(server, name) || server->recovered_n >= RECOVERED_DB_MAX)
    {
        return;
    }
    snprintf(server->recovered[server->recovered_n], sizeof(server->recovered[0]), "%s", name);
    server->recovered_n++;
}

/* 每个库在本进程首次访问时做一次 redo 恢复（初始库启动时已恢复） */
static int server_ensure_recovered(server_t *server, const char *name, const char *path)
{
    if (server_is_recovered(server, name))
    {
        return 0;
    }
    if (redo_recover(path) != 0)
    {
        return -1;
    }
    server_mark_recovered(server, name);
    return 0;
}

static int db_names_add(char names[][64], int n, int max, const char *name)
{
    if (name[0] == '\0' || strlen(name) >= 64 || !db_table_name_ok(name))
    {
        return n;
    }
    for (int i = 0; i < n; i++)
    {
        if (strcmp(names[i], name) == 0)
        {
            return n;
        }
    }
    if (n >= max)
    {
        return n;
    }
    snprintf(names[n], 64, "%s", name);
    return n + 1;
}

/* 列出工作目录下所有 <name>.csdb */
static int list_databases(server_t *server, char names[][64], int max)
{
    int n = 0;
    char pattern[PATH_CAP + 16];
    snprintf(pattern, sizeof(pattern), "%s/*.csdb", server->db_dir);
#ifdef _WIN32
    struct _finddata_t fd;
    intptr_t h = _findfirst(pattern, &fd);
    if (h != -1)
    {
        do
        {
            if ((fd.attrib & _A_SUBDIR) == 0)
            {
                char nm[256];
                snprintf(nm, sizeof(nm), "%s", fd.name);
                size_t l = strlen(nm);
                if (l > 5)
                {
                    nm[l - 5] = '\0';
                    n = db_names_add(names, n, max, nm);
                }
            }
        } while (_findnext(h, &fd) == 0);
        _findclose(h);
    }
#else
    DIR *d = opendir(server->db_dir);
    if (d != NULL)
    {
        struct dirent *e;
        while ((e = readdir(d)) != NULL)
        {
            size_t l = strlen(e->d_name);
            if (l > 5 && strcmp(e->d_name + l - 5, ".csdb") == 0)
            {
                char nm[256];
                snprintf(nm, sizeof(nm), "%s", e->d_name);
                nm[l - 5] = '\0';
                n = db_names_add(names, n, max, nm);
            }
        }
        closedir(d);
    }
#endif
    return n;
}

static char *json_err(const char *msg)
{
    size_t cap = strlen(msg) * 2 + 32;
    char *out = (char *)malloc(cap);
    if (out == NULL)
    {
        return NULL;
    }
    /* 简单转义引号 */
    char *e = (char *)malloc(strlen(msg) * 2 + 1);
    if (e == NULL)
    {
        free(out);
        return NULL;
    }
    size_t j = 0;
    for (const char *p = msg; *p != '\0'; p++)
    {
        if (*p == '"' || *p == '\\')
        {
            e[j++] = '\\';
        }
        e[j++] = *p;
    }
    e[j] = '\0';
    snprintf(out, cap, "{\"ok\":0,\"error\":\"%s\"}", e);
    free(e);
    return out;
}

static char *json_db_err(const char *fallback)
{
    const char *le = lock_mgr_last_error();
    if (le != NULL && le[0] != '\0')
    {
        return json_err(le);
    }
    return json_err(fallback);
}

static void format_now_local(char *buf, size_t cap)
{
    time_t now = time(NULL);
    struct tm tm_now;
    memset(&tm_now, 0, sizeof(tm_now));
#ifdef _WIN32
    localtime_s(&tm_now, &now);
#else
    localtime_r(&now, &tm_now);
#endif
    snprintf(buf, cap, "%04d-%02d-%02d %02d:%02d:%02d", tm_now.tm_year + 1900,
             tm_now.tm_mon + 1, tm_now.tm_mday, tm_now.tm_hour, tm_now.tm_min,
             tm_now.tm_sec);
}

static void free_owned_vals(char **owned, int n)
{
    for (int i = 0; i < n; i++)
    {
        free(owned[i]);
        owned[i] = NULL;
    }
}

/* Phase 5：通用表 INSERT 语义（列清单映射、默认值/NULL/NOW()、类型规范化、
 * 主键/唯一键查重、AUTO_INCREMENT），以及旧式学生表兼容分支。调用方负责释放 stmt。 */
static char *server_exec_insert_stmt(const char *db_path, session_slot_t *sess, txn_t *txn,
                                     const stmt_t *st)
{
    stmt_t legacy_st;
    const stmt_t *use = st;
    if (st->nins > 0)
    {
        /* SQL INSERT：先看目标表是通用 schema 表还是旧式学生表 */
        const char *iname = (st->table[0] != '\0') ? st->table : "students";
        pager_t *ipg = pager_open_txn(db_path, 1, txn);
        if (ipg == NULL)
        {
            return json_err("打开数据文件失败");
        }
        db_lib_t ilib;
        db_table_t itbl;
        int trc = db_lib_load(ipg, &ilib);
        if (trc == 0)
        {
            trc = db_table_lookup(ipg, &ilib, iname, &itbl);
        }
        if (trc == 1)
        {
            ipg->close(ipg);
            return json_err("表不存在");
        }
        if (trc != 0)
        {
            ipg->close(ipg);
            return json_err("插入失败（读取表元数据错误）");
        }
        if (itbl.hdr.version == DB_TABLE_VERSION_SCHEMA)
        {
            /* 通用表 INSERT 也走事务：自动提交时创建隐式事务，保证 undo 与页锁 */
            txn_t *impl_it = NULL;
            txn_t *itxn = txn;
            if (itxn == NULL)
            {
                if (txn_begin(db_path, &impl_it) != 0)
                {
                    ipg->close(ipg);
                    return json_err("插入失败（开启隐式事务失败，活动事务槽位可能已满）");
                }
                itxn = impl_it;
                ipg->close(ipg);
                ipg = pager_open_txn(db_path, 1, itxn);
                if (ipg == NULL)
                {
                    (void)impl_it->rollback(impl_it);
                    return json_err("打开数据文件失败");
                }
            }
            table_schema_t isch;
            if (schema_load(ipg, itbl.hdr.meta_page, &isch) != 0)
            {
                ipg->close(ipg);
                if (impl_it != NULL)
                {
                    (void)impl_it->rollback(impl_it);
                }
                return json_err("表结构定义损坏");
            }

            char *owned[GEN_MAX_COLS];
            memset(owned, 0, sizeof(owned));
            int raw_provided[GEN_MAX_COLS];
            const char *raw_vals[GEN_MAX_COLS];
            int raw_null[GEN_MAX_COLS];
            int raw_now[GEN_MAX_COLS];
            const char *col_src[GEN_MAX_COLS];
            int col_null[GEN_MAX_COLS];
            const char *vals[GEN_MAX_COLS];
            memset(raw_provided, 0, sizeof(raw_provided));
            memset(raw_vals, 0, sizeof(raw_vals));
            memset(raw_null, 0, sizeof(raw_null));
            memset(raw_now, 0, sizeof(raw_now));
            memset(col_src, 0, sizeof(col_src));
            memset(col_null, 0, sizeof(col_null));
            memset(vals, 0, sizeof(vals));

            char errmsg[512];
            errmsg[0] = '\0';
            char now_buf[32];
            format_now_local(now_buf, sizeof(now_buf));

            /* 1) 建立“表列下标 -> 原始值”映射 */
            if (st->has_col_list)
            {
                if (st->nins_cols != st->nins)
                {
                    snprintf(errmsg, sizeof(errmsg), "列清单(%d)与 VALUES(%d) 个数不匹配",
                             st->nins_cols, st->nins);
                    goto insert_biz_fail;
                }
                for (int i = 0; i < st->nins; i++)
                {
                    int idx = schema_col_index(&isch, st->ins_cols[i]);
                    if (idx < 0)
                    {
                        snprintf(errmsg, sizeof(errmsg), "未知列: %s", st->ins_cols[i]);
                        goto insert_biz_fail;
                    }
                    if (raw_provided[idx])
                    {
                        snprintf(errmsg, sizeof(errmsg), "列 %s 重复指定", st->ins_cols[i]);
                        goto insert_biz_fail;
                    }
                    raw_provided[idx] = 1;
                    raw_null[idx] = (st->ins_null & (1u << i)) ? 1 : 0;
                    raw_now[idx] = (st->ins_now & (1u << i)) ? 1 : 0;
                    raw_vals[idx] = st->ins_vals[i];
                    if (!raw_null[idx] && !raw_now[idx] && raw_vals[idx] == NULL)
                    {
                        raw_vals[idx] = "";
                    }
                }
            }
            else
            {
                if (st->nins != (int)isch.ncols)
                {
                    snprintf(errmsg, sizeof(errmsg), "列数不匹配：表有 %u 列，VALUES 给了 %d 个",
                             (unsigned)isch.ncols, st->nins);
                    goto insert_biz_fail;
                }
                for (int i = 0; i < (int)isch.ncols; i++)
                {
                    raw_provided[i] = 1;
                    raw_null[i] = (st->ins_null & (1u << i)) ? 1 : 0;
                    raw_now[i] = (st->ins_now & (1u << i)) ? 1 : 0;
                    raw_vals[i] = st->ins_vals[i];
                    if (!raw_null[i] && !raw_now[i] && raw_vals[i] == NULL)
                    {
                        raw_vals[i] = "";
                    }
                }
            }

            /* 2) 补列清单未指定的值：DEFAULT / DEFAULT CURRENT_TIMESTAMP / AUTO_INCREMENT / NULL */
            int auto_idx = -1;
            for (int i = 0; i < (int)isch.ncols; i++)
            {
                if (isch.cols[i].flags & GCOL_F_AUTO_INC)
                {
                    auto_idx = i;
                    break;
                }
            }
            uint64_t auto_next = isch.auto_inc64;
            char auto_bufs[GEN_MAX_COLS][32];
            memset(auto_bufs, 0, sizeof(auto_bufs));

            for (int i = 0; i < (int)isch.ncols; i++)
            {
                const gcol_def_t *c = &isch.cols[i];
                int use_auto = 0;
                if (raw_provided[i])
                {
                    if (raw_null[i])
                    {
                        if (c->flags & GCOL_F_AUTO_INC)
                        {
                            use_auto = 1;
                        }
                        else
                        {
                            col_null[i] = 1;
                        }
                    }
                    else if (raw_now[i])
                    {
                        col_src[i] = now_buf;
                    }
                    else
                    {
                        col_src[i] = raw_vals[i];
                    }
                }
                else
                {
                    if (c->flags & GCOL_F_DEFAULT_NOW)
                    {
                        col_src[i] = now_buf;
                    }
                    else if (c->flags & GCOL_F_HAS_DEFAULT)
                    {
                        col_src[i] = c->dflt;
                    }
                    else if (c->flags & GCOL_F_AUTO_INC)
                    {
                        use_auto = 1;
                    }
                    else
                    {
                        col_null[i] = 1;
                    }
                }
                if (use_auto)
                {
                    uint64_t v = auto_next;
                    if (v == 0)
                    {
                        v = 1;
                    }
                    snprintf(auto_bufs[i], sizeof(auto_bufs[i]), "%llu",
                             (unsigned long long)v);
                    col_src[i] = auto_bufs[i];
                    auto_next = v + 1;
                    col_null[i] = 0;
                }
                if (col_null[i] && (c->flags & GCOL_F_NOT_NULL))
                {
                    snprintf(errmsg, sizeof(errmsg), "列 %s 为 NOT NULL，不能插入 NULL",
                             c->name);
                    goto insert_biz_fail;
                }
            }

            /* 3) 按类型校验并规范化；规范化后的值用于写入与唯一键比较 */
            uint32_t out_null = 0;
            for (int i = 0; i < (int)isch.ncols; i++)
            {
                if (col_null[i] || col_src[i] == NULL)
                {
                    out_null |= (uint32_t)(1u << i);
                    vals[i] = NULL;
                    continue;
                }
                size_t need = 0;
                int nrc = schema_normalize_value(&isch.cols[i], col_src[i], NULL, 0, &need,
                                                 errmsg, sizeof(errmsg));
                if (nrc == 1)
                {
                    goto insert_biz_fail;
                }
                if (nrc != 0 || need > 65535u)
                {
                    snprintf(errmsg, sizeof(errmsg), "列 %s 的值处理失败", isch.cols[i].name);
                    goto insert_io_fail;
                }
                owned[i] = (char *)malloc(need + 1);
                if (owned[i] == NULL)
                {
                    snprintf(errmsg, sizeof(errmsg), "内存不足（INSERT 值）");
                    goto insert_io_fail;
                }
                size_t got = 0;
                nrc = schema_normalize_value(&isch.cols[i], col_src[i], owned[i], need + 1,
                                             &got, errmsg, sizeof(errmsg));
                if (nrc == 1)
                {
                    goto insert_biz_fail;
                }
                if (nrc != 0)
                {
                    snprintf(errmsg, sizeof(errmsg), "列 %s 的值处理失败", isch.cols[i].name);
                    goto insert_io_fail;
                }
                vals[i] = owned[i];
            }

            /* 4) 自增列：显式值也要把下一自增值推进到 max(旧值, 显式值+1) */
            if (auto_idx >= 0 && vals[auto_idx] != NULL && vals[auto_idx][0] != '-')
            {
                char *end = NULL;
                errno = 0;
                unsigned long long av = strtoull(vals[auto_idx], &end, 10);
                if (end != vals[auto_idx] && *end == '\0' && errno != ERANGE &&
                    av != ULLONG_MAX)
                {
                    uint64_t next = (uint64_t)av + 1u;
                    if (next > auto_next)
                    {
                        auto_next = next;
                    }
                }
            }

            /* 5) 主键/唯一键查重（在真正写入前） */
            int urc = genrow_check_unique(ipg, &itbl.hdr, &isch, vals, out_null, errmsg,
                                          sizeof(errmsg));
            if (urc == 1)
            {
                goto insert_biz_fail;
            }
            if (urc < 0)
            {
                snprintf(errmsg, sizeof(errmsg), "检查主键/唯一键冲突失败");
                goto insert_io_fail;
            }

            /* 6) 插入行 */
            gen_insert_out_t go;
            memset(&go, 0, sizeof(go));
            int irc = genrow_insert(db_path, (itxn != NULL ? itxn->get_id(itxn) : 0), ipg,
                                    &itbl.hdr, &isch, vals, out_null, (int)isch.ncols, &go,
                                    errmsg, sizeof(errmsg));
            if (irc == 1)
            {
                goto insert_biz_fail;
            }
            if (irc != 0)
            {
                goto insert_io_fail;
            }

            /* 7) 自增计数器有变化则随事务落盘 */
            if (auto_idx >= 0 && auto_next != isch.auto_inc64)
            {
                isch.auto_inc64 = auto_next;
                isch.auto_inc = (uint32_t)(auto_next & 0xffffffffu);
                if (schema_store(ipg, itbl.hdr.meta_page, &isch) != 0 ||
                    ipg->log_dirty(ipg) != 0)
                {
                    snprintf(errmsg, sizeof(errmsg), "更新自增计数器失败");
                    goto insert_io_fail;
                }
            }

            ipg->close(ipg);
            free_owned_vals(owned, GEN_MAX_COLS);
            if (impl_it != NULL && impl_it->commit(impl_it) != 0)
            {
                return json_err("插入失败（提交隐式事务出错）");
            }
            rows_t r;
            memset(&r, 0, sizeof(r));
            char extra[128];
            snprintf(extra, sizeof(extra), "%s",
                     go.reused ? "已插入 1 行（复用空闲槽）" : "已插入 1 行（追加）");
            return json_ok(&r, extra);

        insert_biz_fail:
            ipg->close(ipg);
            free_owned_vals(owned, GEN_MAX_COLS);
            if (impl_it != NULL)
            {
                (void)impl_it->rollback(impl_it);
            }
            {
                char em[640];
                snprintf(em, sizeof(em), "插入失败：%s",
                         errmsg[0] != '\0' ? errmsg : "列/值不合法");
                return json_err(em);
            }
        insert_io_fail:
        {
            int lock_fail = (lock_mgr_last_error()[0] != '\0');
            ipg->close(ipg);
            free_owned_vals(owned, GEN_MAX_COLS);
            if (impl_it != NULL)
            {
                (void)impl_it->rollback(impl_it);
                return lock_fail ? json_err(lock_mgr_last_error()) : json_err("插入失败");
            }
            if (txn != NULL && txn->is_active(txn))
            {
                (void)txn->rollback(txn);
                sess->txn = NULL;
                return lock_fail ? json_err(lock_mgr_last_error())
                                 : json_err("插入失败，事务已回滚");
            }
            return json_db_err("插入失败");
        }
        }
        ipg->close(ipg);
        /* 旧式学生表：还原成 CSV 走原有 11 列校验与索引插入 */
        if (legacy_insert_from_vals(st, &legacy_st) != 0)
        {
            return json_err("插入失败：列值不合法（固定 11 列学生表需要 11 个合法值）");
        }
        use = &legacy_st;
    }
    exec_insert_out_t o;
    memset(&o, 0, sizeof(o));
    int rc = exec_insert(db_path, txn, use, &o);
    if (rc == 1)
    {
        return json_err("ID 已存在");
    }
    if (rc != 0)
    {
        int lock_fail = (lock_mgr_last_error()[0] != '\0');
        if (txn != NULL && txn->is_active(txn))
        {
            (void)txn->rollback(txn);
            sess->txn = NULL;
            return lock_fail ? json_err(lock_mgr_last_error())
                             : json_err("插入失败，事务已回滚");
        }
        return json_db_err("插入失败");
    }
    rows_t r;
    memset(&r, 0, sizeof(r));
    char extra[128];
    if (o.reused)
    {
        snprintf(extra, sizeof(extra), "已插入 ID=%lld（复用空闲槽）", (long long)use->qid);
    }
    else
    {
        snprintf(extra, sizeof(extra), "已插入 ID=%lld（追加）", (long long)use->qid);
    }
    return json_ok(&r, extra);
}

/* ======================= Phase 6：通用表 UPDATE ======================= */

typedef struct
{
    char *buf;
    size_t len;
    size_t cap;
} upd_sb_t;

static int upd_sb_append(upd_sb_t *sb, const char *data, size_t len)
{
    if (sb == NULL || (data == NULL && len > 0))
    {
        return -1;
    }
    if (sb->cap - sb->len <= len)
    {
        size_t ncap = (sb->cap > 0) ? sb->cap : 64;
        while (ncap - sb->len <= len)
        {
            ncap *= 2;
        }
        char *nb = (char *)realloc(sb->buf, ncap);
        if (nb == NULL)
        {
            return -1;
        }
        sb->buf = nb;
        sb->cap = ncap;
    }
    if (len > 0)
    {
        memcpy(sb->buf + sb->len, data, len);
        sb->len += len;
    }
    return 0;
}

/* REPLACE(src, from, to)：二进制全量非递归查找替换；from 为空时返回原串副本 */
static char *upd_replace_all(const char *src, const char *from, const char *to)
{
    if (src == NULL)
    {
        src = "";
    }
    if (from == NULL)
    {
        from = "";
    }
    if (to == NULL)
    {
        to = "";
    }
    size_t srclen = strlen(src);
    size_t flen = strlen(from);
    size_t tlen = strlen(to);
    if (flen == 0)
    {
        char *cp = (char *)malloc(srclen + 1);
        if (cp != NULL)
        {
            memcpy(cp, src, srclen + 1);
        }
        return cp;
    }
    upd_sb_t sb;
    memset(&sb, 0, sizeof(sb));
    size_t i = 0;
    while (i < srclen)
    {
        if (i + flen <= srclen && memcmp(src + i, from, flen) == 0)
        {
            if (upd_sb_append(&sb, to, tlen) != 0)
            {
                free(sb.buf);
                return NULL;
            }
            i += flen;
        }
        else
        {
            if (upd_sb_append(&sb, src + i, 1) != 0)
            {
                free(sb.buf);
                return NULL;
            }
            i++;
        }
    }
    if (upd_sb_append(&sb, "", 1) != 0) /* 追加结尾 NUL */
    {
        free(sb.buf);
        return NULL;
    }
    return sb.buf;
}

static char *upd_strdup(const char *s)
{
    if (s == NULL)
    {
        s = "";
    }
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p != NULL)
    {
        memcpy(p, s, n);
    }
    return p;
}

static void upd_free_vals(char *vals[], int n)
{
    if (vals == NULL)
    {
        return;
    }
    for (int i = 0; i < n; i++)
    {
        free(vals[i]);
        vals[i] = NULL;
    }
}

static int upd_col_is_numeric(const gcol_def_t *c)
{
    switch ((gcol_type_t)c->type)
    {
    case GCOL_DECIMAL:
    case GCOL_TINYINT:
    case GCOL_SMALLINT:
    case GCOL_INT:
    case GCOL_BIGINT:
        return 1;
    default:
        return 0;
    }
}

/* 数值列按数值比较（规范化后的 decimal/整型文本），其它列按字节比较 */
static int upd_cmp_values(const gcol_def_t *c, const char *a, const char *b)
{
    if (a == NULL)
    {
        a = "";
    }
    if (b == NULL)
    {
        b = "";
    }
    if (upd_col_is_numeric(c))
    {
        char *ea = NULL;
        char *eb = NULL;
        errno = 0;
        long double va = strtold(a, &ea);
        int oka = (ea != a && *ea == '\0' && errno != ERANGE);
        errno = 0;
        long double vb = strtold(b, &eb);
        int okb = (eb != b && *eb == '\0' && errno != ERANGE);
        if (oka && okb)
        {
            if (va < vb)
            {
                return -1;
            }
            if (va > vb)
            {
                return 1;
            }
            return 0;
        }
    }
    int cmp = strcmp(a, b);
    return (cmp < 0) ? -1 : (cmp > 0 ? 1 : 0);
}

static int upd_eval_pred(const table_schema_t *s, const upd_pred_t *p, int col,
                         char *const vals[], const int nulls[])
{
    if (p->is_null || p->sval == NULL)
    {
        return 0; /* SQL 中与 NULL 的比较结果为 UNKNOWN，不命中 */
    }
    if (col < 0 || col >= (int)s->ncols || nulls[col] || vals[col] == NULL)
    {
        return 0;
    }
    int cmp = upd_cmp_values(&s->cols[col], vals[col], p->sval);
    switch (p->op)
    {
    case FILT_EQ:
        return cmp == 0;
    case FILT_NE:
        return cmp != 0;
    case FILT_GT:
        return cmp > 0;
    case FILT_GE:
        return cmp >= 0;
    case FILT_LT:
        return cmp < 0;
    case FILT_LE:
        return cmp <= 0;
    default:
        return 0;
    }
}

/* 解码一行（定长或 vrow）为各列 NUL 结尾副本；nulls[i]=1 表示 NULL */
static int upd_extract_vrow(pager_t *pg, const table_schema_t *s, const unsigned char *row,
                            uint32_t row_len, char *vals[], int nulls[])
{
    vrow_row_t dec;
    memset(&dec, 0, sizeof(dec));
    if (row_v2_decode(pg, s, row, row_len, &dec) != 0)
    {
        row_v2_free(&dec);
        return -1;
    }
    int ncols = (int)s->ncols;
    int rc = 0;
    for (int i = 0; i < ncols; i++)
    {
        if (dec.cols[i].is_null)
        {
            nulls[i] = 1;
            vals[i] = NULL;
            continue;
        }
        char *cp = (char *)malloc((size_t)dec.cols[i].len + 1);
        if (cp == NULL)
        {
            rc = -1;
            break;
        }
        if (dec.cols[i].len > 0)
        {
            memcpy(cp, dec.cols[i].data, dec.cols[i].len);
        }
        cp[dec.cols[i].len] = '\0';
        vals[i] = cp;
        nulls[i] = 0;
    }
    row_v2_free(&dec);
    if (rc != 0)
    {
        upd_free_vals(vals, ncols);
    }
    return rc;
}

static int upd_extract_fixed(const table_schema_t *s, const unsigned char *row,
                             uint32_t row_size, char *vals[], int nulls[])
{
    uint32_t nm = (uint32_t)row[1] | ((uint32_t)row[2] << 8);
    int ncols = (int)s->ncols;
    for (int i = 0; i < ncols; i++)
    {
        if ((nm & (1u << i)) != 0)
        {
            nulls[i] = 1;
            vals[i] = NULL;
            continue;
        }
        const gcol_def_t *c = &s->cols[i];
        int w = schema_col_width(c);
        if (w <= 0 || c->off >= row_size)
        {
            upd_free_vals(vals, ncols);
            return -1;
        }
        uint32_t maxw = (uint32_t)w;
        if (c->off + maxw > row_size)
        {
            maxw = row_size - c->off;
        }
        const char *stored = (const char *)(row + c->off);
        size_t len = 0;
        while (len < maxw && stored[len] != '\0')
        {
            len++;
        }
        char *cp = (char *)malloc(len + 1);
        if (cp == NULL)
        {
            upd_free_vals(vals, ncols);
            return -1;
        }
        if (len > 0)
        {
            memcpy(cp, stored, len);
        }
        cp[len] = '\0';
        vals[i] = cp;
        nulls[i] = 0;
    }
    return 0;
}

typedef struct
{
    uint32_t page;
    uint16_t slot;
    unsigned char *row;
    uint32_t len;
} upd_match_t;

typedef struct
{
    upd_match_t *items;
    int n;
    int cap;
} upd_matches_t;

static void upd_matches_free(upd_matches_t *ms)
{
    if (ms == NULL)
    {
        return;
    }
    for (int i = 0; i < ms->n; i++)
    {
        free(ms->items[i].row);
    }
    free(ms->items);
    memset(ms, 0, sizeof(*ms));
}

static int upd_matches_push(upd_matches_t *ms, uint32_t page, uint16_t slot,
                            unsigned char *row, uint32_t len)
{
    if (ms->n >= ms->cap)
    {
        int ncap = (ms->cap > 0) ? ms->cap * 2 : 16;
        upd_match_t *ni = (upd_match_t *)realloc(ms->items, (size_t)ncap * sizeof(*ni));
        if (ni == NULL)
        {
            return -1;
        }
        ms->items = ni;
        ms->cap = ncap;
    }
    ms->items[ms->n].page = page;
    ms->items[ms->n].slot = slot;
    ms->items[ms->n].row = row;
    ms->items[ms->n].len = len;
    ms->n++;
    return 0;
}

/* 扫描整表并收集所有命中 WHERE 的行的记录副本（先扫描完再改，避免遍历中移动槽位） */
static int upd_collect_matches(pager_t *pg, const db_header_t *hdr, const table_schema_t *s,
                               const upd_pred_t *where, int nwhere, const int pred_cols[],
                               upd_matches_t *ms)
{
    int ncols = (int)s->ncols;
    if (hdr->row_size == 0)
    {
        vrow_scan_t it;
        if (vrow_scan_begin(&it, pg, hdr, s) != 0)
        {
            return -1;
        }
        for (;;)
        {
            const unsigned char *rp = NULL;
            uint32_t rlen = 0;
            uint32_t page = 0;
            uint16_t slot = 0;
            int nrc = vrow_scan_next(&it, &rp, &rlen, &page, &slot);
            if (nrc < 0)
            {
                return -1;
            }
            if (nrc == 1)
            {
                break;
            }
            unsigned char *copy = (unsigned char *)malloc(rlen);
            if (copy == NULL)
            {
                return -1;
            }
            memcpy(copy, rp, rlen);
            char *vals[GEN_MAX_COLS];
            int nulls[GEN_MAX_COLS];
            memset(vals, 0, sizeof(vals));
            memset(nulls, 0, sizeof(nulls));
            if (upd_extract_vrow(pg, s, copy, rlen, vals, nulls) != 0)
            {
                free(copy);
                return -1;
            }
            int match = 1;
            for (int pi = 0; pi < nwhere; pi++)
            {
                if (!upd_eval_pred(s, &where[pi], pred_cols[pi], vals, nulls))
                {
                    match = 0;
                    break;
                }
            }
            upd_free_vals(vals, ncols);
            if (match)
            {
                if (upd_matches_push(ms, page, slot, copy, rlen) != 0)
                {
                    free(copy);
                    return -1;
                }
            }
            else
            {
                free(copy);
            }
        }
        return 0;
    }

    uint32_t rpp = db_rows_per_page(hdr->row_size);
    uint32_t page = hdr->data_first;
    uint32_t guard = 0;
    while (page != 0)
    {
        if (++guard > 100000u)
        {
            return -1;
        }
        unsigned char *p = NULL;
        if (pg->get(pg, page, &p) != 0)
        {
            return -1;
        }
        const page_hdr_t *ph = page_hdr_c(p);
        if (ph->page_type != PT_DATA)
        {
            return -1;
        }
        uint32_t n = ph->n_slots;
        if (n > rpp)
        {
            return -1;
        }
        uint32_t next = ph->next_page;
        for (uint32_t si = 0; si < n; si++)
        {
            const unsigned char *row = p + PAGE_BODY_OFF + (size_t)si * hdr->row_size;
            if (row[0] != 1)
            {
                continue;
            }
            unsigned char *copy = (unsigned char *)malloc(hdr->row_size);
            if (copy == NULL)
            {
                return -1;
            }
            memcpy(copy, row, hdr->row_size);
            char *vals[GEN_MAX_COLS];
            int nulls[GEN_MAX_COLS];
            memset(vals, 0, sizeof(vals));
            memset(nulls, 0, sizeof(nulls));
            if (upd_extract_fixed(s, copy, hdr->row_size, vals, nulls) != 0)
            {
                free(copy);
                return -1;
            }
            int match = 1;
            for (int pi = 0; pi < nwhere; pi++)
            {
                if (!upd_eval_pred(s, &where[pi], pred_cols[pi], vals, nulls))
                {
                    match = 0;
                    break;
                }
            }
            upd_free_vals(vals, ncols);
            if (match)
            {
                if (upd_matches_push(ms, page, (uint16_t)si, copy, hdr->row_size) != 0)
                {
                    free(copy);
                    return -1;
                }
            }
            else
            {
                free(copy);
            }
        }
        page = next;
    }
    return 0;
}

/* 对单个命中行求值 SET、校验并写回；返回 0 成功，1 业务失败（err），-1 IO/锁失败 */
static int upd_apply_one(pager_t *pg, db_header_t *hdr, const table_schema_t *s,
                         const stmt_t *st, const int set_col[], const int repl_col[],
                         const char *now_buf, const upd_match_t *m,
                         char *err, size_t errcap)
{
    int ncols = (int)s->ncols;
    char *cur[GEN_MAX_COLS];
    int curnull[GEN_MAX_COLS];
    char *nv[GEN_MAX_COLS];
    int nnull[GEN_MAX_COLS];
    memset(cur, 0, sizeof(cur));
    memset(curnull, 0, sizeof(curnull));
    memset(nv, 0, sizeof(nv));
    memset(nnull, 0, sizeof(nnull));
    unsigned char *newrow = NULL;
    uint32_t newlen = 0;
    uint32_t oldheads[GEN_MAX_COLS];
    int nheads = 0;
    int rc = -1;

    int erc = (hdr->row_size == 0)
                  ? upd_extract_vrow(pg, s, m->row, m->len, cur, curnull)
                  : upd_extract_fixed(s, m->row, m->len, cur, curnull);
    if (erc != 0)
    {
        snprintf(err, errcap, "读取待更新行失败");
        goto out;
    }

    for (int i = 0; i < ncols; i++)
    {
        if (curnull[i])
        {
            nv[i] = NULL;
            nnull[i] = 1;
            continue;
        }
        nv[i] = upd_strdup(cur[i] != NULL ? cur[i] : "");
        if (nv[i] == NULL)
        {
            snprintf(err, errcap, "内存不足（UPDATE 值）");
            goto out;
        }
        nnull[i] = 0;
    }

    /* 按 SET 顺序依次求值（同一列多次赋值时后一次看到前一次结果） */
    for (int i = 0; i < st->nupd_set; i++)
    {
        int idx = set_col[i];
        const upd_expr_t *e = &st->upd_set[i];
        if (idx < 0 || idx >= ncols)
        {
            snprintf(err, errcap, "目标列下标非法");
            goto out;
        }
        if (e->kind == UEXPR_NULL)
        {
            free(nv[idx]);
            nv[idx] = NULL;
            nnull[idx] = 1;
            continue;
        }
        char *value = NULL;
        if (e->kind == UEXPR_REPLACE)
        {
            int src = repl_col[i];
            if (src < 0 || src >= ncols)
            {
                snprintf(err, errcap, "REPLACE 源列下标非法");
                goto out;
            }
            if (nnull[src])
            {
                /* MySQL：REPLACE(NULL, ...) 结果为 NULL */
                free(nv[idx]);
                nv[idx] = NULL;
                nnull[idx] = 1;
                continue;
            }
            value = upd_replace_all(nv[src], e->s1, e->s2);
        }
        else
        {
            const char *src = e->val_now ? now_buf : (e->val != NULL ? e->val : "");
            value = upd_strdup(src);
        }
        if (value == NULL)
        {
            snprintf(err, errcap, "内存不足（UPDATE 表达式求值）");
            goto out;
        }
        free(nv[idx]);
        nv[idx] = value;
        nnull[idx] = 0;
    }

    uint32_t null_mask = 0;
    for (int i = 0; i < ncols; i++)
    {
        if (nnull[i])
        {
            null_mask |= (1u << i);
        }
    }

    if (hdr->row_size == 0)
    {
        nheads = vrow_row_overflow_heads(s, m->row, m->len, oldheads, GEN_MAX_COLS);
        if (nheads < 0)
        {
            snprintf(err, errcap, "行记录损坏（溢出描述符非法）");
            goto out;
        }
        int erc2 = row_v2_encode(pg, hdr, s, (const char *const *)nv, null_mask, ncols,
                                 &newrow, &newlen, err, errcap);
        if (erc2 == 1)
        {
            rc = 1;
            goto out;
        }
        if (erc2 != 0)
        {
            snprintf(err, errcap, "编码变长行失败");
            goto out;
        }
        /* 删旧槽后插新记录：先试同页（通常可复用刚腾出的槽），放不下再找其它页/新页 */
        if (vpage_delete(pg, m->page, m->slot) != 0)
        {
            snprintf(err, errcap, "删除旧行槽位失败");
            goto out;
        }
        uint16_t newslot = 0;
        int reused = 0;
        int irc = vpage_insert(pg, m->page, newrow, newlen, &newslot, &reused);
        if (irc == 1)
        {
            int placed = 0;
            uint32_t p = hdr->data_first;
            uint32_t guard = 0;
            while (p != 0)
            {
                if (++guard > 100000u)
                {
                    snprintf(err, errcap, "数据页链异常");
                    goto out;
                }
                unsigned char *pp = NULL;
                if (pg->get(pg, p, &pp) != 0)
                {
                    snprintf(err, errcap, "读取数据页失败");
                    goto out;
                }
                uint32_t next = page_hdr_c(pp)->next_page;
                if (p != m->page)
                {
                    int r2 = vpage_insert(pg, p, newrow, newlen, &newslot, &reused);
                    if (r2 == 0)
                    {
                        placed = 1;
                        break;
                    }
                    if (r2 < 0)
                    {
                        snprintf(err, errcap, "插入更新行失败");
                        goto out;
                    }
                }
                p = next;
            }
            if (!placed)
            {
                uint32_t np = 0;
                if (db_data_page_new(pg, hdr, &np) != 0 || vpage_init(pg, np) != 0)
                {
                    snprintf(err, errcap, "分配新数据页失败");
                    goto out;
                }
                int r3 = vpage_insert(pg, np, newrow, newlen, &newslot, &reused);
                if (r3 != 0)
                {
                    snprintf(err, errcap, "新数据页插入更新行失败");
                    goto out;
                }
            }
        }
        else if (irc < 0)
        {
            snprintf(err, errcap, "插入更新行失败");
            goto out;
        }
        /* 新行已落位，回收旧行溢出页链（新行溢出页在编码时已单独分配，不会冲突） */
        for (int h = 0; h < nheads; h++)
        {
            if (ovf_free(pg, hdr, oldheads[h]) != 0)
            {
                snprintf(err, errcap, "回收旧溢出页失败");
                goto out;
            }
        }
    }
    else
    {
        unsigned char fixed[PAGE_BODY_SIZE];
        if (hdr->row_size > sizeof(fixed))
        {
            snprintf(err, errcap, "定长行宽超出页大小");
            goto out;
        }
        int erc2 = schema_encode_row(s, (const char *const *)nv, null_mask, ncols,
                                     fixed, sizeof(fixed), err, errcap);
        if (erc2 != 0)
        {
            rc = 1;
            goto out;
        }
        int64_t off = (int64_t)m->page * PAGE_SIZE + PAGE_BODY_OFF +
                      (int64_t)m->slot * hdr->row_size;
        if (pg->write(pg, off, fixed, hdr->row_size) != 0)
        {
            snprintf(err, errcap, "写入更新行失败");
            goto out;
        }
    }
    if (pg->log_dirty(pg) != 0)
    {
        snprintf(err, errcap, "更新日志写入失败");
        goto out;
    }
    rc = 0;

out:
    free(newrow);
    upd_free_vals(cur, ncols);
    upd_free_vals(nv, ncols);
    return rc;
}

static int server_genrow_update(pager_t *pg, db_header_t *hdr, const table_schema_t *s,
                                const stmt_t *st, int *affected_out,
                                char *err, size_t errcap)
{
    if (err != NULL && errcap > 0)
    {
        err[0] = '\0';
    }
    if (affected_out != NULL)
    {
        *affected_out = 0;
    }
    if (pg == NULL || hdr == NULL || s == NULL || st == NULL || affected_out == NULL ||
        s->magic != TABLE_SCHEMA_MAGIC)
    {
        snprintf(err, errcap, "更新参数非法");
        return -1;
    }
    if (hdr->row_size != s->row_size)
    {
        snprintf(err, errcap, "表元数据与 schema 行宽不一致");
        return -1;
    }
    int ncols = (int)s->ncols;
    if (ncols <= 0 || ncols > GEN_MAX_COLS)
    {
        snprintf(err, errcap, "列数非法");
        return -1;
    }

    int set_col[UPD_MAX_ASSIGN];
    int repl_col[UPD_MAX_ASSIGN];
    int pred_col[UPD_MAX_WHERE];
    for (int i = 0; i < st->nupd_set; i++)
    {
        set_col[i] = schema_col_index(s, st->upd_set_col[i]);
        if (set_col[i] < 0)
        {
            snprintf(err, errcap, "未知列: %s", st->upd_set_col[i]);
            return 1;
        }
        repl_col[i] = -1;
        if (st->upd_set[i].kind == UEXPR_REPLACE)
        {
            repl_col[i] = schema_col_index(s, st->upd_set[i].src_col);
            if (repl_col[i] < 0)
            {
                snprintf(err, errcap, "REPLACE 源列不存在: %s", st->upd_set[i].src_col);
                return 1;
            }
        }
    }
    for (int i = 0; i < st->nupd_where; i++)
    {
        pred_col[i] = schema_col_index(s, st->upd_where[i].col_name);
        if (pred_col[i] < 0)
        {
            snprintf(err, errcap, "WHERE 未知列: %s", st->upd_where[i].col_name);
            return 1;
        }
    }

    upd_matches_t ms;
    memset(&ms, 0, sizeof(ms));
    if (upd_collect_matches(pg, hdr, s, st->upd_where, st->nupd_where, pred_col, &ms) != 0)
    {
        upd_matches_free(&ms);
        snprintf(err, errcap, "扫描待更新行失败");
        return -1;
    }

    char now_buf[32];
    format_now_local(now_buf, sizeof(now_buf));
    int affected = 0;
    for (int i = 0; i < ms.n; i++)
    {
        int rc = upd_apply_one(pg, hdr, s, st, set_col, repl_col, now_buf, &ms.items[i],
                               err, errcap);
        if (rc != 0)
        {
            upd_matches_free(&ms);
            *affected_out = affected;
            return rc;
        }
        affected++;
    }
    upd_matches_free(&ms);
    *affected_out = affected;
    return 0;
}

static int upd_name_eq_ci(const char *a, const char *b)
{
    if (a == NULL || b == NULL)
    {
        return 0;
    }
    while (*a != '\0' && *b != '\0')
    {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
        {
            return 0;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* Phase 6：UPDATE 执行入口（schema 表走通用路径；旧式学生表转换后走 exec_update） */
static char *server_exec_update_stmt(const char *db_path, session_slot_t *sess, txn_t *txn,
                                     const stmt_t *st)
{
    const char *uname = (st->table[0] != '\0') ? st->table : "students";
    pager_t *upg = pager_open_txn(db_path, 1, txn);
    if (upg == NULL)
    {
        return json_err("打开数据文件失败");
    }
    db_lib_t ulib;
    db_table_t utbl;
    int trc = db_lib_load(upg, &ulib);
    if (trc == 0)
    {
        trc = db_table_lookup(upg, &ulib, uname, &utbl);
    }
    if (trc == 1)
    {
        upg->close(upg);
        return json_err("表不存在");
    }
    if (trc != 0)
    {
        upg->close(upg);
        return json_err("更新失败（读取表元数据错误）");
    }

    if (utbl.hdr.version != DB_TABLE_VERSION_SCHEMA)
    {
        upg->close(upg);
        /* 旧式 11 列学生表：还原成旧 stmt（stmt_parse_update 做列名/值校验与 assign 编码） */
        if (st->nupd_set != 1 || st->nupd_where != 1)
        {
            return json_err("旧式学生表 UPDATE 仅支持单列赋值 WHERE id = N");
        }
        const upd_expr_t *e = &st->upd_set[0];
        const upd_pred_t *p = &st->upd_where[0];
        if (e->kind != UEXPR_CONST || e->is_null || e->val_now || e->val == NULL ||
            p->is_null || !p->is_num || p->op != FILT_EQ || !upd_name_eq_ci(p->col_name, "id") ||
            p->sval == NULL)
        {
            return json_err("旧式学生表 UPDATE 仅支持 SET 列 = 常量 WHERE id = N");
        }
        stmt_t legacy;
        memset(&legacy, 0, sizeof(legacy));
        if (stmt_parse_update(p->sval, st->upd_set_col[0], e->val, &legacy) != 0)
        {
            return json_err("SQL 解析失败（UPDATE 列名或值不合法）");
        }
        snprintf(legacy.table, sizeof(legacy.table), "%s", st->table);
        int rc = exec_update(db_path, txn, &legacy);
        if (rc == 1)
        {
            return json_err("未找到该 ID 的行");
        }
        if (rc != 0)
        {
            int lock_fail = (lock_mgr_last_error()[0] != '\0');
            if (txn != NULL && txn->is_active(txn))
            {
                (void)txn->rollback(txn);
                sess->txn = NULL;
                return lock_fail ? json_err(lock_mgr_last_error())
                                 : json_err("更新失败，事务已回滚");
            }
            return json_db_err("更新失败");
        }
        rows_t r;
        memset(&r, 0, sizeof(r));
        return json_ok(&r, "已更新 1 行");
    }

    /* 通用 schema 表：自动提交时开启隐式事务，显式事务复用 sess->txn */
    txn_t *impl = NULL;
    txn_t *utxn = txn;
    if (utxn == NULL)
    {
        if (txn_begin(db_path, &impl) != 0)
        {
            upg->close(upg);
            return json_err("更新失败（开启隐式事务失败，活动事务槽位可能已满）");
        }
        utxn = impl;
        upg->close(upg);
        upg = pager_open_txn(db_path, 1, utxn);
        if (upg == NULL)
        {
            (void)impl->rollback(impl);
            return json_err("打开数据文件失败");
        }
    }

    table_schema_t usch;
    if (schema_load(upg, utbl.hdr.meta_page, &usch) != 0)
    {
        upg->close(upg);
        if (impl != NULL)
        {
            (void)impl->rollback(impl);
        }
        return json_err("表结构定义损坏");
    }

    char errmsg[512];
    errmsg[0] = '\0';
    int affected = 0;
    int urc = server_genrow_update(upg, &utbl.hdr, &usch, st, &affected, errmsg,
                                   sizeof(errmsg));
    upg->close(upg);

    if (urc == 0)
    {
        if (impl != NULL && impl->commit(impl) != 0)
        {
            return json_err("更新失败（提交隐式事务出错）");
        }
        rows_t r;
        memset(&r, 0, sizeof(r));
        char extra[64];
        snprintf(extra, sizeof(extra), "已更新 %d 行", affected);
        return json_ok(&r, extra);
    }

    int lock_fail = (lock_mgr_last_error()[0] != '\0');
    if (impl != NULL)
    {
        (void)impl->rollback(impl);
        char em[640];
        snprintf(em, sizeof(em), "更新失败：%s",
                 errmsg[0] != '\0' ? errmsg : "IO 错误");
        return lock_fail ? json_err(lock_mgr_last_error()) : json_err(em);
    }
    if (urc == 1 && affected == 0)
    {
        /* 尚未写入任何行：业务错误无需回滚显式事务 */
        char em[640];
        snprintf(em, sizeof(em), "更新失败：%s",
                 errmsg[0] != '\0' ? errmsg : "列/值不合法");
        return json_err(em);
    }
    if (txn != NULL && txn->is_active(txn))
    {
        (void)txn->rollback(txn);
        sess->txn = NULL;
    }
    if (lock_fail)
    {
        return json_err(lock_mgr_last_error());
    }
    if (urc == 1)
    {
        char em[640];
        snprintf(em, sizeof(em), "更新失败，事务已回滚：%s",
                 errmsg[0] != '\0' ? errmsg : "列/值不合法");
        return json_err(em);
    }
    return json_err("更新失败，事务已回滚");
}

/* ======================= Phase 7：通用表 SELECT 查询 ======================= */

typedef struct
{
    int is_agg;
    agg_func_t func;
    int col;                  /* 普通列 / 聚合参数列下标；-1=COUNT(*) */
    char label[96];
} genq_sel_t;

typedef struct
{
    int star;
    genq_sel_t sel[Q_MAX_SEL];
    int nsel;
    int has_agg;
    int has_order;
    int order_col;
    int order_desc;
    int has_limit;
    int limit;
    upd_pred_t preds[UPD_MAX_WHERE];
    int npred;
    char scratch[UPD_MAX_WHERE][64];
} genq_plan_t;

typedef struct
{
    char *vals[GEN_MAX_COLS];
    int nulls[GEN_MAX_COLS];
} genq_row_t;

static const char *genq_func_name(agg_func_t f)
{
    switch (f)
    {
    case AGG_COUNT: return "COUNT";
    case AGG_SUM:   return "SUM";
    case AGG_AVG:   return "AVG";
    case AGG_MIN:   return "MIN";
    case AGG_MAX:   return "MAX";
    default:        return "?";
    }
}

static void genq_agg_label(agg_func_t f, const char *col, char *out, size_t cap)
{
    snprintf(out, cap, "%s(%s)", genq_func_name(f),
             (col != NULL && col[0] != '\0') ? col : "*");
}

static int genq_sb_putn(upd_sb_t *sb, const char *s, size_t n)
{
    return upd_sb_append(sb, s, n);
}

static int genq_sb_puts(upd_sb_t *sb, const char *s)
{
    return upd_sb_append(sb, s, strlen(s));
}

static int genq_sb_putc(upd_sb_t *sb, char c)
{
    return upd_sb_append(sb, &c, 1);
}

static int genq_sb_nul(upd_sb_t *sb)
{
    char z = '\0';
    return upd_sb_append(sb, &z, 1);
}

/* CSV 字段转义（动态缓冲）：含 , " CR LF 时加双引号并双写引号 */
static int genq_csv_field(upd_sb_t *sb, const char *v)
{
    if (v == NULL)
    {
        return 0;
    }
    int need_q = 0;
    for (const char *p = v; *p != '\0'; p++)
    {
        if (*p == ',' || *p == '"' || *p == '\r' || *p == '\n')
        {
            need_q = 1;
            break;
        }
    }
    if (!need_q)
    {
        return genq_sb_puts(sb, v);
    }
    if (genq_sb_putc(sb, '"') != 0)
    {
        return -1;
    }
    for (const char *p = v; *p != '\0'; p++)
    {
        if (*p == '"')
        {
            if (genq_sb_putn(sb, "\"\"", 2) != 0)
            {
                return -1;
            }
        }
        else if (genq_sb_putc(sb, *p) != 0)
        {
            return -1;
        }
    }
    return genq_sb_putc(sb, '"');
}

static int genq_json_field(upd_sb_t *sb, const char *s)
{
    if (s == NULL)
    {
        s = "";
    }
    if (genq_sb_putc(sb, '"') != 0)
    {
        return -1;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++)
    {
        char tmp[8];
        switch (*p)
        {
        case '"':  if (genq_sb_putn(sb, "\\\"", 2) != 0) return -1; break;
        case '\\': if (genq_sb_putn(sb, "\\\\", 2) != 0) return -1; break;
        case '\n': if (genq_sb_putn(sb, "\\n", 2) != 0) return -1; break;
        case '\r': if (genq_sb_putn(sb, "\\r", 2) != 0) return -1; break;
        case '\t': if (genq_sb_putn(sb, "\\t", 2) != 0) return -1; break;
        default:
            if (*p < 0x20)
            {
                snprintf(tmp, sizeof(tmp), "\\u%04x", (unsigned)*p);
                if (genq_sb_puts(sb, tmp) != 0) return -1;
            }
            else if (genq_sb_putc(sb, (char)*p) != 0)
            {
                return -1;
            }
            break;
        }
    }
    return genq_sb_putc(sb, '"');
}

static int genq_col_is_int(const gcol_def_t *c)
{
    switch ((gcol_type_t)c->type)
    {
    case GCOL_TINYINT:
    case GCOL_SMALLINT:
    case GCOL_INT:
    case GCOL_BIGINT:
        return 1;
    default:
        return 0;
    }
}

static int genq_add_pred(genq_plan_t *pl, const table_schema_t *s, const upd_pred_t *p,
                         char *err, size_t errcap)
{
    if (pl->npred >= UPD_MAX_WHERE)
    {
        snprintf(err, errcap, "WHERE 条件过多");
        return 1;
    }
    int ci = schema_col_index(s, p->col_name);
    if (ci < 0)
    {
        snprintf(err, errcap, "WHERE 未知列: %s", p->col_name);
        return 1;
    }
    if (p->op == FILT_LIKE)
    {
        snprintf(err, errcap, "通用表查询暂不支持 LIKE");
        return 1;
    }
    pl->preds[pl->npred] = *p;
    pl->preds[pl->npred].col = ci;
    pl->npred++;
    return 0;
}

/* 按 schema 解析 SELECT 语句（兼容旧解析器已按学生列下标解析的 schema 查询） */
static int genq_build_plan(const table_schema_t *s, const stmt_t *st, genq_plan_t *pl,
                           char *err, size_t errcap)
{
    memset(pl, 0, sizeof(*pl));
    if (st->q_generic)
    {
        pl->star = st->q_star;
        int has_plain = 0;
        for (int i = 0; i < st->q_nsel; i++)
        {
            const q_sel_t *qs = &st->q_sel[i];
            if (pl->nsel >= Q_MAX_SEL)
            {
                snprintf(err, errcap, "SELECT 列数过多");
                return 1;
            }
            genq_sel_t *g = &pl->sel[pl->nsel];
            memset(g, 0, sizeof(*g));
            g->is_agg = qs->is_agg;
            g->func = qs->func;
            if (qs->is_agg)
            {
                if (qs->func == AGG_COUNT && qs->name[0] == '\0')
                {
                    g->col = -1;
                }
                else
                {
                    g->col = schema_col_index(s, qs->name);
                    if (g->col < 0)
                    {
                        snprintf(err, errcap, "聚合列不存在: %s", qs->name);
                        return 1;
                    }
                }
                genq_agg_label(qs->func, g->col >= 0 ? s->cols[g->col].name : "*",
                               g->label, sizeof(g->label));
                pl->has_agg = 1;
            }
            else
            {
                g->col = schema_col_index(s, qs->name);
                if (g->col < 0)
                {
                    snprintf(err, errcap, "未知列: %s", qs->name);
                    return 1;
                }
                snprintf(g->label, sizeof(g->label), "%s", s->cols[g->col].name);
                has_plain = 1;
            }
            pl->nsel++;
        }
        if (pl->nsel == 0 && !pl->star)
        {
            snprintf(err, errcap, "SELECT 列表为空");
            return 1;
        }
        if (pl->has_agg && has_plain)
        {
            snprintf(err, errcap, "聚合与普通列混用必须配合 GROUP BY（通用表暂不支持 GROUP BY）");
            return 1;
        }
        for (int i = 0; i < st->q_nwhere; i++)
        {
            if (genq_add_pred(pl, s, &st->q_where[i], err, errcap) != 0)
            {
                return 1;
            }
        }
        if (st->q_has_order)
        {
            pl->order_col = schema_col_index(s, st->q_order_col);
            if (pl->order_col < 0)
            {
                snprintf(err, errcap, "ORDER BY 未知列: %s", st->q_order_col);
                return 1;
            }
            pl->has_order = 1;
            pl->order_desc = st->q_order_desc;
        }
        pl->limit = st->q_limit;
        pl->has_limit = pl->limit > 0;
        return 0;
    }

    /* 旧解析器路径：列信息是学生表 11 列下标，反查列名再映射到 schema 列 */
    if (st->has_group || st->having.active)
    {
        snprintf(err, errcap, "通用表查询暂不支持 GROUP BY / HAVING");
        return 1;
    }
    if (st->distinct)
    {
        snprintf(err, errcap, "通用表查询暂不支持 DISTINCT");
        return 1;
    }
    if (st->is_aggregate)
    {
        int has_plain = 0;
        int nitems = st->nsel > 0 ? st->nsel : st->nagg;
        for (int i = 0; i < nitems; i++)
        {
            if (pl->nsel >= Q_MAX_SEL)
            {
                snprintf(err, errcap, "SELECT 列数过多");
                return 1;
            }
            genq_sel_t *g = &pl->sel[pl->nsel];
            memset(g, 0, sizeof(*g));
            if (st->nsel > 0 && !st->sel_is_agg[i])
            {
                int ci = st->sel_ref[i];
                const char *nm = stmt_col_name(ci);
                g->is_agg = 0;
                g->col = schema_col_index(s, nm);
                if (g->col < 0)
                {
                    snprintf(err, errcap, "未知列: %s", nm != NULL ? nm : "?");
                    return 1;
                }
                snprintf(g->label, sizeof(g->label), "%s", s->cols[g->col].name);
                has_plain = 1;
            }
            else
            {
                int ai = (st->nsel > 0) ? st->sel_ref[i] : i;
                if (ai < 0 || ai >= st->nagg)
                {
                    snprintf(err, errcap, "聚合项下标非法");
                    return 1;
                }
                g->is_agg = 1;
                g->func = st->agg_func[ai];
                int arg = st->agg_col[ai];
                if (g->func == AGG_COUNT && arg < 0)
                {
                    g->col = -1;
                }
                else
                {
                    const char *nm = stmt_col_name(arg);
                    g->col = schema_col_index(s, nm);
                    if (g->col < 0)
                    {
                        snprintf(err, errcap, "聚合列不存在（表无此列）: %s",
                                 nm != NULL ? nm : "?");
                        return 1;
                    }
                }
                genq_agg_label(g->func, g->col >= 0 ? s->cols[g->col].name : "*",
                               g->label, sizeof(g->label));
                pl->has_agg = 1;
            }
            pl->nsel++;
        }
        if (pl->has_agg && has_plain)
        {
            snprintf(err, errcap, "聚合与普通列混用必须配合 GROUP BY（通用表暂不支持 GROUP BY）");
            return 1;
        }
    }
    else
    {
        if (st->nproj > 0)
        {
            for (int i = 0; i < st->nproj; i++)
            {
                const char *nm = stmt_col_name(st->proj[i]);
                if (pl->nsel >= Q_MAX_SEL)
                {
                    snprintf(err, errcap, "SELECT 列数过多");
                    return 1;
                }
                genq_sel_t *g = &pl->sel[pl->nsel];
                memset(g, 0, sizeof(*g));
                g->is_agg = 0;
                g->col = schema_col_index(s, nm);
                if (g->col < 0)
                {
                    snprintf(err, errcap, "未知列: %s", nm != NULL ? nm : "?");
                    return 1;
                }
                snprintf(g->label, sizeof(g->label), "%s", s->cols[g->col].name);
                pl->nsel++;
            }
        }
        else
        {
            pl->star = 1;
        }
    }

    if (st->is_filter)
    {
        if (pl->npred >= UPD_MAX_WHERE)
        {
            snprintf(err, errcap, "WHERE 条件过多");
            return 1;
        }
        const char *nm = stmt_col_name(st->filter_col);
        upd_pred_t *p = &pl->preds[pl->npred];
        memset(p, 0, sizeof(*p));
        snprintf(p->col_name, sizeof(p->col_name), "%s", nm != NULL ? nm : "");
        p->op = st->filter_op;
        if (stmt_col_is_int(st->filter_col))
        {
            snprintf(pl->scratch[pl->npred], sizeof(pl->scratch[pl->npred]),
                     "%lld", (long long)st->filter_int);
            p->sval = pl->scratch[pl->npred];
            p->is_num = 1;
            p->ival = st->filter_int;
        }
        else
        {
            p->sval = (char *)st->filter_str;
        }
        if (genq_add_pred(pl, s, p, err, errcap) != 0)
        {
            return 1;
        }
    }
    else if (st->has_where)
    {
        if (st->is_range)
        {
            if (pl->npred + (st->has_hi ? 2 : 1) > UPD_MAX_WHERE)
            {
                snprintf(err, errcap, "WHERE 条件过多");
                return 1;
            }
            upd_pred_t *p = &pl->preds[pl->npred];
            memset(p, 0, sizeof(*p));
            snprintf(p->col_name, sizeof(p->col_name), "id");
            p->op = FILT_GE;
            snprintf(pl->scratch[pl->npred], sizeof(pl->scratch[pl->npred]),
                     "%lld", (long long)st->qid);
            p->sval = pl->scratch[pl->npred];
            if (genq_add_pred(pl, s, p, err, errcap) != 0)
            {
                return 1;
            }
            if (st->has_hi)
            {
                int si = pl->npred;
                p = &pl->preds[pl->npred];
                memset(p, 0, sizeof(*p));
                snprintf(p->col_name, sizeof(p->col_name), "id");
                p->op = FILT_LE;
                snprintf(pl->scratch[si], sizeof(pl->scratch[si]),
                         "%lld", (long long)st->qid_hi);
                p->sval = pl->scratch[si];
                if (genq_add_pred(pl, s, p, err, errcap) != 0)
                {
                    return 1;
                }
            }
        }
        else
        {
            if (pl->npred >= UPD_MAX_WHERE)
            {
                snprintf(err, errcap, "WHERE 条件过多");
                return 1;
            }
            upd_pred_t *p = &pl->preds[pl->npred];
            memset(p, 0, sizeof(*p));
            snprintf(p->col_name, sizeof(p->col_name), "id");
            p->op = FILT_EQ;
            snprintf(pl->scratch[pl->npred], sizeof(pl->scratch[pl->npred]),
                     "%lld", (long long)st->qid);
            p->sval = pl->scratch[pl->npred];
            if (genq_add_pred(pl, s, p, err, errcap) != 0)
            {
                return 1;
            }
        }
    }
    if (st->has_pred2)
    {
        if (st->or_flag)
        {
            snprintf(err, errcap, "通用表查询 WHERE 仅支持 AND");
            return 1;
        }
        if (pl->npred >= UPD_MAX_WHERE)
        {
            snprintf(err, errcap, "WHERE 条件过多");
            return 1;
        }
        const char *nm = stmt_col_name(st->pred2.col);
        upd_pred_t *p = &pl->preds[pl->npred];
        memset(p, 0, sizeof(*p));
        snprintf(p->col_name, sizeof(p->col_name), "%s", nm != NULL ? nm : "");
        p->op = st->pred2.op;
        if (stmt_col_is_int(st->pred2.col))
        {
            snprintf(pl->scratch[pl->npred], sizeof(pl->scratch[pl->npred]),
                     "%lld", (long long)st->pred2.ival);
            p->sval = pl->scratch[pl->npred];
            p->is_num = 1;
            p->ival = st->pred2.ival;
        }
        else
        {
            p->sval = (char *)st->pred2.sval;
        }
        if (genq_add_pred(pl, s, p, err, errcap) != 0)
        {
            return 1;
        }
    }
    if (st->has_order)
    {
        if (st->order_is_agg)
        {
            snprintf(err, errcap, "通用表查询不支持聚合 ORDER BY");
            return 1;
        }
        const char *nm = stmt_col_name(st->order_col);
        pl->order_col = schema_col_index(s, nm);
        if (pl->order_col < 0)
        {
            snprintf(err, errcap, "ORDER BY 未知列: %s", nm != NULL ? nm : "?");
            return 1;
        }
        pl->has_order = 1;
        pl->order_desc = st->order_desc;
    }
    pl->limit = st->limit;
    pl->has_limit = pl->limit > 0;
    return 0;
}

static int genq_decode_match(pager_t *pg, const table_schema_t *s, const db_header_t *hdr,
                             const upd_match_t *m, genq_row_t *row)
{
    memset(row, 0, sizeof(*row));
    if (hdr->row_size == 0)
    {
        return upd_extract_vrow(pg, s, m->row, m->len, row->vals, row->nulls);
    }
    return upd_extract_fixed(s, m->row, m->len, row->vals, row->nulls);
}

static int genq_row_cmp(const table_schema_t *s, int col, const genq_row_t *a,
                        const genq_row_t *b)
{
    int an = a->nulls[col];
    int bn = b->nulls[col];
    if (an || bn)
    {
        if (an && bn)
        {
            return 0;
        }
        return an ? -1 : 1;
    }
    return upd_cmp_values(&s->cols[col], a->vals[col], b->vals[col]);
}

static void genq_sort_rows(const table_schema_t *s, const genq_plan_t *pl,
                           genq_row_t *rows, int n)
{
    if (!pl->has_order || n < 2)
    {
        return;
    }
    for (int i = 1; i < n; i++)
    {
        genq_row_t key = rows[i];
        int j = i - 1;
        while (j >= 0)
        {
            int c = genq_row_cmp(s, pl->order_col, &rows[j], &key);
            if (pl->order_desc)
            {
                c = -c;
            }
            if (c <= 0)
            {
                break;
            }
            rows[j + 1] = rows[j];
            j--;
        }
        rows[j + 1] = key;
    }
}

static int genq_format_row(upd_sb_t *sb, const table_schema_t *s, const genq_plan_t *pl,
                           const genq_row_t *row)
{
    sb->len = 0;
    if (pl->star)
    {
        for (int i = 0; i < (int)s->ncols; i++)
        {
            if (i > 0 && genq_sb_putc(sb, ',') != 0)
            {
                return -1;
            }
            if (!row->nulls[i] && genq_csv_field(sb, row->vals[i]) != 0)
            {
                return -1;
            }
        }
    }
    else
    {
        for (int i = 0; i < pl->nsel; i++)
        {
            if (i > 0 && genq_sb_putc(sb, ',') != 0)
            {
                return -1;
            }
            int col = pl->sel[i].col;
            if (col >= 0 && col < (int)s->ncols && !row->nulls[col] &&
                genq_csv_field(sb, row->vals[col]) != 0)
            {
                return -1;
            }
        }
    }
    return genq_sb_nul(sb);
}

typedef struct
{
    agg_func_t func;
    int col;
    unsigned long long count;
    long double sum;
    unsigned long long nsum;
    int has_best;
    char *best;
} genq_acc_t;

static void genq_accs_free(genq_acc_t *accs, int n)
{
    for (int i = 0; i < n; i++)
    {
        free(accs[i].best);
        accs[i].best = NULL;
    }
}

static int genq_acc_update(const table_schema_t *s, genq_acc_t *a, const genq_row_t *row)
{
    if (a->func == AGG_COUNT)
    {
        if (a->col < 0 || !row->nulls[a->col])
        {
            a->count++;
        }
        return 0;
    }
    int col = a->col;
    if (col < 0 || col >= (int)s->ncols || row->nulls[col] || row->vals[col] == NULL)
    {
        return 0;
    }
    const char *v = row->vals[col];
    if (a->func == AGG_SUM || a->func == AGG_AVG)
    {
        char *end = NULL;
        errno = 0;
        long double num = strtold(v, &end);
        if (end != v && *end == '\0' && errno != ERANGE)
        {
            a->sum += num;
            a->nsum++;
        }
        return 0;
    }
    if (a->func == AGG_MIN || a->func == AGG_MAX)
    {
        int take = 0;
        if (!a->has_best)
        {
            take = 1;
        }
        else
        {
            int c = upd_cmp_values(&s->cols[col], v, a->best);
            take = (a->func == AGG_MIN) ? (c < 0) : (c > 0);
        }
        if (take)
        {
            char *dup = upd_strdup(v);
            if (dup == NULL)
            {
                return -1;
            }
            free(a->best);
            a->best = dup;
            a->has_best = 1;
        }
    }
    return 0;
}

static int genq_acc_format(upd_sb_t *sb, const table_schema_t *s, const genq_acc_t *a)
{
    char tmp[128];
    tmp[0] = '\0';
    switch (a->func)
    {
    case AGG_COUNT:
        snprintf(tmp, sizeof(tmp), "%llu", a->count);
        break;
    case AGG_SUM:
        if (a->nsum > 0)
        {
            if (a->col >= 0 && genq_col_is_int(&s->cols[a->col]))
            {
                snprintf(tmp, sizeof(tmp), "%lld", (long long)a->sum);
            }
            else
            {
                snprintf(tmp, sizeof(tmp), "%.2Lf", a->sum);
            }
        }
        break;
    case AGG_AVG:
        if (a->nsum > 0)
        {
            snprintf(tmp, sizeof(tmp), "%.2Lf", a->sum / (long double)a->nsum);
        }
        break;
    case AGG_MIN:
    case AGG_MAX:
        if (a->has_best)
        {
            return genq_csv_field(sb, a->best);
        }
        break;
    default:
        break;
    }
    return genq_sb_puts(sb, tmp);
}

static char *genq_columns_json(const table_schema_t *s, const genq_plan_t *pl)
{
    upd_sb_t sb;
    memset(&sb, 0, sizeof(sb));
    if (genq_sb_putc(&sb, '[') != 0)
    {
        free(sb.buf);
        return NULL;
    }
    if (pl->star)
    {
        for (int i = 0; i < (int)s->ncols; i++)
        {
            if (i > 0 && genq_sb_putc(&sb, ',') != 0)
            {
                free(sb.buf);
                return NULL;
            }
            if (genq_json_field(&sb, s->cols[i].name) != 0)
            {
                free(sb.buf);
                return NULL;
            }
        }
    }
    else
    {
        for (int i = 0; i < pl->nsel; i++)
        {
            if (i > 0 && genq_sb_putc(&sb, ',') != 0)
            {
                free(sb.buf);
                return NULL;
            }
            if (genq_json_field(&sb, pl->sel[i].label) != 0)
            {
                free(sb.buf);
                return NULL;
            }
        }
    }
    if (genq_sb_putc(&sb, ']') != 0 || genq_sb_nul(&sb) != 0)
    {
        free(sb.buf);
        return NULL;
    }
    return sb.buf;
}

/* 构建 EXPLAIN 简易计划（通用表路径） */
static char *genq_explain_response(const table_schema_t *s, const stmt_t *st,
                                   const genq_plan_t *pl)
{
    rows_t r;
    memset(&r, 0, sizeof(r));
    char line[256];
    snprintf(line, sizeof(line), "SCAN %s (%s, %d cols)",
             st->table[0] != '\0' ? st->table : "students",
             s->row_size == 0 ? "vrow" : "fixed", (int)s->ncols);
    if (rows_push(&r, line) != 0)
    {
        free(r.buf);
        return NULL;
    }
    snprintf(line, sizeof(line), "WHERE predicates=%d (AND)", pl->npred);
    if (rows_push(&r, line) != 0)
    {
        free(r.buf);
        return NULL;
    }
    snprintf(line, sizeof(line), "PROJECT %s (%d items)", pl->star ? "*" : "expr", pl->star ? (int)s->ncols : pl->nsel);
    if (rows_push(&r, line) != 0)
    {
        free(r.buf);
        return NULL;
    }
    if (pl->has_agg)
    {
        snprintf(line, sizeof(line), "AGGREGATE");
        if (rows_push(&r, line) != 0)
        {
            free(r.buf);
            return NULL;
        }
    }
    if (pl->has_order)
    {
        snprintf(line, sizeof(line), "SORT %s %s", s->cols[pl->order_col].name,
                 pl->order_desc ? "DESC" : "ASC");
        if (rows_push(&r, line) != 0)
        {
            free(r.buf);
            return NULL;
        }
    }
    if (pl->has_limit)
    {
        snprintf(line, sizeof(line), "LIMIT %d", pl->limit);
        if (rows_push(&r, line) != 0)
        {
            free(r.buf);
            return NULL;
        }
    }
    char *out = json_ok_cols(&r, NULL, "[\"QUERY PLAN\"]");
    free(r.buf);
    return out;
}

static char *server_exec_schema_query(pager_t *pg, const db_header_t *hdr,
                                      const table_schema_t *s, const stmt_t *st,
                                      struct timespec t0)
{
    char err[256];
    err[0] = '\0';
    genq_plan_t pl;
    if (genq_build_plan(s, st, &pl, err, sizeof(err)) != 0)
    {
        return json_err(err);
    }
    if (st->explain)
    {
        char *ex = genq_explain_response(s, st, &pl);
        return (ex != NULL) ? ex : json_err("内存不足");
    }

    int pred_cols[UPD_MAX_WHERE];
    for (int i = 0; i < pl.npred; i++)
    {
        pred_cols[i] = pl.preds[i].col;
    }
    upd_matches_t ms;
    memset(&ms, 0, sizeof(ms));
    if (upd_collect_matches(pg, hdr, s, pl.preds, pl.npred, pred_cols, &ms) != 0)
    {
        upd_matches_free(&ms);
        return json_db_err("通用表查询失败（扫描行失败）");
    }

    rows_t rows;
    memset(&rows, 0, sizeof(rows));
    upd_sb_t sb;
    memset(&sb, 0, sizeof(sb));
    char *cols_json = NULL;
    char *out = NULL;

    if (pl.has_agg)
    {
        genq_acc_t accs[Q_MAX_SEL];
        memset(accs, 0, sizeof(accs));
        for (int i = 0; i < pl.nsel; i++)
        {
            accs[i].func = pl.sel[i].func;
            accs[i].col = pl.sel[i].col;
        }
        for (int i = 0; i < ms.n; i++)
        {
            genq_row_t row;
            if (genq_decode_match(pg, s, hdr, &ms.items[i], &row) != 0)
            {
                genq_accs_free(accs, pl.nsel);
                upd_matches_free(&ms);
                free(rows.buf);
                free(sb.buf);
                return json_db_err("通用表查询失败（解码行失败）");
            }
            for (int k = 0; k < pl.nsel; k++)
            {
                if (genq_acc_update(s, &accs[k], &row) != 0)
                {
                    upd_free_vals(row.vals, (int)s->ncols);
                    genq_accs_free(accs, pl.nsel);
                    upd_matches_free(&ms);
                    free(rows.buf);
                    free(sb.buf);
                    return json_err("内存不足");
                }
            }
            upd_free_vals(row.vals, (int)s->ncols);
        }
        sb.len = 0;
        for (int i = 0; i < pl.nsel; i++)
        {
            if (i > 0 && genq_sb_putc(&sb, ',') != 0)
            {
                goto oom;
            }
            if (genq_acc_format(&sb, s, &accs[i]) != 0)
            {
                goto oom;
            }
        }
        if (genq_sb_nul(&sb) != 0)
        {
            goto oom;
        }
        if (ms.n > 0 || pl.nsel > 0)
        {
            if (rows_push(&rows, sb.buf) != 0)
            {
                goto oom;
            }
        }
        genq_accs_free(accs, pl.nsel);
    }
    else
    {
        genq_row_t *qrows = NULL;
        if (ms.n > 0)
        {
            qrows = (genq_row_t *)calloc((size_t)ms.n, sizeof(*qrows));
            if (qrows == NULL)
            {
                goto oom;
            }
        }
        int nr = 0;
        for (int i = 0; i < ms.n; i++)
        {
            if (genq_decode_match(pg, s, hdr, &ms.items[i], &qrows[nr]) != 0)
            {
                for (int k = 0; k < nr; k++)
                {
                    upd_free_vals(qrows[k].vals, (int)s->ncols);
                }
                free(qrows);
                goto oom;
            }
            nr++;
        }
        genq_sort_rows(s, &pl, qrows, nr);
        for (int i = 0; i < nr; i++)
        {
            if (pl.has_limit && i >= pl.limit)
            {
                break;
            }
            if (genq_format_row(&sb, s, &pl, &qrows[i]) != 0 ||
                rows_push(&rows, sb.buf) != 0)
            {
                for (int k = 0; k < nr; k++)
                {
                    upd_free_vals(qrows[k].vals, (int)s->ncols);
                }
                free(qrows);
                goto oom;
            }
        }
        for (int k = 0; k < nr; k++)
        {
            upd_free_vals(qrows[k].vals, (int)s->ncols);
        }
        free(qrows);
    }

    cols_json = genq_columns_json(s, &pl);
    if (cols_json == NULL)
    {
        goto oom;
    }
    {
        struct timespec t1;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double ms_time = (t1.tv_sec - t0.tv_sec) * 1000.0 +
                         (t1.tv_nsec - t0.tv_nsec) / 1e6;
        char extra[80];
        snprintf(extra, sizeof(extra), "查询用时 %.3f ms", ms_time);
        out = json_ok_cols(&rows, extra, cols_json);
        if (out == NULL)
        {
            goto oom;
        }
    }
    free(cols_json);
    free(sb.buf);
    free(rows.buf);
    upd_matches_free(&ms);
    return out;

oom:
    free(cols_json);
    free(sb.buf);
    free(rows.buf);
    upd_matches_free(&ms);
    (void)s;
    return json_err("内存不足");
}

static char *server_exec_sql_locked(server_t *server, const char *sql,
                                    session_slot_t *sess)
{
    stmt_t st;
    memset(&st, 0, sizeof(st));
    if (sql_parse(sql, &st) != 0)
    {
        stmt_free(&st);
        return json_err("SQL 解析失败（支持 SELECT/INSERT/UPDATE/DELETE/SHOW/USE/SET/CREATE/DROP/DESCRIBE/BEGIN/COMMIT/ROLLBACK/SAVEPOINT/RELEASE/CHECKPOINT）");
    }

    /* 不依赖当前库的全局语句：SHOW DATABASES / CREATE DATABASE */
    if (st.type == STMT_SHOW_DATABASES)
    {
        rows_t r;
        memset(&r, 0, sizeof(r));
        char dbs[64][64];
        int dn = list_databases(server, dbs, 64);
        for (int i = 0; i < dn; i++)
        {
            if (rows_push(&r, dbs[i]) != 0)
            {
                free(r.buf);
                return json_err("内存不足");
            }
        }
        char *out = json_ok_cols(&r, NULL, "[\"Database\"]");
        free(r.buf);
        return (out != NULL) ? out : json_err("内存不足");
    }

    /* 多库 / 会话设置语句 */
    if (st.type == STMT_CREATE_DB)
    {
        if (sess->txn != NULL)
        {
            return json_err("事务内不支持 CREATE DATABASE，请先 COMMIT 或 ROLLBACK");
        }
        char target[PATH_CAP + 128];
        if (db_path_of_name(server, st.db_name, target, sizeof(target)) != 0)
        {
            return json_err("数据库路径过长");
        }
        FILE *chk = fopen(target, "rb");
        int exists = (chk != NULL);
        if (chk != NULL)
        {
            fclose(chk);
        }
        rows_t r;
        memset(&r, 0, sizeof(r));
        if (exists)
        {
            if (st.if_not_exists)
            {
                char extra[128];
                snprintf(extra, sizeof(extra), "数据库 %s 已存在，IF NOT EXISTS 跳过", st.db_name);
                return json_ok(&r, extra);
            }
            return json_err("数据库已存在");
        }
        pager_t *npg = pager_create(target);
        if (npg == NULL)
        {
            return json_err("创建数据库失败（无法创建数据文件）");
        }
        pager_disable_redo(npg);
        int nrc = db_lib_init(npg);
        if (nrc == 0)
        {
            nrc = npg->flush(npg);
        }
        npg->close(npg);
        if (nrc != 0 || redo_reset_db(target) != 0)
        {
            remove(target);
            return json_err("创建数据库失败（初始化库头或日志出错）");
        }
        char extra[160];
        snprintf(extra, sizeof(extra), "已创建数据库 %s", st.db_name);
        return json_ok(&r, extra);
    }
    if (st.type == STMT_USE)
    {
        if (sess->txn != NULL)
        {
            return json_err("事务内不支持 USE，请先 COMMIT 或 ROLLBACK");
        }
        char target[PATH_CAP + 128];
        if (db_path_of_name(server, st.db_name, target, sizeof(target)) != 0)
        {
            return json_err("数据库路径过长");
        }
        FILE *chk = fopen(target, "rb");
        if (chk == NULL)
        {
            return json_err("数据库不存在");
        }
        fclose(chk);
        if (server_ensure_recovered(server, st.db_name, target) != 0)
        {
            return json_err("数据库恢复失败（Redo/Undo 日志损坏或 IO 错误）");
        }
        snprintf(sess->current_db, sizeof(sess->current_db), "%s", st.db_name);
        rows_t r;
        memset(&r, 0, sizeof(r));
        char extra[160];
        snprintf(extra, sizeof(extra), "已切换到数据库 %s", st.db_name);
        return json_ok(&r, extra);
    }
    if (st.type == STMT_SET)
    {
        rows_t r;
        memset(&r, 0, sizeof(r));
        char extra[160];
        snprintf(extra, sizeof(extra), "已设置 %s = %s（会话级）", st.set_name, st.set_val);
        return json_ok(&r, extra);
    }

    /* 以下语句需要当前库：会话未 USE 且启动未指定 --db 时拒绝 */
    const char *db_name = effective_db_name(server, sess);
    if (db_name == NULL || db_name[0] == '\0')
    {
        return json_err("未选择数据库，请先执行 USE <库名>（或启动服务时用 --db <库名> 指定初始库）");
    }
    char db_path_buf[PATH_CAP + 128];
    if (resolve_db_path(server, sess, db_path_buf, sizeof(db_path_buf)) != 0)
    {
        return json_err("数据库路径过长");
    }
    const char *db_path = db_path_buf;
    if (server_ensure_recovered(server, db_name, db_path) != 0)
    {
        return json_err("数据库恢复失败（Redo/Undo 日志损坏或 IO 错误）");
    }

    /* 显式 CHECKPOINT：刷脏页、写检查点并在无活动事务时压缩 redo */
    if (st.type == STMT_CHECKPOINT)
    {
        if (sess->txn != NULL)
        {
            return json_err("事务内不支持 CHECKPOINT，请先 COMMIT 或 ROLLBACK");
        }
        rows_t r;
        memset(&r, 0, sizeof(r));
        if (redo_checkpoint(db_path) != 0)
        {
            return json_err("检查点失败（刷脏页或压缩 redo 日志出错）");
        }
        return json_ok(&r, "检查点已完成");
    }

    /* 事务控制语句：句柄保存在当前会话槽里 */
    if (st.type == STMT_BEGIN || st.type == STMT_COMMIT ||
        st.type == STMT_ROLLBACK || st.type == STMT_SAVEPOINT ||
        st.type == STMT_ROLLBACK_TO || st.type == STMT_RELEASE_SAVEPOINT)
    {
        rows_t r;
        memset(&r, 0, sizeof(r));
        if (st.type == STMT_BEGIN)
        {
            if (sess->txn != NULL)
            {
                return json_err("当前会话已有活动事务，请先 COMMIT 或 ROLLBACK");
            }
            txn_t *nt = NULL;
            int rc = txn_begin(db_path, &nt);
            if (rc == 1)
            {
                return json_err("活动事务数量已达上限（8 个），请先提交或回滚其它事务");
            }
            if (rc != 0)
            {
                return json_err("开启事务失败（检查 Redo/Undo 日志或磁盘权限）");
            }
            sess->txn = nt;
            return json_ok(&r, "事务已开始");
        }
        if (sess->txn == NULL)
        {
            return json_err("没有活动事务");
        }
        if (st.type == STMT_COMMIT)
        {
            int rc = sess->txn->commit(sess->txn);
            if (rc == 1)
            {
                sess->txn = NULL;
                return json_err("没有活动事务");
            }
            if (rc != 0)
            {
                /* 提交失败时事务仍活动，句柄保留供 ROLLBACK */
                return json_err("提交失败（COMMIT 日志未写成功，事务仍可 ROLLBACK）");
            }
            sess->txn = NULL;
            return json_ok(&r, "已提交");
        }
        if (st.type == STMT_SAVEPOINT)
        {
            int rc = sess->txn->savepoint(sess->txn, st.savepoint);
            if (rc != 0)
            {
                return json_err(rc == 1 ? "保存点名称无效或数量已达上限（32 个）"
                                        : "创建保存点失败（IO 错误）");
            }
            return json_ok(&r, "保存点已创建");
        }
        if (st.type == STMT_ROLLBACK_TO)
        {
            int rc = sess->txn->rollback_to(sess->txn, st.savepoint);
            if (rc == 1)
            {
                return json_err("保存点不存在");
            }
            if (rc != 0)
            {
                return json_err("回滚到保存点过程中出现 IO 错误，可继续 ROLLBACK 整个事务");
            }
            return json_ok(&r, "已回滚到保存点");
        }
        if (st.type == STMT_RELEASE_SAVEPOINT)
        {
            int rc = sess->txn->release_savepoint(sess->txn, st.savepoint);
            if (rc == 1)
            {
                return json_err("保存点不存在");
            }
            return json_ok(&r, "保存点已释放");
        }
        {
            int rc = sess->txn->rollback(sess->txn);
            sess->txn = NULL; /* txn_rollback 无论成败都释放句柄 */
            if (rc == 1)
            {
                return json_err("没有活动事务");
            }
            if (rc != 0)
            {
                return json_err("回滚过程中出现 IO 错误，重启后会按 Undo 前像恢复");
            }
            return json_ok(&r, "已回滚");
        }
    }

    txn_t *txn = sess->txn;

    /* DDL 涉及目录页/文件增长，教学版不允许混在 DML 事务里 */
    if ((txn != NULL && txn->is_active(txn)) &&
        (st.type == STMT_CREATE_TABLE || st.type == STMT_DROP_TABLE))
    {
        return json_err("事务内不支持 CREATE/DROP TABLE，请先 COMMIT 或 ROLLBACK");
    }
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    struct timespec t1;
    double ms = 0;

    if (st.type == STMT_QUERY)
    {
        /* Phase 7：schema 表（v4.7 自定义列 / vrow）的 SELECT 统一走通用查询执行器：
         * 支持 * / 投影 / WHERE AND / 聚合 / ORDER BY / LIMIT / EXPLAIN。
         * 非 schema 表（旧式 11 列学生表及无列定义旧表）继续走原执行器。 */
        {
            const char *gname = (st.table[0] != '\0') ? st.table : "students";
            pager_t *gpg = pager_open_txn(db_path, 0, txn);
            if (gpg == NULL)
            {
                if (st.q_generic)
                {
                    return json_err("打开数据文件失败");
                }
            }
            else
            {
                db_lib_t glib;
                db_table_t gtbl;
                int trc = db_lib_load(gpg, &glib);
                if (trc == 0)
                {
                    trc = db_table_lookup(gpg, &glib, gname, &gtbl);
                }
                if (trc == 0 && gtbl.hdr.version == DB_TABLE_VERSION_SCHEMA)
                {
                    table_schema_t gsch;
                    if (schema_load(gpg, gtbl.hdr.meta_page, &gsch) != 0)
                    {
                        gpg->close(gpg);
                        return json_db_err("表结构定义损坏");
                    }
                    char *resp = server_exec_schema_query(gpg, &gtbl.hdr, &gsch, &st, t0);
                    gpg->close(gpg);
                    return resp;
                }
                gpg->close(gpg);
                if (st.q_generic)
                {
                    if (trc == 1)
                    {
                        return json_err("表不存在");
                    }
                    return json_err("未知列（目标表不是自定义列 schema 表）");
                }
            }
        }

        /* EXPLAIN：只生成计划，不执行 */
        if (st.explain)
        {
            rows_t pr;
            memset(&pr, 0, sizeof(pr));
            if (explain_build(&st, &pr) != 0)
            {
                free(pr.buf);
                return json_err("内存不足");
            }
            char *out = json_ok_cols(&pr, NULL, "[\"QUERY PLAN\"]");
            free(pr.buf);
            return (out != NULL) ? out : json_err("内存不足");
        }

        /* 聚合 / GROUP BY：每组一行（无分组时单行，HAVING 可过滤为 0 行） */
        if (st.is_aggregate)
        {
            rows_t ar;
            memset(&ar, 0, sizeof(ar));
            int arc = exec_aggregate_cb(db_path, txn, &st, t0, agg_csv_push, &ar);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            ms = (t1.tv_sec - t0.tv_sec) * 1000.0 +
                 (t1.tv_nsec - t0.tv_nsec) / 1e6;
            if (arc != 0)
            {
                free(ar.buf);
                return json_db_err("聚合查询失败（表不存在 / 索引损坏 / IO 错误）");
            }
            char *cols = agg_columns_json_alloc(&st);
            if (cols == NULL)
            {
                free(ar.buf);
                return json_err("内存不足");
            }
            char extra[80];
            snprintf(extra, sizeof(extra), "%s查询用时 %.3f ms",
                     st.has_group ? "分组聚合" : "聚合", ms);
            char *out = json_ok_cols(&ar, extra, cols);
            free(cols);
            free(ar.buf);
            return (out != NULL) ? out : json_err("内存不足");
        }

        sql_collect_t sc;
        memset(&sc, 0, sizeof(sc));
        sc.st = &st;
        stmt_t distinct_scan = st;
        if (st.distinct && st.limit > 0)
        {
            /* 原始行 LIMIT 会让去重后数量不足；排序/扫描全部候选，去重时再截断 */
            distinct_scan.limit = 0;
        }
        int rc = exec_query_cb(db_path, txn, &distinct_scan, t0, sql_collect_row, &sc);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        ms = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
        if (rc == 1 && st.has_where)
        {
            sql_collect_free(&sc);
            return json_err("未找到该 ID 的行");
        }
        if (rc != 0)
        {
            sql_collect_free(&sc);
            return json_db_err("查询失败（表不存在 / 索引损坏 / IO 错误）");
        }
        char extra[64];
        snprintf(extra, sizeof(extra), "查询用时 %.3f ms", ms);
        char cols[256];
        const char *cols_json = NULL;
        if (st.nproj > 0)
        {
            size_t pos = 0;
            int n = snprintf(cols, sizeof(cols), "[");
            pos += (size_t)n;
            for (int i = 0; i < st.nproj; i++)
            {
                n = snprintf(cols + pos, sizeof(cols) - pos, "%s\"%s\"",
                             i > 0 ? "," : "", stmt_col_name(st.proj[i]));
                if (n < 0 || (size_t)n >= sizeof(cols) - pos)
                {
                    sql_collect_free(&sc);
                    return json_err("内存不足");
                }
                pos += (size_t)n;
            }
            snprintf(cols + pos, sizeof(cols) - pos, "]");
            cols_json = cols;
        }
        char *out = json_ok_cols(&sc.rows, extra, cols_json);
        sql_collect_free(&sc);
        return (out != NULL) ? out : json_err("内存不足");
    }
    if (st.type == STMT_UPDATE)
    {
        char *resp = server_exec_update_stmt(db_path, sess, txn, &st);
        stmt_free(&st);
        return resp;
    }
    if (st.type == STMT_DELETE)
    {
        int rc = exec_delete(db_path, txn, &st);
        if (rc == 1)
        {
            return json_err("未找到该 ID 的行（或已被删除）");
        }
        if (rc != 0)
        {
            int lock_fail = (lock_mgr_last_error()[0] != '\0');
            if (txn != NULL && txn->is_active(txn))
            {
                (void)txn->rollback(txn);
                sess->txn = NULL;
                return lock_fail ? json_err(lock_mgr_last_error())
                                 : json_err("删除失败，事务已回滚");
            }
            return json_db_err("删除失败");
        }
        rows_t r;
        memset(&r, 0, sizeof(r));
        return json_ok(&r, "已删除 1 行");
    }
    if (st.type == STMT_INSERT)
    {
        char *resp = server_exec_insert_stmt(db_path, sess, txn, &st);
        stmt_free(&st);
        return resp;
    }
    if (st.type == STMT_SHOW_TABLES)
    {
        rows_t r;
        memset(&r, 0, sizeof(r));
        char cols[320];

        /* 表目录：读库头 + 目录页 */
        pager_t *pg = pager_open(db_path, 0);
        if (pg == NULL)
        {
            free(r.buf);
            return json_err("打开数据文件失败");
        }
        db_lib_t lib;
        char names[DB_TABLE_MAX][DB_TABLE_NAME_LEN];
        int n = 0;
        int lrc = db_lib_load(pg, &lib);
        if (lrc == 0)
        {
            n = db_table_list(pg, &lib, names, DB_TABLE_MAX);
        }
        pg->close(pg);
        if (lrc != 0)
        {
            free(r.buf);
            return json_err("库头损坏或不是 v4 数据文件（v3 旧库请重新 import）");
        }
        if (n < 0)
        {
            free(r.buf);
            return json_err("表目录损坏");
        }
        for (int i = 0; i < n; i++)
        {
            if (rows_push(&r, names[i]) != 0)
            {
                free(r.buf);
                return json_err("内存不足");
            }
        }
        snprintf(cols, sizeof(cols), "[\"Tables_in_%s\"]", db_name);
        char *out = json_ok_cols(&r, NULL, cols);
        free(r.buf);
        return (out != NULL) ? out : json_err("内存不足");
    }
    if (st.type == STMT_CREATE_TABLE)
    {
        if (st.ncoldefs > 0)
        {
            /* v4.7：带列定义 → 通用表（schema 存表元数据页） */
            table_schema_t sch;
            char errmsg[160];
            errmsg[0] = '\0';
            if (schema_build(&sch, st.coldefs, st.ncoldefs, st.keys, st.nkeys, st.auto_inc,
                             errmsg, sizeof(errmsg)) != 0)
            {
                char em[256];
                snprintf(em, sizeof(em), "建表失败：%s", errmsg);
                return json_err(em);
            }
            pager_t *pg = pager_open(db_path, 1);
            if (pg == NULL)
            {
                return json_err("打开数据文件失败");
            }
            db_lib_t lib;
            db_table_t tbl;
            int rc = db_lib_load(pg, &lib);
            if (rc == 0)
            {
                rc = db_table_create_schema(pg, &lib, st.table, &sch, &tbl);
            }
            pg->close(pg);
            if (rc == 0)
            {
                (void)redo_checkpoint(db_path);
            }
            if (rc == 1)
            {
                return json_err("表已存在");
            }
            if (rc != 0)
            {
                return json_err("建表失败");
            }
            char extra[160];
            snprintf(extra, sizeof(extra), "已创建表 %s（%u 列，空表）",
                     st.table, (unsigned)sch.ncols);
            rows_t r;
            memset(&r, 0, sizeof(r));
            return json_ok(&r, extra);
        }
        pager_t *pg = pager_open(db_path, 1);
        if (pg == NULL)
        {
            return json_err("打开数据文件失败");
        }
        db_lib_t lib;
        db_table_t tbl;
        int rc = db_lib_load(pg, &lib);
        if (rc == 0)
        {
            rc = db_table_create(pg, &lib, st.table, &tbl);
        }
        pg->close(pg);
        if (rc == 0)
        {
            (void)redo_checkpoint(db_path);
        }
        if (rc == 1)
        {
            return json_err("表已存在");
        }
        if (rc != 0)
        {
            return json_err("建表失败");
        }
        char extra[128];
        snprintf(extra, sizeof(extra), "已创建表 %s（11 列学生结构，空表）", st.table);
        rows_t r;
        memset(&r, 0, sizeof(r));
        return json_ok(&r, extra);
    }
    if (st.type == STMT_DROP_TABLE)
    {
        pager_t *pg = pager_open(db_path, 1);
        if (pg == NULL)
        {
            return json_err("打开数据文件失败");
        }
        db_lib_t lib;
        int rc = db_lib_load(pg, &lib);
        if (rc == 0)
        {
            rc = db_table_drop(pg, &lib, st.table);
        }
        pg->close(pg);
        if (rc == 0)
        {
            (void)redo_checkpoint(db_path);
        }
        if (rc == 1)
        {
            if (st.if_exists)
            {
                char extra[128];
                snprintf(extra, sizeof(extra), "表 %s 不存在，IF EXISTS 跳过", st.table);
                rows_t r;
                memset(&r, 0, sizeof(r));
                return json_ok(&r, extra);
            }
            return json_err("表不存在");
        }
        if (rc != 0)
        {
            return json_err("删表失败");
        }
        char extra[128];
        snprintf(extra, sizeof(extra), "已删除表 %s（页已回收进空闲链）", st.table);
        rows_t r;
        memset(&r, 0, sizeof(r));
        return json_ok(&r, extra);
    }
    if (st.type == STMT_DESCRIBE)
    {
        pager_t *pg = pager_open(db_path, 0);
        if (pg == NULL)
        {
            return json_err("打开数据文件失败");
        }
        db_lib_t lib;
        db_table_t tbl;
        int found = 0;
        int is_schema = 0;
        table_schema_t dsch;
        memset(&dsch, 0, sizeof(dsch));
        if (db_lib_load(pg, &lib) == 0)
        {
            found = (db_table_lookup(pg, &lib, st.table, &tbl) == 0);
            if (found && tbl.hdr.version == DB_TABLE_VERSION_SCHEMA)
            {
                is_schema = (schema_load(pg, tbl.hdr.meta_page, &dsch) == 0);
            }
        }
        pg->close(pg);
        if (!found)
        {
            return json_err("表不存在");
        }
        if (tbl.hdr.version == DB_TABLE_VERSION_SCHEMA)
        {
            if (!is_schema)
            {
                return json_err("表结构定义损坏");
            }
            rows_t r;
            memset(&r, 0, sizeof(r));
            for (int i = 0; i < (int)dsch.ncols; i++)
            {
                char tname[48];
                char line[128];
                schema_type_name(&dsch.cols[i], tname, sizeof(tname));
                if (dsch.cols[i].flags & GCOL_F_NOT_NULL)
                {
                    snprintf(line, sizeof(line), "%s,%s,NO", dsch.cols[i].name, tname);
                }
                else
                {
                    snprintf(line, sizeof(line), "%s,%s,YES", dsch.cols[i].name, tname);
                }
                if (rows_push(&r, line) != 0)
                {
                    free(r.buf);
                    return json_err("内存不足");
                }
            }
            char extra[160];
            snprintf(extra, sizeof(extra), "表 %s：%llu 行（含墓碑）", st.table,
                     (unsigned long long)tbl.hdr.row_count);
            char *out = json_ok_cols(&r, extra, "[\"Column\",\"Type\",\"Null\"]");
            free(r.buf);
            return (out != NULL) ? out : json_err("内存不足");
        }
        static const char *const COLS_DDL[11] = {
            "id", "student_no", "name", "gender", "age", "major",
            "grade", "course", "score", "email", "phone"};
        static const char *const TYPES_DDL[11] = {
            "BIGINT", "VARCHAR(16)", "VARCHAR(64)", "CHAR(8)", "INT", "VARCHAR(32)",
            "CHAR(16)", "VARCHAR(32)", "INT", "VARCHAR(64)", "VARCHAR(32)"};
        rows_t r;
        memset(&r, 0, sizeof(r));
        for (int i = 0; i < 11; i++)
        {
            char line[128];
            snprintf(line, sizeof(line), "%s,%s", COLS_DDL[i], TYPES_DDL[i]);
            if (rows_push(&r, line) != 0)
            {
                free(r.buf);
                return json_err("内存不足");
            }
        }
        char extra[160];
        snprintf(extra, sizeof(extra), "表 %s：%llu 行（含墓碑）", st.table,
                 (unsigned long long)tbl.hdr.row_count);
        char *out = json_ok_cols(&r, extra, "[\"Column\",\"Type\"]");
        free(r.buf);
        return (out != NULL) ? out : json_err("内存不足");
    }
    return json_err("未知语句类型");
}

/* GraphQL 动态字符串缓冲 */
typedef struct
{
    char *buf;
    size_t len;
    size_t cap;
} sb_t;

static char *server_exec_sql(server_t *server, const char *sql,
                             const char *session_id)
{
    session_slot_t *sess = session_get(session_id);
    if (sess == NULL)
    {
        return json_err("会话数已达上限，请复用已有会话或重启服务");
    }
    pthread_mutex_lock(&sess->mu);
    engine_gate_enter();
    lock_mgr_clear_error();
    char *resp = server_exec_sql_locked(server, sql, sess);
    /* 死锁牺牲者：整个事务回滚（写语句错误分支已自行回滚时 txn 已置空） */
    if (resp != NULL && sess->txn != NULL && strstr(resp, "死锁") != NULL)
    {
        (void)sess->txn->rollback(sess->txn);
        sess->txn = NULL;
    }
    engine_gate_leave();
    pthread_mutex_unlock(&sess->mu);
    return resp;
}

static int sb_ensure(sb_t *sb, size_t extra)
{
    if (sb->len + extra + 1 <= sb->cap)
    {
        return 0;
    }
    size_t ncap = sb->cap == 0 ? 1024 : sb->cap * 2;
    while (ncap < sb->len + extra + 1)
    {
        ncap *= 2;
    }
    char *g = (char *)realloc(sb->buf, ncap);
    if (g == NULL)
    {
        return -1;
    }
    sb->buf = g;
    sb->cap = ncap;
    return 0;
}

static int sb_putn(sb_t *sb, const char *s, size_t n)
{
    if (sb_ensure(sb, n) != 0)
    {
        return -1;
    }
    memcpy(sb->buf + sb->len, s, n);
    sb->len += n;
    sb->buf[sb->len] = '\0';
    return 0;
}

static int sb_puts(sb_t *sb, const char *s)
{
    return sb_putn(sb, s, strlen(s));
}

static int sb_printf(sb_t *sb, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0 || sb_ensure(sb, (size_t)need) != 0)
    {
        return -1;
    }
    va_start(ap, fmt);
    vsnprintf(sb->buf + sb->len, sb->cap - sb->len, fmt, ap);
    va_end(ap);
    sb->len += (size_t)need;
    return 0;
}

/* JSON 字符串（限长扫描） */
static int sb_json_str(sb_t *sb, const char *s, size_t maxlen)
{
    if (sb_putn(sb, "\"", 1) != 0)
    {
        return -1;
    }
    for (size_t i = 0; i < maxlen && s[i] != '\0'; i++)
    {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\')
        {
            char two[2] = {'\\', (char)c};
            if (sb_putn(sb, two, 2) != 0) return -1;
        }
        else if (c == '\n')
        {
            if (sb_puts(sb, "\\n") != 0) return -1;
        }
        else if (c == '\r')
        {
            if (sb_puts(sb, "\\r") != 0) return -1;
        }
        else if (c == '\t')
        {
            if (sb_puts(sb, "\\t") != 0) return -1;
        }
        else if (c < 0x20)
        {
            if (sb_printf(sb, "\\u%04x", c) != 0) return -1;
        }
        else if (sb_putn(sb, (const char *)&c, 1) != 0)
        {
            return -1;
        }
    }
    return sb_putn(sb, "\"", 1);
}

static const char *const GQL_ALL_COLS[] = {
    "id", "student_no", "name", "gender", "age", "major",
    "grade", "course", "score", "email", "phone"
};

/* 一行投影成 JSON 对象（按请求字段序） */
static int gql_row_obj(sb_t *sb, const student_t *r, const gql_req_t *req)
{
    const char *const *cols = GQL_ALL_COLS;
    int ncols = (int)(sizeof(GQL_ALL_COLS) / sizeof(GQL_ALL_COLS[0]));
    int nfields = ncols;
    if (req != NULL && req->nfields > 0)
    {
        nfields = req->nfields;
    }
    if (sb_putn(sb, "{", 1) != 0)
    {
        return -1;
    }
    for (int i = 0; i < nfields; i++)
    {
        const char *f = (req != NULL && req->nfields > 0) ? req->fields[i] : cols[i];
        if (i > 0 && sb_putn(sb, ",", 1) != 0)
        {
            return -1;
        }
        if (sb_json_str(sb, f, strlen(f)) != 0 || sb_putn(sb, ":", 1) != 0)
        {
            return -1;
        }
        int rc = 0;
        if (strcmp(f, "__typename") == 0) rc = sb_json_str(sb, "Student", 7);
        else if (strcmp(f, "id") == 0) rc = sb_printf(sb, "%lld", (long long)r->id);
        else if (strcmp(f, "age") == 0) rc = sb_printf(sb, "%d", (int)r->age);
        else if (strcmp(f, "score") == 0) rc = sb_printf(sb, "%d", (int)r->score);
        else if (strcmp(f, "student_no") == 0) rc = sb_json_str(sb, r->student_no, SN_LEN);
        else if (strcmp(f, "name") == 0) rc = sb_json_str(sb, r->name, NAME_LEN);
        else if (strcmp(f, "gender") == 0) rc = sb_json_str(sb, r->gender, GENDER_LEN);
        else if (strcmp(f, "major") == 0) rc = sb_json_str(sb, r->major, MAJOR_LEN);
        else if (strcmp(f, "grade") == 0) rc = sb_json_str(sb, r->grade, GRADE_LEN);
        else if (strcmp(f, "course") == 0) rc = sb_json_str(sb, r->course, COURSE_LEN);
        else if (strcmp(f, "email") == 0) rc = sb_json_str(sb, r->email, EMAIL_LEN);
        else if (strcmp(f, "phone") == 0) rc = sb_json_str(sb, r->phone, PHONE_LEN);
        else rc = sb_puts(sb, "null");
        if (rc != 0)
        {
            return -1;
        }
    }
    return sb_putn(sb, "}", 1);
}

static char *gql_error(const char *msg)
{
    sb_t sb;
    memset(&sb, 0, sizeof(sb));
    if (sb_puts(&sb, "{\"errors\":[{\"message\":") != 0 ||
        sb_json_str(&sb, msg, strlen(msg)) != 0 ||
        sb_puts(&sb, "}]}") != 0)
    {
        free(sb.buf);
        return NULL;
    }
    return sb.buf;
}

/* GraphQL 行收集：投影 + 首行快照 + 条数上限 */
typedef struct
{
    sb_t *sb;
    const gql_req_t *req;
    int count;
    int limit;
    student_t snap;
    int has_snap;
} gql_collect_t;

static int gql_collect(const void *row, void *ctx)
{
    gql_collect_t *g = (gql_collect_t *)ctx;
    const student_t *r = (const student_t *)row;
    if (!g->has_snap)
    {
        g->snap = *r;
        g->has_snap = 1;
    }
    if (g->limit > 0 && g->count >= g->limit)
    {
        return 0;
    }
    if (g->count > 0 && sb_putn(g->sb, ",", 1) != 0)
    {
        return -1;
    }
    if (gql_row_obj(g->sb, r, g->req) != 0)
    {
        return -1;
    }
    g->count++;
    return 0;
}

/* data 包装：{"data":{"<root>":<inner>}}，inner 已拼好 */
static char *gql_wrap(const char *root, sb_t *inner)
{
    sb_t out;
    memset(&out, 0, sizeof(out));
    if (sb_printf(&out, "{\"data\":{\"%s\":", root) != 0 ||
        (inner != NULL && inner->buf != NULL && sb_puts(&out, inner->buf) != 0) ||
        sb_puts(&out, "}}") != 0)
    {
        free(out.buf);
        return NULL;
    }
    return out.buf;
}

/* 把请求表名写进语句（空串表示默认表 students） */
static void apply_table(stmt_t *st, const gql_req_t *req)
{
    snprintf(st->table, sizeof(st->table), "%s",
             req->table[0] != '\0' ? req->table : "students");
}

static char *server_exec_graphql_locked(server_t *server, const char *query,
                                        const char *vars_json, session_slot_t *sess)
{
    const char *db_name = effective_db_name(server, sess);
    if (db_name == NULL || db_name[0] == '\0')
    {
        return gql_error("未选择数据库，请先通过 /sql 执行 USE <库名>（或启动服务时用 --db <库名> 指定初始库）");
    }
    char db_path_buf[PATH_CAP + 128];
    if (resolve_db_path(server, sess, db_path_buf, sizeof(db_path_buf)) != 0)
    {
        return gql_error("数据库路径过长");
    }
    const char *db_path = db_path_buf;
    if (server_ensure_recovered(server, db_name, db_path) != 0)
    {
        return gql_error("数据库恢复失败（Redo/Undo 日志损坏或 IO 错误）");
    }

    txn_t *txn = sess->txn;

    gql_pair_t vars[16];
    int nvars = 0;
    if (gql_parse_vars_json(vars_json, vars, &nvars) != 0)
    {
        return gql_error("variables 解析失败（只支持标量值）");
    }
    gql_req_t req;
    if (gql_parse_with_vars(query, vars, nvars, &req) != 0)
    {
        return gql_error("GraphQL 解析失败（只支持 students/student 查询与 insertStudent/updateStudent/deleteStudent 变更）");
    }
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    char idbuf[32];
    snprintf(idbuf, sizeof(idbuf), "%lld", (long long)req.id);

    if (req.root == GQL_STUDENTS)
    {
        sb_t sb;
        memset(&sb, 0, sizeof(sb));
        gql_collect_t g;
        memset(&g, 0, sizeof(g));
        g.sb = &sb;
        g.req = &req;
        g.limit = req.has_id ? 1 : (req.has_first ? req.first : 100);
        if (g.limit > 1000)
        {
            g.limit = 1000;
        }
        stmt_t st;
        /* 响应根字段跟随查询根字段名 */
        const char *resp_root = req.table[0] != '\0' ? req.table : "students";
        int rc;
        if (req.has_first && req.first == 0 && !req.has_id)
        {
            sb_t wrap;
            memset(&wrap, 0, sizeof(wrap));
            if (sb_puts(&wrap, "{\"data\":{\"") != 0 || sb_puts(&wrap, resp_root) != 0 ||
                sb_puts(&wrap, "\":[]}}") != 0)
            {
                free(wrap.buf);
                return gql_error("内存不足");
            }
            return wrap.buf;
        }
        if (req.has_id)
        {
            if (stmt_parse_query(idbuf, &st) != 0)
            {
                free(sb.buf);
                return gql_error("非法 id");
            }
            apply_table(&st, &req);
            rc = exec_query_cb(db_path, txn, &st, t0, gql_collect, &g);
            if (rc == 1)
            {
                free(sb.buf);
                sb_t wrap;
                memset(&wrap, 0, sizeof(wrap));
                sb_puts(&wrap, "{\"data\":{\"");
                sb_puts(&wrap, resp_root);
                sb_puts(&wrap, "\":[]}}");
                return wrap.buf;
            }
        }
        else if (req.has_min || req.has_max)
        {
            int64_t lo = req.has_min ? req.min_id : 0;
            if (stmt_parse_range(lo, req.has_max, req.max_id, g.limit, &st) != 0)
            {
                free(sb.buf);
                return gql_error("查询参数非法");
            }
            apply_table(&st, &req);
            rc = exec_query_cb(db_path, txn, &st, t0, gql_collect, &g);
        }
        else
        {
            if (stmt_parse_query_all(&st) != 0)
            {
                free(sb.buf);
                return gql_error("查询参数非法");
            }
            apply_table(&st, &req);
            st.limit = g.limit;
            rc = exec_scan_all_cb(db_path, txn, &st, t0, gql_collect, &g);
        }
        if (rc != 0)
        {
            free(sb.buf);
            return gql_error("查询失败（表不存在 / 索引损坏 / IO 错误）");
        }
        if (sb.buf == NULL && sb_ensure(&sb, 1) == 0)
        {
            sb.buf[0] = '\0';
        }
        sb_t wrap;
        memset(&wrap, 0, sizeof(wrap));
        if (sb_puts(&wrap, "{\"data\":{\"") != 0 || sb_puts(&wrap, resp_root) != 0 ||
            sb_puts(&wrap, "\":[") != 0 ||
            (sb.buf != NULL && sb_puts(&wrap, sb.buf) != 0) ||
            sb_puts(&wrap, "]}}") != 0)
        {
            free(sb.buf);
            free(wrap.buf);
            return gql_error("内存不足");
        }
        free(sb.buf);
        return wrap.buf;
    }
    if (req.root == GQL_STUDENT)
    {
        stmt_t st;
        if (stmt_parse_query(idbuf, &st) != 0)
        {
            return gql_error("非法 id");
        }
        apply_table(&st, &req);
        sb_t sb;
        memset(&sb, 0, sizeof(sb));
        gql_collect_t g;
        memset(&g, 0, sizeof(g));
        g.sb = &sb;
        g.req = &req;
        g.limit = 1;
        int rc = exec_query_cb(db_path, txn, &st, t0, gql_collect, &g);
        free(sb.buf);
        if (rc == 1)
        {
            sb_t wrap;
            memset(&wrap, 0, sizeof(wrap));
            sb_puts(&wrap, "{\"data\":{\"student\":null}}");
            return wrap.buf;
        }
        if (rc != 0 || !g.has_snap)
        {
            return gql_error("查询失败（索引损坏或 IO 错误）");
        }
        sb_t inner;
        memset(&inner, 0, sizeof(inner));
        if (gql_row_obj(&inner, &g.snap, &req) != 0)
        {
            free(inner.buf);
            return gql_error("内存不足");
        }
        char *out = gql_wrap("student", &inner);
        free(inner.buf);
        return (out != NULL) ? out : gql_error("内存不足");
    }
    if (req.root == GQL_INSERT)
    {
        stmt_t ins = req.stmt;
        apply_table(&ins, &req);
        exec_insert_out_t o;
        memset(&o, 0, sizeof(o));
        int rc = exec_insert(db_path, txn, &ins, &o);
        if (rc == 1)
        {
            return gql_error("ID 已存在");
        }
        if (rc != 0)
        {
            return gql_error("插入失败");
        }
        sb_t inner;
        memset(&inner, 0, sizeof(inner));
        if (gql_row_obj(&inner, (const student_t *)ins.row, &req) != 0)
        {
            free(inner.buf);
            return gql_error("内存不足");
        }
        char *out = gql_wrap("insertStudent", &inner);
        free(inner.buf);
        return (out != NULL) ? out : gql_error("内存不足");
    }
    if (req.root == GQL_UPDATE)
    {
        /* 逐字段更新：任一失败即停，已更新字段不回滚 */
        for (int i = 0; i < req.npairs; i++)
        {
            if (strcmp(req.pairs[i].name, "id") == 0)
            {
                continue;
            }
            stmt_t st;
            if (stmt_parse_update(idbuf, req.pairs[i].name, req.pairs[i].val, &st) != 0)
            {
                return gql_error("更新失败：列或值非法");
            }
            apply_table(&st, &req);
            int rc = exec_update(db_path, txn, &st);
            if (rc == 1)
            {
                return gql_error("未找到该 ID 的行");
            }
            if (rc != 0)
            {
                return gql_error("更新失败");
            }
        }
        stmt_t st;
        if (stmt_parse_query(idbuf, &st) != 0)
        {
            return gql_error("更新后查询失败");
        }
        apply_table(&st, &req);
        sb_t sb;
        memset(&sb, 0, sizeof(sb));
        gql_collect_t g;
        memset(&g, 0, sizeof(g));
        g.sb = &sb;
        g.req = &req;
        g.limit = 1;
        int rc = exec_query_cb(db_path, txn, &st, t0, gql_collect, &g);
        free(sb.buf);
        if (rc != 0 || !g.has_snap)
        {
            return gql_error("更新后查询失败");
        }
        sb_t inner;
        memset(&inner, 0, sizeof(inner));
        if (gql_row_obj(&inner, &g.snap, &req) != 0)
        {
            free(inner.buf);
            return gql_error("内存不足");
        }
        char *out = gql_wrap("updateStudent", &inner);
        free(inner.buf);
        return (out != NULL) ? out : gql_error("内存不足");
    }
    /* DELETE */
    {
        stmt_t st;
        if (stmt_parse_query(idbuf, &st) != 0)
        {
            return gql_error("非法 id");
        }
        apply_table(&st, &req);
        sb_t sb;
        memset(&sb, 0, sizeof(sb));
        gql_collect_t g;
        memset(&g, 0, sizeof(g));
        g.sb = &sb;
        g.req = &req;
        g.limit = 1;
        int rc = exec_query_cb(db_path, txn, &st, t0, gql_collect, &g);
        free(sb.buf);
        if (rc == 1)
        {
            return gql_error("未找到该 ID 的行（或已被删除）");
        }
        if (rc != 0 || !g.has_snap)
        {
            return gql_error("删除失败");
        }
        stmt_t del = req.stmt;
        apply_table(&del, &req);
        rc = exec_delete(db_path, txn, &del);
        if (rc == 1)
        {
            return gql_error("未找到该 ID 的行（或已被删除）");
        }
        if (rc != 0)
        {
            return gql_error("删除失败");
        }
        sb_t inner;
        memset(&inner, 0, sizeof(inner));
        if (gql_row_obj(&inner, &g.snap, &req) != 0)
        {
            free(inner.buf);
            return gql_error("内存不足");
        }
        char *out = gql_wrap("deleteStudent", &inner);
        free(inner.buf);
        return (out != NULL) ? out : gql_error("内存不足");
    }
}

static char *server_exec_graphql(server_t *server, const char *query,
                                 const char *vars_json, const char *session_id)
{
    session_slot_t *sess = session_get(session_id);
    if (sess == NULL)
    {
        return gql_error("会话数已达上限，请复用已有会话或重启服务");
    }
    pthread_mutex_lock(&sess->mu);
    engine_gate_enter();
    lock_mgr_clear_error();
    char *resp = server_exec_graphql_locked(server, query, vars_json, sess);
    if (resp != NULL && sess->txn != NULL && strstr(resp, "死锁") != NULL)
    {
        (void)sess->txn->rollback(sess->txn);
        sess->txn = NULL;
    }
    engine_gate_leave();
    pthread_mutex_unlock(&sess->mu);
    return resp;
}

/* 轻量 C 接口：work_dir 为工作目录；SQL 可通过 USE <库名> 选库。 */
char *sql_exec_json(const char *work_dir, const char *sql, const char *session_id)
{
    server_t server;
    memset(&server, 0, sizeof(server));
    snprintf(server.db_dir, sizeof(server.db_dir), "%s",
             (work_dir != NULL && work_dir[0] != '\0') ? work_dir : ".");
    server.exec_sql = server_exec_sql;
    return server.exec_sql(&server, sql, session_id);
}

char *graphql_exec_json(const char *work_dir, const char *query,
                        const char *vars_json, const char *session_id)
{
    server_t server;
    memset(&server, 0, sizeof(server));
    snprintf(server.db_dir, sizeof(server.db_dir), "%s",
             (work_dir != NULL && work_dir[0] != '\0') ? work_dir : ".");
    server.exec_graphql = server_exec_graphql;
    return server.exec_graphql(&server, query, vars_json, session_id);
}
