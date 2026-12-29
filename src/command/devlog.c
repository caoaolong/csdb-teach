#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#include <direct.h>
#include <process.h>
#define DEV_MKDIR(p) _mkdir(p)
#define DEV_GETPID() _getpid()
#define DEV_SEP '\\'
#else
#include <unistd.h>
#define DEV_MKDIR(p) mkdir((p), 0777)
#define DEV_GETPID() getpid()
#define DEV_SEP '/'
#endif

#include "catalog.h"
#include "devlog.h"
#include "engine.h"
#include "page.h"
#include "pager.h"
#include "record.h"
#include "redo.h"
#include "rowview.h"
#include "schema.h"
#include "stmt.h"

static int path_is_file_local(const char *path)
{
    struct stat st;
    if (path == NULL || stat(path, &st) != 0)
    {
        return 0;
    }
#ifdef _WIN32
    return (st.st_mode & _S_IFREG) != 0;
#else
    return S_ISREG(st.st_mode) != 0;
#endif
}

static int copy_file_local(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    if (in == NULL)
    {
        return -1;
    }
    FILE *out = fopen(dst, "wb");
    if (out == NULL)
    {
        fclose(in);
        return -1;
    }
    unsigned char buf[65536];
    size_t n;
    int rc = 0;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
    {
        if (fwrite(buf, 1, n, out) != n)
        {
            rc = -1;
            break;
        }
    }
    if (ferror(in))
    {
        rc = -1;
    }
    if (fclose(in) != 0)
    {
        rc = -1;
    }
    if (fclose(out) != 0)
    {
        rc = -1;
    }
    if (rc != 0)
    {
        remove(dst);
    }
    return rc;
}

static void join_path(char *out, size_t cap, const char *a, const char *b)
{
    if (a == NULL || a[0] == '\0')
    {
        snprintf(out, cap, "%s", b != NULL ? b : "");
        return;
    }
    size_t n = strlen(a);
    if (n > 0 && (a[n - 1] == '/' || a[n - 1] == '\\'))
    {
        snprintf(out, cap, "%s%s", a, b != NULL ? b : "");
    }
    else
    {
        snprintf(out, cap, "%s%c%s", a, DEV_SEP, b != NULL ? b : "");
    }
}

static void now_iso(char *out, size_t cap)
{
    time_t t = time(NULL);
    struct tm *tmv = localtime(&t);
    if (tmv == NULL)
    {
        snprintf(out, cap, "1970-01-01T00:00:00");
        return;
    }
    strftime(out, cap, "%Y-%m-%dT%H:%M:%S", tmv);
}

static void json_string(FILE *fp, const char *s)
{
    fputc('"', fp);
    if (s != NULL)
    {
        for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++)
        {
            unsigned char c = *p;
            switch (c)
            {
            case '"': fputs("\\\"", fp); break;
            case '\\': fputs("\\\\", fp); break;
            case '\n': fputs("\\n", fp); break;
            case '\r': fputs("\\r", fp); break;
            case '\t': fputs("\\t", fp); break;
            case '\b': fputs("\\b", fp); break;
            case '\f': fputs("\\f", fp); break;
            default:
                if (c < 0x20)
                {
                    fprintf(fp, "\\u%04x", (unsigned)c);
                }
                else
                {
                    fputc((int)c, fp);
                }
                break;
            }
        }
    }
    fputc('"', fp);
}

static void sql_ident(FILE *fp, const char *name)
{
    fputc('`', fp);
    for (const char *p = name != NULL ? name : ""; *p != '\0'; p++)
    {
        if (*p == '`')
        {
            fputs("``", fp);
        }
        else
        {
            fputc(*p, fp);
        }
    }
    fputc('`', fp);
}

static void sql_literal(FILE *fp, const char *s)
{
    fputc('\'', fp);
    for (const unsigned char *p = (const unsigned char *)(s != NULL ? s : ""); *p != '\0'; p++)
    {
        switch (*p)
        {
        case '\'': fputs("''", fp); break;
        case '\\': fputs("\\\\", fp); break;
        case '\n': fputs("\\n", fp); break;
        case '\r': fputs("\\r", fp); break;
        case '\t': fputs("\\t", fp); break;
        case '\b': fputs("\\b", fp); break;
        case 26: fputs("\\Z", fp); break;
        default: fputc((int)*p, fp); break;
        }
    }
    fputc('\'', fp);
}

static int looks_numeric(const char *s)
{
    if (s == NULL || s[0] == '\0')
    {
        return 0;
    }
    int digits = 0;
    int dot = 0;
    for (const char *p = s; *p != '\0'; p++)
    {
        if (isdigit((unsigned char)*p))
        {
            digits++;
        }
        else if ((*p == '+' || *p == '-') && p == s)
        {
            continue;
        }
        else if (*p == '.' && !dot)
        {
            dot = 1;
        }
        else
        {
            return 0;
        }
    }
    return digits > 0;
}

static int str_ieq(const char *a, const char *b)
{
    if (a == NULL || b == NULL)
    {
        return 0;
    }
    while (*a != '\0' && *b != '\0')
    {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
        {
            return 0;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static int is_sql_func_default(const char *s)
{
    return str_ieq(s, "current_timestamp") ||
           str_ieq(s, "current_date") ||
           str_ieq(s, "current_time");
}

static void write_column_ddl(FILE *fp, const gcol_def_t *c)
{
    fputs("  ", fp);
    sql_ident(fp, c->name);
    fputc(' ', fp);
    if ((c->flags & GCOL_FLAG_TRUNCATE) && c->type == GCOL_VARCHAR)
    {
        if (c->arg1 >= 2048)
        {
            fputs("longtext", fp);
        }
        else if (c->arg1 >= 1024)
        {
            fputs("mediumtext", fp);
        }
        else
        {
            fputs("text", fp);
        }
    }
    else
    {
        char tn[64];
        schema_type_name(c, tn, sizeof(tn));
        fputs(tn, fp);
    }
    if (c->not_null)
    {
        fputs(" NOT NULL", fp);
    }
    if (c->flags & GCOL_FLAG_AUTO_INC)
    {
        fputs(" AUTO_INCREMENT", fp);
    }
    if (c->has_default)
    {
        fputs(" DEFAULT ", fp);
        if ((GCOL_IS_INT(c->type) || c->type == GCOL_DECIMAL) && looks_numeric(c->dflt))
        {
            fputs(c->dflt, fp);
        }
        else if (is_sql_func_default(c->dflt))
        {
            fputs(c->dflt, fp);
        }
        else
        {
            sql_literal(fp, c->dflt);
        }
    }
}

static int write_create_schema(FILE *fp, const char *table, const table_schema_t *s)
{
    fprintf(fp, "CREATE TABLE ");
    sql_ident(fp, table);
    fputs(" (\n", fp);
    int pk = schema_pk_col(s);
    for (int i = 0; i < (int)s->ncols; i++)
    {
        write_column_ddl(fp, &s->cols[i]);
        if (i + 1 < (int)s->ncols || pk >= 0)
        {
            fputc(',', fp);
        }
        fputc('\n', fp);
    }
    if (pk >= 0)
    {
        fprintf(fp, "  PRIMARY KEY (");
        sql_ident(fp, s->cols[pk].name);
        fprintf(fp, ")\n");
    }
    fputs(");\n", fp);
    return ferror(fp) ? -1 : 0;
}

static int write_insert_row(FILE *fp, const row_desc_t *d, const char *table,
                            const unsigned char *row)
{
    fputs("INSERT INTO ", fp);
    sql_ident(fp, table);
    fputs(" (", fp);
    for (int i = 0; i < d->ncols; i++)
    {
        if (i > 0)
        {
            fputc(',', fp);
        }
        sql_ident(fp, d->cols[i].name);
    }
    fputs(") VALUES (", fp);
    char text[PAGE_BODY_SIZE + 64];
    for (int i = 0; i < d->ncols; i++)
    {
        if (i > 0)
        {
            fputc(',', fp);
        }
        if (row_view_is_null(d, row, i))
        {
            fputs("NULL", fp);
            continue;
        }
        if (d->cols[i].kind == ROW_COL_INT)
        {
            int64_t v = 0;
            if (row_view_get_int(d, row, i, &v) != 0)
            {
                return -1;
            }
            fprintf(fp, "%lld", (long long)v);
        }
        else if (d->cols[i].kind == ROW_COL_DECIMAL)
        {
            if (row_view_get_text(d, row, i, text, sizeof(text)) != 0)
            {
                return -1;
            }
            fputs(text, fp);
        }
        else
        {
            if (row_view_get_text(d, row, i, text, sizeof(text)) != 0)
            {
                return -1;
            }
            sql_literal(fp, text);
        }
    }
    fputs(");\n", fp);
    return ferror(fp) ? -1 : 0;
}

static int write_table_rows(FILE *fp, pager_t *pg, const db_header_t *hdr,
                            const row_desc_t *d, const char *table)
{
    uint32_t page = hdr->data_first;
    uint32_t rpp = db_rows_per_page(hdr->row_size);
    uint32_t guard = 0;
    while (page != 0)
    {
        if (++guard > 100000u)
        {
            return -1;
        }
        unsigned char *p = NULL;
        if (pg->get(pg, page, &p) != 0)
        {
            return -1;
        }
        const page_hdr_t *h = page_hdr_c(p);
        if (h->page_type != PT_DATA)
        {
            return -1;
        }
        uint32_t n = h->n_slots;
        if (n > rpp)
        {
            return -1;
        }
        for (uint32_t i = 0; i < n; i++)
        {
            const unsigned char *row = p + PAGE_BODY_OFF + (size_t)i * hdr->row_size;
            if (!row_view_alive(d, row))
            {
                continue;
            }
            if (write_insert_row(fp, d, table, row) != 0)
            {
                return -1;
            }
        }
        page = h->next_page;
    }
    return 0;
}

static uint64_t next_seq(devlog_ctx_t *self)
{
    pthread_mutex_t *mu = (pthread_mutex_t *)self->mu;
    pthread_mutex_lock(mu);
    uint64_t v = ++self->seq;
    pthread_mutex_unlock(mu);
    return v;
}

static int make_backup_path(devlog_ctx_t *self, const char *suffix, char *out, size_t cap)
{
    uint64_t seq = next_seq(self);
    char fn[512];
    snprintf(fn, sizeof(fn), "%s-%06llu-%s", self->run_id, (unsigned long long)seq, suffix);
    char full[1200];
    join_path(full, sizeof(full), self->backup_dir, fn);
    if (strlen(full) + 1 > cap)
    {
        return -1;
    }
    snprintf(out, cap, "%s", full);
    return 0;
}

static int backup_table_impl(devlog_ctx_t *self, const char *db_path, const char *db_name,
                             const char *table, const char *reason,
                             char *backup_out, size_t backup_cap)
{
    (void)db_name;
    if (self == NULL || !self->initialized || self->mode != DEVLOG_MODE_DEV ||
        db_path == NULL || table == NULL || table[0] == '\0')
    {
        return 1;
    }
    pager_t *pg = pager_open(db_path, 0);
    if (pg == NULL)
    {
        return 1;
    }
    db_lib_t lib;
    db_table_t tbl;
    if (db_lib_load(pg, &lib) != 0 || db_table_lookup(pg, &lib, table, &tbl) != 0)
    {
        pg->close(pg);
        return 1;
    }
    row_desc_t rd;
    if (row_desc_load(pg, &tbl.hdr, &rd) != 0)
    {
        pg->close(pg);
        return -1;
    }
    table_schema_t sch;
    int is_schema = (tbl.hdr.version == DB_TABLE_VERSION_SCHEMA);
    if (is_schema && schema_load(pg, tbl.hdr.meta_page, &sch) != 0)
    {
        pg->close(pg);
        return -1;
    }

    char suffix[512];
    snprintf(suffix, sizeof(suffix), "%s-%s.sql", reason != NULL ? reason : "backup", table);
    char path[1200];
    if (make_backup_path(self, suffix, path, sizeof(path)) != 0)
    {
        pg->close(pg);
        return -1;
    }
    FILE *fp = fopen(path, "wb");
    if (fp == NULL)
    {
        pg->close(pg);
        return -1;
    }
    char ts[32];
    now_iso(ts, sizeof(ts));
    fprintf(fp, "-- csdbm dev mode backup\n");
    fprintf(fp, "-- time: %s\n", ts);
    fprintf(fp, "-- db: %s  table: %s  reason: %s\n",
            db_name != NULL ? db_name : "", table, reason != NULL ? reason : "");
    fprintf(fp, "-- restore: run this SQL in target database to restore table snapshot\n");
    fputs("DROP TABLE IF EXISTS ", fp);
    sql_ident(fp, table);
    fputs(";\n", fp);
    int rc = 0;
    if (is_schema)
    {
        rc = write_create_schema(fp, table, &sch);
    }
    else
    {
        fprintf(fp, "CREATE TABLE ");
        sql_ident(fp, table);
        fputs(";\n", fp);
        rc = ferror(fp) ? -1 : 0;
    }
    if (rc == 0)
    {
        rc = write_table_rows(fp, pg, &tbl.hdr, &rd, table);
    }
    if (fflush(fp) != 0 || file_fsync(fp) != 0)
    {
        rc = -1;
    }
    if (fclose(fp) != 0)
    {
        rc = -1;
    }
    pg->close(pg);
    if (rc != 0)
    {
        remove(path);
        return -1;
    }
    if (backup_out != NULL && backup_cap > 0)
    {
        snprintf(backup_out, backup_cap, "%s", path);
    }
    return 0;
}

static int backup_database_impl(devlog_ctx_t *self, const char *db_path, const char *db_name,
                                const char *reason, char *backup_out, size_t backup_cap)
{
    if (self == NULL || !self->initialized || self->mode != DEVLOG_MODE_DEV ||
        db_path == NULL || !path_is_file_local(db_path))
    {
        return 1;
    }
    /* 先把脏页刷回数据文件并封口 redo，避免复制到尚未落盘的旧 .csdb */
    if (redo_checkpoint(db_path) != 0)
    {
        return -1;
    }
    char suffix[512];
    snprintf(suffix, sizeof(suffix), "%s-%s.csdb",
             reason != NULL ? reason : "backup", db_name != NULL ? db_name : "db");
    char path[1200];
    if (make_backup_path(self, suffix, path, sizeof(path)) != 0)
    {
        return -1;
    }
    if (copy_file_local(db_path, path) != 0)
    {
        return -1;
    }
    if (backup_out != NULL && backup_cap > 0)
    {
        snprintf(backup_out, backup_cap, "%s", path);
    }
    return 0;
}

static void record_impl(devlog_ctx_t *self, const char *db_name, const char *sql,
                        const char *stmt_name, int ok, const char *error,
                        double elapsed_ms, const char *backup, const char *rollback_hint)
{
    if (self == NULL || !self->initialized || self->mode != DEVLOG_MODE_DEV ||
        self->summary == NULL)
    {
        return;
    }
    pthread_mutex_t *mu = (pthread_mutex_t *)self->mu;
    pthread_mutex_lock(mu);
    self->seq++;
    uint64_t seq = self->seq;
    char ts[32];
    now_iso(ts, sizeof(ts));
    FILE *fp = (FILE *)self->summary;
    fputs("{\"seq\":", fp);
    fprintf(fp, "%llu", (unsigned long long)seq);
    fputs(",\"time\":", fp);
    json_string(fp, ts);
    fputs(",\"run\":", fp);
    json_string(fp, self->run_id);
    fputs(",\"db\":", fp);
    json_string(fp, db_name != NULL ? db_name : "");
    fputs(",\"type\":", fp);
    json_string(fp, stmt_name != NULL ? stmt_name : "");
    fputs(",\"ok\":", fp);
    fputs(ok ? "true" : "false", fp);
    fprintf(fp, ",\"elapsed_ms\":%.3f", elapsed_ms);
    fputs(",\"sql\":", fp);
    json_string(fp, sql != NULL ? sql : "");
    fputs(",\"backup\":", fp);
    json_string(fp, backup != NULL ? backup : "");
    fputs(",\"rollback\":", fp);
    json_string(fp, rollback_hint != NULL ? rollback_hint : "");
    fputs(",\"error\":", fp);
    json_string(fp, error != NULL ? error : "");
    fputs("}\n", fp);
    fflush(fp);
    pthread_mutex_unlock(mu);
}

static int init_impl(devlog_ctx_t *self, const char *target, int is_dir)
{
    if (self == NULL || target == NULL || target[0] == '\0')
    {
        return 1;
    }
    if (self->initialized)
    {
        return 0;
    }
    devlog_module_init();
    snprintf(self->target, sizeof(self->target), "%s", target);
    size_t tl = strlen(self->target);
    while (tl > 1 && (self->target[tl - 1] == '/' || self->target[tl - 1] == '\\'))
    {
        self->target[--tl] = '\0';
    }
    size_t n = strlen(self->target);
    if (n > 5 && strcmp(self->target + n - 5, ".csdb") == 0)
    {
        snprintf(self->root, sizeof(self->root), "%s-dev", self->target);
    }
    else
    {
        snprintf(self->root, sizeof(self->root), "%s.csdb-dev", self->target);
    }
    if (DEV_MKDIR(self->root) != 0 && errno != EEXIST)
    {
        fprintf(stderr, "开发模式：无法创建目录 %s: %s\n", self->root, strerror(errno));
        return 1;
    }
    join_path(self->backup_dir, sizeof(self->backup_dir), self->root, "backups");
    if (DEV_MKDIR(self->backup_dir) != 0 && errno != EEXIST)
    {
        fprintf(stderr, "开发模式：无法创建备份目录 %s: %s\n", self->backup_dir, strerror(errno));
        return 1;
    }
    char base_root[1200];
    join_path(base_root, sizeof(base_root), self->root, "baseline");
    if (DEV_MKDIR(base_root) != 0 && errno != EEXIST)
    {
        fprintf(stderr, "开发模式：无法创建基线目录 %s: %s\n", base_root, strerror(errno));
        return 1;
    }

    char ts[32];
    now_iso(ts, sizeof(ts));
    char runbuf[64];
    snprintf(runbuf, sizeof(runbuf), "%s-%d", ts, (int)DEV_GETPID());
    for (int i = 0; i < 64; i++)
    {
        for (char *p = runbuf; *p != '\0'; p++)
        {
            if (*p == ':' || *p == ' ' || *p == '/' || *p == '\\')
            {
                *p = '-';
            }
        }
        if (i > 0)
        {
            snprintf(self->run_id, sizeof(self->run_id), "%s-%d", runbuf, i);
        }
        else
        {
            snprintf(self->run_id, sizeof(self->run_id), "%s", runbuf);
        }
        join_path(self->baseline_dir, sizeof(self->baseline_dir), base_root, self->run_id);
        if (DEV_MKDIR(self->baseline_dir) == 0)
        {
            break;
        }
        if (errno != EEXIST)
        {
            fprintf(stderr, "开发模式：无法创建基线快照目录 %s: %s\n",
                    self->baseline_dir, strerror(errno));
            return 1;
        }
    }

    /* 启动时保存数据文件基线，保证任意后续改动都可整体回滚 */
    if (is_dir)
    {
        DIR *dp = opendir(self->target);
        if (dp == NULL)
        {
            fprintf(stderr, "开发模式：无法读取数据目录 %s\n", self->target);
            return 1;
        }
        struct dirent *ent;
        while ((ent = readdir(dp)) != NULL)
        {
            const char *fn = ent->d_name;
            size_t fl = strlen(fn);
            if (fl <= 5 || strcmp(fn + fl - 5, ".csdb") != 0)
            {
                continue;
            }
            char src[1200];
            char dst[1200];
            join_path(src, sizeof(src), self->target, fn);
            join_path(dst, sizeof(dst), self->baseline_dir, fn);
            if (path_is_file_local(src) && copy_file_local(src, dst) != 0)
            {
                closedir(dp);
                fprintf(stderr, "开发模式：保存基线失败 %s -> %s\n", src, dst);
                return 1;
            }
        }
        closedir(dp);
    }
    else if (path_is_file_local(self->target))
    {
        const char *fn = strrchr(self->target, '/');
        const char *fn2 = strrchr(self->target, '\\');
        if (fn2 != NULL && (fn == NULL || fn2 > fn))
        {
            fn = fn2;
        }
        fn = (fn != NULL) ? fn + 1 : self->target;
        char dst[1200];
        join_path(dst, sizeof(dst), self->baseline_dir, fn);
        if (copy_file_local(self->target, dst) != 0)
        {
            fprintf(stderr, "开发模式：保存基线失败 %s -> %s\n", self->target, dst);
            return 1;
        }
    }

    join_path(self->summary_path, sizeof(self->summary_path), self->root, "changes.log");
    FILE *fp = fopen(self->summary_path, "ab");
    if (fp == NULL)
    {
        fprintf(stderr, "开发模式：无法打开改动摘要 %s: %s\n",
                self->summary_path, strerror(errno));
        return 1;
    }
    self->summary = fp;
    self->initialized = 1;

    char iso[32];
    now_iso(iso, sizeof(iso));
    fputs("{\"event\":\"run_start\",\"time\":", fp);
    json_string(fp, iso);
    fputs(",\"run\":", fp);
    json_string(fp, self->run_id);
    fputs(",\"target\":", fp);
    json_string(fp, self->target);
    fputs(",\"baseline\":", fp);
    json_string(fp, self->baseline_dir);
    fputs("}\n", fp);
    fflush(fp);

    fprintf(stderr, "开发模式已启用：改动摘要 %s，备份目录 %s，基线快照 %s\n",
            self->summary_path, self->backup_dir, self->baseline_dir);
    return 0;
}

static void close_impl(devlog_ctx_t *self)
{
    if (self == NULL)
    {
        return;
    }
    if (self->summary != NULL)
    {
        fclose((FILE *)self->summary);
        self->summary = NULL;
    }
    if (self->mu != NULL)
    {
        pthread_mutex_destroy((pthread_mutex_t *)self->mu);
        free(self->mu);
        self->mu = NULL;
    }
    self->initialized = 0;
}

static int set_mode_string_impl(devlog_ctx_t *self, const char *mode)
{
    int m = devlog_mode_from_string(mode);
    if (m < 0)
    {
        return -1;
    }
    if (self != NULL)
    {
        self->mode = m;
    }
    return 0;
}

static pthread_mutex_t *devlog_mutex(void)
{
    if (g_devlog.mu == NULL)
    {
        pthread_mutex_t *mu = (pthread_mutex_t *)malloc(sizeof(pthread_mutex_t));
        if (mu != NULL)
        {
            pthread_mutex_init(mu, NULL);
            g_devlog.mu = mu;
        }
    }
    return (pthread_mutex_t *)g_devlog.mu;
}

static int init_bridge(devlog_ctx_t *self, const char *target, int is_dir)
{
    if (self->mu == NULL)
    {
        self->mu = devlog_mutex();
    }
    if (self->mu == NULL)
    {
        return 1;
    }
    return init_impl(self, target, is_dir);
}

devlog_ctx_t g_devlog = {
    .mode = DEVLOG_MODE_PROD,
    .initialized = 0,
    .init = init_bridge,
    .close = close_impl,
    .set_mode_string = set_mode_string_impl,
    .backup_table = backup_table_impl,
    .backup_database = backup_database_impl,
    .record = record_impl,
};

void devlog_module_init(void)
{
    static int inited = 0;
    if (!inited)
    {
        inited = 1;
        if (g_devlog.mu == NULL)
        {
            g_devlog.mu = devlog_mutex();
        }
    }
}

int devlog_mode_from_string(const char *s)
{
    if (s == NULL)
    {
        return -1;
    }
    if (str_ieq(s, "dev"))
    {
        return DEVLOG_MODE_DEV;
    }
    if (str_ieq(s, "prod"))
    {
        return DEVLOG_MODE_PROD;
    }
    return -1;
}

void devlog_set_mode(int mode)
{
    devlog_module_init();
    g_devlog.mode = (mode == DEVLOG_MODE_DEV) ? DEVLOG_MODE_DEV : DEVLOG_MODE_PROD;
}

int devlog_is_dev(void)
{
    return g_devlog.mode == DEVLOG_MODE_DEV;
}

int devlog_init(const char *target, int is_dir)
{
    devlog_module_init();
    return g_devlog.init(&g_devlog, target, is_dir);
}

void devlog_close(void)
{
    g_devlog.close(&g_devlog);
}

void devlog_record(const char *db_name, const char *sql, const char *stmt_name,
                   int ok, const char *error, double elapsed_ms,
                   const char *backup, const char *rollback_hint)
{
    g_devlog.record(&g_devlog, db_name, sql, stmt_name, ok, error, elapsed_ms,
                    backup, rollback_hint);
}

int devlog_backup_table(const char *db_path, const char *db_name, const char *table,
                        const char *reason, char *backup_out, size_t backup_cap)
{
    return g_devlog.backup_table(&g_devlog, db_path, db_name, table, reason,
                                 backup_out, backup_cap);
}

int devlog_backup_database(const char *db_path, const char *db_name,
                           const char *reason, char *backup_out, size_t backup_cap)
{
    return g_devlog.backup_database(&g_devlog, db_path, db_name, reason,
                                    backup_out, backup_cap);
}

int devlog_stmt_is_query(int stmt_type)
{
    switch ((stmt_type_t)stmt_type)
    {
    case STMT_QUERY:
    case STMT_SHOW_DATABASES:
    case STMT_SHOW_TABLES:
    case STMT_SHOW_LOCKS:
    case STMT_DESCRIBE:
        return 1;
    default:
        return 0;
    }
}

const char *devlog_stmt_name(int stmt_type)
{
    switch ((stmt_type_t)stmt_type)
    {
    case STMT_QUERY: return "SELECT";
    case STMT_UPDATE: return "UPDATE";
    case STMT_DELETE: return "DELETE";
    case STMT_INSERT: return "INSERT";
    case STMT_SHOW_DATABASES: return "SHOW_DATABASES";
    case STMT_SHOW_TABLES: return "SHOW_TABLES";
    case STMT_SHOW_LOCKS: return "SHOW_LOCKS";
    case STMT_CREATE_TABLE: return "CREATE_TABLE";
    case STMT_DROP_TABLE: return "DROP_TABLE";
    case STMT_DESCRIBE: return "DESCRIBE";
    case STMT_BEGIN: return "BEGIN";
    case STMT_COMMIT: return "COMMIT";
    case STMT_ROLLBACK: return "ROLLBACK";
    case STMT_SAVEPOINT: return "SAVEPOINT";
    case STMT_ROLLBACK_TO: return "ROLLBACK_TO";
    case STMT_RELEASE_SAVEPOINT: return "RELEASE_SAVEPOINT";
    case STMT_CHECKPOINT: return "CHECKPOINT";
    case STMT_USE: return "USE";
    case STMT_CREATE_DATABASE: return "CREATE_DATABASE";
    case STMT_DROP_DATABASE: return "DROP_DATABASE";
    case STMT_ALTER_TABLE: return "ALTER_TABLE";
    case STMT_CREATE_INDEX: return "CREATE_INDEX";
    case STMT_DROP_INDEX: return "DROP_INDEX";
    default: return "UNKNOWN";
    }
}