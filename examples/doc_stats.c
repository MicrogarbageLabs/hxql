/*
 * doc_stats.c - sensor readings summed up in the store: an aggregate
 * query gives rows computed from the documents it selects (count, sum,
 * min, max, avg; per group with `group by`) instead of the documents.
 * With an index on the grouped path the rows come in its order, one group
 * read at a time; with one on time, the newest reading is read from that
 * index's end; and count(*) of everything is the collection's count.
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
        printf("  %s\n", json);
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
    o.flags = HXQ_OPEN_RAM;
    if (!ok(hxq_open(NULL, &o, &db), "open") || !ok(hxq_docs_open(db, &docs), "docs"))
        return 1;
    if (!ok(hxq_index_create(docs, "readings", "sensor"), "index") ||
        !ok(hxq_index_create(docs, "readings", "t"), "index"))
        return 1;

    /* a reading every 10 seconds for three hours, from five sensors */
    for (i = 0; i < 1080; i++) {
        char json[80];
        snprintf(json, sizeof json, "{\"sensor\": \"s%d\", \"t\": %d, \"temp\": %.2f}",
                 (i * 3) % 5, 10 * i, 18.0 + (double)((i * 7919) % 997) / 100.0);
        if (!ok(hxq_doc_insert_json(docs, "readings", json, strlen(json), NULL, NULL),
                "insert"))
            return 1;
    }

    /* per sensor, in the sensor index's order: one group in memory */
    if (!show(docs, "group by sensor select count(*), avg(temp) as mean, min(temp), max(temp)"))
        return 1;
    /* the last hour, warmest mean first (every group, then sorted) */
    if (!show(docs, "t >= 7200 group by sensor select avg(temp) as mean order by mean desc"))
        return 1;
    /* the newest time from the t index's end, and that reading itself */
    if (!show(docs, "select max(t) as newest") || !show(docs, "order by t desc limit 1"))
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
