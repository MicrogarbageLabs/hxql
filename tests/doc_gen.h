/*
 * doc_gen.h - random documents for the CBOR and JSON tests. One seed fixes
 * what a document holds; another fixes how it is written: head widths
 * (shortest or wider), float widths, and the order of map entries. Two
 * encodings of one document must come out of the canonical writer as the
 * same bytes.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQ_TEST_DOC_GEN_H
#define HXQ_TEST_DOC_GEN_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct gen
{
    uint32_t what, how; /* the two random streams */
    int lossy;          /* allow bytes, NaN, infinities (JSON cannot keep them) */
    uint8_t *out;
    size_t n, cap;
} gen;

static uint32_t gen_rnd(uint32_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 17;
    *s ^= *s << 5;
    return *s;
}

static void gen_put(gen *g, const void *d, size_t n)
{
    if (g->n + n > g->cap) {
        size_t cap = g->cap ? g->cap * 2 : 256;
        while (cap < g->n + n)
            cap *= 2;
        g->out = (uint8_t *)realloc(g->out, cap);
        g->cap = cap;
    }
    memcpy(g->out + g->n, d, n);
    g->n += n;
}

/* A head for major/arg: the shortest, or (by `how`) a wider one. */
static void gen_head(gen *g, uint8_t major, uint64_t arg)
{
    uint8_t h[9];
    int k, i, w;
    if (arg < 24)
        w = 0;
    else if (arg <= 0xFF)
        w = 1;
    else if (arg <= 0xFFFF)
        w = 2;
    else if (arg <= 0xFFFFFFFFu)
        w = 3;
    else
        w = 4;
    if (gen_rnd(&g->how) % 3 == 0) /* sometimes wider than needed */
        w += (int)(gen_rnd(&g->how) % (unsigned)(5 - w));
    if (w == 0) {
        h[0] = (uint8_t)((major << 5) | arg);
        gen_put(g, h, 1);
        return;
    }
    k = 1 << (w - 1);
    h[0] = (uint8_t)((major << 5) | (23 + w));
    for (i = 0; i < k; i++)
        h[1 + i] = (uint8_t)(arg >> (8 * (k - 1 - i)));
    gen_put(g, h, 1 + (size_t)k);
}

static void gen_double(gen *g, double d)
{
    uint8_t h[9];
    uint64_t u;
    int i;
    memcpy(&u, &d, sizeof u);
    h[0] = 0xFB; /* always 8 bytes: the canonical writer narrows it */
    for (i = 0; i < 8; i++)
        h[1 + i] = (uint8_t)(u >> (8 * (7 - i)));
    gen_put(g, h, 9);
}

static double gen_any_double(gen *g)
{
    static const double special[] = { 0.0, -0.0, 1.0, -1.5, 0.1, 1e300,
                                      65504.0, 5.960464477539063e-8,
                                      3.4028234663852886e+38, 100000.0,
                                      2.2250738585072014e-308, 4.9e-324 };
    uint32_t r = gen_rnd(&g->what) % 4;
    if (r == 0)
        return special[gen_rnd(&g->what) % (sizeof special / sizeof special[0])];
    if (r == 1) /* small, often exact in half or float */
        return (double)((int32_t)gen_rnd(&g->what) % 4096) / 64.0;
    for (;;) { /* any finite bit pattern */
        uint64_t u = ((uint64_t)gen_rnd(&g->what) << 32) | gen_rnd(&g->what);
        double d;
        memcpy(&d, &u, sizeof d);
        if (d - d == 0)
            return d;
    }
}

/* Random UTF-8: ASCII, two-, three- and four-byte code points. */
static size_t gen_text(gen *g, uint8_t *t, size_t max)
{
    size_t n = 0, want = gen_rnd(&g->what) % 12;
    while (want-- && n + 4 <= max) {
        uint32_t cp, r = gen_rnd(&g->what) % 6;
        if (r < 3)
            cp = 0x20 + gen_rnd(&g->what) % 0x5F;
        else if (r == 3)
            cp = gen_rnd(&g->what) % 0x20; /* control characters */
        else if (r == 4)
            cp = 0x80 + gen_rnd(&g->what) % 0x780;
        else
            cp = 0x10000 + gen_rnd(&g->what) % 0x100000;
        if (cp >= 0xD800 && cp <= 0xDFFF)
            cp = 0xFFFD;
        if (cp < 0x80) {
            t[n++] = (uint8_t)cp;
        } else if (cp < 0x800) {
            t[n++] = (uint8_t)(0xC0 | (cp >> 6));
            t[n++] = (uint8_t)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            t[n++] = (uint8_t)(0xE0 | (cp >> 12));
            t[n++] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
            t[n++] = (uint8_t)(0x80 | (cp & 0x3F));
        } else {
            t[n++] = (uint8_t)(0xF0 | (cp >> 18));
            t[n++] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
            t[n++] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
            t[n++] = (uint8_t)(0x80 | (cp & 0x3F));
        }
    }
    return n;
}

static void gen_value(gen *g, int depth)
{
    uint32_t kind = gen_rnd(&g->what) % (depth >= 4 ? 7u : 9u);
    uint8_t t[64];
    size_t n, i;
    switch (kind) {
    case 0: { /* unsigned, any size */
        uint64_t v = ((uint64_t)gen_rnd(&g->what) << 32) | gen_rnd(&g->what);
        v >>= gen_rnd(&g->what) % 64;
        gen_head(g, 0, v);
        break;
    }
    case 1: { /* negative, down to -2^63 */
        uint64_t v = ((uint64_t)gen_rnd(&g->what) << 32) | gen_rnd(&g->what);
        v >>= 1 + gen_rnd(&g->what) % 63;
        gen_head(g, 1, v);
        break;
    }
    case 2: {
        double d = gen_any_double(g);
        if (g->lossy && gen_rnd(&g->what) % 8 == 0) {
            static const uint64_t odd[] = { 0x7FF0000000000000ull,
                                            0xFFF0000000000000ull,
                                            0x7FF8000000000000ull,
                                            0x7FF0000000000001ull };
            memcpy(&d, &odd[gen_rnd(&g->what) % 4], sizeof d);
        }
        gen_double(g, d);
        break;
    }
    case 3:
        n = gen_text(g, t, sizeof t);
        gen_head(g, 3, n);
        gen_put(g, t, n);
        break;
    case 4:
        if (g->lossy) {
            n = gen_rnd(&g->what) % 9;
            for (i = 0; i < n; i++)
                t[i] = (uint8_t)gen_rnd(&g->what);
            gen_head(g, 2, n);
            gen_put(g, t, n);
            break;
        }
        /* fall through */
    case 5: {
        static const uint8_t simple[] = { 0xF4, 0xF5, 0xF6 };
        gen_put(g, &simple[gen_rnd(&g->what) % 3], 1);
        break;
    }
    case 6:
        gen_head(g, 3, 0);
        break;
    case 7: { /* array */
        n = gen_rnd(&g->what) % 5;
        gen_head(g, 4, n);
        for (i = 0; i < n; i++)
            gen_value(g, depth + 1);
        break;
    }
    default: { /* map: entries written apart, then in a `how` order */
        gen sub[6];
        size_t order[6], k;
        n = gen_rnd(&g->what) % 6;
        gen_head(g, 5, n);
        for (i = 0; i < n; i++) {
            uint8_t key[80];
            size_t kl;
            sub[i] = *g;
            sub[i].out = NULL;
            sub[i].n = sub[i].cap = 0;
            kl = (size_t)sprintf((char *)key, "k%u", (unsigned)i); /* unique */
            kl += gen_text(&sub[i], key + kl, sizeof key - kl);
            gen_head(&sub[i], 3, kl);
            gen_put(&sub[i], key, kl);
            gen_value(&sub[i], depth + 1);
            g->what = sub[i].what;
            g->how = sub[i].how;
            order[i] = i;
        }
        for (i = n; i > 1; i--) { /* shuffle by `how` */
            size_t j = gen_rnd(&g->how) % i, tmp = order[i - 1];
            order[i - 1] = order[j];
            order[j] = tmp;
        }
        for (k = 0; k < n; k++) {
            gen_put(g, sub[order[k]].out, sub[order[k]].n);
            free(sub[order[k]].out);
        }
        break;
    }
    }
}

/* A document: a map {"a": ..., "b": ...} (as collections will want),
 * its two entries in a `how` order, into g->out. */
static void gen_doc(gen *g, uint32_t what, uint32_t how, int lossy)
{
    static const uint8_t ka[] = { 0x61, 'a' }, kb[] = { 0x61, 'b' };
    gen va = *g, vb;
    g->what = what ? what : 1;
    g->how = how ? how : 1;
    g->lossy = lossy;
    g->n = 0;
    gen_head(g, 5, 2);
    va = *g; /* a's value, then b's: always drawn in that order */
    va.out = NULL;
    va.n = va.cap = 0;
    gen_value(&va, 1);
    vb = va;
    vb.out = NULL;
    vb.n = vb.cap = 0;
    gen_value(&vb, 1);
    g->what = vb.what;
    g->how = vb.how;
    if (gen_rnd(&g->how) % 2) {
        gen_put(g, ka, 2);
        gen_put(g, va.out, va.n);
        gen_put(g, kb, 2);
        gen_put(g, vb.out, vb.n);
    } else {
        gen_put(g, kb, 2);
        gen_put(g, vb.out, vb.n);
        gen_put(g, ka, 2);
        gen_put(g, va.out, va.n);
    }
    free(va.out);
    free(vb.out);
}

#endif /* HXQ_TEST_DOC_GEN_H */
