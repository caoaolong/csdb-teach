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
#define CLIENT_PLUGIN_AUTH 0x00080000u
#define CLIENT_PLUGIN_AUTH_LENENC_CLIENT_DATA 0x00200000u
#define CLIENT_DEPRECATE_EOF 0x01000000u

#define SERVER_STATUS_IN_TRANS 0x0001u
#define SERVER_STATUS_AUTOCOMMIT 0x0002u

#define MYSQL_TYPE_LONGLONG 8
#define MYSQL_TYPE_NEWDECIMAL 246
#define MYSQL_TYPE_VAR_STRING 253

#define SERVER_CAPS \
    (CLIENT_LONG_PASSWORD | CLIENT_LONG_FLAG | CLIENT_CONNECT_WITH_DB | \
     CLIENT_PROTOCOL_41 | CLIENT_TRANSACTIONS | CLIENT_SECURE_CONNECTION | \
     CLIENT_PLUGIN_AUTH)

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
    uint32_t client_caps;
    unsigned char salt[20];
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

static unsigned int status_flags(const mconn_t *c)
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
    mbuf_t b;
    memset(&b, 0, sizeof(b));
    mb_u8(&b, 0x00);
    mb_lenenc_int(&b, affected);
    mb_lenenc_int(&b, insert_id);
    mb_u16(&b, status_flags(c));
    mb_u16(&b, 0);
    return send_buf_packet(c, &b);
}

static int send_err(mconn_t *c, int code, const char *msg)
{
    if (msg == NULL)
    {
        msg = "";
    }
    mbuf_t b;
    memset(&b, 0, sizeof(b));
    mb_u8(&b, 0xff);
    mb_u16(&b, (unsigned int)code);
    if (c->client_caps == 0 || (c->client_caps & CLIENT_PROTOCOL_41) != 0)
    {
        mb_u8(&b, '#');
        mb_put(&b, "HY000", 5);
    }
    mb_put(&b, msg, strlen(msg));
    return send_buf_packet(c, &b);
}

static int send_eof(mconn_t *c)
{
    mbuf_t b;
    memset(&b, 0, sizeof(b));
    mb_u8(&b, 0xfe);
    mb_u16(&b, 0);
    mb_u16(&b, status_flags(c));
    return send_buf_packet(c, &b);
}

/* ---------- SQL 结果模型 ---------- */
typedef struct
{
    char **cols;
    int ncols;
    char ***rows;
    int nrows;
    int row_cap;
    int affected;
    int is_err;
    char err[512];
} mres_t;

static void res_free(mres_t *r)
{
    if (r == NULL)
    {
        return;
    }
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
        return 0;
    }
    /* 非结果集：从 extra 里解析影响行数 */
    const char *extra_val = NULL;
    if (j_get_field(json, "extra", &extra_val))
    {
        const char *p = extra_val;
        char *extra = j_decode_string_alloc(&p);
        if (extra != NULL)
        {
            res->affected = parse_affected_from_extra(extra);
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

static int send_column_def(mconn_t *c, const char *name, int type)
{
    mbuf_t b;
    memset(&b, 0, sizeof(b));
    mb_lenenc_str(&b, "def", 3);
    mb_lenenc_str(&b, c->db_name, strlen(c->db_name));
    mb_lenenc_str(&b, "", 0);
    mb_lenenc_str(&b, "", 0);
    mb_lenenc_str(&b, name, strlen(name));
    mb_lenenc_str(&b, "", 0);
    mb_u8(&b, 0x0c);
    mb_u16(&b, type == MYSQL_TYPE_VAR_STRING ? MYSQL_CHARSET_UTF8MB4 : MYSQL_CHARSET_BINARY);
    mb_u32(&b, 1024);
    mb_u8(&b, (unsigned int)type);
    mb_u16(&b, 0);
    mb_u8(&b, 0);
    mb_u16(&b, 0);
    return send_buf_packet(c, &b);
}

static int send_result_set(mconn_t *c, const mres_t *res)
{
    /* 列数量 */
    mbuf_t b;
    memset(&b, 0, sizeof(b));
    mb_lenenc_int(&b, (uint64_t)res->ncols);
    if (send_buf_packet(c, &b) != 0)
    {
        return -1;
    }
    int *types = (int *)malloc((size_t)res->ncols * sizeof(int));
    if (types == NULL)
    {
        return -1;
    }
    for (int i = 0; i < res->ncols; i++)
    {
        types[i] = infer_col_type(res, i);
        if (send_column_def(c, res->cols[i], types[i]) != 0)
        {
            free(types);
            return -1;
        }
    }
    free(types);
    if ((c->client_caps & CLIENT_DEPRECATE_EOF) == 0)
    {
        if (send_eof(c) != 0)
        {
            return -1;
        }
    }
    for (int i = 0; i < res->nrows; i++)
    {
        memset(&b, 0, sizeof(b));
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
        if (send_buf_packet(c, &b) != 0)
        {
            return -1;
        }
    }
    if ((c->client_caps & CLIENT_DEPRECATE_EOF) == 0)
    {
        return send_eof(c);
    }
    memset(&b, 0, sizeof(b));
    mb_u8(&b, 0xfe);
    mb_lenenc_int(&b, 0);
    mb_lenenc_int(&b, 0);
    mb_u16(&b, status_flags(c));
    mb_u16(&b, 0);
    return send_buf_packet(c, &b);
}

static int send_res(mconn_t *c, const mres_t *res)
{
    if (res->is_err)
    {
        return send_err(c, 1064, res->err);
    }
    if (res->ncols > 0)
    {
        return send_result_set(c, res);
    }
    return send_ok(c, (uint64_t)res->affected, 0);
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
        snprintf(out, cap, "0");
        return 0;
    }
    if (strstr(e, "now()") != NULL || strstr(e, "current_timestamp") != NULL)
    {
        snprintf(out, cap, "2026-12-24 00:00:00");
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
                  ci_contains(p, "last_insert_id()");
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
static int handle_com_query(mconn_t *c, const char *raw_sql, size_t len)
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
            case 0x1f: /* COM_RESET_CONNECTION */
                c->auto_commit = 1;
                c->in_trans = 0;
                rc = send_ok(c, 0, 0);
                break;
            default:
                rc = send_err(c, 1047, "不支持的 MySQL 命令");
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
        if (pthread_create(&th, NULL, mysql_conn_thread, c) != 0)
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
    if (pthread_create(&th, NULL, mysql_accept_thread, NULL) != 0)
    {
        fprintf(stderr, "MySQL 协议启动线程失败\n");
        msock_close(fd);
        return 1;
    }
    pthread_detach(th);
    fprintf(stderr, "MySQL 协议端口: 0.0.0.0:%d（mysql_native_password，明文无 SSL）\n", port);
    return 0;
}