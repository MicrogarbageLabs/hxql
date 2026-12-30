/*
 * update_model.h - a model of updates (docs/QUERY.md, "Updates"): documents
 * as trees of values, random ones, random expressions, conditions and
 * actions built both through the builders and here, and written in the QL,
 * and the actions run on a tree. Its arithmetic is tests/num_model.h's; two values are
 * compared by their bytes (hxq__cbor_cmp, which tests/query.c checks).
 *
 * It works another way than src/hxq_update.c, which splices bytes and
 * removes last, in descending order: here a removed value leaves a hole
 * in its tree, and the holes go at the end. Header-only.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQ_TEST_UPDATE_MODEL_H
#define HXQ_TEST_UPDATE_MODEL_H

#include "hxq_doc.h"
#include "hxq_doc_internal.h"
#define HXQ_NUM_MODEL_FULL
#include "num_model.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t um_rng;
static uint32_t um_rnd(void)
{
    um_rng ^= um_rng << 13;
    um_rng ^= um_rng >> 17;
    um_rng ^= um_rng << 5;
    return um_rng;
}

/* ---- values ------------------------------------------------------------------------- */

typedef struct uv
{
    char t; /* z null, b boolean, N number, s text, a array, m map; 0: a hole */
    int b;
    exr num;
    char s[24];
    char key[48]; /* in a map: its field */
    int nk, ck;
    struct uv **k;
} uv;

static uv *uv_new(char t)
{
    uv *v = (uv *)calloc(1, sizeof *v);
    if (!v)
        abort();
    v->t = t;
    return v;
}

static void uv_free(uv *v)
{
    int i;
    if (!v)
        return;
    for (i = 0; i < v->nk; i++)
        uv_free(v->k[i]);
    free(v->k);
    free(v);
}

static void uv_add(uv *v, uv *kid)
{
    if (v->nk == v->ck) {
        v->ck = v->ck ? 2 * v->ck : 4;
        v->k = (uv **)realloc(v->k, (size_t)v->ck * sizeof *v->k);
        if (!v->k)
            abort();
    }
    v->k[v->nk++] = kid;
}

static uv *uv_copy(const uv *v)
{
    uv *c;
    int i;
    if (!v)
        return NULL;
    c = uv_new(v->t);
    *c = *v;
    c->k = NULL;
    c->nk = c->ck = 0;
    for (i = 0; i < v->nk; i++)
        uv_add(c, uv_copy(v->k[i]));
    return c;
}

static uv *uv_int(int64_t i)
{
    uv *v = uv_new('N');
    v->num.t = 'i';
    v->num.i = i;
    return v;
}

static uv *uv_flt(double f)
{
    uv *v = uv_new('N');
    v->num.t = 'f';
    v->num.f = f;
    return v;
}

static uv *uv_txt(const char *s)
{
    uv *v = uv_new('s');
    strcpy(v->s, s);
    return v;
}

static uv *uv_field(uv *map, const char *key, uv *v)
{
    strcpy(v->key, key);
    uv_add(map, v);
    return v;
}

typedef struct ubytes
{
    uint8_t *p;
    size_t n, cap;
} ubytes;

static void ub_put(ubytes *b, const void *p, size_t n)
{
    if (b->n + n > b->cap) {
        b->cap = 2 * (b->n + n) + 64;
        b->p = (uint8_t *)realloc(b->p, b->cap);
        if (!b->p)
            abort();
    }
    memcpy(b->p + b->n, p, n);
    b->n += n;
}

static void ub_head(ubytes *b, int major, uint32_t arg) /* (wide: not canonical) */
{
    uint8_t h[5];
    h[0] = (uint8_t)(major << 5 | 26);
    h[1] = (uint8_t)(arg >> 24);
    h[2] = (uint8_t)(arg >> 16);
    h[3] = (uint8_t)(arg >> 8);
    h[4] = (uint8_t)arg;
    ub_put(b, h, 5);
}

static void uv_put(const uv *v, ubytes *b)
{
    uint8_t t[9];
    int i;
    switch (v->t) {
    case 'z': ub_put(b, "\xF6", 1); return;
    case 'b': ub_put(b, v->b ? "\xF5" : "\xF4", 1); return;
    case 'N': ub_put(b, t, nv_cbor(&v->num, t)); return;
    case 's':
        ub_head(b, 3, (uint32_t)strlen(v->s));
        ub_put(b, v->s, strlen(v->s));
        return;
    default:
        ub_head(b, v->t == 'a' ? 4 : 5, (uint32_t)v->nk);
        for (i = 0; i < v->nk; i++) {
            if (v->t == 'm') {
                ub_head(b, 3, (uint32_t)strlen(v->k[i]->key));
                ub_put(b, v->k[i]->key, strlen(v->k[i]->key));
            }
            uv_put(v->k[i], b);
        }
        return;
    }
}

/* v's canonical bytes (malloc'd), or NULL when it nests deeper than 32. */
static uint8_t *uv_canon(const uv *v, size_t *n)
{
    hxq_mem mem;
    hxq_buf out;
    ubytes b;
    uint8_t *p = NULL;
    memset(&b, 0, sizeof b);
    uv_put(v, &b);
    if (hxq__mem_init(&mem, NULL) != HXQ_OK)
        abort();
    hxq__buf_init(&out, &mem);
    *n = 0;
    if (hxq__cbor_canon(&mem, b.p, b.n, HXQ_DOC_MAX_DEPTH, &out, NULL) == HXQ_OK) {
        p = (uint8_t *)malloc(out.n);
        if (!p)
            abort();
        memcpy(p, out.p, out.n);
        *n = out.n;
    }
    hxq__buf_free(&out);
    free(b.p);
    return p;
}

/* The order of two values, missing (NULL) first. */
static int uv_cmp(const uv *a, const uv *b)
{
    ubytes x, y;
    int c;
    (void)nm_cmp; /* (of the number model, unused here) */
    (void)nv_same;
    (void)nm_round;
    (void)nm_neg;
    (void)nm_minus_2_64;
    if (!a || !b)
        return (a != NULL) - (b != NULL);
    memset(&x, 0, sizeof x);
    memset(&y, 0, sizeof y);
    uv_put(a, &x);
    uv_put(b, &y);
    c = hxq__cbor_cmp(x.p, x.n, y.p, y.n);
    free(x.p);
    free(y.p);
    return c;
}

static int uv_class(const uv *a) /* (equal exactly when hxql's are) */
{
    return a->t;
}

/* ---- paths ---------------------------------------------------------------------------- */

/* Fields with keys of every head size, and names that sort around each
 * other; documents have some of them. */
#define UM_LONG "a_field_whose_name_takes_a_two_byte_head"
static const char *const um_paths[] = {
    "n", "o", "u", "m", "m.x", "m.y", "m.z.w", "m.z", "t", "t[0]", "t[1]", "t[2]",
    "g", "g[0].v", "g[1].v", "g[1]", "nn", UM_LONG, "m." UM_LONG ".q", "n.x", "t.x",
    "m[0]", "\"q.\\\"1\"", "t[7]",
};
#define UM_NPATH ((int)(sizeof um_paths / sizeof um_paths[0]))

typedef struct useg
{
    char name[48];
    int index; /* -1: a name */
} useg;

static int um_split(const char *p, useg *s)
{
    int n = 0;
    while (*p) {
        size_t k = 0;
        if (*p == '.')
            p++;
        s[n].index = -1;
        if (*p == '[') {
            s[n].index = atoi(p + 1);
            s[n].name[0] = 0;
            p = strchr(p, ']') + 1;
        } else if (*p == '"') {
            for (p++; *p != '"'; p++) {
                if (*p == '\\')
                    p++;
                s[n].name[k++] = *p;
            }
            p++;
            s[n].name[k] = 0;
        } else {
            while (*p && *p != '.' && *p != '[')
                s[n].name[k++] = *p++;
            s[n].name[k] = 0;
        }
        n++;
    }
    return n;
}

/* One path the other, or inside it? */
static int um_inside(const char *a, const char *b)
{
    useg x[8], y[8];
    int nx = um_split(a, x), ny = um_split(b, y), i;
    for (i = 0; i < nx && i < ny; i++)
        if (x[i].index != y[i].index || strcmp(x[i].name, y[i].name) != 0)
            return 0;
    return 1;
}

/* v's slot for one step, or NULL. */
static uv **um_step(uv *v, const useg *s)
{
    int i;
    if (s->index >= 0)
        return v->t == 'a' && s->index < v->nk ? &v->k[s->index] : NULL;
    if (v->t == 'm')
        for (i = 0; i < v->nk; i++)
            if (v->k[i]->t && strcmp(v->k[i]->key, s->name) == 0)
                return &v->k[i];
    return NULL;
}

static uv **um_slot(uv **root, const char *path)
{
    useg s[8];
    int n = um_split(path, s), i;
    uv **at = root;
    for (i = 0; at && i < n; i++)
        at = um_step(*at, &s[i]);
    return at;
}

static const uv *um_get(const uv *doc, const char *path)
{
    uv *d = (uv *)doc, **at = um_slot(&d, path);
    return at ? *at : NULL;
}

/* ---- random documents --------------------------------------------------------------------- */

static uv *um_scalar(void)
{
    static const char *const texts[4] = { "", "a", "ab", "a text of some length" };
    switch (um_rnd() % 9) {
    case 0: return uv_new('z');
    case 1: {
        uv *v = uv_new('b');
        v->b = (int)(um_rnd() % 2);
        return v;
    }
    case 2:
    case 3: return uv_txt(texts[um_rnd() % 4]);
    case 4: return uv_flt((double)(um_rnd() % 7) / 2 - 1);
    case 5: return uv_int((int64_t)(um_rnd() % 3) * 100000 - 7);
    default: return uv_int((int64_t)(um_rnd() % 5));
    }
}

static uv *um_array(void)
{
    uv *a = uv_new('a');
    int n = (int)(um_rnd() % 4);
    while (n--)
        uv_add(a, um_scalar());
    return a;
}

static uv *um_doc(int uniq)
{
    uv *d = uv_new('m'), *m;
    if (um_rnd() % 4)
        uv_field(d, "n", um_scalar());
    uv_field(d, "o", uv_int((int64_t)(um_rnd() % 12)));
    if (uniq && um_rnd() % 3)
        uv_field(d, "u", uv_int((int64_t)(um_rnd() % 60)));
    if (um_rnd() % 4)
        uv_field(d, "t", um_rnd() % 24 ? um_array() : um_scalar());
    if (um_rnd() % 3) {
        m = uv_field(d, "m", uv_new('m'));
        if (um_rnd() % 2)
            uv_field(m, "x", um_scalar());
        if (um_rnd() % 2)
            uv_field(m, "z", um_rnd() % 3 ? uv_new('m') : um_scalar());
    }
    if (um_rnd() % 3 == 0) {
        int i;
        m = uv_field(d, "g", uv_new('a'));
        for (i = (int)(um_rnd() % 3); i > 0; i--) {
            uv *e = uv_new('m');
            uv_field(e, "v", um_scalar());
            uv_add(m, e);
        }
    }
    if (um_rnd() % 5 == 0)
        uv_field(d, UM_LONG, um_scalar());
    if (um_rnd() % 5 == 0)
        uv_field(d, "q.\"1", um_array());
    return d;
}

/* ---- expressions ------------------------------------------------------------------------ */

enum { U_LIT, U_PATH, U_ARITH, U_COALESCE, U_LENGTH };
typedef struct ux
{
    int kind, op, path, param;
    uv *lit;
    struct ux *a, *b;
} ux;

static void ux_free(ux *e)
{
    if (!e)
        return;
    ux_free(e->a);
    ux_free(e->b);
    uv_free(e->lit);
    free(e);
}

static hxq_value um_value(const uv *v)
{
    switch (v->t) {
    case 'z': return hxq_v_null();
    case 'b': return hxq_v_bool(v->b);
    case 's': return hxq_v_text(v->s);
    default:
        return v->num.t == 'f' ? hxq_v_float(v->num.f)
               : v->num.t == 'u' ? hxq_v_uint(v->num.u) : hxq_v_int(v->num.i);
    }
}

/* The parameters of the update being made, to bind. */
static const uv *um_par[64];
static int um_npar;

static ux *um_expr(hxq_query *q, int depth, hxq_qn *out)
{
    ux *e = (ux *)calloc(1, sizeof *e);
    uint32_t r = um_rnd() % 10;
    hxq_qn k[2];
    if (!e)
        abort();
    if (depth == 0 || r < 6) {
        if (r % 2) {
            e->kind = U_PATH;
            e->path = (int)(um_rnd() % (uint32_t)UM_NPATH);
            *out = hxq_x_path(q, um_paths[e->path]);
        } else {
            e->kind = U_LIT;
            e->lit = um_scalar();
            if (um_rnd() % 4 == 0 && um_npar < 60) {
                um_par[um_npar++] = e->lit;
                e->param = um_npar;
                *out = hxq_x_value(q, hxq_v_param((uint32_t)um_npar));
            } else {
                *out = hxq_x_value(q, um_value(e->lit));
            }
        }
        return e;
    }
    e->a = um_expr(q, depth - 1, &k[0]);
    if (r == 9) {
        e->kind = U_LENGTH;
        *out = hxq_x_fn(q, HXQ_FN_LENGTH, k, 1);
        return e;
    }
    e->b = um_expr(q, depth - 1, &k[1]);
    if (r == 8) {
        e->kind = U_COALESCE;
        *out = hxq_x_fn(q, HXQ_FN_COALESCE, k, 2);
        return e;
    }
    e->kind = U_ARITH;
    e->op = (int)(um_rnd() % 3); /* + - * */
    *out = hxq_x_arith(q, (hxq_arith)e->op, k[0], k[1]);
    return e;
}

static uv *uv_result(exr n)
{
    uv *v;
    if (n.t == 'x')
        return NULL;
    v = uv_new('N');
    v->num = n;
    return v;
}

/* Its value on doc: the caller's, NULL if missing. */
static uv *ux_eval(const ux *e, const uv *doc)
{
    uv *a, *b, *r = NULL;
    if (e->kind == U_LIT)
        return uv_copy(e->lit);
    if (e->kind == U_PATH)
        return uv_copy(um_get(doc, um_paths[e->path]));
    a = ux_eval(e->a, doc);
    if (e->kind == U_LENGTH) {
        if (a && a->t == 's')
            r = uv_int((int64_t)strlen(a->s)); /* (ASCII) */
        else if (a && (a->t == 'a' || a->t == 'm'))
            r = uv_int(a->nk);
        uv_free(a);
        return r;
    }
    if (e->kind == U_COALESCE)
        return a ? a : ux_eval(e->b, doc);
    b = ux_eval(e->b, doc);
    if (a && b && a->t == 'N' && b->t == 'N') {
        static exn x, y;
        nm_of(&x, &a->num);
        nm_of(&y, &b->num);
        r = uv_result(nm_op(e->op, &x, &y));
    }
    uv_free(a);
    uv_free(b);
    return r;
}

/* ---- actions ----------------------------------------------------------------------------- */

/* A pull's condition on an element: one or two comparisons (nc) of it, or
 * of its v, with a value, and-ed or or-ed, or not. */
typedef struct ucond
{
    int nc, any, neg;
    int v[2], op[2];
    uv *lit[2];
} ucond;

typedef struct uact
{
    int kind; /* HXQ__ACT_* */
    int path;
    ux *e;
    ucond c; /* c.nc: a pull by condition */
} uact;

static int um_conds; /* draw them (off: older rounds draw as they did) */

typedef struct update
{
    uact a[6];
    int n;
    /* the matches */
    int where;    /* 0: all; 1: path op value; 2: exists; 3: t[*] = value */
    int wpath, wop;
    uv *wv;
    int order, desc; /* by "o"; by a path of um_paths */
    int limit, offset; /* -1: none */
} update;

static void update_free(update *u)
{
    int i;
    for (i = 0; i < u->n; i++)
        ux_free(u->a[i].e);
    for (i = 0; i < u->n; i++) {
        uv_free(u->a[i].c.lit[0]);
        uv_free(u->a[i].c.lit[1]);
    }
    uv_free(u->wv);
}

static hxq_status um_act(hxq_query *q, int kind, const char *path, hxq_qn e)
{
    switch (kind) {
    case HXQ__ACT_SET: return hxq_query_set(q, path, e);
    case HXQ__ACT_UNSET: return hxq_query_unset(q, path);
    case HXQ__ACT_PUSH: return hxq_query_push(q, path, e);
    case HXQ__ACT_ADD: return hxq_query_add(q, path, e);
    default: return hxq_query_pull(q, path, e);
    }
}

static hxq_qn um_cond(hxq_query *q, ucond *c)
{
    hxq_qn k[2] = { -1, -1 };
    int i;
    c->nc = 1 + (int)(um_rnd() % 2);
    c->any = (int)(um_rnd() % 2);
    c->neg = um_rnd() % 4 == 0;
    for (i = 0; i < c->nc; i++) {
        c->v[i] = um_rnd() % 3 == 0;
        c->op[i] = (int)(um_rnd() % 6);
        c->lit[i] = um_scalar();
        k[i] = hxq_q_cmp(q, c->v[i] ? "v" : "@", (hxq_op)c->op[i], um_value(c->lit[i]));
    }
    if (c->nc == 2)
        k[0] = c->any ? hxq_q_or(q, k[0], k[1]) : hxq_q_and(q, k[0], k[1]);
    return c->neg ? hxq_q_not(q, k[0]) : k[0];
}

/* Random actions (at least one), none inside another. */
static void um_actions(hxq_query *q, update *u)
{
    /* mostly ones that few documents refuse; or u, a unique value, moved */
    static const int calm[7] = { 0, 1, 2, 4, 5, 16, 17 };
    int want = 1 + (int)(um_rnd() % 4), tries, i, wild = um_rnd() % 4 == 0;
    memset(u, 0, sizeof *u);
    u->limit = u->offset = -1;
    um_npar = 0;
    if (um_rnd() % 5 == 0) { /* u = u + 1, or - 1, ... */
        hxq_qn a, b;
        ux *e = (ux *)calloc(1, sizeof *e);
        if (!e)
            abort();
        e->kind = U_ARITH;
        e->op = (int)(um_rnd() % 2);
        e->a = (ux *)calloc(1, sizeof *e);
        e->b = (ux *)calloc(1, sizeof *e);
        if (!e->a || !e->b)
            abort();
        e->a->kind = U_PATH;
        e->a->path = 2;
        e->b->kind = U_LIT;
        e->b->lit = uv_int((int64_t)(1 + um_rnd() % 3));
        a = hxq_x_path(q, "u");
        b = hxq_x_value(q, um_value(e->b->lit));
        if (hxq_query_set(q, "u", hxq_x_arith(q, (hxq_arith)e->op, a, b)) != HXQ_OK)
            abort();
        u->a[0].kind = HXQ__ACT_SET;
        u->a[0].path = 2;
        u->a[0].e = e;
        u->n = 1;
    }
    for (tries = 0; tries < 20 && u->n < want; tries++) {
        uact *a = &u->a[u->n];
        uint32_t r = um_rnd() % 20;
        hxq_qn e = -1;
        int clash = 0;
        /* mostly paths that a document can have so */
        a->path = um_rnd() % 6 ? 19 : UM_NPATH; /* (one draw at a time: the same
                                                  documents everywhere) */
        a->path = (int)(um_rnd() % (uint32_t)a->path);
        a->kind = r < 9 ? HXQ__ACT_SET : r < 13 ? HXQ__ACT_UNSET : r < 15 ? HXQ__ACT_PUSH
                  : r < 17 ? HXQ__ACT_ADD : HXQ__ACT_PULL;
        if (a->kind >= HXQ__ACT_PUSH && um_rnd() % 5)
            a->path = 8; /* t, an array */
        else if (a->kind == HXQ__ACT_SET && !wild)
            a->path = calm[um_rnd() % 7];
        for (i = 0; i < u->n; i++)
            clash |= um_inside(um_paths[a->path], um_paths[u->a[i].path]);
        if (clash)
            continue;
        a->e = NULL;
        if (um_conds && a->kind == HXQ__ACT_PULL && um_rnd() % 4) {
            if (um_rnd() % 3 == 0) /* g, an array of maps with v */
                a->path = 12;
            for (i = 0; i < u->n; i++)
                clash |= um_inside(um_paths[a->path], um_paths[u->a[i].path]);
            if (clash)
                continue;
            e = um_cond(q, &a->c);
        } else if (a->kind != HXQ__ACT_UNSET)
            a->e = um_expr(q, 2, &e);
        if (um_act(q, a->kind, um_paths[a->path], e) != HXQ_OK)
            abort();
        u->n++;
    }
}

/* Random matches for the update, through the builders too. */
static void um_matches(hxq_query *q, update *u)
{
    static const char *const by[3] = { "n", "o", "u" };
    hxq_qn k;
    u->where = (int)(um_rnd() % 5);
    if (u->where > 3)
        u->where = 1;
    u->wpath = (int)(um_rnd() % 3);
    u->wop = (int)(um_rnd() % 6);
    if (u->where == 1 || u->where == 3) {
        u->wv = u->wpath && u->where == 1 ? uv_int((int64_t)(um_rnd() % 12)) : um_scalar();
        k = u->where == 1 ? hxq_q_cmp(q, by[u->wpath], (hxq_op)u->wop, um_value(u->wv))
                          : hxq_q_cmp(q, "t[*]", HXQ_EQ, um_value(u->wv));
        if (hxq_query_where(q, k) != HXQ_OK)
            abort();
    } else if (u->where == 2) {
        if (hxq_query_where(q, hxq_q_exists(q, by[u->wpath])) != HXQ_OK)
            abort();
    }
    if (um_rnd() % 3 == 0) {
        u->order = 1 + (int)(um_rnd() % 3);
        u->desc = (int)(um_rnd() % 2);
        if (hxq_query_order(q, by[u->order - 1], u->desc) != HXQ_OK)
            abort();
        if (um_rnd() % 4) {
            u->limit = (int)(um_rnd() % 9);
            hxq_query_limit(q, (uint64_t)u->limit);
        }
        if (um_rnd() % 3 == 0) {
            u->offset = (int)(um_rnd() % 4);
            hxq_query_offset(q, (uint64_t)u->offset);
        }
    }
}

static void um_bind(hxq_query *q)
{
    int i;
    for (i = 0; i < um_npar; i++)
        if (hxq_query_bind(q, (uint32_t)i + 1, um_value(um_par[i])) != HXQ_OK)
            abort();
}

static const char *const um_by[3] = { "n", "o", "u" };

/* ---- the update in the QL ------------------------------------------------------------------ */

typedef struct utext
{
    char s[4096];
    size_t n;
    int bad; /* it has no text: a quoted name where a value is read */
} utext;

static void ut(utext *t, const char *s)
{
    size_t n = strlen(s);
    if (t->n + n >= sizeof t->s)
        abort();
    memcpy(t->s + t->n, s, n + 1);
    t->n += n;
}

static void ut_value(utext *t, const uv *v)
{
    char b[64];
    switch (v->t) {
    case 'z': ut(t, "null"); return;
    case 'b': ut(t, v->b ? "TRUE" : "false"); return;
    case 's': /* (none has a quote or a backslash) */
        ut(t, "\"");
        ut(t, v->s);
        ut(t, "\"");
        return;
    default:
        if (v->num.t == 'f') { /* halves: exact, and a double by its point */
            snprintf(b, sizeof b, "%.1f", v->num.f);
        } else if (v->num.t == 'u') {
            snprintf(b, sizeof b, "%llu", (unsigned long long)v->num.u);
        } else {
            snprintf(b, sizeof b, "%lld", (long long)v->num.i);
        }
        ut(t, b);
    }
}

static void ut_expr(utext *t, const ux *e)
{
    static const char *const op[3] = { " + ", " - ", "*" };
    char b[16];
    switch (e->kind) {
    case U_LIT:
        if (e->param) { /* (numbered in the text's order) */
            snprintf(b, sizeof b, e->param % 2 ? "?" : "?%d", e->param);
            ut(t, b);
        } else {
            ut_value(t, e->lit);
        }
        return;
    case U_PATH:
        t->bad |= um_paths[e->path][0] == '"';
        ut(t, um_paths[e->path]);
        return;
    case U_LENGTH: ut(t, "length("); break;
    case U_COALESCE: ut(t, "Coalesce( "); break;
    default: ut(t, "("); break;
    }
    ut_expr(t, e->a);
    if (e->b) {
        ut(t, e->kind == U_COALESCE ? "," : op[e->op]);
        ut_expr(t, e->b);
    }
    ut(t, ")");
}

static const char *const ut_ops[6] = { " = ", " != ", "<", "<=", ">", " >= " };

static void ut_cond(utext *t, const ucond *c)
{
    int i;
    ut(t, c->neg ? "((exists(@) and not (" : "(");
    for (i = 0; i < c->nc; i++) {
        if (i)
            ut(t, c->any ? " or " : " and ");
        ut(t, c->v[i] ? (c->neg ? "@.v" : "v") : "@");
        ut(t, ut_ops[c->op[i]]);
        ut_value(t, c->lit[i]);
    }
    ut(t, c->neg ? ")))" : ")");
}

/* u as a text, written one way or another by `how`. */
static void um_text(const update *u, unsigned how, utext *t)
{
    static const char *const word[2][5] = { { "set", "unset", "push", "add", "pull" },
                                            { "SET", "Unset", "pusH", "ADD", "Pull" } };
    char b[64];
    int i;
    t->n = 0;
    t->s[0] = 0;
    t->bad = 0;
    for (i = 0; i < u->n; i++) {
        const uact *a = &u->a[i];
        if (i)
            ut(t, how & 1 ? "," : " , ");
        if (!i || a->kind > HXQ__ACT_UNSET || a->kind != u->a[i - 1].kind || how & 2) {
            ut(t, word[how >> 2 & 1][a->kind]);
            ut(t, " ");
        }
        ut(t, um_paths[a->path]);
        if (a->kind == HXQ__ACT_SET)
            ut(t, how & 1 ? "=" : " = ");
        else if (a->e)
            ut(t, "\n");
        if (a->e)
            ut_expr(t, a->e);
        if (a->c.nc) {
            ut(t, " ");
            ut_cond(t, &a->c);
        }
    }
    if (u->where)
        ut(t, how & 4 ? " WHERE " : " where ");
    if (u->where == 1 || u->where == 3) {
        ut(t, u->where == 1 ? um_by[u->wpath] : "t[*]");
        ut(t, ut_ops[u->where == 1 ? u->wop : 0]);
        ut_value(t, u->wv);
    } else if (u->where == 2) {
        ut(t, "exists(");
        ut(t, um_by[u->wpath]);
        ut(t, ")");
    }
    if (u->offset >= 0 && how & 1) {
        snprintf(b, sizeof b, " offset %d", u->offset);
        ut(t, b);
    }
    if (u->order) {
        ut(t, " order by ");
        ut(t, um_by[u->order - 1]);
        ut(t, u->desc ? " desc" : "");
    }
    if (u->limit >= 0) {
        snprintf(b, sizeof b, " limit %d", u->limit);
        ut(t, b);
    }
    if (u->offset >= 0 && !(how & 1)) {
        snprintf(b, sizeof b, " offset %d", u->offset);
        ut(t, b);
    }
}

/* v op lit, as a filter has it (v NULL: missing). */
static int um_cmp(const uv *v, int op, const uv *lit)
{
    int c;
    if (!v || uv_class(v) != uv_class(lit))
        return op == HXQ_NE;
    c = uv_cmp(v, lit);
    switch (op) {
    case HXQ_EQ: return c == 0;
    case HXQ_NE: return c != 0;
    case HXQ_LT: return c < 0;
    case HXQ_LE: return c <= 0;
    case HXQ_GT: return c > 0;
    default:     return c >= 0;
    }
}

/* Does the element satisfy a pull's condition? */
static int um_cond_holds(const ucond *c, const uv *el)
{
    int i, r = 0;
    for (i = 0; i < c->nc; i++) {
        int one = um_cmp(c->v[i] ? um_get(el, "v") : el, c->op[i], c->lit[i]);
        r = i == 0 ? one : c->any ? r || one : r && one;
    }
    return c->neg ? !r : r;
}

/* Does doc satisfy the update's filter? */
static int um_holds(const update *u, const uv *doc)
{
    const uv *v;
    int i;
    if (u->where == 0)
        return 1;
    if (u->where == 3) {
        v = um_get(doc, "t");
        for (i = 0; v && v->t == 'a' && i < v->nk; i++)
            if (uv_class(v->k[i]) == uv_class(u->wv) && uv_cmp(v->k[i], u->wv) == 0)
                return 1;
        return 0;
    }
    v = um_get(doc, um_by[u->wpath]);
    if (u->where == 2)
        return v != NULL;
    return um_cmp(v, u->wop, u->wv);
}

/* v (the callee's) put at path in *doc, maps made on the way. */
static hxq_status um_put(uv *doc, const char *path, uv *v)
{
    useg s[8];
    int n = um_split(path, s), i;
    uv *at = doc;
    for (i = 0; i < n; i++) {
        uv **slot;
        if (at->t != (s[i].index >= 0 ? 'a' : 'm') || (s[i].index >= at->nk)) {
            uv_free(v);
            return HXQ_E_TYPE;
        }
        slot = um_step(at, &s[i]);
        if (i == n - 1) {
            strcpy(v->key, s[i].name);
            if (slot) {
                uv_free(*slot);
                *slot = v;
            } else {
                uv_add(at, v);
            }
            return HXQ_OK;
        }
        if (!slot) {
            if (s[i + 1].index >= 0) {
                uv_free(v);
                return HXQ_E_TYPE; /* an element of no array */
            }
            uv_field(at, s[i].name, uv_new('m'));
            slot = um_step(at, &s[i]);
        }
        at = *slot;
    }
    return HXQ_OK;
}

static void um_sweep(uv *v)
{
    int i, n = 0;
    for (i = 0; i < v->nk; i++) {
        if (!v->k[i]->t) {
            uv_free(v->k[i]);
            continue;
        }
        um_sweep(v->k[i]);
        v->k[n++] = v->k[i];
    }
    v->nk = n;
}

/* The actions on doc: the new document in *out, or why not. */
static hxq_status um_apply(const update *u, const uv *doc, size_t max_value, uv **out)
{
    uv *val[6], *d = uv_copy(doc);
    uint8_t *c;
    size_t cn;
    int i, k;
    hxq_status s = HXQ_OK;
    for (i = 0; i < u->n; i++)
        val[i] = u->a[i].e ? ux_eval(u->a[i].e, doc) : NULL;
    for (i = 0; i < u->n; i++) {
        const uact *a = &u->a[i];
        const char *path = um_paths[a->path];
        uv **slot = um_slot(&d, path), *arr = slot ? *slot : NULL;
        if (a->kind == HXQ__ACT_UNSET || (a->kind == HXQ__ACT_SET && !val[i])) {
            if (arr)
                arr->t = 0;
            continue;
        }
        if (a->c.nc) { /* a pull by condition */
            if (s == HXQ_OK && arr && arr->t != 'a')
                s = HXQ_E_TYPE;
            for (k = 0; s == HXQ_OK && arr && k < arr->nk; k++)
                if (um_cond_holds(&a->c, arr->k[k]))
                    arr->k[k]->t = 0;
            continue;
        }
        if (!val[i])
            continue;
        if (s != HXQ_OK) {
            uv_free(val[i]);
            continue;
        }
        if (a->kind == HXQ__ACT_SET) {
            s = um_put(d, path, val[i]);
            continue;
        }
        if (arr && arr->t != 'a') {
            s = HXQ_E_TYPE;
        } else if (a->kind == HXQ__ACT_PULL) {
            for (k = 0; arr && k < arr->nk; k++)
                if (uv_cmp(arr->k[k], val[i]) == 0)
                    arr->k[k]->t = 0;
        } else {
            int there = 0;
            for (k = 0; arr && a->kind == HXQ__ACT_ADD && k < arr->nk; k++)
                there |= uv_cmp(arr->k[k], val[i]) == 0;
            if (!arr) {
                uv *made = uv_new('a');
                uv_add(made, val[i]);
                s = um_put(d, path, made);
                continue;
            }
            if (!there) {
                uv_add(arr, val[i]);
                continue;
            }
        }
        uv_free(val[i]);
    }
    um_sweep(d);
    if (s == HXQ_OK) {
        c = uv_canon(d, &cn);
        if (!c || cn > max_value)
            s = HXQ_E_TOO_LARGE;
        free(c);
    }
    if (s != HXQ_OK) {
        uv_free(d);
        d = NULL;
    }
    *out = d;
    return s;
}

#endif /* HXQ_TEST_UPDATE_MODEL_H */
