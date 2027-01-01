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

/* 1: compound and multikey indexes (10.0); 2: and ones on expressions and
 * of part of a collection (12.0) */
static int wide;

static hxq_status open_both(const char *p, uint32_t flags, uint32_t ckpt,
                            const hxq_allocator *a, hxq_db **db, hxq_docs **d)
{
    hxq_options o;
    hxq_status s;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.flags = flags;
    o.checkpoint_bytes = ckpt;
    o.alloc = a;
    o.format = wide == 2 ? 12 : 0;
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

/* The collections, counts, index declarations, and four queries each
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
        at += (size_t)sprintf(out + at, "|");
        run(d, nm, "s = \"a\" and n < 25 order by n desc", out, &at, sizeof out);
        at += (size_t)sprintf(out + at, "|");
        run(d, nm, "t[*] in [1, 3] and s != \"c\" order by n", out, &at, sizeof out);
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
/* compound rounds (wide, format 10.0) declare indexes of two paths too,
 * and multikey ones (their documents may have an array t); of 12.0, ones
 * on expressions and of part of a collection too */
static const char *const paths[10] = {
    "n", "s", "n, s", "s, n", "t[*]", "s, t[*]",
    "n where n >= 10 and n < 30", "upper(s), n % 7", "s where s = \"b\"", "t[*] where n > 5 + 5",
};
#define NPATHS (wide == 2 ? 10u : wide ? 6u : 2u)
static int wide_checked;  /* indexes of two paths checked entry by entry */
static int multi_checked; /* ... multikey ones */
static int part_checked;  /* ... 12.0's */

/* One random step of a writer. */
static void step(hxq_db *db, hxq_docs *w, int *in_txn, int *syncs)
{
    uint32_t k = rnd() % 100;
    const char *c = colls[rnd() % 3];
    char id[8], j[64];
    sprintf(id, "i%u", rnd() % 12);
    if (k < 40 && wide && rnd() % 2) { /* an array t: 0 to 3 values, some equal */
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
        HXREQUIRE_EQ_INT(hxq_index_create(w, c, paths[rnd() % NPATHS]), HXQ_OK);
    } else if (k < 67) {
        hxq_status s = hxq_index_drop(w, c, paths[rnd() % NPATHS]);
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

static void docs_open_from_a_checkpoint_is_a_full_read_body(void)
{
    const char *p = test_path("docckpt1.db");
    char fastv[1 << 15];
    uint32_t seed;
    int compared = 0, from_ckpt = 0;
    for (seed = 1; seed <= 10; seed++) {
        hxq_db *db = NULL;
        hxq_docs *w = NULL;
        int i, in_txn = 0, syncs = 0;
        uint32_t every = seed % 2 ? 1 : 4000;
        remove(p);
        rng = seed * 2654435761u;
        wide = seed > 8 ? (int)seed - 8 : 0;
        HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE | (wide ? HXQ_OPEN_COMPOUND_INDEXES : 0),
                                   every, NULL, &db, &w),
                         HXQ_OK);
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
                    o.crypto = test_key;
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
    wide = 0;
    hxtests_note("%d opens compared, %d of them from a checkpoint's collections",
                 compared, from_ckpt);
    HXCHECK(compared >= 100 && from_ckpt > compared / 2);
}

HXTEST(docs_open_from_a_checkpoint_is_a_full_read, .timeout_ms = 300000)
{
    test_key = NULL;
    docs_open_from_a_checkpoint_is_a_full_read_body();
}

HXTEST(docs_open_from_a_checkpoint_is_a_full_read_encrypted, .timeout_ms = 300000)
{
    tk_run(docs_open_from_a_checkpoint_is_a_full_read_body);
}

/* ---- saved indexes (7.0, milestone 43) ------------------------------------------------ */

/* Every index loaded built in fast is the index built from the documents
 * in full (which view() builds): the same entries. Returns how many. */
static int same_indexes(hxq_docs *fast, hxq_docs *full)
{
    hxq_buf a, b;
    uint32_t i, j;
    int n = 0;
    HXREQUIRE_EQ_UINT(fast->n, full->n);
    hxq__buf_init(&a, fast->mem);
    hxq__buf_init(&b, full->mem);
    for (i = 0; i < fast->n; i++) {
        HXREQUIRE_EQ_UINT(fast->c[i].nix, full->c[i].nix);
        for (j = 0; j < fast->c[i].nix; j++) {
            if (!fast->c[i].ix[j].ix || !full->c[i].ix[j].ix)
                continue;
            a.n = b.n = 0;
            hxq__docs_ix_save(fast->c[i].ix[j].ix, &a);
            hxq__docs_ix_save(full->c[i].ix[j].ix, &b);
            HXREQUIRE(!a.nomem && !b.nomem);
            HXREQUIRE_EQ_UINT(a.n, b.n);
            HXREQUIRE(a.n == 0 || memcmp(a.p, b.p, a.n) == 0);
            wide_checked += fast->c[i].ix[j].np > 1;
            multi_checked += fast->c[i].ix[j].multi;
            part_checked += fast->c[i].ix[j].q != NULL;
            n++;
        }
    }
    hxq__buf_free(&a);
    hxq__buf_free(&b);
    return n;
}

static int built_now(const hxq_docs *d)
{
    uint32_t i, j;
    int n = 0;
    for (i = 0; i < d->n; i++)
        for (j = 0; j < d->c[i].nix; j++)
            n += d->c[i].ix[j].ix != NULL;
    return n;
}

/* As docs_open_from_a_checkpoint_is_a_full_read, with the writer saving
 * its built indexes (7.0): a fast open loads them, applies what followed,
 * and has exactly the indexes a build from the documents gives. */
static void saved_indexes_are_what_a_build_gives_body(void)
{
    const char *p = test_path("docckpt8.db");
    char fastv[1 << 15];
    uint32_t seed;
    int compared = 0, loaded = 0, same = 0;
    wide_checked = multi_checked = part_checked = 0;
    for (seed = 1; seed <= 11; seed++) {
        /* 9 to 11: compound indexes, 9.0 (which saves them as 7.0 does) */
        hxq_db *db = NULL;
        hxq_docs *w = NULL;
        hxq_stats st;
        int i, in_txn = 0, syncs = 0;
        uint32_t every = seed % 2 ? 1 : 4000;
        remove(p);
        rng = seed * 2246822519u;
        wide = seed > 9 ? 2 : seed > 8;
        HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE | (wide ? HXQ_OPEN_COMPOUND_INDEXES
                                                             : HXQ_OPEN_SAVE_INDEXES),
                                   every, NULL, &db, &w),
                         HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
        HXCHECK_EQ_UINT(st.format_major, test_key ? 13 : wide == 2 ? 12 : wide ? 10 : 7);
        for (i = 0; i < 1200; i++) {
            step(db, w, &in_txn, &syncs);
            if (i % 20 == 7 && !in_txn)
                view(w); /* (its queries build the indexes: checkpoints save them) */
            if (i % 60 == 59 && !in_txn) {
                hxq_db *fdb = NULL, *gdb = NULL;
                hxq_docs *fd = NULL, *gd = NULL;
                HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
                close_both(db, w);
                {
                    hxq_options o;
                    hxq_options_init(&o);
                    o.crypto = test_key;
                    o.flags = HXQ_OPEN_READONLY;
                    HXREQUIRE_EQ_INT(hxq_open(p, &o, &fdb), HXQ_OK);
                    HXREQUIRE_EQ_INT(hxq_docs_open(fdb, &fd), HXQ_OK);
                    loaded += built_now(fd); /* loaded, nothing built yet */
                }
                HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_READONLY | HXQ_OPEN_CHECK_ALL, 0,
                                           NULL, &gdb, &gd),
                                 HXQ_OK);
                HXCHECK_EQ_INT(built_now(gd), 0);
                strcpy(fastv, view(fd)); /* the queries, on the loaded indexes */
                HXCHECK_EQ_STR(fastv, view(gd));
                same += same_indexes(fd, gd);
                ids_at_least(fd, gd);
                compared++;
                close_both(fdb, fd);
                close_both(gdb, gd);
                HXREQUIRE_EQ_INT(open_both(p, 0, every, NULL, &db, &w), HXQ_OK);
                HXCHECK_EQ_STR(view(w), fastv);
            }
        }
        if (in_txn)
            HXREQUIRE_EQ_INT(hxq_docs_rollback(w), HXQ_OK);
        close_both(db, w);
    }
    wide = 0;
    hxtests_note("%d opens compared; %d indexes loaded from checkpoints, %d of them checked "
                 "entry by entry (%d of two paths)",
                 compared, loaded, same, wide_checked);
    hxtests_note("%d multikey indexes checked entry for entry", multi_checked);
    hxtests_note("%d on an expression or of part of a collection", part_checked);
    HXCHECK(wide_checked > 30 && multi_checked > 30 && part_checked > 30);
    HXCHECK(compared >= 100 && loaded > 100 && same >= loaded);
}

HXTEST(saved_indexes_are_what_a_build_gives, .timeout_ms = 300000)
{
    test_key = NULL;
    saved_indexes_are_what_a_build_gives_body();
}

HXTEST(saved_indexes_are_what_a_build_gives_encrypted, .timeout_ms = 300000)
{
    tk_run(saved_indexes_are_what_a_build_gives_body);
}

/* A checkpoint's saved index spares the open the documents: the bytes it
 * reads (an open and an indexed query) are its checkpoint's and the two
 * documents found, under half of what building the index reads. */
typedef struct counted
{
    hxq_storage in;
    uint64_t read_bytes;
    uint64_t lo, hi, in_range; /* bytes read of [lo, hi) */
} counted;
static int cn_read(void *ctx, uint64_t at, void *buf, size_t n)
{
    counted *c = (counted *)ctx;
    uint64_t a = at > c->lo ? at : c->lo, b = at + n < c->hi ? at + n : c->hi;
    c->read_bytes += n;
    if (a < b)
        c->in_range += b - a;
    return c->in.read(c->in.ctx, at, buf, n);
}
static int cn_append(void *ctx, const void *buf, size_t n, uint64_t *off)
{
    counted *c = (counted *)ctx;
    return c->in.append(c->in.ctx, buf, n, off);
}
static int cn_size(void *ctx, uint64_t *size)
{
    counted *c = (counted *)ctx;
    return c->in.size(c->in.ctx, size);
}
static int cn_sync(void *ctx)
{
    counted *c = (counted *)ctx;
    return c->in.sync(c->in.ctx);
}
static int cn_truncate(void *ctx, uint64_t size)
{
    counted *c = (counted *)ctx;
    return c->in.truncate(c->in.ctx, size);
}
static void cn_close(void *ctx)
{
    counted *c = (counted *)ctx;
    c->in.close(c->in.ctx);
}

/* A database of 2000 documents (an index on n built and checkpointed, or
 * not), opened again through a counter: the bytes an open and a query on
 * n read. */
static uint64_t open_and_query(uint32_t flags, uint64_t *size)
{
    static uint8_t img[1 << 20];
    hxq_storage ram, copy, wrapped;
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    counted cn;
    uint64_t off = 0;
    char out[1 << 12];
    size_t at = 0;
    int i;
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &ram), HXQ_OK);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &ram;
    o.flags = flags;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    for (i = 0; i < 2000; i++) {
        char id[16], j[96];
        sprintf(id, "doc%05d", i);
        sprintf(j, "{\"n\":%d,\"text\":\"a body of some length, as documents have\"}", i);
        HXREQUIRE_EQ_INT(put(d, "c", id, j), HXQ_OK);
    }
    run(d, "c", "n = 7", out, &at, sizeof out); /* builds the index */
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
    HXREQUIRE_EQ_INT(ram.size(ram.ctx, size), 0);
    HXREQUIRE(*size <= sizeof img);
    HXREQUIRE_EQ_INT(ram.read(ram.ctx, 0, img, (size_t)*size), 0);
    HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &copy), HXQ_OK);
    HXREQUIRE_EQ_INT(copy.append(copy.ctx, img, (size_t)*size, &off), 0);
    memset(&cn, 0, sizeof cn);
    cn.in = copy;
    wrapped.read = cn_read;
    wrapped.append = cn_append;
    wrapped.size = cn_size;
    wrapped.sync = cn_sync;
    wrapped.truncate = cn_truncate;
    wrapped.close = cn_close;
    wrapped.ctx = &cn;
    o.storage = &wrapped;
    o.flags = HXQ_OPEN_READONLY;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    at = 0;
    run(d, "c", "n in [7, 1999]", out, &at, sizeof out); /* (on the index) */
    HXCHECK_EQ_STR(out, "doc00007,doc01999,");
    HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    return cn.read_bytes;
}

HXTEST(a_saved_index_spares_the_documents)
{
    uint64_t size_saved = 0, size_plain = 0;
    uint64_t saved = open_and_query(HXQ_OPEN_SAVE_INDEXES, &size_saved);
    uint64_t plain = open_and_query(0, &size_plain);
    hxtests_note("saved: %llu of %llu bytes read; built at the query: %llu of %llu",
                 (unsigned long long)saved, (unsigned long long)size_saved,
                 (unsigned long long)plain, (unsigned long long)size_plain);
    HXCHECK(plain > size_plain); /* (the build reads every document) */
    HXCHECK(saved * 2 < plain);      /* the checkpoint, and two documents */
}

/* The open reads the checkpoint's section once: the store keeps the bytes
 * it checked, and the documents layer parses those, reading none of them.
 * With no memory to keep them, it reads them again, to the same collections
 * and indexes. */
static uint8_t once_img[1 << 18];
static uint64_t once_size;

static void once_wrap(counted *cn, hxq_storage *w)
{
    uint64_t off = 0;
    hxq_storage copy;
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &copy), HXQ_OK);
    HXREQUIRE_EQ_INT(copy.append(copy.ctx, once_img, (size_t)once_size, &off), 0);
    cn->in = copy;
    cn->read_bytes = cn->in_range = 0;
    w->read = cn_read;
    w->append = cn_append;
    w->size = cn_size;
    w->sync = cn_sync;
    w->truncate = cn_truncate;
    w->close = cn_close;
    w->ctx = cn;
}

HXTEST(the_open_reads_the_section_once)
{
    hxq_storage ram, w;
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    counted cn;
    char want[1 << 12];
    uint64_t so;
    uint32_t sl;
    uint64_t last = 1;
    long k;
    int twice = 0, i;
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &ram), HXQ_OK);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &ram;
    o.flags = HXQ_OPEN_SAVE_INDEXES;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "e", "s"), HXQ_OK);
    for (i = 0; i < 400; i++) {
        char id[16], j[48];
        sprintf(id, "x%d", i);
        sprintf(j, "{\"n\":%d,\"s\":\"%c\"}", i % 23, (char)('a' + i % 7));
        HXREQUIRE_EQ_INT(put(d, i % 3 ? "c" : "e", id, j), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_build(d, "e"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
    strcpy(want, view(d));
    HXREQUIRE_EQ_INT(ram.size(ram.ctx, &once_size), 0);
    HXREQUIRE(once_size <= sizeof once_img);
    HXREQUIRE_EQ_INT(ram.read(ram.ctx, 0, once_img, (size_t)once_size), 0);
    HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);

    memset(&cn, 0, sizeof cn);
    once_wrap(&cn, &w);
    o.storage = &w;
    o.flags = HXQ_OPEN_READONLY;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq__db_section(db, &so, &sl), 1);
    HXREQUIRE(hxq__db_section_bytes(db) != NULL);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK(sl > 400 * 24); /* (the saved entries) */

    /* a write first: the store lets the bytes go, and the docs open reads
     * them again */
    memset(&cn, 0, sizeof cn);
    once_wrap(&cn, &w);
    o.flags = 0;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE(hxq__db_section_bytes(db) != NULL);
    HXREQUIRE_EQ_INT(hxq_put(db, "k", 1, "v", 1), HXQ_OK);
    HXCHECK(hxq__db_section_bytes(db) == NULL);
    cn.lo = so;
    cn.hi = so + sl;
    cn.in_range = 0;
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXCHECK_EQ_UINT(cn.in_range, sl);
    HXCHECK_EQ_STR(view(d), want);
    HXCHECK_EQ_INT(built_now(d), 2);
    HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    o.flags = HXQ_OPEN_READONLY;

    /* a plain compaction, the bytes still kept: they go with the old log */
    {
        counting c;
        hxq_allocator a = counting_allocator(&c, -1);
        memset(&cn, 0, sizeof cn);
        once_wrap(&cn, &w);
        o.flags = 0;
        o.alloc = &a;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
        HXREQUIRE(hxq__db_section_bytes(db) != NULL);
        {
            hxq_storage dst;
            HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &dst), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_compact_to(db, &dst), HXQ_OK);
        }
        HXCHECK(hxq__db_section_bytes(db) == NULL);
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        HXCHECK_EQ_UINT(c.live, 0);
        HXCHECK_EQ_UINT(c.bytes, 0);
        o.alloc = NULL;
        o.flags = HXQ_OPEN_READONLY;
    }

    /* every allocation of the open and the docs open failing once: each
     * docs open that succeeds reads none of the section, or all of it if
     * keeping it failed, and gives the same collections and indexes */
    for (k = 0;; k++) {
        counting c;
        hxq_allocator a = counting_allocator(&c, k);
        hxq_status s;
        c.fail_once = 1;
        memset(&cn, 0, sizeof cn);
        once_wrap(&cn, &w);
        cn.lo = so;
        cn.hi = so + sl;
        o.alloc = &a;
        s = hxq_open(NULL, &o, &db);
        if (s == HXQ_OK) {
            uint64_t by_open = cn.in_range;
            HXCHECK(by_open >= sl); /* (its CRC) */
            s = hxq_docs_open(db, &d);
            if (s == HXQ_OK) {
                HXCHECK(hxq__db_section_bytes(db) == NULL); /* used, and let go */
                c.paused = 1;
                HXCHECK_EQ_STR(view(d), want);
                HXCHECK_EQ_INT(built_now(d), 2);
                HXCHECK(cn.in_range == by_open || cn.in_range == by_open + sl);
                twice += cn.in_range == by_open + sl;
                last = cn.in_range - by_open;
                c.paused = 0;
                HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
            } else {
                HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
            }
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        } else {
            HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
            w.close(w.ctx); /* (still ours) */
        }
        HXCHECK_EQ_UINT(c.live, 0);
        if (c.failures == 0) {
            HXCHECK_EQ_UINT(last, 0); /* nothing failed: read once */
            break;
        }
        HXREQUIRE(k < 100000);
    }
    hxtests_note("section %u bytes; %ld allocation points, %d opens read it twice", sl, k,
                 twice);
    HXCHECK_EQ_INT(twice, 1); /* only keeping it failed */
}

/* The section's second form, pinned (docs/FORMAT.md shows it): one
 * collection "c" of two documents, its index on n built and saved. */
HXTEST(saved_section_golden)
{
    static const uint8_t want[] = {
        0x81, 0x86, 0x61, 0x63, 0x02, 0x01, 0xF5, 0x81, 0x61, 0x6E, /* [["c", 2, 1, true, ["n"], */
        0x81, 0x58, 0x30,                                           /* [h'(48 bytes)'] */
        0x03, 0xBF, 0xF0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,    /* n = 1.0 */
        0x60, 0, 0, 0, 0, 0, 0, 0,                                  /* at 96: "b" */
        0x03, 0xC0, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,    /* n = 2.0 */
        0x43, 0, 0, 0, 0, 0, 0, 0,                                  /* at 67: "a" */
    };
    static uint8_t img[4096];
    hxq_storage ram, copy;
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    uint64_t size = 0, off = 0, so = 0;
    uint32_t sl = 0;
    char out[64];
    size_t at = 0;
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &ram), HXQ_OK);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &ram;
    o.flags = HXQ_OPEN_SAVE_INDEXES;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    HXREQUIRE_EQ_INT(put(d, "c", "a", "{\"n\":2}"), HXQ_OK);
    HXREQUIRE_EQ_INT(put(d, "c", "b", "{\"n\":1}"), HXQ_OK);
    run(d, "c", "n = 1", out, &at, sizeof out);
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
    HXREQUIRE_EQ_INT(ram.size(ram.ctx, &size), 0);
    HXREQUIRE(size <= sizeof img);
    HXREQUIRE_EQ_INT(ram.read(ram.ctx, 0, img, (size_t)size), 0);
    HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &copy), HXQ_OK);
    HXREQUIRE_EQ_INT(copy.append(copy.ctx, img, (size_t)size, &off), 0);
    o.storage = &copy;
    o.flags = HXQ_OPEN_READONLY;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq__db_section(db, &so, &sl), 1);
    HXCHECK_EQ_UINT(sl, sizeof want);
    HXCHECK_EQ_MEM(img + so, want, sizeof want);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
}

/* The same with an index of two paths (9.0, docs/FORMAT.md shows it):
 * its declaration a map, its entries 32 bytes of keys and the offset. */
HXTEST(compound_saved_section_golden)
{
    static const uint8_t want[] = {
        0x81, 0x86, 0x61, 0x63, 0x02, 0x01, 0xF5, 0x81,       /* [["c", 2, 1, true, [ */
        0xA2, 0x65, 'p', 'a', 't', 'h', 's', 0x82, 0x61, 'n', /* {"paths": ["n", */
        0x61, 'm', 0x66, 'u', 'n', 'i', 'q', 'u', 'e', 0xF4,  /* "m"], "unique": false}], */
        0x81, 0x58, 0x50,                                     /* [h'(80 bytes)'] */
        0x03, 0xBF, 0xF0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* n = 1.0 */
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,          /* m missing */
        0x76, 0, 0, 0, 0, 0, 0, 0,                               /* at 118: "b" */
        0x03, 0xC0, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* n = 2.0 */
        0x04, 'x', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01,  /* m = "x" */
        0x55, 0, 0, 0, 0, 0, 0, 0,                               /* at 85: "a" */
    };
    static uint8_t img[4096];
    hxq_storage ram, copy;
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    uint64_t size = 0, off = 0, so = 0;
    uint32_t sl = 0;
    char out[64];
    size_t at = 0;
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &ram), HXQ_OK);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &ram;
    o.flags = HXQ_OPEN_COMPOUND_INDEXES;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n, m"), HXQ_OK);
    HXREQUIRE_EQ_INT(put(d, "c", "a", "{\"n\":2,\"m\":\"x\"}"), HXQ_OK);
    HXREQUIRE_EQ_INT(put(d, "c", "b", "{\"n\":1}"), HXQ_OK);
    run(d, "c", "n = 1", out, &at, sizeof out);
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
    HXREQUIRE_EQ_INT(ram.size(ram.ctx, &size), 0);
    HXREQUIRE(size <= sizeof img);
    HXREQUIRE_EQ_INT(ram.read(ram.ctx, 0, img, (size_t)size), 0);
    HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_UINT(img[8], 10); /* the header's major */
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &copy), HXQ_OK);
    HXREQUIRE_EQ_INT(copy.append(copy.ctx, img, (size_t)size, &off), 0);
    o.storage = &copy;
    o.flags = HXQ_OPEN_READONLY;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq__db_section(db, &so, &sl), 1);
    HXCHECK_EQ_UINT(sl, sizeof want);
    HXCHECK_EQ_MEM(img + so, want, sizeof want);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK); /* loaded from it */
    {
        uint32_t flags = 0;
        uint64_t n = 0;
        HXCHECK_EQ_INT(hxq_index_state(d, "c", 0, &flags, &n), HXQ_OK);
        HXCHECK(flags == (HXQ_INDEX_BUILT | HXQ_INDEX_LOADED) && n == 2);
        HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
}

/* An older database: opened with the flag, it stays as it is (and saves
 * no index) until a compaction converts it to 7.0; then its checkpoints
 * save, and a docs open loads. A compaction's own checkpoint saves none
 * (its copy's offsets are not the log's). */
HXTEST(a_compaction_converts)
{
    char p[1024];
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    hxq_stats st;
    char out[256];
    size_t at = 0;
    int i;
    strcpy(p, test_path("docckpt10.db"));
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE, 0, NULL, &db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    for (i = 0; i < 20; i++) {
        char id[16], j[32];
        sprintf(id, "d%02d", i);
        sprintf(j, "{\"n\":%d}", i);
        HXREQUIRE_EQ_INT(put(d, "c", id, j), HXQ_OK);
    }
    close_both(db, d);
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_SAVE_INDEXES, 0, NULL, &db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    HXCHECK_EQ_UINT(st.format_major, 4);
    run(d, "c", "n = 3", out, &at, sizeof out); /* built */
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
    close_both(db, d);
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_READONLY, 0, NULL, &db, &d), HXQ_OK);
    HXCHECK_EQ_INT(built_now(d), 0); /* 4.1: not saved */
    close_both(db, d);
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_SAVE_INDEXES, 0, NULL, &db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_compact(d), HXQ_OK); /* (nothing built: none kept) */
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    HXCHECK_EQ_UINT(st.format_major, 7);
    close_both(db, d);
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_READONLY, 0, NULL, &db, &d), HXQ_OK);
    HXCHECK_EQ_INT(built_now(d), 0); /* the compaction's checkpoint: none saved */
    close_both(db, d);
    { /* one converted with the index built: kept, and saved by the copy */
        const char *q = test_path("docckpt10b.db");
        HXREQUIRE_EQ_INT(open_both(q, HXQ_OPEN_CREATE, 0, NULL, &db, &d), HXQ_OK);
        for (i = 0; i < 20; i++) {
            char id[16], j[32];
            sprintf(id, "d%02d", i);
            sprintf(j, "{\"n\":%d}", i);
            HXREQUIRE_EQ_INT(put(d, "c", id, j), HXQ_OK);
        }
        HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
        close_both(db, d);
        HXREQUIRE_EQ_INT(open_both(q, HXQ_OPEN_SAVE_INDEXES, 0, NULL, &db, &d), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_compact(d), HXQ_OK);
        HXCHECK_EQ_INT(built_now(d), 1);
        HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
        close_both(db, d);
        HXREQUIRE_EQ_INT(open_both(q, HXQ_OPEN_READONLY, 0, NULL, &db, &d), HXQ_OK);
        HXCHECK_EQ_INT(built_now(d), 1);
        HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
        close_both(db, d);
    }
    HXREQUIRE_EQ_INT(open_both(p, 0, 0, NULL, &db, &d), HXQ_OK); /* (no flag: 7.0 saves) */
    at = 0;
    run(d, "c", "n = 3", out, &at, sizeof out);
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
    close_both(db, d);
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_READONLY, 0, NULL, &db, &d), HXQ_OK);
    HXCHECK_EQ_INT(built_now(d), 1);
    at = 0;
    run(d, "c", "n >= 18 order by n", out, &at, sizeof out);
    HXCHECK_EQ_STR(out, "d18,d19,");
    close_both(db, d);
}

/* Saved entries that are not an index of records before the checkpoint
 * are never used: out of order, outside the log, a torn entry. */
HXTEST(bad_saved_entries_are_refused)
{
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    hxq_options o;
    hxq__cindex x;
    uint8_t e[3 * 24];
    int i;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.flags = HXQ_OPEN_RAM;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    memset(e, 0, sizeof e);
    for (i = 0; i < 3; i++) { /* keys 1, 2, 3; offsets 100, 200, 300 */
        e[i * 24] = (uint8_t)(i + 1);
        hxq__put_u64(e + i * 24 + 16, 100u * (uint32_t)(i + 1));
    }
    memset(&x, 0, sizeof x);
    x.np = 1; /* one path: 16-byte keys */
    HXCHECK_EQ_INT(hxq__docs_ix_load(d, &x, e, sizeof e, 1000), HXQ_OK);
    HXCHECK(x.ix != NULL && hxq__dix_count(x.ix) == 3);
    hxq__docs_ix_unbuild_one(d, &x);
    HXCHECK_EQ_INT(hxq__docs_ix_load(d, &x, e, sizeof e - 1, 1000), HXQ_E_CORRUPT); /* torn */
    HXCHECK_EQ_INT(hxq__docs_ix_load(d, &x, e, sizeof e, 300), HXQ_E_CORRUPT); /* past it */
    hxq__put_u64(e + 16, 20); /* inside the header */
    HXCHECK_EQ_INT(hxq__docs_ix_load(d, &x, e, sizeof e, 1000), HXQ_E_CORRUPT);
    hxq__put_u64(e + 16, 100);
    e[24] = 1; /* the second's key the first's: then its offset must be larger */
    hxq__put_u64(e + 24 + 16, 100);
    HXCHECK_EQ_INT(hxq__docs_ix_load(d, &x, e, sizeof e, 1000), HXQ_E_CORRUPT); /* equal */
    hxq__put_u64(e + 24 + 16, 50);
    HXCHECK_EQ_INT(hxq__docs_ix_load(d, &x, e, sizeof e, 1000), HXQ_E_CORRUPT); /* before */
    hxq__put_u64(e + 24 + 16, 150);
    HXCHECK_EQ_INT(hxq__docs_ix_load(d, &x, e, sizeof e, 1000), HXQ_OK); /* after: fine */
    hxq__docs_ix_unbuild_one(d, &x);
    e[24] = 0; /* a key before the first's */
    HXCHECK_EQ_INT(hxq__docs_ix_load(d, &x, e, sizeof e, 1000), HXQ_E_CORRUPT);
    HXCHECK(x.ix == NULL);
    HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
}

/* Every allocation failing at a docs open that loads saved indexes:
 * HXQ_E_NOMEM, nothing left behind; and once it opens, the indexes are
 * what a build gives. */
static void saved_index_open_allocation_failures_body(void)
{
    const char *p = test_path("docckpt9.db");
    int once;
    char want[1 << 15];
    {
        hxq_db *db = NULL;
        hxq_docs *w = NULL;
        int i, in_txn = 0, syncs = 0;
        remove(p);
        rng = 77;
        HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE | HXQ_OPEN_SAVE_INDEXES, 0, NULL, &db, &w),
                         HXQ_OK);
        for (i = 0; i < 300; i++)
            step(db, w, &in_txn, &syncs);
        if (in_txn)
            HXREQUIRE_EQ_INT(hxq_docs_commit(w), HXQ_OK);
        strcpy(want, view(w)); /* (builds them) */
        HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
        close_both(db, w);
    }
    for (once = 0; once <= 1; once++) {
        long k;
        int nomems = 0;
        for (k = 0;; k++) {
            counting c;
            hxq_allocator a = counting_allocator(&c, -1);
            hxq_options o;
            hxq_db *db = NULL;
            hxq_docs *d = NULL;
            hxq_status s;
            memset(&c, 0, sizeof c);
            c.fail_after = -1;
            hxq_options_init(&o);
            o.crypto = test_key;
            o.flags = HXQ_OPEN_READONLY;
            o.alloc = &a;
            HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
            c.calls = 0;
            c.fail_after = k;
            c.fail_once = once;
            s = hxq_docs_open(db, &d);
            c.paused = 1;
            if (s == HXQ_E_NOMEM) {
                nomems++;
                HXREQUIRE(d == NULL);
            } else {
                HXREQUIRE_EQ_INT(s, HXQ_OK);
                HXCHECK(built_now(d) > 0);
                HXCHECK_EQ_STR(view(d), want);
                HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
            }
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            HXREQUIRE_EQ_INT(c.live, 0);
            if (c.failures == 0)
                break;
        }
        hxtests_note("%s: %ld allocation points, %d failures met", once ? "once" : "from each",
                     k, nomems);
        HXCHECK(k > 5 && nomems > 5);
    }
}

HXTEST(saved_index_open_allocation_failures, .timeout_ms = 120000)
{
    test_key = NULL;
    saved_index_open_allocation_failures_body();
}

HXTEST(saved_index_open_allocation_failures_encrypted, .timeout_ms = 120000)
{
    tk_run(saved_index_open_allocation_failures_body);
}

/* hxq_index_state, hxq_index_build and hxq_index_check (milestone 44):
 * an index declared, built, loaded from a checkpoint and kept through
 * writes, unbuilt by a compaction; a check that finds a wrong index. */
HXTEST(index_state_build_and_check)
{
    const char *p = test_path("docckpt11.db");
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    uint32_t flags = 99;
    uint64_t entries = 99;
    int i;
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE | HXQ_OPEN_SAVE_INDEXES, 0, NULL, &db, &d),
                     HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_state(d, "c", 0, &flags, &entries), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_index_build(d, "c"), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_index_state(NULL, "c", 0, &flags, &entries), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_state(d, "", 0, &flags, &entries), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_build(NULL, "c"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_check(NULL, "c", 0), HXQ_E_INVALID);
    for (i = 0; i < 30; i++) {
        char id[16], j[48];
        sprintf(id, "i%d", i);
        sprintf(j, "{\"n\":%d,\"s\":\"%c\"}", (i * 7) % 11, (char)('a' + i % 4));
        HXREQUIRE_EQ_INT(put(d, "c", id, j), HXQ_OK);
    }
    HXCHECK_EQ_INT(hxq_index_build(d, "c"), HXQ_OK); /* none declared */
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "s"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_state(d, "c", 0, &flags, &entries), HXQ_OK);
    HXCHECK_EQ_UINT(flags, 0);
    HXCHECK_EQ_UINT(entries, 0);
    HXCHECK_EQ_INT(hxq_index_state(d, "c", 2, NULL, NULL), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK); /* not built: nothing */
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 2), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
    for (i = 0; i < 2; i++) {
        HXCHECK_EQ_INT(hxq_index_state(d, "c", (uint32_t)i, &flags, &entries), HXQ_OK);
        HXCHECK_EQ_UINT(flags, HXQ_INDEX_BUILT);
        HXCHECK_EQ_UINT(entries, 30);
        HXCHECK_EQ_INT(hxq_index_check(d, "c", (uint32_t)i), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_doc_delete(d, "c", "i3", 2), HXQ_OK); /* kept up to date */
    HXCHECK_EQ_INT(hxq_index_state(d, "c", 1, NULL, &entries), HXQ_OK);
    HXCHECK_EQ_UINT(entries, 29);
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
    HXREQUIRE_EQ_INT(put(d, "c", "z", "{\"n\":100}"), HXQ_OK);
    close_both(db, d);

    /* loaded from the checkpoint, the write after it applied */
    HXREQUIRE_EQ_INT(open_both(p, 0, 0, NULL, &db, &d), HXQ_OK);
    for (i = 0; i < 2; i++) {
        HXCHECK_EQ_INT(hxq_index_state(d, "c", (uint32_t)i, &flags, &entries), HXQ_OK);
        HXCHECK_EQ_UINT(flags, HXQ_INDEX_BUILT | HXQ_INDEX_LOADED);
        HXCHECK_EQ_UINT(entries, 30);
        HXCHECK_EQ_INT(hxq_index_check(d, "c", (uint32_t)i), HXQ_OK);
    }
    /* a transaction of documents in another collection, rolled back, keeps
     * them loaded; a declaration anew is built when wanted */
    HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
    HXREQUIRE_EQ_INT(put(d, "other", "x", "{}"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_state(d, "c", 1, &flags, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(flags, HXQ_INDEX_BUILT | HXQ_INDEX_LOADED);
    HXREQUIRE_EQ_INT(hxq_index_drop(d, "c", "n"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_state(d, "c", 0, &flags, NULL), HXQ_OK); /* s, now first */
    HXCHECK_EQ_UINT(flags, HXQ_INDEX_BUILT | HXQ_INDEX_LOADED);
    HXCHECK_EQ_INT(hxq_index_state(d, "c", 1, &flags, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(flags, 0);
    HXCHECK_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_state(d, "c", 1, &flags, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(flags, HXQ_INDEX_BUILT);
    /* the wrong entries: each index holding the other's */
    {
        hxq__collection *c = &d->c[0];
        hxq__dix *t = c->ix[0].ix;
        c->ix[0].ix = c->ix[1].ix;
        c->ix[1].ix = t;
        HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_E_CORRUPT);
        HXCHECK_EQ_INT(hxq_index_check(d, "c", 1), HXQ_E_CORRUPT);
        c->ix[1].ix = c->ix[0].ix;
        c->ix[0].ix = t;
        HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
    }
    /* a compaction keeps them, mapped: built, no longer loaded */
    HXREQUIRE_EQ_INT(hxq_docs_compact(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_state(d, "c", 0, &flags, &entries), HXQ_OK);
    HXCHECK_EQ_UINT(flags, HXQ_INDEX_BUILT);
    HXCHECK_EQ_UINT(entries, 30);
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
    /* one unbuilt, loaded no more; built again, from the documents */
    hxq__docs_ix_unbuild_one(d, &d->c[0].ix[0]);
    d->c[0].ix[0].loaded = 1; /* (as if) */
    HXCHECK_EQ_INT(hxq_index_state(d, "c", 0, &flags, &entries), HXQ_OK);
    HXCHECK_EQ_UINT(flags, 0);
    HXCHECK_EQ_UINT(entries, 0);
    HXCHECK_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_state(d, "c", 0, &flags, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(flags, HXQ_INDEX_BUILT);
    close_both(db, d);
}

/* hxq_index_check finds an index that differs from a build in its count
 * alone, its offsets alone, or its keys alone: an index kept aside while
 * the documents moved on without it. */
HXTEST(index_check_finds_each_difference)
{
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    hxq_options o;
    hxq__cindex *x;
    hxq__dix *t;
    int i;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.flags = HXQ_OPEN_RAM;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    for (i = 0; i < 10; i++) { /* n and s in the same order: the ids' */
        char id[16], j[48];
        sprintf(id, "i%d", i);
        sprintf(j, "{\"n\":%d,\"s\":\"%c\"}", i, (char)('a' + i));
        HXREQUIRE_EQ_INT(put(d, "c", id, j), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "s"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
    x = d->c[0].ix;

    /* keys alone: each holds the other's, the same offsets in the same order */
    t = x[0].ix;
    x[0].ix = x[1].ix;
    x[1].ix = t;
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_E_CORRUPT);
    x[1].ix = x[0].ix;
    x[0].ix = t;
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);

    /* the count alone: a document written last in the index's order while
     * the index was aside */
    x[0].ix = NULL;
    HXREQUIRE_EQ_INT(put(d, "c", "z", "{\"n\":100,\"s\":\"z\"}"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
    hxq__docs_ix_unbuild_one(d, &x[0]);
    x[0].ix = t;
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_E_CORRUPT);

    /* offsets alone: a document written again, the same, while aside */
    hxq__docs_ix_unbuild_one(d, &x[0]);
    HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
    t = x[0].ix;
    x[0].ix = NULL;
    HXREQUIRE_EQ_INT(put(d, "c", "i3", "{\"n\":3,\"s\":\"d\"}"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
    hxq__docs_ix_unbuild_one(d, &x[0]);
    x[0].ix = t;
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
}

/* Every allocation failing in hxq_index_build and hxq_index_check:
 * HXQ_E_NOMEM, the index as it was. */
HXTEST(index_build_and_check_allocation_failures)
{
    int once, which;
    for (which = 0; which < 2; which++)
        for (once = 0; once <= 1; once++) {
            long k;
            int nomems = 0;
            for (k = 0;; k++) {
                counting c;
                hxq_allocator a = counting_allocator(&c, -1);
                hxq_options o;
                hxq_db *db = NULL;
                hxq_docs *d = NULL;
                uint32_t flags = 0;
                hxq_status s;
                int i;
                memset(&c, 0, sizeof c);
                c.fail_after = -1;
                hxq_options_init(&o);
                o.crypto = test_key;
                o.flags = HXQ_OPEN_RAM;
                o.alloc = &a;
                HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
                for (i = 0; i < 200; i++) {
                    char id[16], j[32];
                    sprintf(id, "i%d", i);
                    sprintf(j, "{\"n\":%d}", i % 13);
                    HXREQUIRE_EQ_INT(put(d, "c", id, j), HXQ_OK);
                }
                HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
                if (which)
                    HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
                c.calls = 0;
                c.fail_after = k;
                c.fail_once = once;
                s = which ? hxq_index_check(d, "c", 0) : hxq_index_build(d, "c");
                c.paused = 1;
                HXREQUIRE_EQ_INT(hxq_index_state(d, "c", 0, &flags, NULL), HXQ_OK);
                if (s == HXQ_E_NOMEM) {
                    nomems++;
                    HXCHECK_EQ_UINT(flags, which ? HXQ_INDEX_BUILT : 0u);
                } else {
                    HXREQUIRE_EQ_INT(s, HXQ_OK);
                    HXCHECK_EQ_UINT(flags, HXQ_INDEX_BUILT);
                }
                c.paused = 0;
                c.fail_after = -1;
                HXCHECK_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
                HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
                HXREQUIRE_EQ_INT(c.live, 0);
                if (c.failures == 0)
                    break;
            }
            hxtests_note("%s, %s: %ld allocation points", which ? "check" : "build",
                         once ? "once" : "from each", k);
            HXCHECK(k > 3 && nomems > 3);
        }
}

/* ---- indexes kept through compactions (milestone 45) ------------------------------ */

/* Every built index of d checked against a build from the documents;
 * returns how many are built. */
static int checked_built(hxq_docs *d)
{
    const char *name;
    uint64_t count;
    uint32_t i, j, flags;
    int n = 0;
    for (i = 0; hxq_coll_at(d, i, &name, &count) == HXQ_OK; i++) {
        char nm[300];
        strcpy(nm, name);
        for (j = 0; hxq_index_state(d, nm, j, &flags, NULL) == HXQ_OK; j++)
            if (flags & HXQ_INDEX_BUILT) {
                const char *ip = NULL;
                HXCHECK_EQ_INT(hxq_index_check(d, nm, j), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_index_at(d, nm, j, &ip), HXQ_OK);
                wide_checked += strchr(ip, ',') != NULL;
                multi_checked += strstr(ip, "[*]") != NULL;
                part_checked += strstr(ip, " where ") || strchr(ip, '(');
                n++;
            }
    }
    return n;
}

/* A write of documents only (for between a compaction's steps). */
static void doc_write(hxq_docs *w)
{
    const char *c = colls[rnd() % 3];
    char id[8], j[64];
    sprintf(id, "i%u", rnd() % 12);
    if (rnd() % 4) {
        sprintf(j, "{\"n\":%u,\"s\":\"%c\"}", rnd() % 40, (char)('a' + rnd() % 3));
        HXREQUIRE_EQ_INT(put(w, c, id, j), HXQ_OK);
    } else {
        hxq_status s = hxq_doc_delete(w, c, id, (uint32_t)strlen(id));
        HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
    }
}

/* Random writers whose compactions (whole, and in steps of random budgets
 * with writes between) keep every built index, mapped: each one the index
 * a build from the documents gives, and the copy's checkpoint saves them,
 * so that an open from it loads them all. Without saved indexes (before
 * 7.0) a compaction keeps none. */
static void compactions_keep_the_indexes_body(void)
{
    const char *p = test_path("docckpt12.db");
    char want[1 << 15];
    uint32_t seed;
    int compactions = 0, kept = 0, stepped = 0, loaded = 0;
    wide_checked = multi_checked = part_checked = 0;
    for (seed = 1; seed <= 9; seed++) {
        /* 7 to 9: compound indexes (9.0 keeps them as 7.0 does), and 12.0's */
        hxq_db *db = NULL;
        hxq_docs *w = NULL;
        int i, in_txn = 0, syncs = 0, save;
        remove(p);
        rng = seed * 3266489917u;
        wide = seed > 7 ? 2 : seed > 6;
        save = wide || seed % 3 != 0 || test_key; /* (11.0 saves them: 7.0 and more) */
        HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE |
                                          (wide   ? HXQ_OPEN_COMPOUND_INDEXES
                                           : save ? HXQ_OPEN_SAVE_INDEXES
                                                  : 0),
                                   0, NULL, &db, &w),
                         HXQ_OK);
        for (i = 0; i < 900; i++) {
            int built, done = 0, n = 0;
            step(db, w, &in_txn, &syncs);
            if (i % 25 != 24 || in_txn)
                continue;
            view(w); /* builds the indexes the queries use */
            built = built_now(w);
            if (rnd() % 2) {
                HXREQUIRE_EQ_INT(hxq_docs_compact(w), HXQ_OK);
            } else {
                HXREQUIRE_EQ_INT(hxq_docs_compact_begin(w), HXQ_OK);
                while (!done) {
                    uint32_t k = rnd() % 4;
                    while (k--)
                        doc_write(w);
                    HXREQUIRE_EQ_INT(hxq_docs_compact_step(w, 1 + rnd() % 3000, &done), HXQ_OK);
                    n++;
                }
                stepped += n > 1;
            }
            compactions++;
            HXCHECK_EQ_INT(built_now(w), save ? built : 0);
            kept += checked_built(w);
            /* the copy's checkpoint has them: an open from it loads them */
            strcpy(want, view(w));
            close_both(db, w);
            {
                hxq_db *fdb = NULL;
                hxq_docs *fd = NULL;
                HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_READONLY, 0, NULL, &fdb, &fd), HXQ_OK);
                HXCHECK_EQ_INT(built_now(fd), save ? built : 0);
                loaded += checked_built(fd);
                HXCHECK_EQ_STR(view(fd), want);
                close_both(fdb, fd);
            }
            HXREQUIRE_EQ_INT(open_both(p, 0, 0, NULL, &db, &w), HXQ_OK);
        }
        if (in_txn)
            HXREQUIRE_EQ_INT(hxq_docs_rollback(w), HXQ_OK);
        close_both(db, w);
    }
    wide = 0;
    hxtests_note("%d compactions (%d in several steps): %d indexes kept, %d loaded from "
                 "their checkpoints, each checked against a build (%d checks of two paths)",
                 compactions, stepped, kept, loaded, wide_checked);
    hxtests_note("%d multikey indexes checked against a build", multi_checked);
    hxtests_note("%d on an expression or of part of a collection", part_checked);
    HXCHECK(wide_checked > 30 && multi_checked > 30 && part_checked > 30);
    HXCHECK(compactions > 100 && stepped > 30 && kept > 100 && loaded == kept);
}

HXTEST(compactions_keep_the_indexes, .timeout_ms = 300000)
{
    test_key = NULL;
    compactions_keep_the_indexes_body();
}

HXTEST(compactions_keep_the_indexes_encrypted, .timeout_ms = 300000)
{
    tk_run(compactions_keep_the_indexes_body);
}

/* 2000 documents in a RAM database through a counter, an index on n
 * built or not: the bytes a compaction reads. */
static uint64_t compaction_reads(int built, uint64_t *docs_bytes)
{
    hxq_storage ram, wrapped;
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    counted cn;
    int i;
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &ram), HXQ_OK);
    cn.in = ram;
    cn.read_bytes = 0;
    wrapped.read = cn_read;
    wrapped.append = cn_append;
    wrapped.size = cn_size;
    wrapped.sync = cn_sync;
    wrapped.truncate = cn_truncate;
    wrapped.close = cn_close;
    wrapped.ctx = &cn;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &wrapped;
    o.flags = HXQ_OPEN_SAVE_INDEXES;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    *docs_bytes = 0;
    for (i = 0; i < 2000; i++) {
        char id[16], j[96];
        sprintf(id, "doc%05d", i);
        sprintf(j, "{\"n\":%d,\"text\":\"a body of some length, as documents have\"}", i);
        HXREQUIRE_EQ_INT(put(d, "c", id, j), HXQ_OK);
        *docs_bytes += strlen(j);
    }
    if (built)
        HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
    cn.read_bytes = 0;
    { /* (a storage of the caller's: into another) */
        hxq_storage next;
        HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &next), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_compact_to(d, &next), HXQ_OK);
    }
    HXCHECK_EQ_INT(built_now(d), built);
    if (built)
        HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
    {
        uint64_t r = cn.read_bytes;
        HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        return r;
    }
}

/* Mapping an index reads each entry's record header and key, not its
 * document. */
HXTEST(a_kept_index_spares_the_documents)
{
    uint64_t docs_bytes = 0;
    uint64_t plain = compaction_reads(0, &docs_bytes);
    uint64_t mapped = compaction_reads(1, &docs_bytes);
    hxtests_note("a compaction read %llu bytes, %llu keeping the index (documents: %llu "
                 "bytes)",
                 (unsigned long long)plain, (unsigned long long)mapped,
                 (unsigned long long)docs_bytes);
    HXCHECK(mapped > plain);
    /* each entry: its record's header and key, and the key read again by
     * the key index to confirm its match (12 bytes: 00 'd' "c" 00 doc00000) */
    HXCHECK(mapped - plain <= 2000u * (20 + 2 * 12));
    HXCHECK(mapped - plain < docs_bytes);
}

/* Every allocation failing in a compaction with built indexes: it fails
 * as before or succeeds, and each index after it is right or unbuilt. */
HXTEST(compaction_keeping_indexes_allocation_failures, .timeout_ms = 120000)
{
    int once, partial = 0, whole = 0;
    for (once = 0; once <= 1; once++) {
        long k;
        int nomems = 0;
        for (k = 0;; k++) {
            counting c;
            hxq_allocator a = counting_allocator(&c, -1);
            hxq_options o;
            hxq_db *db = NULL;
            hxq_docs *d = NULL;
            hxq_status s;
            int i, n;
            memset(&c, 0, sizeof c);
            c.fail_after = -1;
            hxq_options_init(&o);
            o.crypto = test_key;
            o.flags = HXQ_OPEN_RAM | HXQ_OPEN_SAVE_INDEXES;
            o.alloc = &a;
            HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
            for (i = 0; i < 300; i++) {
                char id[16], j[48];
                sprintf(id, "i%d", i);
                sprintf(j, "{\"n\":%d,\"s\":\"%c\"}", i % 17, (char)('a' + i % 5));
                HXREQUIRE_EQ_INT(put(d, colls[i % 3], id, j), HXQ_OK);
            }
            for (i = 0; i < 3; i++) {
                HXREQUIRE_EQ_INT(hxq_index_create(d, colls[i], "n"), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_index_create(d, colls[i], "s"), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_index_build(d, colls[i]), HXQ_OK);
            }
            c.calls = 0;
            c.fail_after = k;
            c.fail_once = once;
            s = hxq_docs_compact(d);
            c.paused = 1;
            if (s == HXQ_E_NOMEM) {
                nomems++;
                HXCHECK_EQ_INT(built_now(d), 6); /* as they were */
            } else {
                HXREQUIRE_EQ_INT(s, HXQ_OK);
            }
            n = checked_built(d);
            if (s == HXQ_OK) {
                partial += n < 6;
                whole += n == 6;
            }
            c.paused = 0;
            c.fail_after = -1;
            HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            HXREQUIRE_EQ_INT(c.live, 0);
            if (c.failures == 0)
                break;
        }
        hxtests_note("%s: %ld allocation points, %d compactions failed", once ? "once" : "from each",
                     k, nomems);
        HXCHECK(k > 5 && nomems > 0);
    }
    hxtests_note("compactions that succeeded: %d keeping every index, %d some", whole, partial);
    HXCHECK(partial > 3 && whole >= 2); /* (whole: the runs where nothing fails) */
}

/* An index whose entries do not map is not kept (nor saved): entries of
 * another collection's documents, or an entry at a record its key has
 * since replaced. The others are kept. */
HXTEST(an_index_that_does_not_map_is_not_kept)
{
    const char *p = test_path("docckpt13.db");
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    hxq__dix *t;
    uint32_t flags;
    int i;
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE | HXQ_OPEN_SAVE_INDEXES, 0, NULL, &db, &d),
                     HXQ_OK);
    for (i = 0; i < 30; i++) {
        char id[16], j[48];
        sprintf(id, "i%d", i);
        sprintf(j, "{\"n\":%d,\"s\":\"%c\"}", i % 7, (char)('a' + i % 3));
        HXREQUIRE_EQ_INT(put(d, colls[i % 3], id, j), HXQ_OK);
    }
    for (i = 0; i < 3; i++) {
        HXREQUIRE_EQ_INT(hxq_index_create(d, colls[i], "n"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_index_build(d, colls[i]), HXQ_OK);
    }
    /* c and d hold each other's index */
    t = d->c[0].ix[0].ix;
    d->c[0].ix[0].ix = d->c[1].ix[0].ix;
    d->c[1].ix[0].ix = t;
    /* e's index kept aside while a document of it is written again */
    t = d->c[2].ix[0].ix;
    d->c[2].ix[0].ix = NULL;
    HXREQUIRE_EQ_INT(put(d, "e", "i2", "{\"n\":2,\"s\":\"c\"}"), HXQ_OK);
    d->c[2].ix[0].ix = t;
    HXREQUIRE_EQ_INT(hxq_index_create(d, "e", "s"), HXQ_OK); /* (and one right) */
    HXREQUIRE_EQ_INT(hxq_index_build(d, "e"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_compact(d), HXQ_OK);
    for (i = 0; i < 3; i++) {
        HXCHECK_EQ_INT(hxq_index_state(d, colls[i], 0, &flags, NULL), HXQ_OK);
        HXCHECK_EQ_UINT(flags, 0);
    }
    HXCHECK_EQ_INT(hxq_index_state(d, "e", 1, &flags, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(flags, HXQ_INDEX_BUILT);
    HXCHECK_EQ_INT(checked_built(d), 1);
    close_both(db, d);
    HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_READONLY, 0, NULL, &db, &d), HXQ_OK);
    HXCHECK_EQ_INT(built_now(d), 1); /* only the one saved */
    HXCHECK_EQ_INT(checked_built(d), 1);
    close_both(db, d);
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
    o.crypto = test_key;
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
static void a_compaction_carries_the_collections_body(void)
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

HXTEST(a_compaction_carries_the_collections)
{
    test_key = NULL;
    a_compaction_carries_the_collections_body();
}

HXTEST(a_compaction_carries_the_collections_encrypted)
{
    tk_run(a_compaction_carries_the_collections_body);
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
    o.crypto = test_key;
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

/* Seeds first to first + 3 (two tests, which a runner can run at once). */
static void refresh_follows(uint32_t first)
{
    const char *p = test_path("docckpt3.db");
    char at_sync[1 << 15];
    uint32_t seed;
    int refreshes = 0, kept = 0;
    for (seed = first; seed < first + 4; seed++) {
        hxq_db *db = NULL, *rdb = NULL;
        hxq_docs *w = NULL, *r = NULL;
        int i, in_txn = 0, syncs = 0;
        remove(p);
        rng = seed * 2246822519u;
        wide = seed > 6 ? 1 + (int)(seed % 2) : 0; /* (compound indexes; 12.0's) */
        HXREQUIRE_EQ_INT(open_both(p, HXQ_OPEN_CREATE | (wide ? HXQ_OPEN_COMPOUND_INDEXES : 0),
                                   seed % 2 ? 1 : 0, NULL, &db, &w),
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
    wide = 0;
    hxtests_note("%d refreshes checked, %d kept a built index", refreshes, kept);
    HXCHECK(refreshes > 300 && kept > 50);
}

static void refresh_seeds_1_to_4(void)
{
    refresh_follows(1);
}

static void refresh_seeds_5_to_8(void)
{
    refresh_follows(5);
}

HXTEST(a_refresh_follows_the_notes, .timeout_ms = 300000)
{
    test_key = NULL;
    refresh_seeds_1_to_4();
}

HXTEST(a_refresh_follows_the_notes_encrypted, .timeout_ms = 300000)
{
    tk_run(refresh_seeds_1_to_4);
}

HXTEST(a_refresh_follows_the_notes_more, .timeout_ms = 300000)
{
    test_key = NULL;
    refresh_seeds_5_to_8();
}

HXTEST(a_refresh_follows_the_notes_more_encrypted, .timeout_ms = 300000)
{
    tk_run(refresh_seeds_5_to_8);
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
        o.crypto = test_key;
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
