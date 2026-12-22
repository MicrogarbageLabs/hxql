/*
 * ns: namespaces (milestone 41). Several namespaces (one with a 255-byte
 * name), the default one and, in a docs build, a document collection side
 * by side, through random writes, deletes, expiring puts, transactions
 * (some rolled back), drops, syncs, reopens and compactions: each
 * namespace against a model of its own, by every read, its count and
 * iteration (forwards, backwards, ranges, prefixes, seeks), the listing,
 * and a replica. Then names and keys at their limits, the rules, and
 * every allocation failing.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "hxq_internal.h"
#include "test_alloc.h"
#ifdef HXQ_ENABLE_DOCS
#include "hxq_doc.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NNS 3  /* namespaces */
#define NK 24  /* keys in each, and in the default one */
#define MAXV 64

static char long_name[256];
static const char *names[NNS]; /* in name order: "a", "bb", long_name ("z"...) */

static uint64_t now = 1000;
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

/* Key k: "key%02d", some with 00 or FF inside, one all FF. */
static uint32_t kname(int k, uint8_t *out)
{
    uint32_t n;
    if (k == NK - 1) {
        memset(out, 0xFF, 3);
        return 3;
    }
    n = (uint32_t)sprintf((char *)out, "key%02d", k);
    if (k % 5 == 1)
        out[n++] = 0;
    if (k % 5 == 2)
        out[n++] = 0xFF;
    return n;
}

static int key_index(const void *key, uint32_t klen)
{
    uint8_t b[16];
    int i;
    for (i = 0; i < NK; i++)
        if (kname(i, b) == klen && memcmp(b, key, klen) == 0)
            return i;
    return -1;
}

typedef struct space
{
    int live[NK];
    uint64_t exp[NK];
    uint8_t len[NK];
    uint8_t val[NK][MAXV];
} space;

typedef struct world
{
    space ns[NNS + 1]; /* [NNS]: the default namespace */
} world;

static int visible(const space *m, int k)
{
    return m->live[k] && (m->exp[k] == 0 || now < m->exp[k]);
}

static int kcmp(const uint8_t *a, uint32_t al, const uint8_t *b, uint32_t bl)
{
    int c = memcmp(a, b, al < bl ? al : bl);
    return c ? c : al < bl ? -1 : al > bl;
}

/* The visible keys in [lo, hi) (NULL: open), in key order. */
static int sorted(const space *m, const uint8_t *lo, uint32_t ll, const uint8_t *hi,
                  uint32_t hl, int *out)
{
    int n = 0, k, i;
    for (k = 0; k < NK; k++) {
        uint8_t a[16], b[16];
        uint32_t al = kname(k, a);
        if (!visible(m, k) || (lo && kcmp(a, al, lo, ll) < 0) || (hi && kcmp(a, al, hi, hl) >= 0))
            continue;
        for (i = n; i > 0; i--) {
            uint32_t bl = kname(out[i - 1], b);
            if (kcmp(b, bl, a, al) < 0)
                break;
            out[i] = out[i - 1];
        }
        out[i] = k;
        n++;
    }
    return n;
}

/* ---- writes ----------------------------------------------------------------------------- */

static void write_one(hxq_db *db, hxq_ns **h, world *w)
{
    int s_ = (int)(rnd() % (NNS + 1)), k = (int)(rnd() % NK);
    space *m = &w->ns[s_];
    uint8_t key[16];
    uint32_t kl = kname(k, key), r = rnd() % 10, j;
    if (r < 2) {
        hxq_status s = s_ < NNS ? hxq_ns_delete(h[s_], key, kl)
                                : (key[0] == 0xFF ? HXQ_NOT_FOUND : hxq_delete(db, key, kl));
        if (s_ == NNS && key[0] == 0xFF)
            return;
        HXREQUIRE_EQ_INT(s, m->live[k] ? HXQ_OK : HXQ_NOT_FOUND);
        m->live[k] = 0;
        return;
    }
    m->len[k] = (uint8_t)(rnd() % MAXV);
    for (j = 0; j < m->len[k]; j++)
        m->val[k][j] = (uint8_t)rnd();
    m->exp[k] = r < 4 ? now + 1 + rnd() % 30 : 0;
    if (s_ < NNS)
        HXREQUIRE_EQ_INT(hxq_ns_put_expiring(h[s_], key, kl, m->val[k], m->len[k], m->exp[k]),
                         HXQ_OK);
    else
        HXREQUIRE_EQ_INT(hxq_put_expiring(db, key, kl, m->val[k], m->len[k], m->exp[k]),
                         HXQ_OK);
    m->live[k] = 1;
}

static void churn(hxq_db *db, hxq_ns **h, world *w, int n)
{
    int u;
    for (u = 0; u < n; u++) {
        uint32_t r = rnd() % 14;
        if (r == 0) {
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        } else if (r == 1) {
            now += rnd() % 10;
        } else if (r < 4) {
            static world save;
            int i, nw = 1 + (int)(rnd() % 4);
            save = *w;
            HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
            for (i = 0; i < nw; i++)
                write_one(db, h, w);
            if (rnd() % 4 == 0) { /* a drop, in the transaction */
                int d = (int)(rnd() % NNS);
                HXREQUIRE_EQ_INT(hxq_ns_drop(h[d]), HXQ_OK);
                memset(w->ns[d].live, 0, sizeof w->ns[d].live);
            }
            if (rnd() % 3 == 0) {
                HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
                *w = save;
            } else {
                HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
            }
        } else if (r == 4 && rnd() % 6 == 0) { /* a drop of its own */
            int d = (int)(rnd() % NNS);
            HXREQUIRE_EQ_INT(hxq_ns_drop(h[d]), HXQ_OK);
            memset(w->ns[d].live, 0, sizeof w->ns[d].live);
        } else {
            write_one(db, h, w);
        }
    }
}

/* ---- checks ------------------------------------------------------------------------------ */

static void iter_is(hxq_iter *it, const space *m, const int *want, int n)
{
    static uint8_t v[MAXV];
    const void *key;
    uint32_t kl, vl;
    hxq_status s;
    int i = 0;
    while ((s = hxq_iter_next(it, &key, &kl, &vl)) == HXQ_OK) {
        int k = key_index(key, kl);
        HXREQUIRE(i < n);
        HXREQUIRE_EQ_INT(k, want[i]);
        HXREQUIRE_EQ_INT(hxq_iter_value(it, v, sizeof v, &vl), HXQ_OK);
        HXREQUIRE(vl == m->len[k] && memcmp(v, m->val[k], vl) == 0);
        i++;
    }
    HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
    HXREQUIRE_EQ_INT(i, n);
    hxq_iter_close(it);
}

static void ns_matches(hxq_db *db, hxq_ns *ns, const space *m)
{
    static uint8_t v[MAXV];
    int k, want[NK], n, i;
    uint64_t live = 0, count = 0;
    hxq_iter *it = NULL;
    for (k = 0; k < NK; k++) {
        uint8_t key[16];
        uint32_t kl = kname(k, key), got = 0;
        uint64_t at = 9;
        void *a = NULL;
        hxq_status s = hxq_ns_get(ns, key, kl, v, sizeof v, &got);
        live += m->live[k];
        if (!visible(m, k)) {
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
            HXREQUIRE_EQ_INT(hxq_ns_exists(ns, key, kl), HXQ_NOT_FOUND);
            HXREQUIRE_EQ_INT(hxq_ns_get_alloc(ns, key, kl, &a, &got), HXQ_NOT_FOUND);
            continue;
        }
        HXREQUIRE_EQ_INT(s, HXQ_OK);
        HXREQUIRE(got == m->len[k] && memcmp(v, m->val[k], got) == 0);
        HXREQUIRE_EQ_INT(hxq_ns_exists(ns, key, kl), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_ns_expires(ns, key, kl, &at), HXQ_OK);
        HXREQUIRE_EQ_UINT(at, m->exp[k]);
        HXREQUIRE_EQ_INT(hxq_ns_get_alloc(ns, key, kl, &a, &got), HXQ_OK);
        HXREQUIRE(got == m->len[k] && (got == 0 || memcmp(a, m->val[k], got) == 0));
        hxq_free(db, a);
    }
    HXREQUIRE_EQ_INT(hxq_ns_count(ns, &count), HXQ_OK);
    HXREQUIRE_EQ_UINT(count, live);
    HXREQUIRE_EQ_INT(hxq_ns_count(ns, &count), HXQ_OK); /* (kept) */
    HXREQUIRE_EQ_UINT(count, live);
    n = sorted(m, NULL, 0, NULL, 0, want);
    HXREQUIRE_EQ_INT(hxq_ns_iter_open_range(ns, NULL, 0, NULL, 0, 0, &it), HXQ_OK);
    iter_is(it, m, want, n);
    {
        int rev[NK];
        for (i = 0; i < n; i++)
            rev[i] = want[n - 1 - i];
        HXREQUIRE_EQ_INT(hxq_ns_iter_open_prefix(ns, NULL, 0, HXQ_ITER_REVERSE, &it), HXQ_OK);
        iter_is(it, m, rev, n);
    }
    n = sorted(m, (const uint8_t *)"key05", 5, (const uint8_t *)"key17", 5, want);
    HXREQUIRE_EQ_INT(hxq_ns_iter_open_range(ns, "key05", 5, "key17", 5, 0, &it), HXQ_OK);
    iter_is(it, m, want, n);
    n = sorted(m, (const uint8_t *)"key1", 4, (const uint8_t *)"key2", 4, want);
    HXREQUIRE_EQ_INT(hxq_ns_iter_open_prefix(ns, "key1", 4, 0, &it), HXQ_OK);
    iter_is(it, m, want, n);
    { /* all FF: up to the namespace's end */
        static const uint8_t ff[1] = { 0xFF };
        n = sorted(m, ff, 1, NULL, 0, want);
        HXREQUIRE_EQ_INT(hxq_ns_iter_open_prefix(ns, ff, 1, 0, &it), HXQ_OK);
        iter_is(it, m, want, n);
    }
    { /* a seek, forwards and back, within the namespace */
        const void *key;
        uint32_t kl, vl;
        n = sorted(m, (const uint8_t *)"key10", 5, NULL, 0, want);
        HXREQUIRE_EQ_INT(hxq_ns_iter_open_range(ns, NULL, 0, NULL, 0, 0, &it), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_iter_seek(it, "key10", 5), HXQ_OK);
        if (n) {
            HXREQUIRE_EQ_INT(hxq_iter_next(it, &key, &kl, &vl), HXQ_OK);
            HXREQUIRE_EQ_INT(key_index(key, kl), want[0]);
        } else {
            HXREQUIRE_EQ_INT(hxq_iter_next(it, &key, &kl, &vl), HXQ_NOT_FOUND);
        }
        hxq_iter_close(it);
        n = sorted(m, NULL, 0, (const uint8_t *)"key10", 6, want); /* (<= "key10": back to it) */
        HXREQUIRE_EQ_INT(hxq_ns_iter_open_range(ns, NULL, 0, NULL, 0, HXQ_ITER_REVERSE, &it),
                         HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_iter_seek(it, "key10", 5), HXQ_OK);
        if (n) {
            HXREQUIRE_EQ_INT(hxq_iter_next(it, &key, &kl, &vl), HXQ_OK);
            HXREQUIRE_EQ_INT(key_index(key, kl), want[n - 1]);
        } else {
            HXREQUIRE_EQ_INT(hxq_iter_next(it, &key, &kl, &vl), HXQ_NOT_FOUND);
        }
        hxq_iter_close(it);
    }
}

/* A namespace in a snapshot: its moment's model (expiry by the clock now). */
static void snap_ns_matches(hxq_db *db, hxq_snap *sn, hxq_ns *ns, const space *m)
{
    static uint8_t v[MAXV];
    int k, want[NK], n;
    hxq_iter *it = NULL;
    for (k = 0; k < NK; k++) {
        uint8_t key[16];
        uint32_t kl = kname(k, key), got = 0;
        void *a = NULL;
        hxq_status s = hxq_snap_ns_get(sn, ns, key, kl, v, sizeof v, &got);
        if (!visible(m, k)) {
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
            HXREQUIRE_EQ_INT(hxq_snap_ns_exists(sn, ns, key, kl), HXQ_NOT_FOUND);
            continue;
        }
        HXREQUIRE_EQ_INT(s, HXQ_OK);
        HXREQUIRE(got == m->len[k] && memcmp(v, m->val[k], got) == 0);
        HXREQUIRE_EQ_INT(hxq_snap_ns_exists(sn, ns, key, kl), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_snap_ns_get_alloc(sn, ns, key, kl, &a, &got), HXQ_OK);
        HXREQUIRE(got == m->len[k] && (got == 0 || memcmp(a, m->val[k], got) == 0));
        hxq_free(db, a);
    }
    n = sorted(m, NULL, 0, NULL, 0, want);
    HXREQUIRE_EQ_INT(hxq_snap_ns_iter_open_range(sn, ns, NULL, 0, NULL, 0, 0, &it), HXQ_OK);
    iter_is(it, m, want, n);
    n = sorted(m, (const uint8_t *)"key05", 5, (const uint8_t *)"key17", 5, want);
    {
        int rev[NK], i;
        for (i = 0; i < n; i++)
            rev[i] = want[n - 1 - i];
        HXREQUIRE_EQ_INT(hxq_snap_ns_iter_open_range(sn, ns, "key05", 5, "key17", 5,
                                                     HXQ_ITER_REVERSE, &it),
                         HXQ_OK);
        iter_is(it, m, rev, n);
    }
    n = sorted(m, (const uint8_t *)"key1", 4, (const uint8_t *)"key2", 4, want);
    HXREQUIRE_EQ_INT(hxq_snap_ns_iter_open_prefix(sn, ns, "key1", 4, 0, &it), HXQ_OK);
    iter_is(it, m, want, n);
}

/* The default namespace: plain keys (the 00 ones are not its, nor all-FF
 * here: kept out of it). */
static void default_matches(hxq_db *db, const space *m)
{
    static uint8_t v[MAXV];
    int k;
    for (k = 0; k < NK - 1; k++) {
        uint8_t key[16];
        uint32_t kl = kname(k, key), got = 0;
        hxq_status s = hxq_get(db, key, kl, v, sizeof v, &got);
        if (!visible(m, k)) {
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
            continue;
        }
        HXREQUIRE_EQ_INT(s, HXQ_OK);
        HXREQUIRE(got == m->len[k] && memcmp(v, m->val[k], got) == 0);
    }
}

static void all_match(hxq_db *db, hxq_ns **h, const world *w)
{
    char name[300];
    uint64_t count, total = 0;
    int i, listed = 0;
    for (i = 0; i < NNS; i++)
        ns_matches(db, h[i], &w->ns[i]);
    default_matches(db, &w->ns[NNS]);
    /* the listing: the namespaces with keys, in name order, and counts */
    for (i = 0; i < NNS; i++) {
        int k;
        uint64_t live = 0;
        for (k = 0; k < NK; k++)
            live += w->ns[i].live[k];
        if (!live)
            continue;
        HXREQUIRE_EQ_INT(hxq_ns_at(db, (uint32_t)listed, name, sizeof name, &count), HXQ_OK);
        HXREQUIRE_EQ_STR(name, names[i]);
        HXREQUIRE_EQ_UINT(count, live);
        total += live;
        listed++;
    }
    HXREQUIRE_EQ_INT(hxq_ns_at(db, (uint32_t)listed, name, sizeof name, &count), HXQ_NOT_FOUND);
    (void)total;
}

/* ---- the tests ------------------------------------------------------------------------------ */

static char path_buf[1024];

static hxq_db *open_file(const char *path, uint32_t flags)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_options_init(&o);
    o.flags = flags;
    o.clock = test_clock;
    o.checkpoint_bytes = 4096;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    return db;
}

static void open_handles(hxq_db *db, hxq_ns **h)
{
    int i;
    for (i = 0; i < NNS; i++)
        HXREQUIRE_EQ_INT(hxq_ns_open(db, names[i], &h[i]), HXQ_OK);
}

static void close_handles(hxq_ns **h)
{
    int i;
    for (i = 0; i < NNS; i++)
        hxq_ns_close(h[i]);
}

static void setup_names(void)
{
    memset(long_name, 'z', 255);
    long_name[255] = 0;
    names[0] = "a";
    names[1] = "bb";
    names[2] = long_name;
}

static world w;

HXTEST(namespaces_against_models, .timeout_ms = 300000)
{
    hxq_db *db, *rep = NULL;
    hxq_ns *h[NNS], *rh[NNS];
    int round, i;
#ifdef HXQ_ENABLE_DOCS
    hxq_docs *d = NULL;
#endif
    setup_names();
    snprintf(path_buf, sizeof path_buf, "%s/ns.db", hxtests_dir());
    remove(path_buf);
    memset(&w, 0, sizeof w);
    now = 1000;
    rng = 41;
    db = open_file(path_buf, HXQ_OPEN_CREATE);
    open_handles(db, h);
    {
        hxq_options o;
        hxq_options_init(&o);
        o.flags = HXQ_OPEN_RAM;
        o.clock = test_clock;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &rep), HXQ_OK);
        open_handles(rep, rh);
    }
#ifdef HXQ_ENABLE_DOCS
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK); /* documents beside them (attached
                                                          only to look: plain transactions
                                                          wait while a docs handle is) */
    HXREQUIRE_EQ_INT(hxq_doc_put_json(d, "c", "x", 1, "{\"n\":1}", 7, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
#endif
    for (round = 0; round < 60; round++) {
        static world sw;
        static hxq_snap *sn;
        if (!sn && rnd() % 3 == 0) {
            HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
            sw = w;
        }
        churn(db, h, &w, 20 + (int)(rnd() % 20));
        all_match(db, h, &w);
        if (sn) { /* a snapshot from a round or more ago: its moment still */
            for (i = 0; i < NNS; i++)
                snap_ns_matches(db, sn, h[i], &sw.ns[i]);
            if (rnd() % 2 || round % 10 == 9) {
                HXREQUIRE_EQ_INT(hxq_snap_close(sn), HXQ_OK);
                sn = NULL;
            }
        }
#ifdef HXQ_ENABLE_DOCS
        {
            uint64_t n = 0;
            HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_coll_info(d, "c", &n), HXQ_OK);
            HXREQUIRE_EQ_UINT(n, 1);
            HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
        }
#endif
        HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_replicate(db, rep, 0, NULL), HXQ_OK);
        for (i = 0; i < NNS; i++)
            ns_matches(rep, rh[i], &w.ns[i]);
        if (round % 10 == 9) { /* reopened, and compacted (the expired go) */
            close_handles(h);
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            db = open_file(path_buf, 0);
            open_handles(db, h);
            all_match(db, h, &w);
            HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
            for (i = 0; i <= NNS; i++) {
                int k;
                for (k = 0; k < NK; k++)
                    if (!visible(&w.ns[i], k))
                        w.ns[i].live[k] = 0;
            }
            all_match(db, h, &w);
        }
    }
    close_handles(h);
    close_handles(rh);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(rep), HXQ_OK);
}

HXTEST(limits)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_ns *ns = NULL;
    char name[300];
    uint8_t key[2048], v[8];
    uint32_t n = 0;
    uint64_t count = 0;
    setup_names();
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.max_key_len = 300;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    memset(name, 'q', 256);
    name[256] = 0;
    HXCHECK_EQ_INT(hxq_ns_open(db, name, &ns), HXQ_E_INVALID); /* 256 bytes */
    HXCHECK(ns == NULL);
    HXCHECK_EQ_INT(hxq_ns_open(db, "", &ns), HXQ_E_INVALID);
    name[255] = 0;
    HXREQUIRE_EQ_INT(hxq_ns_open(db, name, &ns), HXQ_OK); /* 258 of 300 for the prefix */
    memset(key, 0x00, sizeof key);
    HXCHECK_EQ_INT(hxq_ns_put(ns, key, 42, "v", 1), HXQ_OK); /* 258 + 42 = 300 */
    HXCHECK_EQ_INT(hxq_ns_put(ns, key, 43, "v", 1), HXQ_E_TOO_LARGE);
    HXCHECK_EQ_INT(hxq_ns_get(ns, key, 42, v, sizeof v, &n), HXQ_OK);
    HXCHECK_EQ_INT(hxq_ns_get(ns, key, 43, v, sizeof v, &n), HXQ_E_TOO_LARGE);
    HXCHECK_EQ_INT(hxq_ns_count(ns, &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 1);
    HXCHECK_EQ_INT(hxq_ns_at(db, 0, name, 10, &count), HXQ_E_TOO_LARGE); /* the name: 255 */
    HXCHECK_EQ_INT(hxq_ns_at(db, 0, name, 255, &count), HXQ_E_TOO_LARGE); /* (and its NUL) */
    HXCHECK_EQ_INT(hxq_ns_at(db, 0, name, 256, &count), HXQ_OK);
    HXCHECK_EQ_UINT(strlen(name), 255);
    hxq_ns_close(ns);
    o.max_key_len = 258; /* a 255-byte name and no room for a key */
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    memset(name, 'q', 255);
    name[255] = 0;
    HXCHECK_EQ_INT(hxq_ns_open(db, name, &ns), HXQ_E_TOO_LARGE);
    HXCHECK(ns == NULL);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    o.max_key_len = 260;
    o.flags = HXQ_OPEN_RAM;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    memset(name, 'q', 255);
    name[255] = 0;
    HXCHECK_EQ_INT(hxq_ns_open(db, name, &ns), HXQ_OK); /* 258 + 1 fits 260 */
    hxq_ns_close(ns);
    name[2] = 0; /* "qq": short */
    HXCHECK_EQ_INT(hxq_ns_open(db, name, &ns), HXQ_OK);
    /* namespaces are kept apart: "q" and "qq", and the default one */
    {
        hxq_ns *q = NULL;
        HXREQUIRE_EQ_INT(hxq_ns_open(db, "q", &q), HXQ_OK);
        HXCHECK_EQ_INT(hxq_ns_put(q, "k", 1, "1", 1), HXQ_OK);
        HXCHECK_EQ_INT(hxq_ns_put(ns, "k", 1, "2", 1), HXQ_OK);
        HXCHECK_EQ_INT(hxq_put(db, "k", 1, "3", 1), HXQ_OK);
        HXCHECK_EQ_INT(hxq_ns_get(q, "k", 1, v, sizeof v, &n), HXQ_OK);
        HXCHECK(v[0] == '1');
        HXCHECK_EQ_INT(hxq_ns_get(ns, "k", 1, v, sizeof v, &n), HXQ_OK);
        HXCHECK(v[0] == '2');
        HXCHECK_EQ_INT(hxq_get(db, "k", 1, v, sizeof v, &n), HXQ_OK);
        HXCHECK(v[0] == '3');
        HXCHECK_EQ_INT(hxq_ns_delete(q, "k", 1), HXQ_OK);
        HXCHECK_EQ_INT(hxq_ns_exists(ns, "k", 1), HXQ_OK);
        HXCHECK_EQ_UINT(hxq_count(db), 2); /* every key */
        hxq_ns_close(q);
    }
    { /* "q" and "q\x01": one's keys end where the other's begin */
        hxq_ns *q = NULL, *q1 = NULL;
        hxq_iter *it = NULL;
        uint64_t c1 = 0, c2 = 0;
        const void *kp;
        uint32_t kl, vl, seen = 0;
        HXREQUIRE_EQ_INT(hxq_ns_open(db, "q", &q), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_ns_open(db, "q\x01", &q1), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_ns_put(q, "a", 1, "1", 1), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_ns_put(q1, "a", 1, "2", 1), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_ns_put(q1, "b", 1, "2", 1), HXQ_OK);
        HXCHECK_EQ_INT(hxq_ns_count(q, &c1), HXQ_OK);
        HXCHECK_EQ_INT(hxq_ns_count(q1, &c2), HXQ_OK);
        HXCHECK(c1 == 1 && c2 == 2);
        HXREQUIRE_EQ_INT(hxq_ns_iter_open_range(q, NULL, 0, NULL, 0, 0, &it), HXQ_OK);
        while (hxq_iter_next(it, &kp, &kl, &vl) == HXQ_OK)
            seen++;
        hxq_iter_close(it);
        HXCHECK_EQ_UINT(seen, 1);
        hxq_ns_close(q);
        hxq_ns_close(q1);
    }
    { /* a count kept is not kept past a rollback and a write that leaves
       * the log the same length */
        hxq_ns *q = NULL;
        uint64_t c = 9;
        HXREQUIRE_EQ_INT(hxq_ns_open(db, "r", &q), HXQ_OK); /* keys: 00 'n' 'r' 00 k */
        HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_ns_put(q, "k", 1, "v", 1), HXQ_OK); /* a 5-byte key */
        HXREQUIRE_EQ_INT(hxq_ns_count(q, &c), HXQ_OK);
        HXCHECK_EQ_UINT(c, 1);
        HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK); /* the same length, another key */
        HXREQUIRE_EQ_INT(hxq_put(db, "zzzzz", 5, "v", 1), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_ns_count(q, &c), HXQ_OK);
        HXCHECK_EQ_UINT(c, 0);
        HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
        hxq_ns_close(q);
    }
    hxq_ns_close(ns);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

HXTEST(rules)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_ns *ns = NULL;
    hxq_iter *it = NULL;
    uint64_t count = 7;
    char name[8];
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_ns_open(NULL, "a", &ns), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_ns_open(db, NULL, &ns), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_ns_open(db, "a", NULL), HXQ_E_INVALID);
    HXREQUIRE_EQ_INT(hxq_ns_open(db, "a", &ns), HXQ_OK);
    HXCHECK_EQ_INT(hxq_ns_put(ns, "", 0, "v", 1), HXQ_E_INVALID); /* a key is a byte or more */
    HXCHECK_EQ_INT(hxq_ns_put(ns, NULL, 1, "v", 1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_ns_put(NULL, "k", 1, "v", 1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_ns_count(ns, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_ns_count(ns, &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 0);
    HXCHECK_EQ_INT(hxq_ns_at(db, 0, name, sizeof name, &count), HXQ_NOT_FOUND); /* none yet */
    HXCHECK_EQ_INT(hxq_ns_put(ns, "k", 1, "v", 1), HXQ_OK);
    HXCHECK_EQ_INT(hxq_ns_put_expiring(ns, "e", 1, "v", 1, 5), HXQ_E_INVALID); /* no clock */
    HXCHECK_EQ_INT(hxq_close(db), HXQ_E_BUSY); /* a handle is open */
    HXREQUIRE_EQ_INT(hxq_ns_iter_open_range(ns, NULL, 0, NULL, 0, 0, &it), HXQ_OK);
    HXCHECK_EQ_INT(hxq_ns_put(ns, "j", 1, "v", 1), HXQ_E_BUSY); /* writes wait for it */
    HXCHECK_EQ_INT(hxq_ns_drop(ns), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_iter_seek(it, "k", 1), HXQ_OK);
    hxq_iter_close(it);
    HXCHECK_EQ_INT(hxq_ns_iter_open_range(ns, NULL, 1, NULL, 0, 0, &it), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_ns_iter_open_prefix(ns, NULL, 1, 0, &it), HXQ_E_INVALID);
    /* the plain API keeps out of namespaces' keys, and iterates them whole */
    {
        static const uint8_t full[4] = { 0, 'n', 'a', 0 };
        uint8_t k[5];
        memcpy(k, full, 4);
        k[4] = 'k';
        HXCHECK_EQ_INT(hxq_put(db, k, 5, "x", 1), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_exists(db, k, 5), HXQ_OK);
    }
    HXCHECK_EQ_INT(hxq_ns_drop(ns), HXQ_OK);
    HXCHECK_EQ_INT(hxq_ns_count(ns, &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 0);
    HXCHECK_EQ_INT(hxq_ns_drop(ns), HXQ_OK); /* nothing: fine */
    { /* a snapshot of another database, with this one's handle */
        hxq_db *other = NULL;
        hxq_snap *sn = NULL;
        uint8_t v[4];
        uint32_t n = 0;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &other), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_snapshot(other, &sn), HXQ_OK);
        HXCHECK_EQ_INT(hxq_snap_ns_get(sn, ns, "k", 1, v, sizeof v, &n), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_snap_ns_exists(sn, ns, "k", 1), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_snap_ns_iter_open_range(sn, ns, NULL, 0, NULL, 0, 0, &it),
                       HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_snap_ns_iter_open_prefix(sn, ns, NULL, 0, 0, &it), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_snap_ns_get(NULL, ns, "k", 1, v, sizeof v, &n), HXQ_E_INVALID);
        HXREQUIRE_EQ_INT(hxq_snap_close(sn), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_close(other), HXQ_OK);
    }
    hxq_ns_close(ns);
    hxq_ns_close(NULL);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    /* read-only: reads only */
    snprintf(path_buf, sizeof path_buf, "%s/ro.db", hxtests_dir());
    remove(path_buf);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(path_buf, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_ns_open(db, "a", &ns), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_ns_put(ns, "k", 1, "v", 1), HXQ_OK);
    hxq_ns_close(ns);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    o.flags = HXQ_OPEN_READONLY;
    HXREQUIRE_EQ_INT(hxq_open(path_buf, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_ns_open(db, "a", &ns), HXQ_OK);
    HXCHECK_EQ_INT(hxq_ns_exists(ns, "k", 1), HXQ_OK);
    HXCHECK_EQ_INT(hxq_ns_put(ns, "j", 1, "v", 1), HXQ_E_READONLY);
    HXCHECK_EQ_INT(hxq_ns_drop(ns), HXQ_E_READONLY);
    hxq_ns_close(ns);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

/* A drop larger than its chunk (many passes), rolled back, then kept. */
HXTEST(a_big_drop)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_ns *ns = NULL, *other = NULL;
    uint64_t count = 0;
    int i;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_ns_open(db, "big", &ns), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_ns_open(db, "bigger", &other), HXQ_OK);
    for (i = 0; i < 3000; i++) {
        char k[32];
        int kl = sprintf(k, "a-rather-long-key-%06d", i);
        HXREQUIRE_EQ_INT(hxq_ns_put(ns, k, (uint32_t)kl, "v", 1), HXQ_OK);
        if (i % 10 == 0)
            HXREQUIRE_EQ_INT(hxq_ns_put(other, k, (uint32_t)kl, "w", 1), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_ns_drop(ns), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_ns_count(ns, &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 0);
    HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_ns_count(ns, &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 3000);
    HXREQUIRE_EQ_INT(hxq_ns_drop(ns), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_ns_count(ns, &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 0);
    HXREQUIRE_EQ_INT(hxq_ns_count(other, &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 300); /* ("bigger": its prefix differs) */
    HXCHECK_EQ_UINT(hxq_count(db), 300);
    hxq_ns_close(ns);
    hxq_ns_close(other);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

/* Every allocation failing, from each point and at each alone: a handle
 * opened, writes, a count, iteration, a listing and a drop. What fails
 * changes nothing; what works is the model. */
HXTEST(allocation_failures, .timeout_ms = 120000)
{
    int once;
    for (once = 0; once <= 1; once++) {
        long k;
        int nomems = 0;
        for (k = 0;; k++) {
            counting c;
            hxq_allocator a;
            hxq_options o;
            hxq_db *db = NULL;
            hxq_ns *ns = NULL, *h[NNS];
            hxq_iter *it = NULL;
            hxq_status s;
            uint64_t count = 0;
            int i, live = 0;
            char name[300];
            memset(&c, 0, sizeof c);
            c.fail_after = -1;
            a = counting_allocator(&c, -1);
            setup_names();
            hxq_options_init(&o);
            o.flags = HXQ_OPEN_RAM;
            o.alloc = &a;
            o.initial_buckets = 4;
            HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
            open_handles(db, h);
            for (i = 0; i < 20; i++) {
                char kk[16];
                sprintf(kk, "k%02d", i);
                HXREQUIRE_EQ_INT(hxq_ns_put(h[i % NNS], kk, 3, "v", 1), HXQ_OK);
            }
            for (i = 0; i < 100; i++) { /* a drop's transaction grows as it goes */
                char kk[16];
                sprintf(kk, "m%03d", i);
                HXREQUIRE_EQ_INT(hxq_ns_put(h[0], kk, 4, "v", 1), HXQ_OK);
            }
            c.calls = 0;
            c.fail_after = k;
            c.fail_once = once;
            s = hxq_ns_open(db, "fresh", &ns);
            if (s == HXQ_E_NOMEM) {
                nomems++;
                HXREQUIRE(ns == NULL);
            } else {
                HXREQUIRE_EQ_INT(s, HXQ_OK);
                for (i = 0; i < 30; i++) {
                    char kk[16];
                    sprintf(kk, "f%02d", i);
                    s = hxq_ns_put(ns, kk, 3, "x", 1);
                    if (s == HXQ_E_NOMEM)
                        nomems++;
                    else {
                        HXREQUIRE_EQ_INT(s, HXQ_OK);
                        live++;
                    }
                }
                s = hxq_ns_count(ns, &count);
                if (s == HXQ_E_NOMEM)
                    nomems++;
                else
                    HXREQUIRE(s == HXQ_OK && count == (uint64_t)live);
                s = hxq_ns_iter_open_prefix(ns, "f1", 2, 0, &it);
                if (s == HXQ_E_NOMEM)
                    nomems++;
                else {
                    const void *kp;
                    uint32_t kl, vl;
                    HXREQUIRE_EQ_INT(s, HXQ_OK);
                    while ((s = hxq_iter_next(it, &kp, &kl, &vl)) == HXQ_OK)
                        HXREQUIRE(kl == 3 && memcmp(kp, "f1", 2) == 0);
                    HXREQUIRE(s == HXQ_NOT_FOUND || s == HXQ_E_NOMEM);
                    hxq_iter_close(it);
                }
                s = hxq_ns_at(db, 2, name, sizeof name, &count); /* "bb", "fresh"...: */
                if (s == HXQ_E_NOMEM)
                    nomems++;
                else
                    HXREQUIRE_EQ_INT(s, live ? HXQ_OK : HXQ_OK);
                s = hxq_ns_drop(h[0]);
                if (s == HXQ_E_NOMEM) {
                    nomems++;
                    c.paused = 1;
                    HXREQUIRE_EQ_INT(hxq_ns_count(h[0], &count), HXQ_OK);
                    HXREQUIRE_EQ_UINT(count, 107); /* all or nothing */
                    c.paused = 0;
                } else {
                    HXREQUIRE_EQ_INT(s, HXQ_OK);
                    c.paused = 1;
                    HXREQUIRE_EQ_INT(hxq_ns_count(h[0], &count), HXQ_OK);
                    HXREQUIRE_EQ_UINT(count, 0);
                    c.paused = 0;
                }
                hxq_ns_close(ns);
            }
            c.paused = 1;
            close_handles(h);
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            HXREQUIRE_EQ_INT(c.live, 0);
            HXREQUIRE_EQ_UINT(c.bytes, 0);
            if (c.failures == 0)
                break;
        }
        hxtests_note("%s: %ld allocation points, %d failures met", once ? "once" : "from each",
                     k, nomems);
        HXCHECK(k > 5 && nomems > 5);
    }
}

HXTESTS_MAIN()
