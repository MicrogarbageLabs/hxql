/*
 * docsnap: document snapshots (milestone 37). Several open at once, taken
 * at different moments of random document writes, collections made and
 * dropped, indexes declared and dropped, and transactions committed and
 * rolled back: each one equals a model of its moment, by listing, get,
 * scan and random queries (tests/query_model.h), all along. Cursors read
 * through writes; the rules; every allocation failing.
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
#include "query_model.h"
#include "agg_model.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- the model: collection "r" (the query model's documents), "s" ------------------ */

#define NS 10    /* "s": documents s0..s9, {"v": n} */
#define MAXC 160 /* a canonical document */
#define NIXP 3

static const char *const ixpaths[NIXP] = { "a", "b", "n.x" };

typedef struct world
{
    mdoc r[NDOC];             /* dead: absent */
    uint8_t canon[NDOC][MAXC];
    size_t clen[NDOC];
    int s[NS];                /* "s": present, its value */
    int sv[NS];
    int nix, ix[NIXP];        /* "r"'s indexes, in declaration order */
} world;

static void slot_id(int i, mdoc *m)
{
    if (i % 3 == 0) {
        hxq_doc_id((uint64_t)(i + 1) * 7919, m->id);
        m->idlen = 8;
    } else {
        m->idlen = (uint32_t)snprintf((char *)m->id, sizeof m->id, "d%03d", i);
    }
}

static void world_init(world *w)
{
    int i;
    memset(w, 0, sizeof *w);
    for (i = 0; i < NDOC; i++) {
        slot_id(i, &w->r[i]);
        w->r[i].dead = 1;
    }
}

static int s_count(const world *w)
{
    int i, n = 0;
    for (i = 0; i < NS; i++)
        n += w->s[i];
    return n;
}

static int r_count(const world *w)
{
    int i, n = 0;
    for (i = 0; i < NDOC; i++)
        n += !w->r[i].dead;
    return n;
}

/* ---- writes, on the database and the model -------------------------------------------- */

static counting *pause_c; /* the failing allocator, paused for the model's reads */

/* One write; HXQ_E_NOMEM (nothing written) is let through when `may_fail`
 * (and then only documents are written: a collection drop is not atomic,
 * and the indexes stay as they are). */
static hxq_status write_one(hxq_docs *d, world *w, int may_fail)
{
    uint32_t r = rnd() % 100;
    hxq_status s;
    if (may_fail && r >= 88)
        r -= 30;
    if (r < 60) { /* put a document of "r" */
        int i = (int)(rnd() % NDOC);
        mdoc m = w->r[i];
        wbuf b;
        qm_fill(&m);
        m.dead = 0;
        qm_encode(&m, &b);
        s = hxq_doc_put(d, "r", m.id, m.idlen, b.b, b.n);
        if (s == HXQ_OK) {
            void *got = NULL;
            size_t n = 0;
            w->r[i] = m;
            if (pause_c)
                pause_c->paused++;
            HXREQUIRE_EQ_INT(hxq_doc_get(d, "r", m.id, m.idlen, &got, &n), HXQ_OK);
            HXREQUIRE(n <= MAXC);
            memcpy(w->canon[i], got, n);
            w->clen[i] = n;
            hxq_doc_free(d, got);
            if (pause_c)
                pause_c->paused--;
        }
    } else if (r < 75) { /* delete one */
        int i = (int)(rnd() % NDOC);
        s = hxq_doc_delete(d, "r", w->r[i].id, w->r[i].idlen);
        if (s == HXQ_NOT_FOUND) {
            HXREQUIRE(w->r[i].dead);
            s = HXQ_OK;
        } else if (s == HXQ_OK) {
            w->r[i].dead = 1;
        }
    } else if (r < 88) { /* "s": put or delete */
        int i = (int)(rnd() % NS);
        char id[16], json[32];
        sprintf(id, "s%d", i);
        if (rnd() % 3) {
            int v = (int)(rnd() % 1000);
            sprintf(json, "{\"v\":%d}", v);
            s = hxq_doc_put_json(d, "s", id, 2, json, strlen(json), NULL);
            if (s == HXQ_OK) {
                w->s[i] = 1;
                w->sv[i] = v;
            }
        } else {
            s = hxq_doc_delete(d, "s", id, 2);
            if (s == HXQ_NOT_FOUND) {
                HXREQUIRE(!w->s[i]);
                s = HXQ_OK;
            } else if (s == HXQ_OK) {
                w->s[i] = 0;
            }
        }
    } else if (r < 90) { /* drop "s" */
        s = hxq_coll_drop(d, "s");
        if (s == HXQ_NOT_FOUND) {
            HXREQUIRE_EQ_INT(s_count(w), 0);
            s = HXQ_OK;
        } else if (s == HXQ_OK) {
            memset(w->s, 0, sizeof w->s);
        }
    } else { /* declare or drop an index of "r" */
        int p = (int)(rnd() % NIXP), k, at = -1;
        for (k = 0; k < w->nix; k++)
            if (w->ix[k] == p)
                at = k;
        if (at < 0) {
            s = hxq_index_create(d, "r", ixpaths[p]);
            if (s == HXQ_OK)
                w->ix[w->nix++] = p;
        } else {
            s = hxq_index_drop(d, "r", ixpaths[p]);
            if (s == HXQ_OK) {
                memmove(w->ix + at, w->ix + at + 1, (size_t)(w->nix - at - 1) * sizeof *w->ix);
                w->nix--;
            }
        }
    }
    if (!(may_fail && s == HXQ_E_NOMEM))
        HXREQUIRE_EQ_INT(s, HXQ_OK);
    return s;
}

/* Some writes: single ones, transactions committed or rolled back, syncs. */
static void churn(hxq_db *db, hxq_docs *d, world *w, int n)
{
    int u;
    for (u = 0; u < n; u++) {
        uint32_t r = rnd() % 10;
        if (r == 0) {
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        } else if (r < 3) {
            static world save;
            int k, nw = 1 + (int)(rnd() % 4);
            save = *w;
            HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
            for (k = 0; k < nw; k++)
                write_one(d, w, 0);
            if (rnd() % 3 == 0) {
                HXREQUIRE_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
                *w = save;
            } else {
                HXREQUIRE_EQ_INT(hxq_docs_commit(d), HXQ_OK);
            }
        } else {
            write_one(d, w, 0);
        }
    }
}

/* ---- checking a snapshot against a model -------------------------------------------------- */

static char result[8192];

/* The ids of a cursor as "a,b,c" (sorted when `sort`), or "<status>". */
static const char *drain(hxq_cursor *cur, hxq_status open_s, int sort)
{
    const void *id;
    uint32_t idlen;
    char ids[NDOC + 1][24];
    char *p[NDOC + 1];
    size_t n = 0, i, at = 0;
    hxq_status s;
    result[0] = 0;
    if (open_s != HXQ_OK) {
        snprintf(result, sizeof result, "<%s>", hxq_status_str(open_s));
        return result;
    }
    while ((s = hxq_cursor_next(cur, &id, &idlen, NULL, NULL)) == HXQ_OK && n <= NDOC) {
        show_id((const uint8_t *)id, idlen, ids[n], 24);
        p[n] = ids[n];
        n++;
    }
    hxq_cursor_close(cur);
    if (sort) {
        size_t a, b;
        for (a = 1; a < n; a++) /* insertion */
            for (b = a; b > 0 && strcmp(p[b - 1], p[b]) > 0; b--) {
                char *t = p[b];
                p[b] = p[b - 1];
                p[b - 1] = t;
            }
    }
    for (i = 0; i < n; i++)
        at += (size_t)snprintf(result + at, sizeof result - at, "%s%s", i ? "," : "", p[i]);
    if (s != HXQ_NOT_FOUND)
        snprintf(result, sizeof result, "<%s>", hxq_status_str(s));
    return result;
}

static int ix_plans; /* snapshot queries that took candidates from an index */
static int count_plans; /* aggregate queries answered by a snapshot's count */

static const char *run_snap(hxq_dsnap *ds, const char *coll, hxq_query *q, int sort)
{
    hxq_cursor *cur = NULL;
    hxq_status s = hxq_dsnap_query_open(ds, coll, q, &cur);
    if (s == HXQ_OK && hxq__cursor_plan(cur, NULL, NULL))
        ix_plans++;
    return drain(cur, s, sort);
}

/* The database's own queries build its declared indexes (as they are
 * now): snapshot queries may then use them. */
static void build_indexes(hxq_docs *d, const world *w)
{
    int k;
    for (k = 0; k < w->nix; k++) {
        hxq_query *q = NULL;
        hxq_cursor *cur = NULL;
        HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_order(q, ixpaths[w->ix[k]], 0), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_open(d, "r", q, &cur), HXQ_OK);
        hxq_cursor_close(cur);
        HXREQUIRE_EQ_INT(hxq_query_free(q), HXQ_OK);
    }
}

static int id_cmp(const mdoc *a, const mdoc *b)
{
    uint32_t n = a->idlen < b->idlen ? a->idlen : b->idlen;
    int c = memcmp(a->id, b->id, n);
    return c ? c : a->idlen < b->idlen ? -1 : a->idlen > b->idlen;
}

/* Listings, gets and the scan. */
static void check_contents(hxq_docs *d, hxq_dsnap *ds, const world *w)
{
    const char *name = NULL, *path = NULL;
    uint64_t count = 0;
    uint32_t i;
    int k, sc = s_count(w);
    /* the collections, in name order */
    HXREQUIRE_EQ_INT(hxq_dsnap_coll_at(ds, 0, &name, &count), HXQ_OK);
    HXREQUIRE(strcmp(name, "r") == 0 && count == (uint64_t)r_count(w));
    if (sc) {
        HXREQUIRE_EQ_INT(hxq_dsnap_coll_at(ds, 1, &name, &count), HXQ_OK);
        HXREQUIRE(strcmp(name, "s") == 0 && count == (uint64_t)sc);
        HXREQUIRE_EQ_INT(hxq_dsnap_coll_info(ds, "s", &count), HXQ_OK);
        HXREQUIRE_EQ_UINT(count, (uint64_t)sc);
    } else {
        HXREQUIRE_EQ_INT(hxq_dsnap_coll_info(ds, "s", &count), HXQ_NOT_FOUND);
    }
    HXREQUIRE_EQ_INT(hxq_dsnap_coll_at(ds, sc ? 2 : 1, &name, &count), HXQ_NOT_FOUND);
    HXREQUIRE_EQ_INT(hxq_dsnap_coll_info(ds, "r", &count), HXQ_OK);
    HXREQUIRE_EQ_UINT(count, (uint64_t)r_count(w));
    /* "r"'s indexes */
    for (i = 0; i < (uint32_t)w->nix; i++) {
        HXREQUIRE_EQ_INT(hxq_dsnap_index_at(ds, "r", i, &path), HXQ_OK);
        HXREQUIRE(strcmp(path, ixpaths[w->ix[i]]) == 0);
    }
    HXREQUIRE_EQ_INT(hxq_dsnap_index_at(ds, "r", i, &path), HXQ_NOT_FOUND);
    /* gets */
    for (k = 0; k < NDOC; k++) {
        void *doc = NULL;
        size_t n = 0;
        hxq_status s = hxq_dsnap_doc_get(ds, "r", w->r[k].id, w->r[k].idlen, &doc, &n);
        if (w->r[k].dead) {
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
            continue;
        }
        HXREQUIRE_EQ_INT(s, HXQ_OK);
        HXREQUIRE(n == w->clen[k] && memcmp(doc, w->canon[k], n) == 0);
        hxq_doc_free(d, doc);
        if (k % 7 == 0) {
            char *json = NULL;
            HXREQUIRE_EQ_INT(hxq_dsnap_doc_get_json(ds, "r", w->r[k].id, w->r[k].idlen, &json,
                                                    &n),
                             HXQ_OK);
            HXREQUIRE(json && n == strlen(json) && json[0] == '{');
            hxq_doc_free(d, json);
        }
    }
    for (k = 0; k < NS; k++) {
        char id[16], *json = NULL, want[32];
        size_t n = 0;
        hxq_status s;
        sprintf(id, "s%d", k);
        s = hxq_dsnap_doc_get_json(ds, "s", id, 2, &json, &n);
        if (!w->s[k]) {
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
            continue;
        }
        HXREQUIRE_EQ_INT(s, HXQ_OK);
        sprintf(want, "{\"v\":%d}", w->sv[k]);
        HXREQUIRE_EQ_STR(json, want);
        hxq_doc_free(d, json);
    }
    /* the scan: every live document, in id order */
    {
        const mdoc *l[NDOC];
        hxq_cursor *cur = NULL;
        const void *id, *doc;
        uint32_t idlen;
        size_t n = 0, len, at = 0, a, b;
        hxq_status s;
        for (k = 0; k < NDOC; k++)
            if (!w->r[k].dead)
                l[n++] = &w->r[k];
        for (a = 1; a < n; a++)
            for (b = a; b > 0 && id_cmp(l[b - 1], l[b]) > 0; b--) {
                const mdoc *t = l[b];
                l[b] = l[b - 1];
                l[b - 1] = t;
            }
        HXREQUIRE_EQ_INT(hxq_dsnap_scan(ds, "r", &cur), HXQ_OK);
        while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
            int slot = (int)(l[at] - w->r);
            HXREQUIRE(at < n);
            HXREQUIRE(idlen == l[at]->idlen && memcmp(id, l[at]->id, idlen) == 0);
            HXREQUIRE(len == w->clen[slot] && memcmp(doc, w->canon[slot], len) == 0);
            at++;
        }
        HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
        HXREQUIRE_EQ_UINT(at, n);
        hxq_cursor_close(cur);
        HXREQUIRE_EQ_INT(hxq_dsnap_scan(ds, "nope", &cur), HXQ_NOT_FOUND);
        HXREQUIRE(cur == NULL);
        /* "s", which may be gone (or back) since */
        s = hxq_dsnap_scan(ds, "s", &cur);
        if (!sc) {
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
        } else {
            HXREQUIRE_EQ_INT(s, HXQ_OK);
            for (at = 0; (s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK; at++)
                HXREQUIRE(idlen == 2 && w->s[((const char *)id)[1] - '0']);
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
            HXREQUIRE_EQ_UINT(at, (size_t)sc);
            hxq_cursor_close(cur);
        }
    }
}

/* nq random queries, filters (and orders, limits, offsets) against the
 * model, the same again written in the QL. */
static int proj_rows; /* projection rows checked on snapshots */

/* A projection of paths it[0..ni) on the snapshot: each row the items
 * its document had at the snapshot's moment (w), under their names. */
static void check_projection(hxq_dsnap *ds, hxq_query *q, const world *w, const int *it, int ni)
{
    hxq_cursor *cur = NULL;
    const void *id, *doc;
    uint32_t idlen;
    size_t len;
    hxq_status s;
    HXREQUIRE_EQ_INT(hxq_dsnap_query_open(ds, "r", q, &cur), HXQ_OK);
    while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
        hxq_buf b, c;
        int k, i, present = 0;
        for (k = 0; k < NDOC; k++)
            if (!w->r[k].dead && w->r[k].idlen == idlen && memcmp(w->r[k].id, id, idlen) == 0)
                break;
        HXREQUIRE(k < NDOC);
        hxq__buf_init(&b, qm_mem());
        for (i = 0; i < ni; i++)
            present += w->r[k].f[it[i]] >= 0;
        hxq__cbor_put_head(&b, 5, (uint64_t)present);
        for (i = 0; i < ni; i++) {
            wbuf v;
            if (w->r[k].f[it[i]] < 0)
                continue;
            hxq__cbor_put_head(&b, 3, strlen(paths[it[i]]));
            hxq__buf_put(&b, paths[it[i]], strlen(paths[it[i]]));
            v.n = 0;
            w_value(&v, w->r[k].f[it[i]]);
            hxq__buf_put(&b, v.b, v.n);
        }
        hxq__buf_init(&c, qm_mem());
        HXREQUIRE_EQ_INT(hxq__cbor_canon(qm_mem(), b.p, b.n, 8, &c, NULL), HXQ_OK);
        HXCHECK(c.n == len && memcmp(c.p, doc, len) == 0);
        hxq__buf_free(&b);
        hxq__buf_free(&c);
        proj_rows++;
    }
    HXCHECK_EQ_INT(s, HXQ_NOT_FOUND);
    hxq_cursor_close(cur);
}

static int snap_exprs, snap_xorders; /* (milestone 57) */

static int check_queries(hxq_docs *d, hxq_dsnap *ds, const world *w, int nq)
{
    static char want[8200], got[8200], text[16384];
    int t, checked = 0;
    for (t = 0; t < nq; t++) {
        hxq_query *q = NULL;
        hxq_qn f;
        int m, i, has_limit = 0;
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
        snprintf(got, sizeof got, "%s", run_snap(ds, "r", q, 1));
        HXCHECK_EQ_STR(got, want);
        nord = 1 + (int)(rnd() % 2);
        for (i = 0; i < nord; i++) {
            ord_path[i] = (int)(rnd() % NPATH);
            ord_desc[i] = (int)(rnd() % 2);
            ord_x[i] = -1;
            if (qm_exprs && rnd() % 2) { /* by an expression (milestone 57) */
                hxq_qn e = gen_x(q, 2, 0, &ord_x[i]);
                HXREQUIRE_EQ_INT(hxq_query_orderx(q, e, ord_desc[i]), HXQ_OK);
                snap_xorders++;
            } else {
                HXREQUIRE_EQ_INT(hxq_query_order(q, paths[ord_path[i]], ord_desc[i]), HXQ_OK);
            }
        }
        for (i = 1; i <= nbind; i++)
            HXREQUIRE_EQ_INT(hxq_query_bind(q, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
        for (i = 0; i < nmn; i++)
            if (mn[i].kind == M_CMPX || mn[i].kind == M_INX) {
                snap_exprs++;
                break;
            }
        if (rnd() % 2) {
            has_limit = 1;
            limit = rnd() % 20;
            HXREQUIRE_EQ_INT(hxq_query_limit(q, limit), HXQ_OK);
        }
        if (rnd() % 2) {
            offset = rnd() % 20;
            HXREQUIRE_EQ_INT(hxq_query_offset(q, offset), HXQ_OK);
        }
        {
            const mdoc *l[NDOC];
            size_t n = 0, from, to;
            int k;
            for (k = 0; k < NDOC; k++)
                if (!w->r[k].dead && m_eval(m, &w->r[k]))
                    l[n++] = &w->r[k];
            nokeys = 0;
            qsort(l, n, sizeof *l, m_order);
            from = offset < n ? (size_t)offset : n;
            to = has_limit && limit < n - from ? from + (size_t)limit : n;
            show_list(l + from, to - from, want, sizeof want);
            HXCHECK_EQ_STR(run_snap(ds, "r", q, 0), want);
        }
        if (t % 3 == 1) { /* as a projection: the same documents, each a row */
            int it[2];
            it[0] = (int)(rnd() % NPATH);
            it[1] = (it[0] + 1 + (int)(rnd() % (NPATH - 1))) % NPATH;
            HXREQUIRE_EQ_INT(hxq_query_field(q, paths[it[0]], NULL), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_query_field(q, paths[it[1]], NULL), HXQ_OK);
            HXCHECK_EQ_STR(run_snap(ds, "r", q, 0), want);
            check_projection(ds, q, w, it, 2);
            HXREQUIRE_EQ_INT(hxq_query_free(q), HXQ_OK); /* (on with a plain one) */
            HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
        }
        if (t % 4 == 0) { /* in the QL */
            size_t at = 0;
            hxq_query *q2 = NULL;
            render(m, text, sizeof text, &at);
            for (i = 0; i < nord; i++) {
                at += (size_t)snprintf(text + at, sizeof text - at, "%s",
                                       i ? ", " : " order by ");
                if (ord_x[i] >= 0)
                    render_x(ord_x[i], 1, text, sizeof text, &at);
                else
                    at += (size_t)snprintf(text + at, sizeof text - at, "%s",
                                           paths[ord_path[i]]);
                at += (size_t)snprintf(text + at, sizeof text - at, "%s",
                                       ord_desc[i] ? " desc" : "");
            }
            if (has_limit)
                at += (size_t)snprintf(text + at, sizeof text - at, " limit %llu",
                                       (unsigned long long)limit);
            at += (size_t)snprintf(text + at, sizeof text - at, " offset %llu",
                                   (unsigned long long)offset);
            HXREQUIRE_EQ_INT(hxq_query_parse(d, text, at, &q2, NULL, NULL), HXQ_OK);
            for (i = 1; i <= nbind; i++)
                HXREQUIRE_EQ_INT(hxq_query_bind(q2, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
            HXCHECK_EQ_STR(run_snap(ds, "r", q2, 0), want);
            HXREQUIRE_EQ_INT(hxq_query_free(q2), HXQ_OK);
        }
        HXREQUIRE_EQ_INT(hxq_query_free(q), HXQ_OK);
        checked++;
    }
    return checked;
}

/* Random aggregate queries (milestone 49) on the snapshot against the
 * model of its moment: its rows, exactly. */
static int snap_xrows; /* groups by expressions, items over the rows (milestone 58) */

static int check_aggs(hxq_docs *d, hxq_dsnap *ds, const world *w, int nq)
{
    static uint8_t got[MAXROWS][512];
    static size_t gn[MAXROWS];
    int t, checked = 0;
    for (t = 0; t < nq; t++) {
        hxq_query *q = NULL;
        hxq_cursor *cur = NULL;
        const void *id, *doc;
        uint32_t idlen;
        size_t len;
        int m = -1, i, n = 0, ng;
        hxq_status s;
        HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
        nmn = 0;
        nmx = 0;
        nbind = 0;
        ag_shape = rnd() % 4 == 0 ? 1 + (int)(rnd() % 2) : 0; /* (min, max; count(*)) */
        ag_shape_path = (int)(rnd() % NPATH);
        if (!ag_shape && rnd() % 3) {
            hxq_qn f = gen_filter(q, 2, &m);
            HXREQUIRE(f >= 0);
            HXREQUIRE_EQ_INT(hxq_query_where(q, f), HXQ_OK);
        }
        ag_having_ok = 1;
        gen_agg(q);
        ag_having_ok = 0;
        for (i = 0; i < ag_ngrp; i++)
            snap_xrows += ag_gx[i] >= 0;
        snap_xrows += ag_nitem;
        for (i = 1; i <= nbind; i++) /* (having's parameters too) */
            HXREQUIRE_EQ_INT(hxq_query_bind(q, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
        ng = m_agg(w->r, m);
        HXREQUIRE_EQ_INT(hxq_dsnap_query_open(ds, "r", q, &cur), HXQ_OK);
        {
            int mode;
            ix_plans += hxq__cursor_plan(cur, &mode, NULL) != NULL;
            HXCHECK(mode == 3 || mode == 6); /* (never an index's end or order) */
            count_plans += mode == 6;
        }
        while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
            HXREQUIRE(n < MAXROWS && len <= sizeof got[0] && idlen == 0);
            memcpy(got[n], doc, len);
            gn[n++] = len;
        }
        HXCHECK_EQ_INT(s, HXQ_NOT_FOUND);
        hxq_cursor_close(cur);
        HXCHECK_EQ_INT(n, ng);
        for (i = 0; i < n && i < ng; i++)
            if (gn[i] != ag_rows[i].n || memcmp(got[i], ag_rows[i].b, gn[i]) != 0) {
                hxtests_note("row %d: %s", i, hexof(got[i], gn[i]));
                hxtests_note("model:  %s", hexof(ag_rows[i].b, ag_rows[i].n));
                HXCHECK(0);
                break;
            }
        if (t % 2 == 0) { /* the same in the QL: the same rows */
            static char text[16384];
            size_t at = 0;
            hxq_query *q2 = NULL;
            int k = 0;
            if (m >= 0)
                render(m, text, sizeof text, &at);
            render_agg(text, sizeof text, &at);
            HXREQUIRE_EQ_INT(hxq_query_parse(d, text, at, &q2, NULL, NULL), HXQ_OK);
            for (i = 1; i <= nbind; i++)
                HXREQUIRE_EQ_INT(hxq_query_bind(q2, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_dsnap_query_open(ds, "r", q2, &cur), HXQ_OK);
            while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
                HXCHECK(k < n && len == gn[k] && memcmp(doc, got[k], len) == 0);
                k++;
            }
            HXCHECK_EQ_INT(s, HXQ_NOT_FOUND);
            HXCHECK_EQ_INT(k, n);
            hxq_cursor_close(cur);
            HXREQUIRE_EQ_INT(hxq_query_free(q2), HXQ_OK);
        }
        HXREQUIRE_EQ_INT(hxq_query_free(q), HXQ_OK);
        checked++;
    }
    return checked;
}

/* ---- the tests ------------------------------------------------------------------------- */

static hxq_db *open_ram(const hxq_allocator *a)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.flags = HXQ_OPEN_RAM;
    o.alloc = a;
    o.checkpoint_bytes = 8192;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    return db;
}

static hxq_docs *docs_of(hxq_db *db)
{
    hxq_docs *d = NULL;
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    return d;
}

#define NDS 3
static world now_w, snap_w[NDS];

/* A database with "r" made and some documents in it. */
static void start(hxq_db **db, hxq_docs **d, const hxq_allocator *a)
{
    int i;
    *db = open_ram(a);
    *d = docs_of(*db);
    world_init(&now_w);
    HXREQUIRE_EQ_INT(hxq_coll_create(*d, "r"), HXQ_OK);
    for (i = 0; i < 80; i++)
        write_one(*d, &now_w, 0);
    for (i = 0; i < now_w.nix && now_w.ix[i] != 0; i++)
        ;
    if (i == now_w.nix) { /* "a" indexed, whatever the writes did */
        HXREQUIRE_EQ_INT(hxq_index_create(*d, "r", "a"), HXQ_OK);
        now_w.ix[now_w.nix++] = 0;
    }
    build_indexes(*d, &now_w);
}

static void several_snapshots_against_models_body(void)
{
    hxq_db *db;
    hxq_docs *d;
    hxq_dsnap *ds[NDS] = { NULL, NULL, NULL };
    int round, i, taken = 0, queries = 0, aggs = 0;
    rng = 0x2545F491u;
    start(&db, &d, NULL);
    for (round = 0; round < 48; round++) {
        /* from round 20, documents written may have arrays, and filters
         * [*] (milestone 55); from round 30, filters and orders have
         * expressions (milestone 57); from round 40, any(t, ...) (63) */
        qm_arrays = round >= 20;
        qm_elems = round >= 40;
        qm_exprs = ag_exprs = round >= 30; /* (and in rows: milestone 58) */
        churn(db, d, &now_w, 15 + (int)(rnd() % 20));
        i = (int)(rnd() % NDS);
        if (ds[i] && rnd() % 2) {
            HXREQUIRE_EQ_INT(hxq_dsnap_close(ds[i]), HXQ_OK);
            ds[i] = NULL;
        }
        if (!ds[i]) {
            HXREQUIRE_EQ_INT(hxq_docs_snapshot(d, &ds[i]), HXQ_OK);
            snap_w[i] = now_w;
            taken++;
        }
        if (round % 4 != 3) /* (a quarter of the rounds: no index built) */
            build_indexes(d, &now_w);
        else
            HXREQUIRE_EQ_INT(hxq_docs_compact(d), ds[0] || ds[1] || ds[2] ? HXQ_E_BUSY
                                                                         : HXQ_OK);
        for (i = 0; i < NDS; i++)
            if (ds[i]) {
                check_contents(d, ds[i], &snap_w[i]);
                queries += check_queries(d, ds[i], &snap_w[i], 6);
                aggs += check_aggs(d, ds[i], &snap_w[i], 3);
            }
    }
    qm_arrays = 0;
    qm_elems = 0;
    qm_exprs = ag_exprs = 0;
    ord_x[0] = ord_x[1] = -1;
    for (i = 0; i < NDS; i++)
        HXREQUIRE_EQ_INT(hxq_dsnap_close(ds[i]), HXQ_OK);
    hxtests_note("%d snapshots taken, %d queries checked (and %d aggregate ones), %d of them "
                 "on an index",
                 taken, queries, aggs, ix_plans);
    hxtests_note("%d queries comparing expressions, %d orders by one; %d groups by one and "
                 "items over the rows",
                 snap_exprs, snap_xorders, snap_xrows);
    HXCHECK(snap_exprs > 60 && snap_xorders > 40 && snap_xrows > 40);
    HXCHECK(aggs > 200);
    hxtests_note("%d aggregate queries answered by the snapshot's count, %d projection rows",
                 count_plans, proj_rows);
    HXCHECK(proj_rows > 1000);
    HXCHECK(count_plans > 10);
    HXCHECK(taken >= 15);
    HXCHECK(ix_plans > queries / 4);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

/* Rows per element (milestone 64) of a snapshot: its documents', whatever
 * was written since, on an index built now and with none. */
HXTEST(rows_per_element_of_a_snapshot)
{
    static const char *const texts[3] = {
        "group by t[*] select count(*) as n, sum(t[*] * a) as s order by n desc, t[*]",
        "select a, t[*] as e order by t[*] desc, a limit 9",
        "a >= 0 select count(*) as n each(t, @ >= 2 and @ < 4)",
    };
    static char was[3][4096], now[4096];
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d;
    hxq_dsnap *s = NULL;
    int i, k, pass;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM | HXQ_OPEN_COMPOUND_INDEXES;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    d = docs_of(db);
    for (pass = 0; pass < 4; pass++) { /* 0: as it is; then the snapshot after
                                          writes, an index, more writes */
        if (pass == 1)
            HXREQUIRE_EQ_INT(hxq_docs_snapshot(d, &s), HXQ_OK);
        if (pass == 2)
            HXREQUIRE_EQ_INT(hxq_index_create(d, "e", "t[*]"), HXQ_OK);
        for (i = 0; i < 20; i++) {
            char id[16], j[64];
            if (pass && (i + pass) % 3 == 0)
                continue;
            sprintf(id, "e%02d", i);
            sprintf(j, "{\"a\":%d,\"t\":[%d,%d,%d]}", i % 5 + 10 * pass, i % 4, (i + pass) % 6,
                    i % 4);
            if (pass && i % 7 == 0)
                hxq_doc_delete(d, "e", id, 3);
            else
                HXREQUIRE_EQ_INT(hxq_doc_put_json(d, "e", id, 3, j, strlen(j), NULL), HXQ_OK);
        }
        if (pass == 2)
            HXREQUIRE_EQ_INT(hxq_index_build(d, "e"), HXQ_OK);
        for (k = 0; k < 3; k++) {
            hxq_query *q = NULL;
            hxq_cursor *cur = NULL;
            const void *id, *doc;
            uint32_t idlen;
            size_t len, at = 0;
            hxq_status st;
            HXREQUIRE_EQ_INT(hxq_query_parse(d, texts[k], strlen(texts[k]), &q, NULL, NULL),
                             HXQ_OK);
            HXREQUIRE_EQ_INT(s ? hxq_dsnap_query_open(s, "e", q, &cur)
                               : hxq_query_open(d, "e", q, &cur), HXQ_OK);
            now[0] = 0;
            while ((st = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
                char *json = NULL;
                HXREQUIRE_EQ_INT(hxq_doc_json(d, doc, len, &json, NULL), HXQ_OK);
                at += (size_t)snprintf(now + at, sizeof now - at, "%.*s%s;", (int)idlen,
                                       idlen ? (const char *)id : "", json);
                hxq_doc_free(d, json);
            }
            HXCHECK_EQ_INT(st, HXQ_NOT_FOUND);
            hxq_cursor_close(cur);
            HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
            if (!s)
                strcpy(was[k], now);
            else
                HXCHECK_EQ_STR(now, was[k]);
        }
    }
    HXCHECK(strstr(was[2], "{\"n\":26}") != NULL);
    hxtests_note("%s", was[2]);
    HXCHECK_EQ_INT(hxq_dsnap_close(s), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

HXTEST(several_snapshots_against_models, .timeout_ms = 300000)
{
    test_key = NULL;
    several_snapshots_against_models_body();
}

HXTEST(several_snapshots_against_models_encrypted, .timeout_ms = 300000)
{
    tk_run(several_snapshots_against_models_body);
}

/* A snapshot's cursors read with writes after every document: a scan, a
 * streamed query, a sorted one. */
static void cursors_through_writes_body(void)
{
    hxq_db *db;
    hxq_docs *d;
    hxq_dsnap *ds = NULL;
    int kind;
    rng = 0x9E3779B9u;
    start(&db, &d, NULL);
    for (kind = 0; kind < 3; kind++) {
        static char want[8200], got[8200];
        hxq_query *q = NULL;
        hxq_cursor *cur = NULL;
        const void *id;
        uint32_t idlen;
        size_t at = 0;
        hxq_status s;
        int m = -1;
        churn(db, d, &now_w, 20);
        HXREQUIRE_EQ_INT(hxq_index_create(d, "r", "a"), HXQ_OK); /* (maybe there) */
        {
            int k, there = 0;
            for (k = 0; k < now_w.nix; k++)
                there |= now_w.ix[k] == 0;
            if (!there)
                now_w.ix[now_w.nix++] = 0;
        }
        build_indexes(d, &now_w);
        HXREQUIRE_EQ_INT(hxq_docs_snapshot(d, &ds), HXQ_OK);
        snap_w[0] = now_w;
        if (kind > 0) {
            HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
            nmn = 0;
            nmx = 0;
            nbind = 0;
            HXREQUIRE_EQ_INT(hxq_query_where(q, gen_filter(q, 2, &m)), HXQ_OK);
            for (s = HXQ_OK, at = 1; at <= (size_t)nbind; at++)
                HXREQUIRE_EQ_INT(hxq_query_bind(q, (uint32_t)at, pv_value(binds[at])), HXQ_OK);
            if (kind == 2) {
                nord = 1;
                ord_path[0] = (int)(rnd() % NPATH);
                ord_desc[0] = 1;
                HXREQUIRE_EQ_INT(hxq_query_order(q, paths[ord_path[0]], 1), HXQ_OK);
            }
        }
        m_set(snap_w[0].r, m, 0, want, sizeof want);
        HXREQUIRE_EQ_INT(hxq_dsnap_query_open(ds, "r", q, &cur), HXQ_OK);
        got[0] = 0;
        at = 0;
        while ((s = hxq_cursor_next(cur, &id, &idlen, NULL, NULL)) == HXQ_OK) {
            char b[24];
            show_id((const uint8_t *)id, idlen, b, sizeof b);
            at += (size_t)snprintf(got + at, sizeof got - at, "%s%s", at ? "," : "", b);
            churn(db, d, &now_w, 3); /* (writes, even transactions, are not busy) */
        }
        HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
        HXREQUIRE_EQ_INT(hxq_dsnap_close(ds), HXQ_E_BUSY); /* its cursor */
        hxq_cursor_close(cur);
        if (kind == 2) { /* in the order: the model's */
            const mdoc *l[NDOC];
            size_t n = 0;
            int k;
            for (k = 0; k < NDOC; k++)
                if (!snap_w[0].r[k].dead && m_eval(m, &snap_w[0].r[k]))
                    l[n++] = &snap_w[0].r[k];
            qsort(l, n, sizeof *l, m_order);
            show_list(l, n, want, sizeof want);
            HXCHECK_EQ_STR(got, want);
        } else { /* (a scan goes in id order: as the set's when all are names) */
            HXCHECK_EQ_UINT(strlen(got), strlen(want));
            check_contents(d, ds, &snap_w[0]);
        }
        HXREQUIRE_EQ_INT(hxq_query_free(q), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_dsnap_close(ds), HXQ_OK);
    }
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

HXTEST(cursors_through_writes, .timeout_ms = 120000)
{
    test_key = NULL;
    cursors_through_writes_body();
}

HXTEST(cursors_through_writes_encrypted, .timeout_ms = 120000)
{
    tk_run(cursors_through_writes_body);
}

HXTEST(rules)
{
    hxq_db *db, *db2;
    hxq_docs *d, *d2;
    hxq_dsnap *ds = NULL, *spare = (hxq_dsnap *)&spare;
    hxq_query *q2 = NULL;
    hxq_cursor *cur = NULL, *dbcur = NULL;
    const char *name = NULL;
    uint64_t count = 0;
    void *doc = NULL;
    rng = 7;
    start(&db, &d, NULL);
    HXCHECK_EQ_INT(hxq_docs_snapshot(NULL, &spare), HXQ_E_INVALID);
    HXCHECK(spare == NULL);
    HXCHECK_EQ_INT(hxq_docs_snapshot(d, NULL), HXQ_E_INVALID);
    HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_snapshot(d, &ds), HXQ_E_BUSY); /* committed state only */
    HXREQUIRE_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_snapshot(d, &ds), HXQ_OK);
    snap_w[0] = now_w;
    HXCHECK(hxq_dsnap_kv(ds) != NULL && hxq_dsnap_kv(NULL) == NULL);
    HXCHECK_EQ_UINT(hxq_snap_count(hxq_dsnap_kv(ds)), hxq_count(db));
    /* while it is open */
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_docs_compact(d), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_docs_compact_begin(d), HXQ_E_BUSY);
    HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK); /* transactions work */
    write_one(d, &now_w, 0);
    HXREQUIRE_EQ_INT(hxq_docs_commit(d), HXQ_OK);
    /* its cursors leave writes free; the database's do not */
    HXREQUIRE_EQ_INT(hxq_dsnap_scan(ds, "r", &cur), HXQ_OK);
    HXCHECK_EQ_INT(hxq_doc_delete(d, "r", "d001", 4), now_w.r[1].dead ? HXQ_NOT_FOUND : HXQ_OK);
    now_w.r[1].dead = 1;
    HXCHECK_EQ_INT(hxq_dsnap_close(ds), HXQ_E_BUSY);
    HXREQUIRE_EQ_INT(hxq_doc_scan(d, "r", &dbcur), HXQ_OK);
    HXCHECK_EQ_INT(hxq_doc_delete(d, "r", "d002", 4), HXQ_E_BUSY);
    hxq_cursor_close(dbcur);
    hxq_cursor_close(cur);
    /* arguments */
    HXCHECK_EQ_INT(hxq_dsnap_scan(NULL, "r", &cur), HXQ_E_INVALID);
    HXCHECK(cur == NULL);
    HXCHECK_EQ_INT(hxq_dsnap_scan(ds, NULL, &cur), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_dsnap_scan(ds, "r", NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_dsnap_scan(ds, "", &cur), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_dsnap_coll_info(NULL, "r", &count), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_dsnap_coll_at(NULL, 0, &name, &count), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_dsnap_index_at(ds, "nope", 0, &name), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_dsnap_doc_get(ds, "r", "x", 0, &doc, NULL), HXQ_E_INVALID); /* no id */
    HXCHECK_EQ_INT(hxq_dsnap_doc_get(ds, "nope", "x", 1, &doc, NULL), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_dsnap_doc_get(ds, "r", "x", 1, NULL, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_dsnap_doc_get_json(NULL, "r", "x", 1, (char **)&doc, NULL), HXQ_E_INVALID);
    /* a query of another docs handle */
    db2 = open_ram(NULL);
    d2 = docs_of(db2);
    HXREQUIRE_EQ_INT(hxq_query_new(d2, &q2), HXQ_OK);
    HXCHECK_EQ_INT(hxq_dsnap_query_open(ds, "r", q2, &cur), HXQ_E_INVALID);
    HXREQUIRE_EQ_INT(hxq_query_free(q2), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d2), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db2), HXQ_OK);
    /* a query in use by a snapshot's cursor cannot change */
    HXREQUIRE_EQ_INT(hxq_query_new(d, &q2), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_dsnap_query_open(ds, "r", q2, &cur), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_limit(q2, 3), HXQ_E_BUSY);
    hxq_cursor_close(cur);
    HXREQUIRE_EQ_INT(hxq_query_free(q2), HXQ_OK);
    /* still its moment, after all that */
    check_contents(d, ds, &snap_w[0]);
    {   /* its own key-value iterator keeps it open */
        hxq_iter *it = NULL;
        HXREQUIRE_EQ_INT(hxq_snap_iter_open(hxq_dsnap_kv(ds), &it), HXQ_OK);
        HXCHECK_EQ_INT(hxq_dsnap_close(ds), HXQ_E_BUSY);
        hxq_iter_close(it);
    }
    HXCHECK_EQ_INT(hxq_dsnap_close(ds), HXQ_OK);
    HXCHECK_EQ_INT(hxq_dsnap_close(NULL), HXQ_OK);
    { /* a snapshot's query never builds an index; one built is used, and
       * its cursor outlives the index and the collection dropped */
        hxq_query *q = NULL;
        const hxq__collection *now = NULL;
        const void *id;
        uint32_t idlen;
        uint32_t k;
        size_t n = 0;
        hxq_status s;
        int built = 0;
        HXREQUIRE_EQ_INT(hxq_docs_compact(d), HXQ_OK); /* (unbuilds them all) */
        HXREQUIRE_EQ_INT(hxq_index_create(d, "r", "b"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_snapshot(d, &ds), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_order(q, "b", 0), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_dsnap_query_open(ds, "r", q, &cur), HXQ_OK);
        HXCHECK(hxq__cursor_plan(cur, NULL, NULL) == NULL);
        hxq_cursor_close(cur);
        HXREQUIRE_EQ_INT(hxq__docs_coll(d, "r", &now), HXQ_OK);
        for (k = 0; k < now->nix; k++)
            built += now->ix[k].ix != NULL;
        HXCHECK_EQ_INT(built, 0);
        HXREQUIRE_EQ_INT(hxq_query_free(q), HXQ_OK);
        build_indexes(d, &now_w);
        HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_where(q, hxq_q_cmp(q, "a", HXQ_GE, hxq_v_int(-1000000))),
                         HXQ_OK); /* a range, no order: on a database, a streamed walk */
        HXREQUIRE_EQ_INT(hxq_index_create(d, "r", "a"), HXQ_OK);
        build_indexes(d, &now_w);
        {
            hxq_query *b = NULL; /* (builds "a") */
            hxq_cursor *bc = NULL;
            HXREQUIRE_EQ_INT(hxq_query_new(d, &b), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_query_order(b, "a", 0), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_query_open(d, "r", b, &bc), HXQ_OK);
            hxq_cursor_close(bc);
            HXREQUIRE_EQ_INT(hxq_query_free(b), HXQ_OK);
        }
        HXREQUIRE_EQ_INT(hxq_dsnap_query_open(ds, "r", q, &cur), HXQ_OK);
        HXCHECK(hxq__cursor_plan(cur, NULL, NULL) != NULL);
        HXREQUIRE_EQ_INT(hxq_index_drop(d, "r", "a"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_coll_drop(d, "r"), HXQ_OK);
        while ((s = hxq_cursor_next(cur, &id, &idlen, NULL, NULL)) == HXQ_OK)
            n++;
        HXCHECK_EQ_INT(s, HXQ_NOT_FOUND);
        HXCHECK(n > 0);
        hxq_cursor_close(cur);
        HXREQUIRE_EQ_INT(hxq_query_free(q), HXQ_OK);
        HXCHECK_EQ_INT(hxq_dsnap_close(ds), HXQ_OK);
    }
    HXCHECK_EQ_INT(hxq_docs_compact(d), HXQ_OK); /* free again */
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

/* A shared reader's snapshot: its refresh waits for it. */
HXTEST(a_shared_reader_waits)
{
    static char p[1024];
    hxq_options o;
    hxq_db *wdb = NULL, *rdb = NULL;
    hxq_docs *w = NULL, *r = NULL;
    hxq_dsnap *ds = NULL;
    uint64_t count = 0;
    snprintf(p, sizeof p, "%s/shared.db", hxtests_dir());
    remove(p);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &wdb), HXQ_OK);
    w = docs_of(wdb);
    HXREQUIRE_EQ_INT(hxq_doc_put_json(w, "c", "a", 1, "{\"v\":1}", 7, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(wdb), HXQ_OK);
    o.flags = HXQ_OPEN_SHARED;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &rdb), HXQ_OK);
    r = docs_of(rdb);
    HXREQUIRE_EQ_INT(hxq_docs_snapshot(r, &ds), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_doc_put_json(w, "c", "b", 1, "{\"v\":2}", 7, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(wdb), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_refresh(r), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_dsnap_coll_info(ds, "c", &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 1);
    HXREQUIRE_EQ_INT(hxq_dsnap_close(ds), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_refresh(r), HXQ_OK);
    HXCHECK_EQ_INT(hxq_coll_info(r, "c", &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 2);
    HXCHECK_EQ_INT(hxq_docs_close(r), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(rdb), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(w), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(wdb), HXQ_OK);
}

/* ---- copies --------------------------------------------------------------------------- */

/* Open a copy (the handle takes dst over), and its docs. */
static void open_copy(hxq_storage *dst, uint32_t flags, hxq_db **db, hxq_docs **d)
{
    hxq_options o;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = dst;
    o.flags = flags;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, db), HXQ_OK);
    *d = docs_of(*db);
}

/* A copy's docs, through a snapshot of them, are the model. */
static void copy_is(hxq_docs *d, const world *w)
{
    hxq_dsnap *ds = NULL;
    HXREQUIRE_EQ_INT(hxq_docs_snapshot(d, &ds), HXQ_OK);
    check_contents(d, ds, w);
    check_queries(d, ds, w, 4);
    HXREQUIRE_EQ_INT(hxq_dsnap_close(ds), HXQ_OK);
}

/* Every allocation failing, from each point and at each point alone: a
 * snapshot taken (or not), writes (each may fail, writing nothing), then
 * its gets, scan and queries (each may fail); whatever works gives the
 * model of its moment. */
static void every_allocation_failing_body(void)
{
    int once;
    for (once = 0; once <= 1; once++) {
        long k;
        int nomems = 0;
        for (k = 0;; k++) {
            counting c;
            hxq_allocator a;
            hxq_db *db;
            hxq_docs *d;
            hxq_dsnap *ds = NULL;
            hxq_status s;
            int i;
            memset(&c, 0, sizeof c);
            c.fail_after = -1;
            a = counting_allocator(&c, -1);
            rng = 99;
            pause_c = &c;
            start(&db, &d, &a);
            c.calls = 0;
            c.fail_after = k;
            c.fail_once = once;
            s = hxq_docs_snapshot(d, &ds);
            if (s == HXQ_E_NOMEM) {
                nomems++;
                HXREQUIRE(ds == NULL);
            } else {
                HXREQUIRE_EQ_INT(s, HXQ_OK);
                snap_w[0] = now_w;
            }
            for (i = 0; i < 12; i++) { /* writes, each may fail */
                s = write_one(d, &now_w, 1);
                if (s == HXQ_E_NOMEM)
                    nomems++;
            }
            if (ds) {
                void *doc = NULL;
                hxq_cursor *cur = NULL;
                hxq_query *q = NULL;
                const mdoc *m = &snap_w[0].r[3];
                c.paused = 1;
                check_contents(d, ds, &snap_w[0]); /* (unchanged by failures) */
                c.paused = 0;
                s = hxq_dsnap_doc_get(ds, "r", m->id, m->idlen, &doc, NULL);
                if (s == HXQ_E_NOMEM)
                    nomems++;
                else
                    HXREQUIRE_EQ_INT(s, m->dead ? HXQ_NOT_FOUND : HXQ_OK);
                hxq_doc_free(d, doc);
                s = hxq_query_new(d, &q);
                if (s == HXQ_OK)
                    s = hxq_query_order(q, "a", 1);
                if (s == HXQ_OK) {
                    static char want[8200];
                    const mdoc *l[NDOC];
                    size_t n = 0;
                    int j;
                    s = hxq_dsnap_query_open(ds, "r", q, &cur);
                    if (s == HXQ_OK && hxq__cursor_plan(cur, NULL, NULL))
                        ix_plans++;
                    if (s == HXQ_OK) {
                        const char *got;
                        c.paused = 1;
                        got = drain(cur, s, 0);
                        nmn = 0;
                        nmx = 0;
                        nord = 1;
                        ord_path[0] = 0;
                        ord_desc[0] = 1;
                        for (j = 0; j < NDOC; j++)
                            if (!snap_w[0].r[j].dead)
                                l[n++] = &snap_w[0].r[j];
                        qsort(l, n, sizeof *l, m_order);
                        show_list(l, n, want, sizeof want);
                        HXREQUIRE_EQ_STR(got, want);
                        c.paused = 0;
                    }
                }
                if (s == HXQ_E_NOMEM)
                    nomems++;
                else
                    HXREQUIRE_EQ_INT(s, HXQ_OK);
                hxq_query_free(q);
                s = hxq_dsnap_scan(ds, "r", &cur);
                if (s == HXQ_OK) {
                    const void *id;
                    uint32_t idl;
                    while ((s = hxq_cursor_next(cur, &id, &idl, NULL, NULL)) == HXQ_OK)
                        ;
                    hxq_cursor_close(cur);
                }
                if (s == HXQ_E_NOMEM)
                    nomems++;
                else
                    HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
                { /* in one go: a failure leaves dst empty, and no copy going */
                    hxq_storage dst;
                    uint64_t size = 1;
                    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &dst), HXQ_OK);
                    s = hxq_dsnap_copy_to(ds, &dst);
                    if (s == HXQ_E_NOMEM) {
                        nomems++;
                        HXREQUIRE_EQ_INT(dst.size(dst.ctx, &size), 0);
                        HXREQUIRE_EQ_UINT(size, 0);
                        HXREQUIRE_EQ_INT(hxq_dsnap_copy_abort(ds), HXQ_E_INVALID);
                    } else {
                        HXREQUIRE_EQ_INT(s, HXQ_OK);
                    }
                    dst.close(dst.ctx);
                }
                { /* a copy: a failed step goes on at the next */
                    hxq_storage dst;
                    int done = 0, tries = 0;
                    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &dst), HXQ_OK);
                    s = hxq_dsnap_copy_begin(ds, &dst);
                    while (s == HXQ_OK && !done) {
                        s = hxq_dsnap_copy_step(ds, 2000, &done);
                        if (s == HXQ_E_NOMEM && ++tries <= 4) {
                            nomems++;
                            s = HXQ_OK;
                        }
                    }
                    if (s == HXQ_E_NOMEM)
                        nomems++;
                    else
                        HXREQUIRE_EQ_INT(s, HXQ_OK);
                    if (!done) {
                        hxq_dsnap_copy_abort(ds);
                        dst.close(dst.ctx);
                    } else {
                        hxq_db *cdb;
                        hxq_docs *cd;
                        uint64_t so;
                        uint32_t sl;
                        c.paused = 1;
                        open_copy(&dst, 0, &cdb, &cd);
                        HXREQUIRE_EQ_INT(hxq__db_section(cdb, &so, &sl), 1);
                        copy_is(cd, &snap_w[0]);
                        HXREQUIRE_EQ_INT(hxq_docs_close(cd), HXQ_OK);
                        HXREQUIRE_EQ_INT(hxq_close(cdb), HXQ_OK);
                        c.paused = 0;
                    }
                }
                c.paused = 1;
                HXREQUIRE_EQ_INT(hxq_dsnap_close(ds), HXQ_OK);
            }
            c.paused = 1;
            HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            HXREQUIRE_EQ_INT(c.live, 0);
            HXREQUIRE_EQ_UINT(c.bytes, 0);
            pause_c = NULL;
            if (c.failures == 0)
                break;
        }
        hxtests_note("%s: %ld allocation points, %d failures met, %d queries on an index",
                     once ? "once" : "from each", k, nomems, ix_plans);
        HXCHECK(k > 10 && nomems > 10);
    }
}

HXTEST(every_allocation_failing, .timeout_ms = 300000)
{
    test_key = NULL;
    every_allocation_failing_body();
}

HXTEST(every_allocation_failing_encrypted, .timeout_ms = 300000)
{
    tk_run(every_allocation_failing_body);
}

/* Each snapshot copied twice, once in steps with writes between: one
 * copy opened from its checkpoint's collections, the other reading every
 * key; both the snapshot's model, with the same number ids to come; the
 * copies of synced snapshots replicate on to the database. */
static void copies_open_from_their_collections_body(void)
{
    hxq_db *db;
    hxq_docs *d;
    int round, from_section = 0, replicas = 0;
    rng = 0x1234567u;
    start(&db, &d, NULL);
    for (round = 0; round < 10; round++) {
        hxq_dsnap *ds = NULL;
        hxq_storage a, b;
        hxq_db *ca, *cb;
        hxq_docs *da, *db_;
        uint64_t so;
        uint32_t sl, i;
        int done = 0, synced = round % 2 == 0;
        hxq_pos at, rp;
        churn(db, d, &now_w, 30);
        build_indexes(d, &now_w);
        if (synced)
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        else
            write_one(d, &now_w, 0); /* (maybe nothing written: then synced) */
        HXREQUIRE_EQ_INT(hxq_docs_snapshot(d, &ds), HXQ_OK);
        snap_w[0] = now_w;
        HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &a), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &b), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_dsnap_copy_begin(ds, &a), HXQ_OK);
        while (!done) {
            HXREQUIRE_EQ_INT(hxq_dsnap_copy_step(ds, 1 + rnd() % 4000, &done), HXQ_OK);
            churn(db, d, &now_w, (int)(rnd() % 4));
        }
        HXREQUIRE_EQ_INT(hxq_dsnap_copy_to(ds, &b), HXQ_OK);
        synced = hxq_snap_pos(hxq_dsnap_kv(ds), &at) == HXQ_OK;
        open_copy(&a, 0, &ca, &da);
        open_copy(&b, HXQ_OPEN_CHECK_ALL, &cb, &db_);
        from_section += hxq__db_section(ca, &so, &sl);
        HXCHECK_EQ_INT(hxq__db_section(cb, &so, &sl), 0);
        copy_is(da, &snap_w[0]);
        copy_is(db_, &snap_w[0]);
        HXREQUIRE_EQ_UINT(da->n, ds->n); /* the collections, ids to come too */
        HXREQUIRE_EQ_UINT(db_->n, ds->n);
        for (i = 0; i < ds->n; i++) {
            HXCHECK_EQ_UINT(da->c[i].next_id, ds->c[i].next_id);
            HXCHECK_EQ_UINT(db_->c[i].next_id >= ds->c[i].next_id, 1);
            HXCHECK_EQ_INT(da->c[i].has_meta, ds->c[i].has_meta);
            HXCHECK_EQ_INT(db_->c[i].has_meta, ds->c[i].has_meta);
        }
        HXREQUIRE_EQ_INT(hxq_dsnap_close(ds), HXQ_OK);
        if (synced) { /* a replica: replicated (no docs attached), then read */
            HXREQUIRE_EQ_INT(hxq_replica_pos(ca, &rp), HXQ_OK);
            HXCHECK(rp.epoch == at.epoch && rp.off == at.off);
            HXREQUIRE_EQ_INT(hxq_docs_close(da), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_replicate(db, ca, 0, NULL), HXQ_OK);
            da = docs_of(ca);
            copy_is(da, &now_w);
            replicas++;
        }
        HXCHECK_EQ_INT(hxq_docs_close(da), HXQ_OK);
        HXCHECK_EQ_INT(hxq_close(ca), HXQ_OK);
        HXCHECK_EQ_INT(hxq_docs_close(db_), HXQ_OK);
        HXCHECK_EQ_INT(hxq_close(cb), HXQ_OK);
    }
    hxtests_note("%d copies opened from their collections, %d replicated on", from_section,
                 replicas);
    HXCHECK_EQ_INT(from_section, 10);
    HXCHECK(replicas >= 5);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

HXTEST(copies_open_from_their_collections, .timeout_ms = 300000)
{
    test_key = NULL;
    copies_open_from_their_collections_body();
}

HXTEST(copies_open_from_their_collections_encrypted, .timeout_ms = 300000)
{
    tk_run(copies_open_from_their_collections_body);
}

HXTESTS_MAIN()
