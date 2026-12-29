#ifndef CACHE_DB_H
#define CACHE_DB_H

#include <stdint.h>

#include "cache_dict.h"
#include "cache_obj.h"

/*
 * 单个逻辑库（参考 Redis db.c）：
 *   - dict：key(sds) -> cache_obj_t*；
 *   - expires：过期字典，key 与主字典共享同一 sds 指针（key_free=NULL），
 *     val 以整数编码保存绝对过期毫秒（0 表示无过期，不写入过期字典）；
 *   - 过期删除采用「惰性 + 定期抽样」：读路径由 server 的 lookup_key_* 调用
 *     cache_db_expire_if_needed，cron 线程调用 cache_db_active_expire_cycle。
 */
typedef struct cache_db
{
    dict_t *dict;
    dict_t *expires;
} cache_db_t;

cache_db_t *cache_db_new(void);
void cache_db_free(cache_db_t *db);

cache_obj_t *cache_db_raw_get(cache_db_t *db, const sds_t *key);
/* 写入新 key（key 不存在）：接管 key 与 obj；返回 1 成功 / -1 失败 */
int cache_db_raw_add(cache_db_t *db, sds_t *key, cache_obj_t *obj);
/* 写入/覆盖 key：接管 key 与 obj；覆盖时释放旧 obj（保留旧 key 与过期时间） */
int cache_db_raw_set(cache_db_t *db, sds_t *key, cache_obj_t *obj);
/* 删除 key（释放 obj、key 与过期项），返回是否存在 */
int cache_db_raw_delete(cache_db_t *db, const sds_t *key);
/* 摘除并返回 obj 所有权（同时移除过期项、释放 key 指针），不存在返回 NULL */
cache_obj_t *cache_db_take(cache_db_t *db, const sds_t *key, uint64_t *expire_out);

/* 过期时间（绝对毫秒），0 表示无过期 */
uint64_t cache_db_get_expire(const cache_db_t *db, const sds_t *key);
int cache_db_set_expire(cache_db_t *db, const sds_t *key, uint64_t when_ms);
int cache_db_remove_expire(cache_db_t *db, const sds_t *key);
unsigned long cache_db_expire_count(const cache_db_t *db);

#endif