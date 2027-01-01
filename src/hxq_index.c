/*
 * hxq_index.c - the key index: key hash + record offset, on hxds' avlhash.
 * Keys stay in storage; a real hash collision is settled by reading them
 * back (hxq_internal.h has the contract).
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_internal.h"

#include <string.h>

#define HXQ_INDEX_MIN 4u
#define HXQ_INDEX_DEFAULT 64u

uint64_t hxq__hash64(const void *key, uint32_t klen)
{
    const uint8_t *p = (const uint8_t *)key;
    uint64_t h = 0xcbf29ce484222325ull;
    uint32_t i;
    for (i = 0; i < klen; i++)
    {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

/* ---- avlhash callbacks; user is the hxq_index ---------------------------- */

static uint64_t ix_hash(const void *e, void *user)
{
    (void)user;
    return ((const hxq_ientry *)e)->hash;
}

/* A read failed: remember the first error, and order consistently. */
static int ix_fail(hxq_index *ix, hxq_status st)
{
    if (ix->err == HXQ_OK)
        ix->err = st;
    return -1;
}

/*
 * (hash, klen, key bytes). `a` is the call's entry, whose bytes are
 * ix->probe, except during a rehash (probe NULL), when both are stored.
 */
static int ix_cmp(const void *pa, const void *pb, void *user)
{
    hxq_index *ix = (hxq_index *)user;
    const hxq_ientry *a = (const hxq_ientry *)pa;
    const hxq_ientry *b = (const hxq_ientry *)pb;
    uint32_t pos;

    if (a->hash != b->hash)
        return a->hash < b->hash ? -1 : 1;
    if (a->klen != b->klen)
        return a->klen < b->klen ? -1 : 1;

    for (pos = 0; pos < a->klen; pos += HXQ_INDEX_CHUNK)
    {
        uint32_t n = a->klen - pos;
        const uint8_t *ka;
        hxq_status st;
        int r;
        if (n > HXQ_INDEX_CHUNK)
            n = HXQ_INDEX_CHUNK;
        if (ix->probe)
        {
            ka = (const uint8_t *)ix->probe + pos;
        }
        else
        {
            st = ix->read(ix->read_ctx, a->off, pos, ix->chunk[0], n);
            if (st != HXQ_OK)
                return ix_fail(ix, st);
            ka = ix->chunk[0];
        }
        st = ix->read(ix->read_ctx, b->off, pos, ix->chunk[1], n);
        if (st != HXQ_OK)
            return ix_fail(ix, st);
        r = memcmp(ka, ix->chunk[1], n);
        if (r != 0 && ix->check)
        { /* damage never just hides a key */
            int same = 0;
            st = ix->check(ix->read_ctx, b->off, ix->probe, a->klen, &same);
            if (st != HXQ_OK)
                return ix_fail(ix, st);
            if (same)
                return 0;
        }
        if (r != 0)
            return r < 0 ? -1 : 1;
    }
    return 0;
}

/* ---- buffers --------------------------------------------------------------- */

static size_t pool_bytes(uint32_t cap)
{
    return hxds_avlhash_pool_bytes(cap, sizeof(hxq_ientry));
}

/* New buckets + pool for `cap` entries, or HXQ_E_NOMEM. */
static hxq_status ix_buffers(hxq_index *ix, uint32_t cap, uint32_t **buckets,
                             void **pool)
{
    *buckets = (uint32_t *)hxq__alloc_array(ix->mem, cap, sizeof(uint32_t));
    *pool = hxq__alloc_array(ix->mem, cap,
                             HXDS_AVLHASH_NODE_OVERHEAD + sizeof(hxq_ientry));
    if (!*buckets || !*pool)
    {
        hxq__free(ix->mem, *buckets, (size_t)cap * sizeof(uint32_t));
        hxq__free(ix->mem, *pool, pool_bytes(cap));
        return HXQ_E_NOMEM;
    }
    return HXQ_OK;
}

static void ix_release(hxq_index *ix, const hxds_avlhash *h)
{
    hxq__free(ix->mem, h->buckets, h->n_buckets * sizeof(uint32_t));
    hxq__free(ix->mem, h->pool, pool_bytes((uint32_t)h->capacity));
}

hxq_status hxq__index_init(hxq_index *ix, hxq_mem *mem, uint32_t initial,
                           hxq__key_hash_fn hash, hxq__key_read_fn read,
                           void *read_ctx)
{
    uint32_t *buckets;
    void *pool;
    hxq_status st;

    if (!ix || !mem || !read)
        return HXQ_E_INVALID;
    if (initial == 0)
        initial = HXQ_INDEX_DEFAULT;
    if (initial < HXQ_INDEX_MIN)
        initial = HXQ_INDEX_MIN;
    if (initial > 0x40000000u)
        return HXQ_E_NOMEM;

    memset(ix, 0, sizeof *ix);
    ix->mem = mem;
    ix->hash = hash ? hash : hxq__hash64;
    ix->read = read;
    ix->read_ctx = read_ctx;
    ix->err = HXQ_OK;

    st = ix_buffers(ix, initial, &buckets, &pool);
    if (st != HXQ_OK)
        return st;
    /* one bucket per entry slot: a load factor of at most 1 */
    if (!hxds_avlhash_init(&ix->h, buckets, initial, ix_hash, ix_cmp, ix, pool,
                           pool_bytes(initial), sizeof(hxq_ientry)))
    {
        hxq__free(mem, buckets, (size_t)initial * sizeof(uint32_t));
        hxq__free(mem, pool, pool_bytes(initial));
        return HXQ_E_INVALID;
    }
    return HXQ_OK;
}

size_t hxq__index_bytes(const hxq_index *ix)
{
    uint32_t cap = (uint32_t)hxds_avlhash_capacity(&ix->h);
    return (size_t)cap * sizeof(uint32_t) + pool_bytes(cap);
}

void hxq__index_free(hxq_index *ix)
{
    if (!ix || !ix->mem)
        return;
    ix_release(ix, &ix->h);
    memset(&ix->h, 0, sizeof ix->h);
    ix->mem = NULL;
}

/* Double the table. The old one is untouched unless this succeeds. */
static hxq_status ix_grow(hxq_index *ix)
{
    uint32_t cap = (uint32_t)hxds_avlhash_capacity(&ix->h);
    uint32_t *buckets;
    void *pool;
    hxds_avlhash grown;
    hxq_status st;

    if (cap > 0x40000000u)
        return HXQ_E_NOMEM;
    cap *= 2;
    st = ix_buffers(ix, cap, &buckets, &pool);
    if (st != HXQ_OK)
        return st;

    ix->probe = NULL; /* both sides of every comparison are stored keys */
    ix->err = HXQ_OK;
    if (!hxds_avlhash_rehash_into(&grown, &ix->h, buckets, cap, pool,
                                  pool_bytes(cap)))
    {
        st = ix->err != HXQ_OK ? ix->err : HXQ_E_CORRUPT;
        hxq__free(ix->mem, buckets, (size_t)cap * sizeof(uint32_t));
        hxq__free(ix->mem, pool, pool_bytes(cap));
        return st;
    }
    if (ix->err != HXQ_OK)
    {
        /* a read failed, so the copy may be misordered: drop it */
        st = ix->err;
        ix_release(ix, &grown);
        return st;
    }
    ix_release(ix, &ix->h);
    ix->h = grown;
    return HXQ_OK;
}

hxq_status hxq__index_reserve(hxq_index *ix, size_t n)
{
    if (ix->broken)
        return HXQ_E_IO;
    while (hxds_avlhash_capacity(&ix->h) < n)
    {
        hxq_status st = ix_grow(ix);
        if (st != HXQ_OK)
            return st;
    }
    return HXQ_OK;
}

/* Find key's entry: *e is filled for a later insert, *found the stored one. */
static hxq_status ix_lookup(hxq_index *ix, const void *key, uint32_t klen,
                            hxq_ientry *e, hxq_ientry **found)
{
    if (ix->broken)
        return HXQ_E_IO;
    if (!key || klen == 0)
        return HXQ_E_INVALID;
    e->hash = ix->hash(key, klen);
    e->off = 0;
    e->klen = klen;
    e->vlen = 0;
    ix->probe = key;
    ix->err = HXQ_OK;
    *found = (hxq_ientry *)hxds_avlhash_get(&ix->h, e);
    ix->probe = NULL;
    return ix->err;
}

hxq_status hxq__index_get(hxq_index *ix, const void *key, uint32_t klen,
                          uint64_t *off, uint32_t *vlen)
{
    hxq_ientry e, *p;
    hxq_status st = ix_lookup(ix, key, klen, &e, &p);
    if (st != HXQ_OK)
        return st;
    if (!p)
        return HXQ_NOT_FOUND;
    if (off)
        *off = p->off;
    if (vlen)
        *vlen = p->vlen;
    return HXQ_OK;
}

hxq_status hxq__index_find(hxq_index *ix, const void *key, uint32_t klen,
                           uint64_t *off)
{
    return hxq__index_get(ix, key, klen, off, NULL);
}

#define REC_SIZE(e) ((uint64_t)HXQ_RECORD_HEADER_SIZE + (e)->klen + (e)->vlen)

hxq_status hxq__index_put(hxq_index *ix, const void *key, uint32_t klen,
                          uint64_t off, uint32_t vlen)
{
    hxq_ientry e, *p;
    hxq_status st = ix_lookup(ix, key, klen, &e, &p);
    int ok;

    if (st != HXQ_OK)
        return st;
    if (p)
    {
        /* the key's newer record; hash and klen unchanged */
        ix->live_bytes -= REC_SIZE(p);
        p->off = off;
        p->vlen = vlen;
        ix->live_bytes += REC_SIZE(p);
        return HXQ_OK;
    }
    if (hxds_avlhash_full(&ix->h))
    {
        st = ix_grow(ix);
        if (st != HXQ_OK)
            return st;
    }

    e.off = off;
    e.vlen = vlen;
    ix->probe = key;
    ix->err = HXQ_OK;
    ok = hxds_avlhash_insert(&ix->h, &e);
    ix->probe = NULL;
    if (ix->err != HXQ_OK || !ok)
    {
        ix->broken = 1;
        return ix->err != HXQ_OK ? ix->err : HXQ_E_CORRUPT;
    }
    ix->live_bytes += REC_SIZE(&e);
    return HXQ_OK;
}

hxq_status hxq__index_delete(hxq_index *ix, const void *key, uint32_t klen)
{
    hxq_ientry e, gone;
    int removed;

    if (ix->broken)
        return HXQ_E_IO;
    if (!key || klen == 0)
        return HXQ_E_INVALID;
    e.hash = ix->hash(key, klen);
    e.off = 0;
    e.klen = klen;
    e.vlen = 0;
    ix->probe = key;
    ix->err = HXQ_OK;
    removed = hxds_avlhash_remove(&ix->h, &e, &gone);
    ix->probe = NULL;
    /* a removal only happens on an exact match, read without error */
    if (removed)
    {
        ix->live_bytes -= REC_SIZE(&gone);
        return HXQ_OK;
    }
    return ix->err != HXQ_OK ? ix->err : HXQ_NOT_FOUND;
}

hxq_status hxq__index_load(hxq_index *ix, uint64_t hash, uint64_t off,
                           uint32_t klen, uint32_t vlen)
{
    hxq_ientry e;
    int ok;
    hxq_status st;
    if (ix->broken)
        return HXQ_E_IO;
    if (klen == 0)
        return HXQ_E_CORRUPT;
    if (hxds_avlhash_full(&ix->h))
    {
        st = ix_grow(ix);
        if (st != HXQ_OK)
            return st;
    }
    e.hash = hash;
    e.off = off;
    e.klen = klen;
    e.vlen = vlen;
    ix->probe = NULL; /* both keys are read back, as in a rehash */
    ix->err = HXQ_OK;
    ok = hxds_avlhash_insert(&ix->h, &e);
    if (ix->err != HXQ_OK)
    {
        ix->broken = 1;
        return ix->err;
    }
    if (!ok)
        return HXQ_E_CORRUPT; /* the same key twice */
    ix->live_bytes += REC_SIZE(&e);
    return HXQ_OK;
}

typedef struct each_ctx
{
    void (*visit)(const hxq_ientry *e, void *ctx);
    void *ctx;
} each_ctx;

static void each_visit(const void *elem, void *user)
{
    const each_ctx *c = (const each_ctx *)user;
    c->visit((const hxq_ientry *)elem, c->ctx);
}

void hxq__index_each(const hxq_index *ix,
                     void (*visit)(const hxq_ientry *e, void *ctx), void *ctx)
{
    each_ctx c;
    c.visit = visit;
    c.ctx = ctx;
    hxds_avlhash_foreach(&ix->h, each_visit, &c);
}

size_t hxq__index_count(const hxq_index *ix)
{
    return ix ? hxds_avlhash_count(&ix->h) : 0;
}

uint64_t hxq__index_live_bytes(const hxq_index *ix)
{
    return ix ? ix->live_bytes : 0;
}
