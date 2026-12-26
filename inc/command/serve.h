#ifndef SERVE_H
#define SERVE_H

#include <stddef.h>

/* 执行一条 SQL，返回 JSON（调用方 free）。
 * 成功 ok=1（rows 为 CSV 行数组）；失败 ok=0 + error 信息。
 * session_id 为请求所属会话（可为 NULL，落默认会话）：事务句柄按会话保存。
 * db_path 由 --serve 绑定，WAL 恢复在内部做。 */
char *sql_exec_json(const char *db_path, const char *sql, const char *session_id);

/* 同 sql_exec_json，但显式指定 db_path 是否为目录多库模式（MySQL 协议前端使用）。 */
char *sql_exec_json_ex(const char *db_path, int is_dir, const char *sql, const char *session_id);

/* 仅解析/解析列元数据，不执行语句（MySQL 预处理协议 COM_STMT_PREPARE 使用）。 */
char *sql_describe_ex(const char *db_path, int is_dir, const char *sql, const char *session_id);

/* 释放 MySQL 等短连接创建的会话槽位（需先结束该会话事务）。 */
void sql_session_release(const char *session_id);

/* 执行一条 GraphQL，返回 GraphQL 响应 JSON（调用方 free）。
 * vars_json 为 variables 对象原文（如 {"id":2}），NULL 表示无变量。
 * session_id 同 sql_exec_json（可为 NULL）。 */
char *graphql_exec_json(const char *db_path, const char *query, const char *vars_json,
                        const char *session_id);

/* 启动 HTTP 服务（阻塞）：POST /sql {"sql":"...","session":"..."}、
 * POST /graphql {"query":"...","session":"..."}（session 字段可选） */
int serve_http(const char *db_path, int port);

#endif