/* cache_cmd_admin.c - administrative, connection, pubsub and scripting commands. */
#include "cache_cmd.h"
#include "cache_script.h"
#include "cache_persist.h"
#include "cache_repl.h"
#include "cache_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <time.h>
#include <stdint.h>

/* Case-insensitive string compare against C literal. */
static int ci_eq(const sds_t *s, const char *lit)
{
    if (!s) return 0;
    size_t n = strlen(lit);
    if (s->len != n) return 0;
    for (size_t i = 0; i < n; i++) {
        if (tolower((unsigned char)s->buf[i]) != tolower((unsigned char)lit[i]))
            return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* connection-level commands                                                  */
/* ------------------------------------------------------------------------- */

static void cmd_ping(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)s;
    if (c->sub_count > 0 && c->resp == 2) {
        c->w.array(&c->w, 2);
        c->w.bulk_cstr(&c->w, "pong");
        if (argc > 1) c->w.bulk_sds(&c->w, argv[1]);
        else c->w.bulk_cstr(&c->w, "");
        return;
    }
    if (argc > 1) c->w.bulk_sds(&c->w, argv[1]);
    else c->w.simple(&c->w, "PONG");
}

static void cmd_echo(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)s;
    if (argc < 2) return;
    c->w.bulk_sds(&c->w, argv[1]);
}

static void cmd_quit(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)s; (void)argc; (void)argv;
    c->flags |= CACHE_CLIENT_CLOSE_AFTER_REPLY;
    c->w.simple(&c->w, "OK");
}

static void cmd_select(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc < 2) return;
    long long idx = 0;
    if (cache_sds_to_ll(argv[1], &idx) < 0) {
        c->w.error(&c->w, "ERR value is not an integer or out of range");
        return;
    }
    if (idx < 0 || idx >= s->dbnum) {
        c->w.error(&c->w, "ERR DB index is out of range");
        return;
    }
    c->db = (int)idx;
    c->w.simple(&c->w, "OK");
}

static void cmd_auth(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc < 2) return;
    const sds_t *user = NULL, *pass = NULL;
    if (argc >= 3) {
        user = argv[1];
        pass = argv[2];
    } else {
        pass = argv[1];
    }
    if (user && !ci_eq(user, "default")) {
        c->w.error(&c->w, "WRONGPASS invalid username-password pair or user is disabled.");
        return;
    }
    if (s->requirepass[0] == '\0') {
        c->w.error(&c->w, "ERR AUTH <password> called without any password configured for the default user. Are you sure your configuration is correct?");
        return;
    }
    if (pass->len != strlen(s->requirepass) ||
        memcmp(pass->buf, s->requirepass, pass->len) != 0) {
        c->w.error(&c->w, "WRONGPASS invalid username-password pair or user is disabled.");
        return;
    }
    c->authenticated = 1;
    c->w.simple(&c->w, "OK");
}

static void cmd_hello(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    int proto = c->resp;
    int i = 1;
    if (argc > 1) {
        long long p = 0;
        if (cache_sds_to_ll(argv[1], &p) < 0) {
            c->w.error(&c->w, "ERR Protocol version is not an integer or out of range");
            return;
        }
        if (p != 2 && p != 3) {
            c->w.error(&c->w, "NOPROTO unsupported protocol version");
            return;
        }
        proto = (int)p;
        i = 2;
    }
    while (i < argc) {
        if (ci_eq(argv[i], "AUTH") && i + 2 < argc) {
            const sds_t *user = argv[i + 1];
            const sds_t *pass = argv[i + 2];
            if (!ci_eq(user, "default")) {
                c->w.error(&c->w, "WRONGPASS invalid username-password pair or user is disabled.");
                return;
            }
            if (s->requirepass[0] != '\0' &&
                (pass->len != strlen(s->requirepass) ||
                 memcmp(pass->buf, s->requirepass, pass->len) != 0)) {
                c->w.error(&c->w, "WRONGPASS invalid username-password pair or user is disabled.");
                return;
            }
            c->authenticated = 1;
            i += 3;
        } else if (ci_eq(argv[i], "SETNAME") && i + 1 < argc) {
            size_t n = argv[i + 1]->len;
            if (n > sizeof(c->name) - 1) n = sizeof(c->name) - 1;
            memcpy(c->name, argv[i + 1]->buf, n);
            c->name[n] = '\0';
            i += 2;
        } else {
            i++;
        }
    }
    c->resp = proto;
    resp_writer_set_proto(&c->w, proto);
    c->w.map(&c->w, 7);
    c->w.bulk_cstr(&c->w, "server");
    c->w.bulk_cstr(&c->w, "redis");
    c->w.bulk_cstr(&c->w, "version");
    c->w.bulk_cstr(&c->w, CACHE_SERVER_VERSION);
    c->w.bulk_cstr(&c->w, "proto");
    c->w.integer(&c->w, proto);
    c->w.bulk_cstr(&c->w, "id");
    c->w.integer(&c->w, (long long)c->id);
    c->w.bulk_cstr(&c->w, "mode");
    c->w.bulk_cstr(&c->w, "standalone");
    c->w.bulk_cstr(&c->w, "role");
    c->w.bulk_cstr(&c->w, s->repl_mode ? "replica" : "master");
    c->w.bulk_cstr(&c->w, "modules");
    c->w.array(&c->w, 0);
}

static void cmd_client(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc < 2) return;
    if (ci_eq(argv[1], "SETINFO")) {
        c->w.simple(&c->w, "OK");
    } else if (ci_eq(argv[1], "MAINT_NOTIFICATIONS") ||
               ci_eq(argv[1], "NO-EVICT") ||
               ci_eq(argv[1], "NO-TOUCH")) {
        c->w.simple(&c->w, "OK");
    } else if (ci_eq(argv[1], "ID")) {
        c->w.integer(&c->w, (long long)c->id);
    } else if (ci_eq(argv[1], "GETNAME")) {
        if (c->name[0]) c->w.bulk_cstr(&c->w, c->name);
        else c->w.null(&c->w);
    } else if (ci_eq(argv[1], "SETNAME") && argc >= 3) {
        size_t n = argv[2]->len;
        if (n > sizeof(c->name) - 1) n = sizeof(c->name) - 1;
        memcpy(c->name, argv[2]->buf, n);
        c->name[n] = '\0';
        c->w.simple(&c->w, "OK");
    } else if (ci_eq(argv[1], "LIST")) {
        sds_t *out = sds_new_len(0);
        if (!out) { c->w.null(&c->w); return; }
        for (cache_client_t *t = s->clients; t; t = t->next) {
            char line[512];
            long long age = (long long)((cache_mstime() - t->created_ms) / 1000);
            if (age < 0) age = 0;
            int n = snprintf(line, sizeof(line),
                     "id=%llu addr=127.0.0.1:0 laddr=127.0.0.1:%d fd=0 name=%s age=%lld idle=0 flags=N db=%d sub=%d psub=0 multi=%d cmd=client\n",
                     (unsigned long long)t->id, s->port, t->name, age, t->db,
                     t->sub_count, t->flags & CACHE_CLIENT_MULTI ? 1 : 0);
            if (n > 0) sds_cat(out, line, (size_t)n);
        }
        c->w.bulk_sds(&c->w, out);
        sds_free(out);
    } else if (ci_eq(argv[1], "INFO")) {
        char line[512];
        long long age = (long long)((cache_mstime() - c->created_ms) / 1000);
        if (age < 0) age = 0;
        snprintf(line, sizeof(line),
                 "id=%llu addr=127.0.0.1:0 laddr=127.0.0.1:%d fd=0 name=%s age=%lld idle=0 flags=N db=%d sub=%d psub=0 multi=%d\n",
                 (unsigned long long)c->id, s->port, c->name, age, c->db,
                 c->sub_count, c->flags & CACHE_CLIENT_MULTI ? 1 : 0);
        c->w.bulk_cstr(&c->w, line);
    } else if (ci_eq(argv[1], "UNPAUSE")) {
        c->w.simple(&c->w, "OK");
    } else if (ci_eq(argv[1], "KILL")) {
        c->w.error(&c->w, "ERR No such client");
    } else if (ci_eq(argv[1], "HELP")) {
        c->w.array(&c->w, 3);
        c->w.bulk_cstr(&c->w, "CLIENT <subcommand> [<arg> [value] [opt] ...]. Subcommands are:");
        c->w.bulk_cstr(&c->w, "ID");
        c->w.bulk_cstr(&c->w, "SETNAME <name>");
    } else {
        c->w.error(&c->w, "ERR Unknown subcommand or wrong number of arguments for 'client'. Try CLIENT HELP.");
    }
}

/* ------------------------------------------------------------------------- */
/* CONFIG                                                                    */
/* ------------------------------------------------------------------------- */

typedef struct cfg_entry
{
    const char *name;
    char val[1024];
} cfg_entry_t;

static int cfg_collect(cache_server_t *s, cfg_entry_t *out, int max)
{
    int n = 0;
    if (n < max) {
        out[n].name = "appendonly";
        snprintf(out[n].val, sizeof(out[n].val), "%s", s->appendonly ? "yes" : "no");
        n++;
    }
    if (n < max) {
        out[n].name = "appendfsync";
        snprintf(out[n].val, sizeof(out[n].val), "%s",
                 s->appendfsync == CACHE_AOF_FSYNC_ALWAYS ? "always" :
                 s->appendfsync == CACHE_AOF_FSYNC_EVERYSEC ? "everysec" : "no");
        n++;
    }
    if (n < max) {
        out[n].name = "save";
        snprintf(out[n].val, sizeof(out[n].val), "%s", s->save_points);
        n++;
    }
    if (n < max) {
        out[n].name = "dir";
        snprintf(out[n].val, sizeof(out[n].val), "%s", s->dir);
        n++;
    }
    if (n < max) {
        out[n].name = "dbfilename";
        snprintf(out[n].val, sizeof(out[n].val), "%s", s->dbfilename);
        n++;
    }
    if (n < max) {
        out[n].name = "appendfilename";
        snprintf(out[n].val, sizeof(out[n].val), "%s", s->appendfilename);
        n++;
    }
    if (n < max) {
        out[n].name = "maxmemory";
        snprintf(out[n].val, sizeof(out[n].val), "%lld", s->maxmemory);
        n++;
    }
    if (n < max) {
        out[n].name = "maxmemory-policy";
        snprintf(out[n].val, sizeof(out[n].val), "%s", s->maxmemory_policy);
        n++;
    }
    if (n < max) {
        out[n].name = "maxmemory-samples";
        snprintf(out[n].val, sizeof(out[n].val), "%d", s->maxmemory_samples);
        n++;
    }
    if (n < max) {
        out[n].name = "timeout";
        snprintf(out[n].val, sizeof(out[n].val), "%d", s->timeout_sec);
        n++;
    }
    if (n < max) {
        out[n].name = "databases";
        snprintf(out[n].val, sizeof(out[n].val), "%d", s->dbnum);
        n++;
    }
    if (n < max) {
        out[n].name = "port";
        snprintf(out[n].val, sizeof(out[n].val), "%d", s->port);
        n++;
    }
    if (n < max) {
        out[n].name = "bind";
        snprintf(out[n].val, sizeof(out[n].val), "%s", s->host[0] ? s->host : "127.0.0.1");
        n++;
    }
    if (n < max) {
        out[n].name = "requirepass";
        snprintf(out[n].val, sizeof(out[n].val), "%s", s->requirepass);
        n++;
    }
    if (n < max) {
        out[n].name = "proto-max-bulk-len";
        snprintf(out[n].val, sizeof(out[n].val), "536870912");
        n++;
    }
    if (n < max) {
        out[n].name = "replica-read-only";
        snprintf(out[n].val, sizeof(out[n].val), "%s", s->replica_read_only ? "yes" : "no");
        n++;
    }
    if (n < max) {
        out[n].name = "masterauth";
        snprintf(out[n].val, sizeof(out[n].val), "%s", s->masterauth);
        n++;
    }
    if (n < max) {
        out[n].name = "repl-backlog-size";
        snprintf(out[n].val, sizeof(out[n].val), "%lld", s->repl_backlog_size);
        n++;
    }
    return n;
}


static sds_t sds_view(const char *p)
{
    sds_t v;
    v.len = strlen(p);
    v.alloc = v.len + 1;
    v.buf = (char *)p;
    return v;
}

/* 解析 Redis 风格内存大小：10mb / 512kb / 1g / 1024（b/k/kb/m/mb/g/gb，k=1000，kb=1024） */
static int parse_memory_size(const sds_t *arg, long long *out)
{
    if (arg == NULL || arg->len == 0 || arg->len > 31) return 0;
    char buf[32];
    memcpy(buf, arg->buf, arg->len);
    buf[arg->len] = '\0';
    char *end = NULL;
    errno = 0;
    long long v = strtoll(buf, &end, 10);
    if (end == buf || errno == ERANGE || v < 0) return 0;
    while (*end == ' ' || *end == '\t') end++;
    long long mul = 1;
    if (*end != '\0') {
        char unit[4];
        size_t ul = strlen(end);
        if (ul >= sizeof(unit)) return 0;
        for (size_t i = 0; i <= ul; i++) unit[i] = (char)tolower((unsigned char)end[i]);
        if (strcmp(unit, "b") == 0) mul = 1;
        else if (strcmp(unit, "k") == 0) mul = 1000LL;
        else if (strcmp(unit, "kb") == 0) mul = 1024LL;
        else if (strcmp(unit, "m") == 0) mul = 1000000LL;
        else if (strcmp(unit, "mb") == 0) mul = 1048576LL;
        else if (strcmp(unit, "g") == 0) mul = 1000000000LL;
        else if (strcmp(unit, "gb") == 0) mul = 1073741824LL;
        else return 0;
    }
    if (mul > 1 && v > LLONG_MAX / mul) return 0;
    *out = v * mul;
    return 1;
}

static void cmd_config(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc < 2) return;
    if (ci_eq(argv[1], "GET") && argc >= 3) {
        cfg_entry_t entries[32];
        int n = cfg_collect(s, entries, 32);
        int matched[32];
        int m = 0;
        for (int i = 0; i < n; i++) {
            int hit = 0;
            for (int j = 2; j < argc && !hit; j++) {
                sds_t pat = sds_view(entries[i].name);
                if (cache_stringmatch(argv[j], &pat)) hit = 1;
            }
            if (hit) matched[m++] = i;
        }
        c->w.map(&c->w, m);
        for (int k = 0; k < m; k++) {
            cfg_entry_t *e = &entries[matched[k]];
            c->w.bulk_cstr(&c->w, e->name);
            c->w.bulk_cstr(&c->w, e->val);
        }
    } else if (ci_eq(argv[1], "SET") && argc >= 4) {
        if (ci_eq(argv[2], "appendonly")) {
            int on = ci_eq(argv[3], "yes") ? 1 : (ci_eq(argv[3], "no") ? 0 : -1);
            if (on < 0) {
                c->w.error(&c->w, "ERR CONFIG SET failed (possibly related to argument 'appendonly') - argument must be 'yes' or 'no'");
                return;
            }
            if (on && !s->appendonly) {
                s->appendonly = 1;
                if (s->aof_open) s->aof_open(s);
            } else if (!on && s->appendonly) {
                s->appendonly = 0;
                if (s->aof) {
                    fflush(s->aof);
                    fclose(s->aof);
                    s->aof = NULL;
                }
            }
            c->w.simple(&c->w, "OK");
        } else if (ci_eq(argv[2], "appendfsync")) {
            int mode = -1;
            if (ci_eq(argv[3], "always")) mode = CACHE_AOF_FSYNC_ALWAYS;
            else if (ci_eq(argv[3], "everysec")) mode = CACHE_AOF_FSYNC_EVERYSEC;
            else if (ci_eq(argv[3], "no")) mode = CACHE_AOF_FSYNC_NO;
            if (mode < 0) {
                c->w.error(&c->w, "ERR CONFIG SET failed (possibly related to argument 'appendfsync') - argument must be 'always', 'everysec' or 'no'");
                return;
            }
            s->appendfsync = mode;
            c->w.simple(&c->w, "OK");
        } else if (ci_eq(argv[2], "save")) {
            size_t n = argv[3]->len;
            if (n >= sizeof(s->save_points)) n = sizeof(s->save_points) - 1;
            memcpy(s->save_points, argv[3]->buf, n);
            s->save_points[n] = '\0';
            c->w.simple(&c->w, "OK");
        } else if (ci_eq(argv[2], "maxmemory")) {
            long long v = 0;
            if (!parse_memory_size(argv[3], &v)) {
                c->w.error(&c->w, "ERR CONFIG SET failed (possibly related to argument 'maxmemory') - argument couldn't be parsed into an integer");
                return;
            }
            s->maxmemory = v;
            c->w.simple(&c->w, "OK");
        } else if (ci_eq(argv[2], "maxmemory-policy")) {
            char pol[32];
            size_t n = argv[3]->len;
            if (n >= sizeof(pol)) n = sizeof(pol) - 1;
            memcpy(pol, argv[3]->buf, n);
            pol[n] = '\0';
            if (!cache_evict_policy_valid(pol)) {
                c->w.error(&c->w,
                           "ERR CONFIG SET failed (possibly related to argument 'maxmemory-policy') - argument(s) must be one of the following: volatile-lru, volatile-random, volatile-ttl, allkeys-lru, allkeys-random, noeviction");
                return;
            }
            memcpy(s->maxmemory_policy, pol, n + 1);
            c->w.simple(&c->w, "OK");
        } else if (ci_eq(argv[2], "replica-read-only")) {
            int on = ci_eq(argv[3], "yes") ? 1 : (ci_eq(argv[3], "no") ? 0 : -1);
            if (on < 0) {
                c->w.error(&c->w, "ERR CONFIG SET failed (possibly related to argument 'replica-read-only') - argument must be 'yes' or 'no'");
                return;
            }
            s->replica_read_only = on;
            c->w.simple(&c->w, "OK");
        } else if (ci_eq(argv[2], "masterauth")) {
            size_t n = argv[3]->len;
            if (n >= sizeof(s->masterauth)) n = sizeof(s->masterauth) - 1;
            memcpy(s->masterauth, argv[3]->buf, n);
            s->masterauth[n] = '\0';
            if (s->repl_mode) cache_repl_persist_config(s);
            c->w.simple(&c->w, "OK");
        } else if (ci_eq(argv[2], "repl-backlog-size")) {
            long long v = 0;
            if (!parse_memory_size(argv[3], &v) || v < 1024) {
                c->w.error(&c->w, "ERR CONFIG SET failed (possibly related to argument 'repl-backlog-size') - argument must be a memory size >= 1024");
                return;
            }
            s->repl_backlog_size = v;
            c->w.simple(&c->w, "OK");
        } else if (ci_eq(argv[2], "maxmemory-samples")) {
            long long v = 0;
            if (cache_sds_to_ll(argv[3], &v) < 0 || v < 1 || v > 64) {
                c->w.error(&c->w, "ERR CONFIG SET failed (possibly related to argument 'maxmemory-samples') - argument must be between 1 and 64 inclusive");
                return;
            }
            s->maxmemory_samples = (int)v;
            c->w.simple(&c->w, "OK");
        } else if (ci_eq(argv[2], "timeout")) {
            long long v = 0;
            if (cache_sds_to_ll(argv[3], &v) < 0 || v < 0) {
                c->w.error(&c->w, "ERR CONFIG SET failed - argument couldn't be parsed into an integer");
                return;
            }
            s->timeout_sec = (int)v;
            c->w.simple(&c->w, "OK");
        } else if (ci_eq(argv[2], "requirepass")) {
            size_t n = argv[3]->len;
            if (n >= sizeof(s->requirepass)) n = sizeof(s->requirepass) - 1;
            memcpy(s->requirepass, argv[3]->buf, n);
            s->requirepass[n] = '\0';
            c->w.simple(&c->w, "OK");
        } else if (ci_eq(argv[2], "dbfilename") || ci_eq(argv[2], "appendfilename")) {
            c->w.simple(&c->w, "OK");
        } else {
            c->w.error(&c->w, "ERR Unsupported CONFIG parameter: %.*s", (int)argv[2]->len, argv[2]->buf);
        }
    } else if (ci_eq(argv[1], "RESETSTAT")) {
        s->stat_commands = 0;
        s->stat_hits = 0;
        s->stat_misses = 0;
        s->stat_expired = 0;
        s->stat_evicted = 0;
        c->w.simple(&c->w, "OK");
    } else if (ci_eq(argv[1], "REWRITE")) {
        c->w.simple(&c->w, "OK");
    } else if (ci_eq(argv[1], "HELP")) {
        c->w.array(&c->w, 3);
        c->w.bulk_cstr(&c->w, "CONFIG <subcommand> [<arg> [value] [opt] ...]. Subcommands are:");
        c->w.bulk_cstr(&c->w, "GET <pattern>");
        c->w.bulk_cstr(&c->w, "SET <directive> <value>");
    } else {
        c->w.error(&c->w, "ERR Unknown subcommand or wrong number of arguments for 'config'. Try CONFIG HELP.");
    }
}

/* ------------------------------------------------------------------------- */
/* INFO / DBSIZE / FLUSH / persistence / misc                               */
/* ------------------------------------------------------------------------- */

static int info_wants(int argc, sds_t **argv, const char *section)
{
    if (argc <= 1) return 1;
    for (int i = 1; i < argc; i++) {
        if (ci_eq(argv[i], "all") || ci_eq(argv[i], "default") ||
            ci_eq(argv[i], "everything") || ci_eq(argv[i], section))
            return 1;
    }
    return 0;
}

static unsigned long long info_used_memory(cache_server_t *s)
{
    if (s == NULL)
    {
        return 0;
    }
    if (s->memory_recount != NULL && s->used_memory == 0)
    {
        s->memory_recount(s);
    }
    return s->used_memory;
}

static void cmd_info(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    sds_t *out = sds_new_len(0);
    if (!out) { c->w.null(&c->w); return; }
    uint64_t now = cache_mstime();
    long long uptime_ms = (long long)(now - s->start_time_ms);
    if (uptime_ms < 0) uptime_ms = 0;
    long long uptime_sec = uptime_ms / 1000;

    if (info_wants(argc, argv, "server")) {
        sds_cat_printf(out, "# Server\r\n");
        sds_cat_printf(out, "redis_version:%s\r\n", CACHE_SERVER_VERSION);
        sds_cat_printf(out, "redis_git_sha1:00000000\r\n");
        sds_cat_printf(out, "redis_git_dirty:0\r\n");
        sds_cat_printf(out, "redis_build_id:0\r\n");
        sds_cat_printf(out, "redis_mode:standalone\r\n");
        sds_cat_printf(out, "os:csdbm-cache\r\n");
        sds_cat_printf(out, "arch_bits:64\r\n");
        sds_cat_printf(out, "multiplexing_api:select\r\n");
        sds_cat_printf(out, "process_id:%llu\r\n", (unsigned long long)time(NULL));
        sds_cat_printf(out, "tcp_port:%d\r\n", s->port);
        sds_cat_printf(out, "uptime_in_seconds:%lld\r\n", uptime_sec);
        sds_cat_printf(out, "uptime_in_days:%lld\r\n", uptime_sec / 86400);
        sds_cat_printf(out, "hz:10\r\n");
        sds_cat_printf(out, "configured_hz:10\r\n");
        sds_cat_printf(out, "executable:csdbm\r\n");
        sds_cat_printf(out, "config_file:\r\n\r\n");
    }
    if (info_wants(argc, argv, "clients")) {
        sds_cat_printf(out, "# Clients\r\n");
        sds_cat_printf(out, "connected_clients:%d\r\n", s->connected_clients);
        sds_cat_printf(out, "cluster_connections:0\r\n");
        sds_cat_printf(out, "maxclients:10000\r\n");
        sds_cat_printf(out, "blocked_clients:%d\r\n", s->blocked_clients);
        sds_cat_printf(out, "tracking_clients:0\r\n\r\n");
    }
    if (info_wants(argc, argv, "memory")) {
        unsigned long long used = info_used_memory(s);
        sds_cat_printf(out, "# Memory\r\n");
        sds_cat_printf(out, "used_memory:%llu\r\n", used);
        sds_cat_printf(out, "used_memory_human:%.2fK\r\n", (double)used / 1024.0);
        sds_cat_printf(out, "used_memory_rss:%llu\r\n", used);
        sds_cat_printf(out, "used_memory_peak:%llu\r\n", s->used_memory_peak);
        sds_cat_printf(out, "used_memory_dataset:%llu\r\n", used);
        sds_cat_printf(out, "maxmemory:%lld\r\n", s->maxmemory);
        sds_cat_printf(out, "maxmemory_policy:%s\r\n", s->maxmemory_policy);
        sds_cat_printf(out, "maxmemory_samples:%d\r\n", s->maxmemory_samples);
        sds_cat_printf(out, "mem_fragmentation_ratio:1.00\r\n\r\n");
    }
    if (info_wants(argc, argv, "persistence")) {
        sds_cat_printf(out, "# Persistence\r\n");
        sds_cat_printf(out, "loading:%d\r\n", s->loading ? 1 : 0);
        sds_cat_printf(out, "rdb_changes_since_last_save:%llu\r\n", s->dirty);
        sds_cat_printf(out, "rdb_bgsave_in_progress:%d\r\n", s->bgsave_active ? 1 : 0);
        sds_cat_printf(out, "rdb_last_save_time:%lld\r\n", (long long)s->lastsave);
        sds_cat_printf(out, "rdb_last_bgsave_status:ok\r\n");
        sds_cat_printf(out, "aof_enabled:%d\r\n", s->appendonly ? 1 : 0);
        sds_cat_printf(out, "aof_rewrite_in_progress:0\r\n");
        sds_cat_printf(out, "aof_last_bgrewrite_status:ok\r\n");
        sds_cat_printf(out, "aof_last_write_status:ok\r\n\r\n");
    }
    if (info_wants(argc, argv, "stats")) {
        sds_cat_printf(out, "# Stats\r\n");
        sds_cat_printf(out, "total_connections_received:%llu\r\n", s->stat_connections);
        sds_cat_printf(out, "total_commands_processed:%llu\r\n", s->stat_commands);
        sds_cat_printf(out, "keyspace_hits:%llu\r\n", s->stat_hits);
        sds_cat_printf(out, "keyspace_misses:%llu\r\n", s->stat_misses);
        sds_cat_printf(out, "expired_keys:%llu\r\n", s->stat_expired);
        sds_cat_printf(out, "evicted_keys:%llu\r\n", s->stat_evicted);
        sds_cat_printf(out, "pubsub_channels:%lu\r\n",
                       s->pub_channels ? s->pub_channels->count(s->pub_channels) : 0);
        sds_cat_printf(out, "pubsub_patterns:%lu\r\n\r\n",
                       s->pub_patterns ? s->pub_patterns->count(s->pub_patterns) : 0);
    }
    if (info_wants(argc, argv, "replication")) {
        sds_cat_printf(out, "# Replication\r\n");
        if (!s->repl_mode) {
            int nsl = 0;
            for (cache_client_t *t = s->clients; t; t = t->next) {
                if ((t->flags & CACHE_CLIENT_REPLICA) && t->repl_online) nsl++;
            }
            sds_cat_printf(out, "role:master\r\n");
            sds_cat_printf(out, "connected_slaves:%d\r\n", nsl);
            int idx = 0;
            for (cache_client_t *t = s->clients; t; t = t->next) {
                if (!((t->flags & CACHE_CLIENT_REPLICA) && t->repl_online)) continue;
                long long lag = 0;
                if (t->repl_last_ack_ms > 0 && now > t->repl_last_ack_ms)
                    lag = (long long)((now - t->repl_last_ack_ms) / 1000);
                sds_cat_printf(out, "slave%d:ip=127.0.0.1,port=%d,state=online,offset=%lld,lag=%lld\r\n",
                               idx++, t->repl_listening_port, t->repl_ack_offset, lag);
            }
            sds_cat_printf(out, "master_replid:%s\r\n", s->repl_id);
            sds_cat_printf(out, "master_replid2:0000000000000000000000000000000000000000\r\n");
            sds_cat_printf(out, "master_repl_offset:%lld\r\n", s->master_repl_offset);
            sds_cat_printf(out, "second_repl_offset:-1\r\n");
            sds_cat_printf(out, "repl_backlog_active:%d\r\n", s->repl_backlog && s->repl_backlog->len > 0 ? 1 : 0);
            sds_cat_printf(out, "repl_backlog_size:%lld\r\n", s->repl_backlog_size);
            sds_cat_printf(out, "repl_backlog_first_byte_offset:%lld\r\n", s->repl_backlog_first_offset);
            sds_cat_printf(out, "repl_backlog_histlen:%zu\r\n\r\n",
                           s->repl_backlog ? s->repl_backlog->len : 0);
        } else {
            long long since = -1;
            if (s->master_link_status && s->master_last_io_ms > 0 && now >= s->master_last_io_ms)
                since = (long long)((now - s->master_last_io_ms) / 1000);
            sds_cat_printf(out, "role:slave\r\n");
            sds_cat_printf(out, "master_host:%s\r\n", s->master_host);
            sds_cat_printf(out, "master_port:%d\r\n", s->master_port);
            sds_cat_printf(out, "master_link_status:%s\r\n", s->master_link_status ? "up" : "down");
            sds_cat_printf(out, "master_last_io_seconds_ago:%lld\r\n", since);
            sds_cat_printf(out, "master_sync_in_progress:%d\r\n", s->master_sync_in_progress ? 1 : 0);
            sds_cat_printf(out, "slave_read_repl_offset:%lld\r\n", s->master_repl_offset);
            sds_cat_printf(out, "slave_repl_offset:%lld\r\n", s->master_repl_offset);
            sds_cat_printf(out, "slave_priority:100\r\n");
            sds_cat_printf(out, "slave_read_only:%d\r\n", s->replica_read_only ? 1 : 0);
            sds_cat_printf(out, "replica_announced:1\r\n");
            sds_cat_printf(out, "connected_slaves:0\r\n");
            sds_cat_printf(out, "master_replid:%s\r\n",
                           s->master_repl_id[0] ? s->master_repl_id : s->repl_id);
            sds_cat_printf(out, "master_replid2:0000000000000000000000000000000000000000\r\n");
            sds_cat_printf(out, "master_repl_offset:%lld\r\n", s->master_repl_offset);
            sds_cat_printf(out, "second_repl_offset:-1\r\n");
            sds_cat_printf(out, "repl_backlog_active:0\r\n\r\n");
        }
    }
    if (info_wants(argc, argv, "cpu")) {
        sds_cat_printf(out, "# CPU\r\n");
        sds_cat_printf(out, "used_cpu_sys:0.00\r\n");
        sds_cat_printf(out, "used_cpu_user:0.00\r\n\r\n");
    }
    if (info_wants(argc, argv, "keyspace")) {
        sds_cat_printf(out, "# Keyspace\r\n");
        for (int i = 0; i < s->dbnum; i++) {
            cache_db_t *db = s->dbs[i];
            if (!db) continue;
            unsigned long keys = db->dict ? db->dict->count(db->dict) : 0;
            if (keys == 0) continue;
            sds_cat_printf(out, "db%d:keys=%lu,expires=%lu,avg_ttl=0\r\n",
                           i, keys, cache_db_expire_count(db));
        }
        sds_cat_printf(out, "\r\n");
    }
    c->w.bulk_sds(&c->w, out);
    sds_free(out);
}

static void cmd_dbsize(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc; (void)argv;
    cache_db_t *db = s->dbs[c->db];
    long long count = 0;
    if (db && db->dict) {
        uint64_t now = cache_mstime();
        dict_iter_t it;
        dict_iter_init(db->dict, &it);
        dict_entry_t *de;
        while ((de = dict_iter_next(&it)) != NULL) {
            sds_t *key = (sds_t *)de->key;
            uint64_t when = cache_db_get_expire(db, key);
            if (when == 0 || when > now) count++;
        }
        dict_iter_release(&it);
    }
    c->w.integer(&c->w, count);
}

static void flush_db_at(cache_server_t *s, int idx)
{
    cache_db_t *nd = cache_db_new();
    if (!nd) return;
    cache_db_t *old = s->dbs[idx];
    if (s->touch_all_keys) s->touch_all_keys(s, idx);
    s->dbs[idx] = nd;
    if (old) cache_db_free(old);
    if (s->memory_recount) s->memory_recount(s);
}

static void cmd_flushdb(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc >= 2 && !ci_eq(argv[1], "ASYNC") && !ci_eq(argv[1], "SYNC")) {
        cache_reply_syntax(c);
        return;
    }
    flush_db_at(s, c->db);
    c->w.simple(&c->w, "OK");
}

static void cmd_flushall(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc >= 2 && !ci_eq(argv[1], "ASYNC") && !ci_eq(argv[1], "SYNC")) {
        cache_reply_syntax(c);
        return;
    }
    for (int i = 0; i < s->dbnum; i++) flush_db_at(s, i);
    c->w.simple(&c->w, "OK");
}

static void reply_persist_result(cache_client_t *c, int rc, const char *ok_msg, const char *err_msg)
{
    if (rc >= 0) c->w.simple(&c->w, ok_msg);
    else c->w.error(&c->w, "%s", err_msg);
}

static void cmd_save(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc; (void)argv;
    int rc = s->rdb_save ? s->rdb_save(s, 0) : -1;
    reply_persist_result(c, rc, "OK", "ERR failed to save RDB snapshot");
}

static void cmd_bgsave(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc; (void)argv;
    int rc = s->rdb_save ? s->rdb_save(s, 1) : -1;
    reply_persist_result(c, rc, "Background saving started", "ERR failed to start background save");
}

static void cmd_lastsave(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc; (void)argv;
    c->w.integer(&c->w, (long long)s->lastsave);
}

static void cmd_bgrewriteaof(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc; (void)argv;
    int rc = s->aof_rewrite ? s->aof_rewrite(s) : -1;
    reply_persist_result(c, rc, "Background append only file rewriting started",
                         "ERR failed to rewrite AOF");
}

static void cmd_time(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)s; (void)argc; (void)argv;
    uint64_t us = cache_ustime();
    char secbuf[32], usecbuf[32];
    snprintf(secbuf, sizeof(secbuf), "%llu", (unsigned long long)(us / 1000000ULL));
    snprintf(usecbuf, sizeof(usecbuf), "%llu", (unsigned long long)(us % 1000000ULL));
    c->w.array(&c->w, 2);
    c->w.bulk_cstr(&c->w, secbuf);
    c->w.bulk_cstr(&c->w, usecbuf);
}

static void cmd_role(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc; (void)argv;
    if (!s->repl_mode) {
        int nsl = 0;
        for (cache_client_t *t = s->clients; t; t = t->next) {
            if ((t->flags & CACHE_CLIENT_REPLICA) && t->repl_online) nsl++;
        }
        c->w.array(&c->w, 3);
        c->w.bulk_cstr(&c->w, "master");
        c->w.integer(&c->w, s->master_repl_offset);
        c->w.array(&c->w, nsl);
        for (cache_client_t *t = s->clients; t; t = t->next) {
            if (!((t->flags & CACHE_CLIENT_REPLICA) && t->repl_online)) continue;
            c->w.array(&c->w, 3);
            c->w.bulk_cstr(&c->w, "127.0.0.1");
            char pbuf[16];
            snprintf(pbuf, sizeof(pbuf), "%d", t->repl_listening_port);
            c->w.bulk_cstr(&c->w, pbuf);
            char obuf[32];
            snprintf(obuf, sizeof(obuf), "%lld", t->repl_ack_offset);
            c->w.bulk_cstr(&c->w, obuf);
        }
        return;
    }
    const char *state = s->master_link_status ? "connected"
                        : (s->master_sync_in_progress ? "sync" : "connect");
    c->w.array(&c->w, 5);
    c->w.bulk_cstr(&c->w, "slave");
    c->w.bulk_cstr(&c->w, s->master_host);
    c->w.integer(&c->w, s->master_port);
    c->w.bulk_cstr(&c->w, state);
    c->w.integer(&c->w, s->master_repl_offset);
}

static void cmd_readonly(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)s; (void)argc; (void)argv;
    c->w.simple(&c->w, "OK");
}

static void cmd_wait(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc < 3) return;
    long long numreplicas = 0, timeout = 0;
    if (cache_sds_to_ll(argv[1], &numreplicas) < 0 ||
        cache_sds_to_ll(argv[2], &timeout) < 0) {
        c->w.error(&c->w, "ERR value is not an integer or out of range");
        return;
    }
    if (numreplicas <= 0) {
        c->w.integer(&c->w, 0);
        return;
    }
    if (timeout < 0) timeout = 0;
    long long target = c->last_write_offset;
    /* 主动要求副本立即回报 ACK，避免等副本每秒一次的定时确认 */
    cache_repl_request_ack(s);
    struct timespec deadline;
    timespec_get(&deadline, TIME_UTC);
    if (timeout > 0) {
        deadline.tv_sec += (time_t)(timeout / 1000);
        deadline.tv_nsec += (long)(timeout % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec += deadline.tv_nsec / 1000000000L;
            deadline.tv_nsec %= 1000000000L;
        }
    }
    for (;;) {
        long long acked = 0;
        for (cache_client_t *t = s->clients; t; t = t->next) {
            if ((t->flags & CACHE_CLIENT_REPLICA) && t->repl_online &&
                t->repl_ack_offset >= target) {
                acked++;
            }
        }
        if (acked >= numreplicas) {
            c->w.integer(&c->w, acked);
            return;
        }
        if (timeout == 0) {
            pthread_cond_wait(&s->block_cv, &s->lock);
        } else {
            struct timespec nowts;
            timespec_get(&nowts, TIME_UTC);
            if (nowts.tv_sec > deadline.tv_sec ||
                (nowts.tv_sec == deadline.tv_sec && nowts.tv_nsec >= deadline.tv_nsec)) {
                c->w.integer(&c->w, acked);
                return;
            }
            pthread_cond_timedwait(&s->block_cv, &s->lock, &deadline);
        }
    }
}

static void cmd_memory(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc < 2) return;
    if (ci_eq(argv[1], "USAGE") && argc >= 3) {
        cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[2]);
        if (!obj) { c->w.null(&c->w); return; }
        c->w.integer(&c->w, (long long)(cache_obj_mem_usage(obj) + argv[2]->len + sizeof(sds_t)));
    } else if (ci_eq(argv[1], "DOCTOR")) {
        c->w.bulk_cstr(&c->w, "Sam, I have no memory problems");
    } else if (ci_eq(argv[1], "PURGE")) {
        c->w.simple(&c->w, "OK");
    } else if (ci_eq(argv[1], "STATS")) {
        c->w.map(&c->w, 3);
        c->w.bulk_cstr(&c->w, "peak.allocated");
        c->w.integer(&c->w, (long long)s->used_memory_peak);
        c->w.bulk_cstr(&c->w, "total.allocated");
        c->w.integer(&c->w, (long long)info_used_memory(s));
        c->w.bulk_cstr(&c->w, "evicted.keys");
        c->w.integer(&c->w, (long long)s->stat_evicted);
    } else if (ci_eq(argv[1], "MALLOC-STATS")) {
        c->w.bulk_cstr(&c->w, "");
    } else if (ci_eq(argv[1], "HELP")) {
        c->w.array(&c->w, 3);
        c->w.bulk_cstr(&c->w, "MEMORY <subcommand> [<arg> [value] [opt] ...]. Subcommands are:");
        c->w.bulk_cstr(&c->w, "USAGE <key>");
        c->w.bulk_cstr(&c->w, "STATS");
    } else {
        c->w.error(&c->w, "ERR Unknown subcommand or wrong number of arguments for 'memory'. Try MEMORY HELP.");
    }
}

static void cmd_lolwut(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)s; (void)argc; (void)argv;
    c->w.bulk_cstr(&c->w, "csdbm cache service (Redis-compatible)");
}

/* ------------------------------------------------------------------------- */
/* pubsub                                                                    */
/* ------------------------------------------------------------------------- */

static void client_unsub_all(cache_server_t *s, cache_client_t *c);

static void cmd_reset(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc; (void)argv;
    client_unsub_all(s, c);
    c->db = 0;
    c->name[0] = '\0';
    c->authenticated = (s->requirepass[0] == '\0') ? 1 : 0;
    if (c->flags & CACHE_CLIENT_MULTI) {
        for (int i = 0; i < c->multi_len; i++) {
            for (int j = 0; j < c->multi[i].argc; j++)
                sds_free(c->multi[i].argv[j]);
            free(c->multi[i].argv);
        }
        c->multi_len = 0;
    }
    c->flags &= ~(CACHE_CLIENT_MULTI | CACHE_CLIENT_DIRTY_CAS |
                  CACHE_CLIENT_DIRTY_EXEC | CACHE_CLIENT_IN_EXEC);
    for (int i = 0; i < c->watch_len; i++) {
        sds_free(c->watch_keys[i]);
    }
    c->watch_len = 0;
    c->w.simple(&c->w, "RESET");
}

static int pub_list_has_sds(list_t *l, const sds_t *name)
{
    if (!l) return 0;
    for (list_node_t *n = l->head; n; n = n->next) {
        if (n->value && sds_eq((sds_t *)n->value, name)) return 1;
    }
    return 0;
}

static void pub_dict_remove_client(dict_t *dict, const sds_t *name, cache_client_t *c)
{
    if (!dict) return;
    list_t *clients = (list_t *)dict->find(dict, name);
    if (!clients) return;
    for (list_node_t *n = clients->head; n; n = n->next) {
        if (n->value == c) {
            list_del_node(clients, n);
            break;
        }
    }
    if (clients->len == 0) dict->del(dict, name);
}

static void do_subscribe(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv,
                         int pattern)
{
    dict_t *dict = pattern ? s->pub_patterns : s->pub_channels;
    list_t *mine = pattern ? c->patterns : c->channels;
    const char *kind = pattern ? "psubscribe" : "subscribe";
    if (!dict || !mine) {
        c->w.error(&c->w, "ERR pubsub subsystem unavailable");
        return;
    }
    for (int i = 1; i < argc; i++) {
        const sds_t *name = argv[i];
        if (!pub_list_has_sds(mine, name)) {
            list_t *clients = (list_t *)dict->find(dict, name);
            sds_t *name_copy = sds_dup(name);
            if (!name_copy) {
                c->w.error(&c->w, "ERR out of memory");
                return;
            }
            if (!clients) {
                clients = list_new(NULL, NULL, NULL);
                sds_t *key_copy = sds_dup(name);
                if (!clients || !key_copy) {
                    if (clients) list_destroy(clients);
                    sds_free(key_copy);
                    sds_free(name_copy);
                    c->w.error(&c->w, "ERR out of memory");
                    return;
                }
                if (dict->add(dict, key_copy, clients) != 1) {
                    sds_free(key_copy);
                    list_destroy(clients);
                    sds_free(name_copy);
                    c->w.error(&c->w, "ERR out of memory");
                    return;
                }
            }
            if (!list_add_tail(clients, c) || !list_add_tail(mine, name_copy)) {
                sds_free(name_copy);
                c->w.error(&c->w, "ERR out of memory");
                return;
            }
            c->sub_count++;
        }
        c->w.push(&c->w, 3);
        c->w.bulk_cstr(&c->w, kind);
        c->w.bulk_sds(&c->w, name);
        c->w.integer(&c->w, c->sub_count);
    }
}

static void do_unsubscribe_one(cache_server_t *s, cache_client_t *c, const sds_t *name,
                               int pattern, const char *kind)
{
    dict_t *dict = pattern ? s->pub_patterns : s->pub_channels;
    list_t *mine = pattern ? c->patterns : c->channels;
    int removed = 0;
    if (mine && dict) {
        for (list_node_t *n = mine->head; n; n = n->next) {
            if (n->value && sds_eq((sds_t *)n->value, name)) {
                sds_t *stored = (sds_t *)n->value;
                list_del_node(mine, n);
                sds_free(stored);
                pub_dict_remove_client(dict, name, c);
                if (c->sub_count > 0) c->sub_count--;
                removed = 1;
                break;
            }
        }
    }
    (void)s; (void)removed;
    c->w.push(&c->w, 3);
    c->w.bulk_cstr(&c->w, kind);
    if (name) c->w.bulk_sds(&c->w, name);
    else c->w.null(&c->w);
    c->w.integer(&c->w, c->sub_count);
}

static void do_unsubscribe(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv,
                           int pattern)
{
    const char *kind = pattern ? "punsubscribe" : "unsubscribe";
    list_t *mine = pattern ? c->patterns : c->channels;
    if (argc <= 1) {
        int sent = 0;
        while (mine && mine->head) {
            sds_t *name = sds_dup((sds_t *)mine->head->value);
            if (!name) break;
            do_unsubscribe_one(s, c, name, pattern, kind);
            sds_free(name);
            sent++;
        }
        if (!sent) do_unsubscribe_one(s, c, NULL, pattern, kind);
        return;
    }
    for (int i = 1; i < argc; i++) {
        do_unsubscribe_one(s, c, argv[i], pattern, kind);
    }
}

static void client_unsub_all(cache_server_t *s, cache_client_t *c)
{
    for (int pattern = 0; pattern < 2; pattern++) {
        dict_t *dict = pattern ? s->pub_patterns : s->pub_channels;
        list_t *mine = pattern ? c->patterns : c->channels;
        if (!mine) continue;
        while (mine->head) {
            list_node_t *n = mine->head;
            sds_t *name = (sds_t *)n->value;
            pub_dict_remove_client(dict, name, c);
            list_del_node(mine, n);
            sds_free(name);
        }
    }
    c->sub_count = 0;
}

static void cmd_subscribe(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    do_subscribe(s, c, argc, argv, 0);
}

static void cmd_psubscribe(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    do_subscribe(s, c, argc, argv, 1);
}

static void cmd_unsubscribe(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    do_unsubscribe(s, c, argc, argv, 0);
}

static void cmd_punsubscribe(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    do_unsubscribe(s, c, argc, argv, 1);
}

static void push_pubsub_message(cache_client_t *target, int kind, const sds_t *pattern,
                                const sds_t *channel, const sds_t *message)
{
    sds_t *out = sds_new_len(0);
    if (!out) return;
    resp_writer_t w;
    resp_writer_init(&w, out, target->resp);
    if (kind == 0) { /* message: 3 elements */
        w.push(&w, 3);
        w.bulk_cstr(&w, "message");
    } else { /* pmessage: 4 elements */
        w.push(&w, 4);
        w.bulk_cstr(&w, "pmessage");
        w.bulk_sds(&w, pattern);
    }
    w.bulk_sds(&w, channel);
    w.bulk_sds(&w, message);
    cache_client_send_push(target, out->buf, out->len);
    sds_free(out);
}

static void cmd_publish(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc < 3) return;
    const sds_t *channel = argv[1];
    const sds_t *message = argv[2];
    long long receivers = 0;
    if (s->pub_channels) {
        list_t *clients = (list_t *)s->pub_channels->find(s->pub_channels, channel);
        if (clients) {
            for (list_node_t *n = clients->head; n; n = n->next) {
                cache_client_t *target = (cache_client_t *)n->value;
                if (target) {
                    push_pubsub_message(target, 0, NULL, channel, message);
                    receivers++;
                }
            }
        }
    }
    if (s->pub_patterns) {
        dict_iter_t it;
        dict_iter_init(s->pub_patterns, &it);
        dict_entry_t *de;
        while ((de = dict_iter_next(&it)) != NULL) {
            sds_t *pattern = (sds_t *)de->key;
            list_t *clients = (list_t *)de->val;
            if (!pattern || !clients) continue;
            if (!cache_stringmatch(pattern, channel)) continue;
            for (list_node_t *n = clients->head; n; n = n->next) {
                cache_client_t *target = (cache_client_t *)n->value;
                if (target) {
                    push_pubsub_message(target, 1, pattern, channel, message);
                    receivers++;
                }
            }
        }
        dict_iter_release(&it);
    }
    c->w.integer(&c->w, receivers);
}

static void cmd_pubsub(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc < 2) return;
    if (ci_eq(argv[1], "CHANNELS") || ci_eq(argv[1], "SHARDCHANNELS")) {
        sds_t pat_def = sds_view("*");
        const sds_t *pat = argc >= 3 ? argv[2] : &pat_def;
        list_t *names = list_new_sds();
        if (!names) { c->w.null_array(&c->w); return; }
        if (s->pub_channels) {
            dict_iter_t it;
            dict_iter_init(s->pub_channels, &it);
            dict_entry_t *de;
            while ((de = dict_iter_next(&it)) != NULL) {
                sds_t *ch = (sds_t *)de->key;
                list_t *clients = (list_t *)de->val;
                if (!ch || !clients || clients->len == 0) continue;
                if (cache_stringmatch(pat, ch)) {
                    sds_t *copy = sds_dup(ch);
                    if (copy) list_add_tail(names, copy);
                }
            }
            dict_iter_release(&it);
        }
        c->w.array(&c->w, (long)names->len);
        for (list_node_t *n = names->head; n; n = n->next)
            c->w.bulk_sds(&c->w, (sds_t *)n->value);
        list_destroy(names);
    } else if (ci_eq(argv[1], "NUMSUB") || ci_eq(argv[1], "SHARDNUMSUB")) {
        int nch = argc - 2;
        c->w.array(&c->w, nch * 2);
        for (int i = 2; i < argc; i++) {
            long long count = 0;
            list_t *clients = s->pub_channels ?
                (list_t *)s->pub_channels->find(s->pub_channels, argv[i]) : NULL;
            if (clients) count = (long long)clients->len;
            c->w.bulk_sds(&c->w, argv[i]);
            c->w.integer(&c->w, count);
        }
    } else if (ci_eq(argv[1], "NUMPAT")) {
        long long total = 0;
        if (s->pub_patterns) {
            dict_iter_t it;
            dict_iter_init(s->pub_patterns, &it);
            dict_entry_t *de;
            while ((de = dict_iter_next(&it)) != NULL) {
                list_t *clients = (list_t *)de->val;
                if (clients) total += (long long)clients->len;
            }
            dict_iter_release(&it);
        }
        c->w.integer(&c->w, total);
    } else if (ci_eq(argv[1], "HELP")) {
        c->w.array(&c->w, 4);
        c->w.bulk_cstr(&c->w, "PUBSUB <subcommand> [<arg> [value] [opt] ...]. Subcommands are:");
        c->w.bulk_cstr(&c->w, "CHANNELS [<pattern>]");
        c->w.bulk_cstr(&c->w, "NUMSUB [<channel> ...]");
        c->w.bulk_cstr(&c->w, "NUMPAT");
    } else {
        c->w.error(&c->w, "ERR Unknown subcommand or wrong number of arguments for 'pubsub'. Try PUBSUB HELP.");
    }
}

/* ------------------------------------------------------------------------- */
/* COMMAND                                                                   */
/* ------------------------------------------------------------------------- */

static long command_table_count(void)
{
    long n = 0;
    const cache_cmd_def_t *tables[6] = {
        cache_cmd_table_core, cache_cmd_table_keys,
        cache_cmd_table_coll, cache_cmd_table_admin, cache_cmd_table_repl,
        cache_cmd_table_ext
    };
    for (int t = 0; t < 6; t++)
        for (const cache_cmd_def_t *d = tables[t]; d && d->name; d++) n++;
    return n;
}

static void emit_command_def(cache_client_t *c, const cache_cmd_def_t *d)
{
    c->w.array(&c->w, 6);
    c->w.bulk_cstr(&c->w, d->name);
    c->w.integer(&c->w, d->arity);
    int nflags = 0;
    if (d->flags & CMD_WRITE) nflags++;
    if (d->flags & CMD_READONLY) nflags++;
    if (d->flags & CMD_ADMIN) nflags++;
    if (d->flags & CMD_NOSCRIPT) nflags++;
    c->w.array(&c->w, nflags);
    if (d->flags & CMD_WRITE) c->w.bulk_cstr(&c->w, "write");
    if (d->flags & CMD_READONLY) c->w.bulk_cstr(&c->w, "readonly");
    if (d->flags & CMD_ADMIN) c->w.bulk_cstr(&c->w, "admin");
    if (d->flags & CMD_NOSCRIPT) c->w.bulk_cstr(&c->w, "noscript");
    c->w.integer(&c->w, 0);
    c->w.integer(&c->w, 0);
    c->w.integer(&c->w, 0);
}

static void emit_all_commands(cache_client_t *c, int count_only)
{
    const cache_cmd_def_t *tables[6] = {
        cache_cmd_table_core, cache_cmd_table_keys,
        cache_cmd_table_coll, cache_cmd_table_admin, cache_cmd_table_repl,
        cache_cmd_table_ext
    };
    if (count_only) {
        c->w.integer(&c->w, command_table_count());
        return;
    }
    c->w.array(&c->w, command_table_count());
    for (int t = 0; t < 6; t++)
        for (const cache_cmd_def_t *d = tables[t]; d && d->name; d++)
            emit_command_def(c, d);
}

static void cmd_command(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)s;
    if (argc == 1) {
        emit_all_commands(c, 0);
        return;
    }
    if (ci_eq(argv[1], "COUNT")) {
        emit_all_commands(c, 1);
    } else if (ci_eq(argv[1], "LIST")) {
        emit_all_commands(c, 0);
    } else if (ci_eq(argv[1], "INFO")) {
        int n = 0;
        for (int i = 2; i < argc; i++)
            if (cache_cmd_lookup(argv[i])) n++;
        c->w.array(&c->w, n);
        for (int i = 2; i < argc; i++) {
            const cache_cmd_def_t *d = cache_cmd_lookup(argv[i]);
            if (d) emit_command_def(c, d);
        }
    } else if (ci_eq(argv[1], "DOCS")) {
        int n = 0;
        for (int i = 2; i < argc; i++)
            if (cache_cmd_lookup(argv[i])) n++;
        if (argc == 2) n = (int)command_table_count();
        c->w.map(&c->w, n);
        if (argc == 2) {
            const cache_cmd_def_t *tables[6] = {
                cache_cmd_table_core, cache_cmd_table_keys,
                cache_cmd_table_coll, cache_cmd_table_admin, cache_cmd_table_repl,
                cache_cmd_table_ext
            };
            for (int t = 0; t < 6; t++)
                for (const cache_cmd_def_t *d = tables[t]; d && d->name; d++) {
                    c->w.bulk_cstr(&c->w, d->name);
                    c->w.map(&c->w, 0);
                }
        } else {
            for (int i = 2; i < argc; i++) {
                const cache_cmd_def_t *d = cache_cmd_lookup(argv[i]);
                if (d) {
                    c->w.bulk_cstr(&c->w, d->name);
                    c->w.map(&c->w, 0);
                }
            }
        }
    } else if (ci_eq(argv[1], "GETKEYS")) {
        if (argc < 3) {
            c->w.error(&c->w, "ERR Invalid number of arguments specified for command");
            return;
        }
        const cache_cmd_def_t *d = cache_cmd_lookup(argv[2]);
        if (!d) {
            c->w.error(&c->w, "ERR Invalid command specified");
            return;
        }
        if (argc < 4) {
            c->w.error(&c->w, "ERR Invalid number of arguments specified for command");
            return;
        }
        c->w.array(&c->w, 1);
        c->w.bulk_sds(&c->w, argv[3]);
    } else if (ci_eq(argv[1], "HELP")) {
        c->w.array(&c->w, 5);
        c->w.bulk_cstr(&c->w, "COMMAND <subcommand> [<arg> [value] [opt] ...]. Subcommands are:");
        c->w.bulk_cstr(&c->w, "COUNT");
        c->w.bulk_cstr(&c->w, "LIST");
        c->w.bulk_cstr(&c->w, "INFO [<command-name> ...]");
        c->w.bulk_cstr(&c->w, "DOCS [<command-name> ...]");
    } else {
        c->w.error(&c->w, "ERR Unknown subcommand or wrong number of arguments for 'command'. Try COMMAND HELP.");
    }
}

/* ------------------------------------------------------------------------- */
/* EVAL / EVALSHA wrappers                                                   */
/* ------------------------------------------------------------------------- */

static void cmd_eval(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    cache_script_cmd_eval(s, c, argc, argv, 0);
}

static void cmd_evalsha(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    cache_script_cmd_eval(s, c, argc, argv, 1);
}

/* ------------------------------------------------------------------------- */
/* command table                                                             */
/* ------------------------------------------------------------------------- */

const cache_cmd_def_t cache_cmd_table_admin[] = {
    {"ping", -1, CMD_READONLY | CMD_ALLOW_SUB, cmd_ping},
    {"echo", -2, CMD_READONLY | CMD_ALLOW_SUB, cmd_echo},
    {"quit", 1, CMD_CTRL | CMD_ALLOW_SUB, cmd_quit},
    {"select", 2, CMD_READONLY | CMD_NOSCRIPT | CMD_ALLOW_SUB, cmd_select},
    {"auth", -2, CMD_READONLY | CMD_ALLOW_SUB, cmd_auth},
    {"hello", -1, CMD_READONLY | CMD_ALLOW_SUB, cmd_hello},
    {"client", -2, CMD_ADMIN | CMD_READONLY, cmd_client},
    {"config", -2, CMD_ADMIN | CMD_READONLY | CMD_NOSCRIPT, cmd_config},
    {"command", -1, CMD_READONLY | CMD_ALLOW_SUB, cmd_command},
    {"info", -1, CMD_READONLY, cmd_info},
    {"dbsize", 1, CMD_READONLY, cmd_dbsize},
    {"flushdb", -1, CMD_WRITE | CMD_NO_MEMTRACK, cmd_flushdb},
    {"flushall", -1, CMD_WRITE | CMD_NO_MEMTRACK, cmd_flushall},
    {"save", 1, CMD_ADMIN | CMD_READONLY | CMD_NOSCRIPT, cmd_save},
    {"bgsave", -1, CMD_ADMIN | CMD_READONLY | CMD_NOSCRIPT, cmd_bgsave},
    {"lastsave", 1, CMD_READONLY, cmd_lastsave},
    {"bgrewriteaof", 1, CMD_ADMIN | CMD_READONLY | CMD_NOSCRIPT, cmd_bgrewriteaof},
    {"time", 1, CMD_READONLY, cmd_time},
    {"role", 1, CMD_READONLY, cmd_role},
    {"readonly", 1, CMD_READONLY, cmd_readonly},
    {"readwrite", 1, CMD_READONLY, cmd_readonly},
    {"wait", 3, CMD_READONLY, cmd_wait},
    {"memory", -2, CMD_READONLY, cmd_memory},
    {"reset", 1, CMD_READONLY | CMD_ALLOW_SUB, cmd_reset},
    {"lolwut", -1, CMD_READONLY, cmd_lolwut},
    {"subscribe", -2, CMD_READONLY | CMD_ALLOW_SUB | CMD_NOSCRIPT, cmd_subscribe},
    {"psubscribe", -2, CMD_READONLY | CMD_ALLOW_SUB | CMD_NOSCRIPT, cmd_psubscribe},
    {"unsubscribe", -1, CMD_READONLY | CMD_ALLOW_SUB | CMD_NOSCRIPT, cmd_unsubscribe},
    {"punsubscribe", -1, CMD_READONLY | CMD_ALLOW_SUB | CMD_NOSCRIPT, cmd_punsubscribe},
    {"publish", 3, CMD_READONLY | CMD_NOSCRIPT, cmd_publish},
    {"pubsub", -2, CMD_READONLY | CMD_ALLOW_SUB, cmd_pubsub},
    {"eval", -3, CMD_WRITE | CMD_NO_AOF | CMD_NOSCRIPT | CMD_NO_MEMTRACK, cmd_eval},
    {"evalsha", -3, CMD_WRITE | CMD_NO_AOF | CMD_NOSCRIPT | CMD_NO_MEMTRACK, cmd_evalsha},
    {"script", -2, CMD_READONLY | CMD_NOSCRIPT, cache_script_cmd_script},
    {NULL, 0, 0, NULL}
};