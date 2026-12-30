#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

#include "cache_cmd.h"
#include "cache_persist.h"
#include "cache_util.h"

/* ============================================================
 * 二进制缓冲辅助
 * ============================================================ */

static int buf_u8(sds_t *b, unsigned char v)
{
    return sds_cat(b, &v, 1);
}

static int buf_u32(sds_t *b, uint32_t v)
{
    unsigned char tmp[4];
    tmp[0] = (unsigned char)(v & 0xff);
    tmp[1] = (unsigned char)((v >> 8) & 0xff);
    tmp[2] = (unsigned char)((v >> 16) & 0xff);
    tmp[3] = (unsigned char)((v >> 24) & 0xff);
    return sds_cat(b, tmp, 4);
}

static int buf_u64(sds_t *b, uint64_t v)
{
    unsigned char tmp[8];
    for (int i = 0; i < 8; i++)
    {
        tmp[i] = (unsigned char)((v >> (i * 8)) & 0xff);
    }
    return sds_cat(b, tmp, 8);
}

static int buf_double(sds_t *b, double d)
{
    uint64_t bits = 0;
    memcpy(&bits, &d, sizeof(bits));
    return buf_u64(b, bits);
}

/* 更安全的字符串写法：长度 + 字节 */
static int buf_string(sds_t *b, const sds_t *s)
{
    if (buf_u32(b, (uint32_t)s->len) != 0)
    {
        return -1;
    }
    return sds_cat(b, s->buf, s->len);
}

/* RESP 数组命令追加（用于 AOF） */
static void aof_buf_cmd(sds_t *buf, int argc, sds_t **argv)
{
    char head[48];
    int n = snprintf(head, sizeof(head), "*%d\r\n", argc);
    sds_cat(buf, head, (size_t)n);
    for (int i = 0; i < argc; i++)
    {
        n = snprintf(head, sizeof(head), "$%zu\r\n", argv[i]->len);
        sds_cat(buf, head, (size_t)n);
        sds_cat(buf, argv[i]->buf, argv[i]->len);
        sds_cat(buf, "\r\n", 2);
    }
}

static int write_file_atomic(const char *path, const char *data, size_t len)
{
    char tmp[1300];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *fp = fopen(tmp, "wb");
    if (fp == NULL)
    {
        return -1;
    }
    size_t written = (len > 0) ? fwrite(data, 1, len, fp) : 0;
    if (written != len)
    {
        fclose(fp);
        remove(tmp);
        return -1;
    }
    fflush(fp);
#if defined(_WIN32)
    _commit(_fileno(fp));
#else
    fsync(fileno(fp));
#endif
    fclose(fp);
#if defined(_WIN32)
    remove(path);
#endif
    if (rename(tmp, path) != 0)
    {
        /* 目标已存在时某些平台 rename 会失败，重试 */
        remove(path);
        if (rename(tmp, path) != 0)
        {
            remove(tmp);
            return -1;
        }
    }
    return 0;
}

/* ============================================================
 * RDB 快照：CSDBRDB1 格式
 * ============================================================ */

#define RDB_MAGIC "CSDBRDB1"
#define RDB_VERSION 1u
#define RDB_OP_SELECTDB 0xFA
#define RDB_OP_EXPIRE_MS 0xFC
#define RDB_OP_TYPE 0xFD
#define RDB_OP_KEY 0x01
#define RDB_OP_EOF 0xFF

static void rdb_emit_key_header(sds_t *buf, int dbidx, int *cur_db, uint64_t expire,
                               unsigned char type)
{
    if (*cur_db != dbidx)
    {
        buf_u8(buf, RDB_OP_SELECTDB);
        buf_u32(buf, (uint32_t)dbidx);
        *cur_db = dbidx;
    }
    if (expire != 0)
    {
        buf_u8(buf, RDB_OP_EXPIRE_MS);
        buf_u64(buf, expire);
    }
    buf_u8(buf, RDB_OP_TYPE);
    buf_u8(buf, type);
    buf_u8(buf, RDB_OP_KEY);
}

static void rdb_emit_entry(sds_t *buf, int dbidx, int *cur_db, const sds_t *key,
                           const cache_obj_t *obj, uint64_t expire)
{
    rdb_emit_key_header(buf, dbidx, cur_db, expire, obj->type);
    buf_string(buf, key);
    switch (obj->type)
    {
    case CACHE_OBJ_STRING:
        buf_string(buf, obj->ptr.str);
        break;
    case CACHE_OBJ_LIST:
    {
        list_t *l = obj->ptr.list;
        buf_u32(buf, (uint32_t)l->len);
        for (list_node_t *n = l->head; n != NULL; n = n->next)
        {
            buf_string(buf, (const sds_t *)n->value);
        }
        break;
    }
    case CACHE_OBJ_HASH:
    {
        dict_t *h = obj->ptr.hash;
        buf_u32(buf, (uint32_t)h->count(h));
        dict_iter_t it;
        dict_iter_init(h, &it);
        dict_entry_t *de;
        while ((de = dict_iter_next(&it)) != NULL)
        {
            buf_string(buf, (const sds_t *)de->key);
            buf_string(buf, (const sds_t *)de->val);
        }
        dict_iter_release(&it);
        break;
    }
    case CACHE_OBJ_SET:
    {
        dict_t *st = obj->ptr.set;
        buf_u32(buf, (uint32_t)st->count(st));
        dict_iter_t it;
        dict_iter_init(st, &it);
        dict_entry_t *de;
        while ((de = dict_iter_next(&it)) != NULL)
        {
            buf_string(buf, (const sds_t *)de->key);
        }
        dict_iter_release(&it);
        break;
    }
    case CACHE_OBJ_ZSET:
    {
        zset_t *zs = obj->ptr.zset;
        buf_u32(buf, (uint32_t)zset_count(zs));
        for (zskiplist_node_t *n = zs->zsl->header->level[0].forward; n != NULL;
             n = n->level[0].forward)
        {
            buf_string(buf, n->ele);
            buf_double(buf, n->score);
        }
        break;
    }
    case CACHE_OBJ_STREAM:
    {
        cache_stream_t *st = obj->ptr.stream;
        buf_u32(buf, (uint32_t)(st != NULL ? st->len : 0));
        if (st != NULL)
        {
            for (size_t i = 0; i < st->len; i++)
            {
                cache_stream_entry_t *e = &st->entries[i];
                buf_u64(buf, e->ms);
                buf_u64(buf, e->seq);
                buf_u32(buf, (uint32_t)e->num_fields);
                for (int j = 0; j < e->num_fields; j++)
                {
                    buf_string(buf, e->fields[j * 2]);
                    buf_string(buf, e->fields[j * 2 + 1]);
                }
            }
        }
        break;
    }
    default:
        break;
    }
}

typedef struct bg_save_ctx
{
    cache_server_t *s;
    char path[1300];
    sds_t *buf;
} bg_save_ctx_t;

static void bg_save_finish(cache_server_t *s, int ok)
{
    if (ok)
    {
        s->lastsave = time(NULL);
    }
    s->bgsave_active = 0;
}

static void *bg_save_thread(void *arg)
{
    bg_save_ctx_t *ctx = (bg_save_ctx_t *)arg;
    int rc = write_file_atomic(ctx->path, ctx->buf->buf, ctx->buf->len);
    if (rc != 0)
    {
        fprintf(stderr, "缓存快照写入失败: %s\n", ctx->path);
    }
    bg_save_finish(ctx->s, rc == 0);
    sds_free(ctx->buf);
    free(ctx);
    return NULL;
}

sds_t *cache_persist_rdb_serialize(cache_server_t *s)
{
    if (s == NULL)
    {
        return NULL;
    }
    sds_t *buf = sds_new_len(0);
    if (buf == NULL)
    {
        return NULL;
    }
    sds_cat(buf, RDB_MAGIC, 8);
    buf_u32(buf, RDB_VERSION);
    int cur_db = -1;
    for (int dbi = 0; dbi < s->dbnum; dbi++)
    {
        cache_db_t *db = s->dbs[dbi];
        if (db == NULL)
        {
            continue;
        }
        uint64_t now = cache_mstime();
        dict_iter_t it;
        dict_iter_init(db->dict, &it);
        dict_entry_t *de;
        while ((de = dict_iter_next(&it)) != NULL)
        {
            const sds_t *key = (const sds_t *)de->key;
            uint64_t expire = cache_db_get_expire(db, key);
            if (expire != 0 && expire <= now)
            {
                continue; /* 已过期键不写入快照 */
            }
            rdb_emit_entry(buf, dbi, &cur_db, key, (const cache_obj_t *)de->val, expire);
        }
        dict_iter_release(&it);
    }
    buf_u8(buf, RDB_OP_EOF);
    uint64_t crc = cache_crc64(0, buf->buf, buf->len - 1);
    buf_u64(buf, crc);
    return buf;
}

int cache_persist_rdb_save(cache_server_t *s, int background)
{
    if (s == NULL)
    {
        return -1;
    }
    sds_t *buf = cache_persist_rdb_serialize(s);
    if (buf == NULL)
    {
        return -1;
    }

    if (background)
    {
        bg_save_ctx_t *ctx = (bg_save_ctx_t *)calloc(1, sizeof(bg_save_ctx_t));
        if (ctx != NULL)
        {
            ctx->s = s;
            snprintf(ctx->path, sizeof(ctx->path), "%s", s->rdb_path);
            ctx->buf = buf;
            s->bgsave_active = 1;
            pthread_t th;
            if (pthread_create(&th, NULL, bg_save_thread, ctx) == 0)
            {
                pthread_detach(th);
                return 0;
            }
            s->bgsave_active = 0;
            free(ctx);
        }
    }
    int rc = write_file_atomic(s->rdb_path, buf->buf, buf->len);
    sds_free(buf);
    if (rc == 0)
    {
        s->lastsave = time(NULL);
    }
    return rc;
}

/* ---------- 读取游标 ---------- */

typedef struct rd_cur
{
    const unsigned char *p;
    size_t len;
    size_t pos;
} rd_cur_t;

static int rd_u8(rd_cur_t *c, unsigned char *out)
{
    if (c->pos + 1 > c->len)
    {
        return -1;
    }
    *out = c->p[c->pos++];
    return 0;
}

static int rd_u32(rd_cur_t *c, uint32_t *out)
{
    if (c->pos + 4 > c->len)
    {
        return -1;
    }
    uint32_t v = 0;
    for (int i = 0; i < 4; i++)
    {
        v |= ((uint32_t)c->p[c->pos + i]) << (i * 8);
    }
    c->pos += 4;
    *out = v;
    return 0;
}

static int rd_u64(rd_cur_t *c, uint64_t *out)
{
    if (c->pos + 8 > c->len)
    {
        return -1;
    }
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
    {
        v |= ((uint64_t)c->p[c->pos + i]) << (i * 8);
    }
    c->pos += 8;
    *out = v;
    return 0;
}

static int rd_string(rd_cur_t *c, sds_t **out)
{
    uint32_t len = 0;
    if (rd_u32(c, &len) != 0 || c->pos + len > c->len)
    {
        return -1;
    }
    sds_t *s = sds_new(c->p + c->pos, len);
    c->pos += len;
    if (s == NULL)
    {
        return -1;
    }
    *out = s;
    return 0;
}

/* 解析并加载一份 data 归本函数所有的 CSDBRDB1 快照（出错时释放 data） */
static int rdb_load_owned(cache_server_t *s, unsigned char *data, size_t len)
{
    if (s == NULL)
    {
        free(data);
        return -1;
    }
    if (len < 8 + 4 + 1 + 8 || memcmp(data, RDB_MAGIC, 8) != 0)
    {
        fprintf(stderr, "缓存快照格式无效: %s\n", s->rdb_path);
        free(data);
        return -1;
    }
    uint32_t ver = (uint32_t)data[8] | ((uint32_t)data[9] << 8) | ((uint32_t)data[10] << 16) |
                   ((uint32_t)data[11] << 24);
    if (ver != RDB_VERSION)
    {
        fprintf(stderr, "缓存快照版本不支持: %u\n", ver);
        free(data);
        return -1;
    }
    /* 最后 9 字节：EOF 操作码 + 8 字节 CRC64，校验范围为其之前所有字节 */
    if (data[len - 9] != RDB_OP_EOF)
    {
        fprintf(stderr, "缓存快照缺少 EOF 标记: %s\n", s->rdb_path);
        free(data);
        return -1;
    }
    uint64_t expect_crc = 0;
    for (int i = 0; i < 8; i++)
    {
        expect_crc |= ((uint64_t)data[len - 8 + i]) << (i * 8);
    }
    uint64_t crc = cache_crc64(0, data, len - 9);
    if (crc != expect_crc)
    {
        fprintf(stderr, "缓存快照 CRC64 校验失败: %s\n", s->rdb_path);
        free(data);
        return -1;
    }
    rd_cur_t cur;
    cur.p = data;
    cur.len = len - 9;
    cur.pos = 12;
    int dbidx = 0;
    uint64_t pending_expire = 0;
    unsigned char pending_type = 0;
    int have_expire = 0;
    int have_type = 0;
    while (cur.pos < cur.len)
    {
        unsigned char op = 0;
        if (rd_u8(&cur, &op) != 0)
        {
            goto fail;
        }
        if (op == RDB_OP_EOF)
        {
            break;
        }
        if (op == RDB_OP_SELECTDB)
        {
            uint32_t d = 0;
            if (rd_u32(&cur, &d) != 0 || d >= (uint32_t)s->dbnum)
            {
                goto fail;
            }
            dbidx = (int)d;
        }
        else if (op == RDB_OP_EXPIRE_MS)
        {
            if (rd_u64(&cur, &pending_expire) != 0)
            {
                goto fail;
            }
            have_expire = 1;
        }
        else if (op == RDB_OP_TYPE)
        {
            if (rd_u8(&cur, &pending_type) != 0 || pending_type > CACHE_OBJ_STREAM)
            {
                goto fail;
            }
            have_type = 1;
        }
        else if (op == RDB_OP_KEY)
        {
            if (!have_type)
            {
                goto fail;
            }
            sds_t *key = NULL;
            if (rd_string(&cur, &key) != 0)
            {
                goto fail;
            }
            cache_obj_t *obj = NULL;
            if (pending_type == CACHE_OBJ_STRING)
            {
                sds_t *val = NULL;
                if (rd_string(&cur, &val) != 0)
                {
                    sds_free(key);
                    goto fail;
                }
                obj = cache_obj_new_string(val);
                if (obj == NULL)
                {
                    sds_free(key);
                    goto fail;
                }
            }
            else if (pending_type == CACHE_OBJ_LIST)
            {
                uint32_t cnt = 0;
                if (rd_u32(&cur, &cnt) != 0)
                {
                    sds_free(key);
                    goto fail;
                }
                obj = cache_obj_new_list();
                if (obj == NULL)
                {
                    sds_free(key);
                    goto fail;
                }
                for (uint32_t i = 0; i < cnt; i++)
                {
                    sds_t *elem = NULL;
                    if (rd_string(&cur, &elem) != 0)
                    {
                        sds_free(key);
                        cache_obj_free(obj);
                        goto fail;
                    }
                    if (list_add_tail(obj->ptr.list, elem) == NULL)
                    {
                        sds_free(elem);
                        sds_free(key);
                        cache_obj_free(obj);
                        goto fail;
                    }
                }
            }
            else if (pending_type == CACHE_OBJ_SET)
            {
                uint32_t cnt = 0;
                if (rd_u32(&cur, &cnt) != 0)
                {
                    sds_free(key);
                    goto fail;
                }
                obj = cache_obj_new_set();
                if (obj == NULL)
                {
                    sds_free(key);
                    goto fail;
                }
                for (uint32_t i = 0; i < cnt; i++)
                {
                    sds_t *m = NULL;
                    if (rd_string(&cur, &m) != 0)
                    {
                        sds_free(key);
                        cache_obj_free(obj);
                        goto fail;
                    }
                    if (obj->ptr.set->add(obj->ptr.set, m, (void *)1) != 1)
                    {
                        sds_free(m);
                    }
                }
            }
            else if (pending_type == CACHE_OBJ_HASH)
            {
                uint32_t cnt = 0;
                if (rd_u32(&cur, &cnt) != 0)
                {
                    sds_free(key);
                    goto fail;
                }
                obj = cache_obj_new_hash();
                if (obj == NULL)
                {
                    sds_free(key);
                    goto fail;
                }
                for (uint32_t i = 0; i < cnt; i++)
                {
                    sds_t *f = NULL;
                    sds_t *v = NULL;
                    if (rd_string(&cur, &f) != 0)
                    {
                        sds_free(key);
                        cache_obj_free(obj);
                        goto fail;
                    }
                    if (rd_string(&cur, &v) != 0)
                    {
                        sds_free(f);
                        sds_free(key);
                        cache_obj_free(obj);
                        goto fail;
                    }
                    if (obj->ptr.hash->put(obj->ptr.hash, f, v) < 0)
                    {
                        sds_free(f);
                        sds_free(v);
                        sds_free(key);
                        cache_obj_free(obj);
                        goto fail;
                    }
                }
            }
            else if (pending_type == CACHE_OBJ_STREAM)
            {
                uint32_t cnt = 0;
                if (rd_u32(&cur, &cnt) != 0)
                {
                    sds_free(key);
                    goto fail;
                }
                obj = cache_obj_new_stream();
                if (obj == NULL)
                {
                    sds_free(key);
                    goto fail;
                }
                int bad = 0;
                for (uint32_t i = 0; i < cnt && !bad; i++)
                {
                    uint64_t ms = 0;
                    uint64_t seq = 0;
                    uint32_t nf = 0;
                    if (rd_u64(&cur, &ms) != 0 || rd_u64(&cur, &seq) != 0 || rd_u32(&cur, &nf) != 0)
                    {
                        bad = 1;
                        break;
                    }
                    sds_t **fields = NULL;
                    if (nf > 0)
                    {
                        fields = (sds_t **)calloc((size_t)nf * 2, sizeof(sds_t *));
                        if (fields == NULL)
                        {
                            bad = 1;
                            break;
                        }
                        for (uint32_t j = 0; j < nf * 2; j++)
                        {
                            if (rd_string(&cur, &fields[j]) != 0)
                            {
                                for (uint32_t k = 0; k < j; k++)
                                {
                                    sds_free(fields[k]);
                                }
                                free(fields);
                                bad = 1;
                                break;
                            }
                        }
                        if (bad)
                        {
                            break;
                        }
                    }
                    if (cache_stream_append(obj->ptr.stream, ms, seq, (int)nf, fields) != 1)
                    {
                        bad = 1;
                        break;
                    }
                }
                if (bad)
                {
                    sds_free(key);
                    cache_obj_free(obj);
                    goto fail;
                }
            }
            else if (pending_type == CACHE_OBJ_ZSET)
            {
                uint32_t cnt = 0;
                if (rd_u32(&cur, &cnt) != 0)
                {
                    sds_free(key);
                    goto fail;
                }
                obj = cache_obj_new_zset();
                if (obj == NULL)
                {
                    sds_free(key);
                    goto fail;
                }
                for (uint32_t i = 0; i < cnt; i++)
                {
                    sds_t *m = NULL;
                    uint64_t bits = 0;
                    if (rd_string(&cur, &m) != 0)
                    {
                        sds_free(key);
                        cache_obj_free(obj);
                        goto fail;
                    }
                    if (rd_u64(&cur, &bits) != 0)
                    {
                        sds_free(m);
                        sds_free(key);
                        cache_obj_free(obj);
                        goto fail;
                    }
                    double score = 0;
                    memcpy(&score, &bits, sizeof(score));
                    if (zset_insert(obj->ptr.zset, m, score) < 0)
                    {
                        sds_free(m);
                        sds_free(key);
                        cache_obj_free(obj);
                        goto fail;
                    }
                }
            }
            else
            {
                sds_free(key);
                goto fail;
            }
            sds_t *qkey = sds_dup(key);
            int added_ok;
            if (cache_db_raw_get(s->dbs[dbidx], key) != NULL)
            {
                /* 重复键：覆盖 */
                added_ok = cache_db_raw_set(s->dbs[dbidx], key, obj) == 1;
            }
            else
            {
                added_ok = cache_db_raw_add(s->dbs[dbidx], key, obj) == 1;
            }
            if (!added_ok)
            {
                sds_free(qkey);
                sds_free(key);
                cache_obj_free(obj);
                goto fail;
            }
            if (have_expire && pending_expire != 0 && qkey != NULL)
            {
                cache_db_set_expire(s->dbs[dbidx], qkey, pending_expire);
            }
            sds_free(qkey);
            have_type = 0;
            have_expire = 0;
            pending_expire = 0;
        }
        else
        {
            goto fail;
        }
    }
    free(data);
    return 0;

fail:
    fprintf(stderr, "缓存快照解析失败: %s\n", s->rdb_path);
    free(data);
    return -1;
}

int cache_persist_rdb_load(cache_server_t *s)
{
    if (s == NULL)
    {
        return -1;
    }
    FILE *fp = fopen(s->rdb_path, "rb");
    if (fp == NULL)
    {
        return -1;
    }
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsz < 0)
    {
        fclose(fp);
        return -1;
    }
    unsigned char *data = (unsigned char *)malloc((size_t)fsz + 1);
    if (data == NULL)
    {
        fclose(fp);
        return -1;
    }
    size_t nread = fread(data, 1, (size_t)fsz, fp);
    fclose(fp);
    if (nread != (size_t)fsz)
    {
        free(data);
        return -1;
    }
    return rdb_load_owned(s, data, (size_t)fsz);
}

int cache_persist_rdb_load_buffer(cache_server_t *s, const unsigned char *src, size_t len)
{
    if (s == NULL || src == NULL || len == 0)
    {
        return -1;
    }
    unsigned char *copy = (unsigned char *)malloc(len + 1);
    if (copy == NULL)
    {
        return -1;
    }
    memcpy(copy, src, len);
    copy[len] = 0;
    return rdb_load_owned(s, copy, len);
}

/* ============================================================
 * AOF
 * ============================================================ */

void cache_persist_aof_open(cache_server_t *s)
{
    if (s == NULL)
    {
        return;
    }
    if (s->aof != NULL)
    {
        fflush(s->aof);
        fclose(s->aof);
        s->aof = NULL;
    }
    s->aof = fopen(s->aof_path, "ab");
    if (s->aof == NULL)
    {
        fprintf(stderr, "无法打开 AOF 文件: %s\n", s->aof_path);
        return;
    }
    s->aof_selected_db = -1;
    s->aof_fsync_dirty = 0;
}

void cache_persist_aof_feed(cache_server_t *s, int dbidx, int argc, sds_t **argv)
{
    if (s == NULL || s->aof == NULL || argc <= 0 || argv == NULL)
    {
        return;
    }
    if (s->aof_selected_db != dbidx)
    {
        char num[32];
        int n = snprintf(num, sizeof(num), "%d", dbidx);
        sds_t sel_cmd;
        sds_t sel_arg;
        sel_cmd.len = 6;
        sel_cmd.alloc = 7;
        sel_cmd.buf = "SELECT";
        sel_arg.len = (size_t)n;
        sel_arg.alloc = (size_t)n + 1;
        sel_arg.buf = num;
        sds_t *sel_args[2] = {&sel_cmd, &sel_arg};
        sds_t *tmp = sds_new_len(0);
        if (tmp != NULL)
        {
            aof_buf_cmd(tmp, 2, sel_args);
            fwrite(tmp->buf, 1, tmp->len, s->aof);
            sds_free(tmp);
        }
        s->aof_selected_db = dbidx;
    }
    sds_t *tmp = sds_new_len(0);
    if (tmp == NULL)
    {
        return;
    }
    aof_buf_cmd(tmp, argc, argv);
    size_t wr = fwrite(tmp->buf, 1, tmp->len, s->aof);
    (void)wr;
    sds_free(tmp);
    fflush(s->aof);
    s->aof_fsync_dirty = 1;
    if (s->appendfsync == CACHE_AOF_FSYNC_ALWAYS)
    {
#if defined(_WIN32)
        _commit(_fileno(s->aof));
#else
        fsync(fileno(s->aof));
#endif
        s->aof_fsync_dirty = 0;
    }
}

int cache_persist_aof_load(cache_server_t *s)
{
    if (s == NULL)
    {
        return -1;
    }
    FILE *fp = fopen(s->aof_path, "rb");
    if (fp == NULL)
    {
        return -1;
    }
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsz <= 0)
    {
        fclose(fp);
        return 0;
    }
    unsigned char *data = (unsigned char *)malloc((size_t)fsz);
    if (data == NULL)
    {
        fclose(fp);
        return -1;
    }
    size_t nread = fread(data, 1, (size_t)fsz, fp);
    fclose(fp);
    if (nread != (size_t)fsz)
    {
        free(data);
        return -1;
    }
    cache_client_t fc;
    memset(&fc, 0, sizeof(fc));
    fc.server = s;
    fc.fd = -1;
    fc.db = 0;
    fc.resp = 2;
    fc.authenticated = 1;
    fc.out = sds_new_len(0);
    if (fc.out == NULL)
    {
        free(data);
        return -1;
    }
    resp_writer_init(&fc.w, fc.out, 2);
    resp_reader_init(&fc.reader);
    s->loading = 1;
    size_t off = 0;
    while (off < (size_t)fsz)
    {
        size_t chunk = (size_t)fsz - off;
        if (chunk > 65536)
        {
            chunk = 65536;
        }
        if (resp_reader_feed(&fc.reader, data + off, chunk) != 0)
        {
            fprintf(stderr, "AOF 缓冲区分配失败: %s\n", s->aof_path);
            s->loading = 0;
            resp_reader_free(&fc.reader);
            sds_free(fc.out);
            free(data);
            return -1;
        }
        off += chunk;
        for (;;)
        {
            sds_t **argv = NULL;
            int argc = 0;
            char err[160];
            err[0] = '\0';
            int rc = resp_reader_next(&fc.reader, &argv, &argc, err, sizeof(err));
            if (rc == 0)
            {
                break;
            }
            if (rc < 0)
            {
                fprintf(stderr, "AOF 解析异常（%s），忽略后续内容: %s\n", err, s->aof_path);
                goto done;
            }
            fc.flags = 0;
            fc.w.last_error = 0;
            fc.out->len = 0;
            fc.out->buf[0] = '\0';
            cache_cmd_dispatch(s, &fc, argc, argv);
            resp_free_argv(argc, argv);
        }
    }
    if (fc.reader.len > fc.reader.pos)
    {
        fprintf(stderr, "AOF 尾部存在不完整命令，已忽略: %s\n", s->aof_path);
    }
done:
    s->loading = 0;
    resp_reader_free(&fc.reader);
    sds_free(fc.out);
    free(data);
    return 0;
}

/* AOF 重写：把当前内存数据集写成等价的确定性写命令 */
int cache_persist_aof_rewrite(cache_server_t *s)
{
    if (s == NULL)
    {
        return -1;
    }
    sds_t *buf = sds_new_len(0);
    if (buf == NULL)
    {
        return -1;
    }
    for (int dbi = 0; dbi < s->dbnum; dbi++)
    {
        cache_db_t *db = s->dbs[dbi];
        if (db == NULL)
        {
            continue;
        }
        char num[32];
        int n = snprintf(num, sizeof(num), "%d", dbi);
        sds_t sel_cmd = {6, 7, "SELECT"};
        sds_t sel_arg = {(size_t)n, (size_t)n + 1, num};
        sds_t *sel_args[2] = {&sel_cmd, &sel_arg};
        /* 每个库只要有键，先写 SELECT */
        if (db->dict->count(db->dict) == 0)
        {
            continue;
        }
        aof_buf_cmd(buf, 2, sel_args);
        dict_iter_t it;
        dict_iter_init(db->dict, &it);
        dict_entry_t *de;
        while ((de = dict_iter_next(&it)) != NULL)
        {
            const sds_t *key = (const sds_t *)de->key;
            cache_obj_t *obj = (cache_obj_t *)de->val;
            uint64_t expire = cache_db_get_expire(db, key);
            if (expire != 0 && expire <= cache_mstime())
            {
                continue;
            }
            if (obj->type == CACHE_OBJ_STRING)
            {
                sds_t set = {3, 4, "SET"};
                sds_t *args[3] = {&set, (sds_t *)key, obj->ptr.str};
                aof_buf_cmd(buf, 3, args);
            }
            else if (obj->type == CACHE_OBJ_LIST)
            {
                list_t *l = obj->ptr.list;
                sds_t rpush = {5, 6, "RPUSH"};
                list_node_t *node = l->head;
                while (node != NULL)
                {
                    sds_t *args[66];
                    int argc = 0;
                    args[argc++] = &rpush;
                    args[argc++] = (sds_t *)key;
                    while (node != NULL && argc < 66)
                    {
                        args[argc++] = (sds_t *)node->value;
                        node = node->next;
                    }
                    aof_buf_cmd(buf, argc, args);
                }
            }
            else if (obj->type == CACHE_OBJ_SET)
            {
                dict_t *st = obj->ptr.set;
                dict_iter_t sit;
                dict_iter_init(st, &sit);
                dict_entry_t *sde;
                sds_t sadd = {4, 5, "SADD"};
                sds_t *args[66];
                int argc = 0;
                args[argc++] = &sadd;
                args[argc++] = (sds_t *)key;
                while ((sde = dict_iter_next(&sit)) != NULL)
                {
                    args[argc++] = (sds_t *)sde->key;
                    if (argc >= 66)
                    {
                        aof_buf_cmd(buf, argc, args);
                        argc = 0;
                        args[argc++] = &sadd;
                        args[argc++] = (sds_t *)key;
                    }
                }
                if (argc > 2)
                {
                    aof_buf_cmd(buf, argc, args);
                }
                dict_iter_release(&sit);
            }
            else if (obj->type == CACHE_OBJ_HASH)
            {
                dict_t *h = obj->ptr.hash;
                dict_iter_t hit;
                dict_iter_init(h, &hit);
                dict_entry_t *hde;
                sds_t hset = {4, 5, "HSET"};
                sds_t *args[66];
                int argc = 0;
                args[argc++] = &hset;
                args[argc++] = (sds_t *)key;
                while ((hde = dict_iter_next(&hit)) != NULL)
                {
                    if (argc + 2 > 66)
                    {
                        aof_buf_cmd(buf, argc, args);
                        argc = 0;
                        args[argc++] = &hset;
                        args[argc++] = (sds_t *)key;
                    }
                    args[argc++] = (sds_t *)hde->key;
                    args[argc++] = (sds_t *)hde->val;
                }
                if (argc > 2)
                {
                    aof_buf_cmd(buf, argc, args);
                }
                dict_iter_release(&hit);
            }
            else if (obj->type == CACHE_OBJ_ZSET)
            {
                zset_t *zs = obj->ptr.zset;
                sds_t zadd = {4, 5, "ZADD"};
                for (zskiplist_node_t *zn = zs->zsl->header->level[0].forward; zn != NULL;
                     zn = zn->level[0].forward)
                {
                    char sbuf[64];
                    cache_d2string(sbuf, sizeof(sbuf), zn->score);
                    sds_t *score_sds = sds_from_cstr(sbuf);
                    if (score_sds == NULL)
                    {
                        continue;
                    }
                    sds_t *one[4] = {&zadd, (sds_t *)key, score_sds, zn->ele};
                    aof_buf_cmd(buf, 4, one);
                    sds_free(score_sds);
                }
            }
            else if (obj->type == CACHE_OBJ_STREAM)
            {
                cache_stream_t *st = obj->ptr.stream;
                sds_t xadd = {4, 5, "XADD"};
                for (size_t i = 0; st != NULL && i < st->len; i++)
                {
                    cache_stream_entry_t *e = &st->entries[i];
                    char idbuf[64];
                    int idn = snprintf(idbuf, sizeof(idbuf), "%llu-%llu", (unsigned long long)e->ms,
                                       (unsigned long long)e->seq);
                    sds_t idarg = {(size_t)idn, (size_t)idn + 1, idbuf};
                    int argc = 0;
                    sds_t **args = (sds_t **)malloc((size_t)(3 + e->num_fields * 2) * sizeof(sds_t *));
                    if (args == NULL)
                    {
                        continue;
                    }
                    args[argc++] = &xadd;
                    args[argc++] = (sds_t *)key;
                    args[argc++] = &idarg;
                    for (int j = 0; j < e->num_fields * 2; j++)
                    {
                        args[argc++] = e->fields[j];
                    }
                    aof_buf_cmd(buf, argc, args);
                    free(args);
                }
            }
            if (expire != 0)
            {
                char ebuf[32];
                int en = snprintf(ebuf, sizeof(ebuf), "%llu", (unsigned long long)expire);
                sds_t pexp = {9, 10, "PEXPIREAT"};
                sds_t earg = {(size_t)en, (size_t)en + 1, ebuf};
                sds_t *eargs[3] = {&pexp, (sds_t *)key, &earg};
                aof_buf_cmd(buf, 3, eargs);
            }
        }
        dict_iter_release(&it);
    }
    if (s->aof != NULL)
    {
        fflush(s->aof);
        fclose(s->aof);
        s->aof = NULL;
    }
    int rc = write_file_atomic(s->aof_path, buf->buf, buf->len);
    sds_free(buf);
    if (rc != 0)
    {
        fprintf(stderr, "AOF 重写写入失败: %s\n", s->aof_path);
    }
    s->aof_selected_db = -1;
    s->aof_fsync_dirty = 0;
    cache_persist_aof_open(s);
    return rc;
}