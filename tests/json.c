/*
 * json: JSON to the documents layer's CBOR and back (hxq_json.c): values
 * and their canonical bytes, errors and their positions, numbers at the
 * edges, the shortest decimal for 300000 random doubles, round trips of random
 * documents, the locale's decimal point, and allocation failures.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxq_doc_internal.h"
#include "test_alloc.h"
#include "doc_gen.h"

#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static hxq_mem mem;

static void setup(void)
{
    HXREQUIRE_EQ_INT(hxq__mem_init(&mem, NULL), HXQ_OK);
}

static const char *hex(const uint8_t *p, size_t n)
{
    static char s[4096];
    size_t i;
    for (i = 0; i < n && 2 * i + 2 < sizeof s; i++)
        sprintf(s + 2 * i, "%02x", p[i]);
    s[2 * i] = 0;
    return s;
}

static size_t unhex(const char *h, uint8_t *out)
{
    size_t n = 0;
    while (h[0] && h[1]) {
        unsigned v;
        HXREQUIRE(sscanf(h, "%2x", &v) == 1);
        out[n++] = (uint8_t)v;
        h += 2;
    }
    return n;
}

/* JSON -> canonical CBOR as hex, or "invalid@<offset>". */
static const char *to_cbor(const char *json)
{
    static char res[4096];
    hxq_buf out;
    size_t err = 0;
    hxq_status s;
    hxq__buf_init(&out, &mem);
    s = hxq__json_to_cbor(&mem, json, strlen(json), 32, &out, &err);
    if (s == HXQ_OK)
        snprintf(res, sizeof res, "%s", hex(out.p, out.n));
    else if (s == HXQ_E_INVALID)
        snprintf(res, sizeof res, "invalid@%u", (unsigned)err);
    else
        snprintf(res, sizeof res, "error %d", (int)s);
    hxq__buf_free(&out);
    return res;
}

/* CBOR hex -> JSON text, or "invalid". */
static const char *to_json(const char *h)
{
    static char res[4096];
    uint8_t b[1024];
    size_t n = unhex(h, b);
    hxq_buf out;
    hxq__buf_init(&out, &mem);
    if (hxq__cbor_to_json(&mem, b, n, 32, &out) == HXQ_OK)
        snprintf(res, sizeof res, "%.*s", (int)out.n, (const char *)out.p);
    else
        snprintf(res, sizeof res, "invalid");
    hxq__buf_free(&out);
    return res;
}

/* ---- JSON in ---------------------------------------------------------------------- */

HXTEST(json_values)
{
    setup();
    HXCHECK_EQ_STR(to_cbor("0"), "00");
    HXCHECK_EQ_STR(to_cbor(" 23 "), "17");
    HXCHECK_EQ_STR(to_cbor("-1"), "20");
    HXCHECK_EQ_STR(to_cbor("1000"), "1903e8");
    HXCHECK_EQ_STR(to_cbor("18446744073709551615"), "1bffffffffffffffff");
    HXCHECK_EQ_STR(to_cbor("18446744073709551616"), "fa5f800000"); /* 2^64: a float */
    HXCHECK_EQ_STR(to_cbor("-9223372036854775808"), "3b7fffffffffffffff");
    HXCHECK_EQ_STR(to_cbor("-9223372036854775809"), "fadf000000");  /* rounds to -2^63 */
    HXCHECK_EQ_STR(to_cbor("-0"), "f98000");                        /* keeps its sign */
    HXCHECK_EQ_STR(to_cbor("0.0"), "f90000");
    HXCHECK_EQ_STR(to_cbor("1.0"), "f93c00");                       /* a float, not 1 */
    HXCHECK_EQ_STR(to_cbor("1.5"), "f93e00");
    HXCHECK_EQ_STR(to_cbor("1E2"), "f95640");                       /* 100.0 */
    HXCHECK_EQ_STR(to_cbor("1.1"), "fb3ff199999999999a");
    HXCHECK_EQ_STR(to_cbor("1e-400"), "f90000");                    /* underflows to 0 */
    HXCHECK_EQ_STR(to_cbor("true"), "f5");
    HXCHECK_EQ_STR(to_cbor("false"), "f4");
    HXCHECK_EQ_STR(to_cbor("null"), "f6");
    HXCHECK_EQ_STR(to_cbor("\"\""), "60");
    HXCHECK_EQ_STR(to_cbor("\"IETF\""), "6449455446");
    HXCHECK_EQ_STR(to_cbor("\"\\\"\\\\\\/\\b\\f\\n\\r\\t\""), "68225c2f080c0a0d09");
    HXCHECK_EQ_STR(to_cbor("\"\\u00fc\\u6c34\""), "65c3bce6b0b4");
    HXCHECK_EQ_STR(to_cbor("\"\\ud83d\\ude00\""), "64f09f9880");     /* a surrogate pair */
    HXCHECK_EQ_STR(to_cbor("\"\xC3\xBC\""), "62c3bc");               /* raw UTF-8 */
    HXCHECK_EQ_STR(to_cbor("[]"), "80");
    HXCHECK_EQ_STR(to_cbor("{}"), "a0");
    HXCHECK_EQ_STR(to_cbor("[1, [2, 3], [4, 5]]"), "8301820203820405");
    HXCHECK_EQ_STR(to_cbor("{\"b\": 1, \"a\": [true, false, null]}"),
                   "a2616183f5f4f6616201"); /* keys sorted */
    HXCHECK_EQ_STR(to_cbor("{\"aa\": 1, \"b\": 2}"), "a261620262616101");
    HXCHECK_EQ_STR(to_cbor("\t\n\r {\"x\":{\"y\":[]}} \n"), "a16178a1617980");
}

HXTEST(json_errors_and_positions)
{
    setup();
    HXCHECK_EQ_STR(to_cbor(""), "invalid@0");
    HXCHECK_EQ_STR(to_cbor("   "), "invalid@3");
    HXCHECK_EQ_STR(to_cbor("{\"a\":1,}"), "invalid@7");
    HXCHECK_EQ_STR(to_cbor("[1 2]"), "invalid@3");
    HXCHECK_EQ_STR(to_cbor("[1,]"), "invalid@3");
    HXCHECK_EQ_STR(to_cbor("01"), "invalid@1");
    HXCHECK_EQ_STR(to_cbor("1."), "invalid@2");
    HXCHECK_EQ_STR(to_cbor("-"), "invalid@1");
    HXCHECK_EQ_STR(to_cbor("1e"), "invalid@2");
    HXCHECK_EQ_STR(to_cbor("+1"), "invalid@0");
    HXCHECK_EQ_STR(to_cbor(".5"), "invalid@0");
    HXCHECK_EQ_STR(to_cbor("1e999"), "invalid@0");      /* no JSON number is infinite */
    HXCHECK_EQ_STR(to_cbor("tru"), "invalid@0");
    HXCHECK_EQ_STR(to_cbor("nul"), "invalid@0");
    HXCHECK_EQ_STR(to_cbor("NaN"), "invalid@0");
    HXCHECK_EQ_STR(to_cbor("\"abc"), "invalid@4");
    HXCHECK_EQ_STR(to_cbor("\"a\x01\""), "invalid@2");  /* a raw control character */
    HXCHECK_EQ_STR(to_cbor("\"\\x\""), "invalid@1");
    HXCHECK_EQ_STR(to_cbor("\"\\u12\""), "invalid@1");
    HXCHECK_EQ_STR(to_cbor("\"\\udc00\""), "invalid@1"); /* a lone low surrogate */
    HXCHECK_EQ_STR(to_cbor("\"\\ud800\""), "invalid@1"); /* a high one with no pair */
    HXCHECK_EQ_STR(to_cbor("\"\\ud800\\u0041\""), "invalid@1");
    HXCHECK_EQ_STR(to_cbor("\"\xC0\x80\""), "invalid@0"); /* raw bytes, not UTF-8 */
    HXCHECK_EQ_STR(to_cbor("{1:2}"), "invalid@1");
    HXCHECK_EQ_STR(to_cbor("{\"a\" 1}"), "invalid@5");
    HXCHECK_EQ_STR(to_cbor("{\"a\":1,\"a\":2}"), "invalid@0"); /* a key twice */
    HXCHECK_EQ_STR(to_cbor("[0, {\"x\":1, \"y\":{}, \"x\":3}]"), "invalid@4");
    HXCHECK_EQ_STR(to_cbor("1 2"), "invalid@2");
    {
        char deep[200];
        int i;
        for (i = 0; i < 33; i++)
            deep[i] = '[';
        for (i = 0; i < 33; i++)
            deep[33 + i] = ']';
        deep[66] = 0;
        HXCHECK_EQ_STR(to_cbor(deep), "invalid@32");
        deep[32] = ' ';
        deep[33] = ' '; /* 32 deep: fine */
        HXCHECK(strncmp(to_cbor(deep), "invalid", 7) != 0);
    }
}

/* ---- JSON out ------------------------------------------------------------------------ */

HXTEST(json_out)
{
    setup();
    HXCHECK_EQ_STR(to_json("00"), "0");
    HXCHECK_EQ_STR(to_json("1bffffffffffffffff"), "18446744073709551615");
    HXCHECK_EQ_STR(to_json("3b7fffffffffffffff"), "-9223372036854775808");
    HXCHECK_EQ_STR(to_json("3bffffffffffffffff"), "invalid"); /* outside the subset */
    HXCHECK_EQ_STR(to_json("29"), "-10");
    HXCHECK_EQ_STR(to_json("f93c00"), "1.0");
    HXCHECK_EQ_STR(to_json("f98000"), "-0.0");
    HXCHECK_EQ_STR(to_json("f93e00"), "1.5");
    HXCHECK_EQ_STR(to_json("fb3ff199999999999a"), "1.1");
    HXCHECK_EQ_STR(to_json("fa47c35000"), "100000.0");
    HXCHECK_EQ_STR(to_json("fb7e37e43c8800759c"), "1e+300");
    HXCHECK_EQ_STR(to_json("f90001"), "5.960464477539063e-8");
    HXCHECK_EQ_STR(to_json("fa7f7fffff"), "3.4028234663852886e+38");
    HXCHECK_EQ_STR(to_json("fbc010666666666666"), "-4.1");
    HXCHECK_EQ_STR(to_json("fb3fb999999999999a"), "0.1");
    HXCHECK_EQ_STR(to_json("fb3f50624dd2f1a9fc"), "0.001");
    HXCHECK_EQ_STR(to_json("fb3eb0c6f7a0b5ed8d"), "0.000001");
    HXCHECK_EQ_STR(to_json("fb3e7ad7f29abcaf48"), "1e-7");
    HXCHECK_EQ_STR(to_json("fb4415af1d78b58c40"), "100000000000000000000.0"); /* 1e20 */
    HXCHECK_EQ_STR(to_json("fb444b1ae4d6e2ef50"), "1e+21");
    HXCHECK_EQ_STR(to_json("fb0000000000000001"), "5e-324");
    HXCHECK_EQ_STR(to_json("fb7fefffffffffffff"), "1.7976931348623157e+308");
    HXCHECK_EQ_STR(to_json("f97c00"), "null"); /* infinity */
    HXCHECK_EQ_STR(to_json("f97e00"), "null"); /* NaN */
    HXCHECK_EQ_STR(to_json("f4"), "false");
    HXCHECK_EQ_STR(to_json("f5"), "true");
    HXCHECK_EQ_STR(to_json("f6"), "null");
    HXCHECK_EQ_STR(to_json("4401020304"), "\"AQIDBA\"");  /* base64url, no padding */
    HXCHECK_EQ_STR(to_json("43fbff00"), "\"-_8A\"");
    HXCHECK_EQ_STR(to_json("40"), "\"\"");
    HXCHECK_EQ_STR(to_json("67225c0a017fc3bc"), "\"\\\"\\\\\\n\\u0001\x7f\xC3\xBC\"");
    HXCHECK_EQ_STR(to_json("8301820203820405"), "[1,[2,3],[4,5]]");
    HXCHECK_EQ_STR(to_json("a26161016162820203"), "{\"a\":1,\"b\":[2,3]}");
    HXCHECK_EQ_STR(to_json("a0"), "{}");
    HXCHECK_EQ_STR(to_json("80"), "[]");
    HXCHECK_EQ_STR(to_json("a10102"), "invalid"); /* an integer key */
    HXCHECK_EQ_STR(to_json("c101"), "invalid");   /* a tag */
    HXCHECK_EQ_STR(to_json("0101"), "invalid");   /* two items */
    HXCHECK_EQ_STR(to_json("82"), "invalid");     /* cut short */
}

/* ---- numbers -------------------------------------------------------------------------- */

/* The shortest text that reads back: for random bit patterns, and fewer
 * digits never would. */
HXTEST(shortest_doubles, .timeout_ms = 120000)
{
    uint32_t r = 12345;
    long t;
    setup();
    for (t = 0; t < 300000; t++) {
        uint64_t u = ((uint64_t)gen_rnd(&r) << 32) | gen_rnd(&r);
        double d, back = 0;
        char buf[40], fewer[40];
        size_t n;
        if (t % 4 == 1) /* nearby values of small magnitudes too */
            u = (u & 0x800FFFFFFFFFFFFFull) | ((uint64_t)(1023 + (gen_rnd(&r) % 64) - 32) << 52);
        memcpy(&d, &u, sizeof d);
        if (d - d != 0)
            continue;
        n = hxq__dtoa(d, buf);
        HXREQUIRE(n > 0 && n < 32);
        HXREQUIRE_EQ_INT(hxq__strtod(&mem, buf, n, &back), HXQ_OK);
        if (memcmp(&back, &d, sizeof d) != 0)
            hxtests_note("%s", buf);
        HXREQUIRE(memcmp(&back, &d, sizeof d) == 0);
        /* With one significant digit fewer, even the nearest decimal
         * (printf's %.*e rounds correctly) does not read back as d. */
        {
            int digits = 0, k = 0, nonzero = 0;
            size_t i;
            for (i = 0; i < n && buf[i] != 'e'; i++) {
                if (buf[i] < '0' || buf[i] > '9')
                    continue;
                if (buf[i] != '0')
                    nonzero = 1;
                if (nonzero) {
                    k++;
                    if (buf[i] != '0')
                        digits = k; /* up to the last nonzero digit */
                }
            }
            if (digits > 1) { /* neither neighbour with one digit fewer */
                double lo, hi, step;
                int exp10;
                sprintf(fewer, "%.*e", digits - 2, d);
                lo = strtod(fewer, NULL);
                HXREQUIRE(lo != d);
                /* the other neighbour: one unit in the last kept digit away */
                exp10 = atoi(strchr(fewer, 'e') + 1) - (digits - 2);
                sprintf(fewer, "1e%d", exp10);
                step = strtod(fewer, NULL);
                hi = lo < d ? lo + step : lo - step;
                {
                    char t2[64];
                    sprintf(t2, "%.*e", digits - 2, hi);
                    HXREQUIRE(strtod(t2, NULL) != d);
                }
            }
        }
    }
}

HXTEST(numbers_ignore_the_locale)
{
    static const char *const tries[] = { "de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8",
                                         "German", "de_DE", NULL };
    const char *got = NULL;
    int i;
    char buf[40];
    double d = 0;
    setup();
    for (i = 0; tries[i] && !got; i++)
        got = setlocale(LC_NUMERIC, tries[i]);
    if (!got) {
        hxtests_note("no locale with a decimal comma here: not checked");
        return;
    }
    hxtests_note("LC_NUMERIC %s", got);
    HXCHECK_EQ_STR(to_cbor("1.5"), "f93e00");
    HXCHECK_EQ_STR(to_json("fb3ff199999999999a"), "1.1");
    HXCHECK_EQ_INT(hxq__strtod(&mem, "2.25", 4, &d), HXQ_OK);
    HXCHECK(d == 2.25);
    buf[hxq__dtoa(0.5, buf)] = 0;
    HXCHECK_EQ_STR(buf, "0.5");
    setlocale(LC_NUMERIC, "C");
}

/* ---- round trips ------------------------------------------------------------------------ */

/* Documents JSON can hold (no bytes, NaN or infinities): CBOR -> JSON ->
 * CBOR gives the same canonical bytes. */
HXTEST(round_trips, .timeout_ms = 60000)
{
    gen g;
    uint32_t seed;
    memset(&g, 0, sizeof g);
    setup();
    for (seed = 1; seed <= 20000; seed++) {
        hxq_buf c1, js, c2;
        size_t err = 0;
        gen_doc(&g, seed, seed, 0);
        hxq__buf_init(&c1, &mem);
        hxq__buf_init(&js, &mem);
        hxq__buf_init(&c2, &mem);
        HXREQUIRE_EQ_INT(hxq__cbor_canon(&mem, g.out, g.n, 32, &c1, NULL), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq__cbor_to_json(&mem, c1.p, c1.n, 32, &js), HXQ_OK);
        if (hxq__json_to_cbor(&mem, (const char *)js.p, js.n, 32, &c2, &err) != HXQ_OK ||
            c2.n != c1.n || memcmp(c1.p, c2.p, c1.n) != 0)
            hxtests_note("seed %u: %.*s", seed, (int)js.n, (const char *)js.p);
        HXREQUIRE(c2.n == c1.n && memcmp(c1.p, c2.p, c1.n) == 0);
        hxq__buf_free(&c1);
        hxq__buf_free(&js);
        hxq__buf_free(&c2);
    }
    free(g.out);
}

/* Lossy documents still print, as valid JSON. */
HXTEST(lossy_documents_print, .timeout_ms = 60000)
{
    gen g;
    uint32_t seed;
    memset(&g, 0, sizeof g);
    setup();
    for (seed = 1; seed <= 5000; seed++) {
        hxq_buf c1, js, c2;
        gen_doc(&g, seed, seed, 1);
        hxq__buf_init(&c1, &mem);
        hxq__buf_init(&js, &mem);
        hxq__buf_init(&c2, &mem);
        HXREQUIRE_EQ_INT(hxq__cbor_canon(&mem, g.out, g.n, 32, &c1, NULL), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq__cbor_to_json(&mem, c1.p, c1.n, 32, &js), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq__json_to_cbor(&mem, (const char *)js.p, js.n, 32, &c2, NULL),
                         HXQ_OK);
        hxq__buf_free(&c1);
        hxq__buf_free(&js);
        hxq__buf_free(&c2);
    }
    free(g.out);
}

/* ---- allocation failure ---------------------------------------------------------------- */

HXTEST(allocation_failure)
{
    static const char json[] =
        "{\"b\": [1, 2.5, \"three\", {\"z\": null, \"y\": [true]}], \"a\": "
        "\"long string to make the buffer grow past its first size, "
        "and then some more, and then some more again\", \"c\": "
        "1234567890123456789012345678901234567890.5e-3}";
    long fail;
    int done = 0;
    for (fail = 0; !done && fail < 1000; fail++) {
        counting c;
        hxq_allocator a = counting_allocator(&c, fail);
        hxq_mem m;
        hxq_buf cb, js;
        hxq_status s;
        HXREQUIRE_EQ_INT(hxq__mem_init(&m, &a), HXQ_OK);
        hxq__buf_init(&cb, &m);
        hxq__buf_init(&js, &m);
        s = hxq__json_to_cbor(&m, json, sizeof json - 1, 32, &cb, NULL);
        HXCHECK(s == HXQ_OK || s == HXQ_E_NOMEM);
        if (s == HXQ_OK) {
            s = hxq__cbor_to_json(&m, cb.p, cb.n, 32, &js);
            HXCHECK(s == HXQ_OK || s == HXQ_E_NOMEM);
            if (s != HXQ_OK)
                HXCHECK_EQ_UINT(js.n, 0);
        } else {
            HXCHECK_EQ_UINT(cb.n, 0);
        }
        hxq__buf_free(&cb);
        hxq__buf_free(&js);
        HXCHECK_EQ_INT(c.live, 0);
        HXCHECK_EQ_UINT(c.bytes, 0);
        done = c.failures == 0;
    }
    HXCHECK(done);
    hxtests_note("%ld allocation points", fail - 1);
}

HXTESTS_MAIN()
