/*
 * kv: the store - open, put, get, delete, exists, close, and the rebuild on
 * reopen. Allocation and storage failures are injected at every step; a
 * random run is checked against a model, with reopens along the way.
 * Iteration is checked here too, against the same model.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "hxq_internal.h" /* the format, to build old files */
#include "test_alloc.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#  include <direct.h> /* _mkdir, _rmdir */
#else
#  include <errno.h>
#  include <sys/stat.h> /* mkdir */
#  include <unistd.h>   /* rmdir */
#endif

/* ---- helpers ----------------------------------------------------------------- */

/* A new file's sync marker (format 4), and the checkpoint a compaction
 * ends with (keys entries). */
#define MARK HXQ_SYNC4_SIZE
#define CKPT(keys) (HXQ_RECORD_HEADER_SIZE + HXQ_CKPT_FIXED + HXQ_CKPT_ENTRY * (keys))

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

static uint64_t file_size(const char *p)
{
    static uint8_t img[1 << 16];
    return slurp(p, img, sizeof img);
}

/* ---- a storage that fails on command, over a RAM storage --------------------- */

typedef struct
{
    hxq_storage inner;
    long appends, reads, truncates, syncs; /* calls so far */
    long fail_append, fail_read, fail_truncate, fail_sync; /* fail the call with this index; -1 never */
    long flip_at; /* >= 0: reads see this byte inverted, as if it rotted */
    int closed;
} faulty;

static int f_read(void *ctx, uint64_t at, void *buf, size_t n)
{
    faulty *f = (faulty *)ctx;
    int r;
    if (f->reads++ == f->fail_read)
        return -1;
    r = f->inner.read(f->inner.ctx, at, buf, n);
    if (r == 0 && f->flip_at >= 0 && (uint64_t)f->flip_at >= at &&
        (uint64_t)f->flip_at - at < n)
        ((uint8_t *)buf)[f->flip_at - (long)at] ^= 0xFF;
    return r;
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
    if (f->syncs++ == f->fail_sync)
        return -1;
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
    f->fail_append = f->fail_read = f->fail_truncate = f->fail_sync = -1;
    f->flip_at = -1;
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
    static const uint8_t k1[3] = { 1, 0, 0 }, k2[3] = { 1, 0, 1 };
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

/* Keys that start with byte 00 are hxql's (the documents layer's): the
 * public writes refuse them; reads see them. */
HXTEST(keys_starting_with_00_are_reserved)
{
    hxq_db *db = open_ram();
    static const uint8_t k[3] = { 0, 'd', 'x' };
    HXREQUIRE(db != NULL);
    HXCHECK_EQ_INT(hxq_put(db, k, 3, "v", 1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_put(db, k, 1, "v", 1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_delete(db, k, 3), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__put_raw(db, k, 3, "v", 1), HXQ_OK); /* the layer's way */
    HXCHECK_EQ_INT(hxq_exists(db, k, 3), HXQ_OK);
    HXCHECK_EQ_INT(hxq_delete(db, k, 3), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__delete_raw(db, k, 3), HXQ_OK);
    HXCHECK_EQ_UINT(hxq_count(db), 0);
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

static hxq_db *open_ro(const char *p, uint64_t *recovered)
{
    hxq_db *db = NULL;
    hxq_stats st;
    if (open_file(p, HXQ_OPEN_READONLY, &db) != HXQ_OK)
        return NULL;
    HXCHECK_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    *recovered = st.recovered_bytes;
    return db;
}

/* records: 32 + (20+5+3) + (20+4+3) + (20+5) + the close's marker */
#define R1 (32 + 28)
#define R2 (R1 + 27)
#define R3 (R2 + 25)
#define RN (R3 + MARK)

HXTEST(damage_before_a_marker_is_refused)
{
    const char *p = test_path("corrupt.db");
    uint8_t img[256], bad[256];
    size_t n = three_records(p, img, sizeof img), i;
    hxq_db *db = NULL;
    uint64_t rec = 0;

    HXREQUIRE_EQ_UINT(n, RN);
    for (i = 0; i < R3; i++) { /* the header and the records: a marker follows */
        memcpy(bad, img, n);
        bad[i] ^= 0x40;
        spit(p, bad, n);
        HXCHECK_EQ_INT(open_file(p, 0, &db), HXQ_E_CORRUPT);
        HXCHECK(db == NULL);
        HXCHECK_EQ_UINT(file_size(p), n); /* untouched */
    }
    for (i = R3; i < n; i++) { /* the last marker itself: nothing synced after */
        memcpy(bad, img, n);
        bad[i] ^= 0x40;
        spit(p, bad, n);
        db = open_ro(p, &rec);
        HXREQUIRE(db != NULL);
        HXCHECK_EQ_UINT(rec, MARK);
        HXCHECK(get_s(db, "alpha") == NULL);
        HXCHECK_EQ_STR(get_s(db, "beta"), "two");
        hxq_close(db);
    }
}

/* A log cut anywhere (no marker after the cut): the whole records before
 * it are the database. Read-only skips the rest; writable cuts it off. */
HXTEST(a_cut_tail_is_recovered)
{
    const char *p = test_path("cut.db");
    uint8_t img[256];
    size_t n = three_records(p, img, sizeof img), cut;
    hxq_db *db = NULL;
    hxq_stats st;
    uint64_t rec = 0;

    HXREQUIRE_EQ_UINT(n, RN);
    for (cut = 33; cut < n; cut++) {
        size_t whole = cut >= R3 ? R3 : cut >= R2 ? R2 : cut >= R1 ? R1 : 32;
        spit(p, img, cut);
        db = open_ro(p, &rec);
        HXREQUIRE(db != NULL);
        HXCHECK_EQ_UINT(rec, cut - whole);
        HXCHECK_EQ_STR(get_s(db, "alpha"), cut >= R1 && cut < R3 ? "one" : NULL);
        HXCHECK_EQ_STR(get_s(db, "beta"), cut >= R2 ? "two" : NULL);
        hxq_close(db);
        HXCHECK_EQ_UINT(file_size(p), cut);

        HXREQUIRE_EQ_INT(open_file(p, 0, &db), HXQ_OK);
        HXCHECK_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
        HXCHECK_EQ_UINT(st.recovered_bytes, cut - whole);
        HXCHECK_EQ_UINT(st.log_bytes, whole);
        HXCHECK_EQ_UINT(file_size(p), whole); /* cut off */
        HXCHECK_EQ_INT(put_s(db, "gamma", "three"), HXQ_OK); /* lands at `whole` */
        HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
        HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_READONLY, &db), HXQ_OK);
        HXCHECK_EQ_STR(get_s(db, "gamma"), "three");
        HXCHECK_EQ_STR(get_s(db, "beta"), cut >= R2 ? "two" : NULL);
        HXCHECK_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
        HXCHECK_EQ_UINT(st.recovered_bytes, 0);
        hxq_close(db);
    }
}

/* Zeros or garbage after the last marker, as a power cut leaves them. */
HXTEST(zeros_and_garbage_after_the_last_marker)
{
    const char *p = test_path("garbage.db");
    uint8_t img[1024];
    size_t n = three_records(p, img, sizeof img), extra, i;
    hxq_db *db = NULL;
    uint64_t rec = 0;
    uint32_t x = 12345;

    for (extra = 1; extra < 300; extra += 7) {
        memset(img + n, 0, extra);
        spit(p, img, n + extra);
        db = open_ro(p, &rec);
        HXREQUIRE(db != NULL);
        HXCHECK_EQ_UINT(rec, extra);
        HXCHECK_EQ_STR(get_s(db, "beta"), "two");
        hxq_close(db);

        for (i = 0; i < extra; i++) {
            x = x * 1103515245u + 12345u;
            img[n + i] = (uint8_t)(x >> 16);
        }
        img[n] = HXQ_OP_PUT; /* looks like a record, but its CRC fails */
        spit(p, img, n + extra);
        db = open_ro(p, &rec);
        HXREQUIRE(db != NULL);
        HXCHECK_EQ_UINT(rec, extra);
        hxq_close(db);
    }

    /* A record over the handle's limits: damage if its CRC fails, too
     * large if it holds. */
    {
        uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
        hxq_options o;
        uint8_t big[64];
        memset(big, 'v', sizeof big);
        HXREQUIRE_EQ_INT(hxq__record_encode(hdr, HXQ_OP_PUT, "k", 1, big, sizeof big), HXQ_OK);
        memcpy(img + n, hdr, sizeof hdr);
        img[n + 20] = 'k';
        memcpy(img + n + 21, big, sizeof big);
        spit(p, img, n + 21 + sizeof big);
        hxq_options_init(&o);
        o.max_value_len = 16;
        HXCHECK_EQ_INT(hxq_open(p, &o, &db), HXQ_E_TOO_LARGE);
        img[n + 21] ^= 1;
        spit(p, img, n + 21 + sizeof big);
        HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK); /* the unsynced tail went */
        HXCHECK_EQ_UINT(file_size(p), n);
        hxq_close(db);
    }
}

/* A crash while a database was being created leaves part of its header,
 * or zeros: it held no data, so a writable open starts it again. */
HXTEST(an_unfinished_header_starts_again)
{
    const char *p = test_path("unfinished.db");
    uint8_t hdr[HXQ_HEADER_SIZE], img[HXQ_HEADER_SIZE];
    size_t len, i;
    hxq_db *db = NULL;
    hxq_stats st;

    hxq__header_encode(hdr, HXQ_FORMAT_MAJOR);
    for (len = 1; len <= HXQ_HEADER_SIZE; len++) {
        for (i = 0; i < 3; i++) {
            memcpy(img, hdr, len);
            if (i == 1)
                memset(img, 0, len); /* all zeros */
            if (i == 2)
                memset(img + len / 2, 0, len - len / 2); /* a prefix, then zeros */
            if (len == HXQ_HEADER_SIZE && i == 0)
                continue; /* that is a complete header */
            spit(p, img, len);
            HXCHECK_EQ_INT(open_file(p, HXQ_OPEN_READONLY, &db), HXQ_E_CORRUPT);
            HXREQUIRE_EQ_INT(open_file(p, 0, &db), HXQ_OK);
            HXCHECK_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
            HXCHECK_EQ_UINT(st.recovered_bytes, len);
            HXCHECK_EQ_UINT(st.keys, 0);
            HXCHECK_EQ_INT(put_s(db, "k", "v"), HXQ_OK);
            HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
            HXREQUIRE_EQ_INT(open_file(p, 0, &db), HXQ_OK);
            HXCHECK_EQ_STR(get_s(db, "k"), "v");
            hxq_close(db);
        }
    }
    /* Anything else in a short file is not ours: refused, untouched. */
    memcpy(img, hdr, 20);
    img[3] = 'X';
    spit(p, img, 20);
    HXCHECK_EQ_INT(open_file(p, 0, &db), HXQ_E_CORRUPT);
    HXCHECK_EQ_UINT(file_size(p), 20);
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

    img[8] = 13; /* major 13 (5: compressed values; 6: expiry; 7: saved indexes;
                     8: documents that expire; 9: compound indexes; 10:
                     multikey indexes; 11: encrypted; 12: indexes on
                     expressions) ... */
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
    HXCHECK_EQ_UINT(inner_size(&f), 32 + 20 + 2 + MARK); /* the record, then close's marker */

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

/* ---- iteration --------------------------------------------------------------- */

/* Every entry as "k=v;", in iteration order. */
static const char *iter_all(hxq_db *db)
{
    static char out[4096];
    hxq_iter *it = NULL;
    const void *k;
    uint32_t kl, vl;
    size_t n = 0;
    hxq_status s;

    out[0] = 0;
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
    while ((s = hxq_iter_next(it, &k, &kl, &vl)) == HXQ_OK) {
        uint32_t got = 0;
        HXREQUIRE(n + kl + vl + 2 < sizeof out);
        memcpy(out + n, k, kl);
        n += kl;
        out[n++] = '=';
        HXCHECK_EQ_INT(hxq_iter_value(it, out + n, vl, &got), HXQ_OK);
        HXCHECK_EQ_UINT(got, vl);
        n += vl;
        out[n++] = ';';
    }
    HXCHECK_EQ_INT(s, HXQ_NOT_FOUND);
    out[n] = 0;
    hxq_iter_close(it);
    return out;
}

HXTEST(iterate_live_keys)
{
    hxq_db *db = open_ram();
    HXREQUIRE(db != NULL);
    HXCHECK_EQ_STR(iter_all(db), "");

    put_s(db, "a", "1");
    put_s(db, "b", "2");
    put_s(db, "c", "3");
    put_s(db, "b", "two");
    put_s(db, "e", "");
    HXCHECK_EQ_INT(hxq_delete(db, "a", 1), HXQ_OK);
    put_s(db, "d", "4");
    HXCHECK_EQ_INT(hxq_delete(db, "d", 1), HXQ_OK);
    /* Today's order: when each key's current value was written. */
    HXCHECK_EQ_STR(iter_all(db), "c=3;b=two;e=;");
    hxq_close(db);
}

HXTEST(iterate_after_reopen_and_read_only)
{
    const char *p = test_path("iter.db");
    hxq_db *db = NULL;
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_CREATE, &db), HXQ_OK);
    put_s(db, "x", "1");
    put_s(db, "y", "2");
    put_s(db, "x", "3");
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_READONLY, &db), HXQ_OK);
    HXCHECK_EQ_STR(iter_all(db), "y=2;x=3;");
    hxq_close(db);
}

HXTEST(writes_and_close_are_busy_during_iteration)
{
    hxq_db *db = open_ram();
    hxq_iter *a = NULL, *b = NULL;
    const void *k;
    uint32_t kl;
    HXREQUIRE(db != NULL);
    put_s(db, "k", "v");

    HXREQUIRE_EQ_INT(hxq_iter_open(db, &a), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &b), HXQ_OK);
    HXCHECK_EQ_INT(put_s(db, "k", "w"), HXQ_E_BUSY);
    HXCHECK_EQ_INT(put_s(db, "new", "w"), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_delete(db, "k", 1), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_E_BUSY);
    /* Reads still work, and both iterators walk independently. */
    HXCHECK_EQ_STR(get_s(db, "k"), "v");
    HXCHECK_EQ_INT(hxq_exists(db, "k", 1), HXQ_OK);
    HXCHECK_EQ_INT(hxq_sync(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_iter_next(a, &k, &kl, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_iter_next(a, &k, &kl, NULL), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_iter_next(b, NULL, NULL, NULL), HXQ_OK);
    hxq_iter_close(a);
    HXCHECK_EQ_INT(put_s(db, "k", "w"), HXQ_E_BUSY); /* b is still open */
    hxq_iter_close(b);
    hxq_iter_close(NULL);

    HXCHECK_EQ_INT(put_s(db, "k", "w"), HXQ_OK);
    HXCHECK_EQ_STR(get_s(db, "k"), "w");
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

HXTEST(iterator_value_and_arguments)
{
    hxq_db *db = open_ram();
    hxq_iter *it = NULL;
    char buf[8];
    uint32_t n = 99, kl = 0;
    const void *k = NULL;
    HXREQUIRE(db != NULL);
    put_s(db, "key", "hello");

    HXCHECK_EQ_INT(hxq_iter_open(NULL, &it), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_iter_open(db, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_iter_next(NULL, &k, &kl, &n), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_iter_value(NULL, buf, sizeof buf, &n), HXQ_E_INVALID);

    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
    HXCHECK_EQ_INT(hxq_iter_value(it, buf, sizeof buf, &n), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_iter_next(it, &k, &kl, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(kl, 3);
    HXCHECK(memcmp(k, "key", 3) == 0);
    n = 0;
    HXCHECK_EQ_INT(hxq_iter_value(it, NULL, 0, &n), HXQ_E_TOO_LARGE);
    HXCHECK_EQ_UINT(n, 5);
    HXCHECK_EQ_INT(hxq_iter_value(it, buf, 4, &n), HXQ_E_TOO_LARGE);
    HXCHECK_EQ_INT(hxq_iter_value(it, buf, 5, NULL), HXQ_OK);
    HXCHECK(memcmp(buf, "hello", 5) == 0);
    HXCHECK_EQ_INT(hxq_iter_next(it, &k, &kl, &n), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_iter_next(it, &k, &kl, &n), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_iter_value(it, buf, sizeof buf, &n), HXQ_E_INVALID);
    hxq_iter_close(it);
    hxq_close(db);
}

HXTEST(iterator_allocation_failure)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, -1);
    hxq_options o;
    hxq_db *db = NULL;
    hxq_iter *it = NULL;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.alloc = &a;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    put_s(db, "k", "v");

    c.fail_after = c.calls; /* the very next allocation fails */
    HXCHECK_EQ_INT(hxq_iter_open(db, &it), HXQ_E_NOMEM);
    HXCHECK(it == NULL);
    c.fail_after = -1;
    HXCHECK_EQ_INT(put_s(db, "k", "w"), HXQ_OK); /* no iterator was counted */
    HXCHECK_EQ_STR(iter_all(db), "k=w;");
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_UINT(c.live, 0);
}

HXTEST(iterator_checks_crcs_and_reports_read_errors)
{
    hxq_db *db = NULL;
    hxq_iter *it = NULL;
    const void *k;
    faulty f;
    hxq_storage st;
    long r;

    /* A value byte rots after open: the rebuild passed, next must not. */
    st = faulty_storage(&f);
    db = open_faulty(&f, &st);
    HXREQUIRE(db != NULL);
    put_s(db, "a", "apple");
    put_s(db, "b", "banana");
    f.flip_at = (long)inner_size(&f) - 1; /* the last byte of "banana" */
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
    HXCHECK_EQ_INT(hxq_iter_next(it, &k, NULL, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_iter_next(it, &k, NULL, NULL), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq_iter_next(it, &k, NULL, NULL), HXQ_E_CORRUPT);
    hxq_iter_close(it);
    hxq_close(db);
    f.inner.close(f.inner.ctx);

    /* Each read the walk makes, failed in turn. */
    for (r = 0;; r++) {
        hxq_status s;
        int entries = 0;
        st = faulty_storage(&f);
        db = open_faulty(&f, &st);
        HXREQUIRE(db != NULL);
        put_s(db, "a", "1");
        put_s(db, "b", "2");
        HXCHECK_EQ_INT(hxq_delete(db, "a", 1), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
        f.fail_read = f.reads + r;
        while ((s = hxq_iter_next(it, NULL, NULL, NULL)) == HXQ_OK)
            entries++;
        hxq_iter_close(it);
        hxq_close(db);
        f.inner.close(f.inner.ctx);
        if (s == HXQ_NOT_FOUND) {
            HXCHECK_EQ_INT(entries, 1);
            break;
        }
        HXCHECK_EQ_INT(s, HXQ_E_IO);
        HXREQUIRE(r < 50);
    }
    HXCHECK(r > 3);
}

/* ---- durability: sync markers, sync-every-write, failed syncs ------------------ */

HXTEST(markers_follow_writes_before_a_sync)
{
    const char *p = test_path("markers.db");
    uint8_t img[64];
    hxq_db *db = NULL;

    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_CREATE, &db), HXQ_OK);
    HXREQUIRE_EQ_UINT(file_size(p), 32);
    HXCHECK_EQ_UINT(hxq_sync(db), HXQ_OK); /* nothing written: no marker */
    HXCHECK_EQ_UINT(file_size(p), 32);
    put_s(db, "k", "v"); /* 20 + 2 */
    HXCHECK_EQ_UINT(file_size(p), 54);
    HXCHECK_EQ_INT(hxq_sync(db), HXQ_OK);
    HXCHECK_EQ_UINT(file_size(p), 54 + MARK);
    HXCHECK_EQ_INT(hxq_sync(db), HXQ_OK); /* nothing new */
    HXCHECK_EQ_UINT(file_size(p), 54 + MARK);
    HXCHECK_EQ_INT(hxq_delete(db, "nope", 4), HXQ_NOT_FOUND); /* writes nothing */
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_UINT(file_size(p), 54 + MARK);

    /* The file is 4.0, and the marker is the one for its offset. */
    HXREQUIRE_EQ_UINT(slurp(p, img, sizeof img), 64);
    HXCHECK_EQ_UINT(img[8], 4);
    {
        static uint8_t all[256];
        HXREQUIRE_EQ_UINT(slurp(p, all, sizeof all), 54 + MARK);
        HXCHECK_EQ_INT(hxq__sync_check_m(all + 54, 4, 54, NULL), HXQ_OK);
    }

    /* Reopened clean: closing again adds nothing. */
    HXREQUIRE_EQ_INT(open_file(p, 0, &db), HXQ_OK);
    HXCHECK_EQ_STR(get_s(db, "k"), "v");
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_UINT(file_size(p), 54 + MARK);
}

/* A log whose last records came after its last marker (as if the process
 * died before syncing) still reads, and the next sync covers them. */
HXTEST(an_unsynced_tail_is_read_and_then_covered)
{
    faulty f, g;
    hxq_storage st = faulty_storage(&f), st2;
    hxq_options o;
    hxq_db *db = open_faulty(&f, &st);
    static uint8_t img[4096];
    uint64_t n;

    HXREQUIRE(db != NULL);
    put_s(db, "a", "1");
    HXCHECK_EQ_INT(hxq_sync(db), HXQ_OK);
    put_s(db, "b", "2");
    n = inner_size(&f); /* the "crash": everything appended, no marker */
    HXREQUIRE(n < sizeof img);
    HXREQUIRE_EQ_INT(f.inner.read(f.inner.ctx, 0, img, (size_t)n), 0);
    hxq_close(db);
    f.inner.close(f.inner.ctx);

    st2 = faulty_storage(&g);
    HXREQUIRE_EQ_INT(g.inner.append(g.inner.ctx, img, (size_t)n, NULL), 0);
    hxq_options_init(&o);
    o.storage = &st2;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXCHECK_EQ_STR(get_s(db, "a"), "1");
    HXCHECK_EQ_STR(get_s(db, "b"), "2");
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_UINT(inner_size(&g), n + MARK); /* close marked them */
    g.inner.close(g.inner.ctx);
}

HXTEST(sync_writes_syncs_every_write)
{
    faulty f;
    hxq_storage st = faulty_storage(&f);
    hxq_options o;
    hxq_db *db = NULL;
    uint64_t n;

    hxq_options_init(&o);
    o.storage = &st;
    o.flags = HXQ_OPEN_SYNC_WRITES;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXCHECK_EQ_INT(f.syncs, 1); /* the new header */
    n = inner_size(&f);
    put_s(db, "k", "v");
    HXCHECK_EQ_INT(f.syncs, 2);
    HXCHECK_EQ_UINT(inner_size(&f), n + 22 + MARK);
    HXCHECK_EQ_INT(hxq_delete(db, "k", 1), HXQ_OK);
    HXCHECK_EQ_INT(f.syncs, 3);
    HXCHECK_EQ_UINT(inner_size(&f), n + 22 + MARK + 21 + MARK);
    HXCHECK_EQ_INT(hxq_delete(db, "k", 1), HXQ_NOT_FOUND); /* no write, no sync */
    HXCHECK_EQ_INT(f.syncs, 3);
    HXCHECK_EQ_INT(hxq_sync(db), HXQ_OK); /* all marked: a sync, no marker */
    HXCHECK_EQ_INT(f.syncs, 4);
    HXCHECK_EQ_UINT(inner_size(&f), n + 22 + MARK + 21 + MARK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    f.inner.close(f.inner.ctx);

    /* Without the flag, writes wait for hxq_sync. */
    st = faulty_storage(&f);
    db = open_faulty(&f, &st);
    HXREQUIRE(db != NULL);
    put_s(db, "k", "v");
    put_s(db, "j", "w");
    HXCHECK_EQ_INT(f.syncs, 1);
    hxq_close(db);
    HXCHECK_EQ_INT(f.syncs, 2);
    f.inner.close(f.inner.ctx);
}

HXTEST(a_failed_sync_fails_the_handle)
{
    faulty f;
    hxq_storage st = faulty_storage(&f);
    hxq_options o;
    hxq_db *db = open_faulty(&f, &st);
    HXREQUIRE(db != NULL);
    put_s(db, "k", "v");
    f.fail_sync = f.syncs;
    HXCHECK_EQ_INT(hxq_sync(db), HXQ_E_IO);
    HXCHECK_EQ_INT(hxq_sync(db), HXQ_E_IO); /* no retry that could lie */
    HXCHECK_EQ_INT(hxq_exists(db, "k", 1), HXQ_E_IO);
    HXCHECK_EQ_INT(put_s(db, "j", "w"), HXQ_E_IO);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK); /* a failed handle is not synced */
    f.inner.close(f.inner.ctx);

    /* With sync-every-write, the write that failed to sync fails it too. */
    st = faulty_storage(&f);
    hxq_options_init(&o);
    o.storage = &st;
    o.flags = HXQ_OPEN_SYNC_WRITES;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    f.fail_sync = f.syncs;
    HXCHECK_EQ_INT(put_s(db, "k", "v"), HXQ_E_IO);
    HXCHECK_EQ_INT(hxq_exists(db, "k", 1), HXQ_E_IO);
    hxq_close(db);
    f.inner.close(f.inner.ctx);
}

HXTEST(a_failed_marker_takes_its_record_along)
{
    faulty f;
    hxq_storage st = faulty_storage(&f);
    hxq_options o;
    hxq_db *db = NULL;
    uint64_t n;

    hxq_options_init(&o);
    o.storage = &st;
    o.flags = HXQ_OPEN_SYNC_WRITES;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    put_s(db, "k", "v");
    n = inner_size(&f);
    f.fail_append = f.appends + 3; /* header, key, value, then the marker */
    HXCHECK_EQ_INT(put_s(db, "k", "new"), HXQ_E_IO);
    HXCHECK_EQ_UINT(inner_size(&f), n);
    HXCHECK_EQ_STR(get_s(db, "k"), "v");
    f.fail_append = f.appends + 2; /* a tombstone: header, key, marker */
    HXCHECK_EQ_INT(hxq_delete(db, "k", 1), HXQ_E_IO);
    HXCHECK_EQ_UINT(inner_size(&f), n);
    HXCHECK_EQ_STR(get_s(db, "k"), "v");
    HXCHECK_EQ_INT(put_s(db, "k", "w"), HXQ_OK); /* the handle is fine */
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    f.inner.close(f.inner.ctx);

    /* Without the flag, a marker that fails at hxq_sync changes nothing. */
    st = faulty_storage(&f);
    db = open_faulty(&f, &st);
    HXREQUIRE(db != NULL);
    put_s(db, "k", "v");
    n = inner_size(&f);
    f.fail_append = f.appends;
    HXCHECK_EQ_INT(hxq_sync(db), HXQ_E_IO);
    HXCHECK_EQ_UINT(inner_size(&f), n);
    HXCHECK_EQ_STR(get_s(db, "k"), "v");
    HXCHECK_EQ_INT(hxq_sync(db), HXQ_OK); /* the sync itself never failed */
    HXCHECK_EQ_UINT(inner_size(&f), n + MARK);
    hxq_close(db);
    f.inner.close(f.inner.ctx);
}

/* Format 1.x has no markers: a record cut short at the end, or zeros, is
 * a torn write and goes; other damage is refused. */
HXTEST(format_1_torn_tails)
{
    const char *p = test_path("v1torn.db");
    uint8_t img[256], rec[HXQ_RECORD_HEADER_SIZE];
    size_t n, cut;
    hxq_db *db = NULL;
    uint64_t r = 0;

    hxq__header_encode(img, 1);
    n = HXQ_HEADER_SIZE;
    HXREQUIRE_EQ_INT(hxq__record_encode(rec, HXQ_OP_PUT, "a", 1, "1", 1), HXQ_OK);
    memcpy(img + n, rec, sizeof rec);
    memcpy(img + n + 20, "a1", 2);
    n += 22;
    HXREQUIRE_EQ_INT(hxq__record_encode(rec, HXQ_OP_PUT, "b", 1, "22", 2), HXQ_OK);
    memcpy(img + n, rec, sizeof rec);
    memcpy(img + n + 20, "b22", 3);
    n += 23;

    for (cut = 32 + 22 + 1; cut < n; cut++) { /* the last record, cut short */
        spit(p, img, cut);
        db = open_ro(p, &r);
        HXREQUIRE(db != NULL);
        HXCHECK_EQ_UINT(r, cut - (32 + 22));
        HXCHECK_EQ_STR(get_s(db, "a"), "1");
        HXCHECK(get_s(db, "b") == NULL);
        hxq_close(db);
    }
    memset(img + n, 0, 40); /* zeros after it */
    spit(p, img, n + 40);
    db = open_ro(p, &r);
    HXREQUIRE(db != NULL);
    HXCHECK_EQ_UINT(r, 40);
    hxq_close(db);

    img[n - 1] ^= 1; /* the last record's value: it reaches the end, so torn */
    spit(p, img, n);
    db = open_ro(p, &r);
    HXREQUIRE(db != NULL);
    HXCHECK_EQ_UINT(r, 23);
    hxq_close(db);
    img[n - 1] ^= 1;

    img[32 + 21] ^= 1; /* the first record's value: something follows it */
    spit(p, img, n);
    HXCHECK_EQ_INT(open_file(p, 0, &db), HXQ_E_CORRUPT);
}

/* A Phase 1 file (format 1.0) still opens, and stays 1.0: no markers. */
HXTEST(format_1_files_are_read_and_written_as_1)
{
    const char *p = test_path("v1.db");
    uint8_t img[256], rec[HXQ_RECORD_HEADER_SIZE];
    size_t n = 0;
    hxq_db *db = NULL;

    hxq__header_encode(img, 1);
    n = HXQ_HEADER_SIZE;
    HXREQUIRE_EQ_INT(hxq__record_encode(rec, HXQ_OP_PUT, "old", 3, "one", 3), HXQ_OK);
    memcpy(img + n, rec, sizeof rec);
    memcpy(img + n + 20, "oldone", 6);
    n += 26;
    spit(p, img, n);

    HXREQUIRE_EQ_INT(open_file(p, 0, &db), HXQ_OK);
    HXCHECK_EQ_STR(get_s(db, "old"), "one");
    HXCHECK_EQ_INT(put_s(db, "new", "two"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_sync(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_UINT(file_size(p), n + 26); /* the put, no marker */

    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_READONLY, &db), HXQ_OK);
    HXCHECK_EQ_STR(get_s(db, "old"), "one");
    HXCHECK_EQ_STR(get_s(db, "new"), "two");
    hxq_close(db);
    HXREQUIRE_EQ_UINT(slurp(p, img, sizeof img), n + 26);
    HXCHECK_EQ_UINT(img[8], 1);
}

/* ---- compaction ------------------------------------------------------------------ */

static hxq_stats stats_of(hxq_db *db)
{
    hxq_stats st;
    HXCHECK_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    return st;
}

static int file_exists(const char *p)
{
    FILE *f = fopen(p, "rb");
    if (f)
        fclose(f);
    return f != NULL;
}

/* Overwrite and delete a lot, so most of the log is dead. */
static void churn(hxq_db *db)
{
    char k[16], v[64];
    int i, round;
    for (round = 0; round < 5; round++)
        for (i = 0; i < 40; i++) {
            snprintf(k, sizeof k, "key-%d", i);
            snprintf(v, sizeof v, "value %d of round %d", i, round);
            HXREQUIRE_EQ_INT(put_s(db, k, v), HXQ_OK);
        }
    for (i = 0; i < 40; i += 3) {
        snprintf(k, sizeof k, "key-%d", i);
        HXREQUIRE_EQ_INT(hxq_delete(db, k, (uint32_t)strlen(k)), HXQ_OK);
    }
}

static void check_churned(hxq_db *db)
{
    char k[16], v[64];
    int i;
    for (i = 0; i < 40; i++) {
        snprintf(k, sizeof k, "key-%d", i);
        snprintf(v, sizeof v, "value %d of round 4", i);
        if (i % 3 == 0)
            HXCHECK(get_s(db, k) == NULL);
        else
            HXCHECK_EQ_STR(get_s(db, k), v);
    }
}

HXTEST(compact_a_file)
{
    const char *p = test_path("compact.db");
    char tmp[1100];
    hxq_db *db = NULL;
    hxq_stats before, after;

    snprintf(tmp, sizeof tmp, "%s.compact", p);
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_CREATE, &db), HXQ_OK);
    churn(db);
    before = stats_of(db);
    HXCHECK(before.log_bytes > 3 * before.live_bytes);
    HXCHECK_EQ_UINT(before.keys, 26);
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_OK);
    after = stats_of(db);
    HXCHECK_EQ_UINT(after.live_bytes, before.live_bytes);
    HXCHECK_EQ_UINT(after.log_bytes, before.live_bytes + CKPT(26) + MARK);
    HXCHECK_EQ_UINT(file_size(p), after.log_bytes);
    HXCHECK(!file_exists(tmp));
    check_churned(db);

    /* The handle goes on on the new file. */
    HXCHECK_EQ_INT(put_s(db, "new", "after"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_OK); /* again: only "new" is added */
    HXCHECK_EQ_UINT(stats_of(db).log_bytes, stats_of(db).live_bytes + CKPT(27) + MARK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);

    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_READONLY, &db), HXQ_OK);
    check_churned(db);
    HXCHECK_EQ_STR(get_s(db, "new"), "after");
    HXCHECK_EQ_UINT(stats_of(db).recovered_bytes, 0);
    hxq_close(db);
}

HXTEST(compact_ram_and_empty)
{
    hxq_db *db = open_ram();
    HXREQUIRE(db != NULL);
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_OK); /* empty: a header, an empty
                                                checkpoint and a marker */
    HXCHECK_EQ_UINT(stats_of(db).log_bytes, 32 + CKPT(0) + MARK);
    churn(db);
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_OK);
    HXCHECK_EQ_UINT(stats_of(db).log_bytes, stats_of(db).live_bytes + CKPT(26) + MARK);
    check_churned(db);
    HXCHECK(strlen(iter_all(db)) > 0); /* iterable */
    hxq_close(db);
}

HXTEST(compact_rules)
{
    const char *p = test_path("compactrules.db");
    hxq_db *db = open_ram();
    hxq_iter *it = NULL;
    faulty f;
    hxq_storage st, ram;

    HXREQUIRE(db != NULL);
    HXCHECK_EQ_INT(hxq_compact(NULL), HXQ_E_INVALID);
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_E_BUSY);
    hxq_iter_close(it);
    HXCHECK_EQ_INT(hxq_compact_to(db, NULL), HXQ_E_INVALID);
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &ram), HXQ_OK);
    HXREQUIRE_EQ_INT(ram.append(ram.ctx, "x", 1, NULL), 0);
    HXCHECK_EQ_INT(hxq_compact_to(db, &ram), HXQ_E_INVALID); /* not empty */
    ram.close(ram.ctx);
    hxq_close(db);

    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_CREATE, &db), HXQ_OK);
    hxq_close(db);
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_READONLY, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_E_READONLY);
    hxq_close(db);

    st = faulty_storage(&f); /* a custom storage: only hxq_compact_to */
    db = open_faulty(&f, &st);
    HXREQUIRE(db != NULL);
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_E_INVALID);
    hxq_close(db);
    f.inner.close(f.inner.ctx);
}

HXTEST(compact_to_a_storage_of_yours)
{
    faulty f;
    hxq_storage st = faulty_storage(&f), dst;
    hxq_db *db = open_faulty(&f, &st);
    HXREQUIRE(db != NULL);
    churn(db);
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &dst), HXQ_OK);
    HXCHECK_EQ_INT(hxq_compact_to(db, &dst), HXQ_OK);
    HXCHECK_EQ_INT(f.closed, 1); /* the old storage went */
    check_churned(db);
    HXCHECK_EQ_INT(put_s(db, "k", "v"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK); /* closes dst; ASan: no leak */
    f.inner.close(f.inner.ctx);
}

/* Fail every append, read and sync a compaction makes, in turn: each
 * time the database is exactly as it was and keeps working. */
HXTEST(compact_failures_change_nothing)
{
    long i, failed = 0;
    int done[3] = { 0, 0, 0 };
    for (i = 0; !(done[0] && done[1] && done[2]); i++) {
        faulty src, dst;
        hxq_storage s1 = faulty_storage(&src), s2 = faulty_storage(&dst);
        hxq_db *db = open_faulty(&src, &s1);
        hxq_stats before;
        hxq_status r;
        int which = (int)(i % 3);
        long n = i / 3;
        HXREQUIRE(db != NULL);
        churn(db);
        before = stats_of(db);
        if (done[which]) { /* this kind has nothing left to fail */
            hxq_close(db);
            src.inner.close(src.inner.ctx);
            dst.inner.close(dst.inner.ctx);
            continue;
        }
        if (which == 0)
            dst.fail_append = n;
        else if (which == 1)
            src.fail_read = src.reads + n;
        else
            dst.fail_sync = n;
        r = hxq_compact_to(db, &s2);
        if (r == HXQ_OK) {
            HXCHECK_EQ_INT(src.closed, 1);
            check_churned(db);
            hxq_close(db);
            dst.inner.close(dst.inner.ctx); /* the wrapper leaves it to us */
            src.inner.close(src.inner.ctx);
            done[which] = 1; /* the failure point was never reached */
        } else {
            failed++;
            HXCHECK_EQ_INT(r, HXQ_E_IO);
            HXCHECK_EQ_INT(src.closed, 0);
            HXCHECK_EQ_UINT(stats_of(db).log_bytes, before.log_bytes);
            HXCHECK_EQ_UINT(inner_size(&dst), 0); /* given back empty */
            check_churned(db);
            HXCHECK_EQ_INT(put_s(db, "still", "works"), HXQ_OK);
            hxq_close(db);
            dst.inner.close(dst.inner.ctx);
            src.inner.close(src.inner.ctx);
        }
        HXREQUIRE(i < 100000);
    }
    HXCHECK(failed > 100);
    hxtests_note("%ld compaction steps failed in turn", failed);

    /* A live record that rotted since open: CORRUPT, nothing changed. */
    {
        faulty src;
        hxq_storage s1 = faulty_storage(&src), dst;
        hxq_db *db = open_faulty(&src, &s1);
        HXREQUIRE(db != NULL);
        put_s(db, "a", "apple");
        src.flip_at = (long)inner_size(&src) - 1;
        HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &dst), HXQ_OK);
        HXCHECK_EQ_INT(hxq_compact_to(db, &dst), HXQ_E_CORRUPT);
        dst.close(dst.ctx);
        src.flip_at = -1;
        HXCHECK_EQ_STR(get_s(db, "a"), "apple");
        hxq_close(db);
        src.inner.close(src.inner.ctx);
    }
}

HXTEST(compact_upgrades_format_1)
{
    const char *p = test_path("v1compact.db");
    uint8_t img[256], rec[HXQ_RECORD_HEADER_SIZE];
    size_t n;
    hxq_db *db = NULL;

    hxq__header_encode(img, 1);
    n = HXQ_HEADER_SIZE;
    HXREQUIRE_EQ_INT(hxq__record_encode(rec, HXQ_OP_PUT, "old", 3, "one", 3), HXQ_OK);
    memcpy(img + n, rec, sizeof rec);
    memcpy(img + n + 20, "oldone", 6);
    n += 26;
    spit(p, img, n);
    HXREQUIRE_EQ_INT(open_file(p, 0, &db), HXQ_OK);
    HXCHECK_EQ_UINT(stats_of(db).format_major, 1);
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_OK);
    HXCHECK_EQ_UINT(stats_of(db).format_major, 4);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE(slurp(p, img, sizeof img) > 8);
    HXCHECK_EQ_UINT(img[8], 4);
    HXREQUIRE_EQ_INT(open_file(p, 0, &db), HXQ_OK);
    HXCHECK_EQ_STR(get_s(db, "old"), "one");
    hxq_close(db);
}

/* The temp file cannot be made (here: a directory has its name): the
 * compaction fails and nothing changes. */
HXTEST(compact_without_a_temp_file)
{
    const char *p = test_path("notmp.db");
    char tmp[1100];
    hxq_db *db = NULL;
    uint64_t size;

    snprintf(tmp, sizeof tmp, "%s.compact", p);
#ifdef _WIN32
    HXREQUIRE(_mkdir(tmp) == 0 || file_exists(tmp));
#else
    HXREQUIRE(mkdir(tmp, 0777) == 0 || errno == EEXIST);
#endif
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_CREATE, &db), HXQ_OK);
    churn(db);
    size = stats_of(db).log_bytes;
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_E_IO);
    HXCHECK_EQ_UINT(stats_of(db).log_bytes, size);
    check_churned(db);
    HXCHECK_EQ_INT(put_s(db, "k", "v"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
#ifdef _WIN32
    _rmdir(tmp);
#else
    rmdir(tmp);
#endif
}

/* A crash mid-compaction leaves <path>.compact: a writable open deletes
 * it; a read-only one leaves it (another process may be compacting). */
HXTEST(a_leftover_compaction_file_is_removed)
{
    const char *p = test_path("leftover.db");
    char tmp[1100];
    hxq_db *db = NULL;

    snprintf(tmp, sizeof tmp, "%s.compact", p);
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_CREATE, &db), HXQ_OK);
    put_s(db, "k", "v");
    hxq_close(db);
    spit(tmp, (const uint8_t *)"half a compaction", 17);
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_READONLY, &db), HXQ_OK);
    hxq_close(db);
    HXCHECK(file_exists(tmp));
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_NOLOCK, &db), HXQ_OK);
    hxq_close(db);
    HXCHECK(file_exists(tmp)); /* no lock: no knowing it is a leftover */
    HXREQUIRE_EQ_INT(open_file(p, 0, &db), HXQ_OK);
    HXCHECK(!file_exists(tmp));
    HXCHECK_EQ_STR(get_s(db, "k"), "v");
    hxq_close(db);
}

/* ---- locking, through hxq_open ------------------------------------------------- */

HXTEST(a_second_writer_is_locked_out)
{
#if defined(__linux__) || defined(_WIN32)
    const char *p = test_path("locked.db");
    hxq_db *a = NULL, *b = (hxq_db *)&b;
    counting c;
    hxq_allocator al = counting_allocator(&c, -1);
    hxq_options o;

    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_CREATE, &a), HXQ_OK);
    put_s(a, "k", "v");
    hxq_options_init(&o);
    o.alloc = &al;
    HXCHECK_EQ_INT(hxq_open(p, &o, &b), HXQ_E_LOCKED);
    HXCHECK(b == NULL);
    o.flags = HXQ_OPEN_READONLY;
    HXCHECK_EQ_INT(hxq_open(p, &o, &b), HXQ_E_LOCKED);
    HXCHECK_EQ_INT(c.live, 0); /* a refused open keeps nothing */
    HXCHECK_EQ_STR(hxq_status_str(HXQ_E_LOCKED), "locked (open elsewhere)");
    HXCHECK_EQ_INT(hxq_close(a), HXQ_OK);

    /* Readers together, then a writer once they are gone. */
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_READONLY, &a), HXQ_OK);
    HXREQUIRE_EQ_INT(open_file(p, HXQ_OPEN_READONLY, &b), HXQ_OK);
    HXCHECK_EQ_STR(get_s(b, "k"), "v");
    hxq_close(a);
    HXCHECK_EQ_INT(open_file(p, 0, &a), HXQ_E_LOCKED);
    hxq_close(b);
    HXREQUIRE_EQ_INT(open_file(p, 0, &a), HXQ_OK);
    hxq_close(a);
#else
    hxtests_note("locks here are per process (tests/storage.c forks)");
#endif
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

/* model_key's i back from a key: its trailing digits. */
static int model_index(const uint8_t *k, uint32_t kl)
{
    int i = 0, mul = 1;
    while (kl && k[kl - 1] >= '0' && k[kl - 1] <= '9') {
        i += (k[kl - 1] - '0') * mul;
        mul *= 10;
        kl--;
    }
    return i;
}

/* Iterating gives every present key exactly once, with its value. */
static void check_iteration(hxq_db *db, const slot *m, uint64_t live)
{
    static uint8_t buf[MV];
    static char seen[MK];
    char k[400];
    hxq_iter *it = NULL;
    const void *key;
    uint32_t kl, vl, n;
    uint64_t got = 0;
    hxq_status s;

    memset(seen, 0, sizeof seen);
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
    while ((s = hxq_iter_next(it, &key, &kl, &vl)) == HXQ_OK) {
        int i = model_index((const uint8_t *)key, kl);
        HXREQUIRE(i >= 0 && i < MK);
        HXCHECK_EQ_UINT(model_key(i, k), kl);
        HXCHECK(memcmp(k, key, kl) == 0);
        HXCHECK(m[i].present);
        HXCHECK(!seen[i]);
        seen[i] = 1;
        HXCHECK_EQ_UINT(vl, m[i].len);
        HXCHECK_EQ_INT(hxq_iter_value(it, buf, sizeof buf, &n), HXQ_OK);
        HXCHECK_EQ_UINT(n, m[i].len);
        HXCHECK(memcmp(buf, m[i].v, n) == 0);
        got++;
    }
    HXCHECK_EQ_INT(s, HXQ_NOT_FOUND);
    HXCHECK_EQ_UINT(got, live);
    hxq_iter_close(it);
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
    check_iteration(db, m, live);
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
