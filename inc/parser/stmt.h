#ifndef STMT_H
#define STMT_H

#include <stddef.h>
#include <stdint.h>

#include "schema.h"

/* 语句类型 */
typedef enum
{
    STMT_QUERY,
    STMT_UPDATE,
    STMT_DELETE,
    STMT_INSERT,
    STMT_SHOW_DATABASES,
    STMT_SHOW_TABLES,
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
    STMT_CREATE_DB,
    STMT_USE,
    STMT_SET
} stmt_type_t;

/* 过滤比较符（非 id 列 WHERE 用） */
typedef enum
{
    FILT_EQ,
    FILT_GT,
    FILT_GE,
    FILT_LT,
    FILT_LE,
    FILT_LIKE,
    FILT_NE
} filter_op_t;

/* 第二谓词（AND 复合条件用） */
typedef struct
{
    int col;
    filter_op_t op;
    int64_t ival;
    char sval[256];
} stmt_pred_t;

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
    int col;               /* 聚合参数列；-1 = COUNT(*) */
    filter_op_t op;
    double dval;           /* 数值阈值（AVG 可为小数） */
    int text_val;          /* 1=文本聚合（MIN/MAX 文本列），用 sval 比较 */
    char sval[256];
} stmt_having_t;

/* 列赋值（update 用）：列在行内的字节偏移 + 值 */
typedef struct
{
    size_t off;
    size_t size;
    unsigned char val[64];
} stmt_assign_t;

/* Phase 6：通用表 UPDATE 的 SET 表达式 / WHERE 谓词 */
#define UPD_MAX_ASSIGN 32
#define UPD_MAX_WHERE 16
typedef enum
{
    UEXPR_CONST,
    UEXPR_NULL,
    UEXPR_REPLACE
} uexpr_kind_t;

typedef struct
{
    uexpr_kind_t kind;
    int col;                      /* REPLACE 源列下标（执行期解析，解析阶段为 -1） */
    char src_col[GEN_NAME_LEN];   /* REPLACE 源列名 */
    char *s1;                     /* REPLACE from（arena 持有） */
    char *s2;                     /* REPLACE to（arena 持有） */
    char *val;                    /* 常量值（arena 持有） */
    int is_null;                  /* 1 = NULL */
    int val_now;                  /* 1 = NOW() / CURRENT_TIMESTAMP */
} upd_expr_t;

typedef struct
{
    int col;                      /* 谓词列下标（执行期解析，解析阶段为 -1） */
    char col_name[GEN_NAME_LEN];  /* 谓词列名 */
    filter_op_t op;
    int is_null;                  /* 1 = 比较值为 NULL */
    int is_num;                   /* 1 = 字面量是数字（供旧学生表路径严格判断） */
    int64_t ival;
    char *sval;                   /* 字面量文本（arena 持有） */
} upd_pred_t;

/* Phase 7：通用表 SELECT（schema 表）投影项 */
#define Q_MAX_SEL 32
typedef struct
{
    int is_agg;                   /* 0=普通列，1=聚合函数 */
    agg_func_t func;              /* 聚合函数；is_agg=1 时有效 */
    char name[GEN_NAME_LEN];      /* 列名；聚合参数列名，空串表示 COUNT(*) */
} q_sel_t;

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
    int explain;              /* 1=EXPLAIN：只生成执行计划，不真正执行 */
    int distinct;             /* 1=SELECT DISTINCT（按投影结果去重） */
    int is_aggregate;         /* 1=SELECT 列表含聚合（可能同时有分组列） */
    int nagg;                 /* 聚合项个数 */
    agg_func_t agg_func[11];  /* 每项聚合函数 */
    int agg_col[11];          /* 聚合参数列下标；-1 表示 COUNT(*) */
    int nsel;                 /* SELECT 列表项数（聚合/分组混排时的输出顺序） */
    int sel_is_agg[11];       /* 1=该项是聚合，0=普通列 */
    int sel_ref[11];          /* 聚合：agg 下标；列：列下标 */
    int has_group;            /* 1=有 GROUP BY */
    int group_col;            /* 分组列（教学版仅单列） */
    stmt_having_t having;     /* HAVING 聚合谓词 */
    int has_order;            /* ORDER BY 是否存在 */
    int order_col;            /* ORDER BY 列下标 */
    int order_desc;           /* 1=DESC，0=ASC */
    int order_is_agg;         /* 1=ORDER BY 聚合表达式（分组查询） */
    int order_agg_func;       /* order_is_agg 时的 agg_func_t */
    int order_agg_col;        /* 聚合参数列；-1 = COUNT(*) */
    char table[32];           /* 目标表名；空串表示默认表 students */
    char savepoint[32];       /* SAVEPOINT / ROLLBACK TO / RELEASE 的保存点名 */
    int is_filter;            /* STMT_QUERY：1=非 id 列过滤（扫描谓词） */
    int filter_col;           /* 过滤列下标 */
    filter_op_t filter_op;    /* 过滤比较符 */
    int64_t filter_int;       /* 整型列过滤值 */
    char filter_str[256];     /* 文本列过滤值（未加引号内容） */
    int has_pred2;            /* AND/OR 第二谓词是否存在 */
    int or_flag;              /* 第二谓词连接词：1=OR，0=AND */
    stmt_pred_t pred2;
    stmt_assign_t assign;     /* update 用 */
    unsigned char row[280];   /* insert 用：整行（固定学生表路径/GraphQL） */
    int has_row;

    /* ---- v4.7 通用表扩展 ---- */
    int if_exists;                          /* DROP TABLE IF EXISTS */
    gcol_def_t coldefs[GEN_MAX_COLS];       /* CREATE TABLE 列定义（ncoldefs=0 表示旧式 11 列学生表） */
    int ncoldefs;
    gkey_def_t keys[GEN_MAX_KEYS];          /* CREATE TABLE 表级/列级键定义 */
    int nkeys;
    uint64_t auto_inc;                      /* CREATE TABLE 表选项 AUTO_INCREMENT=N（0=未指定） */
    /* Phase 5：INSERT 列清单与动态值（值由 stmt_t.arena 统一持有） */
    char ins_cols[GEN_MAX_COLS][GEN_NAME_LEN]; /* INSERT 列清单；has_col_list=1 时有效 */
    int has_col_list;                       /* 1=INSERT 带列清单 */
    int nins_cols;                          /* 列清单列数（用于与 VALUES 个数校验） */
    const char *ins_vals[GEN_MAX_COLS];     /* SQL INSERT 原始值（已去引号/反转义；NULL 见 ins_null） */
    uint32_t ins_null;                      /* bit i = 1 表示第 i 个值为 NULL（支持 32 列） */
    uint32_t ins_now;                       /* bit i = 1 表示第 i 个值为 NOW()/CURRENT_TIMESTAMP */
    int nins;                               /* SQL INSERT 值个数；0=非 SQL 解析器路径（has_row） */
    void *arena;                            /* stmt 动态内存块链表，由 stmt_free 释放 */

    /* Phase 6：通用 UPDATE（SET 列表 + AND 谓词；字符串由 arena 持有） */
    char upd_set_col[UPD_MAX_ASSIGN][GEN_NAME_LEN];
    upd_expr_t upd_set[UPD_MAX_ASSIGN];
    int nupd_set;
    upd_pred_t upd_where[UPD_MAX_WHERE];
    int nupd_where;

    /* Phase 7：通用表 SELECT（q_generic=1 时有效，列名在执行期按 schema 解析） */
    int q_generic;
    int q_star;                             /* SELECT * */
    q_sel_t q_sel[Q_MAX_SEL];
    int q_nsel;
    upd_pred_t q_where[UPD_MAX_WHERE];      /* WHERE 条件（AND 连接） */
    int q_nwhere;
    int q_has_order;
    char q_order_col[GEN_NAME_LEN];
    int q_order_desc;
    int q_limit;                            /* LIMIT n；0=不限 */

    /* ---- 多库 / 会话设置 ---- */
    char db_name[32];                       /* CREATE DATABASE / USE 的库名 */
    int if_not_exists;                      /* CREATE DATABASE IF NOT EXISTS */
    char set_name[32];                      /* SET 变量名（names / foreign_key_checks ...） */
    char set_val[32];                       /* SET 变量值 */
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
/* 下标->是否整型列（越界 0） */
int stmt_col_is_int(int idx);

/* 释放 SQL 解析器为 INSERT 动态分配的值内存；可对任意已清零/非 INSERT 的 stmt 安全调用 */
void stmt_free(stmt_t *st);

#endif
