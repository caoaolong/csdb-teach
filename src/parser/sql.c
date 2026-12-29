#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "sql.h"
#include "stmt.h"
#include "catalog.h"

/* 线程局部解析错误：既打印到 stderr（保留原诊断），也供 HTTP 接口返回给客户端 */
static _Thread_local char g_sql_err[512];

static void sql_errf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_sql_err, sizeof(g_sql_err), fmt, ap);
    va_end(ap);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

const char *sql_last_error(void)
{
    return g_sql_err;
}

/* INSERT 值字符串池：每次 sql_parse 重置，stmt_t 内只保存指针，避免大字段撑爆结构体 */
typedef struct sql_arena_block_s
{
    struct sql_arena_block_s *next;
    size_t cap;
    size_t used;
    char data[];
} sql_arena_block_t;

static _Thread_local sql_arena_block_t *g_sql_arena = NULL;

static void sql_arena_reset(void)
{
    sql_arena_block_t *b = g_sql_arena;
    while (b != NULL)
    {
        sql_arena_block_t *nx = b->next;
        free(b);
        b = nx;
    }
    g_sql_arena = NULL;
}

static const char *sql_arena_dup(const char *s)
{
    size_t len = (s != NULL) ? strlen(s) : 0;
    size_t need = len + 1;
    sql_arena_block_t *b = g_sql_arena;
    if (b == NULL || b->cap - b->used < need)
    {
        size_t cap = need > 65536 ? need : 65536;
        sql_arena_block_t *nb = (sql_arena_block_t *)malloc(sizeof(*nb) + cap);
        if (nb == NULL)
        {
            return NULL;
        }
        nb->next = b;
        nb->cap = cap;
        nb->used = 0;
        g_sql_arena = nb;
        b = nb;
    }
    char *dst = b->data + b->used;
    if (len > 0)
    {
        memcpy(dst, s, len);
    }
    dst[len] = '\0';
    b->used += need;
    return dst;
}

/* 小词法 */
typedef enum
{
    T_EOF,
    T_IDENT,
    T_NUM,
    T_STR,
    T_EQ,
    T_NE,
    T_GE,
    T_GT,
    T_LE,
    T_LT,
    T_COMMA,
    T_LPAREN,
    T_RPAREN,
    T_STAR,
    T_SEMI
} tok_t;

#define SQLLEX_TEXT_MAX 16384

typedef struct
{
    const char *p;
    tok_t kind;
    char text[SQLLEX_TEXT_MAX];
} lexer_t;

/* SQL 解析器对象 */
typedef struct sql_parser_t
{
    const char *sql;
    lexer_t lexer;
    stmt_t *stmt;

    int (*init)(struct sql_parser_t *parser, const char *sql, stmt_t *stmt);
    int (*parse)(struct sql_parser_t *parser);
    int (*parse_select)(struct sql_parser_t *parser);
    int (*parse_delete)(struct sql_parser_t *parser);
    int (*parse_update)(struct sql_parser_t *parser);
    int (*parse_insert)(struct sql_parser_t *parser);
    int (*parse_show)(struct sql_parser_t *parser);
    int (*parse_create)(struct sql_parser_t *parser);
    int (*parse_drop)(struct sql_parser_t *parser);
    int (*parse_describe)(struct sql_parser_t *parser);
} sql_parser_t;

static void lex_next(lexer_t *lx)
{
    const char *p = lx->p;
    for (;;)
    {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == '\f' || *p == '\v')
        {
            p++;
        }
        if (p[0] == '-' && p[1] == '-' &&
            (p[2] == '\0' || isspace((unsigned char)p[2])))
        {
            while (*p != '\0' && *p != '\n')
            {
                p++;
            }
            continue;
        }
        if (p[0] == '#')
        {
            while (*p != '\0' && *p != '\n')
            {
                p++;
            }
            continue;
        }
        if (p[0] == '/' && p[1] == '*')
        {
            const char *e = strstr(p + 2, "*/");
            p = (e != NULL) ? e + 2 : p + strlen(p);
            continue;
        }
        break;
    }
    lx->p = p;
    lx->text[0] = '\0';
    if (*p == '\0')
    {
        lx->kind = T_EOF;
        return;
    }
    if (*p == '=')
    {
        lx->kind = T_EQ;
        lx->p++;
        return;
    }
    if ((*p == '<' && p[1] == '>') || (*p == '!' && p[1] == '='))
    {
        lx->kind = T_NE;
        lx->p += 2;
        return;
    }
    if (*p == '>' || *p == '<')
    {
        int eq = (p[1] == '=');
        lx->kind = (*p == '>') ? (eq ? T_GE : T_GT) : (eq ? T_LE : T_LT);
        lx->p += eq ? 2 : 1;
        return;
    }
    if (*p == ',')
    {
        lx->kind = T_COMMA;
        lx->p++;
        return;
    }
    if (*p == '(')
    {
        lx->kind = T_LPAREN;
        lx->p++;
        return;
    }
    if (*p == ')')
    {
        lx->kind = T_RPAREN;
        lx->p++;
        return;
    }
    if (*p == '*')
    {
        lx->kind = T_STAR;
        lx->p++;
        return;
    }
    if (*p == ';')
    {
        lx->kind = T_SEMI;
        lx->p++;
        return;
    }
    if (*p == '`')
    {
        p++;
        size_t n = 0;
        while (*p != '\0')
        {
            if (*p == '`')
            {
                if (p[1] == '`')
                {
                    if (n + 1 < sizeof(lx->text))
                    {
                        lx->text[n++] = '`';
                    }
                    p += 2;
                    continue;
                }
                p++;
                break;
            }
            if (n + 1 < sizeof(lx->text))
            {
                lx->text[n++] = *p;
            }
            p++;
        }
        lx->text[n] = '\0';
        lx->p = p;
        lx->kind = T_IDENT;
        while (*lx->p == '.' &&
               (isalpha((unsigned char)lx->p[1]) || lx->p[1] == '_' ||
                ((unsigned char)lx->p[1] >= 0x80) || lx->p[1] == '`'))
        {
            if (n + 1 < sizeof(lx->text))
            {
                lx->text[n++] = '.';
            }
            lx->p++;
            if (*lx->p == '`')
            {
                lx->p++;
                while (*lx->p != '\0' && *lx->p != '`')
                {
                    if (n + 1 < sizeof(lx->text))
                    {
                        lx->text[n++] = *lx->p;
                    }
                    lx->p++;
                }
                if (*lx->p == '`')
                {
                    lx->p++;
                }
            }
            else
            {
                while ((isalnum((unsigned char)*lx->p) || *lx->p == '_' ||
                        ((unsigned char)*lx->p >= 0x80)) &&
                       n + 1 < sizeof(lx->text))
                {
                    lx->text[n++] = *lx->p++;
                }
            }
            lx->text[n] = '\0';
        }
        return;
    }
    if (*p == '\'' || *p == '"')
    {
        char q = *p++;
        size_t n = 0;
        while (*p != '\0')
        {
            if (*p == q)
            {
                if (p[1] == q)
                {
                    if (n + 1 < sizeof(lx->text))
                    {
                        lx->text[n++] = q;
                    }
                    p += 2;
                    continue;
                }
                p++;
                break;
            }
            if (*p == '\\' && p[1] != '\0')
            {
                p++;
                char c = *p++;
                switch (c)
                {
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case 't': c = '\t'; break;
                case 'b': c = '\b'; break;
                case '0': c = '\0'; break;
                case 'Z': c = 26; break;
                default: break;
                }
                if (n + 1 < sizeof(lx->text))
                {
                    lx->text[n++] = c;
                }
                continue;
            }
            if (n + 1 < sizeof(lx->text))
            {
                lx->text[n++] = *p;
            }
            p++;
        }
        lx->text[n] = '\0';
        lx->p = p;
        lx->kind = T_STR;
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
        /* 可选小数部分（HAVING AVG(...) > 80.5） */
        if (*p == '.' && isdigit((unsigned char)p[1]) && n + 2 < sizeof(lx->text))
        {
            lx->text[n++] = *p++;
            while (isdigit((unsigned char)*p) && n + 1 < sizeof(lx->text))
            {
                lx->text[n++] = *p++;
            }
        }
        lx->text[n] = '\0';
        lx->p = p;
        lx->kind = T_NUM;
        return;
    }
    if (isalpha((unsigned char)*p) || *p == '_' || ((unsigned char)*p >= 0x80))
    {
        size_t n = 0;
        while ((isalnum((unsigned char)*p) || *p == '_' || ((unsigned char)*p >= 0x80)) &&
               n + 1 < sizeof(lx->text))
        {
            lx->text[n++] = *p++;
        }
        lx->text[n] = '\0';
        lx->p = p;
        lx->kind = T_IDENT;
        /* alias.col / table.col：点号后仍是标识符时收成一个列引用 */
        while (*lx->p == '.' &&
               (isalpha((unsigned char)lx->p[1]) || lx->p[1] == '_' ||
                ((unsigned char)lx->p[1] >= 0x80)))
        {
            if (n + 1 < sizeof(lx->text))
            {
                lx->text[n++] = *lx->p;
            }
            lx->p++;
            while ((isalnum((unsigned char)*lx->p) || *lx->p == '_' ||
                    ((unsigned char)*lx->p >= 0x80)) &&
                   n + 1 < sizeof(lx->text))
            {
                lx->text[n++] = *lx->p++;
            }
            lx->text[n] = '\0';
        }
        return;
    }
    /* 中文逗号/括号等：跳过 */
    lx->p++;
    lex_next(lx);
}

/* 忽略大小写比较 */
static int kw_is(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0')
    {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
        {
            return 0;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* 聚合关键字 -> 枚举；非聚合返回 AGG_NONE */
static agg_func_t agg_keyword(const char *s)
{
    if (kw_is(s, "count"))
        return AGG_COUNT;
    if (kw_is(s, "sum"))
        return AGG_SUM;
    if (kw_is(s, "avg"))
        return AGG_AVG;
    if (kw_is(s, "min"))
        return AGG_MIN;
    if (kw_is(s, "max"))
        return AGG_MAX;
    return AGG_NONE;
}

/* WHERE id = N（SELECT/UPDATE/DELETE 共用） */
static int parse_where_id(lexer_t *lx, char *idbuf, size_t cap)
{
    if (lx->kind != T_IDENT || !kw_is(lx->text, "where"))
    {
        sql_errf("SQL 错误：需要 WHERE id = N\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_IDENT || !kw_is(lx->text, "id"))
    {
        sql_errf("SQL 错误：只支持 WHERE id = N\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_EQ)
    {
        sql_errf("SQL 错误：WHERE 后需要 =\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_NUM)
    {
        sql_errf("SQL 错误：id 须为数字\n");
        return 1;
    }
    snprintf(idbuf, cap, "%s", lx->text);
    lex_next(lx);
    return 0;
}

/* 数字 token 转 i64 并推进 */
static int parse_num_val(lexer_t *lx, int64_t *out)
{
    if (lx->kind != T_NUM)
    {
        sql_errf("SQL 错误：需要数字\n");
        return 1;
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "%.31s", lx->text);
    lex_next(lx);
    char *end = NULL;
    long long v = strtoll(buf, &end, 10);
    if (end == buf || *end != '\0')
    {
        sql_errf("SQL 错误：数字非法 %s\n", buf);
        return 1;
    }
    *out = (int64_t)v;
    return 0;
}

/* 可选 LIMIT 尾：LIMIT n / LIMIT offset,count / LIMIT n OFFSET m */
static int parse_limit_tail(lexer_t *lx, int *limit, int *offset)
{
    if (lx->kind != T_IDENT || !kw_is(lx->text, "limit"))
    {
        return 0;
    }
    lex_next(lx);
    int64_t v = 0;
    if (parse_num_val(lx, &v) != 0 || v < 0 || v > INT32_MAX)
    {
        sql_errf("SQL 错误：LIMIT 须为非负整数\n");
        return 1;
    }
    if (lx->kind == T_COMMA)
    {
        lex_next(lx);
        int64_t cnt = 0;
        if (parse_num_val(lx, &cnt) != 0 || cnt < 0 || cnt > INT32_MAX)
        {
            sql_errf("SQL 错误：LIMIT offset,count 须为非负整数\n");
            return 1;
        }
        if (offset != NULL)
        {
            *offset = (int)v;
        }
        *limit = (int)cnt;
        return 0;
    }
    *limit = (int)v;
    if (lx->kind == T_IDENT && kw_is(lx->text, "offset"))
    {
        lex_next(lx);
        int64_t off = 0;
        if (parse_num_val(lx, &off) != 0 || off < 0 || off > INT32_MAX)
        {
            sql_errf("SQL 错误：OFFSET 须为非负整数\n");
            return 1;
        }
        if (offset != NULL)
        {
            *offset = (int)off;
        }
    }
    return 0;
}

static int is_now_func(const char *s);

static int parse_wexpr_or(lexer_t *lx, stmt_t *out);

static int parse_join_clauses(lexer_t *lx, stmt_t *out);

/* MySQL 行锁尾缀：教学库当前接受语法但不额外实现行锁。
 * Quartz JDBC JobStore 的加锁查询会生成 SELECT ... FOR UPDATE。 */
static int parse_lock_clause_tail(lexer_t *lx)
{
    if (lx->kind != T_IDENT)
    {
        return 0;
    }
    if (kw_is(lx->text, "for"))
    {
        lex_next(lx);
        if (lx->kind == T_IDENT && kw_is(lx->text, "update"))
        {
            lex_next(lx);
            if (lx->kind == T_IDENT && kw_is(lx->text, "nowait"))
            {
                lex_next(lx);
            }
            else if (lx->kind == T_IDENT && kw_is(lx->text, "skip"))
            {
                lex_next(lx);
                if (lx->kind == T_IDENT && kw_is(lx->text, "locked"))
                {
                    lex_next(lx);
                }
            }
        }
        return 0;
    }
    if (kw_is(lx->text, "lock"))
    {
        lex_next(lx);
        if (lx->kind == T_IDENT && kw_is(lx->text, "in"))
        {
            lex_next(lx);
            if (lx->kind == T_IDENT && kw_is(lx->text, "share"))
            {
                lex_next(lx);
                if (lx->kind == T_IDENT && kw_is(lx->text, "mode"))
                {
                    lex_next(lx);
                }
            }
        }
    }
    return 0;
}

/* AND/OR 第二谓词：v7.0 第3步起只存列名与原始值，列类型/下标由执行期 stmt_resolve 解析 */
static int parse_pred2(lexer_t *lx, stmt_t *out)
{
    int is_or = kw_is(lx->text, "or");
    lex_next(lx);
    if (lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：AND/OR 后需要列名\n");
        return 1;
    }
    snprintf(out->pred2.col_name, sizeof(out->pred2.col_name), "%.31s", lx->text);
    lex_next(lx);
    filter_op_t op;
    if (lx->kind == T_EQ)
        op = FILT_EQ;
    else if (lx->kind == T_NE)
        op = FILT_NE;
    else if (lx->kind == T_GE)
        op = FILT_GE;
    else if (lx->kind == T_GT)
        op = FILT_GT;
    else if (lx->kind == T_LE)
        op = FILT_LE;
    else if (lx->kind == T_LT)
        op = FILT_LT;
    else if (lx->kind == T_IDENT && kw_is(lx->text, "like"))
        op = FILT_LIKE;
    else
    {
        sql_errf("SQL 错误：第二个条件只支持 = / >= / > / <= / < / LIKE\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_NUM && lx->kind != T_STR && lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：AND/OR 后需要值\n");
        return 1;
    }
    out->has_pred2 = 1;
    out->or_flag = is_or;
    out->pred2.col = -1;
    out->pred2.op = op;
    out->pred2.ival = 0;
    out->pred2.val_num = (lx->kind == T_NUM) ? 1 : 0;
    snprintf(out->pred2.sval, sizeof(out->pred2.sval), "%.255s", lx->text);
    lex_next(lx);
    return 0;
}

/* 单个 ORDER BY 项：聚合表达式或列名，只存名字；尾随 ASC/DESC 写入 desc */
static int parse_order_item(lexer_t *lx, stmt_order_t *o)
{
    memset(o, 0, sizeof(*o));
    o->col = -1;
    o->order_agg_col = -1;
    agg_func_t oaf = agg_keyword(lx->text);
    if (oaf != AGG_NONE)
    {
        /* ORDER BY COUNT(*) / AVG(score) ...（分组聚合排序） */
        lex_next(lx); /* 函数名 */
        if (lx->kind != T_LPAREN)
        {
            sql_errf("SQL 错误：ORDER BY 聚合后需要 (\n");
            return 1;
        }
        lex_next(lx);
        if (oaf == AGG_COUNT && lx->kind == T_STAR)
        {
            lex_next(lx);
        }
        else
        {
            if (lx->kind != T_IDENT)
            {
                sql_errf("SQL 错误：ORDER BY 聚合需要列参数\n");
                return 1;
            }
            snprintf(o->agg_col_name, sizeof(o->agg_col_name), "%.63s", lx->text);
            lex_next(lx);
        }
        if (lx->kind != T_RPAREN)
        {
            sql_errf("SQL 错误：ORDER BY 聚合缺少 )\n");
            return 1;
        }
        lex_next(lx);
        o->order_is_agg = 1;
        o->order_agg_func = (int)oaf;
    }
    else
    {
        if (lx->kind != T_IDENT)
        {
            sql_errf("SQL 错误：ORDER BY 后需要列名或聚合函数\n");
            return 1;
        }
        snprintf(o->col_name, sizeof(o->col_name), "%.63s", lx->text);
        lex_next(lx);
    }
    o->desc = 0;
    if (lx->kind == T_IDENT && kw_is(lx->text, "desc"))
    {
        o->desc = 1;
        lex_next(lx);
    }
    else if (lx->kind == T_IDENT && kw_is(lx->text, "asc"))
    {
        lex_next(lx);
    }
    return 0;
}

/* 可选 ORDER BY 尾（多列，无则不动 out） */
static int parse_order_tail(lexer_t *lx, stmt_t *out)
{
    if (lx->kind != T_IDENT || !kw_is(lx->text, "order"))
    {
        return 0;
    }
    lex_next(lx);
    if (lx->kind != T_IDENT || !kw_is(lx->text, "by"))
    {
        sql_errf("SQL 错误：ORDER 后需要 BY\n");
        return 1;
    }
    lex_next(lx);
    int n = 0;
    for (;;)
    {
        if (lx->kind != T_IDENT)
        {
            sql_errf("SQL 错误：ORDER BY 后需要列名或聚合函数\n");
            return 1;
        }
        if (n >= STMT_MAX_ORDER)
        {
            sql_errf("SQL 错误：ORDER BY 最多 %d 列\n", STMT_MAX_ORDER);
            return 1;
        }
        if (parse_order_item(lx, &out->order[n]) != 0)
        {
            return 1;
        }
        n++;
        if (lx->kind != T_COMMA)
        {
            break;
        }
        lex_next(lx);
    }
    out->has_order = 1;
    out->norder = n;
    return 0;
}

/* HAVING <聚合> <比较符> <值>（GROUP BY 之后，ORDER BY 之前）；列名/阈值类型推迟到执行期解析 */
static int parse_having(lexer_t *lx, stmt_t *out)
{
    if (lx->kind != T_IDENT || !kw_is(lx->text, "having"))
    {
        return 0;
    }
    lex_next(lx);
    if (lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：HAVING 后需要聚合条件，如 COUNT(*) > 1\n");
        return 1;
    }
    agg_func_t af = agg_keyword(lx->text);
    if (af == AGG_NONE)
    {
        sql_errf("SQL 错误：HAVING 只支持聚合条件（普通列过滤请写在 WHERE）\n");
        return 1;
    }
    lex_next(lx); /* 函数名 */
    if (lx->kind != T_LPAREN)
    {
        sql_errf("SQL 错误：HAVING 聚合后需要 (\n");
        return 1;
    }
    lex_next(lx);
    char colname[STMT_COLREF_LEN];
    colname[0] = '\0';
    if (af == AGG_COUNT && lx->kind == T_STAR)
    {
        lex_next(lx);
    }
    else
    {
        if (lx->kind != T_IDENT)
        {
            sql_errf("SQL 错误：HAVING 聚合需要列参数（COUNT 可用 *）\n");
            return 1;
        }
        snprintf(colname, sizeof(colname), "%.63s", lx->text);
        lex_next(lx);
    }
    if (lx->kind != T_RPAREN)
    {
        sql_errf("SQL 错误：HAVING 聚合缺少 )\n");
        return 1;
    }
    lex_next(lx);

    filter_op_t op;
    if (lx->kind == T_EQ)
        op = FILT_EQ;
    else if (lx->kind == T_NE)
        op = FILT_NE;
    else if (lx->kind == T_GE)
        op = FILT_GE;
    else if (lx->kind == T_GT)
        op = FILT_GT;
    else if (lx->kind == T_LE)
        op = FILT_LE;
    else if (lx->kind == T_LT)
        op = FILT_LT;
    else
    {
        sql_errf("SQL 错误：HAVING 比较只支持 = / >= / > / <= / <\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_NUM && lx->kind != T_STR && lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：HAVING 阈值非法\n");
        return 1;
    }

    stmt_having_t *h = &out->having;
    memset(h, 0, sizeof(*h));
    h->active = 1;
    h->func = (int)af;
    snprintf(h->col_name, sizeof(h->col_name), "%s", colname);
    h->col = -1;
    h->op = op;
    h->raw_is_num = (lx->kind == T_NUM) ? 1 : 0;
    snprintf(h->raw_val, sizeof(h->raw_val), "%.255s", lx->text);
    lex_next(lx);
    return 0;
}

/* 可选 GROUP BY 单列，随后可选 HAVING */
static int parse_group_having_tail(lexer_t *lx, stmt_t *out)
{
    if (lx->kind == T_IDENT && kw_is(lx->text, "group"))
    {
        lex_next(lx);
        if (lx->kind != T_IDENT || !kw_is(lx->text, "by"))
        {
            sql_errf("SQL 错误：GROUP 后需要 BY\n");
            return 1;
        }
        lex_next(lx);
        if (lx->kind != T_IDENT)
        {
            sql_errf("SQL 错误：GROUP BY 后需要列名\n");
            return 1;
        }
        snprintf(out->group_col_name, sizeof(out->group_col_name), "%.63s", lx->text);
        lex_next(lx);
        if (lx->kind == T_COMMA)
        {
            sql_errf("SQL 错误：教学版暂不支持多列 GROUP BY\n");
            return 1;
        }
        out->has_group = 1;
        out->group_col = -1;
    }
    if (parse_having(lx, out) != 0)
    {
        return 1;
    }
    return 0;
}

static int is_select_tail_kw(const char *s)
{
    return kw_is(s, "from") || kw_is(s, "where") || kw_is(s, "group") ||
           kw_is(s, "order") || kw_is(s, "limit") || kw_is(s, "having") ||
           kw_is(s, "union") || kw_is(s, "for") || kw_is(s, "lock") ||
           kw_is(s, "nowait") || kw_is(s, "join") || kw_is(s, "inner") ||
           kw_is(s, "left") || kw_is(s, "right") || kw_is(s, "cross") ||
           kw_is(s, "outer") || kw_is(s, "on");
}

static int is_from_tail_kw(const char *s)
{
    return kw_is(s, "where") || kw_is(s, "group") || kw_is(s, "order") ||
           kw_is(s, "limit") || kw_is(s, "having") || kw_is(s, "union") ||
           kw_is(s, "for") || kw_is(s, "lock") || kw_is(s, "join") ||
           kw_is(s, "inner") || kw_is(s, "left") || kw_is(s, "right") ||
           kw_is(s, "cross") || kw_is(s, "outer") || kw_is(s, "on");
}

static int name_eq_ci(const char *a, const char *b)
{
    if (a == NULL || b == NULL)
    {
        return 0;
    }
    while (*a != '\0' && *b != '\0')
    {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
        {
            return 0;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* 单表查询把 table.col / alias.col 收成裸列名，后续按单表 schema 解析。 */
static void strip_one_qual(char *name, const char *table, const char *alias)
{
    if (name == NULL || name[0] == '\0')
    {
        return;
    }
    char *dot = strchr(name, '.');
    if (dot == NULL || dot == name || dot[1] == '\0')
    {
        return;
    }
    *dot = '\0';
    if (name_eq_ci(name, table) || (alias != NULL && alias[0] != '\0' && name_eq_ci(name, alias)))
    {
        memmove(name, dot + 1, strlen(dot + 1) + 1);
    }
    else
    {
        *dot = '.';
    }
}

static void stmt_strip_quals(stmt_t *st)
{
    if (st == NULL || st->njoins > 0)
    {
        return;
    }
    const char *table = st->table;
    const char *alias = st->table_alias;
    for (int i = 0; i < st->nproj; i++)
    {
        strip_one_qual(st->proj_name[i], table, alias);
    }
    for (int i = 0; i < st->nsel; i++)
    {
        strip_one_qual(st->sel_col_name[i], table, alias);
    }
    for (int i = 0; i < st->nagg; i++)
    {
        strip_one_qual(st->agg_col_name[i], table, alias);
    }
    strip_one_qual(st->group_col_name, table, alias);
    strip_one_qual(st->having.col_name, table, alias);
    strip_one_qual(st->filter_col_name, table, alias);
    strip_one_qual(st->pred2.col_name, table, alias);
    for (int i = 0; i < st->norder; i++)
    {
        strip_one_qual(st->order[i].col_name, table, alias);
        strip_one_qual(st->order[i].agg_col_name, table, alias);
    }
    for (int i = 0; i < st->nconds; i++)
    {
        strip_one_qual(st->conds[i].col_name, table, alias);
        strip_one_qual(st->conds[i].rhs_name, table, alias);
    }
}

/* 可选列别名：AS alias 或裸 alias（不吞掉 FROM/WHERE 等尾巴关键字） */
static void parse_alias_opt(lexer_t *lx, char *out, size_t cap)
{
    if (out != NULL && cap > 0)
    {
        out[0] = '\0';
    }
    if (lx->kind == T_IDENT && kw_is(lx->text, "as"))
    {
        lex_next(lx);
        if (lx->kind == T_IDENT || lx->kind == T_STR)
        {
            if (out != NULL && cap > 0)
            {
                snprintf(out, cap, "%.31s", lx->text);
            }
            lex_next(lx);
        }
    }
    else if (lx->kind == T_IDENT && !is_select_tail_kw(lx->text))
    {
        if (out != NULL && cap > 0)
        {
            snprintf(out, cap, "%.31s", lx->text);
        }
        lex_next(lx);
    }
}

static int parse_select(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    /* SELECT [DISTINCT] (*|列清单|聚合清单) FROM <表> ...
     * v7.0 第3步：列名只记名字，不在解析期映射学生表下标 */
    lex_next(lx);
    int distinct = 0;
    if (lx->kind == T_IDENT && kw_is(lx->text, "distinct"))
    {
        distinct = 1;
        lex_next(lx);
    }
    char projname[STMT_MAX_COLS][STMT_COLREF_LEN];
    char proj_alias[STMT_MAX_COLS][GEN_NAME_LEN];
    memset(proj_alias, 0, sizeof(proj_alias));
    int nproj = 0;
    int agg_fn[STMT_MAX_COLS];
    char agg_argname[STMT_MAX_COLS][STMT_COLREF_LEN];
    char agg_alias[STMT_MAX_COLS][GEN_NAME_LEN];
    memset(agg_alias, 0, sizeof(agg_alias));
    int nagg = 0;
    int item_agg[STMT_MAX_COLS];
    int item_ref[STMT_MAX_COLS];
    int item_is_const[STMT_MAX_COLS];
    int item_const_null[STMT_MAX_COLS];
    memset(item_const_null, 0, sizeof(item_const_null));
    char item_const_val[STMT_MAX_COLS][256];
    char item_const_name[STMT_MAX_COLS][64];
    char item_alias[STMT_MAX_COLS][GEN_NAME_LEN];
    memset(item_alias, 0, sizeof(item_alias));
    char item_col[STMT_MAX_COLS][STMT_COLREF_LEN];
    int nsel = 0;
    int nconst = 0;
    int list_has_agg = 0;
    int list_has_col = 0;
    if (lx->kind == T_STAR)
    {
        lex_next(lx);
        list_has_col = 1;
    }
    else
    {
        for (;;)
        {
            if (nsel >= STMT_MAX_COLS)
            {
                sql_errf("SQL 错误：SELECT 列表最多 %d 项\n", STMT_MAX_COLS);
                return 1;
            }
            int is_const_item = (lx->kind == T_NUM || lx->kind == T_STR ||
                                 (lx->kind == T_IDENT && kw_is(lx->text, "null")));
            if (is_const_item)
            {
                memset(&item_agg[nsel], 0, sizeof(item_agg[nsel]));
                item_agg[nsel] = 0;
                item_is_const[nsel] = 1;
                item_ref[nsel] = -1;
                item_col[nsel][0] = '\0';
                char raw[64];
                if (lx->kind == T_STR)
                {
                    snprintf(raw, sizeof(raw), "'%.48s'", lx->text);
                    snprintf(item_const_val[nsel], sizeof(item_const_val[nsel]), "%.255s", lx->text);
                }
                else if (lx->kind == T_IDENT)
                {
                    snprintf(raw, sizeof(raw), "NULL");
                    item_const_val[nsel][0] = '\0';
                    item_const_null[nsel] = 1;
                }
                else
                {
                    snprintf(raw, sizeof(raw), "%.48s", lx->text);
                    snprintf(item_const_val[nsel], sizeof(item_const_val[nsel]), "%.255s", lx->text);
                }
                snprintf(item_const_name[nsel], sizeof(item_const_name[nsel]), "%s", raw);
                lex_next(lx);
                parse_alias_opt(lx, item_alias[nsel], sizeof(item_alias[nsel]));
                nsel++;
                nconst++;
            }
            else if (lx->kind != T_IDENT)
            {
                sql_errf("SQL 错误：SELECT 后需要 *、列名、常量或聚合函数\n");
                return 1;
            }
            else
            {
                agg_func_t af = agg_keyword(lx->text);
                if (af != AGG_NONE)
                {
                    /* COUNT(*) / COUNT(col) / SUM|AVG|MIN|MAX(col) */
                    lex_next(lx); /* 函数名 */
                    if (lx->kind != T_LPAREN)
                    {
                        sql_errf("SQL 错误：聚合函数 %s 后需要 (\n",
                                af == AGG_COUNT ? "COUNT" : "聚合");
                        return 1;
                    }
                    lex_next(lx); /* ( */
                    char argname[STMT_COLREF_LEN];
                    argname[0] = '\0';
                    if (af == AGG_COUNT && lx->kind == T_STAR)
                    {
                        lex_next(lx);
                    }
                    else
                    {
                        if (lx->kind != T_IDENT)
                        {
                            sql_errf("SQL 错误：%s 需要列参数（COUNT 可用 *）\n",
                                    af == AGG_COUNT ? "COUNT" : "该聚合函数");
                            return 1;
                        }
                        snprintf(argname, sizeof(argname), "%.63s", lx->text);
                        lex_next(lx);
                    }
                    if (lx->kind != T_RPAREN)
                    {
                        sql_errf("SQL 错误：聚合函数缺少 )\n");
                        return 1;
                    }
                    lex_next(lx); /* ) */
                    char alias[GEN_NAME_LEN];
                    parse_alias_opt(lx, alias, sizeof(alias));
                    if (nagg < STMT_MAX_COLS)
                    {
                        agg_fn[nagg] = (int)af;
                        snprintf(agg_argname[nagg], sizeof(agg_argname[nagg]), "%s", argname);
                        snprintf(agg_alias[nagg], sizeof(agg_alias[nagg]), "%s", alias);
                        item_agg[nsel] = 1;
                        item_is_const[nsel] = 0;
                        item_ref[nsel] = nagg;
                        item_col[nsel][0] = '\0';
                        snprintf(item_alias[nsel], sizeof(item_alias[nsel]), "%s", alias);
                        nsel++;
                        nagg++;
                    }
                    list_has_agg = 1;
                }
                else if (is_now_func(lx->text))
                {
                    /* SELECT NOW() / CURRENT_TIMESTAMP：无 FROM 时作为常量项，执行时再取当前时间 */
                    char fname[32];
                    snprintf(fname, sizeof(fname), "%.31s", lx->text);
                    lex_next(lx);
                    if (lx->kind == T_LPAREN)
                    {
                        lex_next(lx);
                        if (lx->kind != T_RPAREN)
                        {
                            sql_errf("SQL 错误：%s 的括号不完整\n", fname);
                            return 1;
                        }
                        lex_next(lx);
                    }
                    item_agg[nsel] = 0;
                    item_is_const[nsel] = 1;
                    item_ref[nsel] = -1;
                    item_col[nsel][0] = '\0';
                    item_const_val[nsel][0] = '\0';
                    snprintf(item_const_name[nsel], sizeof(item_const_name[nsel]), "%s", fname);
                    parse_alias_opt(lx, item_alias[nsel], sizeof(item_alias[nsel]));
                    nsel++;
                    nconst++;
                    out->const_nows |= (1u << (nconst - 1));
                }
                else
                {
                    char cname[STMT_COLREF_LEN];
                    snprintf(cname, sizeof(cname), "%.63s", lx->text);
                    int dup = 0;
                    for (int i = 0; i < nproj; i++)
                    {
                        if (strcmp(projname[i], cname) == 0)
                        {
                            dup = 1;
                            break;
                        }
                    }
                    char alias[GEN_NAME_LEN];
                    lex_next(lx);
                    parse_alias_opt(lx, alias, sizeof(alias));
                    if (!dup && nproj < STMT_MAX_COLS)
                    {
                        snprintf(projname[nproj], sizeof(projname[nproj]), "%s", cname);
                        snprintf(proj_alias[nproj], sizeof(proj_alias[nproj]), "%s", alias);
                        nproj++;
                    }
                    item_agg[nsel] = 0;
                    item_is_const[nsel] = 0;
                    item_ref[nsel] = -1;
                    snprintf(item_col[nsel], sizeof(item_col[nsel]), "%s", cname);
                    snprintf(item_alias[nsel], sizeof(item_alias[nsel]), "%s", alias);
                    nsel++;
                    list_has_col = 1;
                }
            }
            if (lx->kind != T_COMMA)
            {
                break;
            }
            lex_next(lx);
        }
        if (nproj == 0 && nagg == 0 && nconst == 0)
        {
            sql_errf("SQL 错误：SELECT 后需要 *、列名或聚合函数\n");
            return 1;
        }
        /* 聚合与普通列混用是否合法，要等解析到 GROUP BY 后才能判定 */
    }    if (lx->kind != T_IDENT || !kw_is(lx->text, "from"))
    {
        if (!list_has_agg && !list_has_col && nconst == nsel && nconst > 0)
        {
            /* SELECT 1 / SELECT 1 AS x / SELECT 'a', 2：无 FROM 的常量查询 */
            out->type = STMT_QUERY;
            out->is_const_select = 1;
            out->nconst = nconst;
            out->const_nulls = 0;
            out->is_const_select = 1;
            for (int i = 0; i < nconst && i < STMT_MAX_COLS; i++)
            {
                snprintf(out->const_vals[i], sizeof(out->const_vals[i]), "%s",
                         item_const_val[i]);
                if (item_const_null[i])
                {
                    out->const_nulls |= (1u << i);
                }
                if (item_alias[i][0] != '\0')
                {
                    snprintf(out->const_names[i], sizeof(out->const_names[i]), "%s",
                             item_alias[i]);
                }
                else
                {
                    snprintf(out->const_names[i], sizeof(out->const_names[i]), "%s",
                             item_const_name[i]);
                }
            }
            return 0;
        }
        sql_errf("SQL 错误：SELECT 后需要 FROM\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：FROM 后需要表名\n");
        return 1;
    }
    char tbl_name[32];
    snprintf(tbl_name, sizeof(tbl_name), "%.31s", lx->text);
    lex_next(lx);
    char tbl_alias[32];
    tbl_alias[0] = '\0';
    if (lx->kind == T_IDENT && kw_is(lx->text, "as"))
    {
        lex_next(lx);
        if (lx->kind != T_IDENT)
        {
            sql_errf("SQL 错误：AS 后需要表别名\n");
            return 1;
        }
        snprintf(tbl_alias, sizeof(tbl_alias), "%.31s", lx->text);
        lex_next(lx);
    }
    else if (lx->kind == T_IDENT && !is_from_tail_kw(lx->text))
    {
        snprintf(tbl_alias, sizeof(tbl_alias), "%.31s", lx->text);
        lex_next(lx);
    }
    if (parse_join_clauses(lx, out) != 0)
    {
        return 1;
    }
    int njoins = out->njoins;
    int join_left[STMT_MAX_JOINS];
    char join_table[STMT_MAX_JOINS][32];
    char join_alias[STMT_MAX_JOINS][32];
    int join_on_root[STMT_MAX_JOINS];
    int on_nconds = out->on_nconds;
    int on_root = out->on_root;
    int on_nwexpr = out->on_nwexpr;
    stmt_cond_t *on_conds = (stmt_cond_t *)calloc(STMT_MAX_CONDS, sizeof(stmt_cond_t));
    stmt_wexpr_t *on_wexpr = (stmt_wexpr_t *)calloc(STMT_MAX_WEXPR, sizeof(stmt_wexpr_t));
    if (on_conds == NULL || on_wexpr == NULL)
    {
        free(on_conds);
        free(on_wexpr);
        sql_errf("SQL 错误：内存不足\n");
        return 1;
    }
    memcpy(join_left, out->join_left, sizeof(join_left));
    memcpy(join_table, out->join_table, sizeof(join_table));
    memcpy(join_alias, out->join_alias, sizeof(join_alias));
    memcpy(join_on_root, out->join_on_root, sizeof(join_on_root));
    memcpy(on_conds, out->on_conds, sizeof(stmt_cond_t) * STMT_MAX_CONDS);
    memcpy(on_wexpr, out->on_wexpr, sizeof(stmt_wexpr_t) * STMT_MAX_WEXPR);
    int limit = 0;
    int offset = 0;
    int rc = 0;
    if (lx->kind == T_EOF || lx->kind == T_SEMI)
    {
        rc = stmt_parse_query_all(out);
        goto tail;
    }
    if (lx->kind == T_IDENT && (kw_is(lx->text, "limit") || kw_is(lx->text, "order") ||
                                kw_is(lx->text, "group") || kw_is(lx->text, "having") ||
                                kw_is(lx->text, "for")))
    {
        rc = stmt_parse_query_all(out);
        goto tail;
    }
    if (lx->kind != T_IDENT || !kw_is(lx->text, "where"))
    {
        sql_errf("SQL 错误：FROM 后需要 WHERE / JOIN / ORDER BY / LIMIT\n");
        free(on_conds);
        free(on_wexpr);
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_IDENT || !kw_is(lx->text, "id"))
    {
        /* 非主键条件：统一解析为支持 AND/OR/NOT/括号的表达式树，执行期全表扫描。 */
        if (lx->kind != T_IDENT)
        {
            sql_errf("SQL 错误：WHERE 后需要列名\n");
            free(on_conds);
            free(on_wexpr);
            return 1;
        }
        rc = stmt_parse_query_all(out);
        if (rc != 0)
        {
            free(on_conds);
            free(on_wexpr);
            return rc;
        }
        out->has_where = 1;
        out->is_filter = 1;
        out->where_root = -1;
        out->nwexpr = 0;
        int where_root = parse_wexpr_or(lx, out);
        if (where_root < 0)
        {
            free(on_conds);
            free(on_wexpr);
            return 1;
        }
        out->where_root = where_root;
        goto tail;
    }
    lex_next(lx);
    if (lx->kind == T_EQ)
    {
        lex_next(lx);
        int64_t v = 0;
        if (parse_num_val(lx, &v) != 0)
        {
            free(on_conds);
            free(on_wexpr);
            return 1;
        }
        char idbuf[32];
        snprintf(idbuf, sizeof(idbuf), "%lld", (long long)v);
        rc = stmt_parse_query(idbuf, out);
        goto tail;
    }
    if (lx->kind == T_IDENT && kw_is(lx->text, "between"))
    {
        lex_next(lx);
        int64_t lo = 0, hi = 0;
        if (parse_num_val(lx, &lo) != 0)
        {
            free(on_conds);
            free(on_wexpr);
            return 1;
        }
        if (lx->kind != T_IDENT || !kw_is(lx->text, "and"))
        {
            sql_errf("SQL 错误：BETWEEN 需要 AND\n");
            free(on_conds);
            free(on_wexpr);
            return 1;
        }
        lex_next(lx);
        if (parse_num_val(lx, &hi) != 0)
        {
            free(on_conds);
            free(on_wexpr);
            return 1;
        }
        rc = stmt_parse_range(lo, 1, hi, 0, out);
        goto tail;
    }
    if (lx->kind == T_GE || lx->kind == T_GT || lx->kind == T_LE || lx->kind == T_LT)
    {
        tok_t op = lx->kind;
        lex_next(lx);
        int64_t v = 0;
        if (parse_num_val(lx, &v) != 0)
        {
            free(on_conds);
            free(on_wexpr);
            return 1;
        }
        int64_t lo = 0, hi = 0;
        int has_hi = 0;
        if (op == T_GE)
        {
            lo = v;
        }
        else if (op == T_GT)
        {
            if (v == INT64_MAX)
            {
                lo = v;
                has_hi = 1;
                hi = v - 1;
            }
            else
            {
                lo = v + 1;
            }
        }
        else if (op == T_LE)
        {
            lo = 0;
            has_hi = 1;
            hi = v;
        }
        else
        {
            lo = 0;
            has_hi = 1;
            hi = (v == INT64_MIN) ? v : v - 1;
        }
        rc = stmt_parse_range(lo, has_hi, hi, 0, out);
        goto tail;
    }
    sql_errf("SQL 错误：WHERE 只支持 id = N / BETWEEN / >= / > / <= / <\n");
    free(on_conds);
    free(on_wexpr);
    return 1;

tail:
    if (rc != 0)
    {
        free(on_conds);
        free(on_wexpr);
        return rc;
    }
    snprintf(out->table, sizeof(out->table), "%s", tbl_name);
    snprintf(out->table_alias, sizeof(out->table_alias), "%s", tbl_alias);
    out->njoins = njoins;
    memcpy(out->join_left, join_left, sizeof(join_left));
    memcpy(out->join_table, join_table, sizeof(join_table));
    memcpy(out->join_alias, join_alias, sizeof(join_alias));
    memcpy(out->join_on_root, join_on_root, sizeof(join_on_root));
    out->on_nconds = on_nconds;
    out->on_root = on_root;
    out->on_nwexpr = on_nwexpr;
    memcpy(out->on_conds, on_conds, sizeof(stmt_cond_t) * STMT_MAX_CONDS);
    memcpy(out->on_wexpr, on_wexpr, sizeof(stmt_wexpr_t) * STMT_MAX_WEXPR);
    free(on_conds);
    free(on_wexpr);
    on_conds = NULL;
    on_wexpr = NULL;
    if (lx->kind == T_IDENT && (kw_is(lx->text, "and") || kw_is(lx->text, "or")) &&
        parse_pred2(lx, out) != 0)
    {
        return 1;
    }
    if (parse_group_having_tail(lx, out) != 0)
    {
        return 1;
    }
    if (parse_order_tail(lx, out) != 0)
    {
        return 1;
    }
    if (out->has_group)
    {
        if (nsel == 0)
        {
            sql_errf("SQL 错误：GROUP BY 时 SELECT 列表须为分组列或聚合，不能用 *\n");
            return 1;
        }
        for (int i = 0; i < nsel; i++)
        {
            if (!item_agg[i] && strcmp(item_col[i], out->group_col_name) != 0)
            {
                sql_errf("SQL 错误：列必须出现在 GROUP BY 中或被聚合（教学版仅支持按分组列取普通列）\n");
                return 1;
            }
        }
        for (int i = 0; i < out->norder; i++)
        {
            stmt_order_t *o = &out->order[i];
            if (!o->order_is_agg && strcmp(o->col_name, out->group_col_name) != 0)
            {
                sql_errf("SQL 错误：分组查询只支持按 GROUP BY 列或 SELECT 中的聚合排序\n");
                return 1;
            }
        }
    }
    else if (list_has_agg && list_has_col)
    {
        sql_errf("SQL 错误：聚合与普通列混用必须配合 GROUP BY\n");
        return 1;
    }
    else if (nagg > 0 && out->has_order)
    {
        sql_errf("SQL 错误：无 GROUP BY 的聚合只输出一行，不支持 ORDER BY\n");
        return 1;
    }
    for (int i = 0; i < out->norder; i++)
    {
        stmt_order_t *o = &out->order[i];
        if (!o->order_is_agg)
        {
            continue;
        }
        if (!out->has_group)
        {
            sql_errf("SQL 错误：聚合排序需要配合 GROUP BY\n");
            return 1;
        }
        int found = 0;
        for (int k = 0; k < nagg; k++)
        {
            if (agg_fn[k] == o->order_agg_func &&
                strcmp(agg_argname[k], o->agg_col_name) == 0)
            {
                found = 1;
                break;
            }
        }
        if (!found)
        {
            sql_errf("SQL 错误：ORDER BY 的聚合表达式需要出现在 SELECT 列表中\n");
            return 1;
        }
    }
    if (distinct && (nagg > 0 || out->has_group))
    {
        sql_errf("SQL 错误：DISTINCT 不能与聚合/GROUP BY 一起使用（分组本身已去重）\n");
        return 1;
    }
    if (parse_limit_tail(lx, &limit, &offset) != 0)
    {
        return 1;
    }
    if (parse_lock_clause_tail(lx) != 0)
    {
        return 1;
    }
    out->limit = limit;
    out->offset = offset;
    out->distinct = distinct;
    if (nproj > 0)
    {
        memcpy(out->proj_name, projname, sizeof(projname[0]) * (size_t)nproj);
        memcpy(out->proj_alias, proj_alias, sizeof(proj_alias[0]) * (size_t)nproj);
        out->nproj = nproj;
        for (int i = 0; i < nproj; i++)
        {
            out->proj[i] = -1;
        }
    }
    if (nagg > 0)
    {
        out->nagg = nagg;
        for (int i = 0; i < nagg; i++)
        {
            out->agg_func[i] = (agg_func_t)agg_fn[i];
            snprintf(out->agg_col_name[i], sizeof(out->agg_col_name[i]), "%s", agg_argname[i]);
            snprintf(out->agg_alias[i], sizeof(out->agg_alias[i]), "%s", agg_alias[i]);
            out->agg_col[i] = -1;
        }
    }
    if (nagg > 0 || out->has_group)
    {
        out->is_aggregate = 1;
        out->nsel = nsel;
        for (int i = 0; i < nsel; i++)
        {
            out->sel_is_agg[i] = item_agg[i];
            out->sel_ref[i] = item_ref[i];
            snprintf(out->sel_alias[i], sizeof(out->sel_alias[i]), "%s", item_alias[i]);
            out->sel_col_name[i][0] = '\0';
            if (!item_agg[i])
            {
                snprintf(out->sel_col_name[i], sizeof(out->sel_col_name[i]), "%s", item_col[i]);
            }
        }
    }
    stmt_strip_quals(out);
    return 0;
}

/* v6.3：语句尾部的可选 NOWAIT（DML 等锁冲突立即失败，不让出闸门等待） */
static void parse_nowait_tail(lexer_t *lx, stmt_t *out)
{
    if (lx->kind == T_IDENT && kw_is(lx->text, "nowait"))
    {
        out->nowait = 1;
        lex_next(lx);
    }
}

static _Thread_local int g_on_parse;

/* 解析一个谓词：col op value（或 col BETWEEN a AND b 展开成两个条件）
 * lx 指向列名；conn_or 是它与前一个条件的连接词。返回 0/1，新增条件数写入 *added。 */
static int parse_one_cond(lexer_t *lx, stmt_t *out, int conn_or, int *added)
{
    *added = 0;
    if (lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：WHERE 后需要列名\n");
        return 1;
    }
    char col[STMT_COLREF_LEN];
    snprintf(col, sizeof(col), "%.63s", lx->text);
    lex_next(lx);
    if (lx->kind == T_IDENT && kw_is(lx->text, "is"))
    {
        int not_null = 0;
        lex_next(lx);
        if (lx->kind == T_IDENT && kw_is(lx->text, "not"))
        {
            not_null = 1;
            lex_next(lx);
        }
        if (lx->kind != T_IDENT || !kw_is(lx->text, "null"))
        {
            sql_errf("SQL 错误：IS 后需要 NULL 或 NOT NULL\n");
            return 1;
        }
        lex_next(lx);
        if (out->nconds >= STMT_MAX_CONDS)
        {
            sql_errf("SQL 错误：WHERE 条件过多（最多 %d 个）\n", STMT_MAX_CONDS);
            return 1;
        }
        stmt_cond_t *ic = &out->conds[out->nconds];
        memset(ic, 0, sizeof(*ic));
        snprintf(ic->col_name, sizeof(ic->col_name), "%s", col);
        ic->op = not_null ? FILT_IS_NOT_NULL : FILT_IS_NULL;
        ic->col = -1;
        ic->rhs_col = -1;
        out->cond_or[out->nconds] = (unsigned char)(conn_or ? 1 : 0);
        out->nconds++;
        *added = 1;
        return 0;
    }
    if (lx->kind == T_IDENT && kw_is(lx->text, "in"))
    {
        lex_next(lx);
        if (lx->kind != T_LPAREN)
        {
            sql_errf("SQL 错误：IN 后需要 (\n");
            return 1;
        }
        lex_next(lx);
        if (out->nconds >= STMT_MAX_CONDS)
        {
            sql_errf("SQL 错误：WHERE 条件过多（最多 %d 个）\n", STMT_MAX_CONDS);
            return 1;
        }
        stmt_cond_t *c = &out->conds[out->nconds];
        memset(c, 0, sizeof(*c));
        snprintf(c->col_name, sizeof(c->col_name), "%s", col);
        c->op = FILT_IN;
        c->col = -1;
        c->rhs_col = -1;
        while (lx->kind == T_NUM || lx->kind == T_STR || lx->kind == T_IDENT)
        {
            if (c->in_n >= STMT_MAX_IN)
            {
                sql_errf("SQL 错误：IN 列表最多 %d 项\n", STMT_MAX_IN);
                return 1;
            }
            if (c->in_n == 0)
            {
                c->val_num = (lx->kind == T_NUM) ? 1 : 0;
                snprintf(c->sval, sizeof(c->sval), "%.255s", lx->text);
            }
            snprintf(c->in_vals[c->in_n], sizeof(c->in_vals[c->in_n]), "%.127s", lx->text);
            c->in_n++;
            lex_next(lx);
            if (lx->kind == T_COMMA)
            {
                lex_next(lx);
                continue;
            }
            break;
        }
        if (c->in_n == 0 || lx->kind != T_RPAREN)
        {
            sql_errf("SQL 错误：IN 列表需要至少一个值并以 ) 结束\n");
            return 1;
        }
        lex_next(lx);
        out->cond_or[out->nconds] = (unsigned char)(conn_or ? 1 : 0);
        out->nconds++;
        *added = 1;
        return 0;
    }
    if (lx->kind == T_IDENT && kw_is(lx->text, "between"))
    {
        lex_next(lx);
        if (lx->kind != T_NUM)
        {
            sql_errf("SQL 错误：BETWEEN 需要数字下界\n");
            return 1;
        }
        char lo[64];
        snprintf(lo, sizeof(lo), "%.63s", lx->text);
        lex_next(lx);
        if (lx->kind != T_IDENT || !kw_is(lx->text, "and"))
        {
            sql_errf("SQL 错误：BETWEEN 需要 AND\n");
            return 1;
        }
        lex_next(lx);
        if (lx->kind != T_NUM)
        {
            sql_errf("SQL 错误：BETWEEN 需要数字上界\n");
            return 1;
        }
        char hi[64];
        snprintf(hi, sizeof(hi), "%.63s", lx->text);
        lex_next(lx);
        if (out->nconds + 2 > STMT_MAX_CONDS)
        {
            sql_errf("SQL 错误：WHERE 条件过多（最多 %d 个）\n", STMT_MAX_CONDS);
            return 1;
        }
        stmt_cond_t *c = &out->conds[out->nconds];
        memset(c, 0, sizeof(*c));
        snprintf(c->col_name, sizeof(c->col_name), "%s", col);
        c->op = FILT_GE;
        c->val_num = 1;
        snprintf(c->sval, sizeof(c->sval), "%s", lo);
        c->col = -1;
        c->rhs_col = -1;
        out->cond_or[out->nconds] = (unsigned char)(conn_or ? 1 : 0);
        out->nconds++;
        c = &out->conds[out->nconds];
        memset(c, 0, sizeof(*c));
        snprintf(c->col_name, sizeof(c->col_name), "%s", col);
        c->op = FILT_LE;
        c->val_num = 1;
        snprintf(c->sval, sizeof(c->sval), "%s", hi);
        c->col = -1;
        c->rhs_col = -1;
        out->cond_or[out->nconds] = 0;
        out->nconds++;
        *added = 2;
        return 0;
    }
    filter_op_t op;
    if (lx->kind == T_EQ)
        op = FILT_EQ;
    else if (lx->kind == T_NE)
        op = FILT_NE;
    else if (lx->kind == T_GE)
        op = FILT_GE;
    else if (lx->kind == T_GT)
        op = FILT_GT;
    else if (lx->kind == T_LE)
        op = FILT_LE;
    else if (lx->kind == T_LT)
        op = FILT_LT;
    else if (lx->kind == T_IDENT && kw_is(lx->text, "like"))
        op = FILT_LIKE;
    else
    {
        sql_errf("SQL 错误：WHERE 条件只支持 = / >= / > / <= / < / LIKE / BETWEEN / IN / IS NULL\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_NUM && lx->kind != T_STR && lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：WHERE 条件缺少值\n");
        return 1;
    }
    if (out->nconds >= STMT_MAX_CONDS)
    {
        sql_errf("SQL 错误：WHERE 条件过多（最多 %d 个）\n", STMT_MAX_CONDS);
        return 1;
    }
    stmt_cond_t *c = &out->conds[out->nconds];
    memset(c, 0, sizeof(*c));
    snprintf(c->col_name, sizeof(c->col_name), "%s", col);
    c->op = op;
    c->col = -1;
    c->rhs_col = -1;
    if (lx->kind == T_IDENT && (g_on_parse || strchr(lx->text, '.') != NULL) &&
        !kw_is(lx->text, "null"))
    {
        c->rhs_is_col = 1;
        snprintf(c->rhs_name, sizeof(c->rhs_name), "%.63s", lx->text);
    }
    else
    {
        c->val_num = (lx->kind == T_NUM) ? 1 : 0;
        snprintf(c->sval, sizeof(c->sval), "%.255s", lx->text);
    }
    out->cond_or[out->nconds] = (unsigned char)(conn_or ? 1 : 0);
    out->nconds++;
    lex_next(lx);
    *added = 1;
    return 0;
}

static int wexpr_add_node(stmt_t *out, wexpr_kind_t kind, int left, int right, int cond)
{
    if (out->nwexpr >= STMT_MAX_WEXPR)
    {
        sql_errf("SQL 错误：WHERE 表达式节点过多（最多 %d）\n", STMT_MAX_WEXPR);
        return -1;
    }
    int id = out->nwexpr++;
    stmt_wexpr_t *n = &out->wexpr[id];
    n->kind = kind;
    n->left = left;
    n->right = right;
    n->cond_index = cond;
    return id;
}

static int parse_wexpr_or(lexer_t *lx, stmt_t *out);
static int parse_wexpr_and(lexer_t *lx, stmt_t *out);
static int parse_wexpr_unary(lexer_t *lx, stmt_t *out);

/* 一个基础谓词；BETWEEN 会展开成两个叶子，并用 AND 节点连接。 */
static int parse_wexpr_primary(lexer_t *lx, stmt_t *out)
{
    if (lx->kind == T_LPAREN)
    {
        lex_next(lx);
        int inner = parse_wexpr_or(lx, out);
        if (inner < 0)
        {
            return -1;
        }
        if (lx->kind != T_RPAREN)
        {
            sql_errf("SQL 错误：WHERE 括号缺少 )\n");
            return -1;
        }
        lex_next(lx);
        return inner;
    }
    if (lx->kind == T_IDENT && kw_is(lx->text, "not"))
    {
        lex_next(lx);
        int child = parse_wexpr_unary(lx, out);
        if (child < 0)
        {
            return -1;
        }
        return wexpr_add_node(out, WEX_NOT, child, -1, -1);
    }

    int first = out->nconds;
    int added = 0;
    if (parse_one_cond(lx, out, 0, &added) != 0)
    {
        return -1;
    }
    if (added == 1)
    {
        return wexpr_add_node(out, WEX_LEAF, -1, -1, first);
    }
    if (added == 2)
    {
        int a = wexpr_add_node(out, WEX_LEAF, -1, -1, first);
        int b = wexpr_add_node(out, WEX_LEAF, -1, -1, first + 1);
        if (a < 0 || b < 0)
        {
            return -1;
        }
        return wexpr_add_node(out, WEX_AND, a, b, -1);
    }
    sql_errf("SQL 错误：WHERE 谓词解析失败\n");
    return -1;
}

static int parse_wexpr_unary(lexer_t *lx, stmt_t *out)
{
    return parse_wexpr_primary(lx, out);
}

static int parse_wexpr_and(lexer_t *lx, stmt_t *out)
{
    int left = parse_wexpr_unary(lx, out);
    if (left < 0)
    {
        return -1;
    }
    while (lx->kind == T_IDENT && kw_is(lx->text, "and"))
    {
        lex_next(lx);
        int right = parse_wexpr_unary(lx, out);
        if (right < 0)
        {
            return -1;
        }
        left = wexpr_add_node(out, WEX_AND, left, right, -1);
        if (left < 0)
        {
            return -1;
        }
    }
    return left;
}

static int parse_wexpr_or(lexer_t *lx, stmt_t *out)
{
    int left = parse_wexpr_and(lx, out);
    if (left < 0)
    {
        return -1;
    }
    while (lx->kind == T_IDENT && kw_is(lx->text, "or"))
    {
        lex_next(lx);
        int right = parse_wexpr_and(lx, out);
        if (right < 0)
        {
            return -1;
        }
        left = wexpr_add_node(out, WEX_OR, left, right, -1);
        if (left < 0)
        {
            return -1;
        }
    }
    return left;
}

/* FROM 后的 INNER/LEFT JOIN ... ON ...；ON 条件暂存在 out->on_*，WHERE 仍用 conds。 */
static int parse_join_clauses(lexer_t *lx, stmt_t *out)
{
    out->njoins = 0;
    out->on_nconds = 0;
    out->on_nwexpr = 0;
    out->on_root = -1;
    for (int i = 0; i < STMT_MAX_JOINS; i++)
    {
        out->join_on_root[i] = -1;
    }
    while (lx->kind == T_COMMA ||
           (lx->kind == T_IDENT &&
            (kw_is(lx->text, "join") || kw_is(lx->text, "inner") ||
             kw_is(lx->text, "left") || kw_is(lx->text, "right") ||
             kw_is(lx->text, "cross"))))
    {
        if (out->njoins >= STMT_MAX_JOINS)
        {
            sql_errf("SQL 错误：JOIN 最多 %d 个\n", STMT_MAX_JOINS);
            return 1;
        }
        int is_comma = (lx->kind == T_COMMA);
        int is_left = 0;
        if (is_comma)
        {
            /* 逗号连接：FROM a, b WHERE ... 等价于无 ON 的 INNER JOIN，过滤条件留在 WHERE。 */
            lex_next(lx);
        }
        else
        {
            if (kw_is(lx->text, "right") || kw_is(lx->text, "cross"))
            {
                sql_errf("SQL 错误：暂支持 INNER JOIN / LEFT JOIN\n");
                return 1;
            }
            if (kw_is(lx->text, "inner"))
            {
                lex_next(lx);
            }
            else if (kw_is(lx->text, "left"))
            {
                is_left = 1;
                lex_next(lx);
                if (lx->kind == T_IDENT && kw_is(lx->text, "outer"))
                {
                    lex_next(lx);
                }
            }
            if (lx->kind != T_IDENT || !kw_is(lx->text, "join"))
            {
                sql_errf("SQL 错误：JOIN 语法需要 JOIN 关键字\n");
                return 1;
            }
            lex_next(lx);
        }
        if (lx->kind != T_IDENT)
        {
            sql_errf("SQL 错误：JOIN 后需要表名\n");
            return 1;
        }
        int ji = out->njoins;
        snprintf(out->join_table[ji], sizeof(out->join_table[ji]), "%.31s", lx->text);
        out->join_alias[ji][0] = '\0';
        out->join_left[ji] = is_left;
        lex_next(lx);
        if (lx->kind == T_IDENT && kw_is(lx->text, "as"))
        {
            lex_next(lx);
            if (lx->kind != T_IDENT)
            {
                sql_errf("SQL 错误：AS 后需要表别名\n");
                return 1;
            }
            snprintf(out->join_alias[ji], sizeof(out->join_alias[ji]), "%.31s", lx->text);
            lex_next(lx);
        }
        else if (lx->kind == T_IDENT && !kw_is(lx->text, "on") && !is_from_tail_kw(lx->text))
        {
            snprintf(out->join_alias[ji], sizeof(out->join_alias[ji]), "%.31s", lx->text);
            lex_next(lx);
        }
        if (is_comma)
        {
            out->join_on_root[ji] = -1;
            out->njoins++;
            continue;
        }
        if (lx->kind != T_IDENT || !kw_is(lx->text, "on"))
        {
            sql_errf("SQL 错误：JOIN 后需要 ON\n");
            return 1;
        }
        lex_next(lx);
        out->nconds = 0;
        out->nwexpr = 0;
        out->where_root = -1;
        g_on_parse = 1;
        int root = parse_wexpr_or(lx, out);
        g_on_parse = 0;
        if (root < 0)
        {
            return 1;
        }
        int base_c = out->on_nconds;
        int base_w = out->on_nwexpr;
        if (base_c + out->nconds > STMT_MAX_CONDS || base_w + out->nwexpr > STMT_MAX_WEXPR)
        {
            sql_errf("SQL 错误：JOIN ON 条件过多\n");
            return 1;
        }
        for (int i = 0; i < out->nconds; i++)
        {
            out->on_conds[base_c + i] = out->conds[i];
        }
        for (int i = 0; i < out->nwexpr; i++)
        {
            stmt_wexpr_t n = out->wexpr[i];
            if (n.left >= 0)
            {
                n.left += base_w;
            }
            if (n.right >= 0)
            {
                n.right += base_w;
            }
            if (n.cond_index >= 0)
            {
                n.cond_index += base_c;
            }
            out->on_wexpr[base_w + i] = n;
        }
        out->join_on_root[ji] = root + base_w;
        out->on_nconds = base_c + out->nconds;
        out->on_nwexpr = base_w + out->nwexpr;
        out->on_root = out->join_on_root[0];
        out->nconds = 0;
        out->nwexpr = 0;
        out->where_root = -1;
        out->njoins++;
    }
    return 0;
}

/* 可选 WHERE 条件列表；简单 WHERE id = N 且无 AND/OR 时置 simple=1 并清空 conds，
 * 保持旧式按主键点改/点删路径兼容。 */
static int parse_where_list(lexer_t *lx, stmt_t *out, int *simple, int64_t *simple_id)
{
    *simple = 0;
    if (lx->kind != T_IDENT || !kw_is(lx->text, "where"))
    {
        return 0;
    }
    out->has_where = 1;
    out->where_root = -1;
    out->nwexpr = 0;
    lex_next(lx);
    int root = parse_wexpr_or(lx, out);
    if (root < 0)
    {
        return 1;
    }
    out->where_root = root;
    if (out->nconds == 1 && out->conds[0].val_num &&
        strcmp(out->conds[0].col_name, "id") == 0 && out->conds[0].op == FILT_EQ)
    {
        char *end = NULL;
        long long v = strtoll(out->conds[0].sval, &end, 10);
        if (end != out->conds[0].sval && *end == '\0')
        {
            *simple = 1;
            *simple_id = (int64_t)v;
        }
    }
    return 0;
}

static int parse_delete(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    /* DELETE FROM <表> [WHERE ...] [ORDER BY ...] [LIMIT n] [NOWAIT] */
    memset(out, 0, sizeof(*out));
    out->type = STMT_DELETE;
    out->qid = 0;
    lex_next(lx);
    if (lx->kind != T_IDENT || !kw_is(lx->text, "from"))
    {
        sql_errf("SQL 错误：DELETE 后需要 FROM\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：FROM 后需要表名\n");
        return 1;
    }
    snprintf(out->table, sizeof(out->table), "%.31s", lx->text);
    lex_next(lx);

    int simple = 0;
    int64_t simple_id = 0;
    if (parse_where_list(lx, out, &simple, &simple_id) != 0)
    {
        return 1;
    }
    if (parse_order_tail(lx, out) != 0)
    {
        return 1;
    }
    int limit = 0;
    int offset = 0;
    if (parse_limit_tail(lx, &limit, &offset) != 0)
    {
        return 1;
    }
    out->limit = limit;
    out->offset = offset;
    if (simple && !out->has_order && limit == 0)
    {
        out->qid = simple_id;
        out->nconds = 0;
        out->where_root = -1;
    }
    parse_nowait_tail(lx, out);
    return 0;
}

static int parse_update(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    /* UPDATE <表> SET c1 = v1 [, c2 = v2 ...] [WHERE ...] [ORDER BY ...] [LIMIT n] */
    memset(out, 0, sizeof(*out));
    out->type = STMT_UPDATE;
    lex_next(lx);
    if (lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：UPDATE 后需要表名\n");
        return 1;
    }
    snprintf(out->table, sizeof(out->table), "%.31s", lx->text);
    lex_next(lx);
    if (lx->kind != T_IDENT || !kw_is(lx->text, "set"))
    {
        sql_errf("SQL 错误：UPDATE 后需要 SET\n");
        return 1;
    }
    lex_next(lx);
    for (;;)
    {
        if (out->nupd >= STMT_MAX_UPD)
        {
            sql_errf("SQL 错误：SET 赋值项过多（最多 %d 项）\n", STMT_MAX_UPD);
            return 1;
        }
        if (lx->kind != T_IDENT)
        {
            sql_errf("SQL 错误：SET 后需要列名\n");
            return 1;
        }
        int ui = out->nupd;
        snprintf(out->upd_cols[ui], sizeof(out->upd_cols[ui]), "%.31s", lx->text);
        lex_next(lx);
        if (lx->kind != T_EQ)
        {
            sql_errf("SQL 错误：SET 后需要 =\n");
            return 1;
        }
        lex_next(lx);
        if (lx->kind != T_NUM && lx->kind != T_STR && lx->kind != T_IDENT)
        {
            sql_errf("SQL 错误：SET 需要值\n");
            return 1;
        }
        if (lx->kind == T_IDENT && kw_is(lx->text, "null"))
        {
            out->upd_nulls[ui] = 1;
            out->upd_vals[ui][0] = '\0';
        }
        else if (lx->kind == T_IDENT && kw_is(lx->text, "default"))
        {
            out->upd_defaults[ui] = 1;
            out->upd_vals[ui][0] = '\0';
        }
        else if (lx->kind == T_IDENT && kw_is(lx->text, "replace"))
        {
            lex_next(lx);
            if (lx->kind != T_LPAREN)
            {
                sql_errf("SQL 错误：REPLACE 后需要 (\n");
                return 1;
            }
            lex_next(lx);
            if (lx->kind != T_IDENT)
            {
                sql_errf("SQL 错误：REPLACE 第一个参数需要列名\n");
                return 1;
            }
            snprintf(out->upd_rep_cols[ui], sizeof(out->upd_rep_cols[ui]), "%.31s", lx->text);
            lex_next(lx);
            if (lx->kind != T_COMMA)
            {
                sql_errf("SQL 错误：REPLACE 参数之间需要逗号\n");
                return 1;
            }
            lex_next(lx);
            if (lx->kind != T_STR)
            {
                sql_errf("SQL 错误：REPLACE 第二个参数需要字符串\n");
                return 1;
            }
            snprintf(out->upd_rep_from[ui], sizeof(out->upd_rep_from[ui]), "%.255s", lx->text);
            lex_next(lx);
            if (lx->kind != T_COMMA)
            {
                sql_errf("SQL 错误：REPLACE 参数之间需要逗号\n");
                return 1;
            }
            lex_next(lx);
            if (lx->kind != T_STR)
            {
                sql_errf("SQL 错误：REPLACE 第三个参数需要字符串\n");
                return 1;
            }
            snprintf(out->upd_rep_to[ui], sizeof(out->upd_rep_to[ui]), "%.255s", lx->text);
            lex_next(lx);
            if (lx->kind != T_RPAREN)
            {
                sql_errf("SQL 错误：REPLACE 缺少 )\n");
                return 1;
            }
            out->upd_replace[ui] = 1;
            out->upd_vals[ui][0] = '\0';
        }
        else
        {
            snprintf(out->upd_vals[ui], sizeof(out->upd_vals[ui]), "%.255s", lx->text);
        }
        if (ui == 0)
        {
            snprintf(out->upd_col_name, sizeof(out->upd_col_name), "%s", out->upd_cols[ui]);
            snprintf(out->upd_val, sizeof(out->upd_val), "%s", out->upd_vals[ui]);
            out->upd_is_null = out->upd_nulls[ui];
        }
        out->nupd++;
        lex_next(lx);
        if (lx->kind == T_COMMA)
        {
            lex_next(lx);
            continue;
        }
        break;
    }

    int simple = 0;
    int64_t simple_id = 0;
    if (parse_where_list(lx, out, &simple, &simple_id) != 0)
    {
        return 1;
    }
    if (parse_order_tail(lx, out) != 0)
    {
        return 1;
    }
    int limit = 0;
    int offset = 0;
    if (parse_limit_tail(lx, &limit, &offset) != 0)
    {
        return 1;
    }
    out->limit = limit;
    out->offset = offset;
    if (simple && out->nupd == 1 && !out->has_order && limit == 0 &&
        out->upd_defaults[0] == 0 && out->upd_replace[0] == 0)
    {
        out->qid = simple_id;
        out->nconds = 0;
        out->where_root = -1;
    }
    parse_nowait_tail(lx, out);
    return 0;
}

static int parse_show(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    /* SHOW DATABASES | SHOW TABLES */
    lex_next(lx);
    if (lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：SHOW 后需要 DATABASES 或 TABLES\n");
        return 1;
    }
    if (kw_is(lx->text, "databases") || kw_is(lx->text, "database"))
    {
        out->type = STMT_SHOW_DATABASES;
        lex_next(lx);
        return 0;
    }
    if (kw_is(lx->text, "tables") || kw_is(lx->text, "table"))
    {
        out->type = STMT_SHOW_TABLES;
        lex_next(lx);
        return 0;
    }
    if (kw_is(lx->text, "locks") || kw_is(lx->text, "lock"))
    {
        /* SHOW LOCKS [STATS]：锁持有/等待计数与累计统计 */
        out->type = STMT_SHOW_LOCKS;
        lex_next(lx);
        return 0;
    }
    sql_errf("SQL 错误：SHOW 只支持 DATABASES / TABLES / LOCKS\n");
    return 1;
}

static int is_now_func(const char *s)
{
    return kw_is(s, "now") || kw_is(s, "current_timestamp") || kw_is(s, "localtime") ||
           kw_is(s, "localtimestamp") || kw_is(s, "sysdate") || kw_is(s, "curdate");
}

static void sql_now_text(char *out, size_t cap)
{
    time_t t = time(NULL);
    struct tm *tmv = localtime(&t);
    if (tmv != NULL)
    {
        strftime(out, cap, "%Y-%m-%d %H:%M:%S", tmv);
    }
    else
    {
        snprintf(out, cap, "1970-01-01 00:00:00");
    }
}

static int parse_insert(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    /* INSERT INTO <表> [(c1, c2, ...)] VALUES (...), (...) [NOWAIT] */
    lex_next(lx);
    if (lx->kind != T_IDENT || !kw_is(lx->text, "into"))
    {
        sql_errf("SQL 错误：INSERT 后需要 INTO\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：INTO 后需要表名\n");
        return 1;
    }
    char tbl_name[32];
    snprintf(tbl_name, sizeof(tbl_name), "%.31s", lx->text);
    lex_next(lx);
    if (lx->kind == T_LPAREN)
    {
        lex_next(lx);
        for (;;)
        {
            if (lx->kind != T_IDENT)
            {
                sql_errf("SQL 错误：INSERT 列清单需要列名\n");
                return 1;
            }
            if (out->nins_cols >= GEN_MAX_COLS)
            {
                sql_errf("SQL 错误：INSERT 列清单最多 %d 列\n", GEN_MAX_COLS);
                return 1;
            }
            snprintf(out->ins_col_names[out->nins_cols], sizeof(out->ins_col_names[0]),
                     "%.31s", lx->text);
            out->nins_cols++;
            lex_next(lx);
            if (lx->kind == T_COMMA)
            {
                lex_next(lx);
                continue;
            }
            if (lx->kind == T_RPAREN)
            {
                lex_next(lx);
                break;
            }
            sql_errf("SQL 错误：INSERT 列清单需要逗号或 )\n");
            return 1;
        }
    }
    if (lx->kind != T_IDENT || !kw_is(lx->text, "values"))
    {
        sql_errf("SQL 错误：需要 VALUES (...)\n");
        return 1;
    }
    lex_next(lx);
    int nrows = 0;
    int row_ncols = -1;
    while (lx->kind == T_LPAREN)
    {
        if (nrows >= STMT_MAX_INS_ROWS)
        {
            sql_errf("SQL 错误：单条 INSERT 最多 %d 行，请拆分执行\n", STMT_MAX_INS_ROWS);
            return 1;
        }
        lex_next(lx);
        int n = 0;
        uint32_t null_mask = 0;
        uint32_t default_mask = 0;
        for (;;)
        {
            if (n >= GEN_MAX_COLS)
            {
                sql_errf("SQL 错误：VALUES 最多 %d 列\n", GEN_MAX_COLS);
                return 1;
            }
            if (lx->kind == T_IDENT && is_now_func(lx->text))
            {
                char nb[32];
                sql_now_text(nb, sizeof(nb));
                const char *v = sql_arena_dup(nb);
                if (v == NULL)
                {
                    sql_errf("SQL 错误：内存不足\n");
                    return 1;
                }
                const char *q = lx->p;
                while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')
                {
                    q++;
                }
                if (*q == '(')
                {
                    lex_next(lx);
                    int depth = 0;
                    do
                    {
                        if (lx->kind == T_LPAREN) depth++;
                        else if (lx->kind == T_RPAREN) depth--;
                        if (depth == 0) break;
                        lex_next(lx);
                    } while (lx->kind != T_EOF);
                    if (lx->kind == T_RPAREN) lex_next(lx);
                }
                else
                {
                    lex_next(lx);
                }
                out->ins_rows[nrows][n] = v;
            }
            else if (lx->kind == T_NUM || lx->kind == T_STR || lx->kind == T_IDENT)
            {
                const char *v = "";
                if (lx->kind == T_IDENT && kw_is(lx->text, "null"))
                {
                    null_mask |= (1u << n);
                }
                else if (lx->kind == T_IDENT && kw_is(lx->text, "default"))
                {
                    default_mask |= (1u << n);
                }
                else
                {
                    v = sql_arena_dup(lx->text);
                    if (v == NULL)
                    {
                        sql_errf("SQL 错误：内存不足\n");
                        return 1;
                    }
                }
                out->ins_rows[nrows][n] = v;
                lex_next(lx);
            }
            else
            {
                sql_errf("SQL 错误：VALUES 第 %d 列缺失或不是常量值\n", n + 1);
                return 1;
            }
            n++;
            if (lx->kind == T_COMMA)
            {
                lex_next(lx);
                continue;
            }
            if (lx->kind == T_RPAREN)
            {
                lex_next(lx);
                break;
            }
            sql_errf("SQL 错误：VALUES 列之间需要逗号\n");
            return 1;
        }
        if (row_ncols < 0)
        {
            row_ncols = n;
        }
        else if (n != row_ncols)
        {
            sql_errf("SQL 错误：多行 INSERT 各行列数必须一致\n");
            return 1;
        }
        out->ins_rows_null[nrows] = null_mask;
        out->ins_rows_default[nrows] = default_mask;
        nrows++;
        if (lx->kind == T_COMMA)
        {
            lex_next(lx);
            if (lx->kind != T_LPAREN)
            {
                sql_errf("SQL 错误：VALUES 逗号后需要 ( 开始下一行\n");
                return 1;
            }
            continue;
        }
        break;
    }
    if (nrows == 0)
    {
        sql_errf("SQL 错误：VALUES 后需要 ( 值列表\n");
        return 1;
    }
    parse_nowait_tail(lx, out);
    out->type = STMT_INSERT;
    out->nins = row_ncols;
    out->nins_rows = nrows;
    out->ins_null = out->ins_rows_null[0];
    for (int i = 0; i < row_ncols; i++)
    {
        snprintf(out->ins_vals[i], sizeof(out->ins_vals[i]), "%.127s",
                 out->ins_rows[0][i] != NULL ? out->ins_rows[0][i] : "");
    }
    snprintf(out->table, sizeof(out->table), "%s", tbl_name);
    return 0;
}

/* 解析列类型（含常见别名与类型参数），失败返回 1 */
static int parse_col_type(lexer_t *lx, gcol_def_t *c)
{
    if (lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：列 %s 缺少数据类型\n", c->name);
        return 1;
    }
    int has_len = 0;
    int advanced = 0;
    int is_clob = 0;
    int ignore_len_param = 0;
    uint16_t clob_default = 0;
    if (kw_is(lx->text, "decimal") || kw_is(lx->text, "numeric"))
    {
        c->type = GCOL_DECIMAL;
    }
    else if (kw_is(lx->text, "bigint"))
    {
        c->type = GCOL_BIGINT;
        ignore_len_param = 1;
    }
    else if (kw_is(lx->text, "int") || kw_is(lx->text, "integer") ||
             kw_is(lx->text, "smallint") ||
             kw_is(lx->text, "tinyint") || kw_is(lx->text, "mediumint") ||
             kw_is(lx->text, "boolean") || kw_is(lx->text, "bool"))
    {
        c->type = GCOL_INT;
        ignore_len_param = 1;
    }
    else if (kw_is(lx->text, "varchar") || kw_is(lx->text, "nvarchar") ||
             kw_is(lx->text, "string"))
    {
        c->type = GCOL_VARCHAR;
        has_len = 1;
    }
    else if (kw_is(lx->text, "text") || kw_is(lx->text, "longtext") ||
             kw_is(lx->text, "mediumtext") || kw_is(lx->text, "tinytext") ||
             kw_is(lx->text, "blob") || kw_is(lx->text, "longblob") ||
             kw_is(lx->text, "mediumblob") || kw_is(lx->text, "tinyblob"))
    {
        c->type = GCOL_VARCHAR;
        c->flags |= GCOL_FLAG_TRUNCATE;
        has_len = 1;
        is_clob = 1;
        if (kw_is(lx->text, "longtext") || kw_is(lx->text, "longblob"))
        {
            clob_default = 2048;
        }
        else if (kw_is(lx->text, "mediumtext") || kw_is(lx->text, "mediumblob"))
        {
            clob_default = 1024;
        }
        else
        {
            clob_default = 255;
        }
    }
    else if (kw_is(lx->text, "char") || kw_is(lx->text, "nchar") ||
             kw_is(lx->text, "character"))
    {
        c->type = GCOL_CHAR;
        has_len = 1;
        if (kw_is(lx->text, "character"))
        {
            lex_next(lx);
            advanced = 1;
            if (lx->kind == T_IDENT && kw_is(lx->text, "varying"))
            {
                c->type = GCOL_VARCHAR;
                lex_next(lx);
            }
        }
    }
    else if (kw_is(lx->text, "date"))
    {
        c->type = GCOL_DATE;
    }
    else if (kw_is(lx->text, "datetime") || kw_is(lx->text, "timestamp") ||
             kw_is(lx->text, "time"))
    {
        c->type = GCOL_VARCHAR;
        c->arg1 = 32;
        ignore_len_param = 1;
    }
    else if (kw_is(lx->text, "float") || kw_is(lx->text, "double") ||
             kw_is(lx->text, "real") || kw_is(lx->text, "dec"))
    {
        c->type = GCOL_DECIMAL;
    }
    else
    {
        sql_errf("SQL 错误：列 %s 的数据类型不支持: %s\n", c->name, lx->text);
        return 1;
    }
    if (!advanced)
    {
        lex_next(lx);
    }
    if (lx->kind == T_LPAREN)
    {
        lex_next(lx);
        int64_t a1 = 0;
        int64_t a2 = 0;
        if (parse_num_val(lx, &a1) != 0)
        {
            return 1;
        }
        if (lx->kind == T_COMMA)
        {
            lex_next(lx);
            if (parse_num_val(lx, &a2) != 0)
            {
                return 1;
            }
        }
        if (lx->kind != T_RPAREN)
        {
            sql_errf("SQL 错误：列 %s 的类型参数缺少 )\n", c->name);
            return 1;
        }
        lex_next(lx);
        if (a1 < 0 || a1 > 65535 || a2 < 0 || a2 > 65535)
        {
            sql_errf("SQL 错误：列 %s 的类型参数越界\n", c->name);
            return 1;
        }
        if ((c->type == GCOL_VARCHAR || c->type == GCOL_CHAR) && !ignore_len_param)
        {
            if (a1 > 0)
            {
                c->arg1 = (uint16_t)a1;
            }
        }
        else if (c->type == GCOL_DECIMAL)
        {
            c->arg1 = (uint16_t)a1;
            c->arg2 = (uint16_t)a2;
        }
        /* int 的显示宽度 (11) 等忽略 */
    }
    else if (has_len && c->arg1 == 0)
    {
        if (is_clob)
        {
            c->arg1 = clob_default;
        }
        else
        {
            c->arg1 = (c->type == GCOL_CHAR) ? 1 : 255;
        }
    }
    if (c->type == GCOL_DECIMAL && c->arg1 == 0)
    {
        c->arg1 = 10;
        c->arg2 = 2;
    }
    return 0;
}

/* 解析列约束 */
static int parse_col_constraints(lexer_t *lx, gcol_def_t *c)
{
    while (lx->kind == T_IDENT)
    {
        if (kw_is(lx->text, "not"))
        {
            lex_next(lx);
            if (lx->kind != T_IDENT || !kw_is(lx->text, "null"))
            {
                sql_errf("SQL 错误：列 %s 的 NOT 后需要 NULL\n", c->name);
                return 1;
            }
            lex_next(lx);
            c->not_null = 1;
        }
        else if (kw_is(lx->text, "null"))
        {
            lex_next(lx);
        }
        else if (kw_is(lx->text, "default"))
        {
            lex_next(lx);
            if (lx->kind == T_NUM || lx->kind == T_STR)
            {
                snprintf(c->dflt, sizeof(c->dflt), "%.31s", lx->text);
                c->has_default = 1;
                lex_next(lx);
            }
            else if (lx->kind == T_IDENT && kw_is(lx->text, "null"))
            {
                c->has_default = 0;
                c->dflt[0] = '\0';
                lex_next(lx);
            }
            else if (lx->kind == T_IDENT)
            {
                /* CURRENT_TIMESTAMP[(n)] 等函数式默认值：按文本保存 */
                snprintf(c->dflt, sizeof(c->dflt), "%.31s", lx->text);
                c->has_default = 1;
                lex_next(lx);
                if (lx->kind == T_LPAREN)
                {
                    int depth = 1;
                    lex_next(lx);
                    while (depth > 0 && lx->kind != T_EOF)
                    {
                        if (lx->kind == T_LPAREN) depth++;
                        else if (lx->kind == T_RPAREN) depth--;
                        lex_next(lx);
                    }
                }
            }
            else
            {
                sql_errf("SQL 错误：列 %s 的 DEFAULT 值非法\n", c->name);
                return 1;
            }
        }
        else if (kw_is(lx->text, "primary"))
        {
            lex_next(lx);
            if (lx->kind == T_IDENT && kw_is(lx->text, "key"))
            {
                lex_next(lx);
            }
            c->flags |= GCOL_FLAG_PRIMARY;
        }
        else if (kw_is(lx->text, "auto_increment") || kw_is(lx->text, "autoincrement"))
        {
            c->flags |= GCOL_FLAG_AUTO_INC;
            c->not_null = 1;
            lex_next(lx);
        }
        else if (kw_is(lx->text, "unique") || kw_is(lx->text, "key") ||
                 kw_is(lx->text, "index") || kw_is(lx->text, "unsigned") ||
                 kw_is(lx->text, "signed") || kw_is(lx->text, "zerofill"))
        {
            lex_next(lx);
        }
        else if (kw_is(lx->text, "comment") || kw_is(lx->text, "collate"))
        {
            lex_next(lx);
            if (lx->kind == T_STR || lx->kind == T_IDENT || lx->kind == T_NUM)
            {
                lex_next(lx);
            }
        }
        else if (kw_is(lx->text, "character"))
        {
            lex_next(lx);
            if (lx->kind == T_IDENT && kw_is(lx->text, "set"))
            {
                lex_next(lx);
                if (lx->kind == T_IDENT) lex_next(lx);
            }
        }
        else if (kw_is(lx->text, "on"))
        {
            /* ON UPDATE CURRENT_TIMESTAMP[(n)] */
            lex_next(lx);
            if (lx->kind == T_IDENT && kw_is(lx->text, "update"))
            {
                lex_next(lx);
                if (lx->kind == T_IDENT)
                {
                    lex_next(lx);
                    if (lx->kind == T_LPAREN)
                    {
                        int depth = 1;
                        lex_next(lx);
                        while (depth > 0 && lx->kind != T_EOF)
                        {
                            if (lx->kind == T_LPAREN) depth++;
                            else if (lx->kind == T_RPAREN) depth--;
                            lex_next(lx);
                        }
                    }
                }
            }
        }
        else if (kw_is(lx->text, "references"))
        {
            lex_next(lx);
            while (lx->kind != T_EOF && lx->kind != T_COMMA && lx->kind != T_RPAREN)
            {
                if (lx->kind == T_LPAREN)
                {
                    int depth = 1;
                    lex_next(lx);
                    while (depth > 0 && lx->kind != T_EOF)
                    {
                        if (lx->kind == T_LPAREN) depth++;
                        else if (lx->kind == T_RPAREN) depth--;
                        lex_next(lx);
                    }
                }
                else
                {
                    lex_next(lx);
                }
            }
            break;
        }
        else if (kw_is(lx->text, "check"))
        {
            lex_next(lx);
            if (lx->kind == T_LPAREN)
            {
                int depth = 1;
                lex_next(lx);
                while (depth > 0 && lx->kind != T_EOF)
                {
                    if (lx->kind == T_LPAREN) depth++;
                    else if (lx->kind == T_RPAREN) depth--;
                    lex_next(lx);
                }
            }
        }
        else
        {
            break;
        }
    }
    return 0;
}

static int is_table_constraint_kw(const char *s)
{
    return kw_is(s, "primary") || kw_is(s, "unique") || kw_is(s, "key") ||
           kw_is(s, "index") || kw_is(s, "constraint") || kw_is(s, "foreign") ||
           kw_is(s, "check");
}

/* 跳过括号内列清单（当前 token 为 '('） */
static void skip_paren_group(lexer_t *lx)
{
    if (lx->kind != T_LPAREN)
    {
        return;
    }
    int depth = 1;
    lex_next(lx);
    while (depth > 0 && lx->kind != T_EOF)
    {
        if (lx->kind == T_LPAREN) depth++;
        else if (lx->kind == T_RPAREN) depth--;
        lex_next(lx);
    }
}

/* 跳过约束尾部选项：USING BTREE、COMMENT '...' 等 */
static void skip_constraint_tail(lexer_t *lx)
{
    while (lx->kind == T_IDENT)
    {
        if (kw_is(lx->text, "using") || kw_is(lx->text, "comment") ||
            kw_is(lx->text, "key_block_size") || kw_is(lx->text, "parser"))
        {
            lex_next(lx);
            if (lx->kind == T_IDENT || lx->kind == T_NUM || lx->kind == T_STR)
            {
                lex_next(lx);
            }
        }
        else if (kw_is(lx->text, "visible") || kw_is(lx->text, "invisible"))
        {
            lex_next(lx);
        }
        else
        {
            break;
        }
    }
}

/* 解析表级约束：PRIMARY KEY (...) / UNIQUE|KEY|INDEX (...) / FOREIGN KEY ... / CHECK (...) */
static int parse_table_constraint(lexer_t *lx, gcol_def_t *defs, int ncols)
{
    if (lx->kind != T_IDENT)
    {
        return 0;
    }
    if (kw_is(lx->text, "constraint"))
    {
        lex_next(lx);
        if (lx->kind == T_IDENT && !is_table_constraint_kw(lx->text))
        {
            lex_next(lx); /* 约束名 */
        }
        return parse_table_constraint(lx, defs, ncols);
    }
    if (kw_is(lx->text, "primary"))
    {
        lex_next(lx);
        if (lx->kind == T_IDENT && kw_is(lx->text, "key"))
        {
            lex_next(lx);
        }
        if (lx->kind == T_LPAREN)
        {
            lex_next(lx);
            while (lx->kind == T_IDENT)
            {
                for (int i = 0; i < ncols; i++)
                {
                    if (strcmp(defs[i].name, lx->text) == 0)
                    {
                        defs[i].flags |= GCOL_FLAG_PRIMARY;
                        break;
                    }
                }
                lex_next(lx);
                if (lx->kind == T_COMMA)
                {
                    lex_next(lx);
                    continue;
                }
                break;
            }
            if (lx->kind == T_RPAREN)
            {
                lex_next(lx);
            }
        }
        skip_constraint_tail(lx);
        return 0;
    }
    if (kw_is(lx->text, "unique") || kw_is(lx->text, "key") ||
        kw_is(lx->text, "index"))
    {
        lex_next(lx);
        if (lx->kind == T_IDENT && (kw_is(lx->text, "key") || kw_is(lx->text, "index")))
        {
            lex_next(lx); /* UNIQUE KEY name (...) / UNIQUE INDEX name (...) */
        }
        if (lx->kind == T_IDENT && !kw_is(lx->text, "using") && lx->kind != T_LPAREN)
        {
            lex_next(lx); /* 索引名 */
        }
        if (lx->kind == T_IDENT && kw_is(lx->text, "using"))
        {
            lex_next(lx);
            if (lx->kind == T_IDENT) lex_next(lx);
        }
        if (lx->kind == T_LPAREN)
        {
            skip_paren_group(lx);
        }
        skip_constraint_tail(lx);
        return 0;
    }
    if (kw_is(lx->text, "foreign"))
    {
        while (lx->kind != T_EOF && lx->kind != T_COMMA && lx->kind != T_RPAREN)
        {
            if (lx->kind == T_LPAREN)
            {
                skip_paren_group(lx);
            }
            else
            {
                lex_next(lx);
            }
        }
        return 0;
    }
    if (kw_is(lx->text, "check"))
    {
        lex_next(lx);
        if (lx->kind == T_LPAREN)
        {
            skip_paren_group(lx);
        }
        return 0;
    }
    return 0;
}

/* CREATE TABLE <表> [ ( <列定义>, ... ) ] / CREATE [UNIQUE] INDEX ...
 * 不带列定义时沿用旧式 11 列学生结构；带列定义时建通用表（v4.7）。 */
static int parse_create(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    lex_next(lx);
    if (lx->kind == T_IDENT && (kw_is(lx->text, "database") || kw_is(lx->text, "schema")))
    {
        lex_next(lx);
        if (lx->kind == T_IDENT && kw_is(lx->text, "if"))
        {
            lex_next(lx);
            if (lx->kind != T_IDENT || !kw_is(lx->text, "not"))
            {
                sql_errf("SQL 错误：IF 后需要 NOT EXISTS\n");
                return 1;
            }
            lex_next(lx);
            if (lx->kind != T_IDENT || !kw_is(lx->text, "exists"))
            {
                sql_errf("SQL 错误：IF NOT 后需要 EXISTS\n");
                return 1;
            }
            out->if_not_exists = 1;
            lex_next(lx);
        }
        if (lx->kind != T_IDENT)
        {
            sql_errf("SQL 错误：DATABASE 后需要库名\n");
            return 1;
        }
        out->type = STMT_CREATE_DATABASE;
        snprintf(out->db_name, sizeof(out->db_name), "%.63s", lx->text);
        lex_next(lx);
        while (lx->kind != T_EOF && lx->kind != T_SEMI)
        {
            lex_next(lx);
        }
        return 0;
    }
    if (lx->kind == T_IDENT && kw_is(lx->text, "unique"))
    {
        lex_next(lx);
        if (lx->kind != T_IDENT || !kw_is(lx->text, "index"))
        {
            sql_errf("SQL 错误：CREATE UNIQUE 后需要 INDEX\n");
            return 1;
        }
    }
    if (lx->kind == T_IDENT && kw_is(lx->text, "index"))
    {
        /* CREATE [UNIQUE] INDEX [IF NOT EXISTS] name ON table (cols) */
        lex_next(lx);
        if (lx->kind == T_IDENT && kw_is(lx->text, "if"))
        {
            lex_next(lx);
            if (lx->kind == T_IDENT && kw_is(lx->text, "not"))
            {
                lex_next(lx);
                if (lx->kind == T_IDENT && kw_is(lx->text, "exists")) lex_next(lx);
            }
        }
        if (lx->kind == T_IDENT)
        {
            out->type = STMT_CREATE_INDEX;
            snprintf(out->alter_new_name, sizeof(out->alter_new_name), "%.31s", lx->text);
            lex_next(lx);
        }
        if (lx->kind == T_IDENT && kw_is(lx->text, "on"))
        {
            lex_next(lx);
            if (lx->kind == T_IDENT)
            {
                snprintf(out->table, sizeof(out->table), "%.31s", lx->text);
                lex_next(lx);
            }
        }
        if (lx->kind == T_LPAREN)
        {
            skip_paren_group(lx);
        }
        return 0;
    }
    if (lx->kind != T_IDENT || !kw_is(lx->text, "table"))
    {
        sql_errf("SQL 错误：CREATE 后需要 TABLE 或 INDEX\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind == T_IDENT && kw_is(lx->text, "if"))
    {
        lex_next(lx);
        if (lx->kind != T_IDENT || !kw_is(lx->text, "not"))
        {
            sql_errf("SQL 错误：IF 后需要 NOT EXISTS\n");
            return 1;
        }
        lex_next(lx);
        if (lx->kind != T_IDENT || !kw_is(lx->text, "exists"))
        {
            sql_errf("SQL 错误：IF NOT 后需要 EXISTS\n");
            return 1;
        }
        out->if_not_exists = 1;
        lex_next(lx);
    }
    if (lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：TABLE 后需要表名\n");
        return 1;
    }
    if (!db_table_name_ok(lx->text))
    {
        sql_errf("SQL 错误：表名非法 %s（字母数字下划线，1..31 字符）\n", lx->text);
        return 1;
    }
    out->type = STMT_CREATE_TABLE;
    out->ncoldefs = 0;
    snprintf(out->table, sizeof(out->table), "%.31s", lx->text);
    lex_next(lx);
    if (lx->kind != T_LPAREN)
    {
        return 0; /* 旧式：CREATE TABLE <表>（固定学生结构） */
    }
    lex_next(lx);
    int ncols = 0;
    for (;;)
    {
        if (lx->kind == T_RPAREN)
        {
            lex_next(lx);
            break;
        }
        if (lx->kind == T_IDENT && is_table_constraint_kw(lx->text))
        {
            if (parse_table_constraint(lx, out->coldefs, ncols) != 0)
            {
                return 1;
            }
        }
        else
        {
            if (lx->kind != T_IDENT)
            {
                sql_errf("SQL 错误：列定义需要列名\n");
                return 1;
            }
            if (ncols >= GEN_MAX_COLS)
            {
                sql_errf("SQL 错误：列数不能超过 %d\n", GEN_MAX_COLS);
                return 1;
            }
            gcol_def_t c;
            memset(&c, 0, sizeof(c));
            snprintf(c.name, sizeof(c.name), "%.31s", lx->text);
            lex_next(lx);
            if (parse_col_type(lx, &c) != 0)
            {
                return 1;
            }
            if (parse_col_constraints(lx, &c) != 0)
            {
                return 1;
            }
            out->coldefs[ncols++] = c;
        }
        if (lx->kind == T_COMMA)
        {
            lex_next(lx);
            continue;
        }
        if (lx->kind == T_RPAREN)
        {
            lex_next(lx);
            break;
        }
        sql_errf("SQL 错误：列定义之间需要逗号或 )\n");
        return 1;
    }
    out->ncoldefs = ncols;
    /* 跳过表选项：ENGINE=InnoDB AUTO_INCREMENT=... DEFAULT CHARSET=... COLLATE=... COMMENT='...' */
    while (lx->kind != T_EOF && lx->kind != T_SEMI)
    {
        lex_next(lx);
    }
    return 0;
}
/* DROP TABLE [IF EXISTS] <表> | DROP INDEX [IF EXISTS] <索引> [ON <表>] */
static int parse_drop(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    lex_next(lx);
    if (lx->kind == T_IDENT && (kw_is(lx->text, "database") || kw_is(lx->text, "schema")))
    {
        lex_next(lx);
        if (lx->kind == T_IDENT && kw_is(lx->text, "if"))
        {
            lex_next(lx);
            if (lx->kind != T_IDENT || !kw_is(lx->text, "exists"))
            {
                sql_errf("SQL 错误：IF 后需要 EXISTS\n");
                return 1;
            }
            out->if_exists = 1;
            lex_next(lx);
        }
        if (lx->kind != T_IDENT)
        {
            sql_errf("SQL 错误：DATABASE 后需要库名\n");
            return 1;
        }
        out->type = STMT_DROP_DATABASE;
        snprintf(out->db_name, sizeof(out->db_name), "%.63s", lx->text);
        lex_next(lx);
        return 0;
    }
    if (lx->kind == T_IDENT && kw_is(lx->text, "index"))
    {
        lex_next(lx);
        if (lx->kind == T_IDENT && kw_is(lx->text, "if"))
        {
            lex_next(lx);
            if (lx->kind == T_IDENT && kw_is(lx->text, "exists")) lex_next(lx);
        }
        if (lx->kind == T_IDENT)
        {
            snprintf(out->alter_new_name, sizeof(out->alter_new_name), "%.31s", lx->text);
            lex_next(lx);
        }
        if (lx->kind == T_IDENT && kw_is(lx->text, "on"))
        {
            lex_next(lx);
            if (lx->kind == T_IDENT) lex_next(lx);
        }
        out->type = STMT_DROP_INDEX;
        return 0;
    }
    if (lx->kind != T_IDENT || !kw_is(lx->text, "table"))
    {
        sql_errf("SQL 错误：DROP 后需要 TABLE 或 INDEX\n");
        return 1;
    }
    lex_next(lx);
    out->if_exists = 0;
    if (lx->kind == T_IDENT && kw_is(lx->text, "if"))
    {
        lex_next(lx);
        if (lx->kind != T_IDENT || !kw_is(lx->text, "exists"))
        {
            sql_errf("SQL 错误：IF 后需要 EXISTS\n");
            return 1;
        }
        out->if_exists = 1;
        lex_next(lx);
    }
    if (lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：TABLE 后需要表名\n");
        return 1;
    }
    out->type = STMT_DROP_TABLE;
    snprintf(out->table, sizeof(out->table), "%.31s", lx->text);
    lex_next(lx);
    return 0;
}

/* USE <库名> */
static int parse_use(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;
    lex_next(lx);
    if (lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：USE 后需要库名\n");
        return 1;
    }
    out->type = STMT_USE;
    snprintf(out->use_db, sizeof(out->use_db), "%.63s", lx->text);
    lex_next(lx);
    return 0;
}

static int parse_coldef_here(lexer_t *lx, gcol_def_t *c)
{
    if (lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：ALTER TABLE 列定义需要列名\n");
        return 1;
    }
    memset(c, 0, sizeof(*c));
    snprintf(c->name, sizeof(c->name), "%.31s", lx->text);
    lex_next(lx);
    if (parse_col_type(lx, c) != 0)
    {
        return 1;
    }
    if (parse_col_constraints(lx, c) != 0)
    {
        return 1;
    }
    return 0;
}

/* ALTER TABLE <表> ADD|DROP|MODIFY|CHANGE|RENAME ... */
static int parse_alter(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    lex_next(lx);
    if (lx->kind != T_IDENT || !kw_is(lx->text, "table"))
    {
        sql_errf("SQL 错误：ALTER 后需要 TABLE\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：ALTER TABLE 后需要表名\n");
        return 1;
    }
    out->type = STMT_ALTER_TABLE;
    snprintf(out->table, sizeof(out->table), "%.31s", lx->text);
    lex_next(lx);
    if (lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：ALTER TABLE 后需要 ADD/DROP/MODIFY/CHANGE/RENAME\n");
        return 1;
    }
    if (kw_is(lx->text, "add"))
    {
        lex_next(lx);
        if (lx->kind == T_IDENT &&
            (kw_is(lx->text, "index") || kw_is(lx->text, "key") ||
             kw_is(lx->text, "unique") || kw_is(lx->text, "primary") ||
             kw_is(lx->text, "constraint") || kw_is(lx->text, "foreign") ||
             kw_is(lx->text, "fulltext") || kw_is(lx->text, "spatial")))
        {
            out->alter_op = ALTER_NOOP;
            while (lx->kind != T_EOF && lx->kind != T_SEMI)
            {
                if (lx->kind == T_LPAREN) skip_paren_group(lx);
                else lex_next(lx);
            }
            return 0;
        }
        if (lx->kind == T_IDENT && kw_is(lx->text, "column"))
        {
            lex_next(lx);
        }
        if (parse_coldef_here(lx, &out->alter_def) != 0)
        {
            return 1;
        }
        out->alter_op = ALTER_ADD_COLUMN;
        snprintf(out->alter_name, sizeof(out->alter_name), "%s", out->alter_def.name);
        return 0;
    }
    if (kw_is(lx->text, "drop"))
    {
        lex_next(lx);
        if (lx->kind == T_IDENT &&
            (kw_is(lx->text, "index") || kw_is(lx->text, "key") ||
             kw_is(lx->text, "primary") || kw_is(lx->text, "constraint") ||
             kw_is(lx->text, "foreign")))
        {
            out->alter_op = ALTER_NOOP;
            while (lx->kind != T_EOF && lx->kind != T_SEMI)
            {
                if (lx->kind == T_LPAREN) skip_paren_group(lx);
                else lex_next(lx);
            }
            return 0;
        }
        if (lx->kind == T_IDENT && kw_is(lx->text, "column"))
        {
            lex_next(lx);
        }
        if (lx->kind != T_IDENT)
        {
            sql_errf("SQL 错误：ALTER TABLE DROP 后需要列名\n");
            return 1;
        }
        out->alter_op = ALTER_DROP_COLUMN;
        snprintf(out->alter_name, sizeof(out->alter_name), "%.31s", lx->text);
        lex_next(lx);
        return 0;
    }
    if (kw_is(lx->text, "modify"))
    {
        lex_next(lx);
        if (lx->kind == T_IDENT && kw_is(lx->text, "column"))
        {
            lex_next(lx);
        }
        if (parse_coldef_here(lx, &out->alter_def) != 0)
        {
            return 1;
        }
        out->alter_op = ALTER_MODIFY_COLUMN;
        snprintf(out->alter_name, sizeof(out->alter_name), "%s", out->alter_def.name);
        return 0;
    }
    if (kw_is(lx->text, "change"))
    {
        lex_next(lx);
        if (lx->kind == T_IDENT && kw_is(lx->text, "column"))
        {
            lex_next(lx);
        }
        if (lx->kind != T_IDENT)
        {
            sql_errf("SQL 错误：ALTER TABLE CHANGE 后需要旧列名\n");
            return 1;
        }
        snprintf(out->alter_name, sizeof(out->alter_name), "%.31s", lx->text);
        lex_next(lx);
        if (parse_coldef_here(lx, &out->alter_def) != 0)
        {
            return 1;
        }
        snprintf(out->alter_new_name, sizeof(out->alter_new_name), "%s", out->alter_def.name);
        out->alter_op = ALTER_CHANGE_COLUMN;
        return 0;
    }
    if (kw_is(lx->text, "rename"))
    {
        lex_next(lx);
        if (lx->kind == T_IDENT && (kw_is(lx->text, "to") || kw_is(lx->text, "as")))
        {
            lex_next(lx);
        }
        if (lx->kind != T_IDENT || !db_table_name_ok(lx->text))
        {
            sql_errf("SQL 错误：ALTER TABLE RENAME 后需要合法的新表名\n");
            return 1;
        }
        out->alter_op = ALTER_RENAME_TABLE;
        snprintf(out->alter_new_name, sizeof(out->alter_new_name), "%.31s", lx->text);
        lex_next(lx);
        return 0;
    }
    sql_errf("SQL 错误：ALTER TABLE 不支持的操作: %s\n", lx->text);
    return 1;
}

/* DESCRIBE <表>（同 DESC） */
static int parse_describe(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    lex_next(lx);
    if (lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：DESCRIBE 后需要表名\n");
        return 1;
    }
    out->type = STMT_DESCRIBE;
    snprintf(out->table, sizeof(out->table), "%.31s", lx->text);
    lex_next(lx);
    return 0;
}

/* SQL 解析主函数 */
static int sql_parser_parse(sql_parser_t *parser)
{
    if (parser == NULL || parser->stmt == NULL)
    {
        return 1;
    }

    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;
    memset(out, 0, sizeof(*out));

    lx->p = (parser->sql != NULL) ? parser->sql : "";
    lex_next(lx);
    if (lx->kind != T_IDENT)
    {
        sql_errf("SQL 错误：空语句\n");
        return 1;
    }

    int rc;
    if (kw_is(lx->text, "explain"))
    {
        lex_next(lx);
        if (lx->kind != T_IDENT || !kw_is(lx->text, "select"))
        {
            sql_errf("SQL 错误：目前只支持 EXPLAIN SELECT ...\n");
            return 1;
        }
        rc = parser->parse_select(parser);
        if (rc == 0)
        {
            out->explain = 1;
        }
    }
    else if (kw_is(lx->text, "select"))
    {
        rc = parser->parse_select(parser);
    }
    else if (kw_is(lx->text, "delete"))
    {
        rc = parser->parse_delete(parser);
    }
    else if (kw_is(lx->text, "update"))
    {
        rc = parser->parse_update(parser);
    }
    else if (kw_is(lx->text, "insert"))
    {
        rc = parser->parse_insert(parser);
    }
    else if (kw_is(lx->text, "show"))
    {
        rc = parser->parse_show(parser);
    }
    else if (kw_is(lx->text, "create"))
    {
        rc = parser->parse_create(parser);
    }
    else if (kw_is(lx->text, "drop"))
    {
        rc = parser->parse_drop(parser);
    }
    else if (kw_is(lx->text, "describe") || kw_is(lx->text, "desc"))
    {
        rc = parser->parse_describe(parser);
    }
    else if (kw_is(lx->text, "use"))
    {
        rc = parse_use(parser);
    }
    else if (kw_is(lx->text, "alter"))
    {
        rc = parse_alter(parser);
    }
    /* 事务/保存点相关 */
    else if (kw_is(lx->text, "begin") || kw_is(lx->text, "commit") ||
             kw_is(lx->text, "rollback") || kw_is(lx->text, "start") ||
             kw_is(lx->text, "savepoint") || kw_is(lx->text, "release") ||
             kw_is(lx->text, "checkpoint"))
    {
        char first[16];
        snprintf(first, sizeof(first), "%.15s", lx->text);
        lex_next(lx);
        if (kw_is(first, "checkpoint"))
        {
            out->type = STMT_CHECKPOINT;
            rc = 0;
        }
        else if (kw_is(first, "savepoint"))
        {
            if (lx->kind != T_IDENT)
            {
                sql_errf("SQL 错误：SAVEPOINT 后需要名称\n");
                return 1;
            }
            snprintf(out->savepoint, sizeof(out->savepoint), "%.31s", lx->text);
            lex_next(lx);
            out->type = STMT_SAVEPOINT;
            rc = 0;
        }
        else if (kw_is(first, "release"))
        {
            if (lx->kind == T_IDENT && kw_is(lx->text, "savepoint"))
            {
                lex_next(lx);
            }
            if (lx->kind != T_IDENT)
            {
                sql_errf("SQL 错误：RELEASE SAVEPOINT 后需要名称\n");
                return 1;
            }
            snprintf(out->savepoint, sizeof(out->savepoint), "%.31s", lx->text);
            lex_next(lx);
            out->type = STMT_RELEASE_SAVEPOINT;
            rc = 0;
        }
        else if (kw_is(first, "start"))
        {
            if (lx->kind != T_IDENT || !kw_is(lx->text, "transaction"))
            {
                sql_errf("SQL 错误：START 后需要 TRANSACTION\n");
                return 1;
            }
            lex_next(lx);
            out->type = STMT_BEGIN;
            rc = 0;
        }
        else
        {
            if (kw_is(first, "begin"))
            {
                out->type = STMT_BEGIN;
            }
            else if (kw_is(first, "commit"))
            {
                out->type = STMT_COMMIT;
            }
            else
            {
                out->type = STMT_ROLLBACK;
            }
            /* 可选的 WORK / TRANSACTION 后缀 */
            if (lx->kind == T_IDENT &&
                (kw_is(lx->text, "work") || kw_is(lx->text, "transaction")))
            {
                lex_next(lx);
            }
            /* ROLLBACK [WORK] TO [SAVEPOINT] 名称 */
            if (kw_is(first, "rollback") && lx->kind == T_IDENT &&
                kw_is(lx->text, "to"))
            {
                lex_next(lx);
                if (lx->kind == T_IDENT && kw_is(lx->text, "savepoint"))
                {
                    lex_next(lx);
                }
                if (lx->kind != T_IDENT)
                {
                    sql_errf("SQL 错误：ROLLBACK TO 后需要保存点名称\n");
                    return 1;
                }
                snprintf(out->savepoint, sizeof(out->savepoint), "%.31s", lx->text);
                lex_next(lx);
                out->type = STMT_ROLLBACK_TO;
            }
            rc = 0;
        }
    }
    else
    {
        sql_errf("SQL 错误：只支持 SELECT/INSERT/UPDATE/DELETE/SHOW/CREATE/DROP/DESCRIBE/BEGIN/COMMIT/ROLLBACK/SAVEPOINT/RELEASE/CHECKPOINT\n");
        return 1;
    }
    if (rc != 0)
    {
        return 1;
    }
    if (lx->kind != T_EOF && lx->kind != T_SEMI)
    {
        sql_errf("SQL 错误：语句后有多余内容\n");
        return 1;
    }
    return 0;
}

static int sql_parser_init(sql_parser_t *parser, const char *sql, stmt_t *out)
{
    if (parser == NULL || out == NULL)
    {
        return 1;
    }

    parser->sql = (sql != NULL) ? sql : "";
    parser->stmt = out;
    parser->lexer.p = parser->sql;

    parser->init = sql_parser_init;
    parser->parse = sql_parser_parse;
    parser->parse_select = parse_select;
    parser->parse_delete = parse_delete;
    parser->parse_update = parse_update;
    parser->parse_insert = parse_insert;
    parser->parse_show = parse_show;
    parser->parse_create = parse_create;
    parser->parse_drop = parse_drop;
    parser->parse_describe = parse_describe;
    return 0;
}

int sql_parse(const char *sql, stmt_t *out)
{
    sql_parser_t parser;
    sql_arena_reset();
    g_sql_err[0] = '\0';
    memset(&parser, 0, sizeof(parser));
    parser.init = sql_parser_init;

    if (parser.init(&parser, sql, out) != 0)
    {
        return 1;
    }
    return parser.parse(&parser);
}
