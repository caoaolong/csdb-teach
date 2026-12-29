#ifndef CACHE_SDS_H
#define CACHE_SDS_H

#include <stddef.h>
#include <stdint.h>

/*
 * 动态字符串（参考 Redis sds 的二进制安全字符串）：
 *   - 头部保存 len / alloc，内容可含 '\0'，所有接口都按长度操作；
 *   - 始终额外保留 1 字节结尾 '\0'，方便打印/日志，但不参与 len；
 *   - alloc 表示 buf 已分配字节数（含结尾 '\0'）。
 * 与 Redis 的差异：这里用独立结构体 + char *buf，而非 sds 的柔性数组头部，
 * 便于对象指针在扩容后保持稳定（客户端输出缓冲、命令参数表直接持有 sds_t *）。
 */
typedef struct sds
{
    size_t len;
    size_t alloc;
    char *buf;
} sds_t;

sds_t *sds_new(const void *init, size_t len);
sds_t *sds_new_len(size_t len);
sds_t *sds_from_cstr(const char *s);
sds_t *sds_dup(const sds_t *s);
void sds_free(sds_t *s);

/* 保证还有 add 字节可写（并保留结尾 '\0'），成功 0 / 失败 -1 */
int sds_reserve(sds_t *s, size_t add);
/* 追加/格式化追加，成功 0 / 失败 -1 */
int sds_cat(sds_t *s, const void *data, size_t n);
int sds_cat_cstr(sds_t *s, const char *str);
int sds_cat_sds(sds_t *s, const sds_t *other);
int sds_cat_printf(sds_t *s, const char *fmt, ...);
/* 覆盖为指定字节串，成功 0 / 失败 -1 */
int sds_set(sds_t *s, const void *data, size_t n);
int sds_clear(sds_t *s);
int sds_truncate(sds_t *s, size_t len);

/* 二进制安全比较（与 Redis sdscmp 一致：先比长度再 memcmp） */
int sds_cmp(const sds_t *a, const sds_t *b);
int sds_eq(const sds_t *a, const sds_t *b);
int sds_eq_cstr(const sds_t *a, const char *str);
int sds_casecmp_cstr(const sds_t *a, const char *lower_cstr);
int sds_eq_case_cstr(const sds_t *a, const char *cstr);

/* 供 list_t / dict_t 直接作为函数指针使用（void * 统一签名） */
void sds_free_ptr(void *p);
int sds_equal_ptr(const void *a, const void *b);
uint64_t sds_hash_ptr(const void *p);
void *sds_dup_ptr(const void *p);

#endif