#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mongoose.h"
#include "serve.h"

typedef struct
{
    char *db_path;
} serve_ctx_t;

/* 从 {"sql":"..."} 提取 sql（含转义还原，够用即可） */
static int extract_sql(const char *body, size_t len, char *out, size_t cap)
{
    const char *k = "\"sql\"";
    const char *p = NULL;
    for (size_t i = 0; i + 5 < len; i++)
    {
        if (memcmp(body + i, k, 5) == 0)
        {
            p = body + i + 5;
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

static void fn(struct mg_connection *c, int ev, void *ev_data)
{
    if (ev != MG_EV_HTTP_MSG)
    {
        return;
    }
    struct mg_http_message *hm = (struct mg_http_message *)ev_data;
    serve_ctx_t *ctx = (serve_ctx_t *)c->fn_data;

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
        mg_http_reply(c, 200,
                      "Content-Type: application/json\r\n"
                      "Access-Control-Allow-Origin: *\r\n",
                      "{\"ok\":1,\"service\":\"csdb\"}");
        return;
    }
    if (!mg_match(hm->uri, mg_str("/sql"), NULL))
    {
        mg_http_reply(c, 404,
                      "Content-Type: application/json\r\n"
                      "Access-Control-Allow-Origin: *\r\n",
                      "{\"ok\":0,\"error\":\"only POST /sql\"}");
        return;
    }
    if (!mg_match(hm->method, mg_str("POST"), NULL))
    {
        mg_http_reply(c, 405,
                      "Content-Type: application/json\r\n"
                      "Access-Control-Allow-Origin: *\r\n",
                      "{\"ok\":0,\"error\":\"use POST\"}");
        return;
    }
    char sql[2048];
    if (extract_sql(hm->body.buf, hm->body.len, sql, sizeof(sql)) != 0 || sql[0] == '\0')
    {
        mg_http_reply(c, 400,
                      "Content-Type: application/json\r\n"
                      "Access-Control-Allow-Origin: *\r\n",
                      "{\"ok\":0,\"error\":\"missing sql\"}");
        return;
    }
    char *resp = sql_exec_json(ctx->db_path, sql);
    if (resp == NULL)
    {
        mg_http_reply(c, 500,
                      "Content-Type: application/json\r\n"
                      "Access-Control-Allow-Origin: *\r\n",
                      "{\"ok\":0,\"error\":\"out of memory\"}");
        return;
    }
    mg_http_reply(c, 200,
                  "Content-Type: application/json\r\n"
                  "Access-Control-Allow-Origin: *\r\n",
                  "%s", resp);
    free(resp);
}

int serve_http(const char *db_path, int port)
{
    struct mg_mgr mgr;
    mg_mgr_init(&mgr);
    serve_ctx_t *ctx = (serve_ctx_t *)calloc(1, sizeof(*ctx));
    if (ctx == NULL)
    {
        fprintf(stderr, "内存分配失败\n");
        mg_mgr_free(&mgr);
        return 1;
    }
    ctx->db_path = (char *)db_path;
    char addr[64];
    snprintf(addr, sizeof(addr), "http://127.0.0.1:%d", port);
    mg_log_set(MG_LL_ERROR);
    if (mg_http_listen(&mgr, addr, fn, ctx) == NULL)
    {
        fprintf(stderr, "监听端口失败: %d\n", port);
        free(ctx);
        mg_mgr_free(&mgr);
        return 1;
    }
    fprintf(stderr, "csdb 服务已启动: %s (db=%s)\n", addr, db_path);
    fprintf(stderr, "接口: POST /sql {\"sql\":\"SELECT * FROM students WHERE id = 1\"}\n");
    fprintf(stderr, "      另支持 SHOW DATABASES / SHOW TABLES\n");
    for (;;)
    {
        mg_mgr_poll(&mgr, 1000);
    }
    mg_mgr_free(&mgr);
    free(ctx);
    return 0;
}
