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

#include "plan_check.h"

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
        plan_agrees(d, NULL, coll, q, cur);
    }
    while ((s = hxq_cursor_next(cur, &id, &idlen, NULL, NULL)) == HXQ_OK && n < 20000) {
        ids[n] = (char *)malloc(idlen + 1);
        if (idlen) /* (a row has none) */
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

/* Expressions (milestone 57): a path compared with operands alone is
 * computed at the open and planned as any comparison; one computed
 * missing is false; a path inside an expression, or paths on both sides,
 * or an order by an expression, never uses an index. Each result is a
 * full read's. */
HXTEST(expression_plans)
{
    static const struct
    {
        const char *q, *plan, *want;
    } cases[] = {
        { "a = 1 + 2", "index a mode 0 ranges 1", "03,10,17" },
        { "a = 3 * 1.0", "index a mode 0 ranges 1", "03,10,17" },
        { "a = 7 % 4 and c > 5", "index a mode 0 ranges 1", "10,17" },
        { "a > 10 / 2 and a <= 3 * 2", "index a mode 0 ranges 1", "06,13" },
        { "a >= -(-5)", "index a mode 0 ranges 1", "05,06,12,13,19" },
        { "coalesce(3, 3) = a", "index a mode 0 ranges 1", "03,10,17" }, /* (turned round) */
        { "b = lower(\"Q\")", "index b mode 0 ranges 1", "01,04,07,10,13,16,19" },
        { "b = upper(\"q\")", "index b mode 0 ranges 1", "" },
        { "a = round(2.5) and b = \"p\"", "index a mode 0 ranges 1", "03" },
        { "a = 1 / 0", NULL, "" },                     /* missing: false */
        { "a = 1 / 0 and b = \"q\"", "index b mode 0 ranges 1", "" },
        { "a != 1 / 0 and b = \"r\"", "index b mode 0 ranges 1", "02,05,08,11,14,17" },
        { "a > c", NULL, "" },
        { "a = c - 14", NULL, "14,15,16,17,18,19" },
        { "a + 0 = 3", NULL, "03,10,17" },
        { "abs(a) = 3", NULL, "03,10,17" },
        { "a = coalesce(zz, 3)", NULL, "03,10,17" },
        { "c % 7 = a", NULL, "00,01,02,03,04,05,06,07,08,09,10,11,12,13,14,15,16,17,18,19" },
        { "a < 2 order by a * 1", "index a mode 1 ranges 1", "00,07,14,01,08,15" },
        { "order by a * -1 limit 3", NULL, "06,13,05" },
        { "order by a, c * -1 limit 3", "index a mode 2 ranges 1", "14,07,00" },
        { "a in [1, 2] order by b, a + c", "index a mode 1 ranges 2", "09,15,01,16,02,08" },
    };
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    char plan[128];
    static char plain[4096];
    size_t k;
    int i;
    for (i = 0; i < 20; i++) {
        char id[16], json[64];
        snprintf(id, sizeof id, "%02d", i);
        snprintf(json, sizeof json, "{\"a\":%d,\"b\":\"%c\",\"c\":%d}", i % 7, 'p' + i % 3, i);
        putj(d, "t", id, json);
        putj(d, "u", id, json);
    }
    HXREQUIRE_EQ_INT(hxq_index_create(d, "t", "a"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "t", "b"), HXQ_OK);
    for (k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        snprintf(plain, sizeof plain, "%s", ql(d, "u", cases[k].q, NULL));
        HXCHECK_EQ_STR(ql(d, "t", cases[k].q, plan), plain);
        HXCHECK_EQ_STR(plain, cases[k].want);
        if (cases[k].plan ? strcmp(plan, cases[k].plan) != 0 : strncmp(plan, "scan", 4) != 0) {
            hxtests_note("%s: %s", cases[k].q, plan);
            HXCHECK(0);
        }
    }
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* Values whose keys collide still come out in their order. */
/* ---- aggregates on an index (milestone 50) ----------------------------------------- */

static uint64_t agg_now = 10;

static uint64_t agg_clock(void *ctx)
{
    (void)ctx;
    return agg_now;
}

static hxq_db *open_ram_clock(int clock)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    if (clock)
        o.clock = agg_clock;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    return db;
}

/* An aggregate query's rows as JSON, each followed by ";", or "<status>";
 * *mode its plan's mode and *ranges its ranges (an index's, else -1). */
static const char *rows(hxq_docs *d, const char *coll, const char *text, int *mode,
                        int *ranges)
{
    static char out[8192];
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id, *doc;
    uint32_t idlen, nr;
    size_t len, at = 0;
    hxq_status s = hxq_query_parse(d, text, strlen(text), &q, NULL, NULL);
    out[0] = 0;
    if (s == HXQ_OK)
        s = hxq_query_open(d, coll, q, &cur);
    if (s != HXQ_OK) {
        snprintf(out, sizeof out, "<%s>", hxq_status_str(s));
        hxq_query_free(q);
        return out;
    }
    *ranges = hxq__cursor_plan(cur, mode, &nr) ? (int)nr : -1;
    plan_agrees(d, NULL, coll, q, cur);
    while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
        char *json = NULL;
        HXREQUIRE_EQ_INT(hxq_doc_json(d, doc, len, &json, NULL), HXQ_OK);
        at += (size_t)snprintf(out + at, sizeof out - at, "%.*s%s%s;", (int)idlen,
                               (const char *)id, idlen ? ":" : "", json); /* (a projection's id) */
        hxq_doc_free(d, json);
    }
    HXCHECK_EQ_INT(s, HXQ_NOT_FOUND);
    hxq_cursor_close(cur);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    return out;
}

/* Values of v whose index keys collide, of every class; n and w beside. */
static void agg_docs(hxq_docs *d, int expiring)
{
    static const char *const v[] = {
        "false", "true", "-5", "0", "-0.0", "1", "1.0", "9007199254740993",
        "9007199254740992", "3.5", "\"abcdefghijklmnopq1\"", "\"abcdefghijklmnopq2\"",
        "\"b\"", "[1,2]", "[1]", "{\"a\":1}", NULL, "1", "true", "-5"
    };
    int i;
    for (i = 0; i < 20; i++) {
        char id[16], json[160];
        snprintf(id, sizeof id, "k%02d", i);
        if (v[i])
            snprintf(json, sizeof json, "{\"v\":%s,\"n\":%d,\"w\":%d}", v[i], i, i % 3);
        else
            snprintf(json, sizeof json, "{\"n\":%d,\"w\":%d}", i, i % 3);
        putj(d, "r", id, json);
    }
    /* NaN: one group, above every number */
    puthex(d, "r", "nan", "a3 6176 fb7ff8000000000000 616e 01 6177 00");
    for (i = 0; i < 9; i++) { /* every document of "one" has v 7, of "none" none */
        char id[16], json[64];
        snprintf(id, sizeof id, "o%d", i);
        snprintf(json, sizeof json, "{\"v\":%s,\"n\":%d}", i % 2 ? "7" : "7.0", i);
        putj(d, "one", id, json);
        snprintf(json, sizeof json, "{\"n\":%d}", i);
        putj(d, "none", id, json);
    }
    if (expiring) { /* expired, at both ends of v's index and inside */
        static const char *const e[] = { "{\"v\":null,\"n\":1}", "{\"v\":{\"zz\":1},\"n\":1}",
                                         "{\"v\":-5,\"n\":100}", "{\"v\":-99,\"n\":1}",
                                         "{\"v\":7,\"n\":5}" };
        for (i = 0; i < 5; i++) {
            char id[16];
            snprintf(id, sizeof id, "x%d", i);
            HXREQUIRE_EQ_INT(hxq_doc_put_json_expiring(d, i == 4 ? "one" : "r", id, 2, e[i],
                                                       strlen(e[i]), 5, NULL),
                             HXQ_OK);
        }
    }
}

HXTEST(aggregates_on_an_index)
{
    /* {query, collection, the plan with v and w indexed (mode, ranges: -1 no
     * index), and with the clock} */
    static const struct
    {
        const char *q, *coll;
        int mode, ranges, mode_clock;
    } cases[] = {
        /* min, max from an end */
        { "select min(v)", "r", 4, 1, 4 },
        { "select max(v)", "r", 4, 1, 4 },
        { "select max(v) as top order by top limit 1", "r", 4, 1, 4 },
        { "v > 0 select min(v)", "r", 4, 1, 4 },
        { "v >= -5 and v < 3.5 select max(v)", "r", 4, 1, 4 },
        { "v < 3.5 and v > -5 select min(v)", "r", 4, 1, 4 },
        { "v > \"abcdefghijklmnop\" select min(v)", "r", 4, 1, 4 },
        { "v < \"abcdefghijklmnopq2\" select max(v)", "r", 4, 1, 4 },
        { "v > 5 and v < 2 select min(v)", "r", 4, 0, 4 },      /* empty */
        { "v > 1 and v < \"z\" select max(v)", "r", 4, 0, 4 }, /* two classes */
        { "select min(v)", "none", 4, 1, 4 },
        { "select max(v)", "one", 4, 1, 4 },
        { "select min(v) offset 1", "r", 4, 1, 4 },
        /* not from an end */
        { "w = 1 select min(v)", "r", 3, 1, 3 },
        { "n > 3 select max(v)", "r", 3, -1, 3 },
        { "v = 1 select min(v)", "r", 3, 1, 3 },
        { "v != 1 select min(v)", "r", 3, -1, 3 },
        { "not v < 1 select min(v)", "r", 3, -1, 3 },
        { "v > 0 or v < 0 select min(v)", "r", 3, -1, 3 },
        { "select min(v), max(v)", "r", 3, -1, 3 },
        { "select min(n)", "r", 3, -1, 3 },
        { "select sum(v)", "r", 3, -1, 3 },
        { "w > 0 select min(w)", "r", 4, 1, 4 },
        /* rows in the index's order */
        { "group by v select count(*), sum(n), min(n) as lo", "r", 5, 1, 5 },
        { "group by v select count(*) order by v desc", "r", 5, 1, 5 },
        { "group by v, w select count(*) order by v desc, w", "r", 5, 1, 5 },
        { "group by v, w select count(*) order by v, w desc", "r", 5, 1, 5 },
        { "group by v select avg(n) as m order by v, m desc limit 3 offset 2", "r", 5, 1, 5 },
        { "group by v limit 4", "r", 5, 1, 5 },
        { "group by v offset 7 limit 2", "r", 5, 1, 5 },
        { "group by v limit 0", "r", 5, 1, 5 },
        { "group by v offset 100", "r", 5, 1, 5 },
        { "v >= 1 group by v select max(n)", "r", 5, 1, 5 },
        { "v > 2 and v < 1 group by v select max(n)", "r", 5, 0, 5 },
        { "n > 5 group by v select count(*)", "r", 5, 1, 5 },
        { "w > 0 group by v select count(*)", "r", 5, 1, 5 },
        { "group by v select count(*), sum(n)", "one", 5, 1, 5 },
        { "group by v select count(*), sum(n)", "none", 5, 1, 5 },
        { "group by w select sum(n)", "r", 5, 1, 5 },
        /* not in the index's order */
        { "group by v select count(*) as c order by c", "r", 3, -1, 3 },
        { "group by v, w select count(*) order by w", "r", 3, -1, 3 },
        { "group by n, v select count(*)", "r", 3, -1, 3 },
        { "w = 1 group by v select count(*)", "r", 3, 1, 3 },
        { "w in [0, 2] group by v select count(*)", "r", 3, 2, 3 },
        /* distinct values a run at a time (milestone 52) */
        { "select count(distinct v)", "r", 7, 1, 7 },
        { "select count(distinct v) as n order by n limit 1", "r", 7, 1, 7 },
        { "v > 0 select count(distinct v)", "r", 7, 1, 7 },
        { "v >= -5 and v <= 1 select count(distinct v)", "r", 7, 1, 7 },
        { "v > 5 and v < 2 select count(distinct v)", "r", 7, 0, 7 },
        { "v >= \"a\" select count(distinct v)", "r", 7, 1, 7 },
        { "select count(distinct v)", "one", 7, 1, 7 },
        { "select count(distinct v)", "none", 7, 1, 7 },
        { "select count(distinct w)", "r", 7, 1, 7 },
        { "w = 1 select count(distinct v)", "r", 3, 1, 3 },
        { "select count(distinct v), count(*)", "r", 3, -1, 3 },
        { "select count(distinct n)", "r", 3, -1, 3 },
        { "group by w select count(distinct v)", "r", 5, 1, 5 },
        { "group by v select count(distinct w) as d having d > 1", "r", 5, 1, 5 },
        /* the collection's count, without a clock */
        { "select count(*)", "r", 6, -1, 3 },
        { "select count(*), count(*) as n order by n", "r", 6, -1, 3 },
        { "select count(*) limit 0", "r", 6, -1, 3 },
        { "select count(*) offset 1", "r", 6, -1, 3 },
        { "select count(*)", "one", 6, -1, 3 },
        { "select count(*), count(v)", "r", 3, -1, 3 },
        { "n >= 0 select count(*)", "r", 3, -1, 3 },
        { "group by v select count(*)", "r", 5, 1, 5 },
    };
    int clock, k, ends = 0, nrows = 0;
    for (clock = 0; clock < 2; clock++) {
        hxq_db *db0 = open_ram_clock(clock), *db1 = open_ram_clock(clock);
        hxq_docs *d0 = docs_of(db0), *d1 = docs_of(db1);
        agg_docs(d0, clock);
        HXREQUIRE_EQ_INT(hxq_index_create(d1, "r", "v"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_index_create(d1, "r", "w"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_index_create(d1, "one", "v"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_index_create(d1, "none", "v"), HXQ_OK);
        agg_docs(d1, clock);
        for (k = 0; k < (int)(sizeof cases / sizeof cases[0]); k++) {
            char plain[8192];
            int mode, nr, want = clock ? cases[k].mode_clock : cases[k].mode;
            snprintf(plain, sizeof plain, "%s", rows(d0, cases[k].coll, cases[k].q, &mode, &nr));
            HXCHECK(mode == 3 || mode == 6); /* no index */
            HXCHECK_EQ_INT(nr, -1);
            if (strcmp(rows(d1, cases[k].coll, cases[k].q, &mode, &nr), plain) != 0 ||
                mode != want || (want != 6 && want != 3 && nr != cases[k].ranges) ||
                (want == 6 && nr != -1)) {
                hxtests_note("%s (clock %d): mode %d ranges %d, %s against %s", cases[k].q,
                             clock, mode, nr, rows(d1, cases[k].coll, cases[k].q, &mode, &nr),
                             plain);
                HXCHECK(0);
            }
            ends += mode == 4;
            nrows += plain[0] != '<';
        }
        /* the rows themselves, where an end or the expired ones matter */
        {
            int mode, nr;
            HXCHECK_EQ_STR(rows(d1, "r", "select min(v)", &mode, &nr), "{\"min(v)\":false};");
            HXCHECK_EQ_STR(rows(d1, "r", "select max(v)", &mode, &nr),
                           "{\"max(v)\":{\"a\":1}};");
            HXCHECK_EQ_STR(rows(d1, "r", "v < 3.5 and v > -5 select min(v)", &mode, &nr),
                           "{\"min(v)\":0};");
            HXCHECK_EQ_STR(rows(d1, "r", "v < \"abcdefghijklmnopq2\" select max(v)", &mode, &nr),
                           "{\"max(v)\":\"abcdefghijklmnopq1\"};");
            HXCHECK_EQ_STR(rows(d1, "r", "v > 5 and v < 2 select min(v)", &mode, &nr),
                           "{\"min(v)\":null};");
            HXCHECK_EQ_STR(rows(d1, "none", "select min(v)", &mode, &nr), "{\"min(v)\":null};");
            HXCHECK_EQ_STR(rows(d1, "r", "select count(distinct v)", &mode, &nr),
                           "{\"count(distinct v)\":15};"); /* 1 and 1.0 one, NaN one */
            HXCHECK_EQ_STR(rows(d1, "one", "select count(distinct v)", &mode, &nr),
                           "{\"count(distinct v)\":1};");
            HXCHECK_EQ_STR(rows(d1, "r", "select count(*)", &mode, &nr),
                           clock ? "{\"count(*)\":21};" : "{\"count(*)\":21};");
            HXCHECK_EQ_STR(rows(d1, "one", "group by v select count(*), sum(n)", &mode, &nr),
                           "{\"v\":7,\"sum(n)\":36,\"count(*)\":9};");
            HXCHECK_EQ_STR(rows(d1, "none", "group by v select count(*), sum(n)", &mode, &nr),
                           "{\"sum(n)\":36,\"count(*)\":9};");
            HXCHECK_EQ_STR(rows(d1, "r", "group by v limit 4", &mode, &nr),
                           "{};{\"v\":false};{\"v\":true};{\"v\":-5};");
            HXCHECK_EQ_STR(rows(d1, "r", "v >= 1 group by v select max(n) order by v desc "
                                         "limit 3", &mode, &nr),
                           "{\"v\":null,\"max(n)\":1};{\"v\":9007199254740993,\"max(n)\":7};"
                           "{\"v\":9007199254740992,\"max(n)\":8};");
        }
        HXCHECK_EQ_INT(hxq_docs_close(d0), HXQ_OK);
        HXCHECK_EQ_INT(hxq_docs_close(d1), HXQ_OK);
        hxq_close(db0);
        hxq_close(db1);
    }
    hxtests_note("%d queries with rows, %d from an end", nrows, ends);
}

/* Expressions in rows (milestone 58): a group or an aggregate of an
 * expression never takes an aggregate's index plan (an end, rows in the
 * index's order, a run at a time); an item over the rows, of aggregates of
 * plain paths, changes no plan. Each a full read's rows. */
HXTEST(row_expression_plans)
{
    static const struct
    {
        const char *q;
        int mode;
    } cases[] = {
        { "group by a select count(*) as n", 5 },
        { "group by a + 0 as g select count(*) as n", 3 },
        { "group by a as g select count(*) as n", 3 },          /* (a path, named: one) */
        { "group by a select count(*) as n, n * 2 as m", 5 },
        { "group by a select max(c) - min(c) as span limit 2", 5 },
        { "select max(a) * 2 as m", 4 },
        { "select max(a) as top, top - 1 as below", 4 },
        { "select max(a + 0) as m", 3 },
        { "select min(-a) as m", 3 },
        { "select count(*) * 2 as d", 6 },
        { "select count(distinct a % 3) as k", 3 },
        { "select count(distinct a) as k, k + 1 as k1", 7 },
        { "a < 3 group by b select sum(c * 2) as s order by s desc", 3 },
        { "group by b select avg(c) as m having m > 9 order by m * -1", 3 },
    };
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    static char plain[8192];
    size_t k;
    int i;
    for (i = 0; i < 20; i++) {
        char id[16], json[64];
        snprintf(id, sizeof id, "%02d", i);
        snprintf(json, sizeof json, "{\"a\":%d,\"b\":\"%c\",\"c\":%d}", i % 7, 'p' + i % 3, i);
        putj(d, "t", id, json);
        putj(d, "u", id, json);
    }
    HXREQUIRE_EQ_INT(hxq_index_create(d, "t", "a"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "t", "b"), HXQ_OK);
    for (k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        int mode = -1, nr;
        snprintf(plain, sizeof plain, "%s", rows(d, "u", cases[k].q, &mode, &nr));
        HXCHECK_EQ_STR(rows(d, "t", cases[k].q, &mode, &nr), plain);
        if (mode != cases[k].mode) {
            hxtests_note("%s: mode %d", cases[k].q, mode);
            HXCHECK(0);
        }
        HXCHECK(plain[0] != '<' && plain[0] != 0);
    }
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* Rows in the index's order hold one run's groups at a time, and a limit
 * stops the reading: the memory and the reads of a query by both plans. */
HXTEST(rows_in_the_index_order_hold_one_run)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, -1);
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d;
    static const char *const text[4] = {
        "group by v select count(*), sum(n), max(n)",                 /* rows: one run */
        "group by v select count(*), sum(n), max(n) as m order by m", /* every group */
        "group by v select count(*) limit 2",                       /* two runs read */
        "group by v select count(*) as k order by k limit 2",       /* every document */
    };
    size_t peak[4];
    long calls[4];
    int i, k;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.alloc = &a;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    d = docs_of(db);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "r", "v"), HXQ_OK);
    for (i = 0; i < 3000; i++) {
        char id[16], json[64];
        snprintf(id, sizeof id, "d%04d", i);
        snprintf(json, sizeof json, "{\"v\":%d,\"n\":%d}", (i * 7919) % 3000, i);
        putj(d, "r", id, json);
    }
    HXCHECK_EQ_STR(ql(d, "r", "v = 5", NULL), "d2395"); /* (the index built) */
    for (k = 0; k < 4; k++) {
        hxq_query *q = NULL;
        hxq_cursor *cur = NULL;
        size_t base;
        int mode, n = 0;
        HXREQUIRE_EQ_INT(hxq_query_parse(d, text[k], strlen(text[k]), &q, NULL, NULL), HXQ_OK);
        base = c.peak = c.bytes;
        calls[k] = c.calls;
        HXREQUIRE_EQ_INT(hxq_query_open(d, "r", q, &cur), HXQ_OK);
        hxq__cursor_plan(cur, &mode, NULL);
        HXCHECK_EQ_INT(mode, k % 2 ? 3 : 5);
        while (hxq_cursor_next(cur, NULL, NULL, NULL, NULL) == HXQ_OK)
            n++;
        HXCHECK_EQ_INT(n, k < 2 ? 3000 : 2);
        peak[k] = c.peak - base;
        calls[k] = c.calls - calls[k];
        hxq_cursor_close(cur);
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    }
    hxtests_note("peak bytes: %zu in the index's order, %zu every group; allocations with a "
                 "limit: %ld in the index's order, %ld every document",
                 peak[0], peak[1], calls[2], calls[3]);
    { /* count(distinct v) a run at a time, against every value in one set */
        static const char *const dtext[2] = { "select count(distinct v)",
                                              "n >= 0 select count(distinct v)" };
        size_t dpeak[2];
        for (k = 0; k < 2; k++) {
            hxq_query *q = NULL;
            hxq_cursor *cur = NULL;
            const void *id, *doc;
            uint32_t idlen;
            size_t base, len;
            int mode;
            HXREQUIRE_EQ_INT(hxq_query_parse(d, dtext[k], strlen(dtext[k]), &q, NULL, NULL),
                             HXQ_OK);
            base = c.peak = c.bytes;
            HXREQUIRE_EQ_INT(hxq_query_open(d, "r", q, &cur), HXQ_OK);
            hxq__cursor_plan(cur, &mode, NULL);
            HXCHECK_EQ_INT(mode, k ? 3 : 7);
            HXREQUIRE_EQ_INT(hxq_cursor_next(cur, &id, &idlen, &doc, &len), HXQ_OK);
            HXCHECK(len == 22 && memcmp((const uint8_t *)doc + 19, "\x19\x0b\xb8", 3) == 0); /* 3000 */
            dpeak[k] = c.peak - base;
            hxq_cursor_close(cur);
            HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
        }
        hxtests_note("count(distinct v) of 3000: peak bytes %zu a run at a time, %zu in one set",
                     dpeak[0], dpeak[1]);
        HXCHECK(dpeak[0] * 20 < dpeak[1]);
    }
    HXCHECK(peak[0] * 20 < peak[1]);
    HXCHECK(calls[2] * 100 < calls[3]);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
    HXCHECK_EQ_INT(c.live, 0);
}

/* On an index of two paths, after an = on the first: an order by the
 * second with a limit reads one run, and count(distinct) holds one run's
 * values, not the whole combination's. */
HXTEST(compound_plans_hold_one_run)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, -1);
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d;
    static const char *const text[4] = {
        "a = 1 order by b limit 1",                        /* one run */
        "a = 1 order by n limit 1",                        /* every one of a = 1 */
        "a = 1 select count(distinct b)",                  /* a run's values at a time */
        "a = 1 and n >= 0 select count(distinct b)",       /* every value in one set */
    };
    static const int modes[4] = { 2, 1, 7, 3 };
    size_t peak[4];
    long calls[4];
    int i, k;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM | HXQ_OPEN_COMPOUND_INDEXES;
    o.alloc = &a;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    d = docs_of(db);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "r", "a, b"), HXQ_OK);
    for (i = 0; i < 3000; i++) {
        char id[16], json[64];
        snprintf(id, sizeof id, "d%04d", i);
        snprintf(json, sizeof json, "{\"a\":%d,\"b\":%d,\"n\":%d}", i % 3, (i * 7919) % 3000, i);
        putj(d, "r", id, json);
    }
    HXCHECK_EQ_STR(ql(d, "r", "a = 1 and b = 5", NULL), "d2395"); /* (the index built) */
    for (k = 0; k < 4; k++) {
        hxq_query *q = NULL;
        hxq_cursor *cur = NULL;
        size_t base;
        int mode, n = 0;
        HXREQUIRE_EQ_INT(hxq_query_parse(d, text[k], strlen(text[k]), &q, NULL, NULL), HXQ_OK);
        base = c.peak = c.bytes;
        calls[k] = c.calls;
        HXREQUIRE_EQ_INT(hxq_query_open(d, "r", q, &cur), HXQ_OK);
        hxq__cursor_plan(cur, &mode, NULL);
        HXCHECK_EQ_INT(mode, modes[k]);
        while (hxq_cursor_next(cur, NULL, NULL, NULL, NULL) == HXQ_OK)
            n++;
        HXCHECK_EQ_INT(n, 1);
        peak[k] = c.peak - base;
        calls[k] = c.calls - calls[k];
        hxq_cursor_close(cur);
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    }
    hxtests_note("allocations: %ld for one run in order, %ld for a sorted read; peak bytes of "
                 "count(distinct b): %zu a run at a time, %zu in one set",
                 calls[0], calls[1], peak[2], peak[3]);
    HXCHECK(calls[0] * 20 < calls[1]);
    HXCHECK(peak[2] * 10 < peak[3]);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
    HXCHECK_EQ_INT(c.live, 0);
}

/* The ";"-ended lines of s, sorted, in place. */
static void sort_lines(char *s)
{
    static char *l[512];
    static char buf[8192];
    size_t n = 0, i, at = 0;
    char *p = s;
    while (*p && n < 512) {
        char *e = strchr(p, ';');
        if (!e)
            break;
        *e = 0;
        l[n++] = p;
        p = e + 1;
    }
    qsort(l, n, sizeof *l, str_cmp);
    for (i = 0; i < n; i++)
        at += (size_t)snprintf(buf + at, sizeof buf - at, "%s;", l[i]);
    memcpy(s, buf, at + 1);
}

/* A projection is planned as its query without the items; having keeps
 * rows in an index's order, and a limit there still stops early. */
HXTEST(projections_and_having_on_indexes)
{
    static const char *const plain[] = {
        "v = 1", "v in [1, true, \"b\"]", "v > 0 and v < 4", "order by v desc limit 3",
        "w = 2 order by n", "n > 3", "", "v >= \"a\" order by v limit 2 offset 1",
    };
    static const char *const having[] = {
        "group by v select count(*) as c, sum(n) as s having c > 1 or s > 15",
        "group by v select count(*) as c having c > 1 limit 2",
        "group by v select v as value, max(n) as m having value != 1 and m < 18 order by "
        "value desc limit 3 offset 1",
        "group by w select sum(n) as s having s > 60",
        "v > 0 group by v having exists(v) limit 3",
    };
    hxq_db *db0 = open_ram_clock(0), *db1 = open_ram_clock(0);
    hxq_docs *d0 = docs_of(db0), *d1 = docs_of(db1);
    int k, mode, nr, mode2, nr2;
    agg_docs(d0, 0);
    HXREQUIRE_EQ_INT(hxq_index_create(d1, "r", "v"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d1, "r", "w"), HXQ_OK);
    agg_docs(d1, 0);
    for (k = 0; k < (int)(sizeof plain / sizeof plain[0]); k++) {
        char text[256], want[8192], plan1[128], plan2[128];
        snprintf(text, sizeof text, "%s select v, n as m", plain[k]);
        char got[8192];
        snprintf(want, sizeof want, "%s", rows(d0, "r", text, &mode, &nr));
        snprintf(got, sizeof got, "%s", rows(d1, "r", text, &mode2, &nr2));
        if (!strstr(text, "order")) { /* in no order: another one */
            sort_lines(want);
            sort_lines(got);
        }
        HXCHECK_EQ_STR(got, want);
        ql(d1, "r", plain[k], plan1);
        ql(d1, "r", text, plan2);
        HXCHECK_EQ_STR(plan2, plan1);
        HXCHECK(strncmp(plan1, "index", 5) == 0 || k >= 5);
    }
    for (k = 0; k < (int)(sizeof having / sizeof having[0]); k++) {
        char want[8192];
        snprintf(want, sizeof want, "%s", rows(d0, "r", having[k], &mode, &nr));
        HXCHECK_EQ_INT(mode, 3);
        HXCHECK_EQ_STR(rows(d1, "r", having[k], &mode2, &nr2), want);
        HXCHECK_EQ_INT(mode2, 5); /* rows in the index's order */
        HXCHECK(want[0] != 0);
    }
    HXCHECK_EQ_STR(rows(d1, "r", "group by v select count(*) as c having c > 1 limit 2", &mode,
                        &nr),
                   "{\"c\":2,\"v\":true};{\"c\":2,\"v\":-5};");
    HXCHECK_EQ_INT(hxq_docs_close(d0), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d1), HXQ_OK);
    hxq_close(db0);
    hxq_close(db1);
}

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

/* ---- compound indexes (milestone 53) ---------------------------------------------- */

static hxq_db *open_ram9(void)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM | HXQ_OPEN_COMPOUND_INDEXES;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    return db;
}

HXTEST(compound_declarations)
{
    hxq_db *db = open_ram9(), *old = open_ram();
    hxq_docs *d = docs_of(db), *od = docs_of(old);
    hxq_stats st;
    uint8_t v[128];
    uint32_t vl = 0;
    static const uint8_t mkey[] = { 0, 'm', 'c' };
    /* {"indexes": ["a", {"paths": ["a", "n.x"], "unique": false}]} */
    static const uint8_t want[] = { 0xA1, 0x67, 'i', 'n', 'd', 'e', 'x', 'e', 's', 0x82,
                                    0x61, 'a', 0xA2, 0x65, 'p', 'a', 't', 'h', 's', 0x82,
                                    0x61, 'a', 0x63, 'n', '.', 'x', 0x66, 'u', 'n', 'i',
                                    'q', 'u', 'e', 0xF4 };

    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    HXCHECK_EQ_UINT(st.format_major, 10);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a,n.x"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(db, mkey, 3, v, sizeof v, &vl), HXQ_OK);
    HXCHECK(vl == sizeof want && memcmp(v, want, vl) == 0);
    HXCHECK_EQ_STR(indexes(d, "c"), "a|a, n.x|"); /* the list joined by ", " */
    HXCHECK_EQ_INT(hxq_index_create(d, "c", " \"a\" ,\tn.\"x\" "), HXQ_OK); /* the same */
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "n.x, a"), HXQ_OK); /* another order: another */
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "\"a,b\", \"c d\", e[3], f.g"), HXQ_OK);
    HXCHECK_EQ_STR(indexes(d, "c"), "a|a, n.x|n.x, a|\"a,b\", \"c d\", e[3], f.g|");
    /* errors */
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a, b, c, d, e"), HXQ_E_TOO_LARGE);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a,,b"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a,"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", ",a"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a b"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a, \"a\""), HXQ_E_INVALID); /* a path twice */
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a, \"b"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", " "), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "a,b,"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "n.x"), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "a, n.x, b"), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "a,\"n\".x"), HXQ_OK);
    HXCHECK_EQ_STR(indexes(d, "c"), "a|n.x, a|\"a,b\", \"c d\", e[3], f.g|");
    /* below 9.0 several paths are refused, one is fine */
    HXCHECK_EQ_INT(hxq_index_create(od, "c", "a, b"), HXQ_E_FORMAT);
    HXCHECK_EQ_INT(hxq_coll_info(od, "c", NULL), HXQ_NOT_FOUND); /* not made */
    HXCHECK_EQ_INT(hxq_index_create(od, "c", " a "), HXQ_OK);
    HXCHECK_EQ_STR(indexes(od, "c"), "a|");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(od), HXQ_OK);
    hxq_close(db);
    hxq_close(old);
}

/* A declaration that is a map must be exactly {"paths": [1 to 4 paths, no
 * path twice], "unique": bool} ("unique" may be left out). */
HXTEST(bad_compound_declarations_are_corrupt)
{
#define PFX 0xA1, 0x67, 'i', 'n', 'd', 'e', 'x', 'e', 's', 0x81
#define PATHS 0x65, 'p', 'a', 't', 'h', 's'
#define UNIQ 0x66, 'u', 'n', 'i', 'q', 'u', 'e'
    static const struct
    {
        const char *what;
        uint8_t v[48];
        uint32_t n;
        int ok;
    } cases[] = {
        { "paths and unique", { PFX, 0xA2, PATHS, 0x82, 0x61, 'a', 0x61, 'b', UNIQ, 0xF4 }, 30, 1 },
        { "paths alone", { PFX, 0xA1, PATHS, 0x81, 0x61, 'a' }, 20, 1 },
        { "unique true", { PFX, 0xA2, PATHS, 0x81, 0x61, 'a', UNIQ, 0xF5 }, 28, 1 },
        { "no paths", { PFX, 0xA1, UNIQ, 0xF4 }, 19, 0 },
        { "empty map", { PFX, 0xA0 }, 11, 0 },
        { "paths empty", { PFX, 0xA1, PATHS, 0x80 }, 18, 0 },
        { "five paths", { PFX, 0xA1, PATHS, 0x85, 0x61, 'a', 0x61, 'b', 0x61, 'c', 0x61, 'd',
                          0x61, 'e' }, 28, 0 },
        { "a path twice", { PFX, 0xA1, PATHS, 0x82, 0x61, 'a', 0x63, '"', 'a', '"' }, 24, 0 },
        { "a bad path", { PFX, 0xA1, PATHS, 0x81, 0x62, 'a', '.' }, 21, 0 },
        { "a path not text", { PFX, 0xA1, PATHS, 0x81, 0x01 }, 19, 0 },
        { "paths not an array", { PFX, 0xA1, PATHS, 0x61, 'a' }, 19, 0 },
        { "unique not a bool", { PFX, 0xA2, PATHS, 0x81, 0x61, 'a', UNIQ, 0x01 }, 28, 0 },
        { "another key", { PFX, 0xA2, PATHS, 0x81, 0x61, 'a', 0x61, 'z', 0xF4 }, 23, 0 },
        { "keys out of order", { PFX, 0xA2, UNIQ, 0xF4, PATHS, 0x81, 0x61, 'a' }, 28, 0 },
        { "three entries", { PFX, 0xA3, PATHS, 0x81, 0x61, 'a', UNIQ, 0xF4, 0x61, 'z', 0xF4 }, 31, 0 },
        { "cut short", { PFX, 0xA2, PATHS, 0x82, 0x61, 'a', 0x61, 'b', UNIQ }, 29, 0 },
        { "a list in a text", { PFX, 0x64, 'a', ',', ' ', 'b' }, 16, 0 },
        /* multikey (milestone 56): one [*] path, never unique */
        { "two [*] paths", { PFX, 0xA1, PATHS, 0x82, 0x64, 't', '[', '*', ']', 0x64, 'u', '[',
                             '*', ']' }, 28, 0 },
        { "[*] and unique", { PFX, 0xA2, PATHS, 0x81, 0x64, 't', '[', '*', ']', UNIQ, 0xF5 },
          31, 0 },
    };
#undef PFX
#undef PATHS
#undef UNIQ
    static const uint8_t mkey[] = { 0, 'm', 'p' };
    size_t k;
    for (k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        hxq_db *db = open_ram9();
        hxq_docs *d = NULL;
        hxq_status s;
        HXREQUIRE_EQ_INT(hxq__put_raw(db, mkey, 3, cases[k].v, cases[k].n), HXQ_OK);
        s = hxq_docs_open(db, &d);
        if (s != (cases[k].ok ? HXQ_OK : HXQ_E_CORRUPT)) {
            hxtests_note("%s: %s", cases[k].what, hxq_status_str(s));
            HXCHECK(0);
        }
        if (d) {
            const hxq__collection *c = NULL;
            HXREQUIRE_EQ_INT(hxq__docs_coll(d, "p", &c), HXQ_OK);
            HXCHECK_EQ_INT(c->ix[0].unique, k == 2);
            HXCHECK_EQ_STR(indexes(d, "p"), k == 0 ? "a, b|" : "a|");
            HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
        }
        hxq_close(db);
    }
}

/* A declaration's "unique" (read in 9.0; milestone 54 gives it its
 * meaning) is written back when the metadata is rewritten. */
HXTEST(unique_is_kept_through_rewrites)
{
    static const uint8_t mkey[] = { 0, 'm', 'p' };
    /* {"indexes": [{"paths": ["a"], "unique": true}]} */
    static const uint8_t meta[] = { 0xA1, 0x67, 'i', 'n', 'd', 'e', 'x', 'e', 's', 0x81,
                                    0xA2, 0x65, 'p', 'a', 't', 'h', 's', 0x81, 0x61, 'a',
                                    0x66, 'u', 'n', 'i', 'q', 'u', 'e', 0xF5 };
    hxq_db *db = open_ram9();
    hxq_docs *d;
    const hxq__collection *c = NULL;
    uint8_t v[64];
    uint32_t vl = 0;
    HXREQUIRE_EQ_INT(hxq__put_raw(db, mkey, 3, meta, sizeof meta), HXQ_OK);
    d = docs_of(db);
    HXCHECK_EQ_INT(hxq_index_create(d, "p", "b"), HXQ_OK); /* rewrites the metadata */
    HXCHECK_EQ_INT(hxq_get(db, mkey, 3, v, sizeof v, &vl), HXQ_OK);
    HXCHECK(vl == sizeof meta + 2 && memcmp(v + 10, meta + 10, sizeof meta - 10) == 0);
    HXCHECK_EQ_INT(hxq_index_drop(d, "p", "b"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(db, mkey, 3, v, sizeof v, &vl), HXQ_OK);
    HXCHECK(vl == sizeof meta && memcmp(v, meta, vl) == 0);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    d = docs_of(db);
    HXREQUIRE_EQ_INT(hxq__docs_coll(d, "p", &c), HXQ_OK);
    HXCHECK(c->nix == 1 && c->ix[0].unique && c->ix[0].np == 1);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

HXTEST(compound_kept_and_converted)
{
    const char *path = test_path("compound.hxq");
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d;
    hxq_stats st;
    char plan[128];

    /* an 8.0 file: no compound index until a compaction with the flag */
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    o.clock = agg_clock;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    d = docs_of(db);
    putj(d, "p", "1", "{\"a\":2,\"b\":1}");
    putj(d, "p", "2", "{\"a\":1,\"b\":3}");
    putj(d, "p", "3", "{\"a\":1,\"b\":2}");
    HXCHECK_EQ_INT(hxq_index_create(d, "p", "a, b"), HXQ_E_FORMAT);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    o.flags = HXQ_OPEN_COMPOUND_INDEXES;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    d = docs_of(db);
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    HXCHECK_EQ_UINT(st.format_major, 8); /* (the flag converts at a compaction) */
    HXCHECK_EQ_INT(hxq_index_create(d, "p", "a, b"), HXQ_E_FORMAT);
    HXCHECK_EQ_INT(hxq_docs_compact(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    HXCHECK_EQ_UINT(st.format_major, 10);
    HXCHECK_EQ_INT(hxq_index_create(d, "p", "a, b"), HXQ_OK);
    HXCHECK_EQ_STR(ql(d, "p", "a = 1 order by b", plan), "3,2");
    HXCHECK_EQ_STR(plan, "index a, b mode 2 ranges 1");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);

    /* reopened without the flag: still 10.0, declared, and compacted it stays */
    o.flags = 0;
    o.clock = NULL;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    d = docs_of(db);
    HXCHECK_EQ_STR(indexes(d, "p"), "a, b|");
    HXCHECK_EQ_INT(hxq_index_create(d, "p", "b, a"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_compact(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    HXCHECK_EQ_UINT(st.format_major, 10);
    HXCHECK_EQ_STR(ql(d, "p", "b > 1 and a = 1 order by b desc", plan), "2,3");
    HXCHECK_EQ_STR(plan, "index a, b mode 2 ranges 1");
    HXCHECK_EQ_STR(ql(d, "p", "b = 1", plan), "1");
    HXCHECK_EQ_STR(plan, "index b, a mode 0 ranges 1");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

/* Documents for the compound plans: a has values whose keys collide (1
 * and 1.0 are one value; long texts sharing a prefix), b too (integers
 * past 2^53), some missing either; c and d small numbers. */
static void compound_docs(hxq_docs *d, const char *coll)
{
    static const char *const av[] = { "0", "1", "1.0", "2", "\"abcdefghijklmnopq1\"",
                                      "\"abcdefghijklmnopq2\"", "null" };
    static const char *const bv[] = { "0", "1", "2", "9007199254740993", "9007199254740992",
                                      "3.5", "\"x\"", "true" };
    int i;
    for (i = 0; i < 120; i++) {
        char id[16], json[200];
        size_t at = 0;
        snprintf(id, sizeof id, "%03d", i);
        at += (size_t)snprintf(json + at, sizeof json - at, "{\"c\":%d,\"d\":%d", i % 5, i % 3);
        if (i % 13 != 0)
            at += (size_t)snprintf(json + at, sizeof json - at, ",\"a\":%s", av[i % 7]);
        if (i % 11 != 0)
            at += (size_t)snprintf(json + at, sizeof json - at, ",\"b\":%s", bv[(i / 7) % 8]);
        snprintf(json + at, sizeof json - at, "}");
        putj(d, coll, id, json);
    }
}

HXTEST(compound_plans)
{
    /* {query, the plan with indexes "a, b", "b" and "a, b, c" (in that
     * order), or NULL: a scan} */
    static const struct
    {
        const char *q, *plan;
    } cases[] = {
        { "a = 1", "index a, b mode 0 ranges 1" }, /* (a tie: the first declared) */
        { "a = 1 and b = 2", "index a, b mode 0 ranges 1" },
        { "b = 2 and a = 1", "index a, b mode 0 ranges 1" },
        { "a = 1 and b = 2 and c = 1", "index a, b, c mode 0 ranges 1" },
        { "a in [1, 2] and b in [0, 1, 2]", "index a, b mode 0 ranges 6" },
        { "a in [1, 1.0, 2] and b in [0, 0]", "index a, b mode 0 ranges 2" },
        { "a = 1 and b in [] and c = 0", "index a, b, c mode 0 ranges 0" },
        /* past 256 combinations: only the first path's list */
        { "a in [0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20] and "
          "b in [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13] and c = 1",
          "index a, b mode 0 ranges 20" },
        { "a in [0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18] and "
          "b in [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13] and c = 1",
          "index a, b, c mode 0 ranges 252" },
        { "a = 1 and b > 1", "index a, b mode 0 ranges 1" },
        { "a = 1 and b > 1 and b <= 9007199254740992", "index a, b mode 0 ranges 1" },
        { "a = 1 and b > 1 and b < \"x\"", "index a, b mode 0 ranges 0" },
        { "a = 1 and c = 2", "index a, b mode 0 ranges 1" },
        { "a = \"abcdefghijklmnopq1\" and b = 9007199254740993", "index a, b mode 0 ranges 1" },
        { "a = null and b >= 0", "index a, b mode 0 ranges 1" },
        { "b = 1", "index b mode 0 ranges 1" },
        { "b = 1 and a > 0", "index b mode 0 ranges 1" },
        { "a > 0 and b = 1", "index b mode 0 ranges 1" },
        { "a > 0", "index a, b mode 0 ranges 1" },
        { "c = 1", NULL },
        /* orders */
        { "a = 1 order by b", "index a, b mode 2 ranges 1" },
        { "a = 1 order by b desc limit 3", "index a, b mode 2 ranges 1" },
        { "a = 1 and b < 3 order by b, c limit 4 offset 2", "index a, b mode 2 ranges 1" },
        { "a = 1 and b = 2 order by c desc", "index a, b, c mode 2 ranges 1" },
        { "a = 1 and b = 2 order by b, d", "index a, b mode 2 ranges 1" },
        { "a in [1, 2] order by b", "index a, b mode 1 ranges 2" },
        { "a in [0, 2] order by a desc, b limit 5", "index a, b mode 2 ranges 2" },
        { "a in [0, 2] and b in [1, 2] order by a, c", "index a, b mode 2 ranges 4" },
        { "order by a, b", "index a, b mode 2 ranges 1" },
        { "order by b desc limit 7", "index b mode 2 ranges 1" },
        { "order by c", NULL },
        { "a = 1 order by c", "index a, b mode 1 ranges 1" },
        { "b > 0 order by a limit 3", "index a, b mode 2 ranges 1" },
        /* aggregates */
        { "a = 1 select max(b)", "index a, b mode 4 ranges 1" },
        { "a = 1 select min(b)", "index a, b mode 4 ranges 1" },
        { "a = 1 and b < 3 select max(b)", "index a, b mode 4 ranges 1" },
        { "a = 2 and b = 1 select max(c)", "index a, b, c mode 4 ranges 1" },
        { "a = 1 select count(distinct b)", "index a, b mode 7 ranges 1" },
        { "a = \"abcdefghijklmnopq2\" select count(distinct b)", "index a, b mode 7 ranges 1" },
        { "a = 1 and c = 2 select max(b)", "index a, b, c mode 3 ranges 1" }, /* (covering) */
        { "a in [1, 2] select max(b)", "index a, b mode 3 ranges 2" },
        { "a > 0 select max(b)", "index a, b mode 3 ranges 1" },
        { "select max(a)", "index a, b mode 4 ranges 1" },
        { "select min(b)", "index b mode 4 ranges 1" },
        { "select count(distinct a)", "index a, b mode 7 ranges 1" },
        { "group by a select count(*), max(b)", "index a, b mode 5 ranges 1" },
        { "group by a, b select count(*) order by a desc", "index a, b mode 5 ranges 1" },
        { "group by c select count(*)", "index a, b, c mode 3 ranges 1" }, /* (covering) */
        { "group by d select count(*)", NULL },
        { "a = 1 group by b select count(*)", "index a, b mode 3 ranges 1" },
    };
    hxq_db *db = open_ram9();
    hxq_docs *d = docs_of(db);
    static char plain[65536];
    char plan[160];
    size_t k;
    compound_docs(d, "t");
    compound_docs(d, "u"); /* no indexes */
    HXREQUIRE_EQ_INT(hxq_index_create(d, "t", "a, b"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "t", "b"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "t", "a, b, c"), HXQ_OK);
    for (k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        const char *q = cases[k].q;
        int agg = strstr(q, "select") != NULL, mode, nr;
        if (agg) { /* the rows; the plan from ql, which plans the same */
            snprintf(plain, sizeof plain, "%s", rows(d, "u", q, &mode, &nr));
            HXCHECK_EQ_STR(rows(d, "t", q, &mode, &nr), plain);
            ql(d, "t", q, plan);
        } else {
            snprintf(plain, sizeof plain, "%s", ql(d, "u", q, NULL));
            HXCHECK_EQ_STR(ql(d, "t", q, plan), plain);
        }
        if (cases[k].plan ? strcmp(plan, cases[k].plan) != 0 : strncmp(plan, "scan", 4) != 0) {
            hxtests_note("%s: %s", q, plan);
            HXCHECK(0);
        }
        if (strlen(plain) < 3 && strstr(q, "in []") == NULL && strstr(q, "< \"x\"") == NULL)
            hxtests_note("%s: few results (%s)", q, plain);
    }
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* ---- multikey indexes (milestone 56) --------------------------------------------- */

/* Rewrite the header of the file at p as major (its CRC with it). */
static void set_major(const char *p, uint8_t major)
{
    uint8_t h[32];
    uint32_t crc;
    FILE *f = fopen(p, "r+b");
    HXREQUIRE(f != NULL);
    HXREQUIRE(fread(h, 1, sizeof h, f) == sizeof h);
    h[8] = major;
    h[9] = 0;
    crc = hxq__crc32c(0, h, 28);
    h[28] = (uint8_t)crc;
    h[29] = (uint8_t)(crc >> 8);
    h[30] = (uint8_t)(crc >> 16);
    h[31] = (uint8_t)(crc >> 24);
    HXREQUIRE(fseek(f, 0, SEEK_SET) == 0);
    HXREQUIRE(fwrite(h, 1, sizeof h, f) == sizeof h);
    fclose(f);
}

static uint32_t major_of(hxq_db *db)
{
    hxq_stats st;
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    return st.format_major;
}

/* Declarations: one [*] path an index (several steps in it), never unique,
 * only from 10.0; kept as written, a single path still a text. */
HXTEST(multikey_declarations)
{
    hxq_db *db = open_ram9(), *old = open_ram();
    hxq_docs *d = docs_of(db), *od = docs_of(old);
    uint8_t v[128];
    uint32_t vl = 0;
    static const uint8_t mkey[] = { 0, 'm', 'c' };
    /* {"indexes": ["t[*]", {"paths": ["a", "m[*][*].x"], "unique": false}]} */
    static const uint8_t want[] = { 0xA1, 0x67, 'i', 'n', 'd', 'e', 'x', 'e', 's', 0x82,
                                    0x64, 't', '[', '*', ']', 0xA2, 0x65, 'p', 'a', 't',
                                    'h', 's', 0x82, 0x61, 'a', 0x69, 'm', '[', '*', ']',
                                    '[', '*', ']', '.', 'x', 0x66, 'u', 'n', 'i', 'q',
                                    'u', 'e', 0xF4 };
    const hxq__collection *c = NULL;

    HXCHECK_EQ_UINT(major_of(db), 10);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "t[*]"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a, m[*][*].x"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(db, mkey, 3, v, sizeof v, &vl), HXQ_OK);
    HXCHECK(vl == sizeof want && memcmp(v, want, vl) == 0);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "t[*], a"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "t"), HXQ_OK);    /* the array itself */
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "t[0]"), HXQ_OK); /* its first element */
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "\"[*]\""), HXQ_OK); /* a field */
    HXCHECK_EQ_INT(hxq_index_create(d, "c", " t [*] "), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "t.[*]"), HXQ_OK); /* (t[*]: there already) */
    HXCHECK_EQ_STR(indexes(d, "c"), "t[*]|a, m[*][*].x|t[*], a|t|t[0]|\"[*]\"|");
    HXREQUIRE_EQ_INT(hxq__docs_coll(d, "c", &c), HXQ_OK);
    HXCHECK(c->ix[0].multi && c->ix[1].multi && c->ix[2].multi);
    HXCHECK(!c->ix[3].multi && !c->ix[4].multi && !c->ix[5].multi);
    /* errors: two [*] paths, unique, below 10.0 */
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "t[*], u[*]"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a, t[*], b.c[*].d"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "c", "t[*]"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "c", "a, t[*]"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "d", "t[*]"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_coll_info(d, "d", NULL), HXQ_NOT_FOUND); /* not made */
    HXCHECK_EQ_INT(hxq_index_create(od, "c", "t[*]"), HXQ_E_FORMAT);
    HXCHECK_EQ_INT(hxq_index_create(od, "c", "t[*], u[*]"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_coll_info(od, "c", NULL), HXQ_NOT_FOUND);
    /* dropped by its text, any spelling */
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "a,m[*][*].\"x\""), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "t[*]"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "t[*]"), HXQ_NOT_FOUND);
    HXCHECK_EQ_STR(indexes(d, "c"), "t[*], a|t|t[0]|\"[*]\"|");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    d = docs_of(db); /* read back */
    HXCHECK_EQ_STR(indexes(d, "c"), "t[*], a|t|t[0]|\"[*]\"|");
    HXREQUIRE_EQ_INT(hxq__docs_coll(d, "c", &c), HXQ_OK);
    HXCHECK(c->ix[0].multi && !c->ix[1].multi);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(od), HXQ_OK);
    hxq_close(db);
    hxq_close(old);
}

/* A file at 9.0 (made 10.0, its header set back): no [*] index; it stays
 * 9.0 through compactions without the flag, and becomes 10.0 with it. */
HXTEST(multikey_needs_10)
{
    const char *p = test_path("mk9.db");
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE | HXQ_OPEN_COMPOUND_INDEXES;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    d = docs_of(db);
    putj(d, "c", "1", "{\"a\":1,\"t\":[1,2]}");
    putj(d, "c", "2", "{\"a\":2,\"t\":[2,3]}");
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a, t"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    set_major(p, 9);

    o.flags = 0;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    d = docs_of(db);
    HXCHECK_EQ_UINT(major_of(db), 9);
    HXCHECK_EQ_STR(indexes(d, "c"), "a, t|");
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "t[*]"), HXQ_E_FORMAT);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a, t[0]"), HXQ_OK); /* 9.0 still has these */
    HXCHECK_EQ_INT(hxq_docs_compact(d), HXQ_OK);
    HXCHECK_EQ_UINT(major_of(db), 9);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "t[*]"), HXQ_E_FORMAT);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);

    o.flags = HXQ_OPEN_COMPOUND_INDEXES;
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    d = docs_of(db);
    HXCHECK_EQ_UINT(major_of(db), 9); /* (the flag converts at a compaction) */
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "t[*]"), HXQ_E_FORMAT);
    HXCHECK_EQ_INT(hxq_docs_compact(d), HXQ_OK);
    HXCHECK_EQ_UINT(major_of(db), 10);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "t[*]"), HXQ_OK);
    HXCHECK_EQ_STR(ql(d, "c", "t[*] = 2", NULL), "1,2");
    HXCHECK_EQ_STR(ql(d, "c", "t[*] = 3", NULL), "2");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);

    o.flags = 0; /* 10.0 stays so */
    HXREQUIRE_EQ_INT(hxq_open(p, &o, &db), HXQ_OK);
    d = docs_of(db);
    HXCHECK_EQ_INT(hxq_docs_compact(d), HXQ_OK);
    HXCHECK_EQ_UINT(major_of(db), 10);
    HXCHECK_EQ_STR(indexes(d, "c"), "a, t|a, t[0]|t[*]|");
    HXCHECK_EQ_STR(ql(d, "c", "t[*] = 1", NULL), "1");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

/* The keys of every entry of c's index i, "class:first byte" each, in
 * order, with the document's id: "k@id ...". */
static const char *entries_of(hxq_docs *d, const char *coll, uint32_t i)
{
    static char out[4096];
    static const uint8_t first[HXQ_IKEY_MAX] = { 0 };
    const hxq__collection *c = NULL;
    hxq__ixpos p;
    uint8_t k[HXQ_IKEY_MAX];
    uint64_t off;
    size_t at = 0;
    out[0] = 0;
    HXREQUIRE_EQ_INT(hxq__docs_coll(d, coll, &c), HXQ_OK);
    HXREQUIRE(c->ix[i].ix != NULL);
    p = hxq__dix_lower(c->ix[i].ix, first);
    while (hxq__dix_at(c->ix[i].ix, p, k, &off)) {
        static uint8_t key[1024], val[1024];
        uint32_t kl = 0, vl = 0, j;
        size_t w = hxq__dix_width(c->ix[i].ix);
        HXREQUIRE_EQ_INT(hxq__db_read_at(d->db, off, key, &kl, val, sizeof val, &vl), HXQ_OK);
        for (j = 0; j < w; j += HXQ_IKEY)
            at += (size_t)snprintf(out + at, sizeof out - at, "%s%u:%02x", j ? "/" : "", k[j],
                                   k[j + 1]);
        at += (size_t)snprintf(out + at, sizeof out - at, "@%.*s ", (int)(kl - 4),
                               (const char *)key + 4);
        hxq__dix_next(c->ix[i].ix, &p);
    }
    return out;
}

/* Entries: one per distinct key of the values reached (equal values, and
 * values whose keys collide, one); one with the value missing when none
 * is reached (no field, an empty array, a scalar); kept by writes. */
HXTEST(multikey_entries)
{
    hxq_db *db = open_ram9();
    hxq_docs *d = docs_of(db);
    uint64_t n = 0;
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "t[*]"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "a, t[*].v"), HXQ_OK);
    putj(d, "c", "p", "{\"a\":1,\"t\":[2,1,2.0,1]}");
    putj(d, "c", "q", "{\"a\":1,\"t\":[]}");
    putj(d, "c", "r", "{\"a\":2,\"t\":\"x\"}");
    putj(d, "c", "s", "{\"a\":2}");
    putj(d, "c", "u", "{\"a\":3,\"t\":[\"abcdefghijklmnopq1\",\"abcdefghijklmnopq2\",[1],"
                      "{\"v\":true},{\"v\":true},{\"w\":1}]}");
    HXCHECK_EQ_STR(ql(d, "c", "t[*] >= 0", NULL), "p"); /* builds them */
    /* classes: 0 missing, 1 null, 2 bool, 3 number, 4 text, 5 bytes, 6 array, 7 map */
    HXCHECK_EQ_STR(entries_of(d, "c", 0), "0:00@q 0:00@r 0:00@s 3:bf@p 3:c0@p 4:61@u 6:00@u "
                                          "7:00@u ");
    HXCHECK_EQ_STR(entries_of(d, "c", 1), "3:bf/0:00@p 3:bf/0:00@q 3:c0/0:00@r 3:c0/0:00@s "
                                          "3:c0/2:01@u ");
    HXCHECK_EQ_INT(hxq_index_state(d, "c", 0, NULL, &n), HXQ_OK);
    HXCHECK_EQ_UINT(n, 8);
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 1), HXQ_OK);
    /* the colliding texts: one entry, the filter tells them apart */
    HXCHECK_EQ_STR(ql(d, "c", "t[*] = \"abcdefghijklmnopq2\"", NULL), "u");
    HXCHECK_EQ_STR(ql(d, "c", "t[*] = \"abcdefghijklmnopq3\"", NULL), "");
    /* rewrites and deletes take every entry with them */
    putj(d, "c", "p", "{\"a\":1,\"t\":[3]}");
    HXCHECK_EQ_INT(hxq_doc_delete(d, "c", "u", 1), HXQ_OK);
    putj(d, "c", "q", "{\"a\":1,\"t\":[1,1]}");
    HXCHECK_EQ_STR(entries_of(d, "c", 0), "0:00@r 0:00@s 3:bf@q 3:c0@p ");
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 1), HXQ_OK);
    HXCHECK_EQ_STR(ql(d, "c", "t[*] = 1", NULL), "q");
    HXCHECK_EQ_STR(ql(d, "c", "t[*] in [1, 3, 2]", NULL), "p,q");
    HXCHECK_EQ_STR(ql(d, "c", "not exists(t[*])", NULL), "r,s");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* A document with many values when the index's pool is nearly full: a
 * write (or a build) makes room for every one of its entries, at each
 * fill of the pool around its first doubling. */
HXTEST(multikey_pool_grows)
{
    int n, built;
    for (built = 0; built < 2; built++)
        for (n = 40; n < 140; n++) {
            hxq_db *db = open_ram9();
            hxq_docs *d = docs_of(db);
            uint64_t entries = 0;
            int i;
            if (!built) { /* kept up to date by the writes */
                HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "t[*]"), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
            }
            for (i = 0; i < n; i++) {
                char id[16], json[32];
                snprintf(id, sizeof id, "a%03d", i);
                snprintf(json, sizeof json, "{\"t\":[%d]}", i);
                putj(d, "c", id, json);
            }
            putj(d, "c", "many", "{\"t\":[1000,1001,1002,1003,1004,1005,1006,1007,1008,1009,"
                                 "1010,1011,1012,1013,1014,1015,1016,1017,1018,1019]}");
            if (built) { /* built from them */
                HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "t[*]"), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
            }
            HXCHECK_EQ_INT(hxq_index_state(d, "c", 0, NULL, &entries), HXQ_OK);
            HXCHECK_EQ_UINT(entries, (uint64_t)n + 20);
            HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
            HXCHECK_EQ_STR(ql(d, "c", "t[*] = 1019", NULL), "many");
            HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
            hxq_close(db);
        }
}

/* Documents for the plans: arrays of numbers with repeats, of maps,
 * empty ones, scalars, none, and texts whose keys collide. */
static void multikey_docs(hxq_docs *d, const char *coll)
{
    int i;
    for (i = 0; i < 60; i++) {
        char id[16], json[160];
        snprintf(id, sizeof id, "d%02d", i);
        switch (i % 7) {
        case 0:
            snprintf(json, sizeof json, "{\"a\":%d}", i % 4);
            break;
        case 1:
            snprintf(json, sizeof json, "{\"a\":%d,\"t\":[]}", i % 4);
            break;
        case 2:
            snprintf(json, sizeof json, "{\"a\":%d,\"t\":%d}", i % 4, i % 5);
            break;
        case 3:
            snprintf(json, sizeof json,
                     "{\"a\":%d,\"t\":[1,1.0,\"abcdefghijklmnopq%d\",\"abcdefghijklmnopq%d\"]}",
                     i % 4, i % 3, (i + 1) % 3);
            break;
        case 4:
            snprintf(json, sizeof json, "{\"a\":%d,\"t\":[{\"v\":%d},{\"v\":%d},{}]}", i % 4,
                     i % 5, (i * 3) % 5);
            break;
        default:
            snprintf(json, sizeof json, "{\"a\":%d,\"t\":[%d,%d,%d]}", i % 4, i % 5,
                     (i * 3) % 5, i % 5);
            break;
        }
        putj(d, coll, id, json);
    }
}

/* Which plan, with indexes "t[*]", "a, t[*]", "a", "t[*].v, a" (in that
 * order): a multikey index for =, in and ranges on any of its paths, never
 * for an order or an aggregate's index plan; a document met again in it
 * comes once, and every result is a full read's. */
HXTEST(multikey_plans)
{
    static const struct
    {
        const char *q, *plan;
    } cases[] = {
        { "t[*] = 1", "index t[*] mode 0 ranges 1" },
        { "t[*] = 1.0", "index t[*] mode 0 ranges 1" },
        { "t[*] != 1", NULL },
        { "not t[*] = 1", NULL },
        { "t[*] in [1, 3, 4]", "index t[*] mode 0 ranges 3" },
        { "t[*] in [1, 1.0]", "index t[*] mode 0 ranges 1" },
        { "t[*] in []", "index t[*] mode 0 ranges 0" },
        { "t[*] > 1", "index t[*] mode 0 ranges 1" },
        { "t[*] >= 0 and t[*] < 3", "index t[*] mode 0 ranges 1" },
        /* two ranges there may be met by two elements: the first alone
         * narrows the keys read */
        { "t[*] > 3 and t[*] < 1", "index t[*] mode 0 ranges 1" },
        { "t[*] > 3 and t[*] < 3", "index t[*] mode 0 ranges 1" },
        { "t[*] < 3 and t[*] > 3", "index t[*] mode 0 ranges 1" },
        { "t[*] > 1 and t[*] < 2", "index t[*] mode 0 ranges 1" },
        { "t[*] < 3 and t[*] > \"a\"", "index t[*] mode 0 ranges 1" },
        { "t[*] > \"a\" and t[*] <= 1", "index t[*] mode 0 ranges 1" },
        { "a = 2 and t[*] > 3 and t[*] < 3", "index a, t[*] mode 0 ranges 1" },
        { "a in [0, 1, 2] and t[*] < 3 and t[*] > 3", "index a, t[*] mode 0 ranges 3" },
        { "t[*].v > 2 and t[*].v < 1", "index t[*].v, a mode 0 ranges 1" },
        { "t[*] > 3 and t[*] < 3 select count(*)", "index t[*] mode 3 ranges 1" },
        /* ... but not on a path with one value */
        { "a > 0 and a < 2", "index a, t[*] mode 0 ranges 1" },
        { "a > 2 and a < 1", "index a, t[*] mode 0 ranges 0" },
        /* any() (milestone 63): its conditions are of one element, so its
         * ranges narrow together, and with no other's */
        { "any(t, @ = 1)", "index t[*] mode 0 ranges 1" },
        { "any(t, @ in [1, 3, 4])", "index t[*] mode 0 ranges 3" },
        { "any(t, @ >= 3 and @ < 4)", "index t[*] mode 0 ranges 1" },
        { "any(t, @ > 2 and @ < 1)", "index t[*] mode 0 ranges 0" },
        { "any(t, @ > 2 and @ < \"a\")", "index t[*] mode 0 ranges 0" },
        { "any(t, @ > 3) and t[*] < 3", "index t[*] mode 0 ranges 1" },
        { "t[*] < 3 and any(t, @ > 3)", "index t[*] mode 0 ranges 1" },
        { "any(t, @ < 3) and any(t, @ > 3)", "index t[*] mode 0 ranges 1" },
        { "any(t, @ > 1 + 2)", "index t[*] mode 0 ranges 1" },
        { "any(t, @ = 1 / 0)", NULL },
        { "any(t, v = 3)", "index t[*].v, a mode 0 ranges 1" },
        { "any(t, @.v in [0, 3]) and a = 1", "index t[*].v, a mode 0 ranges 2" },
        { "a = 1 and any(t, @ in [1, 4])", "index a, t[*] mode 0 ranges 2" },
        { "a = 2 and any(t, @ >= 1 and @ <= 2)", "index a, t[*] mode 0 ranges 1" },
        { "any(t, @ = 1 or @ = 2)", NULL },
        { "any(t, not @ = 1)", NULL },
        { "any(t, @ != 1)", NULL },
        { "any(t, exists(v))", NULL },
        { "any(t, @ + 0 = 1)", NULL },
        { "not any(t, @ = 1)", NULL },
        { "any(t, @ = 1) or any(t, @ = 2)", NULL },
        { "any(t, any(@, @ = 1))", NULL }, /* t[*][*] */
        { "any(t[*], @ = 1)", NULL },
        { "any(t, a = 1)", NULL }, /* t[*].a, not a */
        { "any(t, @ = 1) order by a", "index t[*] mode 1 ranges 1" },
        { "any(t, @ = 1) select max(a)", "index t[*] mode 3 ranges 1" },
        /* rows per element (milestone 64): each()'s conditions find the
         * documents, and no aggregate is read from an index */
        { "select count(*) each(t)", NULL },
        { "select count(*) each(t, @ = 1)", "index t[*] mode 3 ranges 1" },
        { "group by t[*] select count(*)", NULL },
        { "select max(a) each(t)", NULL },
        { "group by a select count(*), sum(t[*])", NULL },
        { "a = 1 select sum(t[*].v) as s each(t, v >= 1 and v < 4)", "index a, t[*] mode 3 ranges 1" },
        { "select sum(t[*].v) as s each(t, v >= 1 and v < 4)", "index t[*].v, a mode 3 ranges 1" },
        { "t[*] > 2 select count(*) each(t, @ < 1)", "index t[*] mode 3 ranges 1" },
        { "any(t, exists(@)) select max(a)", NULL }, /* no end: it may not match */
        { "any(t, exists(@)) select count(distinct a)", NULL },
        { "t[*] > \"abcdefghijklmnopq0\"", "index t[*] mode 0 ranges 1" },
        { "t[*] = \"abcdefghijklmnopq2\"", "index t[*] mode 0 ranges 1" },
        { "t[*] = 2 and a = 2", "index a, t[*] mode 0 ranges 1" },
        { "a in [1, 2] and t[*] in [1, 4]", "index a, t[*] mode 0 ranges 4" },
        { "a = 3 and t[*] > 0", "index a, t[*] mode 0 ranges 1" },
        { "a = 1", "index a, t[*] mode 0 ranges 1" }, /* (a tie: the first declared) */
        { "a > 1", "index a, t[*] mode 0 ranges 1" },
        { "t[*].v = 3", "index t[*].v, a mode 0 ranges 1" },
        { "t[*].v in [0, 3] and a = 1", "index t[*].v, a mode 0 ranges 2" },
        { "exists(t[*].v)", NULL },
        { "t = 2", NULL }, /* the whole value: no index of t */
        { "t[0] = 1", NULL },
        /* orders: never from a multikey index */
        { "t[*] = 1 order by a", "index t[*] mode 1 ranges 1" },
        { "a = 1 order by a", "index a mode 2 ranges 1" },
        { "order by a desc limit 5", "index a mode 2 ranges 1" },
        { "t[*] > 2 order by a desc limit 4 offset 1", "index a mode 2 ranges 1" },
        { "a = 2 and t[*] = 4 order by t", "index a, t[*] mode 1 ranges 1" },
        /* aggregates: a multikey index only to find the documents */
        { "t[*] = 1 select count(*)", "index t[*] mode 3 ranges 1" },
        { "t[*] in [1, 4] select count(*), sum(a)", "index t[*] mode 3 ranges 2" },
        { "a > 1 select max(a)", "index a mode 4 ranges 1" },
        { "a = 1 select max(a)", "index a mode 3 ranges 1" }, /* (covering) */
        { "select count(distinct a)", "index a mode 7 ranges 1" },
        { "group by a select count(*)", "index a mode 5 ranges 1" },
        { "t[*] = 4 group by a select count(*)", "index t[*] mode 3 ranges 1" },
        { "a = 1 and t[*] = 1 select count(distinct a)", "index a, t[*] mode 3 ranges 1" },
    };
    /* with the multikey ones alone, nothing an order or an aggregate's
     * index plan could take */
    static const struct
    {
        const char *q, *plan;
    } alone[] = {
        { "order by a", NULL },
        { "select max(a)", NULL },
        { "group by a select count(*)", NULL },
        { "select count(distinct a)", NULL },
        { "a = 1 select max(a)", "index a, t[*] mode 3 ranges 1" },
        { "a = 1 order by a", "index a, t[*] mode 1 ranges 1" },
        { "a = 1 group by a select count(*)", "index a, t[*] mode 3 ranges 1" },
        { "t[*] = 1 or t[*] = 2", NULL },
    };
    hxq_db *db = open_ram9();
    hxq_docs *d = docs_of(db);
    static char plain[65536];
    char plan[160];
    size_t k;
    multikey_docs(d, "t");
    multikey_docs(d, "u"); /* no indexes */
    multikey_docs(d, "m"); /* multikey indexes alone */
    HXREQUIRE_EQ_INT(hxq_index_create(d, "t", "t[*]"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "t", "a, t[*]"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "t", "a"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "t", "t[*].v, a"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "m", "a, t[*]"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "m", "t[*]"), HXQ_OK);
    for (k = 0; k < sizeof cases / sizeof cases[0] + sizeof alone / sizeof alone[0]; k++) {
        int is_alone = k >= sizeof cases / sizeof cases[0];
        size_t a = k - sizeof cases / sizeof cases[0];
        const char *q = is_alone ? alone[a].q : cases[k].q;
        const char *want = is_alone ? alone[a].plan : cases[k].plan;
        const char *coll = is_alone ? "m" : "t";
        int agg = strstr(q, "select") != NULL, mode, nr;
        if (agg) { /* the rows; the plan from ql, which plans the same */
            snprintf(plain, sizeof plain, "%s", rows(d, "u", q, &mode, &nr));
            HXCHECK_EQ_STR(rows(d, coll, q, &mode, &nr), plain);
            ql(d, coll, q, plan);
        } else {
            snprintf(plain, sizeof plain, "%s", ql(d, "u", q, NULL));
            HXCHECK_EQ_STR(ql(d, coll, q, plan), plain);
        }
        if (want ? strcmp(plan, want) != 0 : strncmp(plan, "scan", 4) != 0) {
            hxtests_note("%s: %s", q, plan);
            HXCHECK(0);
        }
        if (strlen(plain) < 3 && strstr(q, "in []") == NULL && strstr(q, "< 1") == NULL) {
            hxtests_note("%s: few results (%s)", q, plain);
            HXCHECK(strstr(q, "< 3") == NULL && strstr(q, "> 3") == NULL);
        }
    }
    { /* an any() of no condition is one all the same: no end of an index */
        hxq_query *q = NULL;
        hxq_cursor *cur = NULL;
        const void *doc;
        size_t len;
        char *json = NULL;
        int mode;
        putj(d, "e", "x", "{\"a\":9}");
        putj(d, "e", "y", "{\"a\":4,\"t\":[0]}");
        HXREQUIRE_EQ_INT(hxq_index_create(d, "e", "a"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_where(q, hxq_q_elem(q, "t", hxq_q_all(q, NULL, 0))), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_agg(q, HXQ_AGG_MAX, "a", "m"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_open(d, "e", q, &cur), HXQ_OK);
        hxq__cursor_plan(cur, &mode, NULL);
        HXCHECK_EQ_INT(mode, 3);
        HXREQUIRE_EQ_INT(hxq_cursor_next(cur, NULL, NULL, &doc, &len), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_doc_json(d, doc, len, &json, NULL), HXQ_OK);
        HXCHECK_EQ_STR(json, "{\"m\":4}");
        hxq_doc_free(d, json);
        hxq_cursor_close(cur);
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    }
    /* documents in a range or an in list several times come once */
    HXCHECK_EQ_STR(ql(d, "t", "t[*] in [0, 1, 2, 3, 4] and a = 1", plan),
                   ql(d, "u", "exists(t[*]) and a = 1", NULL));
    HXCHECK_EQ_STR(plan, "index a, t[*] mode 0 ranges 5");
    {
        int mode, nr;
        snprintf(plain, sizeof plain, "%s",
                 rows(d, "u", "exists(t[*]) and t[*] >= 0 select count(*)", &mode, &nr));
        HXCHECK_EQ_STR(rows(d, "t", "t[*] >= 0 select count(*)", &mode, &nr), plain);
        HXCHECK_EQ_INT(mode, 3);
        hxtests_note("every document with a number in t, once: %s", plain);
    }
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

static char exp_out[16][4096];

/* ---- expressions and partial indexes (format 12.0, milestone 65) ------------------------ */

static hxq_db *open_ram12(void)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.format = 12;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    return db;
}

HXTEST(expression_declarations)
{
    hxq_db *db = open_ram12(), *old = open_ram9();
    hxq_docs *d = docs_of(db), *od = docs_of(old);
    uint8_t v[256];
    uint32_t vl = 0;
    size_t i;
    static const uint8_t mkey[] = { 0, 'm', 'c' };
    /* {"indexes": ["a", {"paths": ["lower(s)", "a"], "unique": false},
     *              {"paths": ["b"], "where": "a > 1", "unique": true}]} */
    static const char want[] =
        "\xA1\x67" "indexes\x83\x61" "a"
        "\xA2\x65" "paths\x82\x68" "lower(s)\x61" "a\x66" "unique\xF4"
        "\xA3\x65" "paths\x81\x61" "b\x65" "where\x65" "a > 1\x66" "unique\xF5";
    static const char *const bad[] = {
        "lower(s", "lower(s))", "lower()", "lower(s, a)", "nosuch(s)", "abs(3) + 4", "coalesce(1, 2)",
        "a + ?", "a + ?3", "a + t[*]", "lower(@)", "a > 1", "(a > 1)", "(a)", "max(a)", "a +",
        "a + 1, a + 1", "a + 1, ( a+1 )", "lower(s) lower(s)", "a where", "a where ", "a where b",
        "a where b > ?", "a where b > 1 order by b", "a where b > 1, c", "a where @ > 1",
        "where b > 1", "a, where b > 1", "a where b + 1", "a where any(t, @ > ?)",
        "a where exists(b", "a where t[*] + 1 > 2", "t[*] + 1", "a where b > 1 limit 3",
    };

    HXCHECK_EQ_UINT(major_of(db), 12);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "lower(s),a"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "c", " b  where  a > 1 "), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(db, mkey, 3, v, sizeof v, &vl), HXQ_OK);
    HXCHECK(vl == sizeof want - 1 && memcmp(v, want, vl) == 0);
    HXCHECK_EQ_STR(indexes(d, "c"), "a|lower(s), a|b where a > 1|");
    /* the same, however written; not the same */
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "LOWER( s ) , \"a\""), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "c", "b WHERE (a > 1)"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "b where a > 1"), HXQ_E_INVALID); /* unique there */
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "b where a > 1.0"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "b"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a + b"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "b + a"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "coalesce(a, 0), a-b"), HXQ_OK); /* (a field a-b) */
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "coalesce(a,0) , \"a-b\""), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a, t[*] where any(t, @ > 1 and @ < 3 * 4)"), HXQ_OK);
    HXCHECK_EQ_STR(indexes(d, "c"), "a|lower(s), a|b where a > 1|b where a > 1.0|b|a + b|b + a|"
                                    "coalesce(a, 0), a-b|a, t[*] where any(t, @ > 1 and @ < 3 * 4)|");
    for (i = 0; i < sizeof bad / sizeof *bad; i++) {
        hxq_status s = hxq_index_create(d, "c", bad[i]);
        if (s != HXQ_E_INVALID)
            hxtests_note("%s", bad[i]);
        HXCHECK_EQ_INT(s, HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_index_create(d, "new", bad[i]), HXQ_E_INVALID);
    }
    HXCHECK_EQ_INT(hxq_index_create(d, "c", "a, b, c, d, a + 1"), HXQ_E_TOO_LARGE);
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "c", "t[*] where a > 1"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_coll_info(d, "new", NULL), HXQ_NOT_FOUND); /* not made */
    /* fields called where */
    HXCHECK_EQ_INT(hxq_index_create(d, "w", "where"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "w", "a, where"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "w", "where where where = 1"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "w", "a.where, \" where \""), HXQ_OK);
    HXCHECK_EQ_STR(indexes(d, "w"), "where|a, where|where where where = 1|a.where, \" where \"|");
    /* dropped by its text; a filter is part of it */
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "lower(s)"), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "b where a > 2"), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "b where a>1"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "lower (s), a"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_drop(d, "c", "b + a"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    d = docs_of(db); /* read back */
    HXCHECK_EQ_STR(indexes(d, "c"), "a|b where a > 1.0|b|a + b|coalesce(a, 0), a-b|"
                                    "a, t[*] where any(t, @ > 1 and @ < 3 * 4)|");
    /* below 12.0 */
    HXCHECK_EQ_INT(hxq_index_create(od, "c", "lower(s)"), HXQ_E_FORMAT);
    HXCHECK_EQ_INT(hxq_index_create(od, "c", "a where b > 1"), HXQ_E_FORMAT);
    HXCHECK_EQ_INT(hxq_coll_info(od, "c", NULL), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(od), HXQ_OK);
    hxq_close(db);
    hxq_close(old);
}

/* Declarations on disk that no writer makes. */
HXTEST(bad_expression_declarations_are_corrupt)
{
    static const char *const bad[] = {
        "\xA1\x67" "indexes\x81\x68" "lower(s)", /* an expression is in the map */
        "\xA1\x67" "indexes\x81\xA2\x65" "paths\x81\x67" "lower(s\x66" "unique\xF4",
        "\xA1\x67" "indexes\x81\xA3\x65" "paths\x81\x61" "b\x66" "unique\xF4\x65" "where\x65" "a > 1",
        "\xA1\x67" "indexes\x81\xA3\x65" "paths\x81\x61" "b\x65" "where\x63" "a >\x66" "unique\xF4",
        "\xA1\x67" "indexes\x81\xA3\x65" "paths\x81\x61" "b\x65" "where\x60\x66" "unique\xF4",
        "\xA1\x67" "indexes\x81\xA3\x65" "paths\x81\x61" "b\x65" "where\x65" "a > ?\x66" "unique\xF4",
        "\xA1\x67" "indexes\x81\xA3\x65" "paths\x81\x61" "b\x65" "where\x65" "a > 1\x65" "where\x65" "a > 1",
        "\xA1\x67" "indexes\x81\xA3\x65" "paths\x81\x61" "b\x65" "where\x01\x66" "unique\xF4",
        "\xA1\x67" "indexes\x81\xA3\x65" "paths\x81\x64" "t[*]\x65" "where\x65" "a > 1\x66" "unique\xF5",
        "\xA1\x67" "indexes\x81\xA2\x65" "paths\x81\x6A" "abs(3) + 4\x66" "unique\xF4",
    };
    static const uint8_t mkey[] = { 0, 'm', 'c' };
    size_t i;
    for (i = 0; i < sizeof bad / sizeof *bad; i++) {
        hxq_db *db = open_ram12();
        hxq_docs *d = NULL;
        hxq_status s;
        HXREQUIRE_EQ_INT(hxq__put_raw(db, mkey, 3, bad[i], (uint32_t)strlen(bad[i])), HXQ_OK);
        s = hxq_docs_open(db, &d);
        if (s != HXQ_E_CORRUPT)
            hxtests_note("%d", (int)i);
        HXCHECK_EQ_INT(s, HXQ_E_CORRUPT);
        hxq_docs_close(d);
        hxq_close(db);
    }
}

/* Entries: only the documents of the filter, kept so by writes. */
HXTEST(partial_entries)
{
    hxq_db *db = open_ram12();
    hxq_docs *d = docs_of(db);
    uint64_t n = 9;
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "a where s = \"on\""), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "upper(s), t[*] where a >= 2"), HXQ_OK);
    putj(d, "c", "p", "{\"a\":1,\"s\":\"on\"}");
    putj(d, "c", "q", "{\"a\":2,\"s\":\"off\",\"t\":[1,2,1]}");
    putj(d, "c", "r", "{\"a\":3,\"s\":\"on\"}");
    putj(d, "c", "s", "{\"s\":\"on\"}");
    HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
    HXCHECK_EQ_STR(entries_of(d, "c", 0), "0:00@s 3:bf@p 3:c0@r ");
    HXCHECK_EQ_STR(entries_of(d, "c", 1), "4:4f/3:bf@q 4:4f/3:c0@q 4:4f/0:00@r ");
    putj(d, "c", "p", "{\"a\":1,\"s\":\"off\"}"); /* out */
    putj(d, "c", "q", "{\"a\":2,\"s\":\"on\"}");  /* in; fewer values */
    putj(d, "c", "r", "{\"a\":1,\"s\":\"on\"}");  /* still in; and out of the other */
    HXCHECK_EQ_INT(hxq_doc_delete(d, "c", "s", 1), HXQ_OK);
    HXCHECK_EQ_STR(entries_of(d, "c", 0), "3:bf@r 3:c0@q ");
    HXCHECK_EQ_STR(entries_of(d, "c", 1), "4:4f/0:00@q ");
    HXCHECK_EQ_INT(hxq_index_state(d, "c", 0, NULL, &n), HXQ_OK);
    HXCHECK_EQ_UINT(n, 2);
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 0), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_check(d, "c", 1), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* The rows of a query, in order (sorted lines when it has none): "id
 * json;" each; or its status. */
static uint64_t read_docs, read_keys; /* by the last cursor with a plan asked for */

static const char *rows_of(hxq_docs *d, const char *text, char *plan)
{
    static char out[2][1 << 17];
    static char *ls[4096];
    static int which;
    char *o = out[which ^= 1];
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id, *doc;
    uint32_t idlen;
    size_t len, n = 0, i, at = 0;
    hxq_status s = hxq_query_parse(d, text, strlen(text), &q, NULL, NULL);
    if (s == HXQ_OK)
        s = hxq_query_open(d, "c", q, &cur);
    if (s != HXQ_OK) {
        hxq_query_free(q);
        snprintf(o, sizeof out[0], "<%s>", hxq_status_str(s));
        return o;
    }
    if (plan) {
        int mode;
        uint32_t nr;
        const char *p = hxq__cursor_plan(cur, &mode, &nr);
        snprintf(plan, 200, p ? "%s mode %d ranges %u%s" : "scan", p, mode, nr,
                 hxq__cursor_covered(cur, &read_docs, &read_keys) ? " covered" : "");
        plan_agrees(d, NULL, "c", q, cur);
    }
    while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK && n < 4096) {
        char *j = NULL;
        size_t jl = 0;
        HXREQUIRE_EQ_INT(hxq_doc_json(d, doc, len, &j, &jl), HXQ_OK);
        ls[n] = (char *)malloc(idlen + jl + 3);
        sprintf(ls[n++], "%.*s %s", (int)idlen, idlen ? (const char *)id : "", j);
        hxq_doc_free(d, j);
    }
    HXCHECK_EQ_INT(s, HXQ_NOT_FOUND);
    hxq_cursor_close(cur);
    hxq_query_free(q);
    if (!strstr(text, "order by"))
        qsort(ls, n, sizeof *ls, str_cmp);
    o[0] = 0;
    for (i = 0; i < n; i++) {
        at += (size_t)snprintf(o + at, sizeof out[0] - at, "%s;", ls[i]);
        free(ls[i]);
    }
    return o;
}

/* The plans, each result a full read's. */
HXTEST(expression_and_partial_plans)
{
    static const struct
    {
        const char *text, *plan;
    } cases[] = {
        /* an expression as a path: =, in, ranges, either way round */
        { "lower(s) = \"b\"", "lower(s) mode 0 ranges 1" },
        { "\"b\" = lower(s) and a > 1", "scan" }, /* (a field called b) */
        { "coalesce(\"b\", \"b\") = lower(s)", "lower(s) mode 0 ranges 1" },
        { "lower(\"s\") in [\"a\", \"s\"]", "scan" }, /* (a string there) */
        { "lower(s) in [\"a\", \"B\", \"c\"]", "lower(s) mode 0 ranges 3" },
        { "lower(s) >= \"b\" and lower(s) < \"d\"", "lower(s) mode 0 ranges 1" },
        { "coalesce(1, 1) < floor(a / 3)", "floor(a / 3), b mode 0 ranges 1" },
        { "coalesce(1, 1) >= floor(a / 3) and b = 1", "floor(a / 3), b mode 0 ranges 1" },
        { "lower(s) = lower(\"B\")", "lower(s) mode 0 ranges 1" },
        { "lower(s) = lower(3)", "scan" }, /* a side missing */
        { "lower(s) != \"b\"", "scan" },
        { "not lower(s) = \"b\"", "scan" },
        { "lower(s) = \"b\" or a = 1", "scan" },
        { "upper(s) = \"B\"", "scan" },
        { "lower(u) = \"b\"", "scan" },
        { "s = \"b\"", "scan" },
        { "lower(s) = s", "scan" },
        { "any(t, lower(s) = \"b\")", "scan" }, /* an element's s */
        { "lower(s) = \"b\" and any(t, @ = 1)", "lower(s) mode 0 ranges 1" },
        { "floor(a / 3) = 2", "floor(a / 3), b mode 0 ranges 1" },
        { "floor(a / 3.0) = 2", "scan" }, /* another encoding */
        { "floor(a / (3)) = 2 and b >= 1", "floor(a / 3), b mode 0 ranges 1" },
        { "floor(a / 3) in [1, 2] and b in [0, 1]", "floor(a / 3), b mode 0 ranges 4" },
        { "a + b = 4", "a + b mode 0 ranges 1" },
        { "b + a = 4", "scan" },
        { "(a + b) = 4", "a + b mode 0 ranges 1" },
        /* the order */
        { "order by lower(s) limit 5", "lower(s) mode 2 ranges 1" },
        { "order by lower(s) desc, a", "lower(s) mode 2 ranges 1" },
        { "order by upper(s)", "scan" },
        { "floor(a / 3) = 1 order by b desc", "floor(a / 3), b mode 2 ranges 1" },
        /* aggregates */
        { "select max(lower(s)) as m", "lower(s) mode 4 ranges 1 covered" },
        { "select min(a + b) as m", "a + b mode 4 ranges 1 covered" },
        { "floor(a / 3) = 1 select max(b)", "floor(a / 3), b mode 4 ranges 1 covered" },
        { "select max(floor(a / 3)) as m", "floor(a / 3), b mode 4 ranges 1 covered" },
        { "select max(upper(s)) as m", "scan" },
        { "select count(distinct lower(s)) as n", "lower(s) mode 7 ranges 1 covered" },
        { "group by lower(s) as k select count(*)", "lower(s) mode 5 ranges 1 covered" },
        { "group by lower(s) as k, a select sum(b) order by k desc", "lower(s) mode 5 ranges 1" },
        { "group by upper(s) as k select count(*)", "scan" },
        /* part of the collection: only for queries within it */
        { "st = \"on\" order by a", "a where st = \"on\" mode 2 ranges 1" },
        { "a = 3 and st = \"on\"", "a where st = \"on\" mode 0 ranges 1" },
        { "st = \"on\"", "a where st = \"on\" mode 0 ranges 1" }, /* it alone */
        { "st in [\"on\"]", "a where st = \"on\" mode 0 ranges 1" },
        { "st in [\"on\", \"off\"] and a = 3", "scan" },
        { "a = 3", "scan" },
        { "a = 3 or st = \"on\"", "scan" },
        { "not st = \"on\" and a = 3", "scan" },
        { "a = 3 and any(t, st = \"on\")", "scan" },
        { "st = \"on\" select max(a)", "a where st = \"on\" mode 4 ranges 1 covered" },
        { "st = \"on\" and a < 5 select max(a)", "a where st = \"on\" mode 4 ranges 1 covered" },
        { "st = \"on\" and b = 1 select max(a)", "a where st = \"on\" mode 3 ranges 1" },
        { "st = \"on\" group by a select count(*)", "a where st = \"on\" mode 5 ranges 1 covered" },
        { "st = \"on\" select count(distinct a)", "a where st = \"on\" mode 7 ranges 1 covered" },
        { "st = \"on\" select count(*)", "a where st = \"on\" mode 3 ranges 1 covered" },
        { "u = 3 and b > 4", "u where b > 2 and exists(u) mode 0 ranges 1" },
        { "u = 3 and b = 3", "u where b > 2 and exists(u) mode 0 ranges 1" },
        { "u = 3 and b >= 3", "u where b > 2 and exists(u) mode 0 ranges 1" },
        { "u = 3 and b >= 2", "scan" },
        { "u != 3 and b > 2", "scan" },     /* u may be missing */
        { "exists(u) and b > 2", "u where b > 2 and exists(u) mode 0 ranges 1" },
        { "u > 3 and b > 2", "u where b > 2 and exists(u) mode 0 ranges 1" },
        { "u = 3 and b > \"x\"", "scan" },  /* another class */
        { "u = 3 and b < 1 / 0", "scan" },
    };
    static const char *const ixs[] = {
        "lower(s)", "floor(a / 3), b", "a + b", "a where st = \"on\"",
        "u where b > 2 and exists(u)",
    };
    hxq_db *db = open_ram12(), *db2 = open_ram();
    hxq_docs *d = docs_of(db), *p = docs_of(db2);
    char plan[200], id[16], j[200];
    size_t i;
    int k;
    for (k = 0; k < 120; k++) {
        size_t at = (size_t)sprintf(j, "{\"b\":%d", k % 6);
        if (k % 7)
            at += (size_t)sprintf(j + at, ",\"s\":\"%c\"", (k % 2 ? 'a' : 'A') + k % 5);
        if (k % 11)
            at += (size_t)sprintf(j + at, ",\"a\":%d", k % 10);
        if (k % 3)
            at += (size_t)sprintf(j + at, ",\"u\":%d", k % 8);
        sprintf(j + at, ",\"st\":\"%s\",\"t\":[%d,{\"s\":\"B\",\"st\":\"on\"}]}",
                k % 4 ? "off" : "on", k % 3);
        sprintf(id, "%03d", k);
        putj(d, "c", id, j);
        putj(p, "c", id, j);
    }
    for (i = 0; i < sizeof ixs / sizeof *ixs; i++)
        HXREQUIRE_EQ_INT(hxq_index_create(d, "c", ixs[i]), HXQ_OK);
    for (i = 0; i < sizeof cases / sizeof *cases; i++) {
        const char *got = rows_of(d, cases[i].text, plan);
        int same = got[0] != '<' && strcmp(got, rows_of(p, cases[i].text, NULL)) == 0;
        if (!same || strcmp(plan, cases[i].plan) != 0)
            hxtests_note("%s", cases[i].text);
        HXCHECK(same);
        HXCHECK_EQ_STR(plan, cases[i].plan);
    }
    /* a parameter is the value bound to it; and a missing one an error */
    {
        hxq_query *q = NULL;
        hxq_cursor *cur = NULL;
        static const char text[] = "floor(a / ?) = ?";
        int mode;
        uint32_t nr;
        HXREQUIRE_EQ_INT(hxq_query_parse(d, text, sizeof text - 1, &q, NULL, NULL), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_open(d, "c", q, &cur), HXQ_E_INVALID);
        hxq_query_bind(q, 1, hxq_v_int(3));
        hxq_query_bind(q, 2, hxq_v_int(1));
        HXREQUIRE_EQ_INT(hxq_query_open(d, "c", q, &cur), HXQ_OK);
        HXCHECK(hxq__cursor_plan(cur, &mode, &nr) != NULL);
        hxq_cursor_close(cur);
        hxq_query_bind(q, 1, hxq_v_int(4));
        HXREQUIRE_EQ_INT(hxq_query_open(d, "c", q, &cur), HXQ_OK);
        HXCHECK(hxq__cursor_plan(cur, &mode, &nr) == NULL);
        hxq_cursor_close(cur);
        hxq_query_free(q);
    }
    /* otherwise equal: one of part of it before a whole one */
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "b"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "b where st = \"on\""), HXQ_OK);
    rows_of(d, "b = 1 and st = \"on\"", plan);
    HXCHECK_EQ_STR(plan, "b where st = \"on\" mode 0 ranges 1");
    rows_of(d, "b = 1", plan);
    HXCHECK_EQ_STR(plan, "b mode 0 ranges 1");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(p), HXQ_OK);
    hxq_close(db);
    hxq_close(db2);
}

/* When a partial index may serve: every comparison as its filter against
 * every one as the query's, on a path, on an expression and on a path with
 * [*], over values of several classes and both sides of each. The index
 * is used exactly when no value at all satisfies the query's and not the
 * filter's (on a path or expression), and the result is a full read's. */
HXTEST(what_a_filter_implies, .timeout_ms = 300000)
{
    static const char *const ops[] = { "=", "!=", "<", "<=", ">", ">=" };
    static const char *const vals[] = { "1", "2", "2.0", "2.5", "\"a\"", "\"b\"", "null", "nan" };
    static const char *const lhs[] = { "v", "abs(v)", "t[*]" };
    enum { NV = 8 };
    hxq_db *db = open_ram12(), *db2 = open_ram();
    hxq_docs *d = docs_of(db), *p = docs_of(db2);
    int l, f, fv, o, v, used = 0, tried = 0;
    char text[200], plan[200];
    static const char *const docs[] = { "0", "1", "1.5", "2", "2.2", "2.5", "3", "\"\"", "\"a\"",
                                        "\"aa\"", "\"b\"", "\"c\"", "null", "true", "[1]", NULL };
    int i;
    for (i = 0; i < 16; i++) {
        char id[16], j[100];
        snprintf(id, sizeof id, "%02d", i);
        if (docs[i])
            sprintf(j, "{\"v\":%s,\"t\":[%s,%s]}", docs[i], docs[i], docs[(i * 7) % 15]);
        else
            sprintf(j, "{\"t\":[]}");
        putj(d, "c", id, j);
        putj(p, "c", id, j);
    }
    puthex(d, "c", "nan", "A1 61 76 FB 7FF8000000000000");
    puthex(p, "c", "nan", "A1 61 76 FB 7FF8000000000000");
    for (l = 0; l < 3; l++)
        for (f = 0; f < 6; f++)
            for (fv = 0; fv < NV; fv++) {
                char ix[120], fq[100];
                sprintf(fq, "%s %s %s", lhs[l], ops[f], vals[fv]);
                sprintf(ix, "z where %s", fq);
                HXREQUIRE_EQ_INT(hxq_index_create(d, "c", ix), HXQ_OK);
                for (o = 0; o < 6; o++)
                    for (v = 0; v < NV; v++) {
                        const char *got;
                        int is, outside;
                        sprintf(text, "%s %s %s", lhs[l], ops[o], vals[v]);
                        got = rows_of(d, text, plan);
                        HXCHECK_EQ_STR(got, rows_of(p, text, NULL));
                        is = strcmp(plan, "scan") != 0;
                        used += is;
                        tried++;
                        if (l == 1) /* (abs of the texts is missing) */
                            continue;
                        sprintf(text, "%s %s %s and not %s", lhs[l], ops[o], vals[v], fq);
                        outside = rows_of(p, text, NULL)[0] != 0;
                        if (is && outside)
                            hxtests_note("%s implied by %s %s %s", fq, lhs[l], ops[o], vals[v]);
                        HXCHECK(!(is && outside));
                        /* and none missed (null's and NaN's classes have one value,
                         * or an end, which is not looked into; nor is != ) */
                        if (l == 0 && !is && !outside && o != 1 && v < 6 && fv < 6 &&
                            rows_of(p, text, NULL)[0] == 0) {
                            char some[200];
                            sprintf(some, "%s %s %s", lhs[l], ops[o], vals[v]);
                            if (rows_of(p, some, NULL)[0]) {
                                hxtests_note("%s not seen to follow from %s", fq, some);
                                HXCHECK(0);
                            }
                        }
                    }
                HXREQUIRE_EQ_INT(hxq_index_drop(d, "c", ix), HXQ_OK);
            }
    hxtests_note("%d pairs, %d implied", tried, used);
    HXCHECK(used > 500);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(p), HXQ_OK);
    hxq_close(db);
    hxq_close(db2);
}

/* ---- random queries on them ---------------------------------------------------------- */

static uint32_t r12;
static uint32_t rnd12(uint32_t n)
{
    r12 ^= r12 << 13;
    r12 ^= r12 >> 17;
    r12 ^= r12 << 5;
    return r12 % n;
}

static const char *const ix12[] = {
    "lower(s)", "floor(a / 3)", "a + b", "b, lower(s)", "lower(s), a", "a where b > 2",
    "b, a where c = 1 or s = \"x\"", "lower(s) where exists(s) and a >= 1", "coalesce(a, 0), b",
    "t[*] where a < 5", "floor(a / 3), t[*]", "a where c = 1", "b where a + b <= 6",
    "length(s) where any(t, @ = 1)", "a - b, b where lower(s) in [\"x\", \"y\"]", "a",
    "a, b, s", "b, lower(s), a + b, c", "a, b where c = 1 or s = \"x\"",
};
#define NIX12 ((uint32_t)(sizeof ix12 / sizeof *ix12))

static void doc12(char *j)
{
    static const char *const ss[] = { "x", "X", "y", "Y", "xy", "a text longer than a key A",
                                      "a text longer than a key B", "" };
    size_t at = (size_t)sprintf(j, "{\"z\":%u", rnd12(1000));
    if (rnd12(6))
        at += (size_t)sprintf(j + at, rnd12(5) ? ",\"a\":%u" : ",\"a\":%u.5", rnd12(9));
    else if (rnd12(2))
        at += (size_t)sprintf(j + at, ",\"a\":\"no number\"");
    if (rnd12(6))
        at += (size_t)sprintf(j + at, ",\"b\":%s%u", rnd12(4) ? "" : "-", rnd12(6));
    if (rnd12(3))
        at += (size_t)sprintf(j + at, ",\"c\":%u", rnd12(3));
    if (rnd12(6))
        at += (size_t)sprintf(j + at, ",\"s\":\"%s\"", ss[rnd12(8)]);
    if (rnd12(2))
        at += (size_t)sprintf(j + at, ",\"t\":[%u,%u,%u]", rnd12(4), rnd12(4), rnd12(4));
    sprintf(j + at, "}");
}

static size_t cond12(char *o)
{
    static const char *const op[] = { "=", "<", "<=", ">", ">=", "=", "!=" };
    static const char *const sv[] = { "x", "y", "xy", "", "a text longer than a key a", "X" };
    const char *p = op[rnd12(7)];
    switch (rnd12(17)) {
    case 0:
    case 1: return (size_t)sprintf(o, "lower(s) %s \"%s\"", p, sv[rnd12(6)]);
    case 2: return (size_t)sprintf(o, "lower(s) in [\"%s\", \"%s\"]", sv[rnd12(6)], sv[rnd12(6)]);
    case 3: return (size_t)sprintf(o, "floor(a / 3) %s %u", p, rnd12(4));
    case 4: return (size_t)sprintf(o, "a + b %s %u", p, rnd12(10));
    case 5: return (size_t)sprintf(o, "b %s %u", p, rnd12(6));
    case 6: return (size_t)sprintf(o, "b in [%u, %u, 3.0]", rnd12(6), rnd12(6));
    case 7: return (size_t)sprintf(o, "a %s %u", p, rnd12(9));
    case 8: return (size_t)sprintf(o, "c = 1");
    case 9: return (size_t)sprintf(o, "(c = 1 or s = \"x\")");
    case 10: return (size_t)sprintf(o, "exists(%s)", rnd12(2) ? "s" : "a");
    case 11: return (size_t)sprintf(o, "coalesce(a, 0) %s %u", p, rnd12(5));
    case 12: return (size_t)sprintf(o, "t[*] %s %u", p, rnd12(4));
    case 13: return (size_t)sprintf(o, "any(t, @ = 1)");
    case 14: return (size_t)sprintf(o, "length(s) %s %u", p, rnd12(4));
    case 15: return (size_t)sprintf(o, "a - b %s %u", p, rnd12(5));
    default: return (size_t)sprintf(o, "a %s %u and b %s %u", rnd12(2) ? ">" : "<", rnd12(9),
                                    rnd12(2) ? ">=" : "<=", rnd12(6));
    }
}

static void query12(char *o)
{
    static const char *const keys[] = { "lower(s)", "floor(a / 3)", "a + b", "b", "a", "a - b",
                                        "coalesce(a, 0)", "length(s)" };
    static const char *const within[] = {
        "b > 2", "b >= 3", "(c = 1 or s = \"x\")", "exists(s) and a >= 1", "s = \"y\" and a > 2",
        "c = 1", "a + b < 6", "lower(s) = \"x\"",
    };
    size_t at = 0;
    uint32_t n = rnd12(4), i, w = rnd12(10);
    o[0] = 0;
    if (rnd12(3) == 0) /* what a partial index's filter asks, or more */
        at += (size_t)sprintf(o, "%s%s", within[rnd12(8)], n ? " and " : "");
    for (i = 0; i < n; i++) {
        if (i)
            at += (size_t)sprintf(o + at, rnd12(8) ? " and " : " or ");
        if (rnd12(12) == 0)
            at += (size_t)sprintf(o + at, "not ");
        at += cond12(o + at);
    }
    if (w < 5) {
        at += (size_t)sprintf(o + at, " order by %s%s, %s", keys[rnd12(8)],
                              rnd12(2) ? " desc" : "", keys[rnd12(8)]);
        if (rnd12(2))
            sprintf(o + at, " limit %u offset %u", rnd12(12), rnd12(4));
    } else if (w == 5) {
        sprintf(o + at, " select %s(%s) as m", rnd12(2) ? "min" : "max", keys[rnd12(8)]);
    } else if (w == 6) {
        sprintf(o + at, " select count(distinct %s) as m", keys[rnd12(8)]);
    } else if (w == 8) {
        static const char *const what[] = { "a", "b", "s", "a + b", "lower(s)", "a * 2 - b",
                                            "length(s)", "coalesce(a, 0)" };
        at += (size_t)sprintf(o + at, rnd12(2) ? "" : " group by %s as k", keys[rnd12(8)]);
        sprintf(o + at, " select sum(%s) as t, avg(%s) as u, count(%s) as n, max(%s) as x, "
                "count(distinct %s) as d", what[rnd12(8)], what[rnd12(8)], what[rnd12(8)],
                what[rnd12(8)], what[rnd12(8)]);
    } else if (w == 7) {
        sprintf(o + at, " group by %s as k select count(*) as n, sum(b) as t%s", keys[rnd12(8)],
                rnd12(2) ? "" : " order by k desc limit 4");
    }
}

/* Two databases with the same writes, one with random indexes on
 * expressions and of parts of the collection, declared and dropped along:
 * every query gives the same rows, and every index stays a build's,
 * through transactions, compactions and handles opened again. */
HXTEST(random_queries_on_them, .timeout_ms = 300000)
{
    int round, t, used = 0, queries = 0, checked = 0, xused = 0, pused = 0;
    int modes[8] = { 0 }, covered = 0, exact = 0;
    for (round = 0; round < 7; round++) {
        hxq_db *db = open_ram12(), *db2 = open_ram();
        hxq_docs *d[2];
        int i, k, in_txn = 0;
        d[0] = docs_of(db);
        d[1] = docs_of(db2);
        r12 = 0x9E3779B9u ^ (uint32_t)round * 7919u;
        HXREQUIRE_EQ_INT(hxq_coll_create(d[0], "c"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_coll_create(d[1], "c"), HXQ_OK);
        for (i = 0; i < 5; i++)
            HXREQUIRE_EQ_INT(hxq_index_create(d[0], "c", ix12[rnd12(NIX12)]), HXQ_OK);
        for (t = 0; t < 700; t++) {
            char text[1200], plan[200], id[8], j[300];
            const char *a, *b;
            for (i = (int)rnd12(4) + (t ? 0 : 60); i > 0; i--) {
                sprintf(id, "%02u", rnd12(70));
                if (rnd12(5)) {
                    doc12(j);
                    for (k = 0; k < 2; k++)
                        putj(d[k], "c", id, j);
                } else {
                    for (k = 0; k < 2; k++)
                        hxq_doc_delete(d[k], "c", id, 2);
                }
            }
            if (rnd12(25) == 0) {
                const char *x = ix12[rnd12(NIX12)];
                if (hxq_index_drop(d[0], "c", x) == HXQ_NOT_FOUND)
                    HXREQUIRE_EQ_INT(hxq_index_create(d[0], "c", x), HXQ_OK);
            }
            if (rnd12(15) == 0) {
                for (k = 0; k < 2; k++)
                    HXREQUIRE_EQ_INT(!in_txn        ? hxq_docs_begin(d[k])
                                     : (t & 1) == 0 ? hxq_docs_commit(d[k])
                                                    : hxq_docs_rollback(d[k]), HXQ_OK);
                in_txn = !in_txn;
            } else if (!in_txn && rnd12(80) == 0) {
                HXREQUIRE_EQ_INT(hxq_docs_compact(d[0]), HXQ_OK);
                HXCHECK_EQ_UINT(major_of(db), 12);
            } else if (!in_txn && rnd12(80) == 0) {
                HXREQUIRE_EQ_INT(hxq_docs_close(d[0]), HXQ_OK);
                d[0] = docs_of(db);
            }
            query12(text);
            a = rows_of(d[0], text, plan);
            b = rows_of(d[1], text, NULL);
            if (strcmp(a, b) != 0)
                hxtests_note("%s: %s", plan, text);
            HXCHECK_EQ_STR(a, b);
            queries++;
            if (strcmp(plan, "scan") != 0) {
                used++;
                xused += strchr(plan, '(') != NULL;
                pused += strstr(plan, " where ") != NULL;
                modes[atoi(strstr(plan, " mode ") + 6)]++;
                if (strstr(plan, " covered")) {
                    covered++;
                    exact += read_docs == 0;
                }
            }
            if (t % 20 == 19) {
                uint32_t f;
                for (i = 0; hxq_index_state(d[0], "c", (uint32_t)i, &f, NULL) == HXQ_OK; i++)
                    if (f & HXQ_INDEX_BUILT) {
                        HXCHECK_EQ_INT(hxq_index_check(d[0], "c", (uint32_t)i), HXQ_OK);
                        checked++;
                    }
            }
        }
        for (k = 0; k < 2; k++) {
            if (in_txn)
                HXREQUIRE_EQ_INT(hxq_docs_commit(d[k]), HXQ_OK);
            HXCHECK_EQ_INT(hxq_docs_close(d[k]), HXQ_OK);
        }
        hxq_close(db);
        hxq_close(db2);
    }
    hxtests_note("%d queries, %d through an index (%d with an expression, %d partial): %d in its "
                 "order, %d from an end, %d rows in its order, %d distinct; %d indexes checked",
                 queries, used, xused, pused, modes[2], modes[4], modes[5], modes[7], checked);
    hxtests_note("%d covered, %d of them by keys alone", covered, exact);
    HXCHECK(covered > 200 && exact > 100 && exact < covered);
    HXCHECK(used > queries / 3 && xused > 500 && pused > 400 && checked > 500);
    HXCHECK(modes[2] > 100 && modes[4] > 20 && modes[5] > 20 && modes[7] > 20);
}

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

/* kind 1: a database of format 12.0, with expressions and filters. */
static int script(long fail, int once, int record, int kind)
{
    static const char *const qs[] = {
        "a >= 2 order by a desc, n.x limit 5 offset 1", "a in [1, 3]",
        "order by n.x desc", "a > 3",
    };
    static const char *const qs12[] = {
        "a % 4 >= 2 order by a % 4 desc, n.x limit 5 offset 1", "upper(n.x) in [\"A\", \"C\"]",
        "a > 2 and n.x = \"b\"", "order by n.x limit 9",
    };
    counting c;
    hxq_allocator al = counting_allocator(&c, -1);
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    hxq_status s;
    int nomems = 0, mapped, i, step = 0;
    char out[4096];

    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.format = kind ? 12 : 0;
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
            s = run_q(d, (kind ? qs12 : qs)[k_], out, sizeof out, once, &nomems);            \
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

    if (kind) {
        STEP(hxq_index_create(d, "c", "a % 4, n.x"));
        STEP(hxq_index_create(d, "c", "upper(n.x)"));
        STEP(hxq_index_create(d, "c", "n.x where a > 1 + 1"));
        STEP(hxq_index_create_unique(d, "c", "upper(coalesce(u, n.x)) where a = \"never\""));
    }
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
    if (kind) { /* rolled back, the declarations are read again (but the indexes
                 * stay): the next write computes with new queries of theirs */
        STEP(hxq_docs_begin(d));
        if (s == HXQ_OK) {
            STEP(hxq_doc_put_json(d, "e", "x", 1, "{}", 2, NULL));
            HXCHECK_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
        }
        STEP(hxq_doc_put_json(d, "c", "e001", 4, "{\"a\":3,\"n\":{\"x\":\"b\"}}", 21, NULL));
        HXCHECK(s == HXQ_OK || s == HXQ_E_NOMEM);
    }
    mapped = (int)c.failures;
    STEP(hxq_docs_compact(d));
    /* (from 7.0 on a compaction keeps the indexes; one it has no memory for
     * is only built again: no error) */
    mapped = kind && s == HXQ_OK && !nomems ? (int)c.failures - mapped : 0;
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
        HXCHECK_EQ_INT(nomems + mapped, (int)c.failures);
    else
        HXCHECK(c.failures == 0 || nomems + mapped > 0);
    return c.failures == 0;
}

static void sweep(int kind)
{
    long fail;
    int once;
    HXREQUIRE(script(-1, 0, 1, kind));
    hxtests_note("first: %s", exp_out[0]);
    for (once = 0; once < 2; once++) {
        for (fail = 0; fail < 20000; fail++)
            if (script(fail, once, 0, kind))
                break;
        HXCHECK(fail < 20000);
        hxtests_note("%s: %ld allocation points", once ? "once" : "from there on", fail);
    }
}

HXTEST(allocation_failure_at_every_step, .timeout_ms = 300000)
{
    sweep(0);
}

HXTEST(allocation_failure_at_every_step_12, .timeout_ms = 300000)
{
    sweep(1);
}

/* ---- covered queries and explain (milestone 66) --------------------------------------- */

static size_t unhex(const char *hex, uint8_t *b)
{
    size_t n = 0;
    unsigned v;
    for (; *hex; hex += *hex == ' ' ? 1 : 2)
        if (*hex != ' ') {
            sscanf(hex, "%2x", &v);
            b[n++] = (uint8_t)v;
        }
    return n;
}

/* The value a key says is the document's own, in its canonical form, or
 * the key says it does not know: at every edge of what one holds. */
HXTEST(values_from_keys)
{
    static const struct
    {
        const char *hex;
        int says;
    } cases[] = {
        { "F6", 1 }, { "F4", 1 }, { "F5", 1 },
        { "00", 1 }, { "17", 1 }, { "18 18", 1 }, { "18 FF", 1 }, { "19 0100", 1 },
        { "19 FFFF", 1 }, { "1A 00010000", 1 }, { "1A FFFFFFFF", 1 },
        { "1B 0000000100000000", 1 }, { "20", 1 }, { "37", 1 }, { "38 18", 1 },
        { "38 FF", 1 }, { "39 0100", 1 }, { "3A FFFFFFFF", 1 }, { "3B 0000000100000000", 1 },
        { "1B 001FFFFFFFFFFFFF", 1 },  /* 2^53 - 1 */
        { "1B 0020000000000000", 0 },  /* 2^53: so is */
        { "1B 0020000000000001", 0 },  /* 2^53 + 1's key */
        { "3B 001FFFFFFFFFFFFE", 1 },  /* -(2^53 - 1) */
        { "3B 001FFFFFFFFFFFFF", 0 },  /* -2^53 */
        { "3B 0020000000000000", 0 }, { "1B FFFFFFFFFFFFFFFF", 0 },
        { "3B FFFFFFFFFFFFFFFF", 0 }, { "FB 433FFFFFFFFFFFFF", 1 }, /* 2^53 - 1 again */
        { "FB 4340000000000000", 0 }, { "FB C340000000000000", 0 },
        { "FB 7FEFFFFFFFFFFFFF", 0 },
        { "FB 0000000000000000", 1 }, { "FB 8000000000000000", 1 }, /* 0, -0.0 */
        { "FB 3FF0000000000000", 1 }, { "FB BFF0000000000000", 1 },
        { "F9 3E00", 1 }, { "FA 3FC00000", 1 }, { "FB 3FF8000000000000", 1 }, /* 1.5 */
        { "FB 3FB999999999999A", 1 }, { "FB BFB999999999999A", 1 },
        { "FB 0000000000000001", 1 }, { "FB 8000000000000001", 1 },
        { "FB 432FFFFFFFFFFFFF", 1 }, /* 2^52 - 0.5 */
        { "FB 7FF8000000000000", 1 }, { "FB FFF8000000000001", 1 }, { "F9 7E00", 1 }, /* NaN */
        { "FB 7FF0000000000000", 0 }, { "FB FFF0000000000000", 0 },
        { "60", 1 }, { "61 61", 1 }, { "62 6100", 1 }, { "61 00", 1 },
        { "6E 6162636465666768696A6B6C6D6E", 1 },
        { "6E 0000000000000000000000000000", 1 },
        { "6F 6162636465666768696A6B6C6D6E6F", 0 },
        { "6F 000000000000000000000000000000", 0 },
        { "78 18 616161616161616161616161616161616161616161616161", 0 },
        { "40", 1 }, { "42 0000", 1 }, { "4E 000102030405060708090A0B0C0D", 1 },
        { "4F 000102030405060708090A0B0C0D0E", 0 },
        { "80", 0 }, { "81 01", 0 }, { "A0", 0 }, { "A1 61 61 01", 0 },
    };
    hxq_mem mem;
    uint8_t k[HXQ_IKEY], v[HXQ_IVAL_MAX];
    size_t i, n = 9;
    hxq__mem_init(&mem, NULL);
    hxq__ikey_item(NULL, k);
    HXCHECK(hxq__ikey_value(k, v, &n) == 1 && n == 0); /* missing */
    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint8_t item[64];
        size_t in = unhex(cases[i].hex, item);
        int says;
        hxq_buf want, got;
        hxq__ikey_item(item, k);
        n = 99;
        says = hxq__ikey_value(k, v, &n);
        if (says != cases[i].says)
            hxtests_note("%s: %d", cases[i].hex, says);
        HXCHECK_EQ_INT(says, cases[i].says);
        if (!says)
            continue;
        HXREQUIRE(n > 0 && n <= sizeof v);
        hxq__buf_init(&want, &mem);
        hxq__buf_init(&got, &mem);
        HXREQUIRE_EQ_INT(hxq__cbor_canon_value(&mem, item, in, &want), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq__cbor_canon_value(&mem, v, n, &got), HXQ_OK);
        if (want.n != got.n || memcmp(want.p, got.p, want.n) != 0)
            hxtests_note("%s: another value", cases[i].hex);
        HXCHECK(want.n == got.n && memcmp(want.p, got.p, want.n) == 0);
        /* and it is a valid item, of the same key */
        {
            uint8_t k2[HXQ_IKEY];
            hxq__ikey_item(v, k2);
            HXCHECK_EQ_MEM(k2, k, HXQ_IKEY);
        }
        hxq__buf_free(&want);
        hxq__buf_free(&got);
    }
}

static void covered_docs(hxq_docs *d)
{
    int i;
    for (i = 0; i < 60; i++) {
        char id[16], j[200];
        size_t at;
        snprintf(id, sizeof id, "%02d", i);
        at = (size_t)sprintf(j, "{\"a\":%d,\"b\":%d.%s,\"st\":\"%s\",\"s\":\"%s\"", i % 7, i % 11,
                             i % 2 ? "5" : "0", i % 3 ? "open" : "done", i % 4 ? "Ab" : "aB");
        if (i % 5)
            at += (size_t)sprintf(j + at, ",\"c\":%d", i);
        /* three documents a key does not say w of */
        at += (size_t)sprintf(j + at, ",\"e\":%d,\"f\":%d,\"g\":%d", i % 13, i % 5, i % 3);
        sprintf(j + at, ",\"w\":%s}", i == 9    ? "9007199254740993"
                                      : i == 20 ? "\"a text longer than a key\""
                                      : i == 41 ? "[1,2]" : "4");
        putj(d, "c", id, j);
    }
}

/* Which queries an index's keys answer, how many documents they read, and
 * the rows of a full read always. */
HXTEST(covered_plans)
{
    static const char *const ixs[] = {
        "a", "a, b", "w", "c, w", "lower(s), a", "b where st = \"open\"", "t[*], c", "c, st, b",
        "w, f", "g, e", "g", "e",
    };
    static const struct
    {
        const char *q, *plan;
        int docs; /* read, when covered (the others come from their keys) */
    } cases[] = {
        /* a whole index instead of the collection: the fewest parts */
        { "select sum(a), avg(a)", "a mode 3 ranges 1 covered", 0 },
        { "select sum(a), sum(b)", "a, b mode 3 ranges 1 covered", 0 },
        { "select sum(c)", "c, w mode 3 ranges 1 covered", 0 }, /* (w not asked for) */
        { "select sum(w), count(w)", "w mode 3 ranges 1 covered", 3 },
        { "select count(w), max(c)", "c, w mode 3 ranges 1 covered", 3 },
        { "select sum(a * 2 + b) as t, count(distinct b)", "a, b mode 3 ranges 1 covered", 0 },
        { "select sum(f)", "w, f mode 3 ranges 1 covered", 0 }, /* (nor w here) */
        { "select sum(e)", "e mode 3 ranges 1 covered", 0 }, /* (fewer parts than g, e) */
        { "g = 1 select count(*)", "g, e mode 3 ranges 1 covered", 0 }, /* (a tie) */
        { "select sum(d)", "scan", 0 },
        { "select sum(a), sum(d)", "scan", 0 },
        { "select count(*)", "scan", 0 },
        /* the filter's paths too, in any of its shapes */
        { "a > 3 select sum(b)", "a, b mode 3 ranges 1 covered", 0 }, /* (not a, as before) */
        { "a > 3 select count(*)", "a mode 3 ranges 1 covered", 0 },
        { "a = 3 and b > 2 select sum(b)", "a, b mode 3 ranges 1 covered", 0 },
        { "not (a = 3 or b < 5) or exists(b) and a + 1 in [2, 5] select count(*)",
          "a, b mode 3 ranges 1 covered", 0 },
        { "a != 2 select count(*)", "a mode 3 ranges 1 covered", 0 },
        { "a < b select count(*)", "a, b mode 3 ranges 1 covered", 0 },
        { "a > 3 and d = 1 select count(*)", "a mode 3 ranges 1", 0 },
        { "a > 3 and exists(t) select count(*)", "a mode 3 ranges 1", 0 },
        { "a in [1, 2] group by b select count(*) as n, min(a)", "a, b mode 3 ranges 2 covered",
          0 },
        { "w >= 4 select count(*)", "w mode 3 ranges 1 covered", 1 },
        { "w = 9007199254740992 select count(*)", "w mode 3 ranges 1 covered", 1 },
        /* rows in an index's order: a covering one first */
        { "group by a select count(*)", "a mode 5 ranges 1 covered", 0 },
        { "group by a select sum(b) as t", "a, b mode 5 ranges 1 covered", 0 },
        { "group by a select sum(b) as t order by a desc limit 3 offset 1",
          "a, b mode 5 ranges 1 covered", 0 },
        { "group by a select sum(d)", "a mode 5 ranges 1", 0 },
        { "group by b select sum(a) as t", "a, b mode 3 ranges 1 covered", 0 },
        { "group by b, a select count(*)", "a, b mode 3 ranges 1 covered", 0 },
        /* ends, and distinct values */
        { "select max(a)", "a mode 4 ranges 1 covered", 0 },
        { "a = 2 select max(b)", "a, b mode 4 ranges 1 covered", 0 },
        { "select max(w)", "w mode 4 ranges 1 covered", 1 },
        { "select count(distinct a)", "a mode 7 ranges 1 covered", 0 },
        { "select count(distinct w)", "w mode 7 ranges 1 covered", 3 },
        /* expressions an index is on, and of its parts */
        { "group by lower(s) as k select count(*), sum(a)",
          "lower(s), a mode 5 ranges 1 covered", 0 },
        { "select max(length(lower(s))) as m, avg(a)", "lower(s), a mode 3 ranges 1 covered", 0 },
        { "lower(s) = \"ab\" and a > 1 select sum(a)", "lower(s), a mode 3 ranges 1 covered", 0 },
        { "lower(s) = \"ab\" select count(s)", "lower(s), a mode 3 ranges 1", 0 },
        { "select count(distinct upper(s)) as n", "scan", 0 },
        /* a partial index's own condition is asked for by none */
        { "st = \"open\" select sum(b)", "b where st = \"open\" mode 3 ranges 1 covered", 0 },
        { "b > 3 and st = \"open\" select sum(b), count(*)",
          "b where st = \"open\" mode 3 ranges 1 covered", 0 },
        { "st = \"open\" and c > 1 select sum(b)", "c, st, b mode 3 ranges 1 covered", 0 },
        { "st = \"open\" and a = 1 select sum(b)", "a mode 3 ranges 1", 0 },
        { "st = \"open\" group by st select sum(b)", "c, st, b mode 3 ranges 1 covered", 0 },
        { "st = \"open\" and not st = \"open\" select sum(b)",
          "c, st, b mode 3 ranges 1 covered", 0 },
        /* having, items and orders are over the rows: no matter */
        { "group by a select sum(b) as t, count(*) * 2 as n having t > 3 order by n, t desc",
          "a, b mode 3 ranges 1 covered", 0 },
        /* never: multikey, rows per element, documents, projections */
        { "t[*] = 1 select count(*)", "t[*], c mode 3 ranges 1", 0 },
        { "group by t[*] select count(*)", "scan", 0 },
        { "select a, b", "scan", 0 },
        { "a = 1", "a mode 0 ranges 1", 0 },
    };
    hxq_db *db = open_ram12(), *db2 = open_ram();
    hxq_docs *d = docs_of(db), *p = docs_of(db2);
    size_t k;
    char plan[200];
    covered_docs(d);
    covered_docs(p);
    for (k = 0; k < sizeof ixs / sizeof ixs[0]; k++)
        HXREQUIRE_EQ_INT(hxq_index_create(d, "c", ixs[k]), HXQ_OK);
    for (k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        const char *got = rows_of(d, cases[k].q, plan);
        HXCHECK(got[0] != '<');
        HXCHECK_EQ_STR(got, rows_of(p, cases[k].q, NULL));
        if (strcmp(plan, cases[k].plan) != 0)
            hxtests_note("%s", cases[k].q);
        HXCHECK_EQ_STR(plan, cases[k].plan);
        if (strstr(plan, " covered")) {
            if ((int)read_docs != cases[k].docs && !strstr(plan, "mode 5"))
                hxtests_note("%s: %d documents", cases[k].q, (int)read_docs);
            HXCHECK(strstr(plan, "mode 5") || (int)read_docs == cases[k].docs);
            HXCHECK(strstr(plan, "mode 5") || read_keys > 0 || read_docs > 0);
        }
    }
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(p), HXQ_OK);
    hxq_close(db);
    hxq_close(db2);
}

/* Two cursors of one query, a covered one's rows made between the other's:
 * what one computes from is not the other's. */
HXTEST(covered_cursors_side_by_side)
{
    hxq_db *db = open_ram9();
    hxq_docs *d = docs_of(db);
    hxq_query *q = NULL;
    hxq_cursor *c[2] = { NULL, NULL };
    static const char text[] = "group by a select sum(b) as t, count(w) as n";
    const void *id, *doc[2];
    uint32_t idlen;
    size_t len[2];
    int i, n = 0;
    covered_docs(d);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "a, b, w"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_parse(d, text, strlen(text), &q, NULL, NULL), HXQ_OK);
    for (i = 0; i < 2; i++) {
        HXREQUIRE_EQ_INT(hxq_query_open(d, "c", q, &c[i]), HXQ_OK);
        HXCHECK(hxq__cursor_covered(c[i], NULL, NULL));
    }
    for (;; n++) {
        hxq_status s = hxq_cursor_next(c[0], &id, &idlen, &doc[0], &len[0]);
        HXCHECK_EQ_INT(hxq_cursor_next(c[1], &id, &idlen, &doc[1], &len[1]), s);
        if (s != HXQ_OK)
            break;
        HXCHECK(len[0] == len[1] && memcmp(doc[0], doc[1], len[0]) == 0);
    }
    HXCHECK_EQ_INT(n, 7);
    hxq_cursor_close(c[0]);
    hxq_cursor_close(c[1]);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* With a clock no query is covered: an expired document's entry stays. */
HXTEST(a_clock_covers_nothing)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d;
    char plan[200];
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.clock = agg_clock;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    d = docs_of(db);
    putj(d, "c", "1", "{\"a\":1}");
    HXREQUIRE_EQ_INT(hxq_doc_put_json_expiring(d, "c", "2", 1, "{\"a\":5}", 7, 5, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "a"), HXQ_OK);
    HXCHECK_EQ_STR(rows_of(d, "select sum(a), count(*)", plan),
                   " {\"sum(a)\":1,\"count(*)\":1};");
    HXCHECK_EQ_STR(plan, "scan");
    HXCHECK_EQ_STR(rows_of(d, "a > 0 select sum(a)", plan), " {\"sum(a)\":1};");
    HXCHECK_EQ_STR(plan, "a mode 3 ranges 1");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* Explain text's plan as JSON (sn: at that snapshot). */
static const char *explain_text(hxq_docs *d, hxq_dsnap *sn, const char *coll, const char *text)
{
    hxq_query *q = NULL;
    const char *e;
    HXREQUIRE_EQ_INT(hxq_query_parse(d, text, strlen(text), &q, NULL, NULL), HXQ_OK);
    e = explained(d, sn, coll, q);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    return e;
}

HXTEST(explain_says_why)
{
    hxq_db *db = open_ram12(), *db2 = open_ram();
    hxq_docs *d = docs_of(db), *other = docs_of(db2);
    hxq_dsnap *sn = NULL;
    hxq_stats st[2];
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    uint32_t flags;
    void *doc = &db;
    size_t len = 7;
    int i;
    for (i = 0; i < 10; i++) {
        char id[8], j[80];
        sprintf(id, "%d", i);
        sprintf(j, "{\"a\":%d,\"b\":%d,\"st\":\"%s\"}", i % 3, i, i % 2 ? "open" : "done");
        putj(d, "c", id, j);
    }
    HXCHECK_EQ_STR(explain_text(d, NULL, "c", "a = 1"),
                   "{\"read\":\"collection\",\"order\":\"none\",\"indexes\":[],\"documents\":10}");
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "a"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "a, b"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "b where st = \"open\""), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "st"), HXQ_OK);
    /* nothing is built, nor written */
    memset(st, 0, sizeof st);
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st[0]), HXQ_OK);
    HXCHECK_EQ_STR(explain_text(d, NULL, "c", "a = 1 and b > 3 order by b"),
                   "{\"read\":\"index\",\"index\":\"a, b\",\"order\":\"index\",\"ranges\":1,"
                   "\"covered\":false,\"indexes\":["
                   "{\"why\":\"a better one was found\",\"built\":false,\"index\":\"a\"},"
                   "{\"why\":\"used\",\"built\":false,\"index\":\"a, b\"},"
                   "{\"why\":\"the filter does not imply its own\",\"built\":false,"
                   "\"index\":\"b where st = \\\"open\\\"\"},"
                   "{\"why\":\"no condition on its first part\",\"built\":false,"
                   "\"index\":\"st\"}],\"documents\":10}");
    HXCHECK_EQ_STR(explain_text(d, NULL, "c", "select count(*)"),
                   "{\"read\":\"count\",\"order\":\"none\",\"indexes\":["
                   "{\"why\":\"nothing is read\",\"built\":false,\"index\":\"a\"},"
                   "{\"why\":\"nothing is read\",\"built\":false,\"index\":\"a, b\"},"
                   "{\"why\":\"nothing is read\",\"built\":false,"
                   "\"index\":\"b where st = \\\"open\\\"\"},"
                   "{\"why\":\"nothing is read\",\"built\":false,\"index\":\"st\"}],"
                   "\"documents\":10}");
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st[1]), HXQ_OK);
    HXCHECK(memcmp(&st[0], &st[1], sizeof st[0]) == 0);
    for (i = 0; hxq_index_state(d, "c", (uint32_t)i, &flags, NULL) == HXQ_OK; i++)
        HXCHECK(!(flags & HXQ_INDEX_BUILT));
    HXCHECK_EQ_INT(i, 4);
    /* a snapshot builds none; what it can use, it says */
    HXREQUIRE_EQ_INT(hxq_docs_snapshot(d, &sn), HXQ_OK);
    HXCHECK_EQ_STR(plan_field(explain_text(d, sn, "c", "a = 1"), "read"), "collection");
    HXCHECK(strstr(explain_text(d, sn, "c", "a = 1"),
                   "\"why\":\"not built (a snapshot builds none)\"") != NULL);
    HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
    putj(d, "c", "x", "{\"a\":1}");
    HXCHECK_EQ_STR(plan_field(explain_text(d, sn, "c", "a = 1"), "index"), "a");
    HXCHECK_EQ_STR(plan_field(explain_text(d, sn, "c", "a = 1"), "documents"), "10");
    HXCHECK_EQ_STR(plan_field(explain_text(d, sn, "c", "a = 1 order by b"), "order"), "sort");
    HXREQUIRE_EQ_INT(hxq_coll_drop(d, "c"), HXQ_OK); /* gone now, not there */
    HXCHECK_EQ_STR(explain_text(d, sn, "c", "a = 1"),
                   "{\"read\":\"collection\",\"order\":\"none\",\"indexes\":[],\"documents\":10}");
    HXCHECK_EQ_STR(explain_text(d, NULL, "c", "a = 1"), "<not found>");
    HXCHECK_EQ_INT(hxq_dsnap_close(sn), HXQ_OK);
    /* aggregates */
    for (i = 0; i < 6; i++) {
        char id[8], j[80];
        sprintf(id, "%d", i);
        sprintf(j, "{\"a\":%d,\"b\":%d}", i % 3, i);
        putj(d, "c", id, j);
    }
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "a"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "a, b"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
    HXCHECK_EQ_STR(explain_text(d, NULL, "c", "group by a select sum(b)"),
                   "{\"read\":\"index\",\"rows\":\"runs\",\"index\":\"a, b\",\"order\":\"index\","
                   "\"ranges\":1,\"covered\":true,\"entries\":6,\"indexes\":["
                   "{\"why\":\"a better one was found\",\"built\":true,\"index\":\"a\"},"
                   "{\"why\":\"used\",\"built\":true,\"index\":\"a, b\"}],\"documents\":6}");
    HXCHECK_EQ_STR(plan_field(explain_text(d, NULL, "c", "select max(a)"), "rows"), "end");
    HXCHECK_EQ_STR(plan_field(explain_text(d, NULL, "c", "select sum(a)"), "rows"), "all");
    HXCHECK_EQ_STR(plan_field(explain_text(d, NULL, "c", "group by b select sum(a)"), "order"),
                   "sort");
    HXCHECK_EQ_STR(plan_field(explain_text(d, NULL, "c", "a in [1, 2] and b = 1"), "ranges"), "2");
    HXCHECK_EQ_STR(plan_field(explain_text(d, NULL, "c", "a = 1 and a < 0"), "read"), "index");
    /* an update: the search for its matches; NULL: every document */
    HXCHECK_EQ_STR(plan_field(explain_text(d, NULL, "c", "set b = 1 where a = 2"), "index"), "a");
    HXCHECK_EQ_STR(plan_field(explained(d, NULL, "c", NULL), "read"), "collection");
    /* refused as an open is */
    HXREQUIRE_EQ_INT(hxq_query_parse(d, "a = ?1", 6, &q, NULL, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_explain(d, "c", q, &doc, &len), HXQ_E_INVALID);
    HXCHECK(doc == NULL && len == 0);
    HXREQUIRE_EQ_INT(hxq_query_bind(q, 1, hxq_v_int(1)), HXQ_OK);
    HXCHECK_EQ_STR(plan_field(explained(d, NULL, "c", q), "index"), "a");
    HXCHECK_EQ_INT(hxq_query_explain(d, "nope", q, &doc, &len), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_query_explain(d, "c", q, NULL, &len), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_explain(d, "c", q, &doc, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_explain(NULL, "c", q, &doc, &len), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_explain(other, "c", q, &doc, &len), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_dsnap_query_explain(NULL, "c", q, &doc, &len), HXQ_E_INVALID);
    /* with a cursor of it open too */
    HXREQUIRE_EQ_INT(hxq_query_open(d, "c", q, &cur), HXQ_OK);
    HXCHECK_EQ_STR(plan_field(explained(d, NULL, "c", q), "index"), "a");
    hxq_cursor_close(cur);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK); /* an update that may not have a group */
    hxq_query_unset(q, "a");
    hxq_query_group(q, "b");
    HXCHECK_EQ_INT(hxq_query_explain(d, "c", q, &doc, &len), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(other), HXQ_OK);
    hxq_close(db);
    hxq_close(db2);
}

/* Every allocation of a covered query (its keys' values, and the documents
 * they do not say) and of explaining it, failing: the status, no leak, and
 * the same rows and plan when tried again. */
HXTEST(allocation_failure_covered_and_explained)
{
    static const char *const qs[] = {
        "a > 1 group by b select sum(a) as t, count(distinct w) as n, max(w) as m order by t",
        "group by a select sum(b) as t, min(w) as m",
        "a = 2 select max(b)",
    };
    static char want[3][2048], plan[3][2048];
    size_t k;
    long fail = -1;
    int once = 0, points = 0;
    for (;;) {
        counting c;
        hxq_allocator al = counting_allocator(&c, -1);
        hxq_options o;
        hxq_db *db = NULL;
        hxq_docs *d = NULL;
        int nomem = 0;
        hxq_options_init(&o);
        o.flags = HXQ_OPEN_RAM | HXQ_OPEN_COMPOUND_INDEXES;
        o.alloc = &al;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
        d = docs_of(db);
        covered_docs(d);
        HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "a, b, w"), HXQ_OK);
        c.calls = 0;
        c.fail_after = fail;
        c.fail_once = once;
        for (k = 0; k < 3; k++) {
            hxq_query *q = NULL;
            hxq_cursor *cur = NULL;
            char out[2048];
            const void *id, *doc;
            void *e = NULL;
            char *j = NULL;
            uint32_t idlen;
            size_t len, at = 0;
            hxq_status s;
            c.paused = 1;
            HXREQUIRE_EQ_INT(hxq_query_parse(d, qs[k], strlen(qs[k]), &q, NULL, NULL), HXQ_OK);
            c.paused = 0;
            s = hxq_query_explain(d, "c", q, &e, &len);
            if (s == HXQ_E_NOMEM) {
                HXCHECK(e == NULL);
                nomem++;
                c.paused = 1;
                s = hxq_query_explain(d, "c", q, &e, &len);
                c.paused = 0;
            }
            HXREQUIRE_EQ_INT(s, HXQ_OK);
            c.paused = 1;
            HXREQUIRE_EQ_INT(hxq_doc_json(d, e, len, &j, NULL), HXQ_OK);
            c.paused = 0;
            /* (whether it is built, and its entries, change along) */
            snprintf(out, sizeof out, "%s %s %s", plan_field(j, "index"), plan_field(j, "covered"),
                     plan_field(j, "rows"));
            if (fail < 0)
                strcpy(plan[k], out);
            HXCHECK_EQ_STR(out, plan[k]);
            hxq_doc_free(d, j);
            hxq_doc_free(d, e);
            s = hxq_query_open(d, "c", q, &cur);
            if (s == HXQ_E_NOMEM) {
                HXCHECK(cur == NULL);
                nomem++;
                c.paused = 1;
                s = hxq_query_open(d, "c", q, &cur);
                c.paused = 0;
            }
            HXREQUIRE_EQ_INT(s, HXQ_OK);
            HXCHECK(hxq__cursor_covered(cur, NULL, NULL));
            for (out[0] = 0;;) {
                size_t i;
                s = hxq_cursor_next(cur, &id, &idlen, &doc, &len);
                if (s == HXQ_E_NOMEM) {
                    nomem++;
                    c.paused = 1;
                    s = hxq_cursor_next(cur, &id, &idlen, &doc, &len);
                    c.paused = 0;
                }
                if (s != HXQ_OK)
                    break;
                HXREQUIRE(at + 2 * len + 2 < sizeof out);
                for (i = 0; i < len; i++)
                    at += (size_t)sprintf(out + at, "%02x", ((const uint8_t *)doc)[i]);
                at += (size_t)sprintf(out + at, ";");
            }
            HXCHECK_EQ_INT(s, HXQ_NOT_FOUND);
            if (fail < 0)
                strcpy(want[k], out);
            HXCHECK_EQ_STR(out, want[k]);
            hxq_cursor_close(cur);
            HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
        }
        HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
        hxq_close(db);
        HXCHECK_EQ_INT(c.live, 0);
        HXCHECK_EQ_UINT(c.bytes, 0);
        HXCHECK(c.failures == 0 || nomem > 0);
        if (fail >= 0 && c.failures == 0) {
            if (once++)
                break;
            fail = -1;
        } else {
            points++;
        }
        fail++;
    }
    hxtests_note("%d allocation points", points);
    HXCHECK(points > 100);
}

HXTESTS_MAIN()
