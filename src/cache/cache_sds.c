#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cache_sds.h"

static int sds_make_room(sds_t *s, size_t need)
{
    if (s == NULL)
    {
        return -1;
    }
    if (need <= s->alloc)
    {
        return 0;
    }
    size_t ncap = s->alloc == 0 ? 32 : s->alloc;
    while (ncap < need)
    {
        if (ncap > ((size_t)-1) / 2)
        {
            ncap = need;
            break;
        }
        ncap *= 2;
    }
    char *nb = (char *)realloc(s->buf, ncap);
    if (nb == NULL)
    {
        return -1;
    }
    s->buf = nb;
    s->alloc = ncap;
    return 0;
}

int sds_reserve(sds_t *s, size_t add)
{
    if (s == NULL || add > ((size_t)-1) - s->len - 1)
    {
        return -1;
    }
    return sds_make_room(s, s->len + add + 1);
}

sds_t *sds_new_len(size_t len)
{
    sds_t *s = (sds_t *)calloc(1, sizeof(sds_t));
    if (s == NULL)
    {
        return NULL;
    }
    if (sds_make_room(s, len + 1) != 0)
    {
        free(s);
        return NULL;
    }
    s->len = len;
    s->buf[len] = '\0';
    return s;
}

sds_t *sds_new(const void *init, size_t len)
{
    sds_t *s = sds_new_len(len);
    if (s == NULL)
    {
        return NULL;
    }
    if (init != NULL && len > 0)
    {
        memcpy(s->buf, init, len);
    }
    return s;
}

sds_t *sds_from_cstr(const char *str)
{
    if (str == NULL)
    {
        return sds_new(NULL, 0);
    }
    return sds_new(str, strlen(str));
}

sds_t *sds_dup(const sds_t *s)
{
    if (s == NULL)
    {
        return NULL;
    }
    return sds_new(s->buf, s->len);
}

void sds_free(sds_t *s)
{
    if (s == NULL)
    {
        return;
    }
    free(s->buf);
    free(s);
}

int sds_cat(sds_t *s, const void *data, size_t n)
{
    if (s == NULL || (data == NULL && n > 0))
    {
        return -1;
    }
    if (sds_reserve(s, n) != 0)
    {
        return -1;
    }
    if (n > 0)
    {
        memcpy(s->buf + s->len, data, n);
    }
    s->len += n;
    s->buf[s->len] = '\0';
    return 0;
}

int sds_cat_cstr(sds_t *s, const char *str)
{
    if (str == NULL)
    {
        return 0;
    }
    return sds_cat(s, str, strlen(str));
}

int sds_cat_sds(sds_t *s, const sds_t *other)
{
    if (other == NULL)
    {
        return 0;
    }
    return sds_cat(s, other->buf, other->len);
}

int sds_cat_printf(sds_t *s, const char *fmt, ...)
{
    if (s == NULL || fmt == NULL)
    {
        return -1;
    }
    char stackbuf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(stackbuf, sizeof(stackbuf), fmt, ap);
    va_end(ap);
    if (n < 0)
    {
        return -1;
    }
    if ((size_t)n < sizeof(stackbuf))
    {
        return sds_cat(s, stackbuf, (size_t)n);
    }
    char *heap = (char *)malloc((size_t)n + 1);
    if (heap == NULL)
    {
        return -1;
    }
    va_start(ap, fmt);
    vsnprintf(heap, (size_t)n + 1, fmt, ap);
    va_end(ap);
    int rc = sds_cat(s, heap, (size_t)n);
    free(heap);
    return rc;
}

int sds_set(sds_t *s, const void *data, size_t n)
{
    if (s == NULL)
    {
        return -1;
    }
    if (sds_make_room(s, n + 1) != 0)
    {
        return -1;
    }
    if (n > 0 && data != NULL)
    {
        memcpy(s->buf, data, n);
    }
    s->len = n;
    s->buf[n] = '\0';
    return 0;
}

int sds_clear(sds_t *s)
{
    if (s == NULL)
    {
        return -1;
    }
    if (s->buf != NULL)
    {
        s->buf[0] = '\0';
    }
    s->len = 0;
    return 0;
}

int sds_truncate(sds_t *s, size_t len)
{
    if (s == NULL || len > s->len)
    {
        return -1;
    }
    s->len = len;
    if (s->buf != NULL)
    {
        s->buf[len] = '\0';
    }
    return 0;
}

int sds_cmp(const sds_t *a, const sds_t *b)
{
    if (a == b)
    {
        return 0;
    }
    if (a == NULL)
    {
        return -1;
    }
    if (b == NULL)
    {
        return 1;
    }
    size_t min = a->len < b->len ? a->len : b->len;
    int cmp = min > 0 ? memcmp(a->buf, b->buf, min) : 0;
    if (cmp != 0)
    {
        return cmp;
    }
    if (a->len < b->len)
    {
        return -1;
    }
    if (a->len > b->len)
    {
        return 1;
    }
    return 0;
}

int sds_eq(const sds_t *a, const sds_t *b)
{
    if (a == NULL || b == NULL)
    {
        return a == b;
    }
    return a->len == b->len && (a->len == 0 || memcmp(a->buf, b->buf, a->len) == 0);
}

int sds_eq_cstr(const sds_t *a, const char *str)
{
    if (a == NULL || str == NULL)
    {
        return 0;
    }
    size_t n = strlen(str);
    return a->len == n && (n == 0 || memcmp(a->buf, str, n) == 0);
}

/* ASCII 大小写无关比较：lower_cstr 必须已小写 */
int sds_casecmp_cstr(const sds_t *a, const char *lower_cstr)
{
    if (a == NULL || lower_cstr == NULL)
    {
        return -1;
    }
    size_t n = strlen(lower_cstr);
    if (a->len != n)
    {
        return 1;
    }
    for (size_t i = 0; i < n; i++)
    {
        unsigned char c = (unsigned char)a->buf[i];
        if (c >= 'A' && c <= 'Z')
        {
            c = (unsigned char)(c - 'A' + 'a');
        }
        unsigned char d = (unsigned char)lower_cstr[i];
        if (c != d)
        {
            return 1;
        }
    }
    return 0;
}

int sds_eq_case_cstr(const sds_t *a, const char *cstr)
{
    if (a == NULL || cstr == NULL || a->len != strlen(cstr))
    {
        return 0;
    }
    for (size_t i = 0; i < a->len; i++)
    {
        unsigned char c = (unsigned char)a->buf[i];
        unsigned char d = (unsigned char)cstr[i];
        if (c >= 'A' && c <= 'Z')
        {
            c = (unsigned char)(c - 'A' + 'a');
        }
        if (d >= 'A' && d <= 'Z')
        {
            d = (unsigned char)(d - 'A' + 'a');
        }
        if (c != d)
        {
            return 0;
        }
    }
    return 1;
}

void sds_free_ptr(void *p)
{
    sds_free((sds_t *)p);
}

int sds_equal_ptr(const void *a, const void *b)
{
    return sds_eq((const sds_t *)a, (const sds_t *)b);
}

uint64_t sds_hash_ptr(const void *p)
{
    const sds_t *s = (const sds_t *)p;
    uint64_t h = 1469598103934665603ULL;
    if (s == NULL)
    {
        return h;
    }
    for (size_t i = 0; i < s->len; i++)
    {
        h ^= (unsigned char)s->buf[i];
        h *= 1099511628211ULL;
    }
    return h;
}

void *sds_dup_ptr(const void *p)
{
    return sds_dup((const sds_t *)p);
}