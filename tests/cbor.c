/*
 * cbor: the documents layer's CBOR subset (hxq_cbor.c): RFC 8949's
 * Appendix A examples (each accepted one written canonically, each outside
 * the subset refused), the deterministic rules, limits, UTF-8, every cut
 * and bit flip of valid documents, random documents in two encodings
 * giving one canonical form, field paths, and allocation failures.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxq_doc_internal.h"
#include "test_alloc.h"
#include "doc_gen.h"

#include <stdio.h>
#include <string.h>

/* ---- helpers ------------------------------------------------------------------ */

static hxq_mem mem;

static void setup(void)
{
    HXREQUIRE_EQ_INT(hxq__mem_init(&mem, NULL), HXQ_OK);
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

static const char *hex(const uint8_t *p, size_t n)
{
    static char s[4096];
    size_t i;
    for (i = 0; i < n && 2 * i + 2 < sizeof s; i++)
        sprintf(s + 2 * i, "%02x", p[i]);
    s[2 * i] = 0;
    return s;
}

/* The canonical form of hex input, as hex; "invalid" if refused. */
static const char *canon_hex(const char *in)
{
    static char res[4096];
    uint8_t b[1024];
    size_t n = unhex(in, b);
    hxq_buf out;
    hxq_status s;
    hxq__buf_init(&out, &mem);
    s = hxq__cbor_canon(&mem, b, n, HXQ_DOC_MAX_DEPTH, &out, NULL);
    if (s == HXQ_OK)
        snprintf(res, sizeof res, "%s", hex(out.p, out.n));
    else
        snprintf(res, sizeof res, s == HXQ_E_INVALID ? "invalid" : "error %d", (int)s);
    hxq__buf_free(&out);
    return res;
}

/* ---- RFC 8949 Appendix A ------------------------------------------------------------ */

HXTEST(rfc8949_examples_in_the_subset)
{
    /* { input, its canonical form } */
    static const char *const v[][2] = {
        { "00", "00" }, { "01", "01" }, { "0a", "0a" }, { "17", "17" },
        { "1818", "1818" }, { "1819", "1819" }, { "1864", "1864" },
        { "1903e8", "1903e8" }, { "1a000f4240", "1a000f4240" },
        { "1b000000e8d4a51000", "1b000000e8d4a51000" },
        { "1bffffffffffffffff", "1bffffffffffffffff" },
        { "20", "20" }, { "29", "29" }, { "3863", "3863" }, { "3903e7", "3903e7" },
        { "f90000", "f90000" }, { "f98000", "f98000" }, { "f93c00", "f93c00" },
        { "fb3ff199999999999a", "fb3ff199999999999a" }, { "f93e00", "f93e00" },
        { "f97bff", "f97bff" }, { "fa47c35000", "fa47c35000" },
        { "fa7f7fffff", "fa7f7fffff" }, { "fb7e37e43c8800759c", "fb7e37e43c8800759c" },
        { "f90001", "f90001" }, { "f90400", "f90400" }, { "f9c400", "f9c400" },
        { "fbc010666666666666", "fbc010666666666666" },
        { "f97c00", "f97c00" }, { "f97e00", "f97e00" }, { "f9fc00", "f9fc00" },
        /* the same values, wider than needed: written shortest */
        { "fa7f800000", "f97c00" }, { "fa7fc00000", "f97e00" }, { "faff800000", "f9fc00" },
        { "fb7ff0000000000000", "f97c00" }, { "fb7ff8000000000000", "f97e00" },
        { "fbfff0000000000000", "f9fc00" },
        { "f4", "f4" }, { "f5", "f5" }, { "f6", "f6" },
        { "40", "40" }, { "4401020304", "4401020304" }, { "60", "60" },
        { "6161", "6161" }, { "6449455446", "6449455446" }, { "62225c", "62225c" },
        { "62c3bc", "62c3bc" }, { "63e6b0b4", "63e6b0b4" }, { "64f0908591", "64f0908591" },
        { "80", "80" }, { "83010203", "83010203" },
        { "8301820203820405", "8301820203820405" },
        { "98190102030405060708090a0b0c0d0e0f101112131415161718181819",
          "98190102030405060708090a0b0c0d0e0f101112131415161718181819" },
        { "a0", "a0" }, { "a26161016162820203", "a26161016162820203" },
        { "826161a161626163", "826161a161626163" },
        { "a56161614161626142616361436164614461656145",
          "a56161614161626142616361436164614461656145" },
    };
    size_t i;
    setup();
    for (i = 0; i < sizeof v / sizeof v[0]; i++) {
        const char *got = canon_hex(v[i][0]);
        if (strcmp(got, v[i][1]) != 0)
            hxtests_note("input %s", v[i][0]);
        HXCHECK_EQ_STR(got, v[i][1]);
    }
}

HXTEST(rfc8949_examples_outside_the_subset)
{
    static const char *const v[] = {
        "c249010000000000000000",   /* tag 2: bignum */
        "3bffffffffffffffff",       /* -2^64: below int64 */
        "c349010000000000000000",   /* tag 3 */
        "f7", "f0", "f8ff",         /* undefined, simple(16), simple(255) */
        "c074323031332d30332d32315432303a30343a30305a", /* tag 0 */
        "c11a514b67b0", "c1fb41d452d9ec200000", "d74401020304", "d818456449455446",
        "d82076687474703a2f2f7777772e6578616d706c652e636f6d",
        "a201020304",               /* integer map keys */
        "5f42010243030405ff", "7f657374726561646d696e67ff", "9fff",
        "9f018202039f0405ffff", "9f01820203820405ff", "83018202039f0405ff",
        "83019f0203ff820405",
        "9f0102030405060708090a0b0c0d0e0f101112131415161718181819ff",
        "bf61610161629f0203ffff", "826161bf61626163ff", "bf6346756ef563416d7421ff",
    };
    size_t i;
    setup();
    for (i = 0; i < sizeof v / sizeof v[0]; i++) {
        if (strcmp(canon_hex(v[i]), "invalid") != 0)
            hxtests_note("input %s", v[i]);
        HXCHECK_EQ_STR(canon_hex(v[i]), "invalid");
    }
}

/* ---- the deterministic rules ------------------------------------------------------------ */

HXTEST(canonical_form)
{
    setup();
    /* shortest heads */
    HXCHECK_EQ_STR(canon_hex("1801"), "01");
    HXCHECK_EQ_STR(canon_hex("190001"), "01");
    HXCHECK_EQ_STR(canon_hex("1b0000000000000018"), "1818");
    HXCHECK_EQ_STR(canon_hex("3800"), "20");
    HXCHECK_EQ_STR(canon_hex("7800"), "60");
    HXCHECK_EQ_STR(canon_hex("590002abcd"), "42abcd");
    HXCHECK_EQ_STR(canon_hex("9a00000001f6"), "81f6");
    /* keys by encoded bytes: "b" (6162) before "aa" (626161) */
    HXCHECK_EQ_STR(canon_hex("a2616201616102"), "a2616102616201");
    HXCHECK_EQ_STR(canon_hex("a262616101616202"), "a261620262616101");
    /* nested maps too */
    HXCHECK_EQ_STR(canon_hex("81a2617a0161790f"), "81a261790f617a01");
    /* floats: the shortest exact width */
    HXCHECK_EQ_STR(canon_hex("fb3ff0000000000000"), "f93c00");          /* 1.0 */
    HXCHECK_EQ_STR(canon_hex("fb40f86a0000000000"), "fa47c35000");      /* 100000.0 */
    HXCHECK_EQ_STR(canon_hex("fb3e70000000000000"), "f90001");          /* 2^-24 */
    HXCHECK_EQ_STR(canon_hex("fb3e60000000000000"), "fa33000000");      /* 2^-25 */
    HXCHECK_EQ_STR(canon_hex("fb0000000000000001"), "fb0000000000000001"); /* 2^-1074 */
    HXCHECK_EQ_STR(canon_hex("fb36a0000000000000"), "fa00000001");      /* 2^-149 */
    HXCHECK_EQ_STR(canon_hex("fb47efffffe0000000"), "fa7f7fffff");      /* FLT_MAX */
    HXCHECK_EQ_STR(canon_hex("fb47effffff0000000"), "fb47effffff0000000");
    HXCHECK_EQ_STR(canon_hex("fa7fc00001"), "f97e00");                  /* any NaN */
    HXCHECK_EQ_STR(canon_hex("f9fe00"), "f97e00");
    HXCHECK_EQ_STR(canon_hex("f97e01"), "f97e00");
    /* duplicate keys, also when written differently */
    HXCHECK_EQ_STR(canon_hex("a2616101616102"), "invalid");
    HXCHECK_EQ_STR(canon_hex("a261610178016102"), "invalid");
    /* one item, all of it */
    HXCHECK_EQ_STR(canon_hex("0101"), "invalid");
    HXCHECK_EQ_STR(canon_hex(""), "invalid");
}

HXTEST(depth_limit)
{
    hxq_buf out;
    size_t err = 0;
    int i, d;
    setup();
    for (d = 1; d <= 34; d++) { /* {"k": [{"k": [... null]}]}, d deep */
        {
            uint8_t doc[200];
            size_t n = 0;
            hxq_status s;
            for (i = 0; i < d; i++) {
                if (i % 2 == 0) {
                    doc[n++] = 0xA1;
                    doc[n++] = 0x61;
                    doc[n++] = 'k';
                } else {
                    doc[n++] = 0x81;
                }
            }
            doc[n++] = 0xF6;
            hxq__buf_init(&out, &mem);
            s = hxq__cbor_canon(&mem, doc, n, 32, &out, &err);
            HXCHECK_EQ_INT(s, d <= 32 ? HXQ_OK : HXQ_E_INVALID);
            if (s == HXQ_OK)
                HXCHECK_EQ_MEM(out.p, doc, n);
            hxq__buf_free(&out);
        }
    }
}

HXTEST(text_is_strict_utf8)
{
    setup();
    HXCHECK_EQ_STR(canon_hex("62c3bc"), "62c3bc");
    HXCHECK_EQ_STR(canon_hex("62c080"), "invalid");     /* overlong NUL */
    HXCHECK_EQ_STR(canon_hex("63e08080"), "invalid");   /* overlong */
    HXCHECK_EQ_STR(canon_hex("63eda080"), "invalid");   /* a surrogate */
    HXCHECK_EQ_STR(canon_hex("64f4908080"), "invalid"); /* past U+10FFFF */
    HXCHECK_EQ_STR(canon_hex("61ff"), "invalid");
    HXCHECK_EQ_STR(canon_hex("62c3"), "invalid");       /* cut */
    HXCHECK_EQ_STR(canon_hex("6280bc"), "invalid");     /* a lone continuation */
    HXCHECK_EQ_STR(canon_hex("42c080"), "42c080");      /* bytes are bytes */
    {
        uint8_t b[] = { 0x82, 0x61, 'a', 0x63, 'x', 0xED, 0xA0 };
        hxq_buf out;
        size_t err = 0;
        hxq__buf_init(&out, &mem);
        HXCHECK_EQ_INT(hxq__cbor_canon(&mem, b, sizeof b, 32, &out, &err), HXQ_E_INVALID);
        HXCHECK_EQ_UINT(err, 5); /* the first bad byte of the text (ED) */
        HXCHECK_EQ_UINT(out.n, 0);
        hxq__buf_free(&out);
    }
}

/* ---- damaged input ------------------------------------------------------------------- */

static const char *const samples[] = {
    "a3616101616282f93e00a1616381fb3ff199999999999a61648318641a000f424001",
    "a26161a2617882f5f461796449455446616283f6406362c3bc",
    "a1616b9a0000000201390100",
};

HXTEST(every_cut_and_bit_flip)
{
    uint8_t doc[256], bad[256];
    size_t n, i, k;
    int bit;
    hxq_buf out, again;
    setup();
    for (k = 0; k < sizeof samples / sizeof samples[0]; k++) {
        n = unhex(samples[k], doc);
        hxq__buf_init(&out, &mem);
        HXREQUIRE_EQ_INT(hxq__cbor_canon(&mem, doc, n, 32, &out, NULL), HXQ_OK);
        hxq__buf_free(&out);
        for (i = 0; i < n; i++) { /* every cut is refused */
            hxq__buf_init(&out, &mem);
            HXCHECK_EQ_INT(hxq__cbor_canon(&mem, doc, i, 32, &out, NULL), HXQ_E_INVALID);
            HXCHECK_EQ_UINT(out.n, 0);
            hxq__buf_free(&out);
        }
        for (i = 0; i < n; i++) /* every flip: refused, or canonical output */
            for (bit = 0; bit < 8; bit++) {
                hxq_status s;
                memcpy(bad, doc, n);
                bad[i] ^= (uint8_t)(1u << bit);
                hxq__buf_init(&out, &mem);
                s = hxq__cbor_canon(&mem, bad, n, 32, &out, NULL);
                HXCHECK(s == HXQ_OK || s == HXQ_E_INVALID);
                if (s == HXQ_OK) { /* then it is canonical: a fixed point */
                    hxq__buf_init(&again, &mem);
                    HXCHECK_EQ_INT(hxq__cbor_canon(&mem, out.p, out.n, 32, &again, NULL),
                                   HXQ_OK);
                    HXCHECK_EQ_UINT(again.n, out.n);
                    HXCHECK(again.n == out.n && memcmp(again.p, out.p, out.n) == 0);
                    hxq__buf_free(&again);
                }
                hxq__buf_free(&out);
            }
    }
}

/* Random bytes: never a crash or a leak (ASan); accepted means canonical. */
HXTEST(random_bytes, .timeout_ms = 60000)
{
    uint32_t r = 7;
    uint8_t b[64];
    int t;
    size_t i, n;
    setup();
    for (t = 0; t < 200000; t++) {
        hxq_buf out;
        n = gen_rnd(&r) % sizeof b;
        for (i = 0; i < n; i++)
            b[i] = (uint8_t)gen_rnd(&r);
        if (n && gen_rnd(&r) % 2)
            b[0] = (uint8_t)(0xA0 | (gen_rnd(&r) % 4)); /* often a small map */
        hxq__buf_init(&out, &mem);
        if (hxq__cbor_canon(&mem, b, n, 32, &out, NULL) == HXQ_OK) {
            hxq_buf again;
            hxq__buf_init(&again, &mem);
            HXREQUIRE_EQ_INT(hxq__cbor_canon(&mem, out.p, out.n, 32, &again, NULL), HXQ_OK);
            HXREQUIRE(again.n == out.n && memcmp(again.p, out.p, out.n) == 0);
            hxq__buf_free(&again);
        }
        hxq__buf_free(&out);
    }
}

/* ---- random documents: two encodings, one canonical form ---------------------------- */

HXTEST(two_encodings_one_canonical_form, .timeout_ms = 60000)
{
    gen g1, g2;
    uint32_t seed;
    memset(&g1, 0, sizeof g1);
    memset(&g2, 0, sizeof g2);
    setup();
    for (seed = 1; seed <= 20000; seed++) {
        hxq_buf a, b;
        size_t sz = 0;
        gen_doc(&g1, seed, seed * 7919u, 1);
        gen_doc(&g2, seed, seed * 104729u + 1, 1);
        hxq__buf_init(&a, &mem);
        hxq__buf_init(&b, &mem);
        if (hxq__cbor_canon(&mem, g1.out, g1.n, 32, &a, NULL) != HXQ_OK)
            hxtests_note("seed %u: %s", seed, hex(g1.out, g1.n));
        HXREQUIRE_EQ_INT(hxq__cbor_canon(&mem, g2.out, g2.n, 32, &b, NULL), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq__cbor_canon(&mem, g1.out, g1.n, 32, &a, NULL) == HXQ_OK, 1);
        /* (a holds the canonical form twice now: compare the first) */
        HXREQUIRE_EQ_UINT(a.n, 2 * b.n);
        HXREQUIRE(memcmp(a.p, b.p, b.n) == 0);
        HXREQUIRE_EQ_INT(hxq__cbor_size(b.p, b.n, 32, &sz), HXQ_OK);
        HXREQUIRE_EQ_UINT(sz, b.n);
        hxq__buf_free(&a);
        hxq__buf_free(&b);
    }
    free(g1.out);
    free(g2.out);
}

/* ---- paths ------------------------------------------------------------------------------- */

static hxq_status parse(const char *t, hxq_path **p, size_t *err)
{
    return hxq__path_parse(&mem, t, strlen(t), p, err);
}

HXTEST(path_syntax)
{
    hxq_path *p = NULL;
    size_t err = 99;
    static const struct { const char *text; size_t err; } bad[] = {
        { "", 0 }, { ".", 0 }, { "a.", 2 }, { "a..b", 2 }, { "a b", 1 },
        { "[", 1 }, { "[]", 1 }, { "[01]", 1 }, { "[1", 2 }, { "[4294967296]", 10 },
        { "a[x]", 2 }, { "\"abc", 4 }, { "\"a\\x\"", 2 }, { "a.\"b", 4 },
        { "a]", 1 },
    };
    size_t i;
    setup();

    HXREQUIRE_EQ_INT(parse("a.b_c.$d-e", &p, &err), HXQ_OK);
    HXCHECK_EQ_UINT(p->nseg, 3);
    HXCHECK(p->seg[1].len == 3 && memcmp(p->seg[1].name, "b_c", 3) == 0);
    hxq__path_free(&mem, p);

    HXREQUIRE_EQ_INT(parse("items[2][0].\"odd.na\\\"me\"[4294967295]", &p, &err), HXQ_OK);
    HXCHECK_EQ_UINT(p->nseg, 5);
    HXCHECK(p->seg[1].name == NULL && p->seg[1].index == 2);
    HXCHECK(p->seg[2].name == NULL && p->seg[2].index == 0);
    HXCHECK(p->seg[3].len == 9 && memcmp(p->seg[3].name, "odd.na\"me", 9) == 0);
    HXCHECK_EQ_UINT(p->seg[4].index, 4294967295u);
    hxq__path_free(&mem, p);

    HXREQUIRE_EQ_INT(parse("[0].a", &p, &err), HXQ_OK);
    HXCHECK_EQ_UINT(p->nseg, 2);
    hxq__path_free(&mem, p);
    HXREQUIRE_EQ_INT(parse("\"\"", &p, &err), HXQ_OK); /* the empty key */
    HXCHECK_EQ_UINT(p->seg[0].len, 0);
    hxq__path_free(&mem, p);
    HXREQUIRE_EQ_INT(parse("caf\xC3\xA9", &p, &err), HXQ_OK);
    hxq__path_free(&mem, p);

    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        p = (hxq_path *)&p;
        err = 99;
        HXCHECK_EQ_INT(parse(bad[i].text, &p, &err), HXQ_E_INVALID);
        HXCHECK(p == NULL);
        if (err != bad[i].err)
            hxtests_note("path '%s'", bad[i].text);
        HXCHECK_EQ_UINT(err, bad[i].err);
    }
    HXCHECK_EQ_INT(parse("caf\xC3", &p, &err), HXQ_E_INVALID); /* not UTF-8 */
}

HXTEST(find_by_path)
{
    /* {"a": {"x": [true, false], "y": "IETF"}, "b": [null, h'', "ü"],
     *  "odd.name": {"": 7}} */
    uint8_t raw[128], doc[128];
    hxq_buf out;
    size_t n, at, sz;
    hxq_path *p;
    setup();
    n = unhex("a36161a2617882f5f461796449455446616283f640"
              "62c3bc686f64642e6e616d65a16007", raw);
    hxq__buf_init(&out, &mem);
    HXREQUIRE_EQ_INT(hxq__cbor_canon(&mem, raw, n, 32, &out, NULL), HXQ_OK);
    n = out.n;
    memcpy(doc, out.p, n);
    hxq__buf_free(&out);

#define FIND(path, want_hex)                                                    \
    do {                                                                        \
        HXREQUIRE_EQ_INT(parse(path, &p, NULL), HXQ_OK);                        \
        HXCHECK_EQ_INT(hxq__cbor_find(doc, n, p, &at, &sz), HXQ_OK);            \
        HXCHECK_EQ_STR(hex(doc + at, sz), want_hex);                            \
        hxq__path_free(&mem, p);                                                \
    } while (0)
#define MISSING(path)                                                           \
    do {                                                                        \
        HXREQUIRE_EQ_INT(parse(path, &p, NULL), HXQ_OK);                        \
        HXCHECK_EQ_INT(hxq__cbor_find(doc, n, p, &at, &sz), HXQ_NOT_FOUND);     \
        hxq__path_free(&mem, p);                                                \
    } while (0)

    FIND("a.x[1]", "f4");
    FIND("a.y", "6449455446");
    FIND("a.x", "82f5f4");
    FIND("b[2]", "62c3bc");
    FIND("b[1]", "40");
    FIND("\"odd.name\".\"\"", "07");
    MISSING("c");
    MISSING("a.z");
    MISSING("a.x[2]");
    MISSING("a[0]");        /* a is a map, not an array */
    MISSING("b.x");         /* b is an array */
    MISSING("a.y.z");       /* y is text */
    MISSING("[0]");
#undef FIND
#undef MISSING
}

/* ---- allocation failure -------------------------------------------------------------------- */

HXTEST(allocation_failure)
{
    uint8_t doc[256];
    size_t n = unhex("a3616a83a2617a01617902f6f5616281a2616201616102616b6449455446", doc);
    long fail;
    int done = 0;
    for (fail = 0; !done && fail < 1000; fail++) {
        counting c;
        hxq_allocator a = counting_allocator(&c, fail);
        hxq_mem m;
        hxq_buf out;
        hxq_path *p = NULL;
        hxq_status s;
        HXREQUIRE_EQ_INT(hxq__mem_init(&m, &a), HXQ_OK);
        hxq__buf_init(&out, &m);
        s = hxq__cbor_canon(&m, doc, n, 32, &out, NULL);
        HXCHECK(s == HXQ_OK || s == HXQ_E_NOMEM);
        if (s != HXQ_OK)
            HXCHECK_EQ_UINT(out.n, 0);
        hxq__buf_free(&out);
        s = hxq__path_parse(&m, "a.b[3]", 6, &p, NULL);
        HXCHECK(s == HXQ_OK || s == HXQ_E_NOMEM);
        hxq__path_free(&m, p);
        HXCHECK_EQ_INT(c.live, 0);
        HXCHECK_EQ_UINT(c.bytes, 0);
        done = c.failures == 0;
    }
    HXCHECK(done);
    hxtests_note("%ld allocation points", fail - 1);
}

HXTESTS_MAIN()
