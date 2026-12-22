/*
 * compress: values stored compressed (format 5.0, compress_min), against a
 * model, through every read path: get, get_alloc, iterators plain and
 * ordered, the change feed, a replica, documents; through reopens,
 * checkpoint opens, full-check opens and compactions (whole and in steps).
 * A 4.x database opened with compression on stays 4.x and writes plainly.
 * Damage in a compressed value, limits, and every allocation failing.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "hxq_internal.h"
#include "test_alloc.h"
#ifdef HXQ_ENABLE_DOCS
#  include "hxq_doc.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NKEYS 40
#define MAXV 4000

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

static uint32_t kname(int k, char *out)
{
    return (uint32_t)sprintf(out, "key-%02u", (unsigned)k % 100u);
}

/* A value: text-like (compresses), random (does not), or short. */
static uint32_t make_value(uint8_t *v)
{
    static const char *const words[] = { "sensor ", "reading ", "of ", "the ", "valve ",
                                         "pressure ", "is ", "nominal; ", "12.5 ", "kPa\n" };
    uint32_t kind = rnd() % 4, n = 0, want;
    if (kind == 0) { /* short: never compressed */
        want = rnd() % 16;
        while (n < want)
            v[n++] = (uint8_t)('a' + rnd() % 26);
        return n;
    }
    want = 16 + rnd() % (MAXV - 16);
    if (kind == 1) { /* random */
        while (n < want)
            v[n++] = (uint8_t)rnd();
        return n;
    }
    while (n < want) { /* text */
        const char *w = words[rnd() % 10];
        while (*w && n < want)
            v[n++] = (uint8_t)*w++;
    }
    return n;
}

static void churn(hxq_db *db, model *m, int n)
{
    int u;
    for (u = 0; u < n; u++) {
        char key[16];
        int k = (int)(rnd() % NKEYS);
        uint32_t kl = kname(k, key);
        if (rnd() % 5 == 0) {
            hxq_status s = hxq_delete(db, key, kl);
            HXREQUIRE_EQ_INT(s, m->live[k] ? HXQ_OK : HXQ_NOT_FOUND);
            m->live[k] = 0;
        } else {
            m->len[k] = make_value(m->val[k]);
            HXREQUIRE_EQ_INT(hxq_put(db, key, kl, m->val[k], m->len[k]), HXQ_OK);
            m->live[k] = 1;
        }
    }
}

static int key_index(const void *key, uint32_t klen)
{
    const char *k = (const char *)key;
    if (klen != 6 || memcmp(k, "key-", 4) != 0)
        return -1;
    return (k[4] - '0') * 10 + (k[5] - '0');
}

/* Every read path gives the model's values. */
static void matches(hxq_db *db, const model *m)
{
    static uint8_t v[MAXV];
    hxq_iter *it = NULL;
    const void *key;
    uint32_t kl, vl;
    uint64_t live = 0, n, extra;
    hxq_status s;
    int k;
    for (k = 0; k < NKEYS; k++) {
        char name[16];
        uint32_t nl = kname(k, name), got = 0;
        void *a = NULL;
        s = hxq_get(db, name, nl, v, sizeof v, &got);
        if (!m->live[k]) {
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
            continue;
        }
        live++;
        HXREQUIRE_EQ_INT(s, HXQ_OK);
        HXREQUIRE(got == m->len[k] && memcmp(v, m->val[k], got) == 0);
        HXREQUIRE_EQ_INT(hxq_get_alloc(db, name, nl, &a, &got), HXQ_OK);
        HXREQUIRE(got == m->len[k] && (got == 0 || memcmp(a, m->val[k], got) == 0));
        hxq_free(db, a);
        if (m->len[k] > 0) { /* a buffer one short: the length, nothing read */
            got = 0;
            HXREQUIRE_EQ_INT(hxq_get(db, name, nl, v, m->len[k] - 1, &got), HXQ_E_TOO_LARGE);
            HXREQUIRE_EQ_UINT(got, m->len[k]);
        }
    }
    /* (a replica also holds its position, under 00 'r') */
    extra = hxq_exists(db, "\0r", 2) == HXQ_OK;
    HXREQUIRE_EQ_UINT(hxq_count(db), live + extra);
    for (n = 0; n < 2; n++) { /* a plain iterator, then an ordered one */
        uint64_t seen = 0;
        if (n == 0)
            HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
        else
            HXREQUIRE_EQ_INT(hxq_iter_open_range(db, NULL, 0, NULL, 0, 0, &it), HXQ_OK);
        while ((s = hxq_iter_next(it, &key, &kl, &vl)) == HXQ_OK) {
            if (kl == 2 && memcmp(key, "\0r", 2) == 0)
                continue;
            k = key_index(key, kl);
            HXREQUIRE(k >= 0 && m->live[k]);
            HXREQUIRE_EQ_UINT(vl, m->len[k]);
            HXREQUIRE_EQ_INT(hxq_iter_value(it, v, sizeof v, &vl), HXQ_OK);
            HXREQUIRE(vl == m->len[k] && memcmp(v, m->val[k], vl) == 0);
            seen++;
        }
        HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
        hxq_iter_close(it);
        HXREQUIRE_EQ_UINT(seen, live);
    }
}

/* The feed from the start, replayed: the model (the database synced). */
static void feed_matches(hxq_db *db, const model *m)
{
    static model got;
    hxq_feed *f = NULL;
    hxq_change c;
    hxq_status s;
    int k;
    memset(got.live, 0, sizeof got.live);
    HXREQUIRE_EQ_INT(hxq_feed_open(db, NULL, &f), HXQ_OK);
    while ((s = hxq_feed_next(f, &c)) == HXQ_OK) {
        k = key_index(c.key, c.klen);
        HXREQUIRE(k >= 0);
        got.live[k] = c.op == HXQ_CHANGE_PUT;
        if (got.live[k]) {
            uint32_t vl = 0;
            HXREQUIRE(c.vlen <= MAXV);
            HXREQUIRE_EQ_INT(hxq_feed_value(f, got.val[k], MAXV, &vl), HXQ_OK);
            HXREQUIRE_EQ_UINT(vl, c.vlen);
            got.len[k] = vl;
        }
    }
    HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
    hxq_feed_close(f);
    for (k = 0; k < NKEYS; k++) {
        HXREQUIRE_EQ_INT(got.live[k], m->live[k]);
        if (m->live[k])
            HXREQUIRE(got.len[k] == m->len[k] && memcmp(got.val[k], m->val[k], m->len[k]) == 0);
    }
}

static hxq_stats stats(hxq_db *db)
{
    hxq_stats st;
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    return st;
}

static char path_buf[1100];
static const char *test_path(const char *name)
{
    snprintf(path_buf, sizeof path_buf, "%s/%s", hxtests_dir(), name);
    return path_buf;
}

static model m_;

/* ---- the tests ---------------------------------------------------------------- */

HXTEST(against_a_model_through_every_read, .timeout_ms = 120000)
{
    model *m = &m_;
    hxq_db *db = NULL;
    hxq_options o;
    char p[1100];
    int round;
    hxq_stats st;
    memset(m, 0, sizeof *m);
    rng = 3;
    snprintf(p, sizeof p, "%s", test_path("compress.db"));
    remove(p);
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    o.compress_min = 64;
    o.checkpoint_bytes = 8192;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    HXCHECK_EQ_UINT(stats(db).format_major, 5);
    for (round = 0; round < 10; round++) {
        churn(db, m, 60);
        HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        matches(db, m);
        feed_matches(db, m);
        if (round % 3 == 1) {
            HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK); /* the records as they are */
            matches(db, m);
            HXCHECK_EQ_UINT(stats(db).format_major, 5);
        }
        if (round % 3 == 2) { /* and in steps, with writes between */
            int done = 0;
            HXREQUIRE_EQ_INT(hxq_compact_begin(db), HXQ_OK);
            while (!done) {
                churn(db, m, 2);
                HXREQUIRE_EQ_INT(hxq_compact_step(db, 3000, &done), HXQ_OK);
            }
            matches(db, m);
        }
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        o.flags = round % 2 ? HXQ_OPEN_CHECK_ALL : 0;
        HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
        matches(db, m);
    }
    churn(db, m, 100);
    st = stats(db);
    hxtests_note("this handle: %llu bytes of values compressed to %llu",
                 (unsigned long long)st.compress_in, (unsigned long long)st.compress_out);
    HXCHECK(st.compress_in > 0 && st.compress_out * 2 < st.compress_in);
    HXCHECK(st.live_bytes < st.keys * (MAXV / 2)); /* stored sizes: smaller */
    hxq_close(db);
}

/* A replica (plain, no compression) gets the values as they were put; and
 * a compressing replica of a plain primary compresses them. */
HXTEST(replicas)
{
    model *m = &m_;
    hxq_db *p = NULL, *r = NULL, *r2 = NULL;
    hxq_options o;
    memset(m, 0, sizeof *m);
    rng = 5;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.compress_min = 32;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &p), HXQ_OK);
    o.compress_min = 0;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &r), HXQ_OK);
    churn(p, m, 150);
    HXREQUIRE_EQ_INT(hxq_sync(p), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_replicate(p, r, 0, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(stats(r).format_major, 4);
    matches(r, m);
    o.compress_min = 32; /* the other way */
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &r2), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(r), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_replicate(r, r2, 0, NULL), HXQ_OK);
    matches(r2, m);
    HXCHECK(stats(r2).compress_in > 0);
    hxq_close(p);
    hxq_close(r);
    hxq_close(r2);
}

/* A 4.1 database opened with compression on stays 4.1, and its puts are
 * plain (an older hxql can still read it); a 5.0 one opened without it
 * still reads its compressed values, and writes plainly. */
HXTEST(formats_stay_what_they_are)
{
    model *m = &m_;
    hxq_db *db = NULL;
    hxq_options o;
    char p[1100];
    memset(m, 0, sizeof *m);
    rng = 7;
    snprintf(p, sizeof p, "%s", test_path("four.db"));
    remove(p);
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    churn(db, m, 30);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    o.flags = 0;
    o.compress_min = 16;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    churn(db, m, 60);
    HXCHECK_EQ_UINT(stats(db).format_major, 4);
    HXCHECK_EQ_UINT(stats(db).compress_in, 0);
    matches(db, m);
    hxq_close(db);

    snprintf(p, sizeof p, "%s", test_path("five.db"));
    remove(p);
    memset(m, 0, sizeof *m);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    churn(db, m, 60);
    HXREQUIRE(stats(db).compress_in > 0);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    o.flags = 0;
    o.compress_min = 0;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    matches(db, m);
    churn(db, m, 30);
    HXCHECK_EQ_UINT(stats(db).compress_in, 0);
    HXCHECK_EQ_UINT(stats(db).format_major, 5);
    matches(db, m);
    hxq_close(db);
    /* read-only, and a shared reader: they read it too */
    o.flags = HXQ_OPEN_READONLY;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    matches(db, m);
    hxq_close(db);
}

/* Stored compressed only when that saves a sixteenth, and only from
 * compress_min on. */
HXTEST(when_values_are_compressed)
{
    hxq_db *db = NULL;
    hxq_options o;
    static uint8_t v[1100], back[1100];
    uint32_t i, n = 0;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.compress_min = 600;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    memset(v, 'r', sizeof v);
    HXREQUIRE_EQ_INT(hxq_put(db, "short", 5, v, 599), HXQ_OK); /* under compress_min */
    HXCHECK_EQ_UINT(stats(db).compress_in, 0);
    for (i = 0; i < 1100; i++) /* noise, and a little that repeats: saves too little */
        v[i] = (uint8_t)rnd();
    memcpy(v + 1060, v, 40); /* (a sixteenth of 1100 is 68, and 4 for the length) */
    HXREQUIRE_EQ_INT(hxq_put(db, "little", 6, v, 1100), HXQ_OK);
    HXCHECK_EQ_UINT(stats(db).compress_in, 0);
    memcpy(v + 900, v, 200); /* saves more than a sixteenth: compressed */
    {
        hxq_stats b0 = stats(db), b1;
        HXREQUIRE_EQ_INT(hxq_put(db, "enough", 6, v, 1100), HXQ_OK);
        b1 = stats(db); /* a new key: the live total grows by what was stored */
        HXCHECK_EQ_UINT(b1.live_bytes - b0.live_bytes, b1.log_bytes - b0.log_bytes);
    }
    HXCHECK_EQ_UINT(stats(db).compress_in, 1100);
    HXCHECK(stats(db).compress_out <= 1100 - 1100 / 16);
    HXREQUIRE_EQ_INT(hxq_get(db, "enough", 6, back, sizeof back, &n), HXQ_OK);
    HXCHECK(n == 1100 && memcmp(back, v, n) == 0);
    /* the key index counts what is stored: after a compaction the
     * checkpoint starts where the live records end */
    HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
    HXCHECK_EQ_UINT(stats(db).checkpoint_at, stats(db).live_bytes);
    hxq_close(db);
}

/*
 * Compaction converts: with compression on, a 4.1 database becomes 5.0 and
 * its values are compressed; with it off, a 5.0 one goes back to 4.1 with
 * every value plain (a full-check open of a 4.x file refuses any record
 * flag, so it shows none is left). Whole, and in steps with writes between.
 */
static void convert(int stepped)
{
    model *m = &m_;
    hxq_db *db = NULL;
    hxq_options o;
    char p[1100];
    uint64_t plain_live, packed_live;
    memset(m, 0, sizeof *m);
    rng = stepped ? 13 : 17;
    snprintf(p, sizeof p, "%s", test_path("convert.db"));
    remove(p);
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    churn(db, m, 80);
    HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
    plain_live = stats(db).live_bytes;
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
#define COMPACT(db)                                                                      \
    do {                                                                                 \
        if (!stepped) {                                                                  \
            HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);                                   \
        } else {                                                                         \
            int done_ = 0;                                                               \
            HXREQUIRE_EQ_INT(hxq_compact_begin(db), HXQ_OK);                             \
            while (!done_) {                                                             \
                churn(db, m, 1);                                                         \
                HXREQUIRE_EQ_INT(hxq_compact_step(db, 2000, &done_), HXQ_OK);            \
            }                                                                            \
        }                                                                                \
    } while (0)
    o.flags = 0;
    o.compress_min = 32; /* up to 5.0 */
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    HXCHECK_EQ_UINT(stats(db).format_major, 4);
    COMPACT(db);
    HXCHECK_EQ_UINT(stats(db).format_major, 5);
    matches(db, m);
    packed_live = stats(db).live_bytes;
    if (!stepped) /* (the same values, compressed) */
        HXCHECK(packed_live * 3 < plain_live * 2);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    HXCHECK_EQ_UINT(stats(db).format_major, 5);
    matches(db, m);
    churn(db, m, 30); /* compressed as they come now */
    HXCHECK(stats(db).compress_in > 0);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);

    o.compress_min = 0; /* and back to 4.1 */
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    COMPACT(db);
    HXCHECK_EQ_UINT(stats(db).format_major, 4);
    matches(db, m);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    o.flags = HXQ_OPEN_READONLY | HXQ_OPEN_CHECK_ALL; /* no record flag left */
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    HXCHECK_EQ_UINT(stats(db).format_major, 4);
    matches(db, m);
    hxq_close(db);
#undef COMPACT
}

/* A converting compaction compresses what a put would: from compress_min
 * on, and only what saves a sixteenth. Values below it, and noise, are
 * left as they were: the live data does not grow. */
HXTEST(compaction_compresses_what_pays)
{
    hxq_db *db = NULL;
    hxq_options o;
    char p[1100];
    static uint8_t v[1000];
    uint64_t before, after;
    int i;
    uint32_t j;
    snprintf(p, sizeof p, "%s", test_path("pays.db"));
    remove(p);
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    memset(v, 's', 500);
    HXREQUIRE_EQ_INT(hxq_put(db, "short", 5, v, 500), HXQ_OK); /* below compress_min */
    for (i = 0; i < 5; i++) { /* noise: saves nothing */
        char k[16];
        for (j = 0; j < sizeof v; j++)
            v[j] = (uint8_t)rnd();
        sprintf(k, "n%d", i);
        HXREQUIRE_EQ_INT(hxq_put(db, k, 2, v, sizeof v), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
    before = stats(db).live_bytes;
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    o.flags = 0;
    o.compress_min = 600;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
    HXCHECK_EQ_UINT(stats(db).format_major, 5);
    after = stats(db).live_bytes;
    HXCHECK_EQ_UINT(after, before); /* nothing was worth it */
    memset(v, 'r', sizeof v);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    o.compress_min = 0; /* one that pays, written plainly, then converted */
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "pays", 4, v, sizeof v), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    o.compress_min = 600;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
    HXCHECK(stats(db).live_bytes < before + 20 + 4 + 100); /* "pays" took little */
    {
        static uint8_t back[1000];
        uint32_t n = 0;
        HXREQUIRE_EQ_INT(hxq_get(db, "pays", 4, back, sizeof back, &n), HXQ_OK);
        HXCHECK(n == sizeof v && memcmp(back, v, n) == 0);
        HXREQUIRE_EQ_INT(hxq_get(db, "short", 5, back, sizeof back, &n), HXQ_OK);
        HXCHECK_EQ_UINT(n, 500);
    }
    hxq_close(db);
}

HXTEST(compaction_converts)
{
    convert(0);
}

HXTEST(compaction_in_steps_converts)
{
    convert(1);
}

/* A compressed value's length is past a handle's max_value_len: too large
 * for it, as a plain one is, not corrupt. */
HXTEST(limits)
{
    hxq_db *db = NULL;
    hxq_options o;
    char p[1100];
    static uint8_t v[3000], back[3000];
    uint32_t n = 0;
    memset(v, 'z', sizeof v);
    snprintf(p, sizeof p, "%s", test_path("limits.db"));
    remove(p);
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    o.compress_min = 16;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "big", 3, v, sizeof v), HXQ_OK); /* stores a few bytes */
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    o.flags = 0;
    o.max_value_len = 1000;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK); /* the stored record fits */
    HXCHECK_EQ_INT(hxq_get(db, "big", 3, back, sizeof back, &n), HXQ_E_TOO_LARGE);
    {
        hxq_iter *it = NULL;
        void *a = NULL;
        HXCHECK_EQ_INT(hxq_get_alloc(db, "big", 3, &a, &n), HXQ_E_TOO_LARGE);
        HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
        HXCHECK_EQ_INT(hxq_iter_next(it, NULL, NULL, &n), HXQ_E_TOO_LARGE);
        hxq_iter_close(it);
    }
    hxq_close(db);
    o.max_value_len = 0;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(db, "big", 3, back, sizeof back, &n), HXQ_OK);
    HXCHECK(n == sizeof v && memcmp(back, v, n) == 0);
    hxq_close(db);
}

/* A byte of a compressed value damaged, before the checkpoint an open
 * reads from: a get finds it (CRC or stream), and so does a full check. */
HXTEST(damage)
{
    hxq_db *db = NULL;
    hxq_options o;
    char p[1100];
    static uint8_t v[2000], back[2000];
    uint32_t n = 0, i;
    FILE *f;
    long at;
    for (i = 0; i < sizeof v; i++)
        v[i] = (uint8_t)"abcdefgh"[i % 8];
    snprintf(p, sizeof p, "%s", test_path("dmg.db"));
    remove(p);
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    o.compress_min = 16;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "k", 1, v, sizeof v), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "z", 1, "1", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    for (at = 32 + 20 + 1 + 4; at < 32 + 20 + 1 + 12; at++) { /* in the stream */
        int c;
        f = fopen(p, "r+b");
        HXREQUIRE(f != NULL);
        fseek(f, at, SEEK_SET);
        c = fgetc(f);
        fseek(f, at, SEEK_SET);
        fputc(c ^ 0x20, f);
        fclose(f);
        o.flags = HXQ_OPEN_READONLY;
        HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
        HXCHECK_EQ_INT(hxq_get(db, "k", 1, back, sizeof back, &n), HXQ_E_CORRUPT);
        HXCHECK_EQ_INT(hxq_get(db, "z", 1, back, sizeof back, &n), HXQ_OK);
        hxq_close(db);
        o.flags = HXQ_OPEN_READONLY | HXQ_OPEN_CHECK_ALL;
        HXCHECK_EQ_INT(hxq_open(p, &o, &db), HXQ_E_CORRUPT);
        f = fopen(p, "r+b"); /* put it back */
        fseek(f, at, SEEK_SET);
        fputc(c, f);
        fclose(f);
    }
}

#ifdef HXQ_ENABLE_DOCS
/* Documents of some size, compressed: gets, scans and an indexed query
 * give them back. */
HXTEST(documents)
{
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    hxq_options o;
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id, *doc;
    uint32_t idlen;
    size_t len;
    int i, n = 0;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.compress_min = 64;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    for (i = 0; i < 50; i++) {
        char json[600], idb[16];
        int jl = sprintf(json,
                         "{\"n\": %d, \"text\": \"the valve pressure is nominal; the valve "
                         "pressure is nominal; the valve pressure is nominal; reading %d\"}",
                         i, i);
        sprintf(idb, "d%02d", i);
        HXREQUIRE_EQ_INT(hxq_doc_put_json(d, "c", idb, 3, json, (size_t)jl, NULL), HXQ_OK);
    }
    HXCHECK(stats(db).compress_in > 0);
    {
        char *j = NULL;
        size_t jl = 0;
        HXREQUIRE_EQ_INT(hxq_doc_get_json(d, "c", "d07", 3, &j, &jl), HXQ_OK);
        HXCHECK(strstr(j, "reading 7\"") != NULL);
        hxq_doc_free(d, j);
    }
    HXREQUIRE_EQ_INT(hxq_query_parse(d, "n >= 10 and n < 20 order by n", 29, &q, NULL, NULL),
                     HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_open(d, "c", q, &cur), HXQ_OK);
    while (hxq_cursor_next(cur, &id, &idlen, &doc, &len) == HXQ_OK)
        n++;
    hxq_cursor_close(cur);
    hxq_query_free(q);
    HXCHECK_EQ_INT(n, 10);
    hxq_docs_close(d);
    hxq_close(db);
}
#endif

/* Every allocation failing in turn: a put that cannot compress for memory
 * writes nothing; afterwards everything is the model, nothing leaks. */
HXTEST(every_allocation_failing, .timeout_ms = 120000)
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
            model *m = &m_;
            int i;
            memset(&c, 0, sizeof c);
            c.fail_after = -1;
            a = counting_allocator(&c, -1);
            memset(m, 0, sizeof *m);
            rng = 11;
            hxq_options_init(&o);
            o.flags = HXQ_OPEN_RAM;
            o.compress_min = 32;
            o.alloc = &a;
            c.fail_after = k;
            c.fail_once = once;
            if (hxq_open(NULL, &o, &db) != HXQ_OK) {
                nomems++;
                HXREQUIRE_EQ_INT(c.live, 0);
                continue;
            }
            for (i = 0; i < 30; i++) {
                char key[16];
                int kk = (int)(rnd() % NKEYS);
                uint32_t kl = kname(kk, key), n;
                hxq_stats before = stats(db), after;
                static uint8_t v[MAXV];
                hxq_status s;
                n = make_value(v);
                s = hxq_put(db, key, kl, v, n);
                if (s == HXQ_E_NOMEM) {
                    nomems++;
                    after = stats(db);
                    HXREQUIRE(memcmp(&before, &after, sizeof before) == 0);
                    continue;
                }
                HXREQUIRE_EQ_INT(s, HXQ_OK);
                m->live[kk] = 1;
                m->len[kk] = n;
                memcpy(m->val[kk], v, n);
            }
            { /* a compaction that rewrites (compress_min raised: values
               * stored plain are tried again), whole, then in steps */
                hxq_status cs = hxq_compact(db);
                int done = 0, tries = 0;
                if (cs == HXQ_E_NOMEM)
                    nomems++;
                else
                    HXREQUIRE_EQ_INT(cs, HXQ_OK);
                cs = hxq_compact_begin(db);
                while (cs == HXQ_OK && !done) {
                    cs = hxq_compact_step(db, 1500, &done);
                    if (cs == HXQ_E_NOMEM && ++tries < 4)
                        cs = HXQ_OK; /* the next step goes on */
                }
                if (cs == HXQ_E_NOMEM)
                    nomems++;
                else
                    HXREQUIRE_EQ_INT(cs, HXQ_OK);
                if (!done)
                    hxq_compact_abort(db); /* (none, if begin failed) */
            }
            c.paused = 1;
            matches(db, m);
            hxq_close(db);
            HXREQUIRE_EQ_INT(c.live, 0);
            HXREQUIRE_EQ_UINT(c.bytes, 0);
            if (c.failures == 0)
                break;
        }
        HXCHECK(k > 5 && nomems > 5);
    }
}

HXTESTS_MAIN()
