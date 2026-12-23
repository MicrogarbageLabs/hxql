/*
 * doc_readings.c - sensor readings kept as documents for an hour each,
 * queried while they last, and purged as they go: every write also runs a
 * small purge step (hxq_options.purge_step_bytes), which deletes the
 * expired readings it meets as ordinary document deletes, out of their
 * collection's count and its index. A reading that has expired is hidden
 * from every read at once, purged or not.
 *
 *     make examples && build/examples/doc_readings
 *
 * The clock is the example's own, so that it can move time on: a real
 * program passes one that reads the time (seconds since 1970, say).
 *
 * Public domain (CC0). No warranty.
 */
#include "hxql.h"
#include "hxq_doc.h"

#include <stdio.h>
#include <string.h>

#ifdef HXQ_ENABLE_DOCS

static uint64_t now = 1000000;

static uint64_t example_clock(void *ctx)
{
    (void)ctx;
    return now;
}

static int ok(hxq_status s, const char *what)
{
    if (s == HXQ_OK)
        return 1;
    fprintf(stderr, "%s: %s\n", what, hxq_status_str(s));
    return 0;
}

/* The readings over a temperature, warmest first. */
static int warm(hxq_docs *docs, double over)
{
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    char text[64];
    const void *id, *doc;
    uint32_t idlen;
    size_t len;
    int n = 0;
    hxq_status s;
    snprintf(text, sizeof text, "temp > %g order by temp desc limit 3", over);
    if (!ok(hxq_query_parse(docs, text, strlen(text), &q, NULL, NULL), "parse") ||
        !ok(hxq_query_open(docs, "readings", q, &cur), "query"))
        return 0;
    printf("  warmer than %g:", over);
    while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
        char *json = NULL;
        n++;
        if (!ok(hxq_doc_get_json(docs, "readings", id, idlen, &json, NULL), "get"))
            break;
        printf(" %s", json);
        hxq_doc_free(docs, json);
    }
    printf("%s\n", n ? "" : " none");
    hxq_cursor_close(cur);
    hxq_query_free(q);
    return s == HXQ_NOT_FOUND;
}

static int report(hxq_db *db, hxq_docs *docs)
{
    uint64_t count = 0;
    hxq_stats st;
    if (!ok(hxq_coll_info(docs, "readings", &count), "count") ||
        !ok(hxq_get_stats(db, &st), "stats"))
        return 0;
    printf("t=%llu: %llu readings held, %llu purged so far\n",
           (unsigned long long)(now - 1000000), (unsigned long long)count,
           (unsigned long long)st.purged);
    return warm(docs, 27.5);
}

int main(void)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *docs = NULL;
    uint64_t done_purged = 0;
    int i, pass, done;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.clock = example_clock;  /* expiry needs a clock: a new database is 8.0 */
    o.purge_step_bytes = 1024; /* each write purges a little */
    if (!ok(hxq_open(NULL, &o, &db), "open") || !ok(hxq_docs_open(db, &docs), "docs"))
        return 1;
    if (!ok(hxq_index_create(docs, "readings", "temp"), "index"))
        return 1;

    /* a reading every 10 seconds for three hours, each kept for an hour */
    for (i = 0; i < 1080; i++) {
        char json[64];
        now += 10;
        snprintf(json, sizeof json, "{\"sensor\": \"s%d\", \"temp\": %.2f}", i % 4,
                 18.0 + (double)((i * 7919) % 997) / 100.0);
        if (!ok(hxq_doc_insert_json_expiring(docs, "readings", json, strlen(json),
                                             now + 3600, NULL, NULL),
                "insert"))
            return 1;
        if (i % 360 == 359 && !report(db, docs))
            return 1;
    }

    /* two hours later, nothing is written: the readings are hidden at
     * once, and purge steps delete them. The writes' steps left a pass
     * under way; it ends (done), and the next, from the log's start, sees
     * every record. */
    now += 7200;
    if (!report(db, docs))
        return 1;
    for (pass = 0; pass < 2; pass++) {
        done = 0;
        while (!done) {
            uint64_t n = 0;
            if (!ok(hxq_docs_purge_step(docs, 4096, &n, &done), "purge"))
                return 1;
            done_purged += n;
        }
    }
    printf("purge steps to the end of a whole pass purged %llu more\n",
           (unsigned long long)done_purged);
    if (!report(db, docs))
        return 1;
    return ok(hxq_docs_close(docs), "close docs") && ok(hxq_close(db), "close") ? 0 : 1;
}

#else

int main(void)
{
    printf("doc_readings: built without the documents layer (DOCS=0)\n");
    return 0;
}

#endif /* HXQ_ENABLE_DOCS */
