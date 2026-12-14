#ifndef STMT_H
#define STMT_H

#include <stddef.h>
#include <stdint.h>

/* 语句类型 */
typedef enum
{
    STMT_QUERY,
    STMT_UPDATE,
    STMT_DELETE,
    STMT_INSERT,
    STMT_SHOW_DATABASES,
    STMT_SHOW_TABLES
} stmt_type_t;

/* 列赋值（update 用）：列在行内的字节偏移 + 值 */
typedef struct
{
    size_t off;
    size_t size;
    unsigned char val[64];
} stmt_assign_t;

typedef struct
{
    stmt_type_t type;
    int64_t qid;              /* 点查/点改/点删的 id；范围时为下界 */
    int has_where;            /* STMT_QUERY：1=WHERE id；0=全表扫描 */
    int is_range;             /* STMT_QUERY：1=区间查询（走叶链） */
    int has_hi;               /* 区间：1=有上界 qid_hi */
    int64_t qid_hi;           /* 区间上界（含） */
    int limit;                /* 0=不限；>0=最多输出行数 */
    int proj[11];             /* 列投影下标（COLS 序）；nproj=0 表示 * */
    int nproj;
    int has_order;            /* ORDER BY 是否存在 */
    int order_col;            /* ORDER BY 列下标 */
    int order_desc;           /* 1=DESC，0=ASC */
    stmt_assign_t assign;     /* update 用 */
    unsigned char row[280];   /* insert 用：整行 */
    int has_row;
} stmt_t;

/* 字符串解析成语句（不碰文件；列名/值校验在这里） */
int stmt_parse_query(const char *id_str, stmt_t *out);
int stmt_parse_query_all(stmt_t *out); /* SELECT * 无 WHERE */
/* 范围查询：[lo, hi]（has_hi=0 时无上界），limit 0=不限 */
int stmt_parse_range(int64_t lo, int has_hi, int64_t hi, int limit, stmt_t *out);
int stmt_parse_update(const char *id_str, const char *column,
                      const char *value, stmt_t *out);
int stmt_parse_delete(const char *id_str, stmt_t *out);
int stmt_parse_insert(const char *csv_line, stmt_t *out);

/* 可用列提示（update 解析失败时用） */
void stmt_usage_cols(void);

/* 列名->COLS 下标（-1 未知）；下标->列名（越界 NULL） */
int stmt_col_index(const char *name);
const char *stmt_col_name(int idx);

#endif
