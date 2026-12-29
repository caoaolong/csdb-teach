#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <dirent.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "catalog.h"
#include "rowview.h"
#include "devlog.h"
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

/* ---- 会话表（v4.6）----------------------------------------------
 * HTTP 请求体可带可选 "session" 字段；不带则落默认会话 ""，行为与旧版一致。
 * 每个会话持有自己的事务句柄（txn_t*），BEGIN 后只有同会话的
 * COMMIT/ROLLBACK/写语句能看到它。教学版同一时刻仍只允许一个活动事务。 */
#define SESS_MAX 64
#define SESS_ID_MAX 64

typedef struct
{
    char id[SESS_ID_MAX];
    char db_name[64]; /* 目录多库模式下该会话 USE 选中的库；单文件模式留空 */
    txn_t *txn;
    unsigned long last_used;
    int used; /* 槽位是否被占用；MySQL 连接关闭后可回收复用 */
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
        if (g_sessions[i].used && strcmp(g_sessions[i].id, id) == 0)
        {
            g_sessions[i].last_used = ++g_session_tick;
            session_slot_t *hit = &g_sessions[i];
            pthread_mutex_unlock(&g_sessions_mu);
            return hit;
        }
    }
    session_slot_t *s = NULL;
    for (size_t i = 0; i < g_session_n; i++)
    {
        if (!g_sessions[i].used)
        {
            s = &g_sessions[i];
            pthread_mutex_lock(&s->mu);
            s->used = 1;
            s->id[0] = '\0';
            s->db_name[0] = '\0';
            s->txn = NULL;
            pthread_mutex_unlock(&s->mu);
            break;
        }
    }
    if (s == NULL)
    {
        if (g_session_n >= SESS_MAX)
        {
            pthread_mutex_unlock(&g_sessions_mu);
            return NULL;
        }
        s = &g_sessions[g_session_n++];
        memset(s, 0, sizeof(*s));
        pthread_mutex_init(&s->mu, NULL);
        s->used = 1;
    }
    snprintf(s->id, sizeof(s->id), "%s", id);
    s->last_used = ++g_session_tick;
    pthread_mutex_unlock(&g_sessions_mu);
    return s;
}

void sql_session_release(const char *id)
{
    if (id == NULL)
    {
        return;
    }
    pthread_mutex_lock(&g_sessions_mu);
    for (size_t i = 0; i < g_session_n; i++)
    {
        if (g_sessions[i].used && strcmp(g_sessions[i].id, id) == 0)
        {
            pthread_mutex_lock(&g_sessions[i].mu);
            g_sessions[i].id[0] = '\0';
            g_sessions[i].db_name[0] = '\0';
            g_sessions[i].txn = NULL;
            g_sessions[i].used = 0;
            pthread_mutex_unlock(&g_sessions[i].mu);
            break;
        }
    }
    pthread_mutex_unlock(&g_sessions_mu);
}

typedef struct server_t server_t;

/* ---- 目录多库模式辅助 ------------------------------------------------ */

#ifdef _WIN32
#define CSDB_PATH_SEP '\\'
#else
#define CSDB_PATH_SEP '/'
#endif

static int path_is_dir(const char *path)
{
    struct stat st;
    if (path == NULL || stat(path, &st) != 0)
    {
        return 0;
    }
#ifdef _WIN32
    return (st.st_mode & _S_IFDIR) != 0;
#else
    return S_ISDIR(st.st_mode) != 0;
#endif
}

static int db_name_char_ok(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
}

static int db_name_ok(const char *name)
{
    if (name == NULL || name[0] == '\0' || strlen(name) > 48)
    {
        return 0;
    }
    for (const char *p = name; *p != '\0'; p++)
    {
        if (!db_name_char_ok(*p))
        {
            return 0;
        }
    }
    return 1;
}

/* 去掉 .csdb 后缀的文件名 -> 库名 */
static void db_name_from_filename(const char *fn, char *out, size_t cap)
{
    size_t n = strlen(fn);
    if (n > 5 && strcmp(fn + n - 5, ".csdb") == 0)
    {
        n -= 5;
    }
    if (n >= cap)
    {
        n = cap - 1;
    }
    memcpy(out, fn, n);
    out[n] = '\0';
}

/* 单文件模式下从路径推导库名（文件主名） */
static void db_name_from_path(const char *path, char *out, size_t cap)
{
    const char *base = path;
    for (const char *p = path; *p != '\0'; p++)
    {
        if (*p == '/' || *p == '\\')
        {
            base = p + 1;
        }
    }
    db_name_from_filename(base, out, cap);
}

/* 目录模式：拼出 <dir>/<name>.csdb；存在性另行检查 */
static int dir_build_db_path(const char *dir, const char *name, char *out, size_t cap)
{
    if (!db_name_ok(name))
    {
        return -1;
    }
    int n = snprintf(out, cap, "%s%c%s.csdb", dir, CSDB_PATH_SEP, name);
    if (n < 0 || (size_t)n >= cap)
    {
        return -1;
    }
    return 0;
}

static int file_exists_regular(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0)
    {
        return 0;
    }
#ifdef _WIN32
    return (st.st_mode & _S_IFDIR) == 0;
#else
    return S_ISREG(st.st_mode) != 0;
#endif
}

/* 列出目录下所有 .csdb 文件对应的库名（排序）；返回数量，-1 表示目录不可读 */
static int dir_list_dbs(const char *dir, char names[][64], int max)
{
    DIR *dp = opendir(dir);
    if (dp == NULL)
    {
        return -1;
    }
    int n = 0;
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL)
    {
        const char *fn = ent->d_name;
        size_t len = strlen(fn);
        if (len <= 5 || strcmp(fn + len - 5, ".csdb") != 0)
        {
            continue;
        }
        char nm[64];
        db_name_from_filename(fn, nm, sizeof(nm));
        if (!db_name_ok(nm))
        {
            continue;
        }
        char full[1024];
        if (snprintf(full, sizeof(full), "%s%c%s", dir, CSDB_PATH_SEP, fn) >= (int)sizeof(full))
        {
            continue;
        }
        if (!file_exists_regular(full))
        {
            continue;
        }
        int dup = 0;
        for (int i = 0; i < n; i++)
        {
            if (strcmp(names[i], nm) == 0)
            {
                dup = 1;
                break;
            }
        }
        if (!dup && n < max)
        {
            snprintf(names[n], 64, "%s", nm);
            n++;
        }
    }
    closedir(dp);
    /* 简单插入排序，保证 SHOW DATABASES 输出稳定 */
    for (int i = 1; i < n; i++)
    {
        char key[64];
        snprintf(key, sizeof(key), "%s", names[i]);
        int j = i - 1;
        while (j >= 0 && strcmp(names[j], key) > 0)
        {
            memmove(names[j + 1], names[j], 64);
            j--;
        }
        snprintf(names[j + 1], 64, "%s", key);
    }
    return n;
}

/* 在目录模式下创建一个空 v4 库文件（原子替换，无 redo/undo 残留） */
static int dir_create_empty_db(const char *path)
{
    char tmp[1100];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
    {
        return -1;
    }
    remove(tmp);
    pager_t *pg = pager_create(tmp);
    if (pg == NULL)
    {
        return -1;
    }
    pg->disable_redo(pg);
    if (db_lib_init(pg) != 0 || pg->flush(pg) != 0)
    {
        pg->close(pg);
        remove(tmp);
        return -1;
    }
    pg->close(pg);
    if (rename(tmp, path) != 0)
    {
        remove(tmp);
        return -1;
    }
    char side[1200];
    snprintf(side, sizeof(side), "%s-redo", path);
    remove(side);
    snprintf(side, sizeof(side), "%s-undo", path);
    remove(side);
    return 0;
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
    out->nowait = st->nowait;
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
struct server_t
{
    struct mg_mgr mgr;
    const char *db_path;
    int is_dir;       /* db_path 是目录：按目录内 *.csdb 多库模式运行 */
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

    int (*init)(struct server_t *server, const char *db_path, int port);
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
};

/* 为一条需要数据库的语句解析出 .csdb 文件路径。
 * 单文件模式：始终绑定启动文件；目录模式：必须先用 USE 选择库。 */
static int resolve_session_db(const server_t *server, const session_slot_t *sess,
                              char *out, size_t cap, char *err, size_t errcap)
{
    if (!server->is_dir)
    {
        snprintf(out, cap, "%s", server->db_path);
        return 0;
    }
    if (sess == NULL || sess->db_name[0] == '\0')
    {
        snprintf(err, errcap, "未指定默认库，请先 USE <库名>（可用 SHOW DATABASES 查看库列表）");
        return 1;
    }
    if (dir_build_db_path(server->db_path, sess->db_name, out, cap) != 0)
    {
        snprintf(err, errcap, "库名非法: %s", sess->db_name);
        return 1;
    }
    if (!file_exists_regular(out))
    {
        snprintf(err, errcap, "数据库不存在: %s（请重新 USE <库名>）", sess->db_name);
        return 1;
    }
    return 0;
}

static int server_init(server_t *server, const char *db_path, int port);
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

/* 从 {"<key>":"..."} 提取字符串（含转义还原，够用即可） */
static int extract_json_str(const char *body, size_t len, const char *key,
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
        return -1;
    }
    while ((size_t)(p - body) < len && (*p == ' ' || *p == '\t' || *p == ':' || *p == '"'))
    {
        if (*p == '"')
        {
            p++;
            break;
        }
        p++;
    }
    size_t n = 0;
    while ((size_t)(p - body) < len && n + 1 < cap)
    {
        if (*p == '"' && (n == 0 || out[n - 1] != '\\'))
        {
            break;
        }
        if (*p == '\\' && (size_t)(p - body) + 1 < len)
        {
            p++;
            if (*p == 'n')
            {
                out[n++] = '\n';
            }
            else if (*p == 'r')
            {
                out[n++] = '\r';
            }
            else if (*p == 't')
            {
                out[n++] = '\t';
            }
            else
            {
                out[n++] = *p;
            }
            p++;
            continue;
        }
        out[n++] = *p++;
    }
    out[n] = '\0';
    return 0;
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
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 16u * 1024u * 1024u);
        int crc = pthread_create(&tid, &attr, worker_main, server);
        pthread_attr_destroy(&attr);
        if (crc != 0)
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

    char sql[4096];
    if (extract_json_str(hm->body.buf, hm->body.len, is_gql ? "query" : "sql",
                         sql, sizeof(sql)) != 0 ||
        sql[0] == '\0')
    {
        server->reply_json(server, c, 400,
                           is_gql ? "{\"errors\":[{\"message\":\"missing query\"}]}"
                                  : "{\"ok\":0,\"error\":\"missing sql\"}");
        return;
    }

    /* 可选会话 id：不带则落默认会话（行为与旧版一致） */
    char session[64];
    int has_session = (extract_json_str(hm->body.buf, hm->body.len, "session",
                                        session, sizeof(session)) == 0 &&
                       session[0] != '\0');
    const char *session_arg = has_session ? session : NULL;
    if (has_session && strlen(session) >= sizeof(session) - 1)
    {
        server->reply_json(server, c, 400,
                           is_gql ? "{\"errors\":[{\"message\":\"session too long\"}]}"
                                  : "{\"ok\":0,\"error\":\"session too long\"}");
        return;
    }

    char vars[2048];
    const char *vars_arg = NULL;
    if (is_gql)
    {
        int vrc = extract_json_object(hm->body.buf, hm->body.len, "variables",
                                      vars, sizeof(vars));
        if (vrc < 0)
        {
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
        server->reply_json(server, c, 500,
                           is_gql ? "{\"errors\":[{\"message\":\"out of memory\"}]}"
                                  : "{\"ok\":0,\"error\":\"out of memory\"}");
        return;
    }
    job->server = server;
    job->conn_id = c->id;
    job->is_gql = is_gql;
    job->sql = dup_cstr(sql);
    job->vars = is_gql ? dup_cstr(vars_arg) : NULL;
    job->session = dup_cstr(session_arg);
    if (job->sql == NULL || (is_gql && vars_arg != NULL && job->vars == NULL) ||
        (session_arg != NULL && job->session == NULL))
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

static int server_init(server_t *server, const char *db_path, int port)
{
    if (server == NULL || db_path == NULL || port <= 0 || port > 65535)
    {
        return 1;
    }

    server->db_path = db_path;
    server->is_dir = path_is_dir(db_path);
    server->port = port;
    server->addr[0] = '\0';
    server->mgr_initialized = 0;
    server->listening = 0;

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

static void server_print_banner(void)
{
    fputs(
        " ██████╗███████╗██████╗ ██████╗ \n"
        "██╔════╝██╔════╝██╔══██╗██╔══██╗\n"
        "██║     ███████╗██║  ██║██████╔╝\n"
        "██║     ╚════██║██║  ██║██╔══██╗\n"
        "╚██████╗███████║██████╔╝██████╔╝\n"
        " ╚═════╝╚══════╝╚═════╝ ╚═════╝ \n"
        "\n",
        stderr);
}

static int server_run(server_t *server)
{
    if (server == NULL || !server->listening)
    {
        return 1;
    }

server_print_banner();
    fprintf(stderr, "接口列表:\n");
    fprintf(stderr, "  GET  /health\n");
    fprintf(stderr, "  POST /sql\n");
    fprintf(stderr, "  POST /graphql\n");
    if (server->is_dir)
    {
        fprintf(stderr, "dir=%s（目录多库模式，未指定默认库，请先 USE <库名>）\n", server->db_path);
    }
    else
    {
        fprintf(stderr, "db=%s\n", server->db_path);
    }
    fprintf(stderr, "服务启动状态: 已启动 %s\n", server->addr);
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

/* 启动HTTP服务 */
int serve_http(const char *db_path, int port)
{
    server_t server;
    memset(&server, 0, sizeof(server));
    server.init = server_init;

    if (server.init(&server, db_path, port) != 0)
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
    uint64_t *nulls;   /* 每行 NULL 位图（bit i = 第 i 列为 NULL） */
    int null_cap;
} rows_t;

static void rows_free(rows_t *r)
{
    if (r == NULL)
    {
        return;
    }
    free(r->buf);
    free(r->nulls);
    r->buf = NULL;
    r->nulls = NULL;
    r->len = 0;
    r->cap = 0;
    r->count = 0;
    r->null_cap = 0;
}

static int rows_push_mask(rows_t *r, const char *csv, uint64_t nullmask)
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
    if (r->count >= r->null_cap)
    {
        int ncap = r->null_cap == 0 ? 16 : r->null_cap * 2;
        uint64_t *g = (uint64_t *)realloc(r->nulls, (size_t)ncap * sizeof(uint64_t));
        if (g == NULL)
        {
            return -1;
        }
        r->nulls = g;
        r->null_cap = ncap;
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
    r->nulls[r->count] = nullmask;
    r->count++;
    return 0;
}

static int rows_push(rows_t *r, const char *csv)
{
    return rows_push_mask(r, csv, 0);
}

/* SQL 投影收集：nproj=0 整行，否则只拼所选列；DISTINCT 按最终投影 CSV 去重 */
typedef struct
{
    rows_t rows;
    const stmt_t *st;
    char **seen;
    size_t nseen;
    size_t seen_cap;
    int distinct_seen;
} sql_collect_t;

static const char *sql_bare_label(const char *name)
{
    if (name == NULL)
    {
        return "";
    }
    const char *dot = strrchr(name, '.');
    return (dot != NULL && dot[1] != '\0') ? dot + 1 : name;
}

static int sql_load_join_desc(const char *db_path, txn_t *txn, const stmt_t *st, row_desc_t *out)
{
    pager_t *pg = pager_open_txn(db_path, 0, txn);
    if (pg == NULL)
    {
        return -1;
    }
    db_lib_t lib;
    db_table_t tbl;
    row_desc_t one;
    const char *left = (st->table[0] != '\0') ? st->table : "students";
    const char *qual = (st->table_alias[0] != '\0') ? st->table_alias : left;
    int rc = -1;
    if (db_lib_load(pg, &lib) == 0 && db_table_lookup(pg, &lib, left, &tbl) == 0 &&
        row_desc_load(pg, &tbl.hdr, &one) == 0 &&
        row_desc_join_begin(out, &one, qual) == 0)
    {
        rc = 0;
        for (int i = 0; i < st->njoins && rc == 0; i++)
        {
            const char *jq = (st->join_alias[i][0] != '\0') ? st->join_alias[i] : st->join_table[i];
            if (db_table_lookup(pg, &lib, st->join_table[i], &tbl) != 0 ||
                row_desc_load(pg, &tbl.hdr, &one) != 0 ||
                row_desc_join_add(out, &one, jq) != 0)
            {
                rc = -1;
            }
        }
    }
    pg->close(pg);
    return rc;
}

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

static int sql_collect_row(const row_view_t *rv, void *ctx)
{
    sql_collect_t *c = (sql_collect_t *)ctx;
    const row_desc_t *d = rv->desc;
    char csv[16384];
    uint64_t nullmask = 0;
    if (c->st == NULL || c->st->nproj == 0)
    {
        for (int i = 0; i < d->ncols; i++)
        {
            if (row_view_is_null(d, rv->row, i))
            {
                nullmask |= (uint64_t)1u << i;
            }
        }
        if (row_view_to_csv(d, rv->row, csv, sizeof(csv)) != 0)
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
            char cell[8192];
            int col = row_desc_col_index(d, c->st->proj_name[i]);
            if (col < 0 || row_view_cell_csv(d, rv->row, col, cell, sizeof(cell)) != 0)
            {
                return -1;
            }
            if (row_view_is_null(d, rv->row, col))
            {
                nullmask |= (uint64_t)1u << i;
            }
            int n = snprintf(csv + pos, sizeof(csv) - pos, "%s%s", i > 0 ? "," : "", cell);
            if (n < 0 || (size_t)n >= sizeof(csv) - pos)
            {
                return -1;
            }
            pos += (size_t)n;
        }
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
    /* DISTINCT 的 OFFSET/LIMIT 作用在去重后的结果上 */
    if (c->st->distinct)
    {
        c->distinct_seen++;
        if (c->st->offset > 0 && c->distinct_seen <= c->st->offset)
        {
            return 0;
        }
        if (c->st->limit > 0 && (size_t)c->rows.count >= (size_t)c->st->limit)
        {
            return 0;
        }
    }
    return rows_push_mask(&c->rows, csv, nullmask);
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
    rows_free(&c->rows);
}

/* 聚合/分组多行结果适配到 rows_t */
typedef struct
{
    rows_t *rows;
} agg_rows_ctx_t;

static int agg_csv_mask_push(const char *csv, uint64_t nullmask, void *ctx)
{
    agg_rows_ctx_t *ac = (agg_rows_ctx_t *)ctx;
    return rows_push_mask(ac->rows, csv, nullmask);
}

/* ---- EXPLAIN 计划文本与聚合列名 ---- */

static const char *filter_op_sym(filter_op_t op)
{
    switch (op)
    {
    case FILT_EQ: return "=";
    case FILT_NE: return "<>";
    case FILT_GT: return ">";
    case FILT_GE: return ">=";
    case FILT_LT: return "<";
    case FILT_LE: return "<=";
    case FILT_LIKE: return "LIKE";
    case FILT_IN: return "IN";
    case FILT_IS_NULL: return "IS NULL";
    case FILT_IS_NOT_NULL: return "IS NOT NULL";
    }
    return "?";
}

/* 谓词值：整型直接打印，数字字面量原样，文本加单引号（d 可为 NULL，回退学生表列类型） */
static void pred_value_text(char *buf, size_t cap, const row_desc_t *d, int col,
                            int val_num, int64_t ival, const char *sval)
{
    int is_int;
    if (d != NULL && col >= 0 && col < d->ncols)
    {
        is_int = (d->cols[col].kind == ROW_COL_INT);
    }
    else
    {
        is_int = stmt_col_is_int(col);
    }
    if (is_int)
    {
        snprintf(buf, cap, "%lld", (long long)ival);
    }
    else if (val_num)
    {
        snprintf(buf, cap, "%s", sval != NULL ? sval : "");
    }
    else
    {
        snprintf(buf, cap, "'%s'", sval != NULL ? sval : "");
    }
}

static void agg_label_parts(int func, const char *colname, char *out, size_t cap)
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
    if (colname == NULL || colname[0] == '\0')
    {
        snprintf(out, cap, "%s(*)", fn);
    }
    else
    {
        snprintf(out, cap, "%s(%s)", fn, colname);
    }
}

static void agg_label(const stmt_t *st, int i, char *out, size_t cap)
{
    agg_label_parts(st->agg_func[i], st->agg_col_name[i], out, cap);
}

/* 依据语句字段生成计划行；返回 0 成功，-1 内存不足。d 为解析后的目标表描述符（可空） */
static int explain_build(const stmt_t *st, const row_desc_t *d, rows_t *r)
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
        int rendered = 0;
        if (st->where_root >= 0 && st->where_root < st->nwexpr)
        {
            const stmt_wexpr_t *root = &st->wexpr[st->where_root];
            if (root->kind == WEX_LEAF && root->cond_index >= 0 &&
                root->cond_index < st->nconds)
            {
                const stmt_cond_t *c = &st->conds[root->cond_index];
                int ci = (d != NULL) ? row_desc_col_index(d, c->col_name) : -1;
                int64_t iv = 0;
                if (c->val_num && c->sval[0] != '\0')
                {
                    iv = strtoll(c->sval, NULL, 10);
                }
                pred_value_text(val, sizeof(val), d, ci, c->val_num, iv, c->sval);
                snprintf(line, sizeof(line), "SCAN filter on %s %s %s",
                         c->col_name, filter_op_sym(c->op), val);
                if (rows_push(r, line) != 0) return -1;
                rendered = 1;
            }
        }
        if (!rendered)
        {
            pred_value_text(val, sizeof(val), d, st->filter_col, st->filter_val_num,
                            st->filter_int, st->filter_str);
            snprintf(line, sizeof(line), "SCAN filter on %s %s %s",
                     st->filter_col_name, filter_op_sym(st->filter_op), val);
            if (rows_push(r, line) != 0) return -1;
        }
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
        pred_value_text(val, sizeof(val), d, st->pred2.col, st->pred2.val_num,
                        st->pred2.ival, st->pred2.sval);
        snprintf(line, sizeof(line), "FILTER %s %s %s %s",
                 st->or_flag ? "OR" : "AND",
                 st->pred2.col_name,
                 filter_op_sym(st->pred2.op), val);
        if (rows_push(r, line) != 0) return -1;
    }

    /* GROUP BY / HAVING */
    if (st->has_group)
    {
        snprintf(line, sizeof(line), "GROUP BY %s", st->group_col_name);
        if (rows_push(r, line) != 0) return -1;
    }
    if (st->having.active)
    {
        char hl[96];
        agg_label_parts(st->having.func, st->having.col_name, hl, sizeof(hl));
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
                         i > 0 ? ", " : "", st->proj_name[i]);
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
        size_t pos = 0;
        line[0] = '\0';
        int n = snprintf(line, sizeof(line), "ORDER BY ");
        pos += (n > 0) ? (size_t)n : 0;
        for (int i = 0; i < st->norder && pos < sizeof(line); i++)
        {
            const stmt_order_t *o = &st->order[i];
            char ol[96];
            if (o->order_is_agg)
            {
                agg_label_parts(o->order_agg_func, o->agg_col_name, ol, sizeof(ol));
            }
            else
            {
                snprintf(ol, sizeof(ol), "%s", o->col_name);
            }
            n = snprintf(line + pos, sizeof(line) - pos, "%s%s %s",
                         i > 0 ? ", " : "", ol, o->desc ? "DESC" : "ASC");
            if (n < 0)
            {
                break;
            }
            pos += (size_t)n;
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

/* 聚合/分组结果列名 JSON，按 SELECT 项顺序：["major","COUNT(*)"] */
static int agg_columns_json(const stmt_t *st, char *out, size_t cap)
{
    int n = st->nsel > 0 ? st->nsel : st->nagg;
    size_t pos = 0;
    int w = snprintf(out, cap, "[");
    pos += (w > 0) ? (size_t)w : 0;
    for (int i = 0; i < n; i++)
    {
        char lab[96];
        if (st->nsel > 0 && st->sel_alias[i][0] != '\0')
        {
            snprintf(lab, sizeof(lab), "%s", st->sel_alias[i]);
        }
        else if (st->nsel > 0 && !st->sel_is_agg[i])
        {
            snprintf(lab, sizeof(lab), "%s", st->sel_col_name[i]);
        }
        else
        {
            int ai = (st->nsel > 0) ? st->sel_ref[i] : i;
            if (ai < 0 || ai >= st->nagg)
            {
                snprintf(lab, sizeof(lab), "?");
            }
            else if (st->agg_alias[ai][0] != '\0')
            {
                snprintf(lab, sizeof(lab), "%s", st->agg_alias[ai]);
            }
            else
            {
                agg_label(st, ai, lab, sizeof(lab));
            }
        }
        w = snprintf(out + pos, cap - pos, "%s\"%s\"", i > 0 ? "," : "", lab);
        if (w < 0 || (size_t)w >= cap - pos) return -1;
        pos += (size_t)w;
    }
    w = snprintf(out + pos, cap - pos, "]");
    if (w < 0 || (size_t)w >= cap - pos) return -1;
    return 0;
}

/* columns_json 形如 ["Database"]；为 NULL 时不输出 columns 字段。
 * meta_json 为列元数据数组；nulls 从 rows_t.nulls 输出每行 16 位十六进制 NULL 位图。 */
static char *json_ok_cols_full(rows_t *r, const char *extra, const char *columns_json,
                               const char *meta_json, int has_affected, int affected,
                               int has_insert_id, long long insert_id)
{
    size_t xlen = (extra != NULL) ? strlen(extra) * 2 + 16 : 0;
    size_t clen = (columns_json != NULL) ? strlen(columns_json) + 32 : 0;
    size_t mlen = (meta_json != NULL) ? strlen(meta_json) + 32 : 0;
    size_t nlen = (size_t)(r->count > 0 ? r->count : 1) * 22 + 32;
    size_t cap = 160 + r->len + xlen + clen + mlen + nlen;
    char *out = (char *)malloc(cap);
    if (out == NULL)
    {
        return NULL;
    }
    size_t pos = 0;
    int n = snprintf(out + pos, cap - pos, "{\"ok\":1");
    if (n < 0 || (size_t)n >= cap - pos) { free(out); return NULL; }
    pos += (size_t)n;
    if (columns_json != NULL)
    {
        n = snprintf(out + pos, cap - pos, ",\"columns\":%s", columns_json);
        if (n < 0 || (size_t)n >= cap - pos) { free(out); return NULL; }
        pos += (size_t)n;
    }
    n = snprintf(out + pos, cap - pos, ",\"rows\":[%s],\"count\":%d",
                 (r->buf != NULL) ? r->buf : "", r->count);
    if (n < 0 || (size_t)n >= cap - pos) { free(out); return NULL; }
    pos += (size_t)n;
    if (meta_json != NULL)
    {
        n = snprintf(out + pos, cap - pos, ",\"meta\":%s", meta_json);
        if (n < 0 || (size_t)n >= cap - pos) { free(out); return NULL; }
        pos += (size_t)n;
    }
    n = snprintf(out + pos, cap - pos, ",\"nulls\":[");
    if (n < 0 || (size_t)n >= cap - pos) { free(out); return NULL; }
    pos += (size_t)n;
    for (int i = 0; i < r->count; i++)
    {
        uint64_t mask = (r->nulls != NULL) ? r->nulls[i] : 0;
        n = snprintf(out + pos, cap - pos, "%s\"%016llx\"", i > 0 ? "," : "",
                     (unsigned long long)mask);
        if (n < 0 || (size_t)n >= cap - pos) { free(out); return NULL; }
        pos += (size_t)n;
    }
    n = snprintf(out + pos, cap - pos, "]");
    if (n < 0 || (size_t)n >= cap - pos) { free(out); return NULL; }
    pos += (size_t)n;
    if (extra != NULL)
    {
        n = snprintf(out + pos, cap - pos, ",\"extra\":\"%s\"", extra);
        if (n < 0 || (size_t)n >= cap - pos) { free(out); return NULL; }
        pos += (size_t)n;
    }
    if (has_affected)
    {
        n = snprintf(out + pos, cap - pos, ",\"affected\":%d", affected);
        if (n < 0 || (size_t)n >= cap - pos) { free(out); return NULL; }
        pos += (size_t)n;
    }
    if (has_insert_id)
    {
        n = snprintf(out + pos, cap - pos, ",\"insert_id\":%lld", insert_id);
        if (n < 0 || (size_t)n >= cap - pos) { free(out); return NULL; }
        pos += (size_t)n;
    }
    snprintf(out + pos, cap - pos, "}");
    return out;
}

static char *json_ok_cols_meta(rows_t *r, const char *extra, const char *columns_json,
                               const char *meta_json)
{
    return json_ok_cols_full(r, extra, columns_json, meta_json, 0, 0, 0, 0);
}

static char *json_ok_cols(rows_t *r, const char *extra, const char *columns_json)
{
    return json_ok_cols_full(r, extra, columns_json, NULL, 0, 0, 0, 0);
}

static char *json_ok_dml(rows_t *r, const char *extra, int affected, int has_insert_id,
                         long long insert_id)
{
    return json_ok_cols_full(r, extra, NULL, NULL, 1, affected, has_insert_id, insert_id);
}

static char *json_ok(rows_t *r, const char *extra)
{
    return json_ok_cols(r, extra, NULL);
}

/* ---- 结果列元数据（供 MySQL 协议前端构造 ColumnDefinition41） ---- */
typedef struct
{
    char name[96];
    char org_name[96];
    char table[64];
    char type[16];
    int nullable;
    int length;
    int decimals;
    int pk;
    int autoinc;
} sql_col_meta_t;

static void col_meta_from_student(sql_col_meta_t *m, int ci)
{
    static const char *const names[11] = {
        "id", "student_no", "name", "gender", "age", "major",
        "grade", "course", "score", "email", "phone"};
    static const char *const types[11] = {
        "int", "varchar", "varchar", "char", "int", "varchar",
        "char", "varchar", "int", "varchar", "varchar"};
    static const int lens[11] = {11, 16, 64, 8, 11, 32, 16, 32, 11, 64, 32};
    if (ci >= 0 && ci < 11)
    {
        snprintf(m->type, sizeof(m->type), "%s", types[ci]);
        m->length = lens[ci];
    }
    else
    {
        snprintf(m->type, sizeof(m->type), "varchar");
        m->length = 255;
    }
    m->decimals = 0;
    m->nullable = 0;
    m->pk = (ci == 0) ? 1 : 0;
    m->autoinc = 0;
    (void)names;
}

static void col_meta_from_desc(sql_col_meta_t *m, const char *label, const char *org,
                               const char *table, const row_desc_t *d, int ci,
                               const table_schema_t *sch, int pk_col)
{
    memset(m, 0, sizeof(*m));
    snprintf(m->name, sizeof(m->name), "%s", label != NULL ? label : "");
    snprintf(m->org_name, sizeof(m->org_name), "%s", org != NULL ? org : m->name);
    snprintf(m->table, sizeof(m->table), "%s", table != NULL ? table : "");
    m->nullable = 1;
    m->length = 255;
    snprintf(m->type, sizeof(m->type), "varchar");
    if (sch != NULL && d != NULL && d->is_schema && ci >= 0 && ci < (int)sch->ncols)
    {
        const gcol_def_t *c = &sch->cols[ci];
        m->nullable = c->not_null ? 0 : 1;
        m->pk = (ci == pk_col) ? 1 : 0;
        m->autoinc = (c->flags & GCOL_FLAG_AUTO_INC) ? 1 : 0;
        switch (c->type)
        {
        case GCOL_INT:
            snprintf(m->type, sizeof(m->type), "int");
            m->length = 11;
            break;
        case GCOL_BIGINT:
            snprintf(m->type, sizeof(m->type), "bigint");
            m->length = 20;
            break;
        case GCOL_DECIMAL:
            snprintf(m->type, sizeof(m->type), "decimal");
            m->length = c->arg1 > 0 ? c->arg1 : 10;
            m->decimals = c->arg2;
            break;
        case GCOL_VARCHAR:
            snprintf(m->type, sizeof(m->type), "varchar");
            m->length = c->arg1 > 0 ? c->arg1 : 255;
            break;
        case GCOL_CHAR:
            snprintf(m->type, sizeof(m->type), "char");
            m->length = c->arg1 > 0 ? c->arg1 : 1;
            break;
        case GCOL_DATE:
            snprintf(m->type, sizeof(m->type), "date");
            m->length = 10;
            break;
        default:
            break;
        }
        return;
    }
    if (d != NULL && ci >= 0 && ci < d->ncols)
    {
        if (d->is_schema)
        {
            if (d->cols[ci].kind == ROW_COL_INT)
            {
                snprintf(m->type, sizeof(m->type), "int");
                m->length = 11;
                m->nullable = d->cols[ci].nullable ? 1 : 0;
            }
            else if (d->cols[ci].kind == ROW_COL_DECIMAL)
            {
                snprintf(m->type, sizeof(m->type), "decimal");
                m->length = 10;
                m->decimals = 2;
                m->nullable = d->cols[ci].nullable ? 1 : 0;
            }
            else
            {
                snprintf(m->type, sizeof(m->type), "varchar");
                m->length = d->cols[ci].width > 0 ? d->cols[ci].width : 255;
                m->nullable = d->cols[ci].nullable ? 1 : 0;
            }
            m->pk = (ci == pk_col) ? 1 : 0;
        }
        else
        {
            col_meta_from_student(m, ci);
        }
    }
}

static int col_meta_to_json(const sql_col_meta_t *cols, int n, char *out, size_t cap)
{
    size_t pos = 0;
    int w = snprintf(out, cap, "[");
    if (w < 0 || (size_t)w >= cap) return -1;
    pos += (size_t)w;
    for (int i = 0; i < n; i++)
    {
        const sql_col_meta_t *m = &cols[i];
        w = snprintf(out + pos, cap - pos,
                     "%s{\"n\":\"%s\",\"o\":\"%s\",\"t\":\"%s\",\"ty\":\"%s\","
                     "\"nl\":%d,\"len\":%d,\"dec\":%d,\"pk\":%d,\"ai\":%d}",
                     i > 0 ? "," : "", m->name, m->org_name, m->table, m->type,
                     m->nullable, m->length, m->decimals, m->pk, m->autoinc);
        if (w < 0 || (size_t)w >= cap - pos) return -1;
        pos += (size_t)w;
    }
    w = snprintf(out + pos, cap - pos, "]");
    if (w < 0 || (size_t)w >= cap) return -1;
    return 0;
}

static void agg_meta_label(const stmt_t *st, int i, char *lab, size_t cap)
{
    int n = st->nsel > 0 ? st->nsel : st->nagg;
    (void)n;
    if (st->nsel > 0 && st->sel_is_agg[i])
    {
        int ai = st->sel_ref[i];
        if (ai >= 0 && ai < st->nagg && st->agg_alias[ai][0] != '\0')
        {
            snprintf(lab, cap, "%s", st->agg_alias[ai]);
            return;
        }
        if (ai >= 0 && ai < st->nagg)
        {
            agg_label(st, ai, lab, cap);
            return;
        }
    }
    if (st->nsel > 0 && st->sel_alias[i][0] != '\0')
    {
        snprintf(lab, cap, "%s", st->sel_alias[i]);
    }
    else if (st->nsel > 0)
    {
        snprintf(lab, cap, "%s", st->sel_col_name[i]);
    }
    else if (st->nagg > i)
    {
        agg_label(st, i, lab, cap);
    }
    else
    {
        snprintf(lab, cap, "?");
    }
}

static int build_query_meta_json(const stmt_t *qst, const row_desc_t *d,
                                 const table_schema_t *sch, int pk_col, const char *table,
                                 char *out, size_t cap)
{
    sql_col_meta_t metas[STMT_MAX_COLS];
    int n = 0;
    if (qst->nproj > 0)
    {
        for (int i = 0; i < qst->nproj && i < STMT_MAX_COLS; i++)
        {
            int ci = (d != NULL) ? row_desc_col_index(d, qst->proj_name[i]) : -1;
            const char *label = (qst->proj_alias[i][0] != '\0') ? qst->proj_alias[i]
                                                                : sql_bare_label(qst->proj_name[i]);
            col_meta_from_desc(&metas[n], label, qst->proj_name[i], table, d, ci, sch, pk_col);
            metas[n].pk = (ci >= 0 && pk_col >= 0 && ci == pk_col) ? 1 : 0;
            n++;
        }
    }
    else if (d != NULL)
    {
        for (int i = 0; i < d->ncols && i < STMT_MAX_COLS; i++)
        {
            col_meta_from_desc(&metas[n], sql_bare_label(d->cols[i].name),
                               sql_bare_label(d->cols[i].name), table, d, i,
                               sch, pk_col);
            n++;
        }
    }
    return col_meta_to_json(metas, n, out, cap);
}

static int build_agg_meta_json(const stmt_t *st, const row_desc_t *d,
                               const table_schema_t *sch, int pk_col, const char *table,
                               char *out, size_t cap)
{
    sql_col_meta_t metas[STMT_MAX_COLS];
    int n = st->nsel > 0 ? st->nsel : st->nagg;
    if (n > STMT_MAX_COLS) n = STMT_MAX_COLS;
    for (int i = 0; i < n; i++)
    {
        char lab[96];
        agg_meta_label(st, i, lab, sizeof(lab));
        int is_agg = (st->nsel > 0) ? st->sel_is_agg[i] : 1;
        if (!is_agg)
        {
            int ci = (d != NULL) ? st->sel_ref[i] : -1;
            const char *org = (st->nsel > 0 && st->sel_col_name[i][0] != '\0')
                                  ? st->sel_col_name[i] : lab;
            col_meta_from_desc(&metas[i], lab, org, table, d, ci, sch, pk_col);
        }
        else
        {
            int ai = (st->nsel > 0) ? st->sel_ref[i] : i;
            if (ai < 0 || ai >= st->nagg)
            {
                col_meta_from_desc(&metas[i], lab, lab, table, d, -1, sch, pk_col);
                continue;
            }
            int af = st->agg_func[ai];
            const char *arg = st->agg_col_name[ai];
            int ci = (d != NULL && arg[0] != '\0') ? row_desc_col_index(d, arg) : -1;
            col_meta_from_desc(&metas[i], lab, lab, table, d, ci, sch, pk_col);
            metas[i].pk = 0;
            metas[i].autoinc = 0;
            if (af == AGG_COUNT)
            {
                snprintf(metas[i].type, sizeof(metas[i].type), "int");
                metas[i].length = 20;
                metas[i].decimals = 0;
                metas[i].nullable = 0;
            }
            else if (af == AGG_SUM || af == AGG_AVG)
            {
                snprintf(metas[i].type, sizeof(metas[i].type), "decimal");
                metas[i].length = 20;
                metas[i].decimals = 2;
                metas[i].nullable = 1;
            }
            else
            {
                metas[i].nullable = 1;
            }
        }
    }
    return col_meta_to_json(metas, n, out, cap);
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

/* ---- 扩展 DDL/DML 辅助：INSERT 默认值/自增、ALTER TABLE ---- */

/* 将语句第 ridx 行的原始值按列清单/默认值/AUTO_INCREMENT 展开为完整一行 */
static int prepare_schema_insert_row(pager_t *pg, const db_header_t *hdr,
                                     const table_schema_t *sch, const stmt_t *st,
                                     int ridx, const char *vals_out[GEN_MAX_COLS],
                                     char stor[GEN_MAX_COLS][128],
                                     uint32_t *null_mask_out,
                                     char *err, size_t cap)
{
    int src[GEN_MAX_COLS];
    for (int i = 0; i < GEN_MAX_COLS; i++)
    {
        src[i] = -1;
        vals_out[i] = NULL;
        stor[i][0] = '\0';
    }
    *null_mask_out = 0;
    if (ridx < 0 || ridx >= st->nins_rows)
    {
        snprintf(err, cap, "INSERT 行下标非法");
        return -1;
    }
    int nvals = st->nins;
    if (st->nins_cols > 0)
    {
        if (nvals != st->nins_cols)
        {
            snprintf(err, cap, "列数与 VALUES 值数量不一致");
            return -1;
        }
        for (int j = 0; j < st->nins_cols; j++)
        {
            int col = schema_col_index(sch, st->ins_col_names[j]);
            if (col < 0)
            {
                snprintf(err, cap, "未知列: %s", st->ins_col_names[j]);
                return -1;
            }
            if (src[col] >= 0)
            {
                snprintf(err, cap, "列重复: %s", st->ins_col_names[j]);
                return -1;
            }
            src[col] = j;
        }
    }
    else
    {
        if (nvals != (int)sch->ncols)
        {
            snprintf(err, cap, "列数不匹配：表有 %u 列，VALUES 给了 %d 个",
                     (unsigned)sch->ncols, nvals);
            return -1;
        }
        for (int i = 0; i < (int)sch->ncols; i++)
        {
            src[i] = i;
        }
    }
    uint32_t nmask = st->ins_rows_null[ridx];
    uint32_t dmask = st->ins_rows_default[ridx];
    for (int i = 0; i < (int)sch->ncols; i++)
    {
        const gcol_def_t *c = &sch->cols[i];
        int gi = src[i];
        int is_null = 0;
        const char *val = NULL;
        int want_default = 0;
        if (gi >= 0)
        {
            if (dmask & (1u << gi))
            {
                want_default = 1;
                gi = -1;
            }
            else if (nmask & (1u << gi))
            {
                is_null = 1;
            }
            else
            {
                const char *raw = st->ins_rows[ridx][gi];
                val = (raw != NULL) ? raw : "";
            }
        }
        else
        {
            want_default = 1;
        }
        int auto_col = (c->flags & GCOL_FLAG_AUTO_INC) != 0;
        if (gi < 0)
        {
            if (auto_col && (want_default || is_null))
            {
                int64_t mx = 0;
                int found = 0;
                if (genrow_max_int(pg, hdr, sch, i, &mx, &found) != 0)
                {
                    snprintf(err, cap, "读取自增列 %s 当前最大值失败", c->name);
                    return -1;
                }
                int64_t nv = found ? mx + 1 : 1;
                if ((c->type != GCOL_BIGINT && nv > INT32_MAX) || nv < 0)
                {
                    snprintf(err, cap, "自增列 %s 已超出整数范围", c->name);
                    return -1;
                }
                snprintf(stor[i], sizeof(stor[i]), "%lld", (long long)nv);
                val = stor[i];
                is_null = 0;
            }
            else if (want_default)
            {
                if (c->has_default)
                {
                    snprintf(stor[i], sizeof(stor[i]), "%s", c->dflt);
                    val = stor[i];
                }
                else if (c->not_null)
                {
                    snprintf(err, cap, "列 %s 为 NOT NULL 且缺少值（无 DEFAULT）", c->name);
                    return -1;
                }
                else
                {
                    val = "";
                    is_null = 1;
                }
            }
            else if (is_null)
            {
                if (c->not_null)
                {
                    snprintf(err, cap, "列 %s 为 NOT NULL，不能插入 NULL", c->name);
                    return -1;
                }
                val = "";
            }
            else
            {
                val = "";
                is_null = 1;
            }
        }
        else if (is_null && auto_col)
        {
            /* 显式 INSERT ... (NULL, ...) 到自增主键：自动生成 */
            int64_t mx = 0;
            int found = 0;
            if (genrow_max_int(pg, hdr, sch, i, &mx, &found) != 0)
            {
                snprintf(err, cap, "读取自增列 %s 当前最大值失败", c->name);
                return -1;
            }
            int64_t nv = found ? mx + 1 : 1;
            if ((c->type != GCOL_BIGINT && nv > INT32_MAX) || nv < 0)
            {
                snprintf(err, cap, "自增列 %s 已超出整数范围", c->name);
                return -1;
            }
            snprintf(stor[i], sizeof(stor[i]), "%lld", (long long)nv);
            val = stor[i];
            is_null = 0;
        }
        if (is_null)
        {
            *null_mask_out |= (1u << i);
            vals_out[i] = "";
        }
        else
        {
            vals_out[i] = (val != NULL) ? val : "";
        }
    }
    return 0;
}

static const char *const LEGACY_COLS[11] = {
    "id", "student_no", "name", "gender", "age", "major",
    "grade", "course", "score", "email", "phone"};

/* 旧式学生表一行 INSERT：还原成 11 列 CSV 后走原有校验。
 * auto_id 仅在列清单省略 id 时使用（>0 有效）。 */
static int legacy_insert_from_row(const stmt_t *st, int ridx, int64_t auto_id, stmt_t *out)
{
    char cells[GEN_MAX_COLS][256];
    for (int i = 0; i < 11; i++)
    {
        cells[i][0] = '\0';
    }
    if (ridx < 0 || ridx >= st->nins_rows)
    {
        return 1;
    }
    uint32_t nmask = st->ins_rows_null[ridx];
    if (st->nins_cols > 0)
    {
        if (st->nins != st->nins_cols)
        {
            return 1;
        }
        /* 默认值：文本空串，整数 0 */
        for (int i = 0; i < 11; i++)
        {
            if (i == 0 || i == 4 || i == 8)
            {
                snprintf(cells[i], sizeof(cells[i]), "0");
            }
        }
        int saw_id = 0;
        for (int j = 0; j < st->nins_cols; j++)
        {
            int dst = -1;
            for (int i = 0; i < 11; i++)
            {
                if (strcmp(LEGACY_COLS[i], st->ins_col_names[j]) == 0)
                {
                    dst = i;
                    break;
                }
            }
            if (dst < 0)
            {
                return 1;
            }
            if (dst == 0)
            {
                saw_id = 1;
            }
            if (nmask & (1u << j))
            {
                snprintf(cells[dst], sizeof(cells[dst]), "%s",
                         (dst == 4 || dst == 8) ? "0" : "");
            }
            else
            {
                snprintf(cells[dst], sizeof(cells[dst]), "%s", st->ins_rows[ridx][j]);
            }
        }
        if (!saw_id && auto_id > 0)
        {
            snprintf(cells[0], sizeof(cells[0]), "%lld", (long long)auto_id);
        }
        if (!saw_id && auto_id <= 0)
        {
            return 2; /* 缺少 id 且无法自动生成 */
        }
    }
    else
    {
        if (st->nins != 11)
        {
            return 1;
        }
        for (int i = 0; i < 11; i++)
        {
            if (nmask & (1u << i))
            {
                snprintf(cells[i], sizeof(cells[i]), "%s", (i == 4 || i == 8) ? "0" : "");
            }
            else
            {
                snprintf(cells[i], sizeof(cells[i]), "%s", st->ins_rows[ridx][i]);
            }
        }
    }
    char csv[11 * 280];
    size_t pos = 0;
    csv[0] = '\0';
    for (int i = 0; i < 11; i++)
    {
        int w = snprintf(csv + pos, sizeof(csv) - pos, "%s%s", i > 0 ? "," : "", cells[i]);
        if (w < 0 || (size_t)w >= sizeof(csv) - pos)
        {
            return 1;
        }
        pos += (size_t)w;
    }
    memset(out, 0, sizeof(*out));
    if (stmt_parse_insert(csv, out) != 0)
    {
        return 1;
    }
    snprintf(out->table, sizeof(out->table), "%s", st->table);
    out->nowait = st->nowait;
    return 0;
}

/* 扫描旧式学生表当前最大 id；失败返回 -1 */
static int legacy_max_id(const char *db_path, txn_t *txn, int64_t *max_out)
{
    int64_t best = 0;
    pager_t *pg = pager_open_txn(db_path, 0, txn);
    if (pg == NULL)
    {
        return -1;
    }
    db_lib_t lib;
    db_table_t tbl;
    if (db_lib_load(pg, &lib) != 0 ||
        db_table_lookup(pg, &lib, "students", &tbl) != 0)
    {
        pg->close(pg);
        return -1;
    }
    uint32_t page = tbl.hdr.data_first;
    while (page != 0)
    {
        unsigned char *p = NULL;
        if (pg->get(pg, page, &p) != 0)
        {
            pg->close(pg);
            return -1;
        }
        const page_hdr_t *h = page_hdr_c(p);
        uint32_t next = h->next_page;
        for (uint32_t s = 0; s < h->n_slots; s++)
        {
            const unsigned char *row = p + page_slot_off(s, tbl.hdr.row_size);
            int64_t id = 0;
            memcpy(&id, row, 8);
            if (id > best)
            {
                best = id;
            }
        }
        page = next;
    }
    pg->close(pg);
    *max_out = best;
    return 0;
}

typedef struct
{
    char vals[GEN_MAX_COLS][256];
    uint32_t null_mask;
} alter_row_t;

/* ALTER TABLE 执行：读旧表全部行，按新 schema 重建表并回灌数据。
 * 返回 0 成功，1 表不存在，-1 失败（err 带原因）。 */
static int exec_alter_table(const char *db_path, const stmt_t *st,
                            char *msg, size_t msgcap, char *err, size_t errcap)
{
    pager_t *pg = pager_open(db_path, 1);
    if (pg == NULL)
    {
        snprintf(err, errcap, "打开数据文件失败");
        return -1;
    }
    db_lib_t lib;
    db_table_t tbl;
    int rc = db_lib_load(pg, &lib);
    if (rc == 0)
    {
        rc = db_table_lookup(pg, &lib, st->table, &tbl);
    }
    if (rc == 1)
    {
        pg->close(pg);
        snprintf(err, errcap, "表不存在: %s", st->table);
        return 1;
    }
    if (rc != 0)
    {
        pg->close(pg);
        snprintf(err, errcap, "表目录损坏");
        return -1;
    }
    if (st->alter_op == ALTER_RENAME_TABLE)
    {
        int r = db_table_rename(pg, &lib, st->table, st->alter_new_name);
        pg->close(pg);
        if (r == 0)
        {
            (void)redo_checkpoint(db_path);
            snprintf(msg, msgcap, "表 %s 已重命名为 %s", st->table, st->alter_new_name);
            return 0;
        }
        if (r == 1)
        {
            snprintf(err, errcap, "新表名已存在或旧表不存在: %s", st->alter_new_name);
            return 1;
        }
        snprintf(err, errcap, "重命名表失败");
        return -1;
    }
    if (st->alter_op == ALTER_NOOP || st->alter_op == ALTER_NONE)
    {
        pg->close(pg);
        snprintf(msg, msgcap, "索引/约束变更已接受（教学版仅维护主键索引）");
        return 0;
    }
    if (tbl.hdr.version != DB_TABLE_VERSION_SCHEMA)
    {
        pg->close(pg);
        snprintf(err, errcap, "固定 11 列学生表不支持 ALTER TABLE（请对通用表操作）");
        return -1;
    }
    table_schema_t osch;
    if (schema_load(pg, tbl.hdr.meta_page, &osch) != 0)
    {
        pg->close(pg);
        snprintf(err, errcap, "表结构定义损坏");
        return -1;
    }
    gcol_def_t ndefs[GEN_MAX_COLS];
    int nnew = 0;
    int src[GEN_MAX_COLS];
    for (int i = 0; i < GEN_MAX_COLS; i++) src[i] = -1;

    int old_index = -1;
    if (st->alter_op == ALTER_DROP_COLUMN || st->alter_op == ALTER_MODIFY_COLUMN ||
        st->alter_op == ALTER_CHANGE_COLUMN)
    {
        for (int i = 0; i < (int)osch.ncols; i++)
        {
            if (strcmp(osch.cols[i].name, st->alter_name) == 0)
            {
                old_index = i;
                break;
            }
        }
        if (old_index < 0)
        {
            pg->close(pg);
            snprintf(err, errcap, "列不存在: %s", st->alter_name);
            return -1;
        }
    }
    if (st->alter_op == ALTER_ADD_COLUMN)
    {
        for (int i = 0; i < (int)osch.ncols; i++)
        {
            if (strcmp(osch.cols[i].name, st->alter_def.name) == 0)
            {
                pg->close(pg);
                snprintf(err, errcap, "列已存在: %s", st->alter_def.name);
                return -1;
            }
            ndefs[nnew] = osch.cols[i];
            src[nnew] = i;
            nnew++;
        }
        if (nnew >= GEN_MAX_COLS)
        {
            pg->close(pg);
            snprintf(err, errcap, "列数不能超过 %d", GEN_MAX_COLS);
            return -1;
        }
        ndefs[nnew] = st->alter_def;
        src[nnew] = -1;
        nnew++;
    }
    else if (st->alter_op == ALTER_DROP_COLUMN)
    {
        if (osch.ncols <= 1)
        {
            pg->close(pg);
            snprintf(err, errcap, "不能删除最后一列");
            return -1;
        }
        for (int i = 0; i < (int)osch.ncols; i++)
        {
            if (i == old_index) continue;
            ndefs[nnew] = osch.cols[i];
            src[nnew] = i;
            nnew++;
        }
    }
    else if (st->alter_op == ALTER_MODIFY_COLUMN)
    {
        if (strcmp(st->alter_def.name, st->alter_name) != 0)
        {
            pg->close(pg);
            snprintf(err, errcap, "MODIFY 不能改名，请使用 CHANGE COLUMN");
            return -1;
        }
        for (int i = 0; i < (int)osch.ncols; i++)
        {
            ndefs[nnew] = (i == old_index) ? st->alter_def : osch.cols[i];
            src[nnew] = i;
            nnew++;
        }
    }
    else if (st->alter_op == ALTER_CHANGE_COLUMN)
    {
        for (int i = 0; i < (int)osch.ncols; i++)
        {
            if (i != old_index && strcmp(osch.cols[i].name, st->alter_def.name) == 0)
            {
                pg->close(pg);
                snprintf(err, errcap, "列名已存在: %s", st->alter_def.name);
                return -1;
            }
        }
        for (int i = 0; i < (int)osch.ncols; i++)
        {
            ndefs[nnew] = (i == old_index) ? st->alter_def : osch.cols[i];
            src[nnew] = i;
            nnew++;
        }
    }
    else
    {
        pg->close(pg);
        snprintf(err, errcap, "不支持的 ALTER TABLE 操作");
        return -1;
    }
    table_schema_t nsch;
    if (schema_from_coldefs(&nsch, ndefs, nnew, err, errcap) != 0)
    {
        pg->close(pg);
        return -1;
    }

    row_desc_t od;
    if (row_desc_schema(&od, &osch) != 0)
    {
        pg->close(pg);
        snprintf(err, errcap, "表结构定义损坏");
        return -1;
    }
    alter_row_t **rows = NULL;
    int nrows = 0;
    int rowcap = 0;
    int fail = 0;
    uint32_t page = tbl.hdr.data_first;
    while (page != 0 && !fail)
    {
        unsigned char *p = NULL;
        if (pg->get(pg, page, &p) != 0)
        {
            snprintf(err, errcap, "读取表数据失败");
            fail = 1;
            break;
        }
        const page_hdr_t *h = page_hdr_c(p);
        uint32_t next = h->next_page;
        for (uint32_t s = 0; s < h->n_slots && !fail; s++)
        {
            const unsigned char *row = p + page_slot_off(s, tbl.hdr.row_size);
            if (!row_view_alive(&od, row))
            {
                continue;
            }
            if (nrows >= rowcap)
            {
                int ncap = (rowcap == 0) ? 64 : rowcap * 2;
                alter_row_t **g = (alter_row_t **)realloc(rows, (size_t)ncap * sizeof(*rows));
                if (g == NULL)
                {
                    snprintf(err, errcap, "内存不足");
                    fail = 1;
                    break;
                }
                rows = g;
                rowcap = ncap;
            }
            alter_row_t *ar = (alter_row_t *)calloc(1, sizeof(*ar));
            if (ar == NULL)
            {
                snprintf(err, errcap, "内存不足");
                fail = 1;
                break;
            }
            for (int i = 0; i < (int)osch.ncols; i++)
            {
                if (row_view_is_null(&od, row, i))
                {
                    ar->null_mask |= (1u << i);
                }
                else if (row_view_get_text(&od, row, i, ar->vals[i], sizeof(ar->vals[i])) != 0)
                {
                    snprintf(err, errcap, "读取列 %s 数据失败", osch.cols[i].name);
                    fail = 1;
                    break;
                }
            }
            if (fail)
            {
                free(ar);
                break;
            }
            rows[nrows++] = ar;
        }
        page = next;
    }

    /* 构建新行并在删表前完成全部校验（类型/NOT NULL/主键重复） */
    alter_row_t **newrows = NULL;
    if (!fail && nrows > 0)
    {
        newrows = (alter_row_t **)calloc((size_t)nrows, sizeof(*newrows));
        if (newrows == NULL)
        {
            snprintf(err, errcap, "内存不足");
            fail = 1;
        }
    }
    int pkcol = -1;
    for (int i = 0; i < nnew; i++)
    {
        if (strcmp(ndefs[i].name, "id") == 0 && GCOL_IS_INT(ndefs[i].type))
        {
            pkcol = i;
            break;
        }
    }
    int64_t *pks = NULL;
    if (!fail && nrows > 0)
    {
        pks = (int64_t *)malloc((size_t)nrows * sizeof(*pks));
        if (pks == NULL)
        {
            snprintf(err, errcap, "内存不足");
            fail = 1;
        }
    }
    for (int r = 0; r < nrows && !fail; r++)
    {
        alter_row_t *nr = (alter_row_t *)calloc(1, sizeof(*nr));
        if (nr == NULL)
        {
            snprintf(err, errcap, "内存不足");
            fail = 1;
            break;
        }
        for (int i = 0; i < nnew; i++)
        {
            int oi = src[i];
            if (oi >= 0)
            {
                snprintf(nr->vals[i], sizeof(nr->vals[i]), "%s", rows[r]->vals[oi]);
                if (rows[r]->null_mask & (1u << oi))
                {
                    nr->null_mask |= (1u << i);
                }
            }
            else
            {
                const gcol_def_t *c = &ndefs[i];
                int auto_col = (c->flags & GCOL_FLAG_AUTO_INC) ||
                               ((c->flags & GCOL_FLAG_PRIMARY) && GCOL_IS_INT(c->type));
                if (auto_col)
                {
                    snprintf(nr->vals[i], sizeof(nr->vals[i]), "%d", r + 1);
                }
                else if (c->has_default)
                {
                    snprintf(nr->vals[i], sizeof(nr->vals[i]), "%s", c->dflt);
                }
                else if (c->not_null)
                {
                    snprintf(err, errcap, "新增列 %s 为 NOT NULL 且没有 DEFAULT，无法回填 %d 行",
                             c->name, nrows);
                    free(nr);
                    fail = 1;
                    break;
                }
                else
                {
                    nr->null_mask |= (1u << i);
                }
            }
        }
        if (fail)
        {
            break;
        }
        const char *vptrs[GEN_MAX_COLS];
        for (int i = 0; i < nnew; i++) vptrs[i] = nr->vals[i];
        unsigned char tmprow[PAGE_BODY_SIZE];
        char e2[192];
        e2[0] = '\0';
        if (schema_encode_row(&nsch, vptrs, nr->null_mask, nnew, tmprow,
                              sizeof(tmprow), e2, sizeof(e2)) != 0)
        {
            snprintf(err, errcap, "第 %d 行无法转换：%s", r + 1, e2[0] ? e2 : "类型不兼容");
            free(nr);
            fail = 1;
            break;
        }
        if (pkcol >= 0)
        {
            if (nr->null_mask & (1u << pkcol))
            {
                snprintf(err, errcap, "第 %d 行主键 id 为 NULL", r + 1);
                free(nr);
                fail = 1;
                break;
            }
            char *end = NULL;
            long long idv = strtoll(nr->vals[pkcol], &end, 10);
            if (end == nr->vals[pkcol] || *end != '\0' || idv <= 0)
            {
                snprintf(err, errcap, "第 %d 行主键 id 必须为正整数", r + 1);
                free(nr);
                fail = 1;
                break;
            }
            for (int q = 0; q < r; q++)
            {
                if (pks[q] == (int64_t)idv)
                {
                    snprintf(err, errcap, "第 %d 行主键重复: %lld", r + 1, idv);
                    fail = 1;
                    break;
                }
            }
            if (fail)
            {
                free(nr);
                break;
            }
            pks[r] = (int64_t)idv;
        }
        newrows[r] = nr;
    }

    if (!fail)
    {
        if (db_table_drop(pg, &lib, st->table) != 0)
        {
            snprintf(err, errcap, "重建表失败（删除旧表出错）");
            fail = 1;
        }
    }
    db_table_t ntbl;
    if (!fail)
    {
        if (db_table_create_schema(pg, &lib, st->table, &nsch, &ntbl) != 0)
        {
            snprintf(err, errcap, "重建表失败（创建新表出错）");
            fail = 1;
        }
    }
    if (!fail)
    {
        for (int r = 0; r < nrows; r++)
        {
            const char *vptrs[GEN_MAX_COLS];
            for (int i = 0; i < nnew; i++) vptrs[i] = newrows[r]->vals[i];
            gen_insert_out_t go;
            memset(&go, 0, sizeof(go));
            char e2[192];
            e2[0] = '\0';
            if (genrow_insert(db_path, 0, pg, &ntbl.hdr, &nsch, vptrs,
                              newrows[r]->null_mask, nnew, &go, e2, sizeof(e2)) != 0)
            {
                snprintf(err, errcap, "回填数据失败：%s", e2[0] ? e2 : "未知错误");
                fail = 1;
                break;
            }
        }
    }
    pg->close(pg);
    if (rows != NULL)
    {
        for (int i = 0; i < nrows; i++) free(rows[i]);
        free(rows);
    }
    if (newrows != NULL)
    {
        for (int i = 0; i < nrows; i++) free(newrows[i]);
        free(newrows);
    }
    free(pks);
    if (fail)
    {
        return -1;
    }
    (void)redo_checkpoint(db_path);
    snprintf(msg, msgcap, "表 %s 已修改（%d 行，%u 列）", st->table, nrows, (unsigned)nnew);
    return 0;
}
static char *server_exec_sql_parsed(server_t *server, const char *sql,
                                    const stmt_t *in_st, session_slot_t *sess)
{
    const char *db_path = NULL;
    char db_buf[1024];
    char derr[256];
    derr[0] = '\0';

    /* 恢复只在进程启动（main）做一次；请求中重放会打断活动事务 */

    stmt_t st;
    memcpy(&st, in_st, sizeof(st));
    (void)sql;

    /* CREATE / DROP DATABASE：目录模式下对应增删 <库名>.csdb 文件 */
    if (st.type == STMT_CREATE_DATABASE || st.type == STMT_DROP_DATABASE)
    {
        rows_t r;
        memset(&r, 0, sizeof(r));
        if (sess->txn != NULL && sess->txn->is_active(sess->txn))
        {
            return json_err("事务内不支持 CREATE/DROP DATABASE，请先 COMMIT 或 ROLLBACK");
        }
        if (!db_name_ok(st.db_name))
        {
            return json_err("库名非法（只允许字母、数字、下划线、连字符）");
        }
        if (!server->is_dir)
        {
            char cur[64];
            db_name_from_path(server->db_path, cur, sizeof(cur));
            if (cur[0] == '\0') snprintf(cur, sizeof(cur), "csdb");
            if (st.type == STMT_CREATE_DATABASE && strcmp(cur, st.db_name) == 0)
            {
                char extra[128];
                snprintf(extra, sizeof(extra), "数据库已存在: %s", cur);
                return json_ok(&r, extra);
            }
            return json_err("单文件模式不支持 CREATE/DROP DATABASE");
        }
        char path[1024];
        if (dir_build_db_path(server->db_path, st.db_name, path, sizeof(path)) != 0)
        {
            return json_err("库名非法或路径过长");
        }
        if (st.type == STMT_CREATE_DATABASE)
        {
            if (file_exists_regular(path))
            {
                if (st.if_not_exists)
                {
                    char extra[128];
                    snprintf(extra, sizeof(extra), "数据库已存在: %s", st.db_name);
                    return json_ok(&r, extra);
                }
                char em[256];
                snprintf(em, sizeof(em), "数据库已存在: %s", st.db_name);
                return json_err(em);
            }
            if (dir_create_empty_db(path) != 0)
            {
                return json_err("创建数据库文件失败");
            }
            char extra[128];
            snprintf(extra, sizeof(extra), "已创建数据库 %s", st.db_name);
            return json_ok(&r, extra);
        }
        if (!file_exists_regular(path))
        {
            if (st.if_exists)
            {
                char extra[128];
                snprintf(extra, sizeof(extra), "数据库不存在: %s", st.db_name);
                return json_ok(&r, extra);
            }
            char em[256];
            snprintf(em, sizeof(em), "数据库不存在: %s", st.db_name);
            return json_err(em);
        }
        if (remove(path) != 0)
        {
            return json_err("删除数据库文件失败");
        }
        char side[1200];
        snprintf(side, sizeof(side), "%s-redo", path);
        remove(side);
        snprintf(side, sizeof(side), "%s-undo", path);
        remove(side);
        if (strcmp(sess->db_name, st.db_name) == 0)
        {
            sess->db_name[0] = '\0';
        }
        char extra[128];
        snprintf(extra, sizeof(extra), "已删除数据库 %s", st.db_name);
        return json_ok(&r, extra);
    }

    /* USE <库名>：仅切换当前会话的默认库 */
    if (st.type == STMT_USE)
    {
        rows_t r;
        memset(&r, 0, sizeof(r));
        if (!server->is_dir)
        {
            char cur[64];
            db_name_from_path(server->db_path, cur, sizeof(cur));
            if (strcmp(cur, st.use_db) == 0)
            {
                char extra[128];
                snprintf(extra, sizeof(extra), "当前数据库: %s", cur);
                return json_ok(&r, extra);
            }
            char em[256];
            snprintf(em, sizeof(em), "数据库不存在: %s（单文件模式仅绑定 %s）",
                     st.use_db, cur[0] ? cur : "csdb");
            return json_err(em);
        }
        if (!db_name_ok(st.use_db))
        {
            return json_err("库名非法（只允许字母、数字、下划线、连字符）");
        }
        char path[1024];
        if (dir_build_db_path(server->db_path, st.use_db, path, sizeof(path)) != 0 ||
            !file_exists_regular(path))
        {
            char em[256];
            snprintf(em, sizeof(em), "数据库不存在: %s（可用 SHOW DATABASES 查看）", st.use_db);
            return json_err(em);
        }
        if (sess->txn != NULL && sess->txn->is_active(sess->txn))
        {
            return json_err("事务内不支持切换数据库，请先 COMMIT 或 ROLLBACK");
        }
        snprintf(sess->db_name, sizeof(sess->db_name), "%s", st.use_db);
        char extra[128];
        snprintf(extra, sizeof(extra), "已切换到数据库 %s", st.use_db);
        return json_ok(&r, extra);
    }

    /* SHOW DATABASES：不需要先选库 */
    if (st.type == STMT_SHOW_DATABASES)
    {
        rows_t r;
        memset(&r, 0, sizeof(r));
        if (server->is_dir)
        {
            char names[128][64];
            int n = dir_list_dbs(server->db_path, names, 128);
            if (n < 0)
            {
                rows_free(&r);
                return json_err("数据目录不可读，请检查启动路径");
            }
            for (int i = 0; i < n; i++)
            {
                if (rows_push(&r, names[i]) != 0)
                {
                    rows_free(&r);
                    return json_err("内存不足");
                }
            }
        }
        else
        {
            char dbname[256];
            db_name_from_path(server->db_path, dbname, sizeof(dbname));
            if (dbname[0] == '\0')
            {
                snprintf(dbname, sizeof(dbname), "csdb");
            }
            if (rows_push(&r, dbname) != 0)
            {
                rows_free(&r);
                return json_err("内存不足");
            }
        }
        char *out = json_ok_cols(&r, NULL, "[\"Database\"]");
        rows_free(&r);
        return (out != NULL) ? out : json_err("内存不足");
    }

    /* SELECT 常量（如 SELECT 1）：不需要数据库 */
    if (st.type == STMT_QUERY && st.is_const_select)
    {
        if (st.const_nows != 0)
        {
            time_t nowt = time(NULL);
            struct tm *tmv = localtime(&nowt);
            char nb[32];
            if (tmv != NULL)
            {
                strftime(nb, sizeof(nb), "%Y-%m-%d %H:%M:%S", tmv);
            }
            else
            {
                snprintf(nb, sizeof(nb), "1970-01-01 00:00:00");
            }
            for (int i = 0; i < st.nconst; i++)
            {
                if (st.const_nows & (1u << i))
                {
                    snprintf(st.const_vals[i], sizeof(st.const_vals[i]), "%s", nb);
                }
            }
        }
        rows_t r;
        memset(&r, 0, sizeof(r));
        char line[4096];
        size_t pos = 0;
        line[0] = '\0';
        for (int i = 0; i < st.nconst; i++)
        {
            char cell[768];
            if (st.const_nulls & (1u << i))
            {
                cell[0] = '\0';
            }
            else
            {
                csv_escape(st.const_vals[i], cell, sizeof(cell));
            }
            int w = snprintf(line + pos, sizeof(line) - pos, "%s%s",
                             i > 0 ? "," : "", cell);
            if (w < 0 || (size_t)w >= sizeof(line) - pos)
            {
                rows_free(&r);
                return json_err("内存不足");
            }
            pos += (size_t)w;
        }
        if (rows_push_mask(&r, line, (uint64_t)st.const_nulls) != 0)
        {
            rows_free(&r);
            return json_err("内存不足");
        }
        char cols[1024];
        size_t cpos = 0;
        cols[0] = '\0';
        cols[cpos++] = '[';
        cols[cpos] = '\0';
        for (int i = 0; i < st.nconst; i++)
        {
            int w = snprintf(cols + cpos, sizeof(cols) - cpos, "%s\"%s\"",
                             i > 0 ? "," : "", st.const_names[i]);
            if (w < 0 || (size_t)w >= sizeof(cols) - cpos)
            {
                rows_free(&r);
                return json_err("内存不足");
            }
            cpos += (size_t)w;
        }
        snprintf(cols + cpos, sizeof(cols) - cpos, "]");
        sql_col_meta_t cmeta[STMT_MAX_COLS];
        memset(cmeta, 0, sizeof(cmeta));
        int cn = st.nconst < STMT_MAX_COLS ? st.nconst : STMT_MAX_COLS;
        for (int i = 0; i < cn; i++)
        {
            snprintf(cmeta[i].name, sizeof(cmeta[i].name), "%s", st.const_names[i]);
            snprintf(cmeta[i].org_name, sizeof(cmeta[i].org_name), "%s", st.const_names[i]);
            snprintf(cmeta[i].type, sizeof(cmeta[i].type), "varchar");
            cmeta[i].nullable = (st.const_nulls & (1u << i)) ? 1 : 0;
            cmeta[i].length = 255;
            const char *v = st.const_vals[i];
            int isint = (*v != '\0');
            for (const char *q = v; *q != '\0'; q++)
            {
                if (!((*q >= '0' && *q <= '9') || *q == '-' || *q == '+'))
                {
                    isint = 0;
                    break;
                }
            }
            if (isint && v[0] != '\0')
            {
                snprintf(cmeta[i].type, sizeof(cmeta[i].type), "int");
                cmeta[i].length = 20;
            }
        }
        char meta[4096];
        if (col_meta_to_json(cmeta, cn, meta, sizeof(meta)) != 0)
        {
            rows_free(&r);
            return json_err("内存不足");
        }
        char *out = json_ok_cols_meta(&r, NULL, cols, meta);
        rows_free(&r);
        return (out != NULL) ? out : json_err("内存不足");
    }

    /* 其余语句需要已绑定的数据库（单文件自动绑定；目录模式需先 USE） */
    if (st.type != STMT_SHOW_LOCKS)
    {
        if (resolve_session_db(server, sess, db_buf, sizeof(db_buf), derr, sizeof(derr)) != 0)
        {
            return json_err(derr);
        }
        db_path = db_buf;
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
        (st.type == STMT_CREATE_TABLE || st.type == STMT_DROP_TABLE ||
         st.type == STMT_ALTER_TABLE || st.type == STMT_CREATE_INDEX ||
         st.type == STMT_DROP_INDEX))
    {
        return json_err("事务内不支持 CREATE/DROP/ALTER TABLE，请先 COMMIT 或 ROLLBACK");
    }
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    struct timespec t1;
    double ms = 0;

    if (st.type == STMT_QUERY)
    {
        /* v7.0 第3步：解析器只存列名，这里打开目标表拿 row_desc_t，把列名按目标表 schema
         * 解析成列下标（学生表与通用表同一套路径），非法列/类型在这里直接报错。
         * 通用表与列下标无关的“只放行 SELECT *”限制已移除。 */
        const char *gname = (st.table[0] != '\0') ? st.table : "students";
        pager_t *gpg = pager_open_txn(db_path, 0, txn);
        int gen_table = 0;
        int have_desc = 0;
        int have_sch = 0;
        int pk_col = -1;
        row_desc_t q_desc;
        memset(&q_desc, 0, sizeof(q_desc));
        table_schema_t gsch;
        memset(&gsch, 0, sizeof(gsch));
        char gen_cols[768];
        gen_cols[0] = '\0';
        if (gpg != NULL)
        {
            db_lib_t glib;
            db_table_t gtbl;
            if (db_lib_load(gpg, &glib) == 0 &&
                db_table_lookup(gpg, &glib, gname, &gtbl) == 0 &&
                row_desc_load(gpg, &gtbl.hdr, &q_desc) == 0)
            {
                have_desc = 1;
                if (gtbl.hdr.version == DB_TABLE_VERSION_SCHEMA)
                {
                    gen_table = 1;
                    if (schema_load(gpg, gtbl.hdr.meta_page, &gsch) == 0)
                    {
                        have_sch = 1;
                        pk_col = schema_pk_col(&gsch);
                    }
                    size_t gpos = 0;
                    int gn = snprintf(gen_cols, sizeof(gen_cols), "[");
                    gpos += (size_t)gn;
                    for (int i = 0; i < q_desc.ncols; i++)
                    {
                        gn = snprintf(gen_cols + gpos, sizeof(gen_cols) - gpos, "%s\"%s\"",
                                      i > 0 ? "," : "", q_desc.cols[i].name);
                        if (gn < 0 || (size_t)gn >= sizeof(gen_cols) - gpos)
                        {
                            gpos = 0;
                            break;
                        }
                        gpos += (size_t)gn;
                    }
                    if (gpos > 0)
                    {
                        snprintf(gen_cols + gpos, sizeof(gen_cols) - gpos, "]");
                    }
                }
            }
            gpg->close(gpg);
        }
        if (st.njoins > 0)
        {
            if (sql_load_join_desc(db_path, txn, &st, &q_desc) != 0)
            {
                return json_err("JOIN 表不存在或列数超过上限");
            }
            have_desc = 1;
            have_sch = 0;
            gen_table = 1;
            pk_col = -1;
        }
        if (!have_sch && have_desc && !q_desc.is_schema)
        {
            pk_col = row_desc_pk_col(&q_desc);
        }
        stmt_t qst = st;
        if (have_desc)
        {
            char rerr[256];
            if (stmt_resolve(&qst, &q_desc, rerr, sizeof(rerr)) != 0)
            {
                return json_err(rerr);
            }
        }
        /* EXPLAIN：只生成计划，不执行 */
        if (qst.explain)
        {
            rows_t pr;
            memset(&pr, 0, sizeof(pr));
            if (explain_build(&qst, have_desc ? &q_desc : NULL, &pr) != 0)
            {
                rows_free(&pr);
                return json_err("内存不足");
            }
            char *out = json_ok_cols(&pr, NULL, "[\"QUERY PLAN\"]");
            rows_free(&pr);
            return (out != NULL) ? out : json_err("内存不足");
        }

        /* 聚合 / GROUP BY：每组一行（无分组时单行，HAVING 可过滤为 0 行） */
        if (qst.is_aggregate)
        {
            rows_t ar;
            memset(&ar, 0, sizeof(ar));
            agg_rows_ctx_t actx;
            actx.rows = &ar;
            int arc = exec_aggregate_cb_mask(db_path, txn, &qst, t0, agg_csv_mask_push, &actx);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            ms = (t1.tv_sec - t0.tv_sec) * 1000.0 +
                 (t1.tv_nsec - t0.tv_nsec) / 1e6;
            if (arc != 0)
            {
                rows_free(&ar);
                return json_db_err("聚合查询失败（表不存在 / 索引损坏 / IO 错误）");
            }
            char cols[1024];
            if (agg_columns_json(&qst, cols, sizeof(cols)) != 0)
            {
                rows_free(&ar);
                return json_err("内存不足");
            }
            char meta[8192];
            if (build_agg_meta_json(&qst, have_desc ? &q_desc : NULL,
                                    have_sch ? &gsch : NULL, pk_col, gname,
                                    meta, sizeof(meta)) != 0)
            {
                rows_free(&ar);
                return json_err("内存不足");
            }
            char extra[80];
            snprintf(extra, sizeof(extra), "%s查询用时 %.3f ms",
                     qst.has_group ? "分组聚合" : "聚合", ms);
            char *out = json_ok_cols_meta(&ar, extra, cols, meta);
            rows_free(&ar);
            return (out != NULL) ? out : json_err("内存不足");
        }

        sql_collect_t sc;
        memset(&sc, 0, sizeof(sc));
        sc.st = &qst;
        stmt_t distinct_scan = qst;
        if (qst.distinct && (qst.limit > 0 || qst.offset > 0))
        {
            /* 原始行 LIMIT 会让去重后数量不足；排序/扫描全部候选，去重时再截断 */
            distinct_scan.limit = 0;
            distinct_scan.offset = 0;
        }
        int rc = exec_query_cb(db_path, txn, &distinct_scan, t0, sql_collect_row, &sc);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        ms = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
        if (rc == 1 && qst.has_where)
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
        char cols[768];
        char meta[8192];
        const char *cols_json = NULL;
        const char *meta_json = NULL;
        if (have_desc)
        {
            size_t pos = 0;
            int nout = qst.nproj > 0 ? qst.nproj : q_desc.ncols;
            int n = snprintf(cols, sizeof(cols), "[");
            pos += (size_t)n;
            for (int i = 0; i < nout; i++)
            {
                const char *col_label;
                if (qst.nproj > 0)
                {
                    col_label = (qst.proj_alias[i][0] != '\0') ? qst.proj_alias[i]
                                                               : sql_bare_label(qst.proj_name[i]);
                }
                else
                {
                    col_label = sql_bare_label(q_desc.cols[i].name);
                }
                n = snprintf(cols + pos, sizeof(cols) - pos, "%s\"%s\"",
                             i > 0 ? "," : "", col_label);
                if (n < 0 || (size_t)n >= sizeof(cols) - pos)
                {
                    sql_collect_free(&sc);
                    return json_err("内存不足");
                }
                pos += (size_t)n;
            }
            snprintf(cols + pos, sizeof(cols) - pos, "]");
            cols_json = cols;
            if (build_query_meta_json(&qst, &q_desc, have_sch ? &gsch : NULL, pk_col,
                                      gname, meta, sizeof(meta)) == 0)
            {
                meta_json = meta;
            }
        }
        else if (gen_table && gen_cols[0] == '[')
        {
            cols_json = gen_cols;
        }
        char *out = json_ok_cols_meta(&sc.rows, extra, cols_json, meta_json);
        sql_collect_free(&sc);
        return (out != NULL) ? out : json_err("内存不足");
    }
    if (st.type == STMT_UPDATE)
    {
        int use_general = st.nconds > 0 || st.nupd > 1 || st.has_order ||
                          st.limit > 0 || !st.has_where;
        if (use_general)
        {
            exec_where_out_t wo;
            memset(&wo, 0, sizeof(wo));
            int rc = exec_update_where(db_path, txn, &st, &wo);
            if (rc != 0)
            {
                int lock_fail = (lock_mgr_last_error()[0] != '\0');
                if (txn != NULL && txn->is_active(txn))
                {
                    (void)txn->rollback(txn);
                    sess->txn = NULL;
                    if (lock_fail)
                    {
                        return json_err(lock_mgr_last_error());
                    }
                    char em[320];
                    snprintf(em, sizeof(em), "%s，事务已回滚",
                             wo.err[0] ? wo.err : "更新失败");
                    return json_err(em);
                }
                if (wo.err[0] != '\0')
                {
                    return json_err(wo.err);
                }
                return json_db_err("更新失败");
            }
            rows_t r;
            memset(&r, 0, sizeof(r));
            char extra[96];
            snprintf(extra, sizeof(extra), "已更新 %d 行", wo.affected);
            return json_ok_dml(&r, extra, wo.affected, 0, 0);
        }
        int rc = exec_update(db_path, txn, &st);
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
        return json_ok_dml(&r, "已更新 1 行", 1, 0, 0);
    }
    if (st.type == STMT_DELETE)
    {
        int use_general = st.nconds > 0 || st.has_order || st.limit > 0 || !st.has_where;
        if (use_general)
        {
            exec_where_out_t wo;
            memset(&wo, 0, sizeof(wo));
            int rc = exec_delete_where(db_path, txn, &st, &wo);
            if (rc != 0)
            {
                int lock_fail = (lock_mgr_last_error()[0] != '\0');
                if (txn != NULL && txn->is_active(txn))
                {
                    (void)txn->rollback(txn);
                    sess->txn = NULL;
                    if (lock_fail)
                    {
                        return json_err(lock_mgr_last_error());
                    }
                    char em[320];
                    snprintf(em, sizeof(em), "%s，事务已回滚",
                             wo.err[0] ? wo.err : "删除失败");
                    return json_err(em);
                }
                if (wo.err[0] != '\0')
                {
                    return json_err(wo.err);
                }
                return json_db_err("删除失败");
            }
            rows_t r;
            memset(&r, 0, sizeof(r));
            char extra[96];
            snprintf(extra, sizeof(extra), "已删除 %d 行", wo.affected);
            return json_ok_dml(&r, extra, wo.affected, 0, 0);
        }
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
        return json_ok_dml(&r, "已删除 1 行", 1, 0, 0);
    }
    if (st.type == STMT_INSERT)
    {
        stmt_t legacy_st;
        const stmt_t *use = &st;
        if (st.nins > 0)
        {
            /* SQL INSERT：先看目标表是通用 schema 表还是旧式学生表 */
            const char *iname = (st.table[0] != '\0') ? st.table : "students";
            int nrows = st.nins_rows > 0 ? st.nins_rows : 1;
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
                int rc2 = 0;
                ipg->close(ipg);
                (void)rc2;
                return json_err("表不存在");
            }
            if (trc != 0)
            {
                ipg->close(ipg);
                return json_err("插入失败（读取表元数据错误）");
            }
            if (itbl.hdr.version == DB_TABLE_VERSION_SCHEMA)
            {
                ipg->close(ipg);
                /* 通用表 INSERT 走事务：自动提交时创建隐式事务，保证 undo 与页锁 */
                txn_t *impl_it = NULL;
                txn_t *itxn = txn;
                if (itxn == NULL)
                {
                    if (txn_begin(db_path, &impl_it) != 0)
                    {
                        return json_err("插入失败（开启隐式事务失败，活动事务槽位可能已满）");
                    }
                    itxn = impl_it;
                }
                ipg = pager_open_txn(db_path, 1, itxn);
                if (ipg == NULL)
                {
                    if (impl_it != NULL) (void)impl_it->rollback(impl_it);
                    return json_err("打开数据文件失败");
                }
                ipg->nowait = st.nowait;
                table_schema_t isch;
                if (schema_load(ipg, itbl.hdr.meta_page, &isch) != 0)
                {
                    ipg->close(ipg);
                    if (impl_it != NULL) (void)impl_it->rollback(impl_it);
                    return json_err("表结构定义损坏");
                }
                int total = 0;
                int last_reused = 0;
                int ins_pk = schema_pk_col(&isch);
                long long first_id = 0;
                char errmsg[256];
                errmsg[0] = '\0';
                for (int r = 0; r < nrows; r++)
                {
                    const char *vals[GEN_MAX_COLS];
                    char stor[GEN_MAX_COLS][128];
                    uint32_t null_mask = 0;
                    char perr[192];
                    perr[0] = '\0';
                    if (prepare_schema_insert_row(ipg, &itbl.hdr, &isch, &st, r,
                                                  vals, stor, &null_mask,
                                                  perr, sizeof(perr)) != 0)
                    {
                        ipg->close(ipg);
                        if (impl_it != NULL) (void)impl_it->rollback(impl_it);
                        char em[320];
                        if (nrows > 1)
                        {
                            snprintf(em, sizeof(em), "第 %d 行插入失败：%s", r + 1,
                                     perr[0] ? perr : "列值非法");
                        }
                        else
                        {
                            snprintf(em, sizeof(em), "插入失败：%s",
                                     perr[0] ? perr : "列值非法");
                        }
                        return json_err(em);
                    }
                    gen_insert_out_t go;
                    memset(&go, 0, sizeof(go));
                    errmsg[0] = '\0';
                    int irc = genrow_insert(db_path,
                                            (itxn != NULL ? itxn->get_id(itxn) : 0),
                                            ipg, &itbl.hdr, &isch, vals, null_mask,
                                            (int)isch.ncols, &go, errmsg,
                                            sizeof(errmsg));
                    if (irc == 1)
                    {
                        ipg->close(ipg);
                        if (impl_it != NULL) (void)impl_it->rollback(impl_it);
                        char em[352];
                        if (nrows > 1)
                        {
                            snprintf(em, sizeof(em), "第 %d 行插入失败：%s", r + 1,
                                     errmsg[0] ? errmsg : "主键冲突或值非法");
                        }
                        else
                        {
                            snprintf(em, sizeof(em), "插入失败：%s",
                                     errmsg[0] ? errmsg : "主键冲突或值非法");
                        }
                        return json_err(em);
                    }
                    if (irc != 0)
                    {
                        int lock_fail = (lock_mgr_last_error()[0] != '\0');
                        ipg->close(ipg);
                        if (impl_it != NULL)
                        {
                            (void)impl_it->rollback(impl_it);
                            return lock_fail ? json_err(lock_mgr_last_error())
                                             : json_err("插入失败");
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
                    last_reused = go.reused;
                    if (ins_pk >= 0 && ins_pk < GEN_MAX_COLS && vals[ins_pk] != NULL)
                    {
                        long long idv = strtoll(vals[ins_pk], NULL, 10);
                        if (first_id == 0)
                        {
                            first_id = idv;
                        }
                    }
                    total++;
                }
                ipg->close(ipg);
                if (impl_it != NULL && impl_it->commit(impl_it) != 0)
                {
                    return json_err("插入失败（提交隐式事务出错）");
                }
                rows_t r;
                memset(&r, 0, sizeof(r));
                char extra[160];
                if (total == 1)
                {
                    snprintf(extra, sizeof(extra), "%s",
                             last_reused ? "已插入 1 行（复用空闲槽）" : "已插入 1 行（追加）");
                }
                else
                {
                    snprintf(extra, sizeof(extra), "已插入 %d 行", total);
                }
                return json_ok_dml(&r, extra, total, ins_pk >= 0, first_id);
            }
            ipg->close(ipg);
            /* 旧式学生表：还原成 11 列 CSV 走原有固定布局校验与索引插入 */
            int64_t auto_next = 0;
            if (st.nins_cols > 0)
            {
                int64_t mx = 0;
                if (legacy_max_id(db_path, txn, &mx) == 0)
                {
                    auto_next = mx + 1;
                }
            }
            txn_t *impl_lg = NULL;
            txn_t *lg_txn = txn;
            if (nrows > 1 && lg_txn == NULL)
            {
                if (txn_begin(db_path, &impl_lg) != 0)
                {
                    return json_err("插入失败（开启隐式事务失败）");
                }
                lg_txn = impl_lg;
            }
            int total = 0;
            int last_reused = 0;
            int64_t last_id = 0;
            for (int r = 0; r < nrows; r++)
            {
                int lrc = legacy_insert_from_row(&st, r,
                                                 auto_next > 0 ? auto_next + r : 0,
                                                 &legacy_st);
                if (lrc == 2)
                {
                    if (impl_lg != NULL) (void)impl_lg->rollback(impl_lg);
                    return json_err("旧式学生表未指定 id 且无法自动生成，请显式提供 id");
                }
                if (lrc != 0)
                {
                    if (impl_lg != NULL) (void)impl_lg->rollback(impl_lg);
                    char em[256];
                    if (nrows > 1)
                    {
                        snprintf(em, sizeof(em), "第 %d 行插入失败：列值不合法（旧式学生表需要 11 列合法值）", r + 1);
                    }
                    else
                    {
                        snprintf(em, sizeof(em), "插入失败：列值不合法（固定 11 列学生表需要 11 个合法值）");
                    }
                    return json_err(em);
                }
                exec_insert_out_t o;
                memset(&o, 0, sizeof(o));
                int rc = exec_insert(db_path, lg_txn, &legacy_st, &o);
                if (rc == 1)
                {
                    if (impl_lg != NULL) (void)impl_lg->rollback(impl_lg);
                    char em[160];
                    if (nrows > 1)
                    {
                        snprintf(em, sizeof(em), "第 %d 行插入失败：ID 已存在", r + 1);
                    }
                    else
                    {
                        snprintf(em, sizeof(em), "ID 已存在");
                    }
                    return json_err(em);
                }
                if (rc != 0)
                {
                    int lock_fail = (lock_mgr_last_error()[0] != '\0');
                    if (impl_lg != NULL)
                    {
                        (void)impl_lg->rollback(impl_lg);
                        return lock_fail ? json_err(lock_mgr_last_error())
                                         : json_err("插入失败");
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
                last_reused = o.reused;
                last_id = legacy_st.qid;
                total++;
            }
            if (impl_lg != NULL && impl_lg->commit(impl_lg) != 0)
            {
                return json_err("插入失败（提交隐式事务出错）");
            }
            rows_t r;
            memset(&r, 0, sizeof(r));
            char extra[160];
            if (total == 1)
            {
                if (last_reused)
                {
                    snprintf(extra, sizeof(extra), "已插入 ID=%lld（复用空闲槽）",
                             (long long)last_id);
                }
                else
                {
                    snprintf(extra, sizeof(extra), "已插入 ID=%lld（追加）",
                             (long long)last_id);
                }
            }
            else
            {
                snprintf(extra, sizeof(extra), "已插入 %d 行", total);
            }
            return json_ok_dml(&r, extra, total, 1, (long long)last_id);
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
        return json_ok_dml(&r, extra, 1, 1, (long long)use->qid);
    }    if (st.type == STMT_SHOW_DATABASES || st.type == STMT_SHOW_TABLES)
    {
        char dbname[256];
        if (server->is_dir)
        {
            snprintf(dbname, sizeof(dbname), "%s",
                     (sess->db_name[0] != '\0') ? sess->db_name : "csdb");
        }
        else
        {
            db_name_from_path(db_path, dbname, sizeof(dbname));
        }
        if (dbname[0] == '\0')
        {
            snprintf(dbname, sizeof(dbname), "csdb");
        }

        rows_t r;
        memset(&r, 0, sizeof(r));
        char cols[320];
        if (st.type == STMT_SHOW_DATABASES)
        {
            if (rows_push(&r, dbname) != 0)
            {
                rows_free(&r);
                return json_err("内存不足");
            }
            snprintf(cols, sizeof(cols), "[\"Database\"]");
        }
        else
        {
            /* 表目录：读库头 + 目录页 */
            pager_t *pg = pager_open(db_path, 0);
            if (pg == NULL)
            {
                rows_free(&r);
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
                rows_free(&r);
                return json_err("库头损坏或不是 v4 数据文件（v3 旧库请重新 import）");
            }
            if (n < 0)
            {
                rows_free(&r);
                return json_err("表目录损坏");
            }
            for (int i = 0; i < n; i++)
            {
                if (rows_push(&r, names[i]) != 0)
                {
                    rows_free(&r);
                    return json_err("内存不足");
                }
            }
            snprintf(cols, sizeof(cols), "[\"Tables_in_%s\"]", dbname);
        }
        char *out = json_ok_cols(&r, NULL, cols);
        rows_free(&r);
        return (out != NULL) ? out : json_err("内存不足");
    }
    if (st.type == STMT_SHOW_LOCKS)
    {
        /* v6.3：锁状态与累计统计（当前持有/等待数 + waits/timeouts/deadlocks/...） */
        lock_mgr_t *lm = lock_mgr_default();
        lock_stats_t ls;
        memset(&ls, 0, sizeof(ls));
        lm->stats(lm, &ls);
        char rowbuf[256];
        snprintf(rowbuf, sizeof(rowbuf),
                 "%d,%d,%lu,%lu,%lu,%lu,%lu,%lu", lm->held_count(lm), lm->waiter_count(lm),
                 ls.waits, ls.timeouts, ls.deadlocks, ls.victim_aborts, ls.nowait_denied,
                 ls.wait_ms);
        rows_t r;
        memset(&r, 0, sizeof(r));
        if (rows_push(&r, rowbuf) != 0)
        {
            rows_free(&r);
            return json_err("内存不足");
        }
        char *out = json_ok_cols(&r, NULL,
                                 "[\"held\",\"waiting\",\"waits\",\"timeouts\",\"deadlocks\","
                                 "\"victim_aborts\",\"nowait_denied\",\"wait_ms\"]");
        rows_free(&r);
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
            if (schema_from_coldefs(&sch, st.coldefs, st.ncoldefs, errmsg, sizeof(errmsg)) != 0)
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
                if (st.if_not_exists)
                {
                    char extra[160];
                    snprintf(extra, sizeof(extra), "表 %s 已存在，IF NOT EXISTS 跳过", st.table);
                    rows_t r;
                    memset(&r, 0, sizeof(r));
                    return json_ok(&r, extra);
                }
                return json_err("表已存在");
            }
            if (rc != 0)
            {
                return json_err("建表失败");
            }
            char extra[160];
            snprintf(extra, sizeof(extra), "已创建表 %s（%u 列，行宽 %u 字节，空表）",
                     st.table, (unsigned)sch.ncols, (unsigned)sch.row_size);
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
            if (st.if_not_exists)
            {
                char extra[160];
                snprintf(extra, sizeof(extra), "表 %s 已存在，IF NOT EXISTS 跳过", st.table);
                rows_t r;
                memset(&r, 0, sizeof(r));
                return json_ok(&r, extra);
            }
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
    if (st.type == STMT_ALTER_TABLE)
    {
        char msg[256];
        char aerr[256];
        msg[0] = '\0';
        aerr[0] = '\0';
        int rc = exec_alter_table(db_path, &st, msg, sizeof(msg), aerr, sizeof(aerr));
        rows_t r;
        memset(&r, 0, sizeof(r));
        if (rc == 1)
        {
            return json_err(aerr[0] ? aerr : "表不存在");
        }
        if (rc != 0)
        {
            char em[320];
            snprintf(em, sizeof(em), "ALTER TABLE 失败：%s", aerr[0] ? aerr : "未知错误");
            return json_err(em);
        }
        return json_ok(&r, msg);
    }
    if (st.type == STMT_CREATE_INDEX || st.type == STMT_DROP_INDEX)
    {
        rows_t r;
        memset(&r, 0, sizeof(r));
        char extra[160];
        snprintf(extra, sizeof(extra), "索引语句已接受（教学版仅维护主键索引）");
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
                char tname[32];
                char line[128];
                schema_type_name(&dsch.cols[i], tname, sizeof(tname));
                if (dsch.cols[i].not_null)
                {
                    snprintf(line, sizeof(line), "%s,%s,NO", dsch.cols[i].name, tname);
                }
                else
                {
                    snprintf(line, sizeof(line), "%s,%s,YES", dsch.cols[i].name, tname);
                }
                if (rows_push(&r, line) != 0)
                {
                    rows_free(&r);
                    return json_err("内存不足");
                }
            }
            char extra[160];
            snprintf(extra, sizeof(extra), "表 %s：%llu 行（含墓碑）", st.table,
                     (unsigned long long)tbl.hdr.row_count);
            char *out = json_ok_cols(&r, extra, "[\"Column\",\"Type\",\"Null\"]");
            rows_free(&r);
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
                rows_free(&r);
                return json_err("内存不足");
            }
        }
        char extra[160];
        snprintf(extra, sizeof(extra), "表 %s：%llu 行（含墓碑）", st.table,
                 (unsigned long long)tbl.hdr.row_count);
        char *out = json_ok_cols(&r, extra, "[\"Column\",\"Type\"]");
        rows_free(&r);
        return (out != NULL) ? out : json_err("内存不足");
    }
    return json_err("未知语句类型");
}

static int devlog_resp_ok(const char *resp)
{
    return resp != NULL && strstr(resp, "\"ok\":1") != NULL;
}

static void devlog_resp_error(const char *resp, char *out, size_t cap)
{
    if (out == NULL || cap == 0)
    {
        return;
    }
    out[0] = '\0';
    if (resp == NULL)
    {
        return;
    }
    const char *p = strstr(resp, "\"error\":\"");
    if (p == NULL)
    {
        return;
    }
    p += 9;
    size_t j = 0;
    while (*p != '\0' && *p != '"' && j + 1 < cap)
    {
        if (*p == '\\' && p[1] != '\0')
        {
            p++;
            char c = *p++;
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
            out[j++] = c;
        }
        else
        {
            out[j++] = *p++;
        }
    }
    out[j] = '\0';
}

static void devlog_build_hint(const stmt_t *st, const char *backup, char *out, size_t cap)
{
    if (out == NULL || cap == 0)
    {
        return;
    }
    out[0] = '\0';
    if (backup != NULL && backup[0] != '\0')
    {
        if (st->type == STMT_DROP_DATABASE)
        {
            snprintf(out, cap, "停服后用备份文件替换原库文件即可回滚: %s", backup);
        }
        else
        {
            snprintf(out, cap, "在目标库执行备份 SQL 可恢复修改前快照: %s", backup);
        }
        return;
    }
    switch (st->type)
    {
    case STMT_CREATE_TABLE:
        snprintf(out, cap, "DROP TABLE IF EXISTS `%s`", st->table);
        break;
    case STMT_CREATE_DATABASE:
        snprintf(out, cap, "DROP DATABASE IF EXISTS `%s`", st->db_name);
        break;
    case STMT_INSERT:
        snprintf(out, cap, "按基线快照整体恢复，或删除本次插入的行");
        break;
    case STMT_BEGIN:
    case STMT_COMMIT:
    case STMT_ROLLBACK:
    case STMT_SAVEPOINT:
    case STMT_ROLLBACK_TO:
    case STMT_RELEASE_SAVEPOINT:
    case STMT_CHECKPOINT:
    case STMT_USE:
        break;
    default:
        snprintf(out, cap, "可参考改动摘要或基线快照回滚");
        break;
    }
}

static char *server_exec_sql_locked(server_t *server, const char *sql,
                                    session_slot_t *sess)
{
    stmt_t st;
    memset(&st, 0, sizeof(st));
    clock_t t0 = clock();
    int is_dev = devlog_is_dev();

    if (sql_parse(sql, &st) != 0)
    {
        const char *pe = sql_last_error();
        char msg[512];
        if (pe != NULL && pe[0] != '\0')
        {
            snprintf(msg, sizeof(msg), "%s", pe);
        }
        else
        {
            snprintf(msg, sizeof(msg),
                     "SQL 解析失败（支持 SELECT/INSERT/UPDATE/DELETE/SHOW/CREATE/DROP/ALTER/USE/BEGIN/COMMIT/ROLLBACK/SAVEPOINT/RELEASE/CHECKPOINT）");
        }
        if (is_dev)
        {
            char dbn[64];
            dbn[0] = '\0';
            if (sess != NULL && sess->db_name[0] != '\0')
            {
                snprintf(dbn, sizeof(dbn), "%s", sess->db_name);
            }
            double ms = (double)(clock() - t0) * 1000.0 / (double)CLOCKS_PER_SEC;
            devlog_record(dbn, sql, "PARSE_ERROR", 0, msg, ms, "", "语句未执行");
        }
        return json_err(msg);
    }

    if (!is_dev || devlog_stmt_is_query((int)st.type))
    {
        return server_exec_sql_parsed(server, sql, &st, sess);
    }

    char db_path[1024];
    char dbn[64];
    char derr[256];
    char backup[1200];
    int have_path = 0;
    db_path[0] = '\0';
    dbn[0] = '\0';
    derr[0] = '\0';
    backup[0] = '\0';

    if (st.type == STMT_CREATE_DATABASE || st.type == STMT_DROP_DATABASE)
    {
        snprintf(dbn, sizeof(dbn), "%s", st.db_name);
        if (server->is_dir && db_name_ok(st.db_name) &&
            dir_build_db_path(server->db_path, st.db_name, db_path, sizeof(db_path)) == 0)
        {
            have_path = 1;
        }
    }
    else if (st.type == STMT_USE)
    {
        snprintf(dbn, sizeof(dbn), "%s", st.use_db);
    }
    else if (resolve_session_db(server, sess, db_path, sizeof(db_path), derr, sizeof(derr)) == 0)
    {
        have_path = 1;
        if (server->is_dir)
        {
            if (sess != NULL)
            {
                snprintf(dbn, sizeof(dbn), "%s", sess->db_name);
            }
        }
        else
        {
            db_name_from_path(db_path, dbn, sizeof(dbn));
        }
    }

    /* 开发模式：在执行破坏性语句前保存可恢复快照 */
    if (have_path && st.type == STMT_DROP_DATABASE)
    {
        (void)devlog_backup_database(db_path, dbn, "drop-database", backup, sizeof(backup));
    }
    else if (have_path && st.type == STMT_DELETE)
    {
        (void)devlog_backup_table(db_path, dbn, st.table, "delete", backup, sizeof(backup));
    }
    else if (have_path && st.type == STMT_UPDATE)
    {
        (void)devlog_backup_table(db_path, dbn, st.table, "update", backup, sizeof(backup));
    }
    else if (have_path && st.type == STMT_DROP_TABLE)
    {
        (void)devlog_backup_table(db_path, dbn, st.table, "drop-table", backup, sizeof(backup));
    }
    else if (have_path && st.type == STMT_ALTER_TABLE)
    {
        (void)devlog_backup_table(db_path, dbn, st.table, "alter-table", backup, sizeof(backup));
    }

    char *resp = server_exec_sql_parsed(server, sql, &st, sess);
    double ms = (double)(clock() - t0) * 1000.0 / (double)CLOCKS_PER_SEC;
    int ok = devlog_resp_ok(resp);
    char errbuf[512];
    errbuf[0] = '\0';
    if (!ok)
    {
        devlog_resp_error(resp, errbuf, sizeof(errbuf));
    }
    char hint[1400];
    devlog_build_hint(&st, backup, hint, sizeof(hint));
    devlog_record(dbn, sql, devlog_stmt_name((int)st.type), ok, errbuf, ms,
                  backup, hint);
    return resp;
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
    if (getenv("CSDB_LOG_ERROR_SQL") != NULL && resp != NULL && strstr(resp, "\"ok\":0") != NULL)
    {
        fprintf(stderr, "[sql-error] %.6000s\n[sql-error-resp] %.1200s\n",
                sql != NULL ? sql : "(null)", resp);
        fflush(stderr);
    }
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
    row_desc_t snap_desc;   /* v7.0 第4步：通用表变更回显用行视图快照 */
    unsigned char snap_row[4096];
    int snap_is_schema;
    int has_snap;
} gql_collect_t;

/* 通用表行 → JSON 对象（按请求字段名匹配 schema 列名；NULL → null，整数 → 数字） */
static int gql_row_obj_rv(sb_t *sb, const row_view_t *rv, const gql_req_t *req)
{
    const row_desc_t *d = rv->desc;
    int nfields = (req != NULL && req->nfields > 0) ? req->nfields : d->ncols;
    if (sb_putn(sb, "{", 1) != 0)
    {
        return -1;
    }
    for (int i = 0; i < nfields; i++)
    {
        const char *f = (req != NULL && req->nfields > 0) ? req->fields[i] : d->cols[i].name;
        if (i > 0 && sb_putn(sb, ",", 1) != 0)
        {
            return -1;
        }
        if (sb_json_str(sb, f, strlen(f)) != 0 || sb_putn(sb, ":", 1) != 0)
        {
            return -1;
        }
        int rc;
        if (strcmp(f, "__typename") == 0)
        {
            rc = sb_json_str(sb, "Row", 3);
        }
        else
        {
            int col = row_desc_col_index(d, f);
            if (col < 0 || row_view_is_null(d, rv->row, col))
            {
                rc = sb_puts(sb, "null");
            }
            else if (d->cols[col].kind == ROW_COL_INT)
            {
                int64_t v = 0;
                if (row_view_get_int(d, rv->row, col, &v) != 0)
                {
                    rc = sb_puts(sb, "null");
                }
                else
                {
                    rc = sb_printf(sb, "%lld", (long long)v);
                }
            }
            else
            {
                char raw[1100];
                if (row_view_get_text(d, rv->row, col, raw, sizeof(raw)) != 0)
                {
                    raw[0] = '\0';
                }
                rc = sb_json_str(sb, raw, strlen(raw));
            }
        }
        if (rc != 0)
        {
            return -1;
        }
    }
    return sb_putn(sb, "}", 1);
}

static int gql_collect(const row_view_t *rv, void *ctx)
{
    gql_collect_t *g = (gql_collect_t *)ctx;
    if (rv->desc->is_schema)
    {
        /* 通用表：直接按行视图投影；首行快照供变更回显（update/delete 响应） */
        if (!g->has_snap && rv->desc->row_size <= sizeof(g->snap_row))
        {
            g->snap_desc = *rv->desc;
            memcpy(g->snap_row, rv->row, rv->desc->row_size);
            g->snap_is_schema = 1;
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
        if (gql_row_obj_rv(g->sb, rv, g->req) != 0)
        {
            return -1;
        }
        g->count++;
        return 0;
    }
    const student_t *r = (const student_t *)(const void *)rv->row;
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

/* 变更回显：按首行快照投影（学生表固定布局 / 通用表行视图） */
static int gql_snap_obj(sb_t *sb, const gql_collect_t *g, const gql_req_t *req)
{
    if (g->snap_is_schema)
    {
        row_view_t rv;
        rv.desc = &g->snap_desc;
        rv.row = g->snap_row;
        return gql_row_obj_rv(sb, &rv, req);
    }
    return gql_row_obj(sb, &g->snap, req);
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

/* v7.0 第3步：GraphQL 字段选择集按目标表 schema 校验（解析期只收字段名）。
 * 返回 0 通过（表不存在也返回 0，交给执行器报查询失败）；返回 1 表示字段非法。 */
static int gql_validate_fields(const char *db_path, txn_t *txn, const char *table,
                               const gql_req_t *req, char *err, size_t cap)
{
    if (req->nfields == 0)
    {
        return 0;
    }
    pager_t *pg = pager_open_txn(db_path, 0, txn);
    if (pg == NULL)
    {
        return 0;
    }
    db_lib_t lib;
    db_table_t tbl;
    row_desc_t d;
    int rc = 0;
    if (db_lib_load(pg, &lib) == 0 &&
        db_table_lookup(pg, &lib, table, &tbl) == 0 &&
        row_desc_load(pg, &tbl.hdr, &d) == 0)
    {
        for (int i = 0; i < req->nfields; i++)
        {
            if (strcmp(req->fields[i], "__typename") == 0)
            {
                continue;
            }
            if (row_desc_col_index(&d, req->fields[i]) < 0)
            {
                snprintf(err, cap, "未知字段 %s", req->fields[i]);
                rc = 1;
                break;
            }
        }
    }
    pg->close(pg);
    return rc;
}

/* v7.0 第4步：探测目标表类型。返回 2=通用 schema 表，1=旧式学生表，0=表不存在，-1=读取失败 */
static int gql_table_kind(const char *db_path, txn_t *txn, const char *table)
{
    pager_t *pg = pager_open_txn(db_path, 0, txn);
    if (pg == NULL)
    {
        return -1;
    }
    db_lib_t lib;
    db_table_t tbl;
    int rc = db_lib_load(pg, &lib);
    if (rc == 0)
    {
        rc = db_table_lookup(pg, &lib, table, &tbl);
    }
    pg->close(pg);
    if (rc == 1)
    {
        return 0;
    }
    if (rc != 0)
    {
        return -1;
    }
    return (tbl.hdr.version == DB_TABLE_VERSION_SCHEMA) ? 2 : 1;
}

/* v7.0 第4步：GraphQL 通用表插入——input 字段按表 schema 校验、缺省可空列写 NULL，
 * 复用 genrow_insert（主键判重/空闲槽复用/自增维护）并回显插入行 */
static char *gql_generic_insert(const char *db_path, txn_t *txn, const char *table,
                                const gql_req_t *req)
{
    pager_t *pg = pager_open_txn(db_path, 1, txn);
    if (pg == NULL)
    {
        return gql_error("打开数据文件失败");
    }
    db_lib_t lib;
    db_table_t tbl;
    int trc = db_lib_load(pg, &lib);
    if (trc == 0)
    {
        trc = db_table_lookup(pg, &lib, table, &tbl);
    }
    if (trc == 1)
    {
        pg->close(pg);
        return gql_error("表不存在");
    }
    if (trc != 0)
    {
        pg->close(pg);
        return gql_error("插入失败");
    }
    table_schema_t sch;
    if (schema_load(pg, tbl.hdr.meta_page, &sch) != 0)
    {
        pg->close(pg);
        return gql_error("表结构定义损坏");
    }
    row_desc_t d;
    if (row_desc_schema(&d, &sch) != 0)
    {
        pg->close(pg);
        return gql_error("表结构定义损坏");
    }
    for (int i = 0; i < req->npairs; i++)
    {
        if (row_desc_col_index(&d, req->pairs[i].name) < 0)
        {
            pg->close(pg);
            char em[128];
            snprintf(em, sizeof(em), "未知字段 %s", req->pairs[i].name);
            return gql_error(em);
        }
    }
    const char *vals[GEN_MAX_COLS];
    char stor[GEN_MAX_COLS][256];
    memset(vals, 0, sizeof(vals));
    memset(stor, 0, sizeof(stor));
    uint32_t null_mask = 0;
    for (int c = 0; c < (int)sch.ncols; c++)
    {
        int found = -1;
        for (int i = 0; i < req->npairs; i++)
        {
            if (strcmp(req->pairs[i].name, sch.cols[c].name) == 0)
            {
                found = i;
                break;
            }
        }
        if (found < 0)
        {
            if (sch.cols[c].not_null)
            {
                pg->close(pg);
                char em[128];
                snprintf(em, sizeof(em), "缺少字段 %s", sch.cols[c].name);
                return gql_error(em);
            }
            null_mask |= (1u << c);
            vals[c] = NULL;
            continue;
        }
        snprintf(stor[c], sizeof(stor[c]), "%s", req->pairs[found].val);
        vals[c] = stor[c];
    }
    unsigned char row[4096];
    char err[192];
    err[0] = '\0';
    if (sch.row_size > sizeof(row) ||
        schema_encode_row(&sch, vals, null_mask, (int)sch.ncols, row, sizeof(row),
                          err, sizeof(err)) != 0)
    {
        pg->close(pg);
        char em[256];
        snprintf(em, sizeof(em), "插入失败：%s", err[0] != '\0' ? err : "列值非法");
        return gql_error(em);
    }
    /* 自动提交：创建隐式事务，保证 undo 与页锁 */
    txn_t *impl = NULL;
    txn_t *itxn = txn;
    if (itxn == NULL)
    {
        if (txn_begin(db_path, &impl) != 0)
        {
            pg->close(pg);
            return gql_error("插入失败（开启隐式事务失败，活动事务槽位可能已满）");
        }
        itxn = impl;
        pg->close(pg);
        pg = pager_open_txn(db_path, 1, itxn);
        if (pg == NULL)
        {
            (void)impl->rollback(impl);
            return gql_error("打开数据文件失败");
        }
    }
    gen_insert_out_t go;
    memset(&go, 0, sizeof(go));
    int irc = genrow_insert(db_path, itxn->get_id(itxn), pg, &tbl.hdr, &sch,
                            vals, null_mask, (int)sch.ncols, &go, err, sizeof(err));
    pg->close(pg);
    if (irc == 1)
    {
        if (impl != NULL)
        {
            (void)impl->rollback(impl);
        }
        char em[256];
        snprintf(em, sizeof(em), "插入失败：%s", err);
        return gql_error(em);
    }
    if (irc != 0)
    {
        int lock_fail = (lock_mgr_last_error()[0] != '\0');
        if (impl != NULL)
        {
            (void)impl->rollback(impl);
            return gql_error(lock_fail ? lock_mgr_last_error() : "插入失败");
        }
        if (txn != NULL && txn->is_active(txn))
        {
            (void)txn->rollback(txn);
            return gql_error(lock_fail ? lock_mgr_last_error() : "插入失败");
        }
        return gql_error("插入失败");
    }
    if (impl != NULL && impl->commit(impl) != 0)
    {
        return gql_error("插入失败（提交隐式事务出错）");
    }
    sb_t inner;
    memset(&inner, 0, sizeof(inner));
    row_view_t rv;
    rv.desc = &d;
    rv.row = row;
    if (gql_row_obj_rv(&inner, &rv, req) != 0)
    {
        free(inner.buf);
        return gql_error("内存不足");
    }
    char *out = gql_wrap("insertStudent", &inner);
    free(inner.buf);
    return (out != NULL) ? out : gql_error("内存不足");
}

static char *server_exec_graphql_locked(server_t *server, const char *query,
                                        const char *vars_json, session_slot_t *sess)
{
    char db_buf[1024];
    char derr[256];
    if (resolve_session_db(server, sess, db_buf, sizeof(db_buf), derr, sizeof(derr)) != 0)
    {
        return gql_error(derr);
    }
    const char *db_path = db_buf;

    /* 恢复只在进程启动（main）做一次；请求中重放会打断活动事务 */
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
        char ferr[96];
        if (gql_validate_fields(db_path, txn, resp_root, &req, ferr, sizeof(ferr)) != 0)
        {
            return gql_error(ferr);
        }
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
        char ferr[96];
        if (gql_validate_fields(db_path, txn,
                                req.table[0] != '\0' ? req.table : "students",
                                &req, ferr, sizeof(ferr)) != 0)
        {
            return gql_error(ferr);
        }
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
        if (gql_snap_obj(&inner, &g, &req) != 0)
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
        const char *tname = req.table[0] != '\0' ? req.table : "students";
        int kind = gql_table_kind(db_path, txn, tname);
        if (kind < 0)
        {
            return gql_error("插入失败");
        }
        if (kind == 0)
        {
            return gql_error("表不存在");
        }
        if (kind == 2)
        {
            return gql_generic_insert(db_path, txn, tname, &req);
        }
        /* 旧式学生表：按 11 列固定顺序编码成 CSV，走原来的固定行插入 */
        for (int i = 0; i < req.npairs; i++)
        {
            int okc = 0;
            for (size_t c = 0; c < sizeof(GQL_ALL_COLS) / sizeof(GQL_ALL_COLS[0]); c++)
            {
                if (strcmp(req.pairs[i].name, GQL_ALL_COLS[c]) == 0)
                {
                    okc = 1;
                    break;
                }
            }
            if (!okc)
            {
                char em[128];
                snprintf(em, sizeof(em), "未知字段 %s", req.pairs[i].name);
                return gql_error(em);
            }
        }
        char csv[1024];
        size_t pos = 0;
        csv[0] = '\0';
        for (size_t c = 0; c < sizeof(GQL_ALL_COLS) / sizeof(GQL_ALL_COLS[0]); c++)
        {
            int pi = -1;
            for (int i = 0; i < req.npairs; i++)
            {
                if (strcmp(req.pairs[i].name, GQL_ALL_COLS[c]) == 0)
                {
                    pi = i;
                    break;
                }
            }
            if (pi < 0)
            {
                char em[128];
                snprintf(em, sizeof(em), "insertStudent 缺少字段 %s", GQL_ALL_COLS[c]);
                return gql_error(em);
            }
            int is_int = (strcmp(GQL_ALL_COLS[c], "id") == 0 ||
                          strcmp(GQL_ALL_COLS[c], "age") == 0 ||
                          strcmp(GQL_ALL_COLS[c], "score") == 0);
            if (is_int)
            {
                int n = snprintf(csv + pos, sizeof(csv) - pos, "%s%s",
                                 req.pairs[pi].val, c + 1 < 11 ? "," : "");
                if (n < 0 || (size_t)n >= sizeof(csv) - pos)
                {
                    return gql_error("insertStudent 参数过长");
                }
                pos += (size_t)n;
            }
            else
            {
                size_t pn = pos;
                csv[pn++] = '"';
                for (const char *p = req.pairs[pi].val; *p != '\0' && pn + 2 < sizeof(csv); p++)
                {
                    if (*p == '"' && pn + 2 < sizeof(csv))
                    {
                        csv[pn++] = '"';
                    }
                    csv[pn++] = *p;
                }
                csv[pn++] = '"';
                if (c + 1 < 11)
                {
                    csv[pn++] = ',';
                }
                csv[pn] = '\0';
                pos = pn;
            }
        }
        stmt_t ins;
        memset(&ins, 0, sizeof(ins));
        if (stmt_parse_insert(csv, &ins) != 0)
        {
            return gql_error("插入失败：列或值非法");
        }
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
        const char *tname = req.table[0] != '\0' ? req.table : "students";
        int kind = gql_table_kind(db_path, txn, tname);
        if (kind < 0)
        {
            return gql_error("更新失败");
        }
        if (kind == 0)
        {
            return gql_error("未找到该 ID 的行");
        }
        /* 逐字段更新：任一失败即停，已更新字段不回滚 */
        for (int i = 0; i < req.npairs; i++)
        {
            if (strcmp(req.pairs[i].name, "id") == 0)
            {
                continue;
            }
            stmt_t st;
            if (kind == 2)
            {
                /* 通用表：列名/值延迟到 exec_update 按 schema 校验编码 */
                if (stmt_parse_update_raw(idbuf, req.pairs[i].name, req.pairs[i].val, 0, &st) != 0)
                {
                    return gql_error("更新失败：列或值非法");
                }
            }
            else if (stmt_parse_update(idbuf, req.pairs[i].name, req.pairs[i].val, &st) != 0)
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
        if (gql_snap_obj(&inner, &g, &req) != 0)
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
        if (gql_snap_obj(&inner, &g, &req) != 0)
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

static char *describe_resp(const char *cols_json, const char *meta_json)
{
    rows_t r;
    memset(&r, 0, sizeof(r));
    char *out = json_ok_cols_meta(&r, NULL, cols_json, meta_json);
    return (out != NULL) ? out : json_err("内存不足");
}

static char *simple_cols_meta(int n, const char *const *names, const char *type,
                              char *cols, size_t colcap, char *meta, size_t metacap)
{
    sql_col_meta_t metas[STMT_MAX_COLS];
    memset(metas, 0, sizeof(metas));
    if (n > STMT_MAX_COLS) n = STMT_MAX_COLS;
    size_t pos = 0;
    int w = snprintf(cols, colcap, "[");
    if (w < 0 || (size_t)w >= colcap) return NULL;
    pos += (size_t)w;
    for (int i = 0; i < n; i++)
    {
        w = snprintf(cols + pos, colcap - pos, "%s\"%s\"", i > 0 ? "," : "", names[i]);
        if (w < 0 || (size_t)w >= colcap - pos) return NULL;
        pos += (size_t)w;
        snprintf(metas[i].name, sizeof(metas[i].name), "%s", names[i]);
        snprintf(metas[i].org_name, sizeof(metas[i].org_name), "%s", names[i]);
        snprintf(metas[i].type, sizeof(metas[i].type), "%s", type != NULL ? type : "varchar");
        metas[i].nullable = 1;
        metas[i].length = 255;
    }
    w = snprintf(cols + pos, colcap - pos, "]");
    if (w < 0 || (size_t)w >= colcap) return NULL;
    if (col_meta_to_json(metas, n, meta, metacap) != 0) return NULL;
    return "ok";
}

static char *server_describe_locked(server_t *server, const char *sql, session_slot_t *sess)
{
    stmt_t st;
    memset(&st, 0, sizeof(st));
    if (sql_parse(sql, &st) != 0)
    {
        const char *pe = sql_last_error();
        return json_err((pe != NULL && pe[0] != '\0') ? pe : "SQL 解析失败");
    }
    if (st.type == STMT_QUERY)
    {
        if (st.is_const_select)
        {
            const char *names[STMT_MAX_COLS];
            for (int i = 0; i < st.nconst; i++) names[i] = st.const_names[i];
            char cols[1024], meta[4096];
            if (simple_cols_meta(st.nconst, names, "varchar", cols, sizeof(cols),
                                 meta, sizeof(meta)) == NULL)
            {
                return json_err("内存不足");
            }
            return describe_resp(cols, meta);
        }
        char db_path[1024];
        char derr[256];
        if (resolve_session_db(server, sess, db_path, sizeof(db_path), derr, sizeof(derr)) != 0)
        {
            return json_err(derr);
        }
        const char *gname = (st.table[0] != '\0') ? st.table : "students";
        pager_t *gpg = pager_open(db_path, 0);
        if (gpg == NULL) return json_err("打开数据文件失败");
        int have_desc = 0;
        int have_sch = 0;
        int pk_col = -1;
        row_desc_t q_desc;
        table_schema_t gsch;
        memset(&q_desc, 0, sizeof(q_desc));
        memset(&gsch, 0, sizeof(gsch));
        db_lib_t glib;
        db_table_t gtbl;
        if (db_lib_load(gpg, &glib) == 0 &&
            db_table_lookup(gpg, &glib, gname, &gtbl) == 0 &&
            row_desc_load(gpg, &gtbl.hdr, &q_desc) == 0)
        {
            have_desc = 1;
            if (gtbl.hdr.version == DB_TABLE_VERSION_SCHEMA &&
                schema_load(gpg, gtbl.hdr.meta_page, &gsch) == 0)
            {
                have_sch = 1;
                pk_col = schema_pk_col(&gsch);
            }
        }
        gpg->close(gpg);
        if (st.njoins > 0)
        {
            if (sql_load_join_desc(db_path, sess->txn, &st, &q_desc) != 0)
            {
                return json_err("JOIN 表不存在或列数超过上限");
            }
            have_desc = 1;
            have_sch = 0;
            pk_col = -1;
        }
        if (!have_desc)
        {
            return json_err("表不存在");
        }
        stmt_t qst = st;
        char rerr[256];
        if (stmt_resolve(&qst, &q_desc, rerr, sizeof(rerr)) != 0)
        {
            return json_err(rerr);
        }
        char cols[1024], meta[8192];
        if (qst.explain)
        {
            const char *names[1] = {"QUERY PLAN"};
            if (simple_cols_meta(1, names, "varchar", cols, sizeof(cols),
                                 meta, sizeof(meta)) == NULL)
            {
                return json_err("内存不足");
            }
            return describe_resp(cols, meta);
        }
        if (qst.is_aggregate)
        {
            if (agg_columns_json(&qst, cols, sizeof(cols)) != 0 ||
                build_agg_meta_json(&qst, &q_desc, have_sch ? &gsch : NULL, pk_col, gname,
                                    meta, sizeof(meta)) != 0)
            {
                return json_err("内存不足");
            }
            return describe_resp(cols, meta);
        }
        size_t pos = 0;
        int nout = qst.nproj > 0 ? qst.nproj : q_desc.ncols;
        int w = snprintf(cols, sizeof(cols), "[");
        if (w < 0 || (size_t)w >= sizeof(cols)) return json_err("内存不足");
        pos += (size_t)w;
        for (int i = 0; i < nout; i++)
        {
            const char *lab;
            if (qst.nproj > 0)
            {
                lab = (qst.proj_alias[i][0] != '\0') ? qst.proj_alias[i]
                                                     : sql_bare_label(qst.proj_name[i]);
            }
            else
            {
                lab = sql_bare_label(q_desc.cols[i].name);
            }
            w = snprintf(cols + pos, sizeof(cols) - pos, "%s\"%s\"", i > 0 ? "," : "", lab);
            if (w < 0 || (size_t)w >= sizeof(cols) - pos) return json_err("内存不足");
            pos += (size_t)w;
        }
        w = snprintf(cols + pos, sizeof(cols) - pos, "]");
        if (w < 0 || (size_t)w >= sizeof(cols)) return json_err("内存不足");
        if (build_query_meta_json(&qst, &q_desc, have_sch ? &gsch : NULL, pk_col, gname,
                                  meta, sizeof(meta)) != 0)
        {
            return json_err("内存不足");
        }
        return describe_resp(cols, meta);
    }
    if (st.type == STMT_SHOW_DATABASES)
    {
        const char *names[1] = {"Database"};
        char cols[128], meta[512];
        if (simple_cols_meta(1, names, "varchar", cols, sizeof(cols), meta, sizeof(meta)) == NULL)
            return json_err("内存不足");
        return describe_resp(cols, meta);
    }
    if (st.type == STMT_SHOW_TABLES)
    {
        char dbname[256];
        if (server->is_dir)
        {
            snprintf(dbname, sizeof(dbname), "%s",
                     (sess != NULL && sess->db_name[0] != '\0') ? sess->db_name : "csdb");
        }
        else
        {
            db_name_from_path(server->db_path, dbname, sizeof(dbname));
        }
        if (dbname[0] == '\0') snprintf(dbname, sizeof(dbname), "csdb");
        char cname[320];
        snprintf(cname, sizeof(cname), "Tables_in_%s", dbname);
        const char *names[1] = {cname};
        char cols[512], meta[512];
        if (simple_cols_meta(1, names, "varchar", cols, sizeof(cols), meta, sizeof(meta)) == NULL)
            return json_err("内存不足");
        return describe_resp(cols, meta);
    }
    if (st.type == STMT_SHOW_LOCKS)
    {
        static const char *names[8] = {
            "held", "waiting", "waits", "timeouts", "deadlocks",
            "victim_aborts", "nowait_denied", "wait_ms"};
        char cols[512], meta[2048];
        if (simple_cols_meta(8, names, "int", cols, sizeof(cols), meta, sizeof(meta)) == NULL)
            return json_err("内存不足");
        return describe_resp(cols, meta);
    }
    if (st.type == STMT_DESCRIBE)
    {
        int schema_tbl = 0;
        char db_path[1024];
        char derr[256];
        if (resolve_session_db(server, sess, db_path, sizeof(db_path), derr, sizeof(derr)) == 0)
        {
            pager_t *pg = pager_open(db_path, 0);
            if (pg != NULL)
            {
                db_lib_t lib;
                db_table_t tbl;
                if (db_lib_load(pg, &lib) == 0 &&
                    db_table_lookup(pg, &lib, st.table, &tbl) == 0 &&
                    tbl.hdr.version == DB_TABLE_VERSION_SCHEMA)
                {
                    schema_tbl = 1;
                }
                pg->close(pg);
            }
        }
        if (schema_tbl)
        {
            static const char *names[3] = {"Column", "Type", "Null"};
            char cols[512], meta[1024];
            if (simple_cols_meta(3, names, "varchar", cols, sizeof(cols), meta, sizeof(meta)) == NULL)
                return json_err("内存不足");
            return describe_resp(cols, meta);
        }
        static const char *names[2] = {"Column", "Type"};
        char cols[512], meta[1024];
        if (simple_cols_meta(2, names, "varchar", cols, sizeof(cols), meta, sizeof(meta)) == NULL)
            return json_err("内存不足");
        return describe_resp(cols, meta);
    }
    /* 其他语句（DML/DDL/事务控制）：预处理时无结果列 */
    return describe_resp("[]", "[]");
}

char *sql_describe_ex(const char *db_path, int is_dir, const char *sql, const char *session_id)
{
    server_t server;
    memset(&server, 0, sizeof(server));
    server.db_path = db_path;
    server.is_dir = is_dir;
    session_slot_t *sess = session_get(session_id);
    if (sess == NULL)
    {
        return json_err("会话数已达上限，请复用已有会话或重启服务");
    }
    pthread_mutex_lock(&sess->mu);
    engine_gate_enter();
    char *resp = server_describe_locked(&server, sql, sess);
    engine_gate_leave();
    pthread_mutex_unlock(&sess->mu);
    return resp;
}

/* 兼容旧 C 接口：执行内核只依赖 db_path，因此用轻量栈对象适配。 */
char *sql_exec_json(const char *db_path, const char *sql, const char *session_id)
{
    server_t server;
    memset(&server, 0, sizeof(server));
    server.db_path = db_path;
    server.exec_sql = server_exec_sql;
    return server.exec_sql(&server, sql, session_id);
}

char *sql_exec_json_ex(const char *db_path, int is_dir, const char *sql, const char *session_id)
{
    server_t server;
    memset(&server, 0, sizeof(server));
    server.db_path = db_path;
    server.is_dir = is_dir;
    server.exec_sql = server_exec_sql;
    return server.exec_sql(&server, sql, session_id);
}

char *graphql_exec_json(const char *db_path, const char *query,
                        const char *vars_json, const char *session_id)
{
    server_t server;
    memset(&server, 0, sizeof(server));
    server.db_path = db_path;
    server.exec_graphql = server_exec_graphql;
    return server.exec_graphql(&server, query, vars_json, session_id);
}
