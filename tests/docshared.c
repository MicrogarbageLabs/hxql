/*
 * docshared: documents on shared readers (milestone 20). A docs handle on
 * a shared reader is read-only and sees the writer's last sync;
 * hxq_docs_refresh catches it up. Random runs check that after every
 * refresh the reader's collections, index declarations and query results
 * are the writer's at its last sync, through document writes,
 * transactions, index declarations, collection drops and compaction; and
 * allocation failure at every step of a refresh leaves the reader whole.
 * After the writer compacted, a refresh learns the collections as an open
 * does, loading the indexes the writer's last checkpoint saved (format
 * 7.0, milestone 44): the same entries as the writer's. A compaction keeps
 * the writer's indexes and its copy's checkpoint saves them (milestone 45),
 * so the refresh right after one loads every one of them (milestone 46).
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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char path_buf[1024];

static const char *test_path(const char *name)
{
    snprintf(path_buf, sizeof path_buf, "%s/%s", hxtests_dir(), name);
    remove(path_buf);
    return path_buf;
}

static uint32_t with_format; /* hxq_options.format */

static hxq_status open_both(const char *p, uint32_t flags, const hxq_allocator *a,
                            hxq_db **db, hxq_docs **d)
{
    hxq_options o;
    hxq_status s;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.flags = flags;
    o.alloc = a;
    o.format = with_format;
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

static hxq_status put(hxq_docs *d, const char *c, const char *id, const char *json)
{
    return hxq_doc_put_json(d, c, id, (uint32_t)strlen(id), json, strlen(json), NULL);
}

/* One query's ids in order, appended to out at *at. */
static void run(hxq_docs *d, const char *coll, const char *text, char *out,
                size_t *at, size_t cap)
{
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id;
    uint32_t idlen;
    size_t dl;
    const void *doc;
    HXREQUIRE_EQ_INT(hxq_query_parse(d, text, strlen(text), &q, NULL, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_open(d, coll, q, &cur), HXQ_OK);
    while (hxq_cursor_next(cur, &id, &idlen, &doc, &dl) == HXQ_OK) {
        HXREQUIRE(*at + idlen + 24 < cap);
        if (idlen == 8 && ((const uint8_t *)id)[0] == 0) {
            *at += (size_t)sprintf(out + *at, "#%u", (unsigned)((const uint8_t *)id)[7]);
        } else {
            memcpy(out + *at, id, idlen);
            *at += idlen;
        }
        *at += (size_t)sprintf(out + *at, "/%u,", (unsigned)dl);
    }
    hxq_cursor_close(cur);
    hxq_query_free(q);
}

/* What the docs handle shows: each collection's name, count and index
 * paths, then its documents by `order by n, s`, and by two filters. */
static const char *view(hxq_docs *d)
{
    static char out[1 << 15];
    size_t at = 0;
    uint32_t i, j;
    const char *name;
    uint64_t count;
    out[0] = 0;
    for (i = 0; hxq_coll_at(d, i, &name, &count) == HXQ_OK; i++) {
        const char *p;
        char nm[300];
        strcpy(nm, name);
        at += (size_t)sprintf(out + at, "%s(%llu)[", nm, (unsigned long long)count);
        for (j = 0; hxq_index_at(d, nm, j, &p) == HXQ_OK; j++)
            at += (size_t)sprintf(out + at, "%s ", p);
        at += (size_t)sprintf(out + at, "]:");
        run(d, nm, "order by n, s", out, &at, sizeof out);
        at += (size_t)sprintf(out + at, "|");
        run(d, nm, "n >= 10 and n < 30 order by n desc", out, &at, sizeof out);
        at += (size_t)sprintf(out + at, "|");
        run(d, nm, "s = \"b\" or n = 3 order by n", out, &at, sizeof out);
        at += (size_t)sprintf(out + at, "|");
        run(d, nm, "s = \"a\" and n < 25 order by n desc", out, &at, sizeof out);
        at += (size_t)sprintf(out + at, "|");
        run(d, nm, "t[*] in [1, 3] and s != \"c\" order by n", out, &at, sizeof out);
        at += (size_t)sprintf(out + at, ";");
    }
    return out;
}

/* ---- saved indexes (milestone 44) --------------------------------------------- */

static int built_now(const hxq_docs *d)
{
    uint32_t i, j;
    int n = 0;
    for (i = 0; i < d->n; i++)
        for (j = 0; j < d->c[i].nix; j++)
            n += d->c[i].ix[j].ix != NULL;
    return n;
}

static int multi_compared; /* multikey indexes (milestone 56) */

/* Every index built in both r and w (the same file, synced) has the same
 * entries. Returns how many were compared. */
static int same_indexes(hxq_docs *r, hxq_docs *w)
{
    hxq_buf a, b;
    uint32_t i, j, k;
    int n = 0;
    hxq__buf_init(&a, r->mem);
    hxq__buf_init(&b, w->mem);
    for (i = 0; i < r->n; i++) {
        for (k = 0; k < w->n; k++)
            if (w->c[k].len == r->c[i].len && memcmp(w->c[k].name, r->c[i].name, r->c[i].len) == 0)
                break;
        HXREQUIRE(k < w->n);
        HXREQUIRE_EQ_UINT(r->c[i].nix, w->c[k].nix);
        for (j = 0; j < r->c[i].nix; j++) {
            if (!r->c[i].ix[j].ix || !w->c[k].ix[j].ix)
                continue;
            a.n = b.n = 0;
            hxq__docs_ix_save(r->c[i].ix[j].ix, &a);
            hxq__docs_ix_save(w->c[k].ix[j].ix, &b);
            HXREQUIRE(!a.nomem && !b.nomem);
            HXREQUIRE_EQ_UINT(a.n, b.n);
            HXREQUIRE(a.n == 0 || memcmp(a.p, b.p, a.n) == 0);
            multi_compared += r->c[i].ix[j].multi;
            n++;
        }
    }
    hxq__buf_free(&a);
    hxq__buf_free(&b);
    return n;
}

/* ---- basics ------------------------------------------------------------------- */

static void a_reader_sees_the_writers_documents_at_its_syncs_body(void)
{
    const char *p = test_path("docshared1.db");
    hxq_db *wdb = NULL, *rdb = NULL;
    hxq_docs *w = NULL, *r = NULL;
    char at_sync[1 << 14];
    const char *ip = NULL;
    uint64_t count = 0;

    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE, NULL, &wdb, &w), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(w, "people", "n"), HXQ_OK);
    HXREQUIRE_EQ_INT(put(w, "people", "ann", "{\"n\":31,\"s\":\"a\"}"), HXQ_OK);
    HXREQUIRE_EQ_INT(put(w, "people", "bob", "{\"n\":12,\"s\":\"b\"}"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(wdb), HXQ_OK);
    strcpy(at_sync, view(w));

    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_SHARED, NULL, &rdb, &r), HXQ_OK);
    HXCHECK_EQ_STR(view(r), at_sync);
    HXCHECK_EQ_INT(hxq_index_at(r, "people", 0, &ip), HXQ_OK);
    HXCHECK(ip && strcmp(ip, "n") == 0);

    /* Read-only. */
    HXCHECK_EQ_INT(put(r, "people", "cy", "{\"n\":1}"), HXQ_E_READONLY);
    HXCHECK_EQ_INT(hxq_doc_delete(r, "people", "ann", 3), HXQ_E_READONLY);
    HXCHECK_EQ_INT(hxq_coll_create(r, "new"), HXQ_E_READONLY);
    HXCHECK_EQ_INT(hxq_index_create(r, "people", "s"), HXQ_E_READONLY);
    HXCHECK_EQ_INT(hxq_coll_drop(r, "people"), HXQ_E_READONLY);
    HXCHECK_EQ_INT(hxq_docs_begin(r), HXQ_E_READONLY);
    HXCHECK_EQ_INT(hxq_docs_compact(r), HXQ_E_READONLY);
    HXCHECK_EQ_INT(hxq_coll_info(r, "new", &count), HXQ_NOT_FOUND);
    HXCHECK_EQ_STR(view(r), at_sync);

    /* Unsynced, and an open transaction: not seen. */
    HXREQUIRE_EQ_INT(put(w, "people", "cy", "{\"n\":20,\"s\":\"b\"}"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_begin(w), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_coll_drop(w, "people"), HXQ_OK);
    HXREQUIRE_EQ_INT(put(w, "pets", "rex", "{\"n\":3}"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_refresh(r), HXQ_OK);
    HXCHECK_EQ_STR(view(r), at_sync);
    HXREQUIRE_EQ_INT(hxq_docs_rollback(w), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(wdb), HXQ_OK);
    strcpy(at_sync, view(w));
    HXCHECK_EQ_INT(hxq_docs_refresh(r), HXQ_OK);
    HXCHECK_EQ_STR(view(r), at_sync);
    HXCHECK_EQ_INT(hxq_coll_info(r, "people", &count), HXQ_OK);
    HXCHECK_EQ_UINT(count, 3);

    /* A committed transaction that drops the collection, makes another
     * and declares an index: all at once, at the sync. */
    HXREQUIRE_EQ_INT(hxq_docs_begin(w), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_coll_drop(w, "people"), HXQ_OK);
    HXREQUIRE_EQ_INT(put(w, "pets", "rex", "{\"n\":3}"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(w, "pets", "s"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_commit(w), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_refresh(r), HXQ_OK);
    HXCHECK_EQ_STR(view(r), at_sync);
    HXREQUIRE_EQ_INT(hxq_sync(wdb), HXQ_OK);
    strcpy(at_sync, view(w));
    HXCHECK_EQ_INT(hxq_docs_refresh(r), HXQ_OK);
    HXCHECK_EQ_STR(view(r), at_sync);
    HXCHECK_EQ_INT(hxq_coll_info(r, "people", &count), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_index_at(r, "pets", 0, &ip), HXQ_OK);
    HXCHECK(ip && strcmp(ip, "s") == 0);
    close_both(rdb, r);
    close_both(wdb, w);
}

HXTEST(a_reader_sees_the_writers_documents_at_its_syncs)
{
    test_key = NULL;
    a_reader_sees_the_writers_documents_at_its_syncs_body();
}

HXTEST(a_reader_sees_the_writers_documents_at_its_syncs_encrypted)
{
    tk_run(a_reader_sees_the_writers_documents_at_its_syncs_body);
}

HXTEST(status_rules)
{
    const char *p = test_path("docshared2.db");
    hxq_db *wdb = NULL, *rdb = NULL;
    hxq_docs *w = NULL, *r = NULL, *r2 = NULL;
    hxq_cursor *cur = NULL;

    HXCHECK_EQ_INT(hxq_docs_refresh(NULL), HXQ_E_INVALID);
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE, NULL, &wdb, &w), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_refresh(w), HXQ_E_INVALID); /* not shared */
    HXREQUIRE_EQ_INT(put(w, "c", "a", "{\"n\":1}"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(wdb), HXQ_OK);
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_SHARED, NULL, &rdb, &r), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(rdb), HXQ_E_BUSY); /* the docs handle must know */

    HXREQUIRE_EQ_INT(hxq_doc_scan(r, "c", &cur), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_refresh(r), HXQ_E_BUSY);
    hxq_cursor_close(cur);
    /* A cursor on an index holds no store iterator, only the index: the
     * refresh, which drops built indexes, must still wait. */
    HXREQUIRE_EQ_INT(hxq_index_create(w, "c", "n"), HXQ_OK);
    HXREQUIRE_EQ_INT(put(w, "c", "b", "{\"n\":2}"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(wdb), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_refresh(r), HXQ_OK);
    {
        hxq_query *q = NULL;
        const void *id;
        uint32_t idlen;
        int mode = -1;
        HXREQUIRE_EQ_INT(hxq_query_parse(r, "order by n", 10, &q, NULL, NULL), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_open(r, "c", q, &cur), HXQ_OK);
        HXCHECK(hxq__cursor_plan(cur, &mode, NULL) != NULL && mode == 2);
        HXCHECK_EQ_INT(hxq_cursor_next(cur, &id, &idlen, NULL, NULL), HXQ_OK);
        HXREQUIRE_EQ_INT(put(w, "c", "z", "{\"n\":0}"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_sync(wdb), HXQ_OK);
        HXCHECK_EQ_INT(hxq_docs_refresh(r), HXQ_E_BUSY);
        HXCHECK_EQ_INT(hxq_cursor_next(cur, &id, &idlen, NULL, NULL), HXQ_OK);
        HXCHECK(idlen == 1 && memcmp(id, "b", 1) == 0);
        hxq_cursor_close(cur);
        hxq_query_free(q);
    }
    HXREQUIRE_EQ_INT(hxq_docs_open(rdb, &r2), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_refresh(r), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_docs_close(r2), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_refresh(r), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(r), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(rdb), HXQ_OK);
    hxq_close(rdb);
    close_both(wdb, w);
}

/* ---- random runs ---------------------------------------------------------------- */

static uint32_t rng;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

static int loaded_runs, compared_ix, at_once, at_once_ix, updates;

/* wide: compound and multikey indexes too (10.0, which saves them as 7.0
 * does), and documents with an array t; 2: and 12.0's, on expressions and
 * of part of a collection */
static void random_run(uint32_t seed, int wide, int *refreshes, int *compactions)
{
    (void)compactions; /* none on Windows */
    uint32_t save = wide ? HXQ_OPEN_COMPOUND_INDEXES : seed % 2 || test_key ? HXQ_OPEN_SAVE_INDEXES : 0;
    int synced = 1, compacted = 0, fresh = 0, kept = 0, refresh_next = 0;
    static char at_sync[1 << 15];
    static const char *const colls[3] = { "c", "d", "e" };
    static const char *const paths[10] = {
        "n", "s", "n, s", "s, n", "t[*]", "s, t[*]",
        "n where n >= 10 and n < 30", "upper(s), n % 7", "s where s = \"b\"", "t[*] where n > 5 + 5",
    };
    const uint32_t npaths = wide == 2 ? 10 : wide ? 6 : 2;
    const char *p = test_path("docshared3.db");
    hxq_db *wdb = NULL, *rdb = NULL;
    hxq_docs *w = NULL, *r = NULL;
    int step, in_txn = 0;

    rng = seed;
    with_format = wide == 2 ? 12 : 0;
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE | save, NULL, &wdb, &w), HXQ_OK);
    strcpy(at_sync, view(w));
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_SHARED, NULL, &rdb, &r), HXQ_OK);
    for (step = 0; step < 1500; step++) {
        uint32_t k = refresh_next ? (rnd(), 99) : rnd() % 100;
        const char *c = colls[rnd() % 3];
        char id[8], j[64];
        int was_fresh = fresh; /* nothing since a compaction but this */
        fresh = refresh_next = 0;
        sprintf(id, "i%u", rnd() % 12);
        if (k < 76)
            synced = 0; /* (a write, or a transaction's end) */
        if (k >= 58 && k < 62) { /* an update of many: a reader sees it whole */
            hxq_query *q = NULL;
            hxq_status s;
            HXREQUIRE_EQ_INT(hxq_query_new(w, &q), HXQ_OK);
            hxq_query_where(q, hxq_q_cmp(q, "n", HXQ_LT, hxq_v_int((int64_t)(rnd() % 40))));
            hxq_query_set(q, "n", hxq_x_arith(q, HXQ_ADD, hxq_x_path(q, "n"),
                                              hxq_x_value(q, hxq_v_int(1))));
            hxq_query_push(q, "t", hxq_x_value(q, hxq_v_int((int64_t)(rnd() % 5))));
            s = hxq_query_update(w, c, q, NULL, NULL);
            HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
            HXREQUIRE_EQ_INT(hxq_query_free(q), HXQ_OK);
            updates += s == HXQ_OK;
        } else if (k < 40 && wide && rnd() % 2) { /* an array t: 0 to 3 values, some equal */
            uint32_t m = rnd() % 4, e;
            int at = sprintf(j, "{\"n\":%u,\"s\":\"%c\",\"t\":[", rnd() % 40,
                             (char)('a' + rnd() % 3));
            for (e = 0; e < m; e++)
                at += sprintf(j + at, "%s%u", e ? "," : "", rnd() % 5);
            sprintf(j + at, "]}");
            HXREQUIRE_EQ_INT(put(w, c, id, j), HXQ_OK);
        } else if (k < 40) {
            sprintf(j, "{\"n\":%u,\"s\":\"%c\"}", rnd() % 40, (char)('a' + rnd() % 3));
            HXREQUIRE_EQ_INT(put(w, c, id, j), HXQ_OK);
        } else if (k < 50) {
            sprintf(j, "{\"n\":%u}", rnd() % 40);
            HXREQUIRE_EQ_INT(hxq_doc_insert_json(w, c, j, strlen(j), NULL, NULL), HXQ_OK);
        } else if (k < 62) {
            hxq_status s = hxq_doc_delete(w, c, id, (uint32_t)strlen(id));
            HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
        } else if (k < 65) {
            HXREQUIRE_EQ_INT(hxq_index_create(w, c, paths[rnd() % npaths]), HXQ_OK);
        } else if (k < 67) {
            hxq_status s = hxq_index_drop(w, c, paths[rnd() % npaths]);
            HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
        } else if (k < 68) {
            hxq_status s = hxq_coll_drop(w, c);
            HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
        } else if (k < 72 && !in_txn) {
            HXREQUIRE_EQ_INT(hxq_docs_begin(w), HXQ_OK);
            in_txn = 1;
        } else if (k < 76 && in_txn) {
            if (k % 2)
                HXREQUIRE_EQ_INT(hxq_docs_commit(w), HXQ_OK);
            else
                HXREQUIRE_EQ_INT(hxq_docs_rollback(w), HXQ_OK);
            in_txn = 0;
        } else if (k < 84 && !in_txn) {
            HXREQUIRE_EQ_INT(hxq_sync(wdb), HXQ_OK);
            strcpy(at_sync, view(w)); /* (its queries build the writer's indexes) */
            if (k % 3 == 0) /* a checkpoint saves them (7.0) */
                HXREQUIRE_EQ_INT(hxq_checkpoint(wdb), HXQ_OK);
            synced = 1;
        } else if (k < 85 && !in_txn) {
            hxq_status s = hxq_docs_compact(w);
#ifdef _WIN32
            HXREQUIRE_EQ_INT(s, HXQ_E_BUSY); /* the reader has the file open */
#else
            HXREQUIRE_EQ_INT(s, HXQ_OK);
            kept = built_now(w); /* kept by the compaction (7.0), saved in its copy */
            strcpy(at_sync, view(w)); /* a compacted log ends synced */
            if (save && rnd() % 2) { /* the indexes its queries built, saved */
                HXREQUIRE_EQ_INT(hxq_checkpoint(wdb), HXQ_OK);
                kept = built_now(w);
            }
            (*compactions)++;
            synced = compacted = fresh = 1;
            refresh_next = rnd() % 4 != 0; /* most often, a refresh right after */
#endif
        } else if (in_txn) {
            HXREQUIRE_EQ_INT(hxq_docs_refresh(r), HXQ_OK);
            compacted = 0;
            HXCHECK_EQ_STR(view(r), at_sync);
            (*refreshes)++;
        } else {
            HXREQUIRE_EQ_INT(hxq_docs_refresh(r), HXQ_OK);
            /* right after a compaction, every index the writer kept, loaded
             * from the copy's checkpoint (none before 7.0) */
            if (was_fresh) {
                HXCHECK_EQ_INT(built_now(r), (save ? kept : 0));
                if (save && kept) {
                    at_once++;
                    at_once_ix += same_indexes(r, w);
                }
            }
            /* after a compaction, the indexes the writer's last checkpoint
             * saved were loaded, not built: the same entries as the
             * writer's (when it has written nothing since its sync) */
            if (compacted && built_now(r)) {
                loaded_runs++;
                if (synced)
                    compared_ix += same_indexes(r, w);
            }
            compacted = 0;
            HXCHECK_EQ_STR(view(r), at_sync);
            if (synced)
                same_indexes(r, w);
            (*refreshes)++;
        }
    }
    if (in_txn)
        HXREQUIRE_EQ_INT(hxq_docs_rollback(w), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(wdb), HXQ_OK);
    strcpy(at_sync, view(w));
    HXREQUIRE_EQ_INT(hxq_docs_refresh(r), HXQ_OK);
    HXCHECK_EQ_STR(view(r), at_sync);
    close_both(rdb, r);
    close_both(wdb, w);
    with_format = 0;
}

static void random_runs_against_the_writer_body(void)
{
    int refreshes = 0, compactions = 0;
    uint32_t seed;
    for (seed = 1; seed <= 8; seed++)
        random_run(seed * 2654435761u, seed > 6 ? (int)seed - 6 : 0, &refreshes, &compactions);
    hxtests_note("%d refreshes checked, %d compactions under the reader", refreshes,
                 compactions);
    hxtests_note("%d refreshes after a compaction loaded saved indexes, %d compared with "
                 "the writer's",
                 loaded_runs, compared_ix);
    hxtests_note("%d refreshes right after a compaction (7.0), with %d indexes from its copy",
                 at_once, at_once_ix);
    hxtests_note("%d multikey indexes compared with the writer's", multi_compared);
    hxtests_note("%d updates of many documents by the writer", updates);
    HXCHECK(updates > 150);
    HXCHECK(refreshes > 800);
    HXCHECK(multi_compared > 30);
#ifndef _WIN32
    HXCHECK(loaded_runs > 5 && compared_ix > 5);
    HXCHECK(at_once > 10 && at_once_ix > 30);
#endif
}

HXTEST(random_runs_against_the_writer, .timeout_ms = 300000)
{
    test_key = NULL;
    random_runs_against_the_writer_body();
}

HXTEST(random_runs_against_the_writer_encrypted, .timeout_ms = 300000)
{
    tk_run(random_runs_against_the_writer_body);
}

/* ---- allocation failure ---------------------------------------------------------- */

static int stale_runs;

/* A writer changes collections, documents and indexes and syncs (or
 * compacts); a reader with allocation `fail` failing refreshes. It ends
 * up with the old view or the new, never a mix; stale, every call tries
 * again (and fails while memory does); nothing leaks. */
static int nomem_run(long fail, int once, int compact)
{
    const char *p = test_path("docshared4.db");
    counting c;
    hxq_allocator a = counting_allocator(&c, -1);
    hxq_db *wdb = NULL, *rdb = NULL;
    hxq_docs *w = NULL, *r = NULL;
    char old[1 << 13], want[1 << 13];
    hxq_status s;
    uint64_t n;
    int i, saved = 0;

    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE | (compact >= 2 ? HXQ_OPEN_SAVE_INDEXES : 0),
                               NULL, &wdb, &w),
                     HXQ_OK);
    for (i = 0; i < 4; i++) {
        char cn[16];
        sprintf(cn, "c%d", i);
        HXREQUIRE_EQ_INT(hxq_index_create(w, cn, "n"), HXQ_OK);
        HXREQUIRE_EQ_INT(put(w, cn, "x", "{\"n\":1,\"s\":\"b\"}"), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_sync(wdb), HXQ_OK);
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_SHARED, &a, &rdb, &r), HXQ_OK);
    strcpy(old, view(r)); /* builds the reader's indexes */
    for (i = 0; i < 40; i++) {
        char cn[16], id[16], j[48];
        sprintf(cn, "c%d", i % 6); /* c4, c5: new collections */
        sprintf(id, "d%d", i);
        sprintf(j, "{\"n\":%d,\"s\":\"%c\"}", i, (char)('a' + i % 3));
        HXREQUIRE_EQ_INT(put(w, cn, id, j), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_index_create(w, "c5", "s"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_coll_drop(w, "c0"), HXQ_OK);
    if (compact == 3) { /* built before: the compaction keeps them, its copy saves them */
        view(w);
        saved = built_now(w);
        HXCHECK(saved > 0);
    }
    if (compact) {
        HXREQUIRE_EQ_INT(hxq_docs_compact(w), HXQ_OK);
    }
    if (compact == 3)
        HXCHECK_EQ_INT(built_now(w), saved);
    if (compact == 2) { /* indexes built again and saved, then more writes */
        view(w);
        saved = built_now(w);
        HXCHECK(saved > 0);
        HXREQUIRE_EQ_INT(hxq_checkpoint(wdb), HXQ_OK);
        HXREQUIRE_EQ_INT(put(w, "c1", "y", "{\"n\":7,\"s\":\"c\"}"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_doc_delete(w, "c2", "d2", 2), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_sync(wdb), HXQ_OK);
    strcpy(want, view(w));

    c.calls = 0;
    c.fail_after = fail;
    c.fail_once = once;
    s = hxq_docs_refresh(r);
    if (s != HXQ_OK) {
        HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
        stale_runs += r->stale;
        if (r->stale && !once) { /* every call tries again, and fails */
            hxq_cursor *cur = NULL;
            void *doc = NULL;
            HXCHECK_EQ_INT(hxq_coll_info(r, "c1", &n), HXQ_E_NOMEM);
            HXCHECK_EQ_INT(hxq_doc_scan(r, "c1", &cur), HXQ_E_NOMEM);
            HXCHECK_EQ_INT(hxq_doc_get(r, "c1", "x", 1, &doc, NULL), HXQ_E_NOMEM);
            {
                hxq_dsnap *ds = (hxq_dsnap *)&ds;
                HXCHECK_EQ_INT(hxq_docs_snapshot(r, &ds), HXQ_E_NOMEM);
                HXCHECK(ds == NULL);
            }
        }
        if (r->stale && once && fail % 2) { /* the first call after learns them again */
            hxq_cursor *cur = NULL;
            HXCHECK_EQ_INT(hxq_doc_scan(r, "c5", &cur), HXQ_OK); /* a new one */
            HXCHECK(!r->stale);
            hxq_cursor_close(cur);
        } else if (r->stale && once) { /* ... a snapshot too: of what it learned */
            hxq_dsnap *ds = NULL;
            HXCHECK_EQ_INT(hxq_docs_snapshot(r, &ds), HXQ_OK);
            HXCHECK(!r->stale);
            HXCHECK_EQ_INT(hxq_dsnap_coll_info(ds, "c5", &n), HXQ_OK);
            HXCHECK_EQ_INT(hxq_dsnap_coll_info(ds, "c0", &n), HXQ_NOT_FOUND);
            HXCHECK_EQ_INT(hxq_dsnap_close(ds), HXQ_OK);
        }
        c.paused = 1; /* the next call learns the collections again */
        {
            const char *got = view(r);
            HXCHECK(strcmp(got, old) == 0 || strcmp(got, want) == 0);
        }
        c.paused = 0;
    } else {
        c.paused = 1;
        if (compact >= 2) /* loaded from the checkpoint, not built */
            HXCHECK_EQ_INT(built_now(r), saved);
        HXCHECK_EQ_STR(view(r), want);
        c.paused = 0;
    }
    c.fail_after = -1;
    HXCHECK_EQ_INT(hxq_docs_refresh(r), HXQ_OK);
    HXCHECK_EQ_STR(view(r), want);
    close_both(rdb, r);
    close_both(wdb, w);
    HXCHECK_EQ_UINT(c.live, 0);
    HXCHECK_EQ_UINT(c.bytes, 0);
    return c.failures > 0;
}

static void allocation_failures_body(void)
{
    int once, compact;
#ifdef _WIN32
    for (compact = 0; compact < 1; compact++) /* no compaction under a reader */
#else
    for (compact = 0; compact < 4; compact++) /* 2, 3: with saved indexes */
#endif
        for (once = 0; once < 2; once++) {
            long fail;
            for (fail = 0; nomem_run(fail, once, compact); fail++)
                HXREQUIRE(fail < 100000);
            hxtests_note("%s, %s: %ld allocation points",
                         compact == 3   ? "after a compaction keeping indexes"
                         : compact == 2 ? "after a compaction and a checkpoint saving indexes"
                         : compact      ? "after a compaction"
                                      : "appended",
                         once ? "once" : "from there on", fail);
        }
    hxtests_note("%d runs left the docs handle stale", stale_runs);
    HXCHECK(stale_runs > 3); /* fewer since refreshes follow notes */
}

HXTEST(allocation_failures, .timeout_ms = 300000)
{
    test_key = NULL;
    allocation_failures_body();
}

HXTEST(allocation_failures_encrypted, .timeout_ms = 300000)
{
    tk_run(allocation_failures_body);
}

HXTESTS_MAIN()
