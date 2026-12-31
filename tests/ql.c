/*
 * ql: the query language (hxq_ql.c): every grammar rule against known
 * results, literals, parameters, keywords and blanks, every error with
 * its position and message, updates (their grammar, and the filters on
 * fields named as their words), random bytes and random token soup parsed
 * without a crash or a leak, and allocation failure at every step. (That
 * text and builder forms agree on random queries is checked in query.c.)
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

static char result[8192];

/* Run q: the ids "a,b,c" (sorted here when `sort`), or "<status>". */
static const char *run(hxq_docs *d, const char *coll, hxq_query *q, int sort)
{
    hxq_cursor *cur = NULL;
    const void *id;
    uint32_t idlen;
    char *ids[512];
    size_t n = 0, i, at = 0;
    hxq_status s = hxq_query_open(d, coll, q, &cur);
    result[0] = 0;
    if (s != HXQ_OK) {
        snprintf(result, sizeof result, "<%s>", hxq_status_str(s));
        return result;
    }
    while ((s = hxq_cursor_next(cur, &id, &idlen, NULL, NULL)) == HXQ_OK && n < 512) {
        ids[n] = (char *)malloc(idlen + 1);
        memcpy(ids[n], id, idlen);
        ids[n++][idlen] = 0;
    }
    hxq_cursor_close(cur);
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

/* Parse text and run it: the result (sorted unless the text orders it),
 * or "syntax error at N: message". */
static const char *ql(hxq_docs *d, const char *coll, const char *text)
{
    hxq_query *q = NULL;
    size_t at = 99999;
    const char *msg = "?";
    hxq_status s = hxq_query_parse(d, text, strlen(text), &q, &at, &msg);
    if (s == HXQ_E_SYNTAX) {
        HXCHECK(q == NULL);
        snprintf(result, sizeof result, "syntax error at %zu: %s", at, msg);
        return result;
    }
    if (s != HXQ_OK) {
        snprintf(result, sizeof result, "<%s>", hxq_status_str(s));
        return result;
    }
    run(d, coll, q, strstr(text, "order") == NULL && strstr(text, "ORDER") == NULL);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    return result;
}

static void class_docs(hxq_docs *d)
{
    putj(d, "t", "i1", "{\"x\":1}");
    putj(d, "t", "f1", "{\"x\":1.0}");
    putj(d, "t", "f15", "{\"x\":1.5}");
    putj(d, "t", "s1", "{\"x\":\"1\"}");
    putj(d, "t", "tr", "{\"x\":true}");
    putj(d, "t", "fa", "{\"x\":false}");
    putj(d, "t", "nu", "{\"x\":null}");
    putj(d, "t", "ar", "{\"x\":[1]}");
    putj(d, "t", "mp", "{\"x\":{\"a\":1}}");
    putj(d, "t", "no", "{\"y\":1,\"order\":2,\"odd.name\":3,\"\xc3\xa9t\xc3\xa9\":4}");
    puthex(d, "t", "by", "a1 61 78 41 31"); /* {"x": h'31'} */
}

#define ALL "ar,by,f1,f15,fa,i1,mp,no,nu,s1,tr"

/* ---- the grammar ---------------------------------------------------------------------- */

HXTEST(comparisons_and_values)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    class_docs(d);

    HXCHECK_EQ_STR(ql(d, "t", ""), ALL);
    HXCHECK_EQ_STR(ql(d, "t", "  \t\r\n "), ALL);
    HXCHECK_EQ_STR(ql(d, "t", "x = 1"), "f1,i1");
    HXCHECK_EQ_STR(ql(d, "t", "x=1"), "f1,i1");
    HXCHECK_EQ_STR(ql(d, "t", "x != 1"), "ar,by,f15,fa,mp,no,nu,s1,tr");
    HXCHECK_EQ_STR(ql(d, "t", "x < 1.5"), "f1,i1");
    HXCHECK_EQ_STR(ql(d, "t", "x <= 1.5"), "f1,f15,i1");
    HXCHECK_EQ_STR(ql(d, "t", "x > 1"), "f15");
    HXCHECK_EQ_STR(ql(d, "t", "x>=1"), "f1,f15,i1");
    HXCHECK_EQ_STR(ql(d, "t", "x>-100"), "f1,f15,i1");
    HXCHECK_EQ_STR(ql(d, "t", "x = 1e0"), "f1,i1");
    HXCHECK_EQ_STR(ql(d, "t", "x = 15E-1"), "f15");
    HXCHECK_EQ_STR(ql(d, "t", "x = \"1\""), "s1");
    HXCHECK_EQ_STR(ql(d, "t", "x = \"\\u0031\""), "s1");
    HXCHECK_EQ_STR(ql(d, "t", "x = h\"31\""), "by");
    HXCHECK_EQ_STR(ql(d, "t", "x >= H\"\""), "by");
    HXCHECK_EQ_STR(ql(d, "t", "x = true"), "tr");
    HXCHECK_EQ_STR(ql(d, "t", "x = FALSE"), "fa");
    HXCHECK_EQ_STR(ql(d, "t", "x = Null"), "nu");
    HXCHECK_EQ_STR(ql(d, "t", "x < inf"), "f1,f15,i1");
    HXCHECK_EQ_STR(ql(d, "t", "x > -inf"), "f1,f15,i1");
    HXCHECK_EQ_STR(ql(d, "t", "x < nan"), "f1,f15,i1");
    HXCHECK_EQ_STR(ql(d, "t", "x = [1]"), "syntax error at 4: expected a value");
    /* paths */
    HXCHECK_EQ_STR(ql(d, "t", "x.a = 1"), "mp");
    HXCHECK_EQ_STR(ql(d, "t", "x[0] = 1"), "ar");
    HXCHECK_EQ_STR(ql(d, "t", "\"order\" = 2"), "no");
    HXCHECK_EQ_STR(ql(d, "t", "\"odd.name\" = 3"), "no");
    HXCHECK_EQ_STR(ql(d, "t", "\xc3\xa9t\xc3\xa9 = 4"), "no");
    HXCHECK_EQ_STR(ql(d, "t", "null = 1"), "");      /* value words name fields */
    HXCHECK_EQ_STR(ql(d, "t", "y-z = 1"), "");       /* '-' is a name byte */
    HXCHECK_EQ_STR(ql(d, "t", "y = -1"), "");
    HXCHECK_EQ_STR(ql(d, "t", "y=1"), "no");

    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

HXTEST(numbers_as_json_reads_them)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    puthex(d, "n", "big", "a1 61 78 1b 00 20 00 00 00 00 00 01");   /* 2^53 + 1 */
    puthex(d, "n", "bigf", "a1 61 78 fa 5a 00 00 00");              /* 2^53 float */
    puthex(d, "n", "umax", "a1 61 78 1b ff ff ff ff ff ff ff ff");
    puthex(d, "n", "two64", "a1 61 78 fa 5f 80 00 00");
    puthex(d, "n", "imin", "a1 61 78 3b 7f ff ff ff ff ff ff ff");
    puthex(d, "n", "nan", "a1 61 78 f9 7e 00");
    puthex(d, "n", "inf", "a1 61 78 f9 7c 00");
    puthex(d, "n", "ninf", "a1 61 78 f9 fc 00");
    puthex(d, "n", "nz", "a1 61 78 f9 80 00");

    HXCHECK_EQ_STR(ql(d, "n", "x = 9007199254740993"), "big");
    HXCHECK_EQ_STR(ql(d, "n", "x = 9007199254740993.0"), "bigf"); /* a double: 2^53 */
    HXCHECK_EQ_STR(ql(d, "n", "x = 18446744073709551615"), "umax");
    HXCHECK_EQ_STR(ql(d, "n", "x = 18446744073709551616"), "two64"); /* past uint64 */
    HXCHECK_EQ_STR(ql(d, "n", "x = -9223372036854775808"), "imin");
    HXCHECK_EQ_STR(ql(d, "n", "x < -9223372036854775808"), "ninf");
    HXCHECK_EQ_STR(ql(d, "n", "x = nan"), "nan");
    HXCHECK_EQ_STR(ql(d, "n", "x = inf"), "inf");
    HXCHECK_EQ_STR(ql(d, "n", "x = -inf"), "ninf");
    HXCHECK_EQ_STR(ql(d, "n", "x = 0"), "nz");
    HXCHECK_EQ_STR(ql(d, "n", "x = -0"), "nz");
    HXCHECK_EQ_STR(ql(d, "n", "x = -0.0"), "nz");
    HXCHECK_EQ_STR(ql(d, "n", "x = 1e400"), "syntax error at 4: bad number");

    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

HXTEST(logic_precedence_and_keywords)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    static char deep[8192];
    int i, at;
    class_docs(d);

    HXCHECK_EQ_STR(ql(d, "t", "x = true or x = 1 and x = 1.0"), "f1,i1,tr");
    HXCHECK_EQ_STR(ql(d, "t", "(x = true or x = 1) and x = 1.0"), "f1,i1");
    HXCHECK_EQ_STR(ql(d, "t", "x = true OR x=1 AnD x=1.0"), "f1,i1,tr");
    HXCHECK_EQ_STR(ql(d, "t", "not x = 1"), "ar,by,f15,fa,mp,no,nu,s1,tr");
    HXCHECK_EQ_STR(ql(d, "t", "not not x = 1"), "f1,i1");
    HXCHECK_EQ_STR(ql(d, "t", "NOT(x = 1) and exists(x)"), "ar,by,f15,fa,mp,nu,s1,tr");
    HXCHECK_EQ_STR(ql(d, "t", "not x = 1 and not x = true"), "ar,by,f15,fa,mp,no,nu,s1");
    HXCHECK_EQ_STR(ql(d, "t", "x=true or(x>1)"), "f15,tr");
    HXCHECK_EQ_STR(ql(d, "t", "((((x = null))))"), "nu");
    HXCHECK_EQ_STR(ql(d, "t", "exists(x.a)"), "mp");
    HXCHECK_EQ_STR(ql(d, "t", "exists ( x[0] )"), "ar");
    HXCHECK_EQ_STR(ql(d, "t", "not exists(x)"), "no");
    HXCHECK_EQ_STR(ql(d, "t", "x in [1, \"1\", null]"), "f1,i1,nu,s1");
    HXCHECK_EQ_STR(ql(d, "t", "x in[1]"), "f1,i1");
    HXCHECK_EQ_STR(ql(d, "t", "x IN [ ]"), "");
    HXCHECK_EQ_STR(ql(d, "t", "not x in []"), ALL);
    /* keywords need a boundary: these are field names */
    HXCHECK_EQ_STR(ql(d, "t", "nota = 1 or orx = 1 or andy = 1"), "");
    HXCHECK_EQ_STR(ql(d, "t", "x = 1or x = 2"), "syntax error at 5: bad number");

    /* 64 levels of brackets or nots are fine, 65 are too deep */
    for (i = 0; i < 64; i++)
        deep[i] = '(';
    strcpy(deep + 64, "x = 1");
    for (i = 0; i < 64; i++)
        strcat(deep, ")");
    HXCHECK_EQ_STR(ql(d, "t", deep), "f1,i1");
    memmove(deep + 1, deep, strlen(deep) + 1);
    strcat(deep, ")");
    HXCHECK_EQ_STR(ql(d, "t", deep), "syntax error at 64: nested too deep");
    /* a comparison is a level of the tree, and each not one more: 63 nots
     * make 64; the not that makes 65 is the outermost */
    for (at = 0, i = 0; i < 63; i++)
        at += snprintf(deep + at, sizeof deep - at, "not ");
    snprintf(deep + at, sizeof deep - at, "x = 1");
    HXCHECK_EQ_STR(ql(d, "t", deep), "ar,by,f15,fa,mp,no,nu,s1,tr");
    memmove(deep + 4, deep, strlen(deep) + 1);
    memcpy(deep, "not ", 4);
    HXCHECK_EQ_STR(ql(d, "t", deep), "syntax error at 0: nested too deep");
    /* the parser stops a long run of nots before it builds anything */
    for (at = 0, i = 0; i < 1000; i++)
        at += snprintf(deep + at, sizeof deep - at, "not ");
    snprintf(deep + at, sizeof deep - at, "x = 1");
    HXCHECK_EQ_STR(ql(d, "t", deep), "syntax error at 256: nested too deep");
    /* alternating and / or in brackets: each level counts in the tree too */
    for (at = 0, i = 0; i < 70; i++)
        at += snprintf(deep + at, sizeof deep - at, "(x = %d %s ", i, i % 2 ? "and" : "or");
    at += snprintf(deep + at, sizeof deep - at, "x = 1");
    for (i = 0; i < 70; i++)
        at += snprintf(deep + at, sizeof deep - at, ")");
    HXCHECK(strstr(ql(d, "t", deep), "nested too deep") != NULL);
    /* long flat chains are not deep */
    for (at = 0, i = 0; i < 100; i++)
        at += snprintf(deep + at, sizeof deep - at, "%sx != %d", i ? " and " : "", i + 2);
    HXCHECK_EQ_STR(ql(d, "t", deep), ALL);

    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

HXTEST(order_limit_offset_clauses)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    putj(d, "o", "a", "{\"n\":3,\"s\":\"x\"}");
    putj(d, "o", "b", "{\"n\":1,\"s\":\"y\"}");
    putj(d, "o", "c", "{\"n\":2.5,\"s\":\"x\"}");
    putj(d, "o", "d", "{\"s\":\"y\"}");
    putj(d, "o", "e", "{\"n\":\"text\",\"s\":\"x\"}");
    putj(d, "o", "j", "{\"n\":1.0,\"s\":\"x\"}");

    HXCHECK_EQ_STR(ql(d, "o", "order by n"), "d,b,j,c,a,e");
    HXCHECK_EQ_STR(ql(d, "o", "order by n asc"), "d,b,j,c,a,e");
    HXCHECK_EQ_STR(ql(d, "o", "ORDER BY n DESC"), "e,a,c,b,j,d");
    HXCHECK_EQ_STR(ql(d, "o", "order by s, n desc"), "e,a,c,j,b,d");
    HXCHECK_EQ_STR(ql(d, "o", "order by s asc,n desc limit 2 offset 3"), "j,b");
    HXCHECK_EQ_STR(ql(d, "o", "offset 3 limit 2 order by s asc, n desc"), "j,b");
    HXCHECK_EQ_STR(ql(d, "o", "exists(n) order by n desc limit 3"), "e,a,c");
    HXCHECK_EQ_STR(ql(d, "o", "n > 1 order by n limit 0"), "");
    HXCHECK_EQ_STR(ql(d, "o", "s = \"x\" order by n offset 18446744073709551615"), "");
    HXCHECK_EQ_STR(ql(d, "o", "s = \"x\" limit 18446744073709551615 order by n"), "j,c,a,e");
    HXCHECK_EQ_STR(ql(d, "o", "s = \"y\" limit 5"), "b,d");
    HXCHECK_EQ_STR(ql(d, "o", "order by \"n\""), "d,b,j,c,a,e");

    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

HXTEST(parameters)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    hxq_query *q;
    class_docs(d);

    /* ? counts on from the highest so far */
    HXREQUIRE_EQ_INT(hxq_query_parse(d, "x = ? or x in [?, null]", 23, &q, NULL, NULL), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "t", q, 1), "<invalid argument>");
    HXCHECK_EQ_INT(hxq_query_bind(q, 1, hxq_v_bool(1)), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_bind(q, 2, hxq_v_text("1")), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_bind(q, 3, hxq_v_int(1)), HXQ_E_INVALID);
    HXCHECK_EQ_STR(run(d, "t", q, 1), "nu,s1,tr");
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);

    HXREQUIRE_EQ_INT(hxq_query_parse(d, "x = ?3 or x = ? or x = ?3", 25, &q, NULL, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_bind(q, 1, hxq_v_int(1)), HXQ_E_INVALID); /* unused */
    HXCHECK_EQ_INT(hxq_query_bind(q, 3, hxq_v_null()), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "t", q, 1), "<invalid argument>");           /* ?4 */
    HXCHECK_EQ_INT(hxq_query_bind(q, 4, hxq_v_float(1.5)), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "t", q, 1), "f15,nu");
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);

    HXCHECK_EQ_STR(ql(d, "t", "x = ?2147483647"), "<invalid argument>");
    HXCHECK_EQ_STR(ql(d, "t", "x = ?2147483648"), "syntax error at 4: parameter number too large");
    HXCHECK_EQ_STR(ql(d, "t", "x = ?2147483647 or x = ?"),
                   "syntax error at 23: parameter number too large");

    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* ---- aggregates (milestone 49) -------------------------------------------------------------- */

/* Parse text and run it: its rows as JSON, ';' after each; or the error. */
static const char *rows(hxq_docs *d, const char *coll, const char *text)
{
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    size_t at = 99999, len, n = 0;
    const char *msg = "?";
    const void *id, *doc;
    uint32_t idlen;
    hxq_status s = hxq_query_parse(d, text, strlen(text), &q, &at, &msg);
    result[0] = 0;
    if (s == HXQ_E_SYNTAX) {
        snprintf(result, sizeof result, "syntax error at %zu: %s", at, msg);
        return result;
    }
    if (s == HXQ_OK)
        s = hxq_query_open(d, coll, q, &cur);
    while (s == HXQ_OK && (s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
        char *json = NULL;
        HXREQUIRE_EQ_INT(hxq_doc_json(d, doc, len, &json, NULL), HXQ_OK);
        n += (size_t)snprintf(result + n, sizeof result - n, "%s;", json);
        hxq_doc_free(d, json);
    }
    if (cur)
        hxq_cursor_close(cur);
    if (s != HXQ_NOT_FOUND)
        snprintf(result, sizeof result, "<%s>", hxq_status_str(s));
    hxq_query_free(q);
    return result;
}

HXTEST(aggregate_clauses)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    putj(d, "s", "1", "{\"k\": \"a\", \"v\": 1, \"group\": 1, \"count\": 7}");
    putj(d, "s", "2", "{\"k\": \"a\", \"v\": 2.5}");
    putj(d, "s", "3", "{\"k\": \"b\", \"v\": -1, \"select\": 2}");
    putj(d, "s", "4", "{\"k\": \"b\", \"v\": \"text\", \"n\": {\"x\": 1.0}}");
    putj(d, "s", "5", "{\"v\": null, \"n\": {\"x\": 1}}");
    /* one row over the whole match, also over nothing */
    HXCHECK_EQ_STR(rows(d, "s", "select count(*), count(v), sum(v), avg(v), min(v), max(v)"),
                   "{\"avg(v)\":0.8333333333333334,\"max(v)\":\"text\",\"min(v)\":null,"
                   "\"sum(v)\":2.5,\"count(*)\":5,\"count(v)\":5};");
    HXCHECK_EQ_STR(rows(d, "s", "k = \"zzz\" select count(*), sum(v), avg(v), max(v)"),
                   "{\"avg(v)\":null,\"max(v)\":null,\"sum(v)\":0,\"count(*)\":0};");
    /* groups, missing a group of its own (first), 1 and 1.0 one group */
    HXCHECK_EQ_STR(rows(d, "s", "group by k select count(*)"),
                   "{\"count(*)\":1};{\"k\":\"a\",\"count(*)\":2};{\"k\":\"b\",\"count(*)\":2};");
    HXCHECK_EQ_STR(rows(d, "s", "group by n.x"), "{};{\"n.x\":1};");
    HXCHECK_EQ_STR(rows(d, "s", "group by k, n.x select sum(v) as t"),
                   "{\"t\":0,\"n.x\":1};{\"k\":\"a\",\"t\":3.5};{\"k\":\"b\",\"t\":-1};"
                   "{\"k\":\"b\",\"t\":0,\"n.x\":1};"); /* (no numbers: 0) */
    HXCHECK_EQ_STR(rows(d, "s", "group by k, n.x select sum(v) as t"),
                   rows(d, "s", "select sum(v) as t group by k, n.x")); /* any order */
    /* no group without matches */
    HXCHECK_EQ_STR(rows(d, "s", "k = \"zzz\" group by k select count(*)"), "");
    /* order, limit, offset on the rows; names: as, quoted, case */
    HXCHECK_EQ_STR(rows(d, "s", "exists(k) group by k select SUM(v) AS t ORDER BY t DESC"),
                   "{\"k\":\"a\",\"t\":3.5};{\"k\":\"b\",\"t\":-1};");
    HXCHECK_EQ_STR(rows(d, "s", "group by k select count(*) order by \"count(*)\" desc, k "
                                "limit 1 offset 1"),
                   "{\"k\":\"b\",\"count(*)\":2};");
    HXCHECK_EQ_STR(rows(d, "s", "group by k select max(v) as \"the max\" order by \"the max\""),
                   "{\"the max\":null};{\"k\":\"a\",\"the max\":2.5};"
                   "{\"k\":\"b\",\"the max\":\"text\"};");
    HXCHECK_EQ_STR(rows(d, "s", "group by n.x order by n.x desc"), "{\"n.x\":1};{};");
    HXCHECK_EQ_STR(rows(d, "s", "group by n.x order by \"n\".x desc"), "{\"n.x\":1};{};");
    /* the words stay names elsewhere */
    HXCHECK_EQ_STR(ql(d, "s", "group = 1 or select = 2 or count = 7"), "1,3");
    HXCHECK_EQ_STR(rows(d, "s", "group = 1 select count(*) as as"), "{\"as\":1};");
    HXCHECK_EQ_STR(rows(d, "s", "select > 1 group by group select count(count)"),
                   "{\"count(count)\":0};");
    HXCHECK_EQ_STR(rows(d, "s", "select count(*) as n group by select"),
                   "{\"n\":4};{\"n\":1,\"select\":2};");
    HXCHECK_EQ_STR(rows(d, "s", "select count(*) as select group by select"),
                   "syntax error at 35: name used twice");
    HXCHECK_EQ_STR(rows(d, "s", "count (*) = 1"), "syntax error at 0: no such function");
    /* the builders: the same; names refused */
    {
        hxq_query *q = NULL;
        HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_group(q, "k"), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_group(q, "k"), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_group(q, "a..b"), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_group(q, NULL), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_agg(q, HXQ_AGG_SUM, NULL, NULL), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_agg(q, (hxq_agg)9, "v", NULL), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_agg(q, HXQ_AGG_SUM, "v", "k"), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_agg(q, HXQ_AGG_SUM, "v", ""), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_agg(q, HXQ_AGG_SUM, "v", "\xff"), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_agg(q, HXQ_AGG_SUM, "v", NULL), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_agg(q, HXQ_AGG_SUM, "v", NULL), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_agg(q, HXQ_AGG_COUNT, NULL, "n"), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_order(q, "nope", 0), HXQ_OK);
        HXCHECK_EQ_STR(run(d, "s", q, 0), "<invalid argument>");
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_group(q, "k"), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_agg(q, HXQ_AGG_SUM, "v", NULL), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_order(q, "\"sum(v)\"", 1), HXQ_OK);
        {
            hxq_cursor *cur = NULL;
            const void *id = (const void *)q, *doc;
            uint32_t idlen = 9;
            size_t len;
            char *json = NULL;
            HXREQUIRE_EQ_INT(hxq_query_open(d, "s", q, &cur), HXQ_OK);
            HXCHECK_EQ_INT(hxq_query_group(q, "x"), HXQ_E_BUSY); /* while it is open */
            HXCHECK_EQ_INT(hxq_query_agg(q, HXQ_AGG_MIN, "x", NULL), HXQ_E_BUSY);
            HXREQUIRE_EQ_INT(hxq_cursor_next(cur, &id, &idlen, &doc, &len), HXQ_OK);
            HXCHECK(id == NULL && idlen == 0);
            HXREQUIRE_EQ_INT(hxq_doc_json(d, doc, len, &json, NULL), HXQ_OK);
            HXCHECK_EQ_STR(json, "{\"k\":\"a\",\"sum(v)\":3.5}");
            hxq_doc_free(d, json);
            hxq_cursor_close(cur);
        }
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    }
    /* hxq_doc_json refuses what is not a document */
    {
        char *json = (char *)d;
        HXCHECK_EQ_INT(hxq_doc_json(d, "\x01", 1, &json, NULL), HXQ_E_INVALID);
        HXCHECK(json == NULL);
        HXCHECK_EQ_INT(hxq_doc_json(d, "\xa1\x61", 2, &json, NULL), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_doc_json(d, NULL, 0, &json, NULL), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_doc_json(NULL, "\xa0", 1, &json, NULL), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_doc_json(d, "\xa0", 1, &json, NULL), HXQ_OK);
        HXCHECK_EQ_STR(json, "{}");
        hxq_doc_free(d, json);
    }
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* Rows with their ids: "id:json;" each (an aggregate row's id is empty). */
static const char *idrows(hxq_docs *d, const char *coll, const char *text)
{
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    size_t at = 99999, len, n = 0;
    const char *msg = "?";
    const void *id, *doc;
    uint32_t idlen;
    hxq_status s = hxq_query_parse(d, text, strlen(text), &q, &at, &msg);
    result[0] = 0;
    if (s == HXQ_E_SYNTAX) {
        snprintf(result, sizeof result, "syntax error at %zu: %s", at, msg);
        return result;
    }
    if (s == HXQ_OK)
        s = hxq_query_open(d, coll, q, &cur);
    while (s == HXQ_OK && (s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
        char *json = NULL;
        HXREQUIRE_EQ_INT(hxq_doc_json(d, doc, len, &json, NULL), HXQ_OK);
        n += (size_t)snprintf(result + n, sizeof result - n, "%.*s:%s;", (int)idlen,
                              (const char *)id, json);
        hxq_doc_free(d, json);
    }
    if (cur)
        hxq_cursor_close(cur);
    if (s != HXQ_NOT_FOUND)
        snprintf(result, sizeof result, "<%s>", hxq_status_str(s));
    hxq_query_free(q);
    return result;
}

HXTEST(projections_and_having)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    putj(d, "s", "1", "{\"k\": \"a\", \"v\": 1, \"having\": 1, \"select\": 3}");
    putj(d, "s", "2", "{\"k\": \"a\", \"v\": 2.5, \"n\": {\"x\": [1, 2]}}");
    putj(d, "s", "3", "{\"k\": \"b\", \"v\": -1.0}");
    putj(d, "s", "4", "{\"k\": \"b\", \"v\": \"text\", \"n\": {\"x\": 1.0}}");
    putj(d, "s", "5", "{\"v\": null}");
    /* a projection: its query's documents, each a row of its items */
    HXCHECK_EQ_STR(idrows(d, "s", "select k, n.x"),
                   "1:{\"k\":\"a\"};2:{\"k\":\"a\",\"n.x\":[1,2]};3:{\"k\":\"b\"};"
                   "4:{\"k\":\"b\",\"n.x\":1.0};5:{};");
    HXCHECK_EQ_STR(idrows(d, "s", "exists(k) select v as value, k order by v desc limit 2 "
                                  "offset 1"),
                   "2:{\"k\":\"a\",\"value\":2.5};1:{\"k\":\"a\",\"value\":1};");
    HXCHECK_EQ_STR(idrows(d, "s", "select v order by k desc, v"),
                   "3:{\"v\":-1.0};4:{\"v\":\"text\"};1:{\"v\":1};2:{\"v\":2.5};5:{\"v\":null};");
    HXCHECK_EQ_STR(idrows(d, "s", "select \"n\".x, n.x[1] as z where"),
                   "syntax error at 26: expected 'order by', 'group by', 'select', 'having', "
                   "'limit' or 'offset'");
    HXCHECK_EQ_STR(idrows(d, "s", "k = \"zzz\" select k"), "");
    HXCHECK_EQ_STR(idrows(d, "s", "k = \"b\" select k, \"k\", \"k\" as kk"), /* as written */
                   "3:{\"k\":\"b\",\"kk\":\"b\",\"\\\"k\\\"\":\"b\"};"
                   "4:{\"k\":\"b\",\"kk\":\"b\",\"\\\"k\\\"\":\"b\"};");
    /* a group path named by a plain item; order and having by that name */
    HXCHECK_EQ_STR(rows(d, "s", "group by k select k as key, count(*) as n order by key desc"),
                   "{\"n\":2,\"key\":\"b\"};{\"n\":2,\"key\":\"a\"};{\"n\":1};");
    HXCHECK_EQ_STR(rows(d, "s", "select k, sum(v) as t group by k"),
                   "{\"t\":0};{\"k\":\"a\",\"t\":3.5};{\"k\":\"b\",\"t\":-1.0};");
    HXCHECK_EQ_STR(rows(d, "s", "group by k select k as key, count(*) as n having key = \"a\" "
                                "or not exists(k)"),
                   "{\"n\":1};{\"n\":2,\"key\":\"a\"};");
    HXCHECK_EQ_STR(rows(d, "s", "group by \"k\" select k having k = \"b\""), "{\"k\":\"b\"};");
    /* having: before order, offset and limit; the filter rules on rows */
    HXCHECK_EQ_STR(rows(d, "s", "group by k select sum(v) as t having t > 0"),
                   "{\"k\":\"a\",\"t\":3.5};");
    HXCHECK_EQ_STR(rows(d, "s", "group by k select sum(v) as t having t != 0 order by t "
                                "limit 1"),
                   "{\"k\":\"b\",\"t\":-1.0};");
    HXCHECK_EQ_STR(rows(d, "s", "group by k select sum(v) as t having t >= -1 offset 1"),
                   "{\"k\":\"a\",\"t\":3.5};{\"k\":\"b\",\"t\":-1.0};");
    HXCHECK_EQ_STR(rows(d, "s", "group by k having k > 1"), ""); /* (classes differ) */
    HXCHECK_EQ_STR(rows(d, "s", "group by k having k != 1"), "{};{\"k\":\"a\"};{\"k\":\"b\"};");
    HXCHECK_EQ_STR(rows(d, "s", "group by k having not exists(k)"), "{};");
    HXCHECK_EQ_STR(rows(d, "s", "group by k having k in [\"b\", 2]"), "{\"k\":\"b\"};");
    HXCHECK_EQ_STR(rows(d, "s", "select count(*) having \"count(*)\" > 9"), "");
    HXCHECK_EQ_STR(rows(d, "s", "select count(*) as n having n = 5 and (n < 9 or n > 99)"),
                   "{\"n\":5};");
    HXCHECK_EQ_STR(rows(d, "s", "having k = 1 group by k"), /* at the start: a path */
                   "syntax error at 7: expected an operator or 'in'");
    /* count(distinct p) (milestone 52): 1 and -1.0 differ, null is a value */
    HXCHECK_EQ_STR(rows(d, "s", "select count(distinct v), count(DISTINCT  k) as k"),
                   "{\"k\":2,\"count(distinct v)\":5};");
    HXCHECK_EQ_STR(rows(d, "s", "group by k select count(distinct v) as d having d > 1"),
                   "{\"d\":2,\"k\":\"a\"};{\"d\":2,\"k\":\"b\"};");
    HXCHECK_EQ_STR(rows(d, "s", "select count(distinct), count(distinct.x), count(distinct "
                                "distinct)"),
                   "{\"count(distinct)\":0,\"count(distinct.x)\":0,"
                   "\"count(distinct distinct)\":0};"); /* a field called distinct */
    HXCHECK_EQ_STR(rows(d, "s", "distinct = 1 group by k"), "");
    {
        hxq_query *q = NULL;
        HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_agg(q, HXQ_AGG_COUNT_DISTINCT, NULL, NULL), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_agg(q, (hxq_agg)6, "v", NULL), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_agg(q, HXQ_AGG_COUNT_DISTINCT, "v", NULL), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_agg(q, HXQ_AGG_COUNT_DISTINCT, "v", NULL), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_agg(q, HXQ_AGG_COUNT_DISTINCT, "k", "d"), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_order(q, "\"count(distinct v)\"", 0), HXQ_OK);
        {
            hxq_cursor *cur = NULL;
            const void *id, *doc;
            uint32_t idlen;
            size_t len;
            char *json = NULL;
            HXREQUIRE_EQ_INT(hxq_query_open(d, "s", q, &cur), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_cursor_next(cur, &id, &idlen, &doc, &len), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_doc_json(d, doc, len, &json, NULL), HXQ_OK);
            HXCHECK_EQ_STR(json, "{\"d\":2,\"count(distinct v)\":5}");
            hxq_doc_free(d, json);
            hxq_cursor_close(cur);
        }
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    }
    /* the words stay names */
    HXCHECK_EQ_STR(ql(d, "s", "having = 1 or select = 3"), "1");
    HXCHECK_EQ_STR(ql(d, "s", "select.x = 1 or select = 3"), "1");
    HXCHECK_EQ_STR(ql(d, "s", "select in [3]"), "1");
    HXCHECK_EQ_STR(idrows(d, "s", "having = 1 select having, select"),
                   "1:{\"having\":1,\"select\":3};");
    HXCHECK_EQ_STR(rows(d, "s", "group by having having having = 1"), "{\"having\":1};");
    /* parameters in having */
    {
        hxq_query *q = NULL;
        const char *t = "group by k select count(*) as n having n = ?1 and k != ?2";
        HXREQUIRE_EQ_INT(hxq_query_parse(d, t, strlen(t), &q, NULL, NULL), HXQ_OK);
        HXCHECK_EQ_STR(run(d, "s", q, 0), "<invalid argument>"); /* unbound */
        HXCHECK_EQ_INT(hxq_query_bind(q, 1, hxq_v_int(2)), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_bind(q, 2, hxq_v_text("a")), HXQ_OK);
        {
            hxq_cursor *cur = NULL;
            const void *id, *doc;
            uint32_t idlen;
            size_t len;
            char *json = NULL;
            HXREQUIRE_EQ_INT(hxq_query_open(d, "s", q, &cur), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_cursor_next(cur, &id, &idlen, &doc, &len), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_doc_json(d, doc, len, &json, NULL), HXQ_OK);
            HXCHECK_EQ_STR(json, "{\"k\":\"b\",\"n\":2}");
            hxq_doc_free(d, json);
            HXCHECK_EQ_INT(hxq_cursor_next(cur, &id, &idlen, &doc, &len), HXQ_NOT_FOUND);
            hxq_cursor_close(cur);
        }
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    }
    /* the builders: the same rows; what the open refuses */
    {
        hxq_query *q = NULL;
        HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_field(q, NULL, NULL), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_field(q, "a..b", NULL), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_field(q, "k", ""), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_field(q, "k", "\xff"), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_field(q, "v", "value"), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_field(q, "k", NULL), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_exists(q, "k")), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_order(q, "v", 1), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_limit(q, 2), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_offset(q, 1), HXQ_OK);
        HXCHECK_EQ_STR(run(d, "s", q, 0), "2,1");
        HXCHECK_EQ_INT(hxq_query_having(q, hxq_q_exists(q, "k")), HXQ_OK);
        HXCHECK_EQ_STR(run(d, "s", q, 0), "<invalid argument>"); /* not an aggregate query */
        HXCHECK_EQ_INT(hxq_query_having(q, hxq_q_all(q, NULL, 0)), HXQ_OK); /* no leaf */
        HXCHECK_EQ_STR(run(d, "s", q, 0), "<invalid argument>");
        HXCHECK_EQ_INT(hxq_query_having(q, 99), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_having(NULL, 0), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_field(q, "k", "key"), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_agg(q, HXQ_AGG_COUNT, NULL, "n"), HXQ_OK);
        HXCHECK_EQ_STR(run(d, "s", q, 0), "<invalid argument>"); /* k: no group path yet */
        HXCHECK_EQ_INT(hxq_query_group(q, "k"), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_having(q, hxq_q_cmp(q, "key", HXQ_NE, hxq_v_text("b"))),
                       HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_order(q, "n", 0), HXQ_OK);
        {
            hxq_cursor *cur = NULL;
            const void *id, *doc;
            uint32_t idlen;
            size_t len;
            char *json = NULL;
            HXREQUIRE_EQ_INT(hxq_query_open(d, "s", q, &cur), HXQ_OK);
            HXCHECK_EQ_INT(hxq_query_field(q, "x", NULL), HXQ_E_BUSY);
            HXCHECK_EQ_INT(hxq_query_having(q, 0), HXQ_E_BUSY);
            HXREQUIRE_EQ_INT(hxq_cursor_next(cur, &id, &idlen, &doc, &len), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_doc_json(d, doc, len, &json, NULL), HXQ_OK);
            HXCHECK_EQ_STR(json, "{\"n\":1}");
            hxq_doc_free(d, json);
            HXREQUIRE_EQ_INT(hxq_cursor_next(cur, &id, &idlen, &doc, &len), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_doc_json(d, doc, len, &json, NULL), HXQ_OK);
            HXCHECK_EQ_STR(json, "{\"n\":2,\"key\":\"a\"}");
            hxq_doc_free(d, json);
            HXCHECK_EQ_INT(hxq_cursor_next(cur, &id, &idlen, &doc, &len), HXQ_NOT_FOUND);
            hxq_cursor_close(cur);
        }
        HXCHECK_EQ_INT(hxq_query_having(q, hxq_q_cmp(q, "v", HXQ_EQ, hxq_v_int(1))), HXQ_OK);
        HXCHECK_EQ_STR(run(d, "s", q, 0), "<invalid argument>"); /* v: no row field */
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    }
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* ---- array elements (milestone 55) ----------------------------------------------------------- */

HXTEST(array_elements)
{
    static const struct
    {
        const char *q, *want;
    } cases[] = {
        { "tags[*] = \"a\"", "p1" }, /* (a scalar, a nested array: no) */
        { "tags[*] != \"a\"", "p2,p3,p4,p5,p6,p7,p8" }, /* none equal */
        { "not tags[*] = \"a\"", "p2,p3,p4,p5,p6,p7,p8" },
        { "tags[*] = \"b\"", "p1,p2" },
        { "tags[*] in [\"a\", 1]", "p1,p6" },
        { "tags[*] in []", "" },
        { "exists(tags[*])", "p1,p2,p6,p7" }, /* (empty, scalar: none) */
        { "not exists(tags[*])", "p3,p4,p5,p8" },
        { "exists(tags)", "p1,p2,p3,p4,p6,p7" },
        { "tags[*] = null", "p6" },
        { "tags[*] = 1.0", "p6" },
        { "tags[*] > 0", "p6" },
        { "tags[*] >= \"a\" and tags[*] < \"b\"", "p1" },
        { "tags[*][*] = \"a\"", "p7" },
        { "items[*].price > 10", "p1,p2" },
        { "items[*].price > 10 and items[*].sku = \"x\"", "p1" }, /* two elements */
        { "items[*].price < 10 or items[*].sku = \"z\"", "p1,p2" },
        { "exists(items[*].discount)", "p2" },
        { "items[*].sku != \"x\"", "p2,p3,p4,p5,p6,p7,p8" },
        { "m[*][*] = 2", "p6" },
        { "m[*] = 2", "" }, /* (its elements are arrays) */
        { "m[1][*] = 2 and m[*][0] = 0", "p6" },
        { "\"[*]\" = 1", "p8" }, /* a field so named */
        { "tags[0] = \"a\"", "p1" },
        { "tags = \"a\"", "p4" },
        { "tags[*] = \"b\" order by n desc", "p2,p1" },
    };
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    hxq_query *q = NULL;
    size_t k;
    putj(d, "a", "p1", "{\"n\":1,\"tags\":[\"a\",\"b\"],\"items\":[{\"sku\":\"x\",\"price\":5},"
                       "{\"sku\":\"y\",\"price\":20}]}");
    putj(d, "a", "p2", "{\"n\":2,\"tags\":[\"b\"],\"items\":[{\"sku\":\"z\",\"price\":15,"
                       "\"discount\":1}]}");
    putj(d, "a", "p3", "{\"tags\":[],\"items\":[]}");
    putj(d, "a", "p4", "{\"tags\":\"a\",\"items\":{\"sku\":\"x\"}}");
    putj(d, "a", "p5", "{}");
    putj(d, "a", "p6", "{\"m\":[[0,1],[2]],\"tags\":[1,1.0,null]}");
    putj(d, "a", "p7", "{\"tags\":[[\"a\"]]}");
    putj(d, "a", "p8", "{\"[*]\":1}");
    for (k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        if (strcmp(ql(d, "a", cases[k].q), cases[k].want) != 0)
            hxtests_note("for \"%s\"", cases[k].q);
        HXCHECK_EQ_STR(result, cases[k].want);
    }
    HXCHECK_EQ_STR(rows(d, "a", "tags[*] = \"b\" select count(*) as k"), "{\"k\":2};");
    /* the builders: [*] in a filter, nowhere else */
    HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_cmp(q, "tags[*]", HXQ_EQ, hxq_v_text("a"))), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "a", q, 1), "p1");
    HXCHECK_EQ_INT(hxq_query_status(q), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_order(q, "tags[*]", 0), HXQ_OK); /* (refused at the open: */
    HXCHECK_EQ_STR(run(d, "a", q, 1), "<invalid argument>"); /* no rows per element) */
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    /* a quoted "[*]" is a field, wherever a path goes */
    HXCHECK_EQ_STR(ql(d, "a", "exists(\"[*]\") order by \"[*]\" desc"), "p8");
    HXCHECK_EQ_STR(rows(d, "a", "group by \"[*]\" select count(*) having \"[*]\" = 1"),
                   "{\"\\\"[*]\\\"\":1,\"count(*)\":1};");
    /* an index of [*] only from 10.0 (milestone 56); one of an element is
     * not one of each element */
    HXCHECK_EQ_INT(hxq_index_create(d, "a", "tags[*]"), HXQ_E_FORMAT);
    HXCHECK_EQ_INT(hxq_index_create(d, "a", "\"[*]\""), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create(d, "a", "tags[0]"), HXQ_OK);
    HXCHECK_EQ_STR(ql(d, "a", "tags[*] = \"b\""), "p1,p2");
    HXCHECK_EQ_STR(ql(d, "a", "tags[0] = \"b\""), "p2");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* ---- expressions (milestone 57) ------------------------------------------------------------ */

HXTEST(expressions)
{
    static const struct
    {
        const char *q, *want;
    } cases[] = {
        { "a + b = 7", "p1" },
        { "a * b > 10", "p1,p2,p6" },
        { "a - b = -1", "p1" },
        { "a / b = 5", "p2" },
        { "a % 3 = 1", "p2,p4" },            /* (1.0 % 3 too) */
        { "a / b = 5 or a / 0 = 1", "p2" },  /* x / 0: missing */
        { "a / 0 != 1", "p1,p2,p3,p4,p5,p6" },
        { "end > start", "p3" },
        { "start < end", "p3" },
        { "a = b", "" },
        { "a = b - 1", "p1" },
        { "a = 1+2", "p1" },                 /* (no blanks needed) */
        { "a = 2+1.0", "p1" },
        { "a + 0.0 = 9007199254740993", "p6" }, /* exact past 2^53 */
        { "a + 1 > 9007199254740993", "p6" },
        { "a + b * 2 = 11", "p1" },          /* precedence */
        { "(a + b) * 2 = 14", "p1" },
        { "a - b - 1 = -2", "p1" },          /* from the left */
        { "a / b / 2 = 2.5", "p2" },
        { "b * -a = -12", "p1" },            /* - of a value */
        { "b * - a = -12", "p1" },
        { "abs(a - b) < 2", "p1,p4" },
        { "floor(n.x) = 1 and ceil(n.x) = 2 and round(n.x) = 2 and trunc(n.x) = 1", "p1" },
        { "round(-n.x) = -2 and trunc(-n.x) = -1 and floor(-n.x) = -2", "p1" },
        { "length(s) = 3", "p1,p2" },
        { "length(s) = 5", "p3" },           /* code points */
        { "length(t) = 3 or length(n) = 1", "p1" },
        { "length(a) = 1", "p3" },           /* ("x"; numbers have none) */
        { "lower(s) = \"ann\"", "p1" },
        { "upper(s) = \"BOB\"", "p2" },
        { "lower(s) = \"\u00c9cole\"", "p3" }, /* ASCII letters only */
        { "coalesce(c, a) = 3", "p1" },
        { "coalesce(zz, b, a) > 3", "p1" },
        { "coalesce(zz, yy) = 1", "" },
        { "ABS(a) = 3 or Lower(s) = \"bob\"", "p1,p2" },
        { "a % 2 in [0, 1.5]", "p2" },
        { "length(s) in [5]", "p3" },
        { "not a + b = 7", "p2,p3,p4,p5,p6" },
        { "t[*] = a - 1", "p1" },            /* any element */
        { "a = t[*]", "p1" },
        { "t[*] != a - 1", "p2,p3,p4,p5,p6" },
        { "items[*].p > a * 5", "p1" },
        /* where a condition begins, its first operand is read as it was: a path */
        { "-a = -3", "" },                   /* the field "-a" */
        { "coalesce(-a, 0) = -3", "p1" },
        { "0 - a = -3", "" },                /* the field "0" */
        { "1 = 2", "p4" },
        { "null = 1", "p4" },
        { "\"1\" = 2", "p4" },
        { "a-b = 7", "p4" },                 /* one name */
        { "a -b = 8", "p2" },                /* a - b */
        { "(1 + 1) = 2", "" },               /* ("1" a field there too) */
        { "abs (a) = 10", "p2" },
        /* orders */
        { "exists(a) order by a * -1", "p3,p6,p2,p1,p4" }, /* missing first */
        { "exists(s) order by lower(s) desc", "p3,p2,p1" },
        { "exists(a) order by a % 2, a", "p3,p2,p4,p1,p6" },
        { "exists(a) order by a % 2 desc, a desc limit 2", "p6,p1" },
    };
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    hxq_query *q = NULL;
    hxq_qn x, y, k2[2];
    size_t k;
    putj(d, "e", "p1", "{\"a\":3,\"b\":4,\"s\":\"Ann\",\"t\":[1,2,3],\"n\":{\"x\":1.5},"
                       "\"items\":[{\"p\":5,\"q\":2},{\"p\":20,\"q\":1}]}");
    putj(d, "e", "p2", "{\"a\":10,\"b\":2,\"s\":\"bob\",\"t\":\"xy\",\"start\":5,\"end\":3}");
    putj(d, "e", "p3", "{\"a\":\"x\",\"b\":1,\"s\":\"\u00c9COLE\",\"start\":1,\"end\":9}");
    putj(d, "e", "p4", "{\"a\":1.0,\"b\":0,\"null\":1,\"1\":2,\"a-b\":7}");
    putj(d, "e", "p5", "{}");
    putj(d, "e", "p6", "{\"a\":9007199254740993,\"b\":1,\"c\":-9223372036854775808}");
    for (k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        if (strcmp(ql(d, "e", cases[k].q), cases[k].want) != 0)
            hxtests_note("for \"%s\"", cases[k].q);
        HXCHECK_EQ_STR(result, cases[k].want);
    }

    /* the builders say the same */
    HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
    x = hxq_x_arith(q, HXQ_ADD, hxq_x_path(q, "a"), hxq_x_path(q, "b"));
    HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_cmpx(q, x, HXQ_EQ, hxq_x_value(q, hxq_v_int(7)))),
                   HXQ_OK);
    HXCHECK_EQ_STR(run(d, "e", q, 1), "p1");
    /* a path and operands alone: computed at the open, again after a bind */
    y = hxq_x_arith(q, HXQ_MUL, hxq_x_value(q, hxq_v_param(1)), hxq_x_value(q, hxq_v_int(2)));
    HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_cmpx(q, hxq_x_path(q, "a"), HXQ_EQ, y)), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "e", q, 1), "<invalid argument>"); /* (unbound) */
    HXCHECK_EQ_INT(hxq_query_bind(q, 1, hxq_v_int(5)), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "e", q, 1), "p2");
    HXCHECK_EQ_INT(hxq_query_bind(q, 1, hxq_v_float(1.5)), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "e", q, 1), "p1");
    HXCHECK_EQ_INT(hxq_query_bind(q, 1, hxq_v_text("x")), HXQ_OK); /* missing: false */
    HXCHECK_EQ_STR(run(d, "e", q, 1), "");
    /* operands on the left, a path on the right */
    HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_cmpx(q, hxq_x_value(q, hxq_v_int(4)), HXQ_LT,
                                                 hxq_x_path(q, "a"))), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "e", q, 1), "p2,p6");
    k2[0] = hxq_x_path(q, "zz");
    k2[1] = hxq_x_path(q, "b");
    HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_inx(q, hxq_x_fn(q, HXQ_FN_COALESCE, k2, 2),
                                                (hxq_value[]){ hxq_v_int(0), hxq_v_int(4) }, 2)),
                   HXQ_OK);
    HXCHECK_EQ_STR(run(d, "e", q, 1), "p1,p4");
    HXCHECK_EQ_INT(hxq_query_orderx(q, hxq_x_neg(q, hxq_x_path(q, "b")), 0), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "e", q, 0), "p1,p4");
    HXCHECK_EQ_INT(hxq_query_status(q), HXQ_OK);
    /* refused: [*] where several values cannot go, nodes of the wrong kind */
    HXCHECK_EQ_INT(hxq_query_where(q, hxq_x_path(q, "a")), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_orderx(q, hxq_q_exists(q, "a"), 0), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_status(q), HXQ_OK); /* (refused, not kept) */
    { /* [*] in arithmetic: a line's (milestone 64), so in no filter */
        hxq_qn sum = hxq_x_arith(q, HXQ_ADD, hxq_x_path(q, "t[*]"), hxq_x_path(q, "a"));
        hxq_qn c = hxq_q_cmpx(q, hxq_x_neg(q, sum), HXQ_LT, hxq_x_value(q, hxq_v_int(1)));
        HXCHECK(sum >= 0 && c >= 0);
        HXCHECK_EQ_INT(hxq_query_where(q, c), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_not(q, c)), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_inx(q, hxq_x_fn(q, HXQ_FN_ABS, &sum, 1), NULL, 0)),
                       HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_each(q, "t", c), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_status(q), HXQ_OK);
        HXCHECK(hxq_q_elem(q, "t", c) < 0);
    }
    HXCHECK_EQ_INT(hxq_query_status(q), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    {
        static const int bad_kind = 0;
        int i;
        for (i = 0; i < 7; i++) {
            hxq_qn r = HXQ_QN_ERROR;
            HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
            x = hxq_x_path(q, "a");
            y = hxq_q_exists(q, "a");
            switch (i + bad_kind) {
            case 0: r = hxq_q_cmpx(q, x, HXQ_EQ, y); break;              /* a truth */
            case 1: r = hxq_q_and(q, x, y); break;                        /* a value */
            case 2: r = hxq_x_fn(q, HXQ_FN_COALESCE, &x, 1); break;       /* 2 to 16 */
            case 3: r = hxq_x_fn(q, HXQ_FN_ABS, k2, 2); break;            /* one */
            case 4: r = hxq_x_arith(q, (hxq_arith)9, x, x); break;
            case 5: r = hxq_q_cmpx(q, hxq_x_path(q, "t[*]"), HXQ_EQ, hxq_x_path(q, "u[*]")); break;
            default: r = hxq_x_neg(q, y); break;
            }
            HXCHECK(r < 0);
            HXCHECK_EQ_INT(hxq_query_status(q), HXQ_E_INVALID);
            HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
        }
    }
    /* of the rows (milestone 58): in having, and an aggregate query's order */
    HXCHECK_EQ_STR(rows(d, "e", "group by b having b + 1 > 2 select count(*) as n order by b * -1"),
                   "{\"b\":4,\"n\":1};{\"b\":2,\"n\":1};");
    HXCHECK_EQ_STR(rows(d, "e", "group by b order by b + 1"),
                   "{};{\"b\":0};{\"b\":1};{\"b\":2};{\"b\":4};");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* Expressions in rows (milestone 58): computed items of a projection,
 * aggregates of expressions, groups by expressions, items over the rows,
 * having and the rows' order on expressions. */
HXTEST(expressions_in_rows)
{
    static const struct
    {
        const char *q, *want;
    } cases[] = {
        { "select p * q as v, s order by t",
          "{\"s\":\"a\",\"v\":20};{\"s\":\"a\",\"v\":3};{\"s\":\"a\"};{\"s\":\"b\",\"v\":6};"
          "{\"s\":\"b\"};" },
        { "select sum(p * q) as revenue, count(*) as n", "{\"n\":5,\"revenue\":29};" },
        { "group by floor(t / 3600) as hour select avg(temp) as mean order by hour",
          "{\"hour\":1,\"mean\":21.25};{\"hour\":2,\"mean\":18.5};" },
        { "group by s select max(temp) - min(temp) as spread, count(*) as n order by s",
          "{\"n\":3,\"s\":\"a\"};{\"n\":2,\"s\":\"b\",\"spread\":1};" }, /* ("warm" - 20.5) */
        { "group by s select sum(temp) / 2 as h order by h desc",
          "{\"h\":21.25,\"s\":\"a\"};{\"h\":18.5,\"s\":\"b\"};" },
        { "group by floor(t / 3600) as hour select hour as h, hour * 3600 as start, count(*) as n",
          "{\"h\":1,\"n\":2,\"start\":3600};{\"h\":2,\"n\":3,\"start\":7200};" },
        { "group by s select max(t) - min(t) as span having span > 2000",
          "{\"s\":\"a\",\"span\":3600};" },
        { "group by s select count(*) as n having n * 1000 = max(t) - 4200 or s = \"b\"",
          "syntax error at 50: no such function" }, /* (aggregates only in select) */
        { "select count(distinct floor(t / 3600)) as hours", "{\"hours\":2};" },
        { "select max(p * q) as top, min(lower(s)) as first", "{\"top\":20,\"first\":\"a\"};" },
        { "group by s select count(*) as n, sum(temp) as t2 order by t2 / n",
          "{\"n\":3,\"s\":\"a\",\"t2\":42.5};{\"n\":2,\"s\":\"b\",\"t2\":37};" },
        { "select count(*) as n, n * 10 as m", "{\"m\":50,\"n\":5};" },
        { "select count(*) * 10 as m", "{\"m\":50};" },
        { "group by s, t % 2 as odd select count(*) as n order by n desc, s desc limit 1",
          "{\"n\":3,\"s\":\"a\",\"odd\":0};" },
        { "group by coalesce(p, 0) > 1 as x", "syntax error at 9: name it with as" },
        { "select coalesce(p, q, 0) * 2 + length(s) as k order by k desc limit 2",
          "{\"k\":21};{\"k\":7};" },
        /* names and errors */
        { "select p * q", "syntax error at 7: name it with as" },
        { "select sum(p * q)", "syntax error at 7: name it with as" },
        { "group by t / 3600", "syntax error at 9: name it with as" },
        { "group by s as x select count(*) as n", "{\"n\":3,\"x\":\"a\"};{\"n\":2,\"x\":\"b\"};" },
        { "group by s as x order by s", "syntax error at 25: not a field of the rows: a group path or a name in select" },
        { "group by s select temp * 2 as d", "syntax error at 18: not a group path: use an aggregate" },
        { "select sum(max(t)) as x", "syntax error at 11: an aggregate inside an aggregate" },
        { "group by s having sum(t) > 1", "syntax error at 18: no such function" },
        { "select avg(t) as m, m + 1 as m", "syntax error at 20: name used twice" },
        { "select sum(t) as m, max(t) as m", "syntax error at 20: name used twice" },
        { "group by floor(t) as s, s", "syntax error at 24: name used twice" },
        { "select count(*) as n order by n + zz",
          "syntax error at 30: not a field of the rows: a group path or a name in select" },
        { "group by s having zz + 1 > 1",
          "syntax error at 18: not a field of the rows: a group path or a name in select" },
        { "select sum(t[*]) as x", "{\"x\":0};" } /* (per element: none here) */,
        { "select count(*) as n, n + 1 as m, m + 1 as k",
          "syntax error at 34: not a group path: use an aggregate" }, /* (an item's item) */
        { "select count(null) as c, count(-t) as m", "{\"c\":1,\"m\":0};" }, /* (fields) */
        { "group by s select count(*) as n order by n * 0, n + 0", /* (the second key, in turn) */
          "{\"n\":2,\"s\":\"b\"};{\"n\":3,\"s\":\"a\"};" },
        { "group by s select max(t) - min(t) as w, temp * 2 as d",
          "syntax error at 40: not a group path: use an aggregate" },
        { "select sum(t[*] + 1) as x", "{\"x\":0};" },
    };
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    hxq_query *q = NULL;
    hxq_qn x, y;
    size_t k;
    putj(d, "r", "r1", "{\"s\":\"a\",\"t\":3600,\"temp\":20.5,\"p\":10,\"q\":2,\"f\":2.0,"
                       "\"null\":0}");
    putj(d, "r", "r2", "{\"s\":\"a\",\"t\":5400,\"temp\":22,\"p\":3,\"q\":1}");
    putj(d, "r", "r3", "{\"s\":\"b\",\"t\":7300,\"temp\":18,\"p\":1.5,\"q\":4}");
    putj(d, "r", "r4", "{\"s\":\"b\",\"t\":9000,\"temp\":19}");
    putj(d, "r", "r5", "{\"s\":\"a\",\"t\":7200,\"temp\":\"warm\"}");
    for (k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        if (strcmp(rows(d, "r", cases[k].q), cases[k].want) != 0)
            hxtests_note("for \"%s\"", cases[k].q);
        HXCHECK_EQ_STR(result, cases[k].want);
    }
    /* the builders: the same rows */
    HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
    x = hxq_x_fn(q, HXQ_FN_FLOOR, (hxq_qn[]){ hxq_x_arith(q, HXQ_DIV, hxq_x_path(q, "t"),
                                                         hxq_x_value(q, hxq_v_int(3600))) }, 1);
    HXCHECK_EQ_INT(hxq_query_groupx(q, x, "hour"), HXQ_OK);
    y = hxq_x_arith(q, HXQ_SUB, hxq_x_agg(q, HXQ_AGG_MAX, hxq_x_path(q, "t")),
                    hxq_x_agg(q, HXQ_AGG_MIN, hxq_x_path(q, "t")));
    HXCHECK_EQ_INT(hxq_query_selectx(q, y, "span"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_selectx(q, hxq_x_agg(q, HXQ_AGG_COUNT, -1), "n"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_orderx(q, hxq_x_arith(q, HXQ_MUL, hxq_x_path(q, "span"),
                                                   hxq_x_value(q, hxq_v_int(-1))), 0),
                   HXQ_OK);
    {
        hxq_cursor *cur = NULL;
        const void *id, *doc;
        uint32_t idlen;
        size_t len, at = 0;
        char *json;
        static char got[256];
        HXREQUIRE_EQ_INT(hxq_query_open(d, "r", q, &cur), HXQ_OK);
        while (hxq_cursor_next(cur, &id, &idlen, &doc, &len) == HXQ_OK) {
            HXREQUIRE_EQ_INT(hxq_doc_json(d, doc, len, &json, NULL), HXQ_OK);
            at += (size_t)snprintf(got + at, sizeof got - at, "%s;", json);
            hxq_doc_free(d, json);
        }
        hxq_cursor_close(cur);
        /* (spans tie: by the group's value) */
        HXCHECK_EQ_STR(got, "{\"n\":2,\"hour\":1,\"span\":1800};{\"n\":3,\"hour\":2,\"span\":1800};");
    }
    /* a path alone is a plain item (the document's value); an expression's
     * value is canonical */
    {
        hxq_query *q2 = NULL;
        HXREQUIRE_EQ_INT(hxq_query_new(d, &q2), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_where(q2, hxq_q_exists(q2, "f")), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_selectx(q2, hxq_x_path(q2, "f"), "plain"), HXQ_OK);
        HXCHECK_EQ_INT(hxq_query_selectx(q2, hxq_x_fn(q2, HXQ_FN_COALESCE,
                                                      (hxq_qn[]){ hxq_x_path(q2, "f"),
                                                                  hxq_x_path(q2, "t") }, 2),
                                         "computed"),
                       HXQ_OK);
        {
            hxq_cursor *cur = NULL;
            const void *id, *doc;
            uint32_t idlen;
            size_t len;
            char *json = NULL;
            HXREQUIRE_EQ_INT(hxq_query_open(d, "r", q2, &cur), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_cursor_next(cur, &id, &idlen, &doc, &len), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_doc_json(d, doc, len, &json, NULL), HXQ_OK);
            HXCHECK_EQ_STR(json, "{\"plain\":2.0,\"computed\":2}");
            hxq_doc_free(d, json);
            hxq_cursor_close(cur);
        }
        HXCHECK_EQ_INT(hxq_query_free(q2), HXQ_OK);
    }
    /* refused: names, aggregates where rows' values cannot go, an aggregate
     * inside one, a filter's aggregate */
    HXCHECK_EQ_INT(hxq_query_selectx(q, y, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_selectx(q, y, ""), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_groupx(q, y, "g"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_orderx(q, y, 0), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_status(q), HXQ_OK);
    HXCHECK(hxq_q_cmpx(q, y, HXQ_GT, hxq_x_value(q, hxq_v_int(1))) < 0);
    HXCHECK_EQ_INT(hxq_query_status(q), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    {
        int i;
        for (i = 0; i < 3; i++) {
            hxq_qn r;
            HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
            x = hxq_x_agg(q, HXQ_AGG_SUM, hxq_x_path(q, "t"));
            r = i == 0 ? hxq_x_agg(q, HXQ_AGG_MAX, x)       /* inside one */
              : i == 1 ? hxq_x_agg(q, HXQ_AGG_SUM, -1)      /* only count(*) */
                       : hxq_x_agg(q, (hxq_agg)9, hxq_x_path(q, "t"));
            HXCHECK(r < 0);
            HXCHECK_EQ_INT(hxq_query_status(q), HXQ_E_INVALID);
            HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
        }
    }
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

HXTEST(expressions_nest_64_deep)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    static char text[1024];
    size_t at = 0;
    int k;
    putj(d, "e", "p1", "{\"a\":64}");
    /* each + is a level, and the comparison one more: 63 of them, not 64 */
    at = (size_t)sprintf(text, "a = 0");
    for (k = 0; k < 64; k++)
        at += (size_t)sprintf(text + at, "+1");
    HXCHECK_EQ_STR(ql(d, "e", text), "syntax error at 0: nested too deep");
    at = (size_t)sprintf(text, "a = 1");
    for (k = 0; k < 63; k++)
        at += (size_t)sprintf(text + at, "+1");
    HXCHECK_EQ_STR(ql(d, "e", text), "p1");
    at = (size_t)sprintf(text, "a = 0");
    for (k = 0; k < 70; k++)
        at += (size_t)sprintf(text + at, "+1");
    HXCHECK_EQ_STR(ql(d, "e", text), "syntax error at 133: nested too deep");
    /* brackets and negations bound the parser's recursion */
    at = (size_t)sprintf(text, "a = ");
    for (k = 0; k < 70; k++)
        at += (size_t)sprintf(text + at, "-(");
    at += (size_t)sprintf(text + at, "1");
    for (k = 0; k < 70; k++)
        at += (size_t)sprintf(text + at, ")");
    HXCHECK_EQ_STR(ql(d, "e", text), "syntax error at 68: nested too deep");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* ---- errors ------------------------------------------------------------------------------- */

static const struct
{
    const char *text;
    size_t at;
    const char *msg;
} errors[] = {
    { "a", 1, "expected an operator or 'in'" },
    { "a + 1", 5, "expected an operator or 'in'" },
    { "a < b < c", 6, "one comparison at a time" },
    { "a = 1 != 2", 6, "one comparison at a time" },
    { "abs(a, b) = 1", 0, "takes one value" },
    { "coalesce(a) = 1", 0, "coalesce takes 2 to 16 values" },
    { "coalesce(a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a) = 1", 0, "coalesce takes 2 to 16 values" },
    { "foo(a) = 1", 0, "no such function" },
    { "abs(a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a,a) = 1", 0, "takes one value" },
    { "abs(a = 1", 6, "expected ',' or ')'" },
    { "a = abs(t[*])", 9, "[*] not in an expression" },
    { "t[*] + 1 = 2", 1, "[*] not in an expression" },
    { "a = -t[*]", 6, "[*] not in an expression" },
    { "t[*] = u[*]", 8, "[*] on one side only" },
    { "(a = 1) = true", 0, "a condition is not a value" },
    { "a + (b = 1) = 2", 4, "a condition is not a value" },
    { "a = exists(b)", 4, "a condition is not a value" },
    { "a = 1 +", 7, "expected a value" },
    { "a = 1 * and", 8, "expected a value" },
    { "a = not", 4, "expected a value" },
    { "a = exists", 4, "expected a value" },
    { "not a", 5, "expected an operator or 'in'" },
    { "a and b = 1", 2, "expected an operator or 'in'" },
    { "a = 1 order by (a = 1)", 15, "a condition is not a value" },
    { "a = 1 order by t[*]", 16, "[*] in order by needs rows per element" },
    { "a = 1 order by a +", 18, "expected a value" },
    { "a ~ 1", 2, "expected an operator or 'in'" },
    { "a ! 1", 2, "expected an operator or 'in'" },
    { "a =", 3, "expected a value" },
    { "a = ", 4, "expected a value" },
    { "a = )", 4, "expected a value" },
    { "= 1", 0, "expected a path" },
    { ")", 0, "expected a path" },
    { "a = 1 and", 9, "expected a path" },
    { "a = 1 or ", 9, "expected a path" },
    { "not", 3, "expected a path" },
    { "a = 1 and not", 13, "expected a path" },
    { "a = 1 b = 2", 6, "expected 'and', 'or', 'order by', 'group by', 'select', 'having', 'limit' or 'offset'" },
    { "a = 1)", 5, "expected 'and', 'or', 'order by', 'group by', 'select', 'having', 'limit' or 'offset'" },
    { "(a = 1", 6, "expected ')'" },
    { "(a = 1 or (b = 2)", 17, "expected ')'" },
    { "a in 1", 5, "expected '['" },
    { "a in [1, 2", 10, "expected ',' or ']'" },
    { "a in [1 2]", 8, "expected ',' or ']'" },
    { "a in [1,]", 8, "expected a value" },
    { "a = \"x", 4, "unterminated string" },
    { "a = \"\\q\"", 5, "bad string" },
    { "a = \"\xff\"", 4, "bad string" }, /* JSON's reader: at the string */
    { "a = 01", 5, "bad number" },
    { "a = 1x", 5, "bad number" },
    { "a = -", 5, "expected a value" },
    { "a = 1.", 6, "bad number" },
    { "a = 1e999", 4, "bad number" },
    { "a = -infinity)", 13, "expected 'and', 'or', 'order by', 'group by', 'select', "
                            "'having', 'limit' or 'offset'" },
    { "a = h\"0\"", 7, "bytes need an even number of hex digits" },
    { "a = h\"zz\"", 6, "not a hex digit" },
    { "a = h\"00", 4, "unterminated bytes" },
    { "a = ?0", 4, "parameters are numbered from 1" },
    { "a = ?x", 4, "bad parameter" },
    { "a = ?1x", 4, "bad parameter" },
    { "order = 1", 6, "expected 'by'" }, /* a clause, by its first word */
    { "\"order\" = 1 or\norder = 1", 15, "a keyword is not a field name: quote it" },
    { "AND = 1", 0, "a keyword is not a field name: quote it" },
    { "exists = 1", 0, "a keyword is not a field name: quote it" },
    { "exists(in)", 7, "a keyword is not a field name: quote it" },
    { "exists(a", 8, "expected ')'" },
    { "exists()", 7, "expected a path" },
    { "a..b = 1", 2, "bad path" },
    { "a. = 1", 2, "bad path" },
    { "a[01] = 1", 2, "bad path" },
    { "a[x] = 1", 2, "bad path" },
    { "a[4294967296] = 1", 11, "bad path" }, /* the digit too many */
    { "\"a = 1", 0, "unterminated name" },
    { "a[0 = 1", 0, "unterminated index" },
    { "order a", 6, "expected 'by'" },
    { "order by", 8, "expected a path" },
    { "order by a,", 11, "expected a path" },
    { "order by a.. desc", 11, "bad path" },
    { "order by a sideways", 11, "expected 'order by', 'group by', 'select', 'having', 'limit' or 'offset'" },
    { "order by a order by b", 11, "a second 'order by'" },
    { "limit", 5, "expected a count" },
    { "limit x", 6, "expected a count" },
    { "limit -1", 6, "expected a count" },
    { "limit 1x", 6, "expected a count" },
    { "limit 18446744073709551616", 6, "count too large" },
    { "limit 1 limit 2", 8, "a second 'limit'" },
    { "offset 1 offset 2", 9, "a second 'offset'" },
    { "limit 1 a = 1", 8, "expected 'order by', 'group by', 'select', 'having', 'limit' or 'offset'" },
    { "a = 1 limit 1 and b = 2", 14, "expected 'order by', 'group by', 'select', 'having', 'limit' or 'offset'" },
    /* aggregates (milestone 49) */
    { "group x", 6, "expected an operator or 'in'" }, /* "group" alone is a path */
    { "a = 1 group x", 12, "expected 'by'" },
    { "group by", 8, "expected a path" },
    { "group by a,", 11, "expected a path" },
    { "group by a..b", 11, "bad path" },
    { "group by a, a", 12, "name used twice" },
    { "group by a group by b", 11, "a second 'group by'" },
    { "select", 6, "expected an operator or 'in'" }, /* a path again */
    { "a = 1 select", 12, "expected a path" },
    { "a = 1 select a, count(*)", 13, "not a group path: use an aggregate" },
    { "select median(a)", 7, "no such function" },
    { "select count(*) select sum(a)", 16, "a second 'select'" },
    { "select count(*), ", 17, "expected a path" },
    { "select sum(*)", 11, "only count takes '*'" },
    { "select count(a", 14, "expected ')'" },
    { "select count()", 13, "expected a path" },
    { "select count(a..b)", 15, "bad path" },
    { "select count(*), count(*)", 17, "name used twice" },
    { "select sum(a) as x, max(b) as x", 20, "name used twice" },
    { "group by a select max(b) as a", 18, "name used twice" },
    { "select sum(a) as", 16, "expected a path" },
    { "select sum(a) as order", 17, "a keyword is not a field name: quote it" },
    { "select sum(a) as x.y", 17, "a name is one word, or quoted" },
    { "select sum(a) as \"\"", 17, "a name must be UTF-8, and not empty" },
    { "select sum(a) as \"\xff\"", 19, "bad name" },
    { "select count(*) order by c", 25, "not a field of the rows: a group path or a name in select" },
    { "order by b, sum group by b select sum(x)", 12,
      "not a field of the rows: a group path or a name in select" },
    { "select sum(v) as t order by t.u", 28,
      "not a field of the rows: a group path or a name in select" },
    { "select count(*) as n order by \"count(*)\"", 30,
      "not a field of the rows: a group path or a name in select" },
    /* plain items and having (milestone 51) */
    { "select a, a", 10, "name used twice" },
    { "select a as x, b as x", 15, "name used twice" },
    { "select a, count(*)", 7, "not a group path: use an aggregate" },
    { "group by a select b", 18, "not a group path: use an aggregate" },
    { "group by a select a.b", 18, "not a group path: use an aggregate" },
    { "group by a select a, a as b", 21, "name used twice" },
    { "group by a, b select a as b", 21, "name used twice" },
    { "group by a, b select b as c, a as b", 29, "name used twice" }, /* b's text is taken */
    { "group by a select a as m, count(*) as m", 18, "name used twice" },
    { "select a as", 11, "expected a path" },
    { "select a as x.y", 12, "a name is one word, or quoted" },
    { "select a as \"\"", 12, "a name must be UTF-8, and not empty" },
    { "select a..b", 9, "bad path" },
    { "select \"\xff\"", 9, "bad path" },
    { "select \xff", 7, "bad path" }, /* (a path is UTF-8, so its text is a name) */
    { "select a order", 14, "expected 'by'" },
    { "having", 6, "expected an operator or 'in'" }, /* a path at the start */
    { "having x", 7, "expected an operator or 'in'" },
    { "a = 1 having", 12, "expected a path" },
    { "a = 1 having x = 1", 6, "having needs group by or select" },
    { "select a having a = 1", 9, "having needs group by or select" },
    { "group by a having b = 1", 18, "not a field of the rows: a group path or a name in select" },
    { "group by a having a = 1 and exists(c)", 35,
      "not a field of the rows: a group path or a name in select" },
    { "select count(*) as n having not n in [1] or n.x = 1", 44,
      "not a field of the rows: a group path or a name in select" },
    { "group by a having a = 1 having a = 2", 24, "a second 'having'" },
    { "group by a having a = ", 22, "expected a value" },
    { "group by a having (a = 1", 24, "expected ')'" },
    { "select count(distinct *)", 22, "expected a path" },
    { "select count(distinct a", 23, "expected ')'" },
    { "select count(distinct a, b)", 23, "expected ')'" },
    { "select sum(distinct a)", 20, "expected ')'" }, /* (only count's) */
    { "select count(distinct a), count(distinct a)", 26, "name used twice" },
    /* any() and @ (milestone 63) */
    { "any(t)", 5, "expected ','" },
    { "any(, a = 1)", 4, "expected a path" },
    { "any(t, )", 7, "expected a path" },
    { "any(t, @)", 8, "expected an operator or 'in'" },
    { "any(t, @ = 1", 12, "expected ')'" },
    { "any(t, @ = 1, a = 2)", 12, "expected ')'" },
    { "any(t, @x = 1)", 8, "bad path" },
    { "any(t, @. = 1)", 9, "bad path" },
    { "any(a..b, @ = 1)", 6, "bad path" },
    { "any(t, @ = 1) = 2", 0, "a condition is not a value" },
    { "a = any(t, @ = 1)", 4, "a condition is not a value" },
    { "any(t, count(*) = 1)", 7, "no such function" },
    { "select count(any(t, count(*) = 1)) as c", 20, "no such function" },
    { "group by a select count(*) having any(t, @ = 1)", 34, "any() not in having" },
    { "any(t[*], @[*] = @[*])", 18, "[*] on one side only" },
    { "any x = 1", 4, "expected an operator or 'in'" },
    { "@ = 1", 0, "'@' only inside any(), each() or a pull's condition" },
    { "a = @", 4, "'@' only inside any(), each() or a pull's condition" },
    { "any(@, a = 1)", 4, "'@' only inside any(), each() or a pull's condition" },
    { "any(t, @ = 1) and @.a = 1", 18, "'@' only inside any(), each() or a pull's condition" },
    { "a = 1 order by @", 15, "'@' only inside any(), each() or a pull's condition" },
    { "group by @.a", 9, "'@' only inside any(), each() or a pull's condition" },
    { "order by tags[*]", 13, "[*] in order by needs rows per element" },
    { "a = 1 order by b, c.d[*] desc", 21, "[*] in order by needs rows per element" },
    { "select a order by a, t[*]", 22, "[*] in order by needs rows per element" },
    { "select a order by a + t[*]", 23, "[*] in order by needs rows per element" },
    /* rows per element (milestone 64) */
    { "group by a[*], b[*]", 16, "one array at a time" },
    { "select t[*], a, t.u[*].v", 19, "one array at a time" },
    { "select t[*] order by u[*]", 22, "one array at a time" },
    { "select max(t[*]) as m, sum(a + u[*]) as s", 32, "one array at a time" },
    { "select u[*] each(t)", 8, "one array at a time" },
    { "select t[*][*]", 8, "only one [*] in a row's path" },
    { "group by a[*].b[*].c", 10, "only one [*] in a row's path" },
    { "group by a having a[*] = 1", 18,
      "not a field of the rows: a group path or a name in select" },
    { "group by a having exists(a[*])", 25,
      "not a field of the rows: a group path or a name in select" },
    { "group by a[*] select count(*) order by b[*]", 39,
      "not a field of the rows: a group path or a name in select" },
    { "each(t)", 0, "each() needs group by or select" },
    { "a = 1 each(t, @ = 1) order by a", 6, "each() needs group by or select" },
    { "select a each(t) each(t)", 17, "a second 'each'" },
    { "select a each(t[*])", 15, "[*] not in each()'s path" },
    { "select a each()", 14, "expected a path" },
    { "select a each(t, )", 17, "expected a path" },
    { "select a each(t, b)", 18, "expected an operator or 'in'" },
    { "select a each(t b = 1)", 16, "expected ',' or ')'" },
    { "select a each(@)", 14, "'@' only inside any(), each() or a pull's condition" },
    { "select a each(a..b)", 16, "bad path" },
    { "select a each(t, b[*] + 1 = 2)", 18, "[*] not in an expression" },
    { "select a each", 9,
      "expected 'order by', 'group by', 'select', 'having', 'limit' or 'offset'" },
    { "t[*] + 1 = 2 select t[*]", 1, "[*] not in an expression" },
    { "a[**] = 1", 2, "bad path" },
    { "a[ * ] = 1", 2, "bad path" },
    { "a[*", 0, "unterminated index" },
    { "group by a having a = 1 x", 24,
      "expected 'order by', 'group by', 'select', 'having', 'limit' or 'offset'" },
};

HXTEST(errors_say_where)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    hxq_query *q = (hxq_query *)&q;
    size_t k, at = 7;
    const char *msg = "x";
    class_docs(d);
    for (k = 0; k < sizeof errors / sizeof errors[0]; k++) {
        char want[256];
        snprintf(want, sizeof want, "syntax error at %zu: %s", errors[k].at, errors[k].msg);
        if (strcmp(ql(d, "t", errors[k].text), want) != 0)
            hxtests_note("for \"%s\"", errors[k].text);
        HXCHECK_EQ_STR(result, want);
    }
    /* arguments */
    HXCHECK_EQ_INT(hxq_query_parse(d, "a = 1", 5, NULL, &at, &msg), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_parse(NULL, "a = 1", 5, &q, &at, &msg), HXQ_E_INVALID);
    HXCHECK(q == NULL);
    HXCHECK(at == 0 && msg == NULL);
    HXCHECK_EQ_INT(hxq_query_parse(d, NULL, 1, &q, NULL, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_parse(d, NULL, 0, &q, NULL, NULL), HXQ_OK); /* empty */
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    /* the length is what counts, not a NUL */
    HXCHECK_EQ_INT(hxq_query_parse(d, "x = 1 and garbage", 5, &q, NULL, NULL), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "t", q, 1), "f1,i1");
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_parse(d, "x = 1\0 and", 9, &q, &at, &msg), HXQ_E_SYNTAX);
    HXCHECK_EQ_UINT(at, 5);
    HXCHECK_EQ_INT(hxq_query_parse(d, "x = \"a\0b\"", 9, &q, &at, &msg), HXQ_E_SYNTAX);
    HXCHECK_EQ_STR(msg, "bad string");
    /* a failed parse leaves no query behind */
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* ---- one element ------------------------------------------------------------------------------- */

HXTEST(one_element)
{
    static const struct
    {
        const char *q, *want;
    } cases[] = {
        { "any(items, sku = \"x\" and price > 10)", "p2" }, /* p1: two elements */
        { "items[*].sku = \"x\" and items[*].price > 10", "p1,p2" },
        { "any(items, @.sku = \"x\" and @.price < 10)", "p1" },
        { "Any ( items , sku=\"y\" )", "p1" },
        { "any(items, price * 2 > 25 and lower(sku) = \"x\")", "p2" },
        { "any(items, price > min)", "p2" }, /* two fields of one element */
        { "any(items, price > 10 or price < 6)", "p1,p2" },
        { "any(items, not exists(sku))", "p5" },
        { "any(items, sku != \"x\")", "p1,p5" },
        { "not any(items, sku = \"x\")", "p3,p4,p5,p6" },
        { "not any(items, not price > 10)", "p2,p3,p4,p6" }, /* every one, or none */
        { "any(tags, @ = \"a\")", "p1" },
        { "any(tags, @ >= 2 and @ < 4)", "p3" }, /* p4: [1, 9] */
        { "tags[*] >= 2 and tags[*] < 4", "p3,p4" },
        { "any(tags, @ in [\"a\", 9])", "p1,p4" },
        { "any(tags, exists(@))", "p1,p3,p4,p6" },
        { "any(tags, length(@) = 2)", "p6" },
        { "any(tags, @[0] = 7)", "p6" },
        { "any(tags, @[*] = 8)", "p6" },
        { "any(tags, any(@, @ > 7 and @ < 9))", "p6" },
        { "any(tags[*], @ = 8)", "p6" }, /* any array it reaches */
        { "any(items, any(sub, k = 1 and v = 2))", "p5" },
        { "any(items[*].sub, k = 1 and v = 2)", "p5" },
        { "any(items[*].sub, k = 1 and v = 3)", "" },
        { "any(items, any(sub, v = 2) and any(sub, v = 3))", "p5" },
        { "any(n.t, @ = 1)", "p6" },
        { "any(items, sku = ?)", "<invalid argument>" }, /* (unbound) */
        { "any(any, @ = 1)", "p2" },
        /* names, as ever: a field any, a field @ */
        { "any = 1", "" },
        { "any[0] = 1", "p2" },
        { "exists(any)", "p2" },
        { "\"@\" = 1", "p3" },
        { "any(items, \"@\" = 1)", "p1" },
        { "tags[*] = 1 and any in [1]", "" },
        { "each = 1", "" },
        { "any(tags, @ = 1) order by any desc limit 1", "p3" },
    };
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    hxq_query *q = NULL;
    hxq_qn n;
    size_t k;
    int i;
    static char deep[2048];
    putj(d, "a", "p1", "{\"tags\":[\"b\",\"a\"],\"items\":[{\"sku\":\"x\",\"price\":5,\"@\":1},"
                       "{\"sku\":\"y\",\"price\":20}]}");
    putj(d, "a", "p2", "{\"any\":[1],\"items\":[{\"sku\":\"x\",\"price\":15,\"min\":14}]}");
    putj(d, "a", "p3", "{\"@\":1,\"tags\":[1,3],\"items\":[]}");
    putj(d, "a", "p4", "{\"tags\":[1,9],\"items\":{\"sku\":\"x\"}}");
    putj(d, "a", "p5", "{\"tags\":\"a\",\"items\":[{\"sub\":[{\"k\":1,\"v\":2},{\"k\":2,\"v\":3}]}]}");
    putj(d, "a", "p6", "{\"tags\":[[7,8]],\"n\":{\"t\":[1]}}");
    for (k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        if (strcmp(ql(d, "a", cases[k].q), cases[k].want) != 0)
            hxtests_note("for \"%s\"", cases[k].q);
        HXCHECK_EQ_STR(result, cases[k].want);
    }
    HXCHECK_EQ_STR(rows(d, "a", "any(tags, @ = 1) select count(*) as k"), "{\"k\":2};");
    for (i = 0; i < 63; i++)
        strcat(deep, "any(@, ");
    memcpy(deep, "any(z, ", 7);
    strcat(deep, "@ = 1");
    for (i = 0; i < 63; i++)
        strcat(deep, ")");
    HXCHECK_EQ_STR(ql(d, "a", deep), "");
    deep[strlen(deep) - 1] = 0;
    memmove(deep + 14, deep + 7, strlen(deep + 7) + 1);
    memcpy(deep + 7, "any(@, ", 7);
    strcat(deep, "))");
    HXCHECK(strstr(ql(d, "a", deep), "nested too deep") != NULL);
    for (deep[0] = 0, i = 0; i < 70; i++) /* many, one after another, are not deep */
        strcat(deep, i ? " or any(tags, @ = 9)" : "any(tags, @ = 9)");
    HXCHECK_EQ_STR(ql(d, "a", deep), "p4");

    /* the builders: a node's paths start where it is used */
    HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
    n = hxq_q_cmp(q, "sku", HXQ_EQ, hxq_v_text("x"));
    HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_elem(q, "items", n)), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "a", q, 1), "p1,p2");
    HXCHECK_EQ_INT(hxq_query_where(q, n), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "a", q, 1), "");
    HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_elem(q, "tags", hxq_q_all(q, NULL, 0))), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "a", q, 1), "p1,p3,p4,p6");
    /* @ outside an element: refused where it is used, nothing kept */
    n = hxq_q_cmp(q, "@", HXQ_GT, hxq_v_int(8));
    HXCHECK(n >= 0);
    HXCHECK_EQ_INT(hxq_query_where(q, n), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_not(q, n)), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_or(q, hxq_q_exists(q, "a"), n)), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_elem(q, "@", n)), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_exists(q, "@.a")), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_in(q, "@", NULL, 0)), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_cmpx(q, hxq_x_path(q, "a"), HXQ_LT,
                                                 hxq_x_neg(q, hxq_x_path(q, "@")))),
                   HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_cmpx(q, hxq_x_path(q, "@"), HXQ_LT,
                                                 hxq_x_neg(q, hxq_x_value(q, hxq_v_int(1))))),
                   HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_inx(q, hxq_x_neg(q, hxq_x_path(q, "@")), NULL, 0)),
                   HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_having(q, n), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_order(q, "@", 0), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_orderx(q, hxq_x_path(q, "@"), 0), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_group(q, "@.a"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_groupx(q, hxq_x_path(q, "@"), "g"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_field(q, "@", "x"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_selectx(q, hxq_x_path(q, "@"), "x"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_status(q), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "a", q, 1), "p1,p3,p4,p6");
    HXCHECK_EQ_INT(hxq_index_create(d, "a", "@"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_where(q, hxq_q_elem(q, "tags", n)), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "a", q, 1), "p4");
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    for (i = 0; i < 5; i++) { /* kept failures */
        HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
        n = hxq_q_exists(q, "a");
        n = i == 0 ? hxq_q_elem(q, NULL, n) : i == 1 ? hxq_q_elem(q, "a..b", n)
            : i == 2 ? hxq_q_elem(q, "a", HXQ_QN_ERROR)
            : i == 3 ? hxq_q_elem(q, "a", hxq_x_path(q, "@"))
                     : hxq_x_agg(q, HXQ_AGG_MAX, hxq_x_path(q, "@"));
        HXCHECK(n < 0);
        HXCHECK_EQ_INT(hxq_query_status(q), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    }
    HXCHECK(hxq_q_elem(NULL, "a", 0) < 0);
    /* not in having, from C too */
    HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_group(q, "tags"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_having(q, hxq_q_elem(q, "tags", hxq_q_exists(q, "@"))), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "a", q, 0), "<invalid argument>");
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* ---- rows per element --------------------------------------------------------------------------- */

HXTEST(rows_per_element)
{
    static const struct
    {
        const char *q, *want;
    } cases[] = {
        { "group by tags[*] select count(*) as n", /* twice in one: two lines */
          "{\"n\":3,\"tags[*]\":\"a\"};{\"n\":2,\"tags[*]\":\"b\"};" },
        { "group by tags[*] as tag select count(*) as n order by n",
          "{\"n\":2,\"tag\":\"b\"};{\"n\":3,\"tag\":\"a\"};" },
        { "group by items[*].sku as s select sum(items[*].p * items[*].q) as r",
          "{\"r\":3,\"s\":\"x\"};{\"r\":20,\"s\":\"y\"};" },
        { "group by items[*].sku as s select sum(items[*].p) as r having s = \"y\"",
          "{\"r\":5,\"s\":\"y\"};" },
        { "group by items[*].sku select sum(items[*].p) as r having items[*].sku = \"y\"",
          "{\"r\":5,\"items[*].sku\":\"y\"};" },
        { "group by tags[*] select count(*) as n having length(tags[*]) + n > 3",
          "{\"n\":3,\"tags[*]\":\"a\"};" },
        { "group by items[*].q select count(*) as n having items[*].q > n * 3", /* two fields */
          "{\"n\":1,\"items[*].q\":4};" },
        { "group by tags[*] select tags[*] as t, count(*) as n order by tags[*] desc limit 1",
          "{\"n\":2,\"t\":\"b\"};" },
        /* the document's values, in each of its lines */
        { "group by k select count(*) as n, sum(k) as s each(tags)",
          "{\"k\":1,\"n\":3,\"s\":3};{\"k\":2,\"n\":2,\"s\":4};" },
        { "select count(*) as n, count(distinct k) as d, max(tags[*]) as m",
          "{\"d\":2,\"m\":\"b\",\"n\":5};" },
        /* the filter chooses documents, each() lines */
        { "tags[*] = \"b\" select count(*) as n each(tags)", "{\"n\":5};" },
        { "select count(*) as n each(tags, @ = \"b\")", "{\"n\":2};" },
        { "select sum(items[*].p) as s each(items, q > 1 and p < 5)", "{\"s\":1};" },
        { "k = 9 select count(*) as n each(tags)", "{\"n\":0};" },
        { "each(none) group by k select count(*) as n", "" },
        /* projections: a row per line */
        { "k < 3 select k, tags[*] as t order by tags[*], k desc",
          "{\"k\":2,\"t\":\"a\"};{\"k\":1,\"t\":\"a\"};{\"k\":1,\"t\":\"a\"};{\"k\":2,\"t\":\"b\"};"
          "{\"k\":1,\"t\":\"b\"};" },
        { "select k, tags[*] as t order by k limit 2 offset 1", /* (ties: by place) */
          "{\"k\":1,\"t\":\"b\"};{\"k\":1,\"t\":\"a\"};" },
        { "select items[*].p + k as v order by items[*].p + k desc", "{\"v\":7};{\"v\":4};{\"v\":2};" },
        { "select items[*].none as v, k order by items[*].p limit 1", "{\"k\":1};" },
        { "select items[*] as i each(items, p = 5)", "{\"i\":{\"p\":5,\"q\":4,\"sku\":\"y\"}};" },
        { "k = 1 select tags[*]", "{\"tags[*]\":\"a\"};{\"tags[*]\":\"b\"};{\"tags[*]\":\"a\"};" },
        { "select k as k each(tags, @ = \"b\") order by k", "{\"k\":1};{\"k\":2};" },
        { "k = 3 select k, tags[*]", "" }, /* no elements, no rows */
        /* names, as ever */
        { "each = 1 select k", "{\"k\":4};" },
        { "k = 4 group by each select count(*) as n", "{\"n\":1,\"each\":1};" },
    };
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    hxq_query *q = NULL;
    hxq_cursor *c1 = NULL, *c2 = NULL;
    const void *id, *doc;
    uint32_t idlen;
    size_t k, len;
    char seen[64] = "";
    int i;
    putj(d, "o", "o1", "{\"k\":1,\"tags\":[\"a\",\"b\",\"a\"],\"items\":[{\"sku\":\"x\",\"p\":1,\"q\":3}]}");
    putj(d, "o", "o2", "{\"k\":2,\"tags\":[\"b\",\"a\"],\"items\":[{\"sku\":\"y\",\"p\":5,\"q\":4},"
                       "{\"p\":2,\"sku\":7}]}");
    putj(d, "o", "o3", "{\"k\":3,\"tags\":[],\"items\":{\"sku\":\"x\"}}");
    putj(d, "o", "o4", "{\"k\":4,\"tags\":\"a\",\"each\":1}");
    HXREQUIRE_EQ_INT(hxq_doc_delete(d, "o", "o2", 2), HXQ_OK); /* (o2 written last) */
    putj(d, "o", "o2", "{\"k\":2,\"tags\":[\"b\",\"a\"],\"items\":[{\"sku\":\"y\",\"p\":5,\"q\":4}]}");
    for (k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        if (strstr(cases[k].q, "items[*].p + k"))
            putj(d, "o", "o5", "{\"k\":2,\"items\":[{\"p\":2}]}");
        if (strcmp(rows(d, "o", cases[k].q), cases[k].want) != 0)
            hxtests_note("for \"%s\"", cases[k].q);
        HXCHECK_EQ_STR(result, cases[k].want);
        hxq_doc_delete(d, "o", "o5", 2);
    }
    /* the ids: the document's, on each of its rows; two cursors of one
     * query, a step each in turn, keep to their own lines */
    HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_field(q, "tags[*]", "t"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_order(q, "k", 0), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_each(q, "tags", hxq_q_all(q, NULL, 0)), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_open(d, "o", q, &c1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_open(d, "o", q, &c2), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_each(q, "tags", 0), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_cursor_next(c2, NULL, NULL, NULL, NULL), HXQ_OK);
    for (i = 0; i < 5; i++) {
        char *json = NULL;
        HXREQUIRE_EQ_INT(hxq_cursor_next(c1, &id, &idlen, &doc, &len), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_doc_json(d, doc, len, &json, NULL), HXQ_OK);
        sprintf(seen + strlen(seen), "%.*s%c,", (int)idlen, (const char *)id, json[6]);
        hxq_doc_free(d, json);
        HXCHECK_EQ_INT(hxq_cursor_next(c2, NULL, NULL, NULL, NULL), i < 4 ? HXQ_OK : HXQ_NOT_FOUND);
    }
    HXCHECK_EQ_STR(seen, "o1a,o1b,o1a,o2b,o2a,");
    hxq_cursor_close(c1);
    hxq_cursor_close(c2);
    /* refused at the open, or where they are given */
    HXCHECK_EQ_INT(hxq_query_each(q, "tags[*]", hxq_q_all(q, NULL, 0)), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_each(q, "@", hxq_q_all(q, NULL, 0)), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_each(q, NULL, hxq_q_all(q, NULL, 0)), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_each(q, "tags", HXQ_QN_ERROR), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_each(NULL, "tags", 0), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_update(d, "o", q, NULL, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_status(q), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_field(q, "items[*].p", "p"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_open(d, "o", q, &c1), HXQ_E_INVALID); /* two arrays */
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_each(q, "tags", hxq_q_all(q, NULL, 0)), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_open(d, "o", q, &c1), HXQ_E_INVALID); /* no rows */
    HXCHECK_EQ_INT(hxq_query_unset(q, "k"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_update(d, "o", q, NULL, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_doc_update(d, "o", "o1", 2, q, 0, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
    HXCHECK(hxq_query_set(q, "a", hxq_x_neg(q, hxq_x_path(q, "tags[*]"))) != HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* ---- updates ------------------------------------------------------------------------------------- */

/* The update text on the document "x" of a collection holding json alone:
 * what it is then, or the error. */
static const char *up(hxq_docs *d, const char *json, const char *text)
{
    hxq_query *q = NULL;
    size_t at = 0, len = 0;
    const char *msg = "";
    char *got = NULL;
    hxq_status s;
    putj(d, "u", "x", json);
    s = hxq_query_parse(d, text, strlen(text), &q, &at, &msg);
    if (s == HXQ_E_SYNTAX) {
        snprintf(result, sizeof result, "syntax error at %zu: %s", at, msg);
        return result;
    }
    if (s == HXQ_OK)
        s = hxq_query_update(d, "u", q, NULL, NULL);
    hxq_query_free(q);
    if (s == HXQ_OK)
        s = hxq_doc_get_json(d, "u", "x", 1, &got, &len);
    if (s == HXQ_OK)
        snprintf(result, sizeof result, "%.*s", (int)len, got);
    else
        snprintf(result, sizeof result, "<%s>", hxq_status_str(s));
    hxq_doc_free(d, got);
    return result;
}

HXTEST(updates)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    uint64_t m = 0, n = 0;
    static const char text[] = "set v = ?, w = ?3 where n < ? order by n desc limit 2 offset 1";
    int i;

    HXCHECK_EQ_STR(up(d, "{\"n\":1}", "set n = n + 1"), "{\"n\":2}");
    HXCHECK_EQ_STR(up(d, "{}", "set n = coalesce(n, 0) + 1"), "{\"n\":1}");
    HXCHECK_EQ_STR(up(d, "{\"n\":1}", "SET n=n*2-1"), "{\"n\":1}");
    HXCHECK_EQ_STR(up(d, "{\"n\":1}", "\n set\tn = -n "), "{\"n\":-1}");
    HXCHECK_EQ_STR(up(d, "{\"a\":1,\"b\":2}", "set a = b, b = a"), "{\"a\":2,\"b\":1}");
    HXCHECK_EQ_STR(up(d, "{\"a\":1,\"b\":2}", "set a = b, set b = a"), "{\"a\":2,\"b\":1}");
    HXCHECK_EQ_STR(up(d, "{\"a\":1,\"b\":2,\"c\":3}", "unset a, c"), "{\"b\":2}");
    HXCHECK_EQ_STR(up(d, "{\"a\":1,\"b\":2}", "unset a, set b = null, c.d = \"x\""),
                   "{\"b\":null,\"c\":{\"d\":\"x\"}}");
    HXCHECK_EQ_STR(up(d, "{\"t\":[1]}", "push t \"a\", add u 2, add t 1.0"),
                   "syntax error at 25: a second action on this path, or inside it");
    HXCHECK_EQ_STR(up(d, "{\"t\":[1],\"v\":[3,4,3]}", "push t \"a\", add u 2, pull v 3.0"),
                   "{\"t\":[1,\"a\"],\"u\":[2],\"v\":[4]}");
    HXCHECK_EQ_STR(up(d, "{\"t\":[1]}", "push t -1"), "{\"t\":[1,-1]}");
    HXCHECK_EQ_STR(up(d, "{\"t\":[1]}", "add t (1 + 1)"), "{\"t\":[1,2]}");
    HXCHECK_EQ_STR(up(d, "{\"t\":[1,2]}", "set t[1] = t"), "{\"t\":[1,[1,2]]}");
    HXCHECK_EQ_STR(up(d, "{\"t\":1}", "push t 1"), "<wrong type (an update cannot change a "
                                                    "document of this shape)>");
    /* pull by a condition on the element (milestone 63) */
    HXCHECK_EQ_STR(up(d, "{\"t\":[1,5,2,7]}", "pull t (@ > 1 and @ < 6)"), "{\"t\":[1,7]}");
    HXCHECK_EQ_STR(up(d, "{\"t\":[1,5]}", "pull t (@ < 1 + 1), set n = 1"),
                   "{\"n\":1,\"t\":[5]}");
    HXCHECK_EQ_STR(up(d, "{\"n\":2,\"t\":[{\"n\":1},{\"n\":2},2]}", "pull t (n = 2)"),
                   "{\"n\":2,\"t\":[{\"n\":1},2]}"); /* the element's n */
    HXCHECK_EQ_STR(up(d, "{\"n\":2,\"t\":[{\"n\":1},{\"n\":2},2]}", "pull t (n)"),
                   "{\"n\":2,\"t\":[{\"n\":1},{\"n\":2}]}"); /* the document's */
    HXCHECK_EQ_STR(up(d, "{\"t\":[{\"a b\":1},{}]}", "pull t (@.\"a b\" = 1)"), "{\"t\":[{}]}");
    HXCHECK_EQ_STR(up(d, "{\"t\":[[1],[2]]}", "pull t any(@, @ = 1)"), "{\"t\":[[2]]}");
    HXCHECK_EQ_STR(up(d, "{\"t\":[{\"a\":1},2]}", "pull t exists(a)"), "{\"t\":[2]}");
    HXCHECK_EQ_STR(up(d, "{\"t\":[1,2]}", "pull t (exists(@))"), "{\"t\":[]}");
    HXCHECK_EQ_STR(up(d, "{\"n\":1}", "pull t (@ = 1)"), "{\"n\":1}");
    HXCHECK_EQ_STR(up(d, "{\"t\":1}", "pull t (@ = 1)"), "<wrong type (an update cannot change a "
                                                       "document of this shape)>");
    HXCHECK_EQ_STR(up(d, "{\"t\":[1,2]}", "pull t (@ = 1) where any(t, @ = 2)"),
                   "{\"t\":[2]}");
    /* where, and then the clauses */
    HXCHECK_EQ_STR(up(d, "{\"n\":1}", "set n = 5 where n = 1"), "{\"n\":5}");
    HXCHECK_EQ_STR(up(d, "{\"n\":1}", "set n = 5 WHERE not n = 1 or n > 3"), "{\"n\":1}");
    HXCHECK_EQ_STR(up(d, "{\"n\":1}", "set n = 5 limit 0"), "{\"n\":1}");
    HXCHECK_EQ_STR(up(d, "{\"n\":1}", "unset n order by n limit 1"), "{}");
    HXCHECK_EQ_STR(up(d, "{\"n\":1}", "push t n where exists(n) offset 1 order by n"),
                   "{\"n\":1}");
    /* fields with the words' names */
    HXCHECK_EQ_STR(up(d, "{}", "set set = 1, unset = 2, where = 3"),
                   "{\"set\":1,\"unset\":2,\"where\":3}");
    HXCHECK_EQ_STR(up(d, "{\"set\":1,\"a\":2}", "unset set where a = 2"), "{\"a\":2}");
    HXCHECK_EQ_STR(up(d, "{\"set\":1,\"a\":2}", "unset a, set"), "{}");
    HXCHECK_EQ_STR(up(d, "{\"set\":1,\"a\":2}", "unset a, \"set\" where a = 2"), "{}");
    HXCHECK_EQ_STR(up(d, "{\"where\":1}", "set a = where where where = 1"),
                   "{\"a\":1,\"where\":1}");
    HXCHECK_EQ_STR(up(d, "{}", "set \"limit\" = 1, \"a b\".c = 2"),
                   "{\"a b\":{\"c\":2},\"limit\":1}");
    HXCHECK_EQ_STR(up(d, "{}", "set 1 = 2"), "{\"1\":2}");
    /* and filters on them, as ever */
    putj(d, "f", "s", "{\"set\":1,\"push\":[1],\"b\":5}");
    putj(d, "f", "p", "{\"set\":4,\"pull\":{\"x\":2},\"where\":3}");
    HXCHECK_EQ_STR(ql(d, "f", "set = 1"), "s");
    HXCHECK_EQ_STR(ql(d, "f", "set != 1"), "p");
    HXCHECK_EQ_STR(ql(d, "f", "set in [4]"), "p");
    HXCHECK_EQ_STR(ql(d, "f", "set IN[4]"), "p");
    HXCHECK_EQ_STR(ql(d, "f", "set + 1 > 4"), "p");
    HXCHECK_EQ_STR(ql(d, "f", "set -b < 0"), "s"); /* 1 - 5 */
    HXCHECK_EQ_STR(ql(d, "f", "set -1 = 3"), "p");
    HXCHECK_EQ_STR(ql(d, "f", "set * 2 = 8"), "p");
    HXCHECK_EQ_STR(ql(d, "f", "push[0] = 1"), "s");
    HXCHECK_EQ_STR(ql(d, "f", "pull.x = 2"), "p");
    HXCHECK_EQ_STR(ql(d, "f", "where = 3"), "p");
    HXCHECK_EQ_STR(ql(d, "f", "(set = 1)"), "s");
    HXCHECK_EQ_STR(ql(d, "f", "settle = 1"), "");

    /* parameters, in the order of the text; it is no query to read */
    for (i = 0; i < 6; i++) {
        char id[16], json[32];
        snprintf(id, sizeof id, "p%d", i);
        snprintf(json, sizeof json, "{\"n\":%d}", i);
        putj(d, "p", id, json);
    }
    HXREQUIRE_EQ_INT(hxq_query_parse(d, text, sizeof text - 1, &q, NULL, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_bind(q, 1, hxq_v_text("new")), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_bind(q, 3, hxq_v_null()), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_update(d, "p", q, &m, &n), HXQ_E_INVALID); /* ?4 */
    HXCHECK_EQ_INT(hxq_query_bind(q, 4, hxq_v_int(5)), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_open(d, "p", q, &cur), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_doc_update(d, "p", "p0", 2, q, 0, NULL), HXQ_E_INVALID); /* a filter */
    HXCHECK_EQ_INT(hxq_query_update(d, "p", q, &m, &n), HXQ_OK);
    HXCHECK(m == 2 && n == 2);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXCHECK_EQ_STR(ql(d, "p", "v = \"new\" and w = null"), "p2,p3");

    /* a query with no actions is no update */
    HXREQUIRE_EQ_INT(hxq_query_parse(d, "n = 1", 5, &q, NULL, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_update(d, "p", q, NULL, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);

    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

HXTEST(update_errors_say_where)
{
#define ONLY "'@' only inside any(), each() or a pull's condition"
#define VERBS "expected 'set', 'unset', 'push', 'add' or 'pull'"
#define SECOND "a second action on this path, or inside it"
    static const struct
    {
        const char *text;
        size_t at;
        const char *msg;
    } e[] = {
        { "set", 3, "expected an operator or 'in'" }, /* (a filter, as ever) */
        { "set a", 5, "expected '='" },
        { "set a 1", 6, "expected '='" },
        { "set a =", 7, "expected a value" },
        { "set a = 1,", 10, "expected a path" },
        { "set a = 1, = 2", 11, "expected a path" },
        { "set a = = 2", 8, "expected a value" },
        { "set limit = 3", 4, "a keyword is not a field name: quote it" },
        { "set a = limit", 8, "expected a value" },
        { "set a = [1]", 8, "expected a value" },
        { "set a = (b > 1)", 8, "a condition is not a value" },
        { "set a = b = 1", 10, "expected ',', 'where', 'order by', 'limit' or 'offset'" },
        { "set a = 1 and b = 2", 10, "expected ',', 'where', 'order by', 'limit' or 'offset'" },
        { "set a = t[*]", 9, "[*] not in an expression" },
        { "set a[*] = 1", 5, "[*] not in an action's path" },
        { "set a = count(*)", 8, "no such function" },
        { "set a..b = 1", 6, "bad path" },
        { "set a = 1, b = 2, a = 3", 18, SECOND },
        { "set a = 1, unset a.b", 17, SECOND },
        { "unset a[0].b, a", 14, SECOND },
        { "unset", 5, "expected an operator or 'in'" },
        { "unset a b", 8, "expected ',', 'where', 'order by', 'limit' or 'offset'" },
        { "unset a = 1", 8, "expected ',', 'where', 'order by', 'limit' or 'offset'" },
        { "push t", 6, "expected a value" },
        { "push t = 1", 7, "expected a value" },
        { "push t 1, 2", 10, VERBS },
        { "add t 1, u 2", 9, VERBS },
        { "pull t 1,", 9, VERBS },
        { "pull t @", 7, ONLY },
        { "pull t (@ + 1)", 8, ONLY },
        { "pull t @ = 1", 7, ONLY }, /* (brackets) */
        { "pull t (@ = 1), push u @", 23, ONLY },
        { "push t (@ = 1)", 8, ONLY },
        { "push t (a = 1)", 7, "a condition is not a value" },
        { "set a = any(t, @ = 1)", 8, "a condition is not a value" },
        { "pull @ (@ = 1)", 5, "expected an operator or 'in'" }, /* (a filter, as ever) */
        { "set a = 1 where @ = 1", 16, ONLY },
        { "pull t 1 where @ = 1", 15, ONLY },
        { "pull t (@ = 1) where @ = 1", 21, ONLY },
        { "set a = 1 where", 15, "expected a path" },
        { "set a = 1 where b", 17, "expected an operator or 'in'" },
        { "set a = 1 where b = 1, c = 2", 21,
          "expected 'and', 'or', 'order by', 'limit' or 'offset'" },
        { "set a = 1 where b = 1 where c = 1", 22,
          "expected 'and', 'or', 'order by', 'limit' or 'offset'" },
        { "set a = 1 limit 3 where b = 1", 18, "expected 'order by', 'limit' or 'offset'" },
        { "set a = 1 limit 3 limit 4", 18, "a second 'limit'" },
        { "set a = 1 group by b", 10, "an update gives no rows" },
        { "set a = 1 each(t)", 10, "an update gives no rows" },
        { "set a = 1 select b", 10, "an update gives no rows" },
        { "unset a where b = 1 having b = 1", 20, "an update gives no rows" },
        { "b = 1 set a = 1", 6,
          "expected 'and', 'or', 'order by', 'group by', 'select', 'having', 'limit' or "
          "'offset'" },
    };
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    size_t k;
    for (k = 0; k < sizeof e / sizeof e[0]; k++) {
        char want[256];
        snprintf(want, sizeof want, "syntax error at %zu: %s", e[k].at, e[k].msg);
        if (strcmp(ql(d, "t", e[k].text), want) != 0)
            hxtests_note("for \"%s\"", e[k].text);
        HXCHECK_EQ_STR(result, want);
    }
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* ---- random input ------------------------------------------------------------------------------ */

static uint32_t rng = 12345;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

/* Parse it; it parses or is a syntax error, and either way leaves nothing. */
static void parse_any(hxq_docs *d, const char *text, size_t len, long *ok, long *bad)
{
    hxq_query *q = NULL;
    size_t at = 0;
    const char *msg = NULL;
    hxq_status s = hxq_query_parse(d, text, len, &q, &at, &msg);
    if (s == HXQ_OK) {
        (*ok)++;
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    } else {
        (*bad)++;
        HXCHECK_EQ_INT(s, HXQ_E_SYNTAX);
        HXCHECK(at <= len);
        HXCHECK(msg != NULL);
        HXCHECK(q == NULL);
    }
}

HXTEST(random_bytes_and_token_soup, .timeout_ms = 120000)
{
    static const char *const tok[] = {
        "a", "b.c", "x[0]", "\"q.x\"", "=", "!=", "<", "<=", ">", ">=", "in", "[", "]",
        ",", "(", ")", "and", "or", "not", "exists", "order", "by", "asc", "desc",
        "limit", "offset", "1", "-2.5e3", "\"s\"", "\"\\u00e9\"", "h\"00ff\"", "true",
        "null", "nan", "-inf", "?", "?2", " ", "  ", "\t", "\"", "\\", "0", "[1]",
        "1e999", "\xff", "\xc3\xa9", ".", "..", "18446744073709551616",
        "group", "select", "count(", "sum(", "avg", "*", "as", "count(*)", "max(a)",
        "having", "select a", "as x", "having a = 1", "distinct", "count(distinct",
        "[*]", "a[*]", "t[*].v", "[*][*]",
        "+", "-", "*", "/", "%", "abs(", "lower(", "coalesce(", "a + 1", "-(", "1-2", "-a",
        "length(s)", "(a)", "a%2",
        "any(t, ", "@", "any(a, @ = 1)", "@.v", "pull t (@ = 1)",
        "each(t)", "each(t, @ > 1)", "group by t[*]", "select t[*].v",
        "set", "unset a", "push t 1", "add", "pull", "where", "set b = 1", "set b =", ", c = 2",
    };
    counting c;
    hxq_allocator al = counting_allocator(&c, -1);
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d;
    long ok = 0, bad = 0, n;
    char text[512];
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.alloc = &al;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    d = docs_of(db);
    for (n = 0; n < 100000; n++) {
        size_t len = rnd() % 64, i;
        for (i = 0; i < len; i++)
            text[i] = n % 2 ? (char)rnd() : "ab=<>!()[],.\"?h01 -e\\"[rnd() % 21];
        parse_any(d, text, len, &ok, &bad);
    }
    for (n = 0; n < 200000; n++) {
        size_t at = 0;
        int k, nt = 1 + (int)(rnd() % 24);
        for (k = 0; k < nt; k++) {
            const char *t = tok[rnd() % (sizeof tok / sizeof tok[0])];
            if (at + strlen(t) + 1 >= sizeof text)
                break;
            memcpy(text + at, t, strlen(t));
            at += strlen(t);
            if (rnd() % 3)
                text[at++] = ' ';
        }
        parse_any(d, text, at, &ok, &bad);
    }
    hxtests_note("%ld parsed, %ld syntax errors", ok, bad);
    HXCHECK(ok > 1000);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
    HXCHECK_EQ_INT(c.live, 0);
}

/* ---- allocation failure -------------------------------------------------------------------------- */

static const char big_query[] =
    "(a >= 3 or b in [\"x\", ?, 2, h\"0102\", null, -inf]) and not exists(n.y) "
    "and \"pad\" != \"never \\u00e9\" and a != 100 and a != 101 and a != 102 "
    "and a != 103 and (a != 104 or a = 1.5) and n.x in [0, 1, 2, 3, 2.5, true] "
    "order by n.x desc, a asc limit 9 offset 2";

/* ... and an update of the same documents (its paths and actions grow) */
static const char big_update[] =
    "set a = a + 1, m.x = coalesce(b, ?, \"never\"), m.y = -a * 2, z = \"z\", unset n.x, "
    "push t a, add u ?, pull w 1, pull k (@ > 1 + a), set e = 1, f = 2, g = 3, h = 4, i = 5, j = 6 "
    "where a >= 3 and not any(n, @ = 1 and any(@, @ < 2)) and b in [\"x\", ?] order by n.x desc, a limit 9 offset 2";

static char expected[sizeof result];

/* The update parsed under failures, and run: as `record`ed. */
static hxq_status update_script(hxq_docs *d, counting *c, int once, int record, int *nomems)
{
    static char want[8192], got[8192];
    hxq_query *q = NULL;
    hxq_status s = hxq_query_parse(d, big_update, sizeof big_update - 1, &q, NULL, NULL);
    int i;
    size_t at = 0;
    if (s == HXQ_E_NOMEM) {
        ++*nomems;
        HXCHECK(q == NULL);
        if (once)
            s = hxq_query_parse(d, big_update, sizeof big_update - 1, &q, NULL, NULL);
    }
    if (s != HXQ_OK)
        return s;
    c->paused = 1;
    for (i = 1; i <= 3; i++)
        HXCHECK_EQ_INT(hxq_query_bind(q, (uint32_t)i, hxq_v_text("y")), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_update(d, "c", q, NULL, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    for (i = 0; i < 30; i++) {
        char id[16], *json = NULL;
        size_t len = 0;
        snprintf(id, sizeof id, "d%02d", i);
        HXCHECK_EQ_INT(hxq_doc_get_json(d, "c", id, 3, &json, &len), HXQ_OK);
        at += (size_t)snprintf(got + at, sizeof got - at, "%.*s\n", (int)len, json);
        hxq_doc_free(d, json);
    }
    if (record) {
        memcpy(want, got, sizeof want);
        HXCHECK(strstr(got, "\"never\"") == NULL && strstr(got, "\"u\":[\"y\"]") != NULL);
    } else {
        HXCHECK_EQ_STR(got, want);
    }
    return HXQ_OK;
}

static int script(long fail, int once, int record, int update)
{
    counting c;
    hxq_allocator al = counting_allocator(&c, -1);
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    hxq_query *q = NULL;
    hxq_status s;
    int nomems = 0, i;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.alloc = &al;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    for (i = 0; i < 30; i++) {
        char id[16], json[96];
        snprintf(id, sizeof id, "d%02d", i);
        snprintf(json, sizeof json, "{\"a\":%d,\"b\":\"%s\",\"n\":{\"x\":%d},\"pad\":\"p\"}",
                 i % 7, i % 3 ? "x" : "y", i % 4);
        putj(d, "c", id, json);
    }
    c.calls = 0;
    c.fail_after = fail;
    c.fail_once = once;
    s = update ? update_script(d, &c, once, record, &nomems)
               : hxq_query_parse(d, big_query, sizeof big_query - 1, &q, NULL, NULL);
    if (s == HXQ_E_NOMEM && !update) {
        nomems++;
        HXCHECK(q == NULL);
        if (once) /* again: it works, as if nothing had happened */
            s = hxq_query_parse(d, big_query, sizeof big_query - 1, &q, NULL, NULL);
    }
    if (update) {
        HXCHECK(s == HXQ_OK || s == HXQ_E_NOMEM);
    } else if (s == HXQ_OK) {
        c.paused = 1; /* the parse is what is being tested */
        HXCHECK_EQ_INT(hxq_query_bind(q, 1, hxq_v_text("y")), HXQ_OK);
        run(d, "c", q, 0);
        if (record)
            snprintf(expected, sizeof expected, "%s", result);
        else
            HXCHECK_EQ_STR(result, expected);
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    } else {
        HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
    }
    c.paused = 1;
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
    HXCHECK_EQ_INT(c.live, 0);
    HXCHECK_EQ_UINT(c.bytes, 0);
    HXCHECK_EQ_INT(nomems, (int)c.failures > 0);
    return c.failures == 0;
}

HXTEST(allocation_failure_at_every_step, .timeout_ms = 120000)
{
    long fail;
    int once, update;
    HXREQUIRE(script(-1, 0, 1, 0));
    HXREQUIRE(script(-1, 0, 1, 1));
    HXCHECK(expected[0] != 0 && expected[0] != '<');
    hxtests_note("results: %s", expected);
    for (update = 0; update < 2; update++)
        for (once = 0; once < 2; once++) {
            for (fail = 0; fail < 5000; fail++)
                if (script(fail, once, 0, update))
                    break;
            HXCHECK(fail > 20 && fail < 5000);
            hxtests_note("%s, %s: %ld allocation points", update ? "an update" : "a query",
                         once ? "once" : "from there on", fail);
        }
}

HXTESTS_MAIN()
