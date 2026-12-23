#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql.h"
#include "stmt.h"
#include "catalog.h"

/* 小词法 */
typedef enum
{
    T_EOF,
    T_IDENT,
    T_QIDENT, /* 反引号标识符 `name` */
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

#define LEX_TEXT_CAP 65536u /* 单值上限 64KB（含结尾 NUL） */

typedef struct
{
    const char *p;
    tok_t kind;
    int overflow; /* 当前 token 超过 LEX_TEXT_CAP 被截断 */
    char text[LEX_TEXT_CAP];
} lexer_t;

static void *stmt_arena_alloc(stmt_t *st, size_t n);
static char *stmt_arena_strdup(stmt_t *st, const char *s);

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
    int (*parse_use)(struct sql_parser_t *parser);
    int (*parse_set)(struct sql_parser_t *parser);
} sql_parser_t;

/* 跳空白与注释：-- 行注释（后跟空白/行尾，MySQL 规则）、# 行注释、斜杠星号块注释 */
static void lex_skip_ws_comments(lexer_t *lx)
{
    const char *p = lx->p;
    for (;;)
    {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        {
            p++;
        }
        if (p[0] == '-' && p[1] == '-' && (p[2] == '\0' || p[2] == ' ' || p[2] == '\t' ||
                                           p[2] == '\r' || p[2] == '\n'))
        {
            p += 2;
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
            p += 2;
            while (*p != '\0' && !(p[0] == '*' && p[1] == '/'))
            {
                p++;
            }
            if (*p != '\0')
            {
                p += 2;
            }
            continue;
        }
        break;
    }
    lx->p = p;
}

/* MySQL 字符串转义：\n \r \t \0 \b \Z \' \" \\；未知转义保留原字符 */
static char mysql_unescape_char(char e)
{
    switch (e)
    {
    case 'n':
        return '\n';
    case 'r':
        return '\r';
    case 't':
        return '\t';
    case '0':
        return '\0';
    case 'b':
        return '\b';
    case 'Z':
        return '\x1a';
    default:
        return e;
    }
}

static void lex_next(lexer_t *lx)
{
    const char *p = lx->p;
    lex_skip_ws_comments(lx);
    p = lx->p;
    lx->text[0] = '\0';
    lx->overflow = 0;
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
    if (*p == '!' && p[1] == '=')
    {
        lx->kind = T_NE;
        lx->p += 2;
        return;
    }
    if (*p == '<' && p[1] == '>')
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
        /* 反引号标识符：`` 双写表示一个反引号；超出 text 缓冲仍继续消费 */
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
                    else
                    {
                        lx->overflow = 1;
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
            else
            {
                lx->overflow = 1;
            }
            p++;
        }
        lx->text[n] = '\0';
        lx->p = p;
        lx->kind = T_QIDENT;
        return;
    }
    if (*p == '\'' || *p == '"')
    {
        char q = *p++;
        size_t n = 0;
        while (*p != '\0')
        {
            if (*p == '\\' && p[1] != '\0')
            {
                char e = p[1];
                p += 2;
                if (n + 1 < sizeof(lx->text))
                {
                    lx->text[n++] = mysql_unescape_char(e);
                }
                else
                {
                    lx->overflow = 1;
                }
                continue;
            }
            if (*p == q && p[1] == q)
            {
                /* '' / "" 双写：一个引号字符 */
                if (n + 1 < sizeof(lx->text))
                {
                    lx->text[n++] = q;
                }
                else
                {
                    lx->overflow = 1;
                }
                p += 2;
                continue;
            }
            if (*p == q)
            {
                p++;
                break;
            }
            if (n + 1 < sizeof(lx->text))
            {
                lx->text[n++] = *p;
            }
            else
            {
                lx->overflow = 1;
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
            if (n + 1 < sizeof(lx->text))
            {
                lx->text[n++] = *p;
            }
            p++;
        }
        while (isdigit((unsigned char)*p))
        {
            if (n + 1 < sizeof(lx->text))
            {
                lx->text[n++] = *p;
            }
            p++;
        }
        /* 可选小数部分（HAVING AVG(...) > 80.5） */
        if (*p == '.' && isdigit((unsigned char)p[1]))
        {
            if (n + 2 < sizeof(lx->text))
            {
                lx->text[n++] = *p;
            }
            p++;
            while (isdigit((unsigned char)*p))
            {
                if (n + 1 < sizeof(lx->text))
                {
                    lx->text[n++] = *p;
                }
                p++;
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
        while (isalnum((unsigned char)*p) || *p == '_' || ((unsigned char)*p >= 0x80))
        {
            if (n + 1 < sizeof(lx->text))
            {
                lx->text[n++] = *p;
            }
            p++;
        }
        lx->text[n] = '\0';
        lx->p = p;
        lx->kind = T_IDENT;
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

/* 标识符：裸标识符或反引号标识符 */
static int tok_is_ident(const lexer_t *lx)
{
    return lx->kind == T_IDENT || lx->kind == T_QIDENT;
}

/* 关键字：只匹配裸标识符（反引号内视为普通名字，不命中关键字） */
static int tok_is_kw(const lexer_t *lx, const char *kw)
{
    return lx->kind == T_IDENT && kw_is(lx->text, kw);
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
    if (!tok_is_kw(lx, "where"))
    {
        fprintf(stderr, "SQL 错误：需要 WHERE id = N\n");
        return 1;
    }
    lex_next(lx);
    if (!tok_is_kw(lx, "id"))
    {
        fprintf(stderr, "SQL 错误：只支持 WHERE id = N\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_EQ)
    {
        fprintf(stderr, "SQL 错误：WHERE 后需要 =\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_NUM)
    {
        fprintf(stderr, "SQL 错误：id 须为数字\n");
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
        fprintf(stderr, "SQL 错误：需要数字\n");
        return 1;
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "%.31s", lx->text);
    lex_next(lx);
    char *end = NULL;
    long long v = strtoll(buf, &end, 10);
    if (end == buf || *end != '\0')
    {
        fprintf(stderr, "SQL 错误：数字非法 %s\n", buf);
        return 1;
    }
    *out = (int64_t)v;
    return 0;
}

/* 可选 LIMIT 尾（无则 limit 不变） */
static int parse_limit_tail(lexer_t *lx, int *limit)
{
    if (!tok_is_kw(lx, "limit"))
    {
        return 0;
    }
    lex_next(lx);
    int64_t v = 0;
    if (parse_num_val(lx, &v) != 0 || v < 0 || v > INT32_MAX)
    {
        fprintf(stderr, "SQL 错误：LIMIT 须为非负整数\n");
        return 1;
    }
    *limit = (int)v;
    return 0;
}

/* AND/OR 第二谓词（当前须为连接词关键字） */
static int parse_pred2(lexer_t *lx, stmt_t *out)
{
    int is_or = kw_is(lx->text, "or");
    lex_next(lx);
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：AND/OR 后需要列名\n");
        return 1;
    }
    int idx = stmt_col_index(lx->text);
    if (idx < 0)
    {
        fprintf(stderr, "SQL 错误：AND/OR 未知列 %s\n", lx->text);
        return 1;
    }
    lex_next(lx);
    filter_op_t op;
    if (lx->kind == T_EQ)
        op = FILT_EQ;
    else if (lx->kind == T_GE)
        op = FILT_GE;
    else if (lx->kind == T_GT)
        op = FILT_GT;
    else if (lx->kind == T_LE)
        op = FILT_LE;
    else if (lx->kind == T_LT)
        op = FILT_LT;
    else if (tok_is_kw(lx, "like"))
        op = FILT_LIKE;
    else
    {
        fprintf(stderr, "SQL 错误：第二个条件只支持 = / >= / > / <= / < / LIKE\n");
        return 1;
    }
    lex_next(lx);
    if (op == FILT_LIKE && stmt_col_is_int(idx))
    {
        fprintf(stderr, "SQL 错误：LIKE 只支持文本列\n");
        return 1;
    }
    out->has_pred2 = 1;
    out->or_flag = is_or;
    out->pred2.col = idx;
    out->pred2.op = op;
    out->pred2.ival = 0;
    out->pred2.sval[0] = '\0';
    if (stmt_col_is_int(idx))
    {
        int64_t v = 0;
        if (parse_num_val(lx, &v) != 0)
        {
            return 1;
        }
        out->pred2.ival = v;
    }
    else
    {
        if (lx->kind != T_NUM && lx->kind != T_STR && !tok_is_ident(lx))
        {
            fprintf(stderr, "SQL 错误：AND/OR 后需要值\n");
            return 1;
        }
        snprintf(out->pred2.sval, sizeof(out->pred2.sval), "%.255s", lx->text);
        lex_next(lx);
    }
    return 0;
}

/* 可选 ORDER BY 尾（无则不动 out） */
static int parse_order_tail(lexer_t *lx, stmt_t *out)
{
    if (!tok_is_kw(lx, "order"))
    {
        return 0;
    }
    lex_next(lx);
    if (!tok_is_kw(lx, "by"))
    {
        fprintf(stderr, "SQL 错误：ORDER 后需要 BY\n");
        return 1;
    }
    lex_next(lx);
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：ORDER BY 后需要列名或聚合函数\n");
        return 1;
    }
    agg_func_t oaf = agg_keyword(lx->text);
    out->has_order = 1;
    if (oaf != AGG_NONE)
    {
        /* ORDER BY COUNT(*) / AVG(score) ...（分组聚合排序） */
        lex_next(lx); /* 函数名 */
        if (lx->kind != T_LPAREN)
        {
            fprintf(stderr, "SQL 错误：ORDER BY 聚合后需要 (\n");
            return 1;
        }
        lex_next(lx);
        int ocol = -1;
        if (oaf == AGG_COUNT && lx->kind == T_STAR)
        {
            lex_next(lx);
        }
        else
        {
            if (!tok_is_ident(lx))
            {
                fprintf(stderr, "SQL 错误：ORDER BY 聚合需要列参数\n");
                return 1;
            }
            ocol = stmt_col_index(lx->text);
            if (ocol < 0)
            {
                fprintf(stderr, "SQL 错误：ORDER BY 未知列 %s\n", lx->text);
                return 1;
            }
            lex_next(lx);
        }
        if (lx->kind != T_RPAREN)
        {
            fprintf(stderr, "SQL 错误：ORDER BY 聚合缺少 )\n");
            return 1;
        }
        lex_next(lx);
        out->order_is_agg = 1;
        out->order_agg_func = (int)oaf;
        out->order_agg_col = ocol;
    }
    else
    {
        int idx = stmt_col_index(lx->text);
        if (idx < 0)
        {
            fprintf(stderr, "SQL 错误：ORDER BY 未知列 %s\n", lx->text);
            return 1;
        }
        lex_next(lx);
        out->order_col = idx;
    }
    out->order_desc = 0;
    if (tok_is_kw(lx, "desc"))
    {
        out->order_desc = 1;
        lex_next(lx);
    }
    else if (tok_is_kw(lx, "asc"))
    {
        lex_next(lx);
    }
    return 0;
}

/* HAVING <聚合> <比较符> <值>（GROUP BY 之后，ORDER BY 之前） */
static int parse_having(lexer_t *lx, stmt_t *out)
{
    if (!tok_is_kw(lx, "having"))
    {
        return 0;
    }
    lex_next(lx);
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：HAVING 后需要聚合条件，如 COUNT(*) > 1\n");
        return 1;
    }
    agg_func_t af = agg_keyword(lx->text);
    if (af == AGG_NONE)
    {
        fprintf(stderr, "SQL 错误：HAVING 只支持聚合条件（普通列过滤请写在 WHERE）\n");
        return 1;
    }
    lex_next(lx); /* 函数名 */
    if (lx->kind != T_LPAREN)
    {
        fprintf(stderr, "SQL 错误：HAVING 聚合后需要 (\n");
        return 1;
    }
    lex_next(lx);
    int col = -1;
    if (af == AGG_COUNT && lx->kind == T_STAR)
    {
        lex_next(lx);
    }
    else
    {
        if (!tok_is_ident(lx))
        {
            fprintf(stderr, "SQL 错误：HAVING 聚合需要列参数（COUNT 可用 *）\n");
            return 1;
        }
        col = stmt_col_index(lx->text);
        if (col < 0)
        {
            fprintf(stderr, "SQL 错误：HAVING 未知列 %s\n", lx->text);
            return 1;
        }
        if ((af == AGG_SUM || af == AGG_AVG) && !stmt_col_is_int(col))
        {
            fprintf(stderr, "SQL 错误：SUM/AVG 只支持数值列\n");
            return 1;
        }
        lex_next(lx);
    }
    if (lx->kind != T_RPAREN)
    {
        fprintf(stderr, "SQL 错误：HAVING 聚合缺少 )\n");
        return 1;
    }
    lex_next(lx);

    filter_op_t op;
    if (lx->kind == T_EQ)
        op = FILT_EQ;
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
        fprintf(stderr, "SQL 错误：HAVING 比较只支持 = / >= / > / <= / <\n");
        return 1;
    }
    lex_next(lx);

    stmt_having_t *h = &out->having;
    memset(h, 0, sizeof(*h));
    h->active = 1;
    h->func = (int)af;
    h->col = col;
    h->op = op;

    int text_agg = (af == AGG_MIN || af == AGG_MAX) && col >= 0 &&
                   !stmt_col_is_int(col);
    if (text_agg)
    {
        if (lx->kind != T_STR && !tok_is_ident(lx))
        {
            fprintf(stderr, "SQL 错误：HAVING 文本聚合需要字符串值\n");
            return 1;
        }
        h->text_val = 1;
        snprintf(h->sval, sizeof(h->sval), "%.255s", lx->text);
        lex_next(lx);
    }
    else
    {
        if (lx->kind != T_NUM)
        {
            fprintf(stderr, "SQL 错误：HAVING 阈值须为数字\n");
            return 1;
        }
        h->dval = strtod(lx->text, NULL);
        lex_next(lx);
    }
    return 0;
}

/* 可选 GROUP BY 单列，随后可选 HAVING */
static int parse_group_having_tail(lexer_t *lx, stmt_t *out)
{
    if (tok_is_kw(lx, "group"))
    {
        lex_next(lx);
        if (!tok_is_kw(lx, "by"))
        {
            fprintf(stderr, "SQL 错误：GROUP 后需要 BY\n");
            return 1;
        }
        lex_next(lx);
        if (!tok_is_ident(lx))
        {
            fprintf(stderr, "SQL 错误：GROUP BY 后需要列名\n");
            return 1;
        }
        int gc = stmt_col_index(lx->text);
        if (gc < 0)
        {
            fprintf(stderr, "SQL 错误：GROUP BY 未知列 %s\n", lx->text);
            return 1;
        }
        lex_next(lx);
        if (lx->kind == T_COMMA)
        {
            fprintf(stderr, "SQL 错误：教学版暂不支持多列 GROUP BY\n");
            return 1;
        }
        out->has_group = 1;
        out->group_col = gc;
    }
    if (parse_having(lx, out) != 0)
    {
        return 1;
    }
    return 0;
}

static int parse_select_generic(sql_parser_t *parser);
static int parse_select_legacy(sql_parser_t *parser);

/* Phase 7：SELECT 预扫描。发现非旧学生表列标识符（或反引号列等）时，
 * 改走通用 parse_select_generic，让 schema 专有列名可被解析；否则保留
 * 原有学生表解析器，确保 305 条回归与旧执行器行为完全不变。 */
static int select_is_generic_keyword(const char *s)
{
    static const char *kws[] = {
        "distinct", "where", "and", "or", "not", "between", "like", "is", "null",
        "group", "by", "having", "order", "asc", "desc", "limit",
        "count", "sum", "avg", "min", "max", "as", "in", "true", "false",
        NULL
    };
    for (int i = 0; kws[i] != NULL; i++)
    {
        if (kw_is(s, kws[i]))
        {
            return 1;
        }
    }
    return 0;
}

static int select_needs_generic(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    const char *saved_p = lx->p;
    int skip_one = 0;
    int after_cmp = 0;
    int unknown = 0;

    for (;;)
    {
        lex_next(lx);
        if (lx->kind == T_EOF || lx->kind == T_SEMI)
        {
            break;
        }
        if (after_cmp)
        {
            after_cmp = 0;
            continue;
        }
        if (skip_one)
        {
            skip_one = 0;
            continue;
        }
        if (tok_is_kw(lx, "from"))
        {
            skip_one = 1;
            continue;
        }
        switch (lx->kind)
        {
        case T_EQ:
        case T_NE:
        case T_GT:
        case T_GE:
        case T_LT:
        case T_LE:
            after_cmp = 1;
            continue;
        case T_IDENT:
            if (select_is_generic_keyword(lx->text))
            {
                continue;
            }
            if (stmt_col_index(lx->text) >= 0)
            {
                continue;
            }
            unknown = 1;
            break;
        case T_QIDENT:
            /* 反引号标识符通常是 schema 列名；表名已被 FROM 跳过 */
            unknown = 1;
            break;
        default:
            continue;
        }
        break;
    }

    lx->p = saved_p;
    lx->kind = T_IDENT;
    lx->overflow = 0;
    snprintf(lx->text, sizeof(lx->text), "select");
    return unknown;
}

static int parse_select(sql_parser_t *parser)
{
    if (select_needs_generic(parser))
    {
        return parse_select_generic(parser);
    }
    return parse_select_legacy(parser);
}

static int parse_select_legacy(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    /* SELECT [DISTINCT] (*|列清单|聚合清单) FROM students ... */
    lex_next(lx);
    int distinct = 0;
    if (tok_is_kw(lx, "distinct"))
    {
        distinct = 1;
        lex_next(lx);
    }
    int proj[11];
    int nproj = 0;
    int agg_fn[11];
    int agg_arg[11];
    int nagg = 0;
    int item_agg[11];
    int item_ref[11];
    int nsel = 0;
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
            if (!tok_is_ident(lx))
            {
                fprintf(stderr, "SQL 错误：SELECT 后需要 *、列名或聚合函数\n");
                return 1;
            }
            agg_func_t af = agg_keyword(lx->text);
            if (af != AGG_NONE)
            {
                /* COUNT(*) / COUNT(col) / SUM|AVG|MIN|MAX(col) */
                lex_next(lx); /* 函数名 */
                if (lx->kind != T_LPAREN)
                {
                    fprintf(stderr, "SQL 错误：聚合函数 %s 后需要 (\n",
                            af == AGG_COUNT ? "COUNT" : "聚合");
                    return 1;
                }
                lex_next(lx); /* ( */
                int col = -1;
                if (af == AGG_COUNT && lx->kind == T_STAR)
                {
                    lex_next(lx);
                }
                else
                {
                    if (!tok_is_ident(lx))
                    {
                        fprintf(stderr, "SQL 错误：%s 需要列参数（COUNT 可用 *）\n",
                                af == AGG_COUNT ? "COUNT" : "该聚合函数");
                        return 1;
                    }
                    col = stmt_col_index(lx->text);
                    if (col < 0)
                    {
                        fprintf(stderr, "SQL 错误：未知列 %s\n", lx->text);
                        return 1;
                    }
                    if ((af == AGG_SUM || af == AGG_AVG) && !stmt_col_is_int(col))
                    {
                        fprintf(stderr, "SQL 错误：SUM/AVG 只支持数值列\n");
                        return 1;
                    }
                    lex_next(lx);
                }
                if (lx->kind != T_RPAREN)
                {
                    fprintf(stderr, "SQL 错误：聚合函数缺少 )\n");
                    return 1;
                }
                lex_next(lx); /* ) */
                if (nagg < 11)
                {
                    agg_fn[nagg] = (int)af;
                    agg_arg[nagg] = col;
                    if (nsel < 11)
                    {
                        item_agg[nsel] = 1;
                        item_ref[nsel] = nagg;
                        nsel++;
                    }
                    nagg++;
                }
                list_has_agg = 1;
            }
            else
            {
                int idx = stmt_col_index(lx->text);
                if (idx < 0)
                {
                    fprintf(stderr, "SQL 错误：未知列 %s\n", lx->text);
                    return 1;
                }
                int dup = 0;
                for (int i = 0; i < nproj; i++)
                {
                    if (proj[i] == idx)
                    {
                        dup = 1;
                        break;
                    }
                }
                if (!dup && nproj < 11)
                {
                    proj[nproj++] = idx;
                }
                if (nsel < 11)
                {
                    item_agg[nsel] = 0;
                    item_ref[nsel] = idx;
                    nsel++;
                }
                lex_next(lx);
                list_has_col = 1;
            }
            if (lx->kind != T_COMMA)
            {
                break;
            }
            lex_next(lx);
        }
        if (nproj == 0 && nagg == 0)
        {
            fprintf(stderr, "SQL 错误：SELECT 后需要 *、列名或聚合函数\n");
            return 1;
        }
        /* 聚合与普通列混用是否合法，要等解析到 GROUP BY 后才能判定 */
    }
    if (!tok_is_kw(lx, "from"))
    {
        fprintf(stderr, "SQL 错误：SELECT 后需要 FROM\n");
        return 1;
    }
    lex_next(lx);
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：FROM 后需要表名\n");
        return 1;
    }
    char tbl_name[32];
    snprintf(tbl_name, sizeof(tbl_name), "%.31s", lx->text);
    lex_next(lx);
    int limit = 0;
    int rc = 0;
    if (lx->kind == T_EOF || lx->kind == T_SEMI)
    {
        rc = stmt_parse_query_all(out);
        goto tail;
    }
    if (tok_is_ident(lx) && (kw_is(lx->text, "limit") || kw_is(lx->text, "order") ||
                                kw_is(lx->text, "group") || kw_is(lx->text, "having")))
    {
        rc = stmt_parse_query_all(out);
        goto tail;
    }
    if (!tok_is_kw(lx, "where"))
    {
        fprintf(stderr, "SQL 错误：需要 WHERE id ... [LIMIT n]\n");
        return 1;
    }
    lex_next(lx);
    if (!tok_is_kw(lx, "id"))
    {
        /* 非 id 列：走扫描过滤（BETWEEN 不支持） */
        int fidx = (tok_is_ident(lx)) ? stmt_col_index(lx->text) : -1;
        if (fidx < 0)
        {
            fprintf(stderr, "SQL 错误：WHERE 未知列 %s\n", lx->text);
            return 1;
        }
        lex_next(lx);
        filter_op_t fop;
        if (lx->kind == T_EQ)
            fop = FILT_EQ;
        else if (lx->kind == T_GE)
            fop = FILT_GE;
        else if (lx->kind == T_GT)
            fop = FILT_GT;
        else if (lx->kind == T_LE)
            fop = FILT_LE;
        else if (lx->kind == T_LT)
            fop = FILT_LT;
        else if (tok_is_kw(lx, "like"))
            fop = FILT_LIKE;
        else
        {
            fprintf(stderr, "SQL 错误：非 id 列只支持 = / >= / > / <= / < / LIKE\n");
            return 1;
        }
        lex_next(lx);
        if (fop == FILT_LIKE && stmt_col_is_int(fidx))
        {
            fprintf(stderr, "SQL 错误：LIKE 只支持文本列\n");
            return 1;
        }
        rc = stmt_parse_query_all(out);
        if (rc != 0)
        {
            return rc;
        }
        out->has_where = 1;
        out->is_filter = 1;
        out->filter_col = fidx;
        out->filter_op = fop;
        if (stmt_col_is_int(fidx))
        {
            int64_t v = 0;
            if (parse_num_val(lx, &v) != 0)
            {
                return 1;
            }
            out->filter_int = v;
        }
        else
        {
            if (lx->kind != T_NUM && lx->kind != T_STR && !tok_is_ident(lx))
            {
                fprintf(stderr, "SQL 错误：WHERE 需要值\n");
                return 1;
            }
            snprintf(out->filter_str, sizeof(out->filter_str), "%.255s", lx->text);
            lex_next(lx);
        }
        goto tail;
    }
    lex_next(lx);
    if (lx->kind == T_EQ)
    {
        lex_next(lx);
        int64_t v = 0;
        if (parse_num_val(lx, &v) != 0)
        {
            return 1;
        }
        char idbuf[32];
        snprintf(idbuf, sizeof(idbuf), "%lld", (long long)v);
        rc = stmt_parse_query(idbuf, out);
        goto tail;
    }
    if (tok_is_kw(lx, "between"))
    {
        lex_next(lx);
        int64_t lo = 0, hi = 0;
        if (parse_num_val(lx, &lo) != 0)
        {
            return 1;
        }
        if (!tok_is_kw(lx, "and"))
        {
            fprintf(stderr, "SQL 错误：BETWEEN 需要 AND\n");
            return 1;
        }
        lex_next(lx);
        if (parse_num_val(lx, &hi) != 0)
        {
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
    fprintf(stderr, "SQL 错误：WHERE 只支持 id = N / BETWEEN / >= / > / <= / <\n");
    return 1;

tail:
    if (rc != 0)
    {
        return rc;
    }
    snprintf(out->table, sizeof(out->table), "%s", tbl_name);
    if (tok_is_ident(lx) && (kw_is(lx->text, "and") || kw_is(lx->text, "or")) &&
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
            fprintf(stderr, "SQL 错误：GROUP BY 时 SELECT 列表须为分组列或聚合，不能用 *\n");
            return 1;
        }
        for (int i = 0; i < nsel; i++)
        {
            if (!item_agg[i] && item_ref[i] != out->group_col)
            {
                fprintf(stderr, "SQL 错误：列必须出现在 GROUP BY 中或被聚合（教学版仅支持按分组列取普通列）\n");
                return 1;
            }
        }
        if (out->has_order && !out->order_is_agg && out->order_col != out->group_col)
        {
            fprintf(stderr, "SQL 错误：分组查询只支持按 GROUP BY 列或 SELECT 中的聚合排序\n");
            return 1;
        }
    }
    else if (list_has_agg && list_has_col)
    {
        fprintf(stderr, "SQL 错误：聚合与普通列混用必须配合 GROUP BY\n");
        return 1;
    }
    else if (nagg > 0 && out->has_order)
    {
        fprintf(stderr, "SQL 错误：无 GROUP BY 的聚合只输出一行，不支持 ORDER BY\n");
        return 1;
    }
    if (out->order_is_agg)
    {
        if (!out->has_group)
        {
            fprintf(stderr, "SQL 错误：聚合排序需要配合 GROUP BY\n");
            return 1;
        }
        int found = 0;
        for (int i = 0; i < nagg; i++)
        {
            if (agg_fn[i] == out->order_agg_func && agg_arg[i] == out->order_agg_col)
            {
                found = 1;
                break;
            }
        }
        if (!found)
        {
            fprintf(stderr, "SQL 错误：ORDER BY 的聚合表达式需要出现在 SELECT 列表中\n");
            return 1;
        }
    }
    if (distinct && (nagg > 0 || out->has_group))
    {
        fprintf(stderr, "SQL 错误：DISTINCT 不能与聚合/GROUP BY 一起使用（分组本身已去重）\n");
        return 1;
    }
    if (parse_limit_tail(lx, &limit) != 0)
    {
        return 1;
    }
    out->limit = limit;
    out->distinct = distinct;
    if (nproj > 0)
    {
        memcpy(out->proj, proj, sizeof(int) * (size_t)nproj);
        out->nproj = nproj;
    }
    if (nagg > 0)
    {
        out->nagg = nagg;
        memcpy(out->agg_func, agg_fn, sizeof(int) * (size_t)nagg);
        memcpy(out->agg_col, agg_arg, sizeof(int) * (size_t)nagg);
    }
    if (nagg > 0 || out->has_group)
    {
        out->is_aggregate = 1;
        out->nsel = nsel;
        memcpy(out->sel_is_agg, item_agg, sizeof(int) * (size_t)nsel);
        memcpy(out->sel_ref, item_ref, sizeof(int) * (size_t)nsel);
    }
    return 0;
}

static int parse_delete(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    /* DELETE FROM <表> WHERE id = N */
    lex_next(lx);
    if (!tok_is_kw(lx, "from"))
    {
        fprintf(stderr, "SQL 错误：DELETE 后需要 FROM\n");
        return 1;
    }
    lex_next(lx);
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：FROM 后需要表名\n");
        return 1;
    }
    char tbl_name[32];
    snprintf(tbl_name, sizeof(tbl_name), "%.31s", lx->text);
    lex_next(lx);
    char idbuf[64];
    if (parse_where_id(lx, idbuf, sizeof(idbuf)) != 0)
    {
        return 1;
    }
    if (stmt_parse_delete(idbuf, out) != 0)
    {
        return 1;
    }
    snprintf(out->table, sizeof(out->table), "%s", tbl_name);
    return 0;
}

static char *upd_dup_text(stmt_t *out, const char *s)
{
    char *p = stmt_arena_strdup(out, s != NULL ? s : "");
    if (p == NULL)
    {
        fprintf(stderr, "SQL 错误：内存不足\n");
    }
    return p;
}

/* Phase 6：SET 右侧表达式（常量 / NULL / NOW() / REPLACE(col, from, to)） */
static int parse_upd_expr(sql_parser_t *parser, upd_expr_t *e)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;
    memset(e, 0, sizeof(*e));
    e->col = -1;

    if (lx->kind == T_NUM || lx->kind == T_STR)
    {
        e->kind = UEXPR_CONST;
        e->val = upd_dup_text(out, lx->text);
        if (e->val == NULL)
        {
            return 1;
        }
        lex_next(lx);
        return 0;
    }
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：SET 需要值\n");
        return 1;
    }
    if (tok_is_kw(lx, "null"))
    {
        e->kind = UEXPR_NULL;
        e->is_null = 1;
        lex_next(lx);
        return 0;
    }
    if (tok_is_kw(lx, "now") || tok_is_kw(lx, "current_timestamp"))
    {
        e->kind = UEXPR_CONST;
        e->val_now = 1;
        lex_next(lx);
        if (lx->kind == T_LPAREN)
        {
            lex_next(lx);
            if (lx->kind == T_NUM)
            {
                lex_next(lx);
            }
            if (lx->kind != T_RPAREN)
            {
                fprintf(stderr, "SQL 错误：NOW() 括号不完整\n");
                return 1;
            }
            lex_next(lx);
        }
        return 0;
    }
    if (tok_is_kw(lx, "replace"))
    {
        e->kind = UEXPR_REPLACE;
        lex_next(lx);
        if (lx->kind != T_LPAREN)
        {
            fprintf(stderr, "SQL 错误：REPLACE 后需要 (\n");
            return 1;
        }
        lex_next(lx);
        if (!tok_is_ident(lx))
        {
            fprintf(stderr, "SQL 错误：REPLACE 第一个参数需要列名\n");
            return 1;
        }
        snprintf(e->src_col, sizeof(e->src_col), "%.31s", lx->text);
        lex_next(lx);
        if (lx->kind != T_COMMA)
        {
            fprintf(stderr, "SQL 错误：REPLACE 参数之间需要逗号\n");
            return 1;
        }
        lex_next(lx);
        if (lx->kind != T_STR && lx->kind != T_NUM && !tok_is_ident(lx))
        {
            fprintf(stderr, "SQL 错误：REPLACE 第二个参数需要字符串\n");
            return 1;
        }
        e->s1 = upd_dup_text(out, lx->text);
        if (e->s1 == NULL)
        {
            return 1;
        }
        lex_next(lx);
        if (lx->kind != T_COMMA)
        {
            fprintf(stderr, "SQL 错误：REPLACE 参数之间需要逗号\n");
            return 1;
        }
        lex_next(lx);
        if (lx->kind != T_STR && lx->kind != T_NUM && !tok_is_ident(lx))
        {
            fprintf(stderr, "SQL 错误：REPLACE 第三个参数需要字符串\n");
            return 1;
        }
        e->s2 = upd_dup_text(out, lx->text);
        if (e->s2 == NULL)
        {
            return 1;
        }
        lex_next(lx);
        if (lx->kind != T_RPAREN)
        {
            fprintf(stderr, "SQL 错误：REPLACE 缺少右括号\n");
            return 1;
        }
        lex_next(lx);
        return 0;
    }
    /* 兼容旧写法：裸标识符按字符串常量处理 */
    e->kind = UEXPR_CONST;
    e->val = upd_dup_text(out, lx->text);
    if (e->val == NULL)
    {
        return 1;
    }
    lex_next(lx);
    return 0;
}

/* Phase 6：WHERE 谓词 col op literal */
static int parse_upd_pred(sql_parser_t *parser, upd_pred_t *p)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;
    memset(p, 0, sizeof(*p));
    p->col = -1;

    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：WHERE 后需要列名\n");
        return 1;
    }
    snprintf(p->col_name, sizeof(p->col_name), "%.31s", lx->text);
    lex_next(lx);
    if (lx->kind == T_EQ)
    {
        p->op = FILT_EQ;
    }
    else if (lx->kind == T_NE)
    {
        p->op = FILT_NE;
    }
    else if (lx->kind == T_GT)
    {
        p->op = FILT_GT;
    }
    else if (lx->kind == T_GE)
    {
        p->op = FILT_GE;
    }
    else if (lx->kind == T_LT)
    {
        p->op = FILT_LT;
    }
    else if (lx->kind == T_LE)
    {
        p->op = FILT_LE;
    }
    else
    {
        fprintf(stderr, "SQL 错误：WHERE 需要比较符（= != <> < <= > >=）\n");
        return 1;
    }
    lex_next(lx);
    if (tok_is_kw(lx, "null"))
    {
        p->is_null = 1;
        lex_next(lx);
        return 0;
    }
    if (lx->kind == T_NUM)
    {
        p->is_num = 1;
        p->sval = upd_dup_text(out, lx->text);
        if (p->sval == NULL)
        {
            return 1;
        }
        char *end = NULL;
        errno = 0;
        long long v = strtoll(lx->text, &end, 10);
        if (end != lx->text && errno != ERANGE)
        {
            p->ival = (int64_t)v;
        }
        lex_next(lx);
        return 0;
    }
    if (lx->kind == T_STR || tok_is_ident(lx))
    {
        p->is_num = 0;
        p->sval = upd_dup_text(out, lx->text);
        if (p->sval == NULL)
        {
            return 1;
        }
        lex_next(lx);
        return 0;
    }
    fprintf(stderr, "SQL 错误：WHERE 需要比较值\n");
    return 1;
}

static int parse_update(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    /* Phase 6 通用语法：
     * UPDATE [table] SET col = expr [, col = expr ...] [WHERE pred [AND pred ...]] */
    lex_next(lx);
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：UPDATE 后需要表名\n");
        return 1;
    }
    char tbl_name[32];
    snprintf(tbl_name, sizeof(tbl_name), "%.31s", lx->text);
    lex_next(lx);
    if (!tok_is_kw(lx, "set"))
    {
        fprintf(stderr, "SQL 错误：UPDATE 后需要 SET\n");
        return 1;
    }
    lex_next(lx);

    out->type = STMT_UPDATE;
    out->nupd_set = 0;
    out->nupd_where = 0;
    for (;;)
    {
        if (!tok_is_ident(lx))
        {
            fprintf(stderr, "SQL 错误：SET 后需要列名\n");
            return 1;
        }
        if (out->nupd_set >= UPD_MAX_ASSIGN)
        {
            fprintf(stderr, "SQL 错误：SET 赋值项过多（最多 %d 项）\n", UPD_MAX_ASSIGN);
            return 1;
        }
        int ai = out->nupd_set;
        snprintf(out->upd_set_col[ai], sizeof(out->upd_set_col[ai]), "%.31s", lx->text);
        lex_next(lx);
        if (lx->kind != T_EQ)
        {
            fprintf(stderr, "SQL 错误：SET 后需要 =\n");
            return 1;
        }
        lex_next(lx);
        if (parse_upd_expr(parser, &out->upd_set[ai]) != 0)
        {
            return 1;
        }
        out->nupd_set++;
        if (lx->kind == T_COMMA)
        {
            lex_next(lx);
            continue;
        }
        break;
    }

    if (tok_is_kw(lx, "where"))
    {
        lex_next(lx);
        for (;;)
        {
            if (out->nupd_where >= UPD_MAX_WHERE)
            {
                fprintf(stderr, "SQL 错误：WHERE 条件过多（最多 %d 项）\n", UPD_MAX_WHERE);
                return 1;
            }
            int wi = out->nupd_where;
            if (parse_upd_pred(parser, &out->upd_where[wi]) != 0)
            {
                return 1;
            }
            out->nupd_where++;
            if (tok_is_kw(lx, "and"))
            {
                lex_next(lx);
                continue;
            }
            if (tok_is_kw(lx, "or"))
            {
                fprintf(stderr, "SQL 错误：UPDATE WHERE 目前只支持 AND 连接\n");
                return 1;
            }
            break;
        }
    }
    snprintf(out->table, sizeof(out->table), "%s", tbl_name);
    return 0;
}

/* Phase 7：通用表（schema 表）SELECT 解析
 * 语法：SELECT * | 列清单/聚合清单 FROM 表 [WHERE pred [AND pred ...]]
 *       [ORDER BY col [ASC|DESC]] [LIMIT n]
 * 列名保持文本，执行期按 schema 解析；谓词复用 upd_pred_t。 */
static int parse_select_generic(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    out->q_generic = 1;
    out->q_star = 0;
    out->q_nsel = 0;
    out->q_nwhere = 0;
    out->q_has_order = 0;
    out->q_order_col[0] = '\0';
    out->q_order_desc = 0;
    out->q_limit = 0;

    lex_next(lx);
    if (tok_is_kw(lx, "distinct"))
    {
        fprintf(stderr, "SQL 错误：通用表查询暂不支持 DISTINCT\n");
        return 1;
    }
    if (lx->kind == T_STAR)
    {
        out->q_star = 1;
        lex_next(lx);
    }
    else
    {
        for (;;)
        {
            if (out->q_nsel >= Q_MAX_SEL)
            {
                fprintf(stderr, "SQL 错误：SELECT 列数过多（最多 %d 项）\n", Q_MAX_SEL);
                return 1;
            }
            q_sel_t *item = &out->q_sel[out->q_nsel];
            memset(item, 0, sizeof(*item));
            agg_func_t af = (lx->kind == T_IDENT) ? agg_keyword(lx->text) : AGG_NONE;
            if (af != AGG_NONE)
            {
                item->is_agg = 1;
                item->func = af;
                lex_next(lx);
                if (lx->kind != T_LPAREN)
                {
                    fprintf(stderr, "SQL 错误：聚合函数后需要 (\n");
                    return 1;
                }
                lex_next(lx);
                if (af == AGG_COUNT && lx->kind == T_STAR)
                {
                    item->name[0] = '\0';
                    lex_next(lx);
                }
                else if (tok_is_ident(lx))
                {
                    snprintf(item->name, sizeof(item->name), "%.31s", lx->text);
                    lex_next(lx);
                }
                else
                {
                    fprintf(stderr, "SQL 错误：聚合函数需要列名或 *\n");
                    return 1;
                }
                if (lx->kind != T_RPAREN)
                {
                    fprintf(stderr, "SQL 错误：聚合函数缺少 )\n");
                    return 1;
                }
                lex_next(lx);
            }
            else if (tok_is_ident(lx))
            {
                item->is_agg = 0;
                snprintf(item->name, sizeof(item->name), "%.31s", lx->text);
                lex_next(lx);
            }
            else
            {
                fprintf(stderr, "SQL 错误：SELECT 列表需要列名、聚合或 *\n");
                return 1;
            }
            if (tok_is_kw(lx, "as"))
            {
                lex_next(lx);
                if (!tok_is_ident(lx))
                {
                    fprintf(stderr, "SQL 错误：AS 后需要别名\n");
                    return 1;
                }
                lex_next(lx);
            }
            out->q_nsel++;
            if (lx->kind == T_COMMA)
            {
                lex_next(lx);
                continue;
            }
            break;
        }
    }

    if (!tok_is_kw(lx, "from"))
    {
        fprintf(stderr, "SQL 错误：SELECT 后需要 FROM\n");
        return 1;
    }
    lex_next(lx);
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：FROM 后需要表名\n");
        return 1;
    }
    snprintf(out->table, sizeof(out->table), "%.31s", lx->text);
    lex_next(lx);
    if (tok_is_kw(lx, "as"))
    {
        lex_next(lx);
        if (!tok_is_ident(lx))
        {
            fprintf(stderr, "SQL 错误：AS 后需要别名\n");
            return 1;
        }
        lex_next(lx);
    }

    if (tok_is_kw(lx, "where"))
    {
        lex_next(lx);
        for (;;)
        {
            if (out->q_nwhere >= UPD_MAX_WHERE)
            {
                fprintf(stderr, "SQL 错误：WHERE 条件过多（最多 %d 个）\n", UPD_MAX_WHERE);
                return 1;
            }
            if (parse_upd_pred(parser, &out->q_where[out->q_nwhere]) != 0)
            {
                return 1;
            }
            out->q_nwhere++;
            if (tok_is_kw(lx, "and"))
            {
                lex_next(lx);
                continue;
            }
            if (tok_is_kw(lx, "or"))
            {
                fprintf(stderr, "SQL 错误：通用表查询 WHERE 仅支持 AND\n");
                return 1;
            }
            break;
        }
    }
    if (tok_is_kw(lx, "group") || tok_is_kw(lx, "having"))
    {
        fprintf(stderr, "SQL 错误：通用表查询暂不支持 GROUP BY / HAVING\n");
        return 1;
    }
    if (tok_is_kw(lx, "order"))
    {
        lex_next(lx);
        if (!tok_is_kw(lx, "by"))
        {
            fprintf(stderr, "SQL 错误：ORDER 后需要 BY\n");
            return 1;
        }
        lex_next(lx);
        if (!tok_is_ident(lx))
        {
            fprintf(stderr, "SQL 错误：ORDER BY 后需要列名\n");
            return 1;
        }
        snprintf(out->q_order_col, sizeof(out->q_order_col), "%.31s", lx->text);
        out->q_has_order = 1;
        lex_next(lx);
        if (tok_is_kw(lx, "desc"))
        {
            out->q_order_desc = 1;
            lex_next(lx);
        }
        else if (tok_is_kw(lx, "asc"))
        {
            lex_next(lx);
        }
    }
    if (tok_is_kw(lx, "limit"))
    {
        lex_next(lx);
        if (lx->kind != T_NUM)
        {
            fprintf(stderr, "SQL 错误：LIMIT 后需要非负整数\n");
            return 1;
        }
        char *end = NULL;
        errno = 0;
        long v = strtol(lx->text, &end, 10);
        if (end == lx->text || errno == ERANGE || v < 0)
        {
            fprintf(stderr, "SQL 错误：LIMIT 数值非法\n");
            return 1;
        }
        if (v > 1000000L)
        {
            v = 1000000L;
        }
        out->q_limit = (int)v;
        lex_next(lx);
    }
    if (lx->kind != T_SEMI && lx->kind != T_EOF)
    {
        fprintf(stderr, "SQL 错误：通用表查询存在无法识别的尾部内容\n");
        return 1;
    }
    return 0;
}

static int parse_show(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    /* SHOW DATABASES | SHOW TABLES */
    lex_next(lx);
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：SHOW 后需要 DATABASES 或 TABLES\n");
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
    fprintf(stderr, "SQL 错误：SHOW 只支持 DATABASES / TABLES\n");
    return 1;
}

/* ---------- INSERT 动态值 arena（Phase 5） ---------- */
typedef struct stmt_arena_blk
{
    struct stmt_arena_blk *next;
    size_t used;
    size_t cap;
    char data[];
} stmt_arena_blk_t;

static void *stmt_arena_alloc(stmt_t *st, size_t n)
{
    if (st == NULL || n == 0)
    {
        return NULL;
    }
    n = (n + 7u) & ~(size_t)7u; /* 8 字节对齐 */
    stmt_arena_blk_t *blk = (stmt_arena_blk_t *)st->arena;
    if (blk == NULL || blk->cap - blk->used < n)
    {
        size_t cap = n + 256u;
        stmt_arena_blk_t *nb = (stmt_arena_blk_t *)malloc(sizeof(*nb) + cap);
        if (nb == NULL)
        {
            return NULL;
        }
        nb->next = blk;
        nb->used = 0;
        nb->cap = cap;
        st->arena = nb;
        blk = nb;
    }
    void *p = blk->data + blk->used;
    blk->used += n;
    return p;
}

static char *stmt_arena_strdup(stmt_t *st, const char *s)
{
    if (s == NULL)
    {
        return NULL;
    }
    size_t len = strlen(s);
    char *p = (char *)stmt_arena_alloc(st, len + 1);
    if (p == NULL)
    {
        return NULL;
    }
    memcpy(p, s, len + 1);
    return p;
}

void stmt_free(stmt_t *st)
{
    if (st == NULL)
    {
        return;
    }
    stmt_arena_blk_t *blk = (stmt_arena_blk_t *)st->arena;
    while (blk != NULL)
    {
        stmt_arena_blk_t *next = blk->next;
        free(blk);
        blk = next;
    }
    st->arena = NULL;
    memset(st->ins_vals, 0, sizeof(st->ins_vals));
    st->ins_null = 0;
    st->ins_now = 0;
    st->nins = 0;
    st->has_col_list = 0;
    st->nins_cols = 0;
    st->ins_cols[0][0] = '\0';
    st->nupd_set = 0;
    st->nupd_where = 0;
    memset(st->upd_set, 0, sizeof(st->upd_set));
    memset(st->upd_where, 0, sizeof(st->upd_where));
    memset(st->upd_set_col, 0, sizeof(st->upd_set_col));
    st->q_generic = 0;
    st->q_star = 0;
    st->q_nsel = 0;
    st->q_nwhere = 0;
    st->q_has_order = 0;
    st->q_order_desc = 0;
    st->q_limit = 0;
    st->q_order_col[0] = '\0';
    memset(st->q_sel, 0, sizeof(st->q_sel));
    memset(st->q_where, 0, sizeof(st->q_where));
}

static int parse_insert(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    /* INSERT INTO table [(col1, col2, ...)] VALUES (expr1, expr2, ...) */
    lex_next(lx);
    if (!tok_is_kw(lx, "into"))
    {
        fprintf(stderr, "SQL 错误：INSERT 后需要 INTO\n");
        return 1;
    }
    lex_next(lx);
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：INTO 后需要表名\n");
        return 1;
    }
    char tbl_name[32];
    snprintf(tbl_name, sizeof(tbl_name), "%.31s", lx->text);
    lex_next(lx);

    int has_col_list = 0;
    char cols[GEN_MAX_COLS][GEN_NAME_LEN];
    memset(cols, 0, sizeof(cols));
    int ncols_list = 0;
    if (lx->kind == T_LPAREN)
    {
        has_col_list = 1;
        lex_next(lx);
        for (;;)
        {
            if (!tok_is_ident(lx))
            {
                fprintf(stderr, "SQL 错误：INSERT 列清单需要列名\n");
                return 1;
            }
            if (ncols_list >= GEN_MAX_COLS)
            {
                fprintf(stderr, "SQL 错误：INSERT 列清单最多 %d 列\n", GEN_MAX_COLS);
                return 1;
            }
            if (lx->overflow)
            {
                fprintf(stderr, "SQL 错误：INSERT 列名过长\n");
                return 1;
            }
            snprintf(cols[ncols_list], sizeof(cols[ncols_list]), "%.31s", lx->text);
            for (int j = 0; j < ncols_list; j++)
            {
                if (kw_is(cols[j], cols[ncols_list]))
                {
                    fprintf(stderr, "SQL 错误：INSERT 列清单中列重复: %s\n", cols[ncols_list]);
                    return 1;
                }
            }
            ncols_list++;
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
            fprintf(stderr, "SQL 错误：INSERT 列清单列之间需要逗号\n");
            return 1;
        }
        if (ncols_list == 0)
        {
            fprintf(stderr, "SQL 错误：INSERT 列清单不能为空\n");
            return 1;
        }
    }

    if (!tok_is_kw(lx, "values"))
    {
        fprintf(stderr, "SQL 错误：需要 VALUES (...)\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_LPAREN)
    {
        fprintf(stderr, "SQL 错误：VALUES 后需要 (\n");
        return 1;
    }
    lex_next(lx);

    /* 不再在解析期限定 11 列，按任意列数原样收集动态值；
     * NULL 记 ins_null 位图，NOW()/CURRENT_TIMESTAMP 记 ins_now 位图；
     * 真正的列映射、列数/类型校验由执行器按目标表 schema 完成。 */
    int n = 0;
    uint32_t null_mask = 0;
    uint32_t now_mask = 0;
    for (;;)
    {
        if (n >= GEN_MAX_COLS)
        {
            fprintf(stderr, "SQL 错误：VALUES 最多 %d 列\n", GEN_MAX_COLS);
            return 1;
        }
        out->ins_vals[n] = NULL;
        if (lx->kind == T_NUM || lx->kind == T_STR || tok_is_ident(lx))
        {
            if (tok_is_kw(lx, "null"))
            {
                null_mask |= (uint32_t)(1u << n);
                lex_next(lx);
            }
            else if (tok_is_kw(lx, "now") || tok_is_kw(lx, "current_timestamp"))
            {
                lex_next(lx);
                if (lx->kind == T_LPAREN)
                {
                    lex_next(lx);
                    if (lx->kind == T_NUM)
                    {
                        lex_next(lx);
                    }
                    if (lx->kind != T_RPAREN)
                    {
                        fprintf(stderr, "SQL 错误：NOW()/CURRENT_TIMESTAMP 括号内只允许可选精度\n");
                        return 1;
                    }
                    lex_next(lx);
                }
                now_mask |= (uint32_t)(1u << n);
            }
            else
            {
                if (lx->overflow)
                {
                    fprintf(stderr, "SQL 错误：VALUES 第 %d 列值超过 64KB 上限\n", n + 1);
                    return 1;
                }
                char *dup = stmt_arena_strdup(out, lx->text);
                if (dup == NULL)
                {
                    fprintf(stderr, "SQL 错误：内存不足（INSERT 值）\n");
                    return 1;
                }
                out->ins_vals[n] = dup;
                lex_next(lx);
            }
        }
        else
        {
            fprintf(stderr, "SQL 错误：VALUES 第 %d 列缺失或不是常量值\n", n + 1);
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
        fprintf(stderr, "SQL 错误：VALUES 列之间需要逗号\n");
        return 1;
    }
    out->type = STMT_INSERT;
    out->has_col_list = has_col_list;
    out->nins_cols = ncols_list;
    if (has_col_list)
    {
        for (int i = 0; i < ncols_list; i++)
        {
            snprintf(out->ins_cols[i], sizeof(out->ins_cols[i]), "%s", cols[i]);
        }
    }
    out->nins = n;
    out->ins_null = null_mask;
    out->ins_now = now_mask;
    snprintf(out->table, sizeof(out->table), "%s", tbl_name);
    return 0;
}

/* ---------- CREATE TABLE DDL 辅助 ---------- */

static int ddl_ci_eq(const char *a, const char *b)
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

static int ddl_ci_ends_with(const char *s, const char *suffix)
{
    size_t ls = strlen(s);
    size_t lf = strlen(suffix);
    if (ls < lf)
    {
        return 0;
    }
    return ddl_ci_eq(s + (ls - lf), suffix);
}

static uint8_t ddl_charset_code(const char *name)
{
    if (ddl_ci_eq(name, "utf8") || ddl_ci_eq(name, "utf8mb3"))
    {
        return 1;
    }
    if (ddl_ci_eq(name, "utf8mb4"))
    {
        return 2;
    }
    return 0;
}

static uint8_t ddl_collate_code(const char *name)
{
    if (ddl_ci_ends_with(name, "_bin") || ddl_ci_eq(name, "binary"))
    {
        return 1;
    }
    if (ddl_ci_ends_with(name, "_ci"))
    {
        return 2;
    }
    return 0;
}

static int ddl_find_col(const stmt_t *out, const char *name)
{
    for (int i = 0; i < out->ncoldefs; i++)
    {
        if (ddl_ci_eq(out->coldefs[i].name, name))
        {
            return i;
        }
    }
    return -1;
}

static int ddl_push_key(stmt_t *out, const gkey_def_t *k)
{
    if (out->nkeys >= GEN_MAX_KEYS)
    {
        fprintf(stderr, "SQL 错误：索引数量不能超过 %d\n", GEN_MAX_KEYS);
        return 1;
    }
    out->keys[out->nkeys++] = *k;
    return 0;
}

static int ddl_add_single_key(stmt_t *out, uint8_t kind, const char *name, int col_index)
{
    gkey_def_t k;
    memset(&k, 0, sizeof(k));
    snprintf(k.name, sizeof(k.name), "%.31s", name);
    k.kind = kind;
    k.ncols = 1;
    k.cols[0] = (uint8_t)col_index;
    return ddl_push_key(out, &k);
}

/* 跳过可选的 CURRENT_TIMESTAMP[(n)] / NOW[(n)] 精度参数 */
static int ddl_skip_optional_paren_num(lexer_t *lx)
{
    if (lx->kind != T_LPAREN)
    {
        return 0;
    }
    lex_next(lx);
    int64_t v = 0;
    if (parse_num_val(lx, &v) != 0)
    {
        return 1;
    }
    if (lx->kind != T_RPAREN)
    {
        fprintf(stderr, "SQL 错误：时间精度缺少 )\n");
        return 1;
    }
    lex_next(lx);
    return 0;
}

/* 跳过一对平衡括号（当前 token 必须是 (） */
static int ddl_skip_paren_group(lexer_t *lx)
{
    if (lx->kind != T_LPAREN)
    {
        fprintf(stderr, "SQL 错误：缺少 (\n");
        return 1;
    }
    int depth = 0;
    for (;;)
    {
        if (lx->kind == T_EOF || lx->kind == T_SEMI)
        {
            fprintf(stderr, "SQL 错误：括号不匹配\n");
            return 1;
        }
        if (lx->kind == T_LPAREN)
        {
            depth++;
        }
        else if (lx->kind == T_RPAREN)
        {
            depth--;
        }
        lex_next(lx);
        if (depth == 0)
        {
            return 0;
        }
    }
}

static int ddl_parse_optional_using(lexer_t *lx)
{
    if (!tok_is_kw(lx, "using"))
    {
        return 0;
    }
    lex_next(lx);
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：USING 后需要索引方法（BTREE/HASH）\n");
        return 1;
    }
    lex_next(lx);
    return 0;
}

/* 解析键列清单 (col1, col2, ...) 以及可选 USING BTREE；列名解析为 schema 下标 */
static int ddl_parse_key_cols(lexer_t *lx, const stmt_t *out, gkey_def_t *k)
{
    if (lx->kind != T_LPAREN)
    {
        fprintf(stderr, "SQL 错误：键定义缺少 (列清单)\n");
        return 1;
    }
    lex_next(lx);
    k->ncols = 0;
    for (;;)
    {
        if (!tok_is_ident(lx))
        {
            fprintf(stderr, "SQL 错误：键列清单需要列名\n");
            return 1;
        }
        int idx = ddl_find_col(out, lx->text);
        if (idx < 0)
        {
            fprintf(stderr, "SQL 错误：键引用了不存在的列 %s\n", lx->text);
            return 1;
        }
        if (k->ncols >= GEN_KEY_MAX_COLS)
        {
            fprintf(stderr, "SQL 错误：键最多包含 %d 列\n", GEN_KEY_MAX_COLS);
            return 1;
        }
        k->cols[k->ncols++] = (uint8_t)idx;
        lex_next(lx);
        if (lx->kind == T_LPAREN)
        {
            /* 可选列前缀长度：KEY (name(191))，教学版解析后忽略 */
            lex_next(lx);
            int64_t dummy = 0;
            if (parse_num_val(lx, &dummy) != 0)
            {
                return 1;
            }
            if (lx->kind != T_RPAREN)
            {
                fprintf(stderr, "SQL 错误：键列前缀长度缺少 )\n");
                return 1;
            }
            lex_next(lx);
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
        fprintf(stderr, "SQL 错误：键列清单需要逗号或 )\n");
        return 1;
    }
    return ddl_parse_optional_using(lx);
}

static int ddl_parse_primary_key(lexer_t *lx, stmt_t *out)
{
    lex_next(lx); /* 吃掉 PRIMARY */
    if (!tok_is_kw(lx, "key"))
    {
        fprintf(stderr, "SQL 错误：PRIMARY 后需要 KEY\n");
        return 1;
    }
    lex_next(lx);
    if (ddl_parse_optional_using(lx) != 0)
    {
        return 1;
    }
    gkey_def_t k;
    memset(&k, 0, sizeof(k));
    k.kind = GKEY_PK;
    snprintf(k.name, sizeof(k.name), "PRIMARY");
    if (ddl_parse_key_cols(lx, out, &k) != 0)
    {
        return 1;
    }
    return ddl_push_key(out, &k);
}

/* 解析 UNIQUE [KEY|INDEX] [name] (...) / KEY|INDEX [name] (...) / FULLTEXT ... */
static int ddl_parse_named_index(lexer_t *lx, stmt_t *out, uint8_t kind, const char *cname,
                                 int may_have_keyword)
{
    lex_next(lx); /* 吃掉 UNIQUE/KEY/INDEX/FULLTEXT/SPATIAL */
    if (may_have_keyword && (tok_is_kw(lx, "key") || tok_is_kw(lx, "index")))
    {
        lex_next(lx);
    }
    char name[GEN_NAME_LEN];
    name[0] = '\0';
    if (tok_is_ident(lx) && !tok_is_kw(lx, "using"))
    {
        snprintf(name, sizeof(name), "%.31s", lx->text);
        lex_next(lx);
    }
    else if (cname != NULL && cname[0] != '\0')
    {
        snprintf(name, sizeof(name), "%.31s", cname);
    }
    if (ddl_parse_optional_using(lx) != 0)
    {
        return 1;
    }
    gkey_def_t k;
    memset(&k, 0, sizeof(k));
    k.kind = kind;
    if (name[0] == '\0')
    {
        snprintf(name, sizeof(name), "%s%d", kind == GKEY_UNIQUE ? "uk" : "idx", out->nkeys + 1);
    }
    snprintf(k.name, sizeof(k.name), "%.31s", name);
    if (ddl_parse_key_cols(lx, out, &k) != 0)
    {
        return 1;
    }
    return ddl_push_key(out, &k);
}

static int ddl_skip_fk_action(lexer_t *lx)
{
    /* ON DELETE/UPDATE <RESTRICT|CASCADE|SET NULL|NO ACTION> */
    if (tok_is_kw(lx, "set") || tok_is_kw(lx, "no"))
    {
        lex_next(lx);
        if (!tok_is_ident(lx))
        {
            fprintf(stderr, "SQL 错误：外键动作不完整\n");
            return 1;
        }
        lex_next(lx);
        return 0;
    }
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：外键动作不完整\n");
        return 1;
    }
    lex_next(lx);
    return 0;
}

static int ddl_parse_foreign_key(lexer_t *lx, stmt_t *out, const char *cname)
{
    if (tok_is_kw(lx, "foreign"))
    {
        lex_next(lx);
        if (!tok_is_kw(lx, "key"))
        {
            fprintf(stderr, "SQL 错误：FOREIGN 后需要 KEY\n");
            return 1;
        }
        lex_next(lx);
    }
    gkey_def_t k;
    memset(&k, 0, sizeof(k));
    k.kind = GKEY_FK;
    if (ddl_parse_key_cols(lx, out, &k) != 0)
    {
        return 1;
    }
    if (!tok_is_kw(lx, "references"))
    {
        fprintf(stderr, "SQL 错误：FOREIGN KEY 后需要 REFERENCES\n");
        return 1;
    }
    lex_next(lx);
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：REFERENCES 后需要表名\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind == T_LPAREN)
    {
        lex_next(lx);
        for (;;)
        {
            if (!tok_is_ident(lx))
            {
                fprintf(stderr, "SQL 错误：REFERENCES 列清单需要列名\n");
                return 1;
            }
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
            fprintf(stderr, "SQL 错误：REFERENCES 列清单需要逗号或 )\n");
            return 1;
        }
    }
    while (tok_is_kw(lx, "on"))
    {
        lex_next(lx);
        if (!tok_is_kw(lx, "delete") && !tok_is_kw(lx, "update"))
        {
            fprintf(stderr, "SQL 错误：ON 后需要 DELETE 或 UPDATE\n");
            return 1;
        }
        lex_next(lx);
        if (ddl_skip_fk_action(lx) != 0)
        {
            return 1;
        }
    }
    if (cname != NULL && cname[0] != '\0')
    {
        snprintf(k.name, sizeof(k.name), "%.31s", cname);
    }
    else
    {
        snprintf(k.name, sizeof(k.name), "fk%d", out->nkeys + 1);
    }
    return ddl_push_key(out, &k);
}

static int ddl_parse_table_constraint(lexer_t *lx, stmt_t *out)
{
    char cname[GEN_NAME_LEN];
    cname[0] = '\0';
    if (tok_is_kw(lx, "constraint"))
    {
        lex_next(lx);
        if (tok_is_ident(lx) && !tok_is_kw(lx, "primary") && !tok_is_kw(lx, "unique") &&
            !tok_is_kw(lx, "foreign") && !tok_is_kw(lx, "check"))
        {
            snprintf(cname, sizeof(cname), "%.31s", lx->text);
            lex_next(lx);
        }
        if (tok_is_kw(lx, "primary"))
        {
            return ddl_parse_primary_key(lx, out);
        }
        if (tok_is_kw(lx, "unique"))
        {
            return ddl_parse_named_index(lx, out, GKEY_UNIQUE, cname, 1);
        }
        if (tok_is_kw(lx, "foreign"))
        {
            return ddl_parse_foreign_key(lx, out, cname);
        }
        if (tok_is_kw(lx, "check"))
        {
            lex_next(lx);
            return ddl_skip_paren_group(lx);
        }
        fprintf(stderr, "SQL 错误：CONSTRAINT 后的约束类型不支持: %s\n", lx->text);
        return 1;
    }
    if (tok_is_kw(lx, "primary"))
    {
        return ddl_parse_primary_key(lx, out);
    }
    if (tok_is_kw(lx, "unique"))
    {
        return ddl_parse_named_index(lx, out, GKEY_UNIQUE, NULL, 1);
    }
    if (tok_is_kw(lx, "key") || tok_is_kw(lx, "index"))
    {
        return ddl_parse_named_index(lx, out, GKEY_INDEX, NULL, 0);
    }
    if (tok_is_kw(lx, "fulltext") || tok_is_kw(lx, "spatial"))
    {
        return ddl_parse_named_index(lx, out, GKEY_INDEX, NULL, 1);
    }
    if (tok_is_kw(lx, "foreign"))
    {
        return ddl_parse_foreign_key(lx, out, NULL);
    }
    if (tok_is_kw(lx, "check"))
    {
        lex_next(lx);
        return ddl_skip_paren_group(lx);
    }
    fprintf(stderr, "SQL 错误：表级约束不支持: %s\n", lx->text);
    return 1;
}

static int ddl_parse_default_value(lexer_t *lx, gcol_def_t *c)
{
    if (lx->kind == T_STR || lx->kind == T_NUM)
    {
        snprintf(c->dflt, sizeof(c->dflt), "%.31s", lx->text);
        c->dflt_len = (uint16_t)strlen(c->dflt);
        c->flags = (uint8_t)((c->flags | GCOL_F_HAS_DEFAULT) & (uint8_t)~GCOL_F_DEFAULT_NOW);
        lex_next(lx);
        return 0;
    }
    if (tok_is_kw(lx, "null"))
    {
        c->flags = (uint8_t)(c->flags & (uint8_t)~(GCOL_F_HAS_DEFAULT | GCOL_F_DEFAULT_NOW));
        c->dflt[0] = '\0';
        c->dflt_len = 0;
        lex_next(lx);
        return 0;
    }
    if (tok_is_kw(lx, "current_timestamp") || tok_is_kw(lx, "now"))
    {
        lex_next(lx);
        if (ddl_skip_optional_paren_num(lx) != 0)
        {
            return 1;
        }
        snprintf(c->dflt, sizeof(c->dflt), "CURRENT_TIMESTAMP");
        c->dflt_len = (uint16_t)strlen(c->dflt);
        c->flags = (uint8_t)(c->flags | GCOL_F_HAS_DEFAULT | GCOL_F_DEFAULT_NOW);
        return 0;
    }
    if (tok_is_kw(lx, "true") || tok_is_kw(lx, "false"))
    {
        snprintf(c->dflt, sizeof(c->dflt), "%s", tok_is_kw(lx, "true") ? "1" : "0");
        c->dflt_len = (uint16_t)strlen(c->dflt);
        c->flags = (uint8_t)((c->flags | GCOL_F_HAS_DEFAULT) & (uint8_t)~GCOL_F_DEFAULT_NOW);
        lex_next(lx);
        return 0;
    }
    fprintf(stderr, "SQL 错误：列 %s 的 DEFAULT 值非法: %s\n", c->name, lx->text);
    return 1;
}

static int ddl_parse_col_def(lexer_t *lx, stmt_t *out, gcol_def_t *c, int col_index)
{
    memset(c, 0, sizeof(*c));
    snprintf(c->name, sizeof(c->name), "%.31s", lx->text);
    lex_next(lx);
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：列 %s 缺少数据类型\n", c->name);
        return 1;
    }
    const char *tn = lx->text;
    if (kw_is(tn, "tinyint"))
    {
        c->type = GCOL_TINYINT;
    }
    else if (kw_is(tn, "smallint"))
    {
        c->type = GCOL_SMALLINT;
    }
    else if (kw_is(tn, "int") || kw_is(tn, "integer"))
    {
        c->type = GCOL_INT;
    }
    else if (kw_is(tn, "bigint"))
    {
        c->type = GCOL_BIGINT;
    }
    else if (kw_is(tn, "decimal") || kw_is(tn, "numeric"))
    {
        c->type = GCOL_DECIMAL;
    }
    else if (kw_is(tn, "varchar"))
    {
        c->type = GCOL_VARCHAR;
    }
    else if (kw_is(tn, "char"))
    {
        c->type = GCOL_CHAR;
    }
    else if (kw_is(tn, "text") || kw_is(tn, "tinytext") || kw_is(tn, "mediumtext") ||
             kw_is(tn, "longtext"))
    {
        c->type = GCOL_TEXT;
    }
    else if (kw_is(tn, "blob") || kw_is(tn, "tinyblob") || kw_is(tn, "mediumblob") ||
             kw_is(tn, "longblob"))
    {
        c->type = GCOL_BLOB;
    }
    else if (kw_is(tn, "date"))
    {
        c->type = GCOL_DATE;
    }
    else if (kw_is(tn, "time"))
    {
        c->type = GCOL_TIME;
    }
    else if (kw_is(tn, "datetime"))
    {
        c->type = GCOL_DATETIME;
    }
    else if (kw_is(tn, "timestamp"))
    {
        c->type = GCOL_TIMESTAMP;
    }
    else
    {
        fprintf(stderr, "SQL 错误：列 %s 的数据类型不支持: %s\n", c->name, tn);
        return 1;
    }
    lex_next(lx);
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
            fprintf(stderr, "SQL 错误：列 %s 的类型参数缺少 )\n", c->name);
            return 1;
        }
        lex_next(lx);
        if (a1 < 0 || a1 > 65535 || a2 < 0 || a2 > 65535)
        {
            fprintf(stderr, "SQL 错误：列 %s 的类型参数越界\n", c->name);
            return 1;
        }
        c->arg1 = (uint16_t)a1;
        c->arg2 = (uint16_t)a2;
    }
    else
    {
        if (c->type == GCOL_VARCHAR)
        {
            fprintf(stderr, "SQL 错误：列 %s 的 varchar 需要长度\n", c->name);
            return 1;
        }
        if (c->type == GCOL_CHAR)
        {
            c->arg1 = 1;
        }
        else if (c->type == GCOL_DECIMAL)
        {
            c->arg1 = 10;
            c->arg2 = 0;
        }
    }

    /* 列属性循环：顺序任意，直到遇到逗号 / ) 等非属性 token */
    for (;;)
    {
        if (tok_is_kw(lx, "unsigned"))
        {
            c->flags = (uint8_t)(c->flags | GCOL_F_UNSIGNED);
            lex_next(lx);
        }
        else if (tok_is_kw(lx, "signed"))
        {
            lex_next(lx);
        }
        else if (tok_is_kw(lx, "zerofill"))
        {
            c->flags = (uint8_t)(c->flags | GCOL_F_UNSIGNED);
            lex_next(lx);
        }
        else if (tok_is_kw(lx, "not"))
        {
            lex_next(lx);
            if (!tok_is_kw(lx, "null"))
            {
                fprintf(stderr, "SQL 错误：列 %s 的 NOT 后需要 NULL\n", c->name);
                return 1;
            }
            lex_next(lx);
            c->flags = (uint8_t)(c->flags | GCOL_F_NOT_NULL);
        }
        else if (tok_is_kw(lx, "null"))
        {
            lex_next(lx);
            c->flags = (uint8_t)(c->flags & (uint8_t)~GCOL_F_NOT_NULL);
        }
        else if (tok_is_kw(lx, "default"))
        {
            lex_next(lx);
            if (ddl_parse_default_value(lx, c) != 0)
            {
                return 1;
            }
        }
        else if (tok_is_kw(lx, "on"))
        {
            lex_next(lx);
            if (!tok_is_kw(lx, "update"))
            {
                fprintf(stderr, "SQL 错误：列 %s 的 ON 后需要 UPDATE\n", c->name);
                return 1;
            }
            lex_next(lx);
            if (!tok_is_kw(lx, "current_timestamp") && !tok_is_kw(lx, "now"))
            {
                fprintf(stderr, "SQL 错误：列 %s 的 ON UPDATE 需要 CURRENT_TIMESTAMP\n", c->name);
                return 1;
            }
            lex_next(lx);
            if (ddl_skip_optional_paren_num(lx) != 0)
            {
                return 1;
            }
            c->flags = (uint8_t)(c->flags | GCOL_F_ON_UPDATE_NOW);
        }
        else if (tok_is_kw(lx, "auto_increment"))
        {
            c->flags = (uint8_t)(c->flags | GCOL_F_AUTO_INC);
            lex_next(lx);
        }
        else if (tok_is_kw(lx, "comment"))
        {
            lex_next(lx);
            if (lx->kind != T_STR)
            {
                fprintf(stderr, "SQL 错误：列 %s 的 COMMENT 后需要字符串\n", c->name);
                return 1;
            }
            lex_next(lx);
        }
        else if (tok_is_kw(lx, "character"))
        {
            lex_next(lx);
            if (!tok_is_kw(lx, "set"))
            {
                fprintf(stderr, "SQL 错误：列 %s 的 CHARACTER 后需要 SET\n", c->name);
                return 1;
            }
            lex_next(lx);
            if (!tok_is_ident(lx))
            {
                fprintf(stderr, "SQL 错误：列 %s 的 CHARACTER SET 后需要字符集名\n", c->name);
                return 1;
            }
            c->charset = ddl_charset_code(lx->text);
            lex_next(lx);
        }
        else if (tok_is_kw(lx, "charset"))
        {
            lex_next(lx);
            if (!tok_is_ident(lx))
            {
                fprintf(stderr, "SQL 错误：列 %s 的 CHARSET 后需要字符集名\n", c->name);
                return 1;
            }
            c->charset = ddl_charset_code(lx->text);
            lex_next(lx);
        }
        else if (tok_is_kw(lx, "collate"))
        {
            lex_next(lx);
            if (!tok_is_ident(lx))
            {
                fprintf(stderr, "SQL 错误：列 %s 的 COLLATE 后需要校对规则名\n", c->name);
                return 1;
            }
            c->collate = ddl_collate_code(lx->text);
            lex_next(lx);
        }
        else if (tok_is_kw(lx, "primary") || tok_is_kw(lx, "key"))
        {
            if (tok_is_kw(lx, "primary"))
            {
                lex_next(lx);
                if (!tok_is_kw(lx, "key"))
                {
                    fprintf(stderr, "SQL 错误：列 %s 的 PRIMARY 后需要 KEY\n", c->name);
                    return 1;
                }
            }
            lex_next(lx);
            if (ddl_add_single_key(out, GKEY_PK, "PRIMARY", col_index) != 0)
            {
                return 1;
            }
        }
        else if (tok_is_kw(lx, "unique"))
        {
            lex_next(lx);
            if (tok_is_kw(lx, "key"))
            {
                lex_next(lx);
            }
            char kn[GEN_NAME_LEN];
            snprintf(kn, sizeof(kn), "uk_%.28s", c->name);
            if (ddl_add_single_key(out, GKEY_UNIQUE, kn, col_index) != 0)
            {
                return 1;
            }
        }
        else if (tok_is_kw(lx, "references"))
        {
            /* 列级 REFERENCES：解析后忽略（不参与执行） */
            lex_next(lx);
            if (!tok_is_ident(lx))
            {
                fprintf(stderr, "SQL 错误：列 %s 的 REFERENCES 后需要表名\n", c->name);
                return 1;
            }
            lex_next(lx);
            if (lx->kind == T_LPAREN && ddl_skip_paren_group(lx) != 0)
            {
                return 1;
            }
            while (tok_is_kw(lx, "on"))
            {
                lex_next(lx);
                if (!tok_is_kw(lx, "delete") && !tok_is_kw(lx, "update"))
                {
                    fprintf(stderr, "SQL 错误：ON 后需要 DELETE 或 UPDATE\n");
                    return 1;
                }
                lex_next(lx);
                if (ddl_skip_fk_action(lx) != 0)
                {
                    return 1;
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

static int ddl_parse_table_options(lexer_t *lx, stmt_t *out)
{
    for (;;)
    {
        if (lx->kind == T_EOF || lx->kind == T_SEMI)
        {
            return 0;
        }
        if (tok_is_kw(lx, "engine"))
        {
            lex_next(lx);
            if (lx->kind == T_EQ)
            {
                lex_next(lx);
            }
            if (!tok_is_ident(lx))
            {
                fprintf(stderr, "SQL 错误：ENGINE 后需要引擎名\n");
                return 1;
            }
            lex_next(lx);
        }
        else if (tok_is_kw(lx, "auto_increment"))
        {
            lex_next(lx);
            if (lx->kind == T_EQ)
            {
                lex_next(lx);
            }
            if (lx->kind != T_NUM || lx->text[0] == '-')
            {
                fprintf(stderr, "SQL 错误：AUTO_INCREMENT 后需要非负整数\n");
                return 1;
            }
            char *end = NULL;
            errno = 0;
            unsigned long long v = strtoull(lx->text, &end, 10);
            if (end == lx->text || *end != '\0' || errno == ERANGE)
            {
                fprintf(stderr, "SQL 错误：AUTO_INCREMENT 数值非法: %s\n", lx->text);
                return 1;
            }
            out->auto_inc = (uint64_t)v;
            lex_next(lx);
        }
        else if (tok_is_kw(lx, "default"))
        {
            lex_next(lx);
            if (tok_is_kw(lx, "charset"))
            {
                lex_next(lx);
                if (lx->kind == T_EQ)
                {
                    lex_next(lx);
                }
                if (!tok_is_ident(lx))
                {
                    fprintf(stderr, "SQL 错误：DEFAULT CHARSET 后需要字符集名\n");
                    return 1;
                }
                lex_next(lx);
            }
            else if (tok_is_kw(lx, "character"))
            {
                lex_next(lx);
                if (!tok_is_kw(lx, "set"))
                {
                    fprintf(stderr, "SQL 错误：DEFAULT CHARACTER 后需要 SET\n");
                    return 1;
                }
                lex_next(lx);
                if (lx->kind == T_EQ)
                {
                    lex_next(lx);
                }
                if (!tok_is_ident(lx))
                {
                    fprintf(stderr, "SQL 错误：DEFAULT CHARACTER SET 后需要字符集名\n");
                    return 1;
                }
                lex_next(lx);
            }
            else if (tok_is_kw(lx, "collate"))
            {
                lex_next(lx);
                if (lx->kind == T_EQ)
                {
                    lex_next(lx);
                }
                if (!tok_is_ident(lx))
                {
                    fprintf(stderr, "SQL 错误：DEFAULT COLLATE 后需要校对规则名\n");
                    return 1;
                }
                lex_next(lx);
            }
            else
            {
                fprintf(stderr, "SQL 错误：DEFAULT 表选项不支持: %s\n", lx->text);
                return 1;
            }
        }
        else if (tok_is_kw(lx, "charset") || tok_is_kw(lx, "collate") ||
                 tok_is_kw(lx, "row_format") || tok_is_kw(lx, "engine"))
        {
            const char *opt = lx->text;
            lex_next(lx);
            if (lx->kind == T_EQ)
            {
                lex_next(lx);
            }
            if (!tok_is_ident(lx))
            {
                fprintf(stderr, "SQL 错误：表选项 %s 缺少值\n", opt);
                return 1;
            }
            lex_next(lx);
        }
        else if (tok_is_kw(lx, "character"))
        {
            lex_next(lx);
            if (!tok_is_kw(lx, "set"))
            {
                fprintf(stderr, "SQL 错误：CHARACTER 后需要 SET\n");
                return 1;
            }
            lex_next(lx);
            if (lx->kind == T_EQ)
            {
                lex_next(lx);
            }
            if (!tok_is_ident(lx))
            {
                fprintf(stderr, "SQL 错误：CHARACTER SET 后需要字符集名\n");
                return 1;
            }
            lex_next(lx);
        }
        else if (tok_is_kw(lx, "comment"))
        {
            lex_next(lx);
            if (lx->kind == T_EQ)
            {
                lex_next(lx);
            }
            if (lx->kind != T_STR)
            {
                fprintf(stderr, "SQL 错误：COMMENT 后需要字符串\n");
                return 1;
            }
            lex_next(lx);
        }
        else
        {
            fprintf(stderr, "SQL 错误：不支持的表选项: %s\n", lx->text);
            return 1;
        }
    }
}

/* CREATE TABLE <表> [ ( <列定义|表级约束>, ... ) [表选项] ]
 * 不带列定义时沿用旧式 11 列学生结构；带列定义时建通用表（schema v2）。 */
static int parse_create(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    lex_next(lx);
    if (tok_is_kw(lx, "database") || tok_is_kw(lx, "schema"))
    {
        /* CREATE DATABASE [IF NOT EXISTS] <库名> [DEFAULT CHARACTER SET ...] [COLLATE ...] */
        lex_next(lx);
        out->if_not_exists = 0;
        if (tok_is_kw(lx, "if"))
        {
            lex_next(lx);
            if (!tok_is_kw(lx, "not"))
            {
                fprintf(stderr, "SQL 错误：IF 后需要 NOT EXISTS\n");
                return 1;
            }
            lex_next(lx);
            if (!tok_is_kw(lx, "exists"))
            {
                fprintf(stderr, "SQL 错误：IF NOT 后需要 EXISTS\n");
                return 1;
            }
            out->if_not_exists = 1;
            lex_next(lx);
        }
        if (!tok_is_ident(lx))
        {
            fprintf(stderr, "SQL 错误：DATABASE 后需要库名\n");
            return 1;
        }
        if (!db_table_name_ok(lx->text))
        {
            fprintf(stderr, "SQL 错误：库名非法 %s（字母数字下划线，1..31 字符）\n", lx->text);
            return 1;
        }
        out->type = STMT_CREATE_DB;
        snprintf(out->db_name, sizeof(out->db_name), "%.31s", lx->text);
        lex_next(lx);
        /* 字符集/校对规则等选项：教学版解析后忽略 */
        while (lx->kind != T_EOF && lx->kind != T_SEMI)
        {
            lex_next(lx);
        }
        return 0;
    }
    if (!tok_is_kw(lx, "table"))
    {
        fprintf(stderr, "SQL 错误：CREATE 后需要 TABLE 或 DATABASE\n");
        return 1;
    }
    lex_next(lx);
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：TABLE 后需要表名\n");
        return 1;
    }
    if (!db_table_name_ok(lx->text))
    {
        fprintf(stderr, "SQL 错误：表名非法 %s（字母数字下划线，1..31 字符）\n", lx->text);
        return 1;
    }
    out->type = STMT_CREATE_TABLE;
    out->ncoldefs = 0;
    out->nkeys = 0;
    out->auto_inc = 0;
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
        if (lx->kind != T_IDENT && lx->kind != T_QIDENT)
        {
            fprintf(stderr, "SQL 错误：列定义需要列名或表级约束\n");
            return 1;
        }
        int is_constraint = 0;
        if (lx->kind == T_IDENT)
        {
            is_constraint = (tok_is_kw(lx, "primary") || tok_is_kw(lx, "unique") ||
                             tok_is_kw(lx, "key") || tok_is_kw(lx, "index") ||
                             tok_is_kw(lx, "constraint") || tok_is_kw(lx, "foreign") ||
                             tok_is_kw(lx, "fulltext") || tok_is_kw(lx, "spatial") ||
                             tok_is_kw(lx, "check"));
        }
        if (is_constraint)
        {
            if (ddl_parse_table_constraint(lx, out) != 0)
            {
                return 1;
            }
        }
        else
        {
            if (ncols >= GEN_MAX_COLS)
            {
                fprintf(stderr, "SQL 错误：列数不能超过 %d\n", GEN_MAX_COLS);
                return 1;
            }
            gcol_def_t c;
            if (ddl_parse_col_def(lx, out, &c, ncols) != 0)
            {
                return 1;
            }
            out->coldefs[ncols++] = c;
            out->ncoldefs = ncols;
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
        fprintf(stderr, "SQL 错误：列定义之间需要逗号或 )\n");
        return 1;
    }
    if (ncols == 0)
    {
        fprintf(stderr, "SQL 错误：CREATE TABLE 至少需要一列\n");
        return 1;
    }
    return ddl_parse_table_options(lx, out);
}

/* DROP TABLE <表> */
static int parse_drop(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    lex_next(lx);
    if (!tok_is_kw(lx, "table"))
    {
        fprintf(stderr, "SQL 错误：DROP 后需要 TABLE\n");
        return 1;
    }
    lex_next(lx);
    out->if_exists = 0;
    if (tok_is_kw(lx, "if"))
    {
        lex_next(lx);
        if (!tok_is_kw(lx, "exists"))
        {
            fprintf(stderr, "SQL 错误：IF 后需要 EXISTS\n");
            return 1;
        }
        out->if_exists = 1;
        lex_next(lx);
    }
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：TABLE 后需要表名\n");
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
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：USE 后需要库名\n");
        return 1;
    }
    if (!db_table_name_ok(lx->text))
    {
        fprintf(stderr, "SQL 错误：库名非法 %s（字母数字下划线，1..31 字符）\n", lx->text);
        return 1;
    }
    out->type = STMT_USE;
    snprintf(out->db_name, sizeof(out->db_name), "%.31s", lx->text);
    lex_next(lx);
    return 0;
}

/* SET NAMES <charset> | SET <变量> = <值>（教学版解析后当会话级 no-op） */
static int parse_set(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    lex_next(lx);
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：SET 后需要变量名\n");
        return 1;
    }
    int is_names = tok_is_kw(lx, "names");
    snprintf(out->set_name, sizeof(out->set_name), "%.31s", lx->text);
    lex_next(lx);
    if (!is_names && lx->kind == T_EQ)
    {
        lex_next(lx);
    }
    if (!tok_is_ident(lx) && lx->kind != T_NUM && lx->kind != T_STR)
    {
        fprintf(stderr, "SQL 错误：SET 缺少变量值\n");
        return 1;
    }
    snprintf(out->set_val, sizeof(out->set_val), "%.31s", lx->text);
    lex_next(lx);
    /* 容错跳过尾部选项（如 SET NAMES x COLLATE y） */
    while (lx->kind != T_EOF && lx->kind != T_SEMI)
    {
        lex_next(lx);
    }
    out->type = STMT_SET;
    return 0;
}

/* DESCRIBE <表>（同 DESC） */
static int parse_describe(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    lex_next(lx);
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：DESCRIBE 后需要表名\n");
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

    lx->p = (parser->sql != NULL) ? parser->sql : "";
    lex_next(lx);
    if (!tok_is_ident(lx))
    {
        fprintf(stderr, "SQL 错误：空语句\n");
        return 1;
    }

    int rc;
    if (kw_is(lx->text, "explain"))
    {
        lex_next(lx);
        if (!tok_is_kw(lx, "select"))
        {
            fprintf(stderr, "SQL 错误：目前只支持 EXPLAIN SELECT ...\n");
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
    else if (kw_is(lx->text, "use"))
    {
        rc = parser->parse_use(parser);
    }
    else if (kw_is(lx->text, "set"))
    {
        rc = parser->parse_set(parser);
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
            if (!tok_is_ident(lx))
            {
                fprintf(stderr, "SQL 错误：SAVEPOINT 后需要名称\n");
                return 1;
            }
            snprintf(out->savepoint, sizeof(out->savepoint), "%.31s", lx->text);
            lex_next(lx);
            out->type = STMT_SAVEPOINT;
            rc = 0;
        }
        else if (kw_is(first, "release"))
        {
            if (tok_is_kw(lx, "savepoint"))
            {
                lex_next(lx);
            }
            if (!tok_is_ident(lx))
            {
                fprintf(stderr, "SQL 错误：RELEASE SAVEPOINT 后需要名称\n");
                return 1;
            }
            snprintf(out->savepoint, sizeof(out->savepoint), "%.31s", lx->text);
            lex_next(lx);
            out->type = STMT_RELEASE_SAVEPOINT;
            rc = 0;
        }
        else if (kw_is(first, "start"))
        {
            if (!tok_is_kw(lx, "transaction"))
            {
                fprintf(stderr, "SQL 错误：START 后需要 TRANSACTION\n");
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
            if (tok_is_ident(lx) &&
                (kw_is(lx->text, "work") || kw_is(lx->text, "transaction")))
            {
                lex_next(lx);
            }
            /* ROLLBACK [WORK] TO [SAVEPOINT] 名称 */
            if (kw_is(first, "rollback") && tok_is_ident(lx) &&
                kw_is(lx->text, "to"))
            {
                lex_next(lx);
                if (tok_is_kw(lx, "savepoint"))
                {
                    lex_next(lx);
                }
                if (!tok_is_ident(lx))
                {
                    fprintf(stderr, "SQL 错误：ROLLBACK TO 后需要保存点名称\n");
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
        fprintf(stderr, "SQL 错误：只支持 SELECT/INSERT/UPDATE/DELETE/SHOW/USE/SET/CREATE/DROP/DESCRIBE/BEGIN/COMMIT/ROLLBACK/SAVEPOINT/RELEASE/CHECKPOINT\n");
        return 1;
    }
    if (rc != 0)
    {
        return 1;
    }
    if (lx->kind != T_EOF && lx->kind != T_SEMI)
    {
        fprintf(stderr, "SQL 错误：语句后有多余内容\n");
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
    parser->parse_use = parse_use;
    parser->parse_set = parse_set;
    return 0;
}

int sql_parse(const char *sql, stmt_t *out)
{
    sql_parser_t parser;
    memset(&parser, 0, sizeof(parser));
    parser.init = sql_parser_init;

    if (parser.init(&parser, sql, out) != 0)
    {
        return 1;
    }
    int rc = parser.parse(&parser);
    if (rc != 0)
    {
        stmt_free(out); /* 释放 parse_insert 半途分配的动态值 */
    }
    return rc;
}
