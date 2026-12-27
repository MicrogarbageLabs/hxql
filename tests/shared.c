/*
 * shared: readers beside a writer (HXQ_OPEN_SHARED, hxq_refresh). A
 * reader sees the writer's last sync and nothing after it: never part of
 * a transaction, never an unsynced write; checked with handles in one
 * process, at every cut of a log being appended to, across a fork, after
 * the writer compacts, with damage, and with a tail that shrinks while
 * the reader looks at it.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "test_key.h"
#include "hxq_internal.h"
#include "test_alloc.h"
#ifdef HXQ_ENABLE_DOCS
#  include "hxq_doc.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

/* ---- helpers ------------------------------------------------------------------ */

static char path_buf[1024];

static const char *test_path(const char *name)
{
    snprintf(path_buf, sizeof path_buf, "%s/%s", hxtests_dir(), name);
    remove(path_buf);
    return path_buf;
}

static hxq_status open_path(const char *path, uint32_t flags, hxq_db **db)
{
    hxq_options o;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.flags = flags;
    return hxq_open(path, &o, db);
}

static hxq_status open_st(hxq_storage *st, uint32_t flags, hxq_db **db)
{
    hxq_options o;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = st;
    o.flags = flags;
    return hxq_open(NULL, &o, db);
}

static hxq_status put_s(hxq_db *db, const char *k, const char *v)
{
    return hxq_put(db, k, (uint32_t)strlen(k), v, (uint32_t)strlen(v));
}

/* Every key and value, sorted, as one string. */
static const char *dump(hxq_db *db)
{
    static char out[1 << 16];
    static char lines[512][64];
    int n = 0, i, j;
    hxq_iter *it = NULL;
    const void *k;
    uint32_t kl, vl;
    size_t at = 0;
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
    while (hxq_iter_next(it, &k, &kl, &vl) == HXQ_OK) {
        char v[32];
        HXREQUIRE(n < 512 && kl < 24 && vl < sizeof v);
        HXREQUIRE_EQ_INT(hxq_iter_value(it, v, sizeof v, &vl), HXQ_OK);
        sprintf(lines[n++], "%.*s=%.*s;", (int)kl, (const char *)k, (int)vl, v);
    }
    hxq_iter_close(it);
    for (i = 1; i < n; i++)
        for (j = i; j > 0 && strcmp(lines[j - 1], lines[j]) > 0; j--) {
            char t[64];
            strcpy(t, lines[j]);
            strcpy(lines[j], lines[j - 1]);
            strcpy(lines[j - 1], t);
        }
    for (i = 0; i < n; i++) {
        size_t l = strlen(lines[i]);
        HXREQUIRE(at + l < sizeof out);
        memcpy(out + at, lines[i], l);
        at += l;
    }
    out[at] = 0;
    return out;
}

/* The same keys and values in both? (dump has one buffer) */
static int same_dump(hxq_db *a, hxq_db *b)
{
    static char one[1 << 16];
    strcpy(one, dump(a));
    return strcmp(one, dump(b)) == 0;
}

/* ---- a RAM storage the test can see into, grow, and make shrink ------------------ */

typedef struct
{
    hxq_storage inner;
    uint64_t ghost;  /* > 0: size() once says this much more than there is */
    long reads;
    long fail_read;  /* this read fails (counted from 1); 0: none */
    int failed;      /* it did */
} ram;

static int r_read(void *ctx, uint64_t at, void *buf, size_t n)
{
    ram *r = (ram *)ctx;
    if (++r->reads == r->fail_read) {
        r->failed = 1;
        return -1;
    }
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
    int rc = r->inner.size(r->inner.ctx, size);
    if (rc == 0 && r->ghost) { /* a tail the writer is cutting back just now */
        *size += r->ghost;
        r->ghost = 0;
    }
    return rc;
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
    memset(r, 0, sizeof *r);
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

static void ram_add(ram *r, const uint8_t *img, size_t n)
{
    uint64_t off;
    if (n)
        HXREQUIRE_EQ_INT(r->inner.append(r->inner.ctx, img, n, &off), 0);
}

static size_t ram_image(ram *r, uint8_t *img, size_t cap)
{
    uint64_t n = 0;
    r->inner.size(r->inner.ctx, &n);
    HXREQUIRE(n <= cap);
    HXREQUIRE_EQ_INT(r->inner.read(r->inner.ctx, 0, img, (size_t)n), 0);
    return (size_t)n;
}

static void ram_free(ram *r)
{
    r->inner.close(r->inner.ctx);
}

/* ---- in one process, on a file -------------------------------------------------- */

static void a_reader_sees_the_writers_last_sync_body(void)
{
    const char *p = test_path("shared1.db");
    hxq_db *w = NULL, *rd = NULL, *ro = NULL;
    hxq_stats st;

    HXREQUIRE_EQ_INT(open_path(p, HXQ_OPEN_CREATE, &w), HXQ_OK);
    HXCHECK_EQ_INT(put_s(w, "a", "1"), HXQ_OK);
    HXCHECK_EQ_INT(put_s(w, "b", "1"), HXQ_OK);

    /* The writer holds its lock: a plain reader is kept out, a shared one
     * is not, and sees nothing synced yet. */
    HXCHECK_EQ_INT(open_path(p, HXQ_OPEN_READONLY, &ro), HXQ_E_LOCKED);
    HXREQUIRE_EQ_INT(open_path(p, HXQ_OPEN_SHARED, &rd), HXQ_OK);
    HXCHECK_EQ_STR(dump(rd), "");
    HXCHECK_EQ_INT(put_s(rd, "x", "1"), HXQ_E_READONLY);

    HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
    HXCHECK_EQ_STR(dump(rd), ""); /* until it refreshes */
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
    HXCHECK_EQ_STR(dump(rd), "a=1;b=1;");
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK); /* nothing new */
    HXCHECK_EQ_STR(dump(rd), "a=1;b=1;");

    /* Unsynced writes, an open transaction: not seen. */
    HXCHECK_EQ_INT(put_s(w, "c", "1"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_begin(w), HXQ_OK);
    HXCHECK_EQ_INT(put_s(w, "d", "1"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_delete(w, "a", 1), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
    HXCHECK_EQ_STR(dump(rd), "a=1;b=1;");
    /* A rolled back one never is; a committed one, whole, at the sync. */
    HXCHECK_EQ_INT(hxq_rollback(w), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_begin(w), HXQ_OK);
    HXCHECK_EQ_INT(put_s(w, "e", "1"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_delete(w, "b", 1), HXQ_OK);
    HXCHECK_EQ_INT(hxq_commit(w), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
    HXCHECK_EQ_STR(dump(rd), "a=1;b=1;");
    HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
    HXCHECK_EQ_STR(dump(rd), "a=1;c=1;e=1;");
    HXCHECK_EQ_INT(hxq_get_stats(rd, &st), HXQ_OK);
    HXCHECK_EQ_UINT(st.format_major, test_key ? 11 : 4);
    HXCHECK_EQ_UINT(st.keys, 3);

    /* The writer's close syncs: seen. A writer opens beside a reader. */
    HXCHECK_EQ_INT(put_s(w, "f", "1"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(w), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
    HXCHECK_EQ_STR(dump(rd), "a=1;c=1;e=1;f=1;");
    HXREQUIRE_EQ_INT(open_path(p, 0, &w), HXQ_OK);
    HXCHECK_EQ_INT(put_s(w, "g", "1"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(w), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
    HXCHECK_EQ_STR(dump(rd), "a=1;c=1;e=1;f=1;g=1;");
    /* With only shared readers left, a plain reader gets in. */
    HXREQUIRE_EQ_INT(open_path(p, HXQ_OPEN_READONLY, &ro), HXQ_OK);
    hxq_close(ro);
    hxq_close(rd);
}

HXTEST(a_reader_sees_the_writers_last_sync)
{
    test_key = NULL;
    a_reader_sees_the_writers_last_sync_body();
}

HXTEST(a_reader_sees_the_writers_last_sync_encrypted)
{
    tk_run(a_reader_sees_the_writers_last_sync_body);
}

static void sync_writes_are_seen_at_once_body(void)
{
    const char *p = test_path("shared2.db");
    hxq_db *w = NULL, *rd = NULL;
    HXREQUIRE_EQ_INT(open_path(p, HXQ_OPEN_CREATE | HXQ_OPEN_SYNC_WRITES, &w), HXQ_OK);
    HXREQUIRE_EQ_INT(open_path(p, HXQ_OPEN_SHARED, &rd), HXQ_OK);
    HXCHECK_EQ_INT(put_s(w, "a", "1"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
    HXCHECK_EQ_STR(dump(rd), "a=1;");
    HXREQUIRE_EQ_INT(hxq_begin(w), HXQ_OK);
    HXCHECK_EQ_INT(put_s(w, "b", "1"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
    HXCHECK_EQ_STR(dump(rd), "a=1;");
    HXCHECK_EQ_INT(hxq_commit(w), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
    HXCHECK_EQ_STR(dump(rd), "a=1;b=1;");
    hxq_close(w);
    hxq_close(rd);
}

HXTEST(sync_writes_are_seen_at_once)
{
    test_key = NULL;
    sync_writes_are_seen_at_once_body();
}

HXTEST(sync_writes_are_seen_at_once_encrypted)
{
    tk_run(sync_writes_are_seen_at_once_body);
}

HXTEST(status_rules)
{
    const char *p = test_path("shared3.db");
    hxq_db *w = NULL, *rd = NULL;
    hxq_iter *it = NULL;
    hxq_options o;
    uint8_t img[64];

    HXCHECK_EQ_INT(hxq_refresh(NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(open_path(p, HXQ_OPEN_SHARED, &rd), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(open_path(p, HXQ_OPEN_SHARED | HXQ_OPEN_CREATE, &rd), HXQ_E_INVALID);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.flags = HXQ_OPEN_SHARED | HXQ_OPEN_RAM;
    HXCHECK_EQ_INT(hxq_open(NULL, &o, &rd), HXQ_E_INVALID);

    HXREQUIRE_EQ_INT(open_path(p, HXQ_OPEN_CREATE, &w), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(w), HXQ_E_INVALID); /* not a shared handle */
    HXCHECK_EQ_INT(put_s(w, "a", "1"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_sync(w), HXQ_OK);
    HXREQUIRE_EQ_INT(open_path(p, HXQ_OPEN_SHARED, &rd), HXQ_OK);
    HXCHECK_EQ_INT(hxq_delete(rd, "a", 1), HXQ_E_READONLY);
    HXCHECK_EQ_INT(hxq_begin(rd), HXQ_E_READONLY);
    HXCHECK_EQ_INT(hxq_compact(rd), HXQ_E_READONLY);
    HXCHECK_EQ_INT(hxq_sync(rd), HXQ_OK);

    /* Not under an iterator: the index must hold still. */
    HXCHECK_EQ_INT(put_s(w, "b", "1"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_sync(w), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_iter_open(rd, &it), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_E_BUSY);
    hxq_iter_close(it);
#ifdef HXQ_ENABLE_DOCS
    {
        hxq_docs *d = NULL;
        HXREQUIRE_EQ_INT(hxq_docs_open(rd, &d), HXQ_OK);
        HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_E_BUSY); /* milestone 20 */
        hxq_docs_close(d);
    }
#endif
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
    HXCHECK_EQ_STR(dump(rd), "a=1;b=1;");
    hxq_close(w);
    hxq_close(rd);

    /* A plain read-only handle does not refresh. */
    HXREQUIRE_EQ_INT(open_path(p, HXQ_OPEN_READONLY, &rd), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_E_INVALID);
    hxq_close(rd);

    /* Format 1 has no markers to stop at. */
    {
        ram r;
        hxq_storage st;
        hxq__header_encode(img, 1);
        st = ram_new(&r, img, HXQ_HEADER_SIZE);
        HXCHECK_EQ_INT(open_st(&st, HXQ_OPEN_SHARED, &rd), HXQ_E_FORMAT);
        ram_free(&r);
        /* An empty or unfinished one is not there yet. */
        st = ram_new(&r, img, 0);
        HXCHECK_EQ_INT(open_st(&st, HXQ_OPEN_SHARED, &rd), HXQ_E_CORRUPT);
        ram_free(&r);
        hxq__header_encode(img, 3);
        st = ram_new(&r, img, 20);
        HXCHECK_EQ_INT(open_st(&st, HXQ_OPEN_SHARED, &rd), HXQ_E_CORRUPT);
        ram_free(&r);
    }
}

/* ---- every cut of a log being appended to ------------------------------------------ */

#define MAXSYNC 64

typedef struct
{
    uint64_t end;  /* the log's size right after a sync: its marker's end */
    char state[512];
} sync_point;

/* A writer's script on a RAM storage, noting the state at every sync. */
static size_t script(uint8_t *img, size_t cap, sync_point *sp, int *nsp)
{
    ram r;
    hxq_storage st = ram_new(&r, NULL, 0);
    hxq_db *w = NULL;
    hxq_stats s;
    int i;
    size_t n;

    HXREQUIRE_EQ_INT(open_st(&st, 0, &w), HXQ_OK);
    *nsp = 0;
    for (i = 0; i < 40; i++) {
        char k[16], v[16];
        sprintf(k, "k%d", i % 9);
        sprintf(v, "%d", i);
        if (i % 7 == 3) {
            HXREQUIRE_EQ_INT(hxq_begin(w), HXQ_OK);
            HXREQUIRE_EQ_INT(put_s(w, k, v), HXQ_OK);
            HXREQUIRE_EQ_INT(put_s(w, "t", v), HXQ_OK);
            if (i % 2)
                HXREQUIRE_EQ_INT(hxq_commit(w), HXQ_OK);
            else
                HXREQUIRE_EQ_INT(hxq_rollback(w), HXQ_OK);
        } else if (i % 5 == 4) {
            hxq_status d = hxq_delete(w, k, (uint32_t)strlen(k));
            HXREQUIRE(d == HXQ_OK || d == HXQ_NOT_FOUND);
        } else {
            HXREQUIRE_EQ_INT(put_s(w, k, v), HXQ_OK);
        }
        if (i % 3 == 2) {
            HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_get_stats(w, &s), HXQ_OK);
            HXREQUIRE(*nsp < MAXSYNC);
            sp[*nsp].end = s.log_bytes;
            strcpy(sp[*nsp].state, dump(w));
            (*nsp)++;
        }
    }
    /* An unsynced tail, and an open transaction after it. */
    HXREQUIRE_EQ_INT(put_s(w, "late", "1"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_begin(w), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(w, "open", "1"), HXQ_OK);
    n = ram_image(&r, img, cap);
    hxq_close(w);
    ram_free(&r);
    return n;
}

/* The state a reader must see in a log cut at `cut`. */
static const char *seen_at(const sync_point *sp, int nsp, size_t cut)
{
    const char *want = "";
    int i;
    for (i = 0; i < nsp; i++)
        if (sp[i].end <= cut)
            want = sp[i].state;
    return want;
}

static void every_cut_of_a_growing_log_body(void)
{
    static uint8_t img[1 << 14];
    static sync_point sp[MAXSYNC];
    int nsp;
    size_t n = script(img, sizeof img, sp, &nsp), cut;

    HXREQUIRE(nsp > 8);
    /* Opened at every cut. */
    for (cut = HXQ_HEADER_SIZE; cut <= n; cut++) {
        ram r;
        hxq_storage st = ram_new(&r, img, cut);
        hxq_db *rd = NULL;
        hxq_stats s;
        HXREQUIRE_EQ_INT(open_st(&st, HXQ_OPEN_SHARED, &rd), HXQ_OK);
        HXCHECK_EQ_STR(dump(rd), seen_at(sp, nsp, cut));
        HXCHECK_EQ_INT(hxq_get_stats(rd, &s), HXQ_OK);
        HXCHECK_EQ_UINT(s.recovered_bytes, 0);
        hxq_close(rd);
        ram_free(&r);
    }
    /* Opened at one cut, refreshed at later ones as the log grows. */
    for (cut = HXQ_HEADER_SIZE; cut <= n; cut += 37) {
        ram r;
        hxq_storage st = ram_new(&r, img, cut);
        hxq_db *rd = NULL;
        size_t to = cut;
        HXREQUIRE_EQ_INT(open_st(&st, HXQ_OPEN_SHARED, &rd), HXQ_OK);
        while (to < n) {
            size_t next = to + 1 + (size_t)((to * 7919u) % 211u);
            if (next > n)
                next = n;
            ram_add(&r, img + to, next - to);
            to = next;
            HXREQUIRE_EQ_INT(hxq_refresh(rd), HXQ_OK);
            HXCHECK_EQ_STR(dump(rd), seen_at(sp, nsp, to));
        }
        hxq_close(rd);
        ram_free(&r);
    }
}

HXTEST(every_cut_of_a_growing_log)
{
    test_key = NULL;
    every_cut_of_a_growing_log_body();
}

HXTEST(every_cut_of_a_growing_log_encrypted)
{
    tk_run(every_cut_of_a_growing_log_body);
}

/* The marker search reads back from the end in 4 KiB pieces that
 * overlap: a last marker across the edge of a piece must still be found. */
HXTEST(a_last_marker_across_a_read_piece)
{
    static uint8_t val[8192];
    size_t tail;
    memset(val, 'v', sizeof val);
    for (tail = 4000; tail <= 4140; tail++) {
        ram r;
        hxq_storage st = ram_new(&r, NULL, 0);
        hxq_db *w = NULL, *rd = NULL;
        HXREQUIRE_EQ_INT(open_st(&st, 0, &w), HXQ_OK);
        HXREQUIRE_EQ_INT(put_s(w, "old", "1"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
        HXREQUIRE_EQ_INT(put_s(w, "a", "1"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK); /* the marker to find */
        /* an unsynced record of `tail` bytes after it */
        HXREQUIRE_EQ_INT(hxq_put(w, "t", 1, val, (uint32_t)(tail - 21)), HXQ_OK);
        HXREQUIRE_EQ_INT(open_st(&st, HXQ_OPEN_SHARED, &rd), HXQ_OK);
        HXCHECK_EQ_STR(dump(rd), "a=1;old=1;");
        hxq_close(rd);
        hxq_close(w);
        ram_free(&r);
    }
}

HXTEST(a_tail_that_shrinks_while_read)
{
    static uint8_t img[1 << 14];
    static sync_point sp[MAXSYNC];
    int nsp;
    size_t n = script(img, sizeof img, sp, &nsp);
    ram r;
    hxq_storage st = ram_new(&r, img, n);
    hxq_db *rd = NULL;
    /* size() says there is more than there is (a writer cutting its tail
     * back): reading there fails; the reader asks again. */
    r.ghost = 5000;
    HXREQUIRE_EQ_INT(open_st(&st, HXQ_OPEN_SHARED, &rd), HXQ_OK);
    HXCHECK_EQ_STR(dump(rd), seen_at(sp, nsp, n));
    r.ghost = 5000;
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
    HXCHECK_EQ_STR(dump(rd), seen_at(sp, nsp, n));
    hxq_close(rd);
    ram_free(&r);
}

HXTEST(damage_before_a_marker_stops_a_refresh)
{
    static uint8_t img[1 << 14], bad[1 << 14];
    static sync_point sp[MAXSYNC];
    int nsp;
    size_t n = script(img, sizeof img, sp, &nsp), first = (size_t)sp[2].end,
           last = (size_t)sp[nsp - 1].end, at;
    for (at = first; at < last; at += (at < last - 64 ? 13 : 1)) {
        ram r;
        hxq_storage st = ram_new(&r, img, first);
        hxq_db *rd = NULL;
        memcpy(bad, img, n);
        bad[at] ^= 0x10;
        HXREQUIRE_EQ_INT(open_st(&st, HXQ_OPEN_SHARED, &rd), HXQ_OK);
        ram_add(&r, bad + first, last - first);
        if (at >= last - HXQ_SYNC4_SIZE) {
            /* The last marker itself: as if never synced (as at open,
             * docs/FORMAT.md): the reader stops at the one before. */
            HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
            HXCHECK_EQ_STR(dump(rd), sp[nsp - 2].state);
        } else {
            HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_E_CORRUPT);
            HXCHECK_EQ_STR(dump(rd), sp[2].state); /* where it was */
            HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_E_CORRUPT);
        }
        hxq_close(rd);
        ram_free(&r);
    }
}

HXTEST(read_failures_in_a_refresh)
{
    static uint8_t img[1 << 14];
    static sync_point sp[MAXSYNC];
    int nsp, failed_handles = 0;
    size_t n = script(img, sizeof img, sp, &nsp), from = (size_t)sp[1].end;
    long k;
    for (k = 1;; k++) {
        ram r;
        hxq_storage st = ram_new(&r, img, from);
        hxq_db *rd = NULL;
        hxq_status s;
        HXREQUIRE_EQ_INT(open_st(&st, HXQ_OPEN_SHARED, &rd), HXQ_OK);
        ram_add(&r, img + from, n - from);
        r.fail_read = r.reads + k;
        s = hxq_refresh(rd);
        r.fail_read = 0;
        if (!r.failed) { /* past its last read */
            HXCHECK_EQ_INT(s, HXQ_OK);
            HXCHECK_EQ_STR(dump(rd), seen_at(sp, nsp, n));
            hxq_close(rd);
            ram_free(&r);
            break;
        }
        if (s == HXQ_OK) { /* the marker search asked again */
            HXCHECK_EQ_STR(dump(rd), seen_at(sp, nsp, n));
            hxq_close(rd);
            ram_free(&r);
            continue;
        }
        HXCHECK_EQ_INT(s, HXQ_E_IO);
        /* Either it stopped before changing anything and goes on, or it
         * failed half-way and the handle refuses everything. */
        s = hxq_refresh(rd);
        if (s == HXQ_OK) {
            HXCHECK_EQ_STR(dump(rd), seen_at(sp, nsp, n));
        } else {
            HXCHECK_EQ_INT(s, HXQ_E_IO);
            HXCHECK_EQ_INT(hxq_exists(rd, "k1", 2), HXQ_E_IO);
            failed_handles++;
        }
        hxq_close(rd);
        ram_free(&r);
        HXREQUIRE(k < 100000);
    }
    hxtests_note("%ld reads, %d of them failing the handle", k - 1, failed_handles);
    HXCHECK(failed_handles > 0);
}

/* ---- compaction under a reader --------------------------------------------------- */

static void a_writers_compaction_body(void)
{
    const char *p = test_path("shared4.db");
    hxq_db *w = NULL, *rd = NULL, *rd2 = NULL;
    hxq_iter *it = NULL;
    hxq_stats before, after;
    char old[1 << 12];
    int i;

    HXREQUIRE_EQ_INT(open_path(p, HXQ_OPEN_CREATE, &w), HXQ_OK);
    for (i = 0; i < 300; i++) {
        char k[16], v[16];
        sprintf(k, "k%d", i % 30);
        sprintf(v, "%d", i);
        HXREQUIRE_EQ_INT(put_s(w, k, v), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
    HXREQUIRE_EQ_INT(open_path(p, HXQ_OPEN_SHARED, &rd), HXQ_OK);
    HXREQUIRE_EQ_INT(open_path(p, HXQ_OPEN_SHARED, &rd2), HXQ_OK);
    strcpy(old, dump(rd));
    HXCHECK_EQ_INT(hxq_get_stats(rd, &before), HXQ_OK);

    /* A reader mid-iteration keeps going on the old file. */
    HXREQUIRE_EQ_INT(hxq_iter_open(rd2, &it), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_iter_next(it, NULL, NULL, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(w, "k0", "new"), HXQ_OK);
#ifdef _WIN32
    /* Windows will not rename over a file another handle has open: the
     * writer waits until the readers are gone. */
    HXCHECK_EQ_INT(hxq_compact(w), HXQ_E_BUSY);
    HXCHECK_EQ_INT(put_s(w, "k2", "still writable"), HXQ_OK);
    hxq_iter_close(it);
    hxq_close(rd);
    hxq_close(rd2);
    HXCHECK_EQ_INT(hxq_compact(w), HXQ_OK);
    HXREQUIRE_EQ_INT(open_path(p, HXQ_OPEN_SHARED, &rd), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get_stats(rd, &after), HXQ_OK);
    HXCHECK(after.log_bytes < before.log_bytes / 4);
    HXCHECK(strstr(dump(rd), "k0=new;") != NULL);
    hxq_close(w);
    hxq_close(rd);
    return;
#endif
    HXCHECK_EQ_INT(hxq_compact(w), HXQ_OK);
    while (hxq_iter_next(it, NULL, NULL, NULL) == HXQ_OK)
        ;
    hxq_iter_close(it);
    HXCHECK_EQ_STR(dump(rd), old); /* before its refresh: the old file */

    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get_stats(rd, &after), HXQ_OK);
    HXCHECK(after.log_bytes < before.log_bytes / 4);
    HXCHECK_EQ_UINT(after.keys, 30);
    HXCHECK(strstr(dump(rd), "k0=new;") != NULL);

    /* And on from there. */
    HXREQUIRE_EQ_INT(put_s(w, "k1", "newer"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
    HXCHECK(strstr(dump(rd), "k1=newer;") != NULL);
    HXCHECK_EQ_INT(hxq_refresh(rd2), HXQ_OK);
    HXCHECK(same_dump(rd2, rd));
    hxq_close(w);
    hxq_close(rd);
    hxq_close(rd2);
}

HXTEST(a_writers_compaction)
{
    test_key = NULL;
    a_writers_compaction_body();
}

HXTEST(a_writers_compaction_encrypted)
{
    tk_run(a_writers_compaction_body);
}

/* A reader follows a writer's compactions that encrypt, rekey and
 * decrypt: it follows copies under its key; an encrypted, a rekeyed or a
 * decrypted copy is HXQ_E_KEY, and the reader stays as it was until opened
 * again with the new key, or with none. */
HXTEST(a_reader_through_encrypting_compactions)
{
    hxq_crypto a = tk_make(1), b = tk_make(2);
    const char *p = test_path("shared_enc.db");
    hxq_options o;
    hxq_db *w = NULL, *rd = NULL;
    char path[1024];
    int i;
    snprintf(path, sizeof path, "%s", p);
#ifdef _WIN32
    return; /* (Windows will not rename over a file a reader has open) */
#endif
    HXREQUIRE_EQ_INT(open_path(path, HXQ_OPEN_CREATE, &w), HXQ_OK); /* plain */
    for (i = 0; i < 40; i++) {
        char k[16];
        sprintf(k, "k%d", i % 10);
        HXREQUIRE_EQ_INT(put_s(w, k, "plain"), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_SHARED;
    o.crypto = &a;
    HXCHECK_EQ_INT(hxq_open(path, &o, &rd), HXQ_E_KEY); /* plain, with a key */
    o.crypto = NULL;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &rd), HXQ_OK);
    HXCHECK_EQ_INT(hxq_compact_crypto(w, &a), HXQ_OK); /* encrypt */
    HXREQUIRE_EQ_INT(put_s(w, "k0", "sealed"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact(w), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_E_KEY); /* no key: stays */
    HXCHECK(strstr(dump(rd), "k0=plain;") != NULL);
    hxq_close(rd);
    o.crypto = &a;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &rd), HXQ_OK);
    HXCHECK(strstr(dump(rd), "k0=sealed;") != NULL);
    HXREQUIRE_EQ_INT(put_s(w, "k1", "more"), HXQ_OK); /* refreshes under the key */
    HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
    HXCHECK(strstr(dump(rd), "k1=more;") != NULL);
    HXREQUIRE_EQ_INT(hxq_compact(w), HXQ_OK); /* a new salt, the same key */
    HXREQUIRE_EQ_INT(put_s(w, "k2", "salted"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
    HXCHECK(same_dump(rd, w));
    HXCHECK_EQ_INT(hxq_compact_crypto(w, &b), HXQ_OK); /* rekey */
    HXREQUIRE_EQ_INT(hxq_compact(w), HXQ_OK);
    HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_E_KEY);
    HXCHECK(strstr(dump(rd), "k2=salted;") != NULL);
    hxq_close(rd);
    o.crypto = &b;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &rd), HXQ_OK);
    HXCHECK(same_dump(rd, w));
    HXCHECK_EQ_INT(hxq_compact_crypto(w, NULL), HXQ_OK); /* decrypt */
    HXREQUIRE_EQ_INT(put_s(w, "k3", "open"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact(w), HXQ_OK);
    for (i = 0; i < 2; i++) { /* refused, however often: it has no tags */
        HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_E_KEY);
        HXCHECK(strstr(dump(rd), "k2=salted;") != NULL);
        HXCHECK(strstr(dump(rd), "k3=open;") == NULL);
    }
    hxq_close(rd);
    o.crypto = NULL;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &rd), HXQ_OK);
    HXCHECK(strstr(dump(rd), "k3=open;") != NULL);
    HXCHECK(same_dump(rd, w));
    hxq_close(w);
    hxq_close(rd);
}

/* A reader opened on an encrypted database's file before its creation
 * was synced (the header alone, or the KEY record without its marker)
 * sees it empty, then checks the KEY record at the refresh that first
 * finds a marker. */
HXTEST(a_reader_before_the_key_is_synced)
{
    hxq_crypto a = tk_make(1);
    static uint8_t img[4096];
    const char *p = test_path("shared_enc0.db");
    char path[1024], made[1024];
    hxq_options o;
    hxq_db *w = NULL;
    FILE *f;
    size_t n, cut;
    snprintf(made, sizeof made, "%s", p);
    snprintf(path, sizeof path, "%s", test_path("shared_enc1.db"));
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    o.crypto = &a;
    HXREQUIRE_EQ_INT(hxq_open(made, &o, &w), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(w, "x", "1"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(w), HXQ_OK);
    f = fopen(made, "rb");
    HXREQUIRE(f != NULL);
    n = fread(img, 1, sizeof img, f);
    fclose(f);
    for (cut = HXQ_HEADER_SIZE; cut <= HXQ_HEADER_SIZE + HXQ_KEY_SIZE; cut += HXQ_KEY_SIZE) {
        hxq_db *rd = NULL;
        hxq_stats st;
        f = fopen(path, "wb");
        HXREQUIRE(f != NULL);
        HXREQUIRE_EQ_UINT(fwrite(img, 1, cut, f), cut);
        fclose(f);
        o.flags = HXQ_OPEN_SHARED;
        HXREQUIRE_EQ_INT(hxq_open(path, &o, &rd), HXQ_OK);
        HXCHECK_EQ_INT(hxq_get_stats(rd, &st), HXQ_OK);
        HXCHECK_EQ_UINT(st.keys, 0);
        f = fopen(path, "ab");
        HXREQUIRE(f != NULL);
        HXREQUIRE_EQ_UINT(fwrite(img + cut, 1, n - cut, f), n - cut);
        fclose(f);
        HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
        HXCHECK_EQ_STR(dump(rd), "x=1;");
        hxq_close(rd);
    }
}

/* The nonce a reader remembers of the last record it read is that record's,
 * not that of the one a compaction's file has at the same offset. */
HXTEST(a_reader_forgets_the_old_files_nonces)
{
    hxq_crypto a = tk_make(1);
    const char *p = test_path("shared_enc2.db");
    char path[1024], buf[8];
    hxq_options o;
    hxq_db *w = NULL, *rd = NULL;
    uint32_t n = 0;
    hxq_status s;
    snprintf(path, sizeof path, "%s", p);
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    o.crypto = &a;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &w), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(w, "x", "1"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact(w), HXQ_OK); /* (x is at one offset in both copies) */
    o.flags = HXQ_OPEN_SHARED;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &rd), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(rd, "x", 1, buf, sizeof buf, &n), HXQ_OK);
    s = hxq_compact(w);
    if (s == HXQ_E_BUSY) { /* Windows: not under a reader */
        hxq_close(rd);
        hxq_close(w);
        return;
    }
    HXREQUIRE_EQ_INT(s, HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_refresh(rd), HXQ_OK);
    n = 0;
    HXCHECK_EQ_INT(hxq_get(rd, "x", 1, buf, sizeof buf, &n), HXQ_OK);
    HXCHECK(n == 1 && buf[0] == '1');
    hxq_close(rd);
    hxq_close(w);
}

static void refresh_allocation_failures_body(void)
{
    const char *p = test_path("shared5.db");
    long fail;
    int once, compacted;
#ifdef _WIN32
    for (compacted = 0; compacted < 1; compacted++) /* see a_writers_compaction */
#else
    for (compacted = 0; compacted < 2; compacted++)
#endif
        for (once = 0; once < 2; once++) {
            for (fail = 0;; fail++) {
                counting c;
                hxq_allocator a = counting_allocator(&c, -1);
                hxq_options o;
                hxq_db *w = NULL, *rd = NULL;
                char before[1 << 13], want[1 << 13];
                hxq_status s;
                int i;
                remove(p);
                HXREQUIRE_EQ_INT(open_path(p, HXQ_OPEN_CREATE, &w), HXQ_OK);
                HXREQUIRE_EQ_INT(put_s(w, "first", "1"), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
                hxq_options_init(&o);
                o.crypto = test_key;
                o.flags = HXQ_OPEN_SHARED;
                o.alloc = &a;
                o.initial_buckets = 4;
                HXREQUIRE_EQ_INT(hxq_open(p, &o, &rd), HXQ_OK);
                strcpy(before, dump(rd));
                for (i = 0; i < 200; i++) { /* the reader's index must grow */
                    char k[16];
                    sprintf(k, "n%d", i);
                    HXREQUIRE_EQ_INT(put_s(w, k, "v"), HXQ_OK);
                }
                if (compacted)
                    HXREQUIRE_EQ_INT(hxq_compact(w), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
                strcpy(want, dump(w));

                c.calls = 0;
                c.fail_after = fail;
                c.fail_once = once;
                s = hxq_refresh(rd);
                c.paused = 1;
                if (s == HXQ_OK) {
                    HXCHECK_EQ_STR(dump(rd), want);
                } else {
                    HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
                    HXCHECK_EQ_STR(dump(rd), before);
                }
                c.paused = 0;
                c.fail_after = -1;
                HXCHECK_EQ_INT(hxq_refresh(rd), HXQ_OK);
                HXCHECK_EQ_STR(dump(rd), want);
                hxq_close(rd);
                hxq_close(w);
                HXCHECK_EQ_UINT(c.live, 0);
                HXCHECK_EQ_UINT(c.bytes, 0);
                if (c.failures == 0)
                    break;
                HXREQUIRE(fail < 10000);
            }
            hxtests_note("%s, %s: %ld allocation points",
                         compacted ? "after a compaction" : "appended",
                         once ? "once" : "from there on", fail);
        }
}

HXTEST(refresh_allocation_failures, .timeout_ms = 60000)
{
    test_key = NULL;
    refresh_allocation_failures_body();
}

HXTEST(refresh_allocation_failures_encrypted, .timeout_ms = 60000)
{
    tk_run(refresh_allocation_failures_body);
}

/* ---- across processes ----------------------------------------------------------- */

#ifndef _WIN32
/* A child writes pairs of keys (k<i>, m<i>) in transactions, syncing
 * often; the parent refreshes as it goes. Every state it sees holds
 * k0..k<n-1> and m0..m<n-1> exactly, for some n that never goes back. */
HXTEST(a_writer_in_another_process, .timeout_ms = 60000)
{
    const char *p = test_path("shared6.db");
    hxq_db *w = NULL, *rd = NULL;
    pid_t pid;
    int status, last = 0, seen = 0, done = 0;
    long rounds = 0;

    HXREQUIRE_EQ_INT(open_path(p, HXQ_OPEN_CREATE, &w), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(w), HXQ_OK);
    fflush(NULL);
    pid = fork();
    HXREQUIRE(pid >= 0);
    if (pid == 0) {
        int i, ok = open_path(p, 0, &w) == HXQ_OK;
        for (i = 0; ok && i < 400; i++) {
            char k[16];
            ok = hxq_begin(w) == HXQ_OK;
            sprintf(k, "k%d", i);
            ok = ok && put_s(w, k, "x") == HXQ_OK;
            sprintf(k, "m%d", i);
            ok = ok && put_s(w, k, "y") == HXQ_OK;
            ok = ok && hxq_commit(w) == HXQ_OK;
            if (i % 3 == 0)
                ok = ok && hxq_sync(w) == HXQ_OK;
            if (i % 97 == 96)
                ok = ok && hxq_compact(w) == HXQ_OK;
        }
        ok = ok && put_s(w, "done", "1") == HXQ_OK && hxq_close(w) == HXQ_OK;
        _exit(ok ? 0 : 1);
    }
    HXREQUIRE_EQ_INT(open_path(p, HXQ_OPEN_SHARED, &rd), HXQ_OK);
    while (!done && rounds < 2000000) {
        uint64_t n;
        int i;
        rounds++;
        HXREQUIRE_EQ_INT(hxq_refresh(rd), HXQ_OK);
        done = hxq_exists(rd, "done", 4) == HXQ_OK;
        n = hxq_count(rd) - (uint64_t)done;
        HXREQUIRE(n % 2 == 0); /* never half a transaction */
        HXREQUIRE((int)(n / 2) >= last);
        last = (int)(n / 2);
        for (i = 0; i < last; i++) {
            char k[16];
            sprintf(k, "k%d", i);
            HXREQUIRE_EQ_INT(hxq_exists(rd, k, (uint32_t)strlen(k)), HXQ_OK);
            sprintf(k, "m%d", i);
            HXREQUIRE_EQ_INT(hxq_exists(rd, k, (uint32_t)strlen(k)), HXQ_OK);
        }
        if (last > 0 && last < 400)
            seen++;
    }
    HXREQUIRE_EQ_INT(waitpid(pid, &status, 0), pid);
    HXCHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    HXCHECK(done);
    HXCHECK_EQ_INT(last, 400);
    hxtests_note("%ld refreshes, %d of them between the first and last pair", rounds,
                 seen);
    hxq_close(rd);
}
#endif

HXTESTS_MAIN()
