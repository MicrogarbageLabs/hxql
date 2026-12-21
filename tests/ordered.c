/*
 * ordered: range and prefix iteration over the ordered index
 * (hxq_iter_open_range, hxq_iter_open_prefix, hxq_iter_seek), against a
 * sorted model. Keys share long prefixes (past the 16 bytes a node
 * keeps), are prefixes of each other, and hold 00 and FF bytes. Through
 * reopens, checkpoint opens, compactions, transactions, shared readers,
 * reads that fail inside the tree, and every allocation failing.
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

/* ---- the model ----------------------------------------------------------------- */

#define NK 200
#define MAXK 40

typedef struct mkey
{
    uint8_t k[MAXK];
    uint32_t kl;
    char v[24];
    int live;
} mkey;

typedef struct model
{
    mkey key[NK];
    uint32_t rng;
} model;

static uint32_t rnd(model *m)
{
    m->rng ^= m->rng << 13;
    m->rng ^= m->rng >> 17;
    m->rng ^= m->rng << 5;
    return m->rng;
}

static int kcmp(const uint8_t *a, uint32_t al, const uint8_t *b, uint32_t bl)
{
    int r = memcmp(a, b, al < bl ? al : bl);
    if (r)
        return r < 0 ? -1 : 1;
    return al < bl ? -1 : al > bl;
}

static const uint8_t alpha[] = { 0x00, 0x01, 'a', 'b', 0xFF };

static int has_key(const model *m, int n, const uint8_t *k, uint32_t kl)
{
    int i;
    for (i = 0; i < n; i++)
        if (kcmp(m->key[i].k, m->key[i].kl, k, kl) == 0)
            return 1;
    return 0;
}

/* The candidate keys, none live. */
static void model_init(model *m, uint32_t seed)
{
    static const char base[] = "abcdefghijklmnopqrstuvwxyz0123";
    int n = 0;
    memset(m, 0, sizeof *m);
    m->rng = seed ? seed : 1;
    while (n < NK) {
        uint8_t k[MAXK];
        uint32_t kl = 0, i, kind = rnd(m) % 4;
        switch (kind) {
        case 0: /* short, over 00 01 a b FF */
            kl = 1 + rnd(m) % 3;
            for (i = 0; i < kl; i++) /* (a key may not start 00: hxql's) */
                k[i] = alpha[i ? rnd(m) % 5 : 1 + rnd(m) % 4];
            break;
        case 1: /* 16 bytes alike, then a short tail */
            memcpy(k, "same-sixteen-byt", 16);
            kl = 16 + rnd(m) % 4;
            for (i = 16; i < kl; i++)
                k[i] = alpha[rnd(m) % 5];
            break;
        case 2: /* prefixes of one another, around 16 bytes */
            kl = 1 + rnd(m) % 30;
            memcpy(k, base, kl);
            break;
        default: /* 20 bytes alike, then up to 15 more */
            memcpy(k, "twenty-bytes-alike--", 20);
            kl = 20 + rnd(m) % 16;
            for (i = 20; i < kl; i++)
                k[i] = alpha[rnd(m) % 5];
            break;
        }
        if (has_key(m, n, k, kl))
            continue;
        memcpy(m->key[n].k, k, kl);
        m->key[n].kl = kl;
        n++;
    }
}

static const mkey *sort_keys;
static int by_key(const void *a, const void *b)
{
    const mkey *x = &sort_keys[*(const int *)a], *y = &sort_keys[*(const int *)b];
    return kcmp(x->k, x->kl, y->k, y->kl);
}

/* The live keys' indexes, in key order. */
static int sorted(const model *m, int *out)
{
    int i, n = 0;
    for (i = 0; i < NK; i++)
        if (m->key[i].live)
            out[n++] = i;
    sort_keys = m->key;
    qsort(out, (size_t)n, sizeof *out, by_key);
    return n;
}

static hxq_status mput(hxq_db *db, model *m, int i)
{
    hxq_status s;
    char v[24];
    sprintf(v, "v%u", (unsigned)(rnd(m) % 100000));
    s = hxq_put(db, m->key[i].k, m->key[i].kl, v, (uint32_t)strlen(v));
    if (s == HXQ_OK) {
        strcpy(m->key[i].v, v);
        m->key[i].live = 1;
    }
    return s;
}

static hxq_status mdel(hxq_db *db, model *m, int i)
{
    hxq_status s = hxq_delete(db, m->key[i].k, m->key[i].kl);
    if (s == HXQ_OK)
        m->key[i].live = 0;
    return s == HXQ_NOT_FOUND && !m->key[i].live ? HXQ_OK : s;
}

/* Some random writes. */
static void churn(hxq_db *db, model *m, int n)
{
    int j;
    for (j = 0; j < n; j++) {
        int i = (int)(rnd(m) % NK);
        if (rnd(m) % 3)
            HXREQUIRE_EQ_INT(mput(db, m, i), HXQ_OK);
        else
            HXREQUIRE_EQ_INT(mdel(db, m, i), HXQ_OK);
    }
}

/* ---- checking ranges ---------------------------------------------------------- */

/* A bound: a candidate key, cut short, made longer, or none. */
static const uint8_t *bound(model *m, uint8_t *buf, uint32_t *len)
{
    const mkey *k = &m->key[rnd(m) % NK];
    uint32_t r = rnd(m) % 5;
    if (r == 0)
        return NULL;
    memcpy(buf, k->k, k->kl);
    *len = k->kl;
    if (r == 1 && *len > 1)
        *len -= 1 + rnd(m) % (*len - 1);
    else if (r == 2)
        buf[(*len)++] = alpha[rnd(m) % 5];
    return buf;
}

/* Iterate it to the end: what it gives must be want[0..n) (indexes into
 * m), values included. */
static void expect(hxq_iter *it, const model *m, const int *want, int n)
{
    const void *k;
    uint32_t kl, vl;
    int got = 0;
    hxq_status s;
    while ((s = hxq_iter_next(it, &k, &kl, &vl)) == HXQ_OK) {
        char v[32];
        uint32_t n2 = 0;
        HXREQUIRE(got < n);
        HXREQUIRE(kcmp((const uint8_t *)k, kl, m->key[want[got]].k, m->key[want[got]].kl) == 0);
        HXREQUIRE_EQ_INT(hxq_iter_value(it, v, sizeof v, &n2), HXQ_OK);
        HXREQUIRE(n2 == strlen(m->key[want[got]].v) && memcmp(v, m->key[want[got]].v, n2) == 0);
        got++;
    }
    HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
    HXREQUIRE_EQ_INT(got, n);
    HXREQUIRE_EQ_INT(hxq_iter_next(it, NULL, NULL, NULL), HXQ_NOT_FOUND); /* stays */
}

static void reverse(int *a, int n)
{
    int i;
    for (i = 0; i < n / 2; i++) {
        int t = a[i];
        a[i] = a[n - 1 - i];
        a[n - 1 - i] = t;
    }
}

/* `rounds` random ranges, prefixes and seeks on db against m. */
static void check(hxq_db *db, model *m, int rounds)
{
    static int all[NK], want[NK];
    int n = sorted(m, all), r;
    HXREQUIRE_EQ_UINT(hxq_count(db), (uint64_t)n);
    for (r = 0; r < rounds; r++) {
        uint8_t lob[MAXK + 1], hib[MAXK + 1];
        uint32_t lol = 0, hil = 0, flags = rnd(m) % 2 ? HXQ_ITER_REVERSE : 0;
        const uint8_t *lo = bound(m, lob, &lol), *hi = bound(m, hib, &hil);
        hxq_iter *it = NULL;
        int i, w = 0, kind = (int)(rnd(m) % 3);
        if (kind == 0) { /* a range */
            for (i = 0; i < n; i++) {
                const mkey *k = &m->key[all[i]];
                if ((!lo || kcmp(k->k, k->kl, lo, lol) >= 0) &&
                    (!hi || kcmp(k->k, k->kl, hi, hil) < 0))
                    want[w++] = all[i];
            }
            if (flags)
                reverse(want, w);
            HXREQUIRE_EQ_INT(hxq_iter_open_range(db, lo, lol, hi, hil, flags, &it), HXQ_OK);
            expect(it, m, want, w);
        } else if (kind == 1) { /* a prefix */
            uint32_t pl = lo ? lol : 0;
            for (i = 0; i < n; i++) {
                const mkey *k = &m->key[all[i]];
                if (k->kl >= pl && (pl == 0 || memcmp(k->k, lo, pl) == 0))
                    want[w++] = all[i];
            }
            if (flags)
                reverse(want, w);
            HXREQUIRE_EQ_INT(hxq_iter_open_prefix(db, lo, pl, flags, &it), HXQ_OK);
            expect(it, m, want, w);
        } else { /* a range, then seeks: a few entries from each */
            int t;
            HXREQUIRE_EQ_INT(hxq_iter_open_range(db, lo, lol, hi, hil, flags, &it), HXQ_OK);
            for (t = 0; t < 3; t++) {
                uint8_t tb[MAXK + 1];
                uint32_t tl = 0, j;
                const uint8_t *tk = bound(m, tb, &tl);
                int first = -1, got;
                if (!tk) {
                    tb[0] = 'a';
                    tk = tb;
                    tl = 1;
                }
                HXREQUIRE_EQ_INT(hxq_iter_seek(it, tk, tl), HXQ_OK);
                w = 0; /* the range, in the iterator's order */
                for (i = 0; i < n; i++) {
                    const mkey *k = &m->key[all[i]];
                    if ((!lo || kcmp(k->k, k->kl, lo, lol) >= 0) &&
                        (!hi || kcmp(k->k, k->kl, hi, hil) < 0))
                        want[w++] = all[i];
                }
                if (flags)
                    reverse(want, w);
                for (i = 0; i < w && first < 0; i++) {
                    int c = kcmp(m->key[want[i]].k, m->key[want[i]].kl, tk, tl);
                    if (flags ? c <= 0 : c >= 0)
                        first = i;
                }
                for (j = 0, got = first; j < 3; j++) {
                    const void *k;
                    uint32_t kl;
                    hxq_status s = hxq_iter_next(it, &k, &kl, NULL);
                    if (got < 0 || got >= w) {
                        HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
                        break;
                    }
                    HXREQUIRE_EQ_INT(s, HXQ_OK);
                    HXREQUIRE(kcmp((const uint8_t *)k, kl, m->key[want[got]].k,
                                   m->key[want[got]].kl) == 0);
                    got++;
                }
            }
        }
        hxq_iter_close(it);
    }
}

static hxq_status open_ram(uint32_t flags, hxq_db **db)
{
    hxq_options o;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM | flags;
    o.max_key_len = 64;
    return hxq_open(NULL, &o, db);
}

static char path_buf[1100];
static const char *test_path(const char *name)
{
    snprintf(path_buf, sizeof path_buf, "%s/%s", hxtests_dir(), name);
    return path_buf;
}

static hxq_status open_file(const char *p, uint32_t flags, hxq_db **db)
{
    hxq_options o;
    hxq_options_init(&o);
    o.flags = flags;
    o.checkpoint_bytes = 2048; /* often */
    return hxq_open(p, &o, db);
}

static uint64_t ord_bytes(hxq_db *db)
{
    hxq_stats st;
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    return st.ordered_bytes;
}

/* ---- the tests ---------------------------------------------------------------- */

HXTEST(random_against_a_model, .timeout_ms = 60000)
{
    model m;
    hxq_db *db = NULL;
    int round;
    model_init(&m, 7);
    HXREQUIRE_EQ_INT(open_ram(0, &db), HXQ_OK);
    check(db, &m, 20); /* empty */
    HXCHECK(ord_bytes(db) > 0); /* built by the first */
    for (round = 0; round < 40; round++) {
        churn(db, &m, 25);
        HXREQUIRE(ord_bytes(db) > 0); /* writes keep it, never drop it */
        check(db, &m, 30);
    }
    hxq_close(db);
}

HXTEST(built_at_open_or_when_wanted)
{
    model m;
    hxq_db *db = NULL;
    hxq_iter *it = NULL;
    model_init(&m, 11);
    HXREQUIRE_EQ_INT(open_ram(0, &db), HXQ_OK);
    churn(db, &m, 100);
    HXCHECK_EQ_UINT(ord_bytes(db), 0);
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK); /* plain: not built */
    hxq_iter_close(it);
    HXCHECK_EQ_UINT(ord_bytes(db), 0);
    check(db, &m, 5);
    HXCHECK(ord_bytes(db) > 0);
    hxq_close(db);
    HXREQUIRE_EQ_INT(open_ram(HXQ_OPEN_ORDERED, &db), HXQ_OK);
    HXCHECK(ord_bytes(db) > 0);
    hxq_close(db);
}

/* Through syncs, checkpoint opens, full-check opens, compactions and
 * reopens, with the ordered index built at open or later. */
HXTEST(through_reopens_and_compactions, .timeout_ms = 60000)
{
    model m;
    hxq_db *db = NULL;
    int round;
    const char *p;
    model_init(&m, 23);
    p = test_path("ord.db");
    remove(p);
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_CREATE, &db), HXQ_OK);
    for (round = 0; round < 12; round++) {
        uint32_t flags = round % 3 == 0 ? HXQ_OPEN_ORDERED
                         : round % 3 == 1 ? HXQ_OPEN_CHECK_ALL : 0;
        churn(db, &m, 60);
        check(db, &m, 10);
        if (round % 4 == 1) {
            HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
            check(db, &m, 10); /* built again after it */
        }
        if (round % 4 == 2)
            HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        HXREQUIRE_EQ_INT(open_file(p, flags, &db), HXQ_OK);
        HXCHECK_EQ_INT(ord_bytes(db) > 0, flags == HXQ_OPEN_ORDERED);
        check(db, &m, 15);
    }
    /* with HXQ_OPEN_ORDERED, a compaction builds it again at once */
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_ORDERED, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
    HXCHECK(ord_bytes(db) > 0);
    check(db, &m, 10);
    hxq_close(db);
}

/* A transaction's writes are in its ranges; a rollback puts the order
 * back, with no memory, even for an index built inside it. */
HXTEST(transactions)
{
    model m, before;
    hxq_db *db = NULL;
    int round;
    model_init(&m, 31);
    HXREQUIRE_EQ_INT(open_ram(0, &db), HXQ_OK);
    churn(db, &m, 150);
    for (round = 0; round < 16; round++) {
        int built_inside = round % 2;
        size_t live;
        if (!built_inside)
            check(db, &m, 3);
        else { /* drop it: a compaction does */
            HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
            HXCHECK_EQ_UINT(ord_bytes(db), 0);
        }
        before = m;
        HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
        churn(db, &m, 40);
        check(db, &m, 5); /* sees its writes; maybe builds it now */
        churn(db, &m, 20);
        if (round % 4 < 3) {
            live = (size_t)ord_bytes(db);
            HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
            HXCHECK_EQ_UINT(ord_bytes(db), live); /* kept, not grown */
            m = before;
        } else {
            HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
        }
        check(db, &m, 10);
    }
    hxq_close(db);
}

/* Built inside a transaction after deletes: room for the keys the
 * rollback puts back, so it is kept. */
HXTEST(built_inside_a_transaction_keeps_room)
{
    model m, before;
    hxq_db *db = NULL;
    int i, n = 0;
    model_init(&m, 37);
    HXREQUIRE_EQ_INT(open_ram(0, &db), HXQ_OK);
    for (i = 0; i < 100; i++)
        HXREQUIRE_EQ_INT(mput(db, &m, i), HXQ_OK);
    before = m;
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    for (i = 0; i < 100 && n < 50; i++, n++) /* down to 50 keys */
        HXREQUIRE_EQ_INT(mdel(db, &m, i), HXQ_OK);
    check(db, &m, 3); /* built here */
    HXREQUIRE(ord_bytes(db) > 0);
    HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
    m = before;
    HXCHECK(ord_bytes(db) > 0); /* the 50 went back in */
    check(db, &m, 10);
    hxq_close(db);
}

/* A record damaged before the checkpoint an open loaded: an ordered
 * iterator reads it, checks its CRC, and says so. */
HXTEST(damage_is_reported)
{
    hxq_db *db = NULL;
    hxq_iter *it = NULL;
    const char *p = test_path("orddmg.db");
    FILE *f;
    int ch, i;
    hxq_status s;
    remove(p);
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_CREATE, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "m", 1, "a value to damage", 17), HXQ_OK);
    for (i = 0; i < 5; i++)
        HXREQUIRE_EQ_INT(hxq_put(db, i % 2 ? "a" : "z", 1, "x", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    f = fopen(p, "r+b");
    HXREQUIRE(f != NULL);
    fseek(f, 32 + 20 + 1 + 3, SEEK_SET); /* "m"'s value */
    ch = fgetc(f);
    fseek(f, 32 + 20 + 1 + 3, SEEK_SET);
    fputc(ch ^ 0x10, f);
    fclose(f);
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_READONLY, &db), HXQ_OK); /* from the checkpoint */
    HXREQUIRE_EQ_INT(hxq_iter_open_range(db, NULL, 0, NULL, 0, 0, &it), HXQ_OK);
    HXCHECK_EQ_INT(hxq_iter_next(it, NULL, NULL, NULL), HXQ_OK); /* "a" */
    s = hxq_iter_next(it, NULL, NULL, NULL);
    HXCHECK_EQ_INT(s, HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq_iter_next(it, NULL, NULL, NULL), HXQ_E_CORRUPT); /* stays */
    hxq_iter_close(it);
    HXREQUIRE_EQ_INT(hxq_iter_open_range(db, "n", 1, NULL, 0, 0, &it), HXQ_OK);
    HXCHECK_EQ_INT(hxq_iter_next(it, NULL, NULL, NULL), HXQ_OK); /* "z" is whole */
    hxq_iter_close(it);
    hxq_close(db);
}

/* A reader's ranges are the writer's at its last sync, through refreshes
 * and a compaction the writer made. */
HXTEST(shared_reader)
{
    model m, synced;
    hxq_db *w = NULL, *r = NULL, *r2 = NULL;
    int round;
    const char *p;
    model_init(&m, 43);
    p = test_path("ordsh.db");
    remove(p);
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_CREATE, &w), HXQ_OK);
    churn(w, &m, 80);
    HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
    synced = m;
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_SHARED, &r), HXQ_OK);
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_SHARED | HXQ_OPEN_ORDERED, &r2), HXQ_OK);
    for (round = 0; round < 10; round++) {
        check(r, &synced, 8);
        check(r2, &synced, 8);
        churn(w, &m, 40);
        check(r, &synced, 4); /* not yet */
        if (round == 4) {
#ifdef _WIN32 /* a reader has the file open: Windows will not replace it */
            HXREQUIRE_EQ_INT(hxq_compact(w), HXQ_E_BUSY);
#else
            HXREQUIRE_EQ_INT(hxq_compact(w), HXQ_OK);
#endif
        }
        HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
        synced = m;
        HXREQUIRE_EQ_INT(hxq_refresh(r), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_refresh(r2), HXQ_OK);
        HXCHECK(ord_bytes(r2) > 0); /* kept (or, after the compaction, built) */
        if (round != 4)
            HXCHECK(ord_bytes(r) > 0); /* followed the writer's records */
    }
    check(r, &synced, 8);
    check(r2, &synced, 8);
    hxq_close(r);
    hxq_close(r2);
    hxq_close(w);
}

/* ---- reads that fail ------------------------------------------------------------ */

typedef struct flaky
{
    hxq_storage in;
    long reads, fail_at; /* fail_at < 0: never */
} flaky;

static int fl_read(void *ctx, uint64_t at, void *buf, size_t n)
{
    flaky *f = (flaky *)ctx;
    if (f->fail_at >= 0 && f->reads++ == f->fail_at)
        return HXQ_E_IO;
    return f->in.read(f->in.ctx, at, buf, n);
}
static int fl_append(void *ctx, const void *b, size_t n, uint64_t *o)
{
    flaky *f = (flaky *)ctx;
    return f->in.append(f->in.ctx, b, n, o);
}
static int fl_size(void *ctx, uint64_t *s)
{
    flaky *f = (flaky *)ctx;
    return f->in.size(f->in.ctx, s);
}
static int fl_sync(void *ctx)
{
    flaky *f = (flaky *)ctx;
    return f->in.sync(f->in.ctx);
}
static int fl_truncate(void *ctx, uint64_t n)
{
    flaky *f = (flaky *)ctx;
    return f->in.truncate(f->in.ctx, n);
}
static void fl_close(void *ctx)
{
    flaky *f = (flaky *)ctx;
    f->in.close(f->in.ctx);
}

/*
 * Keys that share 20 bytes, so the tree reads keys back to order them:
 * each read in turn fails once, during the build, a put, a delete and a
 * seek. The index is dropped (or never built), writes that reached the
 * log stand, and once reads work again every range is right.
 */
HXTEST(reads_that_fail_inside_the_tree)
{
    long k;
    int build_failed = 0, dropped = 0, seek_failed = 0;
    for (k = 0; k < 3000; k++) {
        flaky f;
        hxq_storage st;
        hxq_options o;
        hxq_db *db = NULL;
        hxq_iter *it = NULL;
        model m;
        hxq_status s;
        int i, n = 0, j;
        model_init(&m, 59);
        memset(&f, 0, sizeof f);
        f.fail_at = -1;
        HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &f.in), HXQ_OK);
        st.read = fl_read;
        st.append = fl_append;
        st.size = fl_size;
        st.sync = fl_sync;
        st.truncate = fl_truncate;
        st.close = fl_close;
        st.ctx = &f;
        hxq_options_init(&o);
        o.storage = &st;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
        for (i = 0; i < NK && n < 12; i++) /* a dozen long ones */
            if (m.key[i].kl > 16) {
                HXREQUIRE_EQ_INT(mput(db, &m, i), HXQ_OK);
                n++;
            }
        f.reads = 0;
        f.fail_at = k;
        s = hxq_iter_open_range(db, NULL, 0, NULL, 0, 0, &it); /* the build */
        if (s == HXQ_OK)
            hxq_iter_close(it);
        else {
            HXCHECK_EQ_INT(s, HXQ_E_IO);
            HXCHECK_EQ_UINT(ord_bytes(db), 0);
            build_failed++;
        }
        for (i = 0, j = 0; i < NK && j < 30; i++) { /* puts and deletes */
            if (m.key[i].kl <= 16)
                continue;
            j++;
            {
                /* the key index's own lookup reads keys too: a write may
                 * fail there, before anything is written (the model keeps
                 * what was) */
                hxq_status w = i % 2 ? mdel(db, &m, i) : mput(db, &m, i);
                HXREQUIRE(w == HXQ_OK || w == HXQ_E_IO);
            }
            if (s == HXQ_OK && ord_bytes(db) == 0) { /* this write dropped it */
                dropped++;
                s = HXQ_E_IO;
            }
        }
        { /* a seek */
            s = hxq_iter_open_range(db, NULL, 0, NULL, 0, 0, &it);
            if (s == HXQ_OK) {
                s = hxq_iter_seek(it, m.key[150].k, m.key[150].kl);
                HXCHECK(s == HXQ_OK || s == HXQ_E_IO);
                if (s != HXQ_OK) {
                    HXCHECK_EQ_INT(hxq_iter_next(it, NULL, NULL, NULL), HXQ_E_IO);
                    seek_failed++;
                }
                hxq_iter_close(it);
            }
        }
        f.fail_at = -1;
        check(db, &m, 25);
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        if (f.reads <= k)
            break; /* every read of the script has failed once */
    }
    HXCHECK(k > 10 && k < 3000);
    HXCHECK(build_failed > 0);
    HXCHECK(dropped > 0);
    HXCHECK(seek_failed > 0);
}

/* ---- allocation failures ---------------------------------------------------------- */

/* The calls that may allocate, each run with allocation failing: an
 * HXQ_E_NOMEM changes nothing (the store, its stats, the log); then the
 * call is made again with the allocator paused. */
static void alloc_script(counting *c, uint32_t open_flags)
{
    hxq_allocator a = counting_allocator(c, c->fail_after);
    hxq_options o;
    hxq_db *db = NULL;
    hxq_iter *it = NULL;
    model m;
    hxq_status s;
    hxq_stats st0, st1;
    int i;
    model_init(&m, 71);
    hxq_options_init(&o);
    o.alloc = &a;
    o.flags = HXQ_OPEN_RAM | open_flags;
    o.max_key_len = 64;
    s = hxq_open(NULL, &o, &db);
    if (s == HXQ_E_NOMEM) {
        HXREQUIRE_EQ_INT(c->live, 0);
        c->paused = 1;
        s = hxq_open(NULL, &o, &db);
        c->paused = 0;
    }
    HXREQUIRE_EQ_INT(s, HXQ_OK);
#define AGAIN(call)                                                                  \
    do {                                                                             \
        HXREQUIRE_EQ_INT(hxq_get_stats(db, &st0), HXQ_OK);                           \
        s = (call);                                                                  \
        if (s == HXQ_E_NOMEM) {                                                      \
            HXREQUIRE_EQ_INT(hxq_get_stats(db, &st1), HXQ_OK);                       \
            HXREQUIRE(memcmp(&st0, &st1, sizeof st0) == 0);                          \
            c->paused = 1;                                                           \
            s = (call);                                                              \
            c->paused = 0;                                                           \
        }                                                                            \
        HXREQUIRE_EQ_INT(s, HXQ_OK);                                                 \
    } while (0)
    for (i = 0; i < 70; i++)
        AGAIN(mput(db, &m, i));
    AGAIN(hxq_iter_open_range(db, m.key[3].k, m.key[3].kl, NULL, 0, HXQ_ITER_REVERSE, &it));
    hxq_iter_close(it);
    for (i = 70; i < 140; i++) /* the pool grows */
        AGAIN(mput(db, &m, i));
    for (i = 0; i < 140; i += 3)
        AGAIN(mdel(db, &m, i));
    AGAIN(hxq_begin(db));
    for (i = 140; i < NK; i++)
        AGAIN(mput(db, &m, i));
    for (i = 1; i < 140; i += 3)
        AGAIN(mdel(db, &m, i));
    HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK); /* no memory */
    for (i = 140; i < NK; i++)
        m.key[i].live = 0;
    for (i = 1; i < 140; i += 3)
        m.key[i].live = 1;
    AGAIN(hxq_iter_open_prefix(db, "same-sixteen-byt", 16, 0, &it));
    HXREQUIRE_EQ_INT(hxq_iter_seek(it, "same-sixteen-byta", 17), HXQ_OK);
    hxq_iter_close(it);
    {
        static uint8_t big[100]; /* a prefix past the successor's buffer */
        memset(big, 'q', sizeof big);
        AGAIN(hxq_iter_open_prefix(db, big, sizeof big, 0, &it));
        HXREQUIRE_EQ_INT(hxq_iter_next(it, NULL, NULL, NULL), HXQ_NOT_FOUND);
        hxq_iter_close(it);
    }
    AGAIN(hxq_compact(db));
    AGAIN(hxq_iter_open_range(db, NULL, 0, NULL, 0, 0, &it));
    hxq_iter_close(it);
#undef AGAIN
    c->paused = 1;
    check(db, &m, 20);
    c->paused = 0;
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(c->live, 0);
    HXREQUIRE_EQ_UINT(c->bytes, 0);
}

HXTEST(every_allocation_failing, .timeout_ms = 120000)
{
    int once;
    uint32_t flags;
    for (flags = 0; flags <= HXQ_OPEN_ORDERED; flags += HXQ_OPEN_ORDERED)
        for (once = 0; once <= 1; once++) {
            long k;
            for (k = 0;; k++) {
                counting c;
                memset(&c, 0, sizeof c);
                c.fail_after = k;
                c.fail_once = once;
                alloc_script(&c, flags);
                if (c.failures == 0)
                    break;
            }
            HXCHECK(k > 20);
        }
}

/* ---- arguments and edges ------------------------------------------------------------ */

HXTEST(arguments_and_edges)
{
    hxq_db *db = NULL;
    hxq_iter *it = NULL, *plain = NULL;
    const void *k;
    uint32_t kl;
    static const uint8_t ff[3] = { 0xFF, 0xFF, 0xFF }, z[2] = { 0, 0 };
    HXREQUIRE_EQ_INT(open_ram(0, &db), HXQ_OK);
    /* empty */
    HXREQUIRE_EQ_INT(hxq_iter_open_range(db, NULL, 0, NULL, 0, HXQ_ITER_REVERSE, &it), HXQ_OK);
    HXCHECK_EQ_INT(hxq_iter_next(it, NULL, NULL, NULL), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_iter_seek(it, "a", 1), HXQ_OK);
    HXCHECK_EQ_INT(hxq_iter_next(it, NULL, NULL, NULL), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_put(db, "a", 1, "1", 1), HXQ_E_BUSY); /* as any iterator */
    hxq_iter_close(it);
    HXREQUIRE_EQ_INT(hxq_put(db, "a", 1, "1", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "\xff\xff", 2, "2", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "\xff\xff\xff\x01", 4, "3", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "b", 1, "4", 1), HXQ_OK);
    /* lo >= hi: nothing */
    HXREQUIRE_EQ_INT(hxq_iter_open_range(db, "b", 1, "a", 1, 0, &it), HXQ_OK);
    HXCHECK_EQ_INT(hxq_iter_next(it, NULL, NULL, NULL), HXQ_NOT_FOUND);
    hxq_iter_close(it);
    HXREQUIRE_EQ_INT(hxq_iter_open_range(db, "a", 1, "a", 1, HXQ_ITER_REVERSE, &it), HXQ_OK);
    HXCHECK_EQ_INT(hxq_iter_next(it, NULL, NULL, NULL), HXQ_NOT_FOUND);
    hxq_iter_close(it);
    /* an all-FF prefix has no end */
    HXREQUIRE_EQ_INT(hxq_iter_open_prefix(db, ff, 3, 0, &it), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_iter_next(it, &k, &kl, NULL), HXQ_OK);
    HXCHECK(kl == 4);
    HXCHECK_EQ_INT(hxq_iter_next(it, NULL, NULL, NULL), HXQ_NOT_FOUND);
    hxq_iter_close(it);
    HXREQUIRE_EQ_INT(hxq_iter_open_prefix(db, ff, 2, HXQ_ITER_REVERSE, &it), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_iter_next(it, &k, &kl, NULL), HXQ_OK);
    HXCHECK(kl == 4);
    HXREQUIRE_EQ_INT(hxq_iter_next(it, &k, &kl, NULL), HXQ_OK);
    HXCHECK(kl == 2);
    HXCHECK_EQ_INT(hxq_iter_next(it, NULL, NULL, NULL), HXQ_NOT_FOUND);
    hxq_iter_close(it);
    HXREQUIRE_EQ_INT(hxq_iter_open_prefix(db, z, 2, 0, &it), HXQ_OK);
    HXCHECK_EQ_INT(hxq_iter_next(it, NULL, NULL, NULL), HXQ_NOT_FOUND);
    hxq_iter_close(it);
    /* a seek back after the end, and before lo */
    HXREQUIRE_EQ_INT(hxq_iter_open_range(db, "a", 1, "c", 1, 0, &it), HXQ_OK);
    while (hxq_iter_next(it, NULL, NULL, NULL) == HXQ_OK)
        ;
    HXCHECK_EQ_INT(hxq_iter_seek(it, "", 0), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_iter_next(it, &k, &kl, NULL), HXQ_OK);
    HXCHECK(kl == 1 && memcmp(k, "a", 1) == 0);
    HXCHECK_EQ_INT(hxq_iter_seek(it, "az", 2), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_iter_next(it, &k, &kl, NULL), HXQ_OK);
    HXCHECK(kl == 1 && memcmp(k, "b", 1) == 0);
    hxq_iter_close(it);
    HXREQUIRE_EQ_INT(hxq_iter_open_range(db, "a", 1, "b", 1, HXQ_ITER_REVERSE, &it), HXQ_OK);
    HXCHECK_EQ_INT(hxq_iter_seek(it, "zz", 2), HXQ_OK); /* past hi: from its end */
    HXREQUIRE_EQ_INT(hxq_iter_next(it, &k, &kl, NULL), HXQ_OK);
    HXCHECK(kl == 1 && memcmp(k, "a", 1) == 0);
    HXCHECK_EQ_INT(hxq_iter_next(it, NULL, NULL, NULL), HXQ_NOT_FOUND);
    hxq_iter_close(it);
    /* arguments */
    HXCHECK_EQ_INT(hxq_iter_open_range(db, NULL, 0, NULL, 0, 2, &it), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_iter_open_range(db, NULL, 1, NULL, 0, 0, &it), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_iter_open_range(db, NULL, 0, NULL, 1, 0, &it), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_iter_open_range(NULL, NULL, 0, NULL, 0, 0, &it), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_iter_open_range(db, NULL, 0, NULL, 0, 0, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_iter_open_prefix(db, NULL, 1, 0, &it), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_iter_open_prefix(NULL, "a", 1, 0, &it), HXQ_E_INVALID);
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &plain), HXQ_OK);
    HXCHECK_EQ_INT(hxq_iter_seek(plain, "a", 1), HXQ_E_INVALID);
    hxq_iter_close(plain);
    HXCHECK_EQ_INT(hxq_iter_seek(NULL, "a", 1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    {
        hxq_options o;
        hxq_options_init(&o);
        o.flags = HXQ_OPEN_RAM | 0x100u;
        HXCHECK_EQ_INT(hxq_open(NULL, &o, &db), HXQ_E_INVALID);
    }
}

HXTESTS_MAIN()
