#ifndef RECORD_H
#define RECORD_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "pager.h"

/* v4：索引内嵌 + 多表目录，库头见 catalog.h 的 db_lib_t */
#define DB_MAGIC "CSDBD004"
#define DB_MAGIC_LEN 8
#define DB_VERSION 4u
/* 表元数据块自身的版本号 */
#define DB_TABLE_VERSION 1u

/* 删除行标志哨兵：id <= 0 的行视为已删除（真实 id 从 1 开始） */
#define TOMBSTONE_ID ((int64_t)-1)

#define SN_LEN 16
#define NAME_LEN 64
#define GENDER_LEN 8
#define MAJOR_LEN 32
#define GRADE_LEN 16
#define COURSE_LEN 32
#define EMAIL_LEN 64
#define PHONE_LEN 32

typedef struct
{
    int64_t id;              /* 0 */
    char student_no[SN_LEN]; /* 8 */
    char name[NAME_LEN];     /* 24 */
    char gender[GENDER_LEN]; /* 88 */
    int32_t age;             /* 96 */
    char major[MAJOR_LEN];   /* 100 */
    char grade[GRADE_LEN];   /* 132 */
    char course[COURSE_LEN]; /* 148 */
    int32_t score;           /* 180 */
    char email[EMAIL_LEN];   /* 184 */
    char phone[PHONE_LEN];   /* 248 */
} student_t;                 /* 共 280 字节 */

/* v4：本结构只描述单表，落盘位置是该表的元数据页（meta_page 指向它）。
 * 前 8 字节不再是魔数，保留给 v3 兼容语义；库级头见 catalog.h 的 db_lib_t。 */
typedef struct
{
    char magic[DB_MAGIC_LEN]; /* 0  表块版本标记，保留 */
    uint32_t version;         /* 8  */
    uint32_t row_size;        /* 12 行宽 280 */
    uint64_t row_count;       /* 16 已分配槽数（含墓碑） */
    uint32_t data_first;      /* 24 数据页链头 */
    uint32_t data_last;       /* 28 数据页链尾 */
    uint32_t index_root;      /* 32 B+ 树根页号，0 表示空树 */
    uint32_t index_height;    /* 36 树高（单叶树 height=1） */
    uint64_t free_slot_head;  /* 40 空闲槽绝对偏移链头，0 表示空 */
    uint32_t free_page_head;  /* 48 表级空闲页链头，0 表示空 */
    uint32_t meta_page;       /* 52 本表元数据页号（内存上下文，不落此字段） */
} db_header_t;

_Static_assert(sizeof(db_header_t) == 56, "table header must be 56 bytes");

/* 每页可放整行数（行不跨页），v3 下为 14 */
uint32_t db_rows_per_page(uint32_t row_size);

/* 空闲槽链指针：借用行内 student_no 的前 8 字节存下一槽的绝对偏移 */
#define FREE_NEXT_OFF ((long long)offsetof(student_t, student_no))

/* (页号, 槽位) 与绝对文件偏移互转 */
long long db_slot_to_off(uint32_t page_no, uint16_t slot, uint32_t row_size);
int db_off_to_slot(long long off, uint32_t row_size, uint32_t *page_out, uint16_t *slot_out);

/* 元数据页读写（经 Pager） */
int db_header_load(pager_t *pg, db_header_t *out);
int db_header_store(pager_t *pg, const db_header_t *hdr);

/* 兼容旧路径：直接从文件读元数据（校验 magic / 版本 / 行宽） */
int db_read_header(FILE *fp, db_header_t *out);

/* 数据页链：新建一页挂到链尾，返回页号 */
int db_data_page_new(pager_t *pg, db_header_t *hdr, uint32_t *page_out);

/* 从空闲槽链取一个槽（绝对偏移）；链空返回 1，损坏返回 -1 */
int db_free_pop(pager_t *pg, db_header_t *hdr, int64_t *slot_off_out);

/* 把槽压回空闲链（成为新链头） */
int db_free_push(pager_t *pg, db_header_t *hdr, int64_t slot_off);

/* 空闲页链：取一页复用（内容清零），无空闲返回 1 */
int db_free_page_pop(pager_t *pg, db_header_t *hdr, uint32_t *page_out);

/* 把页挂进空闲页链 */
int db_free_page_push(pager_t *pg, db_header_t *hdr, uint32_t page_no);

/* 按 CSV 列序打印一行（文本列做转义），供 query 输出 */
void db_print_row(const student_t *r);

/* 行转 CSV 字符串（与 db_print_row 同格式），供 HTTP/JSON 用 */
int db_row_to_csv(const student_t *r, char *out, size_t cap);

#endif
