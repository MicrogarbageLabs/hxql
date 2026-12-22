/*
 * hxq_lz.c - the value codec of format 5.0 (docs/FORMAT.md, Compressed
 * values): an LZ77 block format in the style of LZ4.
 *
 * A stream is a sequence of runs. A run is a token byte, its high nibble
 * the literal count and its low nibble the match length minus 4 (15 in
 * either: more length bytes follow, each adding its value, until one
 * below 255), then the literals, then the match: a 2-byte little-endian
 * offset back from the current end of the output (1 to 65535, never
 * before its start), then the match length's extra bytes. The last run
 * stops after its literals: the stream ends there.
 *
 * The decoder needs no memory but the output (a match copies bytes it has
 * already written) and pulls its input through a source in chunks, so a
 * value decodes from storage straight into the caller's buffer. The
 * encoder keeps a table of 4096 recent positions (by a hash of 4 bytes);
 * an entry left from an earlier value is only a candidate, checked
 * against the bytes, so the table is never cleared.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_internal.h"

#include <string.h>

#define MINMATCH 4
#define MAXOFF 65535u

static uint32_t read32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t hash4(uint32_t v)
{
    return (v * 2654435761u) >> (32 - HXQ_LZ_HASH_BITS);
}

/* out[*o..cap): one byte. 0, or -1 if it does not fit. */
static int put1(uint8_t *out, size_t cap, size_t *o, uint8_t b)
{
    if (*o >= cap)
        return -1;
    out[(*o)++] = b;
    return 0;
}

/* A length's extra bytes (after a nibble of 15): n - 15 as 255s and a rest. */
static int put_len(uint8_t *out, size_t cap, size_t *o, size_t n)
{
    n -= 15;
    while (n >= 255) {
        if (put1(out, cap, o, 255) != 0)
            return -1;
        n -= 255;
    }
    return put1(out, cap, o, (uint8_t)n);
}

/* A run: literals in[a..a+lit), then (if mlen) a match at offset off. */
static int run(uint8_t *out, size_t cap, size_t *o, const uint8_t *lits, size_t lit,
               uint32_t off, size_t mlen)
{
    size_t ml = mlen ? mlen - MINMATCH : 0;
    uint8_t token = (uint8_t)((lit < 15 ? lit : 15) << 4 | (ml < 15 ? ml : 15));
    if (put1(out, cap, o, token) != 0)
        return -1;
    if (lit >= 15 && put_len(out, cap, o, lit) != 0)
        return -1;
    if (lit > cap - *o)
        return -1;
    memcpy(out + *o, lits, lit);
    *o += lit;
    if (!mlen)
        return 0;
    if (put1(out, cap, o, (uint8_t)off) != 0 || put1(out, cap, o, (uint8_t)(off >> 8)) != 0)
        return -1;
    if (ml >= 15 && put_len(out, cap, o, ml) != 0)
        return -1;
    return 0;
}

int hxq__lz_encode(uint32_t *table, const uint8_t *in, size_t n, uint8_t *out, size_t cap,
                   size_t *outn)
{
    size_t i = 0, anchor = 0, o = 0;
    while (n >= MINMATCH && i + MINMATCH <= n) {
        uint32_t h = hash4(read32(in + i)), cand = table[h];
        table[h] = (uint32_t)i;
        if (cand < i && i - cand <= MAXOFF && read32(in + cand) == read32(in + i)) {
            size_t m = MINMATCH;
            while (i + m < n && in[cand + m] == in[i + m])
                m++;
            if (run(out, cap, &o, in + anchor, i - anchor, (uint32_t)(i - cand), m) != 0)
                return -1;
            i += m;
            anchor = i;
        } else {
            i++;
        }
    }
    if (run(out, cap, &o, in + anchor, n - anchor, 0, 0) != 0)
        return -1;
    *outn = o;
    return 0;
}

/* ---- decoding ----------------------------------------------------------------- */

/* The source's next byte. 0, or -1 at its end or on a read error. */
static int get1(hxq__lz_src *src, uint8_t *b)
{
    if (src->pos == src->len) {
        size_t k;
        if (src->left == 0 || src->err != HXQ_OK)
            return -1;
        k = src->left < sizeof src->buf ? (size_t)src->left : sizeof src->buf;
        src->err = src->fill(src->ctx, src->buf, k);
        if (src->err != HXQ_OK)
            return -1;
        src->left -= k;
        src->pos = 0;
        src->len = k;
    }
    *b = src->buf[src->pos++];
    return 0;
}

static int at_end(const hxq__lz_src *src)
{
    return src->pos == src->len && src->left == 0;
}

/* A length after a nibble of 15. 0, or -1. */
static int get_len(hxq__lz_src *src, size_t *n, size_t limit)
{
    uint8_t b;
    do {
        if (get1(src, &b) != 0)
            return -1;
        *n += b;
        if (*n > limit)
            return -1; /* longer than anything that could fit */
    } while (b == 255);
    return 0;
}

hxq_status hxq__lz_decode(hxq__lz_src *src, uint8_t *out, size_t out_len)
{
    size_t o = 0;
    for (;;) {
        uint8_t token, b0, b1;
        size_t lit, ml, off, k;
        if (get1(src, &token) != 0)
            goto bad;
        lit = token >> 4;
        if (lit == 15 && get_len(src, &lit, out_len) != 0)
            goto bad;
        if (lit > out_len - o)
            goto bad;
        for (k = 0; k < lit; k++) /* (through the source's buffer) */
            if (get1(src, &out[o + k]) != 0)
                goto bad;
        o += lit;
        if (at_end(src)) /* the last run */
            return o == out_len ? HXQ_OK : HXQ_E_CORRUPT;
        if (get1(src, &b0) != 0 || get1(src, &b1) != 0)
            goto bad;
        off = (size_t)b0 | (size_t)b1 << 8;
        if (off == 0 || off > o)
            goto bad;
        ml = token & 15;
        if (ml == 15 && get_len(src, &ml, out_len) != 0)
            goto bad;
        ml += MINMATCH;
        if (ml > out_len - o)
            goto bad;
        for (k = 0; k < ml; k++, o++) /* may overlap itself: byte by byte */
            out[o] = out[o - off];
    }
bad:
    return src->err != HXQ_OK ? src->err : HXQ_E_CORRUPT;
}
