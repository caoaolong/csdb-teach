#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "exec.h"
#include "record.h"
#include "serve.h"
#include "sql.h"
#include "stmt.h"
#include "wal.h"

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

static int collect_row(const void *row, void *ctx)
{
    char csv[1024];
    if (db_row_to_csv((const student_t *)row, csv, sizeof(csv)) != 0)
    {
        return -1;
    }
    return rows_push((rows_t *)ctx, csv);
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

/* 从 .csdb 路径取库名（去掉目录与 .csdb 后缀） */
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
    snprintf(out, cap, "%s", base);
    size_t n = strlen(out);
    if (n >= 5)
    {
        const char *ext = out + n - 5;
        int is_csdb = ext[0] == '.' &&
                      (ext[1] == 'c' || ext[1] == 'C') &&
                      (ext[2] == 's' || ext[2] == 'S') &&
                      (ext[3] == 'd' || ext[3] == 'D') &&
                      (ext[4] == 'b' || ext[4] == 'B');
        if (is_csdb)
        {
            out[n - 5] = '\0';
        }
    }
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

char *sql_exec_json(const char *db_path, const char *sql)
{
    if (wal_recover(db_path) != 0)
    {
        return json_err("WAL 恢复失败");
    }
    stmt_t st;
    memset(&st, 0, sizeof(st));
    if (sql_parse(sql, &st) != 0)
    {
        return json_err("SQL 解析失败（只支持 SELECT * [WHERE id = N] / INSERT / UPDATE / DELETE / SHOW）");
    }
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    struct timespec t1;
    double ms = 0;

    if (st.type == STMT_QUERY)
    {
        rows_t r;
        memset(&r, 0, sizeof(r));
        int rc = exec_query_cb(db_path, &st, t0, collect_row, &r);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        ms = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
        if (rc == 1 && st.has_where)
        {
            free(r.buf);
            return json_err("未找到该 ID 的行");
        }
        if (rc != 0)
        {
            free(r.buf);
            return json_err("查询失败（索引损坏或 IO 错误）");
        }
        char extra[64];
        snprintf(extra, sizeof(extra), "查询用时 %.3f ms", ms);
        char *out = json_ok(&r, extra);
        free(r.buf);
        return (out != NULL) ? out : json_err("内存不足");
    }
    if (st.type == STMT_UPDATE)
    {
        int rc = exec_update(db_path, &st);
        if (rc == 1)
        {
            return json_err("未找到该 ID 的行");
        }
        if (rc != 0)
        {
            return json_err("更新失败");
        }
        rows_t r;
        memset(&r, 0, sizeof(r));
        return json_ok(&r, "已更新 1 行");
    }
    if (st.type == STMT_DELETE)
    {
        int rc = exec_delete(db_path, &st);
        if (rc == 1)
        {
            return json_err("未找到该 ID 的行（或已被删除）");
        }
        if (rc != 0)
        {
            return json_err("删除失败");
        }
        rows_t r;
        memset(&r, 0, sizeof(r));
        return json_ok(&r, "已删除 1 行");
    }
    if (st.type == STMT_INSERT)
    {
        exec_insert_out_t o;
        memset(&o, 0, sizeof(o));
        int rc = exec_insert(db_path, &st, &o);
        if (rc == 1)
        {
            return json_err("ID 已存在");
        }
        if (rc != 0)
        {
            return json_err("插入失败");
        }
        rows_t r;
        memset(&r, 0, sizeof(r));
        char extra[128];
        if (o.reused)
        {
            snprintf(extra, sizeof(extra), "已插入 ID=%lld（复用空闲槽）", (long long)st.qid);
        }
        else
        {
            snprintf(extra, sizeof(extra), "已插入 ID=%lld（追加）", (long long)st.qid);
        }
        return json_ok(&r, extra);
    }
    if (st.type == STMT_SHOW_DATABASES || st.type == STMT_SHOW_TABLES)
    {
        char dbname[256];
        db_name_from_path(db_path, dbname, sizeof(dbname));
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
                free(r.buf);
                return json_err("内存不足");
            }
            snprintf(cols, sizeof(cols), "[\"Database\"]");
        }
        else
        {
            /* 教学库固定一张 students 表 */
            if (rows_push(&r, "students") != 0)
            {
                free(r.buf);
                return json_err("内存不足");
            }
            snprintf(cols, sizeof(cols), "[\"Tables_in_%s\"]", dbname);
        }
        char *out = json_ok_cols(&r, NULL, cols);
        free(r.buf);
        return (out != NULL) ? out : json_err("内存不足");
    }
    return json_err("未知语句类型");
}
