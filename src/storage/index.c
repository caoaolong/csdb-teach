#define _POSIX_C_SOURCE 200809L /* fseeko 需要 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "btree.h"
#include "catalog.h"
#include "engine.h"
#include "index.h"
#include "page.h"
#include "pager.h"
#include "record.h"
#include "rowview.h"

/* 去掉主文件后缀后换成 ".dbi" 的路径推导（沿用旧名；WAL 已改为追加 -wal） */
void derive_dbi_path(const char *db_path, char *out, size_t cap)
{
    const char *slash = strrchr(db_path, '/');
    const char *backslash = strrchr(db_path, '\\');
    const char *dir_end = slash;
    if (backslash != NULL && (dir_end == NULL || backslash > dir_end))
    {
        dir_end = backslash;
    }
    const char *base = (dir_end != NULL) ? dir_end + 1 : db_path;
    size_t dir_len = (dir_end != NULL) ? (size_t)(dir_end - db_path + 1) : 0;

    const char *dot = strrchr(base, '.');
    size_t base_len = (dot != NULL) ? (size_t)(dot - base) : strlen(base);

    size_t need = dir_len + base_len + 4 + 1;
    if (need > cap)
    {
        if (cap > 0)
        {
            out[0] = '\0';
        }
        return;
    }
    memcpy(out, db_path, dir_len);
    memcpy(out + dir_len, base, base_len);
    memcpy(out + dir_len + base_len, ".dbi", 5); /* 含 NUL */
}

static int cmp_rec(const void *a, const void *b)
{
    const idx_rec_t *x = (const idx_rec_t *)a;
    const idx_rec_t *y = (const idx_rec_t *)b;
    if (x->key < y->key)
    {
        return -1;
    }
    if (x->key > y->key)
    {
        return 1;
    }
    return 0;
}

int build_index(const char *db_path)
{
    return build_index_table(db_path, "students");
}

int build_index_table(const char *db_path, const char *table)
{
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    pager_t *pg = pager_open(db_path, 1);
    if (pg == NULL)
    {
        perror("打开数据文件失败");
        return -1;
    }
    db_lib_t lib;
    db_table_t tbl;
    if (db_lib_load(pg, &lib) != 0 || db_table_lookup(pg, &lib, table, &tbl) != 0)
    {
        fprintf(stderr, "打开表失败: %s\n", table);
        pg->close(pg);
        return -1;
    }
    db_header_t hdr = tbl.hdr;
    /* v7.0：学生表与通用 schema 表都通过统一行视图读取主键列（名为 id 的 int 列） */
    row_desc_t desc;
    if (row_desc_load(pg, &hdr, &desc) != 0)
    {
        fprintf(stderr, "不是 CSDB v4 数据文件或版本不支持: %s\n", db_path);
        pg->close(pg);
        return -1;
    }
    int pk = row_desc_pk_col(&desc);
    if (pk < 0)
    {
        fprintf(stderr, "表 %s 没有 int 类型的主键列 id，无法建立主键索引\n", table);
        pg->close(pg);
        return -1;
    }

    size_t cap = 4096, n = 0;
    idx_rec_t *arr = (idx_rec_t *)malloc(cap * sizeof(idx_rec_t));
    if (arr == NULL)
    {
        pg->close(pg);
        return -1;
    }

    uint32_t page = hdr.data_first;
    while (page != 0)
    {
        unsigned char *p = NULL;
        if (pg->get(pg, page, &p) != 0)
        {
            free(arr);
            pg->close(pg);
            return -1;
        }
        page_hdr_t *h = page_hdr(p);
        uint32_t next = h->next_page;
        for (uint32_t s = 0; s < h->n_slots; s++)
        {
            const unsigned char *row = p + page_slot_off(s, hdr.row_size);
            if (!row_view_alive(&desc, row))
            {
                continue;
            }
            int64_t key = 0;
            if (row_view_get_int(&desc, row, pk, &key) != 0)
            {
                continue; /* 主键为 NULL/非法文本的行不建索引项 */
            }
            if (n == cap)
            {
                size_t ncap = cap * 2;
                idx_rec_t *g = (idx_rec_t *)realloc(arr, ncap * sizeof(idx_rec_t));
                if (g == NULL)
                {
                    free(arr);
                    pg->close(pg);
                    return -1;
                }
                arr = g;
                cap = ncap;
            }
            arr[n].key = key;
            arr[n].page = page;
            arr[n].slot = (uint16_t)s;
            arr[n].pad = 0;
            n++;
        }
        page = next;
    }

    if (n > 1)
    {
        qsort(arr, n, sizeof(idx_rec_t), cmp_rec);
    }
    /* 重复 id（不应出现）只保留首条，避免二查找到歧义条目 */
    size_t uniq = 0;
    for (size_t i = 0; i < n; i++)
    {
        if (uniq > 0 && arr[i].key == arr[uniq - 1].key)
        {
            continue;
        }
        arr[uniq++] = arr[i];
    }

    if (btree_build(pg, &hdr, arr, uniq) != 0 || pg->flush(pg) != 0)
    {
        fprintf(stderr, "重建索引失败\n");
        free(arr);
        pg->close(pg);
        return -1;
    }
    free(arr);
    pg->close(pg);

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    fprintf(stderr, "索引已重建: %s (根页 %u, 树高 %u, 条目 %llu, 用时 %.3f ms)\n",
            db_path, hdr.index_root, hdr.index_height, (unsigned long long)uniq, ms);
    return 0;
}
