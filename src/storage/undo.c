#define _POSIX_C_SOURCE 200809L /* fseeko / ftello */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "engine.h"
#include "page.h"
#include "redo.h"
#include "undo.h"

/* 文件头 32B：magic / version / reserved / reserved2[2] */
typedef struct
{
    char magic[UNDO_MAGIC_LEN];
    uint32_t version;
    uint32_t reserved;
    uint64_t reserved2;
    uint64_t reserved3;
} undo_file_hdr_t;

_Static_assert(sizeof(undo_file_hdr_t) == UNDO_HDR_SIZE, "undo file header must be 32 bytes");

static int write_undo_header(FILE *fp)
{
    undo_file_hdr_t h;
    memset(&h, 0, sizeof(h));
    memcpy(h.magic, UNDO_MAGIC, UNDO_MAGIC_LEN);
    h.version = 1;
    if (fwrite(&h, sizeof(h), 1, fp) != 1)
    {
        return 1;
    }
    return 0;
}

static int ensure_undo_open(const char *db_path, char *path_out, FILE **fp_out)
{
    derive_undo_path(db_path, path_out, PATH_CAP);
    if (path_out[0] == '\0')
    {
        return 1;
    }
    FILE *fp = fopen(path_out, "r+b");
    if (fp == NULL)
    {
        fp = fopen(path_out, "w+b");
        if (fp == NULL)
        {
            perror("打开 undo 日志失败");
            return 1;
        }
        if (write_undo_header(fp) != 0 || fflush(fp) != 0 || file_fsync(fp) != 0)
        {
            fclose(fp);
            return 1;
        }
        *fp_out = fp;
        return 0;
    }
    if (fseeko(fp, 0, SEEK_END) != 0)
    {
        fclose(fp);
        return 1;
    }
    long long size = (long long)ftello(fp);
    if (size == 0)
    {
        if (fseeko(fp, 0, SEEK_SET) != 0 || write_undo_header(fp) != 0 ||
            fflush(fp) != 0 || file_fsync(fp) != 0)
        {
            fclose(fp);
            return 1;
        }
    }
    else if (size >= (long long)UNDO_HDR_SIZE)
    {
        char magic[UNDO_MAGIC_LEN];
        if (fseeko(fp, 0, SEEK_SET) != 0 ||
            fread(magic, 1, UNDO_MAGIC_LEN, fp) != UNDO_MAGIC_LEN ||
            memcmp(magic, UNDO_MAGIC, UNDO_MAGIC_LEN) != 0)
        {
            fprintf(stderr, "undo 日志文件头损坏\n");
            fclose(fp);
            return 1;
        }
    }
    *fp_out = fp;
    return 0;
}

int undo_append(const char *db_path, uint32_t txn_id, uint32_t page_no,
                const unsigned char *image)
{
    if (db_path == NULL || db_path[0] == '\0' || image == NULL)
    {
        return 1;
    }
    char path[PATH_CAP];
    FILE *fp = NULL;
    if (ensure_undo_open(db_path, path, &fp) != 0)
    {
        return 1;
    }
    if (fseeko(fp, 0, SEEK_END) != 0)
    {
        fclose(fp);
        return 1;
    }
    undo_rec_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.type = UNDO_PAGE;
    rec.txn_id = txn_id;
    rec.page_no = page_no;
    rec.len = PAGE_SIZE;
    rec.lsn = 0;
    rec.reserved = 0;
    if (fwrite(&rec, sizeof(rec), 1, fp) != 1 ||
        fwrite(image, PAGE_SIZE, 1, fp) != 1 ||
        fflush(fp) != 0 || file_fsync(fp) != 0)
    {
        fclose(fp);
        return 1;
    }
    fclose(fp);
    return 0;
}

int undo_append_row(const char *db_path, uint32_t txn_id, uint32_t page_no,
                    uint32_t page_off, const void *bytes, uint32_t len)
{
    if (db_path == NULL || db_path[0] == '\0' || bytes == NULL || len == 0 ||
        len > PAGE_SIZE || page_off + len > PAGE_SIZE)
    {
        return 1;
    }
    char path[PATH_CAP];
    FILE *fp = NULL;
    if (ensure_undo_open(db_path, path, &fp) != 0)
    {
        return 1;
    }
    if (fseeko(fp, 0, SEEK_END) != 0)
    {
        fclose(fp);
        return 1;
    }
    undo_rec_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.type = UNDO_ROW;
    rec.txn_id = txn_id;
    rec.page_no = page_no;
    rec.len = len;
    rec.lsn = page_off;
    rec.reserved = 0;
    if (fwrite(&rec, sizeof(rec), 1, fp) != 1 ||
        fwrite(bytes, len, 1, fp) != 1 ||
        fflush(fp) != 0 || file_fsync(fp) != 0)
    {
        fclose(fp);
        return 1;
    }
    fclose(fp);
    return 0;
}

int undo_reset(const char *db_path)
{
    if (db_path == NULL || db_path[0] == '\0')
    {
        return 1;
    }
    char path[PATH_CAP];
    derive_undo_path(db_path, path, sizeof(path));
    if (path[0] == '\0')
    {
        return 1;
    }
    FILE *fp = fopen(path, "wb");
    if (fp == NULL)
    {
        perror("重置 undo 日志失败");
        return 1;
    }
    if (write_undo_header(fp) != 0 || fflush(fp) != 0 || file_fsync(fp) != 0)
    {
        fclose(fp);
        return 1;
    }
    fclose(fp);
    return 0;
}

int undo_remove_txn(const char *db_path, uint32_t txn_id)
{
    if (db_path == NULL || db_path[0] == '\0' || txn_id == 0)
    {
        return 1;
    }
    char path[PATH_CAP];
    derive_undo_path(db_path, path, sizeof(path));
    if (path[0] == '\0')
    {
        return 1;
    }
    FILE *fp = fopen(path, "rb");
    if (fp == NULL)
    {
        return 0; /* 还没写过 undo */
    }
    if (fseeko(fp, 0, SEEK_END) != 0)
    {
        fclose(fp);
        return 1;
    }
    long long size = (long long)ftello(fp);
    if (size < (long long)UNDO_HDR_SIZE || fseeko(fp, 0, SEEK_SET) != 0)
    {
        fclose(fp);
        return 1;
    }
    char magic[UNDO_MAGIC_LEN];
    if (fread(magic, 1, UNDO_MAGIC_LEN, fp) != UNDO_MAGIC_LEN ||
        memcmp(magic, UNDO_MAGIC, UNDO_MAGIC_LEN) != 0)
    {
        fprintf(stderr, "undo 日志文件头损坏\n");
        fclose(fp);
        return 1;
    }

    char tmp[PATH_CAP + 8];
    if (make_tmp_path(path, tmp, sizeof(tmp)) != 0)
    {
        fclose(fp);
        return 1;
    }
    FILE *tf = fopen(tmp, "wb");
    if (tf == NULL)
    {
        perror("创建 undo 临时文件失败");
        fclose(fp);
        return 1;
    }
    int rc = 0;
    if (write_undo_header(tf) != 0)
    {
        rc = 1;
    }
    long long pos = (long long)UNDO_HDR_SIZE;
    while (rc == 0 && pos + (long long)UNDO_REC_HDR_SIZE <= size)
    {
        if (fseeko(fp, pos, SEEK_SET) != 0)
        {
            rc = 1;
            break;
        }
        undo_rec_t rec;
        if (fread(&rec, sizeof(rec), 1, fp) != 1 ||
            (rec.type != UNDO_PAGE && rec.type != UNDO_ROW) ||
            rec.len == 0 || rec.len > PAGE_SIZE ||
            pos + (long long)UNDO_REC_HDR_SIZE + (long long)rec.len > size)
        {
            break; /* 尾部半条记录：丢弃 */
        }
        if (rec.type == UNDO_PAGE && rec.len != PAGE_SIZE)
        {
            break;
        }
        unsigned char payload[PAGE_SIZE];
        if (fread(payload, 1, rec.len, fp) != rec.len)
        {
            break;
        }
        if (rec.txn_id != txn_id)
        {
            if (fwrite(&rec, sizeof(rec), 1, tf) != 1 ||
                fwrite(payload, 1, rec.len, tf) != rec.len)
            {
                rc = 1;
                break;
            }
        }
        pos += (long long)UNDO_REC_HDR_SIZE + (long long)rec.len;
    }
    if (rc == 0 && (fflush(tf) != 0 || file_fsync(tf) != 0))
    {
        rc = 1;
    }
    fclose(tf);
    fclose(fp);
    if (rc != 0)
    {
        remove(tmp);
        return 1;
    }
    if (file_replace(tmp, path) != 0)
    {
        perror("替换 undo 日志失败");
        remove(tmp);
        return 1;
    }
    return 0;
}