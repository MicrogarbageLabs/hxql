/*
 * kv: the store - open, put, get, delete, exists, close, and the rebuild on
 * reopen. Allocation and storage failures are injected at every step; a
 * random run is checked against a model, with reopens along the way.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "test_alloc.h"

#include <stdio.h>
#include <string.h>

/* ---- helpers ----------------------------------------------------------------- */

static char path_buf[1024];

static const char *test_path(const char *name)
{
    snprintf(path_buf, sizeof path_buf, "%s/%s", hxtests_dir(), name);
    remove(path_buf);
    return path_buf;
}

static hxq_db *open_ram(void)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    HXCHECK_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    return db;
}

static hxq_status open_file(const char *path, uint32_t flags, hxq_db **db)
{
    hxq_options o;
    hxq_options_init(&o);
    o.flags = flags;
    return hxq_open(path, &o, db);
}

static hxq_status put_s(hxq_db *db, const char *k, const char *v)
{
    return hxq_put(db, k, (uint32_t)strlen(k), v, (uint32_t)strlen(v));
}

/* The value of k as a string in a static buffer, or NULL if absent. */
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

/* Read a whole file / write bytes into one, for corruption tests. */
static size_t slurp(const char *path, uint8_t *buf, size_t cap)
{
    FILE *f = fopen(path, "rb");
    size_t n;
    HXREQUIRE(f != NULL);
    n = fread(buf, 1, cap, f);
    fclose(f);
    return n;
}

static void spit(const char *path, const uint8_t *buf, size_t n)
{
    FILE *f = fopen(path, "wb");
    HXREQUIRE(f != NULL);
    HXREQUIRE_EQ_UINT(fwrite(buf, 1, n, f), n);
    fclose(f);
}

/* ---- a storage that fails on command, over a RAM storage --------------------- */

typedef struct
{
    hxq_storage inner;
    long appends, reads, truncates; /* calls so far */
    long fail_append, fail_read, fail_truncate; /* fail the call with this index; -1 never */
    int closed;
} faulty;

static int f_read(void *ctx, uint64_t at, void *buf, size_t n)
{
    faulty *f = (faulty *)ctx;
    if (f->reads++ == f->fail_read)
        return -1;
    return f->inner.read(f->inner.ctx, at, buf, n);
}

static int f_append(void *ctx, const void *buf, size_t n, uint64_t *off)
{
    faulty *f = (faulty *)ctx;
    if (f->appends++ == f->fail_append)
        return -1;
    return f->inner.append(f->inner.ctx, buf, n, off);
}

static int f_size(void *ctx, uint64_t *size)
{
    faulty *f = (faulty *)ctx;
    return f->inner.size(f->inner.ctx, size);
}

static int f_sync(void *ctx)
{
    faulty *f = (faulty *)ctx;
    return f->inner.sync(f->inner.ctx);
}

static int f_truncate(void *ctx, uint64_t size)
{
    faulty *f = (faulty *)ctx;
    if (f->truncates++ == f->fail_truncate)
        return -1;
    return f->inner.truncate(f->inner.ctx, size);
}

static void f_close(void *ctx)
{
    faulty *f = (faulty *)ctx;
    f->closed = 1; /* the inner RAM storage stays for the test to inspect */
}

static hxq_storage faulty_storage(faulty *f)
{
    hxq_storage st;
    memset(f, 0, sizeof *f);
    f->fail_append = f->fail_read = f->fail_truncate = -1;
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &f->inner), HXQ_OK);
    st.read = f_read;
    st.append = f_append;
    st.size = f_size;
    st.sync = f_sync;
    st.truncate = f_truncate;
    st.close = f_close;
    st.ctx = f;
    return st;
}

static hxq_db *open_faulty(faulty *f, hxq_storage *st)
{
    (void)f;
    hxq_options o;
    hxq_db *db = NULL;
    hxq_options_init(&o);
    o.storage = st;
    HXCHECK_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    return db;
}

static uint64_t inner_size(faulty *f)
{
    uint64_t n = 0;
    f->inner.size(f->inner.ctx, &n);
    return n;
}

/* ---- basics ------------------------------------------------------------------ */

HXTEST(put_get_delete)
{
    hxq_db *db = open_ram();
    HXREQUIRE(db != NULL);
    HXCHECK_EQ_UINT(hxq_count(db), 0);
    HXCHECK(get_s(db, "a") == NULL);

    HXCHECK_EQ_INT(put_s(db, "a", "apple"), HXQ_OK);
    HXCHECK_EQ_INT(put_s(db, "b", "banana"), HXQ_OK);
    HXCHECK_EQ_STR(get_s(db, "a"), "apple");
    HXCHECK_EQ_STR(get_s(db, "b"), "banana");
    HXCHECK_EQ_INT(hxq_exists(db, "a", 1), HXQ_OK);
    HXCHECK_EQ_INT(hxq_exists(db, "c", 1), HXQ_NOT_FOUND);
    HXCHECK_EQ_UINT(hxq_count(db), 2);

    HXCHECK_EQ_INT(put_s(db, "a", "avocado"), HXQ_OK); /* overwrite */
    HXCHECK_EQ_STR(get_s(db, "a"), "avocado");
    HXCHECK_EQ_UINT(hxq_count(db), 2);

    HXCHECK_EQ_INT(hxq_delete(db, "a", 1), HXQ_OK);
    HXCHECK(get_s(db, "a") == NULL);
    HXCHECK_EQ_INT(hxq_delete(db, "a", 1), HXQ_NOT_FOUND);
    HXCHECK_EQ_UINT(hxq_count(db), 1);

    HXCHECK_EQ_INT(put_s(db, "a", "again"), HXQ_OK); /* back after a delete */
    HXCHECK_EQ_STR(get_s(db, "a"), "again");
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

HXTEST(empty_values_and_binary_keys)
{
    hxq_db *db = open_ram();
    static const uint8_t k1[3] = { 0, 1, 0 }, k2[3] = { 0, 1, 1 };
    uint32_t n = 99;
    void *v = (void *)1;
    HXREQUIRE(db != NULL);
    HXCHECK_EQ_INT(hxq_put(db, k1, 3, NULL, 0), HXQ_OK);
    HXCHECK_EQ_INT(hxq_put(db, k2, 3, "x", 1), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(db, k1, 3, NULL, 0, &n), HXQ_OK);
    HXCHECK_EQ_UINT(n, 0);
    HXCHECK_EQ_INT(hxq_get_alloc(db, k1, 3, &v, &n), HXQ_OK);
    HXCHECK(v == NULL);
    HXCHECK_EQ_UINT(n, 0);
    HXCHECK_EQ_INT(hxq_get(db, k1, 2, NULL, 0, &n), HXQ_NOT_FOUND); /* a prefix */
    hxq_close(db);
}

HXTEST(get_buffer_sizes)
{
    hxq_db *db = open_ram();
    char buf[8];
    uint32_t n = 0;
    void *v = NULL;
    HXREQUIRE(db != NULL);
    HXREQUIRE_EQ_INT(put_s(db, "k", "123456"), HXQ_OK);

    HXCHECK_EQ_INT(hxq_get(db, "k", 1, NULL, 0, &n), HXQ_E_TOO_LARGE); /* ask the size */
    HXCHECK_EQ_UINT(n, 6);
    memset(buf, '#', sizeof buf);
    HXCHECK_EQ_INT(hxq_get(db, "k", 1, buf, 5, &n), HXQ_E_TOO_LARGE);
    HXCHECK_EQ_INT(buf[0], '#'); /* untouched */
    HXCHECK_EQ_INT(hxq_get(db, "k", 1, buf, 6, NULL), HXQ_OK);
    HXCHECK_EQ_MEM(buf, "123456", 6);
    HXCHECK_EQ_INT(buf[6], '#');

    HXCHECK_EQ_INT(hxq_get_alloc(db, "k", 1, &v, &n), HXQ_OK);
    HXREQUIRE(v != NULL);
    HXCHECK_EQ_MEM(v, "123456", 6);
    hxq_free(db, v);
    hxq_free(db, NULL);
    hxq_close(db);
}

HXTEST(arguments_and_limits)
{
    hxq_options o;
    hxq_db *db = NULL;
    static uint8_t big[2000];
    uint32_t n;
    void *v;

    HXCHECK_EQ_INT(hxq_open(NULL, NULL, &db), HXQ_E_INVALID); /* no path */
    HXCHECK_EQ_INT(hxq_open("x", NULL, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_close(NULL), HXQ_OK);

    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.max_key_len = 8;
    o.max_value_len = 1000;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);

    HXCHECK_EQ_INT(hxq_put(db, "k", 0, "v", 1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_put(db, NULL, 1, "v", 1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_put(db, "k", 1, NULL, 1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_put(NULL, "k", 1, "v", 1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_put(db, "123456789", 9, "v", 1), HXQ_E_TOO_LARGE);
    HXCHECK_EQ_INT(hxq_put(db, "12345678", 8, big, 1000), HXQ_OK);
    HXCHECK_EQ_INT(hxq_put(db, "12345678", 8, big, 1001), HXQ_E_TOO_LARGE);
    HXCHECK_EQ_INT(hxq_get(db, "123456789", 9, NULL, 0, &n), HXQ_E_TOO_LARGE);
    HXCHECK_EQ_INT(hxq_delete(db, "", 0), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_exists(db, NULL, 1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_get_alloc(db, "k", 1, NULL, &n), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_get_alloc(db, "k", 1, &v, &n), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_sync(NULL), HXQ_E_INVALID);
    HXCHECK_EQ_UINT(hxq_count(NULL), 0);
    HXCHECK_EQ_UINT(hxq_count(db), 1);
    hxq_close(db);
}

HXTEST(allocator_frees_everything)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, -1);
    hxq_options o;
    hxq_db *db = NULL;
    char key[16];
    void *v;
    uint32_t n;
    int i;

    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.alloc = &a;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    for (i = 0; i < 500; i++) { /* through several index growths */
        snprintf(key, sizeof key, "key%d", i);
        HXREQUIRE_EQ_INT(put_s(db, key, key), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_get_alloc(db, "key7", 4, &v, &n), HXQ_OK);
    HXCHECK_EQ_MEM(v, "key7", 4);
    hxq_free(db, v);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_INT(c.live, 0);
    HXCHECK_EQ_UINT(c.bytes, 0);
}

/* ---- files, reopen, rebuild ---------------------------------------------------- */

HXTEST(reopen_rebuilds)
{
    const char *p = test_path("reopen.db");
    char key[16], val[32];
    hxq_db *db = NULL;
    int i;

    HXCHECK_EQ_INT(open_file(p, 0, &db), HXQ_NOT_FOUND);
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_CREATE, &db), HXQ_OK);
    for (i = 0; i < 300; i++) {
        snprintf(key, sizeof key, "k%d", i);
        snprintf(val, sizeof val, "v%d", i);
        HXREQUIRE_EQ_INT(put_s(db, key, val), HXQ_OK);
    }
    for (i = 0; i < 300; i += 3) { /* overwrite a third, delete a third */
        snprintf(key, sizeof key, "k%d", i);
        HXREQUIRE_EQ_INT(put_s(db, key, "new"), HXQ_OK);
        snprintf(key, sizeof key, "k%d", i + 1);
        HXREQUIRE_EQ_INT(hxq_delete(db, key, (uint32_t)strlen(key)), HXQ_OK);
    }
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);

    HXREQUIRE_EQ_INT(open_file(p, 0, &db), HXQ_OK);
    HXCHECK_EQ_UINT(hxq_count(db), 200);
    for (i = 0; i < 300; i++) {
        snprintf(key, sizeof key, "k%d", i);
        snprintf(val, sizeof val, "v%d", i);
        if (i % 3 == 0)
            HXCHECK_EQ_STR(get_s(db, key), "new");
        else if (i % 3 == 1)
            HXCHECK(get_s(db, key) == NULL);
        else
            HXCHECK_EQ_STR(get_s(db, key), val);
    }
    HXCHECK_EQ_INT(put_s(db, "after", "reopen"), HXQ_OK);
    hxq_close(db);

    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_READONLY, &db), HXQ_OK);
    HXCHECK_EQ_STR(get_s(db, "after"), "reopen");
    HXCHECK_EQ_INT(put_s(db, "x", "y"), HXQ_E_READONLY);
    HXCHECK_EQ_INT(hxq_delete(db, "after", 5), HXQ_E_READONLY);
    HXCHECK_EQ_INT(hxq_sync(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

HXTEST(empty_and_foreign_files)
{
    const char *p = test_path("empty.db");
    uint8_t junk[64];
    hxq_db *db = NULL;

    spit(p, junk, 0);
    HXCHECK_EQ_INT(open_file(p, HXQ_OPEN_READONLY, &db), HXQ_E_CORRUPT);
    HXREQUIRE_EQ_INT(open_file(p, 0, &db), HXQ_OK); /* an empty file is a new db */
    hxq_close(db);
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_READONLY, &db), HXQ_OK);
    HXCHECK_EQ_UINT(hxq_count(db), 0);
    hxq_close(db);

    memset(junk, 'z', sizeof junk);
    spit(p, junk, sizeof junk);
    HXCHECK_EQ_INT(open_file(p, 0, &db), HXQ_E_CORRUPT);
    spit(p, junk, 10); /* shorter than a header */
    HXCHECK_EQ_INT(open_file(p, 0, &db), HXQ_E_CORRUPT);
    HXCHECK(db == NULL);
}

/* A file with three records, for the corruption tests. */
static size_t three_records(const char *p, uint8_t *img, size_t cap)
{
    hxq_db *db = NULL;
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_CREATE, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "alpha", "one"), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "beta", "two"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_delete(db, "alpha", 5), HXQ_OK);
    hxq_close(db);
    return slurp(p, img, cap);
}

HXTEST(corruption_is_refused)
{
    const char *p = test_path("corrupt.db");
    uint8_t img[256], bad[256];
    size_t n = three_records(p, img, sizeof img), i;
    hxq_db *db = NULL;

    /* records: 32 + (20+5+3) + (20+4+3) + (20+5) */
    HXREQUIRE_EQ_UINT(n, 32 + 28 + 27 + 25);

    for (i = 0; i < n; i++) { /* any changed byte */
        memcpy(bad, img, n);
        bad[i] ^= 0x40;
        spit(p, bad, n);
        HXCHECK_EQ_INT(open_file(p, 0, &db), HXQ_E_CORRUPT);
        HXCHECK(db == NULL);
    }
    for (i = 33; i < n; i++) { /* a torn tail: every shorter length */
        if (i == 32 + 28 || i == 32 + 28 + 27)
            continue; /* ends on a record boundary: a valid, shorter log */
        spit(p, img, i);
        HXCHECK_EQ_INT(open_file(p, 0, &db), HXQ_E_CORRUPT);
        HXCHECK(db == NULL);
    }
    spit(p, img, n); /* the original still opens, so the file was never changed */
    HXREQUIRE_EQ_INT(open_file(p, 0, &db), HXQ_OK);
    HXCHECK_EQ_STR(get_s(db, "beta"), "two");
    hxq_close(db);
}

HXTEST(newer_format_and_smaller_limits)
{
    const char *p = test_path("format.db");
    uint8_t img[256];
    size_t n = three_records(p, img, sizeof img);
    hxq_options o;
    hxq_db *db = NULL;

    hxq_options_init(&o);
    o.max_key_len = 4; /* "alpha" is 5 */
    HXCHECK_EQ_INT(hxq_open(p, &o, &db), HXQ_E_TOO_LARGE);
    o.max_key_len = 5;
    o.max_value_len = 2; /* "one" is 3 */
    HXCHECK_EQ_INT(hxq_open(p, &o, &db), HXQ_E_TOO_LARGE);

    img[8] = 2; /* major 2 ... */
    {
        /* ... with a valid header CRC (CRC32C of bytes 0..27, computed bitwise) */
        uint32_t c = 0xFFFFFFFFu;
        int i, b;
        for (i = 0; i < 28; i++) {
            c ^= img[i];
            for (b = 0; b < 8; b++)
                c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : c >> 1;
        }
        c = ~c;
        img[28] = (uint8_t)c;
        img[29] = (uint8_t)(c >> 8);
        img[30] = (uint8_t)(c >> 16);
        img[31] = (uint8_t)(c >> 24);
    }
    spit(p, img, n);
    HXCHECK_EQ_INT(open_file(p, 0, &db), HXQ_E_FORMAT);
}

HXTEST(custom_storage_is_taken_over)
{
    faulty f;
    hxq_storage st = faulty_storage(&f);
    hxq_options o;
    hxq_db *db = open_faulty(&f, &st);
    HXREQUIRE(db != NULL);
    HXCHECK_EQ_INT(put_s(db, "k", "v"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_INT(f.closed, 1);
    HXCHECK_EQ_UINT(inner_size(&f), 32 + 20 + 2);

    /* a failed open leaves the storage to the caller */
    f.closed = 0;
    hxq_options_init(&o);
    o.storage = &st;
    o.max_key_len = 0;
    f.fail_read = f.reads; /* the header read */
    db = NULL;
    HXCHECK_EQ_INT(hxq_open(NULL, &o, &db), HXQ_E_IO);
    HXCHECK_EQ_INT(f.closed, 0);
    st.read = NULL;
    HXCHECK_EQ_INT(hxq_open(NULL, &o, &db), HXQ_E_INVALID);
    f.inner.close(f.inner.ctx);
}

/* ---- failures: every write is all or nothing -------------------------------- */

HXTEST(append_failures_roll_back)
{
    long k;
    for (k = 0; k < 3; k++) { /* header, key, value appends */
        faulty f;
        hxq_storage st = faulty_storage(&f);
        hxq_db *db = open_faulty(&f, &st);
        uint64_t before;
        HXREQUIRE(db != NULL);
        HXREQUIRE_EQ_INT(put_s(db, "keep", "me"), HXQ_OK);
        before = inner_size(&f);

        f.fail_append = f.appends + k;
        HXCHECK_EQ_INT(put_s(db, "keep", "changed"), HXQ_E_IO);
        HXCHECK_EQ_UINT(inner_size(&f), before);
        HXCHECK_EQ_STR(get_s(db, "keep"), "me");
        f.fail_append = f.appends + k;
        HXCHECK_EQ_INT(put_s(db, "new", "value"), HXQ_E_IO);
        HXCHECK_EQ_INT(hxq_exists(db, "new", 3), HXQ_NOT_FOUND);
        if (k < 2) {
            f.fail_append = f.appends + k;
            HXCHECK_EQ_INT(hxq_delete(db, "keep", 4), HXQ_E_IO);
            HXCHECK_EQ_STR(get_s(db, "keep"), "me");
        }
        HXCHECK_EQ_UINT(inner_size(&f), before);

        HXCHECK_EQ_INT(put_s(db, "new", "value"), HXQ_OK); /* and it carries on */
        HXCHECK_EQ_STR(get_s(db, "new"), "value");
        hxq_close(db);
        f.inner.close(f.inner.ctx);
    }
}

HXTEST(failed_rollback_fails_the_handle)
{
    faulty f;
    hxq_storage st = faulty_storage(&f);
    hxq_db *db = open_faulty(&f, &st);
    uint32_t n;
    HXREQUIRE(db != NULL);
    HXREQUIRE_EQ_INT(put_s(db, "a", "1"), HXQ_OK);
    f.fail_append = f.appends + 1; /* the key, after the header went in */
    f.fail_truncate = f.truncates;
    HXCHECK_EQ_INT(put_s(db, "b", "2"), HXQ_E_IO);
    HXCHECK_EQ_INT(put_s(db, "c", "3"), HXQ_E_IO);
    HXCHECK_EQ_INT(hxq_get(db, "a", 1, NULL, 0, &n), HXQ_E_IO);
    HXCHECK_EQ_INT(hxq_exists(db, "a", 1), HXQ_E_IO);
    HXCHECK_EQ_INT(hxq_sync(db), HXQ_E_IO);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    f.inner.close(f.inner.ctx);
}

HXTEST(read_failures)
{
    faulty f;
    hxq_storage st = faulty_storage(&f);
    hxq_db *db = open_faulty(&f, &st);
    uint32_t n;
    char buf[8];
    long k;
    HXREQUIRE(db != NULL);
    HXREQUIRE_EQ_INT(put_s(db, "a", "1"), HXQ_OK);
    for (k = 0; k < 4; k++) { /* the index's key check, header, key, value */
        f.fail_read = f.reads + k;
        HXCHECK_EQ_INT(hxq_get(db, "a", 1, buf, sizeof buf, &n), HXQ_E_IO);
    }
    HXCHECK_EQ_STR(get_s(db, "a"), "1");
    hxq_close(db);
    f.inner.close(f.inner.ctx);
}

/* Run a fixed script with allocation number `fail` failing. Every call must
 * succeed or return HXQ_E_NOMEM, a NOMEM write must change nothing, and
 * everything must be freed at close. */
static void script_with_failure(long fail, int *completed)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, fail);
    hxq_options o;
    hxq_db *db = NULL;
    char key[16];
    int i, have[200];
    hxq_status s;

    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.alloc = &a;
    s = hxq_open(NULL, &o, &db);
    if (s != HXQ_OK) {
        HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
        HXCHECK_EQ_INT(c.live, 0);
        return;
    }
    for (i = 0; i < 200; i++) {
        snprintf(key, sizeof key, "key-%d", i);
        s = put_s(db, key, key);
        have[i] = s == HXQ_OK;
        if (s != HXQ_OK)
            HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
        HXCHECK_EQ_INT(hxq_exists(db, key, (uint32_t)strlen(key)),
                       have[i] ? HXQ_OK : HXQ_NOT_FOUND);
    }
    for (i = 0; i < 200; i++) {
        snprintf(key, sizeof key, "key-%d", i);
        HXCHECK_EQ_INT(hxq_exists(db, key, (uint32_t)strlen(key)),
                       have[i] ? HXQ_OK : HXQ_NOT_FOUND);
    }
    *completed = c.calls <= c.fail_after; /* the failing call never came */
    hxq_close(db);
    HXCHECK_EQ_INT(c.live, 0);
    HXCHECK_EQ_UINT(c.bytes, 0);
}

HXTEST(allocation_failure_at_every_step)
{
    long fail;
    for (fail = 0; fail < 1000; fail++) {
        int completed = 0;
        script_with_failure(fail, &completed);
        if (completed)
            break; /* the script no longer reaches the failing allocation */
    }
    HXCHECK(fail < 1000);
    hxtests_note("%ld allocation points", fail);
}

/* ---- a random run against a model ---------------------------------------------- */

#define MK 97      /* keys */
#define MV 300     /* max value bytes */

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

/* Keys of very different lengths, some sharing long prefixes. */
static uint32_t model_key(int i, char *k)
{
    if (i % 3 == 0)
        return (uint32_t)sprintf(k, "%d", i);
    if (i % 3 == 1)
        return (uint32_t)sprintf(k, "prefix/prefix/prefix/prefix/%d", i);
    memset(k, 'K', 300);
    return (uint32_t)(300 + sprintf(k + 300, "%d", i));
}

static void check_model(hxq_db *db, const slot *m)
{
    char k[400];
    static uint8_t buf[MV];
    uint64_t live = 0;
    int i;
    for (i = 0; i < MK; i++) {
        uint32_t kl = model_key(i, k), n = 0;
        hxq_status s = hxq_get(db, k, kl, buf, sizeof buf, &n);
        if (m[i].present) {
            live++;
            HXCHECK_EQ_INT(s, HXQ_OK);
            HXCHECK_EQ_UINT(n, m[i].len);
            HXCHECK(memcmp(buf, m[i].v, m[i].len) == 0);
        } else {
            HXCHECK_EQ_INT(s, HXQ_NOT_FOUND);
        }
    }
    HXCHECK_EQ_UINT(hxq_count(db), live);
}

static void random_run(const char *path, uint32_t seed)
{
    static slot m[MK];
    char k[400];
    hxq_db *db = NULL;
    int step, j;

    memset(m, 0, sizeof m);
    rng_state = seed;
    HXREQUIRE_EQ_INT(open_file(path, HXQ_OPEN_CREATE, &db), HXQ_OK);
    for (step = 0; step < 20000; step++) {
        int i = (int)(rnd() % MK);
        uint32_t kl = model_key(i, k), r = rnd() % 10;
        if (r < 6) {
            uint32_t len = rnd() % (MV + 1);
            for (j = 0; j < (int)len; j++)
                m[i].v[j] = (uint8_t)rnd();
            m[i].len = len;
            m[i].present = 1;
            HXREQUIRE_EQ_INT(hxq_put(db, k, kl, m[i].v, len), HXQ_OK);
        } else if (r < 9) {
            HXREQUIRE_EQ_INT(hxq_delete(db, k, kl),
                             m[i].present ? HXQ_OK : HXQ_NOT_FOUND);
            m[i].present = 0;
        } else {
            HXCHECK_EQ_INT(hxq_exists(db, k, kl),
                           m[i].present ? HXQ_OK : HXQ_NOT_FOUND);
        }
        if (step % 2500 == 2499) { /* reopen: the rebuild must agree */
            check_model(db, m);
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            HXREQUIRE_EQ_INT(open_file(path, 0, &db), HXQ_OK);
            check_model(db, m);
        }
    }
    check_model(db, m);
    hxq_close(db);
}

HXTEST(random_against_model, .timeout_ms = 120000)
{
    random_run(test_path("random1.db"), 0x12345678u);
    random_run(test_path("random2.db"), 0x9E3779B9u);
}

HXTESTS_MAIN()
