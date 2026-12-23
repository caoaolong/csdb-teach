#ifndef SCHEMA_H
#define SCHEMA_H

#include <stddef.h>
#include <stdint.h>

#include "pager.h"
#include "record.h"

/* 通用表结构（v2 / GSC2）：CREATE TABLE 带列定义的表把 schema 存在表 meta 页页体
 * （紧跟 88 字节表块之后，TABLE_SCHEMA_OFF 起）。v2 支持 32 列、最多 8 个键定义、
 * 完整 MySQL 常用列类型/列属性与表选项 AUTO_INCREMENT。
 *
 * 行存储：
 *   - 旧式定长行：ncols <= 16 且各列定长宽度之和 <= PAGE_BODY_SIZE 时，
 *     schema->row_size 记录定长行宽、各列 off 记录行内偏移，仍走既有定长行编码/扫描；
 *     行布局 [0]=存活标志，[1..2]=NULL 位图，[8..]=各列定长文本。
 *   - 变长行（Phase 4）：其余表 row_size=0、各列 off=0，由 vrow.c 的 slotted 页 +
 *     行记录 v2 + PT_OVERFLOW 溢出链承载。
 */

#define GEN_MAX_COLS 32
#define GEN_MAX_KEYS 8
#define GEN_KEY_MAX_COLS 6
#define GEN_NAME_LEN 32
#define GEN_DEFAULT_LEN 32
#define GEN_ROW_HDR 8

typedef enum
{
    GCOL_DECIMAL = 1,
    GCOL_INT = 2,
    GCOL_VARCHAR = 3,
    GCOL_CHAR = 4,
    GCOL_DATE = 5,
    GCOL_TINYINT = 6,
    GCOL_SMALLINT = 7,
    GCOL_BIGINT = 8,
    GCOL_TEXT = 9,
    GCOL_BLOB = 10,
    GCOL_TIME = 11,
    GCOL_DATETIME = 12,
    GCOL_TIMESTAMP = 13
} gcol_type_t;

/* 列标志（gcol_def_t.flags） */
#define GCOL_F_NOT_NULL 0x01u
#define GCOL_F_UNSIGNED 0x02u
#define GCOL_F_AUTO_INC 0x04u
#define GCOL_F_HAS_DEFAULT 0x08u
#define GCOL_F_DEFAULT_NOW 0x10u /* DEFAULT CURRENT_TIMESTAMP */
#define GCOL_F_ON_UPDATE_NOW 0x20u /* ON UPDATE CURRENT_TIMESTAMP */

/* 键类型（gkey_def_t.kind） */
#define GKEY_PK 1u
#define GKEY_UNIQUE 2u
#define GKEY_INDEX 3u
#define GKEY_FK 4u

typedef struct
{
    char name[GEN_NAME_LEN]; /* 列名（NUL 结尾） */
    uint8_t type;            /* gcol_type_t */
    uint8_t flags;           /* GCOL_F_* 位 */
    uint8_t charset;         /* 0=默认 1=utf8 2=utf8mb4 */
    uint8_t collate;         /* 0=默认 1=bin 2=general_ci */
    uint16_t arg1;           /* 长度 / 精度 / 整数显示宽度 / 时间精度 */
    uint16_t arg2;           /* decimal 小数位 */
    uint16_t dflt_len;       /* dflt 有效长度 */
    uint16_t reserved;
    uint32_t off;            /* 仅旧定长行兼容布局使用；变长表填 0 */
    char dflt[GEN_DEFAULT_LEN];
} gcol_def_t;

_Static_assert(sizeof(gcol_def_t) == 80, "gcol_def_t must be 80 bytes");

typedef struct
{
    char name[GEN_NAME_LEN]; /* 键名（主键为 "PRIMARY"） */
    uint8_t kind;            /* GKEY_* */
    uint8_t ncols;           /* 列数 1..GEN_KEY_MAX_COLS */
    uint8_t cols[GEN_KEY_MAX_COLS]; /* schema 列下标 */
} gkey_def_t;

_Static_assert(sizeof(gkey_def_t) == 40, "gkey_def_t must be 40 bytes");

#define TABLE_SCHEMA_MAGIC 0x32435347u /* "GSC2" 小端 */
#define TABLE_SCHEMA_V1_MAGIC 0x31435347u /* "GSC1" 旧版（只读兼容） */

typedef struct
{
    uint32_t magic;       /* "GSC2" */
    uint8_t version;      /* 2 */
    uint8_t ncols;
    uint8_t nkeys;
    uint8_t reserved;
    uint32_t auto_inc;    /* 下一自增值低 32 位 */
    uint32_t row_size;    /* 旧定长兼容行宽；0=变长行（Phase 4） */
    uint32_t reserved2;
    uint64_t auto_inc64;  /* 下一自增值（表选项 AUTO_INCREMENT=N） */
    gcol_def_t cols[GEN_MAX_COLS];
    gkey_def_t keys[GEN_MAX_KEYS];
} table_schema_t;

/* 在 meta 页页体内的存放位置：紧跟 db_table_t(88B) 之后 */
#define TABLE_SCHEMA_OFF (PAGE_BODY_OFF + 88u)

/* 由 CREATE TABLE 列定义/键定义/AUTO_INCREMENT 生成完整 schema v2：
 *   - 校验列类型参数、列名唯一、键列存在、主键列非空；
 *   - 旧定长行兼容时计算 row_size/off，否则 row_size=0（变长，Phase 4）；
 * 成功 0；失败非 0 并把原因写进 err。 */
int schema_build(table_schema_t *out, const gcol_def_t *defs, int ncols,
                 const gkey_def_t *keys, int nkeys, uint64_t auto_inc,
                 char *err, size_t errcap);

/* 兼容入口：只带列定义（无键、无 AUTO_INCREMENT） */
int schema_from_coldefs(table_schema_t *out, const gcol_def_t *defs, int ncols,
                        char *err, size_t errcap);

/* 列类型显示名（如 bigint unsigned、decimal(10,2)、varchar(255)、datetime(3)） */
void schema_type_name(const gcol_def_t *c, char *out, size_t cap);

/* 按列名找下标（大小写不敏感）；-1 不存在 */
int schema_col_index(const table_schema_t *s, const char *name);

/* 旧定长兼容行的列宽（text/blob 返回 0，表示必须走变长行）；供 UPDATE 解码定长行使用 */
int schema_col_width(const gcol_def_t *c);

/* 校验并按列类型规范化一个文本值（Phase 5，执行器与 vrow 共用）：
 *   - decimal/整型按范围与精度规范化；date/time/datetime/timestamp 校验格式并保留精度；
 *   - varchar/char 按 UTF-8 字符数检查，text/blob 限制 64KB；
 *   out 可为 NULL（只校验并取所需长度）；成功 0，业务失败 1（err 写原因），-1 内部/缓冲错误。
 *   *out_len 返回规范化后的字节数（不含结尾 NUL）。 */
int schema_normalize_value(const gcol_def_t *c, const char *v,
                           char *out, size_t out_cap, size_t *out_len,
                           char *err, size_t errcap);

/* 编码一行（旧定长行兼容路径）：vals 为各列文本（NULL 列用 null_mask 位图标记）。
 * 列数不足/列值非法/NOT NULL 列为 NULL 返回非 0，原因写入 err。
 * row 缓冲至少 s->row_size 字节。 */
int schema_encode_row(const table_schema_t *s, const char *const *vals,
                      uint32_t null_mask, int nvals,
                      unsigned char *row, size_t row_cap, char *err, size_t errcap);

/* 行转 CSV（旧定长行兼容路径；列序即 schema 列序；NULL 输出空字段） */
int schema_row_to_csv(const table_schema_t *s, const unsigned char *row,
                      char *out, size_t cap);

/* Phase 7：动态分配版 CSV 行编码（调用方 free）；用于超宽定长 schema 表 */
int schema_row_to_csv_alloc(const table_schema_t *s, const unsigned char *row,
                            char **csv_out);

/* schema 落盘/读回（都在表 meta 页的 TABLE_SCHEMA_OFF 处）。
 * schema_store 总写 GSC2；schema_load 兼容读回旧版 GSC1 并转换为 v2。 */
int schema_store(pager_t *pg, uint32_t meta_page, const table_schema_t *s);
int schema_load(pager_t *pg, uint32_t meta_page, table_schema_t *out);

/* 通用表插入一行：row_size>0 走旧定长行兼容路径，row_size==0 走 vrow 变长行路径。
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

/* 主键/唯一键冲突检查（Phase 5）：扫描已有行，若候选行与主键或任一唯一键重复：
 * 返回 1（err 写冲突键与值）；0 无冲突；-1 IO/页损坏。候选 vals 已规范化，
 * null_mask 位=1 表示 NULL；UNIQUE 键含 NULL 时按 MySQL 语义跳过比较。 */
int genrow_check_unique(pager_t *pg, const db_header_t *hdr, const table_schema_t *s,
                        const char *const *vals, uint32_t null_mask,
                        char *err, size_t errcap);

/* 通用表全表扫描（row_size>0 走定长页槽位，row_size==0 走 slotted 页 + 行记录 v2），每行回调一条 CSV；
 * limit>0 时最多输出 limit 行。返回 0 成功，-1 IO/损坏。 */
typedef int (*gen_csv_cb)(const char *csv, void *ctx);

int genrow_scan_csv(pager_t *pg, const db_header_t *hdr, const table_schema_t *s,
                    int limit, gen_csv_cb cb, void *ctx);

#endif