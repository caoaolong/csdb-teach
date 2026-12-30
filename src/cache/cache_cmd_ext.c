#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cache_cmd.h"
#include "cache_obj.h"
#include "cache_resp.h"
#include "cache_server.h"
#include "cache_sds.h"
#include "cache_util.h"

static int ext_ci_eq(const sds_t *a, const char *b)
{
    return a != NULL && b != NULL && sds_eq_case_cstr(a, b);
}

static void ext_id_to_sds(char *buf, size_t cap, uint64_t ms, uint64_t seq)
{
    snprintf(buf, cap, "%llu-%llu", (unsigned long long)ms, (unsigned long long)seq);
}

/* ============================================================
 * 位操作：BITCOUNT / BITPOS / BITOP
 * ============================================================ */

static int ext_popcount_byte(unsigned char b)
{
    int n = 0;
    while (b)
    {
        n += (b & 1u);
        b >>= 1;
    }
    return n;
}

static void bitcount_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc != 2 && argc != 4 && argc != 5)
    {
        cache_reply_syntax(c);
        return;
    }
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_STRING)
    {
        cache_reply_wrongtype(c);
        return;
    }
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    sds_t *str = obj->ptr.str;
    long long len = (long long)str->len;
    if (argc == 2)
    {
        long long total = 0;
        for (long long i = 0; i < len; i++)
        {
            total += ext_popcount_byte((unsigned char)str->buf[i]);
        }
        c->w.integer(&c->w, total);
        return;
    }
    long long start = 0, end = 0;
    if (!cache_arg_ll(c, argv[2], &start) || !cache_arg_ll(c, argv[3], &end))
    {
        return;
    }
    int bit_mode = 0;
    if (argc == 5)
    {
        if (ext_ci_eq(argv[4], "BIT"))
        {
            bit_mode = 1;
        }
        else if (!ext_ci_eq(argv[4], "BYTE"))
        {
            cache_reply_syntax(c);
            return;
        }
    }
    long long total = 0;
    if (!bit_mode)
    {
        if (start < 0) start += len;
        if (end < 0) end += len;
        if (start < 0) start = 0;
        if (end >= len) end = len - 1;
        if (len == 0 || start > end || start >= len)
        {
            c->w.integer(&c->w, 0);
            return;
        }
        for (long long i = start; i <= end; i++)
        {
            total += ext_popcount_byte((unsigned char)str->buf[i]);
        }
    }
    else
    {
        long long tbits = len * 8;
        if (start < 0) start += tbits;
        if (end < 0) end += tbits;
        if (start < 0) start = 0;
        if (end >= tbits) end = tbits - 1;
        if (tbits == 0 || start > end || start >= tbits)
        {
            c->w.integer(&c->w, 0);
            return;
        }
        for (long long i = start; i <= end; i++)
        {
            unsigned char b = (unsigned char)str->buf[i >> 3];
            int bp = 7 - (int)(i & 7);
            total += (b >> bp) & 1;
        }
    }
    c->w.integer(&c->w, total);
}

static void bitpos_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc < 3 || argc > 6)
    {
        cache_reply_syntax(c);
        return;
    }
    long long bit = 0;
    if (!cache_arg_ll(c, argv[2], &bit))
    {
        return;
    }
    if (bit != 0 && bit != 1)
    {
        c->w.error(&c->w, "ERR The bit argument must be 1 or 0.");
        return;
    }
    int bit_mode = 0;
    if (argc == 6)
    {
        if (ext_ci_eq(argv[5], "BIT"))
        {
            bit_mode = 1;
        }
        else if (!ext_ci_eq(argv[5], "BYTE"))
        {
            cache_reply_syntax(c);
            return;
        }
    }
    int end_given = (argc >= 5);
    long long start_arg = 0, end_arg = 0;
    if (argc >= 4 && !cache_arg_ll(c, argv[3], &start_arg))
    {
        return;
    }
    if (end_given && !cache_arg_ll(c, argv[4], &end_arg))
    {
        return;
    }
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_STRING)
    {
        cache_reply_wrongtype(c);
        return;
    }
    if (obj == NULL)
    {
        c->w.integer(&c->w, bit == 0 ? 0 : -1);
        return;
    }
    sds_t *str = obj->ptr.str;
    long long len = (long long)str->len;
    long long tbits = len * 8;
    if (len == 0 || tbits == 0)
    {
        c->w.integer(&c->w, bit == 0 ? 0 : -1);
        return;
    }
    long long start_bit = 0, end_bit = tbits - 1;
    if (argc >= 4)
    {
        if (!bit_mode)
        {
            long long st = start_arg;
            if (st < 0) st += len;
            if (st < 0) st = 0;
            start_bit = st * 8;
            if (end_given)
            {
                long long en = end_arg;
                if (en < 0) en += len;
                if (en >= len) en = len - 1;
                end_bit = en * 8 + 7;
            }
        }
        else
        {
            long long st = start_arg;
            if (st < 0) st += tbits;
            if (st < 0) st = 0;
            start_bit = st;
            if (end_given)
            {
                long long en = end_arg;
                if (en < 0) en += tbits;
                if (en >= tbits) en = tbits - 1;
                end_bit = en;
            }
        }
    }
    else if (end_given)
    {
        /* 不会到达：end 仅随 start 一起出现 */
    }
    if (end_bit >= tbits) end_bit = tbits - 1;
    if (start_bit <= end_bit)
    {
        for (long long i = start_bit; i <= end_bit; i++)
        {
            unsigned char b = (unsigned char)str->buf[i >> 3];
            int bp = 7 - (int)(i & 7);
            if (((b >> bp) & 1) == (int)bit)
            {
                c->w.integer(&c->w, i);
                return;
            }
        }
    }
    if (bit == 0 && !end_given)
    {
        c->w.integer(&c->w, tbits);
    }
    else
    {
        c->w.integer(&c->w, -1);
    }
}

static void bitop_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc < 4)
    {
        cache_reply_syntax(c);
        return;
    }
    int op = 0; /* 0 AND, 1 OR, 2 XOR, 3 NOT */
    if (ext_ci_eq(argv[1], "AND"))
    {
        op = 0;
    }
    else if (ext_ci_eq(argv[1], "OR"))
    {
        op = 1;
    }
    else if (ext_ci_eq(argv[1], "XOR"))
    {
        op = 2;
    }
    else if (ext_ci_eq(argv[1], "NOT"))
    {
        op = 3;
    }
    else
    {
        cache_reply_syntax(c);
        return;
    }
    if (op == 3 && argc != 4)
    {
        c->w.error(&c->w, "ERR BITOP NOT must be called with a single source key.");
        return;
    }
    int nsrc = argc - 3;
    size_t maxlen = 0;
    for (int i = 0; i < nsrc; i++)
    {
        cache_obj_t *o = s->lookup_key_read(s, c->db, argv[3 + i]);
        if (o != NULL)
        {
            if (o->type != CACHE_OBJ_STRING)
            {
                cache_reply_wrongtype(c);
                return;
            }
            if (o->ptr.str->len > maxlen)
            {
                maxlen = o->ptr.str->len;
            }
        }
    }
    if (maxlen == 0)
    {
        s->db_delete(s, c->db, argv[2]);
        c->w.integer(&c->w, 0);
        return;
    }
    unsigned char *res = (unsigned char *)malloc(maxlen);
    if (res == NULL)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    if (op == 0)
    {
        memset(res, 0xFF, maxlen);
    }
    else
    {
        memset(res, 0, maxlen);
    }
    for (int i = 0; i < nsrc; i++)
    {
        cache_obj_t *o = s->lookup_key_read(s, c->db, argv[3 + i]);
        const unsigned char *p = NULL;
        size_t slen = 0;
        if (o != NULL)
        {
            p = (const unsigned char *)o->ptr.str->buf;
            slen = o->ptr.str->len;
        }
        for (size_t j = 0; j < maxlen; j++)
        {
            unsigned char b = (j < slen && p != NULL) ? p[j] : 0;
            if (op == 0)
            {
                res[j] &= b;
            }
            else if (op == 1)
            {
                res[j] |= b;
            }
            else if (op == 2)
            {
                res[j] ^= b;
            }
            else
            {
                res[j] = (unsigned char)~b;
            }
        }
    }
    sds_t *val = sds_new_len(maxlen);
    if (val == NULL)
    {
        free(res);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    memcpy(val->buf, res, maxlen);
    val->buf[maxlen] = '\0';
    free(res);
    cache_obj_t *no = cache_obj_new_string(val);
    if (no == NULL)
    {
        sds_free(val);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    sds_t *k = sds_dup(argv[2]);
    if (k == NULL)
    {
        cache_obj_free(no);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    if (s->db_set(s, c->db, k, no) < 0)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    c->w.integer(&c->w, (long long)maxlen);
}

/* ============================================================
 * HyperLogLog：PFADD / PFCOUNT / PFMERGE
 * 值仍是 string 类型，二进制内容 = 8 字节魔数 + 8 字节保留 + 16384 寄存器
 * ============================================================ */

#define HLL_MAGIC "CSDBHLL1"
#define HLL_HDR 16
#define HLL_P 14
#define HLL_REGISTERS (1u << HLL_P)
#define HLL_SIZE (HLL_HDR + HLL_REGISTERS)

static uint64_t ext_mix64(uint64_t x)
{
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

static uint64_t ext_hash64(const void *data, size_t len)
{
    const unsigned char *p = (const unsigned char *)data;
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++)
    {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return ext_mix64(h);
}

static int hll_valid(const sds_t *v)
{
    return v != NULL && v->len == HLL_SIZE && memcmp(v->buf, HLL_MAGIC, 8) == 0;
}

static sds_t *hll_create_empty(void)
{
    sds_t *s = sds_new_len(HLL_SIZE);
    if (s == NULL)
    {
        return NULL;
    }
    memset(s->buf, 0, HLL_SIZE);
    memcpy(s->buf, HLL_MAGIC, 8);
    s->buf[HLL_SIZE] = '\0';
    return s;
}

/* 返回 1 表示寄存器增长 */
static int hll_add_elem(unsigned char *regs, const sds_t *elem)
{
    uint64_t h = ext_hash64(elem->buf, elem->len);
    uint64_t idx = h & (HLL_REGISTERS - 1);
    uint64_t w = h >> HLL_P;
    int lz = 0;
    int bits = 64 - HLL_P;
    for (int i = bits - 1; i >= 0; i--)
    {
        if ((w >> i) & 1u)
        {
            break;
        }
        lz++;
    }
    int rank = lz + 1;
    if (rank > 255)
    {
        rank = 255;
    }
    if (rank > (int)regs[idx])
    {
        regs[idx] = (unsigned char)rank;
        return 1;
    }
    return 0;
}

static void hll_error(cache_client_t *c)
{
    c->w.error(&c->w, "WRONGTYPE Key is not a valid HyperLogLog string value.");
}

static void pfadd_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    int created = 0;
    if (obj != NULL)
    {
        if (obj->type != CACHE_OBJ_STRING)
        {
            cache_reply_wrongtype(c);
            return;
        }
        if (!hll_valid(obj->ptr.str))
        {
            hll_error(c);
            return;
        }
    }
    else
    {
        sds_t *v = hll_create_empty();
        if (v == NULL)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        cache_obj_t *no = cache_obj_new_string(v);
        if (no == NULL)
        {
            sds_free(v);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        sds_t *k = sds_dup(argv[1]);
        if (k == NULL || s->db_add(s, c->db, k, no) != 0)
        {
            if (k == NULL)
            {
                cache_obj_free(no);
            }
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        obj = no;
        created = 1;
    }
    unsigned char *regs = (unsigned char *)obj->ptr.str->buf + HLL_HDR;
    int changed = 0;
    for (int i = 2; i < argc; i++)
    {
        if (hll_add_elem(regs, argv[i]))
        {
            changed = 1;
        }
    }
    if (changed)
    {
        s->touch_key(s, c->db, argv[1]);
    }
    c->w.integer(&c->w, (changed || created) ? 1 : 0);
}

static long long hll_estimate(const unsigned char *regs)
{
    double m = (double)HLL_REGISTERS;
    double sum = 0.0;
    long long zeros = 0;
    for (unsigned int i = 0; i < HLL_REGISTERS; i++)
    {
        if (regs[i] == 0)
        {
            zeros++;
            sum += 1.0;
        }
        else
        {
            sum += pow(2.0, -(double)regs[i]);
        }
    }
    if (zeros == (long long)HLL_REGISTERS)
    {
        return 0;
    }
    double alpha = 0.7213 / (1.0 + 1.079 / m);
    double est = alpha * m * m / (sum > 0.0 ? sum : 1.0);
    if (est <= 2.5 * m && zeros > 0)
    {
        est = m * log(m / (double)zeros);
    }
    if (est < 0.0 || est != est)
    {
        est = 0.0;
    }
    return (long long)(est + 0.5);
}

static void pfcount_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    unsigned char regs[HLL_REGISTERS];
    memset(regs, 0, sizeof(regs));
    for (int i = 1; i < argc; i++)
    {
        cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[i]);
        if (obj == NULL)
        {
            continue;
        }
        if (obj->type != CACHE_OBJ_STRING)
        {
            cache_reply_wrongtype(c);
            return;
        }
        if (!hll_valid(obj->ptr.str))
        {
            hll_error(c);
            return;
        }
        const unsigned char *src = (const unsigned char *)obj->ptr.str->buf + HLL_HDR;
        for (unsigned int j = 0; j < HLL_REGISTERS; j++)
        {
            if (src[j] > regs[j])
            {
                regs[j] = src[j];
            }
        }
    }
    c->w.integer(&c->w, hll_estimate(regs));
}

static void pfmerge_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    unsigned char regs[HLL_REGISTERS];
    memset(regs, 0, sizeof(regs));
    for (int i = 2; i < argc; i++)
    {
        cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[i]);
        if (obj == NULL)
        {
            continue;
        }
        if (obj->type != CACHE_OBJ_STRING)
        {
            cache_reply_wrongtype(c);
            return;
        }
        if (!hll_valid(obj->ptr.str))
        {
            hll_error(c);
            return;
        }
        const unsigned char *src = (const unsigned char *)obj->ptr.str->buf + HLL_HDR;
        for (unsigned int j = 0; j < HLL_REGISTERS; j++)
        {
            if (src[j] > regs[j])
            {
                regs[j] = src[j];
            }
        }
    }
    sds_t *v = hll_create_empty();
    if (v == NULL)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    memcpy(v->buf + HLL_HDR, regs, HLL_REGISTERS);
    cache_obj_t *no = cache_obj_new_string(v);
    if (no == NULL)
    {
        sds_free(v);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    sds_t *k = sds_dup(argv[1]);
    if (k == NULL)
    {
        cache_obj_free(no);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    if (s->db_set(s, c->db, k, no) < 0)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    c->w.simple(&c->w, "OK");
}

/* ============================================================
 * GEO：基于 ZSET（score = 52 位 geohash 整数编码）
 * ============================================================ */

#define GEO_LAT_MIN (-85.05112878)
#define GEO_LAT_MAX (85.05112878)
#define GEO_EARTH_RADIUS 6372797.560856
#define GEO_DEG2RAD (3.14159265358979323846 / 180.0)
#define GEO_STEP_BITS 26
#define GEO_STEP_SCALE ((double)(1ULL << GEO_STEP_BITS))

static uint64_t geo_interleave(uint32_t lat, uint32_t lon)
{
    uint64_t res = 0;
    for (int i = 0; i < 26; i++)
    {
        res |= ((uint64_t)((lat >> i) & 1u)) << (2 * i);
        res |= ((uint64_t)((lon >> i) & 1u)) << (2 * i + 1);
    }
    return res;
}

static void geo_deinterleave(uint64_t bits, uint32_t *lat, uint32_t *lon)
{
    uint32_t a = 0, b = 0;
    for (int i = 25; i >= 0; i--)
    {
        a = (a << 1) | (uint32_t)((bits >> (2 * i)) & 1u);
        b = (b << 1) | (uint32_t)((bits >> (2 * i + 1)) & 1u);
    }
    *lat = a;
    *lon = b;
}

static uint64_t geo_encode(double lon, double lat)
{
    double lat_off = (lat - GEO_LAT_MIN) / (GEO_LAT_MAX - GEO_LAT_MIN);
    double lon_off = (lon + 180.0) / 360.0;
    if (lat_off < 0.0) lat_off = 0.0;
    if (lat_off > 1.0) lat_off = 1.0;
    if (lon_off < 0.0) lon_off = 0.0;
    if (lon_off > 1.0) lon_off = 1.0;
    uint32_t la = (uint32_t)(lat_off * GEO_STEP_SCALE);
    uint32_t lo = (uint32_t)(lon_off * GEO_STEP_SCALE);
    uint32_t maxv = (1u << GEO_STEP_BITS) - 1u;
    if (la > maxv) la = maxv;
    if (lo > maxv) lo = maxv;
    return geo_interleave(la, lo);
}

static void geo_decode(uint64_t bits, double *lon, double *lat)
{
    uint32_t la = 0, lo = 0;
    geo_deinterleave(bits, &la, &lo);
    double lat_min = GEO_LAT_MIN + ((double)la / GEO_STEP_SCALE) * (GEO_LAT_MAX - GEO_LAT_MIN);
    double lat_max = GEO_LAT_MIN + (((double)la + 1.0) / GEO_STEP_SCALE) * (GEO_LAT_MAX - GEO_LAT_MIN);
    double lon_min = -180.0 + ((double)lo / GEO_STEP_SCALE) * 360.0;
    double lon_max = -180.0 + (((double)lo + 1.0) / GEO_STEP_SCALE) * 360.0;
    *lat = (lat_min + lat_max) / 2.0;
    *lon = (lon_min + lon_max) / 2.0;
}

static double geo_haversine(double lon1, double lat1, double lon2, double lat2)
{
    double dlat = (lat2 - lat1) * GEO_DEG2RAD;
    double dlon = (lon2 - lon1) * GEO_DEG2RAD;
    double a = sin(dlat / 2.0) * sin(dlat / 2.0) +
               cos(lat1 * GEO_DEG2RAD) * cos(lat2 * GEO_DEG2RAD) * sin(dlon / 2.0) * sin(dlon / 2.0);
    if (a < 0.0) a = 0.0;
    if (a > 1.0) a = 1.0;
    return 2.0 * GEO_EARTH_RADIUS * asin(sqrt(a));
}

static int geo_unit_factor(const sds_t *u, double *factor)
{
    if (ext_ci_eq(u, "m"))
    {
        *factor = 1.0;
    }
    else if (ext_ci_eq(u, "km"))
    {
        *factor = 1000.0;
    }
    else if (ext_ci_eq(u, "ft"))
    {
        *factor = 0.3048;
    }
    else if (ext_ci_eq(u, "mi"))
    {
        *factor = 1609.34;
    }
    else
    {
        return 0;
    }
    return 1;
}

static int geo_valid_lonlat(double lon, double lat)
{
    return lon >= -180.0 && lon <= 180.0 && lat >= GEO_LAT_MIN && lat <= GEO_LAT_MAX;
}

static void geo_reply_coord(cache_client_t *c, double lon, double lat)
{
    char buf[64];
    c->w.array(&c->w, 2);
    snprintf(buf, sizeof(buf), "%.17g", lon);
    c->w.bulk_cstr(&c->w, buf);
    snprintf(buf, sizeof(buf), "%.17g", lat);
    c->w.bulk_cstr(&c->w, buf);
}

static void geohash_string(double lon, double lat, char out[12])
{
    static const char base32[] = "0123456789bcdefghjkmnpqrstuvwxyz";
    double lon_min = -180.0, lon_max = 180.0;
    double lat_min = -90.0, lat_max = 90.0;
    int even = 1;
    int bit = 0, ch = 0;
    int idx = 0;
    while (idx < 11)
    {
        if (even)
        {
            double mid = (lon_min + lon_max) / 2.0;
            if (lon >= mid)
            {
                ch = (ch << 1) | 1;
                lon_min = mid;
            }
            else
            {
                ch <<= 1;
                lon_max = mid;
            }
        }
        else
        {
            double mid = (lat_min + lat_max) / 2.0;
            if (lat >= mid)
            {
                ch = (ch << 1) | 1;
                lat_min = mid;
            }
            else
            {
                ch <<= 1;
                lat_max = mid;
            }
        }
        even = !even;
        if (++bit == 5)
        {
            out[idx++] = base32[ch];
            bit = 0;
            ch = 0;
        }
    }
    out[idx] = '\0';
    /* Redis 内部只用 52 位编码，输出 11 位 geohash 时末位固定补 '0' */
    out[10] = '0';
}

static void geoadd_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    int i = 2;
    int nx = 0, xx = 0, chflag = 0;
    while (i < argc)
    {
        if (ext_ci_eq(argv[i], "NX"))
        {
            nx = 1;
            i++;
        }
        else if (ext_ci_eq(argv[i], "XX"))
        {
            xx = 1;
            i++;
        }
        else if (ext_ci_eq(argv[i], "CH"))
        {
            chflag = 1;
            i++;
        }
        else
        {
            break;
        }
    }
    if (nx && xx)
    {
        c->w.error(&c->w, "ERR XX and NX options at the same time are not compatible");
        return;
    }
    int rem = argc - i;
    if (rem < 3 || (rem % 3) != 0)
    {
        cache_reply_syntax(c);
        return;
    }
    int n = rem / 3;
    double *lons = (double *)malloc((size_t)n * sizeof(double));
    double *lats = (double *)malloc((size_t)n * sizeof(double));
    uint64_t *bits = (uint64_t *)malloc((size_t)n * sizeof(uint64_t));
    if (lons == NULL || lats == NULL || bits == NULL)
    {
        free(lons);
        free(lats);
        free(bits);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    for (int j = 0; j < n; j++)
    {
        double lon = 0, lat = 0;
        if (!cache_arg_double(c, argv[i + j * 3], &lon) ||
            !cache_arg_double(c, argv[i + j * 3 + 1], &lat))
        {
            free(lons);
            free(lats);
            free(bits);
            return;
        }
        if (!geo_valid_lonlat(lon, lat))
        {
            c->w.error(&c->w, "ERR invalid longitude,latitude pair");
            free(lons);
            free(lats);
            free(bits);
            return;
        }
        lons[j] = lon;
        lats[j] = lat;
        bits[j] = geo_encode(lon, lat);
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_ZSET)
    {
        free(lons);
        free(lats);
        free(bits);
        cache_reply_wrongtype(c);
        return;
    }
    if (obj == NULL)
    {
        if (xx)
        {
            free(lons);
            free(lats);
            free(bits);
            c->w.integer(&c->w, 0);
            return;
        }
        cache_obj_t *no = cache_obj_new_zset();
        if (no == NULL)
        {
            free(lons);
            free(lats);
            free(bits);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        sds_t *k = sds_dup(argv[1]);
        if (k == NULL || s->db_add(s, c->db, k, no) != 0)
        {
            if (k == NULL)
            {
                cache_obj_free(no);
            }
            free(lons);
            free(lats);
            free(bits);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        obj = no;
    }
    zset_t *zs = obj->ptr.zset;
    long long added = 0, changed = 0;
    for (int j = 0; j < n; j++)
    {
        const sds_t *member = argv[i + j * 3 + 2];
        double old = 0;
        int exists = zset_score(zs, member, &old);
        if (exists && nx)
        {
            continue;
        }
        if (!exists && xx)
        {
            continue;
        }
        double score = (double)bits[j];
        if (exists)
        {
            if (old != score)
            {
                sds_t *m = sds_dup(member);
                if (m == NULL || zset_insert(zs, m, score) < 0)
                {
                    free(lons);
                    free(lats);
                    free(bits);
                    c->w.error(&c->w, "ERR out of memory");
                    return;
                }
                changed++;
            }
        }
        else
        {
            sds_t *m = sds_dup(member);
            if (m == NULL || zset_insert(zs, m, score) < 0)
            {
                free(lons);
                free(lats);
                free(bits);
                c->w.error(&c->w, "ERR out of memory");
                return;
            }
            added++;
        }
    }
    if (added > 0 || changed > 0)
    {
        s->touch_key(s, c->db, argv[1]);
    }
    free(lons);
    free(lats);
    free(bits);
    c->w.integer(&c->w, chflag ? (added + changed) : added);
}

static void geopos_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_ZSET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    c->w.array(&c->w, argc - 2);
    for (int i = 2; i < argc; i++)
    {
        double score = 0;
        if (obj == NULL || !zset_score(obj->ptr.zset, argv[i], &score))
        {
            c->w.null_array(&c->w);
            continue;
        }
        uint64_t bits = (uint64_t)score;
        double lon = 0, lat = 0;
        geo_decode(bits, &lon, &lat);
        geo_reply_coord(c, lon, lat);
    }
}

static void geodist_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    if (argc > 5)
    {
        cache_reply_syntax(c);
        return;
    }
    double factor = 1.0;
    if (argc == 5 && !geo_unit_factor(argv[4], &factor))
    {
        c->w.error(&c->w, "ERR unsupported unit provided. please use m, km, ft, mi");
        return;
    }
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_ZSET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    double s1 = 0, s2 = 0;
    if (obj == NULL || !zset_score(obj->ptr.zset, argv[2], &s1) ||
        !zset_score(obj->ptr.zset, argv[3], &s2))
    {
        c->w.null(&c->w);
        return;
    }
    double lon1 = 0, lat1 = 0, lon2 = 0, lat2 = 0;
    geo_decode((uint64_t)s1, &lon1, &lat1);
    geo_decode((uint64_t)s2, &lon2, &lat2);
    double dist = geo_haversine(lon1, lat1, lon2, lat2) / factor;
    char buf[64];
    snprintf(buf, sizeof(buf), "%.4f", dist);
    c->w.bulk_cstr(&c->w, buf);
}

static void geohash_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_ZSET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    c->w.array(&c->w, argc - 2);
    for (int i = 2; i < argc; i++)
    {
        double score = 0;
        if (obj == NULL || !zset_score(obj->ptr.zset, argv[i], &score))
        {
            c->w.null(&c->w);
            continue;
        }
        double lon = 0, lat = 0;
        geo_decode((uint64_t)score, &lon, &lat);
        char h[12];
        geohash_string(lon, lat, h);
        c->w.bulk_cstr(&c->w, h);
    }
}

typedef struct geo_res
{
    const sds_t *member;
    double dist;
    uint64_t hash;
    double lon;
    double lat;
} geo_res_t;

static int geo_cmp_asc(const void *a, const void *b)
{
    const geo_res_t *x = (const geo_res_t *)a;
    const geo_res_t *y = (const geo_res_t *)b;
    if (x->dist < y->dist) return -1;
    if (x->dist > y->dist) return 1;
    return sds_cmp(x->member, y->member);
}

static int geo_cmp_desc(const void *a, const void *b)
{
    const geo_res_t *x = (const geo_res_t *)a;
    const geo_res_t *y = (const geo_res_t *)b;
    if (x->dist > y->dist) return -1;
    if (x->dist < y->dist) return 1;
    return sds_cmp(x->member, y->member);
}

static geo_res_t *geo_collect(const cache_obj_t *obj, double c_lon, double c_lat,
                              int bybox, double radius_m, double width_m, double height_m,
                              int sort_dir, long long count, size_t *n_out)
{
    *n_out = 0;
    if (obj == NULL || obj->type != CACHE_OBJ_ZSET || obj->ptr.zset == NULL)
    {
        return NULL;
    }
    zset_t *zs = obj->ptr.zset;
    geo_res_t *arr = NULL;
    size_t n = 0, cap = 0;
    for (zskiplist_node_t *zn = zs->zsl->header->level[0].forward; zn != NULL;
         zn = zn->level[0].forward)
    {
        uint64_t bits = (uint64_t)zn->score;
        double lon = 0, lat = 0;
        geo_decode(bits, &lon, &lat);
        double dist = geo_haversine(c_lon, c_lat, lon, lat);
        int match = 0;
        if (!bybox)
        {
            match = dist <= radius_m;
        }
        else
        {
            double dy = fabs(lat - c_lat) * GEO_DEG2RAD * GEO_EARTH_RADIUS;
            double dx = fabs(lon - c_lon) * GEO_DEG2RAD * GEO_EARTH_RADIUS *
                        cos(c_lat * GEO_DEG2RAD);
            match = dx <= width_m / 2.0 && dy <= height_m / 2.0;
        }
        if (!match)
        {
            continue;
        }
        if (n == cap)
        {
            size_t ncap = cap == 0 ? 16 : cap * 2;
            geo_res_t *na = (geo_res_t *)realloc(arr, ncap * sizeof(geo_res_t));
            if (na == NULL)
            {
                free(arr);
                return NULL;
            }
            arr = na;
            cap = ncap;
        }
        arr[n].member = zn->ele;
        arr[n].dist = dist;
        arr[n].hash = bits;
        arr[n].lon = lon;
        arr[n].lat = lat;
        n++;
    }
    if (sort_dir != 0)
    {
        qsort(arr, n, sizeof(geo_res_t), sort_dir > 0 ? geo_cmp_asc : geo_cmp_desc);
    }
    if (count >= 0 && (size_t)count < n)
    {
        n = (size_t)count;
    }
    *n_out = n;
    return arr;
}

static void geo_reply_results(cache_client_t *c, geo_res_t *res, size_t n,
                              int withcoord, int withdist, int withhash, double unit_factor)
{
    c->w.array(&c->w, (long)n);
    for (size_t i = 0; i < n; i++)
    {
        if (!withcoord && !withdist && !withhash)
        {
            c->w.bulk_sds(&c->w, res[i].member);
            continue;
        }
        c->w.array(&c->w, 1 + (withdist ? 1 : 0) + (withhash ? 1 : 0) + (withcoord ? 1 : 0));
        c->w.bulk_sds(&c->w, res[i].member);
        if (withdist)
        {
            char buf[64];
            snprintf(buf, sizeof(buf), "%.4f", res[i].dist / unit_factor);
            c->w.bulk_cstr(&c->w, buf);
        }
        if (withhash)
        {
            c->w.integer(&c->w, (long long)res[i].hash);
        }
        if (withcoord)
        {
            geo_reply_coord(c, res[i].lon, res[i].lat);
        }
    }
}

/* 解析 GEOSEARCH 的 FROM/BY 部分，成功返回下一个待解析位置，失败返回 -1 */
static int geo_parse_search_opts(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv,
                                 int i, double *c_lon, double *c_lat, int *bybox,
                                 double *radius_m, double *width_m, double *height_m,
                                 double *unit_factor_out)
{
    int have_from = 0, have_by = 0;
    *bybox = 0;
    *radius_m = 0;
    *width_m = 0;
    *height_m = 0;
    *unit_factor_out = 1.0;
    if (i < argc && ext_ci_eq(argv[i], "FROMMEMBER"))
    {
        if (i + 1 >= argc)
        {
            cache_reply_syntax(c);
            return -1;
        }
        cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
        if (obj != NULL && obj->type != CACHE_OBJ_ZSET)
        {
            cache_reply_wrongtype(c);
            return -1;
        }
        double score = 0;
        if (obj == NULL || !zset_score(obj->ptr.zset, argv[i + 1], &score))
        {
            /* 成员不存在：返回 0 结果（由调用方用 have_from=-2 表示） */
            have_from = -2;
            *c_lon = 0;
            *c_lat = 0;
        }
        else
        {
            geo_decode((uint64_t)score, c_lon, c_lat);
            have_from = 1;
        }
        i += 2;
    }
    else if (i < argc && ext_ci_eq(argv[i], "FROMLONLAT"))
    {
        if (i + 2 >= argc)
        {
            cache_reply_syntax(c);
            return -1;
        }
        double lon = 0, lat = 0;
        if (!cache_arg_double(c, argv[i + 1], &lon) || !cache_arg_double(c, argv[i + 2], &lat))
        {
            return -1;
        }
        if (!geo_valid_lonlat(lon, lat))
        {
            c->w.error(&c->w, "ERR invalid longitude,latitude pair");
            return -1;
        }
        *c_lon = lon;
        *c_lat = lat;
        have_from = 1;
        i += 3;
    }
    if (!have_from && (i >= argc || (have_from != -2)))
    {
        cache_reply_syntax(c);
        return -1;
    }
    if (i < argc && ext_ci_eq(argv[i], "BYRADIUS"))
    {
        if (i + 2 >= argc)
        {
            cache_reply_syntax(c);
            return -1;
        }
        double r = 0, factor = 1;
        if (!cache_arg_double(c, argv[i + 1], &r))
        {
            return -1;
        }
        if (r < 0)
        {
            c->w.error(&c->w, "ERR radius cannot be negative");
            return -1;
        }
        if (!geo_unit_factor(argv[i + 2], &factor))
        {
            c->w.error(&c->w, "ERR unsupported unit provided. please use m, km, ft, mi");
            return -1;
        }
        *radius_m = r * factor;
        *unit_factor_out = factor;
        *bybox = 0;
        have_by = 1;
        i += 3;
    }
    else if (i < argc && ext_ci_eq(argv[i], "BYBOX"))
    {
        if (i + 3 >= argc)
        {
            cache_reply_syntax(c);
            return -1;
        }
        double w = 0, h = 0, factor = 1;
        if (!cache_arg_double(c, argv[i + 1], &w) || !cache_arg_double(c, argv[i + 2], &h))
        {
            return -1;
        }
        if (w < 0 || h < 0)
        {
            c->w.error(&c->w, "ERR height or width cannot be negative");
            return -1;
        }
        if (!geo_unit_factor(argv[i + 3], &factor))
        {
            c->w.error(&c->w, "ERR unsupported unit provided. please use m, km, ft, mi");
            return -1;
        }
        *width_m = w * factor;
        *height_m = h * factor;
        *unit_factor_out = factor;
        *bybox = 1;
        have_by = 1;
        i += 4;
    }
    if (!have_by)
    {
        cache_reply_syntax(c);
        return -1;
    }
    if (have_from == -2)
    {
        /* 用特殊返回值通知调用方：中心成员缺失，返回空数组 */
        return -2;
    }
    return i;
}

static void geosearch_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    double c_lon = 0, c_lat = 0, radius_m = 0, width_m = 0, height_m = 0;
    double unit_factor = 1.0;
    int bybox = 0;
    int i = geo_parse_search_opts(s, c, argc, argv, 2, &c_lon, &c_lat, &bybox,
                                  &radius_m, &width_m, &height_m, &unit_factor);
    if (i == -2)
    {
        c->w.array(&c->w, 0);
        return;
    }
    if (i < 0)
    {
        return;
    }
    int sort_dir = 0;
    long long count = -1;
    int withcoord = 0, withdist = 0, withhash = 0;
    while (i < argc)
    {
        if (ext_ci_eq(argv[i], "ASC"))
        {
            sort_dir = 1;
            i++;
        }
        else if (ext_ci_eq(argv[i], "DESC"))
        {
            sort_dir = -1;
            i++;
        }
        else if (ext_ci_eq(argv[i], "COUNT"))
        {
            if (i + 1 >= argc)
            {
                cache_reply_syntax(c);
                return;
            }
            long long cn = 0;
            if (!cache_arg_ll(c, argv[i + 1], &cn))
            {
                return;
            }
            if (cn < 0)
            {
                c->w.error(&c->w, "ERR COUNT can't be negative");
                return;
            }
            count = cn;
            i += 2;
            if (i < argc && ext_ci_eq(argv[i], "ANY"))
            {
                i++;
            }
        }
        else if (ext_ci_eq(argv[i], "WITHCOORD"))
        {
            withcoord = 1;
            i++;
        }
        else if (ext_ci_eq(argv[i], "WITHDIST"))
        {
            withdist = 1;
            i++;
        }
        else if (ext_ci_eq(argv[i], "WITHHASH"))
        {
            withhash = 1;
            i++;
        }
        else
        {
            cache_reply_syntax(c);
            return;
        }
    }
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_ZSET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    size_t n = 0;
    geo_res_t *res = geo_collect(obj, c_lon, c_lat, bybox, radius_m, width_m, height_m,
                                 sort_dir, count, &n);
    if (res == NULL && n > 0)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    geo_reply_results(c, res, n, withcoord, withdist, withhash, unit_factor);
    free(res);
}

static int geo_store_to_key(cache_server_t *s, cache_client_t *c, const sds_t *dest,
                            geo_res_t *res, size_t n, int storedist, double unit_factor)
{
    if (n == 0)
    {
        s->db_delete(s, c->db, dest);
        return 0;
    }
    cache_obj_t *zo = cache_obj_new_zset();
    if (zo == NULL)
    {
        return -1;
    }
    for (size_t i = 0; i < n; i++)
    {
        double score = storedist ? (res[i].dist / unit_factor) : (double)res[i].hash;
        sds_t *m = sds_dup(res[i].member);
        if (m == NULL || zset_insert(zo->ptr.zset, m, score) < 0)
        {
            cache_obj_free(zo);
            return -1;
        }
    }
    sds_t *dk = sds_dup(dest);
    if (dk == NULL)
    {
        cache_obj_free(zo);
        return -1;
    }
    if (s->db_set(s, c->db, dk, zo) < 0)
    {
        return -1;
    }
    return 0;
}

static void georadius_generic(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv,
                              int bymember)
{
    /* argv: [cmd, key, (member | lon lat), radius, unit, options...] */
    int i = 0;
    int center_missing = 0;
    double c_lon = 0, c_lat = 0;
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_ZSET)
    {
        cache_reply_wrongtype(c);
        return;
    }
    if (bymember)
    {
        if (argc < 5)
        {
            cache_reply_syntax(c);
            return;
        }
        double score = 0;
        if (obj == NULL || !zset_score(obj->ptr.zset, argv[2], &score))
        {
            center_missing = 1;
        }
        else
        {
            geo_decode((uint64_t)score, &c_lon, &c_lat);
        }
        i = 3;
    }
    else
    {
        if (argc < 6)
        {
            cache_reply_syntax(c);
            return;
        }
        if (!cache_arg_double(c, argv[2], &c_lon) || !cache_arg_double(c, argv[3], &c_lat))
        {
            return;
        }
        if (!geo_valid_lonlat(c_lon, c_lat))
        {
            c->w.error(&c->w, "ERR invalid longitude,latitude pair");
            return;
        }
        i = 4;
    }
    double radius = 0, factor = 1;
    if (i + 1 >= argc)
    {
        cache_reply_syntax(c);
        return;
    }
    if (!cache_arg_double(c, argv[i], &radius))
    {
        return;
    }
    if (radius < 0)
    {
        c->w.error(&c->w, "ERR radius cannot be negative");
        return;
    }
    if (!geo_unit_factor(argv[i + 1], &factor))
    {
        c->w.error(&c->w, "ERR unsupported unit provided. please use m, km, ft, mi");
        return;
    }
    i += 2;
    int withcoord = 0, withdist = 0, withhash = 0, sort_dir = 0;
    long long count = -1;
    sds_t *store_key = NULL;
    sds_t *storedist_key = NULL;
    while (i < argc)
    {
        if (ext_ci_eq(argv[i], "WITHCOORD"))
        {
            withcoord = 1;
            i++;
        }
        else if (ext_ci_eq(argv[i], "WITHDIST"))
        {
            withdist = 1;
            i++;
        }
        else if (ext_ci_eq(argv[i], "WITHHASH"))
        {
            withhash = 1;
            i++;
        }
        else if (ext_ci_eq(argv[i], "ASC"))
        {
            sort_dir = 1;
            i++;
        }
        else if (ext_ci_eq(argv[i], "DESC"))
        {
            sort_dir = -1;
            i++;
        }
        else if (ext_ci_eq(argv[i], "COUNT"))
        {
            if (i + 1 >= argc)
            {
                cache_reply_syntax(c);
                return;
            }
            if (!cache_arg_ll(c, argv[i + 1], &count))
            {
                return;
            }
            if (count < 0)
            {
                c->w.error(&c->w, "ERR COUNT can't be negative");
                return;
            }
            i += 2;
            if (i < argc && ext_ci_eq(argv[i], "ANY"))
            {
                i++;
            }
        }
        else if (ext_ci_eq(argv[i], "STORE"))
        {
            if (i + 1 >= argc)
            {
                cache_reply_syntax(c);
                return;
            }
            store_key = argv[i + 1];
            i += 2;
        }
        else if (ext_ci_eq(argv[i], "STOREDIST"))
        {
            if (i + 1 >= argc)
            {
                cache_reply_syntax(c);
                return;
            }
            storedist_key = argv[i + 1];
            i += 2;
        }
        else
        {
            cache_reply_syntax(c);
            return;
        }
    }
    size_t n = 0;
    geo_res_t *res = NULL;
    if (!center_missing)
    {
        res = geo_collect(obj, c_lon, c_lat, 0, radius * factor, 0, 0, sort_dir, count, &n);
    }
    if (store_key != NULL || storedist_key != NULL)
    {
        int rc = 0;
        if (store_key != NULL)
        {
            rc = geo_store_to_key(s, c, store_key, res, n, 0, factor);
        }
        if (rc == 0 && storedist_key != NULL)
        {
            rc = geo_store_to_key(s, c, storedist_key, res, n, 1, factor);
        }
        free(res);
        if (rc != 0)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        c->w.integer(&c->w, (long long)n);
        return;
    }
    geo_reply_results(c, res, n, withcoord, withdist, withhash, factor);
    free(res);
}

static void georadius_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    georadius_generic(s, c, argc, argv, 0);
}

static void georadiusbymember_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    georadius_generic(s, c, argc, argv, 1);
}

/* ============================================================
 * Stream：XADD / XLEN / XRANGE / XREVRANGE / XREAD / XDEL / XTRIM
 * ============================================================ */

static int parse_u64_sds(const sds_t *arg, uint64_t *out)
{
    if (arg == NULL || arg->len == 0 || arg->len > 20)
    {
        return 0;
    }
    uint64_t v = 0;
    for (size_t i = 0; i < arg->len; i++)
    {
        char ch = arg->buf[i];
        if (ch < '0' || ch > '9')
        {
            return 0;
        }
        uint64_t d = (uint64_t)(ch - '0');
        if (v > (UINT64_MAX - d) / 10ULL)
        {
            return 0;
        }
        v = v * 10ULL + d;
    }
    *out = v;
    return 1;
}

/* 解析范围边界 ID：支持 - +、ms、ms-seq、(id 排除 */
static int parse_stream_range_id(const sds_t *arg, int is_end, uint64_t *ms, uint64_t *seq,
                                int *exclusive)
{
    *exclusive = 0;
    if (arg == NULL || arg->len == 0)
    {
        return -1;
    }
    const char *p = arg->buf;
    size_t len = arg->len;
    if (len == 1 && p[0] == '-')
    {
        *ms = 0;
        *seq = 0;
        return 0;
    }
    if (len == 1 && p[0] == '+')
    {
        *ms = UINT64_MAX;
        *seq = UINT64_MAX;
        return 0;
    }
    if (p[0] == '(')
    {
        *exclusive = 1;
        p++;
        len--;
        if (len == 0)
        {
            return -1;
        }
    }
    /* 查找 '-' 分隔符 */
    const char *dash = NULL;
    for (size_t i = 0; i < len; i++)
    {
        if (p[i] == '-')
        {
            dash = p + i;
            break;
        }
    }
    sds_t tmp_ms;
    if (dash != NULL)
    {
        size_t mlen = (size_t)(dash - p);
        if (mlen == 0)
        {
            return -1;
        }
        tmp_ms.len = mlen;
        tmp_ms.alloc = mlen + 1;
        tmp_ms.buf = (char *)p;
        if (!parse_u64_sds(&tmp_ms, ms))
        {
            return -1;
        }
        sds_t tmp_seq;
        size_t slen = len - mlen - 1;
        if (slen == 0)
        {
            return -1;
        }
        tmp_seq.len = slen;
        tmp_seq.alloc = slen + 1;
        tmp_seq.buf = (char *)(dash + 1);
        if (!parse_u64_sds(&tmp_seq, seq))
        {
            return -1;
        }
    }
    else
    {
        sds_t tmp_ms2;
        tmp_ms2.len = len;
        tmp_ms2.alloc = len + 1;
        tmp_ms2.buf = (char *)p;
        if (!parse_u64_sds(&tmp_ms2, ms))
        {
            return -1;
        }
        *seq = is_end ? UINT64_MAX : 0;
    }
    return 0;
}

static int parse_stream_exact_id(const sds_t *arg, uint64_t *ms, uint64_t *seq)
{
    int excl = 0;
    if (parse_stream_range_id(arg, 0, ms, seq, &excl) != 0 || excl)
    {
        return -1;
    }
    /* 对 XREAD 等目标 ID，"ms" 的 seq 按 0；"+" "-" 不接受 */
    if ((arg->len == 1 && (arg->buf[0] == '+' || arg->buf[0] == '-')))
    {
        return -1;
    }
    return 0;
}

static int stream_id_cmp(uint64_t ams, uint64_t aseq, uint64_t bms, uint64_t bseq)
{
    if (ams < bms) return -1;
    if (ams > bms) return 1;
    if (aseq < bseq) return -1;
    if (aseq > bseq) return 1;
    return 0;
}

static void stream_entry_free_fields(cache_stream_entry_t *e)
{
    if (e->fields != NULL)
    {
        for (int i = 0; i < e->num_fields * 2; i++)
        {
            sds_free(e->fields[i]);
        }
        free(e->fields);
        e->fields = NULL;
    }
    e->num_fields = 0;
}

static size_t stream_trim_front(cache_stream_t *st, size_t k)
{
    if (k > st->len)
    {
        k = st->len;
    }
    for (size_t i = 0; i < k; i++)
    {
        stream_entry_free_fields(&st->entries[i]);
    }
    if (k > 0 && k < st->len)
    {
        memmove(st->entries, st->entries + k, (st->len - k) * sizeof(cache_stream_entry_t));
    }
    st->len -= k;
    return k;
}

static void stream_reply_entry(cache_client_t *c, const cache_stream_entry_t *e)
{
    char idbuf[64];
    ext_id_to_sds(idbuf, sizeof(idbuf), e->ms, e->seq);
    c->w.array(&c->w, 2);
    c->w.bulk_cstr(&c->w, idbuf);
    c->w.array(&c->w, (long)e->num_fields * 2);
    for (int i = 0; i < e->num_fields * 2; i++)
    {
        c->w.bulk_sds(&c->w, e->fields[i]);
    }
}

static void xadd_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    int i = 2;
    int nomkstream = 0;
    long long maxlen = -1;
    int have_maxlen = 0;
    while (i < argc)
    {
        if (ext_ci_eq(argv[i], "NOMKSTREAM"))
        {
            nomkstream = 1;
            i++;
        }
        else if (ext_ci_eq(argv[i], "MAXLEN"))
        {
            i++;
            if (i < argc && (ext_ci_eq(argv[i], "~") || ext_ci_eq(argv[i], "=")))
            {
                i++;
            }
            if (i >= argc)
            {
                cache_reply_syntax(c);
                return;
            }
            if (!cache_arg_ll(c, argv[i], &maxlen))
            {
                return;
            }
            if (maxlen < 0)
            {
                c->w.error(&c->w, "ERR The MAXLEN argument must be >= 0.");
                return;
            }
            have_maxlen = 1;
            i++;
            if (i < argc && ext_ci_eq(argv[i], "LIMIT"))
            {
                if (i + 1 >= argc)
                {
                    cache_reply_syntax(c);
                    return;
                }
                long long limit = 0;
                if (!cache_arg_ll(c, argv[i + 1], &limit))
                {
                    return;
                }
                i += 2;
            }
        }
        else
        {
            break;
        }
    }
    if (i >= argc)
    {
        cache_reply_syntax(c);
        return;
    }
    sds_t *idarg = argv[i++];
    int rem = argc - i;
    if (rem < 2 || (rem % 2) != 0)
    {
        c->w.error(&c->w, "ERR wrong number of arguments for 'xadd' command");
        return;
    }
    int nfields = rem / 2;
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_STREAM)
    {
        cache_reply_wrongtype(c);
        return;
    }
    if (obj == NULL && nomkstream)
    {
        c->w.null(&c->w);
        return;
    }
    int exists = (obj != NULL);
    cache_stream_t *st = exists ? obj->ptr.stream : NULL;
    uint64_t ms = 0, seq = 0;
    uint64_t now_ms = cache_mstime();
    if (idarg->len == 1 && idarg->buf[0] == '*')
    {
        if (!exists)
        {
            ms = now_ms;
            seq = 0;
        }
        else
        {
            if (now_ms > st->last_ms)
            {
                ms = now_ms;
                seq = 0;
            }
            else
            {
                ms = st->last_ms;
                seq = st->last_seq + 1;
            }
        }
    }
    else
    {
        /* 支持 ms-* */
        int dash_pos = -1;
        for (size_t k = 0; k < idarg->len; k++)
        {
            if (idarg->buf[k] == '-')
            {
                dash_pos = (int)k;
                break;
            }
        }
        int ok = 0;
        if (dash_pos > 0 && (size_t)dash_pos + 1 < idarg->len &&
            idarg->len - (size_t)dash_pos - 1 == 1 &&
            idarg->buf[dash_pos + 1] == '*')
        {
            sds_t mpart;
            mpart.len = (size_t)dash_pos;
            mpart.alloc = mpart.len + 1;
            mpart.buf = idarg->buf;
            if (!parse_u64_sds(&mpart, &ms))
            {
                c->w.error(&c->w, "ERR Invalid stream ID specified as stream command argument");
                return;
            }
            if (exists && ms == st->last_ms)
            {
                seq = st->last_seq + 1;
            }
            else
            {
                seq = 0;
            }
            ok = 1;
        }
        else
        {
            if (parse_stream_exact_id(idarg, &ms, &seq) != 0)
            {
                c->w.error(&c->w, "ERR Invalid stream ID specified as stream command argument");
                return;
            }
            ok = 1;
        }
        if (!ok)
        {
            c->w.error(&c->w, "ERR Invalid stream ID specified as stream command argument");
            return;
        }
        if (exists &&
            (ms < st->last_ms || (ms == st->last_ms && seq <= st->last_seq)))
        {
            c->w.error(&c->w,
                       "ERR The ID specified in XADD is equal or smaller than the target stream top item");
            return;
        }
        if (!exists && ms == 0 && seq == 0)
        {
            c->w.error(&c->w, "ERR The ID specified in XADD must be greater than 0-0");
            return;
        }
    }
    if (!exists)
    {
        cache_obj_t *no = cache_obj_new_stream();
        if (no == NULL)
        {
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        sds_t *k = sds_dup(argv[1]);
        if (k == NULL || s->db_add(s, c->db, k, no) != 0)
        {
            if (k == NULL)
            {
                cache_obj_free(no);
            }
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        obj = no;
        st = obj->ptr.stream;
    }
    sds_t **fields = (sds_t **)calloc((size_t)nfields * 2, sizeof(sds_t *));
    if (fields == NULL)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    for (int j = 0; j < nfields * 2; j++)
    {
        fields[j] = sds_dup(argv[i + j]);
        if (fields[j] == NULL)
        {
            for (int t = 0; t < j; t++)
            {
                sds_free(fields[t]);
            }
            free(fields);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
    }
    if (cache_stream_append(st, ms, seq, nfields, fields) != 1)
    {
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    if (have_maxlen && (long long)st->len > maxlen)
    {
        stream_trim_front(st, st->len - (size_t)maxlen);
    }
    s->touch_key(s, c->db, argv[1]);
    /* 确定性传播：展开 * 并带上实际生效的 MAXLEN */
    char idbuf[64];
    ext_id_to_sds(idbuf, sizeof(idbuf), ms, seq);
    s->prop_begin(s, c->db);
    s->prop_add(s, "XADD");
    s->prop_add_sds(s, argv[1]);
    if (have_maxlen)
    {
        char mlbuf[32];
        snprintf(mlbuf, sizeof(mlbuf), "%lld", maxlen);
        s->prop_add(s, "MAXLEN");
        s->prop_add(s, mlbuf);
    }
    s->prop_add(s, idbuf);
    for (int j = 0; j < nfields * 2; j++)
    {
        s->prop_add_sds(s, argv[i + j]);
    }
    c->w.bulk_cstr(&c->w, idbuf);
    if (s->notify_blocked != NULL)
    {
        s->notify_blocked(s);
    }
}

static void xlen_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    if (obj->type != CACHE_OBJ_STREAM)
    {
        cache_reply_wrongtype(c);
        return;
    }
    c->w.integer(&c->w, (long long)obj->ptr.stream->len);
}

static void xrange_generic(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv,
                           int reverse)
{
    if (argc != 4 && argc != 6)
    {
        cache_reply_syntax(c);
        return;
    }
    const sds_t *lo_arg = reverse ? argv[3] : argv[2];
    const sds_t *hi_arg = reverse ? argv[2] : argv[3];
    uint64_t loms = 0, loseq = 0, hims = 0, hiseq = 0;
    int lo_excl = 0, hi_excl = 0;
    if (parse_stream_range_id(lo_arg, 0, &loms, &loseq, &lo_excl) != 0 ||
        parse_stream_range_id(hi_arg, 1, &hims, &hiseq, &hi_excl) != 0)
    {
        c->w.error(&c->w, "ERR Invalid stream ID specified as stream command argument");
        return;
    }
    long long count = -1;
    if (argc == 6)
    {
        if (!ext_ci_eq(argv[4], "COUNT"))
        {
            cache_reply_syntax(c);
            return;
        }
        if (!cache_arg_ll(c, argv[5], &count))
        {
            return;
        }
        if (count < 0)
        {
            c->w.error(&c->w, "ERR COUNT can't be negative");
            return;
        }
    }
    cache_obj_t *obj = s->lookup_key_read(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_STREAM)
    {
        cache_reply_wrongtype(c);
        return;
    }
    if (obj == NULL || count == 0)
    {
        c->w.array(&c->w, 0);
        return;
    }
    cache_stream_t *st = obj->ptr.stream;
    long long n = 0;
    for (size_t idx = 0; idx < st->len; idx++)
    {
        cache_stream_entry_t *e = &st->entries[idx];
        int clo = stream_id_cmp(e->ms, e->seq, loms, loseq);
        int chi = stream_id_cmp(e->ms, e->seq, hims, hiseq);
        if (clo < 0 || (lo_excl && clo == 0))
        {
            continue;
        }
        if (chi > 0 || (hi_excl && chi == 0))
        {
            continue;
        }
        n++;
    }
    if (count >= 0 && n > count)
    {
        n = count;
    }
    c->w.array(&c->w, n);
    long long emitted = 0;
    if (!reverse)
    {
        for (size_t idx = 0; idx < st->len && emitted < n; idx++)
        {
            cache_stream_entry_t *e = &st->entries[idx];
            int clo = stream_id_cmp(e->ms, e->seq, loms, loseq);
            int chi = stream_id_cmp(e->ms, e->seq, hims, hiseq);
            if (clo < 0 || (lo_excl && clo == 0)) continue;
            if (chi > 0 || (hi_excl && chi == 0)) continue;
            stream_reply_entry(c, e);
            emitted++;
        }
    }
    else
    {
        for (size_t idx = st->len; idx > 0 && emitted < n; idx--)
        {
            cache_stream_entry_t *e = &st->entries[idx - 1];
            int clo = stream_id_cmp(e->ms, e->seq, loms, loseq);
            int chi = stream_id_cmp(e->ms, e->seq, hims, hiseq);
            if (clo < 0 || (lo_excl && clo == 0)) continue;
            if (chi > 0 || (hi_excl && chi == 0)) continue;
            stream_reply_entry(c, e);
            emitted++;
        }
    }
}

static void xrange_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    xrange_generic(s, c, argc, argv, 0);
}

static void xrevrange_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    xrange_generic(s, c, argc, argv, 1);
}

static void xdel_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    uint64_t *ms = (uint64_t *)calloc((size_t)(argc - 2), sizeof(uint64_t));
    uint64_t *seq = (uint64_t *)calloc((size_t)(argc - 2), sizeof(uint64_t));
    if (ms == NULL || seq == NULL)
    {
        free(ms);
        free(seq);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    for (int i = 2; i < argc; i++)
    {
        if (parse_stream_exact_id(argv[i], &ms[i - 2], &seq[i - 2]) != 0)
        {
            free(ms);
            free(seq);
            c->w.error(&c->w, "ERR Invalid stream ID specified as stream command argument");
            return;
        }
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_STREAM)
    {
        free(ms);
        free(seq);
        cache_reply_wrongtype(c);
        return;
    }
    if (obj == NULL)
    {
        free(ms);
        free(seq);
        c->w.integer(&c->w, 0);
        return;
    }
    cache_stream_t *st = obj->ptr.stream;
    size_t w = 0;
    long long removed = 0;
    for (size_t idx = 0; idx < st->len; idx++)
    {
        int match = 0;
        for (int j = 0; j < argc - 2; j++)
        {
            if (st->entries[idx].ms == ms[j] && st->entries[idx].seq == seq[j])
            {
                match = 1;
                break;
            }
        }
        if (match)
        {
            stream_entry_free_fields(&st->entries[idx]);
            removed++;
        }
        else
        {
            if (w != idx)
            {
                st->entries[w] = st->entries[idx];
            }
            w++;
        }
    }
    st->len = w;
    if (removed > 0)
    {
        s->touch_key(s, c->db, argv[1]);
    }
    free(ms);
    free(seq);
    c->w.integer(&c->w, removed);
}

static void xtrim_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    (void)argc;
    /* XTRIM key MAXLEN [~|=] count */
    if (argc < 4)
    {
        cache_reply_syntax(c);
        return;
    }
    if (!ext_ci_eq(argv[2], "MAXLEN"))
    {
        cache_reply_syntax(c);
        return;
    }
    int i = 3;
    if (i < argc && (ext_ci_eq(argv[i], "~") || ext_ci_eq(argv[i], "=")))
    {
        i++;
    }
    if (i >= argc)
    {
        cache_reply_syntax(c);
        return;
    }
    long long maxlen = 0;
    if (!cache_arg_ll(c, argv[i], &maxlen))
    {
        return;
    }
    if (maxlen < 0)
    {
        c->w.error(&c->w, "ERR The MAXLEN argument must be >= 0.");
        return;
    }
    cache_obj_t *obj = s->lookup_key_write(s, c->db, argv[1]);
    if (obj != NULL && obj->type != CACHE_OBJ_STREAM)
    {
        cache_reply_wrongtype(c);
        return;
    }
    if (obj == NULL)
    {
        c->w.integer(&c->w, 0);
        return;
    }
    cache_stream_t *st = obj->ptr.stream;
    size_t removed = 0;
    if ((long long)st->len > maxlen)
    {
        removed = stream_trim_front(st, st->len - (size_t)maxlen);
    }
    if (removed > 0)
    {
        s->touch_key(s, c->db, argv[1]);
    }
    /* 规范化传播 */
    char mlbuf[32];
    snprintf(mlbuf, sizeof(mlbuf), "%lld", maxlen);
    s->prop_begin(s, c->db);
    s->prop_add(s, "XTRIM");
    s->prop_add_sds(s, argv[1]);
    s->prop_add(s, "MAXLEN");
    s->prop_add(s, mlbuf);
    c->w.integer(&c->w, (long long)removed);
}

static void xread_cmd(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv)
{
    int i = 1;
    long long count = -1;
    long long block = -1;
    while (i < argc && !ext_ci_eq(argv[i], "STREAMS"))
    {
        if (ext_ci_eq(argv[i], "COUNT"))
        {
            if (i + 1 >= argc || !cache_arg_ll(c, argv[i + 1], &count))
            {
                if (i + 1 >= argc) cache_reply_syntax(c);
                return;
            }
            if (count < 0)
            {
                c->w.error(&c->w, "ERR COUNT can't be negative");
                return;
            }
            i += 2;
        }
        else if (ext_ci_eq(argv[i], "BLOCK"))
        {
            if (i + 1 >= argc || !cache_arg_ll(c, argv[i + 1], &block))
            {
                if (i + 1 >= argc) cache_reply_syntax(c);
                return;
            }
            if (block < 0)
            {
                c->w.error(&c->w, "ERR timeout is negative");
                return;
            }
            i += 2;
        }
        else
        {
            cache_reply_syntax(c);
            return;
        }
    }
    if (i >= argc || !ext_ci_eq(argv[i], "STREAMS"))
    {
        cache_reply_syntax(c);
        return;
    }
    i++;
    int rem = argc - i;
    if (rem < 2 || (rem % 2) != 0)
    {
        c->w.error(&c->w,
                   "ERR Unbalanced 'XREAD' list of streams: for each stream key an ID or '$' must be specified.");
        return;
    }
    int nkeys = rem / 2;
    sds_t **keys = argv + i;
    sds_t **ids = argv + i + nkeys;
    uint64_t *tms = (uint64_t *)calloc((size_t)nkeys, sizeof(uint64_t));
    uint64_t *tseq = (uint64_t *)calloc((size_t)nkeys, sizeof(uint64_t));
    if (tms == NULL || tseq == NULL)
    {
        free(tms);
        free(tseq);
        c->w.error(&c->w, "ERR out of memory");
        return;
    }
    for (int k = 0; k < nkeys; k++)
    {
        cache_obj_t *obj = s->lookup_key_read(s, c->db, keys[k]);
        if (obj != NULL && obj->type != CACHE_OBJ_STREAM)
        {
            free(tms);
            free(tseq);
            cache_reply_wrongtype(c);
            return;
        }
        if (ids[k]->len == 1 && ids[k]->buf[0] == '$')
        {
            if (obj != NULL)
            {
                tms[k] = obj->ptr.stream->last_ms;
                tseq[k] = obj->ptr.stream->last_seq;
            }
            else
            {
                tms[k] = 0;
                tseq[k] = 0;
            }
        }
        else
        {
            if (parse_stream_exact_id(ids[k], &tms[k], &tseq[k]) != 0)
            {
                free(tms);
                free(tseq);
                c->w.error(&c->w,
                           "ERR Invalid stream ID specified as stream command argument");
                return;
            }
        }
    }
    struct timespec deadline;
    int use_deadline = 0;
    if (block > 0)
    {
        use_deadline = 1;
        timespec_get(&deadline, TIME_UTC);
        double sec = (double)block / 1000.0;
        if (sec > 1e9) sec = 1e9;
        time_t whole = (time_t)sec;
        long nsec = (long)((sec - (double)whole) * 1e9);
        deadline.tv_sec += whole;
        deadline.tv_nsec += nsec;
        if (deadline.tv_nsec >= 1000000000L)
        {
            deadline.tv_sec += deadline.tv_nsec / 1000000000L;
            deadline.tv_nsec %= 1000000000L;
        }
    }
    int waited = 0;
    for (;;)
    {
        /* 统计每个流可返回的条数：ID 严格大于目标 ID */
        size_t *starts = (size_t *)calloc((size_t)nkeys, sizeof(size_t));
        size_t *lens = (size_t *)calloc((size_t)nkeys, sizeof(size_t));
        if (starts == NULL || lens == NULL)
        {
            free(starts);
            free(lens);
            if (waited) s->blocked_clients--;
            free(tms);
            free(tseq);
            c->w.error(&c->w, "ERR out of memory");
            return;
        }
        int nstreams = 0;
        for (int k = 0; k < nkeys; k++)
        {
            cache_obj_t *obj = s->lookup_key_read(s, c->db, keys[k]);
            if (obj == NULL)
            {
                continue;
            }
            if (obj->type != CACHE_OBJ_STREAM)
            {
                free(starts);
                free(lens);
                if (waited) s->blocked_clients--;
                free(tms);
                free(tseq);
                cache_reply_wrongtype(c);
                return;
            }
            cache_stream_t *st = obj->ptr.stream;
            size_t idx = 0;
            while (idx < st->len &&
                   stream_id_cmp(st->entries[idx].ms, st->entries[idx].seq, tms[k], tseq[k]) <= 0)
            {
                idx++;
            }
            if (idx < st->len)
            {
                size_t avail = st->len - idx;
                if (count >= 0 && (size_t)count < avail)
                {
                    avail = (size_t)count;
                }
                if (avail == 0)
                {
                    continue;
                }
                starts[k] = idx;
                lens[k] = avail;
                nstreams++;
            }
        }
        if (nstreams > 0)
        {
            if (waited) s->blocked_clients--;
            c->w.array(&c->w, nstreams);
            for (int k = 0; k < nkeys; k++)
            {
                if (lens[k] == 0)
                {
                    continue;
                }
                cache_obj_t *obj = s->lookup_key_read(s, c->db, keys[k]);
                cache_stream_t *st = obj->ptr.stream;
                c->w.array(&c->w, 2);
                c->w.bulk_sds(&c->w, keys[k]);
                c->w.array(&c->w, (long)lens[k]);
                for (size_t j = starts[k]; j < starts[k] + lens[k]; j++)
                {
                    stream_reply_entry(c, &st->entries[j]);
                }
            }
            free(starts);
            free(lens);
            free(tms);
            free(tseq);
            return;
        }
        free(starts);
        free(lens);
        if (block < 0)
        {
            free(tms);
            free(tseq);
            c->w.null_array(&c->w);
            return;
        }
        if (c->flags & CACHE_CLIENT_IN_EXEC)
        {
            if (waited) s->blocked_clients--;
            free(tms);
            free(tseq);
            c->w.null_array(&c->w);
            return;
        }
        if (s->stop)
        {
            if (waited) s->blocked_clients--;
            free(tms);
            free(tseq);
            c->w.error(&c->w, "ERR server is shutting down");
            return;
        }
        if (!waited)
        {
            s->blocked_clients++;
            waited = 1;
        }
        int rc;
        if (use_deadline)
        {
            rc = pthread_cond_timedwait(&s->block_cv, &s->lock, &deadline);
            if (rc != 0)
            {
                s->blocked_clients--;
                free(tms);
                free(tseq);
                c->w.null_array(&c->w);
                return;
            }
        }
        else
        {
            pthread_cond_wait(&s->block_cv, &s->lock);
        }
        if (s->stop)
        {
            s->blocked_clients--;
            free(tms);
            free(tseq);
            c->w.error(&c->w, "ERR server is shutting down");
            return;
        }
    }
}

/* ================= 扩展命令表 ================= */

const cache_cmd_def_t cache_cmd_table_ext[] = {
    /* 位操作 */
    {"bitcount", -2, CMD_READONLY, bitcount_cmd},
    {"bitpos", -3, CMD_READONLY, bitpos_cmd},
    {"bitop", -4, CMD_WRITE, bitop_cmd},
    /* HyperLogLog */
    {"pfadd", -2, CMD_WRITE, pfadd_cmd},
    {"pfcount", -2, CMD_READONLY, pfcount_cmd},
    {"pfmerge", -2, CMD_WRITE, pfmerge_cmd},
    /* GEO */
    {"geoadd", -5, CMD_WRITE, geoadd_cmd},
    {"geopos", -3, CMD_READONLY, geopos_cmd},
    {"geodist", -4, CMD_READONLY, geodist_cmd},
    {"geohash", -3, CMD_READONLY, geohash_cmd},
    {"geosearch", -7, CMD_READONLY, geosearch_cmd},
    {"georadius", -6, CMD_WRITE, georadius_cmd},
    {"georadiusbymember", -5, CMD_WRITE, georadiusbymember_cmd},
    /* Stream */
    {"xadd", -5, CMD_WRITE, xadd_cmd},
    {"xlen", 2, CMD_READONLY, xlen_cmd},
    {"xrange", -4, CMD_READONLY, xrange_cmd},
    {"xrevrange", -4, CMD_READONLY, xrevrange_cmd},
    {"xdel", -3, CMD_WRITE, xdel_cmd},
    {"xtrim", -4, CMD_WRITE, xtrim_cmd},
    {"xread", -4, CMD_READONLY, xread_cmd},
    {NULL, 0, 0, NULL},
};