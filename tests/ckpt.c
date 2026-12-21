/*
 * ckpt: checkpoints (format 4). The bytes a checkpoint is; an open from
 * the last one gives exactly what reading the whole log gives, and reads
 * only the checkpoint and what follows it; when they are written; damage
 * in and before one; failures while writing one; shared readers and
 * compactions with them.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "hxq_internal.h"
#include "test_alloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- a RAM storage that counts and fails -------------------------------------- */

typedef struct
{
    hxq_storage inner;
    uint64_t read_bytes;
    long appends, fail_append; /* fail_append: this append fails (-1 never) */
} ram;

static int r_read(void *ctx, uint64_t at, void *buf, size_t n)
{
    ram *r = (ram *)ctx;
    r->read_bytes += n;
    return r->inner.read(r->inner.ctx, at, buf, n);
}
static int r_append(void *ctx, const void *buf, size_t n, uint64_t *off)
{
    ram *r = (ram *)ctx;
    if (r->appends++ == r->fail_append)
        return -1;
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
    memset(r, 0, sizeof *r);
    r->fail_append = -1;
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

static uint64_t ram_size(ram *r)
{
    uint64_t n = 0;
    r->inner.size(r->inner.ctx, &n);
    return n;
}

static size_t ram_image(ram *r, uint8_t **img)
{
    uint64_t n = ram_size(r);
    *img = (uint8_t *)malloc((size_t)n + 1);
    HXREQUIRE(*img != NULL);
    HXREQUIRE_EQ_INT(r->inner.read(r->inner.ctx, 0, *img, (size_t)n), 0);
    return (size_t)n;
}

static void ram_free(ram *r)
{
    r->inner.close(r->inner.ctx);
}

static hxq_status open_st(hxq_storage *st, uint32_t flags, uint32_t ckpt_bytes,
                          hxq_db **db)
{
    hxq_options o;
    hxq_options_init(&o);
    o.storage = st;
    o.flags = flags;
    o.checkpoint_bytes = ckpt_bytes;
    return hxq_open(NULL, &o, db);
}

static hxq_status put_s(hxq_db *db, const char *k, const char *v)
{
    return hxq_put(db, k, (uint32_t)strlen(k), v, (uint32_t)strlen(v));
}

static hxq_stats stats_of(hxq_db *db)
{
    hxq_stats st;
    HXCHECK_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    return st;
}

/* Every key and value in iteration order (the log's), as one string,
 * with a running hash so it stays short. */
static const char *walk(hxq_db *db)
{
    static char out[128];
    hxq_iter *it = NULL;
    const void *k;
    uint32_t kl, vl;
    uint64_t h = 1469598103934665603ull, n = 0;
    hxq_status s;
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
    while ((s = hxq_iter_next(it, &k, &kl, &vl)) == HXQ_OK) {
        uint8_t v[256];
        HXREQUIRE(vl <= sizeof v);
        HXREQUIRE_EQ_INT(hxq_iter_value(it, v, sizeof v, &vl), HXQ_OK);
        h = (h ^ hxq__hash64(k, kl)) * 1099511628211ull;
        h = (h ^ hxq__hash64(v, vl)) * 1099511628211ull;
        n++;
    }
    HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
    hxq_iter_close(it);
    sprintf(out, "%llu:%016llx", (unsigned long long)n, (unsigned long long)h);
    return out;
}

/* ---- the bytes ------------------------------------------------------------------ */

HXTEST(a_checkpoints_bytes)
{
    /* docs/FORMAT.md's 4.0 example, written by the store. */
    static const uint8_t want[20 + 44 + 22] = {
        0x05, 0x00, 0x00, 0x00, 0x42, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x8B, 0x7B, 0xD4, 0x03, 'H', 'X', 'Q', 'L',
        'C', 'K', 'P', 'T', 0x3C, 0, 0, 0, 0, 0, 0, 0, 0x01, 0, 0, 0, 0, 0, 0, 0,
        0x1C, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0xEC, 0x10, 0x5B, 0x36, 0x19, 0x4A, 0xC9, 0x3D, 0x20, 0, 0, 0, 0, 0, 0, 0,
        0x03, 0x00, 0x05, 0x00, 0x00, 0x00,
    };
    ram r;
    hxq_storage st = ram_new(&r, NULL, 0);
    hxq_db *db = NULL;
    uint8_t *img;
    size_t n;
    uint64_t ck = 0;

    HXREQUIRE_EQ_INT(open_st(&st, 0, 0, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "key", "value"), HXQ_OK);
    HXCHECK_EQ_UINT(stats_of(db).checkpoint_at, 0);
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
    HXCHECK_EQ_UINT(stats_of(db).checkpoint_at, 60);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK); /* nothing new: no marker */
    n = ram_image(&r, &img);
    HXREQUIRE_EQ_UINT(n, 60 + sizeof want + HXQ_SYNC4_SIZE);
    HXCHECK_EQ_MEM(img + 60, want, sizeof want);
    HXCHECK_EQ_INT(hxq__sync_check_m(img + 146, 4, 146, &ck), HXQ_OK);
    HXCHECK_EQ_UINT(ck, 60);
    free(img);
    HXREQUIRE_EQ_INT(open_st(&st, 0, 0, &db), HXQ_OK);
    HXCHECK_EQ_UINT(stats_of(db).checkpoint_at, 60);
    hxq_close(db);
    ram_free(&r);
}

/* ---- an open from a checkpoint gives what a full scan gives -------------------- */

static uint32_t rng;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

/* Open the log both ways (and shared), and compare everything. */
static void both_ways(hxq_storage *st)
{
    hxq_db *fast = NULL, *full = NULL, *rd = NULL;
    hxq_stats a, b, c;
    char w[128];
    HXREQUIRE_EQ_INT(open_st(st, HXQ_OPEN_READONLY, 0, &fast), HXQ_OK);
    HXREQUIRE_EQ_INT(open_st(st, HXQ_OPEN_READONLY | HXQ_OPEN_CHECK_ALL, 0, &full),
                     HXQ_OK);
    HXREQUIRE_EQ_INT(open_st(st, HXQ_OPEN_SHARED, 0, &rd), HXQ_OK);
    a = stats_of(fast);
    b = stats_of(full);
    c = stats_of(rd);
    HXCHECK_EQ_UINT(a.keys, b.keys);
    HXCHECK_EQ_UINT(a.live_bytes, b.live_bytes);
    HXCHECK_EQ_UINT(a.log_bytes, b.log_bytes);
    HXCHECK_EQ_UINT(a.checkpoint_at, b.checkpoint_at);
    HXCHECK_EQ_UINT(c.keys, b.keys);
    HXCHECK_EQ_UINT(c.live_bytes, b.live_bytes);
    strcpy(w, walk(full));
    HXCHECK_EQ_STR(walk(fast), w);
    HXCHECK_EQ_STR(walk(rd), w);
    hxq_close(fast);
    hxq_close(full);
    hxq_close(rd);
}

HXTEST(random_logs_open_the_same_both_ways, .timeout_ms = 120000)
{
    static ram rr[2]; /* compaction moves the log from one to the other */
    hxq_storage st[2];
    uint32_t seed;
    int checks = 0, with = 0, compactions = 0;
    for (seed = 1; seed <= 12; seed++) {
        hxq_db *db = NULL;
        int step, in_txn = 0, cur = 0;
        uint32_t every = seed % 2 ? 1 : 2000;
        rng = seed * 2654435761u;
        st[0] = ram_new(&rr[0], NULL, 0);
        HXREQUIRE_EQ_INT(open_st(&st[0], 0, every, &db), HXQ_OK);
        for (step = 0; step < 3000; step++) {
            uint32_t k = rnd() % 100;
            char key[16], v[32];
            sprintf(key, "k%u", rnd() % (seed % 3 ? 300 : 40));
            sprintf(v, "%u", rnd());
            if (k < 50) {
                HXREQUIRE_EQ_INT(put_s(db, key, v), HXQ_OK);
            } else if (k < 70) {
                hxq_status s = hxq_delete(db, key, (uint32_t)strlen(key));
                HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
            } else if (k < 74 && !in_txn) {
                HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
                in_txn = 1;
            } else if (k < 78 && in_txn) {
                HXREQUIRE_EQ_INT(k % 2 ? hxq_commit(db) : hxq_rollback(db), HXQ_OK);
                in_txn = 0;
            } else if (k < 82 && !in_txn) {
                HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK); /* due ones come here */
            } else if (k < 84 && !in_txn) {
                HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
            } else if (k < 85 && !in_txn) {
                st[1 - cur] = ram_new(&rr[1 - cur], NULL, 0);
                HXREQUIRE_EQ_INT(hxq_compact_to(db, &st[1 - cur]), HXQ_OK);
                ram_free(&rr[cur]); /* the handle let it go */
                cur = 1 - cur;
                compactions++;
            } else if (k < 88 && !in_txn) { /* reopen, and compare */
                HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
                both_ways(&st[cur]);
                HXREQUIRE_EQ_INT(open_st(&st[cur], 0, every, &db), HXQ_OK);
                with += stats_of(db).checkpoint_at != 0;
                checks++;
            }
        }
        if (in_txn)
            HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        both_ways(&st[cur]);
        ram_free(&rr[cur]);
    }
    hxtests_note("%d reopens compared, %d of them from a checkpoint, %d compactions",
                 checks, with, compactions);
    HXCHECK(checks > 300 && with > checks / 2 && compactions > 100);
}

HXTEST(an_open_reads_the_checkpoint_and_what_follows)
{
    ram r;
    hxq_storage st = ram_new(&r, NULL, 0);
    hxq_db *db = NULL;
    uint64_t total, ck, tail_from;
    int i;
    char key[16];

    HXREQUIRE_EQ_INT(open_st(&st, 0, HXQ_CHECKPOINT_NEVER, &db), HXQ_OK);
    for (i = 0; i < 20000; i++) { /* overwrites: a long log, 4000 keys */
        sprintf(key, "k%d", i % 4000);
        HXREQUIRE_EQ_INT(put_s(db, key, "some value of a little length"), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    HXCHECK_EQ_UINT(stats_of(db).checkpoint_at, 0); /* never on its own */
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
    ck = stats_of(db).checkpoint_at;
    tail_from = stats_of(db).log_bytes;
    for (i = 0; i < 30; i++) {
        sprintf(key, "t%d", i);
        HXREQUIRE_EQ_INT(put_s(db, key, "after it"), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    total = ram_size(&r);

    r.read_bytes = 0;
    HXREQUIRE_EQ_INT(open_st(&st, HXQ_OPEN_READONLY, 0, &db), HXQ_OK);
    HXCHECK_EQ_UINT(stats_of(db).keys, 4030);
    hxtests_note("log %llu bytes, checkpoint %llu, read at open %llu",
                 (unsigned long long)total, (unsigned long long)(tail_from - ck),
                 (unsigned long long)r.read_bytes);
    /* the header, the search back for the last marker, the checkpoint, the
     * tail; and no key is read (all hashes differ) */
    HXCHECK(r.read_bytes < (tail_from - ck) + (total - tail_from) * 3 + 2 * 4096);
    HXCHECK(r.read_bytes < total / 4);
    hxq_close(db);

    r.read_bytes = 0;
    HXREQUIRE_EQ_INT(open_st(&st, HXQ_OPEN_READONLY | HXQ_OPEN_CHECK_ALL, 0, &db), HXQ_OK);
    HXCHECK(r.read_bytes >= total - HXQ_HEADER_SIZE);
    hxq_close(db);
    ram_free(&r);
}

/* ---- when they are written ---------------------------------------------------- */

HXTEST(when_checkpoints_come)
{
    ram r;
    hxq_storage st = ram_new(&r, NULL, 0);
    hxq_db *db = NULL;
    uint64_t first, size;
    int i;
    char key[16];

    /* 1000 bytes, and twice the last one's size. */
    HXREQUIRE_EQ_INT(open_st(&st, 0, 1000, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "a", "1"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    HXCHECK_EQ_UINT(stats_of(db).checkpoint_at, 0); /* 22 bytes: too few */
    for (i = 0; i < 60; i++) {
        sprintf(key, "k%02d", i);
        HXREQUIRE_EQ_INT(put_s(db, key, "v"), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    first = stats_of(db).checkpoint_at;
    HXCHECK(first > 0);
    size = stats_of(db).log_bytes - HXQ_SYNC4_SIZE - first; /* 61 keys */
    HXCHECK_EQ_UINT(size, 20 + 44 + 22 * 61);
    /* The next needs 2 * size of growth, more than 1000. */
    for (i = 0; i < 60; i++) {
        sprintf(key, "k%02d", i);
        HXREQUIRE_EQ_INT(put_s(db, key, "w"), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    HXCHECK_EQ_UINT(stats_of(db).checkpoint_at, first);
    for (i = 0; i < 60; i++) {
        sprintf(key, "k%02d", i);
        HXREQUIRE_EQ_INT(put_s(db, key, "xx"), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK); /* close syncs: it comes here */
    HXREQUIRE_EQ_INT(open_st(&st, 0, 1000, &db), HXQ_OK);
    HXCHECK(stats_of(db).checkpoint_at > first);
    hxq_close(db);
    ram_free(&r);
}

HXTEST(status_rules)
{
    ram r;
    hxq_storage st;
    hxq_db *db = NULL;
    hxq_iter *it = NULL;
    uint8_t img[64];

    HXCHECK_EQ_INT(hxq_checkpoint(NULL), HXQ_E_INVALID);
    st = ram_new(&r, NULL, 0);
    HXREQUIRE_EQ_INT(open_st(&st, 0, 0, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_checkpoint(db), HXQ_E_BUSY);
    HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
    HXCHECK_EQ_INT(hxq_checkpoint(db), HXQ_E_BUSY);
    hxq_iter_close(it);
    HXCHECK_EQ_INT(hxq_checkpoint(db), HXQ_OK); /* empty: 0 entries */
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(open_st(&st, HXQ_OPEN_READONLY, 0, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_checkpoint(db), HXQ_E_READONLY);
    HXCHECK(stats_of(db).checkpoint_at > 0);
    hxq_close(db);
    ram_free(&r);

    /* Format 3: none, until a compaction upgrades it. */
    hxq__header_encode(img, 3);
    st = ram_new(&r, img, HXQ_HEADER_SIZE);
    HXREQUIRE_EQ_INT(open_st(&st, 0, 1, &db), HXQ_OK);
    HXCHECK_EQ_INT(put_s(db, "a", "1"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_checkpoint(db), HXQ_E_FORMAT);
    HXCHECK_EQ_INT(hxq_sync(db), HXQ_OK);
    HXCHECK_EQ_UINT(stats_of(db).checkpoint_at, 0);
    HXCHECK_EQ_UINT(stats_of(db).format_major, 3);
    {
        ram r2;
        hxq_storage st2 = ram_new(&r2, NULL, 0);
        HXCHECK_EQ_INT(hxq_compact_to(db, &st2), HXQ_OK);
        HXCHECK_EQ_UINT(stats_of(db).format_major, 4);
        HXCHECK(stats_of(db).checkpoint_at > 0);
        HXCHECK_EQ_INT(hxq_checkpoint(db), HXQ_OK);
        hxq_close(db);
        ram_free(&r2);
    }
    ram_free(&r);
}

/* ---- damage ------------------------------------------------------------------- */

/* A log: 50 keys, a checkpoint, 5 more writes, closed. */
static size_t damage_log(uint8_t **img, uint64_t *ck, uint64_t *ck_end)
{
    ram r;
    hxq_storage st = ram_new(&r, NULL, 0);
    hxq_db *db = NULL;
    int i;
    size_t n;
    HXREQUIRE_EQ_INT(open_st(&st, 0, HXQ_CHECKPOINT_NEVER, &db), HXQ_OK);
    for (i = 0; i < 55; i++) {
        char key[16];
        sprintf(key, "k%d", i);
        HXREQUIRE_EQ_INT(put_s(db, key, "v"), HXQ_OK);
        if (i == 49) {
            HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
            *ck = stats_of(db).checkpoint_at;
            *ck_end = stats_of(db).log_bytes;
        }
    }
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    n = ram_image(&r, img);
    ram_free(&r);
    return n;
}

static hxq_status open_img(const uint8_t *img, size_t n, uint32_t flags,
                           const char *key)
{
    ram r;
    hxq_storage st = ram_new(&r, img, n);
    hxq_db *db = NULL;
    hxq_status s = open_st(&st, HXQ_OPEN_READONLY | flags, 0, &db);
    if (s == HXQ_OK && key) {
        uint8_t v[8];
        uint32_t vl;
        s = hxq_get(db, key, (uint32_t)strlen(key), v, sizeof v, &vl);
    }
    if (db)
        hxq_close(db);
    ram_free(&r);
    return s;
}

HXTEST(damage_in_and_before_a_checkpoint)
{
    uint8_t *img, *bad;
    uint64_t ck, ck_end;
    size_t n = damage_log(&img, &ck, &ck_end), at;
    bad = (uint8_t *)malloc(n);
    HXREQUIRE(bad != NULL);
    /* In the checkpoint, or its marker: synced data, refused either way. */
    for (at = (size_t)ck; at < ck_end; at++) {
        memcpy(bad, img, n);
        bad[at] ^= 0x08;
        HXCHECK_EQ_INT(open_img(bad, n, 0, NULL), HXQ_E_CORRUPT);
        HXCHECK_EQ_INT(open_img(bad, n, HXQ_OPEN_CHECK_ALL, NULL), HXQ_E_CORRUPT);
    }
    /* Before it: the open from the checkpoint does not read it, the read
     * of that record does; a full check refuses the open. */
    memcpy(bad, img, n);
    bad[HXQ_HEADER_SIZE + 20 + 1] ^= 0x08; /* "k0"'s key */
    HXCHECK_EQ_INT(open_img(bad, n, 0, NULL), HXQ_OK);
    HXCHECK_EQ_INT(open_img(bad, n, HXQ_OPEN_CHECK_ALL, NULL), HXQ_E_CORRUPT);
    memcpy(bad, img, n);
    bad[HXQ_HEADER_SIZE + 20 + 2] ^= 0x08; /* "k0"'s value */
    HXCHECK_EQ_INT(open_img(bad, n, 0, "k0"), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(open_img(bad, n, 0, "k1"), HXQ_OK);
    free(bad);
    free(img);
}

/* A checkpoint whose CRC holds but whose content does not: the same key
 * twice (with a live total that agrees with what loads), an entry at or
 * past itself, live bytes that disagree, another offset than its own. */
HXTEST(a_checkpoint_that_lies)
{
    int c;
    for (c = 0; c < 4; c++) {
        uint8_t *img;
        uint64_t ck, ck_end;
        size_t n = damage_log(&img, &ck, &ck_end);
        uint8_t *e0 = img + ck + 20 + HXQ_CKPT_FIXED;
        uint32_t crc;
        hxq_record r;
        if (c == 0) { /* a duplicate; the total as if e0 were simply gone */
            uint64_t gone = 20 + hxq__get_u16(e0 + 16) + hxq__get_u32(e0 + 18);
            uint64_t live = hxq__get_u64(img + ck + 20 + 24);
            memcpy(e0, e0 + HXQ_CKPT_ENTRY, HXQ_CKPT_ENTRY);
            hxq__put_u64(img + ck + 20 + 24, live - gone);
        } else if (c == 3) {
            hxq__put_u64(img + ck + 20 + 8, ck + 1); /* not its own offset */
        } else if (c == 1)
            hxq__put_u64(e0 + 8, ck); /* points at itself */
        else
            hxq__put_u64(img + ck + 20 + 24, 12345); /* live bytes */
        HXREQUIRE_EQ_INT(hxq__record_decode(img + ck, 4, 64, 64, n - ck, &r), HXQ_OK);
        crc = hxq__crc32c(0, img + ck, 16);
        crc = hxq__crc32c(crc, img + ck + 20, r.vlen);
        hxq__put_u32(img + ck + 16, crc);
        HXCHECK_EQ_INT(open_img(img, n, 0, NULL), HXQ_E_CORRUPT);
        /* A full check reads records, not entries: only the offset, a
         * record's own field, is refused there too. */
        HXCHECK_EQ_INT(open_img(img, n, HXQ_OPEN_CHECK_ALL, NULL),
                       c == 3 ? HXQ_E_CORRUPT : HXQ_OK);
        free(img);
    }
}

/* The last marker names a checkpoint where none can be: past itself, or
 * inside the file's header. Synced data says so: corrupt. */
HXTEST(a_marker_naming_no_checkpoint)
{
    uint8_t *img;
    uint64_t ck, ck_end, bad[4];
    size_t n = damage_log(&img, &ck, &ck_end), m = n - HXQ_SYNC4_SIZE;
    int i;
    bad[0] = m + 8;
    bad[1] = 5;
    bad[2] = ck + 1;
    bad[3] = n + 1000; /* past the end of the file */
    for (i = 0; i < 4; i++) {
        hxq__sync_encode_m(img + m, 4, m, bad[i]);
        HXCHECK_EQ_INT(open_img(img, n, 0, NULL), HXQ_E_CORRUPT);
    }
    hxq__sync_encode_m(img + m, 4, m, ck); /* and back: fine */
    HXCHECK_EQ_INT(open_img(img, n, 0, NULL), HXQ_OK);
    free(img);
}

/* ---- failures while writing one ---------------------------------------------- */

HXTEST(a_failed_checkpoint_leaves_nothing)
{
    long k;
    for (k = 0;; k++) {
        ram r;
        hxq_storage st = ram_new(&r, NULL, 0);
        hxq_db *db = NULL;
        uint64_t before;
        hxq_status s;
        int i;
        HXREQUIRE_EQ_INT(open_st(&st, 0, HXQ_CHECKPOINT_NEVER, &db), HXQ_OK);
        for (i = 0; i < 400; i++) { /* entries over several appends */
            char key[16];
            sprintf(key, "k%d", i);
            HXREQUIRE_EQ_INT(put_s(db, key, "v"), HXQ_OK);
        }
        before = ram_size(&r);
        r.fail_append = r.appends + k;
        s = hxq_checkpoint(db);
        r.fail_append = -1;
        if (s == HXQ_OK) {
            HXCHECK(stats_of(db).checkpoint_at > 0);
            hxq_close(db);
            ram_free(&r);
            break;
        }
        HXCHECK_EQ_INT(s, HXQ_E_IO);
        HXCHECK_EQ_UINT(ram_size(&r), before); /* nothing of it */
        HXCHECK_EQ_UINT(stats_of(db).checkpoint_at, 0);
        /* A sync now writes a plain marker; an open scans. */
        HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
        HXREQUIRE_EQ_INT(open_st(&st, 0, 0, &db), HXQ_OK);
        HXCHECK_EQ_UINT(stats_of(db).keys, 400);
        HXCHECK_EQ_UINT(stats_of(db).checkpoint_at, 0);
        hxq_close(db);
        ram_free(&r);
        HXREQUIRE(k < 1000);
    }
    HXCHECK(k > 3);
}

HXTEST(a_due_checkpoint_that_fails_still_syncs)
{
    ram r;
    hxq_storage st = ram_new(&r, NULL, 0);
    hxq_db *db = NULL;
    HXREQUIRE_EQ_INT(open_st(&st, 0, 1, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "a", "1"), HXQ_OK);
    r.fail_append = r.appends; /* the checkpoint's first append */
    HXCHECK_EQ_INT(hxq_sync(db), HXQ_OK);
    HXCHECK_EQ_UINT(stats_of(db).checkpoint_at, 0);
    HXCHECK_EQ_UINT(stats_of(db).log_bytes, 32 + 22 + HXQ_SYNC4_SIZE); /* its marker */
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    ram_free(&r);
}

/* ---- readers and compactions ------------------------------------------------- */

HXTEST(shared_readers_from_checkpoints)
{
    ram r;
    hxq_storage st = ram_new(&r, NULL, 0), rst;
    hxq_db *w = NULL, *rd = NULL;
    int i;
    char want[128];
    HXREQUIRE_EQ_INT(open_st(&st, 0, 1, &w), HXQ_OK); /* at every sync */
    for (i = 0; i < 3000; i++) {
        char key[16];
        sprintf(key, "k%d", i % 700);
        HXREQUIRE_EQ_INT(put_s(w, key, "v"), HXQ_OK);
        if (i % 500 == 499)
            HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
    HXCHECK(stats_of(w).checkpoint_at > 0);
    rst = st;
    r.read_bytes = 0;
    HXREQUIRE_EQ_INT(open_st(&rst, HXQ_OPEN_SHARED, 0, &rd), HXQ_OK);
    HXCHECK(r.read_bytes < stats_of(w).log_bytes / 3);
    strcpy(want, walk(w));
    HXCHECK_EQ_STR(walk(rd), want);
    /* Refreshes go over checkpoints in the tail. */
    for (i = 0; i < 2000; i++) {
        char key[16];
        sprintf(key, "n%d", i % 900);
        HXREQUIRE_EQ_INT(put_s(w, key, "x"), HXQ_OK);
        if (i % 400 == 399) {
            HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_refresh(rd), HXQ_OK);
            strcpy(want, walk(w));
            HXCHECK_EQ_STR(walk(rd), want);
            HXCHECK_EQ_UINT(stats_of(rd).checkpoint_at, stats_of(w).checkpoint_at);
        }
    }
    hxq_close(rd);
    hxq_close(w);
    ram_free(&r);
}

/* ---- allocation failure at an open from a checkpoint ----------------------- */

HXTEST(allocation_failures_at_open, .timeout_ms = 60000)
{
    ram r;
    hxq_storage st = ram_new(&r, NULL, 0);
    hxq_db *db = NULL;
    int i, once;
    HXREQUIRE_EQ_INT(open_st(&st, 0, HXQ_CHECKPOINT_NEVER, &db), HXQ_OK);
    for (i = 0; i < 500; i++) {
        char key[16];
        sprintf(key, "k%d", i);
        HXREQUIRE_EQ_INT(put_s(db, key, "v"), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
    HXREQUIRE_EQ_INT(put_s(db, "after", "v"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    for (once = 0; once < 2; once++) {
        long fail;
        for (fail = 0;; fail++) {
            counting c;
            hxq_allocator a = counting_allocator(&c, fail);
            hxq_options o;
            hxq_status s;
            c.fail_once = once;
            hxq_options_init(&o);
            o.storage = &st;
            o.alloc = &a;
            o.initial_buckets = 4;
            s = hxq_open(NULL, &o, &db);
            if (s == HXQ_OK) {
                HXCHECK_EQ_UINT(stats_of(db).keys, 501);
                hxq_close(db);
            } else {
                HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
            }
            HXCHECK_EQ_UINT(c.live, 0);
            if (c.failures == 0)
                break;
            HXREQUIRE(fail < 10000);
        }
        hxtests_note("%s: %ld allocation points", once ? "once" : "from there on", fail);
    }
    ram_free(&r);
}

HXTESTS_MAIN()
