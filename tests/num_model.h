/*
 * num_model.h - an exact model of the arithmetic of expressions
 * (docs/QUERY.md, "Expressions"), for the tests: numbers as fractions of
 * big integers, each operation exact, then rounded once by search (the
 * nearest double found by bisecting the doubles' bit patterns, compared
 * exactly), so it shares nothing with src/hxq_expr.c. tests/expr.c checks
 * the library against it, tests/query_model.h computes its expressions
 * with it. Header-only: static functions, one copy per suite.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQ_TEST_NUM_MODEL_H
#define HXQ_TEST_NUM_MODEL_H

#include <math.h>
#include <stdint.h>
#include <string.h>

/* ---- big non-negative integers: BW 32-bit words, little-endian ------------------------ */

#define BW 160 /* 5120 bits: q * y in a remainder is the largest */

typedef struct big
{
    uint32_t w[BW];
} big;

static void big_zero(big *a)
{
    memset(a, 0, sizeof *a);
}

static void big_u64(big *a, uint64_t v)
{
    big_zero(a);
    a->w[0] = (uint32_t)v;
    a->w[1] = (uint32_t)(v >> 32);
}

static int big_is0(const big *a)
{
    int k;
    for (k = 0; k < BW; k++)
        if (a->w[k])
            return 0;
    return 1;
}

static int big_bits(const big *a)
{
    int k, b;
    for (k = BW - 1; k >= 0; k--)
        if (a->w[k]) {
            for (b = 31; !((a->w[k] >> b) & 1); b--)
                ;
            return k * 32 + b + 1;
        }
    return 0;
}

static int big_cmp(const big *a, const big *b)
{
    int k;
    for (k = BW - 1; k >= 0; k--)
        if (a->w[k] != b->w[k])
            return a->w[k] < b->w[k] ? -1 : 1;
    return 0;
}

static void big_add(big *r, const big *a, const big *b)
{
    uint64_t c = 0;
    int k;
    for (k = 0; k < BW; k++) {
        c += (uint64_t)a->w[k] + b->w[k];
        r->w[k] = (uint32_t)c;
        c >>= 32;
    }
}

static void big_sub(big *r, const big *a, const big *b) /* a >= b */
{
    int64_t c = 0;
    int k;
    for (k = 0; k < BW; k++) {
        c += (int64_t)a->w[k] - b->w[k];
        r->w[k] = (uint32_t)c;
        c = c < 0 ? -1 : 0;
    }
}

static void big_mul(big *r, const big *a, const big *b)
{
    static big t;
    int i, j, na = (big_bits(a) + 31) / 32, nb = (big_bits(b) + 31) / 32;
    big_zero(&t);
    for (i = 0; i < na; i++) {
        uint64_t c = 0;
        for (j = 0; j < nb && i + j < BW; j++) {
            c += (uint64_t)a->w[i] * b->w[j] + t.w[i + j];
            t.w[i + j] = (uint32_t)c;
            c >>= 32;
        }
        if (i + j < BW)
            t.w[i + j] = (uint32_t)c;
    }
    *r = t;
}

static void big_shl(big *r, const big *a, int s)
{
    static big t;
    int k, w = s / 32, b = s % 32;
    big_zero(&t);
    for (k = BW - 1; k >= w; k--) {
        uint32_t v = a->w[k - w] << b;
        if (b && k - w - 1 >= 0)
            v |= a->w[k - w - 1] >> (32 - b);
        t.w[k] = v;
    }
    *r = t;
}

static void big_shr1(big *a)
{
    int k;
    for (k = 0; k < BW; k++)
        a->w[k] = a->w[k] >> 1 | (k + 1 < BW ? a->w[k + 1] << 31 : 0);
}

/* q = a / b, r = a % b (b not zero). */
static void big_divmod(const big *a, const big *b, big *q, big *r)
{
    static big d;
    int s = big_bits(a) - big_bits(b), i;
    big_zero(q);
    *r = *a;
    if (s < 0)
        return;
    big_shl(&d, b, s);
    for (i = s; i >= 0; i--) {
        if (big_cmp(r, &d) >= 0) {
            big_sub(r, r, &d);
            q->w[i / 32] |= 1u << (i % 32);
        }
        big_shr1(&d);
    }
}

/* ---- exact numbers -------------------------------------------------------------------- */

enum { NM_FIN, NM_NAN, NM_INF };

/* (-1)^neg * n / d, or NaN, or an infinity. */
typedef struct exn
{
    int kind, neg;
    big n, d;
} exn;

/* A result as the library writes one: 'i' int64, 'u' uint64 (above
 * int64), 'f' a double; 'x' missing. */
typedef struct exr
{
    char t;
    int64_t i;
    uint64_t u;
    double f;
} exr;

/* m * 2^e, e may be negative. */
static void nm_dyadic(exn *x, int neg, uint64_t m, int e)
{
    x->kind = NM_FIN;
    x->neg = neg && m;
    big_u64(&x->n, m);
    big_u64(&x->d, 1);
    if (e >= 0)
        big_shl(&x->n, &x->n, e);
    else
        big_shl(&x->d, &x->d, -e);
}

static void nm_double(exn *x, double f)
{
    int e;
    double fr;
    if (f != f) {
        x->kind = NM_NAN;
        return;
    }
    if (f == INFINITY || f == -INFINITY) {
        x->kind = NM_INF;
        x->neg = f < 0;
        return;
    }
    fr = frexp(fabs(f), &e); /* |f| = fr * 2^e, fr in [0.5, 1) or 0 */
    nm_dyadic(x, f < 0, (uint64_t)ldexp(fr, 53), e - 53);
}

static void nm_of(exn *x, const exr *v)
{
    if (v->t == 'i')
        nm_dyadic(x, v->i < 0, v->i < 0 ? (uint64_t)(-(v->i + 1)) + 1 : (uint64_t)v->i, 0);
    else if (v->t == 'u')
        nm_dyadic(x, 0, v->u, 0);
    else
        nm_double(x, v->f);
}

#ifdef HXQ_NUM_MODEL_FULL
/* -2^64 (CBOR's least integer), which neither int64 nor uint64 holds. */
static void nm_minus_2_64(exn *x)
{
    nm_dyadic(x, 1, 1, 64);
}

#endif

static int nm_is0(const exn *x)
{
    return x->kind == NM_FIN && big_is0(&x->n);
}

/* Compare |a| = an/ad with m * 2^e (m >= 0). */
static int frac_vs_dyadic(const big *an, const big *ad, uint64_t m, int e)
{
    static big l, r, t;
    big_u64(&t, m);
    if (e >= 0) {
        big_shl(&t, &t, e);
        big_mul(&r, &t, ad);
        return big_cmp(an, &r);
    }
    big_shl(&l, an, -e);
    big_mul(&r, &t, ad);
    return big_cmp(&l, &r);
}

/* A positive double's value as m * 2^e, from its bits (below infinity). */
static void bits_dyadic(uint64_t b, uint64_t *m, int *e)
{
    int ef = (int)(b >> 52);
    *m = b & 0xFFFFFFFFFFFFFull;
    if (ef) {
        *m |= 1ull << 52;
        *e = ef - 1075;
    } else {
        *e = -1074;
    }
}

static double from_bits_m(uint64_t b)
{
    double d;
    memcpy(&d, &b, 8);
    return d;
}

/* The top bits of a (63 at most) as a double, and by how much a is
 * shifted for them. */
static double top_bits(const big *a, int *shift)
{
    static big t;
    int n = big_bits(a);
    *shift = n > 63 ? n - 63 : 0;
    t = *a;
    while (n > 63) { /* (a word at a time, then bits) */
        int s = n - 63 >= 32 ? 32 : n - 63, k;
        for (k = 0; k < BW; k++)
            t.w[k] = s == 32 ? (k + 1 < BW ? t.w[k + 1] : 0)
                             : t.w[k] >> s | (k + 1 < BW ? t.w[k + 1] << (32 - s) : 0);
        n -= s;
    }
    return (double)((uint64_t)t.w[0] | (uint64_t)t.w[1] << 32);
}

/* The nearest double to |x| (finite, not zero), ties to even; infinity
 * when it is past the largest by half its unit or more. */
static double nearest(const exn *x)
{
    uint64_t lo = 0, hi = 0x7FF0000000000000ull, m;
    int e, c;
    {
        /* a guess near |x| narrows the search: within a few doubles of it,
         * if it holds |x| there (else every double is searched) */
        int sn, sd;
        double g = top_bits(&x->n, &sn) / top_bits(&x->d, &sd);
        uint64_t gb, l, h;
        int ok = 1;
        g = ldexp(g, sn - sd);
        memcpy(&gb, &g, 8);
        if (gb > 0x7FF0000000000000ull)
            gb = 0x7FF0000000000000ull;
        l = gb > 8 ? gb - 8 : 0;
        h = gb + 8 < 0x7FF0000000000000ull ? gb + 8 : 0x7FF0000000000000ull;
        if (l) {
            bits_dyadic(l, &m, &e);
            ok = frac_vs_dyadic(&x->n, &x->d, m, e) >= 0;
        }
        if (ok && h < 0x7FF0000000000000ull) {
            bits_dyadic(h, &m, &e);
            ok = frac_vs_dyadic(&x->n, &x->d, m, e) < 0;
        }
        if (ok) {
            lo = l;
            hi = h;
        }
    }
    /* lo: the largest double <= |x| (0 if none); hi: the next */
    while (hi - lo > 1) {
        uint64_t mid = lo + (hi - lo) / 2;
        bits_dyadic(mid, &m, &e);
        if (frac_vs_dyadic(&x->n, &x->d, m, e) >= 0)
            lo = mid;
        else
            hi = mid;
    }
    bits_dyadic(lo, &m, &e);
    if (frac_vs_dyadic(&x->n, &x->d, m, e) == 0)
        return from_bits_m(lo);
    {
        /* compare 2|x| with lo + hi: both of the form m * 2^e, hi of lo's
         * exponent or one more (2^1024 for infinity) */
        uint64_t mh;
        int eh;
        static big s, t, two_n;
        if (hi == 0x7FF0000000000000ull) {
            mh = 1;
            eh = 1024;
        } else {
            bits_dyadic(hi, &mh, &eh);
        }
        /* lo + hi = (m * 2^(e - eh) + mh) * 2^eh with e <= eh */
        big_u64(&s, m);
        big_u64(&t, mh);
        big_shl(&t, &t, eh - e);
        big_add(&s, &s, &t); /* (lo + hi) / 2^e */
        big_shl(&two_n, &x->n, 1);
        /* 2|x| vs (lo + hi): 2n / d vs s * 2^e */
        if (e >= 0) {
            big_shl(&s, &s, e);
            big_mul(&t, &s, &x->d);
            c = big_cmp(&two_n, &t);
        } else {
            big_shl(&two_n, &two_n, -e);
            big_mul(&t, &s, &x->d);
            c = big_cmp(&two_n, &t);
        }
        if (c < 0 || (c == 0 && !(lo & 1)))
            return from_bits_m(lo);
        return from_bits_m(hi);
    }
}

/* x as the library writes a result. */
static exr nm_canon(const exn *x)
{
    exr r;
    static big q, rem;
    double d;
    memset(&r, 0, sizeof r);
    if (x->kind == NM_NAN) {
        r.t = 'f';
        r.f = NAN;
        return r;
    }
    if (x->kind == NM_INF) {
        r.t = 'f';
        r.f = x->neg ? -INFINITY : INFINITY;
        return r;
    }
    if (big_is0(&x->n)) {
        r.t = 'i';
        return r;
    }
    if (big_bits(&x->n) - big_bits(&x->d) <= 65) /* (else no integer that fits) */
        big_divmod(&x->n, &x->d, &q, &rem);
    else
        big_u64(&rem, 1);
    if (big_is0(&rem) && big_bits(&q) <= 64) {
        uint64_t v = (uint64_t)q.w[0] | (uint64_t)q.w[1] << 32;
        if (!x->neg && v <= (uint64_t)INT64_MAX) {
            r.t = 'i';
            r.i = (int64_t)v;
            return r;
        }
        if (!x->neg) {
            r.t = 'u';
            r.u = v;
            return r;
        }
        if (v <= 1ull << 63) {
            r.t = 'i';
            r.i = v == 1ull << 63 ? INT64_MIN : -(int64_t)v;
            return r;
        }
    }
    d = nearest(x);
    if (x->neg)
        d = -d;
    r.t = 'f';
    r.f = d;
    /* an integral double in [-2^63, 2^64) is written as an integer */
    if (d == floor(d) && d >= -9223372036854775808.0 && d < 18446744073709551616.0) {
        if (d >= 9223372036854775808.0) {
            r.t = 'u';
            r.u = (uint64_t)d;
        } else {
            r.t = 'i';
            r.i = (int64_t)d;
        }
    }
    return r;
}

/* a + b, both finite */
static void nm_addf(exn *r, const exn *a, const exn *b)
{
    static big x, y, dd;
    big_mul(&x, &a->n, &b->d);
    big_mul(&y, &b->n, &a->d);
    big_mul(&dd, &a->d, &b->d);
    r->kind = NM_FIN;
    if (a->neg == b->neg) {
        big_add(&r->n, &x, &y);
        r->neg = a->neg;
    } else if (big_cmp(&x, &y) >= 0) {
        big_sub(&r->n, &x, &y);
        r->neg = a->neg;
    } else {
        big_sub(&r->n, &y, &x);
        r->neg = b->neg;
    }
    r->d = dd;
    if (big_is0(&r->n))
        r->neg = 0;
}

enum { NMOP_ADD, NMOP_SUB, NMOP_MUL, NMOP_DIV, NMOP_MOD };

static exr nv_missing(void)
{
    exr r;
    memset(&r, 0, sizeof r);
    r.t = 'x';
    return r;
}

/* a op b, as docs/QUERY.md says: exact, rounded once. */
static exr nm_op(int op, const exn *a0, const exn *b0)
{
    static exn a, b, r;
    static big t, q, rem;
    a = *a0;
    b = *b0;
    if ((op == NMOP_DIV || op == NMOP_MOD) && nm_is0(&b))
        return nv_missing();
    if (a.kind == NM_NAN || b.kind == NM_NAN) {
        r.kind = NM_NAN;
        return nm_canon(&r);
    }
    if (op == NMOP_SUB) {
        b.neg = !b.neg;
        op = NMOP_ADD;
    }
    r.kind = NM_FIN;
    switch (op) {
    case NMOP_ADD:
        if (a.kind == NM_INF && b.kind == NM_INF) {
            r.kind = a.neg == b.neg ? NM_INF : NM_NAN;
            r.neg = a.neg;
        } else if (a.kind == NM_INF || b.kind == NM_INF) {
            r.kind = NM_INF;
            r.neg = a.kind == NM_INF ? a.neg : b.neg;
        } else {
            nm_addf(&r, &a, &b);
        }
        break;
    case NMOP_MUL:
        if (a.kind == NM_INF || b.kind == NM_INF) {
            r.kind = nm_is0(&a) || nm_is0(&b) ? NM_NAN : NM_INF;
            r.neg = a.neg != b.neg;
        } else {
            big_mul(&r.n, &a.n, &b.n);
            big_mul(&r.d, &a.d, &b.d);
            r.neg = a.neg != b.neg && !big_is0(&r.n);
        }
        break;
    case NMOP_DIV:
        if (a.kind == NM_INF && b.kind == NM_INF) {
            r.kind = NM_NAN;
        } else if (a.kind == NM_INF) {
            r.kind = NM_INF;
            r.neg = a.neg != b.neg;
        } else if (b.kind == NM_INF) {
            nm_dyadic(&r, 0, 0, 0);
        } else {
            big_mul(&r.n, &a.n, &b.d);
            big_mul(&r.d, &a.d, &b.n);
            r.neg = a.neg != b.neg && !big_is0(&r.n);
        }
        break;
    default: /* MOD: a - trunc(a / b) * b, a's sign */
        if (a.kind == NM_INF) {
            r.kind = NM_NAN;
        } else if (b.kind == NM_INF) {
            r = a;
        } else {
            static big num, den, qb;
            big_mul(&num, &a.n, &b.d);
            big_mul(&den, &a.d, &b.n);
            big_divmod(&num, &den, &q, &rem);   /* q = trunc(|a| / |b|) */
            big_mul(&qb, &q, &b.n);
            big_mul(&qb, &qb, &a.d);            /* q |b| in units of 1/(ad bd) */
            big_mul(&t, &a.n, &b.d);
            big_sub(&r.n, &t, &qb);
            big_mul(&r.d, &a.d, &b.d);
            r.neg = a.neg && !big_is0(&r.n);
        }
        break;
    }
    return nm_canon(&r);
}

static exr nm_neg(const exn *a0)
{
    static exn a;
    a = *a0;
    a.neg = !a.neg;
    if (a.kind == NM_FIN && big_is0(&a.n))
        a.neg = 0;
    return nm_canon(&a);
}

enum { NMF_ABS, NMF_FLOOR, NMF_CEIL, NMF_ROUND, NMF_TRUNC };

static exr nm_round(int fn, const exn *a0)
{
    static exn a;
    static big q, rem, t;
    int up = 0;
    a = *a0;
    if (fn == NMF_ABS)
        a.neg = 0;
    if (a.kind != NM_FIN || fn == NMF_ABS)
        return nm_canon(&a);
    big_divmod(&a.n, &a.d, &q, &rem);
    big_shl(&t, &rem, 1);
    switch (fn) {
    case NMF_FLOOR: up = a.neg && !big_is0(&rem); break;
    case NMF_CEIL:  up = !a.neg && !big_is0(&rem); break;
    case NMF_ROUND: up = big_cmp(&t, &a.d) >= 0; break; /* halves away from 0 */
    default:        break;
    }
    if (up) {
        big_u64(&t, 1);
        big_add(&q, &q, &t);
    }
    a.n = q;
    big_u64(&a.d, 1);
    if (big_is0(&a.n))
        a.neg = 0;
    return nm_canon(&a);
}

#ifdef HXQ_NUM_MODEL_FULL
/* Are two results the same (NaN the same as NaN; -0.0 as 0.0)? */
static int nv_same(const exr *a, const exr *b)
{
    if (a->t != b->t)
        return 0;
    switch (a->t) {
    case 'i': return a->i == b->i;
    case 'u': return a->u == b->u;
    case 'f': return (a->f != a->f && b->f != b->f) || a->f == b->f;
    default:  return 1;
    }
}


/* Is d exactly a binary16 (half)? */
static int is_half(double d)
{
    int e;
    double f;
    if (d != d || d == 0 || d == INFINITY || d == -INFINITY)
        return 1;
    f = frexp(fabs(d), &e); /* |d| = f * 2^e, f in [0.5, 1): exponent e - 1 */
    if (e - 1 >= -14 && e - 1 <= 15)
        return ldexp(f, 11) == floor(ldexp(f, 11));
    if (e - 1 < -14)
        return ldexp(fabs(d), 24) == floor(ldexp(fabs(d), 24));
    return 0;
}

/* A result as CBOR in the deterministic encoding: the bytes the library
 * must give. */
static size_t nv_cbor(const exr *v, uint8_t *out)
{
    uint64_t arg, u;
    int major, k, i;
    if (v->t == 'f') {
        double d = v->f;
        if (d != d) {
            out[0] = 0xF9;
            out[1] = 0x7E;
            out[2] = 0;
            return 3;
        }
        if (is_half(d)) { /* built by hand: sign, exponent, mantissa */
            int e, neg = signbit(d) != 0;
            double f = frexp(fabs(d), &e);
            uint32_t h = neg ? 0x8000u : 0;
            if (d == INFINITY || d == -INFINITY)
                h |= 0x7C00;
            else if (d != 0 && e - 1 >= -14)
                h |= (uint32_t)(e - 1 + 15) << 10 | ((uint32_t)ldexp(f, 11) & 0x3FF);
            else if (d != 0)
                h |= (uint32_t)ldexp(fabs(d), 24);
            out[0] = 0xF9;
            out[1] = (uint8_t)(h >> 8);
            out[2] = (uint8_t)h;
            return 3;
        }
        if (fabs(d) <= 3.4028234663852886e38 && (double)(float)d == d) {
            float fl = (float)d;
            uint32_t b;
            memcpy(&b, &fl, 4);
            out[0] = 0xFA;
            for (i = 0; i < 4; i++)
                out[1 + i] = (uint8_t)(b >> (8 * (3 - i)));
            return 5;
        }
        memcpy(&u, &d, 8);
        out[0] = 0xFB;
        for (i = 0; i < 8; i++)
            out[1 + i] = (uint8_t)(u >> (8 * (7 - i)));
        return 9;
    }
    if (v->t == 'u') {
        major = 0;
        arg = v->u;
    } else if (v->i >= 0) {
        major = 0;
        arg = (uint64_t)v->i;
    } else {
        major = 1;
        arg = (uint64_t)(-(v->i + 1));
    }
    k = arg < 24 ? 0 : arg <= 0xFF ? 1 : arg <= 0xFFFF ? 2 : arg <= 0xFFFFFFFFu ? 4 : 8;
    out[0] = (uint8_t)(major << 5 | (k == 0 ? (int)arg : k == 1 ? 24 : k == 2 ? 25
                                                       : k == 4 ? 26 : 27));
    for (i = 0; i < k; i++)
        out[1 + i] = (uint8_t)(arg >> (8 * (k - 1 - i)));
    return 1 + (size_t)k;
}

#endif /* HXQ_NUM_MODEL_FULL */

/* Exact comparison of two finite-or-not numbers in the query order (NaN
 * above everything, equal to NaN): -1, 0, 1. */
static int nm_cmp(const exn *a, const exn *b)
{
    static big x, y;
    int c;
    if (a->kind == NM_NAN || b->kind == NM_NAN)
        return (a->kind == NM_NAN) - (b->kind == NM_NAN);
    if (a->kind == NM_INF || b->kind == NM_INF) {
        int va = a->kind == NM_INF ? (a->neg ? -1 : 1) : 0;
        int vb = b->kind == NM_INF ? (b->neg ? -1 : 1) : 0;
        return va < vb ? -1 : va > vb;
    }
    if (a->neg != b->neg && !(nm_is0(a) && nm_is0(b)))
        return a->neg ? -1 : 1;
    big_mul(&x, &a->n, &b->d);
    big_mul(&y, &b->n, &a->d);
    c = big_cmp(&x, &y);
    return a->neg ? -c : c;
}

#endif /* HXQ_TEST_NUM_MODEL_H */
