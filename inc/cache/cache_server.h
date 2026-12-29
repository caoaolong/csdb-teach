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
    unsigned long long dirty;
    time_t lastsave;
    int loading;
    int script_depth;
    int bgsave_active;

    dict_t *pub_channels; /* channel sds -> list_t(cache_client_t*) */
    dict_t *pub_patterns; /* pattern sds -> list_t(cache_client_t*) */
    dict_t *scripts;      /* sha1 hex sds -> script sds */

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

#endif