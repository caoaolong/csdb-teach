#ifndef TXN_H
#define TXN_H

#include <stddef.h>
#include <stdint.h>

#include "engine.h"

/* 显式事务（v6 多活动事务 + 页级锁）：
 *   同一时刻允许最多 TXN_REG_MAX 个事务并行存在（不同会话各持一个 txn_t 句柄）。
 *   事务内修改页时：先请求页级 X 锁（直到 COMMIT/ROLLBACK 释放），
 *   页第一次被改前把整页前像写入本事务的 undo 记录（undo 文件按 txn_id 隔离）。
 *   COMMIT   补齐 redo、写 COMMIT 帧、只清理本事务 undo 并释放锁；不强制刷数据页；
 *   ROLLBACK 用本事务 undo 前像整页还原、按增长起点截断本事务新页、写 ABORT 并释放锁；
 *   进程崩溃：redo_recover 按 txn_id 重放已提交事务、逐个回滚未提交事务。
 */

typedef struct txn txn_t;
typedef struct txn_mgr txn_mgr_t;

typedef struct txn_undo_entry
{
    uint32_t page_no;
    uint16_t kind;   /* 0 = 整页前像；1 = 行片段前像 */
    uint16_t offset; /* 行片段在页内的字节偏移 */
    uint32_t len;    /* 前像字节数 */
    unsigned char *img;
} undo_entry_t;

typedef struct txn_savepoint txn_savepoint_t;

/* 事务对象（方法指针在 txn_begin 中绑定，可按 t->commit(t) 方式调用） */
struct txn
{
    int active;
    uint32_t id;
    uint32_t init_npage;
    int grew;           /* 是否扩展过数据文件 */
    uint32_t grow_npage; /* 首次扩展前的页数：回滚只截断到该页数 */
    char path[PATH_CAP];
    undo_entry_t *undo;
    size_t n;
    size_t cap;
    txn_mgr_t *mgr;
    txn_savepoint_t *savepoints;
    size_t nsavepoints;
    size_t capsavepoints;

    int (*commit)(struct txn *txn);
    int (*rollback)(struct txn *txn);
    int (*capture_page)(struct txn *txn, const char *db_path, uint32_t page_no,
                        const unsigned char *before);
    int (*capture_row)(struct txn *txn, const char *db_path, uint32_t page_no,
                       uint32_t page_off, const unsigned char *before, uint32_t len);
    int (*is_active)(const struct txn *txn);
    uint32_t (*get_id)(const struct txn *txn);
    int (*savepoint)(struct txn *txn, const char *name);
    int (*rollback_to)(struct txn *txn, const char *name);
    int (*release_savepoint)(struct txn *txn, const char *name);
};

/* 开启事务：成功返回 0 且 *out 为句柄（调用方用 txn_commit/txn_rollback 结束并释放）；
 * 活动事务槽位已满返回 1（*out 置 NULL）；IO 错误返回 -1（*out 置 NULL）。 */
int txn_begin(const char *db_path, txn_t **out);

/* 提交：补齐 redo 并写 COMMIT，只清理本事务 undo 并释放本事务锁（不强制刷数据页）。
 * 返回 0 成功；1 句柄无效/事务未激活；-1 IO 错误（事务仍活动，可再 ROLLBACK）。 */
int txn_commit(txn_t *txn);

/* 回滚：用本事务 undo 还原并截断本事务新页，写 ABORT，清理本事务 undo 并释放锁。
 * 返回 0 成功；1 句柄无效/事务未激活；-1 过程中有 IO 错误（句柄仍被释放）。 */
int txn_rollback(txn_t *txn);

/* 句柄是否仍在活动状态（NULL 返回 0） */
int txn_is_active(const txn_t *txn);

/* 事务 id；NULL/未激活返回 0（WAL 帧用它标记归属） */
uint32_t txn_get_id(const txn_t *txn);

/* pager 在某页第一次被标脏时调用，txn 为 pager 绑定的所属事务。
 * before 必须是该页修改前的 PAGE_SIZE 镜像；同一事务内同一页只捕获一次。
 * txn 为 NULL/未激活直接返回 0；WAL 写失败返回 -1（调用方应中止该语句）。 */
int txn_capture_page(txn_t *txn, const char *db_path, uint32_t page_no,
                     const unsigned char *before);

/* 行级前像：页内偏移 page_off 起 len 字节，写入 UNDO_ROW 并 fsync；
 * 同一事务内同一 (page,offset,len) 只捕获一次，回滚时先还原整页再还原行片段。 */
int txn_capture_row(txn_t *txn, const char *db_path, uint32_t page_no,
                    uint32_t page_off, const unsigned char *before, uint32_t len);

/* 保存点：保存点是事务内的命名回滚点，不写独立日志；记录当时的文件页数，
 * 并在此后首次改页时按保存点分别保存该页前像（内存）。
 * 成功返回 0；未激活/名称非法/保存点不存在/数量超限返回 1；IO 错误返回 -1。 */
int txn_savepoint(txn_t *txn, const char *name);
int txn_rollback_to_savepoint(txn_t *txn, const char *name);
int txn_release_savepoint(txn_t *txn, const char *name);

#endif