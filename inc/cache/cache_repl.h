#ifndef CACHE_REPL_H
#define CACHE_REPL_H

#include "cache_server.h"

/* 后台全量同步任务：在锁外发送快照，并把期间产生的复制流暂存到 pending */
typedef struct cache_repl_sync_job
{
    cache_server_t *s;
    int fd;                 /* 副本 socket（POSIX 下为 dup 的句柄） */
    int close_fd;           /* 结束时是否需要关闭 fd */
    unsigned long client_id; /* 对应 cache_client_t::id */
    sds_t *snapshot;        /* 待发送的 CSDBRDB1 快照 */
    sds_t *pending;         /* 快照发送期间新产生的复制流 */
    long long start_offset; /* 快照对应的复制偏移 */
    char replid[41];
    struct cache_repl_sync_job *next;
} cache_repl_sync_job_t;

/* 副本侧复制线程入口（由 server_run 启动） */
void *cache_replica_thread_main(void *arg);

/* 主库：把一条复制流追加到所有正在全量同步任务的 pending 队列（调用者持有 s->lock） */
void cache_repl_sync_queue(cache_server_t *s, const char *buf, size_t len);

/* 主库：向所有副本（含同步中）注入 REPLCONF GETACK，要求立即回报 ACK（调用者持有 s->lock） */
void cache_repl_request_ack(cache_server_t *s);

/* 副本配置持久化（<cache_dir>/replica.conf）：REPLICAOF 时写入、NO ONE 时删除 */
void cache_repl_persist_config(cache_server_t *s);
/* 启动时读取 replica.conf 恢复主从关系 */
void cache_repl_load_config(cache_server_t *s);

#endif