/*
 * test_key.h - running a suite's tests again on encrypted databases
 * (milestone 60). Every open of a suite sets `o.crypto = test_key`, NULL
 * unless a test runs encrypted: tk_run(body) runs body with test_key set
 * to a fixed key whose random source is deterministic (a counter through
 * splitmix64), so a run's bytes are the same every time.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQ_TEST_KEY_H
#define HXQ_TEST_KEY_H

#include "hxql.h"
#include "hxq_internal.h"

#include <string.h>

static const hxq_crypto *test_key; /* NULL: plain */
static hxq_crypto tk_key;
static uint64_t tk_state = 0x5eed5eed5eed5eedull;

static int tk_random(void *ctx, void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    (void)ctx;
    while (n) {
        uint64_t z = (tk_state += 0x9e3779b97f4a7c15ull);
        size_t k = n < 8 ? n : 8, i;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        z ^= z >> 31;
        for (i = 0; i < k; i++)
            p[i] = (uint8_t)(z >> (8 * i));
        p += k;
        n -= k;
    }
    return 0;
}

/* The key tk_run uses (and, with seed != 0, another one). */
static hxq_crypto tk_make(uint8_t seed)
{
    hxq_crypto c;
    int i;
    memset(&c, 0, sizeof c);
    for (i = 0; i < 32; i++)
        c.key[i] = (uint8_t)(0xa5 ^ (i * 29) ^ seed * 101);
    c.random = tk_random;
    return c;
}

/* Where a new database's first record after its creation starts: past
 * the header, and (encrypted) its KEY record and that record's marker. And
 * how much longer a sealed record is. */
static uint64_t tk_first(void)
{
    return HXQ_HEADER_SIZE +
           (test_key ? HXQ_KEY_SIZE + hxq__sync_size(HXQ_FORMAT_CHAINED) : 0);
}
#define TK_SEAL ((uint32_t)(test_key ? HXQ_SEAL : 0))

static void tk_run(void (*body)(void));

/* A new, empty encrypted database as hxql wrote it before 13.0 (major 11, or
 * 12): its header, KEY record and marker, for tests that open an old file
 * (hxql creates only 13.0 now). Its size: TK_OLD_SIZE. */
#define TK_OLD_SIZE (HXQ_HEADER_SIZE + HXQ_KEY_SIZE + HXQ_SYNC4_SIZE)
static void tk_old_image(uint8_t out[TK_OLD_SIZE], const hxq_crypto *c, uint16_t major)
{
    static const uint8_t zero[HXQ_NONCE_SIZE];
    uint8_t *rec = out + HXQ_HEADER_SIZE, *v = rec + HXQ_RECORD_HEADER_SIZE, key[32];
    hxq__aead a;
    (void)tk_run; /* (for the suites that use only this) */
    memset(out, 0, TK_OLD_SIZE);
    hxq__header_encode_enc(out, major, 0, 1);
    rec[0] = HXQ_OP_KEY;
    hxq__put_u32(rec + 4, HXQ_KEY_VALUE_SIZE);
    memcpy(v, "HXQLKEY", 8);
    c->random(c->random_ctx, v + 8, HXQ_SALT_SIZE);
    hxq__hchacha20(c->key, v + 8, key);
    hxq__chacha20_xor(key, zero, 0, v + 24, 16);
    hxq__aead_init(&a, key, zero, v, 24);
    hxq__aead_ct(&a, v + 24, 16);
    hxq__aead_tag(&a, v + 40);
    hxq__put_u32(rec + 16, hxq__crc32c(hxq__crc32c(0, rec, 16), v, HXQ_KEY_VALUE_SIZE));
    hxq__sync_encode_m(out + HXQ_HEADER_SIZE + HXQ_KEY_SIZE, major,
                       HXQ_HEADER_SIZE + HXQ_KEY_SIZE, 0);
}

static void tk_run(void (*body)(void))
{
    (void)tk_first; /* (for the suites that use them) */
    (void)tk_old_image;
    tk_key = tk_make(0);
    test_key = &tk_key;
    body();
    test_key = NULL;
}

#endif /* HXQ_TEST_KEY_H */
