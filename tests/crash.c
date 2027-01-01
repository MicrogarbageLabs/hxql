/*
 * crash: power cuts, simulated. A storage keeps what the process wrote and
 * how much of it a sync made durable. A crash keeps the durable bytes and
 * mangles the rest as a medium may: cut short, 512-byte blocks lost (zero)
 * while later ones survive, or both. Reopening the image must give the
 * state after some prefix of the writes, at least up to the last sync, and
 * never HXQ_E_CORRUPT; damage to synced bytes must be HXQ_E_CORRUPT. Some
 * trials compact (hxq_compact_to) onto a second medium along the way. Some
 * writes are in transactions: a prefix never ends inside one, a rolled
 * back one never happened, and one still open at the crash must vanish.
 * A shared reader follows the writer, and must always see exactly the
 * state at the last sync; so must one opened on the crashed image.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "test_key.h"
#include "hxq_internal.h"
#ifdef HXQ_ENABLE_DOCS
#include "hxq_doc.h"
#include "hxq_doc_internal.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- a medium that remembers what was synced ------------------------------ */

#define CAP (1 << 20)
#define BLOCK 512

typedef struct
{
    uint8_t *data;
    size_t size;
    size_t durable;   /* bytes a sync has made safe */
    long marker_at;   /* the last marker a sync covered, or -1 */
} medium;

static int m_read(void *ctx, uint64_t at, void *buf, size_t n)
{
    medium *m = (medium *)ctx;
    if (at > m->size || n > m->size - at)
        return -1;
    memcpy(buf, m->data + at, n);
    return 0;
}

static int m_append(void *ctx, const void *buf, size_t n, uint64_t *off)
{
    medium *m = (medium *)ctx;
    if (n > CAP - m->size)
        return -1;
    memcpy(m->data + m->size, buf, n);
    if (off)
        *off = m->size;
    m->size += n;
    return 0;
}

static int m_size(void *ctx, uint64_t *size)
{
    *size = ((medium *)ctx)->size;
    return 0;
}

static int m_sync(void *ctx)
{
    medium *m = (medium *)ctx;
    m->durable = m->size;
    if (m->size >= HXQ_HEADER_SIZE) { /* the file's format: its marker's size */
        uint16_t major = (uint16_t)(m->data[8] | m->data[9] << 8);
        size_t ms = hxq__sync_size(major);
        if (m->size >= HXQ_HEADER_SIZE + ms &&
            hxq__sync_check_m(m->data + m->size - ms, major, m->size - ms, NULL) ==
                HXQ_OK)
            m->marker_at = (long)(m->size - ms);
    }
    return 0;
}

static int m_truncate(void *ctx, uint64_t size)
{
    medium *m = (medium *)ctx;
    if (size > m->size)
        return -1;
    m->size = (size_t)size;
    if (m->durable > m->size) /* a cut into synced bytes is synced at once */
        m->durable = m->size;
    return 0;
}

static void m_close(void *ctx)
{
    (void)ctx; /* the test owns the medium */
}

static hxq_storage storage_of(medium *m)
{
    hxq_storage st;
    st.read = m_read;
    st.append = m_append;
    st.size = m_size;
    st.sync = m_sync;
    st.truncate = m_truncate;
    st.close = m_close;
    st.ctx = m;
    return st;
}

static uint32_t rng;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

/* The medium after a power cut, in `out`: durable bytes kept, the rest
 * cut short and/or with blocks lost. */
static void crash(const medium *m, medium *out)
{
    size_t size = m->size, at;
    int mode = (int)(rnd() % 4);
    memcpy(out->data, m->data, m->size);
    if (mode == 1 || mode == 2) { /* lose blocks of the unsynced part */
        for (at = m->durable; at < size;) {
            size_t end = (at / BLOCK + 1) * BLOCK;
            if (end > size)
                end = size;
            if (rnd() % 2)
                memset(out->data + at, 0, end - at);
            at = end;
        }
    }
    if (mode == 0 || mode == 2) /* cut short */
        size = m->durable + (size > m->durable ? rnd() % (size - m->durable + 1) : 0);
    out->size = size;
    out->durable = size; /* what is on the medium now stays */
    out->marker_at = m->marker_at;
}

/* ---- the model: the writes, replayed to any prefix --------------------------- */

#define NK 12
#define MV 300
#define MAXW 64

typedef struct
{
    int key;
    int del;
    uint32_t len;
    uint8_t v[MV];
} write_op;

typedef struct
{
    int present;
    uint32_t len;
    uint8_t v[MV];
} slot;

static void replay(const write_op *w, int n, slot *s)
{
    int i;
    memset(s, 0, sizeof(slot) * NK);
    for (i = 0; i < n; i++) {
        slot *k = &s[w[i].key];
        k->present = !w[i].del;
        k->len = w[i].len;
        memcpy(k->v, w[i].v, w[i].len);
    }
}

static uint32_t key_of(int i, char *k)
{
    /* every third key is long, so records straddle blocks */
    if (i % 3 == 0) {
        memset(k, 'L', 200);
        k[200] = (char)('a' + i);
        return 201;
    }
    k[0] = 'k';
    k[1] = (char)('a' + i);
    return 2;
}

static int db_matches(hxq_db *db, const slot *s)
{
    static uint8_t buf[MV];
    char k[256];
    uint64_t live = 0;
    int i;
    for (i = 0; i < NK; i++) {
        uint32_t kl = key_of(i, k), n = 0;
        hxq_status st = hxq_get(db, k, kl, buf, sizeof buf, &n);
        if (s[i].present) {
            live++;
            if (st != HXQ_OK || n != s[i].len || memcmp(buf, s[i].v, n) != 0)
                return 0;
        } else if (st != HXQ_NOT_FOUND) {
            return 0;
        }
    }
    return hxq_count(db) == live;
}

/* The whole change feed, replayed into slots: what it says the database
 * holds (keys of the trial only; units must end whole). */
static int feed_state(hxq_db *db, slot *s)
{
    static uint8_t buf[MV];
    hxq_feed *f = NULL;
    hxq_change c;
    hxq_status st;
    int last = 1;
    memset(s, 0, sizeof(slot) * NK);
    if (hxq_feed_open(db, NULL, &f) != HXQ_OK)
        return 0;
    while ((st = hxq_feed_next(f, &c)) == HXQ_OK) {
        char k[256];
        int i;
        last = c.last;
        for (i = 0; i < NK; i++) {
            uint32_t kl = key_of(i, k), n = 0;
            if (kl != c.klen || memcmp(k, c.key, kl) != 0)
                continue;
            s[i].present = c.op == HXQ_CHANGE_PUT;
            s[i].len = 0;
            if (s[i].present) {
                if (hxq_feed_value(f, buf, sizeof buf, &n) != HXQ_OK)
                    st = HXQ_E_CORRUPT;
                s[i].len = n;
                memcpy(s[i].v, buf, n);
            }
            break;
        }
        if (st != HXQ_OK)
            break;
    }
    hxq_feed_close(f);
    return st == HXQ_NOT_FOUND && last;
}

static int slots_equal(const slot *a, const slot *b)
{
    int i;
    for (i = 0; i < NK; i++)
        if (a[i].present != b[i].present ||
            (a[i].present && (a[i].len != b[i].len || memcmp(a[i].v, b[i].v, a[i].len) != 0)))
            return 0;
    return 1;
}

static slot fed[NK];
static int feed_checks;

/* ---- one trial -------------------------------------------------------------- */

static medium live_m, alt_m, crashed_m, hurt_m;
static int compactions, txn_commits, txn_rollbacks, txn_open_at_crash;
static int inc_compactions; /* of them, done in steps */
static int inc_open_at_crash; /* power cuts in the middle of one */
static int compressed_trials;  /* with compress_min: format 5.0 */
static int compressed_stored;  /* ... that stored compressed values */
static int reader_checks, damage_before_checkpoint, checkpoints;

/* A shared reader on medium m. */
static hxq_db *open_reader(medium *m, hxq_storage *st)
{
    hxq_options o;
    hxq_db *rd = NULL;
    *st = storage_of(m);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = st;
    o.flags = HXQ_OPEN_SHARED;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &rd), HXQ_OK);
    return rd;
}
static uint8_t *hurt_buf;
static write_op writes[MAXW];
static char allowed[MAXW + 1]; /* a prefix of this many writes may be the state */

/* Random writes and syncs; then a crash; then reopen and check that the
 * state is some prefix of the writes, at least up to the last sync. */
static void trial(uint32_t seed, int *matched_some_unsynced, int *damaged)
{
    hxq_storage st;
    hxq_options o;
    hxq_db *db = NULL;
    static slot model[NK];
    char k[256];
    int nw = 0, synced = 0, steps, i, j, sync_writes, found = -1;
    int in_txn = 0, txn_from = 0;
    hxq_db *rd;
    hxq_storage rst;
    medium *cur, *inc_next = NULL; /* inc_next: an incremental compaction's copy */
    int readonly, compressing;

    rng = seed;
    live_m.size = live_m.durable = 0;
    live_m.marker_at = -1;
    cur = &live_m;
    sync_writes = rnd() % 4 == 0;
    compressing = rnd() % 3 == 0; /* format 5.0: values stored compressed */
    st = storage_of(&live_m);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    o.flags = sync_writes ? HXQ_OPEN_SYNC_WRITES : 0;
    o.compress_min = compressing ? 32 : 0;
    if (compressing)
        compressed_trials++;
    if (rnd() % 3 == 0)
        o.checkpoint_bytes = 1; /* a checkpoint at nearly every sync */
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    rd = open_reader(cur, &rst);

    allowed[0] = 1;
    steps = 1 + (int)(rnd() % 40);
    for (i = 0; i < steps && nw < MAXW; i++) {
        uint32_t r = rnd() % 10, t = rnd() % 8;
        write_op *w = &writes[nw];
        if (t == 0 && !in_txn) {
            HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
            in_txn = 1;
            txn_from = nw;
            continue;
        }
        if (t == 0 && in_txn) {
            HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
            in_txn = 0;
            allowed[nw] = 1;
            if (sync_writes)
                synced = nw;
            txn_commits++;
            continue;
        }
        if (t == 1 && in_txn && rnd() % 2) {
            HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
            in_txn = 0;
            nw = txn_from; /* they never happened */
            txn_rollbacks++;
            continue;
        }
        if (inc_next && t >= 5) { /* a step of the compaction in progress */
            int done = 0;
            hxq_status cs = hxq_compact_step(db, 1 + rnd() % 400, &done);
            if (in_txn) {
                HXREQUIRE_EQ_INT(cs, HXQ_E_BUSY);
                continue;
            }
            HXREQUIRE_EQ_INT(cs, HXQ_OK);
            if (done) {
                cur = inc_next;
                inc_next = NULL;
                hxq_close(rd);
                rd = open_reader(cur, &rst);
                synced = nw; /* the copy is synced, with every write so far */
                compactions++;
                inc_compactions++;
            }
            continue;
        }
        if (r < 2 && in_txn) { /* no syncs or compactions inside one */
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_E_BUSY);
            continue;
        }
        if (r == 0 && rnd() % 4 == 0 && !inc_next) {
            /* compact onto the other medium, which the handle then uses:
             * at once, or in steps between the writes that follow */
            medium *next = cur == &live_m ? &alt_m : &live_m;
            hxq_storage dst;
            next->size = next->durable = 0;
            next->marker_at = -1;
            dst = storage_of(next);
            if (rnd() % 2) {
                HXREQUIRE_EQ_INT(hxq_compact_begin_to(db, &dst), HXQ_OK);
                inc_next = next;
                continue;
            }
            HXREQUIRE_EQ_INT(hxq_compact_to(db, &dst), HXQ_OK);
            cur = next;
            hxq_close(rd); /* a custom storage: no path to follow */
            rd = open_reader(cur, &rst);
            synced = nw; /* a compaction's log is synced */
            compactions++;
            continue;
        }
        if (r < 2) {
            if (rnd() % 3 == 0) {
                HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK); /* synced too */
                checkpoints++;
            } else {
                HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
            }
            synced = nw;
            continue;
        }
        w->key = (int)(rnd() % NK);
        if (r < 4) {
            hxq_status s;
            uint32_t kl = key_of(w->key, k);
            replay(writes, nw, model);
            s = hxq_delete(db, k, kl);
            HXREQUIRE_EQ_INT(s, model[w->key].present ? HXQ_OK : HXQ_NOT_FOUND);
            if (s != HXQ_OK)
                continue;
            w->del = 1;
            w->len = 0;
        } else {
            uint32_t kl = key_of(w->key, k);
            w->del = 0;
            w->len = rnd() % (MV + 1);
            if (compressing && rnd() % 2) { /* one that compresses */
                uint8_t a = (uint8_t)rnd(), b = (uint8_t)rnd();
                for (j = 0; j < (int)w->len; j++)
                    w->v[j] = j % 5 == 4 ? b : a;
            } else {
                for (j = 0; j < (int)w->len; j++)
                    w->v[j] = (uint8_t)rnd();
            }
            HXREQUIRE_EQ_INT(hxq_put(db, k, kl, w->v, w->len), HXQ_OK);
        }
        nw++;
        allowed[nw] = !in_txn;
        if (sync_writes && !in_txn)
            synced = nw;
        if (rnd() % 3 == 0) { /* the reader: exactly the last sync */
            HXREQUIRE_EQ_INT(hxq_refresh(rd), HXQ_OK);
            replay(writes, synced, model);
            HXREQUIRE(db_matches(rd, model));
            reader_checks++;
        }
    }
    hxq_close(rd);
    if (in_txn && nw > txn_from)
        txn_open_at_crash++;
    if (inc_next)
        inc_open_at_crash++;
    {
        hxq_stats cst;
        if (hxq_get_stats(db, &cst) == HXQ_OK && cst.compress_in > 0)
            compressed_stored++; /* it did store values compressed */
    }

    /* The power goes: the image as it stands, then free the handle (its
     * close writes to the live medium, which no longer matters). */
    crash(cur, &crashed_m);
    hxq_close(db);

    /* Damage to synced bytes (any byte before the last synced marker) is
     * refused, on a copy of the image. */
    if (crashed_m.marker_at > 0) {
        size_t at = rnd() % (size_t)crashed_m.marker_at;
        hurt_m = crashed_m;
        hurt_m.data = hurt_buf;
        memcpy(hurt_m.data, crashed_m.data, crashed_m.size);
        hurt_m.data[at] ^= (uint8_t)(1u << (rnd() % 8));
        st = storage_of(&hurt_m);
        hxq_options_init(&o);
        o.crypto = test_key;
        o.storage = &st;
        o.flags = HXQ_OPEN_READONLY | HXQ_OPEN_CHECK_ALL;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_E_CORRUPT);
        (*damaged)++;
        /* An open from the checkpoint the last marker names reads only
         * that checkpoint and what follows: damage there (or in the
         * header) is refused too; before it, it is left to the reads. */
        {
            const uint8_t *mk = crashed_m.data + crashed_m.marker_at;
            uint64_t ck = crashed_m.data[8] >= 4 ? hxq__get_u64(mk + 36) : 0;
            hxq_status fs;
            o.flags = HXQ_OPEN_READONLY;
            fs = hxq_open(NULL, &o, &db);
            if (at < HXQ_HEADER_SIZE || (uint64_t)at >= ck) {
                HXREQUIRE_EQ_INT(fs, HXQ_E_CORRUPT);
            } else {
                HXREQUIRE(fs == HXQ_OK || fs == HXQ_E_CORRUPT);
                if (fs == HXQ_OK) {
                    hxq_close(db);
                    damage_before_checkpoint++;
                }
            }
        }
    }

    /* Before any writer recovers it, a shared reader sees the last sync,
     * and its change feed replays to exactly that. */
    rd = open_reader(&crashed_m, &rst);
    replay(writes, synced, model);
    HXREQUIRE(db_matches(rd, model));
    HXREQUIRE(feed_state(rd, fed));
    HXREQUIRE(slots_equal(fed, model));
    hxq_close(rd);

    readonly = (int)(rnd() % 2);
    st = storage_of(&crashed_m);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    o.flags = readonly ? HXQ_OPEN_READONLY : 0;
    if (rnd() % 3 == 0) /* every record read: the synced end from the markers it meets */
        o.flags |= HXQ_OPEN_CHECK_ALL;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    for (j = nw; j >= synced; j--) {
        if (!allowed[j])
            continue;
        replay(writes, j, model);
        if (db_matches(db, model)) {
            found = j;
            break;
        }
    }
    if (found < 0)
        hxtests_note("seed %u: no prefix in [%d, %d] matches", seed, synced, nw);
    HXREQUIRE(found >= 0);
    if (found > synced)
        *matched_some_unsynced = 1;
    /* The reopened writer's feed: the last sync's state, never a write the
     * reopen dropped (nor one it kept that no sync covered). */
    replay(writes, synced, model);
    HXREQUIRE(feed_state(db, fed));
    HXREQUIRE(slots_equal(fed, model));
    feed_checks++;

    if (!readonly) { /* the recovered log takes new writes, and keeps them */
        replay(writes, found, model);
        HXREQUIRE_EQ_INT(hxq_put(db, "after", 5, "crash", 5), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_exists(db, "after", 5), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_delete(db, "after", 5), HXQ_OK);
        HXREQUIRE(db_matches(db, model));
    }
    hxq_close(db);

}

HXTEST(power_cuts_lose_only_unsynced_writes, .timeout_ms = 120000)
{
    uint32_t seed;
    int unsynced_kept = 0, damaged = 0;
    live_m.data = (uint8_t *)malloc(CAP);
    alt_m.data = (uint8_t *)malloc(CAP);
    crashed_m.data = (uint8_t *)malloc(CAP);
    hurt_buf = (uint8_t *)malloc(CAP);
    HXREQUIRE(live_m.data && alt_m.data && crashed_m.data && hurt_buf);
    for (seed = 1; seed <= 3000; seed++)
        trial(seed * 2654435761u, &unsynced_kept, &damaged);
    /* Some crashes kept writes no sync had covered (they were not dropped
     * just for being unsynced), and many damaged synced bytes. */
    HXCHECK(unsynced_kept);
    HXCHECK(damaged > 1000);
    hxtests_note("%d of 3000 crashes also damaged synced bytes", damaged);
    hxtests_note("%d compactions along the way, %d of them in steps", compactions,
                 inc_compactions);
    HXCHECK(compactions > 100);
    HXCHECK(inc_compactions > 30);
    hxtests_note("%d power cuts in the middle of a compaction in steps", inc_open_at_crash);
    hxtests_note("%d trials compressing values (format 5.0)", compressed_trials);
    HXCHECK(compressed_trials > 800);
    hxtests_note("%d of them stored compressed values", compressed_stored);
    HXCHECK(compressed_stored > 500);
    HXCHECK(inc_open_at_crash > 30);
    hxtests_note("transactions: %d committed, %d rolled back, %d open at the crash",
                 txn_commits, txn_rollbacks, txn_open_at_crash);
    HXCHECK(txn_commits > 300 && txn_rollbacks > 100 && txn_open_at_crash > 100);
    hxtests_note("%d checks of a shared reader along the way", reader_checks);
    hxtests_note("%d damaged images opened from a checkpoint after the damage",
                 damage_before_checkpoint);
    hxtests_note("%d checkpoints asked for", checkpoints);
    hxtests_note("%d change feeds replayed after a crash", feed_checks);
    HXCHECK(feed_checks >= 3000);
    HXCHECK(checkpoints > 1000);
    HXCHECK(reader_checks > 5000);
    free(live_m.data);
    free(alt_m.data);
    free(crashed_m.data);
    free(hurt_buf);
}

/* ---- encrypted databases through power cuts (milestone 59) ---------------------------- */

static int crash_rand(void *ctx, void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    (void)ctx;
    while (n--)
        *p++ = (uint8_t)rnd();
    return 0;
}

static int enc_trials_encrypted_late, enc_cut_mid_compaction, enc_damaged, enc_kept_unsynced;

/*
 * As trial, without readers and feeds (not yet encrypted: milestone 60):
 * writes, transactions, syncs and checkpoints on an encrypted database, or
 * on a plain one that a compaction encrypts along the way (at once, or in
 * steps); then the power goes. Reopened with the key the image needs, it
 * is some prefix of the writes from the last sync on; damage to synced
 * bytes is refused.
 */
static void enc_trial(uint32_t seed)
{
    hxq_storage st;
    hxq_options o;
    hxq_db *db = NULL;
    static slot model[NK];
    hxq_crypto key = { { 0 }, NULL, NULL, { 0 } };
    char k[256];
    int nw = 0, synced = 0, steps, i, j, found = -1, in_txn = 0, txn_from = 0;
    int enc_cur, enc_next = 0, readonly;
    medium *cur, *inc_next = NULL;

    rng = seed;
    for (i = 0; i < 32; i++)
        key.key[i] = (uint8_t)(seed >> (i % 4 * 8)) ^ (uint8_t)i;
    key.random = crash_rand;
    key.random_ctx = NULL;
    live_m.size = live_m.durable = 0;
    live_m.marker_at = -1;
    cur = &live_m;
    enc_cur = rnd() % 4 != 0; /* else plain, encrypted by a compaction later */
    st = storage_of(&live_m);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    o.crypto = enc_cur ? &key : NULL;
    o.compress_min = rnd() % 3 == 0 ? 32 : 0;
    if (rnd() % 3 == 0)
        o.checkpoint_bytes = 1;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    allowed[0] = 1;
    steps = 1 + (int)(rnd() % 40);
    for (i = 0; i < steps && nw < MAXW; i++) {
        uint32_t r = rnd() % 10, t = rnd() % 8;
        write_op *w = &writes[nw];
        if (t == 0 && !in_txn) {
            HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
            in_txn = 1;
            txn_from = nw;
            continue;
        }
        if (t == 0 && in_txn) {
            HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
            in_txn = 0;
            allowed[nw] = 1;
            continue;
        }
        if (t == 1 && in_txn && rnd() % 2) {
            HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
            in_txn = 0;
            nw = txn_from;
            continue;
        }
        if (inc_next && t >= 5 && !in_txn) {
            int done = 0;
            HXREQUIRE_EQ_INT(hxq_compact_step(db, 1 + rnd() % 400, &done), HXQ_OK);
            if (done) {
                cur = inc_next;
                inc_next = NULL;
                enc_cur = enc_next;
                synced = nw;
            }
            continue;
        }
        if (r < 2 && in_txn)
            continue;
        if (r == 0 && rnd() % 3 == 0 && !inc_next) { /* a compaction (encrypting a plain one) */
            medium *next = cur == &live_m ? &alt_m : &live_m;
            hxq_storage dst;
            next->size = next->durable = 0;
            next->marker_at = -1;
            dst = storage_of(next);
            enc_next = enc_cur;
            if (!enc_cur) {
                HXREQUIRE_EQ_INT(hxq_compact_crypto(db, &key), HXQ_OK);
                enc_next = 1;
                enc_trials_encrypted_late++;
            }
            if (rnd() % 2) {
                HXREQUIRE_EQ_INT(hxq_compact_begin_to(db, &dst), HXQ_OK);
                inc_next = next;
                continue;
            }
            HXREQUIRE_EQ_INT(hxq_compact_to(db, &dst), HXQ_OK);
            cur = next;
            enc_cur = enc_next;
            synced = nw;
            continue;
        }
        if (r < 2) {
            if (rnd() % 3 == 0)
                HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
            else
                HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
            synced = nw;
            continue;
        }
        w->key = (int)(rnd() % NK);
        if (r < 4) {
            hxq_status s;
            uint32_t kl = key_of(w->key, k);
            replay(writes, nw, model);
            s = hxq_delete(db, k, kl);
            HXREQUIRE_EQ_INT(s, model[w->key].present ? HXQ_OK : HXQ_NOT_FOUND);
            if (s != HXQ_OK)
                continue;
            w->del = 1;
            w->len = 0;
        } else {
            uint32_t kl = key_of(w->key, k);
            w->del = 0;
            w->len = rnd() % (MV + 1);
            for (j = 0; j < (int)w->len; j++)
                w->v[j] = rnd() % 2 ? (uint8_t)rnd() : (uint8_t)'a';
            HXREQUIRE_EQ_INT(hxq_put(db, k, kl, w->v, w->len), HXQ_OK);
        }
        nw++;
        allowed[nw] = !in_txn;
    }
    if (inc_next)
        enc_cut_mid_compaction++;
    crash(cur, &crashed_m);
    hxq_close(db);

    /* synced bytes damaged: refused (the key record's damage too) */
    if (crashed_m.marker_at > 0) {
        size_t at = rnd() % (size_t)crashed_m.marker_at;
        hurt_m = crashed_m;
        hurt_m.data = hurt_buf;
        memcpy(hurt_m.data, crashed_m.data, crashed_m.size);
        hurt_m.data[at] ^= (uint8_t)(1u << (rnd() % 8));
        st = storage_of(&hurt_m);
        hxq_options_init(&o);
        o.crypto = test_key;
        o.storage = &st;
        o.crypto = enc_cur ? &key : NULL;
        o.flags = HXQ_OPEN_READONLY | HXQ_OPEN_CHECK_ALL;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_E_CORRUPT);
        enc_damaged++;
    }

    readonly = (int)(rnd() % 2);
    st = storage_of(&crashed_m);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    o.crypto = enc_cur ? &key : NULL;
    o.flags = (readonly ? HXQ_OPEN_READONLY : 0) | (rnd() % 3 == 0 ? HXQ_OPEN_CHECK_ALL : 0);
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq__db_major(db) >= HXQ_FORMAT_ENCRYPTED, enc_cur);
    for (j = nw; j >= synced; j--) {
        if (!allowed[j])
            continue;
        replay(writes, j, model);
        if (db_matches(db, model)) {
            found = j;
            break;
        }
    }
    if (found < 0)
        hxtests_note("seed %u: no prefix in [%d, %d] matches", seed, synced, nw);
    HXREQUIRE(found >= 0);
    enc_kept_unsynced += found > synced;
    if (!readonly) {
        HXREQUIRE_EQ_INT(hxq_put(db, "after", 5, "crash", 5), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_exists(db, "after", 5), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_delete(db, "after", 5), HXQ_OK);
        HXREQUIRE(db_matches(db, model));
    }
    hxq_close(db);
}

HXTEST(encrypted_through_power_cuts, .timeout_ms = 120000)
{
    uint32_t seed;
    live_m.data = (uint8_t *)malloc(CAP);
    alt_m.data = (uint8_t *)malloc(CAP);
    crashed_m.data = (uint8_t *)malloc(CAP);
    hurt_buf = (uint8_t *)malloc(CAP);
    HXREQUIRE(live_m.data && alt_m.data && crashed_m.data && hurt_buf);
    for (seed = 1; seed <= 2000; seed++)
        enc_trial(seed * 2246822519u);
    hxtests_note("2000 power cuts on encrypted databases: %d with damage to synced bytes, "
                 "%d keeping writes no sync covered",
                 enc_damaged, enc_kept_unsynced);
    hxtests_note("%d plain databases encrypted by a compaction, %d cut in the middle of a "
                 "compaction in steps",
                 enc_trials_encrypted_late, enc_cut_mid_compaction);
    HXCHECK(enc_damaged > 500 && enc_kept_unsynced > 0);
    HXCHECK(enc_trials_encrypted_late > 100 && enc_cut_mid_compaction > 20);
    free(live_m.data);
    free(alt_m.data);
    free(crashed_m.data);
    free(hurt_buf);
}

#ifdef HXQ_ENABLE_DOCS
/* ---- documents through power cuts ---------------------------------------------------- */

#define DOC_IDS 8
#define DOC_MAXW 48

typedef struct
{
    int coll, id, del; /* id < DOC_IDS: "i<id>"; else number id id-DOC_IDS+1 */
    char json[48];
    uint64_t exp; /* expires at (milestone 47; the clock stands at DOC_NOW) */
} doc_write;

#define DOC_NOW 1000
static int doc_expiring; /* writes of expiring documents */

static uint64_t doc_clock(void *ctx)
{
    (void)ctx;
    return DOC_NOW;
}

static doc_write dw[DOC_MAXW];
static char dallowed[DOC_MAXW + 1]; /* prefixes that end outside a transaction */
static int dtxn_commits, dtxn_rollbacks, dtxn_open, doc_checkpoints, doc_from_ckpt;
static int doc_compactions, doc_compaction_cut; /* in steps; cut in the middle */
static int doc_kept, doc_loaded, doc_loaded_compacted; /* indexes (milestone 45) */
#define IX12 "n % 10, length(pad) where n < 900" /* (12.0, milestone 65) */
static int doc_expr_loaded;
static int doc_converted, doc_converted_cut, doc_wide_loaded; /* to 10.0 (milestones 53, 56) */
static int doc_multi_loaded; /* multikey indexes loaded after a cut (milestone 56) */
static const char *const dcoll[2] = { "c", "cc" };

/* The state after the first n writes: json[coll][id], "" if absent. */
static void doc_replay(int n, char json[2][DOC_IDS + DOC_MAXW][48])
{
    int i;
    memset(json, 0, sizeof(char[2][DOC_IDS + DOC_MAXW][48]));
    for (i = 0; i < n; i++) {
        if (dw[i].del || (dw[i].exp && dw[i].exp <= DOC_NOW)) /* (expired: hidden) */
            json[dw[i].coll][dw[i].id][0] = 0;
        else
            memcpy(json[dw[i].coll][dw[i].id], dw[i].json, 48);
    }
}

static void doc_id(int id, char *buf, uint32_t *len)
{
    if (id < DOC_IDS) {
        buf[0] = 'i';
        buf[1] = (char)('0' + id);
        *len = 2;
    } else {
        hxq_doc_id((uint64_t)(id - DOC_IDS + 1), (uint8_t *)buf);
        *len = 8;
    }
}

static int docs_match(hxq_docs *d, char json[2][DOC_IDS + DOC_MAXW][48])
{
    int c, id;
    for (c = 0; c < 2; c++)
        for (id = 0; id < DOC_IDS + DOC_MAXW; id++) {
            char key[8], *j = NULL;
            uint32_t kl;
            hxq_status s;
            int same;
            doc_id(id, key, &kl);
            s = hxq_doc_get_json(d, dcoll[c], key, kl, &j, NULL);
            same = json[c][id][0] ? s == HXQ_OK && strcmp(j, json[c][id]) == 0
                                  : s == HXQ_NOT_FOUND;
            hxq_doc_free(d, j);
            if (!same)
                return 0;
        }
    return 1;
}

/* Run `text` over collection c, and drain it: the number of results. */
static int run_ql(hxq_docs *d, const char *text, uint8_t ids[][8], uint32_t *lens, int max)
{
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id;
    uint32_t idlen;
    int n = 0;
    HXREQUIRE_EQ_INT(hxq_query_parse(d, text, strlen(text), &q, NULL, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_open(d, "c", q, &cur), HXQ_OK);
    while (hxq_cursor_next(cur, &id, &idlen, NULL, NULL) == HXQ_OK) {
        if (n < max && ids) {
            memcpy(ids[n], id, idlen);
            lens[n] = idlen;
        }
        n++;
    }
    hxq_cursor_close(cur);
    hxq_query_free(q);
    return n;
}

typedef struct
{
    unsigned n;
    char id[8];
    uint32_t len;
} doc_order;

static int doc_order_cmp(const void *pa, const void *pb)
{
    const doc_order *a = (const doc_order *)pa, *b = (const doc_order *)pb;
    int c;
    if (a->n != b->n)
        return a->n < b->n ? -1 : 1;
    c = memcmp(a->id, b->id, a->len < b->len ? a->len : b->len);
    if (c)
        return c;
    return a->len < b->len ? -1 : a->len > b->len;
}

/* The index on c's n gives c's documents of the model in order. */
static int index_order_matches(hxq_docs *d, char json[2][DOC_IDS + DOC_MAXW][48])
{
    static uint8_t ids[DOC_IDS + DOC_MAXW][8];
    static uint32_t lens[DOC_IDS + DOC_MAXW];
    doc_order want[DOC_IDS + DOC_MAXW];
    int id, n = 0, got, k, mode = -1;
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    for (id = 0; id < DOC_IDS + DOC_MAXW; id++) {
        if (!json[0][id][0])
            continue;
        sscanf(json[0][id], "{\"n\":%u", &want[n].n);
        doc_id(id, want[n].id, &want[n].len);
        n++;
    }
    qsort(want, (size_t)n, sizeof *want, doc_order_cmp);
    got = run_ql(d, "order by n", ids, lens, DOC_IDS + DOC_MAXW);
    if (got != n)
        return 0;
    for (k = 0; k < n; k++)
        if (lens[k] != want[k].len || memcmp(ids[k], want[k].id, lens[k]) != 0)
            return 0;
    /* and it was the index that gave them */
    HXREQUIRE_EQ_INT(hxq_query_parse(d, "order by n", 10, &q, NULL, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_open(d, "c", q, &cur), HXQ_OK);
    if (hxq__cursor_plan(cur, &mode, NULL) == NULL)
        mode = -1;
    hxq_cursor_close(cur);
    hxq_query_free(q);
    return mode == 2;
}

static void doc_trial(uint32_t seed)
{
    static char model[2][DOC_IDS + DOC_MAXW][48];
    hxq_storage st;
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    int nw = 0, synced = 0, steps, i, j, found = -1;
    int in_txn = 0, txn_from = 0, compacted = 0;
    int expiring = seed % 3 == 2; /* documents may expire: a clock, 8.0 */
    /* wide: made below 9.0, opened with HXQ_OPEN_COMPOUND_INDEXES; its
     * first compaction converts it to 10.0, then an index of two paths
     * and a multikey one are declared (they are saved as 7.0's are); its
     * documents have an array t */
    int wide = (seed >> 9) % 4 == 0 && !test_key, converted = 0; /* (11.0 has 10.0's) */
    int newest = (seed >> 11) % 2 && (wide || test_key); /* to 12.0, and an index on an
                                                            expression, of part of it */
    int saving = seed % 2 || expiring || wide || test_key; /* (8.0 and 11.0 are 7.0 and more) */
    uint64_t next[2] = { 1, 1 }, next_saved[2] = { 1, 1 };
    medium *cur = &live_m, *inc = NULL; /* inc: a compaction in steps' copy */

    rng = seed;
    live_m.size = live_m.durable = 0;
    live_m.marker_at = -1;
    st = storage_of(&live_m);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    if (rnd() % 2)
        o.checkpoint_bytes = 1; /* a checkpoint, with the collections, at
                                   nearly every sync */
    if (seed % 2)
        o.flags = HXQ_OPEN_SAVE_INDEXES; /* (7.0: checkpoints save "n" too) */
    if (expiring)
        o.clock = doc_clock;
    if (wide) { /* the file first, as it is made without the flag */
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        o.flags |= HXQ_OPEN_COMPOUND_INDEXES;
    }
    o.format = newest ? 12 : 0;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    if (wide) { /* not yet */
        HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n, pad"), HXQ_E_FORMAT);
        HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "t[*]"), HXQ_E_FORMAT);
    }
    if (test_key) { /* 11.0 has them from the start */
        HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n, pad"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "t[*]"), HXQ_OK);
        if (newest)
            HXREQUIRE_EQ_INT(hxq_index_create(d, "c", IX12), HXQ_OK);
    }
    if (saving) { /* built now, so that it is kept up to date and saved */
        hxq_query *q = NULL;
        hxq_cursor *qc = NULL;
        HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_order(q, "n", 0), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_open(d, "c", q, &qc), HXQ_OK);
        hxq_cursor_close(qc);
        HXREQUIRE_EQ_INT(hxq_query_free(q), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    dallowed[0] = 1;
    steps = 1 + (int)(rnd() % 40);
    for (i = 0; i < steps && nw < DOC_MAXW; i++) {
        uint32_t r = rnd() % 10, t = rnd() % 8;
        doc_write *w = &dw[nw];
        char key[8];
        uint32_t kl;
        if (t == 0 && !in_txn) {
            HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
            in_txn = 1;
            txn_from = nw;
            memcpy(next_saved, next, sizeof next);
            continue;
        }
        if (t == 0 && in_txn) {
            HXREQUIRE_EQ_INT(hxq_docs_commit(d), HXQ_OK);
            in_txn = 0;
            dallowed[nw] = 1;
            dtxn_commits++;
            continue;
        }
        if (t == 1 && in_txn && rnd() % 2) {
            HXREQUIRE_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
            in_txn = 0;
            nw = txn_from; /* they never happened, and their number ids */
            memcpy(next, next_saved, sizeof next); /* are handed out again */
            doc_replay(nw, model);
            HXCHECK(docs_match(d, model));
            HXCHECK(index_order_matches(d, model));
            dtxn_rollbacks++;
            continue;
        }
        if (inc && t >= 6) { /* a step of the documents' compaction */
            int done = 0;
            uint32_t before = 0;
            hxq_status cs;
            HXREQUIRE_EQ_INT(hxq_index_state(d, "c", 0, &before, NULL), HXQ_OK);
            cs = hxq_docs_compact_step(d, 1 + rnd() % 400, &done);
            if (in_txn) {
                HXREQUIRE_EQ_INT(cs, HXQ_E_BUSY);
                continue;
            }
            HXREQUIRE_EQ_INT(cs, HXQ_OK);
            if (done) {
                uint32_t flags = 0;
                cur = inc;
                inc = NULL;
                synced = nw; /* the copy is synced, with every write so far */
                doc_compactions++;
                compacted = 1;
                /* a built index is kept (7.0), mapped into the copy */
                HXREQUIRE_EQ_INT(hxq_index_state(d, "c", 0, &flags, NULL), HXQ_OK);
                if (saving && before) {
                    HXCHECK_EQ_UINT(flags, HXQ_INDEX_BUILT);
                    HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
                    doc_kept++;
                } else {
                    HXCHECK_EQ_UINT(flags, 0);
                }
                if (wide && !converted) { /* 10.0 now: two paths, and [*] */
                    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n, pad"), HXQ_OK);
                    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "t[*]"), HXQ_OK);
                    if (newest)
                        HXREQUIRE_EQ_INT(hxq_index_create(d, "c", IX12), HXQ_OK);
                    HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
                    converted = 1;
                    doc_converted++;
                }
            }
            continue;
        }
        if (r == 9 && !in_txn && !inc && rnd() % 3 == 0) {
            hxq_storage dst;
            inc = cur == &live_m ? &alt_m : &live_m;
            inc->size = inc->durable = 0;
            inc->marker_at = -1;
            dst = storage_of(inc);
            HXREQUIRE_EQ_INT(hxq_docs_compact_begin_to(d, &dst), HXQ_OK);
            continue;
        }
        if (r < 2 && in_txn) {
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_E_BUSY);
            continue;
        }
        if (r < 2) {
            if (rnd() % 3 == 0) {
                HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
                doc_checkpoints++;
            } else {
                HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
            }
            synced = nw;
            continue;
        }
        if (i == steps / 2) /* builds the index: later writes keep it */
            run_ql(d, "n > 500", NULL, NULL, 0);
        w->coll = (int)(rnd() % 2);
        w->del = 0;
        w->exp = expiring && rnd() % 2 ? (rnd() % 2 ? DOC_NOW / 2 : 2 * DOC_NOW) : 0;
        {
            uint32_t n = rnd() % 1000;
            int padw = (int)(rnd() % 20);
            if (wide) /* (two values, sometimes equal: one entry; canonical order) */
                snprintf(w->json, sizeof w->json, "{\"n\":%u,\"t\":[%u,%u],\"pad\":\"%0*d\"}",
                         n, n % 10, n % 7, padw, 0);
            else
                snprintf(w->json, sizeof w->json, "{\"n\":%u,\"pad\":\"%0*d\"}", n, padw, 0);
        }
        if (r < 4) { /* delete one that may or may not be there */
            w->id = (int)(rnd() % DOC_IDS);
            doc_id(w->id, key, &kl);
            if (hxq_doc_delete(d, dcoll[w->coll], key, kl) != HXQ_OK)
                continue;
            w->del = 1;
        } else if (r < 6) {
            uint64_t got = 0;
            HXREQUIRE_EQ_INT(hxq_doc_insert_json_expiring(d, dcoll[w->coll], w->json,
                                                          strlen(w->json), w->exp, &got, NULL),
                             HXQ_OK);
            doc_expiring += w->exp != 0;
            HXREQUIRE_EQ_UINT(got, next[w->coll]);
            w->id = DOC_IDS + (int)(next[w->coll]++ - 1);
        } else {
            w->id = (int)(rnd() % DOC_IDS);
            doc_id(w->id, key, &kl);
            HXREQUIRE_EQ_INT(hxq_doc_put_json_expiring(d, dcoll[w->coll], key, kl, w->json,
                                                       strlen(w->json), w->exp, NULL),
                             HXQ_OK);
            doc_expiring += w->exp != 0;
        }
        nw++;
        dallowed[nw] = !in_txn;
    }
    if (in_txn && nw > txn_from)
        dtxn_open++;
    if (inc)
        doc_compaction_cut++;
    if (inc && wide && !converted)
        doc_converted_cut++; /* cut while converting */
    crash(cur, &crashed_m);
    hxq_docs_close(d);
    hxq_close(db);

    st = storage_of(&crashed_m);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    o.flags = rnd() % 2 ? HXQ_OPEN_READONLY : 0;
    if (expiring)
        o.clock = doc_clock;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    {
        uint64_t so;
        uint32_t sl;
        doc_from_ckpt += hxq__db_section(db, &so, &sl);
    }
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    for (j = nw; j >= synced; j--) {
        if (!dallowed[j])
            continue;
        doc_replay(j, model);
        if (docs_match(d, model)) {
            found = j;
            break;
        }
    }
    if (found < 0)
        hxtests_note("seed %u: no prefix in [%d, %d] matches", seed, synced, nw);
    HXREQUIRE(found >= 0);
    {
        const char *p = NULL;
        uint32_t flags = 0, k;
        HXCHECK_EQ_INT(hxq_index_at(d, "c", 0, &p), HXQ_OK);
        HXCHECK(p && strcmp(p, "n") == 0);
        HXCHECK_EQ_INT(hxq_index_state(d, "c", 0, &flags, NULL), HXQ_OK);
        if (flags & HXQ_INDEX_LOADED) { /* from the checkpoint: as built */
            HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
            doc_loaded++;
            doc_loaded_compacted += compacted;
        }
        for (k = 1; hxq_index_state(d, "c", k, &flags, NULL) == HXQ_OK; k++) {
            HXCHECK((wide && converted) || test_key); /* (only declared then) */
            if (flags & HXQ_INDEX_LOADED) {
                HXCHECK_EQ_INT(hxq_index_check(d, "c", k), HXQ_OK);
                doc_wide_loaded++;
                doc_multi_loaded += k == 2;
                doc_expr_loaded += k == 3;
            }
        }
        if (wide) { /* 10.0 once the conversion's copy took over */
            hxq_stats stt;
            HXREQUIRE_EQ_INT(hxq_get_stats(db, &stt), HXQ_OK);
            HXCHECK_EQ_UINT(stt.format_major == (newest ? 12 : 10), (uint32_t)(converted || cur != &live_m ||
                                                              compacted));
        }
        if (!index_order_matches(d, model))
            hxtests_note("seed %u: the index order is wrong", seed);
        HXCHECK(index_order_matches(d, model));
    }
    hxq_docs_close(d);
    hxq_close(db);
}

static void documents_through_power_cuts_body(void)
{
    uint32_t seed;
    live_m.data = (uint8_t *)malloc(CAP);
    alt_m.data = (uint8_t *)malloc(CAP);
    crashed_m.data = (uint8_t *)malloc(CAP);
    HXREQUIRE(live_m.data && alt_m.data && crashed_m.data);
    for (seed = 1; seed <= 1500; seed++)
        doc_trial(seed * 2246822519u);
    hxtests_note("%d documents' compactions in steps, %d cut in the middle; %d expiring "
                 "document writes",
                 doc_compactions, doc_compaction_cut, doc_expiring);
    HXCHECK(doc_expiring > 500);
    HXCHECK(doc_compactions > 50 && doc_compaction_cut > 50);
    hxtests_note("indexes: %d kept by compactions; %d loaded after a cut, %d of them on a "
                 "compaction's copy",
                 doc_kept, doc_loaded, doc_loaded_compacted);
    HXCHECK(doc_kept > 20 && doc_loaded > 50 && doc_loaded_compacted > 10);
    hxtests_note("conversions to 10.0: %d finished, %d cut in the middle; %d indexes of two "
                 "paths or multikey loaded after a cut, %d of them multikey",
                 doc_converted, doc_converted_cut, doc_wide_loaded, doc_multi_loaded);
    HXCHECK((test_key || (doc_converted > 20 && doc_converted_cut > 10)) && doc_wide_loaded > 10);
    hxtests_note("%d on an expression, of part of the collection", doc_expr_loaded);
    HXCHECK(doc_multi_loaded > 5 && doc_expr_loaded > 5);
    free(alt_m.data);
    hxtests_note("document transactions: %d committed, %d rolled back, %d open at the crash",
                 dtxn_commits, dtxn_rollbacks, dtxn_open);
    HXCHECK(dtxn_commits > 200 && dtxn_rollbacks > 100 && dtxn_open > 100);
    hxtests_note("%d checkpoints; %d docs opens after a crash from one's collections",
                 doc_checkpoints, doc_from_ckpt);
    HXCHECK(doc_from_ckpt > 300);
    free(live_m.data);
    free(crashed_m.data);
}

HXTEST(documents_through_power_cuts, .timeout_ms = 120000)
{
    test_key = NULL;
    documents_through_power_cuts_body();
}

HXTEST(documents_through_power_cuts_encrypted, .timeout_ms = 120000)
{
    tk_run(documents_through_power_cuts_body);
}
#endif /* HXQ_ENABLE_DOCS */

#ifdef HXQ_ENABLE_DOCS
/* ---- updates through power cuts (milestone 61) ----------------------------------------- */

#define UDOCS 12
#define USTATES 40

static int upd_cuts, upd_txns, upd_compactions;

/* Updates of many documents, each its own transaction or several in one
 * (rolled back now and then), syncs and compactions; the power goes, in
 * the middle of an update's records most often. What comes back is the
 * documents after a whole number of updates, those of the last sync at
 * least, and the indexes a build's. */
static void update_trial(uint32_t seed)
{
    static int st_n[USTATES][UDOCS]; /* after each update: every n */
    hxq_storage st;
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    medium *cur = &live_m;
    int now_n[UDOCS], saved[UDOCS];
    int i, k, ns = 1, synced = 0, in_txn = 0, steps, found = -1;

    rng = seed;
    live_m.size = live_m.durable = 0;
    live_m.marker_at = -1;
    st = storage_of(&live_m);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    o.flags = HXQ_OPEN_COMPOUND_INDEXES;
    o.checkpoint_bytes = rnd() % 2;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create_unique(d, "u", "n"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "u", "t[*]"), HXQ_OK);
    for (i = 0; i < UDOCS; i++) {
        char id[16], j[40];
        snprintf(id, sizeof id, "u%02d", i);
        snprintf(j, sizeof j, "{\"n\":%d}", now_n[i] = 1000 - i); /* (up: never a clash) */
        HXREQUIRE_EQ_INT(hxq_doc_put_json(d, "u", id, 3, j, strlen(j), NULL), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    memcpy(st_n[0], now_n, sizeof now_n);
    steps = 1 + (int)(rnd() % 24);
    for (i = 0; i < steps && ns < USTATES; i++) {
        uint32_t r = rnd() % 10;
        if (r < 6) { /* the documents from `lo` on, 1 more each */
            hxq_query *q = NULL;
            uint64_t ch = 0, want = 0;
            int lo = 985 + (int)(rnd() % 14);
            HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
            hxq_query_where(q, hxq_q_cmp(q, "n", HXQ_GE, hxq_v_int(lo)));
            hxq_query_set(q, "n", hxq_x_arith(q, HXQ_ADD, hxq_x_path(q, "n"),
                                              hxq_x_value(q, hxq_v_int(1))));
            hxq_query_add(q, "t", hxq_x_value(q, hxq_v_int(lo)));
            HXREQUIRE_EQ_INT(hxq_query_update(d, "u", q, NULL, &ch), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_query_free(q), HXQ_OK);
            for (k = 0; k < UDOCS; k++)
                if (now_n[k] >= lo) {
                    now_n[k]++;
                    want++;
                }
            HXREQUIRE_EQ_UINT(ch, want);
        } else if (r == 6 && !in_txn) {
            HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
            memcpy(saved, now_n, sizeof saved);
            in_txn = 1;
        } else if (r <= 7 && in_txn) {
            if (rnd() % 3) {
                HXREQUIRE_EQ_INT(hxq_docs_commit(d), HXQ_OK);
                upd_txns++;
            } else {
                HXREQUIRE_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
                memcpy(now_n, saved, sizeof saved);
            }
            in_txn = 0;
        } else if (r == 8 && !in_txn && rnd() % 2) {
            hxq_storage dst;
            medium *to = cur == &live_m ? &alt_m : &live_m;
            to->size = to->durable = 0;
            to->marker_at = -1;
            dst = storage_of(to);
            HXREQUIRE_EQ_INT(hxq_docs_compact_to(d, &dst), HXQ_OK);
            cur = to;
            synced = ns - 1;
            upd_compactions++;
        } else if (!in_txn) {
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
            synced = ns - 1;
        }
        if (!in_txn && memcmp(st_n[ns - 1], now_n, sizeof now_n) != 0)
            memcpy(st_n[ns++], now_n, sizeof now_n);
    }
    crash(cur, &crashed_m);
    hxq_docs_close(d);
    hxq_close(db);

    st = storage_of(&crashed_m);
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    for (i = 0; i < UDOCS; i++) {
        char id[16], *j = NULL;
        snprintf(id, sizeof id, "u%02d", i);
        HXREQUIRE_EQ_INT(hxq_doc_get_json(d, "u", id, 3, &j, NULL), HXQ_OK);
        HXREQUIRE(sscanf(j, "{\"n\":%d", &now_n[i]) == 1);
        hxq_doc_free(d, j);
    }
    for (k = ns - 1; k >= synced && found < 0; k--)
        if (memcmp(st_n[k], now_n, sizeof now_n) == 0)
            found = k;
    if (found < 0)
        hxtests_note("seed %u: no whole update in [%d, %d] matches", seed, synced, ns - 1);
    HXREQUIRE(found >= 0);
    upd_cuts += found < ns - 1 || in_txn;
    HXREQUIRE_EQ_INT(hxq_index_build(d, "u"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_check(d, "u", 0), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_check(d, "u", 1), HXQ_OK);
    hxq_docs_close(d);
    hxq_close(db);
}

static void updates_through_power_cuts_body(void)
{
    uint32_t seed;
    live_m.data = (uint8_t *)malloc(CAP);
    alt_m.data = (uint8_t *)malloc(CAP);
    crashed_m.data = (uint8_t *)malloc(CAP);
    HXREQUIRE(live_m.data && alt_m.data && crashed_m.data);
    upd_cuts = upd_txns = upd_compactions = 0;
    for (seed = 1; seed <= 1200; seed++)
        update_trial(seed * 2246822519u);
    hxtests_note("1200 power cuts: %d lost an update whole; %d transactions of several, "
                 "%d compactions",
                 upd_cuts, upd_txns, upd_compactions);
    HXCHECK(upd_cuts > 300 && upd_txns > 200 && upd_compactions > 200);
    free(live_m.data);
    free(alt_m.data);
    free(crashed_m.data);
}

HXTEST(updates_through_power_cuts, .timeout_ms = 120000)
{
    test_key = NULL;
    updates_through_power_cuts_body();
}

HXTEST(updates_through_power_cuts_encrypted, .timeout_ms = 120000)
{
    tk_run(updates_through_power_cuts_body);
}
#endif /* HXQ_ENABLE_DOCS */

/* ---- replicas through power cuts ---------------------------------------------------- */

/*
 * A primary in RAM, a replica on the medium. The replica takes one unit at
 * a time (so each position it can hold has a snapshot of what it held
 * then), syncs now and then, and the power goes at a random point. The
 * recovered replica holds exactly the snapshot of the position it stored;
 * then it catches up, and is the primary.
 */
#define RSTEPS 60
static slot rsnap[RSTEPS * 4 + 2][NK];
static hxq_pos rsnap_pos[RSTEPS * 4 + 2];
static medium rep_m, rep_crashed;

static void slots_of(hxq_db *db, slot *s)
{
    static uint8_t buf[MV];
    int i;
    for (i = 0; i < NK; i++) {
        char k[256];
        uint32_t kl = key_of(i, k), n = 0;
        hxq_status st = hxq_get(db, k, kl, buf, sizeof buf, &n);
        HXREQUIRE(st == HXQ_OK || st == HXQ_NOT_FOUND);
        s[i].present = st == HXQ_OK;
        s[i].len = s[i].present ? n : 0;
        if (s[i].present)
            memcpy(s[i].v, buf, n);
    }
}

static void replica_trial(uint32_t seed, int *behind, int *resyncs)
{
    hxq_db *p = NULL, *r = NULL;
    hxq_storage st;
    hxq_options o;
    hxq_pos at;
    int step, nsnap = 0, cut, i, found = -1;
    static slot now[NK], pnow[NK];
    rng = seed ? seed : 1;
    hxq_options_init(&o);
    o.crypto = test_key;
    o.flags = HXQ_OPEN_RAM;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &p), HXQ_OK);
    rep_m.size = rep_m.durable = 0;
    rep_m.marker_at = -1;
    st = storage_of(&rep_m);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &r), HXQ_OK);
    cut = (int)(rnd() % RSTEPS);
    for (step = 0; step <= cut; step++) {
        int w = 1 + (int)(rnd() % 3), txn = rnd() % 3 == 0;
        uint64_t applied = 1;
        if (txn)
            HXREQUIRE_EQ_INT(hxq_begin(p), HXQ_OK);
        for (i = 0; i < w; i++) { /* writes on the primary */
            char k[256];
            uint8_t v[MV];
            uint32_t kl = key_of((int)(rnd() % NK), k), vl = rnd() % 40, j;
            for (j = 0; j < vl; j++)
                v[j] = (uint8_t)rnd();
            if (rnd() % 4 == 0) {
                hxq_status ds = hxq_delete(p, k, kl);
                HXREQUIRE(ds == HXQ_OK || ds == HXQ_NOT_FOUND);
            } else {
                HXREQUIRE_EQ_INT(hxq_put(p, k, kl, v, vl), HXQ_OK);
            }
        }
        if (txn)
            HXREQUIRE_EQ_INT(hxq_commit(p), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_sync(p), HXQ_OK);
        if (rnd() % 15 == 0) {
            HXREQUIRE_EQ_INT(hxq_compact(p), HXQ_OK); /* the replica resyncs */
            (*resyncs)++;
        }
        while (applied == 1 && nsnap < (int)(sizeof rsnap / sizeof rsnap[0])) {
            hxq_pos now_at;
            HXREQUIRE_EQ_INT(hxq_replicate(p, r, 1, &applied), HXQ_OK);
            /* a position it may come back with: after a unit, or after a full
             * copy of nothing (which stores its start, applying no unit) */
            if (hxq_replica_pos(r, &now_at) == HXQ_OK &&
                (nsnap == 0 || now_at.epoch != rsnap_pos[nsnap - 1].epoch ||
                 now_at.off != rsnap_pos[nsnap - 1].off)) {
                rsnap_pos[nsnap] = now_at;
                slots_of(r, rsnap[nsnap]);
                nsnap++;
            }
        }
        if (rnd() % 3 == 0)
            HXREQUIRE_EQ_INT(hxq_sync(r), HXQ_OK);
    }
    crash(&rep_m, &rep_crashed);
    hxq_close(r);

    st = storage_of(&rep_crashed);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &r), HXQ_OK);
    slots_of(r, now);
    if (hxq_replica_pos(r, &at) == HXQ_NOT_FOUND) { /* nothing applied survived */
        for (i = 0; i < NK; i++)
            HXREQUIRE(!now[i].present);
    } else {
        for (i = nsnap - 1; i >= 0 && found < 0; i--)
            if (rsnap_pos[i].epoch == at.epoch && rsnap_pos[i].off == at.off)
                found = i;
        HXREQUIRE(found >= 0);
        HXREQUIRE(slots_equal(now, rsnap[found]));
        if (found < nsnap - 1)
            (*behind)++;
    }
    /* it goes on from there, and catches up */
    HXREQUIRE_EQ_INT(hxq_replicate(p, r, 0, NULL), HXQ_OK);
    slots_of(r, now);
    slots_of(p, pnow);
    HXREQUIRE(slots_equal(now, pnow));
    hxq_close(r);
    hxq_close(p);
}

static void replicas_through_power_cuts_body(void)
{
    uint32_t seed;
    int behind = 0, resyncs = 0;
    rep_m.data = (uint8_t *)malloc(CAP);
    rep_crashed.data = (uint8_t *)malloc(CAP);
    HXREQUIRE(rep_m.data && rep_crashed.data);
    for (seed = 1; seed <= 1500; seed++)
        replica_trial(seed * 2246822519u, &behind, &resyncs);
    hxtests_note("%d of 1500 replicas came back behind their last unit, %d resyncs",
                 behind, resyncs);
    HXCHECK(behind > 200); /* units applied but never synced: dropped whole */
    HXCHECK(resyncs > 200);
    free(rep_m.data);
    free(rep_crashed.data);
}

HXTEST(replicas_through_power_cuts, .timeout_ms = 120000)
{
    test_key = NULL;
    replicas_through_power_cuts_body();
}

HXTEST(replicas_through_power_cuts_encrypted, .timeout_ms = 120000)
{
    tk_run(replicas_through_power_cuts_body);
}

/* ---- snapshot copies through power cuts ------------------------------------------ */

/*
 * A database on one medium, a snapshot of it copied in steps onto
 * another, with writes (synced) on the database between the steps, and
 * the power cut after a random step: both media are crashed. The
 * database is its last sync. A copy that finished is the snapshot whole
 * (and, from a synced snapshot, a replica that catches up with the
 * database); one cut short holds no key the snapshot did not, and no
 * position.
 */
static medium src_m, src_crashed, cp_m, cp_crashed;

static void put_slot(hxq_db *db, slot *s)
{
    char k[256];
    int i = (int)(rnd() % NK);
    uint32_t kl = key_of(i, k), j;
    if (rnd() % 4 == 0) {
        hxq_status ds = hxq_delete(db, k, kl);
        HXREQUIRE(ds == HXQ_OK || ds == HXQ_NOT_FOUND);
        s[i].present = 0;
        s[i].len = 0;
        return;
    }
    s[i].len = rnd() % 60;
    for (j = 0; j < s[i].len; j++)
        s[i].v[j] = (uint8_t)(rnd() % 3 ? 'a' + j % 4 : rnd());
    HXREQUIRE_EQ_INT(hxq_put(db, k, kl, s[i].v, s[i].len), HXQ_OK);
    s[i].present = 1;
}

static void copy_trial(uint32_t seed, int *finished, int *cut_short, int *opened_short)
{
    hxq_db *db = NULL, *cp = NULL;
    hxq_snap *sn = NULL;
    hxq_storage st, dst;
    hxq_options o;
    hxq_pos at, rp;
    static slot now[NK], snap[NK], got[NK];
    int i, steps, done = 0, synced, cut;
    rng = seed ? seed : 1;
    memset(now, 0, sizeof now);
    src_m.size = src_m.durable = 0;
    src_m.marker_at = -1;
    cp_m.size = cp_m.durable = 0;
    cp_m.marker_at = -1;
    st = storage_of(&src_m);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    o.checkpoint_bytes = 2048;
    o.compress_min = rnd() % 2 ? 32 : 0;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    for (i = 0; i < 40; i++)
        put_slot(db, now);
    synced = rnd() % 2;
    if (synced)
        HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
    memcpy(snap, now, sizeof snap);
    HXREQUIRE_EQ_INT(hxq_snap_pos(sn, &at), synced ? HXQ_OK : HXQ_NOT_FOUND);
    dst = storage_of(&cp_m);
    HXREQUIRE_EQ_INT(hxq_snap_copy_begin(sn, &dst), HXQ_OK);
    cut = (int)(rnd() % 12);
    for (steps = 0; steps < cut && !done; steps++) {
        HXREQUIRE_EQ_INT(hxq_snap_copy_step(sn, 1 + rnd() % 1500, &done), HXQ_OK);
        for (i = (int)(rnd() % 4); i > 0; i--)
            put_slot(db, now);
        HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    crash(&src_m, &src_crashed);
    crash(&cp_m, &cp_crashed);
    hxq_snap_close(sn);
    hxq_close(db);

    st = storage_of(&src_crashed); /* the database: as at its last sync */
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE(db_matches(db, now));

    dst = storage_of(&cp_crashed);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &dst;
    if (done) {
        (*finished)++;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &cp), HXQ_OK);
        slots_of(cp, got);
        HXREQUIRE(slots_equal(got, snap));
        if (synced) {
            HXREQUIRE_EQ_INT(hxq_replica_pos(cp, &rp), HXQ_OK);
            HXREQUIRE(rp.epoch == at.epoch && rp.off == at.off);
            HXREQUIRE_EQ_INT(hxq_replicate(db, cp, 0, NULL), HXQ_OK);
            slots_of(cp, got);
            HXREQUIRE(slots_equal(got, now));
        } else {
            HXREQUIRE_EQ_INT(hxq_replica_pos(cp, &rp), HXQ_NOT_FOUND);
            HXREQUIRE(db_matches(cp, snap));
        }
        hxq_close(cp);
    } else {
        hxq_status os;
        (*cut_short)++;
        os = hxq_open(NULL, &o, &cp);
        HXREQUIRE(os == HXQ_OK || os == HXQ_E_CORRUPT); /* (its header lost) */
        if (os == HXQ_OK) {
            (*opened_short)++;
            slots_of(cp, got);
            for (i = 0; i < NK; i++) /* a part of the snapshot */
                HXREQUIRE(!got[i].present ||
                          (snap[i].present && got[i].len == snap[i].len &&
                           memcmp(got[i].v, snap[i].v, got[i].len) == 0));
            HXREQUIRE_EQ_INT(hxq_replica_pos(cp, &rp), HXQ_NOT_FOUND);
            hxq_close(cp);
        }
    }
    hxq_close(db);
}

static void snapshot_copies_through_power_cuts_body(void)
{
    uint32_t seed;
    int finished = 0, cut_short = 0, opened_short = 0;
    src_m.data = (uint8_t *)malloc(CAP);
    src_crashed.data = (uint8_t *)malloc(CAP);
    cp_m.data = (uint8_t *)malloc(CAP);
    cp_crashed.data = (uint8_t *)malloc(CAP);
    HXREQUIRE(src_m.data && src_crashed.data && cp_m.data && cp_crashed.data);
    for (seed = 1; seed <= 1500; seed++)
        copy_trial(seed * 2654435761u, &finished, &cut_short, &opened_short);
    hxtests_note("%d copies finished; %d cut short, %d of them still opened", finished,
                 cut_short, opened_short);
    HXCHECK(finished > 300 && cut_short > 300 && opened_short > 100);
    free(src_m.data);
    free(src_crashed.data);
    free(cp_m.data);
    free(cp_crashed.data);
}

HXTEST(snapshot_copies_through_power_cuts, .timeout_ms = 120000)
{
    test_key = NULL;
    snapshot_copies_through_power_cuts_body();
}

HXTEST(snapshot_copies_through_power_cuts_encrypted, .timeout_ms = 120000)
{
    tk_run(snapshot_copies_through_power_cuts_body);
}

#ifdef HXQ_ENABLE_DOCS
/* ---- document snapshot copies through power cuts ------------------------------------ */

/*
 * As above, with documents: a document snapshot copied in steps (its
 * checkpoint carrying the snapshot's collections), writes on the
 * database between the steps, and the power cut after a random step. A
 * finished copy opens as the snapshot, from its collections or reading
 * everything alike; one cut short holds only the snapshot's documents.
 */
static const char *const dcc[2] = { "c", "e" };

/* The documents, as text: each collection's count, then each id's JSON. */
static void dview(hxq_docs *d, char *out, size_t cap)
{
    size_t at = 0;
    int k, i;
    out[0] = 0;
    for (k = 0; k < 2; k++) {
        uint64_t n = 0;
        if (hxq_coll_info(d, dcc[k], &n) != HXQ_OK) {
            at += (size_t)snprintf(out + at, cap - at, "%s none;", dcc[k]);
            continue;
        }
        at += (size_t)snprintf(out + at, cap - at, "%s %llu:", dcc[k], (unsigned long long)n);
        for (i = 0; i < 12; i++) {
            char id[16], *json = NULL;
            hxq_status s;
            sprintf(id, "k%d", i);
            s = hxq_doc_get_json(d, dcc[k], id, (uint32_t)strlen(id), &json, NULL);
            HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
            at += (size_t)snprintf(out + at, cap - at, " %s", s == HXQ_OK ? json : "-");
            hxq_doc_free(d, json);
        }
        at += (size_t)snprintf(out + at, cap - at, ";");
    }
}

static void doc_write_some(hxq_docs *d, int n)
{
    while (n-- > 0) {
        char id[16], json[32];
        const char *c = dcc[rnd() % 4 == 0];
        sprintf(id, "k%d", (int)(rnd() % 12));
        if (rnd() % 5 == 0) {
            hxq_status s = hxq_doc_delete(d, c, id, (uint32_t)strlen(id));
            HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
        } else if (rnd() % 30 == 0) {
            hxq_status s = hxq_coll_drop(d, "e");
            HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
        } else {
            sprintf(json, "{\"v\":%d}", (int)(rnd() % 1000));
            HXREQUIRE_EQ_INT(hxq_doc_put_json(d, c, id, (uint32_t)strlen(id), json,
                                              strlen(json), NULL),
                             HXQ_OK);
        }
    }
}

static void doc_copy_trial(uint32_t seed, int *finished, int *from_section, int *opened_short)
{
    static char snapv[4096], got[4096], all[4096];
    hxq_db *db = NULL, *cp = NULL;
    hxq_docs *d = NULL, *cd = NULL;
    hxq_dsnap *ds = NULL;
    hxq_storage st, dst;
    hxq_options o;
    int steps, done = 0, cut;
    rng = seed ? seed : 1;
    src_m.size = src_m.durable = 0;
    src_m.marker_at = -1;
    cp_m.size = cp_m.durable = 0;
    cp_m.marker_at = -1;
    st = storage_of(&src_m);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    o.checkpoint_bytes = 2048;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "v"), HXQ_OK);
    doc_write_some(d, 30);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_snapshot(d, &ds), HXQ_OK);
    dview(d, snapv, sizeof snapv);
    dst = storage_of(&cp_m);
    HXREQUIRE_EQ_INT(hxq_dsnap_copy_begin(ds, &dst), HXQ_OK);
    cut = (int)(rnd() % 10);
    for (steps = 0; steps < cut && !done; steps++) {
        HXREQUIRE_EQ_INT(hxq_dsnap_copy_step(ds, 1 + rnd() % 1200, &done), HXQ_OK);
        doc_write_some(d, (int)(rnd() % 4));
        HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    }
    crash(&cp_m, &cp_crashed);
    HXREQUIRE_EQ_INT(hxq_dsnap_close(ds), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);

    dst = storage_of(&cp_crashed);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &dst;
    if (done) {
        uint64_t so;
        uint32_t sl;
        (*finished)++;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &cp), HXQ_OK);
        *from_section += hxq__db_section(cp, &so, &sl);
        HXREQUIRE_EQ_INT(hxq_docs_open(cp, &cd), HXQ_OK);
        dview(cd, got, sizeof got);
        HXREQUIRE_EQ_STR(got, snapv);
        hxq_docs_close(cd);
        hxq_close(cp);
        o.flags = HXQ_OPEN_CHECK_ALL; /* the same, reading everything */
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &cp), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_open(cp, &cd), HXQ_OK);
        dview(cd, got, sizeof got);
        HXREQUIRE_EQ_STR(got, snapv);
        hxq_docs_close(cd);
        hxq_close(cp);
    } else {
        hxq_status os = hxq_open(NULL, &o, &cp);
        HXREQUIRE(os == HXQ_OK || os == HXQ_E_CORRUPT); /* (its header lost) */
        if (os == HXQ_OK) {
            int i;
            (*opened_short)++;
            HXREQUIRE_EQ_INT(hxq_docs_open(cp, &cd), HXQ_OK);
            /* every document there is the snapshot's */
            for (i = 0; i < 2; i++) {
                int k;
                for (k = 0; k < 12; k++) {
                    char id[16], *json = NULL, needle[64];
                    sprintf(id, "k%d", k);
                    if (hxq_doc_get_json(cd, dcc[i], id, (uint32_t)strlen(id), &json, NULL) !=
                        HXQ_OK)
                        continue;
                    { /* the snapshot's view has it as the k-th of its collection */
                        const char *at = strstr(snapv, dcc[i] == dcc[0] ? "c " : "e ");
                        int j;
                        HXREQUIRE(at != NULL && strncmp(at + 2, "none", 4) != 0);
                        at = strchr(at, ':');
                        for (j = 0; j <= k; j++)
                            at = strchr(at + 1, ' ');
                        snprintf(needle, sizeof needle, " %s", json);
                        HXREQUIRE(strncmp(at, needle, strlen(needle)) == 0);
                    }
                    hxq_doc_free(cd, json);
                }
            }
            dview(cd, all, sizeof all);
            hxq_docs_close(cd);
            hxq_close(cp);
        }
    }
}

static void document_copies_through_power_cuts_body(void)
{
    uint32_t seed;
    int finished = 0, from_section = 0, opened_short = 0;
    src_m.data = (uint8_t *)malloc(CAP);
    cp_m.data = (uint8_t *)malloc(CAP);
    cp_crashed.data = (uint8_t *)malloc(CAP);
    HXREQUIRE(src_m.data && cp_m.data && cp_crashed.data);
    for (seed = 1; seed <= 800; seed++)
        doc_copy_trial(seed * 2246822519u, &finished, &from_section, &opened_short);
    hxtests_note("%d copies finished, %d opened from their collections; %d cut short opened",
                 finished, from_section, opened_short);
    HXCHECK(finished > 200 && from_section == finished && opened_short > 100);
    free(src_m.data);
    free(cp_m.data);
    free(cp_crashed.data);
}

HXTEST(document_copies_through_power_cuts, .timeout_ms = 120000)
{
    test_key = NULL;
    document_copies_through_power_cuts_body();
}

HXTEST(document_copies_through_power_cuts_encrypted, .timeout_ms = 120000)
{
    tk_run(document_copies_through_power_cuts_body);
}
#endif /* HXQ_ENABLE_DOCS */

/* ---- expiring keys through power cuts ---------------------------------------------- */

/*
 * Puts with and without expiries (some already past), deletes and syncs
 * on the medium, by a clock that stands still; then the power goes. The
 * recovered database is one of the states from the last sync on (writes
 * after it may or may not survive, in order), expiries included.
 */
#define XK 10
#define XW 50
typedef struct xstate
{
    int live[XK];
    uint64_t exp[XK];
    uint8_t v[XK];
} xstate;

static xstate xs[XW + 1];
static medium x_m, x_crashed;
static uint64_t x_now = 100;

static uint64_t x_clock(void *ctx)
{
    (void)ctx;
    return x_now;
}

/* The database is state x (by every key's get and expiry). */
static int x_is(hxq_db *db, const xstate *x)
{
    int k;
    uint64_t live = 0;
    for (k = 0; k < XK; k++) {
        char key[16];
        uint8_t v[4];
        uint32_t n = 0;
        uint64_t at = 0;
        hxq_status s;
        int visible = x->live[k] && (x->exp[k] == 0 || x_now < x->exp[k]);
        sprintf(key, "x%d", k);
        live += x->live[k];
        s = hxq_get(db, key, (uint32_t)strlen(key), v, sizeof v, &n);
        if (visible != (s == HXQ_OK))
            return 0;
        if (s == HXQ_OK && (n != 1 || v[0] != x->v[k] ||
                            hxq_expires(db, key, (uint32_t)strlen(key), &at) != HXQ_OK ||
                            at != x->exp[k]))
            return 0;
    }
    return hxq_count(db) == live;
}

static void x_trial(uint32_t seed, int *behind)
{
    hxq_db *db = NULL;
    hxq_storage st;
    hxq_options o;
    int w, last_sync = 0, n, found = -1;
    rng = seed ? seed : 1;
    x_m.size = x_m.durable = 0;
    x_m.marker_at = -1;
    st = storage_of(&x_m);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    o.clock = x_clock;
    o.checkpoint_bytes = 512;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    memset(&xs[0], 0, sizeof xs[0]);
    n = 1 + (int)(rnd() % XW);
    for (w = 1; w <= n; w++) {
        int k = (int)(rnd() % XK);
        char key[16];
        uint32_t r = rnd() % 10;
        xs[w] = xs[w - 1];
        sprintf(key, "x%d", k);
        if (r < 2) {
            hxq_status s = hxq_delete(db, key, (uint32_t)strlen(key));
            HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
            xs[w].live[k] = 0;
        } else {
            uint8_t v = (uint8_t)rnd();
            uint64_t e = r < 5 ? 0 : r < 7 ? x_now - rnd() % 50 : x_now + 1 + rnd() % 1000;
            HXREQUIRE_EQ_INT(hxq_put_expiring(db, key, (uint32_t)strlen(key), &v, 1, e), HXQ_OK);
            xs[w].live[k] = 1;
            xs[w].exp[k] = e;
            xs[w].v[k] = v;
        }
        if (rnd() % 6 == 0) {
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
            last_sync = w;
        }
    }
    crash(&x_m, &x_crashed);
    hxq_close(db);
    st = storage_of(&x_crashed);
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    for (w = n; w >= last_sync && found < 0; w--)
        if (x_is(db, &xs[w]))
            found = w;
    HXREQUIRE(found >= 0);
    if (found < n)
        (*behind)++;
    hxq_close(db);
}

/*
 * A purge cut by a power cut: synced writes, the clock moved on, purge
 * steps with syncs between, and the power goes. The database comes back
 * with exactly what was visible (a purge deletes only what was hidden),
 * some of the expired keys deleted and some not; a pass then deletes the
 * rest.
 */
static void purge_trial(uint32_t seed, int *partial)
{
    hxq_db *db = NULL;
    hxq_storage st;
    hxq_options o;
    xstate x;
    int w, k, done = 0, visible = 0, records = 0;
    rng = seed ? seed : 1;
    x_now = 100;
    x_m.size = x_m.durable = 0;
    x_m.marker_at = -1;
    st = storage_of(&x_m);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    o.clock = x_clock;
    o.checkpoint_bytes = 512;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    memset(&x, 0, sizeof x);
    for (w = 0; w < 30; w++) {
        char key[16];
        uint8_t v = (uint8_t)rnd();
        uint64_t e = rnd() % 3 ? x_now + 1 + rnd() % 100 : 0;
        k = (int)(rnd() % XK);
        sprintf(key, "x%d", k);
        HXREQUIRE_EQ_INT(hxq_put_expiring(db, key, (uint32_t)strlen(key), &v, 1, e), HXQ_OK);
        x.live[k] = 1;
        x.exp[k] = e;
        x.v[k] = v;
    }
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    x_now += 1 + rnd() % 100; /* some expire */
    while (!done && rnd() % 8) {
        HXREQUIRE_EQ_INT(hxq_purge_step(db, 1 + rnd() % 200, NULL, &done), HXQ_OK);
        if (rnd() % 3 == 0)
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    }
    crash(&x_m, &x_crashed);
    hxq_close(db);
    st = storage_of(&x_crashed);
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    for (k = 0; k < XK; k++) { /* what is visible: exactly */
        char key[16];
        uint8_t v[4];
        uint32_t n = 0;
        int vis = x.live[k] && (x.exp[k] == 0 || x_now < x.exp[k]);
        sprintf(key, "x%d", k);
        visible += vis;
        records += x.live[k];
        HXREQUIRE_EQ_INT(hxq_get(db, key, (uint32_t)strlen(key), v, sizeof v, &n),
                         vis ? HXQ_OK : HXQ_NOT_FOUND);
        HXREQUIRE(!vis || (n == 1 && v[0] == x.v[k]));
    }
    HXREQUIRE(hxq_count(db) >= (uint64_t)visible && hxq_count(db) <= (uint64_t)records);
    if (hxq_count(db) > (uint64_t)visible && hxq_count(db) < (uint64_t)records)
        (*partial)++;
    for (w = 0; w < 2; w++) { /* the rest goes */
        done = 0;
        while (!done)
            HXREQUIRE_EQ_INT(hxq_purge_step(db, 64, NULL, &done), HXQ_OK);
    }
    HXREQUIRE_EQ_UINT(hxq_count(db), (uint64_t)visible);
    hxq_close(db);
}

HXTEST(purges_through_power_cuts, .timeout_ms = 120000)
{
    uint32_t seed;
    int partial = 0;
    x_m.data = (uint8_t *)malloc(CAP);
    x_crashed.data = (uint8_t *)malloc(CAP);
    HXREQUIRE(x_m.data && x_crashed.data);
    for (seed = 1; seed <= 2000; seed++)
        purge_trial(seed * 2246822519u, &partial);
    hxtests_note("%d of 2000 came back with a purge part done", partial);
    HXCHECK(partial > 100);
    free(x_m.data);
    free(x_crashed.data);
}

#ifdef HXQ_ENABLE_DOCS
/*
 * A documents' purge cut by a power cut (milestone 48): synced expiring
 * documents (an index on them built, saved by the checkpoints of 8.0),
 * the clock moved on, docs purge steps with syncs between, and the power
 * goes. The documents come back with exactly what was visible, the count
 * between that and every record, the index (loaded from a checkpoint or
 * built) the build's; a pass then deletes the rest.
 */
static void doc_purge_trial(uint32_t seed, int *partial, int *loaded)
{
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    hxq_storage st;
    hxq_options o;
    xstate x;
    uint64_t count = 0;
    uint32_t flags = 0;
    int w, k, done = 0, visible = 0, records = 0;
    rng = seed ? seed : 1;
    x_now = 100;
    x_m.size = x_m.durable = 0;
    x_m.marker_at = -1;
    st = storage_of(&x_m);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    o.clock = x_clock;
    o.checkpoint_bytes = rnd() % 2 ? 512 : HXQ_CHECKPOINT_NEVER;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
    memset(&x, 0, sizeof x);
    for (w = 0; w < 30; w++) {
        char id[16], j[32];
        uint8_t v = (uint8_t)rnd();
        uint64_t e = rnd() % 3 ? x_now + 1 + rnd() % 100 : 0;
        k = (int)(rnd() % XK);
        sprintf(id, "x%d", k);
        sprintf(j, "{\"n\":%u}", v);
        HXREQUIRE_EQ_INT(hxq_doc_put_json_expiring(d, "c", id, (uint32_t)strlen(id), j,
                                                   strlen(j), e, NULL),
                         HXQ_OK);
        x.live[k] = 1;
        x.exp[k] = e;
        x.v[k] = v;
    }
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    x_now += 1 + rnd() % 100; /* some expire */
    while (!done && rnd() % 8) {
        HXREQUIRE_EQ_INT(hxq_docs_purge_step(d, 1 + rnd() % 200, NULL, &done), HXQ_OK);
        if (rnd() % 3 == 0)
            HXREQUIRE_EQ_INT(rnd() % 2 ? hxq_sync(db) : hxq_checkpoint(db), HXQ_OK);
    }
    crash(&x_m, &x_crashed);
    hxq_docs_close(d);
    hxq_close(db);
    st = storage_of(&x_crashed);
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    for (k = 0; k < XK; k++) { /* what is visible: exactly */
        char id[16], want[32], *j = NULL;
        int vis = x.live[k] && (x.exp[k] == 0 || x_now < x.exp[k]);
        sprintf(id, "x%d", k);
        sprintf(want, "{\"n\":%u}", x.v[k]);
        visible += vis;
        records += x.live[k];
        HXREQUIRE_EQ_INT(hxq_doc_get_json(d, "c", id, (uint32_t)strlen(id), &j, NULL),
                         vis ? HXQ_OK : HXQ_NOT_FOUND);
        HXREQUIRE(!vis || strcmp(j, want) == 0);
        hxq_doc_free(d, j);
    }
    HXREQUIRE_EQ_INT(hxq_coll_info(d, "c", &count), HXQ_OK);
    HXREQUIRE(count >= (uint64_t)visible && count <= (uint64_t)records);
    if (count > (uint64_t)visible && count < (uint64_t)records)
        (*partial)++;
    HXREQUIRE_EQ_INT(hxq_index_state(d, "c", 0, &flags, NULL), HXQ_OK);
    if (flags & HXQ_INDEX_LOADED)
        (*loaded)++;
    else
        HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
    for (w = 0; w < 2; w++) { /* the rest goes */
        done = 0;
        while (!done)
            HXREQUIRE_EQ_INT(hxq_docs_purge_step(d, 64, NULL, &done), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_coll_info(d, "c", &count), HXQ_OK);
    HXREQUIRE_EQ_UINT(count, (uint64_t)visible);
    HXREQUIRE_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
    hxq_docs_close(d);
    hxq_close(db);
}

static void document_purges_through_power_cuts_body(void)
{
    uint32_t seed;
    int partial = 0, loaded = 0;
    x_m.data = (uint8_t *)malloc(CAP);
    x_crashed.data = (uint8_t *)malloc(CAP);
    HXREQUIRE(x_m.data && x_crashed.data);
    for (seed = 1; seed <= 1500; seed++)
        doc_purge_trial(seed * 2654435761u, &partial, &loaded);
    hxtests_note("%d of 1500 came back with a purge part done, %d with the index loaded",
                 partial, loaded);
    HXCHECK(partial > 100 && loaded > 100);
    free(x_m.data);
    free(x_crashed.data);
}

HXTEST(document_purges_through_power_cuts, .timeout_ms = 120000)
{
    test_key = NULL;
    document_purges_through_power_cuts_body();
}

HXTEST(document_purges_through_power_cuts_encrypted, .timeout_ms = 120000)
{
    tk_run(document_purges_through_power_cuts_body);
}
#endif /* HXQ_ENABLE_DOCS */

/*
 * Namespaces through power cuts: writes to two namespaces and the default
 * one (single and in transactions), syncs, and the power goes. The
 * database comes back as one of the states from the last sync on, every
 * namespace with it: never one namespace's writes without another's from
 * the same transaction.
 */
#define NSPACES 3 /* "a", "b", and the default */
typedef struct nstate
{
    int live[NSPACES][XK];
    uint8_t v[NSPACES][XK];
} nstate;
static nstate nsx[XW + 1];
static int nsx_whole[XW + 1]; /* a state the database can be in: no transaction open */

static int n_is(hxq_db *db, hxq_ns **h, const nstate *x)
{
    int sp, k;
    uint64_t total = 0;
    for (sp = 0; sp < NSPACES; sp++) {
        uint64_t live = 0, count = 0;
        for (k = 0; k < XK; k++) {
            char key[16];
            uint8_t v[4];
            uint32_t n = 0;
            hxq_status s;
            sprintf(key, "x%d", k);
            s = sp < 2 ? hxq_ns_get(h[sp], key, (uint32_t)strlen(key), v, sizeof v, &n)
                       : hxq_get(db, key, (uint32_t)strlen(key), v, sizeof v, &n);
            if (x->live[sp][k] != (s == HXQ_OK))
                return 0;
            if (s == HXQ_OK && (n != 1 || v[0] != x->v[sp][k]))
                return 0;
            live += x->live[sp][k];
        }
        if (sp < 2 && (hxq_ns_count(h[sp], &count) != HXQ_OK || count != live))
            return 0;
        total += live;
    }
    return hxq_count(db) == total;
}

static void ns_trial(uint32_t seed, int *behind)
{
    hxq_db *db = NULL;
    hxq_ns *h[2];
    hxq_storage st;
    hxq_options o;
    int w, last_sync = 0, n, found = -1, in_txn = 0;
    rng = seed ? seed : 1;
    x_m.size = x_m.durable = 0;
    x_m.marker_at = -1;
    st = storage_of(&x_m);
    hxq_options_init(&o);
    o.crypto = test_key;
    o.storage = &st;
    o.checkpoint_bytes = 512;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_ns_open(db, "a", &h[0]), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_ns_open(db, "b", &h[1]), HXQ_OK);
    memset(&nsx[0], 0, sizeof nsx[0]);
    nsx_whole[0] = 1;
    n = 1 + (int)(rnd() % XW);
    for (w = 1; w <= n; w++) {
        int sp = (int)(rnd() % NSPACES), k = (int)(rnd() % XK);
        char key[16];
        uint8_t v = (uint8_t)rnd();
        uint32_t kl;
        nsx[w] = nsx[w - 1];
        sprintf(key, "x%d", k);
        kl = (uint32_t)strlen(key);
        if (!in_txn && rnd() % 5 == 0) {
            HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
            in_txn = 1;
        }
        if (rnd() % 4 == 0) {
            hxq_status s = sp < 2 ? hxq_ns_delete(h[sp], key, kl) : hxq_delete(db, key, kl);
            HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
            nsx[w].live[sp][k] = 0;
        } else {
            HXREQUIRE_EQ_INT(sp < 2 ? hxq_ns_put(h[sp], key, kl, &v, 1) : hxq_put(db, key, kl, &v, 1),
                             HXQ_OK);
            nsx[w].live[sp][k] = 1;
            nsx[w].v[sp][k] = v;
        }
        if (in_txn && (rnd() % 3 == 0 || w == n)) {
            HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
            in_txn = 0;
        }
        nsx_whole[w] = !in_txn;
        if (!in_txn && rnd() % 6 == 0) {
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
            last_sync = w;
        }
    }
    crash(&x_m, &x_crashed);
    hxq_ns_close(h[0]);
    hxq_ns_close(h[1]);
    hxq_close(db);
    st = storage_of(&x_crashed);
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_ns_open(db, "a", &h[0]), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_ns_open(db, "b", &h[1]), HXQ_OK);
    while (!nsx_whole[last_sync]) /* (a sync is never inside a transaction) */
        last_sync--;
    for (w = n; w >= last_sync && found < 0; w--)
        if (nsx_whole[w] && n_is(db, h, &nsx[w]))
            found = w;
    HXREQUIRE(found >= 0);
    if (found < n)
        (*behind)++;
    hxq_ns_close(h[0]);
    hxq_ns_close(h[1]);
    hxq_close(db);
}

HXTEST(namespaces_through_power_cuts, .timeout_ms = 120000)
{
    uint32_t seed;
    int behind = 0;
    x_m.data = (uint8_t *)malloc(CAP);
    x_crashed.data = (uint8_t *)malloc(CAP);
    HXREQUIRE(x_m.data && x_crashed.data);
    for (seed = 1; seed <= 2000; seed++)
        ns_trial(seed * 2246822519u, &behind);
    hxtests_note("%d of 2000 came back before their last write", behind);
    HXCHECK(behind > 200);
    free(x_m.data);
    free(x_crashed.data);
}

HXTEST(expiring_keys_through_power_cuts, .timeout_ms = 120000)
{
    uint32_t seed;
    int behind = 0;
    x_m.data = (uint8_t *)malloc(CAP);
    x_crashed.data = (uint8_t *)malloc(CAP);
    HXREQUIRE(x_m.data && x_crashed.data);
    for (seed = 1; seed <= 2000; seed++)
        x_trial(seed * 2654435761u, &behind);
    hxtests_note("%d of 2000 came back before their last write", behind);
    HXCHECK(behind > 300);
    free(x_m.data);
    free(x_crashed.data);
}

HXTESTS_MAIN()
