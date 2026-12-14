#ifndef SERVE_H
#define SERVE_H

#include <stddef.h>

/* 执行一条 SQL，返回 JSON（调用方 free）。
 * 成功 ok=1（rows 为 CSV 行数组）；失败 ok=0 + error 信息。
 * db_path 由 --serve 绑定，WAL 恢复在内部做。 */
char *sql_exec_json(const char *db_path, const char *sql);

/* 执行一条 GraphQL，返回 GraphQL 响应 JSON（调用方 free）。
 * vars_json 为 variables 对象原文（如 {"id":2}），NULL 表示无变量。 */
char *graphql_exec_json(const char *db_path, const char *query, const char *vars_json);

/* 启动 HTTP 服务（阻塞）：POST /sql {"sql":"..."}、POST /graphql {"query":"..."} */
int serve_http(const char *db_path, int port);

#endif
