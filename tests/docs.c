/*
 * docs: documents in collections (hxq_doc.c): put/get/delete/insert in
 * CBOR and JSON, collections made, listed and dropped, number ids, scan
 * cursors, the busy rules, a random run against a model with reopens, and
 * allocation failure at every step.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxq_doc.h"
#include "hxq_doc_internal.h"
#include "test_alloc.h"

#include <stdio.h>
#include <string.h>

/* ---- helpers ----------------------------------------------------------------------- */

static char path_buf[1024];

static const char *test_path(const char *name)
{
    snprintf(path_buf, sizeof path_buf, "%s/%s", hxtests_dir(), name);
    remove(path_buf);
    return path_buf;
}

static hxq_db *open_ram(void)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    return db;
}

static hxq_docs *docs_of(hxq_db *db)
{
    hxq_docs *d = NULL;
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    return d;
}

static hxq_status putj(hxq_docs *d, const char *coll, const char *id, const char *json)
{
    return hxq_doc_put_json(d, coll, id, (uint32_t)strlen(id), json, strlen(json), NULL);
}

/* The document as JSON in a static buffer, or NULL if absent. */
static const char *getj(hxq_docs *d, const char *coll, const char *id)
{
    static char out[4096];
    char *j = NULL;
    size_t n = 0;
    hxq_status s = hxq_doc_get_json(d, coll, id, (uint32_t)strlen(id), &j, &n);
    if (s == HXQ_NOT_FOUND)
        return NULL;
    HXCHECK_EQ_INT(s, HXQ_OK);
    if (s != HXQ_OK)
        return "<error>";
    HXCHECK_EQ_UINT(strlen(j), n);
    snprintf(out, sizeof out, "%s", j);
    hxq_doc_free(d, j);
    return out;
}

static uint64_t count_of(hxq_docs *d, const char *coll)
{
    uint64_t n = 999;
    if (hxq_coll_info(d, coll, &n) != HXQ_OK)
        return 999;
    return n;
}

/* The collections as "name:count," in order. */
static const char *list(hxq_docs *d)
{
    static char out[1024];
    size_t k = 0;
    uint32_t i;
    const char *name;
    uint64_t n;
    out[0] = 0;
    for (i = 0; hxq_coll_at(d, i, &name, &n) == HXQ_OK; i++)
        k += (size_t)snprintf(out + k, sizeof out - k, "%s:%u,", name, (unsigned)n);
    return out;
}

/* ---- basics ------------------------------------------------------------------------- */

HXTEST(put_get_delete)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    void *doc = NULL;
    size_t len = 0;

    HXCHECK_EQ_STR(list(d), "");
    HXCHECK_EQ_INT(putj(d, "people", "ann", "{\"name\": \"Ann\", \"age\": 31}"), HXQ_OK);
    HXCHECK_EQ_STR(getj(d, "people", "ann"), "{\"age\":31,\"name\":\"Ann\"}");
    HXCHECK_EQ_INT(putj(d, "people", "bob", "{\"name\": \"Bob\"}"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "people", "ann", "{\"name\": \"Ann\", \"age\": 32}"), HXQ_OK);
    HXCHECK_EQ_STR(getj(d, "people", "ann"), "{\"age\":32,\"name\":\"Ann\"}");
    HXCHECK_EQ_UINT(count_of(d, "people"), 2);
    HXCHECK_EQ_STR(list(d), "people:2,");

    /* CBOR in, canonical CBOR out: {"b": 1, "a": 2} with a wide head */
    {
        static const uint8_t in[] = { 0xA2, 0x61, 'b', 0x18, 0x01, 0x61, 'a', 0x02 };
        static const uint8_t want[] = { 0xA2, 0x61, 'a', 0x02, 0x61, 'b', 0x01 };
        HXCHECK_EQ_INT(hxq_doc_put(d, "raw", "x", 1, in, sizeof in), HXQ_OK);
        HXCHECK_EQ_INT(hxq_doc_get(d, "raw", "x", 1, &doc, &len), HXQ_OK);
        HXCHECK_EQ_UINT(len, sizeof want);
        HXCHECK_EQ_MEM(doc, want, sizeof want);
        hxq_doc_free(d, doc);
    }
    HXCHECK_EQ_STR(list(d), "people:2,raw:1,");

    HXCHECK_EQ_INT(hxq_doc_delete(d, "people", "bob", 3), HXQ_OK);
    HXCHECK_EQ_INT(hxq_doc_delete(d, "people", "bob", 3), HXQ_NOT_FOUND);
    HXCHECK(getj(d, "people", "bob") == NULL);
    HXCHECK_EQ_INT(hxq_doc_delete(d, "raw", "x", 1), HXQ_OK); /* its last: gone */
    HXCHECK_EQ_STR(list(d), "people:1,");
    HXCHECK_EQ_INT(hxq_coll_info(d, "raw", NULL), HXQ_NOT_FOUND);
    HXCHECK(getj(d, "raw", "x") == NULL);
    HXCHECK_EQ_INT(hxq_doc_delete(d, "nope", "x", 1), HXQ_NOT_FOUND);

    HXCHECK_EQ_INT(hxq_close(db), HXQ_E_BUSY); /* the docs handle is attached */
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_docs_compact(d), HXQ_OK);
    HXCHECK_EQ_STR(getj(d, "people", "ann"), "{\"age\":32,\"name\":\"Ann\"}");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

/* docs/FORMAT.md's example, as the KV store holds it. */
HXTEST(on_disk_layout)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    static const uint8_t key[] = { 0, 'd', 'p', 'e', 'o', 'p', 'l', 'e', 0, 'a', 'n', 'n' };
    static const uint8_t val[] = { 0xa2, 0x63, 0x61, 0x67, 0x65, 0x18, 0x1f, 0x64, 0x6e,
                                   0x61, 0x6d, 0x65, 0x63, 0x41, 0x6e, 0x6e };
    static const uint8_t meta[] = { 0, 'm', 'p', 'e', 'o', 'p', 'l', 'e' };
    uint8_t got[64];
    uint32_t n = 0;
    HXREQUIRE_EQ_INT(putj(d, "people", "ann", "{\"name\": \"Ann\", \"age\": 31}"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(db, key, sizeof key, got, sizeof got, &n), HXQ_OK);
    HXCHECK_EQ_UINT(n, sizeof val);
    HXCHECK_EQ_MEM(got, val, sizeof val);
    HXCHECK_EQ_INT(hxq_exists(db, meta, sizeof meta), HXQ_NOT_FOUND); /* made by a put */
    HXREQUIRE_EQ_INT(hxq_coll_create(d, "people"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(db, meta, sizeof meta, got, sizeof got, &n), HXQ_OK);
    HXCHECK_EQ_UINT(n, 1);
    HXCHECK_EQ_UINT(got[0], 0xA0); /* an empty map */
    hxq_docs_close(d);
    hxq_close(db);
}

HXTEST(rules)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    char longname[300];
    size_t err = 0;
    static const uint8_t not_map[] = { 0x83, 1, 2, 3 }, tag[] = { 0xC1, 0x01 };

    memset(longname, 'n', 256);
    longname[256] = 0;
    HXCHECK_EQ_INT(putj(d, "", "x", "{}"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(putj(d, longname, "x", "{}"), HXQ_E_INVALID); /* 256 bytes */
    longname[255] = 0;
    HXCHECK_EQ_INT(putj(d, longname, "x", "{}"), HXQ_OK);           /* 255 */
    HXCHECK_EQ_INT(putj(d, "bad\xC3", "x", "{}"), HXQ_E_INVALID);  /* not UTF-8 */
    HXCHECK_EQ_INT(hxq_doc_put_json(d, NULL, "x", 1, "{}", 2, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(putj(d, "c", "", "{}"), HXQ_E_INVALID);          /* an empty id */
    HXCHECK_EQ_INT(putj(d, "c", "x", "[1]"), HXQ_E_INVALID);        /* not a map */
    HXCHECK_EQ_INT(putj(d, "c", "x", "7"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_doc_put_json(d, "c", "x", 1, "{\"a\":}", 6, &err), HXQ_E_INVALID);
    HXCHECK_EQ_UINT(err, 5);
    HXCHECK_EQ_INT(hxq_doc_put(d, "c", "x", 1, not_map, sizeof not_map), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_doc_put(d, "c", "x", 1, tag, sizeof tag), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_doc_put(d, "c", "x", 1, NULL, 0), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_coll_info(d, "c", NULL), HXQ_NOT_FOUND); /* nothing made */

    /* the key must fit max_key_len (1 KiB here): 3 + name + id */
    {
        char id[1100];
        memset(id, 'i', sizeof id);
        HXCHECK_EQ_INT(hxq_doc_put_json(d, "c", id, 1024 - 4, "{}", 2, NULL), HXQ_OK);
        HXCHECK_EQ_INT(hxq_doc_put_json(d, "c", id, 1024 - 3, "{}", 2, NULL),
                       HXQ_E_TOO_LARGE);
    }
    /* the documents' keys are not for the KV API */
    {
        static const uint8_t k[] = { 0, 'd', 'c', 0, 'x' };
        HXCHECK_EQ_INT(hxq_put(db, k, sizeof k, "\xA0", 1), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_delete(db, k, sizeof k), HXQ_E_INVALID);
    }
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

HXTEST(number_ids)
{
    const char *p = test_path("ids.db");
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d;
    uint64_t id = 0;
    uint8_t raw[8];
    char *j = NULL;

    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    d = docs_of(db);
    HXCHECK_EQ_INT(hxq_doc_insert_json(d, "log", "{\"n\":1}", 7, &id, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(id, 1);
    HXCHECK_EQ_INT(hxq_doc_insert_json(d, "log", "{\"n\":2}", 7, &id, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(id, 2);
    hxq_doc_id(100, raw); /* a number id of your own moves the next one */
    HXCHECK_EQ_INT(hxq_doc_put_json(d, "log", raw, 8, "{\"n\":100}", 9, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_doc_insert_json(d, "log", "{\"n\":3}", 7, &id, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(id, 101);
    HXCHECK_EQ_INT(hxq_doc_insert_json(d, "other", "{}", 2, &id, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(id, 1); /* per collection */
    hxq_doc_id(2, raw);
    HXCHECK_EQ_INT(hxq_doc_get_json(d, "log", raw, 8, &j, NULL), HXQ_OK);
    HXCHECK_EQ_STR(j, "{\"n\":2}");
    hxq_doc_free(d, j);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);

    /* after a reopen they go on from the largest */
    o.flags = 0;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    d = docs_of(db);
    HXCHECK_EQ_INT(hxq_doc_insert_json(d, "log", "{}", 2, &id, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(id, 102);
    hxq_doc_id(UINT64_MAX, raw); /* the last one: then there are none left */
    HXCHECK_EQ_INT(hxq_doc_put_json(d, "log", raw, 8, "{}", 2, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_doc_insert_json(d, "log", "{}", 2, &id, NULL), HXQ_E_TOO_LARGE);
    HXCHECK_EQ_UINT(count_of(d, "log"), 6);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

HXTEST(collections_made_listed_dropped)
{
    const char *p = test_path("colls.db");
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d;
    char id[16];
    int i;

    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    d = docs_of(db);
    HXCHECK_EQ_INT(hxq_coll_create(d, "empty"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_coll_create(d, "empty"), HXQ_OK); /* again: fine */
    HXCHECK_EQ_INT(hxq_coll_create(d, ""), HXQ_E_INVALID);
    for (i = 0; i < 3000; i++) { /* more than one drop chunk */
        snprintf(id, sizeof id, "id-%05d", i);
        HXREQUIRE_EQ_INT(putj(d, "big", id, "{\"x\":1}"), HXQ_OK);
    }
    HXCHECK_EQ_INT(putj(d, "a", "1", "{}"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "b", "1", "{}"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "a\xC3\xA9", "1", "{}"), HXQ_OK); /* "aé": after "b"? no: bytes */
    HXCHECK_EQ_INT(hxq_put(db, "plain", 5, "kv", 2), HXQ_OK);  /* KV keys beside them */
    HXCHECK_EQ_STR(list(d), "a:1,a\xC3\xA9:1,b:1,big:3000,empty:0,");

    HXCHECK_EQ_INT(hxq_doc_delete(d, "a", "1", 1), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "empty", "1", "{}"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_doc_delete(d, "empty", "1", 1), HXQ_OK); /* made: it stays */
    HXCHECK_EQ_STR(list(d), "a\xC3\xA9:1,b:1,big:3000,empty:0,");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);

    /* a reopen finds the same */
    o.flags = 0;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    d = docs_of(db);
    HXCHECK_EQ_STR(list(d), "a\xC3\xA9:1,b:1,big:3000,empty:0,");
    HXCHECK_EQ_INT(hxq_coll_drop(d, "big"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_coll_drop(d, "empty"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_coll_drop(d, "empty"), HXQ_NOT_FOUND);
    HXCHECK_EQ_STR(list(d), "a\xC3\xA9:1,b:1,");
    HXCHECK_EQ_UINT(hxq_count(db), 3); /* two documents and "plain" */
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    d = docs_of(db);
    HXCHECK_EQ_STR(list(d), "a\xC3\xA9:1,b:1,");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

HXTEST(scan_cursors)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    hxq_cursor *c = NULL;
    const void *id, *doc;
    uint32_t idlen;
    size_t len;
    int seen[10], i, n = 0;

    for (i = 0; i < 10; i++) {
        char id_s[12], json[32];
        snprintf(id_s, sizeof id_s, "%d", i);
        snprintf(json, sizeof json, "{\"i\":%d}", i);
        HXREQUIRE_EQ_INT(putj(d, "c", id_s, json), HXQ_OK);
        HXREQUIRE_EQ_INT(putj(d, "c2", id_s, "{}"), HXQ_OK); /* a name it begins */
    }
    HXREQUIRE_EQ_INT(putj(d, "c", "3", "{\"i\":3}"), HXQ_OK); /* rewritten: once */
    HXREQUIRE_EQ_INT(hxq_doc_delete(d, "c", "7", 1), HXQ_OK);
    HXCHECK_EQ_INT(hxq_doc_scan(d, "none", &c), HXQ_NOT_FOUND);
    HXCHECK(c == NULL);
    HXREQUIRE_EQ_INT(hxq_doc_scan(d, "c", &c), HXQ_OK);
    memset(seen, 0, sizeof seen);
    while (hxq_cursor_next(c, &id, &idlen, &doc, &len) == HXQ_OK) {
        int k;
        HXREQUIRE_EQ_UINT(idlen, 1);
        k = ((const char *)id)[0] - '0';
        HXREQUIRE(k >= 0 && k < 10);
        HXCHECK(!seen[k]);
        seen[k] = 1;
        HXCHECK_EQ_UINT(len, 4); /* a1 61 69 0k */
        HXCHECK_EQ_UINT(((const uint8_t *)doc)[3], (unsigned)k);
        n++;
        /* while it is open: no writes, no closing */
        HXCHECK_EQ_INT(putj(d, "c", "x", "{}"), HXQ_E_BUSY);
        HXCHECK_EQ_INT(hxq_doc_delete(d, "c", "1", 1), HXQ_E_BUSY);
        HXCHECK_EQ_INT(hxq_coll_drop(d, "c2"), HXQ_E_BUSY);
        HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_E_BUSY);
        HXCHECK_EQ_INT(hxq_docs_compact(d), HXQ_E_BUSY);
        HXCHECK(getj(d, "c", "1") != NULL); /* reads are fine */
    }
    HXCHECK_EQ_INT(n, 9);
    HXCHECK(!seen[7]);
    HXCHECK_EQ_INT(hxq_cursor_next(c, &id, &idlen, &doc, &len), HXQ_NOT_FOUND);
    hxq_cursor_close(c);
    hxq_cursor_close(NULL);
    HXCHECK_EQ_INT(putj(d, "c", "x", "{}"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

HXTEST(read_only_databases)
{
    const char *p = test_path("ro.db");
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    d = docs_of(db);
    HXREQUIRE_EQ_INT(putj(d, "c", "x", "{\"a\":[1,2.5,\"three\"]}"), HXQ_OK);
    hxq_docs_close(d);
    hxq_close(db);
    o.flags = HXQ_OPEN_READONLY;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    d = docs_of(db);
    HXCHECK_EQ_STR(getj(d, "c", "x"), "{\"a\":[1,2.5,\"three\"]}");
    HXCHECK_EQ_INT(putj(d, "c", "y", "{}"), HXQ_E_READONLY);
    HXCHECK_EQ_INT(hxq_coll_create(d, "new"), HXQ_E_READONLY);
    HXCHECK_EQ_STR(list(d), "c:1,"); /* the failed writes left no trace */
    hxq_docs_close(d);
    hxq_close(db);
}

/* ---- a random run against a model ------------------------------------------------------------ */

#define NC 3
#define NID 12
static const char *const coll_names[NC] = { "a", "b\xC3\xBC", "ab" };

typedef struct
{
    int made;            /* hxq_coll_create'd */
    int has[NID + 64];   /* ids 0..NID-1: "id<k>"; NID+k: number id k+1 */
    char json[NID + 64][64];
    uint64_t next;       /* next number id */
} mcoll;

static void id_of(int k, char *buf, uint32_t *len)
{
    if (k < NID) {
        *len = (uint32_t)sprintf(buf, "id%d", k);
    } else {
        hxq_doc_id((uint64_t)(k - NID + 1), (uint8_t *)buf);
        *len = 8;
    }
}

static void check_model(hxq_docs *d, mcoll *m)
{
    char want_list[512];
    size_t wl = 0;
    int c, k;
    /* the names, sorted bytewise: "a" < "ab" < "b\xC3\xBC" */
    static const int order[NC] = { 0, 2, 1 };
    want_list[0] = 0;
    for (k = 0; k < NC; k++) {
        mcoll *mc = &m[order[k]];
        int cnt = 0, i;
        for (i = 0; i < NID + 64; i++)
            cnt += mc->has[i];
        if (mc->made || cnt)
            wl += (size_t)sprintf(want_list + wl, "%s:%d,", coll_names[order[k]], cnt);
    }
    HXREQUIRE_EQ_STR(list(d), want_list);
    for (c = 0; c < NC; c++)
        for (k = 0; k < NID + 64; k++) {
            char id[16], *j = NULL;
            uint32_t idlen;
            hxq_status s;
            id_of(k, id, &idlen);
            s = hxq_doc_get_json(d, coll_names[c], id, idlen, &j, NULL);
            if (m[c].has[k]) {
                HXREQUIRE_EQ_INT(s, HXQ_OK);
                HXREQUIRE_EQ_STR(j, m[c].json[k]);
            } else {
                HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
            }
            hxq_doc_free(d, j);
        }
    for (c = 0; c < NC; c++) { /* a scan gives each document once */
        hxq_cursor *cur = NULL;
        int seen = 0, total = 0, i;
        const void *id;
        uint32_t idlen;
        for (i = 0; i < NID + 64; i++)
            total += m[c].has[i];
        if (hxq_doc_scan(d, coll_names[c], &cur) != HXQ_OK)
            continue;
        while (hxq_cursor_next(cur, &id, &idlen, NULL, NULL) == HXQ_OK)
            seen++;
        hxq_cursor_close(cur);
        HXREQUIRE_EQ_INT(seen, total);
    }
}

HXTEST(random_against_model, .timeout_ms = 120000)
{
    const char *p = test_path("random_docs.db");
    static mcoll m[NC];
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d;
    uint32_t r = 2024;
    int step;

    memset(m, 0, sizeof m);
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    d = docs_of(db);
    for (step = 0; step < 4000; step++) {
        int c, k, op;
        char id[16], json[64];
        uint32_t idlen;
        r ^= r << 13;
        r ^= r >> 17;
        r ^= r << 5;
        c = (int)(r % NC);
        k = (int)((r >> 8) % NID);
        op = (int)((r >> 16) % 100);
        snprintf(json, sizeof json, "{\"s\":%d,\"t\":\"%c\"}", step, 'a' + (int)(r % 26));
        if (op < 45) {
            id_of(k, id, &idlen);
            HXREQUIRE_EQ_INT(hxq_doc_put_json(d, coll_names[c], id, idlen, json,
                                              strlen(json), NULL), HXQ_OK);
            m[c].has[k] = 1;
            snprintf(m[c].json[k], sizeof m[c].json[k], "%s", json);
        } else if (op < 60) {
            uint64_t got = 0;
            if (m[c].next + 1 >= 64)
                continue;
            HXREQUIRE_EQ_INT(hxq_doc_insert_json(d, coll_names[c], json, strlen(json),
                                                 &got, NULL), HXQ_OK);
            HXREQUIRE_EQ_UINT(got, m[c].next + 1);
            m[c].has[NID + m[c].next] = 1;
            snprintf(m[c].json[NID + m[c].next], 64, "%s", json);
            m[c].next++;
        } else if (op < 90) {
            int which = (r >> 24) % 2 ? k : NID + (int)((r >> 8) % 8);
            id_of(which, id, &idlen);
            HXREQUIRE_EQ_INT(hxq_doc_delete(d, coll_names[c], id, idlen),
                             m[c].has[which] ? HXQ_OK : HXQ_NOT_FOUND);
            m[c].has[which] = 0;
            { /* a collection that went with its last document starts over */
                int i, any = m[c].made;
                for (i = 0; i < NID + 64; i++)
                    any |= m[c].has[i];
                if (!any)
                    m[c].next = 0;
            }
        } else if (op < 95) {
            HXREQUIRE_EQ_INT(hxq_coll_create(d, coll_names[c]), HXQ_OK);
            m[c].made = 1;
        } else if (op < 97) {
            int i, any = m[c].made;
            for (i = 0; i < NID + 64; i++)
                any |= m[c].has[i];
            HXREQUIRE_EQ_INT(hxq_coll_drop(d, coll_names[c]), any ? HXQ_OK : HXQ_NOT_FOUND);
            memset(m[c].has, 0, sizeof m[c].has);
            m[c].made = 0;
            /* number ids go on from the largest still there: none now */
            m[c].next = 0;
        } else {
            HXREQUIRE_EQ_INT(hxq_put(db, "kv", 2, json, (uint32_t)strlen(json)), HXQ_OK);
        }
        if (step % 50 == 0)
            check_model(d, m);
        if (step % 700 == 699) { /* reopen: the handle must rebuild the same */
            HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            o.flags = 0;
            HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
            d = docs_of(db);
            /* number ids after a reopen: one past the largest that is left */
            {
                int c2, i;
                for (c2 = 0; c2 < NC; c2++) {
                    uint64_t top = 0;
                    for (i = 0; i < 64; i++)
                        if (m[c2].has[NID + i])
                            top = (uint64_t)i + 1;
                    m[c2].next = top;
                }
            }
            check_model(d, m);
        }
    }
    check_model(d, m);
    HXREQUIRE_EQ_INT(hxq_docs_compact(d), HXQ_OK);
    check_model(d, m);
    hxq_docs_close(d);
    hxq_close(db);
}

/* ---- allocation failure ------------------------------------------------------------------- */

static int script(long fail, int once)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, fail);
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    hxq_cursor *cur = NULL;
    int nomems = 0, i;
    hxq_status s;
    char *j = NULL;
    void *doc = NULL;
    uint64_t id;

    c.fail_once = once;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.alloc = &a;
    s = hxq_open(NULL, &o, &db);
    if (s != HXQ_OK) {
        HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
        HXCHECK_EQ_INT(c.live, 0);
        return c.failures == 0;
    }
#define STEP(call)                                                           \
    do {                                                                     \
        s = (call);                                                          \
        if (s == HXQ_E_NOMEM)                                                \
            nomems++;                                                        \
        else                                                                 \
            HXCHECK(s == HXQ_OK || s == HXQ_NOT_FOUND);                      \
    } while (0)
    STEP(hxq_docs_open(db, &d));
    if (s == HXQ_OK) {
        STEP(hxq_coll_create(d, "made"));
        for (i = 0; i < 40; i++) {
            char id_s[16], json[96];
            snprintf(id_s, sizeof id_s, "doc-%d", i);
            snprintf(json, sizeof json,
                     "{\"i\":%d,\"name\":\"a name long enough to grow buffers %d\"}", i, i);
            STEP(hxq_doc_put_json(d, i % 2 ? "odd" : "even", id_s, (uint32_t)strlen(id_s),
                                  json, strlen(json), NULL));
        }
        STEP(hxq_doc_insert_json(d, "made", "{\"x\":[1,2,3]}", 13, &id, NULL));
        STEP(hxq_doc_get_json(d, "even", "doc-4", 5, &j, NULL));
        hxq_doc_free(d, j);
        STEP(hxq_doc_get(d, "odd", "doc-5", 5, &doc, NULL));
        hxq_doc_free(d, doc);
        STEP(hxq_doc_scan(d, "even", &cur));
        if (s == HXQ_OK) {
            while ((s = hxq_cursor_next(cur, NULL, NULL, NULL, NULL)) == HXQ_OK)
                ;
            if (s == HXQ_E_NOMEM)
                nomems++;
            hxq_cursor_close(cur);
        }
        STEP(hxq_doc_delete(d, "odd", "doc-3", 5));
        STEP(hxq_coll_drop(d, "even"));
        STEP(hxq_docs_compact(d));
        /* whatever failed, the handle agrees with a fresh one */
        {
            hxq_docs *fresh = NULL;
            char mine[1024], theirs[1024];
            c.paused = 1;
            snprintf(mine, sizeof mine, "%s", list(d));
            HXREQUIRE_EQ_INT(hxq_docs_open(db, &fresh), HXQ_OK);
            snprintf(theirs, sizeof theirs, "%s", list(fresh));
            HXCHECK_EQ_STR(mine, theirs);
            hxq_docs_close(fresh);
            c.paused = 0;
        }
        HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    }
#undef STEP
    if (hxq_close(db) == HXQ_E_NOMEM) /* its sync marker may not fit */
        nomems++;
    HXCHECK_EQ_INT(c.live, 0);
    HXCHECK_EQ_UINT(c.bytes, 0);
    if (once)
        HXCHECK_EQ_INT(nomems, (int)c.failures);
    return c.failures == 0;
}

HXTEST(allocation_failure_at_every_step, .timeout_ms = 120000)
{
    long fail;
    int once;
    for (once = 0; once < 2; once++) {
        for (fail = 0; fail < 5000; fail++)
            if (script(fail, once))
                break;
        HXCHECK(fail < 5000);
        hxtests_note("%s: %ld allocation points", once ? "once" : "from there on", fail);
    }
}

HXTESTS_MAIN()
