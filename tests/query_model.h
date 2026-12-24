/*
 * query_model.h - the query model: a pool of values in their order
 * (docs/QUERY.md), random documents with up to four fields from it,
 * random filters built both through the builder and in the model, the
 * model's verdict on each document, the QL text of a filter, and the
 * model's orders. tests/query.c checks queries against it; tests/docsnap.c
 * checks the queries of document snapshots. A document may expire
 * (milestone 47): at exp, by the model's clock qm_now, it is not in its
 * collection (qm_live). Header-only: static
 * functions and state, one copy per suite.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQ_TEST_QUERY_MODEL_H
#define HXQ_TEST_QUERY_MODEL_H

#include "hxq_doc.h"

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
static const char *const paths[NPATH + NSTAR] = { "a", "b", "n.x", "c", "t[*]", "t[*].v" };

/* With qm_arrays, documents may have t: an array of values, an array of
 * maps {"v": value} (or {}), or a value that is not an array; filters
 * then name t[*] and t[*].v too. Off, nothing is drawn for them. */
static int qm_arrays;

typedef struct mdoc
{
    uint8_t id[8];
    uint32_t idlen; /* 0: replaced by a later document with its id */
    int f[NPATH];   /* pool index, or -1 */
    int nkind;      /* n: none, a map with x, a map without, a number */
    int tkind;      /* t: none, values, maps with v, a value (qm_arrays) */
    int nt, t[3];   /* its elements' values (-1 in maps: no v), or t[0] */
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
    if (qm_arrays) {
        int e;
        m->tkind = (int)(rnd() % 4);
        m->nt = m->tkind == 3 ? 1 : m->tkind ? (int)(rnd() % 4) : 0;
        for (e = 0; e < m->nt; e++) /* operands mostly, so that = can hold; t
                                       itself not an array: a scalar */
            m->t[e] = m->tkind == 2 && rnd() % 4 == 0 ? -1
                      : (int)(rnd() % (m->tkind == 3 || rnd() % 3 ? NOPERAND : NPOOL));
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
            for (k = 0; k < m->nt; k++) {
                if (m->tkind == 1) {
                    w_value(w, m->t[k]);
                } else if (m->t[k] < 0) {
                    w_head(w, 5, 0);
                } else {
                    w_head(w, 5, 1);
                    w_text(w, "v");
                    w_value(w, m->t[k]);
                }
            }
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
        x->path = (int)(rnd() % (qm_arrays ? NPATH + NSTAR : NPATH));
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

/* The values a path reaches in doc (pool indexes; MAPV: a map, which no
 * operand equals): *n of them. */
#define MAPV (-2)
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
    default:
        break;
    }
    /* any value the path reaches; != : none equal */
    m_values(doc, x->path, v, &nv);
    for (k = 0; k < nv && !any; k++)
        any = m_holds(x, v[k]);
    return x->kind == M_CMP && x->op == HXQ_NE ? !any : any;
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
