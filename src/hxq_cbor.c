/*
 * hxq_cbor.c - the documents layer's CBOR subset: checking it, writing it
 * deterministically, finding a field by path; and the growable buffer.
 * The subset and the deterministic rules are in hxq_doc_internal.h.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_doc_internal.h"

#ifdef HXQ_ENABLE_DOCS

#include <float.h>
#include <string.h>

/* Floats are moved as IEEE 754 bit patterns. */
typedef char hxq__ieee754_check[(FLT_RADIX == 2 && FLT_MANT_DIG == 24 &&
                                 FLT_MAX_EXP == 128 && DBL_MANT_DIG == 53 &&
                                 DBL_MAX_EXP == 1024 && sizeof(float) == 4 &&
                                 sizeof(double) == 8) ? 1 : -1];

/* ---- the buffer ---------------------------------------------------------- */

void hxq__buf_init(hxq_buf *b, hxq_mem *mem)
{
    memset(b, 0, sizeof *b);
    b->mem = mem;
}

void hxq__buf_free(hxq_buf *b)
{
    hxq__free(b->mem, b->p, b->cap);
    b->p = NULL;
    b->n = b->cap = 0;
}

int hxq__buf_reserve(hxq_buf *b, size_t n)
{
    size_t cap;
    uint8_t *np;
    if (b->nomem)
        return -1;
    if (n <= b->cap - b->n)
        return 0;
    if (n > (size_t)-1 - b->n) {
        b->nomem = 1;
        return -1;
    }
    cap = b->cap ? b->cap : 64;
    while (cap < b->n + n)
        cap = cap > (size_t)-1 / 2 ? b->n + n : cap * 2;
    np = (uint8_t *)hxq__realloc(b->mem, b->p, b->cap, cap);
    if (!np) {
        b->nomem = 1;
        return -1;
    }
    b->p = np;
    b->cap = cap;
    return 0;
}

int hxq__buf_put(hxq_buf *b, const void *d, size_t n)
{
    if (hxq__buf_reserve(b, n) != 0)
        return -1;
    if (n)
        memcpy(b->p + b->n, d, n);
    b->n += n;
    return 0;
}

int hxq__buf_byte(hxq_buf *b, uint8_t c)
{
    return hxq__buf_put(b, &c, 1);
}

/* ---- heads ----------------------------------------------------------------- */

hxq_status hxq__cbor_head(const uint8_t *p, size_t n, hxq_chead *h)
{
    size_t k, i;
    if (n < 1)
        return HXQ_E_INVALID;
    h->major = (uint8_t)(p[0] >> 5);
    h->ai = (uint8_t)(p[0] & 31);
    if (h->ai < 24) {
        h->arg = h->ai;
        h->len = 1;
        return HXQ_OK;
    }
    if (h->ai > 27)
        return HXQ_E_INVALID; /* reserved, or indefinite */
    k = (size_t)1 << (h->ai - 24); /* 1, 2, 4, 8 bytes */
    if (n - 1 < k)
        return HXQ_E_INVALID;
    h->arg = 0;
    for (i = 0; i < k; i++)
        h->arg = (h->arg << 8) | p[1 + i];
    h->len = 1 + k;
    return HXQ_OK;
}

/* The shortest head for major/arg. */
static void put_head(hxq_buf *b, uint8_t major, uint64_t arg)
{
    uint8_t h[9];
    size_t k, i;
    uint8_t m = (uint8_t)(major << 5);
    if (arg < 24) {
        hxq__buf_byte(b, (uint8_t)(m | arg));
        return;
    }
    if (arg <= 0xFFu) {
        h[0] = (uint8_t)(m | 24);
        k = 1;
    } else if (arg <= 0xFFFFu) {
        h[0] = (uint8_t)(m | 25);
        k = 2;
    } else if (arg <= 0xFFFFFFFFu) {
        h[0] = (uint8_t)(m | 26);
        k = 4;
    } else {
        h[0] = (uint8_t)(m | 27);
        k = 8;
    }
    for (i = 0; i < k; i++)
        h[1 + i] = (uint8_t)(arg >> (8 * (k - 1 - i)));
    hxq__buf_put(b, h, 1 + k);
}

void hxq__cbor_put_head(hxq_buf *b, uint8_t major, uint64_t arg)
{
    put_head(b, major, arg);
}

/* ---- floats ------------------------------------------------------------------ */

static uint64_t dbits(double d)
{
    uint64_t u;
    memcpy(&u, &d, sizeof u);
    return u;
}

static double from_dbits(uint64_t u)
{
    double d;
    memcpy(&d, &u, sizeof d);
    return d;
}

double hxq__cbor_float(const hxq_chead *h)
{
    if (h->ai == 27)
        return from_dbits(h->arg);
    if (h->ai == 26) {
        uint32_t u = (uint32_t)h->arg;
        float f;
        memcpy(&f, &u, sizeof f);
        return (double)f;
    } else {
        uint32_t u = (uint32_t)h->arg, e = (u >> 10) & 31, m = u & 1023;
        uint64_t sign = (uint64_t)(u >> 15) << 63;
        double v;
        if (e == 31) /* infinity or NaN */
            return from_dbits(sign | 0x7FF0000000000000ull |
                              ((uint64_t)m << 42));
        if (e == 0) {
            v = (double)m / 16777216.0; /* m * 2^-24, exact */
            return sign ? -v : v;
        }
        return from_dbits(sign | ((uint64_t)(e - 15 + 1023) << 52) |
                          ((uint64_t)m << 42));
    }
}

/*
 * d's bits in a narrower IEEE format (ebits exponent bits, mbits mantissa
 * bits) if that holds d exactly: 1 and *out, else 0. NaN is the caller's.
 */
static int narrow(uint64_t u, int ebits, int mbits, uint32_t *out)
{
    uint32_t sign = (uint32_t)(u >> 63) << (ebits + mbits);
    int E = (int)((u >> 52) & 0x7FF), bias = (1 << (ebits - 1)) - 1, e;
    uint64_t M = u & ((1ull << 52) - 1), full;
    if (E == 0x7FF) { /* infinity */
        *out = sign | ((uint32_t)((1 << ebits) - 1) << mbits);
        return 1;
    }
    if (E == 0) { /* zero; a binary64 subnormal fits nothing narrower */
        if (M)
            return 0;
        *out = sign;
        return 1;
    }
    e = E - 1023;
    if (e >= 1 - bias && e <= bias) { /* a normal number there */
        if (M & ((1ull << (52 - mbits)) - 1))
            return 0;
        *out = sign | ((uint32_t)(e + bias) << mbits) | (uint32_t)(M >> (52 - mbits));
        return 1;
    }
    if (e < 1 - bias && e >= 1 - bias - mbits) { /* a subnormal there */
        int shift = 52 - e + (1 - bias - mbits);
        full = (1ull << 52) | M;
        if (full & ((1ull << shift) - 1))
            return 0;
        *out = sign | (uint32_t)(full >> shift);
        return 1;
    }
    return 0;
}

/* d in the shortest width that holds it exactly, into h (9 bytes at
 * most): how many bytes. Every NaN is f9 7e00. */
size_t hxq__cbor_float_bytes(double d, uint8_t *h)
{
    uint64_t u = dbits(d);
    uint32_t v;
    int i;
    if (d != d) {
        h[0] = 0xF9;
        h[1] = 0x7E;
        h[2] = 0x00;
        return 3;
    }
    if (narrow(u, 5, 10, &v)) {
        h[0] = 0xF9;
        h[1] = (uint8_t)(v >> 8);
        h[2] = (uint8_t)v;
        return 3;
    }
    if (narrow(u, 8, 23, &v)) {
        h[0] = 0xFA;
        for (i = 0; i < 4; i++)
            h[1 + i] = (uint8_t)(v >> (8 * (3 - i)));
        return 5;
    }
    h[0] = 0xFB;
    for (i = 0; i < 8; i++)
        h[1 + i] = (uint8_t)(u >> (8 * (7 - i)));
    return 9;
}

static void put_float(hxq_buf *b, double d)
{
    uint8_t h[9];
    hxq__buf_put(b, h, hxq__cbor_float_bytes(d, h));
}

/* ---- UTF-8 ------------------------------------------------------------------- */

size_t hxq__utf8_bad(const uint8_t *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        size_t k, j;
        uint32_t cp;
        if (c < 0x80) {
            i++;
            continue;
        }
        if (c >= 0xC2 && c <= 0xDF) {
            k = 1;
            cp = c & 0x1F;
        } else if (c >= 0xE0 && c <= 0xEF) {
            k = 2;
            cp = c & 0x0F;
        } else if (c >= 0xF0 && c <= 0xF4) {
            k = 3;
            cp = c & 0x07;
        } else {
            return i;
        }
        if (n - i - 1 < k)
            return i;
        for (j = 1; j <= k; j++) {
            if ((s[i + j] & 0xC0) != 0x80)
                return i;
            cp = (cp << 6) | (s[i + j] & 0x3F);
        }
        if ((k == 2 && cp < 0x800) || (k == 3 && cp < 0x10000) ||
            (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF)
            return i;
        i += k + 1;
    }
    return n;
}

/* ---- checking and canonical writing -------------------------------------------- */

typedef struct canon
{
    hxq_mem *mem;
    const uint8_t *in;
    size_t n;
    uint32_t max_depth;
    hxq_buf *out;
    hxq_buf scratch; /* for reordering a map's entries */
    size_t err_at;
} canon;

typedef struct entry
{
    size_t off, klen, len; /* in out, from the map's first entry */
} entry;

static hxq_status bad(canon *c, size_t at)
{
    c->err_at = at;
    return HXQ_E_INVALID;
}

static int entry_less(const uint8_t *base, const entry *a, const entry *b)
{
    size_t k = a->klen < b->klen ? a->klen : b->klen;
    int r = memcmp(base + a->off, base + b->off, k);
    return r < 0 || (r == 0 && a->klen < b->klen);
}

static void sift(const uint8_t *base, entry *e, size_t i, size_t n)
{
    for (;;) {
        size_t l = 2 * i + 1, r = l + 1, m = i;
        entry t;
        if (l < n && entry_less(base, &e[m], &e[l]))
            m = l;
        if (r < n && entry_less(base, &e[m], &e[r]))
            m = r;
        if (m == i)
            return;
        t = e[i];
        e[i] = e[m];
        e[m] = t;
        i = m;
    }
}

/* Heapsort: no allocation, O(n log n) however the keys came. */
static void sort_entries(const uint8_t *base, entry *e, size_t n)
{
    size_t i;
    if (n < 2)
        return;
    for (i = n / 2; i-- > 0;)
        sift(base, e, i, n);
    for (i = n - 1; i > 0; i--) {
        entry t = e[0];
        e[0] = e[i];
        e[i] = t;
        sift(base, e, 0, i);
    }
}

static hxq_status canon_item(canon *c, size_t *pos, uint32_t depth);

static hxq_status canon_map(canon *c, size_t *pos, uint64_t count,
                            uint32_t depth, size_t start)
{
    hxq_buf *out = c->out;
    size_t region = out->n, i, total;
    entry *e = NULL;
    hxq_status s = HXQ_OK;

    if (count) {
        e = (entry *)hxq__alloc_array(c->mem, (size_t)count, sizeof *e);
        if (!e)
            return HXQ_E_NOMEM;
    }
    for (i = 0; i < count && s == HXQ_OK; i++) {
        hxq_chead h;
        e[i].off = out->n - region;
        if (hxq__cbor_head(c->in + *pos, c->n - *pos, &h) != HXQ_OK || h.major != 3) {
            s = bad(c, *pos); /* keys are text */
            break;
        }
        s = canon_item(c, pos, depth + 1);
        if (s != HXQ_OK)
            break;
        e[i].klen = out->n - region - e[i].off;
        s = canon_item(c, pos, depth + 1);
        e[i].len = out->n - region - e[i].off;
    }
    if (s == HXQ_OK && count > 1) {
        sort_entries(out->p + region, e, (size_t)count);
        for (i = 1; i < count; i++)
            if (e[i].klen == e[i - 1].klen &&
                memcmp(out->p + region + e[i].off, out->p + region + e[i - 1].off,
                       e[i].klen) == 0) {
                s = bad(c, start); /* a key twice */
                break;
            }
        if (s == HXQ_OK) { /* rewrite the region in key order */
            total = out->n - region;
            c->scratch.n = 0;
            if (hxq__buf_put(&c->scratch, out->p + region, total) != 0) {
                s = HXQ_E_NOMEM;
            } else {
                size_t at = region;
                for (i = 0; i < count; i++) {
                    memcpy(out->p + at, c->scratch.p + e[i].off, e[i].len);
                    at += e[i].len;
                }
            }
        }
    }
    hxq__free(c->mem, e, (size_t)count * sizeof *e);
    return s;
}

static hxq_status canon_item(canon *c, size_t *pos, uint32_t depth)
{
    size_t at = *pos, start = *pos;
    hxq_chead h;
    hxq_status s = HXQ_OK;
    uint64_t i;

    if (hxq__cbor_head(c->in + at, c->n - at, &h) != HXQ_OK)
        return bad(c, at);
    at += h.len;
    switch (h.major) {
    case 0:
        put_head(c->out, 0, h.arg);
        break;
    case 1:
        if (h.arg > (uint64_t)INT64_MAX)
            return bad(c, start); /* below -2^63 */
        put_head(c->out, 1, h.arg);
        break;
    case 2:
    case 3:
        if (h.arg > c->n - at)
            return bad(c, start);
        if (h.major == 3) {
            size_t u = hxq__utf8_bad(c->in + at, (size_t)h.arg);
            if (u != (size_t)h.arg)
                return bad(c, at + u);
        }
        put_head(c->out, h.major, h.arg);
        hxq__buf_put(c->out, c->in + at, (size_t)h.arg);
        at += (size_t)h.arg;
        break;
    case 4:
        if (depth >= c->max_depth || h.arg > c->n - at)
            return bad(c, start); /* too deep; more items than bytes */
        put_head(c->out, 4, h.arg);
        for (i = 0; i < h.arg && s == HXQ_OK; i++)
            s = canon_item(c, &at, depth + 1);
        break;
    case 5:
        if (depth >= c->max_depth || h.arg > (c->n - at) / 2)
            return bad(c, start);
        put_head(c->out, 5, h.arg);
        s = canon_map(c, &at, h.arg, depth, start);
        break;
    case 7:
        if (h.ai >= 20 && h.ai <= 22) /* false, true, null */
            hxq__buf_byte(c->out, (uint8_t)(0xE0 | h.ai));
        else if (h.ai >= 25 && h.ai <= 27)
            put_float(c->out, hxq__cbor_float(&h));
        else
            return bad(c, start); /* undefined, simple values */
        break;
    default:
        return bad(c, start); /* tags */
    }
    if (s != HXQ_OK)
        return s;
    if (c->out->nomem)
        return HXQ_E_NOMEM;
    *pos = at;
    return HXQ_OK;
}

hxq_status hxq__cbor_canon(hxq_mem *mem, const uint8_t *in, size_t n,
                           uint32_t max_depth, hxq_buf *out, size_t *err_at)
{
    canon c;
    size_t pos = 0, mark = out->n;
    hxq_status s;

    memset(&c, 0, sizeof c);
    c.mem = mem;
    c.in = in;
    c.n = n;
    c.max_depth = max_depth;
    c.out = out;
    hxq__buf_init(&c.scratch, mem);
    s = in || n == 0 ? canon_item(&c, &pos, 0) : HXQ_E_INVALID;
    if (s == HXQ_OK && pos != n)
        s = bad(&c, pos); /* something after the item */
    hxq__buf_free(&c.scratch);
    if (s != HXQ_OK) {
        out->n = mark;
        out->nomem = 0;
        if (err_at)
            *err_at = c.err_at;
    }
    return s;
}

/* ---- sizes and lookups (checked data) ------------------------------------------ */

hxq_status hxq__cbor_size(const uint8_t *p, size_t n, uint32_t max_depth,
                          size_t *size)
{
    hxq_chead h;
    size_t at;
    uint64_t i, items;
    if (hxq__cbor_head(p, n, &h) != HXQ_OK)
        return HXQ_E_INVALID;
    at = h.len;
    switch (h.major) {
    case 2:
    case 3:
        if (h.arg > n - at)
            return HXQ_E_INVALID;
        at += (size_t)h.arg;
        break;
    case 4:
    case 5:
        if (max_depth == 0)
            return HXQ_E_INVALID;
        items = h.major == 5 ? 2 * h.arg : h.arg;
        if (h.arg > n || items > n - at)
            return HXQ_E_INVALID;
        for (i = 0; i < items; i++) {
            size_t k;
            if (hxq__cbor_size(p + at, n - at, max_depth - 1, &k) != HXQ_OK)
                return HXQ_E_INVALID;
            at += k;
        }
        break;
    case 6:
        return HXQ_E_INVALID;
    default: /* integers, simple values and floats: the head is all */
        break;
    }
    *size = at;
    return HXQ_OK;
}

#define FIND_DEPTH 256 /* checked documents nest far less */

hxq_status hxq__cbor_find(const uint8_t *doc, size_t n, const hxq_path *path,
                          size_t *at_out, size_t *size_out)
{
    size_t at = 0, k;
    uint32_t s;
    for (s = 0; s < path->nseg; s++) {
        const hxq_pseg *seg = &path->seg[s];
        hxq_chead h;
        uint64_t i;
        int found = 0;
        if (hxq__cbor_head(doc + at, n - at, &h) != HXQ_OK)
            return HXQ_E_INVALID;
        if (seg->name ? h.major != 5 : h.major != 4)
            return HXQ_NOT_FOUND;
        at += h.len;
        if (!seg->name) {
            if (seg->index >= h.arg)
                return HXQ_NOT_FOUND;
            for (i = 0; i < seg->index; i++) {
                if (hxq__cbor_size(doc + at, n - at, FIND_DEPTH, &k) != HXQ_OK)
                    return HXQ_E_INVALID;
                at += k;
            }
            continue;
        }
        for (i = 0; i < h.arg && !found; i++) {
            hxq_chead kh;
            if (hxq__cbor_head(doc + at, n - at, &kh) != HXQ_OK || kh.major != 3 ||
                kh.arg > n - at - kh.len)
                return HXQ_E_INVALID;
            found = kh.arg == seg->len &&
                    memcmp(doc + at + kh.len, seg->name, seg->len) == 0;
            at += kh.len + (size_t)kh.arg;
            if (found)
                break;
            if (hxq__cbor_size(doc + at, n - at, FIND_DEPTH, &k) != HXQ_OK)
                return HXQ_E_INVALID;
            at += k;
        }
        if (!found)
            return HXQ_NOT_FOUND;
    }
    if (hxq__cbor_size(doc + at, n - at, FIND_DEPTH, &k) != HXQ_OK)
        return HXQ_E_INVALID;
    *at_out = at;
    *size_out = k;
    return HXQ_OK;
}

/* The values the path reaches from segment s on, from the item at at. */
static hxq_status each_from(const uint8_t *doc, size_t n, const hxq_path *path, uint32_t s,
                            size_t at, int (*fn)(void *, size_t, size_t), void *ctx,
                            int *stopped)
{
    size_t k;
    for (; s < path->nseg; s++) {
        const hxq_pseg *seg = &path->seg[s];
        hxq_chead h;
        uint64_t i;
        int found = 0;
        if (hxq__cbor_head(doc + at, n - at, &h) != HXQ_OK)
            return HXQ_E_INVALID;
        if (seg->name ? h.major != 5 : h.major != 4)
            return HXQ_OK; /* reaches nothing */
        at += h.len;
        if (seg->star) { /* each element, the rest of the path from it */
            for (i = 0; i < h.arg; i++) {
                hxq_status st = each_from(doc, n, path, s + 1, at, fn, ctx, stopped);
                if (st != HXQ_OK || *stopped)
                    return st;
                if (hxq__cbor_size(doc + at, n - at, FIND_DEPTH, &k) != HXQ_OK)
                    return HXQ_E_INVALID;
                at += k;
            }
            return HXQ_OK;
        }
        if (!seg->name) {
            if (seg->index >= h.arg)
                return HXQ_OK;
            for (i = 0; i < seg->index; i++) {
                if (hxq__cbor_size(doc + at, n - at, FIND_DEPTH, &k) != HXQ_OK)
                    return HXQ_E_INVALID;
                at += k;
            }
            continue;
        }
        for (i = 0; i < h.arg && !found; i++) {
            hxq_chead kh;
            if (hxq__cbor_head(doc + at, n - at, &kh) != HXQ_OK || kh.major != 3 ||
                kh.arg > n - at - kh.len)
                return HXQ_E_INVALID;
            found = kh.arg == seg->len &&
                    memcmp(doc + at + kh.len, seg->name, seg->len) == 0;
            at += kh.len + (size_t)kh.arg;
            if (found)
                break;
            if (hxq__cbor_size(doc + at, n - at, FIND_DEPTH, &k) != HXQ_OK)
                return HXQ_E_INVALID;
            at += k;
        }
        if (!found)
            return HXQ_OK;
    }
    if (hxq__cbor_size(doc + at, n - at, FIND_DEPTH, &k) != HXQ_OK)
        return HXQ_E_INVALID;
    *stopped = fn(ctx, at, k) != 0;
    return HXQ_OK;
}

hxq_status hxq__cbor_each(const uint8_t *doc, size_t n, const hxq_path *path,
                          int (*fn)(void *ctx, size_t at, size_t size), void *ctx,
                          int *stopped)
{
    *stopped = 0;
    return each_from(doc, n, path, 0, 0, fn, ctx, stopped);
}

/* ---- paths ------------------------------------------------------------------------ */

size_t hxq__path_star_at(const char *text, size_t len)
{
    size_t i = 0;
    while (i < len) {
        if (text[i] == '"') { /* a quoted name: \" and \\ inside */
            i++;
            while (i < len && text[i] != '"')
                i += text[i] == '\\' ? 2 : 1;
            i++;
            continue;
        }
        if (text[i] == '[' && i + 2 < len && text[i + 1] == '*' && text[i + 2] == ']')
            return i;
        i++;
    }
    return (size_t)-1;
}

static int name_byte(uint8_t c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '$' || c == '-' || c >= 0x80;
}

/* With elem, a path may start with @, the element (hxq__path_parse_elem). */
static hxq_status path_parse(hxq_mem *mem, const char *text, size_t len, int elem,
                             hxq_path **out, size_t *err_at)
{
    const uint8_t *t = (const uint8_t *)text;
    size_t i = 0, bytes, nseg = 0;
    hxq_path *p;
    uint8_t *names;
    size_t at = 0, fail = 0;

    *out = NULL;
    if (!text || len == 0) {
        if (err_at)
            *err_at = 0;
        return HXQ_E_INVALID;
    }
    /* At most one segment per byte; names unescaped fit in len bytes. */
    if (len > ((size_t)-1 - sizeof *p) / (sizeof(hxq_pseg) + 1))
        return HXQ_E_NOMEM;
    bytes = sizeof *p + len * sizeof(hxq_pseg) + len;
    p = (hxq_path *)hxq__alloc(mem, bytes);
    if (!p)
        return HXQ_E_NOMEM;
    p->bytes = bytes;
    p->nstar = 0;
    p->elem = elem && t[0] == '@';
    i = p->elem ? 1 : 0;
    p->seg = (hxq_pseg *)(p + 1);
    names = (uint8_t *)(p->seg + len);
    memset(p->seg, 0, len * sizeof(hxq_pseg));

    while (i < len) {
        hxq_pseg *seg = &p->seg[nseg];
        if ((nseg > 0 || p->elem) && t[i] != '[') { /* a name after the first: '.' first */
            if (t[i] != '.' || ++i >= len) {
                fail = i < len ? i : len;
                goto bad;
            }
        }
        if (t[i] == '[' && i + 2 < len && t[i + 1] == '*' && t[i + 2] == ']') { /* [*] */
            i += 3;
            seg->name = NULL;
            seg->len = 0;
            seg->index = 0;
            seg->star = 1;
            p->nstar++;
            nseg++;
            continue;
        }
        if (t[i] == '[') { /* [index] */
            uint64_t v = 0;
            size_t d0 = ++i;
            while (i < len && t[i] >= '0' && t[i] <= '9') {
                v = v * 10 + (uint64_t)(t[i] - '0');
                if (v > 0xFFFFFFFFu) {
                    fail = i;
                    goto bad;
                }
                i++;
            }
            if (i - d0 > 1 && t[d0] == '0') {
                fail = d0; /* a leading zero */
                goto bad;
            }
            if (i == d0 || i >= len || t[i] != ']') {
                fail = i < len ? i : len;
                goto bad;
            }
            i++;
            seg->name = NULL;
            seg->len = 0;
            seg->index = (uint32_t)v;
        } else if (t[i] == '"') { /* "quoted" */
            size_t start = at;
            i++;
            for (;;) {
                if (i >= len) {
                    fail = len;
                    goto bad;
                }
                if (t[i] == '"')
                    break;
                if (t[i] == '\\') {
                    if (i + 1 >= len || (t[i + 1] != '"' && t[i + 1] != '\\')) {
                        fail = i;
                        goto bad;
                    }
                    i++;
                }
                names[at++] = t[i++];
            }
            if (hxq__utf8_bad(names + start, at - start) != at - start) {
                fail = i;
                goto bad;
            }
            i++;
            seg->name = names + start;
            seg->len = (uint32_t)(at - start);
            seg->index = 0;
        } else { /* bare */
            size_t start = at, b0 = i;
            while (i < len && name_byte(t[i]))
                names[at++] = t[i++];
            if (i == b0 || hxq__utf8_bad(names + start, at - start) != at - start) {
                fail = b0;
                goto bad;
            }
            seg->name = names + start;
            seg->len = (uint32_t)(at - start);
            seg->index = 0;
        }
        nseg++;
    }
    p->nseg = (uint32_t)nseg;
    *out = p;
    return HXQ_OK;

bad:
    hxq__free(mem, p, bytes);
    if (err_at)
        *err_at = fail;
    return HXQ_E_INVALID;
}

hxq_status hxq__path_parse(hxq_mem *mem, const char *text, size_t len, hxq_path **out,
                           size_t *err_at)
{
    return path_parse(mem, text, len, 0, out, err_at);
}

hxq_status hxq__path_parse_elem(hxq_mem *mem, const char *text, size_t len, hxq_path **out,
                                size_t *err_at)
{
    return path_parse(mem, text, len, 1, out, err_at);
}

void hxq__path_free(hxq_mem *mem, hxq_path *path)
{
    if (path)
        hxq__free(mem, path, path->bytes);
}

/* ---- comparing values ------------------------------------------------------------- */

int hxq__cbor_class(const uint8_t *p)
{
    uint8_t ai = (uint8_t)(p[0] & 31);
    switch (p[0] >> 5) {
    case 0:
    case 1:
        return HXQ_CL_NUM;
    case 2:
        return HXQ_CL_BYTES;
    case 3:
        return HXQ_CL_TEXT;
    case 4:
        return HXQ_CL_ARRAY;
    case 5:
        return HXQ_CL_MAP;
    case 7:
        if (ai == 20 || ai == 21)
            return HXQ_CL_BOOL;
        if (ai >= 25 && ai <= 27)
            return HXQ_CL_NUM;
        return HXQ_CL_NULL; /* null (and nothing else in checked data) */
    default:
        return HXQ_CL_NULL;
    }
}

static int cmp_u64(uint64_t a, uint64_t b)
{
    return a < b ? -1 : a > b;
}

/* Integers as CBOR has them: neg says major 1 (the value is -1 - arg). */
static int int_int(int an, uint64_t a, int bn, uint64_t b)
{
    if (an != bn)
        return an ? -1 : 1;
    return an ? cmp_u64(b, a) : cmp_u64(a, b);
}

/* The sign of (integer - d), exactly. NaN is above every number. */
static int int_dbl(int neg, uint64_t arg, double d)
{
    uint64_t m;
    if (d != d)
        return -1;
    if (d >= 18446744073709551616.0) /* 2^64 */
        return -1;
    if (d < -9223372036854775808.0) { /* below -2^63, where CBOR has integers
                                         down to -2^64 (and d is integral) */
        if (!neg || arg < 9223372036854775808ull || d < -18446744073709551616.0)
            return 1;
        if (d == -18446744073709551616.0)
            return arg == UINT64_MAX ? 0 : 1;
        m = (uint64_t)(-d);
        return cmp_u64(m - 1, arg); /* (-1 - arg) - (-m) */
    }
    if (d >= 0) {
        if (neg)
            return -1;
        m = (uint64_t)d; /* d truncated; exact below 2^64 */
        if (arg != m)
            return cmp_u64(arg, m);
        return d > (double)m ? -1 : 0; /* a fraction left over */
    }
    if (!neg)
        return 1;
    if (d > -1.0)
        return -1;
    m = (uint64_t)(-d); /* the integer -m is d truncated, m in [1, 2^63] */
    if (arg != m - 1)   /* the integer is -1 - arg */
        return cmp_u64(m - 1, arg);
    return -d > (double)m ? 1 : 0;
}

static int dbl_dbl(double a, double b)
{
    int an = a != a, bn = b != b;
    if (an || bn)
        return an - bn;
    return a < b ? -1 : a > b;
}

static int num_cmp(const hxq_chead *a, const hxq_chead *b)
{
    int af = a->major == 7, bf = b->major == 7;
    if (!af && !bf)
        return int_int(a->major == 1, a->arg, b->major == 1, b->arg);
    if (!af)
        return int_dbl(a->major == 1, a->arg, hxq__cbor_float(b));
    if (!bf)
        return -int_dbl(b->major == 1, b->arg, hxq__cbor_float(a));
    return dbl_dbl(hxq__cbor_float(a), hxq__cbor_float(b));
}

int hxq__cbor_cmp(const uint8_t *a, size_t an, const uint8_t *b, size_t bn)
{
    hxq_chead ha, hb;
    int ca = hxq__cbor_class(a), cb = hxq__cbor_class(b), r;
    size_t pa, pb, ka, kb;
    uint64_t i, na, nb;
    if (ca != cb)
        return ca < cb ? -1 : 1;
    if (hxq__cbor_head(a, an, &ha) != HXQ_OK || hxq__cbor_head(b, bn, &hb) != HXQ_OK)
        return 0; /* not for unmeasured items */
    switch (ca) {
    case HXQ_CL_NULL:
        return 0;
    case HXQ_CL_BOOL:
        return cmp_u64(ha.ai, hb.ai);
    case HXQ_CL_NUM:
        return num_cmp(&ha, &hb);
    case HXQ_CL_TEXT: /* UTF-8 bytewise is code point order */
    case HXQ_CL_BYTES:
        na = ha.arg < hb.arg ? ha.arg : hb.arg;
        r = na ? memcmp(a + ha.len, b + hb.len, (size_t)na) : 0;
        if (r)
            return r < 0 ? -1 : 1;
        return cmp_u64(ha.arg, hb.arg);
    default: /* arrays element by element, maps key, value, key, ... */
        na = ca == HXQ_CL_MAP ? 2 * ha.arg : ha.arg;
        nb = ca == HXQ_CL_MAP ? 2 * hb.arg : hb.arg;
        pa = ha.len;
        pb = hb.len;
        for (i = 0; i < na && i < nb; i++) {
            if (hxq__cbor_size(a + pa, an - pa, FIND_DEPTH, &ka) != HXQ_OK ||
                hxq__cbor_size(b + pb, bn - pb, FIND_DEPTH, &kb) != HXQ_OK)
                return 0;
            r = hxq__cbor_cmp(a + pa, ka, b + pb, kb);
            if (r)
                return r;
            pa += ka;
            pb += kb;
        }
        return cmp_u64(na, nb);
    }
}

#else
typedef int hxq__cbor_not_built; /* ISO C wants something in a file */
#endif /* HXQ_ENABLE_DOCS */
