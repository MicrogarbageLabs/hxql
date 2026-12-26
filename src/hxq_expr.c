/*
 * hxq_expr.c - the arithmetic of expressions (Phase 24): + - * / %,
 * negation and the rounding functions, on numbers as CBOR items.
 *
 * Every result is exact, then rounded once: an integer when the exact
 * value is integral and fits int64 or uint64, else the nearest double
 * (ties to even, infinite beyond the largest), written as rows write a
 * number (an integral double in that range as an integer, a double in
 * the shortest width that holds it). So a result depends only on the
 * operands' values, never on their encodings: 1 and 1.0 give one result.
 *
 * A finite number is (-1)^neg * m * 2^e, m below 2^64: an integer is
 * m = its magnitude, e = 0 (-2^64: 2^63 * 2); a double its mantissa and
 * exponent (e >= -1074). A sum is exact in a fixed point total of WORDS
 * words in units of 2^-1074; a product is 128 bits times a power of two;
 * a quotient 126 or 127 bits of it, and whether a remainder was left (the
 * divisor made odd first, so a remainder means a fraction).
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_doc_internal.h"

#ifdef HXQ_ENABLE_DOCS

#include <string.h>

#define WORDS 35 /* 2240 bits: 2^1025 in units of 2^-1074, and a sign */

enum { NUM_FIN, NUM_NAN, NUM_INF };

typedef struct num
{
    int kind, neg;
    uint64_t m;
    long e;
} num;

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

/* The number at p[0..n): 1, or 0 if it is not one. */
static int num_of(const uint8_t *p, size_t n, num *x)
{
    hxq_chead h;
    if (hxq__cbor_head(p, n, &h) != HXQ_OK)
        return 0;
    x->kind = NUM_FIN;
    x->e = 0;
    if (h.major == 0) {
        x->neg = 0;
        x->m = h.arg;
        return 1;
    }
    if (h.major == 1) {
        x->neg = 1;
        if (h.arg == UINT64_MAX) {
            x->m = 1ull << 63;
            x->e = 1;
        } else {
            x->m = h.arg + 1;
        }
        return 1;
    }
    if (h.major == 7 && h.ai >= 25 && h.ai <= 27) {
        uint64_t u = dbits(hxq__cbor_float(&h));
        unsigned ef = (unsigned)(u >> 52) & 0x7FF;
        uint64_t f = u & 0xFFFFFFFFFFFFFull;
        x->neg = (int)(u >> 63);
        if (ef == 0x7FF) {
            x->kind = f ? NUM_NAN : NUM_INF;
            return 1;
        }
        x->m = ef ? f | 1ull << 52 : f;
        x->e = ef ? (long)ef - 1075 : -1074;
        return 1;
    }
    return 0;
}

/* ---- writing a result --------------------------------------------------------------- */

static size_t head(uint8_t *out, uint8_t major, uint64_t arg)
{
    int k = arg < 24 ? 0 : arg <= 0xFF ? 1 : arg <= 0xFFFF ? 2 : arg <= 0xFFFFFFFFu ? 4 : 8, i;
    out[0] = (uint8_t)((major << 5) | (k == 0 ? arg : k == 1 ? 24 : k == 2 ? 25
                                                    : k == 4 ? 26 : 27));
    for (i = 0; i < k; i++)
        out[1 + i] = (uint8_t)(arg >> (8 * (k - 1 - i)));
    return 1 + (size_t)k;
}

/* d as rows write a number: an integer when integral and in
 * [-2^63, 2^64), else a float in its shortest width. */
static size_t put_double(uint8_t *out, double d)
{
    uint64_t u = dbits(d);
    int e = (int)((u >> 52) & 0x7FF) - 1023;
    int integral = e >= 52 || (e < 0 ? (u & 0x7FFFFFFFFFFFFFFFull) == 0
                                     : (u & ((1ull << (52 - e)) - 1)) == 0);
    if (e != 1024 && integral && d >= -9223372036854775808.0 && d < 18446744073709551616.0) {
        if (d < 0)
            return head(out, 1, (uint64_t)(-((int64_t)d + 1)));
        return head(out, 0, (uint64_t)d);
    }
    return hxq__cbor_float_bytes(d, out);
}

static size_t put_nan(uint8_t *out)
{
    return put_double(out, from_bits(0x7FF8000000000000ull));
}

static size_t put_inf(uint8_t *out, int neg)
{
    return put_double(out, from_bits(0x7FF0000000000000ull | (neg ? 1ull << 63 : 0)));
}

/* Bit i of hi:lo (0 beyond). */
static int bit128(uint64_t hi, uint64_t lo, long i)
{
    if (i < 0 || i >= 128)
        return 0;
    return (int)(i < 64 ? (lo >> i) & 1 : (hi >> (i - 64)) & 1);
}

/* Any bit of hi:lo below bit i? */
static int below128(uint64_t hi, uint64_t lo, long i)
{
    if (i <= 0)
        return 0;
    if (i >= 128)
        return hi || lo;
    if (i <= 64)
        return (lo & (i == 64 ? UINT64_MAX : (1ull << i) - 1)) != 0;
    return lo || (hi & ((1ull << (i - 64)) - 1)) != 0;
}

/* hi:lo >> k, the low 64 bits. */
static uint64_t shr128(uint64_t hi, uint64_t lo, long k)
{
    if (k >= 128)
        return 0;
    if (k >= 64)
        return hi >> (k - 64);
    if (k == 0)
        return lo;
    return lo >> k | hi << (64 - k);
}

static long top128(uint64_t hi, uint64_t lo)
{
    long b;
    uint64_t w = hi ? hi : lo;
    for (b = 63; b > 0 && !((w >> b) & 1); b--)
        ;
    return hi ? 64 + b : b;
}

/*
 * The value (-1)^neg * (hi:lo * 2^E + a little less than 2^E when
 * sticky), into out: exact when it is an integer that fits, else the
 * nearest double. With sticky, hi:lo has 55 bits or more.
 */
static size_t put_exact(uint8_t *out, int neg, uint64_t hi, uint64_t lo, long E, int sticky)
{
    long p, lsb, shift;
    uint64_t m;
    int r, rest;
    if (!hi && !lo && !sticky)
        return head(out, 0, 0);
    if (!sticky) { /* an integer that fits? */
        long len = top128(hi, lo) + 1 + E;
        if (len <= 64 && (E >= 0 || !below128(hi, lo, -E))) {
            uint64_t v = E >= 0 ? lo << E : shr128(hi, lo, -E);
            if (!neg)
                return head(out, 0, v);
            if (v <= 1ull << 63)
                return head(out, 1, v - 1);
        }
    }
    p = top128(hi, lo);
    lsb = p + E - 52;
    if (lsb < -1074)
        lsb = -1074;
    shift = lsb - E;
    if (shift <= 0) { /* (no sticky here: hi:lo then has 53 bits or fewer) */
        m = lo << -shift;
    } else {
        m = shr128(hi, lo, shift);
        r = bit128(hi, lo, shift - 1);
        rest = sticky || below128(hi, lo, shift - 1);
        if (r && (rest || (m & 1)))
            m++;
        if (m >> 53) {
            m >>= 1;
            lsb++;
        }
    }
    if (m == 0)
        return head(out, 0, 0);
    if (m >> 52) {
        long be = lsb + 1075;
        if (be >= 2047)
            return put_inf(out, neg);
        return put_double(out, from_bits((neg ? 1ull << 63 : 0) | (uint64_t)be << 52 |
                                         (m & 0xFFFFFFFFFFFFFull)));
    }
    return put_double(out, from_bits((neg ? 1ull << 63 : 0) | m)); /* subnormal */
}

static size_t put_num(uint8_t *out, const num *x)
{
    if (x->kind == NUM_NAN)
        return put_nan(out);
    if (x->kind == NUM_INF)
        return put_inf(out, x->neg);
    return put_exact(out, x->neg, 0, x->m, x->e, 0);
}

/* ---- the operations ---------------------------------------------------------------- */

/* t += or -= m * 2^shift (t two's complement, WORDS words). */
static void wide_add(uint64_t *t, uint64_t m, long shift, int neg)
{
    size_t w = (size_t)(shift / 64), k;
    unsigned b = (unsigned)(shift % 64);
    uint64_t part[2], carry = 0;
    part[0] = m << b;
    part[1] = b ? m >> (64 - b) : 0;
    for (k = w; k < WORDS; k++) {
        uint64_t a = k - w < 2 ? part[k - w] : 0, s, c1, c2;
        if (!neg) {
            s = t[k] + a;
            c1 = s < a;
            c2 = s + carry < s;
            t[k] = s + carry;
        } else {
            s = t[k] - a;
            c1 = t[k] < a;
            c2 = s < carry;
            t[k] = s - carry;
        }
        carry = c1 | c2;
        if (k - w >= 1 && !carry)
            break;
    }
}

static size_t add(uint8_t *out, const num *a, const num *b)
{
    uint64_t t[WORDS];
    int neg;
    long p, k;
    memset(t, 0, sizeof t);
    if (a->m)
        wide_add(t, a->m, a->e + 1074, a->neg);
    if (b->m)
        wide_add(t, b->m, b->e + 1074, b->neg);
    neg = (int)(t[WORDS - 1] >> 63);
    if (neg) {
        uint64_t carry = 1;
        for (k = 0; k < WORDS; k++) {
            uint64_t v = ~t[k] + carry;
            carry = carry && v == 0;
            t[k] = v;
        }
    }
    for (p = WORDS * 64 - 1; p >= 0 && !((t[p / 64] >> (p % 64)) & 1); p--)
        ;
    if (p < 0)
        return head(out, 0, 0);
    if (p < 128)
        return put_exact(out, neg, t[1], t[0], -1074, 0);
    {
        long lo = p - 127; /* the top 128 bits, the rest sticky */
        uint64_t h = 0, l = 0;
        int sticky = 0;
        for (k = p; k >= lo; k--) {
            h = h << 1 | l >> 63;
            l = l << 1 | ((t[k / 64] >> (k % 64)) & 1);
        }
        for (k = 0; k < lo / 64 && !sticky; k++)
            sticky = t[k] != 0;
        if (!sticky && lo % 64)
            sticky = (t[lo / 64] & ((1ull << (lo % 64)) - 1)) != 0;
        return put_exact(out, neg, h, l, lo - 1074, sticky);
    }
}

static void mul64(uint64_t a, uint64_t b, uint64_t *hi, uint64_t *lo)
{
    uint64_t a0 = a & 0xFFFFFFFFu, a1 = a >> 32, b0 = b & 0xFFFFFFFFu, b1 = b >> 32;
    uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + (p01 & 0xFFFFFFFFu) + (p10 & 0xFFFFFFFFu);
    *lo = (mid << 32) | (p00 & 0xFFFFFFFFu);
    *hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
}

static size_t mul(uint8_t *out, const num *a, const num *b)
{
    uint64_t hi, lo;
    mul64(a->m, b->m, &hi, &lo);
    return put_exact(out, a->neg != b->neg, hi, lo, a->e + b->e, 0);
}

static long bitlen(uint64_t v)
{
    long n = 0;
    while (v) {
        n++;
        v >>= 1;
    }
    return n;
}

/* a / b, b not zero: 126 or 127 bits of the quotient, and the remainder. */
static size_t divide(uint8_t *out, const num *a, const num *b)
{
    uint64_t d = b->m, nw[3], q[3], rem = 0;
    long e2 = b->e, s, i, top;
    if (a->m == 0)
        return head(out, 0, 0);
    while (!(d & 1)) { /* odd: a remainder then means a fraction */
        d >>= 1;
        e2++;
    }
    s = 126 - bitlen(a->m) + bitlen(d);
    memset(nw, 0, sizeof nw);
    memset(q, 0, sizeof q);
    nw[s / 64] = a->m << (s % 64);
    if (s % 64 && s / 64 + 1 < 3)
        nw[s / 64 + 1] = a->m >> (64 - s % 64);
    top = bitlen(a->m) + s - 1;
    for (i = top; i >= 0; i--) {
        uint64_t carry = rem >> 63;
        rem = rem << 1 | ((nw[i / 64] >> (i % 64)) & 1);
        if (carry || rem >= d) {
            rem -= d;
            q[i / 64] |= 1ull << (i % 64);
        }
    }
    return put_exact(out, a->neg != b->neg, q[1], q[0], a->e - e2 - s, rem != 0);
}

/* a % b, b not zero: exact, with a's sign. */
static size_t modulo(uint8_t *out, const num *a, const num *b)
{
    uint64_t r;
    long e;
    if (a->m == 0)
        return head(out, 0, 0);
    if (a->e >= b->e) {
        long k;
        r = a->m % b->m;
        for (k = 0; k < a->e - b->e; k++) /* r = r * 2 mod b */
            r = r >= b->m - r ? r - (b->m - r) : 2 * r;
        e = b->e;
    } else {
        long dd = a->e < b->e - 64 ? 64 : b->e - a->e;
        e = a->e;
        r = a->m;
        if (dd < 64 && (b->m >> (64 - dd)) == 0 && (b->m << dd) <= a->m)
            r = a->m % (b->m << dd);
    }
    return put_exact(out, a->neg, 0, r, e, 0);
}

int hxq__num_arith(int op, const uint8_t *pa, size_t na, const uint8_t *pb, size_t nb,
                   uint8_t *out, size_t *on)
{
    num a, b;
    if (!num_of(pa, na, &a) || !num_of(pb, nb, &b))
        return 1;
    if ((op == HXQ_DIV || op == HXQ_MOD) && b.kind == NUM_FIN && b.m == 0)
        return 1; /* no number is the answer */
    if (a.kind == NUM_NAN || b.kind == NUM_NAN) {
        *on = put_nan(out);
        return 0;
    }
    if (op == HXQ_SUB) {
        b.neg = !b.neg;
        op = HXQ_ADD;
    }
    switch (op) {
    case HXQ_ADD:
        if (a.kind == NUM_INF && b.kind == NUM_INF && a.neg != b.neg)
            *on = put_nan(out);
        else if (a.kind == NUM_INF || b.kind == NUM_INF)
            *on = put_inf(out, a.kind == NUM_INF ? a.neg : b.neg);
        else
            *on = add(out, &a, &b);
        return 0;
    case HXQ_MUL:
        if (a.kind == NUM_INF || b.kind == NUM_INF) {
            if ((a.kind == NUM_FIN && a.m == 0) || (b.kind == NUM_FIN && b.m == 0))
                *on = put_nan(out);
            else
                *on = put_inf(out, a.neg != b.neg);
        } else {
            *on = mul(out, &a, &b);
        }
        return 0;
    case HXQ_DIV:
        if (a.kind == NUM_INF && b.kind == NUM_INF)
            *on = put_nan(out);
        else if (a.kind == NUM_INF)
            *on = put_inf(out, a.neg != b.neg);
        else if (b.kind == NUM_INF)
            *on = head(out, 0, 0);
        else
            *on = divide(out, &a, &b);
        return 0;
    default: /* HXQ_MOD */
        if (a.kind == NUM_INF)
            *on = put_nan(out);
        else if (b.kind == NUM_INF)
            *on = put_num(out, &a);
        else
            *on = modulo(out, &a, &b);
        return 0;
    }
}

int hxq__num_neg(const uint8_t *p, size_t n, uint8_t *out, size_t *on)
{
    num a;
    if (!num_of(p, n, &a))
        return 1;
    a.neg = !a.neg;
    *on = put_num(out, &a);
    return 0;
}

int hxq__num_round(int fn, const uint8_t *p, size_t n, uint8_t *out, size_t *on)
{
    num a;
    uint64_t ip;
    long k;
    int frac, half, up = 0;
    if (!num_of(p, n, &a))
        return 1;
    if (fn == HXQ_FN_ABS)
        a.neg = 0;
    if (a.kind != NUM_FIN || fn == HXQ_FN_ABS || a.e >= 0) {
        *on = put_num(out, &a);
        return 0;
    }
    k = -a.e;
    ip = k >= 64 ? 0 : a.m >> k;
    frac = below128(0, a.m, k);
    half = bit128(0, a.m, k - 1);
    switch (fn) {
    case HXQ_FN_FLOOR: up = a.neg && frac; break;
    case HXQ_FN_CEIL:  up = !a.neg && frac; break;
    case HXQ_FN_ROUND: up = half; break;
    default:           break; /* HXQ_FN_TRUNC */
    }
    *on = put_exact(out, a.neg, 0, ip + (uint64_t)up, 0, 0);
    return 0;
}

#else
typedef int hxq__expr_not_built; /* ISO C wants something in a file */
#endif /* HXQ_ENABLE_DOCS */
