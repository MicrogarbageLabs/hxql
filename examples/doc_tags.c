/*
 * doc_tags.c - posts with tags, found by tag: a path step [*] reaches each
 * element of an array, and a condition on such a path holds when any
 * element meets it (`tags[*] = "c"`: a post tagged c). A multikey index on
 * tags[*] has an entry for each distinct tag of each post, so a query on
 * a tag reads only the posts that have it, and a post with two of the
 * tags asked for still comes once. An index of `author, tags[*]` finds
 * one author's posts with a tag (format 10.0: HXQ_OPEN_COMPOUND_INDEXES).
 *
 *     make examples && build/examples/doc_tags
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

/* Print the documents (or rows) of a query, one JSON object a line. */
static int show(hxq_docs *docs, const char *text)
{
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id, *doc;
    uint32_t idlen;
    size_t len;
    hxq_status s;
    if (!ok(hxq_query_parse(docs, text, strlen(text), &q, NULL, NULL), "parse") ||
        !ok(hxq_query_open(docs, "posts", q, &cur), "query"))
        return 0;
    printf("%s\n", text);
    while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
        char *json = NULL;
        if (!ok(hxq_doc_json(docs, doc, len, &json, NULL), "json"))
            break;
        printf("  %.*s%s%s\n", (int)idlen, (const char *)id, idlen ? " " : "", json);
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
        const char *id, *json;
    } posts[] = {
        { "p1", "{\"author\": \"ann\", \"title\": \"B-trees\", \"tags\": [\"db\", \"c\"]}" },
        { "p2", "{\"author\": \"bob\", \"title\": \"Logs\", \"tags\": [\"db\", \"ops\"]}" },
        { "p3", "{\"author\": \"ann\", \"title\": \"Pointers\", \"tags\": [\"c\"]}" },
        { "p4", "{\"author\": \"cy\", \"title\": \"Notes\", \"tags\": []}" },
        { "p5", "{\"author\": \"ann\", \"title\": \"Hashing\", \"tags\": [\"db\", \"c\", \"db\"]}" },
        { "p6", "{\"author\": \"bob\", \"title\": \"Draft\"}" },
    };
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *docs = NULL;
    uint64_t entries = 0;
    size_t i;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM | HXQ_OPEN_COMPOUND_INDEXES; /* (10.0: [*] in an index) */
    if (!ok(hxq_open(NULL, &o, &db), "open") || !ok(hxq_docs_open(db, &docs), "docs"))
        return 1;
    if (!ok(hxq_index_create(docs, "posts", "tags[*]"), "index") ||
        !ok(hxq_index_create(docs, "posts", "author, tags[*]"), "index"))
        return 1;
    for (i = 0; i < sizeof posts / sizeof posts[0]; i++)
        if (!ok(hxq_doc_put_json(docs, "posts", posts[i].id, (uint32_t)strlen(posts[i].id),
                                 posts[i].json, strlen(posts[i].json), NULL),
                "put"))
            return 1;

    /* the posts tagged db, from the tags[*] index */
    if (!show(docs, "tags[*] = \"db\""))
        return 1;
    /* tagged c or db, by title: p1 and p5 have both, and come once */
    if (!show(docs, "tags[*] in [\"c\", \"db\"] order by title"))
        return 1;
    /* ann's posts tagged db, from the (author, tags[*]) index */
    if (!show(docs, "author = \"ann\" and tags[*] = \"db\""))
        return 1;
    /* posts with no tag at all (an empty array, or none) */
    if (!show(docs, "not exists(tags[*])"))
        return 1;
    /* how many posts have each author, among those tagged c */
    if (!show(docs, "tags[*] = \"c\" group by author select count(*) as posts"))
        return 1;
    /* one entry per distinct tag of each post, one for a post with none */
    if (!ok(hxq_index_build(docs, "posts"), "build") ||
        !ok(hxq_index_state(docs, "posts", 0, NULL, &entries), "state"))
        return 1;
    printf("the tags[*] index has %llu entries for %u posts\n", (unsigned long long)entries,
           (unsigned)(sizeof posts / sizeof posts[0]));
    return ok(hxq_docs_close(docs), "close docs") && ok(hxq_close(db), "close") ? 0 : 1;
}

#else

int main(void)
{
    printf("doc_tags: built without the documents layer (DOCS=0)\n");
    return 0;
}

#endif /* HXQ_ENABLE_DOCS */
