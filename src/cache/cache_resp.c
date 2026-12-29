#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cache_resp.h"
#include "cache_util.h"

/* ======================= writer ======================= */

static void rw_raw(resp_writer_t *w, const void *data, size_t len)
{
    sds_cat(w->buf, data, len);
}

static void rw_simple(resp_writer_t *w, const char *s)
{
    sds_cat(w->buf, "+", 1);
    sds_cat_cstr(w->buf, s != NULL ? s : "OK");
    sds_cat(w->buf, "\r\n", 2);
}

static void rw_error(resp_writer_t *w, const char *fmt, ...)
{
    char stackbuf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(stackbuf, sizeof(stackbuf), fmt, ap);
    va_end(ap);
    /* 错误行不能含 CR/LF，统一替换为空格 */
    for (char *p = stackbuf; *p != '\0'; p++)
    {
        if (*p == '\r' || *p == '\n')
        {
            *p = ' ';
        }
    }
    w->last_error = 1;
    sds_cat(w->buf, "-", 1);
    sds_cat_cstr(w->buf, stackbuf);
    sds_cat(w->buf, "\r\n", 2);
}

static void rw_integer(resp_writer_t *w, long long v)
{
    char num[32];
    int n = snprintf(num, sizeof(num), "%lld", v);
    sds_cat(w->buf, ":", 1);
    sds_cat(w->buf, num, (size_t)n);
    sds_cat(w->buf, "\r\n", 2);
}

static void rw_bulk(resp_writer_t *w, const void *data, size_t len)
{
    char head[40];
    int n = snprintf(head, sizeof(head), "$%zu\r\n", len);
    sds_cat(w->buf, head, (size_t)n);
    if (len > 0)
    {
        sds_cat(w->buf, data, len);
    }
    sds_cat(w->buf, "\r\n", 2);
}

static void rw_bulk_cstr(resp_writer_t *w, const char *s)
{
    if (s == NULL)
    {
        rw_bulk(w, "", 0);
        return;
    }
    rw_bulk(w, s, strlen(s));
}

static void rw_bulk_sds(resp_writer_t *w, const sds_t *s)
{
    if (s == NULL)
    {
        rw_bulk(w, "", 0);
        return;
    }
    rw_bulk(w, s->buf, s->len);
}

static void rw_null(resp_writer_t *w)
{
    if (w->resp >= 3)
    {
        sds_cat(w->buf, "_\r\n", 3);
    }
    else
    {
        sds_cat(w->buf, "$-1\r\n", 5);
    }
}

static void rw_null_array(resp_writer_t *w)
{
    if (w->resp >= 3)
    {
        sds_cat(w->buf, "_\r\n", 3);
    }
    else
    {
        sds_cat(w->buf, "*-1\r\n", 5);
    }
}

static void rw_header(resp_writer_t *w, const char *prefix, long n)
{
    char head[48];
    int len = snprintf(head, sizeof(head), "%s%ld\r\n", prefix, n);
    sds_cat(w->buf, head, (size_t)len);
}

static void rw_array(resp_writer_t *w, long n)
{
    rw_header(w, "*", n);
}

static void rw_map(resp_writer_t *w, long n)
{
    if (w->resp >= 3)
    {
        rw_header(w, "%", n);
    }
    else
    {
        rw_header(w, "*", n * 2);
    }
}

static void rw_set(resp_writer_t *w, long n)
{
    if (w->resp >= 3)
    {
        rw_header(w, "~", n);
    }
    else
    {
        rw_header(w, "*", n);
    }
}

static void rw_push(resp_writer_t *w, long n)
{
    if (w->resp >= 3)
    {
        rw_header(w, ">", n);
    }
    else
    {
        rw_header(w, "*", n);
    }
}

static void rw_double(resp_writer_t *w, double v)
{
    char num[64];
    cache_d2string(num, sizeof(num), v);
    if (w->resp >= 3)
    {
        sds_cat(w->buf, ",", 1);
        sds_cat_cstr(w->buf, num);
        sds_cat(w->buf, "\r\n", 2);
    }
    else
    {
        rw_bulk_cstr(w, num);
    }
}

static void rw_boolean(resp_writer_t *w, int v)
{
    if (w->resp >= 3)
    {
        sds_cat(w->buf, v ? "#t\r\n" : "#f\r\n", 4);
    }
    else
    {
        rw_integer(w, v ? 1 : 0);
    }
}

static void rw_verbatim(resp_writer_t *w, const char *fmt, const void *data, size_t len)
{
    if (w->resp >= 3)
    {
        char head[40];
        int n = snprintf(head, sizeof(head), "=%zu\r\n", len + 4);
        sds_cat(w->buf, head, (size_t)n);
        const char *f = (fmt != NULL && strlen(fmt) >= 3) ? fmt : "txt";
        sds_cat(w->buf, f, 3);
        sds_cat(w->buf, ":", 1);
        if (len > 0)
        {
            sds_cat(w->buf, data, len);
        }
        sds_cat(w->buf, "\r\n", 2);
    }
    else
    {
        rw_bulk(w, data, len);
    }
}

void resp_writer_set_proto(resp_writer_t *w, int resp)
{
    if (w != NULL)
    {
        w->resp = resp;
    }
}

void resp_writer_init(resp_writer_t *w, sds_t *buf, int resp)
{
    memset(w, 0, sizeof(*w));
    w->buf = buf;
    w->resp = resp == 3 ? 3 : 2;
    w->last_error = 0;
    w->simple = rw_simple;
    w->error = rw_error;
    w->integer = rw_integer;
    w->bulk = rw_bulk;
    w->bulk_cstr = rw_bulk_cstr;
    w->bulk_sds = rw_bulk_sds;
    w->null = rw_null;
    w->null_array = rw_null_array;
    w->array = rw_array;
    w->map = rw_map;
    w->set = rw_set;
    w->push = rw_push;
    w->double_val = rw_double;
    w->boolean = rw_boolean;
    w->verbatim = rw_verbatim;
    w->raw = rw_raw;
}

/* ======================= reader ======================= */

void resp_reader_init(resp_reader_t *r)
{
    memset(r, 0, sizeof(*r));
}

void resp_reader_free(resp_reader_t *r)
{
    if (r == NULL)
    {
        return;
    }
    free(r->buf);
    memset(r, 0, sizeof(*r));
}

int resp_reader_feed(resp_reader_t *r, const void *data, size_t n)
{
    if (r == NULL || (data == NULL && n > 0))
    {
        return -1;
    }
    if (r->pos == r->len)
    {
        r->pos = r->len = 0;
    }
    if (r->len + n > r->cap)
    {
        /* 先尝试把未消费数据挪到头部 */
        if (r->pos > 0)
        {
            size_t rem = r->len - r->pos;
            if (rem > 0)
            {
                memmove(r->buf, r->buf + r->pos, rem);
            }
            r->len = rem;
            r->pos = 0;
        }
        if (r->len + n > r->cap)
        {
            size_t ncap = r->cap == 0 ? 4096 : r->cap;
            while (ncap < r->len + n)
            {
                ncap *= 2;
            }
            unsigned char *nb = (unsigned char *)realloc(r->buf, ncap);
            if (nb == NULL)
            {
                return -1;
            }
            r->buf = nb;
            r->cap = ncap;
        }
    }
    if (n > 0)
    {
        memcpy(r->buf + r->len, data, n);
        r->len += n;
    }
    return 0;
}

static void reader_consume(resp_reader_t *r, size_t n)
{
    r->pos += n;
    if (r->pos >= r->len)
    {
        r->pos = 0;
        r->len = 0;
    }
}

/* 在 [start, avail) 中找 CRLF，返回行长度；未找到返回 -1 */
static long find_crlf(const unsigned char *buf, size_t start, size_t avail)
{
    for (size_t i = start; i + 1 < avail; i++)
    {
        if (buf[i] == '\r' && buf[i + 1] == '\n')
        {
            return (long)(i - start);
        }
    }
    return -1;
}

static long find_lf(const unsigned char *buf, size_t start, size_t avail)
{
    for (size_t i = start; i < avail; i++)
    {
        if (buf[i] == '\n')
        {
            return (long)(i - start);
        }
    }
    return -1;
}

/* 解析一行内的 RESP 整数（可带负号），不允许其它字符 */
static int parse_line_ll(const unsigned char *p, size_t len, long long *out)
{
    if (len == 0 || len > 20)
    {
        return 0;
    }
    int neg = 0;
    size_t i = 0;
    if (p[0] == '-')
    {
        neg = 1;
        i++;
        if (i == len)
        {
            return 0;
        }
    }
    unsigned long long v = 0;
    for (; i < len; i++)
    {
        if (p[i] < '0' || p[i] > '9')
        {
            return 0;
        }
        v = v * 10 + (unsigned long long)(p[i] - '0');
        if (v > (unsigned long long)9223372036854775807LL + (neg ? 1ULL : 0ULL))
        {
            return 0;
        }
    }
    if (neg)
    {
        *out = (v == 9223372036854775808ULL) ? (-9223372036854775807LL - 1) : -(long long)v;
    }
    else
    {
        *out = (long long)v;
    }
    return 1;
}

void resp_free_argv(int argc, sds_t **argv)
{
    if (argv != NULL)
    {
        for (int i = 0; i < argc; i++)
        {
            sds_free(argv[i]);
        }
        free(argv);
    }
}

static int argv_push(sds_t ***argv, int *argc, int *cap, sds_t *item)
{
    if (*argc >= *cap)
    {
        int ncap = *cap == 0 ? 8 : *cap * 2;
        sds_t **na = (sds_t **)realloc(*argv, (size_t)ncap * sizeof(sds_t *));
        if (na == NULL)
        {
            return -1;
        }
        *argv = na;
        *cap = ncap;
    }
    (*argv)[(*argc)++] = item;
    return 0;
}

/* Redis sdssplitargs 风格的行内命令切词 */
static int split_inline_args(const unsigned char *line, size_t len,
                             sds_t ***argv_out, int *argc_out, char *err, size_t errcap)
{
    sds_t **argv = NULL;
    int argc = 0;
    int cap = 0;
    size_t i = 0;
    while (i < len)
    {
        while (i < len && isspace(line[i]))
        {
            i++;
        }
        if (i >= len)
        {
            break;
        }
        sds_t *cur = sds_new_len(0);
        if (cur == NULL)
        {
            goto oom;
        }
        if (line[i] == '"' || line[i] == '\'')
        {
            unsigned char q = line[i++];
            int closed = 0;
            while (i < len)
            {
                if (line[i] == q)
                {
                    i++;
                    closed = 1;
                    break;
                }
                if (line[i] == '\\' && i + 1 < len)
                {
                    i++;
                    unsigned char c = line[i];
                    if (q == '"')
                    {
                        switch (c)
                        {
                        case 'n': c = '\n'; break;
                        case 'r': c = '\r'; break;
                        case 't': c = '\t'; break;
                        case 'b': c = '\b'; break;
                        case 'a': c = '\a'; break;
                        case 'x':
                            if (i + 2 < len && isxdigit(line[i + 1]) && isxdigit(line[i + 2]))
                            {
                                unsigned char hi = line[i + 1] <= '9'
                                                       ? (unsigned char)(line[i + 1] - '0')
                                                       : (unsigned char)(tolower(line[i + 1]) - 'a' + 10);
                                unsigned char lo = line[i + 2] <= '9'
                                                       ? (unsigned char)(line[i + 2] - '0')
                                                       : (unsigned char)(tolower(line[i + 2]) - 'a' + 10);
                                c = (unsigned char)((hi << 4) | lo);
                                i += 2;
                            }
                            break;
                        default: break;
                        }
                    }
                    sds_cat(cur, &c, 1);
                    i++;
                }
                else
                {
                    sds_cat(cur, line + i, 1);
                    i++;
                }
            }
            if (!closed)
            {
                sds_free(cur);
                resp_free_argv(argc, argv);
                snprintf(err, errcap, "unbalanced quotes in request");
                return -1;
            }
            /* 引号结束后必须是空白或行尾 */
            if (i < len && !isspace(line[i]))
            {
                sds_free(cur);
                resp_free_argv(argc, argv);
                snprintf(err, errcap, "unbalanced quotes in request");
                return -1;
            }
        }
        else
        {
            while (i < len && !isspace(line[i]))
            {
                sds_cat(cur, line + i, 1);
                i++;
            }
        }
        if (argv_push(&argv, &argc, &cap, cur) != 0)
        {
            sds_free(cur);
            goto oom;
        }
    }
    if (argc == 0)
    {
        free(argv);
        *argv_out = NULL;
        *argc_out = 0;
        return 0;
    }
    *argv_out = argv;
    *argc_out = argc;
    return 1;

oom:
    resp_free_argv(argc, argv);
    snprintf(err, errcap, "out of memory");
    return -1;
}

int resp_reader_next(resp_reader_t *r, sds_t ***argv_out, int *argc_out,
                     char *err, size_t errcap)
{
    if (err != NULL && errcap > 0)
    {
        err[0] = '\0';
    }
    for (;;)
    {
        size_t avail = r->len - r->pos;
        if (avail == 0)
        {
            return 0;
        }
        const unsigned char *p = r->buf + r->pos;

        /* ---- 行内命令（非 '*' 开头） ---- */
        if (p[0] != '*')
        {
            long lf = find_lf(p, 0, avail);
            if (lf < 0)
            {
                if (avail > 64 * 1024)
                {
                    snprintf(err, errcap, "too big inline request");
                    return -1;
                }
                return 0;
            }
            size_t linelen = (size_t)lf;
            size_t consume = linelen + 1;
            if (linelen > 0 && p[linelen - 1] == '\r')
            {
                linelen--;
            }
            if (linelen == 0)
            {
                reader_consume(r, consume);
                continue;
            }
            sds_t **argv = NULL;
            int argc = 0;
            int rc = split_inline_args(p, linelen, &argv, &argc, err, errcap);
            if (rc < 0)
            {
                return -1;
            }
            if (rc == 0 || argc == 0)
            {
                reader_consume(r, consume);
                continue;
            }
            reader_consume(r, consume);
            *argv_out = argv;
            *argc_out = argc;
            return 1;
        }

        /* ---- multibulk ---- */
        long line = find_crlf(p, 0, avail);
        if (line < 0)
        {
            if (avail > 64 * 1024)
            {
                snprintf(err, errcap, "multibulk length line too long");
                return -1;
            }
            return 0;
        }
        long long count_ll = 0;
        if (!parse_line_ll(p + 1, (size_t)line - 1, &count_ll) || count_ll > 1024 * 1024)
        {
            snprintf(err, errcap, "invalid multibulk length");
            return -1;
        }
        size_t off = (size_t)line + 2;
        if (count_ll <= 0)
        {
            /* *0 或负值：按空命令跳过 */
            reader_consume(r, off);
            continue;
        }
        int count = (int)count_ll;
        sds_t **argv = (sds_t **)calloc((size_t)count, sizeof(sds_t *));
        if (argv == NULL)
        {
            snprintf(err, errcap, "out of memory");
            return -1;
        }
        int parsed = 0;
        int bad = 0;
        for (int i = 0; i < count; i++)
        {
            if (off >= avail)
            {
                break; /* 不完整 */
            }
            if (p[off] != '$')
            {
                snprintf(err, errcap, "expected '$', got '%c'", (char)p[off]);
                bad = 1;
                break;
            }
            long bline = find_crlf(p, off + 1, avail);
            if (bline < 0)
            {
                break;
            }
            long long blen_ll = 0;
            if (!parse_line_ll(p + off + 1, (size_t)bline, &blen_ll) || blen_ll < 0 ||
                blen_ll > 512LL * 1024 * 1024)
            {
                snprintf(err, errcap, "invalid bulk length");
                bad = 1;
                break;
            }
            size_t blen = (size_t)blen_ll;
            size_t data_off = off + 1 + (size_t)bline + 2;
            if (data_off + blen + 2 > avail)
            {
                break; /* 数据未到齐 */
            }
            if (p[data_off + blen] != '\r' || p[data_off + blen + 1] != '\n')
            {
                snprintf(err, errcap, "expected CRLF after bulk data");
                bad = 1;
                break;
            }
            argv[i] = sds_new(p + data_off, blen);
            if (argv[i] == NULL)
            {
                snprintf(err, errcap, "out of memory");
                bad = 1;
                break;
            }
            parsed++;
            off = data_off + blen + 2;
        }
        if (bad)
        {
            resp_free_argv(parsed, argv);
            return -1;
        }
        if (parsed < count)
        {
            resp_free_argv(parsed, argv);
            return 0; /* 等更多数据 */
        }
        reader_consume(r, off);
        *argv_out = argv;
        *argc_out = count;
        return 1;
    }
}