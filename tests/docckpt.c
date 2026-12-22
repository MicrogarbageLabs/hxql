/*
 * docckpt: documents from checkpoints (milestone 22). A docs open starts
 * from the collections a checkpoint carries and the store's notes of what
 * followed; a shared reader's docs refresh follows the notes record by
 * record, keeping built indexes. Both must give exactly what learning
 * everything again (milestone 20's rebuild) gives: the collections, their
 * counts, index declarations and query results, with and without built
 * indexes; number ids never go back. A refresh that cannot follow the
 * notes (memory) falls back to the rebuild.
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

static char path_buf[1024];

static const char *test_path(const char *name)
{
    snprintf(path_buf, sizeof path_buf, "%s/%s", hxtests_dir(), name);
    remove(path_buf);
    return path_buf;
}

static hxq_status open_both(const char *p, uint32_t flags, uint32_t ckpt,
                            const hxq_allocator *a, hxq_db **db, hxq_docs **d)
{
    hxq_options o;
    hxq_status s;
    hxq_options_init(&o);
    o.flags = flags;
    o.checkpoint_bytes = ckpt;
    o.alloc = a;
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

static void run(hxq_docs *d, const char *coll, const char *text, char *out,
                size_t *at, size_t cap)
{
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id;
    uint32_t idlen;
    HXREQUIRE_EQ_INT(hxq_query_parse(d, text, strlen(text), &q, NULL, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_open(d, coll, q, &cur), HXQ_OK);
    while (hxq_cursor_next(cur, &id, &idlen, NULL, NULL) == HXQ_OK) {
        HXREQUIRE(*at + idlen + 8 < cap);
        if (idlen == 8 && ((const uint8_t *)id)[0] == 0) {
            *at += (size_t)sprintf(out + *at, "#%u,", (unsigned)((const uint8_t *)id)[7]);
        } else {
            memcpy(out + *at, id, idlen);
            *at += idlen;
            out[(*at)++] = ',';
        }
    }
    out[*at] = 0;
    hxq_cursor_close(cur);
    hxq_query_free(q);
}

/* The collections, counts, index declarations, and three queries each
 * (which use built indexes when there are). */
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
        run(d, nm, "s = \"b\" order by s", out, &at, sizeof out);
        at += (size_t)sprintf(out + at, ";");
    }
    return out;
}

/* Next number ids: from a checkpoint they never go back, so they are at
 * least what reading everything gives. */
static void ids_at_least(hxq_docs *fast, hxq_docs *full)
{
    uint32_t i;
    HXREQUIRE_EQ_UINT(fast->n, full->n);
    for (i = 0; i < fast->n; i++) {
        uint64_t a = fast->c[i].next_id, b = full->c[i].next_id;
        HXCHECK(a == 0 || (b != 0 && a >= b));
    }
}

/* ---- random writing, then the two kinds of open ------------------------------ */

static uint32_t rng;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

static const char *const colls[3] = { "c", "d", "e" };
static const char *const paths[2] = { "n", "s" };

/* One random step of a writer. */
static void step(hxq_db *db, hxq_docs *w, int *in_txn, int *syncs)
{
    uint32_t k = rnd() % 100;
    const char *c = colls[rnd() % 3];
    char id[8], j[64];
    sprintf(id, "i%u", rnd() % 12);
    if (k < 40) {
        sprintf(j, "{\"n\":%u,\"s\":\"%c\"}", rnd() % 40, (char)('a' + rnd() % 3));
        HXREQUIRE_EQ_INT(put(w, c, id, j), HXQ_OK);
    } else if (k < 50) {
        sprintf(j, "{\"n\":%u}", rnd() % 40);
        HXREQUIRE_EQ_INT(hxq_doc_insert_json(w, c, j, strlen(j), NULL, NULL), HXQ_OK);
    } else if (k < 62) {
        hxq_status s = hxq_doc_delete(w, c, id, (uint32_t)strlen(id));
        HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
    } else if (k < 65) {
        HXREQUIRE_EQ_INT(hxq_index_create(w, c, paths[rnd() % 2]), HXQ_OK);
    } else if (k < 67) {
        hxq_status s = hxq_index_drop(w, c, paths[rnd() % 2]);
        HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
    } else if (k < 68) {
        hxq_status s = hxq_coll_drop(w, c);
        HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
    } else if (k < 69) {
        HXREQUIRE_EQ_INT(hxq_coll_create(w, c), HXQ_OK);
    } else if (k < 73 && !*in_txn) {
        HXREQUIRE_EQ_INT(hxq_docs_begin(w), HXQ_OK);
        *in_txn = 1;
    } else if (k < 77 && *in_txn) {
        HXREQUIRE_EQ_INT(k % 2 ? hxq_docs_commit(w) : hxq_docs_rollback(w), HXQ_OK);
        *in_txn = 0;
    } else if (k < 83 && !*in_txn) {
        HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        (*syncs)++;
    } else if (k < 86 && !*in_txn) {
        HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
        (*syncs)++;
    } else if (k < 87 && !*in_txn) {
        hxq_status s = hxq_docs_compact(w);
#ifdef _WIN32
        if (s == HXQ_E_BUSY) /* a shared reader has the file open */
            return;
#endif
        HXREQUIRE_EQ_INT(s, HXQ_OK);
        (*syncs)++; /* a compacted log ends synced */
    }
}

HXTEST(docs_open_from_a_checkpoint_is_a_full_read, .timeout_ms = 300000)
{
    const char *p = test_path("docckpt1.db");
    char fastv[1 << 15];
    uint32_t seed;
    int compared = 0, from_ckpt = 0;
    for (seed = 1; seed <= 8; seed++) {
        hxq_db *db = NULL;
        hxq_docs *w = NULL;
        int i, in_txn = 0, syncs = 0;
        uint32_t every = seed % 2 ? 1 : 4000;
        remove(p);
        rng = seed * 2654435761u;
        HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE, every, NULL, &db, &w), HXQ_OK);
        for (i = 0; i < 1200; i++) {
            step(db, w, &in_txn, &syncs);
            if (i % 60 == 59 && !in_txn) { /* close, and open both ways */
                hxq_db *fdb = NULL, *gdb = NULL;
                hxq_docs *fd = NULL, *gd = NULL;
                uint64_t so;
                uint32_t sl;
                close_both(db, w);
                {
                    hxq_options o;
                    hxq_options_init(&o);
                    o.flags = HXQ_OPEN_READONLY;
                    HXREQUIRE_EQ_INT(hxq_open(p, &o, &fdb), HXQ_OK);
                    from_ckpt += hxq__db_section(fdb, &so, &sl);
                    HXREQUIRE_EQ_INT(hxq_docs_open(fdb, &fd), HXQ_OK);
                }
                HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_READONLY | HXQ_OPEN_CHECK_ALL, 0,
                                           NULL, &gdb, &gd),
                                 HXQ_OK);
                strcpy(fastv, view(fd));
                HXCHECK_EQ_STR(fastv, view(gd));
                ids_at_least(fd, gd);
                compared++;
                close_both(fdb, fd);
                close_both(gdb, gd);
                HXREQUIRE_EQ_INT(open_both(p, 0, every, NULL, &db, &w), HXQ_OK);
                HXCHECK_EQ_STR(view(w), fastv); /* and it writes on from there */
            }
        }
        if (in_txn)
            HXREQUIRE_EQ_INT(hxq_docs_rollback(w), HXQ_OK);
        close_both(db, w);
    }
    hxtests_note("%d opens compared, %d of them from a checkpoint's collections",
                 compared, from_ckpt);
    HXCHECK(compared >= 100 && from_ckpt > compared / 2);
}

/* A section from one docs handle only: with two attached, none (they
 * could disagree), and a docs open then reads everything. */
HXTEST(a_section_only_from_one_docs_handle)
{
    const char *p = test_path("docckpt2.db");
    hxq_db *db = NULL;
    hxq_docs *w = NULL, *w2 = NULL;
    uint64_t so;
    uint32_t sl;
    hxq_options o;
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE, 0, NULL, &db, &w), HXQ_OK);
    HXREQUIRE_EQ_INT(put(w, "c", "a", "{\"n\":1}"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &w2), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(w2), HXQ_OK);
    close_both(db, w);
    hxq_options_init(&o);
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq__db_section(db, &so, &sl), 0);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &w), HXQ_OK);
    HXCHECK_EQ_INT(hxq_checkpoint(db), HXQ_OK); /* one handle: a section */
    close_both(db, w);
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq__db_section(db, &so, &sl), 1);
    /* A write of a document key through another handle before the docs
     * open would make the notes untrue: none is possible without one. */
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &w), HXQ_OK);
    HXCHECK_EQ_UINT(w->n, 1);
    close_both(db, w);
}

/* From a checkpoint, number ids never go back: the top one deleted after
 * it is not handed out again (reading everything, it would be). */
HXTEST(number_ids_never_go_back)
{
    const char *p = test_path("docckpt6.db");
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    uint8_t id[8];
    uint64_t got = 0;
    int i;
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE, 0, NULL, &db, &d), HXQ_OK);
    for (i = 0; i < 5; i++)
        HXREQUIRE_EQ_INT(hxq_doc_insert_json(d, "c", "{}", 2, NULL, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
    hxq_doc_id(5, id);
    HXREQUIRE_EQ_INT(hxq_doc_delete(d, "c", id, 8), HXQ_OK);
    close_both(db, d);
    HXREQUIRE_EQ_INT(open_both(p, 0, 0, NULL, &db, &d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_doc_insert_json(d, "c", "{}", 2, &got, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(got, 6);
    close_both(db, d);
    /* With every record read, the next id is one past the largest there. */
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CHECK_ALL, 0, NULL, &db, &d), HXQ_OK);
    HXCHECK_EQ_UINT(d->c[0].next_id, 7);
    hxq_doc_id(6, id);
    HXREQUIRE_EQ_INT(hxq_doc_delete(d, "c", id, 8), HXQ_OK);
    close_both(db, d);
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CHECK_ALL, 0, NULL, &db, &d), HXQ_OK);
    HXCHECK_EQ_UINT(d->c[0].next_id, 5); /* ids 1..4 are left */
    close_both(db, d);
}

/* A compaction's checkpoint carries the collections too: a docs open
 * after it starts from them, and number ids still never go back. */
HXTEST(a_compaction_carries_the_collections)
{
    const char *p = test_path("docckpt7.db");
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    uint8_t id[8];
    uint64_t got = 0, so;
    uint32_t sl;
    int i;
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE, 0, NULL, &db, &d), HXQ_OK);
    for (i = 0; i < 5; i++)
        HXREQUIRE_EQ_INT(hxq_doc_insert_json(d, "c", "{}", 2, NULL, NULL), HXQ_OK);
    hxq_doc_id(5, id);
    HXREQUIRE_EQ_INT(hxq_doc_delete(d, "c", id, 8), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_compact(d), HXQ_OK);
    close_both(db, d);
    HXREQUIRE_EQ_INT(open_both(p, 0, 0, NULL, &db, &d), HXQ_OK);
    HXCHECK_EQ_INT(hxq__db_section(db, &so, &sl), 1);
    HXCHECK_EQ_INT(hxq_doc_insert_json(d, "c", "{}", 2, &got, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(got, 6);
    close_both(db, d);
}

/* A shared reader that refreshes before it opens a docs handle: what the
 * store noted at its open is no longer all, and the docs open must not
 * use it. */
HXTEST(a_plain_refresh_before_a_docs_open)
{
    const char *p = test_path("docckpt7.db");
    hxq_db *db = NULL, *rdb = NULL;
    hxq_docs *w = NULL, *r = NULL;
    hxq_options o;
    char want[1 << 13];
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE, 0, NULL, &db, &w), HXQ_OK);
    HXREQUIRE_EQ_INT(put(w, "c", "a", "{\"n\":1}"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
    HXREQUIRE_EQ_INT(put(w, "c", "b", "{\"n\":2}"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_SHARED;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &rdb), HXQ_OK); /* notes of "b" */
    HXREQUIRE_EQ_INT(put(w, "c", "c", "{\"n\":3}"), HXQ_OK);
    HXREQUIRE_EQ_INT(put(w, "d", "x", "{\"n\":4}"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    strcpy(want, view(w));
    HXREQUIRE_EQ_INT(hxq_refresh(rdb), HXQ_OK); /* no docs handle: no notes */
    HXREQUIRE_EQ_INT(hxq_docs_open(rdb, &r), HXQ_OK);
    HXCHECK_EQ_STR(view(r), want);
    close_both(rdb, r);
    close_both(db, w);
}

/* ---- incremental refresh ------------------------------------------------------- */

HXTEST(a_refresh_follows_the_notes, .timeout_ms = 300000)
{
    const char *p = test_path("docckpt3.db");
    char at_sync[1 << 15];
    uint32_t seed;
    int refreshes = 0, kept = 0;
    for (seed = 1; seed <= 6; seed++) {
        hxq_db *db = NULL, *rdb = NULL;
        hxq_docs *w = NULL, *r = NULL;
        int i, in_txn = 0, syncs = 0;
        remove(p);
        rng = seed * 2246822519u;
        HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE, seed % 2 ? 1 : 0, NULL, &db, &w),
                         HXQ_OK);
        strcpy(at_sync, view(w));
        HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_SHARED, 0, NULL, &rdb, &r), HXQ_OK);
        for (i = 0; i < 1500; i++) {
            int before = syncs;
#ifndef _WIN32
            if (!in_txn && rnd() % 120 == 0) {
                HXREQUIRE_EQ_INT(hxq_docs_compact(w), HXQ_OK);
                syncs++; /* a compacted log ends synced */
            } else
#endif
                step(db, w, &in_txn, &syncs);
            if (syncs != before)
                strcpy(at_sync, view(w));
            if (rnd() % 4 == 0) {
                const hxq__collection *c = NULL;
                hxq_stats st0, st1;
                int built = 0;
                /* build "c"'s indexes, then see whether a refresh that
                 * moves the reader on keeps them */
                (void)view(r);
                if (hxq__docs_coll(r, "c", &c) == HXQ_OK && c->nix && c->ix[0].ix)
                    built = 1;
                HXREQUIRE_EQ_INT(hxq_get_stats(rdb, &st0), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_docs_refresh(r), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_get_stats(rdb, &st1), HXQ_OK);
                if (built && st1.log_bytes != st0.log_bytes &&
                    hxq__docs_coll(r, "c", &c) == HXQ_OK && c->nix && c->ix[0].ix)
                    kept++;
                HXCHECK_EQ_STR(view(r), at_sync);
                refreshes++;
                /* and what a reader learning everything again sees */
                {
                    hxq_db *gdb = NULL;
                    hxq_docs *gd = NULL;
                    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_SHARED | HXQ_OPEN_CHECK_ALL, 0,
                                               NULL, &gdb, &gd),
                                     HXQ_OK);
                    HXCHECK_EQ_STR(view(gd), at_sync);
                    ids_at_least(r, gd);
                    close_both(gdb, gd);
                }
            }
        }
        if (in_txn)
            HXREQUIRE_EQ_INT(hxq_docs_rollback(w), HXQ_OK);
        close_both(rdb, r);
        close_both(db, w);
    }
    hxtests_note("%d refreshes checked, %d kept a built index", refreshes, kept);
    HXCHECK(refreshes > 600 && kept > 100);
}

/* ---- allocation failure ---------------------------------------------------------- */

/* A reader refreshes with allocation `fail` failing: if a note cannot be
 * followed it learns everything again (and loses its built indexes);
 * either way it ends with the writer's view, or (NOMEM) a whole old or
 * stale one; nothing leaks. */
static int fallbacks;

static int refresh_run(long fail, int once)
{
    const char *p = test_path("docckpt4.db");
    counting c;
    hxq_allocator a = counting_allocator(&c, -1);
    hxq_db *wdb = NULL, *rdb = NULL;
    hxq_docs *w = NULL, *r = NULL;
    char want[1 << 13];
    const hxq__collection *col = NULL;
    hxq_status s;
    int i;

    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE, 0, NULL, &wdb, &w), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(w, "c", "n"), HXQ_OK);
    for (i = 0; i < 20; i++) {
        char id[16], j[32];
        sprintf(id, "x%d", i);
        sprintf(j, "{\"n\":%d}", i);
        HXREQUIRE_EQ_INT(put(w, "c", id, j), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_sync(wdb), HXQ_OK);
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_SHARED, 0, &a, &rdb, &r), HXQ_OK);
    (void)view(r); /* builds the index on n */
    for (i = 0; i < 80; i++) { /* the reader's index tree must grow */
        char id[16], j[32];
        sprintf(id, "y%d", i);
        sprintf(j, "{\"n\":%d}", 100 + i);
        HXREQUIRE_EQ_INT(put(w, i % 4 ? "c" : "d", id, j), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_doc_delete(w, "c", "x3", 2), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(wdb), HXQ_OK);
    strcpy(want, view(w));

    c.calls = 0;
    c.fail_after = fail;
    c.fail_once = once;
    s = hxq_docs_refresh(r);
    c.paused = 1;
    if (s == HXQ_OK) {
        if (hxq__docs_coll(r, "c", &col) == HXQ_OK && !col->ix[0].ix)
            fallbacks++; /* learned again: the built index went */
        HXCHECK_EQ_STR(view(r), want); /* (which builds it again) */
    } else {
        HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
    }
    c.paused = 0;
    c.fail_after = -1;
    HXCHECK_EQ_INT(hxq_docs_refresh(r), HXQ_OK);
    HXCHECK_EQ_STR(view(r), want);
    close_both(rdb, r);
    close_both(wdb, w);
    HXCHECK_EQ_UINT(c.live, 0);
    HXCHECK_EQ_UINT(c.bytes, 0);
    return c.failures > 0;
}

HXTEST(refresh_allocation_failures, .timeout_ms = 300000)
{
    int once;
    for (once = 0; once < 2; once++) {
        long fail;
        for (fail = 0; refresh_run(fail, once); fail++)
            HXREQUIRE(fail < 100000);
        hxtests_note("%s: %ld allocation points", once ? "once" : "from there on", fail);
    }
    hxtests_note("%d refreshes fell back to learning everything", fallbacks);
    HXCHECK(fallbacks > 0);
}

/* A docs open from a checkpoint with allocation `fail` failing. */
static int open_run(long fail, int once, const char *want)
{
    const char *p = path_buf;
    counting c;
    hxq_allocator a = counting_allocator(&c, fail);
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    hxq_status s;
    c.fail_once = once;
    s = open_both(p, HXQ_OPEN_READONLY, 0, &a, &db, &d);
    if (s == HXQ_OK) {
        c.paused = 1;
        HXCHECK_EQ_STR(view(d), want);
        c.paused = 0;
        close_both(db, d);
    } else {
        HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
    }
    HXCHECK_EQ_UINT(c.live, 0);
    return c.failures > 0;
}

HXTEST(open_allocation_failures, .timeout_ms = 300000)
{
    const char *p = test_path("docckpt5.db");
    hxq_db *db = NULL;
    hxq_docs *w = NULL;
    char want[1 << 14];
    int i, once;
    uint64_t so;
    uint32_t sl;
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE, 0, NULL, &db, &w), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(w, "c", "n"), HXQ_OK);
    for (i = 0; i < 30; i++) {
        char id[16], j[32];
        sprintf(id, "x%d", i);
        sprintf(j, "{\"n\":%d}", i);
        HXREQUIRE_EQ_INT(put(w, i % 3 ? "c" : "d", id, j), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
    for (i = 0; i < 30; i++) { /* notes to follow */
        char id[16], j[32];
        sprintf(id, "z%d", i);
        sprintf(j, "{\"n\":%d}", 50 + i);
        HXREQUIRE_EQ_INT(put(w, i % 2 ? "c" : "e", id, j), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_index_create(w, "e", "n"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_coll_drop(w, "d"), HXQ_OK);
    strcpy(want, view(w));
    close_both(db, w);
    {
        hxq_options o;
        hxq_options_init(&o);
        HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
        HXCHECK_EQ_INT(hxq__db_section(db, &so, &sl), 1);
        hxq_close(db);
    }
    for (once = 0; once < 2; once++) {
        long fail;
        for (fail = 0; open_run(fail, once, want); fail++)
            HXREQUIRE(fail < 100000);
        hxtests_note("%s: %ld allocation points", once ? "once" : "from there on", fail);
    }
}

HXTESTS_MAIN()
