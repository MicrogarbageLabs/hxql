/*
 * agg: the arithmetic of aggregates (milestone 49). The exact sum and
 * mean (src/hxq_agg.c) against a slow model: a plain big integer in units
 * of 2^-1074, into which every double and integer goes exactly. A result
 * is right when it is the nearest double to the model's exact value, ties
 * to even (checked against its neighbours, also exactly); integers stay
 * integers while they fit. Random numbers of every magnitude, subnormals,
 * infinities and NaN, each set summed in several orders, which must all
 * give the same bits. And the canonical form of values.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxq_doc_internal.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* ---- the model: two's complement, 32-bit limbs, units 2^-1074 ------------------------ */

#define NL 80 /* 2560 bits */

typedef struct big
{
    uint32_t l[NL];
} big;

static void b_zero(big *a)
{
    memset(a, 0, sizeof *a);
}

static int b_neg(const big *a)
{
    return (int)(a->l[NL - 1] >> 31);
}

static void b_add(big *a, const big *b)
{
    uint64_t c = 0;
    int k;
    for (k = 0; k < NL; k++) {
        c += (uint64_t)a->l[k] + b->l[k];
        a->l[k] = (uint32_t)c;
        c >>= 32;
    }
}

static void b_negate(big *a)
{
    uint64_t c = 1;
    int k;
    for (k = 0; k < NL; k++) {
        c += (uint32_t)~a->l[k];
        a->l[k] = (uint32_t)c;
        c >>= 32;
    }
}

static void b_sub(big *a, const big *b)
{
    big t = *b;
    b_negate(&t);
    b_add(a, &t);
}

/* v << shift (v non-negative, below 2^64) */
static void b_shifted(big *a, uint64_t v, unsigned shift)
{
    unsigned w = shift / 32, s = shift % 32;
    b_zero(a);
    a->l[w] = (uint32_t)(v << s);
    if (s) {
        a->l[w + 1] = (uint32_t)(v >> (32 - s));
        a->l[w + 2] = (uint32_t)(v >> (64 - s));
    } else {
        a->l[w + 1] = (uint32_t)(v >> 32);
    }
}

/* A finite double, exactly. 2^1024 (for "inf") too, when inf is given. */
static void b_double(big *a, double d)
{
    uint64_t u;
    unsigned e;
    uint64_t m;
    memcpy(&u, &d, 8);
    e = (unsigned)(u >> 52) & 0x7FF;
    if (e == 0x7FF) { /* 2^1024: units 2^-1074, so bit 2098 */
        b_zero(a);
        a->l[2098 / 32] = 1u << (2098 % 32);
    } else {
        m = u & 0xFFFFFFFFFFFFFull;
        if (e)
            m |= 1ull << 52;
        b_shifted(a, m, e ? e - 1 : 0);
    }
    if (u >> 63)
        b_negate(a);
}

static void b_int(big *a, int64_t i)
{
    b_shifted(a, i < 0 ? (uint64_t)(-(i + 1)) + 1 : (uint64_t)i, 1074);
    if (i < 0)
        b_negate(a);
}

static void b_uint(big *a, uint64_t u)
{
    b_shifted(a, u, 1074);
}

static int b_cmp(const big *a, const big *b)
{
    int na = b_neg(a), nb = b_neg(b), k;
    if (na != nb)
        return na ? -1 : 1;
    for (k = NL - 1; k >= 0; k--)
        if (a->l[k] != b->l[k])
            return a->l[k] < b->l[k] ? -1 : 1;
    return 0;
}

static void b_abs(big *a)
{
    if (b_neg(a))
        b_negate(a);
}

/* a *= n */
static void b_mul(big *a, uint64_t n)
{
    big r, t;
    int k;
    uint32_t part[2];
    part[0] = (uint32_t)n;
    part[1] = (uint32_t)(n >> 32);
    b_zero(&r);
    {
        int neg = b_neg(a);
        big m = *a;
        int p;
        if (neg)
            b_negate(&m);
        for (p = 0; p < 2; p++) {
            uint64_t c = 0;
            b_zero(&t);
            for (k = 0; k + p < NL; k++) {
                c += (uint64_t)m.l[k] * part[p];
                t.l[k + p] = (uint32_t)c;
                c >>= 32;
            }
            b_add(&r, &t);
        }
        if (neg)
            b_negate(&r);
    }
    *a = r;
}

/* ---- is r the nearest to s (times n), ties to even? ------------------------------------ */

static double next_up(double d)
{
    uint64_t u;
    memcpy(&u, &d, 8);
    if (d == 0) {
        u = 1;
    } else if (u >> 63) {
        u--;
    } else {
        u++;
    }
    memcpy(&d, &u, 8);
    return d;
}

static double next_down(double d)
{
    return -next_up(-d);
}

/* |s - n*r| */
static void dist(big *out, const big *s, double r, uint64_t n)
{
    big t;
    b_double(&t, r);
    b_mul(&t, n);
    *out = *s;
    b_sub(out, &t);
    b_abs(out);
}

static int nearest(const big *s, double r, uint64_t n)
{
    big d0, d1, d2;
    uint64_t u;
    double lo, hi;
    int c1, c2;
    if (isnan(r))
        return 0;
    if (isinf(r)) /* as the virtual 2^1024 (same sign): its lower neighbour is the largest */
        lo = r > 0 ? 1.7976931348623157e308 : -1.7976931348623157e308, hi = lo;
    else
        lo = next_down(r), hi = next_up(r);
    dist(&d0, s, r, n);
    dist(&d1, s, lo, n);
    dist(&d2, s, hi, n);
    c1 = b_cmp(&d0, &d1);
    c2 = b_cmp(&d0, &d2);
    if (c1 > 0 || c2 > 0)
        return 0;
    memcpy(&u, &r, 8);
    if ((c1 == 0 && lo != r) || (c2 == 0 && hi != r)) /* a tie: the even one */
        return isinf(r) || (u & 1) == 0;
    return 1;
}

/* ---- feeding --------------------------------------------------------------------------- */

typedef struct num
{
    int t; /* 0: double, 1: int64, 2: uint64 */
    double d;
    int64_t i;
    uint64_t u;
} num;

static size_t item_of(const num *x, uint8_t *b)
{
    uint64_t u, arg;
    int k, major;
    if (x->t == 0) {
        memcpy(&u, &x->d, 8);
        b[0] = 0xFB;
        for (k = 0; k < 8; k++)
            b[1 + k] = (uint8_t)(u >> (8 * (7 - k)));
        return 9;
    }
    if (x->t == 1 && x->i < 0) {
        major = 1;
        arg = (uint64_t)(-(x->i + 1));
    } else {
        major = 0;
        arg = x->t == 1 ? (uint64_t)x->i : x->u;
    }
    b[0] = (uint8_t)(major << 5 | 27);
    for (k = 0; k < 8; k++)
        b[1 + k] = (uint8_t)(arg >> (8 * (7 - k)));
    return 9;
}

static uint32_t rng = 0x2545F491u;

static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

static uint64_t rnd64(void)
{
    return (uint64_t)rnd() << 32 | rnd();
}

/* Sum and mean of xs[0..n) in order perm, through the accumulator. */
static void run(hxq_mem *mem, const num *xs, const int *perm, int n, int *kind, int64_t *si,
                uint64_t *ui, double *d, double *mean)
{
    hxq_xsum x;
    int k;
    hxq__xsum_init(&x);
    for (k = 0; k < n; k++) {
        uint8_t b[9];
        size_t len = item_of(&xs[perm[k]], b);
        HXREQUIRE_EQ_INT(hxq__xsum_add(mem, &x, b, len), HXQ_OK);
    }
    *kind = hxq__xsum_result(&x, si, ui, d);
    *mean = n ? hxq__xsum_mean(&x) : 0;
    hxq__xsum_free(mem, &x);
}

static hxq_mem *test_mem(void)
{
    static hxq_mem m;
    hxq__mem_init(&m, NULL);
    return &m;
}

static int checked_sets, int_results, inf_results, int_of_doubles;

/* Is s (units of 2^-1074) an integer: no bit below 2^0 set? */
static int b_integral(const big *s)
{
    int k;
    for (k = 0; k < 1074; k++)
        if ((s->l[k / 32] >> (k % 32)) & 1)
            return 0; /* (two's complement: true of a negative too) */
    return 1;
}

/* xs[0..n) (finite or not), summed in several orders against the model. */
static void check_set(const num *xs, int n)
{
    hxq_mem *mem = test_mem();
    int perm[64], k, o, kind0 = 0, has_float = 0, nan = 0, pinf = 0, ninf = 0;
    int64_t si0 = 0;
    uint64_t ui0 = 0, bits0 = 0;
    double d0 = 0, m0 = 0;
    big s, t;
    b_zero(&s);
    for (k = 0; k < n; k++) {
        perm[k] = k;
        if (xs[k].t == 0) {
            has_float = 1;
            if (isnan(xs[k].d))
                nan = 1;
            else if (isinf(xs[k].d))
                *(xs[k].d > 0 ? &pinf : &ninf) = 1;
            else {
                b_double(&t, xs[k].d);
                b_add(&s, &t);
            }
        } else {
            if (xs[k].t == 1)
                b_int(&t, xs[k].i);
            else
                b_uint(&t, xs[k].u);
            b_add(&s, &t);
        }
    }
    for (o = 0; o < 4; o++) {
        int kind;
        int64_t si = 0;
        uint64_t ui = 0, bits, mbits, mbits0;
        double d = 0, mean = 0;
        for (k = n - 1; k > 0 && o; k--) { /* another order */
            int j = (int)(rnd() % (uint32_t)(k + 1)), tmp = perm[k];
            perm[k] = perm[j];
            perm[j] = tmp;
        }
        run(mem, xs, perm, n, &kind, &si, &ui, &d, &mean);
        memcpy(&bits, &d, 8);
        if (o == 0) {
            kind0 = kind;
            si0 = si;
            ui0 = ui;
            d0 = d;
            bits0 = bits;
            m0 = mean;
            continue;
        }
        /* every order: the same */
        HXREQUIRE_EQ_INT(kind, kind0);
        HXREQUIRE(kind != 0 || si == si0);
        HXREQUIRE(kind != 1 || ui == ui0);
        HXREQUIRE(kind != 2 || bits == bits0);
        memcpy(&mbits, &mean, 8);
        memcpy(&mbits0, &m0, 8);
        HXREQUIRE(n == 0 || mbits == mbits0 || (isnan(mean) && isnan(m0)));
    }
    /* right */
    if (nan || (pinf && ninf)) {
        HXREQUIRE_EQ_INT(kind0, 2);
        HXREQUIRE(isnan(d0) && isnan(m0));
    } else if (pinf || ninf) {
        HXREQUIRE_EQ_INT(kind0, 2);
        HXREQUIRE(isinf(d0) && (d0 > 0) == pinf);
        HXREQUIRE(isinf(m0) && (m0 > 0) == pinf);
    } else {
        big want;
        /* an integral total is an integer while it fits, doubles in it or not */
        if (kind0 == 0)
            b_int(&want, si0);
        else if (kind0 == 1)
            b_uint(&want, ui0);
        if (kind0 != 2) {
            HXREQUIRE_EQ_INT(b_cmp(&want, &s), 0);
            HXREQUIRE(kind0 == 0 || ui0 > INT64_MAX);
            int_results++;
            int_of_doubles += has_float;
        } else if (b_integral(&s)) {
            big lo, hi; /* past int64 and uint64 both */
            b_int(&lo, INT64_MIN);
            b_uint(&hi, UINT64_MAX);
            HXREQUIRE(b_cmp(&s, &lo) < 0 || b_cmp(&s, &hi) > 0);
        }
        if (kind0 == 2) {
            HXREQUIRE(nearest(&s, d0, 1));
            inf_results += isinf(d0) != 0;
        }
        if (n)
            HXREQUIRE(nearest(&s, m0, (uint64_t)n));
    }
    checked_sets++;
}

/* A random double of any magnitude (any bit pattern: subnormals, and now
 * and then infinity or NaN when specials). */
static double any_double(int specials)
{
    uint64_t u = rnd64();
    double d;
    if (!specials && ((u >> 52) & 0x7FF) == 0x7FF)
        u &= ~(1ull << 62);
    memcpy(&d, &u, 8);
    return d;
}

static num random_num(int mode)
{
    num x;
    uint32_t r = rnd() % 10;
    memset(&x, 0, sizeof x);
    if (r < 4) {
        x.t = 0;
        if (mode == 0) /* any magnitude */
            x.d = any_double(rnd() % 50 == 0);
        else if (mode == 1) /* close magnitudes, so they cancel */
            x.d = ldexp((double)(int64_t)rnd64(), (int)(rnd() % 40) - 20);
        else /* huge: near overflow */
            x.d = (rnd() % 2 ? 1 : -1) * ldexp(1.0 + (rnd() % 1000) / 1000.0, 1020 + (int)(rnd() % 4));
    } else if (r < 7) {
        x.t = 1;
        x.i = (int64_t)rnd64() >> (rnd() % 64);
    } else {
        x.t = 2;
        x.u = rnd64() >> (rnd() % 64);
    }
    return x;
}

HXTEST(sums_and_means_are_exact)
{
    num xs[64];
    int t, k;
    for (t = 0; t < 6000; t++) {
        int n = (int)(rnd() % 40), mode = t % 3;
        int ints = t % 5 == 0; /* integers alone */
        for (k = 0; k < n; k++) {
            xs[k] = random_num(mode);
            while (ints && xs[k].t == 0)
                xs[k] = random_num(mode);
        }
        check_set(xs, n);
    }
    for (t = 0; t < 3000; t++) { /* doubles that are integers, and halves */
        int n = 1 + (int)(rnd() % 6);
        for (k = 0; k < n; k++) {
            xs[k] = random_num(1);
            if (rnd() % 4) {
                xs[k].t = 0;
                xs[k].d = (double)((int64_t)rnd64() >> (rnd() % 64)) / (rnd() % 4 ? 1 : 2);
            }
        }
        check_set(xs, n);
    }
    hxtests_note("%d sets, %d integer totals (%d with doubles), %d infinite", checked_sets,
                 int_results, int_of_doubles, inf_results);
    HXCHECK(int_results > 500 && int_of_doubles > 500 && inf_results > 20);
}

static num D(double d)
{
    num x;
    memset(&x, 0, sizeof x);
    x.d = d;
    return x;
}

static num I(int64_t i)
{
    num x;
    memset(&x, 0, sizeof x);
    x.t = 1;
    x.i = i;
    return x;
}

static num U(uint64_t u)
{
    num x;
    memset(&x, 0, sizeof x);
    x.t = 2;
    x.u = u;
    return x;
}

/* Sum xs and expect an integer (kind 0 or 1) or a double. */
static int sum_of(const num *xs, int n, int64_t *si, uint64_t *ui, double *d)
{
    int perm[16], k, kind;
    double mean;
    for (k = 0; k < n; k++)
        perm[k] = k;
    run(test_mem(), xs, perm, n, &kind, si, ui, d, &mean);
    check_set(xs, n);
    return kind;
}

HXTEST(edges)
{
    num xs[8] = { { 0, 0, 0, 0 } };
    int64_t si = 0;
    uint64_t ui = 0;
    double d = 0;
    /* nothing: 0 */
    HXCHECK_EQ_INT(sum_of(xs, 0, &si, &ui, &d), 0);
    HXCHECK_EQ_INT(si, 0);
    /* int64's edges */
    xs[0] = I(INT64_MAX);
    xs[1] = I(1);
    HXCHECK_EQ_INT(sum_of(xs, 2, &si, &ui, &d), 1);
    HXCHECK_EQ_UINT(ui, 9223372036854775808ull);
    xs[0] = I(INT64_MIN);
    xs[1] = I(-1);
    HXCHECK_EQ_INT(sum_of(xs, 2, &si, &ui, &d), 2);
    HXCHECK(d == -9223372036854775808.0); /* -2^63 - 1, rounded */
    xs[0] = U(UINT64_MAX);
    xs[1] = I(1);
    HXCHECK_EQ_INT(sum_of(xs, 2, &si, &ui, &d), 2);
    HXCHECK(d == 18446744073709551616.0);
    xs[0] = U(UINT64_MAX);
    xs[1] = I(INT64_MIN);
    HXCHECK_EQ_INT(sum_of(xs, 2, &si, &ui, &d), 0);
    HXCHECK_EQ_INT(si, INT64_MAX);
    /* an integral total is an integer, doubles in it or not */
    xs[0] = I(2);
    xs[1] = D(1.0);
    HXCHECK_EQ_INT(sum_of(xs, 2, &si, &ui, &d), 0);
    HXCHECK_EQ_INT(si, 3);
    xs[0] = D(0.5);
    xs[1] = D(-1.5);
    HXCHECK_EQ_INT(sum_of(xs, 2, &si, &ui, &d), 0);
    HXCHECK_EQ_INT(si, -1);
    xs[0] = D(-9223372036854775808.0);
    HXCHECK_EQ_INT(sum_of(xs, 1, &si, &ui, &d), 0);
    HXCHECK(si == INT64_MIN);
    xs[1] = I(-1);
    HXCHECK_EQ_INT(sum_of(xs, 2, &si, &ui, &d), 2);
    HXCHECK(d == -9223372036854775808.0);
    xs[0] = D(9223372036854775808.0);
    HXCHECK_EQ_INT(sum_of(xs, 2, &si, &ui, &d), 0);
    HXCHECK(si == INT64_MAX);
    HXCHECK_EQ_INT(sum_of(xs, 1, &si, &ui, &d), 1);
    HXCHECK_EQ_UINT(ui, 9223372036854775808ull);
    xs[0] = D(18446744073709551616.0);
    HXCHECK_EQ_INT(sum_of(xs, 2, &si, &ui, &d), 1);
    HXCHECK_EQ_UINT(ui, UINT64_MAX);
    HXCHECK_EQ_INT(sum_of(xs, 1, &si, &ui, &d), 2);
    HXCHECK(d == 18446744073709551616.0);
    /* cancellation: what a double sum loses */
    xs[0] = D(1e308);
    xs[1] = D(1e-300);
    xs[2] = D(-1e308);
    HXCHECK_EQ_INT(sum_of(xs, 3, &si, &ui, &d), 2);
    HXCHECK(d == 1e-300);
    xs[0] = D(0.1);
    xs[1] = D(0.2);
    xs[2] = D(-0.3);
    HXCHECK_EQ_INT(sum_of(xs, 3, &si, &ui, &d), 2);
    HXCHECK(d == 2.7755575615628914e-17); /* the exact total, rounded once */
    /* overflow, and back under */
    xs[0] = D(1.7976931348623157e308);
    xs[1] = D(1.7976931348623157e308);
    HXCHECK_EQ_INT(sum_of(xs, 2, &si, &ui, &d), 2);
    HXCHECK(isinf(d) && d > 0);
    xs[2] = D(-1.7976931348623157e308);
    HXCHECK_EQ_INT(sum_of(xs, 3, &si, &ui, &d), 2);
    HXCHECK(d == 1.7976931348623157e308);
    /* specials */
    xs[0] = D(INFINITY);
    xs[1] = D(1);
    HXCHECK_EQ_INT(sum_of(xs, 2, &si, &ui, &d), 2);
    HXCHECK(isinf(d) && d > 0);
    xs[1] = D(-INFINITY);
    HXCHECK_EQ_INT(sum_of(xs, 2, &si, &ui, &d), 2);
    HXCHECK(isnan(d));
    xs[0] = D(NAN);
    xs[1] = I(1);
    HXCHECK_EQ_INT(sum_of(xs, 2, &si, &ui, &d), 2);
    HXCHECK(isnan(d));
    /* the smallest subnormals add exactly */
    xs[0] = D(4.9406564584124654e-324);
    xs[1] = D(4.9406564584124654e-324);
    HXCHECK_EQ_INT(sum_of(xs, 2, &si, &ui, &d), 2);
    HXCHECK(d == 9.8813129168249309e-324);
    /* -0.0 alone: 0 */
    xs[0] = D(-0.0);
    HXCHECK_EQ_INT(sum_of(xs, 1, &si, &ui, &d), 0);
    HXCHECK_EQ_INT(si, 0);
}

HXTEST(means)
{
    hxq_mem *mem = test_mem();
    hxq_xsum x;
    uint8_t b[9];
    num v;
    int k;
    /* 1, 2: 1.5; and 1/3 of an integer total, rounded once */
    hxq__xsum_init(&x);
    v = I(1);
    HXREQUIRE_EQ_INT(hxq__xsum_add(mem, &x, b, item_of(&v, b)), HXQ_OK);
    v = I(2);
    HXREQUIRE_EQ_INT(hxq__xsum_add(mem, &x, b, item_of(&v, b)), HXQ_OK);
    HXCHECK(hxq__xsum_mean(&x) == 1.5);
    v = I(0);
    HXREQUIRE_EQ_INT(hxq__xsum_add(mem, &x, b, item_of(&v, b)), HXQ_OK);
    HXCHECK(hxq__xsum_mean(&x) == 1.0);
    v = D(0.1);
    HXREQUIRE_EQ_INT(hxq__xsum_add(mem, &x, b, item_of(&v, b)), HXQ_OK);
    HXCHECK(hxq__xsum_mean(&x) == (3 + 0.1) / 4); /* (exact here: 3.1 / 4) */
    hxq__xsum_free(mem, &x);
    /* the mean of huge values does not overflow on the way */
    hxq__xsum_init(&x);
    for (k = 0; k < 10; k++) {
        v = D(1.7976931348623157e308);
        HXREQUIRE_EQ_INT(hxq__xsum_add(mem, &x, b, item_of(&v, b)), HXQ_OK);
    }
    HXCHECK(hxq__xsum_mean(&x) == 1.7976931348623157e308);
    hxq__xsum_free(mem, &x);
    /* ties: half the smallest subnormal goes to even (0), one and a half to
     * two; an exact mean on a halfway point goes to even too */
    {
        static const struct
        {
            double a, b, want;
        } tie[] = {
            { 4.9406564584124654e-324, 0, 0 },
            { 1.4821969375237396e-323, 0, 9.8813129168249309e-324 },
            { -4.9406564584124654e-324, 0, -0.0 },
        };
        for (k = 0; k < 3; k++) {
            hxq__xsum_init(&x);
            v = D(tie[k].a);
            HXREQUIRE_EQ_INT(hxq__xsum_add(mem, &x, b, item_of(&v, b)), HXQ_OK);
            v = D(tie[k].b);
            HXREQUIRE_EQ_INT(hxq__xsum_add(mem, &x, b, item_of(&v, b)), HXQ_OK);
            HXCHECK(hxq__xsum_mean(&x) == tie[k].want);
            hxq__xsum_free(mem, &x);
        }
    }
    hxq__xsum_init(&x); /* 2^53 + 1, twice: exactly between 2^53 and 2^53 + 2 */
    v = I(9007199254740993LL);
    HXREQUIRE_EQ_INT(hxq__xsum_add(mem, &x, b, item_of(&v, b)), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq__xsum_add(mem, &x, b, item_of(&v, b)), HXQ_OK);
    HXCHECK(hxq__xsum_mean(&x) == 9007199254740992.0);
    v = I(2); /* (2^54 + 4) / 3 = 6004799503160662.67: up, no tie */
    HXREQUIRE_EQ_INT(hxq__xsum_add(mem, &x, b, item_of(&v, b)), HXQ_OK);
    HXCHECK(hxq__xsum_mean(&x) == 6004799503160663.0);
    hxq__xsum_free(mem, &x);
    /* not a number: passed over */
    hxq__xsum_init(&x);
    HXCHECK_EQ_INT(hxq__xsum_add(mem, &x, (const uint8_t *)"\x61\x61", 2), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq__xsum_add(mem, &x, (const uint8_t *)"\xF6", 1), HXQ_NOT_FOUND);
    HXCHECK_EQ_UINT(x.n, 0);
    hxq__xsum_free(mem, &x);
}

/* The canonical form: hex in, hex out. */
static void canon_is(const char *in, const char *want)
{
    static uint8_t b[256];
    static char got[600];
    size_t n = 0, k;
    hxq_buf out;
    const char *p = in;
    while (*p) {
        unsigned v;
        sscanf(p, "%2x", &v);
        b[n++] = (uint8_t)v;
        p += 2;
    }
    hxq__buf_init(&out, test_mem());
    HXREQUIRE_EQ_INT(hxq__cbor_canon_value(test_mem(), b, n, &out), HXQ_OK);
    for (k = 0; k < out.n; k++)
        sprintf(got + 2 * k, "%02x", out.p[k]);
    got[2 * out.n] = 0;
    HXCHECK_EQ_STR(got, want);
    hxq__buf_free(&out);
}

HXTEST(canonical_values)
{
    canon_is("f93c00", "01");                         /* 1.0 */
    canon_is("f98000", "00");                         /* -0.0 */
    canon_is("f93e00", "f93e00");                     /* 1.5 */
    canon_is("fb3ff8000000000000", "f93e00");         /* 1.5, wide */
    canon_is("fbc3e0000000000000", "3b7fffffffffffffff"); /* -2^63 */
    canon_is("fa5f800000", "fa5f800000");             /* 2^64: past uint64 */
    canon_is("fb43efffffffffffff", "1bfffffffffffff800"); /* just under 2^64 */
    canon_is("f97e00", "f97e00");                     /* NaN */
    canon_is("f97c00", "f97c00");                     /* inf */
    canon_is("82f93c00a16161f94000", "8201a1616102"); /* [1.0, {"a": 2.0}] */
    canon_is("1b0000000000000001", "01");             /* wide heads made short */
    canon_is("6161", "6161");
}

HXTESTS_MAIN()
