#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cache_cmd.h"
#include "cache_db.h"
#include "cache_obj.h"
#include "cache_util.h"

/* ============================================================
 * 公共小工具
 * ============================================================ */

static void reply_empty_array(cache_client_t *c)
{
    c->w.array(&c->w, 0);
}

/* ============================================================
 * LIST
 * ============================================================ */

static void push_generic(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv,
                         int left, int only_exists)
{
    const sds_t *key = argv[1];
    cache_obj_t *obj = s->lookup_key_write(s, c->db, key);
    if (obj != NULL && obj->type != CACHE_OBJ_LIST)
    {
        cache_reply_wrongtype(c);
        return;
    }
    if (obj == NULL)
    {
        if (only_exists)
        {
            c->w.integer(&c->w, 0);
            return;
        }
        obj = cache_obj_new_list();
        if (obj == NULL)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        sds_t *k = sds_dup(key);
        if (k == NULL || s->db_add(s, c->db, k, obj) != 0)
        {
            sds_free(k);
            cache_obj_free(obj);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
    }
    for (int i = 2; i < argc; i++)
    {
        sds_t *v = sds_dup(argv[i]);
        if (v == NULL)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        list_node_t *n = left ? list_add_head(obj->ptr.list, v) : list_add_tail(obj->ptr.list, v);
        if (n == NULL)
        {
            sds_free(v);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
    }
    s->touch_key(s, c->db, key);
    s->notify_blocked(s);
    c->w.integer(&c->w, (long long)obj->ptr.list->len);
}

static void lpush_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    push_generic(s, c, argc, argv, 1, 0);
}

static void rpush_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    push_generic(s, c, argc, argv, 0, 0);
}

static void lpushx_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    push_generic(s, c, argc, argv, 1, 1);
}

static void rpushx_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    push_generic(s, c, argc, argv, 0, 1);
}

static void pop_generic(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv, int left)
{
    const sds_t *key = argv[1];
    int has_count = (argc == 3);
    long long count = 1;
    if (has_count)
    {
        if (!cache_arg_ll(c, argv[2], &count))
        {
            return;
        }
        if (count < 0)
        {
            c->w.error(&c->w, "ERR value is out of range, must be positive");
            return;
        }
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, key);
    if (obj == NULL)
    {
        if (has_count)
        {
            c->w.null_array(&c->w);
        }
        else
        {
            c->w.null(&c->w);
        }
        return;
    }
    if (obj->type != CACHE_OBJ_LIST)
    {
        cache_reply_wrongtype(c);
        return;
    }
    list_t *list = obj->ptr.list;
    if (!has_count)
    {
        if (list->len == 0)
        {
            c->w.null(&c->w);
            return;
        }
        list_node_t *node = left ? list->head : list->tail;
        sds_t *val = sds_dup((sds_t *)node->value);
        list_del_node(list, node);
        if (list->len == 0)
        {
            s->db_delete(s, c->db, key);
        }
        else
        {
            s->touch_key(s, c->db, key);
        }
        if (val != NULL)
        {
            c->w.bulk_sds(&c->w, val);
            sds_free(val);
        }
        else
        {
            c->w.null(&c->w);
        }
        return;
    }
    if (count == 0)
    {
        reply_empty_array(c);
        return;
    }
    long long n = (long long)list->len;
    if (count < n)
    {
        n = count;
    }
    c->w.array(&c->w, n);
    for (long long i = 0; i < n; i++)
    {
        list_node_t *node = left ? list->head : list->tail;
        c->w.bulk_sds(&c->w, (sds_t *)node->value);
        list_del_node(list, node);
    }
    if (list->len == 0)
    {
        s->db_delete(s, c->db, key);
    }
    else
    {
        s->touch_key(s, c->db, key);
    }
}

static void lpop_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    pop_generic(s, c, argc, argv, 1);
}

static void rpop_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    pop_generic(s, c, argc, argv, 0);
}

static void llen_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_LIST)
    {
        cache_reply_wrongtype(c);
        return;
    }
    c->w.integer(&c->w, (long long)obj->ptr.list->len);
}

static void lrange_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    long long start = 0, stop = 0;
    if (!cache_arg_ll(c, argv[2], &start) || !cache_arg_ll(c, argv[3], &stop))
    {
        return;
    }
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        reply_empty_array(c);
        return;
    }
    if (obj->type != CACHE_OBJ_LIST)
    {
        cache_reply_wrongtype(c);
        return;
    }
    list_t *list = obj->ptr.list;
    long long len = (long long)list->len;
    if (start < 0)
    {
        start += len;
    }
    if (stop < 0)
    {
        stop += len;
    }
    if (start < 0)
    {
        start = 0;
    }
    if (start > stop || start >= len)
    {
        reply_empty_array(c);
        return;
    }
    if (stop >= len)
    {
        stop = len - 1;
    }
    long long n = stop - start + 1;
    c->w.array(&c->w, n);
    list_node_t *node = list_get(list, (long)start);
    for (long long i = 0; i < n && node != NULL; i++)
    {
        c->w.bulk_sds(&c->w, (sds_t *)node->value);
        node = node->next;
    }
}

static void lindex_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    long long index = 0;
    if (!cache_arg_ll(c, argv[2], &index))
    {
        return;
    }
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.null(&c->w);
        return;
    }
    if (obj->type != CACHE_OBJ_LIST)
    {
        cache_reply_wrongtype(c);
        return;
    }
    list_node_t *node = list_get(obj->ptr.list, (long)index);
    if (node == NULL)
    {
        c->w.null(&c->w);
    }
    else
    {
        c->w.bulk_sds(&c->w, (sds_t *)node->value);
    }
}

static void lset_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    long long index = 0;
    if (!cache_arg_ll(c, argv[2], &index))
    {
        return;
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.error(&c->w, "ERR no such key");
        return;
    }
    if (obj->type != CACHE_OBJ_LIST)
    {
        cache_reply_wrongtype(c);
        return;
    }
    list_node_t *node = list_get(obj->ptr.list, (long)index);
    if (node == NULL)
    {
        c->w.error(&c->w, "ERR index out of range");
        return;
    }
    sds_t *v = sds_dup(argv[3]);
    if (v == NULL)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    if (obj->ptr.list->free != NULL && node->value != NULL)
    {
        obj->ptr.list->free(node->value);
    }
    node->value = v;
    s->touch_key(s, c->db, argv[1]);
    c->w.simple(&c->w, "OK");
}

static void lrem_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    long long count = 0;
    if (!cache_arg_ll(c, argv[2], &count))
    {
        return;
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_LIST)
    {
        cache_reply_wrongtype(c);
        return;
    }
    list_t *list = obj->ptr.list;
    long long removed = 0;
    if (count >= 0)
    {
        list_node_t *n = list->head;
        while (n != NULL && (count == 0 || removed < count))
        {
            list_node_t *next = n->next;
            if (list->match != NULL && list->match(n->value, argv[3]))
            {
                list_del_node(list, n);
                removed++;
            }
            n = next;
        }
    }
    else
    {
        list_node_t *n = list->tail;
        long long limit = -count;
        while (n != NULL && removed < limit)
        {
            list_node_t *prev = n->prev;
            if (list->match != NULL && list->match(n->value, argv[3]))
            {
                list_del_node(list, n);
                removed++;
            }
            n = prev;
        }
    }
    if (removed > 0)
    {
        if (list->len == 0)
        {
            s->db_delete(s, c->db, argv[1]);
        }
        else
        {
            s->touch_key(s, c->db, argv[1]);
        }
    }
    c->w.integer(&c->w, removed);
}

static void ltrim_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    long long start = 0, stop = 0;
    if (!cache_arg_ll(c, argv[2], &start) || !cache_arg_ll(c, argv[3], &stop))
    {
        return;
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.simple(&c->w, "OK");
        return;
    }
    if (obj->type != CACHE_OBJ_LIST)
    {
        cache_reply_wrongtype(c);
        return;
    }
    list_t *list = obj->ptr.list;
    long long len = (long long)list->len;
    if (start < 0)
    {
        start += len;
    }
    if (stop < 0)
    {
        stop += len;
    }
    if (start < 0)
    {
        start = 0;
    }
    if (start > stop || start >= len)
    {
        s->db_delete(s, c->db, argv[1]);
        c->w.simple(&c->w, "OK");
        return;
    }
    if (stop >= len)
    {
        stop = len - 1;
    }
    /* 删头部 */
    long long i = 0;
    list_node_t *n = list->head;
    while (n != NULL && i < start)
    {
        list_node_t *next = n->next;
        list_del_node(list, n);
        n = next;
        i++;
    }
    /* 删尾部多余 */
    long long keep = stop - start + 1;
    long long pos = 0;
    n = list->head;
    while (n != NULL && pos < keep)
    {
        n = n->next;
        pos++;
    }
    while (n != NULL)
    {
        list_node_t *next = n->next;
        list_del_node(list, n);
        n = next;
    }
    if (list->len == 0)
    {
        s->db_delete(s, c->db, argv[1]);
    }
    else
    {
        s->touch_key(s, c->db, argv[1]);
    }
    c->w.simple(&c->w, "OK");
}

static void linsert_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc != 5)
    {
        cache_reply_arity(c, "linsert");
        return;
    }
    int after;
    if (sds_eq_case_cstr(argv[2], "before"))
    {
        after = 0;
    }
    else if (sds_eq_case_cstr(argv[2], "after"))
    {
        after = 1;
    }
    else
    {
        cache_reply_syntax(c);
        return;
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_LIST)
    {
        cache_reply_wrongtype(c);
        return;
    }
    list_t *list = obj->ptr.list;
    list_node_t *pivot = list_find(list, argv[3]);
    if (pivot == NULL)
    {
        c->w.integer(&c->w, -1);
        return;
    }
    sds_t *v = sds_dup(argv[4]);
    if (v == NULL)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    if (list_insert_node(list, pivot, v, after) == NULL)
    {
        sds_free(v);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    s->touch_key(s, c->db, argv[1]);
    c->w.integer(&c->w, (long long)list->len);
}

static void lmovesds_impl(cache_server_t *s, cache_client_t *c, const sds_t *src,
                          const sds_t *dst, const sds_t *from, const sds_t *to)
{
    int from_left, to_left;
    if (sds_eq_case_cstr(from, "left"))
    {
        from_left = 1;
    }
    else if (sds_eq_case_cstr(from, "right"))
    {
        from_left = 0;
    }
    else
    {
        cache_reply_syntax(c);
        return;
    }
    if (sds_eq_case_cstr(to, "left"))
    {
        to_left = 1;
    }
    else if (sds_eq_case_cstr(to, "right"))
    {
        to_left = 0;
    }
    else
    {
        cache_reply_syntax(c);
        return;
    }
    cache_obj_t *src_obj = s->lookup_key_write(s, c->db, src);
    if (src_obj == NULL)
    {
        c->w.null(&c->w);
        return;
    }
    if (src_obj->type != CACHE_OBJ_LIST)
    {
        cache_reply_wrongtype(c);
        return;
    }
    int same = sds_eq(src, dst);
    cache_obj_t *dst_obj = same ? src_obj : s->lookup_key_write(s, c->db, dst);
    if (dst_obj != NULL && dst_obj->type != CACHE_OBJ_LIST)
    {
        cache_reply_wrongtype(c);
        return;
    }
    list_t *slist = src_obj->ptr.list;
    if (slist->len == 0)
    {
        c->w.null(&c->w);
        return;
    }
    list_node_t *node = from_left ? slist->head : slist->tail;
    sds_t *val = (sds_t *)node->value;
    list_unlink_node(slist, node);
    free(node);
    if (slist->len == 0 && !same)
    {
        s->db_delete(s, c->db, src);
    }
    if (!same && dst_obj == NULL)
    {
        dst_obj = cache_obj_new_list();
        if (dst_obj == NULL)
        {
            sds_free(val);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        sds_t *k = sds_dup(dst);
        if (k == NULL || s->db_add(s, c->db, k, dst_obj) != 0)
        {
            sds_free(k);
            cache_obj_free(dst_obj);
            sds_free(val);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
    }
    if (to_left)
    {
        if (list_add_head(dst_obj->ptr.list, val) == NULL)
        {
            sds_free(val);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
    }
    else
    {
        if (list_add_tail(dst_obj->ptr.list, val) == NULL)
        {
            sds_free(val);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
    }
    s->touch_key(s, c->db, dst);
    if (!same && slist->len > 0)
    {
        s->touch_key(s, c->db, src);
    }
    s->notify_blocked(s);
    c->w.bulk_sds(&c->w, val);
}

static void lmove_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    lmovesds_impl(s, c, argv[1], argv[2], argv[3], argv[4]);
}

static void rpoplpush_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    sds_t left = {4, 4, "LEFT"};
    sds_t right = {5, 5, "RIGHT"};
    lmovesds_impl(s, c, argv[1], argv[2], &right, &left);
}

static void blocking_pop_generic(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv,
                                 int left)
{
    double timeout = 0;
    if (!cache_arg_timeout(c, argv[argc - 1], &timeout))
    {
        return;
    }
    int nkeys = argc - 2;
    if (nkeys < 1)
    {
        cache_reply_syntax(c);
        return;
    }
    struct timespec deadline;
    int use_deadline = timeout > 0;
    if (use_deadline)
    {
        timespec_get(&deadline, TIME_UTC);
        double sec = timeout;
        if (sec > 1e9)
        {
            sec = 1e9;
        }
        time_t whole = (time_t)sec;
        long nsec = (long)((sec - (double)whole) * 1e9);
        deadline.tv_sec += whole;
        deadline.tv_nsec += nsec;
        if (deadline.tv_nsec >= 1000000000L)
        {
            deadline.tv_sec += deadline.tv_nsec / 1000000000L;
            deadline.tv_nsec %= 1000000000L;
        }
    }
    int waited = 0;
    for (;;)
    {
        for (int i = 1; i <= nkeys; i++)
        {
            const sds_t *key = argv[i];
            cache_obj_t *obj = s->lookup_key_write(s, c->db, key);
            if (obj == NULL)
            {
                continue;
            }
            if (obj->type != CACHE_OBJ_LIST)
            {
                if (waited)
                {
                    s->blocked_clients--;
                }
                cache_reply_wrongtype(c);
                return;
            }
            list_t *list = obj->ptr.list;
            if (list->len == 0)
            {
                continue;
            }
            list_node_t *node = left ? list->head : list->tail;
            sds_t *val = (sds_t *)node->value;
            list_unlink_node(list, node);
            free(node);
            s->prop_begin(s, c->db);
            s->prop_add(s, left ? "LPOP" : "RPOP");
            s->prop_add_sds(s, key);
            if (list->len == 0)
            {
                s->db_delete(s, c->db, key);
            }
            else
            {
                s->touch_key(s, c->db, key);
            }
            if (waited)
            {
                s->blocked_clients--;
            }
            c->w.array(&c->w, 2);
            c->w.bulk_sds(&c->w, key);
            c->w.bulk_sds(&c->w, val);
            sds_free(val);
            return;
        }
        if (c->flags & CACHE_CLIENT_IN_EXEC)
        {
            c->w.null_array(&c->w);
            return;
        }
        if (s->stop)
        {
            if (waited)
            {
                s->blocked_clients--;
            }
            c->w.error(&c->w, "ERR server is shutting down");
            return;
        }
        if (!waited)
        {
            s->blocked_clients++;
            waited = 1;
        }
        int rc;
        if (use_deadline)
        {
            rc = pthread_cond_timedwait(&s->block_cv, &s->lock, &deadline);
            if (rc != 0)
            {
                s->blocked_clients--;
                c->w.null_array(&c->w);
                return;
            }
        }
        else
        {
            pthread_cond_wait(&s->block_cv, &s->lock);
        }
        if (s->stop)
        {
            s->blocked_clients--;
            c->w.error(&c->w, "ERR server is shutting down");
            return;
        }
    }
}

static void blpop_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    blocking_pop_generic(s, c, argc, argv, 1);
}

static void brpop_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    blocking_pop_generic(s, c, argc, argv, 0);
}

/* ============================================================
 * HASH
 * ============================================================ */

static int hash_set_pairs(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv,
                          int *new_fields, int *created_key)
{
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_HASH)
    {
        cache_reply_wrongtype(c);
        return -1;
    }
    if (obj == NULL)
    {
        obj = cache_obj_new_hash();
        if (obj == NULL)
        {
            c->w.error(&c->w, "ERR out of memory");
            return -1;
        }
        sds_t *k = sds_dup(argv[1]);
        if (k == NULL || s->db_add(s, c->db, k, obj) != 0)
        {
            sds_free(k);
            cache_obj_free(obj);
            c->w.error(&c->w, "ERR out of memory");
            return -1;
        }
        *created_key = 1;
    }
    int added = 0;
    for (int i = 2; i + 1 < argc; i += 2)
    {
        sds_t *field = sds_dup(argv[i]);
        sds_t *val = sds_dup(argv[i + 1]);
        if (field == NULL || val == NULL)
        {
            sds_free(field);
            sds_free(val);
            c->w.error(&c->w, "ERR out of memory");
            return -1;
        }
        int r = obj->ptr.hash->put(obj->ptr.hash, field, val);
        if (r == 1)
        {
            added++;
        }
        else if (r < 0)
        {
            c->w.error(&c->w, "ERR out of memory");
            return -1;
        }
    }
    s->touch_key(s, c->db, argv[1]);
    *new_fields = added;
    return 0;
}

static void hset_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if ((argc - 2) == 0 || ((argc - 2) % 2) != 0)
    {
        cache_reply_arity(c, "hset");
        return;
    }
    int added = 0, created = 0;
    if (hash_set_pairs(s, c, argc, argv, &added, &created) == 0)
    {
        c->w.integer(&c->w, added);
    }
}

static void hmset_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if ((argc - 2) == 0 || ((argc - 2) % 2) != 0)
    {
        cache_reply_arity(c, "hmset");
        return;
    }
    int added = 0, created = 0;
    if (hash_set_pairs(s, c, argc, argv, &added, &created) == 0)
    {
        c->w.simple(&c->w, "OK");
    }
}

static void hsetnx_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_HASH)
    {
        cache_reply_wrongtype(c);
        return;
    }
    if (obj == NULL)
    {
        obj = cache_obj_new_hash();
        if (obj == NULL)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        sds_t *k = sds_dup(argv[1]);
        if (k == NULL || s->db_add(s, c->db, k, obj) != 0)
        {
            sds_free(k);
            cache_obj_free(obj);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
    }
    if (obj->ptr.hash->find(obj->ptr.hash, argv[2]) != NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    sds_t *f = sds_dup(argv[2]);
    sds_t *v = sds_dup(argv[3]);
    if (f == NULL || v == NULL || obj->ptr.hash->put(obj->ptr.hash, f, v) < 0)
    {
        sds_free(f);
        sds_free(v);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    s->touch_key(s, c->db, argv[1]);
    c->w.integer(&c->w, 1);
}

static void hget_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.null(&c->w);
        return;
    }
    if (obj->type != CACHE_OBJ_HASH)
    {
        cache_reply_wrongtype(c);
        return;
    }
    sds_t *val = (sds_t *)obj->ptr.hash->find(obj->ptr.hash, argv[2]);
    if (val == NULL)
    {
        c->w.null(&c->w);
    }
    else
    {
        c->w.bulk_sds(&c->w, val);
    }
}

static void hmget_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_HASH)
    {
        cache_reply_wrongtype(c);
        return;
    }
    c->w.array(&c->w, argc - 2);
    for (int i = 2; i < argc; i++)
    {
        sds_t *val = obj != NULL ? (sds_t *)obj->ptr.hash->find(obj->ptr.hash, argv[i]) : NULL;
        if (val == NULL)
        {
            c->w.null(&c->w);
        }
        else
        {
            c->w.bulk_sds(&c->w, val);
        }
    }
}

static void hgetall_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.map(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_HASH)
    {
        cache_reply_wrongtype(c);
        return;
    }
    dict_t *h = obj->ptr.hash;
    unsigned long n = h->count(h);
    c->w.map(&c->w, (long)n);
    dict_iter_t it;
    dict_iter_init(h, &it);
    dict_entry_t *de;
    while ((de = dict_iter_next(&it)) != NULL)
    {
        c->w.bulk_sds(&c->w, (sds_t *)de->key);
        c->w.bulk_sds(&c->w, (sds_t *)de->val);
    }
    dict_iter_release(&it);
}

static void hdel_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_HASH)
    {
        cache_reply_wrongtype(c);
        return;
    }
    long long removed = 0;
    for (int i = 2; i < argc; i++)
    {
        if (obj->ptr.hash->del(obj->ptr.hash, argv[i]))
        {
            removed++;
        }
    }
    if (removed > 0)
    {
        if (obj->ptr.hash->count(obj->ptr.hash) == 0)
        {
            s->db_delete(s, c->db, argv[1]);
        }
        else
        {
            s->touch_key(s, c->db, argv[1]);
        }
    }
    c->w.integer(&c->w, removed);
}

static void hexists_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_HASH)
    {
        cache_reply_wrongtype(c);
        return;
    }
    c->w.integer(&c->w, obj->ptr.hash->find(obj->ptr.hash, argv[2]) != NULL ? 1 : 0);
}

static void hlen_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_HASH)
    {
        cache_reply_wrongtype(c);
        return;
    }
    c->w.integer(&c->w, (long long)obj->ptr.hash->count(obj->ptr.hash));
}

static void hkeys_vals_generic(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv,
                               int want_keys)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        reply_empty_array(c);
        return;
    }
    if (obj->type != CACHE_OBJ_HASH)
    {
        cache_reply_wrongtype(c);
        return;
    }
    dict_t *h = obj->ptr.hash;
    c->w.array(&c->w, (long)h->count(h));
    dict_iter_t it;
    dict_iter_init(h, &it);
    dict_entry_t *de;
    while ((de = dict_iter_next(&it)) != NULL)
    {
        c->w.bulk_sds(&c->w, (sds_t *)(want_keys ? de->key : de->val));
    }
    dict_iter_release(&it);
}

static void hkeys_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    hkeys_vals_generic(s, c, argc, argv, 1);
}

static void hvals_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    hkeys_vals_generic(s, c, argc, argv, 0);
}

static void hincrby_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    long long delta = 0;
    if (!cache_arg_ll(c, argv[3], &delta))
    {
        return;
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_HASH)
    {
        cache_reply_wrongtype(c);
        return;
    }
    if (obj == NULL)
    {
        obj = cache_obj_new_hash();
        if (obj == NULL)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        sds_t *k = sds_dup(argv[1]);
        if (k == NULL || s->db_add(s, c->db, k, obj) != 0)
        {
            sds_free(k);
            cache_obj_free(obj);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
    }
    long long cur = 0;
    sds_t *old = (sds_t *)obj->ptr.hash->find(obj->ptr.hash, argv[2]);
    if (old != NULL && !cache_sds_to_ll(old, &cur))
    {
        c->w.error(&c->w, "ERR hash value is not an integer");
        return;
    }
    if ((delta > 0 && cur > LLONG_MAX - delta) || (delta < 0 && cur < LLONG_MIN - delta))
    {
        c->w.error(&c->w, "ERR increment or decrement would overflow");
        return;
    }
    long long result = cur + delta;
    char num[32];
    int n = snprintf(num, sizeof(num), "%lld", result);
    sds_t *f = sds_dup(argv[2]);
    sds_t *v = sds_new(num, (size_t)n);
    if (f == NULL || v == NULL || obj->ptr.hash->put(obj->ptr.hash, f, v) < 0)
    {
        sds_free(f);
        sds_free(v);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    s->touch_key(s, c->db, argv[1]);
    c->w.integer(&c->w, result);
}

static void hincrbyfloat_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    double delta = 0;
    if (!cache_arg_double(c, argv[3], &delta) || !isfinite(delta))
    {
        if (!c->w.last_error)
        {
            c->w.error(&c->w, "ERR increment would produce NaN or Infinity");
        }
        return;
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_HASH)
    {
        cache_reply_wrongtype(c);
        return;
    }
    if (obj == NULL)
    {
        obj = cache_obj_new_hash();
        if (obj == NULL)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        sds_t *k = sds_dup(argv[1]);
        if (k == NULL || s->db_add(s, c->db, k, obj) != 0)
        {
            sds_free(k);
            cache_obj_free(obj);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
    }
    double cur = 0;
    sds_t *old = (sds_t *)obj->ptr.hash->find(obj->ptr.hash, argv[2]);
    if (old != NULL && (!cache_sds_to_double(old, &cur) || !isfinite(cur)))
    {
        c->w.error(&c->w, "ERR hash value is not a float");
        return;
    }
    double result = cur + delta;
    if (!isfinite(result))
    {
        c->w.error(&c->w, "ERR increment would produce NaN or Infinity");
        return;
    }
    char num[64];
    cache_d2string(num, sizeof(num), result);
    sds_t *f = sds_dup(argv[2]);
    sds_t *v = sds_from_cstr(num);
    if (f == NULL || v == NULL || obj->ptr.hash->put(obj->ptr.hash, f, v) < 0)
    {
        sds_free(f);
        sds_free(v);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    s->touch_key(s, c->db, argv[1]);
    c->w.bulk_cstr(&c->w, num);
}

static void hstrlen_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_HASH)
    {
        cache_reply_wrongtype(c);
        return;
    }
    sds_t *val = (sds_t *)obj->ptr.hash->find(obj->ptr.hash, argv[2]);
    c->w.integer(&c->w, val != NULL ? (long long)val->len : 0);
}

typedef struct coll_scan_ctx
{
    const sds_t *pattern;
    int pair_mode; /* 1 = hash（field,value），0 = set/zset member */
    int zset_mode;
    list_t *items; /* sds 链表：输出项 */
} coll_scan_ctx_t;

static void coll_scan_cb(void *priv, dict_entry_t *de)
{
    coll_scan_ctx_t *ctx = (coll_scan_ctx_t *)priv;
    const sds_t *key = (const sds_t *)de->key;
    if (ctx->pattern != NULL && !cache_stringmatch(ctx->pattern, key))
    {
        return;
    }
    sds_t *k = sds_dup(key);
    if (k == NULL)
    {
        return;
    }
    if (ctx->pair_mode)
    {
        sds_t *v = sds_dup((const sds_t *)de->val);
        if (v == NULL)
        {
            sds_free(k);
            return;
        }
        list_add_tail(ctx->items, k);
        list_add_tail(ctx->items, v);
    }
    else if (ctx->zset_mode)
    {
        char num[64];
        double score = *(double *)de->val;
        cache_d2string(num, sizeof(num), score);
        sds_t *s = sds_from_cstr(num);
        if (s == NULL)
        {
            sds_free(k);
            return;
        }
        list_add_tail(ctx->items, k);
        list_add_tail(ctx->items, s);
    }
    else
    {
        list_add_tail(ctx->items, k);
    }
}

static void coll_scan_impl(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv,
                           int type)
{
    unsigned long long cursor_in = 0;
    if (argc < 3 || !(argv[2]->len == 1 && argv[2]->buf[0] == '0') )
    {
        /* cursor 解析在下面统一处理 */
    }
    if (argc < 3)
    {
        cache_reply_arity(c, type == CACHE_OBJ_HASH ? "hscan" : (type == CACHE_OBJ_SET ? "sscan" : "zscan"));
        return;
    }
    /* SCAN 系列：key cursor [MATCH p] [COUNT n] */
    const sds_t *cursor_arg = argv[2];
    {
        int ok = cursor_arg->len > 0 && cursor_arg->len <= 20;
        for (size_t i = 0; ok && i < cursor_arg->len; i++)
        {
            if (cursor_arg->buf[i] < '0' || cursor_arg->buf[i] > '9')
            {
                ok = 0;
            }
        }
        if (!ok)
        {
            c->w.error(&c->w, "ERR invalid cursor");
            return;
        }
        for (size_t i = 0; i < cursor_arg->len; i++)
        {
            cursor_in = cursor_in * 10 + (unsigned long long)(cursor_arg->buf[i] - '0');
        }
    }
    const sds_t *pattern = NULL;
    long long count = 10;
    for (int i = 3; i < argc; i++)
    {
        if (sds_eq_case_cstr(argv[i], "match") && i + 1 < argc)
        {
            pattern = argv[++i];
        }
        else if (sds_eq_case_cstr(argv[i], "count") && i + 1 < argc)
        {
            if (!cache_arg_ll(c, argv[++i], &count) || count < 1)
            {
                if (!c->w.last_error)
                {
                    cache_reply_syntax(c);
                }
                return;
            }
        }
        else
        {
            cache_reply_syntax(c);
            return;
        }
    }
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.array(&c->w, 2);
        c->w.bulk_cstr(&c->w, "0");
        c->w.array(&c->w, 0);
        return;
    }
    if (obj->type != type)
    {
        cache_reply_wrongtype(c);
        return;
    }
    dict_t *dict = NULL;
    if (type == CACHE_OBJ_HASH)
    {
        dict = obj->ptr.hash;
    }
    else if (type == CACHE_OBJ_SET)
    {
        dict = obj->ptr.set;
    }
    else
    {
        dict = obj->ptr.zset->dict;
    }
    coll_scan_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.pattern = pattern;
    ctx.pair_mode = (type == CACHE_OBJ_HASH);
    ctx.zset_mode = (type == CACHE_OBJ_ZSET);
    ctx.items = list_new_sds();
    if (ctx.items == NULL)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    unsigned long cursor = (unsigned long)cursor_in;
    int max_iters = (int)(count * 10 + 100);
    if (max_iters > 10000)
    {
        max_iters = 10000;
    }
    int iter = 0;
    long per_item = ctx.pair_mode || ctx.zset_mode ? 2 : 1;
    do
    {
        cursor = dict->scan(dict, cursor, coll_scan_cb, &ctx);
        iter++;
    } while (cursor != 0 && (long long)(ctx.items->len / per_item) < count && iter < max_iters);
    char cursor_buf[32];
    snprintf(cursor_buf, sizeof(cursor_buf), "%lu", cursor);
    c->w.array(&c->w, 2);
    c->w.bulk_cstr(&c->w, cursor_buf);
    c->w.array(&c->w, (long)ctx.items->len);
    for (list_node_t *n = ctx.items->head; n != NULL; n = n->next)
    {
        c->w.bulk_sds(&c->w, (sds_t *)n->value);
    }
    list_destroy(ctx.items);
}

static void hscan_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    coll_scan_impl(s, c, argc, argv, CACHE_OBJ_HASH);
}

static void sscan_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    coll_scan_impl(s, c, argc, argv, CACHE_OBJ_SET);
}

static void zscan_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    coll_scan_impl(s, c, argc, argv, CACHE_OBJ_ZSET);
}

/* ============================================================
 * SET
 * ============================================================ */

static void sadd_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_SET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    if (obj == NULL)
    {
        obj = cache_obj_new_set();
        if (obj == NULL)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        sds_t *k = sds_dup(argv[1]);
        if (k == NULL || s->db_add(s, c->db, k, obj) != 0)
        {
            sds_free(k);
            cache_obj_free(obj);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
    }
    long long added = 0;
    for (int i = 2; i < argc; i++)
    {
        sds_t *m = sds_dup(argv[i]);
        if (m == NULL)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        if (obj->ptr.set->add(obj->ptr.set, m, (void *)1) == 1)
        {
            added++;
        }
        else
        {
            sds_free(m);
        }
    }
    s->touch_key(s, c->db, argv[1]);
    c->w.integer(&c->w, added);
}

static void srem_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_SET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    long long removed = 0;
    for (int i = 2; i < argc; i++)
    {
        if (obj->ptr.set->del(obj->ptr.set, argv[i]))
        {
            removed++;
        }
    }
    if (removed > 0)
    {
        if (obj->ptr.set->count(obj->ptr.set) == 0)
        {
            s->db_delete(s, c->db, argv[1]);
        }
        else
        {
            s->touch_key(s, c->db, argv[1]);
        }
    }
    c->w.integer(&c->w, removed);
}

static void smembers_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.set(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_SET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    dict_t *set = obj->ptr.set;
    c->w.set(&c->w, (long)set->count(set));
    dict_iter_t it;
    dict_iter_init(set, &it);
    dict_entry_t *de;
    while ((de = dict_iter_next(&it)) != NULL)
    {
        c->w.bulk_sds(&c->w, (sds_t *)de->key);
    }
    dict_iter_release(&it);
}

static void sismember_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_SET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    c->w.integer(&c->w, obj->ptr.set->find(obj->ptr.set, argv[2]) != NULL ? 1 : 0);
}

static void smismember_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_SET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    c->w.array(&c->w, argc - 2);
    for (int i = 2; i < argc; i++)
    {
        int has = obj != NULL && obj->ptr.set->find(obj->ptr.set, argv[i]) != NULL;
        c->w.integer(&c->w, has ? 1 : 0);
    }
}

static void scard_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_SET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    c->w.integer(&c->w, (long long)obj->ptr.set->count(obj->ptr.set));
}

static void spop_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    int has_count = (argc == 3);
    long long count = 1;
    if (has_count)
    {
        if (!cache_arg_ll(c, argv[2], &count) || count < 0)
        {
            if (!c->w.last_error)
            {
                c->w.error(&c->w, "ERR value is out of range, must be positive");
            }
            return;
        }
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj == NULL)
    {
        if (has_count)
        {
            reply_empty_array(c);
        }
        else
        {
            c->w.null(&c->w);
        }
        return;
    }
    if (obj->type != CACHE_OBJ_SET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    dict_t *set = obj->ptr.set;
    if (!has_count)
    {
        dict_entry_t *de = set->random(set);
        if (de == NULL)
        {
            c->w.null(&c->w);
            return;
        }
        dict_entry_t *un = set->unlink(set, de->key);
        s->prop_begin(s, c->db);
        s->prop_add(s, "SREM");
        s->prop_add_sds(s, argv[1]);
        if (un != NULL)
        {
            s->prop_add_sds(s, (sds_t *)un->key);
            c->w.bulk_sds(&c->w, (sds_t *)un->key);
            sds_free((sds_t *)un->key);
            free(un);
        }
        if (set->count(set) == 0)
        {
            s->db_delete(s, c->db, argv[1]);
        }
        else
        {
            s->touch_key(s, c->db, argv[1]);
        }
        return;
    }
    long long len = (long long)set->count(set);
    long long n = count < len ? count : len;
    if (n == 0)
    {
        reply_empty_array(c);
        return;
    }
    list_t *popped = list_new_sds();
    if (popped == NULL)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    for (long long i = 0; i < n; i++)
    {
        dict_entry_t *de = set->random(set);
        if (de == NULL)
        {
            break;
        }
        sds_t *member = sds_dup((sds_t *)de->key);
        dict_entry_t *un = set->unlink(set, de->key);
        if (un != NULL)
        {
            sds_free((sds_t *)un->key);
            free(un);
        }
        list_add_tail(popped, member);
    }
    s->prop_begin(s, c->db);
    s->prop_add(s, "SREM");
    s->prop_add_sds(s, argv[1]);
    for (list_node_t *node = popped->head; node != NULL; node = node->next)
    {
        s->prop_add_sds(s, (sds_t *)node->value);
    }
    c->w.array(&c->w, (long)popped->len);
    for (list_node_t *node = popped->head; node != NULL; node = node->next)
    {
        c->w.bulk_sds(&c->w, (sds_t *)node->value);
    }
    list_destroy(popped);
    if (set->count(set) == 0)
    {
        s->db_delete(s, c->db, argv[1]);
    }
    else
    {
        s->touch_key(s, c->db, argv[1]);
    }
}

static void srandmember_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    int has_count = (argc == 3);
    long long count = 1;
    if (has_count)
    {
        if (!cache_arg_ll(c, argv[2], &count))
        {
            return;
        }
    }
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        if (has_count)
        {
            reply_empty_array(c);
        }
        else
        {
            c->w.null(&c->w);
        }
        return;
    }
    if (obj->type != CACHE_OBJ_SET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    dict_t *set = obj->ptr.set;
    if (!has_count)
    {
        dict_entry_t *de = set->random(set);
        if (de == NULL)
        {
            c->w.null(&c->w);
        }
        else
        {
            c->w.bulk_sds(&c->w, (sds_t *)de->key);
        }
        return;
    }
    if (count == 0)
    {
        reply_empty_array(c);
        return;
    }
    if (count < 0)
    {
        long long n = -count;
        c->w.array(&c->w, n);
        for (long long i = 0; i < n; i++)
        {
            dict_entry_t *de = set->random(set);
            if (de != NULL)
            {
                c->w.bulk_sds(&c->w, (sds_t *)de->key);
            }
            else
            {
                c->w.null(&c->w);
            }
        }
        return;
    }
    unsigned long len = set->count(set);
    if ((unsigned long)count >= len)
    {
        c->w.array(&c->w, (long)len);
        dict_iter_t it;
        dict_iter_init(set, &it);
        dict_entry_t *de;
        while ((de = dict_iter_next(&it)) != NULL)
        {
            c->w.bulk_sds(&c->w, (sds_t *)de->key);
        }
        dict_iter_release(&it);
        return;
    }
    /* 随机不重复抽样：收集全部成员后做部分 Fisher-Yates */
    sds_t **members = (sds_t **)malloc(len * sizeof(sds_t *));
    if (members == NULL)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    unsigned long idx = 0;
    dict_iter_t it;
    dict_iter_init(set, &it);
    dict_entry_t *de;
    while ((de = dict_iter_next(&it)) != NULL && idx < len)
    {
        members[idx++] = (sds_t *)de->key;
    }
    dict_iter_release(&it);
    c->w.array(&c->w, (long)count);
    for (long long i = 0; i < count; i++)
    {
        unsigned long j = i + (unsigned long)(cache_rand64() % (idx - (unsigned long)i));
        sds_t *tmp = members[i];
        members[i] = members[j];
        members[j] = tmp;
        c->w.bulk_sds(&c->w, members[i]);
    }
    free(members);
}

static void smove_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *src = s->lookup_key_write(s, c->db, argv[1]);
    if (src == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (src->type != CACHE_OBJ_SET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    if (sds_eq(argv[1], argv[2]))
    {
        c->w.integer(&c->w, src->ptr.set->find(src->ptr.set, argv[3]) != NULL ? 1 : 0);
        return;
    }
    cache_obj_t *dst = s->lookup_key_write(s, c->db, argv[2]);
    if (dst != NULL && dst->type != CACHE_OBJ_SET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    if (src->ptr.set->find(src->ptr.set, argv[3]) == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    src->ptr.set->del(src->ptr.set, argv[3]);
    if (src->ptr.set->count(src->ptr.set) == 0)
    {
        s->db_delete(s, c->db, argv[1]);
    }
    else
    {
        s->touch_key(s, c->db, argv[1]);
    }
    if (dst == NULL)
    {
        dst = cache_obj_new_set();
        if (dst == NULL)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        sds_t *k = sds_dup(argv[2]);
        if (k == NULL || s->db_add(s, c->db, k, dst) != 0)
        {
            sds_free(k);
            cache_obj_free(dst);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
    }
    sds_t *m = sds_dup(argv[3]);
    if (m == NULL || dst->ptr.set->add(dst->ptr.set, m, (void *)1) != 1)
    {
        sds_free(m);
    }
    s->touch_key(s, c->db, argv[2]);
    c->w.integer(&c->w, 1);
}

/* 集合运算：返回新建 set 字典（member sds -> NULL） */
static dict_t *set_op_compute(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv,
                              int first_key, int op)
{
    /* op: 0 交, 1 并, 2 差 */
    cache_obj_t **objs = (cache_obj_t **)calloc((size_t)(argc - first_key), sizeof(cache_obj_t *));
    if (objs == NULL)
    {
        c->w.error(&c->w, "ERR out of memory");
        return NULL;
    }
    int n = argc - first_key;
    for (int i = 0; i < n; i++)
    {
        objs[i] = s->lookup_key_read(s, c->db, argv[first_key + i]);
        if (objs[i] != NULL && objs[i]->type != CACHE_OBJ_SET)
        {
            free(objs);
            cache_reply_wrongtype(c);
            return NULL;
        }
    }
    dict_t *res = dict_new_sds(NULL);
    if (res == NULL)
    {
        free(objs);
        c->w.error(&c->w, "ERR out of memory");
        return NULL;
    }
    if (op == 0)
    {
        /* SINTER：任一 key 不存在 -> 空 */
        int all_present = 1;
        for (int i = 0; i < n; i++)
        {
            if (objs[i] == NULL)
            {
                all_present = 0;
                break;
            }
        }
        if (all_present)
        {
            dict_t *first = objs[0]->ptr.set;
            dict_iter_t it;
            dict_iter_init(first, &it);
            dict_entry_t *de;
            while ((de = dict_iter_next(&it)) != NULL)
            {
                sds_t *m = (sds_t *)de->key;
                int ok = 1;
                for (int i = 1; i < n && ok; i++)
                {
                    if (objs[i]->ptr.set->find(objs[i]->ptr.set, m) == NULL)
                    {
                        ok = 0;
                    }
                }
                if (ok)
                {
                    sds_t *d = sds_dup(m);
                    if (d == NULL || res->add(res, d, NULL) != 1)
                    {
                        sds_free(d);
                    }
                }
            }
            dict_iter_release(&it);
        }
    }
    else if (op == 1)
    {
        for (int i = 0; i < n; i++)
        {
            if (objs[i] == NULL)
            {
                continue;
            }
            dict_iter_t it;
            dict_iter_init(objs[i]->ptr.set, &it);
            dict_entry_t *de;
            while ((de = dict_iter_next(&it)) != NULL)
            {
                sds_t *d = sds_dup((sds_t *)de->key);
                if (d == NULL || res->add(res, d, NULL) != 1)
                {
                    sds_free(d);
                }
            }
            dict_iter_release(&it);
        }
    }
    else
    {
        if (n > 0 && objs[0] != NULL)
        {
            dict_t *first = objs[0]->ptr.set;
            dict_iter_t it;
            dict_iter_init(first, &it);
            dict_entry_t *de;
            while ((de = dict_iter_next(&it)) != NULL)
            {
                sds_t *m = (sds_t *)de->key;
                int found = 0;
                for (int i = 1; i < n && !found; i++)
                {
                    if (objs[i] != NULL && objs[i]->ptr.set->find(objs[i]->ptr.set, m) != NULL)
                    {
                        found = 1;
                    }
                }
                if (!found)
                {
                    sds_t *d = sds_dup(m);
                    if (d == NULL || res->add(res, d, NULL) != 1)
                    {
                        sds_free(d);
                    }
                }
            }
            dict_iter_release(&it);
        }
    }
    free(objs);
    return res;
}

static void set_op_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv,
                       int op, int store)
{
    int first_key = store ? 2 : 1;
    if (argc - first_key < 1)
    {
        cache_reply_arity(c, store ? (op == 0 ? "sinterstore" : (op == 1 ? "sunionstore" : "sdiffstore"))
                                   : (op == 0 ? "sinter" : (op == 1 ? "sunion" : "sdiff")));
        return;
    }
    dict_t *res = set_op_compute(s, c, argc, argv, first_key, op);
    if (res == NULL)
    {
        return;
    }
    unsigned long n = res->count(res);
    if (!store)
    {
        c->w.set(&c->w, (long)n);
        dict_iter_t it;
        dict_iter_init(res, &it);
        dict_entry_t *de;
        while ((de = dict_iter_next(&it)) != NULL)
        {
            c->w.bulk_sds(&c->w, (sds_t *)de->key);
        }
        dict_iter_release(&it);
        res->destroy(res);
        return;
    }
    /* store 变体：先算完再覆盖 dest，允许 dest 与源 key 重叠 */
    s->db_delete(s, c->db, argv[1]);
    if (n == 0)
    {
        res->destroy(res);
        c->w.integer(&c->w, 0);
        return;
    }
    cache_obj_t *obj = cache_obj_new_set();
    if (obj == NULL)
    {
        res->destroy(res);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    obj->ptr.set->destroy(obj->ptr.set);
    obj->ptr.set = res;
    sds_t *k = sds_dup(argv[1]);
    if (k == NULL || s->db_add(s, c->db, k, obj) != 0)
    {
        sds_free(k);
        cache_obj_free(obj);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    c->w.integer(&c->w, (long long)n);
}

static void sinter_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    set_op_cmd(s, c, argc, argv, 0, 0);
}

static void sunion_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    set_op_cmd(s, c, argc, argv, 1, 0);
}

static void sdiff_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    set_op_cmd(s, c, argc, argv, 2, 0);
}

static void sinterstore_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    set_op_cmd(s, c, argc, argv, 0, 1);
}

static void sunionstore_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    set_op_cmd(s, c, argc, argv, 1, 1);
}

static void sdiffstore_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    set_op_cmd(s, c, argc, argv, 2, 1);
}

/* ============================================================
 * ZSET
 * ============================================================ */

typedef struct zbound
{
    double val;
    int ex;
} zbound_t;

typedef struct zlexbound
{
    int inf; /* -1 = -inf，1 = +inf，0 = 具体值 */
    int ex;
    sds_t val; /* 仅 inf==0 有效；buf 指向参数，不拥有 */
} zlexbound_t;

static int parse_score_bound(cache_client_t *c, const sds_t *arg, zbound_t *out)
{
    out->ex = 0;
    const char *p = arg->buf;
    size_t len = arg->len;
    if (len > 0 && p[0] == '(')
    {
        out->ex = 1;
        p++;
        len--;
    }
    if (!cache_string2d(p, len, &out->val))
    {
        c->w.error(&c->w, "ERR min or max is not a float");
        return 0;
    }
    return 1;
}

static int score_in_range(double score, const zbound_t *min, const zbound_t *max)
{
    if (min->ex ? !(score > min->val) : !(score >= min->val))
    {
        return 0;
    }
    if (max->ex ? !(score < max->val) : !(score <= max->val))
    {
        return 0;
    }
    return 1;
}

static int parse_lex_bound(cache_client_t *c, const sds_t *arg, zlexbound_t *out)
{
    if (arg->len == 1 && arg->buf[0] == '-')
    {
        out->inf = -1;
        out->ex = 0;
        out->val.buf = NULL;
        out->val.len = 0;
        return 1;
    }
    if (arg->len == 1 && arg->buf[0] == '+')
    {
        out->inf = 1;
        out->ex = 0;
        out->val.buf = NULL;
        out->val.len = 0;
        return 1;
    }
    if (arg->len >= 1 && (arg->buf[0] == '[' || arg->buf[0] == '('))
    {
        out->inf = 0;
        out->ex = (arg->buf[0] == '(');
        out->val.buf = arg->buf + 1;
        out->val.len = arg->len - 1;
        return 1;
    }
    c->w.error(&c->w, "ERR min or max not valid string range item");
    return 0;
}

static int lex_ge_min(const sds_t *ele, const zlexbound_t *min)
{
    if (min->inf < 0)
    {
        return 1;
    }
    if (min->inf > 0)
    {
        return 0;
    }
    int cmp = sds_cmp(ele, &min->val);
    return min->ex ? cmp > 0 : cmp >= 0;
}

static int lex_le_max(const sds_t *ele, const zlexbound_t *max)
{
    if (max->inf > 0)
    {
        return 1;
    }
    if (max->inf < 0)
    {
        return 0;
    }
    int cmp = sds_cmp(ele, &max->val);
    return max->ex ? cmp < 0 : cmp <= 0;
}

static void zadd_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    int nx = 0, xx = 0, gt = 0, lt = 0, ch = 0, incr = 0;
    int i = 2;
    for (; i < argc; i++)
    {
        if (sds_eq_case_cstr(argv[i], "nx"))
        {
            nx = 1;
        }
        else if (sds_eq_case_cstr(argv[i], "xx"))
        {
            xx = 1;
        }
        else if (sds_eq_case_cstr(argv[i], "gt"))
        {
            gt = 1;
        }
        else if (sds_eq_case_cstr(argv[i], "lt"))
        {
            lt = 1;
        }
        else if (sds_eq_case_cstr(argv[i], "ch"))
        {
            ch = 1;
        }
        else if (sds_eq_case_cstr(argv[i], "incr"))
        {
            incr = 1;
        }
        else
        {
            break;
        }
    }
    if (nx && (xx || gt || lt))
    {
        c->w.error(&c->w, "ERR GT, LT, and/or NX options at the same time are not compatible");
        return;
    }
    if (gt && lt)
    {
        c->w.error(&c->w, "ERR GT, LT, and/or NX options at the same time are not compatible");
        return;
    }
    int remaining = argc - i;
    if (remaining < 2 || (remaining % 2) != 0)
    {
        cache_reply_syntax(c);
        return;
    }
    int pairs = remaining / 2;
    if (incr && pairs != 1)
    {
        c->w.error(&c->w, "ERR INCR option supports a single increment-element pair");
        return;
    }
    double *scores = (double *)malloc((size_t)pairs * sizeof(double));
    if (scores == NULL)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    for (int p = 0; p < pairs; p++)
    {
        if (!cache_sds_to_double(argv[i + p * 2], &scores[p]) || isnan(scores[p]))
        {
            free(scores);
            c->w.error(&c->w, "ERR value is not a valid float");
            return;
        }
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_ZSET)
    {
        free(scores);
        cache_reply_wrongtype(c);
        return;
    }
    if (obj == NULL && xx)
    {
        free(scores);
        if (incr)
        {
            c->w.null(&c->w);
        }
        else
        {
            c->w.integer(&c->w, 0);
        }
        return;
    }
    long long added = 0, updated = 0;
    int created = 0;
    double incr_result = 0;
    int incr_done = 0;
    for (int p = 0; p < pairs; p++)
    {
        const sds_t *member = argv[i + p * 2 + 1];
        double score = scores[p];
        double old = 0;
        int exists = obj != NULL && zset_score(obj->ptr.zset, member, &old);
        if (nx && exists)
        {
            continue;
        }
        if (xx && !exists)
        {
            continue;
        }
        double newscore = score;
        if (incr)
        {
            newscore = (exists ? old : 0.0) + score;
            if (isnan(newscore) || isinf(newscore))
            {
                free(scores);
                c->w.error(&c->w, "ERR resulting score is not a number (NaN)");
                return;
            }
        }
        if (exists)
        {
            if ((gt && !(newscore > old)) || (lt && !(newscore < old)))
            {
                continue;
            }
            if (newscore == old)
            {
                if (incr)
                {
                    incr_result = newscore;
                    incr_done = 1;
                }
                continue;
            }
            sds_t *m = sds_dup(member);
            if (m == NULL || zset_insert(obj->ptr.zset, m, newscore) < 0)
            {
                sds_free(m);
                free(scores);
                c->w.error(&c->w, "ERR out of memory");
                return;
            }
            updated++;
            if (incr)
            {
                incr_result = newscore;
                incr_done = 1;
            }
        }
        else
        {
            if (obj == NULL)
            {
                obj = cache_obj_new_zset();
                if (obj == NULL)
                {
                    free(scores);
                    c->w.error(&c->w, "ERR out of memory");
                    return;
                }
                sds_t *k = sds_dup(argv[1]);
                if (k == NULL || s->db_add(s, c->db, k, obj) != 0)
                {
                    sds_free(k);
                    cache_obj_free(obj);
                    free(scores);
                    c->w.error(&c->w, "ERR out of memory");
                    return;
                }
                created = 1;
            }
            sds_t *m = sds_dup(member);
            if (m == NULL || zset_insert(obj->ptr.zset, m, newscore) < 0)
            {
                sds_free(m);
                free(scores);
                c->w.error(&c->w, "ERR out of memory");
                return;
            }
            added++;
            if (incr)
            {
                incr_result = newscore;
                incr_done = 1;
            }
        }
    }
    free(scores);
    if (obj != NULL && (added + updated > 0 || created))
    {
        s->touch_key(s, c->db, argv[1]);
    }
    if (incr)
    {
        if (incr_done)
        {
            c->w.double_val(&c->w, incr_result);
        }
        else
        {
            c->w.null(&c->w);
        }
    }
    else
    {
        c->w.integer(&c->w, ch ? (added + updated) : added);
    }
}

static void zscore_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.null(&c->w);
        return;
    }
    if (obj->type != CACHE_OBJ_ZSET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    double score = 0;
    if (!zset_score(obj->ptr.zset, argv[2], &score))
    {
        c->w.null(&c->w);
    }
    else
    {
        c->w.double_val(&c->w, score);
    }
}

static void zmscore_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_ZSET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    c->w.array(&c->w, argc - 2);
    for (int i = 2; i < argc; i++)
    {
        double score = 0;
        if (obj != NULL && zset_score(obj->ptr.zset, argv[i], &score))
        {
            c->w.double_val(&c->w, score);
        }
        else
        {
            c->w.null(&c->w);
        }
    }
}

static void zincrby_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    double delta = 0;
    if (!cache_arg_double(c, argv[2], &delta) || isnan(delta))
    {
        if (!c->w.last_error)
        {
            c->w.error(&c->w, "ERR value is not a valid float");
        }
        return;
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_ZSET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    double old = 0;
    int exists = obj != NULL && zset_score(obj->ptr.zset, argv[3], &old);
    double result = (exists ? old : 0.0) + delta;
    if (isnan(result) || isinf(result))
    {
        c->w.error(&c->w, "ERR resulting score is not a number (NaN)");
        return;
    }
    if (obj == NULL)
    {
        obj = cache_obj_new_zset();
        if (obj == NULL)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        sds_t *k = sds_dup(argv[1]);
        if (k == NULL || s->db_add(s, c->db, k, obj) != 0)
        {
            sds_free(k);
            cache_obj_free(obj);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
    }
    sds_t *m = sds_dup(argv[3]);
    if (m == NULL || zset_insert(obj->ptr.zset, m, result) < 0)
    {
        sds_free(m);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    s->touch_key(s, c->db, argv[1]);
    c->w.double_val(&c->w, result);
}

static void zcard_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_ZSET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    c->w.integer(&c->w, (long long)zset_count(obj->ptr.zset));
}

static void zcount_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    zbound_t min, max;
    if (!parse_score_bound(c, argv[2], &min) || !parse_score_bound(c, argv[3], &max))
    {
        return;
    }
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_ZSET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    long long count = 0;
    zskiplist_t *zsl = obj->ptr.zset->zsl;
    for (zskiplist_node_t *n = zsl->header->level[0].forward; n != NULL; n = n->level[0].forward)
    {
        if (score_in_range(n->score, &min, &max))
        {
            count++;
        }
    }
    c->w.integer(&c->w, count);
}

/* 收集 zrange 结果节点 */
typedef struct zresult
{
    zskiplist_node_t **nodes;
    long len;
    long cap;
} zresult_t;

static int zresult_push(zresult_t *r, zskiplist_node_t *n)
{
    if (r->len >= r->cap)
    {
        long ncap = r->cap == 0 ? 16 : r->cap * 2;
        zskiplist_node_t **nn = (zskiplist_node_t **)realloc(
            r->nodes, (size_t)ncap * sizeof(zskiplist_node_t *));
        if (nn == NULL)
        {
            return -1;
        }
        r->nodes = nn;
        r->cap = ncap;
    }
    r->nodes[r->len++] = n;
    return 0;
}

static void zrange_cmd_generic(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv,
                               int mode_default, int rev_default, int cmd_kind)
{
    /* cmd_kind: 0=ZRANGE 1=ZREVRANGE 2=ZRANGEBYSCORE 3=ZREVRANGEBYSCORE 4=ZRANGEBYLEX 5=ZREVRANGEBYLEX */
    const sds_t *key = argv[1];
    int mode = mode_default; /* 0=rank 1=score 2=lex */
    int rev = rev_default;
    int withscores = 0;
    long long offset = 0, count = -1;
    int has_limit = 0;
    int opt_start = 4;
    if (cmd_kind == 0)
    {
        for (int i = opt_start; i < argc; i++)
        {
            if (sds_eq_case_cstr(argv[i], "byscore"))
            {
                if (mode != 0)
                {
                    cache_reply_syntax(c);
                    return;
                }
                mode = 1;
            }
            else if (sds_eq_case_cstr(argv[i], "bylex"))
            {
                if (mode != 0)
                {
                    cache_reply_syntax(c);
                    return;
                }
                mode = 2;
            }
            else if (sds_eq_case_cstr(argv[i], "rev"))
            {
                rev = 1;
            }
            else if (sds_eq_case_cstr(argv[i], "withscores"))
            {
                withscores = 1;
            }
            else if (sds_eq_case_cstr(argv[i], "limit") && i + 2 < argc)
            {
                if (!cache_arg_ll(c, argv[++i], &offset) || !cache_arg_ll(c, argv[++i], &count))
                {
                    return;
                }
                has_limit = 1;
            }
            else
            {
                cache_reply_syntax(c);
                return;
            }
        }
    }
    else if (cmd_kind == 1)
    {
        for (int i = 4; i < argc; i++)
        {
            if (sds_eq_case_cstr(argv[i], "withscores"))
            {
                withscores = 1;
            }
            else
            {
                cache_reply_syntax(c);
                return;
            }
        }
    }
    else
    {
        for (int i = 4; i < argc; i++)
        {
            if (sds_eq_case_cstr(argv[i], "withscores") && (cmd_kind == 2 || cmd_kind == 3))
            {
                withscores = 1;
            }
            else if (sds_eq_case_cstr(argv[i], "limit") && i + 2 < argc)
            {
                if (!cache_arg_ll(c, argv[++i], &offset) || !cache_arg_ll(c, argv[++i], &count))
                {
                    return;
                }
                has_limit = 1;
            }
            else
            {
                cache_reply_syntax(c);
                return;
            }
        }
    }
    if (mode == 0 && has_limit)
    {
        cache_reply_syntax(c);
        return;
    }
    /* 校验参数并收集 */
    zbound_t smin, smax;
    zlexbound_t lmin, lmax;
    long long rank_start = 0, rank_end = -1;
    if (mode == 0)
    {
        if (!cache_arg_ll(c, argv[2], &rank_start) || !cache_arg_ll(c, argv[3], &rank_end))
        {
            return;
        }
    }
    else if (mode == 1)
    {
        const sds_t *minarg = argv[2];
        const sds_t *maxarg = argv[3];
        if (rev)
        {
            minarg = argv[3];
            maxarg = argv[2];
        }
        if (!parse_score_bound(c, minarg, &smin) || !parse_score_bound(c, maxarg, &smax))
        {
            return;
        }
    }
    else
    {
        const sds_t *minarg = argv[2];
        const sds_t *maxarg = argv[3];
        if (rev)
        {
            minarg = argv[3];
            maxarg = argv[2];
        }
        if (!parse_lex_bound(c, minarg, &lmin) || !parse_lex_bound(c, maxarg, &lmax))
        {
            return;
        }
    }
    cache_obj_t *obj = s->lookup_key_read(s, c->db, key);
    if (obj == NULL)
    {
        reply_empty_array(c);
        return;
    }
    if (obj->type != CACHE_OBJ_ZSET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    zskiplist_t *zsl = obj->ptr.zset->zsl;
    zresult_t res;
    memset(&res, 0, sizeof(res));
    long long len = (long long)zsl->length;
    if (mode == 0)
    {
        if (rank_start < 0)
        {
            rank_start += len;
        }
        if (rank_end < 0)
        {
            rank_end += len;
        }
        if (rank_start < 0)
        {
            rank_start = 0;
        }
        if (rank_end >= len)
        {
            rank_end = len - 1;
        }
        if (len > 0 && rank_start <= rank_end && rank_start < len && rank_end >= 0)
        {
            long long n = rank_end - rank_start + 1;
            zskiplist_node_t *node;
            if (!rev)
            {
                node = zsl_get_element_by_rank(zsl, (unsigned long)(rank_start + 1));
                for (long long i = 0; i < n && node != NULL; i++)
                {
                    zresult_push(&res, node);
                    node = node->level[0].forward;
                }
            }
            else
            {
                unsigned long target_rank = (unsigned long)(len - rank_start);
                node = zsl_get_element_by_rank(zsl, target_rank);
                for (long long i = 0; i < n && node != NULL; i++)
                {
                    zresult_push(&res, node);
                    node = node->backward;
                }
            }
        }
    }
    else
    {
        long long matched = 0;
        long long skipped = 0;
        zskiplist_node_t *node = rev ? zsl->tail : zsl->header->level[0].forward;
        while (node != NULL)
        {
            int in = 0;
            if (mode == 1)
            {
                in = score_in_range(node->score, &smin, &smax);
            }
            else
            {
                in = lex_ge_min(node->ele, &lmin) && lex_le_max(node->ele, &lmax);
            }
            if (in)
            {
                if (skipped < offset)
                {
                    skipped++;
                }
                else if (count < 0 || matched < count)
                {
                    zresult_push(&res, node);
                    matched++;
                }
                else if (count >= 0)
                {
                    break;
                }
            }
            node = rev ? node->backward : node->level[0].forward;
        }
    }
    cache_reply_zset_begin(c, res.len, withscores);
    for (long i = 0; i < res.len; i++)
    {
        cache_reply_zset_item(c, res.nodes[i]->ele, res.nodes[i]->score, withscores);
    }
    free(res.nodes);
}

static void zrange_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    zrange_cmd_generic(s, c, argc, argv, 0, 0, 0);
}

static void zrevrange_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    zrange_cmd_generic(s, c, argc, argv, 0, 1, 1);
}

static void zrangebyscore_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    zrange_cmd_generic(s, c, argc, argv, 1, 0, 2);
}

static void zrevrangebyscore_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    zrange_cmd_generic(s, c, argc, argv, 1, 1, 3);
}

static void zrangebylex_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    zrange_cmd_generic(s, c, argc, argv, 2, 0, 4);
}

static void zrevrangebylex_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    zrange_cmd_generic(s, c, argc, argv, 2, 1, 5);
}

static void zrank_generic(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv, int rev)
{
    int withscore = 0;
    if (argc > 3)
    {
        if (argc == 4 && sds_eq_case_cstr(argv[3], "withscore"))
        {
            withscore = 1;
        }
        else
        {
            cache_reply_syntax(c);
            return;
        }
    }
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_ZSET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    if (obj == NULL)
    {
        if (withscore)
        {
            c->w.null_array(&c->w);
        }
        else
        {
            c->w.null(&c->w);
        }
        return;
    }
    double score = 0;
    if (!zset_score(obj->ptr.zset, argv[2], &score))
    {
        if (withscore)
        {
            c->w.null_array(&c->w);
        }
        else
        {
            c->w.null(&c->w);
        }
        return;
    }
    unsigned long rank1 = zsl_get_rank(obj->ptr.zset->zsl, score, argv[2]);
    if (rank1 == 0)
    {
        if (withscore)
        {
            c->w.null_array(&c->w);
        }
        else
        {
            c->w.null(&c->w);
        }
        return;
    }
    long long rank0 = (long long)rank1 - 1;
    if (rev)
    {
        rank0 = (long long)zset_count(obj->ptr.zset) - 1 - rank0;
    }
    if (withscore)
    {
        c->w.array(&c->w, 2);
        c->w.integer(&c->w, rank0);
        c->w.double_val(&c->w, score);
    }
    else
    {
        c->w.integer(&c->w, rank0);
    }
}

static void zrank_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    zrank_generic(s, c, argc, argv, 0);
}

static void zrevrank_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    zrank_generic(s, c, argc, argv, 1);
}

static void zrem_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_ZSET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    long long removed = 0;
    for (int i = 2; i < argc; i++)
    {
        if (zset_remove(obj->ptr.zset, argv[i]))
        {
            removed++;
        }
    }
    if (removed > 0)
    {
        if (zset_count(obj->ptr.zset) == 0)
        {
            s->db_delete(s, c->db, argv[1]);
        }
        else
        {
            s->touch_key(s, c->db, argv[1]);
        }
    }
    c->w.integer(&c->w, removed);
}

/* 收集区间内成员副本，再统一删除，返回删除个数 */
static void zremrange_generic(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv,
                              int mode)
{
    (void)argc;
    zbound_t smin, smax;
    zlexbound_t lmin, lmax;
    long long start = 0, stop = 0;
    if (mode == 0)
    {
        if (!cache_arg_ll(c, argv[2], &start) || !cache_arg_ll(c, argv[3], &stop))
        {
            return;
        }
    }
    else if (mode == 1)
    {
        if (!parse_score_bound(c, argv[2], &smin) || !parse_score_bound(c, argv[3], &smax))
        {
            return;
        }
    }
    else
    {
        if (!parse_lex_bound(c, argv[2], &lmin) || !parse_lex_bound(c, argv[3], &lmax))
        {
            return;
        }
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_ZSET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    zskiplist_t *zsl = obj->ptr.zset->zsl;
    long long len = (long long)zsl->length;
    if (mode == 0)
    {
        if (start < 0)
        {
            start += len;
        }
        if (stop < 0)
        {
            stop += len;
        }
        if (start < 0)
        {
            start = 0;
        }
        if (stop >= len)
        {
            stop = len - 1;
        }
    }
    list_t *members = list_new_sds();
    if (members == NULL)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    long long idx = 0;
    for (zskiplist_node_t *n = zsl->header->level[0].forward; n != NULL; n = n->level[0].forward)
    {
        int del = 0;
        if (mode == 0)
        {
            del = (idx >= start && idx <= stop);
        }
        else if (mode == 1)
        {
            del = score_in_range(n->score, &smin, &smax);
        }
        else
        {
            del = lex_ge_min(n->ele, &lmin) && lex_le_max(n->ele, &lmax);
        }
        if (del)
        {
            sds_t *m = sds_dup(n->ele);
            if (m != NULL)
            {
                list_add_tail(members, m);
            }
        }
        idx++;
    }
    long long removed = 0;
    for (list_node_t *n = members->head; n != NULL; n = n->next)
    {
        if (zset_remove(obj->ptr.zset, (sds_t *)n->value))
        {
            removed++;
        }
    }
    list_destroy(members);
    if (removed > 0)
    {
        if (zset_count(obj->ptr.zset) == 0)
        {
            s->db_delete(s, c->db, argv[1]);
        }
        else
        {
            s->touch_key(s, c->db, argv[1]);
        }
    }
    c->w.integer(&c->w, removed);
}

static void zremrangebyrank_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    zremrange_generic(s, c, argc, argv, 0);
}

static void zremrangebyscore_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    zremrange_generic(s, c, argc, argv, 1);
}

static void zremrangebylex_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    zremrange_generic(s, c, argc, argv, 2);
}

static void zlexcount_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    zlexbound_t lmin, lmax;
    if (!parse_lex_bound(c, argv[2], &lmin) || !parse_lex_bound(c, argv[3], &lmax))
    {
        return;
    }
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_ZSET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    long long count = 0;
    zskiplist_t *zsl = obj->ptr.zset->zsl;
    for (zskiplist_node_t *n = zsl->header->level[0].forward; n != NULL; n = n->level[0].forward)
    {
        if (lex_ge_min(n->ele, &lmin) && lex_le_max(n->ele, &lmax))
        {
            count++;
        }
    }
    c->w.integer(&c->w, count);
}

static void zpopminmax_generic(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv,
                               int max)
{
    int count_given = (argc == 3);
    long long count = 1;
    if (count_given)
    {
        if (!cache_arg_ll(c, argv[2], &count))
        {
            return;
        }
        if (count < 0)
        {
            c->w.error(&c->w, "ERR value is out of range, must be positive");
            return;
        }
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj == NULL)
    {
        reply_empty_array(c);
        return;
    }
    if (obj->type != CACHE_OBJ_ZSET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    zskiplist_t *zsl = obj->ptr.zset->zsl;
    long long len = (long long)zsl->length;
    if (count == 0 || len == 0)
    {
        reply_empty_array(c);
        return;
    }
    if (count > len)
    {
        count = len;
    }
    if (count_given && c->resp > 2)
    {
        c->w.array(&c->w, count);
    }
    else if (count_given)
    {
        c->w.array(&c->w, count * 2);
    }
    else
    {
        c->w.array(&c->w, 2);
    }
    for (long long i = 0; i < count; i++)
    {
        zskiplist_node_t *n = max ? zsl->tail : zsl->header->level[0].forward;
        if (n == NULL)
        {
            break;
        }
        sds_t *m = sds_dup(n->ele);
        double score = n->score;
        zset_remove(obj->ptr.zset, n->ele);
        if (m == NULL)
        {
            c->w.null(&c->w);
            continue;
        }
        if (count_given && c->resp > 2)
        {
            c->w.array(&c->w, 2);
        }
        c->w.bulk_sds(&c->w, m);
        c->w.double_val(&c->w, score);
        sds_free(m);
    }
    if (zset_count(obj->ptr.zset) == 0)
    {
        s->db_delete(s, c->db, argv[1]);
    }
    else
    {
        s->touch_key(s, c->db, argv[1]);
    }
}

static void zpopmin_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    zpopminmax_generic(s, c, argc, argv, 0);
}

static void zpopmax_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    zpopminmax_generic(s, c, argc, argv, 1);
}

/* ============================================================
 * 命令表
 * ============================================================ */

const cache_cmd_def_t cache_cmd_table_coll[] = {
    /* list */
    {"lpush", -3, CMD_WRITE, lpush_cmd},
    {"rpush", -3, CMD_WRITE, rpush_cmd},
    {"lpushx", -3, CMD_WRITE, lpushx_cmd},
    {"rpushx", -3, CMD_WRITE, rpushx_cmd},
    {"lpop", -2, CMD_WRITE, lpop_cmd},
    {"rpop", -2, CMD_WRITE, rpop_cmd},
    {"llen", 2, CMD_READONLY, llen_cmd},
    {"lrange", 4, CMD_READONLY, lrange_cmd},
    {"lindex", 3, CMD_READONLY, lindex_cmd},
    {"lset", 4, CMD_WRITE, lset_cmd},
    {"lrem", 4, CMD_WRITE, lrem_cmd},
    {"ltrim", 4, CMD_WRITE, ltrim_cmd},
    {"linsert", 5, CMD_WRITE, linsert_cmd},
    {"lmove", 5, CMD_WRITE, lmove_cmd},
    {"rpoplpush", 3, CMD_WRITE, rpoplpush_cmd},
    {"blpop", -3, CMD_WRITE | CMD_NOSCRIPT, blpop_cmd},
    {"brpop", -3, CMD_WRITE | CMD_NOSCRIPT, brpop_cmd},
    /* hash */
    {"hset", -4, CMD_WRITE, hset_cmd},
    {"hmset", -4, CMD_WRITE, hmset_cmd},
    {"hsetnx", 4, CMD_WRITE, hsetnx_cmd},
    {"hget", 3, CMD_READONLY, hget_cmd},
    {"hmget", -3, CMD_READONLY, hmget_cmd},
    {"hgetall", 2, CMD_READONLY, hgetall_cmd},
    {"hdel", -3, CMD_WRITE, hdel_cmd},
    {"hexists", 3, CMD_READONLY, hexists_cmd},
    {"hlen", 2, CMD_READONLY, hlen_cmd},
    {"hkeys", 2, CMD_READONLY, hkeys_cmd},
    {"hvals", 2, CMD_READONLY, hvals_cmd},
    {"hincrby", 4, CMD_WRITE, hincrby_cmd},
    {"hincrbyfloat", 4, CMD_WRITE, hincrbyfloat_cmd},
    {"hstrlen", 3, CMD_READONLY, hstrlen_cmd},
    {"hscan", -3, CMD_READONLY, hscan_cmd},
    /* set */
    {"sadd", -3, CMD_WRITE, sadd_cmd},
    {"srem", -3, CMD_WRITE, srem_cmd},
    {"smembers", 2, CMD_READONLY, smembers_cmd},
    {"sismember", 3, CMD_READONLY, sismember_cmd},
    {"smismember", -3, CMD_READONLY, smismember_cmd},
    {"scard", 2, CMD_READONLY, scard_cmd},
    {"spop", -2, CMD_WRITE, spop_cmd},
    {"srandmember", -2, CMD_READONLY, srandmember_cmd},
    {"smove", 4, CMD_WRITE, smove_cmd},
    {"sinter", -2, CMD_READONLY, sinter_cmd},
    {"sunion", -2, CMD_READONLY, sunion_cmd},
    {"sdiff", -2, CMD_READONLY, sdiff_cmd},
    {"sinterstore", -3, CMD_WRITE, sinterstore_cmd},
    {"sunionstore", -3, CMD_WRITE, sunionstore_cmd},
    {"sdiffstore", -3, CMD_WRITE, sdiffstore_cmd},
    {"sscan", -3, CMD_READONLY, sscan_cmd},
    /* zset */
    {"zadd", -4, CMD_WRITE, zadd_cmd},
    {"zscore", 3, CMD_READONLY, zscore_cmd},
    {"zmscore", -3, CMD_READONLY, zmscore_cmd},
    {"zincrby", 4, CMD_WRITE, zincrby_cmd},
    {"zcard", 2, CMD_READONLY, zcard_cmd},
    {"zcount", 4, CMD_READONLY, zcount_cmd},
    {"zrange", -4, CMD_READONLY, zrange_cmd},
    {"zrevrange", -4, CMD_READONLY, zrevrange_cmd},
    {"zrangebyscore", -4, CMD_READONLY, zrangebyscore_cmd},
    {"zrevrangebyscore", -4, CMD_READONLY, zrevrangebyscore_cmd},
    {"zrangebylex", -4, CMD_READONLY, zrangebylex_cmd},
    {"zrevrangebylex", -4, CMD_READONLY, zrevrangebylex_cmd},
    {"zrank", -3, CMD_READONLY, zrank_cmd},
    {"zrevrank", -3, CMD_READONLY, zrevrank_cmd},
    {"zrem", -3, CMD_WRITE, zrem_cmd},
    {"zremrangebyrank", 4, CMD_WRITE, zremrangebyrank_cmd},
    {"zremrangebyscore", 4, CMD_WRITE, zremrangebyscore_cmd},
    {"zremrangebylex", 4, CMD_WRITE, zremrangebylex_cmd},
    {"zlexcount", 4, CMD_READONLY, zlexcount_cmd},
    {"zpopmin", -2, CMD_WRITE, zpopmin_cmd},
    {"zpopmax", -2, CMD_WRITE, zpopmax_cmd},
    {"zscan", -3, CMD_READONLY, zscan_cmd},
    {NULL, 0, 0, NULL},
};