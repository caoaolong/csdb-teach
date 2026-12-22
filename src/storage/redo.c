#define _POSIX_C_SOURCE 200809L /* fseeko / ftello */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"
#include "page.h"
#include "pager.h"
#include "redo.h"
#include "undo.h"

/* 文件头 32B：magic / version / reserved / base_lsn / reserved2 */
typedef struct
{
    char magic[REDO_MAGIC_LEN];
    uint32_t version;
    uint32_t reserved;
    uint64_t base_lsn;
    uint64_t reserved2;
} redo_file_hdr_t;

_Static_assert(sizeof(redo_file_hdr_t) == REDO_HDR_SIZE, "redo file header must be 32 bytes");

/* 记录头 40B：magic / version / type / len / txn_id / lsn / off */
typedef struct
{
    char magic[8];
    uint32_t version;
    uint32_t type;
    uint32_t len;
    uint32_t txn_id;
    uint64_t lsn;
    uint64_t off;
} redo_rec_hdr_t;

_Static_assert(sizeof(redo_rec_hdr_t) == REDO_REC_HDR_SIZE, "redo record header must be 40 bytes");

#define REC_MAGIC "CSDBREC1"

void derive_redo_path(const char *db_path, char *out, unsigned long cap)
{
    if (out == NULL || cap == 0)
    {
        return;
    }
    if (db_path == NULL)
    {
        out[0] = '\0';
        return;
    }
    snprintf(out, cap, "%s-redo", db_path);
}

void derive_undo_path(const char *db_path, char *out, unsigned long cap)
{
    if (out == NULL || cap == 0)
    {
        return;
    }
    if (db_path == NULL)
    {
        out[0] = '\0';
        return;
    }
    snprintf(out, cap, "%s-undo", db_path);
}

/* 整页 FNV-1a 32，checksum 字段本身按 0 计（与 pager.c 保持一致） */
static uint32_t page_checksum(const unsigned char *p)
{
    uint32_t h = 2166136261u;
    size_t off = offsetof(page_hdr_t, checksum);
    for (size_t i = 0; i < PAGE_SIZE; i++)
    {
        unsigned char c = (i >= off && i < off + sizeof(uint32_t)) ? 0 : p[i];
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

static int write_file_header(FILE *fp, uint64_t base_lsn)
{
    redo_file_hdr_t h;
    memset(&h, 0, sizeof(h));
    memcpy(h.magic, REDO_MAGIC, REDO_MAGIC_LEN);
    h.version = 1;
    h.base_lsn = base_lsn;
    if (fwrite(&h, sizeof(h), 1, fp) != 1)
    {
        return 1;
    }
    return 0;
}

/* 打开（必要时创建）redo 文件并读出文件头。成功 0。 */
static int open_redo(const char *db_path, char *path_out, FILE **fp_out,
                     redo_file_hdr_t *hdr_out)
{
    derive_redo_path(db_path, path_out, PATH_CAP);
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
            perror("打开 redo 日志失败");
            return 1;
        }
        if (write_file_header(fp, 0) != 0 || fflush(fp) != 0 || file_fsync(fp) != 0)
        {
            fclose(fp);
            return 1;
        }
        memset(hdr_out, 0, sizeof(*hdr_out));
        memcpy(hdr_out->magic, REDO_MAGIC, REDO_MAGIC_LEN);
        hdr_out->version = 1;
        hdr_out->base_lsn = 0;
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
        if (fseeko(fp, 0, SEEK_SET) != 0 || write_file_header(fp, 0) != 0 ||
            fflush(fp) != 0 || file_fsync(fp) != 0)
        {
            fclose(fp);
            return 1;
        }
        memset(hdr_out, 0, sizeof(*hdr_out));
        memcpy(hdr_out->magic, REDO_MAGIC, REDO_MAGIC_LEN);
        hdr_out->version = 1;
        hdr_out->base_lsn = 0;
        *fp_out = fp;
        return 0;
    }
    if (size < (long long)REDO_HDR_SIZE || fseeko(fp, 0, SEEK_SET) != 0 ||
        fread(hdr_out, sizeof(*hdr_out), 1, fp) != 1 ||
        memcmp(hdr_out->magic, REDO_MAGIC, REDO_MAGIC_LEN) != 0 ||
        hdr_out->version != 1)
    {
        fprintf(stderr, "redo 日志文件头损坏\n");
        fclose(fp);
        return 1;
    }
    *fp_out = fp;
    return 0;
}

/* 追加一条 redo 记录并 fsync；lsn 为记录结束处的逻辑字节位置 */
static int redo_append_rec(const char *db_path, uint32_t type, uint32_t txn_id,
                           uint64_t off, const void *payload, uint32_t len,
                           uint64_t *lsn_out)
{
    if (db_path == NULL || db_path[0] == '\0')
    {
        return 1;
    }
    if (lsn_out != NULL)
    {
        *lsn_out = 0;
    }
    char path[PATH_CAP];
    FILE *fp = NULL;
    redo_file_hdr_t fh;
    if (open_redo(db_path, path, &fp, &fh) != 0)
    {
        return 1;
    }
    if (fseeko(fp, 0, SEEK_END) != 0)
    {
        fclose(fp);
        return 1;
    }
    long long pos = (long long)ftello(fp);
    if (pos < (long long)REDO_HDR_SIZE)
    {
        fclose(fp);
        return 1;
    }
    long long end = pos + (long long)REDO_REC_HDR_SIZE + (long long)len;
    uint64_t lsn = fh.base_lsn + (uint64_t)(end - (long long)REDO_HDR_SIZE);

    redo_rec_hdr_t rh;
    memset(&rh, 0, sizeof(rh));
    memcpy(rh.magic, REC_MAGIC, 8);
    rh.version = 1;
    rh.type = type;
    rh.len = len;
    rh.txn_id = txn_id;
    rh.lsn = lsn;
    rh.off = off;
    int ok = (fwrite(&rh, sizeof(rh), 1, fp) == 1);
    if (ok && len > 0 && payload != NULL)
    {
        ok = (fwrite(payload, 1, len, fp) == len);
    }
    if (!ok || fflush(fp) != 0 || file_fsync(fp) != 0)
    {
        fclose(fp);
        return 1;
    }
    fclose(fp);
    if (lsn_out != NULL)
    {
        *lsn_out = lsn;
    }
    return 0;
}

static int is_diff_excluded(size_t i)
{
    size_t cks = offsetof(page_hdr_t, checksum);
    size_t plsn = offsetof(page_hdr_t, page_lsn);
    if (i >= cks && i < cks + sizeof(uint32_t))
    {
        return 1;
    }
    if (i >= plsn && i < plsn + sizeof(uint64_t))
    {
        return 1;
    }
    return 0;
}

int redo_append_page(const char *db_path, uint32_t txn_id, uint32_t page_no,
                     const unsigned char *before, const unsigned char *after,
                     uint64_t *lsn_out)
{
    if (before == NULL || after == NULL)
    {
        return 1;
    }
    /* 差异段编码：[uint16 nseg] + 若干 { uint16 page_off, uint16 len, bytes... } */
    unsigned char payload[PAGE_SIZE * 3 + 8];
    uint16_t nseg = 0;
    size_t pos = 2;
    size_t i = 0;
    while (i < PAGE_SIZE)
    {
        if (is_diff_excluded(i) || before[i] == after[i])
        {
            i++;
            continue;
        }
        size_t start = i;
        while (i < PAGE_SIZE && !is_diff_excluded(i) && before[i] != after[i])
        {
            i++;
        }
        size_t seglen = i - start;
        if (nseg == 0xFFFFu || pos + 4 + seglen > sizeof(payload))
        {
            return 1;
        }
        uint16_t sp = (uint16_t)start;
        uint16_t sl = (uint16_t)seglen;
        memcpy(payload + pos, &sp, sizeof(sp));
        pos += sizeof(sp);
        memcpy(payload + pos, &sl, sizeof(sl));
        pos += sizeof(sl);
        memcpy(payload + pos, after + start, seglen);
        pos += seglen;
        nseg++;
    }
    memcpy(payload, &nseg, sizeof(nseg));
    uint32_t len = (uint32_t)pos;
    return redo_append_rec(db_path, REDO_PAGE, txn_id,
                           (uint64_t)page_no * (uint64_t)PAGE_SIZE, payload, len,
                           lsn_out);
}

/* 把差异段应用到页镜像（不含 checksum / page_lsn，由调用方补） */
static int apply_page_diff(unsigned char *page, const unsigned char *payload, uint32_t len)
{
    if (page == NULL || payload == NULL || len < 2)
    {
        return 1;
    }
    uint16_t nseg = 0;
    memcpy(&nseg, payload, sizeof(nseg));
    size_t pos = 2;
    for (uint16_t k = 0; k < nseg; k++)
    {
        if (pos + 4 > len)
        {
            return 1;
        }
        uint16_t off = 0;
        uint16_t sl = 0;
        memcpy(&off, payload + pos, sizeof(off));
        pos += 2;
        memcpy(&sl, payload + pos, sizeof(sl));
        pos += 2;
        if ((uint32_t)off + (uint32_t)sl > PAGE_SIZE || pos + sl > len)
        {
            return 1;
        }
        memcpy(page + off, payload + pos, sl);
        pos += sl;
    }
    return 0;
}

int redo_txn_begin(const char *db_path, uint32_t txn_id, uint32_t init_npage)
{
    return redo_append_rec(db_path, REDO_TXN_BEGIN, txn_id, 0, &init_npage,
                           sizeof(init_npage), NULL);
}

int redo_txn_commit(const char *db_path, uint32_t txn_id)
{
    return redo_append_rec(db_path, REDO_TXN_COMMIT, txn_id, 0, NULL, 0, NULL);
}

int redo_txn_abort(const char *db_path, uint32_t txn_id)
{
    return redo_append_rec(db_path, REDO_TXN_ABORT, txn_id, 0, NULL, 0, NULL);
}

int redo_txn_grow(const char *db_path, uint32_t txn_id, uint32_t grow_npage)
{
    return redo_append_rec(db_path, REDO_TXN_GROW, txn_id, 0, &grow_npage,
                           sizeof(grow_npage), NULL);
}

/* 扫描 redo 统计尚未封口（BEGIN 后无 COMMIT/ABORT）的事务数 */
static int scan_active_txns(const char *path, int *count_out)
{
    *count_out = 0;
    FILE *fp = fopen(path, "rb");
    if (fp == NULL)
    {
        return 0;
    }
    if (fseeko(fp, 0, SEEK_END) != 0)
    {
        fclose(fp);
        return 1;
    }
    long long size = (long long)ftello(fp);
    if (size < (long long)REDO_HDR_SIZE || fseeko(fp, 0, SEEK_SET) != 0)
    {
        fclose(fp);
        return 0;
    }
    redo_file_hdr_t fh;
    if (fread(&fh, sizeof(fh), 1, fp) != 1 ||
        memcmp(fh.magic, REDO_MAGIC, REDO_MAGIC_LEN) != 0 || fh.version != 1)
    {
        fclose(fp);
        return 1;
    }
    enum { SCAN_MAX_ACTIVE = 256 };
    uint32_t active[SCAN_MAX_ACTIVE];
    size_t nactive = 0;
    long long pos = (long long)REDO_HDR_SIZE;
    while (pos + (long long)REDO_REC_HDR_SIZE <= size)
    {
        if (fseeko(fp, pos, SEEK_SET) != 0)
        {
            break;
        }
        redo_rec_hdr_t rh;
        if (fread(&rh, sizeof(rh), 1, fp) != 1 ||
            memcmp(rh.magic, REC_MAGIC, 8) != 0 || rh.version != 1 ||
            rh.type < REDO_PAGE || rh.type > REDO_TXN_GROW ||
            pos + (long long)REDO_REC_HDR_SIZE + (long long)rh.len > size)
        {
            break;
        }
        if (rh.type == REDO_TXN_BEGIN)
        {
            int found = 0;
            for (size_t i = 0; i < nactive; i++)
            {
                if (active[i] == rh.txn_id)
                {
                    found = 1;
                    break;
                }
            }
            if (!found && nactive < SCAN_MAX_ACTIVE)
            {
                active[nactive++] = rh.txn_id;
            }
        }
        else if (rh.type == REDO_TXN_COMMIT || rh.type == REDO_TXN_ABORT)
        {
            for (size_t i = 0; i < nactive; i++)
            {
                if (active[i] == rh.txn_id)
                {
                    active[i] = active[nactive - 1];
                    nactive--;
                    break;
                }
            }
        }
        pos += (long long)REDO_REC_HDR_SIZE + (long long)rh.len;
    }
    fclose(fp);
    *count_out = (int)nactive;
    return 0;
}

#define REDO_CHECKPOINT_BATCH 16
#define REDO_CHECKPOINT_DIRTY_HIGH 48
#define REDO_CHECKPOINT_LOG_HIGH (1024LL * 1024LL)

static long long redo_file_size(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (fp == NULL)
    {
        return 0;
    }
    long long sz = -1;
    if (fseeko(fp, 0, SEEK_END) == 0)
    {
        sz = (long long)ftello(fp);
    }
    fclose(fp);
    return sz < 0 ? 0 : sz;
}

int redo_checkpoint(const char *db_path)
{
    if (db_path == NULL || db_path[0] == '\0')
    {
        return 1;
    }
    /* 分批刷出该库全部脏页；每批 write_page 前其 REDO_PAGE 已 fsync（WAL） */
    int remaining = 0;
    for (;;)
    {
        if (pager_flush_path_batch(db_path, REDO_CHECKPOINT_BATCH, &remaining) != 0)
        {
            return 1;
        }
        if (remaining <= 0)
        {
            break;
        }
    }
    char path[PATH_CAP];
    FILE *fp = NULL;
    redo_file_hdr_t fh;
    if (open_redo(db_path, path, &fp, &fh) != 0)
    {
        return 1;
    }
    if (fseeko(fp, 0, SEEK_END) != 0)
    {
        fclose(fp);
        return 1;
    }
    long long pos = (long long)ftello(fp);
    long long end = pos + (long long)REDO_REC_HDR_SIZE;
    uint64_t cp_lsn = fh.base_lsn + (uint64_t)(end - (long long)REDO_HDR_SIZE);

    redo_rec_hdr_t rh;
    memset(&rh, 0, sizeof(rh));
    memcpy(rh.magic, REC_MAGIC, 8);
    rh.version = 1;
    rh.type = REDO_CHECKPOINT;
    rh.len = 0;
    rh.txn_id = 0;
    rh.lsn = cp_lsn;
    rh.off = 0;
    if (fwrite(&rh, sizeof(rh), 1, fp) != 1 || fflush(fp) != 0 || file_fsync(fp) != 0)
    {
        fclose(fp);
        return 1;
    }
    fclose(fp);

    int active = 0;
    if (scan_active_txns(path, &active) != 0)
    {
        return 1;
    }
    if (active > 0)
    {
        /* 有活动事务：只留检查点记录，不压缩也不清 undo */
        return 0;
    }
    if (pager_dirty_count(db_path) > 0)
    {
        /* 仍有未刷出脏页：保留 redo 差异链，不能截断日志 */
        return 0;
    }

    /* 压缩：新文件头 base_lsn = 检查点 LSN，截断到 32B；写临时文件原子替换 */
    char tmp[PATH_CAP + 8];
    if (make_tmp_path(path, tmp, sizeof(tmp)) != 0)
    {
        return 1;
    }
    FILE *tf = fopen(tmp, "wb");
    if (tf == NULL)
    {
        perror("创建 redo 压缩临时文件失败");
        return 1;
    }
    if (write_file_header(tf, cp_lsn) != 0 || fflush(tf) != 0 || file_fsync(tf) != 0)
    {
        fclose(tf);
        remove(tmp);
        return 1;
    }
    fclose(tf);
    if (file_replace(tmp, path) != 0)
    {
        perror("替换 redo 日志失败");
        remove(tmp);
        return 1;
    }
    return undo_reset(db_path);
}

int redo_maybe_checkpoint(const char *db_path)
{
    if (db_path == NULL || db_path[0] == '\0')
    {
        return 1;
    }
    int dirty = pager_dirty_count(db_path);
    char path[PATH_CAP];
    derive_redo_path(db_path, path, sizeof(path));
    long long rsz = redo_file_size(path);
    if (dirty < REDO_CHECKPOINT_DIRTY_HIGH && rsz < REDO_CHECKPOINT_LOG_HIGH)
    {
        return 0; /* 未到阈值：COMMIT/自动提交不刷数据页 */
    }
    int active = 0;
    if (scan_active_txns(path, &active) == 0 && active > 0)
    {
        return 0; /* 有活动事务时不做会刷全库脏页的 checkpoint */
    }
    return redo_checkpoint(db_path);
}

int redo_reset_db(const char *db_path)
{
    if (db_path == NULL || db_path[0] == '\0')
    {
        return 1;
    }
    char path[PATH_CAP];
    derive_redo_path(db_path, path, sizeof(path));
    FILE *fp = fopen(path, "wb");
    if (fp == NULL)
    {
        perror("重置 redo 日志失败");
        return 1;
    }
    if (write_file_header(fp, 0) != 0 || fflush(fp) != 0 || file_fsync(fp) != 0)
    {
        fclose(fp);
        return 1;
    }
    fclose(fp);
    return undo_reset(db_path);
}

typedef struct
{
    uint32_t txn_id;
    uint32_t npage;
    uint32_t grow_npage;
    int grew;
    int committed;
    int aborted;
} rec_inst_t;

typedef struct
{
    uint32_t page_no;
    uint32_t len;
    int inst; /* -1 表示自动提交（txn_id=0） */
    uint64_t lsn;
    long long payload_off;
} rec_page_t;

int redo_recover(const char *db_path)
{
    if (db_path == NULL || db_path[0] == '\0')
    {
        return 1;
    }
    char path[PATH_CAP];
    derive_redo_path(db_path, path, sizeof(path));
    FILE *rf = fopen(path, "rb");
    if (rf == NULL)
    {
        return 0; /* 没有 redo 日志：正常关闭后的库 */
    }
    if (fseeko(rf, 0, SEEK_END) != 0)
    {
        fclose(rf);
        return 1;
    }
    long long size = (long long)ftello(rf);
    redo_file_hdr_t fh;
    if (size < (long long)REDO_HDR_SIZE || fseeko(rf, 0, SEEK_SET) != 0 ||
        fread(&fh, sizeof(fh), 1, rf) != 1 ||
        memcmp(fh.magic, REDO_MAGIC, REDO_MAGIC_LEN) != 0 || fh.version != 1)
    {
        fprintf(stderr, "redo 日志文件头损坏\n");
        fclose(rf);
        return 1;
    }

    rec_inst_t *insts = NULL;
    size_t ninst = 0, capinst = 0;
    rec_page_t *pages = NULL;
    size_t npages = 0, cappages = 0;
    int rc_ok = 0;

    long long pos = (long long)REDO_HDR_SIZE;
    while (pos + (long long)REDO_REC_HDR_SIZE <= size)
    {
        if (fseeko(rf, pos, SEEK_SET) != 0)
        {
            break;
        }
        redo_rec_hdr_t rh;
        if (fread(&rh, sizeof(rh), 1, rf) != 1 ||
            memcmp(rh.magic, REC_MAGIC, 8) != 0 || rh.version != 1 ||
            rh.type < REDO_PAGE || rh.type > REDO_TXN_GROW ||
            pos + (long long)REDO_REC_HDR_SIZE + (long long)rh.len > size)
        {
            break; /* 尾部半条记录：忽略 */
        }
        long long rec_end = pos + (long long)REDO_REC_HDR_SIZE + (long long)rh.len;
        uint64_t expect = fh.base_lsn + (uint64_t)(rec_end - (long long)REDO_HDR_SIZE);
        if (rh.lsn != expect)
        {
            break;
        }
        if (rh.type == REDO_TXN_BEGIN)
        {
            uint32_t npage = 0;
            if (rh.len >= sizeof(npage))
            {
                if (fseeko(rf, pos + (long long)REDO_REC_HDR_SIZE, SEEK_SET) != 0 ||
                    fread(&npage, sizeof(npage), 1, rf) != 1)
                {
                    break;
                }
            }
            if (ninst == capinst)
            {
                size_t ncap = capinst == 0 ? 16 : capinst * 2;
                rec_inst_t *g = (rec_inst_t *)realloc(insts, ncap * sizeof(*g));
                if (g == NULL)
                {
                    rc_ok = 1;
                    break;
                }
                insts = g;
                capinst = ncap;
            }
            insts[ninst].txn_id = rh.txn_id;
            insts[ninst].npage = npage;
            insts[ninst].grow_npage = 0;
            insts[ninst].grew = 0;
            insts[ninst].committed = 0;
            insts[ninst].aborted = 0;
            ninst++;
        }
        else if (rh.type == REDO_TXN_COMMIT || rh.type == REDO_TXN_ABORT)
        {
            /* 多活动事务：按 txn_id 找最近的同类实例，不假设只有一个 open 事务 */
            for (size_t i = ninst; i > 0; i--)
            {
                rec_inst_t *inst = &insts[i - 1];
                if (inst->txn_id == rh.txn_id && !inst->committed && !inst->aborted)
                {
                    if (rh.type == REDO_TXN_COMMIT)
                    {
                        inst->committed = 1;
                    }
                    else
                    {
                        inst->aborted = 1;
                    }
                    break;
                }
            }
        }
        else if (rh.type == REDO_TXN_GROW)
        {
            uint32_t grow_npage = 0;
            if (rh.len >= sizeof(grow_npage) &&
                fseeko(rf, pos + (long long)REDO_REC_HDR_SIZE, SEEK_SET) == 0 &&
                fread(&grow_npage, sizeof(grow_npage), 1, rf) == 1)
            {
                for (size_t i = ninst; i > 0; i--)
                {
                    if (insts[i - 1].txn_id == rh.txn_id &&
                        !insts[i - 1].committed && !insts[i - 1].aborted)
                    {
                        insts[i - 1].grow_npage = grow_npage;
                        insts[i - 1].grew = 1;
                        break;
                    }
                }
            }
        }
        else if (rh.type == REDO_PAGE)
        {
            if (rh.off % PAGE_SIZE != 0)
            {
                rc_ok = 1;
                break;
            }
            if (npages == cappages)
            {
                size_t ncap = cappages == 0 ? 64 : cappages * 2;
                rec_page_t *g = (rec_page_t *)realloc(pages, ncap * sizeof(*g));
                if (g == NULL)
                {
                    rc_ok = 1;
                    break;
                }
                pages = g;
                cappages = ncap;
            }
            rec_page_t *p = &pages[npages++];
            p->page_no = (uint32_t)(rh.off / PAGE_SIZE);
            p->len = rh.len;
            p->lsn = rh.lsn;
            p->payload_off = pos + (long long)REDO_REC_HDR_SIZE;
            p->inst = -1;
            if (rh.txn_id != 0)
            {
                for (size_t i = ninst; i > 0; i--)
                {
                    if (insts[i - 1].txn_id == rh.txn_id)
                    {
                        p->inst = (int)(i - 1);
                        break;
                    }
                }
            }
        }
        pos = rec_end;
    }

    if (rc_ok != 0)
    {
        free(insts);
        free(pages);
        fclose(rf);
        return 1;
    }

    /* 1. 重做已提交事务（以及自动提交语句）的物理页差异 */
    FILE *dbf = fopen(db_path, "r+b");
    if (dbf == NULL)
    {
        perror("恢复时打开数据文件失败");
        free(insts);
        free(pages);
        fclose(rf);
        return 1;
    }
    int applied = 0;
    for (size_t i = 0; i < npages; i++)
    {
        rec_page_t *p = &pages[i];
        if (p->inst >= 0 && !insts[p->inst].committed)
        {
            continue;
        }
        unsigned char page[PAGE_SIZE];
        memset(page, 0, sizeof(page));
        long long off = (long long)p->page_no * (long long)PAGE_SIZE;
        if (fseeko(dbf, off, SEEK_SET) != 0)
        {
            rc_ok = 1;
            break;
        }
        size_t got = fread(page, 1, PAGE_SIZE, dbf);
        int need_write = 0;
        if (got < PAGE_SIZE)
        {
            need_write = 1; /* 页被扩展到文件尾之外：按零页补 */
        }
        else
        {
            page_hdr_t *ph = page_hdr(page);
            if (p->lsn > ph->page_lsn)
            {
                need_write = 1;
            }
        }
        if (!need_write)
        {
            continue;
        }
        unsigned char *payload = (unsigned char *)malloc(p->len > 0 ? p->len : 1);
        if (payload == NULL)
        {
            rc_ok = 1;
            break;
        }
        if (p->len > 0 &&
            (fseeko(rf, p->payload_off, SEEK_SET) != 0 ||
             fread(payload, 1, p->len, rf) != p->len))
        {
            free(payload);
            rc_ok = 1;
            break;
        }
        if (apply_page_diff(page, payload, p->len) != 0)
        {
            free(payload);
            rc_ok = 1;
            break;
        }
        free(payload);
        page_hdr_t *ph = page_hdr(page);
        ph->page_lsn = p->lsn;
        ph->checksum = page_checksum(page);
        if (fseeko(dbf, off, SEEK_SET) != 0 ||
            fwrite(page, PAGE_SIZE, 1, dbf) != 1)
        {
            rc_ok = 1;
            break;
        }
        applied++;
    }
    if (rc_ok == 0 && fflush(dbf) != 0)
    {
        rc_ok = 1;
    }
    if (rc_ok == 0 && file_fsync(dbf) != 0)
    {
        rc_ok = 1;
    }
    fclose(rf);
    rf = NULL;
    free(pages);
    pages = NULL;
    if (rc_ok != 0)
    {
        fclose(dbf);
        free(insts);
        return 1;
    }

    /* 2. 未提交事务：用 undo 前像整页还原，并截断确实由未提交事务扩展出的页，再补 ABORT */
    size_t nuncommitted = 0;
    uint32_t trunc_npage = 0;
    for (size_t i = 0; i < ninst; i++)
    {
        if (!insts[i].committed && !insts[i].aborted)
        {
            nuncommitted++;
            if (insts[i].grew && insts[i].grow_npage > 0 &&
                (trunc_npage == 0 || insts[i].grow_npage < trunc_npage))
            {
                trunc_npage = insts[i].grow_npage;
            }
        }
    }
    if (nuncommitted > 0)
    {
        char upath[PATH_CAP];
        derive_undo_path(db_path, upath, sizeof(upath));
        FILE *uf = fopen(upath, "rb");
        if (uf != NULL)
        {
            if (fseeko(uf, 0, SEEK_END) != 0)
            {
                rc_ok = 1;
            }
            long long usize = (rc_ok == 0) ? (long long)ftello(uf) : 0;
            if (rc_ok == 0 && usize >= (long long)UNDO_HDR_SIZE &&
                fseeko(uf, 0, SEEK_SET) == 0)
            {
                char magic[UNDO_MAGIC_LEN];
                if (fread(magic, 1, UNDO_MAGIC_LEN, uf) != UNDO_MAGIC_LEN ||
                    memcmp(magic, UNDO_MAGIC, UNDO_MAGIC_LEN) != 0)
                {
                    rc_ok = 1;
                }
            }
            /* 两遍扫描：先整页前像（UNDO_PAGE），再行片段前像（UNDO_ROW）；
             * 同一事务可能先改行后做整页结构写，最后应用行前像才能恢复正确旧值。 */
            unsigned char image[PAGE_SIZE];
            for (int pass = 0; pass < 2 && rc_ok == 0; pass++)
            {
                long long upos = (long long)UNDO_HDR_SIZE;
                unsigned char payload[PAGE_SIZE];
                while (rc_ok == 0 && upos + (long long)UNDO_REC_HDR_SIZE <= usize)
                {
                    if (fseeko(uf, upos, SEEK_SET) != 0)
                    {
                        rc_ok = 1;
                        break;
                    }
                    undo_rec_t rec;
                    if (fread(&rec, sizeof(rec), 1, uf) != 1)
                    {
                        break;
                    }
                    int want = (pass == 0) ? (int)UNDO_PAGE : (int)UNDO_ROW;
                    if ((int)rec.type != want || rec.len == 0 || rec.len > PAGE_SIZE ||
                        upos + (long long)UNDO_REC_HDR_SIZE + (long long)rec.len > usize)
                    {
                        break;
                    }
                    if (fread(payload, 1, rec.len, uf) != rec.len)
                    {
                        break;
                    }
                    upos += (long long)UNDO_REC_HDR_SIZE + (long long)rec.len;
                    if ((int)rec.type == (int)UNDO_PAGE && rec.len != PAGE_SIZE)
                    {
                        continue;
                    }
                    int belongs = 0;
                    int skip_new_page = 0;
                    for (size_t i = 0; i < ninst; i++)
                    {
                        if (!insts[i].committed && !insts[i].aborted &&
                            insts[i].txn_id == rec.txn_id)
                        {
                            belongs = 1;
                            if (insts[i].grew && rec.page_no >= insts[i].grow_npage)
                            {
                                skip_new_page = 1; /* 该事务新分配的页交给截断 */
                            }
                            break;
                        }
                    }
                    if (!belongs || skip_new_page)
                    {
                        continue;
                    }
                    long long off = (long long)rec.page_no * (long long)PAGE_SIZE;
                    if ((int)rec.type == (int)UNDO_PAGE)
                    {
                        if (fseeko(dbf, off, SEEK_SET) != 0 ||
                            fwrite(payload, PAGE_SIZE, 1, dbf) != 1)
                        {
                            rc_ok = 1;
                            break;
                        }
                    }
                    else
                    {
                        if (rec.lsn + rec.len > PAGE_SIZE)
                        {
                            continue;
                        }
                        if (fseeko(dbf, off, SEEK_SET) != 0 ||
                            fread(image, 1, PAGE_SIZE, dbf) != PAGE_SIZE)
                        {
                            rc_ok = 1;
                            break;
                        }
                        memcpy(image + rec.lsn, payload, rec.len);
                        page_hdr_t *ph = page_hdr(image);
                        ph->checksum = page_checksum(image);
                        if (fseeko(dbf, off, SEEK_SET) != 0 ||
                            fwrite(image, PAGE_SIZE, 1, dbf) != 1)
                        {
                            rc_ok = 1;
                            break;
                        }
                    }
                }
            }
            fclose(uf);
        }
        if (rc_ok == 0 && fflush(dbf) != 0)
        {
            rc_ok = 1;
        }
        if (rc_ok == 0 && file_fsync(dbf) != 0)
        {
            rc_ok = 1;
        }
        fclose(dbf);
        dbf = NULL;
        if (rc_ok == 0 && trunc_npage > 0)
        {
            if (db_truncate_pages(db_path, trunc_npage) != 0)
            {
                rc_ok = 1;
            }
        }
        if (rc_ok == 0)
        {
            /* 还原 + 截断 + fsync 都完成后才写 ABORT，保证重入安全 */
            for (size_t i = 0; i < ninst; i++)
            {
                if (!insts[i].committed && !insts[i].aborted)
                {
                    if (redo_txn_abort(db_path, insts[i].txn_id) != 0)
                    {
                        rc_ok = 1;
                        break;
                    }
                }
            }
        }
    }
    else if (dbf != NULL)
    {
        fclose(dbf);
        dbf = NULL;
    }

    if (rc_ok == 0)
    {
        if (redo_checkpoint(db_path) != 0)
        {
            rc_ok = 1;
        }
    }

    if (rc_ok == 0)
    {
        fprintf(stderr, "Redo 恢复: 重放 %d 页, 回滚 %u 个未提交事务\n",
                applied, (unsigned)nuncommitted);
    }
    free(insts);
    return rc_ok;
}