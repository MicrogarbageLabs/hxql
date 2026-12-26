/*
 * doc_hourly.c - readings per sensor and hour: expressions in a query's
 * rows. `group by floor(t / 3600) as hour` groups by a computed value; an
 * item may combine aggregates (`max(temp) - min(temp) as spread`) and the
 * row's fields (`hour * 3600 as start`); `having` and the rows' order take
 * expressions of the row's fields. Arithmetic is exact, rounded once.
 *
 *     make examples && build/examples/doc_hourly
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

/* Print the rows of a query, one JSON object a line. */
static int show(hxq_docs *docs, const char *text)
{
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id, *doc;
    uint32_t idlen;
    size_t len, at = 0;
    const char *msg = NULL;
    hxq_status s;
    if (hxq_query_parse(docs, text, strlen(text), &q, &at, &msg) != HXQ_OK) {
        fprintf(stderr, "at byte %zu: %s\n", at, msg ? msg : "?");
        return 0;
    }
    if (!ok(hxq_query_open(docs, "readings", q, &cur), "query"))
        return 0;
    printf("%s\n", text);
    while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
        char *json = NULL;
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
    static const struct
    {
        const char *sensor;
        unsigned t;
        double temp;
    } r[] = {
        { "s1", 0, 20.5 },     { "s1", 1200, 21.0 },  { "s1", 3000, 23.5 },
        { "s2", 600, 18.0 },   { "s2", 2400, 18.5 },  { "s1", 3700, 22.0 },
        { "s1", 5400, 22.25 }, { "s2", 4000, 17.0 },  { "s2", 6900, 25.0 },
    };
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *docs = NULL;
    size_t i;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    if (!ok(hxq_open(NULL, &o, &db), "open") || !ok(hxq_docs_open(db, &docs), "docs"))
        return 1;
    for (i = 0; i < sizeof r / sizeof r[0]; i++) {
        char json[96];
        snprintf(json, sizeof json, "{\"sensor\": \"%s\", \"t\": %u, \"temp\": %g}", r[i].sensor,
                 r[i].t, r[i].temp);
        if (!ok(hxq_doc_insert_json(docs, "readings", json, strlen(json), NULL, NULL), "insert"))
            return 1;
    }

    /* the mean and the spread per sensor and hour, the hour's start */
    if (!show(docs, "group by sensor, floor(t / 3600) as hour "
                    "select hour * 3600 as start, avg(temp) as mean, "
                    "max(temp) - min(temp) as spread order by sensor, hour"))
        return 1;
    /* the hours whose spread passes 2 degrees, the widest first */
    if (!show(docs, "group by sensor, floor(t / 3600) as hour "
                    "select max(temp) - min(temp) as spread having spread > 2 "
                    "order by spread desc"))
        return 1;
    /* each reading's distance from 20 degrees, the farthest three */
    if (!show(docs, "select sensor, t, abs(temp - 20) as off order by abs(temp - 20) desc "
                    "limit 3"))
        return 1;
    return ok(hxq_docs_close(docs), "close docs") && ok(hxq_close(db), "close") ? 0 : 1;
}

#else

int main(void)
{
    printf("doc_hourly: built without the documents layer (DOCS=0)\n");
    return 0;
}

#endif /* HXQ_ENABLE_DOCS */
