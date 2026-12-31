/*
 * doc_explain.c - what a query reads, and why: users found by lower(email)
 * (an index on an expression), the open orders (an index of part of a
 * collection), and a report answered from an index's keys without reading a
 * document. hxq_query_explain gives each one's plan as a document.
 *
 *     make examples && build/examples/doc_explain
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

/* Print a query's plan, then what it gives, as JSON. */
static int show(hxq_docs *docs, const char *coll, const char *text)
{
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id, *doc;
    void *plan = NULL;
    char *json = NULL;
    uint32_t idlen;
    size_t len;
    hxq_status s;
    if (!ok(hxq_query_parse(docs, text, strlen(text), &q, NULL, NULL), "parse") ||
        !ok(hxq_query_explain(docs, coll, q, &plan, &len), "explain") ||
        !ok(hxq_doc_json(docs, plan, len, &json, NULL), "json"))
        return 0;
    printf("%s: %s\n  plan: %s\n", coll, text, json);
    hxq_doc_free(docs, json);
    hxq_doc_free(docs, plan);
    if (!ok(hxq_query_open(docs, coll, q, &cur), "query"))
        return 0;
    while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
        if (!ok(hxq_doc_json(docs, doc, len, &json, NULL), "json"))
            break;
        printf("    %s\n", json);
        hxq_doc_free(docs, json);
    }
    hxq_cursor_close(cur);
    hxq_query_free(q);
    return s == HXQ_NOT_FOUND;
}

int main(void)
{
    static const char *const users[] = { "Ann@Example.org", "bob@example.org", "Cy@example.org" };
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *docs = NULL;
    char json[120];
    int i;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.format = 12; /* indexes on expressions, and of part of a collection */
    if (!ok(hxq_open(NULL, &o, &db), "open") || !ok(hxq_docs_open(db, &docs), "docs") ||
        !ok(hxq_index_create_unique(docs, "users", "lower(email)"), "index") ||
        !ok(hxq_index_create(docs, "orders", "due where status = \"open\""), "index") ||
        !ok(hxq_index_create(docs, "orders", "who, total"), "index"))
        return 1;
    for (i = 0; i < 3; i++) {
        sprintf(json, "{\"email\": \"%s\"}", users[i]);
        if (!ok(hxq_doc_insert_json(docs, "users", json, strlen(json), NULL, NULL), "insert"))
            return 1;
    }
    for (i = 0; i < 40; i++) {
        sprintf(json, "{\"who\": %d, \"total\": %d.5, \"due\": %d, \"status\": \"%s\"}", 1 + i % 3,
                10 + i * 7 % 50, 100 + i, i % 9 == 4 ? "open" : "paid");
        if (!ok(hxq_doc_insert_json(docs, "orders", json, strlen(json), NULL, NULL), "insert"))
            return 1;
    }

    if (!show(docs, "users", "lower(email) = \"ann@example.org\"") ||
        /* only the open orders are in that index */
        !show(docs, "orders", "status = \"open\" and due < 125 order by due") ||
        /* without that condition it does not serve: the plan says why */
        !show(docs, "orders", "due = 125") ||
        /* covered: who and total are in the index's keys */
        !show(docs, "orders", "group by who select sum(total) as spent, count(*) as orders"))
        return 1;
    return ok(hxq_docs_close(docs), "close docs") && ok(hxq_close(db), "close") ? 0 : 1;
}

#else

int main(void)
{
    printf("doc_explain: built without the documents layer (DOCS=0)\n");
    return 0;
}

#endif /* HXQ_ENABLE_DOCS */
