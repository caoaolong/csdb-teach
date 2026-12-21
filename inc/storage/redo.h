#ifndef REDO_H
#define REDO_H

#include <stdint.h>

/* Redo 日志（v5，对齐 MySQL InnoDB 的 Redo/Undo 分离）：
 *
 * 文件 <库>.csdb-redo：只记物理页变更（页级差异字节段），用于崩溃重做。
 *   文件头 32B：magic "CSDBREDO" / version / base_lsn（压缩后的逻辑起点）
 *   记录头 40B：magic / version / type / len / txn_id / lsn / off
 *   LSN（uint64_t）是逻辑字节位置：记录结束处的逻辑偏移，= base_lsn + (文件偏移 - 32)
 *   记录类型：REDO_PAGE（页差异）/ TXN_BEGIN / TXN_COMMIT / TXN_ABORT /
 *             TXN_GROW（事务首次扩展文件页，负载为增长起始页号）/ CHECKPOINT
 *
 * 多活动事务（v6）：TXN_BEGIN/COMMIT/ABORT 按 txn_id 配对，日志可交错；
 * 恢复时逐个识别已提交/未提交事务，未提交事务按 undo 前像回滚，
 * 并只截断确实由未提交事务扩展出的页（TXN_GROW 记录的增长起点）。
 *
 * 写入协议：flush 数据页前先追加 REDO_PAGE 并 fsync；checkpoint 时先刷完脏页，
 * 再写 CHECKPOINT 记录，并在无活动事务时压缩日志（重置 base_lsn 并截断文件）。
 */
#define REDO_MAGIC "CSDBREDO"
#define REDO_MAGIC_LEN 8
#define REDO_HDR_SIZE 32
#define REDO_REC_HDR_SIZE 40

#define REDO_PAGE 1u
#define REDO_TXN_BEGIN 2u
#define REDO_TXN_COMMIT 3u
#define REDO_TXN_ABORT 4u
#define REDO_CHECKPOINT 5u
#define REDO_TXN_GROW 6u

/* 由数据文件路径推导 Redo / Undo 日志路径：x.csdb -> x.csdb-redo / x.csdb-undo */
void derive_redo_path(const char *db_path, char *out, unsigned long cap);
void derive_undo_path(const char *db_path, char *out, unsigned long cap);

/* 追加一条物理页重做记录：before 为干净镜像，after 为改后页，内部取差异字节段。
 * 成功返回 0 并写 *lsn_out（页的新 page_lsn）；失败返回 1。 */
int redo_append_page(const char *db_path, uint32_t txn_id, uint32_t page_no,
                     const unsigned char *before, const unsigned char *after,
                     uint64_t *lsn_out);

/* 事务标记（写入 redo 并 fsync）：成功 0，失败 1 */
int redo_txn_begin(const char *db_path, uint32_t txn_id, uint32_t init_npage);
int redo_txn_commit(const char *db_path, uint32_t txn_id);
int redo_txn_abort(const char *db_path, uint32_t txn_id);
/* 事务首次扩展文件页：记录增长起始页号（rollback/恢复只截断该事务新分配的页） */
int redo_txn_grow(const char *db_path, uint32_t txn_id, uint32_t grow_npage);

/* 检查点：分批刷出该库全部脏页（每批有限页数并按 WAL 先写 redo），
 * 追加 CHECKPOINT 记录；无活动事务且无剩余脏页时压缩 redo
 * （base_lsn=检查点 LSN，截断日志）并清空 undo 文件。 */
int redo_checkpoint(const char *db_path);

/* 阈值触发 checkpoint：脏页数或 redo 日志大小超过阈值且当前无活动事务时执行；
 * COMMIT / 自动提交语句结束后调用，平时不刷数据页。成功/无需触发返回 0，失败 1。 */
int redo_maybe_checkpoint(const char *db_path);

/* 重建数据文件后重置两条日志（import 原子替换成功后调用） */
int redo_reset_db(const char *db_path);

/* 启动恢复：校验库文件版本，重放最后一个检查点之后的 REDO_PAGE，
 * 用 undo 日志回滚未提交事务、截断新页，最后封口并压缩日志。成功 0，失败 1。 */
int redo_recover(const char *db_path);

#endif
