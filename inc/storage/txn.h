#ifndef TXN_H
#define TXN_H

#include <stdint.h>

/* 显式事务（教学版，单连接/全局同时只允许一个活动事务）。
 *
 * 模型：每条写语句仍即时刷数据页并写 WAL，但事务内不打 CHECKPOINT；
 * 页第一次被改前由 pager 钩子把整页前像交给本模块（内存一份 + WAL UNDO_PAGE 一份）。
 *   COMMIT   写 COMMIT 帧并 checkpoint，此前的修改全部生效；
 *   ROLLBACK 用内存前像整页还原、截断新页，再写 ABORT + checkpoint；
 *   进程崩溃在 COMMIT 前：重启 wal_recover 用 UNDO_PAGE 完成同样的回退。
 */

/* 开启事务；已有活动事务时返回 1，IO 错误返回 -1 */
int txn_begin(const char *db_path);

/* 提交：写 COMMIT + CHECKPOINT，清空前像 */
int txn_commit(const char *db_path);

/* 回滚：还原所有已捕获页并截断事务新页，写 ABORT + CHECKPOINT */
int txn_rollback(const char *db_path);

int txn_active(void);
uint32_t txn_id(void);

/* pager 在某页第一次被标脏时调用。
 * before 必须是该页修改前的 PAGE_SIZE 镜像；同一事务内同一页只捕获一次。
 * 非活动事务直接返回 0；WAL 写失败返回 -1（调用方应中止该语句）。 */
int txn_capture_page(const char *db_path, uint32_t page_no,
                     const unsigned char *before);

#endif
