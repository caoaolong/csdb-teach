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
            if (esc) esc = 0;
            else if (c == '\\') esc = 1;
            else if (c == '"') in_str = 0;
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
    int is_gql = mg_match(hm->uri, mg_str("/graphql"), NULL) ? 1 : 0;
    if (!is_gql && !mg_match(hm->uri, mg_str("/sql"), NULL))
    {
        mg_http_reply(c, 404,
                      "Content-Type: application/json\r\n"
                      "Access-Control-Allow-Origin: *\r\n",
                      "{\"ok\":0,\"error\":\"only POST /sql or /graphql\"}");
        return;
    }
    if (!mg_match(hm->method, mg_str("POST"), NULL))
    {
        mg_http_reply(c, 405,
                      "Content-Type: application/json\r\n"
                      "Access-Control-Allow-Origin: *\r\n",
                      is_gql ? "{\"errors\":[{\"message\":\"use POST\"}]}"
                             : "{\"ok\":0,\"error\":\"use POST\"}");
        return;
    }
    char sql[4096];
    if (extract_json_str(hm->body.buf, hm->body.len, is_gql ? "query" : "sql",
                         sql, sizeof(sql)) != 0 || sql[0] == '\0')
    {
        mg_http_reply(c, 400,
                      "Content-Type: application/json\r\n"
                      "Access-Control-Allow-Origin: *\r\n",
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
        mg_http_reply(c, 400,
                      "Content-Type: application/json\r\n"
                      "Access-Control-Allow-Origin: *\r\n",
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
            mg_http_reply(c, 400,
                          "Content-Type: application/json\r\n"
                          "Access-Control-Allow-Origin: *\r\n",
                          "{\"errors\":[{\"message\":\"invalid variables\"}]}");
            return;
        }
        if (vrc == 0)
        {
            vars_arg = vars;
        }
    }
    char *resp = is_gql ? graphql_exec_json(ctx->db_path, sql, vars_arg, session_arg)
                        : sql_exec_json(ctx->db_path, sql, session_arg);
    if (resp == NULL)
    {
        mg_http_reply(c, 500,
                      "Content-Type: application/json\r\n"
                      "Access-Control-Allow-Origin: *\r\n",
                      is_gql ? "{\"errors\":[{\"message\":\"out of memory\"}]}"
                             : "{\"ok\":0,\"error\":\"out of memory\"}");
        return;
    }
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
    fprintf(stderr, "      POST /graphql {\"query\":\"{ student(id: 1) { id name } }\"}\n");
    fprintf(stderr, "      另支持 SHOW DATABASES / SHOW TABLES\n");
    for (;;)
    {
        mg_mgr_poll(&mgr, 1000);
    }
    mg_mgr_free(&mgr);
    free(ctx);
    return 0;
}
