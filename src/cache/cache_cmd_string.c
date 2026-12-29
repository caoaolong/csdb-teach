#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cache_cmd.h"
#include "cache_db.h"
#include "cache_obj.h"
#include "cache_util.h"

/* ================= 通用辅助 ================= */

static int parse_unsigned_cursor(const sds_t *arg, unsigned long long *out)
{
    if (arg == NULL || arg->len == 0 || arg->len > 20)
    {
        return 0;
    }
    unsigned long long v = 0;
    for (size_t i = 0; i < arg->len; i++)
    {
        if (arg->buf[i] < '0' || arg->buf[i] > '9')
        {
            return 0;
        }
        unsigned long long d = (unsigned long long)(arg->buf[i] - '0');
        if (v > (ULLONG_MAX - d) / 10)
        {
            return 0;
        }
        v = v * 10 + d;
    }
    *out = v;
    return 1;
}

static int is_expired_now(cache_server_t *s, int dbidx, const sds_t *key)
{
    cache_db_t *db = s->dbs[dbidx];
    uint64_t when = cache_db_get_expire(db, key);
    return when != 0 && when <= cache_mstime();
}

/* ================= 过期命令族 ================= */

#define EXPIRE_MODE_SEC 0
#define EXPIRE_MODE_MS 1
#define EXPIRE_MODE_AT_SEC 2
#define EXPIRE_MODE_AT_MS 3

static int expire_generic(cache_client_t *c, cache_server_t *s, int argc, sds_t **argv, int mode)
{
    const sds_t *key = argv[1];
    long long raw = 0;
    if (!cache_arg_ll(c, argv[2], &raw))
    {
        return 0;
    }
    int nx = 0, xx = 0, gt = 0, lt = 0;
    for (int i = 3; i < argc; i++)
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
        else
        {
            cache_reply_syntax(c);
            return 0;
        }
    }
    if ((nx && (xx || gt || lt)) || (gt && lt))
    {
        c->w.error(&c->w, "ERR NX and XX, GT or LT options at the same time are not compatible");
        return 0;
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, key);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return 0;
    }
    uint64_t now = cache_mstime();
    uint64_t when = 0;
    int past = 0;
    if (mode == EXPIRE_MODE_SEC || mode == EXPIRE_MODE_MS)
    {
        long long delta_ms = 0;
        if (mode == EXPIRE_MODE_SEC)
        {
            if (raw > LLONG_MAX / 1000)
            {
                delta_ms = LLONG_MAX;
            }
            else
            {
                delta_ms = raw * 1000;
            }
        }
        else
        {
            delta_ms = raw;
        }
        if (delta_ms <= 0)
        {
            past = 1;
            when = now;
        }
        else
        {
            uint64_t add = (uint64_t)delta_ms;
            when = (now > UINT64_MAX - add) ? UINT64_MAX : now + add;
        }
    }
    else
    {
        long long abs_ms = 0;
        if (mode == EXPIRE_MODE_AT_SEC)
        {
            if (raw > LLONG_MAX / 1000)
            {
                abs_ms = LLONG_MAX;
            }
            else if (raw < LLONG_MIN / 1000)
            {
                abs_ms = LLONG_MIN;
            }
            else
            {
                abs_ms = raw * 1000;
            }
        }
        else
        {
            abs_ms = raw;
        }
        if (abs_ms <= (long long)now)
        {
            past = 1;
            when = now;
        }
        else
        {
            when = (uint64_t)abs_ms;
        }
    }
    uint64_t current = cache_db_get_expire(s->dbs[c->db], key);
    if (nx && current != 0)
    {
        c->w.integer(&c->w, 0);
        return 0;
    }
    if (xx && current == 0)
    {
        c->w.integer(&c->w, 0);
        return 0;
    }
    if (gt && (current == 0 || when <= current))
    {
        c->w.integer(&c->w, 0);
        return 0;
    }
    if (lt && current != 0 && when >= current)
    {
        c->w.integer(&c->w, 0);
        return 0;
    }
    if (past)
    {
        s->prop_begin(s, c->db);
        s->prop_add(s, "DEL");
        s->prop_add_sds(s, key);
        s->db_delete(s, c->db, key);
        c->w.integer(&c->w, 1);
        return 0;
    }
    if (cache_db_set_expire(s->dbs[c->db], key, when) != 1)
    {
        c->w.integer(&c->w, 0);
        return 0;
    }
    s->touch_key(s, c->db, key);
    s->prop_begin(s, c->db);
    s->prop_add(s, "PEXPIREAT");
    s->prop_add_sds(s, key);
    s->prop_add_ll(s, (long long)when);
    c->w.integer(&c->w, 1);
    return 0;
}

static void expire_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    expire_generic(c, s, argc, argv, EXPIRE_MODE_SEC);
}

static void pexpire_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    expire_generic(c, s, argc, argv, EXPIRE_MODE_MS);
}

static void expireat_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    expire_generic(c, s, argc, argv, EXPIRE_MODE_AT_SEC);
}

static void pexpireat_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    expire_generic(c, s, argc, argv, EXPIRE_MODE_AT_MS);
}

static void ttl_generic(cache_server_t *s, cache_client_t *c, const sds_t *key, int output_ms)
{
    cache_obj_t *obj = s->lookup_key_read(s, c->db, key);
    if (obj == NULL)
    {
        c->w.integer(&c->w, -2);
        return;
    }
    uint64_t when = cache_db_get_expire(s->dbs[c->db], key);
    if (when == 0)
    {
        c->w.integer(&c->w, -1);
        return;
    }
    uint64_t now = cache_mstime();
    if (when <= now)
    {
        c->w.integer(&c->w, -2);
        return;
    }
    uint64_t rem = when - now;
    if (output_ms)
    {
        c->w.integer(&c->w, (long long)rem);
    }
    else
    {
        c->w.integer(&c->w, (long long)((rem + 500) / 1000));
    }
}

static void ttl_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    ttl_generic(s, c, argv[1], 0);
}

static void pttl_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    ttl_generic(s, c, argv[1], 1);
}

static void expiretime_generic(cache_server_t *s, cache_client_t *c, const sds_t *key, int ms)
{
    cache_obj_t *obj = s->lookup_key_read(s, c->db, key);
    if (obj == NULL)
    {
        c->w.integer(&c->w, -2);
        return;
    }
    uint64_t when = cache_db_get_expire(s->dbs[c->db], key);
    if (when == 0)
    {
        c->w.integer(&c->w, -1);
        return;
    }
    c->w.integer(&c->w, ms ? (long long)when : (long long)(when / 1000));
}

static void expiretime_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    expiretime_generic(s, c, argv[1], 0);
}

static void pexpiretime_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    expiretime_generic(s, c, argv[1], 1);
}

static void persist_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (cache_db_remove_expire(s->dbs[c->db], argv[1]))
    {
        s->touch_key(s, c->db, argv[1]);
        c->w.integer(&c->w, 1);
    }
    else
    {
        c->w.integer(&c->w, 0);
    }
}

/* ================= 通用 key 命令 ================= */

static void del_generic(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    long long deleted = 0;
    for (int i = 1; i < argc; i++)
    {
        if (s->expire_if_needed(s, c->db, argv[i]))
        {
            continue; /* 已过期视为不存在，expire_if_needed 已删除 */
        }
        if (s->db_delete(s, c->db, argv[i]))
        {
            deleted++;
        }
    }
    c->w.integer(&c->w, deleted);
}

static void del_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    del_generic(s, c, argc, argv);
}

static void unlink_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    del_generic(s, c, argc, argv);
}

static void exists_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    long long count = 0;
    for (int i = 1; i < argc; i++)
    {
        if (s->lookup_key_read(s, c->db, argv[i]) != NULL)
        {
            count++;
        }
    }
    c->w.integer(&c->w, count);
}

static void type_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    c->w.simple(&c->w, cache_obj_type_name(obj));
}

typedef struct keys_scan_ctx
{
    cache_server_t *s;
    int dbidx;
    uint64_t now;
    const sds_t *pattern;
    const char *type_filter;
    list_t *matches; /* sds 链表 */
} keys_scan_ctx_t;

static void keys_dict_cb(void *priv, dict_entry_t *de)
{
    keys_scan_ctx_t *ctx = (keys_scan_ctx_t *)priv;
    const sds_t *key = (const sds_t *)de->key;
    cache_db_t *db = ctx->s->dbs[ctx->dbidx];
    uint64_t when = cache_db_get_expire(db, key);
    if (when != 0 && when <= ctx->now)
    {
        return;
    }
    if (ctx->pattern != NULL && !cache_stringmatch(ctx->pattern, key))
    {
        return;
    }
    if (ctx->type_filter != NULL)
    {
        cache_obj_t *obj = (cache_obj_t *)de->val;
        if (strcmp(cache_obj_type_name(obj), ctx->type_filter) != 0)
        {
            return;
        }
    }
    sds_t *dup = sds_dup(key);
    if (dup != NULL)
    {
        list_add_tail(ctx->matches, dup);
    }
}

static void keys_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    keys_scan_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.s = s;
    ctx.dbidx = c->db;
    ctx.now = cache_mstime();
    ctx.pattern = argv[1];
    ctx.matches = list_new_sds();
    if (ctx.matches == NULL)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    dict_t *dict = s->dbs[c->db]->dict;
    dict_iter_t it;
    dict_iter_init(dict, &it);
    dict_entry_t *de;
    while ((de = dict_iter_next(&it)) != NULL)
    {
        keys_dict_cb(&ctx, de);
    }
    dict_iter_release(&it);
    c->w.array(&c->w, (long)ctx.matches->len);
    for (list_node_t *n = ctx.matches->head; n != NULL; n = n->next)
    {
        c->w.bulk_sds(&c->w, (sds_t *)n->value);
    }
    list_destroy(ctx.matches);
}

static void scan_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    unsigned long long cursor_in = 0;
    if (!parse_unsigned_cursor(argv[1], &cursor_in))
    {
        c->w.error(&c->w, "ERR invalid cursor");
        return;
    }
    const sds_t *pattern = NULL;
    long long count = 10;
    const char *type_filter = NULL;
    char type_buf[32];
    for (int i = 2; i < argc; i++)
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
        else if (sds_eq_case_cstr(argv[i], "type") && i + 1 < argc)
        {
            sds_t *t = argv[++i];
            size_t n = t->len < sizeof(type_buf) - 1 ? t->len : sizeof(type_buf) - 1;
            for (size_t j = 0; j < n; j++)
            {
                type_buf[j] = (char)tolower((unsigned char)t->buf[j]);
            }
            type_buf[n] = '\0';
            type_filter = type_buf;
        }
        else
        {
            cache_reply_syntax(c);
            return;
        }
    }
    keys_scan_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.s = s;
    ctx.dbidx = c->db;
    ctx.now = cache_mstime();
    ctx.pattern = pattern;
    ctx.type_filter = type_filter;
    ctx.matches = list_new_sds();
    if (ctx.matches == NULL)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    dict_t *dict = s->dbs[c->db]->dict;
    unsigned long cursor = (unsigned long)cursor_in;
    int max_iters = (int)(count * 10 + 100);
    if (max_iters > 10000)
    {
        max_iters = 10000;
    }
    int iter = 0;
    do
    {
        cursor = dict->scan(dict, cursor, keys_dict_cb, &ctx);
        iter++;
    } while (cursor != 0 && (long long)ctx.matches->len < count && iter < max_iters);

    char cursor_buf[32];
    snprintf(cursor_buf, sizeof(cursor_buf), "%lu", cursor);
    c->w.array(&c->w, 2);
    c->w.bulk_cstr(&c->w, cursor_buf);
    c->w.array(&c->w, (long)ctx.matches->len);
    for (list_node_t *n = ctx.matches->head; n != NULL; n = n->next)
    {
        c->w.bulk_sds(&c->w, (sds_t *)n->value);
    }
    list_destroy(ctx.matches);
}

static void randomkey_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    (void)argv;
    cache_db_t *db = s->dbs[c->db];
    for (int tries = 0; tries < 1000; tries++)
    {
        dict_entry_t *de = db->dict->random(db->dict);
        if (de == NULL)
        {
            c->w.null(&c->w);
            return;
        }
        sds_t *key = (sds_t *)de->key;
        if (is_expired_now(s, c->db, key))
        {
            s->expire_if_needed(s, c->db, key);
            continue;
        }
        c->w.bulk_sds(&c->w, key);
        return;
    }
    c->w.null(&c->w);
}

static void rename_generic(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv, int nx)
{
    (void)argc;
    const sds_t *src = argv[1];
    const sds_t *dst = argv[2];
    cache_obj_t *obj = s->lookup_key_write(s, c->db, src);
    if (obj == NULL)
    {
        c->w.error(&c->w, "ERR no such key");
        return;
    }
    if (sds_eq(src, dst))
    {
        if (nx)
        {
            c->w.integer(&c->w, 0);
        }
        else
        {
            c->w.simple(&c->w, "OK");
        }
        return;
    }
    cache_obj_t *dest = s->lookup_key_write(s, c->db, dst);
    if (nx && dest != NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    uint64_t expire = 0;
    cache_obj_t *taken = s->db_take(s, c->db, src, &expire);
    if (taken == NULL)
    {
        c->w.error(&c->w, "ERR no such key");
        return;
    }
    s->touch_key(s, c->db, src);
    if (dest != NULL)
    {
        s->db_delete(s, c->db, dst);
    }
    sds_t *newkey = sds_dup(dst);
    if (newkey == NULL)
    {
        cache_obj_free(taken);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    s->db_add(s, c->db, newkey, taken);
    if (expire != 0)
    {
        cache_db_set_expire(s->dbs[c->db], dst, expire);
    }
    if (nx)
    {
        c->w.integer(&c->w, 1);
    }
    else
    {
        c->w.simple(&c->w, "OK");
    }
}

static void rename_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    rename_generic(s, c, argc, argv, 0);
}

static void renamenx_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    rename_generic(s, c, argc, argv, 1);
}

static void copy_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    const sds_t *src = argv[1];
    const sds_t *dst = argv[2];
    int target_db = c->db;
    int replace = 0;
    for (int i = 3; i < argc; i++)
    {
        if (sds_eq_case_cstr(argv[i], "replace"))
        {
            replace = 1;
        }
        else if (sds_eq_case_cstr(argv[i], "db") && i + 1 < argc)
        {
            long long v = 0;
            if (!cache_arg_ll(c, argv[++i], &v))
            {
                return;
            }
            if (v < 0 || v >= s->dbnum)
            {
                c->w.error(&c->w, "ERR DB index is out of range");
                return;
            }
            target_db = (int)v;
        }
        else
        {
            cache_reply_syntax(c);
            return;
        }
    }
    cache_obj_t *obj = s->lookup_key_read(s, c->db, src);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (target_db == c->db && sds_eq(src, dst))
    {
        c->w.error(&c->w, "ERR source and destination objects are the same");
        return;
    }
    cache_obj_t *dest = s->lookup_key_write(s, target_db, dst);
    if (dest != NULL && !replace)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    cache_obj_t *copy = cache_obj_dup(obj);
    if (copy == NULL)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    uint64_t expire = cache_db_get_expire(s->dbs[c->db], src);
    if (dest != NULL)
    {
        s->db_delete(s, target_db, dst);
    }
    sds_t *newkey = sds_dup(dst);
    if (newkey == NULL)
    {
        cache_obj_free(copy);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    s->db_add(s, target_db, newkey, copy);
    if (expire != 0)
    {
        cache_db_set_expire(s->dbs[target_db], dst, expire);
    }
    c->w.integer(&c->w, 1);
}

static void move_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    long long target = 0;
    if (!cache_arg_ll(c, argv[2], &target))
    {
        return;
    }
    if (target < 0 || target >= s->dbnum)
    {
        c->w.error(&c->w, "ERR DB index is out of range");
        return;
    }
    int tdb = (int)target;
    if (tdb == c->db)
    {
        c->w.error(&c->w, "ERR source and destination objects are the same");
        return;
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (s->lookup_key_write(s, tdb, argv[1]) != NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    uint64_t expire = 0;
    cache_obj_t *taken = s->db_take(s, c->db, argv[1], &expire);
    s->touch_key(s, c->db, argv[1]);
    sds_t *newkey = sds_dup(argv[1]);
    if (newkey == NULL)
    {
        cache_obj_free(taken);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    s->db_add(s, tdb, newkey, taken);
    if (expire != 0)
    {
        cache_db_set_expire(s->dbs[tdb], argv[1], expire);
    }
    c->w.integer(&c->w, 1);
}

static void touch_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    long long count = 0;
    for (int i = 1; i < argc; i++)
    {
        if (s->lookup_key_read(s, c->db, argv[i]) != NULL)
        {
            count++;
        }
    }
    c->w.integer(&c->w, count);
}

static void object_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc < 2)
    {
        cache_reply_arity(c, "object");
        return;
    }
    if (sds_eq_case_cstr(argv[1], "help"))
    {
        c->w.array(&c->w, 4);
        c->w.bulk_cstr(&c->w, "OBJECT <subcommand> [<arg> [value] [opt] ...]. Subcommands are:");
        c->w.bulk_cstr(&c->w, "ENCODING <key>");
        c->w.bulk_cstr(&c->w, "REFCOUNT <key>");
        c->w.bulk_cstr(&c->w, "IDLETIME <key>");
        return;
    }
    if (argc != 3)
    {
        cache_reply_syntax(c);
        return;
    }
    const sds_t *sub = argv[1];
    const sds_t *key = argv[2];
    cache_obj_t *obj = s->lookup_key_read(s, c->db, key);
    if (sds_eq_case_cstr(sub, "encoding"))
    {
        if (obj == NULL)
        {
            c->w.null(&c->w);
        }
        else
        {
            c->w.bulk_cstr(&c->w, cache_obj_encoding_name(obj));
        }
    }
    else if (sds_eq_case_cstr(sub, "refcount"))
    {
        if (obj == NULL)
        {
            c->w.null(&c->w);
        }
        else
        {
            c->w.integer(&c->w, 1);
        }
    }
    else if (sds_eq_case_cstr(sub, "idletime"))
    {
        if (obj == NULL)
        {
            c->w.null(&c->w);
        }
        else
        {
            uint64_t now = cache_mstime();
            c->w.integer(&c->w, obj->lru < now ? (long long)((now - obj->lru) / 1000) : 0);
        }
    }
    else if (sds_eq_case_cstr(sub, "freq"))
    {
        if (obj == NULL)
        {
            c->w.null(&c->w);
        }
        else
        {
            c->w.integer(&c->w, 0);
        }
    }
    else
    {
        c->w.error(&c->w, "ERR Unknown subcommand or wrong number of arguments for '%s'. Try OBJECT HELP.",
                   sub->buf);
    }
}

/* ================= string 命令 ================= */

static int set_compute_when(int mode, long long val, uint64_t *when_out)
{
    uint64_t now = cache_mstime();
    if (mode == 1 || mode == 2) /* EX / PX relative */
    {
        if (val <= 0)
        {
            return 0;
        }
        uint64_t ms = (mode == 1) ? (uint64_t)val * 1000ULL : (uint64_t)val;
        if (mode == 1 && (uint64_t)val > UINT64_MAX / 1000ULL)
        {
            *when_out = UINT64_MAX;
            return 1;
        }
        *when_out = (now > UINT64_MAX - ms) ? UINT64_MAX : now + ms;
        return 1;
    }
    /* EXAT / PXAT absolute */
    long long ms = (mode == 3) ? (val > LLONG_MAX / 1000 ? LLONG_MAX : (val < LLONG_MIN / 1000 ? LLONG_MIN : val * 1000)) : val;
    if (ms <= 0)
    {
        *when_out = 1; /* 过去时间：写入后立刻按过期处理 */
    }
    else
    {
        *when_out = (uint64_t)ms;
    }
    return 1;
}

static void set_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    const sds_t *key = argv[1];
    const sds_t *value = argv[2];
    int nx = 0, xx = 0, get = 0, keepttl = 0;
    int expire_mode = 0;
    long long expire_val = 0;
    for (int i = 3; i < argc; i++)
    {
        if (sds_eq_case_cstr(argv[i], "nx"))
        {
            nx = 1;
        }
        else if (sds_eq_case_cstr(argv[i], "xx"))
        {
            xx = 1;
        }
        else if (sds_eq_case_cstr(argv[i], "get"))
        {
            get = 1;
        }
        else if (sds_eq_case_cstr(argv[i], "keepttl"))
        {
            keepttl = 1;
        }
        else if (sds_eq_case_cstr(argv[i], "ex") || sds_eq_case_cstr(argv[i], "px") ||
                 sds_eq_case_cstr(argv[i], "exat") || sds_eq_case_cstr(argv[i], "pxat"))
        {
            if (expire_mode != 0 || i + 1 >= argc)
            {
                cache_reply_syntax(c);
                return;
            }
            if (sds_eq_case_cstr(argv[i], "ex"))
            {
                expire_mode = 1;
            }
            else if (sds_eq_case_cstr(argv[i], "px"))
            {
                expire_mode = 2;
            }
            else if (sds_eq_case_cstr(argv[i], "exat"))
            {
                expire_mode = 3;
            }
            else
            {
                expire_mode = 4;
            }
            if (!cache_arg_ll(c, argv[++i], &expire_val))
            {
                return;
            }
            if ((expire_mode == 1 || expire_mode == 2) && expire_val <= 0)
            {
                c->w.error(&c->w, "ERR invalid expire time in 'set' command");
                return;
            }
        }
        else
        {
            cache_reply_syntax(c);
            return;
        }
    }
    if ((nx && xx) || (keepttl && expire_mode != 0))
    {
        cache_reply_syntax(c);
        return;
    }
    cache_obj_t *old = s->lookup_key_write(s, c->db, key);
    if (get && old != NULL && old->type != CACHE_OBJ_STRING)
    {
        cache_reply_wrongtype(c);
        return;
    }
    int exists = old != NULL;
    if ((nx && exists) || (xx && !exists))
    {
        if (get && old != NULL)
        {
            c->w.bulk_sds(&c->w, old->ptr.str);
        }
        else
        {
            c->w.null(&c->w);
        }
        return;
    }
    sds_t *old_value = NULL;
    if (get && old != NULL)
    {
        old_value = sds_dup(old->ptr.str);
    }
    uint64_t old_expire = exists ? cache_db_get_expire(s->dbs[c->db], key) : 0;
    uint64_t when = 0;
    if (expire_mode != 0 && !set_compute_when(expire_mode, expire_val, &when))
    {
        sds_free(old_value);
        c->w.error(&c->w, "ERR invalid expire time in 'set' command");
        return;
    }
    sds_t *v = sds_dup(value);
    cache_obj_t *obj = cache_obj_new_string(v);
    if (obj == NULL)
    {
        sds_free(v);
        sds_free(old_value);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    sds_t *kdup = sds_dup(key);
    if (kdup == NULL)
    {
        cache_obj_free(obj);
        sds_free(old_value);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    s->db_set(s, c->db, kdup, obj);
    if (keepttl)
    {
        when = old_expire;
    }
    else if (expire_mode != 0)
    {
        cache_db_set_expire(s->dbs[c->db], key, when);
    }
    else
    {
        cache_db_remove_expire(s->dbs[c->db], key);
    }

    s->prop_begin(s, c->db);
    s->prop_add(s, "SET");
    s->prop_add_sds(s, key);
    s->prop_add_sds(s, value);
    if (when != 0)
    {
        s->prop_add(s, "PXAT");
        s->prop_add_ll(s, (long long)when);
    }
    if (get)
    {
        if (old_value != NULL)
        {
            c->w.bulk_sds(&c->w, old_value);
            sds_free(old_value);
        }
        else
        {
            c->w.null(&c->w);
        }
    }
    else
    {
        sds_free(old_value);
        c->w.simple(&c->w, "OK");
    }
}

static void setnx_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    if (s->lookup_key_write(s, c->db, argv[1]) != NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    sds_t *v = sds_dup(argv[2]);
    cache_obj_t *obj = cache_obj_new_string(v);
    if (obj == NULL)
    {
        sds_free(v);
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
    c->w.integer(&c->w, 1);
}

static void setex_generic(cache_server_t *s, cache_client_t *c, sds_t **argv, int ms)
{
    long long ttl = 0;
    if (!cache_arg_ll(c, argv[2], &ttl))
    {
        return;
    }
    if (ttl <= 0)
    {
        c->w.error(&c->w, "ERR invalid expire time in '%s' command", ms ? "psetex" : "setex");
        return;
    }
    uint64_t now = cache_mstime();
    uint64_t add = ms ? (uint64_t)ttl : ((uint64_t)ttl > UINT64_MAX / 1000ULL ? UINT64_MAX : (uint64_t)ttl * 1000ULL);
    uint64_t when = (now > UINT64_MAX - add) ? UINT64_MAX : now + add;
    sds_t *v = sds_dup(argv[3]);
    cache_obj_t *obj = cache_obj_new_string(v);
    if (obj == NULL)
    {
        sds_free(v);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    sds_t *k = sds_dup(argv[1]);
    if (k == NULL)
    {
        cache_obj_free(obj);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    s->db_set(s, c->db, k, obj);
    cache_db_set_expire(s->dbs[c->db], argv[1], when);
    s->prop_begin(s, c->db);
    s->prop_add(s, "SET");
    s->prop_add_sds(s, argv[1]);
    s->prop_add_sds(s, argv[3]);
    s->prop_add(s, "PXAT");
    s->prop_add_ll(s, (long long)when);
    c->w.simple(&c->w, "OK");
}

static void setex_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    setex_generic(s, c, argv, 0);
}

static void psetex_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    setex_generic(s, c, argv, 1);
}

static void getset_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *old = s->lookup_key_write(s, c->db, argv[1]);
    if (old != NULL && old->type != CACHE_OBJ_STRING)
    {
        cache_reply_wrongtype(c);
        return;
    }
    sds_t *old_copy = old != NULL ? sds_dup(old->ptr.str) : NULL;
    sds_t *v = sds_dup(argv[2]);
    cache_obj_t *obj = cache_obj_new_string(v);
    if (obj == NULL)
    {
        sds_free(v);
        sds_free(old_copy);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    sds_t *k = sds_dup(argv[1]);
    s->db_set(s, c->db, k, obj);
    cache_db_remove_expire(s->dbs[c->db], argv[1]);
    if (old_copy != NULL)
    {
        c->w.bulk_sds(&c->w, old_copy);
        sds_free(old_copy);
    }
    else
    {
        c->w.null(&c->w);
    }
}

static void getdel_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.null(&c->w);
        return;
    }
    if (obj->type != CACHE_OBJ_STRING)
    {
        cache_reply_wrongtype(c);
        return;
    }
    sds_t *copy = sds_dup(obj->ptr.str);
    s->db_delete(s, c->db, argv[1]);
    if (copy != NULL)
    {
        c->w.bulk_sds(&c->w, copy);
        sds_free(copy);
    }
    else
    {
        c->w.null(&c->w);
    }
}

static void getex_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.null(&c->w);
        return;
    }
    if (obj->type != CACHE_OBJ_STRING)
    {
        cache_reply_wrongtype(c);
        return;
    }
    int mode = 0; /* 1 EX 2 PX 3 EXAT 4 PXAT 5 PERSIST */
    long long val = 0;
    if (argc > 2)
    {
        if (argc != 4 && !sds_eq_case_cstr(argv[2], "persist"))
        {
            cache_reply_syntax(c);
            return;
        }
        if (sds_eq_case_cstr(argv[2], "persist") && argc == 3)
        {
            mode = 5;
        }
        else if (sds_eq_case_cstr(argv[2], "ex"))
        {
            mode = 1;
        }
        else if (sds_eq_case_cstr(argv[2], "px"))
        {
            mode = 2;
        }
        else if (sds_eq_case_cstr(argv[2], "exat"))
        {
            mode = 3;
        }
        else if (sds_eq_case_cstr(argv[2], "pxat"))
        {
            mode = 4;
        }
        else
        {
            cache_reply_syntax(c);
            return;
        }
        if (mode != 5)
        {
            if (argc != 4 || !cache_arg_ll(c, argv[3], &val))
            {
                if (!c->w.last_error)
                {
                    cache_reply_syntax(c);
                }
                return;
            }
            if ((mode == 1 || mode == 2) && val <= 0)
            {
                c->w.error(&c->w, "ERR invalid expire time in 'getex' command");
                return;
            }
        }
    }
    sds_t *copy = sds_dup(obj->ptr.str);
    if (mode == 5)
    {
        if (cache_db_remove_expire(s->dbs[c->db], argv[1]))
        {
            s->touch_key(s, c->db, argv[1]);
            s->prop_begin(s, c->db);
            s->prop_add(s, "PERSIST");
            s->prop_add_sds(s, argv[1]);
        }
    }
    else if (mode != 0)
    {
        uint64_t when = 0;
        set_compute_when(mode, val, &when);
        cache_db_set_expire(s->dbs[c->db], argv[1], when);
        s->touch_key(s, c->db, argv[1]);
        s->prop_begin(s, c->db);
        s->prop_add(s, "PEXPIREAT");
        s->prop_add_sds(s, argv[1]);
        s->prop_add_ll(s, (long long)when);
    }
    if (copy != NULL)
    {
        c->w.bulk_sds(&c->w, copy);
        sds_free(copy);
    }
    else
    {
        c->w.null(&c->w);
    }
}

static void get_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.null(&c->w);
        return;
    }
    if (obj->type != CACHE_OBJ_STRING)
    {
        cache_reply_wrongtype(c);
        return;
    }
    c->w.bulk_sds(&c->w, obj->ptr.str);
}

static void mget_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    c->w.array(&c->w, argc - 1);
    for (int i = 1; i < argc; i++)
    {
        cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[i]);
        if (obj != NULL && obj->type == CACHE_OBJ_STRING)
        {
            c->w.bulk_sds(&c->w, obj->ptr.str);
        }
        else
        {
            c->w.null(&c->w);
        }
    }
}

static int mset_pairs(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    for (int i = 1; i + 1 < argc; i += 2)
    {
        sds_t *v = sds_dup(argv[i + 1]);
        cache_obj_t *obj = cache_obj_new_string(v);
        if (obj == NULL)
        {
            sds_free(v);
            c->w.error(&c->w, "ERR out of memory");
            return -1;
        }
        sds_t *k = sds_dup(argv[i]);
        if (k == NULL)
        {
            cache_obj_free(obj);
            c->w.error(&c->w, "ERR out of memory");
            return -1;
        }
        s->db_set(s, c->db, k, obj);
        cache_db_remove_expire(s->dbs[c->db], argv[i]);
    }
    return 0;
}

static void mset_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc % 2 == 0)
    {
        cache_reply_arity(c, "mset");
        return;
    }
    if (mset_pairs(s, c, argc, argv) == 0)
    {
        c->w.simple(&c->w, "OK");
    }
}

static void msetnx_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc % 2 == 0)
    {
        cache_reply_arity(c, "msetnx");
        return;
    }
    for (int i = 1; i + 1 < argc; i += 2)
    {
        if (s->lookup_key_write(s, c->db, argv[i]) != NULL)
        {
            c->w.integer(&c->w, 0);
            return;
        }
    }
    if (mset_pairs(s, c, argc, argv) == 0)
    {
        c->w.integer(&c->w, 1);
    }
}

static void append_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_STRING)
    {
        cache_reply_wrongtype(c);
        return;
    }
    if (obj == NULL)
    {
        sds_t *v = sds_dup(argv[2]);
        cache_obj_t *no = cache_obj_new_string(v);
        if (no == NULL)
        {
            sds_free(v);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        sds_t *k = sds_dup(argv[1]);
        if (k == NULL || s->db_add(s, c->db, k, no) != 0)
        {
            sds_free(k);
            cache_obj_free(no);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        c->w.integer(&c->w, (long long)no->ptr.str->len);
        return;
    }
    if (sds_cat(obj->ptr.str, argv[2]->buf, argv[2]->len) != 0)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    if (obj->ptr.str->len > 44)
    {
        obj->encoding = CACHE_ENC_RAW;
    }
    s->touch_key(s, c->db, argv[1]);
    c->w.integer(&c->w, (long long)obj->ptr.str->len);
}

static void strlen_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_STRING)
    {
        cache_reply_wrongtype(c);
        return;
    }
    c->w.integer(&c->w, (long long)obj->ptr.str->len);
}

static void incr_generic(cache_server_t *s, cache_client_t *c, const sds_t *key,
                         long long delta, int subtract)
{
    cache_obj_t *obj = s->lookup_key_write(s, c->db, key);
    long long cur = 0;
    if (obj != NULL)
    {
        if (obj->type != CACHE_OBJ_STRING)
        {
            cache_reply_wrongtype(c);
            return;
        }
        if (!cache_sds_to_ll(obj->ptr.str, &cur))
        {
            c->w.error(&c->w, "ERR value is not an integer or out of range");
            return;
        }
    }
    long long result;
    if (!subtract)
    {
        if ((delta > 0 && cur > LLONG_MAX - delta) || (delta < 0 && cur < LLONG_MIN - delta))
        {
            c->w.error(&c->w, "ERR increment or decrement would overflow");
            return;
        }
        result = cur + delta;
    }
    else
    {
        if ((delta < 0 && cur > LLONG_MAX + delta) || (delta > 0 && cur < LLONG_MIN + delta))
        {
            c->w.error(&c->w, "ERR increment or decrement would overflow");
            return;
        }
        result = cur - delta;
    }
    char num[32];
    int n = snprintf(num, sizeof(num), "%lld", result);
    if (obj == NULL)
    {
        sds_t *v = sds_new(num, (size_t)n);
        cache_obj_t *no = cache_obj_new_string(v);
        if (no == NULL)
        {
            sds_free(v);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        sds_t *k = sds_dup(key);
        if (k == NULL || s->db_add(s, c->db, k, no) != 0)
        {
            sds_free(k);
            cache_obj_free(no);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
    }
    else
    {
        if (sds_set(obj->ptr.str, num, (size_t)n) != 0)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        obj->encoding = (obj->ptr.str->len <= 44) ? CACHE_ENC_EMBSTR : CACHE_ENC_RAW;
        s->touch_key(s, c->db, key);
    }
    c->w.integer(&c->w, result);
}

static void incr_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    incr_generic(s, c, argv[1], 1, 0);
}

static void decr_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    incr_generic(s, c, argv[1], 1, 1);
}

static void incrby_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    long long delta = 0;
    if (!cache_arg_ll(c, argv[2], &delta))
    {
        return;
    }
    incr_generic(s, c, argv[1], delta, 0);
}

static void decrby_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    long long delta = 0;
    if (!cache_arg_ll(c, argv[2], &delta))
    {
        return;
    }
    incr_generic(s, c, argv[1], delta, 1);
}

static void incrbyfloat_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    double delta = 0;
    if (!cache_arg_double(c, argv[2], &delta))
    {
        return;
    }
    if (!isfinite(delta))
    {
        c->w.error(&c->w, "ERR increment would produce NaN or Infinity");
        return;
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    double cur = 0;
    if (obj != NULL)
    {
        if (obj->type != CACHE_OBJ_STRING)
        {
            cache_reply_wrongtype(c);
            return;
        }
        if (!cache_sds_to_double(obj->ptr.str, &cur) || !isfinite(cur))
        {
            c->w.error(&c->w, "ERR value is not a valid float");
            return;
        }
    }
    double result = cur + delta;
    if (!isfinite(result))
    {
        c->w.error(&c->w, "ERR increment would produce NaN or Infinity");
        return;
    }
    char num[64];
    cache_d2string(num, sizeof(num), result);
    size_t n = strlen(num);
    if (obj == NULL)
    {
        sds_t *v = sds_new(num, n);
        cache_obj_t *no = cache_obj_new_string(v);
        if (no == NULL)
        {
            sds_free(v);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        sds_t *k = sds_dup(argv[1]);
        if (k == NULL || s->db_add(s, c->db, k, no) != 0)
        {
            sds_free(k);
            cache_obj_free(no);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
    }
    else
    {
        if (sds_set(obj->ptr.str, num, n) != 0)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        obj->encoding = (n <= 44) ? CACHE_ENC_EMBSTR : CACHE_ENC_RAW;
        s->touch_key(s, c->db, argv[1]);
    }
    c->w.bulk_cstr(&c->w, num);
}

static void setrange_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    long long offset = 0;
    if (!cache_arg_ll(c, argv[2], &offset))
    {
        return;
    }
    if (offset < 0 || offset > 512LL * 1024 * 1024)
    {
        c->w.error(&c->w, "ERR offset is out of range");
        return;
    }
    const sds_t *val = argv[3];
    if ((unsigned long long)offset + val->len > 512ULL * 1024 * 1024)
    {
        c->w.error(&c->w, "ERR string exceeds maximum allowed size (proto-max-bulk-len)");
        return;
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_STRING)
    {
        cache_reply_wrongtype(c);
        return;
    }
    if (obj == NULL)
    {
        if (val->len == 0)
        {
            c->w.integer(&c->w, 0);
            return;
        }
        size_t total = (size_t)offset + val->len;
        sds_t *buf = sds_new_len(total);
        if (buf == NULL)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        memset(buf->buf, 0, total);
        memcpy(buf->buf + offset, val->buf, val->len);
        buf->len = total;
        cache_obj_t *no = cache_obj_new_string(buf);
        if (no == NULL)
        {
            sds_free(buf);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        sds_t *k = sds_dup(argv[1]);
        if (k == NULL || s->db_add(s, c->db, k, no) != 0)
        {
            sds_free(k);
            cache_obj_free(no);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        c->w.integer(&c->w, (long long)total);
        return;
    }
    if (val->len == 0)
    {
        c->w.integer(&c->w, (long long)obj->ptr.str->len);
        return;
    }
    size_t newlen = (size_t)offset + val->len;
    if (newlen > obj->ptr.str->len)
    {
        size_t oldlen = obj->ptr.str->len;
        if (sds_reserve(obj->ptr.str, newlen - oldlen) != 0)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        memset(obj->ptr.str->buf + oldlen, 0, newlen - oldlen);
        obj->ptr.str->len = newlen;
        obj->ptr.str->buf[newlen] = '\0';
    }
    memcpy(obj->ptr.str->buf + offset, val->buf, val->len);
    obj->encoding = (obj->ptr.str->len <= 44) ? CACHE_ENC_EMBSTR : CACHE_ENC_RAW;
    s->touch_key(s, c->db, argv[1]);
    c->w.integer(&c->w, (long long)obj->ptr.str->len);
}

static void getrange_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    long long start = 0, end = 0;
    if (!cache_arg_ll(c, argv[2], &start) || !cache_arg_ll(c, argv[3], &end))
    {
        return;
    }
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.bulk(&c->w, "", 0);
        return;
    }
    if (obj->type != CACHE_OBJ_STRING)
    {
        cache_reply_wrongtype(c);
        return;
    }
    long long len = (long long)obj->ptr.str->len;
    if (start < 0)
    {
        start = len + start;
    }
    if (end < 0)
    {
        end = len + end;
    }
    if (start < 0)
    {
        start = 0;
    }
    if (end >= len)
    {
        end = len - 1;
    }
    if (len == 0 || start > end || start >= len)
    {
        c->w.bulk(&c->w, "", 0);
        return;
    }
    c->w.bulk(&c->w, obj->ptr.str->buf + start, (size_t)(end - start + 1));
}

static void getbit_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    long long offset = 0;
    if (!cache_arg_ll(c, argv[2], &offset))
    {
        return;
    }
    if (offset < 0)
    {
        c->w.error(&c->w, "ERR bit offset is not an integer or out of range");
        return;
    }
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_STRING)
    {
        cache_reply_wrongtype(c);
        return;
    }
    size_t byte = (size_t)(offset >> 3);
    int bitpos = (int)(7 - (offset & 7));
    if (byte >= obj->ptr.str->len)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    int bit = ((unsigned char)obj->ptr.str->buf[byte] >> bitpos) & 1;
    c->w.integer(&c->w, bit);
}

static void setbit_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    long long offset = 0, bitval = 0;
    if (!cache_arg_ll(c, argv[2], &offset) || !cache_arg_ll(c, argv[3], &bitval))
    {
        return;
    }
    if (offset < 0 || offset >= 512LL * 1024 * 1024 * 8)
    {
        c->w.error(&c->w, "ERR bit offset is not an integer or out of range");
        return;
    }
    if (bitval != 0 && bitval != 1)
    {
        c->w.error(&c->w, "ERR bit is not an integer or out of range");
        return;
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_STRING)
    {
        cache_reply_wrongtype(c);
        return;
    }
    size_t byte = (size_t)(offset >> 3);
    int bitpos = (int)(7 - (offset & 7));
    if (obj == NULL)
    {
        sds_t *buf = sds_new_len(byte + 1);
        if (buf == NULL)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        memset(buf->buf, 0, byte + 1);
        buf->len = byte + 1;
        cache_obj_t *no = cache_obj_new_string(buf);
        if (no == NULL)
        {
            sds_free(buf);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        sds_t *k = sds_dup(argv[1]);
        if (k == NULL || s->db_add(s, c->db, k, no) != 0)
        {
            sds_free(k);
            cache_obj_free(no);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        obj = no;
    }
    else if (obj->ptr.str->len <= byte)
    {
        size_t oldlen = obj->ptr.str->len;
        if (sds_reserve(obj->ptr.str, byte + 1 - oldlen) != 0)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        memset(obj->ptr.str->buf + oldlen, 0, byte + 1 - oldlen);
        obj->ptr.str->len = byte + 1;
        obj->ptr.str->buf[byte + 1] = '\0';
    }
    unsigned char *p = (unsigned char *)&obj->ptr.str->buf[byte];
    int old = (*p >> bitpos) & 1;
    if (bitval)
    {
        *p |= (unsigned char)(1u << bitpos);
    }
    else
    {
        *p &= (unsigned char)~(1u << bitpos);
    }
    obj->encoding = CACHE_ENC_RAW;
    s->touch_key(s, c->db, argv[1]);
    c->w.integer(&c->w, old);
}

/* ================= 命令表 ================= */

const cache_cmd_def_t cache_cmd_table_keys[] = {
    /* keyspace */
    {"del", -2, CMD_WRITE, del_cmd},
    {"unlink", -2, CMD_WRITE, unlink_cmd},
    {"exists", -2, CMD_READONLY, exists_cmd},
    {"type", 2, CMD_READONLY, type_cmd},
    {"keys", 2, CMD_READONLY, keys_cmd},
    {"scan", -2, CMD_READONLY, scan_cmd},
    {"randomkey", 1, CMD_READONLY, randomkey_cmd},
    {"rename", 3, CMD_WRITE, rename_cmd},
    {"renamenx", 3, CMD_WRITE, renamenx_cmd},
    {"copy", -3, CMD_WRITE, copy_cmd},
    {"move", 3, CMD_WRITE, move_cmd},
    {"expire", -3, CMD_WRITE, expire_cmd},
    {"pexpire", -3, CMD_WRITE, pexpire_cmd},
    {"expireat", -3, CMD_WRITE, expireat_cmd},
    {"pexpireat", -3, CMD_WRITE, pexpireat_cmd},
    {"ttl", 2, CMD_READONLY, ttl_cmd},
    {"pttl", 2, CMD_READONLY, pttl_cmd},
    {"expiretime", 2, CMD_READONLY, expiretime_cmd},
    {"pexpiretime", 2, CMD_READONLY, pexpiretime_cmd},
    {"persist", 2, CMD_WRITE, persist_cmd},
    {"touch", -2, CMD_READONLY, touch_cmd},
    {"object", -2, CMD_READONLY, object_cmd},
    /* strings */
    {"get", 2, CMD_READONLY, get_cmd},
    {"set", -3, CMD_WRITE, set_cmd},
    {"setnx", 3, CMD_WRITE, setnx_cmd},
    {"setex", 4, CMD_WRITE, setex_cmd},
    {"psetex", 4, CMD_WRITE, psetex_cmd},
    {"getset", 3, CMD_WRITE, getset_cmd},
    {"getdel", 2, CMD_WRITE, getdel_cmd},
    {"getex", -2, CMD_WRITE, getex_cmd},
    {"mget", -2, CMD_READONLY, mget_cmd},
    {"mset", -3, CMD_WRITE, mset_cmd},
    {"msetnx", -3, CMD_WRITE, msetnx_cmd},
    {"append", 3, CMD_WRITE, append_cmd},
    {"strlen", 2, CMD_READONLY, strlen_cmd},
    {"incr", 2, CMD_WRITE, incr_cmd},
    {"decr", 2, CMD_WRITE, decr_cmd},
    {"incrby", 3, CMD_WRITE, incrby_cmd},
    {"decrby", 3, CMD_WRITE, decrby_cmd},
    {"incrbyfloat", 3, CMD_WRITE, incrbyfloat_cmd},
    {"setrange", 4, CMD_WRITE, setrange_cmd},
    {"getrange", 4, CMD_READONLY, getrange_cmd},
    {"substr", 4, CMD_READONLY, getrange_cmd},
    {"getbit", 3, CMD_READONLY, getbit_cmd},
    {"setbit", 4, CMD_WRITE, setbit_cmd},
    {NULL, 0, 0, NULL},
};