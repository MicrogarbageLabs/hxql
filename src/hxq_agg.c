/*
 * hxq_agg.c - the arithmetic of aggregates (Phase 20): exact sums and
 * means, and the canonical form of a value (one encoding for each class
 * of equal values), for groups and the values rows show.
 *
 * A sum is exact whatever the order it is given its numbers in: integers
 * go into a 192-bit two's complement total, finite doubles into a fixed
 * point one of HXQ_XSUM_WORDS 64-bit words in units of 2^-1074 (the
 * smallest subnormal), wide enough for 2^64 of the largest double; the
 * result is rounded once, to nearest, ties to even. The wide total is
 * made only when the first double comes.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_doc_internal.h"

#ifdef HXQ_ENABLE_DOCS

#include <string.h>

#define W HXQ_XSUM_WORDS
#define INT_SHIFT 1074 /* an integer's units in the wide total */

static uint64_t dbits(double d)
{
    uint64_t u;
    memcpy(&u, &d, sizeof u);
    return u;
}

static double from_bits(uint64_t u)
{
    double d;
    memcpy(&d, &u, sizeof d);
    return d;
}

void hxq__xsum_init(hxq_xsum *x)
{
    memset(x, 0, sizeof *x);
}

void hxq__xsum_free(hxq_mem *mem, hxq_xsum *x)
{
    if (x->big)
        hxq__free(mem, x->big, W * sizeof *x->big);
    x->big = NULL;
}

/* ---- wide two's complement numbers: n words, little-endian -------------------------- */

/* t += mag << shift (or -= when neg), every word up to n. */
static void wide_add(uint64_t *t, size_t n, uint64_t mag, unsigned shift, int neg)
{
    size_t w = shift / 64, k;
    unsigned b = shift % 64;
    uint64_t part[2], carry = 0;
    part[0] = mag << b;
    part[1] = b ? mag >> (64 - b) : 0;
    if (!neg) {
        for (k = w; k < n; k++) {
            uint64_t a = k - w < 2 ? part[k - w] : 0, s = t[k] + a, c1 = s < a;
            uint64_t s2 = s + carry, c2 = s2 < carry;
            t[k] = s2;
            carry = c1 | c2;
            if (k - w >= 1 && !carry)
                break;
        }
    } else {
        for (k = w; k < n; k++) {
            uint64_t a = k - w < 2 ? part[k - w] : 0, s = t[k] - a, b1 = t[k] < a;
            uint64_t s2 = s - carry, b2 = s < carry;
            t[k] = s2;
            carry = b1 | b2;
            if (k - w >= 1 && !carry)
                break;
        }
    }
}

static int wide_neg(const uint64_t *t, size_t n)
{
    return (int)(t[n - 1] >> 63);
}

/* t = -t */
static void wide_negate(uint64_t *t, size_t n)
{
    size_t k;
    uint64_t carry = 1;
    for (k = 0; k < n; k++) {
        uint64_t v = ~t[k] + carry;
        carry = carry && v == 0;
        t[k] = v;
    }
}

/* The highest set bit of t (non-negative), or -1. */
static long top_bit(const uint64_t *t, size_t n)
{
    size_t k = n;
    while (k-- > 0)
        if (t[k]) {
            long b = 63;
            while (!((t[k] >> b) & 1))
                b--;
            return (long)k * 64 + b;
        }
    return -1;
}

static int bit_at(const uint64_t *t, long i)
{
    return i < 0 ? 0 : (int)((t[i / 64] >> (i % 64)) & 1);
}

/* Any bit set below bit i? */
static int any_below(const uint64_t *t, long i)
{
    long w = i / 64, k;
    if (i <= 0)
        return 0;
    for (k = 0; k < w; k++)
        if (t[k])
            return 1;
    return i % 64 && (t[w] & ((1ull << (i % 64)) - 1)) != 0;
}

/*
 * mag (non-negative, units of 2^-1074) and frac, the part of a unit below
 * it (0: none, 1: under a half, 2: a half, 3: over), as the nearest
 * double, ties to even; neg gives it a sign.
 */
static double round_wide(const uint64_t *mag, size_t n, int frac, int neg)
{
    long p = top_bit(mag, n);
    uint64_t m, bits;
    if (p < 53) {
        m = p < 0 ? 0 : mag[0];
        if (frac == 3 || (frac == 2 && (m & 1)))
            m++; /* (2^53: the right bits still, as it reads) */
        bits = m;
    } else {
        long lo = p - 52, e;
        int r = bit_at(mag, lo - 1), sticky = frac != 0 || any_below(mag, lo - 1);
        long k;
        m = 0;
        for (k = p; k >= lo; k--)
            m = m << 1 | (uint64_t)bit_at(mag, k);
        if (r && (sticky || (m & 1)))
            m++;
        if (m >> 53) {
            m >>= 1;
            p++;
        }
        e = p - 51; /* the exponent field */
        if (e >= 2047)
            bits = 0x7FF0000000000000ull;
        else
            bits = ((uint64_t)e << 52) | (m & 0xFFFFFFFFFFFFFull);
    }
    return from_bits(bits | (neg && bits ? 1ull << 63 : 0));
}

/* ---- adding ------------------------------------------------------------------------------ */

hxq_status hxq__xsum_add(hxq_mem *mem, hxq_xsum *x, const uint8_t *item, size_t n)
{
    hxq_chead h;
    double d;
    uint64_t u, mant;
    unsigned e;
    if (hxq__cbor_head(item, n, &h) != HXQ_OK)
        return HXQ_E_INVALID;
    if (h.major == 0 || h.major == 1) {
        wide_add(x->i, 3, h.major == 0 ? h.arg : h.arg + 1, 0, h.major == 1);
        x->n++;
        return HXQ_OK;
    }
    if (h.major != 7 || h.ai < 25 || h.ai > 27)
        return HXQ_NOT_FOUND; /* not a number */
    d = hxq__cbor_float(&h);
    u = dbits(d);
    e = (unsigned)(u >> 52) & 0x7FF;
    if (e == 0x7FF) {
        if (u & 0xFFFFFFFFFFFFFull)
            x->nan = 1;
        else if (u >> 63)
            x->ninf = 1;
        else
            x->pinf = 1;
        x->flt = 1;
        x->n++;
        return HXQ_OK;
    }
    mant = u & 0xFFFFFFFFFFFFFull;
    if (e)
        mant |= 1ull << 52;
    if (mant && !x->big) {
        x->big = (uint64_t *)hxq__alloc(mem, W * sizeof *x->big);
        if (!x->big)
            return HXQ_E_NOMEM;
        memset(x->big, 0, W * sizeof *x->big);
    }
    if (mant)
        wide_add(x->big, W, mant, e ? e - 1 : 0, (int)(u >> 63));
    x->flt = 1;
    x->n++;
    return HXQ_OK;
}

/* The exact total, integers and doubles, into t (W words). */
static void total(const hxq_xsum *x, uint64_t *t)
{
    uint64_t m[3];
    int neg = wide_neg(x->i, 3), k;
    if (x->big)
        memcpy(t, x->big, W * sizeof *t);
    else
        memset(t, 0, W * sizeof *t);
    memcpy(m, x->i, sizeof m);
    if (neg)
        wide_negate(m, 3);
    for (k = 0; k < 3; k++)
        if (m[k])
            wide_add(t, W, m[k], INT_SHIFT + 64u * (unsigned)k, neg);
}

int hxq__xsum_result(const hxq_xsum *x, int64_t *si, uint64_t *ui, double *d)
{
    uint64_t t[W];
    int neg;
    if (x->nan || (x->pinf && x->ninf)) {
        *d = from_bits(0x7FF8000000000000ull);
        return 2;
    }
    if (x->pinf || x->ninf) {
        *d = from_bits(0x7FF0000000000000ull | (x->ninf ? 1ull << 63 : 0));
        return 2;
    }
    if (!x->flt) {
        int64_t lo = (int64_t)x->i[0];
        uint64_t ext = lo < 0 ? UINT64_MAX : 0;
        if (x->i[1] == ext && x->i[2] == ext) {
            *si = lo;
            return 0;
        }
        if (x->i[1] == 0 && x->i[2] == 0) {
            *ui = x->i[0];
            return 1;
        }
    }
    total(x, t);
    neg = wide_neg(t, W);
    if (neg)
        wide_negate(t, W);
    /* integral, and it fits: an integer, however its numbers were written */
    if (!any_below(t, INT_SHIFT) && top_bit(t, W) < INT_SHIFT + 64) {
        uint64_t u = t[INT_SHIFT / 64] >> (INT_SHIFT % 64) |
                     t[INT_SHIFT / 64 + 1] << (64 - INT_SHIFT % 64);
        if (neg && u <= 1ull << 63) {
            *si = -(int64_t)(u - 1) - 1; /* (u > 0) */
            return 0;
        }
        if (!neg && u <= INT64_MAX) {
            *si = (int64_t)u;
            return 0;
        }
        if (!neg) {
            *ui = u;
            return 1;
        }
    }
    *d = round_wide(t, W, 0, neg);
    return 2;
}

double hxq__xsum_mean(const hxq_xsum *x)
{
    uint64_t t[W], rem = 0;
    int neg, frac;
    long b;
    if (x->nan || (x->pinf && x->ninf))
        return from_bits(0x7FF8000000000000ull);
    if (x->pinf || x->ninf)
        return from_bits(0x7FF0000000000000ull | (x->ninf ? 1ull << 63 : 0));
    total(x, t);
    neg = wide_neg(t, W);
    if (neg)
        wide_negate(t, W);
    /* t / n, a bit at a time (once a group: no hurry) */
    for (b = top_bit(t, W); b >= 0; b--) {
        uint64_t carry = rem >> 63, bit = (t[b / 64] >> (b % 64)) & 1;
        rem = rem << 1 | bit;
        t[b / 64] &= ~(1ull << (b % 64));
        if (carry || rem >= x->n) {
            rem -= x->n;
            t[b / 64] |= 1ull << (b % 64);
        }
    }
    if (rem == 0)
        frac = 0;
    else if (rem >> 63)
        frac = 3; /* twice it passes 2^64 > n */
    else
        frac = 2 * rem < x->n ? 1 : 2 * rem == x->n ? 2 : 3;
    return round_wide(t, W, frac, neg);
}

/* ---- canonical values ------------------------------------------------------------------- */

static void put_double(hxq_buf *b, double d)
{
    uint64_t u = dbits(d);
    uint8_t f[9];
    int i;
    f[0] = 0xFB;
    for (i = 0; i < 8; i++)
        f[1 + i] = (uint8_t)(u >> (8 * (7 - i)));
    hxq__buf_put(b, f, 9);
}

/* A number as hxql writes one: an integer when the value is integral and
 * fits int64 or uint64, else a double (every NaN the same). */
void hxq__put_number(hxq_buf *b, double d)
{
    uint64_t u = dbits(d);
    int e = (int)((u >> 52) & 0x7FF) - 1023;
    int integral = e >= 52 || (e < 0 ? (u & 0x7FFFFFFFFFFFFFFFull) == 0
                                     : (u & ((1ull << (52 - e)) - 1)) == 0);
    if (e == 1024) {
        put_double(b, (u & 0xFFFFFFFFFFFFFull) ? from_bits(0x7FF8000000000000ull) : d);
        return;
    }
    if (integral && d >= -9223372036854775808.0 && d < 18446744073709551616.0) {
        if (d < 0) {
            int64_t i = (int64_t)d;
            hxq__cbor_put_head(b, 1, (uint64_t)(-(i + 1)));
        } else {
            hxq__cbor_put_head(b, 0, (uint64_t)d);
        }
        return;
    }
    put_double(b, d);
}

/* item[0..n) with every number as hxq__put_number writes it, into b
 * (not yet in the shortest widths). */
static hxq_status rewrite(const uint8_t *item, size_t n, hxq_buf *b, size_t *used,
                          uint32_t depth)
{
    hxq_chead h;
    size_t at, k, size;
    hxq_status s;
    if (depth > 2 * HXQ_DOC_MAX_DEPTH || hxq__cbor_head(item, n, &h) != HXQ_OK)
        return HXQ_E_INVALID;
    at = h.len;
    switch (h.major) {
    case 4:
    case 5:
        hxq__cbor_put_head(b, h.major, h.arg);
        for (k = 0; k < (h.major == 5 ? 2 * h.arg : h.arg); k++) {
            s = rewrite(item + at, n - at, b, &size, depth + 1);
            if (s != HXQ_OK)
                return s;
            at += size;
        }
        break;
    case 7:
        if (h.ai >= 25 && h.ai <= 27)
            hxq__put_number(b, hxq__cbor_float(&h));
        else
            hxq__buf_byte(b, item[0]);
        break;
    default:
        s = hxq__cbor_size(item, n, 2 * HXQ_DOC_MAX_DEPTH, &size);
        if (s != HXQ_OK)
            return s;
        hxq__buf_put(b, item, size);
        at = size;
        break;
    }
    *used = at;
    return b->nomem ? HXQ_E_NOMEM : HXQ_OK;
}

hxq_status hxq__cbor_canon_value(hxq_mem *mem, const uint8_t *item, size_t n, hxq_buf *out)
{
    hxq_buf t;
    size_t used = 0;
    hxq_status s;
    hxq__buf_init(&t, mem);
    s = rewrite(item, n, &t, &used, 0);
    if (s == HXQ_OK)
        s = hxq__cbor_canon(mem, t.p, t.n, 2 * HXQ_DOC_MAX_DEPTH, out, NULL);
    hxq__buf_free(&t);
    return s == HXQ_E_INVALID ? HXQ_E_CORRUPT : s;
}

#else
typedef int hxq__agg_not_built; /* ISO C wants something in a file */
#endif /* HXQ_ENABLE_DOCS */
