/*
 * kv_ordered.c - keys in order: a log of readings under keys that sort by
 * sensor, then time (the time big-endian, so bytes sort as numbers), read
 * back as a range, a prefix, newest first, and from a seek.
 *
 *     make examples && build/examples/kv_ordered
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

/* "sensor/" then the time, 4 bytes big-endian. */
static uint32_t key_of(uint8_t *k, const char *sensor, uint32_t t)
{
    uint32_t n = (uint32_t)strlen(sensor);
    memcpy(k, sensor, n);
    k[n++] = '/';
    k[n++] = (uint8_t)(t >> 24);
    k[n++] = (uint8_t)(t >> 16);
    k[n++] = (uint8_t)(t >> 8);
    k[n++] = (uint8_t)t;
    return n;
}

/* Print what an iterator gives, then close it. */
static int show(const char *title, hxq_iter *it)
{
    const void *k;
    uint32_t kl, vl;
    hxq_status s;
    printf("%s:\n", title);
    while ((s = hxq_iter_next(it, &k, &kl, &vl)) == HXQ_OK) {
        const uint8_t *b = (const uint8_t *)k;
        char v[32];
        uint32_t t = (uint32_t)b[kl - 4] << 24 | (uint32_t)b[kl - 3] << 16 |
                     (uint32_t)b[kl - 2] << 8 | b[kl - 1];
        if (!ok(hxq_iter_value(it, v, sizeof v - 1, &vl), "value"))
            break;
        v[vl] = 0;
        printf("  %.*s t=%u: %s\n", (int)(kl - 5), (const char *)k, (unsigned)t, v);
    }
    hxq_iter_close(it);
    return s == HXQ_NOT_FOUND;
}

int main(void)
{
    static const char *const sensors[] = { "attic", "cellar", "porch" };
    hxq_options o;
    hxq_db *db;
    hxq_iter *it;
    uint8_t lo[32], hi[32];
    uint32_t t, i, lol, hil;
    int good = 1;

    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    if (!ok(hxq_open(NULL, &o, &db), "open"))
        return 1;
    for (t = 0; t < 5; t++) /* written in time order, sensors interleaved */
        for (i = 0; i < 3; i++) {
            uint8_t k[32];
            char v[16];
            uint32_t kl = key_of(k, sensors[i], 1000 + t * 60);
            int vl = sprintf(v, "%d.%d C", 10 + (int)(i * 5 + t), (int)t);
            if (!ok(hxq_put(db, k, kl, v, (uint32_t)vl), "put"))
                return 1;
        }

    /* One sensor's readings: its prefix, in time order. */
    good &= ok(hxq_iter_open_prefix(db, "cellar/", 7, 0, &it), "prefix") &&
            show("cellar, oldest first", it);
    /* The same, newest first. */
    good &= ok(hxq_iter_open_prefix(db, "porch/", 6, HXQ_ITER_REVERSE, &it), "prefix") &&
            show("porch, newest first", it);
    /* A time window: [t=1060, t=1180) of the attic. */
    lol = key_of(lo, "attic", 1060);
    hil = key_of(hi, "attic", 1180);
    good &= ok(hxq_iter_open_range(db, lo, lol, hi, hil, 0, &it), "range") &&
            show("attic, 1060 <= t < 1180", it);
    /* The latest reading at or before t=1150 of each sensor: a reverse
     * prefix iterator, sought there. */
    for (i = 0; i < 3 && good; i++) {
        uint8_t p[32], k[32];
        uint32_t pl = (uint32_t)strlen(sensors[i]) + 1, kl = key_of(k, sensors[i], 1150);
        const void *key;
        uint32_t klen, vl;
        char v[32];
        memcpy(p, k, pl);
        good &= ok(hxq_iter_open_prefix(db, p, pl, HXQ_ITER_REVERSE, &it), "prefix") &&
                ok(hxq_iter_seek(it, k, kl), "seek") &&
                ok(hxq_iter_next(it, &key, &klen, NULL), "next") &&
                ok(hxq_iter_value(it, v, sizeof v - 1, &vl), "value");
        if (good) {
            v[vl] = 0;
            printf("%s at t<=1150: %s\n", sensors[i], v);
        }
        hxq_iter_close(it);
    }
    {
        hxq_stats st;
        if (ok(hxq_get_stats(db, &st), "stats"))
            printf("ordered index: %llu bytes for %llu keys\n",
                   (unsigned long long)st.ordered_bytes, (unsigned long long)st.keys);
    }
    good &= ok(hxq_close(db), "close");
    return good ? 0 : 1;
}
