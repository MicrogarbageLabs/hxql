/*
 * doc_counters.c - documents changed in place, in the query language: page
 * views counted with upserts (no read first, and the first view makes the
 * page's document), tags added and pulled, and a price raised over a
 * filter, all the matches or none.
 *
 *     make examples && build/examples/doc_counters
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

/* Change every document of coll that the text's `where` matches. */
static int update(hxq_docs *docs, const char *coll, const char *text)
{
    hxq_query *q = NULL;
    uint64_t matched = 0, changed = 0;
    size_t at = 0;
    const char *msg = "";
    hxq_status s = hxq_query_parse(docs, text, strlen(text), &q, &at, &msg);
    if (s == HXQ_E_SYNTAX)
        fprintf(stderr, "at byte %u: %s\n", (unsigned)at, msg);
    if (s == HXQ_OK)
        s = hxq_query_update(docs, coll, q, &matched, &changed);
    hxq_query_free(q);
    printf("%s\n  matched %u, changed %u%s%s\n", text, (unsigned)matched, (unsigned)changed,
           s == HXQ_OK ? "" : ": ", s == HXQ_OK ? "" : hxq_status_str(s));
    return s == HXQ_OK;
}

static int show(hxq_docs *docs, const char *coll)
{
    static const char text[] = "order by name";
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id, *doc;
    uint32_t idlen;
    size_t len;
    hxq_status s;
    if (!ok(hxq_query_parse(docs, text, sizeof text - 1, &q, NULL, NULL), "parse") ||
        !ok(hxq_query_open(docs, coll, q, &cur), "query"))
        return 0;
    while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
        char *json = NULL;
        if (!ok(hxq_doc_json(docs, doc, len, &json, NULL), "json"))
            break;
        printf("  %.*s %s\n", (int)idlen, (const char *)id, json);
        hxq_doc_free(docs, json);
    }
    hxq_cursor_close(cur);
    hxq_query_free(q);
    return s == HXQ_NOT_FOUND;
}

int main(void)
{
    /* a view of a page: one parsed update, its parameters bound each time */
    static const char view[] = "set views = coalesce(views, 0) + 1, last = ?, name = ?, "
                               "add readers ?";
    static const struct
    {
        const char *page, *reader;
    } views[] = {
        { "/home", "ann" }, { "/about", "bob" }, { "/home", "bob" },
        { "/home", "ann" }, { "/home", "cy" },
    };
    static const char *const books[][2] = {
        { "b1", "{\"name\": \"Logs\", \"price\": 20, \"tags\": [\"db\", \"old\"]}" },
        { "b2", "{\"name\": \"Maps\", \"price\": 35, \"tags\": [\"old\"]}" },
        { "b3", "{\"name\": \"Trees\", \"price\": 12.5}" },
    };
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *docs = NULL;
    hxq_query *q = NULL;
    size_t i;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    if (!ok(hxq_open(NULL, &o, &db), "open") || !ok(hxq_docs_open(db, &docs), "docs"))
        return 1;

    if (!ok(hxq_query_parse(docs, view, sizeof view - 1, &q, NULL, NULL), "parse"))
        return 1;
    for (i = 0; i < sizeof views / sizeof views[0]; i++) {
        const char *page = views[i].page;
        if (!ok(hxq_query_bind(q, 1, hxq_v_uint(1000 + 60 * i)), "bind") ||
            !ok(hxq_query_bind(q, 2, hxq_v_text(page)), "bind") ||
            !ok(hxq_query_bind(q, 3, hxq_v_text(views[i].reader)), "bind") ||
            !ok(hxq_doc_update(docs, "pages", page, (uint32_t)strlen(page), q,
                               HXQ_UPDATE_UPSERT, NULL), "view"))
            return 1;
    }
    hxq_query_free(q);
    printf("%u views of the pages, each: %s\n", (unsigned)i, view);
    if (!show(docs, "pages"))
        return 1;

    for (i = 0; i < sizeof books / sizeof books[0]; i++)
        if (!ok(hxq_doc_put_json(docs, "books", books[i][0], 2, books[i][1],
                                 strlen(books[i][1]), NULL), "put"))
            return 1;
    /* a tag replaced where it is: each action has a path of its own, so two
     * updates; push makes the array where there is none */
    if (!update(docs, "books", "push tags \"classic\" where tags[*] = \"old\"") ||
        !update(docs, "books", "pull tags \"old\"") ||
        /* a tenth dearer, if under 30 */
        !update(docs, "books", "set price = price * 11 / 10, was = price where price < 30") ||
        /* the dearest one */
        !update(docs, "books", "set best = true order by price desc limit 1") ||
        !show(docs, "books"))
        return 1;
    return ok(hxq_docs_close(docs), "close docs") && ok(hxq_close(db), "close") ? 0 : 1;
}

#else

int main(void)
{
    printf("doc_counters: built without the documents layer (DOCS=0)\n");
    return 0;
}

#endif /* HXQ_ENABLE_DOCS */
