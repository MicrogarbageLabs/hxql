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
    HXREQUIRE_EQ_UINT(hxq_count(db), live);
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

HXTEST(several_snapshots_against_models, .timeout_ms = 120000)
{
    rng = 3;
    several_snapshots(0);
}

HXTEST(several_snapshots_compressed, .timeout_ms = 120000)
{
    rng = 5;
    several_snapshots(32);
}

/* An iterator of a snapshot, half read, while writes go on: the rest is
 * still the snapshot's; and writes are not busy for it. */
HXTEST(an_iterator_through_writes)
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
HXTEST(every_allocation_failing, .timeout_ms = 120000)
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
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            HXREQUIRE_EQ_INT(c.live, 0);
            HXREQUIRE_EQ_UINT(c.bytes, 0);
            if (c.failures == 0)
                break;
        }
        HXCHECK(k > 5 && nomems > 5);
    }
}

HXTESTS_MAIN()
