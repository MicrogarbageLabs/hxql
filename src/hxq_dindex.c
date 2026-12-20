/*
 * hxq_dindex.c - secondary indexes (Phase 3): the ordered structure, the
 * order-preserving keys, building an index from the store, reading the
 * declarations from a collection's metadata, and keeping built indexes
 * in step with document writes.
 *
 * The structure is a sorted array cut into chunks of CHUNK entries, with a
 * directory of chunks: a seek is two binary searches, a step is an
 * increment, an insert moves at most a chunk. Each entry is a 16-byte key
 * and a record offset, ordered by both. A spare chunk and room in the
 * directory are made before each write (hxq__docs_ix_prepare), so the
 * insert after the KV write cannot fail.
 *
 * Keys: byte 0 is the class (0 for a missing value, then the classes in
 * their order), then:
 *   booleans  1 byte (0, 1);
 *   numbers   the value as a double, 8 bytes, ordered as unsigned integers
 *             (-0.0 as 0; NaN above everything); integers round to the
 *             nearest double, so two may share a key;
 *   text and  the first 14 bytes, zero-padded, then the length (255 when
 *   bytes     over 14), which orders as the values do;
 *   arrays,   nothing more.
 *   maps
 * Equal values get equal keys and a < b gives key(a) <= key(b): a range of
 * keys holds every document whose value is in the range, and perhaps
 * some others, which the query's filter then drops.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_doc_internal.h"

#ifdef HXQ_ENABLE_DOCS

#include <string.h>

#define CHUNK 64

typedef struct dent
{
    uint8_t k[HXQ_IKEY];
    uint64_t off;
} dent;

typedef struct chunk
{
    uint32_t n;
    dent e[CHUNK];
} chunk;

struct hxq__dix
{
    chunk **c;
    uint32_t nc, cc;
    chunk *spare;
    size_t count;
};

/* ---- keys ------------------------------------------------------------------------------ */

static void put_be64(uint8_t *p, uint64_t v)
{
    int i;
    for (i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * (7 - i)));
}

static void num_key(double d, uint8_t *p)
{
    uint64_t u;
    if (d != d) {
        memset(p, 0xFF, 8);
        return;
    }
    if (d == 0)
        d = 0; /* -0.0 too */
    memcpy(&u, &d, 8);
    u = (u >> 63) ? ~u : u | 0x8000000000000000ull;
    put_be64(p, u);
}

void hxq__ikey_item(const uint8_t *item, uint8_t k[HXQ_IKEY])
{
    hxq_chead h;
    size_t n;
    memset(k, 0, HXQ_IKEY);
    if (!item)
        return; /* missing: class 0 */
    k[0] = (uint8_t)hxq__cbor_class(item);
    if (hxq__cbor_head(item, 9, &h) != HXQ_OK) /* a head is at most 9 bytes */
        return;
    switch (k[0]) {
    case HXQ_CL_BOOL:
        k[1] = h.ai == 21;
        break;
    case HXQ_CL_NUM:
        if (h.major == 0)
            num_key((double)h.arg, k + 1);
        else if (h.major == 1)
            num_key(h.arg == UINT64_MAX ? -((double)h.arg + 1.0) : -(double)(h.arg + 1), k + 1);
        else
            num_key(hxq__cbor_float(&h), k + 1);
        break;
    case HXQ_CL_TEXT:
    case HXQ_CL_BYTES:
        n = h.arg < 14 ? (size_t)h.arg : 14;
        memcpy(k + 1, item + h.len, n);
        k[15] = h.arg <= 14 ? (uint8_t)h.arg : 255;
        break;
    default:
        break;
    }
}

hxq_status hxq__ikey_doc(const uint8_t *doc, size_t n, const hxq_path *path,
                         uint8_t k[HXQ_IKEY])
{
    size_t at, size;
    hxq_status s = hxq__cbor_find(doc, n, path, &at, &size);
    if (s == HXQ_NOT_FOUND) {
        hxq__ikey_item(NULL, k);
        return HXQ_OK;
    }
    if (s != HXQ_OK)
        return s;
    hxq__ikey_item(doc + at, k);
    return HXQ_OK;
}

/* ---- the structure ---------------------------------------------------------------------- */

static int dent_cmp(const dent *a, const uint8_t *k, uint64_t off)
{
    int r = memcmp(a->k, k, HXQ_IKEY);
    if (r)
        return r;
    return a->off < off ? -1 : a->off > off;
}

static hxq__dix *dix_new(hxq_mem *mem)
{
    hxq__dix *x = (hxq__dix *)hxq__alloc(mem, sizeof *x);
    if (x)
        memset(x, 0, sizeof *x);
    return x;
}

static void dix_free(hxq_mem *mem, hxq__dix *x)
{
    uint32_t i;
    if (!x)
        return;
    for (i = 0; i < x->nc; i++)
        hxq__free(mem, x->c[i], sizeof(chunk));
    if (x->spare)
        hxq__free(mem, x->spare, sizeof(chunk));
    hxq__free(mem, x->c, (size_t)x->cc * sizeof *x->c);
    hxq__free(mem, x, sizeof *x);
}

/* Room for one insert: a spare chunk, and a directory slot. */
static hxq_status dix_reserve(hxq_mem *mem, hxq__dix *x)
{
    if (!x->spare) {
        x->spare = (chunk *)hxq__alloc(mem, sizeof(chunk));
        if (!x->spare)
            return HXQ_E_NOMEM;
    }
    if (x->nc + 1 > x->cc) {
        uint32_t cc = x->cc ? x->cc * 2 : 8;
        chunk **nc;
        if (cc < x->cc)
            return HXQ_E_NOMEM;
        nc = (chunk **)hxq__realloc(mem, x->c, (size_t)x->cc * sizeof *nc,
                                    (size_t)cc * sizeof *nc);
        if (!nc)
            return HXQ_E_NOMEM;
        x->c = nc;
        x->cc = cc;
    }
    return HXQ_OK;
}

/* The chunk that (k, off) belongs in: the last whose first entry is <= it. */
static uint32_t chunk_for(const hxq__dix *x, const uint8_t *k, uint64_t off)
{
    uint32_t lo = 0, hi = x->nc;
    while (hi - lo > 1) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (dent_cmp(&x->c[mid]->e[0], k, off) <= 0)
            lo = mid;
        else
            hi = mid;
    }
    return lo;
}

/* In chunk c: the first entry >= (k, off). */
static uint32_t in_chunk(const chunk *c, const uint8_t *k, uint64_t off)
{
    uint32_t lo = 0, hi = c->n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (dent_cmp(&c->e[mid], k, off) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

/* After dix_reserve: cannot fail. */
static void dix_insert(hxq__dix *x, const uint8_t *k, uint64_t off)
{
    uint32_t ci, at;
    chunk *c;
    if (x->nc == 0) {
        x->c[0] = x->spare;
        x->spare = NULL;
        x->c[0]->n = 0;
        x->nc = 1;
    }
    ci = chunk_for(x, k, off);
    c = x->c[ci];
    at = in_chunk(c, k, off);
    if (c->n == CHUNK) { /* split: the upper half to the spare */
        chunk *up = x->spare;
        x->spare = NULL;
        up->n = CHUNK / 2;
        memcpy(up->e, c->e + CHUNK / 2, (CHUNK / 2) * sizeof(dent));
        c->n = CHUNK / 2;
        memmove(&x->c[ci + 2], &x->c[ci + 1], (size_t)(x->nc - ci - 1) * sizeof *x->c);
        x->c[ci + 1] = up;
        x->nc++;
        if (at > CHUNK / 2) {
            c = up;
            at -= CHUNK / 2;
        }
    }
    memmove(&c->e[at + 1], &c->e[at], (size_t)(c->n - at) * sizeof(dent));
    memcpy(c->e[at].k, k, HXQ_IKEY);
    c->e[at].off = off;
    c->n++;
    x->count++;
}

/* Remove (k, off) if there; 1 if it was. Never allocates. */
static int dix_remove(hxq_mem *mem, hxq__dix *x, const uint8_t *k, uint64_t off)
{
    uint32_t ci, at;
    chunk *c;
    if (x->nc == 0)
        return 0;
    ci = chunk_for(x, k, off);
    c = x->c[ci];
    at = in_chunk(c, k, off);
    if (at == c->n || dent_cmp(&c->e[at], k, off) != 0)
        return 0;
    memmove(&c->e[at], &c->e[at + 1], (size_t)(c->n - at - 1) * sizeof(dent));
    c->n--;
    x->count--;
    if (c->n == 0) {
        if (x->spare)
            hxq__free(mem, c, sizeof(chunk));
        else
            x->spare = c;
        memmove(&x->c[ci], &x->c[ci + 1], (size_t)(x->nc - ci - 1) * sizeof *x->c);
        x->nc--;
    }
    return 1;
}

/* The first entry whose key is >= k (strict: > k). */
static hxq__ixpos seek(const hxq__dix *x, const uint8_t *k, int strict)
{
    hxq__ixpos p;
    uint32_t lo = 0, hi = x->nc;
    /* the first chunk whose last key is >= k (> k) */
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const chunk *c = x->c[mid];
        int r = memcmp(c->e[c->n - 1].k, k, HXQ_IKEY);
        if (strict ? r <= 0 : r < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    p.c = lo;
    p.i = 0;
    if (lo < x->nc) {
        const chunk *c = x->c[lo];
        uint32_t a = 0, b = c->n;
        while (a < b) {
            uint32_t mid = a + (b - a) / 2;
            int r = memcmp(c->e[mid].k, k, HXQ_IKEY);
            if (strict ? r <= 0 : r < 0)
                a = mid + 1;
            else
                b = mid;
        }
        p.i = a;
    }
    return p;
}

hxq__ixpos hxq__dix_lower(const hxq__dix *x, const uint8_t k[HXQ_IKEY])
{
    return seek(x, k, 0);
}

hxq__ixpos hxq__dix_upper(const hxq__dix *x, const uint8_t k[HXQ_IKEY])
{
    return seek(x, k, 1);
}

const uint8_t *hxq__dix_at(const hxq__dix *x, hxq__ixpos pos, uint64_t *off)
{
    const dent *e;
    if (pos.c >= x->nc)
        return NULL;
    e = &x->c[pos.c]->e[pos.i];
    if (off)
        *off = e->off;
    return e->k;
}

void hxq__dix_next(const hxq__dix *x, hxq__ixpos *pos)
{
    if (pos->c >= x->nc)
        return;
    if (++pos->i == x->c[pos->c]->n) {
        pos->c++;
        pos->i = 0;
    }
}

int hxq__dix_prev(const hxq__dix *x, hxq__ixpos *pos)
{
    if (pos->i > 0 && pos->c < x->nc) {
        pos->i--;
        return 1;
    }
    if (pos->c == 0)
        return 0;
    pos->c--;
    pos->i = x->c[pos->c]->n - 1;
    return 1;
}

size_t hxq__dix_count(const hxq__dix *x)
{
    return x->count;
}

/* ---- per collection --------------------------------------------------------------------- */

void hxq__docs_ix_free(hxq_docs *d, hxq__collection *c)
{
    uint32_t i;
    for (i = 0; i < c->nix; i++) {
        hxq__cindex *x = &c->ix[i];
        dix_free(d->mem, x->ix);
        hxq__path_free(d->mem, x->path);
        hxq__free(d->mem, x->text, x->tlen + 1);
    }
    hxq__free(d->mem, c->ix, (size_t)c->cix * sizeof *c->ix);
    c->ix = NULL;
    c->nix = c->cix = 0;
}

void hxq__docs_ix_unbuild_one(hxq_docs *d, hxq__cindex *x)
{
    dix_free(d->mem, x->ix);
    x->ix = NULL;
}

static void unbuild(hxq_docs *d, hxq__collection *c)
{
    uint32_t i;
    for (i = 0; i < c->nix; i++)
        hxq__docs_ix_unbuild_one(d, &c->ix[i]);
}

void hxq__docs_ix_unbuild(hxq_docs *d)
{
    uint32_t i;
    for (i = 0; i < d->n; i++)
        unbuild(d, &d->c[i]);
}

hxq_status hxq__docs_ix_build(hxq_docs *d, hxq__collection *c)
{
    hxq__dix *fresh[HXQ_MAX_INDEXES];
    uint32_t i, todo = 0;
    hxq_iter *it = NULL;
    hxq_buf v;
    const void *kp;
    uint32_t kl, vl;
    hxq_status s = HXQ_OK;

    memset(fresh, 0, sizeof fresh);
    for (i = 0; i < c->nix; i++)
        if (!c->ix[i].ix) {
            fresh[i] = dix_new(d->mem);
            if (!fresh[i]) {
                s = HXQ_E_NOMEM;
                break;
            }
            todo++;
        }
    if (s == HXQ_OK && todo == 0)
        return HXQ_OK;
    hxq__buf_init(&v, d->mem);
    if (s == HXQ_OK)
        s = hxq_iter_open(d->db, &it);
    while (s == HXQ_OK && (s = hxq_iter_next(it, &kp, &kl, &vl)) == HXQ_OK) {
        uint64_t off = hxq__iter_offset(it);
        if (!hxq__docs_in_coll((const uint8_t *)kp, kl, c->name, c->len))
            continue;
        v.n = 0;
        if (hxq__buf_reserve(&v, vl ? vl : 1) != 0) {
            s = HXQ_E_NOMEM;
            break;
        }
        s = hxq_iter_value(it, v.p, vl, &vl);
        for (i = 0; s == HXQ_OK && i < c->nix; i++) {
            uint8_t k[HXQ_IKEY];
            if (!fresh[i])
                continue;
            s = hxq__ikey_doc(v.p, vl, c->ix[i].path, k);
            if (s == HXQ_E_INVALID)
                s = HXQ_E_CORRUPT;
            if (s == HXQ_OK)
                s = dix_reserve(d->mem, fresh[i]);
            if (s == HXQ_OK)
                dix_insert(fresh[i], k, off);
        }
    }
    if (s == HXQ_NOT_FOUND)
        s = HXQ_OK;
    hxq_iter_close(it);
    hxq__buf_free(&v);
    for (i = 0; i < c->nix; i++) {
        if (!fresh[i])
            continue;
        if (s == HXQ_OK)
            c->ix[i].ix = fresh[i];
        else
            dix_free(d->mem, fresh[i]);
    }
    return s;
}

/* ---- metadata ------------------------------------------------------------------------------- */

hxq_status hxq__docs_ix_meta(hxq_docs *d, hxq__collection *c, const uint8_t *v,
                             size_t n)
{
    static const uint8_t name[] = "indexes";
    hxq_pseg seg;
    hxq_path p;
    size_t at, size, pos;
    hxq_chead h;
    uint64_t k;
    hxq_status s;

    if (n == 0 || (v[0] >> 5) != 5)
        return HXQ_E_CORRUPT;
    seg.name = name;
    seg.len = 7;
    seg.index = 0;
    p.nseg = 1;
    p.seg = &seg;
    p.bytes = 0;
    s = hxq__cbor_find(v, n, &p, &at, &size);
    if (s == HXQ_NOT_FOUND)
        return HXQ_OK;
    if (s != HXQ_OK || hxq__cbor_head(v + at, size, &h) != HXQ_OK || h.major != 4 ||
        h.arg > HXQ_MAX_INDEXES)
        return HXQ_E_CORRUPT;
    c->ix = (hxq__cindex *)hxq__alloc(d->mem, (size_t)HXQ_MAX_INDEXES * sizeof *c->ix);
    if (!c->ix)
        return HXQ_E_NOMEM;
    c->cix = HXQ_MAX_INDEXES;
    pos = at + h.len;
    for (k = 0; k < h.arg; k++) {
        hxq_chead t;
        hxq__cindex *x = &c->ix[c->nix];
        if (hxq__cbor_head(v + pos, at + size - pos, &t) != HXQ_OK || t.major != 3 ||
            t.arg > at + size - pos - t.len)
            return HXQ_E_CORRUPT;
        memset(x, 0, sizeof *x);
        s = hxq__path_parse(d->mem, (const char *)v + pos + t.len, (size_t)t.arg, &x->path,
                            NULL);
        if (s == HXQ_E_INVALID)
            s = HXQ_E_CORRUPT;
        if (s != HXQ_OK)
            return s;
        x->text = (char *)hxq__alloc(d->mem, (size_t)t.arg + 1);
        if (!x->text) {
            hxq__path_free(d->mem, x->path);
            return HXQ_E_NOMEM;
        }
        memcpy(x->text, v + pos + t.len, (size_t)t.arg);
        x->text[t.arg] = 0;
        x->tlen = (size_t)t.arg;
        c->nix++;
        pos += t.len + (size_t)t.arg;
    }
    return HXQ_OK;
}

/* ---- upkeep ----------------------------------------------------------------------------------- */

hxq_status hxq__docs_ix_prepare(hxq_docs *d, hxq__collection *c,
                                const uint8_t *key, uint32_t klen,
                                const uint8_t *newdoc, size_t newn,
                                hxq__ixchange *ch)
{
    uint32_t i, kl, vl = 0;
    hxq_status s;
    memset(ch, 0, sizeof *ch);
    for (i = 0; i < c->nix; i++)
        if (c->ix[i].ix)
            ch->any = 1;
    if (!ch->any)
        return HXQ_OK;
    s = hxq__db_offset(d->db, key, klen, &ch->old_off);
    if (s == HXQ_OK) {
        ch->had_old = 1;
        d->old.n = 0;
        s = hxq__db_read_at(d->db, ch->old_off, NULL, &kl, d->old.p, (uint32_t)d->old.cap, &vl);
        if (s == HXQ_E_TOO_LARGE) {
            if (hxq__buf_reserve(&d->old, vl) != 0) {
                d->old.nomem = 0;
                return HXQ_E_NOMEM;
            }
            s = hxq__db_read_at(d->db, ch->old_off, NULL, &kl, d->old.p, vl, &vl);
        }
        if (s != HXQ_OK)
            return s;
        d->old.n = vl;
    } else if (s != HXQ_NOT_FOUND) {
        return s;
    }
    for (i = 0; i < c->nix; i++) {
        hxq__cindex *x = &c->ix[i];
        uint8_t *ok = d->ikeys + (2 * (size_t)i) * HXQ_IKEY, *nk = ok + HXQ_IKEY;
        if (!x->ix)
            continue;
        if (ch->had_old && hxq__ikey_doc(d->old.p, d->old.n, x->path, ok) != HXQ_OK)
            return HXQ_E_CORRUPT;
        if (newdoc) {
            if (hxq__ikey_doc(newdoc, newn, x->path, nk) != HXQ_OK)
                return HXQ_E_INVALID; /* checked documents always have one */
            s = dix_reserve(d->mem, x->ix);
            if (s != HXQ_OK)
                return s;
        }
    }
    return HXQ_OK;
}

void hxq__docs_ix_apply(hxq_docs *d, hxq__collection *c, const uint8_t *key,
                        uint32_t klen, int put, const hxq__ixchange *ch)
{
    uint64_t off = 0;
    uint32_t i;
    if (!ch->any)
        return;
    if (put && hxq__db_offset(d->db, key, klen, &off) != HXQ_OK)
        return; /* cannot happen: the put just succeeded */
    for (i = 0; i < c->nix; i++) {
        hxq__cindex *x = &c->ix[i];
        const uint8_t *ok = d->ikeys + (2 * (size_t)i) * HXQ_IKEY, *nk = ok + HXQ_IKEY;
        if (!x->ix)
            continue;
        if (ch->had_old)
            dix_remove(d->mem, x->ix, ok, ch->old_off);
        if (put)
            dix_insert(x->ix, nk, off);
    }
}

int hxq__path_eq(const hxq_path *a, const hxq_path *b)
{
    uint32_t i;
    if (a->nseg != b->nseg)
        return 0;
    for (i = 0; i < a->nseg; i++) {
        const hxq_pseg *x = &a->seg[i], *y = &b->seg[i];
        if ((x->name == NULL) != (y->name == NULL))
            return 0;
        if (x->name ? x->len != y->len || memcmp(x->name, y->name, x->len) != 0
                    : x->index != y->index)
            return 0;
    }
    return 1;
}

#else
typedef int hxq__dindex_not_built; /* ISO C wants something in a file */
#endif /* HXQ_ENABLE_DOCS */
