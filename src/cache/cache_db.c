#include <stdlib.h>

#include "cache_db.h"
#include "cache_util.h"

static void db_obj_free_ptr(void *p)
{
    cache_obj_free((cache_obj_t *)p);
}

cache_db_t *cache_db_new(void)
{
    cache_db_t *db = (cache_db_t *)calloc(1, sizeof(cache_db_t));
    if (db == NULL)
    {
        return NULL;
    }
    db->dict = dict_new_sds(db_obj_free_ptr);
    db->expires = dict_new(cache_hash_sds, sds_equal_ptr, NULL, NULL);
    if (db->dict == NULL || db->expires == NULL)
    {
        if (db->dict != NULL)
        {
            db->dict->destroy(db->dict);
        }
        if (db->expires != NULL)
        {
            db->expires->destroy(db->expires);
        }
        free(db);
        return NULL;
    }
    return db;
}

void cache_db_free(cache_db_t *db)
{
    if (db == NULL)
    {
        return;
    }
    /* 过期字典的 key 指针归主字典所有，key_free=NULL，先清空不会误释放 */
    db->expires->destroy(db->expires);
    db->dict->destroy(db->dict);
    free(db);
}

cache_obj_t *cache_db_raw_get(cache_db_t *db, const sds_t *key)
{
    if (db == NULL || key == NULL)
    {
        return NULL;
    }
    return (cache_obj_t *)db->dict->find(db->dict, key);
}

int cache_db_raw_add(cache_db_t *db, sds_t *key, cache_obj_t *obj)
{
    if (db == NULL || key == NULL || obj == NULL)
    {
        return -1;
    }
    return db->dict->put(db->dict, key, obj) == 1 ? 1 : -1;
}

int cache_db_raw_set(cache_db_t *db, sds_t *key, cache_obj_t *obj)
{
    if (db == NULL || key == NULL || obj == NULL)
    {
        return -1;
    }
    return db->dict->put(db->dict, key, obj) >= 0 ? 1 : -1;
}

int cache_db_raw_delete(cache_db_t *db, const sds_t *key)
{
    if (db == NULL || key == NULL)
    {
        return 0;
    }
    db->expires->del(db->expires, key);
    return db->dict->del(db->dict, key) ? 1 : 0;
}

cache_obj_t *cache_db_take(cache_db_t *db, const sds_t *key, uint64_t *expire_out)
{
    if (db == NULL || key == NULL)
    {
        return NULL;
    }
    if (expire_out != NULL)
    {
        *expire_out = cache_db_get_expire(db, key);
    }
    db->expires->del(db->expires, key);
    dict_entry_t *de = db->dict->unlink(db->dict, key);
    if (de == NULL)
    {
        return NULL;
    }
    cache_obj_t *obj = (cache_obj_t *)de->val;
    sds_free((sds_t *)de->key);
    free(de);
    return obj;
}

uint64_t cache_db_get_expire(const cache_db_t *db, const sds_t *key)
{
    if (db == NULL || key == NULL)
    {
        return 0;
    }
    void *v = db->expires->find(db->expires, key);
    return (uint64_t)(uintptr_t)v;
}

int cache_db_set_expire(cache_db_t *db, const sds_t *key, uint64_t when_ms)
{
    if (db == NULL || key == NULL || when_ms == 0)
    {
        return 0;
    }
    dict_entry_t *de = db->dict->find_entry(db->dict, key);
    if (de == NULL)
    {
        return 0;
    }
    /* 共享主字典的 sds key 指针（key_free=NULL，不重复释放） */
    db->expires->put(db->expires, de->key, (void *)(uintptr_t)when_ms);
    return 1;
}

int cache_db_remove_expire(cache_db_t *db, const sds_t *key)
{
    if (db == NULL || key == NULL)
    {
        return 0;
    }
    return db->expires->del(db->expires, key) ? 1 : 0;
}

unsigned long cache_db_expire_count(const cache_db_t *db)
{
    if (db == NULL || db->expires == NULL)
    {
        return 0;
    }
    return db->expires->count(db->expires);
}