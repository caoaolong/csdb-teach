#ifndef RECORD_H
#define RECORD_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "pager.h"

#define DB_MAGIC "CSDB0001"
#define DB_MAGIC_LEN 8
#define DB_VERSION 1u

/* 当前固定教学表的页头标识（多表时由目录提供） */
#define CSDB_TABLE_STUDENTS 1u
#define CSDB_INDEX_PRIMARY 1u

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
    char magic[DB_MAGIC_LEN];
    uint32_t version;
    uint32_t row_size;
    uint64_t row_count;
    uint64_t free_head; /* 空闲槽绝对文件偏移；0 表示空 */
    uint64_t index_count; /* 内嵌索引条目数 */
    uint64_t data_version; /* 每次数据变更递增 */
    uint64_t index_version; /* 索引同步时的数据版本 */
    uint32_t index_first_page; /* 索引区首个页号；0 表示无索引 */
    uint32_t reserved;
} db_header_t;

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

/* 每页可容纳完整行数（行不跨页） */
uint32_t db_rows_per_page(uint32_t row_size);

/* 数据区页数（不含 Page 0 与索引区） */
uint32_t db_data_page_count(uint64_t row_count, uint32_t row_size);

/* 第 rid 行首字节偏移（rid 从 0 起；数据从 page 1 起） */
long long db_row_offset(uint64_t rid, uint32_t row_size);

/* 容纳 row_count 行的数据区文件字节数（页对齐，不含索引区） */
long long db_file_size_for_rows(uint64_t row_count, uint32_t row_size);

/* 读并校验文件头（FILE*，供 WAL 等仍直接开文件的路径） */
int db_read_header(FILE *fp, db_header_t *out);

/* 经 Pager 读写页 0 上的文件头 */
int db_header_load(pager_t *pg, db_header_t *out);
int db_header_store(pager_t *pg, const db_header_t *hdr);

/* 空闲槽位链：头指针存文件头 free_head，链指针存槽位 [8,16) */
#define FREE_NEXT_OFF ((long long)offsetof(student_t, student_no))

int db_free_push(pager_t *pg, int64_t slot_off);
int db_free_pop(pager_t *pg, int64_t *slot_out);

/* 按 CSV 列序打印一行（文本列做转义），供 query 输出 */
void db_print_row(const student_t *r);

/* 行转 CSV 字符串（与 db_print_row 同格式），供 HTTP/JSON 用 */
int db_row_to_csv(const student_t *r, char *out, size_t cap);

#endif
