/*
 * hxq_ordered.c - the ordered index: the live keys in key order, for range
 * and prefix iteration (docs/PLAN.md section 15).
 *
 * A node holds a key's first 16 bytes, its length and its record's offset,
 * in an hxds_tree (AVL) whose pool doubles when it fills. Two keys are
 * compared by those bytes and their lengths; only when both are longer
 * than 16 bytes and their first 16 bytes are equal is the rest read back
 * from storage, in chunks. The key a call is about (a put's, a delete's,
 * a seek's) is in memory, so it is never read. A read that fails inside a
 * comparison is kept in o->err; the tree may then be misordered, and the
 * caller drops it (it is derived state, built again when next wanted). A
 * lookup that fails leaves the tree as it was.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_internal.h"

#include "hxds_tree.h"

#include <string.h>

#define PRE 16           /* key bytes kept in a node */
#define CHUNK 256        /* key bytes compared per read past them */
#define FIRST_NODES 64
#define PROBE UINT64_MAX /* a node's off: the key is o->probe */

typedef struct onode
{
    uint64_t off;
    uint32_t klen;
    uint8_t pre[PRE];
} onode;

struct hxq_ordered
{
    hxds_tree t;
    hxq_mem *mem;
    uint8_t *pool;
    size_t bytes;
    hxq__key_read_fn read;
    void *ctx;
    const uint8_t *probe; /* the call's key bytes, for the node whose off */
    uint64_t probe_off;   /* is probe_off */
    hxq_status err;       /* a read failed inside a comparison */
    uint8_t chunk[2][CHUNK];
};

/* len bytes of n's key from pos: from the probe, or read into buf. */
static hxq_status key_bytes(hxq_ordered *o, const onode *n, uint32_t pos, uint32_t len,
                            uint8_t *buf, const uint8_t **out)
{
    hxq_status s;
    if (o->probe && n->off == o->probe_off) {
        *out = o->probe + pos;
        return HXQ_OK;
    }
    s = o->read(o->ctx, n->off, pos, buf, len);
    *out = buf;
    return s;
}

static int sign(int r)
{
    return r < 0 ? -1 : r > 0;
}

/* Bytewise: memcmp over the shorter length, then the shorter first. */
static int ocmp(const void *pa, const void *pb, void *user)
{
    const onode *a = (const onode *)pa, *b = (const onode *)pb;
    hxq_ordered *o = (hxq_ordered *)user;
    uint32_t m = a->klen < b->klen ? a->klen : b->klen;
    int r = memcmp(a->pre, b->pre, m < PRE ? m : PRE);
    if (r)
        return sign(r);
    if (m > PRE) { /* both longer, and alike so far: read on */
        uint32_t pos = PRE;
        while (pos < m) {
            uint32_t len = m - pos < CHUNK ? m - pos : CHUNK;
            const uint8_t *x, *y;
            hxq_status s;
            if (o->err != HXQ_OK)
                return 0;
            s = key_bytes(o, a, pos, len, o->chunk[0], &x);
            if (s == HXQ_OK)
                s = key_bytes(o, b, pos, len, o->chunk[1], &y);
            if (s != HXQ_OK) {
                o->err = s;
                return 0;
            }
            r = memcmp(x, y, len);
            if (r)
                return sign(r);
            pos += len;
        }
    }
    return a->klen < b->klen ? -1 : a->klen > b->klen;
}

static void node(onode *n, const uint8_t *key, uint32_t klen, uint64_t off)
{
    memset(n, 0, sizeof *n);
    memcpy(n->pre, key, klen < PRE ? klen : PRE);
    n->klen = klen;
    n->off = off;
}

hxq_status hxq__ord_new(hxq_mem *mem, size_t n, hxq__key_read_fn read, void *ctx,
                        hxq_ordered **out)
{
    hxq_ordered *o;
    size_t cap = FIRST_NODES;
    *out = NULL;
    while (cap < n) {
        if (cap >= HXDS_TREE_NIL / 2)
            return HXQ_E_NOMEM;
        cap *= 2;
    }
    o = (hxq_ordered *)hxq__alloc(mem, sizeof *o);
    if (!o)
        return HXQ_E_NOMEM;
    memset(o, 0, sizeof *o);
    o->mem = mem;
    o->read = read;
    o->ctx = ctx;
    o->bytes = hxds_tree_pool_bytes(cap, sizeof(onode));
    o->pool = o->bytes ? (uint8_t *)hxq__alloc(mem, o->bytes) : NULL;
    if (!o->pool || !hxds_tree_init_user(&o->t, HXDS_TREE_AVL, ocmp, o, o->pool,
                                         o->bytes, sizeof(onode))) {
        hxq__free(mem, o->pool, o->bytes);
        hxq__free(mem, o, sizeof *o);
        return HXQ_E_NOMEM;
    }
    *out = o;
    return HXQ_OK;
}

void hxq__ord_free(hxq_ordered *o)
{
    hxq_mem *mem;
    if (!o)
        return;
    mem = o->mem;
    hxq__free(mem, o->pool, o->bytes);
    hxq__free(mem, o, sizeof *o);
}

void hxq__ord_set_ctx(hxq_ordered *o, hxq_mem *mem, hxq__key_read_fn read, void *ctx)
{
    o->mem = mem;
    o->read = read;
    o->ctx = ctx;
}

hxq_status hxq__ord_reserve(hxq_ordered *o, size_t n)
{
    size_t cap = hxds_tree_capacity(&o->t), ncap = cap, nbytes;
    uint8_t *np;
    if (n <= cap)
        return HXQ_OK;
    while (ncap < n) {
        if (ncap >= HXDS_TREE_NIL / 2)
            return HXQ_E_NOMEM;
        ncap *= 2;
    }
    /* checked before the realloc, so the grow below cannot refuse */
    if (ncap > (size_t)-1 / o->t.stride)
        return HXQ_E_NOMEM;
    nbytes = hxds_tree_pool_bytes(ncap, sizeof(onode));
    np = (uint8_t *)hxq__realloc(o->mem, o->pool, o->bytes, nbytes);
    if (!np)
        return HXQ_E_NOMEM;
    o->pool = np;
    o->bytes = nbytes;
    hxds_tree_grow(&o->t, np, nbytes);
    return HXQ_OK;
}

/* The end of a call: the error a comparison met, if any. */
static hxq_status done(hxq_ordered *o, hxq_status s)
{
    hxq_status e = o->err;
    o->probe = NULL;
    o->err = HXQ_OK;
    return e != HXQ_OK ? e : s;
}

hxq_status hxq__ord_put(hxq_ordered *o, const void *key, uint32_t klen, uint64_t off)
{
    onode n;
    hxq_status s = HXQ_OK;
    node(&n, (const uint8_t *)key, klen, PROBE);
    o->probe = (const uint8_t *)key;
    o->probe_off = PROBE;
    hxds_tree_remove(&o->t, &n, NULL); /* the key's node, if it has one */
    if (o->err == HXQ_OK) {
        n.off = off;
        o->probe_off = off;
        if (!hxds_tree_insert(&o->t, &n))
            s = HXQ_E_NOMEM; /* never after a reserve */
    }
    return done(o, s);
}

hxq_status hxq__ord_delete(hxq_ordered *o, const void *key, uint32_t klen)
{
    onode n;
    hxq_status s;
    node(&n, (const uint8_t *)key, klen, PROBE);
    o->probe = (const uint8_t *)key;
    o->probe_off = PROBE;
    s = hxds_tree_remove(&o->t, &n, NULL) ? HXQ_OK : HXQ_NOT_FOUND;
    return done(o, s);
}

hxq_status hxq__ord_add(hxq_ordered *o, const uint8_t *pre, uint32_t klen, uint64_t off)
{
    onode n;
    hxq_status s = HXQ_OK;
    node(&n, pre, klen, off);
    o->probe = NULL;
    if (!hxds_tree_insert(&o->t, &n))
        s = hxds_tree_full(&o->t) ? HXQ_E_NOMEM : HXQ_E_CORRUPT; /* a key twice */
    return done(o, s);
}

uint32_t hxq__ord_seek(hxq_ordered *o, const void *key, uint32_t klen, int upper,
                       hxq_status *s)
{
    onode n;
    uint32_t c;
    node(&n, (const uint8_t *)key, klen, PROBE);
    o->probe = (const uint8_t *)key;
    o->probe_off = PROBE;
    c = upper ? hxds_tree_upper_bound(&o->t, &n) : hxds_tree_lower_bound(&o->t, &n);
    *s = done(o, HXQ_OK);
    return c;
}

uint32_t hxq__ord_first(const hxq_ordered *o)
{
    return hxds_tree_begin(&o->t);
}

uint32_t hxq__ord_last(const hxq_ordered *o)
{
    return hxds_tree_rbegin(&o->t);
}

uint32_t hxq__ord_next(const hxq_ordered *o, uint32_t c)
{
    return hxds_tree_next(&o->t, c);
}

uint32_t hxq__ord_prev(const hxq_ordered *o, uint32_t c)
{
    return hxds_tree_prev(&o->t, c);
}

uint64_t hxq__ord_off(const hxq_ordered *o, uint32_t c)
{
    onode n;
    hxds_tree_get(&o->t, c, &n);
    return n.off;
}

uint32_t hxq__ord_klen(const hxq_ordered *o, uint32_t c)
{
    onode n;
    hxds_tree_get(&o->t, c, &n);
    return n.klen;
}

size_t hxq__ord_count(const hxq_ordered *o)
{
    return hxds_tree_count(&o->t);
}

size_t hxq__ord_bytes(const hxq_ordered *o)
{
    return o ? sizeof *o + o->bytes : 0;
}
