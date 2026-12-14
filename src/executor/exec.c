#define _POSIX_C_SOURCE 200809L /* fseeko 需要 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "btree.h"
#include "engine.h"
#include "exec.h"
#include "page.h"
#include "pager.h"
#include "record.h"
#include "stmt.h"
#include "wal.h"

/* 打开库并读元数据页 */
static pager_t *open_db(const char *db_path, int writable, db_header_t *hdr)
{
    pager_t *pg = pager_open(db_path, writable);
    if (pg == NULL)
    {
        perror("打开数据文件失败");
        return NULL;
    }
    if (db_header_load(pg, hdr) != 0 || hdr->row_size != sizeof(student_t))
    {
        fprintf(stderr, "不是 CSDB v3 数据文件或版本不支持: %s\n", db_path);
        pager_close(pg);
        return NULL;
    }
    return pg;
}

/* 点查定位：0 命中；1 未找到；-1 索引缺失/损坏 */
static int locate(pager_t *pg, const db_header_t *hdr, int64_t qid, row_loc_t *loc)
{
    int rc = btree_lookup(pg, hdr, qid, loc);
    if (rc == 1 && hdr->index_root == 0 && hdr->row_count > 0)
    {
        fprintf(stderr, "索引缺失（根页为空），请执行 index 子命令重建\n");
        return -1;
    }
    return rc;
}

static void emit_row(const student_t *r, exec_row_cb cb, void *ctx)
{
    if (cb != NULL)
    {
        cb(r, ctx);
        return;
    }
    db_print_row(r);
}

/* ORDER BY 收集缓冲与比较（列下标与 stmt COLS 同序） */
typedef struct
{
    student_t *v;
    size_t n;
    size_t cap;
} student_vec_t;

static int g_order_idx;
static int g_order_desc;

static int vec_collect(const void *row, void *ctx)
{
    student_vec_t *vec = (student_vec_t *)ctx;
    if (vec->n >= vec->cap)
    {
        size_t ncap = vec->cap == 0 ? 64 : vec->cap * 2;
        student_t *g = (student_t *)realloc(vec->v, ncap * sizeof(*g));
        if (g == NULL)
        {
            return -1;
        }
        vec->v = g;
        vec->cap = ncap;
    }
    vec->v[vec->n++] = *(const student_t *)row;
    return 0;
}

static int col_cmp_val(const student_t *a, const student_t *b, int idx)
{
    switch (idx)
    {
    case 0: return (a->id > b->id) - (a->id < b->id);
    case 4: return (a->age > b->age) - (a->age < b->age);
    case 8: return (a->score > b->score) - (a->score < b->score);
    case 1: return strncmp(a->student_no, b->student_no, SN_LEN);
    case 2: return strncmp(a->name, b->name, NAME_LEN);
    case 3: return strncmp(a->gender, b->gender, GENDER_LEN);
    case 5: return strncmp(a->major, b->major, MAJOR_LEN);
    case 6: return strncmp(a->grade, b->grade, GRADE_LEN);
    case 7: return strncmp(a->course, b->course, COURSE_LEN);
    case 9: return strncmp(a->email, b->email, EMAIL_LEN);
    case 10: return strncmp(a->phone, b->phone, PHONE_LEN);
    default: return 0;
    }
}

static int cmp_student_order(const void *pa, const void *pb)
{
    int c = col_cmp_val((const student_t *)pa, (const student_t *)pb, g_order_idx);
    return g_order_desc ? -c : c;
}

static double elapsed_ms(const struct timespec *t0)
{
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (t1.tv_sec - t0->tv_sec) * 1000.0 + (t1.tv_nsec - t0->tv_nsec) / 1e6;
}

int exec_query(const char *db_path, const stmt_t *st, struct timespec t0)
{
    return exec_query_cb(db_path, st, t0, NULL, NULL);
}

int exec_scan(const char *db_path, const stmt_t *st, struct timespec t0)
{
    return exec_scan_cb(db_path, st, t0, NULL, NULL);
}

int exec_query_cb(const char *db_path, const stmt_t *st, struct timespec t0,
                  exec_row_cb cb, void *ctx)
{
    /* ORDER BY（非点查）：先全收集再排序限量 */
    if (st->has_order && !(st->has_where && !st->is_range))
    {
        student_vec_t vec;
        memset(&vec, 0, sizeof(vec));
        stmt_t inner = *st;
        inner.has_order = 0;
        inner.limit = 0;
        int rc = !inner.has_where
            ? exec_scan_all_cb(db_path, &inner, t0, vec_collect, &vec)
            : exec_range_cb(db_path, &inner, t0, vec_collect, &vec);
        if (rc == 0)
        {
            g_order_idx = st->order_col;
            g_order_desc = st->order_desc;
            if (vec.n > 1)
            {
                qsort(vec.v, vec.n, sizeof(vec.v[0]), cmp_student_order);
            }
            uint64_t n = vec.n;
            if (st->limit > 0 && n > (uint64_t)st->limit)
            {
                n = (uint64_t)st->limit;
            }
            for (uint64_t i = 0; i < n; i++)
            {
                emit_row(&vec.v[i], cb, ctx);
            }
        }
        free(vec.v);
        return rc;
    }
    if (!st->has_where)
    {
        return exec_scan_all_cb(db_path, st, t0, cb, ctx);
    }
    if (st->is_range)
    {
        return exec_range_cb(db_path, st, t0, cb, ctx);
    }

    db_header_t hdr;
    pager_t *pg = open_db(db_path, 0, &hdr);
    if (pg == NULL)
    {
        return -2;
    }
    row_loc_t loc;
    int rc = locate(pg, &hdr, st->qid, &loc);
    if (rc == 1)
    {
        pager_close(pg);
        fprintf(stderr, "查询用时: %.3f ms (索引未命中)\n", elapsed_ms(&t0));
        fprintf(stderr, "未找到 ID 为 %lld 的行\n", (long long)st->qid);
        return 1;
    }
    if (rc < 0)
    {
        pager_close(pg);
        return -1;
    }

    student_t r;
    long long off = db_slot_to_off(loc.page, loc.slot, hdr.row_size);
    if (off < 0 || pager_read(pg, off, &r, sizeof(r)) != 0)
    {
        pager_close(pg);
        return -2;
    }
    if (r.id != st->qid)
    {
        /* 索引与数据不一致：回退全表扫描 */
        pager_close(pg);
        fprintf(stderr, "索引与数据不一致，回退全表扫描，请重建索引\n");
        return exec_scan_cb(db_path, st, t0, cb, ctx);
    }
    emit_row(&r, cb, ctx);
    pager_close(pg);
    fprintf(stderr, "查询用时: %.3f ms (B+ 树 %u 层, 叶页 %u 槽 %u)\n",
            elapsed_ms(&t0), hdr.index_height, loc.page, (unsigned)loc.slot);
    return 0;
}

int exec_scan_cb(const char *db_path, const stmt_t *st, struct timespec t0,
                 exec_row_cb cb, void *ctx)
{
    db_header_t hdr;
    pager_t *pg = open_db(db_path, 0, &hdr);
    if (pg == NULL)
    {
        return -2;
    }
    uint32_t page = hdr.data_first;
    int found = 0;
    while (page != 0 && !found)
    {
        unsigned char *p = NULL;
        if (pager_get(pg, page, &p) != 0)
        {
            pager_close(pg);
            return -2;
        }
        page_hdr_t *h = page_hdr(p);
        uint32_t next = h->next_page;
        for (uint32_t s = 0; s < h->n_slots; s++)
        {
            const student_t *r = (const student_t *)(const void *)(p + page_slot_off(s, hdr.row_size));
            if (r->id <= 0)
            {
                continue;
            }
            if (r->id == st->qid)
            {
                emit_row(r, cb, ctx);
                found = 1;
                break;
            }
        }
        page = next;
    }
    pager_close(pg);
    fprintf(stderr, "查询用时: %.3f ms (定长扫描)\n", elapsed_ms(&t0));
    if (!found)
    {
        fprintf(stderr, "未找到 ID 为 %lld 的行\n", (long long)st->qid);
        return 1;
    }
    return 0;
}

int exec_scan_all_cb(const char *db_path, const stmt_t *st, struct timespec t0,
                     exec_row_cb cb, void *ctx)
{
    db_header_t hdr;
    pager_t *pg = open_db(db_path, 0, &hdr);
    if (pg == NULL)
    {
        return -2;
    }
    uint32_t page = hdr.data_first;
    uint64_t emitted = 0;
    while (page != 0)
    {
        unsigned char *p = NULL;
        if (pager_get(pg, page, &p) != 0)
        {
            pager_close(pg);
            return -2;
        }
        page_hdr_t *h = page_hdr(p);
        uint32_t next = h->next_page;
        for (uint32_t s = 0; s < h->n_slots; s++)
        {
            if (st->limit > 0 && emitted >= (uint64_t)st->limit)
            {
                break;
            }
            const student_t *r = (const student_t *)(const void *)(p + page_slot_off(s, hdr.row_size));
            if (r->id <= 0)
            {
                continue;
            }
            emit_row(r, cb, ctx);
            emitted++;
        }
        if (st->limit > 0 && emitted >= (uint64_t)st->limit)
        {
            break;
        }
        page = next;
    }
    pager_close(pg);
    fprintf(stderr, "查询用时: %.3f ms (全表扫描 %llu 行)\n", elapsed_ms(&t0),
            (unsigned long long)emitted);
    return 0;
}

int exec_range_cb(const char *db_path, const stmt_t *st, struct timespec t0,
                  exec_row_cb cb, void *ctx)
{
    db_header_t hdr;
    pager_t *pg = open_db(db_path, 0, &hdr);
    if (pg == NULL)
    {
        return -2;
    }
    uint64_t emitted = 0;
    int rc = 0;
    if (!st->has_hi || st->qid_hi >= st->qid)
    {
        uint32_t leaf = 0, idx = 0;
        int src = btree_seek(pg, &hdr, st->qid, &leaf, &idx);
        if (src < 0)
        {
            rc = -1;
        }
        else if (src == 0)
        {
            uint32_t page = leaf;
            int stop = 0;
            while (page != 0 && !stop && rc == 0)
            {
                unsigned char *p = NULL;
                if (pager_get(pg, page, &p) != 0)
                {
                    rc = -2;
                    break;
                }
                page_hdr_t *h = page_hdr(p);
                if (h->page_no != page || h->page_type != PT_IDX_LEAF)
                {
                    fprintf(stderr, "索引页损坏，请重建\n");
                    rc = -1;
                    break;
                }
                uint32_t next = h->next_page;
                uint32_t n = h->n_slots;
                if (n > IDX_REC_CAP)
                {
                    fprintf(stderr, "索引页损坏，请重建\n");
                    rc = -1;
                    break;
                }
                /* 先整页拷出条目：读行可能驱逐叶页缓存帧 */
                idx_rec_t recs[IDX_REC_CAP];
                uint32_t start = idx;
                if (n > 0)
                {
                    memcpy(recs, p + PAGE_BODY_OFF, (size_t)n * sizeof(recs[0]));
                }
                for (uint32_t s = start; s < n; s++)
                {
                    idx_rec_t rec = recs[s];
                    if (st->has_hi && rec.key > st->qid_hi)
                    {
                        stop = 1;
                        break;
                    }
                    if (st->limit > 0 && emitted >= (uint64_t)st->limit)
                    {
                        stop = 1;
                        break;
                    }
                    long long off = db_slot_to_off(rec.page, rec.slot, hdr.row_size);
                    student_t r;
                    if (off < 0 || pager_read(pg, off, &r, sizeof(r)) != 0)
                    {
                        rc = -2;
                        break;
                    }
                    if (r.id != rec.key)
                    {
                        fprintf(stderr, "索引与数据不一致，请重建索引\n");
                        rc = -1;
                        break;
                    }
                    emit_row(&r, cb, ctx);
                    emitted++;
                }
                idx = 0;
                page = next;
            }
        }
    }
    pager_close(pg);
    if (rc == 0)
    {
        fprintf(stderr, "查询用时: %.3f ms (范围扫描 %llu 行)\n", elapsed_ms(&t0),
                (unsigned long long)emitted);
    }
    return rc;
}

int exec_update(const char *db_path, const stmt_t *st)
{
    db_header_t hdr;
    pager_t *pg = open_db(db_path, 1, &hdr);
    if (pg == NULL)
    {
        return -2;
    }
    row_loc_t loc;
    int rc = locate(pg, &hdr, st->qid, &loc);
    if (rc == 1)
    {
        pager_close(pg);
        fprintf(stderr, "未找到 ID 为 %lld 的行\n", (long long)st->qid);
        return 1;
    }
    if (rc < 0)
    {
        pager_close(pg);
        return -1;
    }

    long long off = db_slot_to_off(loc.page, loc.slot, hdr.row_size);
    student_t cur;
    if (off < 0 || pager_read(pg, off, &cur, sizeof(cur)) != 0)
    {
        pager_close(pg);
        return -2;
    }
    if (cur.id != st->qid)
    {
        pager_close(pg);
        fprintf(stderr, "索引与数据不一致，请重建索引\n");
        return 1;
    }

    /* 只改非主键列，索引不受影响：WAL 记被覆盖片段，再写数据页 */
    if (wal_cell(db_path, off + (long long)st->assign.off, st->assign.val, st->assign.size) != 0)
    {
        pager_close(pg);
        return -2;
    }
    if (pager_write(pg, off + (long long)st->assign.off, st->assign.val, st->assign.size) != 0 ||
        pager_flush(pg) != 0)
    {
        perror("更新失败");
        pager_close(pg);
        return -2;
    }
    pager_close(pg);
    if (wal_checkpoint(db_path) != 0)
    {
        return -2;
    }
    return 0;
}

int exec_delete(const char *db_path, const stmt_t *st)
{
    db_header_t hdr;
    pager_t *pg = open_db(db_path, 1, &hdr);
    if (pg == NULL)
    {
        return -2;
    }
    row_loc_t loc;
    int rc = locate(pg, &hdr, st->qid, &loc);
    if (rc == 1)
    {
        pager_close(pg);
        fprintf(stderr, "未找到 ID 为 %lld 的行（或已被删除）\n", (long long)st->qid);
        return 1;
    }
    if (rc < 0)
    {
        pager_close(pg);
        return -1;
    }

    long long off = db_slot_to_off(loc.page, loc.slot, hdr.row_size);
    student_t cur;
    if (off < 0 || pager_read(pg, off, &cur, sizeof(cur)) != 0)
    {
        pager_close(pg);
        return -2;
    }
    if (cur.id != st->qid)
    {
        pager_close(pg);
        fprintf(stderr, "索引与数据不一致，请重建索引\n");
        return 1;
    }

    int64_t tomb = TOMBSTONE_ID;
    int64_t old_head = (int64_t)hdr.free_slot_head;
    if (wal_cell(db_path, off, &tomb, sizeof(tomb)) != 0 ||
        wal_cell(db_path, off + FREE_NEXT_OFF, &old_head, sizeof(old_head)) != 0)
    {
        pager_close(pg);
        return -2;
    }
    db_header_t post = hdr;
    post.free_slot_head = (uint64_t)off;
    if (wal_head(db_path, &post, sizeof(post)) != 0)
    {
        pager_close(pg);
        return -2;
    }

    if (pager_write(pg, off, &tomb, sizeof(tomb)) != 0 ||
        db_free_push(pg, &hdr, off) != 0 ||
        btree_delete(pg, &hdr, st->qid) != 0 ||
        pager_flush(pg) != 0)
    {
        fprintf(stderr, "删除失败\n");
        pager_close(pg);
        return -2;
    }
    pager_close(pg);
    if (wal_checkpoint(db_path) != 0)
    {
        return -2;
    }
    return 0;
}

int exec_insert(const char *db_path, const stmt_t *st, exec_insert_out_t *out)
{
    db_header_t hdr;
    pager_t *pg = open_db(db_path, 1, &hdr);
    if (pg == NULL)
    {
        return -2;
    }

    /* 判重 */
    row_loc_t dup;
    int rc = btree_lookup(pg, &hdr, st->qid, &dup);
    if (rc == 0)
    {
        pager_close(pg);
        fprintf(stderr, "ID 已存在: %lld\n", (long long)st->qid);
        return 1;
    }
    if (rc < 0)
    {
        pager_close(pg);
        return -1;
    }

    uint32_t rpp = db_rows_per_page(hdr.row_size);
    int reused = 0;
    int64_t slot_off = -1;
    uint32_t page = 0;
    uint16_t slot = 0;
    uint64_t old_count = hdr.row_count;

    /* 优先复用空闲槽，否则追加到最后一个数据页（满了就新开一页） */
    int frc = db_free_pop(pg, &slot_off);
    if (frc < 0)
    {
        pager_close(pg);
        return -2;
    }
    if (frc == 0)
    {
        if (db_off_to_slot(slot_off, hdr.row_size, &page, &slot) != 0)
        {
            pager_close(pg);
            return -1;
        }
        reused = 1;
    }
    else
    {
        uint32_t last = hdr.data_last;
        uint32_t used = 0;
        if (last != 0)
        {
            unsigned char *p = NULL;
            if (pager_get(pg, last, &p) != 0)
            {
                pager_close(pg);
                return -2;
            }
            used = page_hdr(p)->n_slots;
        }
        if (last == 0 || used >= rpp)
        {
            if (db_data_page_new(pg, &hdr, &last) != 0)
            {
                pager_close(pg);
                return -2;
            }
            used = 0;
        }
        page = last;
        slot = (uint16_t)used;
    }

    long long off = db_slot_to_off(page, slot, hdr.row_size);
    if (off < 0)
    {
        pager_close(pg);
        return -1;
    }

    /* 目标数据页的新页头：追加时槽数 +1，复用槽时不变 */
    unsigned char *pp = NULL;
    if (pager_get(pg, page, &pp) != 0)
    {
        pager_close(pg);
        return -2;
    }
    page_hdr_t post_page = *page_hdr(pp);
    if (!reused)
    {
        post_page.n_slots = (uint16_t)(post_page.n_slots + 1);
    }
    db_header_t post = hdr;
    if (!reused)
    {
        post.row_count = old_count + 1;
        if (hdr.data_last == 0)
        {
            post.data_first = page;
            post.data_last = page;
        }
        else
        {
            post.data_last = page;
        }
    }

    /* 先写 WAL：行 + 数据页页头 + 元数据页（索引不入 WAL，可重建） */
    if (wal_row(db_path, off, st->row) != 0 ||
        wal_cell(db_path, (int64_t)page * (int64_t)PAGE_SIZE, &post_page, sizeof(post_page)) != 0 ||
        wal_head(db_path, &post, sizeof(post)) != 0)
    {
        pager_close(pg);
        return -2;
    }

    if (pager_write(pg, off, st->row, sizeof(student_t)) != 0)
    {
        pager_close(pg);
        return -2;
    }
    if (pager_get(pg, page, &pp) != 0)
    {
        pager_close(pg);
        return -2;
    }
    *page_hdr(pp) = post_page;
    if (pager_mark_dirty(pg, page) != 0)
    {
        pager_close(pg);
        return -2;
    }
    hdr = post;
    if (db_header_store(pg, &hdr) != 0)
    {
        pager_close(pg);
        return -2;
    }
    row_loc_t loc;
    loc.page = page;
    loc.slot = slot;
    if (btree_insert(pg, &hdr, st->qid, loc) != 0 || pager_flush(pg) != 0)
    {
        fprintf(stderr, "插入成功但索引更新失败，请重建索引\n");
        pager_close(pg);
        return -2;
    }
    pager_close(pg);
    if (wal_checkpoint(db_path) != 0)
    {
        return -2;
    }

    if (out != NULL)
    {
        out->reused = reused;
        out->write_off = off;
        out->old_count = old_count;
    }
    return 0;
}
