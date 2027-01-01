/*
 * snapshot: consistent read views (hxq_snapshot, hxq_snap_*). Random
 * writes, deletes and transactions, committed and rolled back, with
 * several snapshots open, taken at different moments: each equals a model
 * of the database as it was when it was taken, by get, exists, count and
 * iteration, all along; an iterator of a snapshot kept open while writes
 * go on; the rules; compressed values; every allocation failing.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "test_key.h"
#include "hxq_internal.h"
#include "test_alloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NKEYS 40
#define MAXV 300

typedef struct model
{
    int live[NKEYS];
    uint32_t len[NKEYS];
    uint8_t val[NKEYS][MAXV];
} model;

static uint32_t rng = 1;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

/* Some keys long (past an index read chunk), most short. */
static uint32_t kname(int k, char *out)
{
    if (k % 9 == 0) {
        memset(out, 'L', 300);
        return (uint32_t)(300 + sprintf(out + 300, "%02u", (unsigned)k % 100u));
    }
    return (uint32_t)sprintf(out, "k%02u", (unsigned)k % 100u);
}

static int key_index(const void *key, uint32_t klen)
{
    char k[400];
    int i;
    for (i = 0; i < NKEYS; i++)
        if (kname(i, k) == klen && memcmp(k, key, klen) == 0)
            return i;
    return -1;
}

static void write_one(hxq_db *db, model *m)
{
    char key[400];
    int k = (int)(rnd() % NKEYS);
    uint32_t kl = kname(k, key), j;
    if (rnd() % 4 == 0) {
        hxq_status s = hxq_delete(db, key, kl);
        HXREQUIRE_EQ_INT(s, m->live[k] ? HXQ_OK : HXQ_NOT_FOUND);
        m->live[k] = 0;
        return;
    }
    m->len[k] = rnd() % MAXV;
    if (rnd() % 2) { /* compressible */
        for (j = 0; j < m->len[k]; j++)
            m->val[k][j] = (uint8_t)"abcd"[j % 4];
    } else {
        for (j = 0; j < m->len[k]; j++)
            m->val[k][j] = (uint8_t)rnd();
    }
    HXREQUIRE_EQ_INT(hxq_put(db, key, kl, m->val[k], m->len[k]), HXQ_OK);
    m->live[k] = 1;
}

/* Some writes: single ones, transactions committed or rolled back, syncs. */
static void churn(hxq_db *db, model *m, int n)
{
    int u;
    for (u = 0; u < n; u++) {
        uint32_t r = rnd() % 10;
        if (r == 0) {
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        } else if (r == 1) {
            HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
        } else if (r < 4) {
            static model save;
            int w = 1 + (int)(rnd() % 4), i;
            save = *m;
            HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
            for (i = 0; i < w; i++)
                write_one(db, m);
            if (rnd() % 3 == 0) {
                HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
                *m = save;
            } else {
                HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
            }
        } else {
            write_one(db, m);
        }
    }
}

/* The snapshot is the model, by get, get_alloc, exists, count, iteration. */
static void snap_matches(hxq_db *db, hxq_snap *sn, const model *m)
{
    static uint8_t v[MAXV];
    hxq_iter *it = NULL;
    const void *key;
    uint32_t kl, vl;
    uint64_t live = 0, seen = 0;
    hxq_status s;
    int k;
    for (k = 0; k < NKEYS; k++) {
        char name[400];
        uint32_t nl = kname(k, name), got = 0;
        void *a = NULL;
        s = hxq_snap_get(sn, name, nl, v, sizeof v, &got);
        if (!m->live[k]) {
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
            HXREQUIRE_EQ_INT(hxq_snap_exists(sn, name, nl), HXQ_NOT_FOUND);
            continue;
        }
        live++;
        HXREQUIRE_EQ_INT(s, HXQ_OK);
        HXREQUIRE(got == m->len[k] && memcmp(v, m->val[k], got) == 0);
        HXREQUIRE_EQ_INT(hxq_snap_exists(sn, name, nl), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_snap_get_alloc(sn, name, nl, &a, &got), HXQ_OK);
        HXREQUIRE(got == m->len[k] && (got == 0 || memcmp(a, m->val[k], got) == 0));
        hxq_free(db, a);
    }
    HXREQUIRE_EQ_UINT(hxq_snap_count(sn), live);
    HXREQUIRE_EQ_INT(hxq_snap_iter_open(sn, &it), HXQ_OK);
    while ((s = hxq_iter_next(it, &key, &kl, &vl)) == HXQ_OK) {
        k = key_index(key, kl);
        HXREQUIRE(k >= 0 && m->live[k]);
        HXREQUIRE_EQ_INT(hxq_iter_value(it, v, sizeof v, &vl), HXQ_OK);
        HXREQUIRE(vl == m->len[k] && memcmp(v, m->val[k], vl) == 0);
        seen++;
    }
    HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
    hxq_iter_close(it);
    HXREQUIRE_EQ_UINT(seen, live);
}

/* The database itself is the model. */
static void db_matches(hxq_db *db, const model *m)
{
    static uint8_t v[MAXV];
    uint64_t live = 0;
    int k;
    for (k = 0; k < NKEYS; k++) {
        char name[400];
        uint32_t nl = kname(k, name), got = 0;
        hxq_status s = hxq_get(db, name, nl, v, sizeof v, &got);
        if (m->live[k]) {
            live++;
            HXREQUIRE_EQ_INT(s, HXQ_OK);
            HXREQUIRE(got == m->len[k] && memcmp(v, m->val[k], got) == 0);
        } else {
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
        }
    }
    { /* (a replica's position is a key of its own) */
        hxq_pos rp;
        HXREQUIRE_EQ_UINT(hxq_count(db), live + (hxq_replica_pos(db, &rp) == HXQ_OK));
    }
}

static hxq_stats stats(hxq_db *db)
{
    hxq_stats st;
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    return st;
}

static hxq_status open_ram(uint32_t compress_min, const hxq_allocator *a, hxq_db **db)
{
    hxq_options o;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.flags = HXQ_OPEN_RAM;
    o.compress_min = compress_min;
    o.alloc = a;
    o.checkpoint_bytes = 4096;
    return hxq_open(NULL, &o, db);
}

/* ---- the tests ---------------------------------------------------------------- */

#define NSNAP 4
static model now_m, snap_m[NSNAP];

static void several_snapshots(uint32_t compress_min)
{
    hxq_db *db = NULL;
    hxq_snap *sn[NSNAP];
    int round, i, taken = 0;
    memset(&now_m, 0, sizeof now_m);
    memset(sn, 0, sizeof sn);
    HXREQUIRE_EQ_INT(open_ram(compress_min, NULL, &db), HXQ_OK);
    churn(db, &now_m, 50);
    for (round = 0; round < 60; round++) {
        int which = (int)(rnd() % NSNAP);
        if (!sn[which]) { /* take one */
            HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn[which]), HXQ_OK);
            snap_m[which] = now_m;
            taken++;
        } else if (rnd() % 4 == 0) { /* or let one go */
            HXREQUIRE_EQ_INT(hxq_snap_close(sn[which]), HXQ_OK);
            sn[which] = NULL;
        }
        churn(db, &now_m, 1 + (int)(rnd() % 20));
        db_matches(db, &now_m);
        for (i = 0; i < NSNAP; i++)
            if (sn[i])
                snap_matches(db, sn[i], &snap_m[i]);
        HXREQUIRE_EQ_UINT(stats(db).snapshots, (uint64_t)((sn[0] != NULL) + (sn[1] != NULL) +
                                                         (sn[2] != NULL) + (sn[3] != NULL)));
    }
    HXCHECK(taken > 10);
    HXCHECK(stats(db).snapshot_bytes > 0);
    for (i = 0; i < NSNAP; i++)
        HXREQUIRE_EQ_INT(hxq_snap_close(sn[i]), HXQ_OK);
    HXCHECK_EQ_UINT(stats(db).snapshots, 0);
    HXCHECK_EQ_UINT(stats(db).snapshot_bytes, 0);
    HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK); /* fine again */
    db_matches(db, &now_m);
    hxq_close(db);
}

static void several_snapshots_against_models_body(void)
{
    rng = 3;
    several_snapshots(0);
}

HXTEST(several_snapshots_against_models, .timeout_ms = 120000)
{
    test_key = NULL;
    several_snapshots_against_models_body();
}

HXTEST(several_snapshots_against_models_encrypted, .timeout_ms = 120000)
{
    tk_run(several_snapshots_against_models_body);
}

static void several_snapshots_compressed_body(void)
{
    rng = 5;
    several_snapshots(32);
}

HXTEST(several_snapshots_compressed, .timeout_ms = 120000)
{
    test_key = NULL;
    several_snapshots_compressed_body();
}

HXTEST(several_snapshots_compressed_encrypted, .timeout_ms = 120000)
{
    tk_run(several_snapshots_compressed_body);
}

/* An iterator of a snapshot, half read, while writes go on: the rest is
 * still the snapshot's; and writes are not busy for it. */
static void an_iterator_through_writes_body(void)
{
    hxq_db *db = NULL;
    hxq_snap *sn = NULL;
    hxq_iter *it = NULL;
    const void *key;
    uint32_t kl, vl;
    int seen[NKEYS], n = 0, k;
    uint64_t live = 0;
    hxq_status s;
    memset(&now_m, 0, sizeof now_m);
    memset(seen, 0, sizeof seen);
    rng = 7;
    HXREQUIRE_EQ_INT(open_ram(0, NULL, &db), HXQ_OK);
    churn(db, &now_m, 80);
    HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
    snap_m[0] = now_m;
    HXREQUIRE_EQ_INT(hxq_snap_iter_open(sn, &it), HXQ_OK);
    while ((s = hxq_iter_next(it, &key, &kl, &vl)) == HXQ_OK) {
        uint8_t v[MAXV];
        k = key_index(key, kl);
        HXREQUIRE(k >= 0 && snap_m[0].live[k] && !seen[k]);
        HXREQUIRE_EQ_INT(hxq_iter_value(it, v, sizeof v, &vl), HXQ_OK);
        HXREQUIRE(vl == snap_m[0].len[k] && memcmp(v, snap_m[0].val[k], vl) == 0);
        seen[k] = 1;
        n++;
        churn(db, &now_m, 3); /* writes go on: not busy */
    }
    HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
    for (k = 0; k < NKEYS; k++)
        live += (uint64_t)snap_m[0].live[k];
    HXCHECK_EQ_UINT((uint64_t)n, live);
    HXCHECK_EQ_INT(hxq_snap_close(sn), HXQ_E_BUSY); /* its iterator is open */
    hxq_iter_close(it);
    HXREQUIRE_EQ_INT(hxq_snap_close(sn), HXQ_OK);
    db_matches(db, &now_m);
    hxq_close(db);
}

HXTEST(an_iterator_through_writes)
{
    test_key = NULL;
    an_iterator_through_writes_body();
}

HXTEST(an_iterator_through_writes_encrypted)
{
    tk_run(an_iterator_through_writes_body);
}

HXTEST(rules)
{
    hxq_db *db = NULL, *r = NULL;
    hxq_snap *sn = NULL, *sn2 = NULL;
    hxq_options o;
    char path[1100];
    uint8_t v[8];
    uint32_t n = 0;
    hxq_iter *it = NULL;
    memset(&now_m, 0, sizeof now_m);
    rng = 11;
    HXREQUIRE_EQ_INT(open_ram(0, NULL, &db), HXQ_OK);
    churn(db, &now_m, 20);
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_snapshot(db, &sn), HXQ_E_BUSY); /* committed state only */
    HXCHECK(sn == NULL);
    HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_compact_begin(db), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_E_BUSY);
    HXREQUIRE_EQ_INT(hxq_put(db, "w", 1, "1", 1), HXQ_OK); /* writes are fine */
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK); /* and transactions */
    HXREQUIRE_EQ_INT(hxq_put(db, "t", 1, "1", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_snap_get(sn, "w", 1, v, sizeof v, &n), HXQ_NOT_FOUND);
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK); /* plain iterators too */
    HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn2), HXQ_OK); /* a second, beside it */
    hxq_iter_close(it);
    HXCHECK_EQ_INT(hxq_snap_get(sn2, "w", 1, v, sizeof v, &n), HXQ_OK);
    /* arguments */
    {
        hxq_snap *spare = (hxq_snap *)&spare;
        HXCHECK_EQ_INT(hxq_snapshot(NULL, &spare), HXQ_E_INVALID);
        HXCHECK(spare == NULL); /* cleared */
    }
    HXCHECK_EQ_INT(hxq_snapshot(db, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_snap_get(NULL, "w", 1, v, sizeof v, &n), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_snap_get(sn2, NULL, 1, v, sizeof v, &n), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_snap_get(sn2, "w", 1, v, 0, &n), HXQ_E_TOO_LARGE);
    HXCHECK_EQ_INT(hxq_snap_get_alloc(sn2, "w", 1, NULL, &n), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_snap_exists(NULL, "w", 1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_snap_iter_open(NULL, &it), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_snap_iter_open(sn2, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_UINT(hxq_snap_count(NULL), 0);
    HXCHECK_EQ_INT(hxq_snap_close(NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snap_close(sn), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snap_close(sn2), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);

    /* a shared reader: a refresh would change its index with no write */
    snprintf(path, sizeof path, "%s/sh.db", hxtests_dir());
    remove(path);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "a", 1, "1", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    o.flags = HXQ_OPEN_SHARED;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &r), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snapshot(r, &sn), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "b", 1, "2", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(r), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_snap_exists(sn, "a", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snap_close(sn), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(r), HXQ_OK);
    HXCHECK_EQ_INT(hxq_exists(r, "b", 1), HXQ_OK);
    hxq_close(r);
    hxq_close(db);
}

/* Every allocation failing in turn: taking a snapshot may fail (none is
 * made); a write that cannot record a preimage writes nothing; a
 * snapshot's get_alloc and iterator may fail; every open snapshot stays
 * its model, and nothing leaks. */
static void every_allocation_failing_body(void)
{
    int once;
    for (once = 0; once <= 1; once++) {
        long k;
        int nomems = 0;
        for (k = 0;; k++) {
            counting c;
            hxq_allocator a;
            hxq_db *db = NULL;
            hxq_snap *sn[2] = { NULL, NULL };
            int i, j;
            memset(&c, 0, sizeof c);
            c.fail_after = -1;
            a = counting_allocator(&c, -1);
            memset(&now_m, 0, sizeof now_m);
            rng = 13;
            HXREQUIRE_EQ_INT(open_ram(0, &a, &db), HXQ_OK);
            churn(db, &now_m, 30);
            c.calls = 0;
            c.fail_after = k;
            c.fail_once = once;
            for (i = 0; i < 2; i++) { /* two snapshots, writes between and after */
                hxq_status s = hxq_snapshot(db, &sn[i]);
                if (s == HXQ_E_NOMEM) {
                    nomems++;
                    HXREQUIRE(sn[i] == NULL);
                } else {
                    HXREQUIRE_EQ_INT(s, HXQ_OK);
                    snap_m[i] = now_m;
                }
                for (j = 0; j < 25; j++) {
                    char key[400];
                    int kk = (int)(rnd() % NKEYS);
                    uint32_t kl = kname(kk, key);
                    hxq_stats st0 = stats(db), st1;
                    char val[32];
                    int vl = sprintf(val, "v%d.%d", i, j);
                    s = rnd() % 4 ? hxq_put(db, key, kl, val, (uint32_t)vl)
                                  : hxq_delete(db, key, kl);
                    if (s == HXQ_E_NOMEM) {
                        nomems++;
                        st1 = stats(db);
                        HXREQUIRE_EQ_UINT(st1.log_bytes, st0.log_bytes);
                        HXREQUIRE_EQ_UINT(st1.keys, st0.keys);
                        continue;
                    }
                    if (s == HXQ_NOT_FOUND) {
                        HXREQUIRE(!now_m.live[kk]);
                        continue;
                    }
                    HXREQUIRE_EQ_INT(s, HXQ_OK);
                    { /* the model follows it (a put or a delete): ask the database */
                        uint8_t back[MAXV];
                        uint32_t n = 0;
                        hxq_status g;
                        c.paused = 1;
                        g = hxq_get(db, key, kl, back, sizeof back, &n);
                        c.paused = 0;
                        now_m.live[kk] = g == HXQ_OK;
                        if (g == HXQ_OK) {
                            now_m.len[kk] = n;
                            memcpy(now_m.val[kk], back, n);
                        }
                    }
                }
            }
            c.paused = 1;
            db_matches(db, &now_m);
            for (i = 0; i < 2; i++)
                if (sn[i])
                    snap_matches(db, sn[i], &snap_m[i]);
            c.paused = 0;
            for (i = 0; i < 2 && sn[i]; i++) { /* a get_alloc and an iterator, failing */
                void *got = NULL;
                hxq_iter *it = NULL;
                uint32_t n = 0;
                char key[400];
                uint32_t kl = kname(1, key);
                hxq_status s = hxq_snap_get_alloc(sn[i], key, kl, &got, &n);
                if (s == HXQ_E_NOMEM)
                    nomems++;
                hxq_free(db, got);
                s = hxq_snap_iter_open(sn[i], &it);
                if (s == HXQ_E_NOMEM)
                    nomems++;
                hxq_iter_close(it);
            }
            for (i = 0; i < 2; i++)
                HXREQUIRE_EQ_INT(hxq_snap_close(sn[i]), HXQ_OK);
            c.paused = 1; /* (its last marker may grow the RAM storage) */
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            HXREQUIRE_EQ_INT(c.live, 0);
            HXREQUIRE_EQ_UINT(c.bytes, 0);
            if (c.failures == 0)
                break;
        }
        HXCHECK(k > 5 && nomems > 5);
    }
}

HXTEST(every_allocation_failing, .timeout_ms = 120000)
{
    test_key = NULL;
    every_allocation_failing_body();
}

HXTEST(every_allocation_failing_encrypted, .timeout_ms = 120000)
{
    tk_run(every_allocation_failing_body);
}

/* ---- copies ------------------------------------------------------------------- */

/* Open what a copy wrote (the handle takes dst over). */
static hxq_db *open_copy(hxq_storage *dst)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = dst;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    return db;
}

/* A copy of the snapshot, in steps of random budgets with writes between,
 * into a new RAM storage: opened, it is the snapshot's model. */
static hxq_db *copy_in_steps(hxq_db *db, hxq_snap *sn, model *m, int writes)
{
    hxq_storage dst;
    int done = 0, steps = 0;
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &dst), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snap_copy_begin(sn, &dst), HXQ_OK);
    while (!done) {
        HXREQUIRE_EQ_INT(hxq_snap_copy_step(sn, 1 + rnd() % 3000, &done), HXQ_OK);
        steps++;
        if (writes)
            churn(db, m, (int)(rnd() % 6));
    }
    HXCHECK(steps >= 1);
    if (test_key) { /* a salt of its own, so a key of its own: a nonce of one
                       can meet the same nonce of the other */
        uint8_t mine[HXQ_SALT_SIZE], theirs[HXQ_SALT_SIZE];
        const uint64_t at = HXQ_HEADER_SIZE + HXQ_RECORD_HEADER_SIZE + 8;
        HXREQUIRE_EQ_INT(dst.read(dst.ctx, at, mine, sizeof mine), 0);
        HXREQUIRE_EQ_INT(hxq__db_read_bytes(db, at, theirs, sizeof theirs), HXQ_OK);
        HXCHECK(memcmp(mine, theirs, sizeof mine) != 0);
    }
    return open_copy(&dst);
}

static void copies(uint32_t compress_min)
{
    hxq_db *db = NULL;
    int round, replicas = 0;
    memset(&now_m, 0, sizeof now_m);
    HXREQUIRE_EQ_INT(open_ram(compress_min, NULL, &db), HXQ_OK);
    for (round = 0; round < 16; round++) {
        hxq_snap *sn = NULL;
        hxq_db *cp;
        hxq_pos at, rp;
        int synced = round % 2 == 0;
        churn(db, &now_m, 40);
        if (synced) {
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        } else { /* a write after the last sync */
            char key[400];
            uint32_t kl = kname(1, key);
            HXREQUIRE_EQ_INT(hxq_put(db, key, kl, "u", 1), HXQ_OK);
            now_m.live[1] = 1;
            now_m.len[1] = 1;
            now_m.val[1][0] = 'u';
        }
        HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
        snap_m[0] = now_m;
        HXCHECK_EQ_INT(hxq_snap_pos(sn, &at), synced ? HXQ_OK : HXQ_NOT_FOUND);
        cp = copy_in_steps(db, sn, &now_m, 1);
        snap_matches(db, sn, &snap_m[0]); /* still itself */
        db_matches(cp, &snap_m[0]);
        HXCHECK_EQ_UINT(stats(cp).format_major, test_key ? 13u : compress_min ? 5u : 4u);
        HXCHECK(stats(cp).checkpoint_at > 0);
        if (synced) { /* a replica at the snapshot's position: catch it up */
            HXREQUIRE_EQ_INT(hxq_replica_pos(cp, &rp), HXQ_OK);
            HXCHECK(rp.epoch == at.epoch && rp.off == at.off);
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_replicate(db, cp, 0, NULL), HXQ_OK);
            db_matches(cp, &now_m);
            replicas++;
        } else {
            HXCHECK_EQ_INT(hxq_replica_pos(cp, &rp), HXQ_NOT_FOUND);
        }
        HXREQUIRE_EQ_INT(hxq_close(cp), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_snap_close(sn), HXQ_OK);
        if (round % 5 == 4)
            HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK); /* a new epoch */
    }
    HXCHECK_EQ_INT(replicas, 8);
    db_matches(db, &now_m);
    hxq_close(db);
}

static void copies_are_their_snapshots_under_writes_body(void)
{
    rng = 31;
    copies(0);
}

HXTEST(copies_are_their_snapshots_under_writes, .timeout_ms = 120000)
{
    test_key = NULL;
    copies_are_their_snapshots_under_writes_body();
}

HXTEST(copies_are_their_snapshots_under_writes_encrypted, .timeout_ms = 120000)
{
    tk_run(copies_are_their_snapshots_under_writes_body);
}

static void copies_compressed_body(void)
{
    rng = 37;
    copies(64);
}

HXTEST(copies_compressed, .timeout_ms = 120000)
{
    test_key = NULL;
    copies_compressed_body();
}

HXTEST(copies_compressed_encrypted, .timeout_ms = 120000)
{
    tk_run(copies_compressed_body);
}

/* A copy of a replica's snapshot leaves out the replica's own position
 * (it has the snapshot's, or none); one of the database it came from
 * replicates on from there, for as long as the epoch lasts. */
static void a_replica_from_a_copy_of_a_replica_body(void)
{
    hxq_db *p = NULL, *r = NULL, *cp;
    hxq_snap *sn = NULL;
    hxq_pos rp, sp;
    memset(&now_m, 0, sizeof now_m);
    rng = 41;
    HXREQUIRE_EQ_INT(open_ram(0, NULL, &p), HXQ_OK);
    HXREQUIRE_EQ_INT(open_ram(0, NULL, &r), HXQ_OK);
    churn(p, &now_m, 50);
    HXREQUIRE_EQ_INT(hxq_sync(p), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_replicate(p, r, 0, NULL), HXQ_OK);
    db_matches(r, &now_m);
    HXREQUIRE_EQ_INT(hxq_sync(r), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snapshot(r, &sn), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snap_pos(sn, &sp), HXQ_OK); /* the replica's own log's */
    cp = copy_in_steps(r, sn, &now_m, 0);
    db_matches(cp, &now_m);
    HXREQUIRE_EQ_INT(hxq_replica_pos(cp, &rp), HXQ_OK);
    HXCHECK(rp.epoch == sp.epoch && rp.off == sp.off);
    HXREQUIRE_EQ_INT(hxq_snap_close(sn), HXQ_OK);
    churn(r, &now_m, 30); /* (written on the replica, as a primary of its own) */
    HXREQUIRE_EQ_INT(hxq_sync(r), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_replicate(r, cp, 0, NULL), HXQ_OK);
    db_matches(cp, &now_m);
    hxq_close(cp);
    hxq_close(p);
    hxq_close(r);
}

HXTEST(a_replica_from_a_copy_of_a_replica)
{
    test_key = NULL;
    a_replica_from_a_copy_of_a_replica_body();
}

HXTEST(a_replica_from_a_copy_of_a_replica_encrypted)
{
    tk_run(a_replica_from_a_copy_of_a_replica_body);
}

HXTEST(copy_rules)
{
    hxq_db *db = NULL;
    hxq_snap *sn = NULL, *sn2 = NULL;
    hxq_storage a, b;
    uint64_t size = 1;
    int done = 0;
    memset(&now_m, 0, sizeof now_m);
    rng = 43;
    HXREQUIRE_EQ_INT(open_ram(0, NULL, &db), HXQ_OK);
    churn(db, &now_m, 40);
    HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
    snap_m[0] = now_m;
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &a), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &b), HXQ_OK);
    HXCHECK_EQ_INT(hxq_snap_copy_to(NULL, &a), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_snap_copy_to(sn, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_snap_copy_step(sn, 100, &done), HXQ_E_INVALID); /* none begun */
    HXCHECK_EQ_INT(hxq_snap_copy_abort(sn), HXQ_E_INVALID);
    {
        uint64_t off = 0;
        HXREQUIRE_EQ_INT(b.append(b.ctx, "x", 1, &off), 0);
    }
    HXCHECK_EQ_INT(hxq_snap_copy_to(sn, &b), HXQ_E_INVALID); /* not empty */
    HXREQUIRE_EQ_INT(hxq_snap_copy_begin(sn, &a), HXQ_OK);
    HXCHECK_EQ_INT(hxq_snap_copy_begin(sn, &a), HXQ_E_BUSY);
    HXREQUIRE_EQ_INT(hxq_snap_copy_step(sn, 200, &done), HXQ_OK);
    HXCHECK(!done);
    HXREQUIRE_EQ_INT(a.size(a.ctx, &size), 0);
    HXCHECK(size > 0);
    HXREQUIRE_EQ_INT(hxq_snap_copy_step(sn, 0, &done), HXQ_E_INVALID); /* a budget */
    HXREQUIRE_EQ_INT(hxq_snap_copy_abort(sn), HXQ_OK); /* dst cut back to empty */
    HXREQUIRE_EQ_INT(a.size(a.ctx, &size), 0);
    HXCHECK_EQ_UINT(size, 0);
    HXREQUIRE_EQ_INT(hxq_snap_copy_begin(sn, &a), HXQ_OK); /* again, then the close */
    HXREQUIRE_EQ_INT(hxq_snap_copy_step(sn, 200, &done), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn2), HXQ_OK); /* another snapshot's copy too */
    HXREQUIRE_EQ_INT(hxq_snap_copy_begin(sn2, &b), HXQ_E_INVALID); /* (b: not empty) */
    HXREQUIRE_EQ_INT(hxq_snap_close(sn), HXQ_OK);
    HXREQUIRE_EQ_INT(a.size(a.ctx, &size), 0);
    HXCHECK_EQ_UINT(size, 0);
    HXREQUIRE_EQ_INT(hxq_snap_copy_to(sn2, &a), HXQ_OK); /* the emptied one */
    HXREQUIRE_EQ_INT(hxq_snap_close(sn2), HXQ_OK);
    {
        hxq_db *cp = open_copy(&a);
        db_matches(cp, &snap_m[0]);
        hxq_close(cp);
    }
    b.close(b.ctx);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
}

/* ---- key order ------------------------------------------------------------------ */

static int kcmp(const void *a, uint32_t al, const void *b, uint32_t bl)
{
    int c = memcmp(a, b, al < bl ? al : bl);
    return c ? c : al < bl ? -1 : al > bl;
}

/* The model's live keys in key order, in [lo, hi): their indexes. */
static int sorted_keys(const model *m, const char *lo, uint32_t lolen, const char *hi,
                       uint32_t hilen, int *out)
{
    int n = 0, k, i;
    for (k = 0; k < NKEYS; k++) {
        char name[400];
        uint32_t nl = kname(k, name);
        if (!m->live[k] || (lo && kcmp(name, nl, lo, lolen) < 0) ||
            (hi && kcmp(name, nl, hi, hilen) >= 0))
            continue;
        for (i = n; i > 0; i--) { /* insertion */
            char other[400];
            uint32_t ol = kname(out[i - 1], other);
            if (kcmp(other, ol, name, nl) < 0)
                break;
            out[i] = out[i - 1];
        }
        out[i] = k;
        n++;
    }
    return n;
}

/* A bound: a key's name, a piece of one, or nothing. */
static uint32_t bound(char *b, int *none)
{
    uint32_t r = rnd() % 6, n;
    *none = r == 0;
    if (r == 1) {
        b[0] = 'k';
        b[1] = (char)('0' + rnd() % 5);
        return 2;
    }
    if (r == 2) {
        memset(b, 'L', 300);
        return 300;
    }
    n = kname((int)(rnd() % NKEYS), b);
    if (r == 3 && n > 1)
        n--; /* a prefix of it */
    return n;
}

/* The snapshot's ranges, prefixes and reverses against its model, with
 * writes (and so new preimages) after every step. */
static void ordered_snapshot_ranges_body(void)
{
    hxq_db *db = NULL;
    int round;
    memset(&now_m, 0, sizeof now_m);
    rng = 47;
    HXREQUIRE_EQ_INT(open_ram(0, NULL, &db), HXQ_OK);
    for (round = 0; round < 60; round++) {
        hxq_snap *sn = NULL;
        int t;
        churn(db, &now_m, 30);
        HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
        snap_m[0] = now_m;
        for (t = 0; t < 6; t++) {
            char lo[400], hi[400];
            int lnone, hnone, want[NKEYS], n, i, rev = (int)(rnd() % 2), pre = t % 3 == 2;
            uint32_t ll = bound(lo, &lnone), hl = bound(hi, &hnone);
            hxq_iter *it = NULL;
            const void *key;
            uint32_t kl, vl;
            hxq_status s;
            if (pre) {
                if (lnone)
                    ll = 0;
                HXREQUIRE_EQ_INT(hxq_snap_iter_open_prefix(sn, lo, ll,
                                                           rev ? HXQ_ITER_REVERSE : 0, &it),
                                 HXQ_OK);
                n = 0;
                {
                    int all[NKEYS], m2 = sorted_keys(&snap_m[0], NULL, 0, NULL, 0, all);
                    for (i = 0; i < m2; i++) {
                        char name[400];
                        uint32_t nl = kname(all[i], name);
                        if (nl >= ll && memcmp(name, lo, ll) == 0)
                            want[n++] = all[i];
                    }
                }
            } else {
                HXREQUIRE_EQ_INT(hxq_snap_iter_open_range(sn, lnone ? NULL : lo, lnone ? 0 : ll,
                                                          hnone ? NULL : hi, hnone ? 0 : hl,
                                                          rev ? HXQ_ITER_REVERSE : 0, &it),
                                 HXQ_OK);
                n = sorted_keys(&snap_m[0], lnone ? NULL : lo, ll, hnone ? NULL : hi, hl, want);
            }
            HXCHECK_EQ_INT(hxq_iter_seek(it, "k", 1), HXQ_E_INVALID);
            for (i = 0; (s = hxq_iter_next(it, &key, &kl, &vl)) == HXQ_OK; i++) {
                static uint8_t v[MAXV];
                int k = key_index(key, kl), w;
                HXREQUIRE(i < n);
                w = want[rev ? n - 1 - i : i];
                HXREQUIRE_EQ_INT(k, w);
                HXREQUIRE_EQ_INT(hxq_iter_value(it, v, sizeof v, &vl), HXQ_OK);
                HXREQUIRE(vl == snap_m[0].len[k] && memcmp(v, snap_m[0].val[k], vl) == 0);
                churn(db, &now_m, (int)(rnd() % 3)); /* between steps */
            }
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
            HXREQUIRE_EQ_INT(i, n);
            HXCHECK_EQ_INT(hxq_iter_next(it, &key, &kl, &vl), HXQ_NOT_FOUND);
            hxq_iter_close(it);
        }
        snap_matches(db, sn, &snap_m[0]);
        HXREQUIRE_EQ_INT(hxq_snap_close(sn), HXQ_OK);
        if (round % 20 == 19)
            HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
    }
    db_matches(db, &now_m);
    hxq_close(db);
}

HXTEST(ordered_snapshot_ranges, .timeout_ms = 120000)
{
    test_key = NULL;
    ordered_snapshot_ranges_body();
}

HXTEST(ordered_snapshot_ranges_encrypted, .timeout_ms = 120000)
{
    tk_run(ordered_snapshot_ranges_body);
}

/* Copies and ordered iterators with every allocation failing: a failed
 * step stops where it is and goes on; the copy comes out whole. */
static void copies_with_allocations_failing_body(void)
{
    int once;
    for (once = 0; once <= 1; once++) {
        long k;
        int nomems = 0;
        for (k = 0;; k++) {
            counting c;
            hxq_allocator al;
            hxq_db *db = NULL, *cp;
            hxq_snap *sn = NULL;
            hxq_storage dst;
            hxq_iter *it = NULL;
            hxq_status s;
            int done = 0, tries = 0;
            memset(&c, 0, sizeof c);
            c.fail_after = -1;
            al = counting_allocator(&c, -1);
            memset(&now_m, 0, sizeof now_m);
            rng = 53;
            HXREQUIRE_EQ_INT(open_ram(0, &al, &db), HXQ_OK);
            churn(db, &now_m, 30);
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
            snap_m[0] = now_m;
            { /* fewer keys now than the snapshot has: the copy's index grows */
                int kk;
                for (kk = 0; kk < NKEYS; kk += 2) {
                    char key[400];
                    uint32_t kl = kname(kk, key);
                    hxq_delete(db, key, kl);
                }
            }
            HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &dst), HXQ_OK);
            c.calls = 0;
            c.fail_after = k;
            c.fail_once = once;
            s = hxq_snap_copy_begin(sn, &dst);
            if (s == HXQ_E_NOMEM) {
                nomems++;
                c.fail_after = -1;
                HXREQUIRE_EQ_INT(hxq_snap_copy_begin(sn, &dst), HXQ_OK);
            } else {
                HXREQUIRE_EQ_INT(s, HXQ_OK);
            }
            while (!done) {
                s = hxq_snap_copy_step(sn, 500, &done);
                if (s == HXQ_E_NOMEM) {
                    nomems++;
                    if (++tries > 3)
                        c.fail_after = -1; /* (failing for good: let it finish) */
                    continue;
                }
                HXREQUIRE_EQ_INT(s, HXQ_OK);
            }
            c.fail_after = k; /* an ordered iterator, failing */
            c.calls = 0;
            s = hxq_snap_iter_open_range(sn, "k1", 2, NULL, 0, 0, &it);
            if (s == HXQ_E_NOMEM) {
                nomems++;
                HXREQUIRE(it == NULL);
            } else {
                const void *key;
                uint32_t kl, vl;
                HXREQUIRE_EQ_INT(s, HXQ_OK);
                while ((s = hxq_iter_next(it, &key, &kl, &vl)) == HXQ_OK)
                    ;
                HXREQUIRE(s == HXQ_NOT_FOUND || s == HXQ_E_NOMEM);
                hxq_iter_close(it);
            }
            c.fail_after = -1;
            HXREQUIRE_EQ_INT(hxq_snap_close(sn), HXQ_OK);
            cp = open_copy(&dst);
            db_matches(cp, &snap_m[0]);
            hxq_close(cp);
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            HXREQUIRE_EQ_INT(c.live, 0);
            HXREQUIRE_EQ_UINT(c.bytes, 0);
            if (c.failures == 0)
                break;
        }
        hxtests_note("once %d: %ld calls, %d failed", once, k, nomems);
        HXCHECK(k > 5 && nomems > 5);
    }
}

HXTEST(copies_with_allocations_failing, .timeout_ms = 120000)
{
    test_key = NULL;
    copies_with_allocations_failing_body();
}

HXTEST(copies_with_allocations_failing_encrypted, .timeout_ms = 120000)
{
    tk_run(copies_with_allocations_failing_body);
}

/* A storage that counts the bytes read through it. */
typedef struct counted
{
    hxq_storage in;
    uint64_t read_bytes;
} counted;

static int cn_read(void *ctx, uint64_t at, void *buf, size_t n)
{
    counted *c = (counted *)ctx;
    c->read_bytes += n;
    return c->in.read(c->in.ctx, at, buf, n);
}
static int cn_append(void *ctx, const void *buf, size_t n, uint64_t *off)
{
    counted *c = (counted *)ctx;
    return c->in.append(c->in.ctx, buf, n, off);
}
static int cn_size(void *ctx, uint64_t *size)
{
    counted *c = (counted *)ctx;
    return c->in.size(c->in.ctx, size);
}
static int cn_sync(void *ctx)
{
    counted *c = (counted *)ctx;
    return c->in.sync(c->in.ctx);
}
static int cn_truncate(void *ctx, uint64_t size)
{
    counted *c = (counted *)ctx;
    return c->in.truncate(c->in.ctx, size);
}
static void cn_close(void *ctx)
{
    counted *c = (counted *)ctx;
    c->in.close(c->in.ctx);
}

/* A copy opens from its checkpoint: big values are never read. */
static void a_copy_opens_from_its_checkpoint_body(void)
{
    static uint8_t v[2000];
    hxq_db *db = NULL, *cp = NULL;
    hxq_snap *sn = NULL;
    hxq_storage dst, wrapped;
    hxq_options o;
    counted cn;
    uint64_t size = 0;
    int i;
    HXREQUIRE_EQ_INT(open_ram(0, NULL, &db), HXQ_OK);
    for (i = 0; i < 40; i++) {
        char k[16];
        int kl = sprintf(k, "big%02d", i);
        memset(v, 'a' + i % 26, sizeof v);
        HXREQUIRE_EQ_INT(hxq_put(db, k, (uint32_t)kl, v, sizeof v), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &dst), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snap_copy_to(sn, &dst), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snap_close(sn), HXQ_OK);
    HXREQUIRE_EQ_INT(dst.size(dst.ctx, &size), 0);
    cn.in = dst;
    cn.read_bytes = 0;
    wrapped.read = cn_read;
    wrapped.append = cn_append;
    wrapped.size = cn_size;
    wrapped.sync = cn_sync;
    wrapped.truncate = cn_truncate;
    wrapped.close = cn_close;
    wrapped.ctx = &cn;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &wrapped;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &cp), HXQ_OK);
    hxtests_note("the copy: %lu bytes, %lu read to open it", (unsigned long)size,
                 (unsigned long)cn.read_bytes);
    HXCHECK(cn.read_bytes < size / 4);
    HXCHECK_EQ_UINT(hxq_count(cp), 40);
    hxq_close(cp);
    hxq_close(db);
}

HXTEST(a_copy_opens_from_its_checkpoint)
{
    test_key = NULL;
    a_copy_opens_from_its_checkpoint_body();
}

HXTEST(a_copy_opens_from_its_checkpoint_encrypted)
{
    tk_run(a_copy_opens_from_its_checkpoint_body);
}

/* Prefixes that end in 0xFF bytes (no next prefix: up to the end), and a
 * prefix of only 0xFF. */
HXTEST(snapshot_prefixes_of_ff)
{
    static const char *const keys[] = { "\xfe", "\xfe\xff", "\xfe\xff\x01", "\xff",
                                        "\xff\x01", "\xff\xff", "\xff\xff\x00", "a" };
    static const struct
    {
        const char *prefix;
        uint32_t plen;
        int want[8], n;
    } cases[] = {
        { "\xfe\xff", 2, { 1, 2 }, 2 },
        { "\xff", 1, { 3, 4, 5, 6 }, 4 },
        { "\xff\xff", 2, { 5, 6 }, 2 },
        { "\xfe", 1, { 0, 1, 2 }, 3 },
    };
    hxq_db *db = NULL;
    hxq_snap *sn = NULL;
    size_t i, c;
    HXREQUIRE_EQ_INT(open_ram(0, NULL, &db), HXQ_OK);
    for (i = 0; i < sizeof keys / sizeof keys[0]; i++)
        HXREQUIRE_EQ_INT(hxq_put(db, keys[i], (uint32_t)(strlen(keys[i]) + (i == 6)), "v", 1),
                         HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_delete(db, "\xff\x01", 2), HXQ_OK); /* (a preimage) */
    for (c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        hxq_iter *it = NULL;
        const void *key;
        uint32_t kl, vl;
        int n = 0;
        HXREQUIRE_EQ_INT(hxq_snap_iter_open_prefix(sn, cases[c].prefix, cases[c].plen, 0, &it),
                         HXQ_OK);
        while (hxq_iter_next(it, &key, &kl, &vl) == HXQ_OK) {
            int w = cases[c].want[n];
            HXREQUIRE(n < cases[c].n);
            HXCHECK(kl == strlen(keys[w]) + (w == 6) && memcmp(key, keys[w], kl) == 0);
            n++;
        }
        HXCHECK_EQ_INT(n, cases[c].n);
        hxq_iter_close(it);
    }
    HXREQUIRE_EQ_INT(hxq_snap_close(sn), HXQ_OK);
    hxq_close(db);
}

HXTESTS_MAIN()
