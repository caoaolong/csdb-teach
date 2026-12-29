#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "cache_cmd.h"
#include "cache_util.h"

/* ================= 回复/解析辅助 ================= */

void cache_reply_wrongtype(cache_client_t *c)
{
    c->w.error(&c->w, "WRONGTYPE Operation against a key holding the wrong kind of value");
}

void cache_reply_syntax(cache_client_t *c)
{
    c->w.error(&c->w, "ERR syntax error");
}

void cache_reply_arity(cache_client_t *c, const char *name)
{
    c->w.error(&c->w, "ERR wrong number of arguments for '%s' command", name);
}

int cache_arg_ll(cache_client_t *c, const sds_t *arg, long long *out)
{
    if (!cache_sds_to_ll(arg, out))
    {
        c->w.error(&c->w, "ERR value is not an integer or out of range");
        return 0;
    }
    return 1;
}

int cache_arg_double(cache_client_t *c, const sds_t *arg, double *out)
{
    if (!cache_sds_to_double(arg, out))
    {
        c->w.error(&c->w, "ERR value is not a valid float");
        return 0;
    }
    return 1;
}

int cache_arg_timeout(cache_client_t *c, const sds_t *arg, double *out)
{
    double v = 0;
    if (!cache_sds_to_double(arg, &v) || isinf(v))
    {
        c->w.error(&c->w, "ERR timeout is not a float or out of range");
        return 0;
    }
    if (v < 0)
    {
        c->w.error(&c->w, "ERR timeout is negative");
        return 0;
    }
    *out = v;
    return 1;
}

int cache_check_type(cache_client_t *c, const cache_obj_t *obj, int type)
{
    if (obj == NULL)
    {
        return 1;
    }
    if (obj->type != type)
    {
        cache_reply_wrongtype(c);
        return 0;
    }
    return 1;
}

void cache_reply_zset_begin(cache_client_t *c, long count, int withscores)
{
    if (withscores && c->resp == 2)
    {
        c->w.array(&c->w, count * 2);
    }
    else
    {
        c->w.array(&c->w, count);
    }
}

void cache_reply_zset_item(cache_client_t *c, const sds_t *member, double score, int withscores)
{
    if (withscores && c->resp > 2)
    {
        c->w.array(&c->w, 2);
    }
    c->w.bulk_sds(&c->w, member);
    if (withscores)
    {
        c->w.double_val(&c->w, score);
    }
}

/* ================= 命令查找 ================= */

static int sds_name_eq(const sds_t *arg, const char *lower_name)
{
    return sds_eq_case_cstr(arg, lower_name);
}

const cache_cmd_def_t *cache_cmd_lookup(const sds_t *name)
{
    if (name == NULL)
    {
        return NULL;
    }
    const cache_cmd_def_t *tables[4] = {
        cache_cmd_table_core,
        cache_cmd_table_keys,
        cache_cmd_table_coll,
        cache_cmd_table_admin,
    };
    for (int t = 0; t < 4; t++)
    {
        for (const cache_cmd_def_t *d = tables[t]; d->name != NULL; d++)
        {
            if (sds_name_eq(name, d->name))
            {
                return d;
            }
        }
    }
    return NULL;
}

static int arity_ok(const cache_cmd_def_t *cmd, int argc)
{
    if (cmd->arity > 0)
    {
        return argc == cmd->arity;
    }
    return argc >= -cmd->arity;
}

/* ================= MULTI / EXEC / DISCARD / WATCH ================= */

static void unwatch_all(cache_client_t *c)
{
    if (c->watch_keys != NULL)
    {
        for (int i = 0; i < c->watch_len; i++)
        {
            sds_free(c->watch_keys[i]);
        }
    }
    free(c->watch_keys);
    free(c->watch_dbs);
    c->watch_keys = NULL;
    c->watch_dbs = NULL;
    c->watch_len = 0;
    c->watch_cap = 0;
}

static void multi_clear(cache_client_t *c)
{
    if (c->multi != NULL)
    {
        for (int i = 0; i < c->multi_len; i++)
        {
            resp_free_argv(c->multi[i].argc, c->multi[i].argv);
        }
        free(c->multi);
    }
    c->multi = NULL;
    c->multi_len = 0;
    c->multi_cap = 0;
}

static void multi_command(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)s;
    (void)argc;
    (void)argv;
    if (c->flags & CACHE_CLIENT_MULTI)
    {
        c->w.error(&c->w, "ERR MULTI calls can not be nested");
        return;
    }
    c->flags |= CACHE_CLIENT_MULTI;
    c->flags &= ~(CACHE_CLIENT_DIRTY_CAS | CACHE_CLIENT_DIRTY_EXEC);
    c->w.simple(&c->w, "OK");
}

static void discard_command(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)s;
    (void)argc;
    (void)argv;
    if (!(c->flags & CACHE_CLIENT_MULTI))
    {
        c->w.error(&c->w, "ERR DISCARD without MULTI");
        return;
    }
    multi_clear(c);
    c->flags &= ~(CACHE_CLIENT_MULTI | CACHE_CLIENT_DIRTY_CAS | CACHE_CLIENT_DIRTY_EXEC);
    unwatch_all(c);
    c->w.simple(&c->w, "OK");
}

static void exec_command(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    (void)argv;
    if (!(c->flags & CACHE_CLIENT_MULTI))
    {
        c->w.error(&c->w, "ERR EXEC without MULTI");
        return;
    }
    int had_err = (c->flags & (CACHE_CLIENT_DIRTY_CAS | CACHE_CLIENT_DIRTY_EXEC)) != 0;
    cache_multi_cmd_t *queued = c->multi;
    int n = c->multi_len;
    c->multi = NULL;
    c->multi_len = 0;
    c->multi_cap = 0;
    c->flags &= ~(CACHE_CLIENT_MULTI | CACHE_CLIENT_DIRTY_CAS | CACHE_CLIENT_DIRTY_EXEC);
    unwatch_all(c);

    if (had_err)
    {
        c->w.null_array(&c->w);
        if (queued != NULL)
        {
            for (int i = 0; i < n; i++)
            {
                resp_free_argv(queued[i].argc, queued[i].argv);
            }
            free(queued);
        }
        return;
    }
    c->w.array(&c->w, n);
    c->flags |= CACHE_CLIENT_IN_EXEC;
    for (int i = 0; i < n; i++)
    {
        const cache_cmd_def_t *cmd = cache_cmd_lookup(queued[i].argv[0]);
        if (cmd == NULL)
        {
            c->w.error(&c->w, "ERR unknown command");
        }
        else
        {
            cache_cmd_run(s, c, cmd, queued[i].argc, queued[i].argv);
        }
        resp_free_argv(queued[i].argc, queued[i].argv);
    }
    c->flags &= ~CACHE_CLIENT_IN_EXEC;
    free(queued);
}

static void watch_command(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)s;
    if (c->flags & CACHE_CLIENT_MULTI)
    {
        c->w.error(&c->w, "ERR WATCH inside MULTI is not allowed");
        return;
    }
    for (int i = 1; i < argc; i++)
    {
        int dup = 0;
        for (int j = 0; j < c->watch_len; j++)
        {
            if (c->watch_dbs[j] == c->db && sds_eq(c->watch_keys[j], argv[i]))
            {
                dup = 1;
                break;
            }
        }
        if (dup)
        {
            continue;
        }
        if (c->watch_len >= c->watch_cap)
        {
            int ncap = c->watch_cap == 0 ? 8 : c->watch_cap * 2;
            sds_t **nk = (sds_t **)realloc(c->watch_keys, (size_t)ncap * sizeof(sds_t *));
            if (nk == NULL)
            {
                c->w.error(&c->w, "ERR out of memory");
                return;
            }
            c->watch_keys = nk;
            int *nd = (int *)realloc(c->watch_dbs, (size_t)ncap * sizeof(int));
            if (nd == NULL)
            {
                c->w.error(&c->w, "ERR out of memory");
                return;
            }
            c->watch_dbs = nd;
            c->watch_cap = ncap;
        }
        sds_t *k = sds_dup(argv[i]);
        if (k == NULL)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        c->watch_keys[c->watch_len] = k;
        c->watch_dbs[c->watch_len] = c->db;
        c->watch_len++;
    }
    c->w.simple(&c->w, "OK");
}

static void unwatch_command(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)s;
    (void)argc;
    (void)argv;
    unwatch_all(c);
    c->flags &= ~CACHE_CLIENT_DIRTY_CAS;
    c->w.simple(&c->w, "OK");
}

static int multi_queue(cache_client_t *c, int argc, sds_t **argv)
{
    if (c->multi_len >= c->multi_cap)
    {
        int ncap = c->multi_cap == 0 ? 8 : c->multi_cap * 2;
        cache_multi_cmd_t *nm = (cache_multi_cmd_t *)realloc(
            c->multi, (size_t)ncap * sizeof(cache_multi_cmd_t));
        if (nm == NULL)
        {
            return -1;
        }
        c->multi = nm;
        c->multi_cap = ncap;
    }
    sds_t **copy = (sds_t **)calloc((size_t)argc, sizeof(sds_t *));
    if (copy == NULL)
    {
        return -1;
    }
    for (int i = 0; i < argc; i++)
    {
        copy[i] = sds_dup(argv[i]);
        if (copy[i] == NULL)
        {
            resp_free_argv(i, copy);
            return -1;
        }
    }
    c->multi[c->multi_len].argc = argc;
    c->multi[c->multi_len].argv = copy;
    c->multi_len++;
    return 0;
}

const cache_cmd_def_t cache_cmd_table_core[] = {
    {"multi", 1, CMD_CTRL | CMD_NOSCRIPT, multi_command},
    {"exec", 1, CMD_CTRL | CMD_NOSCRIPT, exec_command},
    {"discard", 1, CMD_CTRL | CMD_NOSCRIPT, discard_command},
    {"watch", -2, CMD_CTRL | CMD_NOSCRIPT, watch_command},
    {"unwatch", 1, CMD_CTRL | CMD_NOSCRIPT, unwatch_command},
    {NULL, 0, 0, NULL},
};

/* ================= 执行与分发 ================= */

int cache_cmd_run(cache_server_t *s, cache_client_t *c, const cache_cmd_def_t *cmd,
                  int argc, sds_t **argv)
{
    s->stat_commands++;
    s->prop_begin(s, c->db);
    c->w.last_error = 0;
    cmd->proc(s, c, argc, argv);
    if ((cmd->flags & CMD_WRITE) != 0 && s->aof != NULL && !s->loading &&
        c->w.last_error == 0 && (cmd->flags & CMD_NO_AOF) == 0)
    {
        if (s->prop_argc > 0)
        {
            s->aof_feed(s, s->prop_dbidx, s->prop_argc, s->prop_argv);
        }
        else
        {
            s->aof_feed(s, c->db, argc, argv);
        }
    }
    return 0;
}

static int is_auth_exempt(const sds_t *name)
{
    return sds_eq_case_cstr(name, "auth") || sds_eq_case_cstr(name, "hello") ||
           sds_eq_case_cstr(name, "quit") || sds_eq_case_cstr(name, "reset");
}

int cache_cmd_dispatch(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc <= 0 || argv == NULL)
    {
        return 0;
    }
    c->last_cmd_ms = cache_mstime();
    if (!c->authenticated && !is_auth_exempt(argv[0]))
    {
        c->w.error(&c->w, "NOAUTH Authentication required.");
        return 0;
    }
    const cache_cmd_def_t *cmd = cache_cmd_lookup(argv[0]);
    if (cmd == NULL)
    {
        if (c->flags & CACHE_CLIENT_MULTI)
        {
            c->flags |= CACHE_CLIENT_DIRTY_EXEC;
        }
        char nm[128];
        size_t n = argv[0]->len < sizeof(nm) - 1 ? argv[0]->len : sizeof(nm) - 1;
        memcpy(nm, argv[0]->buf, n);
        nm[n] = '\0';
        c->w.error(&c->w, "ERR unknown command '%s'", nm);
        return 0;
    }
    if (!arity_ok(cmd, argc))
    {
        if (c->flags & CACHE_CLIENT_MULTI)
        {
            c->flags |= CACHE_CLIENT_DIRTY_EXEC;
        }
        cache_reply_arity(c, cmd->name);
        return 0;
    }
    if (s->script_depth > 0 && (cmd->flags & CMD_NOSCRIPT))
    {
        c->w.error(&c->w, "ERR This Redis command is not allowed from script");
        return 0;
    }
    if ((c->flags & CACHE_CLIENT_MULTI) && !(c->flags & CACHE_CLIENT_IN_EXEC) &&
        !(cmd->flags & CMD_CTRL))
    {
        if (multi_queue(c, argc, argv) != 0)
        {
            c->flags |= CACHE_CLIENT_DIRTY_EXEC;
            c->w.error(&c->w, "ERR out of memory");
        }
        else
        {
            c->w.simple(&c->w, "QUEUED");
        }
        return 0;
    }
    if (c->sub_count > 0 && c->resp == 2 && !(cmd->flags & CMD_ALLOW_SUB))
    {
        c->w.error(&c->w,
                   "ERR Can't execute '%s': only (P|S)SUBSCRIBE / (P|S)UNSUBSCRIBE / PING / QUIT / RESET are allowed in this context",
                   cmd->name);
        return 0;
    }
    return cache_cmd_run(s, c, cmd, argc, argv);
}