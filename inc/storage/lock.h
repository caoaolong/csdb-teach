#ifndef LOCK_H
#define LOCK_H

#include <stdint.h>

/* 页级锁管理器（v6，教学版 2PL）：
 *   - 锁对象是 (db_path, page_no)，支持共享锁 S / 排他锁 X；
 *   - 事务持有锁直到 COMMIT / ROLLBACK（严格 2PL）；自动提交语句使用 owner=0，
 *     在语句结束（pager_close）时释放；
 *   - 等锁超时默认 100ms，可通过 set_timeout_ms 调整；单线程服务下等锁期间
 *     无法处理其它会话的提交请求，因此冲突请求最终会超时返回“锁等待超时”，
 *     调用方可待持有者提交/回滚后重试；
 *   - 页分配使用伪页号 LOCK_PAGE_EXTENT 串行化“事务增长文件页”，避免并发
 *     rollback 截断误删其它事务新分配的页。
 */
#define LOCK_SHARED 1
#define LOCK_EXCLUSIVE 2

#define LOCK_PAGE_EXTENT 0xFFFFFFFEu

#define LOCK_OK 0
#define LOCK_WAIT_TIMEOUT 2

typedef struct lock_mgr lock_mgr_t;

struct lock_mgr
{
    /* 请求锁：成功 0；冲突并等待超时返回 2（last_error 给出原因）；参数错误返回 -1。 */
    int (*acquire)(lock_mgr_t *mgr, const char *db_path, uint32_t page_no,
                   uint32_t owner, int mode);
    /* 释放某个 owner（事务 id 或 0）持有的全部锁 */
    void (*release_owner)(lock_mgr_t *mgr, uint32_t owner);
    /* 只释放某个 owner 在某库路径上的锁 */
    void (*release_owner_path)(lock_mgr_t *mgr, uint32_t owner, const char *db_path);
    /* 当前持有锁条目数 / 正在等待的请求数 */
    int (*held_count)(const lock_mgr_t *mgr);
    int (*waiter_count)(const lock_mgr_t *mgr);
    /* 查询某页上除 owner 外是否还有持锁者（1 有，0 无） */
    int (*has_other_holder)(const lock_mgr_t *mgr, const char *db_path,
                            uint32_t page_no, uint32_t owner);
    void (*set_timeout_ms)(lock_mgr_t *mgr, int ms);
    int (*get_timeout_ms)(const lock_mgr_t *mgr);
    void (*reset)(lock_mgr_t *mgr);
    const char *(*last_error)(const lock_mgr_t *mgr);
    void (*clear_error)(lock_mgr_t *mgr);
};

/* 进程级默认锁管理器 */
lock_mgr_t *lock_mgr_default(void);

/* 便捷函数：默认锁管理器上的操作 */
const char *lock_mgr_last_error(void);
void lock_mgr_clear_error(void);

#endif