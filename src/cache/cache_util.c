#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <direct.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "cache_util.h"

uint64_t cache_mstime(void)
{
    return cache_ustime() / 1000;
}

uint64_t cache_ustime(void)
{
#if defined(_WIN32)
    /* Windows 原生：FILETIME 100ns 粒度，自 1601-01-01 起 */
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER ul;
    ul.LowPart = ft.dwLowDateTime;
    ul.HighPart = ft.dwHighDateTime;
    const uint64_t epoch_diff = 116444736000000000ULL;
    return (ul.QuadPart - epoch_diff) / 10ULL;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000);
#endif
}

int cache_string2ll(const char *p, size_t len, long long *out)
{
    if (p == NULL || len == 0 || len >= 21)
    {
        return 0;
    }
    if (len == 1 && p[0] == '0')
    {
        if (out != NULL)
        {
            *out = 0;
        }
        return 1;
    }
    size_t i = 0;
    int negative = 0;
    if (p[0] == '-')
    {
        negative = 1;
        i = 1;
        if (i == len)
        {
            return 0;
        }
    }
    if (p[i] < '1' || p[i] > '9')
    {
        return 0;
    }
    unsigned long long v = 0;
    while (i < len)
    {
        unsigned char ch = (unsigned char)p[i];
        if (ch < '0' || ch > '9')
        {
            return 0;
        }
        if (v > ULLONG_MAX / 10)
        {
            return 0;
        }
        v *= 10;
        unsigned long long d = (unsigned long long)(ch - '0');
        if (v > ULLONG_MAX - d)
        {
            return 0;
        }
        v += d;
        i++;
    }
    if (negative)
    {
        if (v > ((unsigned long long)(-(LLONG_MIN + 1)) + 1ULL))
        {
            return 0;
        }
        if (out != NULL)
        {
            *out = (long long)(0ULL - v);
        }
    }
    else
    {
        if (v > (unsigned long long)LLONG_MAX)
        {
            return 0;
        }
        if (out != NULL)
        {
            *out = (long long)v;
        }
    }
    return 1;
}

int cache_sds_to_ll(const sds_t *s, long long *out)
{
    if (s == NULL)
    {
        return 0;
    }
    return cache_string2ll(s->buf, s->len, out);
}

int cache_string2d(const char *s, size_t len, double *out)
{
    if (s == NULL || len == 0 || len > 512)
    {
        return 0;
    }
    if (isspace((unsigned char)s[0]))
    {
        return 0;
    }
    char tmp[520];
    memcpy(tmp, s, len);
    tmp[len] = '\0';
    errno = 0;
    char *end = NULL;
    double v = strtod(tmp, &end);
    if (end != tmp + len)
    {
        return 0;
    }
    if (isnan(v))
    {
        return 0;
    }
    if (out != NULL)
    {
        *out = v;
    }
    return 1;
}

int cache_sds_to_double(const sds_t *s, double *out)
{
    if (s == NULL)
    {
        return 0;
    }
    return cache_string2d(s->buf, s->len, out);
}

void cache_d2string(char *buf, size_t cap, double value)
{
    if (buf == NULL || cap == 0)
    {
        return;
    }
    if (isnan(value))
    {
        snprintf(buf, cap, "nan");
        return;
    }
    if (value == 0)
    {
        /* 统一 -0 为 0，避免客户端看到 -0 */
        snprintf(buf, cap, "0");
        return;
    }
    if (value == (double)LLONG_MAX || value >= 9223372036854775808.0)
    {
        if (isinf(value))
        {
            snprintf(buf, cap, value > 0 ? "inf" : "-inf");
            return;
        }
    }
    if (isinf(value))
    {
        snprintf(buf, cap, value > 0 ? "inf" : "-inf");
        return;
    }
    if (value >= (double)LLONG_MIN && value < 9223372036854775808.0)
    {
        long long ll = (long long)value;
        if ((double)ll == value)
        {
            snprintf(buf, cap, "%lld", ll);
            return;
        }
    }
    /* 尝试 15/16/17 位有效数字，找到能精确往返的最短表示 */
    for (int prec = 15; prec <= 17; prec++)
    {
        char tmp[64];
        snprintf(tmp, sizeof(tmp), "%.*g", prec, value);
        char *end = NULL;
        double back = strtod(tmp, &end);
        if (end != NULL && *end == '\0' && back == value)
        {
            snprintf(buf, cap, "%s", tmp);
            return;
        }
    }
    snprintf(buf, cap, "%.17g", value);
}

/* ---------- Redis stringmatchlen 等价实现 ---------- */

static int stringmatch_impl(const unsigned char *pattern, size_t patternLen,
                            const unsigned char *string, size_t stringLen,
                            int nocase, int *skipLongerMatches)
{
    while (patternLen && stringLen)
    {
        switch (pattern[0])
        {
        case '*':
            while (patternLen >= 2 && pattern[1] == '*')
            {
                pattern++;
                patternLen--;
            }
            if (patternLen == 1)
            {
                return 1; /* 尾部 '*' 匹配剩余全部 */
            }
            while (stringLen)
            {
                if (stringmatch_impl(pattern + 1, patternLen - 1, string, stringLen,
                                     nocase, skipLongerMatches))
                {
                    return 1;
                }
                if (*skipLongerMatches)
                {
                    return 0;
                }
                string++;
                stringLen--;
            }
            *skipLongerMatches = 1;
            return 0;
        case '?':
            string++;
            stringLen--;
            break;
        case '[':
        {
            int not_op = 0;
            int match = 0;
            pattern++;
            patternLen--;
            if (patternLen && pattern[0] == '^')
            {
                not_op = 1;
                pattern++;
                patternLen--;
            }
            for (;;)
            {
                if (patternLen >= 2 && pattern[0] == '\\')
                {
                    pattern++;
                    patternLen--;
                    if (pattern[0] == string[0])
                    {
                        match = 1;
                    }
                }
                else if (patternLen && pattern[0] == ']')
                {
                    break;
                }
                else if (patternLen == 0)
                {
                    /* 未闭合的 '['：回退一步，按字面量处理 */
                    pattern--;
                    patternLen++;
                    break;
                }
                else if (patternLen >= 3 && pattern[1] == '-')
                {
                    int start = pattern[0];
                    int end = pattern[2];
                    int c = string[0];
                    if (start > end)
                    {
                        int t = start;
                        start = end;
                        end = t;
                    }
                    if (nocase)
                    {
                        start = tolower(start);
                        end = tolower(end);
                        c = tolower(c);
                    }
                    pattern += 2;
                    patternLen -= 2;
                    if (c >= start && c <= end)
                    {
                        match = 1;
                    }
                }
                else
                {
                    if (!nocase)
                    {
                        if (pattern[0] == string[0])
                        {
                            match = 1;
                        }
                    }
                    else if (tolower(pattern[0]) == tolower(string[0]))
                    {
                        match = 1;
                    }
                }
                if (patternLen == 0)
                {
                    break;
                }
                pattern++;
                patternLen--;
            }
            if (not_op)
            {
                match = !match;
            }
            if (!match)
            {
                return 0;
            }
            string++;
            stringLen--;
            break;
        }
        case '\\':
            if (patternLen >= 2)
            {
                pattern++;
                patternLen--;
            }
            /* fall through */
        default:
            if (!nocase)
            {
                if (pattern[0] != string[0])
                {
                    return 0;
                }
            }
            else if (tolower(pattern[0]) != tolower(string[0]))
            {
                return 0;
            }
            string++;
            stringLen--;
            break;
        }
        pattern++;
        patternLen--;
        if (stringLen == 0)
        {
            while (patternLen && pattern[0] == '*')
            {
                pattern++;
                patternLen--;
            }
            break;
        }
    }
    return patternLen == 0 && stringLen == 0;
}

int cache_stringmatchlen(const unsigned char *pattern, size_t plen,
                         const unsigned char *str, size_t slen, int nocase)
{
    int skip = 0;
    if (pattern == NULL)
    {
        return slen == 0;
    }
    return stringmatch_impl(pattern, plen, str, slen, nocase, &skip);
}

int cache_stringmatch(const sds_t *pattern, const sds_t *str)
{
    if (pattern == NULL || str == NULL)
    {
        return 0;
    }
    return cache_stringmatchlen((const unsigned char *)pattern->buf, pattern->len,
                                (const unsigned char *)str->buf, str->len, 0);
}

/* ---------- SHA1 ---------- */

typedef struct
{
    uint32_t state[5];
    uint64_t count;
    unsigned char buffer[64];
} sha1_ctx_t;

static uint32_t rol32(uint32_t v, int bits)
{
    return (v << bits) | (v >> (32 - bits));
}

static void sha1_transform(uint32_t state[5], const unsigned char block[64])
{
    uint32_t w[80];
    for (int i = 0; i < 16; i++)
    {
        w[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) | (uint32_t)block[i * 4 + 3];
    }
    for (int i = 16; i < 80; i++)
    {
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    for (int i = 0; i < 80; i++)
    {
        uint32_t f, k;
        if (i < 20)
        {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999u;
        }
        else if (i < 40)
        {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1u;
        }
        else if (i < 60)
        {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCu;
        }
        else
        {
            f = b ^ c ^ d;
            k = 0xCA62C1D6u;
        }
        uint32_t temp = rol32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol32(b, 30);
        b = a;
        a = temp;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
}

static void sha1_init(sha1_ctx_t *ctx)
{
    ctx->state[0] = 0x67452301u;
    ctx->state[1] = 0xEFCDAB89u;
    ctx->state[2] = 0x98BADCFEu;
    ctx->state[3] = 0x10325476u;
    ctx->state[4] = 0xC3D2E1F0u;
    ctx->count = 0;
}

static void sha1_update(sha1_ctx_t *ctx, const unsigned char *data, size_t len)
{
    size_t idx = (size_t)(ctx->count % 64);
    ctx->count += len;
    if (idx > 0)
    {
        size_t take = 64 - idx;
        if (take > len)
        {
            take = len;
        }
        memcpy(ctx->buffer + idx, data, take);
        data += take;
        len -= take;
        idx += take;
        if (idx == 64)
        {
            sha1_transform(ctx->state, ctx->buffer);
        }
    }
    while (len >= 64)
    {
        sha1_transform(ctx->state, data);
        data += 64;
        len -= 64;
    }
    if (len > 0)
    {
        memcpy(ctx->buffer, data, len);
    }
}

static void sha1_final(sha1_ctx_t *ctx, unsigned char out[20])
{
    uint64_t bitcount = ctx->count * 8ULL;
    unsigned char pad[72];
    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    size_t idx = (size_t)(ctx->count % 64);
    size_t padlen = (idx < 56) ? (56 - idx) : (120 - idx);
    sha1_update(ctx, pad, padlen);
    unsigned char lenbuf[8];
    for (int i = 0; i < 8; i++)
    {
        lenbuf[i] = (unsigned char)(bitcount >> (56 - i * 8));
    }
    sha1_update(ctx, lenbuf, 8);
    for (int i = 0; i < 5; i++)
    {
        out[i * 4] = (unsigned char)(ctx->state[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(ctx->state[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(ctx->state[i] >> 8);
        out[i * 4 + 3] = (unsigned char)(ctx->state[i]);
    }
}

void cache_sha1(const unsigned char *data, size_t len, unsigned char out[20])
{
    sha1_ctx_t ctx;
    sha1_init(&ctx);
    sha1_update(&ctx, data, len);
    sha1_final(&ctx, out);
}

void cache_sha1_hex(const unsigned char *data, size_t len, char out[41])
{
    static const char hex[] = "0123456789abcdef";
    unsigned char digest[20];
    cache_sha1(data, len, digest);
    for (int i = 0; i < 20; i++)
    {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0xf];
    }
    out[40] = '\0';
}

sds_t *cache_sha1_sds(const sds_t *script)
{
    char hex[41];
    cache_sha1_hex((const unsigned char *)script->buf, script->len, hex);
    return sds_new(hex, 40);
}

/* ---------- CRC64 (ECMA-182, reflected) ---------- */

static uint64_t crc64_table[256];
static int crc64_ready = 0;

static void crc64_init(void)
{
    const uint64_t poly = 0xC96C5795D7870F42ULL;
    for (int i = 0; i < 256; i++)
    {
        uint64_t crc = (uint64_t)i;
        for (int j = 0; j < 8; j++)
        {
            if (crc & 1)
            {
                crc = (crc >> 1) ^ poly;
            }
            else
            {
                crc >>= 1;
            }
        }
        crc64_table[i] = crc;
    }
    crc64_ready = 1;
}

uint64_t cache_crc64(uint64_t crc, const void *data, size_t len)
{
    if (!crc64_ready)
    {
        crc64_init();
    }
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < len; i++)
    {
        crc = crc64_table[(crc ^ p[i]) & 0xff] ^ (crc >> 8);
    }
    return crc;
}

/* ---------- 随机数 ---------- */

static uint64_t g_rand_state = 0;

void cache_seed_random(void)
{
    uint64_t seed = cache_ustime() ^ (uint64_t)(uintptr_t)&g_rand_state;
#if !defined(_WIN32)
    seed ^= ((uint64_t)getpid() << 32);
#endif
    if (seed == 0)
    {
        seed = 0x9E3779B97F4A7C15ULL;
    }
    g_rand_state = seed;
}

static uint64_t xoroshiro_step(void)
{
    if (g_rand_state == 0)
    {
        cache_seed_random();
    }
    /* splitmix64，简单可靠，够缓存随机选 key / 跳表层数使用 */
    uint64_t z = (g_rand_state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

uint64_t cache_rand64(void)
{
    return xoroshiro_step();
}

uint32_t cache_rand32(void)
{
    return (uint32_t)(xoroshiro_step() >> 32);
}

uint64_t cache_hash_sds(const void *key)
{
    const sds_t *s = (const sds_t *)key;
    static uint64_t hash_seed = 0;
    if (hash_seed == 0)
    {
        cache_seed_random();
        hash_seed = cache_rand64() | 1ULL;
    }
    uint64_t h = 1469598103934665603ULL ^ hash_seed;
    if (s == NULL)
    {
        return h;
    }
    for (size_t i = 0; i < s->len; i++)
    {
        h ^= (unsigned char)s->buf[i];
        h *= 1099511628211ULL;
    }
    /* 末尾做一次 avalanche，保证低位分布均匀（dict 取低位做桶号） */
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h;
}

/* ---------- 文件/目录辅助 ---------- */

int cache_file_exists(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (fp == NULL)
    {
        return 0;
    }
    fclose(fp);
    return 1;
}

int cache_file_size(const char *path, uint64_t *size_out)
{
    FILE *fp = fopen(path, "rb");
    if (fp == NULL)
    {
        return -1;
    }
    if (fseek(fp, 0, SEEK_END) != 0)
    {
        fclose(fp);
        return -1;
    }
    long sz = ftell(fp);
    fclose(fp);
    if (sz < 0)
    {
        return -1;
    }
    if (size_out != NULL)
    {
        *size_out = (uint64_t)sz;
    }
    return 0;
}

int cache_mkdir_p(const char *path)
{
    if (path == NULL || path[0] == '\0')
    {
        return -1;
    }
    char tmp[1200];
    size_t n = strlen(path);
    if (n >= sizeof(tmp))
    {
        return -1;
    }
    memcpy(tmp, path, n + 1);
    for (size_t i = 1; i < n; i++)
    {
        if (tmp[i] == '/' || tmp[i] == '\\')
        {
            char saved = tmp[i];
            tmp[i] = '\0';
            if (tmp[0] != '\0')
            {
#if defined(_WIN32)
                _mkdir(tmp);
#else
                mkdir(tmp, 0755);
#endif
            }
            tmp[i] = saved;
        }
    }
#if defined(_WIN32)
    if (_mkdir(tmp) != 0 && errno != EEXIST)
    {
        return -1;
    }
#else
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
    {
        return -1;
    }
#endif
    return 0;
}