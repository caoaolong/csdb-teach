#define _POSIX_C_SOURCE 200809L /* getline / fseeko 需要 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "engine.h"
#include "import.h"
#include "pager.h"
#include "record.h"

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

int import_csv(const char *csv_path, const char *db_path)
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

    pager_t *pg = pager_create(tmp_path);
    if (pg == NULL)
    {
        perror("创建临时库失败");
        fclose(fp);
        return 1;
    }

    /* 先占位头，行数扫完再回填 */
    db_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, DB_MAGIC, DB_MAGIC_LEN);
    hdr.version = DB_VERSION;
    hdr.row_size = (uint32_t)sizeof(student_t);
    hdr.row_count = 0;
    hdr.free_head = 0;
    if (db_header_store(pg, &hdr) != 0)
    {
        fprintf(stderr, "写入文件头失败\n");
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
    uint64_t count = 0;
    char v[256];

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
                    free(line);
                    fclose(fp);
                    pager_close(pg);
                    remove(tmp_path);
                    return 1;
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
        if (!parse_id(v, &id))
        {
            continue; /* 跳过非数字 ID 行，与建索引一致 */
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

        uint32_t rpp = db_rows_per_page(sizeof(student_t));
        if (rpp > 0 && count % rpp == 0)
        {
            uint32_t page_no = 1u + (uint32_t)(count / rpp);
            if (pager_format_page(pg, page_no, PAGE_TYPE_DATA,
                                  CSDB_TABLE_STUDENTS, 0, 0) != 0)
            {
                fprintf(stderr, "格式化数据页失败\n");
                free(line);
                fclose(fp);
                pager_close(pg);
                remove(tmp_path);
                return 1;
            }
        }
        long long off = db_row_offset(count, sizeof(student_t));
        if (off < 0 || pager_write(pg, off, &r, sizeof(r)) != 0)
        {
            fprintf(stderr, "写入记录失败\n");
            free(line);
            fclose(fp);
            pager_close(pg);
            remove(tmp_path);
            return 1;
        }
        count++;
    }
    free(line);
    fclose(fp);

    /* 回填每页槽数与行数 */
    {
        uint32_t rpp = db_rows_per_page(sizeof(student_t));
        uint32_t data_pages = db_data_page_count(count, sizeof(student_t));
        for (uint32_t p = 0; p < data_pages; p++)
        {
            uint64_t remain = count - (uint64_t)p * rpp;
            uint16_t slots = (uint16_t)(remain > rpp ? rpp : remain);
            if (pager_set_slot_count(pg, 1u + p, slots) != 0)
            {
                fprintf(stderr, "回填页头失败\n");
                pager_close(pg);
                remove(tmp_path);
                return 1;
            }
        }
    }
    hdr.row_count = count;
    if (db_header_store(pg, &hdr) != 0 || pager_flush(pg) != 0)
    {
        fprintf(stderr, "回填文件头失败\n");
        pager_close(pg);
        remove(tmp_path);
        return 1;
    }
    pager_close(pg);

    if (file_replace(tmp_path, db_path) != 0)
    {
        perror("原子替换失败");
        remove(tmp_path);
        return 1;
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000.0 +
                        (t1.tv_nsec - t0.tv_nsec) / 1e6;
    fprintf(stderr, "已导入: %s (共 %llu 行, 每行 %u 字节, 页大小 %u)\n",
            db_path, (unsigned long long)count, (unsigned)sizeof(student_t),
            (unsigned)PAGE_SIZE);
    fprintf(stderr, "导入用时: %.3f ms\n", elapsed_ms);
    return 0;
}
