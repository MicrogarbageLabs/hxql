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
#include "hxq_internal.h"
#include "test_alloc.h"
#include "flash_sim.h"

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
    ops.block_count = 2;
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
    flash_init(&f, 256, 6); /* 224 bytes a block; one kept free for copies */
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
    o.storage = st;
    o.checkpoint_bytes = ckpt;
    s = hxq_open(NULL, &o, db);
    if (s != HXQ_OK)
        st->close(st->ctx);
    return s;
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

HXTEST(hxql_on_flash, .timeout_ms = 120000)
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

HXTEST(power_cuts_at_every_operation, .timeout_ms = 300000)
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
    for (i = 0; i < 64; i++) {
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
    for (i = 0; i < 64; i++) {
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
    h[4] = 1;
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

HXTESTS_MAIN()
