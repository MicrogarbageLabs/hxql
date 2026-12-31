/*
 * encrypt: encrypted databases (format 11.0, milestone 59). A model of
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

/* The records of an 11.0 image, in order: *n of them (to cap); 0 if it
 * does not parse to its end. */
static size_t records(const uint8_t *img, size_t n, rec_at *out, size_t cap)
{
    size_t k = 0;
    uint64_t off = HXQ_HEADER_SIZE;
    while (off < n && k < cap) {
        hxq_record r;
        uint64_t size;
        if (hxq__record_decode(img + off, HXQ_FORMAT_ENCRYPTED, HXQ_MAX_KEY_CAP,
                               HXQ_MAX_VALUE_CAP, n - off, &r) != HXQ_OK)
            return 0;
        size = r.op == HXQ_OP_SYNC ? HXQ_SYNC4_SIZE
                                   : HXQ_RECORD_HEADER_SIZE + (uint64_t)r.klen + r.vlen;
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

HXTEST(a_model_on_an_encrypted_database, .timeout_ms = 300000)
{
    static model m;
    hxq_crypto key = make_key(1);
    int round, sealed = 0, compactions = 0;
    const char *p = test_path("enc_model.db");
    char path[1024];
    snprintf(path, sizeof path, "%s", p);
    memset(&m, 0, sizeof m);
    rng = 77;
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
        HXCHECK_EQ_INT(hxq__db_major(db), HXQ_FORMAT_ENCRYPTED);
        check_all(db, &m, "opened");
        for (step = 0; step < 4; step++) {
            churn(db, &m, 150, clock);
            if (clock)
                now += rnd() % 20;
            check_all(db, &m, "written");
            if (step == 1) { /* a compaction, whole or in steps with writes between */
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
            r->op != HXQ_OP_KEY)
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
            if (o && !(i < 16 && (r->op == HXQ_OP_KEY))) {
                missed++;
                if (missed < 4)
                    hxtests_note("record %u (op %d), byte %u: not refused", (unsigned)k, r->op,
                                 (unsigned)i);
            }
            tried++;
        }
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
    HXCHECK_EQ_INT(hxq__db_major(db), HXQ_FORMAT_ENCRYPTED);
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
    HXCHECK(hxq__db_major(db) < HXQ_FORMAT_ENCRYPTED);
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
        { 0, 0, 0, 0, 0, 4 },   { 12, 0, 0, 0, 0, 12 },  { 12, 0, 0, 1, 0, 12 },
        { 0, 0, 0, 1, 0, 11 },  { 11, 0, 1, 1, 0, 11 },  { 12, 0, 1, 1, 0, 12 },
        { 0, 0, 1, 0, 0, 10 },  { 11, 0, 1, 0, 0, 10 },  { 12, 0, 1, 0, 0, 12 },
        { 0, 0, 0, 0, 12, 12 }, { 0, 0, 0, 1, 12, 12 },  { 0, 0, 1, 1, 12, 12 },
        { 0, 0, 1, 0, 12, 12 }, { 11, 0, 1, 0, 12, 12 }, { 7, 0, 0, 0, 0, 7 },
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
            uint32_t from = steps[i].from ? steps[i].from : steps[i].from_key ? 11 : 4;
            int done = 0;
            remove(path);
            hxq_options_init(&o);
            o.flags = HXQ_OPEN_CREATE;
            o.format = steps[i].from;
            o.crypto = steps[i].from_key ? &a : NULL;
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
        static const uint32_t bad[] = { 1, 2, 3, 11, 13, 99 };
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

HXTESTS_MAIN()
