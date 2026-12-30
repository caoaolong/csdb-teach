#ifndef CACHE_SERVER_H
#define CACHE_SERVER_H

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "cache_db.h"
#include "cache_obj.h"
#include "cache_resp.h"
#include "cache_sds.h"

#define CACHE_DEFAULT_DBS 16
#define CACHE_MAX_DBS 64

/* client->flags */
#define CACHE_CLIENT_MULTI 0x01
#define CACHE_CLIENT_DIRTY_CAS 0x02
#define CACHE_CLIENT_DIRTY_EXEC 0x04
#define CACHE_CLIENT_CLOSE_AFTER_REPLY 0x08
#define CACHE_CLIENT_IN_EXEC 0x10
#define CACHE_CLIENT_REPLICA 0x20 /* 该连接是下游副本（PSYNC 握手完成） */
#define CACHE_CLIENT_MASTER 0x40   /* 该连接/伪客户端用于应用主库复制流（免只读限制、不再向外传播） */

/* appendfsync 取值 */
#define CACHE_AOF_FSYNC_NO 0
#define CACHE_AOF_FSYNC_EVERYSEC 1
#define CACHE_AOF_FSYNC_ALWAYS 2

#define CACHE_SERVER_VERSION "7.0.0"

typedef struct cache_server cache_server_t;
typedef struct cache_client cache_client_t;

typedef struct cache_multi_cmd
{
    int argc;
    sds_t **argv;
} cache_multi_cmd_t;

struct cache_client
{
    cache_server_t *server;
    int fd;
    unsigned long id;
    char name[64];
    int db;
    int resp; /* 2 或 3 */
    int authenticated;
    sds_t *out; /* 输出缓冲 */
    resp_writer_t w;
    resp_reader_t reader;

    int flags;
    int sub_count; /* 订阅的频道 + 模式数 */
    list_t *channels;
    list_t *patterns;

    cache_multi_cmd_t *multi;
    int multi_len;
    int multi_cap;

    sds_t **watch_keys;
    int *watch_dbs;
    int watch_len;
    int watch_cap;

    uint64_t created_ms;
    uint64_t last_cmd_ms;
    pthread_mutex_t out_mu;
    struct cache_client *prev;
    struct cache_client *next;
    int in_client_list;

    /* 下游副本连接（CACHE_CLIENT_REPLICA）状态 */
    int repl_online;
    int repl_listening_port;
    long long repl_ack_offset;
    long long repl_sent_offset;
    uint64_t repl_last_ack_ms;
    int repl_syncing; /* 全量同步后台发送中（尚未 online） */

    /* 普通客户端最近一次写命令后的复制偏移（WAIT 使用） */
    long long last_write_offset;
};

struct cache_server
{
    int port;
    char host[64];
    char target_path[1024];
    char dir[1024]; /* 缓存数据目录：默认 <target>.redis */
    char rdb_path[1200];
    char aof_path[1200];

    int dbnum;
    cache_db_t **dbs;

    /* ---- 配置 ---- */
    int appendonly;
    int appendfsync;
    char dbfilename[128];
    char appendfilename[128];
    char requirepass[128];
    long long maxmemory;
    char maxmemory_policy[32];
    int maxmemory_samples;
    char save_points[128];
    int timeout_sec;

    /* ---- 运行时 ---- */
    pthread_mutex_t lock;
    pthread_cond_t block_cv;
    int stop;
    int listen_fd;
    pthread_t accept_thread;
    pthread_t cron_thread;
    int threads_running;

    cache_client_t *clients;
    unsigned long next_client_id;
    int connected_clients;
    int blocked_clients;
    uint64_t start_time_ms;
    uint64_t stat_connections;
    uint64_t stat_commands;
    uint64_t stat_hits;
    uint64_t stat_misses;
    uint64_t stat_expired;
    uint64_t stat_evicted;
    unsigned long long used_memory;
    unsigned long long used_memory_peak;
    int evicting;
    unsigned long long dirty;
    time_t lastsave;
    int loading;
    int script_depth;
    int bgsave_active;

    dict_t *pub_channels; /* channel sds -> list_t(cache_client_t*) */
    dict_t *pub_patterns; /* pattern sds -> list_t(cache_client_t*) */
    dict_t *scripts;      /* sha1 hex sds -> script sds */

    /* ---- 主从复制（master 角色状态） ---- */
    char repl_id[41];                /* 本节点 replication ID（40 位十六进制） */
    long long master_repl_offset;    /* 复制流偏移：master 为已产出字节数，replica 为已应用字节数 */
    sds_t *repl_backlog;             /* 环形积压缓冲（简化为线性缓冲 + 头部裁剪） */
    long long repl_backlog_first_offset;
    long long repl_backlog_size;
    int repl_selected_db;            /* 复制流最近一次 SELECT 的库号，-1 表示尚未发送 */
    struct cache_repl_sync_job *repl_sync_jobs; /* 正在后台发送全量快照的副本任务链 */

    /* ---- 主从复制（replica 角色状态） ---- */
    int repl_mode;                   /* 1 = 本节点是副本 */
    char master_host[128];
    int master_port;
    int repl_epoch;                  /* 每次 REPLICAOF 变更自增，用于让旧复制线程退出 */
    char master_repl_id[41];         /* 主库的 replid（PSYNC 部分重传使用） */
    int master_link_status;          /* 1 = 与主库连接正常 */
    int master_sync_in_progress;
    uint64_t master_last_io_ms;
    int replica_read_only;
    char masterauth[128];
    int repl_thread_running;

    /* AOF */
    FILE *aof;
    int aof_selected_db;
    int aof_fsync_dirty;

    /* 命令传播覆盖（特殊命令改写为确定性命令，例如 EXPIRE -> PEXPIREAT） */
    sds_t **prop_argv;
    int prop_argc;
    int prop_dbidx;

    /* ---- 方法 ---- */
    int (*init)(cache_server_t *self, const char *target_path, const char *cache_dir, int port);
    int (*listen)(cache_server_t *self);
    int (*run)(cache_server_t *self);
    void (*destroy)(cache_server_t *self);
    int (*dispatch)(cache_server_t *self, cache_client_t *c, int argc, sds_t **argv);

    cache_obj_t *(*lookup_key_read)(cache_server_t *self, int dbidx, const sds_t *key);
    cache_obj_t *(*lookup_key_write)(cache_server_t *self, int dbidx, const sds_t *key);
    int (*expire_if_needed)(cache_server_t *self, int dbidx, const sds_t *key);
    int (*db_add)(cache_server_t *self, int dbidx, sds_t *key, cache_obj_t *obj);
    int (*db_set)(cache_server_t *self, int dbidx, sds_t *key, cache_obj_t *obj);
    int (*db_delete)(cache_server_t *self, int dbidx, const sds_t *key);
    cache_obj_t *(*db_take)(cache_server_t *self, int dbidx, const sds_t *key, uint64_t *expire_out);
    void (*touch_key)(cache_server_t *self, int dbidx, const sds_t *key);
    void (*touch_all_keys)(cache_server_t *self, int dbidx);
    void (*notify_blocked)(cache_server_t *self);

    /* 内存计量与淘汰 */
    void (*memory_add)(cache_server_t *self, size_t bytes);
    void (*memory_sub)(cache_server_t *self, size_t bytes);
    void (*memory_recount)(cache_server_t *self);
    int (*evict_if_needed)(cache_server_t *self);

    /* 复制：把一条写命令（含 SELECT 前缀）写入积压缓冲并广播给在线副本 */
    void (*repl_feed)(cache_server_t *self, int dbidx, int argc, sds_t **argv);

    void (*prop_begin)(cache_server_t *self, int dbidx);
    void (*prop_add)(cache_server_t *self, const char *arg);
    void (*prop_add_ll)(cache_server_t *self, long long v);
    void (*prop_add_sds)(cache_server_t *self, const sds_t *arg);

    int (*rdb_save)(cache_server_t *self, int background);
    int (*rdb_load)(cache_server_t *self);
    int (*aof_rewrite)(cache_server_t *self);
    int (*aof_load)(cache_server_t *self);
    void (*aof_feed)(cache_server_t *self, int dbidx, int argc, sds_t **argv);
    void (*aof_open)(cache_server_t *self);
};

cache_server_t *cache_server_new(void);
/* 进程级默认缓存服务：启动 TCP 监听 + 接受线程 + cron 线程，成功 0 / 失败 -1 */
int cache_server_start(const char *target_path, const char *cache_dir, int port);
cache_server_t *cache_server_default(void);
/* 阻塞直到缓存服务停止（仅缓存/MySQL 服务模式使用） */
void cache_server_wait(void);
/* 停止并释放进程级默认缓存服务（可重复调用） */
void cache_server_stop(void);

/* 客户端工具（server.c 内部与命令层共用） */
void cache_client_reply_error(cache_client_t *c, const char *fmt, ...);
void cache_client_send_push(cache_client_t *target, const void *data, size_t len);
/* maxmemory-policy 名称是否受支持 */
int cache_evict_policy_valid(const char *policy);

/* ---------- 复制公共辅助（cache_server.c / cache_repl.c / cache_replica.c 共用） ---------- */
/* 生成 40 位十六进制 replication ID */
void cache_repl_generate_id(char out[41]);
/* 把一条命令按 RESP 数组编码追加到 buf */
void cache_repl_append_cmd(sds_t *buf, int argc, sds_t **argv);
/* 一条命令按 RESP 数组编码后的字节数 */
long long cache_repl_cmd_bytes(int argc, sds_t **argv);

#endif