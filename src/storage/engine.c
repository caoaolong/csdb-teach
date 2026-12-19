#define _POSIX_C_SOURCE 200809L /* fileno 需要 */

#include <errno.h>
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

#include "bufpool.h"
#include "engine.h"
#include "page.h"

int csv_span(const char *line, size_t len, size_t target, size_t *s_out, size_t *e_out)
{
    size_t i = 0, idx = 0;
    for (;;)
    {
        size_t rs = i;
        if (i < len && line[i] == '"')
        {
            i++; /* 开引号 */
            while (i < len)
            {
                if (line[i] == '"')
                {
                    if (i + 1 < len && line[i + 1] == '"')
                    {
                        i += 2; /* 转义 "" */
                    }
                    else
                    {
                        i++; /* 闭引号 */
                        break;
                    }
                }
                else
                {
                    i++;
                }
            }
        }
        else
        {
            while (i < len && line[i] != ',' && line[i] != '\r' && line[i] != '\n')
            {
                i++;
            }
        }
        if (idx == target)
        {
            *s_out = rs;
            *e_out = i;
            return 1;
        }
        idx++;
        if (i < len && line[i] == ',')
        {
            i++; /* 下一列 */
            continue;
        }
        return 0; /* 列数不够 */
    }
}

int csv_value(const char *line, size_t len, size_t target, char *out, size_t cap)
{
    size_t rs, re;
    if (!csv_span(line, len, target, &rs, &re))
    {
        return 0;
    }
    size_t n = 0;
    if (rs < re && line[rs] == '"')
    {
        size_t i = rs + 1;
        size_t end = re;
        if (end > rs && line[end - 1] == '"')
        {
            end--; /* 去闭引号 */
        }
        while (i < end && n + 1 < cap)
        {
            if (line[i] == '"' && i + 1 < end && line[i + 1] == '"')
            {
                out[n++] = '"';
                i += 2;
            }
            else
            {
                out[n++] = line[i++];
            }
        }
    }
    else
    {
        size_t k = rs;
        while (k < re && n + 1 < cap)
        {
            out[n++] = line[k++];
        }
    }
    out[n] = '\0';
    return 1;
}

void csv_escape(const char *v, char *out, size_t cap)
{
    int need_q = 0;
    for (const char *p = v; *p; p++)
    {
        if (*p == ',' || *p == '"' || *p == '\r' || *p == '\n')
        {
            need_q = 1;
            break;
        }
    }
    size_t n = 0;
    if (!need_q)
    {
        while (*v && n + 1 < cap)
        {
            out[n++] = *v++;
        }
        out[n] = '\0';
        return;
    }
    if (n + 1 < cap)
    {
        out[n++] = '"';
    }
    while (*v && n + 1 < cap)
    {
        if (*v == '"')
        {
            if (n + 2 < cap)
            {
                out[n++] = '"';
                out[n++] = '"';
            }
            else
            {
                break;
            }
        }
        else
        {
            out[n++] = *v;
        }
        v++;
    }
    if (n + 1 < cap)
    {
        out[n++] = '"';
    }
    out[n] = '\0';
}

int parse_id(const char *field, int64_t *out)
{
    char *end = NULL;
    errno = 0;
    if (field[0] == '\0')
    {
        return 0;
    }
    long long v = strtoll(field, &end, 10);
    if (errno != 0 || end == field || *end != '\0')
    {
        return 0;
    }
    *out = (int64_t)v;
    return 1;
}

const char *skip_bom(const char *p, size_t nread, int is_first)
{
    if (is_first && nread >= 3 &&
        (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB &&
        (unsigned char)p[2] == 0xBF)
    {
        return p + 3; /* 跳过 UTF-8 BOM（csdb-gd 默认 utf8-bom 编码） */
    }
    return p;
}

int file_fsync(FILE *fp)
{
#ifdef _WIN32
    return _commit(_fileno(fp));
#else
    return fsync(fileno(fp));
#endif
}

int file_replace(const char *tmp_path, const char *dst_path)
{
#ifdef _WIN32
    remove(dst_path); /* Windows 下 rename 不覆盖已存在文件，先删 */
#endif
    if (rename(tmp_path, dst_path) != 0)
    {
        return -1;
    }
    /* 文件已被整体替换：丢弃新旧路径在缓冲池中的页帧 */
    {
        bufpool_t *pool = bufpool_default();
        pool->invalidate(pool, tmp_path, 0, 0);
        pool->invalidate(pool, dst_path, 0, 0);
    }
    return 0;
}

int make_tmp_path(const char *src, char *out, size_t cap)
{
    if (snprintf(out, cap, "%s.tmp", src) >= (int)cap)
    {
        return -1;
    }
    return 0;
}

int db_truncate_pages(const char *db_path, uint32_t npage)
{
    long long bytes = (long long)npage * (long long)PAGE_SIZE;
#if defined(_WIN32) && !defined(__CYGWIN__)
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
    if (_commit(fd) != 0)
    {
        perror("截断 fsync 失败");
        _close(fd);
        return 1;
    }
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
    /* 文件变小：丢弃被截掉的页在缓冲池中的页帧 */
    {
        bufpool_t *pool = bufpool_default();
        pool->invalidate(pool, db_path, npage, 1);
    }
    return 0;
}
