#define _POSIX_C_SOURCE 200809L /* clock_gettime 需要 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "engine.h"
#include "exec.h"
#include "index.h"
#include "query.h"
#include "record.h"
#include "stmt.h"

int query_db(const char *db_path, const char *id_str)
{
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    stmt_t st;
    if (stmt_parse_query(id_str, &st) != 0)
    {
        fprintf(stderr, "未找到 ID 为 %s 的行\n", id_str);
        return 1;
    }
    int rc = exec_query(db_path, &st, t0);
    return (rc == 0) ? 0 : 1;
}

/* 全表扫描：无索引时的回退路径 */
int query_scan(const char *db_path, const char *id_str, struct timespec t0)
{
    stmt_t st;
    if (stmt_parse_query(id_str, &st) != 0)
    {
        fprintf(stderr, "未找到 ID 为 %s 的行\n", id_str);
        return 1;
    }
    int rc = exec_scan(db_path, &st, t0);
    return (rc == 0) ? 0 : 1;
}
