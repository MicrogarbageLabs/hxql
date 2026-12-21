/*
 * query: queries over collections (hxq_query.c): every operator and the
 * class rules, exact number comparison, paths, parameters, the builder's
 * errors and limits, order by / limit / offset, the busy rules, malformed
 * documents, random documents and filters against a model written here
 * independently (and each written in the QL too, which must give the same
 * results), and allocation failure at every step.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxq_doc.h"
#include "hxq_doc_internal.h"
#include "test_alloc.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- helpers ----------------------------------------------------------------------- */

static hxq_db *open_ram_flags(uint32_t flags)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM | flags;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    return db;
}

static hxq_db *open_ram(void)
{
    return open_ram_flags(0);
}

/* Documents in the collections beside "r" in key order ("q", "r!" and
 * "rr", and "s"), which a walk of "r"'s keys must not meet. */
static void neighbours(hxq_docs *d)
{
    static const char *const names[] = { "q", "r!", "rr", "s" };
    int i, k;
    for (i = 0; i < 4; i++)
        for (k = 0; k < 20; k++) {
            char id[16];
            int n = sprintf(id, "k%d", k);
            HXREQUIRE_EQ_INT(hxq_doc_put_json(d, names[i], id, (uint32_t)n, "{\"a\":1}", 7,
                                              NULL), HXQ_OK);
        }
}

static hxq_docs *docs_of(hxq_db *db)
{
    hxq_docs *d = NULL;
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    return d;
}

static hxq_query *nq(hxq_docs *d)
{
    hxq_query *q = NULL;
    HXREQUIRE_EQ_INT(hxq_query_new(d, &q), HXQ_OK);
    return q;
}

static void putj(hxq_docs *d, const char *coll, const char *id, const char *json)
{
    HXREQUIRE_EQ_INT(hxq_doc_put_json(d, coll, id, (uint32_t)strlen(id), json,
                                      strlen(json), NULL), HXQ_OK);
}

static int hexval(char c)
{
    return c <= '9' ? c - '0' : (c | 32) - 'a' + 10;
}

/* hex (spaces allowed) to bytes; the count. */
static size_t unhex(const char *hex, uint8_t *out)
{
    size_t n = 0;
    while (*hex) {
        if (*hex == ' ') {
            hex++;
            continue;
        }
        out[n++] = (uint8_t)(hexval(hex[0]) << 4 | hexval(hex[1]));
        hex += 2;
    }
    return n;
}

static void puthex(hxq_docs *d, const char *coll, const char *id, const char *hex)
{
    uint8_t b[256];
    size_t n = unhex(hex, b);
    HXREQUIRE_EQ_INT(hxq_doc_put(d, coll, id, (uint32_t)strlen(id), b, n), HXQ_OK);
}

/* An id for showing: text, or #n for an 8-byte number id. */
static void show_id(const uint8_t *id, uint32_t n, char *out, size_t cap)
{
    if (n == 8 && id[0] == 0) {
        uint64_t v = 0;
        int i;
        for (i = 0; i < 8; i++)
            v = v << 8 | id[i];
        snprintf(out, cap, "#%llu", (unsigned long long)v);
    } else {
        snprintf(out, cap, "%.*s", (int)n, (const char *)id);
    }
}

static int str_cmp(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static char result[8192];

/* Run q over coll: the ids as "a,b,c" (sorted here when `sort`), or
 * "<status name>" when opening or a next fails. */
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
        char buf[64];
        show_id((const uint8_t *)id, idlen, buf, sizeof buf);
        ids[n] = (char *)malloc(strlen(buf) + 1);
        strcpy(ids[n++], buf);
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

/* Where node, as a set of ids; the query is freed. */
static const char *set_of(hxq_docs *d, const char *coll, hxq_query *q, hxq_qn node)
{
    hxq_status s = hxq_query_where(q, node);
    if (s != HXQ_OK) {
        snprintf(result, sizeof result, "<%s>", hxq_status_str(s));
    } else {
        run(d, coll, q, 1);
    }
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    return result;
}

/* A one-comparison query. */
static const char *cmp_set(hxq_docs *d, const char *coll, const char *path, hxq_op op,
                           hxq_value v)
{
    hxq_query *q = nq(d);
    return set_of(d, coll, q, hxq_q_cmp(q, path, op, v));
}

/* ---- comparisons ------------------------------------------------------------------- */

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
    putj(d, "t", "no", "{\"y\":1}");
    puthex(d, "t", "by", "a1 61 78 41 31"); /* {"x": h'31'} */
}

HXTEST(operators_and_classes)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    hxq_query *q;
    hxq_value in3[3];
    class_docs(d);

    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_EQ, hxq_v_int(1)), "f1,i1");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_EQ, hxq_v_float(1.0)), "f1,i1");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_NE, hxq_v_int(1)),
                   "ar,by,f15,fa,mp,no,nu,s1,tr");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_LT, hxq_v_float(1.5)), "f1,i1");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_LE, hxq_v_float(1.5)), "f1,f15,i1");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_GT, hxq_v_int(1)), "f15");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_GE, hxq_v_int(1)), "f1,f15,i1");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_GT, hxq_v_int(-100)), "f1,f15,i1");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_EQ, hxq_v_text("1")), "s1");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_LT, hxq_v_text("2")), "s1");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_GT, hxq_v_text("")), "s1");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_EQ, hxq_v_bytes("1", 1)), "by");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_GE, hxq_v_bytes("", 0)), "by");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_EQ, hxq_v_bool(1)), "tr");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_GT, hxq_v_bool(0)), "tr");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_LE, hxq_v_bool(1)), "fa,tr");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_EQ, hxq_v_null()), "nu");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_GE, hxq_v_null()), "nu");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_LT, hxq_v_null()), "");
    HXCHECK_EQ_STR(cmp_set(d, "t", "x", HXQ_NE, hxq_v_null()),
                   "ar,by,f1,f15,fa,i1,mp,no,s1,tr");
    HXCHECK_EQ_STR(cmp_set(d, "t", "y", HXQ_EQ, hxq_v_uint(1)), "no");

    q = nq(d);
    HXCHECK_EQ_STR(set_of(d, "t", q, hxq_q_exists(q, "x")),
                   "ar,by,f1,f15,fa,i1,mp,nu,s1,tr");
    q = nq(d);
    HXCHECK_EQ_STR(set_of(d, "t", q, hxq_q_not(q, hxq_q_exists(q, "x"))), "no");
    q = nq(d);
    HXCHECK_EQ_STR(set_of(d, "t", q, hxq_q_exists(q, "x.a")), "mp");
    q = nq(d);
    HXCHECK_EQ_STR(set_of(d, "t", q, hxq_q_exists(q, "x[0]")), "ar");

    in3[0] = hxq_v_int(1);
    in3[1] = hxq_v_text("1");
    in3[2] = hxq_v_null();
    q = nq(d);
    HXCHECK_EQ_STR(set_of(d, "t", q, hxq_q_in(q, "x", in3, 3)), "f1,i1,nu,s1");
    q = nq(d);
    HXCHECK_EQ_STR(set_of(d, "t", q, hxq_q_in(q, "x", in3, 0)), "");
    q = nq(d);
    HXCHECK_EQ_STR(set_of(d, "t", q, hxq_q_in(q, "y", in3, 1)), "no");

    /* and, or, not; all of none, any of none */
    q = nq(d);
    HXCHECK_EQ_STR(set_of(d, "t", q,
                          hxq_q_or(q, hxq_q_cmp(q, "x", HXQ_EQ, hxq_v_bool(1)),
                                   hxq_q_cmp(q, "x", HXQ_GT, hxq_v_int(1)))),
                   "f15,tr");
    q = nq(d);
    HXCHECK_EQ_STR(set_of(d, "t", q,
                          hxq_q_and(q, hxq_q_cmp(q, "x", HXQ_GE, hxq_v_int(1)),
                                    hxq_q_cmp(q, "x", HXQ_NE, hxq_v_float(1.5)))),
                   "f1,i1");
    q = nq(d);
    HXCHECK_EQ_STR(set_of(d, "t", q, hxq_q_all(q, NULL, 0)),
                   "ar,by,f1,f15,fa,i1,mp,no,nu,s1,tr");
    q = nq(d);
    HXCHECK_EQ_STR(set_of(d, "t", q, hxq_q_any(q, NULL, 0)), "");
    q = nq(d);
    HXCHECK_EQ_STR(set_of(d, "t", q, hxq_q_not(q, hxq_q_any(q, NULL, 0))),
                   "ar,by,f1,f15,fa,i1,mp,no,nu,s1,tr");
    {
        hxq_qn k[3];
        q = nq(d);
        k[0] = hxq_q_exists(q, "x");
        k[1] = hxq_q_cmp(q, "x", HXQ_LT, hxq_v_int(5));
        k[2] = hxq_q_cmp(q, "x", HXQ_NE, hxq_v_int(1));
        HXCHECK_EQ_STR(set_of(d, "t", q, hxq_q_all(q, k, 3)), "f15");
        q = nq(d);
        k[0] = hxq_q_cmp(q, "x", HXQ_EQ, hxq_v_null());
        k[1] = hxq_q_cmp(q, "x", HXQ_EQ, hxq_v_bool(0));
        k[2] = hxq_q_not(q, hxq_q_exists(q, "x"));
        HXCHECK_EQ_STR(set_of(d, "t", q, hxq_q_any(q, k, 3)), "fa,no,nu");
        q = nq(d);
        k[0] = hxq_q_exists(q, "y");
        HXCHECK_EQ_STR(set_of(d, "t", q, hxq_q_all(q, k, 1)), "no");
    }
    /* no filter at all: every document; a collection that is not there */
    q = nq(d);
    HXCHECK_EQ_STR(run(d, "t", q, 1), "ar,by,f1,f15,fa,i1,mp,no,nu,s1,tr");
    HXCHECK_EQ_STR(run(d, "nope", q, 1), "<not found>");
    HXCHECK_EQ_STR(run(d, "t", NULL, 1), "ar,by,f1,f15,fa,i1,mp,no,nu,s1,tr");
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);

    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

HXTEST(numbers_compare_exactly)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);

    puthex(d, "n", "big", "a1 61 78 1b 00 20 00 00 00 00 00 01");   /* 2^53 + 1 */
    puthex(d, "n", "bigf", "a1 61 78 fa 5a 00 00 00");              /* 2^53 float */
    puthex(d, "n", "umax", "a1 61 78 1b ff ff ff ff ff ff ff ff");  /* 2^64 - 1 */
    puthex(d, "n", "two64", "a1 61 78 fa 5f 80 00 00");             /* 2^64 float */
    puthex(d, "n", "imin", "a1 61 78 3b 7f ff ff ff ff ff ff ff");  /* -2^63 */
    puthex(d, "n", "fmin", "a1 61 78 fa df 00 00 00");              /* -2^63 float */
    puthex(d, "n", "below", "a1 61 78 fb c3 e0 00 00 00 00 00 01"); /* under -2^63 */
    puthex(d, "n", "nan", "a1 61 78 f9 7e 00");
    puthex(d, "n", "inf", "a1 61 78 f9 7c 00");
    puthex(d, "n", "ninf", "a1 61 78 f9 fc 00");
    puthex(d, "n", "nz", "a1 61 78 f9 80 00"); /* -0.0 */
    puthex(d, "n", "z", "a1 61 78 00");
    puthex(d, "n", "half", "a1 61 78 f9 b8 00"); /* -0.5 */
    puthex(d, "n", "m1", "a1 61 78 20");         /* -1 */
    puthex(d, "n", "tiny", "a1 61 78 f9 00 01"); /* the least half subnormal */

    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_EQ, hxq_v_float(9007199254740992.0)), "bigf");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_EQ, hxq_v_int(9007199254740992LL)), "bigf");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_EQ, hxq_v_int(9007199254740993LL)), "big");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_GT, hxq_v_float(9007199254740992.0)),
                   "big,inf,nan,two64,umax");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_EQ, hxq_v_uint(UINT64_MAX)), "umax");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_LT, hxq_v_uint(UINT64_MAX)),
                   "below,big,bigf,fmin,half,imin,m1,ninf,nz,tiny,z");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_GE, hxq_v_float(18446744073709551616.0)),
                   "inf,nan,two64");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_LT, hxq_v_float(18446744073709551616.0)),
                   "below,big,bigf,fmin,half,imin,m1,ninf,nz,tiny,umax,z");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_EQ, hxq_v_int(INT64_MIN)), "fmin,imin");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_LT, hxq_v_int(INT64_MIN)), "below,ninf");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_LT, hxq_v_float(-9223372036854775808.0)),
                   "below,ninf");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_EQ, hxq_v_float(NAN)), "nan");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_GT, hxq_v_float(INFINITY)), "nan");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_LT, hxq_v_float(NAN)),
                   "below,big,bigf,fmin,half,imin,inf,m1,ninf,nz,tiny,two64,umax,z");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_EQ, hxq_v_int(0)), "nz,z");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_EQ, hxq_v_float(-0.0)), "nz,z");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_GT, hxq_v_int(0)),
                   "big,bigf,inf,nan,tiny,two64,umax");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_LT, hxq_v_int(0)),
                   "below,fmin,half,imin,m1,ninf");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_GT, hxq_v_int(-1)), /* fractions */
                   "big,bigf,half,inf,nan,nz,tiny,two64,umax,z");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_LT, hxq_v_float(-0.75)),
                   "below,fmin,imin,m1,ninf");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_GT, hxq_v_float(-1.5)),
                   "big,bigf,half,inf,m1,nan,nz,tiny,two64,umax,z");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_LT, hxq_v_float(5.9604644775390625e-8)),
                   "below,fmin,half,imin,m1,ninf,nz,z");
    HXCHECK_EQ_STR(cmp_set(d, "n", "x", HXQ_EQ, hxq_v_float(5.9604644775390625e-8)), "tiny");

    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

HXTEST(text_and_bytes_order)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    putj(d, "s", "e", "{\"x\":\"\"}");
    putj(d, "s", "a", "{\"x\":\"a\"}");
    putj(d, "s", "ab", "{\"x\":\"ab\"}");
    putj(d, "s", "b", "{\"x\":\"b\"}");
    putj(d, "s", "z", "{\"x\":\"z\"}");
    putj(d, "s", "eacute", "{\"x\":\"\\u00e9\"}");
    putj(d, "s", "emoji", "{\"x\":\"\\ud83d\\ude00\"}"); /* U+1F600 */
    putj(d, "s", "fffd", "{\"x\":\"\\ufffd\"}");
    puthex(d, "s", "b0", "a1 61 78 40");
    puthex(d, "s", "b1", "a1 61 78 41 00");
    puthex(d, "s", "b2", "a1 61 78 42 00 01");
    puthex(d, "s", "b3", "a1 61 78 41 01");

    HXCHECK_EQ_STR(cmp_set(d, "s", "x", HXQ_GT, hxq_v_text("a")),
                   "ab,b,eacute,emoji,fffd,z");
    HXCHECK_EQ_STR(cmp_set(d, "s", "x", HXQ_LT, hxq_v_text("ab")), "a,e");
    HXCHECK_EQ_STR(cmp_set(d, "s", "x", HXQ_GT, hxq_v_text("z")), "eacute,emoji,fffd");
    HXCHECK_EQ_STR(cmp_set(d, "s", "x", HXQ_GT, hxq_v_text("\xef\xbf\xbd")), "emoji");
    HXCHECK_EQ_STR(cmp_set(d, "s", "x", HXQ_EQ, hxq_v_textn("ab\0", 2)), "ab");
    HXCHECK_EQ_STR(cmp_set(d, "s", "x", HXQ_GT, hxq_v_bytes("\0", 1)), "b2,b3");
    HXCHECK_EQ_STR(cmp_set(d, "s", "x", HXQ_LT, hxq_v_bytes("\0\1", 2)), "b0,b1");
    HXCHECK_EQ_STR(cmp_set(d, "s", "x", HXQ_NE, hxq_v_bytes("\1", 1)),
                   "a,ab,b,b0,b1,b2,e,eacute,emoji,fffd,z");

    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

HXTEST(paths_reach_in_and_arrays_are_not_searched)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    hxq_query *q;
    putj(d, "p", "one", "{\"a\":{\"b\":[10,{\"c\":\"deep\"}]},\"x\":[1,2],\"odd.name\":5}");
    putj(d, "p", "two", "{\"a\":{\"b\":{\"c\":\"deep\"}},\"x\":1,\"odd\":{\"name\":5}}");
    putj(d, "p", "three", "{\"a\":[{\"b\":1}],\"x\":[[1]]}");

    HXCHECK_EQ_STR(cmp_set(d, "p", "a.b[0]", HXQ_EQ, hxq_v_int(10)), "one");
    HXCHECK_EQ_STR(cmp_set(d, "p", "a.b[1].c", HXQ_EQ, hxq_v_text("deep")), "one");
    HXCHECK_EQ_STR(cmp_set(d, "p", "a.b.c", HXQ_EQ, hxq_v_text("deep")), "two");
    HXCHECK_EQ_STR(cmp_set(d, "p", "x", HXQ_EQ, hxq_v_int(1)), "two");
    HXCHECK_EQ_STR(cmp_set(d, "p", "x[1]", HXQ_EQ, hxq_v_int(2)), "one");
    HXCHECK_EQ_STR(cmp_set(d, "p", "x[0][0]", HXQ_EQ, hxq_v_int(1)), "three");
    HXCHECK_EQ_STR(cmp_set(d, "p", "x[0]", HXQ_EQ, hxq_v_int(1)), "one");
    HXCHECK_EQ_STR(cmp_set(d, "p", "\"odd.name\"", HXQ_EQ, hxq_v_int(5)), "one");
    HXCHECK_EQ_STR(cmp_set(d, "p", "odd.name", HXQ_EQ, hxq_v_int(5)), "two");
    HXCHECK_EQ_STR(cmp_set(d, "p", "a[0].b", HXQ_EQ, hxq_v_int(1)), "three");
    HXCHECK_EQ_STR(cmp_set(d, "p", "a.b", HXQ_EQ, hxq_v_int(1)), "");
    HXCHECK_EQ_STR(cmp_set(d, "p", "a.b[7]", HXQ_NE, hxq_v_int(1)), "one,three,two");
    q = nq(d);
    HXCHECK_EQ_STR(set_of(d, "p", q, hxq_q_exists(q, "a.b[1]")), "one");
    q = nq(d);
    HXCHECK_EQ_STR(set_of(d, "p", q, hxq_q_exists(q, "a.b.c")), "two");

    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* ---- parameters and the builder ---------------------------------------------------------- */

HXTEST(parameters)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    hxq_query *q;
    hxq_value v[2];
    hxq_qn n;
    class_docs(d);

    q = nq(d);
    v[0] = hxq_v_param(2);
    v[1] = hxq_v_null();
    n = hxq_q_or(q, hxq_q_cmp(q, "x", HXQ_EQ, hxq_v_param(1)), hxq_q_in(q, "x", v, 2));
    HXREQUIRE_EQ_INT(hxq_query_where(q, n), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "t", q, 1), "<invalid argument>"); /* none bound */
    HXCHECK_EQ_INT(hxq_query_bind(q, 1, hxq_v_int(1)), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "t", q, 1), "<invalid argument>"); /* 2 is not */
    HXCHECK_EQ_INT(hxq_query_bind(q, 2, hxq_v_text("1")), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "t", q, 1), "f1,i1,nu,s1");
    HXCHECK_EQ_INT(hxq_query_bind(q, 1, hxq_v_bool(1)), HXQ_OK); /* again */
    HXCHECK_EQ_STR(run(d, "t", q, 1), "nu,s1,tr");
    HXCHECK_EQ_INT(hxq_query_bind(q, 2, hxq_v_bytes("1", 1)), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "t", q, 1), "by,nu,tr");
    /* what cannot be bound */
    HXCHECK_EQ_INT(hxq_query_bind(q, 0, hxq_v_int(1)), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_bind(q, 3, hxq_v_int(1)), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_bind(q, 1, hxq_v_param(2)), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_bind(q, 1, hxq_v_text("\xff")), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_bind(q, 1, hxq_v_textn(NULL, 3)), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_bind(NULL, 1, hxq_v_int(1)), HXQ_E_INVALID);
    HXCHECK_EQ_STR(run(d, "t", q, 1), "by,nu,tr"); /* unchanged by those */
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);

    /* parameters are kept by number: a high one costs no more than 1 */
    q = nq(d);
    HXREQUIRE_EQ_INT(hxq_query_where(q, hxq_q_or(q,
        hxq_q_cmp(q, "x", HXQ_EQ, hxq_v_param(0x7FFFFFFF)),
        hxq_q_cmp(q, "x", HXQ_EQ, hxq_v_param(1000000)))), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_bind(q, 0x7FFFFFFF, hxq_v_text("1")), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_bind(q, 1000000, hxq_v_null()), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_bind(q, 999999, hxq_v_null()), HXQ_E_INVALID);
    HXCHECK_EQ_STR(run(d, "t", q, 1), "nu,s1");
    HXCHECK(hxq_q_exists(q, "x") >= 0);
    HXCHECK(hxq_q_cmp(q, "x", HXQ_EQ, hxq_v_param(0x80000000u)) == HXQ_QN_ERROR);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);

    /* parameter 3 used, 1 and 2 not: only 3 needs a value */
    q = nq(d);
    HXREQUIRE_EQ_INT(hxq_query_where(q, hxq_q_cmp(q, "x", HXQ_GE, hxq_v_param(3))), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_bind(q, 1, hxq_v_int(1)), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_bind(q, 3, hxq_v_float(1.25)), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "t", q, 1), "f15");
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);

    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

HXTEST(builder_errors_are_kept)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db), *d2 = docs_of(db);
    hxq_query *q, *q2;
    hxq_qn a, n;
    int i;
    class_docs(d);

    HXCHECK_EQ_INT(hxq_query_new(d, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_new(NULL, &q), HXQ_E_INVALID);
    HXCHECK(q == NULL);
    HXCHECK_EQ_INT(hxq_query_free(NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_status(NULL), HXQ_E_INVALID);
    HXCHECK(hxq_q_exists(NULL, "x") == HXQ_QN_ERROR);
    HXCHECK(hxq_q_not(NULL, 0) == HXQ_QN_ERROR);
    HXCHECK(hxq_q_and(NULL, 0, 0) == HXQ_QN_ERROR);

#define SPOILED(build, status)                                               \
    do {                                                                     \
        q = nq(d);                                                           \
        a = hxq_q_exists(q, "x");                                            \
        HXCHECK(a >= 0);                                                     \
        n = (build);                                                         \
        HXCHECK(n == HXQ_QN_ERROR);                                          \
        HXCHECK_EQ_INT(hxq_query_status(q), status);                         \
        HXCHECK(hxq_q_exists(q, "x") == HXQ_QN_ERROR);                       \
        HXCHECK_EQ_INT(hxq_query_where(q, a), status);                       \
        HXCHECK_EQ_STR(run(d, "t", q, 1), "<invalid argument>");             \
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);                           \
    } while (0)
    SPOILED(hxq_q_cmp(q, "a..b", HXQ_EQ, hxq_v_int(1)), HXQ_E_INVALID);
    SPOILED(hxq_q_cmp(q, "", HXQ_EQ, hxq_v_int(1)), HXQ_E_INVALID);
    SPOILED(hxq_q_cmp(q, NULL, HXQ_EQ, hxq_v_int(1)), HXQ_E_INVALID);
    SPOILED(hxq_q_cmp(q, "x", (hxq_op)99, hxq_v_int(1)), HXQ_E_INVALID);
    SPOILED(hxq_q_cmp(q, "x", HXQ_EQ, hxq_v_text("\xc0\x80")), HXQ_E_INVALID);
    SPOILED(hxq_q_cmp(q, "x", HXQ_EQ, hxq_v_bytes(NULL, 1)), HXQ_E_INVALID);
    SPOILED(hxq_q_cmp(q, "x", HXQ_EQ, hxq_v_param(0)), HXQ_E_INVALID);
    {
        hxq_value bad;
        bad = hxq_v_int(1);
        bad.type = (hxq_vtype)42;
        SPOILED(hxq_q_cmp(q, "x", HXQ_EQ, bad), HXQ_E_INVALID);
    }
    SPOILED(hxq_q_in(q, "x", NULL, 2), HXQ_E_INVALID);
    SPOILED(hxq_q_not(q, 5), HXQ_E_INVALID);
    SPOILED(hxq_q_not(q, -1), HXQ_E_INVALID);
    SPOILED(hxq_q_and(q, a, 77), HXQ_E_INVALID);
    SPOILED(hxq_q_all(q, NULL, 2), HXQ_E_INVALID);
#undef SPOILED

    /* where takes only this query's nodes */
    q = nq(d);
    HXCHECK_EQ_INT(hxq_query_where(q, 0), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_where(q, HXQ_QN_ERROR), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_status(q), HXQ_OK);
    HXCHECK_EQ_INT(hxq_query_order(q, "a..", 0), HXQ_E_INVALID); /* not kept */
    HXCHECK_EQ_INT(hxq_query_order(q, NULL, 0), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_status(q), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "t", q, 1), "ar,by,f1,f15,fa,i1,mp,no,nu,s1,tr");
    /* nor another handle's queries */
    HXCHECK_EQ_STR(run(d2, "t", q, 1), "<invalid argument>");
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);

    /* nesting: 64 deep is fine, 65 is too deep */
    q = nq(d);
    n = hxq_q_cmp(q, "x", HXQ_EQ, hxq_v_int(1));
    for (i = 1; i < HXQ_QUERY_MAX_DEPTH; i++)
        n = hxq_q_not(q, n);
    HXREQUIRE(n >= 0);
    HXCHECK_EQ_INT(hxq_query_where(q, n), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "t", q, 1), "ar,by,f15,fa,mp,no,nu,s1,tr"); /* 63 nots */
    HXCHECK(hxq_q_not(q, n) == HXQ_QN_ERROR);
    HXCHECK_EQ_INT(hxq_query_status(q), HXQ_E_TOO_LARGE);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    /* and inside or inside and ...: each level counts */
    q = nq(d);
    n = hxq_q_exists(q, "x");
    for (i = 0; i < 31; i++) /* 1 + 2 * 31 = 63 deep */
        n = hxq_q_or(q, hxq_q_and(q, n, hxq_q_exists(q, "y")), hxq_q_exists(q, "x"));
    HXREQUIRE(n >= 0);
    HXCHECK_EQ_STR(set_of(d, "t", q, n), "ar,by,f1,f15,fa,i1,mp,nu,s1,tr");
    q = nq(d);
    n = hxq_q_exists(q, "x");
    for (i = 0; i < 32 && n >= 0; i++) /* 65 */
        n = hxq_q_or(q, hxq_q_and(q, n, hxq_q_exists(q, "y")), hxq_q_exists(q, "x"));
    HXCHECK(n == HXQ_QN_ERROR);
    HXCHECK_EQ_INT(hxq_query_status(q), HXQ_E_TOO_LARGE);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);

    /* a node used twice, and as its own and's two sides */
    q = nq(d);
    a = hxq_q_cmp(q, "x", HXQ_GE, hxq_v_int(1));
    n = hxq_q_and(q, a, a);
    n = hxq_q_and(q, n, n);
    HXCHECK_EQ_STR(set_of(d, "t", q, hxq_q_or(q, n, hxq_q_not(q, a))),
                   "ar,by,f1,f15,fa,i1,mp,no,nu,s1,tr");
    q2 = nq(d2);
    HXCHECK_EQ_INT(hxq_query_free(q2), HXQ_OK);

    HXCHECK_EQ_INT(hxq_docs_close(d2), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* A chain built one and at a time stays flat: memory grows linearly. */
HXTEST(long_chains_stay_flat)
{
    counting c;
    hxq_allocator al = counting_allocator(&c, -1);
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d;
    hxq_query *q;
    hxq_qn root, any;
    size_t before;
    int i;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.alloc = &al;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    d = docs_of(db);
    for (i = 0; i < 50; i++) {
        char id[16], json[32];
        snprintf(id, sizeof id, "%03d", i);
        snprintf(json, sizeof json, "{\"x\":%d}", i);
        putj(d, "c", id, json);
    }
    before = c.bytes;
    q = nq(d);
    root = hxq_q_cmp(q, "x", HXQ_GE, hxq_v_int(0));
    any = hxq_q_any(q, NULL, 0);
    for (i = 0; i < 20000; i++) {
        root = hxq_q_and(q, root, hxq_q_cmp(q, "x", HXQ_NE, hxq_v_int(i % 40)));
        any = hxq_q_or(q, any, hxq_q_cmp(q, "x", HXQ_EQ, hxq_v_int(i % 45)));
    }
    HXREQUIRE(root >= 0 && any >= 0);
    hxtests_note("%.1f bytes a term", (double)(c.bytes - before) / 40000);
    HXCHECK(c.bytes - before < 40000u * 400);
    HXCHECK_EQ_STR(set_of(d, "c", q, hxq_q_and(q, root, any)), "040,041,042,043,044");
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
    HXCHECK_EQ_INT(c.live, 0);
}

/* ---- order, limit, offset ------------------------------------------------------------------- */

static const char *ordered(hxq_docs *d, hxq_query *q)
{
    return run(d, "o", q, 0);
}

HXTEST(order_limit_offset)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    hxq_query *q;

    putj(d, "o", "a", "{\"n\":3,\"s\":\"x\"}");
    putj(d, "o", "b", "{\"n\":1,\"s\":\"y\"}");
    putj(d, "o", "c", "{\"n\":2.5,\"s\":\"x\"}");
    putj(d, "o", "d", "{\"s\":\"y\"}");
    putj(d, "o", "e", "{\"n\":\"text\",\"s\":\"x\"}");
    putj(d, "o", "f", "{\"n\":null}");
    putj(d, "o", "g", "{\"n\":true}");
    putj(d, "o", "h", "{\"n\":[1]}");
    putj(d, "o", "i", "{\"n\":{\"k\":1}}");
    putj(d, "o", "j", "{\"n\":1.0,\"s\":\"x\"}");
    putj(d, "o", "k", "{\"n\":false}");
    putj(d, "o", "l", "{\"n\":[]}");
    putj(d, "o", "m", "{\"n\":[0, 5]}");
    puthex(d, "o", "bb", "a1 61 6e 41 00"); /* {"n": h'00'} */

    q = nq(d);
    HXREQUIRE_EQ_INT(hxq_query_order(q, "n", 0), HXQ_OK);
    /* missing, null, false, true, numbers (1 and 1.0 tie: by id), text,
     * bytes, arrays, maps */
    HXCHECK_EQ_STR(ordered(d, q), "d,f,k,g,b,j,c,a,e,bb,l,m,h,i");
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);

    q = nq(d);
    HXREQUIRE_EQ_INT(hxq_query_order(q, "n", 1), HXQ_OK);
    HXCHECK_EQ_STR(ordered(d, q), "i,h,m,l,bb,e,a,c,b,j,g,k,f,d");
    HXREQUIRE_EQ_INT(hxq_query_limit(q, 3), HXQ_OK);
    HXCHECK_EQ_STR(ordered(d, q), "i,h,m");
    HXREQUIRE_EQ_INT(hxq_query_offset(q, 2), HXQ_OK);
    HXCHECK_EQ_STR(ordered(d, q), "m,l,bb");
    HXREQUIRE_EQ_INT(hxq_query_offset(q, 12), HXQ_OK);
    HXCHECK_EQ_STR(ordered(d, q), "f,d");
    HXREQUIRE_EQ_INT(hxq_query_offset(q, 14), HXQ_OK);
    HXCHECK_EQ_STR(ordered(d, q), "");
    HXREQUIRE_EQ_INT(hxq_query_offset(q, UINT64_MAX), HXQ_OK);
    HXCHECK_EQ_STR(ordered(d, q), "");
    HXREQUIRE_EQ_INT(hxq_query_limit(q, UINT64_MAX), HXQ_OK); /* the sum overflows */
    HXREQUIRE_EQ_INT(hxq_query_offset(q, 11), HXQ_OK);
    HXCHECK_EQ_STR(ordered(d, q), "k,f,d");
    HXREQUIRE_EQ_INT(hxq_query_limit(q, 0), HXQ_OK);
    HXCHECK_EQ_STR(ordered(d, q), "");
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);

    /* two keys: s, then n descending; then ids */
    q = nq(d);
    HXREQUIRE_EQ_INT(hxq_query_order(q, "s", 0), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_order(q, "n", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_where(q, hxq_q_exists(q, "s")), HXQ_OK);
    HXCHECK_EQ_STR(ordered(d, q), "e,a,c,j,b,d");
    HXREQUIRE_EQ_INT(hxq_query_limit(q, 2), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_offset(q, 3), HXQ_OK);
    HXCHECK_EQ_STR(ordered(d, q), "j,b");
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);

    /* an order on a field no document has: id order */
    q = nq(d);
    HXREQUIRE_EQ_INT(hxq_query_order(q, "nothing.here", 1), HXQ_OK);
    HXCHECK_EQ_STR(ordered(d, q), "a,b,bb,c,d,e,f,g,h,i,j,k,l,m");
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);

    /* no order: limit and offset count matches in scan order */
    q = nq(d);
    HXREQUIRE_EQ_INT(hxq_query_where(q, hxq_q_cmp(q, "s", HXQ_EQ, hxq_v_text("x"))), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "o", q, 1), "a,c,e,j");
    HXREQUIRE_EQ_INT(hxq_query_limit(q, 3), HXQ_OK);
    HXCHECK_EQ_UINT(strlen(run(d, "o", q, 1)), 5);
    HXREQUIRE_EQ_INT(hxq_query_offset(q, 2), HXQ_OK);
    HXCHECK_EQ_UINT(strlen(run(d, "o", q, 1)), 3);
    HXREQUIRE_EQ_INT(hxq_query_offset(q, 4), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "o", q, 1), "");
    HXREQUIRE_EQ_INT(hxq_query_offset(q, 0), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_limit(q, 0), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "o", q, 1), "");
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);

    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* Sorted results carry each document, read again by its key. */
HXTEST(sorted_results_carry_their_documents)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    hxq_query *q = nq(d);
    hxq_cursor *cur;
    const void *id, *doc;
    uint32_t idlen;
    size_t len;
    uint64_t n;
    int i, seen = 0;
    char json[128];
    for (i = 0; i < 300; i++) {
        snprintf(json, sizeof json, "{\"v\":%d,\"pad\":\"%0*d\"}", (i * 37) % 300, i % 50, 0);
        HXREQUIRE_EQ_INT(hxq_doc_insert_json(d, "r", json, strlen(json), &n, NULL), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_query_order(q, "v", 0), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_where(q, hxq_q_cmp(q, "v", HXQ_GE, hxq_v_int(100))), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_open(d, "r", q, &cur), HXQ_OK);
    while (hxq_cursor_next(cur, &id, &idlen, &doc, &len) == HXQ_OK) {
        void *got = NULL;
        size_t glen = 0;
        HXCHECK_EQ_UINT(idlen, 8);
        HXREQUIRE_EQ_INT(hxq_doc_get(d, "r", id, idlen, &got, &glen), HXQ_OK);
        HXCHECK(glen == len && memcmp(got, doc, len) == 0);
        hxq_doc_free(d, got);
        /* v = ((id - 1) * 37) % 300 and comes out 100, 101, ... */
        {
            uint64_t v = 0;
            int k;
            for (k = 0; k < 8; k++)
                v = v << 8 | ((const uint8_t *)id)[k];
            HXCHECK_EQ_UINT(((v - 1) * 37) % 300, 100 + (unsigned)seen);
        }
        seen++;
    }
    HXCHECK_EQ_INT(seen, 200);
    hxq_cursor_close(cur);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* ---- the busy rules, bad documents ---------------------------------------------------------- */

HXTEST(busy_rules)
{
    hxq_db *db = open_ram();
    hxq_docs *d = docs_of(db);
    hxq_query *q = nq(d), *q2 = nq(d);
    hxq_cursor *c1, *c2;
    class_docs(d);

    HXREQUIRE_EQ_INT(hxq_query_order(q, "x", 0), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_query_open(d, "t", q, &c1), HXQ_OK);  /* sorted */
    HXREQUIRE_EQ_INT(hxq_query_open(d, "t", q2, &c2), HXQ_OK); /* scan order */
    HXCHECK_EQ_INT(hxq_doc_put_json(d, "t", "new", 3, "{}", 2, NULL), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_doc_delete(d, "t", "i1", 2), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_coll_drop(d, "t"), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_query_where(q, 0), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_query_order(q, "x", 0), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_query_limit(q, 1), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_query_offset(q, 1), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_query_free(q2), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_E_BUSY);
    hxq_cursor_close(c1);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXCHECK_EQ_INT(hxq_doc_delete(d, "t", "i1", 2), HXQ_E_BUSY); /* c2 still */
    hxq_cursor_close(c2);
    HXCHECK_EQ_INT(hxq_doc_delete(d, "t", "i1", 2), HXQ_OK);
    /* a query left keeps the handle open */
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_query_free(q2), HXQ_OK);
    hxq_cursor_close(NULL);
    HXCHECK_EQ_INT(hxq_cursor_next(NULL, NULL, NULL, NULL, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_open(d, "t", NULL, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_query_open(NULL, "t", NULL, &c1), HXQ_E_INVALID);
    HXCHECK(c1 == NULL);
    HXCHECK_EQ_INT(hxq_query_open(d, "", NULL, &c1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

HXTEST(malformed_documents_are_corrupt)
{
    hxq_db *db = open_ram();
    hxq_docs *d;
    hxq_query *q;
    static const uint8_t key[] = { 0, 'd', 'b', 'a', 'd', 0, 'z' };
    static const uint8_t cut[] = { 0xA2, 0x61, 0x61, 0x01, 0x61, 0x78 }; /* {"a":1,"x": */
    HXREQUIRE_EQ_INT(hxq__put_raw(db, key, sizeof key, cut, sizeof cut), HXQ_OK);
    d = docs_of(db);
    putj(d, "bad", "y", "{\"a\":2,\"x\":3}");

    HXCHECK_EQ_STR(run(d, "bad", NULL, 1), "y,z"); /* a scan does not look */
    HXCHECK_EQ_STR(cmp_set(d, "bad", "a", HXQ_EQ, hxq_v_int(2)), "y"); /* nor need to */
    HXCHECK_EQ_STR(cmp_set(d, "bad", "x", HXQ_EQ, hxq_v_int(3)), "<corrupt data>");
    q = nq(d);
    HXREQUIRE_EQ_INT(hxq_query_order(q, "x", 0), HXQ_OK);
    HXCHECK_EQ_STR(run(d, "bad", q, 0), "<corrupt data>");
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* ---- random documents and filters against a model ------------------------------------------- */

/* Candidate values, in their order: equal ones share a rank. */
typedef struct pv
{
    char t;        /* n b i u f t y (bytes); a m: arrays and maps, as hex */
    int rank;
    int64_t i;
    uint64_t u;
    double f;
    const char *s; /* text, bytes, or hex */
    size_t sn;
} pv;

static const pv pool[] = {
    { 'n', 0, 0, 0, 0, NULL, 0 },
    { 'b', 1, 0, 0, 0, NULL, 0 },
    { 'b', 2, 1, 0, 0, NULL, 0 },
    { 'f', 3, 0, 0, -1e300, NULL, 0 },
    { 'i', 4, INT64_MIN, 0, 0, NULL, 0 },
    { 'f', 4, 0, 0, -9223372036854775808.0, NULL, 0 },
    { 'i', 5, -1, 0, 0, NULL, 0 },
    { 'f', 6, 0, 0, -0.5, NULL, 0 },
    { 'i', 7, 0, 0, 0, NULL, 0 },
    { 'f', 7, 0, 0, -0.0, NULL, 0 },
    { 'f', 8, 0, 0, 0.5, NULL, 0 },
    { 'i', 9, 1, 0, 0, NULL, 0 },
    { 'f', 9, 0, 0, 1.0, NULL, 0 },
    { 'u', 9, 0, 1, 0, NULL, 0 },
    { 'i', 10, 9007199254740992LL, 0, 0, NULL, 0 },
    { 'f', 10, 0, 0, 9007199254740992.0, NULL, 0 },
    { 'i', 11, 9007199254740993LL, 0, 0, NULL, 0 },
    { 'u', 12, 0, UINT64_MAX, 0, NULL, 0 },
    { 'f', 13, 0, 0, 18446744073709551616.0, NULL, 0 },
    { 'f', 14, 0, 0, INFINITY, NULL, 0 },
    { 'f', 15, 0, 0, NAN, NULL, 0 },
    { 't', 16, 0, 0, 0, "", 0 },
    { 't', 17, 0, 0, 0, "a", 1 },
    { 't', 18, 0, 0, 0, "ab", 2 },
    { 't', 19, 0, 0, 0, "b", 1 },
    { 't', 20, 0, 0, 0, "\xc3\xa9", 2 },
    { 'y', 21, 0, 0, 0, "", 0 },
    { 'y', 22, 0, 0, 0, "\0", 1 },
    { 'y', 23, 0, 0, 0, "\0\1", 2 },
    { 'y', 24, 0, 0, 0, "\1", 1 },
    { 'a', 25, 0, 0, 0, "80", 0 },
    { 'a', 26, 0, 0, 0, "8101", 0 },
    { 'a', 26, 0, 0, 0, "81f93c00", 0 },
    { 'a', 27, 0, 0, 0, "820102", 0 },
    { 'a', 28, 0, 0, 0, "8102", 0 },
    { 'm', 29, 0, 0, 0, "a0", 0 },
    { 'm', 30, 0, 0, 0, "a1616101", 0 },
    { 'm', 31, 0, 0, 0, "a1616102", 0 },
    { 'm', 32, 0, 0, 0, "a1616201", 0 },
};
#define NPOOL ((int)(sizeof pool / sizeof pool[0]))
#define NOPERAND 30 /* the first 30 can be operands (not arrays, maps) */

/* The operands as the QL writes them. */
static const char *const pool_ql[NOPERAND] = {
    "null", "false", "TRUE", "-1e300", "-9223372036854775808",
    "-9223372036854775808.0", "-1", "-0.5", "0", "-0.0", "0.5", "1", "1.0", "1",
    "9007199254740992", "9007199254740992.0", "9007199254740993",
    "18446744073709551615", "18446744073709551616", "inf", "NaN",
    "\"\"", "\"a\"", "\"ab\"", "\"\\u0062\"", "\"\\u00e9\"",
    "h\"\"", "h\"00\"", "h\"0001\"", "H\"01\"",
};

static int pv_class(int k)
{
    switch (pool[k].t) {
    case 'n': return 1;
    case 'b': return 2;
    case 'i': case 'u': case 'f': return 3;
    case 't': return 4;
    case 'y': return 5;
    case 'a': return 6;
    default: return 7;
    }
}

static hxq_value pv_value(int k)
{
    const pv *p = &pool[k];
    switch (p->t) {
    case 'n': return hxq_v_null();
    case 'b': return hxq_v_bool((int)p->i);
    case 'i': return hxq_v_int(p->i);
    case 'u': return hxq_v_uint(p->u);
    case 'f': return hxq_v_float(p->f);
    case 't': return hxq_v_textn(p->s, p->sn);
    default: return hxq_v_bytes(p->s, p->sn);
    }
}

typedef struct wbuf
{
    uint8_t b[512];
    size_t n;
} wbuf;

static void w_head(wbuf *w, int major, uint64_t arg)
{
    int k;
    if (arg < 24) {
        w->b[w->n++] = (uint8_t)(major << 5 | arg);
        return;
    }
    w->b[w->n++] = (uint8_t)(major << 5 | 27);
    for (k = 7; k >= 0; k--) /* wide on purpose: the store canonicalises */
        w->b[w->n++] = (uint8_t)(arg >> (8 * k));
}

static void w_value(wbuf *w, int k)
{
    const pv *p = &pool[k];
    uint64_t u;
    int i;
    switch (p->t) {
    case 'n': w->b[w->n++] = 0xF6; break;
    case 'b': w->b[w->n++] = p->i ? 0xF5 : 0xF4; break;
    case 'i':
        if (p->i >= 0)
            w_head(w, 0, (uint64_t)p->i);
        else
            w_head(w, 1, (uint64_t)(-(p->i + 1)));
        break;
    case 'u': w_head(w, 0, p->u); break;
    case 'f':
        memcpy(&u, &p->f, 8);
        w->b[w->n++] = 0xFB;
        for (i = 7; i >= 0; i--)
            w->b[w->n++] = (uint8_t)(u >> (8 * i));
        break;
    case 't':
    case 'y':
        w_head(w, p->t == 't' ? 3 : 2, p->sn);
        memcpy(w->b + w->n, p->s, p->sn);
        w->n += p->sn;
        break;
    default:
        w->n += unhex(p->s, w->b + w->n);
        break;
    }
}

static void w_text(wbuf *w, const char *s)
{
    w_head(w, 3, strlen(s));
    memcpy(w->b + w->n, s, strlen(s));
    w->n += strlen(s);
}

#define NDOC 120
#define NPATH 4
static const char *const paths[NPATH] = { "a", "b", "n.x", "c" };

typedef struct mdoc
{
    uint8_t id[8];
    uint32_t idlen; /* 0: replaced by a later document with its id */
    int f[NPATH];   /* pool index, or -1 */
    int nkind;      /* n: none, a map with x, a map without, a number */
    int dead;       /* deleted */
} mdoc;

static mdoc model[NDOC];
static uint32_t rng;

static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

/* New random fields for document i. */
static void fill_doc(int i)
{
    mdoc *m = &model[i];
    int k;
    for (k = 0; k < NPATH; k++)
        m->f[k] = -1;
    m->nkind = (int)(rnd() % 4);
    if (rnd() % 5)
        m->f[0] = (int)(rnd() % NPOOL);
    if (rnd() % 5)
        m->f[1] = (int)(rnd() % NPOOL);
    if (m->nkind == 1)
        m->f[2] = (int)(rnd() % NPOOL);
}

/* Document i, as CBOR (deliberately not canonical: wide heads). */
static void encode_doc(int i, wbuf *w)
{
    const mdoc *m = &model[i];
    int nkeys = (m->f[0] >= 0) + (m->f[1] >= 0) + (m->nkind != 0);
    w->n = 0;
    w_head(w, 5, (uint64_t)nkeys);
    if (m->nkind) { /* written first: the store sorts the keys */
        w_text(w, "n");
        if (m->nkind == 1) {
            w_head(w, 5, 2);
            w_text(w, "x");
            w_value(w, m->f[2]);
            w_text(w, "y");
            w_value(w, 0);
        } else if (m->nkind == 2) {
            w_head(w, 5, 1);
            w_text(w, "z");
            w_value(w, 1);
        } else {
            w_value(w, 8);
        }
    }
    if (m->f[1] >= 0) {
        w_text(w, "b");
        w_value(w, m->f[1]);
    }
    if (m->f[0] >= 0) {
        w_text(w, "a");
        w_value(w, m->f[0]);
    }
}

static void write_doc(hxq_docs *d, int i)
{
    wbuf w;
    encode_doc(i, &w);
    HXREQUIRE_EQ_INT(hxq_doc_put(d, "r", model[i].id, model[i].idlen, w.b, w.n), HXQ_OK);
}

/* NDOC random documents, into each of d[0..nd). */
static void make_docs_in(hxq_docs **d, int nd)
{
    int i, k;
    for (i = 0; i < NDOC; i++) {
        mdoc *m = &model[i];
        if (i % 3 == 0) {
            hxq_doc_id((uint64_t)(i + 1) * 7919, m->id);
            m->idlen = 8;
        } else {
            m->idlen = (uint32_t)snprintf((char *)m->id, sizeof m->id, "k%d", (int)(rnd() % 100000));
        }
        m->dead = 0;
        fill_doc(i);
        /* an id seen twice replaces the document */
        for (k = 0; k < i; k++)
            if (model[k].idlen == m->idlen && memcmp(model[k].id, m->id, m->idlen) == 0)
                model[k].idlen = 0;
        for (k = 0; k < nd; k++)
            write_doc(d[k], i);
    }
}

static void make_docs(hxq_docs *d)
{
    make_docs_in(&d, 1);
}

/* The model's filter tree. */
enum { M_CMP, M_IN, M_EXISTS, M_AND, M_OR, M_NOT };
typedef struct mnode
{
    int kind, op, path, nv, nk;
    int v[3];
    int kid[3];
} mnode;

static mnode mn[4096];
static int param_of[4096][3]; /* node, operand: its parameter, or 0 */
static int nmn;
static int binds[64]; /* parameter i: pool index */
static int nbind;

static hxq_value operand_for(hxq_query *q, int k, int *use_param)
{
    (void)q;
    if (nbind < 63 && rnd() % 4 == 0) {
        binds[++nbind] = k;
        *use_param = 1;
        return hxq_v_param((uint32_t)nbind);
    }
    *use_param = 0;
    return pv_value(k);
}

/* A random filter, built in both: its model node through *m. */
static hxq_qn gen_filter(hxq_query *q, int depth, int *m)
{
    mnode *x = &mn[*m = nmn++];
    int r = (int)(rnd() % 10), i, p;
    memset(x, 0, sizeof *x);
    memset(param_of[*m], 0, sizeof param_of[*m]);
    if (depth == 0 || r < 4) {
        x->path = (int)(rnd() % NPATH);
        r = (int)(rnd() % 8);
        if (r < 5) {
            hxq_value v;
            x->kind = M_CMP;
            x->op = (int)(rnd() % 6);
            x->v[0] = (int)(rnd() % NOPERAND);
            v = operand_for(q, x->v[0], &p);
            param_of[*m][0] = p ? nbind : 0;
            return hxq_q_cmp(q, paths[x->path], (hxq_op)x->op, v);
        }
        if (r < 7) {
            hxq_value v[3];
            x->kind = M_IN;
            x->nv = (int)(rnd() % 4);
            for (i = 0; i < x->nv; i++) {
                x->v[i] = (int)(rnd() % NOPERAND);
                v[i] = operand_for(q, x->v[i], &p);
                param_of[*m][i] = p ? nbind : 0;
            }
            return hxq_q_in(q, paths[x->path], v, (uint32_t)x->nv);
        }
        x->kind = M_EXISTS;
        return hxq_q_exists(q, paths[x->path]);
    }
    if (r < 6) {
        int kid;
        hxq_qn n;
        x->kind = M_NOT;
        x->nk = 1;
        n = gen_filter(q, depth - 1, &kid);
        mn[*m].kid[0] = kid;
        return hxq_q_not(q, n);
    } else {
        hxq_qn k[3];
        int kind = r < 8 ? M_AND : M_OR, nk = (int)(rnd() % 4);
        x->kind = kind;
        x->nk = nk;
        for (i = 0; i < nk; i++) {
            int kid;
            k[i] = gen_filter(q, depth - 1, &kid);
            mn[*m].kid[i] = kid;
        }
        if (nk == 2 && rnd() % 2)
            return kind == M_AND ? hxq_q_and(q, k[0], k[1]) : hxq_q_or(q, k[0], k[1]);
        return kind == M_AND ? hxq_q_all(q, k, (uint32_t)nk) : hxq_q_any(q, k, (uint32_t)nk);
    }
}

/* The model node as QL text, appended at *at. Parameters as ?N, in the
 * order gen_filter numbered them. */
static const char *const op_ql[6] = { "=", "!=", "<", "<=", ">", ">=" };

static void render(int i, char *out, size_t cap, size_t *at)
{
    const mnode *x = &mn[i];
    int k;
#define PUT(...) (*at += (size_t)snprintf(out + *at, cap - *at, __VA_ARGS__))
    switch (x->kind) {
    case M_AND:
    case M_OR:
        if (x->nk == 0) {
            PUT(x->kind == M_AND ? "(exists(a) or not exists(a))"
                                 : "(exists(a)and not exists(a))");
            return;
        }
        PUT("(");
        for (k = 0; k < x->nk; k++) {
            if (k)
                PUT(x->kind == M_AND ? (k % 2 ? " and " : " AND ") : (k % 2 ? " or\n" : " Or "));
            render(x->kid[k], out, cap, at);
        }
        PUT(")");
        return;
    case M_NOT:
        PUT("not ");
        render(x->kid[0], out, cap, at);
        return;
    case M_EXISTS:
        PUT("exists( %s )", paths[x->path]);
        return;
    case M_IN:
        PUT("%s in [", paths[x->path]);
        for (k = 0; k < x->nv; k++) {
            if (param_of[i][k])
                PUT("%s?%d", k ? ", " : "", param_of[i][k]);
            else
                PUT("%s%s", k ? ", " : "", pool_ql[x->v[k]]);
        }
        PUT("]");
        return;
    default:
        PUT("%s%s", paths[x->path], op_ql[x->op]);
        if (param_of[i][0])
            PUT(" ?%d", param_of[i][0]);
        else
            PUT(" %s", pool_ql[x->v[0]]);
        return;
    }
#undef PUT
}

static int m_eval(int i, const mdoc *doc)
{
    const mnode *x = &mn[i];
    int f, k;
    switch (x->kind) {
    case M_AND:
        for (k = 0; k < x->nk; k++)
            if (!m_eval(x->kid[k], doc))
                return 0;
        return 1;
    case M_OR:
        for (k = 0; k < x->nk; k++)
            if (m_eval(x->kid[k], doc))
                return 1;
        return 0;
    case M_NOT:
        return !m_eval(x->kid[0], doc);
    default:
        break;
    }
    f = doc->f[x->path];
    if (x->kind == M_EXISTS)
        return f >= 0;
    if (x->kind == M_IN) {
        for (k = 0; k < x->nv; k++)
            if (f >= 0 && pv_class(f) == pv_class(x->v[k]) && pool[f].rank == pool[x->v[k]].rank)
                return 1;
        return 0;
    }
    if (f < 0 || pv_class(f) != pv_class(x->v[0]))
        return x->op == HXQ_NE;
    {
        int a = pool[f].rank, b = pool[x->v[0]].rank;
        switch (x->op) {
        case HXQ_EQ: return a == b;
        case HXQ_NE: return a != b;
        case HXQ_LT: return a < b;
        case HXQ_LE: return a <= b;
        case HXQ_GT: return a > b;
        default:     return a >= b;
        }
    }
}

static int nord, ord_path[2], ord_desc[2];

static int m_order(const void *pa, const void *pb)
{
    const mdoc *a = *(const mdoc *const *)pa, *b = *(const mdoc *const *)pb;
    int k, c;
    uint32_t n;
    for (k = 0; k < nord; k++) {
        int fa = a->f[ord_path[k]], fb = b->f[ord_path[k]];
        int ra = fa < 0 ? -1 : pool[fa].rank, rb = fb < 0 ? -1 : pool[fb].rank;
        c = ra < rb ? -1 : ra > rb;
        if (ord_desc[k])
            c = -c;
        if (c)
            return c;
    }
    n = a->idlen < b->idlen ? a->idlen : b->idlen;
    c = memcmp(a->id, b->id, n);
    if (c)
        return c;
    return a->idlen < b->idlen ? -1 : a->idlen > b->idlen;
}

static void show_list(const mdoc *const *l, size_t n, char *out, size_t cap)
{
    size_t i, at = 0;
    out[0] = 0;
    for (i = 0; i < n; i++) {
        char b[64];
        show_id(l[i]->id, l[i]->idlen, b, sizeof b);
        at += (size_t)snprintf(out + at, cap - at, "%s%s", i ? "," : "", b);
    }
}

static int show_cmp(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

/* The ids of the model documents where node m holds, as run() shows a set. */
static void m_set(int m, int negate, char *out, size_t cap)
{
    char ids[NDOC][24];
    size_t n = 0, i, at = 0;
    int k;
    for (k = 0; k < NDOC; k++)
        if (model[k].idlen && !model[k].dead && (m < 0 || m_eval(m, &model[k]) != negate))
            show_id(model[k].id, model[k].idlen, ids[n++], 24);
    qsort(ids, n, 24, show_cmp);
    out[0] = 0;
    for (i = 0; i < n; i++)
        at += (size_t)snprintf(out + at, cap - at, "%s%s", i ? "," : "", ids[i]);
}

HXTEST(random_filters_against_a_model, .timeout_ms = 120000)
{
    static char want[8200], got[8200];
    int round, t, checked = 0, nonempty = 0, parsed = 0;
    for (round = 0; round < 6; round++) {
        /* rounds 4 and 5: the ordered index built, so scans walk the
         * collection's keys alone, in id order */
        hxq_db *db = open_ram_flags(round >= 4 ? HXQ_OPEN_ORDERED : 0);
        hxq_docs *d = docs_of(db);
        rng = 0x9E3779B9u ^ (uint32_t)round * 7919u;
        if (round >= 4)
            neighbours(d);
        make_docs(d);
        for (t = 0; t < 400; t++) {
            hxq_query *q = nq(d);
            hxq_qn f;
            int m, i, use_order = (int)(rnd() % 2);
            uint64_t limit = 0, offset = 0;
            int has_limit = 0;
            nmn = 0;
            nbind = 0;
            f = gen_filter(q, 4, &m);
            HXREQUIRE(f >= 0);
            HXREQUIRE_EQ_INT(hxq_query_where(q, f), HXQ_OK);
            for (i = 1; i <= nbind; i++)
                HXREQUIRE_EQ_INT(hxq_query_bind(q, (uint32_t)i, pv_value(binds[i])), HXQ_OK);

            /* the set it selects */
            m_set(m, 0, want, sizeof want);
            snprintf(got, sizeof got, "%s", run(d, "r", q, 1));
            HXCHECK_EQ_STR(got, want);
            if (strcmp(got, want) != 0)
                break;
            nonempty += got[0] != 0;
            checked++;

            /* f and not f: nothing; f or not f: everything */
            {
                hxq_qn nf = hxq_q_not(q, f);
                HXREQUIRE_EQ_INT(hxq_query_where(q, hxq_q_and(q, f, nf)), HXQ_OK);
                HXCHECK_EQ_STR(run(d, "r", q, 1), "");
                HXREQUIRE_EQ_INT(hxq_query_where(q, hxq_q_or(q, nf, f)), HXQ_OK);
                m_set(-1, 0, want, sizeof want);
                HXCHECK_EQ_STR(run(d, "r", q, 1), want);
                HXREQUIRE_EQ_INT(hxq_query_where(q, nf), HXQ_OK);
                m_set(m, 1, want, sizeof want);
                HXCHECK_EQ_STR(run(d, "r", q, 1), want);
                HXREQUIRE_EQ_INT(hxq_query_where(q, f), HXQ_OK);
            }

            /* ordered, limited, offset */
            nord = use_order ? 1 + (int)(rnd() % 2) : 0;
            for (i = 0; i < nord; i++) {
                ord_path[i] = (int)(rnd() % NPATH);
                ord_desc[i] = (int)(rnd() % 2);
                HXREQUIRE_EQ_INT(hxq_query_order(q, paths[ord_path[i]], ord_desc[i]), HXQ_OK);
            }
            if (rnd() % 2) {
                has_limit = 1;
                limit = rnd() % 25;
                HXREQUIRE_EQ_INT(hxq_query_limit(q, limit), HXQ_OK);
            }
            if (rnd() % 2) {
                offset = rnd() % 25;
                HXREQUIRE_EQ_INT(hxq_query_offset(q, offset), HXQ_OK);
            }
            {
                const mdoc *l[NDOC];
                size_t n = 0, from, to;
                int k;
                for (k = 0; k < NDOC; k++)
                    if (model[k].idlen && !model[k].dead && m_eval(m, &model[k]))
                        l[n++] = &model[k];
                qsort(l, n, sizeof *l, m_order);
                from = offset < n ? (size_t)offset : n;
                to = has_limit && limit < n - from ? from + (size_t)limit : n;
                if (nord) {
                    show_list(l + from, to - from, want, sizeof want);
                    HXCHECK_EQ_STR(run(d, "r", q, 0), want);
                } else {
                    /* scan order is not ours to know: count, and all from the set */
                    char all[8192];
                    char *tok = got, *end;
                    size_t cnt = 0;
                    m_set(m, 0, all, sizeof all);
                    snprintf(got, sizeof got, "%s,", run(d, "r", q, 1));
                    snprintf(want, sizeof want, ",%s,", all);
                    while (got[0] != ',' && (end = strchr(tok, ',')) != NULL) {
                        char needle[48];
                        *end = 0;
                        cnt++;
                        snprintf(needle, sizeof needle, ",%.40s,", tok);
                        HXCHECK(strstr(want, needle) != NULL);
                        tok = end + 1;
                        if (!*tok)
                            break;
                    }
                    HXCHECK_EQ_UINT(cnt, to - from);
                }
            }
            /* the same query in the QL gives the same results, in order */
            {
                static char text[16384];
                size_t at = 0, err = 0;
                const char *msg = NULL;
                hxq_query *q2 = NULL;
                hxq_status s;
                render(m, text, sizeof text, &at);
                for (i = 0; i < nord; i++)
                    at += (size_t)snprintf(text + at, sizeof text - at, "%s%s%s",
                                           i ? ", " : " order by ", paths[ord_path[i]],
                                           ord_desc[i] ? " desc" : rnd() % 2 ? " asc" : "");
                if (has_limit)
                    at += (size_t)snprintf(text + at, sizeof text - at, " limit %llu",
                                           (unsigned long long)limit);
                if (offset || rnd() % 2)
                    at += (size_t)snprintf(text + at, sizeof text - at, " offset %llu",
                                           (unsigned long long)offset);
                s = hxq_query_parse(d, text, at, &q2, &err, &msg);
                HXCHECK_EQ_INT(s, HXQ_OK);
                if (s != HXQ_OK) {
                    hxtests_note("%s at %zu: %s", msg ? msg : "?", err, text);
                    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
                    break;
                }
                for (i = 1; i <= nbind; i++)
                    HXREQUIRE_EQ_INT(hxq_query_bind(q2, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
                snprintf(want, sizeof want, "%s", run(d, "r", q, 0));
                HXCHECK_EQ_STR(run(d, "r", q2, 0), want);
                HXCHECK_EQ_INT(hxq_query_free(q2), HXQ_OK);
                parsed++;
            }
            HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
        }
        HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
        hxq_close(db);
    }
    hxtests_note("%d filters checked, %d of them selecting something; %d parsed from text",
                 checked, nonempty, parsed);
}

/* ---- indexes: the same results ----------------------------------------------------------- */

/*
 * Two databases with the same documents, one with indexes on a, b and
 * n.x: every random query (written in the QL, run on both) gives the
 * same results, and the model's. Documents are rewritten and deleted as
 * it goes, so the indexes are kept up to date; the indexed handle is
 * reopened and compacted now and then, so they are built again.
 */
HXTEST(indexes_give_the_same_results, .timeout_ms = 300000)
{
    static char text[16384], want[8200], got[8200], plain[8200];
    int round, t, i, used = 0, grouped = 0, queries = 0, writes = 0;
    for (round = 0; round < 4; round++) {
        /* round 3: both with the ordered index (the indexed one builds its
         * indexes from the collection's keys alone) */
        hxq_db *db1 = open_ram_flags(round == 3 ? HXQ_OPEN_ORDERED : 0),
               *db2 = open_ram_flags(round == 3 ? HXQ_OPEN_ORDERED : 0);
        hxq_docs *d[2];
        d[0] = docs_of(db1);
        d[1] = docs_of(db2);
        if (round == 3) {
            neighbours(d[0]);
            neighbours(d[1]);
        }
        rng = 0x51ED270Bu ^ (uint32_t)round * 104729u;
        if (round != 1) /* declared before the documents, or after */
            for (i = 0; i < 3; i++)
                HXREQUIRE_EQ_INT(hxq_index_create(d[1], "r", paths[i]), HXQ_OK);
        make_docs_in(d, 2);
        if (round == 1)
            for (i = 0; i < 3; i++)
                HXREQUIRE_EQ_INT(hxq_index_create(d[1], "r", paths[i]), HXQ_OK);
        for (t = 0; t < 600; t++) {
            hxq_query *q1, *q2 = NULL;
            hxq_qn f;
            hxq_cursor *cur;
            const char *ixp;
            size_t at = 0, err = 0;
            const char *msg = NULL;
            int m, mode, has_limit = 0, nord_here;
            uint64_t limit = 0, offset = 0;

            if (t % 20 == 19) { /* writes: rewrite, delete, bring back */
                for (i = 0; i < 8; i++) {
                    int k = (int)(rnd() % NDOC), j;
                    if (!model[k].idlen)
                        continue;
                    if (!model[k].dead && rnd() % 3 == 0) {
                        model[k].dead = 1;
                        for (j = 0; j < 2; j++)
                            HXREQUIRE_EQ_INT(hxq_doc_delete(d[j], "r", model[k].id,
                                                            model[k].idlen), HXQ_OK);
                    } else {
                        model[k].dead = 0;
                        fill_doc(k);
                        for (j = 0; j < 2; j++)
                            write_doc(d[j], k);
                    }
                    writes++;
                }
            }
            if (t % 150 == 149) { /* indexes built again from the store */
                HXREQUIRE_EQ_INT(hxq_docs_close(d[1]), HXQ_OK);
                d[1] = docs_of(db2);
            }
            if (t % 200 == 99)
                HXREQUIRE_EQ_INT(hxq_docs_compact(d[1]), HXQ_OK);

            q1 = nq(d[0]);
            nmn = 0;
            nbind = 0;
            f = gen_filter(q1, 3, &m);
            HXREQUIRE(f >= 0);
            HXREQUIRE_EQ_INT(hxq_query_where(q1, f), HXQ_OK);
            /* more conditions an index can use */
            if (rnd() % 2) {
                int p = (int)(rnd() % 3), v = (int)(rnd() % NOPERAND), op = (int)(rnd() % 6);
                mnode *x = &mn[nmn];
                memset(x, 0, sizeof *x);
                memset(param_of[nmn], 0, sizeof param_of[nmn]);
                x->kind = M_CMP;
                x->path = p;
                x->op = op == HXQ_NE ? HXQ_EQ : op;
                x->v[0] = v;
                mn[nmn + 1].kind = M_AND;
                mn[nmn + 1].nk = 2;
                mn[nmn + 1].kid[0] = m;
                mn[nmn + 1].kid[1] = nmn;
                memset(param_of[nmn + 1], 0, sizeof param_of[nmn + 1]);
                f = hxq_q_and(q1, f, hxq_q_cmp(q1, paths[p], (hxq_op)x->op, pv_value(v)));
                HXREQUIRE_EQ_INT(hxq_query_where(q1, f), HXQ_OK);
                m = nmn + 1;
                nmn += 2;
            }
            for (i = 1; i <= nbind; i++)
                HXREQUIRE_EQ_INT(hxq_query_bind(q1, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
            at = 0;
            render(m, text, sizeof text, &at);
            nord = (int)(rnd() % 3);
            for (i = 0; i < nord; i++) {
                ord_path[i] = (int)(rnd() % NPATH);
                ord_desc[i] = (int)(rnd() % 2);
                HXREQUIRE_EQ_INT(hxq_query_order(q1, paths[ord_path[i]], ord_desc[i]), HXQ_OK);
                at += (size_t)snprintf(text + at, sizeof text - at, "%s%s%s",
                                       i ? ", " : " order by ", paths[ord_path[i]],
                                       ord_desc[i] ? " desc" : "");
            }
            if (rnd() % 2) {
                has_limit = 1;
                limit = rnd() % 15;
                HXREQUIRE_EQ_INT(hxq_query_limit(q1, limit), HXQ_OK);
                at += (size_t)snprintf(text + at, sizeof text - at, " limit %d", (int)limit);
            }
            if (rnd() % 3 == 0) {
                offset = rnd() % 15;
                HXREQUIRE_EQ_INT(hxq_query_offset(q1, offset), HXQ_OK);
                at += (size_t)snprintf(text + at, sizeof text - at, " offset %d", (int)offset);
            }
            nord_here = nord;
            HXREQUIRE_EQ_INT(hxq_query_parse(d[1], text, at, &q2, &err, &msg), HXQ_OK);
            for (i = 1; i <= nbind; i++)
                HXREQUIRE_EQ_INT(hxq_query_bind(q2, (uint32_t)i, pv_value(binds[i])), HXQ_OK);

            HXREQUIRE_EQ_INT(hxq_query_open(d[1], "r", q2, &cur), HXQ_OK);
            ixp = hxq__cursor_plan(cur, &mode, NULL);
            used += ixp != NULL;
            grouped += mode == 2;
            hxq_cursor_close(cur);

            snprintf(plain, sizeof plain, "%s", run(d[0], "r", q1, nord_here == 0));
            snprintf(got, sizeof got, "%s", run(d[1], "r", q2, nord_here == 0));
            if (nord_here || (!has_limit && !offset)) {
                HXCHECK_EQ_STR(got, plain);
            } else { /* in no order, limit and offset may take other ones */
                size_t n1 = 0, n2 = 0, k;
                char all[8000];
                for (k = 0; plain[k]; k++)
                    n1 += plain[k] == ',';
                for (k = 0; got[k]; k++)
                    n2 += got[k] == ',';
                HXCHECK_EQ_UINT(n1 + (plain[0] != 0), n2 + (got[0] != 0));
                m_set(m, 0, all, sizeof all);
                snprintf(want, sizeof want, ",%s,", all);
                {
                    char *tok = got, *end;
                    while (*tok && (end = strchr(tok, ',')) != NULL) {
                        char needle[48];
                        *end = 0;
                        snprintf(needle, sizeof needle, ",%.40s,", tok);
                        HXCHECK(strstr(want, needle) != NULL);
                        tok = end + 1;
                    }
                    if (*tok) {
                        char needle[48];
                        snprintf(needle, sizeof needle, ",%.40s,", tok);
                        HXCHECK(strstr(want, needle) != NULL);
                    }
                }
            }
            if (!has_limit && !offset) { /* and the model agrees */
                if (nord_here) {
                    const mdoc *l[NDOC];
                    size_t n = 0;
                    int k;
                    for (k = 0; k < NDOC; k++)
                        if (model[k].idlen && !model[k].dead && m_eval(m, &model[k]))
                            l[n++] = &model[k];
                    qsort(l, n, sizeof *l, m_order);
                    show_list(l, n, want, sizeof want);
                } else {
                    m_set(m, 0, want, sizeof want);
                }
                HXCHECK_EQ_STR(got, want);
            }
            if (strcmp(got, plain) != 0 && (nord_here || (!has_limit && !offset))) {
                hxtests_note("query: %s", text);
                break;
            }
            queries++;
            HXCHECK_EQ_INT(hxq_query_free(q1), HXQ_OK);
            HXCHECK_EQ_INT(hxq_query_free(q2), HXQ_OK);
        }
        HXCHECK_EQ_INT(hxq_docs_close(d[0]), HXQ_OK);
        HXCHECK_EQ_INT(hxq_docs_close(d[1]), HXQ_OK);
        hxq_close(db1);
        hxq_close(db2);
    }
    hxtests_note("%d queries (%d through an index, %d of them in its order), %d writes",
                 queries, used, grouped, writes);
    HXCHECK(used > queries / 4);
    HXCHECK(grouped > queries / 20);
}

/* ---- allocation failure ------------------------------------------------------------------------ */

static char exp_sorted[512], exp_plain[512], exp_scan[512];

/* All of a cursor's ids, retrying a next that ran out of memory once (in
 * once mode the retry must work). NULL out on another failure. */
static int drain(hxq_cursor *cur, char *out, size_t cap, int once, int *nomems)
{
    const void *id;
    uint32_t idlen;
    size_t at = 0;
    hxq_status s;
    int first = 1;
    out[0] = 0;
    for (;;) {
        char b[64];
        s = hxq_cursor_next(cur, &id, &idlen, NULL, NULL);
        if (s == HXQ_E_NOMEM) {
            (*nomems)++;
            if (!once)
                return 0;
            continue;
        }
        if (s != HXQ_OK)
            break;
        show_id((const uint8_t *)id, idlen, b, sizeof b);
        at += (size_t)snprintf(out + at, cap - at, "%s%s", first ? "" : ",", b);
        first = 0;
    }
    HXCHECK_EQ_INT(s, HXQ_NOT_FOUND);
    return s == HXQ_NOT_FOUND;
}

/* Run the script with allocation `fail` failing (and on, unless once).
 * Returns whether nothing failed. */
static int qscript(long fail, int once, int record)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, -1);
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    hxq_query *q = NULL, *q2 = NULL;
    hxq_cursor *cur = NULL;
    hxq_status s;
    int nomems = 0, i, spoiled = 0;
    char out[512];
    hxq_value in[3];
    hxq_qn n1, n2, n3, root;

    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.alloc = &a;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    for (i = 0; i < 30; i++) {
        char id[16], json[96];
        snprintf(id, sizeof id, "d%02d", i);
        snprintf(json, sizeof json, "{\"a\":%d,\"b\":\"%s\",\"n\":{\"x\":%d},\"pad\":\"%0*d\"}",
                 i % 7, i % 3 ? "x" : "y", i % 4, 1 + i % 40, 0);
        putj(d, "c", id, json);
    }
    /* from here, allocations are counted and may fail */
    c.calls = 0;
    c.fail_after = fail;
    c.fail_once = once;

#define STEP(call)                                                                   \
    do {                                                                             \
        s = (call);                                                                  \
        if (s == HXQ_E_NOMEM) {                                                      \
            nomems++;                                                                \
            if (once) /* the same call again works, and the failure changed nothing */ \
                s = (call);                                                          \
        }                                                                            \
    } while (0)

    STEP(hxq_query_new(d, &q));
    if (s == HXQ_OK) {
        n1 = hxq_q_cmp(q, "a", HXQ_GE, hxq_v_int(3));
        in[0] = hxq_v_text("x");
        in[1] = hxq_v_param(1);
        in[2] = hxq_v_int(2);
        n2 = hxq_q_in(q, "b", in, 3);
        n3 = hxq_q_not(q, hxq_q_exists(q, "n.y"));
        root = hxq_q_and(q, hxq_q_or(q, n1, n2), n3);
        for (i = 0; i < 12; i++)
            root = hxq_q_and(q, root, hxq_q_cmp(q, "pad", HXQ_NE, hxq_v_text("never")));
        s = hxq_query_status(q);
        if (s == HXQ_E_NOMEM) {
            nomems++;
            spoiled = 1; /* a builder's failure is kept: this query is done */
        } else {
            HXCHECK_EQ_INT(s, HXQ_OK);
            STEP(hxq_query_where(q, root));
            HXCHECK_EQ_INT(s, HXQ_OK);
            STEP(hxq_query_order(q, "n.x", 1));
            STEP(hxq_query_order(q, "a", 0));
            STEP(hxq_query_bind(q, 1, hxq_v_text("y")));
            STEP(hxq_query_bind(q, 1, hxq_v_text("y"))); /* replacing a value */
            STEP(hxq_query_limit(q, 9));
            STEP(hxq_query_offset(q, 2));
            STEP(hxq_query_open(d, "c", q, &cur));
            if (s == HXQ_OK) {
                if (drain(cur, out, sizeof out, once, &nomems)) {
                    if (record)
                        snprintf(exp_sorted, sizeof exp_sorted, "%s", out);
                    else if (once || c.failures == 0)
                        HXCHECK_EQ_STR(out, exp_sorted);
                }
                hxq_cursor_close(cur);
            }
        }
        HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    }
    STEP(hxq_query_new(d, &q2));
    if (s == HXQ_OK) {
        root = hxq_q_cmp(q2, "b", HXQ_EQ, hxq_v_text("x"));
        if (hxq_query_status(q2) == HXQ_E_NOMEM) {
            nomems++;
        } else {
            STEP(hxq_query_where(q2, root));
            STEP(hxq_query_limit(q2, 15));
            STEP(hxq_query_open(d, "c", q2, &cur));
            if (s == HXQ_OK) {
                if (drain(cur, out, sizeof out, once, &nomems)) {
                    if (record)
                        snprintf(exp_plain, sizeof exp_plain, "%s", out);
                    else if (once || c.failures == 0)
                        HXCHECK_EQ_STR(out, exp_plain);
                }
                hxq_cursor_close(cur);
            }
        }
        HXCHECK_EQ_INT(hxq_query_free(q2), HXQ_OK);
    }
    STEP(hxq_doc_scan(d, "c", &cur));
    if (s == HXQ_OK) {
        if (drain(cur, out, sizeof out, once, &nomems)) {
            if (record)
                snprintf(exp_scan, sizeof exp_scan, "%s", out);
            else if (once || c.failures == 0)
                HXCHECK_EQ_STR(out, exp_scan);
        }
        hxq_cursor_close(cur);
    }
#undef STEP
    (void)spoiled;
    c.paused = 1;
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

HXTEST(allocation_failure_at_every_step, .timeout_ms = 120000)
{
    long fail;
    int once;
    HXREQUIRE(qscript(-1, 0, 1));
    HXCHECK(strlen(exp_sorted) > 0 && strlen(exp_plain) > 0 && strlen(exp_scan) > 0);
    hxtests_note("sorted: %s; plain: %s", exp_sorted, exp_plain);
    for (once = 0; once < 2; once++) {
        for (fail = 0; fail < 5000; fail++)
            if (qscript(fail, once, 0))
                break;
        HXCHECK(fail < 5000);
        hxtests_note("%s: %ld allocation points", once ? "once" : "from there on", fail);
    }
}

HXTESTS_MAIN()
