/*
 * kv_compressed.c - values stored compressed: a minute's log lines kept as
 * one value each, written twice, plainly and with compress_min set, to
 * compare what they take. Reads give the values back as they were put.
 *
 *     make examples && build/examples/kv_compressed
 *
 * Compression works within a value, so it pays on values that repeat
 * themselves (batches of lines, JSON with its field names), not on short
 * unique ones. A database that compresses is format 5.0; hxql versions
 * before it cannot read one.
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

/* Minute m's lines, one per second, into v; their length. */
static int minute(int m, char *v)
{
    int n = 0, sec;
    for (sec = 0; sec < 60; sec++)
        n += sprintf(v + n, "12:%02d:%02d pump 3 flow %d.%d l/min, pressure %d.%d bar, ok\n",
                     m, sec, 40 + (sec % 3), sec % 10, 2, (m + sec) % 10);
    return n;
}

/* An hour of minutes into a RAM database: its stats. */
static int log_hour(uint32_t compress_min, hxq_stats *st)
{
    static char v[8192];
    hxq_options o;
    hxq_db *db;
    int m;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.compress_min = compress_min;
    if (!ok(hxq_open(NULL, &o, &db), "open"))
        return 0;
    for (m = 0; m < 60; m++) {
        char k[16];
        int vl = minute(m, v);
        sprintf(k, "log/12:%02d", m);
        if (!ok(hxq_put(db, k, (uint32_t)strlen(k), v, (uint32_t)vl), "put"))
            return 0;
    }
    { /* read one back: as it was put */
        static char got[8192];
        uint32_t n = 0;
        int vl = minute(30, v);
        if (!ok(hxq_get(db, "log/12:30", 9, got, sizeof got, &n), "get"))
            return 0;
        if (n != (uint32_t)vl || memcmp(got, v, n) != 0) {
            fprintf(stderr, "the value did not come back\n");
            return 0;
        }
    }
    if (!ok(hxq_get_stats(db, st), "stats"))
        return 0;
    return ok(hxq_close(db), "close");
}

int main(void)
{
    hxq_stats plain, packed;
    if (!log_hour(0, &plain) || !log_hour(64, &packed))
        return 1;
    printf("an hour of pump logs, 60 values:\n");
    printf("  plain (format %u):      %llu bytes of log\n", (unsigned)plain.format_major,
           (unsigned long long)plain.log_bytes);
    printf("  compressed (format %u): %llu bytes of log; the values, %llu bytes, took %llu\n",
           (unsigned)packed.format_major, (unsigned long long)packed.log_bytes,
           (unsigned long long)packed.compress_in, (unsigned long long)packed.compress_out);
    return 0;
}
