#define _POSIX_C_SOURCE 200809L /* clock_gettime 需要 */

#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "delete.h"
#include "exec.h"
#include "stmt.h"

int delete_db_row(const char *db_path, const char *id_str)
{
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    stmt_t st;
    if (stmt_parse_delete(id_str, &st) != 0)
    {
        return 1;
    }
    int rc = exec_delete(db_path, &st);
    if (rc != 0)
    {
        return 1;
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000.0 +
                        (t1.tv_nsec - t0.tv_nsec) / 1e6;
    fprintf(stderr, "已删除 ID=%s (墓碑标记，索引已更新)\n", id_str);
    fprintf(stderr, "删除用时: %.3f ms (二分定位 + 墓碑写 + 索引更新)\n", elapsed_ms);
    return 0;
}
