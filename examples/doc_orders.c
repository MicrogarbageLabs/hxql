/*
 * doc_orders.c - orders with the items they are made of, asked about item by
 * item: a condition on one item (`any(items, ...)`), rows per item (a path
 * with [*] in `group by` or `select`: a line for each element), and
 * `each(items, ...)`, which keeps some of them. An index on items[*].sku
 * finds the orders with an item, whatever else is asked of it.
 *
 *     make examples && build/examples/doc_orders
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

/* Print what a query gives, one JSON object a line. */
static int show(hxq_docs *docs, const char *what, const char *text)
{
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id, *doc;
    uint32_t idlen;
    size_t len;
    hxq_status s;
    if (!ok(hxq_query_parse(docs, text, strlen(text), &q, NULL, NULL), "parse") ||
        !ok(hxq_query_open(docs, "orders", q, &cur), "query"))
        return 0;
    printf("%s:\n  %s\n", what, text);
    while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
        char *json = NULL;
        if (!ok(hxq_doc_json(docs, doc, len, &json, NULL), "json"))
            break;
        printf("    %.*s%s%s\n", (int)idlen, idlen ? (const char *)id : "", idlen ? " " : "",
               json);
        hxq_doc_free(docs, json);
    }
    hxq_cursor_close(cur);
    hxq_query_free(q);
    return s == HXQ_NOT_FOUND;
}

int main(void)
{
    static const char *const orders[][2] = {
        { "o1", "{\"who\": \"ann\", \"items\": [{\"sku\": \"pen\", \"price\": 2, \"qty\": 10},"
                " {\"sku\": \"desk\", \"price\": 180, \"qty\": 1, \"late\": true}]}" },
        { "o2", "{\"who\": \"bob\", \"items\": [{\"sku\": \"pen\", \"price\": 2, \"qty\": 200},"
                " {\"sku\": \"lamp\", \"price\": 35, \"qty\": 1, \"late\": true}]}" },
        { "o3", "{\"who\": \"ann\", \"items\": [{\"sku\": \"lamp\", \"price\": 30, \"qty\": 4}]}" },
        { "o4", "{\"who\": \"cy\", \"items\": []}" },
    };
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *docs = NULL;
    size_t i;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM | HXQ_OPEN_COMPOUND_INDEXES; /* (10.0: [*] in an index) */
    if (!ok(hxq_open(NULL, &o, &db), "open") || !ok(hxq_docs_open(db, &docs), "docs") ||
        !ok(hxq_index_create(docs, "orders", "items[*].sku"), "index"))
        return 1;
    for (i = 0; i < sizeof orders / sizeof orders[0]; i++)
        if (!ok(hxq_doc_put_json(docs, "orders", orders[i][0], 2, orders[i][1],
                                 strlen(orders[i][1]), NULL),
                "put"))
            return 1;

    if (!show(docs, "a late item, and 100 or more of an item: two different ones",
              "items[*].late = true and items[*].qty >= 100 select who") ||
        !show(docs, "one item both late and worth more than 100",
              "any(items, late = true and price * qty > 100) select who") ||
        /* found by the index on items[*].sku */
        !show(docs, "orders of many pens",
              "any(items, sku = \"pen\" and qty >= 100) select who") ||
        !show(docs, "revenue by sku",
              "group by items[*].sku as sku select sum(items[*].price * items[*].qty) as revenue, "
              "count(*) as lines order by revenue desc") ||
        !show(docs, "the dearest lines",
              "select who, items[*].sku as sku, items[*].price as price "
              "order by items[*].price desc limit 3") ||
        !show(docs, "what each has spent on items over 10",
              "group by who select sum(items[*].price * items[*].qty) as spent "
              "each(items, price > 10)"))
        return 1;
    return ok(hxq_docs_close(docs), "close docs") && ok(hxq_close(db), "close") ? 0 : 1;
}

#else

int main(void)
{
    printf("doc_orders: built without the documents layer (DOCS=0)\n");
    return 0;
}

#endif /* HXQ_ENABLE_DOCS */
