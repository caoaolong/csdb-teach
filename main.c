#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"
#include "import.h"
#include "index.h"
#include "serve.h"
#include "redo.h"

static void usage(const char *prog)
{
    fprintf(stderr, "csdbm v4（页式存储，多表，索引内嵌为 B+ 树）\n");
    fprintf(stderr, "导入 CSV:   %s <csv文件> import <输出.csdb> [表名]\n", prog);
    fprintf(stderr, "重建索引:   %s <数据.csdb> index [表名]\n", prog);
    fprintf(stderr, "HTTP 服务:  %s <数据.csdb> --serve <port>\n", prog);
    fprintf(stderr, "示例:       %s students.csv import students.csdb\n", prog);
    fprintf(stderr, "            %s students.csdb --serve 8000\n", prog);
}

int main(int argc, char *argv[])
{
    if (argc < 3)
    {
        usage(argv[0]);
        return 2;
    }

    /* HTTP 服务：csdbm <数据.csdb> --serve <port> */
    if (strcmp(argv[2], "--serve") == 0)
    {
        if (argc != 4)
        {
            usage(argv[0]);
            return 2;
        }
        char *end = NULL;
        long port = strtol(argv[3], &end, 10);
        if (end == argv[3] || *end != '\0' || port <= 0 || port > 65535)
        {
            fprintf(stderr, "端口非法: %s\n", argv[3]);
            return 2;
        }
        if (redo_recover(argv[1]) != 0)
        {
            fprintf(stderr, "Redo 恢复失败，请检查数据文件\n");
            return 1;
        }
        return serve_http(argv[1], (int)port);
    }

    if (strcmp(argv[2], "import") == 0)
    {
        if (argc != 4 && argc != 5)
        {
            fprintf(stderr, "用法: %s <csv文件> import <输出.csdb> [表名]\n", argv[0]);
            return 2;
        }
        return (argc == 5) ? import_csv_table(argv[1], argv[3], argv[4])
                           : import_csv(argv[1], argv[3]);
    }

    /* 读/写 .csdb 前先按 redo/undo 恢复 */
    if (redo_recover(argv[1]) != 0)
    {
        fprintf(stderr, "Redo 恢复失败，请检查数据文件\n");
        return 1;
    }
    if (strcmp(argv[2], "index") == 0)
    {
        if (argc == 3)
        {
            return build_index(argv[1]);
        }
        if (argc == 4)
        {
            return build_index_table(argv[1], argv[3]);
        }
        fprintf(stderr, "用法: %s <数据.csdb> index [表名]\n", argv[0]);
        return 2;
    }
    fprintf(stderr, "未知命令: %s（CRUD 请走 SQL: POST /sql）\n", argv[2]);
    usage(argv[0]);
    return 2;
}
