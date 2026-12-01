#define _POSIX_C_SOURCE 200809L /* clock_gettime 需要 */

#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "exec.h"
#include "stmt.h"
#include "update.h"

int update_db_field(const char *db_path, const char *id_str,
                    const char *column, const char *value)
{
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    stmt_t st;
    if (stmt_parse_update(id_str, column, value, &st) != 0)
    {
        return 1;
    }
    int rc = exec_update(db_path, &st);
    if (rc != 0)
    {
        return 1;
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000.0 +
                        (t1.tv_nsec - t0.tv_nsec) / 1e6;
    fprintf(stderr, "已更新 ID=%s 的 %s 为 %s (原地写，索引条目不变)\n",
            id_str, column, value);
    fprintf(stderr, "更新用时: %.3f ms (二分定位 + 原地写)\n", elapsed_ms);
    return 0;
}
