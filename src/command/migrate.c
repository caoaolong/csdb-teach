#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"
#include "import.h"
#include "migrate.h"

#define OLD_PAGE_SIZE 4096u
#define OLD_PAGE_HEADER 32u
#define V3_ROW_SIZE 280u

static int read_at(FILE *fp, long long off, void *buf, size_t len)
{
    /* Windows 下 _FILE_OFFSET_BITS 未启用 fseeko，用 fseek（测试库均 <2GB） */
    if (fseek(fp, (long)off, SEEK_SET) != 0)
    {
        return -1;
    }
    return (fread(buf, 1, len, fp) == len) ? 0 : -1;
}

int csdb_file_kind(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (fp == NULL)
    {
        return -1;
    }
    unsigned char b[48];
    size_t n = fread(b, 1, sizeof(b), fp);
    fclose(fp);
    if (n < 48)
    {
        return -1;
    }
    if (memcmp(b + 32, "CSDBD003", 8) == 0 && b[40] == 3 && b[44] == 0x18 && b[45] == 0x01)
    {
        return 1;
    }
    if (memcmp(b + 32, "CSDBD004", 8) == 0)
    {
        return 2;
    }
    if (n >= 48 && memcmp(b + 40, "CSDBD004", 8) == 0)
    {
        return 0;
    }
    return -1;
}

/* 从 src 路径推导同名 .csv 路径（students.csdb -> students.csv） */
static int sibling_csv_path(const char *src, char *out, size_t cap)
{
    snprintf(out, cap, "%s", src);
    size_t n = strlen(out);
    if (n >= 5 && strcmp(out + n - 5, ".csdb") == 0)
    {
        out[n - 5] = '\0';
    }
    if (strlen(out) + 5 >= cap)
    {
        return -1;
    }
    strcat(out, ".csv");
    FILE *fp = fopen(out, "rb");
    if (fp == NULL)
    {
        return -1;
    }
    fclose(fp);
    return 0;
}

int migrate_v3_to_v4(const char *src, const char *dst, char *err, size_t errcap)
{
    FILE *fp = fopen(src, "rb");
    if (fp == NULL)
    {
        snprintf(err, errcap, "无法打开源文件: %s", src);
        return 1;
    }
    unsigned char page0[OLD_PAGE_SIZE];
    if (read_at(fp, 0, page0, sizeof(page0)) != 0)
    {
        fclose(fp);
        snprintf(err, errcap, "读取 v3 首页失败");
        return 1;
    }
    if (memcmp(page0 + OLD_PAGE_HEADER, "CSDBD003", 8) != 0)
    {
        fclose(fp);
        snprintf(err, errcap, "不是 CSDBD003 格式的 v3 数据文件");
        return 1;
    }
    uint32_t version = 0;
    uint32_t row_size = 0;
    uint32_t data_first = 0;
    memcpy(&version, page0 + OLD_PAGE_HEADER + 8, 4);
    memcpy(&row_size, page0 + OLD_PAGE_HEADER + 12, 4);
    memcpy(&data_first, page0 + OLD_PAGE_HEADER + 24, 4);
    if (version != 3 || row_size != V3_ROW_SIZE)
    {
        fclose(fp);
        snprintf(err, errcap, "v3 头字段不支持：version=%u row_size=%u", version, row_size);
        return 1;
    }

    char tmp_csv[1200];
    if (snprintf(tmp_csv, sizeof(tmp_csv), "%s.v3tmp.csv", dst) >= (int)sizeof(tmp_csv))
    {
        fclose(fp);
        snprintf(err, errcap, "目标路径过长");
        return 1;
    }
    FILE *cf = fopen(tmp_csv, "wb");
    if (cf == NULL)
    {
        fclose(fp);
        snprintf(err, errcap, "无法创建临时 CSV: %s", tmp_csv);
        return 1;
    }
    fputs("id,student_no,name,gender,age,major,grade,course,score,email,phone\n", cf);

    uint32_t page_no = data_first;
    uint32_t guard = 0;
    long long nrows = 0;
    unsigned char page[OLD_PAGE_SIZE];
    char cell[256];
    while (page_no != 0)
    {
        if (++guard > 100000u)
        {
            fclose(cf);
            fclose(fp);
            remove(tmp_csv);
            snprintf(err, errcap, "v3 数据页链异常（循环）");
            return 1;
        }
        if (read_at(fp, (long long)page_no * OLD_PAGE_SIZE, page, sizeof(page)) != 0)
        {
            fclose(cf);
            fclose(fp);
            remove(tmp_csv);
            snprintf(err, errcap, "读取 v3 数据页 %u 失败", page_no);
            return 1;
        }
        uint16_t page_type = 0;
        uint16_t n_slots = 0;
        uint32_t next_page = 0;
        memcpy(&page_type, page + 4, 2);
        memcpy(&n_slots, page + 8, 2);
        memcpy(&next_page, page + 20, 4);
        if (page_type != 2u || n_slots > (OLD_PAGE_SIZE - OLD_PAGE_HEADER) / V3_ROW_SIZE)
        {
            fclose(cf);
            fclose(fp);
            remove(tmp_csv);
            snprintf(err, errcap, "v3 数据页 %u 页头损坏", page_no);
            return 1;
        }
        for (uint32_t s = 0; s < n_slots; s++)
        {
            const unsigned char *row = page + OLD_PAGE_HEADER + (size_t)s * V3_ROW_SIZE;
            int64_t id = 0;
            memcpy(&id, row, 8);
            if (id <= 0)
            {
                continue; /* 已删除槽位 */
            }
            int32_t age = 0, score = 0;
            memcpy(&age, row + 96, 4);
            memcpy(&score, row + 180, 4);
            fprintf(cf, "%lld,", (long long)id);
            {
                const size_t off[8] = {8, 24, 88, 100, 132, 148, 184, 248};
                const size_t len[8] = {16, 64, 8, 32, 16, 32, 64, 32};
                for (int i = 0; i < 8; i++)
                {
                    size_t l = len[i];
                    if (l >= sizeof(cell)) l = sizeof(cell) - 1;
                    memcpy(cell, row + off[i], l);
                    cell[l] = '\0';
                    char esc[600];
                    csv_escape(cell, esc, sizeof(esc));
                    fputs(esc, cf);
                    fputc(',', cf);
                    if (i == 2) /* gender 后：age */
                    {
                        fprintf(cf, "%d,", age);
                    }
                    else if (i == 5) /* course 后：score */
                    {
                        fprintf(cf, "%d,", score);
                    }
                }
            }
            fputc('\n', cf);
            nrows++;
        }
        page_no = next_page;
    }
    fclose(cf);
    fclose(fp);

    int rc = import_csv_table(tmp_csv, dst, "students");
    remove(tmp_csv);
    if (rc != 0)
    {
        snprintf(err, errcap, "导入 v3 迁移数据失败（目标可能已存在或无写权限）");
        return 1;
    }
    return 0;
}

int migrate_file_auto(const char *src, const char *dst, char *err, size_t errcap)
{
    int kind = csdb_file_kind(src);
    if (kind == 1)
    {
        return migrate_v3_to_v4(src, dst, err, errcap);
    }
    if (kind == 2)
    {
        char csv[1200];
        if (sibling_csv_path(src, csv, sizeof(csv)) != 0)
        {
            snprintf(err, errcap,
                     "旧版 32B 页头 v4 文件无二进制迁移器，且未找到同名 CSV："
                     "请用 csdbm <file.csv> import <新.csdb> 重新导入");
            return 1;
        }
        int rc = import_csv_table(csv, dst, "students");
        if (rc != 0)
        {
            snprintf(err, errcap, "从 %s 重新 import 失败", csv);
            return 1;
        }
        return 0;
    }
    if (kind == 0)
    {
        snprintf(err, errcap, "已是当前格式（40B 页头 v4），无需迁移");
        return 2;
    }
    snprintf(err, errcap, "无法识别数据文件格式: %s", src);
    return 1;
}

int migrate_make_backup_path(const char *src, char *out, size_t cap)
{
    for (int i = 0; i < 100; i++)
    {
        if (i == 0)
        {
            snprintf(out, cap, "%s.v3.bak", src);
        }
        else
        {
            snprintf(out, cap, "%s.v3.bak.%d", src, i);
        }
        FILE *fp = fopen(out, "rb");
        if (fp == NULL)
        {
            return 0;
        }
        fclose(fp);
    }
    return -1;
}