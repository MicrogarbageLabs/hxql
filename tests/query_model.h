/*
 * query_model.h - the query model: a pool of values in their order
 * (docs/QUERY.md), random documents with up to four fields from it,
 * random filters built both through the builder and in the model, the
 * model's verdict on each document, the QL text of a filter, and the
 * model's orders. tests/query.c checks queries against it; tests/docsnap.c
 * checks the queries of document snapshots. A document may expire
 * (milestone 47): at exp, by the model's clock qm_now, it is not in its
 * collection (qm_live). With qm_exprs (milestone 57), filters compare
 * expressions (arithmetic and functions over paths and operands, computed
 * by tests/num_model.h) and orders may be by one. Header-only: static
 * functions and state, one copy per suite.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQ_TEST_QUERY_MODEL_H
#define HXQ_TEST_QUERY_MODEL_H

#include "hxq_doc.h"
#include "num_model.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
#define NSTAR 2 /* [*] paths, after the fields (milestone 55; qm_arrays) */
/* Paths of an element of t, in any(t, ...) (milestone 63; qm_elems). */
#define EPATH (NPATH + NSTAR)
#define NELEM 5
#define WPATH (EPATH + NELEM) /* t[*].w, in rows per element (milestone 64) */
static const char *const paths[WPATH + 1] = { "a", "b", "n.x", "c", "t[*]", "t[*].v",
                                                  "@", "@.v", "v", "w", "@.w", "t[*].w" };

/* With qm_line_names, a path as a document made of one line has it: the
 * element is its field l (tests/query.c, rows_are_those_of_lines). */
static int qm_line_names;
static int gen_lines; /* drawing the rows of such a query: paths of t[*] too */
static const char *path_name(int i)
{
    static const char *const l[WPATH + 1 - NPATH] = { "l", "l.v", "l", "l.v", "l.v",
                                                      "l.w", "l.w", "l.w" };
    return qm_line_names && i >= NPATH ? l[i - NPATH] : paths[i];
}

/* With qm_arrays, documents may have t: an array of values, an array of
 * maps {"v": value} (or {}), or a value that is not an array; filters
 * then name t[*] and t[*].v too. Off, nothing is drawn for them. */
static int qm_arrays;

/* With qm_elems (and qm_arrays), t's maps may have w too, and filters
 * any(t, f), f a filter on an element. Off, nothing is drawn for them. */
static int qm_elems;
static int in_elem; /* drawing such an f */

typedef struct mdoc
{
    uint8_t id[8];
    uint32_t idlen; /* 0: replaced by a later document with its id */
    int f[NPATH];   /* pool index, or -1 */
    int nkind;      /* n: none, a map with x, a map without, a number */
    int tkind;      /* t: none, values, maps with v, a value (qm_arrays) */
    int nt, t[3];   /* its elements' values (-1 in maps: no v), or t[0] */
    int w[3];       /* the maps' w (-1: none; qm_elems) */
    int dead;       /* deleted */
    uint64_t exp;   /* expires at (0: never) */
} mdoc;

static uint64_t qm_now; /* the model's clock (a database's, given qm_clock) */

static uint64_t qm_clock(void *ctx)
{
    (void)ctx;
    return qm_now;
}

/* Is m in its collection: written, not replaced, deleted or expired? */
static int qm_live(const mdoc *m)
{
    return m->idlen && !m->dead && !(m->exp && qm_now >= m->exp);
}

static uint32_t rng;

static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

/* New random fields for a document. */
static void qm_fill(mdoc *m)
{
    int k;
    for (k = 0; k < NPATH; k++)
        m->f[k] = -1;
    m->exp = 0;
    m->nkind = (int)(rnd() % 4);
    if (rnd() % 5)
        m->f[0] = (int)(rnd() % NPOOL);
    if (rnd() % 5)
        m->f[1] = (int)(rnd() % NPOOL);
    if (m->nkind == 1)
        m->f[2] = (int)(rnd() % NPOOL);
    m->tkind = m->nt = 0;
    m->w[0] = m->w[1] = m->w[2] = -1;
    if (qm_arrays) {
        int e;
        m->tkind = (int)(rnd() % 4);
        m->nt = m->tkind == 3 ? 1 : m->tkind ? (int)(rnd() % 4) : 0;
        for (e = 0; e < m->nt; e++) /* operands mostly, so that = can hold; t
                                       itself not an array: a scalar */
            m->t[e] = m->tkind == 2 && rnd() % 4 == 0 ? -1
                      : (int)(rnd() % (m->tkind == 3 || rnd() % 3 ? NOPERAND : NPOOL));
        for (e = 0; qm_elems && m->tkind == 2 && e < m->nt; e++)
            if (rnd() % 4)
                m->w[e] = (int)(rnd() % NOPERAND);
    }
}

/* Element k of t. */
static void qm_elem(const mdoc *m, int k, wbuf *w)
{
    if (m->tkind == 1) {
        w_value(w, m->t[k]);
        return;
    }
    w_head(w, 5, (uint64_t)(m->t[k] >= 0) + (m->w[k] >= 0));
    if (m->w[k] >= 0) {
        w_text(w, "w");
        w_value(w, m->w[k]);
    }
    if (m->t[k] >= 0) {
        w_text(w, "v");
        w_value(w, m->t[k]);
    }
}

/* A document, as CBOR (deliberately not canonical: wide heads). */
static void qm_encode(const mdoc *m, wbuf *w)
{
    int nkeys = (m->f[0] >= 0) + (m->f[1] >= 0) + (m->nkind != 0) + (m->tkind != 0);
    w->n = 0;
    w_head(w, 5, (uint64_t)nkeys);
    if (m->tkind) {
        int k;
        w_text(w, "t");
        if (m->tkind == 3) {
            w_value(w, m->t[0]);
        } else {
            w_head(w, 4, (uint64_t)m->nt);
            for (k = 0; k < m->nt; k++)
                qm_elem(m, k, w);
        }
    }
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

/* The model's filter tree. M_CMPX compares expressions xl and xr (xl may
 * be a path with [*]); M_INX is expression xl in the list v; M_ELEM is
 * any(t, kid 0). */
enum { M_CMP, M_IN, M_EXISTS, M_AND, M_OR, M_NOT, M_CMPX, M_INX, M_ELEM };
typedef struct mnode
{
    int kind, op, path, nv, nk;
    int v[3];
    int kid[3];
    int xl, xr;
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

/* ---- expressions (milestone 57) ----------------------------------------------------------- */

/* An expression: a path (paths[path]), an operand (pool lit, or parameter
 * param), arithmetic (op hxq_arith, kids 0 and 1), a negation (kid 0), a
 * function (op hxq_fn, nk kids); over a row (milestone 58, tests/
 * agg_model.h), a row field (column path) or an aggregate (op hxq_agg,
 * of kid 0, -1: count(*); its column path), whose values and names
 * qm_colv and qm_colname give. */
enum { X_PATH, X_LIT, X_ARITH, X_NEG, X_FN, X_COL, X_AGG };
typedef struct mx
{
    int kind, op, path, lit, param, nk;
    int kid[2];
} mx;

static int qm_exprs;
static mx mxs[8192];
static int nmx;

/* A random expression, built in both: its model node through *x. Paths
 * without [*]; konst: operands alone (no path). */
static hxq_qn gen_x(hxq_query *q, int depth, int konst, int *x)
{
    mx *e = &mxs[*x = nmx++];
    int r = (int)(rnd() % 10), p;
    memset(e, 0, sizeof *e);
    if (depth == 0 || r < 4) {
        if (!konst && rnd() % 2) {
            e->kind = X_PATH;
            e->path = in_elem ? EPATH + 1 + (int)(rnd() % (NELEM - 1))
                      : gen_lines && rnd() % 2 ? (rnd() % 2 ? NPATH + 1 : WPATH)
                                               : (int)(rnd() % NPATH);
            return hxq_x_path(q, paths[e->path]);
        }
        e->kind = X_LIT;
        e->lit = (int)(rnd() % NOPERAND);
        {
            hxq_value v = operand_for(q, e->lit, &p);
            e->param = p ? nbind : 0;
            return hxq_x_value(q, v);
        }
    }
    if (r < 7) {
        int a, b;
        hxq_qn ka, kb;
        e->kind = X_ARITH;
        e->op = (int)(rnd() % 5);
        ka = gen_x(q, depth - 1, konst, &a);
        kb = gen_x(q, depth - 1, konst, &b);
        mxs[*x].kid[0] = a;
        mxs[*x].kid[1] = b;
        return hxq_x_arith(q, (hxq_arith)mxs[*x].op, ka, kb);
    }
    if (r < 8) {
        int a;
        hxq_qn ka;
        e->kind = X_NEG;
        ka = gen_x(q, depth - 1, konst, &a);
        mxs[*x].kid[0] = a;
        return hxq_x_neg(q, ka);
    }
    {
        int a, k;
        hxq_qn ks[2];
        e->kind = X_FN;
        e->op = (int)(rnd() % 9);
        e->nk = e->op == HXQ_FN_COALESCE ? 2 : 1;
        for (k = 0; k < mxs[*x].nk; k++) {
            ks[k] = gen_x(q, depth - 1, konst, &a);
            mxs[*x].kid[k] = a;
        }
        return hxq_x_fn(q, (hxq_fn)mxs[*x].op, ks, (uint32_t)mxs[*x].nk);
    }
}

static const char *(*qm_colname)(int col);
static const char *const xagg_ql[6] = { "count", "sum", "min", "max", "avg", "count" };

static const char *const fn_ql[9] = { "abs",    "FLOOR", "ceil",  "Round",   "trunc",
                                      "length", "lower", "UPPER", "coalesce" };
static const char *const arith_ql[5] = { "+", "-", "*", "/", "%" };

/* Expression x as QL text. Where a condition begins (cstart) a first
 * operand is read as a path, so an operand or a negation there goes
 * inside coalesce(e, e), where it is read as a value. */
static void render_x(int x, int cstart, char *out, size_t cap, size_t *at)
{
    const mx *e = &mxs[x];
    int k;
#define PUT(...) (*at += (size_t)snprintf(out + *at, cap - *at, __VA_ARGS__))
    if (cstart && (e->kind == X_LIT || e->kind == X_NEG)) {
        PUT("coalesce(");
        render_x(x, 0, out, cap, at);
        PUT(", ");
        render_x(x, 0, out, cap, at);
        PUT(")");
        return;
    }
    switch (e->kind) {
    case X_PATH:
        PUT("%s", path_name(e->path));
        return;
    case X_COL:
        PUT("%s", qm_colname(e->path));
        return;
    case X_AGG:
        if (e->kid[0] < 0) {
            PUT("count(*)");
            return;
        }
        PUT("%s(%s", xagg_ql[e->op], e->op == HXQ_AGG_COUNT_DISTINCT ? "distinct " : "");
        render_x(e->kid[0], 1, out, cap, at);
        PUT(")");
        return;
    case X_LIT:
        if (e->param)
            PUT("?%d", e->param);
        else
            PUT("%s", pool_ql[e->lit]);
        return;
    case X_NEG:
        PUT("-(");
        render_x(e->kid[0], 0, out, cap, at);
        PUT(")");
        return;
    case X_ARITH:
        PUT("(");
        render_x(e->kid[0], cstart, out, cap, at);
        /* (a - b needs its blanks: a-b is one name) */
        PUT(rnd() % 2 || e->op == HXQ_SUB ? " %s " : "%s", arith_ql[e->op]);
        render_x(e->kid[1], 0, out, cap, at);
        PUT(")");
        return;
    default:
        PUT("%s(", fn_ql[e->op]);
        for (k = 0; k < e->nk; k++) {
            if (k)
                PUT(", ");
            render_x(e->kid[k], 0, out, cap, at);
        }
        PUT(")");
        return;
    }
#undef PUT
}

/* A value as the model sees one: missing (cls 0), a pool value (pool), a
 * number computed (num), a text computed (text). */
typedef struct qv
{
    int cls, pool;
    exr num;
    char text[8];
    size_t tn;
} qv;

static qv qv_pool(int k)
{
    qv v;
    memset(&v, 0, sizeof v);
    v.cls = pv_class(k);
    v.pool = k;
    return v;
}

static qv qv_missing(void)
{
    qv v;
    memset(&v, 0, sizeof v);
    v.pool = -1;
    return v;
}

static void qv_nm(const qv *v, exn *x)
{
    exr n;
    if (v->pool < 0) {
        nm_of(x, &v->num);
        return;
    }
    n.t = pool[v->pool].t;
    n.i = pool[v->pool].i;
    n.u = pool[v->pool].u;
    n.f = pool[v->pool].f;
    nm_of(x, &n);
}

static qv qv_num(exr n)
{
    qv v = qv_missing();
    if (n.t == 'x')
        return v;
    v.cls = 3;
    v.num = n;
    return v;
}

static const char *qv_text(const qv *v, size_t *n)
{
    if (v->pool >= 0) {
        *n = pool[v->pool].sn;
        return pool[v->pool].s;
    }
    *n = v->tn;
    return v->text;
}

static qv (*qm_colv)(int col);
static void m_values(const mdoc *doc, int path, int *v, int *n);

static qv m_xeval(int x, const mdoc *doc)
{
    const mx *e = &mxs[x];
    qv a, b;
    exn na, nb;
    switch (e->kind) {
    case X_PATH:
        if (e->path >= EPATH) { /* v or w of the element */
            int v[3], n;
            m_values(doc, e->path, v, &n);
            return n ? qv_pool(v[0]) : qv_missing();
        }
        return doc->f[e->path] >= 0 ? qv_pool(doc->f[e->path]) : qv_missing();
    case X_COL:
    case X_AGG:
        return qm_colv(e->path);
    case X_LIT:
        return qv_pool(e->lit);
    case X_NEG:
        a = m_xeval(e->kid[0], doc);
        if (a.cls != 3)
            return qv_missing();
        qv_nm(&a, &na);
        return qv_num(nm_neg(&na));
    case X_ARITH:
        a = m_xeval(e->kid[0], doc);
        b = m_xeval(e->kid[1], doc);
        if (a.cls != 3 || b.cls != 3)
            return qv_missing();
        qv_nm(&a, &na);
        qv_nm(&b, &nb);
        return qv_num(nm_op(e->op, &na, &nb));
    default:
        break;
    }
    if (e->op == HXQ_FN_COALESCE) {
        a = m_xeval(e->kid[0], doc);
        return a.cls ? a : m_xeval(e->kid[1], doc);
    }
    a = m_xeval(e->kid[0], doc);
    if (e->op <= HXQ_FN_TRUNC) {
        if (a.cls != 3)
            return qv_missing();
        qv_nm(&a, &na);
        return qv_num(nm_round(e->op, &na));
    }
    if (e->op == HXQ_FN_LENGTH) {
        exr n;
        size_t len, k;
        const char *s;
        memset(&n, 0, sizeof n);
        n.t = 'i';
        if (a.cls == 4) {
            s = qv_text(&a, &len);
            for (k = 0; k < len; k++)
                n.i += ((uint8_t)s[k] & 0xC0) != 0x80;
        } else if (a.cls == 5) {
            n.i = (int64_t)pool[a.pool].sn;
        } else if (a.cls == 6 || a.cls == 7) {
            n.i = hexval(pool[a.pool].s[1]); /* (one hex digit: few elements) */
        } else {
            return qv_missing();
        }
        return qv_num(n);
    }
    if (a.cls != 4)
        return qv_missing();
    {
        qv t = qv_missing();
        const char *s = qv_text(&a, &t.tn);
        size_t k;
        t.cls = 4;
        memcpy(t.text, s, t.tn);
        for (k = 0; k < t.tn; k++) {
            if (e->op == HXQ_FN_LOWER && t.text[k] >= 'A' && t.text[k] <= 'Z')
                t.text[k] = (char)(t.text[k] + 32);
            else if (e->op == HXQ_FN_UPPER && t.text[k] >= 'a' && t.text[k] <= 'z')
                t.text[k] = (char)(t.text[k] - 32);
        }
        return t;
    }
}

/* Two present values of one class in the query order: -1, 0, 1. */
static int qv_cmp(const qv *a, const qv *b)
{
    if (a->pool >= 0 && b->pool >= 0)
        return pool[a->pool].rank < pool[b->pool].rank ? -1
                                                       : pool[a->pool].rank > pool[b->pool].rank;
    if (a->cls == 3) {
        exn x, y;
        qv_nm(a, &x);
        qv_nm(b, &y);
        return nm_cmp(&x, &y);
    }
    {
        size_t an, bn;
        const char *as = qv_text(a, &an), *bs = qv_text(b, &bn);
        int c = memcmp(as, bs, an < bn ? an : bn);
        if (c)
            return c < 0 ? -1 : 1;
        return an < bn ? -1 : an > bn;
    }
}

/* Does a compare with b as op says (!= taken as =)? */
static int qv_holds(int op, const qv *a, const qv *b)
{
    int c;
    if (!a->cls || a->cls != b->cls)
        return 0;
    c = qv_cmp(a, b);
    switch (op) {
    case HXQ_EQ:
    case HXQ_NE: return c == 0;
    case HXQ_LT: return c < 0;
    case HXQ_LE: return c <= 0;
    case HXQ_GT: return c > 0;
    default:     return c >= 0;
    }
}

/* The order of values (missing first, then by class): -1, 0, 1. */
static int qv_order(const qv *a, const qv *b)
{
    if (a->cls != b->cls)
        return a->cls < b->cls ? -1 : 1;
    return a->cls ? qv_cmp(a, b) : 0;
}

static int gen_path(void)
{
    if (in_elem)
        return EPATH + (int)(rnd() % NELEM);
    return (int)(rnd() % (qm_arrays ? NPATH + NSTAR : NPATH));
}

/* A random filter, built in both: its model node through *m. */
static hxq_qn gen_filter(hxq_query *q, int depth, int *m)
{
    mnode *x = &mn[*m = nmn++];
    int r = (int)(rnd() % 10), i, p;
    memset(x, 0, sizeof *x);
    memset(param_of[*m], 0, sizeof param_of[*m]);
    if (qm_elems && !in_elem && rnd() % 3 == 0) { /* any(t, ...) */
        int kid;
        hxq_qn n;
        x->kind = M_ELEM;
        in_elem = 1;
        n = gen_filter(q, 1 + (int)(rnd() % 2), &kid);
        in_elem = 0;
        mn[*m].kid[0] = kid;
        return hxq_q_elem(q, "t", n);
    }
    if ((depth == 0 || r < 4) && qm_exprs && rnd() % 2) {
        /* expressions compared: a path (with [*] too) and one of operands
         * alone (computed at the open: an index can answer it), or any two;
         * or an expression in a list */
        int a, b, k;
        hxq_qn ka, kb;
        r = (int)(rnd() % 8);
        if (r < 5) {
            x->kind = M_CMPX;
            x->op = (int)(rnd() % 6);
            if (r < 2) {
                mx *e = &mxs[a = nmx++];
                memset(e, 0, sizeof *e);
                e->kind = X_PATH;
                e->path = gen_path();
                ka = hxq_x_path(q, paths[e->path]);
                kb = gen_x(q, 2, 1, &b);
            } else {
                ka = gen_x(q, 2, 0, &a);
                kb = gen_x(q, 2, r == 4, &b);
            }
            if (rnd() % 4 == 0 && mxs[a].path < NPATH) { /* the other way round */
                static const int sw[6] = { HXQ_EQ, HXQ_NE, HXQ_GT, HXQ_GE, HXQ_LT, HXQ_LE };
                hxq_qn kt = ka;
                int t = a;
                ka = kb;
                kb = kt;
                a = b;
                b = t;
                mn[*m].op = sw[mn[*m].op];
            }
            mn[*m].xl = a;
            mn[*m].xr = b;
            return hxq_q_cmpx(q, ka, (hxq_op)mn[*m].op, kb);
        }
        {
            hxq_value v[3];
            x->kind = M_INX;
            ka = gen_x(q, 2, 0, &a);
            mn[*m].xl = a;
            mn[*m].nv = (int)(rnd() % 4);
            for (k = 0; k < mn[*m].nv; k++) {
                mn[*m].v[k] = (int)(rnd() % NOPERAND);
                v[k] = operand_for(q, mn[*m].v[k], &p);
                param_of[*m][k] = p ? nbind : 0;
            }
            return hxq_q_inx(q, ka, v, (uint32_t)mn[*m].nv);
        }
    }
    if (depth == 0 || r < 4) {
        x->path = gen_path();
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
    case M_ELEM:
        PUT(rnd() % 2 ? "any(t, " : "ANY ( t,");
        render(x->kid[0], out, cap, at);
        PUT(")");
        return;
    case M_EXISTS:
        PUT("exists( %s )", path_name(x->path));
        return;
    case M_CMPX:
        render_x(x->xl, 1, out, cap, at);
        PUT(" %s ", op_ql[x->op]);
        render_x(x->xr, 0, out, cap, at);
        return;
    case M_INX:
    case M_IN:
        if (x->kind == M_INX)
            render_x(x->xl, 1, out, cap, at);
        else
            PUT("%s", path_name(x->path));
        PUT(" in [");
        for (k = 0; k < x->nv; k++) {
            if (param_of[i][k])
                PUT("%s?%d", k ? ", " : "", param_of[i][k]);
            else
                PUT("%s%s", k ? ", " : "", pool_ql[x->v[k]]);
        }
        PUT("]");
        return;
    default:
        PUT("%s%s", path_name(x->path), op_ql[x->op]);
        if (param_of[i][0])
            PUT(" ?%d", param_of[i][0]);
        else
            PUT(" %s", pool_ql[x->v[0]]);
        return;
    }
#undef PUT
}

/* The values a path reaches in doc (pool indexes; MAPV: a map, which no
 * operand equals): *n of them. */
#define MAPV (-2)
static int m_elem; /* the element an any(t, ...) is at */
static void m_values(const mdoc *doc, int path, int *v, int *n)
{
    int k;
    *n = 0;
    if (path < NPATH) {
        if (doc->f[path] >= 0)
            v[(*n)++] = doc->f[path];
        return;
    }
    if (doc->tkind != 1 && doc->tkind != 2)
        return; /* none, or not an array: nothing */
    if (path >= EPATH) { /* of the element m_elem: itself, its v or w */
        k = path == EPATH ? (doc->tkind == 1 ? doc->t[m_elem] : MAPV)
            : doc->tkind != 2 ? -1 : path <= EPATH + 2 ? doc->t[m_elem] : doc->w[m_elem];
        if (k != -1)
            v[(*n)++] = k;
        return;
    }
    for (k = 0; k < doc->nt; k++) {
        if (path == NPATH) /* t[*]: the elements */
            v[(*n)++] = doc->tkind == 1 ? doc->t[k] : MAPV;
        else if (doc->tkind == 2 && doc->t[k] >= 0) /* t[*].v */
            v[(*n)++] = doc->t[k];
    }
}

/* Does value f (a pool index, or MAPV) satisfy leaf x, != taken as =? */
static int m_holds(const mnode *x, int f)
{
    int k;
    if (x->kind == M_EXISTS)
        return 1;
    if (f == MAPV)
        return 0;
    if (x->kind == M_IN) {
        for (k = 0; k < x->nv; k++)
            if (pv_class(f) == pv_class(x->v[k]) && pool[f].rank == pool[x->v[k]].rank)
                return 1;
        return 0;
    }
    if (pv_class(f) != pv_class(x->v[0]))
        return 0;
    {
        int a = pool[f].rank, b = pool[x->v[0]].rank;
        switch (x->op) {
        case HXQ_EQ:
        case HXQ_NE: return a == b;
        case HXQ_LT: return a < b;
        case HXQ_LE: return a <= b;
        case HXQ_GT: return a > b;
        default:     return a >= b;
        }
    }
}

static int m_eval(int i, const mdoc *doc)
{
    const mnode *x = &mn[i];
    int k, v[3], nv, any = 0;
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
    case M_ELEM:
        for (k = 0; k < (doc->tkind == 1 || doc->tkind == 2 ? doc->nt : 0) && !any; k++) {
            m_elem = k;
            any = m_eval(x->kid[0], doc);
        }
        return any;
    case M_CMPX: {
        qv b = m_xeval(x->xr, doc);
        const mx *l = &mxs[x->xl];
        if (l->kind == X_PATH && l->path >= NPATH) { /* any value of a [*] path */
            m_values(doc, l->path, v, &nv);
            for (k = 0; k < nv && !any; k++)
                if (v[k] != MAPV) {
                    qv a = qv_pool(v[k]);
                    any = b.cls && qv_holds(x->op, &a, &b);
                }
        } else {
            qv a = m_xeval(x->xl, doc);
            any = b.cls && qv_holds(x->op, &a, &b);
        }
        return x->op == HXQ_NE ? !any : any;
    }
    case M_INX: {
        qv a = m_xeval(x->xl, doc);
        for (k = 0; k < x->nv && !any; k++) {
            qv b = qv_pool(x->v[k]);
            any = qv_holds(HXQ_EQ, &a, &b);
        }
        return any;
    }
    default:
        break;
    }
    /* any value the path reaches; != : none equal */
    m_values(doc, x->path, v, &nv);
    for (k = 0; k < nv && !any; k++)
        any = m_holds(x, v[k]);
    return x->kind == M_CMP && x->op == HXQ_NE ? !any : any;
}

/* The order: by paths[ord_path[k]], or with ord_x[k] >= 0 (milestone 57)
 * by that expression's value. */
static int nord, ord_path[2], ord_desc[2], ord_x[2] = { -1, -1 };

/* An order key computed for a document, kept while one sort goes on
 * (computing is slow, sorting asks often): the documents' keys, by the
 * document's address. */
static struct
{
    const mdoc *d;
    int x;
    qv v;
} okeys[2 * NDOC];
static int nokeys;

static qv order_key(int x, const mdoc *d)
{
    int k;
    for (k = 0; k < nokeys; k++)
        if (okeys[k].d == d && okeys[k].x == x)
            return okeys[k].v;
    if (nokeys == 2 * NDOC)
        nokeys = 0; /* (a new sort: start again) */
    okeys[nokeys].d = d;
    okeys[nokeys].x = x;
    okeys[nokeys].v = m_xeval(x, d);
    return okeys[nokeys++].v;
}

static int m_order(const void *pa, const void *pb)
{
    const mdoc *a = *(const mdoc *const *)pa, *b = *(const mdoc *const *)pb;
    int k, c;
    uint32_t n;
    for (k = 0; k < nord; k++) {
        if (ord_x[k] >= 0) {
            qv va = order_key(ord_x[k], a), vb = order_key(ord_x[k], b);
            c = qv_order(&va, &vb);
        } else {
            int fa = a->f[ord_path[k]], fb = b->f[ord_path[k]];
            int ra = fa < 0 ? -1 : pool[fa].rank, rb = fb < 0 ? -1 : pool[fb].rank;
            c = ra < rb ? -1 : ra > rb;
        }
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

/* The ids of the documents ms[0..NDOC) where node m holds (all for m < 0),
 * as run() shows a set: sorted, comma-separated. */
static void m_set(const mdoc *ms, int m, int negate, char *out, size_t cap)
{
    char ids[NDOC][24];
    size_t n = 0, i, at = 0;
    int k;
    for (k = 0; k < NDOC; k++)
        if (qm_live(&ms[k]) && (m < 0 || m_eval(m, &ms[k]) != negate))
            show_id(ms[k].id, ms[k].idlen, ids[n++], 24);
    qsort(ids, n, 24, show_cmp);
    out[0] = 0;
    for (i = 0; i < n; i++)
        at += (size_t)snprintf(out + at, cap - at, "%s%s", i ? "," : "", ids[i]);
}

#endif /* HXQ_TEST_QUERY_MODEL_H */
