#ifndef CACHE_CMD_H
#define CACHE_CMD_H

#include <stddef.h>

#include "cache_server.h"

/*
 * Redis 风格命令表与分发（参考 Redis server.c redisCommandTable + processCommand）：
 *   - 每个命令文件导出一张 cache_cmd_def_t 表（以 name=NULL 结尾），
 *     cache_cmd.c 汇总查找、校验参数个数、处理 MULTI 队列与订阅模式限制；
 *   - 命令执行后对带 CMD_WRITE 的命令写入 AOF（除非 CMD_NO_AOF）；
 *     需要改写传播内容的命令（EXPIRE、SPOP、EVAL 等）通过 server->prop_* 覆盖。
 */
#define CMD_WRITE 0x01u
#define CMD_READONLY 0x02u
#define CMD_ADMIN 0x04u
#define CMD_NO_SPACE 0x08u
#define CMD_NOSCRIPT 0x10u
#define CMD_NO_AOF 0x20u
#define CMD_ALLOW_SUB 0x40u
#define CMD_CTRL 0x80u
/* 命令自行维护内存计量（如 FLUSHDB 整体重建、EVAL 由内层 redis.call 逐条计量） */
#define CMD_NO_MEMTRACK 0x100u

typedef struct cache_cmd_def
{
    const char *name;
    int arity; /* >0 精确 argc（含命令名）；<0 至少 -arity */
    unsigned int flags;
    void (*proc)(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv);
} cache_cmd_def_t;

extern const cache_cmd_def_t cache_cmd_table_core[];
extern const cache_cmd_def_t cache_cmd_table_keys[];
extern const cache_cmd_def_t cache_cmd_table_coll[];
extern const cache_cmd_def_t cache_cmd_table_admin[];
extern const cache_cmd_def_t cache_cmd_table_repl[];
extern const cache_cmd_def_t cache_cmd_table_ext[];

const cache_cmd_def_t *cache_cmd_lookup(const sds_t *name);
int cache_cmd_dispatch(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv);
int cache_cmd_run(cache_server_t *s, cache_client_t *c, const cache_cmd_def_t *cmd,
                  int argc, sds_t **argv);

/* 命令公共辅助：错误回复 / 参数解析 */
void cache_reply_wrongtype(cache_client_t *c);
void cache_reply_syntax(cache_client_t *c);
void cache_reply_arity(cache_client_t *c, const char *name);
/* 解析严格整数；失败时已向客户端写错误并返回 0 */
int cache_arg_ll(cache_client_t *c, const sds_t *arg, long long *out);
int cache_arg_double(cache_client_t *c, const sds_t *arg, double *out);
int cache_arg_timeout(cache_client_t *c, const sds_t *arg, double *out);
/* 校验对象类型：obj 为 NULL 或类型匹配返回 1；否则写 WRONGTYPE 返回 0 */
int cache_check_type(cache_client_t *c, const cache_obj_t *obj, int type);

/* 多批量回复 ZSET WITHSCORES（RESP2 扁平数组 / RESP3 嵌套二元数组） */
void cache_reply_zset_begin(cache_client_t *c, long count, int withscores);
void cache_reply_zset_item(cache_client_t *c, const sds_t *member, double score, int withscores);

#endif