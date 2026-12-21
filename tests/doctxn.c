/*
 * doctxn: documents in transactions (milestone 18). Commit and rollback
 * through the docs handle; what a rollback puts back (documents,
 * collections and their counts, number ids, index declarations, built
 * indexes); the status rules between docs and plain transactions; a
 * collection drop that is atomic; a transaction cut at every byte;
 * random runs where queries on a database with indexes, one without, and
 * a model agree after every commit and rollback; and allocation failure
 * at every step.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "hxq_doc.h"
#include "hxq_doc_internal.h"
#include "test_alloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- a RAM storage whose bytes the test can read --------------------------------- */

typedef struct
{
    hxq_storage inner;
} ram;

static int r_read(void *ctx, uint64_t at, void *buf, size_t n)
{
    ram *r = (ram *)ctx;
    return r->inner.read(r->inner.ctx, at, buf, n);
}
static int r_append(void *ctx, const void *buf, size_t n, uint64_t *off)
{
    ram *r = (ram *)ctx;
    return r->inner.append(r->inner.ctx, buf, n, off);
}
static int r_size(void *ctx, uint64_t *size)
{
    ram *r = (ram *)ctx;
    return r->inner.size(r->inner.ctx, size);
}
static int r_sync(void *ctx)
{
    ram *r = (ram *)ctx;
    return r->inner.sync(r->inner.ctx);
}
static int r_truncate(void *ctx, uint64_t size)
{
    ram *r = (ram *)ctx;
    return r->inner.truncate(r->inner.ctx, size);
}
static void r_close(void *ctx)
{
    (void)ctx;
}

static hxq_storage ram_new(ram *r, const uint8_t *img, size_t n)
{
    hxq_storage st;
    uint64_t off;
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &r->inner), HXQ_OK);
    if (n)
        HXREQUIRE_EQ_INT(r->inner.append(r->inner.ctx, img, n, &off), 0);
    st.read = r_read;
    st.append = r_append;
    st.size = r_size;
    st.sync = r_sync;
    st.truncate = r_truncate;
    st.close = r_close;
    st.ctx = r;
    return st;
}

static size_t ram_image(ram *r, uint8_t **img)
{
    uint64_t n = 0;
    r->inner.size(r->inner.ctx, &n);
    *img = (uint8_t *)malloc((size_t)n + 1);
    HXREQUIRE(*img != NULL);
    HXREQUIRE_EQ_INT(r->inner.read(r->inner.ctx, 0, *img, (size_t)n), 0);
    return (size_t)n;
}

static void ram_free(ram *r)
{
    r->inner.close(r->inner.ctx);
}

static hxq_status open_on(hxq_storage *st, uint32_t flags, hxq_db **db,
                          hxq_docs **d)
{
    hxq_options o;
    hxq_status s;
    hxq_options_init(&o);
    o.storage = st;
    o.flags = flags;
    s = hxq_open(NULL, &o, db);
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

/* ---- helpers --------------------------------------------------------------------- */

static hxq_status put(hxq_docs *d, const char *c, const char *id, const char *json)
{
    return hxq_doc_put_json(d, c, id, (uint32_t)strlen(id), json, strlen(json), NULL);
}

static hxq_status del(hxq_docs *d, const char *c, const char *id)
{
    return hxq_doc_delete(d, c, id, (uint32_t)strlen(id));
}

static uint64_t insert(hxq_docs *d, const char *c, const char *json)
{
    uint64_t id = 0;
    HXCHECK_EQ_INT(hxq_doc_insert_json(d, c, json, strlen(json), &id, NULL), HXQ_OK);
    return id;
}

/* Everything the docs handle shows: each collection's name, count and
 * index paths, then each query's ids in order (number ids as #n), as one
 * string. */
static const char *state(hxq_docs *d)
{
    static char out[1 << 15];
    size_t at = 0;
    uint32_t i, j;
    const char *name;
    uint64_t count;
    out[0] = 0;
    for (i = 0; hxq_coll_at(d, i, &name, &count) == HXQ_OK; i++) {
        const char *p;
        hxq_query *q = NULL;
        hxq_cursor *cur = NULL;
        const void *id;
        uint32_t idlen;
        const void *doc;
        size_t dl;
        char nm[300];
        strcpy(nm, name); /* the pointer may not outlive what follows */
        at += (size_t)sprintf(out + at, "%s(%llu)[", nm, (unsigned long long)count);
        for (j = 0; hxq_index_at(d, nm, j, &p) == HXQ_OK; j++)
            at += (size_t)sprintf(out + at, "%s ", p);
        at += (size_t)sprintf(out + at, "]:");
        HXREQUIRE_EQ_INT(hxq_query_parse(d, "order by n, s", 13, &q, NULL, NULL), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_open(d, nm, q, &cur), HXQ_OK);
        while (hxq_cursor_next(cur, &id, &idlen, &doc, &dl) == HXQ_OK) {
            HXREQUIRE(at + idlen + 40 < sizeof out);
            if (idlen == 8 && ((const uint8_t *)id)[0] == 0) {
                uint64_t v = 0;
                int k;
                for (k = 0; k < 8; k++)
                    v = v << 8 | ((const uint8_t *)id)[k];
                at += (size_t)sprintf(out + at, "#%llu,", (unsigned long long)v);
            } else {
                memcpy(out + at, id, idlen);
                at += idlen;
                at += (size_t)sprintf(out + at, "/%u,", (unsigned)dl);
            }
        }
        hxq_cursor_close(cur);
        hxq_query_free(q);
        at += (size_t)sprintf(out + at, ";");
    }
    return out;
}

/* The plan of `order by n` on collection c: 2 if the index on n gives it. */
static int plan_mode(hxq_docs *d, const char *c)
{
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    int mode = -1;
    HXREQUIRE_EQ_INT(hxq_query_parse(d, "order by n", 10, &q, NULL, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_open(d, c, q, &cur), HXQ_OK);
    if (!hxq__cursor_plan(cur, &mode, NULL))
        mode = -1;
    hxq_cursor_close(cur);
    hxq_query_free(q);
    return mode;
}

/* A database with two collections, an index on one, its index built. */
static void setup(hxq_storage *st, hxq_db **db, hxq_docs **d)
{
    HXREQUIRE_EQ_INT(open_on(st, 0, db, d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(*d, "people", "n"), HXQ_OK);
    HXREQUIRE_EQ_INT(put(*d, "people", "ann", "{\"n\":31,\"s\":\"a\"}"), HXQ_OK);
    HXREQUIRE_EQ_INT(put(*d, "people", "bob", "{\"n\":25}"), HXQ_OK);
    HXREQUIRE(insert(*d, "people", "{\"n\":40}") == 1);
    HXREQUIRE_EQ_INT(put(*d, "pets", "rex", "{\"n\":3}"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(*d, "pets", "n"), HXQ_OK);
    HXREQUIRE_EQ_INT(plan_mode(*d, "people"), 2); /* builds them */
    HXREQUIRE_EQ_INT(plan_mode(*d, "pets"), 2);
}

/* ---- basics ---------------------------------------------------------------------- */

HXTEST(commit_keeps_everything)
{
    ram r;
    hxq_storage st = ram_new(&r, NULL, 0);
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    char after[1 << 12];

    setup(&st, &db, &d);
    HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
    HXCHECK_EQ_INT(put(d, "people", "cy", "{\"n\":7}"), HXQ_OK);
    HXCHECK_EQ_INT(del(d, "people", "bob"), HXQ_OK);
    HXCHECK(insert(d, "people", "{\"n\":1}") == 2);
    HXCHECK_EQ_INT(put(d, "new", "x", "{\"n\":0}"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_coll_create(d, "empty"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "new", "n"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_drop(d, "pets", "n"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_put(db, "plain", 5, "kv", 2), HXQ_OK);
    /* Reads and queries see it all. */
    strcpy(after, state(d));
    HXCHECK_EQ_STR(after, "empty(0)[]:;new(1)[n ]:x/4,;"
                          "people(4)[n ]:#2,cy/4,ann/9,#1,;pets(1)[]:rex/4,;");
    HXCHECK_EQ_INT(plan_mode(d, "people"), 2);
    HXCHECK_EQ_INT(hxq_docs_commit(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_commit(d), HXQ_E_INVALID);
    HXCHECK_EQ_STR(state(d), after);
    close_both(db, d);

    HXREQUIRE_EQ_INT(open_on(&st, 0, &db, &d), HXQ_OK);
    HXCHECK_EQ_STR(state(d), after);
    HXCHECK_EQ_INT(hxq_exists(db, "plain", 5), HXQ_OK);
    HXCHECK(insert(d, "people", "{\"n\":2}") == 3);
    close_both(db, d);
    ram_free(&r);
}

HXTEST(rollback_puts_everything_back)
{
    ram r;
    hxq_storage st = ram_new(&r, NULL, 0);
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    char before[1 << 12];
    hxq_stats s0, s1;

    setup(&st, &db, &d);
    strcpy(before, state(d));
    HXCHECK_EQ_INT(hxq_get_stats(db, &s0), HXQ_OK);

    HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
    HXCHECK_EQ_INT(put(d, "people", "ann", "{\"n\":99}"), HXQ_OK);
    HXCHECK_EQ_INT(del(d, "people", "bob"), HXQ_OK);
    HXCHECK(insert(d, "people", "{\"n\":1}") == 2);
    HXCHECK(insert(d, "people", "{\"n\":2}") == 3);
    HXCHECK_EQ_INT(del(d, "pets", "rex"), HXQ_OK);
    HXCHECK_EQ_INT(put(d, "new", "x", "{\"n\":0}"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "new", "n"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "people", "s"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_coll_create(d, "empty"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_coll_drop(d, "pets"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_put(db, "plain", 5, "kv", 2), HXQ_OK);
    HXCHECK(strcmp(state(d), before) != 0);
    HXCHECK_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_rollback(d), HXQ_E_INVALID);

    HXCHECK_EQ_STR(state(d), before);
    HXCHECK_EQ_INT(hxq_get_stats(db, &s1), HXQ_OK);
    HXCHECK_EQ_UINT(s1.log_bytes, s0.log_bytes);
    HXCHECK_EQ_UINT(s1.keys, s0.keys);
    HXCHECK_EQ_INT(hxq_exists(db, "plain", 5), HXQ_NOT_FOUND);
    /* The number ids handed out in it are handed out again. */
    HXCHECK(insert(d, "people", "{\"n\":5}") == 2);
    HXCHECK_EQ_INT(plan_mode(d, "people"), 2);
    HXCHECK_EQ_INT(plan_mode(d, "pets"), 2);
    close_both(db, d);
    ram_free(&r);
}

HXTEST(untouched_collections_keep_their_built_indexes)
{
    ram r;
    hxq_storage st = ram_new(&r, NULL, 0);
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    const hxq__collection *c;

    setup(&st, &db, &d);
    HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
    HXCHECK_EQ_INT(put(d, "people", "zed", "{\"n\":2}"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq__docs_coll(d, "pets", &c), HXQ_OK);
    HXCHECK(c->ix[0].ix != NULL); /* kept */
    HXREQUIRE_EQ_INT(hxq__docs_coll(d, "people", &c), HXQ_OK);
    HXCHECK(c->ix[0].ix == NULL); /* built again when wanted */
    HXCHECK_EQ_INT(plan_mode(d, "people"), 2);
    HXCHECK(c->ix[0].ix != NULL);
    close_both(db, d);
    ram_free(&r);
}

HXTEST(index_declarations_put_back_with_their_trees)
{
    ram r;
    hxq_storage st = ram_new(&r, NULL, 0);
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    char before[1 << 12];
    const char *p = NULL;
    int i;

    HXREQUIRE_EQ_INT(open_on(&st, 0, &db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "s"), HXQ_OK);
    for (i = 0; i < 20; i++) { /* n and s in opposite orders */
        char j[48];
        sprintf(j, "{\"n\":%d,\"s\":%d}", i, 100 - i);
        insert(d, "c", j);
    }
    HXREQUIRE_EQ_INT(plan_mode(d, "c"), 2); /* builds both */
    strcpy(before, state(d));

    /* Only declarations change: no document is written. */
    HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "n"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_at(d, "c", 0, &p), HXQ_OK);
    HXCHECK(p && strcmp(p, "n") == 0);
    HXCHECK_EQ_STR(state(d), before);
    HXCHECK_EQ_INT(plan_mode(d, "c"), 2);

    HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "n"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK); /* now second */
    HXCHECK_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
    HXCHECK_EQ_STR(state(d), before);
    close_both(db, d);
    ram_free(&r);
}

HXTEST(status_rules)
{
    ram r, r2;
    hxq_storage st = ram_new(&r, NULL, 0), st2;
    hxq_db *db = NULL;
    hxq_docs *d = NULL, *d2 = NULL;
    hxq_cursor *cur = NULL;
    uint8_t *img;
    size_t n;

    HXCHECK_EQ_INT(hxq_docs_begin(NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_docs_commit(NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_docs_rollback(NULL), HXQ_E_INVALID);
    setup(&st, &db, &d);
    HXCHECK_EQ_INT(hxq_docs_commit(d), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_docs_rollback(d), HXQ_E_INVALID);

    /* A plain transaction is refused while a docs handle is attached. */
    HXCHECK_EQ_INT(hxq_begin(db), HXQ_E_BUSY);
    HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_begin(d), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_begin(db), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_commit(db), HXQ_E_BUSY);   /* the layer ends it */
    HXCHECK_EQ_INT(hxq_rollback(db), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_sync(db), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_docs_compact(d), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_docs_open(db, &d2), HXQ_E_BUSY);
    HXCHECK_EQ_INT(put(d, "people", "cy", "{\"n\":1}"), HXQ_OK);

    /* Not under a cursor. */
    HXREQUIRE_EQ_INT(hxq_doc_scan(d, "people", &cur), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_commit(d), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_docs_rollback(d), HXQ_E_BUSY);
    hxq_cursor_close(cur);
    HXCHECK_EQ_INT(hxq_docs_commit(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_doc_scan(d, "people", &cur), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_begin(d), HXQ_E_BUSY);
    hxq_cursor_close(cur);

    /* Not with a second docs handle attached. */
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d2), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_begin(d), HXQ_E_BUSY);
    hxq_docs_close(d2);

    /* hxq_docs_close rolls back. */
    HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
    HXCHECK_EQ_INT(put(d, "people", "dee", "{\"n\":1}"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXCHECK_EQ_INT(del(d, "people", "dee"), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(del(d, "people", "cy"), HXQ_OK);
    close_both(db, d);

    /* Read-only. */
    n = ram_image(&r, &img);
    st2 = ram_new(&r2, img, n);
    HXREQUIRE_EQ_INT(open_on(&st2, HXQ_OPEN_READONLY, &db, &d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_begin(d), HXQ_E_READONLY);
    HXCHECK_EQ_INT(hxq_docs_commit(d), HXQ_E_INVALID);
    close_both(db, d);
    free(img);
    ram_free(&r2);
    ram_free(&r);
}

/* ---- a collection drop, all or nothing ---------------------------------------- */

HXTEST(a_drop_in_a_transaction_is_atomic)
{
    ram r;
    hxq_storage st = ram_new(&r, NULL, 0);
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    char before[1 << 13], after[1 << 13];
    uint8_t *img;
    size_t n, start, cut;
    int i;
    uint64_t start64;

    HXREQUIRE_EQ_INT(open_on(&st, 0, &db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "big", "n"), HXQ_OK);
    for (i = 0; i < 60; i++) {
        char j[40];
        sprintf(j, "{\"n\":%d}", i % 7);
        insert(d, "big", j);
    }
    HXREQUIRE_EQ_INT(put(d, "other", "o", "{\"n\":1}"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    strcpy(before, state(d));
    {
        hxq_stats s;
        hxq_get_stats(db, &s);
        start64 = s.log_bytes;
    }
    start = (size_t)start64;

    HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_coll_drop(d, "big"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
    HXCHECK_EQ_STR(state(d), before);

    HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_coll_drop(d, "big"), HXQ_OK);
    HXCHECK_EQ_INT(put(d, "other", "p", "{\"n\":2}"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_commit(d), HXQ_OK);
    strcpy(after, state(d));
    HXCHECK(strstr(after, "big") == NULL);
    close_both(db, d); /* its marker: the image ends with 36 bytes past the commit */

    n = ram_image(&r, &img);
    /* Cut anywhere in the transaction: the drop and the put, or neither. */
    for (cut = start; cut <= n; cut += (cut < n - 64 ? 7 : 1)) {
        ram r2;
        hxq_storage st2 = ram_new(&r2, img, cut);
        HXREQUIRE_EQ_INT(open_on(&st2, HXQ_OPEN_READONLY, &db, &d), HXQ_OK);
        HXCHECK_EQ_STR(state(d), cut >= n - HXQ_SYNC4_SIZE ? after : before);
        close_both(db, d);
        ram_free(&r2);
    }
    free(img);
    ram_free(&r);
}

/* ---- random runs: indexes, no indexes, and a model agree ----------------------- */

#define NID 40

typedef struct
{
    int present;
    int n;
    int s; /* -1: no "s" */
} mdoc;

static uint32_t rng;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

/* The ids of collection c that `n >= lo and n < hi order by n desc` gives,
 * from the model. */
static const char *model_query(const mdoc *m, int lo, int hi)
{
    static char out[1024];
    int order[NID], k = 0, i, j;
    size_t at = 0;
    for (i = 0; i < NID; i++)
        if (m[i].present && m[i].n >= lo && m[i].n < hi)
            order[k++] = i;
    for (i = 1; i < k; i++) /* by n desc, then id ascending */
        for (j = i; j > 0; j--) {
            const mdoc *a = &m[order[j - 1]], *b = &m[order[j]];
            if (a->n > b->n || (a->n == b->n && order[j - 1] < order[j]))
                break;
            {
                int t = order[j];
                order[j] = order[j - 1];
                order[j - 1] = t;
            }
        }
    out[0] = 0;
    for (i = 0; i < k; i++)
        at += (size_t)sprintf(out + at, "d%02d,", order[i]);
    return out;
}

static const char *db_query(hxq_docs *d, int lo, int hi)
{
    static char out[1024];
    char text[96];
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id;
    uint32_t idlen;
    size_t at = 0;
    hxq_status s;
    out[0] = 0;
    sprintf(text, "n >= %d and n < %d order by n desc", lo, hi);
    HXREQUIRE_EQ_INT(hxq_query_parse(d, text, strlen(text), &q, NULL, NULL), HXQ_OK);
    s = hxq_query_open(d, "c", q, &cur);
    if (s == HXQ_NOT_FOUND) {
        hxq_query_free(q);
        return out;
    }
    HXREQUIRE_EQ_INT(s, HXQ_OK);
    while (hxq_cursor_next(cur, &id, &idlen, NULL, NULL) == HXQ_OK) {
        memcpy(out + at, id, idlen);
        at += idlen;
        out[at++] = ',';
    }
    out[at] = 0;
    hxq_cursor_close(cur);
    hxq_query_free(q);
    return out;
}

HXTEST(random_transactions_with_and_without_indexes, .timeout_ms = 120000)
{
    ram ra, rb;
    hxq_storage sa = ram_new(&ra, NULL, 0), sb = ram_new(&rb, NULL, 0);
    hxq_db *dba = NULL, *dbb = NULL;
    hxq_docs *a = NULL, *b = NULL;
    static mdoc m[NID], saved[NID];
    int step, in_txn = 0, commits = 0, rollbacks = 0, checks = 0;

    rng = 0xD0C5u;
    HXREQUIRE_EQ_INT(open_on(&sa, 0, &dba, &a), HXQ_OK);
    HXREQUIRE_EQ_INT(open_on(&sb, 0, &dbb, &b), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(a, "c", "n"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_coll_create(b, "c"), HXQ_OK);
    for (step = 0; step < 20000; step++) {
        uint32_t r = rnd() % 100;
        int i = (int)(rnd() % NID);
        char id[8];
        sprintf(id, "d%02d", i);
        if (r < 4 && !in_txn) {
            HXREQUIRE_EQ_INT(hxq_docs_begin(a), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_docs_begin(b), HXQ_OK);
            memcpy(saved, m, sizeof m);
            in_txn = 1;
        } else if (r < 7 && in_txn) {
            if (r % 2) {
                HXREQUIRE_EQ_INT(hxq_docs_commit(a), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_docs_commit(b), HXQ_OK);
                commits++;
            } else {
                HXREQUIRE_EQ_INT(hxq_docs_rollback(a), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_docs_rollback(b), HXQ_OK);
                memcpy(m, saved, sizeof m);
                rollbacks++;
            }
            in_txn = 0;
        } else if (r < 9) { /* queries: both databases and the model agree */
            int lo = (int)(rnd() % 50), hi = lo + (int)(rnd() % 50);
            const char *want = model_query(m, lo, hi);
            HXCHECK_EQ_STR(db_query(a, lo, hi), want);
            HXCHECK_EQ_STR(db_query(b, lo, hi), want);
            checks++;
        } else if (r < 10 && !in_txn) { /* reopen a: indexes from scratch */
            close_both(dba, a);
            HXREQUIRE_EQ_INT(open_on(&sa, 0, &dba, &a), HXQ_OK);
        } else if (r < 70) {
            char j[64];
            m[i].present = 1;
            m[i].n = (int)(rnd() % 60);
            m[i].s = (int)(rnd() % 3) - 1;
            if (m[i].s < 0)
                sprintf(j, "{\"n\":%d}", m[i].n);
            else
                sprintf(j, "{\"n\":%d,\"s\":%d}", m[i].n, m[i].s);
            HXREQUIRE_EQ_INT(put(a, "c", id, j), HXQ_OK);
            HXREQUIRE_EQ_INT(put(b, "c", id, j), HXQ_OK);
        } else {
            hxq_status want = m[i].present ? HXQ_OK : HXQ_NOT_FOUND;
            HXREQUIRE_EQ_INT(del(a, "c", id), want);
            HXREQUIRE_EQ_INT(del(b, "c", id), want);
            m[i].present = 0;
        }
    }
    close_both(dba, a);
    close_both(dbb, b);
    ram_free(&ra);
    ram_free(&rb);
    hxtests_note("%d commits, %d rollbacks, %d queries", commits, rollbacks, checks);
    HXCHECK(commits > 50 && rollbacks > 50 && checks > 500);
}

/* ---- allocation failure ----------------------------------------------------------- */

/* A transaction over several collections with indexes, with allocation
 * number `fail` failing (once, or from there on). The begin, a write or
 * the commit may fail for memory; a rollback never does; whatever
 * happened, the state is the one before the transaction or after it, as
 * the statuses said, and nothing leaks. Returns whether the run failed a
 * call. */
static int nomem_run(long fail, int once, int commit)
{
    counting c;
    hxq_allocator al = counting_allocator(&c, -1);
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    char before[1 << 12], expect[1 << 12];
    hxq_status s;
    int i, all_ok = 1;

    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.alloc = &al;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    for (i = 0; i < 6; i++) {
        char cname[16], j[32];
        sprintf(cname, "c%d", i);
        HXREQUIRE_EQ_INT(hxq_index_create(d, cname, "n"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_index_create(d, cname, "s"), HXQ_OK);
        sprintf(j, "{\"n\":%d}", i);
        insert(d, cname, j);
        HXREQUIRE_EQ_INT(plan_mode(d, cname), 2);
    }
    strcpy(before, state(d));

    c.calls = 0;
    c.fail_after = fail;
    c.fail_once = once;
    s = hxq_docs_begin(d);
    if (s != HXQ_OK) {
        HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
        all_ok = 0;
        c.paused = 1;
        HXCHECK_EQ_STR(state(d), before); /* nothing begun */
        HXCHECK_EQ_INT(hxq_docs_commit(d), HXQ_E_INVALID);
        c.paused = 0;
    } else {
        for (i = 0; i < 30; i++) {
            char cname[16], j[40];
            sprintf(cname, "c%d", i % 8); /* c6, c7: new collections */
            sprintf(j, "{\"n\":%d,\"s\":\"%d\"}", 100 + i, i);
            s = hxq_doc_insert_json(d, cname, j, strlen(j), NULL, NULL);
            if (s != HXQ_OK) {
                HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
                all_ok = 0;
            }
        }
        s = hxq_index_create(d, "c7", "n");
        if (s != HXQ_OK) {
            HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
            all_ok = 0;
        }
        c.paused = 1;
        strcpy(expect, state(d));
        c.paused = 0;
        if (commit) {
            s = hxq_docs_commit(d);
            if (s != HXQ_OK) { /* the RAM log could not grow: still open */
                HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
                c.fail_after = -1;
                HXCHECK_EQ_INT(hxq_docs_commit(d), HXQ_OK);
            }
        } else {
            HXCHECK_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
            strcpy(expect, before);
        }
        c.paused = 1;
        HXCHECK_EQ_STR(state(d), expect);
        c.paused = 0;
    }
    (void)all_ok;
    c.fail_after = -1;
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_UINT(c.live, 0);
    HXCHECK_EQ_UINT(c.bytes, 0);
    return c.failures > 0;
}

HXTEST(allocation_failures, .timeout_ms = 120000)
{
    int once, commit;
    for (commit = 0; commit < 2; commit++)
        for (once = 0; once < 2; once++) {
            long fail;
            for (fail = 0; nomem_run(fail, once, commit); fail++)
                HXREQUIRE(fail < 100000);
            hxtests_note("%s, %s: %ld allocation points", commit ? "commit" : "rollback",
                         once ? "once" : "from there on", fail);
        }
}

HXTESTS_MAIN()
