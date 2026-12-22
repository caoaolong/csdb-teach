#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "graphql.h"
#include "catalog.h"
#include "stmt.h"

/* 小词法：逗号不显著，# 注释跳过 */
typedef enum
{
    GT_EOF,
    GT_IDENT,
    GT_INT,
    GT_STR,
    GT_LBRACE,
    GT_RBRACE,
    GT_LPAREN,
    GT_RPAREN,
    GT_COLON,
    GT_LBRACKET,
    GT_RBRACKET,
    GT_EXCLAMATION,
    GT_DOLLAR,
    GT_EQ,
    GT_OTHER
} gtok_t;

typedef struct
{
    const char *p;
    gtok_t kind;
    char text[256];
} glex_t;

static void utf8_append(char *out, size_t *n, size_t cap, unsigned cp)
{
    if (cp < 0x80u)
    {
        if (*n + 1 < cap) out[(*n)++] = (char)cp;
    }
    else if (cp < 0x800u)
    {
        if (*n + 2 < cap)
        {
            out[(*n)++] = (char)(0xC0u | (cp >> 6));
            out[(*n)++] = (char)(0x80u | (cp & 0x3Fu));
        }
    }
    else if (*n + 3 < cap)
    {
        out[(*n)++] = (char)(0xE0u | (cp >> 12));
        out[(*n)++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[(*n)++] = (char)(0x80u | (cp & 0x3Fu));
    }
}

static void lex_next(glex_t *lx)
{
    const char *p = lx->p;
    for (;;)
    {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',')
        {
            p++;
        }
        if (*p == '#')
        {
            while (*p != '\0' && *p != '\n')
            {
                p++;
            }
            continue;
        }
        break;
    }
    lx->text[0] = '\0';
    if (*p == '\0')
    {
        lx->p = p;
        lx->kind = GT_EOF;
        return;
    }
    if (*p == '{' || *p == '}' || *p == '(' || *p == ')' || *p == ':' ||
        *p == '[' || *p == ']' || *p == '!' || *p == '$' || *p == '=')
    {
        lx->kind = (*p == '{') ? GT_LBRACE : (*p == '}') ? GT_RBRACE
                   : (*p == '(') ? GT_LPAREN : (*p == ')') ? GT_RPAREN
                   : (*p == ':') ? GT_COLON : (*p == '[') ? GT_LBRACKET
                   : (*p == ']') ? GT_RBRACKET : (*p == '!') ? GT_EXCLAMATION
                   : (*p == '$') ? GT_DOLLAR : GT_EQ;
        lx->p = p + 1;
        return;
    }
    if (*p == '"')
    {
        p++;
        size_t n = 0;
        while (*p != '\0' && *p != '"')
        {
            if (*p == '\\' && p[1] != '\0')
            {
                p++;
                char c = *p++;
                if (c == 'n') utf8_append(lx->text, &n, sizeof(lx->text), '\n');
                else if (c == 'r') utf8_append(lx->text, &n, sizeof(lx->text), '\r');
                else if (c == 't') utf8_append(lx->text, &n, sizeof(lx->text), '\t');
                else if (c == 'b') utf8_append(lx->text, &n, sizeof(lx->text), '\b');
                else if (c == 'f') utf8_append(lx->text, &n, sizeof(lx->text), '\f');
                else if (c == 'u')
                {
                    unsigned cp = 0;
                    for (int i = 0; i < 4 && isxdigit((unsigned char)*p); i++)
                    {
                        cp = cp * 16u + (unsigned)(isdigit((unsigned char)*p) ? *p - '0'
                            : (tolower((unsigned char)*p) - 'a' + 10));
                        p++;
                    }
                    utf8_append(lx->text, &n, sizeof(lx->text), (cp >= 0xD800u && cp <= 0xDFFFu) ? '?' : cp);
                }
                else utf8_append(lx->text, &n, sizeof(lx->text), (unsigned char)c);
            }
            else
            {
                utf8_append(lx->text, &n, sizeof(lx->text), (unsigned char)*p++);
            }
        }
        if (*p == '"')
        {
            p++;
        }
        lx->text[n] = '\0';
        lx->p = p;
        lx->kind = GT_STR;
        return;
    }
    if (isdigit((unsigned char)*p) || (*p == '-' && isdigit((unsigned char)p[1])))
    {
        size_t n = 0;
        if (*p == '-')
        {
            lx->text[n++] = *p++;
        }
        while (isdigit((unsigned char)*p) && n + 1 < sizeof(lx->text))
        {
            lx->text[n++] = *p++;
        }
        lx->text[n] = '\0';
        lx->p = p;
        lx->kind = GT_INT;
        return;
    }
    if (isalpha((unsigned char)*p) || *p == '_')
    {
        size_t n = 0;
        while ((isalnum((unsigned char)*p) || *p == '_') && n + 1 < sizeof(lx->text))
        {
            lx->text[n++] = *p++;
        }
        lx->text[n] = '\0';
        lx->p = p;
        lx->kind = GT_IDENT;
        return;
    }
    lx->p = p + 1;
    lx->kind = GT_OTHER;
}

static int expect_tok(glex_t *lx, gtok_t want, const char *what)
{
    if (lx->kind != want)
    {
        fprintf(stderr, "GraphQL 错误：需要 %s\n", what);
        return 1;
    }
    lex_next(lx);
    return 0;
}

static int parse_i64(const char *text, int64_t *out)
{
    char *end = NULL;
    long long v = strtoll(text, &end, 10);
    if (end == text || *end != '\0')
    {
        return 1;
    }
    *out = (int64_t)v;
    return 0;
}

static const char *const GQL_COLS[] = {
    "id", "student_no", "name", "gender", "age", "major",
    "grade", "course", "score", "email", "phone"
};

static int is_col(const char *name)
{
    for (size_t i = 0; i < sizeof(GQL_COLS) / sizeof(GQL_COLS[0]); i++)
    {
        if (strcmp(name, GQL_COLS[i]) == 0)
        {
            return 1;
        }
    }
    return 0;
}

static int is_int_col(const char *name)
{
    return strcmp(name, "id") == 0 || strcmp(name, "age") == 0 || strcmp(name, "score") == 0;
}

/* 标量值入对（INT/STR/裸 IDENT） */
static int add_pair(gql_req_t *req, const char *name)
{
    if (req->npairs >= (int)(sizeof(req->pairs) / sizeof(req->pairs[0])))
    {
        fprintf(stderr, "GraphQL 错误：参数过多\n");
        return 1;
    }
    snprintf(req->pairs[req->npairs].name, sizeof(req->pairs[req->npairs].name), "%.31s", name);
    snprintf(req->pairs[req->npairs].val, sizeof(req->pairs[req->npairs].val), "%.31s", name[0] ? "" : "");
    req->npairs++;
    return 0;
}

/* 取最后一个同名参数，找不到返回 -1 */
static int find_pair(const gql_req_t *req, const char *name)
{
    for (int i = req->npairs - 1; i >= 0; i--)
    {
        if (strcmp(req->pairs[i].name, name) == 0)
        {
            return i;
        }
    }
    return -1;
}

/* 变量回退：注入值优先，其次定义默认值 */
static int resolve_var(const gql_req_t *req, const char *name, char *out, size_t cap)
{
    for (int i = 0; i < req->nvars; i++)
    {
        if (strcmp(req->vars[i].name, name) == 0)
        {
            snprintf(out, cap, "%.*s", (int)cap - 1, req->vars[i].val);
            return 0;
        }
    }
    for (int i = 0; i < req->nvardefs; i++)
    {
        if (strcmp(req->vardefs[i].name, name) == 0 && req->vardefs[i].has_default)
        {
            snprintf(out, cap, "%.*s", (int)cap - 1, req->vardefs[i].val);
            return 0;
        }
    }
    fprintf(stderr, "GraphQL 错误：缺少变量 $%s\n", name);
    return 1;
}

/* 读标量（INT/STR/IDENT 字面量或 $变量） */
static int read_scalar(glex_t *lx, gql_req_t *req, char *out, size_t cap)
{
    if (lx->kind == GT_INT || lx->kind == GT_STR || lx->kind == GT_IDENT)
    {
        snprintf(out, cap, "%.*s", (int)cap - 1, lx->text);
        lex_next(lx);
        return 0;
    }
    if (lx->kind == GT_DOLLAR)
    {
        lex_next(lx);
        if (lx->kind != GT_IDENT)
        {
            fprintf(stderr, "GraphQL 错误：$ 后需要变量名\n");
            return 1;
        }
        char name[32];
        snprintf(name, sizeof(name), "%.31s", lx->text);
        lex_next(lx);
        return resolve_var(req, name, out, cap);
    }
    fprintf(stderr, "GraphQL 错误：值须为标量或 $变量\n");
    return 1;
}

/* 解析对象值到 pairs（当前须为 {），消费右括号 */
static int parse_object_into(glex_t *lx, gql_req_t *req)
{
    if (expect_tok(lx, GT_LBRACE, "{") != 0)
    {
        return 1;
    }
    while (lx->kind != GT_RBRACE)
    {
        if (lx->kind != GT_IDENT)
        {
            fprintf(stderr, "GraphQL 错误：对象内需要字段名\n");
            return 1;
        }
        char name[32];
        snprintf(name, sizeof(name), "%.31s", lx->text);
        lex_next(lx);
        if (expect_tok(lx, GT_COLON, ":") != 0)
        {
            return 1;
        }
        char val[256];
        if (read_scalar(lx, req, val, sizeof(val)) != 0)
        {
            return 1;
        }
        int idx = req->npairs;
        if (add_pair(req, name) != 0)
        {
            return 1;
        }
        snprintf(req->pairs[idx].val, sizeof(req->pairs[idx].val), "%.255s", val);
        if (lx->kind == GT_EOF)
        {
            fprintf(stderr, "GraphQL 错误：对象未闭合\n");
            return 1;
        }
    }
    lex_next(lx);
    return 0;
}

/* 解析参数表（无括号则跳过），对象值展平 */
static int parse_args(glex_t *lx, gql_req_t *req)
{    if (lx->kind != GT_LPAREN)
    {
        return 0;
    }
    lex_next(lx);
    if (lx->kind == GT_RPAREN)
    {
        lex_next(lx);
        return 0;
    }
    for (;;)
    {
        if (lx->kind != GT_IDENT)
        {
            fprintf(stderr, "GraphQL 错误：参数需要名字\n");
            return 1;
        }
        char name[32];
        snprintf(name, sizeof(name), "%.31s", lx->text);
        lex_next(lx);
        if (expect_tok(lx, GT_COLON, ":") != 0)
        {
            return 1;
        }
        if (lx->kind == GT_LBRACE)
        {
            if (parse_object_into(lx, req) != 0)
            {
                return 1;
            }
        }
        else if (lx->kind == GT_INT || lx->kind == GT_STR || lx->kind == GT_IDENT ||
                 lx->kind == GT_DOLLAR)
        {
            char val[256];
            if (read_scalar(lx, req, val, sizeof(val)) != 0)
            {
                return 1;
            }
            int idx = req->npairs;
            if (add_pair(req, name) != 0)
            {
                return 1;
            }
            snprintf(req->pairs[idx].val, sizeof(req->pairs[idx].val), "%.255s", val);
        }
        else
        {
            fprintf(stderr, "GraphQL 错误：参数值非法\n");
            return 1;
        }
        if (lx->kind == GT_RPAREN)
        {
            lex_next(lx);
            return 0;
        }
        if (lx->kind == GT_EOF)
        {
            fprintf(stderr, "GraphQL 错误：参数表未闭合\n");
            return 1;
        }
    }
}

/* 类型：NamedType 或 [Type]，尾 ! 记必填 */
static int parse_type(glex_t *lx, int *required)
{
    if (lx->kind == GT_LBRACKET)
    {
        lex_next(lx);
        int dummy = 0;
        if (parse_type(lx, &dummy) != 0)
        {
            return 1;
        }
        if (expect_tok(lx, GT_RBRACKET, "]") != 0)
        {
            return 1;
        }
    }
    else if (lx->kind == GT_IDENT)
    {
        lex_next(lx);
    }
    else
    {
        fprintf(stderr, "GraphQL 错误：变量类型非法\n");
        return 1;
    }
    if (lx->kind == GT_EXCLAMATION)
    {
        lex_next(lx);
        *required = 1;
    }
    return 0;
}

/* 变量定义表（当前须为 (），消费右括号 */
static int parse_vardefs(glex_t *lx, gql_req_t *req)
{
    lex_next(lx);
    if (lx->kind == GT_RPAREN)
    {
        lex_next(lx);
        return 0;
    }
    for (;;)
    {
        if (lx->kind != GT_DOLLAR)
        {
            fprintf(stderr, "GraphQL 错误：变量定义需要 $\n");
            return 1;
        }
        lex_next(lx);
        if (lx->kind != GT_IDENT)
        {
            fprintf(stderr, "GraphQL 错误：$ 后需要变量名\n");
            return 1;
        }
        if (req->nvardefs >= 16)
        {
            fprintf(stderr, "GraphQL 错误：变量定义过多\n");
            return 1;
        }
        gql_vardef_t *vd = &req->vardefs[req->nvardefs];
        memset(vd, 0, sizeof(*vd));
        snprintf(vd->name, sizeof(vd->name), "%.31s", lx->text);
        lex_next(lx);
        if (expect_tok(lx, GT_COLON, ":") != 0)
        {
            return 1;
        }
        if (parse_type(lx, &vd->required) != 0)
        {
            return 1;
        }
        if (lx->kind == GT_EQ)
        {
            lex_next(lx);
            if (lx->kind != GT_INT && lx->kind != GT_STR && lx->kind != GT_IDENT)
            {
                fprintf(stderr, "GraphQL 错误：默认值须为标量\n");
                return 1;
            }
            snprintf(vd->val, sizeof(vd->val), "%.255s", lx->text);
            vd->has_default = 1;
            lex_next(lx);
        }
        req->nvardefs++;
        if (lx->kind == GT_RPAREN)
        {
            lex_next(lx);
            return 0;
        }
        if (lx->kind == GT_EOF)
        {
            fprintf(stderr, "GraphQL 错误：变量定义未闭合\n");
            return 1;
        }
    }
}

/* 字段选择集（当前须为 {） */
/* 取 table 参数：从 pairs 移除并写到 req->table（与表名根字段冲突时报错） */
static int extract_table_arg(gql_req_t *req)
{
    for (int i = 0; i < req->npairs; i++)
    {
        if (strcmp(req->pairs[i].name, "table") != 0)
        {
            continue;
        }
        if (!db_table_name_ok(req->pairs[i].val))
        {
            fprintf(stderr, "GraphQL 错误：表名非法 %s\n", req->pairs[i].val);
            return 1;
        }
        if (req->table[0] != '\0' && strcmp(req->table, req->pairs[i].val) != 0)
        {
            fprintf(stderr, "GraphQL 错误：根字段表名与 table 参数冲突\n");
            return 1;
        }
        snprintf(req->table, sizeof(req->table), "%.31s", req->pairs[i].val);
        memmove(&req->pairs[i], &req->pairs[i + 1],
                (size_t)(req->npairs - i - 1) * sizeof(req->pairs[0]));
        req->npairs--;
        i--;
    }
    return 0;
}

static int parse_selection(glex_t *lx, gql_req_t *req)
{    if (expect_tok(lx, GT_LBRACE, "字段选择集 { ... }") != 0)
    {
        return 1;
    }
    while (lx->kind == GT_IDENT)
    {
        /* v7.0 第3步：字段选择集延迟校验——解析期只收集字段名（上限 16、列名 31），
         * 执行期按目标表 schema（学生表 / 通用表）校验字段是否存在并投影 */
        int dup = 0;
        for (int i = 0; i < req->nfields; i++)
        {
            if (strcmp(req->fields[i], lx->text) == 0)
            {
                dup = 1;
                break;
            }
        }
        if (!dup)
        {
            if (req->nfields >= STMT_MAX_COLS)
            {
                fprintf(stderr, "GraphQL 错误：字段选择过多（最多 %d 个）\n", STMT_MAX_COLS);
                return 1;
            }
            snprintf(req->fields[req->nfields], sizeof(req->fields[0]), "%.31s", lx->text);
            req->nfields++;
        }
        lex_next(lx);
        if (lx->kind == GT_LBRACE)
        {
            fprintf(stderr, "GraphQL 错误：不支持嵌套字段\n");
            return 1;
        }
    }
    if (expect_tok(lx, GT_RBRACE, "}") != 0)
    {
        return 1;
    }
    if (req->nfields == 0)
    {
        fprintf(stderr, "GraphQL 错误：至少选择一个字段\n");
        return 1;
    }
    return 0;
}

int gql_parse_with_vars(const char *text, const gql_pair_t *vars, int nvars,
                        gql_req_t *out)
{
    memset(out, 0, sizeof(*out));
    if (vars != NULL && nvars > 0)
    {
        int n = nvars < 16 ? nvars : 16;
        for (int i = 0; i < n; i++)
        {
            out->vars[i] = vars[i];
        }
        out->nvars = n;
    }
    glex_t lx;
    lx.p = (text != NULL) ? text : "";
    lex_next(&lx);

    out->op = GQL_OP_QUERY;
    if (lx.kind == GT_IDENT &&
        (strcmp(lx.text, "mutation") == 0 || strcmp(lx.text, "query") == 0))
    {
        if (strcmp(lx.text, "mutation") == 0)
        {
            out->op = GQL_OP_MUTATION;
        }
        lex_next(&lx);
        if (lx.kind == GT_IDENT)
        {
            lex_next(&lx);
        }
        if (lx.kind == GT_LPAREN && parse_vardefs(&lx, out) != 0)
        {
            return 1;
        }
    }
    else if (lx.kind != GT_LBRACE)
    {
        fprintf(stderr, "GraphQL 错误：需要 query/mutation 或 { 开头\n");
        return 1;
    }

    if (expect_tok(&lx, GT_LBRACE, "{") != 0)
    {
        return 1;
    }
    if (lx.kind != GT_IDENT)
    {
        fprintf(stderr, "GraphQL 错误：需要根字段名\n");
        return 1;
    }
    char root[64];
    snprintf(root, sizeof(root), "%.31s", lx.text);
    lex_next(&lx);
    if (lx.kind == GT_COLON)
    {
        fprintf(stderr, "GraphQL 错误：不支持别名\n");
        return 1;
    }
    if (out->op == GQL_OP_QUERY && strcmp(root, "students") == 0)
    {
        out->root = GQL_STUDENTS;
    }
    else if (out->op == GQL_OP_QUERY && strcmp(root, "student") == 0)
    {
        out->root = GQL_STUDENT;
    }
    else if (out->op == GQL_OP_QUERY)
    {
        /* 任意表名作根字段：按列表查询 */
        if (!db_table_name_ok(root) || strcmp(root, "table") == 0)
        {
            fprintf(stderr, "GraphQL 错误：未知根字段 %s\n", root);
            return 1;
        }
        out->root = GQL_STUDENTS;
        snprintf(out->table, sizeof(out->table), "%.31s", root);
    }
    else if (out->op == GQL_OP_MUTATION && strcmp(root, "insertStudent") == 0)
    {
        out->root = GQL_INSERT;
    }
    else if (out->op == GQL_OP_MUTATION && strcmp(root, "updateStudent") == 0)
    {
        out->root = GQL_UPDATE;
    }
    else if (out->op == GQL_OP_MUTATION && strcmp(root, "deleteStudent") == 0)
    {
        out->root = GQL_DELETE;
    }
    else
    {
        fprintf(stderr, "GraphQL 错误：未知根字段 %s\n", root);
        return 1;
    }
    if (parse_args(&lx, out) != 0)
    {
        return 1;
    }
    if (extract_table_arg(out) != 0)
    {
        return 1;
    }
    if (parse_selection(&lx, out) != 0)
    {
        return 1;
    }
    if (expect_tok(&lx, GT_RBRACE, "}") != 0)
    {
        return 1;
    }
    if (lx.kind != GT_EOF)
    {
        fprintf(stderr, "GraphQL 错误：只支持单个根字段\n");
        return 1;
    }

    /* 语义提取 */
    if (out->root == GQL_STUDENTS)
    {
        for (int i = 0; i < out->npairs; i++)
        {
            if (strcmp(out->pairs[i].name, "id") == 0)
            {
                if (parse_i64(out->pairs[i].val, &out->id) != 0)
                {
                    fprintf(stderr, "GraphQL 错误：id 须为整数\n");
                    return 1;
                }
                out->has_id = 1;
            }
            else if (strcmp(out->pairs[i].name, "first") == 0)
            {
                int64_t v = 0;
                if (parse_i64(out->pairs[i].val, &v) != 0 || v < 0)
                {
                    fprintf(stderr, "GraphQL 错误：first 须为非负整数\n");
                    return 1;
                }
                out->has_first = 1;
                out->first = (v > 1000000) ? 1000000 : (int)v;
            }
            else if (strcmp(out->pairs[i].name, "minId") == 0)
            {
                if (parse_i64(out->pairs[i].val, &out->min_id) != 0)
                {
                    fprintf(stderr, "GraphQL 错误：minId 须为整数\n");
                    return 1;
                }
                out->has_min = 1;
            }
            else if (strcmp(out->pairs[i].name, "maxId") == 0)
            {
                if (parse_i64(out->pairs[i].val, &out->max_id) != 0)
                {
                    fprintf(stderr, "GraphQL 错误：maxId 须为整数\n");
                    return 1;
                }
                out->has_max = 1;
            }
            else
            {
                fprintf(stderr, "GraphQL 错误：students 只支持 id/first/minId/maxId 参数\n");
                return 1;
            }
        }
        if (out->has_id && (out->has_min || out->has_max))
        {
            fprintf(stderr, "GraphQL 错误：id 与 minId/maxId 不能同时使用\n");
            return 1;
        }
        return 0;
    }
    if (out->root == GQL_STUDENT)
    {
        int i = find_pair(out, "id");
        if (i < 0 || out->npairs != 1 || parse_i64(out->pairs[i].val, &out->id) != 0)
        {
            fprintf(stderr, "GraphQL 错误：student 需要 id 参数\n");
            return 1;
        }
        out->has_id = 1;
        return 0;
    }
    if (out->root == GQL_DELETE)
    {
        int i = find_pair(out, "id");
        if (i < 0 || out->npairs != 1 || parse_i64(out->pairs[i].val, &out->id) != 0)
        {
            fprintf(stderr, "GraphQL 错误：deleteStudent 需要 id 参数\n");
            return 1;
        }
        char idbuf[32];
        snprintf(idbuf, sizeof(idbuf), "%lld", (long long)out->id);
        if (stmt_parse_delete(idbuf, &out->stmt) != 0)
        {
            return 1;
        }
        out->has_id = 1;
        return 0;
    }
    if (out->root == GQL_INSERT)
    {
        for (int i = 0; i < out->npairs; i++)
        {
            if (!is_col(out->pairs[i].name))
            {
                fprintf(stderr, "GraphQL 错误：未知字段 %s\n", out->pairs[i].name);
                return 1;
            }
        }
        char csv[1024];
        size_t pos = 0;
        csv[0] = '\0';
        for (size_t c = 0; c < sizeof(GQL_COLS) / sizeof(GQL_COLS[0]); c++)
        {
            int i = find_pair(out, GQL_COLS[c]);
            if (i < 0)
            {
                fprintf(stderr, "GraphQL 错误：insertStudent 缺少字段 %s\n", GQL_COLS[c]);
                return 1;
            }
            int n;
            if (is_int_col(GQL_COLS[c]))
            {
                n = snprintf(csv + pos, sizeof(csv) - pos, "%s%s",
                             out->pairs[i].val, c + 1 < 11 ? "," : "");
            }
            else
            {
                /* 文本一律双引号包裹，双引号翻倍 */
                size_t pn = pos;
                csv[pn++] = '"';
                for (const char *p = out->pairs[i].val; *p != '\0' && pn + 2 < sizeof(csv); p++)
                {
                    if (*p == '"' && pn + 2 < sizeof(csv))
                    {
                        csv[pn++] = '"';
                    }
                    csv[pn++] = *p;
                }
                csv[pn++] = '"';
                if (c + 1 < 11)
                {
                    csv[pn++] = ',';
                }
                csv[pn] = '\0';
                pos = pn;
                continue;
            }
            if (n < 0 || (size_t)n >= sizeof(csv) - pos)
            {
                fprintf(stderr, "GraphQL 错误：insertStudent 参数过长\n");
                return 1;
            }
            pos += (size_t)n;
        }
        if (stmt_parse_insert(csv, &out->stmt) != 0)
        {
            return 1;
        }
        out->has_id = 1;
        out->id = out->stmt.qid;
        out->npairs = out->npairs;
        return 0;
    }
    /* UPDATE */
    {
        int i = find_pair(out, "id");
        if (i < 0 || parse_i64(out->pairs[i].val, &out->id) != 0)
        {
            fprintf(stderr, "GraphQL 错误：updateStudent 需要 id 参数\n");
            return 1;
        }
        out->has_id = 1;
        int nassign = 0;
        for (int k = 0; k < out->npairs; k++)
        {
            if (strcmp(out->pairs[k].name, "id") != 0)
            {
                nassign++;
            }
        }
        if (nassign == 0)
        {
            fprintf(stderr, "GraphQL 错误：updateStudent 需要至少一个字段\n");
            return 1;
        }
        return 0;
    }
}

int gql_parse(const char *text, gql_req_t *out)
{
    return gql_parse_with_vars(text, NULL, 0, out);
}

/* 解析 variables 对象：{"id":2,"name":"x"}，只收标量 */
int gql_parse_vars_json(const char *text, gql_pair_t *vars, int *nvars_out)
{
    *nvars_out = 0;
    if (text == NULL)
    {
        return 0;
    }
    glex_t lx;
    lx.p = text;
    lex_next(&lx);
    if (expect_tok(&lx, GT_LBRACE, "{") != 0)
    {
        return 1;
    }
    while (lx.kind != GT_RBRACE)
    {
        if (lx.kind != GT_STR)
        {
            fprintf(stderr, "GraphQL 错误：variables 键须为字符串\n");
            return 1;
        }
        if (*nvars_out >= 16)
        {
            fprintf(stderr, "GraphQL 错误：variables 过多\n");
            return 1;
        }
        gql_pair_t *pr = &vars[*nvars_out];
        memset(pr, 0, sizeof(*pr));
        snprintf(pr->name, sizeof(pr->name), "%.31s", lx.text);
        lex_next(&lx);
        if (expect_tok(&lx, GT_COLON, ":") != 0)
        {
            return 1;
        }
        if (lx.kind != GT_INT && lx.kind != GT_STR && lx.kind != GT_IDENT)
        {
            fprintf(stderr, "GraphQL 错误：variables 只支持标量值\n");
            return 1;
        }
        snprintf(pr->val, sizeof(pr->val), "%.255s", lx.text);
        lex_next(&lx);
        (*nvars_out)++;
        if (lx.kind == GT_EOF)
        {
            fprintf(stderr, "GraphQL 错误：variables 未闭合\n");
            return 1;
        }
    }
    return 0;
}
