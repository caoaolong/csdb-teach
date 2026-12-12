#define _POSIX_C_SOURCE 200809L /* fseeko / ftello 需要 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "index.h"
#include "pager.h"
#include "record.h"

static int cmp_entry(const void *a, const void *b)
{
    const idx_entry_t *x = (const idx_entry_t *)a;
    const idx_entry_t *y = (const idx_entry_t *)b;
    if (x->id < y->id)
    {
        return -1;
    }
    if (x->id > y->id)
    {
        return 1;
    }
    return 0;
}

uint32_t idx_entries_per_page(void)
{
    return (PAGE_SIZE - PAGE_HEADER_SIZE) / (uint32_t)sizeof(idx_entry_t);
}

uint32_t idx_page_count(uint64_t count)
{
    uint32_t per_page = idx_entries_per_page();
    return (uint32_t)((count + per_page - 1) / per_page);
}

static int64_t idx_entry_offset(const db_header_t *hdr, uint64_t pos)
{
    if (hdr->index_first_page == 0)
    {
        return -1;
    }
    uint32_t per_page = idx_entries_per_page();
    uint64_t page = hdr->index_first_page + pos / per_page;
    uint64_t slot = pos % per_page;
    return (int64_t)page * (int64_t)PAGE_SIZE + (int64_t)PAGE_HEADER_SIZE +
           (int64_t)slot * (int64_t)sizeof(idx_entry_t);
}

static int idx_format_page(pager_t *pg, uint32_t page_no)
{
    return pager_format_page(pg, page_no, PAGE_TYPE_INDEX,
                             CSDB_TABLE_STUDENTS, CSDB_INDEX_PRIMARY, 0);
}

static int idx_set_last_slot_count(pager_t *pg, const db_header_t *hdr)
{
    if (hdr->index_count == 0 || hdr->index_first_page == 0)
    {
        return 0;
    }
    uint32_t per_page = idx_entries_per_page();
    uint32_t last_page = hdr->index_first_page +
                         (uint32_t)((hdr->index_count - 1) / per_page);
    uint16_t count = (uint16_t)(hdr->index_count -
                                (uint64_t)(last_page - hdr->index_first_page) * per_page);
    return pager_set_slot_count(pg, last_page, count);
}

static int idx_region_valid(const db_header_t *hdr)
{
    if (hdr->index_first_page == 0)
    {
        return 0;
    }
    uint32_t expect = 1u + db_data_page_count(hdr->row_count, hdr->row_size);
    return hdr->index_first_page == expect;
}

static int idx_is_current(const db_header_t *hdr)
{
    return idx_region_valid(hdr) && hdr->index_version == hdr->data_version;
}

static int idx_open(const char *db_path, int writable, pager_t **pg_out,
                    db_header_t *hdr_out)
{
    pager_t *pg = pager_open(db_path, writable);
    if (pg == NULL)
    {
        return -2;
    }
    if (db_header_load(pg, hdr_out) != 0 ||
        hdr_out->row_size != sizeof(student_t))
    {
        fprintf(stderr, "不是 CSDB 数据文件或版本不支持: %s\n", db_path);
        pager_close(pg);
        return -2;
    }
    *pg_out = pg;
    return 0;
}

static int idx_read_entry(pager_t *pg, const db_header_t *hdr, uint64_t pos,
                          idx_entry_t *out)
{
    int64_t off = idx_entry_offset(hdr, pos);
    if (off < 0 || pager_read(pg, off, out, sizeof(*out)) != 0)
    {
        return -1;
    }
    return 0;
}

static int idx_write_entry(pager_t *pg, const db_header_t *hdr, uint64_t pos,
                           const idx_entry_t *entry)
{
    int64_t off = idx_entry_offset(hdr, pos);
    if (off < 0 || pager_write(pg, off, entry, sizeof(*entry)) != 0)
    {
        return -1;
    }
    return 0;
}

/* 二分查找：返回 0 成功，found/pos 已填；-2 索引损坏 */
static int idx_find(pager_t *pg, const db_header_t *hdr, int64_t qid,
                    uint64_t *pos_out, int *found_out)
{
    uint64_t lo = 0, hi = hdr->index_count;
    while (lo < hi)
    {
        uint64_t mid = lo + (hi - lo) / 2;
        idx_entry_t entry;
        if (idx_read_entry(pg, hdr, mid, &entry) != 0)
        {
            return -2;
        }
        if (entry.id < qid)
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }
    *pos_out = lo;
    *found_out = 0;
    if (lo < hdr->index_count)
    {
        idx_entry_t entry;
        if (idx_read_entry(pg, hdr, lo, &entry) != 0)
        {
            return -2;
        }
        *found_out = (entry.id == qid);
    }
    return 0;
}

int build_index(const char *db_path)
{
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    pager_t *pg = NULL;
    db_header_t hdr;
    if (idx_open(db_path, 0, &pg, &hdr) != 0)
    {
        return 1;
    }

    /* 条目数上确界就是行数，一次分配，无需扩容 */
    size_t cnt = 0;
    idx_entry_t *arr = NULL;
    if (hdr.row_count > 0)
    {
        arr = (idx_entry_t *)malloc((size_t)hdr.row_count * sizeof(idx_entry_t));
        if (arr == NULL)
        {
            fprintf(stderr, "内存分配失败\n");
            pager_close(pg);
            return 1;
        }
    }

    student_t r;
    for (uint64_t i = 0; i < hdr.row_count; i++)
    {
        long long off = db_row_offset(i, hdr.row_size);
        if (off < 0 || pager_read(pg, off, &r, sizeof(r)) != 0)
        {
            fprintf(stderr, "读取记录失败\n");
            free(arr);
            pager_close(pg);
            return 1;
        }
        /* 删除行标志行（id <= 0）不进索引：已删数据对查询不可见 */
        if (r.id <= 0)
        {
            continue;
        }
        arr[cnt].id = r.id;
        arr[cnt].offset = (int64_t)off;
        cnt++;
    }
    pager_close(pg);
    pg = NULL;

    qsort(arr, cnt, sizeof(idx_entry_t), cmp_entry);

    if (idx_open(db_path, 1, &pg, &hdr) != 0)
    {
        free(arr);
        return 1;
    }
    hdr.index_first_page = 1u + db_data_page_count(hdr.row_count, hdr.row_size);
    hdr.index_count = (uint64_t)cnt;
    hdr.index_version = hdr.data_version;

    uint32_t pages = idx_page_count(hdr.index_count);
    if (pager_ensure(pg, hdr.index_first_page + pages) != 0)
    {
        fprintf(stderr, "扩展索引区失败\n");
        free(arr);
        pager_close(pg);
        return 1;
    }
    for (uint32_t p = 0; p < pages; p++)
    {
        if (idx_format_page(pg, hdr.index_first_page + p) != 0)
        {
            fprintf(stderr, "格式化索引页失败\n");
            free(arr);
            pager_close(pg);
            return 1;
        }
    }
    for (size_t i = 0; i < cnt; i++)
    {
        if (idx_write_entry(pg, &hdr, (uint64_t)i, &arr[i]) != 0)
        {
            fprintf(stderr, "写入索引失败\n");
            free(arr);
            pager_close(pg);
            return 1;
        }
    }
    /* 末页剩余槽清零，避免旧条目残留干扰教学查看 */
    if (pages > 0)
    {
        idx_entry_t zero;
        memset(&zero, 0, sizeof(zero));
        uint64_t capacity = (uint64_t)pages * idx_entries_per_page();
        for (uint64_t i = (uint64_t)cnt; i < capacity; i++)
        {
            if (idx_write_entry(pg, &hdr, i, &zero) != 0)
            {
                fprintf(stderr, "写入索引失败\n");
                free(arr);
                pager_close(pg);
                return 1;
            }
        }
    }
    free(arr);

    {
        uint32_t per_page = idx_entries_per_page();
        for (uint32_t p = 0; p < pages; p++)
        {
            uint64_t remain = hdr.index_count - (uint64_t)p * per_page;
            uint16_t slots = (uint16_t)(remain > per_page ? per_page : remain);
            if (pager_set_slot_count(pg, hdr.index_first_page + p, slots) != 0)
            {
                fprintf(stderr, "回填索引页头失败\n");
                pager_close(pg);
                return 1;
            }
        }
    }
    if (db_header_store(pg, &hdr) != 0 || pager_flush(pg) != 0)
    {
        fprintf(stderr, "回填索引信息失败\n");
        pager_close(pg);
        return 1;
    }
    pager_close(pg);

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000.0 +
                        (t1.tv_nsec - t0.tv_nsec) / 1e6;
    fprintf(stderr, "已创建索引: %s (主文件内嵌，共 %zu 条)\n", db_path, cnt);
    fprintf(stderr, "建索引用时: %.3f ms\n", elapsed_ms);
    return 0;
}

int idx_lookup(const char *db_path, int64_t qid, int64_t *offset_out)
{
    pager_t *pg = NULL;
    db_header_t hdr;
    int rc = idx_open(db_path, 0, &pg, &hdr);
    if (rc != 0)
    {
        return rc;
    }
    if (!idx_is_current(&hdr))
    {
        pager_close(pg);
        return -1;
    }

    uint64_t pos = 0;
    int found = 0;
    if (idx_find(pg, &hdr, qid, &pos, &found) != 0)
    {
        pager_close(pg);
        return -2;
    }
    if (!found)
    {
        pager_close(pg);
        return 0;
    }
    idx_entry_t entry;
    if (idx_read_entry(pg, &hdr, pos, &entry) != 0 || entry.offset < (int64_t)PAGE_SIZE)
    {
        pager_close(pg);
        return -2;
    }
    *offset_out = entry.offset;
    pager_close(pg);
    return 1;
}

int idx_remove(const char *db_path, int64_t qid)
{
    pager_t *pg = NULL;
    db_header_t hdr;
    int rc = idx_open(db_path, 1, &pg, &hdr);
    if (rc != 0)
    {
        return rc;
    }
    if (!idx_region_valid(&hdr))
    {
        pager_close(pg);
        return -1;
    }

    uint64_t pos = 0;
    int found = 0;
    if (idx_find(pg, &hdr, qid, &pos, &found) != 0)
    {
        pager_close(pg);
        return -2;
    }
    if (!found)
    {
        hdr.index_version = hdr.data_version;
        if (db_header_store(pg, &hdr) != 0 || pager_flush(pg) != 0)
        {
            pager_close(pg);
            return -2;
        }
        pager_close(pg);
        return 0;
    }

    for (uint64_t i = pos; i + 1 < hdr.index_count; i++)
    {
        idx_entry_t next;
        if (idx_read_entry(pg, &hdr, i + 1, &next) != 0 ||
            idx_write_entry(pg, &hdr, i, &next) != 0)
        {
            pager_close(pg);
            return -2;
        }
    }
    idx_entry_t zero;
    memset(&zero, 0, sizeof(zero));
    if (hdr.index_count > 0 &&
        idx_write_entry(pg, &hdr, hdr.index_count - 1, &zero) != 0)
    {
        pager_close(pg);
        return -2;
    }
    hdr.index_count--;
    hdr.index_version = hdr.data_version;
    if (idx_set_last_slot_count(pg, &hdr) != 0 ||
        db_header_store(pg, &hdr) != 0 || pager_flush(pg) != 0)
    {
        pager_close(pg);
        return -2;
    }
    pager_close(pg);
    return 1;
}

int idx_insert(const char *db_path, int64_t qid, int64_t offset)
{
    pager_t *pg = NULL;
    db_header_t hdr;
    int rc = idx_open(db_path, 1, &pg, &hdr);
    if (rc != 0)
    {
        return rc;
    }
    if (!idx_region_valid(&hdr))
    {
        pager_close(pg);
        return -1;
    }

    uint64_t pos = 0;
    int found = 0;
    if (idx_find(pg, &hdr, qid, &pos, &found) != 0)
    {
        pager_close(pg);
        return -2;
    }
    if (found)
    {
        pager_close(pg);
        return 1;
    }

    /* 插入会占用一个新槽：若落在新页，先格式化该索引页 */
    if (hdr.index_count % idx_entries_per_page() == 0)
    {
        uint32_t new_page = hdr.index_first_page +
                            (uint32_t)(hdr.index_count / idx_entries_per_page());
        if (idx_format_page(pg, new_page) != 0)
        {
            pager_close(pg);
            return -2;
        }
    }

    for (uint64_t i = hdr.index_count; i > pos; i--)
    {
        idx_entry_t prev;
        if (idx_read_entry(pg, &hdr, i - 1, &prev) != 0 ||
            idx_write_entry(pg, &hdr, i, &prev) != 0)
        {
            pager_close(pg);
            return -2;
        }
    }
    idx_entry_t entry;
    entry.id = qid;
    entry.offset = offset;
    if (idx_write_entry(pg, &hdr, pos, &entry) != 0)
    {
        pager_close(pg);
        return -2;
    }
    hdr.index_count++;
    hdr.index_version = hdr.data_version;
    if (idx_set_last_slot_count(pg, &hdr) != 0 ||
        db_header_store(pg, &hdr) != 0 || pager_flush(pg) != 0)
    {
        pager_close(pg);
        return -2;
    }
    pager_close(pg);
    return 0;
}

int idx_refresh(const char *db_path)
{
    pager_t *pg = NULL;
    db_header_t hdr;
    if (idx_open(db_path, 1, &pg, &hdr) != 0)
    {
        return 1;
    }
    if (!idx_region_valid(&hdr))
    {
        pager_close(pg);
        return 1; /* 无索引可刷：调用方决定是否重建 */
    }
    hdr.index_version = hdr.data_version;
    if (db_header_store(pg, &hdr) != 0 || pager_flush(pg) != 0)
    {
        fprintf(stderr, "刷新索引信息失败\n");
        pager_close(pg);
        return 1;
    }
    pager_close(pg);
    return 0;
}
