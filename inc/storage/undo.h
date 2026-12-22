#ifndef UNDO_H
#define UNDO_H

#include <stdint.h>

/* Undo 日志（v5）：<库>.csdb-undo，保存未提交事务的整页前像。
 *   UNDO_PAGE 记录 = 32B 记录头（含 txn_id） + PAGE_SIZE 字节页镜像；
 *   同一事务内同一页只记一次。
 *   页被修改前必须先落盘 undo（fsync）。
 *   多活动事务（v6）下 undo 文件按 txn_id 隔离：事务提交/回滚只清理自己的记录
 *   （undo_remove_txn），其它活动事务的前像保留；无活动事务的检查点才整体清空。
 *   崩溃恢复时按记录逆序还原所有未提交事务改过的页。 */
#define UNDO_MAGIC "CSDBUNDO"
#define UNDO_MAGIC_LEN 8
#define UNDO_HDR_SIZE 32
#define UNDO_REC_HDR_SIZE 32

#define UNDO_PAGE 1u
#define UNDO_ROW 2u

typedef struct
{
    uint32_t type;     /* UNDO_PAGE / UNDO_ROW */
    uint32_t txn_id;   /* 所属事务 */
    uint32_t page_no;  /* 页号 */
    uint32_t len;      /* 载荷字节数：UNDO_PAGE=PAGE_SIZE；UNDO_ROW=行片段字节数 */
    uint64_t lsn;      /* UNDO_ROW: 页内偏移；UNDO_PAGE: 预留 */
    uint64_t reserved;
} undo_rec_t;

_Static_assert(sizeof(undo_rec_t) == UNDO_REC_HDR_SIZE, "undo record header must be 32 bytes");

/* 追加一页前像并 fsync。成功 0，失败 1。 */
int undo_append(const char *db_path, uint32_t txn_id, uint32_t page_no,
                const unsigned char *image);

/* 追加一段行前像（页内偏移 page_off，长度 len）并 fsync。成功 0，失败 1。 */
int undo_append_row(const char *db_path, uint32_t txn_id, uint32_t page_no,
                    uint32_t page_off, const void *bytes, uint32_t len);

/* 清空 undo 文件（只保留 32B 文件头）。成功 0，失败 1。 */
int undo_reset(const char *db_path);

/* 只删除某个事务的 undo 记录，保留其它活动事务的记录。
 * 成功 0，失败 1。 */
int undo_remove_txn(const char *db_path, uint32_t txn_id);

#endif
