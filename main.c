#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) || defined(__CYGWIN__)
#include <windows.h>
#endif
#if defined(__CYGWIN__)
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/cygwin.h>
#include <unistd.h>
#endif

#include "engine.h"
#include "import.h"
#include "index.h"
#include "serve.h"
#include "redo.h"

static void usage(const char *prog)
{
    fprintf(stderr, "csdbm v4（页式存储，多表，索引内嵌为 B+ 树）\n");
    fprintf(stderr, "导入 CSV:   %s <csv文件> import <输出.csdb> [表名]\n", prog);
    fprintf(stderr, "重建索引:   %s <数据.csdb> index\n", prog);
    fprintf(stderr, "HTTP 服务:  %s <工作目录> --serve <port> [--db <初始库名>]\n", prog);
    fprintf(stderr, "示例:       %s students.csv import students.csdb\n", prog);
    fprintf(stderr, "            %s data --serve 18270\n", prog);
    fprintf(stderr, "            %s data --serve 18270 --db students\n", prog);
    fprintf(stderr, "说明:       工作目录下每个数据库对应 <库名>.csdb；未指定 --db 时会话需先 USE <库名>\n");
}

#if defined(_WIN32) || defined(__CYGWIN__)
/* Windows 下以 GUI 子系统构建，避免从桌面/快捷方式/脚本启动时自动弹出命令行窗口。
 * 从终端启动时附着到父控制台保留正常输出；重定向到管道/文件时保持重定向不变；
 * 无控制台的后台启动则把标准输出重定向到 NUL。 */
static int win_std_is_console(HANDLE h)
{
    DWORD mode = 0;
    return h != NULL && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode) != 0;
}

static int win_std_handle_usable(HANDLE h)
{
    if (h == NULL || h == INVALID_HANDLE_VALUE)
    {
        return 0;
    }
    DWORD t = GetFileType(h);
    if (t == FILE_TYPE_UNKNOWN)
    {
        return 0;
    }
    if (t == FILE_TYPE_PIPE || t == FILE_TYPE_DISK)
    {
        return 1; /* 保留脚本/终端重定向 */
    }
    if (t == FILE_TYPE_CHAR)
    {
        /* NUL 也是字符设备，但 GetConsoleMode 失败；不能当作可用输出 */
        return win_std_is_console(h);
    }
    return 0;
}

static int win_console_redirect_fd(int target_fd)
{
#if defined(__CYGWIN__)
    /* Cygwin 下优先用 /dev/conout；否则把 Win32 CONOUT$ 句柄直接挂到目标 fd */
    int fd = open("/dev/conout", O_WRONLY);
    if (fd >= 0)
    {
        if (fd != target_fd)
        {
            int rc = dup2(fd, target_fd);
            close(fd);
            if (rc < 0)
            {
                return 0;
            }
        }
        return 1;
    }
    HANDLE h = CreateFileW(L"CONOUT$", GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
    {
        return 0;
    }
    int nfd = cygwin_attach_handle_to_fd((char *)"/dev/conout", -1, h,
                                         S_IFCHR | 0600, GENERIC_WRITE);
    if (nfd < 0)
    {
        CloseHandle(h);
        return 0;
    }
    if (nfd != target_fd)
    {
        int rc = dup2(nfd, target_fd);
        close(nfd);
        if (rc < 0)
        {
            return 0;
        }
    }
    return 1;
#else
    FILE *stream = (target_fd == 1) ? stdout : stderr;
    return freopen("CONOUT$", "w", stream) != NULL;
#endif
}

static void win_console_init(void)
{
    int out_ok = win_std_handle_usable(GetStdHandle(STD_OUTPUT_HANDLE));
    int err_ok = win_std_handle_usable(GetStdHandle(STD_ERROR_HANDLE));
    int in_ok = win_std_handle_usable(GetStdHandle(STD_INPUT_HANDLE));

    /* GUI 子系统进程可能已继承父控制台但没有有效标准句柄，也可能尚未附加。
     * 两者都尝试接到父控制台，保证命令行启动时能立即看到启动/错误日志。 */
    int has_console = (GetConsoleWindow() != NULL);
    if (!has_console && (!out_ok || !err_ok) && AttachConsole(ATTACH_PARENT_PROCESS))
    {
        has_console = 1;
    }
    if (has_console)
    {
        if (!out_ok && win_console_redirect_fd(1))
        {
            out_ok = 1;
        }
        if (!err_ok && win_console_redirect_fd(2))
        {
            err_ok = 1;
        }
    }
    if (!in_ok)
    {
        (void)freopen("NUL", "r", stdin);
    }
    if (!out_ok)
    {
        (void)freopen("NUL", "w", stdout);
    }
    if (!err_ok)
    {
        (void)freopen("NUL", "w", stderr);
    }
}
#endif

int main(int argc, char *argv[])
{
#if defined(_WIN32) || defined(__CYGWIN__)
    win_console_init();
#endif
    if (argc < 3)
    {
        usage(argv[0]);
        return 2;
    }

    if (strcmp(argv[1], "--serve") == 0)
    {
        fprintf(stderr, "缺少工作目录: 请使用 %s <工作目录> --serve <port> [--db <初始库名>]\n", argv[0]);
        usage(argv[0]);
        return 2;
    }

    /* HTTP 服务：csdbm <工作目录> --serve <port> [--db <初始库名>] */
    if (strcmp(argv[2], "--serve") == 0)
    {
        const char *initial_db = NULL;
        int argi = 4;
        while (argi < argc)
        {
            if (strcmp(argv[argi], "--db") == 0 && argi + 1 < argc)
            {
                initial_db = argv[argi + 1];
                argi += 2;
            }
            else
            {
                usage(argv[0]);
                return 2;
            }
        }
        char *end = NULL;
        long port = strtol(argv[3], &end, 10);
        if (end == argv[3] || *end != '\0' || port <= 0 || port > 65535)
        {
            fprintf(stderr, "端口非法: %s\n", argv[3]);
            return 2;
        }
        return serve_http(argv[1], initial_db, (int)port);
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

    if (strcmp(argv[2], "index") == 0)
    {
        /* 读/写 .csdb 前先按 redo/undo 恢复 */
        if (redo_recover(argv[1]) != 0)
        {
            fprintf(stderr, "Redo 恢复失败，请检查数据文件\n");
            return 1;
        }
        return build_index(argv[1]);
    }
    fprintf(stderr, "未知命令: %s（CRUD 请走 SQL: POST /sql）\n", argv[2]);
    usage(argv[0]);
    return 2;
}
