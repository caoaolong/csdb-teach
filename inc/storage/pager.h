#ifndef PAGER_H
#define PAGER_H

#include <stdint.h>

#include "bufpool.h"
#include "engine.h"
#include "page.h"

typedef struct pager pager_t;
typedef struct txn txn_t;
typedef bufpool_frame_t pager_frame_t;

/* 页管理器对象（方法指针在 pager_open_txn / pager_create 中绑定，可按 pg->get(pg, ...) 方式调用） */
struct pager
{
    FILE *fp;
    int writable;
    txn_t *txn; /* 所属事务（可 NULL）：标脏时交给它捕获撤销前像 */
    int no_redo; /* 1 = 不写 redo（import 重建临时库时用，完成后原子替换/重置日志） */
    int no_lock; /* 1 = 跳过页锁（回滚/保存点还原时由事务自身持锁） */
    int nowait;  /* 1 = 锁冲突立即失败（SQL NOWAIT：不让出闸门等待） */
    uint32_t lock_owner; /* 非事务句柄（自动提交/DDL）的唯一临时锁所有者 */
    uint32_t npage;
    int cursor; /* 兼容字段（缓存淘汰游标已迁到全局缓冲池） */
    char path[PATH_CAP];
    bufpool_t *pool; /* 进程级共享缓冲池 */

    void (*close)(struct pager *pg);
    void (*disable_redo)(struct pager *pg);
    int (*get)(struct pager *pg, uint32_t page_no, unsigned char **page_out);
    int (*mark_dirty)(struct pager *pg, uint32_t page_no);
    /* 显式请求页级 X 锁（修改页内容前调用；事务持锁到 COMMIT/ROLLBACK） */
    int (*lock_x)(struct pager *pg, uint32_t page_no);
    /* 显式请求行级 S/X 锁 (page_no, slot)；事务持锁到 COMMIT/ROLLBACK */
    int (*lock_row)(struct pager *pg, uint32_t page_no, uint16_t slot, int mode);
    /* 行级改写：只取行 X 锁，不取页 X 锁；只记录该行片段 undo（UNDO_ROW） */
    int (*write_row)(struct pager *pg, uint32_t page_no, uint16_t slot,
                     uint32_t page_off, const void *buf, size_t len);
    /* 回滚行片段前像：页内偏移 page_off 起覆盖 len 字节并标脏 */
    int (*restore_row)(struct pager *pg, uint32_t page_no, uint32_t page_off,
                       const unsigned char *image, uint32_t len);
    int (*flush)(struct pager *pg);
    /* 只为脏页写 REDO_PAGE（fsync），不把数据页写回磁盘；用于语句结束/提交前 */
    int (*log_dirty)(struct pager *pg);
    int (*ensure)(struct pager *pg, uint32_t page_count);
    int (*grow)(struct pager *pg, uint32_t *page_out);
    int (*init_page)(struct pager *pg, uint32_t page_no, uint16_t type, uint16_t level);
    int (*restore_page)(struct pager *pg, uint32_t page_no, const unsigned char *image);
    uint32_t (*get_npage)(const struct pager *pg);
    int (*read)(struct pager *pg, int64_t off, void *buf, size_t len);
    int (*write)(struct pager *pg, int64_t off, const void *buf, size_t len);
};

/* 打开已有库：writable=0 只读，1 可读写。失败返回 NULL。 */
pager_t *pager_open(const char *path, int writable);

/* 同上，并把 pager 绑定到所属事务：页第一次标脏时由它捕获撤销前像。
 * txn 可为 NULL（自动提交/只读路径）。 */
pager_t *pager_open_txn(const char *path, int writable, txn_t *txn);

/* 创建/截断为新库（可写），至少 1 页。失败返回 NULL。 */
pager_t *pager_create(const char *path);

void pager_close(pager_t *pg);

/* import 等“整库重建后再原子替换”的路径可关闭 redo 记录，避免逐页 fsync 日志；
 * 调用方负责在成功后重置日志。 */
void pager_disable_redo(pager_t *pg);

/* 取页：*page_out 指向缓存中的 PAGE_SIZE 缓冲（调用方勿 free）。 */
int pager_get(pager_t *pg, uint32_t page_no, unsigned char **page_out);

int pager_mark_dirty(pager_t *pg, uint32_t page_no);
int pager_lock_x(pager_t *pg, uint32_t page_no);
int pager_lock_row(pager_t *pg, uint32_t page_no, uint16_t slot, int mode);
int pager_write_row(pager_t *pg, uint32_t page_no, uint16_t slot,
                    uint32_t page_off, const void *buf, size_t len);
int pager_restore_row(pager_t *pg, uint32_t page_no, uint32_t page_off,
                      const unsigned char *image, uint32_t len);

/* 刷脏页并 fsync（日志写 REDO_PAGE 后写数据页） */
int pager_flush(pager_t *pg);

/* 只为脏页写 REDO_PAGE（fsync），不把数据页写回磁盘（语句结束/提交前用） */
int pager_log_dirty(pager_t *pg);

/* 路径级操作：供 CHECKPOINT / 事务提交与截断使用（不依赖 pager 句柄） */
int pager_log_path(const char *db_path);   /* 脏页写 REDO_PAGE，不写数据页 */
int pager_flush_path(const char *db_path); /* 脏页写 REDO_PAGE + 写数据页并 fsync */
int pager_dirty_count(const char *db_path);
/* 每批最多刷 max_pages 个脏页；*remaining_out 返回剩余脏页数 */
int pager_flush_path_batch(const char *db_path, int max_pages, int *remaining_out);

/* 确保文件至少有 page_count 页（不足则扩零页） */
int pager_ensure(pager_t *pg, uint32_t page_count);

/* 在文件尾追加一页（全零），返回新页号 */
int pager_grow(pager_t *pg, uint32_t *page_out);

/* 初始化一页的页头（类型 / 层级），页体清零并标脏 */
int pager_init_page(pager_t *pg, uint32_t page_no, uint16_t type, uint16_t level);

/* 用整页镜像覆盖缓存页并标脏（事务回滚还原用；校验和在 flush 时重算） */
int pager_restore_page(pager_t *pg, uint32_t page_no, const unsigned char *image);

uint32_t pager_npage(const pager_t *pg);

/* 按绝对偏移读写（行不跨页时 len 落在单页内） */
int pager_read(pager_t *pg, int64_t off, void *buf, size_t len);
int pager_write(pager_t *pg, int64_t off, const void *buf, size_t len);

#endif
