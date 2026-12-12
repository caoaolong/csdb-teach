#define _POSIX_C_SOURCE 200809L /* fseeko 需要 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#include "engine.h"
#include "exec.h"
#include "index.h"
#include "pager.h"
#include "record.h"
#include "stmt.h"
#include "wal.h"

/* 索引定位：-1 时重建再查（调用方语义与原来一致） */
static int locate(const char *db_path, int64_t qid, int64_t *off_out)
{
    int rc = idx_lookup(db_path, qid, off_out);
    if (rc == -1)
    {
        if (build_index(db_path) != 0)
        {
            return -2;
        }
        rc = idx_lookup(db_path, qid, off_out);
    }
    return rc;
}

int exec_query(const char *db_path, const stmt_t *st, struct timespec t0)
{
    return exec_query_cb(db_path, st, t0, NULL, NULL);
}

int exec_scan(const char *db_path, const stmt_t *st, struct timespec t0)
{
    return exec_scan_cb(db_path, st, t0, NULL, NULL);
}

/* 行输出：有回调则走回调，否则 stdout */
static void emit_row(const student_t *r, exec_row_cb cb, void *ctx)
{
    if (cb != NULL)
    {
        cb(r, ctx);
        return;
    }
    db_print_row(r);
}

int exec_scan_all_cb(const char *db_path, const stmt_t *st, struct timespec t0,
                     exec_row_cb cb, void *ctx)
{
    (void)st;
    pager_t *pg = pager_open(db_path, 0);
    if (pg == NULL)
    {
        perror("打开文件失败");
        return -2;
    }
    db_header_t hdr;
    if (db_header_load(pg, &hdr) != 0 || hdr.row_size != sizeof(student_t))
    {
        fprintf(stderr, "不是 CSDB 数据文件或版本不支持: %s\n", db_path);
        pager_close(pg);
        return -2;
    }

    student_t r;
    for (uint64_t i = 0; i < hdr.row_count; i++)
    {
        long long off = db_row_offset(i, hdr.row_size);
        if (off < 0 || pager_read(pg, off, &r, sizeof(r)) != 0)
        {
            fprintf(stderr, "读取记录失败\n");
            pager_close(pg);
            return -2;
        }
        /* 跳过墓碑 */
        if (r.id <= 0)
        {
            continue;
        }
        emit_row(&r, cb, ctx);
    }
    pager_close(pg);

    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000.0 +
                        (t1.tv_nsec - t0.tv_nsec) / 1e6;
    fprintf(stderr, "查询用时: %.3f ms (全表扫描)\n", elapsed_ms);
    return 0;
}

int exec_query_cb(const char *db_path, const stmt_t *st, struct timespec t0,
                  exec_row_cb cb, void *ctx)
{
    if (!st->has_where)
    {
        return exec_scan_all_cb(db_path, st, t0, cb, ctx);
    }

    int64_t target_off = -1;
    int rc = locate(db_path, st->qid, &target_off);
    if (rc == -1)
    {
        return exec_scan_cb(db_path, st, t0, cb, ctx);
    }
    if (rc < 0)
    {
        return -1;
    }
    if (rc == 0)
    {
        struct timespec t1;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000.0 +
                            (t1.tv_nsec - t0.tv_nsec) / 1e6;
        fprintf(stderr, "查询用时: %.3f ms (索引命中失败)\n", elapsed_ms);
        fprintf(stderr, "未找到 ID 为 %lld 的行\n", (long long)st->qid);
        return 1;
    }

    pager_t *pg = pager_open(db_path, 0);
    if (pg == NULL)
    {
        perror("打开文件失败");
        return -2;
    }
    db_header_t hdr;
    if (db_header_load(pg, &hdr) != 0 || hdr.row_size != sizeof(student_t))
    {
        fprintf(stderr, "不是 CSDB 数据文件或版本不支持: %s\n", db_path);
        pager_close(pg);
        return -2;
    }
    student_t r;
    if (pager_read(pg, target_off, &r, sizeof(r)) != 0)
    {
        fprintf(stderr, "读取记录失败\n");
        pager_close(pg);
        return -2;
    }
    pager_close(pg);

    /* 回验行 id */
    if (r.id != st->qid)
    {
        fprintf(stderr, "索引与数据不一致，回退全表扫描，请重建索引\n");
        return exec_scan_cb(db_path, st, t0, cb, ctx);
    }
    emit_row(&r, cb, ctx);

    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000.0 +
                        (t1.tv_nsec - t0.tv_nsec) / 1e6;
    fprintf(stderr, "查询用时: %.3f ms (索引命中)\n", elapsed_ms);
    return 0;
}

int exec_scan_cb(const char *db_path, const stmt_t *st, struct timespec t0,
                 exec_row_cb cb, void *ctx)
{
    pager_t *pg = pager_open(db_path, 0);
    if (pg == NULL)
    {
        perror("打开文件失败");
        return -2;
    }
    db_header_t hdr;
    if (db_header_load(pg, &hdr) != 0 || hdr.row_size != sizeof(student_t))
    {
        fprintf(stderr, "不是 CSDB 数据文件或版本不支持: %s\n", db_path);
        pager_close(pg);
        return -2;
    }

    student_t r;
    int found = 0;
    for (uint64_t i = 0; i < hdr.row_count; i++)
    {
        long long off = db_row_offset(i, hdr.row_size);
        if (off < 0 || pager_read(pg, off, &r, sizeof(r)) != 0)
        {
            fprintf(stderr, "读取记录失败\n");
            pager_close(pg);
            return -2;
        }
        /* 跳过墓碑 */
        if (r.id <= 0)
        {
            continue;
        }
        if (r.id == st->qid)
        {
            emit_row(&r, cb, ctx);
            found = 1;
            break;
        }
    }
    pager_close(pg);

    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000.0 +
                        (t1.tv_nsec - t0.tv_nsec) / 1e6;
    fprintf(stderr, "查询用时: %.3f ms (定长扫描)\n", elapsed_ms);

    if (!found)
    {
        fprintf(stderr, "未找到 ID 为 %lld 的行\n", (long long)st->qid);
        return 1;
    }
    return 0;
}

int exec_update(const char *db_path, const stmt_t *st)
{
    int64_t target_off = -1;
    int rc = locate(db_path, st->qid, &target_off);
    if (rc == 0)
    {
        fprintf(stderr, "未找到 ID 为 %lld 的行\n", (long long)st->qid);
        return 1;
    }
    if (rc < 0)
    {
        return -1;
    }

    pager_t *pg = pager_open(db_path, 1);
    if (pg == NULL)
    {
        perror("打开文件失败");
        return -2;
    }
    db_header_t pre;
    if (db_header_load(pg, &pre) != 0)
    {
        fprintf(stderr, "读取文件头失败\n");
        pager_close(pg);
        return -2;
    }
    db_header_t post = pre;
    post.data_version = pre.data_version + 1;
    /* 先写 WAL 再改数据 */
    if (wal_cell(db_path, target_off + (long long)st->assign.off,
                 st->assign.val, st->assign.size) != 0 ||
        wal_head(db_path, &post) != 0)
    {
        pager_close(pg);
        return -2;
    }
    if (pager_write(pg, target_off + (long long)st->assign.off,
                    st->assign.val, st->assign.size) != 0 ||
        db_header_store(pg, &post) != 0 ||
        pager_flush(pg) != 0)
    {
        fprintf(stderr, "写入记录失败\n");
        pager_close(pg);
        return -2;
    }
    pager_close(pg);
    if (wal_checkpoint(db_path) != 0)
    {
        return -2;
    }

    /* 索引内容不变，只同步索引版本 */
    if (idx_refresh(db_path) != 0)
    {
        fprintf(stderr, "数据已更新，但索引信息刷新失败，请手动执行 index\n");
        return -2;
    }
    return 0;
}

int exec_delete(const char *db_path, const stmt_t *st)
{
    int64_t target_off = -1;
    int rc = locate(db_path, st->qid, &target_off);
    if (rc == 0)
    {
        fprintf(stderr, "未找到 ID 为 %lld 的行（或已被删除）\n", (long long)st->qid);
        return 1;
    }
    if (rc < 0)
    {
        return -1;
    }

    pager_t *pg = pager_open(db_path, 1);
    if (pg == NULL)
    {
        perror("打开文件失败");
        return -2;
    }
    student_t r;
    if (pager_read(pg, target_off, &r, sizeof(r)) != 0)
    {
        fprintf(stderr, "读取记录失败\n");
        pager_close(pg);
        return -2;
    }
    /* 回验行 id */
    if (r.id != st->qid)
    {
        fprintf(stderr, "索引与数据不一致，请重建索引\n");
        pager_close(pg);
        return 1;
    }
    /* 先读旧链头，WAL 记预期值 */
    db_header_t pre;
    if (db_header_load(pg, &pre) != 0)
    {
        fprintf(stderr, "读取文件头失败\n");
        pager_close(pg);
        return -2;
    }
    int64_t tomb = TOMBSTONE_ID;
    db_header_t post = pre;
    post.free_head = (uint64_t)target_off;
    post.data_version = pre.data_version + 1;
    int64_t old_head = (int64_t)pre.free_head;
    if (wal_cell(db_path, target_off, &tomb, sizeof(tomb)) != 0 ||
        wal_cell(db_path, target_off + FREE_NEXT_OFF, &old_head, sizeof(old_head)) != 0 ||
        wal_head(db_path, &post) != 0)
    {
        pager_close(pg);
        return -2;
    }
    /* 写墓碑并入空闲链 */
    if (pager_write(pg, target_off, &tomb, sizeof(tomb)) != 0)
    {
        fprintf(stderr, "写入墓碑失败\n");
        pager_close(pg);
        return -2;
    }
    if (db_free_push(pg, target_off) != 0)
    {
        fprintf(stderr, "空闲链更新失败\n");
        pager_close(pg);
        return -2;
    }
    /* db_free_push 会重写文件头，这里补回本次数据版本 */
    {
        db_header_t cur;
        if (db_header_load(pg, &cur) != 0)
        {
            fprintf(stderr, "读取文件头失败\n");
            pager_close(pg);
            return -2;
        }
        cur.data_version = post.data_version;
        if (db_header_store(pg, &cur) != 0)
        {
            fprintf(stderr, "回填文件头失败\n");
            pager_close(pg);
            return -2;
        }
    }
    if (pager_flush(pg) != 0)
    {
        fprintf(stderr, "数据 fsync 失败\n");
        pager_close(pg);
        return -2;
    }
    pager_close(pg);
    if (wal_checkpoint(db_path) != 0)
    {
        return -2;
    }

    /* 索引减一（无索引则全量重建） */
    int prc = idx_remove(db_path, st->qid);
    if (prc == -1)
    {
        if (build_index(db_path) != 0)
        {
            fprintf(stderr, "数据已标记删除，但索引重建失败，请手动执行 index\n");
            return -2;
        }
    }
    else if (prc != 1)
    {
        fprintf(stderr, "索引与数据不一致，请重建索引\n");
        return 1;
    }
    return 0;
}

int exec_insert(const char *db_path, const stmt_t *st, exec_insert_out_t *out)
{
    /* 判重（无索引/过期先重建） */
    {
        int64_t dummy = -1;
        int rc = locate(db_path, st->qid, &dummy);
        if (rc == 1)
        {
            fprintf(stderr, "ID 已存在: %lld\n", (long long)st->qid);
            return 1;
        }
        if (rc < 0)
        {
            return -1;
        }
    }

    pager_t *pg = pager_open(db_path, 1);
    if (pg == NULL)
    {
        perror("打开文件失败");
        return -2;
    }
    db_header_t hdr;
    if (db_header_load(pg, &hdr) != 0 || hdr.row_size != sizeof(student_t))
    {
        fprintf(stderr, "不是 CSDB 数据文件或版本不支持: %s\n", db_path);
        pager_close(pg);
        return -2;
    }

    long long expect_size = db_file_size_for_rows(hdr.row_count, hdr.row_size);
    long long fsize = (long long)pager_npage(pg) * (long long)PAGE_SIZE;
    /* 主文件尾部还可能有索引区/待复用页，因此只校验数据区下限 */
    if (expect_size < 0 || fsize < expect_size)
    {
        fprintf(stderr, "数据文件大小与头不一致（可能损坏），请检查: %s\n", db_path);
        pager_close(pg);
        return -2;
    }

    /* 空闲链优先；链空回退全表扫描 */
    int64_t slot_off = -1;
    int frc = db_free_pop(pg, &slot_off);
    if (frc < 0)
    {
        fprintf(stderr, "空闲链读取失败\n");
        pager_close(pg);
        return -2;
    }
    student_t r;
    if (frc != 0)
    {
        slot_off = -1;
        for (uint64_t i = 0; i < hdr.row_count; i++)
        {
            long long off = db_row_offset(i, hdr.row_size);
            if (off < 0 || pager_read(pg, off, &r, sizeof(r)) != 0)
            {
                fprintf(stderr, "读取记录失败\n");
                pager_close(pg);
                return -2;
            }
            if (r.id <= 0)
            {
                slot_off = (int64_t)off;
                break;
            }
        }
    }

    uint64_t old_count = hdr.row_count;
    int reused = (slot_off >= 0);
    int64_t write_off = reused ? slot_off : db_row_offset(old_count, hdr.row_size);
    if (write_off < 0)
    {
        fprintf(stderr, "计算写入偏移失败\n");
        pager_close(pg);
        return -2;
    }

    /* WAL：行 + pop/回填后的头 */
    db_header_t post;
    if (db_header_load(pg, &post) != 0)
    {
        fprintf(stderr, "读取文件头失败\n");
        pager_close(pg);
        return -2;
    }
    post.data_version = post.data_version + 1;
    if (!reused)
    {
        post.row_count = old_count + 1;
        /* 追加写若覆盖索引区首个页，先废弃旧索引，写后由 idx_insert 触发重建 */
        if (post.index_first_page != 0 &&
            write_off >= (int64_t)post.index_first_page * (int64_t)PAGE_SIZE)
        {
            post.index_first_page = 0;
            post.index_count = 0;
            post.index_version = 0;
        }
    }
    /* 追加到新数据页时，先在 WAL 中记录该页页头，保证重放后类型正确 */
    uint32_t rpp = db_rows_per_page(hdr.row_size);
    int need_format = !reused && rpp > 0 && (old_count % rpp) == 0;
    uint32_t write_page = (uint32_t)((uint64_t)write_off / PAGE_SIZE);
    if (need_format)
    {
        page_header_t phdr;
        memset(&phdr, 0, sizeof(phdr));
        memcpy(phdr.magic, PAGE_MAGIC, sizeof(phdr.magic));
        phdr.type = PAGE_TYPE_DATA;
        phdr.page_no = write_page;
        phdr.table_id = CSDB_TABLE_STUDENTS;
        if (wal_cell(db_path, (int64_t)write_page * (int64_t)PAGE_SIZE,
                     &phdr, sizeof(phdr)) != 0)
        {
            pager_close(pg);
            return -2;
        }
    }
    if (wal_row(db_path, write_off, st->row) != 0 ||
        wal_head(db_path, &post) != 0)
    {
        pager_close(pg);
        return -2;
    }
    if (need_format &&
        pager_format_page(pg, write_page, PAGE_TYPE_DATA,
                          CSDB_TABLE_STUDENTS, 0, 0) != 0)
    {
        fprintf(stderr, "格式化数据页失败\n");
        pager_close(pg);
        return -2;
    }
    if (pager_write(pg, write_off, st->row, sizeof(st->row)) != 0)
    {
        fprintf(stderr, "写入记录失败\n");
        pager_close(pg);
        return -2;
    }
    /* 先写行、再回填头（复用槽也要更新数据版本与空闲链头） */
    if (db_header_store(pg, &post) != 0)
    {
        fprintf(stderr, "回填文件头失败\n");
        pager_close(pg);
        return -2;
    }
    if (!reused &&
        pager_set_slot_count(pg, write_page,
                             (uint16_t)((old_count % rpp) + 1)) != 0)
    {
        fprintf(stderr, "回填页头失败\n");
        pager_close(pg);
        return -2;
    }
    if (pager_flush(pg) != 0)
    {
        fprintf(stderr, "数据 fsync 失败\n");
        pager_close(pg);
        return -2;
    }
    pager_close(pg);
    if (wal_checkpoint(db_path) != 0)
    {
        return -2;
    }

    /* 索引加一（无索引则全量重建） */
    int prc = idx_insert(db_path, st->qid, write_off);
    if (prc == -1)
    {
        if (build_index(db_path) != 0)
        {
            fprintf(stderr, "数据已写入，但索引重建失败，请手动执行 index\n");
            return -2;
        }
    }
    else if (prc != 0)
    {
        fprintf(stderr, "索引与数据不一致，请重建索引\n");
        return 1;
    }
    if (out != NULL)
    {
        out->reused = reused;
        out->write_off = write_off;
        out->old_count = old_count;
    }
    return 0;
}
