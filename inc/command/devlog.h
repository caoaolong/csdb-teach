#ifndef DEVLOG_H
#define DEVLOG_H

#include <stddef.h>
#include <stdint.h>

/*
 * csdbm 运行模式与开发模式改动摘要。
 *
 * prod（默认）：当前生产行为，不产生任何开发日志/备份。
 * dev：创建 <目标>.csdb-dev/ 目录，包含：
 *   changes.log          改动摘要（JSONL，记录除查询外的全部 SQL）
 *   backups/             危险操作前备份
 *   baseline/<run>/      启动时数据文件基线快照
 *
 * dev 模式下 DELETE/UPDATE/ALTER/DROP TABLE 执行前会导出受影响表的完整
 * 可恢复 SQL（结构 + 数据）；DROP DATABASE 前会复制完整 .csdb 文件。
 * 其余非查询 SQL 也全部记入改动摘要，并给出回滚提示。
 */

#define DEVLOG_MODE_PROD 0
#define DEVLOG_MODE_DEV 1

typedef struct devlog_ctx
{
    int mode;
    int initialized;

    char target[1200];
    char root[1200];
    char summary_path[1200];
    char backup_dir[1200];
    char baseline_dir[1200];
    char run_id[64];

    uint64_t seq;
    void *mu; /* pthread_mutex_t 堆分配，避免头文件把 pthread 依赖带给调用方 */
    void *summary; /* FILE * */

    int (*init)(struct devlog_ctx *self, const char *target, int is_dir);
    void (*close)(struct devlog_ctx *self);
    int (*set_mode_string)(struct devlog_ctx *self, const char *mode);
    int (*backup_table)(struct devlog_ctx *self, const char *db_path, const char *db_name,
                        const char *table, const char *reason,
                        char *backup_out, size_t backup_cap);
    int (*backup_database)(struct devlog_ctx *self, const char *db_path, const char *db_name,
                           const char *reason, char *backup_out, size_t backup_cap);
    void (*record)(struct devlog_ctx *self, const char *db_name, const char *sql,
                   const char *stmt_name, int ok, const char *error,
                   double elapsed_ms, const char *backup, const char *rollback_hint);
} devlog_ctx_t;

extern devlog_ctx_t g_devlog;

/* 兼容入口：内部委托给 g_devlog 的方法 */
int devlog_mode_from_string(const char *s);
void devlog_set_mode(int mode);
int devlog_is_dev(void);
void devlog_module_init(void);
int devlog_init(const char *target, int is_dir);
void devlog_close(void);
void devlog_record(const char *db_name, const char *sql, const char *stmt_name,
                   int ok, const char *error, double elapsed_ms,
                   const char *backup, const char *rollback_hint);
int devlog_backup_table(const char *db_path, const char *db_name, const char *table,
                        const char *reason, char *backup_out, size_t backup_cap);
int devlog_backup_database(const char *db_path, const char *db_name,
                           const char *reason, char *backup_out, size_t backup_cap);
int devlog_stmt_is_query(int stmt_type);
const char *devlog_stmt_name(int stmt_type);

#endif