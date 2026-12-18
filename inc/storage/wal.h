#ifndef WAL_H
#define WAL_H

#include <stdint.h>

/* 预写日志（v4.1，v4.6 起事务 id 由调用方显式传入，不再有进程级全局）：
 * 物理字节日志 + 事务标记 + 页级撤销前像。
 *
 * frame = 公共头 32B + payload；文件为 <库.csdb>-wal，与主文件同目录。
 * 公共头 reserved 字段存事务 id（0 表示非事务帧/自动提交）。
 *
 * 帧类型：
 *   CELL/HEAD/ROW  重做用的新值（物理覆盖，幂等）
 *   CHECKPOINT     此前的帧已落盘，恢复可跳过
 *   BEGIN          事务开始，payload=u32 起始页数（回滚时截断新页）
 *   COMMIT         事务提交点
 *   ABORT          事务回滚完成
 *   UNDO_PAGE      某页首次被改前的整页前像（4096B，off=页起始）
 */
void derive_wal_path(const char *db_path, char *out, unsigned long cap);

/* 追加一条日志并 fsync（调用方决定顺序）。
 * txn_id 来自 txn_get_id(txn)，自动提交语句传 0。 */
int wal_cell(const char *db_path, uint32_t txn_id, int64_t off,
             const void *data, unsigned long len);
/* 表元数据块正文：落到该表元数据页的页体（56 字节） */
int wal_head(const char *db_path, uint32_t txn_id, uint32_t meta_page,
             const void *hdr, unsigned long len);
int wal_row(const char *db_path, uint32_t txn_id, int64_t off, const void *row);
int wal_checkpoint(const char *db_path);

/* 事务帧 */
int wal_begin(const char *db_path, uint32_t txn_id, uint32_t npage_before);
int wal_commit(const char *db_path, uint32_t txn_id);
int wal_abort(const char *db_path, uint32_t txn_id);
/* 页前像：page_no 对应整页 PAGE_SIZE 字节 */
int wal_undo_page(const char *db_path, uint32_t txn_id, uint32_t page_no,
                  const void *page_image);

/* 启动恢复：已提交事务重做，未提交事务用 UNDO_PAGE 回退 */
int wal_recover(const char *db_path);

/* 把数据文件截断到 npage 页（回滚时丢弃事务新增长的页） */
int wal_truncate_db(const char *db_path, uint32_t npage);

#endif