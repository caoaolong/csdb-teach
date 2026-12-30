#ifndef CACHE_PERSIST_H
#define CACHE_PERSIST_H

#include "cache_server.h"

/*
 * 持久化（参考 Redis rdb.c / aof.c 的职责划分）：
 *   - cache.rdb：简化的二进制快照（CSDBRDB1 头 + SELECTDB/EXPIRE_MS/TYPE/EOF + CRC64）；
 *     SAVE 同步写临时文件后原子替换，BGSAVE 先在锁内序列化到内存再由后台线程落盘；
 *   - cache.aof：追加写 RESP 命令（SELECT/写命令），启动时按 RESP 重放；
 *     BGREWRITEAOF 按当前数据集生成等价写命令重写文件。
 * 默认 appendonly yes（appendfsync everysec），README 中说明与 Redis 默认配置的差异。
 */
int cache_persist_rdb_save(cache_server_t *s, int background);
int cache_persist_rdb_load(cache_server_t *s);
/* 把当前数据集序列化为 CSDBRDB1 格式内存快照（调用者持有全局锁；失败返回 NULL） */
sds_t *cache_persist_rdb_serialize(cache_server_t *s);
/* 从内存缓冲加载 CSDBRDB1 快照（全量复制用；调用者负责先清空旧数据） */
int cache_persist_rdb_load_buffer(cache_server_t *s, const unsigned char *data, size_t len);
int cache_persist_aof_rewrite(cache_server_t *s);
int cache_persist_aof_load(cache_server_t *s);
void cache_persist_aof_feed(cache_server_t *s, int dbidx, int argc, sds_t **argv);
void cache_persist_aof_open(cache_server_t *s);

#endif