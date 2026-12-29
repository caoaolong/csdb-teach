#ifndef CACHE_RESP_H
#define CACHE_RESP_H

#include <stdarg.h>
#include <stddef.h>

#include "cache_sds.h"

/*
 * RESP2 / RESP3 协议编解码（参考 Redis networking.c addReply* 系列）：
 *   - resp_writer_t 把回复追加到 sds 输出缓冲，按 resp=2/3 自动切换编码：
 *       null：RESP2 $-1 / RESP3 _
 *       map ：RESP2 扁平数组 / RESP3 %
 *       set ：RESP2 数组 / RESP3 ~
 *       push：RESP2 数组 / RESP3 >
 *       double：RESP2 bulk 字符串 / RESP3 ,
 *       bool：RESP2 :0/:1 / RESP3 #f/#t
 *   - resp_reader_t 解析客户端命令：multibulk（* / $）与 inline 命令，
 *     支持引号转义与流水线（一次 feed 可解析多条）。
 */
typedef struct resp_writer
{
    sds_t *buf;
    int resp;
    int last_error;

    void (*simple)(struct resp_writer *w, const char *s);
    void (*error)(struct resp_writer *w, const char *fmt, ...);
    void (*integer)(struct resp_writer *w, long long v);
    void (*bulk)(struct resp_writer *w, const void *data, size_t len);
    void (*bulk_cstr)(struct resp_writer *w, const char *s);
    void (*bulk_sds)(struct resp_writer *w, const sds_t *s);
    void (*null)(struct resp_writer *w);
    void (*null_array)(struct resp_writer *w);
    void (*array)(struct resp_writer *w, long n);
    void (*map)(struct resp_writer *w, long n);
    void (*set)(struct resp_writer *w, long n);
    void (*push)(struct resp_writer *w, long n);
    void (*double_val)(struct resp_writer *w, double v);
    void (*boolean)(struct resp_writer *w, int v);
    void (*verbatim)(struct resp_writer *w, const char *fmt, const void *data, size_t len);
    void (*raw)(struct resp_writer *w, const void *data, size_t len);
} resp_writer_t;

void resp_writer_init(resp_writer_t *w, sds_t *buf, int resp);
void resp_writer_set_proto(resp_writer_t *w, int resp);

typedef struct resp_reader
{
    unsigned char *buf;
    size_t len;
    size_t cap;
    size_t pos;
} resp_reader_t;

void resp_reader_init(resp_reader_t *r);
void resp_reader_free(resp_reader_t *r);
int resp_reader_feed(resp_reader_t *r, const void *data, size_t n);

/* 1 = 取到完整命令；0 = 数据不足等待更多字节；-1 = 协议错误（err 为原因） */
int resp_reader_next(resp_reader_t *r, sds_t ***argv_out, int *argc_out,
                     char *err, size_t errcap);
void resp_free_argv(int argc, sds_t **argv);

#endif