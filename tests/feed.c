/*
 * feed: the change feed (hxq_feed_*) against a model of the committed
 * history: units of changes (a single write, or a committed transaction),
 * of which those before the last sync are what a feed may give. Resuming
 * from every position a feed handed out gives exactly the rest. Through
 * rollbacks, checkpoints, reopens, compactions (a new epoch), shared
 * readers, bad positions, damage and every allocation failing.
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

/* ---- the model ------------------------------------------------------------------ */

#define NKEYS 30
#define MAXCH 6000

typedef struct ch
{
    int op;        /* HXQ_CHANGE_* */
    int key;       /* k<key> */
    char val[24];
    int last;      /* ends its unit */
} ch;

typedef struct model
{
    ch c[MAXCH];
    int n;          /* changes committed */
    int synced;     /* of them, before the last sync (a unit's end) */
    int live[NKEYS];
    char val[NKEYS][24];
    uint32_t rng;
} model;

static uint32_t rnd(model *m)
{
    m->rng ^= m->rng << 13;
    m->rng ^= m->rng >> 17;
    m->rng ^= m->rng << 5;
    return m->rng;
}

static uint32_t kname(int k, char *out)
{
    return (uint32_t)sprintf(out, "k%02d", k);
}

/* A change into the model's pending list (its unit not yet ended). */
static void note(model *m, int op, int k, const char *v)
{
    ch *c = &m->c[m->n++];
    HXREQUIRE(m->n < MAXCH);
    c->op = op;
    c->key = k;
    strcpy(c->val, v ? v : "");
    c->last = 0;
}

/* k<NN>: NN (a key is klen bytes, not a C string). */
static int key_index(const hxq_change *c)
{
    const char *k = (const char *)c->key;
    if (c->klen != 3 || k[0] != 'k' || k[1] < '0' || k[1] > '9' || k[2] < '0' || k[2] > '9')
        return -1;
    return (k[1] - '0') * 10 + (k[2] - '0');
}

static void put1(hxq_db *db, model *m, int k)
{
    char key[8], v[24];
    uint32_t kl = kname(k, key);
    sprintf(v, "v%u", (unsigned)(rnd(m) % 100000));
    HXREQUIRE_EQ_INT(hxq_put(db, key, kl, v, (uint32_t)strlen(v)), HXQ_OK);
    note(m, HXQ_CHANGE_PUT, k, v);
    m->live[k] = 1;
    strcpy(m->val[k], v);
}

/* A delete of a live key (of an absent one, nothing is written). */
static void del1(hxq_db *db, model *m, int k)
{
    char key[8];
    uint32_t kl = kname(k, key);
    hxq_status s = hxq_delete(db, key, kl);
    if (!m->live[k]) {
        HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
        return;
    }
    HXREQUIRE_EQ_INT(s, HXQ_OK);
    note(m, HXQ_CHANGE_DELETE, k, NULL);
    m->live[k] = 0;
}

static void sync_db(hxq_db *db, model *m)
{
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    m->synced = m->n;
}

/* Random writes: single ones, and transactions committed or rolled back
 * (which leave nothing); syncs now and then. */
static void churn(hxq_db *db, model *m, int units)
{
    int u;
    for (u = 0; u < units; u++) {
        int r = (int)(rnd(m) % 10);
        if (r < 6) { /* one write: a unit of one */
            int k = (int)(rnd(m) % NKEYS), before = m->n;
            if (rnd(m) % 3)
                put1(db, m, k);
            else
                del1(db, m, k);
            if (m->n > before)
                m->c[m->n - 1].last = 1;
        } else { /* a transaction */
            model save = *m;
            int i, w = 1 + (int)(rnd(m) % 6), commit = rnd(m) % 4 != 0;
            HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
            for (i = 0; i < w; i++) {
                int k = (int)(rnd(m) % NKEYS);
                if (rnd(m) % 3)
                    put1(db, m, k);
                else
                    del1(db, m, k);
            }
            if (commit) {
                HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
                if (m->n > save.n)
                    m->c[m->n - 1].last = 1;
            } else {
                HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
                save.rng = m->rng;
                *m = save;
            }
        }
        if (rnd(m) % 5 == 0)
            sync_db(db, m);
    }
}

/* ---- reading a feed ------------------------------------------------------------- */

/* Read f to HXQ_NOT_FOUND: it must give the model's changes [from, to),
 * unit ends included. *pos_at[i] gets the position after each unit that
 * ends at change i - 1 (for resuming), when pos_at is given. */
static void expect(hxq_feed *f, const model *m, int from, int to, hxq_pos *pos_at)
{
    hxq_change c;
    hxq_status s;
    int i = from;
    while ((s = hxq_feed_next(f, &c)) == HXQ_OK) {
        char key[8], v[32];
        uint32_t kl, vl = 0;
        const ch *w;
        HXREQUIRE(i < to);
        w = &m->c[i];
        kl = kname(w->key, key);
        HXREQUIRE_EQ_INT(c.op, w->op);
        HXREQUIRE(c.klen == kl && memcmp(c.key, key, kl) == 0);
        HXREQUIRE_EQ_INT(c.last, w->last);
        if (c.op == HXQ_CHANGE_PUT) {
            HXREQUIRE_EQ_INT(hxq_feed_value(f, v, sizeof v, &vl), HXQ_OK);
            HXREQUIRE(vl == strlen(w->val) && memcmp(v, w->val, vl) == 0);
        } else {
            HXREQUIRE_EQ_UINT(c.vlen, 0);
        }
        i++;
        if (c.last && pos_at)
            HXREQUIRE_EQ_INT(hxq_feed_pos(f, &pos_at[i]), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
    HXREQUIRE_EQ_INT(i, to);
    HXREQUIRE_EQ_INT(hxq_feed_next(f, &c), HXQ_NOT_FOUND); /* until more is synced */
}

/* A whole feed from the start, then one from each position it handed out. */
static void check_all(hxq_db *db, const model *m)
{
    static hxq_pos at[MAXCH + 1];
    static char have[MAXCH + 1];
    hxq_feed *f = NULL;
    int i;
    memset(have, 0, sizeof have);
    HXREQUIRE_EQ_INT(hxq_feed_open(db, NULL, &f), HXQ_OK);
    expect(f, m, 0, m->synced, at);
    hxq_feed_close(f);
    for (i = 1; i <= m->synced; i++)
        if (m->c[i - 1].last)
            have[i] = 1;
    for (i = 1; i <= m->synced; i += 1 + i / 8) {
        if (!have[i])
            continue;
        HXREQUIRE_EQ_INT(hxq_feed_open(db, &at[i], &f), HXQ_OK);
        expect(f, m, i, m->synced, NULL);
        hxq_feed_close(f);
    }
}

static hxq_status open_ram(uint32_t flags, hxq_db **db)
{
    hxq_options o;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.flags = HXQ_OPEN_RAM | flags;
    o.checkpoint_bytes = 1024; /* checkpoints in the log, which the feed skips */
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
    o.crypto = test_key;
    o.flags = flags;
    o.checkpoint_bytes = 1024;
    return hxq_open(p, &o, db);
}

static uint64_t epoch_of(hxq_db *db)
{
    hxq_stats st;
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    return st.epoch;
}

/* ---- the tests ---------------------------------------------------------------- */

static model m_; /* big: not on the stack */

static void history_against_a_model_body(void)
{
    model *m = &m_;
    hxq_db *db = NULL;
    hxq_feed *live = NULL;
    int round, seen = 0;
    memset(m, 0, sizeof *m);
    m->rng = 17;
    HXREQUIRE_EQ_INT(open_ram(0, &db), HXQ_OK);
    check_all(db, m); /* empty */
    HXREQUIRE_EQ_INT(hxq_feed_open(db, NULL, &live), HXQ_OK); /* follows along */
    for (round = 0; round < 30; round++) {
        churn(db, m, 25);
        check_all(db, m);
        expect(live, m, seen, m->synced, NULL); /* writes went on while it was open */
        seen = m->synced;
    }
    {
        hxq_pos p;
        HXREQUIRE_EQ_INT(hxq_feed_pos(live, &p), HXQ_OK);
        HXCHECK_EQ_UINT(p.epoch, 0);
    }
    HXCHECK_EQ_INT(hxq_close(db), HXQ_E_BUSY); /* a feed is open */
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_E_BUSY);
    hxq_feed_close(live);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

HXTEST(history_against_a_model, .timeout_ms = 120000)
{
    test_key = NULL;
    history_against_a_model_body();
}

HXTEST(history_against_a_model_encrypted, .timeout_ms = 120000)
{
    tk_run(history_against_a_model_body);
}

/* With HXQ_OPEN_SYNC_WRITES every write is synced: the feed has them all. */
static void sync_writes_body(void)
{
    model *m = &m_;
    hxq_db *db = NULL;
    int i;
    memset(m, 0, sizeof *m);
    m->rng = 29;
    HXREQUIRE_EQ_INT(open_ram(HXQ_OPEN_SYNC_WRITES, &db), HXQ_OK);
    for (i = 0; i < 40; i++) {
        churn(db, m, 1);
        m->synced = m->n;
        check_all(db, m);
    }
    hxq_close(db);
}

HXTEST(sync_writes)
{
    test_key = NULL;
    sync_writes_body();
}

HXTEST(sync_writes_encrypted)
{
    tk_run(sync_writes_body);
}

/* Positions hold across reopens (the same epoch); a compaction starts a
 * new epoch: old positions are stale, and the new epoch's feed gives each
 * live key once. */
static void reopens_and_compactions_body(void)
{
    model *m = &m_;
    hxq_db *db = NULL;
    hxq_feed *f = NULL;
    hxq_pos p, old;
    const char *path = test_path("feed.db");
    int round, i;
    uint64_t epoch = 0;
    remove(path);
    memset(m, 0, sizeof *m);
    m->rng = 41;
    HXREQUIRE_EQ_INT(open_file(path, HXQ_OPEN_CREATE, &db), HXQ_OK);
    HXCHECK_EQ_UINT(epoch_of(db), 0);
    for (round = 0; round < 6; round++) {
        churn(db, m, 40);
        sync_db(db, m);
        HXREQUIRE_EQ_INT(hxq_feed_open(db, NULL, &f), HXQ_OK);
        expect(f, m, 0, m->synced, NULL);
        HXREQUIRE_EQ_INT(hxq_feed_pos(f, &old), HXQ_OK);
        hxq_feed_close(f);
        churn(db, m, 10); /* some not synced at the close: the close syncs */
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        m->synced = m->n;
        HXREQUIRE_EQ_INT(open_file(path, round % 2 ? HXQ_OPEN_READONLY : 0, &db), HXQ_OK);
        HXCHECK_EQ_UINT(epoch_of(db), epoch);
        check_all(db, m);
        HXREQUIRE_EQ_INT(hxq_feed_open(db, &old, &f), HXQ_OK); /* across the reopen */
        hxq_feed_close(f);
        if (round % 2) {
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            HXREQUIRE_EQ_INT(open_file(path, 0, &db), HXQ_OK);
            continue;
        }
        /* a compaction: a new epoch */
        HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
        HXCHECK_EQ_UINT(epoch_of(db), ++epoch);
        HXCHECK_EQ_INT(hxq_feed_open(db, &old, &f), HXQ_E_STALE);
        HXCHECK(f == NULL);
        { /* the new epoch from its start: each live key once, as a put */
            hxq_change c;
            int seen[NKEYS], n = 0, live = 0;
            hxq_status s;
            hxq_stats st;
            memset(seen, 0, sizeof seen);
            HXREQUIRE_EQ_INT(hxq_feed_open(db, NULL, &f), HXQ_OK);
            while ((s = hxq_feed_next(f, &c)) == HXQ_OK) {
                char v[32];
                uint32_t vl = 0;
                int k = key_index(&c);
                HXREQUIRE_EQ_INT(c.op, HXQ_CHANGE_PUT);
                HXREQUIRE(c.last);
                HXREQUIRE(k >= 0 && k < NKEYS && m->live[k] && !seen[k]);
                HXREQUIRE_EQ_INT(hxq_feed_value(f, v, sizeof v, &vl), HXQ_OK);
                HXREQUIRE(vl == strlen(m->val[k]) && memcmp(v, m->val[k], vl) == 0);
                seen[k] = 1;
                n++;
            }
            HXCHECK_EQ_INT(s, HXQ_NOT_FOUND); /* the end, not past it */
            for (i = 0; i < NKEYS; i++)
                live += m->live[i];
            HXCHECK_EQ_INT(n, live);
            HXREQUIRE_EQ_INT(hxq_feed_pos(f, &p), HXQ_OK);
            HXCHECK_EQ_UINT(p.epoch, epoch);
            HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
            HXCHECK_EQ_UINT(p.off, st.log_bytes); /* past the copy's checkpoint and marker */
            hxq_feed_close(f);
        }
        /* the model's history starts again: what the new epoch holds */
        m->n = 0;
        for (i = 0; i < NKEYS; i++)
            if (m->live[i])
                m->live[i] = 0; /* replaced below by the feed's order */
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        HXREQUIRE_EQ_INT(open_file(path, 0, &db), HXQ_OK);
        HXCHECK_EQ_UINT(epoch_of(db), epoch); /* kept in the file */
        { /* rebuild the model from the feed itself: its order is the log's */
            hxq_change c;
            HXREQUIRE_EQ_INT(hxq_feed_open(db, NULL, &f), HXQ_OK);
            while (hxq_feed_next(f, &c) == HXQ_OK) {
                char v[32];
                uint32_t vl = 0;
                int k = key_index(&c);
                HXREQUIRE_EQ_INT(hxq_feed_value(f, v, sizeof v - 1, &vl), HXQ_OK);
                v[vl] = 0;
                note(m, HXQ_CHANGE_PUT, k, v);
                m->c[m->n - 1].last = 1;
                m->live[k] = 1;
                strcpy(m->val[k], v);
            }
            hxq_feed_close(f);
            m->synced = m->n;
        }
        check_all(db, m);
    }
    hxq_close(db);
}

HXTEST(reopens_and_compactions, .timeout_ms = 120000)
{
    test_key = NULL;
    reopens_and_compactions_body();
}

HXTEST(reopens_and_compactions_encrypted, .timeout_ms = 120000)
{
    tk_run(reopens_and_compactions_body);
}

/* A shared reader's feed: the writer's history up to its last sync,
 * following each refresh; a refresh onto a file the writer compacted waits
 * for the feed to close. */
static void shared_reader_body(void)
{
    model *m = &m_;
    hxq_db *w = NULL, *r = NULL;
    hxq_feed *f = NULL;
    const char *path = test_path("feedsh.db");
    int round, seen = 0;
    remove(path);
    memset(m, 0, sizeof *m);
    m->rng = 53;
    HXREQUIRE_EQ_INT(open_file(path, HXQ_OPEN_CREATE, &w), HXQ_OK);
    churn(w, m, 20);
    sync_db(w, m);
    HXREQUIRE_EQ_INT(open_file(path, HXQ_OPEN_SHARED, &r), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_feed_open(r, NULL, &f), HXQ_OK);
    for (round = 0; round < 8; round++) {
        int synced_before = m->synced;
        expect(f, m, seen, m->synced, NULL);
        seen = m->synced;
        churn(w, m, 15);
        sync_db(w, m);
        expect(f, m, seen, synced_before, NULL); /* nothing new until the refresh */
        HXREQUIRE_EQ_INT(hxq_refresh(r), HXQ_OK);
    }
    expect(f, m, seen, m->synced, NULL);
#ifndef _WIN32 /* (Windows: a compaction waits for the reader to close the file) */
    HXREQUIRE_EQ_INT(hxq_compact(w), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(r), HXQ_E_BUSY); /* the feed's positions are the old file's */
    hxq_feed_close(f);
    HXCHECK_EQ_INT(hxq_refresh(r), HXQ_OK);
    HXCHECK_EQ_UINT(epoch_of(r), 1);
#else
    hxq_feed_close(f);
#endif
    hxq_close(r);
    hxq_close(w);
}

HXTEST(shared_reader)
{
    test_key = NULL;
    shared_reader_body();
}

HXTEST(shared_reader_encrypted)
{
    tk_run(shared_reader_body);
}

HXTEST(positions_that_are_not)
{
    model *m = &m_;
    hxq_db *db = NULL, *other = NULL;
    hxq_feed *f = NULL;
    hxq_pos p, good;
    hxq_stats st;
    hxq_change c;
    uint64_t off;
    memset(m, 0, sizeof *m);
    m->rng = 61;
    HXREQUIRE_EQ_INT(open_ram(0, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "a", 1, "1", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "b", 1, "2", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "c", 1, "3", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_feed_open(db, NULL, &f), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_feed_next(f, &c), HXQ_OK); /* a */
    HXREQUIRE_EQ_INT(hxq_feed_pos(f, &good), HXQ_OK);
    HXCHECK_EQ_UINT(good.off, 32 + 22); /* after "a"'s record */
    HXREQUIRE_EQ_INT(hxq_feed_next(f, &c), HXQ_OK); /* b: not the end of its unit */
    HXCHECK(!c.last);
    HXREQUIRE_EQ_INT(hxq_feed_pos(f, &p), HXQ_OK);
    HXCHECK_EQ_UINT(p.off, good.off); /* still before the transaction */
    HXCHECK_EQ_INT(hxq_feed_value(NULL, NULL, 0, NULL), HXQ_E_INVALID);
    {
        uint32_t vl = 0;
        char v[1];
        HXCHECK_EQ_INT(hxq_feed_value(f, v, 0, &vl), HXQ_E_TOO_LARGE);
        HXCHECK_EQ_UINT(vl, 1);
    }
    hxq_feed_close(f);
    p = good;
    p.epoch = 1;
    HXCHECK_EQ_INT(hxq_feed_open(db, &p, &f), HXQ_E_STALE);
    p = good;
    for (off = 0; off < 32; off += 7) {
        p.off = off;
        HXCHECK_EQ_INT(hxq_feed_open(db, &p, &f), HXQ_E_INVALID);
    }
    p.off = good.off + 1; /* inside a record */
    HXCHECK_EQ_INT(hxq_feed_open(db, &p, &f), HXQ_E_INVALID);
    p.off = good.off + 22 + 22; /* the COMMIT */
    HXCHECK_EQ_INT(hxq_feed_open(db, &p, &f), HXQ_E_INVALID);
    p.off = st.log_bytes + 1; /* past what is synced */
    HXCHECK_EQ_INT(hxq_feed_open(db, &p, &f), HXQ_E_INVALID);
    { /* a whole feed ends past the last marker: the log's end */
        hxq_pos end;
        HXREQUIRE_EQ_INT(hxq_feed_open(db, NULL, &f), HXQ_OK);
        while (hxq_feed_next(f, &c) == HXQ_OK)
            ;
        HXREQUIRE_EQ_INT(hxq_feed_pos(f, &end), HXQ_OK);
        HXCHECK_EQ_UINT(end.off, st.log_bytes);
        hxq_feed_close(f);
    }
    p.off = st.log_bytes; /* the very end: fine, and nothing to give */
    HXREQUIRE_EQ_INT(hxq_feed_open(db, &p, &f), HXQ_OK);
    HXCHECK_EQ_INT(hxq_feed_next(f, &c), HXQ_NOT_FOUND);
    hxq_feed_close(f);
    /* a position from another database: its offset lands mid-record here */
    HXREQUIRE_EQ_INT(open_ram(0, &other), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(other, "a long key, so offsets differ", 29, "1", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(other), HXQ_OK);
    p.epoch = 0;
    p.off = 32 + 20 + 29 + 1;
    HXCHECK_EQ_INT(hxq_feed_open(db, &p, &f), HXQ_E_INVALID);
    hxq_close(other);
    /* arguments */
    HXCHECK_EQ_INT(hxq_feed_open(NULL, NULL, &f), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_feed_open(db, NULL, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_feed_next(NULL, &c), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_feed_pos(NULL, &p), HXQ_E_INVALID);
    hxq_feed_close(NULL);
    hxq_close(db);
}

/* Format 1 has no markers: nothing says what is synced. */
HXTEST(format_1_has_no_feed)
{
    hxq_storage st;
    hxq_options o;
    hxq_db *db = NULL;
    hxq_feed *f = NULL;
    uint8_t hdr[HXQ_HEADER_SIZE];
    uint64_t at;
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &st), HXQ_OK);
    hxq__header_encode(hdr, 1);
    HXREQUIRE_EQ_INT(st.append(st.ctx, hdr, sizeof hdr, &at), 0);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_feed_open(db, NULL, &f), HXQ_E_FORMAT);
    /* compacted, it is 4.1, epoch 1, and has a feed */
    {
        hxq_storage dst;
        HXREQUIRE_EQ_INT(hxq_put(db, "a", 1, "1", 1), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &dst), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_compact_to(db, &dst), HXQ_OK);
        HXCHECK_EQ_UINT(epoch_of(db), 1);
        HXREQUIRE_EQ_INT(hxq_feed_open(db, NULL, &f), HXQ_OK);
        hxq_feed_close(f);
    }
    hxq_close(db);
}

/* Damage to a synced record: the feed says so, and keeps saying so. */
static void damage_is_reported_body(void)
{
    hxq_db *db = NULL;
    hxq_feed *f = NULL;
    hxq_change c;
    const char *path = test_path("feeddmg.db");
    FILE *fp;
    int ch_;
    remove(path);
    HXREQUIRE_EQ_INT(open_file(path, HXQ_OPEN_CREATE, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "a", 1, "1", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "b", 1, "a value to damage", 17), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK); /* so an open does not read it */
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    fp = fopen(path, "r+b");
    HXREQUIRE(fp != NULL);
    fseek(fp, (long)(tk_first() + 22 + TK_SEAL + 20 + 1 + 4), SEEK_SET);
    ch_ = fgetc(fp);
    fseek(fp, (long)(tk_first() + 22 + TK_SEAL + 20 + 1 + 4), SEEK_SET);
    fputc(ch_ ^ 0x40, fp);
    fclose(fp);
    HXREQUIRE_EQ_INT(open_file(path, HXQ_OPEN_READONLY, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_feed_open(db, NULL, &f), HXQ_OK);
    HXCHECK_EQ_INT(hxq_feed_next(f, &c), HXQ_OK);
    HXCHECK_EQ_INT(hxq_feed_next(f, &c), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq_feed_next(f, &c), HXQ_E_CORRUPT); /* stays */
    hxq_feed_close(f);
    hxq_close(db);
}

HXTEST(damage_is_reported)
{
    test_key = NULL;
    damage_is_reported_body();
}

HXTEST(damage_is_reported_encrypted)
{
    tk_run(damage_is_reported_body);
}

/* A storage over a buffer the test can change under the database. */
typedef struct mem_st
{
    uint8_t buf[4096];
    uint64_t n;
} mem_st;
static int ms_read(void *ctx, uint64_t at, void *b, size_t n)
{
    mem_st *m = (mem_st *)ctx;
    if (at > m->n || n > m->n - at)
        return HXQ_E_IO;
    memcpy(b, m->buf + at, n);
    return 0;
}
static int ms_append(void *ctx, const void *b, size_t n, uint64_t *off)
{
    mem_st *m = (mem_st *)ctx;
    if (n > sizeof m->buf - m->n)
        return HXQ_E_IO;
    *off = m->n;
    memcpy(m->buf + m->n, b, n);
    m->n += n;
    return 0;
}
static int ms_size(void *ctx, uint64_t *s)
{
    *s = ((mem_st *)ctx)->n;
    return 0;
}
static int ms_sync(void *ctx)
{
    (void)ctx;
    return 0;
}
static int ms_truncate(void *ctx, uint64_t n)
{
    ((mem_st *)ctx)->n = n;
    return 0;
}
static void ms_close(void *ctx)
{
    (void)ctx;
}

/* A value's bytes changed after hxq_feed_next checked them: hxq_feed_value
 * checks again, and says so. */
static void values_are_checked_again_body(void)
{
    static mem_st m;
    hxq_storage st;
    hxq_options o;
    hxq_db *db = NULL;
    hxq_feed *f = NULL;
    hxq_change c;
    char v[32];
    uint32_t vl = 0;
    memset(&m, 0, sizeof m);
    st.read = ms_read;
    st.append = ms_append;
    st.size = ms_size;
    st.sync = ms_sync;
    st.truncate = ms_truncate;
    st.close = ms_close;
    st.ctx = &m;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "a", 1, "a value", 7), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_feed_open(db, NULL, &f), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_feed_next(f, &c), HXQ_OK);
    HXCHECK_EQ_INT(hxq_feed_value(f, v, sizeof v, &vl), HXQ_OK);
    m.buf[tk_first() + 20 + 1 + 2] ^= 1; /* the value, now */
    HXCHECK_EQ_INT(hxq_feed_value(f, v, sizeof v, &vl), HXQ_E_CORRUPT);
    m.buf[tk_first() + 20 + 1 + 2] ^= 1;
    hxq_feed_close(f);
    hxq_close(db);
}

HXTEST(values_are_checked_again)
{
    test_key = NULL;
    values_are_checked_again_body();
}

HXTEST(values_are_checked_again_encrypted)
{
    tk_run(values_are_checked_again_body);
}

/* Opening a feed allocates once: a failure changes nothing and leaks
 * nothing. */
static void allocation_failures_body(void)
{
    long k;
    for (k = 0;; k++) {
        counting c;
        hxq_allocator a;
        hxq_options o;
        hxq_db *db = NULL;
        hxq_feed *f = NULL;
        hxq_change ch_;
        hxq_status s;
        memset(&c, 0, sizeof c);
        c.fail_after = -1;
        a = counting_allocator(&c, -1);
        hxq_options_init(&o);
        o.crypto = test_key;
        o.alloc = &a;
        o.flags = HXQ_OPEN_RAM;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_put(db, "a", 1, "1", 1), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        c.calls = 0;
        c.fail_after = k;
        s = hxq_feed_open(db, NULL, &f);
        c.fail_after = -1;
        if (s == HXQ_OK) {
            HXCHECK_EQ_INT(hxq_feed_next(f, &ch_), HXQ_OK);
            hxq_feed_close(f);
        } else {
            HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
            HXCHECK(f == NULL);
            HXCHECK_EQ_INT(hxq_compact(db), HXQ_OK); /* no feed was left open */
        }
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        HXREQUIRE_EQ_INT(c.live, 0);
        if (c.failures == 0)
            break;
    }
    HXCHECK(k >= 1);
}

HXTEST(allocation_failures)
{
    test_key = NULL;
    allocation_failures_body();
}

HXTEST(allocation_failures_encrypted)
{
    tk_run(allocation_failures_body);
}

HXTESTS_MAIN()
