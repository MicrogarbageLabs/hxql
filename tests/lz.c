/*
 * lz: the value codec of format 5.0 (src/hxq_lz.c). Round trips of random,
 * repetitive and structured data of every length up to 70 KiB, pinned
 * streams, and a decoder that never reads or writes out of bounds on
 * truncated, garbled and hostile streams (the sanitizers watch).
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "hxq_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t table[HXQ_LZ_TABLE];
static uint32_t rng = 1;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

/* A source over memory, pulled in chunks as the store's is. */
typedef struct mem_src
{
    const uint8_t *p;
    size_t n, at;
} mem_src;

static hxq_status mem_fill(void *ctx, uint8_t *buf, size_t n)
{
    mem_src *m = (mem_src *)ctx;
    if (n > m->n - m->at)
        return HXQ_E_IO;
    memcpy(buf, m->p + m->at, n);
    m->at += n;
    return HXQ_OK;
}

static hxq_status decode(const uint8_t *in, size_t n, uint8_t *out, size_t out_len)
{
    hxq__lz_src src;
    mem_src m;
    m.p = in;
    m.n = n;
    m.at = 0;
    memset(&src, 0, sizeof src);
    src.fill = mem_fill;
    src.ctx = &m;
    src.left = n;
    return hxq__lz_decode(&src, out, out_len);
}

/* Data of some kind: 0 random, 1 one byte repeated, 2 a short pattern
 * repeated, 3 text-like (words from a small vocabulary), 4 runs and noise. */
static void make(uint8_t *p, size_t n, int kind)
{
    static const char *const words[] = { "the ", "store ", "keeps ", "a ", "log ",
                                         "of ", "records, ", "values ", "and ", "keys\n" };
    size_t i = 0;
    while (i < n) {
        switch (kind) {
        case 0:
            p[i++] = (uint8_t)rnd();
            break;
        case 1:
            p[i++] = 'x';
            break;
        case 2:
            p[i] = (uint8_t)("abcab12"[i % 7]);
            i++;
            break;
        case 3: {
            const char *w = words[rnd() % 10];
            while (*w && i < n)
                p[i++] = (uint8_t)*w++;
            break;
        }
        default: {
            size_t run = 1 + rnd() % 40;
            uint8_t b = (uint8_t)rnd();
            while (run-- && i < n)
                p[i++] = rnd() % 8 ? b : (uint8_t)rnd();
            break;
        }
        }
    }
}

static uint8_t in_buf[80000], out_buf[90000], back[80000];

/* in round trips; returns the stream's size (or n + 1 if it did not fit). */
static size_t round_trip(const uint8_t *in, size_t n)
{
    size_t got = 0;
    int r = hxq__lz_encode(table, in, n, out_buf, sizeof out_buf, &got);
    HXREQUIRE_EQ_INT(r, 0);
    memset(back, 0xEE, n + 1);
    HXREQUIRE_EQ_INT(decode(out_buf, got, back, n), HXQ_OK);
    HXREQUIRE(n == 0 || memcmp(back, in, n) == 0);
    HXREQUIRE_EQ_UINT(back[n], 0xEE); /* not a byte past */
    return got;
}

HXTEST(round_trips_of_every_kind_and_length, .timeout_ms = 120000)
{
    int kind;
    size_t n;
    for (kind = 0; kind < 5; kind++) {
        size_t total_in = 0, total_out = 0;
        for (n = 0; n <= 70000; n += n < 300 ? 1 : n < 5000 ? 37 : 997) {
            make(in_buf, n, kind);
            total_in += n;
            total_out += round_trip(in_buf, n);
        }
        hxtests_note("kind %d: %lu bytes to %lu", kind, (unsigned long)total_in,
                     (unsigned long)total_out);
        if (kind == 1 || kind == 2)
            HXCHECK(total_out * 50 < total_in); /* repetition: almost nothing */
        if (kind == 3)
            HXCHECK(total_out * 2 < total_in); /* text: well under half */
        if (kind == 0)
            HXCHECK(total_out < total_in + total_in / 64 + 70000); /* noise: about as is */
    }
}

/* Matches far back (near 65535) and just past it, long runs, long literals. */
HXTEST(edges)
{
    size_t n = 70000, got;
    make(in_buf, n, 0);
    memcpy(in_buf + 65535 + 100, in_buf + 100, 200); /* exactly 65535 back */
    memcpy(in_buf + 65536 + 500, in_buf + 500, 200); /* one past: not a match */
    round_trip(in_buf, n);
    memset(in_buf, 'q', n); /* one long run */
    got = round_trip(in_buf, n);
    HXCHECK(got < 300);
    make(in_buf, 300, 0); /* literals of every length around 15 and 270 */
    for (n = 0; n < 300; n++)
        round_trip(in_buf, n);
    /* a cap too small: -1, and nothing past it written */
    make(in_buf, 1000, 0);
    memset(out_buf, 0xAB, 1100);
    HXCHECK_EQ_INT(hxq__lz_encode(table, in_buf, 1000, out_buf, 500, &got), -1);
    HXCHECK_EQ_UINT(out_buf[500], 0xAB);
}

/* A match exactly 65535 back is taken; 65536 back cannot be (an offset is
 * 16 bits). Built so that the table still holds the far position: a
 * pattern, one long run of a single byte (whose windows all hash alike),
 * and the pattern again. */
HXTEST(the_farthest_match)
{
    size_t gap;
    for (gap = 65535; gap <= 65536; gap++) {
        size_t n = 500 + gap + 600, i, got;
        uint32_t t[HXQ_LZ_TABLE];
        memset(t, 0, sizeof t);
        make(in_buf, 500, 0);
        for (i = 0; i < 20; i++)
            in_buf[500 + i] = (uint8_t)("0123456789ABCDEFGHIJ"[i]);
        memset(in_buf + 520, 0xB7, gap - 20);
        memcpy(in_buf + 500 + gap, in_buf + 500, 20);
        make(in_buf + 520 + gap, n - 520 - gap, 0);
        HXREQUIRE_EQ_INT(hxq__lz_encode(t, in_buf, n, out_buf, sizeof out_buf, &got), 0);
        memset(back, 0, n);
        HXREQUIRE_EQ_INT(decode(out_buf, got, back, n), HXQ_OK);
        HXCHECK(memcmp(back, in_buf, n) == 0);
    }
}

/* The stream's bytes, pinned (docs/FORMAT.md shows them). */
HXTEST(pinned_streams)
{
    static const uint8_t abc[] = { 0x60, 'a', 'b', 'c', 'a', 'b', 'c' }; /* (too short) */
    static const uint8_t rep[] = {
        0x3F, 'a', 'b', 'c', 0x03, 0x00, 0x0D, /* 3 literals, then 32 from 3 back */
        0x00                                    /* the last run: nothing */
    };
    uint32_t t[HXQ_LZ_TABLE];
    uint8_t out[64], back2[64];
    size_t got = 0;
    memset(t, 0, sizeof t);
    HXREQUIRE_EQ_INT(hxq__lz_encode(t, (const uint8_t *)"abcabc", 6, out, sizeof out, &got), 0);
    HXCHECK_EQ_UINT(got, sizeof abc);
    HXCHECK_EQ_MEM(out, abc, sizeof abc);
    memset(t, 0, sizeof t);
    memset(back2, 0, sizeof back2);
    {
        uint8_t in[35];
        size_t i;
        for (i = 0; i < 35; i++)
            in[i] = (uint8_t)"abc"[i % 3];
        HXREQUIRE_EQ_INT(hxq__lz_encode(t, in, 35, out, sizeof out, &got), 0);
        HXCHECK_EQ_UINT(got, sizeof rep);
        HXCHECK_EQ_MEM(out, rep, sizeof rep);
        HXREQUIRE_EQ_INT(decode(rep, sizeof rep, back2, 35), HXQ_OK);
        HXCHECK_EQ_MEM(back2, in, 35);
    }
}

/* Streams that are not: an offset before the output's start, or 0;
 * lengths past the output; a stream that ends early or goes on past it;
 * a length that would overflow. HXQ_E_CORRUPT, and nothing out of bounds. */
HXTEST(bad_streams)
{
    static const uint8_t off0[] = { 0x10, 'a', 0x00, 0x00, 0x00 };
    static const uint8_t before[] = { 0x10, 'a', 0x02, 0x00, 0x00 };
    static const uint8_t lit_long[] = { 0x50, 'a', 'b' };      /* 5 literals, 2 given */
    static const uint8_t too_much[] = { 0x30, 'a', 'b', 'c' }; /* 3, for an output of 2 */
    static const uint8_t short_out[] = { 0x10, 'a' };          /* 1, for an output of 2 */
    static const uint8_t no_offset[] = { 0x10, 'a', 0x01 };
    static const uint8_t huge[] = { 0xF0, 255, 255, 255, 255, 255, 255, 255, 255 };
    static const uint8_t match_long[] = { 0x1F, 'a', 0x01, 0x00, 255, 255, 3 };
    uint8_t out[8];
    HXCHECK_EQ_INT(decode(off0, sizeof off0, out, 6), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(decode(before, sizeof before, out, 6), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(decode(lit_long, sizeof lit_long, out, 5), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(decode(too_much, sizeof too_much, out, 2), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(decode(short_out, sizeof short_out, out, 2), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(decode(no_offset, sizeof no_offset, out, 6), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(decode(huge, sizeof huge, out, 8), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(decode(match_long, sizeof match_long, out, 8), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(decode(NULL, 0, out, 0), HXQ_E_CORRUPT); /* not even a token */
}

/* Real streams, cut short, with bits flipped, or noise: whatever the
 * decoder says, it stays in bounds (an output exactly as long as it
 * claims, watched by the sanitizers through a heap block that size). */
HXTEST(fuzzed_streams, .timeout_ms = 120000)
{
    int t;
    int bad = 0, good = 0;
    for (t = 0; t < 20000; t++) {
        size_t n = rnd() % 3000, got = 0, cut;
        uint8_t *exact;
        hxq_status s;
        make(in_buf, n, (int)(rnd() % 5));
        HXREQUIRE_EQ_INT(hxq__lz_encode(table, in_buf, n, out_buf, sizeof out_buf, &got), 0);
        switch (rnd() % 4) {
        case 0: /* cut short */
            cut = got ? rnd() % got : 0;
            got = cut;
            break;
        case 1: { /* bits flipped */
            int f = 1 + (int)(rnd() % 4);
            while (f-- && got)
                out_buf[rnd() % got] ^= (uint8_t)(1u << (rnd() % 8));
            break;
        }
        case 2: { /* noise */
            size_t i;
            got = rnd() % 200;
            for (i = 0; i < got; i++)
                out_buf[i] = (uint8_t)rnd();
            break;
        }
        default: /* a wrong output length */
            n = n ? n - 1 - rnd() % n + rnd() % 3 : 1;
            break;
        }
        exact = (uint8_t *)malloc(n ? n : 1);
        HXREQUIRE(exact != NULL);
        s = decode(out_buf, got, exact, n);
        HXREQUIRE(s == HXQ_OK || s == HXQ_E_CORRUPT);
        if (s == HXQ_OK)
            good++;
        else
            bad++;
        free(exact);
    }
    hxtests_note("%d decoded, %d refused", good, bad);
    HXCHECK(bad > 10000);
}

HXTESTS_MAIN()
