/*
 * encrypt: encrypted databases (formats 11.0 and 13.0, milestones 59, 67b). A model of
 * random writes, deletes, transactions (rolled back too), expiring and
 * compressed values, through reopens (from checkpoints, and checking
 * everything) and compactions (whole and in steps, writes between): every
 * read the model's. The file never holds a key or a value in the clear,
 * and no two records have one nonce. The wrong key, no key, and a key for
 * a database that is not encrypted are HXQ_E_KEY. Every byte of a small
 * image changed in turn (and again with its record's CRC made right, so
 * only the tag can tell): never other data. Records swapped: refused.
 * Compactions that encrypt, decrypt and rekey; a random source that fails.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "hxq_internal.h"
#include "test_key.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- helpers ------------------------------------------------------------------------- */

static char path_buf[1024];

static const char *test_path(const char *name)
{
    snprintf(path_buf, sizeof path_buf, "%s/%s", hxtests_dir(), name);
    remove(path_buf);
    return path_buf;
}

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

static uint32_t rng = 1;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

/* A random source for the tests: counted, and failing on command. */
typedef struct trng
{
    uint64_t s;
    int calls, fail;
} trng;

static int trng_fill(void *ctx, void *buf, size_t n)
{
    trng *t = (trng *)ctx;
    uint8_t *p = (uint8_t *)buf;
    t->calls++;
    if (t->fail)
        return -1;
    while (n--) {
        t->s ^= t->s << 13;
        t->s ^= t->s >> 7;
        t->s ^= t->s << 17;
        *p++ = (uint8_t)(t->s >> 56);
    }
    return 0;
}

static trng tr = { 0x1234567887654321ull, 0, 0 };

static hxq_crypto make_key(uint8_t seed)
{
    hxq_crypto c;
    int i;
    memset(&c, 0, sizeof c);
    for (i = 0; i < 32; i++)
        c.key[i] = (uint8_t)(seed * 31 + i * 7);
    c.random = trng_fill;
    c.random_ctx = &tr;
    return c;
}

static hxq_status open_k(const char *path, const hxq_crypto *key, uint32_t flags,
                         uint32_t compress_min, hxq_db **db)
{
    hxq_options o;
    hxq_options_init(&o);
    o.flags = flags;
    o.crypto = key;
    o.compress_min = compress_min;
    o.checkpoint_bytes = 4096; /* (checkpoints often) */
    return hxq_open(path, &o, db);
}

/* ---- the file, read without the library ------------------------------------------------ */

/* Does img[0..n) contain s? */
static int has(const uint8_t *img, size_t n, const char *s)
{
    size_t k = strlen(s), i;
    for (i = 0; i + k <= n; i++)
        if (memcmp(img + i, s, k) == 0)
            return 1;
    return 0;
}

typedef struct rec_at
{
    uint64_t off, size;
    hxq_record r;
} rec_at;

/* The records of an encrypted image, in order: *n of them (to cap); 0 if it
 * does not parse to its end. */
static size_t records(const uint8_t *img, size_t n, rec_at *out, size_t cap)
{
    size_t k = 0;
    uint64_t off = HXQ_HEADER_SIZE;
    uint16_t major = hxq__get_u16(img + 8);
    while (off < n && k < cap) {
        hxq_record r;
        uint64_t size;
        if (hxq__record_decode_enc(img + off, major, 1, HXQ_MAX_KEY_CAP,
                                   HXQ_MAX_VALUE_CAP, n - off, &r) != HXQ_OK)
            return 0;
        size = HXQ_RECORD_HEADER_SIZE + (uint64_t)r.klen + r.vlen;
        out[k].off = off;
        out[k].size = size;
        out[k].r = r;
        k++;
        off += size;
    }
    return off == n ? k : 0;
}

/* No two sealed records of the image share a nonce. */
static int nonces_distinct(const uint8_t *img, size_t n, int *count)
{
    static rec_at rs[20000];
    size_t k = records(img, n, rs, 20000), i, j;
    *count = 0;
    if (!k)
        return 0;
    for (i = 0; i < k; i++) {
        const uint8_t *a = img + rs[i].off + rs[i].size - HXQ_SEAL;
        if (!rs[i].r.seal)
            continue;
        (*count)++;
        for (j = i + 1; j < k; j++)
            if (rs[j].r.seal && memcmp(a, img + rs[j].off + rs[j].size - HXQ_SEAL, 12) == 0)
                return 0;
    }
    return 1;
}

/* ---- a model ----------------------------------------------------------------------------- */

#define NKEYS 60
#define MAXV 3000

typedef struct model
{
    int live[NKEYS];
    uint32_t len[NKEYS];
    uint64_t exp[NKEYS];
    uint8_t val[NKEYS][MAXV];
} model;

static uint64_t now = 100;
static uint64_t test_clock(void *ctx)
{
    (void)ctx;
    return now;
}

static uint32_t kname(int k, char *out)
{
    return (uint32_t)sprintf(out, "key-%03d", k);
}

/* A value: "SECRET-kkk" then text that compresses, or random bytes. */
static uint32_t make_value(int k, uint8_t *v)
{
    uint32_t n = (uint32_t)sprintf((char *)v, "SECRET-%03d", k), want = n + rnd() % (MAXV - n);
    int text = rnd() % 2;
    while (n < want) {
        v[n] = text ? (uint8_t)"the value of a reading "[n % 23] : (uint8_t)rnd();
        n++;
    }
    return n;
}

static int visible(const model *m, int k)
{
    return m->live[k] && !(m->exp[k] && now >= m->exp[k]);
}

static void check_all(hxq_db *db, const model *m, const char *when)
{
    static uint8_t buf[MAXV];
    int k, bad = 0;
    uint64_t seen = 0, want = 0;
    hxq_iter *it = NULL;
    const void *key;
    uint32_t klen, vlen;
    hxq_status s;
    for (k = 0; k < NKEYS; k++) {
        char kb[16];
        uint32_t kl = kname(k, kb), n = 0;
        s = hxq_get(db, kb, kl, buf, sizeof buf, &n);
        if (visible(m, k) ? s != HXQ_OK || n != m->len[k] || memcmp(buf, m->val[k], n) != 0
                          : s != HXQ_NOT_FOUND) {
            if (!bad++)
                hxtests_note("%s: key %d: status %d", when, k, (int)s);
        }
        want += visible(m, k);
    }
    HXCHECK_EQ_INT(bad, 0);
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
    while ((s = hxq_iter_next(it, &key, &klen, &vlen)) == HXQ_OK) {
        int kk = atoi((const char *)key + 4);
        HXREQUIRE_EQ_INT(hxq_iter_value(it, buf, sizeof buf, &vlen), HXQ_OK);
        HXCHECK(kk >= 0 && kk < NKEYS && visible(m, kk) && vlen == m->len[kk] &&
                memcmp(buf, m->val[kk], vlen) == 0);
        seen++;
    }
    HXCHECK_EQ_INT(s, HXQ_NOT_FOUND);
    hxq_iter_close(it);
    HXCHECK_EQ_UINT(seen, want);
}

/* n random writes: puts (expiring, with a clock), deletes, transactions
 * committed and rolled back. */
static void churn(hxq_db *db, model *m, int n, int clock)
{
    static uint8_t v[MAXV];
    int u;
    for (u = 0; u < n; u++) {
        char kb[16];
        int k = (int)(rnd() % NKEYS), r = (int)(rnd() % 20);
        uint32_t kl = kname(k, kb);
        if (r < 11) {
            uint32_t len = make_value(k, v);
            HXREQUIRE_EQ_INT(hxq_put(db, kb, kl, v, len), HXQ_OK);
            m->live[k] = 1;
            m->len[k] = len;
            m->exp[k] = 0;
            memcpy(m->val[k], v, len);
        } else if (r < 13 && clock) {
            uint32_t len = make_value(k, v);
            uint64_t at = now + 1 + rnd() % 50;
            HXREQUIRE_EQ_INT(hxq_put_expiring(db, kb, kl, v, len, at), HXQ_OK);
            m->live[k] = 1;
            m->len[k] = len;
            m->exp[k] = at;
            memcpy(m->val[k], v, len);
        } else if (r < 16) {
            hxq_status s = hxq_delete(db, kb, kl);
            HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
            m->live[k] = 0;
        } else { /* a transaction of a few writes, committed or rolled back */
            static model before;
            int w, nw = 1 + (int)(rnd() % 4), commit = rnd() % 3 != 0;
            memcpy(&before, m, sizeof *m);
            HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
            for (w = 0; w < nw; w++) {
                k = (int)(rnd() % NKEYS);
                kl = kname(k, kb);
                if (rnd() % 4) {
                    uint32_t len = make_value(k, v);
                    HXREQUIRE_EQ_INT(hxq_put(db, kb, kl, v, len), HXQ_OK);
                    m->live[k] = 1;
                    m->len[k] = len;
                    m->exp[k] = 0;
                    memcpy(m->val[k], v, len);
                } else {
                    hxq_status s = hxq_delete(db, kb, kl);
                    HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
                    m->live[k] = 0;
                }
            }
            if (commit) {
                HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
            } else {
                HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
                memcpy(m, &before, sizeof *m);
            }
        }
        if (rnd() % 25 == 0)
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    }
}

/* The file holds no key and no value in the clear, and no nonce twice. */
static void check_image(const char *p, int *sealed)
{
    static uint8_t img[1 << 22];
    size_t n = slurp(p, img, sizeof img);
    int count;
    HXREQUIRE(n < sizeof img);
    HXCHECK(!has(img, n, "SECRET"));
    HXCHECK(!has(img, n, "key-0"));
    HXCHECK(!has(img, n, "the value of"));
    HXCHECK(nonces_distinct(img, n, &count));
    *sealed += count;
}

/* old: 0, or an older encrypted format (11, 12) the file starts as, and
 * keeps until round 1's compaction (round 0 makes none). */
static void model_body(uint16_t old)
{
    static model m;
    hxq_crypto key = make_key(1);
    int round, sealed = 0, compactions = 0;
    const char *p = test_path(old == 11 ? "enc_model11.db" : old ? "enc_model12.db" : "enc_model.db");
    char path[1024];
    snprintf(path, sizeof path, "%s", p);
    memset(&m, 0, sizeof m);
    rng = 77;
    if (old) {
        uint8_t img[TK_OLD_SIZE];
        tk_old_image(img, &key, old);
        spit(path, img, sizeof img);
    }
    for (round = 0; round < 8; round++) {
        /* odd rounds compress; rounds 4 to 7 have a clock (keys expire);
         * rounds 2, 3, 6, 7 build the ordered index */
        uint32_t cmin = round % 2 ? 64 : 0;
        uint32_t flags = HXQ_OPEN_CREATE | (round % 4 >= 2 ? HXQ_OPEN_ORDERED : 0);
        hxq_options o;
        hxq_db *db = NULL;
        int clock = round >= 4, step;
        hxq_options_init(&o);
        o.flags = flags;
        o.crypto = &key;
        o.compress_min = cmin;
        o.checkpoint_bytes = 4096;
        if (clock)
            o.clock = test_clock;
        HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
        HXCHECK_EQ_INT(hxq__db_major(db), old && round < 2 ? old : HXQ_FORMAT_CHAINED);
        check_all(db, &m, "opened");
        for (step = 0; step < 4; step++) {
            churn(db, &m, 150, clock);
            if (clock)
                now += rnd() % 20;
            check_all(db, &m, "written");
            if (step == 1 && !(old && round == 0)) { /* a compaction, whole or in steps with writes between */
                if (round % 2 == 0) {
                    HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
                } else {
                    int done = 0;
                    HXREQUIRE_EQ_INT(hxq_compact_begin(db), HXQ_OK);
                    while (!done) {
                        HXREQUIRE_EQ_INT(hxq_compact_step(db, 40000, &done), HXQ_OK);
                        if (!done) /* (fewer bytes than a step copies: it ends) */
                            churn(db, &m, 2, clock);
                    }
                }
                compactions++;
                check_all(db, &m, "compacted");
            }
        }
        if (clock) /* (expired keys hidden alike after a reopen) */
            now += 0;
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        check_image(path, &sealed);
        /* reopened: from the checkpoint, and reading everything */
        o.flags = round % 2 ? HXQ_OPEN_CHECK_ALL : 0;
        HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
        check_all(db, &m, "reopened");
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    }
    hxtests_note("%d compactions; %d sealed records seen in the images, every nonce once",
                 compactions, sealed);
    HXCHECK(sealed > 500);
}

HXTEST(a_model_on_an_encrypted_database, .timeout_ms = 300000)
{
    model_body(0);
}

HXTEST(a_model_on_an_11_0_database, .timeout_ms = 300000)
{
    model_body(11);
}

HXTEST(a_model_on_an_encrypted_12_0_database, .timeout_ms = 300000)
{
    model_body(12);
}

/* ---- keys ------------------------------------------------------------------------------------- */

HXTEST(the_key_must_be_the_one)
{
    hxq_crypto a = make_key(1), b = make_key(2);
    const char *p = test_path("enc_keys.db");
    char path[1024], plain[1024];
    hxq_db *db = NULL;
    char got[16];
    uint32_t n = 0;
    snprintf(path, sizeof path, "%s", p);
    snprintf(plain, sizeof plain, "%s", test_path("enc_plain.db"));
    HXREQUIRE_EQ_INT(open_k(path, &a, HXQ_OPEN_CREATE, 0, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "k", 1, "secret", 6), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_INT(open_k(path, &b, 0, 0, &db), HXQ_E_KEY);  /* the wrong key */
    HXCHECK_EQ_INT(open_k(path, NULL, 0, 0, &db), HXQ_E_KEY); /* none */
    HXCHECK_EQ_INT(open_k(path, &b, HXQ_OPEN_READONLY, 0, &db), HXQ_E_KEY);
    HXREQUIRE_EQ_INT(open_k(path, &a, HXQ_OPEN_READONLY, 0, &db), HXQ_OK); /* (no random) */
    HXCHECK_EQ_INT(hxq_get(db, "k", 1, got, sizeof got, &n), HXQ_OK);
    HXCHECK(n == 6 && memcmp(got, "secret", 6) == 0);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    /* a key for a database that is not encrypted */
    HXREQUIRE_EQ_INT(open_k(plain, NULL, HXQ_OPEN_CREATE, 0, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "k", 1, "v", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_INT(open_k(plain, &a, 0, 0, &db), HXQ_E_KEY);
    /* a shared reader needs the key too */
    HXCHECK_EQ_INT(open_k(path, &b, HXQ_OPEN_SHARED, 0, &db), HXQ_E_KEY);
    HXCHECK_EQ_INT(open_k(path, NULL, HXQ_OPEN_SHARED, 0, &db), HXQ_E_KEY);
    HXREQUIRE_EQ_INT(open_k(path, &a, HXQ_OPEN_SHARED, 0, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(db, "k", 1, got, sizeof got, &n), HXQ_OK);
    HXCHECK(n == 6 && memcmp(got, "secret", 6) == 0);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_STR(hxq_status_str(HXQ_E_KEY),
                   "wrong key (or a key missing, or given for a database not encrypted)");
}

HXTEST(a_value_at_the_limit)
{
    hxq_crypto a = make_key(3);
    hxq_options o;
    hxq_db *db = NULL;
    uint8_t v[100], got[100];
    uint32_t n = 0;
    const char *p = test_path("enc_limit.db");
    char path[1024];
    snprintf(path, sizeof path, "%s", p);
    memset(v, 'x', sizeof v);
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    o.crypto = &a;
    o.max_value_len = 100; /* (the seal does not count) */
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_put(db, "k", 1, v, 100), HXQ_OK);
    HXCHECK_EQ_INT(hxq_put(db, "j", 1, v, 101), HXQ_E_TOO_LARGE);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    o.flags = HXQ_OPEN_CHECK_ALL;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(db, "k", 1, got, sizeof got, &n), HXQ_OK);
    HXCHECK_EQ_UINT(n, 100);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
}

/* ---- damage ----------------------------------------------------------------------------------- */

#define SMALL 6

static const char *const small_vals[SMALL] = { "alpha", "bravo-bravo", "charlie", "", "echo",
                                                 "foxtrot-foxtrot-foxtrot" };

/* A small encrypted image: puts, a delete, a transaction, a checkpoint,
 * more puts, synced. The keys k0..k5 hold small_vals (k3: deleted). */
static size_t small_image(const char *p, uint8_t *img, size_t cap)
{
    hxq_crypto a = make_key(4);
    hxq_db *db = NULL;
    int k;
    HXREQUIRE_EQ_INT(open_k(p, &a, HXQ_OPEN_CREATE, 0, &db), HXQ_OK);
    for (k = 0; k < 3; k++) {
        char kb[16];
        sprintf(kb, "k%d", k);
        HXREQUIRE_EQ_INT(hxq_put(db, kb, 2, small_vals[k], (uint32_t)strlen(small_vals[k])), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_put(db, "k3", 2, "gone", 4), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_delete(db, "k3", 2), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "k4", 2, small_vals[4], 4), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "k5", 2, small_vals[5], (uint32_t)strlen(small_vals[5])),
                     HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    return slurp(p, img, cap);
}

/* Open img (as the file at p) and read every key: 1 if the store gave
 * nothing but the small image's data (a key absent, or an error, is fine;
 * another value is not). *opened: whether the open succeeded. */
static int only_true_data(const char *p, const uint8_t *img, size_t n, uint32_t flags, int *opened)
{
    hxq_crypto a = make_key(4);
    hxq_db *db = NULL;
    int k, ok = 1;
    hxq_iter *it;
    spit(p, img, n);
    *opened = open_k(p, &a, flags, 0, &db) == HXQ_OK;
    if (!*opened)
        return 1;
    for (k = 0; k < SMALL; k++) {
        char kb[16], got[64];
        uint32_t gn = 0;
        hxq_status s;
        sprintf(kb, "k%d", k);
        s = hxq_get(db, kb, 2, got, sizeof got, &gn);
        if (s == HXQ_OK && (k == 3 || gn != strlen(small_vals[k]) ||
                            memcmp(got, small_vals[k], gn) != 0))
            ok = 0;
    }
    if (hxq_iter_open(db, &it) == HXQ_OK) {
        const void *key;
        uint32_t kl, vl;
        while (hxq_iter_next(it, &key, &kl, &vl) == HXQ_OK) {
            char got[64];
            int kk = kl == 2 && ((const char *)key)[0] == 'k' ? ((const char *)key)[1] - '0' : -1;
            if (kk < 0 || kk >= SMALL || kk == 3)
                ok = 0;
            else if (hxq_iter_value(it, got, sizeof got, &vl) == HXQ_OK &&
                     (vl != strlen(small_vals[kk]) || memcmp(got, small_vals[kk], vl) != 0))
                ok = 0;
        }
        hxq_iter_close(it);
    }
    hxq_close(db);
    return ok;
}

HXTEST(every_byte_changed, .timeout_ms = 300000)
{
    static uint8_t img[8192], bad[8192];
    const char *p = test_path("enc_bytes.db");
    char path[1024];
    size_t n, i;
    int opened = 0, refused = 0, wrong = 0;
    snprintf(path, sizeof path, "%s", p);
    n = small_image(path, img, sizeof img);
    HXREQUIRE(n > 200 && n < sizeof img);
    for (i = 0; i < n; i++) {
        int o;
        memcpy(bad, img, n);
        bad[i] ^= (uint8_t)(1u << (i % 8));
        if (!only_true_data(path, bad, n, i % 3 ? 0 : HXQ_OPEN_CHECK_ALL, &o))
            wrong++;
        opened += o;
        refused += !o;
    }
    hxtests_note("%u bytes changed in turn: %d opens refused, %d opened (no other data in any)",
                 (unsigned)n, refused, opened);
    HXCHECK_EQ_INT(wrong, 0);
}

/* The same, but each change in a record made whole again for its CRC: only
 * the tag can tell. Every one must be refused by an open that reads every
 * record (or the KEY record's check). */
HXTEST(changed_bytes_with_their_crc_made_right, .timeout_ms = 300000)
{
    static uint8_t img[8192], bad[8192];
    static rec_at rs[64];
    const char *p = test_path("enc_crc.db");
    char path[1024];
    size_t n, k, nr, i;
    int tried = 0, wrong = 0, missed = 0;
    snprintf(path, sizeof path, "%s", p);
    n = small_image(path, img, sizeof img);
    nr = records(img, n, rs, 64);
    HXREQUIRE(nr > 8);
    for (k = 0; k < nr; k++) {
        const hxq_record *r = &rs[k].r;
        if (r->op != HXQ_OP_PUT && r->op != HXQ_OP_DELETE && r->op != HXQ_OP_CHECKPOINT &&
            r->op != HXQ_OP_KEY && r->op != HXQ_OP_SYNC && r->op != HXQ_OP_COMMIT)
            continue;
        for (i = 0; i < rs[k].size; i++) {
            uint8_t *rec;
            int o;
            if (i >= 16 && i < 20)
                continue; /* (the CRC itself) */
            memcpy(bad, img, n);
            rec = bad + rs[k].off;
            rec[i] ^= (uint8_t)(1u << (i % 8));
            hxq__put_u32(rec + 16, hxq__crc32c(hxq__crc32c(0, rec, 16), rec + 20,
                                              (size_t)rs[k].size - 20));
            if (!only_true_data(path, bad, n, HXQ_OPEN_CHECK_ALL, &o))
                wrong++;
            if (o && !(i < 16 && (r->op == HXQ_OP_KEY || k == nr - 1)) && !(k == nr - 1 && i < 36)) {
                /* (the last marker, no longer one: a log cut before it) */
                missed++;
                if (missed < 4)
                    hxtests_note("record %u (op %d), byte %u: not refused", (unsigned)k, r->op,
                                 (unsigned)i);
            }
            tried++;
        }
    }
    for (i = 0; i < HXQ_HEADER_SIZE - 4; i++) { /* the file's header */
        int o;
        memcpy(bad, img, n);
        bad[i] ^= (uint8_t)(1u << (i % 8));
        hxq__put_u32(bad + 28, hxq__crc32c(0, bad, 28));
        (void)only_true_data(path, bad, n, i % 2 ? HXQ_OPEN_CHECK_ALL : 0, &o);
        if (o)
            hxtests_note("header byte %u: not refused", (unsigned)i);
        HXCHECK(!o);
    }
    hxtests_note("%d bytes of sealed records changed, CRCs made right: every open refused", tried);
    HXCHECK_EQ_INT(wrong, 0);
    HXCHECK_EQ_INT(missed, 0);
}

/* A live record's value changed in the file while the database is open
 * (its CRC made right): a compaction copying it must refuse it, never
 * write it again under a tag of its own. */
HXTEST(a_compaction_refuses_a_record_changed_under_it, .timeout_ms = 300000)
{
    static uint8_t img[8192], bad[8192];
    static rec_at rs[64];
    const char *p = test_path("enc_cpchk.db");
    char path[1024];
    hxq_crypto a = make_key(4);
    size_t n, nr, k, i;
    int tried = 0, refused = 0, wrong = 0, puts = 0;
    snprintf(path, sizeof path, "%s", p);
    n = small_image(path, img, sizeof img);
    nr = records(img, n, rs, 64);
    HXREQUIRE(nr > 8);
    for (k = 0; k < nr; k++) {
        const hxq_record *r = &rs[k].r;
        uint64_t from = HXQ_RECORD_HEADER_SIZE + (uint64_t)r->klen;
        if (r->op != HXQ_OP_PUT || puts++ == 3)
            continue; /* (the fourth, k3's, is deleted: no compaction reads it) */
        for (i = (size_t)from; i < rs[k].size; i++) {
            hxq_db *db = NULL;
            uint8_t *rec;
            FILE *f;
            hxq_status s;
            int o;
            spit(path, img, n);
            HXREQUIRE_EQ_INT(open_k(path, &a, 0, 0, &db), HXQ_OK);
            memcpy(bad, img, n);
            rec = bad + rs[k].off;
            rec[i] ^= (uint8_t)(1u << (i % 8));
            hxq__put_u32(rec + 16, hxq__crc32c(hxq__crc32c(0, rec, 16), rec + 20,
                                              (size_t)rs[k].size - 20));
            f = fopen(path, "r+b"); /* (in place, under the open handle) */
            HXREQUIRE(f != NULL);
            HXREQUIRE_EQ_INT(fseek(f, (long)rs[k].off, SEEK_SET), 0);
            HXREQUIRE_EQ_UINT(fwrite(rec, 1, (size_t)rs[k].size, f), rs[k].size);
            fclose(f);
            s = hxq_compact(db);
            hxq_close(db);
            if (s == HXQ_E_CORRUPT)
                refused++;

            else if (s == HXQ_OK) { /* (then the copy must hold only true data) */
                size_t m = slurp(path, bad, sizeof bad);
                if (!only_true_data(path, bad, m, HXQ_OPEN_CHECK_ALL, &o))
                    wrong++;
            }
            tried++;
        }
    }
    hxtests_note("%d bytes of live values changed under an open handle: %d compactions refused",
                 tried, refused);
    HXCHECK_EQ_INT(wrong, 0);
    HXCHECK_EQ_INT(refused, tried);
}

/* The same, by the other readers of records: the feed, a snapshot's ordered
 * iterator and a snapshot's copy each stop there with HXQ_E_CORRUPT. */
HXTEST(readers_refuse_a_record_changed_under_them, .timeout_ms = 300000)
{
    static uint8_t img[8192], rec[8192];
    static rec_at rs[64];
    const char *p = test_path("enc_rdchk.db");
    char path[1024];
    hxq_crypto a = make_key(4);
    size_t n, nr, k, i;
    int tried = 0, by_feed = 0, by_iter = 0, by_copy = 0, puts = 0;
    snprintf(path, sizeof path, "%s", p);
    n = small_image(path, img, sizeof img);
    nr = records(img, n, rs, 64);
    HXREQUIRE(nr > 8);
    for (k = 0; k < nr; k++) {
        if (rs[k].r.op != HXQ_OP_PUT || puts++ == 3)
            continue; /* (the fourth is deleted: no snapshot reads it) */
        for (i = HXQ_RECORD_HEADER_SIZE; i < rs[k].size; i++) {
            hxq_db *db = NULL;
            hxq_feed *f = NULL;
            hxq_snap *sn = NULL;
            hxq_iter *it = NULL;
            hxq_storage dst;
            hxq_change ch;
            const void *key;
            uint32_t kl, vl;
            int done = 0;
            hxq_status s;
            FILE *fp;
            spit(path, img, n);
            HXREQUIRE_EQ_INT(open_k(path, &a, 0, 0, &db), HXQ_OK);
            memcpy(rec, img + rs[k].off, (size_t)rs[k].size);
            rec[i] ^= (uint8_t)(1u << (i % 8));
            hxq__put_u32(rec + 16, hxq__crc32c(hxq__crc32c(0, rec, 16), rec + 20,
                                              (size_t)rs[k].size - 20));
            fp = fopen(path, "r+b");
            HXREQUIRE(fp != NULL);
            HXREQUIRE_EQ_INT(fseek(fp, (long)rs[k].off, SEEK_SET), 0);
            HXREQUIRE_EQ_UINT(fwrite(rec, 1, (size_t)rs[k].size, fp), rs[k].size);
            fclose(fp);
            tried++;

            HXREQUIRE_EQ_INT(hxq_feed_open(db, NULL, &f), HXQ_OK);
            while ((s = hxq_feed_next(f, &ch)) == HXQ_OK)
                ;
            by_feed += s == HXQ_E_CORRUPT;
            hxq_feed_close(f);

            HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
            s = hxq_snap_iter_open_range(sn, NULL, 0, NULL, 0, 0, &it);
            if (s == HXQ_OK) {
                while ((s = hxq_iter_next(it, &key, &kl, &vl)) == HXQ_OK)
                    ;
                hxq_iter_close(it);
            }
            by_iter += s == HXQ_E_CORRUPT;

            HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &dst), HXQ_OK);
            s = hxq_snap_copy_begin(sn, &dst);
            while (s == HXQ_OK && !done)
                s = hxq_snap_copy_step(sn, 4096, &done);
            by_copy += s == HXQ_E_CORRUPT;
            hxq_snap_close(sn);
            dst.close(dst.ctx);
            hxq_close(db);
        }
    }
    hxtests_note("%d bytes changed: the feed refused %d, an ordered snapshot %d, a copy %d",
                 tried, by_feed, by_iter, by_copy);
    HXCHECK(tried > 100);
    HXCHECK_EQ_INT(by_feed, tried);
    HXCHECK_EQ_INT(by_iter, tried);
    HXCHECK_EQ_INT(by_copy, tried);
}

HXTEST(records_swapped_or_moved)
{
    static uint8_t img[8192], bad[8192];
    static rec_at rs[64];
    const char *p = test_path("enc_swap.db");
    char path[1024];
    size_t n, nr, i, j;
    int swapped = 0;
    snprintf(path, sizeof path, "%s", p);
    n = small_image(path, img, sizeof img);
    nr = records(img, n, rs, 64);
    for (i = 0; i < nr; i++)
        for (j = i + 1; j < nr; j++) {
            int o;
            if (rs[i].r.op != HXQ_OP_PUT || rs[j].r.op != HXQ_OP_PUT || rs[i].size != rs[j].size)
                continue;
            memcpy(bad, img, n);
            memcpy(bad + rs[i].off, img + rs[j].off, (size_t)rs[i].size);
            memcpy(bad + rs[j].off, img + rs[i].off, (size_t)rs[i].size);
            HXCHECK(only_true_data(path, bad, n, 0, &o));
            HXCHECK(only_true_data(path, bad, n, HXQ_OPEN_CHECK_ALL, &o));
            HXCHECK(!o); /* each record's CRC holds; its offset does not */
            swapped++;
        }
    hxtests_note("%d pairs of records swapped", swapped);
    HXCHECK(swapped > 0);
}

/* ---- compactions that change the cipher -------------------------------------------------------- */

static void fill(hxq_db *db, int n)
{
    int k;
    for (k = 0; k < n; k++) {
        char kb[16], vb[64];
        uint32_t kl = kname(k, kb);
        HXREQUIRE_EQ_INT(hxq_put(db, kb, kl, vb, (uint32_t)sprintf(vb, "SECRET-%03d", k)), HXQ_OK);
    }
}

static int all_there(hxq_db *db, int n)
{
    int k;
    for (k = 0; k < n; k++) {
        char kb[16], vb[64], got[64];
        uint32_t kl = kname(k, kb), gn = 0, vn = (uint32_t)sprintf(vb, "SECRET-%03d", k);
        if (hxq_get(db, kb, kl, got, sizeof got, &gn) != HXQ_OK || gn != vn ||
            memcmp(got, vb, vn) != 0)
            return 0;
    }
    return 1;
}

HXTEST(compactions_encrypt_decrypt_and_rekey)
{
    static uint8_t img[1 << 20];
    hxq_crypto a = make_key(5), b = make_key(6);
    const char *p = test_path("enc_rekey.db");
    char path[1024];
    hxq_db *db = NULL;
    size_t n;
    int done = 0;
    snprintf(path, sizeof path, "%s", p);
    HXREQUIRE_EQ_INT(open_k(path, NULL, HXQ_OPEN_CREATE, 0, &db), HXQ_OK);
    fill(db, 200);
    /* encrypted under a */
    HXREQUIRE_EQ_INT(hxq_compact_crypto(db, &a), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq__db_major(db), HXQ_FORMAT_CHAINED);
    HXCHECK(all_there(db, 200));
    HXREQUIRE_EQ_INT(hxq_put(db, "after", 5, "SECRET-x", 8), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    n = slurp(path, img, sizeof img);
    HXCHECK(!has(img, n, "SECRET"));
    HXCHECK_EQ_INT(open_k(path, NULL, 0, 0, &db), HXQ_E_KEY);
    HXREQUIRE_EQ_INT(open_k(path, &a, 0, 0, &db), HXQ_OK);
    HXCHECK(all_there(db, 200));
    /* rekeyed to b, in steps with writes between */
    HXREQUIRE_EQ_INT(hxq_compact_crypto(db, &b), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_compact_crypto(db, NULL), HXQ_E_BUSY);
    while (!done) {
        HXREQUIRE_EQ_INT(hxq_compact_step(db, 500, &done), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_put(db, "during", 6, "SECRET-d", 8), HXQ_OK);
    }
    HXCHECK(all_there(db, 200));
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_INT(open_k(path, &a, 0, 0, &db), HXQ_E_KEY);
    HXREQUIRE_EQ_INT(open_k(path, &b, HXQ_OPEN_CHECK_ALL, 0, &db), HXQ_OK);
    HXCHECK(all_there(db, 200));
    {
        char got[16];
        uint32_t gn = 0;
        HXCHECK_EQ_INT(hxq_get(db, "during", 6, got, sizeof got, &gn), HXQ_OK);
        HXCHECK_EQ_INT(hxq_get(db, "after", 5, got, sizeof got, &gn), HXQ_OK);
    }
    /* decrypted: a plain 10.0 (it is what it would be without encryption) */
    HXREQUIRE_EQ_INT(hxq_compact_crypto(db, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
    HXCHECK(!hxq__db_encrypted(db));
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_INT(open_k(path, &b, 0, 0, &db), HXQ_E_KEY);
    HXREQUIRE_EQ_INT(open_k(path, NULL, HXQ_OPEN_CHECK_ALL, 0, &db), HXQ_OK);
    HXCHECK(all_there(db, 200));
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    n = slurp(path, img, sizeof img);
    HXCHECK(has(img, n, "SECRET-007"));
    /* onto another storage: a RAM copy, encrypted, opened from it */
    {
        hxq_storage ram;
        hxq_options o;
        HXREQUIRE_EQ_INT(open_k(path, NULL, 0, 0, &db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &ram), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_compact_crypto(db, &a), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_compact_to(db, &ram), HXQ_OK);
        HXCHECK(all_there(db, 200));
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK); /* (the RAM copy is the handle's now) */
        (void)o;
    }
}

/* Every step between formats, by compactions, with a key and without: 12.0
 * is either (the header's flag says), stays 12.0, and is what
 * hxq_options.format asks for; every way of reading a 12.0 one. */
HXTEST(formats_with_a_key_and_without)
{
    static const struct
    {
        uint32_t format, flags; /* asked for at the second open */
        int from_key, to_key;
        uint32_t from, want;
    } steps[] = {
        { 0, 0, 0, 0, 0, 4 },   { 12, 0, 0, 0, 0, 12 },  { 12, 0, 0, 1, 0, 13 },
        { 0, 0, 0, 1, 0, 13 },  { 11, 0, 1, 1, 0, 13 },  { 12, 0, 1, 1, 0, 13 },
        { 0, 0, 1, 0, 0, 12 },  { 13, 0, 1, 0, 0, 12 },  { 13, 0, 1, 1, 0, 13 },
        /* from files of before 13.0 */
        { 0, 0, 1, 1, 11, 13 }, { 11, 0, 1, 1, 11, 13 }, { 0, 0, 1, 1, 12, 13 },
        { 0, 0, 1, 0, 11, 10 }, { 11, 0, 1, 0, 11, 10 }, { 12, 0, 1, 0, 11, 12 },
        { 0, 0, 1, 0, 12, 12 }, { 11, 0, 1, 0, 12, 12 }, { 13, 0, 1, 0, 11, 12 },
        { 0, 0, 0, 0, 12, 12 }, { 0, 0, 0, 1, 12, 13 },  { 7, 0, 0, 0, 0, 7 },
        { 5, 0, 0, 0, 7, 7 },   { 9, 0, 0, 0, 7, 9 },    { 4, 0, 0, 0, 10, 10 },
        { 6, HXQ_OPEN_COMPOUND_INDEXES, 0, 0, 0, 10 },
        { 12, HXQ_OPEN_COMPOUND_INDEXES, 0, 0, 0, 12 },
    };
    hxq_crypto a = make_key(5), b = make_key(6);
    char path[1024];
    size_t i;
    snprintf(path, sizeof path, "%s", test_path("enc_formats.db"));
    for (i = 0; i < sizeof steps / sizeof *steps; i++) {
        hxq_options o;
        hxq_db *db = NULL, *r = NULL;
        hxq_stats st;
        int how;
        for (how = 0; how < 2; how++) { /* a compaction whole, and in steps */
            uint32_t from = steps[i].from ? steps[i].from : steps[i].from_key ? 13 : 4;
            int done = 0;
            remove(path);
            hxq_options_init(&o);
            o.flags = HXQ_OPEN_CREATE;
            o.format = steps[i].from;
            o.crypto = steps[i].from_key ? &a : NULL;
            if (steps[i].from_key && steps[i].from) {
                uint8_t img[TK_OLD_SIZE];
                tk_old_image(img, &a, (uint16_t)steps[i].from);
                spit(path, img, sizeof img);
            }
            HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
            fill(db, 60);
            HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
            HXCHECK_EQ_UINT(st.format_major, from);
            HXCHECK_EQ_UINT(st.encrypted, (uint32_t)steps[i].from_key);
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            o.format = steps[i].format;
            o.flags = steps[i].flags;
            HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
            HXCHECK_EQ_UINT(st.format_major, from); /* (an open converts nothing) */
            if (steps[i].from_key != steps[i].to_key || how)
                HXREQUIRE_EQ_INT(hxq_compact_crypto(db, steps[i].to_key ? &b : NULL), HXQ_OK);
            if (!how) {
                HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
            } else {
                HXREQUIRE_EQ_INT(hxq_compact_begin(db), HXQ_OK);
                while (!done)
                    HXREQUIRE_EQ_INT(hxq_compact_step(db, 900, &done), HXQ_OK);
            }
            HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
            HXCHECK_EQ_UINT(st.format_major, steps[i].want);
            HXCHECK_EQ_UINT(st.encrypted, (uint32_t)steps[i].to_key);
            HXREQUIRE_EQ_INT(hxq_put(db, "more", 4, "SECRET-m", 8), HXQ_OK);
            HXCHECK(all_there(db, 60));
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            /* opened again, everything read; with the key it has, or none */
            o.format = 0;
            o.flags = HXQ_OPEN_CHECK_ALL;
            o.crypto = steps[i].to_key ? NULL : &b;
            HXCHECK_EQ_INT(hxq_open(path, &o, &db), HXQ_E_KEY);
            o.crypto = !steps[i].to_key                              ? NULL
                       : steps[i].from_key == steps[i].to_key && !how ? &a
                                                                      : &b;
            HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
            HXCHECK(all_there(db, 60));
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
            { /* a shared reader; a replica; a snapshot's copy */
                hxq_options so = o;
                hxq_storage ram;
                hxq_snap *sn = NULL;
                hxq_db *cp = NULL;
                so.flags = HXQ_OPEN_SHARED;
                HXREQUIRE_EQ_INT(hxq_open(path, &so, &r), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_put(db, "last", 4, "SECRET-l", 8), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
                HXCHECK_EQ_INT(hxq_refresh(r), HXQ_OK);
                HXCHECK(all_there(r, 60) && hxq_count(r) == hxq_count(db));
                HXREQUIRE_EQ_INT(hxq_close(r), HXQ_OK);
                so.flags = HXQ_OPEN_RAM;
                HXREQUIRE_EQ_INT(hxq_open(NULL, &so, &r), HXQ_OK);
                HXCHECK_EQ_INT(hxq_replicate(db, r, 0, NULL), HXQ_OK);
                HXCHECK(all_there(r, 60));
                HXREQUIRE_EQ_INT(hxq_close(r), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &ram), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_snap_copy_to(sn, &ram), HXQ_OK);
                hxq_snap_close(sn);
                so.flags = 0;
                so.storage = &ram;
                HXREQUIRE_EQ_INT(hxq_open(NULL, &so, &cp), HXQ_OK);
                HXCHECK(all_there(cp, 60));
                HXREQUIRE_EQ_INT(hxq_get_stats(cp, &st), HXQ_OK);
                HXCHECK_EQ_UINT(st.format_major, steps[i].want);
                HXCHECK_EQ_UINT(st.encrypted, (uint32_t)steps[i].to_key);
                HXREQUIRE_EQ_INT(hxq_close(cp), HXQ_OK);
            }
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        }
    }
    { /* formats that cannot be asked for */
        static const uint32_t bad[] = { 1, 2, 3, 11, 13, 14, 99 };
        hxq_options o;
        hxq_db *db = NULL;
        hxq_options_init(&o);
        o.flags = HXQ_OPEN_RAM;
        for (i = 0; i < sizeof bad / sizeof *bad; i++) {
            o.format = bad[i];
            HXCHECK_EQ_INT(hxq_open(NULL, &o, &db), HXQ_E_INVALID);
        }
    }
}

/* ---- the random source ----------------------------------------------------------------------------- */

HXTEST(a_random_source_that_fails)
{
    hxq_crypto a = make_key(7);
    const char *p = test_path("enc_rand.db");
    char path[1024];
    hxq_db *db = NULL;
    uint8_t buf[64];
    int calls;
    snprintf(path, sizeof path, "%s", p);
    tr.fail = 1;
    HXCHECK_EQ_INT(open_k(path, &a, HXQ_OPEN_CREATE, 0, &db), HXQ_E_IO); /* (no salt) */
    tr.fail = 0;
    HXREQUIRE_EQ_INT(open_k(path, &a, HXQ_OPEN_CREATE, 0, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    /* a writer draws its nonces' prefix when it first writes */
    HXREQUIRE_EQ_INT(open_k(path, &a, 0, 0, &db), HXQ_OK);
    tr.fail = 1;
    HXCHECK_EQ_INT(hxq_put(db, "k", 1, "v", 1), HXQ_E_IO);
    HXCHECK_EQ_INT(hxq_get(db, "k", 1, buf, sizeof buf, NULL), HXQ_NOT_FOUND); /* nothing */
    tr.fail = 0;
    calls = tr.calls;
    HXCHECK_EQ_INT(hxq_put(db, "k", 1, "v", 1), HXQ_OK);
    HXCHECK_EQ_INT(hxq_put(db, "j", 1, "w", 1), HXQ_OK);
    HXCHECK_EQ_INT(tr.calls, calls + 1); /* (once a writer, then a count) */
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    /* and a compaction's copy draws its salt */
    HXREQUIRE_EQ_INT(open_k(path, &a, 0, 0, &db), HXQ_OK);
    tr.fail = 1;
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_E_IO);
    tr.fail = 0;
    HXCHECK_EQ_INT(hxq_get(db, "k", 1, buf, sizeof buf, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(db, "j", 1, buf, sizeof buf, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    /* the operating system's */
    memset(buf, 0, sizeof buf);
    HXCHECK_EQ_INT(hxq_random_os(NULL, buf, sizeof buf), 0);
    {
        size_t i, zero = 0;
        for (i = 0; i < sizeof buf; i++)
            zero += buf[i] == 0;
        HXCHECK(zero < 10);
    }
}

/* A rolled back write's offset written again: another nonce (the count
 * goes on); a new writer: another prefix. */
HXTEST(nonces_after_a_rollback_and_a_reopen)
{
    hxq_crypto a = make_key(8);
    const char *p = test_path("enc_nonce.db");
    char path[1024];
    hxq_db *db = NULL;
    static uint8_t img[1 << 16];
    size_t n;
    int count;
    snprintf(path, sizeof path, "%s", p);
    HXREQUIRE_EQ_INT(open_k(path, &a, HXQ_OPEN_CREATE, 0, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "k", 1, "one", 3), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "k", 1, "two", 3), HXQ_OK); /* (where "one" was) */
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(open_k(path, &a, 0, 0, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "k", 1, "three", 5), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    n = slurp(path, img, sizeof img);
    HXCHECK(nonces_distinct(img, n, &count));
    HXCHECK(count >= 2);
}

/* ---- what someone who can write the file can do (docs/CRYPTO.md) ---------------------------- */

/*
 * Forgeries made without the key. On 13.0 each is refused; 11.0 (and an
 * encrypted 12.0), whose header, COMMITs and markers have no tag, still
 * takes them, which is pinned: docs/CRYPTO.md says so. What works on 13.0
 * too is in the tests called limit_.
 */
#define REFUSED "!"

/* A marker at `at`, naming no checkpoint (an open then reads all), its CRC
 * right; 13.0: its seal that of the image's first marker, a true one. */
static size_t forge_marker(uint8_t *img, uint64_t at)
{
    uint16_t major = hxq__get_u16(img + 8);
    size_t size = hxq__sync_size(major);
    uint8_t m[HXQ_SYNC_MAX_SIZE];
    hxq__sync_encode_m(m, major, at, 0);
    if (major >= HXQ_FORMAT_CHAINED) {
        memcpy(m + size - HXQ_SEAL, img + HXQ_HEADER_SIZE + HXQ_KEY_SIZE + size - HXQ_SEAL,
               HXQ_SEAL);
        hxq__put_u32(m + 16, hxq__crc32c(hxq__crc32c(0, m, 16), m + 20, size - 20));
    }
    memcpy(img + at, m, size);
    return size;
}

/* A COMMIT at `at`, the same way. */
static size_t forge_commit(uint8_t *img, uint64_t at, uint64_t txn, uint64_t first)
{
    uint16_t major = hxq__get_u16(img + 8);
    size_t size = hxq__commit_size(major);
    hxq__commit_encode_m(img + at, major, txn, first);
    return size;
}

/* k's value in img, opened with every check: "" if absent, REFUSED. */
static const char *value_in(const char *p, const uint8_t *img, size_t n, const char *k)
{
    static char got[256];
    hxq_crypto a = make_key(9);
    hxq_db *db = NULL;
    uint32_t gn = 0;
    hxq_status s;
    spit(p, img, n);
    if (open_k(p, &a, HXQ_OPEN_READONLY | HXQ_OPEN_CHECK_ALL, 0, &db) != HXQ_OK)
        return REFUSED;
    s = hxq_get(db, k, (uint32_t)strlen(k), got, sizeof got - 1, &gn);
    hxq_close(db);
    if (s == HXQ_NOT_FOUND)
        return "";
    if (s != HXQ_OK)
        return REFUSED;
    got[gn] = 0;
    return got;
}

/* A new database of format major (11, 12, 13) under make_key(9). */
static hxq_db *forge_db(char *path, size_t cap, const char *name, uint16_t major)
{
    hxq_crypto a = make_key(9);
    hxq_db *db = NULL;
    snprintf(path, cap, "%s", test_path(name));
    if (major != HXQ_FORMAT_CHAINED) {
        uint8_t img[TK_OLD_SIZE];
        tk_old_image(img, &a, major);
        spit(path, img, sizeof img);
    }
    HXREQUIRE_EQ_INT(open_k(path, &a, HXQ_OPEN_CREATE, 0, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq__db_major(db), major);
    return db;
}

static const uint16_t forged_majors[] = { 11, 12, 13 };
#define FORGED_MAJORS (sizeof forged_majors / sizeof *forged_majors)

/* A file cut at a record's end is an older state, as a power cut leaves it:
 * no format can tell (docs/CRYPTO.md, L1). One made to look synced there,
 * by a marker, 13.0 refuses. */
HXTEST(limit_cut_and_forged_markers)
{
    static uint8_t img[8192];
    static rec_at rs[64];
    size_t v;
    for (v = 0; v < FORGED_MAJORS; v++) {
        int chained = forged_majors[v] >= HXQ_FORMAT_CHAINED;
        char path[1024];
        size_t n, nr;
        hxq_db *db = forge_db(path, sizeof path, "enc_l1.db", forged_majors[v]);
        HXREQUIRE_EQ_INT(hxq_put(db, "k", 1, "one", 3), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_put(db, "k", 1, "two", 3), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        n = slurp(path, img, sizeof img);
        nr = records(img, n, rs, 64);
        HXREQUIRE(nr >= 4 && rs[2].r.op == HXQ_OP_PUT && rs[3].r.op == HXQ_OP_PUT);
        HXCHECK_EQ_STR(value_in(path, img, n, "k"), "two");
        HXCHECK_EQ_STR(value_in(path, img, (size_t)rs[3].off, "k"), "one");
        HXCHECK_EQ_STR(value_in(path, img, (size_t)rs[2].off, "k"), "");
        HXCHECK_EQ_STR(value_in(path, img, (size_t)(rs[3].off + forge_marker(img, rs[3].off)), "k"),
                       chained ? REFUSED : "one");
    }
}

/* Records written over with markers, those after them kept: a key's older
 * value, or a deleted key, back. (The records are of two markers' size.) */
HXTEST(a_record_left_out)
{
    static uint8_t img[8192], was[8192];
    static rec_at rs[64];
    size_t v;
    for (v = 0; v < FORGED_MAJORS; v++) {
        int chained = forged_majors[v] >= HXQ_FORMAT_CHAINED, hit = 0;
        uint32_t two = 2 * (uint32_t)hxq__sync_size(forged_majors[v]);
        uint32_t dl = two - 48, vl = two - 50;
        char path[1024], dkey[128] = { 0 }, val[128] = { 0 };
        size_t n, nr, i;
        hxq_db *db = forge_db(path, sizeof path, "enc_l2.db", forged_majors[v]);
        memset(dkey, 'd', dl);
        memset(val, 'n', vl);
        HXREQUIRE_EQ_INT(hxq_put(db, "kk", 2, "old", 3), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_put(db, dkey, dl, "deleted", 7), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_put(db, "kk", 2, val, vl), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_delete(db, dkey, dl), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_put(db, "after", 5, "kept", 4), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        n = slurp(path, img, sizeof img);
        nr = records(img, n, rs, 64);
        HXCHECK_EQ_STR(value_in(path, img, n, "kk"), val);
        HXCHECK_EQ_STR(value_in(path, img, n, dkey), "");
        memcpy(was, img, n);
        for (i = 0; i < nr; i++)
            if (rs[i].size == two && (rs[i].r.op == HXQ_OP_PUT || rs[i].r.op == HXQ_OP_DELETE)) {
                forge_marker(img, rs[i].off);
                forge_marker(img, rs[i].off + two / 2);
                hit++;
                if (chained) { /* each alone, too */
                    HXCHECK_EQ_STR(value_in(path, img, n, "after"), REFUSED);
                    memcpy(img, was, n);
                }
            }
        HXREQUIRE_EQ_INT(hit, 2);
        HXCHECK_EQ_STR(value_in(path, img, n, "kk"), chained ? val : "old");
        HXCHECK_EQ_STR(value_in(path, img, n, dkey), chained ? "" : "deleted");
        HXCHECK_EQ_STR(value_in(path, img, n, "after"), "kept");
    }
}

/* A transaction cut short and given a COMMIT: a part of it applied. */
HXTEST(part_of_a_transaction)
{
    static uint8_t img[8192];
    static rec_at rs[64];
    size_t v;
    for (v = 0; v < FORGED_MAJORS; v++) {
        int chained = forged_majors[v] >= HXQ_FORMAT_CHAINED;
        char path[1024];
        size_t n, nr, at;
        hxq_db *db = forge_db(path, sizeof path, "enc_l3.db", forged_majors[v]);
        HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_put(db, "from", 4, "-100", 4), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_put(db, "to", 2, "+100", 4), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        n = slurp(path, img, sizeof img);
        nr = records(img, n, rs, 64);
        HXREQUIRE(nr >= 5 && rs[2].r.txn != 0 && rs[3].r.txn == rs[2].r.txn);
        at = (size_t)rs[3].off;
        HXCHECK_EQ_STR(value_in(path, img, at, "from"), ""); /* (cut alone: dropped whole) */
        at += forge_commit(img, at, rs[2].r.txn, rs[2].off);
        /* (13.0, no marker after: an unfinished transaction at the end, dropped) */
        HXCHECK_EQ_STR(value_in(path, img, at, "from"), chained ? "" : "-100");
        at += forge_marker(img, at);
        HXCHECK_EQ_STR(value_in(path, img, at, "from"), chained ? REFUSED : "-100");
        HXCHECK_EQ_STR(value_in(path, img, at, "to"), chained ? REFUSED : "");
    }
}

/* A record once written at an offset, then rolled back, put back over the
 * one of its size written there since. 13.0 refuses it wherever an open
 * reads past it; before a checkpoint, only HXQ_OPEN_CHECK_ALL does. */
HXTEST(limit_rolled_back_record_put_back)
{
    static uint8_t img[8192], seen[8192];
    static rec_at rs[64];
    size_t v;
    int ckpt;
    for (v = 0; v < FORGED_MAJORS; v++)
        for (ckpt = 0; ckpt < 2; ckpt++) {
            int chained = forged_majors[v] >= HXQ_FORMAT_CHAINED;
            hxq_crypto a = make_key(9);
            char path[1024], got[16];
            uint32_t gn = 0;
            size_t n, nr, m;
            hxq_status s;
            hxq_db *db = forge_db(path, sizeof path, "enc_l4.db", forged_majors[v]);
            HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_put(db, "k", 1, "undone", 6), HXQ_OK);
            m = slurp(path, seen, sizeof seen); /* (someone reads the file now) */
            HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_put(db, "k", 1, "chosen", 6), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
            HXREQUIRE_EQ_INT(ckpt ? hxq_checkpoint(db) : hxq_sync(db), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            n = slurp(path, img, sizeof img);
            nr = records(img, n, rs, 64);
            HXREQUIRE(nr >= 3 && rs[2].r.op == HXQ_OP_PUT);
            HXREQUIRE_EQ_UINT(m, rs[2].off + rs[2].size);
            HXCHECK_EQ_STR(value_in(path, img, n, "k"), "chosen");
            memcpy(img + rs[2].off, seen + rs[2].off, (size_t)rs[2].size);
            if (!chained)
                forge_commit(img, m, hxq__get_u64(seen + rs[2].off + 8), rs[2].off);
            HXCHECK_EQ_STR(value_in(path, img, n, "k"), chained ? REFUSED : "undone");
            spit(path, img, n);
            s = open_k(path, &a, HXQ_OPEN_READONLY, 0, &db);
            if (chained && !ckpt) {
                HXCHECK_EQ_INT(s, HXQ_E_CORRUPT);
                continue;
            }
            HXREQUIRE_EQ_INT(s, HXQ_OK);
            HXCHECK_EQ_INT(hxq_get(db, "k", 1, got, sizeof got, &gn), HXQ_OK);
            HXCHECK(gn == 6 && memcmp(got, "undone", 6) == 0);
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        }
}

/* The header's epoch and format changed. A plain file passed off as
 * encrypted, or an encrypted one as plain, is HXQ_E_KEY with a key. */
HXTEST(the_header_changed)
{
    static uint8_t img[8192];
    size_t v, i, j;
    for (v = 0; v < FORGED_MAJORS; v++) {
        int chained = forged_majors[v] >= HXQ_FORMAT_CHAINED;
        char path[1024];
        size_t n;
        hxq_crypto a = make_key(9);
        hxq_header h;
        hxq_db *db = forge_db(path, sizeof path, "enc_l5.db", forged_majors[v]);
        HXREQUIRE_EQ_INT(hxq_put(db, "k", 1, "v", 1), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        n = slurp(path, img, sizeof img);
        HXREQUIRE_EQ_INT(hxq__header_decode(img, &h), HXQ_OK);
        hxq__header_encode_enc(img, forged_majors[v], h.epoch + 7, 1);
        HXCHECK_EQ_STR(value_in(path, img, n, "k"), chained ? REFUSED : "v");
        for (i = 0; i < FORGED_MAJORS; i++)
            if (i != v) { /* (a 13.0 reader sees no tag in an older file's markers) */
                hxq__header_encode_enc(img, forged_majors[i], h.epoch, 1);
                HXCHECK_EQ_STR(value_in(path, img, n, "k"),
                               chained || forged_majors[i] == 13 ? REFUSED : "v");
            }
        for (i = 4; i <= 12; i++)
            for (j = 0; j < 2; j++) {
                if (i == 11 || (i > 11 && j))
                    continue;
                hxq__header_encode_enc(img, (uint16_t)i, h.epoch, (int)j);
                spit(path, img, n);
                HXCHECK_EQ_INT(open_k(path, &a, 0, 0, &db), HXQ_E_KEY);
            }
    }
}

/* A record before the last checkpoint is checked when it is read, not at
 * the open: a changed key must not read as absent, nor a changed expiry, or
 * a compressed value's length, be given. In every format, encrypted or not. */
HXTEST(damage_never_hides_a_key)
{
    static uint8_t img[16384], bad[16384];
    static rec_at rs[64];
    static const uint16_t majors[] = { 0, 11, 12, 13 }; /* 0: not encrypted */
    size_t v;
    for (v = 0; v < sizeof majors / sizeof *majors; v++) {
        char path[1024], got[600], text[600];
        size_t n, i, at0;
        uint64_t at = 0;
        uint32_t gn;
        hxq_crypto a = make_key(9);
        hxq_options o;
        hxq_db *db = NULL;
        snprintf(path, sizeof path, "%s", test_path("enc_l6.db"));
        if (majors[v] && majors[v] < 13) {
            tk_old_image(img, &a, majors[v]);
            spit(path, img, TK_OLD_SIZE);
        }
        memset(text, 'a', sizeof text);
        now = 100;
        hxq_options_init(&o);
        o.flags = HXQ_OPEN_CREATE;
        o.crypto = majors[v] ? &a : NULL;
        o.clock = test_clock;
        o.compress_min = 64;
        HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_put_expiring(db, "kk", 2, text, sizeof text, 1000), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        n = slurp(path, img, sizeof img);
        at0 = HXQ_HEADER_SIZE;
        if (majors[v]) {
            size_t nr = records(img, n, rs, 64);
            for (i = 0; i < nr && rs[i].r.op != HXQ_OP_PUT; i++)
                ;
            HXREQUIRE(i < nr);
            at0 = (size_t)rs[i].off;
        }
        for (i = 0; i < 2 + 8 + 4; i++) { /* its key, its expiry, its length */
            hxq_status s;
            memcpy(bad, img, n);
            bad[at0 + HXQ_RECORD_HEADER_SIZE + i] ^= 1;
            spit(path, bad, n);
            o.flags = 0;
            HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
            s = hxq_get(db, "kk", 2, got, sizeof got, &gn);
            HXCHECK(s == HXQ_E_CORRUPT || (i >= 10 && s == HXQ_E_TOO_LARGE));
            if (i < 10 || i == 10) /* (a longer one, over the handle's limit, is that) */
                HXCHECK_EQ_INT(hxq_get(db, "kk", 2, NULL, 0, &gn), HXQ_E_CORRUPT);
            HXCHECK_EQ_INT(hxq_exists(db, "kk", 2), HXQ_E_CORRUPT);
            HXCHECK_EQ_INT(hxq_expires(db, "kk", 2, &at), HXQ_E_CORRUPT);
            {
                hxq_snap *sn = NULL;
                HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
                HXCHECK_EQ_INT(hxq_snap_exists(sn, "kk", 2), HXQ_E_CORRUPT);
                hxq_snap_close(sn);
            }
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            o.flags = HXQ_OPEN_CHECK_ALL;
            HXCHECK_EQ_INT(hxq_open(path, &o, &db), HXQ_E_CORRUPT);
        }
    }
}

/* rec's bytes written into the file at p, in place, under an open handle. */
static void poke(const char *p, uint64_t off, const uint8_t *rec, size_t n)
{
    FILE *f = fopen(p, "r+b");
    HXREQUIRE(f != NULL);
    HXREQUIRE_EQ_INT(fseek(f, (long)off, SEEK_SET), 0);
    HXREQUIRE_EQ_UINT(fwrite(rec, 1, n, f), n);
    fclose(f);
}

/* Lookups after a compaction check as those before it did; and a marker or
 * a COMMIT changed under an open handle (its CRC right) stops the feed. */
HXTEST(damage_after_a_compaction_and_in_the_feed)
{
    static uint8_t img[8192], rec[HXQ_SYNC_MAX_SIZE];
    static rec_at rs[64];
    char path[1024], got[16];
    hxq_crypto a = make_key(9);
    hxq_db *db = NULL;
    uint32_t gn;
    size_t n, nr, i, k;
    int stopped = 0, tried = 0;
    snprintf(path, sizeof path, "%s", test_path("enc_after.db"));
    HXREQUIRE_EQ_INT(open_k(path, &a, HXQ_OPEN_CREATE, 0, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "kk", 2, "value", 5), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
    n = slurp(path, img, sizeof img);
    nr = records(img, n, rs, 64);
    for (i = 0; i < nr && rs[i].r.op != HXQ_OP_PUT; i++)
        ;
    HXREQUIRE(i < nr);
    img[rs[i].off + 20] ^= 1;
    poke(path, rs[i].off + 20, img + rs[i].off + 20, 1);
    HXCHECK_EQ_INT(hxq_get(db, "kk", 2, got, sizeof got, &gn), HXQ_E_CORRUPT);
    hxq_close(db);

    remove(path);
    HXREQUIRE_EQ_INT(open_k(path, &a, HXQ_OPEN_CREATE, 0, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "k", 1, "v", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    n = slurp(path, img, sizeof img);
    nr = records(img, n, rs, 64);
    for (i = 0; i < nr; i++) {
        if (rs[i].r.op != HXQ_OP_SYNC && rs[i].r.op != HXQ_OP_COMMIT)
            continue;
        for (k = 20; k < rs[i].size; k++) {
            hxq_feed *f = NULL;
            hxq_change ch;
            hxq_status s;
            memcpy(rec, img + rs[i].off, (size_t)rs[i].size);
            rec[k] ^= 1;
            hxq__put_u32(rec + 16, hxq__crc32c(hxq__crc32c(0, rec, 16), rec + 20,
                                              (size_t)rs[i].size - 20));
            poke(path, rs[i].off, rec, (size_t)rs[i].size);
            s = hxq_feed_open(db, NULL, &f);
            while (s == HXQ_OK)
                s = hxq_feed_next(f, &ch);
            hxq_feed_close(f);
            stopped += s == HXQ_E_CORRUPT;
            tried++;
            poke(path, rs[i].off, img + rs[i].off, (size_t)rs[i].size);
        }
    }
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK(tried > 100);
    HXCHECK_EQ_INT(stopped, tried);
}

/* Two keys of one 64-bit hash (FNV-1a's): each its own, and one put alone
 * does not read as the other. */
HXTEST(two_keys_of_one_hash)
{
    static const char a[] = "8yn0iYCKYHlIj4-BwPqk", b[] = "GReLUrM4wMqfg9yzV3KQ";
    int enc;
    HXREQUIRE_EQ_UINT(hxq__hash64(a, 20), hxq__hash64(b, 20));
    for (enc = 0; enc < 2; enc++) {
        hxq_crypto key = make_key(9);
        hxq_options o;
        hxq_db *db = NULL;
        char got[8];
        uint32_t n = 0;
        hxq_options_init(&o);
        o.flags = HXQ_OPEN_RAM;
        o.crypto = enc ? &key : NULL;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_put(db, a, 20, "A", 1), HXQ_OK);
        HXCHECK_EQ_INT(hxq_get(db, b, 20, got, sizeof got, &n), HXQ_NOT_FOUND);
        HXREQUIRE_EQ_INT(hxq_put(db, b, 20, "B", 1), HXQ_OK);
        HXCHECK_EQ_UINT(hxq_count(db), 2);
        HXCHECK(hxq_get(db, a, 20, got, sizeof got, &n) == HXQ_OK && got[0] == 'A');
        HXCHECK(hxq_get(db, b, 20, got, sizeof got, &n) == HXQ_OK && got[0] == 'B');
        HXREQUIRE_EQ_INT(hxq_delete(db, a, 20), HXQ_OK);
        HXCHECK_EQ_INT(hxq_get(db, a, 20, got, sizeof got, &n), HXQ_NOT_FOUND);
        HXCHECK_EQ_INT(hxq_get(db, b, 20, got, sizeof got, &n), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    }
}

/* A file from before 13.0, never compacted: a shared reader follows it, a
 * replica takes it, and a snapshot's copy is of its format and opens. */
HXTEST(older_files_read_by_everything)
{
    size_t v;
    for (v = 0; v < 2; v++) {
        char path[1024];
        hxq_crypto a = make_key(9);
        hxq_db *db = forge_db(path, sizeof path, "enc_older.db", forged_majors[v]), *r = NULL;
        hxq_options o;
        hxq_snap *sn = NULL;
        hxq_storage ram;
        fill(db, 30);
        HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
        HXREQUIRE_EQ_INT(open_k(path, &a, HXQ_OPEN_SHARED, 0, &r), HXQ_OK);
        fill(db, 60);
        HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
        HXCHECK_EQ_INT(hxq_refresh(r), HXQ_OK);
        HXCHECK(all_there(r, 60));
        HXREQUIRE_EQ_INT(hxq_close(r), HXQ_OK);
        hxq_options_init(&o);
        o.flags = HXQ_OPEN_RAM;
        o.crypto = &a;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &r), HXQ_OK);
        HXCHECK_EQ_INT(hxq_replicate(db, r, 0, NULL), HXQ_OK);
        HXCHECK(all_there(r, 60));
        HXREQUIRE_EQ_INT(hxq_close(r), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &ram), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_snap_copy_to(sn, &ram), HXQ_OK);
        hxq_snap_close(sn);
        o.flags = HXQ_OPEN_CHECK_ALL;
        o.storage = &ram;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &r), HXQ_OK);
        HXCHECK_EQ_INT(hxq__db_major(r), forged_majors[v]);
        HXCHECK(all_there(r, 60));
        HXREQUIRE_EQ_INT(hxq_close(r), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    }
}

/* A storage over two images of one size that gives the first, and from its
 * k-th read on (or for that read only) the second: a file changed while a
 * handle has it open, between any two reads. */
typedef struct two_faced
{
    const uint8_t *a, *b;
    size_t n;
    int reads, k, once;
} two_faced;

static int tf_read(void *ctx, uint64_t at, void *buf, size_t n)
{
    two_faced *t = (two_faced *)ctx;
    int r = t->reads++;
    if (at > t->n || n > t->n - at)
        return -1;
    memcpy(buf, (t->once ? r == t->k : r >= t->k) ? t->b + at : t->a + at, n);
    return 0;
}

static int tf_append(void *ctx, const void *buf, size_t n, uint64_t *off)
{
    (void)ctx, (void)buf, (void)n, (void)off;
    return -1;
}

static int tf_size(void *ctx, uint64_t *size)
{
    *size = ((two_faced *)ctx)->n;
    return 0;
}

static int tf_sync(void *ctx)
{
    (void)ctx;
    return 0;
}

static int tf_truncate(void *ctx, uint64_t size)
{
    (void)ctx, (void)size;
    return -1;
}

static void tf_close(void *ctx)
{
    (void)ctx;
}

/* What is checked is what is used: a record changed between any two reads
 * of a get, or of a snapshot's copy, gives the value put or an error, and
 * never a copy that vouches for another; a compressed value's length,
 * changed so, never passes the buffer (the sanitizers watch). */
HXTEST(a_record_changed_between_two_reads, .timeout_ms = 120000)
{
    static uint8_t img[16384], bad[16384];
    static rec_at rs[64];
    static char text[700];
    int comp, once, tried = 0, refused = 0, copies = 0, wrong = 0;
    size_t which;
    for (comp = 0; comp < 2; comp++) {
        char path[1024];
        hxq_crypto a = make_key(9);
        hxq_db *db = NULL;
        size_t n, nr, i;
        uint32_t len = comp ? sizeof text : 40;
        memset(text, 'a', sizeof text);
        snprintf(path, sizeof path, "%s", test_path("enc_two.db"));
        HXREQUIRE_EQ_INT(open_k(path, &a, HXQ_OPEN_CREATE, comp ? 64 : 0, &db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_put(db, "k1", 2, text, len), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
        n = slurp(path, img, sizeof img);
        nr = records(img, n, rs, 64);
        for (i = 0; i < nr && rs[i].r.op != HXQ_OP_PUT; i++)
            ;
        HXREQUIRE(i < nr && rs[i].r.klen == 2);
        /* changed: its key; its value's 1st, 2nd, 3rd byte (compressed: its
         * length, longer by 256 or 65536), its last */
        for (which = 0; which < 5; which++) {
            uint8_t *rec = bad + rs[i].off;
            size_t at = which == 0   ? 21
                        : which == 4 ? 20 + 2 + rs[i].r.vlen - HXQ_SEAL - 1
                                     : 21 + which;
            memcpy(bad, img, n);
            rec[at] ^= which == 2 ? 4 : 1;
            hxq__put_u32(rec + 16, hxq__crc32c(hxq__crc32c(0, rec, 16), rec + 20,
                                              (size_t)rs[i].size - 20));
            for (once = 0; once < 2; once++) {
                int k;
                for (k = 0;; k++) {
                    two_faced t;
                    hxq_storage st = { tf_read, tf_append, tf_size, tf_sync,
                                       tf_truncate, tf_close, NULL }, dst;
                    hxq_options o;
                    hxq_snap *sn = NULL;
                    void *got = NULL;
                    uint32_t gn = 0;
                    hxq_status s;
                    memset(&t, 0, sizeof t);
                    t.a = img, t.b = bad, t.n = n, t.k = k, t.once = once;
                    st.ctx = &t;
                    hxq_options_init(&o);
                    o.flags = HXQ_OPEN_READONLY;
                    o.storage = &st;
                    o.crypto = &a;
                    if (hxq_open(NULL, &o, &db) != HXQ_OK) {
                        refused++;
                        continue;
                    }
                    s = hxq_get_alloc(db, "k1", 2, &got, &gn);
                    if (s == HXQ_OK && (gn != len || memcmp(got, text, len) != 0))
                        wrong++;
                    wrong += s == HXQ_NOT_FOUND;
                    refused += s != HXQ_OK;
                    if (got)
                        hxq_free(db, got);
                    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &dst), HXQ_OK);
                    HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
                    s = hxq_snap_copy_to(sn, &dst);
                    hxq_snap_close(sn);
                    if (s == HXQ_OK) { /* the copy vouches for what it holds */
                        hxq_db *cp = NULL;
                        hxq_options co;
                        hxq_options_init(&co);
                        co.flags = HXQ_OPEN_CHECK_ALL;
                        co.storage = &dst;
                        co.crypto = &a;
                        HXREQUIRE_EQ_INT(hxq_open(NULL, &co, &cp), HXQ_OK);
                        got = NULL;
                        s = hxq_get_alloc(cp, "k1", 2, &got, &gn);
                        if (s != HXQ_OK || gn != len || memcmp(got, text, len) != 0)
                            wrong++;
                        if (got)
                            hxq_free(cp, got);
                        HXREQUIRE_EQ_INT(hxq_close(cp), HXQ_OK);
                        copies++;
                    } else {
                        dst.close(dst.ctx);
                    }
                    hxq_close(db);
                    tried++;
                    if (t.reads <= k)
                        break; /* (the second image was never given) */
                }
            }
        }
    }
    hxtests_note("%d runs, a record changed at each read in turn: %d refusals, %d copies, "
                 "all true", tried, refused, copies);
    HXCHECK_EQ_INT(wrong, 0);
    HXCHECK(tried > 100 && refused > 50 && copies > 20);
}

static int same_bytes(void *ctx, void *buf, size_t n)
{
    (void)ctx;
    memset(buf, 0x42, n);
    return 0;
}

/* A source that gives the same bytes after each start gives two
 * sessions one nonce, and so the XOR of two messages to whoever reads the
 * file. Nothing detects it. */
HXTEST(limit_random_source_that_repeats)
{
    static uint8_t img[8192];
    static rec_at rs[64];
    char path[1024];
    hxq_crypto a = make_key(9);
    hxq_db *db = NULL;
    size_t n, nr, i, first = 0, second = 0;
    a.random = same_bytes;
    snprintf(path, sizeof path, "%s", test_path("enc_l7.db"));
    HXREQUIRE_EQ_INT(open_k(path, &a, HXQ_OPEN_CREATE, 0, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "k", 1, "AAAA", 4), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(open_k(path, &a, 0, 0, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_delete(db, "k", 1), HXQ_OK); /* (the count the creation's marker had) */
    HXREQUIRE_EQ_INT(hxq_put(db, "k", 1, "BBBB", 4), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    n = slurp(path, img, sizeof img);
    nr = records(img, n, rs, 64);
    for (i = 0; i < nr; i++)
        if (rs[i].r.op == HXQ_OP_PUT) {
            if (!first)
                first = (size_t)rs[i].off;
            else
                second = (size_t)rs[i].off;
        }
    HXREQUIRE(first && second);
    HXCHECK(memcmp(img + first + 25, img + second + 25, 12) == 0); /* one nonce */
    for (i = 21; i < 25; i++)
        HXCHECK_EQ_INT(img[first + i] ^ img[second + i], 'A' ^ 'B');
}

/* ---- keys in memory --------------------------------------------------------------------------- */

/* An allocator that looks, before a block goes back, for keys in it. */
typedef struct watch
{
    uint8_t key[8][32];
    int nkeys, found, freed;
} watch;

static void look(watch *w, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    size_t i;
    int k;
    w->freed++;
    for (i = 0; i + 32 <= n; i++)
        for (k = 0; k < w->nkeys; k++)
            w->found += memcmp(b + i, w->key[k], 32) == 0;
}

static void *w_alloc(void *user, size_t n)
{
    (void)user;
    return malloc(n);
}

static void *w_realloc(void *user, void *p, size_t old, size_t n)
{
    if (p)
        look((watch *)user, p, old); /* (it may move) */
    return realloc(p, n);
}

static void w_free(void *user, void *p, size_t n)
{
    if (p)
        look((watch *)user, p, n);
    free(p);
}

/* The key under a file's salt joins those watched for. */
static void watch_file(watch *w, const char *path, const hxq_crypto *c)
{
    static uint8_t img[1 << 16];
    HXREQUIRE(slurp(path, img, sizeof img) > HXQ_HEADER_SIZE + HXQ_KEY_SIZE);
    HXREQUIRE(w->nkeys + 2 <= 8);
    memcpy(w->key[w->nkeys++], c->key, 32);
    hxq__hchacha20(c->key, img + HXQ_HEADER_SIZE + HXQ_RECORD_HEADER_SIZE + 8,
                   w->key[w->nkeys++]);
}

/* No block the library gives back holds a master key or a copy's key: a
 * close, a rekey, a snapshot's copy, a reader that follows a compaction,
 * and an open with the wrong key. */
HXTEST(keys_are_wiped_before_memory_is_given_back)
{
    static watch w;
    hxq_crypto a = make_key(9), b = make_key(10);
    hxq_allocator al;
    hxq_options o;
    hxq_db *db = NULL, *rd = NULL;
    hxq_snap *sn = NULL;
    hxq_storage dst;
    char path[1024];
    int done = 0;
    hxq_status s;
    memset(&w, 0, sizeof w);
    al.alloc = w_alloc;
    al.realloc = w_realloc;
    al.free = w_free;
    al.user = &w;
    snprintf(path, sizeof path, "%s", test_path("enc_wipe.db"));
    hxq_options_init(&o);
    o.alloc = &al;
    o.crypto = &a;
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    watch_file(&w, path, &a);
    HXREQUIRE_EQ_INT(hxq_put(db, "k", 1, "v", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    o.flags = HXQ_OPEN_SHARED;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &rd), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snapshot(db, &sn), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &dst), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_snap_copy_begin(sn, &dst), HXQ_OK);
    while (!done)
        HXREQUIRE_EQ_INT(hxq_snap_copy_step(sn, 4096, &done), HXQ_OK);
    hxq_snap_close(sn);
    dst.close(dst.ctx);
#ifndef _WIN32 /* (a file a reader has open cannot be replaced there) */
    HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
    watch_file(&w, path, &a);
    HXREQUIRE_EQ_INT(hxq_refresh(rd), HXQ_OK);
#endif
    HXREQUIRE_EQ_INT(hxq_close(rd), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact_crypto(db, &b), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK);
    watch_file(&w, path, &b);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    o.flags = 0;
    s = hxq_open(path, &o, &db); /* (a's key: the wrong one now) */
    HXCHECK_EQ_INT(s, HXQ_E_KEY);
    hxtests_note("%d blocks given back, %d keys watched for", w.freed, w.nkeys);
    HXCHECK(w.freed > 10);
    HXCHECK_EQ_INT(w.found, 0);
}

HXTESTS_MAIN()
