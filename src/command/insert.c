#define _POSIX_C_SOURCE 200809L /* clock_gettime 需要 */

#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "exec.h"
#include "insert.h"
#include "stmt.h"

int insert_db_row(const char *db_path, const char *csv_line)
{
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    stmt_t st;
    if (stmt_parse_insert(csv_line, &st) != 0)
    {
        return 1;
    }
    exec_insert_out_t out;
    int rc = exec_insert(db_path, &st, &out);
    if (rc != 0)
    {
        return 1;
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000.0 +
                        (t1.tv_nsec - t0.tv_nsec) / 1e6;
    if (out.reused)
    {
        fprintf(stderr, "已插入 ID=%lld (复用空闲槽位 offset=%lld，行数不变 %llu)\n",
                (long long)st.qid, (long long)out.write_off,
                (unsigned long long)out.old_count);
    }
    else
    {
        fprintf(stderr, "已插入 ID=%lld (追加到末尾，行数 %llu -> %llu)\n",
                (long long)st.qid,
                (unsigned long long)out.old_count,
                (unsigned long long)(out.old_count + 1));
    }
    fprintf(stderr, "插入用时: %.3f ms (判重 + 写行 + 索引更新)\n", elapsed_ms);
    return 0;
}
