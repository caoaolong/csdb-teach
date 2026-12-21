#ifndef GATE_H
#define GATE_H

/* 进程级存储闸门（v6.1 多线程服务）：
 *   - 所有存储引擎调用（解析后的执行、分页器/缓冲池/事务/日志/锁表）必须先进入闸门；
 *   - 闸门保证共享状态（缓冲池帧、事务登记表、redo/undo 文件、锁表）同一时刻只有一个
 *     请求在操作，避免给每个模块分别加锁；
 *   - 等锁时调用 engine_gate_leave_for_wait() 临时让出闸门，使持有锁的会话可以提交或
 *     回滚并释放锁；被唤醒后 engine_gate_reenter_after_wait() 重新拿回闸门。
 *   - 闸门只允许单层进入（服务端每个工作线程处理一条 SQL 期间持有）。 */

void engine_gate_enter(void);
void engine_gate_leave(void);
void engine_gate_leave_for_wait(void);
void engine_gate_reenter_after_wait(void);

#endif