#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET msock_t;
#define MSOCK_INVALID INVALID_SOCKET
#define msock_close closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int msock_t;
#define MSOCK_INVALID (-1)
#define msock_close close
#endif

#include "engine.h"
#include "mysql_proto.h"
#include "serve.h"

/* MySQL 协议常量 */
#define CLIENT_LONG_PASSWORD 0x00000001u
#define CLIENT_FOUND_ROWS 0x00000002u
#define CLIENT_LONG_FLAG 0x00000004u
#define CLIENT_CONNECT_WITH_DB 0x00000008u
#define CLIENT_PROTOCOL_41 0x00000200u
#define CLIENT_TRANSACTIONS 0x00002000u
#define CLIENT_SECURE_CONNECTION 0x00008000u
#define CLIENT_MULTI_STATEMENTS 0x00010000u
#define CLIENT_MULTI_RESULTS 0x00020000u
#define CLIENT_PS_MULTI_RESULTS 0x00040000u
#define CLIENT_PLUGIN_AUTH 0x00080000u
#define CLIENT_PLUGIN_AUTH_LENENC_CLIENT_DATA 0x00200000u
#define CLIENT_DEPRECATE_EOF 0x01000000u

#define SERVER_STATUS_IN_TRANS 0x0001u
#define SERVER_STATUS_AUTOCOMMIT 0x0002u
#define SERVER_MORE_RESULTS_EXISTS 0x0008u
#define SERVER_STATUS_CURSOR_EXISTS 0x0040u
#define SERVER_STATUS_LAST_ROW_SENT 0x0080u

#define MYSQL_TYPE_DECIMAL 0
#define MYSQL_TYPE_TINY 1
#define MYSQL_TYPE_SHORT 2
#define MYSQL_TYPE_LONG 3
#define MYSQL_TYPE_FLOAT 4
#define MYSQL_TYPE_DOUBLE 5
#define MYSQL_TYPE_NULL 6
#define MYSQL_TYPE_TIMESTAMP 7
#define MYSQL_TYPE_LONGLONG 8
#define MYSQL_TYPE_INT24 9
#define MYSQL_TYPE_DATE 10
#define MYSQL_TYPE_TIME 11
#define MYSQL_TYPE_DATETIME 12
#define MYSQL_TYPE_YEAR 13
#define MYSQL_TYPE_VARCHAR 15
#define MYSQL_TYPE_BIT 16
#define MYSQL_TYPE_JSON 245
#define MYSQL_TYPE_NEWDECIMAL 246
#define MYSQL_TYPE_TINY_BLOB 249
#define MYSQL_TYPE_MEDIUM_BLOB 250
#define MYSQL_TYPE_LONG_BLOB 251
#define MYSQL_TYPE_BLOB 252
#define MYSQL_TYPE_VAR_STRING 253
#define MYSQL_TYPE_STRING 254
#define MYSQL_TYPE_GEOMETRY 255

#define NOT_NULL_FLAG 0x0001u
#define PRI_KEY_FLAG 0x0002u
#define UNSIGNED_FLAG 0x0020u
#define BINARY_FLAG 0x0080u
#define AUTO_INCREMENT_FLAG 0x0200u
#define NUM_FLAG 0x8000u

#define SERVER_CAPS \
    (CLIENT_LONG_PASSWORD | CLIENT_LONG_FLAG | CLIENT_CONNECT_WITH_DB | \
     CLIENT_PROTOCOL_41 | CLIENT_TRANSACTIONS | CLIENT_SECURE_CONNECTION | \
     CLIENT_MULTI_STATEMENTS | CLIENT_MULTI_RESULTS | CLIENT_PS_MULTI_RESULTS | \
     CLIENT_PLUGIN_AUTH)

#define MYSQL_MAX_STMTS 128

typedef struct mres_s mres_t;
typedef struct mstmt_s mstmt_t;

#define MYSQL_CHARSET_UTF8MB4 45
#define MYSQL_CHARSET_BINARY 63
#define MYSQL_SERVER_VERSION "8.0.33-csdb"
#define MYSQL_AUTH_PLUGIN "mysql_native_password"

/* ---------- 动态字节缓冲 ---------- */
typedef struct
{
    unsigned char *p;
    size_t len;
    size_t cap;
} mbuf_t;

static int mb_reserve(mbuf_t *b, size_t extra)
{
    if (b->len + extra <= b->cap)
    {
        return 0;
    }
    size_t ncap = b->cap == 0 ? 256 : b->cap * 2;
    while (ncap < b->len + extra)
    {
        ncap *= 2;
    }
    unsigned char *g = (unsigned char *)realloc(b->p, ncap);
    if (g == NULL)
    {
        return -1;
    }
    b->p = g;
    b->cap = ncap;
    return 0;
}

static void mb_put(mbuf_t *b, const void *data, size_t n)
{
    if (mb_reserve(b, n) != 0)
    {
        return;
    }
    if (n > 0)
    {
        memcpy(b->p + b->len, data, n);
        b->len += n;
    }
}

static void mb_u8(mbuf_t *b, unsigned int v)
{
    unsigned char c = (unsigned char)(v & 0xffu);
    mb_put(b, &c, 1);
}

static void mb_u16(mbuf_t *b, unsigned int v)
{
    unsigned char c[2];
    c[0] = (unsigned char)(v & 0xffu);
    c[1] = (unsigned char)((v >> 8) & 0xffu);
    mb_put(b, c, 2);
}

static void mb_u32(mbuf_t *b, uint32_t v)
{
    unsigned char c[4];
    c[0] = (unsigned char)(v & 0xffu);
    c[1] = (unsigned char)((v >> 8) & 0xffu);
    c[2] = (unsigned char)((v >> 16) & 0xffu);
    c[3] = (unsigned char)((v >> 24) & 0xffu);
    mb_put(b, c, 4);
}

static void mb_lenenc_int(mbuf_t *b, uint64_t v)
{
    if (v < 251u)
    {
        mb_u8(b, (unsigned int)v);
    }
    else if (v < 65536u)
    {
        mb_u8(b, 0xfcu);
        mb_u16(b, (unsigned int)v);
    }
    else if (v < 16777216u)
    {
        mb_u8(b, 0xfdu);
        mb_u8(b, (unsigned int)(v & 0xffu));
        mb_u8(b, (unsigned int)((v >> 8) & 0xffu));
        mb_u8(b, (unsigned int)((v >> 16) & 0xffu));
    }
    else
    {
        mb_u8(b, 0xfeu);
        mb_u32(b, (uint32_t)(v & 0xffffffffu));
        mb_u32(b, (uint32_t)(v >> 32));
    }
}

static void mb_lenenc_str(mbuf_t *b, const char *s, size_t n)
{
    mb_lenenc_int(b, (uint64_t)n);
    mb_put(b, s, n);
}

static void mb_cstr(mbuf_t *b, const char *s)
{
    mb_put(b, s, strlen(s) + 1);
}

/* ---------- 网络收发 ---------- */
static int net_read_all(msock_t fd, void *buf, size_t len)
{
    unsigned char *p = (unsigned char *)buf;
    while (len > 0)
    {
        size_t chunk = len > (1u << 20) ? (1u << 20) : len;
        int r = recv(fd, (char *)p, (int)chunk, 0);
        if (r <= 0)
        {
            return -1;
        }
        p += r;
        len -= (size_t)r;
    }
    return 0;
}

static int net_write_all(msock_t fd, const void *buf, size_t len)
{
    const unsigned char *p = (const unsigned char *)buf;
    while (len > 0)
    {
        size_t chunk = len > (1u << 20) ? (1u << 20) : len;
        int r = send(fd, (const char *)p, (int)chunk, 0);
        if (r <= 0)
        {
            return -1;
        }
        p += r;
        len -= (size_t)r;
    }
    return 0;
}

/* ---------- 连接对象 ---------- */
typedef struct
{
    msock_t fd;
    uint32_t seq;
    uint32_t conn_id;
    const char *db_path;
    int is_dir;
    int mysql_port;
    char session_id[64];
    char db_name[64];
    int auto_commit;
    int in_trans;
    int more_results;
    int last_was_err;
    int multi_enabled;
    long long last_insert_id;
    uint32_t client_caps;
    unsigned char salt[20];
    mstmt_t *stmts[MYSQL_MAX_STMTS];
    uint32_t next_stmt_id;
} mconn_t;

typedef struct
{
    const char *db_path;
    int is_dir;
    int port;
    msock_t listen_fd;
} mysql_server_t;

static mysql_server_t g_msrv;
static pthread_mutex_t g_conn_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_conn_seq = 0;

static char *xstrdup(const char *s)
{
    if (s == NULL)
    {
        s = "";
    }
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1);
    if (p != NULL)
    {
        memcpy(p, s, n + 1);
    }
    return p;
}

static int mysql_debug_enabled(void)
{
    const char *e = getenv("CSDB_MYSQL_DEBUG");
    return e != NULL && e[0] == '1';
}

static unsigned int base_status(const mconn_t *c)
{
    unsigned int st = 0;
    if (c->in_trans)
    {
        st |= SERVER_STATUS_IN_TRANS;
    }
    if (c->auto_commit)
    {
        st |= SERVER_STATUS_AUTOCOMMIT;
    }
    return st;
}

static unsigned int status_flags(const mconn_t *c)
{
    unsigned int st = base_status(c);
    if (c->more_results)
    {
        st |= SERVER_MORE_RESULTS_EXISTS;
    }
    return st;
}

static int read_packet(msock_t fd, uint32_t *seq_out, unsigned char **out, size_t *len_out)
{
    unsigned char *buf = NULL;
    size_t total = 0;
    size_t cap = 0;
    uint32_t seq = 0;
    for (;;)
    {
        unsigned char hdr[4];
        if (net_read_all(fd, hdr, 4) != 0)
        {
            free(buf);
            return -1;
        }
        size_t plen = (size_t)hdr[0] | ((size_t)hdr[1] << 8) | ((size_t)hdr[2] << 16);
        seq = hdr[3];
        if (total + plen + 1 > cap)
        {
            size_t ncap = cap == 0 ? 256 : cap * 2;
            while (ncap < total + plen + 1)
            {
                ncap *= 2;
            }
            unsigned char *g = (unsigned char *)realloc(buf, ncap);
            if (g == NULL)
            {
                free(buf);
                return -1;
            }
            buf = g;
            cap = ncap;
        }
        if (plen > 0 && net_read_all(fd, buf + total, plen) != 0)
        {
            free(buf);
            return -1;
        }
        total += plen;
        if (plen < 0xffffffu)
        {
            break;
        }
    }
    if (buf == NULL)
    {
        buf = (unsigned char *)malloc(1);
        if (buf == NULL)
        {
            return -1;
        }
    }
    buf[total] = '\0';
    *seq_out = seq;
    *out = buf;
    *len_out = total;
    return 0;
}

static int send_packet(mconn_t *c, const unsigned char *data, size_t len)
{
    const size_t max_payload = 0xffffffu;
    while (len >= max_payload)
    {
        unsigned char hdr[4];
        hdr[0] = 0xffu;
        hdr[1] = 0xffu;
        hdr[2] = 0xffu;
        hdr[3] = (unsigned char)(c->seq++ & 0xffu);
        if (net_write_all(c->fd, hdr, 4) != 0 ||
            net_write_all(c->fd, data, max_payload) != 0)
        {
            return -1;
        }
        data += max_payload;
        len -= max_payload;
    }
    unsigned char hdr[4];
    hdr[0] = (unsigned char)(len & 0xffu);
    hdr[1] = (unsigned char)((len >> 8) & 0xffu);
    hdr[2] = (unsigned char)((len >> 16) & 0xffu);
    hdr[3] = (unsigned char)(c->seq++ & 0xffu);
    if (net_write_all(c->fd, hdr, 4) != 0)
    {
        return -1;
    }
    if (len > 0 && net_write_all(c->fd, data, len) != 0)
    {
        return -1;
    }
    return 0;
}

static int send_buf_packet(mconn_t *c, mbuf_t *b)
{
    int rc = send_packet(c, b->p, b->len);
    free(b->p);
    b->p = NULL;
    b->len = b->cap = 0;
    return rc;
}

static int send_ok(mconn_t *c, uint64_t affected, uint64_t insert_id)
{
    c->last_was_err = 0;
    mbuf_t b;
    memset(&b, 0, sizeof(b));
    mb_u8(&b, 0x00);
    mb_lenenc_int(&b, affected);
    mb_lenenc_int(&b, insert_id);
    mb_u16(&b, status_flags(c));
    mb_u16(&b, 0);
    return send_buf_packet(c, &b);
}

static int ci_contains(const char *hay, const char *needle);
static int ci_starts(const char *s, const char *prefix);

static void classify_error(const char *msg, int *code, const char **state)
{
    if (msg == NULL) msg = "";
    if (strstr(msg, "死锁") != NULL)
    {
        *code = 1213; *state = "40001";
    }
    else if (strstr(msg, "NOWAIT") != NULL)
    {
        *code = 3572; *state = "HY000";
    }
    else if (strstr(msg, "锁等待超时") != NULL || strstr(msg, "超时") != NULL)
    {
        *code = 1205; *state = "HY000";
    }
    else if (strstr(msg, "表已存在") != NULL)
    {
        *code = 1050; *state = "42S01";
    }
    else if (strstr(msg, "数据库已存在") != NULL)
    {
        *code = 1007; *state = "HY000";
    }
    else if (strstr(msg, "ID 已存在") != NULL || strstr(msg, "主键冲突") != NULL ||
             strstr(msg, "主键重复") != NULL || strstr(msg, "主键已存在") != NULL ||
             strstr(msg, "重复") != NULL || strstr(msg, "unique") != NULL ||
             strstr(msg, "Duplicate") != NULL)
    {
        *code = 1062; *state = "23000";
    }
    else if (strstr(msg, "NOT NULL") != NULL || strstr(msg, "NULL") != NULL)
    {
        *code = 1048; *state = "23000";
    }
    else if (strstr(msg, "未知列") != NULL)
    {
        *code = 1054; *state = "42S22";
    }
    else if (strstr(msg, "表不存在") != NULL || strstr(msg, "未知表") != NULL)
    {
        *code = 1146; *state = "42S02";
    }
    else if (strstr(msg, "数据库不存在") != NULL)
    {
        *code = 1049; *state = "42000";
    }
    else if (strstr(msg, "保存点不存在") != NULL)
    {
        *code = 1305; *state = "42000";
    }
    else if (strstr(msg, "语法") != NULL || strstr(msg, "解析") != NULL ||
             strstr(msg, "SQL 错误") != NULL || strstr(msg, "只支持") != NULL ||
             strstr(msg, "不支持") != NULL || strstr(msg, "需要") != NULL ||
             strstr(msg, "未知语句") != NULL)
    {
        *code = 1064; *state = "42000";
    }
    else if (strstr(msg, "内存不足") != NULL)
    {
        *code = 1037; *state = "HY001";
    }
    else if (strstr(msg, "打开数据文件") != NULL || strstr(msg, "IO") != NULL ||
             strstr(msg, "索引损坏") != NULL)
    {
        *code = 1030; *state = "HY000";
    }
    else if (strstr(msg, "没有活动事务") != NULL)
    {
        *code = 1196; *state = "HY000";
    }
    else
    {
        *code = 1105; *state = "HY000";
    }
}

static int send_err_state(mconn_t *c, int code, const char *state, const char *msg)
{
    c->last_was_err = 1;
    if (msg == NULL)
    {
        msg = "";
    }
    if (state == NULL || strlen(state) != 5)
    {
        state = "HY000";
    }
    mbuf_t b;
    memset(&b, 0, sizeof(b));
    mb_u8(&b, 0xff);
    mb_u16(&b, (unsigned int)code);
    if (c->client_caps == 0 || (c->client_caps & CLIENT_PROTOCOL_41) != 0)
    {
        mb_u8(&b, '#');
        mb_put(&b, state, 5);
    }
    mb_put(&b, msg, strlen(msg));
    return send_buf_packet(c, &b);
}

static int send_err(mconn_t *c, int code, const char *msg)
{
    int c2 = code;
    const char *st = "HY000";
    if (code == 1064)
    {
        /* 引擎层错误统一从 1064 进入，再按消息归类为更准确的错误码/SQLSTATE */
        classify_error(msg, &c2, &st);
    }
    return send_err_state(c, c2, st, msg);
}

static int send_err_sql(mconn_t *c, const char *msg)
{
    int code = 1105;
    const char *st = "HY000";
    classify_error(msg, &code, &st);
    return send_err_state(c, code, st, msg);
}

static int send_eof_base(mconn_t *c)
{
    mbuf_t b;
    memset(&b, 0, sizeof(b));
    mb_u8(&b, 0xfe);
    mb_u16(&b, 0);
    mb_u16(&b, base_status(c));
    return send_buf_packet(c, &b);
}

static int send_eof_status(mconn_t *c, unsigned int st)
{
    mbuf_t b;
    memset(&b, 0, sizeof(b));
    mb_u8(&b, 0xfe);
    mb_u16(&b, 0);
    mb_u16(&b, st);
    return send_buf_packet(c, &b);
}

static int send_eof(mconn_t *c)
{
    return send_eof_status(c, status_flags(c));
}

/* ---------- SQL 结果模型 ---------- */
typedef struct
{
    char *name;
    char *org_name;
    char *table;
    int type;        /* MYSQL_TYPE_* */
    int nullable;
    int pk;
    int autoinc;
    int unsigned_flag;
    uint32_t length;
    uint8_t decimals;
    uint8_t charset;
} mcol_t;

struct mres_s
{
    char **cols;
    int ncols;
    mcol_t *meta;     /* 与 cols 平行；NULL 时发送阶段按值推断 */
    char ***rows;
    int nrows;
    int row_cap;
    int affected;
    long long insert_id;
    int is_err;
    char err[512];
};

static void res_meta_free(mres_t *r)
{
    if (r->meta != NULL)
    {
        for (int i = 0; i < r->ncols; i++)
        {
            free(r->meta[i].name);
            free(r->meta[i].org_name);
            free(r->meta[i].table);
        }
        free(r->meta);
        r->meta = NULL;
    }
}

static void res_free(mres_t *r)
{
    if (r == NULL)
    {
        return;
    }
    res_meta_free(r);
    for (int i = 0; i < r->ncols; i++)
    {
        free(r->cols != NULL ? r->cols[i] : NULL);
    }
    free(r->cols);
    for (int i = 0; i < r->nrows; i++)
    {
        char **row = r->rows[i];
        for (int j = 0; j < r->ncols; j++)
        {
            free(row[j]);
        }
        free(row);
    }
    free(r->rows);
    memset(r, 0, sizeof(*r));
}

static void res_set_err(mres_t *r, const char *msg)
{
    r->is_err = 1;
    r->ncols = 0;
    r->nrows = 0;
    snprintf(r->err, sizeof(r->err), "%s", msg != NULL ? msg : "SQL 执行失败");
}

static int res_add_row(mres_t *r, char **row)
{
    if (r->nrows >= r->row_cap)
    {
        int ncap = r->row_cap == 0 ? 8 : r->row_cap * 2;
        char ***g = (char ***)realloc(r->rows, (size_t)ncap * sizeof(char **));
        if (g == NULL)
        {
            return -1;
        }
        r->rows = g;
        r->row_cap = ncap;
    }
    r->rows[r->nrows++] = row;
    return 0;
}

/* 快捷构造静态结果集；rows_csv 是每行逗号分隔（按列数拆） */
static int res_build_static(mres_t *r, int ncols, const char *const *col_names,
                            int nrows, const char *const *rows_csv)
{
    memset(r, 0, sizeof(*r));
    char **cols = (char **)calloc((size_t)(ncols > 0 ? ncols : 1), sizeof(char *));
    if (cols == NULL)
    {
        return -1;
    }
    for (int i = 0; i < ncols; i++)
    {
        cols[i] = xstrdup(col_names[i]);
        if (cols[i] == NULL)
        {
            for (int j = 0; j < i; j++)
            {
                free(cols[j]);
            }
            free(cols);
            return -1;
        }
    }
    r->cols = cols;
    r->ncols = ncols;
    for (int i = 0; i < nrows; i++)
    {
        char **row = (char **)calloc((size_t)(ncols > 0 ? ncols : 1), sizeof(char *));
        if (row == NULL)
        {
            res_free(r);
            return -1;
        }
        for (int j = 0; j < ncols; j++)
        {
            size_t s = 0, e = 0;
            if (csv_span(rows_csv[i], strlen(rows_csv[i]), (size_t)j, &s, &e))
            {
                char tmp[512];
                if (csv_value(rows_csv[i], strlen(rows_csv[i]), (size_t)j, tmp, sizeof(tmp)))
                {
                    row[j] = xstrdup(tmp);
                }
                else
                {
                    row[j] = xstrdup("");
                }
            }
            else
            {
                row[j] = xstrdup("");
            }
            if (row[j] == NULL)
            {
                for (int k = 0; k < j; k++)
                {
                    free(row[k]);
                }
                free(row);
                res_free(r);
                return -1;
            }
        }
        if (res_add_row(r, row) != 0)
        {
            for (int k = 0; k < ncols; k++)
            {
                free(row[k]);
            }
            free(row);
            res_free(r);
            return -1;
        }
    }
    return 0;
}

/* ---------- 极简 JSON 解析（只针对 csdbm /sql 响应） ---------- */
static const char *j_skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
    {
        p++;
    }
    return p;
}

static const char *j_skip_string(const char *p)
{
    if (*p != '"')
    {
        return p;
    }
    p++;
    while (*p != '\0')
    {
        if (*p == '\\' && p[1] != '\0')
        {
            p += 2;
            continue;
        }
        if (*p == '"')
        {
            return p + 1;
        }
        p++;
    }
    return p;
}

static const char *j_skip_value(const char *p)
{
    p = j_skip_ws(p);
    if (*p == '"')
    {
        return j_skip_string(p);
    }
    if (*p == '{' || *p == '[')
    {
        int depth = 0;
        while (*p != '\0')
        {
            if (*p == '"')
            {
                p = j_skip_string(p);
                continue;
            }
            if (*p == '{' || *p == '[')
            {
                depth++;
            }
            else if (*p == '}' || *p == ']')
            {
                depth--;
                if (depth == 0)
                {
                    return p + 1;
                }
            }
            p++;
        }
        return p;
    }
    while (*p != '\0' && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
    {
        p++;
    }
    return p;
}

static int j_hex4(const char *p, unsigned int *out)
{
    unsigned int v = 0;
    for (int i = 0; i < 4; i++)
    {
        char c = p[i];
        unsigned int d;
        if (c >= '0' && c <= '9') d = (unsigned int)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (unsigned int)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (unsigned int)(c - 'A' + 10);
        else return -1;
        v = (v << 4) | d;
    }
    *out = v;
    return 0;
}

/* 解析 JSON 字符串：out 为 NULL 时只跳过；否则按 UTF-8 写入 */
static int j_parse_string(const char **pp, char *out, size_t cap)
{
    const char *p = *pp;
    if (*p != '"')
    {
        return -1;
    }
    p++;
    size_t n = 0;
    while (*p != '\0' && *p != '"')
    {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\')
        {
            char e = *p++;
            switch (e)
            {
                case '"': c = '"'; break;
                case '\\': c = '\\'; break;
                case '/': c = '/'; break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case 't': c = '\t'; break;
                case 'u':
                {
                    unsigned int cp = 0;
                    if (j_hex4(p, &cp) != 0)
                    {
                        return -1;
                    }
                    p += 4;
                    if (cp >= 0xd800u && cp <= 0xdbffu && p[0] == '\\' && p[1] == 'u')
                    {
                        unsigned int lo = 0;
                        if (j_hex4(p + 2, &lo) == 0 && lo >= 0xdc00u && lo <= 0xdfffu)
                        {
                            cp = 0x10000u + ((cp - 0xd800u) << 10) + (lo - 0xdc00u);
                            p += 6;
                        }
                    }
                    if (out != NULL)
                    {
                        if (cp < 0x80u)
                        {
                            if (n + 1 < cap) out[n++] = (char)cp;
                        }
                        else if (cp < 0x800u)
                        {
                            if (n + 2 < cap)
                            {
                                out[n++] = (char)(0xc0u | (cp >> 6));
                                out[n++] = (char)(0x80u | (cp & 0x3fu));
                            }
                        }
                        else if (cp < 0x10000u)
                        {
                            if (n + 3 < cap)
                            {
                                out[n++] = (char)(0xe0u | (cp >> 12));
                                out[n++] = (char)(0x80u | ((cp >> 6) & 0x3fu));
                                out[n++] = (char)(0x80u | (cp & 0x3fu));
                            }
                        }
                        else
                        {
                            if (n + 4 < cap)
                            {
                                out[n++] = (char)(0xf0u | (cp >> 18));
                                out[n++] = (char)(0x80u | ((cp >> 12) & 0x3fu));
                                out[n++] = (char)(0x80u | ((cp >> 6) & 0x3fu));
                                out[n++] = (char)(0x80u | (cp & 0x3fu));
                            }
                        }
                    }
                    continue;
                }
                default: c = (unsigned char)e; break;
            }
        }
        if (out != NULL && n + 1 < cap)
        {
            out[n++] = (char)c;
        }
    }
    if (*p != '"')
    {
        return -1;
    }
    p++;
    if (out != NULL)
    {
        if (cap > 0)
        {
            out[n] = '\0';
        }
    }
    *pp = p;
    return 0;
}

static char *j_decode_string_alloc(const char **pp)
{
    const char *p = *pp;
    if (*p != '"')
    {
        return NULL;
    }
    size_t cap = strlen(p) + 1;
    char *out = (char *)malloc(cap);
    if (out == NULL)
    {
        return NULL;
    }
    if (j_parse_string(&p, out, cap) != 0)
    {
        free(out);
        return NULL;
    }
    *pp = p;
    return out;
}

static int j_get_field(const char *json, const char *key, const char **val)
{
    if (json == NULL)
    {
        return 0;
    }
    const char *p = j_skip_ws(json);
    if (*p != '{')
    {
        return 0;
    }
    p++;
    for (;;)
    {
        p = j_skip_ws(p);
        if (*p == '}' || *p == '\0')
        {
            return 0;
        }
        if (*p != '"')
        {
            return 0;
        }
        char kbuf[64];
        if (j_parse_string(&p, kbuf, sizeof(kbuf)) != 0)
        {
            return 0;
        }
        p = j_skip_ws(p);
        if (*p != ':')
        {
            return 0;
        }
        p++;
        const char *v = j_skip_ws(p);
        if (strcmp(kbuf, key) == 0)
        {
            *val = v;
            return 1;
        }
        p = j_skip_value(v);
        p = j_skip_ws(p);
        if (*p == ',')
        {
            p++;
            continue;
        }
        if (*p == '}')
        {
            return 0;
        }
        if (*p != '\0')
        {
            return 0;
        }
    }
}

static int j_parse_string_array(const char *val, char ***out, int *out_n)
{
    const char *p = j_skip_ws(val);
    if (*p != '[')
    {
        return -1;
    }
    p++;
    char **arr = NULL;
    int n = 0, cap = 0;
    for (;;)
    {
        p = j_skip_ws(p);
        if (*p == ']')
        {
            p++;
            break;
        }
        if (*p != '"')
        {
            goto fail;
        }
        char *s = j_decode_string_alloc(&p);
        if (s == NULL)
        {
            goto fail;
        }
        if (n >= cap)
        {
            int ncap = cap == 0 ? 8 : cap * 2;
            char **g = (char **)realloc(arr, (size_t)ncap * sizeof(char *));
            if (g == NULL)
            {
                free(s);
                goto fail;
            }
            arr = g;
            cap = ncap;
        }
        arr[n++] = s;
        p = j_skip_ws(p);
        if (*p == ',')
        {
            p++;
            continue;
        }
        if (*p == ']')
        {
            p++;
            break;
        }
        goto fail;
    }
    *out = arr;
    *out_n = n;
    return 0;
fail:
    for (int i = 0; i < n; i++)
    {
        free(arr[i]);
    }
    free(arr);
    return -1;
}

static int j_parse_rows(const char *val, int ncols, char ****out_rows, int *out_n)
{
    const char *p = j_skip_ws(val);
    if (*p != '[')
    {
        return -1;
    }
    p++;
    char ***rows = NULL;
    int n = 0, cap = 0;
    for (;;)
    {
        p = j_skip_ws(p);
        if (*p == ']')
        {
            p++;
            break;
        }
        if (*p != '"')
        {
            goto fail;
        }
        char *csv = j_decode_string_alloc(&p);
        if (csv == NULL)
        {
            goto fail;
        }
        size_t clen = strlen(csv);
        char **row = (char **)calloc((size_t)(ncols > 0 ? ncols : 1), sizeof(char *));
        if (row == NULL)
        {
            free(csv);
            goto fail;
        }
        for (int j = 0; j < ncols; j++)
        {
            size_t rs = 0, re = 0;
            if (csv_span(csv, clen, (size_t)j, &rs, &re))
            {
                size_t need = re - rs + 2;
                char *cell = (char *)malloc(need);
                if (cell == NULL)
                {
                    for (int k = 0; k < j; k++) free(row[k]);
                    free(row);
                    free(csv);
                    goto fail;
                }
                if (!csv_value(csv, clen, (size_t)j, cell, need))
                {
                    cell[0] = '\0';
                }
                row[j] = cell;
            }
            else
            {
                row[j] = xstrdup("");
                if (row[j] == NULL)
                {
                    for (int k = 0; k < j; k++) free(row[k]);
                    free(row);
                    free(csv);
                    goto fail;
                }
            }
        }
        free(csv);
        if (n >= cap)
        {
            int ncap = cap == 0 ? 8 : cap * 2;
            char ***g = (char ***)realloc(rows, (size_t)ncap * sizeof(char **));
            if (g == NULL)
            {
                for (int k = 0; k < ncols; k++) free(row[k]);
                free(row);
                goto fail;
            }
            rows = g;
            cap = ncap;
        }
        rows[n++] = row;
        p = j_skip_ws(p);
        if (*p == ',')
        {
            p++;
            continue;
        }
        if (*p == ']')
        {
            p++;
            break;
        }
        goto fail;
    }
    *out_rows = rows;
    *out_n = n;
    return 0;
fail:
    for (int i = 0; i < n; i++)
    {
        for (int j = 0; j < ncols; j++) free(rows[i][j]);
        free(rows[i]);
    }
    free(rows);
    return -1;
}

static int map_col_type(const char *t)
{
    if (t == NULL) return MYSQL_TYPE_VAR_STRING;
    if (strcmp(t, "int") == 0 || strcmp(t, "bigint") == 0 || strcmp(t, "long") == 0) return MYSQL_TYPE_LONGLONG;
    if (strcmp(t, "decimal") == 0) return MYSQL_TYPE_NEWDECIMAL;
    if (strcmp(t, "date") == 0) return MYSQL_TYPE_DATE;
    if (strcmp(t, "datetime") == 0) return MYSQL_TYPE_DATETIME;
    if (strcmp(t, "timestamp") == 0) return MYSQL_TYPE_TIMESTAMP;
    if (strcmp(t, "time") == 0) return MYSQL_TYPE_TIME;
    if (strcmp(t, "char") == 0) return MYSQL_TYPE_STRING;
    if (strcmp(t, "text") == 0 || strcmp(t, "blob") == 0) return MYSQL_TYPE_BLOB;
    return MYSQL_TYPE_VAR_STRING;
}

static char *j_substr(const char *start, const char *end)
{
    size_t n = (size_t)(end - start);
    char *s = (char *)malloc(n + 1);
    if (s == NULL) return NULL;
    memcpy(s, start, n);
    s[n] = '\0';
    return s;
}

/* 解析 meta 数组对象；字段短名 n/o/t/ty/nl/len/dec/pk/ai */
static int j_parse_meta(const char *val, int ncols, mcol_t **out)
{
    if (val == NULL || ncols <= 0) return 0;
    mcol_t *meta = (mcol_t *)calloc((size_t)ncols, sizeof(mcol_t));
    if (meta == NULL) return -1;
    const char *p = j_skip_ws(val);
    if (*p != '[') { free(meta); return -1; }
    p++;
    for (int i = 0; i < ncols; i++)
    {
        p = j_skip_ws(p);
        if (*p != '{') break;
        const char *end = j_skip_value(p);
        char *obj = j_substr(p, end);
        if (obj == NULL) { free(meta); return -1; }
        const char *v = NULL;
        char *s = NULL;
        mcol_t *m = &meta[i];
        m->type = MYSQL_TYPE_VAR_STRING;
        m->length = 255;
        m->charset = MYSQL_CHARSET_UTF8MB4;
        if (j_get_field(obj, "n", &v)) { s = j_decode_string_alloc(&v); if (s) m->name = s; }
        if (j_get_field(obj, "o", &v)) { s = j_decode_string_alloc(&v); if (s) m->org_name = s; }
        if (j_get_field(obj, "t", &v)) { s = j_decode_string_alloc(&v); if (s) m->table = s; }
        if (j_get_field(obj, "ty", &v))
        {
            s = j_decode_string_alloc(&v);
            if (s) { m->type = map_col_type(s); free(s); }
        }
        if (j_get_field(obj, "nl", &v)) m->nullable = atoi(v);
        if (j_get_field(obj, "len", &v)) m->length = (uint32_t)atoi(v);
        if (j_get_field(obj, "dec", &v)) m->decimals = (uint8_t)atoi(v);
        if (j_get_field(obj, "pk", &v)) m->pk = atoi(v);
        if (j_get_field(obj, "ai", &v)) m->autoinc = atoi(v);
        free(obj);
        p = j_skip_ws(end);
        if (*p == ',') { p++; continue; }
        break;
    }
    *out = meta;
    return 0;
}

/* 解析 nulls 数组（每行 16 位十六进制位图），把对应行单元格替换为 NULL */
static void j_parse_nulls(const char *val, mres_t *res)
{
    if (val == NULL || res->rows == NULL) return;
    const char *p = j_skip_ws(val);
    if (*p != '[') return;
    p++;
    for (int i = 0; i < res->nrows; i++)
    {
        p = j_skip_ws(p);
        if (*p != '"') break;
        char *hex = j_decode_string_alloc(&p);
        if (hex == NULL) break;
        unsigned long long mask = strtoull(hex, NULL, 16);
        free(hex);
        for (int j = 0; j < res->ncols; j++)
        {
            if (mask & (1ULL << j))
            {
                if (res->rows[i][j] != NULL)
                {
                    free(res->rows[i][j]);
                    res->rows[i][j] = NULL;
                }
            }
        }
        p = j_skip_ws(p);
        if (*p == ',') p++;
    }
}

static int parse_affected_from_extra(const char *extra)
{
    if (extra == NULL)
    {
        return 0;
    }
    const char *prefixes[] = {"已插入 ", "已更新 ", "已删除 ", "已创建 ", "已修改 ", "已导入 "};
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++)
    {
        const char *p = strstr(extra, prefixes[i]);
        if (p != NULL)
        {
            p += strlen(prefixes[i]);
            while (*p == ' ') p++;
            if (*p >= '0' && *p <= '9')
            {
                return atoi(p);
            }
        }
    }
    return 0;
}

/* 把 csdbm /sql 的 JSON 响应解析成 mres_t */
static int parse_sql_json(const char *json, mres_t *res)
{
    memset(res, 0, sizeof(*res));
    if (json == NULL)
    {
        res_set_err(res, "服务端无响应（可能内存不足）");
        return -1;
    }
    const char *v = NULL;
    int ok = 0;
    if (j_get_field(json, "ok", &v))
    {
        ok = atoi(v);
    }
    if (!ok)
    {
        char *em = NULL;
        if (j_get_field(json, "error", &v))
        {
            const char *p = v;
            em = j_decode_string_alloc(&p);
        }
        res_set_err(res, em != NULL ? em : "SQL 执行失败");
        free(em);
        return -1;
    }
    const char *cols_val = NULL;
    if (j_get_field(json, "columns", &cols_val))
    {
        char **cols = NULL;
        int ncols = 0;
        if (j_parse_string_array(cols_val, &cols, &ncols) != 0)
        {
            res_set_err(res, "服务端响应 columns 解析失败");
            return -1;
        }
        res->cols = cols;
        res->ncols = ncols;
        const char *rows_val = NULL;
        if (j_get_field(json, "rows", &rows_val))
        {
            char ***rows = NULL;
            int nrows = 0;
            if (j_parse_rows(rows_val, ncols, &rows, &nrows) != 0)
            {
                res_free(res);
                res_set_err(res, "服务端响应 rows 解析失败");
                return -1;
            }
            res->rows = rows;
            res->nrows = nrows;
            res->row_cap = nrows;
        }
        const char *meta_val = NULL;
        if (j_get_field(json, "meta", &meta_val))
        {
            (void)j_parse_meta(meta_val, ncols, &res->meta);
        }
        const char *nulls_val = NULL;
        if (j_get_field(json, "nulls", &nulls_val))
        {
            j_parse_nulls(nulls_val, res);
        }
        return 0;
    }
    /* 非结果集：优先读取结构化 affected/insert_id，回退解析 extra 里的中文提示 */
    const char *aff_val = NULL;
    const char *iid_val = NULL;
    int has_structured = 0;
    if (j_get_field(json, "affected", &aff_val))
    {
        res->affected = atoi(aff_val);
        has_structured = 1;
    }
    if (j_get_field(json, "insert_id", &iid_val))
    {
        res->insert_id = atoll(iid_val);
        has_structured = 1;
    }
    const char *extra_val = NULL;
    if (j_get_field(json, "extra", &extra_val))
    {
        const char *p = extra_val;
        char *extra = j_decode_string_alloc(&p);
        if (extra != NULL)
        {
            if (!has_structured)
            {
                res->affected = parse_affected_from_extra(extra);
            }
            free(extra);
        }
    }
    return 0;
}

static int run_sql_json(mconn_t *c, const char *sql, mres_t *res)
{
    char *json = sql_exec_json_ex(c->db_path, c->is_dir, sql, c->session_id);
    int rc = parse_sql_json(json, res);
    free(json);
    return rc;
}

/* ---------- 结果集发送 ---------- */
static int infer_col_type(const mres_t *res, int col)
{
    int any = 0;
    int is_int = 1;
    int is_dec = 1;
    for (int i = 0; i < res->nrows; i++)
    {
        const char *v = res->rows[i][col];
        if (v == NULL || v[0] == '\0')
        {
            continue;
        }
        any = 1;
        const char *p = v;
        if (*p == '-' || *p == '+') p++;
        int digits = 0;
        while (*p >= '0' && *p <= '9') { p++; digits++; }
        if (digits == 0)
        {
            is_int = 0;
            is_dec = 0;
            break;
        }
        if (*p == '.')
        {
            is_int = 0;
            p++;
            int frac = 0;
            while (*p >= '0' && *p <= '9') { p++; frac++; }
            if (frac == 0)
            {
                is_dec = 0;
                break;
            }
        }
        if (*p != '\0')
        {
            is_int = 0;
            is_dec = 0;
            break;
        }
    }
    if (!any)
    {
        return MYSQL_TYPE_VAR_STRING;
    }
    if (is_int)
    {
        return MYSQL_TYPE_LONGLONG;
    }
    if (is_dec)
    {
        return MYSQL_TYPE_NEWDECIMAL;
    }
    return MYSQL_TYPE_VAR_STRING;
}

static void mcol_effective(const mres_t *res, int col, mcol_t *m)
{
    memset(m, 0, sizeof(*m));
    if (res->meta != NULL && col >= 0 && col < res->ncols)
    {
        *m = res->meta[col];
        if (m->name == NULL) m->name = res->cols[col];
        if (m->length == 0) m->length = 255;
        if (m->type == MYSQL_TYPE_VAR_STRING || m->type == MYSQL_TYPE_STRING)
        {
            m->charset = MYSQL_CHARSET_UTF8MB4;
        }
        return;
    }
    m->name = (col >= 0 && col < res->ncols) ? res->cols[col] : "";
    m->type = infer_col_type(res, col);
    m->nullable = 1;
    m->length = 255;
    m->charset = (m->type == MYSQL_TYPE_VAR_STRING) ? MYSQL_CHARSET_UTF8MB4 : MYSQL_CHARSET_BINARY;
}

static int is_string_type(int type)
{
    return type == MYSQL_TYPE_VAR_STRING || type == MYSQL_TYPE_STRING ||
           type == MYSQL_TYPE_VARCHAR || type == MYSQL_TYPE_BLOB ||
           type == MYSQL_TYPE_TINY_BLOB || type == MYSQL_TYPE_MEDIUM_BLOB ||
           type == MYSQL_TYPE_LONG_BLOB || type == MYSQL_TYPE_JSON;
}

static int send_column_def(mconn_t *c, const mcol_t *m, const char *fallback_name)
{
    const char *name = (m->name != NULL) ? m->name : (fallback_name != NULL ? fallback_name : "");
    const char *org = (m->org_name != NULL && m->org_name[0] != '\0') ? m->org_name : name;
    const char *table = (m->table != NULL) ? m->table : "";
    int type = m->type;
    uint32_t clen = m->length > 0 ? m->length : 255;
    if (is_string_type(type) && clen < 16384)
    {
        clen *= 4; /* utf8mb4 字节长度，Connector/J 按字符集最大宽度换算显示宽度 */
    }
    if (clen == 0 || clen > 65535)
    {
        clen = 65535;
    }
    unsigned int flags = 0;
    if (!m->nullable) flags |= NOT_NULL_FLAG;
    if (m->pk) flags |= PRI_KEY_FLAG;
    if (m->autoinc) flags |= AUTO_INCREMENT_FLAG;
    if (m->unsigned_flag) flags |= UNSIGNED_FLAG;
    if (type == MYSQL_TYPE_LONGLONG || type == MYSQL_TYPE_LONG ||
        type == MYSQL_TYPE_SHORT || type == MYSQL_TYPE_TINY ||
        type == MYSQL_TYPE_INT24 || type == MYSQL_TYPE_NEWDECIMAL ||
        type == MYSQL_TYPE_DECIMAL || type == MYSQL_TYPE_FLOAT ||
        type == MYSQL_TYPE_DOUBLE)
    {
        flags |= NUM_FLAG;
    }
    mbuf_t b;
    memset(&b, 0, sizeof(b));
    mb_lenenc_str(&b, "def", 3);
    mb_lenenc_str(&b, c->db_name, strlen(c->db_name));
    mb_lenenc_str(&b, table, strlen(table));
    mb_lenenc_str(&b, table, strlen(table));
    mb_lenenc_str(&b, name, strlen(name));
    mb_lenenc_str(&b, org, strlen(org));
    mb_u8(&b, 0x0c);
    mb_u16(&b, (unsigned int)(is_string_type(type) ? MYSQL_CHARSET_UTF8MB4 : MYSQL_CHARSET_BINARY));
    mb_u32(&b, clen);
    mb_u8(&b, (unsigned int)type);
    mb_u16(&b, flags);
    mb_u8(&b, m->decimals);
    mb_u16(&b, 0);
    return send_buf_packet(c, &b);
}

static void parse_date_parts(const char *v, int *y, int *mo, int *d,
                             int *h, int *mi, int *s)
{
    *y = *mo = *d = *h = *mi = *s = 0;
    if (v == NULL) return;
    sscanf(v, "%d-%d-%d %d:%d:%d", y, mo, d, h, mi, s);
}

static void parse_time_parts(const char *v, int *neg, int *h, int *mi, int *s)
{
    *neg = *h = *mi = *s = 0;
    if (v == NULL) return;
    const char *p = v;
    if (*p == '-') { *neg = 1; p++; }
    sscanf(p, "%d:%d:%d", h, mi, s);
}

static void mb_int_le(mbuf_t *b, uint64_t v, int n)
{
    for (int i = 0; i < n; i++)
    {
        mb_u8(b, (unsigned int)((v >> (8 * i)) & 0xffu));
    }
}

static int encode_binary_row(mbuf_t *b, const mres_t *res, const char **row)
{
    mb_u8(b, 0x00);
    int ncols = res->ncols;
    int bmlen = (ncols + 7 + 2) / 8;
    unsigned char bitmap[32];
    memset(bitmap, 0, sizeof(bitmap));
    if (bmlen > (int)sizeof(bitmap)) bmlen = (int)sizeof(bitmap);
    for (int j = 0; j < ncols; j++)
    {
        if (row[j] == NULL)
        {
            int bit = j + 2;
            bitmap[bit / 8] |= (unsigned char)(1u << (bit % 8));
        }
    }
    mb_put(b, bitmap, (size_t)bmlen);
    for (int j = 0; j < ncols; j++)
    {
        const char *v = row[j];
        if (v == NULL) continue;
        mcol_t m;
        mcol_effective(res, j, &m);
        switch (m.type)
        {
        case MYSQL_TYPE_TINY:
            mb_int_le(b, (uint64_t)strtoll(v, NULL, 10), 1);
            break;
        case MYSQL_TYPE_SHORT:
        case MYSQL_TYPE_YEAR:
            mb_int_le(b, (uint64_t)strtoll(v, NULL, 10), 2);
            break;
        case MYSQL_TYPE_LONG:
        case MYSQL_TYPE_INT24:
            mb_int_le(b, (uint64_t)strtoll(v, NULL, 10), 4);
            break;
        case MYSQL_TYPE_LONGLONG:
            mb_int_le(b, (uint64_t)strtoll(v, NULL, 10), 8);
            break;
        case MYSQL_TYPE_FLOAT:
        {
            float f = (float)strtod(v, NULL);
            unsigned char raw[4];
            memcpy(raw, &f, 4);
            mb_put(b, raw, 4);
            break;
        }
        case MYSQL_TYPE_DOUBLE:
        {
            double dv = strtod(v, NULL);
            unsigned char raw[8];
            memcpy(raw, &dv, 8);
            mb_put(b, raw, 8);
            break;
        }
        case MYSQL_TYPE_DATE:
        {
            int y, mo, d, h, mi, s;
            parse_date_parts(v, &y, &mo, &d, &h, &mi, &s);
            mb_u8(b, 4);
            mb_u16(b, (unsigned int)y);
            mb_u8(b, (unsigned int)mo);
            mb_u8(b, (unsigned int)d);
            break;
        }
        case MYSQL_TYPE_DATETIME:
        case MYSQL_TYPE_TIMESTAMP:
        {
            int y, mo, d, h, mi, s;
            parse_date_parts(v, &y, &mo, &d, &h, &mi, &s);
            int len = (h || mi || s) ? 7 : 4;
            mb_u8(b, (unsigned int)len);
            mb_u16(b, (unsigned int)y);
            mb_u8(b, (unsigned int)mo);
            mb_u8(b, (unsigned int)d);
            if (len == 7)
            {
                mb_u8(b, (unsigned int)h);
                mb_u8(b, (unsigned int)mi);
                mb_u8(b, (unsigned int)s);
            }
            break;
        }
        case MYSQL_TYPE_TIME:
        {
            int neg, h, mi, s;
            parse_time_parts(v, &neg, &h, &mi, &s);
            int days = h / 24;
            h = h % 24;
            mb_u8(b, 8);
            mb_u8(b, (unsigned int)neg);
            mb_u32(b, (uint32_t)days);
            mb_u8(b, (unsigned int)h);
            mb_u8(b, (unsigned int)mi);
            mb_u8(b, (unsigned int)s);
            break;
        }
        default:
            mb_lenenc_str(b, v, strlen(v));
            break;
        }
    }
    return 0;
}

static int send_result_header(mconn_t *c, const mres_t *res)
{
    mbuf_t b;
    memset(&b, 0, sizeof(b));
    mb_lenenc_int(&b, (uint64_t)res->ncols);
    if (send_buf_packet(c, &b) != 0)
    {
        return -1;
    }
    for (int i = 0; i < res->ncols; i++)
    {
        mcol_t m;
        mcol_effective(res, i, &m);
        if (send_column_def(c, &m, res->cols[i]) != 0)
        {
            return -1;
        }
    }
    return 0;
}

static int send_result_terminator(mconn_t *c, unsigned int st)
{
    if ((c->client_caps & CLIENT_DEPRECATE_EOF) == 0)
    {
        return send_eof_status(c, st);
    }
    mbuf_t b;
    memset(&b, 0, sizeof(b));
    mb_u8(&b, 0xfe);
    mb_lenenc_int(&b, 0);
    mb_lenenc_int(&b, 0);
    mb_u16(&b, st);
    mb_u16(&b, 0);
    return send_buf_packet(c, &b);
}

static int send_rows_range(mconn_t *c, const mres_t *res, int start, int max_rows,
                           int binary, int *out_sent)
{
    int n = res->nrows;
    int end = n;
    if (start < 0) start = 0;
    if (max_rows > 0 && start + max_rows < end)
    {
        end = start + max_rows;
    }
    for (int i = start; i < end; i++)
    {
        mbuf_t b;
        memset(&b, 0, sizeof(b));
        if (binary)
        {
            encode_binary_row(&b, res, (const char **)res->rows[i]);
        }
        else
        {
            for (int j = 0; j < res->ncols; j++)
            {
                const char *v = res->rows[i][j];
                if (v == NULL)
                {
                    mb_u8(&b, 0xfb);
                }
                else
                {
                    mb_lenenc_str(&b, v, strlen(v));
                }
            }
        }
        if (send_buf_packet(c, &b) != 0)
        {
            return -1;
        }
    }
    if (out_sent != NULL)
    {
        *out_sent = end - start;
    }
    return 0;
}

static int send_result_set_ex(mconn_t *c, const mres_t *res, int binary, int cursor_mode,
                              unsigned int extra_status)
{
    if (send_result_header(c, res) != 0)
    {
        return -1;
    }
    if ((c->client_caps & CLIENT_DEPRECATE_EOF) == 0)
    {
        unsigned int colst = base_status(c) | extra_status;
        if (send_eof_status(c, colst) != 0)
        {
            return -1;
        }
    }
    if (cursor_mode)
    {
        /* 游标：只回列定义 + EOF(CURSOR_EXISTS)，行由 COM_STMT_FETCH 取 */
        return 0;
    }
    if (send_rows_range(c, res, 0, 0, binary, NULL) != 0)
    {
        return -1;
    }
    return send_result_terminator(c, status_flags(c) | extra_status);
}

static int send_result_set(mconn_t *c, const mres_t *res)
{
    return send_result_set_ex(c, res, 0, 0, 0);
}

static int send_res(mconn_t *c, const mres_t *res)
{
    if (res->is_err)
    {
        return send_err_sql(c, res->err);
    }
    if (res->ncols > 0)
    {
        return send_result_set(c, res);
    }
    if (res->insert_id != 0)
    {
        c->last_insert_id = res->insert_id;
    }
    return send_ok(c, (uint64_t)res->affected, (uint64_t)res->insert_id);
}

/* ---------- SQL 文本辅助 ---------- */
static int ci_contains(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    if (n == 0)
    {
        return 1;
    }
    for (const char *p = hay; *p != '\0'; p++)
    {
        size_t i = 0;
        while (i < n && p[i] != '\0' && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
        {
            i++;
        }
        if (i == n)
        {
            return 1;
        }
    }
    return 0;
}

static int ci_starts(const char *s, const char *prefix)
{
    while (*prefix != '\0')
    {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix))
        {
            return 0;
        }
        s++;
        prefix++;
    }
    return 1;
}

static const char *skip_spaces(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
    {
        p++;
    }
    return p;
}

static char *normalize_sql(const char *sql, size_t len)
{
    char *buf = (char *)malloc(len + 1);
    if (buf == NULL)
    {
        return NULL;
    }
    memcpy(buf, sql, len);
    buf[len] = '\0';
    char *p = buf;
    for (;;)
    {
        p = (char *)skip_spaces(p);
        if (p[0] == '/' && p[1] == '*')
        {
            char *e = strstr(p + 2, "*/");
            if (e != NULL)
            {
                p = e + 2;
                continue;
            }
        }
        if (p[0] == '-' && p[1] == '-')
        {
            char *e = strchr(p + 2, '\n');
            if (e != NULL)
            {
                p = e + 1;
                continue;
            }
        }
        if (p[0] == '#')
        {
            char *e = strchr(p + 1, '\n');
            if (e != NULL)
            {
                p = e + 1;
                continue;
            }
        }
        break;
    }
    /* 去掉尾部空白 */
    size_t n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r' || p[n - 1] == '\n'))
    {
        p[--n] = '\0';
    }
    if (p != buf)
    {
        memmove(buf, p, n + 1);
    }
    return buf;
}

static void first_word(const char *sql, char *out, size_t cap)
{
    size_t n = 0;
    const char *p = skip_spaces(sql);
    while ((isalpha((unsigned char)*p) || *p == '_') && n + 1 < cap)
    {
        out[n++] = (char)toupper((unsigned char)*p++);
    }
    out[n] = '\0';
}

static int is_dml_word(const char *w)
{
    return strcmp(w, "INSERT") == 0 || strcmp(w, "UPDATE") == 0 || strcmp(w, "DELETE") == 0 ||
           strcmp(w, "REPLACE") == 0;
}

/* ---------- SHOW / SELECT 兼容探测 SQL ---------- */
static const char *sysvar_value(const mconn_t *c, const char *expr)
{
    /* 从表达式中取 @@[session.|global.]var */
    const char *at = strstr(expr, "@@");
    if (at == NULL)
    {
        return NULL;
    }
    char name[128];
    size_t n = 0;
    const char *p = at + 2;
    while (*p != '\0' && (isalnum((unsigned char)*p) || *p == '_' || *p == '.') && n + 1 < sizeof(name))
    {
        name[n++] = (char)tolower((unsigned char)*p++);
    }
    name[n] = '\0';
    const char *dot = strrchr(name, '.');
    const char *key = dot != NULL ? dot + 1 : name;
    if (strcmp(key, "version") == 0) return MYSQL_SERVER_VERSION;
    if (strcmp(key, "version_comment") == 0) return "csdb";
    if (strcmp(key, "autocommit") == 0) return c->auto_commit ? "1" : "0";
    if (strcmp(key, "auto_increment_increment") == 0) return "1";
    if (strcmp(key, "auto_increment_offset") == 0) return "1";
    if (strcmp(key, "transaction_isolation") == 0 || strcmp(key, "tx_isolation") == 0) return "READ-COMMITTED";
    if (strcmp(key, "transaction_read_only") == 0 || strcmp(key, "tx_read_only") == 0) return "0";
    if (strcmp(key, "lower_case_table_names") == 0) return "1";
    if (strcmp(key, "sql_mode") == 0) return "";
    if (strcmp(key, "time_zone") == 0) return "SYSTEM";
    if (strcmp(key, "system_time_zone") == 0) return "CST";
    if (strcmp(key, "character_set_client") == 0 || strcmp(key, "character_set_connection") == 0 ||
        strcmp(key, "character_set_results") == 0 || strcmp(key, "character_set_server") == 0 ||
        strcmp(key, "character_set_database") == 0) return "utf8mb4";
    if (strcmp(key, "collation_server") == 0 || strcmp(key, "collation_connection") == 0 ||
        strcmp(key, "collation_database") == 0) return "utf8mb4_general_ci";
    if (strcmp(key, "max_allowed_packet") == 0) return "67108864";
    if (strcmp(key, "net_buffer_length") == 0) return "16384";
    if (strcmp(key, "net_read_timeout") == 0 || strcmp(key, "net_write_timeout") == 0) return "60";
    if (strcmp(key, "wait_timeout") == 0 || strcmp(key, "interactive_timeout") == 0) return "28800";
    if (strcmp(key, "have_ssl") == 0 || strcmp(key, "have_openssl") == 0) return "DISABLED";
    if (strcmp(key, "performance_schema") == 0) return "0";
    if (strcmp(key, "default_storage_engine") == 0) return "CSDB";
    if (strcmp(key, "init_connect") == 0) return "";
    if (strcmp(key, "license") == 0) return "GPL";
    if (strcmp(key, "hostname") == 0) return "localhost";
    if (strcmp(key, "port") == 0)
    {
        static char portbuf[16];
        snprintf(portbuf, sizeof(portbuf), "%d", c->mysql_port);
        return portbuf;
    }
    if (strcmp(key, "protocol_version") == 0) return "10";
    if (strcmp(key, "connection_id") == 0)
    {
        static char idbuf[24];
        snprintf(idbuf, sizeof(idbuf), "%u", c->conn_id);
        return idbuf;
    }
    return "0";
}

static int eval_select_expr(const mconn_t *c, const char *expr, char *out, size_t cap)
{
    char e[512];
    size_t n = 0;
    const char *p = skip_spaces(expr);
    while (*p != '\0' && n + 1 < sizeof(e))
    {
        e[n++] = (char)tolower((unsigned char)*p++);
    }
    while (n > 0 && (e[n - 1] == ' ' || e[n - 1] == '\t'))
    {
        e[--n] = '\0';
    }
    const char *sv = sysvar_value(c, e);
    if (strstr(e, "@@") != NULL && sv != NULL)
    {
        snprintf(out, cap, "%s", sv);
        return 0;
    }
    if (strstr(e, "database()") != NULL)
    {
        snprintf(out, cap, "%s", c->db_name);
        return 0;
    }
    if (strstr(e, "version()") != NULL)
    {
        snprintf(out, cap, "%s", MYSQL_SERVER_VERSION);
        return 0;
    }
    if (strstr(e, "connection_id()") != NULL)
    {
        snprintf(out, cap, "%u", c->conn_id);
        return 0;
    }
    if (strstr(e, "user()") != NULL || strstr(e, "current_user") != NULL)
    {
        snprintf(out, cap, "root@localhost");
        return 0;
    }
    if (strstr(e, "last_insert_id()") != NULL)
    {
        snprintf(out, cap, "%lld", c->last_insert_id);
        return 0;
    }
    if (strstr(e, "now()") != NULL || strstr(e, "current_timestamp") != NULL)
    {
        time_t t = time(NULL);
        struct tm *tmv = localtime(&t);
        if (tmv != NULL)
        {
            strftime(out, cap, "%Y-%m-%d %H:%M:%S", tmv);
        }
        else
        {
            snprintf(out, cap, "1970-01-01 00:00:00");
        }
        return 0;
    }
    if (e[0] == '\'' && n >= 2 && e[n - 1] == '\'')
    {
        snprintf(out, cap, "%.*s", (int)(n - 2), e + 1);
        return 0;
    }
    if ((e[0] == '-' || isdigit((unsigned char)e[0])) )
    {
        snprintf(out, cap, "%s", e);
        return 0;
    }
    snprintf(out, cap, "0");
    return 0;
}

/* 判断是否是 Connector/J 的 SELECT @@... / SELECT DATABASE()/VERSION() 探测 */
static int handle_select_shim(mconn_t *c, const char *sql, mres_t *res)
{
    const char *p = skip_spaces(sql);
    if (!ci_starts(p, "select"))
    {
        return 0;
    }
    int has_sys = (strstr(p, "@@") != NULL) || ci_contains(p, "database()") ||
                  ci_contains(p, "version()") || ci_contains(p, "connection_id()") ||
                  ci_contains(p, "last_insert_id()") || ci_contains(p, "now()") ||
                  ci_contains(p, "current_timestamp");
    if (!has_sys)
    {
        return 0;
    }
    /* 有 FROM 且不是 FROM DUAL 则交给 SQL 引擎 */
    int from_pos = -1;
    for (const char *q = p + 6; *q != '\0'; q++)
    {
        if (ci_starts(q, "from") && (q == p + 6 || !isalnum((unsigned char)q[-1])))
        {
            from_pos = (int)(q - p);
            break;
        }
    }
    if (from_pos >= 0)
    {
        const char *after = skip_spaces(p + from_pos + 4);
        if (!ci_starts(after, "dual") || (after[4] != '\0' && !isspace((unsigned char)after[4]) && after[4] != ';'))
        {
            return 0;
        }
    }
    const char *sel_start = skip_spaces(p + 6);
    const char *sel_end = (from_pos >= 0) ? p + from_pos : p + strlen(p);
    /* 拆分选择列表 */
    char *exprs[32];
    int nexpr = 0;
    const char *q = sel_start;
    const char *seg = sel_start;
    int depth = 0;
    char quote = 0;
    while (q <= sel_end)
    {
        char ch = (q < sel_end) ? *q : ',';
        if (quote != 0)
        {
            if (ch == quote)
            {
                quote = 0;
            }
            else if (ch == '\\' && q + 1 < sel_end)
            {
                q++;
            }
        }
        else if (ch == '\'' || ch == '"')
        {
            quote = ch;
        }
        else if (ch == '(')
        {
            depth++;
        }
        else if (ch == ')')
        {
            depth--;
        }
        if (ch == ',' && depth <= 0)
        {
            size_t ln = (size_t)(q - seg);
            char *e = (char *)malloc(ln + 1);
            if (e == NULL)
            {
                for (int i = 0; i < nexpr; i++) free(exprs[i]);
                res_set_err(res, "内存不足");
                return 1;
            }
            memcpy(e, seg, ln);
            e[ln] = '\0';
            /* trim */
            char *s = e;
            while (*s == ' ' || *s == '\t') s++;
            size_t en = strlen(s);
            while (en > 0 && (s[en - 1] == ' ' || s[en - 1] == '\t')) s[--en] = '\0';
            if (s != e) memmove(e, s, en + 1);
            if (nexpr < 32)
            {
                exprs[nexpr++] = e;
            }
            else
            {
                free(e);
            }
            seg = q + 1;
        }
        if (q == sel_end)
        {
            break;
        }
        q++;
    }
    if (nexpr == 0)
    {
        return 0;
    }
    char **cols = (char **)calloc((size_t)nexpr, sizeof(char *));
    char **row = (char **)calloc((size_t)nexpr, sizeof(char *));
    if (cols == NULL || row == NULL)
    {
        free(cols);
        free(row);
        for (int i = 0; i < nexpr; i++) free(exprs[i]);
        res_set_err(res, "内存不足");
        return 1;
    }
    memset(res, 0, sizeof(*res));
    for (int i = 0; i < nexpr; i++)
    {
        char label[128];
        char *as = NULL;
        /* 找 AS 别名（大小写不敏感，简单空格边界） */
        for (char *t = exprs[i]; *t != '\0'; t++)
        {
            if ((t == exprs[i] || isspace((unsigned char)t[-1])) && ci_starts(t, "as ") )
            {
                as = t;
                break;
            }
        }
        if (as != NULL)
        {
            char *alias = as + 3;
            alias = (char *)skip_spaces(alias);
            snprintf(label, sizeof(label), "%s", alias);
            *as = '\0';
        }
        else
        {
            snprintf(label, sizeof(label), "%s", exprs[i]);
        }
        cols[i] = xstrdup(label);
        char val[256];
        eval_select_expr(c, exprs[i], val, sizeof(val));
        row[i] = xstrdup(val);
        free(exprs[i]);
        if (cols[i] == NULL || row[i] == NULL)
        {
            for (int j = 0; j <= i; j++)
            {
                free(cols[j]);
                free(row[j]);
            }
            free(cols);
            free(row);
            res_set_err(res, "内存不足");
            return 1;
        }
    }
    res->cols = cols;
    res->ncols = nexpr;
    res->rows = (char ***)malloc(sizeof(char **));
    if (res->rows == NULL)
    {
        free(row);
        res_free(res);
        res_set_err(res, "内存不足");
        return 1;
    }
    res->rows[0] = row;
    res->nrows = 1;
    res->row_cap = 1;
    return 1;
}

static int handle_show_shim(const mconn_t *c, const char *sql, mres_t *res)
{
    (void)c;
    if (ci_starts(sql, "show variables") || ci_starts(sql, "show session variables") ||
        ci_starts(sql, "show global variables"))
    {
        static const char *cols[] = {"Variable_name", "Value"};
        static const char *rows[] = {
            "version," MYSQL_SERVER_VERSION,
            "version_comment,csdb",
            "lower_case_table_names,0",
            "character_set_server,utf8mb4",
            "collation_server,utf8mb4_general_ci",
            "sql_mode,",
            "autocommit,1",
            "transaction_isolation,READ-COMMITTED",
            "time_zone,SYSTEM",
            "system_time_zone,CST",
            "max_allowed_packet,67108864",
            "net_buffer_length,16384",
            "net_read_timeout,60",
            "net_write_timeout,60",
            "wait_timeout,28800",
            "interactive_timeout,28800",
            "have_ssl,DISABLED",
            "have_openssl,DISABLED",
            "performance_schema,0",
            "default_storage_engine,CSDB",
            "init_connect,",
            "license,GPL"
        };
        if (res_build_static(res, 2, cols, (int)(sizeof(rows) / sizeof(rows[0])), rows) != 0)
        {
            res_set_err(res, "内存不足");
        }
        return 1;
    }
    if (ci_starts(sql, "show collation"))
    {
        static const char *cols[] = {"Collation", "Charset", "Id", "Default", "Compiled", "Sortlen"};
        static const char *rows[] = {
            "utf8mb4_general_ci,utf8mb4,45,Yes,Yes,1",
            "utf8_general_ci,utf8,33,No,Yes,1",
            "latin1_swedish_ci,latin1,8,No,Yes,1"
        };
        if (res_build_static(res, 6, cols, 3, rows) != 0)
        {
            res_set_err(res, "内存不足");
        }
        return 1;
    }
    if (ci_starts(sql, "show warnings"))
    {
        static const char *cols[] = {"Level", "Code", "Message"};
        if (res_build_static(res, 3, cols, 0, NULL) != 0)
        {
            res_set_err(res, "内存不足");
        }
        return 1;
    }
    if (ci_starts(sql, "show status"))
    {
        static const char *cols[] = {"Variable_name", "Value"};
        static const char *rows[] = {
            "Uptime,0",
            "Threads_connected,1",
            "Threads_running,1"
        };
        if (res_build_static(res, 2, cols, 3, rows) != 0)
        {
            res_set_err(res, "内存不足");
        }
        return 1;
    }
    return 0;
}

/* Connector/J DatabaseMetaData.getTables() 会查询 INFORMATION_SCHEMA.TABLES；
 * 这里按 SHOW TABLES 的结果转成它期望的列，便于常见 ORM/元数据调用走通。 */
static int handle_info_schema_tables(mconn_t *c, const char *sql, mres_t *res)
{
    if (!ci_contains(sql, "information_schema") || !ci_contains(sql, "tables"))
    {
        return 0;
    }
    mres_t show;
    if (run_sql_json(c, "SHOW TABLES", &show) != 0 || show.is_err || show.ncols < 1)
    {
        res_free(&show);
        return 0; /* 交给原 SQL 引擎返回真实错误 */
    }
    static const char *col_names[] = {
        "TABLE_CAT", "TABLE_SCHEM", "TABLE_NAME", "TABLE_TYPE", "REMARKS",
        "TYPE_CAT", "TYPE_SCHEM", "TYPE_NAME", "SELF_REFERENCING_COL_NAME", "REF_GENERATION"
    };
    memset(res, 0, sizeof(*res));
    res->ncols = 10;
    res->cols = (char **)calloc(10, sizeof(char *));
    if (res->cols == NULL)
    {
        res_free(&show);
        res_set_err(res, "内存不足");
        return 1;
    }
    for (int i = 0; i < 10; i++)
    {
        res->cols[i] = xstrdup(col_names[i]);
        if (res->cols[i] == NULL)
        {
            res_free(&show);
            res_free(res);
            res_set_err(res, "内存不足");
            return 1;
        }
    }
    for (int r = 0; r < show.nrows; r++)
    {
        char **row = (char **)calloc(10, sizeof(char *));
        if (row == NULL)
        {
            res_free(&show);
            res_free(res);
            res_set_err(res, "内存不足");
            return 1;
        }
        for (int i = 0; i < 10; i++)
        {
            const char *v = "";
            if (i == 0) v = c->db_name;
            else if (i == 2) v = show.rows[r][0] != NULL ? show.rows[r][0] : "";
            else if (i == 3) v = "TABLE";
            row[i] = xstrdup(v);
            if (row[i] == NULL)
            {
                for (int k = 0; k < i; k++) free(row[k]);
                free(row);
                res_free(&show);
                res_free(res);
                res_set_err(res, "内存不足");
                return 1;
            }
        }
        if (res_add_row(res, row) != 0)
        {
            for (int k = 0; k < 10; k++) free(row[k]);
            free(row);
            res_free(&show);
            res_free(res);
            res_set_err(res, "内存不足");
            return 1;
        }
    }
    res_free(&show);
    return 1;
}

/* ---------- SET / 事务 / USE ---------- */
static int parse_use_db_name(const char *sql, char *out, size_t cap)
{
    const char *p = skip_spaces(sql);
    if (!ci_starts(p, "use"))
    {
        return -1;
    }
    p += 3;
    if (*p != '\0' && !isspace((unsigned char)*p))
    {
        return -1;
    }
    p = skip_spaces(p);
    size_t n = 0;
    if (*p == '`')
    {
        p++;
        while (*p != '\0' && *p != '`' && n + 1 < cap)
        {
            out[n++] = *p++;
        }
    }
    else
    {
        while (*p != '\0' && !isspace((unsigned char)*p) && *p != ';' && n + 1 < cap)
        {
            out[n++] = *p++;
        }
    }
    out[n] = '\0';
    return n > 0 ? 0 : -1;
}

static int handle_set(mconn_t *c, const char *sql)
{
    if (ci_contains(sql, "autocommit"))
    {
        const char *p = NULL;
        for (const char *q = sql; *q != '\0'; q++)
        {
            if (ci_starts(q, "autocommit"))
            {
                p = q + 10;
                break;
            }
        }
        if (p != NULL)
        {
            p = skip_spaces(p);
            if (*p == '=') p++;
            p = skip_spaces(p);
            int val = -1;
            if (*p == '0' || ci_starts(p, "off")) val = 0;
            else if (*p == '1' || ci_starts(p, "on")) val = 1;
            if (val >= 0 && val != c->auto_commit)
            {
                if (val == 1 && c->in_trans)
                {
                    mres_t cr;
                    if (run_sql_json(c, "COMMIT", &cr) == 0 && !cr.is_err)
                    {
                        c->in_trans = 0;
                    }
                    else
                    {
                        char em[512];
                        snprintf(em, sizeof(em), "%s", cr.err[0] ? cr.err : "提交失败");
                        res_free(&cr);
                        return send_err(c, 1064, em);
                    }
                    res_free(&cr);
                }
                c->auto_commit = val;
            }
        }
    }
    return send_ok(c, 0, 0);
}

static int handle_commit_rollback(mconn_t *c, const char *word)
{
    if (strcmp(word, "COMMIT") == 0)
    {
        if (!c->in_trans)
        {
            return send_ok(c, 0, 0);
        }
        mres_t r;
        int rc = run_sql_json(c, "COMMIT", &r);
        if (rc == 0 && !r.is_err)
        {
            c->in_trans = 0;
            res_free(&r);
            return send_ok(c, 0, 0);
        }
        char em[512];
        snprintf(em, sizeof(em), "%s", r.err[0] ? r.err : "COMMIT 失败");
        res_free(&r);
        return send_err(c, 1064, em);
    }
    if (strcmp(word, "ROLLBACK") == 0)
    {
        if (!c->in_trans)
        {
            return send_ok(c, 0, 0);
        }
        mres_t r;
        int rc = run_sql_json(c, "ROLLBACK", &r);
        c->in_trans = 0;
        if (rc == 0 && !r.is_err)
        {
            res_free(&r);
            return send_ok(c, 0, 0);
        }
        char em[512];
        snprintf(em, sizeof(em), "%s", r.err[0] ? r.err : "ROLLBACK 失败");
        res_free(&r);
        return send_err(c, 1064, em);
    }
    return send_err(c, 1064, "未知事务命令");
}

/* ---------- COM_QUERY 主流程 ---------- */
/* 顶层分号拆分多语句（尊重引号/反引号/注释，跳过空段） */
static int handle_com_query_single(mconn_t *c, const char *raw_sql, size_t len);

static int split_sql_statements(const char *sql, char ***out_segs, int *out_n)
{
    char **segs = NULL;
    int n = 0, cap = 0;
    const char *p = sql;
    const char *seg = sql;
    int quote = 0;
    size_t len = strlen(sql);
    (void)len;
    for (;;)
    {
        char ch = *p;
        if (quote != 0)
        {
            if (ch == '\0')
            {
                break;
            }
            if (ch == '\\' && quote != '`' && p[1] != '\0')
            {
                p += 2;
                continue;
            }
            if (ch == quote)
            {
                if (p[1] == quote)
                {
                    p += 2;
                    continue;
                }
                quote = 0;
            }
            p++;
            continue;
        }
        if (ch == '\'' || ch == '"' || ch == '`')
        {
            quote = ch;
            p++;
            continue;
        }
        if (ch == '-' && p[1] == '-' && (p[2] == ' ' || p[2] == '\t' || p[2] == '\r' || p[2] == '\n'))
        {
            const char *e = strchr(p + 2, '\n');
            p = (e != NULL) ? e + 1 : p + strlen(p);
            continue;
        }
        if (ch == '#')
        {
            const char *e = strchr(p + 1, '\n');
            p = (e != NULL) ? e + 1 : p + strlen(p);
            continue;
        }
        if (ch == '/' && p[1] == '*')
        {
            const char *e = strstr(p + 2, "*/");
            p = (e != NULL) ? e + 2 : p + strlen(p);
            continue;
        }
        if (ch == ';' || ch == '\0')
        {
            const char *s = seg;
            const char *e = p;
            while (s < e && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) s++;
            while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) e--;
            if (e > s)
            {
                size_t sl = (size_t)(e - s);
                char *piece = (char *)malloc(sl + 1);
                if (piece == NULL)
                {
                    for (int i = 0; i < n; i++) free(segs[i]);
                    free(segs);
                    return -1;
                }
                memcpy(piece, s, sl);
                piece[sl] = '\0';
                if (n >= cap)
                {
                    int ncap = cap == 0 ? 4 : cap * 2;
                    char **g = (char **)realloc(segs, (size_t)ncap * sizeof(char *));
                    if (g == NULL)
                    {
                        free(piece);
                        for (int i = 0; i < n; i++) free(segs[i]);
                        free(segs);
                        return -1;
                    }
                    segs = g;
                    cap = ncap;
                }
                segs[n++] = piece;
            }
            if (ch == '\0') break;
            p++;
            seg = p;
            continue;
        }
        p++;
    }
    *out_segs = segs;
    *out_n = n;
    return 0;
}

static int handle_com_query(mconn_t *c, const char *raw_sql, size_t len)
{
    char *copy = (char *)malloc(len + 1);
    if (copy == NULL) return send_err_sql(c, "内存不足");
    memcpy(copy, raw_sql, len);
    copy[len] = '\0';
    char **segs = NULL;
    int n = 0;
    if (split_sql_statements(copy, &segs, &n) != 0)
    {
        free(copy);
        return send_err_sql(c, "内存不足");
    }
    if (n == 0)
    {
        free(segs);
        free(copy);
        return send_ok(c, 0, 0);
    }
    if (n > 1 && !c->multi_enabled)
    {
        for (int i = 0; i < n; i++) free(segs[i]);
        free(segs);
        free(copy);
        return send_err_sql(c, "不支持多语句：请在连接 URL 开启 allowMultiQueries=true（CLIENT_MULTI_STATEMENTS）");
    }
    int rc = 0;
    for (int i = 0; i < n; i++)
    {
        c->more_results = (i < n - 1) ? 1 : 0;
        c->last_was_err = 0;
        rc = handle_com_query_single(c, segs[i], strlen(segs[i]));
        int waserr = c->last_was_err;
        if (rc != 0 || waserr)
        {
            c->more_results = 0;
            break;
        }
    }
    c->more_results = 0;
    for (int i = 0; i < n; i++) free(segs[i]);
    free(segs);
    free(copy);
    return rc;
}

static int handle_com_query_single(mconn_t *c, const char *raw_sql, size_t len)
{
    char *sql = normalize_sql(raw_sql, len);
    if (sql == NULL)
    {
        return send_err(c, 1064, "内存不足");
    }
    if (mysql_debug_enabled())
    {
        fprintf(stderr, "[mysql:%u] %s\n", c->conn_id, sql);
    }
    if (sql[0] == '\0')
    {
        free(sql);
        return send_ok(c, 0, 0);
    }
    char word[32];
    first_word(sql, word, sizeof(word));

    if (strcmp(word, "SET") == 0)
    {
        int rc = handle_set(c, sql);
        free(sql);
        return rc;
    }
    if (strcmp(word, "COMMIT") == 0 || strcmp(word, "ROLLBACK") == 0)
    {
        /* ROLLBACK TO SAVEPOINT / ROLLBACK WORK 等交给引擎 */
        if (strcmp(word, "ROLLBACK") == 0 && ci_contains(sql, "savepoint"))
        {
            mres_t r;
            run_sql_json(c, sql, &r);
            free(sql);
            int rc = send_res(c, &r);
            res_free(&r);
            return rc;
        }
        int rc = handle_commit_rollback(c, word);
        free(sql);
        return rc;
    }
    if (strcmp(word, "SAVEPOINT") == 0 || strcmp(word, "RELEASE") == 0)
    {
        mres_t r;
        run_sql_json(c, sql, &r);
        free(sql);
        int rc = send_res(c, &r);
        res_free(&r);
        return rc;
    }
    if (strcmp(word, "BEGIN") == 0 || (strcmp(word, "START") == 0 && ci_contains(sql, "transaction")))
    {
        mres_t r;
        int rc = run_sql_json(c, "BEGIN", &r);
        if (rc == 0 && !r.is_err)
        {
            c->in_trans = 1;
            res_free(&r);
            free(sql);
            return send_ok(c, 0, 0);
        }
        char em[512];
        snprintf(em, sizeof(em), "%s", r.err[0] ? r.err : "开启事务失败");
        res_free(&r);
        free(sql);
        return send_err(c, 1064, em);
    }
    if (strcmp(word, "SELECT") == 0)
    {
        mres_t r;
        if (handle_info_schema_tables(c, sql, &r))
        {
            free(sql);
            int rc = send_res(c, &r);
            res_free(&r);
            return rc;
        }
        if (handle_select_shim(c, sql, &r))
        {
            free(sql);
            int rc = send_res(c, &r);
            res_free(&r);
            return rc;
        }
    }
    if (strcmp(word, "SHOW") == 0)
    {
        mres_t r;
        if (handle_show_shim(c, sql, &r))
        {
            free(sql);
            int rc = send_res(c, &r);
            res_free(&r);
            return rc;
        }
    }

    /* 自动提交关闭时：DML 首次执行前懒开启事务 */
    if (!c->auto_commit && !c->in_trans && is_dml_word(word))
    {
        mres_t br;
        int brc = run_sql_json(c, "BEGIN", &br);
        if (brc != 0 || br.is_err)
        {
            char em[512];
            snprintf(em, sizeof(em), "%s", br.err[0] ? br.err : "开启事务失败");
            res_free(&br);
            free(sql);
            return send_err(c, 1064, em);
        }
        res_free(&br);
        c->in_trans = 1;
    }

    mres_t r;
    run_sql_json(c, sql, &r);
    if (r.is_err && c->in_trans && (strstr(r.err, "事务已回滚") != NULL || strstr(r.err, "已回滚") != NULL))
    {
        c->in_trans = 0;
    }
    if (!r.is_err)
    {
        if (strcmp(word, "USE") == 0)
        {
            char db[64];
            if (parse_use_db_name(sql, db, sizeof(db)) == 0)
            {
                snprintf(c->db_name, sizeof(c->db_name), "%s", db);
            }
        }
    }
    free(sql);
    int rc = send_res(c, &r);
    res_free(&r);
    return rc;
}

/* ---------- Prepared Statement / 二进制协议 ---------- */
#define MYSQL_MAX_PARAMS 128
static uint64_t read_lenenc_int(const unsigned char *p, size_t len, size_t *consumed);

struct mstmt_s
{
    uint32_t id;
    char *sql;
    int nparams;
    int ncols;
    mcol_t *cols;
    int param_types[MYSQL_MAX_PARAMS];
    int param_unsigned[MYSQL_MAX_PARAMS];
    int have_param_types;
    unsigned char *long_data[MYSQL_MAX_PARAMS];
    size_t long_len[MYSQL_MAX_PARAMS];
    size_t long_cap[MYSQL_MAX_PARAMS];
    int long_set[MYSQL_MAX_PARAMS];
    mres_t cursor;
    int cursor_active;
    int cursor_pos;
};

static void mstmt_free(mstmt_t *s)
{
    if (s == NULL) return;
    free(s->sql);
    if (s->cols != NULL)
    {
        for (int i = 0; i < s->ncols; i++)
        {
            free(s->cols[i].name);
            free(s->cols[i].org_name);
            free(s->cols[i].table);
        }
        free(s->cols);
    }
    for (int i = 0; i < MYSQL_MAX_PARAMS; i++)
    {
        free(s->long_data[i]);
    }
    res_free(&s->cursor);
    free(s);
}

static mstmt_t *stmt_find(mconn_t *c, uint32_t id)
{
    for (int i = 0; i < MYSQL_MAX_STMTS; i++)
    {
        if (c->stmts[i] != NULL && c->stmts[i]->id == id)
        {
            return c->stmts[i];
        }
    }
    return NULL;
}

static int stmt_add(mconn_t *c, mstmt_t *s)
{
    for (int i = 0; i < MYSQL_MAX_STMTS; i++)
    {
        if (c->stmts[i] == NULL)
        {
            c->stmts[i] = s;
            return 0;
        }
    }
    return -1;
}

static void stmt_remove(mconn_t *c, uint32_t id)
{
    for (int i = 0; i < MYSQL_MAX_STMTS; i++)
    {
        if (c->stmts[i] != NULL && c->stmts[i]->id == id)
        {
            mstmt_free(c->stmts[i]);
            c->stmts[i] = NULL;
            return;
        }
    }
}

static void conn_free_stmts(mconn_t *c)
{
    for (int i = 0; i < MYSQL_MAX_STMTS; i++)
    {
        if (c->stmts[i] != NULL)
        {
            mstmt_free(c->stmts[i]);
            c->stmts[i] = NULL;
        }
    }
}

static int count_placeholders(const char *sql)
{
    int n = 0;
    const char *p = sql;
    int quote = 0;
    while (*p != '\0')
    {
        char ch = *p;
        if (quote != 0)
        {
            if (ch == '\\' && quote != '`' && p[1] != '\0') { p += 2; continue; }
            if (ch == quote)
            {
                if (p[1] == quote) { p += 2; continue; }
                quote = 0;
            }
            p++;
            continue;
        }
        if (ch == '\'' || ch == '"' || ch == '`') { quote = ch; p++; continue; }
        if (ch == '-' && p[1] == '-' && (p[2] == ' ' || p[2] == '\t' || p[2] == '\r' || p[2] == '\n'))
        {
            const char *e = strchr(p + 2, '\n');
            p = (e != NULL) ? e + 1 : p + strlen(p);
            continue;
        }
        if (ch == '#')
        {
            const char *e = strchr(p + 1, '\n');
            p = (e != NULL) ? e + 1 : p + strlen(p);
            continue;
        }
        if (ch == '/' && p[1] == '*')
        {
            const char *e = strstr(p + 2, "*/");
            p = (e != NULL) ? e + 2 : p + strlen(p);
            continue;
        }
        if (ch == '?') n++;
        p++;
    }
    return n;
}

static int substitute_params(const char *sql, char **vals, int nparams, char **out)
{
    mbuf_t b;
    memset(&b, 0, sizeof(b));
    const char *p = sql;
    int quote = 0;
    int idx = 0;
    while (*p != '\0')
    {
        char ch = *p;
        if (quote != 0)
        {
            if (ch == '\\' && quote != '`' && p[1] != '\0')
            {
                mb_put(&b, p, 2);
                p += 2;
                continue;
            }
            if (ch == quote)
            {
                if (p[1] == quote)
                {
                    mb_put(&b, p, 2);
                    p += 2;
                    continue;
                }
                quote = 0;
            }
            mb_put(&b, p, 1);
            p++;
            continue;
        }
        if (ch == '\'' || ch == '"' || ch == '`')
        {
            quote = ch;
            mb_put(&b, p, 1);
            p++;
            continue;
        }
        if (ch == '-' && p[1] == '-' && (p[2] == ' ' || p[2] == '\t' || p[2] == '\r' || p[2] == '\n'))
        {
            const char *e = strchr(p + 2, '\n');
            if (e == NULL) e = p + strlen(p);
            mb_put(&b, p, (size_t)(e - p));
            p = e;
            continue;
        }
        if (ch == '#')
        {
            const char *e = strchr(p + 1, '\n');
            if (e == NULL) e = p + strlen(p);
            mb_put(&b, p, (size_t)(e - p));
            p = e;
            continue;
        }
        if (ch == '/' && p[1] == '*')
        {
            const char *e = strstr(p + 2, "*/");
            e = (e != NULL) ? e + 2 : p + strlen(p);
            mb_put(&b, p, (size_t)(e - p));
            p = e;
            continue;
        }
        if (ch == '?')
        {
            if (idx >= nparams)
            {
                free(b.p);
                return -1;
            }
            mb_put(&b, vals[idx], strlen(vals[idx]));
            idx++;
            p++;
            continue;
        }
        mb_put(&b, p, 1);
        p++;
    }
    if (idx != nparams)
    {
        free(b.p);
        return -1;
    }
    mb_u8(&b, 0);
    *out = (char *)b.p;
    return 0;
}

static int stmt_copy_meta(mstmt_t *s, mres_t *r)
{
    s->ncols = r->ncols;
    if (s->ncols <= 0)
    {
        s->cols = NULL;
        return 0;
    }
    s->cols = (mcol_t *)calloc((size_t)s->ncols, sizeof(mcol_t));
    if (s->cols == NULL) return -1;
    for (int i = 0; i < s->ncols; i++)
    {
        mcol_t *m = &s->cols[i];
        if (r->meta != NULL)
        {
            *m = r->meta[i];
            m->name = xstrdup(r->meta[i].name != NULL ? r->meta[i].name : r->cols[i]);
            m->org_name = xstrdup(r->meta[i].org_name != NULL ? r->meta[i].org_name : m->name);
            m->table = (r->meta[i].table != NULL) ? xstrdup(r->meta[i].table) : xstrdup("");
        }
        else
        {
            m->name = xstrdup(r->cols[i]);
            m->org_name = xstrdup(r->cols[i]);
            m->table = xstrdup("");
            m->type = infer_col_type(r, i);
            m->nullable = 1;
            m->length = 255;
            m->charset = (m->type == MYSQL_TYPE_VAR_STRING) ? MYSQL_CHARSET_UTF8MB4 : MYSQL_CHARSET_BINARY;
        }
        if (m->name == NULL || m->org_name == NULL || m->table == NULL) return -1;
    }
    return 0;
}

static int stmt_prepare_meta(mconn_t *c, const char *sql, mstmt_t *s, char *err, size_t errcap)
{
    char word[32];
    first_word(sql, word, sizeof(word));
    mres_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    if (strcmp(word, "SELECT") == 0)
    {
        if (handle_info_schema_tables(c, sql, &tmp) || handle_select_shim(c, sql, &tmp))
        {
            int rc = stmt_copy_meta(s, &tmp);
            res_free(&tmp);
            return rc;
        }
    }
    else if (strcmp(word, "SHOW") == 0)
    {
        if (handle_show_shim(c, sql, &tmp))
        {
            int rc = stmt_copy_meta(s, &tmp);
            res_free(&tmp);
            return rc;
        }
    }
    char *json = NULL;
    for (int attempt = 0; attempt < 2; attempt++)
    {
        char *desc_sql = NULL;
        const char *use_sql = sql;
        if (s->nparams > 0)
        {
            char *dummy[MYSQL_MAX_PARAMS];
            for (int i = 0; i < s->nparams; i++) dummy[i] = (attempt == 0) ? "0" : "''";
            if (substitute_params(sql, dummy, s->nparams, &desc_sql) == 0)
            {
                use_sql = desc_sql;
            }
        }
        json = sql_describe_ex(c->db_path, c->is_dir, use_sql, c->session_id);
        free(desc_sql);
        mres_t dr0;
        memset(&dr0, 0, sizeof(dr0));
        int prc0 = parse_sql_json(json, &dr0);
        int ok0 = (prc0 == 0 && !dr0.is_err);
        res_free(&dr0);
        if (ok0)
        {
            break;
        }
        if (s->nparams == 0 || attempt == 1)
        {
            break;
        }
        free(json);
        json = NULL;
    }
    mres_t dr;
    memset(&dr, 0, sizeof(dr));
    int prc = parse_sql_json(json, &dr);
    free(json);
    if (prc != 0 || dr.is_err)
    {
        snprintf(err, errcap, "%s", dr.err[0] ? dr.err : "SQL 解析失败");
        res_free(&dr);
        if (strcmp(word, "SET") == 0)
        {
            s->ncols = 0;
            return 0;
        }
        return -1;
    }
    int rc = stmt_copy_meta(s, &dr);
    res_free(&dr);
    return rc;
}

static int send_prepare_ok(mconn_t *c, mstmt_t *s)
{
    mbuf_t b;
    memset(&b, 0, sizeof(b));
    mb_u8(&b, 0x00);
    mb_u32(&b, s->id);
    mb_u16(&b, (unsigned int)s->ncols);
    mb_u16(&b, (unsigned int)s->nparams);
    mb_u8(&b, 0);
    mb_u16(&b, 0);
    if (send_buf_packet(c, &b) != 0) return -1;
    if (s->nparams > 0)
    {
        for (int i = 0; i < s->nparams; i++)
        {
            mcol_t pm;
            memset(&pm, 0, sizeof(pm));
            pm.name = "?";
            pm.org_name = "?";
            pm.table = "";
            pm.type = MYSQL_TYPE_VAR_STRING;
            pm.nullable = 1;
            pm.length = 255;
            pm.charset = MYSQL_CHARSET_UTF8MB4;
            if (send_column_def(c, &pm, "?") != 0) return -1;
        }
        if ((c->client_caps & CLIENT_DEPRECATE_EOF) == 0)
        {
            if (send_eof_base(c) != 0) return -1;
        }
    }
    if (s->ncols > 0)
    {
        for (int i = 0; i < s->ncols; i++)
        {
            if (send_column_def(c, &s->cols[i], s->cols[i].name) != 0) return -1;
        }
        if ((c->client_caps & CLIENT_DEPRECATE_EOF) == 0)
        {
            if (send_eof_base(c) != 0) return -1;
        }
    }
    return 0;
}

static int handle_com_stmt_prepare(mconn_t *c, const unsigned char *payload, size_t plen)
{
    char *sql = normalize_sql((const char *)(payload + 1), plen - 1);
    if (sql == NULL) return send_err_sql(c, "内存不足");
    if (sql[0] == '\0')
    {
        free(sql);
        return send_err_state(c, 1065, "42000", "Query was empty");
    }
    int nparams = count_placeholders(sql);
    if (nparams > MYSQL_MAX_PARAMS)
    {
        free(sql);
        return send_err_state(c, 1390, "HY000", "Too many placeholders");
    }
    mstmt_t *s = (mstmt_t *)calloc(1, sizeof(mstmt_t));
    if (s == NULL) { free(sql); return send_err_sql(c, "内存不足"); }
    s->sql = sql;
    s->nparams = nparams;
    s->id = ++c->next_stmt_id;
    if (s->id == 0) s->id = ++c->next_stmt_id;
    char perr[512];
    perr[0] = '\0';
    if (stmt_prepare_meta(c, sql, s, perr, sizeof(perr)) != 0)
    {
        mstmt_free(s);
        return send_err_sql(c, perr[0] ? perr : "预处理失败");
    }
    if (stmt_add(c, s) != 0)
    {
        mstmt_free(s);
        return send_err_state(c, 1461, "42000", "Too many prepared statements");
    }
    return send_prepare_ok(c, s);
}

static void append_sql_literal(mbuf_t *b, const char *s, size_t n)
{
    mb_u8(b, '\'');
    for (size_t i = 0; i < n; i++)
    {
        unsigned char ch = (unsigned char)s[i];
        if (ch == '\'')
        {
            mb_put(b, "''", 2);
        }
        else if (ch == '\\')
        {
            mb_put(b, "\\\\", 2);
        }
        else
        {
            mb_u8(b, ch);
        }
    }
    mb_u8(b, '\'');
}

static int decode_param_literal(const unsigned char *pkt, size_t plen, size_t *pos,
                                int type, int uns, mbuf_t *out, char *err, size_t errcap)
{
    char num[64];
    int sgn = uns ? 0 : 1;
    (void)sgn;
    if (type == MYSQL_TYPE_NULL)
    {
        mb_put(out, "NULL", 4);
        return 0;
    }
    if (type == MYSQL_TYPE_TINY || type == MYSQL_TYPE_SHORT || type == MYSQL_TYPE_YEAR ||
        type == MYSQL_TYPE_LONG || type == MYSQL_TYPE_INT24 || type == MYSQL_TYPE_LONGLONG)
    {
        int sz = 8;
        if (type == MYSQL_TYPE_TINY) sz = 1;
        else if (type == MYSQL_TYPE_SHORT || type == MYSQL_TYPE_YEAR) sz = 2;
        else if (type == MYSQL_TYPE_LONG || type == MYSQL_TYPE_INT24) sz = 4;
        if (*pos + (size_t)sz > plen)
        {
            snprintf(err, errcap, "预处理参数数据不完整");
            return -1;
        }
        uint64_t u = 0;
        for (int i = 0; i < sz; i++)
        {
            u |= (uint64_t)pkt[*pos + (size_t)i] << (8 * i);
        }
        *pos += (size_t)sz;
        if (uns)
        {
            snprintf(num, sizeof(num), "%llu", (unsigned long long)u);
        }
        else
        {
            int64_t sv = 0;
            if (sz == 1) sv = (int8_t)u;
            else if (sz == 2) sv = (int16_t)u;
            else if (sz == 4) sv = (int32_t)u;
            else sv = (int64_t)u;
            snprintf(num, sizeof(num), "%lld", (long long)sv);
        }
        mb_put(out, num, strlen(num));
        return 0;
    }
    if (type == MYSQL_TYPE_FLOAT || type == MYSQL_TYPE_DOUBLE)
    {
        int sz = (type == MYSQL_TYPE_FLOAT) ? 4 : 8;
        if (*pos + (size_t)sz > plen)
        {
            snprintf(err, errcap, "预处理参数数据不完整");
            return -1;
        }
        if (type == MYSQL_TYPE_FLOAT)
        {
            float f;
            memcpy(&f, pkt + *pos, 4);
            snprintf(num, sizeof(num), "%.9g", (double)f);
        }
        else
        {
            double d;
            memcpy(&d, pkt + *pos, 8);
            snprintf(num, sizeof(num), "%.17g", d);
        }
        *pos += (size_t)sz;
        mb_put(out, num, strlen(num));
        return 0;
    }
    if (type == MYSQL_TYPE_DATE || type == MYSQL_TYPE_DATETIME || type == MYSQL_TYPE_TIMESTAMP ||
        type == MYSQL_TYPE_TIME)
    {
        if (*pos >= plen)
        {
            snprintf(err, errcap, "预处理参数数据不完整");
            return -1;
        }
        size_t dl = pkt[(*pos)++];
        if (*pos + dl > plen)
        {
            snprintf(err, errcap, "预处理参数数据不完整");
            return -1;
        }
        const unsigned char *d = pkt + *pos;
        *pos += dl;
        if (dl == 0)
        {
            mb_put(out, "'0000-00-00'", 12);
            return 0;
        }
        if (type == MYSQL_TYPE_TIME)
        {
            int neg = (dl >= 8) ? d[0] : 0;
            uint32_t days = (dl >= 8) ? ((uint32_t)d[1] | ((uint32_t)d[2] << 8) |
                                         ((uint32_t)d[3] << 16) | ((uint32_t)d[4] << 24)) : 0;
            int hh = (dl >= 8) ? d[5] : 0;
            int mm = (dl >= 8) ? d[6] : 0;
            int ss = (dl >= 8) ? d[7] : 0;
            snprintf(num, sizeof(num), "'%s%02u:%02d:%02d'", neg ? "-" : "",
                     (unsigned)(days * 24 + (uint32_t)hh), mm, ss);
            mb_put(out, num, strlen(num));
            return 0;
        }
        int y = (dl >= 4) ? (d[0] | (d[1] << 8)) : 0;
        int mo = (dl >= 4) ? d[2] : 0;
        int dd = (dl >= 4) ? d[3] : 0;
        if (dl >= 7)
        {
            int hh = d[4], mm = d[5], ss = d[6];
            snprintf(num, sizeof(num), "'%04d-%02d-%02d %02d:%02d:%02d'", y, mo, dd, hh, mm, ss);
        }
        else
        {
            snprintf(num, sizeof(num), "'%04d-%02d-%02d'", y, mo, dd);
        }
        mb_put(out, num, strlen(num));
        return 0;
    }
    /* 字符串 / decimal / blob / json：lenenc 长度 + 字节 */
    size_t used = 0;
    uint64_t slen = read_lenenc_int(pkt + *pos, plen - *pos, &used);
    if (used == 0 && *pos < plen)
    {
        /* 0xfb 为 NULL 标记 */
        if (pkt[*pos] == 0xfb) { mb_put(out, "NULL", 4); (*pos)++; return 0; }
    }
    *pos += used;
    if (*pos + slen > plen)
    {
        snprintf(err, errcap, "预处理参数数据不完整");
        return -1;
    }
    if (type == MYSQL_TYPE_DECIMAL || type == MYSQL_TYPE_NEWDECIMAL)
    {
        /* 十进制直接作为数值字面量，不加引号 */
        for (size_t i = 0; i < (size_t)slen; i++) mb_u8(out, pkt[*pos + i]);
    }
    else
    {
        append_sql_literal(out, (const char *)(pkt + *pos), (size_t)slen);
    }
    *pos += (size_t)slen;
    return 0;
}

static int bind_stmt_params(mconn_t *c, mstmt_t *s, const unsigned char *pkt, size_t plen,
                            int *out_flags, char **out_sql)
{
    (void)c;
    if (plen < 10)
    {
        return -1;
    }
    int flags = pkt[5];
    if (out_flags != NULL) *out_flags = flags;
    size_t pos = 10;
    unsigned char bitmap[32];
    int bmlen = (s->nparams + 7) / 8;
    if (bmlen > (int)sizeof(bitmap)) return -1;
    if (pos + (size_t)bmlen + 1 > plen) return -1;
    memcpy(bitmap, pkt + pos, (size_t)bmlen);
    pos += (size_t)bmlen;
    int new_bound = pkt[pos++];
    if (new_bound)
    {
        if (s->nparams > 0)
        {
            if (pos + (size_t)s->nparams * 2 > plen) return -1;
            for (int i = 0; i < s->nparams; i++)
            {
                s->param_types[i] = pkt[pos];
                s->param_unsigned[i] = (pkt[pos + 1] & 0x80) ? 1 : 0;
                pos += 2;
            }
        }
        s->have_param_types = 1;
    }
    else if (!s->have_param_types && s->nparams > 0)
    {
        return -1;
    }
    char *vals[MYSQL_MAX_PARAMS];
    mbuf_t literals;
    memset(&literals, 0, sizeof(literals));
    memset(vals, 0, sizeof(vals));
    int rc = 0;
    for (int i = 0; i < s->nparams; i++)
    {
        int isnull = (bitmap[i / 8] & (1u << (i % 8))) ? 1 : 0;
        if (isnull)
        {
            vals[i] = xstrdup("NULL");
        }
        else if (s->long_set[i])
        {
            mbuf_t tmp;
            memset(&tmp, 0, sizeof(tmp));
            append_sql_literal(&tmp, (const char *)s->long_data[i], s->long_len[i]);
            mb_u8(&tmp, 0);
            vals[i] = (char *)tmp.p;
        }
        else
        {
            memset(&literals, 0, sizeof(literals));
            char derr[128];
            derr[0] = '\0';
            if (decode_param_literal(pkt, plen, &pos, s->param_types[i],
                                     s->param_unsigned[i], &literals, derr, sizeof(derr)) != 0)
            {
                free(literals.p);
                rc = -1;
                break;
            }
            mb_u8(&literals, 0);
            vals[i] = (char *)literals.p;
        }
        if (vals[i] == NULL) { rc = -1; break; }
    }
    if (rc == 0)
    {
        if (substitute_params(s->sql, vals, s->nparams, out_sql) != 0)
        {
            rc = -1;
        }
    }
    for (int i = 0; i < s->nparams; i++) free(vals[i]);
    return rc;
}

static int exec_stmt_sql(mconn_t *c, const char *sql, mres_t *r)
{
    memset(r, 0, sizeof(*r));
    char word[32];
    first_word(sql, word, sizeof(word));
    if (strcmp(word, "SELECT") == 0)
    {
        if (handle_info_schema_tables(c, sql, r)) return 0;
        if (handle_select_shim(c, sql, r)) return 0;
    }
    else if (strcmp(word, "SHOW") == 0)
    {
        if (handle_show_shim(c, sql, r)) return 0;
    }
    if (!c->auto_commit && !c->in_trans && is_dml_word(word))
    {
        mres_t br;
        int brc = run_sql_json(c, "BEGIN", &br);
        if (brc != 0 || br.is_err)
        {
            res_set_err(r, br.err[0] ? br.err : "开启事务失败");
            res_free(&br);
            return -1;
        }
        res_free(&br);
        c->in_trans = 1;
    }
    run_sql_json(c, sql, r);
    if (r->is_err && c->in_trans &&
        (strstr(r->err, "事务已回滚") != NULL || strstr(r->err, "已回滚") != NULL))
    {
        c->in_trans = 0;
    }
    if (!r->is_err && strcmp(word, "USE") == 0)
    {
        char db[64];
        if (parse_use_db_name(sql, db, sizeof(db)) == 0)
        {
            snprintf(c->db_name, sizeof(c->db_name), "%s", db);
        }
    }
    if (!r->is_err && r->insert_id != 0)
    {
        c->last_insert_id = r->insert_id;
    }
    return 0;
}

static int handle_com_stmt_execute(mconn_t *c, const unsigned char *payload, size_t plen)
{
    if (plen < 10) return send_err_state(c, 1064, "42000", "COM_STMT_EXECUTE 包过短");
    uint32_t id = (uint32_t)payload[1] | ((uint32_t)payload[2] << 8) |
                  ((uint32_t)payload[3] << 16) | ((uint32_t)payload[4] << 24);
    mstmt_t *s = stmt_find(c, id);
    if (s == NULL) return send_err_state(c, 1243, "HY000", "Unknown prepared statement handler");
    int flags = 0;
    char *sql = NULL;
    if (bind_stmt_params(c, s, payload, plen, &flags, &sql) != 0)
    {
        return send_err_state(c, 1210, "HY000", "预处理参数解析失败");
    }
    res_free(&s->cursor);
    s->cursor_active = 0;
    s->cursor_pos = 0;
    mres_t r;
    memset(&r, 0, sizeof(r));
    char word[32];
    first_word(sql, word, sizeof(word));
    if (strcmp(word, "SET") == 0)
    {
        int rc = handle_set(c, sql);
        free(sql);
        return rc;
    }
    if (strcmp(word, "COMMIT") == 0 || strcmp(word, "ROLLBACK") == 0)
    {
        if (strcmp(word, "ROLLBACK") == 0 && ci_contains(sql, "savepoint"))
        {
            run_sql_json(c, sql, &r);
            free(sql);
            int rc = send_res(c, &r);
            res_free(&r);
            return rc;
        }
        int rc = handle_commit_rollback(c, word);
        free(sql);
        return rc;
    }
    if (strcmp(word, "BEGIN") == 0 || (strcmp(word, "START") == 0 && ci_contains(sql, "transaction")))
    {
        int brc = run_sql_json(c, "BEGIN", &r);
        int rc;
        if (brc == 0 && !r.is_err)
        {
            c->in_trans = 1;
            rc = send_ok(c, 0, 0);
        }
        else
        {
            rc = send_err_sql(c, r.err[0] ? r.err : "开启事务失败");
        }
        res_free(&r);
        free(sql);
        return rc;
    }
    exec_stmt_sql(c, sql, &r);
    free(sql);
    if (r.is_err)
    {
        int rc = send_err_sql(c, r.err);
        res_free(&r);
        return rc;
    }
    int rc;
    if (r.ncols > 0)
    {
        if (flags & 0x01)
        {
            s->cursor = r;
            memset(&r, 0, sizeof(r));
            s->cursor_active = 1;
            s->cursor_pos = 0;
            if (send_result_header(c, &s->cursor) != 0)
            {
                res_free(&s->cursor);
                s->cursor_active = 0;
                return -1;
            }
            unsigned int st = base_status(c) | SERVER_STATUS_CURSOR_EXISTS;
            if (s->cursor.nrows == 0) st |= SERVER_STATUS_LAST_ROW_SENT;
            rc = ((c->client_caps & CLIENT_DEPRECATE_EOF) == 0)
                     ? send_eof_status(c, st)
                     : send_result_terminator(c, st);
        }
        else
        {
            rc = send_result_set_ex(c, &r, 1, 0, 0);
        }
    }
    else
    {
        rc = send_ok(c, (uint64_t)r.affected, (uint64_t)r.insert_id);
    }
    res_free(&r);
    return rc;
}

static int handle_com_stmt_fetch(mconn_t *c, const unsigned char *payload, size_t plen)
{
    if (plen < 9) return send_err_state(c, 1064, "42000", "COM_STMT_FETCH 包过短");
    uint32_t id = (uint32_t)payload[1] | ((uint32_t)payload[2] << 8) |
                  ((uint32_t)payload[3] << 16) | ((uint32_t)payload[4] << 24);
    uint32_t want = (uint32_t)payload[5] | ((uint32_t)payload[6] << 8) |
                    ((uint32_t)payload[7] << 16) | ((uint32_t)payload[8] << 24);
    mstmt_t *s = stmt_find(c, id);
    if (s == NULL) return send_err_state(c, 1243, "HY000", "Unknown prepared statement handler");
    if (!s->cursor_active)
    {
        return send_err_state(c, 1325, "24000", "Cursor is not open");
    }
    int remaining = s->cursor.nrows - s->cursor_pos;
    if (remaining < 0) remaining = 0;
    int take = (int)want;
    if (take <= 0 || take > remaining) take = remaining;
    if (send_rows_range(c, &s->cursor, s->cursor_pos, take, 1, NULL) != 0)
    {
        return -1;
    }
    s->cursor_pos += take;
    int done = (s->cursor_pos >= s->cursor.nrows);
    unsigned int st = base_status(c) | (done ? SERVER_STATUS_LAST_ROW_SENT : SERVER_STATUS_CURSOR_EXISTS);
    int rc = ((c->client_caps & CLIENT_DEPRECATE_EOF) == 0)
                 ? send_eof_status(c, st)
                 : send_result_terminator(c, st);
    if (done)
    {
        s->cursor_active = 0;
        res_free(&s->cursor);
        s->cursor_pos = 0;
    }
    return rc;
}

static int handle_com_stmt_close(mconn_t *c, const unsigned char *payload, size_t plen)
{
    if (plen < 5) return 0;
    uint32_t id = (uint32_t)payload[1] | ((uint32_t)payload[2] << 8) |
                  ((uint32_t)payload[3] << 16) | ((uint32_t)payload[4] << 24);
    stmt_remove(c, id);
    return 0;
}

static int handle_com_stmt_reset(mconn_t *c, const unsigned char *payload, size_t plen)
{
    if (plen < 5) return send_err_state(c, 1064, "42000", "COM_STMT_RESET 包过短");
    uint32_t id = (uint32_t)payload[1] | ((uint32_t)payload[2] << 8) |
                  ((uint32_t)payload[3] << 16) | ((uint32_t)payload[4] << 24);
    mstmt_t *s = stmt_find(c, id);
    if (s == NULL) return send_err_state(c, 1243, "HY000", "Unknown prepared statement handler");
    for (int i = 0; i < MYSQL_MAX_PARAMS; i++)
    {
        s->long_len[i] = 0;
        s->long_set[i] = 0;
    }
    res_free(&s->cursor);
    s->cursor_active = 0;
    s->cursor_pos = 0;
    return send_ok(c, 0, 0);
}

static int handle_com_stmt_send_long_data(mconn_t *c, const unsigned char *payload, size_t plen)
{
    if (plen < 7) return 0;
    uint32_t id = (uint32_t)payload[1] | ((uint32_t)payload[2] << 8) |
                  ((uint32_t)payload[3] << 16) | ((uint32_t)payload[4] << 24);
    int param = payload[5] | (payload[6] << 8);
    mstmt_t *s = stmt_find(c, id);
    if (s == NULL || param < 0 || param >= s->nparams) return 0;
    size_t dlen = plen - 7;
    const unsigned char *data = payload + 7;
    if (s->long_len[param] + dlen > s->long_cap[param])
    {
        size_t ncap = s->long_cap[param] == 0 ? 256 : s->long_cap[param] * 2;
        while (ncap < s->long_len[param] + dlen) ncap *= 2;
        unsigned char *g = (unsigned char *)realloc(s->long_data[param], ncap);
        if (g == NULL) return -1;
        s->long_data[param] = g;
        s->long_cap[param] = ncap;
    }
    if (dlen > 0)
    {
        memcpy(s->long_data[param] + s->long_len[param], data, dlen);
        s->long_len[param] += dlen;
    }
    s->long_set[param] = 1;
    return 0;
}

/* ---------- 握手 ---------- */
static void make_salt(unsigned char salt[20], uint32_t conn_id)
{
    unsigned int seed = (unsigned int)time(NULL) ^ (conn_id * 2654435761u) ^ 0x5a5a5a5au;
    for (int i = 0; i < 20; i++)
    {
        seed = seed * 1664525u + 1013904223u;
        unsigned char v = (unsigned char)((seed >> 16) & 0x7fu);
        salt[i] = (unsigned char)(v == 0 ? 1 : v);
    }
}

static int send_handshake(mconn_t *c)
{
    mbuf_t b;
    memset(&b, 0, sizeof(b));
    mb_u8(&b, 10);
    mb_cstr(&b, MYSQL_SERVER_VERSION);
    mb_u32(&b, c->conn_id);
    mb_put(&b, c->salt, 8);
    mb_u8(&b, 0);
    mb_u16(&b, SERVER_CAPS & 0xffffu);
    mb_u8(&b, MYSQL_CHARSET_UTF8MB4);
    mb_u16(&b, SERVER_STATUS_AUTOCOMMIT);
    mb_u16(&b, (SERVER_CAPS >> 16) & 0xffffu);
    mb_u8(&b, 21);
    unsigned char zeros[10];
    memset(zeros, 0, sizeof(zeros));
    mb_put(&b, zeros, sizeof(zeros));
    mb_put(&b, c->salt + 8, 12);
    mb_u8(&b, 0);
    mb_cstr(&b, MYSQL_AUTH_PLUGIN);
    return send_buf_packet(c, &b);
}

static uint64_t read_lenenc_int(const unsigned char *p, size_t len, size_t *consumed)
{
    if (len == 0)
    {
        *consumed = 0;
        return 0;
    }
    unsigned char c = p[0];
    if (c < 0xfb)
    {
        *consumed = 1;
        return c;
    }
    if (c == 0xfc && len >= 3)
    {
        *consumed = 3;
        return (uint64_t)p[1] | ((uint64_t)p[2] << 8);
    }
    if (c == 0xfd && len >= 4)
    {
        *consumed = 4;
        return (uint64_t)p[1] | ((uint64_t)p[2] << 8) | ((uint64_t)p[3] << 16);
    }
    if (c == 0xfe && len >= 9)
    {
        *consumed = 9;
        return (uint64_t)p[1] | ((uint64_t)p[2] << 8) | ((uint64_t)p[3] << 16) |
               ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 32) | ((uint64_t)p[6] << 40) |
               ((uint64_t)p[7] << 48) | ((uint64_t)p[8] << 56);
    }
    *consumed = 1;
    return 0;
}

static int do_handshake(mconn_t *c)
{
    make_salt(c->salt, c->conn_id);
    if (send_handshake(c) != 0)
    {
        return -1;
    }
    unsigned char *pkt = NULL;
    size_t plen = 0;
    uint32_t seq = 0;
    if (read_packet(c->fd, &seq, &pkt, &plen) != 0)
    {
        return -1;
    }
    c->seq = seq + 1;
    if (plen < 32)
    {
        free(pkt);
        return -1;
    }
    uint32_t caps = (uint32_t)pkt[0] | ((uint32_t)pkt[1] << 8) |
                    ((uint32_t)pkt[2] << 16) | ((uint32_t)pkt[3] << 24);
    c->client_caps = caps;
    c->multi_enabled = (caps & CLIENT_MULTI_STATEMENTS) ? 1 : 0;
    c->last_insert_id = 0;
    size_t p = 32;
    /* 跳过用户名 NUL */
    while (p < plen && pkt[p] != 0) p++;
    if (p < plen) p++;
    /* 跳过认证响应 */
    if ((caps & CLIENT_PLUGIN_AUTH_LENENC_CLIENT_DATA) != 0)
    {
        size_t used = 0;
        uint64_t alen = read_lenenc_int(pkt + p, plen - p, &used);
        p += used;
        if (p + alen > plen) alen = plen - p;
        p += (size_t)alen;
    }
    else if ((caps & CLIENT_SECURE_CONNECTION) != 0)
    {
        if (p < plen)
        {
            size_t alen = pkt[p++];
            if (p + alen > plen) alen = plen - p;
            p += alen;
        }
    }
    else
    {
        while (p < plen && pkt[p] != 0) p++;
        if (p < plen) p++;
    }
    char db[64];
    db[0] = '\0';
    if ((caps & CLIENT_CONNECT_WITH_DB) != 0 && p < plen)
    {
        size_t n = 0;
        while (p < plen && pkt[p] != 0 && n + 1 < sizeof(db))
        {
            db[n++] = (char)pkt[p++];
        }
        db[n] = '\0';
        if (p < plen && pkt[p] == 0) p++;
    }
    char plugin[64];
    plugin[0] = '\0';
    if ((caps & CLIENT_PLUGIN_AUTH) != 0 && p < plen)
    {
        size_t n = 0;
        while (p < plen && pkt[p] != 0 && n + 1 < sizeof(plugin))
        {
            plugin[n++] = (char)pkt[p++];
        }
        plugin[n] = '\0';
    }
    free(pkt);
    /* 若客户端尝试了别的认证插件，切回 mysql_native_password */
    if (plugin[0] != '\0' && strcmp(plugin, MYSQL_AUTH_PLUGIN) != 0)
    {
        mbuf_t sw;
        memset(&sw, 0, sizeof(sw));
        mb_u8(&sw, 0xfe);
        mb_cstr(&sw, MYSQL_AUTH_PLUGIN);
        mb_put(&sw, c->salt, 20);
        mb_u8(&sw, 0);
        if (send_buf_packet(c, &sw) != 0)
        {
            return -1;
        }
        unsigned char *pkt2 = NULL;
        size_t plen2 = 0;
        uint32_t seq2 = 0;
        if (read_packet(c->fd, &seq2, &pkt2, &plen2) != 0)
        {
            return -1;
        }
        c->seq = seq2 + 1;
        free(pkt2);
    }
    if (db[0] != '\0')
    {
        char use_sql[128];
        snprintf(use_sql, sizeof(use_sql), "USE %s", db);
        mres_t r;
        int rc = run_sql_json(c, use_sql, &r);
        if (rc != 0 || r.is_err)
        {
            char em[512];
            snprintf(em, sizeof(em), "%s", r.err[0] ? r.err : "数据库不存在");
            res_free(&r);
            send_err(c, 1049, em);
            return -1;
        }
        res_free(&r);
        snprintf(c->db_name, sizeof(c->db_name), "%s", db);
    }
    return send_ok(c, 0, 0);
}

/* ---------- 连接主循环 ---------- */
static int handle_init_db(mconn_t *c, const unsigned char *payload, size_t len)
{
    char db[64];
    size_t n = len - 1;
    if (n >= sizeof(db)) n = sizeof(db) - 1;
    memcpy(db, payload + 1, n);
    db[n] = '\0';
    char sql[128];
    snprintf(sql, sizeof(sql), "USE %s", db);
    mres_t r;
    int rc = run_sql_json(c, sql, &r);
    if (rc != 0 || r.is_err)
    {
        char em[512];
        snprintf(em, sizeof(em), "%s", r.err[0] ? r.err : "数据库不存在");
        res_free(&r);
        return send_err(c, 1049, em);
    }
    res_free(&r);
    snprintf(c->db_name, sizeof(c->db_name), "%s", db);
    return send_ok(c, 0, 0);
}

static void *mysql_conn_thread(void *arg)
{
    mconn_t *c = (mconn_t *)arg;
    c->auto_commit = 1;
    c->in_trans = 0;
    if (do_handshake(c) != 0)
    {
        /* do_handshake 里的 USE <db> 可能已经通过 session_get 占用了会话槽；
           握手失败直接返回会让该槽永远处于 used 状态，64 次失败后整个 MySQL 前端
           都会报“会话数已达上限”。这里和正常 done 路径一样先释放会话再关连接。 */
        sql_session_release(c->session_id);
        msock_close(c->fd);
        free(c);
        return NULL;
    }
    for (;;)
    {
        unsigned char *pkt = NULL;
        size_t plen = 0;
        uint32_t seq = 0;
        if (read_packet(c->fd, &seq, &pkt, &plen) != 0)
        {
            break;
        }
        if (plen == 0)
        {
            free(pkt);
            continue;
        }
        c->seq = seq + 1;
        unsigned char cmd = pkt[0];
        int rc = 0;
        switch (cmd)
        {
            case 0x01: /* COM_QUIT */
                free(pkt);
                goto done;
            case 0x02: /* COM_INIT_DB */
                rc = handle_init_db(c, pkt, plen);
                break;
            case 0x03: /* COM_QUERY */
                rc = handle_com_query(c, (const char *)(pkt + 1), plen - 1);
                break;
            case 0x0e: /* COM_PING */
                rc = send_ok(c, 0, 0);
                break;
            case 0x16: /* COM_STMT_PREPARE */
                rc = handle_com_stmt_prepare(c, pkt, plen);
                break;
            case 0x17: /* COM_STMT_EXECUTE */
                rc = handle_com_stmt_execute(c, pkt, plen);
                break;
            case 0x18: /* COM_STMT_SEND_LONG_DATA */
                rc = handle_com_stmt_send_long_data(c, pkt, plen);
                break;
            case 0x19: /* COM_STMT_CLOSE */
                rc = handle_com_stmt_close(c, pkt, plen);
                break;
            case 0x1a: /* COM_STMT_RESET */
                rc = handle_com_stmt_reset(c, pkt, plen);
                break;
            case 0x1b: /* COM_SET_OPTION */
                if (plen >= 3)
                {
                    int opt = pkt[1] | (pkt[2] << 8);
                    c->multi_enabled = (opt == 0) ? 1 : 0;
                }
                rc = send_eof_status(c, base_status(c));
                break;
            case 0x1c: /* COM_STMT_FETCH */
                rc = handle_com_stmt_fetch(c, pkt, plen);
                break;
            case 0x1f: /* COM_RESET_CONNECTION */
            {
                if (c->in_trans)
                {
                    mres_t rr;
                    run_sql_json(c, "ROLLBACK", &rr);
                    res_free(&rr);
                }
                conn_free_stmts(c);
                c->auto_commit = 1;
                c->in_trans = 0;
                c->last_insert_id = 0;
                c->more_results = 0;
                rc = send_ok(c, 0, 0);
                break;
            }
            default:
                rc = send_err_state(c, 1047, "08S01", "不支持的 MySQL 命令");
                break;
        }
        free(pkt);
        if (rc != 0)
        {
            break;
        }
        if (cmd == 0x03 || cmd == 0x02)
        {
            /* 连接继续复用 */
        }
    }
done:
    if (c->in_trans)
    {
        mres_t r;
        run_sql_json(c, "ROLLBACK", &r);
        res_free(&r);
        c->in_trans = 0;
    }
    conn_free_stmts(c);
    sql_session_release(c->session_id);
    msock_close(c->fd);
    free(c);
    return NULL;
}

static void *mysql_accept_thread(void *arg)
{
    (void)arg;
    for (;;)
    {
        struct sockaddr_in addr;
        socklen_t alen = sizeof(addr);
        msock_t fd = accept(g_msrv.listen_fd, (struct sockaddr *)&addr, &alen);
        if (fd == MSOCK_INVALID)
        {
            continue;
        }
        mconn_t *c = (mconn_t *)calloc(1, sizeof(mconn_t));
        if (c == NULL)
        {
            msock_close(fd);
            continue;
        }
        c->fd = fd;
        c->db_path = g_msrv.db_path;
        c->is_dir = g_msrv.is_dir;
        c->mysql_port = g_msrv.port;
        pthread_mutex_lock(&g_conn_mu);
        c->conn_id = ++g_conn_seq;
        pthread_mutex_unlock(&g_conn_mu);
        snprintf(c->session_id, sizeof(c->session_id), "mysql-%u", c->conn_id);
        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 16u * 1024u * 1024u);
        int crc = pthread_create(&th, &attr, mysql_conn_thread, c);
        pthread_attr_destroy(&attr);
        if (crc != 0)
        {
            msock_close(fd);
            free(c);
            continue;
        }
        pthread_detach(th);
    }
    return NULL;
}

int serve_mysql_start(const char *db_path, int port, int is_dir)
{
    if (db_path == NULL || port <= 0 || port > 65535)
    {
        return 1;
    }
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        fprintf(stderr, "MySQL 协议初始化 Winsock 失败\n");
        return 1;
    }
#endif
    msock_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == MSOCK_INVALID)
    {
        fprintf(stderr, "MySQL 协议创建 socket 失败: %d\n", port);
        return 1;
    }
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, sizeof(opt));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((unsigned short)port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
    {
        fprintf(stderr, "MySQL 协议监听端口失败: %d\n", port);
        msock_close(fd);
        return 1;
    }
    if (listen(fd, 64) != 0)
    {
        fprintf(stderr, "MySQL 协议 listen 失败: %d\n", port);
        msock_close(fd);
        return 1;
    }
    g_msrv.db_path = db_path;
    g_msrv.is_dir = is_dir;
    g_msrv.port = port;
    g_msrv.listen_fd = fd;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u * 1024u * 1024u);
    int crc = pthread_create(&th, &attr, mysql_accept_thread, NULL);
    pthread_attr_destroy(&attr);
    if (crc != 0)
    {
        fprintf(stderr, "MySQL 协议启动线程失败\n");
        msock_close(fd);
        return 1;
    }
    pthread_detach(th);
    fprintf(stderr, "MySQL 协议端口: 0.0.0.0:%d（mysql_native_password，明文无 SSL）\n", port);
    return 0;
}