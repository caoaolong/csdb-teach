#ifndef PAGE_H
#define PAGE_H

#include <stddef.h>
#include <stdint.h>

/* 页大小固定 4KB，与 MySQL InnoDB 默认页一致 */
#define PAGE_SIZE 4096u
#define PAGE_HEADER_SIZE 40u
#define PAGE_BODY_OFF PAGE_HEADER_SIZE
#define PAGE_BODY_SIZE (PAGE_SIZE - PAGE_HEADER_SIZE)

/* 页类型：写在页头，读页时先看它再解释页体 */
#define PT_FREE 0u       /* 空闲页，挂在空闲页链上 */
#define PT_META 1u       /* 元数据页，固定 page 0 */
#define PT_DATA 2u       /* 数据页：定长行槽位 */
#define PT_IDX_LEAF 3u   /* 索引叶页：id -> (page, slot) */
#define PT_IDX_INNER 4u  /* 索引内部页：子页首 key -> 子页号 */
#define PT_OVERFLOW 5u   /* 变长行溢出页：页体存大列片段，next_page 串链 */

/* 页头 40 字节（v5）：在 32B 基础上补齐 8 字节页级 LSN（对齐 InnoDB 页头 FIL_PAGE_LSN）。
 * page_lsn 记录最后一次写入该页的 redo 记录 LSN；恢复重放时仅当 rec.lsn > page_lsn 才覆盖。 */
typedef struct
{
    uint32_t page_no;    /* 0  页号，回读校验用 */
    uint16_t page_type;  /* 4  见 PT_* */
    uint16_t level;      /* 6  B+ 树层级，叶子为 0 */
    uint16_t n_slots;    /* 8  页内条目数（行数 / 索引条目数） */
    uint16_t free_off;   /* 10 页内空闲区起始偏移 */
    uint16_t frag_bytes; /* 12 页内碎片字节 */
    uint16_t flags;      /* 14 保留 */
    uint32_t prev_page;  /* 16 同类型页前驱，0 表示无 */
    uint32_t next_page;  /* 20 同类型页后继，0 表示无 */
    uint32_t checksum;   /* 24 整页 FNV-1a，字段本身按 0 计 */
    uint32_t reserved;   /* 28 对齐填充 */
    uint64_t page_lsn;   /* 32 最近一次修改该页的 redo LSN（0=尚未落过日志） */
} page_hdr_t;

_Static_assert(sizeof(page_hdr_t) == PAGE_HEADER_SIZE, "page header must be 40 bytes");

/* 页内页头视图 */
static inline page_hdr_t *page_hdr(unsigned char *page)
{
    return (page_hdr_t *)(void *)page;
}

static inline const page_hdr_t *page_hdr_c(const unsigned char *page)
{
    return (const page_hdr_t *)(const void *)page;
}

/* 数据页：每页可放多少整行（行不跨页） */
static inline uint32_t page_rows_cap(uint32_t row_size)
{
    return (row_size == 0) ? 0 : (PAGE_BODY_SIZE / row_size);
}

/* 数据页第 slot 行的页内偏移 */
static inline uint32_t page_slot_off(uint32_t slot, uint32_t row_size)
{
    return PAGE_BODY_OFF + slot * row_size;
}

/* 索引条目：叶页与内部页共用 16 字节布局 */
#define IDX_REC_SIZE 16u
/* 每页条目容量；允许 -D 覆盖以便用小容量做分裂压力测试 */
#ifndef IDX_REC_CAP
#define IDX_REC_CAP (PAGE_BODY_SIZE / IDX_REC_SIZE) /* 默认每页 253 条 */
#endif

typedef struct
{
    int64_t key;    /* 0  叶：行 id；内部页：子树最小 key */
    uint32_t page;  /* 8  叶：数据页号；内部页：子页号 */
    uint16_t slot;  /* 12 叶：数据页内槽位；内部页：0 */
    uint16_t pad;   /* 14 对齐 */
} idx_rec_t;

_Static_assert(sizeof(idx_rec_t) == IDX_REC_SIZE, "index record must be 16 bytes");

static inline idx_rec_t *page_rec(unsigned char *page, uint32_t i)
{
    return (idx_rec_t *)(void *)(page + PAGE_BODY_OFF + (size_t)i * IDX_REC_SIZE);
}

const char *page_type_name(uint16_t type);

#endif
