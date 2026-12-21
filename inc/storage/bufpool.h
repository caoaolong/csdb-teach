#ifndef BUFPOOL_H
#define BUFPOOL_H

#include <stdint.h>
#include <stdio.h>

#include "engine.h"
#include "page.h"

/* 进程级缓冲池：所有 pager 句柄共享同一组页帧。
 * 每个页帧记录数据页、最近一次写 redo/落盘的干净基准，以及脏页状态。
 * 写页只改内存并标脏；脏页由淘汰、显式 flush、CHECKPOINT 或进程退出时刷出。
 * 单线程服务（mongoose 串行处理请求），无需锁。 */
#define BUFPOOL_FRAMES 64

typedef struct bufpool_frame
{
    char path[PATH_CAP];
    int in_use;
    int64_t page_no;  /* -1 = 未使用 */
    int dirty;        /* 内存页与磁盘页不一致，需要最终写回 */
    int ref;          /* CLOCK 访问位 */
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