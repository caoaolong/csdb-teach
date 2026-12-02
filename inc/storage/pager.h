#ifndef PAGER_H
#define PAGER_H

#include <stdint.h>

#define PAGE_SIZE 4096u
#define PAGER_CACHE_CAP 16

typedef struct pager pager_t;

/* 打开已有库：writable=0 只读，1 可读写。失败返回 NULL。 */
pager_t *pager_open(const char *path, int writable);

/* 创建/截断为新库（可写），至少 1 页。失败返回 NULL。 */
pager_t *pager_create(const char *path);

void pager_close(pager_t *pg);

/* 取页：*page_out 指向缓存中的 PAGE_SIZE 缓冲（调用方勿 free）。 */
int pager_get(pager_t *pg, uint32_t page_no, unsigned char **page_out);

int pager_mark_dirty(pager_t *pg, uint32_t page_no);

/* 刷脏页并 fsync */
int pager_flush(pager_t *pg);

/* 确保文件至少有 page_count 页（不足则扩零页） */
int pager_ensure(pager_t *pg, uint32_t page_count);

uint32_t pager_npage(const pager_t *pg);

/* 按绝对偏移读写（行不跨页时 len 落在单页内） */
int pager_read(pager_t *pg, int64_t off, void *buf, size_t len);
int pager_write(pager_t *pg, int64_t off, const void *buf, size_t len);

#endif
