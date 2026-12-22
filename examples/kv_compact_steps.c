/*
 * kv_compact_steps.c - compaction spread over a device's main loop: each
 * pass writes a few readings and, once the log holds more garbage than
 * live data, begins a compaction and does a small step of it, so no pass
 * takes long. The writes go on throughout; the last step switches to the
 * compacted log.
 *
 *     make examples && build/examples/kv_compact_steps
 *
 * Public domain (CC0). No warranty.
 */
#include "hxql.h"

#include <stdio.h>
#include <string.h>

#define STEP_BYTES 512 /* the work a pass may do on the compaction */

static int ok(hxq_status s, const char *what)
{
    if (s == HXQ_OK)
        return 1;
    fprintf(stderr, "%s: %s\n", what, hxq_status_str(s));
    return 0;
}

int main(void)
{
    hxq_options o;
    hxq_db *db;
    hxq_stats st;
    int pass, compacting = 0, compactions = 0;
    unsigned steps = 0;

    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    if (!ok(hxq_open(NULL, &o, &db), "open"))
        return 1;
    for (pass = 0; pass < 2000; pass++) {
        int i, done = 0;
        for (i = 0; i < 4; i++) { /* the readings: 16 sensors, overwritten */
            char k[16], v[32];
            int vl = sprintf(v, "%d.%d", 20 + (pass + i) % 7, pass % 10);
            sprintf(k, "sensor/%02d", (pass * 4 + i) % 16);
            if (!ok(hxq_put(db, k, (uint32_t)strlen(k), v, (uint32_t)vl), "put"))
                return 1;
        }
        if (!ok(hxq_get_stats(db, &st), "stats"))
            return 1;
        if (!compacting && st.log_bytes > 4096 && st.log_bytes > 2 * st.live_bytes) {
            if (!ok(hxq_compact_begin(db), "compact_begin"))
                return 1;
            compacting = 1;
            printf("pass %d: the log is %llu bytes, %llu live: compacting\n", pass,
                   (unsigned long long)st.log_bytes, (unsigned long long)st.live_bytes);
        }
        if (compacting) {
            if (!ok(hxq_compact_step(db, STEP_BYTES, &done), "compact_step"))
                return 1;
            steps++;
            if (done) {
                hxq_get_stats(db, &st);
                printf("pass %d: done in %u steps; the log is %llu bytes now\n", pass,
                       steps, (unsigned long long)st.log_bytes);
                compacting = 0;
                steps = 0;
                compactions++;
            }
        }
    }
    printf("%d compactions over 2000 passes, %llu keys\n", compactions,
           (unsigned long long)hxq_count(db));
    return ok(hxq_close(db), "close") ? 0 : 1;
}
