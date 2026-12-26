/*
 * expr: the arithmetic of expressions (milestone 57). Each operator, the
 * negation and the rounding functions (src/hxq_expr.c) on random numbers
 * of every class and magnitude (int64 and uint64 at their edges, CBOR's
 * -2^64, doubles of any bit pattern, subnormals, infinities, NaN, -0.0,
 * in every float width), against tests/num_model.h: every result is the
 * exact integer when one fits, else the nearest double, ties to even, in
 * the bytes rows write; equal values in different encodings give the
 * same bytes; division and remainder by zero are missing, and so is any
 * operand that is not a number.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxq_doc_internal.h"
#define HXQ_NUM_MODEL_FULL
#include "num_model.h"

#include <stdio.h>

static uint64_t rs = 0x9E3779B97F4A7C15ull;

static uint64_t r64(void)
{
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return rs;
}

/* An operand: its bytes and the model's value. */
typedef struct opnd
{
    uint8_t b[9];
    size_t n;
    exn x;
    int num; /* a number at all */
} opnd;

static size_t cbor_head(uint8_t *out, int major, uint64_t arg)
{
    int k = arg < 24 ? 0 : arg <= 0xFF ? 1 : arg <= 0xFFFF ? 2 : arg <= 0xFFFFFFFFu ? 4 : 8, i;
    out[0] = (uint8_t)(major << 5 | (k == 0 ? (int)arg : k == 1 ? 24 : k == 2 ? 25
                                                       : k == 4 ? 26 : 27));
    for (i = 0; i < k; i++)
        out[1 + i] = (uint8_t)(arg >> (8 * (k - 1 - i)));
    return 1 + (size_t)k;
}

static void op_int(opnd *o, int64_t i)
{
    exr v;
    v.t = 'i';
    v.i = i;
    o->n = i >= 0 ? cbor_head(o->b, 0, (uint64_t)i) : cbor_head(o->b, 1, (uint64_t)(-(i + 1)));
    nm_of(&o->x, &v);
    o->num = 1;
}

static void op_uint(opnd *o, uint64_t u)
{
    exr v;
    v.t = 'u';
    v.u = u;
    o->n = cbor_head(o->b, 0, u);
    nm_of(&o->x, &v);
    o->num = 1;
}

/* A negative CBOR integer -1 - arg, any arg (-2^64 included). */
static void op_nint(opnd *o, uint64_t arg)
{
    o->n = cbor_head(o->b, 1, arg);
    if (arg == UINT64_MAX)
        nm_minus_2_64(&o->x);
    else
        nm_dyadic(&o->x, 1, arg + 1, 0);
    o->num = 1;
}

/* A double, in its widest form or (when it is one exactly) narrower. */
static void op_double(opnd *o, double d, int narrow)
{
    exr v;
    uint64_t u;
    int i;
    v.t = 'f';
    v.f = d;
    nm_of(&o->x, &v);
    o->num = 1;
    if (narrow && d == d && (is_half(d) || (fabs(d) <= 3.4028234663852886e38 &&
                                           (double)(float)d == d))) {
        o->n = nv_cbor(&v, o->b); /* (the shortest) */
        return;
    }
    memcpy(&u, &d, 8);
    o->b[0] = 0xFB;
    for (i = 0; i < 8; i++)
        o->b[1 + i] = (uint8_t)(u >> (8 * (7 - i)));
    o->n = 9;
}

static double from_bits(uint64_t u)
{
    double d;
    memcpy(&d, &u, 8);
    return d;
}

/* A random number of a random kind. */
static void op_random(opnd *o)
{
    static const double specials[] = {
        0.0, -0.0, 1.0, -1.0, 0.5, -0.5, 1.5, 2.5, -2.5, 0.49999999999999994, 1e300, -1e300,
        1.7976931348623157e308, 2.2250738585072014e-308, 4.9406564584124654e-324,
        9007199254740992.0, 9007199254740993.0, 9223372036854775808.0, 18446744073709551616.0,
        -9223372036854775808.0, -18446744073709551616.0, 0.1, 0.2, 0.3, 3.0, 7.0, 1e-300,
    };
    int narrow = (int)(r64() % 2);
    switch (r64() % 11) {
    case 0:
        op_int(o, (int64_t)(r64() % 41) - 20);
        break;
    case 1: { /* any int64, of any width */
        int bits = (int)(r64() % 64);
        uint64_t m = r64() >> (63 - bits);
        op_int(o, r64() % 2 ? -(int64_t)(m >> 1) - 1 : (int64_t)(m >> 1));
        break;
    }
    case 2: /* uint64 above int64, near its top */
        op_uint(o, r64() % 2 ? UINT64_MAX - r64() % 5 : (1ull << 63) + r64() % 5);
        break;
    case 3: /* the int64 edges and CBOR's least integers */
        switch (r64() % 4) {
        case 0: op_int(o, INT64_MIN + (int64_t)(r64() % 3)); break;
        case 1: op_int(o, INT64_MAX - (int64_t)(r64() % 3)); break;
        default: op_nint(o, UINT64_MAX - r64() % 3); break;
        }
        break;
    case 4: { /* any double but a NaN's payloads: exponents all over */
        uint64_t u = r64();
        op_double(o, from_bits(u), narrow);
        break;
    }
    case 5: /* small multiples of a quarter, as doubles */
        op_double(o, ((double)(int64_t)(r64() % 81) - 40) / 4.0, narrow);
        break;
    case 6: { /* powers of two and their neighbours */
        int e = (int)(r64() % 2100) - 1075;
        double d = ldexp(1.0, e);
        uint64_t u;
        memcpy(&u, &d, 8);
        u += (uint64_t)(r64() % 5) - 2;
        op_double(o, from_bits(u) * (r64() % 2 ? -1 : 1), narrow);
        break;
    }
    case 7:
        op_double(o, specials[r64() % (sizeof specials / sizeof specials[0])] *
                         (r64() % 4 ? 1 : -1),
                  narrow);
        break;
    case 8:
        op_double(o, r64() % 3 == 0 ? NAN : r64() % 2 ? INFINITY : -INFINITY, narrow);
        break;
    case 9: /* integers near 2^53 as doubles or integers */
        if (r64() % 2)
            op_int(o, (int64_t)(9007199254740992ull + r64() % 9) - 4);
        else
            op_double(o, 9007199254740992.0 + (double)(r64() % 9 * 2) - 8, narrow);
        break;
    default: /* subnormals */
        op_double(o, from_bits(r64() & 0x000FFFFFFFFFFFFFull) * (r64() % 2 ? -1 : 1), narrow);
        break;
    }
}

static const char *const op_name[5] = { "+", "-", "*", "/", "%" };

static void hex(const uint8_t *b, size_t n, char *out)
{
    size_t i;
    for (i = 0; i < n; i++)
        sprintf(out + 2 * i, "%02x", b[i]);
    out[2 * n] = 0;
}

/* The library's result against the model's: the same bytes, or both
 * missing. */
static int same(int miss, const uint8_t *got, size_t gn, const exr *want, const char *what,
                const opnd *a, const opnd *b)
{
    uint8_t w[9];
    size_t wn;
    char ha[20], hb[20], hg[20], hw[20];
    if (want->t == 'x' && miss)
        return 1;
    wn = want->t == 'x' ? 0 : nv_cbor(want, w);
    if (!miss && want->t != 'x' && gn == wn && memcmp(got, w, wn) == 0)
        return 1;
    hex(a->b, a->n, ha);
    hex(b ? b->b : (const uint8_t *)"", b ? b->n : 0, hb);
    hex(got, miss ? 0 : gn, hg);
    hex(w, wn, hw);
    HXCHECK(0);
    hxtests_note("%s on %s %s: got %s (%s), want %s (%s)", what, ha, hb, miss ? "missing" : hg,
                 miss ? "" : "", want->t == 'x' ? "missing" : hw, "");
    return 0;
}

HXTEST(operators_against_an_exact_model, .timeout_ms = 300000)
{
    int t, op, bad = 0, ints = 0, inf = 0, nan = 0, missing = 0, subn = 0;
    for (t = 0; t < 4000 && bad < 5; t++) {
        opnd a, b;
        op_random(&a);
        op_random(&b);
        for (op = 0; op < 5; op++) {
            uint8_t out[9];
            size_t on = 0;
            int miss = hxq__num_arith(op, a.b, a.n, b.b, b.n, out, &on);
            exr want = nm_op(op, &a.x, &b.x);
            if (!same(miss, out, on, &want, op_name[op], &a, &b))
                bad++;
            ints += want.t == 'i' || want.t == 'u';
            inf += want.t == 'f' && (want.f == INFINITY || want.f == -INFINITY);
            nan += want.t == 'f' && want.f != want.f;
            missing += want.t == 'x';
            subn += want.t == 'f' && want.f != 0 && fabs(want.f) < 2.2250738585072014e-308;
        }
    }
    hxtests_note("%d pairs, 5 operators each: %d integers, %d infinite, %d NaN, %d missing, "
                 "%d subnormal",
                 t, ints, inf, nan, missing, subn);
    HXCHECK(ints > 3000 && inf > 500 && nan > 1000 && missing > 100 && subn > 30);
}

HXTEST(negation_and_rounding_against_the_model, .timeout_ms = 120000)
{
    static const char *const fn_name[5] = { "abs", "floor", "ceil", "round", "trunc" };
    int t, f, bad = 0;
    for (t = 0; t < 4000 && bad < 5; t++) {
        opnd a;
        uint8_t out[9];
        size_t on = 0;
        int miss;
        exr want;
        op_random(&a);
        miss = hxq__num_neg(a.b, a.n, out, &on);
        want = nm_neg(&a.x);
        if (!same(miss, out, on, &want, "-", &a, NULL))
            bad++;
        for (f = 0; f < 5; f++) {
            miss = hxq__num_round(f, a.b, a.n, out, &on);
            want = nm_round(f, &a.x);
            if (!same(miss, out, on, &want, fn_name[f], &a, NULL))
                bad++;
        }
    }
}

/* One operation on two numbers written as JSON-ish literals: the result
 * as hex, or "missing". */
static opnd lit(const char *s)
{
    opnd o;
    memset(&o, 0, sizeof o);
    if (strcmp(s, "-2^64") == 0)
        op_nint(&o, UINT64_MAX);
    else if (strcmp(s, "nan") == 0)
        op_double(&o, NAN, 0);
    else if (strcmp(s, "inf") == 0)
        op_double(&o, INFINITY, 0);
    else if (strcmp(s, "-inf") == 0)
        op_double(&o, -INFINITY, 0);
    else if (strchr(s, '.') || strchr(s, 'e'))
        op_double(&o, strtod(s, NULL), 0);
    else if (s[0] == '-')
        op_int(&o, strtoll(s, NULL, 10));
    else
        op_uint(&o, strtoull(s, NULL, 10));
    return o;
}

static char res[64];

static const char *calc(const char *a, int op, const char *b)
{
    opnd x = lit(a), y = lit(b);
    uint8_t out[9];
    size_t on = 0;
    if (hxq__num_arith(op, x.b, x.n, y.b, y.n, out, &on))
        return "missing";
    hex(out, on, res);
    return res;
}

/* The canonical bytes of an integer or double, as hex. */
static const char *bytes_of(const char *s)
{
    exr v;
    uint8_t w[9];
    memset(&v, 0, sizeof v);
    if (strchr(s, '.') || strchr(s, 'e') || strcmp(s, "inf") == 0 || strcmp(s, "-inf") == 0 ||
        strcmp(s, "nan") == 0) {
        v.t = 'f';
        v.f = strcmp(s, "inf") == 0 ? INFINITY : strcmp(s, "-inf") == 0 ? -INFINITY
            : strcmp(s, "nan") == 0 ? NAN : strtod(s, NULL);
    } else if (s[0] == '-') {
        v.t = 'i';
        v.i = strtoll(s, NULL, 10);
    } else {
        v.t = 'u';
        v.u = strtoull(s, NULL, 10);
        if (v.u <= (uint64_t)INT64_MAX) {
            v.t = 'i';
            v.i = (int64_t)v.u;
        }
    }
    hex(w, nv_cbor(&v, w), res + 32);
    return res + 32;
}

#define CALC(a, op, b, want)                                                                  \
    do {                                                                                      \
        char w_[32];                                                                          \
        snprintf(w_, sizeof w_, "%s", strcmp(want, "missing") == 0 ? "missing" : bytes_of(want)); \
        HXCHECK_EQ_STR(calc(a, op, b), w_);                                                   \
    } while (0)

HXTEST(the_edges)
{
    /* exact past 2^53, and integers while they fit */
    CALC("1152921504606846976", HXQ_ADD, "1.0", "1152921504606846977");
    CALC("9007199254740993", HXQ_ADD, "0", "9007199254740993");
    CALC("9007199254740993", HXQ_SUB, "1.0", "9007199254740992");
    CALC("1.5", HXQ_ADD, "1.5", "3");
    CALC("0.1", HXQ_ADD, "0.2", "0.30000000000000004");
    CALC("9223372036854775807", HXQ_ADD, "1", "9223372036854775808");
    CALC("18446744073709551615", HXQ_ADD, "1", "1.8446744073709552e19");
    CALC("-9223372036854775808", HXQ_SUB, "1", "-9223372036854775808"); /* (the nearest
                                                                          double, an integer) */
    CALC("-2^64", HXQ_ADD, "0", "-1.8446744073709552e19");
    CALC("-2^64", HXQ_ADD, "18446744073709551615", "-1");
    CALC("4294967296", HXQ_MUL, "4294967296", "1.8446744073709552e19");
    CALC("4294967295", HXQ_MUL, "4294967297", "18446744073709551615");
    CALC("-3037000499", HXQ_MUL, "3037000499", "-9223372030926249001");
    CALC("-3037000500", HXQ_MUL, "3037000500", "-9.22337203700025e18");
    /* division: exact when it can be, else the nearest */
    CALC("6", HXQ_DIV, "3", "2");
    CALC("1", HXQ_DIV, "3", "0.33333333333333331");
    CALC("1", HXQ_DIV, "2", "0.5");
    CALC("-7", HXQ_DIV, "2", "-3.5");
    CALC("18446744073709551615", HXQ_DIV, "5", "3689348814741910323");
    CALC("1", HXQ_DIV, "0", "missing");
    CALC("1.0", HXQ_DIV, "0.0", "missing");
    CALC("1.0", HXQ_DIV, "-0.0", "missing");
    CALC("nan", HXQ_DIV, "0", "missing");
    CALC("0", HXQ_DIV, "5", "0");
    CALC("-0.0", HXQ_MUL, "1", "0");
    /* remainders: truncated, the dividend's sign, exact */
    CALC("7", HXQ_MOD, "3", "1");
    CALC("-7", HXQ_MOD, "3", "-1");
    CALC("7", HXQ_MOD, "-3", "1");
    CALC("5.5", HXQ_MOD, "2", "1.5");
    CALC("7", HXQ_MOD, "0", "missing");
    CALC("7", HXQ_MOD, "inf", "7");
    CALC("inf", HXQ_MOD, "7", "nan");
    CALC("-9223372036854775808", HXQ_MOD, "-1", "0");
    /* infinities and NaN */
    CALC("inf", HXQ_SUB, "inf", "nan");
    CALC("inf", HXQ_ADD, "-inf", "nan");
    CALC("inf", HXQ_ADD, "1e308", "inf");
    CALC("0", HXQ_MUL, "inf", "nan");
    CALC("-2", HXQ_MUL, "inf", "-inf");
    CALC("inf", HXQ_DIV, "inf", "nan");
    CALC("inf", HXQ_DIV, "-2", "-inf");
    CALC("5", HXQ_DIV, "inf", "0");
    CALC("nan", HXQ_ADD, "1", "nan");
    /* overflow and underflow, ties to even */
    CALC("1e308", HXQ_MUL, "10", "inf");
    CALC("1.7976931348623157e308", HXQ_ADD, "9.9792015476736e291", "inf"); /* half a unit */
    CALC("1.7976931348623157e308", HXQ_ADD, "9.9792015476735e291", "1.7976931348623157e308");
    CALC("4.9406564584124654e-324", HXQ_DIV, "2", "0");
    CALC("1.4821969375237396e-323", HXQ_DIV, "2", "9.8813129168249309e-324"); /* 1.5 units: 2 */
    CALC("2.2250738585072014e-308", HXQ_SUB, "4.9406564584124654e-324",
         "2.2250738585072009e-308");
}

static void enc_same(const char *what, int op, const opnd *a1, const opnd *a2, const opnd *b)
{
    uint8_t o1[9], o2[9];
    size_t n1 = 0, n2 = 0;
    int m1 = hxq__num_arith(op, a1->b, a1->n, b->b, b->n, o1, &n1);
    int m2 = hxq__num_arith(op, a2->b, a2->n, b->b, b->n, o2, &n2);
    HXCHECK_EQ_INT(m1, m2);
    if (!m1 && !m2 && (n1 != n2 || memcmp(o1, o2, n1) != 0)) {
        HXCHECK(0);
        hxtests_note("%s: two encodings of one value differ", what);
    }
}

HXTEST(one_value_one_result_whatever_its_encoding)
{
    int t, op;
    for (t = 0; t < 2000; t++) {
        /* a number that is both an integer and a double: three ways */
        int64_t i = ((int64_t)(r64() % 4001) - 2000) * (r64() % 2 ? 1 : 1 << 20);
        opnd ai, ad, ah, b;
        op_int(&ai, i);
        op_double(&ad, (double)i, 0); /* the same value as a double, wide */
        op_double(&ah, (double)i, 1); /* and narrow */
        op_random(&b);
        for (op = 0; op < 5; op++) {
            enc_same("int / double", op, &ai, &ad, &b);
            enc_same("double / narrow", op, &ad, &ah, &b);
        }
        {
            uint8_t o1[9], o2[9];
            size_t n1 = 0, n2 = 0;
            int f;
            for (f = 0; f < 5; f++) {
                hxq__num_round(f, ai.b, ai.n, o1, &n1);
                hxq__num_round(f, ad.b, ad.n, o2, &n2);
                HXCHECK(n1 == n2 && memcmp(o1, o2, n1) == 0);
            }
            hxq__num_neg(ai.b, ai.n, o1, &n1);
            hxq__num_neg(ah.b, ah.n, o2, &n2);
            HXCHECK(n1 == n2 && memcmp(o1, o2, n1) == 0);
        }
    }
}

HXTEST(what_is_not_a_number_is_missing)
{
    static const char *const items[] = { "f6", "f4", "f5", "60", "6161", "40", "80", "a0" };
    opnd one;
    uint8_t out[9], it[4];
    size_t on, n, k;
    int op;
    op_int(&one, 1);
    for (k = 0; k < sizeof items / sizeof items[0]; k++) {
        n = strlen(items[k]) / 2;
        for (on = 0; on < n; on++) {
            unsigned v;
            sscanf(items[k] + 2 * on, "%2x", &v);
            it[on] = (uint8_t)v;
        }
        for (op = 0; op < 5; op++) {
            HXCHECK_EQ_INT(hxq__num_arith(op, it, n, one.b, one.n, out, &on), 1);
            HXCHECK_EQ_INT(hxq__num_arith(op, one.b, one.n, it, n, out, &on), 1);
        }
        HXCHECK_EQ_INT(hxq__num_neg(it, n, out, &on), 1);
        for (op = 0; op < 5; op++)
            HXCHECK_EQ_INT(hxq__num_round(op, it, n, out, &on), 1);
    }
}

/* The model's order of numbers is the library's (hxq__cbor_cmp): exact,
 * whatever the encodings, NaN above all; and the model's results agree
 * with themselves (nv_same). */
HXTEST(numbers_compare_as_the_model_says)
{
    int t, bad = 0;
    {
        /* -2^64, CBOR's least integer, is the double -2^64 (once it was not) */
        opnd a, b;
        op_nint(&a, UINT64_MAX);
        op_double(&b, -18446744073709551616.0, 1);
        HXCHECK_EQ_INT(hxq__cbor_cmp(a.b, a.n, b.b, b.n), 0);
        op_nint(&a, UINT64_MAX - 1);
        HXCHECK(hxq__cbor_cmp(a.b, a.n, b.b, b.n) > 0);
        op_double(&b, -18446744073709549568.0, 0); /* -2^64 + 2^11 */
        HXCHECK(hxq__cbor_cmp(a.b, a.n, b.b, b.n) < 0);
    }
    for (t = 0; t < 20000 && bad < 5; t++) {
        opnd a, b;
        int got, want;
        exr ra, rb;
        op_random(&a);
        op_random(&b);
        got = hxq__cbor_cmp(a.b, a.n, b.b, b.n);
        got = got < 0 ? -1 : got > 0;
        want = nm_cmp(&a.x, &b.x);
        if (got != want) {
            char ha[20], hb[20];
            hex(a.b, a.n, ha);
            hex(b.b, b.n, hb);
            HXCHECK_EQ_INT(got, want);
            hxtests_note("%s vs %s", ha, hb);
            bad++;
        }
        ra = nm_canon(&a.x);
        rb = nm_canon(&b.x);
        if (want == 0) /* equal values, one result (not the other way: past
                          int64 and uint64, integers round to one double) */
            HXCHECK(nv_same(&ra, &rb));
    }
}

HXTESTS_MAIN()
