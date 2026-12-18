#ifndef TXN_H
#define TXN_H

#include <stddef.h>
#include <stdint.h>

#include "engine.h"

/* 显式事务（v4.6 会话化：事务状态收进 txn_t 对象，不再用文件级全局变量）。
 *
 * 模型：每条写语句仍即时刷数据页并写 WAL，但事务内不打 CHECKPOINT；
 * 页第一次被改前由 pager 钩子把整页前像交给所属事务对象（内存一份 + WAL UNDO_PAGE 一份）。
 *   COMMIT   写 COMMIT 帧并 checkpoint，此前的修改全部生效；
 *   ROLLBACK 用内存前像整页还原、截断新页，再写 ABORT + checkpoint；
 *   进程崩溃在 COMMIT 前：重启 redo_recover 按 undo 前像完成同样的回退。
 *
 * 教学版同一时刻仍只允许一个活动事务（txn_begin 会拒绝第二个），
 * 但“哪个会话持有事务”由调用方保存句柄（见 serve_exec.c 的会话表）。
 */

typedef struct txn txn_t;
typedef struct txn_mgr txn_mgr_t;

typedef struct txn_undo_entry
{
    uint32_t page_no;
    unsigned char *img; /* PAGE_SIZE 字节修改前镜像 */
} undo_entry_t;

typedef struct txn_savepoint txn_savepoint_t;

/* 事务对象（方法指针在 txn_begin 中绑定，可按 t->commit(t) 方式调用） */
struct txn
{
    int active;
    uint32_t id;
    uint32_t init_npage;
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
    int (*is_active)(const struct txn *txn);
    uint32_t (*get_id)(const struct txn *txn);
    int (*savepoint)(struct txn *txn, const char *name);
    int (*rollback_to)(struct txn *txn, const char *name);
    int (*release_savepoint)(struct txn *txn, const char *name);
};

/* 开启事务：成功返回 0 且 *out 为句柄（调用方用 txn_commit/txn_rollback 结束并释放）；
 * 已有活动事务返回 1（*out 置 NULL）；IO 错误返回 -1（*out 置 NULL）。 */
int txn_begin(const char *db_path, txn_t **out);

/* 提交：写 COMMIT + CHECKPOINT，清空前像并释放句柄。
 * 返回 0 成功；1 句柄无效/事务未激活；-1 IO 错误（事务仍活动，可再 ROLLBACK）。 */
int txn_commit(txn_t *txn);

/* 回滚：还原所有已捕获页并截断事务新页，写 ABORT + CHECKPOINT，释放句柄。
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

/* 保存点：保存点是事务内的命名回滚点，不写独立日志；记录当时的文件页数，
 * 并在此后首次改页时按保存点分别保存该页前像（内存）。
 * 成功返回 0；未激活/名称非法/保存点不存在/数量超限返回 1；IO 错误返回 -1。 */
int txn_savepoint(txn_t *txn, const char *name);
int txn_rollback_to_savepoint(txn_t *txn, const char *name);
int txn_release_savepoint(txn_t *txn, const char *name);

#endif