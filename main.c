#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "engine.h"
#include "devlog.h"
#include "import.h"
#include "index.h"
#include "migrate.h"
#include "mysql_proto.h"
#include "serve.h"
#include "redo.h"
#include "cache_server.h"

static int path_is_dir(const char *path)
{
    struct stat st;
    if (path == NULL || stat(path, &st) != 0)
    {
        return 0;
    }
#ifdef _WIN32
    return (st.st_mode & _S_IFDIR) != 0;
#else
    return S_ISDIR(st.st_mode) != 0;
#endif
}

static int copy_file(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    if (in == NULL)
    {
        return -1;
    }
    FILE *out = fopen(dst, "wb");
    if (out == NULL)
    {
        fclose(in);
        return -1;
    }
    unsigned char buf[65536];
    size_t n;
    int rc = 0;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
    {
        if (fwrite(buf, 1, n, out) != n)
        {
            rc = -1;
            break;
        }
    }
    if (ferror(in))
    {
        rc = -1;
    }
    fclose(in);
    if (fclose(out) != 0)
    {
        rc = -1;
    }
    return rc;
}

/* 原位迁移旧数据文件：先备份，再临时文件迁移，最后替换 */
static int migrate_in_place(const char *src, int quiet_if_current)
{
    int kind = csdb_file_kind(src);
    if (kind == 0)
    {
        if (quiet_if_current)
        {
            return 0;
        }
        fprintf(stderr, "文件已是当前 v4 格式，无需迁移: %s\n", src);
        return 0;
    }
    if (kind < 0)
    {
        fprintf(stderr, "无法识别数据文件格式（不是 v3/v4 csdb 文件）: %s\n", src);
        return 1;
    }
    char tmp[1200];
    if (snprintf(tmp, sizeof(tmp), "%s.migrating.tmp", src) >= (int)sizeof(tmp))
    {
        fprintf(stderr, "路径过长\n");
        return 1;
    }
    remove(tmp);
    char err[512];
    err[0] = '\0';
    int rc = migrate_file_auto(src, tmp, err, sizeof(err));
    if (rc != 0)
    {
        remove(tmp);
        fprintf(stderr, "迁移失败: %s\n", err);
        return 1;
    }
    char bak[1200];
    if (migrate_make_backup_path(src, bak, sizeof(bak)) != 0)
    {
        remove(tmp);
        fprintf(stderr, "无法确定备份文件名\n");
        return 1;
    }
    if (copy_file(src, bak) != 0)
    {
        remove(tmp);
        fprintf(stderr, "备份旧文件失败: %s\n", bak);
        return 1;
    }
    if (remove(src) != 0)
    {
        remove(tmp);
        fprintf(stderr, "替换旧文件失败（无法删除原文件）: %s\n", src);
        return 1;
    }
    if (rename(tmp, src) != 0)
    {
        remove(tmp);
        fprintf(stderr, "替换旧文件失败（rename 失败），旧文件备份在 %s\n", bak);
        return 1;
    }
    fprintf(stderr, "已自动迁移 %s（旧文件备份: %s）\n", src, bak);
    return 0;
}

/* 目录模式下对所有 .csdb 做 redo 恢复（如为旧格式则先迁移） */
static int prepare_dir_dbs(const char *dir)
{
    DIR *dp = opendir(dir);
    if (dp == NULL)
    {
        fprintf(stderr, "数据目录不可读: %s\n", dir);
        return 1;
    }
    struct dirent *ent;
    int rc = 0;
    while ((ent = readdir(dp)) != NULL)
    {
        const char *fn = ent->d_name;
        size_t len = strlen(fn);
        if (len <= 5 || strcmp(fn + len - 5, ".csdb") != 0)
        {
            continue;
        }
        char full[1200];
        if (snprintf(full, sizeof(full), "%s/%s", dir, fn) >= (int)sizeof(full))
        {
            continue;
        }
#ifdef _WIN32
        /* Windows 下用反斜杠更稳妥 */
        snprintf(full, sizeof(full), "%s\\%s", dir, fn);
#endif
        if (migrate_in_place(full, 1) != 0)
        {
            rc = 1;
            break;
        }
        if (redo_recover(full) != 0)
        {
            fprintf(stderr, "Redo 恢复失败: %s\n", full);
            rc = 1;
            break;
        }
    }
    closedir(dp);
    return rc;
}

static void usage(const char *prog)
{
    fprintf(stderr, "csdbm v4（页式存储，多表，索引内嵌为 B+ 树）\n");
    fprintf(stderr, "导入 CSV:   %s <csv文件> import <输出.csdb> [表名]\n", prog);
    fprintf(stderr, "重建索引:   %s <数据.csdb> index [表名]\n", prog);
    fprintf(stderr, "迁移旧库:   %s <旧.csdb> migrate [新.csdb]（省略新文件则原位自动备份迁移）\n", prog);
    fprintf(stderr, "HTTP 服务:  %s <数据.csdb> --serve <端口>\n", prog);
    fprintf(stderr, "目录多库:   %s <数据目录> --serve <端口>（目录内每个 *.csdb 为一个库，需 USE <库名>）\n", prog);
    fprintf(stderr, "MySQL 兼容: %s <数据.csdb|数据目录> --serve <HTTP端口> --mysql-port <MySQL端口> [--mode prod|dev]\n", prog);
    fprintf(stderr, "缓存服务:   %s <数据.csdb|数据目录> --redis-port <Redis兼容端口> [--redis-dir <缓存目录>]\n", prog);
    fprintf(stderr, "            （可单独启动，也可与 --serve / --mysql-port 同进程启动；RESP2/RESP3，默认 16 库）\n");
    fprintf(stderr, "运行模式:   --mode prod（默认，生产模式）/ --mode dev（开发模式：改动摘要 + 危险操作前备份）\n");
    fprintf(stderr, "示例:       %s students.csv import students.csdb\n", prog);
    fprintf(stderr, "            %s students.csdb --serve 8000\n", prog);
    fprintf(stderr, "            %s data --serve 18270 --mysql-port 18271 --mode dev\n", prog);
    fprintf(stderr, "            %s data --redis-port 6379 --redis-dir data.redis\n", prog);
}

static int parse_port_arg(const char *s, int *out)
{
    char *end = NULL;
    long port = strtol(s, &end, 10);
    if (end == s || *end != '\0' || port <= 0 || port > 65535)
    {
        return -1;
    }
    *out = (int)port;
    return 0;
}

int main(int argc, char *argv[])
{
    if (argc < 3)
    {
        usage(argv[0]);
        return 2;
    }

    /* 服务模式：csdbm <数据.csdb|数据目录> --serve <port> [--mysql-port <port>] [--mode prod|dev] */
    int is_service_cmd = 0;
    for (int i = 2; i < argc; i++)
    {
        if (strcmp(argv[i], "--serve") == 0 || strcmp(argv[i], "--mysql-port") == 0 ||
            strcmp(argv[i], "--mysql") == 0 ||
            strcmp(argv[i], "--redis-port") == 0 || strcmp(argv[i], "--redis-dir") == 0)
        {
            is_service_cmd = 1;
            break;
        }
    }
    if (is_service_cmd)
    {
        int http_port = 0;
        int mysql_port = 0;
        int redis_port = 0;
        const char *redis_dir = NULL;
        int has_http = 0;
        int has_mysql = 0;
        int has_redis = 0;
        int mode = DEVLOG_MODE_PROD;
        for (int i = 2; i < argc; i++)
        {
            if (strcmp(argv[i], "--serve") == 0)
            {
                if (i + 1 >= argc || parse_port_arg(argv[i + 1], &http_port) != 0)
                {
                    fprintf(stderr, "端口非法: %s\n", i + 1 < argc ? argv[i + 1] : "");
                    return 2;
                }
                has_http = 1;
                i++;
            }
            else if (strcmp(argv[i], "--mysql-port") == 0 || strcmp(argv[i], "--mysql") == 0)
            {
                if (i + 1 >= argc || parse_port_arg(argv[i + 1], &mysql_port) != 0)
                {
                    fprintf(stderr, "MySQL 端口非法: %s\n", i + 1 < argc ? argv[i + 1] : "");
                    return 2;
                }
                has_mysql = 1;
                i++;
            }
            else if (strcmp(argv[i], "--redis-port") == 0)
            {
                if (i + 1 >= argc || parse_port_arg(argv[i + 1], &redis_port) != 0)
                {
                    fprintf(stderr, "缓存服务端口非法: %s\n", i + 1 < argc ? argv[i + 1] : "");
                    return 2;
                }
                has_redis = 1;
                i++;
            }
            else if (strncmp(argv[i], "--redis-port=", 13) == 0)
            {
                if (parse_port_arg(argv[i] + 13, &redis_port) != 0)
                {
                    fprintf(stderr, "缓存服务端口非法: %s\n", argv[i] + 13);
                    return 2;
                }
                has_redis = 1;
            }
            else if (strcmp(argv[i], "--redis-dir") == 0)
            {
                if (i + 1 >= argc)
                {
                    fprintf(stderr, "--redis-dir 需要目录参数\n");
                    return 2;
                }
                redis_dir = argv[i + 1];
                i++;
            }
            else if (strncmp(argv[i], "--redis-dir=", 12) == 0)
            {
                redis_dir = argv[i] + 12;
            }
            else if (strcmp(argv[i], "--mode") == 0)
            {
                if (i + 1 >= argc)
                {
                    fprintf(stderr, "--mode 需要参数: prod 或 dev\n");
                    return 2;
                }
                int m = devlog_mode_from_string(argv[i + 1]);
                if (m < 0)
                {
                    fprintf(stderr, "运行模式非法: %s（仅支持 prod / dev）\n", argv[i + 1]);
                    return 2;
                }
                mode = m;
                i++;
            }
            else if (strncmp(argv[i], "--mode=", 7) == 0)
            {
                int m = devlog_mode_from_string(argv[i] + 7);
                if (m < 0)
                {
                    fprintf(stderr, "运行模式非法: %s（仅支持 prod / dev）\n", argv[i] + 7);
                    return 2;
                }
                mode = m;
            }
            else
            {
                fprintf(stderr, "未知参数: %s\n", argv[i]);
                usage(argv[0]);
                return 2;
            }
        }
        if (!has_http && !has_mysql && !has_redis)
        {
            usage(argv[0]);
            return 2;
        }
        if (has_mysql && mysql_port == http_port && has_http)
        {
            fprintf(stderr, "HTTP 端口与 MySQL 端口不能相同: %d\n", http_port);
            return 2;
        }
        if (has_redis && has_http && redis_port == http_port)
        {
            fprintf(stderr, "HTTP 端口与缓存服务端口不能相同: %d\n", http_port);
            return 2;
        }
        if (has_redis && has_mysql && redis_port == mysql_port)
        {
            fprintf(stderr, "MySQL 端口与缓存服务端口不能相同: %d\n", mysql_port);
            return 2;
        }
        int is_dir = path_is_dir(argv[1]);
        if (is_dir)
        {
            if (prepare_dir_dbs(argv[1]) != 0)
            {
                return 1;
            }
        }
        else
        {
            /* 单文件：v3 / 旧 32B 页头 v4 在启动前自动迁移并备份 */
            if (migrate_in_place(argv[1], 1) != 0)
            {
                return 1;
            }
            if (redo_recover(argv[1]) != 0)
            {
                fprintf(stderr, "Redo 恢复失败，请检查数据文件\n");
                return 1;
            }
        }
        devlog_set_mode(mode);
        if (mode == DEVLOG_MODE_DEV)
        {
            if (devlog_init(argv[1], is_dir) != 0)
            {
                fprintf(stderr, "初始化开发模式失败\n");
                return 1;
            }
        }
        if (has_redis)
        {
            if (cache_server_start(argv[1], redis_dir, redis_port) != 0)
            {
                fprintf(stderr, "缓存服务启动失败（端口 %d）\n", redis_port);
                devlog_close();
                return 1;
            }
        }
        if (has_mysql)
        {
            if (serve_mysql_start(argv[1], mysql_port, is_dir) != 0)
            {
                cache_server_stop();
                devlog_close();
                return 1;
            }
        }
        if (!has_http)
        {
            /* 仅 MySQL / 缓存服务：阻塞等待进程被终止 */
            cache_server_wait();
            cache_server_stop();
            devlog_close();
            return 0;
        }
        int rc = serve_http(argv[1], http_port);
        cache_server_stop();
        devlog_close();
        return rc;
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

    if (strcmp(argv[2], "migrate") == 0)
    {
        if (argc == 3)
        {
            return migrate_in_place(argv[1], 0);
        }
        if (argc == 4)
        {
            FILE *fp = fopen(argv[3], "rb");
            if (fp != NULL)
            {
                fclose(fp);
                fprintf(stderr, "目标文件已存在: %s\n", argv[3]);
                return 1;
            }
            char err[512];
            err[0] = '\0';
            int rc = migrate_file_auto(argv[1], argv[3], err, sizeof(err));
            if (rc == 2)
            {
                fprintf(stderr, "%s\n", err);
                return 0;
            }
            if (rc != 0)
            {
                remove(argv[3]);
                fprintf(stderr, "迁移失败: %s\n", err);
                return 1;
            }
            fprintf(stderr, "迁移完成: %s -> %s\n", argv[1], argv[3]);
            return 0;
        }
        fprintf(stderr, "用法: %s <旧.csdb> migrate [新.csdb]\n", argv[0]);
        return 2;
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