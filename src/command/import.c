#define _POSIX_C_SOURCE 200809L /* getline / fseeko 需要 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "btree.h"
#include "catalog.h"
#include "engine.h"
#include "import.h"
#include "page.h"
#include "pager.h"
#include "record.h"
#include "redo.h"

/* 期望列（按 CSV 列序无关，靠表头名定位） */
static const char *WANT[] = {
    "id", "student_no", "name", "gender", "age",
    "major", "grade", "course", "score", "email", "phone",
};
#define NCOL (sizeof(WANT) / sizeof(WANT[0]))

static void set_text(char *dst, size_t cap, const char *v)
{
    strncpy(dst, v, cap - 1);
    dst[cap - 1] = '\0';
}

static int32_t to_i32(const char *v)
{
    char *end = NULL;
    long x = strtol(v, &end, 10);
    if (end == v || *end != '\0')
    {
        return 0; /* 脏数据归零，import 只保证不断行 */
    }
    return (int32_t)x;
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

/* 条目数组：1M 行约 16MB，一次性排序后批量建树 */
typedef struct
{
    idx_rec_t *v;
    size_t n;
    size_t cap;
} rec_vec_t;

static int vec_push(rec_vec_t *a, idx_rec_t r)
{
    if (a->n == a->cap)
    {
        size_t ncap = (a->cap == 0) ? 1024 : a->cap * 2;
        idx_rec_t *g = (idx_rec_t *)realloc(a->v, ncap * sizeof(idx_rec_t));
        if (g == NULL)
        {
            return -1;
        }
        a->v = g;
        a->cap = ncap;
    }
    a->v[a->n++] = r;
    return 0;
}

int import_csv(const char *csv_path, const char *db_path)
{
    return import_csv_table(csv_path, db_path, "students");
}

int import_csv_table(const char *csv_path, const char *db_path, const char *table_name)
{
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    FILE *fp = fopen(csv_path, "rb");
    if (!fp)
    {
        perror("打开文件失败");
        return 1;
    }

    char tmp_path[TMP_CAP];
    if (make_tmp_path(db_path, tmp_path, sizeof(tmp_path)) != 0)
    {
        fprintf(stderr, "路径过长\n");
        fclose(fp);
        return 1;
    }

    /* 库已存在（v4）：直接打开并追加表；否则新建临时库 */
    int append = 0;
    pager_t *pg = pager_open(db_path, 1);
    if (pg != NULL)
    {
        db_lib_t probe;
        if (db_lib_load(pg, &probe) == 0)
        {
            append = 1;
        }
        else
        {
            pager_close(pg);
            pg = NULL;
        }
    }
    /* import 整库重建后原子替换（或追加建表）：期间不逐页写 redo，成功后统一封口/重置日志 */
    if (!append)
    {
        pg = pager_create(tmp_path);
        if (pg == NULL)
        {
            perror("创建临时库失败");
            fclose(fp);
            return 1;
        }
        pager_disable_redo(pg);
    }
    else
    {
        pager_disable_redo(pg);
    }

    /* page 0：库头；表元数据单独一页（v4 多表目录） */
    db_lib_t lib;
    if ((append ? db_lib_load(pg, &lib) : db_lib_init(pg)) != 0 ||
        (append == 0 && db_lib_load(pg, &lib) != 0))
    {
        fprintf(stderr, "写入库头失败\n");
        pager_close(pg);
        fclose(fp);
        if (!append)
        {
            remove(tmp_path);
        }
        return 1;
    }
    db_table_t tbl;
    int crc = db_table_create(pg, &lib, table_name, &tbl);
    if (crc != 0)
    {
        fprintf(stderr, "%s\n", crc == 1 ? "表已存在" : "建表失败");
        pager_close(pg);
        fclose(fp);
        if (!append)
        {
            remove(tmp_path);
        }
        return 1;
    }
    db_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, TBL_MAGIC, DB_MAGIC_LEN);
    hdr.version = DB_TABLE_VERSION;
    hdr.row_size = (uint32_t)sizeof(student_t);
    hdr.row_count = 0;
    hdr.data_first = 0;
    hdr.data_last = 0;
    hdr.index_root = 0;
    hdr.index_height = 0;
    hdr.free_slot_head = 0;
    hdr.free_page_head = 0;
    hdr.meta_page = tbl.hdr.meta_page;

    if (db_header_store(pg, &hdr) != 0)
    {
        fprintf(stderr, "写入表元数据失败\n");
        pager_close(pg);
        fclose(fp);
        remove(tmp_path);
        return 1;
    }

    char *line = NULL;
    size_t len = 0;
    ssize_t nread;
    long lineno = 0;
    size_t col[NCOL];
    int have_col = 0;
    uint64_t count = 0;    /* 已分配槽数（含墓碑） */
    uint32_t cur_page = 0; /* 当前数据页 */
    uint32_t cur_slot = 0;
    uint32_t rpp = db_rows_per_page((uint32_t)sizeof(student_t));
    char v[256];
    rec_vec_t vec;
    memset(&vec, 0, sizeof(vec));
    int rc = 1;

    while ((nread = getline(&line, &len, fp)) != -1)
    {
        lineno++;
        size_t llen = (size_t)nread;
        const char *body = skip_bom(line, llen, lineno == 1);
        llen -= (size_t)(body - line);

        if (lineno == 1)
        {
            /* 表头定位每一列 */
            for (size_t c = 0; c < NCOL; c++)
            {
                col[c] = (size_t)-1;
            }
            for (size_t c = 0;; c++)
            {
                if (!csv_value(body, llen, c, v, sizeof(v)))
                {
                    break;
                }
                for (size_t k = 0; k < NCOL; k++)
                {
                    if (strcmp(v, WANT[k]) == 0)
                    {
                        col[k] = c;
                    }
                }
            }
            for (size_t k = 0; k < NCOL; k++)
            {
                if (col[k] == (size_t)-1)
                {
                    fprintf(stderr, "表头缺少列: %s\n", WANT[k]);
                    goto done;
                }
            }
            have_col = 1;
            continue;
        }
        if (!have_col || llen == 0 || body[0] == '\r' || body[0] == '\n')
        {
            continue; /* 空行跳过 */
        }
        if (!csv_value(body, llen, col[0], v, sizeof(v)))
        {
            continue;
        }
        int64_t id = 0;
        if (!parse_id(v, &id) || id <= 0)
        {
            continue; /* 跳过非数字 / 非正 ID（<=0 与墓碑哨兵冲突） */
        }

        student_t r;
        memset(&r, 0, sizeof(r));
        r.id = id;
        if (csv_value(body, llen, col[1], v, sizeof(v)))
        {
            set_text(r.student_no, sizeof(r.student_no), v);
        }
        if (csv_value(body, llen, col[2], v, sizeof(v)))
        {
            set_text(r.name, sizeof(r.name), v);
        }
        if (csv_value(body, llen, col[3], v, sizeof(v)))
        {
            set_text(r.gender, sizeof(r.gender), v);
        }
        if (csv_value(body, llen, col[4], v, sizeof(v)))
        {
            r.age = to_i32(v);
        }
        if (csv_value(body, llen, col[5], v, sizeof(v)))
        {
            set_text(r.major, sizeof(r.major), v);
        }
        if (csv_value(body, llen, col[6], v, sizeof(v)))
        {
            set_text(r.grade, sizeof(r.grade), v);
        }
        if (csv_value(body, llen, col[7], v, sizeof(v)))
        {
            set_text(r.course, sizeof(r.course), v);
        }
        if (csv_value(body, llen, col[8], v, sizeof(v)))
        {
            r.score = to_i32(v);
        }
        if (csv_value(body, llen, col[9], v, sizeof(v)))
        {
            set_text(r.email, sizeof(r.email), v);
        }
        if (csv_value(body, llen, col[10], v, sizeof(v)))
        {
            set_text(r.phone, sizeof(r.phone), v);
        }

        /* 当前页写满就新开一页，数据页靠 prev/next 串成全表扫描链 */
        if (cur_page == 0 || cur_slot >= rpp)
        {
            if (db_data_page_new(pg, &hdr, &cur_page) != 0)
            {
                fprintf(stderr, "分配数据页失败\n");
                goto done;
            }
            cur_slot = 0;
        }
        long long off = db_slot_to_off(cur_page, (uint16_t)cur_slot, sizeof(student_t));
        if (off < 0 || pager_write(pg, off, &r, sizeof(r)) != 0)
        {
            fprintf(stderr, "写入记录失败\n");
            goto done;
        }
        /* 页头 n_slots 是"已用槽数"，全表扫描靠它决定读几行 */
        {
            unsigned char *pp = NULL;
            if (pager_get(pg, cur_page, &pp) != 0)
            {
                fprintf(stderr, "读数据页失败\n");
                goto done;
            }
            page_hdr(pp)->n_slots = (uint16_t)(cur_slot + 1);
            if (pager_mark_dirty(pg, cur_page) != 0)
            {
                fprintf(stderr, "标记数据页失败\n");
                goto done;
            }
        }
        idx_rec_t e;
        e.key = id;
        e.page = cur_page;
        e.slot = (uint16_t)cur_slot;
        e.pad = 0;
        if (vec_push(&vec, e) != 0)
        {
            fprintf(stderr, "内存不足\n");
            goto done;
        }
        cur_slot++;
        count++;
    }

    /* 按 id 排序后批量建树；重复 id 留一条，其余槽位写成墓碑退回空闲链 */
    if (vec.n > 1)
    {
        qsort(vec.v, vec.n, sizeof(idx_rec_t), cmp_rec);
    }
    size_t uniq = 0;
    size_t dup = 0;
    for (size_t i = 0; i < vec.n; i++)
    {
        if (uniq > 0 && vec.v[i].key == vec.v[uniq - 1].key)
        {
            int64_t tomb = TOMBSTONE_ID;
            long long off = db_slot_to_off(vec.v[i].page, vec.v[i].slot, sizeof(student_t));
            if (off < 0 || pager_write(pg, off, &tomb, sizeof(tomb)) != 0 ||
                db_free_push(pg, &hdr, off) != 0)
            {
                fprintf(stderr, "处理重复 ID 失败: %lld\n", (long long)vec.v[i].key);
                goto done;
            }
            dup++;
            continue;
        }
        vec.v[uniq++] = vec.v[i];
    }

    hdr.row_count = count;
    if (btree_build(pg, &hdr, vec.v, uniq) != 0)
    {
        fprintf(stderr, "构建索引失败\n");
        goto done;
    }
    if (pager_flush(pg) != 0)
    {
        fprintf(stderr, "刷盘失败\n");
        goto done;
    }
    rc = 0;

done:
    free(line);
    free(vec.v);
    fclose(fp);
    pager_close(pg);
    if (rc != 0)
    {
        if (!append)
        {
            remove(tmp_path);
        }
        return 1;
    }
    if (!append && file_replace(tmp_path, db_path) != 0)
    {
        perror("原子替换失败");
        remove(tmp_path);
        return 1;
    }
    if (append)
    {
        /* 追加表已直接刷盘：压缩既有 redo 并封口 */
        (void)redo_checkpoint(db_path);
    }
    else
    {
        /* 新库覆盖了旧文件：丢弃临时库日志并重置最终库的 redo/undo */
        char tr[PATH_CAP], tu[PATH_CAP];
        derive_redo_path(tmp_path, tr, sizeof(tr));
        derive_undo_path(tmp_path, tu, sizeof(tu));
        remove(tr);
        remove(tu);
        if (redo_reset_db(db_path) != 0)
        {
            fprintf(stderr, "重置日志失败\n");
            return 1;
        }
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000.0 +
                        (t1.tv_nsec - t0.tv_nsec) / 1e6;
    fprintf(stderr, "已导入: %s 表 %s (共 %llu 行, 每行 %u 字节, 每页 %u 行, 页大小 %u)\n",
            db_path, table_name, (unsigned long long)count, (unsigned)sizeof(student_t),
            (unsigned)rpp, (unsigned)PAGE_SIZE);
    if (dup > 0)
    {
        fprintf(stderr, "重复 ID 已置墓碑: %llu 条\n", (unsigned long long)dup);
    }
    fprintf(stderr, "索引: 根页 %u, 树高 %u, 叶页 %u\n",
            hdr.index_root, hdr.index_height, (unsigned)((uniq + IDX_REC_CAP - 1) / IDX_REC_CAP));
    fprintf(stderr, "导入用时: %.3f ms\n", elapsed_ms);
    return 0;
}
