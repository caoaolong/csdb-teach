#ifndef PAGER_H
#define PAGER_H

#include <stdint.h>

#define PAGE_SIZE 4096u
#define PAGE_HEADER_SIZE 32u
#define PAGER_CACHE_CAP 16

/* 每页前 32B 的页头魔数 */
#define PAGE_MAGIC "CSPG"

/* 页类型：页头自描述，供按页号之外的校验与教学查看 */
typedef enum
{
    PAGE_TYPE_FREE = 0,
    PAGE_TYPE_META = 1,
    PAGE_TYPE_DATA = 2,
    PAGE_TYPE_INDEX = 3
} page_type_t;

typedef struct
{
    char magic[4]; /* PAGE_MAGIC */
    uint16_t type; /* page_type_t */
    uint16_t level; /* B+Tree 层级；当前堆/索引区固定 0 */
    uint32_t page_no;
    uint32_t table_id; /* 0=全局/元数据；students=1 */
    uint32_t index_id; /* 0=非索引页；主键索引=1 */
    uint16_t slot_count; /* 本页已占槽数（数据含墓碑，索引为条目数） */
    uint16_t reserved;
    uint32_t reserved2;
    uint32_t reserved3;
} page_header_t;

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

/* 确保文件至少有 page_count 页（不足则扩带 FREE 页头的新页） */
int pager_ensure(pager_t *pg, uint32_t page_count);

uint32_t pager_npage(const pager_t *pg);

/* 将一页格式化为指定类型（仅改前 32B 页头，不清其余字节） */
int pager_format_page(pager_t *pg, uint32_t page_no, uint16_t type,
                      uint32_t table_id, uint32_t index_id, uint16_t level);

int pager_read_page_header(pager_t *pg, uint32_t page_no, page_header_t *out);
int pager_write_page_header(pager_t *pg, const page_header_t *hdr);
int pager_set_slot_count(pager_t *pg, uint32_t page_no, uint16_t slot_count);

/* 按绝对偏移读写（行不跨页时 len 落在单页内） */
int pager_read(pager_t *pg, int64_t off, void *buf, size_t len);
int pager_write(pager_t *pg, int64_t off, const void *buf, size_t len);

#endif
