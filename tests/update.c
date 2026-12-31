/*
 * update: updates (milestone 61, docs/QUERY.md "Updates"). Random updates
 * of one document and of every match against a model (tests/
 * update_model.h), on collections with indexes of every kind and without,
 * in transactions and out, through reopens, compactions, expiry: every
 * document the model's, every index a build's, a refusal leaving the
 * store and the log as they were; a snapshot, and a replica through the
 * feed; and all of it again with the updates written in the QL. Then the
 * rules one by one, a transaction that memory fails in the
 * middle of an update, and every allocation failing.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "test_key.h"
#include "hxq_doc.h"
#include "hxq_doc_internal.h"
#include "test_alloc.h"
#include "update_model.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t now;
static uint64_t test_clock(void *ctx)
{
    (void)ctx;
    return now;
}

static uint64_t log_size(hxq_db *db)
{
    hxq_stats st;
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    return st.log_bytes;
}

/* ---- random updates against the model ------------------------------------------------------ */

#define NIDS 26
#define MAXV 125 /* max_value_len: some documents outgrow it */

typedef struct world
{
    uv *doc[NIDS]; /* NULL: absent */
    uint64_t exp[NIDS];
} world;

static const char *slot(int i)
{
    static char id[8];
    snprintf(id, sizeof id, i % 3 ? "d%02d" : "d%d", i); /* (not in slot order) */
    return id;
}

static int by_id(const void *a, const void *b)
{
    char x[8];
    strcpy(x, slot(*(const int *)a));
    return strcmp(x, slot(*(const int *)b));
}

static void world_copy(world *to, const world *from)
{
    int i;
    for (i = 0; i < NIDS; i++) {
        uv_free(to->doc[i]);
        to->doc[i] = uv_copy(from->doc[i]);
        to->exp[i] = from->exp[i];
    }
}

static void world_free(world *w)
{
    int i;
    for (i = 0; i < NIDS; i++) {
        uv_free(w->doc[i]);
        w->doc[i] = NULL;
    }
}

static int alive(const world *w, int i)
{
    return w->doc[i] && !(w->exp[i] && now >= w->exp[i]);
}

/* Would doc as document i share u with another one (expired or not)? */
static int clashes(const world *w, int i, const uv *doc)
{
    const uv *v = um_get(doc, "u"), *o;
    int j;
    for (j = 0; v && j < NIDS; j++)
        if (j != i && w->doc[j] && (o = um_get(w->doc[j], "u")) != NULL && uv_cmp(v, o) == 0)
            return 1;
    return 0;
}

/* Document i of d (or of snapshot ds) is the model's, byte for byte. */
static int doc_is(hxq_docs *d, hxq_dsnap *ds, const world *w, int i, int live)
{
    void *got = NULL;
    size_t n = 0, wn = 0;
    const char *id = slot(i);
    hxq_status s = ds ? hxq_dsnap_doc_get(ds, "c", id, (uint32_t)strlen(id), &got, &n)
                      : hxq_doc_get(d, "c", id, (uint32_t)strlen(id), &got, &n);
    int ok;
    if (!live) {
        ok = s == HXQ_NOT_FOUND;
    } else {
        uint8_t *want = uv_canon(w->doc[i], &wn);
        ok = s == HXQ_OK && want && n == wn && memcmp(got, want, n) == 0;
        free(want);
    }
    hxq_doc_free(d, got);
    return ok;
}

static void check_world(hxq_docs *d, const world *w, int indexes)
{
    uint64_t count = 0, want = 0;
    uint32_t k;
    int i;
    for (i = 0; i < NIDS; i++) {
        uint64_t at = 0;
        const char *id = slot(i);
        HXCHECK(doc_is(d, NULL, w, i, alive(w, i)));
        if (alive(w, i)) {
            HXCHECK_EQ_INT(hxq_doc_expires(d, "c", id, (uint32_t)strlen(id), &at), HXQ_OK);
            HXCHECK_EQ_UINT(at, w->exp[i]);
        }
        want += w->doc[i] != NULL;
    }
    HXCHECK_EQ_INT(hxq_coll_info(d, "c", &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, want);
    for (k = 0; indexes && hxq_index_state(d, "c", k, NULL, NULL) == HXQ_OK; k++)
        HXCHECK_EQ_INT(hxq_index_check(d, "c", k), HXQ_OK);
}

/* The model's matches of u, in the order they are changed. */
static int matches(const world *w, const update *u, int *m)
{
    int ids[NIDS], n = 0, i, j, skip, take;
    for (i = 0; i < NIDS; i++)
        ids[i] = i;
    qsort(ids, NIDS, sizeof *ids, by_id);
    for (i = 0; i < NIDS; i++)
        if (alive(w, ids[i]) && um_holds(u, w->doc[ids[i]]))
            m[n++] = ids[i];
    if (u->order) { /* by its values, stable: ids stay in order */
        for (i = 1; i < n; i++)
            for (j = i; j > 0; j--) {
                int c = uv_cmp(um_get(w->doc[m[j - 1]], um_by[u->order - 1]),
                               um_get(w->doc[m[j]], um_by[u->order - 1]));
                if (u->desc ? c >= 0 : c <= 0)
                    break;
                skip = m[j];
                m[j] = m[j - 1];
                m[j - 1] = skip;
            }
        skip = u->offset > 0 ? u->offset : 0;
        skip = skip > n ? n : skip;
        take = u->limit >= 0 && u->limit < n - skip ? u->limit : n - skip;
        memmove(m, m + skip, (size_t)take * sizeof *m);
        n = take;
        qsort(m, (size_t)n, sizeof *m, by_id);
    }
    return n;
}

static int same_bytes(const uv *a, const uv *b)
{
    size_t an, bn;
    uint8_t *x = uv_canon(a, &an), *y = uv_canon(b, &bn);
    int same = x && y && an == bn && memcmp(x, y, an) == 0;
    free(x);
    free(y);
    return same;
}

typedef struct tally
{
    int many, changed, refused[HXQ_STATUS_COUNT_], one, upserts, in_txn, in_txn_refused;
    int unchanged, compactions, reopens, rollbacks, snaps, expired;
    int conds; /* pulls by condition */
    int texts, untold; /* run from their text; with none, from the builders */
} tally;

static int in_ql; /* run the updates from their text */

/* With in_ql: *q again, parsed from u's text, its parameters bound. */
static void retell(hxq_docs *d, hxq_query **q, const update *u, int step, tally *t)
{
    static utext x;
    hxq_query *p = NULL;
    size_t at = 0;
    const char *msg = "";
    if (!in_ql)
        return;
    um_text(u, (unsigned)step, &x);
    if (x.bad) {
        t->untold++;
        return;
    }
    if (hxq_query_parse(d, x.s, x.n, &p, &at, &msg) != HXQ_OK) {
        hxtests_note("at %d: %s: %s", (int)at, msg, x.s);
        HXREQUIRE(0);
    }
    HXCHECK_EQ_INT(hxq_query_free(*q), HXQ_OK);
    *q = p;
    um_bind(p);
    t->texts++;
}

/* u on the model: the status, *nm, *nc; w changed only if HXQ_OK. */
static hxq_status model_update(world *w, const update *u, int uniq, int *nm, int *nc)
{
    static world to;
    int m[NIDS], i;
    hxq_status s = HXQ_OK;
    *nc = 0;
    *nm = matches(w, u, m);
    world_copy(&to, w);
    for (i = 0; s == HXQ_OK && i < *nm; i++) {
        uv *made;
        s = um_apply(u, to.doc[m[i]], MAXV, &made);
        if (s == HXQ_OK && same_bytes(made, to.doc[m[i]])) {
            uv_free(made);
            continue;
        }
        if (s == HXQ_OK && uniq && clashes(&to, m[i], made)) {
            uv_free(made);
            s = HXQ_E_EXISTS;
        }
        if (s == HXQ_OK) {
            uv_free(to.doc[m[i]]);
            to.doc[m[i]] = made;
            ++*nc;
        }
    }
    if (s == HXQ_OK)
        world_copy(w, &to);
    else
        *nm = *nc = 0;
    world_free(&to);
    return s;
}

static void open_world(const char *p, uint32_t flags, hxq_db **db, hxq_docs **d)
{
    hxq_options o;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.flags = flags;
    o.clock = test_clock;
    o.max_value_len = MAXV;
    o.format = 12;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(*db, d), HXQ_OK);
}

static void random_round(int round, tally *t)
{
    static world w, saved, snap;
    static const char *const ix[9] = { /* (their declarations fit MAXV: three a collection) */
        "n", "o", "t[*]", "o, n", "m.x", "o, t[*]", "n + 1, o", "o where n > 3", "t[*] where n < 9",
    };
    /* (a missing value is never checked: three ways to say one thing) */
    static const char *const us[3] = { "u", "coalesce(u, u)", "u where exists(u)" };
    char path[1024];
    uint32_t flags = HXQ_OPEN_COMPOUND_INDEXES;
    int indexed = round % 3, uniq = round % 3 != 1; /* 0: unique alone; 1: none; 2: all */
    int step, in_txn = 0, stepping = 0, i, k, file = round % 2;
    hxq_db *db, *rdb;
    hxq_docs *d, *rd;
    hxq_dsnap *ds = NULL;
    uint64_t snap_now = 0;

    um_conds = round >= 12;
    um_rng = 0xA5EEDu ^ (uint32_t)(round + 1) * 2654435761u;
    now = 100;
    snprintf(path, sizeof path, "%s/update%d.db", hxtests_dir(), round);
    remove(path);
    open_world(file ? path : NULL, flags | (file ? HXQ_OPEN_CREATE : HXQ_OPEN_RAM), &db, &d);
    HXREQUIRE_EQ_INT(hxq_coll_create(d, "c"), HXQ_OK);
    if (uniq)
        HXREQUIRE_EQ_INT(hxq_index_create_unique(d, "c", us[round % 2 ? 0 : (round / 6 + round / 2) % 3]), HXQ_OK);
    for (i = 0; indexed == 2 && i < 9; i++)
        if (round % 2 ? i < 6 : i == 6 || i == 7)
            HXREQUIRE_EQ_INT(hxq_index_create(d, "c", ix[i]), HXQ_OK);
    for (step = 0; step < 700; step++) {
        uint32_t r = um_rnd() % 100;
        uint64_t before = log_size(db);
        if (r < 25) { /* a put */
            uv *doc = um_doc(uniq);
            size_t n;
            uint8_t *b = uv_canon(doc, &n);
            uint64_t exp = um_rnd() % 5 ? 0 : now + um_rnd() % 40;
            const char *id;
            hxq_status s;
            i = (int)(um_rnd() % NIDS);
            id = slot(i);
            s = hxq_doc_put_expiring(d, "c", id, (uint32_t)strlen(id), b, n, exp);
            HXCHECK_EQ_INT(s, n > MAXV ? HXQ_E_TOO_LARGE
                              : uniq && clashes(&w, i, doc) ? HXQ_E_EXISTS : HXQ_OK);
            if (s == HXQ_OK) {
                uv_free(w.doc[i]);
                w.doc[i] = doc;
                w.exp[i] = exp;
            } else {
                uv_free(doc);
            }
            free(b);
        } else if (r < 28) {
            const char *id = slot(i = (int)(um_rnd() % NIDS));
            HXCHECK_EQ_INT(hxq_doc_delete(d, "c", id, (uint32_t)strlen(id)),
                           w.doc[i] ? HXQ_OK : HXQ_NOT_FOUND);
            uv_free(w.doc[i]);
            w.doc[i] = NULL;
        } else if (r < 60) { /* every match */
            hxq_query *q = NULL;
            update u;
            uint64_t gm = 77, gc = 77;
            int nm, nc;
            hxq_status s, want;
            HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
            um_actions(q, &u);
            um_matches(q, &u);
            um_bind(q);
            retell(d, &q, &u, step, t);
            for (k = 0; k < u.n; k++)
                t->conds += u.a[k].c.nc > 0;
            want = model_update(&w, &u, uniq, &nm, &nc);
            s = hxq_query_update(d, "c", q, &gm, &gc);
            HXCHECK_EQ_INT(s, want);
            HXCHECK_EQ_UINT(gm, (uint64_t)nm);
            HXCHECK_EQ_UINT(gc, (uint64_t)nc);
            if (s != HXQ_OK || nc == 0)
                HXCHECK_EQ_UINT(log_size(db), before); /* nothing written */
            t->many++;
            t->changed += nc;
            t->unchanged += nm - nc;
            t->refused[s]++;
            t->in_txn += in_txn;
            t->in_txn_refused += in_txn && s != HXQ_OK;
            HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
            update_free(&u);
        } else if (r < 78) { /* one document */
            hxq_query *q = NULL;
            update u;
            uv *made = NULL, *from;
            int got = 77, up = um_rnd() % 2 == 0, there, changes = 0;
            const char *id;
            hxq_status s, want;
            i = (int)(um_rnd() % NIDS);
            there = alive(&w, i);
            HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
            um_actions(q, &u);
            um_bind(q);
            retell(d, &q, &u, step, t);
            for (k = 0; k < u.n; k++)
                t->conds += u.a[k].c.nc > 0;
            from = there ? uv_copy(w.doc[i]) : uv_new('m');
            want = there || up ? um_apply(&u, from, MAXV, &made) : HXQ_NOT_FOUND;
            if (want == HXQ_OK) {
                changes = !there || !same_bytes(made, from);
                if (changes && uniq && clashes(&w, i, made))
                    want = HXQ_E_EXISTS;
            }
            id = slot(i);
            s = hxq_doc_update(d, "c", id, (uint32_t)strlen(id), q,
                               up ? HXQ_UPDATE_UPSERT : 0, &got);
            HXCHECK_EQ_INT(s, want);
            HXCHECK_EQ_INT(got, want == HXQ_OK && changes);
            if (want == HXQ_OK) {
                t->upserts += !there;
                t->expired += !there && w.doc[i];
                if (!there)
                    w.exp[i] = 0;
                uv_free(w.doc[i]);
                w.doc[i] = made;
                made = NULL;
            }
            if (!got)
                HXCHECK_EQ_UINT(log_size(db), before);
            uv_free(made);
            uv_free(from);
            t->one++;
            t->refused[s]++;
            HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
            update_free(&u);
        } else if (r < 82) {
            now += um_rnd() % 6;
        } else if (r < 86 && !in_txn) {
            HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
            world_copy(&saved, &w);
            in_txn = 1;
        } else if (r < 90 && in_txn) { /* (never a failed one: only refusals) */
            if (um_rnd() % 2) {
                HXREQUIRE_EQ_INT(hxq_docs_commit(d), HXQ_OK);
            } else {
                HXREQUIRE_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
                world_copy(&w, &saved);
                t->rollbacks++;
            }
            in_txn = 0;
        } else if (r < 92 && !in_txn && !stepping) { /* a snapshot, or its end */
            if (ds) {
                uint64_t was = now;
                now = snap_now;
                for (i = 0; i < NIDS; i++)
                    HXCHECK(doc_is(d, ds, &snap, i, alive(&snap, i)));
                now = was;
                HXCHECK_EQ_INT(hxq_dsnap_close(ds), HXQ_OK);
                ds = NULL;
                t->snaps++;
            } else {
                HXREQUIRE_EQ_INT(hxq_docs_snapshot(d, &ds), HXQ_OK);
                world_copy(&snap, &w);
                snap_now = now;
            }
        } else if (r < 97 && !in_txn && !ds) {
            if (stepping || um_rnd() % 2) { /* in steps, updates between */
                int done = 0;
                if (!stepping)
                    HXREQUIRE_EQ_INT(hxq_docs_compact_begin(d), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_docs_compact_step(d, 1 + um_rnd() % 6000, &done), HXQ_OK);
                stepping = !done;
                t->compactions += done;
            } else {
                HXREQUIRE_EQ_INT(hxq_docs_compact(d), HXQ_OK);
                t->compactions++;
            }
        } else if (r >= 98 && file && !in_txn && !ds) {
            HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            open_world(path, flags, &db, &d);
            stepping = 0;
            t->reopens++;
        }
        if (step % 5 == 4)
            check_world(d, &w, step % 25 == 24);
    }
    if (in_txn)
        HXREQUIRE_EQ_INT(hxq_docs_commit(d), HXQ_OK);
    check_world(d, &w, 1);
    if (ds)
        HXCHECK_EQ_INT(hxq_dsnap_close(ds), HXQ_OK);
    /* a replica, through the feed */
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    open_world(NULL, flags | HXQ_OPEN_RAM, &rdb, &rd);
    HXREQUIRE_EQ_INT(hxq_docs_close(rd), HXQ_OK);
    HXCHECK_EQ_INT(hxq_replicate(db, rdb, 0, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(rdb, &rd), HXQ_OK);
    check_world(rd, &w, 0);
    HXCHECK_EQ_INT(hxq_docs_close(rd), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(rdb), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    remove(path);
    world_free(&w);
    world_free(&saved);
    world_free(&snap);
}

static void random_updates_body(void)
{
    tally t;
    int round;
    memset(&t, 0, sizeof t);
    for (round = 0; round < 16; round++) /* (from 12: pulls by condition) */
        random_round(round, &t);
    um_conds = 0;
    hxtests_note("%d pulls by a condition", t.conds);
    HXCHECK(t.conds > 150);
    hxtests_note("%d updates of matches (%d in a transaction, %d of them refused): %d "
                 "documents changed, %d left as they were; %d of one document, %d upserts "
                 "(%d of an expired one)",
                 t.many, t.in_txn, t.in_txn_refused, t.changed, t.unchanged, t.one, t.upserts,
                 t.expired);
    hxtests_note("refused: %d for a type, %d for a unique value, %d too large; %d "
                 "compactions, %d reopens, %d rollbacks, %d snapshots",
                 t.refused[HXQ_E_TYPE], t.refused[HXQ_E_EXISTS], t.refused[HXQ_E_TOO_LARGE],
                 t.compactions, t.reopens, t.rollbacks, t.snaps);
    HXCHECK(t.changed > 4000 && t.unchanged > 200 && t.in_txn > 300 && t.in_txn_refused > 80);
    HXCHECK(t.refused[HXQ_E_TYPE] > 100 && t.refused[HXQ_E_EXISTS] > 100 &&
            t.refused[HXQ_E_TOO_LARGE] > 20);
    HXCHECK(t.upserts > 100 && t.expired > 10 && t.compactions > 50 && t.reopens > 10 &&
            t.rollbacks > 30 && t.snaps > 10);
    if (in_ql) {
        hxtests_note("%d run from their text, %d have none", t.texts, t.untold);
        HXCHECK(t.texts > 3000 && t.untold < 1000);
    }
}

HXTEST(random_updates_against_a_model, .timeout_ms = 300000)
{
    test_key = NULL;
    random_updates_body();
}

HXTEST(random_updates_in_the_ql_against_a_model, .timeout_ms = 300000)
{
    test_key = NULL;
    in_ql = 1;
    random_updates_body();
    in_ql = 0;
}

HXTEST(random_updates_against_a_model_encrypted, .timeout_ms = 300000)
{
    tk_run(random_updates_body);
}

/* ---- the rules ------------------------------------------------------------------------------- */

static hxq_status put(hxq_docs *d, const char *id, const char *json)
{
    return hxq_doc_put_json(d, "c", id, (uint32_t)strlen(id), json, strlen(json), NULL);
}

static const char *get(hxq_docs *d, const char *id)
{
    static char out[4][512];
    static int at;
    char *j = NULL;
    at = (at + 1) % 4;
    if (hxq_doc_get_json(d, "c", id, (uint32_t)strlen(id), &j, NULL) != HXQ_OK)
        return "(none)";
    snprintf(out[at], sizeof out[at], "%s", j);
    hxq_doc_free(d, j);
    return out[at];
}

static hxq_query *query(hxq_docs *d)
{
    hxq_query *q = NULL;
    HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
    return q;
}

static hxq_qn lit(hxq_query *q, int64_t i)
{
    return hxq_x_value(q, hxq_v_int(i));
}

/* path = path + by */
static hxq_status add_to(hxq_query *q, const char *path, int64_t by)
{
    return hxq_query_set(q, path, hxq_x_arith(q, HXQ_ADD, hxq_x_path(q, path), lit(q, by)));
}

static hxq_status one(hxq_docs *d, const char *id, hxq_query *q, uint32_t flags)
{
    hxq_status s = hxq_doc_update(d, "c", id, (uint32_t)strlen(id), q, flags, NULL);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    return s;
}

static hxq_db *open_ram(uint64_t (*clock)(void *))
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM | HXQ_OPEN_COMPOUND_INDEXES;
    o.clock = clock;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    return db;
}

HXTEST(actions)
{
    hxq_db *db = open_ram(NULL);
    hxq_docs *d = NULL;
    hxq_query *q;
    hxq_qn k[2];
    int changed = 7;
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);

    /* set: a swap, maps made, a missing value unsets */
    put(d, "a", "{\"a\":1,\"b\":\"two\",\"gone\":3}");
    q = query(d);
    HXCHECK_EQ_INT(hxq_query_set(q, "a", hxq_x_path(q, "b")), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_set(q, "b", hxq_x_path(q, "a")), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_set(q, "x.y.z", lit(q, 1)), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_set(q, "gone", hxq_x_path(q, "nowhere")), HXQ_OK);
    HXCHECK_EQ_INT(one(d, "a", q, 0), HXQ_OK);
    HXCHECK_EQ_STR(get(d, "a"), "{\"a\":\"two\",\"b\":1,\"x\":{\"y\":{\"z\":1}}}");

    /* a counter: without coalesce, a missing one stays so */
    put(d, "n", "{}");
    q = query(d);
    add_to(q, "n", 1);
    HXCHECK_EQ_INT(hxq_doc_update(d, "c", "n", 1, q, 0, &changed), HXQ_OK);
    HXCHECK_EQ_INT(changed, 0);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXCHECK_EQ_STR(get(d, "n"), "{}");
    q = query(d);
    k[0] = hxq_x_path(q, "n");
    k[1] = lit(q, 0);
    hxq_query_set(q, "n", hxq_x_arith(q, HXQ_ADD, hxq_x_fn(q, HXQ_FN_COALESCE, k, 2),
                                      lit(q, 1)));
    HXCHECK_EQ_INT(hxq_doc_update(d, "c", "n", 1, q, 0, &changed), HXQ_OK);
    HXCHECK_EQ_INT(changed, 1);
    HXCHECK_EQ_INT(hxq_doc_update(d, "c", "n", 1, q, 0, NULL), HXQ_OK); /* again */
    HXCHECK_EQ_INT(hxq_doc_update(d, "c", "new", 3, q, 0, &changed), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(changed, 0);
    HXCHECK_EQ_INT(hxq_doc_update(d, "c", "new", 3, q, HXQ_UPDATE_UPSERT, &changed), HXQ_OK);
    HXCHECK_EQ_INT(changed, 1);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXCHECK_EQ_STR(get(d, "n"), "{\"n\":2}");
    HXCHECK_EQ_STR(get(d, "new"), "{\"n\":1}");

    /* an array's indexes are those before, whichever is given first */
    put(d, "t", "{\"t\":[0,1,2,3,4]}");
    q = query(d);
    hxq_query_unset(q, "t[0]");
    hxq_query_set(q, "t[3]", hxq_x_path(q, "t[0]"));
    hxq_query_unset(q, "t[1]");
    hxq_query_set(q, "t[4]", hxq_x_path(q, "none"));
    HXCHECK_EQ_INT(one(d, "t", q, 0), HXQ_OK);
    HXCHECK_EQ_STR(get(d, "t"), "{\"t\":[2,0]}");

    /* push, add, pull */
    put(d, "g", "{\"t\":[1,2,1.0]}");
    q = query(d);
    hxq_query_pull(q, "t", lit(q, 1));
    hxq_query_push(q, "p.q", lit(q, 5));
    hxq_query_add(q, "s", hxq_x_path(q, "t"));
    hxq_query_push(q, "no", hxq_x_path(q, "none"));
    hxq_query_pull(q, "none", lit(q, 1));
    HXCHECK_EQ_INT(one(d, "g", q, 0), HXQ_OK);
    HXCHECK_EQ_STR(get(d, "g"), "{\"p\":{\"q\":[5]},\"s\":[[1,2,1.0]],\"t\":[2]}");
    q = query(d);
    hxq_query_add(q, "t", hxq_x_value(q, hxq_v_float(2.0))); /* 2 is there */
    hxq_query_push(q, "p.q", lit(q, 5));
    HXCHECK_EQ_INT(one(d, "g", q, 0), HXQ_OK);
    HXCHECK_EQ_STR(get(d, "g"), "{\"p\":{\"q\":[5,5]},\"s\":[[1,2,1.0]],\"t\":[2]}");

    /* more than 23 fields, then fewer: the head grows and shrinks */
    {
        char json[600] = "{", p[16];
        int i;
        for (i = 0; i < 23; i++)
            sprintf(json + strlen(json), "%s\"f%02d\":%d", i ? "," : "", i, i);
        strcat(json, "}");
        put(d, "h", json);
        q = query(d);
        hxq_query_set(q, "e", lit(q, 1));
        HXCHECK_EQ_INT(one(d, "h", q, 0), HXQ_OK);
        HXCHECK(strncmp(get(d, "h"), "{\"e\":1,\"f00\":0,", 15) == 0);
        q = query(d);
        for (i = 0; i < 22; i++) {
            sprintf(p, "f%02d", i);
            HXCHECK_EQ_INT(hxq_query_unset(q, p), HXQ_OK);
        }
        HXCHECK_EQ_INT(one(d, "h", q, 0), HXQ_OK);
        HXCHECK_EQ_STR(get(d, "h"), "{\"e\":1,\"f22\":22}");
    }

    /* an upsert that comes to nothing is stored */
    q = query(d);
    hxq_query_unset(q, "x");
    HXCHECK_EQ_INT(one(d, "e", q, HXQ_UPDATE_UPSERT), HXQ_OK);
    HXCHECK_EQ_STR(get(d, "e"), "{}");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

HXTEST(refusals)
{
    static const struct { int kind; const char *path; hxq_status want; } c[] = {
        { HXQ__ACT_SET, "n.x", HXQ_E_TYPE },     { HXQ__ACT_SET, "z.x", HXQ_E_TYPE },
        { HXQ__ACT_SET, "t.x", HXQ_E_TYPE },     { HXQ__ACT_SET, "m[0]", HXQ_E_TYPE },
        { HXQ__ACT_SET, "t[2]", HXQ_E_TYPE },    { HXQ__ACT_SET, "no[0]", HXQ_E_TYPE },
        { HXQ__ACT_SET, "no.no[0]", HXQ_E_TYPE }, { HXQ__ACT_PUSH, "n", HXQ_E_TYPE },
        { HXQ__ACT_PUSH, "z", HXQ_E_TYPE },      { HXQ__ACT_ADD, "m", HXQ_E_TYPE },
        { HXQ__ACT_PULL, "n", HXQ_E_TYPE },      { HXQ__ACT_PUSH, "t[5]", HXQ_E_TYPE },
        { HXQ__ACT_PULL, "n.x", HXQ_OK },        { HXQ__ACT_UNSET, "n.x", HXQ_OK },
        { HXQ__ACT_UNSET, "t[2]", HXQ_OK },      { HXQ__ACT_UNSET, "m[0].x", HXQ_OK },
        { HXQ__ACT_PULL, "t[9]", HXQ_OK },
    };
    static const char doc[] = "{\"m\":{},\"n\":1,\"t\":[1,2],\"z\":null}";
    hxq_db *db = open_ram(NULL);
    hxq_docs *d = NULL;
    hxq_query *q;
    hxq_cursor *cur = NULL;
    uint64_t before, m = 7, ch = 7;
    size_t i;
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    put(d, "a", doc);
    before = log_size(db);
    for (i = 0; i < sizeof c / sizeof c[0]; i++) {
        q = query(d);
        HXREQUIRE_EQ_INT(um_act(q, c[i].kind, c[i].path, lit(q, 9)), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_update(d, "c", q, NULL, NULL), c[i].want);
        HXCHECK_EQ_INT(one(d, "a", q, 0), c[i].want);
        HXCHECK_EQ_STR(get(d, "a"), doc);
        HXCHECK_EQ_UINT(log_size(db), before);
    }

    /* what cannot be built, kept as a builder's failure */
#define BAD(call)                                                            \
    do {                                                                     \
        q = query(d);                                                        \
        HXCHECK_EQ_INT(hxq_query_set(q, "a.b", lit(q, 1)), HXQ_OK);          \
        HXCHECK_EQ_INT((call), HXQ_E_INVALID);                               \
        HXCHECK_EQ_INT(hxq_query_update(d, "c", q, &m, &ch), HXQ_E_INVALID); \
        HXCHECK_EQ_UINT(m + ch, 0);                                          \
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);                           \
    } while (0)
    BAD(hxq_query_set(q, "a.b", lit(q, 2)));
    BAD(hxq_query_unset(q, "a"));
    BAD(hxq_query_push(q, "a.b.c", lit(q, 2)));
    BAD(hxq_query_unset(q, "\"a\".\"b\""));
    BAD(hxq_query_set(q, "t[*]", lit(q, 2)));
    BAD(hxq_query_set(q, "t", hxq_x_path(q, "t[*]")));
    BAD(hxq_query_set(q, "t", hxq_x_agg(q, HXQ_AGG_COUNT, -1)));
    BAD(hxq_query_set(q, "t", hxq_q_exists(q, "t")));
    BAD(hxq_query_set(q, "t", HXQ_QN_ERROR));
    /* @ is an element's: in a pull's condition alone (milestone 63) */
    BAD(hxq_query_set(q, "t", hxq_x_path(q, "@")));
    BAD(hxq_query_pull(q, "t", hxq_x_neg(q, hxq_x_path(q, "@.a"))));
    BAD(hxq_query_push(q, "t", hxq_q_exists(q, "@")));
    BAD(hxq_query_pull(q, "@", hxq_q_exists(q, "@")));
    BAD(hxq_query_unset(q, NULL));
    BAD(hxq_query_unset(q, "a..b"));
    BAD(hxq_query_group(q, "a") == HXQ_OK ? HXQ_E_INVALID : HXQ_OK);
    BAD(hxq_query_field(q, "a", NULL) == HXQ_OK ? HXQ_E_INVALID : HXQ_OK);
    BAD(hxq_query_set(q, "p", hxq_x_value(q, hxq_v_param(1))) == HXQ_OK ? HXQ_E_INVALID
                                                                       : HXQ_OK);
#undef BAD
    HXCHECK_EQ_INT(hxq_query_set(NULL, "a", 0), HXQ_E_INVALID);

    /* no actions; a query with them is no cursor; doc_update takes no filter */
    q = query(d);
    HXCHECK_EQ_INT(hxq_query_update(d, "c", q, NULL, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_open(d, "c", q, &cur), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_unset(q, "n"), HXQ_E_BUSY); /* (not kept) */
    hxq_cursor_close(cur);
    HXCHECK_EQ_INT(hxq_query_unset(q, "n"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_open(d, "c", q, &cur), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_update(d, "none", q, NULL, NULL), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_query_update(d, "", q, NULL, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_update(NULL, "c", q, NULL, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_doc_update(d, "c", "a", 1, q, 2, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_doc_update(d, "c", "", 0, q, 1, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_doc_scan(d, "c", &cur), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_update(d, "c", q, NULL, NULL), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_doc_update(d, "c", "a", 1, q, 0, NULL), HXQ_E_BUSY);
    hxq_cursor_close(cur);
    HXCHECK_EQ_INT(hxq_query_limit(q, 1), HXQ_OK);
    HXCHECK_EQ_INT(one(d, "a", q, 0), HXQ_E_INVALID);
    HXCHECK_EQ_STR(get(d, "a"), doc);

    /* deeper than 32 */
    q = query(d);
    hxq_query_set(q, "m.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a",
                  lit(q, 1)); /* 32 maps */
    HXCHECK_EQ_INT(hxq_query_update(d, "c", q, NULL, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    q = query(d);
    hxq_query_set(q, "x", hxq_x_path(q, "m"));
    hxq_query_set(q, "m.b", hxq_x_path(q, "m"));
    HXCHECK_EQ_INT(one(d, "a", q, 0), HXQ_E_TOO_LARGE);
    q = query(d);
    hxq_query_set(q, "y.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a.a",
                  lit(q, 1));
    HXCHECK_EQ_INT(one(d, "a", q, 0), HXQ_E_TOO_LARGE);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* An update of n read through the index on n changes each document once,
 * and one that matches only because of it is not changed. */
HXTEST(each_match_changes_once)
{
    hxq_db *db = open_ram(NULL);
    hxq_docs *d = NULL;
    hxq_query *q;
    uint64_t m = 0, ch = 0;
    int i, mode;
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    for (i = 0; i < 100; i++) {
        char id[16], j[32];
        sprintf(id, "%02d", i);
        sprintf(j, "{\"n\":%d}", i);
        put(d, id, j);
    }
    for (mode = 0; mode < 2; mode++) { /* alone, then in a transaction */
        if (mode)
            HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
        q = query(d);
        hxq_query_where(q, hxq_q_cmp(q, "n", HXQ_GE, hxq_v_int(50)));
        add_to(q, "n", 7);
        HXCHECK_EQ_INT(hxq_query_update(d, "c", q, &m, &ch), HXQ_OK);
        HXCHECK_EQ_UINT(m, 50);
        HXCHECK_EQ_UINT(ch, 50);
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
        HXCHECK_EQ_STR(get(d, "49"), "{\"n\":49}");
        HXCHECK_EQ_STR(get(d, "50"), mode ? "{\"n\":64}" : "{\"n\":57}");
        HXCHECK_EQ_STR(get(d, "99"), mode ? "{\"n\":113}" : "{\"n\":106}");
        HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
        if (mode)
            HXCHECK_EQ_INT(hxq_docs_commit(d), HXQ_OK);
    }
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* An update through a multikey index changes every match: two ranges on
 * t[*] may be met by two elements. */
HXTEST(matches_by_two_elements)
{
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    hxq_options o;
    hxq_query *q;
    uint64_t m = 0, ch = 0;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM | HXQ_OPEN_COMPOUND_INDEXES;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "t[*]"), HXQ_OK);
    put(d, "a", "{\"t\":[1,10]}");
    put(d, "b", "{\"t\":[4]}");
    put(d, "c", "{\"t\":[9,2,2]}");
    q = query(d);
    hxq_query_where(q, hxq_q_and(q, hxq_q_cmp(q, "t[*]", HXQ_GT, hxq_v_int(5)),
                                 hxq_q_cmp(q, "t[*]", HXQ_LT, hxq_v_int(3))));
    hxq_query_set(q, "n", lit(q, 1));
    HXCHECK_EQ_INT(hxq_query_update(d, "c", q, &m, &ch), HXQ_OK);
    HXCHECK(m == 2 && ch == 2);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXCHECK_EQ_STR(get(d, "a"), "{\"n\":1,\"t\":[1,10]}");
    HXCHECK_EQ_STR(get(d, "b"), "{\"t\":[4]}");
    HXCHECK_EQ_STR(get(d, "c"), "{\"n\":1,\"t\":[9,2,2]}");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* Unique values are checked document by document, in id order; inside a
 * transaction before anything is written, with the same answers. */
HXTEST(unique_values)
{
    int mode;
    for (mode = 0; mode < 2; mode++) {
        hxq_db *db = open_ram(NULL);
        hxq_docs *d = NULL;
        hxq_query *q;
        uint64_t before;
        HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_index_create_unique(d, "c", "u"), HXQ_OK);
        put(d, "a", "{\"u\":3}");
        put(d, "b", "{\"u\":2}");
        put(d, "c", "{\"u\":1}");
        put(d, "s1", "{\"s\":\"a long text with one end: 1\"}");
        put(d, "s2", "{\"s\":\"a long text with one end: 2\"}");
        if (mode)
            HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
        before = log_size(db);
        q = query(d); /* a takes 4, b a's 3, c b's 2 */
        add_to(q, "u", 1);
        HXCHECK_EQ_INT(hxq_query_update(d, "c", q, NULL, NULL), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
        HXCHECK_EQ_STR(get(d, "c"), "{\"u\":2}");
        HXCHECK(log_size(db) > before);
        before = log_size(db);
        q = query(d); /* down: a would take b's 3, b not yet moved */
        add_to(q, "u", -1);
        HXCHECK_EQ_INT(hxq_query_update(d, "c", q, NULL, NULL), HXQ_E_EXISTS);
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
        q = query(d); /* two that both become 9 */
        hxq_query_set(q, "u", lit(q, 9));
        HXCHECK_EQ_INT(hxq_query_update(d, "c", q, NULL, NULL), HXQ_E_EXISTS);
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
        HXCHECK_EQ_UINT(log_size(db), before);
        HXCHECK_EQ_STR(get(d, "a"), "{\"u\":4}");
        q = query(d); /* values that differ past what an index's key holds */
        hxq_query_where(q, hxq_q_exists(q, "s"));
        hxq_query_set(q, "u", hxq_x_path(q, "s"));
        HXCHECK_EQ_INT(hxq_query_update(d, "c", q, NULL, NULL), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
        if (mode)
            HXCHECK_EQ_INT(hxq_docs_commit(d), HXQ_OK); /* (the refusals left it open) */
        HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
        HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
        hxq_close(db);
    }
}

/* Documents that share a unique value already (written past the layer, as
 * a replica's may be): an update that writes one is refused, before any
 * is written, though it does not touch that value. */
/* A unique index of part of the collection (12.0): only its documents are
 * checked, one that an update brings in too, in a transaction (checked
 * before anything is written) and out. */
HXTEST(unique_in_part)
{
    int mode;
    for (mode = 0; mode < 2; mode++) {
        hxq_options o;
        hxq_db *db = NULL;
        hxq_docs *d = NULL;
        hxq_query *q;
        uint64_t before;
        hxq_options_init(&o);
        o.flags = HXQ_OPEN_RAM;
        o.format = 12;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_index_create_unique(d, "c", "u where on = 1"), HXQ_OK);
        HXREQUIRE_EQ_INT(put(d, "a", "{\"on\":1,\"u\":1}"), HXQ_OK);
        HXREQUIRE_EQ_INT(put(d, "b", "{\"on\":0,\"u\":1}"), HXQ_OK);
        HXREQUIRE_EQ_INT(put(d, "c", "{\"on\":0,\"u\":1}"), HXQ_OK);
        HXCHECK_EQ_INT(put(d, "x", "{\"on\":1,\"u\":1}"), HXQ_E_EXISTS);
        HXREQUIRE_EQ_INT(put(d, "y", "{\"on\":1,\"u\":2}"), HXQ_OK);
        HXCHECK_EQ_INT(put(d, "y", "{\"on\":1,\"u\":1}"), HXQ_E_EXISTS); /* (in it before) */
        if (mode)
            HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
        q = query(d); /* b and c share their value, outside it */
        hxq_query_set(q, "z", lit(q, 5));
        HXCHECK_EQ_INT(hxq_query_update(d, "c", q, NULL, NULL), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
        HXCHECK_EQ_STR(get(d, "c"), "{\"u\":1,\"z\":5,\"on\":0}");
        before = log_size(db);
        q = query(d); /* and now would be in it */
        hxq_query_set(q, "on", lit(q, 1));
        HXCHECK_EQ_INT(hxq_query_update(d, "c", q, NULL, NULL), HXQ_E_EXISTS);
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
        HXCHECK_EQ_UINT(log_size(db), before);
        if (mode)
            HXREQUIRE_EQ_INT(hxq_docs_commit(d), HXQ_OK);
        HXCHECK_EQ_STR(get(d, "b"), "{\"u\":1,\"z\":5,\"on\":0}");
        HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
        hxq_close(db);
    }
}

HXTEST(a_value_shared_already)
{
    static const uint8_t key[] = { 0, 'd', 'c', 0, 'z' };
    static const uint8_t doc[] = { 0xA1, 0x61, 'u', 0x01 }; /* {"u": 1} */
    hxq_db *db = open_ram(NULL);
    hxq_docs *d = NULL;
    hxq_query *q;
    uint64_t before, changed = 0;
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create_unique(d, "c", "u"), HXQ_OK);
    put(d, "a", "{\"u\":5,\"w\":1}");
    put(d, "b", "{\"u\":1}");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq__put_raw(db, key, sizeof key, doc, sizeof doc), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
    before = log_size(db);
    q = query(d);
    hxq_query_set(q, "x", lit(q, 1));
    HXCHECK_EQ_INT(hxq_query_update(d, "c", q, NULL, NULL), HXQ_E_EXISTS);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXCHECK_EQ_UINT(log_size(db), before);
    q = query(d); /* one that leaves those two as they are is not */
    hxq_query_set(q, "u", hxq_x_fn(q, HXQ_FN_ABS, (hxq_qn[1]){ hxq_x_path(q, "u") }, 1));
    hxq_query_unset(q, "w");
    HXCHECK_EQ_INT(hxq_query_update(d, "c", q, NULL, &changed), HXQ_OK);
    HXCHECK_EQ_UINT(changed, 1);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXCHECK_EQ_STR(get(d, "a"), "{\"u\":5}");
    HXCHECK_EQ_INT(hxq_docs_commit(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* An updated document expires when it did, also on a handle that has no
 * clock; an expired one is absent. */
HXTEST(expiry_is_kept)
{
    char path[1024];
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    hxq_query *q;
    uint64_t at = 0, m = 9;
    snprintf(path, sizeof path, "%s/updexp.db", hxtests_dir());
    remove(path);
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    o.clock = test_clock;
    now = 1;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_doc_put_json_expiring(d, "c", "a", 1, "{\"n\":1}", 7, 50, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    o.clock = NULL; /* nothing expires here, but nothing is forgotten */
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    q = query(d);
    add_to(q, "n", 1);
    HXCHECK_EQ_INT(hxq_query_update(d, "c", q, NULL, NULL), HXQ_OK);
    HXCHECK_EQ_INT(one(d, "a", q, 0), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    o.clock = test_clock;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXCHECK_EQ_STR(get(d, "a"), "{\"n\":3}");
    HXCHECK_EQ_INT(hxq_doc_expires(d, "c", "a", 1, &at), HXQ_OK);
    HXCHECK_EQ_UINT(at, 50);
    now = 50;
    q = query(d);
    hxq_query_set(q, "k", lit(q, 1));
    HXCHECK_EQ_INT(hxq_query_update(d, "c", q, &m, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(m, 0);
    HXCHECK_EQ_INT(hxq_doc_update(d, "c", "a", 1, q, 0, NULL), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(one(d, "a", q, HXQ_UPDATE_UPSERT), HXQ_OK); /* a new one */
    HXCHECK_EQ_STR(get(d, "a"), "{\"k\":1}");
    HXCHECK_EQ_INT(hxq_doc_expires(d, "c", "a", 1, &at), HXQ_OK);
    HXCHECK_EQ_UINT(at, 0);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    /* read-only: refused whatever it would do */
    o.flags = HXQ_OPEN_READONLY;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    q = query(d);
    hxq_query_unset(q, "none");
    HXCHECK_EQ_INT(hxq_query_update(d, "c", q, NULL, NULL), HXQ_E_READONLY);
    HXCHECK_EQ_INT(one(d, "a", q, 0), HXQ_E_READONLY);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

/* ---- allocation failure ------------------------------------------------------------------------ */

#define FN 12
static int failed_txns;

/* Every document's JSON, in one string. */
static void dump(hxq_docs *d, char *out)
{
    int i;
    out[0] = 0;
    for (i = 0; i < FN + 1; i++) {
        char id[16];
        sprintf(id, "%02d", i);
        strcat(out, get(d, id));
    }
}

/* An update of every document, and one of one, allocation `fail` failing:
 * done, or everything as before; in a transaction, or it has failed and
 * can only be rolled back. */
static int script(long fail, int once, int in_txn)
{
    static char before[4096], after[4096], kv[8];
    counting c;
    hxq_allocator a = counting_allocator(&c, -1);
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    hxq_dsnap *ds = NULL;
    hxq_query *q;
    hxq_status s;
    uint64_t size, m = 0, ch = 0;
    uint32_t vl;
    int i, over;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM | HXQ_OPEN_COMPOUND_INDEXES;
    o.alloc = &a;
    o.compress_min = 16; /* a write asks for memory, however much its buffers have */
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create_unique(d, "c", "u"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "t[*]"), HXQ_OK);
    for (i = 0; i < FN; i++) {
        char id[16], j[80];
        sprintf(id, "%02d", i);
        sprintf(j, "{\"n\":%d,\"t\":[%d],\"u\":\"a long unique text %d\","
                   "\"w\":[%d,5]}", i, i, 100 - i, i % 2);
        HXREQUIRE_EQ_INT(put(d, id, j), HXQ_OK);
    }
    q = query(d);
    hxq_query_set(q, "a.b", hxq_x_path(q, "t"));
    hxq_query_push(q, "t", hxq_x_path(q, "u"));
    hxq_query_set(q, "n", hxq_x_path(q, "none"));
    hxq_query_push(q, "v", lit(q, 1));
    hxq_query_pull(q, "w", hxq_q_cmpx(q, hxq_x_path(q, "@"), HXQ_LT,
                                      hxq_x_arith(q, HXQ_ADD, lit(q, 1), lit(q, 2))));
    hxq_query_order(q, "n", 1);
    HXREQUIRE_EQ_INT(hxq_query_status(q), HXQ_OK);
    dump(d, before);
    size = log_size(db);
    if (in_txn) { /* (a snapshot's preimages too) */
        HXREQUIRE_EQ_INT(hxq_docs_snapshot(d, &ds), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
    }
    c.calls = 0;
    c.fail_once = once;
    c.fail_after = fail;
    s = hxq_query_update(d, "c", q, &m, &ch);
    over = c.failures == 0;
    c.fail_after = -1;
    HXCHECK(s == HXQ_OK || s == HXQ_E_NOMEM);
    HXCHECK_EQ_UINT(m, s == HXQ_OK ? FN : 0);
    HXCHECK_EQ_UINT(ch, s == HXQ_OK ? FN : 0);
    if (over)
        HXCHECK_EQ_INT(s, HXQ_OK);
    if (s != HXQ_OK && in_txn && log_size(db) != size) { /* some were written */
        failed_txns++;
        HXCHECK_EQ_INT(put(d, "00", "{}"), HXQ_E_NOMEM);
        HXCHECK_EQ_INT(hxq_doc_delete(d, "c", "00", 2), HXQ_E_NOMEM);
        HXCHECK_EQ_INT(hxq_put(db, "k", 1, "v", 1), HXQ_E_NOMEM);
        HXCHECK_EQ_INT(hxq_coll_create(d, "other"), HXQ_E_NOMEM);
        HXCHECK_EQ_INT(hxq_query_update(d, "c", q, NULL, NULL), HXQ_E_NOMEM);
        HXCHECK_EQ_INT(hxq_docs_commit(d), HXQ_E_NOMEM);
        HXCHECK_EQ_INT(hxq_docs_commit(d), HXQ_E_NOMEM);
        HXCHECK_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
        HXCHECK_EQ_INT(hxq_docs_begin(d), HXQ_OK); /* the next one is a new one */
        HXCHECK_EQ_INT(hxq_put(db, "k", 1, "v", 1), HXQ_OK);
        HXCHECK_EQ_INT(hxq_docs_commit(d), HXQ_OK);
        HXCHECK_EQ_INT(hxq_get(db, "k", 1, kv, sizeof kv, &vl), HXQ_OK);
        HXCHECK_EQ_INT(hxq_delete(db, "k", 1), HXQ_OK);
        size = log_size(db);
    } else if (in_txn) {
        HXCHECK_EQ_INT(hxq_docs_commit(d), HXQ_OK);
    }
    HXCHECK_EQ_INT(hxq_dsnap_close(ds), HXQ_OK);
    dump(d, after);
    if (s != HXQ_OK) {
        HXCHECK_EQ_STR(after, before);
        HXCHECK_EQ_UINT(log_size(db), size);
    }
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 1), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);

    /* one document: an upsert, its query built with the failure too */
    size = log_size(db);
    c.calls = c.failures = 0;
    c.fail_after = fail;
    q = NULL;
    s = hxq_query_new(d, &q);
    if (s == HXQ_OK) {
        int one_ch = 5;
        hxq_query_set(q, "u.v", hxq_x_value(q, hxq_v_text("some new text")));
        hxq_query_add(q, "t", lit(q, 3));
        s = hxq_doc_update(d, "c", "12", 2, q, HXQ_UPDATE_UPSERT, &one_ch);
        HXCHECK_EQ_INT(one_ch, s == HXQ_OK);
    }
    HXCHECK(s == HXQ_OK || s == HXQ_E_NOMEM);
    over &= c.failures == 0;
    c.fail_after = -1;
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXCHECK_EQ_STR(get(d, "12"), s == HXQ_OK
                                     ? "{\"t\":[3],\"u\":{\"v\":\"some new text\"}}" : "(none)");
    if (s != HXQ_OK)
        HXCHECK_EQ_UINT(log_size(db), size);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_INT(c.live, 0);
    HXCHECK_EQ_UINT(c.bytes, 0);
    return over;
}

/* One document's update too (it computes the operands itself). */
HXTEST(one_document_with_allocations_failing)
{
    long fail;
    int over = 0;
    for (fail = 0; !over; fail++) {
        counting c;
        hxq_allocator a = counting_allocator(&c, -1);
        hxq_options o;
        hxq_db *db = NULL;
        hxq_docs *d = NULL;
        hxq_query *q;
        int changed = 7;
        hxq_status s;
        hxq_options_init(&o);
        o.flags = HXQ_OPEN_RAM;
        o.alloc = &a;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
        put(d, "a", "{\"t\":[1,3,8]}");
        q = query(d);
        hxq_query_pull(q, "t", hxq_q_cmpx(q, hxq_x_path(q, "@"), HXQ_GT,
                                          hxq_x_arith(q, HXQ_ADD, lit(q, 1), lit(q, 1))));
        hxq_query_set(q, "n", hxq_x_path(q, "t"));
        c.calls = 0;
        c.fail_after = fail;
        s = hxq_doc_update(d, "c", "a", 1, q, 0, &changed);
        over = c.failures == 0;
        c.fail_after = -1;
        HXCHECK_EQ_INT(s, over ? HXQ_OK : HXQ_E_NOMEM);
        HXCHECK_EQ_INT(changed, over);
        HXCHECK_EQ_STR(get(d, "a"), over ? "{\"n\":[1,3,8],\"t\":[1]}" : "{\"t\":[1,3,8]}");
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
        HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
        hxq_close(db);
        HXCHECK_EQ_INT(c.live, 0);
    }
    HXCHECK(fail > 4);
}

HXTEST(allocation_failure_at_every_step, .timeout_ms = 120000)
{
    int once, in_txn;
    for (in_txn = 0; in_txn < 2; in_txn++)
        for (once = 0; once < 2; once++) {
            long fail;
            for (fail = 0; fail < 5000 && !script(fail, once, in_txn); fail++)
                ;
            HXCHECK(fail < 5000);
            hxtests_note("%s, %s: %ld allocation points", in_txn ? "in a transaction" : "alone",
                         once ? "once" : "from there on", fail);
        }
    hxtests_note("%d transactions failed", failed_txns);
    HXCHECK(failed_txns > 5);
}

HXTESTS_MAIN()
