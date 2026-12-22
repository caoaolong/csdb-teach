#include <ctype.h>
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
    T_NUM,
    T_STR,
    T_EQ,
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

typedef struct
{
    const char *p;
    tok_t kind;
    char text[256];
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
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
    {
        p++;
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
    if (*p == '\'' || *p == '"')
    {
        char q = *p++;
        size_t n = 0;
        while (*p != '\0' && *p != q && n + 1 < sizeof(lx->text))
        {
            if (*p == '\\' && p[1] != '\0')
            {
                p++;
            }
            lx->text[n++] = *p++;
        }
        lx->text[n] = '\0';
        if (*p == q)
        {
            p++;
        }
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
        fprintf(stderr, "SQL 错误：需要 WHERE id = N\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_IDENT || !kw_is(lx->text, "id"))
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
    if (lx->kind != T_IDENT || !kw_is(lx->text, "limit"))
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

/* AND/OR 第二谓词：v7.0 第3步起只存列名与原始值，列类型/下标由执行期 stmt_resolve 解析 */
static int parse_pred2(lexer_t *lx, stmt_t *out)
{
    int is_or = kw_is(lx->text, "or");
    lex_next(lx);
    if (lx->kind != T_IDENT)
    {
        fprintf(stderr, "SQL 错误：AND/OR 后需要列名\n");
        return 1;
    }
    snprintf(out->pred2.col_name, sizeof(out->pred2.col_name), "%.31s", lx->text);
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
    else if (lx->kind == T_IDENT && kw_is(lx->text, "like"))
        op = FILT_LIKE;
    else
    {
        fprintf(stderr, "SQL 错误：第二个条件只支持 = / >= / > / <= / < / LIKE\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_NUM && lx->kind != T_STR && lx->kind != T_IDENT)
    {
        fprintf(stderr, "SQL 错误：AND/OR 后需要值\n");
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
            fprintf(stderr, "SQL 错误：ORDER BY 聚合后需要 (\n");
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
                fprintf(stderr, "SQL 错误：ORDER BY 聚合需要列参数\n");
                return 1;
            }
            snprintf(o->agg_col_name, sizeof(o->agg_col_name), "%.31s", lx->text);
            lex_next(lx);
        }
        if (lx->kind != T_RPAREN)
        {
            fprintf(stderr, "SQL 错误：ORDER BY 聚合缺少 )\n");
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
            fprintf(stderr, "SQL 错误：ORDER BY 后需要列名或聚合函数\n");
            return 1;
        }
        snprintf(o->col_name, sizeof(o->col_name), "%.31s", lx->text);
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
        fprintf(stderr, "SQL 错误：ORDER 后需要 BY\n");
        return 1;
    }
    lex_next(lx);
    int n = 0;
    for (;;)
    {
        if (lx->kind != T_IDENT)
        {
            fprintf(stderr, "SQL 错误：ORDER BY 后需要列名或聚合函数\n");
            return 1;
        }
        if (n >= STMT_MAX_ORDER)
        {
            fprintf(stderr, "SQL 错误：ORDER BY 最多 %d 列\n", STMT_MAX_ORDER);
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
    char colname[GEN_NAME_LEN];
    colname[0] = '\0';
    if (af == AGG_COUNT && lx->kind == T_STAR)
    {
        lex_next(lx);
    }
    else
    {
        if (lx->kind != T_IDENT)
        {
            fprintf(stderr, "SQL 错误：HAVING 聚合需要列参数（COUNT 可用 *）\n");
            return 1;
        }
        snprintf(colname, sizeof(colname), "%.31s", lx->text);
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
    if (lx->kind != T_NUM && lx->kind != T_STR && lx->kind != T_IDENT)
    {
        fprintf(stderr, "SQL 错误：HAVING 阈值非法\n");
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
            fprintf(stderr, "SQL 错误：GROUP 后需要 BY\n");
            return 1;
        }
        lex_next(lx);
        if (lx->kind != T_IDENT)
        {
            fprintf(stderr, "SQL 错误：GROUP BY 后需要列名\n");
            return 1;
        }
        snprintf(out->group_col_name, sizeof(out->group_col_name), "%.31s", lx->text);
        lex_next(lx);
        if (lx->kind == T_COMMA)
        {
            fprintf(stderr, "SQL 错误：教学版暂不支持多列 GROUP BY\n");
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
    char projname[STMT_MAX_COLS][GEN_NAME_LEN];
    int nproj = 0;
    int agg_fn[STMT_MAX_COLS];
    char agg_argname[STMT_MAX_COLS][GEN_NAME_LEN];
    int nagg = 0;
    int item_agg[STMT_MAX_COLS];
    int item_ref[STMT_MAX_COLS];
    char item_col[STMT_MAX_COLS][GEN_NAME_LEN];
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
            if (lx->kind != T_IDENT)
            {
                fprintf(stderr, "SQL 错误：SELECT 后需要 *、列名或聚合函数\n");
                return 1;
            }
            if (nsel >= STMT_MAX_COLS)
            {
                fprintf(stderr, "SQL 错误：SELECT 列表最多 %d 项\n", STMT_MAX_COLS);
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
                char argname[GEN_NAME_LEN];
                argname[0] = '\0';
                if (af == AGG_COUNT && lx->kind == T_STAR)
                {
                    lex_next(lx);
                }
                else
                {
                    if (lx->kind != T_IDENT)
                    {
                        fprintf(stderr, "SQL 错误：%s 需要列参数（COUNT 可用 *）\n",
                                af == AGG_COUNT ? "COUNT" : "该聚合函数");
                        return 1;
                    }
                    snprintf(argname, sizeof(argname), "%.31s", lx->text);
                    lex_next(lx);
                }
                if (lx->kind != T_RPAREN)
                {
                    fprintf(stderr, "SQL 错误：聚合函数缺少 )\n");
                    return 1;
                }
                lex_next(lx); /* ) */
                if (nagg < STMT_MAX_COLS)
                {
                    agg_fn[nagg] = (int)af;
                    snprintf(agg_argname[nagg], sizeof(agg_argname[nagg]), "%s", argname);
                    item_agg[nsel] = 1;
                    item_ref[nsel] = nagg;
                    item_col[nsel][0] = '\0';
                    nsel++;
                    nagg++;
                }
                list_has_agg = 1;
            }
            else
            {
                char cname[GEN_NAME_LEN];
                snprintf(cname, sizeof(cname), "%.31s", lx->text);
                int dup = 0;
                for (int i = 0; i < nproj; i++)
                {
                    if (strcmp(projname[i], cname) == 0)
                    {
                        dup = 1;
                        break;
                    }
                }
                if (!dup && nproj < STMT_MAX_COLS)
                {
                    snprintf(projname[nproj], sizeof(projname[nproj]), "%s", cname);
                    nproj++;
                }
                item_agg[nsel] = 0;
                item_ref[nsel] = -1;
                snprintf(item_col[nsel], sizeof(item_col[nsel]), "%s", cname);
                nsel++;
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
    if (lx->kind != T_IDENT || !kw_is(lx->text, "from"))
    {
        fprintf(stderr, "SQL 错误：SELECT 后需要 FROM\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_IDENT)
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
    if (lx->kind == T_IDENT && (kw_is(lx->text, "limit") || kw_is(lx->text, "order") ||
                                kw_is(lx->text, "group") || kw_is(lx->text, "having")))
    {
        rc = stmt_parse_query_all(out);
        goto tail;
    }
    if (lx->kind != T_IDENT || !kw_is(lx->text, "where"))
    {
        fprintf(stderr, "SQL 错误：需要 WHERE id ... [LIMIT n]\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_IDENT || !kw_is(lx->text, "id"))
    {
        /* 非 id 列：走扫描过滤（BETWEEN 不支持）；v7.0 第3步只记列名，执行期再解析 */
        if (lx->kind != T_IDENT)
        {
            fprintf(stderr, "SQL 错误：WHERE 后需要列名\n");
            return 1;
        }
        char fcolname[GEN_NAME_LEN];
        snprintf(fcolname, sizeof(fcolname), "%.31s", lx->text);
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
        else if (lx->kind == T_IDENT && kw_is(lx->text, "like"))
            fop = FILT_LIKE;
        else
        {
            fprintf(stderr, "SQL 错误：非 id 列只支持 = / >= / > / <= / < / LIKE\n");
            return 1;
        }
        lex_next(lx);
        if (lx->kind != T_NUM && lx->kind != T_STR && lx->kind != T_IDENT)
        {
            fprintf(stderr, "SQL 错误：WHERE 需要值\n");
            return 1;
        }
        rc = stmt_parse_query_all(out);
        if (rc != 0)
        {
            return rc;
        }
        out->has_where = 1;
        out->is_filter = 1;
        out->filter_col = -1;
        out->filter_col_name[0] = '\0';
        snprintf(out->filter_col_name, sizeof(out->filter_col_name), "%s", fcolname);
        out->filter_op = fop;
        out->filter_val_num = (lx->kind == T_NUM) ? 1 : 0;
        out->filter_int = 0;
        snprintf(out->filter_str, sizeof(out->filter_str), "%.255s", lx->text);
        lex_next(lx);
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
    if (lx->kind == T_IDENT && kw_is(lx->text, "between"))
    {
        lex_next(lx);
        int64_t lo = 0, hi = 0;
        if (parse_num_val(lx, &lo) != 0)
        {
            return 1;
        }
        if (lx->kind != T_IDENT || !kw_is(lx->text, "and"))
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
            fprintf(stderr, "SQL 错误：GROUP BY 时 SELECT 列表须为分组列或聚合，不能用 *\n");
            return 1;
        }
        for (int i = 0; i < nsel; i++)
        {
            if (!item_agg[i] && strcmp(item_col[i], out->group_col_name) != 0)
            {
                fprintf(stderr, "SQL 错误：列必须出现在 GROUP BY 中或被聚合（教学版仅支持按分组列取普通列）\n");
                return 1;
            }
        }
        for (int i = 0; i < out->norder; i++)
        {
            stmt_order_t *o = &out->order[i];
            if (!o->order_is_agg && strcmp(o->col_name, out->group_col_name) != 0)
            {
                fprintf(stderr, "SQL 错误：分组查询只支持按 GROUP BY 列或 SELECT 中的聚合排序\n");
                return 1;
            }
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
    for (int i = 0; i < out->norder; i++)
    {
        stmt_order_t *o = &out->order[i];
        if (!o->order_is_agg)
        {
            continue;
        }
        if (!out->has_group)
        {
            fprintf(stderr, "SQL 错误：聚合排序需要配合 GROUP BY\n");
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
        memcpy(out->proj_name, projname, sizeof(projname[0]) * (size_t)nproj);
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
            out->sel_col_name[i][0] = '\0';
            if (!item_agg[i])
            {
                snprintf(out->sel_col_name[i], sizeof(out->sel_col_name[i]), "%s", item_col[i]);
            }
        }
    }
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

static int parse_delete(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    /* DELETE FROM <表> WHERE id = N [NOWAIT] */
    lex_next(lx);
    if (lx->kind != T_IDENT || !kw_is(lx->text, "from"))
    {
        fprintf(stderr, "SQL 错误：DELETE 后需要 FROM\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_IDENT)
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
    parse_nowait_tail(lx, out);
    snprintf(out->table, sizeof(out->table), "%s", tbl_name);
    return 0;
}

static int parse_update(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    /* UPDATE <表> SET col = val WHERE id = N */
    lex_next(lx);
    if (lx->kind != T_IDENT)
    {
        fprintf(stderr, "SQL 错误：UPDATE 后需要表名\n");
        return 1;
    }
    char tbl_name[32];
    snprintf(tbl_name, sizeof(tbl_name), "%.31s", lx->text);
    lex_next(lx);
    if (lx->kind != T_IDENT || !kw_is(lx->text, "set"))
    {
        fprintf(stderr, "SQL 错误：UPDATE 后需要 SET\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_IDENT)
    {
        fprintf(stderr, "SQL 错误：SET 后需要列名\n");
        return 1;
    }
    char col[64];
    snprintf(col, sizeof(col), "%.63s", lx->text);
    lex_next(lx);
    if (lx->kind != T_EQ)
    {
        fprintf(stderr, "SQL 错误：SET 后需要 =\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_NUM && lx->kind != T_STR && lx->kind != T_IDENT)
    {
        fprintf(stderr, "SQL 错误：SET 需要值\n");
        return 1;
    }
    char val[256];
    snprintf(val, sizeof(val), "%.255s", lx->text);
    int is_null = (lx->kind == T_IDENT && kw_is(lx->text, "null")) ? 1 : 0;
    lex_next(lx);
    char idbuf[64];
    if (parse_where_id(lx, idbuf, sizeof(idbuf)) != 0)
    {
        return 1;
    }
    /* v7.0 第4步：列名/值延迟到执行期按目标表 schema 校验编码（学生表仍在 exec_update 内走
     * stmt_parse_update 的固定布局校验） */
    if (stmt_parse_update_raw(idbuf, col, val, is_null, out) != 0)
    {
        return 1;
    }
    parse_nowait_tail(lx, out);
    snprintf(out->table, sizeof(out->table), "%s", tbl_name);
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
    if (kw_is(lx->text, "locks") || kw_is(lx->text, "lock"))
    {
        /* SHOW LOCKS [STATS]：锁持有/等待计数与累计统计 */
        out->type = STMT_SHOW_LOCKS;
        lex_next(lx);
        return 0;
    }
    fprintf(stderr, "SQL 错误：SHOW 只支持 DATABASES / TABLES / LOCKS\n");
    return 1;
}

static int parse_insert(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    /* INSERT INTO students VALUES (v1, v2, ... 11 列) */
    lex_next(lx);
    if (lx->kind != T_IDENT || !kw_is(lx->text, "into"))
    {
        fprintf(stderr, "SQL 错误：INSERT 后需要 INTO\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_IDENT)
    {
        fprintf(stderr, "SQL 错误：INTO 后需要表名\n");
        return 1;
    }
    char tbl_name[32];
    snprintf(tbl_name, sizeof(tbl_name), "%.31s", lx->text);
    lex_next(lx);
    if (lx->kind != T_IDENT || !kw_is(lx->text, "values"))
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
    /* v4.7：不再在解析期限定 11 列，按任意列数原样收集值（NULL 记位图）；
     * 真正列数/类型校验由执行器按目标表 schema 完成。 */
    int n = 0;
    unsigned short null_mask = 0;
    for (;;)
    {
        if (n >= GEN_MAX_COLS)
        {
            fprintf(stderr, "SQL 错误：VALUES 最多 %d 列\n", GEN_MAX_COLS);
            return 1;
        }
        if (lx->kind == T_NUM || lx->kind == T_STR || lx->kind == T_IDENT)
        {
            if (lx->kind == T_IDENT && kw_is(lx->text, "null"))
            {
                null_mask |= (unsigned short)(1u << n);
                out->ins_vals[n][0] = '\0';
            }
            else
            {
                snprintf(out->ins_vals[n], sizeof(out->ins_vals[n]), "%.127s", lx->text);
            }
            lex_next(lx);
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
    parse_nowait_tail(lx, out);
    out->type = STMT_INSERT;
    out->nins = n;
    out->ins_null = null_mask;
    snprintf(out->table, sizeof(out->table), "%s", tbl_name);
    return 0;
}

/* CREATE TABLE <表> [ ( <列定义>, ... ) ]
 * 不带列定义时沿用旧式 11 列学生结构；带列定义时建通用表（v4.7）。 */
static int parse_create(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    lex_next(lx);
    if (lx->kind != T_IDENT || !kw_is(lx->text, "table"))
    {
        fprintf(stderr, "SQL 错误：CREATE 后需要 TABLE\n");
        return 1;
    }
    lex_next(lx);
    if (lx->kind != T_IDENT)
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
        if (lx->kind != T_IDENT)
        {
            fprintf(stderr, "SQL 错误：列定义需要列名\n");
            return 1;
        }
        if (ncols >= GEN_MAX_COLS)
        {
            fprintf(stderr, "SQL 错误：列数不能超过 %d\n", GEN_MAX_COLS);
            return 1;
        }
        gcol_def_t c;
        memset(&c, 0, sizeof(c));
        snprintf(c.name, sizeof(c.name), "%.31s", lx->text);
        lex_next(lx);
        if (lx->kind != T_IDENT)
        {
            fprintf(stderr, "SQL 错误：列 %s 缺少数据类型\n", c.name);
            return 1;
        }
        if (kw_is(lx->text, "decimal") || kw_is(lx->text, "numeric"))
        {
            c.type = GCOL_DECIMAL;
        }
        else if (kw_is(lx->text, "int") || kw_is(lx->text, "integer"))
        {
            c.type = GCOL_INT;
        }
        else if (kw_is(lx->text, "varchar"))
        {
            c.type = GCOL_VARCHAR;
        }
        else if (kw_is(lx->text, "char"))
        {
            c.type = GCOL_CHAR;
        }
        else if (kw_is(lx->text, "date"))
        {
            c.type = GCOL_DATE;
        }
        else
        {
            fprintf(stderr, "SQL 错误：列 %s 的数据类型不支持: %s\n", c.name, lx->text);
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
                fprintf(stderr, "SQL 错误：列 %s 的类型参数缺少 )\n", c.name);
                return 1;
            }
            lex_next(lx);
            if (a1 < 0 || a1 > 65535 || a2 < 0 || a2 > 65535)
            {
                fprintf(stderr, "SQL 错误：列 %s 的类型参数越界\n", c.name);
                return 1;
            }
            c.arg1 = (uint16_t)a1;
            c.arg2 = (uint16_t)a2;
        }
        /* 列约束：NULL / NOT NULL / DEFAULT <常量|NULL> / PRIMARY KEY / UNIQUE 等 */
        while (lx->kind == T_IDENT)
        {
            if (kw_is(lx->text, "not"))
            {
                lex_next(lx);
                if (lx->kind != T_IDENT || !kw_is(lx->text, "null"))
                {
                    fprintf(stderr, "SQL 错误：列 %s 的 NOT 后需要 NULL\n", c.name);
                    return 1;
                }
                lex_next(lx);
                c.not_null = 1;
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
                    snprintf(c.dflt, sizeof(c.dflt), "%.31s", lx->text);
                    c.has_default = 1;
                    lex_next(lx);
                }
                else if (lx->kind == T_IDENT && kw_is(lx->text, "null"))
                {
                    c.has_default = 0;
                    lex_next(lx);
                }
                else
                {
                    fprintf(stderr, "SQL 错误：列 %s 的 DEFAULT 值非法\n", c.name);
                    return 1;
                }
            }
            else if (kw_is(lx->text, "primary") || kw_is(lx->text, "key") ||
                     kw_is(lx->text, "unique") || kw_is(lx->text, "unsigned") ||
                     kw_is(lx->text, "auto_increment"))
            {
                lex_next(lx);
            }
            else
            {
                fprintf(stderr, "SQL 错误：列 %s 的约束不支持: %s\n", c.name, lx->text);
                return 1;
            }
        }
        out->coldefs[ncols++] = c;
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
    out->ncoldefs = ncols;
    return 0;
}

/* DROP TABLE <表> */
static int parse_drop(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    lex_next(lx);
    if (lx->kind != T_IDENT || !kw_is(lx->text, "table"))
    {
        fprintf(stderr, "SQL 错误：DROP 后需要 TABLE\n");
        return 1;
    }
    lex_next(lx);
    out->if_exists = 0;
    if (lx->kind == T_IDENT && kw_is(lx->text, "if"))
    {
        lex_next(lx);
        if (lx->kind != T_IDENT || !kw_is(lx->text, "exists"))
        {
            fprintf(stderr, "SQL 错误：IF 后需要 EXISTS\n");
            return 1;
        }
        out->if_exists = 1;
        lex_next(lx);
    }
    if (lx->kind != T_IDENT)
    {
        fprintf(stderr, "SQL 错误：TABLE 后需要表名\n");
        return 1;
    }
    out->type = STMT_DROP_TABLE;
    snprintf(out->table, sizeof(out->table), "%.31s", lx->text);
    lex_next(lx);
    return 0;
}

/* DESCRIBE <表>（同 DESC） */
static int parse_describe(sql_parser_t *parser)
{
    lexer_t *lx = &parser->lexer;
    stmt_t *out = parser->stmt;

    lex_next(lx);
    if (lx->kind != T_IDENT)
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
    if (lx->kind != T_IDENT)
    {
        fprintf(stderr, "SQL 错误：空语句\n");
        return 1;
    }

    int rc;
    if (kw_is(lx->text, "explain"))
    {
        lex_next(lx);
        if (lx->kind != T_IDENT || !kw_is(lx->text, "select"))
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
            if (lx->kind != T_IDENT)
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
            if (lx->kind == T_IDENT && kw_is(lx->text, "savepoint"))
            {
                lex_next(lx);
            }
            if (lx->kind != T_IDENT)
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
            if (lx->kind != T_IDENT || !kw_is(lx->text, "transaction"))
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
        fprintf(stderr, "SQL 错误：只支持 SELECT/INSERT/UPDATE/DELETE/SHOW/CREATE/DROP/DESCRIBE/BEGIN/COMMIT/ROLLBACK/SAVEPOINT/RELEASE/CHECKPOINT\n");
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
    return parser.parse(&parser);
}
