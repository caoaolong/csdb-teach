#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "catalog.h"
#include "page.h"
#include "pager.h"
#include "record.h"
#include "schema.h"
#include "vrow.h"

static int name_eq(const char *a, const char *b)
{
    return strncmp(a, b, DB_TABLE_NAME_LEN) == 0;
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
    if (h->n_slots >= (uint16_t)CAT_CAP)
    {
        fprintf(stderr, "表数量已达上限 %d\n", CAT_CAP);
        return -1;
    }
    db_catalog_slot_t *s = cat_slot(p, (int)h->n_slots);
    if (pg->lock_x(pg, lib->catalog_page) != 0)
    {
        return -1;
    }
    memset(s, 0, sizeof(*s));
    snprintf(s->name, sizeof(s->name), "%.31s", name);
    s->meta_page = meta_page;
    h->n_slots = (uint16_t)(h->n_slots + 1);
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
    if (schema == NULL || schema->magic != TABLE_SCHEMA_MAGIC || schema->version != 2 ||
        schema->ncols == 0 || schema->ncols > GEN_MAX_COLS || schema->nkeys > GEN_MAX_KEYS ||
        (schema->row_size != 0 &&
         (schema->row_size < 16 || schema->row_size > PAGE_BODY_SIZE)))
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

    /* 数据页链：变长表还要先回收每行大列的溢出页链 */
    int varlen_drop = (t.hdr.version == DB_TABLE_VERSION_SCHEMA && t.hdr.row_size == 0);
    table_schema_t dsch;
    memset(&dsch, 0, sizeof(dsch));
    if (varlen_drop && schema_load(pg, t.hdr.meta_page, &dsch) != 0)
    {
        return -1;
    }
    uint32_t page = t.hdr.data_first;
    uint32_t guard = 0;
    while (page != 0 && guard < 0x100000u)
    {
        unsigned char *p = NULL;
        if (pg->get(pg, page, &p) != 0)
        {
            return -1;
        }
        const page_hdr_t *ph = page_hdr_c(p);
        if (ph->page_no != page || ph->page_type != PT_DATA)
        {
            return -1;
        }
        uint32_t next = ph->next_page;
        uint32_t *heads = NULL;
        size_t nheads = 0;
        size_t hcap = 0;
        if (varlen_drop)
        {
            uint32_t nslots = ph->n_slots;
            if (nslots > PAGE_BODY_SIZE / VROW_SLOT_SIZE)
            {
                free(heads);
                return -1;
            }
            for (uint32_t i = 0; i < nslots; i++)
            {
                const vrow_slot_t *sl =
                    (const vrow_slot_t *)(const void *)(p + PAGE_BODY_OFF +
                                                        (size_t)i * VROW_SLOT_SIZE);
                if (sl->len == 0)
                {
                    continue;
                }
                if (sl->off < PAGE_BODY_OFF || (uint32_t)sl->off + sl->len > PAGE_SIZE)
                {
                    free(heads);
                    return -1;
                }
                uint32_t local[GEN_MAX_COLS];
                int hn = vrow_row_overflow_heads(&dsch, p + sl->off, sl->len, local,
                                                GEN_MAX_COLS);
                if (hn < 0)
                {
                    free(heads);
                    return -1;
                }
                for (int j = 0; j < hn; j++)
                {
                    if (nheads == hcap)
                    {
                        size_t ncap = (hcap == 0) ? 8 : hcap * 2;
                        uint32_t *nh = (uint32_t *)realloc(heads, ncap * sizeof(uint32_t));
                        if (nh == NULL)
                        {
                            free(heads);
                            return -1;
                        }
                        heads = nh;
                        hcap = ncap;
                    }
                    heads[nheads++] = local[j];
                }
            }
        }
        push_free_page(pg, lib, page);
        /* 溢出页链逐页挂回库空闲页链（先于数据页回收已经复制完 heads，安全） */
        for (size_t hi = 0; hi < nheads; hi++)
        {
            uint32_t op = heads[hi];
            uint32_t oguard = 0;
            while (op != 0)
            {
                if (++oguard > 0x100000u)
                {
                    free(heads);
                    return -1;
                }
                unsigned char *qp = NULL;
                if (pg->get(pg, op, &qp) != 0)
                {
                    free(heads);
                    return -1;
                }
                const page_hdr_t *qh = page_hdr_c(qp);
                if (qh->page_no != op || qh->page_type != PT_OVERFLOW)
                {
                    free(heads);
                    return -1;
                }
                uint32_t onext = qh->next_page;
                push_free_page(pg, lib, op);
                op = onext;
            }
        }
        free(heads);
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
