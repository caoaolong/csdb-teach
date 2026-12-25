#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "catalog.h"
#include "page.h"
#include "pager.h"
#include "record.h"
#include "schema.h"

static int name_eq(const char *a, const char *b)
{
    if (a == NULL || b == NULL)
    {
        return 0;
    }
    /* MySQL 在 Windows 等默认部署中对表名大小写不敏感；目录槽为定长零填充。 */
    for (size_t i = 0; i < DB_TABLE_NAME_LEN; i++)
    {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb)
        {
            return 0;
        }
        if (ca == 0)
        {
            return 1;
        }
    }
    return 1;
}

int db_table_name_ok(const char *name)
{
    if (name == NULL || name[0] == '\0')
    {
        return 0;
    }
    size_t n = 0;
    for (const char *p = name; *p != '\0'; p++, n++)
    {
        if (n >= DB_TABLE_NAME_LEN)
        {
            return 0;
        }
        int c = (unsigned char)*p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_'))
        {
            return 0;
        }
    }
    return n > 0;
}

int db_lib_load(pager_t *pg, db_lib_t *out)
{
    if (pg->read(pg, (int64_t)PAGE_BODY_OFF, out, sizeof(*out)) != 0)
    {
        return -1;
    }
    if (memcmp(out->magic, DB_MAGIC_V4, 8) != 0 || out->version != 4)
    {
        fprintf(stderr, "不是 CSDB v4 数据文件，请重新 import: ");
        return -1;
    }
    return 0;
}

int db_lib_store(pager_t *pg, const db_lib_t *lib)
{
    return pg->write(pg, (int64_t)PAGE_BODY_OFF, lib, sizeof(*lib));
}

int db_lib_init(pager_t *pg)
{
    db_lib_t lib;
    memset(&lib, 0, sizeof(lib));
    memcpy(lib.magic, DB_MAGIC_V4, 8);
    lib.version = 4;
    lib.row_size = (uint32_t)sizeof(student_t);
    lib.table_count = 0;
    lib.catalog_page = 0;
    lib.free_page_head = 0;
    if (pg->init_page(pg, 0, PT_META, 0) != 0)
    {
        return -1;
    }
    return db_lib_store(pg, &lib);
}

/* 目录页第 i 个槽 */
static db_catalog_slot_t *cat_slot(unsigned char *page, int i)
{
    return (db_catalog_slot_t *)(void *)(page + PAGE_BODY_OFF +
                                         (size_t)i * sizeof(db_catalog_slot_t));
}

#define CAT_CAP ((int)(PAGE_BODY_SIZE / sizeof(db_catalog_slot_t)))

int db_table_lookup(pager_t *pg, db_lib_t *lib, const char *name, db_table_t *out)
{
    if (lib->catalog_page == 0)
    {
        return 1;
    }
    unsigned char *p = NULL;
    if (pg->get(pg, lib->catalog_page, &p) != 0)
    {
        return -1;
    }
    page_hdr_t *h = page_hdr(p);
    if (h->page_no != lib->catalog_page || h->page_type != PT_META)
    {
        fprintf(stderr, "表目录页损坏\n");
        return -1;
    }
    int n = (int)h->n_slots;
    if (n < 0 || n > CAT_CAP)
    {
        return -1;
    }
    for (int i = 0; i < n; i++)
    {
        db_catalog_slot_t *s = cat_slot(p, i);
        if (s->meta_page != 0 && name_eq(s->name, name))
        {
            db_table_t t;
            memset(&t, 0, sizeof(t));
            t.hdr.meta_page = s->meta_page;
            snprintf(t.name, sizeof(t.name), "%.31s", s->name);
            if (db_table_load(pg, &t, out) != 0)
            {
                return -1;
            }
            return 0;
        }
    }
    return 1;
}

int db_table_list(pager_t *pg, db_lib_t *lib, char names[][DB_TABLE_NAME_LEN], int max)
{
    if (lib->catalog_page == 0)
    {
        return 0;
    }
    unsigned char *p = NULL;
    if (pg->get(pg, lib->catalog_page, &p) != 0)
    {
        return -1;
    }
    page_hdr_t *h = page_hdr(p);
    if (h->page_no != lib->catalog_page || h->page_type != PT_META)
    {
        return -1;
    }
    int n = (int)h->n_slots;
    if (n < 0 || n > CAT_CAP)
    {
        return -1;
    }
    int out = 0;
    for (int i = 0; i < n && out < max; i++)
    {
        db_catalog_slot_t *s = cat_slot(p, i);
        if (s->meta_page != 0)
        {
            snprintf(names[out], DB_TABLE_NAME_LEN, "%.31s", s->name);
            out++;
        }
    }
    return out;
}

int db_table_rename(pager_t *pg, db_lib_t *lib, const char *old_name, const char *new_name)
{
    if (!db_table_name_ok(new_name))
    {
        return -1;
    }
    db_table_t exist;
    if (db_table_lookup(pg, lib, new_name, &exist) == 0)
    {
        return 1;
    }
    db_table_t tbl;
    int rc = db_table_lookup(pg, lib, old_name, &tbl);
    if (rc == 1)
    {
        return 1;
    }
    if (rc != 0 || lib->catalog_page == 0)
    {
        return -1;
    }
    unsigned char *p = NULL;
    if (pg->get(pg, lib->catalog_page, &p) != 0)
    {
        return -1;
    }
    page_hdr_t *h = page_hdr(p);
    int n = (int)h->n_slots;
    if (n < 0 || n > CAT_CAP)
    {
        return -1;
    }
    for (int i = 0; i < n; i++)
    {
        db_catalog_slot_t *s = cat_slot(p, i);
        if (s->meta_page != 0 && name_eq(s->name, old_name))
        {
            if (pg->lock_x(pg, lib->catalog_page) != 0)
            {
                return -1;
            }
            memset(s->name, 0, sizeof(s->name));
            snprintf(s->name, sizeof(s->name), "%.31s", new_name);
            if (pg->mark_dirty(pg, lib->catalog_page) != 0)
            {
                return -1;
            }
            memset(tbl.name, 0, sizeof(tbl.name));
            snprintf(tbl.name, sizeof(tbl.name), "%.31s", new_name);
            if (db_table_store(pg, &tbl) != 0)
            {
                return -1;
            }
            return 0;
        }
    }
    return 1;
}

/* 取或建目录页（1 页），追加槽位 */
static int catalog_slot_new(pager_t *pg, db_lib_t *lib, const char *name,
                            uint32_t meta_page)
{
    unsigned char *p = NULL;
    if (lib->catalog_page == 0)
    {
        uint32_t page = 0;
        if (pg->grow(pg, &page) != 0)
        {
            return -1;
        }
        if (pg->init_page(pg, page, PT_META, 0) != 0)
        {
            return -1;
        }
        lib->catalog_page = page;
        if (db_lib_store(pg, lib) != 0)
        {
            return -1;
        }
    }
    if (pg->get(pg, lib->catalog_page, &p) != 0)
    {
        return -1;
    }
    page_hdr_t *h = page_hdr(p);
    int n = (int)h->n_slots;
    if (n < 0 || n > CAT_CAP)
    {
        return -1;
    }
    int slot_i = -1;
    for (int i = 0; i < n; i++)
    {
        if (cat_slot(p, i)->meta_page == 0)
        {
            slot_i = i;
            break;
        }
    }
    if (slot_i < 0)
    {
        if (n >= CAT_CAP)
        {
            fprintf(stderr, "表数量已达上限 %d\n", CAT_CAP);
            return -1;
        }
        slot_i = n;
    }
    db_catalog_slot_t *s = cat_slot(p, slot_i);
    if (pg->lock_x(pg, lib->catalog_page) != 0)
    {
        return -1;
    }
    memset(s, 0, sizeof(*s));
    snprintf(s->name, sizeof(s->name), "%.31s", name);
    s->meta_page = meta_page;
    if (slot_i == n)
    {
        h->n_slots = (uint16_t)(n + 1);
    }
    return pg->mark_dirty(pg, lib->catalog_page);
}

int db_table_create(pager_t *pg, db_lib_t *lib, const char *name, db_table_t *out)
{
    if (!db_table_name_ok(name))
    {
        fprintf(stderr, "表名非法: %s（字母数字下划线，1..31 字符）\n", name ? name : "");
        return -1;
    }
    if (lib->table_count >= DB_TABLE_MAX)
    {
        fprintf(stderr, "表数量已达上限 %d\n", DB_TABLE_MAX);
        return -1;
    }
    db_table_t exist;
    int rc = db_table_lookup(pg, lib, name, &exist);
    if (rc == 0)
    {
        return 1;
    }
    if (rc < 0)
    {
        return -1;
    }
    uint32_t meta = 0;
    if (pg->grow(pg, &meta) != 0 || pg->init_page(pg, meta, PT_META, 0) != 0)
    {
        return -1;
    }
    db_table_t t;
    memset(&t, 0, sizeof(t));
    snprintf(t.name, sizeof(t.name), "%.31s", name);
    t.hdr.meta_page = meta;
    memcpy(t.hdr.magic, TBL_MAGIC, DB_MAGIC_LEN);
    t.hdr.version = DB_TABLE_VERSION;
    t.hdr.row_size = (uint32_t)sizeof(student_t);
    if (db_table_store(pg, &t) != 0)
    {
        return -1;
    }
    if (catalog_slot_new(pg, lib, name, meta) != 0)
    {
        return -1;
    }
    lib->table_count++;
    if (db_lib_store(pg, lib) != 0)
    {
        return -1;
    }
    *out = t;
    return 0;
}

int db_table_create_schema(pager_t *pg, db_lib_t *lib, const char *name,
                           const table_schema_t *schema, db_table_t *out)
{
    if (!db_table_name_ok(name))
    {
        fprintf(stderr, "表名非法: %s（字母数字下划线，1..31 字符）\n", name ? name : "");
        return -1;
    }
    if (schema == NULL || schema->magic != TABLE_SCHEMA_MAGIC || schema->ncols == 0 ||
        schema->row_size < 16 || schema->row_size > PAGE_BODY_SIZE)
    {
        fprintf(stderr, "表结构定义非法\n");
        return -1;
    }
    if (lib->table_count >= DB_TABLE_MAX)
    {
        fprintf(stderr, "表数量已达上限 %d\n", DB_TABLE_MAX);
        return -1;
    }
    db_table_t exist;
    int rc = db_table_lookup(pg, lib, name, &exist);
    if (rc == 0)
    {
        return 1;
    }
    if (rc < 0)
    {
        return -1;
    }
    uint32_t meta = 0;
    if (pg->grow(pg, &meta) != 0 || pg->init_page(pg, meta, PT_META, 0) != 0)
    {
        return -1;
    }
    db_table_t t;
    memset(&t, 0, sizeof(t));
    snprintf(t.name, sizeof(t.name), "%.31s", name);
    t.hdr.meta_page = meta;
    memcpy(t.hdr.magic, TBL_MAGIC, DB_MAGIC_LEN);
    t.hdr.version = DB_TABLE_VERSION_SCHEMA;
    t.hdr.row_size = schema->row_size;
    if (db_table_store(pg, &t) != 0)
    {
        return -1;
    }
    if (schema_store(pg, meta, schema) != 0)
    {
        return -1;
    }
    if (catalog_slot_new(pg, lib, name, meta) != 0)
    {
        return -1;
    }
    lib->table_count++;
    if (db_lib_store(pg, lib) != 0)
    {
        return -1;
    }
    *out = t;
    return 0;
}

int db_table_load(pager_t *pg, const db_table_t *tbl_in, db_table_t *out)
{
    if (tbl_in->hdr.meta_page == 0)
    {
        return -1;
    }
    if (pg->read(pg, (int64_t)tbl_in->hdr.meta_page * (int64_t)PAGE_SIZE + PAGE_BODY_OFF,
                   out, sizeof(*out)) != 0)
    {
        return -1;
    }
    if (out->hdr.meta_page != tbl_in->hdr.meta_page)
    {
        fprintf(stderr, "表元数据页号不符: 期望 %u，读到 %u\n", tbl_in->hdr.meta_page,
                out->hdr.meta_page);
        return -1;
    }
    return 0;
}

int db_table_store(pager_t *pg, const db_table_t *tbl)
{
    if (tbl->hdr.meta_page == 0)
    {
        return -1;
    }    return pg->write(pg, (int64_t)tbl->hdr.meta_page * (int64_t)PAGE_SIZE + PAGE_BODY_OFF,
                       tbl, sizeof(*tbl));
}

/* 把一页挂进库级空闲页链（不改变 lib 的落盘时机，由调用方统一存） */
static void push_free_page(pager_t *pg, db_lib_t *lib, uint32_t page_no)
{
    if (pg->lock_x(pg, page_no) != 0)
    {
        return;
    }
    unsigned char *p = NULL;
    if (pg->get(pg, page_no, &p) != 0)
    {
        return;
    }
    memset(p, 0, PAGE_SIZE);
    page_hdr_t *h = page_hdr(p);
    h->page_no = page_no;
    h->page_type = PT_FREE;
    h->next_page = lib->free_page_head;
    if (pg->mark_dirty(pg, page_no) == 0)
    {
        lib->free_page_head = page_no;
    }
}

int db_table_drop(pager_t *pg, db_lib_t *lib, const char *name)
{
    if (lib->catalog_page == 0)
    {
        return 1;
    }
    unsigned char *cp = NULL;
    if (pg->get(pg, lib->catalog_page, &cp) != 0)
    {
        return -1;
    }
    page_hdr_t *ch = page_hdr(cp);
    if (ch->page_no != lib->catalog_page || ch->page_type != PT_META)
    {
        return -1;
    }
    int n = (int)ch->n_slots;
    if (n < 0 || n > CAT_CAP)
    {
        return -1;
    }
    int hit = -1;
    uint32_t meta_page = 0;
    char tbl_name[DB_TABLE_NAME_LEN];
    memset(tbl_name, 0, sizeof(tbl_name));
    for (int i = 0; i < n; i++)
    {
        db_catalog_slot_t *s = cat_slot(cp, i);
        if (s->meta_page != 0 && name_eq(s->name, name))
        {
            hit = i;
            meta_page = s->meta_page;
            snprintf(tbl_name, sizeof(tbl_name), "%.31s", s->name);
            break;
        }
    }
    if (hit < 0)
    {
        return 1;
    }

    /* 先读表块拿全部页链，再逐页回收 */
    db_table_t t;
    memset(&t, 0, sizeof(t));
    t.hdr.meta_page = meta_page;
    snprintf(t.name, sizeof(t.name), "%.31s", tbl_name);
    if (db_table_load(pg, &t, &t) != 0)
    {
        return -1;
    }

    /* 数据页链 */
    uint32_t page = t.hdr.data_first;
    uint32_t guard = 0;
    while (page != 0 && guard < 0x100000u)
    {
        unsigned char *p = NULL;
        if (pg->get(pg, page, &p) != 0)
        {
            return -1;
        }
        uint32_t next = page_hdr(p)->next_page;
        push_free_page(pg, lib, page);
        page = next;
        guard++;
    }
    /* 索引树：从根 BFS 收全部页（父页条目即孩子页，覆盖整棵树） */
    if (t.hdr.index_root != 0)
    {
        uint32_t total = pg->get_npage(pg);
        uint32_t *queue = (uint32_t *)malloc(sizeof(uint32_t) * ((size_t)total + 1));
        if (queue == NULL)
        {
            return -1;
        }
        size_t head = 0, tail = 0;
        queue[tail++] = t.hdr.index_root;
        while (head < tail)
        {
            uint32_t cur = queue[head++];
            unsigned char *p = NULL;
            if (pg->get(pg, cur, &p) != 0)
            {
                free(queue);
                return -1;
            }
            page_hdr_t *h = page_hdr(p);
            uint16_t ptype = h->page_type;
            uint32_t cnt = h->n_slots;
            if (ptype == PT_IDX_INNER && cnt <= IDX_REC_CAP)
            {
                idx_rec_t recs[IDX_REC_CAP];
                memcpy(recs, p + PAGE_BODY_OFF, (size_t)cnt * IDX_REC_SIZE);
                for (uint32_t i = 0; i < cnt; i++)
                {
                    if (tail < (size_t)total + 1)
                    {
                        queue[tail++] = recs[i].page;
                    }
                }
            }
            push_free_page(pg, lib, cur);
        }
        free(queue);
    }
    /* 表元数据页 */
    push_free_page(pg, lib, meta_page);

    /* 目录槽清空（保持槽数不变，后续建表可复用） */
    if (pg->lock_x(pg, lib->catalog_page) != 0)
    {
        return -1;
    }
    if (pg->get(pg, lib->catalog_page, &cp) != 0)
    {
        return -1;
    }
    db_catalog_slot_t *s = cat_slot(cp, hit);
    memset(s, 0, sizeof(*s));
    if (pg->mark_dirty(pg, lib->catalog_page) != 0)
    {
        return -1;
    }
    if (lib->table_count > 0)
    {
        lib->table_count--;
    }
    return db_lib_store(pg, lib);
}
