#ifndef CACHE_UTIL_H
#define CACHE_UTIL_H

#include <stddef.h>
#include <stdint.h>

#include "cache_sds.h"

/* 毫秒级墙钟时间（Unix 纪元），TTL / 过期字典 / INFO 使用 */
uint64_t cache_mstime(void);
/* 微秒级墙钟时间（TIME 命令） */
uint64_t cache_ustime(void);

/* Redis string2ll 风格严格整数解析：不接受前导空白、'+'、前导零（"0" 除外） */
int cache_string2ll(const char *s, size_t len, long long *out);
int cache_sds_to_ll(const sds_t *s, long long *out);
/* 严格浮点解析：整串必须被完整消费，拒绝前导空白与 NaN */
int cache_string2d(const char *s, size_t len, double *out);
int cache_sds_to_double(const sds_t *s, double *out);
/* 最短往返十进制表示（Redis d2string / addReplyDouble 行为） */
void cache_d2string(char *buf, size_t cap, double value);

/* Redis util.c stringmatchlen 等价实现：* ? [] [^] 与反斜杠转义，二进制安全 */
int cache_stringmatchlen(const unsigned char *pattern, size_t plen,
                         const unsigned char *str, size_t slen, int nocase);
int cache_stringmatch(const sds_t *pattern, const sds_t *str);

/* SHA1（EVAL/EVALSHA 缓存键，参考 Redis sha1.c） */
void cache_sha1(const unsigned char *data, size_t len, unsigned char out[20]);
void cache_sha1_hex(const unsigned char *data, size_t len, char out[41]);
/* 供 SCRIPT LOAD / EVAL 使用的字符串键 */
sds_t *cache_sha1_sds(const sds_t *script);

/* CRC64（快照文件校验和） */
uint64_t cache_crc64(uint64_t crc, const void *data, size_t len);

/* 进程级随机数（Slab/哈希种子/跳表层数/随机选 key） */
void cache_seed_random(void);
uint64_t cache_rand64(void);
uint32_t cache_rand32(void);

/* 带进程级随机种子的 sds 哈希（dict 默认哈希函数） */
uint64_t cache_hash_sds(const void *key);

/* 递归创建目录（mkdir -p），成功 0 / 失败 -1 */
int cache_mkdir_p(const char *path);
int cache_file_exists(const char *path);
int cache_file_size(const char *path, uint64_t *size_out);

#endif