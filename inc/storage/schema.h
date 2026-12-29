#ifndef SCHEMA_H
#define SCHEMA_H

#include <stddef.h>
#include <stdint.h>

#include "pager.h"
#include "record.h"

/* 通用表结构（v4.7）：CREATE TABLE 带列定义的表不再套用固定 11 列学生结构，
 * 列定义随表元数据块一起存在 meta 页页体内（紧跟 88 字节表块之后）。
 *
 * 行布局（定长、不跨页，行宽 = 8 + 各列定长宽度）：
 *   [0]      行存活标志：1=有效行，0=已删除/空闲
 *   [1..4]   uint32 小端 NULL 位图（第 i 位=1 表示第 i 列为 NULL）
 *   [5..7]   保留（0）
 *   [8..]    各列定长文本，左对齐，不足补 0；NULL 列全 0
 * 用文本存储是为了让页面查看工具和 CSV 输出天然可读：
 *   decimal(p,s) 按定点十进制规范化（补足小数位、带符号位宽度）
 *   varchar(n)/char(n) 按字节截断校验
 *   date 存 "YYYY-MM-DD"
 *   int 存十进制文本（宽度 11）
 *   bigint 存十进制文本（宽度 20，覆盖 INT64_MIN..INT64_MAX）
 */

#define GEN_MAX_COLS 32
#define GEN_NAME_LEN 32
#define GEN_DEFAULT_LEN 32
#define GEN_ROW_HDR 8
#define GCOL_FLAG_AUTO_INC 0x01u
#define GCOL_FLAG_PRIMARY  0x02u
#define GCOL_FLAG_TRUNCATE 0x04u /* 超长文本按行内宽截断（text/longtext/blob） */

typedef enum
{
    GCOL_DECIMAL = 1,
    GCOL_INT = 2,
    GCOL_VARCHAR = 3,
    GCOL_CHAR = 4,
    GCOL_DATE = 5,
    GCOL_BIGINT = 6
} gcol_type_t;

#define GCOL_IS_INT(t) ((t) == GCOL_INT || (t) == GCOL_BIGINT)

typedef struct
{
    char name[GEN_NAME_LEN]; /* 列名（NUL 结尾） */
    uint8_t type;            /* gcol_type_t */
    uint8_t not_null;        /* 1=NOT NULL */
    uint8_t has_default;     /* 1=DEFAULT 非 NULL */
    uint8_t flags;           /* GCOL_FLAG_AUTO_INC / GCOL_FLAG_PRIMARY */
    uint16_t width;          /* 行内定长字节数（schema 构建时计算） */
    uint16_t arg1;           /* decimal/numeric: precision；varchar/char: 长度 */
    uint16_t arg2;           /* decimal/numeric: scale */
    uint16_t off;            /* 行内偏移（含 8 字节行头，构建时计算） */
    char dflt[GEN_DEFAULT_LEN];
} gcol_def_t;

typedef struct
{
    uint32_t magic;  /* "GSC1" */
    uint8_t version; /* 1 */
    uint8_t ncols;
    uint8_t row_hdr; /* GEN_ROW_HDR */
    uint8_t reserved;
    uint16_t row_size;
    uint16_t reserved2;
    gcol_def_t cols[GEN_MAX_COLS];
} table_schema_t;

#define TABLE_SCHEMA_MAGIC 0x31435347u /* "GSC1" 小端 */

/* 在 meta 页页体内的存放位置：紧跟 db_table_t(88B) 之后 */
#define TABLE_SCHEMA_OFF (PAGE_BODY_OFF + 88u)

/* 由 CREATE TABLE 列定义生成完整 schema（计算列宽、行内偏移、校验列名唯一/宽度上限）。
 * 成功 0；失败非 0 并把原因写进 err。 */
int schema_from_coldefs(table_schema_t *out, const gcol_def_t *defs, int ncols,
                        char *err, size_t errcap);

/* 列类型显示名（如 decimal(4,0)、varchar(10)、date） */
void schema_type_name(const gcol_def_t *c, char *out, size_t cap);

/* 按列名找下标；-1 不存在 */
int schema_col_index(const table_schema_t *s, const char *name);

/* v7.0 通用表主键约定：名为 "id" 且类型为 int 的列自动成为主键
 * （建表时强制 NOT NULL，值必须为正整数，全表唯一，维护内嵌 B+ 树索引）。
 * 返回主键列下标；表中没有合法的 id int 列返回 -1（此表不建主键索引）。 */
int schema_pk_col(const table_schema_t *s);

/* 编码一行：vals 为各列文本（NULL 列对应内容忽略，用 null_mask 位图标记）。
 * 列数不足/列值非法/NOT NULL 列为 NULL 返回非 0，原因写入 err。
 * row 缓冲至少 s->row_size 字节。 */
int schema_encode_row(const table_schema_t *s, const char *const *vals,
                      uint32_t null_mask, int nvals,
                      unsigned char *row, size_t row_cap, char *err, size_t errcap);

/* v7.0 第4步：按 schema 校验并编码单列值到已有行（UPDATE 用）。
 * is_null=1 写 NULL 位图并清空列区（NOT NULL 列拒绝）；否则按列类型规范化后写入定长槽。
 * 成功 0；校验失败 -1 并写 err。row 须为完整行缓冲（保留行头与其它列）。 */
int schema_encode_cell(const table_schema_t *s, int col, const char *val, int is_null,
                       unsigned char *row, char *err, size_t errcap);

/* 行转 CSV（列序即 schema 列序；NULL 输出空字段，文本按 CSV 规则转义） */
int schema_row_to_csv(const table_schema_t *s, const unsigned char *row,
                      char *out, size_t cap);

/* schema 落盘/读回（都在表 meta 页的 TABLE_SCHEMA_OFF 处） */
int schema_store(pager_t *pg, uint32_t meta_page, const table_schema_t *s);
int schema_load(pager_t *pg, uint32_t meta_page, table_schema_t *out);

/* 通用表插入一行（含空闲槽复用、新数据页分配、WAL 记录、元数据更新）。
 * 返回 0 成功；1 业务失败（列数不匹配/值非法，原因写入 err）；-1 IO 错误；
 * -2 WAL 错误。reused_out/off_out 可为 NULL。 */
typedef struct
{
    uint64_t row_count_before;
    int reused;
    long long write_off;
} gen_insert_out_t;

int genrow_insert(const char *db_path, uint32_t txn_id, pager_t *pg, db_header_t *hdr,
                  const table_schema_t *s, const char *const *vals,
                  uint32_t null_mask, int nvals,
                  gen_insert_out_t *out, char *err, size_t errcap);

/* 通用表全表扫描（按数据页链 + 槽位），每行回调一条 CSV；
 * limit>0 时最多输出 limit 行。返回 0 成功，-1 IO/损坏。 */
typedef int (*gen_csv_cb)(const char *csv, void *ctx);

int genrow_scan_csv(pager_t *pg, const db_header_t *hdr, const table_schema_t *s,
                    int limit, gen_csv_cb cb, void *ctx);

/* 扫描通用表，求某整数列当前最大值；*found=1 表示至少找到一行非 NULL 值。返回 0/-1 */
int genrow_max_int(pager_t *pg, const db_header_t *hdr, const table_schema_t *s,
                   int col, int64_t *max_out, int *found);

#endif