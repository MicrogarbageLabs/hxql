/*
 * flash: the flash storage adapter (hxq_storage_flash) on a simulated NOR
 * flash. Random appends, cut-backs and remounts against a model of the
 * bytes; hxql on flash against a model of the keys, with transactions,
 * checkpoints and reopens; power cuts at every program and erase of a
 * script; failed programs and erases; wear; no program ever over a byte
 * that is not erased; allocation failures at mount.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "test_key.h"
#include "hxq_internal.h"
#include "test_alloc.h"
#include "flash_sim.h"
#ifdef HXQ_ENABLE_DOCS
#  include "hxq_doc.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t rng;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

static hxq_status mount(flash_sim *f, hxq_storage *st)
{
    hxq_flash ops = flash_ops(f);
    return hxq_storage_flash(&ops, NULL, st);
}

static uint64_t size_of(hxq_storage *st)
{
    uint64_t n = 0;
    HXCHECK_EQ_INT(st->size(st->ctx, &n), 0);
    return n;
}

/* ---- the adapter against a model of its bytes -------------------------------- */

HXTEST(arguments)
{
    flash_sim f;
    hxq_flash ops;
    hxq_storage st;
    flash_init(&f, 4096, 8);
    ops = flash_ops(&f);
    HXCHECK_EQ_INT(hxq_storage_flash(NULL, NULL, &st), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_storage_flash(&ops, NULL, NULL), HXQ_E_INVALID);
    ops.block_size = 255;
    HXCHECK_EQ_INT(hxq_storage_flash(&ops, NULL, &st), HXQ_E_INVALID);
    ops = flash_ops(&f);
    ops.block_count = 5; /* two banks of at least 3 */
    HXCHECK_EQ_INT(hxq_storage_flash(&ops, NULL, &st), HXQ_E_INVALID);
    ops = flash_ops(&f);
    ops.erase = NULL;
    HXCHECK_EQ_INT(hxq_storage_flash(&ops, NULL, &st), HXQ_E_INVALID);
    ops = flash_ops(&f);
    f.dead = 1; /* a read fails */
    HXCHECK_EQ_INT(hxq_storage_flash(&ops, NULL, &st), HXQ_E_IO);
    flash_free(&f);
}

/* A remount trims trailing FF bytes: hxql's synced data never ends in one. */
static uint64_t trimmed(const uint8_t *m, uint64_t n)
{
    while (n && m[n - 1] == 0xFF)
        n--;
    return n;
}

HXTEST(random_bytes_against_a_model, .timeout_ms = 120000)
{
    static uint8_t model[1 << 20], back[1 << 20];
    uint32_t seed;
    long remounts = 0, cuts = 0;
    for (seed = 1; seed <= 20; seed++) {
        flash_sim f;
        hxq_storage st;
        uint64_t n = 0;
        int step;
        rng = seed * 2654435761u;
        /* small blocks: many of them, many boundaries */
        flash_init(&f, 256 + 32 * (seed % 5), 2000);
        HXREQUIRE_EQ_INT(mount(&f, &st), HXQ_OK);
        for (step = 0; step < 2500; step++) {
            uint32_t r = rnd() % 100;
            if (r < 60) {
                uint32_t k = rnd() % (r < 5 ? 3000 : 120), i;
                uint64_t off = 0;
                if (n + k > sizeof model)
                    continue;
                for (i = 0; i < k; i++) /* FF now and then, at ends too */
                    model[n + i] = (uint8_t)(rnd() % 7 == 0 ? 0xFF : rnd());
                if (st.append(st.ctx, model + n, k, &off) != 0) {
                    HXCHECK(f.violations == 0);
                    break; /* full */
                }
                HXCHECK_EQ_UINT(off, n);
                n += k;
            } else if (r < 85) {
                uint64_t to = n ? (uint64_t)rnd() % (n + 1) : 0;
                if (rnd() % 3 == 0 && n > 400)
                    to = n - rnd() % 400; /* near the end: the cheap way too */
                HXREQUIRE_EQ_INT(st.truncate(st.ctx, to), 0);
                n = to;
                cuts++;
            } else if (r < 95) {
                uint64_t at = n ? (uint64_t)rnd() % n : 0, k = n - at;
                if (k > 5000)
                    k = 5000;
                HXREQUIRE_EQ_INT(st.read(st.ctx, at, back, (size_t)k), 0);
                HXCHECK(memcmp(back, model + at, (size_t)k) == 0);
            } else { /* remount */
                st.close(st.ctx);
                HXREQUIRE_EQ_INT(mount(&f, &st), HXQ_OK);
                n = trimmed(model, n);
                remounts++;
            }
            HXREQUIRE_EQ_UINT(size_of(&st), n);
        }
        HXREQUIRE_EQ_INT(st.read(st.ctx, 0, back, (size_t)n), 0);
        HXCHECK(memcmp(back, model, (size_t)n) == 0);
        HXCHECK_EQ_INT(f.violations, 0); /* never a program over programmed bytes */
        st.close(st.ctx);
        flash_free(&f);
    }
    hxtests_note("%ld remounts, %ld cut-backs", remounts, cuts);
}

HXTEST(full_flash)
{
    flash_sim f;
    hxq_storage st;
    uint8_t b[1000];
    uint64_t n = 0;
    flash_init(&f, 256, 12); /* a bank of 6, 224 bytes a block; one kept free */
    memset(b, 0x11, sizeof b);
    HXREQUIRE_EQ_INT(mount(&f, &st), HXQ_OK);
    while (st.append(st.ctx, b, 100, NULL) == 0)
        n += 100;
    HXCHECK_EQ_UINT(size_of(&st), n);
    HXCHECK(n >= 4 * 224 - 100 && n <= 5 * 224);
    HXCHECK_EQ_INT(st.truncate(st.ctx, n - 50), 0); /* the spare block copies */
    HXCHECK_EQ_INT(st.truncate(st.ctx, 10), 0);
    HXCHECK_EQ_INT(st.append(st.ctx, b, 500, NULL), 0); /* room again */
    HXCHECK_EQ_INT(f.violations, 0);
    st.close(st.ctx);
    flash_free(&f);
}

/* Programs and erases that fail (without a cut): the append or cut-back
 * fails, and the storage goes on, its bytes as they were. */
HXTEST(failed_programs_and_erases)
{
    long k;
    int failures = 0;
    for (k = 0;; k++) {
        flash_sim f;
        hxq_storage st;
        static uint8_t model[20000], back[20000];
        uint64_t n = 0;
        int step, hit;
        rng = 77;
        flash_init(&f, 256, 200);
        HXREQUIRE_EQ_INT(mount(&f, &st), HXQ_OK);
        f.fail_at = k;
        for (step = 0; step < 120; step++) {
            uint32_t r = rnd() % 10, len = 1 + rnd() % 300, i;
            if (r < 6) {
                for (i = 0; i < len; i++)
                    model[n + i] = (uint8_t)rnd();
                if (st.append(st.ctx, model + n, len, NULL) == 0)
                    n += len;
                else
                    failures++;
            } else if (n) {
                uint64_t to = (uint64_t)rnd() % n;
                if (st.truncate(st.ctx, to) == 0)
                    n = to;
                else
                    failures++;
            }
            HXREQUIRE_EQ_UINT(size_of(&st), n);
        }
        HXREQUIRE_EQ_INT(st.read(st.ctx, 0, back, (size_t)n), 0);
        HXCHECK(memcmp(back, model, (size_t)n) == 0);
        HXCHECK_EQ_INT(f.violations, 0);
        st.close(st.ctx);
        HXREQUIRE_EQ_INT(mount(&f, &st), HXQ_OK); /* and after a remount */
        HXCHECK(size_of(&st) <= n);
        HXCHECK_EQ_UINT(size_of(&st), trimmed(model, n));
        st.close(st.ctx);
        hit = f.ops > k;
        flash_free(&f);
        if (!hit)
            break;
        HXREQUIRE(k < 100000);
    }
    hxtests_note("%ld operations failed in turn, %d calls failed", k, failures);
}

HXTEST(allocation_failures_at_mount)
{
    flash_sim f;
    hxq_flash ops;
    hxq_storage st;
    long fail;
    flash_init(&f, 256, 64);
    ops = flash_ops(&f);
    HXREQUIRE_EQ_INT(hxq_storage_flash(&ops, NULL, &st), HXQ_OK);
    HXREQUIRE_EQ_INT(st.append(st.ctx, "data", 4, NULL), 0);
    st.close(st.ctx);
    for (fail = 0;; fail++) {
        counting c;
        hxq_allocator a = counting_allocator(&c, fail);
        hxq_status s = hxq_storage_flash(&ops, &a, &st);
        if (s == HXQ_OK) {
            HXCHECK_EQ_UINT(size_of(&st), 4);
            st.close(st.ctx);
        } else {
            HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
        }
        HXCHECK_EQ_UINT(c.live, 0);
        if (c.failures == 0)
            break;
    }
    HXCHECK(fail >= 3);
    flash_free(&f);
}

/* ---- hxql on flash ------------------------------------------------------------- */

#define NK 60

typedef struct
{
    int present;
    char v[24];
} slot;

static hxq_status open_db(flash_sim *f, uint32_t ckpt, hxq_storage *st, hxq_db **db)
{
    hxq_options o;
    hxq_status s = mount(f, st);
    if (s != HXQ_OK)
        return s;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = st;
    o.checkpoint_bytes = ckpt;
    s = hxq_open(NULL, &o, db);
    if (s != HXQ_OK)
        st->close(st->ctx);
    return s;
}

static uint64_t stats_log(hxq_db *db)
{
    hxq_stats st;
    HXCHECK_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    return st.log_bytes;
}

static int db_is(hxq_db *db, const slot *m)
{
    int i;
    uint64_t live = 0;
    for (i = 0; i < NK; i++) {
        char k[16], v[32];
        uint32_t n = 0;
        hxq_status s;
        sprintf(k, "k%d", i);
        s = hxq_get(db, k, (uint32_t)strlen(k), v, sizeof v, &n);
        if (m[i].present) {
            live++;
            if (s != HXQ_OK || n != strlen(m[i].v) || memcmp(v, m[i].v, n) != 0)
                return 0;
        } else if (s != HXQ_NOT_FOUND) {
            return 0;
        }
    }
    return hxq_count(db) == live;
}

static void hxql_on_flash_body(void)
{
    static slot m[NK], saved[NK];
    flash_sim f;
    hxq_storage st;
    hxq_db *db = NULL;
    int step, in_txn = 0, reopens = 0;
    rng = 4242;
    flash_init(&f, 1024, 3000); /* 3 MB */
    memset(m, 0, sizeof m);
    HXREQUIRE_EQ_INT(open_db(&f, 2000, &st, &db), HXQ_OK);
    for (step = 0; step < 20000; step++) {
        uint32_t r = rnd() % 100;
        int i = (int)(rnd() % NK);
        char k[16];
        sprintf(k, "k%d", i);
        if (r < 50) {
            sprintf(m[i].v, "v%u", rnd() % 100000);
            m[i].present = 1;
            HXREQUIRE_EQ_INT(hxq_put(db, k, (uint32_t)strlen(k), m[i].v,
                                     (uint32_t)strlen(m[i].v)),
                             HXQ_OK);
        } else if (r < 70) {
            HXREQUIRE_EQ_INT(hxq_delete(db, k, (uint32_t)strlen(k)),
                             m[i].present ? HXQ_OK : HXQ_NOT_FOUND);
            m[i].present = 0;
        } else if (r < 74 && !in_txn) {
            HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
            memcpy(saved, m, sizeof m);
            in_txn = 1;
        } else if (r < 78 && in_txn) {
            if (r % 2) {
                HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
            } else {
                HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK); /* a cut-back */
                memcpy(m, saved, sizeof m);
            }
            in_txn = 0;
        } else if (r < 84 && !in_txn) {
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        } else if (r < 85 && !in_txn) { /* close, remount, reopen */
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            HXREQUIRE_EQ_INT(open_db(&f, 2000, &st, &db), HXQ_OK);
            HXREQUIRE(db_is(db, m));
            reopens++;
        }
    }
    if (in_txn) {
        HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
        memcpy(m, saved, sizeof m);
    }
    HXCHECK(db_is(db, m));
    HXCHECK(hxq_get_stats(db, &(hxq_stats){ 0 }) == HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(open_db(&f, 2000, &st, &db), HXQ_OK);
    HXCHECK(db_is(db, m));
    {
        hxq_stats s;
        hxq_get_stats(db, &s);
        HXCHECK(s.checkpoint_at > 0); /* it opened from one */
        HXCHECK_EQ_UINT(s.recovered_bytes, 0);
    }
    hxq_close(db);
    HXCHECK_EQ_INT(f.violations, 0);
    hxtests_note("%d reopens", reopens);
    flash_free(&f);
}

HXTEST(hxql_on_flash, .timeout_ms = 120000)
{
    test_key = NULL;
    hxql_on_flash_body();
}

HXTEST(hxql_on_flash_encrypted, .timeout_ms = 120000)
{
    tk_run(hxql_on_flash_body);
}

/* ---- power cuts --------------------------------------------------------------- */

#define MAXW 80

typedef struct
{
    int key, del;
    char v[24];
} wr;

/*
 * A script of writes, syncs and transactions, with the power cut at
 * flash operation `cut` (every program and erase in turn). After the cut
 * a remount and an open give the state after some prefix of the writes
 * that ends outside a transaction, at least up to the last sync; and the
 * store takes new writes. Returns whether the cut came.
 */
static int cut_run(long cut, uint32_t seed, int *beyond_sync)
{
    static wr w[MAXW];
    static char allowed[MAXW + 1];
    static slot m[NK];
    flash_sim f;
    hxq_storage st;
    hxq_db *db = NULL;
    int nw = 0, synced = 0, in_txn = 0, txn_from = 0, j, found = -1, step;
    int came;

    rng = seed;
    flash_init(&f, 256, 400);
    HXREQUIRE_EQ_INT(open_db(&f, 1, &st, &db), HXQ_OK); /* checkpoints too */
    f.cut_at = f.ops + cut;
    allowed[0] = 1;
    for (step = 0; step < 60 && nw < MAXW && !f.dead; step++) {
        uint32_t r = rnd() % 10;
        char k[16];
        if (r == 0 && !in_txn) {
            if (hxq_begin(db) != HXQ_OK)
                break;
            in_txn = 1;
            txn_from = nw;
            continue;
        }
        if (r == 1 && in_txn) {
            int commit = (int)(rnd() % 2);
            if ((commit ? hxq_commit(db) : hxq_rollback(db)) != HXQ_OK)
                break;
            if (!commit)
                nw = txn_from; /* they never happened */
            allowed[nw] = 1;
            in_txn = 0;
            continue;
        }
        if (r == 2 && !in_txn) {
            if (hxq_sync(db) != HXQ_OK)
                break;
            synced = nw;
            continue;
        }
        w[nw].key = (int)(rnd() % NK);
        sprintf(k, "k%d", w[nw].key);
        w[nw].del = r == 3;
        sprintf(w[nw].v, "%u", rnd());
        if (w[nw].del) {
            hxq_status s = hxq_delete(db, k, (uint32_t)strlen(k));
            if (s == HXQ_NOT_FOUND)
                continue;
            if (s != HXQ_OK)
                break;
        } else if (hxq_put(db, k, (uint32_t)strlen(k), w[nw].v,
                           (uint32_t)strlen(w[nw].v)) != HXQ_OK) {
            break;
        }
        nw++;
        allowed[nw] = !in_txn;
    }
    came = f.dead;
    hxq_close(db); /* (after a cut it cannot write; its memory goes) */
    flash_revive(&f);
    HXREQUIRE_EQ_INT(open_db(&f, 1, &st, &db), HXQ_OK);
    for (j = nw; j >= synced; j--) {
        int i;
        if (!allowed[j])
            continue;
        memset(m, 0, sizeof m);
        for (i = 0; i < j; i++) {
            m[w[i].key].present = !w[i].del;
            strcpy(m[w[i].key].v, w[i].v);
        }
        if (db_is(db, m)) {
            found = j;
            break;
        }
    }
    if (found < 0)
        hxtests_note("cut %ld seed %u: no prefix in [%d, %d]", cut, seed, synced, nw);
    HXREQUIRE(found >= 0);
    if (found > synced)
        (*beyond_sync)++;
    HXREQUIRE_EQ_INT(hxq_put(db, "after", 5, "cut", 3), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(open_db(&f, 1, &st, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_exists(db, "after", 5), HXQ_OK);
    hxq_close(db);
    HXCHECK_EQ_INT(f.violations, 0);
    flash_free(&f);
    return came;
}

static void power_cuts_at_every_operation_body(void)
{
    uint32_t seed;
    int runs = 0, beyond = 0;
    for (seed = 1; seed <= 4; seed++) {
        long cut;
        for (cut = 0; cut_run(cut, seed * 2246822519u, &beyond); cut++)
            runs++;
    }
    hxtests_note("%d cuts, %d of them kept writes past the last sync", runs, beyond);
    HXCHECK(runs > 500);
}

HXTEST(power_cuts_at_every_operation, .timeout_ms = 300000)
{
    test_key = NULL;
    power_cuts_at_every_operation_body();
}

HXTEST(power_cuts_at_every_operation_encrypted, .timeout_ms = 300000)
{
    tk_run(power_cuts_at_every_operation_body);
}

/* ---- wear ------------------------------------------------------------------- */

HXTEST(wear_spreads)
{
    flash_sim f;
    hxq_storage st;
    hxq_db *db = NULL;
    int round, i;
    uint32_t lo = UINT32_MAX, hi = 0;
    static char v[600];
    memset(v, 'w', sizeof v - 1);
    flash_init(&f, 512, 64);
    HXREQUIRE_EQ_INT(open_db(&f, HXQ_CHECKPOINT_NEVER, &st, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "base", 4, "1", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    for (round = 0; round < 400; round++) { /* transactions rolled back */
        HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
        for (i = 0; i < 8; i++)
            HXREQUIRE_EQ_INT(hxq_put(db, "t", 1, v, sizeof v - 1), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
    }
    hxq_close(db);
    for (i = 0; i < 32; i++) { /* the bank in use */
        if (f.erases[i] < lo)
            lo = f.erases[i];
        if (f.erases[i] > hi)
            hi = f.erases[i];
    }
    hxtests_note("erases per block: %u to %u", lo, hi);
    HXCHECK(hi > 20);
    HXCHECK(hi <= lo + 2);
    HXCHECK_EQ_INT(f.violations, 0);
    flash_free(&f);
}

/* Remounts carry on round robin from the last block in use, not from
 * block 0, so wear spreads across them too. */
HXTEST(wear_spreads_across_remounts)
{
    flash_sim f;
    hxq_storage st;
    hxq_db *db = NULL;
    int round, i;
    uint32_t lo = UINT32_MAX, hi = 0;
    static char v[600];
    memset(v, 'w', sizeof v - 1);
    flash_init(&f, 512, 64);
    for (round = 0; round < 300; round++) {
        HXREQUIRE_EQ_INT(open_db(&f, HXQ_CHECKPOINT_NEVER, &st, &db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
        for (i = 0; i < 4; i++)
            HXREQUIRE_EQ_INT(hxq_put(db, "t", 1, v, sizeof v - 1), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    }
    for (i = 0; i < 32; i++) { /* the bank in use */
        if (f.erases[i] < lo)
            lo = f.erases[i];
        if (f.erases[i] > hi)
            hi = f.erases[i];
    }
    hxtests_note("erases per block over 300 remounts: %u to %u", lo, hi);
    HXCHECK(hi <= lo + 2);
    flash_free(&f);
}

/* A flash as shipped is erased: filling it erases nothing. */
HXTEST(no_needless_erases)
{
    flash_sim f;
    hxq_storage st;
    uint8_t b[300];
    uint32_t i, total = 0;
    memset(b, 0x5A, sizeof b);
    flash_init(&f, 256, 64);
    HXREQUIRE_EQ_INT(mount(&f, &st), HXQ_OK);
    while (st.append(st.ctx, b, sizeof b, NULL) == 0)
        ;
    for (i = 0; i < 64; i++)
        total += f.erases[i];
    HXCHECK_EQ_UINT(total, 0);
    st.close(st.ctx);
    flash_free(&f);
}

/* A header that looks right but whose CRC fails (a program of it cut
 * short) is not a block: even with the highest sequence. */
HXTEST(a_header_whose_crc_fails)
{
    flash_sim f;
    hxq_storage st;
    uint8_t h[32];
    flash_init(&f, 256, 16);
    HXREQUIRE_EQ_INT(mount(&f, &st), HXQ_OK);
    HXREQUIRE_EQ_INT(st.append(st.ctx, "kept", 4, NULL), 0);
    st.close(st.ctx);
    /* block 5: logical 0, sequence 1000, a wrong CRC */
    memset(h, 0, sizeof h);
    memcpy(h, "HXQF", 4);
    h[4] = 2;                   /* version 2 */
    hxq__put_u32(h + 12, 1);    /* bank 0's generation */
    hxq__put_u64(h + 16, 1000);
    hxq__put_u32(h + 24, hxq__crc32c(0, h, 24) ^ 1);
    memset(h + 28, 0xFF, 4);
    memcpy(f.mem + 5 * 256, h, sizeof h);
    memcpy(f.mem + 5 * 256 + 32, "lost", 4);
    HXREQUIRE_EQ_INT(mount(&f, &st), HXQ_OK);
    {
        uint8_t b[4];
        HXCHECK_EQ_UINT(size_of(&st), 4);
        HXREQUIRE_EQ_INT(st.read(st.ctx, 0, b, 4), 0);
        HXCHECK_EQ_MEM(b, "kept", 4);
    }
    st.close(st.ctx);
    flash_free(&f);
}

/* ---- compression ------------------------------------------------------------ */

/* Batches of text-like readings (a device logging a minute's lines as one
 * value: compression works within a value), put until the bank is full
 * (an append fails), with and without compression: a compressing database
 * holds well over half as many again, and every one reads back. */
static int fill_bank(uint32_t compress_min)
{
    flash_sim f;
    hxq_flash ops;
    hxq_storage st;
    hxq_options o;
    hxq_db *db = NULL;
    int n = 0, i;
    char k[16], v[1024];
    flash_init(&f, 512, 40); /* banks of 20 blocks */
    ops = flash_ops(&f);
    HXREQUIRE_EQ_INT(hxq_storage_flash(&ops, NULL, &st), HXQ_OK);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    o.compress_min = compress_min;
    o.checkpoint_bytes = HXQ_CHECKPOINT_NEVER;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    for (;;) {
        int vl = 0, line;
        hxq_status s;
        sprintf(k, "r%04d", n);
        for (line = 0; line < 6; line++)
            vl += sprintf(v + vl, "station %d: temperature 21.%d C, humidity 4%d %%, pressure "
                                  "101.%d kPa, wind 3.%d m/s; all sensors nominal\n",
                          n % 7, (n + line) % 10, line, (n * 3 + line) % 10, line % 10);
        s = hxq_put(db, k, (uint32_t)strlen(k), v, (uint32_t)vl);
        if (s == HXQ_E_IO)
            break; /* the bank is full */
        HXREQUIRE_EQ_INT(s, HXQ_OK);
        n++;
        HXREQUIRE(n < 100000);
    }
    for (i = 0; i < n; i++) { /* every one reads back */
        char got[1024];
        uint32_t gl = 0;
        sprintf(k, "r%04d", i);
        HXREQUIRE_EQ_INT(hxq_get(db, k, (uint32_t)strlen(k), got, sizeof got, &gl), HXQ_OK);
    }
    hxq_close(db);
    HXCHECK_EQ_INT(f.violations, 0);
    flash_free(&f);
    return n;
}

HXTEST(a_bank_holds_more_compressed)
{
    int plain = fill_bank(0), packed = fill_bank(32);
    hxtests_note("a bank of 20 blocks holds %d batches plain, %d compressed", plain, packed);
    HXCHECK(packed * 2 > plain * 3);
}

/* ---- two banks and compaction --------------------------------------------- */

static void churn(hxq_db *db, int rounds)
{
    int i;
    if (test_key)
        rounds /= 2; /* (a sealed record is twice as long: the same bank fills) */
    for (i = 0; i < rounds; i++) {
        char k[16], v[24];
        sprintf(k, "k%d", i % NK);
        sprintf(v, "v%d", i);
        HXREQUIRE_EQ_INT(hxq_put(db, k, (uint32_t)strlen(k), v, (uint32_t)strlen(v)),
                         HXQ_OK);
    }
}

/* Every key and value, as one string. */
static const char *dump(hxq_db *db)
{
    static char out[1 << 14];
    size_t at = 0;
    int i;
    out[0] = 0;
    for (i = 0; i < NK; i++) {
        char k[16], v[32];
        uint32_t n = 0;
        sprintf(k, "k%d", i);
        if (hxq_get(db, k, (uint32_t)strlen(k), v, sizeof v, &n) == HXQ_OK)
            at += (size_t)sprintf(out + at, "%s=%.*s;", k, (int)n, v);
    }
    return out;
}

/* Compact db, whose storage is *cur, into the other bank. */
static hxq_status compact_flash(hxq_db *db, hxq_storage *cur)
{
    hxq_storage next;
    hxq_status s = hxq_storage_flash_other(cur, &next);
    if (s != HXQ_OK)
        return s;
    s = hxq_compact_to(db, &next);
    if (s == HXQ_OK)
        *cur = next;
    else
        next.close(next.ctx);
    return s;
}

/* The same in steps of `budget` bytes (the other bank filled a little at
 * a time). */
static hxq_status compact_flash_steps(hxq_db *db, hxq_storage *cur, uint64_t budget)
{
    hxq_storage next;
    int done = 0;
    hxq_status s = hxq_storage_flash_other(cur, &next);
    if (s != HXQ_OK)
        return s;
    s = hxq_compact_begin_to(db, &next);
    while (s == HXQ_OK && !done)
        s = hxq_compact_step(db, budget, &done);
    if (s == HXQ_OK)
        *cur = next;
    else
        next.close(next.ctx); /* given back (or never taken) */
    return s;
}

static void compaction_into_the_other_bank_body(void)
{
    flash_sim f;
    hxq_storage st;
    hxq_db *db = NULL;
    char want[1 << 14];
    hxq_stats a, b;
    uint32_t i, bank1 = 0, bank = 9, gen = 0;
    flash_init(&f, 512, 200); /* banks of 48000 bytes */
    HXREQUIRE_EQ_INT(open_db(&f, 0, &st, &db), HXQ_OK);
    churn(db, 1300);
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &a), HXQ_OK);
    strcpy(want, dump(db));
    HXCHECK_EQ_INT(hxq_storage_flash_bank(&st, &bank, &gen), HXQ_OK);
    HXCHECK_EQ_UINT(bank, 0);
    HXCHECK_EQ_UINT(gen, 1);
    HXCHECK_EQ_INT(compact_flash(db, &st), HXQ_OK);
    HXCHECK_EQ_INT(hxq_storage_flash_bank(&st, &bank, &gen), HXQ_OK);
    HXCHECK_EQ_UINT(bank, 1);
    HXCHECK_EQ_UINT(gen, 2);
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &b), HXQ_OK);
    HXCHECK(b.log_bytes < a.log_bytes / 5);
    HXCHECK_EQ_STR(dump(db), want);
    for (i = 100; i < 200; i++) /* the second bank holds it now */
        bank1 += f.mem[(size_t)i * 512] != 0xFF;
    HXCHECK(bank1 > 0);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(open_db(&f, 0, &st, &db), HXQ_OK); /* the mount picks it */
    HXCHECK_EQ_STR(dump(db), want);
    HXCHECK_EQ_UINT(stats_log(db), b.log_bytes);
    churn(db, 500);
    strcpy(want, dump(db));
    HXCHECK_EQ_INT(compact_flash(db, &st), HXQ_OK); /* and back to the first */
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(open_db(&f, 0, &st, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_storage_flash_bank(&st, &bank, &gen), HXQ_OK);
    HXCHECK_EQ_UINT(bank, 0);
    HXCHECK_EQ_UINT(gen, 3);
    HXCHECK_EQ_STR(dump(db), want);
    hxq_close(db);
    HXCHECK_EQ_INT(f.violations, 0);
    flash_free(&f);
}

HXTEST(compaction_into_the_other_bank)
{
    test_key = NULL;
    compaction_into_the_other_bank_body();
}

HXTEST(compaction_into_the_other_bank_encrypted)
{
    tk_run(compaction_into_the_other_bank_body);
}

HXTEST(other_bank_arguments)
{
    hxq_storage ram, out;
    flash_sim f;
    long fail;
    HXCHECK_EQ_INT(hxq_storage_flash_other(NULL, &out), HXQ_E_INVALID);
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &ram), HXQ_OK);
    HXCHECK_EQ_INT(hxq_storage_flash_other(&ram, &out), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_storage_flash_bank(&ram, NULL, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_storage_flash_bank(NULL, NULL, NULL), HXQ_E_INVALID);
    ram.close(ram.ctx);
    flash_init(&f, 256, 12);
    for (fail = 0;; fail++) { /* allocation failures */
        counting c;
        hxq_allocator a = counting_allocator(&c, -1);
        hxq_flash ops = flash_ops(&f);
        hxq_storage st;
        hxq_status s;
        HXREQUIRE_EQ_INT(hxq_storage_flash(&ops, &a, &st), HXQ_OK);
        c.calls = 0;
        c.fail_after = fail;
        s = hxq_storage_flash_other(&st, &out);
        if (s == HXQ_OK)
            out.close(out.ctx);
        else
            HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
        st.close(st.ctx);
        HXCHECK_EQ_UINT(c.live, 0);
        if (c.failures == 0)
            break;
    }
    HXCHECK(fail >= 2);
    flash_free(&f);
}

/*
 * A compaction cut at flash operation k (every one in turn, through the
 * other bank's erase, its writes and its commit): the mount gives the
 * old bank or the new one, whole, with the same keys; and a compaction
 * after it works. Done twice: into a fresh bank, and back into a bank with
 * an older generation in it.
 */
static int cut_compaction(long k, int second, int stepped, int *old_bank, int *new_bank)
{
    flash_sim f;
    hxq_storage st;
    hxq_db *db = NULL;
    char want[1 << 14];
    uint64_t before, compacted;
    hxq_status s;
    int came;
    flash_init(&f, 256, 100); /* banks of 11200 bytes */
    HXREQUIRE_EQ_INT(open_db(&f, HXQ_CHECKPOINT_NEVER, &st, &db), HXQ_OK);
    churn(db, 300);
    if (second) { /* the first compaction, whole: the next goes back */
        HXREQUIRE_EQ_INT(compact_flash(db, &st), HXQ_OK);
        churn(db, 200);
    }
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    strcpy(want, dump(db));
    before = stats_log(db);
    f.cut_at = f.ops + k;
    s = stepped ? compact_flash_steps(db, &st, 300) : compact_flash(db, &st);
    came = f.dead;
    if (!came)
        HXREQUIRE_EQ_INT(s, HXQ_OK);
    compacted = came ? 0 : stats_log(db);
    hxq_close(db);
    flash_revive(&f);
    HXREQUIRE_EQ_INT(open_db(&f, HXQ_CHECKPOINT_NEVER, &st, &db), HXQ_OK);
    HXCHECK_EQ_STR(dump(db), want);
    if (stats_log(db) == before)
        (*old_bank)++;
    else
        (*new_bank)++;
    if (!came)
        HXCHECK_EQ_UINT(stats_log(db), compacted);
    /* and on from there: a compaction (over any leftovers), writes */
    HXREQUIRE_EQ_INT(compact_flash(db, &st), HXQ_OK);
    churn(db, 50);
    strcpy(want, dump(db));
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(open_db(&f, HXQ_CHECKPOINT_NEVER, &st, &db), HXQ_OK);
    HXCHECK_EQ_STR(dump(db), want);
    hxq_close(db);
    HXCHECK_EQ_INT(f.violations, 0);
    flash_free(&f);
    return came;
}

static void compaction_cut_at_every_operation_body(void)
{
    int second, stepped;
    for (stepped = 0; stepped < 2; stepped++) /* whole, and in steps of 300 bytes */
        for (second = 0; second < 2; second++) {
            long k;
            int old_bank = 0, new_bank = 0;
            for (k = 0; cut_compaction(k, second, stepped, &old_bank, &new_bank); k++)
                HXREQUIRE(k < 100000);
            hxtests_note("%s compaction%s: %ld cuts; %d mounts kept the old bank, %d the new",
                         second ? "a second" : "a first", stepped ? " in steps" : "", k,
                         old_bank, new_bank);
            HXCHECK(old_bank > 10 && new_bank > 0);
        }
}

HXTEST(compaction_cut_at_every_operation, .timeout_ms = 300000)
{
    test_key = NULL;
    compaction_cut_at_every_operation_body();
}

HXTEST(compaction_cut_at_every_operation_encrypted, .timeout_ms = 300000)
{
    tk_run(compaction_cut_at_every_operation_body);
}

/* A cut-back inside logical block 0 of a committed bank copies the block:
 * the copy must carry the commit word, or the next mount would go back to
 * the older bank. */
HXTEST(a_cut_back_in_block_0_keeps_the_bank_committed)
{
    flash_sim f;
    hxq_storage st;
    hxq_db *db = NULL;
    char want[1 << 14];
    int i;
    flash_init(&f, 1024, 20);
    HXREQUIRE_EQ_INT(open_db(&f, HXQ_CHECKPOINT_NEVER, &st, &db), HXQ_OK);
    for (i = 0; i < 300; i++) /* the first bank: a long log of three keys */
        HXREQUIRE_EQ_INT(hxq_put(db, i % 2 ? "k0" : "k3", 2, "value", 5), HXQ_OK);
    HXREQUIRE_EQ_INT(compact_flash(db, &st), HXQ_OK);
    HXREQUIRE(stats_log(db) < 1024 - 32 - 100); /* all of it in block 0 */
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "k1", 2, "gone", 4), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK); /* cut back, in block 0 */
    HXREQUIRE_EQ_INT(hxq_put(db, "k2", 2, "kept", 4), HXQ_OK);
    /* Go round the bank, so the old copy of block 0 is erased and reused:
     * from then on only the new copy can say the bank is committed. */
    {
        static char v[900];
        int r;
        memset(v, 'x', sizeof v - 1);
        for (r = 0; r < 20; r++) {
            HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
            for (i = 0; i < 4; i++)
                HXREQUIRE_EQ_INT(hxq_put(db, "t", 1, v, sizeof v - 1), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
        }
    }
    strcpy(want, dump(db));
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(open_db(&f, HXQ_CHECKPOINT_NEVER, &st, &db), HXQ_OK);
    HXCHECK_EQ_STR(dump(db), want);
    hxq_close(db);
    HXCHECK_EQ_INT(f.violations, 0);
    flash_free(&f);
}

/* Cut-backs in the second bank reuse its blocks: they are erased there,
 * not in the first bank. */
HXTEST(blocks_reused_in_the_second_bank)
{
    flash_sim f;
    hxq_storage st;
    hxq_db *db = NULL;
    char want[1 << 14];
    static char v[600];
    int round, i;
    memset(v, 'w', sizeof v - 1);
    flash_init(&f, 512, 64);
    HXREQUIRE_EQ_INT(open_db(&f, HXQ_CHECKPOINT_NEVER, &st, &db), HXQ_OK);
    churn(db, 100);
    HXREQUIRE_EQ_INT(compact_flash(db, &st), HXQ_OK); /* now in the second bank */
    strcpy(want, dump(db));
    for (round = 0; round < 100; round++) {
        HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
        for (i = 0; i < 8; i++)
            HXREQUIRE_EQ_INT(hxq_put(db, "t", 1, v, sizeof v - 1), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(open_db(&f, HXQ_CHECKPOINT_NEVER, &st, &db), HXQ_OK);
    HXCHECK_EQ_STR(dump(db), want);
    hxq_close(db);
    HXCHECK_EQ_INT(f.violations, 0);
    { /* the second bank's blocks went round, but those holding its data */
        int went = 0;
        for (i = 32; i < 64; i++)
            went += f.erases[i] > 0;
        hxtests_note("%d of the second bank's 32 blocks erased and reused", went);
        HXCHECK(went >= 24); /* about 7 hold the data and its checkpoint */
    }
    flash_free(&f);
}

/* A block of an older generation in the current bank (a leftover) is not
 * part of it, even as logical block 0 with the highest sequence. */
HXTEST(a_leftover_of_another_generation)
{
    flash_sim f;
    hxq_storage st;
    hxq_db *db = NULL;
    char want[1 << 14];
    uint8_t h[32];
    uint32_t p;
    flash_init(&f, 512, 40);
    HXREQUIRE_EQ_INT(open_db(&f, HXQ_CHECKPOINT_NEVER, &st, &db), HXQ_OK);
    churn(db, 100);
    HXREQUIRE_EQ_INT(compact_flash(db, &st), HXQ_OK); /* second bank, generation 2 */
    strcpy(want, dump(db));
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    for (p = 20; p < 40; p++) /* an erased block of the second bank */
        if (f.mem[(size_t)p * 512] == 0xFF)
            break;
    HXREQUIRE(p < 40);
    memset(h, 0, sizeof h);
    memcpy(h, "HXQF", 4);
    h[4] = 2;
    hxq__put_u32(h + 12, 1); /* generation 1 */
    hxq__put_u64(h + 16, 1u << 30);
    hxq__put_u32(h + 24, hxq__crc32c(0, h, 24));
    memset(h + 28, 0, 4); /* committed, as it once was */
    memcpy(f.mem + (size_t)p * 512, h, sizeof h);
    memset(f.mem + (size_t)p * 512 + 32, 0x00, 64);
    HXREQUIRE_EQ_INT(open_db(&f, HXQ_CHECKPOINT_NEVER, &st, &db), HXQ_OK);
    HXCHECK_EQ_STR(dump(db), want);
    hxq_close(db);
    flash_free(&f);
}

HXTEST(wear_over_compactions)
{
    flash_sim f;
    hxq_storage st;
    hxq_db *db = NULL;
    uint32_t lo = UINT32_MAX, hi = 0, i;
    int round;
    flash_init(&f, 512, 40);
    HXREQUIRE_EQ_INT(open_db(&f, HXQ_CHECKPOINT_NEVER, &st, &db), HXQ_OK);
    for (round = 0; round < 150; round++) {
        churn(db, 120);
        HXREQUIRE_EQ_INT(compact_flash(db, &st), HXQ_OK);
    }
    hxq_close(db);
    for (i = 0; i < 40; i++) {
        if (f.erases[i] < lo)
            lo = f.erases[i];
        if (f.erases[i] > hi)
            hi = f.erases[i];
    }
    hxtests_note("erases per block over 150 compactions: %u to %u", lo, hi);
    HXCHECK(lo > 20);
    HXCHECK(hi <= 2 * lo);
    HXCHECK_EQ_INT(f.violations, 0);
    flash_free(&f);
}

#ifdef HXQ_ENABLE_DOCS
/* Documents on flash: written, indexed, compacted into the other bank,
 * reopened from the new bank's checkpoint; queries give the same. */
static const char *query_ids(hxq_docs *d, const char *text)
{
    static char out[4096];
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id;
    uint32_t idlen;
    size_t at = 0;
    HXREQUIRE_EQ_INT(hxq_query_parse(d, text, strlen(text), &q, NULL, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_open(d, "c", q, &cur), HXQ_OK);
    while (hxq_cursor_next(cur, &id, &idlen, NULL, NULL) == HXQ_OK && at + 16 < sizeof out)
        at += (size_t)sprintf(out + at, "%u,", (unsigned)((const uint8_t *)id)[idlen - 1]);
    out[at] = 0;
    hxq_cursor_close(cur);
    hxq_query_free(q);
    return out;
}

static void documents_on_flash_body(void)
{
    flash_sim f;
    hxq_storage st, next;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    char want[4096];
    uint64_t n = 0;
    int i;
    flash_init(&f, 1024, 120);
    HXREQUIRE_EQ_INT(open_db(&f, 0, &st, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    for (i = 0; i < 400; i++) {
        char j[48];
        sprintf(j, "{\"n\":%d,\"s\":\"%d\"}", (i * 37) % 101, i);
        HXREQUIRE_EQ_INT(hxq_doc_insert_json(d, "c", j, strlen(j), NULL, NULL), HXQ_OK);
        if (i % 3 == 2) {
            uint8_t id[8];
            hxq_doc_id((uint64_t)i, id);
            HXREQUIRE_EQ_INT(hxq_doc_delete(d, "c", id, 8), HXQ_OK);
        }
    }
    strcpy(want, query_ids(d, "n >= 20 and n < 60 order by n desc"));
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_E_BUSY); /* docs attached */
    HXREQUIRE_EQ_INT(hxq_storage_flash_other(&st, &next), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_compact_to(d, &next), HXQ_OK);
    st = next;
    HXCHECK_EQ_STR(query_ids(d, "n >= 20 and n < 60 order by n desc"), want);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(open_db(&f, 0, &st, &db), HXQ_OK);
    {
        hxq_stats s;
        hxq_get_stats(db, &s);
        HXCHECK(s.checkpoint_at > 0); /* the compaction's */
    }
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_coll_info(d, "c", &n), HXQ_OK);
    HXCHECK_EQ_UINT(n, 400 - 133);
    HXCHECK_EQ_STR(query_ids(d, "n >= 20 and n < 60 order by n desc"), want);
    hxq_docs_close(d);
    hxq_close(db);
    HXCHECK_EQ_INT(f.violations, 0);
    flash_free(&f);
}

HXTEST(documents_on_flash)
{
    test_key = NULL;
    documents_on_flash_body();
}

HXTEST(documents_on_flash_encrypted)
{
    tk_run(documents_on_flash_body);
}
#endif

HXTESTS_MAIN()
