/*
 * replica: hxq_apply, hxq_replica_pos, hxq_replica_reset, hxq_replicate.
 * A replica is the primary as of its stored position: checked against the
 * primary's own feed replayed up to there, step by step, through
 * compactions (resyncs), a replica of a replica, documents, the rules of
 * hxq_apply, and every allocation failing.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "test_key.h"
#include "hxq_internal.h"
#include "test_alloc.h"
#ifdef HXQ_ENABLE_DOCS
#  include "hxq_doc.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NKEYS 24

typedef struct state
{
    int live[NKEYS];
    char val[NKEYS][24];
} state;

static uint32_t rng = 1;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

static uint32_t kname(int k, char *out)
{
    return (uint32_t)sprintf(out, "k%02u", (unsigned)k % 100u);
}

static int key_index(const void *key, uint32_t klen)
{
    const char *k = (const char *)key;
    if (klen != 3 || k[0] != 'k' || k[1] < '0' || k[1] > '9' || k[2] < '0' || k[2] > '9')
        return -1;
    return (k[1] - '0') * 10 + (k[2] - '0');
}

static hxq_status open_ram(hxq_db **db, const hxq_allocator *a)
{
    hxq_options o;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.flags = HXQ_OPEN_RAM;
    o.alloc = a;
    o.checkpoint_bytes = 1024;
    return hxq_open(NULL, &o, db);
}

/* Random writes on the primary (single ones and transactions, some
 * rolled back), then a sync. */
static void churn(hxq_db *db, int units)
{
    int u;
    for (u = 0; u < units; u++) {
        int i, w = rnd() % 3 ? 1 : 2 + (int)(rnd() % 4), txn = w > 1;
        if (txn)
            HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
        for (i = 0; i < w; i++) {
            char key[8], v[24];
            uint32_t kl = kname((int)(rnd() % NKEYS), key);
            hxq_status s;
            if (rnd() % 3) {
                int vl = sprintf(v, "v%u", (unsigned)(rnd() % 100000));
                HXREQUIRE_EQ_INT(hxq_put(db, key, kl, v, (uint32_t)vl), HXQ_OK);
            } else {
                s = hxq_delete(db, key, kl);
                HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
            }
        }
        if (txn)
            HXREQUIRE_EQ_INT(rnd() % 4 ? hxq_commit(db) : hxq_rollback(db), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
}

/* What db holds now. */
static void state_of(hxq_db *db, state *st)
{
    int k;
    memset(st, 0, sizeof *st);
    for (k = 0; k < NKEYS; k++) {
        char key[8];
        uint32_t kl = kname(k, key), n = 0;
        hxq_status s = hxq_get(db, key, kl, st->val[k], sizeof st->val[k] - 1, &n);
        HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
        st->live[k] = s == HXQ_OK;
        if (st->live[k])
            st->val[k][n] = 0;
    }
}

/* The primary as of position p: its feed from the start of p's epoch,
 * replayed up to p (which must be a position it hands out). */
static void state_at(hxq_db *primary, const hxq_pos *p, state *st)
{
    hxq_feed *f = NULL;
    hxq_change c;
    hxq_pos at;
    hxq_status s;
    memset(st, 0, sizeof *st);
    HXREQUIRE_EQ_INT(hxq_feed_open(primary, NULL, &f), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_feed_pos(f, &at), HXQ_OK);
    HXREQUIRE_EQ_UINT(at.epoch, p->epoch);
    while (at.off < p->off) {
        int k;
        s = hxq_feed_next(f, &c);
        HXREQUIRE_EQ_INT(s, HXQ_OK);
        k = key_index(c.key, c.klen);
        HXREQUIRE(k >= 0);
        st->live[k] = c.op == HXQ_CHANGE_PUT;
        if (st->live[k]) {
            uint32_t n = 0;
            HXREQUIRE_EQ_INT(hxq_feed_value(f, st->val[k], sizeof st->val[k] - 1, &n), HXQ_OK);
            st->val[k][n] = 0;
        }
        if (c.last)
            HXREQUIRE_EQ_INT(hxq_feed_pos(f, &at), HXQ_OK);
    }
    HXREQUIRE_EQ_UINT(at.off, p->off);
    hxq_feed_close(f);
}

static int same(const state *a, const state *b)
{
    int k;
    for (k = 0; k < NKEYS; k++)
        if (a->live[k] != b->live[k] || (a->live[k] && strcmp(a->val[k], b->val[k]) != 0))
            return 0;
    return 1;
}

/* Every key of the replica is one of the primary's (no strays). */
static uint64_t keys_of(hxq_db *db)
{
    hxq_iter *it = NULL;
    const void *k;
    uint32_t kl;
    uint64_t n = 0;
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
    while (hxq_iter_next(it, &k, &kl, NULL) == HXQ_OK)
        if (!(kl == 2 && memcmp(k, "\0r", 2) == 0))
            n++;
    hxq_iter_close(it);
    return n;
}

/* ---- the tests ---------------------------------------------------------------- */

/* Step by step (a few units at a time), the replica is the primary as of
 * its position; caught up, it is the primary. Compactions on the way
 * make it start again from a full copy. */
static void replica_is_the_primary_as_of_its_position_body(void)
{
    hxq_db *p = NULL, *r = NULL;
    int round, resyncs = 0;
    rng = 101;
    HXREQUIRE_EQ_INT(open_ram(&p, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(open_ram(&r, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(r, "stray", 5, "x", 1), HXQ_OK); /* gone at the first copy */
    for (round = 0; round < 40; round++) {
        uint64_t applied = 0, max = rnd() % 4;
        hxq_pos at;
        state want, got;
        churn(p, 5 + (int)(rnd() % 10));
        if (round % 9 == 8) {
            HXREQUIRE_EQ_INT(hxq_compact(p), HXQ_OK);
            resyncs++;
        }
        do { /* a few units at a time: each stop is a position of the primary */
            HXREQUIRE_EQ_INT(hxq_replicate(p, r, max ? max : 0, &applied), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_replica_pos(r, &at), HXQ_OK);
            state_at(p, &at, &want);
            state_of(r, &got);
            HXREQUIRE(same(&want, &got));
        } while (max && applied == max);
        state_of(p, &want); /* caught up */
        HXREQUIRE(same(&want, &got));
        HXREQUIRE_EQ_UINT(keys_of(r), hxq_count(p));
        HXCHECK_EQ_INT(hxq_exists(r, "stray", 5), HXQ_NOT_FOUND);
    }
    HXCHECK(resyncs >= 4);
    hxq_close(p);
    hxq_close(r);
}

HXTEST(replica_is_the_primary_as_of_its_position, .timeout_ms = 120000)
{
    test_key = NULL;
    replica_is_the_primary_as_of_its_position_body();
}

HXTEST(replica_is_the_primary_as_of_its_position_encrypted, .timeout_ms = 120000)
{
    tk_run(replica_is_the_primary_as_of_its_position_body);
}

/* A replica of a replica: the first's own position key is not passed on. */
static void a_replica_of_a_replica_body(void)
{
    hxq_db *p = NULL, *r1 = NULL, *r2 = NULL;
    int round;
    rng = 211;
    HXREQUIRE_EQ_INT(open_ram(&p, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(open_ram(&r1, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(open_ram(&r2, NULL), HXQ_OK);
    for (round = 0; round < 12; round++) {
        state a, b;
        hxq_pos p1, p2;
        churn(p, 10);
        if (round == 5)
            HXREQUIRE_EQ_INT(hxq_compact(p), HXQ_OK);
        if (round == 8)
            HXREQUIRE_EQ_INT(hxq_compact(r1), HXQ_OK); /* the second resyncs from the first */
        HXREQUIRE_EQ_INT(hxq_replicate(p, r1, 0, NULL), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_sync(r1), HXQ_OK); /* what r1's feed may give */
        HXREQUIRE_EQ_INT(hxq_replicate(r1, r2, 0, NULL), HXQ_OK);
        state_of(p, &a);
        state_of(r2, &b);
        HXREQUIRE(same(&a, &b));
        HXREQUIRE_EQ_UINT(keys_of(r2), hxq_count(p));
        HXREQUIRE_EQ_INT(hxq_replica_pos(r1, &p1), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_replica_pos(r2, &p2), HXQ_OK); /* r1's own positions */
        HXCHECK(p1.epoch != p2.epoch || p1.off != p2.off || round == 0);
    }
    hxq_close(p);
    hxq_close(r1);
    hxq_close(r2);
}

HXTEST(a_replica_of_a_replica)
{
    test_key = NULL;
    a_replica_of_a_replica_body();
}

HXTEST(a_replica_of_a_replica_encrypted)
{
    tk_run(a_replica_of_a_replica_body);
}

/* A primary and its replicas each encrypted as opened: plain, under the
 * primary's key, under another key, a chain through all of them, and an
 * encrypted replica of a plain primary. Each is the primary's state. */
HXTEST(replicas_under_other_keys)
{
    hxq_crypto ka = tk_make(1), kb = tk_make(2);
    const hxq_crypto *keys[4] = { &ka, NULL, &ka, &kb };
    hxq_db *db[4] = { NULL, NULL, NULL, NULL };
    int i, round;
    rng = 307;
    for (i = 0; i < 4; i++) {
        test_key = keys[i];
        HXREQUIRE_EQ_INT(open_ram(&db[i], NULL), HXQ_OK);
    }
    test_key = NULL;
    for (round = 0; round < 10; round++) {
        state a, b;
        churn(db[0], 8);
        if (round == 4)
            HXREQUIRE_EQ_INT(hxq_compact(db[0]), HXQ_OK); /* (a full copy again) */
        state_of(db[0], &a);
        for (i = 1; i < 4; i++) { /* each from the one before: a chain */
            HXREQUIRE_EQ_INT(hxq_replicate(db[i - 1], db[i], 0, NULL), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_sync(db[i]), HXQ_OK);
            state_of(db[i], &b);
            HXREQUIRE(same(&a, &b));
        }
    }
    for (i = 0; i < 4; i++) {
        hxq_stats st;
        HXCHECK_EQ_INT(hxq_get_stats(db[i], &st), HXQ_OK);
        HXCHECK_EQ_UINT(st.format_major, keys[i] ? 13u : 4u);
        hxq_close(db[i]);
    }
}

static hxq_change put_ch(const char *k, const char *v)
{
    hxq_change c;
    memset(&c, 0, sizeof c);
    c.op = HXQ_CHANGE_PUT;
    c.key = k;
    c.klen = (uint32_t)strlen(k);
    c.val = v;
    c.vlen = (uint32_t)strlen(v);
    return c;
}

HXTEST(apply_rules)
{
    hxq_db *r = NULL;
    hxq_change ch[3];
    hxq_pos end = { 0, 100 }, got;
    hxq_stats st0, st1;
    HXREQUIRE_EQ_INT(open_ram(&r, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_replica_pos(r, &got), HXQ_NOT_FOUND);
    ch[0] = put_ch("a", "1");
    ch[1] = put_ch("b", "2");
    ch[2] = ch[0];
    ch[2].op = HXQ_CHANGE_DELETE;
    ch[2].val = NULL;
    ch[2].vlen = 0;
    HXREQUIRE_EQ_INT(hxq_apply(r, ch, 3, &end, 0), HXQ_OK);
    HXCHECK_EQ_INT(hxq_exists(r, "a", 1), HXQ_NOT_FOUND); /* in order */
    HXCHECK_EQ_INT(hxq_exists(r, "b", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_replica_pos(r, &got), HXQ_OK);
    HXCHECK(got.epoch == 0 && got.off == 100);
    /* again, or an older unit: applied already, nothing written */
    HXREQUIRE_EQ_INT(hxq_get_stats(r, &st0), HXQ_OK);
    HXCHECK_EQ_INT(hxq_apply(r, ch, 2, &end, 0), HXQ_OK);
    end.off = 50;
    HXCHECK_EQ_INT(hxq_apply(r, ch, 2, &end, 0), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_get_stats(r, &st1), HXQ_OK);
    HXCHECK_EQ_UINT(st1.log_bytes, st0.log_bytes);
    HXCHECK_EQ_INT(hxq_exists(r, "a", 1), HXQ_NOT_FOUND);
    /* another epoch: stale, unless it starts again */
    end.epoch = 1;
    end.off = 40;
    HXCHECK_EQ_INT(hxq_apply(r, ch, 1, &end, 0), HXQ_E_STALE);
    HXCHECK_EQ_INT(hxq_apply(r, ch, 1, &end, HXQ_APPLY_RESET), HXQ_OK);
    HXCHECK_EQ_INT(hxq_exists(r, "b", 1), HXQ_NOT_FOUND); /* emptied first */
    HXCHECK_EQ_INT(hxq_exists(r, "a", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_replica_pos(r, &got), HXQ_OK);
    HXCHECK(got.epoch == 1 && got.off == 40);
    /* a delete of an absent key is no change */
    end.off = 41;
    HXCHECK_EQ_INT(hxq_apply(r, &ch[2], 1, &end, 0), HXQ_OK);
    end.off = 42;
    HXCHECK_EQ_INT(hxq_apply(r, &ch[2], 1, &end, 0), HXQ_OK);
    /* bad changes and arguments: nothing changes */
    HXREQUIRE_EQ_INT(hxq_get_stats(r, &st0), HXQ_OK);
    end.off = 99;
    ch[1].op = 7;
    HXCHECK_EQ_INT(hxq_apply(r, ch, 2, &end, 0), HXQ_E_INVALID);
    ch[1] = put_ch("\0r", "x");
    ch[1].klen = 2; /* the position key itself */
    HXCHECK_EQ_INT(hxq_apply(r, ch, 2, &end, 0), HXQ_E_INVALID);
    ch[1] = put_ch("b", "2");
    ch[1].val = NULL;
    HXCHECK_EQ_INT(hxq_apply(r, ch, 2, &end, 0), HXQ_E_INVALID);
    ch[1] = put_ch("b", "2");
    ch[1].op = HXQ_CHANGE_DELETE; /* a delete with a value */
    HXCHECK_EQ_INT(hxq_apply(r, ch, 2, &end, 0), HXQ_E_INVALID);
    ch[1] = put_ch("b", "2");
    ch[1].klen = 0;
    HXCHECK_EQ_INT(hxq_apply(r, ch, 2, &end, 0), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_apply(r, NULL, 1, &end, 0), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_apply(r, ch, 1, NULL, 0), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_apply(r, ch, 1, &end, 2), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_apply(NULL, ch, 1, &end, 0), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_replica_pos(NULL, &got), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_replica_pos(r, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_replica_reset(NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_replicate(r, r, 0, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_replicate(NULL, r, 0, NULL), HXQ_E_INVALID);
    /* inside a transaction of its own */
    ch[1] = put_ch("b", "2");
    HXREQUIRE_EQ_INT(hxq_begin(r), HXQ_OK);
    HXCHECK_EQ_INT(hxq_apply(r, ch, 2, &end, 0), HXQ_E_BUSY);
    HXREQUIRE_EQ_INT(hxq_rollback(r), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_get_stats(r, &st1), HXQ_OK);
    HXCHECK_EQ_UINT(st1.log_bytes, st0.log_bytes);
    /* a change that fails half-way: nothing of the unit stays */
    {
        static char big[2000];
        memset(big, 'k', sizeof big - 1);
        ch[1] = put_ch(big, "2"); /* over the default 1 KiB key */
        HXCHECK_EQ_INT(hxq_apply(r, ch, 2, &end, 0), HXQ_E_TOO_LARGE);
        HXREQUIRE_EQ_INT(hxq_get_stats(r, &st1), HXQ_OK);
        HXCHECK_EQ_UINT(st1.log_bytes, st0.log_bytes);
        HXREQUIRE_EQ_INT(hxq_replica_pos(r, &got), HXQ_OK);
        HXCHECK_EQ_UINT(got.off, 42);
    }
    /* reset: empty, no position */
    HXREQUIRE_EQ_INT(hxq_replica_reset(r), HXQ_OK);
    HXCHECK_EQ_UINT(hxq_count(r), 0);
    HXCHECK_EQ_INT(hxq_replica_pos(r, &got), HXQ_NOT_FOUND);
    HXREQUIRE_EQ_INT(hxq_replica_reset(r), HXQ_OK); /* again: fine */
    hxq_close(r);
}

/* A full copy of an empty primary empties the replica all the same; and
 * one with more keys than a pass of the clearing holds (64 KiB of keys). */
static void full_copies_empty_the_replica_body(void)
{
    hxq_db *p = NULL, *r = NULL;
    hxq_pos at;
    int i;
    HXREQUIRE_EQ_INT(open_ram(&p, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(open_ram(&r, NULL), HXQ_OK);
    for (i = 0; i < 3000; i++) { /* 3000 keys of 40 bytes */
        char k[48];
        int n = sprintf(k, "stray-key-%030d", i);
        HXREQUIRE_EQ_INT(hxq_put(r, k, (uint32_t)n, "x", 1), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_replicate(p, r, 0, NULL), HXQ_OK); /* the primary has nothing */
    HXCHECK_EQ_UINT(hxq_count(r), 1); /* its position alone */
    HXREQUIRE_EQ_INT(hxq_replica_pos(r, &at), HXQ_OK);
    HXCHECK(at.epoch == 0 && at.off == tk_first());
    /* and through the reset on its own */
    for (i = 0; i < 3000; i++) {
        char k[48];
        int n = sprintf(k, "stray-key-%030d", i);
        HXREQUIRE_EQ_INT(hxq_put(r, k, (uint32_t)n, "x", 1), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_replica_reset(r), HXQ_OK);
    HXCHECK_EQ_UINT(hxq_count(r), 0);
    /* a primary compacted down to nothing: the resync empties the replica */
    HXREQUIRE_EQ_INT(hxq_put(p, "a", 1, "1", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(p), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_replicate(p, r, 0, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_exists(r, "a", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_delete(p, "a", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact(p), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_replicate(p, r, 0, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_exists(r, "a", 1), HXQ_NOT_FOUND);
    HXREQUIRE_EQ_INT(hxq_replica_pos(r, &at), HXQ_OK);
    HXCHECK_EQ_UINT(at.epoch, 1);
    hxq_close(p);
    hxq_close(r);
}

HXTEST(full_copies_empty_the_replica)
{
    test_key = NULL;
    full_copies_empty_the_replica_body();
}

HXTEST(full_copies_empty_the_replica_encrypted)
{
    tk_run(full_copies_empty_the_replica_body);
}

/* A read-only replica, and one of format 2 (no transactions). */
HXTEST(replicas_that_cannot)
{
    hxq_db *r = NULL;
    hxq_storage st;
    hxq_options o;
    hxq_change c = put_ch("a", "1");
    hxq_pos end = { 0, 40 };
    uint8_t hdr[HXQ_HEADER_SIZE];
    uint64_t at;
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &st), HXQ_OK);
    hxq__header_encode(hdr, 2);
    HXREQUIRE_EQ_INT(st.append(st.ctx, hdr, sizeof hdr, &at), 0);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &r), HXQ_OK);
    HXCHECK_EQ_INT(hxq_apply(r, &c, 1, &end, 0), HXQ_E_FORMAT);
    HXCHECK_EQ_INT(hxq_replica_reset(r), HXQ_E_FORMAT);
    hxq_close(r);
    {
        char path[1100];
        snprintf(path, sizeof path, "%s/ro.db", hxtests_dir());
        remove(path);
        hxq_options_init(&o);
        o.crypto = test_key;
        o.flags = HXQ_OPEN_CREATE;
        HXREQUIRE_EQ_INT(hxq_open(path, &o, &r), HXQ_OK);
        hxq_close(r);
        o.flags = HXQ_OPEN_READONLY;
        HXREQUIRE_EQ_INT(hxq_open(path, &o, &r), HXQ_OK);
        HXCHECK_EQ_INT(hxq_apply(r, &c, 1, &end, 0), HXQ_E_READONLY);
        hxq_close(r);
    }
}

#ifdef HXQ_ENABLE_DOCS
/* Documents, collections and index declarations come across: a docs
 * handle opened on the replica sees what the primary's does. While one is
 * attached, the replica takes nothing. */
static void documents_come_across_body(void)
{
    hxq_db *p = NULL, *r = NULL;
    hxq_docs *dp = NULL, *dr = NULL;
    const char *name;
    uint64_t count;
    uint32_t i;
    int k;
    HXREQUIRE_EQ_INT(open_ram(&p, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(open_ram(&r, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(p, &dp), HXQ_OK);
    for (k = 0; k < 30; k++) {
        char json[64];
        int n = sprintf(json, "{\"n\": %d, \"g\": %d}", k, k % 4);
        HXREQUIRE_EQ_INT(hxq_doc_insert_json(dp, k % 2 ? "odd" : "even", json, (size_t)n,
                                             NULL, NULL), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_index_create(dp, "odd", "g"), HXQ_OK);
    { /* a 12.0 primary's: the replica's file is older, but reads them */
        hxq_options o;
        hxq_db *p12 = NULL, *r4 = NULL;
        hxq_docs *d12 = NULL;
        const char *ip = NULL;
        hxq_options_init(&o);
        o.flags = HXQ_OPEN_RAM;
        o.crypto = test_key;
        o.format = 12;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &p12), HXQ_OK);
        HXREQUIRE_EQ_INT(open_ram(&r4, NULL), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_open(p12, &d12), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_index_create(d12, "c", "lower(s) where n > 1"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_close(d12), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_sync(p12), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_replicate(p12, r4, 0, NULL), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_open(r4, &d12), HXQ_OK);
        HXCHECK_EQ_INT(hxq_index_at(d12, "c", 0, &ip), HXQ_OK);
        HXCHECK_EQ_STR(ip, "lower(s) where n > 1");
        HXREQUIRE_EQ_INT(hxq_docs_close(d12), HXQ_OK);
        hxq_close(p12);
        hxq_close(r4);
    }
    HXREQUIRE_EQ_INT(hxq_coll_create(dp, "empty"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_begin(dp), HXQ_OK); /* a documents transaction: one unit */
    HXREQUIRE_EQ_INT(hxq_doc_delete(dp, "even", "\0\0\0\0\0\0\0\1", 8), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_doc_put_json(dp, "even", "x", 1, "{\"n\": 99}", 9, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_commit(dp), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(p), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_replicate(p, r, 0, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(r, &dr), HXQ_OK);
    for (i = 0; hxq_coll_at(dp, i, &name, &count) == HXQ_OK; i++) {
        uint64_t rc = 0;
        const char *ip = NULL, *rp = NULL;
        hxq_cursor *cur = NULL;
        const void *id, *doc;
        uint32_t idlen;
        size_t len;
        HXREQUIRE_EQ_INT(hxq_coll_info(dr, name, &rc), HXQ_OK);
        HXCHECK_EQ_UINT(rc, count);
        if (hxq_index_at(dp, name, 0, &ip) == HXQ_OK) {
            HXREQUIRE_EQ_INT(hxq_index_at(dr, name, 0, &rp), HXQ_OK);
            HXCHECK_EQ_STR(rp, ip);
        }
        HXREQUIRE_EQ_INT(hxq_doc_scan(dp, name, &cur), HXQ_OK);
        while (hxq_cursor_next(cur, &id, &idlen, &doc, &len) == HXQ_OK) {
            void *got = NULL;
            size_t gl = 0;
            HXREQUIRE_EQ_INT(hxq_doc_get(dr, name, id, idlen, &got, &gl), HXQ_OK);
            HXCHECK(gl == len && memcmp(got, doc, len) == 0);
            hxq_doc_free(dr, got);
        }
        hxq_cursor_close(cur);
    }
    HXCHECK_EQ_UINT(i, 3);
    { /* the next number id goes on from the same place */
        uint64_t a = 0, b = 0;
        HXREQUIRE_EQ_INT(hxq_doc_insert_json(dp, "odd", "{}", 2, &a, NULL), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_doc_insert_json(dr, "odd", "{}", 2, &b, NULL), HXQ_OK);
        HXCHECK_EQ_UINT(a, b);
    }
    HXREQUIRE_EQ_INT(hxq_doc_put_json(dp, "odd", "new", 3, "{}", 2, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(p), HXQ_OK);
    HXCHECK_EQ_INT(hxq_replicate(p, r, 0, NULL), HXQ_E_BUSY); /* dr is attached */
    hxq_docs_close(dr);
    hxq_docs_close(dp);
    hxq_close(p);
    hxq_close(r);
}

HXTEST(documents_come_across)
{
    test_key = NULL;
    documents_come_across_body();
}

HXTEST(documents_come_across_encrypted)
{
    tk_run(documents_come_across_body);
}
#endif

/* Every allocation failing in turn, on either side: each failure is
 * HXQ_E_NOMEM, and the replica is still the primary as of its position;
 * nothing leaks. */
static void allocation_failures_body(void)
{
    long k;
    int round, failed_some = 0;
    for (round = 0; round < 2; round++) {
        int done_p = 0, done_r = 0; /* each side's failure points used up */
        for (k = 0; !(done_p && done_r); k++) {
            counting cp, cr;
            hxq_allocator ap, ar;
            hxq_db *p = NULL, *r = NULL;
            hxq_pos at;
            state want, got;
            uint64_t applied = 0;
            hxq_status s;
            memset(&cp, 0, sizeof cp);
            memset(&cr, 0, sizeof cr);
            cp.fail_after = cr.fail_after = -1;
            ap = counting_allocator(&cp, -1);
            ar = counting_allocator(&cr, -1);
            rng = 307;
            HXREQUIRE_EQ_INT(open_ram(&p, &ap), HXQ_OK);
            HXREQUIRE_EQ_INT(open_ram(&r, &ar), HXQ_OK);
            churn(p, 25);
            HXREQUIRE_EQ_INT(hxq_replicate(p, r, 3, NULL), HXQ_OK); /* part way */
            churn(p, 10);
            if (round)
                HXREQUIRE_EQ_INT(hxq_compact(p), HXQ_OK); /* a resync */
            cp.calls = cr.calls = 0;
            cp.fail_after = cr.fail_after = k / 2; /* even k: the primary's; odd: the replica's */
            if (k % 2)
                cp.fail_after = -1;
            else
                cr.fail_after = -1;
            s = hxq_replicate(p, r, 0, &applied);
            cp.fail_after = cr.fail_after = -1;
            HXREQUIRE(s == HXQ_OK || s == HXQ_E_NOMEM);
            if (s == HXQ_E_NOMEM)
                failed_some++;
            /* (after a compaction whose resync's first unit failed, the
             * replica is still the old epoch's copy: nothing to replay) */
            if (hxq_replica_pos(r, &at) == HXQ_OK && !(round && at.epoch == 0)) {
                state_at(p, &at, &want);
                state_of(r, &got);
                HXREQUIRE(same(&want, &got));
            }
            HXREQUIRE_EQ_INT(hxq_replicate(p, r, 0, NULL), HXQ_OK); /* then it catches up */
            state_of(p, &want);
            state_of(r, &got);
            HXREQUIRE(same(&want, &got));
            hxq_close(p);
            hxq_close(r);
            HXREQUIRE_EQ_INT(cp.live, 0);
            HXREQUIRE_EQ_INT(cr.live, 0);
            if (k % 2 == 0 && cp.failures == 0)
                done_p = 1;
            if (k % 2 == 1 && cr.failures == 0)
                done_r = 1;
        }
    }
    HXCHECK(failed_some > 10);
}

HXTEST(allocation_failures, .timeout_ms = 120000)
{
    test_key = NULL;
    allocation_failures_body();
}

HXTEST(allocation_failures_encrypted, .timeout_ms = 120000)
{
    tk_run(allocation_failures_body);
}

HXTESTS_MAIN()
