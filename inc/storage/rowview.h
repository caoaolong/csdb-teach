#ifndef ROWVIEW_H
#define ROWVIEW_H

#include <stddef.h>
#include <stdint.h>

#include "pager.h"
#include "record.h"
#include "schema.h"

/* v7.0 统一行视图（rowview）：
 * 固定 11 列学生表（student_t，行宽 280）与通用 schema 表（行内定长文本 + 行头）
 * 的物理布局不同，但对上层的“读一行”操作相同：判存活、判 NULL、取整数、取文本、
 * 比较两行某列、格式化成 CSV 单元/整行。
 * 执行器只依赖 row_desc_t + 行字节指针，不再直接解引用 student_t 字段。 */

#define ROWVIEW_MAX_COLS GEN_MAX_COLS

typedef enum
{
    ROW_COL_INT = 1,     /* 整数列（学生表 id/age/score，通用表 int 列） */
    ROW_COL_TEXT = 2,    /* 文本列（学生表其余列；通用表 varchar/char/date） */
    ROW_COL_DECIMAL = 3  /* 定点小数（通用表 decimal/numeric，按文本存、比较与聚合按数值） */
} row_col_kind_t;

#define ROW_COL_IS_NUMERIC(k) ((k) == ROW_COL_INT || (k) == ROW_COL_DECIMAL)

typedef struct
{
    char name[GEN_NAME_LEN];
    uint8_t kind;     /* row_col_kind_t */
    uint8_t nullable; /* 1=可为 NULL（通用表非 NOT NULL 列；学生表恒 0） */
    uint16_t off;     /* 行内偏移 */
    uint16_t width;   /* 列宽（字节） */
} row_col_t;

typedef struct
{
    int ncols;
    int is_schema; /* 0=固定学生表 student_t；1=通用 schema 表 */
    uint32_t row_size;
    row_col_t cols[ROWVIEW_MAX_COLS];
} row_desc_t;

/* 一行视图：描述符 + 指向某一行原始字节的指针（不拥有内存） */
typedef struct
{
    const row_desc_t *desc;
    const unsigned char *row;
} row_view_t;

/* 固定 11 列学生表描述符（列名/偏移/类型与 stmt.c 的 COLS 同序） */
void row_desc_student(row_desc_t *d);

/* 通用 schema 表描述符（列序即 schema 列序；int 列为 ROW_COL_INT，其余按文本） */
int row_desc_schema(row_desc_t *d, const table_schema_t *s);

/* 按表头版本填充描述符：学生表用固定布局；通用表从 meta 页读 schema */
int row_desc_load(pager_t *pg, const db_header_t *hdr, row_desc_t *d);

/* 按列名找下标；-1 不存在 */
int row_desc_col_index(const row_desc_t *d, const char *name);

/* 通用表主键列约定：列名 "id" 且类型为 int（ROW_COL_INT）。
 * 返回列下标；不存在或类型不是 int 返回 -1。学生表返回 0。 */
int row_desc_pk_col(const row_desc_t *d);

/* 行是否存活（学生表：id > 0；通用表：行头存活标志 == 1） */
int row_view_alive(const row_desc_t *d, const unsigned char *row);

/* 第 col 列是否为 NULL（学生表恒 0；通用表读 NULL 位图） */
int row_view_is_null(const row_desc_t *d, const unsigned char *row, int col);

/* 取整数（整数列/整数文本）：0 成功；1 为 NULL；-1 列非法或解析失败 */
int row_view_get_int(const row_desc_t *d, const unsigned char *row, int col, int64_t *out);

/* 取小数（decimal 列按数值解析；整数列也可转 double）：0 成功；1 为 NULL；-1 列非法或解析失败 */
int row_view_get_decimal(const row_desc_t *d, const unsigned char *row, int col, double *out);

/* 第 col 列是否为数值列（int / decimal）；越界返回 0 */
int row_desc_col_is_numeric(const row_desc_t *d, int col);

/* 取文本（文本列原样，整数列转十进制文本）：0 成功；1 为 NULL；-1 列非法/缓冲不足 */
int row_view_get_text(const row_desc_t *d, const unsigned char *row, int col, char *out, size_t cap);

/* 比较同一列：NULL 排在非 NULL 之前；整数按数值比，文本按字节比 */
int row_view_cmp(const row_desc_t *d, const unsigned char *ra, const unsigned char *rb, int col);

/* 单列格式化成 CSV 单元（NULL → 空串；整数十进制；文本按 CSV 规则转义） */
int row_view_cell_csv(const row_desc_t *d, const unsigned char *row, int col, char *out, size_t cap);

/* 整行转 CSV（按 desc 列序；列间逗号） */
int row_view_to_csv(const row_desc_t *d, const unsigned char *row, char *out, size_t cap);

#endif