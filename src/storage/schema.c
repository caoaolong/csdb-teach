#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"
#include "page.h"
#include "pager.h"
#include "record.h"
#include "schema.h"
#include "vrow.h"
#include "redo.h"

/* 行宽下限：空闲槽链的 next 指针借用行内 [8,16)，行宽小于 16 会越界到下一槽 */
#define GEN_ROW_MIN 16

/* 旧版 GSC1 结构（只用于读取历史数据文件） */
typedef struct
{
    char name[GEN_NAME_LEN];
    uint8_t type;
    uint8_t not_null;
    uint8_t has_default;
    uint8_t pad;
    uint16_t width;
    uint16_t arg1;
    uint16_t arg2;
    uint16_t off;
    char dflt[GEN_DEFAULT_LEN];
} gcol_def_v1_t;

typedef struct
{
    uint32_t magic;
    uint8_t version;
    uint8_t ncols;
    uint8_t row_hdr;
    uint8_t reserved;
    uint16_t row_size;
    uint16_t reserved2;
    gcol_def_v1_t cols[16];
} table_schema_v1_t;

_Static_assert(sizeof(gcol_def_v1_t) == 76, "legacy gcol_def_v1_t must be 76 bytes");
_Static_assert(sizeof(table_schema_v1_t) == 1228, "legacy table_schema_v1_t must be 1228 bytes");

static int ci_eq(const char *a, const char *b)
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

static int dec_width(int p, int s)
{
    /* 整数位 p-s（至少 1 位 0）+ 小数点（s>0）+ 小数 s 位 + 符号位 */
    return p + 1 + (s > 0 ? 1 : 0);
}

/* 旧定长行兼容路径的列宽；0 表示该列无法用定长行表示（text/blob） */
static int legacy_col_width(const gcol_def_t *c)
{
    int uns = (c->flags & GCOL_F_UNSIGNED) ? 1 : 0;
    switch ((gcol_type_t)c->type)
    {
    case GCOL_DECIMAL:
        return dec_width((int)c->arg1, (int)c->arg2);
    case GCOL_TINYINT:
        return uns ? 3 : 4;
    case GCOL_SMALLINT:
        return uns ? 5 : 6;
    case GCOL_INT:
        return uns ? 10 : 11;
    case GCOL_BIGINT:
        return 20;
    case GCOL_VARCHAR:
    case GCOL_CHAR:
        return (int)c->arg1;
    case GCOL_DATE:
        return 10;
    case GCOL_TIME:
        return 8 + ((c->arg1 > 0) ? 1 + (int)c->arg1 : 0);
    case GCOL_DATETIME:
    case GCOL_TIMESTAMP:
        return 19 + ((c->arg1 > 0) ? 1 + (int)c->arg1 : 0);
    case GCOL_TEXT:
    case GCOL_BLOB:
    default:
        return 0;
    }
}

int schema_col_width(const gcol_def_t *c)
{
    if (c == NULL)
    {
        return 0;
    }
    return legacy_col_width(c);
}

void schema_type_name(const gcol_def_t *c, char *out, size_t cap)
{
    if (c == NULL || out == NULL || cap == 0)
    {
        return;
    }
    const char *base = "unknown";
    char tmp[48];
    switch ((gcol_type_t)c->type)
    {
    case GCOL_DECIMAL:
        snprintf(tmp, sizeof(tmp), "decimal(%u,%u)", (unsigned)c->arg1, (unsigned)c->arg2);
        base = tmp;
        break;
    case GCOL_TINYINT:
        base = "tinyint";
        break;
    case GCOL_SMALLINT:
        base = "smallint";
        break;
    case GCOL_INT:
        base = "int";
        break;
    case GCOL_BIGINT:
        base = "bigint";
        break;
    case GCOL_VARCHAR:
        snprintf(tmp, sizeof(tmp), "varchar(%u)", (unsigned)c->arg1);
        base = tmp;
        break;
    case GCOL_CHAR:
        snprintf(tmp, sizeof(tmp), "char(%u)", (unsigned)c->arg1);
        base = tmp;
        break;
    case GCOL_TEXT:
        base = "text";
        break;
    case GCOL_BLOB:
        base = "blob";
        break;
    case GCOL_DATE:
        base = "date";
        break;
    case GCOL_TIME:
        if (c->arg1 > 0)
        {
            snprintf(tmp, sizeof(tmp), "time(%u)", (unsigned)c->arg1);
            base = tmp;
        }
        else
        {
            base = "time";
        }
        break;
    case GCOL_DATETIME:
        if (c->arg1 > 0)
        {
            snprintf(tmp, sizeof(tmp), "datetime(%u)", (unsigned)c->arg1);
            base = tmp;
        }
        else
        {
            base = "datetime";
        }
        break;
    case GCOL_TIMESTAMP:
        if (c->arg1 > 0)
        {
            snprintf(tmp, sizeof(tmp), "timestamp(%u)", (unsigned)c->arg1);
            base = tmp;
        }
        else
        {
            base = "timestamp";
        }
        break;
    default:
        break;
    }
    int is_num = (c->type == GCOL_DECIMAL || c->type == GCOL_TINYINT ||
                  c->type == GCOL_SMALLINT || c->type == GCOL_INT ||
                  c->type == GCOL_BIGINT);
    if (is_num && (c->flags & GCOL_F_UNSIGNED))
    {
        snprintf(out, cap, "%s unsigned", base);
    }
    else
    {
        snprintf(out, cap, "%s", base);
    }
}

int schema_build(table_schema_t *out, const gcol_def_t *defs, int ncols,
                 const gkey_def_t *keys, int nkeys, uint64_t auto_inc,
                 char *err, size_t errcap)
{
    if (out == NULL || defs == NULL)
    {
        return -1;
    }
    if (ncols <= 0 || ncols > GEN_MAX_COLS)
    {
        if (err != NULL && errcap > 0)
        {
            snprintf(err, errcap, "列数须在 1..%d 之间", GEN_MAX_COLS);
        }
        return -1;
    }
    if (nkeys < 0 || nkeys > GEN_MAX_KEYS || (nkeys > 0 && keys == NULL))
    {
        if (err != NULL && errcap > 0)
        {
            snprintf(err, errcap, "键数量超出上限 %d", GEN_MAX_KEYS);
        }
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->magic = TABLE_SCHEMA_MAGIC;
    out->version = 2;
    out->ncols = (uint8_t)ncols;
    out->nkeys = (uint8_t)nkeys;
    out->auto_inc64 = auto_inc;
    out->auto_inc = (uint32_t)(auto_inc & 0xffffffffu);

    for (int i = 0; i < ncols; i++)
    {
        gcol_def_t c;
        memset(&c, 0, sizeof(c));
        c = defs[i];
        c.name[GEN_NAME_LEN - 1] = '\0';
        c.dflt[GEN_DEFAULT_LEN - 1] = '\0';
        if (c.name[0] == '\0')
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "第 %d 列缺少列名", i + 1);
            }
            return -1;
        }
        for (int j = 0; j < i; j++)
        {
            if (ci_eq(out->cols[j].name, c.name))
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列名重复: %s", c.name);
                }
                return -1;
            }
        }
        switch ((gcol_type_t)c.type)
        {
        case GCOL_DECIMAL:
            if (c.arg1 < 1 || c.arg1 > 18 || c.arg2 > c.arg1)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列 %s 的 decimal 精度非法（要求 1<=p<=18, 0<=s<=p）",
                             c.name);
                }
                return -1;
            }
            break;
        case GCOL_TINYINT:
        case GCOL_SMALLINT:
        case GCOL_INT:
        case GCOL_BIGINT:
            /* arg1 为可选显示宽度，仅保存不参与计算 */
            c.arg2 = 0;
            break;
        case GCOL_VARCHAR:
        case GCOL_CHAR:
            if (c.arg1 < 1)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列 %s 的长度非法 %u（要求 1..65535）", c.name,
                             (unsigned)c.arg1);
                }
                return -1;
            }
            c.arg2 = 0;
            break;
        case GCOL_TEXT:
        case GCOL_BLOB:
            c.arg1 = 0;
            c.arg2 = 0;
            break;
        case GCOL_DATE:
            c.arg1 = 0;
            c.arg2 = 0;
            break;
        case GCOL_TIME:
        case GCOL_DATETIME:
        case GCOL_TIMESTAMP:
            if (c.arg1 > 6)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列 %s 的时间精度非法 %u（要求 0..6）", c.name,
                             (unsigned)c.arg1);
                }
                return -1;
            }
            c.arg2 = 0;
            break;
        default:
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 的类型不支持", c.name);
            }
            return -1;
        }
        c.dflt_len = (uint16_t)strlen(c.dflt);
        if ((c.flags & GCOL_F_DEFAULT_NOW) && c.dflt_len == 0)
        {
            snprintf(c.dflt, sizeof(c.dflt), "CURRENT_TIMESTAMP");
            c.dflt_len = (uint16_t)strlen(c.dflt);
        }
        out->cols[i] = c;
    }

    /* 旧定长行兼容布局：仅 16 列以内且全部定长、总宽不超单页时启用 */
    int legacy = (ncols <= 16);
    uint32_t off = GEN_ROW_HDR;
    if (legacy)
    {
        for (int i = 0; i < ncols; i++)
        {
            int w = legacy_col_width(&out->cols[i]);
            if (w <= 0 || (uint32_t)w > PAGE_BODY_SIZE || off + (uint32_t)w > PAGE_BODY_SIZE)
            {
                legacy = 0;
                break;
            }
            out->cols[i].off = off;
            off += (uint32_t)w;
        }
    }
    if (legacy)
    {
        if (off < GEN_ROW_MIN)
        {
            off = GEN_ROW_MIN;
        }
        out->row_size = (uint16_t)off;
    }
    else
    {
        for (int i = 0; i < ncols; i++)
        {
            out->cols[i].off = 0;
        }
        out->row_size = 0; /* 变长行，Phase 4 接入 */
    }

    int pk_seen = 0;
    for (int k = 0; k < nkeys; k++)
    {
        const gkey_def_t *src = &keys[k];
        if (src->kind < GKEY_PK || src->kind > GKEY_FK)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "第 %d 个键的类型非法", k + 1);
            }
            return -1;
        }
        if (src->ncols < 1 || src->ncols > GEN_KEY_MAX_COLS)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "键 %.*s 的列数非法（要求 1..%d）", GEN_NAME_LEN,
                         src->name, GEN_KEY_MAX_COLS);
            }
            return -1;
        }
        if (src->kind == GKEY_PK)
        {
            if (pk_seen)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "主键定义重复");
                }
                return -1;
            }
            pk_seen = 1;
        }
        gkey_def_t kd;
        memset(&kd, 0, sizeof(kd));
        snprintf(kd.name, sizeof(kd.name), "%.31s", src->name);
        if (kd.name[0] == '\0')
        {
            snprintf(kd.name, sizeof(kd.name), "%s%d",
                     src->kind == GKEY_PK ? "PRIMARY" :
                     (src->kind == GKEY_UNIQUE ? "uk" : (src->kind == GKEY_FK ? "fk" : "idx")),
                     k + 1);
        }
        kd.kind = src->kind;
        kd.ncols = src->ncols;
        for (int j = 0; j < (int)src->ncols; j++)
        {
            int idx = src->cols[j];
            if (idx < 0 || idx >= ncols)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "键 %s 引用了不存在的列下标 %d", kd.name, idx);
                }
                return -1;
            }
            if (src->kind == GKEY_PK && !(out->cols[idx].flags & GCOL_F_NOT_NULL))
            {
                /* 与 MySQL 一致：主键列隐式升级为 NOT NULL */
                out->cols[idx].flags = (uint8_t)(out->cols[idx].flags | GCOL_F_NOT_NULL);
            }
            kd.cols[j] = (uint8_t)idx;
        }
        out->keys[k] = kd;
    }
    return 0;
}

int schema_from_coldefs(table_schema_t *out, const gcol_def_t *defs, int ncols,
                        char *err, size_t errcap)
{
    return schema_build(out, defs, ncols, NULL, 0, 0, err, errcap);
}

int schema_col_index(const table_schema_t *s, const char *name)
{
    if (s == NULL || name == NULL)
    {
        return -1;
    }
    for (int i = 0; i < (int)s->ncols; i++)
    {
        if (ci_eq(s->cols[i].name, name))
        {
            return i;
        }
    }
    return -1;
}

/* 十进制文本按 decimal(p,s) 规范化到 out（如 '800' -> '800.00'，'7369' -> '7369'）。
 * 成功 0；非法返回 -1。 */
static int parse_decimal(const char *text, int p, int s, char *out, size_t cap)
{
    const char *q = text;
    while (*q == ' ' || *q == '\t')
    {
        q++;
    }
    int neg = 0;
    if (*q == '-')
    {
        neg = 1;
        q++;
    }
    else if (*q == '+')
    {
        q++;
    }
    const char *ip = q;
    while (isdigit((unsigned char)*q))
    {
        q++;
    }
    size_t ilen = (size_t)(q - ip);
    if (ilen == 0)
    {
        return -1;
    }
    const char *fp = NULL;
    size_t flen = 0;
    if (*q == '.')
    {
        q++;
        fp = q;
        while (isdigit((unsigned char)*q))
        {
            q++;
        }
        flen = (size_t)(q - fp);
    }
    if (*q != '\0')
    {
        return -1;
    }
    if ((int)ilen > p - s)
    {
        return -1;
    }
    if ((int)flen > s)
    {
        /* 多出的低位必须全为 0（教学版不做四舍五入） */
        if (flen > (size_t)s)
        {
            for (size_t i = (size_t)s; i < flen; i++)
            {
                if (fp[i] != '0')
                {
                    return -1;
                }
            }
        }
    }
    /* 输出：符号 + 整数位 + '.' + s 位小数 */
    size_t pos = 0;
    int n = snprintf(out + pos, cap - pos, "%s%.*s", neg ? "-" : "", (int)ilen, ip);
    if (n < 0 || (size_t)n >= cap - pos)
    {
        return -1;
    }
    pos += (size_t)n;
    if (s > 0)
    {
        n = snprintf(out + pos, cap - pos, ".");
        if (n < 0 || (size_t)n >= cap - pos)
        {
            return -1;
        }
        pos += (size_t)n;
        for (int i = 0; i < s; i++)
        {
            char ch = (i < (int)flen) ? fp[i] : '0';
            if (pos + 1 >= cap)
            {
                return -1;
            }
            out[pos++] = ch;
        }
    }
    if (pos >= cap)
    {
        return -1;
    }
    out[pos] = '\0';
    return 0;
}

static int valid_date(const char *v, char *out, size_t cap)
{
    size_t n = strlen(v);
    if (n < 10)
    {
        return -1;
    }
    if (v[4] != '-' || v[7] != '-')
    {
        return -1;
    }
    for (int i = 0; i < 10; i++)
    {
        if (i == 4 || i == 7)
        {
            continue;
        }
        if (!isdigit((unsigned char)v[i]))
        {
            return -1;
        }
    }
    if (n > 10)
    {
        /* 允许 'YYYY-MM-DD 00:00:00' 形式，取日期部分 */
        if (v[10] != ' ')
        {
            return -1;
        }
    }
    int mon = (v[5] - '0') * 10 + (v[6] - '0');
    int day = (v[8] - '0') * 10 + (v[9] - '0');
    if (mon < 1 || mon > 12 || day < 1 || day > 31)
    {
        return -1;
    }
    if (cap < 11)
    {
        return -1;
    }
    memcpy(out, v, 10);
    out[10] = '\0';
    return 0;
}

static int norm_2digit(const char *v, size_t pos, int *out)
{
    if (!isdigit((unsigned char)v[pos]) || !isdigit((unsigned char)v[pos + 1]))
    {
        return -1;
    }
    *out = (v[pos] - '0') * 10 + (v[pos + 1] - '0');
    return 0;
}

/* 校验并规范化 DATETIME/TIMESTAMP：YYYY-MM-DD HH:MM:SS[.ffffff]，保留 prec 位小数 */
static int normalize_datetime(const char *v, int prec, char *out, size_t cap)
{
    size_t n = strlen(v);
    if (n < 19 || v[4] != '-' || v[7] != '-' || v[10] != ' ' || v[13] != ':' ||
        v[16] != ':')
    {
        return -1;
    }
    for (size_t i = 0; i < 19; i++)
    {
        if (i == 4 || i == 7 || i == 10 || i == 13 || i == 16)
        {
            continue;
        }
        if (!isdigit((unsigned char)v[i]))
        {
            return -1;
        }
    }
    int mon = 0, day = 0, hh = 0, mi = 0, ss = 0;
    if (norm_2digit(v, 5, &mon) != 0 || norm_2digit(v, 8, &day) != 0 ||
        norm_2digit(v, 11, &hh) != 0 || norm_2digit(v, 14, &mi) != 0 ||
        norm_2digit(v, 17, &ss) != 0)
    {
        return -1;
    }
    if (mon < 1 || mon > 12 || day < 1 || day > 31 || hh > 23 || mi > 59 || ss > 59)
    {
        return -1;
    }
    const char *frac = NULL;
    size_t flen = 0;
    if (n > 19)
    {
        if (v[19] != '.')
        {
            return -1;
        }
        frac = v + 20;
        flen = n - 20;
        if (flen == 0 || flen > 6)
        {
            return -1;
        }
        for (size_t i = 0; i < flen; i++)
        {
            if (!isdigit((unsigned char)frac[i]))
            {
                return -1;
            }
        }
    }
    size_t outlen = 19 + (prec > 0 ? 1u + (size_t)prec : 0u);
    if (out != NULL)
    {
        if (cap <= outlen)
        {
            return -1;
        }
        memcpy(out, v, 19);
        if (prec > 0)
        {
            out[19] = '.';
            for (int i = 0; i < prec; i++)
            {
                out[20 + i] = (frac != NULL && (size_t)i < flen) ? frac[i] : '0';
            }
        }
        out[outlen] = '\0';
    }
    return 0;
}

/* 校验并规范化 TIME：HH:MM:SS[.ffffff]，保留 prec 位小数 */
static int normalize_time(const char *v, int prec, char *out, size_t cap)
{
    size_t n = strlen(v);
    if (n < 8 || v[2] != ':' || v[5] != ':')
    {
        return -1;
    }
    for (size_t i = 0; i < 8; i++)
    {
        if (i == 2 || i == 5)
        {
            continue;
        }
        if (!isdigit((unsigned char)v[i]))
        {
            return -1;
        }
    }
    int hh = 0, mi = 0, ss = 0;
    if (norm_2digit(v, 0, &hh) != 0 || norm_2digit(v, 3, &mi) != 0 ||
        norm_2digit(v, 6, &ss) != 0)
    {
        return -1;
    }
    if (hh > 23 || mi > 59 || ss > 59)
    {
        return -1;
    }
    const char *frac = NULL;
    size_t flen = 0;
    if (n > 8)
    {
        if (v[8] != '.')
        {
            return -1;
        }
        frac = v + 9;
        flen = n - 9;
        if (flen == 0 || flen > 6)
        {
            return -1;
        }
        for (size_t i = 0; i < flen; i++)
        {
            if (!isdigit((unsigned char)frac[i]))
            {
                return -1;
            }
        }
    }
    size_t outlen = 8 + (prec > 0 ? 1u + (size_t)prec : 0u);
    if (out != NULL)
    {
        if (cap <= outlen)
        {
            return -1;
        }
        memcpy(out, v, 8);
        if (prec > 0)
        {
            out[8] = '.';
            for (int i = 0; i < prec; i++)
            {
                out[9 + i] = (frac != NULL && (size_t)i < flen) ? frac[i] : '0';
            }
        }
        out[outlen] = '\0';
    }
    return 0;
}

int schema_normalize_value(const gcol_def_t *c, const char *v,
                           char *out, size_t out_cap, size_t *out_len,
                           char *err, size_t errcap)
{
    if (c == NULL || v == NULL)
    {
        return -1;
    }
    size_t need = 0;
    const char *src = v;
    char tmp[128];
    if (c->type == GCOL_VARCHAR || c->type == GCOL_CHAR)
    {
        need = strlen(v);
        if (need > 65535u)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 的值过长（上限 65535 字节）", c->name);
            }
            return 1;
        }
        size_t chars = 0;
        for (size_t i = 0; i < need; i++)
        {
            if (((unsigned char)v[i] & 0xc0u) != 0x80u)
            {
                chars++;
            }
        }
        if (chars > (size_t)c->arg1)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 的值过长（上限 %u 字符）", c->name,
                         (unsigned)c->arg1);
            }
            return 1;
        }
    }
    else if (c->type == GCOL_TEXT || c->type == GCOL_BLOB)
    {
        need = strlen(v);
        if (need > 65535u)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 的值过长（上限 65535 字节）", c->name);
            }
            return 1;
        }
    }
    else
    {
        int uns = (c->flags & GCOL_F_UNSIGNED) ? 1 : 0;
        switch ((gcol_type_t)c->type)
        {
        case GCOL_DECIMAL:
            if (parse_decimal(v, (int)c->arg1, (int)c->arg2, tmp, sizeof(tmp)) != 0)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列 %s 的值 %.60s 不符合 decimal(%u,%u)", c->name, v,
                             (unsigned)c->arg1, (unsigned)c->arg2);
                }
                return 1;
            }
            break;
        case GCOL_TINYINT:
        case GCOL_SMALLINT:
        case GCOL_INT:
        case GCOL_BIGINT:
        {
            long long lo = 0, hi = 0;
            unsigned long long umax = 0;
            if (c->type == GCOL_TINYINT)
            {
                lo = -128;
                hi = 127;
                umax = 255ull;
            }
            else if (c->type == GCOL_SMALLINT)
            {
                lo = -32768;
                hi = 32767;
                umax = 65535ull;
            }
            else if (c->type == GCOL_INT)
            {
                lo = INT32_MIN;
                hi = INT32_MAX;
                umax = 4294967295ull;
            }
            else
            {
                lo = INT64_MIN;
                hi = INT64_MAX;
                umax = UINT64_MAX;
            }
            if (uns)
            {
                if (v[0] == '-')
                {
                    if (err != NULL && errcap > 0)
                    {
                        snprintf(err, errcap, "列 %s 需要无符号整数，当前: %.60s", c->name, v);
                    }
                    return 1;
                }
                char *end = NULL;
                errno = 0;
                unsigned long long x = strtoull(v, &end, 10);
                if (end == v || *end != '\0' || errno == ERANGE || x > umax)
                {
                    if (err != NULL && errcap > 0)
                    {
                        snprintf(err, errcap, "列 %s 需要无符号整数，当前: %.60s", c->name, v);
                    }
                    return 1;
                }
                snprintf(tmp, sizeof(tmp), "%llu", x);
            }
            else
            {
                char *end = NULL;
                errno = 0;
                long long x = strtoll(v, &end, 10);
                if (end == v || *end != '\0' || errno == ERANGE || x < lo || x > hi)
                {
                    if (err != NULL && errcap > 0)
                    {
                        snprintf(err, errcap, "列 %s 需要整数，当前: %.60s", c->name, v);
                    }
                    return 1;
                }
                snprintf(tmp, sizeof(tmp), "%lld", x);
            }
            break;
        }
        case GCOL_DATE:
            if (valid_date(v, tmp, sizeof(tmp)) != 0)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列 %s 需要日期 YYYY-MM-DD，当前: %.60s", c->name, v);
                }
                return 1;
            }
            break;
        case GCOL_TIME:
            if (normalize_time(v, (int)c->arg1, tmp, sizeof(tmp)) != 0)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列 %s 需要时间 HH:MM:SS，当前: %.60s", c->name, v);
                }
                return 1;
            }
            break;
        case GCOL_DATETIME:
        case GCOL_TIMESTAMP:
            if (normalize_datetime(v, (int)c->arg1, tmp, sizeof(tmp)) != 0)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列 %s 需要日期时间 YYYY-MM-DD HH:MM:SS，当前: %.60s",
                             c->name, v);
                }
                return 1;
            }
            break;
        default:
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 的类型不支持", c->name);
            }
            return 1;
        }
        src = tmp;
        need = strlen(tmp);
    }
    if (out_len != NULL)
    {
        *out_len = need;
    }
    if (out != NULL && out_cap > 0)
    {
        if (need + 1 > out_cap)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 的值缓冲区不足", c->name);
            }
            return -1;
        }
        memcpy(out, src, need);
        out[need] = '\0';
    }
    return 0;
}

int schema_encode_row(const table_schema_t *s, const char *const *vals,
                      uint32_t null_mask, int nvals,
                      unsigned char *row, size_t row_cap, char *err, size_t errcap)
{
    if (s == NULL || row == NULL || s->magic != TABLE_SCHEMA_MAGIC)
    {
        return -1;
    }
    if (s->row_size < GEN_ROW_MIN)
    {
        if (err != NULL && errcap > 0)
        {
            snprintf(err, errcap, "表使用变长行存储，当前版本暂不支持该表的 INSERT");
        }
        return -1;
    }
    if (row_cap < s->row_size)
    {
        return -1;
    }
    if (nvals != (int)s->ncols)
    {
        if (err != NULL && errcap > 0)
        {
            snprintf(err, errcap, "列数不匹配：表有 %u 列，VALUES 给了 %d 个",
                     (unsigned)s->ncols, nvals);
        }
        return -1;
    }
    memset(row, 0, s->row_size);
    row[0] = 1; /* 存活标志 */

    for (int i = 0; i < (int)s->ncols; i++)
    {
        const gcol_def_t *c = &s->cols[i];
        unsigned char *dst = row + c->off;
        int is_null = (null_mask & (1u << i)) ? 1 : 0;
        if (is_null)
        {
            if (c->flags & GCOL_F_NOT_NULL)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列 %s 为 NOT NULL，不能插入 NULL", c->name);
                }
                return -1;
            }
            /* NULL：位图标记，列区保持全 0 */
            continue;
        }
        const char *v = (vals != NULL) ? vals[i] : NULL;
        if (v == NULL)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 缺少值", c->name);
            }
            return -1;
        }
        int w = legacy_col_width(c);
        if (w <= 0)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 无法使用定长行存储", c->name);
            }
            return -1;
        }
        char tmp[128];
        size_t len = 0;
        int nrc = 0;
        if (c->type == GCOL_VARCHAR || c->type == GCOL_CHAR)
        {
            nrc = schema_normalize_value(c, v, NULL, 0, &len, err, errcap);
            if (nrc != 0)
            {
                return -1;
            }
            if (len > (size_t)w)
            {
                if (err != NULL && errcap > 0)
                {
                    snprintf(err, errcap, "列 %s 的值过长（上限 %d 字节）", c->name, w);
                }
                return -1;
            }
            memcpy(dst, v, len);
            memset(dst + len, 0, (size_t)w - len);
            continue;
        }
        nrc = schema_normalize_value(c, v, tmp, sizeof(tmp), &len, err, errcap);
        if (nrc != 0)
        {
            if (nrc == 1)
            {
                return -1;
            }
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 无法使用定长行存储", c->name);
            }
            return -1;
        }
        if (len > (size_t)w)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "列 %s 的值过长（上限 %d 字节）", c->name, w);
            }
            return -1;
        }
        memcpy(dst, tmp, len);
        memset(dst + len, 0, (size_t)w - len);
    }

    row[1] = (unsigned char)(null_mask & 0xffu);
    row[2] = (unsigned char)((null_mask >> 8) & 0xffu);
    return 0;
}

int schema_row_to_csv(const table_schema_t *s, const unsigned char *row,
                      char *out, size_t cap)
{
    if (s == NULL || row == NULL || out == NULL || cap == 0)
    {
        return -1;
    }
    if (s->row_size < GEN_ROW_MIN)
    {
        return -1;
    }
    unsigned short mask = (unsigned short)(row[1] | ((unsigned short)row[2] << 8));
    size_t pos = 0;
    out[0] = '\0';
    for (int i = 0; i < (int)s->ncols; i++)
    {
        const gcol_def_t *c = &s->cols[i];
        if (i > 0)
        {
            if (pos + 1 >= cap)
            {
                return -1;
            }
            out[pos++] = ',';
        }
        if (mask & (1u << i))
        {
            continue; /* NULL 输出空字段 */
        }
        int wi = legacy_col_width(c);
        if (wi <= 0)
        {
            return -1;
        }
        char raw[PAGE_BODY_SIZE + 1];
        size_t w = (size_t)wi;
        if (w > PAGE_BODY_SIZE)
        {
            w = PAGE_BODY_SIZE;
        }
        memcpy(raw, row + c->off, w);
        raw[w] = '\0';
        char esc[PAGE_BODY_SIZE * 2 + 2];
        csv_escape(raw, esc, sizeof(esc));
        size_t el = strlen(esc);
        if (pos + el + 1 > cap)
        {
            return -1;
        }
        memcpy(out + pos, esc, el);
        pos += el;
        out[pos] = '\0';
    }
    return 0;
}

/* Phase 7：动态 CSV 缓冲，避免定长 schema 行超过 2KB 时截断失败 */
typedef struct
{
    char *buf;
    size_t len;
    size_t cap;
} schema_sb_t;

static int schema_sb_need(schema_sb_t *sb, size_t extra)
{
    if (sb->len + extra + 1 <= sb->cap)
    {
        return 0;
    }
    size_t ncap = (sb->cap > 0) ? sb->cap : 256u;
    while (ncap < sb->len + extra + 1)
    {
        ncap *= 2u;
    }
    char *nb = (char *)realloc(sb->buf, ncap);
    if (nb == NULL)
    {
        return -1;
    }
    sb->buf = nb;
    sb->cap = ncap;
    return 0;
}

static int schema_sb_putn(schema_sb_t *sb, const char *s, size_t n)
{
    if (schema_sb_need(sb, n) != 0)
    {
        return -1;
    }
    memcpy(sb->buf + sb->len, s, n);
    sb->len += n;
    sb->buf[sb->len] = '\0';
    return 0;
}

static int schema_sb_field(schema_sb_t *sb, const char *v)
{
    int need_q = 0;
    for (const char *p = v; *p; p++)
    {
        if (*p == ',' || *p == '"' || *p == '\r' || *p == '\n')
        {
            need_q = 1;
            break;
        }
    }
    if (!need_q)
    {
        return schema_sb_putn(sb, v, strlen(v));
    }
    if (schema_sb_putn(sb, "\"", 1) != 0)
    {
        return -1;
    }
    for (const char *p = v; *p; p++)
    {
        if (*p == '"')
        {
            if (schema_sb_putn(sb, "\"\"", 2) != 0)
            {
                return -1;
            }
        }
        else if (schema_sb_putn(sb, p, 1) != 0)
        {
            return -1;
        }
    }
    return schema_sb_putn(sb, "\"", 1);
}

int schema_row_to_csv_alloc(const table_schema_t *s, const unsigned char *row,
                            char **csv_out)
{
    if (s == NULL || row == NULL || csv_out == NULL)
    {
        return -1;
    }
    *csv_out = NULL;
    if (s->row_size < GEN_ROW_MIN)
    {
        return -1;
    }
    schema_sb_t sb = { 0 };
    if (schema_sb_need(&sb, 16) != 0)
    {
        return -1;
    }
    sb.buf[0] = '\0';

    unsigned short mask = (unsigned short)(row[1] | ((unsigned short)row[2] << 8));
    for (int i = 0; i < (int)s->ncols; i++)
    {
        const gcol_def_t *c = &s->cols[i];
        if (i > 0 && schema_sb_putn(&sb, ",", 1) != 0)
        {
            free(sb.buf);
            return -1;
        }
        if (mask & (1u << i))
        {
            continue; /* NULL 输出空字段 */
        }
        int wi = legacy_col_width(c);
        if (wi <= 0)
        {
            free(sb.buf);
            return -1;
        }
        char raw[PAGE_BODY_SIZE + 1];
        size_t w = (size_t)wi;
        if (w > PAGE_BODY_SIZE)
        {
            w = PAGE_BODY_SIZE;
        }
        memcpy(raw, row + c->off, w);
        raw[w] = '\0';
        if (schema_sb_field(&sb, raw) != 0)
        {
            free(sb.buf);
            return -1;
        }
    }
    *csv_out = sb.buf;
    return 0;
}

int schema_store(pager_t *pg, uint32_t meta_page, const table_schema_t *s)
{
    if (meta_page == 0 || s == NULL)
    {
        return -1;
    }
    return pg->write(pg, (int64_t)meta_page * (int64_t)PAGE_SIZE + TABLE_SCHEMA_OFF,
                       s, sizeof(*s));
}

int schema_load(pager_t *pg, uint32_t meta_page, table_schema_t *out)
{
    if (meta_page == 0 || out == NULL)
    {
        return -1;
    }
    if (pg->read(pg, (int64_t)meta_page * (int64_t)PAGE_SIZE + TABLE_SCHEMA_OFF,
                 out, sizeof(*out)) != 0)
    {
        return -1;
    }
    if (out->magic == TABLE_SCHEMA_MAGIC && out->version == 2)
    {
        if (out->ncols == 0 || out->ncols > GEN_MAX_COLS || out->nkeys > GEN_MAX_KEYS)
        {
            return -1;
        }
        return 0;
    }
    if (out->magic == TABLE_SCHEMA_V1_MAGIC)
    {
        /* 兼容读取旧版 GSC1 schema（固定 16 列、无键），转换为 v2 内存布局 */
        table_schema_v1_t v1;
        if (pg->read(pg, (int64_t)meta_page * (int64_t)PAGE_SIZE + TABLE_SCHEMA_OFF,
                     &v1, sizeof(v1)) != 0)
        {
            return -1;
        }
        if (v1.version != 1 || v1.ncols == 0 || v1.ncols > 16)
        {
            return -1;
        }
        gcol_def_t defs[16];
        memset(defs, 0, sizeof(defs));
        for (int i = 0; i < (int)v1.ncols; i++)
        {
            snprintf(defs[i].name, sizeof(defs[i].name), "%.31s", v1.cols[i].name);
            defs[i].type = v1.cols[i].type;
            defs[i].arg1 = v1.cols[i].arg1;
            defs[i].arg2 = v1.cols[i].arg2;
            if (v1.cols[i].not_null)
            {
                defs[i].flags |= GCOL_F_NOT_NULL;
            }
            if (v1.cols[i].has_default)
            {
                defs[i].flags |= GCOL_F_HAS_DEFAULT;
            }
            snprintf(defs[i].dflt, sizeof(defs[i].dflt), "%.31s", v1.cols[i].dflt);
            defs[i].dflt_len = (uint16_t)strlen(defs[i].dflt);
        }
        table_schema_t built;
        if (schema_build(&built, defs, (int)v1.ncols, NULL, 0, 0, NULL, 0) != 0)
        {
            return -1;
        }
        *out = built;
        return 0;
    }
    return -1;
}

int genrow_insert(const char *db_path, uint32_t txn_id, pager_t *pg, db_header_t *hdr,
                  const table_schema_t *s, const char *const *vals,
                  uint32_t null_mask, int nvals,
                  gen_insert_out_t *out, char *err, size_t errcap)
{
    if (pg == NULL || hdr == NULL || s == NULL)
    {
        return -1;
    }
    if (hdr->row_size == 0 || s->row_size == 0)
    {
        /* 变长行路径（Phase 4）：行记录 v2 + slotted 数据页 + PT_OVERFLOW 溢出链 */
        if (hdr->row_size != s->row_size)
        {
            if (err != NULL && errcap > 0)
            {
                snprintf(err, errcap, "表 schema 与元数据行宽不一致（%u vs %u）",
                         (unsigned)hdr->row_size, (unsigned)s->row_size);
            }
            return -1;
        }
        unsigned char *vrow = NULL;
        uint32_t vlen = 0;
        int erc = row_v2_encode(pg, hdr, s, vals, null_mask, nvals, &vrow, &vlen, err, errcap);
        if (erc != 0)
        {
            return (erc > 0) ? 1 : -1;
        }
        int reused = 0;
        int placed = 0;
        uint32_t target_page = 0;
        uint16_t target_slot = 0;
        uint32_t page = hdr->data_first;
        uint32_t guard = 0;
        while (page != 0)
        {
            if (++guard > 1000000u)
            {
                free(vrow);
                return -1;
            }
            uint16_t sl = 0;
            int r = vpage_insert(pg, page, vrow, vlen, &sl, &reused);
            if (r < 0)
            {
                free(vrow);
                return -1;
            }
            if (r == 0)
            {
                target_page = page;
                target_slot = sl;
                placed = 1;
                break;
            }
            unsigned char *pp = NULL;
            if (pg->get(pg, page, &pp) != 0)
            {
                free(vrow);
                return -1;
            }
            page = page_hdr_c(pp)->next_page;
        }
        if (!placed)
        {
            uint32_t newpage = 0;
            if (db_data_page_new(pg, hdr, &newpage) != 0 ||
                vpage_init(pg, newpage) != 0)
            {
                free(vrow);
                return -1;
            }
            reused = 0;
            int r = vpage_insert(pg, newpage, vrow, vlen, &target_slot, &reused);
            if (r != 0)
            {
                free(vrow);
                return -1;
            }
            target_page = newpage;
        }
        free(vrow);
        uint64_t old_count = hdr->row_count;
        hdr->row_count = old_count + 1;
        if (db_header_store(pg, hdr) != 0 || pg->log_dirty(pg) != 0)
        {
            return -1;
        }
        if (txn_id == 0)
        {
            (void)redo_maybe_checkpoint(db_path);
        }
        if (out != NULL)
        {
            out->row_count_before = old_count;
            out->reused = reused;
            out->write_off = (long long)target_page * (long long)PAGE_SIZE;
            (void)target_slot;
        }
        return 0;
    }
    unsigned char row[PAGE_BODY_SIZE];
    if (s->row_size > PAGE_BODY_SIZE)
    {
        return -1;
    }
    if (schema_encode_row(s, vals, null_mask, nvals, row, sizeof(row), err, errcap) != 0)
    {
        return 1;
    }
    if (hdr->row_size != s->row_size)
    {
        if (err != NULL && errcap > 0)
        {
            snprintf(err, errcap, "表 schema 与元数据行宽不一致（%u vs %u）",
                     (unsigned)hdr->row_size, (unsigned)s->row_size);
        }
        return -1;
    }

    uint32_t rpp = db_rows_per_page(hdr->row_size);
    int reused = 0;
    int64_t slot_off = -1;
    uint32_t page = 0;
    uint16_t slot = 0;
    uint64_t old_count = hdr->row_count;

    /* 优先复用空闲槽，否则追加到最后一个数据页（满了就新开一页） */
    int frc = db_free_pop(pg, hdr, &slot_off);
    if (frc < 0)
    {
        return -1;
    }
    if (frc == 0)
    {
        if (db_off_to_slot(slot_off, hdr->row_size, &page, &slot) != 0)
        {
            return -1;
        }
        reused = 1;
    }
    else
    {
        uint32_t last = hdr->data_last;
        uint32_t used = 0;
        if (last != 0)
        {
            unsigned char *p = NULL;
            if (pg->get(pg, last, &p) != 0)
            {
                return -1;
            }
            used = page_hdr(p)->n_slots;
        }
        if (last == 0 || used >= rpp)
        {
            if (db_data_page_new(pg, hdr, &last) != 0)
            {
                return -1;
            }
            used = 0;
        }
        page = last;
        slot = (uint16_t)used;
    }

    long long off = db_slot_to_off(page, slot, hdr->row_size);
    if (off < 0)
    {
        return -1;
    }

    unsigned char *pp = NULL;
    if (pg->get(pg, page, &pp) != 0)
    {
        return -1;
    }
    page_hdr_t post_page = *page_hdr(pp);
    if (!reused)
    {
        post_page.n_slots = (uint16_t)(post_page.n_slots + 1);
    }
    db_header_t post = *hdr;
    if (!reused)
    {
        post.row_count = old_count + 1;
        if (post.data_last == 0)
        {
            post.data_first = page;
            post.data_last = page;
        }
        else
        {
            post.data_last = page;
        }
    }

    if (pg->write(pg, off, row, hdr->row_size) != 0)
    {
        return -1;
    }
    if (pg->get(pg, page, &pp) != 0)
    {
        return -1;
    }
    *page_hdr(pp) = post_page;
    if (pg->mark_dirty(pg, page) != 0)
    {
        return -1;
    }
    *hdr = post;
    if (db_header_store(pg, hdr) != 0 || pg->log_dirty(pg) != 0)
    {
        return -1;
    }
    if (txn_id == 0)
    {
        (void)redo_maybe_checkpoint(db_path);
    }

    if (out != NULL)
    {
        out->row_count_before = old_count;
        out->reused = reused;
        out->write_off = off;
    }
    return 0;
}

static int key_cand_null(const gkey_def_t *k, uint32_t null_mask)
{
    for (int j = 0; j < (int)k->ncols; j++)
    {
        if (null_mask & (1u << k->cols[j]))
        {
            return 1;
        }
    }
    return 0;
}

static void unique_conflict_msg(const table_schema_t *s, const gkey_def_t *k,
                                const char *const *vals, char *err, size_t errcap)
{
    if (err == NULL || errcap == 0)
    {
        return;
    }
    const char *label = (k->kind == GKEY_PK) ? "主键" : "唯一键";
    char detail[256];
    size_t pos = 0;
    detail[0] = '\0';
    for (int j = 0; j < (int)k->ncols; j++)
    {
        int idx = k->cols[j];
        const char *v = (vals != NULL && vals[idx] != NULL) ? vals[idx] : "";
        const char *cn = (s != NULL && idx >= 0 && idx < (int)s->ncols)
                             ? s->cols[idx].name
                             : "?";
        int n = snprintf(detail + pos, sizeof(detail) - pos, "%s%s=%.40s",
                         j > 0 ? "," : "", cn, v);
        if (n < 0 || (size_t)n >= sizeof(detail) - pos)
        {
            break;
        }
        pos += (size_t)n;
    }
    snprintf(err, errcap, "%s %s 冲突：%s", label, k->name, detail);
}

int genrow_check_unique(pager_t *pg, const db_header_t *hdr, const table_schema_t *s,
                        const char *const *vals, uint32_t null_mask,
                        char *err, size_t errcap)
{
    if (pg == NULL || hdr == NULL || s == NULL || vals == NULL ||
        s->magic != TABLE_SCHEMA_MAGIC)
    {
        return -1;
    }
    if (s->nkeys == 0)
    {
        return 0;
    }
    if (hdr->row_size != s->row_size)
    {
        return -1;
    }

    if (hdr->row_size == 0)
    {
        vrow_scan_t it;
        if (vrow_scan_begin(&it, pg, hdr, s) != 0)
        {
            return -1;
        }
        for (;;)
        {
            const unsigned char *rp = NULL;
            uint32_t rlen = 0;
            int nrc = vrow_scan_next(&it, &rp, &rlen, NULL, NULL);
            if (nrc < 0)
            {
                return -1;
            }
            if (nrc == 1)
            {
                return 0;
            }
            unsigned char *rcopy = (unsigned char *)malloc(rlen);
            if (rcopy == NULL)
            {
                return -1;
            }
            memcpy(rcopy, rp, rlen);
            vrow_row_t dec;
            memset(&dec, 0, sizeof(dec));
            int drc = row_v2_decode(pg, s, rcopy, rlen, &dec);
            free(rcopy);
            if (drc != 0)
            {
                row_v2_free(&dec);
                return -1;
            }
            for (int ki = 0; ki < (int)s->nkeys; ki++)
            {
                const gkey_def_t *k = &s->keys[ki];
                if (k->kind != GKEY_PK && k->kind != GKEY_UNIQUE)
                {
                    continue;
                }
                if (key_cand_null(k, null_mask))
                {
                    continue; /* UNIQUE 允许 NULL；主键列已由 NOT NULL 拦截 */
                }
                int match = 1;
                for (int j = 0; j < (int)k->ncols; j++)
                {
                    int idx = k->cols[j];
                    if (idx < 0 || idx >= dec.ncols || dec.cols[idx].is_null)
                    {
                        match = 0;
                        break;
                    }
                    const char *cand = vals[idx];
                    if (cand == NULL)
                    {
                        match = 0;
                        break;
                    }
                    size_t clen = strlen(cand);
                    if ((size_t)dec.cols[idx].len != clen ||
                        memcmp(dec.cols[idx].data, cand, clen) != 0)
                    {
                        match = 0;
                        break;
                    }
                }
                if (match)
                {
                    unique_conflict_msg(s, k, vals, err, errcap);
                    row_v2_free(&dec);
                    return 1;
                }
            }
            row_v2_free(&dec);
        }
    }

    uint32_t page = hdr->data_first;
    uint32_t rpp = db_rows_per_page(hdr->row_size);
    uint32_t guard = 0;
    while (page != 0)
    {
        if (++guard > 100000u)
        {
            return -1;
        }
        unsigned char *p = NULL;
        if (pg->get(pg, page, &p) != 0)
        {
            return -1;
        }
        const page_hdr_t *h = page_hdr_c(p);
        if (h->page_type != PT_DATA)
        {
            return -1;
        }
        uint32_t n = h->n_slots;
        if (n > rpp)
        {
            return -1;
        }
        for (uint32_t si = 0; si < n; si++)
        {
            const unsigned char *row = p + PAGE_BODY_OFF + (size_t)si * hdr->row_size;
            if (row[0] != 1)
            {
                continue;
            }
            uint32_t row_null = (uint32_t)row[1] | ((uint32_t)row[2] << 8);
            for (int ki = 0; ki < (int)s->nkeys; ki++)
            {
                const gkey_def_t *k = &s->keys[ki];
                if (k->kind != GKEY_PK && k->kind != GKEY_UNIQUE)
                {
                    continue;
                }
                if (key_cand_null(k, null_mask))
                {
                    continue;
                }
                int match = 1;
                for (int j = 0; j < (int)k->ncols; j++)
                {
                    int idx = k->cols[j];
                    if (idx < 0 || (row_null & (1u << idx)))
                    {
                        match = 0;
                        break;
                    }
                    const char *cand = vals[idx];
                    if (cand == NULL)
                    {
                        match = 0;
                        break;
                    }
                    const gcol_def_t *c = &s->cols[idx];
                    int w = legacy_col_width(c);
                    if (w <= 0)
                    {
                        match = 0;
                        break;
                    }
                    const char *stored = (const char *)(row + c->off);
                    size_t slen = 0;
                    while (slen < (size_t)w && stored[slen] != '\0')
                    {
                        slen++;
                    }
                    size_t clen = strlen(cand);
                    if (slen != clen || memcmp(stored, cand, clen) != 0)
                    {
                        match = 0;
                        break;
                    }
                }
                if (match)
                {
                    unique_conflict_msg(s, k, vals, err, errcap);
                    return 1;
                }
            }
        }
        page = h->next_page;
    }
    return 0;
}

int genrow_scan_csv(pager_t *pg, const db_header_t *hdr, const table_schema_t *s,
                    int limit, gen_csv_cb cb, void *ctx)
{
    if (pg == NULL || hdr == NULL || s == NULL || cb == NULL)
    {
        return -1;
    }
    if (hdr->row_size != s->row_size)
    {
        return -1;
    }
    if (hdr->row_size == 0)
    {
        /* 变长行路径（Phase 4）：slotted 页迭代 + 行记录 v2 解码 + 动态 CSV */
        vrow_scan_t it;
        if (vrow_scan_begin(&it, pg, hdr, s) != 0)
        {
            return -1;
        }
        int emitted = 0;
        for (;;)
        {
            const unsigned char *rp = NULL;
            uint32_t rlen = 0;
            int nrc = vrow_scan_next(&it, &rp, &rlen, NULL, NULL);
            if (nrc < 0)
            {
                return -1;
            }
            if (nrc == 1)
            {
                return 0;
            }
            /* 复制行记录后再解码：解码溢出列会访问缓冲池，可能淘汰数据页帧 */
            unsigned char *rcopy = (unsigned char *)malloc(rlen);
            if (rcopy == NULL)
            {
                return -1;
            }
            memcpy(rcopy, rp, rlen);
            vrow_row_t dec;
            char *csv = NULL;
            int drc = row_v2_decode(pg, s, rcopy, rlen, &dec);
            if (drc == 0)
            {
                drc = row_v2_to_csv(s, &dec, &csv);
                row_v2_free(&dec);
            }
            free(rcopy);
            if (drc != 0)
            {
                free(csv);
                return -1;
            }
            int cbrc = cb(csv, ctx);
            free(csv);
            if (cbrc != 0)
            {
                return 0; /* 回调提前结束视为成功 */
            }
            emitted++;
            if (limit > 0 && emitted >= limit)
            {
                return 0;
            }
        }
    }
    uint32_t page = hdr->data_first;
    uint32_t rpp = db_rows_per_page(hdr->row_size);
    int emitted = 0;
    uint32_t guard = 0;
    while (page != 0)
    {
        if (++guard > 100000u)
        {
            return -1; /* 页链成环 */
        }
        unsigned char *p = NULL;
        if (pg->get(pg, page, &p) != 0)
        {
            return -1;
        }
        const page_hdr_t *h = page_hdr_c(p);
        if (h->page_type != PT_DATA)
        {
            return -1;
        }
        uint32_t n = h->n_slots;
        if (n > rpp)
        {
            return -1;
        }
        for (uint32_t i = 0; i < n; i++)
        {
            const unsigned char *row = p + PAGE_BODY_OFF + (size_t)i * hdr->row_size;
            if (row[0] != 1)
            {
                continue; /* 墓碑/空闲槽 */
            }
            char *line = NULL;
            if (schema_row_to_csv_alloc(s, row, &line) != 0)
            {
                return -1;
            }
            int cbrc = cb(line, ctx);
            free(line);
            if (cbrc != 0)
            {
                return 0; /* 回调提前结束视为成功 */
            }
            emitted++;
            if (limit > 0 && emitted >= limit)
            {
                return 0;
            }
        }
        page = h->next_page;
    }
    return 0;
}