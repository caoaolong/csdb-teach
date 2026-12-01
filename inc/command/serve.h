#ifndef SERVE_H
#define SERVE_H

#include <stddef.h>

/* 执行一条 SQL，返回 JSON（调用方 free）。
 * 成功 ok=1（rows 为 CSV 行数组）；失败 ok=0 + error 信息。
 * db_path 由 --serve 绑定，WAL 恢复在内部做。 */
char *sql_exec_json(const char *db_path, const char *sql);

/* 启动 HTTP 服务（阻塞）：POST /sql {"sql":"..."} */
int serve_http(const char *db_path, int port);

#endif
