/*
 * index: the key index on hxds' avlhash. Keys live in a fake log (a byte
 * buffer; a key's offset is where its bytes start) and are read back
 * through the index's read callback, which can be told to fail. Forced
 * collisions use a hash that returns 0.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxq_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- a counting allocator that can be told to fail --------------------- */

typedef struct
{
    long calls;      /* alloc + realloc calls that reached it */
    long live;       /* blocks outstanding */
    size_t bytes;    /* bytes outstanding, by the sizes hxql passes */
    long fail_after; /* < 0: never; otherwise fail once calls reaches it */
} counting;

static void *c_alloc(void *user, size_t size)
{
    counting *c = (counting *)user;
    if (c->fail_after >= 0 && c->calls >= c->fail_after)
        return NULL;
    c->calls++;
    c->live++;
    c->bytes += size;
    return malloc(size);
}

static void *c_realloc(void *user, void *p, size_t old_size, size_t new_size)
{
    counting *c = (counting *)user;
    void *q;
    if (c->fail_after >= 0 && c->calls >= c->fail_after)
        return NULL;
    c->calls++;
    q = realloc(p, new_size);
    if (q)
        c->bytes = c->bytes - old_size + new_size;
    return q;
}

static void c_free(void *user, void *p, size_t size)
{
    counting *c = (counting *)user;
    c->live--;
    c->bytes -= size;
    free(p);
}

static hxq_mem counting_mem(counting *c, long fail_after)
{
    hxq_allocator a;
    hxq_mem m;
    memset(c, 0, sizeof *c);
    c->fail_after = fail_after;
    a.alloc = c_alloc;
    a.realloc = c_realloc;
    a.free = c_free;
    a.user = c;
    HXREQUIRE_EQ_INT(hxq__mem_init(&m, &a), HXQ_OK);
    return m;
}

/* ---- a fake log of keys ------------------------------------------------ */

#define LOG_MAX (1u << 20)

typedef struct
{
    uint8_t bytes[LOG_MAX];
    uint32_t size;
    long reads;      /* read calls */
    long fail_after; /* < 0: never; otherwise fail once reads reaches it */
} fake_log;

static fake_log *new_log(void)
{
    fake_log *l = (fake_log *)calloc(1, sizeof *l);
    HXREQUIRE(l != NULL);
    l->fail_after = -1;
    return l;
}

static hxq_status log_read(void *ctx, uint64_t off, uint32_t pos, void *buf,
                           uint32_t n)
{
    fake_log *l = (fake_log *)ctx;
    if (l->fail_after >= 0 && l->reads >= l->fail_after)
        return HXQ_E_IO;
    l->reads++;
    if (off + pos + n > l->size)
        return HXQ_E_CORRUPT;
    memcpy(buf, l->bytes + off + pos, n);
    return HXQ_OK;
}

/* Append key bytes; returns their offset. */
static uint64_t log_add(fake_log *l, const void *key, uint32_t klen)
{
    uint64_t off = l->size;
    HXREQUIRE(l->size + klen <= LOG_MAX);
    memcpy(l->bytes + l->size, key, klen);
    l->size += klen;
    return off;
}

/* put through the log: the key's bytes, then the index entry */
static hxq_status log_put(hxq_index *ix, fake_log *l, const char *key,
                          uint32_t klen, uint64_t *off)
{
    uint64_t o = log_add(l, key, klen);
    if (off)
        *off = o;
    return hxq__index_put(ix, key, klen, o);
}

static uint64_t hash_zero(const void *key, uint32_t klen)
{
    (void)key;
    (void)klen;
    return 0;
}

static void key_name(char *buf, size_t cap, unsigned i)
{
    snprintf(buf, cap, "key-%05u", i); /* all 9 bytes: same length */
}

/* ---- tests ------------------------------------------------------------- */

HXTEST(hash64_is_fnv1a)
{
    HXCHECK_EQ_UINT(hxq__hash64("", 0), 0xcbf29ce484222325ull);
    HXCHECK_EQ_UINT(hxq__hash64("a", 1), 0xaf63dc4c8601ec8cull);
    HXCHECK_EQ_UINT(hxq__hash64("foobar", 6), 0x85944171f73967e8ull);
}

HXTEST(init_rejects_bad_args)
{
    counting c;
    hxq_mem m = counting_mem(&c, -1);
    hxq_index ix;
    HXCHECK_EQ_INT(hxq__index_init(NULL, &m, 0, NULL, log_read, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__index_init(&ix, NULL, 0, NULL, log_read, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__index_init(&ix, &m, 0, NULL, NULL, NULL), HXQ_E_INVALID);

    m = counting_mem(&c, 1); /* the pool allocation fails */
    HXCHECK_EQ_INT(hxq__index_init(&ix, &m, 0, NULL, log_read, NULL), HXQ_E_NOMEM);
    HXCHECK_EQ_INT(c.live, 0);
}

HXTEST(put_find_delete)
{
    counting c;
    hxq_mem m = counting_mem(&c, -1);
    fake_log *l = new_log();
    hxq_index ix;
    uint64_t off, o1, o2;

    HXREQUIRE_EQ_INT(hxq__index_init(&ix, &m, 0, NULL, log_read, l), HXQ_OK);
    HXCHECK_EQ_INT(hxq__index_find(&ix, "a", 1, &off), HXQ_NOT_FOUND);
    HXREQUIRE_EQ_INT(log_put(&ix, l, "alpha", 5, &o1), HXQ_OK);
    HXREQUIRE_EQ_INT(log_put(&ix, l, "beta", 4, &o2), HXQ_OK);
    HXCHECK_EQ_INT((int)hxq__index_count(&ix), 2);

    HXCHECK_EQ_INT(hxq__index_find(&ix, "alpha", 5, &off), HXQ_OK);
    HXCHECK_EQ_UINT(off, o1);
    HXCHECK_EQ_INT(hxq__index_find(&ix, "beta", 4, &off), HXQ_OK);
    HXCHECK_EQ_UINT(off, o2);
    HXCHECK_EQ_INT(hxq__index_find(&ix, "alph", 4, &off), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq__index_find(&ix, "alpha", 5, NULL), HXQ_OK);

    HXCHECK_EQ_INT(hxq__index_find(&ix, NULL, 1, &off), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__index_find(&ix, "x", 0, &off), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__index_put(&ix, "x", 0, 0), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__index_delete(&ix, NULL, 1), HXQ_E_INVALID);

    HXCHECK_EQ_INT(hxq__index_delete(&ix, "alpha", 5), HXQ_OK);
    HXCHECK_EQ_INT(hxq__index_delete(&ix, "alpha", 5), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq__index_find(&ix, "alpha", 5, &off), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT((int)hxq__index_count(&ix), 1);

    hxq__index_free(&ix);
    hxq__index_free(&ix); /* twice is harmless */
    HXCHECK_EQ_INT(c.live, 0);
    HXCHECK_EQ_UINT(c.bytes, 0);
    free(l);
}

HXTEST(put_existing_key_moves_its_offset)
{
    counting c;
    hxq_mem m = counting_mem(&c, -1);
    fake_log *l = new_log();
    hxq_index ix;
    uint64_t off, newer;

    HXREQUIRE_EQ_INT(hxq__index_init(&ix, &m, 0, hash_zero, log_read, l), HXQ_OK);
    HXREQUIRE_EQ_INT(log_put(&ix, l, "k1", 2, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(log_put(&ix, l, "k2", 2, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(log_put(&ix, l, "k1", 2, &newer), HXQ_OK); /* a newer record */
    HXCHECK_EQ_INT((int)hxq__index_count(&ix), 2);
    HXREQUIRE_EQ_INT(hxq__index_find(&ix, "k1", 2, &off), HXQ_OK);
    HXCHECK_EQ_UINT(off, newer);
    hxq__index_free(&ix);
    HXCHECK_EQ_INT(c.live, 0);
    free(l);
}

/* Every key hashes to 0: order and lookup come from the keys in the log. */
HXTEST(forced_collisions)
{
    counting c;
    hxq_mem m = counting_mem(&c, -1);
    fake_log *l = new_log();
    hxq_index ix;
    uint64_t offs[500], off;
    char k[16];
    unsigned i;

    HXREQUIRE_EQ_INT(hxq__index_init(&ix, &m, 0, hash_zero, log_read, l), HXQ_OK);
    for (i = 0; i < 500; i++)
    {
        key_name(k, sizeof k, i);
        HXREQUIRE_EQ_INT(log_put(&ix, l, k, 9, &offs[i]), HXQ_OK);
    }
    /* other lengths collide too */
    HXREQUIRE_EQ_INT(log_put(&ix, l, "key-0", 5, &off), HXQ_OK);
    HXCHECK_EQ_INT((int)hxq__index_count(&ix), 501);
    HXCHECK(l->reads > 0);

    for (i = 0; i < 500; i++)
    {
        key_name(k, sizeof k, i);
        HXREQUIRE_EQ_INT(hxq__index_find(&ix, k, 9, &off), HXQ_OK);
        HXREQUIRE_EQ_UINT(off, offs[i]);
    }
    HXCHECK_EQ_INT(hxq__index_find(&ix, "key-99999", 9, &off), HXQ_NOT_FOUND);
    for (i = 0; i < 500; i += 2)
    {
        key_name(k, sizeof k, i);
        HXREQUIRE_EQ_INT(hxq__index_delete(&ix, k, 9), HXQ_OK);
    }
    for (i = 0; i < 500; i++)
    {
        key_name(k, sizeof k, i);
        HXREQUIRE_EQ_INT(hxq__index_find(&ix, k, 9, &off),
                         i % 2 ? HXQ_OK : HXQ_NOT_FOUND);
        if (i % 2)
            HXREQUIRE_EQ_UINT(off, offs[i]);
    }
    hxq__index_free(&ix);
    HXCHECK_EQ_INT(c.live, 0);
    free(l);
}

/* Colliding keys longer than one compare chunk, differing only at the end. */
HXTEST(long_colliding_keys)
{
    counting c;
    hxq_mem m = counting_mem(&c, -1);
    fake_log *l = new_log();
    hxq_index ix;
    char k[3 * HXQ_INDEX_CHUNK + 7];
    uint64_t offs[20], off;
    unsigned i;

    HXREQUIRE_EQ_INT(hxq__index_init(&ix, &m, 4, hash_zero, log_read, l), HXQ_OK);
    memset(k, 'x', sizeof k);
    for (i = 0; i < 20; i++)
    {
        k[sizeof k - 1] = (char)('a' + i);
        HXREQUIRE_EQ_INT(log_put(&ix, l, k, sizeof k, &offs[i]), HXQ_OK);
    }
    for (i = 0; i < 20; i++)
    {
        k[sizeof k - 1] = (char)('a' + i);
        HXREQUIRE_EQ_INT(hxq__index_find(&ix, k, sizeof k, &off), HXQ_OK);
        HXREQUIRE_EQ_UINT(off, offs[i]);
    }
    k[sizeof k - 1] = 'z';
    HXCHECK_EQ_INT(hxq__index_find(&ix, k, sizeof k, &off), HXQ_NOT_FOUND);
    hxq__index_free(&ix);
    HXCHECK_EQ_INT(c.live, 0);
    free(l);
}

static void growth_run(hxq__key_hash_fn hash, unsigned n)
{
    counting c;
    hxq_mem m = counting_mem(&c, -1);
    fake_log *l = new_log();
    hxq_index ix;
    uint64_t *offs = (uint64_t *)malloc(n * sizeof *offs), off;
    char k[16];
    unsigned i;

    HXREQUIRE(offs != NULL);
    HXREQUIRE_EQ_INT(hxq__index_init(&ix, &m, 4, hash, log_read, l), HXQ_OK);
    for (i = 0; i < n; i++)
    {
        key_name(k, sizeof k, i);
        HXREQUIRE_EQ_INT(log_put(&ix, l, k, 9, &offs[i]), HXQ_OK);
    }
    HXCHECK_EQ_INT((int)hxq__index_count(&ix), (int)n);
    HXCHECK((unsigned)hxds_avlhash_capacity(&ix.h) >= n);
    HXCHECK_EQ_INT(c.live, 2); /* the old buffers were freed at each growth */
    for (i = 0; i < n; i++)
    {
        key_name(k, sizeof k, i);
        HXREQUIRE_EQ_INT(hxq__index_find(&ix, k, 9, &off), HXQ_OK);
        HXREQUIRE_EQ_UINT(off, offs[i]);
    }
    hxq__index_free(&ix);
    HXCHECK_EQ_INT(c.live, 0);
    HXCHECK_EQ_UINT(c.bytes, 0);
    free(offs);
    free(l);
}

HXTEST(grows_from_4_to_5000)
{
    growth_run(NULL, 5000);
}

HXTEST(grows_with_forced_collisions)
{
    growth_run(hash_zero, 600); /* every rehash re-reads the keys */
}

/* Each failing allocation during growth: NOMEM, the index as it was. */
HXTEST(growth_allocation_failure_keeps_index)
{
    int which;
    for (which = 0; which < 2; which++) /* the buckets, then the pool */
    {
        counting c;
        hxq_mem m = counting_mem(&c, -1);
        fake_log *l = new_log();
        hxq_index ix;
        uint64_t offs[8], off;
        char k[16];
        unsigned i;

        HXREQUIRE_EQ_INT(hxq__index_init(&ix, &m, 8, hash_zero, log_read, l), HXQ_OK);
        for (i = 0; i < 8; i++)
        {
            key_name(k, sizeof k, i);
            HXREQUIRE_EQ_INT(log_put(&ix, l, k, 9, &offs[i]), HXQ_OK);
        }
        HXREQUIRE(hxds_avlhash_full(&ix.h));

        c.fail_after = c.calls + which;
        key_name(k, sizeof k, 8);
        HXCHECK_EQ_INT(log_put(&ix, l, k, 9, NULL), HXQ_E_NOMEM);
        HXCHECK_EQ_INT(c.live, 2); /* nothing leaked */
        HXCHECK_EQ_INT((int)hxq__index_count(&ix), 8);
        HXCHECK_EQ_INT(hxq__index_find(&ix, k, 9, &off), HXQ_NOT_FOUND);
        for (i = 0; i < 8; i++)
        {
            key_name(k, sizeof k, i);
            HXREQUIRE_EQ_INT(hxq__index_find(&ix, k, 9, &off), HXQ_OK);
            HXREQUIRE_EQ_UINT(off, offs[i]);
        }
        /* an existing key still updates without growing */
        HXCHECK_EQ_INT(hxq__index_put(&ix, "key-00003", 9, offs[3]), HXQ_OK);

        c.fail_after = -1; /* memory again: the same put works */
        key_name(k, sizeof k, 8);
        HXCHECK_EQ_INT(log_put(&ix, l, k, 9, NULL), HXQ_OK);
        HXCHECK_EQ_INT((int)hxq__index_count(&ix), 9);
        hxq__index_free(&ix);
        HXCHECK_EQ_INT(c.live, 0);
        free(l);
    }
}

HXTEST(read_error_on_find_and_delete_changes_nothing)
{
    counting c;
    hxq_mem m = counting_mem(&c, -1);
    fake_log *l = new_log();
    hxq_index ix;
    uint64_t off;
    char k[16];
    unsigned i;

    HXREQUIRE_EQ_INT(hxq__index_init(&ix, &m, 0, hash_zero, log_read, l), HXQ_OK);
    for (i = 0; i < 20; i++)
    {
        key_name(k, sizeof k, i);
        HXREQUIRE_EQ_INT(log_put(&ix, l, k, 9, NULL), HXQ_OK);
    }
    l->fail_after = l->reads;
    HXCHECK_EQ_INT(hxq__index_find(&ix, "key-00007", 9, &off), HXQ_E_IO);
    HXCHECK_EQ_INT(hxq__index_delete(&ix, "key-00007", 9), HXQ_E_IO);
    HXCHECK_EQ_INT(log_put(&ix, l, "key-00099", 9, NULL), HXQ_E_IO);
    l->fail_after = -1;
    HXCHECK_EQ_INT((int)hxq__index_count(&ix), 20);
    HXCHECK_EQ_INT(hxq__index_find(&ix, "key-00007", 9, &off), HXQ_OK);
    HXCHECK_EQ_INT(hxq__index_find(&ix, "key-00099", 9, &off), HXQ_NOT_FOUND);
    hxq__index_free(&ix);
    HXCHECK_EQ_INT(c.live, 0);
    free(l);
}

/* A read error while rehashing: the grown copy is dropped, the index kept. */
HXTEST(read_error_during_growth_keeps_index)
{
    counting c;
    hxq_mem m = counting_mem(&c, -1);
    fake_log *l = new_log();
    hxq_index ix;
    uint64_t off;
    char k[16];
    long before;
    unsigned i;

    HXREQUIRE_EQ_INT(hxq__index_init(&ix, &m, 8, hash_zero, log_read, l), HXQ_OK);
    for (i = 0; i < 8; i++)
    {
        key_name(k, sizeof k, i);
        HXREQUIRE_EQ_INT(log_put(&ix, l, k, 9, NULL), HXQ_OK);
    }
    key_name(k, sizeof k, 8);
    (void)log_add(l, k, 9);
    before = l->reads;
    HXREQUIRE_EQ_INT(hxq__index_find(&ix, k, 9, NULL), HXQ_NOT_FOUND);
    /* the put's lookup reads as many as that find; fail in the rehash */
    l->fail_after = l->reads + (l->reads - before) + 1;
    HXCHECK_EQ_INT(hxq__index_put(&ix, k, 9, l->size - 9), HXQ_E_IO);
    l->fail_after = -1;
    HXCHECK_EQ_INT(c.live, 2);
    HXCHECK_EQ_INT((int)hxq__index_count(&ix), 8);
    HXCHECK_EQ_INT((int)hxds_avlhash_capacity(&ix.h), 8);
    for (i = 0; i < 8; i++)
    {
        key_name(k, sizeof k, i);
        HXREQUIRE_EQ_INT(hxq__index_find(&ix, k, 9, &off), HXQ_OK);
    }
    key_name(k, sizeof k, 8);
    HXCHECK_EQ_INT(hxq__index_put(&ix, k, 9, l->size - 9), HXQ_OK);
    HXCHECK_EQ_INT((int)hxq__index_count(&ix), 9);
    hxq__index_free(&ix);
    HXCHECK_EQ_INT(c.live, 0);
    free(l);
}

/* A read error in the insert itself, after its lookup succeeded: broken. */
HXTEST(read_error_during_insert_breaks_index)
{
    counting c;
    hxq_mem m = counting_mem(&c, -1);
    fake_log *l = new_log();
    hxq_index ix;
    char k[16];
    long before;
    unsigned i;

    HXREQUIRE_EQ_INT(hxq__index_init(&ix, &m, 64, hash_zero, log_read, l), HXQ_OK);
    for (i = 0; i < 20; i++)
    {
        key_name(k, sizeof k, i);
        HXREQUIRE_EQ_INT(log_put(&ix, l, k, 9, NULL), HXQ_OK);
    }
    key_name(k, sizeof k, 20);
    (void)log_add(l, k, 9);
    before = l->reads;
    HXREQUIRE_EQ_INT(hxq__index_find(&ix, k, 9, NULL), HXQ_NOT_FOUND);
    HXREQUIRE(l->reads > before);
    l->fail_after = l->reads + (l->reads - before); /* the insert's first read */
    HXCHECK_EQ_INT(hxq__index_put(&ix, k, 9, l->size - 9), HXQ_E_IO);
    l->fail_after = -1;
    HXCHECK_EQ_INT(hxq__index_find(&ix, "key-00001", 9, NULL), HXQ_E_IO);
    HXCHECK_EQ_INT(hxq__index_put(&ix, "key-00001", 9, 0), HXQ_E_IO);
    HXCHECK_EQ_INT(hxq__index_delete(&ix, "key-00001", 9), HXQ_E_IO);
    hxq__index_free(&ix);
    HXCHECK_EQ_INT(c.live, 0);
    free(l);
}

/* Random puts, overwrites and deletes against a plain array model. */
HXTEST(random_against_model)
{
    enum { NKEYS = 300, OPS = 20000 };
    counting c;
    hxq_mem m = counting_mem(&c, -1);
    fake_log *l = new_log();
    hxq_index ix;
    uint64_t model[NKEYS];
    int live[NKEYS];
    uint32_t rng = 12345;
    size_t count = 0;
    char k[16];
    int op;
    unsigned i;

    memset(live, 0, sizeof live);
    HXREQUIRE_EQ_INT(hxq__index_init(&ix, &m, 4, NULL, log_read, l), HXQ_OK);
    for (op = 0; op < OPS; op++)
    {
        uint64_t off;
        rng = rng * 1103515245u + 12345u;
        i = (rng >> 8) % NKEYS;
        key_name(k, sizeof k, i);
        if ((rng >> 24) % 3)
        {
            HXREQUIRE_EQ_INT(log_put(&ix, l, k, 9, &off), HXQ_OK);
            if (!live[i])
                count++;
            live[i] = 1;
            model[i] = off;
        }
        else
        {
            HXREQUIRE_EQ_INT(hxq__index_delete(&ix, k, 9),
                             live[i] ? HXQ_OK : HXQ_NOT_FOUND);
            if (live[i])
                count--;
            live[i] = 0;
        }
        HXREQUIRE_EQ_INT((int)hxq__index_count(&ix), (int)count);
    }
    for (i = 0; i < NKEYS; i++)
    {
        uint64_t off;
        key_name(k, sizeof k, i);
        HXREQUIRE_EQ_INT(hxq__index_find(&ix, k, 9, &off),
                         live[i] ? HXQ_OK : HXQ_NOT_FOUND);
        if (live[i])
            HXREQUIRE_EQ_UINT(off, model[i]);
    }
    hxq__index_free(&ix);
    HXCHECK_EQ_INT(c.live, 0);
    free(l);
}

HXTESTS_MAIN()
