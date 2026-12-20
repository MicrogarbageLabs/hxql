/*
 * hxq_query.c - queries over a collection (Phase 3): the filter tree,
 * built through hxq_q_* (the QL compiles to the same calls), its
 * evaluation against each document, and the cursors that run it, in scan
 * order or sorted (order by, with a bounded heap when there is a limit).
 *
 * The tree lives in arrays inside the query: nodes, the children of and /
 * or nodes, operands, and parsed paths. An and / or node can extend
 * another of its kind (`prev`): its kids are that node's and its own, so
 * a chain built one step at a time stays one level deep and costs one kid
 * a step. Literal operands are kept as CBOR, so a comparison is
 * hxq__cbor_cmp of two items; parameters are CBOR too once bound.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_doc_internal.h"

#ifdef HXQ_ENABLE_DOCS

#include <string.h>

enum { N_CMP = HXQ__Q_CMP, N_IN = HXQ__Q_IN, N_EXISTS = HXQ__Q_EXISTS,
       N_AND, N_OR, N_NOT };

typedef struct qnode
{
    uint8_t kind, op;
    uint16_t depth;
    uint32_t path; /* comparisons: which path */
    uint32_t a, n; /* and/or: kid[a..a+n); not: node a; cmp/in: val[a..a+n) */
    int32_t prev;  /* and/or: a node of the same kind whose kids are ours
                      too (-1: none), so extending a chain adds one kid */
} qnode;

typedef struct qval
{
    uint32_t param; /* 0: a literal at pool[off..off+len); else par[param - 1] */
    uint32_t len;
    size_t off;
} qval;

typedef struct qparam
{
    uint8_t *p; /* the bound value as CBOR (NULL: unbound) */
    size_t n, cap;
    uint32_t num; /* the parameter's number, as in hxq_v_param */
} qparam;

typedef struct qorder
{
    uint32_t path;
    int desc;
} qorder;

struct hxq_query
{
    hxq_docs *d;
    hxq_mem *mem;
    hxq_status err; /* the first failure of a builder */
    qnode *node;
    uint32_t nnode, cnode;
    uint32_t *kid;
    uint32_t nkid, ckid;
    qval *val;
    uint32_t nval, cval;
    hxq_path **path;
    uint32_t npath, cpath;
    qorder *ord;
    uint32_t nord, cord;
    qparam *par; /* one for each parameter used, in order of first use */
    uint32_t npar, cpar, max_param;
    hxq_buf pool;
    int32_t root; /* -1: every document */
    uint64_t limit, offset;
    int has_limit;
    uint32_t cursors;
};

/* A sorted result: the order fields ([u32 len][CBOR], len MISSING when
 * the field is absent), then the id. */
typedef struct sentry
{
    size_t size;
    uint32_t idlen, idoff;
} sentry;
#define ENTRY_DATA(e) ((uint8_t *)((e) + 1))
#define MISSING 0xFFFFFFFFu

struct hxq_cursor
{
    hxq_docs *d;
    hxq_query *q;
    hxq_iter *it;     /* scan order: the iteration; sorted: NULL */
    const char *name;
    uint32_t nlen;
    hxq_buf val;
    uint64_t skip, left; /* scan order: offset still to skip, limit left */
    const uint8_t *pk;   /* scan order: a document not read for lack of */
    uint32_t pkl, pvl;   /* memory, read again by the next call */
    int pending;
    sentry **e;          /* sorted: the results, from pos to end */
    size_t ne, ce, pos, end;
    uint8_t *key;        /* sorted: document keys are built here */
    size_t *kat;         /* sorted: each order field's offset and size */
};

/* ---- values ---------------------------------------------------------------------------- */

hxq_value hxq_v_null(void)
{
    hxq_value v;
    memset(&v, 0, sizeof v);
    v.type = HXQ_V_NULL;
    return v;
}

hxq_value hxq_v_bool(int b)
{
    hxq_value v = hxq_v_null();
    v.type = HXQ_V_BOOL;
    v.v.b = b != 0;
    return v;
}

hxq_value hxq_v_int(int64_t i)
{
    hxq_value v = hxq_v_null();
    v.type = HXQ_V_INT;
    v.v.i = i;
    return v;
}

hxq_value hxq_v_uint(uint64_t u)
{
    hxq_value v = hxq_v_null();
    v.type = HXQ_V_UINT;
    v.v.u = u;
    return v;
}

hxq_value hxq_v_float(double f)
{
    hxq_value v = hxq_v_null();
    v.type = HXQ_V_FLOAT;
    v.v.f = f;
    return v;
}

hxq_value hxq_v_textn(const char *s, size_t n)
{
    hxq_value v = hxq_v_null();
    v.type = HXQ_V_TEXT;
    v.v.s.p = s;
    v.v.s.n = n;
    return v;
}

hxq_value hxq_v_text(const char *s)
{
    return hxq_v_textn(s, s ? strlen(s) : 0);
}

hxq_value hxq_v_bytes(const void *p, size_t n)
{
    hxq_value v = hxq_v_null();
    v.type = HXQ_V_BYTES;
    v.v.s.p = p;
    v.v.s.n = n;
    return v;
}

hxq_value hxq_v_param(uint32_t i)
{
    hxq_value v = hxq_v_null();
    v.type = HXQ_V_PARAM;
    v.v.param = i;
    return v;
}

static void put_head(hxq_buf *b, uint8_t major, uint64_t arg)
{
    uint8_t h[9];
    int k = arg < 24 ? 0 : arg <= 0xFF ? 1 : arg <= 0xFFFF ? 2
          : arg <= 0xFFFFFFFFu ? 4 : 8, i;
    h[0] = (uint8_t)((major << 5) | (k == 0 ? arg : k == 1 ? 24 : k == 2 ? 25
                                                  : k == 4 ? 26 : 27));
    for (i = 0; i < k; i++)
        h[1 + i] = (uint8_t)(arg >> (8 * (k - 1 - i)));
    hxq__buf_put(b, h, 1 + (size_t)k);
}

/* v (not a parameter) as CBOR, appended to b. */
static hxq_status encode(hxq_buf *b, const hxq_value *v)
{
    size_t start = b->n;
    const uint8_t *p = (const uint8_t *)v->v.s.p;
    uint64_t u;
    uint8_t f[9];
    int i;
    switch (v->type) {
    case HXQ_V_NULL:
        hxq__buf_byte(b, 0xF6);
        break;
    case HXQ_V_BOOL:
        hxq__buf_byte(b, v->v.b ? 0xF5 : 0xF4);
        break;
    case HXQ_V_INT:
        if (v->v.i >= 0)
            put_head(b, 0, (uint64_t)v->v.i);
        else
            put_head(b, 1, (uint64_t)(-(v->v.i + 1)));
        break;
    case HXQ_V_UINT:
        put_head(b, 0, v->v.u);
        break;
    case HXQ_V_FLOAT:
        memcpy(&u, &v->v.f, sizeof u);
        f[0] = 0xFB;
        for (i = 0; i < 8; i++)
            f[1 + i] = (uint8_t)(u >> (8 * (7 - i)));
        hxq__buf_put(b, f, 9);
        break;
    case HXQ_V_TEXT:
    case HXQ_V_BYTES:
        if (!p && v->v.s.n)
            return HXQ_E_INVALID;
        if (v->type == HXQ_V_TEXT && hxq__utf8_bad(p, v->v.s.n) != v->v.s.n)
            return HXQ_E_INVALID;
        put_head(b, v->type == HXQ_V_TEXT ? 3 : 2, v->v.s.n);
        if (v->v.s.n)
            hxq__buf_put(b, p, v->v.s.n);
        break;
    default:
        return HXQ_E_INVALID;
    }
    if (b->nomem) {
        b->n = start;
        b->nomem = 0;
        return HXQ_E_NOMEM;
    }
    return HXQ_OK;
}

/* ---- building --------------------------------------------------------------------------- */

/* Room for `need` elements of `size` bytes; 0, or -1 (nothing changed). */
static int grow(hxq_mem *mem, void **p, uint32_t *cap, uint64_t need, size_t size)
{
    uint32_t c = *cap;
    void *np;
    if (need <= c)
        return 0;
    if (need > 0x7FFFFFFF) /* node numbers are int32 */
        return -1;
    while (c < need)
        c = c ? c * 2 : 8;
    if ((size_t)c > (size_t)-1 / size)
        return -1;
    np = hxq__realloc(mem, *p, (size_t)*cap * size, (size_t)c * size);
    if (!np)
        return -1;
    *p = np;
    *cap = c;
    return 0;
}

#define GROW(q, arr, cap, need) \
    grow((q)->mem, (void **)&(q)->arr, &(q)->cap, (need), sizeof *(q)->arr)

static hxq_qn fail(hxq_query *q, hxq_status s)
{
    if (q->err == HXQ_OK)
        q->err = s;
    return HXQ_QN_ERROR;
}

hxq_status hxq_query_new(hxq_docs *docs, hxq_query **out)
{
    hxq_query *q;
    if (!out)
        return HXQ_E_INVALID;
    *out = NULL;
    if (!docs)
        return HXQ_E_INVALID;
    q = (hxq_query *)hxq__alloc(docs->mem, sizeof *q);
    if (!q)
        return HXQ_E_NOMEM;
    memset(q, 0, sizeof *q);
    q->d = docs;
    q->mem = docs->mem;
    q->root = -1;
    hxq__buf_init(&q->pool, docs->mem);
    docs->queries++;
    *out = q;
    return HXQ_OK;
}

hxq_status hxq_query_free(hxq_query *q)
{
    uint32_t i;
    if (!q)
        return HXQ_OK;
    if (q->cursors)
        return HXQ_E_BUSY;
    for (i = 0; i < q->npath; i++)
        hxq__path_free(q->mem, q->path[i]);
    for (i = 0; i < q->npar; i++)
        hxq__free(q->mem, q->par[i].p, q->par[i].cap);
    hxq__free(q->mem, q->node, (size_t)q->cnode * sizeof *q->node);
    hxq__free(q->mem, q->kid, (size_t)q->ckid * sizeof *q->kid);
    hxq__free(q->mem, q->val, (size_t)q->cval * sizeof *q->val);
    hxq__free(q->mem, q->path, (size_t)q->cpath * sizeof *q->path);
    hxq__free(q->mem, q->ord, (size_t)q->cord * sizeof *q->ord);
    hxq__free(q->mem, q->par, (size_t)q->cpar * sizeof *q->par);
    hxq__buf_free(&q->pool);
    q->d->queries--;
    hxq__free(q->mem, q, sizeof *q);
    return HXQ_OK;
}

hxq_status hxq_query_status(const hxq_query *q)
{
    return q ? q->err : HXQ_E_INVALID;
}

/* Parse text[0..len) into q->path: *idx. A bad path: HXQ_E_INVALID, and
 * *err_at (if not NULL) the offending byte. */
static hxq_status add_path(hxq_query *q, const char *text, size_t len,
                           uint32_t *idx, size_t *err_at)
{
    hxq_path *p;
    hxq_status s;
    if (!text)
        return HXQ_E_INVALID;
    if (GROW(q, path, cpath, (uint64_t)q->npath + 1) != 0)
        return HXQ_E_NOMEM;
    s = hxq__path_parse(q->mem, text, len, &p, err_at);
    if (s != HXQ_OK)
        return s;
    q->path[q->npath] = p;
    *idx = q->npath++;
    return HXQ_OK;
}

/* The slot of parameter i, or q->npar if it has none. Parameters numbered
 * above all the others so far (? after ?, as the QL numbers them) are
 * new without a search. */
static uint32_t find_param(const hxq_query *q, uint32_t i)
{
    uint32_t k;
    if (i > q->max_param)
        return q->npar;
    for (k = 0; k < q->npar; k++)
        if (q->par[k].num == i)
            return k;
    return q->npar;
}

/* Append an operand to q->val. */
static hxq_status add_val(hxq_query *q, const hxq_value *v)
{
    qval *qv;
    if (GROW(q, val, cval, (uint64_t)q->nval + 1) != 0)
        return HXQ_E_NOMEM;
    qv = &q->val[q->nval];
    if (v->type == HXQ_V_PARAM) {
        uint32_t i = v->v.param, k = find_param(q, i);
        if (i == 0 || i > 0x7FFFFFFF)
            return HXQ_E_INVALID;
        if (k == q->npar) {
            if (GROW(q, par, cpar, (uint64_t)q->npar + 1) != 0)
                return HXQ_E_NOMEM;
            memset(&q->par[k], 0, sizeof *q->par);
            q->par[k].num = i;
            if (i > q->max_param)
                q->max_param = i;
            q->npar++;
        }
        qv->param = k + 1;
        qv->off = 0;
        qv->len = 0;
    } else {
        size_t start = q->pool.n;
        hxq_status s = encode(&q->pool, v);
        if (s != HXQ_OK)
            return s;
        qv->param = 0;
        qv->off = start;
        qv->len = (uint32_t)(q->pool.n - start);
    }
    q->nval++;
    return HXQ_OK;
}

static hxq_qn add_node(hxq_query *q, uint8_t kind, uint8_t op, uint32_t path,
                       uint32_t a, uint32_t n, uint32_t depth)
{
    qnode *nd;
    if (depth > HXQ_QUERY_MAX_DEPTH)
        return fail(q, HXQ_E_TOO_LARGE);
    if (GROW(q, node, cnode, (uint64_t)q->nnode + 1) != 0)
        return fail(q, HXQ_E_NOMEM);
    nd = &q->node[q->nnode];
    nd->kind = kind;
    nd->op = op;
    nd->depth = (uint16_t)depth;
    nd->path = path;
    nd->a = a;
    nd->n = n;
    nd->prev = -1;
    return (hxq_qn)q->nnode++;
}

static int node_ok(const hxq_query *q, hxq_qn k)
{
    return k >= 0 && (uint32_t)k < q->nnode;
}

hxq_qn hxq__q_leaf(hxq_query *q, int kind, hxq_op op, const char *path,
                  size_t plen, const hxq_value *v, uint32_t n, size_t *path_err)
{
    uint32_t pi, first, i;
    hxq_status s;
    if (q->err != HXQ_OK)
        return HXQ_QN_ERROR;
    if (n && !v)
        return fail(q, HXQ_E_INVALID);
    s = add_path(q, path, plen, &pi, path_err);
    if (s != HXQ_OK)
        return fail(q, s);
    first = q->nval;
    for (i = 0; i < n; i++) {
        s = add_val(q, &v[i]);
        if (s != HXQ_OK)
            return fail(q, s);
    }
    return add_node(q, (uint8_t)kind, (uint8_t)op, pi, first, n, 1);
}

/* A comparison-like leaf: path (a C string), then n operands. */
static hxq_qn leaf(hxq_query *q, uint8_t kind, uint8_t op, const char *path,
                   const hxq_value *v, uint32_t n)
{
    if (!path)
        return fail(q, HXQ_E_INVALID);
    return hxq__q_leaf(q, kind, (hxq_op)op, path, strlen(path), v, n, NULL);
}

hxq_qn hxq_q_cmp(hxq_query *q, const char *path, hxq_op op, hxq_value v)
{
    if (!q)
        return HXQ_QN_ERROR;
    if ((unsigned)op > (unsigned)HXQ_GE)
        return fail(q, HXQ_E_INVALID);
    return leaf(q, N_CMP, (uint8_t)op, path, &v, 1);
}

hxq_qn hxq_q_in(hxq_query *q, const char *path, const hxq_value *v, uint32_t n)
{
    if (!q)
        return HXQ_QN_ERROR;
    return leaf(q, N_IN, 0, path, v, n);
}

hxq_qn hxq_q_exists(hxq_query *q, const char *path)
{
    if (!q)
        return HXQ_QN_ERROR;
    return leaf(q, N_EXISTS, 0, path, NULL, 0);
}

/* An and / or of k[0..n). The deepest kid of the same kind is extended
 * (prev), the rest become kids. */
static hxq_qn combine(hxq_query *q, uint8_t kind, const hxq_qn *k, uint32_t n)
{
    uint32_t i, at, depth = 1, count = 0;
    int64_t pi = -1; /* which of k is extended */
    if (!q)
        return HXQ_QN_ERROR;
    if (q->err != HXQ_OK)
        return HXQ_QN_ERROR;
    if (n && !k)
        return fail(q, HXQ_E_INVALID);
    for (i = 0; i < n; i++) {
        if (!node_ok(q, k[i]))
            return fail(q, HXQ_E_INVALID);
        if (q->node[k[i]].kind == kind &&
            (pi < 0 || q->node[k[i]].depth > q->node[k[pi]].depth))
            pi = i;
    }
    if (n == 1)
        return k[0];
    if (pi >= 0)
        depth = q->node[k[pi]].depth;
    for (i = 0; i < n; i++) {
        if ((int64_t)i == pi)
            continue;
        count++;
        if (q->node[k[i]].depth + 1u > depth)
            depth = q->node[k[i]].depth + 1u;
    }
    if (depth > HXQ_QUERY_MAX_DEPTH)
        return fail(q, HXQ_E_TOO_LARGE);
    if (GROW(q, kid, ckid, (uint64_t)q->nkid + count) != 0 ||
        GROW(q, node, cnode, (uint64_t)q->nnode + 1) != 0)
        return fail(q, HXQ_E_NOMEM);
    at = q->nkid;
    for (i = 0; i < n; i++)
        if ((int64_t)i != pi)
            q->kid[q->nkid++] = (uint32_t)k[i];
    {
        hxq_qn made = add_node(q, kind, 0, 0, at, count, depth);
        if (made >= 0)
            q->node[made].prev = pi >= 0 ? k[pi] : -1;
        return made;
    }
}

hxq_qn hxq_q_all(hxq_query *q, const hxq_qn *k, uint32_t n)
{
    return combine(q, N_AND, k, n);
}

hxq_qn hxq_q_any(hxq_query *q, const hxq_qn *k, uint32_t n)
{
    return combine(q, N_OR, k, n);
}

hxq_qn hxq_q_and(hxq_query *q, hxq_qn a, hxq_qn b)
{
    hxq_qn k[2];
    k[0] = a;
    k[1] = b;
    return combine(q, N_AND, k, 2);
}

hxq_qn hxq_q_or(hxq_query *q, hxq_qn a, hxq_qn b)
{
    hxq_qn k[2];
    k[0] = a;
    k[1] = b;
    return combine(q, N_OR, k, 2);
}

hxq_qn hxq_q_not(hxq_query *q, hxq_qn a)
{
    if (!q)
        return HXQ_QN_ERROR;
    if (q->err != HXQ_OK)
        return HXQ_QN_ERROR;
    if (!node_ok(q, a))
        return fail(q, HXQ_E_INVALID);
    return add_node(q, N_NOT, 0, 0, (uint32_t)a, 1, q->node[a].depth + 1u);
}

hxq_status hxq_query_where(hxq_query *q, hxq_qn node)
{
    if (!q)
        return HXQ_E_INVALID;
    if (q->cursors)
        return HXQ_E_BUSY;
    if (q->err != HXQ_OK)
        return q->err;
    if (!node_ok(q, node))
        return HXQ_E_INVALID;
    q->root = node;
    return HXQ_OK;
}

hxq_status hxq__query_order_n(hxq_query *q, const char *path, size_t plen,
                              int desc, size_t *path_err)
{
    uint32_t pi;
    hxq_status s;
    if (!q)
        return HXQ_E_INVALID;
    if (q->cursors)
        return HXQ_E_BUSY;
    if (GROW(q, ord, cord, (uint64_t)q->nord + 1) != 0)
        return HXQ_E_NOMEM;
    s = add_path(q, path, plen, &pi, path_err);
    if (s != HXQ_OK)
        return s;
    q->ord[q->nord].path = pi;
    q->ord[q->nord].desc = desc != 0;
    q->nord++;
    return HXQ_OK;
}

hxq_status hxq_query_order(hxq_query *q, const char *path, int desc)
{
    if (!path)
        return HXQ_E_INVALID;
    return hxq__query_order_n(q, path, strlen(path), desc, NULL);
}

hxq_status hxq_query_limit(hxq_query *q, uint64_t limit)
{
    if (!q)
        return HXQ_E_INVALID;
    if (q->cursors)
        return HXQ_E_BUSY;
    q->limit = limit;
    q->has_limit = 1;
    return HXQ_OK;
}

hxq_status hxq_query_offset(hxq_query *q, uint64_t offset)
{
    if (!q)
        return HXQ_E_INVALID;
    if (q->cursors)
        return HXQ_E_BUSY;
    q->offset = offset;
    return HXQ_OK;
}

hxq_status hxq_query_bind(hxq_query *q, uint32_t i, hxq_value v)
{
    hxq_buf b;
    hxq_status s;
    qparam *p;
    uint32_t k;
    if (!q)
        return HXQ_E_INVALID;
    if (q->cursors)
        return HXQ_E_BUSY;
    k = find_param(q, i);
    if (i == 0 || k == q->npar || v.type == HXQ_V_PARAM)
        return HXQ_E_INVALID;
    hxq__buf_init(&b, q->mem);
    s = encode(&b, &v);
    if (s != HXQ_OK) {
        hxq__buf_free(&b);
        return s;
    }
    p = &q->par[k];
    hxq__free(q->mem, p->p, p->cap);
    p->p = b.p;
    p->n = b.n;
    p->cap = b.cap;
    return HXQ_OK;
}

/* ---- evaluating ------------------------------------------------------------------------- */

static void operand(const hxq_query *q, uint32_t vi, const uint8_t **p, size_t *n)
{
    const qval *v = &q->val[vi];
    if (v->param) {
        *p = q->par[v->param - 1].p;
        *n = q->par[v->param - 1].n;
    } else {
        *p = q->pool.p + v->off;
        *n = v->len;
    }
}

/* Does doc[0..n) satisfy node i? HXQ_E_INVALID if it is malformed. */
static hxq_status eval(const hxq_query *q, uint32_t i, const uint8_t *doc,
                       size_t n, int *out)
{
    const qnode *nd = &q->node[i];
    const uint8_t *f, *o;
    size_t at, size, on;
    hxq_status s;
    uint32_t k;
    int r, c;

    switch (nd->kind) {
    case N_AND:
    case N_OR: {
        int stop = nd->kind == N_OR; /* the result that settles it */
        for (;;) {
            for (k = 0; k < nd->n; k++) {
                s = eval(q, q->kid[nd->a + k], doc, n, &r);
                if (s != HXQ_OK)
                    return s;
                if (r == stop) {
                    *out = stop;
                    return HXQ_OK;
                }
            }
            if (nd->prev < 0)
                break;
            nd = &q->node[nd->prev];
        }
        *out = !stop;
        return HXQ_OK;
    }
    case N_NOT:
        s = eval(q, nd->a, doc, n, &r);
        *out = !r;
        return s;
    default:
        break;
    }
    s = hxq__cbor_find(doc, n, q->path[nd->path], &at, &size);
    if (s == HXQ_NOT_FOUND) {
        *out = nd->kind == N_CMP && nd->op == HXQ_NE;
        return HXQ_OK;
    }
    if (s != HXQ_OK)
        return s;
    f = doc + at;
    if (nd->kind == N_EXISTS) {
        *out = 1;
        return HXQ_OK;
    }
    if (nd->kind == N_IN) {
        *out = 0;
        for (k = 0; k < nd->n; k++) {
            operand(q, nd->a + k, &o, &on);
            if (hxq__cbor_class(f) == hxq__cbor_class(o) &&
                hxq__cbor_cmp(f, size, o, on) == 0) {
                *out = 1;
                break;
            }
        }
        return HXQ_OK;
    }
    operand(q, nd->a, &o, &on);
    if (hxq__cbor_class(f) != hxq__cbor_class(o)) {
        *out = nd->op == HXQ_NE;
        return HXQ_OK;
    }
    c = hxq__cbor_cmp(f, size, o, on);
    switch (nd->op) {
    case HXQ_EQ: *out = c == 0; break;
    case HXQ_NE: *out = c != 0; break;
    case HXQ_LT: *out = c < 0; break;
    case HXQ_LE: *out = c <= 0; break;
    case HXQ_GT: *out = c > 0; break;
    default:     *out = c >= 0; break;
    }
    return HXQ_OK;
}

static hxq_status matches(const hxq_query *q, const uint8_t *doc, size_t n, int *m)
{
    hxq_status s;
    if (!q || q->root < 0) {
        *m = 1;
        return HXQ_OK;
    }
    s = eval(q, (uint32_t)q->root, doc, n, m);
    return s == HXQ_E_INVALID ? HXQ_E_CORRUPT : s;
}

/* ---- sorting ---------------------------------------------------------------------------- */

static uint32_t rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static int entry_cmp(const hxq_query *q, const sentry *a, const sentry *b)
{
    const uint8_t *pa = ENTRY_DATA(a), *pb = ENTRY_DATA(b);
    uint32_t k, la, lb;
    int c;
    for (k = 0; k < q->nord; k++) {
        la = rd32(pa);
        lb = rd32(pb);
        pa += 4;
        pb += 4;
        if (la == MISSING || lb == MISSING) {
            c = (lb == MISSING) - (la == MISSING); /* missing first */
        } else {
            c = hxq__cbor_cmp(pa, la, pb, lb);
            pa += la;
            pb += lb;
        }
        if (q->ord[k].desc)
            c = -c;
        if (c)
            return c;
    }
    c = memcmp(ENTRY_DATA(a) + a->idoff, ENTRY_DATA(b) + b->idoff,
               a->idlen < b->idlen ? a->idlen : b->idlen);
    if (c)
        return c < 0 ? -1 : 1;
    return a->idlen < b->idlen ? -1 : a->idlen > b->idlen;
}

/* A max-heap of e[0..n), ordered by entry_cmp. */
static void sift_down(const hxq_query *q, sentry **e, size_t i, size_t n)
{
    for (;;) {
        size_t big = i, l = 2 * i + 1, r = l + 1;
        sentry *t;
        if (l < n && entry_cmp(q, e[l], e[big]) > 0)
            big = l;
        if (r < n && entry_cmp(q, e[r], e[big]) > 0)
            big = r;
        if (big == i)
            return;
        t = e[i];
        e[i] = e[big];
        e[big] = t;
        i = big;
    }
}

static void sift_up(const hxq_query *q, sentry **e, size_t i)
{
    while (i > 0) {
        size_t up = (i - 1) / 2;
        sentry *t;
        if (entry_cmp(q, e[i], e[up]) <= 0)
            return;
        t = e[i];
        e[i] = e[up];
        e[up] = t;
        i = up;
    }
}

static void free_entry(hxq_mem *mem, sentry *e)
{
    hxq__free(mem, e, e->size);
}

/* The entry for document id[0..idlen), doc[0..n). */
static hxq_status make_entry(hxq_cursor *c, const uint8_t *id, uint32_t idlen,
                             const uint8_t *doc, size_t n, sentry **out)
{
    const hxq_query *q = c->q;
    size_t total = sizeof(sentry) + idlen, at;
    uint8_t *p;
    sentry *e;
    uint32_t k;
    for (k = 0; k < q->nord; k++) {
        hxq_status s = hxq__cbor_find(doc, n, q->path[q->ord[k].path],
                                      &c->kat[2 * k], &c->kat[2 * k + 1]);
        if (s == HXQ_NOT_FOUND) {
            c->kat[2 * k + 1] = (size_t)-1;
            total += 4;
        } else if (s != HXQ_OK) {
            return HXQ_E_CORRUPT;
        } else {
            total += 4 + c->kat[2 * k + 1];
        }
    }
    e = (sentry *)hxq__alloc(c->d->mem, total);
    if (!e)
        return HXQ_E_NOMEM;
    e->size = total;
    e->idlen = idlen;
    p = ENTRY_DATA(e);
    at = 0;
    for (k = 0; k < q->nord; k++) {
        size_t sz = c->kat[2 * k + 1];
        uint32_t l = sz == (size_t)-1 ? MISSING : (uint32_t)sz;
        memcpy(p + at, &l, 4);
        at += 4;
        if (l != MISSING) {
            memcpy(p + at, doc + c->kat[2 * k], sz);
            at += sz;
        }
    }
    e->idoff = (uint32_t)at;
    memcpy(p + at, id, idlen);
    *out = e;
    return HXQ_OK;
}

/* Run the whole query now: the matches, sorted, in c->e[pos..end). */
static hxq_status collect(hxq_cursor *c)
{
    const hxq_query *q = c->q;
    uint64_t keep = 0;
    int bounded = 0;
    const void *kp;
    uint32_t kl, vl;
    hxq_status s;
    size_t i;

    if (q->has_limit && q->offset <= UINT64_MAX - q->limit) {
        bounded = 1;
        keep = q->offset + q->limit;
    }
    if (bounded && keep == 0)
        return HXQ_OK;
    while ((s = hxq_iter_next(c->it, &kp, &kl, &vl)) == HXQ_OK) {
        const uint8_t *k = (const uint8_t *)kp;
        sentry *e;
        int m;
        if (!hxq__docs_in_coll(k, kl, c->name, c->nlen))
            continue;
        c->val.n = 0;
        if (hxq__buf_reserve(&c->val, vl ? vl : 1) != 0) {
            c->val.nomem = 0;
            return HXQ_E_NOMEM;
        }
        s = hxq_iter_value(c->it, c->val.p, vl, &vl);
        if (s == HXQ_OK)
            s = matches(q, c->val.p, vl, &m);
        if (s != HXQ_OK)
            return s;
        if (!m)
            continue;
        s = make_entry(c, k + 3 + c->nlen, kl - 3 - c->nlen, c->val.p, vl, &e);
        if (s != HXQ_OK)
            return s;
        if (!bounded || c->ne < keep) {
            if (c->ne == c->ce) {
                size_t cap = c->ce ? c->ce * 2 : 64;
                sentry **ne;
                if (cap > (size_t)-1 / sizeof *ne)
                    ne = NULL;
                else
                    ne = (sentry **)hxq__realloc(c->d->mem, c->e, c->ce * sizeof *ne,
                                                 cap * sizeof *ne);
                if (!ne) {
                    free_entry(c->d->mem, e);
                    return HXQ_E_NOMEM;
                }
                c->e = ne;
                c->ce = cap;
            }
            c->e[c->ne++] = e;
            if (bounded)
                sift_up(q, c->e, c->ne - 1);
        } else if (entry_cmp(q, e, c->e[0]) < 0) {
            free_entry(c->d->mem, c->e[0]); /* the largest of those kept goes */
            c->e[0] = e;
            sift_down(q, c->e, 0, c->ne);
        } else {
            free_entry(c->d->mem, e);
        }
    }
    if (s != HXQ_NOT_FOUND)
        return s;
    if (!bounded)
        for (i = c->ne / 2; i-- > 0;)
            sift_down(q, c->e, i, c->ne);
    for (i = c->ne; i > 1;) { /* heapsort: ascending */
        sentry *t = c->e[0];
        i--;
        c->e[0] = c->e[i];
        c->e[i] = t;
        sift_down(q, c->e, 0, i);
    }
    c->pos = q->offset < c->ne ? (size_t)q->offset : c->ne;
    c->end = c->ne;
    if (q->has_limit && q->limit < c->end - c->pos)
        c->end = c->pos + (size_t)q->limit;
    return HXQ_OK;
}

/* ---- cursors ---------------------------------------------------------------------------- */

static void cursor_free(hxq_cursor *c)
{
    hxq_mem *mem = c->d->mem;
    size_t i;
    if (c->it)
        hxq_iter_close(c->it);
    for (i = 0; i < c->ne; i++)
        free_entry(mem, c->e[i]);
    hxq__free(mem, c->e, c->ce * sizeof *c->e);
    if (c->key)
        hxq__free(mem, c->key, c->d->max_key);
    if (c->kat)
        hxq__free(mem, c->kat, 2 * (size_t)c->q->nord * sizeof *c->kat);
    hxq__buf_free(&c->val);
    hxq__free(mem, c, sizeof *c);
}

hxq_status hxq_query_open(hxq_docs *docs, const char *coll, hxq_query *q,
                          hxq_cursor **out)
{
    const hxq__collection *col;
    hxq_cursor *c;
    hxq_status s;
    uint32_t i;
    if (!out)
        return HXQ_E_INVALID;
    *out = NULL;
    if (!docs || (q && q->d != docs))
        return HXQ_E_INVALID;
    if (q) {
        if (q->err != HXQ_OK)
            return q->err;
        for (i = 0; i < q->npar; i++)
            if (!q->par[i].p)
                return HXQ_E_INVALID;
    }
    s = hxq__docs_coll(docs, coll, &col);
    if (s != HXQ_OK)
        return s;
    c = (hxq_cursor *)hxq__alloc(docs->mem, sizeof *c);
    if (!c)
        return HXQ_E_NOMEM;
    memset(c, 0, sizeof *c);
    c->d = docs;
    c->q = q;
    c->name = col->name; /* the list cannot change while a cursor is open */
    c->nlen = col->len;
    c->skip = q ? q->offset : 0;
    c->left = q && q->has_limit ? q->limit : UINT64_MAX;
    hxq__buf_init(&c->val, docs->mem);
    s = hxq_iter_open(docs->db, &c->it);
    if (s == HXQ_OK && q && q->nord) {
        c->key = (uint8_t *)hxq__alloc(docs->mem, docs->max_key);
        c->kat = (size_t *)hxq__alloc(docs->mem, 2 * (size_t)q->nord * sizeof *c->kat);
        s = c->key && c->kat ? collect(c) : HXQ_E_NOMEM;
        if (s == HXQ_OK) {
            hxq_iter_close(c->it);
            c->it = NULL;
        }
    }
    if (s != HXQ_OK) {
        cursor_free(c);
        return s;
    }
    docs->cursors++;
    if (q)
        q->cursors++;
    *out = c;
    return HXQ_OK;
}

hxq_status hxq_doc_scan(hxq_docs *docs, const char *coll, hxq_cursor **out)
{
    return hxq_query_open(docs, coll, NULL, out);
}

/* The next result in scan order. A failure to make room for a document
 * leaves the iteration on it, so the next call tries it again. */
static hxq_status next_scanned(hxq_cursor *c, const void **id, uint32_t *idlen,
                               const void **doc, size_t *len)
{
    const void *kp;
    uint32_t kl, vl;
    hxq_status s;
    if (c->left == 0)
        return HXQ_NOT_FOUND;
    for (;;) {
        const uint8_t *k;
        int m;
        if (c->pending) {
            kp = c->pk;
            kl = c->pkl;
            vl = c->pvl;
            c->pending = 0;
        } else {
            s = hxq_iter_next(c->it, &kp, &kl, &vl);
            if (s != HXQ_OK)
                return s;
        }
        k = (const uint8_t *)kp;
        if (!hxq__docs_in_coll(k, kl, c->name, c->nlen))
            continue;
        c->val.n = 0;
        if (hxq__buf_reserve(&c->val, vl ? vl : 1) != 0) {
            c->val.nomem = 0;
            c->pk = k;
            c->pkl = kl;
            c->pvl = vl;
            c->pending = 1;
            return HXQ_E_NOMEM;
        }
        s = hxq_iter_value(c->it, c->val.p, vl, &vl);
        if (s == HXQ_OK)
            s = matches(c->q, c->val.p, vl, &m);
        if (s != HXQ_OK)
            return s;
        c->val.n = vl;
        if (!m)
            continue;
        if (c->skip) {
            c->skip--;
            continue;
        }
        if (c->left != UINT64_MAX)
            c->left--;
        if (id)
            *id = k + 3 + c->nlen;
        if (idlen)
            *idlen = kl - 3 - c->nlen;
        if (doc)
            *doc = c->val.p;
        if (len)
            *len = vl;
        return HXQ_OK;
    }
}

/* The next sorted result: its document read again by key. */
static hxq_status next_sorted(hxq_cursor *c, const void **id, uint32_t *idlen,
                              const void **doc, size_t *len)
{
    const sentry *e;
    uint32_t klen, vlen = 0;
    hxq_status s;
    if (c->pos >= c->end)
        return HXQ_NOT_FOUND;
    e = c->e[c->pos];
    klen = 3 + c->nlen + e->idlen;
    c->key[0] = 0;
    c->key[1] = 'd';
    memcpy(c->key + 2, c->name, c->nlen);
    c->key[2 + c->nlen] = 0;
    memcpy(c->key + 3 + c->nlen, ENTRY_DATA(e) + e->idoff, e->idlen);
    c->val.n = 0;
    s = hxq_get(c->d->db, c->key, klen, c->val.p, (uint32_t)c->val.cap, &vlen);
    if (s == HXQ_E_TOO_LARGE) {
        if (hxq__buf_reserve(&c->val, vlen) != 0) {
            c->val.nomem = 0;
            return HXQ_E_NOMEM;
        }
        s = hxq_get(c->d->db, c->key, klen, c->val.p, vlen, &vlen);
    }
    if (s == HXQ_NOT_FOUND)
        s = HXQ_E_CORRUPT; /* it was there, and nothing can delete it */
    if (s != HXQ_OK)
        return s;
    c->val.n = vlen;
    c->pos++;
    if (id)
        *id = ENTRY_DATA(e) + e->idoff;
    if (idlen)
        *idlen = e->idlen;
    if (doc)
        *doc = c->val.p;
    if (len)
        *len = vlen;
    return HXQ_OK;
}

hxq_status hxq_cursor_next(hxq_cursor *cur, const void **id, uint32_t *idlen,
                           const void **doc, size_t *len)
{
    if (!cur)
        return HXQ_E_INVALID;
    return cur->it ? next_scanned(cur, id, idlen, doc, len)
                   : next_sorted(cur, id, idlen, doc, len);
}

void hxq_cursor_close(hxq_cursor *cur)
{
    if (!cur)
        return;
    cur->d->cursors--;
    if (cur->q)
        cur->q->cursors--;
    cursor_free(cur);
}

#else
typedef int hxq__query_not_built; /* ISO C wants something in a file */
#endif /* HXQ_ENABLE_DOCS */
