#ifndef LOCK_H
#define LOCK_H

#include <stdint.h>

/* 页级锁管理器（v6.2，行级锁 MVP + 等锁队列 + 死锁检测）：
 *   - 锁对象是 (db_path, page_no) 页锁或 (db_path, page_no, slot) 行锁，支持 S / X；
 *   - 事务持有锁直到 COMMIT / ROLLBACK（严格 2PL）；自动提交/DDL 的 pager 句柄
 *     向 new_owner() 申请唯一临时 owner，语句结束（pager_close）时只释放自己的锁；
 *   - 冲突时登记等待者并在条件变量上睡眠，同时调用 engine_gate_leave_for_wait()
 *     临时让出存储闸门，使持有锁的会话可继续执行提交/回滚；提交/回滚释放锁时
 *     广播唤醒所有等待者；默认等锁超时 1000ms；
 *   - 等待前建立 wait-for graph（等待者 → 阻塞它的持锁者），若形成环则当前请求者
 *     被选为牺牲者：返回 LOCK_DEADLOCK（3），由上层回滚该会话事务；
 *   - S→X 升级时若仍有其它持有者，同样按死锁冲突处理；
 *   - 页分配使用伪页号 LOCK_PAGE_EXTENT 串行化文件增长。 */
#define LOCK_SHARED 1
#define LOCK_EXCLUSIVE 2

#define LOCK_PAGE_EXTENT 0xFFFFFFFEu
/* 行锁的 slot 取值；页锁使用 LOCK_SLOT_NONE */
#define LOCK_SLOT_NONE 0xFFFFFFFFu

#define LOCK_OK 0
#define LOCK_WAIT_TIMEOUT 2
#define LOCK_DEADLOCK 3

typedef struct lock_mgr lock_mgr_t;

struct lock_mgr
{
    /* 请求页锁：成功 0；等待超时返回 2；检测到死锁返回 3（当前 owner 为牺牲者）；
     * 参数错误返回 -1。last_error 给出原因。
     * 页锁兼容矩阵：页 S 只排斥页 X，与行锁兼容；页 X 排斥该页所有页/行锁。 */
    int (*acquire)(lock_mgr_t *mgr, const char *db_path, uint32_t page_no,
                   uint32_t owner, int mode);
    /* 请求行锁 (db_path, page_no, slot)：
     *   不同 slot 的行锁互相兼容；同 slot 的 S/X 冲突；页 X 与行锁冲突；页 S 与行锁兼容。
     * 返回值同 acquire。 */
    int (*acquire_row)(lock_mgr_t *mgr, const char *db_path, uint32_t page_no,
                       uint16_t slot, uint32_t owner, int mode);
    /* 释放某个 owner（事务 id 或 pager 临时 owner）持有的全部锁，并唤醒等待者 */
    void (*release_owner)(lock_mgr_t *mgr, uint32_t owner);
    /* 只释放某个 owner 在某库路径上的锁，并唤醒等待者 */
    void (*release_owner_path)(lock_mgr_t *mgr, uint32_t owner, const char *db_path);
    /* 分配非事务 pager 使用的唯一 owner（非 0） */
    uint32_t (*new_owner)(lock_mgr_t *mgr);
    /* 当前持有锁条目数 / 正在等待的请求数 */
    int (*held_count)(const lock_mgr_t *mgr);
    int (*waiter_count)(const lock_mgr_t *mgr);
    /* 查询某页上除 owner 外是否还有持锁者（1 有，0 无） */
    int (*has_other_holder)(const lock_mgr_t *mgr, const char *db_path,
                            uint32_t page_no, uint32_t owner);
    /* 查询某页是否被“正在等锁的事务”持有（缓冲池淘汰保护用：只保护已让出闸门的等待者页帧） */
    int (*has_any_holder)(const lock_mgr_t *mgr, const char *db_path,
                          uint32_t page_no);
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