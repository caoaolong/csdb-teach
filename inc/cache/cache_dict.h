#ifndef CACHE_DICT_H
#define CACHE_DICT_H

#include <stddef.h>
#include <stdint.h>

/*
 * 哈希表（参考 Redis dict.c）：
 *   - 链地址法，桶数组大小始终为 2 的幂；
 *   - 两张表 ht[0] / ht[1] 支持渐进式 rehash（rehashidx 记录已迁移到的桶）；
 *   - dictScan 采用 Redis dictScan 的反向二进制游标算法，rehash 期间也不漏 key；
 *   - 哈希/比较/释放函数作为方法指针直接保存在 dict_t 内（不额外定义函数指针别名），
 *     构造时由 dict_new 填好。
 */
typedef struct dict_entry dict_entry_t;
struct dict_entry
{
    void *key;
    void *val;
    dict_entry_t *next;
};

typedef struct dict_ht
{
    dict_entry_t **table;
    unsigned long size;
    unsigned long sizemask;
    unsigned long used;
} dict_ht_t;

typedef struct dict dict_t;

struct dict
{
    uint64_t (*hash)(const void *key);
    int (*key_equal)(const void *a, const void *b);
    void (*key_free)(void *key);
    void (*val_free)(void *val);

    dict_ht_t ht[2];
    long rehashidx; /* -1 表示未 rehash */
    unsigned long iterators;

    /* ---- 方法 ---- */
    void *(*find)(dict_t *d, const void *key);
    dict_entry_t *(*find_entry)(dict_t *d, const void *key);
    int (*add)(dict_t *d, void *key, void *val);  /* key 已存在返回 0，不接管 key/val */
    int (*put)(dict_t *d, void *key, void *val);  /* 接管 key/val：新增返回 1，替换返回 0，失败 -1 */
    int (*del)(dict_t *d, const void *key);       /* 删除并释放 key/val，返回 1/0 */
    dict_entry_t *(*unlink)(dict_t *d, const void *key); /* 摘除但不释放，返回 entry（调用者处理） */
    void (*entry_free)(dict_t *d, dict_entry_t *de);     /* 释放已摘除/未入表的 entry 及其 key/val */
    void (*clear)(dict_t *d);
    void (*destroy)(dict_t *d);
    unsigned long (*count)(const dict_t *d);
    int (*rehash)(dict_t *d, int n);
    void (*rehash_ms)(dict_t *d, int ms);
    unsigned long (*scan)(dict_t *d, unsigned long cursor,
                          void (*fn)(void *priv, dict_entry_t *de), void *priv);
    dict_entry_t *(*random)(dict_t *d);
};

dict_t *dict_new(uint64_t (*hash)(const void *key),
                 int (*key_equal)(const void *a, const void *b),
                 void (*key_free)(void *key),
                 void (*val_free)(void *val));

/* 便捷构造：sds key；val_free 由调用方指定（可为 NULL） */
dict_t *dict_new_sds(void (*val_free)(void *val));

/* 迭代器：遍历期间暂停渐进式 rehash（iterators++） */
typedef struct dict_iter
{
    dict_t *d;
    long index;
    int table;
    dict_entry_t *entry;
    int active;
} dict_iter_t;

void dict_iter_init(dict_t *d, dict_iter_t *it);
dict_entry_t *dict_iter_next(dict_iter_t *it);
void dict_iter_release(dict_iter_t *it);

int dict_is_rehashing(const dict_t *d);

#endif