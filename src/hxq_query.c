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

typedef struct irange
{
    uint8_t lo[HXQ_IKEY], hi[HXQ_IKEY]; /* inclusive */
} irange;

/* Where an index source is: enough to go back to the start of a group. */
typedef struct ipos
{
    uint32_t ri;      /* the range (counted in walking order) */
    int in_range;     /* p is a position within it */
    int exhausted;    /* stepped back past the first entry */
    hxq__ixpos p;
} ipos;

struct hxq_cursor
{
    hxq_docs *d;
    hxq_dsnap *ds;       /* a document snapshot's cursor: its view */
    hxq_query *q;
    int src, mode;       /* SRC_*, M_* (see "plans") */
    hxq_iter *it;        /* SRC_SCAN: the iteration (closed once sorted) */
    hxq__dix *ix;        /* SRC_INDEX: the index, its ranges, where it is */
    const char *ixtext;
    int ixused;          /* a snapshot's cursor took its candidates from an index */
    struct irange *r;
    uint32_t nr, cr;
    int rev;             /* walking the ranges backwards (order by desc) */
    struct ipos at;
    uint8_t peek[HXQ_IKEY]; /* the key ix_peek last saw */
    const char *name;
    uint32_t nlen;
    hxq_buf val;         /* the candidate or result document */
    uint64_t skip, left; /* offset still to skip, limit left (UINT64_MAX: none) */
    const uint8_t *pk;   /* SRC_SCAN: a document not read for lack of */
    uint32_t pkl, pvl;   /* memory, read again by the next call */
    int pending;
    sentry **e;          /* SORTED, GROUPED: the results, from pos to end */
    size_t ne, ce, pos, end;
    int done;            /* no more results to collect */
    uint8_t *key;        /* document keys are built or read here */
    size_t *kat;         /* each order field's offset and size */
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

/* ---- plans ------------------------------------------------------------------------------ */

/*
 * A cursor takes candidate documents from a source: the whole store, or
 * ranges of keys in one index of the collection (every document whose
 * value is in a range is in it, and perhaps others: the filter decides).
 * Then, by mode:
 *   STREAM   no order: each candidate that matches, as it comes;
 *   SORTED   ordered: every match collected (offset + limit of them when
 *            limited) and sorted when the cursor opens;
 *   GROUPED  ordered by the index's path: candidates come in key order, a
 *            group of equal keys at a time, each group sorted by the full
 *            order, so only one group is held (bounded by offset + limit).
 */
enum { SRC_SCAN, SRC_INDEX };
enum { M_STREAM, M_SORTED, M_GROUPED };


static int key_cmp(const uint8_t *a, const uint8_t *b)
{
    return memcmp(a, b, HXQ_IKEY);
}

/* Sort keys and drop repeats (in lists are short; insertion sort). */
static uint32_t sort_keys(irange *r, uint32_t n)
{
    uint32_t i, j, out = 0;
    for (i = 1; i < n; i++) {
        irange t = r[i];
        for (j = i; j > 0 && key_cmp(r[j - 1].lo, t.lo) > 0; j--)
            r[j] = r[j - 1];
        r[j] = t;
    }
    for (i = 0; i < n; i++)
        if (out == 0 || key_cmp(r[out - 1].lo, r[i].lo) != 0)
            r[out++] = r[i];
    return out;
}

/* ---- cursors ---------------------------------------------------------------------------- */

static void free_group(hxq_cursor *c)
{
    size_t i;
    for (i = 0; i < c->ne; i++)
        free_entry(c->d->mem, c->e[i]);
    c->ne = c->pos = c->end = 0;
}

static void cursor_free(hxq_cursor *c)
{
    hxq_mem *mem = c->d->mem;
    if (c->it)
        hxq_iter_close(c->it);
    free_group(c);
    hxq__free(mem, c->e, c->ce * sizeof *c->e);
    if (c->key)
        hxq__free(mem, c->key, c->d->max_key);
    if (c->kat)
        hxq__free(mem, c->kat, 2 * (size_t)c->q->nord * sizeof *c->kat);
    if (c->r)
        hxq__free(mem, c->r, (size_t)c->cr * sizeof *c->r);
    hxq__buf_free(&c->val);
    hxq__free(mem, c, sizeof *c);
}

/* Index source: the key of the entry the source is on (and *off), moving
 * on to the next range as each ends; NULL when all are done. */
static const uint8_t *ix_peek(hxq_cursor *c, uint64_t *off)
{
    while (c->at.ri < c->nr) {
        const irange *r = &c->r[c->rev ? c->nr - 1 - c->at.ri : c->at.ri];
        const uint8_t *k;
        if (!c->at.in_range) {
            c->at.exhausted = 0;
            if (!c->rev) {
                c->at.p = hxq__dix_lower(c->ix, r->lo);
            } else {
                c->at.p = hxq__dix_upper(c->ix, r->hi);
                if (!hxq__dix_prev(c->ix, &c->at.p))
                    c->at.exhausted = 1;
            }
            c->at.in_range = 1;
        }
        k = !c->at.exhausted && hxq__dix_at(c->ix, c->at.p, c->peek, off) ? c->peek : NULL;
        if (k && (c->rev ? key_cmp(k, r->lo) >= 0 : key_cmp(k, r->hi) <= 0))
            return k;
        c->at.ri++;
        c->at.in_range = 0;
    }
    return NULL;
}

/* The next candidate: its id and document (c->val). HXQ_NOT_FOUND at the
 * end. If there is no memory to read it, the source stays on it. An index
 * entry of an expired document is passed over as *id NULL: no candidate. */
static hxq_status candidate(hxq_cursor *c, const uint8_t **id, uint32_t *idlen)
{
    const void *kp;
    uint32_t kl, vl;
    hxq_status s;
    while (c->src == SRC_INDEX) {
        uint64_t off;
        if (!ix_peek(c, &off)) {
            if (!c->ds)
                return HXQ_NOT_FOUND;
            /* a snapshot's: the index gave the documents unchanged since;
             * now those changed since, as the snapshot had them */
            s = hxq__dsnap_changed_iter(c->ds, c->name, c->nlen, &c->it);
            if (s != HXQ_OK)
                return s;
            c->src = SRC_SCAN;
            break;
        }
        c->val.n = 0;
        s = hxq__db_read_live_at(c->d->db, off, c->key, &kl, c->val.p, (uint32_t)c->val.cap,
                                 &vl);
        if (s == HXQ_E_TOO_LARGE) {
            if (hxq__buf_reserve(&c->val, vl) != 0) {
                c->val.nomem = 0;
                return HXQ_E_NOMEM;
            }
            s = hxq__db_read_live_at(c->d->db, off, c->key, &kl, c->val.p, vl, &vl);
        }
        if (s != HXQ_OK && s != HXQ_NOT_FOUND)
            return s;
        if (s == HXQ_OK && !hxq__docs_in_coll(c->key, kl, c->name, c->nlen))
            return HXQ_E_CORRUPT; /* the index and the store disagree */
        c->val.n = vl;
        if (c->rev) {
            if (!hxq__dix_prev(c->ix, &c->at.p))
                c->at.exhausted = 1;
        } else {
            hxq__dix_next(c->ix, &c->at.p);
        }
        if (s == HXQ_NOT_FOUND) { /* expired (an index holds it until a purge) */
            *id = NULL; /* (one entry a call: a group must not run on) */
            return HXQ_OK;
        }
        if (c->ds && hxq__snap_changed(c->ds->kv, c->key, kl))
            continue; /* not the snapshot's: its own comes from the changed */
        *id = c->key + 3 + c->nlen;
        *idlen = kl - 3 - c->nlen;
        return HXQ_OK;
    }
    for (;;) {
        const uint8_t *k;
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
        if (s != HXQ_OK)
            return s;
        c->val.n = vl;
        *id = k + 3 + c->nlen;
        *idlen = kl - 3 - c->nlen;
        return HXQ_OK;
    }
}

/* Keep entry e among the results: all of them, or (bounded) the `keep`
 * smallest, as a max-heap. */
static hxq_status keep_entry(hxq_cursor *c, sentry *e, int bounded, uint64_t keep)
{
    const hxq_query *q = c->q;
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
    return HXQ_OK;
}

/* Sort the kept entries, ascending (a heap already when bounded). */
static void sort_kept(hxq_cursor *c, int bounded)
{
    size_t i;
    if (!bounded)
        for (i = c->ne / 2; i-- > 0;)
            sift_down(c->q, c->e, i, c->ne);
    for (i = c->ne; i > 1;) {
        sentry *t = c->e[0];
        i--;
        c->e[0] = c->e[i];
        c->e[i] = t;
        sift_down(c->q, c->e, 0, i);
    }
}

/* How many results to keep to serve offset + limit: *bounded, *keep. */
static void keep_count(uint64_t skip, uint64_t left, int *bounded, uint64_t *keep)
{
    *bounded = left != UINT64_MAX && skip <= UINT64_MAX - left;
    *keep = *bounded ? skip + left : 0;
}

/* Take the candidate just read into the kept entries if it matches. */
static hxq_status consider(hxq_cursor *c, const uint8_t *id, uint32_t idlen,
                           int bounded, uint64_t keep)
{
    sentry *e;
    int m;
    hxq_status s = matches(c->q, c->val.p, c->val.n, &m);
    if (s != HXQ_OK || !m)
        return s;
    s = make_entry(c, id, idlen, c->val.p, c->val.n, &e);
    if (s == HXQ_OK)
        s = keep_entry(c, e, bounded, keep);
    return s;
}

/* SORTED: run the whole query now; the results in c->e[pos..end). */
static hxq_status collect(hxq_cursor *c)
{
    const hxq_query *q = c->q;
    uint64_t keep;
    int bounded;
    const uint8_t *id;
    uint32_t idlen;
    hxq_status s;

    c->done = 1; /* whatever happens, this is all of it */
    keep_count(q->offset, q->has_limit ? q->limit : UINT64_MAX, &bounded, &keep);
    if (bounded && keep == 0)
        return HXQ_OK;
    while ((s = candidate(c, &id, &idlen)) == HXQ_OK) {
        if (!id)
            continue;
        s = consider(c, id, idlen, bounded, keep);
        if (s != HXQ_OK)
            return s;
    }
    if (s != HXQ_NOT_FOUND)
        return s;
    sort_kept(c, bounded);
    c->pos = q->offset < c->ne ? (size_t)q->offset : c->ne;
    c->end = c->ne;
    if (q->has_limit && q->limit < c->end - c->pos)
        c->end = c->pos + (size_t)q->limit;
    return HXQ_OK;
}

/* GROUPED: the next group of equal keys, sorted, in c->e[pos..end), past
 * what is left to skip. A failure goes back to the group's start. */
static hxq_status next_group(hxq_cursor *c)
{
    uint8_t g[HXQ_IKEY];
    const uint8_t *k, *id;
    uint32_t idlen;
    uint64_t keep, n;
    int bounded;
    ipos start = c->at;
    hxq_status s = HXQ_OK;

    free_group(c);
    k = ix_peek(c, NULL);
    if (!k) {
        c->done = 1;
        return HXQ_OK;
    }
    memcpy(g, k, HXQ_IKEY);
    start = c->at;
    keep_count(c->skip, c->left, &bounded, &keep); /* left > 0: keep > 0 */
    while ((k = ix_peek(c, NULL)) != NULL && key_cmp(k, g) == 0) {
        s = candidate(c, &id, &idlen);
        if (s == HXQ_OK && id)
            s = consider(c, id, idlen, bounded, keep);
        if (s != HXQ_OK) {
            free_group(c);
            c->at = start;
            return s;
        }
    }
    sort_kept(c, bounded);
    n = c->skip < c->ne ? c->skip : c->ne;
    c->skip -= n;
    c->pos = (size_t)n;
    c->end = c->ne;
    if (c->left != UINT64_MAX && c->left < c->end - c->pos)
        c->end = c->pos + (size_t)c->left;
    return HXQ_OK;
}

/* May the plan use col's i-th index? A snapshot's cursor takes only one
 * built already (col is then the collection as it is now). */
static int usable(const hxq_cursor *c, const hxq__collection *col, uint32_t i)
{
    return !c->ds || col->ix[i].ix != NULL;
}

/* Index-path conditions among the top-level ands: choose a plan. col: the
 * collection whose indexes may be used (none: NULL). */
static hxq_status plan(hxq_cursor *c, hxq__collection *col)
{
    const hxq_query *q = c->q;
    const qnode *pick = NULL;
    uint32_t i, k, ix = 0, rpath = 0;
    int have_range = 0, by_order = 0;
    const qnode *root;

    c->src = SRC_SCAN;
    c->mode = q && q->nord ? M_SORTED : M_STREAM;
    if (!q || !col || col->nix == 0)
        return HXQ_OK;

    /* 1: = or in on an indexed path; 2: order by an indexed path;
     * 3: a range on an indexed path */
    root = q->root >= 0 ? &q->node[q->root] : NULL;
    for (k = 0; k < 2 && root; k++) {
        const qnode *nd = root;
        int single = root->kind != N_AND;
        for (;;) {
            uint32_t j, cnt = single ? 1 : nd->n;
            for (j = 0; j < cnt; j++) {
                const qnode *leaf = single ? nd : &q->node[q->kid[nd->a + j]];
                int eqin = leaf->kind == N_IN || (leaf->kind == N_CMP && leaf->op == HXQ_EQ);
                int range = leaf->kind == N_CMP && leaf->op != HXQ_EQ && leaf->op != HXQ_NE;
                if (!(k == 0 ? eqin : range))
                    continue;
                for (i = 0; i < col->nix; i++)
                    if (usable(c, col, i) && hxq__path_eq(q->path[leaf->path], col->ix[i].path))
                        break;
                if (i < col->nix && !pick) {
                    pick = leaf;
                    ix = i;
                }
            }
            if (single || nd->prev < 0)
                break;
            nd = &q->node[nd->prev];
        }
        if (pick)
            break;
        if (k == 0 && q->nord) { /* before ranges: an order the index gives */
            for (i = 0; i < col->nix; i++)
                if (usable(c, col, i) && hxq__path_eq(q->path[q->ord[0].path], col->ix[i].path))
                    break;
            if (i < col->nix) {
                ix = i;
                by_order = 1;
                break;
            }
        }
    }
    if (!pick && !by_order && q->nord) {
        for (i = 0; i < col->nix; i++)
            if (usable(c, col, i) && hxq__path_eq(q->path[q->ord[0].path], col->ix[i].path))
                break;
        if (i < col->nix) {
            ix = i;
            by_order = 1;
        }
    }
    if (!pick && !by_order)
        return HXQ_OK; /* nothing an index helps with */
    if (pick && pick->kind == N_CMP && pick->op != HXQ_EQ)
        have_range = 1;
    rpath = pick ? pick->path : q->ord[0].path;

    /* the ranges */
    if (pick && !have_range) {
        uint32_t nv = pick->kind == N_IN ? pick->n : 1;
        c->cr = nv ? nv : 1;
        c->r = (irange *)hxq__alloc(c->d->mem, (size_t)c->cr * sizeof *c->r);
        if (!c->r)
            return HXQ_E_NOMEM;
        for (i = 0; i < nv; i++) {
            const uint8_t *o;
            size_t on;
            operand(q, pick->a + i, &o, &on);
            hxq__ikey_item(o, c->r[i].lo);
            memcpy(c->r[i].hi, c->r[i].lo, HXQ_IKEY);
        }
        c->nr = sort_keys(c->r, nv);
    } else {
        int empty = 0, cls = -1;
        c->cr = 1;
        c->r = (irange *)hxq__alloc(c->d->mem, sizeof *c->r);
        if (!c->r)
            return HXQ_E_NOMEM;
        memset(c->r[0].lo, 0x00, HXQ_IKEY);
        memset(c->r[0].hi, 0xFF, HXQ_IKEY);
        /* every range on the path narrows it (they are all and-ed) */
        for (k = 0; root && k < 1; k++) {
            const qnode *nd = root;
            int single = root->kind != N_AND;
            for (;;) {
                uint32_t j, cnt = single ? 1 : nd->n;
                for (j = 0; j < cnt; j++) {
                    const qnode *leaf = single ? nd : &q->node[q->kid[nd->a + j]];
                    const uint8_t *o;
                    size_t on;
                    uint8_t key[HXQ_IKEY];
                    if (leaf->kind != N_CMP || leaf->op == HXQ_EQ || leaf->op == HXQ_NE ||
                        !hxq__path_eq(q->path[leaf->path], q->path[rpath]))
                        continue;
                    operand(q, leaf->a, &o, &on);
                    hxq__ikey_item(o, key);
                    if (cls < 0) {
                        cls = key[0];
                        memset(c->r[0].lo + 1, 0x00, HXQ_IKEY - 1);
                        memset(c->r[0].hi + 1, 0xFF, HXQ_IKEY - 1);
                        c->r[0].lo[0] = c->r[0].hi[0] = (uint8_t)cls;
                    } else if (cls != key[0]) {
                        empty = 1; /* one value cannot be of two classes */
                    }
                    if ((leaf->op == HXQ_GT || leaf->op == HXQ_GE) &&
                        key_cmp(key, c->r[0].lo) > 0)
                        memcpy(c->r[0].lo, key, HXQ_IKEY);
                    if ((leaf->op == HXQ_LT || leaf->op == HXQ_LE) &&
                        key_cmp(key, c->r[0].hi) < 0)
                        memcpy(c->r[0].hi, key, HXQ_IKEY);
                }
                if (single || nd->prev < 0)
                    break;
                nd = &q->node[nd->prev];
            }
        }
        c->nr = empty || key_cmp(c->r[0].lo, c->r[0].hi) > 0 ? 0 : 1;
    }

    if (!col->ix[ix].ix) {
        hxq_status s = hxq__docs_ix_build(c->d, col);
        if (s != HXQ_OK)
            return s;
    }
    c->src = SRC_INDEX;
    c->ix = col->ix[ix].ix;
    c->ixtext = col->ix[ix].text;
    if (c->ds) {
        /* a snapshot's cursor takes every candidate at its open: the index
         * is the database's now, which later writes may change or free */
        c->mode = M_SORTED;
        return HXQ_OK;
    }
    if (q->nord && hxq__path_eq(q->path[q->ord[0].path], col->ix[ix].path)) {
        c->mode = M_GROUPED;
        c->rev = q->ord[0].desc;
    }
    return HXQ_OK;
}

/* A cursor on the database (ds NULL) or on a document snapshot. */
static hxq_status query_open(hxq_docs *docs, hxq_dsnap *ds, const char *coll, hxq_query *q,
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
    s = ds ? hxq__dsnap_coll(ds, coll, &col) : hxq__docs_coll(docs, coll, &col);
    if (s != HXQ_OK)
        return s;
    c = (hxq_cursor *)hxq__alloc(docs->mem, sizeof *c);
    if (!c)
        return HXQ_E_NOMEM;
    memset(c, 0, sizeof *c);
    c->d = docs;
    c->ds = ds;
    c->q = q;
    c->name = col->name; /* the list cannot change while a cursor is open (a
                            snapshot's never does) */
    c->nlen = col->len;
    c->skip = q ? q->offset : 0;
    c->left = q && q->has_limit ? q->limit : UINT64_MAX;
    hxq__buf_init(&c->val, docs->mem);
    if (ds) { /* the indexes built now, of the collection now */
        const hxq__collection *now = NULL;
        s = hxq__docs_coll(docs, coll, &now);
        if (s == HXQ_NOT_FOUND)
            s = HXQ_OK, now = NULL;
        if (s == HXQ_OK)
            s = plan(c, (hxq__collection *)now);
        if (s == HXQ_OK && c->src == SRC_INDEX) {
            c->ixtext = NULL; /* (the collection now may go) */
            c->ixused = 1;
        }
    } else {
        s = plan(c, (hxq__collection *)col);
    }
    if (s == HXQ_OK && c->src == SRC_SCAN)
        s = ds ? hxq__dsnap_iter(ds, col->name, col->len, &c->it)
               : hxq__docs_iter(docs, col->name, col->len, 0, &c->it);
    if (s == HXQ_OK && (c->src == SRC_INDEX || c->mode != M_STREAM)) {
        c->key = (uint8_t *)hxq__alloc(docs->mem, docs->max_key);
        if (!c->key)
            s = HXQ_E_NOMEM;
    }
    if (s == HXQ_OK && q && q->nord) {
        c->kat = (size_t *)hxq__alloc(docs->mem, 2 * (size_t)q->nord * sizeof *c->kat);
        if (!c->kat)
            s = HXQ_E_NOMEM;
    }
    if (s == HXQ_OK && c->mode == M_SORTED) {
        s = collect(c);
        if (s == HXQ_OK && c->it) {
            hxq_iter_close(c->it);
            c->it = NULL;
        }
    }
    if (s != HXQ_OK) {
        cursor_free(c);
        return s;
    }
    if (ds)
        ds->cursors++; /* a snapshot's cursor leaves writes free */
    else
        docs->cursors++;
    if (q)
        q->cursors++;
    *out = c;
    return HXQ_OK;
}

hxq_status hxq_query_open(hxq_docs *docs, const char *coll, hxq_query *q,
                          hxq_cursor **out)
{
    return query_open(docs, NULL, coll, q, out);
}

hxq_status hxq_doc_scan(hxq_docs *docs, const char *coll, hxq_cursor **out)
{
    return hxq_query_open(docs, coll, NULL, out);
}

hxq_status hxq_dsnap_query_open(hxq_dsnap *s, const char *coll, hxq_query *q, hxq_cursor **out)
{
    if (out)
        *out = NULL;
    if (!s)
        return HXQ_E_INVALID;
    return query_open(s->d, s, coll, q, out);
}

hxq_status hxq_dsnap_scan(hxq_dsnap *s, const char *coll, hxq_cursor **out)
{
    return hxq_dsnap_query_open(s, coll, NULL, out);
}

/* The document c->key[0..klen) as the cursor sees it, into buf. */
static hxq_status cursor_get(hxq_cursor *c, uint32_t klen, void *buf, uint32_t cap,
                             uint32_t *vlen)
{
    return c->ds ? hxq_snap_get(c->ds->kv, c->key, klen, buf, cap, vlen)
                 : hxq_get(c->d->db, c->key, klen, buf, cap, vlen);
}

/* STREAM: the next candidate that matches, past the offset. */
static hxq_status next_streamed(hxq_cursor *c, const void **id, uint32_t *idlen,
                                const void **doc, size_t *len)
{
    const uint8_t *i;
    uint32_t il;
    hxq_status s;
    if (c->left == 0)
        return HXQ_NOT_FOUND;
    for (;;) {
        int m;
        s = candidate(c, &i, &il);
        if (s == HXQ_OK && !i)
            continue;
        if (s == HXQ_OK)
            s = matches(c->q, c->val.p, c->val.n, &m);
        if (s != HXQ_OK)
            return s;
        if (!m)
            continue;
        if (c->skip) {
            c->skip--;
            continue;
        }
        if (c->left != UINT64_MAX)
            c->left--;
        if (id)
            *id = i;
        if (idlen)
            *idlen = il;
        if (doc)
            *doc = c->val.p;
        if (len)
            *len = c->val.n;
        return HXQ_OK;
    }
}

/* SORTED and GROUPED: the next kept result, its document read again. */
static hxq_status next_sorted(hxq_cursor *c, const void **id, uint32_t *idlen,
                              const void **doc, size_t *len)
{
    const sentry *e;
    uint32_t klen, vlen = 0;
    hxq_status s;
    while (c->pos >= c->end) {
        if (c->done || c->mode != M_GROUPED || c->left == 0)
            return HXQ_NOT_FOUND;
        s = next_group(c);
        if (s != HXQ_OK)
            return s;
    }
    e = c->e[c->pos];
    klen = 3 + c->nlen + e->idlen;
    c->key[0] = 0;
    c->key[1] = 'd';
    memcpy(c->key + 2, c->name, c->nlen);
    c->key[2 + c->nlen] = 0;
    memcpy(c->key + 3 + c->nlen, ENTRY_DATA(e) + e->idoff, e->idlen);
    c->val.n = 0;
    s = cursor_get(c, klen, c->val.p, (uint32_t)c->val.cap, &vlen);
    if (s == HXQ_E_TOO_LARGE) {
        if (hxq__buf_reserve(&c->val, vlen) != 0) {
            c->val.nomem = 0;
            return HXQ_E_NOMEM;
        }
        s = cursor_get(c, klen, c->val.p, vlen, &vlen);
    }
    if (s == HXQ_NOT_FOUND)
        s = HXQ_E_CORRUPT; /* it was there, and nothing can delete it */
    if (s != HXQ_OK)
        return s;
    c->val.n = vlen;
    c->pos++;
    if (c->mode == M_GROUPED && c->left != UINT64_MAX)
        c->left--;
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
    return cur->mode == M_STREAM ? next_streamed(cur, id, idlen, doc, len)
                                 : next_sorted(cur, id, idlen, doc, len);
}

void hxq_cursor_close(hxq_cursor *cur)
{
    if (!cur)
        return;
    if (cur->ds)
        cur->ds->cursors--;
    else
        cur->d->cursors--;
    if (cur->q)
        cur->q->cursors--;
    cursor_free(cur);
}

const char *hxq__cursor_plan(const hxq_cursor *c, int *mode, uint32_t *ranges)
{
    if (mode)
        *mode = c->mode;
    if (ranges)
        *ranges = c->nr;
    if (c->ixused)
        return "(a snapshot's: an index)";
    return c->src == SRC_INDEX ? c->ixtext : NULL;
}

#else
typedef int hxq__query_not_built; /* ISO C wants something in a file */
#endif /* HXQ_ENABLE_DOCS */
