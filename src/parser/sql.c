#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql.h"
#include "stmt.h"

/* 小词法：关键字不分大小写，标识/数字/字符串/符号 */
typedef enum
{
    T_EOF,
    T_IDENT,
    T_NUM,
    T_STR,
    T_EQ,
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

static int parse_select(lexer_t *lx, stmt_t *out)
{
    /* SELECT * FROM students [WHERE id = N] */
    lex_next(lx);
    if (lx->kind != T_STAR)
    {
        fprintf(stderr, "SQL 错误：只支持 SELECT *\n");
        return 1;
    }
    lex_next(lx);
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
    lex_next(lx);
    /* 无 WHERE：全表；有 WHERE：仅 id = N */
    if (lx->kind == T_EOF || lx->kind == T_SEMI)
    {
        return stmt_parse_query_all(out);
    }
    char idbuf[64];
    if (parse_where_id(lx, idbuf, sizeof(idbuf)) != 0)
    {
        return 1;
    }
    return stmt_parse_query(idbuf, out);
}

static int parse_delete(lexer_t *lx, stmt_t *out)
{
    /* DELETE FROM students WHERE id = N */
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
    lex_next(lx);
    char idbuf[64];
    if (parse_where_id(lx, idbuf, sizeof(idbuf)) != 0)
    {
        return 1;
    }
    return stmt_parse_delete(idbuf, out);
}

static int parse_update(lexer_t *lx, stmt_t *out)
{
    /* UPDATE students SET col = val WHERE id = N */
    lex_next(lx);
    if (lx->kind != T_IDENT)
    {
        fprintf(stderr, "SQL 错误：UPDATE 后需要表名\n");
        return 1;
    }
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
    lex_next(lx);
    char idbuf[64];
    if (parse_where_id(lx, idbuf, sizeof(idbuf)) != 0)
    {
        return 1;
    }
    return stmt_parse_update(idbuf, col, val, out);
}

static int parse_show(lexer_t *lx, stmt_t *out)
{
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
    fprintf(stderr, "SQL 错误：SHOW 只支持 DATABASES / TABLES\n");
    return 1;
}

static int parse_insert(lexer_t *lx, stmt_t *out)
{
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
    /* 拼回 CSV 行：文本原样，逗号分隔 */
    char csv[1024];
    size_t pos = 0;
    csv[0] = '\0';
    for (int i = 0; i < 11; i++)
    {
        if (lx->kind != T_NUM && lx->kind != T_STR && lx->kind != T_IDENT)
        {
            fprintf(stderr, "SQL 错误：VALUES 需要 11 列（第 %d 列缺失）\n", i + 1);
            return 1;
        }
        int n = snprintf(csv + pos, sizeof(csv) - pos, "%s%s", lx->text, i < 10 ? "," : "");
        if (n < 0 || (size_t)n >= sizeof(csv) - pos)
        {
            fprintf(stderr, "SQL 错误：VALUES 过长\n");
            return 1;
        }
        pos += (size_t)n;
        lex_next(lx);
        if (i < 10)
        {
            if (lx->kind != T_COMMA)
            {
                fprintf(stderr, "SQL 错误：VALUES 列之间需要逗号\n");
                return 1;
            }
            lex_next(lx);
        }
    }
    if (lx->kind != T_RPAREN)
    {
        fprintf(stderr, "SQL 错误：VALUES 需要 11 列并以 ) 结束\n");
        return 1;
    }
    lex_next(lx);
    return stmt_parse_insert(csv, out);
}

int sql_parse(const char *sql, stmt_t *out)
{
    lexer_t lx;
    lx.p = (sql != NULL) ? sql : "";
    lex_next(&lx);
    if (lx.kind != T_IDENT)
    {
        fprintf(stderr, "SQL 错误：空语句\n");
        return 1;
    }
    int rc;
    if (kw_is(lx.text, "select"))
    {
        rc = parse_select(&lx, out);
    }
    else if (kw_is(lx.text, "delete"))
    {
        rc = parse_delete(&lx, out);
    }
    else if (kw_is(lx.text, "update"))
    {
        rc = parse_update(&lx, out);
    }
    else if (kw_is(lx.text, "insert"))
    {
        rc = parse_insert(&lx, out);
    }
    else if (kw_is(lx.text, "show"))
    {
        rc = parse_show(&lx, out);
    }
    else
    {
        fprintf(stderr, "SQL 错误：只支持 SELECT/INSERT/UPDATE/DELETE/SHOW\n");
        return 1;
    }
    if (rc != 0)
    {
        return 1;
    }
    if (lx.kind != T_EOF && lx.kind != T_SEMI)
    {
        fprintf(stderr, "SQL 错误：语句后有多余内容\n");
        return 1;
    }
    return 0;
}
