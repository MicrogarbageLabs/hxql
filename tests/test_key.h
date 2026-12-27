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
           (test_key ? HXQ_KEY_SIZE + hxq__sync_size(HXQ_FORMAT_ENCRYPTED) : 0);
}
#define TK_SEAL ((uint32_t)(test_key ? HXQ_SEAL : 0))

static void tk_run(void (*body)(void))
{
    (void)tk_first; /* (for the suites that use it) */
    tk_key = tk_make(0);
    test_key = &tk_key;
    body();
    test_key = NULL;
}

#endif /* HXQ_TEST_KEY_H */
