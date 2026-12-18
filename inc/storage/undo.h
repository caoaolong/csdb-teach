#ifndef UNDO_H
#define UNDO_H

#include <stdint.h>

/* Undo 日志（v5）：<库>.csdb-undo，只保存未提交事务的整页前像。
 *   UNDO_PAGE 记录 = 32B 记录头 + PAGE_SIZE 字节页镜像；同一事务内同一页只记一次。
 *   页被修改前必须先落盘 undo（fsync），提交/回滚/检查点后整体清空。
 *   崩溃恢复时按记录逆序还原未提交事务改过的页。 */
#define UNDO_MAGIC "CSDBUNDO"
#define UNDO_MAGIC_LEN 8
#define UNDO_HDR_SIZE 32
#define UNDO_REC_HDR_SIZE 32

#define UNDO_PAGE 1u

typedef struct
{
    uint32_t type;     /* UNDO_PAGE */
    uint32_t txn_id;   /* 所属事务 */
    uint32_t page_no;  /* 页号 */
    uint32_t len;      /* 镜像字节数（PAGE_SIZE） */
    uint64_t lsn;      /* 预留 */
    uint64_t reserved;
} undo_rec_t;

_Static_assert(sizeof(undo_rec_t) == UNDO_REC_HDR_SIZE, "undo record header must be 32 bytes");

/* 追加一页前像并 fsync。成功 0，失败 1。 */
int undo_append(const char *db_path, uint32_t txn_id, uint32_t page_no,
                const unsigned char *image);

/* 清空 undo 文件（只保留 32B 文件头）。成功 0，失败 1。 */
int undo_reset(const char *db_path);

#endif
