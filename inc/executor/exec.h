#ifndef EXEC_H
#define EXEC_H

#include <stdint.h>
#include <time.h>

#include "stmt.h"
#include "rowview.h"

/* 前向声明：显式事务句柄（见 storage/txn.h）；自动提交语句传 NULL */
typedef struct txn txn_t;

/* 行回调：emit 一行视图（desc + 行字节指针），ctx 透传；返回非 0 则中止扫描 */
typedef int (*exec_row_cb)(const row_view_t *rv, void *ctx);

/* 执行器：拿语句调存储，不碰字符串。
 * 成功返回 0；1 业务失败（未找到/已存在）；-1 索引损坏；-2 IO 错误。
 * txn 为语句所属事务句柄（也可 NULL）：写语句据此携带 WAL 事务 id、
 * 捕获页前像，并决定是否打 CHECKPOINT。
 * cb 为 NULL 时沿用 stdout 打印（CLI 行为不变）。 */
int exec_query(const char *db_path, txn_t *txn, const stmt_t *st, struct timespec t0);
int exec_scan(const char *db_path, txn_t *txn, const stmt_t *st, struct timespec t0);
int exec_query_cb(const char *db_path, txn_t *txn, const stmt_t *st, struct timespec t0,
                  exec_row_cb cb, void *ctx);
int exec_scan_cb(const char *db_path, txn_t *txn, const stmt_t *st, struct timespec t0,
                 exec_row_cb cb, void *ctx);
/* 全表：emit 所有有效行（跳过墓碑），0 行也算成功 */
int exec_scan_all_cb(const char *db_path, txn_t *txn, const stmt_t *st, struct timespec t0,
                     exec_row_cb cb, void *ctx);
/* 范围：B+ 树下界定位后顺叶链扫描，limit>0 时截断 */
int exec_range_cb(const char *db_path, txn_t *txn, const stmt_t *st, struct timespec t0,
                  exec_row_cb cb, void *ctx);
int exec_update(const char *db_path, txn_t *txn, const stmt_t *st);
int exec_delete(const char *db_path, txn_t *txn, const stmt_t *st);

/* 扩展 WHERE / 多赋值 / ORDER BY / LIMIT 的 UPDATE/DELETE。
 * 成功返回 0，affected 为实际影响行数；失败返回 -1/-2 并写 err。 */
typedef struct
{
    int affected;
    int matched;
    char err[256];
} exec_where_out_t;

int exec_update_where(const char *db_path, txn_t *txn, const stmt_t *st,
                      exec_where_out_t *out);
int exec_delete_where(const char *db_path, txn_t *txn, const stmt_t *st,
                      exec_where_out_t *out);

/* 插入结果（供入口打印） */
typedef struct
{
    int reused;
    int64_t write_off;
    uint64_t old_count;
} exec_insert_out_t;

int exec_insert(const char *db_path, txn_t *txn, const stmt_t *st, exec_insert_out_t *out);

/* 聚合结果行回调：csv 为一行已格式化的 CSV（分组列 + 聚合列），
 * nullmask 的 bit i 表示第 i 个输出列为 NULL */
typedef int (*exec_csv_row_cb)(const char *csv, void *ctx);
typedef int (*exec_csv_row_mask_cb)(const char *csv, uint64_t nullmask, void *ctx);

/* 聚合 / GROUP BY：无分组时输出单行（HAVING 不满足则 0 行），
 * 有 GROUP BY 时每组一行；空集 COUNT=0、其余为空字段。 */
int exec_aggregate_cb(const char *db_path, txn_t *txn, const stmt_t *st, struct timespec t0,
                      exec_csv_row_cb cb, void *ctx);
int exec_aggregate_cb_mask(const char *db_path, txn_t *txn, const stmt_t *st, struct timespec t0,
                           exec_csv_row_mask_cb cb, void *ctx);

#endif