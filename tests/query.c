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
#include "query_model.h"
#include "agg_model.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "plan_check.h"

/* ---- helpers ----------------------------------------------------------------------- */

/* Rounds whose documents may expire (milestone 47): the databases have
 * the model's clock, and a third of the documents an expiry. */
static int expiring;

static hxq_db *open_ram_flags(uint32_t flags)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM | flags;
    if (expiring)
        o.clock = qm_clock;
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

static void puthex(hxq_docs *d, const char *coll, const char *id, const char *hex)
{
    uint8_t b[256];
    size_t n = unhex(hex, b);
    HXREQUIRE_EQ_INT(hxq_doc_put(d, coll, id, (uint32_t)strlen(id), b, n), HXQ_OK);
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

static mdoc model[NDOC];

static void fill_doc(int i)
{
    qm_fill(&model[i]);
    if (expiring && rnd() % 3 == 0)
        model[i].exp = 1 + rnd() % 400; /* (the clock goes from 0 to 400) */
}

static void write_doc(hxq_docs *d, int i)
{
    wbuf w;
    qm_encode(&model[i], &w);
    if (model[i].exp)
        HXREQUIRE_EQ_INT(hxq_doc_put_expiring(d, "r", model[i].id, model[i].idlen, w.b, w.n,
                                              model[i].exp),
                         HXQ_OK);
    else
        HXREQUIRE_EQ_INT(hxq_doc_put(d, "r", model[i].id, model[i].idlen, w.b, w.n), HXQ_OK);
}

/* Expiring rounds: the clock moves, either way. */
static void clock_moves(void)
{
    if (expiring)
        qm_now = rnd() % 400;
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

HXTEST(random_filters_against_a_model, .timeout_ms = 120000)
{
    static char want[8200], got[8200];
    int round, t, checked = 0, nonempty = 0, parsed = 0, hidden = 0, starred = 0;
    int exprs = 0, xorders = 0, elems = 0;
    for (round = 0; round < 18; round++) {
        /* rounds 4, 5, 7, 10 and 13: the ordered index built, so scans walk
         * the collection's keys alone, in id order; 6, 7, 10 and 12:
         * documents expire; 8 to 10, 12 and 13: documents have arrays,
         * filters [*] (milestone 55); 11 to 13: expressions (milestone 57);
         * from 14: any(t, ...) too (milestone 63), 15 and 17 with
         * expressions, 16 and 17 expiring */
        hxq_db *db;
        hxq_docs *d;
        expiring = round == 6 || round == 7 || round == 10 || round == 12 ||
                   round >= 16;
        qm_arrays = round >= 8 && round != 11;
        qm_exprs = round >= 11 && round != 14 && round != 16;
        qm_elems = round >= 14;
        qm_now = 200;
        db = open_ram_flags(round >= 4 && round != 6 && round != 8 && round != 9 &&
                                    round != 11 && round != 12
                                ? HXQ_OPEN_ORDERED
                                : 0);
        d = docs_of(db);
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
            if (t % 40 == 39)
                clock_moves();
            for (i = 0; expiring && i < NDOC; i++)
                hidden += model[i].idlen && !model[i].dead && !qm_live(&model[i]);
            nmn = 0;
            nmx = 0;
            nbind = 0;
            f = gen_filter(q, 4, &m);
            HXREQUIRE(f >= 0);
            HXREQUIRE_EQ_INT(hxq_query_where(q, f), HXQ_OK);
            for (i = 1; i <= nbind; i++)
                HXREQUIRE_EQ_INT(hxq_query_bind(q, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
            for (i = 0; i < nmn; i++)
                if (mn[i].kind <= M_EXISTS && mn[i].path >= NPATH) {
                    starred++;
                    break;
                }
            for (i = 0; i < nmn; i++)
                if (mn[i].kind == M_ELEM) {
                    elems++;
                    break;
                }
            for (i = 0; i < nmn; i++)
                if (mn[i].kind == M_CMPX || mn[i].kind == M_INX) {
                    exprs++;
                    break;
                }

            /* the set it selects */
            m_set(model, m, 0, want, sizeof want);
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
                m_set(model, -1, 0, want, sizeof want);
                HXCHECK_EQ_STR(run(d, "r", q, 1), want);
                HXREQUIRE_EQ_INT(hxq_query_where(q, nf), HXQ_OK);
                m_set(model, m, 1, want, sizeof want);
                HXCHECK_EQ_STR(run(d, "r", q, 1), want);
                HXREQUIRE_EQ_INT(hxq_query_where(q, f), HXQ_OK);
            }

            /* ordered, limited, offset */
            nord = use_order ? 1 + (int)(rnd() % 2) : 0;
            for (i = 0; i < nord; i++) {
                ord_path[i] = (int)(rnd() % NPATH);
                ord_desc[i] = (int)(rnd() % 2);
                ord_x[i] = -1;
                if (qm_exprs && rnd() % 2) { /* by an expression's value */
                    hxq_qn e = gen_x(q, 2, 0, &ord_x[i]);
                    HXREQUIRE_EQ_INT(hxq_query_orderx(q, e, ord_desc[i]), HXQ_OK);
                    xorders++;
                } else {
                    HXREQUIRE_EQ_INT(hxq_query_order(q, paths[ord_path[i]], ord_desc[i]),
                                     HXQ_OK);
                }
            }
            for (i = 1; i <= nbind; i++) /* (the orders' parameters too) */
                HXREQUIRE_EQ_INT(hxq_query_bind(q, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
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
                    if (qm_live(&model[k]) && m_eval(m, &model[k]))
                        l[n++] = &model[k];
                nokeys = 0; /* (a new sort) */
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
                    m_set(model, m, 0, all, sizeof all);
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
                for (i = 0; i < nord; i++) {
                    at += (size_t)snprintf(text + at, sizeof text - at, "%s",
                                           i ? ", " : " order by ");
                    if (ord_x[i] >= 0)
                        render_x(ord_x[i], 1, text, sizeof text, &at);
                    else
                        at += (size_t)snprintf(text + at, sizeof text - at, "%s",
                                               paths[ord_path[i]]);
                    at += (size_t)snprintf(text + at, sizeof text - at, "%s",
                                           ord_desc[i] ? " desc" : rnd() % 2 ? " asc" : "");
                }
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
    expiring = 0;
    qm_arrays = 0;
    qm_elems = 0;
    qm_exprs = 0;
    ord_x[0] = ord_x[1] = -1;
    hxtests_note("%d filters checked, %d of them selecting something; %d parsed from text; "
                 "%d with [*]; %d comparing expressions, %d orders by one",
                 checked, nonempty, parsed, starred, exprs, xorders);
    HXCHECK(exprs > 600 && xorders > 150);
    hxtests_note("%d with any()", elems);
    HXCHECK(elems > 700);
    hxtests_note("expired documents hidden, summed over the expiring rounds' queries: %d",
                 hidden);
    HXCHECK(hidden > 1000);
    HXCHECK(starred > 400);
}

/* ---- indexes: the same results ----------------------------------------------------------- */

/*
 * Two databases with the same documents, one with indexes on a, b and
 * n.x: every random query (written in the QL, run on both) gives the
 * same results, and the model's. Documents are rewritten and deleted as
 * it goes, so the indexes are kept up to date; the indexed handle is
 * reopened and compacted now and then, so they are built again.
 */
/* A condition an index can use, and-ed to the filter model's node *m and
 * to f (*m < 0: none, the condition alone): on paths[p], = (or a range, op
 * 2..5), or (in) in a list of one to three values. */
static hxq_qn and_cond(hxq_query *q, hxq_qn f, int *m, int p, int in, int op)
{
    mnode *x = &mn[nmn];
    hxq_qn c;
    memset(x, 0, sizeof *x);
    memset(param_of[nmn], 0, sizeof param_of[nmn]);
    x->path = p;
    if (in) {
        hxq_value v[3];
        int k;
        x->kind = M_IN;
        x->nv = 1 + (int)(rnd() % 3);
        for (k = 0; k < x->nv; k++) {
            x->v[k] = (int)(rnd() % NOPERAND);
            v[k] = pv_value(x->v[k]);
        }
        c = hxq_q_in(q, paths[p], v, (uint32_t)x->nv);
    } else {
        x->kind = M_CMP;
        x->op = op;
        x->v[0] = (int)(rnd() % NOPERAND);
        c = hxq_q_cmp(q, paths[p], (hxq_op)op, pv_value(x->v[0]));
    }
    if (*m < 0) {
        *m = nmn++;
        return c;
    }
    mn[nmn + 1].kind = M_AND;
    mn[nmn + 1].nk = 2;
    mn[nmn + 1].kid[0] = *m;
    mn[nmn + 1].kid[1] = nmn;
    memset(param_of[nmn + 1], 0, sizeof param_of[nmn + 1]);
    *m = nmn + 1;
    nmn += 2;
    return hxq_q_and(q, f, c);
}

/* Compound rounds (milestone 53): each declares one of these sets of
 * indexes, several paths each, some sharing a first path. */
static const char *const compound_sets[4][4] = {
    { "a, b", "b, n.x, c", "n.x", NULL },
    { "n.x, a", "c, b", "a", "a, c, b, n.x" },
    { "b, a", "b", "c, n.x", NULL },
    { "a, b, n.x, c", "c, b", "b", NULL },
};

/* Multikey rounds (milestone 56): sets with [*] paths, alone and among
 * others (the documents have arrays t). */
static const char *const multikey_sets[3][4] = {
    { "t[*]", "a, t[*]", "b", NULL },
    { "t[*].v", "t[*], c", "n.x, t[*].v", NULL },
    { "c, t[*]", "t[*].v, b, a", "a, b", "t[*]" },
};

static void declare(hxq_docs *d, int compound, int multi)
{
    int i;
    if (multi >= 0) {
        for (i = 0; i < 4 && multikey_sets[multi][i]; i++)
            HXREQUIRE_EQ_INT(hxq_index_create(d, "r", multikey_sets[multi][i]), HXQ_OK);
        return;
    }
    if (compound < 0) {
        for (i = 0; i < 3; i++)
            HXREQUIRE_EQ_INT(hxq_index_create(d, "r", paths[i]), HXQ_OK);
        return;
    }
    for (i = 0; i < 4 && compound_sets[compound][i]; i++)
        HXREQUIRE_EQ_INT(hxq_index_create(d, "r", compound_sets[compound][i]), HXQ_OK);
}

HXTEST(indexes_give_the_same_results, .timeout_ms = 300000)
{
    static char text[16384], want[8200], got[8200], plain[8200];
    int round, t, i, used = 0, grouped = 0, queries = 0, writes = 0, wide = 0, wide_grouped = 0;
    int multi_used = 0, xqueries = 0, xused = 0, pairs = 0, elem_used = 0;
    for (round = 0; round < 18; round++) {
        /* rounds 3 and 5: both with the ordered index (the indexed one
         * builds its indexes from the collection's keys alone); 4, 5 and
         * 8: documents expire (the indexes hold them, the queries do not);
         * 6 to 8: compound indexes, and more conditions on their paths;
         * 9 to 11: multikey indexes (10 and 11 expire, 11 ordered too);
         * 12 and 13: expressions (milestone 57), on indexes of one path and
         * compound ones (13 expires, with arrays); 14 to 17: any(t, ...)
         * (milestone 63) on multikey indexes (15 with expressions, 17
         * expires) */
        hxq_db *db1, *db2;
        hxq_docs *d[2];
        int compound = round >= 6 && round < 9 ? round - 6 : round == 13 ? 1 : -1;
        int multi = round >= 9 && round < 12 ? round - 9 : round >= 14 ? (round - 14) % 3 : -1;
        int ordered = round == 3 || round == 5 || round == 11;
        expiring = round == 4 || round == 5 || round == 8 || (round >= 10 && round < 14 && round != 12) ||
                   round == 17;
        /* [*] beside indexed paths, or on them */
        qm_arrays = round == 2 || round == 5 || round == 7 || multi >= 0 || round == 13;
        qm_exprs = round == 12 || round == 13 || round == 15;
        qm_elems = round >= 14;
        qm_now = 200;
        db1 = open_ram_flags(ordered ? HXQ_OPEN_ORDERED : 0);
        db2 = open_ram_flags((ordered ? HXQ_OPEN_ORDERED : 0) |
                             (compound >= 0 || multi >= 0 ? HXQ_OPEN_COMPOUND_INDEXES : 0));
        d[0] = docs_of(db1);
        d[1] = docs_of(db2);
        if (ordered) {
            neighbours(d[0]);
            neighbours(d[1]);
        }
        rng = 0x51ED270Bu ^ (uint32_t)round * 104729u;
        if (round != 1 && round != 7 && round != 10) /* declared before the documents, or after */
            declare(d[1], compound, multi);
        make_docs_in(d, 2);
        if (round == 1 || round == 7 || round == 10)
            declare(d[1], compound, multi);
        for (t = 0; t < 600; t++) {
            hxq_query *q1, *q2 = NULL;
            hxq_qn f;
            hxq_cursor *cur;
            const char *ixp;
            size_t at = 0, err = 0;
            const char *msg = NULL;
            int m, mode, has_limit = 0, nord_here;
            uint64_t limit = 0, offset = 0;

            if (t % 30 == 29)
                clock_moves();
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
            nmx = 0;
            nbind = 0;
            f = gen_filter(q1, 3, &m);
            HXREQUIRE(f >= 0);
            HXREQUIRE_EQ_INT(hxq_query_where(q1, f), HXQ_OK);
            /* more conditions an index can use: on compound indexes, = and
             * in on up to three of their paths, and ranges */
            if (compound < 0 && rnd() % 2) {
                int p = (int)(rnd() % 3), op;
                op = (int)(rnd() % 6);
                f = and_cond(q1, f, &m, p, 0, op == HXQ_NE ? HXQ_EQ : op);
                HXREQUIRE_EQ_INT(hxq_query_where(q1, f), HXQ_OK);
            }
            if (compound >= 0 || multi >= 0) {
                int extra = 1 + (int)(rnd() % 3), e;
                for (e = 0; e < extra; e++) {
                    int p = (int)(rnd() % (multi >= 0 ? NPATH + NSTAR : NPATH)),
                        r = (int)(rnd() % 6);
                    f = and_cond(q1, f, &m, p, r == 0, r < 4 ? HXQ_EQ : 2 + (int)(rnd() % 4));
                }
                HXREQUIRE_EQ_INT(hxq_query_where(q1, f), HXQ_OK);
            }
            /* two ranges on one [*] path, each way: two elements may meet
             * them, so an index may take only one; sometimes after an = */
            if (multi >= 0 && t % 4 == 1) {
                int p = NPATH + (int)(rnd() % NSTAR), up = (int)(rnd() % 2);
                HXREQUIRE_EQ_INT(hxq_query_free(q1), HXQ_OK); /* (its parameters too) */
                q1 = nq(d[0]);
                nmn = nmx = nbind = 0;
                m = -1;
                f = -1;
                if (rnd() % 3 == 0)
                    f = and_cond(q1, f, &m, (int)(rnd() % 3), 0, HXQ_EQ);
                f = and_cond(q1, f, &m, p, 0, (up ? HXQ_GT : HXQ_LT) + (int)(rnd() % 2));
                f = and_cond(q1, f, &m, p, 0, (up ? HXQ_LT : HXQ_GT) + (int)(rnd() % 2));
                HXREQUIRE_EQ_INT(hxq_query_where(q1, f), HXQ_OK);
                pairs++;
            }
            /* and all of them of one element, which narrow together: one
             * to three conditions in an any(), beside another or an = */
            if (qm_elems && t % 4 == 3) {
                int n = 1 + (int)(rnd() % 2), had = 0;
                hxq_qn all[3];
                int kid[3];
                HXREQUIRE_EQ_INT(hxq_query_free(q1), HXQ_OK);
                q1 = nq(d[0]);
                nmn = nmx = nbind = 0;
                if (rnd() % 2) {
                    kid[0] = -1;
                    all[0] = and_cond(q1, -1, &kid[0], (int)(rnd() % EPATH), 0,
                                      rnd() % 2 ? HXQ_EQ : 2 + (int)(rnd() % 4));
                    had = 1;
                }
                for (n += had; had < n; had++) {
                    int e, p = EPATH + (int)(rnd() % NELEM), conds = 1 + (int)(rnd() % 3);
                    hxq_qn ef = -1;
                    kid[had] = -1;
                    for (e = 0; e < conds; e++)
                        ef = and_cond(q1, ef, &kid[had],
                                      rnd() % 4 ? p : EPATH + (int)(rnd() % NELEM),
                                      rnd() % 6 == 0,
                                      rnd() % 4 ? 2 + (int)(rnd() % 4) : HXQ_EQ);
                    all[had] = hxq_q_elem(q1, "t", ef);
                    memset(&mn[nmn], 0, sizeof mn[nmn]);
                    memset(param_of[nmn], 0, sizeof param_of[nmn]);
                    mn[nmn].kind = M_ELEM;
                    mn[nmn].kid[0] = kid[had];
                    kid[had] = nmn++;
                }
                f = hxq_q_all(q1, all, (uint32_t)n);
                memset(&mn[nmn], 0, sizeof mn[nmn]);
                mn[nmn].kind = M_AND;
                mn[nmn].nk = n;
                memcpy(mn[nmn].kid, kid, (size_t)n * sizeof *kid);
                m = nmn++;
                HXREQUIRE_EQ_INT(hxq_query_where(q1, f), HXQ_OK);
            }
            for (i = 1; i <= nbind; i++)
                HXREQUIRE_EQ_INT(hxq_query_bind(q1, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
            at = 0;
            render(m, text, sizeof text, &at);
            nord = (int)(rnd() % 3);
            for (i = 0; i < nord; i++) {
                ord_path[i] = (int)(rnd() % NPATH);
                ord_desc[i] = (int)(rnd() % 2);
                ord_x[i] = -1;
                at += (size_t)snprintf(text + at, sizeof text - at, "%s",
                                       i ? ", " : " order by ");
                if (qm_exprs && rnd() % 3 == 0) {
                    hxq_qn e = gen_x(q1, 2, 0, &ord_x[i]);
                    HXREQUIRE_EQ_INT(hxq_query_orderx(q1, e, ord_desc[i]), HXQ_OK);
                    render_x(ord_x[i], 1, text, sizeof text, &at);
                } else {
                    HXREQUIRE_EQ_INT(hxq_query_order(q1, paths[ord_path[i]], ord_desc[i]),
                                     HXQ_OK);
                    at += (size_t)snprintf(text + at, sizeof text - at, "%s",
                                           paths[ord_path[i]]);
                }
                at += (size_t)snprintf(text + at, sizeof text - at, "%s",
                                       ord_desc[i] ? " desc" : "");
            }
            for (i = 1; i <= nbind; i++) /* (the orders' parameters too) */
                HXREQUIRE_EQ_INT(hxq_query_bind(q1, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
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
            plan_agrees(d[1], NULL, "r", q2, cur);
            used += ixp != NULL;
            grouped += mode == 2;
            wide += ixp && strchr(ixp, ',') != NULL;
            wide_grouped += ixp && strchr(ixp, ',') != NULL && mode == 2;
            if (ixp && strstr(ixp, "[*]")) { /* a multikey index: never its order */
                multi_used++;
                for (i = 0; i < nmn && mn[i].kind != M_ELEM; i++)
                    ;
                elem_used += i < nmn;
                HXCHECK(mode != 2);
            }
            if (qm_exprs) {
                xqueries++;
                xused += ixp != NULL;
                if (nord && ord_x[0] >= 0 && mxs[ord_x[0]].kind != X_PATH)
                    HXCHECK(mode != 2); /* an order by an expression: never an index's */
            }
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
                m_set(model, m, 0, all, sizeof all);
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
                        if (qm_live(&model[k]) && m_eval(m, &model[k]))
                            l[n++] = &model[k];
                    nokeys = 0; /* (a new sort) */
                    qsort(l, n, sizeof *l, m_order);
                    show_list(l, n, want, sizeof want);
                } else {
                    m_set(model, m, 0, want, sizeof want);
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
    expiring = 0;
    qm_arrays = 0;
    qm_elems = 0;
    qm_exprs = 0;
    ord_x[0] = ord_x[1] = -1;
    hxtests_note("%d queries (%d through an index, %d of them in its order), %d writes",
                 queries, used, grouped, writes);
    hxtests_note("%d queries with expressions, %d of them through an index", xqueries, xused);
    HXCHECK(xused > xqueries / 4);
    hxtests_note("%d through an index of several paths, %d of them in its order", wide,
                 wide_grouped);
    hxtests_note("%d through a multikey index; %d with two ranges on a [*] path", multi_used,
                 pairs);
    HXCHECK(used > queries / 4);
    HXCHECK(grouped > queries / 20);
    HXCHECK(wide > 600 && wide_grouped > 60);
    hxtests_note("%d of them with an any()", elem_used);
    HXCHECK(multi_used > 300 && elem_used > 400);
}

/* ---- projections (milestone 51) -------------------------------------------------------------- */

#define MAXITEMS 3
static int np_items, item_path[MAXITEMS], item_alias[MAXITEMS];
static int item_x[MAXITEMS]; /* >= 0: an item computed by that expression, named cK */

/* The row the model gives model[k] for the items: a canonical map. */
static void expect_row(int k, uint8_t *out, size_t *n)
{
    hxq_buf t, c;
    int i, present = 0;
    hxq__buf_init(&t, qm_mem());
    for (i = 0; i < np_items; i++)
        present += item_x[i] >= 0 ? m_xeval(item_x[i], &model[k]).cls != 0
                                  : model[k].f[item_path[i]] >= 0;
    hxq__cbor_put_head(&t, 5, (uint64_t)present);
    for (i = 0; i < np_items; i++) {
        char nm[16];
        wbuf w;
        if (item_x[i] >= 0) { /* computed: in the canonical form */
            qv v = m_xeval(item_x[i], &model[k]);
            uint8_t vb[48];
            size_t vn;
            if (!v.cls)
                continue;
            snprintf(nm, sizeof nm, "c%d", i);
            hxq__cbor_put_head(&t, 3, strlen(nm));
            hxq__buf_put(&t, nm, strlen(nm));
            qv_bytes(&v, vb, &vn);
            hxq__buf_put(&t, vb, vn);
            continue;
        }
        if (model[k].f[item_path[i]] < 0)
            continue;
        if (item_alias[i])
            snprintf(nm, sizeof nm, "p%d", i);
        else
            snprintf(nm, sizeof nm, "%s", paths[item_path[i]]);
        hxq__cbor_put_head(&t, 3, strlen(nm));
        hxq__buf_put(&t, nm, strlen(nm));
        w.n = 0;
        w_value(&w, model[k].f[item_path[i]]);
        hxq__buf_put(&t, w.b, w.n);
    }
    hxq__buf_init(&c, qm_mem());
    HXREQUIRE_EQ_INT(hxq__cbor_canon(qm_mem(), t.p, t.n, 8, &c, NULL), HXQ_OK);
    HXREQUIRE(c.n <= 256);
    memcpy(out, c.p, c.n);
    *n = c.n;
    hxq__buf_free(&t);
    hxq__buf_free(&c);
}

/* A query's results as "id=hex" lines (sorted when sort), checking each
 * projection row against the model's for its document. */
static char *proj_run(hxq_docs *d, hxq_query *q, int rows, int sort, char *out, size_t cap)
{
    static char *lines[NDOC + 1];
    hxq_cursor *cur = NULL;
    const void *id, *doc;
    uint32_t idlen;
    size_t len, n = 0, i, at = 0;
    hxq_status s;
    out[0] = 0;
    HXREQUIRE_EQ_INT(hxq_query_open(d, "r", q, &cur), HXQ_OK);
    while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
        char b[64], line[700];
        int k;
        HXREQUIRE(n < NDOC + 1);
        show_id((const uint8_t *)id, idlen, b, sizeof b);
        if (rows) {
            uint8_t want[256];
            size_t wn;
            for (k = 0; k < NDOC; k++)
                if (model[k].idlen == idlen && !model[k].dead &&
                    memcmp(model[k].id, id, idlen) == 0)
                    break;
            HXREQUIRE(k < NDOC);
            expect_row(k, want, &wn);
            if (wn != len || memcmp(want, doc, len) != 0) {
                hxtests_note("%s: %s", b, hexof((const uint8_t *)doc, len));
                hxtests_note("model: %s", hexof(want, wn));
                HXCHECK(0);
            }
            snprintf(line, sizeof line, "%s=%s", b, hexof((const uint8_t *)doc, len));
        } else {
            snprintf(line, sizeof line, "%s", b);
        }
        lines[n] = (char *)malloc(strlen(line) + 1);
        strcpy(lines[n++], line);
    }
    HXCHECK_EQ_INT(s, HXQ_NOT_FOUND);
    hxq_cursor_close(cur);
    if (sort)
        qsort(lines, n, sizeof *lines, str_cmp);
    for (i = 0; i < n; i++) {
        at += (size_t)snprintf(out + at, cap - at, "%s;", lines[i]);
        free(lines[i]);
    }
    return out;
}

/* Strip "=hex" from each line: the ids alone. */
static void ids_only(const char *in, char *out)
{
    while (*in) {
        while (*in && *in != '=' && *in != ';')
            *out++ = *in++;
        while (*in && *in != ';')
            in++;
        if (*in)
            *out++ = *in++;
    }
    *out = 0;
}

HXTEST(random_projections_against_a_model, .timeout_ms = 300000)
{
    static char text[16384], plain_text[16384], a[64000], b[64000], c[64000], ids[64000];
    int round, t, i, queries = 0, rowsn = 0, on_index = 0, computed = 0;
    for (round = 0; round < 6; round++) {
        /* 4 and 5: computed items, expressions in filters and orders
         * (milestone 58; 5 expires) */
        hxq_db *db1, *db2;
        hxq_docs *d[2];
        expiring = round == 2 || round == 3 || round == 5;
        qm_exprs = round >= 4;
        qm_now = 200;
        db1 = open_ram_flags(round == 1 ? HXQ_OPEN_ORDERED : 0);
        db2 = open_ram_flags(round == 1 ? HXQ_OPEN_ORDERED : 0);
        d[0] = docs_of(db1);
        d[1] = docs_of(db2);
        rng = 0x9A0EC7u ^ (uint32_t)round * 6007u;
        for (i = 0; i < 3; i++)
            HXREQUIRE_EQ_INT(hxq_index_create(d[1], "r", paths[i]), HXQ_OK);
        make_docs_in(d, 2);
        for (t = 0; t < 300; t++) {
            hxq_query *q1, *qp = NULL, *q2 = NULL;
            hxq_cursor *cur;
            size_t at = 0, sel_at, pat = 0;
            int m = -1, has_limit = 0, sel_pos = (int)(rnd() % 3);
            uint64_t limit = 0, offset = 0;
            char sel[4096];
            size_t sn = 0;
            if (t % 30 == 29)
                clock_moves();
            if (t % 20 == 19)
                for (i = 0; i < 6; i++) {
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
                }
            q1 = nq(d[0]);
            nmn = 0;
            nmx = 0;
            nbind = 0;
            if (rnd() % 4) {
                hxq_qn f = gen_filter(q1, 3, &m);
                HXREQUIRE(f >= 0);
                HXREQUIRE_EQ_INT(hxq_query_where(q1, f), HXQ_OK);
                render(m, text, sizeof text, &at);
            }
            for (i = 1; i <= nbind; i++)
                HXREQUIRE_EQ_INT(hxq_query_bind(q1, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
            /* the items: distinct paths, some named */
            np_items = 1 + (int)(rnd() % MAXITEMS);
            for (i = 0; i < np_items; i++) {
                int j, dup;
                do {
                    item_path[i] = (int)(rnd() % NPATH);
                    for (dup = 0, j = 0; j < i; j++)
                        dup |= item_path[j] == item_path[i];
                } while (dup);
                item_alias[i] = rnd() % 3 == 0;
                item_x[i] = -1;
                if (qm_exprs && rnd() % 2) { /* computed */
                    hxq_qn e;
                    char nm[8];
                    int binds_were = nbind;
                    nbind = 63; /* (no parameters: the query without items has none) */
                    do /* (a path alone is a plain item) */
                        e = gen_x(q1, 2, 0, &item_x[i]);
                    while (mxs[item_x[i]].kind == X_PATH);
                    nbind = binds_were;
                    snprintf(nm, sizeof nm, "c%d", i);
                    HXREQUIRE_EQ_INT(hxq_query_selectx(q1, e, nm), HXQ_OK);
                    sn += (size_t)snprintf(sel + sn, sizeof sel - sn, "%s", i ? ", " : " select ");
                    render_x(item_x[i], 1, sel, sizeof sel, &sn);
                    sn += (size_t)snprintf(sel + sn, sizeof sel - sn, " as %s", nm);
                    computed++;
                } else if (item_alias[i]) {
                    char nm[8];
                    snprintf(nm, sizeof nm, "p%d", i);
                    HXREQUIRE_EQ_INT(hxq_query_field(q1, paths[item_path[i]], nm), HXQ_OK);
                    sn += (size_t)snprintf(sel + sn, sizeof sel - sn, "%s%s as %s",
                                           i ? ", " : " select ", paths[item_path[i]], nm);
                } else {
                    HXREQUIRE_EQ_INT(hxq_query_field(q1, paths[item_path[i]], NULL), HXQ_OK);
                    sn += (size_t)snprintf(sel + sn, sizeof sel - sn, "%s%s",
                                           i ? ", " : " select ", paths[item_path[i]]);
                }
            }
            sel_at = at;
            if (sel_pos == 0)
                at += (size_t)snprintf(text + at, sizeof text - at, "%s", sel);
            nord = (int)(rnd() % 3);
            for (i = 0; i < nord; i++) {
                ord_path[i] = (int)(rnd() % NPATH);
                ord_desc[i] = (int)(rnd() % 2);
                at += (size_t)snprintf(text + at, sizeof text - at, "%s", i ? ", " : " order by ");
                if (qm_exprs && rnd() % 3 == 0) { /* by an expression */
                    int x;
                    hxq_qn e = gen_x(q1, 2, 0, &x);
                    HXREQUIRE_EQ_INT(hxq_query_orderx(q1, e, ord_desc[i]), HXQ_OK);
                    render_x(x, 1, text, sizeof text, &at);
                } else {
                    HXREQUIRE_EQ_INT(hxq_query_order(q1, paths[ord_path[i]], ord_desc[i]),
                                     HXQ_OK);
                    at += (size_t)snprintf(text + at, sizeof text - at, "%s", paths[ord_path[i]]);
                }
                at += (size_t)snprintf(text + at, sizeof text - at, "%s",
                                       ord_desc[i] ? " desc" : "");
            }
            for (i = 1; i <= nbind; i++) /* (the items' and orders' parameters too) */
                HXREQUIRE_EQ_INT(hxq_query_bind(q1, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
            if (sel_pos == 1)
                at += (size_t)snprintf(text + at, sizeof text - at, "%s", sel);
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
            if (sel_pos == 2)
                at += (size_t)snprintf(text + at, sizeof text - at, "%s", sel);
            /* the same query without the items: its documents, in its order */
            {
                size_t k, j = 0;
                const char *selp = strstr(text + sel_at, sel);
                HXREQUIRE(selp != NULL);
                for (k = 0; k < at; k++) {
                    if (text + k == selp)
                        k += sn - 1;
                    else
                        plain_text[j++] = text[k];
                }
                pat = j;
            }
            HXREQUIRE_EQ_INT(hxq_query_parse(d[0], plain_text, pat, &qp, NULL, NULL), HXQ_OK);
            {
                size_t err = 0;
                const char *msg = NULL;
                if (hxq_query_parse(d[1], text, at, &q2, &err, &msg) != HXQ_OK) {
                    hxtests_note("%s at %zu: %.*s", msg ? msg : "?", err, (int)at, text);
                    HXCHECK(0);
                    break;
                }
            }
            for (i = 1; i <= nbind; i++) {
                HXREQUIRE_EQ_INT(hxq_query_bind(qp, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_query_bind(q2, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
            }
            /* built: the documents of the query without items, in its order */
            proj_run(d[0], qp, 0, 0, a, sizeof a);
            proj_run(d[0], q1, 1, 0, b, sizeof b);
            ids_only(b, ids);
            if (strcmp(ids, a) != 0) {
                hxtests_note("%.*s", (int)at, text);
                HXCHECK_EQ_STR(ids, a);
                break;
            }
            /* in the QL, on the indexes: the same rows (in no order, limit and
             * offset may take other documents, each with its own row) */
            proj_run(d[1], q2, 1, nord == 0, c, sizeof c);
            if (nord || (!has_limit && !offset)) {
                if (!nord)
                    proj_run(d[0], q1, 1, 1, b, sizeof b);
                if (strcmp(b, c) != 0) {
                    hxtests_note("%.*s", (int)at, text);
                    HXCHECK_EQ_STR(c, b);
                    break;
                }
            }
            if (!has_limit && !offset && m >= 0) { /* and the model's set */
                char want[8200];
                m_set(model, m, 0, want, sizeof want);
                proj_run(d[0], qp, 0, 1, a, sizeof a);
                {
                    size_t k;
                    for (k = 0; a[k]; k++)
                        if (a[k] == ';')
                            a[k] = a[k + 1] ? ',' : 0;
                }
                HXCHECK_EQ_STR(a, want);
            }
            HXREQUIRE_EQ_INT(hxq_query_open(d[1], "r", q2, &cur), HXQ_OK);
            on_index += hxq__cursor_plan(cur, NULL, NULL) != NULL;
            plan_agrees(d[1], NULL, "r", q2, cur);
            hxq_cursor_close(cur);
            for (i = 0; b[i]; i++)
                rowsn += b[i] == ';';
            queries++;
            HXCHECK_EQ_INT(hxq_query_free(q1), HXQ_OK);
            HXCHECK_EQ_INT(hxq_query_free(qp), HXQ_OK);
            HXCHECK_EQ_INT(hxq_query_free(q2), HXQ_OK);
        }
        HXCHECK_EQ_INT(hxq_docs_close(d[0]), HXQ_OK);
        HXCHECK_EQ_INT(hxq_docs_close(d[1]), HXQ_OK);
        hxq_close(db1);
        hxq_close(db2);
    }
    expiring = 0;
    qm_exprs = 0;
    hxtests_note("%d projections, %d rows, %d on an index, %d computed items", queries, rowsn,
                 on_index, computed);
    HXCHECK(queries == 1800 && rowsn > 5000 && on_index > 200 && computed > 400);
}

/* ---- aggregates (milestone 49) --------------------------------------------------------------- */

static uint8_t got_rows[MAXROWS][512];
static size_t got_n[MAXROWS];

/* Run an aggregate query: its rows into got_rows, how many (-1: a failure). */
static int rows_of(hxq_docs *d, hxq_query *q)
{
    hxq_cursor *cur = NULL;
    const void *id, *doc;
    uint32_t idlen = 99;
    size_t len;
    hxq_status s;
    int n = 0;
    if (hxq_query_open(d, "r", q, &cur) != HXQ_OK)
        return -1;
    while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
        if (n == MAXROWS || len > sizeof got_rows[0] || idlen != 0 || id != NULL) {
            hxq_cursor_close(cur);
            return -1;
        }
        memcpy(got_rows[n], doc, len);
        got_n[n++] = len;
    }
    hxq_cursor_close(cur);
    return s == HXQ_NOT_FOUND ? n : -1;
}

/* Do the rows got equal the model's rows [from, to)? */
static int rows_equal(int n, int from, int to, const char *text)
{
    int k;
    if (n != to - from) {
        hxtests_note("%d rows, the model %d: %s", n, to - from, text);
        return 0;
    }
    for (k = 0; k < n; k++)
        if (got_n[k] != ag_rows[from + k].n ||
            memcmp(got_rows[k], ag_rows[from + k].b, got_n[k]) != 0) {
            hxtests_note("row %d: %s", k, hexof(got_rows[k], got_n[k]));
            hxtests_note("model:  %s (%s)", hexof(ag_rows[from + k].b, ag_rows[from + k].n),
                         text);
            return 0;
        }
    return 1;
}

/*
 * Random aggregate queries (random filters, group paths, aggregates,
 * orders, limits and offsets) against the model, built in C on a database
 * without indexes and written in the QL on one with indexes on a, b and
 * n.x, through writes; rounds 4 and 5 expiring.
 */
/* An and of one or two ranges on paths[p], into the filter model. */
static hxq_qn gen_ranges(hxq_query *q, int p, int *m)
{
    mnode *x = &mn[*m = nmn++];
    hxq_qn k[2];
    int i, use;
    memset(x, 0, sizeof *x);
    memset(param_of[*m], 0, sizeof param_of[*m]);
    x->kind = M_AND;
    x->nk = 1 + (int)(rnd() % 2);
    for (i = 0; i < x->nk; i++) {
        int kid = nmn++;
        mnode *y = &mn[kid];
        hxq_value v;
        memset(y, 0, sizeof *y);
        memset(param_of[kid], 0, sizeof param_of[kid]);
        y->kind = M_CMP;
        y->path = p;
        y->op = 2 + (int)(rnd() % 4); /* <, <=, >, >= */
        y->v[0] = (int)(rnd() % NOPERAND);
        v = operand_for(q, y->v[0], &use);
        param_of[kid][0] = use ? nbind : 0;
        mn[*m].kid[i] = kid;
        k[i] = hxq_q_cmp(q, paths[p], (hxq_op)y->op, v);
    }
    return hxq_q_all(q, k, (uint32_t)x->nk);
}

HXTEST(random_aggregates_against_a_model, .timeout_ms = 300000)
{
    static char text[16384];
    int round, t, i, queries = 0, rows = 0, multi = 0, on_index = 0;
    int plans[8] = { 0 }, havings = 0, named = 0, distinct = 0, wide[8] = { 0 };
    int xgroups = 0, xaggs = 0, items = 0, hidden = 0, xorders = 0, xhavings = 0;
    int covered = 0, exact = 0;
    uint64_t from_keys = 0, from_docs = 0;
    for (round = 0; round < 15; round++) {
        /* 6 to 8: compound indexes, and = before the path of min, max or
         * count(distinct p); 9 to 11: expressions in rows (milestone 58)
         * and in filters (10 expires, on the ordered index; 11 on compound
         * indexes); 12 to 14: an index of every path, whose keys answer
         * most queries (milestone 66; 13 and 14 with expressions) */
        hxq_db *db1, *db2;
        hxq_docs *d[2];
        int compound = round >= 6 && round < 9 ? round - 6 : round == 11 ? 0
                       : round >= 12 ? 3 : -1;
        int ordered = round == 3 || round == 10;
        expiring = round == 4 || round == 5 || round == 8 || round == 10;
        ag_exprs = qm_exprs = round >= 9 && round != 12;
        qm_now = 200;
        db1 = open_ram_flags(ordered ? HXQ_OPEN_ORDERED : 0);
        db2 = open_ram_flags((ordered ? HXQ_OPEN_ORDERED : 0) |
                             (compound >= 0 ? HXQ_OPEN_COMPOUND_INDEXES : 0));
        d[0] = docs_of(db1);
        d[1] = docs_of(db2);
        rng = 0xA66A66u ^ (uint32_t)round * 7877u;
        declare(d[1], compound, -1);
        make_docs_in(d, 2);
        for (t = 0; t < 300; t++) {
            hxq_query *q1, *q2 = NULL;
            hxq_qn f;
            hxq_cursor *cur;
            size_t at = 0, err = 0;
            const char *msg = NULL;
            int m = -1, n, ng, from, to, has_limit = 0;
            uint64_t limit = 0, offset = 0;
            if (t % 30 == 29)
                clock_moves();
            if (t % 20 == 19) /* writes: the indexes follow */
                for (i = 0; i < 6; i++) {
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
                }
            q1 = nq(d[0]);
            nmn = 0;
            nmx = 0;
            nbind = 0;
            ag_shape = rnd() % (compound >= 0 ? 2 : 5) == 0 ? 1 + (int)(rnd() % 3) : 0;
            ag_shape_path = (int)(rnd() % (compound >= 0 ? NPATH : 3)); /* (an indexed one) */
            if ((ag_shape == 1 || ag_shape == 3) && (compound >= 0 || rnd() % 2)) {
                f = -1;
                if (compound < 0 || rnd() % 3)
                    f = gen_ranges(q1, ag_shape_path, &m);
                if (compound >= 0 && rnd() % 3) { /* = on another path, or two */
                    int e, extra = 1 + (int)(rnd() % 2);
                    for (e = 0; e < extra; e++)
                        f = and_cond(q1, f, &m, (ag_shape_path + 1 + (int)(rnd() % 3)) % NPATH,
                                     0, HXQ_EQ);
                }
                if (f >= 0) {
                    HXREQUIRE_EQ_INT(hxq_query_where(q1, f), HXQ_OK);
                    render(m, text, sizeof text, &at);
                }
            } else if (!ag_shape && rnd() % 4) {
                f = gen_filter(q1, 3, &m);
                HXREQUIRE(f >= 0);
                HXREQUIRE_EQ_INT(hxq_query_where(q1, f), HXQ_OK);
                render(m, text, sizeof text, &at);
            }
            ag_having_ok = 1;
            gen_agg(q1);
            ag_having_ok = 0;
            render_agg(text, sizeof text, &at);
            for (i = 1; i <= nbind; i++) /* (having's parameters too) */
                HXREQUIRE_EQ_INT(hxq_query_bind(q1, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
            if (rnd() % 3 == 0) {
                has_limit = 1;
                limit = rnd() % 6;
                HXREQUIRE_EQ_INT(hxq_query_limit(q1, limit), HXQ_OK);
                at += (size_t)snprintf(text + at, sizeof text - at, " limit %d", (int)limit);
            }
            if (rnd() % 4 == 0) {
                offset = rnd() % 6;
                HXREQUIRE_EQ_INT(hxq_query_offset(q1, offset), HXQ_OK);
                at += (size_t)snprintf(text + at, sizeof text - at, " offset %d", (int)offset);
            }
            ng = m_agg(model, m);
            from = offset < (uint64_t)ng ? (int)offset : ng;
            to = has_limit && limit < (uint64_t)(ng - from) ? from + (int)limit : ng;
            n = rows_of(d[0], q1);
            if (!rows_equal(n, from, to, text)) {
                HXCHECK(0);
                break;
            }
            /* the same in the QL, on the indexes */
            if (hxq_query_parse(d[1], text, at, &q2, &err, &msg) != HXQ_OK) {
                hxtests_note("%s at %zu: %s", msg ? msg : "?", err, text);
                HXCHECK(0);
                break;
            }
            for (i = 1; i <= nbind; i++)
                HXREQUIRE_EQ_INT(hxq_query_bind(q2, (uint32_t)i, pv_value(binds[i])), HXQ_OK);
            n = rows_of(d[1], q2);
            if (!rows_equal(n, from, to, text)) {
                HXCHECK(0);
                break;
            }
            HXREQUIRE_EQ_INT(hxq_query_open(d[1], "r", q2, &cur), HXQ_OK);
            {
                int mode = -1;
                const char *ixp = hxq__cursor_plan(cur, &mode, NULL);
                uint64_t nd, nk;
                on_index += ixp != NULL;
                plan_agrees(d[1], NULL, "r", q2, cur);
                if (hxq__cursor_covered(cur, &nd, &nk)) {
                    HXCHECK(!expiring);
                    covered++;
                    from_keys += nk;
                    from_docs += nd;
                    exact += nk > 0 && nd == 0;
                }
                HXREQUIRE(mode >= 3 && mode <= 7);
                plans[mode]++;
                wide[mode] += ixp && strchr(ixp, ',') != NULL;
                /* the aggregate plans: for plain paths only */
                if (ag_ngrp && ag_gx[0] >= 0)
                    HXCHECK(mode != 5);
                if (ag_nagg && ag_ax[0] >= 0)
                    HXCHECK(mode != 4 && mode != 6 && mode != 7);
            }
            for (i = 0; i < ag_ngrp; i++)
                xgroups += ag_gx[i] >= 0;
            for (i = 0; i < ag_nagg; i++)
                xaggs += ag_ax[i] >= 0;
            items += ag_nitem;
            hidden += ag_nhid;
            for (i = 0; i < ag_nord; i++)
                xorders += ag_ox[i] >= 0;
            for (i = 0; i < nhn; i++)
                xhavings += hn[i].kind == M_CMPX;
            hxq_cursor_close(cur);
            queries++;
            rows += n;
            multi += ng > 1;
            havings += ag_hroot >= 0;
            for (i = 0; i < ag_nagg; i++)
                distinct += ag_kind[i] == HXQ_AGG_COUNT_DISTINCT;
            for (i = 0; i < ag_ngrp; i++)
                named += ag_gsel[i] == 2;
            HXCHECK_EQ_INT(hxq_query_free(q1), HXQ_OK);
            HXCHECK_EQ_INT(hxq_query_free(q2), HXQ_OK);
        }
        HXCHECK_EQ_INT(hxq_docs_close(d[0]), HXQ_OK);
        HXCHECK_EQ_INT(hxq_docs_close(d[1]), HXQ_OK);
        hxq_close(db1);
        hxq_close(db2);
    }
    expiring = 0;
    ag_exprs = qm_exprs = 0;
    hxtests_note("%d aggregate queries, %d rows, %d with several groups, %d on an index",
                 queries, rows, multi, on_index);
    hxtests_note("expressions: %d groups, %d aggregates, %d items over the rows (with %d "
                 "aggregates of their own), %d order keys, %d having comparisons",
                 xgroups, xaggs, items, hidden, xorders, xhavings);
    HXCHECK(xgroups > 150 && xaggs > 150 && items > 300 && hidden > 150 && xorders > 100 &&
            xhavings > 50);
    hxtests_note("plans: %d read everything, %d an index's end, %d rows in an index's order, "
                 "%d the collection's count, %d distinct values a run at a time", plans[3],
                 plans[4], plans[5], plans[6], plans[7]);
    hxtests_note("on indexes of several paths: %d read everything, %d an end, %d rows in "
                 "order, %d distinct values a run at a time", wide[3], wide[4], wide[5], wide[7]);
    hxtests_note("%d count(distinct p)", distinct);
    hxtests_note("%d with having, %d group paths named by an item", havings, named);
    hxtests_note("%d covered by an index (%d by its keys alone): %llu entries from their keys, "
                 "%llu documents read; %d plans explained", covered, exact,
                 (unsigned long long)from_keys, (unsigned long long)from_docs, plans_checked);
    HXCHECK(covered > 500 && exact > 100 && from_keys > 5000 && from_docs > 500);
    HXCHECK(queries == 4500 && multi > 450 && on_index > 100 && havings > 300 && named > 300);
    HXCHECK(plans[4] > 50 && plans[5] > 200 && plans[6] > 30 && plans[7] > 50);
    HXCHECK(wide[4] > 30 && wide[5] > 30 && wide[7] > 30);
    HXCHECK(distinct > 400);
}

/* ---- rows per element (milestone 64) ------------------------------------------------------------ */

/*
 * A query whose rows are per element of t, on a database (with indexes,
 * most rounds), against the same query on a database where each line is a
 * document of its own: the document's fields, and the element as its field
 * l; its id the document's (made 8 bytes, then its length, so ids sort as
 * they did) and the element's number. There t[*].v is l.v, each(t, f)
 * one more condition, and nothing unwinds. The rows are equal, in order.
 */
static void line_docs(hxq_docs *d)
{
    int i, e;
    for (i = 0; i < NDOC; i++) {
        const mdoc *m = &model[i];
        for (e = 0; m->idlen && !m->dead && (m->tkind == 1 || m->tkind == 2) && e < m->nt; e++) {
            wbuf w, el, out;
            uint8_t id[10];
            hxq_chead h;
            memset(id, 0, sizeof id);
            memcpy(id, m->id, m->idlen);
            id[8] = (uint8_t)m->idlen;
            id[9] = (uint8_t)e;
            qm_encode(m, &w);
            el.n = 0;
            qm_elem(m, e, &el);
            HXREQUIRE_EQ_INT(hxq__cbor_head(w.b, w.n, &h), HXQ_OK);
            HXREQUIRE(w.n + el.n + 12 < sizeof out.b);
            out.n = 0;
            w_head(&out, 5, h.arg + 1);
            w_text(&out, "l");
            memcpy(out.b + out.n, el.b, el.n);
            out.n += el.n;
            memcpy(out.b + out.n, w.b + h.len, w.n - h.len);
            out.n += w.n - h.len;
            HXREQUIRE_EQ_INT(m->exp ? hxq_doc_put_expiring(d, "r", id, 10, out.b, out.n, m->exp)
                                    : hxq_doc_put(d, "r", id, 10, out.b, out.n), HXQ_OK);
        }
    }
}

typedef struct lval /* a value of a row: a path, or an expression */
{
    int path, x;
} lval;

static lval gen_lval(hxq_query *q)
{
    lval v;
    v.x = -1;
    v.path = (int)(rnd() % (NPATH + 3));
    v.path = v.path == NPATH + 2 ? WPATH : v.path;
    if (rnd() % 3 == 0)
        gen_x(q, 2, 0, &v.x);
    return v;
}

typedef struct lquery
{
    int m, each, agg, nitem, ngrp, nord, limit, offset;
    lval item[3], grp[2];
    int kind[3], over, hcol, hop, hlit; /* over: an item over the rows */
    lval ord[2];
    int ocol[2], desc[2], first;
} lquery;

/* The query's text (lines: on the documents of lines). */
static size_t lq_text(const lquery *lq, int lines, char *t, size_t cap)
{
    size_t at = 0;
    int part, k;
#define LPUT(...) (at += (size_t)snprintf(t + at, cap - at, __VA_ARGS__))
#define LVAL(v)                                                                        \
    do {                                                                               \
        if ((v).x >= 0)                                                                \
            render_x((v).x, 1, t, cap, &at);                                           \
        else                                                                           \
            LPUT("%s", path_name((v).path));                                           \
    } while (0)
    qm_line_names = 0; /* (the filter is on the document) */
    if (lq->m >= 0) {
        LPUT("(");
        render(lq->m, t, cap, &at);
        LPUT(")");
    }
    qm_line_names = lines;
    if (lines && lq->each >= 0) {
        LPUT(lq->m >= 0 ? " and (" : "(");
        render(lq->each, t, cap, &at);
        LPUT(")");
    }
    for (part = 0; part < 4; part++)
        switch ((part + lq->first) % 4) {
        case 0:
            for (k = 0; k < lq->ngrp; k++) {
                LPUT(k ? ", " : " group by ");
                LVAL(lq->grp[k]);
                LPUT(" as g%d", k);
            }
            break;
        case 1:
            for (k = 0; k < lq->nitem; k++) {
                LPUT(k ? ", " : " select ");
                if (lq->agg && lq->kind[k] == 0) {
                    LPUT("count(*)");
                } else {
                    if (lq->agg)
                        LPUT("%s(%s", ag_word[lq->kind[k]],
                             lq->kind[k] == HXQ_AGG_COUNT_DISTINCT ? "distinct " : "");
                    LVAL(lq->item[k]);
                    if (lq->agg)
                        LPUT(")");
                }
                LPUT(" as p%d", k);
            }
            if (lq->over)
                LPUT(", max(%s) + count(*) as p9", path_name(NPATH + 1));
            break;
        case 2:
            for (k = 0; k < lq->nord; k++) {
                LPUT(k ? ", " : " order by ");
                if (lq->agg)
                    LPUT(lq->ocol[k] < lq->ngrp ? "g%d" : "p%d",
                         lq->ocol[k] < lq->ngrp ? lq->ocol[k] : lq->ocol[k] - lq->ngrp);
                else
                    LVAL(lq->ord[k]);
                LPUT(lq->desc[k] ? " desc" : "");
            }
            if (lq->limit >= 0)
                LPUT(" limit %d", lq->limit);
            if (lq->offset)
                LPUT(" offset %d", lq->offset);
            break;
        default:
            if (!lines && lq->each != -1) { /* (-2: with no condition) */
                LPUT(" each(t");
                if (lq->each >= 0) {
                    LPUT(", ");
                    render(lq->each, t, cap, &at);
                }
                LPUT(")");
            }
            break;
        }
    if (lq->hcol >= 0)
        LPUT(" having p%d %s %s", lq->hcol, op_ql[lq->hop], pool_ql[lq->hlit]);
    qm_line_names = 0;
    return at;
#undef LPUT
#undef LVAL
}

/* Its rows, one a line of out: the id (as line_docs makes it, 8 bytes) and
 * the row, in hex; sorted when the query gives no order. *plan: the index. */
static int lq_run(hxq_docs *d, const char *t, size_t n, int lines, int sort, char *out,
                  size_t cap, int *on_index, int *n_rows)
{
    static char *line[4000];
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id, *doc;
    uint32_t idlen;
    size_t len, err = 0, at = 0, k, i;
    const char *msg = "";
    int rn = 0, mode;
    hxq_status s = hxq_query_parse(d, t, n, &q, &err, &msg);
    if (s != HXQ_OK) {
        hxtests_note("%s at %zu: %.*s", msg ? msg : "?", err, (int)n, t);
        return 0;
    }
    for (i = 1; i <= (size_t)nbind; i++) /* (one drawn for a value not written: */
        hxq_query_bind(q, (uint32_t)i, pv_value(binds[i])); /* no such parameter) */
    s = hxq_query_open(d, "r", q, &cur);
    if (s != HXQ_OK) {
        hxtests_note("%s: %.*s", hxq_status_str(s), (int)n, t);
        hxq_query_free(q);
        return 0;
    }
    *on_index += hxq__cursor_plan(cur, &mode, NULL) != NULL;
    plan_agrees(d, NULL, "r", q, cur);
    if (!lines)
        HXCHECK(mode <= 3); /* never an aggregate's index plan */
    while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
        uint8_t x[8];
        char *o = line[rn] = (char *)malloc(2 * len + 20);
        HXREQUIRE(o && rn < 3999);
        memset(x, 0, sizeof x);
        if (idlen)
            memcpy(x, id, idlen < 8 ? idlen : 8);
        for (k = 0; k < 8; k++)
            o += sprintf(o, "%02x", x[k]);
        *o++ = ' ';
        for (k = 0; k < len; k++)
            o += sprintf(o, "%02x", ((const uint8_t *)doc)[k]);
        *o = 0;
        rn++;
    }
    HXCHECK_EQ_INT(s, HXQ_NOT_FOUND);
    hxq_cursor_close(cur);
    HXCHECK_EQ_INT(hxq_query_free(q), HXQ_OK);
    if (sort)
        qsort(line, (size_t)rn, sizeof *line, str_cmp);
    out[0] = 0;
    for (i = 0; i < (size_t)rn; i++) {
        size_t l = strlen(line[i]);
        HXREQUIRE(at + l + 2 < cap);
        memcpy(out + at, line[i], l);
        at += l;
        out[at++] = '\n';
        out[at] = 0;
        free(line[i]);
    }
    *n_rows = rn;
    return 1;
}

HXTEST(rows_are_those_of_lines, .timeout_ms = 120000)
{
    static char ta[16384], tb[16384], a[1 << 20], b[1 << 20];
    int round, t, i, queries = 0, rowsn = 0, on_index = 0, aggs = 0, eaches = 0, none = 0;
    for (round = 0; round < 14; round++) {
        int kind = round % 7; /* 0: no index; 1 to 3: multikey; 4 to 6: compound */
        hxq_db *db1, *db2;
        hxq_docs *d, *dl;
        expiring = kind == 2 || kind == 5;
        qm_arrays = qm_elems = 1;
        qm_exprs = round >= 5;
        qm_now = 200;
        db1 = open_ram_flags(kind ? HXQ_OPEN_COMPOUND_INDEXES : 0);
        db2 = open_ram_flags(0);
        d = docs_of(db1);
        dl = docs_of(db2);
        rng = 0x64646464u ^ (uint32_t)round * 9176u;
        if (kind > 3)
            declare(d, kind - 4, -1);
        else if (kind)
            declare(d, -1, kind - 1);
        make_docs(d);
        line_docs(dl);
        for (t = 0; t < 250; t++) {
            lquery lq;
            hxq_query *q = nq(d);
            size_t an, bn;
            uint32_t r0;
            int stars = 0, na = 0, nb = 0, unused = 0;
            if (t % 25 == 24)
                clock_moves();
            nmn = nmx = nbind = 0;
            memset(&lq, 0, sizeof lq);
            lq.m = lq.each = lq.hcol = lq.limit = -1;
            if (rnd() % 3)
                gen_filter(q, 2, &lq.m);
            if (rnd() % 2) {
                in_elem = 1;
                gen_filter(q, 1 + (int)(rnd() % 2), &lq.each);
                in_elem = 0;
                eaches++;
            }
            gen_lines = 1;
            lq.agg = (int)(rnd() % 2);
            lq.first = (int)(rnd() % 4);
            lq.nitem = 1 + (int)(rnd() % 3);
            lq.ngrp = lq.agg ? (int)(rnd() % 3) : 0;
            for (i = 0; i < lq.ngrp; i++)
                lq.grp[i] = gen_lval(q);
            for (i = 0; i < lq.nitem; i++) {
                lq.item[i] = gen_lval(q);
                lq.kind[i] = (int)(rnd() % 6);
            }
            lq.over = lq.agg && rnd() % 3 == 0;
            if (lq.agg && rnd() % 3 == 0) {
                lq.hcol = (int)(rnd() % (uint32_t)lq.nitem);
                lq.hop = (int)(rnd() % 6);
                lq.hlit = (int)(rnd() % NOPERAND);
            }
            lq.nord = (int)(rnd() % 3);
            for (i = 0; i < lq.nord; i++) {
                lq.ord[i] = gen_lval(q);
                lq.ocol[i] = (int)(rnd() % (uint32_t)(lq.ngrp + lq.nitem));
                lq.desc[i] = (int)(rnd() % 2);
            }
            if ((lq.nord || lq.agg) && rnd() % 2) {
                lq.limit = (int)(rnd() % 20);
                lq.offset = (int)(rnd() % 6);
            }
            gen_lines = 0;
            HXREQUIRE_EQ_INT(hxq_query_free(q), HXQ_OK);
            /* unwound by a path of its groups or items, or by each(t) */
            {
                char g[4096];
                size_t gat = 0;
                for (i = 0; i < lq.ngrp + lq.nitem; i++) {
                    const lval *v = i < lq.ngrp ? &lq.grp[i] : &lq.item[i - lq.ngrp];
                    if (i >= lq.ngrp && lq.agg && lq.kind[i - lq.ngrp] == 0)
                        continue; /* count(*) */
                    if (v->x < 0) {
                        stars |= v->path >= NPATH;
                    } else {
                        gat = 0;
                        render_x(v->x, 1, g, sizeof g, &gat);
                        stars |= strstr(g, "[*]") != NULL;
                    }
                }
            }
            if (!stars && !lq.over && lq.each == -1) {
                lq.each = -2;
                none++;
            }
            r0 = rng; /* (both texts drawn alike) */
            an = lq_text(&lq, 0, ta, sizeof ta);
            rng = r0;
            bn = lq_text(&lq, 1, tb, sizeof tb);
            if (!lq_run(d, ta, an, 0, !lq.agg && !lq.nord, a, sizeof a, &on_index, &na) ||
                !lq_run(dl, tb, bn, 1, !lq.agg && !lq.nord, b, sizeof b, &unused, &nb)) {
                HXCHECK(0);
                break;
            }
            HXCHECK_EQ_INT(na, nb);
            if (strcmp(a, b) != 0) {
                hxtests_note("%s", ta);
                hxtests_note("%s", tb);
                hxtests_note("%.300s", a);
                hxtests_note("%.300s", b);
                HXCHECK(0);
                break;
            }
            queries++;
            aggs += lq.agg;
            rowsn += na;
        }
        HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
        HXCHECK_EQ_INT(hxq_docs_close(dl), HXQ_OK);
        hxq_close(db1);
        hxq_close(db2);
    }
    expiring = qm_arrays = qm_elems = qm_exprs = 0;
    hxtests_note("%d queries (%d aggregate ones), %d rows, %d with a condition in each(), %d "
                 "unwound by each(t) alone, %d on an index",
                 queries, aggs, rowsn, eaches, none, on_index);
    HXCHECK(queries == 3500 && aggs > 1400 && rowsn > 40000 && eaches > 1400 && none > 200 &&
            on_index > 450);
}

/* ---- allocation failure ------------------------------------------------------------------------ */

static char exp_sorted[512], exp_plain[512], exp_scan[512], exp_rows[2048], exp_rows2[2048];
static char exp_plans[3][1024], exp_m51[2][2048], exp_star[512], exp_expr[2][512];
static char exp_rowx[5][2048];

/* An aggregate cursor's rows, as JSON (hxq_doc_json), one after another;
 * a next or a conversion that ran out of memory is retried as drain does. */
static int drain_rows(hxq_docs *d, hxq_cursor *cur, char *out, size_t cap, int once,
                      int *nomems)
{
    const void *id, *doc;
    uint32_t idlen;
    size_t at = 0, len;
    hxq_status s;
    out[0] = 0;
    for (;;) {
        char *json = NULL;
        s = hxq_cursor_next(cur, &id, &idlen, &doc, &len);
        if (s == HXQ_E_NOMEM) {
            (*nomems)++;
            if (!once)
                return 0;
            continue;
        }
        if (s != HXQ_OK)
            break;
        if (idlen) { /* a projection's row: its id first */
            char b[64];
            show_id((const uint8_t *)id, idlen, b, sizeof b);
            at += (size_t)snprintf(out + at, cap - at, "%s:", b);
        }
        while ((s = hxq_doc_json(d, doc, len, &json, NULL)) == HXQ_E_NOMEM) {
            (*nomems)++;
            if (!once)
                return 0;
        }
        HXREQUIRE_EQ_INT(s, HXQ_OK);
        at += (size_t)snprintf(out + at, cap - at, "%s;", json);
        hxq_doc_free(d, json);
    }
    HXCHECK_EQ_INT(s, HXQ_NOT_FOUND);
    return s == HXQ_NOT_FOUND;
}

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
        snprintf(json, sizeof json,
                 "{\"a\":%d,\"b\":\"%s\",\"n\":{\"x\":%d},\"t\":[%d,\"x\"],\"pad\":\"%0*d\"}",
                 i % 7, i % 3 ? "x" : "y", i % 4, i % 5, 1 + i % 40, 0);
        putj(d, "c", id, json);
    }
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "a"), HXQ_OK);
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
    { /* [*] (milestone 55): a filter on array elements, on the index of a */
        static const char text[] = "t[*] in [1, 3] and t[*] != \"z\" and a >= 2 and "
                                   "any(t, @ >= 1 and @ + 0 < 1 + 3) order by n.x";
        static char got[512];
        hxq_query *q3 = NULL;
        STEP(hxq_query_parse(d, text, sizeof text - 1, &q3, NULL, NULL));
        if (s == HXQ_OK) {
            STEP(hxq_query_open(d, "c", q3, &cur));
            if (s == HXQ_OK) {
                if (drain(cur, got, sizeof got, once, &nomems)) {
                    if (record)
                        snprintf(exp_star, sizeof exp_star, "%s", got);
                    else if (once || c.failures == 0)
                        HXCHECK_EQ_STR(got, exp_star);
                }
                hxq_cursor_close(cur);
            }
            HXCHECK_EQ_INT(hxq_query_free(q3), HXQ_OK);
        }
    }
    { /* aggregates (milestone 49): parsed, and built */
        static const char text[] =
            "a >= 1 group by b, n.x select count(*), sum(a), avg(n.x) as m, min(pad), "
            "max(b) order by m desc, \"count(*)\"";
        static char rows[2048];
        hxq_query *q3 = NULL;
        STEP(hxq_query_parse(d, text, sizeof text - 1, &q3, NULL, NULL));
        if (s == HXQ_OK) {
            STEP(hxq_query_open(d, "c", q3, &cur));
            if (s == HXQ_OK) {
                if (drain_rows(d, cur, rows, sizeof rows, once, &nomems)) {
                    if (record)
                        snprintf(exp_rows, sizeof exp_rows, "%s", rows);
                    else if (once || c.failures == 0)
                        HXCHECK_EQ_STR(rows, exp_rows);
                }
                hxq_cursor_close(cur);
            }
            HXCHECK_EQ_INT(hxq_query_free(q3), HXQ_OK);
        }
        STEP(hxq_query_new(d, &q3));
        if (s == HXQ_OK) {
            STEP(hxq_query_group(q3, "b"));
            STEP(hxq_query_agg(q3, HXQ_AGG_SUM, "a", NULL));
            STEP(hxq_query_agg(q3, HXQ_AGG_MAX, "pad", "p"));
            STEP(hxq_query_agg(q3, HXQ_AGG_COUNT, NULL, NULL));
            STEP(hxq_query_order(q3, "p", 1));
            STEP(hxq_query_open(d, "c", q3, &cur));
            if (s == HXQ_OK) {
                if (drain_rows(d, cur, rows, sizeof rows, once, &nomems)) {
                    if (record)
                        snprintf(exp_rows2, sizeof exp_rows2, "%s", rows);
                    else if (once || c.failures == 0)
                        HXCHECK_EQ_STR(rows, exp_rows2);
                }
                hxq_cursor_close(cur);
            }
            HXCHECK_EQ_INT(hxq_query_free(q3), HXQ_OK);
        }
    }
    { /* aggregates on the index (milestone 50): rows a run at a time, an
       * end, the collection's count */
        static const char *const texts[3] = {
            "group by a select count(*), sum(n.x), max(pad) as p limit 4 offset 1",
            "a < 5 select max(a)", "select count(*), count(*) as n"
        };
        static char rows[1024];
        int k;
        for (k = 0; k < 3; k++) {
            hxq_query *q3 = NULL;
            STEP(hxq_query_parse(d, texts[k], strlen(texts[k]), &q3, NULL, NULL));
            if (s != HXQ_OK)
                continue;
            STEP(hxq_query_open(d, "c", q3, &cur));
            if (s == HXQ_OK) {
                int mode = -1;
                hxq__cursor_plan(cur, &mode, NULL);
                HXCHECK_EQ_INT(mode, k == 0 ? 5 : k == 1 ? 4 : 6); /* rows, an end, the count */
                if (drain_rows(d, cur, rows, sizeof rows, once, &nomems)) {
                    if (record)
                        snprintf(exp_plans[k], sizeof exp_plans[k], "%s", rows);
                    else if (once || c.failures == 0)
                        HXCHECK_EQ_STR(rows, exp_plans[k]);
                }
                hxq_cursor_close(cur);
            }
            HXCHECK_EQ_INT(hxq_query_free(q3), HXQ_OK);
        }
    }
    { /* a projection, and having (milestone 51) */
        static const char *const texts[2] = {
            "a >= 2 select b, n.x as x, pad order by pad desc limit 6 offset 1",
            "group by b select b as k, count(*) as n, sum(a) as s, count(distinct n.x) as d "
            "having n > 5 and s >= 10 and d > 1 or not exists(k) order by s"
        };
        static char rows[2048];
        int k;
        for (k = 0; k < 2; k++) {
            hxq_query *q3 = NULL;
            STEP(hxq_query_parse(d, texts[k], strlen(texts[k]), &q3, NULL, NULL));
            if (s != HXQ_OK)
                continue;
            STEP(hxq_query_open(d, "c", q3, &cur));
            if (s == HXQ_OK) {
                if (drain_rows(d, cur, rows, sizeof rows, once, &nomems)) {
                    if (record)
                        snprintf(exp_m51[k], sizeof exp_m51[k], "%s", rows);
                    else if (once || c.failures == 0)
                        HXCHECK_EQ_STR(rows, exp_m51[k]);
                }
                hxq_cursor_close(cur);
            }
            HXCHECK_EQ_INT(hxq_query_free(q3), HXQ_OK);
        }
    }
    { /* expressions (milestone 57): one read as it comes, its text computed
       * for each document (a match that runs out of memory is matched
       * again: the first document matches, and its match is the first to
       * want the scratch); one on the index of a, by a side computed at the
       * open, ordered by computed values */
        static const char *const texts[2] = {
            "(upper(b) = \"Y\" or a * 2 + 1 > 11) and t[0] % 2 = 0 and lower(b) != b + 1",
            "a >= 1 + 1 order by lower(b) desc, n.x * -1, a limit 8"
        };
        static char got[512];
        int k;
        for (k = 0; k < 2; k++) {
            hxq_query *q3 = NULL;
            STEP(hxq_query_parse(d, texts[k], strlen(texts[k]), &q3, NULL, NULL));
            if (s != HXQ_OK)
                continue;
            STEP(hxq_query_open(d, "c", q3, &cur));
            if (s == HXQ_OK) {
                const char *ixp = hxq__cursor_plan(cur, NULL, NULL);
                HXCHECK(k == 0 ? ixp == NULL : ixp != NULL);
                if (drain(cur, got, sizeof got, once, &nomems)) {
                    if (record)
                        snprintf(exp_expr[k], sizeof exp_expr[k], "%s", got);
                    else if (once || c.failures == 0)
                        HXCHECK_EQ_STR(got, exp_expr[k]);
                }
                hxq_cursor_close(cur);
            }
            HXCHECK_EQ_INT(hxq_query_free(q3), HXQ_OK);
        }
    }
    { /* expressions in rows (milestone 58): a group by one, aggregates of
       * one, an item over the rows with aggregates of its own, having and
       * the order on expressions; a projection's computed items */
        static const char *const texts[5] = {
            "group by a % 3 as k select count(*) as n, sum(n.x * 2) as s, "
            "max(pad) - min(a) as w, coalesce(lower(max(b)), \"-\") as top "
            "having n > 1 and s + n >= 4 order by s * -1, k",
            "a >= 3 select upper(b) as u, n.x + a as v, length(pad) as l order by v desc, l "
            "limit 7",
            /* rows per element (milestone 64): grouped, as they come, sorted */
            "group by t[*] select count(*) as n, sum(t[*] + a) as s each(t, @ != 99) "
            "order by n desc, t[*] limit 5",
            "a >= 1 select a, t[*] as e, t[*] + 1 as f each(t, @ + 0 < 1000) limit 9 offset 1",
            "a >= 2 select t[*] as e order by a, t[*] desc limit 12"
        };
        static char rows[2048];
        int k;
        for (k = 0; k < 5; k++) {
            hxq_query *q3 = NULL;
            STEP(hxq_query_parse(d, texts[k], strlen(texts[k]), &q3, NULL, NULL));
            if (s != HXQ_OK)
                continue;
            STEP(hxq_query_open(d, "c", q3, &cur));
            if (s == HXQ_OK) {
                if (drain_rows(d, cur, rows, sizeof rows, once, &nomems)) {
                    if (record)
                        snprintf(exp_rowx[k], sizeof exp_rowx[k], "%s", rows);
                    else if (once || c.failures == 0)
                        HXCHECK_EQ_STR(rows, exp_rowx[k]);
                }
                hxq_cursor_close(cur);
            }
            HXCHECK_EQ_INT(hxq_query_free(q3), HXQ_OK);
        }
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
    hxtests_note("rows: %s", exp_rows);
    hxtests_note("rows: %s", exp_rows2);
    hxtests_note("on the index: %s; %s; %s", exp_plans[0], exp_plans[1], exp_plans[2]);
    hxtests_note("expressions: %s; %s", exp_expr[0], exp_expr[1]);
    hxtests_note("in rows: %s", exp_rowx[0]);
    hxtests_note("computed items: %s", exp_rowx[1]);
    hxtests_note("per element: %s", exp_rowx[2]);
    hxtests_note("per element: %s", exp_rowx[3]);
    hxtests_note("per element: %s", exp_rowx[4]);
    HXCHECK(strlen(exp_rowx[2]) > 20 && strlen(exp_rowx[3]) > 20 && strlen(exp_rowx[4]) > 20);
    HXCHECK(strlen(exp_rowx[0]) > 0 && strlen(exp_rowx[1]) > 0);
    HXCHECK(strlen(exp_expr[0]) > 0 && strlen(exp_expr[1]) > 0);
    HXCHECK(strlen(exp_rows) > 100 && strlen(exp_rows2) > 50);
    HXCHECK_EQ_STR(exp_plans[1], "{\"max(a)\":4};");
    hxtests_note("a projection: %s", exp_m51[0]);
    hxtests_note("having: %s", exp_m51[1]);
    HXCHECK(strlen(exp_m51[0]) > 100 && strlen(exp_m51[1]) > 10);
    HXCHECK_EQ_STR(exp_plans[2], "{\"n\":30,\"count(*)\":30};");
    HXCHECK_EQ_STR(exp_star, "d16,d13,d06,d18,d26,d03,d11,d23"); /* (worked out by hand) */
    for (once = 0; once < 2; once++) {
        for (fail = 0; fail < 5000; fail++)
            if (qscript(fail, once, 0))
                break;
        HXCHECK(fail < 5000);
        hxtests_note("%s: %ld allocation points", once ? "once" : "from there on", fail);
    }
}

HXTESTS_MAIN()
