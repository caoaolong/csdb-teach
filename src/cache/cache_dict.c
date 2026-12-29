#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "cache_dict.h"
#include "cache_sds.h"
#include "cache_util.h"

/* ---------- 基础哈希表实现（对应 Redis dict.c） ---------- */

static void dict_reset_ht(dict_ht_t *ht)
{
    ht->table = NULL;
    ht->size = 0;
    ht->sizemask = 0;
    ht->used = 0;
}

static int dict_expand(dict_t *d, unsigned long size)
{
    if (size < 4)
    {
        size = 4;
    }
    unsigned long realsize = 4;
    while (realsize < size)
    {
        if (realsize > ((unsigned long)-1) / 2)
        {
            return -1;
        }
        realsize *= 2;
    }
    if (realsize == d->ht[0].size)
    {
        return 0;
    }
    dict_ht_t nht;
    nht.table = (dict_entry_t **)calloc(realsize, sizeof(dict_entry_t *));
    if (nht.table == NULL)
    {
        return -1;
    }
    nht.size = realsize;
    nht.sizemask = realsize - 1;
    nht.used = 0;
    if (d->ht[0].table == NULL)
    {
        d->ht[0] = nht;
    }
    else
    {
        d->ht[1] = nht;
        d->rehashidx = 0;
    }
    return 0;
}

static void dict_finish_rehash(dict_t *d)
{
    free(d->ht[0].table);
    d->ht[0] = d->ht[1];
    dict_reset_ht(&d->ht[1]);
    d->rehashidx = -1;
}

static int dict_rehash_step(dict_t *d)
{
    if (d->rehashidx == -1)
    {
        return 1;
    }
    if (d->iterators > 0)
    {
        return 1; /* 有迭代器时暂停 rehash */
    }
    if (d->ht[0].table == NULL || d->ht[0].used == 0)
    {
        dict_finish_rehash(d);
        return 1;
    }
    /* 跳过空桶，一次至少迁移一个非空桶（对应 Redis _dictRehashStep） */
    while ((unsigned long)d->rehashidx < d->ht[0].size &&
           d->ht[0].table[d->rehashidx] == NULL)
    {
        d->rehashidx++;
    }
    if ((unsigned long)d->rehashidx >= d->ht[0].size)
    {
        dict_finish_rehash(d);
        return 1;
    }
    dict_entry_t *de = d->ht[0].table[d->rehashidx];
    d->ht[0].table[d->rehashidx] = NULL;
    while (de != NULL)
    {
        dict_entry_t *next = de->next;
        unsigned long h = d->hash(de->key) & d->ht[1].sizemask;
        de->next = d->ht[1].table[h];
        d->ht[1].table[h] = de;
        d->ht[0].used--;
        d->ht[1].used++;
        de = next;
    }
    d->rehashidx++;
    if (d->ht[0].used == 0)
    {
        dict_finish_rehash(d);
    }
    return 1;
}

static void dict_maybe_resize(dict_t *d)
{
    if (d->rehashidx != -1)
    {
        return;
    }
    if (d->iterators > 0)
    {
        return;
    }
    if (d->ht[0].used >= d->ht[0].size)
    {
        dict_expand(d, d->ht[0].used * 2);
    }
}

static void dict_rehash_all_if_needed(dict_t *d)
{
    if (d->rehashidx != -1)
    {
        while (d->rehashidx != -1)
        {
            dict_rehash_step(d);
        }
    }
}

static dict_entry_t *dict_lookup_raw(dict_t *d, const void *key, uint64_t hash)
{
    if (d->ht[0].table == NULL)
    {
        return NULL;
    }
    dict_entry_t *de = d->ht[0].table[hash & d->ht[0].sizemask];
    while (de != NULL)
    {
        if (d->key_equal(de->key, key))
        {
            return de;
        }
        de = de->next;
    }
    if (d->rehashidx != -1)
    {
        de = d->ht[1].table[hash & d->ht[1].sizemask];
        while (de != NULL)
        {
            if (d->key_equal(de->key, key))
            {
                return de;
            }
            de = de->next;
        }
    }
    return NULL;
}

static void *dict_find(dict_t *d, const void *key)
{
    if (d == NULL || key == NULL)
    {
        return NULL;
    }
    if (d->rehashidx != -1 && d->iterators == 0)
    {
        dict_rehash_step(d);
    }
    uint64_t h = d->hash(key);
    dict_entry_t *de = dict_lookup_raw(d, key, h);
    return de != NULL ? de->val : NULL;
}

static dict_entry_t *dict_find_entry(dict_t *d, const void *key)
{
    if (d == NULL || key == NULL)
    {
        return NULL;
    }
    uint64_t h = d->hash(key);
    return dict_lookup_raw(d, key, h);
}

static int dict_insert_raw(dict_t *d, dict_entry_t *de, uint64_t hash, int allow_resize)
{
    if (allow_resize && d->rehashidx == -1)
    {
        dict_maybe_resize(d);
    }
    if (d->rehashidx != -1)
    {
        dict_rehash_step(d);
    }
    int table = (d->rehashidx != -1) ? 1 : 0;
    unsigned long idx = hash & d->ht[table].sizemask;
    de->next = d->ht[table].table[idx];
    d->ht[table].table[idx] = de;
    d->ht[table].used++;
    return 0;
}

static int dict_add(dict_t *d, void *key, void *val)
{
    if (d == NULL || key == NULL)
    {
        return -1;
    }
    uint64_t h = d->hash(key);
    if (dict_lookup_raw(d, key, h) != NULL)
    {
        return 0;
    }
    if (d->ht[0].table == NULL)
    {
        if (dict_expand(d, 4) != 0)
        {
            return -1;
        }
    }
    dict_entry_t *de = (dict_entry_t *)malloc(sizeof(dict_entry_t));
    if (de == NULL)
    {
        return -1;
    }
    de->key = key;
    de->val = val;
    de->next = NULL;
    dict_insert_raw(d, de, h, 1);
    return 1;
}

static void dict_entry_free(dict_t *d, dict_entry_t *de)
{
    if (de == NULL)
    {
        return;
    }
    if (d->key_free != NULL && de->key != NULL)
    {
        d->key_free(de->key);
    }
    if (d->val_free != NULL && de->val != NULL)
    {
        d->val_free(de->val);
    }
    free(de);
}

static int dict_put(dict_t *d, void *key, void *val)
{
    if (d == NULL || key == NULL)
    {
        return -1;
    }
    uint64_t h = d->hash(key);
    dict_entry_t *exist = dict_lookup_raw(d, key, h);
    if (exist != NULL)
    {
        if (d->key_free != NULL && key != exist->key)
        {
            d->key_free(key);
        }
        if (d->val_free != NULL && exist->val != NULL && exist->val != val)
        {
            d->val_free(exist->val);
        }
        exist->val = val;
        return 0;
    }
    if (d->ht[0].table == NULL)
    {
        if (dict_expand(d, 4) != 0)
        {
            if (d->key_free != NULL)
            {
                d->key_free(key);
            }
            if (d->val_free != NULL && val != NULL)
            {
                d->val_free(val);
            }
            return -1;
        }
    }
    dict_entry_t *de = (dict_entry_t *)malloc(sizeof(dict_entry_t));
    if (de == NULL)
    {
        if (d->key_free != NULL)
        {
            d->key_free(key);
        }
        if (d->val_free != NULL && val != NULL)
        {
            d->val_free(val);
        }
        return -1;
    }
    de->key = key;
    de->val = val;
    de->next = NULL;
    dict_insert_raw(d, de, h, 1);
    return 1;
}

static dict_entry_t *dict_unlink(dict_t *d, const void *key)
{
    if (d == NULL || key == NULL || d->ht[0].table == NULL)
    {
        return NULL;
    }
    uint64_t h = d->hash(key);
    for (int table = 0; table < 2; table++)
    {
        if (d->ht[table].table == NULL)
        {
            continue;
        }
        unsigned long idx = h & d->ht[table].sizemask;
        dict_entry_t **pp = &d->ht[table].table[idx];
        while (*pp != NULL)
        {
            dict_entry_t *de = *pp;
            if (d->key_equal(de->key, key))
            {
                *pp = de->next;
                d->ht[table].used--;
                de->next = NULL;
                if (d->rehashidx != -1 && d->ht[0].used == 0)
                {
                    dict_rehash_all_if_needed(d);
                }
                return de;
            }
            pp = &de->next;
        }
        if (d->rehashidx == -1)
        {
            break; /* 未 rehash 时只有表 0 */
        }
    }
    return NULL;
}

static int dict_del(dict_t *d, const void *key)
{
    if (d == NULL || key == NULL)
    {
        return 0;
    }
    if (d->rehashidx != -1 && d->iterators == 0)
    {
        dict_rehash_step(d);
    }
    dict_entry_t *de = dict_unlink(d, key);
    if (de == NULL)
    {
        return 0;
    }
    dict_entry_free(d, de);
    return 1;
}

static void dict_clear(dict_t *d)
{
    if (d == NULL)
    {
        return;
    }
    if (d->ht[0].table != NULL)
    {
        for (unsigned long i = 0; i < d->ht[0].size; i++)
        {
            dict_entry_t *de = d->ht[0].table[i];
            while (de != NULL)
            {
                dict_entry_t *next = de->next;
                dict_entry_free(d, de);
                de = next;
            }
        }
        free(d->ht[0].table);
    }
    if (d->ht[1].table != NULL)
    {
        for (unsigned long i = 0; i < d->ht[1].size; i++)
        {
            dict_entry_t *de = d->ht[1].table[i];
            while (de != NULL)
            {
                dict_entry_t *next = de->next;
                dict_entry_free(d, de);
                de = next;
            }
        }
        free(d->ht[1].table);
    }
    dict_reset_ht(&d->ht[0]);
    dict_reset_ht(&d->ht[1]);
    d->rehashidx = -1;
}

static void dict_destroy(dict_t *d)
{
    if (d == NULL)
    {
        return;
    }
    dict_clear(d);
    free(d);
}

static unsigned long dict_count(const dict_t *d)
{
    if (d == NULL)
    {
        return 0;
    }
    return d->ht[0].used + d->ht[1].used;
}

static int dict_rehash(dict_t *d, int n)
{
    if (d == NULL)
    {
        return -1;
    }
    if (d->rehashidx == -1)
    {
        return 1;
    }
    int done = 0;
    for (int i = 0; i < n && d->rehashidx != -1; i++)
    {
        dict_rehash_step(d);
    }
    if (d->rehashidx == -1)
    {
        done = 1;
    }
    return done;
}

static void dict_rehash_ms(dict_t *d, int ms)
{
    if (d == NULL || d->rehashidx == -1 || d->iterators > 0)
    {
        return;
    }
    uint64_t start = cache_mstime();
    int steps = 0;
    while (d->rehashidx != -1 && d->iterators == 0)
    {
        dict_rehash_step(d);
        if ((++steps & 0x3f) == 0 && (int)(cache_mstime() - start) >= ms)
        {
            break;
        }
    }
}

/* 反序二进制游标（与 Redis dict.c rev() 一致） */
static unsigned long dict_rev_ulong(unsigned long v)
{
    unsigned long s = CHAR_BIT * sizeof(v);
    unsigned long mask = ~0UL;
    while ((s >>= 1) > 0)
    {
        mask ^= (mask << s);
        v = ((v >> s) & mask) | ((v << s) & ~mask);
    }
    return v;
}

static unsigned long dict_scan(dict_t *d, unsigned long v,
                               void (*fn)(void *priv, dict_entry_t *de), void *priv)
{
    if (d == NULL || dict_count(d) == 0)
    {
        return 0;
    }
    /* 扫描期间暂停 rehash：通过临时增加 iterators 让 step 不再迁移 */
    d->iterators++;
    if (!dict_is_rehashing(d))
    {
        unsigned long m0 = d->ht[0].sizemask;
        dict_entry_t *de = d->ht[0].table[v & m0];
        while (de != NULL)
        {
            dict_entry_t *next = de->next;
            fn(priv, de);
            de = next;
        }
        v |= ~m0;
        v = dict_rev_ulong(v);
        v++;
        v = dict_rev_ulong(v);
    }
    else
    {
        int htidx0 = 0;
        int htidx1 = 1;
        if (d->ht[0].size > d->ht[1].size)
        {
            htidx0 = 1;
            htidx1 = 0;
        }
        unsigned long m0 = d->ht[htidx0].sizemask;
        unsigned long m1 = d->ht[htidx1].sizemask;
        dict_entry_t *de = d->ht[htidx0].table[v & m0];
        while (de != NULL)
        {
            dict_entry_t *next = de->next;
            fn(priv, de);
            de = next;
        }
        do
        {
            de = d->ht[htidx1].table[v & m1];
            while (de != NULL)
            {
                dict_entry_t *next = de->next;
                fn(priv, de);
                de = next;
            }
            v |= ~m1;
            v = dict_rev_ulong(v);
            v++;
            v = dict_rev_ulong(v);
        } while (v & (m0 ^ m1));
    }
    d->iterators--;
    return v;
}

static dict_entry_t *dict_random(dict_t *d)
{
    if (d == NULL || dict_count(d) == 0)
    {
        return NULL;
    }
    for (int tries = 0; tries < 1000; tries++)
    {
        int table = 0;
        if (d->rehashidx != -1 && (cache_rand32() & 1))
        {
            table = 1;
        }
        dict_ht_t *ht = &d->ht[table];
        if (ht->used == 0 || ht->table == NULL)
        {
            table = 1 - table;
            ht = &d->ht[table];
            if (ht->used == 0 || ht->table == NULL)
            {
                return NULL;
            }
        }
        unsigned long idx = cache_rand64() % ht->size;
        dict_entry_t *de = ht->table[idx];
        if (de != NULL)
        {
            return de;
        }
    }
    /* 极端稀疏时退化为线性查找 */
    for (int table = 0; table < 2; table++)
    {
        dict_ht_t *ht = &d->ht[table];
        if (ht->table == NULL)
        {
            continue;
        }
        for (unsigned long i = 0; i < ht->size; i++)
        {
            if (ht->table[i] != NULL)
            {
                return ht->table[i];
            }
        }
    }
    return NULL;
}

int dict_is_rehashing(const dict_t *d)
{
    return d != NULL && d->rehashidx != -1;
}

dict_t *dict_new(uint64_t (*hash)(const void *key),
                 int (*key_equal)(const void *a, const void *b),
                 void (*key_free)(void *key),
                 void (*val_free)(void *val))
{
    dict_t *d = (dict_t *)calloc(1, sizeof(dict_t));
    if (d == NULL)
    {
        return NULL;
    }
    d->hash = hash;
    d->key_equal = key_equal;
    d->key_free = key_free;
    d->val_free = val_free;
    dict_reset_ht(&d->ht[0]);
    dict_reset_ht(&d->ht[1]);
    d->rehashidx = -1;
    d->iterators = 0;
    d->find = dict_find;
    d->find_entry = dict_find_entry;
    d->add = dict_add;
    d->put = dict_put;
    d->del = dict_del;
    d->unlink = dict_unlink;
    d->entry_free = dict_entry_free;
    d->clear = dict_clear;
    d->destroy = dict_destroy;
    d->count = dict_count;
    d->rehash = dict_rehash;
    d->rehash_ms = dict_rehash_ms;
    d->scan = dict_scan;
    d->random = dict_random;
    return d;
}

dict_t *dict_new_sds(void (*val_free)(void *val))
{
    return dict_new(cache_hash_sds, sds_equal_ptr, sds_free_ptr, val_free);
}

/* ---------- 迭代器 ---------- */

void dict_iter_init(dict_t *d, dict_iter_t *it)
{
    it->d = d;
    it->index = -1;
    it->table = 0;
    it->entry = NULL;
    it->active = 0;
    if (d != NULL)
    {
        d->iterators++;
        it->active = 1;
    }
}

dict_entry_t *dict_iter_next(dict_iter_t *it)
{
    if (it == NULL || it->d == NULL)
    {
        return NULL;
    }
    dict_t *d = it->d;
    if (it->entry != NULL)
    {
        dict_entry_t *cur = it->entry;
        it->entry = cur->next;
        if (it->entry == NULL)
        {
            it->index++;
        }
        return cur;
    }
    if (it->index < 0)
    {
        it->index = 0;
    }
    while (it->table < 2)
    {
        dict_ht_t *ht = &d->ht[it->table];
        if (ht->table == NULL || (unsigned long)it->index >= ht->size)
        {
            it->table++;
            it->index = 0;
            continue;
        }
        dict_entry_t *de = ht->table[it->index];
        if (de != NULL)
        {
            it->entry = de->next;
            if (it->entry == NULL)
            {
                it->index++;
            }
            return de;
        }
        it->index++;
    }
    return NULL;
}

void dict_iter_release(dict_iter_t *it)
{
    if (it != NULL && it->active && it->d != NULL)
    {
        if (it->d->iterators > 0)
        {
            it->d->iterators--;
        }
        it->active = 0;
    }
}