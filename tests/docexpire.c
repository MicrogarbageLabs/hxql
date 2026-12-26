/*
 * docexpire: document expiry (format 8.0, milestone 47). A model of
 * documents with expiries and a test clock moved both ways, through random
 * puts (a third expiring, some already past), number-id inserts, deletes,
 * index declarations and drops, transactions (some rolled back), stepped
 * and whole compactions and reopens: every get, expiry, scan and random
 * query (tests/query_model.h, which learns expiry) hides exactly the
 * expired documents, on an index or not, while counts and indexes hold
 * them (an index must be the build's, expired documents and all); a
 * document snapshot held over rounds agrees with its moment. A reference
 * database without a clock, written the same, gives the canonical bytes.
 * Purge steps of random budgets (milestone 48) run between the writes,
 * and between a compaction's steps: the model learns which expired
 * documents went, none other may, and after a whole pass all have.
 * Then: the rules, the key purge leaving documents alone, a compaction
 * keeping them, saved and kept indexes holding them, a shared reader, and
 * every allocation failing in expiring writes; and a purge pass deleting
 * them through the layer, readers (shared, a replica, a snapshot)
 * following it, automatic purging, and every allocation failing in purge
 * steps.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "hxq_doc.h"
#include "hxq_doc_internal.h"
#include "test_alloc.h"
#include "query_model.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NIXP 3
#define NE 64 /* "e": number-id inserts */

static const char *const ixpaths[NIXP] = { "a", "b", "n.x" };

static char path_buf[1024];

static const char *test_path(const char *name)
{
    snprintf(path_buf, sizeof path_buf, "%s/%s", hxtests_dir(), name);
    remove(path_buf);
    return path_buf;
}

static hxq_status open_both(const char *p, uint32_t flags, int clock, uint32_t compress,
                            const hxq_allocator *a, hxq_db **db, hxq_docs **d)
{
    hxq_options o;
    hxq_status s;
    hxq_options_init(&o);
    o.flags = flags;
    o.alloc = a;
    o.compress_min = compress;
    if (clock)
        o.clock = qm_clock;
    s = hxq_open(p, &o, db);
    if (s != HXQ_OK)
        return s;
    s = hxq_docs_open(*db, d);
    if (s != HXQ_OK)
        hxq_close(*db);
    return s;
}

static void close_both(hxq_db *db, hxq_docs *d)
{
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

/* ---- the model --------------------------------------------------------------------- */

typedef struct world
{
    mdoc r[NDOC];      /* "r": dead, absent (expired ones are there) */
    int nix, ix[NIXP]; /* "r"'s indexes, in declaration order */
    int ne;            /* "e": ne inserted, with ids eid[] */
    uint64_t eid[NE];
    int edead[NE];
    uint64_t eexp[NE];
} world;

static void world_init(world *w)
{
    int i;
    memset(w, 0, sizeof *w);
    for (i = 0; i < NDOC; i++) {
        mdoc *m = &w->r[i];
        if (i % 3 == 0) {
            hxq_doc_id((uint64_t)(i + 1) * 7919, m->id);
            m->idlen = 8;
        } else {
            m->idlen = (uint32_t)snprintf((char *)m->id, sizeof m->id, "d%03d", i);
        }
        m->dead = 1;
    }
}

/* Records "r" holds: written and not deleted, expired or not. */
static int r_records(const world *w)
{
    int i, n = 0;
    for (i = 0; i < NDOC; i++)
        n += !w->r[i].dead;
    return n;
}

static int e_live(const world *w, int i)
{
    return !w->edead[i] && !(w->eexp[i] && qm_now >= w->eexp[i]);
}

/* An expiry, a third of the time: before the clock, or after (it runs from
 * 0 to 400). */
static uint64_t some_expiry(void)
{
    return rnd() % 3 == 0 ? 1 + rnd() % 400 : 0;
}

/* ---- checks ------------------------------------------------------------------------ */

static int hidden_gets, queries_on_index;

static int id_cmp(const mdoc *a, const mdoc *b)
{
    uint32_t n = a->idlen < b->idlen ? a->idlen : b->idlen;
    int c = memcmp(a->id, b->id, n);
    return c ? c : (a->idlen < b->idlen ? -1 : a->idlen > b->idlen);
}

/* The ids a cursor gives, as the model's show_list does (or sorted). */
static const char *drain(hxq_cursor *cur, int sort)
{
    static char out[8200];
    static char ids[NDOC + NE][24];
    const void *id, *doc;
    uint32_t idlen;
    size_t len, n = 0, i, at = 0;
    hxq_status s;
    while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
        HXREQUIRE(n < NDOC + NE);
        show_id((const uint8_t *)id, idlen, ids[n++], 24);
    }
    HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
    hxq_cursor_close(cur);
    if (sort)
        qsort(ids, n, 24, show_cmp);
    out[0] = 0;
    for (i = 0; i < n; i++)
        at += (size_t)snprintf(out + at, sizeof out - at, "%s%s", i ? "," : "", ids[i]);
    return out;
}

/* nq random queries against the model (on d, or the snapshot ds), some in
 * the QL. */
static void check_queries(hxq_docs *d, hxq_dsnap *ds, const world *w, int nq)
{
    static char want[8200], text[16384];
    int t;
    for (t = 0; t < nq; t++) {
        hxq_query *q = NULL;
        hxq_cursor *cur = NULL;
        hxq_qn f;
        int m, i, has_limit = 0, mode = 0;
        uint64_t limit = 0, offset = 0;
        HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
        nmn = 0;
        nmx = 0;
        nbind = 0;
        f = gen_filter(q, 3, &m);
        HXREQUIRE(f >= 0);
        HXREQUIRE_EQ_INT(hxq_query_where(q, f), HXQ_OK);
        for (i = 1; i <= nbind; i++)
            HXREQUIRE_EQ_INT(hxq_query_bind(q, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
        m_set(w->r, m, 0, want, sizeof want);
        HXREQUIRE_EQ_INT(ds ? hxq_dsnap_query_open(ds, "r", q, &cur)
                            : hxq_query_open(d, "r", q, &cur),
                         HXQ_OK);
        HXCHECK_EQ_STR(drain(cur, 1), want);
        nord = (int)(rnd() % 3);
        for (i = 0; i < nord; i++) {
            ord_path[i] = (int)(rnd() % NPATH);
            ord_desc[i] = (int)(rnd() % 2);
            HXREQUIRE_EQ_INT(hxq_query_order(q, paths[ord_path[i]], ord_desc[i]), HXQ_OK);
        }
        if (nord && rnd() % 2) {
            has_limit = 1;
            limit = rnd() % 20;
            HXREQUIRE_EQ_INT(hxq_query_limit(q, limit), HXQ_OK);
        }
        if (nord && rnd() % 2) {
            offset = rnd() % 20;
            HXREQUIRE_EQ_INT(hxq_query_offset(q, offset), HXQ_OK);
        }
        if (nord) {
            const mdoc *l[NDOC];
            size_t n = 0, from, to;
            int k;
            for (k = 0; k < NDOC; k++)
                if (qm_live(&w->r[k]) && m_eval(m, &w->r[k]))
                    l[n++] = &w->r[k];
            qsort(l, n, sizeof *l, m_order);
            from = offset < n ? (size_t)offset : n;
            to = has_limit && limit < n - from ? from + (size_t)limit : n;
            show_list(l + from, to - from, want, sizeof want);
            HXREQUIRE_EQ_INT(ds ? hxq_dsnap_query_open(ds, "r", q, &cur)
                                : hxq_query_open(d, "r", q, &cur),
                             HXQ_OK);
            queries_on_index += hxq__cursor_plan(cur, &mode, NULL) != NULL;
            HXCHECK_EQ_STR(drain(cur, 0), want);
        }
        if (t % 3 == 0) { /* the same in the QL */
            size_t at = 0;
            hxq_query *q2 = NULL;
            render(m, text, sizeof text, &at);
            for (i = 0; i < nord; i++)
                at += (size_t)snprintf(text + at, sizeof text - at, "%s%s%s",
                                       i ? ", " : " order by ", paths[ord_path[i]],
                                       ord_desc[i] ? " desc" : "");
            if (has_limit)
                at += (size_t)snprintf(text + at, sizeof text - at, " limit %llu",
                                       (unsigned long long)limit);
            if (offset)
                at += (size_t)snprintf(text + at, sizeof text - at, " offset %llu",
                                       (unsigned long long)offset);
            HXREQUIRE_EQ_INT(hxq_query_parse(d, text, at, &q2, NULL, NULL), HXQ_OK);
            for (i = 1; i <= nbind; i++)
                HXREQUIRE_EQ_INT(hxq_query_bind(q2, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
            HXREQUIRE_EQ_INT(ds ? hxq_dsnap_query_open(ds, "r", q2, &cur)
                                : hxq_query_open(d, "r", q2, &cur),
                             HXQ_OK);
            if (nord) {
                const char *got = drain(cur, 0);
                HXCHECK_EQ_STR(got, want);
            } else {
                m_set(w->r, m, 0, want, sizeof want);
                HXCHECK_EQ_STR(drain(cur, 1), want);
            }
            HXCHECK_EQ_INT(hxq_query_free(q2), HXQ_OK);
        }
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    }
}

/* d (with ref, its reference without a clock) against the model: gets,
 * expiries, counts, scans, index declarations, built indexes (each the
 * build's), queries. */
static void check_world(hxq_docs *d, hxq_docs *ref, const world *w, int nq)
{
    uint64_t count = 0, at = 0;
    int k, n;
    const mdoc *l[NDOC];
    char want[8200];
    for (k = 0; k < NDOC; k++) {
        const mdoc *m = &w->r[k];
        void *got = NULL, *ref_doc = NULL;
        size_t gn = 0, rn = 0;
        hxq_status s = hxq_doc_get(d, "r", m->id, m->idlen, &got, &gn);
        if (!qm_live(m)) {
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
            HXREQUIRE_EQ_INT(hxq_doc_expires(d, "r", m->id, m->idlen, &at), HXQ_NOT_FOUND);
            hidden_gets += !m->dead;
            continue;
        }
        HXREQUIRE_EQ_INT(s, HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_doc_get(ref, "r", m->id, m->idlen, &ref_doc, &rn), HXQ_OK);
        HXREQUIRE(gn == rn && memcmp(got, ref_doc, gn) == 0);
        hxq_doc_free(d, got);
        hxq_doc_free(ref, ref_doc);
        HXREQUIRE_EQ_INT(hxq_doc_expires(d, "r", m->id, m->idlen, &at), HXQ_OK);
        HXREQUIRE_EQ_UINT(at, m->exp);
    }
    /* the count holds the expired ones too */
    n = r_records(w);
    if (n == 0 && w->nix == 0) {
        HXREQUIRE_EQ_INT(hxq_coll_info(d, "r", &count), HXQ_NOT_FOUND);
    } else {
        HXREQUIRE_EQ_INT(hxq_coll_info(d, "r", &count), HXQ_OK);
        HXREQUIRE_EQ_UINT(count, (uint64_t)n);
    }
    /* the scan: the live ones */
    if (n || w->nix) {
        hxq_cursor *cur = NULL;
        size_t c = 0, i, ap = 0;
        for (k = 0; k < NDOC; k++)
            if (qm_live(&w->r[k]))
                l[c++] = &w->r[k];
        want[0] = 0;
        {
            char ids[NDOC][24];
            for (i = 0; i < c; i++)
                show_id(l[i]->id, l[i]->idlen, ids[i], 24);
            qsort(ids, c, 24, show_cmp);
            for (i = 0; i < c; i++)
                ap += (size_t)snprintf(want + ap, sizeof want - ap, "%s%s", i ? "," : "", ids[i]);
        }
        HXREQUIRE_EQ_INT(hxq_doc_scan(d, "r", &cur), HXQ_OK);
        HXCHECK_EQ_STR(drain(cur, 1), want);
    }
    (void)id_cmp;
    /* "e": gets and the scan */
    if (w->ne) {
        int live = 0, records = 0;
        hxq_cursor *cur = NULL;
        for (k = 0; k < w->ne; k++) {
            uint8_t id[8];
            void *got = NULL;
            hxq_status s;
            if (!w->eid[k])
                continue;
            hxq_doc_id(w->eid[k], id);
            s = hxq_doc_get(d, "e", id, 8, &got, NULL);
            HXREQUIRE_EQ_INT(s, e_live(w, k) ? HXQ_OK : HXQ_NOT_FOUND);
            if (s == HXQ_OK)
                hxq_doc_free(d, got);
            live += e_live(w, k);
            records += !w->edead[k];
        }
        if (records) {
            HXREQUIRE_EQ_INT(hxq_coll_info(d, "e", &count), HXQ_OK);
            HXREQUIRE_EQ_UINT(count, (uint64_t)records);
            HXREQUIRE_EQ_INT(hxq_doc_scan(d, "e", &cur), HXQ_OK);
            {
                const char *got = drain(cur, 1);
                int commas = 0;
                for (k = 0; got[k]; k++)
                    commas += got[k] == ',';
                HXREQUIRE_EQ_INT(got[0] ? commas + 1 : 0, live);
            }
        }
    }
    /* index declarations, and every built index the build's */
    if (n || w->nix) {
        const char *path;
        uint32_t i, flags = 0;
        uint64_t entries = 0;
        for (i = 0; i < (uint32_t)w->nix; i++) {
            HXREQUIRE_EQ_INT(hxq_index_at(d, "r", i, &path), HXQ_OK);
            HXREQUIRE(strcmp(path, ixpaths[w->ix[i]]) == 0);
            HXREQUIRE_EQ_INT(hxq_index_state(d, "r", i, &flags, &entries), HXQ_OK);
            if (flags & HXQ_INDEX_BUILT) {
                HXREQUIRE_EQ_UINT(entries, (uint64_t)n); /* (expired ones too) */
                HXREQUIRE_EQ_INT(hxq_index_check(d, "r", i), HXQ_OK);
            }
        }
        HXREQUIRE_EQ_INT(hxq_index_at(d, "r", i, &path), HXQ_NOT_FOUND);
    }
    check_queries(d, NULL, w, nq);
}

/* The snapshot ds against w (its moment's model), by the clock now: gets,
 * the count, queries. */
static void check_snap(hxq_docs *d, hxq_dsnap *ds, const world *w)
{
    uint64_t count = 0;
    int k, n = r_records(w);
    for (k = 0; k < NDOC; k++) {
        const mdoc *m = &w->r[k];
        void *got = NULL;
        hxq_status s = hxq_dsnap_doc_get(ds, "r", m->id, m->idlen, &got, NULL);
        HXREQUIRE_EQ_INT(s, qm_live(m) ? HXQ_OK : HXQ_NOT_FOUND);
        if (s == HXQ_OK)
            hxq_doc_free(d, got);
    }
    if (n || w->nix) {
        HXREQUIRE_EQ_INT(hxq_dsnap_coll_info(ds, "r", &count), HXQ_OK);
        HXREQUIRE_EQ_UINT(count, (uint64_t)n);
        check_queries(d, ds, w, 6);
    }
}

/* ---- writes, on the database, its reference and the model ------------------------------- */

static void put_slot(hxq_docs *d, hxq_docs *ref, world *w, int i)
{
    mdoc m = w->r[i];
    wbuf b;
    qm_fill(&m);
    m.exp = some_expiry();
    m.dead = 0;
    qm_encode(&m, &b);
    if (m.exp)
        HXREQUIRE_EQ_INT(hxq_doc_put_expiring(d, "r", m.id, m.idlen, b.b, b.n, m.exp), HXQ_OK);
    else
        HXREQUIRE_EQ_INT(hxq_doc_put(d, "r", m.id, m.idlen, b.b, b.n), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_doc_put(ref, "r", m.id, m.idlen, b.b, b.n), HXQ_OK);
    w->r[i] = m;
}

static void write_one(hxq_docs *d, hxq_docs *ref, world *w)
{
    uint32_t k = rnd() % 100;
    if (k < 50) {
        put_slot(d, ref, w, (int)(rnd() % NDOC));
    } else if (k < 58) { /* delete: expired or not, it was there */
        int i = (int)(rnd() % NDOC);
        hxq_status s = hxq_doc_delete(d, "r", w->r[i].id, w->r[i].idlen);
        HXREQUIRE_EQ_INT(s, w->r[i].dead ? HXQ_NOT_FOUND : HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_doc_delete(ref, "r", w->r[i].id, w->r[i].idlen), s);
        w->r[i].dead = 1;
    } else if (k < 66 && w->ne < NE) { /* insert into "e" */
        uint64_t exp = some_expiry(), id = 0;
        char j[32];
        sprintf(j, "{\"n\":%d}", w->ne);
        if (exp)
            HXREQUIRE_EQ_INT(hxq_doc_insert_json_expiring(d, "e", j, strlen(j), exp, &id, NULL),
                             HXQ_OK);
        else
            HXREQUIRE_EQ_INT(hxq_doc_insert_json(d, "e", j, strlen(j), &id, NULL), HXQ_OK);
        {
            int i; /* an id given again (its collection went with its last
                      document): the old entry is gone for good */
            for (i = 0; i < w->ne; i++)
                if (w->eid[i] == id) {
                    HXREQUIRE(w->edead[i]);
                    w->eid[i] = 0;
                }
        }
        w->eid[w->ne] = id;
        w->eexp[w->ne] = exp;
        w->edead[w->ne++] = 0;
    } else if (k < 70 && w->ne) { /* delete from "e" */
        int i = (int)(rnd() % (uint32_t)w->ne);
        uint8_t id[8];
        if (!w->eid[i])
            return;
        hxq_doc_id(w->eid[i], id);
        HXREQUIRE_EQ_INT(hxq_doc_delete(d, "e", id, 8), w->edead[i] ? HXQ_NOT_FOUND : HXQ_OK);
        w->edead[i] = 1;
    } else if (k < 74 && w->nix < NIXP) { /* declare an index */
        int p = (int)(rnd() % NIXP), i;
        for (i = 0; i < w->nix; i++)
            if (w->ix[i] == p)
                break;
        HXREQUIRE_EQ_INT(hxq_index_create(d, "r", ixpaths[p]), HXQ_OK);
        if (i == w->nix)
            w->ix[w->nix++] = p;
    } else if (k < 76 && w->nix) { /* drop one */
        int i = (int)(rnd() % (uint32_t)w->nix);
        HXREQUIRE_EQ_INT(hxq_index_drop(d, "r", ixpaths[w->ix[i]]), HXQ_OK);
        memmove(w->ix + i, w->ix + i + 1, (size_t)(w->nix - i - 1) * sizeof *w->ix);
        w->nix--;
    } else {
        qm_now = rnd() % 400; /* the clock moves, either way */
    }
}

/* ---- purging ------------------------------------------------------------------------- */

static int purged_docs;

/* Is the document's record gone from the store (expired or not)? */
static int doc_gone(hxq_db *db, const char *coll, const uint8_t *id, uint32_t idlen)
{
    uint8_t key[300];
    size_t n = strlen(coll);
    hxq_status s;
    key[0] = 0;
    key[1] = 'd';
    memcpy(key + 2, coll, n);
    key[2 + n] = 0;
    memcpy(key + 3 + n, id, idlen);
    s = hxq__db_offset(db, key, (uint32_t)(3 + n + idlen), NULL);
    HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
    return s == HXQ_NOT_FOUND;
}

/* After a purge step that purged n: the model follows, learning which
 * expired documents went (none other may: check_world's gets), and they
 * are n. whole: a whole pass from the log's start, so every one went. */
static void follow_purge(hxq_db *db, hxq_docs *ref, world *w, uint64_t n, int whole)
{
    uint64_t gone = 0;
    int k;
    for (k = 0; k < NDOC; k++) {
        mdoc *m = &w->r[k];
        if (m->dead || !m->exp || qm_now < m->exp)
            continue;
        if (doc_gone(db, "r", m->id, m->idlen)) {
            m->dead = 1;
            HXREQUIRE_EQ_INT(hxq_doc_delete(ref, "r", m->id, m->idlen), HXQ_OK);
            gone++;
        } else {
            HXCHECK(!whole);
        }
    }
    for (k = 0; k < w->ne; k++) {
        uint8_t id[8];
        if (!w->eid[k] || w->edead[k] || e_live(w, k))
            continue;
        hxq_doc_id(w->eid[k], id);
        if (doc_gone(db, "e", id, 8)) {
            w->edead[k] = 1;
            gone++;
        } else {
            HXCHECK(!whole);
        }
    }
    HXCHECK_EQ_UINT(gone, n);
    purged_docs += (int)gone;
}

/* A purge step of a random budget, or (whole) steps to a pass's end and a
 * whole pass after it. */
static void purge_some(hxq_db *db, hxq_docs *d, hxq_docs *ref, world *w, int whole)
{
    uint64_t n = 0, all = 0;
    int done = 0, passes = 0;
    hxq_stats a, b;
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &a), HXQ_OK);
    if (!whole) {
        HXREQUIRE_EQ_INT(hxq_docs_purge_step(d, 1 + rnd() % 3000, &n, &done), HXQ_OK);
        follow_purge(db, ref, w, n, 0);
        all = n;
    } else {
        while (passes < 2) {
            HXREQUIRE_EQ_INT(hxq_docs_purge_step(d, 1 + rnd() % 3000, &n, &done), HXQ_OK);
            all += n;
            passes += done;
        }
        follow_purge(db, ref, w, all, 1);
    }
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &b), HXQ_OK);
    HXCHECK_EQ_UINT(b.purged - a.purged, all);
}

/* ---- the random runs ------------------------------------------------------------------ */

static void random_run(uint32_t seed, uint32_t compress, int *compactions, int *snaps_checked)
{
    static world w, at_begin, at_snap;
    const char *p = test_path("docexpire1.db");
    char pb[1024];
    hxq_db *db = NULL, *rdb = NULL;
    hxq_docs *d = NULL, *ref = NULL;
    hxq_dsnap *ds = NULL;
    int step, in_txn = 0;
    hxq_stats st;
    hxq_options ro;

    strcpy(pb, p);
    rng = seed;
    qm_now = 200;
    world_init(&w);
    HXREQUIRE_EQ_INT(open_both(pb, HXQ_OPEN_CREATE, 1, compress, NULL, &db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    HXCHECK_EQ_UINT(st.format_major, 8);
    hxq_options_init(&ro);
    ro.flags = HXQ_OPEN_RAM;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &ro, &rdb), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(rdb, &ref), HXQ_OK);
    for (step = 0; step < 900; step++) {
        uint32_t k = rnd() % 100;
        if (k < 80) {
            write_one(d, ref, &w);
        } else if (k < 84 && !in_txn) {
            HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_docs_begin(ref), HXQ_OK);
            at_begin = w;
            in_txn = 1;
        } else if (k < 88 && in_txn) {
            if (k % 2) {
                HXREQUIRE_EQ_INT(hxq_docs_commit(d), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_docs_commit(ref), HXQ_OK);
            } else {
                HXREQUIRE_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_docs_rollback(ref), HXQ_OK);
                {
                    uint64_t now = qm_now; /* (the clock is not the store's) */
                    w = at_begin;
                    qm_now = now;
                }
            }
            in_txn = 0;
        } else if (k < 91 && !in_txn && !ds) { /* compaction: whole, or in steps */
            if (rnd() % 2) {
                HXREQUIRE_EQ_INT(hxq_docs_compact(d), HXQ_OK);
            } else {
                int done = 0;
                HXREQUIRE_EQ_INT(hxq_docs_compact_begin(d), HXQ_OK);
                while (!done) {
                    HXREQUIRE_EQ_INT(hxq_docs_compact_step(d, 64 + rnd() % 2048, &done),
                                     HXQ_OK);
                    if (!done && rnd() % 2)
                        write_one(d, ref, &w);
                    if (!done && rnd() % 4 == 0)
                        purge_some(db, d, ref, &w, 0); /* between its steps too */
                }
            }
            (*compactions)++;
        } else if (k < 93 && !in_txn && !ds) { /* reopened, from a checkpoint or not */
            if (rnd() % 2)
                HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
            close_both(db, d);
            HXREQUIRE_EQ_INT(open_both(pb, 0, 1, compress, NULL, &db, &d), HXQ_OK);
        } else if (k < 95 && !in_txn) { /* a snapshot: taken, or checked and let go */
            if (!ds) {
                HXREQUIRE_EQ_INT(hxq_docs_snapshot(d, &ds), HXQ_OK);
                at_snap = w;
            } else {
                at_snap.ne = 0; /* (not checked: the model of "e" is the database's) */
                check_snap(d, ds, &at_snap);
                (*snaps_checked)++;
                if (rnd() % 2) {
                    HXREQUIRE_EQ_INT(hxq_dsnap_close(ds), HXQ_OK);
                    ds = NULL;
                }
            }
        } else if (k < 97 && w.nix && !in_txn) {
            HXREQUIRE_EQ_INT(hxq_index_build(d, "r"), HXQ_OK); /* queries on them */
        } else if (!in_txn) { /* purging: a step, or whole passes */
            purge_some(db, d, ref, &w, k == 99 && rnd() % 2);
        } else {
            uint64_t n = 0;
            HXCHECK_EQ_INT(hxq_docs_purge_step(d, 100, &n, NULL), HXQ_E_BUSY);
        }
        if (step % 25 == 24)
            check_world(d, ref, &w, 12);
    }
    if (ds)
        HXREQUIRE_EQ_INT(hxq_dsnap_close(ds), HXQ_OK);
    if (in_txn) {
        HXREQUIRE_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_rollback(ref), HXQ_OK);
        w = at_begin;
    }
    check_world(d, ref, &w, 12);
    close_both(db, d);
    close_both(rdb, ref);
}

HXTEST(documents_expire_against_a_model, .timeout_ms = 300000)
{
    int compactions = 0, snaps = 0;
    uint32_t seed;
    for (seed = 1; seed <= 4; seed++)
        random_run(seed * 2654435761u, seed % 2 ? 0 : 16, &compactions, &snaps);
    hxtests_note("%d gets of expired documents hidden, %d queries in an index's order, "
                 "%d compactions, %d snapshot checks, %d documents purged",
                 hidden_gets, queries_on_index, compactions, snaps, purged_docs);
    HXCHECK(hidden_gets > 500 && queries_on_index > 50 && compactions > 20 && snaps > 20 &&
            purged_docs > 100);
}

/* ---- the rules ------------------------------------------------------------------------- */

HXTEST(rules)
{
    const char *p = test_path("docexpire2.db");
    char pb[1024];
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    uint64_t at = 9, id = 0, count = 0;
    hxq_stats st;
    strcpy(pb, p);
    /* no clock: nothing would ever expire */
    HXREQUIRE_EQ_INT(open_both(pb, HXQ_OPEN_CREATE, 0, 0, NULL, &db, &d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_doc_put_json_expiring(d, "c", "a", 1, "{}", 2, 5, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_doc_put_expiring(d, "c", "a", 1, "\xa0", 1, 5), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_doc_insert_expiring(d, "c", "\xa0", 1, 5, &id), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_doc_insert_json_expiring(d, "c", "{}", 2, 5, &id, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_doc_put_json_expiring(d, "c", "a", 1, "{}", 2, 0, NULL), HXQ_OK); /* 0 */
    HXCHECK_EQ_INT(hxq_doc_expires(d, "c", "a", 1, &at), HXQ_OK);
    HXCHECK_EQ_UINT(at, 0);
    close_both(db, d);
    /* a 4.1 database, opened with a clock: not until a compaction */
    qm_now = 100;
    HXREQUIRE_EQ_INT(open_both(pb, 0, 1, 0, NULL, &db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    HXCHECK_EQ_UINT(st.format_major, 4);
    HXCHECK_EQ_INT(hxq_doc_put_json_expiring(d, "c", "b", 1, "{}", 2, 500, NULL), HXQ_E_FORMAT);
    HXCHECK_EQ_INT(hxq_doc_insert_json_expiring(d, "c", "{}", 2, 500, &id, NULL), HXQ_E_FORMAT);
    HXREQUIRE_EQ_INT(hxq_docs_compact(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    HXCHECK_EQ_UINT(st.format_major, 8);
    HXCHECK_EQ_INT(hxq_doc_put_json_expiring(d, "c", "b", 1, "{\"v\":1}", 7, 500, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_doc_expires(d, "c", "b", 1, &at), HXQ_OK);
    HXCHECK_EQ_UINT(at, 500);
    /* a 7.0 database (keys may expire there, documents not) */
    {
        const char *p7 = test_path("docexpire2b.db");
        char pb7[1024];
        hxq_db *db7 = NULL;
        hxq_docs *d7 = NULL;
        strcpy(pb7, p7);
        HXREQUIRE_EQ_INT(open_both(pb7, HXQ_OPEN_CREATE | HXQ_OPEN_SAVE_INDEXES, 0, 0, NULL,
                                   &db7, &d7),
                         HXQ_OK);
        close_both(db7, d7);
        HXREQUIRE_EQ_INT(open_both(pb7, 0, 1, 0, NULL, &db7, &d7), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_get_stats(db7, &st), HXQ_OK);
        HXCHECK_EQ_UINT(st.format_major, 7);
        HXCHECK_EQ_INT(hxq_put_expiring(db7, "k", 1, "v", 1, 500), HXQ_OK);
        HXCHECK_EQ_INT(hxq_doc_put_json_expiring(d7, "c", "b", 1, "{}", 2, 500, NULL),
                       HXQ_E_FORMAT);
        HXREQUIRE_EQ_INT(hxq_docs_compact(d7), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_get_stats(db7, &st), HXQ_OK);
        HXCHECK_EQ_UINT(st.format_major, 8);
        HXCHECK_EQ_INT(hxq_doc_put_json_expiring(d7, "c", "b", 1, "{}", 2, 500, NULL), HXQ_OK);
        close_both(db7, d7);
    }
    /* arguments */
    HXCHECK_EQ_INT(hxq_doc_expires(NULL, "c", "b", 1, &at), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_doc_expires(d, "c", "b", 1, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_doc_expires(d, "nope", "b", 1, &at), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_doc_expires(d, "c", "z", 1, &at), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_doc_put_expiring(NULL, "c", "a", 1, "\xa0", 1, 5), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_doc_put_json_expiring(d, "c", "a", 1, "[]", 2, 5, NULL), HXQ_E_INVALID);
    /* expired: hidden; counted until purged; an overwrite or a delete
     * takes its record, as it was there */
    HXCHECK_EQ_INT(hxq_doc_put_json_expiring(d, "c", "e", 1, "{\"v\":2}", 7, 150, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_coll_info(d, "c", &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 3);
    qm_now = 150;
    HXCHECK_EQ_INT(hxq_doc_get_json(d, "c", "e", 1, NULL, NULL), HXQ_E_INVALID);
    {
        char *j = NULL;
        HXCHECK_EQ_INT(hxq_doc_get_json(d, "c", "e", 1, &j, NULL), HXQ_NOT_FOUND);
        HXCHECK_EQ_INT(hxq_doc_expires(d, "c", "e", 1, &at), HXQ_NOT_FOUND);
        HXCHECK_EQ_INT(hxq_coll_info(d, "c", &count), HXQ_OK);
        HXCHECK_EQ_UINT(count, 3);
        qm_now = 149; /* back: there again */
        HXCHECK_EQ_INT(hxq_doc_get_json(d, "c", "e", 1, &j, NULL), HXQ_OK);
        HXCHECK_EQ_STR(j, "{\"v\":2}");
        hxq_doc_free(d, j);
        qm_now = 150;
    }
    HXCHECK_EQ_INT(hxq_doc_put_json(d, "c", "e", 1, "{\"v\":3}", 7, NULL), HXQ_OK); /* plain */
    HXCHECK_EQ_INT(hxq_coll_info(d, "c", &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 3);
    HXCHECK_EQ_INT(hxq_doc_expires(d, "c", "e", 1, &at), HXQ_OK);
    HXCHECK_EQ_UINT(at, 0); /* never, now */
    HXCHECK_EQ_INT(hxq_doc_put_json_expiring(d, "c", "f", 1, "{}", 2, 10, NULL), HXQ_OK); /* past */
    HXCHECK_EQ_INT(hxq_coll_info(d, "c", &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 4);
    HXCHECK_EQ_INT(hxq_doc_delete(d, "c", "f", 1), HXQ_OK); /* its record */
    HXCHECK_EQ_INT(hxq_doc_delete(d, "c", "f", 1), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_coll_info(d, "c", &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 3);
    /* number ids: an expired one is not given again */
    HXCHECK_EQ_INT(hxq_doc_insert_json_expiring(d, "n", "{}", 2, 120, &id, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(id, 1);
    HXCHECK_EQ_INT(hxq_doc_insert_json(d, "n", "{}", 2, &id, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(id, 2);
    /* a dropped collection takes its expired documents too */
    HXCHECK_EQ_INT(hxq_coll_drop(d, "n"), HXQ_OK);
    qm_now = 0;
    HXCHECK_EQ_INT(hxq_coll_info(d, "n", &count), HXQ_NOT_FOUND);
    {
        uint8_t one[8];
        void *doc = NULL;
        hxq_doc_id(1, one);
        HXCHECK_EQ_INT(hxq_doc_get(d, "n", one, 8, &doc, NULL), HXQ_NOT_FOUND);
        /* made again: nothing of the old one is left in it */
        HXCHECK_EQ_INT(hxq_doc_put_json(d, "n", "z", 1, "{}", 2, NULL), HXQ_OK);
        HXCHECK_EQ_INT(hxq_doc_get(d, "n", one, 8, &doc, NULL), HXQ_NOT_FOUND);
        HXCHECK_EQ_INT(hxq_coll_info(d, "n", &count), HXQ_OK);
        HXCHECK_EQ_UINT(count, 1);
        HXCHECK_EQ_INT(hxq_coll_drop(d, "n"), HXQ_OK);
    }
    close_both(db, d);
    /* the documents' count after a full read (no checkpoint): the same */
    {
        hxq_options o;
        hxq_options_init(&o);
        o.flags = HXQ_OPEN_CHECK_ALL;
        o.clock = qm_clock;
        qm_now = 1000;
        HXREQUIRE_EQ_INT(hxq_open(pb, &o, &db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
        HXCHECK_EQ_INT(hxq_coll_info(d, "c", &count), HXQ_OK);
        HXCHECK_EQ_UINT(count, 3);
        close_both(db, d);
    }
}

/* hxq_purge_step leaves documents to the documents layer, and a compaction
 * keeps them (a whole one and its copy's checkpoint), while both remove
 * expired plain keys. */
HXTEST(key_purge_and_compaction_keep_documents)
{
    const char *p = test_path("docexpire3.db");
    char pb[1024];
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    uint64_t purged = 0, count = 0;
    int done = 0, i;
    strcpy(pb, p);
    qm_now = 10;
    HXREQUIRE_EQ_INT(open_both(pb, HXQ_OPEN_CREATE, 1, 0, NULL, &db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    for (i = 0; i < 20; i++) {
        char id[16], j[32];
        sprintf(id, "x%d", i);
        sprintf(j, "{\"n\":%d}", i);
        HXREQUIRE_EQ_INT(hxq_doc_put_json_expiring(d, "c", id, (uint32_t)strlen(id), j,
                                                   strlen(j), i % 2 ? 50 : 0, NULL),
                         HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_put_expiring(db, id, (uint32_t)strlen(id), "v", 1,
                                          i % 2 ? 50 : 0),
                         HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
    qm_now = 60;
    while (!done)
        HXREQUIRE_EQ_INT(hxq_purge_step(db, 4096, &purged, &done), HXQ_OK);
    HXCHECK_EQ_INT(hxq_exists(db, "x1", 2), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_coll_info(d, "c", &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 20); /* the documents are still there */
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_compact(d), HXQ_OK);
    HXCHECK_EQ_UINT(hxq_count(db), 10 + 20 + 1); /* plain keys, documents, metadata */
    HXCHECK_EQ_INT(hxq_coll_info(d, "c", &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 20);
    {
        uint32_t flags = 0;
        uint64_t entries = 0;
        HXCHECK_EQ_INT(hxq_index_state(d, "c", 0, &flags, &entries), HXQ_OK);
        HXCHECK(flags & HXQ_INDEX_BUILT); /* kept (mapped), expired entries too */
        HXCHECK_EQ_UINT(entries, 20);
        HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
    }
    {
        hxq_cursor *cur = NULL;
        hxq_query *q = NULL;
        HXREQUIRE_EQ_INT(hxq_query_parse(d, "n >= 0 order by n", 17, &q, NULL, NULL), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_open(d, "c", q, &cur), HXQ_OK);
        HXCHECK_EQ_STR(drain(cur, 0), "x0,x2,x4,x6,x8,x10,x12,x14,x16,x18");
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    }
    close_both(db, d);
    /* the copy's checkpoint: the same collections and saved indexes */
    HXREQUIRE_EQ_INT(open_both(pb, HXQ_OPEN_READONLY, 1, 0, NULL, &db, &d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_coll_info(d, "c", &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 20);
    {
        uint32_t flags = 0;
        uint64_t entries = 0;
        HXCHECK_EQ_INT(hxq_index_state(d, "c", 0, &flags, &entries), HXQ_OK);
        HXCHECK(flags & HXQ_INDEX_LOADED);
        HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
    }
    qm_now = 0; /* back before they expired: all there */
    {
        hxq_cursor *cur = NULL;
        HXREQUIRE_EQ_INT(hxq_doc_scan(d, "c", &cur), HXQ_OK);
        {
            const char *got = drain(cur, 1);
            int commas = 0;
            for (i = 0; got[i]; i++)
                commas += got[i] == ',';
            HXCHECK_EQ_INT(commas, 19);
        }
    }
    close_both(db, d);
}

/* A document snapshot's copy keeps the expired documents too: its
 * checkpoint's counts are the snapshot's, and back before they expired the
 * copy has them all. */
HXTEST(a_snapshot_copy_keeps_them)
{
    hxq_options o;
    hxq_db *db = NULL, *cdb = NULL;
    hxq_docs *d = NULL, *cd = NULL;
    hxq_dsnap *ds = NULL;
    hxq_storage dst;
    uint64_t count = 0;
    int i;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.clock = qm_clock;
    qm_now = 10;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    for (i = 0; i < 12; i++) {
        char id[16], j[32];
        sprintf(id, "s%d", i);
        sprintf(j, "{\"n\":%d}", i);
        HXREQUIRE_EQ_INT(hxq_doc_put_json_expiring(d, "c", id, (uint32_t)strlen(id), j,
                                                   strlen(j), i % 3 ? 0 : 20, NULL),
                         HXQ_OK);
    }
    qm_now = 30; /* four have expired */
    HXREQUIRE_EQ_INT(hxq_docs_snapshot(d, &ds), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &dst), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_dsnap_copy_to(ds, &dst), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_dsnap_close(ds), HXQ_OK);
    o.flags = 0;
    o.storage = &dst;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &cdb), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(cdb, &cd), HXQ_OK);
    HXCHECK_EQ_INT(hxq_coll_info(cd, "c", &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 12);
    {
        hxq_cursor *cur = NULL;
        HXREQUIRE_EQ_INT(hxq_doc_scan(cd, "c", &cur), HXQ_OK);
        HXCHECK_EQ_STR(drain(cur, 1), "s1,s10,s11,s2,s4,s5,s7,s8");
        qm_now = 0;
        HXREQUIRE_EQ_INT(hxq_doc_scan(cd, "c", &cur), HXQ_OK);
        HXCHECK_EQ_STR(drain(cur, 1), "s0,s1,s10,s11,s2,s3,s4,s5,s6,s7,s8,s9");
    }
    close_both(cdb, cd);
    close_both(db, d);
}

/* A shared reader hides what the writer's clock hides, by its own clock;
 * its refresh follows expiring writes. */
HXTEST(a_shared_reader_hides_them)
{
    const char *p = test_path("docexpire4.db");
    char pb[1024];
    hxq_db *wdb = NULL, *rdb = NULL;
    hxq_docs *w = NULL, *r = NULL;
    char *j = NULL;
    uint64_t at = 0;
    strcpy(pb, p);
    qm_now = 10;
    HXREQUIRE_EQ_INT(open_both(pb, HXQ_OPEN_CREATE, 1, 0, NULL, &wdb, &w), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_doc_put_json_expiring(w, "c", "a", 1, "{\"v\":1}", 7, 20, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(wdb), HXQ_OK);
    HXREQUIRE_EQ_INT(open_both(pb, HXQ_OPEN_SHARED, 1, 0, NULL, &rdb, &r), HXQ_OK);
    HXCHECK_EQ_INT(hxq_doc_get_json(r, "c", "a", 1, &j, NULL), HXQ_OK);
    hxq_doc_free(r, j);
    HXREQUIRE_EQ_INT(hxq_doc_put_json_expiring(w, "c", "b", 1, "{\"v\":2}", 7, 30, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(wdb), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_refresh(r), HXQ_OK);
    HXCHECK_EQ_INT(hxq_doc_expires(r, "c", "b", 1, &at), HXQ_OK);
    HXCHECK_EQ_UINT(at, 30);
    qm_now = 25;
    HXCHECK_EQ_INT(hxq_doc_get_json(r, "c", "a", 1, &j, NULL), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_doc_get_json(r, "c", "b", 1, &j, NULL), HXQ_OK);
    hxq_doc_free(r, j);
    {
        hxq_cursor *cur = NULL;
        HXREQUIRE_EQ_INT(hxq_doc_scan(r, "c", &cur), HXQ_OK);
        HXCHECK_EQ_STR(drain(cur, 1), "b");
    }
    close_both(rdb, r);
    close_both(wdb, w);
}

/* ---- purging documents (milestone 48) ------------------------------------------------------ */

/* 30 documents in "c" (index n declared and built), every third expiring
 * at 50, and 10 plain keys, every other expiring at 50; the clock at 10. */
static void purge_fill(hxq_db *db, hxq_docs *d)
{
    int i;
    qm_now = 10;
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    for (i = 0; i < 30; i++) {
        char id[16], j[32];
        sprintf(id, "p%02d", i);
        sprintf(j, "{\"n\":%d}", i);
        HXREQUIRE_EQ_INT(hxq_doc_put_json_expiring(d, "c", id, 3, j, strlen(j),
                                                   i % 3 ? 0 : 50, NULL),
                         HXQ_OK);
    }
    for (i = 0; i < 10; i++) {
        char k[16];
        sprintf(k, "k%d", i);
        HXREQUIRE_EQ_INT(hxq_put_expiring(db, k, 2, "v", 1, i % 2 ? 50 : 0), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
}

/* The state after purge_fill and a whole pass at 60: 20 documents, every
 * index entry for entry the build's, 5 plain keys. */
static void purged_state(hxq_db *db, hxq_docs *d)
{
    uint64_t count = 0;
    uint32_t flags = 0;
    HXCHECK_EQ_INT(hxq_coll_info(d, "c", &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 20);
    HXCHECK_EQ_INT(hxq_index_state(d, "c", 0, &flags, &count), HXQ_OK);
    if (flags & HXQ_INDEX_BUILT) {
        HXCHECK_EQ_UINT(count, 20);
        HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
    }
    HXCHECK_EQ_UINT(hxq_count(db), 20 + 5 + 1); /* documents, keys, metadata */
    HXCHECK_EQ_INT(hxq_exists(db, "k1", 2), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_exists(db, "k0", 2), HXQ_OK);
    qm_now = 0; /* back before they expired: still gone */
    {
        hxq_cursor *cur = NULL;
        HXREQUIRE_EQ_INT(hxq_doc_scan(d, "c", &cur), HXQ_OK);
        HXCHECK_EQ_STR(drain(cur, 1), "p01,p02,p04,p05,p07,p08,p10,p11,p13,p14,p16,p17,p19,"
                                      "p20,p22,p23,p25,p26,p28,p29");
    }
    qm_now = 60;
}

/* A whole pass deletes every expired document through the layer (its
 * count, its index) and every expired key, counted together; the key
 * purge alone leaves the documents; the rules. */
HXTEST(a_purge_pass_deletes_them)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL, *d2 = NULL;
    hxq_cursor *cur = NULL;
    hxq_stats st;
    uint64_t n = 0, total = 0;
    int done = 0, steps = 0, passes;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.clock = qm_clock;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    purge_fill(db, d);
    /* nothing has expired yet */
    while (!done)
        HXREQUIRE_EQ_INT(hxq_docs_purge_step(d, 4096, &n, &done), HXQ_OK);
    HXCHECK_EQ_UINT(n, 0);
    qm_now = 60;
    /* the key purge: keys only */
    done = 0;
    while (!done) {
        HXREQUIRE_EQ_INT(hxq_purge_step(db, 4096, &n, &done), HXQ_OK);
        total += n;
    }
    HXCHECK_EQ_UINT(total, 5);
    HXCHECK_EQ_INT(hxq_coll_info(d, "c", &n), HXQ_OK);
    HXCHECK_EQ_UINT(n, 30);
    /* busy: a cursor, a transaction, another docs handle */
    HXREQUIRE_EQ_INT(hxq_doc_scan(d, "c", &cur), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_purge_step(d, 4096, &n, &done), HXQ_E_BUSY);
    hxq_cursor_close(cur);
    HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_purge_step(d, 4096, &n, &done), HXQ_E_BUSY);
    HXREQUIRE_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d2), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_purge_step(d, 4096, &n, &done), HXQ_E_BUSY);
    HXREQUIRE_EQ_INT(hxq_docs_close(d2), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_purge_step(d, 0, &n, &done), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_docs_purge_step(NULL, 10, &n, &done), HXQ_E_INVALID);
    /* the pass, in small steps */
    total = 0;
    done = 0;
    while (!done) {
        HXREQUIRE_EQ_INT(hxq_docs_purge_step(d, 40, &n, &done), HXQ_OK);
        total += n;
        steps++;
    }
    HXCHECK(steps > 10);
    /* (the pass under way began after the key purge's: a pass from the
     * start makes sure) */
    done = 0;
    while (!done) {
        HXREQUIRE_EQ_INT(hxq_docs_purge_step(d, 40, &n, &done), HXQ_OK);
        total += n;
    }
    HXCHECK_EQ_UINT(total, 10);
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    HXCHECK_EQ_UINT(st.purged, 15); /* keys and documents */
    purged_state(db, d);
    /* a collection with nothing left (and no index) is gone */
    HXREQUIRE_EQ_INT(hxq_doc_put_json_expiring(d, "t", "a", 1, "{}", 2, 70, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_doc_put_json_expiring(d, "t", "b", 1, "{}", 2, 70, NULL), HXQ_OK);
    qm_now = 70;
    for (passes = 0; passes < 2; passes += done)
        HXREQUIRE_EQ_INT(hxq_docs_purge_step(d, 4096, &n, &done), HXQ_OK);
    HXCHECK_EQ_INT(hxq_coll_info(d, "t", &n), HXQ_NOT_FOUND);
    {
        const char *name = NULL;
        HXCHECK_EQ_INT(hxq_coll_at(d, 1, &name, &n), HXQ_NOT_FOUND); /* "c" alone */
    }
    close_both(db, d);
    /* without a clock: nothing can expire */
    o.clock = NULL;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_purge_step(d, 4096, &n, &done), HXQ_E_INVALID);
    close_both(db, d);
}

/* A shared reader follows the purge's deletes (its counts and its
 * indexes, loaded from the checkpoint or built); a replica, its docs
 * opened after replicating, is the primary; a snapshot taken before the
 * purge still has what it had. */
HXTEST(readers_follow_a_purge)
{
    const char *p = test_path("docexpire5.db");
    char pb[1024];
    hxq_options o;
    hxq_db *db = NULL, *rdb = NULL, *rep = NULL;
    hxq_docs *d = NULL, *r = NULL, *rd = NULL;
    hxq_dsnap *ds = NULL;
    uint64_t n = 0;
    int done = 0;
    strcpy(pb, p);
    HXREQUIRE_EQ_INT(open_both(pb, HXQ_OPEN_CREATE, 1, 0, NULL, &db, &d), HXQ_OK);
    purge_fill(db, d);
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK); /* (the index saved: 8.0) */
    HXREQUIRE_EQ_INT(open_both(pb, HXQ_OPEN_SHARED, 1, 0, NULL, &rdb, &r), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_coll_info(r, "c", &n), HXQ_OK);
    HXCHECK_EQ_UINT(n, 30);
    HXREQUIRE_EQ_INT(hxq_docs_snapshot(d, &ds), HXQ_OK);
    qm_now = 60;
    while (!done)
        HXREQUIRE_EQ_INT(hxq_docs_purge_step(d, 4096, &n, &done), HXQ_OK);
    HXCHECK_EQ_UINT(n, 15);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    /* the snapshot: the 30, and at 0 all of them again */
    HXCHECK_EQ_INT(hxq_dsnap_coll_info(ds, "c", &n), HXQ_OK);
    HXCHECK_EQ_UINT(n, 30);
    qm_now = 0;
    {
        void *doc = NULL;
        HXCHECK_EQ_INT(hxq_dsnap_doc_get(ds, "c", "p00", 3, &doc, NULL), HXQ_OK);
        hxq_doc_free(d, doc);
        HXCHECK_EQ_INT(hxq_doc_get(d, "c", "p00", 3, &doc, NULL), HXQ_NOT_FOUND);
    }
    qm_now = 60;
    HXREQUIRE_EQ_INT(hxq_dsnap_close(ds), HXQ_OK);
    /* the reader */
    HXREQUIRE_EQ_INT(hxq_docs_refresh(r), HXQ_OK);
    purged_state(rdb, r);
    {
        uint32_t flags = 0;
        HXCHECK_EQ_INT(hxq_index_state(r, "c", 0, &flags, &n), HXQ_OK);
        HXCHECK(flags & HXQ_INDEX_BUILT); /* kept up to date through the deletes */
    }
    close_both(rdb, r);
    /* a replica */
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.clock = qm_clock; /* (expiring records need one) */
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &rep), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_replicate(db, rep, 0, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(rep, &rd), HXQ_OK);
    HXCHECK_EQ_INT(hxq_coll_info(rd, "c", &n), HXQ_OK);
    HXCHECK_EQ_UINT(n, 20);
    HXCHECK_EQ_UINT(hxq_count(rep), hxq_count(db) + 1); /* (and its position) */
    HXREQUIRE_EQ_INT(hxq_index_build(rd, "c"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_check(rd, "c", 0), HXQ_OK);
    close_both(rep, rd);
    /* reopened: the same */
    close_both(db, d);
    HXREQUIRE_EQ_INT(open_both(pb, 0, 1, 0, NULL, &db, &d), HXQ_OK);
    purged_state(db, d);
    close_both(db, d);
}

/* purge_step_bytes: readings that expire are purged as they go, by the
 * documents' own writes and by plain ones, the count staying small. */
HXTEST(automatic_purging)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    hxq_stats st;
    uint64_t count = 0, most = 0, id = 0;
    int i;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.clock = qm_clock;
    o.purge_step_bytes = 512;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "readings", "t"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_build(d, "readings"), HXQ_OK);
    for (i = 0; i < 3000; i++) {
        char j[48];
        qm_now = (uint64_t)i;
        sprintf(j, "{\"t\":%d,\"v\":%d}", i, i % 17);
        HXREQUIRE_EQ_INT(hxq_doc_insert_json_expiring(d, "readings", j, strlen(j),
                                                      qm_now + 50, &id, NULL),
                         HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_coll_info(d, "readings", &count), HXQ_OK);
        if (count > most)
            most = count;
    }
    /* (a pass is longer as the log grows: no compaction here) */
    hxtests_note("at most %llu readings held, of 3000 (50 live)", (unsigned long long)most);
    HXCHECK(most < 1000);
    HXCHECK_EQ_INT(hxq_index_check(d, "readings", 0), HXQ_OK);
    /* plain writes purge documents too */
    qm_now = 10000;
    for (i = 0; i < 5000 && count; i++) {
        HXREQUIRE_EQ_INT(hxq_put(db, "x", 1, "v", 1), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_coll_info(d, "readings", &count), HXQ_OK);
    }
    HXCHECK_EQ_UINT(count, 0); /* all gone (the collection stays: its index) */
    HXCHECK_EQ_INT(hxq_index_check(d, "readings", 0), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    HXCHECK_EQ_UINT(st.purged, 3000);
    /* not in a transaction (it waits for the commit's next write) */
    HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_doc_insert_json_expiring(d, "readings", "{}", 2, 10001, &id, NULL),
                     HXQ_OK);
    qm_now = 20000;
    HXREQUIRE_EQ_INT(hxq_doc_insert_json(d, "readings", "{}", 2, &id, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_commit(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_coll_info(d, "readings", &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 2);
    for (i = 1; i < 5000 && st.purged == 3000; i++) { /* later writes purge it */
        HXREQUIRE_EQ_INT(hxq_doc_insert_json(d, "readings", "{}", 2, &id, NULL), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    }
    HXCHECK_EQ_UINT(st.purged, 3001);
    HXCHECK_EQ_INT(hxq_coll_info(d, "readings", &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, (uint64_t)i); /* the plain one, and those written */
    close_both(db, d);
}

/* Purge steps with allocation `fail` failing: each step that fails leaves
 * that document for the next; steps to the end of two passes give exactly
 * purged_state, and nothing leaks. */
static int purge_nomem_run(long fail, int once)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, -1);
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    uint64_t n = 0, total = 0;
    int done = 0, passes = 0, tries = 0;
    hxq_status s;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.clock = qm_clock;
    o.alloc = &a;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    purge_fill(db, d);
    qm_now = 60;
    c.calls = 0;
    c.fail_after = fail;
    c.fail_once = once;
    while (passes < 2 && tries++ < 1000) {
        s = hxq_docs_purge_step(d, 30, &n, &done);
        HXCHECK(s == HXQ_OK || s == HXQ_E_NOMEM);
        total += n;
        if (s == HXQ_OK)
            passes += done;
        if (s == HXQ_E_NOMEM && !once)
            c.fail_after = -1; /* (then it goes on) */
    }
    c.paused = 1;
    HXCHECK_EQ_UINT(total, 15);
    purged_state(db, d);
    c.paused = 0;
    c.fail_after = -1;
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_UINT(c.live, 0);
    return c.failures > 0;
}

HXTEST(every_allocation_failing_in_purge_steps, .timeout_ms = 120000)
{
    int once;
    for (once = 0; once < 2; once++) {
        long fail;
        for (fail = 0; purge_nomem_run(fail, once); fail++)
            HXREQUIRE(fail < 100000);
        hxtests_note("%s: %ld allocation points", once ? "once" : "from there on", fail);
        HXCHECK(fail > 0);
    }
}

/* ---- every allocation failing ------------------------------------------------------------- */

/* A script of expiring writes (a transaction too) and reads on a database
 * with a built index, with allocation `fail` failing (from there on, or
 * once): each write takes or leaves nothing, the reads that succeed are
 * right, and nothing leaks. */
static int nomem_run(long fail, int once, int *wrote)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, -1);
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    hxq_status s;
    uint64_t id = 0, count = 0;
    int i;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.clock = qm_clock;
    o.alloc = &a;
    qm_now = 100;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    for (i = 0; i < 10; i++) {
        char id_[16], j[32];
        sprintf(id_, "d%d", i);
        sprintf(j, "{\"n\":%d}", i);
        HXREQUIRE_EQ_INT(hxq_doc_put_json_expiring(d, "c", id_, 2, j, strlen(j),
                                                   i % 2 ? 150 : 0, NULL),
                         HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
    c.calls = 0;
    c.fail_after = fail;
    c.fail_once = once;
    s = hxq_doc_put_json_expiring(d, "c", "x", 1, "{\"n\":50}", 8, 120, NULL);
    HXCHECK(s == HXQ_OK || s == HXQ_E_NOMEM);
    *wrote += s == HXQ_OK;
    s = hxq_doc_insert_json_expiring(d, "e", "{\"n\":1}", 7, 130, &id, NULL);
    HXCHECK(s == HXQ_OK || s == HXQ_E_NOMEM);
    s = hxq_docs_begin(d);
    if (s == HXQ_OK) {
        s = hxq_doc_put_json_expiring(d, "c", "y", 1, "{\"n\":60}", 8, 140, NULL);
        HXCHECK(s == HXQ_OK || s == HXQ_E_NOMEM);
        s = hxq_docs_commit(d);
        if (s != HXQ_OK)
            HXCHECK_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
    }
    qm_now = 155; /* the odd ones, x and y, expired */
    {
        hxq_query *q = NULL;
        hxq_cursor *cur = NULL;
        s = hxq_query_parse(d, "n >= 0 order by n", 17, &q, NULL, NULL);
        if (s == HXQ_OK)
            s = hxq_query_open(d, "c", q, &cur);
        if (s == HXQ_OK) {
            const void *idp, *doc;
            uint32_t il;
            size_t len;
            int n = 0;
            while ((s = hxq_cursor_next(cur, &idp, &il, &doc, &len)) == HXQ_OK)
                n++;
            if (s == HXQ_NOT_FOUND)
                HXCHECK_EQ_INT(n, 5); /* the five that never expire */
            hxq_cursor_close(cur);
        }
        HXCHECK(s == HXQ_NOT_FOUND || s == HXQ_E_NOMEM || s == HXQ_OK);
        hxq_query_free(q);
    }
    c.paused = 1;
    {
        hxq_query *q = NULL;
        hxq_cursor *cur = NULL;
        HXREQUIRE_EQ_INT(hxq_query_parse(d, "n >= 0", 6, &q, NULL, NULL), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_open(d, "c", q, &cur), HXQ_OK);
        {
            const char *got = drain(cur, 1);
            HXCHECK(strncmp(got, "d0,d2,d4,d6,d8", 14) == 0 && strstr(got, "d1") == NULL &&
                    strstr(got, "x") == NULL && strstr(got, "y") == NULL);
        }
        hxq_query_free(q);
        HXCHECK_EQ_INT(hxq_coll_info(d, "c", &count), HXQ_OK);
        HXCHECK(count >= 10 && count <= 12);
        if (d->c[0].ix && d->c[0].ix[0].ix) /* (the collection "c" is the first) */
            HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
    }
    c.paused = 0;
    c.fail_after = -1;
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_UINT(c.live, 0);
    return c.failures > 0;
}

HXTEST(every_allocation_failing, .timeout_ms = 120000)
{
    int once, wrote = 0;
    for (once = 0; once < 2; once++) {
        long fail;
        for (fail = 0; nomem_run(fail, once, &wrote); fail++)
            HXREQUIRE(fail < 100000);
        hxtests_note("%s: %ld allocation points", once ? "once" : "from there on", fail);
    }
    HXCHECK(wrote > 2);
}

HXTESTS_MAIN()
