#include <stdlib.h>
#include <string.h>

#include "cache_obj.h"
#include "cache_util.h"

/* ================= list ================= */

list_t *list_new(void *(*dup)(const void *value), void (*free)(void *value),
                 int (*match)(const void *value, const void *key))
{
    list_t *l = (list_t *)calloc(1, sizeof(list_t));
    if (l == NULL)
    {
        return NULL;
    }
    l->dup = dup;
    l->free = free;
    l->match = match;
    return l;
}

list_t *list_new_sds(void)
{
    return list_new(sds_dup_ptr, sds_free_ptr, sds_equal_ptr);
}

void list_destroy(list_t *list)
{
    if (list == NULL)
    {
        return;
    }
    list_clear(list);
    free(list);
}

void list_clear(list_t *list)
{
    if (list == NULL)
    {
        return;
    }
    list_node_t *n = list->head;
    while (n != NULL)
    {
        list_node_t *next = n->next;
        if (list->free != NULL && n->value != NULL)
        {
            list->free(n->value);
        }
        free(n);
        n = next;
    }
    list->head = list->tail = NULL;
    list->len = 0;
}

list_node_t *list_add_head(list_t *list, void *value)
{
    if (list == NULL)
    {
        return NULL;
    }
    list_node_t *n = (list_node_t *)calloc(1, sizeof(list_node_t));
    if (n == NULL)
    {
        return NULL;
    }
    n->value = value;
    if (list->len == 0)
    {
        list->head = list->tail = n;
        n->prev = n->next = NULL;
    }
    else
    {
        n->prev = NULL;
        n->next = list->head;
        list->head->prev = n;
        list->head = n;
    }
    list->len++;
    return n;
}

list_node_t *list_add_tail(list_t *list, void *value)
{
    if (list == NULL)
    {
        return NULL;
    }
    list_node_t *n = (list_node_t *)calloc(1, sizeof(list_node_t));
    if (n == NULL)
    {
        return NULL;
    }
    n->value = value;
    if (list->len == 0)
    {
        list->head = list->tail = n;
        n->prev = n->next = NULL;
    }
    else
    {
        n->next = NULL;
        n->prev = list->tail;
        list->tail->next = n;
        list->tail = n;
    }
    list->len++;
    return n;
}

list_node_t *list_insert_node(list_t *list, list_node_t *old, void *value, int after)
{
    if (list == NULL || old == NULL)
    {
        return NULL;
    }
    list_node_t *n = (list_node_t *)calloc(1, sizeof(list_node_t));
    if (n == NULL)
    {
        return NULL;
    }
    n->value = value;
    if (after)
    {
        n->prev = old;
        n->next = old->next;
        if (old->next != NULL)
        {
            old->next->prev = n;
        }
        else
        {
            list->tail = n;
        }
        old->next = n;
    }
    else
    {
        n->next = old;
        n->prev = old->prev;
        if (old->prev != NULL)
        {
            old->prev->next = n;
        }
        else
        {
            list->head = n;
        }
        old->prev = n;
    }
    list->len++;
    return n;
}

void list_unlink_node(list_t *list, list_node_t *node)
{
    if (list == NULL || node == NULL)
    {
        return;
    }
    if (node->prev != NULL)
    {
        node->prev->next = node->next;
    }
    else
    {
        list->head = node->next;
    }
    if (node->next != NULL)
    {
        node->next->prev = node->prev;
    }
    else
    {
        list->tail = node->prev;
    }
    node->prev = node->next = NULL;
    list->len--;
    list->head = list->head;
}

void list_del_node(list_t *list, list_node_t *node)
{
    if (list == NULL || node == NULL)
    {
        return;
    }
    list_unlink_node(list, node);
    if (list->free != NULL && node->value != NULL)
    {
        list->free(node->value);
    }
    free(node);
}

list_node_t *list_get(const list_t *list, long index)
{
    if (list == NULL || list->len == 0)
    {
        return NULL;
    }
    if (index < 0)
    {
        index = (long)list->len + index;
    }
    if (index < 0 || (unsigned long)index >= list->len)
    {
        return NULL;
    }
    list_node_t *n;
    if ((unsigned long)index <= list->len / 2)
    {
        n = list->head;
        for (long i = 0; i < index && n != NULL; i++)
        {
            n = n->next;
        }
    }
    else
    {
        n = list->tail;
        for (long i = (long)list->len - 1; i > index && n != NULL; i--)
        {
            n = n->prev;
        }
    }
    return n;
}

list_node_t *list_find(const list_t *list, const void *key)
{
    if (list == NULL || list->match == NULL)
    {
        return NULL;
    }
    list_node_t *n = list->head;
    while (n != NULL)
    {
        if (list->match(n->value, key))
        {
            return n;
        }
        n = n->next;
    }
    return NULL;
}

list_t *list_dup(const list_t *src)
{
    if (src == NULL)
    {
        return NULL;
    }
    list_t *dst = list_new(src->dup, src->free, src->match);
    if (dst == NULL)
    {
        return NULL;
    }
    for (list_node_t *n = src->head; n != NULL; n = n->next)
    {
        void *v = n->value;
        if (src->dup != NULL && v != NULL)
        {
            v = src->dup(v);
            if (v == NULL)
            {
                list_destroy(dst);
                return NULL;
            }
        }
        if (list_add_tail(dst, v) == NULL)
        {
            if (src->free != NULL && v != NULL && src->dup != NULL)
            {
                src->free(v);
            }
            list_destroy(dst);
            return NULL;
        }
    }
    return dst;
}

/* ================= zskiplist / zset ================= */

static int zsl_random_level(void)
{
    int level = 1;
    while ((cache_rand32() & 0xffffu) < (0xffffu / 4) && level < ZSKIPLIST_MAXLEVEL)
    {
        level++;
    }
    return level;
}

static zskiplist_node_t *zsl_create_node(int level, double score, sds_t *ele)
{
    size_t sz = sizeof(zskiplist_node_t) + (size_t)(level - 1) * sizeof(zskiplist_level_t);
    zskiplist_node_t *n = (zskiplist_node_t *)calloc(1, sz);
    if (n == NULL)
    {
        return NULL;
    }
    n->ele = ele;
    n->score = score;
    n->backward = NULL;
    return n;
}

static void zsl_free_node(zskiplist_node_t *n)
{
    if (n == NULL)
    {
        return;
    }
    sds_free(n->ele);
    free(n);
}

zskiplist_t *zsl_create(void)
{
    zskiplist_t *zsl = (zskiplist_t *)calloc(1, sizeof(zskiplist_t));
    if (zsl == NULL)
    {
        return NULL;
    }
    zsl->level = 1;
    zsl->length = 0;
    zsl->header = zsl_create_node(ZSKIPLIST_MAXLEVEL, 0, NULL);
    if (zsl->header == NULL)
    {
        free(zsl);
        return NULL;
    }
    for (int i = 0; i < ZSKIPLIST_MAXLEVEL; i++)
    {
        zsl->header->level[i].forward = NULL;
        zsl->header->level[i].span = 0;
    }
    zsl->header->backward = NULL;
    zsl->tail = NULL;
    return zsl;
}

void zsl_free(zskiplist_t *zsl)
{
    if (zsl == NULL)
    {
        return;
    }
    zskiplist_node_t *n = zsl->header->level[0].forward;
    while (n != NULL)
    {
        zskiplist_node_t *next = n->level[0].forward;
        zsl_free_node(n);
        n = next;
    }
    zsl_free_node(zsl->header);
    free(zsl);
}

zskiplist_node_t *zsl_insert(zskiplist_t *zsl, double score, sds_t *ele)
{
    zskiplist_node_t *update[ZSKIPLIST_MAXLEVEL];
    unsigned long rank[ZSKIPLIST_MAXLEVEL];
    zskiplist_node_t *x = zsl->header;
    for (int i = zsl->level - 1; i >= 0; i--)
    {
        rank[i] = (i == zsl->level - 1) ? 0 : rank[i + 1];
        while (x->level[i].forward != NULL &&
               (x->level[i].forward->score < score ||
                (x->level[i].forward->score == score &&
                 sds_cmp(x->level[i].forward->ele, ele) < 0)))
        {
            rank[i] += x->level[i].span;
            x = x->level[i].forward;
        }
        update[i] = x;
    }
    int level = zsl_random_level();
    if (level > zsl->level)
    {
        for (int i = zsl->level; i < level; i++)
        {
            rank[i] = 0;
            update[i] = zsl->header;
            update[i]->level[i].span = zsl->length;
        }
        zsl->level = level;
    }
    x = zsl_create_node(level, score, ele);
    if (x == NULL)
    {
        sds_free(ele);
        return NULL;
    }
    for (int i = 0; i < level; i++)
    {
        x->level[i].forward = update[i]->level[i].forward;
        update[i]->level[i].forward = x;
        x->level[i].span = update[i]->level[i].span - (rank[0] - rank[i]);
        update[i]->level[i].span = (rank[0] - rank[i]) + 1;
    }
    for (int i = level; i < zsl->level; i++)
    {
        update[i]->level[i].span++;
    }
    x->backward = (update[0] == zsl->header) ? NULL : update[0];
    if (x->level[0].forward != NULL)
    {
        x->level[0].forward->backward = x;
    }
    else
    {
        zsl->tail = x;
    }
    zsl->length++;
    return x;
}

static void zsl_delete_node(zskiplist_t *zsl, zskiplist_node_t *x,
                            zskiplist_node_t **update)
{
    for (int i = 0; i < zsl->level; i++)
    {
        if (update[i]->level[i].forward == x)
        {
            update[i]->level[i].span += x->level[i].span - 1;
            update[i]->level[i].forward = x->level[i].forward;
        }
        else if (update[i]->level[i].span > 0)
        {
            update[i]->level[i].span--;
        }
    }
    if (x->level[0].forward != NULL)
    {
        x->level[0].forward->backward = x->backward;
    }
    else
    {
        zsl->tail = x->backward;
    }
    while (zsl->level > 1 && zsl->header->level[zsl->level - 1].forward == NULL)
    {
        zsl->level--;
    }
    zsl->length--;
}

int zsl_delete(zskiplist_t *zsl, double score, const sds_t *ele)
{
    zskiplist_node_t *update[ZSKIPLIST_MAXLEVEL];
    zskiplist_node_t *x = zsl->header;
    for (int i = zsl->level - 1; i >= 0; i--)
    {
        while (x->level[i].forward != NULL &&
               (x->level[i].forward->score < score ||
                (x->level[i].forward->score == score &&
                 sds_cmp(x->level[i].forward->ele, ele) < 0)))
        {
            x = x->level[i].forward;
        }
        update[i] = x;
    }
    x = x->level[0].forward;
    if (x != NULL && x->score == score && sds_cmp(x->ele, ele) == 0)
    {
        zsl_delete_node(zsl, x, update);
        zsl_free_node(x);
        return 1;
    }
    return 0;
}

unsigned long zsl_get_rank(zskiplist_t *zsl, double score, const sds_t *ele)
{
    unsigned long rank = 0;
    zskiplist_node_t *x = zsl->header;
    for (int i = zsl->level - 1; i >= 0; i--)
    {
        while (x->level[i].forward != NULL &&
               (x->level[i].forward->score < score ||
                (x->level[i].forward->score == score &&
                 sds_cmp(x->level[i].forward->ele, ele) <= 0)))
        {
            rank += x->level[i].span;
            x = x->level[i].forward;
        }
        if (x->ele != NULL && x->score == score && sds_cmp(x->ele, ele) == 0)
        {
            return rank;
        }
    }
    return 0;
}

zskiplist_node_t *zsl_get_element_by_rank(zskiplist_t *zsl, unsigned long rank)
{
    if (rank == 0 || rank > zsl->length)
    {
        return NULL;
    }
    unsigned long traversed = 0;
    zskiplist_node_t *x = zsl->header;
    for (int i = zsl->level - 1; i >= 0; i--)
    {
        while (x->level[i].forward != NULL && traversed + x->level[i].span <= rank)
        {
            traversed += x->level[i].span;
            x = x->level[i].forward;
        }
        if (traversed == rank)
        {
            return x;
        }
    }
    return NULL;
}

zset_t *zset_new(void)
{
    zset_t *zs = (zset_t *)calloc(1, sizeof(zset_t));
    if (zs == NULL)
    {
        return NULL;
    }
    zs->dict = dict_new(cache_hash_sds, sds_equal_ptr, sds_free_ptr, free);
    zs->zsl = zsl_create();
    if (zs->dict == NULL || zs->zsl == NULL)
    {
        if (zs->dict != NULL)
        {
            zs->dict->destroy(zs->dict);
        }
        if (zs->zsl != NULL)
        {
            zsl_free(zs->zsl);
        }
        free(zs);
        return NULL;
    }
    return zs;
}

void zset_free(zset_t *zs)
{
    if (zs == NULL)
    {
        return;
    }
    /* 先释放跳表（释放节点里的 ele 副本），再释放 dict（释放 key 与 double 值） */
    zsl_free(zs->zsl);
    zs->dict->destroy(zs->dict);
    free(zs);
}

int zset_insert(zset_t *zs, sds_t *member, double score)
{
    if (zs == NULL || member == NULL)
    {
        return -1;
    }
    double *cur = (double *)zs->dict->find(zs->dict, member);
    if (cur != NULL)
    {
        double old = *cur;
        *cur = score;
        zsl_delete(zs->zsl, old, member);
        sds_t *dup = sds_dup(member);
        sds_free(member); /* 接管后释放传入 member，dict 保留原 key */
        if (dup == NULL)
        {
            return -1;
        }
        if (zsl_insert(zs->zsl, score, dup) == NULL)
        {
            return -1;
        }
        return 0;
    }
    double *val = (double *)malloc(sizeof(double));
    if (val == NULL)
    {
        sds_free(member);
        return -1;
    }
    *val = score;
    sds_t *dup = sds_dup(member);
    if (dup == NULL)
    {
        free(val);
        sds_free(member);
        return -1;
    }
    if (zs->dict->add(zs->dict, member, val) != 1)
    {
        free(val);
        sds_free(dup);
        sds_free(member);
        return -1;
    }
    if (zsl_insert(zs->zsl, score, dup) == NULL)
    {
        zs->dict->del(zs->dict, member);
        return -1;
    }
    return 1;
}

int zset_remove(zset_t *zs, const sds_t *member)
{
    if (zs == NULL || member == NULL)
    {
        return 0;
    }
    double *val = (double *)zs->dict->find(zs->dict, member);
    if (val == NULL)
    {
        return 0;
    }
    double score = *val;
    zsl_delete(zs->zsl, score, member);
    zs->dict->del(zs->dict, member);
    return 1;
}

int zset_score(zset_t *zs, const sds_t *member, double *out)
{
    if (zs == NULL || member == NULL)
    {
        return 0;
    }
    double *val = (double *)zs->dict->find(zs->dict, member);
    if (val == NULL)
    {
        return 0;
    }
    if (out != NULL)
    {
        *out = *val;
    }
    return 1;
}

unsigned long zset_count(const zset_t *zs)
{
    if (zs == NULL || zs->zsl == NULL)
    {
        return 0;
    }
    return zs->zsl->length;
}

/* ================= robj ================= */

static uint64_t obj_now_lru(void)
{
    return cache_mstime();
}

/* 全局递增的对象实例编号（所有构造路径共用） */
static uint64_t g_obj_uid_seq = 0;

static cache_obj_t *obj_alloc(void)
{
    cache_obj_t *o = (cache_obj_t *)calloc(1, sizeof(cache_obj_t));
    if (o != NULL)
    {
        o->uid = ++g_obj_uid_seq;
    }
    return o;
}

/* ================= stream 对象 ================= */

static void stream_fields_free(int num_fields, sds_t **fields)
{
    if (fields == NULL)
    {
        return;
    }
    if (num_fields > 0)
    {
        for (int i = 0; i < num_fields * 2; i++)
        {
            sds_free(fields[i]);
        }
    }
    free(fields);
}

cache_stream_t *cache_stream_new(void)
{
    return (cache_stream_t *)calloc(1, sizeof(cache_stream_t));
}

void cache_stream_free(cache_stream_t *st)
{
    if (st == NULL)
    {
        return;
    }
    for (size_t i = 0; i < st->len; i++)
    {
        stream_fields_free(st->entries[i].num_fields, st->entries[i].fields);
    }
    free(st->entries);
    free(st);
}

int cache_stream_append(cache_stream_t *st, uint64_t ms, uint64_t seq, int num_fields, sds_t **fields)
{
    if (st == NULL || num_fields < 0 || (num_fields > 0 && fields == NULL))
    {
        stream_fields_free(num_fields, fields);
        return -1;
    }
    if (st->len == st->cap)
    {
        size_t ncap = st->cap == 0 ? 8 : st->cap * 2;
        cache_stream_entry_t *ne = (cache_stream_entry_t *)realloc(
            st->entries, ncap * sizeof(cache_stream_entry_t));
        if (ne == NULL)
        {
            stream_fields_free(num_fields, fields);
            return -1;
        }
        st->entries = ne;
        st->cap = ncap;
    }
    cache_stream_entry_t *e = &st->entries[st->len];
    e->ms = ms;
    e->seq = seq;
    e->num_fields = num_fields;
    e->fields = fields;
    st->len++;
    st->entries_added++;
    if (ms > st->last_ms || (ms == st->last_ms && seq > st->last_seq))
    {
        st->last_ms = ms;
        st->last_seq = seq;
    }
    return 1;
}

cache_stream_t *cache_stream_dup(const cache_stream_t *st)
{
    if (st == NULL)
    {
        return NULL;
    }
    cache_stream_t *dst = cache_stream_new();
    if (dst == NULL)
    {
        return NULL;
    }
    dst->last_ms = st->last_ms;
    dst->last_seq = st->last_seq;
    dst->entries_added = st->entries_added;
    for (size_t i = 0; i < st->len; i++)
    {
        const cache_stream_entry_t *e = &st->entries[i];
        sds_t **fields = NULL;
        if (e->num_fields > 0)
        {
            fields = (sds_t **)calloc((size_t)e->num_fields * 2, sizeof(sds_t *));
            if (fields == NULL)
            {
                cache_stream_free(dst);
                return NULL;
            }
            for (int j = 0; j < e->num_fields * 2; j++)
            {
                fields[j] = sds_dup(e->fields[j]);
                if (fields[j] == NULL)
                {
                    cache_stream_free(dst);
                    stream_fields_free(e->num_fields, fields);
                    return NULL;
                }
            }
        }
        if (cache_stream_append(dst, e->ms, e->seq, e->num_fields, fields) != 1)
        {
            cache_stream_free(dst);
            return NULL;
        }
    }
    return dst;
}

cache_obj_t *cache_obj_new_string(sds_t *value)
{
    cache_obj_t *o = obj_alloc();
    if (o == NULL)
    {
        sds_free(value);
        return NULL;
    }
    o->type = CACHE_OBJ_STRING;
    o->encoding = (value != NULL && value->len <= 44) ? CACHE_ENC_EMBSTR : CACHE_ENC_RAW;
    o->refcount = 1;
    o->lru = obj_now_lru();
    o->ptr.str = value != NULL ? value : sds_new(NULL, 0);
    if (o->ptr.str == NULL)
    {
        free(o);
        return NULL;
    }
    return o;
}

cache_obj_t *cache_obj_new_string_copy(const void *data, size_t len)
{
    sds_t *s = sds_new(data, len);
    if (s == NULL)
    {
        return NULL;
    }
    return cache_obj_new_string(s);
}

cache_obj_t *cache_obj_new_list(void)
{
    cache_obj_t *o = obj_alloc();
    if (o == NULL)
    {
        return NULL;
    }
    o->type = CACHE_OBJ_LIST;
    o->encoding = CACHE_ENC_LIST;
    o->refcount = 1;
    o->lru = obj_now_lru();
    o->ptr.list = list_new_sds();
    if (o->ptr.list == NULL)
    {
        free(o);
        return NULL;
    }
    return o;
}

cache_obj_t *cache_obj_new_hash(void)
{
    cache_obj_t *o = obj_alloc();
    if (o == NULL)
    {
        return NULL;
    }
    o->type = CACHE_OBJ_HASH;
    o->encoding = CACHE_ENC_HT;
    o->refcount = 1;
    o->lru = obj_now_lru();
    o->ptr.hash = dict_new(cache_hash_sds, sds_equal_ptr, sds_free_ptr, sds_free_ptr);
    if (o->ptr.hash == NULL)
    {
        free(o);
        return NULL;
    }
    return o;
}

cache_obj_t *cache_obj_new_set(void)
{
    cache_obj_t *o = obj_alloc();
    if (o == NULL)
    {
        return NULL;
    }
    o->type = CACHE_OBJ_SET;
    o->encoding = CACHE_ENC_HT;
    o->refcount = 1;
    o->lru = obj_now_lru();
    o->ptr.set = dict_new(cache_hash_sds, sds_equal_ptr, sds_free_ptr, NULL);
    if (o->ptr.set == NULL)
    {
        free(o);
        return NULL;
    }
    return o;
}

cache_obj_t *cache_obj_new_zset(void)
{
    cache_obj_t *o = obj_alloc();
    if (o == NULL)
    {
        return NULL;
    }
    o->type = CACHE_OBJ_ZSET;
    o->encoding = CACHE_ENC_SKIPLIST;
    o->refcount = 1;
    o->lru = obj_now_lru();
    o->ptr.zset = zset_new();
    if (o->ptr.zset == NULL)
    {
        free(o);
        return NULL;
    }
    return o;
}

cache_obj_t *cache_obj_new_stream(void)
{
    cache_obj_t *o = obj_alloc();
    if (o == NULL)
    {
        return NULL;
    }
    o->type = CACHE_OBJ_STREAM;
    o->encoding = CACHE_ENC_STREAM;
    o->refcount = 1;
    o->lru = obj_now_lru();
    o->ptr.stream = cache_stream_new();
    if (o->ptr.stream == NULL)
    {
        free(o);
        return NULL;
    }
    return o;
}

void cache_obj_free(cache_obj_t *obj)
{
    if (obj == NULL)
    {
        return;
    }
    switch (obj->type)
    {
    case CACHE_OBJ_STRING:
        sds_free(obj->ptr.str);
        break;
    case CACHE_OBJ_LIST:
        list_destroy(obj->ptr.list);
        break;
    case CACHE_OBJ_HASH:
        obj->ptr.hash->destroy(obj->ptr.hash);
        break;
    case CACHE_OBJ_SET:
        obj->ptr.set->destroy(obj->ptr.set);
        break;
    case CACHE_OBJ_ZSET:
        zset_free(obj->ptr.zset);
        break;
    case CACHE_OBJ_STREAM:
        cache_stream_free(obj->ptr.stream);
        break;
    default:
        break;
    }
    free(obj);
}

static dict_t *dict_dup_sds(dict_t *src, int val_is_sds)
{
    dict_t *dst = dict_new(cache_hash_sds, sds_equal_ptr, sds_free_ptr,
                           val_is_sds ? sds_free_ptr : NULL);
    if (dst == NULL)
    {
        return NULL;
    }
    dict_iter_t it;
    dict_iter_init(src, &it);
    dict_entry_t *de;
    while ((de = dict_iter_next(&it)) != NULL)
    {
        sds_t *k = sds_dup((const sds_t *)de->key);
        if (k == NULL)
        {
            dict_iter_release(&it);
            dst->destroy(dst);
            return NULL;
        }
        void *v = NULL;
        if (val_is_sds)
        {
            v = sds_dup((const sds_t *)de->val);
            if (v == NULL)
            {
                sds_free(k);
                dict_iter_release(&it);
                dst->destroy(dst);
                return NULL;
            }
        }
        if (dst->add(dst, k, v) != 1)
        {
            sds_free(k);
            if (val_is_sds)
            {
                sds_free_ptr(v);
            }
            dict_iter_release(&it);
            dst->destroy(dst);
            return NULL;
        }
    }
    dict_iter_release(&it);
    return dst;
}

cache_obj_t *cache_obj_dup(const cache_obj_t *obj)
{
    if (obj == NULL)
    {
        return NULL;
    }
    switch (obj->type)
    {
    case CACHE_OBJ_STRING:
        return cache_obj_new_string(sds_dup(obj->ptr.str));
    case CACHE_OBJ_LIST:
    {
        cache_obj_t *o = cache_obj_new_list();
        if (o == NULL)
        {
            return NULL;
        }
        list_destroy(o->ptr.list);
        o->ptr.list = list_dup(obj->ptr.list);
        if (o->ptr.list == NULL)
        {
            free(o);
            return NULL;
        }
        return o;
    }
    case CACHE_OBJ_HASH:
    {
        cache_obj_t *o = cache_obj_new_hash();
        if (o == NULL)
        {
            return NULL;
        }
        o->ptr.hash->destroy(o->ptr.hash);
        o->ptr.hash = dict_dup_sds(obj->ptr.hash, 1);
        if (o->ptr.hash == NULL)
        {
            free(o);
            return NULL;
        }
        return o;
    }
    case CACHE_OBJ_SET:
    {
        cache_obj_t *o = cache_obj_new_set();
        if (o == NULL)
        {
            return NULL;
        }
        o->ptr.set->destroy(o->ptr.set);
        o->ptr.set = dict_dup_sds(obj->ptr.set, 0);
        if (o->ptr.set == NULL)
        {
            free(o);
            return NULL;
        }
        return o;
    }
    case CACHE_OBJ_ZSET:
    {
        cache_obj_t *o = cache_obj_new_zset();
        if (o == NULL)
        {
            return NULL;
        }
        for (zskiplist_node_t *n = obj->ptr.zset->zsl->header->level[0].forward; n != NULL;
             n = n->level[0].forward)
        {
            sds_t *m = sds_dup(n->ele);
            if (m == NULL || zset_insert(o->ptr.zset, m, n->score) < 0)
            {
                cache_obj_free(o);
                return NULL;
            }
        }
        return o;
    }
    case CACHE_OBJ_STREAM:
    {
        cache_obj_t *o = cache_obj_new_stream();
        if (o == NULL)
        {
            return NULL;
        }
        cache_stream_free(o->ptr.stream);
        o->ptr.stream = cache_stream_dup(obj->ptr.stream);
        if (o->ptr.stream == NULL)
        {
            free(o);
            return NULL;
        }
        return o;
    }
    default:
        return NULL;
    }
}

const char *cache_obj_type_name(const cache_obj_t *obj)
{
    if (obj == NULL)
    {
        return "none";
    }
    switch (obj->type)
    {
    case CACHE_OBJ_STRING:
        return "string";
    case CACHE_OBJ_LIST:
        return "list";
    case CACHE_OBJ_SET:
        return "set";
    case CACHE_OBJ_ZSET:
        return "zset";
    case CACHE_OBJ_HASH:
        return "hash";
    case CACHE_OBJ_STREAM:
        return "stream";
    default:
        return "none";
    }
}

const char *cache_obj_encoding_name(const cache_obj_t *obj)
{
    if (obj == NULL)
    {
        return "none";
    }
    switch (obj->encoding)
    {
    case CACHE_ENC_EMBSTR:
        return "embstr";
    case CACHE_ENC_RAW:
        return "raw";
    case CACHE_ENC_LIST:
        return "quicklist";
    case CACHE_ENC_HT:
        return "hashtable";
    case CACHE_ENC_SKIPLIST:
        return "skiplist";
    case CACHE_ENC_STREAM:
        return "stream";
    default:
        return "unknown";
    }
}

size_t cache_obj_mem_usage(const cache_obj_t *obj)
{
    if (obj == NULL)
    {
        return 0;
    }
    size_t base = sizeof(cache_obj_t);
    switch (obj->type)
    {
    case CACHE_OBJ_STRING:
        return base + obj->ptr.str->alloc + sizeof(sds_t);
    case CACHE_OBJ_LIST:
    {
        size_t sz = base + sizeof(list_t);
        for (list_node_t *n = obj->ptr.list->head; n != NULL; n = n->next)
        {
            sz += sizeof(list_node_t);
            if (n->value != NULL)
            {
                sds_t *s = (sds_t *)n->value;
                sz += sizeof(sds_t) + s->alloc;
            }
        }
        return sz;
    }
    case CACHE_OBJ_HASH:
    {
        size_t sz = base + sizeof(dict_t);
        dict_iter_t it;
        dict_iter_init(obj->ptr.hash, &it);
        dict_entry_t *de;
        while ((de = dict_iter_next(&it)) != NULL)
        {
            sds_t *k = (sds_t *)de->key;
            sds_t *v = (sds_t *)de->val;
            sz += sizeof(dict_entry_t) + sizeof(sds_t) + k->alloc;
            if (v != NULL)
            {
                sz += sizeof(sds_t) + v->alloc;
            }
        }
        dict_iter_release(&it);
        return sz;
    }
    case CACHE_OBJ_SET:
    {
        size_t sz = base + sizeof(dict_t);
        dict_iter_t it;
        dict_iter_init(obj->ptr.set, &it);
        dict_entry_t *de;
        while ((de = dict_iter_next(&it)) != NULL)
        {
            sds_t *k = (sds_t *)de->key;
            sz += sizeof(dict_entry_t) + sizeof(sds_t) + k->alloc;
        }
        dict_iter_release(&it);
        return sz;
    }
    case CACHE_OBJ_ZSET:
    {
        size_t sz = base + sizeof(zset_t) + sizeof(zskiplist_t);
        for (zskiplist_node_t *n = obj->ptr.zset->zsl->header->level[0].forward; n != NULL;
             n = n->level[0].forward)
        {
            sz += sizeof(zskiplist_node_t) + sizeof(sds_t) + n->ele->alloc + sizeof(double);
        }
        return sz;
    }
    case CACHE_OBJ_STREAM:
    {
        cache_stream_t *st = obj->ptr.stream;
        size_t sz = base + sizeof(cache_stream_t);
        if (st == NULL)
        {
            return sz;
        }
        sz += st->cap * sizeof(cache_stream_entry_t);
        for (size_t i = 0; i < st->len; i++)
        {
            cache_stream_entry_t *e = &st->entries[i];
            sz += (size_t)e->num_fields * 2 * sizeof(sds_t *);
            for (int j = 0; j < e->num_fields * 2; j++)
            {
                sds_t *s = e->fields[j];
                if (s != NULL)
                {
                    sz += sizeof(sds_t) + s->alloc;
                }
            }
        }
        return sz;
    }
    default:
        return base;
    }
}

size_t cache_obj_key_mem_usage(const sds_t *key, const cache_obj_t *obj)
{
    size_t sz = sizeof(dict_entry_t) + 32;
    if (key != NULL)
    {
        sz += sizeof(sds_t) + key->alloc;
    }
    if (obj != NULL)
    {
        sz += cache_obj_mem_usage(obj);
    }
    return sz;
}

void cache_obj_touch(cache_obj_t *obj)
{
    if (obj != NULL)
    {
        obj->lru = obj_now_lru();
    }
}