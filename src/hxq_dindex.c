/*
 * hxq_dindex.c - secondary indexes (Phase 3): the ordered structure, the
 * order-preserving keys, building an index from the store, reading the
 * declarations from a collection's metadata, and keeping built indexes
 * in step with document writes.
 *
 * The structure is hxds' AVL tree (hxds_tree) over a pool of nodes that
 * doubles as it fills. Each entry is a 16-byte key and a record offset,
 * ordered by both. A free node is made sure of before each write
 * (hxq__docs_ix_prepare), so the insert after the KV write cannot fail.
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

#include "hxds_tree.h"

#define FIRST_NODES 64 /* an index's first pool; it doubles as it fills */

typedef struct dent
{
    uint8_t k[HXQ_IKEY];
    uint64_t off;
} dent;

struct hxq__dix
{
    hxds_tree t;     /* AVL, over pool */
    uint8_t *pool;
    size_t bytes;    /* the pool's size */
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

/* Entries order by key, then offset (so every entry is distinct). */
static int dent_cmp(const void *pa, const void *pb)
{
    const dent *a = (const dent *)pa, *b = (const dent *)pb;
    int r = memcmp(a->k, b->k, HXQ_IKEY);
    if (r)
        return r;
    return a->off < b->off ? -1 : a->off > b->off;
}

static hxq__dix *dix_new(hxq_mem *mem)
{
    hxq__dix *x = (hxq__dix *)hxq__alloc(mem, sizeof *x);
    if (!x)
        return NULL;
    x->bytes = hxds_tree_pool_bytes(FIRST_NODES, sizeof(dent));
    x->pool = (uint8_t *)hxq__alloc(mem, x->bytes);
    if (!x->pool ||
        !hxds_tree_init(&x->t, HXDS_TREE_AVL, dent_cmp, x->pool, x->bytes, sizeof(dent))) {
        if (x->pool)
            hxq__free(mem, x->pool, x->bytes);
        hxq__free(mem, x, sizeof *x);
        return NULL;
    }
    return x;
}

static void dix_free(hxq_mem *mem, hxq__dix *x)
{
    if (!x)
        return;
    hxq__free(mem, x->pool, x->bytes);
    hxq__free(mem, x, sizeof *x);
}

/* Room for one insert: a free node, the pool doubled if it is full. */
static hxq_status dix_reserve(hxq_mem *mem, hxq__dix *x)
{
    size_t cap = hxds_tree_capacity(&x->t), ncap, nbytes;
    uint8_t *np;
    if (!hxds_tree_full(&x->t))
        return HXQ_OK;
    ncap = cap * 2;
    /* checked before the realloc, so the grow below cannot refuse */
    if (ncap <= cap || ncap >= HXDS_TREE_NIL || ncap > (size_t)-1 / (x->t.stride))
        return HXQ_E_NOMEM;
    nbytes = hxds_tree_pool_bytes(ncap, sizeof(dent));
    np = (uint8_t *)hxq__realloc(mem, x->pool, x->bytes, nbytes);
    if (!np)
        return HXQ_E_NOMEM;
    x->pool = np;
    x->bytes = nbytes;
    hxds_tree_grow(&x->t, np, nbytes);
    return HXQ_OK;
}

/* After dix_reserve: cannot fail (the offset makes every entry new). */
static void dix_insert(hxq__dix *x, const uint8_t *k, uint64_t off)
{
    dent e;
    memcpy(e.k, k, HXQ_IKEY);
    e.off = off;
    hxds_tree_insert(&x->t, &e);
}

/* Remove (k, off) if there; 1 if it was. Never allocates. */
static int dix_remove(hxq__dix *x, const uint8_t *k, uint64_t off)
{
    dent e;
    memcpy(e.k, k, HXQ_IKEY);
    e.off = off;
    return hxds_tree_remove(&x->t, &e, NULL);
}

hxq__ixpos hxq__dix_lower(const hxq__dix *x, const uint8_t k[HXQ_IKEY])
{
    hxq__ixpos p;
    dent e;
    memcpy(e.k, k, HXQ_IKEY);
    e.off = 0; /* before every entry with this key */
    p.node = hxds_tree_lower_bound(&x->t, &e);
    return p;
}

hxq__ixpos hxq__dix_upper(const hxq__dix *x, const uint8_t k[HXQ_IKEY])
{
    hxq__ixpos p;
    dent e;
    memcpy(e.k, k, HXQ_IKEY);
    e.off = UINT64_MAX; /* after every entry with this key */
    p.node = hxds_tree_upper_bound(&x->t, &e);
    return p;
}

int hxq__dix_at(const hxq__dix *x, hxq__ixpos pos, uint8_t k[HXQ_IKEY], uint64_t *off)
{
    dent e;
    if (pos.node == HXDS_TREE_NIL || !hxds_tree_get(&x->t, pos.node, &e))
        return 0;
    memcpy(k, e.k, HXQ_IKEY);
    if (off)
        *off = e.off;
    return 1;
}

void hxq__dix_next(const hxq__dix *x, hxq__ixpos *pos)
{
    if (pos->node != HXDS_TREE_NIL)
        pos->node = hxds_tree_next(&x->t, pos->node);
}

int hxq__dix_prev(const hxq__dix *x, hxq__ixpos *pos)
{
    uint32_t n = pos->node == HXDS_TREE_NIL ? hxds_tree_rbegin(&x->t)
                                            : hxds_tree_prev(&x->t, pos->node);
    if (n == HXDS_TREE_NIL)
        return 0;
    pos->node = n;
    return 1;
}

size_t hxq__dix_count(const hxq__dix *x)
{
    return hxds_tree_count(&x->t);
}

/* ---- per collection --------------------------------------------------------------------- */

void hxq__docs_ix_free(hxq_docs *d, hxq__collection *c)
{
    uint32_t i;
    for (i = 0; i < c->nix; i++) {
        hxq__cindex *x = &c->ix[i];
        dix_free(d->mem, x->ix);
        dix_free(d->mem, x->mapped);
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
    x->loaded = 0;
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

/* The entries of c's documents into each fresh[i] that is not NULL. */
static hxq_status fill(hxq_docs *d, hxq__collection *c, hxq__dix **fresh)
{
    uint32_t i;
    hxq_iter *it = NULL;
    hxq_buf v;
    const void *kp;
    uint32_t kl, vl;
    hxq_status s;
    hxq__buf_init(&v, d->mem);
    s = hxq__docs_iter(d, c->name, c->len, 1, &it); /* expired ones too */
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
    return s;
}

hxq_status hxq__docs_ix_build(hxq_docs *d, hxq__collection *c)
{
    hxq__dix *fresh[HXQ_MAX_INDEXES];
    uint32_t i, todo = 0;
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
    if (s == HXQ_OK)
        s = fill(d, c, fresh);
    for (i = 0; i < c->nix; i++) {
        if (!fresh[i])
            continue;
        if (s == HXQ_OK) {
            c->ix[i].ix = fresh[i];
            c->ix[i].loaded = 0; /* from the documents */
        }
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
            dix_remove(x->ix, ok, ch->old_off);
        if (put)
            dix_insert(x->ix, nk, off);
    }
}

/* Read the document record at off into b (its value). */
static hxq_status read_doc(hxq_docs *d, uint64_t off, hxq_buf *b)
{
    uint32_t kl, vl = 0;
    hxq_status s;
    b->n = 0;
    s = hxq__db_read_at(d->db, off, NULL, &kl, b->p, (uint32_t)b->cap, &vl);
    if (s == HXQ_E_TOO_LARGE) {
        if (hxq__buf_reserve(b, vl) != 0) {
            b->nomem = 0;
            return HXQ_E_NOMEM;
        }
        s = hxq__db_read_at(d->db, off, NULL, &kl, b->p, vl, &vl);
    }
    if (s == HXQ_OK)
        b->n = vl;
    return s;
}

hxq_status hxq__docs_ix_move(hxq_docs *d, hxq__collection *c, uint64_t old_off,
                             uint64_t new_off)
{
    uint32_t i;
    int any = 0;
    hxq_status s;
    for (i = 0; i < c->nix; i++)
        if (c->ix[i].ix)
            any = 1;
    if (!any)
        return HXQ_OK;
    if (old_off != HXQ_NOTE_NONE && (s = read_doc(d, old_off, &d->old)) != HXQ_OK)
        return s;
    if (new_off != HXQ_NOTE_NONE && (s = read_doc(d, new_off, &d->buf)) != HXQ_OK)
        return s;
    for (i = 0; i < c->nix; i++) {
        hxq__cindex *x = &c->ix[i];
        uint8_t ok[HXQ_IKEY], nk[HXQ_IKEY];
        if (!x->ix)
            continue;
        if (old_off != HXQ_NOTE_NONE) {
            if (hxq__ikey_doc(d->old.p, d->old.n, x->path, ok) != HXQ_OK)
                return HXQ_E_CORRUPT;
            dix_remove(x->ix, ok, old_off);
        }
        if (new_off != HXQ_NOTE_NONE) {
            if (hxq__ikey_doc(d->buf.p, d->buf.n, x->path, nk) != HXQ_OK)
                return HXQ_E_CORRUPT;
            s = dix_reserve(d->mem, x->ix);
            if (s != HXQ_OK)
                return s;
            dix_insert(x->ix, nk, new_off);
        }
    }
    return HXQ_OK;
}

hxq_status hxq__docs_ix_check(hxq_docs *d, hxq__collection *c, uint32_t i)
{
    static const uint8_t first[HXQ_IKEY] = { 0 };
    hxq__dix *fresh[HXQ_MAX_INDEXES];
    hxq__ixpos p, q;
    uint8_t a[HXQ_IKEY], b[HXQ_IKEY];
    uint64_t ao, bo;
    hxq_status s;
    memset(fresh, 0, sizeof fresh);
    fresh[i] = dix_new(d->mem);
    if (!fresh[i])
        return HXQ_E_NOMEM;
    s = fill(d, c, fresh);
    if (s == HXQ_OK && hxq__dix_count(fresh[i]) != hxq__dix_count(c->ix[i].ix))
        s = HXQ_E_CORRUPT;
    p = hxq__dix_lower(c->ix[i].ix, first);
    q = hxq__dix_lower(fresh[i], first);
    while (s == HXQ_OK && hxq__dix_at(c->ix[i].ix, p, a, &ao)) {
        if (!hxq__dix_at(fresh[i], q, b, &bo) || memcmp(a, b, HXQ_IKEY) != 0 || ao != bo)
            s = HXQ_E_CORRUPT;
        hxq__dix_next(c->ix[i].ix, &p);
        hxq__dix_next(fresh[i], &q);
    }
    dix_free(d->mem, fresh[i]);
    return s;
}

/* ---- through compactions ------------------------------------------------------------ */

hxq_status hxq__docs_ix_map(hxq_docs *d, const hxq__collection *c, hxq__cindex *x)
{
    static const uint8_t first[HXQ_IKEY] = { 0 };
    hxq__dix *m;
    hxq__ixpos p;
    uint8_t k[HXQ_IKEY];
    uint64_t off, noff;
    uint32_t kl;
    hxq_status s = HXQ_OK;
    dix_free(d->mem, x->mapped);
    x->mapped = NULL;
    if (!x->ix)
        return HXQ_OK;
    m = dix_new(d->mem);
    if (!m)
        return HXQ_E_NOMEM;
    /* each entry's record, by its key, where the copy has it; the order
     * within one value key may change, so into a new index */
    p = hxq__dix_lower(x->ix, first);
    while (s == HXQ_OK && hxq__dix_at(x->ix, p, k, &off)) {
        s = hxq__db_copy_offset(d->db, off, d->key, &kl, &noff);
        if (s == HXQ_OK && !hxq__docs_in_coll(d->key, kl, c->name, c->len))
            s = HXQ_E_CORRUPT;
        if (s == HXQ_OK)
            s = dix_reserve(d->mem, m);
        if (s == HXQ_OK)
            dix_insert(m, k, noff);
        hxq__dix_next(x->ix, &p);
    }
    if (s != HXQ_OK) {
        dix_free(d->mem, m);
        return s == HXQ_E_NOMEM ? s : HXQ_OK; /* not mapped: built when wanted */
    }
    x->mapped = m;
    return HXQ_OK;
}

void hxq__docs_ix_take_mapped(hxq_docs *d)
{
    uint32_t i, j;
    for (i = 0; i < d->n; i++)
        for (j = 0; j < d->c[i].nix; j++) {
            hxq__cindex *x = &d->c[i].ix[j];
            hxq__dix *m = x->mapped;
            x->mapped = NULL;
            hxq__docs_ix_unbuild_one(d, x);
            x->ix = m;
        }
}

void hxq__docs_ix_drop_mapped(hxq_docs *d)
{
    uint32_t i, j;
    for (i = 0; i < d->n; i++)
        for (j = 0; j < d->c[i].nix; j++) {
            hxq__cindex *x = &d->c[i].ix[j];
            dix_free(d->mem, x->mapped);
            x->mapped = NULL;
        }
}

/* ---- saved in checkpoints (7.0) ---------------------------------------------------- */

void hxq__docs_ix_save(const hxq__dix *x, hxq_buf *b)
{
    static const uint8_t first[HXQ_IKEY] = { 0 };
    hxq__ixpos p = hxq__dix_lower(x, first);
    uint8_t e[HXQ_IKEY + 8];
    uint64_t off;
    while (hxq__dix_at(x, p, e, &off)) {
        hxq__put_u64(e + HXQ_IKEY, off);
        hxq__buf_put(b, e, sizeof e);
        hxq__dix_next(x, &p);
    }
}

hxq_status hxq__docs_ix_load(hxq_docs *d, hxq__cindex *x, const uint8_t *e, size_t n,
                             uint64_t limit)
{
    hxq__dix *ix;
    size_t i;
    if (n % (HXQ_IKEY + 8) != 0)
        return HXQ_E_CORRUPT;
    ix = dix_new(d->mem);
    if (!ix)
        return HXQ_E_NOMEM;
    for (i = 0; i < n; i += HXQ_IKEY + 8) {
        uint64_t off = hxq__get_u64(e + i + HXQ_IKEY);
        hxq_status s;
        /* in the index's order, each a record before the checkpoint */
        int order = 1;
        if (i) { /* after the one before: by key, then offset */
            int c = memcmp(e + i - HXQ_IKEY - 8, e + i, HXQ_IKEY);
            order = c < 0 || (c == 0 && hxq__get_u64(e + i - 8) < off);
        }
        if (off < HXQ_HEADER_SIZE || off >= limit || !order) {
            dix_free(d->mem, ix);
            return HXQ_E_CORRUPT;
        }
        s = dix_reserve(d->mem, ix);
        if (s != HXQ_OK) {
            dix_free(d->mem, ix);
            return s;
        }
        dix_insert(ix, e + i, off);
    }
    x->ix = ix;
    x->loaded = 1;
    return HXQ_OK;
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
