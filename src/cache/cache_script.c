/*
 * 最小 Lua 子集解释器 + Redis 脚本命令（EVAL / EVALSHA / SCRIPT）
 *
 * 参考 Redis scripting.c / eval.c 的语义：KEYS/ARGV、redis.call/pcall、
 * error_reply/status_reply/sha1hex/replicate_commands，以及常见脚本
 * 所需的局部变量、if/elseif/else、while、repeat、数字 for、泛型 for
 * (pairs/ipairs)、表、函数、算术/比较/逻辑/拼接运算。
 */
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cache_cmd.h"
#include "cache_script.h"
#include "cache_util.h"

/* ============================================================
 * Arena：脚本执行期统一分配，结束时统一释放
 * ============================================================ */

typedef union lu_hdr
{
    struct
    {
        union lu_hdr *next;
    } h;
    long double ld_align;
    void *p_align;
} lu_hdr_t;

typedef struct lu_sds_node
{
    sds_t *s;
    struct lu_sds_node *next;
} lu_sds_node_t;

typedef struct lu_arena
{
    lu_hdr_t *blocks;
    lu_sds_node_t *sdss;
} lu_arena_t;

static void *lu_alloc(lu_arena_t *a, size_t sz)
{
    if (sz == 0)
    {
        sz = 1;
    }
    lu_hdr_t *b = (lu_hdr_t *)malloc(sizeof(lu_hdr_t) + sz);
    if (b == NULL)
    {
        return NULL;
    }
    b->h.next = a->blocks;
    a->blocks = b;
    void *p = (void *)(b + 1);
    memset(p, 0, sz);
    return p;
}

static void *lu_grow(lu_arena_t *a, const void *old, size_t oldsz, size_t newsz)
{
    void *n = lu_alloc(a, newsz);
    if (n == NULL)
    {
        return NULL;
    }
    if (old != NULL && oldsz > 0)
    {
        memcpy(n, old, oldsz < newsz ? oldsz : newsz);
    }
    return n;
}

static sds_t *lu_sds_new(lu_arena_t *a, const void *data, size_t len)
{
    sds_t *s = sds_new(data, len);
    if (s == NULL)
    {
        return NULL;
    }
    lu_sds_node_t *n = (lu_sds_node_t *)malloc(sizeof(lu_sds_node_t));
    if (n == NULL)
    {
        sds_free(s);
        return NULL;
    }
    n->s = s;
    n->next = a->sdss;
    a->sdss = n;
    return s;
}

static sds_t *lu_sds_from_cstr(lu_arena_t *a, const char *str)
{
    return lu_sds_new(a, str, strlen(str));
}

static sds_t *lu_sds_dup(lu_arena_t *a, const sds_t *s)
{
    if (s == NULL)
    {
        return lu_sds_new(a, "", 0);
    }
    return lu_sds_new(a, s->buf, s->len);
}

static void lu_arena_free(lu_arena_t *a)
{
    lu_sds_node_t *sn = a->sdss;
    while (sn != NULL)
    {
        lu_sds_node_t *next = sn->next;
        sds_free(sn->s);
        free(sn);
        sn = next;
    }
    lu_hdr_t *b = a->blocks;
    while (b != NULL)
    {
        lu_hdr_t *next = b->h.next;
        free(b);
        b = next;
    }
    a->blocks = NULL;
    a->sdss = NULL;
}

/* ============================================================
 * 词法分析
 * ============================================================ */

enum
{
    TK_EOF = 0,
    TK_NAME,
    TK_NUM,
    TK_STR,
    TK_KW,
    TK_OP
};

enum
{
    KW_AND = 100,
    KW_BREAK,
    KW_DO,
    KW_ELSE,
    KW_ELSEIF,
    KW_END,
    KW_FALSE,
    KW_FOR,
    KW_FUNCTION,
    KW_IF,
    KW_IN,
    KW_LOCAL,
    KW_NIL,
    KW_NOT,
    KW_OR,
    KW_REPEAT,
    KW_RETURN,
    KW_THEN,
    KW_TRUE,
    KW_UNTIL,
    KW_WHILE
};

enum
{
    OP_ADD = 0,
    OP_SUB,
    OP_MUL,
    OP_DIV,
    OP_MOD,
    OP_POW,
    OP_CONCAT,
    OP_EQ,
    OP_NE,
    OP_LT,
    OP_LE,
    OP_GT,
    OP_GE,
    OP_ASSIGN,
    OP_LPAREN,
    OP_RPAREN,
    OP_LBRACE,
    OP_RBRACE,
    OP_LBRACKET,
    OP_RBRACKET,
    OP_SEMI,
    OP_COMMA,
    OP_DOT,
    OP_COLON,
    OP_HASH,
    OP_ELLIPSIS
};

typedef struct lu_token
{
    int type;
    int sub; /* KW_* 或 OP_* */
    int line;
    double num;
    sds_t *str;  /* TK_NAME: 标识符；TK_STR: 字符串值 */
} lu_token_t;

static const struct
{
    const char *name;
    int kw;
} lu_keywords[] = {
    {"and", KW_AND},       {"break", KW_BREAK},   {"do", KW_DO},
    {"else", KW_ELSE},     {"elseif", KW_ELSEIF}, {"end", KW_END},
    {"false", KW_FALSE},   {"for", KW_FOR},       {"function", KW_FUNCTION},
    {"if", KW_IF},         {"in", KW_IN},         {"local", KW_LOCAL},
    {"nil", KW_NIL},       {"not", KW_NOT},       {"or", KW_OR},
    {"repeat", KW_REPEAT}, {"return", KW_RETURN}, {"then", KW_THEN},
    {"true", KW_TRUE},     {"until", KW_UNTIL},   {"while", KW_WHILE},
    {NULL, 0},
};

typedef struct tokvec
{
    lu_token_t *items;
    int len;
    int cap;
} tokvec_t;

static int tokvec_push(tokvec_t *v, const lu_token_t *t)
{
    if (v->len >= v->cap)
    {
        int ncap = v->cap == 0 ? 32 : v->cap * 2;
        lu_token_t *ni = (lu_token_t *)realloc(v->items, (size_t)ncap * sizeof(lu_token_t));
        if (ni == NULL)
        {
            return -1;
        }
        v->items = ni;
        v->cap = ncap;
    }
    v->items[v->len++] = *t;
    return 0;
}

static int lu_iat(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static int lu_ialnum(int c)
{
    return lu_iat(c) || (c >= '0' && c <= '9');
}

static int lu_hexval(int c)
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f')
    {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F')
    {
        return c - 'A' + 10;
    }
    return -1;
}

static int lu_lex(lu_arena_t *arena, const char *src, size_t len, tokvec_t *out, char *err, size_t errcap)
{
    size_t i = 0;
    int line = 1;
    while (i < len)
    {
        unsigned char c = (unsigned char)src[i];
        if (c == '\n')
        {
            line++;
            i++;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v')
        {
            i++;
            continue;
        }
        /* 注释 */
        if (c == '-' && i + 1 < len && src[i + 1] == '-')
        {
            i += 2;
            if (i + 1 < len && src[i] == '[' && src[i + 1] == '[')
            {
                i += 2;
                while (i + 1 < len && !(src[i] == ']' && src[i + 1] == ']'))
                {
                    if (src[i] == '\n')
                    {
                        line++;
                    }
                    i++;
                }
                if (i + 1 < len)
                {
                    i += 2;
                }
            }
            else
            {
                while (i < len && src[i] != '\n')
                {
                    i++;
                }
            }
            continue;
        }
        lu_token_t tok;
        memset(&tok, 0, sizeof(tok));
        tok.line = line;
        /* 长字符串 [[ ... ]] */
        if (c == '[' && i + 1 < len && src[i + 1] == '[')
        {
            i += 2;
            if (i < len && src[i] == '\n')
            {
                line++;
                i++;
            }
            size_t start = i;
            while (i + 1 < len && !(src[i] == ']' && src[i + 1] == ']'))
            {
                if (src[i] == '\n')
                {
                    line++;
                }
                i++;
            }
            if (i + 1 >= len)
            {
                snprintf(err, errcap, "unfinished long string at line %d", tok.line);
                return -1;
            }
            tok.type = TK_STR;
            tok.str = lu_sds_new(arena, src + start, i - start);
            i += 2;
            if (tok.str == NULL || tokvec_push(out, &tok) != 0)
            {
                snprintf(err, errcap, "out of memory");
                return -1;
            }
            continue;
        }
        if (lu_iat(c))
        {
            size_t start = i;
            while (i < len && lu_ialnum((unsigned char)src[i]))
            {
                i++;
            }
            sds_t *name = lu_sds_new(arena, src + start, i - start);
            if (name == NULL)
            {
                snprintf(err, errcap, "out of memory");
                return -1;
            }
            tok.type = TK_NAME;
            tok.str = name;
            for (int k = 0; lu_keywords[k].name != NULL; k++)
            {
                if (strlen(lu_keywords[k].name) == name->len &&
                    memcmp(lu_keywords[k].name, name->buf, name->len) == 0)
                {
                    tok.type = TK_KW;
                    tok.sub = lu_keywords[k].kw;
                    break;
                }
            }
            if (tokvec_push(out, &tok) != 0)
            {
                snprintf(err, errcap, "out of memory");
                return -1;
            }
            continue;
        }
        if ((c >= '0' && c <= '9') || (c == '.' && i + 1 < len && src[i + 1] >= '0' && src[i + 1] <= '9'))
        {
            size_t start = i;
            if (c == '0' && i + 1 < len && (src[i + 1] == 'x' || src[i + 1] == 'X'))
            {
                i += 2;
                while (i < len && lu_hexval((unsigned char)src[i]) >= 0)
                {
                    i++;
                }
            }
            else
            {
                while (i < len && ((src[i] >= '0' && src[i] <= '9') || src[i] == '.'))
                {
                    i++;
                }
                if (i < len && (src[i] == 'e' || src[i] == 'E'))
                {
                    i++;
                    if (i < len && (src[i] == '+' || src[i] == '-'))
                    {
                        i++;
                    }
                    while (i < len && src[i] >= '0' && src[i] <= '9')
                    {
                        i++;
                    }
                }
            }
            size_t nlen = i - start;
            char *tmp = (char *)malloc(nlen + 1);
            if (tmp == NULL)
            {
                snprintf(err, errcap, "out of memory");
                return -1;
            }
            memcpy(tmp, src + start, nlen);
            tmp[nlen] = '\0';
            char *endp = NULL;
            if (nlen >= 2 && tmp[0] == '0' && (tmp[1] == 'x' || tmp[1] == 'X'))
            {
                unsigned long long hv = strtoull(tmp, &endp, 16);
                tok.num = (double)hv;
            }
            else
            {
                tok.num = strtod(tmp, &endp);
            }
            int bad = !(endp != NULL && *endp == '\0');
            free(tmp);
            if (bad)
            {
                snprintf(err, errcap, "malformed number near line %d", line);
                return -1;
            }
            tok.type = TK_NUM;
            if (tokvec_push(out, &tok) != 0)
            {
                snprintf(err, errcap, "out of memory");
                return -1;
            }
            continue;
        }
        if (c == '"' || c == '\'')
        {
            int quote = c;
            i++;
            size_t cap = 64, blen = 0;
            char *buf = (char *)malloc(cap);
            if (buf == NULL)
            {
                snprintf(err, errcap, "out of memory");
                return -1;
            }
            int closed = 0;
            while (i < len)
            {
                unsigned char ch = (unsigned char)src[i];
                if (ch == quote)
                {
                    i++;
                    closed = 1;
                    break;
                }
                if (ch == '\n')
                {
                    line++;
                }
                unsigned char outch = ch;
                i++;
                if (ch == '\\')
                {
                    if (i >= len)
                    {
                        break;
                    }
                    unsigned char e = (unsigned char)src[i++];
                    switch (e)
                    {
                    case 'n':
                        outch = '\n';
                        break;
                    case 'r':
                        outch = '\r';
                        break;
                    case 't':
                        outch = '\t';
                        break;
                    case 'a':
                        outch = '\a';
                        break;
                    case 'b':
                        outch = '\b';
                        break;
                    case 'f':
                        outch = '\f';
                        break;
                    case 'v':
                        outch = '\v';
                        break;
                    case '\\':
                        outch = '\\';
                        break;
                    case '"':
                        outch = '"';
                        break;
                    case '\'':
                        outch = '\'';
                        break;
                    case '\n':
                        outch = '\n';
                        break;
                    case 'x':
                    {
                        int h1 = i < len ? lu_hexval((unsigned char)src[i]) : -1;
                        int h2 = i + 1 < len ? lu_hexval((unsigned char)src[i + 1]) : -1;
                        if (h1 >= 0 && h2 >= 0)
                        {
                            outch = (unsigned char)(h1 * 16 + h2);
                            i += 2;
                        }
                        else
                        {
                            outch = 'x';
                        }
                        break;
                    }
                    default:
                        if (e >= '0' && e <= '9')
                        {
                            int v = e - '0';
                            for (int k = 0; k < 2 && i < len && src[i] >= '0' && src[i] <= '9'; k++)
                            {
                                v = v * 10 + (src[i] - '0');
                                i++;
                            }
                            outch = (unsigned char)v;
                        }
                        else
                        {
                            outch = e;
                        }
                        break;
                    }
                }
                if (blen + 2 > cap)
                {
                    cap *= 2;
                    char *nb = (char *)realloc(buf, cap);
                    if (nb == NULL)
                    {
                        free(buf);
                        snprintf(err, errcap, "out of memory");
                        return -1;
                    }
                    buf = nb;
                }
                buf[blen++] = (char)outch;
            }
            if (!closed)
            {
                free(buf);
                snprintf(err, errcap, "unfinished string near line %d", tok.line);
                return -1;
            }
            tok.type = TK_STR;
            tok.str = lu_sds_new(arena, buf, blen);
            free(buf);
            if (tok.str == NULL || tokvec_push(out, &tok) != 0)
            {
                snprintf(err, errcap, "out of memory");
                return -1;
            }
            continue;
        }
        /* 运算符 */
        tok.type = TK_OP;
        int matched = 1;
        if (c == '.' && i + 2 < len && src[i + 1] == '.' && src[i + 2] == '.')
        {
            tok.sub = OP_ELLIPSIS;
            i += 3;
        }
        else if (c == '.')
        {
            if (i + 1 < len && src[i + 1] == '.')
            {
                tok.sub = OP_CONCAT;
                i += 2;
            }
            else
            {
                tok.sub = OP_DOT;
                i++;
            }
        }
        else if (c == '=' && i + 1 < len && src[i + 1] == '=')
        {
            tok.sub = OP_EQ;
            i += 2;
        }
        else if (c == '~' && i + 1 < len && src[i + 1] == '=')
        {
            tok.sub = OP_NE;
            i += 2;
        }
        else if (c == '<' && i + 1 < len && src[i + 1] == '=')
        {
            tok.sub = OP_LE;
            i += 2;
        }
        else if (c == '>' && i + 1 < len && src[i + 1] == '=')
        {
            tok.sub = OP_GE;
            i += 2;
        }
        else
        {
            switch (c)
            {
            case '+':
                tok.sub = OP_ADD;
                break;
            case '-':
                tok.sub = OP_SUB;
                break;
            case '*':
                tok.sub = OP_MUL;
                break;
            case '/':
                tok.sub = OP_DIV;
                break;
            case '%':
                tok.sub = OP_MOD;
                break;
            case '^':
                tok.sub = OP_POW;
                break;
            case '<':
                tok.sub = OP_LT;
                break;
            case '>':
                tok.sub = OP_GT;
                break;
            case '=':
                tok.sub = OP_ASSIGN;
                break;
            case '(':
                tok.sub = OP_LPAREN;
                break;
            case ')':
                tok.sub = OP_RPAREN;
                break;
            case '{':
                tok.sub = OP_LBRACE;
                break;
            case '}':
                tok.sub = OP_RBRACE;
                break;
            case '[':
                tok.sub = OP_LBRACKET;
                break;
            case ']':
                tok.sub = OP_RBRACKET;
                break;
            case ';':
                tok.sub = OP_SEMI;
                break;
            case ',':
                tok.sub = OP_COMMA;
                break;
            case ':':
                tok.sub = OP_COLON;
                break;
            case '#':
                tok.sub = OP_HASH;
                break;
            default:
                matched = 0;
                break;
            }
            i++;
        }
        if (!matched)
        {
            snprintf(err, errcap, "unexpected symbol near line %d", line);
            return -1;
        }
        if (tokvec_push(out, &tok) != 0)
        {
            snprintf(err, errcap, "out of memory");
            return -1;
        }
    }
    lu_token_t eof;
    memset(&eof, 0, sizeof(eof));
    eof.type = TK_EOF;
    eof.line = line;
    if (tokvec_push(out, &eof) != 0)
    {
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    return 0;
}

/* ============================================================
 * AST
 * ============================================================ */

typedef struct lu_expr lu_expr_t;
typedef struct lu_stmt lu_stmt_t;
typedef struct lu_block lu_block_t;
typedef struct lu_scope lu_scope_t;
typedef struct lu_table lu_table_t;
typedef struct lu_func lu_func_t;
typedef struct lu_ctx lu_ctx_t;
typedef struct lu_value lu_value_t;

typedef struct lu_expr_list
{
    lu_expr_t **items;
    int len;
    int cap;
} lu_expr_list_t;

enum
{
    EX_NIL = 0,
    EX_BOOL,
    EX_NUM,
    EX_STR,
    EX_VAR,
    EX_INDEX,
    EX_FIELD,
    EX_CALL,
    EX_METHOD,
    EX_BINARY,
    EX_UNARY,
    EX_TABLE,
    EX_FUNC
};

struct lu_expr
{
    int kind;
    int line;
    union
    {
        int b;
        double num;
        sds_t *str;
        sds_t *name;
        struct
        {
            lu_expr_t *obj;
            lu_expr_t *key;
        } index;
        struct
        {
            lu_expr_t *obj;
            sds_t *name;
        } field;
        struct
        {
            lu_expr_t *callee;
            lu_expr_list_t args;
        } call;
        struct
        {
            lu_expr_t *obj;
            sds_t *method;
            lu_expr_list_t args;
        } method;
        struct
        {
            int op;
            lu_expr_t *l;
            lu_expr_t *r;
        } bin;
        struct
        {
            int op;
            lu_expr_t *e;
        } un;
        struct
        {
            lu_expr_t **keys;
            lu_expr_t **vals;
            int n;
        } table;
        struct
        {
            sds_t **params;
            int nparams;
            lu_block_t *body;
        } func;
    } u;
};

struct lu_block
{
    lu_stmt_t **stmts;
    int len;
    int cap;
};

enum
{
    ST_RETURN = 0,
    ST_LOCAL,
    ST_ASSIGN,
    ST_IF,
    ST_WHILE,
    ST_REPEAT,
    ST_FORNUM,
    ST_FORIN,
    ST_CALL,
    ST_BREAK,
    ST_DO
};

typedef struct lu_branch
{
    lu_expr_t *cond;
    lu_block_t *body;
} lu_branch_t;

struct lu_stmt
{
    int kind;
    int line;
    union
    {
        lu_expr_list_t exprs;
        struct
        {
            sds_t **names;
            int nnames;
            lu_expr_list_t values;
        } local;
        struct
        {
            lu_expr_list_t targets;
            lu_expr_list_t values;
        } assign;
        struct
        {
            lu_branch_t *branches;
            int nb;
            lu_block_t *elsebody;
        } ifs;
        struct
        {
            lu_expr_t *cond;
            lu_block_t *body;
        } while_;
        struct
        {
            lu_block_t *body;
            lu_expr_t *cond;
        } repeat_;
        struct
        {
            sds_t *var;
            lu_expr_t *start;
            lu_expr_t *stop;
            lu_expr_t *step;
            lu_block_t *body;
        } fornum;
        struct
        {
            sds_t **names;
            int nnames;
            lu_expr_t *iter;
            lu_block_t *body;
        } forin;
        struct
        {
            lu_expr_t *call;
        } call;
    } u;
};

/* ============================================================
 * 值、表、作用域、函数
 * ============================================================ */

enum
{
    V_NIL = 0,
    V_BOOL,
    V_NUM,
    V_STR,
    V_TABLE,
    V_FUNC,
    V_ERROR
};

struct lu_value
{
    int type;
    union
    {
        int b;
        double num;
        sds_t *str;
        lu_table_t *tbl;
        lu_func_t *fn;
    } u;
};

struct lu_table
{
    lu_value_t *arr;
    int alen;
    int acap;
    sds_t **hkeys;
    lu_value_t *hvals;
    int hlen;
    int hcap;
};

struct lu_scope
{
    lu_scope_t *parent;
    struct
    {
        sds_t *name;
        lu_value_t val;
    } *vars;
    int len;
    int cap;
};

typedef lu_value_t (*lu_builtin_fn)(lu_ctx_t *ctx, const sds_t *bname, lu_value_t *args, int nargs);

struct lu_func
{
    int kind; /* 0 builtin, 1 user */
    sds_t *name;
    lu_builtin_fn builtin;
    sds_t **params;
    int nparams;
    lu_block_t *body;
    lu_scope_t *def_scope;
};

enum
{
    LU_OK = 0,
    LU_RETURN,
    LU_BREAK,
    LU_ERROR
};

struct lu_ctx
{
    cache_server_t *s;
    cache_client_t *caller;
    cache_client_t fake;
    int fake_inited;
    lu_arena_t arena;
    lu_scope_t *globals;
    lu_scope_t *scope;
    int status;
    lu_value_t ret;
    sds_t *errmsg;
    sds_t *script_sha;
    int call_depth;
};

static lu_value_t lu_v_nil(void)
{
    lu_value_t v;
    memset(&v, 0, sizeof(v));
    v.type = V_NIL;
    return v;
}

static lu_value_t lu_v_bool(int b)
{
    lu_value_t v;
    memset(&v, 0, sizeof(v));
    v.type = V_BOOL;
    v.u.b = b ? 1 : 0;
    return v;
}

static lu_value_t lu_v_num(double n)
{
    lu_value_t v;
    memset(&v, 0, sizeof(v));
    v.type = V_NUM;
    v.u.num = n;
    return v;
}

static lu_value_t lu_v_str(sds_t *s)
{
    lu_value_t v;
    memset(&v, 0, sizeof(v));
    v.type = V_STR;
    v.u.str = s;
    return v;
}

static lu_value_t lu_v_tbl(lu_table_t *t)
{
    lu_value_t v;
    memset(&v, 0, sizeof(v));
    v.type = V_TABLE;
    v.u.tbl = t;
    return v;
}

static lu_value_t lu_v_fn(lu_func_t *f)
{
    lu_value_t v;
    memset(&v, 0, sizeof(v));
    v.type = V_FUNC;
    v.u.fn = f;
    return v;
}

static lu_value_t lu_v_err(sds_t *s)
{
    lu_value_t v;
    memset(&v, 0, sizeof(v));
    v.type = V_ERROR;
    v.u.str = s;
    return v;
}

static const char *lu_type_name(const lu_value_t *v)
{
    switch (v->type)
    {
    case V_NIL:
        return "nil";
    case V_BOOL:
        return "boolean";
    case V_NUM:
        return "number";
    case V_STR:
        return "string";
    case V_TABLE:
        return "table";
    case V_FUNC:
        return "function";
    case V_ERROR:
        return "string";
    default:
        return "nil";
    }
}

static int lu_truthy(const lu_value_t *v)
{
    if (v->type == V_NIL)
    {
        return 0;
    }
    if (v->type == V_BOOL && !v->u.b)
    {
        return 0;
    }
    return 1;
}

static void lu_set_error(lu_ctx_t *ctx, const char *fmt, ...)
{
    if (ctx->status == LU_ERROR && ctx->errmsg != NULL)
    {
        return;
    }
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    ctx->errmsg = lu_sds_from_cstr(&ctx->arena, buf);
    ctx->status = LU_ERROR;
}

static lu_table_t *lu_table_new(lu_ctx_t *ctx)
{
    return (lu_table_t *)lu_alloc(&ctx->arena, sizeof(lu_table_t));
}

static int lu_table_array_set(lu_ctx_t *ctx, lu_table_t *t, int idx, lu_value_t val)
{
    if (idx < 1 || idx > 10000000)
    {
        lu_set_error(ctx, "table index out of range");
        return 0;
    }
    if (idx > t->acap)
    {
        int ncap = t->acap == 0 ? 8 : t->acap;
        while (ncap < idx)
        {
            ncap *= 2;
        }
        lu_value_t *na = (lu_value_t *)lu_grow(&ctx->arena, t->arr,
                                               (size_t)t->acap * sizeof(lu_value_t),
                                               (size_t)ncap * sizeof(lu_value_t));
        if (na == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return 0;
        }
        t->arr = na;
        t->acap = ncap;
    }
    if (idx > t->alen)
    {
        t->alen = idx;
    }
    t->arr[idx - 1] = val;
    while (t->alen > 0 && t->arr[t->alen - 1].type == V_NIL)
    {
        t->alen--;
    }
    return 1;
}

static int lu_table_hash_find(lu_table_t *t, const sds_t *key)
{
    for (int i = 0; i < t->hlen; i++)
    {
        if (sds_eq(t->hkeys[i], key))
        {
            return i;
        }
    }
    return -1;
}

static int lu_table_hash_set(lu_ctx_t *ctx, lu_table_t *t, sds_t *key, lu_value_t val)
{
    int pos = lu_table_hash_find(t, key);
    if (pos >= 0)
    {
        if (val.type == V_NIL)
        {
            for (int i = pos; i + 1 < t->hlen; i++)
            {
                t->hkeys[i] = t->hkeys[i + 1];
                t->hvals[i] = t->hvals[i + 1];
            }
            t->hlen--;
        }
        else
        {
            t->hvals[pos] = val;
        }
        return 1;
    }
    if (val.type == V_NIL)
    {
        return 1;
    }
    if (t->hlen >= t->hcap)
    {
        int ncap = t->hcap == 0 ? 8 : t->hcap * 2;
        sds_t **nk = (sds_t **)lu_grow(&ctx->arena, t->hkeys,
                                        (size_t)t->hcap * sizeof(sds_t *),
                                        (size_t)ncap * sizeof(sds_t *));
        if (nk == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return 0;
        }
        t->hkeys = nk;
        lu_value_t *nv = (lu_value_t *)lu_grow(&ctx->arena, t->hvals,
                                               (size_t)t->hcap * sizeof(lu_value_t),
                                               (size_t)ncap * sizeof(lu_value_t));
        if (nv == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return 0;
        }
        t->hvals = nv;
        t->hcap = ncap;
    }
    t->hkeys[t->hlen] = key;
    t->hvals[t->hlen] = val;
    t->hlen++;
    return 1;
}

static sds_t *lu_value_to_str_sds(lu_ctx_t *ctx, const lu_value_t *v);

static sds_t *lu_key_to_sds(lu_ctx_t *ctx, const lu_value_t *key)
{
    if (key->type == V_STR)
    {
        return key->u.str;
    }
    if (key->type == V_NUM)
    {
        return lu_value_to_str_sds(ctx, key);
    }
    return NULL;
}

static int lu_int_index(const lu_value_t *v, int *idx)
{
    if (v->type != V_NUM)
    {
        return 0;
    }
    double n = v->u.num;
    if (isfinite(n) && n == floor(n) && n >= 1.0 && n <= 10000000.0)
    {
        *idx = (int)n;
        return 1;
    }
    return 0;
}

static lu_value_t lu_table_get(lu_ctx_t *ctx, lu_table_t *t, const lu_value_t *key)
{
    int idx;
    if (lu_int_index(key, &idx))
    {
        if (idx <= t->alen)
        {
            return t->arr[idx - 1];
        }
        return lu_v_nil();
    }
    sds_t *ks = lu_key_to_sds(ctx, key);
    if (ks == NULL)
    {
        return lu_v_nil();
    }
    int pos = lu_table_hash_find(t, ks);
    if (pos >= 0)
    {
        return t->hvals[pos];
    }
    return lu_v_nil();
}

static int lu_table_set(lu_ctx_t *ctx, lu_table_t *t, const lu_value_t *key, lu_value_t val)
{
    int idx;
    if (lu_int_index(key, &idx))
    {
        return lu_table_array_set(ctx, t, idx, val);
    }
    sds_t *ks = lu_key_to_sds(ctx, key);
    if (ks == NULL)
    {
        lu_set_error(ctx, "table index is nil");
        return 0;
    }
    sds_t *owned = lu_sds_dup(&ctx->arena, ks);
    if (owned == NULL)
    {
        lu_set_error(ctx, "out of memory");
        return 0;
    }
    return lu_table_hash_set(ctx, t, owned, val);
}

static lu_scope_t *lu_scope_new(lu_ctx_t *ctx, lu_scope_t *parent)
{
    lu_scope_t *sc = (lu_scope_t *)lu_alloc(&ctx->arena, sizeof(lu_scope_t));
    if (sc != NULL)
    {
        sc->parent = parent;
    }
    return sc;
}

static int lu_scope_define(lu_ctx_t *ctx, lu_scope_t *sc, sds_t *name, lu_value_t val)
{
    if (sc->len >= sc->cap)
    {
        int ncap = sc->cap == 0 ? 8 : sc->cap * 2;
        void *nv = lu_grow(&ctx->arena, sc->vars,
                           (size_t)sc->cap * sizeof(*sc->vars),
                           (size_t)ncap * sizeof(*sc->vars));
        if (nv == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return 0;
        }
        sc->vars = nv;
        sc->cap = ncap;
    }
    sc->vars[sc->len].name = name;
    sc->vars[sc->len].val = val;
    sc->len++;
    return 1;
}

static int lu_scope_find(lu_scope_t *sc, const sds_t *name, lu_value_t *out)
{
    for (lu_scope_t *cur = sc; cur != NULL; cur = cur->parent)
    {
        for (int i = cur->len - 1; i >= 0; i--)
        {
            if (sds_eq(cur->vars[i].name, name))
            {
                if (out != NULL)
                {
                    *out = cur->vars[i].val;
                }
                return 1;
            }
        }
    }
    return 0;
}

static lu_value_t lu_scope_get(lu_ctx_t *ctx, sds_t *name)
{
    lu_value_t v;
    if (lu_scope_find(ctx->scope, name, &v))
    {
        return v;
    }
    return lu_v_nil();
}

static int lu_scope_assign(lu_ctx_t *ctx, sds_t *name, lu_value_t val)
{
    for (lu_scope_t *cur = ctx->scope; cur != NULL; cur = cur->parent)
    {
        for (int i = cur->len - 1; i >= 0; i--)
        {
            if (sds_eq(cur->vars[i].name, name))
            {
                cur->vars[i].val = val;
                return 1;
            }
        }
    }
    if (ctx->globals != NULL)
    {
        for (int i = ctx->globals->len - 1; i >= 0; i--)
        {
            if (sds_eq(ctx->globals->vars[i].name, name))
            {
                ctx->globals->vars[i].val = val;
                return 1;
            }
        }
        return lu_scope_define(ctx, ctx->globals, name, val);
    }
    return 1;
}

/* 数字/值转字符串 */
static sds_t *lu_num_to_sds(lu_ctx_t *ctx, double n)
{
    char buf[64];
    cache_d2string(buf, sizeof(buf), n);
    return lu_sds_from_cstr(&ctx->arena, buf);
}

static sds_t *lu_value_to_str_sds(lu_ctx_t *ctx, const lu_value_t *v)
{
    switch (v->type)
    {
    case V_NIL:
        return lu_sds_from_cstr(&ctx->arena, "nil");
    case V_BOOL:
        return lu_sds_from_cstr(&ctx->arena, v->u.b ? "true" : "false");
    case V_NUM:
        return lu_num_to_sds(ctx, v->u.num);
    case V_STR:
    case V_ERROR:
        return v->u.str;
    case V_TABLE:
        return lu_sds_from_cstr(&ctx->arena, "table");
    case V_FUNC:
        return lu_sds_from_cstr(&ctx->arena, "function");
    default:
        return lu_sds_from_cstr(&ctx->arena, "nil");
    }
}

/* ============================================================
 * 解析器
 * ============================================================ */

typedef struct lu_parser
{
    lu_token_t *toks;
    int ntoks;
    int pos;
    lu_arena_t *arena;
    char err[256];
    int failed;
} lu_parser_t;

static lu_token_t *lu_pcur(lu_parser_t *p)
{
    if (p->pos >= p->ntoks)
    {
        return &p->toks[p->ntoks - 1];
    }
    return &p->toks[p->pos];
}

static lu_token_t *lu_ppeek(lu_parser_t *p, int k)
{
    int idx = p->pos + k;
    if (idx >= p->ntoks)
    {
        idx = p->ntoks - 1;
    }
    return &p->toks[idx];
}

static void lu_padvance(lu_parser_t *p)
{
    if (p->pos < p->ntoks - 1)
    {
        p->pos++;
    }
}

static void lu_perr(lu_parser_t *p, const char *fmt, ...)
{
    if (p->failed)
    {
        return;
    }
    char buf[240];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    snprintf(p->err, sizeof(p->err), "user_script:%d: %s", lu_pcur(p)->line, buf);
    p->failed = 1;
}

static int lu_pcheck_op(lu_parser_t *p, int op)
{
    lu_token_t *t = lu_pcur(p);
    return t->type == TK_OP && t->sub == op;
}

static int lu_pcheck_kw(lu_parser_t *p, int kw)
{
    lu_token_t *t = lu_pcur(p);
    return t->type == TK_KW && t->sub == kw;
}

static int lu_paccept_op(lu_parser_t *p, int op)
{
    if (lu_pcheck_op(p, op))
    {
        lu_padvance(p);
        return 1;
    }
    return 0;
}

static int lu_paccept_kw(lu_parser_t *p, int kw)
{
    if (lu_pcheck_kw(p, kw))
    {
        lu_padvance(p);
        return 1;
    }
    return 0;
}

static int lu_pexpect_op(lu_parser_t *p, int op, const char *what)
{
    if (lu_paccept_op(p, op))
    {
        return 1;
    }
    lu_perr(p, "'%s' expected", what);
    return 0;
}

static int lu_pexpect_kw(lu_parser_t *p, int kw, const char *what)
{
    if (lu_paccept_kw(p, kw))
    {
        return 1;
    }
    lu_perr(p, "'%s' expected", what);
    return 0;
}

static int lu_pexpect_name(lu_parser_t *p, sds_t **out)
{
    if (lu_pcur(p)->type == TK_NAME)
    {
        *out = lu_pcur(p)->str;
        lu_padvance(p);
        return 1;
    }
    lu_perr(p, "<name> expected");
    return 0;
}

static lu_expr_t *lu_new_expr(lu_parser_t *p, int kind)
{
    lu_expr_t *e = (lu_expr_t *)lu_alloc(p->arena, sizeof(lu_expr_t));
    if (e == NULL)
    {
        lu_perr(p, "out of memory");
        return NULL;
    }
    e->kind = kind;
    e->line = lu_pcur(p)->line;
    return e;
}

static lu_stmt_t *lu_new_stmt(lu_parser_t *p, int kind)
{
    lu_stmt_t *s = (lu_stmt_t *)lu_alloc(p->arena, sizeof(lu_stmt_t));
    if (s == NULL)
    {
        lu_perr(p, "out of memory");
        return NULL;
    }
    s->kind = kind;
    s->line = lu_pcur(p)->line;
    return s;
}

static void lu_elist_push(lu_parser_t *p, lu_expr_list_t *l, lu_expr_t *e)
{
    if (l->len >= l->cap)
    {
        int ncap = l->cap == 0 ? 4 : l->cap * 2;
        lu_expr_t **ni = (lu_expr_t **)lu_grow(p->arena, l->items,
                                                (size_t)l->cap * sizeof(lu_expr_t *),
                                                (size_t)ncap * sizeof(lu_expr_t *));
        if (ni == NULL)
        {
            lu_perr(p, "out of memory");
            return;
        }
        l->items = ni;
        l->cap = ncap;
    }
    l->items[l->len++] = e;
}

static void lu_block_push(lu_parser_t *p, lu_block_t *b, lu_stmt_t *s)
{
    if (b->len >= b->cap)
    {
        int ncap = b->cap == 0 ? 8 : b->cap * 2;
        lu_stmt_t **ni = (lu_stmt_t **)lu_grow(p->arena, b->stmts,
                                               (size_t)b->cap * sizeof(lu_stmt_t *),
                                               (size_t)ncap * sizeof(lu_stmt_t *));
        if (ni == NULL)
        {
            lu_perr(p, "out of memory");
            return;
        }
        b->stmts = ni;
        b->cap = ncap;
    }
    b->stmts[b->len++] = s;
}

static lu_expr_t *lu_parse_expr(lu_parser_t *p);
static lu_block_t *lu_parse_block(lu_parser_t *p);
static lu_expr_t *lu_parse_suffixed(lu_parser_t *p);
static lu_expr_t *lu_parse_unary(lu_parser_t *p);

static int lu_parse_args(lu_parser_t *p, lu_expr_list_t *args)
{
    memset(args, 0, sizeof(*args));
    if (!lu_pexpect_op(p, OP_LPAREN, "("))
    {
        return 0;
    }
    if (!lu_pcheck_op(p, OP_RPAREN))
    {
        for (;;)
        {
            lu_expr_t *e = lu_parse_expr(p);
            if (p->failed)
            {
                return 0;
            }
            lu_elist_push(p, args, e);
            if (!lu_paccept_op(p, OP_COMMA))
            {
                break;
            }
        }
    }
    return lu_pexpect_op(p, OP_RPAREN, ")");
}

static lu_expr_t *lu_parse_funcbody(lu_parser_t *p, int line)
{
    if (!lu_pexpect_op(p, OP_LPAREN, "("))
    {
        return NULL;
    }
    sds_t *params[64];
    int nparams = 0;
    if (!lu_pcheck_op(p, OP_RPAREN))
    {
        for (;;)
        {
            if (p->failed)
            {
                return NULL;
            }
            sds_t *nm = NULL;
            if (lu_pcheck_op(p, OP_ELLIPSIS))
            {
                lu_padvance(p);
                /* 省略可变参数支持：忽略 ... 参数 */
                break;
            }
            if (!lu_pexpect_name(p, &nm))
            {
                return NULL;
            }
            if (nparams >= 64)
            {
                lu_perr(p, "too many parameters");
                return NULL;
            }
            params[nparams++] = nm;
            if (!lu_paccept_op(p, OP_COMMA))
            {
                break;
            }
        }
    }
    if (!lu_pexpect_op(p, OP_RPAREN, ")"))
    {
        return NULL;
    }
    lu_block_t *body = lu_parse_block(p);
    if (p->failed || !lu_pexpect_kw(p, KW_END, "end"))
    {
        return NULL;
    }
    lu_expr_t *e = lu_new_expr(p, EX_FUNC);
    if (e == NULL)
    {
        return NULL;
    }
    e->line = line;
    if (nparams > 0)
    {
        e->u.func.params = (sds_t **)lu_alloc(p->arena, (size_t)nparams * sizeof(sds_t *));
        if (e->u.func.params == NULL)
        {
            lu_perr(p, "out of memory");
            return NULL;
        }
        memcpy(e->u.func.params, params, (size_t)nparams * sizeof(sds_t *));
    }
    e->u.func.nparams = nparams;
    e->u.func.body = body;
    return e;
}

static lu_expr_t *lu_parse_table(lu_parser_t *p)
{
    int line = lu_pcur(p)->line;
    lu_padvance(p); /* { */
    lu_expr_t *keys[256];
    lu_expr_t *vals[256];
    int n = 0;
    while (!p->failed && !lu_pcheck_op(p, OP_RBRACE) && lu_pcur(p)->type != TK_EOF)
    {
        if (n >= 256)
        {
            lu_perr(p, "table constructor too large");
            return NULL;
        }
        lu_expr_t *key = NULL;
        lu_expr_t *val = NULL;
        if (lu_paccept_op(p, OP_LBRACKET))
        {
            key = lu_parse_expr(p);
            if (p->failed || !lu_pexpect_op(p, OP_RBRACKET, "]") ||
                !lu_pexpect_op(p, OP_ASSIGN, "="))
            {
                return NULL;
            }
            val = lu_parse_expr(p);
        }
        else if (lu_pcur(p)->type == TK_NAME && lu_ppeek(p, 1)->type == TK_OP &&
                 lu_ppeek(p, 1)->sub == OP_ASSIGN)
        {
            sds_t *nm = lu_pcur(p)->str;
            lu_padvance(p);
            lu_padvance(p);
            key = lu_new_expr(p, EX_STR);
            if (key == NULL)
            {
                return NULL;
            }
            key->u.str = nm;
            val = lu_parse_expr(p);
        }
        else
        {
            val = lu_parse_expr(p);
        }
        if (p->failed)
        {
            return NULL;
        }
        keys[n] = key;
        vals[n] = val;
        n++;
        if (!lu_paccept_op(p, OP_COMMA) && !lu_paccept_op(p, OP_SEMI))
        {
            break;
        }
    }
    if (p->failed || !lu_pexpect_op(p, OP_RBRACE, "}"))
    {
        return NULL;
    }
    lu_expr_t *e = lu_new_expr(p, EX_TABLE);
    if (e == NULL)
    {
        return NULL;
    }
    e->line = line;
    e->u.table.n = n;
    if (n > 0)
    {
        e->u.table.keys = (lu_expr_t **)lu_alloc(p->arena, (size_t)n * sizeof(lu_expr_t *));
        e->u.table.vals = (lu_expr_t **)lu_alloc(p->arena, (size_t)n * sizeof(lu_expr_t *));
        if (e->u.table.keys == NULL || e->u.table.vals == NULL)
        {
            lu_perr(p, "out of memory");
            return NULL;
        }
        for (int i = 0; i < n; i++)
        {
            e->u.table.keys[i] = keys[i];
            e->u.table.vals[i] = vals[i];
        }
    }
    return e;
}

static lu_expr_t *lu_parse_primary(lu_parser_t *p)
{
    lu_token_t *t = lu_pcur(p);
    lu_expr_t *e = NULL;
    if (t->type == TK_KW && t->sub == KW_NIL)
    {
        e = lu_new_expr(p, EX_NIL);
        lu_padvance(p);
        return e;
    }
    if (t->type == TK_KW && (t->sub == KW_TRUE || t->sub == KW_FALSE))
    {
        e = lu_new_expr(p, EX_BOOL);
        if (e != NULL)
        {
            e->u.b = (t->sub == KW_TRUE);
        }
        lu_padvance(p);
        return e;
    }
    if (t->type == TK_NUM)
    {
        e = lu_new_expr(p, EX_NUM);
        if (e != NULL)
        {
            e->u.num = t->num;
        }
        lu_padvance(p);
        return e;
    }
    if (t->type == TK_STR)
    {
        e = lu_new_expr(p, EX_STR);
        if (e != NULL)
        {
            e->u.str = t->str;
        }
        lu_padvance(p);
        return e;
    }
    if (t->type == TK_NAME)
    {
        e = lu_new_expr(p, EX_VAR);
        if (e != NULL)
        {
            e->u.name = t->str;
        }
        lu_padvance(p);
        return e;
    }
    if (t->type == TK_KW && t->sub == KW_FUNCTION)
    {
        int line = t->line;
        lu_padvance(p);
        return lu_parse_funcbody(p, line);
    }
    if (lu_paccept_op(p, OP_LPAREN))
    {
        e = lu_parse_expr(p);
        if (!p->failed)
        {
            lu_pexpect_op(p, OP_RPAREN, ")");
        }
        return e;
    }
    if (lu_pcheck_op(p, OP_LBRACE))
    {
        return lu_parse_table(p);
    }
    if (lu_pcheck_op(p, OP_ELLIPSIS))
    {
        lu_perr(p, "vararg '...' is not supported");
        return NULL;
    }
    lu_perr(p, "unexpected symbol near line %d", t->line);
    return NULL;
}

static lu_expr_t *lu_parse_suffixed(lu_parser_t *p)
{
    lu_expr_t *e = lu_parse_primary(p);
    if (e == NULL)
    {
        return NULL;
    }
    while (!p->failed)
    {
        if (lu_paccept_op(p, OP_LBRACKET))
        {
            lu_expr_t *key = lu_parse_expr(p);
            if (p->failed || !lu_pexpect_op(p, OP_RBRACKET, "]"))
            {
                return NULL;
            }
            lu_expr_t *ne = lu_new_expr(p, EX_INDEX);
            if (ne == NULL)
            {
                return NULL;
            }
            ne->u.index.obj = e;
            ne->u.index.key = key;
            e = ne;
        }
        else if (lu_paccept_op(p, OP_DOT))
        {
            sds_t *nm = NULL;
            if (!lu_pexpect_name(p, &nm))
            {
                return NULL;
            }
            lu_expr_t *ne = lu_new_expr(p, EX_FIELD);
            if (ne == NULL)
            {
                return NULL;
            }
            ne->u.field.name = nm;
            ne->u.field.obj = e;
            e = ne;
        }
        else if (lu_paccept_op(p, OP_COLON))
        {
            sds_t *nm = NULL;
            if (!lu_pexpect_name(p, &nm))
            {
                return NULL;
            }
            lu_expr_list_t args;
            if (!lu_parse_args(p, &args))
            {
                return NULL;
            }
            lu_expr_t *ne = lu_new_expr(p, EX_METHOD);
            if (ne == NULL)
            {
                return NULL;
            }
            ne->u.method.obj = e;
            ne->u.method.method = nm;
            ne->u.method.args = args;
            e = ne;
        }
        else if (lu_pcheck_op(p, OP_LPAREN) || p->toks[p->pos].type == TK_STR ||
                 lu_pcheck_op(p, OP_LBRACE))
        {
            lu_expr_list_t args;
            if (lu_pcheck_op(p, OP_LPAREN))
            {
                if (!lu_parse_args(p, &args))
                {
                    return NULL;
                }
            }
            else
            {
                memset(&args, 0, sizeof(args));
                lu_expr_t *a = (p->toks[p->pos].type == TK_STR) ? lu_parse_primary(p)
                                                                 : lu_parse_table(p);
                if (a == NULL)
                {
                    return NULL;
                }
                lu_elist_push(p, &args, a);
            }
            lu_expr_t *ne = lu_new_expr(p, EX_CALL);
            if (ne == NULL)
            {
                return NULL;
            }
            ne->u.call.callee = e;
            ne->u.call.args = args;
            e = ne;
        }
        else
        {
            break;
        }
    }
    return e;
}

static lu_expr_t *lu_parse_power(lu_parser_t *p)
{
    lu_expr_t *e = lu_parse_suffixed(p);
    if (e != NULL && !p->failed && lu_paccept_op(p, OP_POW))
    {
        lu_expr_t *r = lu_parse_unary(p); /* 前置声明见下 */
        if (r == NULL)
        {
            return NULL;
        }
        lu_expr_t *ne = lu_new_expr(p, EX_BINARY);
        if (ne == NULL)
        {
            return NULL;
        }
        ne->u.bin.op = OP_POW;
        ne->u.bin.l = e;
        ne->u.bin.r = r;
        return ne;
    }
    return e;
}

static lu_expr_t *lu_parse_unary(lu_parser_t *p);

static lu_expr_t *lu_make_bin(lu_parser_t *p, int op, lu_expr_t *l, lu_expr_t *r)
{
    lu_expr_t *e = lu_new_expr(p, EX_BINARY);
    if (e == NULL)
    {
        return NULL;
    }
    e->u.bin.op = op;
    e->u.bin.l = l;
    e->u.bin.r = r;
    return e;
}

static lu_expr_t *lu_parse_unary(lu_parser_t *p)
{
    if (lu_pcheck_op(p, OP_HASH) || lu_pcheck_op(p, OP_SUB) || lu_pcheck_kw(p, KW_NOT))
    {
        int op = lu_pcheck_kw(p, KW_NOT) ? KW_NOT : lu_pcur(p)->sub;
        lu_padvance(p);
        lu_expr_t *operand = lu_parse_unary(p);
        if (operand == NULL)
        {
            return NULL;
        }
        lu_expr_t *e = lu_new_expr(p, EX_UNARY);
        if (e == NULL)
        {
            return NULL;
        }
        e->u.un.op = op;
        e->u.un.e = operand;
        return e;
    }
    return lu_parse_power(p);
}

static lu_expr_t *lu_parse_mul(lu_parser_t *p)
{
    lu_expr_t *l = lu_parse_unary(p);
    while (l != NULL && !p->failed &&
           (lu_pcheck_op(p, OP_MUL) || lu_pcheck_op(p, OP_DIV) || lu_pcheck_op(p, OP_MOD)))
    {
        int op = lu_pcur(p)->sub;
        lu_padvance(p);
        lu_expr_t *r = lu_parse_unary(p);
        if (r == NULL)
        {
            return NULL;
        }
        l = lu_make_bin(p, op, l, r);
    }
    return l;
}

static lu_expr_t *lu_parse_add(lu_parser_t *p)
{
    lu_expr_t *l = lu_parse_mul(p);
    while (l != NULL && !p->failed && (lu_pcheck_op(p, OP_ADD) || lu_pcheck_op(p, OP_SUB)))
    {
        int op = lu_pcur(p)->sub;
        lu_padvance(p);
        lu_expr_t *r = lu_parse_mul(p);
        if (r == NULL)
        {
            return NULL;
        }
        l = lu_make_bin(p, op, l, r);
    }
    return l;
}

static lu_expr_t *lu_parse_concat(lu_parser_t *p)
{
    lu_expr_t *l = lu_parse_add(p);
    if (l != NULL && !p->failed && lu_paccept_op(p, OP_CONCAT))
    {
        lu_expr_t *r = lu_parse_concat(p);
        if (r == NULL)
        {
            return NULL;
        }
        l = lu_make_bin(p, OP_CONCAT, l, r);
    }
    return l;
}

static lu_expr_t *lu_parse_cmp(lu_parser_t *p)
{
    lu_expr_t *l = lu_parse_concat(p);
    while (l != NULL && !p->failed &&
           (lu_pcheck_op(p, OP_EQ) || lu_pcheck_op(p, OP_NE) || lu_pcheck_op(p, OP_LT) ||
            lu_pcheck_op(p, OP_LE) || lu_pcheck_op(p, OP_GT) || lu_pcheck_op(p, OP_GE)))
    {
        int op = lu_pcur(p)->sub;
        lu_padvance(p);
        lu_expr_t *r = lu_parse_concat(p);
        if (r == NULL)
        {
            return NULL;
        }
        l = lu_make_bin(p, op, l, r);
    }
    return l;
}

static lu_expr_t *lu_parse_and(lu_parser_t *p)
{
    lu_expr_t *l = lu_parse_cmp(p);
    while (l != NULL && !p->failed && lu_paccept_kw(p, KW_AND))
    {
        lu_expr_t *r = lu_parse_cmp(p);
        if (r == NULL)
        {
            return NULL;
        }
        l = lu_make_bin(p, KW_AND, l, r);
    }
    return l;
}

static lu_expr_t *lu_parse_expr(lu_parser_t *p)
{
    lu_expr_t *l = lu_parse_and(p);
    while (l != NULL && !p->failed && lu_paccept_kw(p, KW_OR))
    {
        lu_expr_t *r = lu_parse_and(p);
        if (r == NULL)
        {
            return NULL;
        }
        l = lu_make_bin(p, KW_OR, l, r);
    }
    return l;
}

static void lu_parse_exprlist(lu_parser_t *p, lu_expr_list_t *list)
{
    memset(list, 0, sizeof(*list));
    lu_expr_t *e = lu_parse_expr(p);
    if (e == NULL)
    {
        return;
    }
    lu_elist_push(p, list, e);
    while (!p->failed && lu_paccept_op(p, OP_COMMA))
    {
        e = lu_parse_expr(p);
        if (e == NULL)
        {
            return;
        }
        lu_elist_push(p, list, e);
    }
}

static lu_stmt_t *lu_parse_stmt(lu_parser_t *p)
{
    lu_token_t *t = lu_pcur(p);
    if (lu_paccept_op(p, OP_SEMI))
    {
        return NULL;
    }
    if (t->type == TK_KW)
    {
        switch (t->sub)
        {
        case KW_RETURN:
        {
            lu_stmt_t *s = lu_new_stmt(p, ST_RETURN);
            lu_padvance(p);
            if (!p->failed && !(p->toks[p->pos].type == TK_EOF || lu_pcheck_kw(p, KW_END) ||
                               lu_pcheck_kw(p, KW_ELSE) || lu_pcheck_kw(p, KW_ELSEIF) ||
                               lu_pcheck_kw(p, KW_UNTIL) || lu_pcheck_op(p, OP_SEMI)))
            {
                lu_parse_exprlist(p, &s->u.exprs);
            }
            lu_paccept_op(p, OP_SEMI);
            return s;
        }
        case KW_LOCAL:
        {
            lu_padvance(p);
            if (lu_pcheck_kw(p, KW_FUNCTION))
            {
                /* local function name(...) ... end */
                lu_padvance(p);
                sds_t *nm = NULL;
                if (!lu_pexpect_name(p, &nm))
                {
                    return NULL;
                }
                int fline = t->line;
                lu_expr_t *fn = lu_parse_funcbody(p, fline);
                if (fn == NULL)
                {
                    return NULL;
                }
                lu_stmt_t *s = lu_new_stmt(p, ST_LOCAL);
                if (s == NULL)
                {
                    return NULL;
                }
                s->u.local.names = (sds_t **)lu_alloc(p->arena, sizeof(sds_t *));
                if (s->u.local.names == NULL)
                {
                    lu_perr(p, "out of memory");
                    return NULL;
                }
                s->u.local.names[0] = nm;
                s->u.local.nnames = 1;
                s->u.local.values.items = (lu_expr_t **)lu_alloc(p->arena, sizeof(lu_expr_t *));
                if (s->u.local.values.items == NULL)
                {
                    lu_perr(p, "out of memory");
                    return NULL;
                }
                s->u.local.values.items[0] = fn;
                s->u.local.values.len = 1;
                s->u.local.values.cap = 1;
                /* 为了让函数递归可见，先定义 nil 再赋值：简化为直接局部定义 fn */
                return s;
            }
            sds_t *names[64];
            int nn = 0;
            for (;;)
            {
                sds_t *nm = NULL;
                if (!lu_pexpect_name(p, &nm))
                {
                    return NULL;
                }
                if (nn >= 64)
                {
                    lu_perr(p, "too many locals");
                    return NULL;
                }
                names[nn++] = nm;
                if (!lu_paccept_op(p, OP_COMMA))
                {
                    break;
                }
            }
            lu_stmt_t *s = lu_new_stmt(p, ST_LOCAL);
            if (s == NULL)
            {
                return NULL;
            }
            s->u.local.names = (sds_t **)lu_alloc(p->arena, (size_t)nn * sizeof(sds_t *));
            if (s->u.local.names == NULL)
            {
                lu_perr(p, "out of memory");
                return NULL;
            }
            memcpy(s->u.local.names, names, (size_t)nn * sizeof(sds_t *));
            s->u.local.nnames = nn;
            if (lu_paccept_op(p, OP_ASSIGN))
            {
                lu_parse_exprlist(p, &s->u.local.values);
            }
            return s;
        }
        case KW_IF:
        {
            lu_padvance(p);
            lu_stmt_t *s = lu_new_stmt(p, ST_IF);
            if (s == NULL)
            {
                return NULL;
            }
            lu_branch_t branches[64];
            int nb = 0;
            for (;;)
            {
                lu_expr_t *cond = lu_parse_expr(p);
                if (cond == NULL || !lu_pexpect_kw(p, KW_THEN, "then"))
                {
                    return NULL;
                }
                lu_block_t *body = lu_parse_block(p);
                if (p->failed)
                {
                    return NULL;
                }
                if (nb >= 64)
                {
                    lu_perr(p, "too many elseif");
                    return NULL;
                }
                branches[nb].cond = cond;
                branches[nb].body = body;
                nb++;
                if (!lu_paccept_kw(p, KW_ELSEIF))
                {
                    break;
                }
            }
            lu_block_t *elsebody = NULL;
            if (lu_paccept_kw(p, KW_ELSE))
            {
                elsebody = lu_parse_block(p);
                if (p->failed)
                {
                    return NULL;
                }
            }
            if (!lu_pexpect_kw(p, KW_END, "end"))
            {
                return NULL;
            }
            s->u.ifs.branches = (lu_branch_t *)lu_alloc(p->arena, (size_t)nb * sizeof(lu_branch_t));
            if (s->u.ifs.branches == NULL)
            {
                lu_perr(p, "out of memory");
                return NULL;
            }
            memcpy(s->u.ifs.branches, branches, (size_t)nb * sizeof(lu_branch_t));
            s->u.ifs.nb = nb;
            s->u.ifs.elsebody = elsebody;
            return s;
        }
        case KW_WHILE:
        {
            lu_padvance(p);
            lu_expr_t *cond = lu_parse_expr(p);
            if (cond == NULL || !lu_pexpect_kw(p, KW_DO, "do"))
            {
                return NULL;
            }
            lu_block_t *body = lu_parse_block(p);
            if (p->failed || !lu_pexpect_kw(p, KW_END, "end"))
            {
                return NULL;
            }
            lu_stmt_t *s = lu_new_stmt(p, ST_WHILE);
            if (s == NULL)
            {
                return NULL;
            }
            s->u.while_.cond = cond;
            s->u.while_.body = body;
            return s;
        }
        case KW_REPEAT:
        {
            lu_padvance(p);
            lu_block_t *body = lu_parse_block(p);
            if (p->failed || !lu_pexpect_kw(p, KW_UNTIL, "until"))
            {
                return NULL;
            }
            lu_expr_t *cond = lu_parse_expr(p);
            if (cond == NULL)
            {
                return NULL;
            }
            lu_stmt_t *s = lu_new_stmt(p, ST_REPEAT);
            if (s == NULL)
            {
                return NULL;
            }
            s->u.repeat_.body = body;
            s->u.repeat_.cond = cond;
            return s;
        }
        case KW_FOR:
        {
            lu_padvance(p);
            sds_t *first = NULL;
            if (!lu_pexpect_name(p, &first))
            {
                return NULL;
            }
            if (lu_paccept_op(p, OP_ASSIGN))
            {
                lu_expr_t *start = lu_parse_expr(p);
                if (start == NULL || !lu_pexpect_op(p, OP_COMMA, ","))
                {
                    return NULL;
                }
                lu_expr_t *stop = lu_parse_expr(p);
                if (stop == NULL)
                {
                    return NULL;
                }
                lu_expr_t *step = NULL;
                if (lu_paccept_op(p, OP_COMMA))
                {
                    step = lu_parse_expr(p);
                    if (step == NULL)
                    {
                        return NULL;
                    }
                }
                if (!lu_pexpect_kw(p, KW_DO, "do"))
                {
                    return NULL;
                }
                lu_block_t *body = lu_parse_block(p);
                if (p->failed || !lu_pexpect_kw(p, KW_END, "end"))
                {
                    return NULL;
                }
                lu_stmt_t *s = lu_new_stmt(p, ST_FORNUM);
                if (s == NULL)
                {
                    return NULL;
                }
                s->u.fornum.var = first;
                s->u.fornum.start = start;
                s->u.fornum.stop = stop;
                s->u.fornum.step = step;
                s->u.fornum.body = body;
                return s;
            }
            sds_t *names[16];
            int nn = 0;
            names[nn++] = first;
            while (lu_paccept_op(p, OP_COMMA))
            {
                sds_t *nm = NULL;
                if (!lu_pexpect_name(p, &nm))
                {
                    return NULL;
                }
                if (nn >= 16)
                {
                    lu_perr(p, "too many loop variables");
                    return NULL;
                }
                names[nn++] = nm;
            }
            if (!lu_pexpect_kw(p, KW_IN, "in"))
            {
                return NULL;
            }
            lu_expr_list_t exprs;
            lu_parse_exprlist(p, &exprs);
            if (p->failed || !lu_pexpect_kw(p, KW_DO, "do"))
            {
                return NULL;
            }
            lu_block_t *body = lu_parse_block(p);
            if (p->failed || !lu_pexpect_kw(p, KW_END, "end"))
            {
                return NULL;
            }
            if (exprs.len < 1)
            {
                lu_perr(p, "expression expected");
                return NULL;
            }
            lu_stmt_t *s = lu_new_stmt(p, ST_FORIN);
            if (s == NULL)
            {
                return NULL;
            }
            s->u.forin.names = (sds_t **)lu_alloc(p->arena, (size_t)nn * sizeof(sds_t *));
            if (s->u.forin.names == NULL)
            {
                lu_perr(p, "out of memory");
                return NULL;
            }
            memcpy(s->u.forin.names, names, (size_t)nn * sizeof(sds_t *));
            s->u.forin.nnames = nn;
            s->u.forin.iter = exprs.items[0];
            s->u.forin.body = body;
            return s;
        }
        case KW_FUNCTION:
        {
            lu_padvance(p);
            sds_t *nm = NULL;
            if (!lu_pexpect_name(p, &nm))
            {
                return NULL;
            }
            int fline = t->line;
            lu_expr_t *fn = lu_parse_funcbody(p, fline);
            if (fn == NULL)
            {
                return NULL;
            }
            lu_expr_t *target = lu_new_expr(p, EX_VAR);
            if (target == NULL)
            {
                return NULL;
            }
            target->u.name = nm;
            lu_stmt_t *s = lu_new_stmt(p, ST_ASSIGN);
            if (s == NULL)
            {
                return NULL;
            }
            s->u.assign.targets.items = (lu_expr_t **)lu_alloc(p->arena, sizeof(lu_expr_t *));
            s->u.assign.values.items = (lu_expr_t **)lu_alloc(p->arena, sizeof(lu_expr_t *));
            if (s->u.assign.targets.items == NULL || s->u.assign.values.items == NULL)
            {
                lu_perr(p, "out of memory");
                return NULL;
            }
            s->u.assign.targets.items[0] = target;
            s->u.assign.targets.len = 1;
            s->u.assign.targets.cap = 1;
            s->u.assign.values.items[0] = fn;
            s->u.assign.values.len = 1;
            s->u.assign.values.cap = 1;
            return s;
        }
        case KW_DO:
        {
            lu_padvance(p);
            lu_block_t *body = lu_parse_block(p);
            if (p->failed || !lu_pexpect_kw(p, KW_END, "end"))
            {
                return NULL;
            }
            lu_stmt_t *s = lu_new_stmt(p, ST_DO);
            if (s == NULL)
            {
                return NULL;
            }
            /* 复用 ST_WHILE 的 body 指针位置 */
            s->u.while_.body = body;
            return s;
        }
        case KW_BREAK:
        {
            lu_padvance(p);
            return lu_new_stmt(p, ST_BREAK);
        }
        default:
            break;
        }
    }
    /* 表达式语句或赋值 */
    lu_expr_t *first = lu_parse_suffixed(p);
    if (first == NULL)
    {
        return NULL;
    }
    if (lu_pcheck_op(p, OP_ASSIGN) || lu_pcheck_op(p, OP_COMMA))
    {
        lu_expr_list_t targets;
        memset(&targets, 0, sizeof(targets));
        lu_elist_push(p, &targets, first);
        while (lu_paccept_op(p, OP_COMMA))
        {
            lu_expr_t *tgt = lu_parse_suffixed(p);
            if (tgt == NULL)
            {
                return NULL;
            }
            lu_elist_push(p, &targets, tgt);
        }
        if (p->failed || !lu_pexpect_op(p, OP_ASSIGN, "="))
        {
            return NULL;
        }
        lu_stmt_t *s = lu_new_stmt(p, ST_ASSIGN);
        if (s == NULL)
        {
            return NULL;
        }
        s->u.assign.targets = targets;
        lu_parse_exprlist(p, &s->u.assign.values);
        return s;
    }
    if (first->kind != EX_CALL && first->kind != EX_METHOD)
    {
        lu_perr(p, "syntax error near line %d", first->line);
        return NULL;
    }
    lu_stmt_t *s = lu_new_stmt(p, ST_CALL);
    if (s == NULL)
    {
        return NULL;
    }
    s->u.call.call = first;
    return s;
}

static lu_block_t *lu_parse_block(lu_parser_t *p)
{
    lu_block_t *b = (lu_block_t *)lu_alloc(p->arena, sizeof(lu_block_t));
    if (b == NULL)
    {
        lu_perr(p, "out of memory");
        return NULL;
    }
    while (!p->failed)
    {
        lu_token_t *t = lu_pcur(p);
        if (t->type == TK_EOF)
        {
            break;
        }
        if (t->type == TK_KW &&
            (t->sub == KW_END || t->sub == KW_ELSE || t->sub == KW_ELSEIF || t->sub == KW_UNTIL))
        {
            break;
        }
        lu_stmt_t *s = lu_parse_stmt(p);
        if (p->failed)
        {
            break;
        }
        if (s != NULL)
        {
            lu_block_push(p, b, s);
        }
    }
    return b;
}

/* 前置声明 */
static lu_expr_t *lu_parse_unary(lu_parser_t *p);

/* ============================================================
 * 求值
 * ============================================================ */

static int lu_eval_expr(lu_ctx_t *ctx, lu_expr_t *e, lu_value_t *out);
static int lu_call(lu_ctx_t *ctx, lu_func_t *fn, lu_value_t *args, int nargs, lu_value_t *out);
static int lu_exec_stmts(lu_ctx_t *ctx, lu_block_t *b);

static int lu_to_number(lu_ctx_t *ctx, const lu_value_t *v, double *out)
{
    if (v->type == V_NUM)
    {
        *out = v->u.num;
        return 1;
    }
    if (v->type == V_STR)
    {
        size_t len = v->u.str->len;
        char *tmp = (char *)malloc(len + 1);
        if (tmp == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return 0;
        }
        memcpy(tmp, v->u.str->buf, len);
        tmp[len] = '\0';
        char *endp = NULL;
        double d = strtod(tmp, &endp);
        int ok = 0;
        if (endp != NULL && endp != tmp)
        {
            while (*endp == ' ' || *endp == '\t' || *endp == '\r' || *endp == '\n')
            {
                endp++;
            }
            ok = (*endp == '\0');
        }
        free(tmp);
        if (ok)
        {
            *out = d;
            return 1;
        }
    }
    return 0;
}

static int lu_values_equal(const lu_value_t *a, const lu_value_t *b)
{
    if (a->type != b->type)
    {
        return 0;
    }
    switch (a->type)
    {
    case V_NIL:
        return 1;
    case V_BOOL:
        return (!!a->u.b) == (!!b->u.b);
    case V_NUM:
        return a->u.num == b->u.num;
    case V_STR:
    case V_ERROR:
        return sds_eq(a->u.str, b->u.str);
    case V_TABLE:
        return a->u.tbl == b->u.tbl;
    case V_FUNC:
        return a->u.fn == b->u.fn;
    default:
        return 0;
    }
}

/* 比较：返回 -1/0/1；错误返回 2 并设置 ctx 错误 */
static int lu_compare(lu_ctx_t *ctx, const lu_value_t *a, const lu_value_t *b)
{
    if (a->type == V_NUM && b->type == V_NUM)
    {
        if (a->u.num < b->u.num)
        {
            return -1;
        }
        if (a->u.num > b->u.num)
        {
            return 1;
        }
        return 0;
    }
    if ((a->type == V_STR || a->type == V_ERROR) && (b->type == V_STR || b->type == V_ERROR))
    {
        int c = sds_cmp(a->u.str, b->u.str);
        return c < 0 ? -1 : (c > 0 ? 1 : 0);
    }
    lu_set_error(ctx, "attempt to compare %s with %s", lu_type_name(a), lu_type_name(b));
    return 2;
}

static lu_func_t *lu_get_builtin(lu_ctx_t *ctx, const char *libname, const char *fname)
{
    if (libname == NULL)
    {
        lu_value_t g;
        if (lu_scope_find(ctx->globals, lu_sds_from_cstr(&ctx->arena, fname), &g) &&
            g.type == V_FUNC)
        {
            return g.u.fn;
        }
        return NULL;
    }
    lu_value_t lib;
    if (!lu_scope_find(ctx->globals, lu_sds_from_cstr(&ctx->arena, libname), &lib) ||
        lib.type != V_TABLE)
    {
        return NULL;
    }
    lu_value_t k = lu_v_str(lu_sds_from_cstr(&ctx->arena, fname));
    lu_value_t f = lu_table_get(ctx, lib.u.tbl, &k);
    if (f.type == V_FUNC)
    {
        return f.u.fn;
    }
    return NULL;
}

/* RESP 回复缓冲区解析为 Lua 值 */
typedef struct lu_rpos
{
    const char *buf;
    size_t len;
    size_t pos;
} lu_rpos_t;

static int lu_rline(lu_rpos_t *rp, const char **line, size_t *llen)
{
    size_t start = rp->pos;
    while (rp->pos < rp->len && rp->buf[rp->pos] != '\r' && rp->buf[rp->pos] != '\n')
    {
        rp->pos++;
    }
    *line = rp->buf + start;
    *llen = rp->pos - start;
    if (rp->pos < rp->len && rp->buf[rp->pos] == '\r')
    {
        rp->pos++;
    }
    if (rp->pos < rp->len && rp->buf[rp->pos] == '\n')
    {
        rp->pos++;
    }
    return 0;
}

static int lu_parse_reply(lu_ctx_t *ctx, lu_rpos_t *rp, lu_value_t *out, int depth)
{
    if (depth > 64 || rp->pos >= rp->len)
    {
        lu_set_error(ctx, "protocol error in redis.call reply");
        return 0;
    }
    char prefix = rp->buf[rp->pos++];
    const char *line = NULL;
    size_t llen = 0;
    switch (prefix)
    {
    case '+':
    {
        lu_rline(rp, &line, &llen);
        sds_t *s = lu_sds_new(&ctx->arena, line, llen);
        lu_table_t *t = lu_table_new(ctx);
        if (s == NULL || t == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return 0;
        }
        sds_t *key = lu_sds_from_cstr(&ctx->arena, "ok");
        lu_table_hash_set(ctx, t, key, lu_v_str(s));
        *out = lu_v_tbl(t);
        return 1;
    }
    case '-':
    {
        lu_rline(rp, &line, &llen);
        sds_t *s = lu_sds_new(&ctx->arena, line, llen);
        if (s == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return 0;
        }
        *out = lu_v_err(s);
        return 1;
    }
    case ':':
    {
        lu_rline(rp, &line, &llen);
        char tmp[64];
        if (llen >= sizeof(tmp))
        {
            llen = sizeof(tmp) - 1;
        }
        memcpy(tmp, line, llen);
        tmp[llen] = '\0';
        *out = lu_v_num(strtod(tmp, NULL));
        return 1;
    }
    case '$':
    {
        lu_rline(rp, &line, &llen);
        char tmp[32];
        if (llen >= sizeof(tmp))
        {
            llen = sizeof(tmp) - 1;
        }
        memcpy(tmp, line, llen);
        tmp[llen] = '\0';
        long n = strtol(tmp, NULL, 10);
        if (n < 0)
        {
            *out = lu_v_bool(0);
            return 1;
        }
        if (rp->pos + (size_t)n + 2 > rp->len)
        {
            lu_set_error(ctx, "truncated bulk reply in redis.call");
            return 0;
        }
        sds_t *s = lu_sds_new(&ctx->arena, rp->buf + rp->pos, (size_t)n);
        rp->pos += (size_t)n + 2;
        if (s == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return 0;
        }
        *out = lu_v_str(s);
        return 1;
    }
    case '*':
    {
        lu_rline(rp, &line, &llen);
        char tmp[32];
        if (llen >= sizeof(tmp))
        {
            llen = sizeof(tmp) - 1;
        }
        memcpy(tmp, line, llen);
        tmp[llen] = '\0';
        long n = strtol(tmp, NULL, 10);
        if (n < 0)
        {
            *out = lu_v_bool(0);
            return 1;
        }
        lu_table_t *t = lu_table_new(ctx);
        if (t == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return 0;
        }
        for (long i = 0; i < n; i++)
        {
            lu_value_t elem;
            if (!lu_parse_reply(ctx, rp, &elem, depth + 1))
            {
                return 0;
            }
            if (!lu_table_array_set(ctx, t, (int)(i + 1), elem))
            {
                return 0;
            }
        }
        *out = lu_v_tbl(t);
        return 1;
    }
    default:
        lu_set_error(ctx, "unexpected RESP prefix '%c'", prefix);
        return 0;
    }
}

static int lu_redis_command(lu_ctx_t *ctx, lu_value_t *args, int nargs, int pcall_mode, lu_value_t *out)
{
    if (nargs < 1)
    {
        lu_set_error(ctx, "Please specify at least one argument for redis.call()");
        return 0;
    }
    sds_t **argv = (sds_t **)lu_alloc(&ctx->arena, (size_t)nargs * sizeof(sds_t *));
    if (argv == NULL)
    {
        lu_set_error(ctx, "out of memory");
        return 0;
    }
    for (int i = 0; i < nargs; i++)
    {
        if (args[i].type == V_STR)
        {
            argv[i] = sds_dup(args[i].u.str);
        }
        else if (args[i].type == V_NUM)
        {
            sds_t *ns = lu_num_to_sds(ctx, args[i].u.num);
            argv[i] = ns != NULL ? sds_dup(ns) : NULL;
        }
        else
        {
            for (int j = 0; j < i; j++)
            {
                sds_free(argv[j]);
            }
            lu_set_error(ctx, "Lua redis lib command arguments must be strings or integers");
            return 0;
        }
        if (argv[i] == NULL)
        {
            for (int j = 0; j <= i; j++)
            {
                sds_free(argv[j]);
            }
            lu_set_error(ctx, "out of memory");
            return 0;
        }
    }
    cache_client_t *fc = &ctx->fake;
    if (!ctx->fake_inited)
    {
        memset(fc, 0, sizeof(*fc));
        fc->server = ctx->s;
        fc->resp = 2;
        fc->authenticated = 1;
        fc->out = sds_new_len(0);
        if (fc->out == NULL)
        {
            for (int i = 0; i < nargs; i++)
            {
                sds_free(argv[i]);
            }
            lu_set_error(ctx, "out of memory");
            return 0;
        }
        resp_writer_init(&fc->w, fc->out, 2);
        ctx->fake_inited = 1;
    }
    fc->db = ctx->caller->db;
    fc->flags = 0;
    fc->out->len = 0;
    fc->out->buf[0] = '\0';
    resp_writer_init(&fc->w, fc->out, 2);

    ctx->s->script_depth++;
    ctx->s->dispatch(ctx->s, fc, nargs, argv);
    ctx->s->script_depth--;
    for (int i = 0; i < nargs; i++)
    {
        sds_free(argv[i]);
    }
    lu_rpos_t rp;
    rp.buf = fc->out->buf;
    rp.len = fc->out->len;
    rp.pos = 0;
    lu_value_t reply;
    if (!lu_parse_reply(ctx, &rp, &reply, 0))
    {
        return 0;
    }
    if (reply.type == V_ERROR)
    {
        if (pcall_mode)
        {
            lu_table_t *t = lu_table_new(ctx);
            if (t == NULL)
            {
                lu_set_error(ctx, "out of memory");
                return 0;
            }
            sds_t *key = lu_sds_from_cstr(&ctx->arena, "err");
            lu_table_hash_set(ctx, t, key, lu_v_str(reply.u.str));
            *out = lu_v_tbl(t);
            return 1;
        }
        sds_t *msg = lu_sds_dup(&ctx->arena, reply.u.str);
        if (reply.u.str->len > 64 && msg != NULL)
        {
            /* 去掉 "ERR " 之外无需处理，保留全文 */
        }
        ctx->errmsg = msg;
        ctx->status = LU_ERROR;
        return 0;
    }
    *out = reply;
    return 1;
}

/* ---------- 内置函数 ---------- */

static int lu_parse_number_lua(lu_ctx_t *ctx, const sds_t *s, double *out)
{
    size_t len = s->len;
    char *tmp = (char *)malloc(len + 1);
    if (tmp == NULL)
    {
        return 0;
    }
    memcpy(tmp, s->buf, len);
    tmp[len] = '\0';
    char *p = tmp;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
    {
        p++;
    }
    char *endp = NULL;
    double d = strtod(p, &endp);
    int ok = 0;
    if (endp != NULL && endp != p)
    {
        while (*endp == ' ' || *endp == '\t' || *endp == '\r' || *endp == '\n')
        {
            endp++;
        }
        ok = (*endp == '\0');
    }
    free(tmp);
    if (ok)
    {
        *out = d;
        return 1;
    }
    (void)ctx;
    return 0;
}

static lu_value_t lu_builtin_global(lu_ctx_t *ctx, const sds_t *bname, lu_value_t *args, int nargs)
{
    const char *nm = bname->buf;
    if (strcmp(nm, "tonumber") == 0)
    {
        if (nargs < 1)
        {
            return lu_v_nil();
        }
        if (args[0].type == V_NUM)
        {
            return args[0];
        }
        if (args[0].type != V_STR)
        {
            return lu_v_nil();
        }
        double d = 0;
        if (nargs >= 2 && args[1].type == V_NUM)
        {
            int base = (int)args[1].u.num;
            if (base < 2 || base > 36)
            {
                lu_set_error(ctx, "bad argument #2 to 'tonumber' (base out of range)");
                return lu_v_nil();
            }
            char tmp[128];
            if (args[0].u.str->len < sizeof(tmp))
            {
                for (size_t i = 0; i < args[0].u.str->len; i++)
                {
                    tmp[i] = (char)tolower((unsigned char)args[0].u.str->buf[i]);
                }
                tmp[args[0].u.str->len] = '\0';
                char *p = tmp;
                while (*p == ' ' || *p == '\t')
                {
                    p++;
                }
                char *endp = NULL;
                long long v = strtoll(p, &endp, base);
                while (endp != NULL && (*endp == ' ' || *endp == '\t'))
                {
                    endp++;
                }
                if (endp != p && endp != NULL && *endp == '\0')
                {
                    return lu_v_num((double)v);
                }
            }
            return lu_v_nil();
        }
        if (lu_parse_number_lua(ctx, args[0].u.str, &d))
        {
            return lu_v_num(d);
        }
        return lu_v_nil();
    }
    if (strcmp(nm, "tostring") == 0)
    {
        if (nargs < 1)
        {
            return lu_v_str(lu_sds_from_cstr(&ctx->arena, "nil"));
        }
        return lu_v_str(lu_value_to_str_sds(ctx, &args[0]));
    }
    if (strcmp(nm, "type") == 0)
    {
        if (nargs < 1)
        {
            return lu_v_str(lu_sds_from_cstr(&ctx->arena, "no value"));
        }
        return lu_v_str(lu_sds_from_cstr(&ctx->arena, lu_type_name(&args[0])));
    }
    if (strcmp(nm, "error") == 0)
    {
        sds_t *m = NULL;
        if (nargs >= 1 && (args[0].type == V_STR || args[0].type == V_NUM))
        {
            m = lu_sds_dup(&ctx->arena, lu_value_to_str_sds(ctx, &args[0]));
        }
        else
        {
            m = lu_sds_from_cstr(&ctx->arena, "error object");
        }
        ctx->errmsg = m;
        ctx->status = LU_ERROR;
        return lu_v_nil();
    }
    if (strcmp(nm, "assert") == 0)
    {
        if (nargs < 1 || !lu_truthy(&args[0]))
        {
            sds_t *m = lu_sds_from_cstr(&ctx->arena, "assertion failed!");
            if (nargs >= 2 && (args[1].type == V_STR || args[1].type == V_NUM))
            {
                m = lu_sds_dup(&ctx->arena, lu_value_to_str_sds(ctx, &args[1]));
            }
            ctx->errmsg = m;
            ctx->status = LU_ERROR;
            return lu_v_nil();
        }
        return args[0];
    }
    if (strcmp(nm, "pcall") == 0)
    {
        if (nargs < 1 || args[0].type != V_FUNC)
        {
            return lu_v_bool(0);
        }
        int saved_status = ctx->status;
        sds_t *saved_err = ctx->errmsg;
        lu_value_t r;
        if (lu_call(ctx, args[0].u.fn, args + 1, nargs - 1, &r))
        {
            ctx->status = saved_status;
            ctx->errmsg = saved_err;
            return r;
        }
        ctx->status = saved_status;
        ctx->errmsg = saved_err;
        return lu_v_bool(0);
    }
    if (strcmp(nm, "print") == 0 || strcmp(nm, "collectgarbage") == 0)
    {
        return lu_v_nil();
    }
    lu_set_error(ctx, "attempt to call global '%s' (a nil value)", nm);
    return lu_v_nil();
}

static lu_value_t lu_builtin_string(lu_ctx_t *ctx, const sds_t *bname, lu_value_t *args, int nargs)
{
    const char *nm = bname->buf;
    if (strcmp(nm, "len") == 0)
    {
        if (nargs < 1 || args[0].type != V_STR)
        {
            lu_set_error(ctx, "bad argument #1 to 'len' (string expected)");
            return lu_v_nil();
        }
        return lu_v_num((double)args[0].u.str->len);
    }
    if (strcmp(nm, "upper") == 0 || strcmp(nm, "lower") == 0)
    {
        if (nargs < 1 || args[0].type != V_STR)
        {
            lu_set_error(ctx, "bad argument #1 to '%s' (string expected)", nm);
            return lu_v_nil();
        }
        sds_t *r = lu_sds_new(&ctx->arena, args[0].u.str->buf, args[0].u.str->len);
        if (r == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return lu_v_nil();
        }
        for (size_t i = 0; i < r->len; i++)
        {
            r->buf[i] = (strcmp(nm, "upper") == 0)
                            ? (char)toupper((unsigned char)r->buf[i])
                            : (char)tolower((unsigned char)r->buf[i]);
        }
        return lu_v_str(r);
    }
    if (strcmp(nm, "sub") == 0)
    {
        if (nargs < 2 || args[0].type != V_STR)
        {
            lu_set_error(ctx, "bad argument #1 to 'sub' (string expected)");
            return lu_v_nil();
        }
        double di = 1, dj = -1;
        if (!lu_to_number(ctx, &args[1], &di))
        {
            lu_set_error(ctx, "bad argument #2 to 'sub' (number expected)");
            return lu_v_nil();
        }
        if (nargs >= 3 && !lu_to_number(ctx, &args[2], &dj))
        {
            lu_set_error(ctx, "bad argument #3 to 'sub' (number expected)");
            return lu_v_nil();
        }
        long len = (long)args[0].u.str->len;
        long start = (long)di;
        long end = (nargs >= 3) ? (long)dj : len;
        if (start < 0)
        {
            start = len + start + 1;
        }
        if (end < 0)
        {
            end = len + end + 1;
        }
        if (start < 1)
        {
            start = 1;
        }
        if (end > len)
        {
            end = len;
        }
        if (start > end || start > len)
        {
            return lu_v_str(lu_sds_new(&ctx->arena, "", 0));
        }
        return lu_v_str(lu_sds_new(&ctx->arena, args[0].u.str->buf + start - 1,
                                   (size_t)(end - start + 1)));
    }
    if (strcmp(nm, "rep") == 0)
    {
        if (nargs < 2 || args[0].type != V_STR || args[1].type != V_NUM)
        {
            lu_set_error(ctx, "bad argument to 'rep'");
            return lu_v_nil();
        }
        int n = (int)args[1].u.num;
        if (n <= 0)
        {
            return lu_v_str(lu_sds_new(&ctx->arena, "", 0));
        }
        if ((double)n * (double)args[0].u.str->len > 16 * 1024 * 1024)
        {
            lu_set_error(ctx, "resulting string too large");
            return lu_v_nil();
        }
        sds_t *r = sds_new_len((size_t)n * args[0].u.str->len);
        if (r == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return lu_v_nil();
        }
        for (int i = 0; i < n; i++)
        {
            memcpy(r->buf + (size_t)i * args[0].u.str->len, args[0].u.str->buf, args[0].u.str->len);
        }
        r->len = (size_t)n * args[0].u.str->len;
        r->buf[r->len] = '\0';
        /* 重新包一层 arena 管理：复制到 arena 后释放临时 */
        sds_t *ar = lu_sds_new(&ctx->arena, r->buf, r->len);
        sds_free(r);
        return lu_v_str(ar);
     }
    if (strcmp(nm, "reverse") == 0)
    {
        if (nargs < 1 || args[0].type != V_STR)
        {
            lu_set_error(ctx, "bad argument #1 to 'reverse' (string expected)");
            return lu_v_nil();
        }
        sds_t *r = lu_sds_new(&ctx->arena, args[0].u.str->buf, args[0].u.str->len);
        for (size_t i = 0; i < r->len / 2; i++)
        {
            char tmp = r->buf[i];
            r->buf[i] = r->buf[r->len - 1 - i];
            r->buf[r->len - 1 - i] = tmp;
        }
        return lu_v_str(r);
    }
    if (strcmp(nm, "format") == 0)
    {
        /* 支持常见 %s %d %i %f %%; 简化实现 */
        if (nargs < 1 || args[0].type != V_STR)
        {
            lu_set_error(ctx, "bad argument #1 to 'format' (string expected)");
            return lu_v_nil();
        }
        sds_t *out = sds_new_len(0);
        if (out == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return lu_v_nil();
        }
        int ai = 1;
        const sds_t *fmt = args[0].u.str;
        for (size_t i = 0; i < fmt->len; i++)
        {
            if (fmt->buf[i] != '%' || i + 1 >= fmt->len)
            {
                sds_cat(out, fmt->buf + i, 1);
                continue;
            }
            i++;
            char spec = fmt->buf[i];
            if (spec == '%')
            {
                sds_cat(out, "%", 1);
            }
            else if (spec == 's')
            {
                if (ai < nargs)
                {
                    sds_t *sv = lu_value_to_str_sds(ctx, &args[ai++]);
                    sds_cat(out, sv->buf, sv->len);
                }
            }
            else if (spec == 'd' || spec == 'i')
            {
                if (ai < nargs)
                {
                    double d = 0;
                    lu_to_number(ctx, &args[ai++], &d);
                    char nb[32];
                    int n = snprintf(nb, sizeof(nb), "%lld", (long long)d);
                    sds_cat(out, nb, (size_t)n);
                }
            }
            else if (spec == 'f')
            {
                if (ai < nargs)
                {
                    double d = 0;
                    lu_to_number(ctx, &args[ai++], &d);
                    char nb[64];
                    int n = snprintf(nb, sizeof(nb), "%f", d);
                    sds_cat(out, nb, (size_t)n);
                }
            }
            else
            {
                sds_cat(out, fmt->buf + i, 1);
            }
        }
        sds_t *ar = lu_sds_new(&ctx->arena, out->buf, out->len);
        sds_free(out);
        return lu_v_str(ar);
    }
    lu_set_error(ctx, "attempt to call field '%s' (a nil value)", nm);
    return lu_v_nil();
}

static lu_value_t lu_builtin_table(lu_ctx_t *ctx, const sds_t *bname, lu_value_t *args, int nargs)
{
    const char *nm = bname->buf;
    if (strcmp(nm, "insert") == 0)
    {
        if (nargs < 2 || args[0].type != V_TABLE)
        {
            lu_set_error(ctx, "bad argument #1 to 'insert' (table expected)");
            return lu_v_nil();
        }
        lu_table_t *t = args[0].u.tbl;
        if (nargs == 2)
        {
            lu_table_array_set(ctx, t, t->alen + 1, args[1]);
        }
        else
        {
            int pos = (int)args[1].u.num;
            if (pos < 1 || pos > t->alen + 1)
            {
                lu_set_error(ctx, "bad argument #2 to 'insert' (position out of bounds)");
                return lu_v_nil();
            }
            for (int i = t->alen; i >= pos; i--)
            {
                lu_value_t old;
                old.type = V_NIL;
                if (i <= t->alen)
                {
                    old = t->arr[i - 1];
                }
                lu_table_array_set(ctx, t, i + 1, old);
            }
            lu_table_array_set(ctx, t, pos, args[2]);
        }
        return lu_v_nil();
    }
    if (strcmp(nm, "remove") == 0)
    {
        if (nargs < 1 || args[0].type != V_TABLE)
        {
            lu_set_error(ctx, "bad argument #1 to 'remove' (table expected)");
            return lu_v_nil();
        }
        lu_table_t *t = args[0].u.tbl;
        int pos = t->alen;
        if (nargs >= 2 && args[1].type == V_NUM)
        {
            pos = (int)args[1].u.num;
        }
        if (pos < 1 || pos > t->alen)
        {
            return lu_v_nil();
        }
        lu_value_t removed = t->arr[pos - 1];
        for (int i = pos; i < t->alen; i++)
        {
            t->arr[i - 1] = t->arr[i];
        }
        t->alen--;
        t->arr[t->alen].type = V_NIL;
        return removed;
    }
    if (strcmp(nm, "concat") == 0)
    {
        if (nargs < 1 || args[0].type != V_TABLE)
        {
            lu_set_error(ctx, "bad argument #1 to 'concat' (table expected)");
            return lu_v_nil();
        }
        sds_t *sep = NULL;
        if (nargs >= 2 && args[1].type == V_STR)
        {
            sep = args[1].u.str;
        }
        lu_table_t *t = args[0].u.tbl;
        sds_t *out = sds_new_len(0);
        if (out == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return lu_v_nil();
        }
        for (int i = 0; i < t->alen; i++)
        {
            if (i > 0 && sep != NULL)
            {
                sds_cat(out, sep->buf, sep->len);
            }
            sds_t *item = lu_value_to_str_sds(ctx, &t->arr[i]);
            sds_cat(out, item->buf, item->len);
        }
        sds_t *ar = lu_sds_new(&ctx->arena, out->buf, out->len);
        sds_free(out);
        return lu_v_str(ar);
    }
    lu_set_error(ctx, "attempt to call field '%s' (a nil value)", nm);
    return lu_v_nil();
}

static lu_value_t lu_builtin_math(lu_ctx_t *ctx, const sds_t *bname, lu_value_t *args, int nargs)
{
    const char *nm = bname->buf;
    if (strcmp(nm, "floor") == 0 || strcmp(nm, "ceil") == 0 || strcmp(nm, "abs") == 0)
    {
        if (nargs < 1)
        {
            lu_set_error(ctx, "bad argument #1 to '%s' (number expected)", nm);
            return lu_v_nil();
        }
        double d = 0;
        if (!lu_to_number(ctx, &args[0], &d))
        {
            lu_set_error(ctx, "bad argument #1 to '%s' (number expected)", nm);
            return lu_v_nil();
        }
        if (strcmp(nm, "floor") == 0)
        {
            return lu_v_num(floor(d));
        }
        if (strcmp(nm, "ceil") == 0)
        {
            return lu_v_num(ceil(d));
        }
        return lu_v_num(fabs(d));
    }
    if (strcmp(nm, "max") == 0 || strcmp(nm, "min") == 0)
    {
        if (nargs < 1)
        {
            lu_set_error(ctx, "bad argument #1 to '%s' (number expected)", nm);
            return lu_v_nil();
        }
        double best = 0;
        if (!lu_to_number(ctx, &args[0], &best))
        {
            lu_set_error(ctx, "bad argument #1 to '%s' (number expected)", nm);
            return lu_v_nil();
        }
        for (int i = 1; i < nargs; i++)
        {
            double d = 0;
            if (!lu_to_number(ctx, &args[i], &d))
            {
                lu_set_error(ctx, "bad argument #%d to '%s' (number expected)", i + 1, nm);
                return lu_v_nil();
            }
            if ((strcmp(nm, "max") == 0 && d > best) || (strcmp(nm, "min") == 0 && d < best))
            {
                best = d;
            }
        }
        return lu_v_num(best);
    }
    if (strcmp(nm, "sqrt") == 0)
    {
        double d = 0;
        if (nargs < 1 || !lu_to_number(ctx, &args[0], &d))
        {
            lu_set_error(ctx, "bad argument #1 to 'sqrt' (number expected)");
            return lu_v_nil();
        }
        return lu_v_num(sqrt(d));
    }
    lu_set_error(ctx, "attempt to call field '%s' (a nil value)", nm);
    return lu_v_nil();
}

static lu_value_t lu_builtin_redis(lu_ctx_t *ctx, const sds_t *bname, lu_value_t *args, int nargs)
{
    const char *nm = bname->buf;
    if (strcmp(nm, "call") == 0)
    {
        lu_value_t r = lu_v_nil();
        if (!lu_redis_command(ctx, args, nargs, 0, &r))
        {
            return lu_v_nil();
        }
        return r;
    }
    if (strcmp(nm, "pcall") == 0)
    {
        lu_value_t r = lu_v_nil();
        if (!lu_redis_command(ctx, args, nargs, 1, &r))
        {
            return lu_v_nil();
        }
        return r;
    }
    if (strcmp(nm, "error_reply") == 0)
    {
        if (nargs < 1)
        {
            lu_set_error(ctx, "wrong number of arguments to redis.error_reply");
            return lu_v_nil();
        }
        sds_t *s = lu_value_to_str_sds(ctx, &args[0]);
        return lu_v_err(lu_sds_dup(&ctx->arena, s));
    }
    if (strcmp(nm, "status_reply") == 0)
    {
        if (nargs < 1)
        {
            lu_set_error(ctx, "wrong number of arguments to redis.status_reply");
            return lu_v_nil();
        }
        sds_t *s = lu_value_to_str_sds(ctx, &args[0]);
        lu_table_t *t = lu_table_new(ctx);
        sds_t *key = lu_sds_from_cstr(&ctx->arena, "ok");
        lu_table_hash_set(ctx, t, key, lu_v_str(lu_sds_dup(&ctx->arena, s)));
        return lu_v_tbl(t);
    }
    if (strcmp(nm, "sha1hex") == 0)
    {
        if (nargs < 1)
        {
            lu_set_error(ctx, "wrong number of arguments to redis.sha1hex");
            return lu_v_nil();
        }
        sds_t *s = lu_value_to_str_sds(ctx, &args[0]);
        char hex[41];
        cache_sha1_hex((const unsigned char *)s->buf, s->len, hex);
        return lu_v_str(lu_sds_from_cstr(&ctx->arena, hex));
    }
    if (strcmp(nm, "log") == 0)
    {
        return lu_v_nil();
    }
    if (strcmp(nm, "replicate_commands") == 0)
    {
        return lu_v_bool(1);
    }
    if (strcmp(nm, "setresp") == 0 || strcmp(nm, "set_repl") == 0)
    {
        return lu_v_nil();
    }
    if (strcmp(nm, "breakpoint") == 0 || strcmp(nm, "debug") == 0)
    {
        return lu_v_nil();
    }
    lu_set_error(ctx, "attempt to call field '%s' (a nil value)", nm);
    return lu_v_nil();
}

static lu_value_t lu_builtin_cjson(lu_ctx_t *ctx, const sds_t *bname, lu_value_t *args, int nargs)
{
    const char *nm = bname->buf;
    if (strcmp(nm, "encode") == 0)
    {
        /* 简化 JSON 编码：支持 nil/boolean/number/string/数组/对象 */
        if (nargs < 1)
        {
            return lu_v_str(lu_sds_from_cstr(&ctx->arena, "null"));
        }
        sds_t *out = sds_new_len(0);
        if (out == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return lu_v_nil();
        }
        /* 递归 lambda 用显式栈实现太复杂，这里使用局部函数 */
        struct enc
        {
            int dummy;
        };
        (void)out;
        sds_free(out);
        /* 最简实现：仅字符串/数字/布尔直接编码，其余输出 null */
        const lu_value_t *v = &args[0];
        if (v->type == V_STR)
        {
            sds_t *e = sds_new_len(0);
            sds_cat(e, "\"", 1);
            for (size_t i = 0; i < v->u.str->len; i++)
            {
                unsigned char ch = (unsigned char)v->u.str->buf[i];
                if (ch == '"' || ch == '\\')
                {
                    sds_cat(e, "\\", 1);
                    sds_cat(e, &v->u.str->buf[i], 1);
                }
                else if (ch == '\n')
                {
                    sds_cat(e, "\\n", 2);
                }
                else if (ch == '\r')
                {
                    sds_cat(e, "\\r", 2);
                }
                else if (ch == '\t')
                {
                    sds_cat(e, "\\t", 2);
                }
                else if (ch < 0x20)
                {
                    char ub[8];
                    int n = snprintf(ub, sizeof(ub), "\\u%04x", ch);
                    sds_cat(e, ub, (size_t)n);
                }
                else
                {
                    sds_cat(e, &v->u.str->buf[i], 1);
                }
            }
            sds_cat(e, "\"", 1);
            sds_t *ar = lu_sds_new(&ctx->arena, e->buf, e->len);
            sds_free(e);
            return lu_v_str(ar);
        }
        if (v->type == V_NUM)
        {
            return lu_v_str(lu_num_to_sds(ctx, v->u.num));
        }
        if (v->type == V_BOOL)
        {
            return lu_v_str(lu_sds_from_cstr(&ctx->arena, v->u.b ? "true" : "false"));
        }
        return lu_v_str(lu_sds_from_cstr(&ctx->arena, "null"));
    }
    lu_set_error(ctx, "attempt to call field '%s' (a nil value)", nm);
    return lu_v_nil();
}

/* ---------- 调用与语句执行 ---------- */

static int lu_call(lu_ctx_t *ctx, lu_func_t *fn, lu_value_t *args, int nargs, lu_value_t *out)
{
    if (fn == NULL)
    {
        lu_set_error(ctx, "attempt to call a nil value");
        return 0;
    }
    if (fn->kind == 0)
    {
        lu_value_t r = fn->builtin(ctx, fn->name, args, nargs);
        if (ctx->status == LU_ERROR)
        {
            return 0;
        }
        if (out != NULL)
        {
            *out = r;
        }
        return 1;
    }
    if (ctx->call_depth >= 64)
    {
        lu_set_error(ctx, "stack overflow");
        return 0;
    }
    ctx->call_depth++;
    lu_scope_t *saved_scope = ctx->scope;
    lu_scope_t *sc = lu_scope_new(ctx, fn->def_scope != NULL ? fn->def_scope : ctx->globals);
    if (sc == NULL)
    {
        ctx->call_depth--;
        lu_set_error(ctx, "out of memory");
        return 0;
    }
    for (int i = 0; i < fn->nparams; i++)
    {
        lu_value_t v = (i < nargs) ? args[i] : lu_v_nil();
        lu_scope_define(ctx, sc, fn->params[i], v);
    }
    ctx->scope = sc;
    ctx->status = LU_OK;
    ctx->ret = lu_v_nil();
    lu_exec_stmts(ctx, fn->body);
    lu_value_t result = ctx->ret;
    if (ctx->status == LU_ERROR)
    {
        ctx->scope = saved_scope;
        ctx->call_depth--;
        return 0;
    }
    ctx->status = LU_OK;
    ctx->scope = saved_scope;
    ctx->call_depth--;
    if (out != NULL)
    {
        *out = result;
    }
    return 1;
}

static int lu_eval_call_args(lu_ctx_t *ctx, lu_expr_list_t *args, lu_value_t **argv_out)
{
    int n = args->len;
    if (n == 0)
    {
        *argv_out = NULL;
        return 0;
    }
    lu_value_t *argv = (lu_value_t *)lu_alloc(&ctx->arena, (size_t)n * sizeof(lu_value_t));
    if (argv == NULL)
    {
        lu_set_error(ctx, "out of memory");
        return -1;
    }
    for (int i = 0; i < n; i++)
    {
        if (!lu_eval_expr(ctx, args->items[i], &argv[i]))
        {
            return -1;
        }
    }
    *argv_out = argv;
    return n;
}

static int lu_eval_expr(lu_ctx_t *ctx, lu_expr_t *e, lu_value_t *out)
{
    switch (e->kind)
    {
    case EX_NIL:
        *out = lu_v_nil();
        return 1;
    case EX_BOOL:
        *out = lu_v_bool(e->u.b);
        return 1;
    case EX_NUM:
        *out = lu_v_num(e->u.num);
        return 1;
    case EX_STR:
        *out = lu_v_str(e->u.str);
        return 1;
    case EX_VAR:
        *out = lu_scope_get(ctx, e->u.name);
        return 1;
    case EX_INDEX:
    {
        lu_value_t obj, key;
        if (!lu_eval_expr(ctx, e->u.index.obj, &obj) || !lu_eval_expr(ctx, e->u.index.key, &key))
        {
            return 0;
        }
        if (obj.type == V_TABLE)
        {
            *out = lu_table_get(ctx, obj.u.tbl, &key);
            return 1;
        }
        lu_set_error(ctx, "attempt to index a %s value", lu_type_name(&obj));
        return 0;
    }
    case EX_FIELD:
    {
        lu_value_t obj;
        if (!lu_eval_expr(ctx, e->u.field.obj, &obj))
        {
            return 0;
        }
        if (obj.type == V_TABLE)
        {
            lu_value_t key = lu_v_str(e->u.field.name);
            *out = lu_table_get(ctx, obj.u.tbl, &key);
            return 1;
        }
        lu_set_error(ctx, "attempt to index a %s value", lu_type_name(&obj));
        return 0;
    }
    case EX_CALL:
    {
        lu_value_t callee;
        if (!lu_eval_expr(ctx, e->u.call.callee, &callee))
        {
            return 0;
        }
        if (callee.type != V_FUNC)
        {
            lu_set_error(ctx, "attempt to call a %s value", lu_type_name(&callee));
            return 0;
        }
        lu_value_t *argv = NULL;
        int nargs = lu_eval_call_args(ctx, &e->u.call.args, &argv);
        if (nargs < 0)
        {
            return 0;
        }
        return lu_call(ctx, callee.u.fn, argv, nargs, out);
    }
    case EX_METHOD:
    {
        lu_value_t obj;
        if (!lu_eval_expr(ctx, e->u.method.obj, &obj))
        {
            return 0;
        }
        lu_func_t *fn = NULL;
        if (obj.type == V_TABLE)
        {
            lu_value_t key = lu_v_str(e->u.method.method);
            lu_value_t f = lu_table_get(ctx, obj.u.tbl, &key);
            if (f.type == V_FUNC)
            {
                fn = f.u.fn;
            }
        }
        else
        {
            char libname[32];
            size_t ml = e->u.method.method->len;
            snprintf(libname, sizeof(libname), "%.*s", (int)ml, e->u.method.method->buf);
            if (obj.type == V_STR)
            {
                fn = lu_get_builtin(ctx, "string", libname);
            }
            else if (obj.type == V_NUM)
            {
                fn = lu_get_builtin(ctx, "math", libname);
            }
        }
        if (fn == NULL)
        {
            lu_set_error(ctx, "attempt to call method '%s' (a nil value)", e->u.method.method->buf);
            return 0;
        }
        lu_value_t *argv = NULL;
        int nargs = lu_eval_call_args(ctx, &e->u.method.args, &argv);
        if (nargs < 0)
        {
            return 0;
        }
        lu_value_t *all = (lu_value_t *)lu_alloc(&ctx->arena, (size_t)(nargs + 1) * sizeof(lu_value_t));
        if (all == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return 0;
        }
        all[0] = obj;
        if (nargs > 0)
        {
            memcpy(all + 1, argv, (size_t)nargs * sizeof(lu_value_t));
        }
        return lu_call(ctx, fn, all, nargs + 1, out);
    }
    case EX_BINARY:
    {
        int op = e->u.bin.op;
        if (op == KW_AND)
        {
            lu_value_t l;
            if (!lu_eval_expr(ctx, e->u.bin.l, &l))
            {
                return 0;
            }
            if (!lu_truthy(&l))
            {
                *out = l;
                return 1;
            }
            return lu_eval_expr(ctx, e->u.bin.r, out);
        }
        if (op == KW_OR)
        {
            lu_value_t l;
            if (!lu_eval_expr(ctx, e->u.bin.l, &l))
            {
                return 0;
            }
            if (lu_truthy(&l))
            {
                *out = l;
                return 1;
            }
            return lu_eval_expr(ctx, e->u.bin.r, out);
        }
        lu_value_t l, r;
        if (!lu_eval_expr(ctx, e->u.bin.l, &l) || !lu_eval_expr(ctx, e->u.bin.r, &r))
        {
            return 0;
        }
        if (op == OP_EQ)
        {
            *out = lu_v_bool(lu_values_equal(&l, &r));
            return 1;
        }
        if (op == OP_NE)
        {
            *out = lu_v_bool(!lu_values_equal(&l, &r));
            return 1;
        }
        if (op == OP_LT || op == OP_LE || op == OP_GT || op == OP_GE)
        {
            int c = lu_compare(ctx, &l, &r);
            if (c == 2)
            {
                return 0;
            }
            int res = 0;
            if (op == OP_LT)
            {
                res = c < 0;
            }
            else if (op == OP_LE)
            {
                res = c <= 0;
            }
            else if (op == OP_GT)
            {
                res = c > 0;
            }
            else
            {
                res = c >= 0;
            }
            *out = lu_v_bool(res);
            return 1;
        }
        if (op == OP_CONCAT)
        {
            if ((l.type != V_STR && l.type != V_NUM) || (r.type != V_STR && r.type != V_NUM))
            {
                lu_set_error(ctx, "attempt to concatenate a %s value",
                             l.type != V_STR && l.type != V_NUM ? lu_type_name(&l)
                                                                 : lu_type_name(&r));
                return 0;
            }
            sds_t *ls = (l.type == V_NUM) ? lu_num_to_sds(ctx, l.u.num) : l.u.str;
            sds_t *rs = (r.type == V_NUM) ? lu_num_to_sds(ctx, r.u.num) : r.u.str;
            sds_t *res = sds_new_len(ls->len + rs->len);
            if (res == NULL)
            {
                lu_set_error(ctx, "out of memory");
                return 0;
            }
            memcpy(res->buf, ls->buf, ls->len);
            memcpy(res->buf + ls->len, rs->buf, rs->len);
            res->len = ls->len + rs->len;
            res->buf[res->len] = '\0';
            sds_t *ar = lu_sds_new(&ctx->arena, res->buf, res->len);
            sds_free(res);
            *out = lu_v_str(ar);
            return 1;
        }
        double ld = 0, rd = 0;
        if (!lu_to_number(ctx, &l, &ld) || !lu_to_number(ctx, &r, &rd))
        {
            lu_set_error(ctx, "attempt to perform arithmetic on a %s value",
                         !lu_to_number(ctx, &l, &ld) ? lu_type_name(&l) : lu_type_name(&r));
            return 0;
        }
        double res = 0;
        if (op == OP_ADD)
        {
            res = ld + rd;
        }
        else if (op == OP_SUB)
        {
            res = ld - rd;
        }
        else if (op == OP_MUL)
        {
            res = ld * rd;
        }
        else if (op == OP_DIV)
        {
            res = ld / rd;
        }
        else if (op == OP_MOD)
        {
            res = fmod(ld, rd);
        }
        else if (op == OP_POW)
        {
            res = pow(ld, rd);
        }
        *out = lu_v_num(res);
        return 1;
    }
    case EX_UNARY:
    {
        lu_value_t v;
        if (!lu_eval_expr(ctx, e->u.un.e, &v))
        {
            return 0;
        }
        if (e->u.un.op == KW_NOT)
        {
            *out = lu_v_bool(!lu_truthy(&v));
            return 1;
        }
        if (e->u.un.op == OP_HASH)
        {
            if (v.type == V_STR)
            {
                *out = lu_v_num((double)v.u.str->len);
                return 1;
            }
            if (v.type == V_TABLE)
            {
                *out = lu_v_num((double)v.u.tbl->alen);
                return 1;
            }
            lu_set_error(ctx, "attempt to get length of a %s value", lu_type_name(&v));
            return 0;
        }
        /* 一元负号 */
        double d = 0;
        if (!lu_to_number(ctx, &v, &d))
        {
            lu_set_error(ctx, "attempt to perform arithmetic on a %s value", lu_type_name(&v));
            return 0;
        }
        *out = lu_v_num(-d);
        return 1;
    }
    case EX_TABLE:
    {
        lu_table_t *t = lu_table_new(ctx);
        if (t == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return 0;
        }
        int array_idx = 1;
        for (int i = 0; i < e->u.table.n; i++)
        {
            lu_value_t val;
            if (!lu_eval_expr(ctx, e->u.table.vals[i], &val))
            {
                return 0;
            }
            if (e->u.table.keys[i] == NULL)
            {
                if (!lu_table_array_set(ctx, t, array_idx++, val))
                {
                    return 0;
                }
            }
            else
            {
                lu_value_t key;
                if (!lu_eval_expr(ctx, e->u.table.keys[i], &key))
                {
                    return 0;
                }
                if (!lu_table_set(ctx, t, &key, val))
                {
                    return 0;
                }
            }
        }
        *out = lu_v_tbl(t);
        return 1;
    }
    case EX_FUNC:
    {
        lu_func_t *fn = (lu_func_t *)lu_alloc(&ctx->arena, sizeof(lu_func_t));
        if (fn == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return 0;
        }
        fn->kind = 1;
        fn->params = e->u.func.params;
        fn->nparams = e->u.func.nparams;
        fn->body = e->u.func.body;
        fn->def_scope = ctx->scope;
        *out = lu_v_fn(fn);
        return 1;
    }
    default:
        lu_set_error(ctx, "internal error: unknown expression");
        return 0;
    }
}

static int lu_assign_target(lu_ctx_t *ctx, lu_expr_t *target, lu_value_t val)
{
    if (target->kind == EX_VAR)
    {
        return lu_scope_assign(ctx, target->u.name, val);
    }
    if (target->kind == EX_INDEX || target->kind == EX_FIELD)
    {
        lu_value_t obj;
        lu_expr_t *objexpr = target->kind == EX_FIELD ? target->u.field.obj : target->u.index.obj;
        if (!lu_eval_expr(ctx, objexpr, &obj))
        {
            return 0;
        }
        if (obj.type != V_TABLE)
        {
            lu_set_error(ctx, "attempt to index a %s value", lu_type_name(&obj));
            return 0;
        }
        lu_value_t key;
        if (target->kind == EX_FIELD)
        {
            key = lu_v_str(target->u.field.name);
        }
        else if (!lu_eval_expr(ctx, target->u.index.key, &key))
        {
            return 0;
        }
        return lu_table_set(ctx, obj.u.tbl, &key, val);
    }
    lu_set_error(ctx, "cannot assign to expression");
    return 0;
}

static int lu_run_scoped_block(lu_ctx_t *ctx, lu_block_t *body)
{
    lu_scope_t *saved = ctx->scope;
    lu_scope_t *sc = lu_scope_new(ctx, saved);
    if (sc == NULL)
    {
        lu_set_error(ctx, "out of memory");
        return 0;
    }
    ctx->scope = sc;
    lu_exec_stmts(ctx, body);
    ctx->scope = saved;
    return ctx->status != LU_ERROR;
}

static int lu_exec_stmt(lu_ctx_t *ctx, lu_stmt_t *stmt)
{
    switch (stmt->kind)
    {
    case ST_RETURN:
    {
        lu_value_t val = lu_v_nil();
        if (stmt->u.exprs.len > 0)
        {
            if (!lu_eval_expr(ctx, stmt->u.exprs.items[0], &val))
            {
                return 0;
            }
        }
        ctx->ret = val;
        ctx->status = LU_RETURN;
        return 1;
    }
    case ST_LOCAL:
    {
        int n = stmt->u.local.nnames;
        lu_value_t vals[64];
        for (int i = 0; i < n; i++)
        {
            vals[i] = lu_v_nil();
        }
        for (int i = 0; i < stmt->u.local.values.len && i < n; i++)
        {
            if (!lu_eval_expr(ctx, stmt->u.local.values.items[i], &vals[i]))
            {
                return 0;
            }
        }
        for (int i = 0; i < n; i++)
        {
            if (!lu_scope_define(ctx, ctx->scope, stmt->u.local.names[i], vals[i]))
            {
                return 0;
            }
        }
        return 1;
    }
    case ST_ASSIGN:
    {
        int nt = stmt->u.assign.targets.len;
        int nv = stmt->u.assign.values.len;
        lu_value_t *vals = (lu_value_t *)lu_alloc(&ctx->arena,
                                                  (size_t)(nt > 0 ? nt : 1) * sizeof(lu_value_t));
        if (vals == NULL)
        {
            lu_set_error(ctx, "out of memory");
            return 0;
        }
        for (int i = 0; i < nt; i++)
        {
            vals[i] = lu_v_nil();
        }
        for (int i = 0; i < nv && i < nt; i++)
        {
            if (!lu_eval_expr(ctx, stmt->u.assign.values.items[i], &vals[i]))
            {
                return 0;
            }
        }
        for (int i = 0; i < nt; i++)
        {
            if (!lu_assign_target(ctx, stmt->u.assign.targets.items[i], vals[i]))
            {
                return 0;
            }
        }
        return 1;
    }
    case ST_IF:
    {
        for (int i = 0; i < stmt->u.ifs.nb; i++)
        {
            lu_value_t cond;
            if (!lu_eval_expr(ctx, stmt->u.ifs.branches[i].cond, &cond))
            {
                return 0;
            }
            if (lu_truthy(&cond))
            {
                return lu_run_scoped_block(ctx, stmt->u.ifs.branches[i].body);
            }
        }
        if (stmt->u.ifs.elsebody != NULL)
        {
            return lu_run_scoped_block(ctx, stmt->u.ifs.elsebody);
        }
        return 1;
    }
    case ST_WHILE:
    {
        long long guard = 0;
        for (;;)
        {
            lu_value_t cond;
            if (!lu_eval_expr(ctx, stmt->u.while_.cond, &cond))
            {
                return 0;
            }
            if (!lu_truthy(&cond))
            {
                break;
            }
            if (++guard > 10000000LL)
            {
                lu_set_error(ctx, "loop iteration limit exceeded");
                return 0;
            }
            if (!lu_run_scoped_block(ctx, stmt->u.while_.body))
            {
                return 0;
            }
            if (ctx->status == LU_BREAK)
            {
                ctx->status = LU_OK;
                break;
            }
            if (ctx->status != LU_OK)
            {
                break;
            }
        }
        return 1;
    }
    case ST_REPEAT:
    {
        long long guard = 0;
        for (;;)
        {
            if (++guard > 10000000LL)
            {
                lu_set_error(ctx, "loop iteration limit exceeded");
                return 0;
            }
            lu_scope_t *saved = ctx->scope;
            lu_scope_t *sc = lu_scope_new(ctx, saved);
            if (sc == NULL)
            {
                lu_set_error(ctx, "out of memory");
                return 0;
            }
            ctx->scope = sc;
            lu_exec_stmts(ctx, stmt->u.repeat_.body);
            if (ctx->status == LU_BREAK)
            {
                ctx->status = LU_OK;
                ctx->scope = saved;
                break;
            }
            if (ctx->status != LU_OK)
            {
                ctx->scope = saved;
                return ctx->status != LU_ERROR;
            }
            lu_value_t cond;
            int ok = lu_eval_expr(ctx, stmt->u.repeat_.cond, &cond);
            ctx->scope = saved;
            if (!ok)
            {
                return 0;
            }
            if (lu_truthy(&cond))
            {
                break;
            }
        }
        return 1;
    }
    case ST_FORNUM:
    {
        lu_value_t vstart, vstop, vstep;
        if (!lu_eval_expr(ctx, stmt->u.fornum.start, &vstart) ||
            !lu_eval_expr(ctx, stmt->u.fornum.stop, &vstop))
        {
            return 0;
        }
        double start = 0, stop = 0, step = 1;
        if (!lu_to_number(ctx, &vstart, &start) || !lu_to_number(ctx, &vstop, &stop))
        {
            lu_set_error(ctx, "'for' initial value must be a number");
            return 0;
        }
        if (stmt->u.fornum.step != NULL)
        {
            if (!lu_eval_expr(ctx, stmt->u.fornum.step, &vstep) ||
                !lu_to_number(ctx, &vstep, &step))
            {
                lu_set_error(ctx, "'for' step must be a number");
                return 0;
            }
        }
        if (step == 0)
        {
            lu_set_error(ctx, "'for' step is zero");
            return 0;
        }
        long long guard = 0;
        for (double i = start; (step > 0) ? (i <= stop) : (i >= stop); i += step)
        {
            if (++guard > 10000000LL)
            {
                lu_set_error(ctx, "loop iteration limit exceeded");
                return 0;
            }
            lu_scope_t *saved = ctx->scope;
            lu_scope_t *sc = lu_scope_new(ctx, saved);
            if (sc == NULL)
            {
                lu_set_error(ctx, "out of memory");
                return 0;
            }
            lu_scope_define(ctx, sc, stmt->u.fornum.var, lu_v_num(i));
            ctx->scope = sc;
            lu_exec_stmts(ctx, stmt->u.fornum.body);
            ctx->scope = saved;
            if (ctx->status == LU_BREAK)
            {
                ctx->status = LU_OK;
                break;
            }
            if (ctx->status != LU_OK)
            {
                return ctx->status != LU_ERROR;
            }
        }
        return 1;
    }
    case ST_FORIN:
    {
        /* 仅支持 pairs(t) / ipairs(t) 形式 */
        lu_expr_t *iter = stmt->u.forin.iter;
        if (iter->kind != EX_CALL || iter->u.call.callee->kind != EX_VAR ||
            iter->u.call.args.len != 1)
        {
            lu_set_error(ctx, "unsupported generic for iterator");
            return 0;
        }
        const char *iname = iter->u.call.callee->u.name->buf;
        int ipairs_mode = (strcmp(iname, "ipairs") == 0);
        int pairs_mode = (strcmp(iname, "pairs") == 0);
        if (!ipairs_mode && !pairs_mode)
        {
            lu_set_error(ctx, "unsupported generic for iterator '%s'", iname);
            return 0;
        }
        lu_value_t tv;
        if (!lu_eval_expr(ctx, iter->u.call.args.items[0], &tv))
        {
            return 0;
        }
        if (tv.type != V_TABLE)
        {
            lu_set_error(ctx, "'for' iterator expects a table");
            return 0;
        }
        lu_table_t *t = tv.u.tbl;
        long long guard = 0;
        for (int i = 0; i < t->alen; i++)
        {
            if (t->arr[i].type == V_NIL)
            {
                if (ipairs_mode)
                {
                    break;
                }
                continue;
            }
            if (++guard > 10000000LL)
            {
                lu_set_error(ctx, "loop iteration limit exceeded");
                return 0;
            }
            lu_scope_t *saved = ctx->scope;
            lu_scope_t *sc = lu_scope_new(ctx, saved);
            if (sc == NULL)
            {
                lu_set_error(ctx, "out of memory");
                return 0;
            }
            lu_scope_define(ctx, sc, stmt->u.forin.names[0], lu_v_num((double)(i + 1)));
            if (stmt->u.forin.nnames >= 2)
            {
                lu_scope_define(ctx, sc, stmt->u.forin.names[1], t->arr[i]);
            }
            ctx->scope = sc;
            lu_exec_stmts(ctx, stmt->u.forin.body);
            ctx->scope = saved;
            if (ctx->status == LU_BREAK)
            {
                ctx->status = LU_OK;
                break;
            }
            if (ctx->status != LU_OK)
            {
                return ctx->status != LU_ERROR;
            }
        }
        if (pairs_mode && ctx->status == LU_OK)
        {
            for (int i = 0; i < t->hlen; i++)
            {
                if (++guard > 10000000LL)
                {
                    lu_set_error(ctx, "loop iteration limit exceeded");
                    return 0;
                }
                lu_scope_t *saved = ctx->scope;
                lu_scope_t *sc = lu_scope_new(ctx, saved);
                if (sc == NULL)
                {
                    lu_set_error(ctx, "out of memory");
                    return 0;
                }
                lu_scope_define(ctx, sc, stmt->u.forin.names[0], lu_v_str(t->hkeys[i]));
                if (stmt->u.forin.nnames >= 2)
                {
                    lu_scope_define(ctx, sc, stmt->u.forin.names[1], t->hvals[i]);
                }
                ctx->scope = sc;
                lu_exec_stmts(ctx, stmt->u.forin.body);
                ctx->scope = saved;
                if (ctx->status == LU_BREAK)
                {
                    ctx->status = LU_OK;
                    break;
                }
                if (ctx->status != LU_OK)
                {
                    return ctx->status != LU_ERROR;
                }
            }
        }
        return 1;
    }
    case ST_CALL:
    {
        lu_value_t ignored;
        return lu_eval_expr(ctx, stmt->u.call.call, &ignored);
    }
    case ST_BREAK:
        ctx->status = LU_BREAK;
        return 1;
    case ST_DO:
        return lu_run_scoped_block(ctx, stmt->u.while_.body);
    default:
        lu_set_error(ctx, "internal error: unknown statement");
        return 0;
    }
}

static int lu_exec_stmts(lu_ctx_t *ctx, lu_block_t *b)
{
    if (b == NULL)
    {
        return 1;
    }
    for (int i = 0; i < b->len; i++)
    {
        if (!lu_exec_stmt(ctx, b->stmts[i]))
        {
            return 0;
        }
        if (ctx->status != LU_OK)
        {
            return ctx->status != LU_ERROR;
        }
    }
    return 1;
}

/* ============================================================
 * 全局环境构造
 * ============================================================ */

static void lu_register_func(lu_ctx_t *ctx, lu_scope_t *sc, const char *name, lu_builtin_fn fn)
{
    lu_func_t *f = (lu_func_t *)lu_alloc(&ctx->arena, sizeof(lu_func_t));
    if (f == NULL)
    {
        return;
    }
    f->kind = 0;
    f->name = lu_sds_from_cstr(&ctx->arena, name);
    f->builtin = fn;
    lu_scope_define(ctx, sc, f->name, lu_v_fn(f));
}

static void lu_register_lib(lu_ctx_t *ctx, const char *libname, const char *const *fields,
                            int nfields, lu_builtin_fn fn)
{
    lu_table_t *t = lu_table_new(ctx);
    if (t == NULL)
    {
        return;
    }
    for (int i = 0; i < nfields; i++)
    {
        lu_func_t *f = (lu_func_t *)lu_alloc(&ctx->arena, sizeof(lu_func_t));
        if (f == NULL)
        {
            continue;
        }
        f->kind = 0;
        f->name = lu_sds_from_cstr(&ctx->arena, fields[i]);
        f->builtin = fn;
        lu_value_t key = lu_v_str(lu_sds_from_cstr(&ctx->arena, fields[i]));
        lu_table_hash_set(ctx, t, key.u.str, lu_v_fn(f));
    }
    sds_t *lname = lu_sds_from_cstr(&ctx->arena, libname);
    lu_scope_define(ctx, ctx->globals, lname, lu_v_tbl(t));
}

static void lu_setup_globals(lu_ctx_t *ctx)
{
    ctx->globals = lu_scope_new(ctx, NULL);
    ctx->scope = ctx->globals;
    lu_register_func(ctx, ctx->globals, "tonumber", lu_builtin_global);
    lu_register_func(ctx, ctx->globals, "tostring", lu_builtin_global);
    lu_register_func(ctx, ctx->globals, "type", lu_builtin_global);
    lu_register_func(ctx, ctx->globals, "error", lu_builtin_global);
    lu_register_func(ctx, ctx->globals, "assert", lu_builtin_global);
    lu_register_func(ctx, ctx->globals, "pcall", lu_builtin_global);
    lu_register_func(ctx, ctx->globals, "print", lu_builtin_global);
    lu_register_func(ctx, ctx->globals, "collectgarbage", lu_builtin_global);
    static const char *redis_fields[] = {
        "call", "pcall", "error_reply", "status_reply", "sha1hex", "log",
        "replicate_commands", "setresp", "set_repl", "breakpoint", "debug",
    };
    lu_register_lib(ctx, "redis", redis_fields, 11, lu_builtin_redis);
    static const char *string_fields[] = {
        "len", "upper", "lower", "sub", "rep", "reverse", "format",
    };
    lu_register_lib(ctx, "string", string_fields, 7, lu_builtin_string);
    static const char *table_fields[] = {"insert", "remove", "concat"};
    lu_register_lib(ctx, "table", table_fields, 3, lu_builtin_table);
    static const char *math_fields[] = {"floor", "ceil", "abs", "max", "min", "sqrt"};
    lu_register_lib(ctx, "math", math_fields, 6, lu_builtin_math);
    static const char *cjson_fields[] = {"encode"};
    lu_register_lib(ctx, "cjson", cjson_fields, 1, lu_builtin_cjson);
}

/* ============================================================
 * 回复转换与脚本执行入口
 * ============================================================ */

static void lu_reply_value(cache_client_t *c, const lu_value_t *v, int depth)
{
    if (depth > 64)
    {
        c->w.null(&c->w);
        return;
    }
    switch (v->type)
    {
    case V_NIL:
        c->w.null(&c->w);
        break;
    case V_BOOL:
        if (v->u.b)
        {
            c->w.integer(&c->w, 1);
        }
        else
        {
            c->w.null(&c->w);
        }
        break;
    case V_NUM:
        c->w.integer(&c->w, (long long)v->u.num);
        break;
    case V_STR:
        c->w.bulk_sds(&c->w, v->u.str);
        break;
    case V_ERROR:
        c->w.error(&c->w, "%s", v->u.str->buf);
        break;
    case V_TABLE:
    {
        lu_table_t *t = v->u.tbl;
        /* err / ok 约定 */
        for (int i = 0; i < t->hlen; i++)
        {
            if (sds_eq_case_cstr(t->hkeys[i], "err") && t->hvals[i].type == V_STR)
            {
                c->w.error(&c->w, "%s", t->hvals[i].u.str->buf);
                return;
            }
        }
        for (int i = 0; i < t->hlen; i++)
        {
            if (sds_eq_case_cstr(t->hkeys[i], "ok") && t->hvals[i].type == V_STR)
            {
                c->w.simple(&c->w, t->hvals[i].u.str->buf);
                return;
            }
        }
        c->w.array(&c->w, t->alen);
        for (int i = 0; i < t->alen; i++)
        {
            lu_reply_value(c, &t->arr[i], depth + 1);
        }
        break;
    }
    default:
        c->w.null(&c->w);
        break;
    }
}

/* 发送缓存错误：调用者上下文可能已经被释放，先写到 c 里 */
static void lu_reply_runtime_error(cache_client_t *c, const char *sha, const sds_t *errmsg,
                                   const char *compile_prefix)
{
    const char *msg = errmsg != NULL ? errmsg->buf : "unknown error";
    if (compile_prefix != NULL)
    {
        c->w.error(&c->w, "ERR %s", msg);
    }
    else
    {
        c->w.error(&c->w, "ERR Error running script (call to f_%s): %s", sha ? sha : "0", msg);
    }
}

static void lu_store_script(cache_server_t *s, const char *hex, const sds_t *script)
{
    sds_t *key = sds_from_cstr(hex);
    if (key == NULL)
    {
        return;
    }
    if (s->scripts->find(s->scripts, key) != NULL)
    {
        sds_free(key);
        return;
    }
    sds_t *val = sds_dup(script);
    if (val == NULL)
    {
        sds_free(key);
        return;
    }
    if (s->scripts->put(s->scripts, key, val) < 0)
    {
        sds_free(key);
        sds_free(val);
    }
}

static int lu_run_script(cache_server_t *s, cache_client_t *c, const sds_t *script,
                         const char *hex, int nkeys, sds_t **keys, int nargs, sds_t **args)
{
    lu_ctx_t *ctx = (lu_ctx_t *)calloc(1, sizeof(lu_ctx_t));
    if (ctx == NULL)
    {
        c->w.error(&c->w, "ERR out of memory");
        return -1;
    }
    ctx->s = s;
    ctx->caller = c;
    ctx->script_sha = lu_sds_from_cstr(&ctx->arena, hex);
    /* 词法分析 */
    tokvec_t toks;
    memset(&toks, 0, sizeof(toks));
    char lex_err[256];
    lex_err[0] = '\0';
    if (lu_lex(&ctx->arena, script->buf, script->len, &toks, lex_err, sizeof(lex_err)) != 0)
    {
        sds_t *em = sds_from_cstr(lex_err);
        lu_reply_runtime_error(c, hex, em, "1");
        sds_free(em);
        free(toks.items);
        lu_arena_free(&ctx->arena);
        free(ctx);
        return -1;
    }
    lu_parser_t parser;
    memset(&parser, 0, sizeof(parser));
    parser.toks = toks.items;
    parser.ntoks = toks.len;
    parser.pos = 0;
    parser.arena = &ctx->arena;
    lu_block_t *block = lu_parse_block(&parser);
    if (!parser.failed && lu_pcur(&parser)->type != TK_EOF)
    {
        lu_perr(&parser, "unexpected symbol");
    }
    if (parser.failed)
    {
        sds_t *em = sds_from_cstr(parser.err);
        lu_reply_runtime_error(c, hex, em, "1");
        sds_free(em);
        free(toks.items);
        lu_arena_free(&ctx->arena);
        free(ctx);
        return -1;
    }
    free(toks.items);
    toks.items = NULL;

    lu_setup_globals(ctx);
    /* KEYS / ARGV 表 */
    lu_table_t *kt = lu_table_new(ctx);
    lu_table_t *at = lu_table_new(ctx);
    if (kt == NULL || at == NULL)
    {
        c->w.error(&c->w, "ERR out of memory");
        lu_arena_free(&ctx->arena);
        free(ctx);
        return -1;
    }
    for (int i = 0; i < nkeys; i++)
    {
        sds_t *dup = lu_sds_new(&ctx->arena, keys[i]->buf, keys[i]->len);
        lu_table_array_set(ctx, kt, i + 1, lu_v_str(dup));
    }
    for (int i = 0; i < nargs; i++)
    {
        sds_t *dup = lu_sds_new(&ctx->arena, args[i]->buf, args[i]->len);
        lu_table_array_set(ctx, at, i + 1, lu_v_str(dup));
    }
    lu_scope_define(ctx, ctx->globals, lu_sds_from_cstr(&ctx->arena, "KEYS"), lu_v_tbl(kt));
    lu_scope_define(ctx, ctx->globals, lu_sds_from_cstr(&ctx->arena, "ARGV"), lu_v_tbl(at));

    /* 顶层作用域（局部变量在脚本结束后释放） */
    lu_scope_t *top = lu_scope_new(ctx, ctx->globals);
    ctx->scope = top;
    ctx->status = LU_OK;
    ctx->ret = lu_v_nil();
    lu_exec_stmts(ctx, block);

    if (ctx->status == LU_ERROR)
    {
        lu_reply_runtime_error(c, hex, ctx->errmsg, NULL);
    }
    else if (ctx->status == LU_RETURN)
    {
        lu_reply_value(c, &ctx->ret, 0);
    }
    else
    {
        c->w.null(&c->w);
    }
    if (ctx->fake_inited && ctx->fake.out != NULL)
    {
        sds_free(ctx->fake.out);
        ctx->fake.out = NULL;
    }
    lu_arena_free(&ctx->arena);
    free(ctx);
    return 0;
}

/* ============================================================
 * EVAL / EVALSHA / SCRIPT 命令
 * ============================================================ */

static void lu_cmd_eval_common(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv,
                               int by_sha)
{
    if (argc < 3)
    {
        cache_reply_arity(c, by_sha ? "evalsha" : "eval");
        return;
    }
    long long numkeys = 0;
    if (!cache_arg_ll(c, argv[2], &numkeys))
    {
        return;
    }
    if (numkeys < 0)
    {
        c->w.error(&c->w, "ERR Number of keys can't be negative");
        return;
    }
    if (numkeys > (long long)(argc - 3))
    {
        c->w.error(&c->w, "ERR Number of keys can't be greater than number of args");
        return;
    }
    sds_t *script = NULL;
    sds_t *owned_script = NULL;
    char hex[41];
    if (by_sha)
    {
        char lowered[41];
        size_t n = argv[1]->len < 40 ? argv[1]->len : 40;
        for (size_t i = 0; i < n; i++)
        {
            lowered[i] = (char)tolower((unsigned char)argv[1]->buf[i]);
        }
        lowered[n] = '\0';
        if (n != 40)
        {
            c->w.error(&c->w, "NOSCRIPT No matching script. Please use EVAL.");
            return;
        }
        sds_t *key = sds_from_cstr(lowered);
        if (key == NULL)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        sds_t *val = (sds_t *)s->scripts->find(s->scripts, key);
        if (val == NULL)
        {
            sds_free(key);
            c->w.error(&c->w, "NOSCRIPT No matching script. Please use EVAL.");
            return;
        }
        script = val;
        sds_free(key);
        memcpy(hex, lowered, 41);
    }
    else
    {
        script = argv[1];
        cache_sha1_hex((const unsigned char *)script->buf, script->len, hex);
        lu_store_script(s, hex, script);
        owned_script = NULL;
    }
    int nkeys = (int)numkeys;
    int nargs = argc - 3 - nkeys;
    sds_t **keys = (nkeys > 0) ? argv + 3 : NULL;
    sds_t **args = (nargs > 0) ? argv + 3 + nkeys : NULL;
    lu_run_script(s, c, script, hex, nkeys, keys, nargs, args);
    (void)owned_script;
}

void cache_script_cmd_eval(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv, int by_sha)
{
    lu_cmd_eval_common(s, c, argc, argv, by_sha);
}

void cache_script_cmd_script(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc < 2)
    {
        cache_reply_arity(c, "script");
        return;
    }
    const sds_t *sub = argv[1];
    if (sds_eq_case_cstr(sub, "load"))
    {
        if (argc != 3)
        {
            cache_reply_arity(c, "script|load");
            return;
        }
        char hex[41];
        cache_sha1_hex((const unsigned char *)argv[2]->buf, argv[2]->len, hex);
        lu_store_script(s, hex, argv[2]);
        c->w.bulk_cstr(&c->w, hex);
        return;
    }
    if (sds_eq_case_cstr(sub, "exists"))
    {
        c->w.array(&c->w, argc - 2);
        for (int i = 2; i < argc; i++)
        {
            char lowered[41];
            size_t n = argv[i]->len < 40 ? argv[i]->len : 40;
            for (size_t k = 0; k < n; k++)
            {
                lowered[k] = (char)tolower((unsigned char)argv[i]->buf[k]);
            }
            lowered[n] = '\0';
            int exists = 0;
            if (n == 40)
            {
                sds_t *key = sds_from_cstr(lowered);
                if (key != NULL)
                {
                    exists = s->scripts->find(s->scripts, key) != NULL;
                    sds_free(key);
                }
            }
            c->w.integer(&c->w, exists ? 1 : 0);
        }
        return;
    }
    if (sds_eq_case_cstr(sub, "flush"))
    {
        if (argc > 3)
        {
            cache_reply_arity(c, "script|flush");
            return;
        }
        if (argc == 3 && !sds_eq_case_cstr(argv[2], "async") && !sds_eq_case_cstr(argv[2], "sync"))
        {
            c->w.error(&c->w, "ERR SCRIPT FLUSH only support SYNC|ASYNC option");
            return;
        }
        s->scripts->clear(s->scripts);
        c->w.simple(&c->w, "OK");
        return;
    }
    if (sds_eq_case_cstr(sub, "kill"))
    {
        c->w.error(&c->w, "NOTBUSY No scripts in execution right now.");
        return;
    }
    if (sds_eq_case_cstr(sub, "debug"))
    {
        c->w.simple(&c->w, "OK");
        return;
    }
    if (sds_eq_case_cstr(sub, "help"))
    {
        c->w.array(&c->w, 5);
        c->w.bulk_cstr(&c->w, "SCRIPT <subcommand> [<arg> [value] [opt] ...]. Subcommands are:");
        c->w.bulk_cstr(&c->w, "EXISTS <sha1> [<sha1> ...]");
        c->w.bulk_cstr(&c->w, "FLUSH [ASYNC|SYNC]");
        c->w.bulk_cstr(&c->w, "LOAD <script>");
        c->w.bulk_cstr(&c->w, "KILL");
        return;
    }
    c->w.error(&c->w, "ERR Unknown subcommand or wrong number of arguments for '%s'. Try SCRIPT HELP.",
               sub->buf);
}