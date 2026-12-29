#ifndef STMT_H
#define STMT_H

#include <stddef.h>
#include <stdint.h>

#include "schema.h"
#include "rowview.h"

/* v7.0 第3步：列引用上限从 11 扩到 16（与 GEN_MAX_COLS 对齐），多列 ORDER BY 上限 8 项。
 * 解析器不再把列名映射成学生表固定列下标，而是只保存列名（*_name）；
 * 打开表拿到 row_desc_t 之后由 stmt_resolve() 按目标表 schema 解析成下标。 */
#define STMT_MAX_COLS GEN_MAX_COLS
#define STMT_MAX_ORDER 8
#define STMT_MAX_CONDS 32
#define STMT_MAX_WEXPR 64
#define STMT_MAX_UPD GEN_MAX_COLS
#define STMT_MAX_INS_ROWS 16
#define STMT_COLREF_LEN 64
#define STMT_MAX_JOINS 2
#define STMT_MAX_IN 16

/* 语句类型 */
typedef enum
{
    STMT_QUERY,
    STMT_UPDATE,
    STMT_DELETE,
    STMT_INSERT,
    STMT_SHOW_DATABASES,
    STMT_SHOW_TABLES,
    STMT_SHOW_LOCKS,
    STMT_CREATE_TABLE,
    STMT_DROP_TABLE,
    STMT_DESCRIBE,
    STMT_BEGIN,
    STMT_COMMIT,
    STMT_ROLLBACK,
    STMT_SAVEPOINT,
    STMT_ROLLBACK_TO,
    STMT_RELEASE_SAVEPOINT,
    STMT_CHECKPOINT,
    STMT_USE,
    STMT_CREATE_DATABASE,
    STMT_DROP_DATABASE,
    STMT_ALTER_TABLE,
    STMT_CREATE_INDEX,
    STMT_DROP_INDEX
} stmt_type_t;

/* ALTER TABLE 动作 */
typedef enum
{
    ALTER_NONE = 0,
    ALTER_ADD_COLUMN,
    ALTER_DROP_COLUMN,
    ALTER_MODIFY_COLUMN,
    ALTER_CHANGE_COLUMN,
    ALTER_RENAME_TABLE,
    ALTER_NOOP /* ADD/DROP INDEX、ADD PRIMARY KEY 等仅做兼容接受 */
} alter_op_t;

/* UPDATE/DELETE 通用 WHERE 谓词（按从左到右的 AND/OR 顺序求值） */
typedef struct stmt_cond_s stmt_cond_t;

/* 过滤比较符（非 id 列 WHERE 用） */
typedef enum
{
    FILT_EQ,
    FILT_NE,
    FILT_GT,
    FILT_GE,
    FILT_LT,
    FILT_LE,
    FILT_LIKE,
    FILT_IN,
    FILT_IS_NULL,
    FILT_IS_NOT_NULL
} filter_op_t;

struct stmt_cond_s
{
    char col_name[STMT_COLREF_LEN];
    filter_op_t op;
    int val_num;
    char sval[256];
    int col; /* 执行期解析后的列下标 */
    int64_t ival;
    int rhs_is_col; /* 1=右侧是列引用（JOIN ON a.x = b.y） */
    char rhs_name[STMT_COLREF_LEN];
    int rhs_col; /* 执行期解析后的右侧列下标；-1=字面量 */
    int in_n;
    char in_vals[STMT_MAX_IN][128];
    int64_t in_num[STMT_MAX_IN];
};

/* WHERE 表达式树：支持 AND/OR/NOT 与括号；叶子通过 cond_index 引用扁平 conds。 */
typedef enum
{
    WEX_LEAF,
    WEX_AND,
    WEX_OR,
    WEX_NOT
} wexpr_kind_t;

typedef struct
{
    wexpr_kind_t kind;
    int left;
    int right;
    int cond_index;
} stmt_wexpr_t;

/* 第二谓词（AND 复合条件用） */
typedef struct
{
    int col;                      /* 执行期解析后的列下标 */
    filter_op_t op;
    int64_t ival;                 /* 整型/小数比较值 */
    char sval[256];               /* 原始值文本（int 列由 stmt_resolve 解析成 ival） */
    char col_name[STMT_COLREF_LEN];  /* 解析期只存列名 */
    int val_num;                  /* 1=值 token 是数字字面量 */
} stmt_pred_t;

/* ORDER BY 单列（v7.0 第3步起支持多列） */
typedef struct
{
    char col_name[STMT_COLREF_LEN]; /* 普通列排序项列名 */
    int col;                     /* 执行期解析后的列下标 */
    int desc;                    /* 1=DESC */
    int order_is_agg;            /* 1=聚合表达式排序（分组查询） */
    int order_agg_func;          /* agg_func_t */
    char agg_col_name[STMT_COLREF_LEN]; /* 聚合参数列名；空串 = COUNT(*) */
    int order_agg_col;           /* 聚合参数列下标；-1 = COUNT(*) */
} stmt_order_t;

/* 聚合函数（v4.2；v4.3 起可配合 GROUP BY） */
typedef enum
{
    AGG_NONE = 0,
    AGG_COUNT,
    AGG_SUM,
    AGG_AVG,
    AGG_MIN,
    AGG_MAX
} agg_func_t;

/* HAVING 谓词：左值是一个聚合结果 */
typedef struct
{
    int active;            /* 是否存在 HAVING */
    int func;              /* agg_func_t */
    char col_name[STMT_COLREF_LEN]; /* 聚合参数列名；空串 = COUNT(*) */
    int col;               /* 聚合参数列；-1 = COUNT(*) */
    filter_op_t op;
    double dval;           /* 数值阈值（AVG 可为小数） */
    int text_val;          /* 1=文本聚合（MIN/MAX 文本列），用 sval 比较 */
    char sval[256];
    char raw_val[256];     /* 解析期原始阈值文本（类型确定后由 stmt_resolve 落到 dval/sval） */
    int raw_is_num;        /* 1=阈值 token 是数字字面量 */
} stmt_having_t;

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
    int offset;               /* LIMIT offset,count / LIMIT n OFFSET m 的跳过行数 */
    int proj[STMT_MAX_COLS];  /* 列投影下标（执行期解析）；nproj=0 表示 * */
    char proj_name[STMT_MAX_COLS][STMT_COLREF_LEN]; /* 列投影列名（解析期填） */
    int nproj;
    int explain;              /* 1=EXPLAIN：只生成执行计划，不真正执行 */
    int distinct;             /* 1=SELECT DISTINCT（按投影结果去重） */
    int is_aggregate;         /* 1=SELECT 列表含聚合（可能同时有分组列） */
    int nagg;                 /* 聚合项个数 */
    agg_func_t agg_func[STMT_MAX_COLS];  /* 每项聚合函数 */
    int agg_col[STMT_MAX_COLS];          /* 聚合参数列下标；-1 表示 COUNT(*) */
    char agg_col_name[STMT_MAX_COLS][STMT_COLREF_LEN]; /* 聚合参数列名；空串=COUNT(*) */
    int nsel;                 /* SELECT 列表项数（聚合/分组混排时的输出顺序） */
    int sel_is_agg[STMT_MAX_COLS]; /* 1=该项是聚合，0=普通列 */
    int sel_ref[STMT_MAX_COLS];    /* 聚合：agg 下标；列：列下标 */
    char sel_col_name[STMT_MAX_COLS][STMT_COLREF_LEN]; /* 普通列项列名 */
    int has_group;            /* 1=有 GROUP BY */
    int group_col;            /* 分组列（教学版仅单列，执行期解析） */
    char group_col_name[STMT_COLREF_LEN]; /* 分组列名 */
    stmt_having_t having;     /* HAVING 聚合谓词 */
    int has_order;            /* ORDER BY 是否存在 */
    stmt_order_t order[STMT_MAX_ORDER]; /* ORDER BY 列表（v7.0 第3步多列） */
    int norder;               /* ORDER BY 项数 */
    char table[32];           /* 目标表名；空串表示默认表 students */
    char table_alias[32];     /* FROM 表别名；空串表示无别名 */
    int njoins;               /* JOIN 个数 */
    int join_left[STMT_MAX_JOINS]; /* 1=LEFT JOIN，0=INNER JOIN */
    char join_table[STMT_MAX_JOINS][32];
    char join_alias[STMT_MAX_JOINS][32];
    int on_nconds;
    stmt_cond_t on_conds[STMT_MAX_CONDS];
    int on_root;
    int on_nwexpr;
    stmt_wexpr_t on_wexpr[STMT_MAX_WEXPR];
    int join_on_root[STMT_MAX_JOINS]; /* 每个 JOIN 自己的 ON 表达式根；-1=无 */
    char savepoint[32];       /* SAVEPOINT / ROLLBACK TO / RELEASE 的保存点名 */
    int is_filter;            /* STMT_QUERY：1=非 id 列过滤（扫描谓词） */
    int filter_col;           /* 过滤列下标（执行期解析） */
    filter_op_t filter_op;    /* 过滤比较符 */
    int64_t filter_int;       /* 整型列过滤值 */
    char filter_str[256];     /* 过滤值原始文本（文本列直接用；int 列由 stmt_resolve 解析） */
    char filter_col_name[STMT_COLREF_LEN]; /* 过滤列名 */
    int filter_val_num;       /* 1=过滤值 token 是数字字面量 */
    int has_pred2;            /* AND/OR 第二谓词是否存在 */
    int or_flag;              /* 第二谓词连接词：1=OR，0=AND */
    stmt_pred_t pred2;
    stmt_assign_t assign;     /* update 用：学生表固定布局的已编码赋值 */
    /* v7.0 第4步：UPDATE 延迟列名/值——SQL 与 GraphQL 通用表路径只记列名和文本值，
     * 由 exec_update 按目标表 schema 校验编码；学生表路径仍在此转成 assign。 */
    char upd_col_name[GEN_NAME_LEN];
    char upd_val[256];
    int upd_is_null;          /* 1=SET col = NULL */
    int nowait;               /* v6.3：UPDATE/DELETE/INSERT 尾部带 NOWAIT，锁冲突立即返回错误 */
    unsigned char row[280];   /* insert 用：整行（固定学生表路径/GraphQL） */
    int has_row;

    /* ---- v4.7 通用表扩展 ---- */
    int if_exists;                          /* DROP TABLE IF EXISTS */
    gcol_def_t coldefs[GEN_MAX_COLS];       /* CREATE TABLE 列定义（ncoldefs=0 表示旧式 11 列学生表） */
    int ncoldefs;
    char ins_vals[GEN_MAX_COLS][128];       /* SQL INSERT 原始值（旧式学生表兼容） */
    uint32_t ins_null;                      /* bit i = 1 表示第 i 个值为 NULL */
    int nins;                               /* SQL INSERT 值个数；0=非 SQL 解析器路径（has_row） */

    /* ---- 目录多库 / USE / CREATE DATABASE ---- */
    char use_db[64];                        /* USE <库名> */
    char db_name[64];                       /* CREATE/DROP DATABASE <库名> */

    /* ---- 多行 INSERT / 列清单 / DEFAULT ---- */
    int nins_rows;                          /* 行数（1..STMT_MAX_INS_ROWS）；0=旧路径 */
    const char *ins_rows[STMT_MAX_INS_ROWS][GEN_MAX_COLS]; /* 指向解析期字符串池 */
    uint32_t ins_rows_null[STMT_MAX_INS_ROWS];
    uint32_t ins_rows_default[STMT_MAX_INS_ROWS];
    int nins_cols;                          /* INSERT INTO t (c1,c2) 列清单个数；0=未指定 */
    char ins_col_names[GEN_MAX_COLS][GEN_NAME_LEN];

    /* ---- SELECT 列别名 / 常量查询（SELECT 1） ---- */
    char proj_alias[STMT_MAX_COLS][GEN_NAME_LEN];
    char sel_alias[STMT_MAX_COLS][GEN_NAME_LEN];
    char agg_alias[STMT_MAX_COLS][GEN_NAME_LEN];
    int is_const_select;                    /* 1=无 FROM 的常量查询 */
    int nconst;
    char const_vals[STMT_MAX_COLS][256];
    char const_names[STMT_MAX_COLS][64];
    uint32_t const_nulls;                  /* bit i=1 表示第 i 个常量 SELECT 项为 NULL */
    uint32_t const_nows;                   /* bit i=1 表示第 i 个常量项在执行时填当前时间 */

    /* ---- 扩展 UPDATE/DELETE ---- */
    int nupd;                               /* SET 赋值项数（0=兼容旧单列路径） */
    char upd_cols[STMT_MAX_UPD][GEN_NAME_LEN];
    char upd_vals[STMT_MAX_UPD][256];
    int upd_nulls[STMT_MAX_UPD];
    int upd_defaults[STMT_MAX_UPD];
    int upd_replace[STMT_MAX_UPD];          /* 1=SET col = REPLACE(src, from, to) */
    char upd_rep_cols[STMT_MAX_UPD][GEN_NAME_LEN];
    char upd_rep_from[STMT_MAX_UPD][256];
    char upd_rep_to[STMT_MAX_UPD][256];
    int nconds;                             /* WHERE 叶子条件数；0=无条件 */
    stmt_cond_t conds[STMT_MAX_CONDS];
    unsigned char cond_or[STMT_MAX_CONDS];  /* 旧扁平条件连接：1=OR，0=AND */
    int where_root;                         /* WHERE 表达式树根节点；-1=使用旧扁平结构 */
    int nwexpr;
    stmt_wexpr_t wexpr[STMT_MAX_WEXPR];

    /* ---- CREATE TABLE IF NOT EXISTS / ALTER TABLE / INDEX ---- */
    int if_not_exists;
    int alter_op;                           /* alter_op_t */
    char alter_name[GEN_NAME_LEN];          /* 旧列名 / 索引名 */
    char alter_new_name[GEN_NAME_LEN];      /* 新列名 / 新表名 / 索引名 */
    gcol_def_t alter_def;                   /* 新增/修改列的定义 */
} stmt_t;

/* 字符串解析成语句（不碰文件；列名/值校验在这里） */
int stmt_parse_query(const char *id_str, stmt_t *out);
int stmt_parse_query_all(stmt_t *out); /* SELECT * 无 WHERE */
/* 范围查询：[lo, hi]（has_hi=0 时无上界），limit 0=不限 */
int stmt_parse_range(int64_t lo, int has_hi, int64_t hi, int limit, stmt_t *out);
int stmt_parse_update(const char *id_str, const char *column,
                      const char *value, stmt_t *out);
/* v7.0 第4步：延迟列解析的 UPDATE（只记 id/列名/文本值/NULL 标志） */
int stmt_parse_update_raw(const char *id_str, const char *column,
                          const char *value, int is_null, stmt_t *out);
int stmt_parse_delete(const char *id_str, stmt_t *out);
int stmt_parse_insert(const char *csv_line, stmt_t *out);

/* 可用列提示（update 解析失败时用） */
void stmt_usage_cols(void);

/* 列名->COLS 下标（-1 未知）；下标->列名（越界 NULL） */
int stmt_col_index(const char *name);
const char *stmt_col_name(int idx);
/* 下标->是否整型列（越界 0） */
int stmt_col_is_int(int idx);

/* v7.0 第3步：按目标表行描述符解析语句中延迟到执行期的列名（原地写入各列下标）。
 * 成功 0；失败返回 1 并在 err 写明原因（未知列 / LIKE 列类型 / SUM/AVG 类型等）。 */
int stmt_resolve(stmt_t *st, const row_desc_t *d, char *err, size_t errcap);
/* 仅解析单个第二谓词（AND 复合条件回调里按候选行的描述符解析） */
int stmt_resolve_pred(const row_desc_t *d, const stmt_pred_t *in, stmt_pred_t *out,
                      char *err, size_t errcap);

#endif
