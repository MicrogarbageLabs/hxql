/*
 * txn: transactions (format 3). Commit and rollback, the status rules,
 * what a rollback puts back (the store, its stats, the log's size), an
 * unfinished transaction dropped at open (cut at every byte), damage in
 * and around transactions, compaction to transaction id 0, syncs with
 * HXQ_OPEN_SYNC_WRITES, storage failures at every call of a transaction,
 * allocation failures, and a random run against a model.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "hxq_internal.h" /* the format, to read and build logs */
#include "test_alloc.h"
#ifdef HXQ_ENABLE_DOCS
#  include "hxq_doc.h"
#endif

#include <stdio.h>
#include <string.h>

/* ---- a RAM storage that counts calls and fails on command ------------------- */

typedef struct
{
    hxq_storage inner;
    long appends, reads, truncates, syncs;
    long fail_append, fail_read, fail_truncate, fail_sync; /* -1: never */
    int paused; /* calls are not counted and never fail */
} spy;

/* Count a call; nonzero if it is the one to fail. */
static int s_fails(spy *f, long *count, long fail)
{
    if (f->paused)
        return 0;
    return (*count)++ == fail;
}

static int s_read(void *ctx, uint64_t at, void *buf, size_t n)
{
    spy *f = (spy *)ctx;
    if (s_fails(f, &f->reads, f->fail_read))
        return -1;
    return f->inner.read(f->inner.ctx, at, buf, n);
}

static int s_append(void *ctx, const void *buf, size_t n, uint64_t *off)
{
    spy *f = (spy *)ctx;
    if (s_fails(f, &f->appends, f->fail_append))
        return -1;
    return f->inner.append(f->inner.ctx, buf, n, off);
}

static int s_size(void *ctx, uint64_t *size)
{
    spy *f = (spy *)ctx;
    return f->inner.size(f->inner.ctx, size);
}

static int s_sync(void *ctx)
{
    spy *f = (spy *)ctx;
    if (s_fails(f, &f->syncs, f->fail_sync))
        return -1;
    return f->inner.sync(f->inner.ctx);
}

static int s_truncate(void *ctx, uint64_t size)
{
    spy *f = (spy *)ctx;
    if (s_fails(f, &f->truncates, f->fail_truncate))
        return -1;
    return f->inner.truncate(f->inner.ctx, size);
}

static void s_close(void *ctx)
{
    (void)ctx; /* the inner storage stays, for the test to read */
}

static hxq_storage spy_storage(spy *f)
{
    hxq_storage st;
    memset(f, 0, sizeof *f);
    f->fail_append = f->fail_read = f->fail_truncate = f->fail_sync = -1;
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &f->inner), HXQ_OK);
    st.read = s_read;
    st.append = s_append;
    st.size = s_size;
    st.sync = s_sync;
    st.truncate = s_truncate;
    st.close = s_close;
    st.ctx = f;
    return st;
}

static void spy_free(spy *f)
{
    f->inner.close(f->inner.ctx);
}

static hxq_status open_on(hxq_storage *st, uint32_t flags, hxq_db **db)
{
    hxq_options o;
    hxq_options_init(&o);
    o.storage = st;
    o.flags = flags;
    return hxq_open(NULL, &o, db);
}

static uint64_t spy_size(spy *f)
{
    uint64_t n = 0;
    f->inner.size(f->inner.ctx, &n);
    return n;
}

/* The log's bytes. */
static size_t spy_image(spy *f, uint8_t *img, size_t cap)
{
    uint64_t n = spy_size(f);
    HXREQUIRE(n <= cap);
    HXREQUIRE_EQ_INT(f->inner.read(f->inner.ctx, 0, img, (size_t)n), 0);
    return (size_t)n;
}

/* A fresh spy holding the given bytes. */
static void spy_load(spy *f, hxq_storage *st, const uint8_t *img, size_t n)
{
    uint64_t off;
    *st = spy_storage(f);
    if (n)
        HXREQUIRE_EQ_INT(f->inner.append(f->inner.ctx, img, n, &off), 0);
}

/* ---- helpers ------------------------------------------------------------------- */

static hxq_status put_s(hxq_db *db, const char *k, const char *v)
{
    return hxq_put(db, k, (uint32_t)strlen(k), v, (uint32_t)strlen(v));
}

static hxq_status del_s(hxq_db *db, const char *k)
{
    return hxq_delete(db, k, (uint32_t)strlen(k));
}

static const char *get_s(hxq_db *db, const char *k)
{
    static char buf[4096];
    uint32_t n = 0;
    hxq_status s = hxq_get(db, k, (uint32_t)strlen(k), buf, sizeof buf - 1, &n);
    if (s == HXQ_NOT_FOUND)
        return NULL;
    HXCHECK_EQ_INT(s, HXQ_OK);
    if (s != HXQ_OK)
        return "<error>";
    buf[n] = 0;
    return buf;
}

static int is(const char *got, const char *want)
{
    if (!got || !want)
        return got == want;
    return strcmp(got, want) == 0;
}

static hxq_stats stats_of(hxq_db *db)
{
    hxq_stats st;
    HXCHECK_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    return st;
}

/* Every key and value, sorted, as one string: a whole-store snapshot. */
static const char *dump(hxq_db *db)
{
    static char out[1 << 16];
    char lines[256][80];
    int n = 0, i, j;
    hxq_iter *it = NULL;
    const void *k;
    uint32_t kl, vl;
    size_t at = 0;
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
    while (hxq_iter_next(it, &k, &kl, &vl) == HXQ_OK) {
        static char v[1 << 13];
        HXREQUIRE(n < 256 && kl < 30 && vl < sizeof v);
        HXREQUIRE_EQ_INT(hxq_iter_value(it, v, sizeof v, &vl), HXQ_OK);
        if (vl > 30) /* long values by their length (and checked by get_s) */
            sprintf(lines[n++], "%.*s=<%u>;", (int)kl, (const char *)k, (unsigned)vl);
        else
            sprintf(lines[n++], "%.*s=%.*s;", (int)kl, (const char *)k, (int)vl, v);
    }
    hxq_iter_close(it);
    for (i = 1; i < n; i++) /* insertion sort: the order is unspecified */
        for (j = i; j > 0 && strcmp(lines[j - 1], lines[j]) > 0; j--) {
            char t[80];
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

/* Walk a log's records: count each op, and note any nonzero txn id. */
static void census(const uint8_t *img, size_t n, int ops[6], int *txn_ids)
{
    size_t off = HXQ_HEADER_SIZE;
    memset(ops, 0, 6 * sizeof *ops);
    *txn_ids = 0;
    while (off + HXQ_RECORD_HEADER_SIZE <= n) {
        hxq_record r;
        HXREQUIRE_EQ_INT(hxq__record_decode(img + off, img[8], HXQ_MAX_KEY_CAP,
                                            HXQ_MAX_VALUE_CAP, n - off, &r),
                         HXQ_OK);
        HXREQUIRE(r.op < 6);
        ops[r.op]++;
        if (r.txn && r.op != HXQ_OP_COMMIT)
            (*txn_ids)++;
        off += HXQ_RECORD_HEADER_SIZE + r.klen + r.vlen;
    }
    HXCHECK_EQ_UINT(off, n);
}

/* ---- basics ------------------------------------------------------------------- */

HXTEST(commit_makes_the_writes_one)
{
    spy f;
    hxq_storage st = spy_storage(&f);
    hxq_db *db = NULL;
    uint8_t img[4096];
    size_t n;
    int ops[6], ids;
    uint64_t start;

    HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
    HXCHECK_EQ_UINT(stats_of(db).format_major, 4);
    HXREQUIRE_EQ_INT(put_s(db, "c", "old"), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "d", "keep"), HXQ_OK);
    start = spy_size(&f);

    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(put_s(db, "a", "1"), HXQ_OK);
    HXCHECK_EQ_INT(put_s(db, "b", "2"), HXQ_OK);
    HXCHECK_EQ_INT(put_s(db, "a", "11"), HXQ_OK);
    HXCHECK_EQ_INT(del_s(db, "c"), HXQ_OK);
    HXCHECK_EQ_INT(del_s(db, "c"), HXQ_NOT_FOUND);
    /* Reads see the transaction's writes. */
    HXCHECK(is(get_s(db, "a"), "11"));
    HXCHECK(is(get_s(db, "c"), NULL));
    HXCHECK_EQ_UINT(hxq_count(db), 3);
    HXCHECK_EQ_STR(dump(db), "a=11;b=2;d=keep;");
    HXCHECK_EQ_INT(hxq_commit(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_commit(db), HXQ_E_INVALID); /* it is over */
    HXCHECK_EQ_UINT(spy_size(&f), start + 22 + 22 + 23 + 21 + HXQ_COMMIT_SIZE);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);

    n = spy_image(&f, img, sizeof img);
    census(img, n, ops, &ids);
    HXCHECK_EQ_INT(ops[HXQ_OP_PUT], 5);
    HXCHECK_EQ_INT(ops[HXQ_OP_DELETE], 1);
    HXCHECK_EQ_INT(ops[HXQ_OP_COMMIT], 1);
    HXCHECK_EQ_INT(ops[HXQ_OP_SYNC], 1); /* the close's */
    HXCHECK_EQ_INT(ids, 4);
    HXCHECK_EQ_INT(hxq__commit_check(img + start + 88, 1, start), HXQ_OK);

    HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
    HXCHECK_EQ_STR(dump(db), "a=11;b=2;d=keep;");
    HXCHECK_EQ_UINT(stats_of(db).recovered_bytes, 0);
    /* The next transaction gets a larger id. */
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(put_s(db, "e", "5"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_commit(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    n = spy_image(&f, img, sizeof img);
    {
        hxq_record r;
        size_t at = n - HXQ_SYNC4_SIZE - HXQ_COMMIT_SIZE;
        HXREQUIRE_EQ_INT(hxq__record_decode(img + at, 4, 64, 64, n - at, &r), HXQ_OK);
        HXCHECK_EQ_UINT(r.op, HXQ_OP_COMMIT);
        HXCHECK_EQ_UINT(r.txn, 2);
    }
    spy_free(&f);
}

HXTEST(rollback_puts_everything_back)
{
    spy f;
    hxq_storage st = spy_storage(&f);
    hxq_db *db = NULL;
    hxq_stats before, after;
    char want[1 << 12];
    int i;

    HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
    for (i = 0; i < 40; i++) {
        char k[16], v[16];
        sprintf(k, "k%d", i);
        sprintf(v, "v%d", i);
        HXREQUIRE_EQ_INT(put_s(db, k, v), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(put_s(db, "k3", "again"), HXQ_OK); /* an older record too */
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "dirty", "after the marker"), HXQ_OK);
    strcpy(want, dump(db));
    before = stats_of(db);

    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    for (i = 0; i < 200; i++) { /* overwrites, deletes, new keys, put again */
        char k[16], v[16];
        sprintf(k, "k%d", (i * 7) % 60);
        sprintf(v, "t%d", i);
        if (i % 3 == 2) {
            hxq_status s = del_s(db, k);
            HXCHECK(s == HXQ_OK || s == HXQ_NOT_FOUND);
        } else {
            HXCHECK_EQ_INT(put_s(db, k, v), HXQ_OK);
        }
    }
    HXCHECK(strcmp(dump(db), want) != 0);
    HXCHECK_EQ_INT(hxq_rollback(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_rollback(db), HXQ_E_INVALID);

    after = stats_of(db);
    HXCHECK_EQ_STR(dump(db), want);
    HXCHECK_EQ_UINT(after.keys, before.keys);
    HXCHECK_EQ_UINT(after.log_bytes, before.log_bytes);
    HXCHECK_EQ_UINT(after.live_bytes, before.live_bytes);
    HXCHECK_EQ_UINT(spy_size(&f), before.log_bytes);

    /* The store goes on as if nothing happened; the close's marker covers
     * the write made before the transaction. */
    HXCHECK_EQ_INT(put_s(db, "after", "x"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
    HXCHECK(is(get_s(db, "after"), "x"));
    HXCHECK(is(get_s(db, "dirty"), "after the marker"));
    HXCHECK(is(get_s(db, "k3"), "again"));
    HXCHECK_EQ_UINT(hxq_count(db), before.keys + 1);
    hxq_close(db);
    spy_free(&f);
}

HXTEST(empty_transactions_write_nothing)
{
    spy f;
    hxq_storage st = spy_storage(&f);
    hxq_db *db = NULL;
    uint64_t size;
    HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
    size = spy_size(&f);
    HXCHECK_EQ_INT(hxq_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(del_s(db, "absent"), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_commit(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_rollback(db), HXQ_OK);
    HXCHECK_EQ_UINT(spy_size(&f), size);
    HXCHECK_EQ_UINT(f.appends, 1); /* the header */
    hxq_close(db);
    spy_free(&f);
}

HXTEST(close_rolls_back)
{
    spy f;
    hxq_storage st = spy_storage(&f);
    hxq_db *db = NULL;
    uint64_t size;
    HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "a", "1"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    size = spy_size(&f);
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "a", "2"), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "b", "2"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_UINT(spy_size(&f), size); /* cut, and nothing new to mark */
    HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
    HXCHECK_EQ_STR(dump(db), "a=1;");
    hxq_close(db);
    spy_free(&f);
}

HXTEST(status_rules)
{
    spy f, g;
    hxq_storage st = spy_storage(&f), dst = spy_storage(&g);
    hxq_db *db = NULL;
    hxq_iter *it = NULL;

    HXCHECK_EQ_INT(hxq_begin(NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_commit(NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_rollback(NULL), HXQ_E_INVALID);

    HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_commit(db), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_rollback(db), HXQ_E_INVALID);
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_begin(db), HXQ_E_BUSY);
    HXCHECK_EQ_INT(put_s(db, "a", "1"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_sync(db), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_compact_to(db, &dst), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_E_BUSY);

    /* Iterators see the transaction; it cannot end under one. */
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
    HXCHECK_EQ_INT(hxq_iter_next(it, NULL, NULL, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_commit(db), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_rollback(db), HXQ_E_BUSY);
    HXCHECK_EQ_INT(put_s(db, "b", "1"), HXQ_E_BUSY);
    hxq_iter_close(it);

    HXCHECK_EQ_INT(hxq_commit(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_sync(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_compact_to(db, &dst), HXQ_OK);
    HXCHECK(is(get_s(db, "a"), "1"));
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);

    /* Read-only. */
    HXREQUIRE_EQ_INT(open_on(&dst, HXQ_OPEN_READONLY, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_begin(db), HXQ_E_READONLY);
    hxq_close(db);
    spy_free(&f);
    spy_free(&g);
}

HXTEST(compact_inside_a_transaction_is_busy)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_rollback(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_OK);
    hxq_close(db);
}

HXTEST(older_formats_need_a_compaction)
{
    spy f;
    hxq_storage st;
    hxq_db *db = NULL;
    uint8_t img[256];
    int major;
    for (major = 1; major <= 2; major++) {
        hxq__header_encode(img, (uint16_t)major);
        spy_load(&f, &st, img, HXQ_HEADER_SIZE);
        HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
        HXCHECK_EQ_UINT(stats_of(db).format_major, (unsigned)major);
        HXCHECK_EQ_INT(put_s(db, "a", "1"), HXQ_OK);
        HXCHECK_EQ_INT(hxq_begin(db), HXQ_E_FORMAT);
        HXCHECK_EQ_INT(put_s(db, "b", "2"), HXQ_OK); /* not in a transaction */
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
        HXCHECK_EQ_STR(dump(db), "a=1;b=2;");
        hxq_close(db);
        spy_free(&f);
    }
}

HXTEST(a_failed_handle_ends_the_transaction_in_io)
{
    spy f;
    hxq_storage st = spy_storage(&f);
    hxq_db *db = NULL;
    HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "a", "1"), HXQ_OK);
    f.fail_append = f.appends + 1; /* the next write's key fails ... */
    f.fail_truncate = f.truncates; /* ... and cannot be cut away */
    HXCHECK_EQ_INT(put_s(db, "b", "1"), HXQ_E_IO);
    HXCHECK_EQ_INT(put_s(db, "c", "1"), HXQ_E_IO);
    HXCHECK_EQ_INT(hxq_commit(db), HXQ_E_IO);
    HXCHECK_EQ_INT(hxq_rollback(db), HXQ_E_IO);
    HXCHECK_EQ_INT(hxq_begin(db), HXQ_E_IO);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    /* The next open drops the unfinished transaction. */
    HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
    HXCHECK_EQ_STR(dump(db), "");
    HXCHECK(stats_of(db).recovered_bytes > 0);
    hxq_close(db);
    spy_free(&f);
}

#ifdef HXQ_ENABLE_DOCS
HXTEST(transactions_and_docs_handles_exclude_each_other)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *docs = NULL;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_open(db, &docs), HXQ_E_BUSY);
    HXCHECK(docs == NULL);
    HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &docs), HXQ_OK);
    HXCHECK_EQ_INT(hxq_begin(db), HXQ_E_BUSY);
    hxq_docs_close(docs);
    HXCHECK_EQ_INT(hxq_begin(db), HXQ_OK);
    hxq_close(db);
}
#endif

/* ---- with HXQ_OPEN_SYNC_WRITES -------------------------------------------------- */

HXTEST(sync_writes_sync_at_the_commit)
{
    spy f;
    hxq_storage st = spy_storage(&f);
    hxq_db *db = NULL;
    uint8_t img[1024];
    size_t n;
    long syncs;
    HXREQUIRE_EQ_INT(open_on(&st, HXQ_OPEN_SYNC_WRITES, &db), HXQ_OK);
    syncs = f.syncs;
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(put_s(db, "a", "1"), HXQ_OK);
    HXCHECK_EQ_INT(put_s(db, "b", "2"), HXQ_OK);
    HXCHECK_EQ_INT(del_s(db, "a"), HXQ_OK);
    HXCHECK_EQ_INT(f.syncs, syncs); /* no sync, no marker */
    HXCHECK_EQ_INT(hxq_commit(db), HXQ_OK);
    HXCHECK_EQ_INT(f.syncs, syncs + 1);
    n = spy_image(&f, img, sizeof img);
    HXCHECK_EQ_INT(hxq__sync_check_m(img + n - HXQ_SYNC4_SIZE, 4, n - HXQ_SYNC4_SIZE, NULL),
                   HXQ_OK);
    HXCHECK_EQ_UINT(img[n - HXQ_SYNC4_SIZE - HXQ_COMMIT_SIZE], HXQ_OP_COMMIT);

    /* A rollback syncs nothing; a single write still syncs. */
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(put_s(db, "c", "3"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_rollback(db), HXQ_OK);
    HXCHECK_EQ_INT(f.syncs, syncs + 1);
    HXCHECK_EQ_UINT(spy_size(&f), n);
    HXCHECK_EQ_INT(put_s(db, "d", "4"), HXQ_OK);
    HXCHECK_EQ_INT(f.syncs, syncs + 2);

    /* The commit's marker fails: the commit is taken back, the
     * transaction stays open. */
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(put_s(db, "e", "5"), HXQ_OK);
    f.fail_append = f.appends + 1; /* the COMMIT goes in, its marker not */
    n = spy_size(&f);
    HXCHECK_EQ_INT(hxq_commit(db), HXQ_E_IO);
    HXCHECK_EQ_UINT(spy_size(&f), n);
    HXCHECK_EQ_INT(hxq_commit(db), HXQ_OK);
    HXCHECK(is(get_s(db, "e"), "5"));

    /* A failed sync at the commit fails the handle. */
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(put_s(db, "f", "6"), HXQ_OK);
    f.fail_sync = f.syncs;
    HXCHECK_EQ_INT(hxq_commit(db), HXQ_E_IO);
    HXCHECK_EQ_INT(hxq_begin(db), HXQ_E_IO);
    hxq_close(db);
    HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
    HXCHECK_EQ_STR(dump(db), "b=2;d=4;e=5;f=6;"); /* it did reach the storage */
    hxq_close(db);
    spy_free(&f);
}

/* ---- recovery ---------------------------------------------------------------- */

/* A log with a committed transaction, then a second one, unfinished or
 * committed (*commit_end: where its COMMIT ends, *t2: where it starts). */
static size_t two_transactions(uint8_t *img, size_t cap, uint64_t *t2,
                               uint64_t *commit_end)
{
    spy f;
    hxq_storage st = spy_storage(&f);
    hxq_db *db = NULL;
    size_t n;
    HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "x", "single"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "a", "1"), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "b", "1"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    *t2 = spy_size(&f);
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "a", "2"), HXQ_OK);
    HXREQUIRE_EQ_INT(del_s(db, "x"), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "c", "2"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
    *commit_end = spy_size(&f);
    n = spy_image(&f, img, cap);
    hxq_close(db);
    spy_free(&f);
    return n;
}

HXTEST(a_transaction_cut_anywhere_is_all_or_nothing)
{
    uint8_t img[1024];
    uint64_t t2, end;
    size_t n = two_transactions(img, sizeof img, &t2, &end), cut;
    HXREQUIRE_EQ_UINT(n, end);
    for (cut = (size_t)t2; cut <= n; cut++) {
        int ro;
        for (ro = 0; ro < 2; ro++) {
            spy f;
            hxq_storage st;
            hxq_db *db = NULL;
            spy_load(&f, &st, img, cut);
            HXREQUIRE_EQ_INT(open_on(&st, ro ? HXQ_OPEN_READONLY : 0, &db), HXQ_OK);
            if (cut == n) {
                HXCHECK_EQ_STR(dump(db), "a=2;b=1;c=2;");
                HXCHECK_EQ_UINT(stats_of(db).recovered_bytes, 0);
            } else {
                HXCHECK_EQ_STR(dump(db), "a=1;b=1;x=single;");
                HXCHECK_EQ_UINT(stats_of(db).recovered_bytes, cut - t2);
                HXCHECK_EQ_UINT(stats_of(db).log_bytes, t2);
                if (!ro) { /* writable: cut off, and writable again */
                    HXCHECK_EQ_UINT(spy_size(&f), t2);
                    HXCHECK_EQ_INT(hxq_begin(db), HXQ_OK);
                    HXCHECK_EQ_INT(put_s(db, "d", "3"), HXQ_OK);
                    HXCHECK_EQ_INT(hxq_commit(db), HXQ_OK);
                } else {
                    HXCHECK_EQ_UINT(spy_size(&f), cut);
                }
            }
            hxq_close(db);
            if (!ro && cut < n) {
                HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
                HXCHECK_EQ_STR(dump(db), "a=1;b=1;d=3;x=single;");
                hxq_close(db);
            }
            spy_free(&f);
        }
    }
}

/* Open a log; HXQ_OK with *out the dump, or the open's status. */
static hxq_status open_image(const uint8_t *img, size_t n, const char **out,
                             uint64_t *recovered)
{
    spy f;
    hxq_storage st;
    hxq_db *db = NULL;
    hxq_status s;
    spy_load(&f, &st, img, n);
    s = open_on(&st, HXQ_OPEN_READONLY, &db);
    if (s == HXQ_OK) {
        *out = dump(db);
        *recovered = stats_of(db).recovered_bytes;
        hxq_close(db);
    }
    spy_free(&f);
    return s;
}

HXTEST(damage_in_and_around_transactions)
{
    uint8_t img[1024], bad[1024];
    uint64_t t2, end, rec;
    size_t n = two_transactions(img, sizeof img, &t2, &end), at;
    const char *got = NULL;
    uint8_t mark[HXQ_SYNC4_SIZE];

    /* Any byte of the second transaction damaged: it is dropped (no marker
     * follows). */
    for (at = (size_t)t2; at < n; at++) {
        memcpy(bad, img, n);
        bad[at] ^= 0x40;
        HXCHECK_EQ_INT(open_image(bad, n, &got, &rec), HXQ_OK);
        HXCHECK_EQ_STR(got, "a=1;b=1;x=single;");
        HXCHECK_EQ_UINT(rec, n - t2);
    }

    /* With a marker after it, the damage is to synced data. */
    memcpy(bad, img, n);
    hxq__sync_encode_m(mark, 4, n, 0);
    memcpy(bad + n, mark, sizeof mark);
    HXCHECK_EQ_INT(open_image(bad, n + sizeof mark, &got, &rec), HXQ_OK);
    HXCHECK_EQ_STR(got, "a=2;b=1;c=2;");
    bad[t2 + 25] ^= 0x40;
    HXCHECK_EQ_INT(open_image(bad, n + sizeof mark, &got, &rec), HXQ_E_CORRUPT);
    memcpy(bad, img, n);
    bad[n - 1] ^= 0x01; /* the COMMIT's offset */
    HXCHECK_EQ_INT(open_image(bad, n + sizeof mark, &got, &rec), HXQ_E_CORRUPT);

    /* A marker inside a transaction, before its COMMIT: hxql never writes
     * one; with it, the transaction is unfinished and the marker says it
     * was synced: corrupt. */
    {
        size_t m = (size_t)t2 + 22; /* after its first record, "a"="2" */
        memcpy(bad, img, m);
        hxq__sync_encode_m(mark, 4, m, 0);
        memcpy(bad + m, mark, sizeof mark);
        memcpy(bad + m + sizeof mark, img + m, n - m);
        HXCHECK_EQ_INT(open_image(bad, n + sizeof mark, &got, &rec), HXQ_E_CORRUPT);
    }

    /* A COMMIT with no transaction: damage. Unsynced (dropped) here. */
    {
        uint8_t c[HXQ_COMMIT_SIZE];
        memcpy(bad, img, n);
        hxq__commit_encode(c, 9, n);
        memcpy(bad + n, c, sizeof c);
        HXCHECK_EQ_INT(open_image(bad, n + sizeof c, &got, &rec), HXQ_OK);
        HXCHECK_EQ_STR(got, "a=2;b=1;c=2;");
        HXCHECK_EQ_UINT(rec, sizeof c);
    }
}

/* A read that fails while a writable open scans transactions is an I/O
 * error: never damage, so nothing is cut off. */
HXTEST(read_errors_at_open_cut_nothing)
{
    uint8_t img[1024];
    uint64_t t2, end;
    size_t n = two_transactions(img, sizeof img, &t2, &end);
    long k;
    int ios = 0;
    for (k = 0;; k++) {
        spy f;
        hxq_storage st;
        hxq_db *db = NULL;
        hxq_status s;
        spy_load(&f, &st, img, n);
        f.fail_read = k;
        s = open_on(&st, 0, &db);
        f.paused = 1; /* the checks below read without failing */
        if (s == HXQ_OK) {
            HXCHECK_EQ_STR(dump(db), "a=2;b=1;c=2;");
            hxq_close(db);
        } else {
            HXCHECK_EQ_INT(s, HXQ_E_IO);
            HXCHECK_EQ_UINT(spy_size(&f), n); /* untouched */
            ios++;
        }
        spy_free(&f);
        if (s == HXQ_OK && f.reads <= k)
            break; /* the failing read never came */
        HXREQUIRE(k < 10000);
    }
    HXCHECK(ios > 10);
}

/* Build a 3.0 log by hand: records appended to img at *n. */
static void add_rec(uint8_t *img, size_t *n, uint8_t op, uint64_t txn,
                    const char *k, const char *v)
{
    uint32_t kl = (uint32_t)strlen(k), vl = v ? (uint32_t)strlen(v) : 0;
    HXREQUIRE_EQ_INT(hxq__record_encode_txn(img + *n, op, txn, k, kl, v, vl), HXQ_OK);
    memcpy(img + *n + 20, k, kl);
    if (vl)
        memcpy(img + *n + 20 + kl, v, vl);
    *n += 20 + kl + vl;
}

HXTEST(a_transaction_must_be_one_run_of_records)
{
    uint8_t img[1024];
    size_t n, first;
    const char *got = NULL;
    uint64_t rec;

    /* Interleaved transactions, a single write inside one, a COMMIT for
     * the wrong transaction or the wrong first record: each leaves the
     * transaction unfinished, dropped from its first record on. */
    static const struct
    {
        uint64_t t1, t2; /* the two records' ids */
        uint64_t ct;     /* the COMMIT's id */
        int first_off;   /* the COMMIT's first record, from the first */
    } cases[] = {
        { 5, 5, 5, 0 },  /* good */
        { 5, 6, 5, 0 },  /* another transaction's record inside */
        { 5, 0, 5, 0 },  /* a single write inside */
        { 5, 5, 6, 0 },  /* another's COMMIT */
        { 5, 5, 5, 22 }, /* the wrong first record */
        { 5, 5, 5, -1 }, /* ditto */
    };
    size_t i;
    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        hxq__header_encode(img, 3);
        n = HXQ_HEADER_SIZE;
        add_rec(img, &n, HXQ_OP_PUT, 0, "s", "0");
        first = n;
        add_rec(img, &n, HXQ_OP_PUT, cases[i].t1, "a", "1");
        add_rec(img, &n, HXQ_OP_PUT, cases[i].t2, "b", "1");
        hxq__commit_encode(img + n, cases[i].ct,
                           (uint64_t)((long)first + cases[i].first_off));
        n += HXQ_COMMIT_SIZE;
        HXCHECK_EQ_INT(open_image(img, n, &got, &rec), HXQ_OK);
        if (i == 0) {
            HXCHECK_EQ_STR(got, "a=1;b=1;s=0;");
        } else {
            HXCHECK_EQ_STR(got, "s=0;");
            HXCHECK_EQ_UINT(rec, n - first);
        }
    }

    /* A DELETE in a transaction, and a transaction right after another. */
    hxq__header_encode(img, 3);
    n = HXQ_HEADER_SIZE;
    add_rec(img, &n, HXQ_OP_PUT, 1, "a", "1");
    add_rec(img, &n, HXQ_OP_PUT, 1, "b", "1");
    hxq__commit_encode(img + n, 1, HXQ_HEADER_SIZE);
    n += HXQ_COMMIT_SIZE;
    first = n;
    add_rec(img, &n, HXQ_OP_DELETE, 7, "a", NULL);
    hxq__commit_encode(img + n, 7, first);
    n += HXQ_COMMIT_SIZE;
    HXCHECK_EQ_INT(open_image(img, n, &got, &rec), HXQ_OK);
    HXCHECK_EQ_STR(got, "b=1;");
    HXCHECK_EQ_UINT(rec, 0);

    /* In a 2.0 file the id is ignored (an older hxql never wrote one). */
    hxq__header_encode(img, 2);
    n = HXQ_HEADER_SIZE;
    add_rec(img, &n, HXQ_OP_PUT, 4, "a", "1");
    HXCHECK_EQ_INT(open_image(img, n, &got, &rec), HXQ_OK);
    HXCHECK_EQ_STR(got, "a=1;");
}

HXTEST(a_too_large_record_in_a_transaction)
{
    uint8_t img[1024];
    size_t n;
    spy f;
    hxq_storage st;
    hxq_db *db = NULL;
    hxq_options o;
    hxq__header_encode(img, 3);
    n = HXQ_HEADER_SIZE;
    add_rec(img, &n, HXQ_OP_PUT, 1, "a", "a value of some length");
    hxq__commit_encode(img + n, 1, HXQ_HEADER_SIZE);
    n += HXQ_COMMIT_SIZE;
    spy_load(&f, &st, img, n);
    hxq_options_init(&o);
    o.storage = &st;
    o.max_value_len = 4;
    HXCHECK_EQ_INT(hxq_open(NULL, &o, &db), HXQ_E_TOO_LARGE);
    o.max_value_len = 0;
    HXCHECK_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXCHECK(is(get_s(db, "a"), "a value of some length"));
    hxq_close(db);
    spy_free(&f);
}

/* ---- compaction ------------------------------------------------------------------ */

HXTEST(compaction_keeps_committed_data_with_id_0)
{
    spy f, g;
    hxq_storage st = spy_storage(&f), dst = spy_storage(&g);
    hxq_db *db = NULL;
    uint8_t img[1 << 14];
    char want[1 << 12];
    size_t n;
    int ops[6], ids, i;
    char big[3000];

    HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
    memset(big, 'v', sizeof big - 1); /* a value longer than one read chunk */
    big[sizeof big - 1] = 0;
    for (i = 0; i < 6; i++) {
        char k[16], v[16];
        HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
        sprintf(k, "k%d", i);
        sprintf(v, "v%d", i);
        HXREQUIRE_EQ_INT(put_s(db, k, v), HXQ_OK);
        HXREQUIRE_EQ_INT(put_s(db, "shared", v), HXQ_OK);
        if (i == 3)
            HXREQUIRE_EQ_INT(put_s(db, "big", big), HXQ_OK);
        if (i % 2)
            HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
        else
            HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
        HXREQUIRE_EQ_INT(put_s(db, "single", v), HXQ_OK);
    }
    strcpy(want, dump(db));
    HXCHECK_EQ_INT(hxq_compact_to(db, &dst), HXQ_OK);
    HXCHECK_EQ_STR(dump(db), want);
    HXCHECK(is(get_s(db, "big"), big));
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);

    n = spy_image(&g, img, sizeof img);
    HXCHECK_EQ_UINT(img[8], 4);
    census(img, n, ops, &ids);
    HXCHECK_EQ_INT(ops[HXQ_OP_COMMIT], 0);
    HXCHECK_EQ_INT(ids, 0);
    HXCHECK_EQ_INT(ops[HXQ_OP_PUT], 6); /* k1 k3 k5 shared big single */

    HXREQUIRE_EQ_INT(open_on(&dst, 0, &db), HXQ_OK);
    HXCHECK_EQ_STR(dump(db), want);
    HXCHECK(is(get_s(db, "big"), big));
    /* Transactions go on after a compaction. */
    HXCHECK_EQ_INT(hxq_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(put_s(db, "k9", "v9"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_commit(db), HXQ_OK);
    hxq_close(db);
    HXREQUIRE_EQ_INT(open_on(&dst, 0, &db), HXQ_OK);
    HXCHECK(is(get_s(db, "k9"), "v9"));
    hxq_close(db);
    spy_free(&f);
    spy_free(&g);
}

HXTEST(compaction_checks_a_transaction_records_crc)
{
    spy f, g;
    hxq_storage st, dst = spy_storage(&g);
    hxq_db *db = NULL;
    uint8_t img[256];
    size_t n;
    hxq__header_encode(img, 3);
    n = HXQ_HEADER_SIZE;
    add_rec(img, &n, HXQ_OP_PUT, 1, "a", "value");
    hxq__commit_encode(img + n, 1, HXQ_HEADER_SIZE);
    n += HXQ_COMMIT_SIZE;
    spy_load(&f, &st, img, n);
    HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
    /* Rot the value after the open read it. */
    {
        uint8_t b = 'X';
        HXREQUIRE_EQ_INT(f.inner.truncate(f.inner.ctx, 0), 0);
        img[HXQ_HEADER_SIZE + 21] = b;
        HXREQUIRE_EQ_INT(f.inner.append(f.inner.ctx, img, n, &(uint64_t){ 0 }), 0);
    }
    HXCHECK_EQ_INT(hxq_compact_to(db, &dst), HXQ_E_CORRUPT);
    HXCHECK_EQ_UINT(spy_size(&g), 0);
    hxq_close(db);
    spy_free(&f);
    spy_free(&g);
}

/* ---- failures ------------------------------------------------------------------- */

/* Is the handle failed? hxq_exists checks that first, and reads nothing
 * for a key with no entry and no collision. */
static int is_failed(hxq_db *db)
{
    return hxq_exists(db, "?", 1) == HXQ_E_IO;
}

static const char *dump_paused(spy *f, hxq_db *db)
{
    const char *d;
    f->paused = 1;
    d = dump(db);
    f->paused = 0;
    return d;
}

enum { F_APPEND, F_READ, F_TRUNCATE, F_APPEND_AND_TRUNCATE };

/*
 * A transaction (an overwrite, a new key, a delete, the new key again),
 * then a commit or a rollback, with call number `fail` of one kind of
 * storage call failing (F_APPEND_AND_TRUNCATE: an append, and the
 * truncate that would undo it). After every call the handle agrees with
 * what was acknowledged: a failed write is absent and the transaction goes
 * on; a failed commit leaves it open, and a second commit works; a failed
 * rollback fails the handle. The next open sees the committed state, or
 * else the one before. Returns whether the failure was reached.
 */
static int failing_transaction(int kind, long fail, int commit)
{
    static const char *const before = "a=1;b=1;";
    spy f;
    hxq_storage st = spy_storage(&f);
    hxq_db *db = NULL;
    char want[64];
    const char *final = before;
    int a2 = 0, c = 0, b_gone = 0, hit;
    hxq_status s;

    HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "a", "1"), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "b", "1"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    if (kind == F_APPEND || kind == F_APPEND_AND_TRUNCATE)
        f.fail_append = f.appends + fail;
    if (kind == F_READ)
        f.fail_read = f.reads + fail;
    if (kind == F_TRUNCATE)
        f.fail_truncate = f.truncates + fail;
    if (kind == F_APPEND_AND_TRUNCATE)
        f.fail_truncate = f.truncates;

    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
#define STEP(call, on_ok)                                              \
    do {                                                               \
        s = (call);                                                    \
        if (s == HXQ_OK) {                                             \
            on_ok;                                                     \
        } else {                                                       \
            HXCHECK(s == HXQ_E_IO || s == HXQ_NOT_FOUND);              \
        }                                                              \
        if (is_failed(db))                                             \
            goto failed;                                               \
        sprintf(want, "a=%s;%s%s", a2 ? "2" : "1", b_gone ? "" : "b=1;", \
                c == 2 ? "c=4;" : c == 1 ? "c=3;" : "");               \
        HXCHECK_EQ_STR(dump_paused(&f, db), want);                     \
    } while (0)
    STEP(put_s(db, "a", "2"), a2 = 1);
    STEP(put_s(db, "c", "3"), c = 1);
    STEP(del_s(db, "b"), b_gone = 1);
    STEP(put_s(db, "c", "4"), c = 2);
#undef STEP

    if (commit) {
        s = hxq_commit(db);
        if (s != HXQ_OK) {
            HXCHECK_EQ_INT(s, HXQ_E_IO);
            if (is_failed(db))
                goto failed;
            HXCHECK_EQ_STR(dump_paused(&f, db), want); /* still open */
            HXCHECK_EQ_INT(hxq_begin(db), HXQ_E_BUSY);
            s = hxq_commit(db);
            HXCHECK_EQ_INT(s, HXQ_OK);
        }
        final = want;
    } else {
        s = hxq_rollback(db);
        if (s != HXQ_OK) {
            HXCHECK_EQ_INT(s, HXQ_E_IO);
            HXCHECK(is_failed(db));
            goto failed;
        }
    }
    HXCHECK_EQ_STR(dump_paused(&f, db), final);
    HXCHECK_EQ_INT(hxq_commit(db), HXQ_E_INVALID); /* over either way */

failed:
    hit = (kind == F_READ ? f.reads > f.fail_read
           : kind == F_TRUNCATE ? f.truncates > f.fail_truncate
                                : f.appends > f.fail_append);
    f.paused = 1;
    hxq_close(db);
    HXREQUIRE_EQ_INT(open_on(&st, 0, &db), HXQ_OK);
    HXCHECK_EQ_STR(dump(db), final);
    hxq_close(db);
    spy_free(&f);
    return hit;
}

HXTEST(storage_failures_at_every_call)
{
    int kind, commit;
    for (kind = F_APPEND; kind <= F_APPEND_AND_TRUNCATE; kind++)
        for (commit = 0; commit < 2; commit++) {
            long fail;
            for (fail = 0; failing_transaction(kind, fail, commit); fail++)
                HXREQUIRE(fail < 1000);
            hxtests_note("kind %d, %s: %ld calls", kind,
                         commit ? "commit" : "rollback", fail);
        }
}

/* ---- allocation failures ------------------------------------------------------- */

/* Transactions with every allocation failing in turn: once (the store
 * stays usable) and from there on (cleanup needs no memory). A write that
 * fails leaves the transaction as it was; a rollback never fails; nothing
 * leaks. Returns whether the run made a failing call. */
static int nomem_run(long fail, int once)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, fail);
    hxq_options o;
    hxq_db *db = NULL;
    int present[64] = { 0 }, committed[64] = { 0 }, i, round;
    hxq_status s;

    c.fail_once = once;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.alloc = &a;
    if (hxq_open(NULL, &o, &db) != HXQ_OK) {
        HXCHECK_EQ_UINT(c.live, 0);
        return 1;
    }
    for (round = 0; round < 6; round++) {
        if (hxq_begin(db) != HXQ_OK)
            break;
        for (i = 0; i < 40; i++) { /* more than the first undo buffer holds */
            char k[16];
            int j = (i * 13 + round * 7) % 64;
            sprintf(k, "k%d", j);
            if (i % 4 == 3 && present[j]) {
                s = hxq_delete(db, k, (uint32_t)strlen(k));
                HXCHECK(s == HXQ_OK || s == HXQ_E_NOMEM);
                if (s == HXQ_OK)
                    present[j] = 0;
            } else {
                s = hxq_put(db, k, (uint32_t)strlen(k), "v", 1);
                HXCHECK(s == HXQ_OK || s == HXQ_E_NOMEM);
                if (s == HXQ_OK)
                    present[j] = 1;
            }
        }
        c.paused = 1;
        for (i = 0; i < 64; i++) {
            char k[16];
            sprintf(k, "k%d", i);
            HXCHECK_EQ_INT(hxq_exists(db, k, (uint32_t)strlen(k)),
                           present[i] ? HXQ_OK : HXQ_NOT_FOUND);
        }
        c.paused = 0;
        if (round % 2) {
            HXCHECK_EQ_INT(hxq_commit(db), HXQ_OK); /* RAM appends: no NOMEM here */
            memcpy(committed, present, sizeof present);
        } else {
            HXCHECK_EQ_INT(hxq_rollback(db), HXQ_OK);
            memcpy(present, committed, sizeof present);
        }
        c.paused = 1;
        for (i = 0; i < 64; i++) {
            char k[16];
            sprintf(k, "k%d", i);
            HXCHECK_EQ_INT(hxq_exists(db, k, (uint32_t)strlen(k)),
                           committed[i] ? HXQ_OK : HXQ_NOT_FOUND);
        }
        c.paused = 0;
    }
    /* An open transaction at close is rolled back without memory. */
    if (hxq_begin(db) == HXQ_OK)
        hxq_put(db, "late", 4, "v", 1);
    hxq_close(db);
    HXCHECK_EQ_UINT(c.live, 0);
    HXCHECK_EQ_UINT(c.bytes, 0);
    return c.failures > 0;
}

HXTEST(allocation_failures, .timeout_ms = 60000)
{
    int once;
    for (once = 0; once < 2; once++) {
        long fail;
        for (fail = 0; nomem_run(fail, once); fail++)
            HXREQUIRE(fail < 100000);
        hxtests_note("%s: %ld allocation points", once ? "once" : "from there on",
                     fail);
    }
}

/* ---- a random run against a model --------------------------------------------- */

#define MK 300
#define MV 40

typedef struct
{
    int present;
    uint32_t len;
    uint8_t v[MV];
} slot;

static uint32_t rng_state;
static uint32_t rnd(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

static uint32_t model_key(int i, char *k)
{
    if (i % 5 == 0) { /* long keys: more than one comparison chunk */
        memset(k, 'K', 300);
        return (uint32_t)(300 + sprintf(k + 300, "%d", i));
    }
    return (uint32_t)sprintf(k, "key/%d", i);
}

static void check_model(hxq_db *db, const slot *m)
{
    char k[400];
    uint8_t buf[MV];
    uint64_t live = 0;
    int i;
    for (i = 0; i < MK; i++) {
        uint32_t kl = model_key(i, k), n = 0;
        hxq_status s = hxq_get(db, k, kl, buf, sizeof buf, &n);
        if (m[i].present) {
            live++;
            HXCHECK_EQ_INT(s, HXQ_OK);
            HXCHECK_EQ_UINT(n, m[i].len);
            HXCHECK(memcmp(buf, m[i].v, n) == 0);
        } else {
            HXCHECK_EQ_INT(s, HXQ_NOT_FOUND);
        }
    }
    HXCHECK_EQ_UINT(hxq_count(db), live);
}

HXTEST(random_against_model, .timeout_ms = 120000)
{
    static slot m[MK], saved[MK];
    spy f[2]; /* compaction moves the log from one to the other */
    hxq_storage st[2];
    int cur = 0;
    hxq_db *db = NULL;
    hxq_stats at_begin;
    char k[400];
    int step, j, in_txn = 0, commits = 0, rollbacks = 0;

    memset(m, 0, sizeof m);
    memset(&at_begin, 0, sizeof at_begin);
    rng_state = 0xC0FFEE11u;
    st[0] = spy_storage(&f[0]);
    HXREQUIRE_EQ_INT(open_on(&st[0], 0, &db), HXQ_OK);
    for (step = 0; step < 30000; step++) {
        uint32_t r = rnd() % 100;
        int i = (int)(rnd() % MK);
        uint32_t kl = model_key(i, k);
        if (r < 3 && !in_txn) {
            HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
            memcpy(saved, m, sizeof m);
            at_begin = stats_of(db);
            in_txn = 1;
        } else if (r < 5 && in_txn) {
            HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
            in_txn = 0;
            commits++;
        } else if (r < 7 && in_txn) {
            hxq_stats now;
            HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
            memcpy(m, saved, sizeof m);
            now = stats_of(db);
            HXCHECK_EQ_UINT(now.keys, at_begin.keys);
            HXCHECK_EQ_UINT(now.log_bytes, at_begin.log_bytes);
            HXCHECK_EQ_UINT(now.live_bytes, at_begin.live_bytes);
            check_model(db, m);
            in_txn = 0;
            rollbacks++;
        } else if (r < 8 && !in_txn) { /* reopen: the scan must agree */
            check_model(db, m);
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            HXREQUIRE_EQ_INT(open_on(&st[cur], 0, &db), HXQ_OK);
            check_model(db, m);
        } else if (r < 9 && !in_txn) {
            st[1 - cur] = spy_storage(&f[1 - cur]);
            HXREQUIRE_EQ_INT(hxq_compact_to(db, &st[1 - cur]), HXQ_OK);
            spy_free(&f[cur]); /* the handle let it go */
            cur = 1 - cur;
            check_model(db, m);
        } else if (r < 65) {
            uint32_t len = rnd() % (MV + 1);
            for (j = 0; j < (int)len; j++)
                m[i].v[j] = (uint8_t)rnd();
            m[i].len = len;
            m[i].present = 1;
            HXREQUIRE_EQ_INT(hxq_put(db, k, kl, m[i].v, len), HXQ_OK);
        } else {
            HXREQUIRE_EQ_INT(hxq_delete(db, k, kl),
                             m[i].present ? HXQ_OK : HXQ_NOT_FOUND);
            m[i].present = 0;
        }
    }
    if (in_txn) { /* close rolls it back */
        memcpy(m, saved, sizeof m);
    }
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(open_on(&st[cur], 0, &db), HXQ_OK);
    check_model(db, m);
    hxq_close(db);
    spy_free(&f[cur]);
    hxtests_note("%d commits, %d rollbacks", commits, rollbacks);
    HXCHECK(commits > 100 && rollbacks > 100);
}

HXTESTS_MAIN()
