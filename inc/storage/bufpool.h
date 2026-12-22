#ifndef BUFPOOL_H
#define BUFPOOL_H

#include <stdint.h>
#include <stdio.h>

#include "engine.h"
#include "page.h"

/* 进程级缓冲池：所有 pager 句柄共享同一组页帧。
 * 每个页帧记录数据页、最近一次写 redo/落盘的干净基准，以及脏页状态。
 * 写页只改内存并标脏；脏页由淘汰、显式 flush、CHECKPOINT 或进程退出时刷出。
 * 多线程服务下由 engine_gate 串行化访问；等锁线程临时让出闸门时，正在被它使用
 * 的帧通过 pinned 或页锁保护，避免被其它线程淘汰。 */
#define BUFPOOL_FRAMES 64

typedef struct bufpool_frame
{
    char path[PATH_CAP];
    int in_use;
    int64_t page_no;  /* -1 = 未使用 */
    int dirty;        /* 内存页与磁盘页不一致，需要最终写回 */
    int ref;          /* CLOCK 访问位 */
    int pinned;       /* 正在等锁的线程仍持有该帧指针，禁止淘汰 */
    uint32_t txn_id;  /* 最近一次修改该页的事务（0 = 自动提交） */
    int no_redo;      /* 该页修改不记 redo（import 临时库重建） */
    unsigned char data[PAGE_SIZE];
    /* 最近一次写入 redo（或载入/落盘）后的镜像：下一次 redo 差异的基准 */
    unsigned char clean[PAGE_SIZE];
} bufpool_frame_t;

typedef struct bufpool
{
    bufpool_frame_t frames[BUFPOOL_FRAMES];
    int cursor;
    int ready;

    bufpool_frame_t *(*find)(struct bufpool *pool, const char *path, uint32_t page_no);
    bufpool_frame_t *(*acquire)(struct bufpool *pool, const char *path, uint32_t page_no);
    int (*log_frame)(struct bufpool *pool, bufpool_frame_t *fr);
    /* 页帧归属认领（v6.3）：本帧若有尚未写 redo 的脏字节且属于别的事务，
     * 先把它的差异段按原事务 txn_id 写进 REDO_PAGE 并更新 clean，再把帧的
     * 写者切换为 txn_id。必须在修改页字节之前调用，避免同页多事务写入时
     * 差异段被错误归属到最后一个写者。 */
    int (*claim)(struct bufpool *pool, const char *path, uint32_t page_no,
                 uint32_t txn_id);
    int (*log_path)(struct bufpool *pool, const char *path);
    int (*flush_path)(struct bufpool *pool, const char *path);
    int (*dirty_count)(struct bufpool *pool, const char *path);
    int (*flush_batch)(struct bufpool *pool, const char *path, int max_pages,
                       int *remaining_out);
    int (*flush_all)(struct bufpool *pool);
    void (*invalidate)(struct bufpool *pool, const char *path, uint32_t keep_npage,
                       int truncate_only);
} bufpool_t;

/* 进程级默认缓冲池（首次调用时初始化） */
bufpool_t *bufpool_default(void);

#endif