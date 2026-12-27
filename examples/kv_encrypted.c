/*
 * kv_encrypted.c - a database encrypted at rest: created under a key,
 * its file searched for what was put (not there), reopened with the wrong
 * key (HXQ_E_KEY) and the right one, then rekeyed by a compaction and
 * opened with the new key.
 *
 *     make examples && build/examples/kv_encrypted [path]   (default: kv_encrypted.db)
 *
 * The keys here are made up for the example. A real key comes from a key
 * store, or from a passphrase through a KDF such as Argon2 (Monocypher has
 * one): never written in the source.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxql.h"

#include <stdio.h>
#include <string.h>

static int ok(hxq_status s, const char *what)
{
    if (s == HXQ_OK)
        return 1;
    fprintf(stderr, "%s: %s\n", what, hxq_status_str(s));
    return 0;
}

static hxq_crypto make_key(unsigned char seed)
{
    hxq_crypto k;
    int i;
    memset(&k, 0, sizeof k);
    for (i = 0; i < 32; i++)
        k.key[i] = (uint8_t)(seed + i * 7);
    k.random = hxq_random_os; /* salts and nonces */
    return k;
}

static hxq_status open_with(const char *path, const hxq_crypto *key, uint32_t flags,
                            hxq_db **db)
{
    hxq_options o;
    hxq_options_init(&o);
    o.flags = flags;
    o.crypto = key;
    return hxq_open(path, &o, db);
}

/* Is s anywhere in the file's bytes? */
static int file_holds(const char *path, const char *s)
{
    static unsigned char buf[1 << 16];
    size_t n, k = strlen(s), i;
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    for (i = 0; i + k <= n; i++)
        if (memcmp(buf + i, s, k) == 0)
            return 1;
    return 0;
}

static int show(hxq_db *db, const char *key)
{
    char v[64];
    uint32_t n = 0;
    if (!ok(hxq_get(db, key, (uint32_t)strlen(key), v, sizeof v - 1, &n), "get"))
        return 0;
    v[n] = 0;
    printf("  %s = %s\n", key, v);
    return 1;
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "kv_encrypted.db";
    hxq_crypto key = make_key(1), wrong = make_key(2), next = make_key(3);
    hxq_db *db = NULL;
    hxq_stats st;
    hxq_status s;

    remove(path);
    if (!ok(open_with(path, &key, HXQ_OPEN_CREATE, &db), "create"))
        return 1;
    if (!ok(hxq_put(db, "card", 4, "4111 1111 1111 1111", 19), "put") ||
        !ok(hxq_put(db, "pin", 3, "2468", 4), "put") || !ok(hxq_close(db), "close"))
        return 1;
    printf("created %s: the card number is %s its bytes\n", path,
           file_holds(path, "4111 1111") ? "IN" : "not in");

    s = open_with(path, &wrong, 0, &db);
    printf("the wrong key: %s\n", hxq_status_str(s));
    s = open_with(path, NULL, 0, &db);
    printf("no key: %s\n", hxq_status_str(s));

    if (!ok(open_with(path, &key, 0, &db), "open") || !ok(hxq_get_stats(db, &st), "stats"))
        return 1;
    printf("the right key: format %u\n", (unsigned)st.format_major);
    if (!show(db, "card") || !show(db, "pin"))
        return 1;

    /* a compaction writes the copy under the next key; the old key is done */
    if (!ok(hxq_compact_crypto(db, &next), "rekey") || !ok(hxq_compact(db), "compact") ||
        !ok(hxq_close(db), "close"))
        return 1;
    s = open_with(path, &key, HXQ_OPEN_READONLY, &db);
    printf("rekeyed: the old key now gives %s\n", hxq_status_str(s));
    if (!ok(open_with(path, &next, HXQ_OPEN_READONLY, &db), "open with the new key"))
        return 1;
    printf("the new key:\n");
    if (!show(db, "card"))
        return 1;
    return ok(hxq_close(db), "close") ? 0 : 1;
}
