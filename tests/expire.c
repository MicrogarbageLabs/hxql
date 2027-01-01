/*
 * expire: key expiry (format 6.0, milestone 39). A model with a test
 * clock moved forwards and backwards; random puts with and without an
 * expiry, deletes, transactions (some rolled back), compactions (whole
 * and in steps): after every step, every read path against the model
 * (get, get_alloc, exists, expires, plain, range, prefix and reverse
 * iteration, snapshots, a replica caught up through the feed), plain and
 * compressed. Then the rules: no clock, an older format, conversion.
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

#define NK 40
#define MAXV 200

static uint64_t now = 1000; /* the test clock */

static uint64_t test_clock(void *ctx)
{
    (void)ctx;
    return now;
}

static uint32_t rng = 1;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

typedef struct model
{
    int live[NK];        /* a record holds the key (expired or not) */
    uint64_t exp[NK];    /* its expiry, 0: none */
    uint32_t len[NK];
    uint8_t val[NK][MAXV];
} model;

static int visible(const model *m, int k)
{
    return m->live[k] && (m->exp[k] == 0 || now < m->exp[k]);
}

/* Some keys long, most short; every third shares a prefix "p". */
static uint32_t kname(int k, char *out)
{
    if (k % 7 == 0) {
        memset(out, 'L', 120);
        return (uint32_t)(120 + sprintf(out + 120, "%02d", k));
    }
    return (uint32_t)sprintf(out, k % 3 ? "k%02d" : "p%02d", k);
}

static int key_index(const void *key, uint32_t klen)
{
    char b[200];
    int i;
    for (i = 0; i < NK; i++)
        if (kname(i, b) == klen && memcmp(b, key, klen) == 0)
            return i;
    return -1;
}

static hxq_status open_db(uint32_t compress_min, int clock, const hxq_allocator *a, hxq_db **db)
{
    hxq_options o;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.compress_min = compress_min;
    o.alloc = a;
    o.checkpoint_bytes = 4096;
    if (clock)
        o.clock = test_clock;
    return hxq_open(NULL, &o, db);
}

/* One write on db and the model: a put (expiring half the time: in the
 * past, soon or later), or a delete (of an expired key too: it has a
 * record). */
static void write_one(hxq_db *db, model *m)
{
    char key[200];
    int k = (int)(rnd() % NK);
    uint32_t kl = kname(k, key), j, r = rnd() % 10;
    if (r < 2) {
        hxq_status s = hxq_delete(db, key, kl);
        HXREQUIRE_EQ_INT(s, m->live[k] ? HXQ_OK : HXQ_NOT_FOUND);
        m->live[k] = 0;
        return;
    }
    m->len[k] = rnd() % MAXV;
    for (j = 0; j < m->len[k]; j++)
        m->val[k][j] = rnd() % 2 ? (uint8_t)"abcd"[j % 4] : (uint8_t)rnd();
    if (r < 6) {
        uint64_t e = rnd() % 4 == 0 ? now - rnd() % 10 : now + 1 + rnd() % 40;
        if (e == 0)
            e = 1;
        HXREQUIRE_EQ_INT(hxq_put_expiring(db, key, kl, m->val[k], m->len[k], e), HXQ_OK);
        m->exp[k] = e;
    } else {
        HXREQUIRE_EQ_INT(hxq_put(db, key, kl, m->val[k], m->len[k]), HXQ_OK);
        m->exp[k] = 0;
    }
    m->live[k] = 1;
}

static void churn(hxq_db *db, model *m, int n)
{
    int u;
    for (u = 0; u < n; u++) {
        uint32_t r = rnd() % 12;
        if (r == 0) {
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        } else if (r == 1) {
            now += rnd() % 15; /* time goes on */
        } else if (r == 2 && now > 30) {
            now -= rnd() % 8; /* or back (a clock reset) */
        } else if (r < 5) {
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

/* ---- the read paths against the model ---------------------------------------------- */

static int kcmp(const void *a, uint32_t al, const void *b, uint32_t bl)
{
    int c = memcmp(a, b, al < bl ? al : bl);
    return c ? c : al < bl ? -1 : al > bl;
}

/* The visible keys with prefix (NULL: all), in key order. */
static int sorted_visible(const model *m, const char *prefix, int *out)
{
    int n = 0, k, i;
    for (k = 0; k < NK; k++) {
        char name[200], other[200];
        uint32_t nl = kname(k, name);
        if (!visible(m, k) || (prefix && (nl < 1 || name[0] != prefix[0])))
            continue;
        for (i = n; i > 0; i--) {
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

/* An iterator's keys and values against want[0..n) (any order: NULL). */
static void iter_is(hxq_iter *it, const model *m, const int *want, int n)
{
    static uint8_t v[MAXV];
    const void *key;
    uint32_t kl, vl;
    hxq_status s;
    int i = 0, seen[NK];
    memset(seen, 0, sizeof seen);
    while ((s = hxq_iter_next(it, &key, &kl, &vl)) == HXQ_OK) {
        int k = key_index(key, kl);
        HXREQUIRE(k >= 0 && visible(m, k) && !seen[k]);
        seen[k] = 1;
        if (want) {
            HXREQUIRE(i < n);
            HXREQUIRE_EQ_INT(k, want[i]);
        }
        HXREQUIRE_EQ_INT(hxq_iter_value(it, v, sizeof v, &vl), HXQ_OK);
        HXREQUIRE(vl == m->len[k] && memcmp(v, m->val[k], vl) == 0);
        i++;
    }
    HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
    HXREQUIRE_EQ_INT(i, n);
    hxq_iter_close(it);
}

static void matches(hxq_db *db, const model *m)
{
    static uint8_t v[MAXV];
    int k, want[NK], n, nvis = 0;
    uint64_t live = 0;
    hxq_iter *it = NULL;
    for (k = 0; k < NK; k++) {
        char name[200];
        uint32_t nl = kname(k, name), got = 0;
        uint64_t at = 7;
        void *a = NULL;
        hxq_status s = hxq_get(db, name, nl, v, sizeof v, &got);
        live += m->live[k];
        if (!visible(m, k)) {
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
            HXREQUIRE_EQ_INT(hxq_exists(db, name, nl), HXQ_NOT_FOUND);
            HXREQUIRE_EQ_INT(hxq_get_alloc(db, name, nl, &a, &got), HXQ_NOT_FOUND);
            HXREQUIRE_EQ_INT(hxq_expires(db, name, nl, &at), HXQ_NOT_FOUND);
            continue;
        }
        nvis++;
        HXREQUIRE_EQ_INT(s, HXQ_OK);
        HXREQUIRE(got == m->len[k] && memcmp(v, m->val[k], got) == 0);
        HXREQUIRE_EQ_INT(hxq_exists(db, name, nl), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_get_alloc(db, name, nl, &a, &got), HXQ_OK);
        HXREQUIRE(got == m->len[k] && (got == 0 || memcmp(a, m->val[k], got) == 0));
        hxq_free(db, a);
        HXREQUIRE_EQ_INT(hxq_expires(db, name, nl, &at), HXQ_OK);
        HXREQUIRE_EQ_UINT(at, m->exp[k]);
    }
    HXREQUIRE_EQ_UINT(hxq_count(db), live); /* (expired ones still count) */
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
    iter_is(it, m, NULL, nvis);
    n = sorted_visible(m, NULL, want);
    HXREQUIRE_EQ_INT(hxq_iter_open_range(db, NULL, 0, NULL, 0, 0, &it), HXQ_OK);
    iter_is(it, m, want, n);
    {
        int rev[NK], i;
        for (i = 0; i < n; i++)
            rev[i] = want[n - 1 - i];
        HXREQUIRE_EQ_INT(hxq_iter_open_range(db, NULL, 0, NULL, 0, HXQ_ITER_REVERSE, &it),
                         HXQ_OK);
        iter_is(it, m, rev, n);
    }
    n = sorted_visible(m, "p", want);
    HXREQUIRE_EQ_INT(hxq_iter_open_prefix(db, "p", 1, 0, &it), HXQ_OK);
    iter_is(it, m, want, n);
}

/* A snapshot is its moment's model, with expiry by the clock now. */
static void snap_matches(hxq_snap *sn, const model *m)
{
    static uint8_t v[MAXV];
    int k, want[NK], n, nvis = 0;
    hxq_iter *it = NULL;
    for (k = 0; k < NK; k++) {
        char name[200];
        uint32_t nl = kname(k, name), got = 0;
        hxq_status s = hxq_snap_get(sn, name, nl, v, sizeof v, &got);
        if (!visible(m, k)) {
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
            HXREQUIRE_EQ_INT(hxq_snap_exists(sn, name, nl), HXQ_NOT_FOUND);
            continue;
        }
        nvis++;
        HXREQUIRE_EQ_INT(s, HXQ_OK);
        HXREQUIRE(got == m->len[k] && memcmp(v, m->val[k], got) == 0);
        HXREQUIRE_EQ_INT(hxq_snap_exists(sn, name, nl), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_snap_iter_open(sn, &it), HXQ_OK);
    iter_is(it, m, NULL, nvis);
    n = sorted_visible(m, NULL, want);
    HXREQUIRE_EQ_INT(hxq_snap_iter_open_range(sn, NULL, 0, NULL, 0, 0, &it), HXQ_OK);
    iter_is(it, m, want, n);
}

/* ---- the tests --------------------------------------------------------------------------- */

static model now_m, snap_m;

static void against_a_model(uint32_t compress_min)
{
    hxq_db *db = NULL, *rep = NULL;
    hxq_snap *sn = NULL;
    hxq_stats st;
    int round, compactions = 0, hidden = 0;
    memset(&now_m, 0, sizeof now_m);
    now = 1000;
    HXREQUIRE_EQ_INT(open_db(compress_min, 1, NULL, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(open_db(0, 1, NULL, &rep), HXQ_OK); /* a replica */
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    HXCHECK_EQ_UINT(st.format_major, 8); /* (6.0 before milestone 47) */
    for (round = 0; round < 80; round++) {
        int k;
        churn(db, &now_m, 10 + (int)(rnd() % 20));
        matches(db, &now_m);
        for (k = 0; k < NK; k++)
            hidden += now_m.live[k] && !visible(&now_m, k);
        if (!sn && rnd() % 4 == 0) {
            HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
            snap_m = now_m;
        }
        if (sn) {
            snap_matches(sn, &snap_m);
            if (rnd() % 3 == 0) {
                HXREQUIRE_EQ_INT(hxq_snap_close(sn), HXQ_OK);
                sn = NULL;
            }
        }
        /* the replica: what the feed carried, by the same clock */
        HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_replicate(db, rep, 0, NULL), HXQ_OK);
        for (k = 0; k < NK; k++) {
            char name[200];
            uint32_t nl = kname(k, name);
            uint64_t a1 = 0, a2 = 0;
            hxq_status s1 = hxq_expires(db, name, nl, &a1), s2 = hxq_expires(rep, name, nl, &a2);
            HXREQUIRE_EQ_INT(s1, s2);
            HXREQUIRE_EQ_UINT(a1, a2);
        }
        if (round % 5 == 4) { /* a compaction leaves the expired out */
            if (sn) { /* (it waits for snapshots) */
                HXREQUIRE_EQ_INT(hxq_snap_close(sn), HXQ_OK);
                sn = NULL;
            }
            if (round % 10 == 4) {
                HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
            } else { /* in steps, the clock still: writes between them */
                int done = 0;
                HXREQUIRE_EQ_INT(hxq_compact_begin(db), HXQ_OK);
                while (!done) {
                    HXREQUIRE_EQ_INT(hxq_compact_step(db, 1 + rnd() % 3000, &done), HXQ_OK);
                    if (!done)
                        write_one(db, &now_m);
                }
            }
            /* every record it copied was expired or not by a clock that stood
             * still: whatever had expired is gone, put since or not */
            for (k = 0; k < NK; k++)
                if (!visible(&now_m, k))
                    now_m.live[k] = 0;
            compactions++;
            matches(db, &now_m);
            HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
            HXCHECK_EQ_UINT(st.format_major, 8); /* (6.0 before milestone 47) */
        }
    }
    hxtests_note("%d compactions; %d keys seen expired and not yet removed", compactions,
                 hidden);
    HXCHECK(hidden > 100 && compactions == 16);
    hxq_snap_close(sn);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(rep), HXQ_OK);
}

HXTEST(every_read_path_against_a_model, .timeout_ms = 300000)
{
    rng = 17;
    against_a_model(0);
}

HXTEST(compressed_values_that_expire, .timeout_ms = 300000)
{
    rng = 19;
    against_a_model(32);
}

/* A snapshot's copy leaves out what has expired when it is copied. */
HXTEST(a_copy_leaves_the_expired_out)
{
    hxq_db *db = NULL, *cp = NULL;
    hxq_snap *sn = NULL;
    hxq_storage dst;
    hxq_options o;
    int k;
    memset(&now_m, 0, sizeof now_m);
    now = 500;
    rng = 23;
    HXREQUIRE_EQ_INT(open_db(0, 1, NULL, &db), HXQ_OK);
    churn(db, &now_m, 60);
    HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
    snap_m = now_m;
    now += 20;
    for (k = 0; k < NK; k++)
        if (!visible(&snap_m, k))
            snap_m.live[k] = 0;
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &dst), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snap_copy_to(sn, &dst), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snap_close(sn), HXQ_OK);
    hxq_options_init(&o);
    o.storage = &dst;
    o.clock = test_clock;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &cp), HXQ_OK);
    matches(cp, &snap_m);
    now += 100; /* the copy's own clock hides the rest in time (still records) */
    matches(cp, &snap_m);
    hxq_close(cp);
    hxq_close(db);
}

HXTEST(rules)
{
    hxq_db *db = NULL, *old = NULL, *rep = NULL;
    hxq_stats st;
    hxq_options o;
    hxq_storage ram;
    uint64_t at = 9;
    uint8_t buf[16];
    uint32_t n = 0;
    now = 100;
    /* no clock: a 4.1 database, and no expiring puts */
    HXREQUIRE_EQ_INT(open_db(0, 0, NULL, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    HXCHECK_EQ_UINT(st.format_major, 4);
    HXCHECK_EQ_INT(hxq_put_expiring(db, "a", 1, "1", 1, 200), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_put_expiring(db, "a", 1, "1", 1, 0), HXQ_OK); /* 0: a plain put */
    HXCHECK_EQ_INT(hxq_expires(db, "a", 1, &at), HXQ_OK);
    HXCHECK_EQ_UINT(at, 0);
    HXCHECK_EQ_INT(hxq_put_expiring(db, "\0x", 2, "1", 1, 200), HXQ_E_INVALID); /* reserved */
    HXCHECK_EQ_INT(hxq_expires(NULL, "a", 1, &at), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_expires(db, "a", 1, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_expires(db, "zz", 2, &at), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    /* an older database, opened with a clock: plain puts only, until a
     * compaction (with the clock) makes it 8.0 (6.0 before milestone 47) */
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &ram), HXQ_OK);
    hxq_options_init(&o);
    o.storage = &ram;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &old), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(old, "k", 1, "v", 1), HXQ_OK);
    o.clock = test_clock;
    {
        /* the same storage, reopened with a clock (the handle took it: a
         * close closes it, so re-open on a copy of its bytes instead) */
        hxq_storage copy;
        uint64_t size = 0, off = 0;
        uint8_t img[4096];
        HXREQUIRE_EQ_INT(hxq_sync(old), HXQ_OK);
        HXREQUIRE_EQ_INT(ram.size(ram.ctx, &size), 0);
        HXREQUIRE(size <= sizeof img);
        HXREQUIRE_EQ_INT(ram.read(ram.ctx, 0, img, (size_t)size), 0);
        HXCHECK_EQ_INT(hxq_close(old), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &copy), HXQ_OK);
        HXREQUIRE_EQ_INT(copy.append(copy.ctx, img, (size_t)size, &off), 0);
        o.storage = &copy;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &old), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_get_stats(old, &st), HXQ_OK);
    HXCHECK_EQ_UINT(st.format_major, 4);
    HXCHECK_EQ_INT(hxq_put_expiring(old, "e", 1, "1", 1, 200), HXQ_E_FORMAT);
    HXCHECK_EQ_INT(hxq_put(old, "e", 1, "1", 1), HXQ_OK);
    {
        hxq_storage next; /* (a storage of the caller's: compacted into another) */
        HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &next), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_compact_to(old, &next), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_get_stats(old, &st), HXQ_OK);
    HXCHECK_EQ_UINT(st.format_major, 8); /* (6.0 before milestone 47) */
    HXCHECK_EQ_INT(hxq_put_expiring(old, "e", 1, "2", 1, 200), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(old, "e", 1, buf, sizeof buf, &n), HXQ_OK);
    now = 200; /* the moment it expires */
    HXCHECK_EQ_INT(hxq_get(old, "e", 1, buf, sizeof buf, &n), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_exists(old, "e", 1), HXQ_NOT_FOUND);
    HXCHECK_EQ_UINT(hxq_count(old), 2); /* still a record */
    now = 199; /* back: it is there again */
    HXCHECK_EQ_INT(hxq_get(old, "e", 1, buf, sizeof buf, &n), HXQ_OK);
    HXCHECK(n == 1 && buf[0] == '2');
    HXCHECK_EQ_INT(hxq_put(old, "e", 1, "3", 1), HXQ_OK); /* a plain put: for good */
    now = 1000;
    HXCHECK_EQ_INT(hxq_get(old, "e", 1, buf, sizeof buf, &n), HXQ_OK);
    /* a replica with no clock cannot take an expiring change */
    HXCHECK_EQ_INT(hxq_put_expiring(old, "f", 1, "1", 1, 5000), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(old), HXQ_OK);
    HXREQUIRE_EQ_INT(open_db(0, 0, NULL, &rep), HXQ_OK);
    HXCHECK_EQ_INT(hxq_replicate(old, rep, 0, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_exists(rep, "f", 1), HXQ_NOT_FOUND); /* (nothing of it stayed) */
    HXCHECK_EQ_INT(hxq_close(rep), HXQ_OK);
    /* an 8.0 database opened without a clock: nothing expires there */
    now = 99999;
    HXCHECK_EQ_INT(hxq_close(old), HXQ_OK);
}

/* A damaged record is corrupt, expired or not: its expiry saying it has
 * gone never hides the damage. */
static int edge_random(void *ctx, void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    (void)ctx;
    while (n--)
        *p++ = (uint8_t)rnd();
    return 0;
}

/* The expiry a record carries does not count against max_value_len: a
 * value of exactly that length, and each a little shorter, is read back
 * by every path, also after a reopen; one longer is refused. */
HXTEST(values_at_the_limit_that_expire)
{
    enum { LIM = 100 };
    int kind; /* plain, encrypted, compressing (some values do not shrink) */
    for (kind = 0; kind < 3; kind++) {
        char path[1024];
        uint8_t v[LIM + 1], got[LIM + 8];
        hxq_crypto key = { { 0 }, NULL, NULL, { 0 } };
        hxq_options o;
        hxq_db *db = NULL, *copy = NULL;
        uint32_t n, vl;
        int pass, k;
        now = 1000;
        snprintf(path, sizeof path, "%s/edge%d.db", hxtests_dir(), kind);
        remove(path);
        memset(&key, 0, sizeof key);
        key.random = edge_random;
        hxq_options_init(&o);
        o.flags = HXQ_OPEN_CREATE;
        o.clock = test_clock;
        o.max_value_len = LIM;
        o.crypto = kind == 1 ? &key : NULL;
        o.compress_min = kind == 2 ? 16 : 0;
        for (k = 0; k <= LIM; k++)
            v[k] = (uint8_t)(kind == 2 && k > 40 ? rnd() : (uint32_t)k);
        HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
        for (n = LIM - 12; n <= LIM; n++)
            HXREQUIRE_EQ_INT(hxq_put_expiring(db, &n, 4, v, n, 5000), HXQ_OK);
        HXCHECK_EQ_INT(hxq_put_expiring(db, "x", 1, v, LIM + 1, 5000), HXQ_E_TOO_LARGE);
        for (pass = 0; pass < 3; pass++) { /* as written, compacted, a replica */
            hxq_db *at = db;
            hxq_iter *it = NULL;
            const void *kp;
            uint32_t kl;
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            o.flags = pass ? 0 : HXQ_OPEN_CHECK_ALL;
            HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
            at = db;
            if (pass == 2) {
                o.flags = HXQ_OPEN_RAM;
                HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &copy), HXQ_OK);
                HXCHECK_EQ_INT(hxq_replicate(db, copy, 0, NULL), HXQ_OK);
                at = copy;
            }
            for (n = LIM - 12; n <= LIM; n++) {
                HXCHECK_EQ_INT(hxq_get(at, &n, 4, got, sizeof got, &vl), HXQ_OK);
                HXCHECK(vl == n && memcmp(got, v, n) == 0);
            }
            HXREQUIRE_EQ_INT(hxq_iter_open(at, &it), HXQ_OK);
            for (k = 0; hxq_iter_next(it, &kp, &kl, &vl) == HXQ_OK; k++)
                HXCHECK_EQ_INT(hxq_iter_value(it, got, sizeof got, &vl), HXQ_OK);
            hxq_iter_close(it);
            HXCHECK_EQ_INT(k, 13 + (pass == 2)); /* (a replica keeps its position in a key) */
            if (pass == 0)
                HXCHECK_EQ_INT(hxq_compact(db), HXQ_OK);
        }
        HXCHECK_EQ_INT(hxq_close(copy), HXQ_OK);
        HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
        remove(path);
    }
}

HXTEST(damage_is_not_hidden)
{
    hxq_storage ram, copy;
    hxq_options o;
    hxq_db *db = NULL;
    uint8_t img[4096], v[16];
    uint64_t size = 0, off = 0;
    uint32_t n = 0;
    size_t i;
    now = 100;
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &ram), HXQ_OK);
    hxq_options_init(&o);
    o.storage = &ram;
    o.clock = test_clock;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put_expiring(db, "d", 1, "hello", 5, 300), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK); /* (opened from it: no record is read) */
    HXREQUIRE_EQ_INT(ram.size(ram.ctx, &size), 0);
    HXREQUIRE(size <= sizeof img);
    HXREQUIRE_EQ_INT(ram.read(ram.ctx, 0, img, (size_t)size), 0);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    for (i = 0; i + 5 <= size && memcmp(img + i, "hello", 5) != 0; i++)
        ;
    HXREQUIRE(i + 5 <= size);
    img[i + 2] ^= 0x20; /* "heLlo": the value, not the expiry */
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &copy), HXQ_OK);
    HXREQUIRE_EQ_INT(copy.append(copy.ctx, img, (size_t)size, &off), 0);
    o.storage = &copy;
    o.flags = HXQ_OPEN_READONLY;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(db, "d", 1, v, sizeof v, &n), HXQ_E_CORRUPT); /* live: read */
    now = 400;
    HXCHECK_EQ_INT(hxq_get(db, "d", 1, v, sizeof v, &n), HXQ_E_CORRUPT); /* expired */
    HXCHECK_EQ_INT(hxq_exists(db, "d", 1), HXQ_E_CORRUPT);
    hxq_close(db);
}

/* Every allocation failing: an expiring put either writes everything or
 * nothing; a compaction that converts goes on after a failed step. */
HXTEST(allocation_failures, .timeout_ms = 120000)
{
    int once;
    for (once = 0; once <= 1; once++) {
        long k;
        int nomems = 0;
        for (k = 0;; k++) {
            counting c;
            hxq_allocator a;
            hxq_db *db = NULL;
            int i;
            memset(&c, 0, sizeof c);
            c.fail_after = -1;
            a = counting_allocator(&c, -1);
            memset(&now_m, 0, sizeof now_m);
            now = 1000;
            rng = 29;
            HXREQUIRE_EQ_INT(open_db(16, 1, &a, &db), HXQ_OK);
            churn(db, &now_m, 30);
            c.calls = 0;
            c.fail_after = k;
            c.fail_once = once;
            for (i = 0; i < 20; i++) {
                char key[200];
                int kk = (int)(rnd() % NK);
                uint32_t kl = kname(kk, key);
                uint8_t v[64];
                hxq_status s;
                memset(v, 'a' + i % 26, sizeof v);
                s = hxq_put_expiring(db, key, kl, v, sizeof v, now + 5 + (uint64_t)i);
                if (s == HXQ_E_NOMEM) {
                    nomems++;
                    continue;
                }
                HXREQUIRE_EQ_INT(s, HXQ_OK);
                now_m.live[kk] = 1;
                now_m.exp[kk] = now + 5 + (uint64_t)i;
                now_m.len[kk] = sizeof v;
                memcpy(now_m.val[kk], v, sizeof v);
            }
            c.paused = 1;
            matches(db, &now_m);
            c.paused = 0;
            now += 12; /* some expire */
            {
                int done = 0, tries = 0;
                hxq_status s = hxq_compact_begin(db);
                while (s == HXQ_OK && !done) {
                    s = hxq_compact_step(db, 400, &done);
                    if (s == HXQ_E_NOMEM && ++tries < 5) {
                        nomems++;
                        s = HXQ_OK;
                    }
                }
                if (s == HXQ_E_NOMEM) {
                    nomems++;
                    hxq_compact_abort(db);
                } else {
                    HXREQUIRE_EQ_INT(s, HXQ_OK);
                }
                if (done)
                    for (i = 0; i < NK; i++)
                        if (now_m.live[i] && !visible(&now_m, i))
                            now_m.live[i] = 0;
            }
            c.paused = 1;
            matches(db, &now_m);
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            HXREQUIRE_EQ_INT(c.live, 0);
            HXREQUIRE_EQ_UINT(c.bytes, 0);
            if (c.failures == 0)
                break;
        }
        hxtests_note("%s: %ld allocation points, %d failures met", once ? "once" : "from each",
                     k, nomems);
        HXCHECK(k > 3 && nomems > 3);
    }
}

/* ---- purging (milestone 40) ---------------------------------------------------------------- */

/* What the model has as a record but not visible: what a purge may delete. */
static int purgeable(const model *m)
{
    int k, n = 0;
    for (k = 0; k < NK; k++)
        n += m->live[k] && !visible(m, k);
    return n;
}

/* After a purge step: the keys it deleted are gone from the model too
 * (the records left, read with an iterator that shows expired keys). */
static void follow_purge(hxq_db *db, model *m)
{
    hxq_iter *it = NULL;
    const void *key;
    uint32_t kl, vl;
    int there[NK], k;
    hxq_status s;
    memset(there, 0, sizeof there);
    HXREQUIRE_EQ_INT(hxq__iter_open_all(db, &it), HXQ_OK);
    while ((s = hxq_iter_next(it, &key, &kl, &vl)) == HXQ_OK) {
        k = key_index(key, kl);
        if (k >= 0)
            there[k] = 1;
    }
    HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
    hxq_iter_close(it);
    for (k = 0; k < NK; k++) {
        if (m->live[k] && !there[k]) {
            HXREQUIRE(!visible(m, k)); /* only what had expired */
            m->live[k] = 0;
        }
        HXREQUIRE(there[k] == m->live[k]);
    }
}

/* A whole pass with nothing written between steps: every expired key goes. */
static uint64_t whole_pass(hxq_db *db, model *m)
{
    uint64_t total = 0;
    int done = 0, k, passes;
    for (passes = 0; passes < 2; passes++) { /* the end of the one going, then one whole */
        done = 0;
        while (!done) {
            uint64_t n = 0;
            HXREQUIRE_EQ_INT(hxq_purge_step(db, 1 + rnd() % 2000, &n, &done), HXQ_OK);
            total += n;
        }
    }
    for (k = 0; k < NK; k++)
        if (!visible(m, k))
            m->live[k] = 0;
    return total;
}

/* Purge steps of random budgets between random writes (the clock moving
 * on); now and then a whole pass with nothing between: then hxq_count is
 * exactly the visible keys. A replica follows the feed, purges and all. */
HXTEST(purging_against_a_model, .timeout_ms = 300000)
{
    hxq_db *db = NULL, *rep = NULL;
    hxq_stats st;
    int round, passes = 0;
    uint64_t purged = 0;
    memset(&now_m, 0, sizeof now_m);
    now = 1000;
    rng = 31;
    HXREQUIRE_EQ_INT(open_db(0, 1, NULL, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(open_db(0, 1, NULL, &rep), HXQ_OK);
    for (round = 0; round < 60; round++) {
        int i, k;
        churn(db, &now_m, 10 + (int)(rnd() % 10));
        for (i = 0; i < 6; i++) { /* steps, writes between */
            uint64_t n = 0;
            int done = 0, before = purgeable(&now_m);
            uint64_t count0 = hxq_count(db);
            HXREQUIRE_EQ_INT(hxq_purge_step(db, 1 + rnd() % 800, &n, &done), HXQ_OK);
            purged += n;
            HXREQUIRE(n <= (uint64_t)before);
            HXREQUIRE_EQ_UINT(hxq_count(db), count0 - n);
            follow_purge(db, &now_m);
            HXREQUIRE_EQ_INT(purgeable(&now_m), before - (int)n);
            write_one(db, &now_m);
        }
        /* what reads see is the same whatever was purged */
        {
            int want[NK], n = sorted_visible(&now_m, NULL, want);
            hxq_iter *it = NULL;
            HXREQUIRE_EQ_INT(hxq_iter_open_range(db, NULL, 0, NULL, 0, 0, &it), HXQ_OK);
            iter_is(it, &now_m, want, n);
        }
        if (round % 4 == 3) {
            purged += whole_pass(db, &now_m);
            passes++;
            matches(db, &now_m); /* the count exact too */
            if (round % 8 == 7) /* a compaction: the next pass from the copy's start */
                HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
        }
        HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_replicate(db, rep, 0, NULL), HXQ_OK);
        HXREQUIRE_EQ_UINT(hxq_count(rep), hxq_count(db) + 1); /* (+ its position) */
        for (k = 0; k < NK; k++) {
            char name[200];
            uint32_t nl = kname(k, name);
            HXREQUIRE_EQ_INT(hxq_exists(rep, name, nl), hxq_exists(db, name, nl));
        }
    }
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    HXCHECK_EQ_UINT(st.purged, purged);
    hxtests_note("%llu keys purged, %d whole passes", (unsigned long long)purged, passes);
    HXCHECK(purged > 100 && passes == 15);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(rep), HXQ_OK);
}

/* A snapshot from before a purge keeps the key as it was: with the clock
 * set back, it is there in the snapshot and gone from the database. */
HXTEST(a_snapshot_keeps_what_a_purge_deletes)
{
    hxq_db *db = NULL;
    hxq_snap *sn = NULL;
    uint8_t v[8];
    uint32_t n = 0;
    uint64_t purged = 0;
    int done = 0;
    now = 150;
    HXREQUIRE_EQ_INT(open_db(0, 1, NULL, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put_expiring(db, "k", 1, "v", 1, 200), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "p", 1, "w", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
    now = 250;
    HXREQUIRE_EQ_INT(hxq_purge_step(db, UINT64_MAX, &purged, &done), HXQ_OK);
    HXCHECK(done && purged == 1);
    HXCHECK_EQ_UINT(hxq_count(db), 1);
    now = 150; /* back */
    HXCHECK_EQ_INT(hxq_get(db, "k", 1, v, sizeof v, &n), HXQ_NOT_FOUND); /* deleted */
    HXCHECK_EQ_INT(hxq_snap_get(sn, "k", 1, v, sizeof v, &n), HXQ_OK); /* as it was */
    HXCHECK(n == 1 && v[0] == 'v');
    HXCHECK_EQ_INT(hxq_snap_close(sn), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

static uint64_t auto_now;
static uint64_t auto_clock(void *ctx)
{
    (void)ctx;
    return auto_now;
}

/* purge_step_bytes: the writes purge as they go. */
HXTEST(automatic_purging)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_stats st;
    int i;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.clock = auto_clock;
    o.purge_step_bytes = 256;
    auto_now = 10;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    for (i = 0; i < 2000; i++) { /* keys that live 50 ticks, one tick a write */
        char k[16];
        int kl = sprintf(k, "s%d", i);
        auto_now++;
        HXREQUIRE_EQ_INT(hxq_put_expiring(db, k, (uint32_t)kl, "x", 1, auto_now + 50), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    hxtests_note("%llu purged as writes went, %llu keys left (50 live)",
                 (unsigned long long)st.purged, (unsigned long long)hxq_count(db));
    HXCHECK(st.purged > 1500 && hxq_count(db) < 400 && hxq_count(db) >= 50);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

HXTEST(purge_rules)
{
    hxq_db *db = NULL, *plain = NULL;
    hxq_iter *it = NULL;
    uint64_t n = 7;
    int done = 0;
    now = 100;
    HXREQUIRE_EQ_INT(open_db(0, 0, NULL, &plain), HXQ_OK);
    HXCHECK_EQ_INT(hxq_purge_step(plain, 100, &n, &done), HXQ_E_INVALID); /* no clock */
    HXCHECK(n == 0 && !done);
    HXCHECK_EQ_INT(hxq_close(plain), HXQ_OK);
    HXREQUIRE_EQ_INT(open_db(0, 1, NULL, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_purge_step(NULL, 100, &n, &done), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_purge_step(db, 0, &n, &done), HXQ_E_INVALID);
    HXREQUIRE_EQ_INT(hxq_put_expiring(db, "a", 1, "1", 1, 50), HXQ_OK); /* expired already */
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_purge_step(db, 100, &n, &done), HXQ_E_BUSY);
    HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
    HXCHECK_EQ_INT(hxq_purge_step(db, 100, &n, &done), HXQ_E_BUSY);
    hxq_iter_close(it);
    HXCHECK_EQ_INT(hxq_purge_step(db, 100, NULL, NULL), HXQ_OK); /* (outputs optional) */
    HXCHECK_EQ_UINT(hxq_count(db), 0);
    /* a rollback that cuts below where a purge is: it goes on from there */
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put_expiring(db, "b", 1, "1", 1, 50), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put_expiring(db, "c", 1, "1", 1, 60), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_purge_step(db, 30, &n, &done), HXQ_OK); /* part way */
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put_expiring(db, "d", 1, "1234567890", 10, 70), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put_expiring(db, "e", 1, "1234567890", 10, 70), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put_expiring(db, "f", 1, "12345678901234567890", 20, 80), HXQ_OK);
    do
        HXREQUIRE_EQ_INT(hxq_purge_step(db, 25, &n, &done), HXQ_OK);
    while (!done);
    do /* (a pass can begin past a record the last one deleted) */
        HXREQUIRE_EQ_INT(hxq_purge_step(db, 25, &n, &done), HXQ_OK);
    while (!done);
    HXCHECK_EQ_UINT(hxq_count(db), 0);
    /* a step keeps to its budget: one record at a time (a new database:
     * its first records are these) */
    {
        hxq_db *b = NULL;
        int i;
        HXREQUIRE_EQ_INT(open_db(0, 1, NULL, &b), HXQ_OK);
        for (i = 0; i < 5; i++) {
            char k[16];
            int kl = sprintf(k, "g%d", i);
            HXREQUIRE_EQ_INT(hxq_put_expiring(b, k, (uint32_t)kl, "1", 1, 90), HXQ_OK);
        }
        for (i = 0; i < 5; i++) {
            HXREQUIRE_EQ_INT(hxq_purge_step(b, 1, &n, &done), HXQ_OK);
            HXCHECK_EQ_UINT(n, 1);
            HXCHECK_EQ_UINT(hxq_count(b), (uint64_t)(4 - i));
        }
        HXCHECK_EQ_INT(hxq_close(b), HXQ_OK);
    }
    /* a walk left part way when a compaction moves the log: the next step
     * starts at the copy's start, never inside a record of it */
    {
        int i, round;
        for (round = 0; round < 20; round++) {
            for (i = 0; i < 30; i++) {
                char k[32];
                int kl = sprintf(k, "h%d-%d", round, i);
                HXREQUIRE_EQ_INT(hxq_put_expiring(db, k, (uint32_t)kl, "abc", 3,
                                                  i % 2 ? 90 : 5000),
                                 HXQ_OK);
            }
            done = 0;
            HXREQUIRE_EQ_INT(hxq_purge_step(db, 1 + rnd() % 600, &n, &done), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
            for (i = 0; i < 40; i++) { /* the copy grows past where the walk was */
                char k[32];
                int kl = sprintf(k, "j%d-%d", round, i);
                HXREQUIRE_EQ_INT(hxq_put(db, k, (uint32_t)kl, "abcdefgh", 8), HXQ_OK);
            }
            do
                HXREQUIRE_EQ_INT(hxq_purge_step(db, 1 + rnd() % 300, &n, &done), HXQ_OK);
            while (!done);
        }
    }
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

/* Every allocation failing in purge steps (a snapshot open: each delete
 * records its preimage): a failed step stops at its record and goes on;
 * nothing visible changes, and a pass ends with exactly the visible keys. */
HXTEST(purge_allocation_failures, .timeout_ms = 120000)
{
    int once;
    for (once = 0; once <= 1; once++) {
        long k;
        int nomems = 0;
        for (k = 0;; k++) {
            counting c;
            hxq_allocator a;
            hxq_db *db = NULL;
            hxq_snap *sn = NULL;
            int done = 0, tries = 0;
            memset(&c, 0, sizeof c);
            c.fail_after = -1;
            a = counting_allocator(&c, -1);
            memset(&now_m, 0, sizeof now_m);
            now = 1000;
            rng = 37;
            HXREQUIRE_EQ_INT(open_db(0, 1, &a, &db), HXQ_OK);
            churn(db, &now_m, 40);
            now += 30;
            HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
            c.calls = 0;
            c.fail_after = k;
            c.fail_once = once;
            while (!done) {
                hxq_status s = hxq_purge_step(db, 300, NULL, &done);
                if (s == HXQ_E_NOMEM) {
                    nomems++;
                    if (++tries > 4)
                        c.fail_after = -1;
                    continue;
                }
                HXREQUIRE_EQ_INT(s, HXQ_OK);
            }
            c.paused = 1;
            {
                int kk;
                for (kk = 0; kk < NK; kk++)
                    if (!visible(&now_m, kk))
                        now_m.live[kk] = 0;
            }
            matches(db, &now_m);
            HXREQUIRE_EQ_INT(hxq_snap_close(sn), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            HXREQUIRE_EQ_INT(c.live, 0);
            HXREQUIRE_EQ_UINT(c.bytes, 0);
            if (c.failures == 0)
                break;
        }
        hxtests_note("%s: %ld allocation points, %d failures met", once ? "once" : "from each",
                     k, nomems);
        HXCHECK(k >= 2 && nomems >= 2); /* (its key buffer, a snapshot's preimages) */
    }
}

HXTESTS_MAIN()
