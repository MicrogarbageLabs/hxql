/*
 * nomem: allocation failure at every allocation hxql makes. One script uses
 * the whole API: open, puts that grow the storage and the index, overwrites,
 * deletes, transactions (committed and rolled back), get_alloc, a
 * checkpoint (and reopens from it), a shared
 * reader's refreshes (files), iteration, compaction, close, and a reopen that
 * rebuilds. It runs
 * once per allocation, with that allocation failing, until a run makes no
 * failing call. Each storage (RAM, RAM with HXQ_OPEN_SYNC_WRITES, file, a
 * caller's own) is swept twice:
 * only that call fails (a NOMEM must leave the handle fully usable) and
 * every call from there on fails (cleanup must need no memory).
 *
 * After every call: the status is HXQ_OK or HXQ_E_NOMEM (or the expected
 * NOT_FOUND / BUSY), and the store agrees with a model updated only on
 * success. After close: no block or byte is left allocated. For files, a
 * last open without failures must agree with the model too, so a failed
 * write left nothing in the log. ASan and UBSan watch all of it.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "test_alloc.h"
#include "flash_sim.h"

#include <stdio.h>
#include <string.h>

#define NK 40 /* keys */

typedef enum { ON_RAM, ON_FILE, ON_CUSTOM, ON_RAM_SYNCED, ON_FLASH, ON_RAM_COMPRESSED,
               ON_FILE_ENCRYPTED } where;
/* ON_FILE_ENCRYPTED (milestone 59): a file, encrypted (compressed values
 * encrypted are tests/encrypt.c's);
 * without the feed, replicas, snapshots and shared readers (not yet
 * encrypted: milestone 60), and with a compaction that rekeys it. */
static int nomem_random(void *ctx, void *buf, size_t n)
{
    static uint8_t next;
    uint8_t *p = (uint8_t *)buf;
    (void)ctx;
    while (n--)
        *p++ = next += 37;
    return 0;
}
static hxq_crypto nomem_key = { { 1, 2, 3, 4, 5, 6, 7, 8 }, nomem_random, NULL, { 0 } };
/* ON_RAM_COMPRESSED: compress_min 16 and a clock (format 8.0): the
 * encoder's table at open, each put's buffer for its compressed value,
 * and odd keys put with an expiry (one the clock never reaches). */
static uint64_t never_clock(void *ctx)
{
    (void)ctx;
    return 1;
}

/* ON_FLASH: a simulated flash, erased at the start of each run. */
static flash_sim nomem_flash;

typedef struct
{
    counting c;
    hxq_allocator a;
    where w;
    const char *path;
    hxq_storage custom;
    int has_custom;  /* custom is ours: no handle took it over */
    int present[NK];
    char val[NK][48];
    int nomems;      /* NOMEMs seen in this run */
    int gave_up;     /* every later call fails: the script stopped early */
} run;

static char path_buf[1024];

static uint32_t key_of(int i, char *k)
{
    /* Some keys long enough to need more than one index read chunk. */
    if (i % 7 == 0) {
        memset(k, 'L', 300);
        return (uint32_t)(300 + sprintf(k + 300, "%d", i));
    }
    return (uint32_t)sprintf(k, "key-%d", i);
}

/* Check a status: OK, or NOMEM (counted), or `other` if that is allowed. */
static int ok_or_nomem(run *r, hxq_status s, hxq_status other)
{
    if (s == HXQ_E_NOMEM) {
        r->nomems++;
        return 0;
    }
    if (s != HXQ_OK && s != other)
        HXREQUIRE_EQ_INT(s, HXQ_OK);
    return s == HXQ_OK;
}

/* The store holds exactly the model: by get, count and iteration. Done
 * with the allocator paused, so checking moves no failure point. */
static void agree(run *r, hxq_db *db)
{
    char k[400], v[64];
    hxq_iter *it = NULL;
    const void *key;
    uint32_t kl, n;
    uint64_t live = 0, walked = 0;
    hxq_status s;
    int i;

    r->c.paused = 1;
    for (i = 0; i < NK; i++) {
        kl = key_of(i, k);
        n = 0;
        s = hxq_get(db, k, kl, v, sizeof v, &n);
        if (r->present[i]) {
            live++;
            HXREQUIRE_EQ_INT(s, HXQ_OK);
            HXREQUIRE_EQ_UINT(n, strlen(r->val[i]));
            HXREQUIRE(memcmp(v, r->val[i], n) == 0);
        } else {
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
        }
    }
    HXREQUIRE_EQ_UINT(hxq_count(db), live);
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
    while ((s = hxq_iter_next(it, &key, &kl, NULL)) == HXQ_OK)
        walked++;
    HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
    HXREQUIRE_EQ_UINT(walked, live);
    hxq_iter_close(it);
    r->c.paused = 0;
}

static hxq_status open_db(run *r, uint32_t flags, hxq_db **db)
{
    hxq_options o;
    hxq_status s;
    hxq_options_init(&o);
    o.alloc = &r->a;
    o.initial_buckets = 4; /* the index grows during the script */
    o.max_key_len = 512;
    if (r->w == ON_RAM || r->w == ON_RAM_SYNCED || r->w == ON_RAM_COMPRESSED) {
        /* synced: every write also appends a marker, which may not fit */
        o.flags = HXQ_OPEN_RAM |
                  (r->w == ON_RAM_SYNCED ? HXQ_OPEN_SYNC_WRITES : 0u);
        o.compress_min = r->w == ON_RAM_COMPRESSED ? 16 : 0;
        if (r->w == ON_RAM_COMPRESSED)
            o.clock = never_clock;
        return hxq_open(NULL, &o, db);
    }
    if (r->w == ON_FILE || r->w == ON_FILE_ENCRYPTED) {
        o.flags = flags;
        if (r->w == ON_FILE_ENCRYPTED)
            o.crypto = &nomem_key;
        return hxq_open(r->path, &o, db);
    }
    if (!r->has_custom && r->w == ON_FLASH) { /* the mount allocates */
        hxq_flash ops = flash_ops(&nomem_flash);
        s = hxq_storage_flash(&ops, &r->a, &r->custom);
        if (s != HXQ_OK)
            return s;
        r->has_custom = 1;
        { /* allocates nothing */
            uint32_t bank = 9, gen = 0;
            HXCHECK_EQ_INT(hxq_storage_flash_bank(&r->custom, &bank, &gen), HXQ_OK);
            HXCHECK(bank <= 1 && gen >= 1);
        }
    }
    if (!r->has_custom) {
        s = hxq_storage_ram(&r->a, &r->custom);
        if (s != HXQ_OK)
            return s;
        r->has_custom = 1;
    }
    o.storage = &r->custom;
    s = hxq_open(NULL, &o, db);
    if (s == HXQ_OK)
        r->has_custom = 0; /* the handle owns it now */
    return s;
}

/* Open until it works; in the every-call mode, give up after a NOMEM. */
static hxq_db *open_retry(run *r, uint32_t flags)
{
    hxq_db *db = NULL;
    for (;;) {
        hxq_status s = open_db(r, flags, &db);
        if (ok_or_nomem(r, s, HXQ_OK))
            return db;
        HXREQUIRE(db == NULL);
        if (s != HXQ_E_NOMEM || !r->c.fail_once) {
            r->gave_up = 1;
            return NULL;
        }
    }
}

static void put(run *r, hxq_db *db, int i, const char *v)
{
    char k[400];
    uint32_t kl = key_of(i, k);
    hxq_status s = r->w == ON_RAM_COMPRESSED && i % 2
                       ? hxq_put_expiring(db, k, kl, v, (uint32_t)strlen(v), 1000000)
                       : hxq_put(db, k, kl, v, (uint32_t)strlen(v));
    if (ok_or_nomem(r, s, HXQ_OK)) {
        r->present[i] = 1;
        strcpy(r->val[i], v);
    }
    agree(r, db);
}

static void del(run *r, hxq_db *db, int i)
{
    char k[400];
    uint32_t kl = key_of(i, k);
    hxq_status s = hxq_delete(db, k, kl);
    if (!r->present[i])
        HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
    else if (ok_or_nomem(r, s, HXQ_OK))
        r->present[i] = 0;
    agree(r, db);
}

static void get_alloc_all(run *r, hxq_db *db)
{
    char k[400];
    int i;
    for (i = 0; i < NK; i++) {
        void *v = (void *)&v; /* not NULL: a failure must clear it */
        uint32_t kl = key_of(i, k), n = 0;
        hxq_status s = hxq_get_alloc(db, k, kl, &v, &n);
        if (!r->present[i]) {
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
            HXREQUIRE(v == NULL);
            continue;
        }
        if (!ok_or_nomem(r, s, HXQ_OK)) {
            HXREQUIRE(v == NULL);
            continue;
        }
        HXREQUIRE_EQ_UINT(n, strlen(r->val[i]));
        HXREQUIRE(n == 0 ? v == NULL : memcmp(v, r->val[i], n) == 0);
        hxq_free(db, v);
    }
}

/* An iterator that may fail to open; while open, writes are BUSY (on a
 * read-only handle they are READONLY first). */
static void iterate(run *r, hxq_db *db, int readonly)
{
    hxq_iter *it = (hxq_iter *)&it;
    char v[64];
    uint32_t n;
    hxq_status s = hxq_iter_open(db, &it);
    if (!ok_or_nomem(r, s, HXQ_OK)) {
        HXREQUIRE(it == NULL);
        return;
    }
    HXREQUIRE_EQ_INT(hxq_put(db, "busy", 4, "x", 1),
                     readonly ? HXQ_E_READONLY : HXQ_E_BUSY);
    while ((s = hxq_iter_next(it, NULL, NULL, NULL)) == HXQ_OK)
        HXREQUIRE_EQ_INT(hxq_iter_value(it, v, sizeof v, &n), HXQ_OK);
    HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
    hxq_iter_close(it);
}

/* Ordered iteration (the first builds the ordered index, which may not
 * fit): every live key, backwards, in order; a seek; a prefix. */
static void iterate_ordered(run *r, hxq_db *db, int readonly)
{
    hxq_iter *it = (hxq_iter *)&it;
    const void *k;
    uint32_t kl, prev_len = 0;
    char prev[400];
    uint64_t n = 0;
    hxq_status s = hxq_iter_open_range(db, NULL, 0, NULL, 0, HXQ_ITER_REVERSE, &it);
    if (!ok_or_nomem(r, s, HXQ_OK)) {
        HXREQUIRE(it == NULL);
        return;
    }
    HXREQUIRE_EQ_INT(hxq_put(db, "busy", 4, "x", 1),
                     readonly ? HXQ_E_READONLY : HXQ_E_BUSY);
    while ((s = hxq_iter_next(it, &k, &kl, NULL)) == HXQ_OK) {
        if (n) { /* below the one before */
            int c = memcmp(k, prev, kl < prev_len ? kl : prev_len);
            HXREQUIRE(c < 0 || (c == 0 && kl < prev_len));
        }
        memcpy(prev, k, kl);
        prev_len = kl;
        n++;
    }
    HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
    HXREQUIRE_EQ_UINT(n, hxq_count(db));
    HXREQUIRE_EQ_INT(hxq_iter_seek(it, "key-3", 5), HXQ_OK);
    hxq_iter_close(it);
    s = hxq_iter_open_prefix(db, "key-1", 5, 0, &it);
    if (ok_or_nomem(r, s, HXQ_OK)) {
        while ((s = hxq_iter_next(it, &k, &kl, NULL)) == HXQ_OK)
            HXREQUIRE(kl >= 5 && memcmp(k, "key-1", 5) == 0);
        HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
        hxq_iter_close(it);
    }
}

/* The change feed from the start (opening it may fail): whole units, and
 * values that read back. */
static void feed_all(run *r, hxq_db *db)
{
    hxq_feed *f = (hxq_feed *)&f;
    hxq_change c;
    hxq_status s = hxq_feed_open(db, NULL, &f);
    char v[64];
    uint32_t n;
    int last = 1;
    if (!ok_or_nomem(r, s, HXQ_OK)) {
        HXREQUIRE(f == NULL);
        return;
    }
    while ((s = hxq_feed_next(f, &c)) == HXQ_OK) {
        if (c.op == HXQ_CHANGE_PUT)
            HXREQUIRE_EQ_INT(hxq_feed_value(f, v, sizeof v, &n), HXQ_OK);
        last = c.last;
    }
    HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
    HXREQUIRE(last);
    hxq_feed_close(f);
}

/* A replica in RAM, on the same allocator, caught up (its open, the feed,
 * a unit's buffers and the replica's writes may each fail; then it is
 * caught up with nothing failing, and holds every live key). */
static void replicate_all(run *r, hxq_db *db)
{
    hxq_options o;
    hxq_db *rep = NULL;
    hxq_status s;
    hxq_options_init(&o);
    o.alloc = &r->a;
    o.flags = HXQ_OPEN_RAM;
    if (r->w == ON_RAM_COMPRESSED)
        o.clock = never_clock; /* (its changes carry expiries) */
    s = hxq_open(NULL, &o, &rep);
    if (!ok_or_nomem(r, s, HXQ_OK))
        return;
    ok_or_nomem(r, hxq_replicate(db, rep, 0, NULL), HXQ_OK);
    r->c.paused = 1;
    HXREQUIRE_EQ_INT(hxq_replicate(db, rep, 0, NULL), HXQ_OK);
    HXREQUIRE_EQ_UINT(hxq_count(rep), hxq_count(db) + 1); /* and its position */
    r->c.paused = 0;
    hxq_close(rep);
}

/* Compaction: the RAM buffer or temp file, the second index, and for a
 * custom storage the caller's new RAM storage, may each fail. */
static void compact(run *r, hxq_db *db)
{
    hxq_status s;
    if (r->w == ON_CUSTOM || r->w == ON_FLASH) {
        hxq_storage dst;
        s = hxq_storage_ram(&r->a, &dst);
        if (ok_or_nomem(r, s, HXQ_OK)) {
            s = hxq_compact_to(db, &dst);
            if (!ok_or_nomem(r, s, HXQ_OK))
                dst.close(dst.ctx); /* still ours */
        }
    } else {
        ok_or_nomem(r, hxq_compact(db), HXQ_OK);
    }
    agree(r, db);
}

/* A compaction in steps, with writes between them: begin may fail
 * (nothing started), a step may fail (the next goes on). A step that keeps
 * failing (every allocation from here on) is given up: aborted. */
static void compact_in_steps(run *r, hxq_db *db)
{
    hxq_storage dst;
    hxq_status s;
    int done = 0, tries = 0, custom = r->w == ON_CUSTOM || r->w == ON_FLASH, i = 0;
    char v[48];
    if (custom) {
        s = hxq_storage_ram(&r->a, &dst);
        if (!ok_or_nomem(r, s, HXQ_OK))
            return;
        s = hxq_compact_begin_to(db, &dst);
    } else {
        s = hxq_compact_begin(db);
    }
    if (!ok_or_nomem(r, s, HXQ_OK)) {
        if (custom)
            dst.close(dst.ctx);
        agree(r, db);
        return;
    }
    while (!done) {
        sprintf(v, "between steps %d", i);
        put(r, db, (i * 7) % NK, v); /* may itself fail: then not written */
        i++;
        s = hxq_compact_step(db, 120, &done);
        if (!ok_or_nomem(r, s, HXQ_OK) && ++tries > 3) {
            HXREQUIRE_EQ_INT(hxq_compact_abort(db), HXQ_OK);
            if (custom)
                dst.close(dst.ctx); /* given back */
            break;
        }
        HXREQUIRE(i < 10000);
    }
    agree(r, db);
}

/* A namespace: a handle (opening it may fail), writes (each may fail,
 * writing nothing), its count, its keys in order, and a drop (all or
 * nothing). The database's own keys are not touched. */
static void namespace_steps(run *r, hxq_db *db)
{
    hxq_ns *ns = NULL;
    hxq_iter *it = NULL;
    hxq_status s = hxq_ns_open(db, "space", &ns);
    uint64_t count = 0;
    int i, live = 0;
    if (!ok_or_nomem(r, s, HXQ_OK)) {
        HXREQUIRE(ns == NULL);
        return;
    }
    for (i = 0; i < 8; i++) {
        char k[16];
        sprintf(k, "n%d", i);
        live += ok_or_nomem(r, hxq_ns_put(ns, k, 2, "value", 5), HXQ_OK);
    }
    if (ok_or_nomem(r, hxq_ns_count(ns, &count), HXQ_OK))
        HXREQUIRE_EQ_UINT(count, (uint64_t)live);
    s = hxq_ns_iter_open_range(ns, NULL, 0, NULL, 0, HXQ_ITER_REVERSE, &it);
    if (ok_or_nomem(r, s, HXQ_OK)) {
        const void *k;
        uint32_t kl, vl;
        int n = 0;
        while ((s = hxq_iter_next(it, &k, &kl, &vl)) == HXQ_OK)
            n++;
        if (s == HXQ_NOT_FOUND)
            HXREQUIRE_EQ_INT(n, live);
        else
            ok_or_nomem(r, s, HXQ_NOT_FOUND);
        hxq_iter_close(it);
    }
    s = hxq_ns_drop(ns);
    r->c.paused = 1;
    HXREQUIRE_EQ_INT(hxq_ns_count(ns, &count), HXQ_OK);
    HXREQUIRE_EQ_UINT(count, s == HXQ_OK ? 0 : (uint64_t)live);
    if (!ok_or_nomem(r, s, HXQ_OK)) /* (gone, for the script's own count) */
        HXREQUIRE_EQ_INT(hxq_ns_drop(ns), HXQ_OK);
    r->c.paused = 0;
    hxq_ns_close(ns);
    agree(r, db);
}

/* A snapshot (taking it may fail), writes after it (each may fail to
 * record its preimage, writing nothing), and the snapshot still the
 * database as it was: by get, in key order, and as a copy. */
static void snapshot_through_writes(run *r, hxq_db *db)
{
    static int present[NK];
    static char val[NK][48];
    hxq_snap *sn = (hxq_snap *)&sn;
    hxq_status s = hxq_snapshot(db, &sn);
    char v[64];
    int i;
    if (!ok_or_nomem(r, s, HXQ_OK)) {
        HXREQUIRE(sn == NULL);
        return;
    }
    memcpy(present, r->present, sizeof present);
    memcpy(val, r->val, sizeof val);
    for (i = 0; i < NK; i += 3) {
        sprintf(v, "after the snapshot %d", i);
        if (i % 2)
            del(r, db, i);
        else
            put(r, db, i, v);
    }
    r->c.paused = 1;
    for (i = 0; i < NK; i++) {
        char k[400];
        uint32_t kl = key_of(i, k), n = 0;
        char got[64];
        s = hxq_snap_get(sn, k, kl, got, sizeof got, &n);
        if (present[i]) {
            HXREQUIRE_EQ_INT(s, HXQ_OK);
            HXREQUIRE(n == strlen(val[i]) && memcmp(got, val[i], n) == 0);
        } else {
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
        }
    }
    r->c.paused = 0;
    { /* its keys in order (the preimages sorted), each may fail */
        hxq_iter *it = NULL;
        const void *key;
        uint32_t kl, vl;
        s = hxq_snap_iter_open_range(sn, NULL, 0, NULL, 0, HXQ_ITER_REVERSE, &it);
        if (ok_or_nomem(r, s, HXQ_OK)) {
            while ((s = hxq_iter_next(it, &key, &kl, &vl)) == HXQ_OK)
                ;
            ok_or_nomem(r, s, HXQ_NOT_FOUND);
            hxq_iter_close(it);
        }
    }
    { /* a copy (its index may not grow: the step stops, and goes on) */
        hxq_storage dst;
        hxq_options o;
        hxq_db *cp = NULL;
        int done = 0, tries = 0;
        HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &dst), HXQ_OK);
        s = hxq_snap_copy_begin(sn, &dst);
        while (!ok_or_nomem(r, s, HXQ_OK) && ++tries <= 3)
            s = hxq_snap_copy_begin(sn, &dst);
        if (s != HXQ_OK) {
            dst.close(dst.ctx);
        } else {
            while (!done && tries <= 6) {
                s = hxq_snap_copy_step(sn, 64, &done);
                if (!ok_or_nomem(r, s, HXQ_OK))
                    tries++;
            }
            if (!done) {
                HXREQUIRE_EQ_INT(hxq_snap_copy_abort(sn), HXQ_OK);
                dst.close(dst.ctx);
            } else {
                r->c.paused = 1;
                hxq_options_init(&o);
                o.storage = &dst;
                HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &cp), HXQ_OK);
                for (i = 0; i < NK; i++) {
                    char k[400];
                    uint32_t kl = key_of(i, k), n = 0;
                    char got[64];
                    s = hxq_get(cp, k, kl, got, sizeof got, &n);
                    if (present[i]) {
                        HXREQUIRE_EQ_INT(s, HXQ_OK);
                        HXREQUIRE(n == strlen(val[i]) && memcmp(got, val[i], n) == 0);
                    } else {
                        HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
                    }
                }
                hxq_close(cp);
                r->c.paused = 0;
            }
        }
    }
    HXREQUIRE_EQ_INT(hxq_snap_close(sn), HXQ_OK);
}

/* A transaction of more writes than the first undo buffer holds, then a
 * commit (RAM: its record may not fit; the transaction stays open, and a
 * second try may work) or a rollback, which needs no memory. */
static void transaction(run *r, hxq_db *db, int commit)
{
    static int saved_present[NK];
    static char saved_val[NK][48];
    char v[48];
    int i;
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    memcpy(saved_present, r->present, sizeof saved_present);
    memcpy(saved_val, r->val, sizeof saved_val);
    for (i = 0; i < NK; i += 2) {
        sprintf(v, "in a transaction %d", i);
        put(r, db, i, v);
    }
    for (i = 3; i < NK; i += 6)
        del(r, db, i);
    if (commit && (ok_or_nomem(r, hxq_commit(db), HXQ_OK) ||
                   ok_or_nomem(r, hxq_commit(db), HXQ_OK))) {
        agree(r, db);
        return;
    }
    HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
    memcpy(r->present, saved_present, sizeof saved_present);
    memcpy(r->val, saved_val, sizeof saved_val);
    agree(r, db);
}

/*
 * Refresh a shared reader whose state is `seen_*` (the model when it last
 * refreshed): it then agrees with the model, or (NOMEM) still with what it
 * saw; in the fail-once mode a second try must work.
 */
static void refresh_reader(run *r, hxq_db *rd, int *seen_present,
                           char (*seen_val)[48])
{
    static int now_present[NK];
    static char now_val[NK][48];
    hxq_status s = hxq_refresh(rd);
    if (!ok_or_nomem(r, s, HXQ_OK)) {
        memcpy(now_present, r->present, sizeof now_present);
        memcpy(now_val, r->val, sizeof now_val);
        memcpy(r->present, seen_present, sizeof now_present);
        memcpy(r->val, seen_val, sizeof now_val);
        agree(r, rd); /* where it was */
        memcpy(r->present, now_present, sizeof now_present);
        memcpy(r->val, now_val, sizeof now_val);
        if (!r->c.fail_once)
            return;
        HXREQUIRE_EQ_INT(hxq_refresh(rd), HXQ_OK);
    }
    agree(r, rd);
    memcpy(seen_present, r->present, sizeof now_present);
    memcpy(seen_val, r->val, sizeof now_val);
}

/* A shared reader beside a writer on the file: it sees what the writer
 * synced, and a refresh (or, after a compaction, the switch to the new
 * file) that fails for memory leaves it where it was. */
static void shared_reader(run *r)
{
    static int seen_present[NK];
    static char seen_val[NK][48];
    hxq_db *rd, *db;
    char v[48];
    int i;

    rd = open_retry(r, HXQ_OPEN_SHARED);
    if (!rd)
        return;
    agree(r, rd);
    memcpy(seen_present, r->present, sizeof seen_present);
    memcpy(seen_val, r->val, sizeof seen_val);
    db = open_retry(r, 0);
    if (!db) {
        hxq_close(rd);
        return;
    }
    for (i = 0; i < NK; i += 2) { /* new keys: the reader's index grows */
        sprintf(v, "for the reader %d", i);
        put(r, db, i, v);
    }
    del(r, db, 3);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK); /* a file's marker needs no memory */
    refresh_reader(r, rd, seen_present, seen_val);
#ifdef _WIN32
    /* Windows will not rename over the file while the reader has it. */
    {
        hxq_status c = hxq_compact(db); /* or out of memory before that */
        if (c == HXQ_E_NOMEM)
            r->nomems++;
        else
            HXREQUIRE_EQ_INT(c, HXQ_E_BUSY);
    }
#else
    compact(r, db);
#endif
    put(r, db, 7, "after the compaction");
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    refresh_reader(r, rd, seen_present, seen_val);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(rd), HXQ_OK);
}

static void script(run *r)
{
    hxq_db *db;
    char v[48];
    int i;

    db = open_retry(r, HXQ_OPEN_CREATE);
    if (!db)
        return;
    agree(r, db);

    for (i = 0; i < NK; i++) { /* grows the RAM buffer and the index */
        sprintf(v, "value %d", i);
        put(r, db, i, v);
    }
    for (i = 0; i < NK; i += 3) {
        sprintf(v, "a longer replacement value for %d", i);
        put(r, db, i, v);
    }
    put(r, db, 5, ""); /* an empty value */
    for (i = 1; i < NK; i += 4)
        del(r, db, i);
    del(r, db, 1); /* gone already */
    iterate_ordered(r, db, 0); /* then the writes below keep it up to date */
    for (i = 0; i < NK; i += 5) {
        sprintf(v, "with the ordered index %d", i);
        put(r, db, i, v);
    }
    transaction(r, db, 0);
    transaction(r, db, 1);
    get_alloc_all(r, db);
    iterate(r, db, 0);
    compact(r, db);
    compact_in_steps(r, db);
    if (r->w == ON_FILE_ENCRYPTED) { /* a new salt: a new key for the copy */
        HXREQUIRE_EQ_INT(hxq_compact_crypto(db, &nomem_key), HXQ_OK);
        compact(r, db);
    }
    put(r, db, 4, "after the compaction's checkpoint");
    ok_or_nomem(r, hxq_checkpoint(db), HXQ_OK); /* RAM: it may not fit */
    agree(r, db);
    ok_or_nomem(r, hxq_sync(db), HXQ_OK); /* a RAM marker may not fit */
    agree(r, db);
    if (r->w != ON_FILE_ENCRYPTED) {
        feed_all(r, db);
        replicate_all(r, db);
        snapshot_through_writes(r, db);
    }
    namespace_steps(r, db);
    ok_or_nomem(r, hxq_close(db), HXQ_OK); /* gone either way */

    if (r->w != ON_FILE && r->w != ON_FILE_ENCRYPTED)
        return; /* the RAM and custom storages went with the handle */

    /* Reopen: the rebuild grows the index from 4 buckets again. */
    db = open_retry(r, 0);
    if (!db)
        return;
    agree(r, db);
    put(r, db, NK - 1, "after reopen");
    del(r, db, 0);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);

    db = open_retry(r, HXQ_OPEN_READONLY);
    if (!db)
        return;
    agree(r, db);
    get_alloc_all(r, db);
    iterate(r, db, 1);
    iterate_ordered(r, db, 1);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);

    if (r->w != ON_FILE_ENCRYPTED)
        shared_reader(r);
}

/* One run with allocation `fail` failing; returns 1 if it never came. */
static int run_once(where w, long fail, int once)
{
    static run r;
    long failures;
    memset(&r, 0, sizeof r);
    r.a = counting_allocator(&r.c, fail);
    r.c.fail_once = once;
    r.w = w;
    if (w == ON_FILE || w == ON_FILE_ENCRYPTED) {
        snprintf(path_buf, sizeof path_buf, "%s/nomem.db", hxtests_dir());
        remove(path_buf);
        r.path = path_buf;
    }
    if (w == ON_FLASH) {
        flash_free(&nomem_flash);
        flash_init(&nomem_flash, 1024, 256);
    }

    script(&r);
    if (r.has_custom) /* a failed open leaves it to us */
        r.custom.close(r.custom.ctx);
    HXREQUIRE_EQ_INT(r.c.live, 0);
    HXREQUIRE_EQ_UINT(r.c.bytes, 0);
    failures = r.c.failures;
    if (once) {
        HXREQUIRE_EQ_INT(r.nomems, failures); /* every failure reported */
        HXREQUIRE(!r.gave_up);
    } else {
        /* One call may make several failing allocations; it reports one. */
        HXREQUIRE(failures == 0 ? r.nomems == 0 : r.nomems >= 1);
    }

    /* Whatever failed, the file holds exactly the successful writes. */
    if (w == ON_FILE || w == ON_FILE_ENCRYPTED) {
        hxq_db *db = NULL;
        hxq_status s;
        r.a = counting_allocator(&r.c, -1);
        s = open_db(&r, 0, &db);
        if (s == HXQ_NOT_FOUND) { /* the very first open never made it */
            HXREQUIRE(r.gave_up);
        } else {
            HXREQUIRE_EQ_INT(s, HXQ_OK);
            agree(&r, db);
            hxq_close(db);
        }
        remove(path_buf);
    }
    return failures == 0;
}

static void sweep(where w, int once)
{
    long fail;
    for (fail = 0; fail < 5000; fail++)
        if (run_once(w, fail, once))
            break;
    HXREQUIRE(fail > 5);
    HXREQUIRE(fail < 5000);
    hxtests_note("%ld allocation points", fail);
}

HXTEST(script_without_failures)
{
    run_once(ON_RAM, -1, 0);
    run_once(ON_FILE, -1, 0);
    run_once(ON_CUSTOM, -1, 0);
    run_once(ON_RAM_SYNCED, -1, 0);
    run_once(ON_FLASH, -1, 0);
    run_once(ON_RAM_COMPRESSED, -1, 0);
    run_once(ON_FILE_ENCRYPTED, -1, 0);
}

HXTEST(file_encrypted_each_allocation_fails_once, .timeout_ms = 240000)
{
    sweep(ON_FILE_ENCRYPTED, 1);
}

HXTEST(file_encrypted_allocations_fail_from_each_point, .timeout_ms = 240000)
{
    sweep(ON_FILE_ENCRYPTED, 0);
}

HXTEST(ram_compressed_each_allocation_fails_once, .timeout_ms = 60000)
{
    sweep(ON_RAM_COMPRESSED, 1);
}

HXTEST(ram_compressed_allocations_fail_from_each_point, .timeout_ms = 60000)
{
    sweep(ON_RAM_COMPRESSED, 0);
}

HXTEST(flash_each_allocation_fails_once, .timeout_ms = 60000)
{
    sweep(ON_FLASH, 1);
}

HXTEST(flash_allocations_fail_from_each_point, .timeout_ms = 60000)
{
    sweep(ON_FLASH, 0);
}

HXTEST(ram_each_allocation_fails_once, .timeout_ms = 60000)
{
    sweep(ON_RAM, 1);
}

HXTEST(ram_allocations_fail_from_each_point, .timeout_ms = 60000)
{
    sweep(ON_RAM, 0);
}

HXTEST(ram_sync_writes_each_allocation_fails_once, .timeout_ms = 60000)
{
    sweep(ON_RAM_SYNCED, 1);
}

HXTEST(ram_sync_writes_allocations_fail_from_each_point, .timeout_ms = 60000)
{
    sweep(ON_RAM_SYNCED, 0);
}

HXTEST(file_each_allocation_fails_once, .timeout_ms = 240000)
{
    sweep(ON_FILE, 1);
}

HXTEST(file_allocations_fail_from_each_point, .timeout_ms = 240000)
{
    sweep(ON_FILE, 0);
}

HXTEST(custom_storage_each_allocation_fails_once, .timeout_ms = 60000)
{
    sweep(ON_CUSTOM, 1);
}

HXTEST(custom_storage_allocations_fail_from_each_point, .timeout_ms = 60000)
{
    sweep(ON_CUSTOM, 0);
}

HXTESTS_MAIN()
