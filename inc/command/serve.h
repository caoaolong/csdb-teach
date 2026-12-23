#ifndef SERVE_H
#define SERVE_H

#include <stddef.h>

/* 执行一条 SQL，返回 JSON（调用方 free）。
 * 成功 ok=1（rows 为 CSV 行数组）；失败 ok=0 + error 信息。
 * session_id 为请求所属会话（可为 NULL，落默认会话）：事务句柄按会话保存。
 * work_dir 为工作目录（<库名>.csdb）；SQL 通过 USE <库名> 选库。 */
char *sql_exec_json(const char *work_dir, const char *sql, const char *session_id);

/* 执行一条 GraphQL，返回 GraphQL 响应 JSON（调用方 free）。
 * vars_json 为 variables 对象原文（如 {"id":2}），NULL 表示无变量。
 * session_id 同 sql_exec_json（可为 NULL）。 */
char *graphql_exec_json(const char *work_dir, const char *query, const char *vars_json,
                        const char *session_id);

/* 启动 HTTP 服务（阻塞）：POST /sql {"sql":"...","session":"..."}、
 * POST /graphql {"query":"...","session":"..."}（session 字段可选）。
 * work_dir 为工作目录；initial_db 可为 NULL/空串（新会话需先 USE <库名>），
 * 非空时作为未显式 USE 的会话默认库。 */
int serve_http(const char *work_dir, const char *initial_db, int port);

#endif