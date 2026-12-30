#ifndef CACHE_OBJ_H
#define CACHE_OBJ_H

#include <stddef.h>
#include <stdint.h>

#include "cache_dict.h"
#include "cache_sds.h"

/* ============ 通用双端链表（参考 Redis adlist） ============ */
typedef struct list_node
{
    struct list_node *prev;
    struct list_node *next;
    void *value;
} list_node_t;

typedef struct list
{
    list_node_t *head;
    list_node_t *tail;
    unsigned long len;
    /* 回调直接作为结构体成员，不定义额外函数指针别名 */
    void *(*dup)(const void *value);
    void (*free)(void *value);
    int (*match)(const void *value, const void *key);
} list_t;

list_t *list_new(void *(*dup)(const void *value), void (*free)(void *value),
                  int (*match)(const void *value, const void *key));
/* sds 值专用链表（dup=sds_dup, free=sds_free, match=sds_eq） */
list_t *list_new_sds(void);
void list_destroy(list_t *list);
list_node_t *list_add_head(list_t *list, void *value);
list_node_t *list_add_tail(list_t *list, void *value);
list_node_t *list_insert_node(list_t *list, list_node_t *old, void *value, int after);
void list_del_node(list_t *list, list_node_t *node);
void list_unlink_node(list_t *list, list_node_t *node);
list_node_t *list_get(const list_t *list, long index);
list_node_t *list_find(const list_t *list, const void *key);
list_t *list_dup(const list_t *src);
void list_clear(list_t *list);

/* ============ 跳表 + 有序集合（参考 Redis t_zset.c zskiplist） ============ */
#define ZSKIPLIST_MAXLEVEL 32

typedef struct zskiplist_level
{
    struct zskiplist_node *forward;
    unsigned long span;
} zskiplist_level_t;

typedef struct zskiplist_node
{
    sds_t *ele;
    double score;
    struct zskiplist_node *backward;
    zskiplist_level_t level[1]; /* 实际按 level 个数分配 */
} zskiplist_node_t;

typedef struct zskiplist
{
    zskiplist_node_t *header;
    zskiplist_node_t *tail;
    unsigned long length;
    int level;
} zskiplist_t;

typedef struct zset
{
    dict_t *dict;       /* member sds -> double*（堆上分数） */
    zskiplist_t *zsl;   /* 按 (score, member) 排序 */
} zset_t;

zskiplist_t *zsl_create(void);
void zsl_free(zskiplist_t *zsl);
zskiplist_node_t *zsl_insert(zskiplist_t *zsl, double score, sds_t *ele);
int zsl_delete(zskiplist_t *zsl, double score, const sds_t *ele);
unsigned long zsl_get_rank(zskiplist_t *zsl, double score, const sds_t *ele);
zskiplist_node_t *zsl_get_element_by_rank(zskiplist_t *zsl, unsigned long rank);

zset_t *zset_new(void);
void zset_free(zset_t *zs);
/* 接管 member 所有权；返回 1 新增 / 0 更新 / -1 失败 */
int zset_insert(zset_t *zs, sds_t *member, double score);
int zset_remove(zset_t *zs, const sds_t *member);
int zset_score(zset_t *zs, const sds_t *member, double *out);
unsigned long zset_count(const zset_t *zs);

/* ============ Stream 对象（简化版：有序条目数组） ============ */
typedef struct cache_stream_entry
{
    uint64_t ms;
    uint64_t seq;
    int num_fields; /* field-value 对数量 */
    sds_t **fields; /* 2*num_fields 个 sds，field/value 交替 */
} cache_stream_entry_t;

typedef struct cache_stream
{
    cache_stream_entry_t *entries;
    size_t len;
    size_t cap;
    uint64_t last_ms;
    uint64_t last_seq;
    uint64_t entries_added;
} cache_stream_t;

cache_stream_t *cache_stream_new(void);
void cache_stream_free(cache_stream_t *st);
/* 追加一条记录：接管 fields 数组与其中所有 sds 的所有权（失败时也会释放） */
int cache_stream_append(cache_stream_t *st, uint64_t ms, uint64_t seq, int num_fields, sds_t **fields);
cache_stream_t *cache_stream_dup(const cache_stream_t *st);

/* ============ 值对象（参考 Redis robj） ============ */
#define CACHE_OBJ_STRING 0
#define CACHE_OBJ_LIST 1
#define CACHE_OBJ_SET 2
#define CACHE_OBJ_ZSET 3
#define CACHE_OBJ_HASH 4
#define CACHE_OBJ_STREAM 5

#define CACHE_ENC_EMBSTR 0
#define CACHE_ENC_RAW 1
#define CACHE_ENC_LIST 2
#define CACHE_ENC_HT 3
#define CACHE_ENC_SKIPLIST 4
#define CACHE_ENC_STREAM 5

typedef struct cache_obj
{
    unsigned char type;
    unsigned char encoding;
    int refcount;
    uint64_t lru; /* 最近访问时间（毫秒），用于 OBJECT IDLETIME / 近似 LRU */
    uint64_t uid; /* 实例唯一编号：内存计量据此区分“原地修改”与“对象替换” */
    union
    {
        sds_t *str;
        list_t *list;
        dict_t *hash;
        dict_t *set;
        zset_t *zset;
        cache_stream_t *stream;
    } ptr;
} cache_obj_t;

cache_obj_t *cache_obj_new_string(sds_t *value);
cache_obj_t *cache_obj_new_string_copy(const void *data, size_t len);
cache_obj_t *cache_obj_new_list(void);
cache_obj_t *cache_obj_new_hash(void);
cache_obj_t *cache_obj_new_set(void);
cache_obj_t *cache_obj_new_zset(void);
cache_obj_t *cache_obj_new_stream(void);
void cache_obj_free(cache_obj_t *obj);
cache_obj_t *cache_obj_dup(const cache_obj_t *obj);
const char *cache_obj_type_name(const cache_obj_t *obj);
const char *cache_obj_encoding_name(const cache_obj_t *obj);
size_t cache_obj_mem_usage(const cache_obj_t *obj);
/* 一个顶层 key 的估算内存：字典项 + key sds + 值对象 */
size_t cache_obj_key_mem_usage(const sds_t *key, const cache_obj_t *obj);
void cache_obj_touch(cache_obj_t *obj);

#endif