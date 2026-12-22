#ifndef GRAPHQL_H
#define GRAPHQL_H

#include <stdint.h>

#include "stmt.h"

/* GraphQL 子集 -> gql_req_t（不碰文件）。 */
typedef enum
{
    GQL_OP_QUERY,
    GQL_OP_MUTATION
} gql_op_t;

typedef enum
{
    GQL_STUDENTS,
    GQL_STUDENT,
    GQL_INSERT,
    GQL_UPDATE,
    GQL_DELETE
} gql_root_t;

typedef struct
{
    char name[32];
    char val[256];
} gql_pair_t;

typedef struct
{
    char name[32];
    char val[256];
    int has_default;
    int required;
} gql_vardef_t;

typedef struct
{
    gql_op_t op;
    gql_root_t root;
    char table[32];           /* 目标表名；空串表示默认表 students */
    int has_id;
    int64_t id;
    int has_min;
    int64_t min_id;
    int has_max;
    int64_t max_id;
    int has_first;
    int first;
    char fields[16][32];      /* v7.0 第3步：字段名上限与 stmt 列上限对齐（执行期按表 schema 校验） */
    int nfields;
    gql_pair_t pairs[16];
    int npairs;
    gql_pair_t vars[16];
    int nvars;
    gql_vardef_t vardefs[16];
    int nvardefs;
    stmt_t stmt;
} gql_req_t;

/* 解析 { students(id:1, first:10){ id name } } 等子集。 */
int gql_parse(const char *text, gql_req_t *out);

/* 带 variables 注入的解析（标量变量，含默认值回退）。 */
int gql_parse_with_vars(const char *text, const gql_pair_t *vars, int nvars,
                        gql_req_t *out);

/* 解析 variables JSON 对象为标量对；text 为 NULL 时 nvars 置 0。 */
int gql_parse_vars_json(const char *text, gql_pair_t *vars, int *nvars_out);

#endif
