#define _POSIX_C_SOURCE 200809L /* fseeko / ftello 需要 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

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
    WAL_CHECKPOINT = 4
} wal_type_t;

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
                      const void *payload, uint32_t len)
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
    f.reserved = 0;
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
    return wal_append(db_path, WAL_CELL, off, data, (uint32_t)len);
}

int wal_head(const char *db_path, uint32_t meta_page, const void *hdr, unsigned long len)
{
    int64_t off = (int64_t)meta_page * (int64_t)PAGE_SIZE + PAGE_BODY_OFF;
    return wal_append(db_path, WAL_HEAD, off, hdr, (uint32_t)len);
}

int wal_row(const char *db_path, int64_t off, const void *row)
{
    return wal_append(db_path, WAL_ROW, off, row, 280);
}

int wal_checkpoint(const char *db_path)
{
    return wal_append(db_path, WAL_CHECKPOINT, 0, NULL, 0);
}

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
    if (size == 0)
    {
        fclose(fp);
        return 0;
    }
    if (fseeko(fp, 0, SEEK_SET) != 0)
    {
        perror("WAL seek 失败");
        fclose(fp);
        return 1;
    }

    /* 扫出最后一个 CHECKPOINT 之后的第一条 */
    long long *starts = NULL;
    size_t n = 0, cap = 0, replay_from = 0;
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
            f.type < WAL_CELL || f.type > WAL_CHECKPOINT ||
            pos + (long long)sizeof(f) + (long long)f.len > size)
        {
            break; /* 损坏/半截：丢弃及之后 */
        }
        if (n == cap)
        {
            size_t ncap = cap == 0 ? 16 : cap * 2;
            long long *g = (long long *)realloc(starts, ncap * sizeof(*g));
            if (g == NULL)
            {
                fprintf(stderr, "内存分配失败\n");
                free(starts);
                fclose(fp);
                return 1;
            }
            starts = g;
            cap = ncap;
        }
        starts[n++] = pos;
        if (f.type == WAL_CHECKPOINT)
        {
            replay_from = n; /* 之后的全重放 */
        }
        pos += (long long)sizeof(f) + (long long)f.len;
    }

    int rc = 0;
    size_t replays = 0;
    if (replay_from < n)
    {
        FILE *db = fopen(db_path, "r+b");
        if (db == NULL)
        {
            perror("打开文件失败");
            free(starts);
            fclose(fp);
            return 1;
        }
        unsigned char *payload = (unsigned char *)malloc(280);
        if (payload == NULL)
        {
            fprintf(stderr, "内存分配失败\n");
            fclose(db);
            free(starts);
            fclose(fp);
            return 1;
        }
        for (size_t i = replay_from; i < n; i++)
        {
            wal_frame_t f;
            fseeko(fp, starts[i], SEEK_SET);
            if (fread(&f, sizeof(f), 1, fp) != 1)
            {
                rc = 1;
                break;
            }
            if (f.type == WAL_CHECKPOINT)
            {
                continue;
            }
            if (fread(payload, f.len, 1, fp) != 1)
            {
                rc = 1;
                break;
            }
            long long dst = (f.type == WAL_HEAD) ? (long long)PAGE_BODY_OFF : f.off;
            if (fseeko(db, dst, SEEK_SET) != 0 ||
                fwrite(payload, f.len, 1, db) != 1)
            {
                perror("WAL 重放失败");
                rc = 1;
                break;
            }
            replays++;
        }
        free(payload);
        fflush(db);
        if (file_fsync(db) != 0)
        {
            perror("数据 fsync 失败");
            rc = 1;
        }
        fclose(db);
        /* 重放完封口：下次启动不再重复 */
        if (rc == 0 && wal_checkpoint(db_path) != 0)
        {
            rc = 1;
        }
    }
    free(starts);
    fclose(fp);
    if (replays > 0 || rc != 0)
    {
        fprintf(stderr, "WAL 恢复: 重放 %lu 条\n", (unsigned long)replays);
    }
    return rc;
}
