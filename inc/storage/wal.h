#ifndef WAL_H
#define WAL_H

#include <stdint.h>

/* 预写日志：redo-only，物理字节覆盖，保证幂等重放。
 * frame = 公共头 32B + payload；文件为 <库.csdb>-wal，与主文件同目录。 */
void derive_wal_path(const char *db_path, char *out, unsigned long cap);

/* 追加一条日志并 fsync（调用方决定顺序） */
int wal_cell(const char *db_path, int64_t off, const void *data, unsigned long len);
/* 表元数据块正文：落到该表元数据页的页体（56 字节） */
int wal_head(const char *db_path, uint32_t meta_page, const void *hdr, unsigned long len);
int wal_row(const char *db_path, int64_t off, const void *row);
int wal_checkpoint(const char *db_path);

/* 启动恢复：重放最后一个 CHECKPOINT 之后的 frame */
int wal_recover(const char *db_path);

#endif
