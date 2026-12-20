/*
 * dindex: secondary indexes (hxq_dindex.c and the planner in
 * hxq_query.c): declaring, listing, dropping and keeping them, the
 * metadata on disk, which plan a query gets, values whose index keys
 * collide (long text, large integers, -0.0, NaN, arrays) still coming out
 * in order, large collections, and allocation failure at every step.
 * (Random queries with and without indexes are compared in query.c.)
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxq_doc.h"
#include "hxq_doc_internal.h"
#include "test_alloc.h"

#include <stdio.h>
#include <stdlib.h>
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

static void putj(hxq_docs *d, const char *coll, const char *id, const char *json)
{
    HXREQUIRE_EQ_INT(hxq_doc_put_json(d, coll, id, (uint32_t)strlen(id), json,
                                      strlen(json), NULL), HXQ_OK);
}

static void puthex(hxq_docs *d, const char *coll, const char *id, const char *hex)
{
    uint8_t b[256];
    size_t n = 0;
    while (*hex) {
        unsigned v;
        if (*hex == ' ') {
            hex++;
            continue;
        }
        sscanf(hex, "%2x", &v);
        b[n++] = (uint8_t)v;
        hex += 2;
    }
    HXREQUIRE_EQ_INT(hxq_doc_put(d, coll, id, (uint32_t)strlen(id), b, n), HXQ_OK);
}

static int str_cmp(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static char result[65536];

/* Run a query in the QL: ids "a,b" (sorted here when unordered), or
 * "<status>". *plan (if not NULL): "scan" or "index PATH mode M ranges R". */
static const char *ql(hxq_docs *d, const char *coll, const char *text, char *plan)
{
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id;
    uint32_t idlen;
    static char *ids[20000];
    size_t n = 0, i, at = 0;
    int sort = strstr(text, "order") == NULL;
    hxq_status s = hxq_query_parse(d, text, strlen(text), &q, NULL, NULL);
    result[0] = 0;
    if (s == HXQ_OK)
        s = hxq_query_open(d, coll, q, &cur);
    if (s != HXQ_OK) {
        snprintf(result, sizeof result, "<%s>", hxq_status_str(s));
        hxq_query_free(q);
        return result;
    }
    if (plan) {
        int mode;
        uint32_t nr;
        const char *p = hxq__cursor_plan(cur, &mode, &nr);
        if (p)
            sprintf(plan, "index %s mode %d ranges %u", p, mode, nr);
        else
            sprintf(plan, "scan mode %d", mode);
    }
    while ((s = hxq_cursor_next(cur, &id, &idlen, NULL, NULL)) == HXQ_OK && n < 20000) {
        ids[n] = (char *)malloc(idlen + 1);
        memcpy(ids[n], id, idlen);
        ids[n++][idlen] = 0;
    }
    hxq_cursor_close(cur);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    if (sort)
        qsort(ids, n, sizeof *ids, str_cmp);
    for (i = 0; i < n; i++) {
        at += (size_t)snprintf(result + at, sizeof result - at, "%s%s", i ? "," : "", ids[i]);
        free(ids[i]);
    }
    if (s != HXQ_NOT_FOUND)
        snprintf(result, sizeof result, "<%s>", hxq_status_str(s));
    return result;
}

/* The indexes of a collection as "p1|p2|". */
static const char *indexes(hxq_docs *d, const char *coll)
{
    static char out[1024];
    const char *p;
    uint32_t i;
    size_t at = 0;
    out[0] = 0;
    for (i = 0; hxq_index_at(d, coll, i, &p) == HXQ_OK; i++)
        at += (size_t)snprintf(out + at, sizeof out - at, "%s|", p);
    return out;
}

/* ---- declaring --------------------------------------------------------------------- */

HXTEST(create_list_drop)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    hxq_cursor *cur;
    char name[16];
    int i;

    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "n.x"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "\"a\""), HXQ_OK); /* the same path */
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "items[0]"), HXQ_OK);
    HXCHECK_EQ_STR(indexes(d, "c"), "a|n.x|items[0]|");
    {
        uint64_t n = 9;
        HXCHECK_EQ_INT(hxq_coll_info(d, "c", &n), HXQ_OK); /* made, and empty */
        HXCHECK_EQ_UINT(n, 0);
    }
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "\"n\".x"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "n.x"), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_index_drop(d, "nope", "a"), HXQ_NOT_FOUND);
    HXCHECK_EQ_STR(indexes(d, "c"), "a|items[0]|");
    HXCHECK_EQ_STR(indexes(d, "nope"), "");

    /* arguments */
    HXCHECK_EQ_INT(hxq_index_create(NULL, "c", "a"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_create(d, "", "a"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a..b"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_create(d, "new", ""), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_coll_info(d, "new", NULL), HXQ_NOT_FOUND); /* not made */
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "a["), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_at(d, "c", 2, NULL), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_index_at(NULL, "c", 0, NULL), HXQ_E_INVALID);

    /* 32 a collection */
    for (i = 0; i < HXQ_MAX_INDEXES; i++) {
        snprintf(name, sizeof name, "f%d", i);
        HXCHECK_EQ_INT(hxq_index_create(d, "many", name), HXQ_OK);
    }
    HXCHECK_EQ_INT(hxq_index_create(d, "many", "more"), HXQ_E_TOO_LARGE);
    HXCHECK_EQ_INT(hxq_index_create(d, "many", "f7"), HXQ_OK); /* already there */

    /* not while a cursor is open */
    HXREQUIRE_EQ_INT(hxq_doc_scan(d, "c", &cur), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "b"), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "a"), HXQ_E_BUSY);
    hxq_cursor_close(cur);

    /* a collection kept by its indexes keeps them when its documents go;
     * dropping it drops them */
    putj(d, "c", "x", "{\"a\":1}");
    HXCHECK_EQ_INT(hxq_doc_delete(d, "c", "x", 1), HXQ_OK);
    HXCHECK_EQ_STR(indexes(d, "c"), "a|items[0]|");
    HXCHECK_EQ_INT(hxq_coll_drop(d, "c"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_coll_info(d, "c", NULL), HXQ_NOT_FOUND);
    putj(d, "c", "x", "{\"a\":1}");
    HXCHECK_EQ_STR(indexes(d, "c"), "");

    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

HXTEST(kept_in_the_metadata)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d;
    uint8_t v[64];
    uint32_t vl = 0;
    static const uint8_t mkey[] = { 0, 'm', 'p' };
    static const uint8_t want[] = { 0xA1, 0x67, 'i', 'n', 'd', 'e', 'x', 'e', 's', 0x82,
                                    0x61, 'a', 0x63, 'n', '.', 'x' };
    const char *path = test_path("meta.hxq");
    char plan[128];

    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    d = docs_of(db);
    putj(d, "p", "1", "{\"a\":2,\"n\":{\"x\":\"q\"}}");
    putj(d, "p", "2", "{\"a\":1}");
    HXCHECK_EQ_INT(hxq_index_create(d, "p", "a"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "p", "n.x"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(db, mkey, 3, v, sizeof v, &vl), HXQ_OK);
    HXCHECK(vl == sizeof want && memcmp(v, want, vl) == 0);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);

    /* reopened: declared, built when wanted */
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    d = docs_of(db);
    HXCHECK_EQ_STR(indexes(d, "p"), "a|n.x|");
    HXCHECK_EQ_STR(ql(d, "p", "order by a", plan), "2,1");
    HXCHECK_EQ_STR(plan, "index a mode 2 ranges 1");
    HXCHECK_EQ_INT(hxq_index_drop(d, "p", "a"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_drop(d, "p", "n.x"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(db, mkey, 3, v, sizeof v, &vl), HXQ_OK);
    HXCHECK(vl == 1 && v[0] == 0xA0);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);

    /* read-only: queries build and use indexes; declaring is a write */
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    d = docs_of(db);
    HXCHECK_EQ_INT(hxq_index_create(d, "p", "a"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    o.flags = HXQ_OPEN_READONLY;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    d = docs_of(db);
    HXCHECK_EQ_STR(ql(d, "p", "a = 1", plan), "2");
    HXCHECK_EQ_STR(plan, "index a mode 0 ranges 1");
    HXCHECK_EQ_INT(hxq_index_create(d, "p", "b"), HXQ_E_READONLY);
    HXCHECK_EQ_INT(hxq_index_drop(d, "p", "a"), HXQ_E_READONLY);
    HXCHECK_EQ_STR(indexes(d, "p"), "a|");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

HXTEST(bad_metadata_is_corrupt)
{
    static const struct
    {
        const char *what;
        uint8_t v[16];
        uint32_t n;
    } bad[] = {
        { "not a map", { 0x80 }, 1 },
        { "indexes not an array", { 0xA1, 0x67, 'i', 'n', 'd', 'e', 'x', 'e', 's', 0x05 }, 10 },
        { "a path not text", { 0xA1, 0x67, 'i', 'n', 'd', 'e', 'x', 'e', 's', 0x81, 0x01 }, 11 },
        { "a bad path", { 0xA1, 0x67, 'i', 'n', 'd', 'e', 'x', 'e', 's', 0x81, 0x62, 'a', '.' }, 13 },
        { "cut short", { 0xA1, 0x67, 'i', 'n', 'd', 'e', 'x', 'e', 's', 0x82, 0x61, 'a' }, 12 },
    };
    static const uint8_t mkey[] = { 0, 'm', 'p' };
    size_t k;
    for (k = 0; k < sizeof bad / sizeof bad[0]; k++) {
        hxq_db *db = open_ram();
        hxq_docs *d = NULL;
        HXREQUIRE_EQ_INT(hxq__put_raw(db, mkey, 3, bad[k].v, bad[k].n), HXQ_OK);
        if (hxq_docs_open(db, &d) != HXQ_E_CORRUPT)
            hxtests_note("%s", bad[k].what);
        HXCHECK(d == NULL);
        hxq_close(db);
    }
    { /* other keys are fine, for later versions */
        static const uint8_t other[] = { 0xA1, 0x61, 'z', 0x01 };
        hxq_db *db = open_ram();
        hxq_docs *d;
        HXREQUIRE_EQ_INT(hxq__put_raw(db, mkey, 3, other, sizeof other), HXQ_OK);
        d = docs_of(db);
        HXCHECK_EQ_STR(indexes(d, "p"), "");
        HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
        hxq_close(db);
    }
}

/* ---- plans ------------------------------------------------------------------------------ */

HXTEST(which_plan)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    char plan[128];
    int i;
    for (i = 0; i < 20; i++) {
        char id[16], json[64];
        snprintf(id, sizeof id, "%02d", i);
        snprintf(json, sizeof json, "{\"a\":%d,\"b\":\"%c\",\"c\":%d}", i % 7, 'p' + i % 3, i);
        putj(d, "t", id, json);
    }
    HXREQUIRE_EQ_INT(hxq_index_create(d, "t", "a"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "t", "b"), HXQ_OK);

    HXCHECK_EQ_STR(ql(d, "t", "a = 3", plan), "03,10,17");
    HXCHECK_EQ_STR(plan, "index a mode 0 ranges 1");
    HXCHECK_EQ_STR(ql(d, "t", "c > 1 and a = 1.0", plan), "08,15");
    HXCHECK_EQ_STR(plan, "index a mode 0 ranges 1");
    HXCHECK_EQ_STR(ql(d, "t", "a in [1, 1.0, 2, \"x\"]", plan), "01,02,08,09,15,16");
    HXCHECK_EQ_STR(plan, "index a mode 0 ranges 3");
    HXCHECK_EQ_STR(ql(d, "t", "a in []", plan), "");
    HXCHECK_EQ_STR(plan, "index a mode 0 ranges 0");
    HXCHECK_EQ_STR(ql(d, "t", "a > 4 and a <= 5", plan), "05,12,19");
    HXCHECK_EQ_STR(plan, "index a mode 0 ranges 1");
    HXCHECK_EQ_STR(ql(d, "t", "a > 1 and a < \"x\"", plan), "");
    HXCHECK_EQ_STR(plan, "index a mode 0 ranges 0");
    HXCHECK_EQ_STR(ql(d, "t", "a > 5 and a < 1", plan), "");
    HXCHECK_EQ_STR(plan, "index a mode 0 ranges 0");
    HXCHECK_EQ_STR(ql(d, "t", "b = \"q\" and a >= 5", plan), "13,19");
    HXCHECK_EQ_STR(plan, "index b mode 0 ranges 1"); /* = before a range */
    /* no help */
    HXCHECK_EQ_STR(ql(d, "t", "a != 1", plan), "00,02,03,04,05,06,07,09,10,11,12,13,14,16,17,18,19");
    HXCHECK_EQ_STR(plan, "scan mode 0");
    HXCHECK_EQ_STR(ql(d, "t", "a = 1 or a = 2", plan), "01,02,08,09,15,16");
    HXCHECK_EQ_STR(plan, "scan mode 0");
    HXCHECK_EQ_STR(ql(d, "t", "not a = 1 and exists(a) and c = 3", plan), "03");
    HXCHECK_EQ_STR(plan, "scan mode 0");
    HXCHECK_EQ_STR(ql(d, "t", "c = 3", plan), "03");
    HXCHECK_EQ_STR(plan, "scan mode 0");
    /* orders */
    HXCHECK_EQ_STR(ql(d, "t", "order by a limit 4", plan), "00,07,14,01");
    HXCHECK_EQ_STR(plan, "index a mode 2 ranges 1");
    HXCHECK_EQ_STR(ql(d, "t", "a < 2 order by a desc, c desc", plan), "15,08,01,14,07,00");
    HXCHECK_EQ_STR(plan, "index a mode 2 ranges 1");
    HXCHECK_EQ_STR(ql(d, "t", "a in [6, 0] order by a desc offset 2", plan), "00,07,14");
    HXCHECK_EQ_STR(plan, "index a mode 2 ranges 2");
    HXCHECK_EQ_STR(ql(d, "t", "b = \"r\" order by a limit 3", plan), "14,08,02");
    HXCHECK_EQ_STR(plan, "index b mode 1 ranges 1");
    HXCHECK_EQ_STR(ql(d, "t", "c >= 17 order by a", plan), "17,18,19");
    HXCHECK_EQ_STR(plan, "index a mode 2 ranges 1");
    HXCHECK_EQ_STR(ql(d, "t", "order by c desc limit 2", plan), "19,18");
    HXCHECK_EQ_STR(plan, "scan mode 1");

    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* Values whose keys collide still come out in their order. */
HXTEST(colliding_keys_keep_their_order)
{
    hxq_db *db1 = open_ram(), *db2 = open_ram();
    hxq_docs *d[2];
    static char plain[65536];
    static const char *const orders[] = {
        "order by v", "order by v desc", "order by v limit 3 offset 2",
        "order by v desc limit 5 offset 7", "v >= 0 order by v", "v < 9007199254740994 order by v desc",
        "v > \"abcdefghijklmn\" order by v", "v = 0", "v = 9007199254740992", "v = nan",
        "v in [0, \"abcdefghijklmn\", [1]] order by v desc", "v <= \"abcdefghijklmnz\"",
        "order by v, w desc", "w = 1 order by v desc",
    };
    char plan[128];
    size_t k;
    int j;
    d[0] = docs_of(db1);
    d[1] = docs_of(db2);
    HXREQUIRE_EQ_INT(hxq_index_create(d[1], "k", "v"), HXQ_OK);
    for (j = 0; j < 2; j++) {
        /* text sharing its first 14 bytes */
        putj(d[j], "k", "t1", "{\"v\":\"abcdefghijklmnz\",\"w\":1}");
        putj(d[j], "k", "t2", "{\"v\":\"abcdefghijklmn\",\"w\":2}");
        putj(d[j], "k", "t3", "{\"v\":\"abcdefghijklm\",\"w\":1}");
        putj(d[j], "k", "t4", "{\"v\":\"abcdefghijklmna\",\"w\":2}");
        putj(d[j], "k", "t5", "{\"v\":\"abcdefghijklmn\\u0000\",\"w\":1}");
        putj(d[j], "k", "t6", "{\"v\":\"abcdefghijklmnb\",\"w\":2}");
        /* integers past 2^53 sharing a double */
        putj(d[j], "k", "n1", "{\"v\":9007199254740993,\"w\":1}");
        putj(d[j], "k", "n2", "{\"v\":9007199254740992,\"w\":2}");
        putj(d[j], "k", "n3", "{\"v\":9007199254740992.0,\"w\":1}");
        putj(d[j], "k", "n4", "{\"v\":9007199254740994,\"w\":2}");
        putj(d[j], "k", "n5", "{\"v\":-0.0,\"w\":1}");
        putj(d[j], "k", "n6", "{\"v\":0,\"w\":2}");
        puthex(d[j], "k", "n7", "a2 61 76 f9 7e 00 61 77 01"); /* NaN */
        puthex(d[j], "k", "n8", "a2 61 76 f9 7c 00 61 77 02"); /* infinity */
        putj(d[j], "k", "n9", "{\"v\":18446744073709551615,\"w\":1}");
        putj(d[j], "k", "n10", "{\"v\":18446744073709551614,\"w\":2}");
        /* bytes, arrays, maps: one key per class beyond a prefix */
        puthex(d[j], "k", "b1", "a2 61 76 4f 00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0f 61 77 01");
        puthex(d[j], "k", "b2", "a2 61 76 4f 00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 61 77 02");
        putj(d[j], "k", "a1", "{\"v\":[2],\"w\":1}");
        putj(d[j], "k", "a2", "{\"v\":[1,5],\"w\":2}");
        putj(d[j], "k", "a3", "{\"v\":[1],\"w\":1}");
        putj(d[j], "k", "m1", "{\"v\":{\"b\":1},\"w\":2}");
        putj(d[j], "k", "m2", "{\"v\":{\"a\":2},\"w\":1}");
        putj(d[j], "k", "x1", "{\"w\":1}");
        putj(d[j], "k", "x2", "{\"v\":null}");
        putj(d[j], "k", "x3", "{\"v\":false}");
    }
    for (k = 0; k < sizeof orders / sizeof orders[0]; k++) {
        snprintf(plain, sizeof plain, "%s", ql(d[0], "k", orders[k], NULL));
        HXCHECK_EQ_STR(ql(d[1], "k", orders[k], plan), plain);
        if (strncmp(plan, "index v", 7) != 0)
            hxtests_note("%s: %s", orders[k], plan);
        HXCHECK(strncmp(plan, "index v", 7) == 0);
    }
    HXCHECK_EQ_STR(ql(d[1], "k", "order by v", NULL),
                   "x1,x2,x3,n5,n6,n2,n3,n1,n4,n10,n9,n8,n7,t3,t2,t5,t4,t6,t1,b2,b1,a3,a2,a1,m2,m1");
    HXCHECK_EQ_INT(hxq_docs_close(d[0]), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d[1]), HXQ_OK);
    hxq_close(db1);
    hxq_close(db2);
}

/* A large collection: big groups, the pool growing, nodes freed and reused, and an
 * ordered limit that needs only the start of the index. */
HXTEST(large_collections, .timeout_ms = 120000)
{
    hxq_db *db1 = open_ram(), *db2 = open_ram();
    hxq_docs *d[2];
    static char plain[65536];
    static const char *const qs[] = {
        "order by s, v limit 10", "order by v desc limit 10 offset 4990",
        "s = \"b\" order by v limit 7 offset 100", "v >= 1000 and v < 1010 order by s desc",
        "s in [\"a\", \"c\"] and v < 30", "order by s desc limit 2000 offset 9000",
    };
    char plan[128];
    size_t k;
    int i, j;
    d[0] = docs_of(db1);
    d[1] = docs_of(db2);
    HXREQUIRE_EQ_INT(hxq_index_create(d[1], "big", "s"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d[1], "big", "v"), HXQ_OK);
    HXCHECK_EQ_STR(ql(d[1], "big", "order by v", NULL), ""); /* made by its index */
    for (i = 0; i < 10000; i++) {
        char id[16], json[64];
        snprintf(id, sizeof id, "%05d", (i * 7919) % 10000);
        snprintf(json, sizeof json, "{\"s\":\"%c\",\"v\":%d}", 'a' + i % 3, (i * 31) % 5000);
        for (j = 0; j < 2; j++)
            putj(d[j], "big", id, json);
        if (i == 5000) /* built half-way: kept up to date after */
            HXCHECK_EQ_STR(ql(d[1], "big", "v = 1 and s = \"q\"", NULL), "");
    }
    /* deletes and rewrites, so nodes are freed and reused */
    for (i = 0; i < 10000; i += 3) {
        char id[16];
        snprintf(id, sizeof id, "%05d", i);
        for (j = 0; j < 2; j++)
            HXREQUIRE_EQ_INT(hxq_doc_delete(d[j], "big", id, 5), HXQ_OK);
    }
    for (i = 0; i < 10000; i += 9) {
        char id[16], json[64];
        snprintf(id, sizeof id, "%05d", i);
        snprintf(json, sizeof json, "{\"s\":\"b\",\"v\":%d}", i % 13);
        for (j = 0; j < 2; j++)
            putj(d[j], "big", id, json);
    }
    for (k = 0; k < sizeof qs / sizeof qs[0]; k++) {
        snprintf(plain, sizeof plain, "%s", ql(d[0], "big", qs[k], NULL));
        HXCHECK_EQ_STR(ql(d[1], "big", qs[k], plan), plain);
        HXCHECK(strncmp(plan, "index", 5) == 0);
    }
    HXCHECK_EQ_INT(hxq_docs_compact(d[1]), HXQ_OK); /* records moved */
    for (k = 0; k < sizeof qs / sizeof qs[0]; k++) {
        snprintf(plain, sizeof plain, "%s", ql(d[0], "big", qs[k], NULL));
        HXCHECK_EQ_STR(ql(d[1], "big", qs[k], plan), plain);
    }
    HXCHECK_EQ_INT(hxq_coll_drop(d[1], "big"), HXQ_OK);
    HXCHECK_EQ_STR(ql(d[1], "big", "order by v", NULL), "<not found>");
    HXCHECK_EQ_INT(hxq_docs_close(d[0]), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d[1]), HXQ_OK);
    hxq_close(db1);
    hxq_close(db2);
}

/* ---- allocation failure -------------------------------------------------------------------- */

static char exp_out[16][4096];

/* Each query's results, retrying a next that ran out of memory once. */
static hxq_status run_q(hxq_docs *d, const char *text, char *out, size_t cap, int once,
                        int *nomems)
{
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id;
    uint32_t idlen;
    size_t at = 0;
    hxq_status s = hxq_query_parse(d, text, strlen(text), &q, NULL, NULL);
    if (s == HXQ_E_NOMEM && once) {
        (*nomems)++;
        s = hxq_query_parse(d, text, strlen(text), &q, NULL, NULL);
    }
    if (s != HXQ_OK)
        return s;
    s = hxq_query_open(d, "c", q, &cur);
    if (s == HXQ_E_NOMEM && once) {
        (*nomems)++;
        s = hxq_query_open(d, "c", q, &cur);
    }
    if (s != HXQ_OK) {
        hxq_query_free(q);
        return s;
    }
    out[0] = 0;
    for (;;) {
        s = hxq_cursor_next(cur, &id, &idlen, NULL, NULL);
        if (s == HXQ_E_NOMEM && once) {
            (*nomems)++;
            continue;
        }
        if (s != HXQ_OK)
            break;
        at += (size_t)snprintf(out + at, cap - at, "%.*s,", (int)idlen, (const char *)id);
    }
    hxq_cursor_close(cur);
    hxq_query_free(q);
    return s == HXQ_NOT_FOUND ? HXQ_OK : s;
}

static int script(long fail, int once, int record)
{
    static const char *const qs[] = {
        "a >= 2 order by a desc, n.x limit 5 offset 1", "a in [1, 3]",
        "order by n.x desc", "a > 3",
    };
    counting c;
    hxq_allocator al = counting_allocator(&c, -1);
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    hxq_status s;
    int nomems = 0, i, step = 0;
    char out[4096];

    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.alloc = &al;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    for (i = 0; i < 150; i++) {
        char id[16], json[96];
        snprintf(id, sizeof id, "d%03d", i);
        snprintf(json, sizeof json, "{\"a\":%d,\"n\":{\"x\":\"%c\"}}", i % 6, 'a' + i % 4);
        putj(d, "c", id, json);
    }
    c.calls = 0;
    c.fail_after = fail;
    c.fail_once = once;

#define STEP(call)                                                           \
    do {                                                                     \
        s = (call);                                                          \
        if (s == HXQ_E_NOMEM) {                                              \
            nomems++;                                                        \
            if (once)                                                        \
                s = (call);                                                  \
        }                                                                    \
    } while (0)
#define CHECK_RESULTS()                                                      \
    do {                                                                     \
        size_t k_;                                                           \
        for (k_ = 0; k_ < sizeof qs / sizeof qs[0]; k_++, step++) {          \
            s = run_q(d, qs[k_], out, sizeof out, once, &nomems);            \
            if (s == HXQ_E_NOMEM) {                                          \
                nomems++;                                                    \
                continue;                                                    \
            }                                                                \
            HXCHECK_EQ_INT(s, HXQ_OK);                                       \
            if (record)                                                      \
                snprintf(exp_out[step], sizeof exp_out[step], "%s", out);    \
            else if (once || c.failures == 0)                                \
                HXCHECK_EQ_STR(out, exp_out[step]);                          \
        }                                                                    \
    } while (0)

    STEP(hxq_index_create(d, "c", "a"));
    STEP(hxq_index_create(d, "c", "n.x"));
    CHECK_RESULTS(); /* builds them */
    STEP(hxq_doc_put_json(d, "c", "d007", 4, "{\"a\":5,\"n\":{\"x\":\"z\"}}", 21, NULL));
    STEP(hxq_doc_delete(d, "c", "d008", 4));
    STEP(hxq_doc_insert_json(d, "c", "{\"a\":4}", 7, NULL, NULL));
    for (i = 0; i < 120; i++) { /* past 256 entries: the pool grows during writes */
        char id[16];
        snprintf(id, sizeof id, "e%03d", i);
        STEP(hxq_doc_put_json(d, "c", id, 4, "{\"a\":3,\"n\":{\"x\":\"b\"}}", 21, NULL));
    }
    CHECK_RESULTS();
    STEP(hxq_docs_compact(d));
    CHECK_RESULTS(); /* built again */
    STEP(hxq_index_drop(d, "c", "a"));
#undef STEP
#undef CHECK_RESULTS
    /* whatever failed, a query through an index agrees with a scan */
    c.paused = 1;
    {
        char a[4096], b[4096];
        int n = 0;
        HXCHECK_EQ_INT(run_q(d, "n.x = \"b\" and a >= 0 order by a", a, sizeof a, 0, &n),
                       HXQ_OK);
        HXCHECK_EQ_INT(run_q(d, "not not n.x = \"b\" and a >= 0 order by a", b, sizeof b, 0,
                             &n), HXQ_OK);
        HXCHECK(strlen(a) > 100);
        HXCHECK_EQ_STR(a, b);
    }
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
    HXCHECK_EQ_INT(c.live, 0);
    HXCHECK_EQ_UINT(c.bytes, 0);
    if (once)
        HXCHECK_EQ_INT(nomems, (int)c.failures);
    else
        HXCHECK(c.failures == 0 || nomems > 0);
    return c.failures == 0;
}

HXTEST(allocation_failure_at_every_step, .timeout_ms = 300000)
{
    long fail;
    int once;
    HXREQUIRE(script(-1, 0, 1));
    hxtests_note("first: %s", exp_out[0]);
    for (once = 0; once < 2; once++) {
        for (fail = 0; fail < 20000; fail++)
            if (script(fail, once, 0))
                break;
        HXCHECK(fail < 20000);
        hxtests_note("%s: %ld allocation points", once ? "once" : "from there on", fail);
    }
}

HXTESTS_MAIN()
