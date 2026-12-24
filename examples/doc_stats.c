/*
 * doc_stats.c - sensor readings summed up in the store: an aggregate
 * query gives rows computed from the documents it selects (count, sum,
 * min, max, avg; per group with `group by`) instead of the documents.
 * With an index on the grouped path the rows come in its order, one group
 * read at a time; with one on time, the newest reading is read from that
 * index's end; and count(*) of everything is the collection's count.
 * having keeps some of the rows, count(distinct p) counts distinct values,
 * and a select of plain paths gives a few fields of each document. The
 * index on sensor is unique on (sensor, t), so a second reading of one
 * sensor at one time is refused, and one sensor's newest reading is read
 * from that index's end (format 9.0: HXQ_OPEN_COMPOUND_INDEXES).
 *
 *     make examples && build/examples/doc_stats
 *
 * Public domain (CC0). No warranty.
 */
#include "hxql.h"
#include "hxq_doc.h"

#include <stdio.h>
#include <string.h>

#ifdef HXQ_ENABLE_DOCS

static int ok(hxq_status s, const char *what)
{
    if (s == HXQ_OK)
        return 1;
    fprintf(stderr, "%s: %s\n", what, hxq_status_str(s));
    return 0;
}

/* Print the rows (or documents) of a query, one JSON object a line. */
static int show(hxq_docs *docs, const char *text)
{
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id, *doc;
    uint32_t idlen;
    size_t len;
    hxq_status s;
    if (!ok(hxq_query_parse(docs, text, strlen(text), &q, NULL, NULL), "parse") ||
        !ok(hxq_query_open(docs, "readings", q, &cur), "query"))
        return 0;
    printf("%s\n", text);
    while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
        char *json = NULL;
        /* a row has no id (idlen 0); hxq_doc_json turns any document's
         * CBOR, a row's too, into JSON */
        if (!ok(hxq_doc_json(docs, doc, len, &json, NULL), "json"))
            break;
        if (idlen) { /* a document, or a projection's row: its (number) id */
            uint64_t n = 0;
            uint32_t k;
            for (k = 0; k < idlen; k++)
                n = n << 8 | ((const unsigned char *)id)[k];
            printf("  #%llu %s\n", (unsigned long long)n, json);
        } else {
            printf("  %s\n", json);
        }
        hxq_doc_free(docs, json);
    }
    hxq_cursor_close(cur);
    hxq_query_free(q);
    return s == HXQ_NOT_FOUND;
}

int main(void)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *docs = NULL;
    int i;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM | HXQ_OPEN_COMPOUND_INDEXES;
    if (!ok(hxq_open(NULL, &o, &db), "open") || !ok(hxq_docs_open(db, &docs), "docs"))
        return 1;
    if (!ok(hxq_index_create_unique(docs, "readings", "sensor, t"), "index") ||
        !ok(hxq_index_create(docs, "readings", "t"), "index") ||
        !ok(hxq_index_create(docs, "readings", "hour"), "index"))
        return 1;

    /* a reading every 10 seconds for three hours, from five sensors */
    for (i = 0; i < 1080; i++) {
        char json[80];
        snprintf(json, sizeof json,
                 "{\"sensor\": \"s%d\", \"t\": %d, \"hour\": %d, \"temp\": %.2f}",
                 (i * 3) % 5, 10 * i, i / 360, 18.0 + (double)((i * 7919) % 997) / 100.0);
        if (!ok(hxq_doc_insert_json(docs, "readings", json, strlen(json), NULL, NULL),
                "insert"))
            return 1;
    }

    { /* one reading per sensor and time: a second is refused */
        static const char again[] = "{\"sensor\": \"s3\", \"t\": 10, \"temp\": 30}";
        hxq_status s = hxq_doc_insert_json(docs, "readings", again, strlen(again), NULL, NULL);
        printf("a second reading of s3 at t 10: %s\n", hxq_status_str(s));
        if (s != HXQ_E_EXISTS)
            return 1;
    }

    /* per sensor, in the sensor index's order: one group in memory */
    if (!show(docs, "group by sensor select count(*), avg(temp) as mean, min(temp), max(temp)"))
        return 1;
    /* the last hour, warmest mean first (every group, then sorted) */
    if (!show(docs, "t >= 7200 group by sensor select avg(temp) as mean order by mean desc"))
        return 1;
    /* the sensors warm on average, with the hours they reported in: a
     * filter on the rows (having), before the order */
    if (!show(docs, "group by sensor select sensor as s, count(distinct hour) as hours, "
                    "avg(temp) as mean having mean > 23 order by mean desc"))
        return 1;
    /* how many hours, from the hour index a run of equal hours at a time */
    if (!show(docs, "select count(distinct hour) as hours"))
        return 1;
    /* a few fields of the warmest readings, each with its id */
    if (!show(docs, "temp > 27.9 select sensor, temp order by temp desc"))
        return 1;
    /* the newest time from the t index's end, and that reading itself; and
     * one sensor's newest, from the end of its part of (sensor, t) */
    if (!show(docs, "select max(t) as newest") || !show(docs, "order by t desc limit 1") ||
        !show(docs, "sensor = \"s1\" select max(t) as newest_s1"))
        return 1;
    /* over everything: a sum reads every reading; count(*) alone is the
     * collection's count, nothing read (on a database with a clock, which
     * could hide expired ones, it counts them) */
    if (!show(docs, "select count(*), sum(temp) as total") || !show(docs, "select count(*)"))
        return 1;
    return ok(hxq_docs_close(docs), "close docs") && ok(hxq_close(db), "close") ? 0 : 1;
}

#else

int main(void)
{
    printf("doc_stats: built without the documents layer (DOCS=0)\n");
    return 0;
}

#endif /* HXQ_ENABLE_DOCS */
