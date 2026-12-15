#define _POSIX_C_SOURCE 200809L /* fseeko / ftello 需要 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#if defined(_WIN32) && !defined(__CYGWIN__)
#include <fcntl.h>
#include <io.h>
#include <share.h>
#else
#include <unistd.h>
#endif

#include "engine.h"
#include "page.h"
#include "wal.h"

#define WAL_MAGIC "CSDBWAL1"
#define WAL_MAGIC_LEN 8
#define WAL_HDR_SIZE 32

typedef enum
{
    WAL_CELL = 1,
    WAL_HEAD = 2,
    WAL_ROW = 3,
    WAL_CHECKPOINT = 4,
    WAL_BEGIN = 5,
    WAL_COMMIT = 6,
    WAL_ABORT = 7,
    WAL_UNDO_PAGE = 8
} wal_type_t;

/* 当前进程内活动事务 id：普通数据帧的 reserved 自动带上；0=自动提交 */
static uint32_t g_wal_txn_id = 0;

void wal_attach_txn(uint32_t txn_id)
{
    g_wal_txn_id = txn_id;
}

typedef struct
{
    char magic[WAL_MAGIC_LEN];
    uint32_t version; /* 1 */
    uint32_t type;
    uint32_t len;     /* payload 字节数 */
    uint32_t reserved;
    int64_t off; /* CELL/ROW 的目标偏移，其余 0 */
} wal_frame_t;

_Static_assert(sizeof(wal_frame_t) == WAL_HDR_SIZE, "wal frame must be 32 bytes");

void derive_wal_path(const char *db_path, char *out, unsigned long cap)
{
    /* WAL 与主文件同生命周期但独立成文件：students.csdb -> students.csdb-wal */
    size_t n = strlen(db_path);
    const char suffix[] = "-wal";
    if (n + sizeof(suffix) > (size_t)cap)
    {
        if (cap > 0)
        {
            out[0] = '\0';
        }
        return;
    }
    memcpy(out, db_path, n);
    memcpy(out + n, suffix, sizeof(suffix)); /* 含 NUL */
}

/* 追加 frame + payload 并 fsync */
static int wal_append(const char *db_path, uint32_t type, int64_t off,
                      const void *payload, uint32_t len, uint32_t txn_id)
{
    char path[PATH_CAP];
    derive_wal_path(db_path, path, sizeof(path));
    if (path[0] == '\0')
    {
        fprintf(stderr, "路径过长，无法推导 WAL 路径\n");
        return 1;
    }
    FILE *fp = fopen(path, "ab");
    if (fp == NULL)
    {
        perror("打开 WAL 文件失败");
        return 1;
    }
    wal_frame_t f;
    memcpy(f.magic, WAL_MAGIC, WAL_MAGIC_LEN);
    f.version = 1;
    f.type = type;
    f.len = len;
    f.reserved = txn_id;
    f.off = off;
    if (fwrite(&f, sizeof(f), 1, fp) != 1 ||
        (len > 0 && fwrite(payload, len, 1, fp) != 1))
    {
        perror("写入 WAL 失败");
        fclose(fp);
        return 1;
    }
    fflush(fp);
    if (file_fsync(fp) != 0)
    {
        perror("WAL fsync 失败");
        fclose(fp);
        return 1;
    }
    fclose(fp);
    return 0;
}

int wal_cell(const char *db_path, int64_t off, const void *data, unsigned long len)
{
    return wal_append(db_path, WAL_CELL, off, data, (uint32_t)len, g_wal_txn_id);
}

int wal_head(const char *db_path, uint32_t meta_page, const void *hdr, unsigned long len)
{
    int64_t off = (int64_t)meta_page * (int64_t)PAGE_SIZE + PAGE_BODY_OFF;
    return wal_append(db_path, WAL_HEAD, off, hdr, (uint32_t)len, g_wal_txn_id);
}

int wal_row(const char *db_path, int64_t off, const void *row)
{
    return wal_append(db_path, WAL_ROW, off, row, 280, g_wal_txn_id);
}

int wal_checkpoint(const char *db_path)
{
    return wal_append(db_path, WAL_CHECKPOINT, 0, NULL, 0, 0);
}

int wal_begin(const char *db_path, uint32_t txn_id, uint32_t npage_before)
{
    return wal_append(db_path, WAL_BEGIN, 0, &npage_before, sizeof(npage_before), txn_id);
}

int wal_commit(const char *db_path, uint32_t txn_id)
{
    return wal_append(db_path, WAL_COMMIT, 0, NULL, 0, txn_id);
}

int wal_abort(const char *db_path, uint32_t txn_id)
{
    return wal_append(db_path, WAL_ABORT, 0, NULL, 0, txn_id);
}

int wal_undo_page(const char *db_path, uint32_t txn_id, uint32_t page_no,
                  const void *page_image)
{
    int64_t off = (int64_t)page_no * (int64_t)PAGE_SIZE;
    return wal_append(db_path, WAL_UNDO_PAGE, off, page_image, PAGE_SIZE, txn_id);
}

/* 把数据文件截断到 npage 页（回滚事务中新分配的页直接丢弃） */
int wal_truncate_db(const char *db_path, uint32_t npage)
{
    long long bytes = (long long)npage * PAGE_SIZE;
#ifdef _WIN32
    int fd = -1;
    if (_sopen_s(&fd, db_path, _O_RDWR, _SH_DENYNO, 0) != 0 || fd < 0)
    {
        perror("截断时打开数据文件失败");
        return 1;
    }
    if (_chsize_s(fd, bytes) != 0)
    {
        perror("截断数据文件失败");
        _close(fd);
        return 1;
    }
    _commit(fd);
    _close(fd);
#else
    FILE *fp = fopen(db_path, "r+b");
    if (fp == NULL)
    {
        perror("截断时打开数据文件失败");
        return 1;
    }
    if (ftruncate(fileno(fp), (off_t)bytes) != 0)
    {
        perror("截断数据文件失败");
        fclose(fp);
        return 1;
    }
    if (file_fsync(fp) != 0)
    {
        perror("截断 fsync 失败");
        fclose(fp);
        return 1;
    }
    fclose(fp);
#endif
    return 0;
}

/* 恢复策略（最后一个 CHECKPOINT 之后的日志段，正常每语句提交后都有 checkpoint）：
 *   - 有 COMMIT：物理重做 CELL/HEAD/ROW（幂等），补 CHECKPOINT；
 *   - 有 ABORT ：运行时回滚已落盘，仅补 CHECKPOINT；
 *   - 只有 BEGIN（崩溃在提交/回滚完成前）：用 UNDO_PAGE 整页前像回退，
 *     截断事务中新增长的页，再补 ABORT + CHECKPOINT；
 *   - 无 BEGIN 的孤立数据帧（旧格式）：按重做处理。
 */
int wal_recover(const char *db_path)
{
    char path[PATH_CAP];
    derive_wal_path(db_path, path, sizeof(path));
    if (path[0] == '\0')
    {
        return 0;
    }
    FILE *fp = fopen(path, "rb");
    if (fp == NULL)
    {
        return 0; /* 无日志：无需恢复 */
    }
    if (fseeko(fp, 0, SEEK_END) != 0)
    {
        perror("WAL seek 失败");
        fclose(fp);
        return 1;
    }
    long long size = ftello(fp);
    if (size <= 0)
    {
        fclose(fp);
        return 0;
    }

    /* 第一遍：定位最后一个 CHECKPOINT 之后的字节起点，并判断事务终态 */
    long long seg_start = 0;
    int has_begin = 0, has_commit = 0, has_abort = 0;
    uint32_t begin_npage = 0;
    long long pos = 0;
    while (pos < size)
    {
        if (size - pos < (long long)sizeof(wal_frame_t))
        {
            break; /* 尾部半截 frame：崩溃残留，丢弃 */
        }
        wal_frame_t f;
        if (fseeko(fp, pos, SEEK_SET) != 0 || fread(&f, sizeof(f), 1, fp) != 1)
        {
            break;
        }
        if (memcmp(f.magic, WAL_MAGIC, WAL_MAGIC_LEN) != 0 || f.version != 1 ||
            f.type < WAL_CELL || f.type > WAL_UNDO_PAGE ||
            pos + (long long)sizeof(f) + (long long)f.len > size)
        {
            break; /* 损坏/半截：丢弃本帧及之后 */
        }
        long long frame_end = pos + (long long)sizeof(f) + (long long)f.len;
        if (f.type == WAL_CHECKPOINT)
        {
            seg_start = frame_end;
            has_begin = has_commit = has_abort = 0;
            begin_npage = 0;
        }
        else if (pos >= seg_start)
        {
            if (f.type == WAL_BEGIN)
            {
                has_begin = 1;
                if (f.len == sizeof(uint32_t))
                {
                    if (fseeko(fp, pos + (long long)sizeof(f), SEEK_SET) == 0 &&
                        fread(&begin_npage, sizeof(begin_npage), 1, fp) != 1)
                    {
                        begin_npage = 0;
                    }
                }
            }
            else if (f.type == WAL_COMMIT)
            {
                has_commit = 1;
            }
            else if (f.type == WAL_ABORT)
            {
                has_abort = 1;
            }
        }
        pos = frame_end;
    }

    if (seg_start >= size)
    {
        fclose(fp);
        return 0; /* 最后一帧就是 checkpoint，无待恢复内容 */
    }

    int do_undo = has_begin && !has_commit && !has_abort;
    int do_redo = !do_undo && !has_abort; /* COMMIT 或旧格式孤立帧 */

    FILE *db = fopen(db_path, "r+b");
    if (db == NULL)
    {
        perror("打开数据文件失败");
        fclose(fp);
        return 1;
    }
    unsigned char *payload = (unsigned char *)malloc(PAGE_SIZE);
    if (payload == NULL)
    {
        fprintf(stderr, "内存分配失败\n");
        fclose(db);
        fclose(fp);
        return 1;
    }

    int rc = 0;
    size_t applied = 0;
    pos = seg_start;
    while (pos < size && rc == 0)
    {
        wal_frame_t f;
        if (fseeko(fp, pos, SEEK_SET) != 0 || fread(&f, sizeof(f), 1, fp) != 1)
        {
            break;
        }
        long long data_pos = pos + (long long)sizeof(f);
        long long frame_end = data_pos + (long long)f.len;
        if (frame_end > size ||
            memcmp(f.magic, WAL_MAGIC, WAL_MAGIC_LEN) != 0 ||
            f.type < WAL_CELL || f.type > WAL_UNDO_PAGE)
        {
            break;
        }

        if (do_undo && f.type == WAL_UNDO_PAGE && f.len == PAGE_SIZE)
        {
            uint32_t pgno = (uint32_t)(f.off / (long long)PAGE_SIZE);
            /* 事务中新增长的页由截断统一回收，不回写 */
            if (begin_npage != 0 && pgno >= begin_npage)
            {
                pos = frame_end;
                continue;
            }
            if (fseeko(fp, data_pos, SEEK_SET) != 0 ||
                fread(payload, PAGE_SIZE, 1, fp) != 1 ||
                fseeko(db, f.off, SEEK_SET) != 0 ||
                fwrite(payload, PAGE_SIZE, 1, db) != 1)
            {
                perror("WAL 撤销失败");
                rc = 1;
                break;
            }
            applied++;
        }
        else if (do_redo &&
                 (f.type == WAL_CELL || f.type == WAL_HEAD || f.type == WAL_ROW))
        {
            if (f.len == 0 || f.len > PAGE_SIZE)
            {
                pos = frame_end;
                continue;
            }
            if (fseeko(fp, data_pos, SEEK_SET) != 0 ||
                fread(payload, f.len, 1, fp) != 1 ||
                fseeko(db, f.off, SEEK_SET) != 0 ||
                fwrite(payload, f.len, 1, db) != 1)
            {
                perror("WAL 重放失败");
                rc = 1;
                break;
            }
            applied++;
        }
        pos = frame_end;
    }

    fflush(db);
    if (file_fsync(db) != 0)
    {
        perror("数据 fsync 失败");
        rc = 1;
    }
    fclose(db);
    fclose(fp);
    free(payload);

    if (rc == 0 && do_undo && begin_npage != 0)
    {
        if (wal_truncate_db(db_path, begin_npage) != 0)
        {
            rc = 1;
        }
    }

    if (rc == 0)
    {
        if (do_undo)
        {
            /* 撤销封口：ABORT + CHECKPOINT，下次启动不再处理这一段 */
            if (wal_abort(db_path, 0) != 0 || wal_checkpoint(db_path) != 0)
            {
                rc = 1;
            }
            else
            {
                fprintf(stderr, "WAL 恢复: 回滚未提交事务，还原 %lu 页\n",
                        (unsigned long)applied);
            }
        }
        else if (applied > 0)
        {
            if (wal_checkpoint(db_path) != 0)
            {
                rc = 1;
            }
            fprintf(stderr, "WAL 恢复: 重放 %lu 条\n", (unsigned long)applied);
        }
        else
        {
            /* 有 COMMIT/ABORT 标记但无数据负载需要处理，也补 checkpoint 封口 */
            if (has_commit || has_abort)
            {
                (void)wal_checkpoint(db_path);
            }
        }
    }
    return rc;
}
