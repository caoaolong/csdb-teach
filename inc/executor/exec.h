#ifndef EXEC_H
#define EXEC_H

#include <stdint.h>
#include <time.h>

#include "stmt.h"

/* 行回调：emit 一行，ctx 透传；返回非 0 则中止扫描 */
typedef int (*exec_row_cb)(const void *row, void *ctx);

/* 执行器：拿语句调存储，不碰字符串。
 * 成功返回 0；1 业务失败（未找到/已存在）；-1 索引损坏；-2 IO 错误。
 * cb 为 NULL 时沿用 stdout 打印（CLI 行为不变）。 */
int exec_query(const char *db_path, const stmt_t *st, struct timespec t0);
int exec_scan(const char *db_path, const stmt_t *st, struct timespec t0);
int exec_query_cb(const char *db_path, const stmt_t *st, struct timespec t0,
                  exec_row_cb cb, void *ctx);
int exec_scan_cb(const char *db_path, const stmt_t *st, struct timespec t0,
                 exec_row_cb cb, void *ctx);
/* 全表：emit 所有有效行（跳过墓碑），0 行也算成功 */
int exec_scan_all_cb(const char *db_path, const stmt_t *st, struct timespec t0,
                     exec_row_cb cb, void *ctx);
/* 范围：B+ 树下界定位后顺叶链扫描，limit>0 时截断 */
int exec_range_cb(const char *db_path, const stmt_t *st, struct timespec t0,
                  exec_row_cb cb, void *ctx);
int exec_update(const char *db_path, const stmt_t *st);
int exec_delete(const char *db_path, const stmt_t *st);

/* 插入结果（供入口打印） */
typedef struct
{
    int reused;
    int64_t write_off;
    uint64_t old_count;
} exec_insert_out_t;

int exec_insert(const char *db_path, const stmt_t *st, exec_insert_out_t *out);

/* 聚合结果：单行 CSV；空集时 SUM/AVG/MIN/MAX 对应字段为空 */
typedef struct
{
    char csv[2048];
} exec_agg_out_t;

/* 执行无 GROUP BY 的单表聚合（COUNT/SUM/AVG/MIN/MAX） */
int exec_aggregate(const char *db_path, const stmt_t *st, struct timespec t0,
                   exec_agg_out_t *out);

#endif
