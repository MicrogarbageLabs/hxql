/*
 * hxq_query.c - queries over a collection (Phase 3): the filter tree,
 * built through hxq_q_* (the QL compiles to the same calls), its
 * evaluation against each document, and the cursors that run it, in scan
 * order or sorted (order by, with a bounded heap when there is a limit),
 * or aggregated (group by, select: milestone 49), each group's state kept
 * in a hash table and its row made when the cursor opens.
 *
 * The tree lives in arrays inside the query: nodes, the children of and /
 * or nodes, operands, and parsed paths. An and / or node can extend
 * another of its kind (`prev`): its kids are that node's and its own, so
 * a chain built one step at a time stays one level deep and costs one kid
 * a step. Literal operands are kept as CBOR, so a comparison is
 * hxq__cbor_cmp of two items; parameters are CBOR too once bound.
 *
 * Expressions (milestone 57) are nodes too, that give a value: a path, an
 * operand, arithmetic (src/hxq_expr.c), a function. A comparison of a
 * path with an expression of operands alone is a plain comparison whose
 * operand is computed when the query opens (`expr` of its qval), so the
 * planner sees it as any other; so is one of any other expression with
 * operands alone (N_CMPV, for an index of that expression); the rest are
 * N_CMPX and N_INX. Computed
 * values go into the query's scratch buffer (xs), emptied for each
 * document.
 *
 * Rows (milestone 58): a row is columns, each [u32 len][CBOR] (len
 * MISSING: absent): the groups, the aggregates (those of an item over the
 * rows hidden, unnamed), the computed items of an aggregate query, then
 * its order keys that are expressions. An expression over a row reads a
 * path as the row field it names (row_col) and an aggregate (N_XAGG) as
 * its column.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_doc_internal.h"

#ifdef HXQ_ENABLE_DOCS

#include <string.h>

enum { N_CMP = HXQ__Q_CMP, N_IN = HXQ__Q_IN, N_EXISTS = HXQ__Q_EXISTS,
       N_AND, N_OR, N_NOT, N_CMPX, N_CMPV, N_INX, N_ELEM,
       N_XPATH, N_XVAL, N_XARITH, N_XNEG, N_XFN, N_XAGG }; /* (expressions last) */

#define XF_PATHS 1 /* an expression that reads a path */
#define XF_STAR 2  /* a path with [*], alone */
#define XF_AGG 4   /* an expression with an aggregate (an item over the rows) */
#define XF_ELEM 8  /* a path with @ in it, outside an any: only an element has it
                      (conditions have this flag too) */
#define XF_LINE 16 /* a path with [*] inside an expression (or a condition on
                      one): only a line has one value there (milestone 64) */
#define NO_NODE 0xFFFFFFFFu /* XAGG: count(*) */

typedef struct qnode
{
    uint8_t kind, op, flags;
    uint16_t depth;
    uint32_t path; /* comparisons, XPATH: which path; ELEM: the array's */
    uint32_t a, n; /* and/or: kid[a..a+n); not: node a; cmp/in/inx: val[a..a+n);
                      CMPV: val a;
                      ELEM: node a, its paths from the element;
                      XVAL: val a; XARITH, XNEG, CMPX: node a; XFN: kid[a..a+n);
                      XAGG: its argument, node a (NO_NODE: count(*)), its kind op,
                      its aggregate path (NO_PATH until an item takes it) */
    uint32_t x;    /* XARITH, CMPX: node b (its right side); INX, CMPV: the
                      left side's node */
    int32_t prev;  /* and/or: a node of the same kind whose kids are ours
                      too (-1: none), so extending a chain adds one kid */
} qnode;

typedef struct qval
{
    uint32_t param; /* 0: a literal at pool[off..off+len); else par[param - 1] */
    uint32_t len;
    size_t off;
    int32_t expr;   /* >= 0: computed from that node at the open, at
                       fold[off..off+len) (len MISSING: missing) */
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
    int32_t expr; /* >= 0: by that expression's value (path unused) */
    int desc;
} qorder;

/* A group path and an aggregate: their names are at q->names[name..+nlen). */
typedef struct qgroup
{
    uint32_t path;
    int32_t expr; /* >= 0: grouped by that expression's value, named name */
    size_t name;
    uint32_t nlen;
} qgroup;

#define NO_PATH 0xFFFFFFFFu /* count(*) */

/* A plain select item (milestone 51): a projection's field, or a name for
 * a group path. Its name is at q->names[name..+nlen). */
typedef struct qfield
{
    uint32_t path;
    int32_t expr; /* >= 0: a computed item (path unused) */
    size_t name;
    uint32_t nlen;
} qfield;

typedef struct qagg
{
    uint8_t kind;   /* hxq_agg */
    uint8_t hidden; /* an item over the rows': no field of them, no name */
    uint32_t path;  /* NO_PATH: count(*), or expr */
    int32_t expr;   /* >= 0: of that expression's value */
    size_t name;
    uint32_t nlen;
} qagg;

/* An update's action (milestone 61): its value is computed for each
 * document (hxq__query_act_values), at off..off+len of the caller's
 * buffer (len MISSING: missing, or none: unset). */
typedef struct qact
{
    uint8_t kind;  /* HXQ__ACT_* */
    uint32_t path;
    int32_t expr;  /* -1: unset, or cond */
    int32_t cond;  /* >= 0: a pull of the elements that satisfy that node */
    uint32_t last; /* act[last] is the i-th action in removing order (paths
                      descending: a later element before an earlier one) */
    size_t off, len;
} qact;

/* A value an index entry's key says (hxq__ikey_value). */
typedef struct keyval
{
    uint8_t v[HXQ_IVAL_MAX];
    size_t n; /* 0: missing */
} keyval;

#define COV_NONE 0xFF /* not a part of the index */
#define COV_TRUE 0xFE /* a condition every entry satisfies */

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
    qgroup *grp;      /* group by */
    uint32_t ngrp, cgrp;
    qagg *agg;        /* select */
    uint32_t nagg, cagg;
    qfield *fld;      /* select's plain items */
    uint32_t nfld, cfld;
    qact *act;        /* an update's actions, in the order given */
    uint32_t nact, cact;
    hxq_buf names;    /* the rows' field names */
    qparam *par; /* one for each parameter used, in order of first use */
    uint32_t npar, cpar, max_param;
    hxq_buf pool;
    hxq_buf xs;   /* values computed for one document */
    hxq_buf fold; /* operands computed at the open */
    int32_t root; /* -1: every document */
    int32_t hroot; /* having (-1: none) */
    int32_t each;  /* each(p, f), an ELEM node (-1: none) */
    size_t el_at, el_n; /* the line being computed: its element in the
                           document (scratch, as xs is) */
    const uint8_t *cov; /* computing from an index's entry, not a document
                           (scratch too; NULL: a document): which of its
                           parts each path is, then each node (COV_*), */
    const keyval *cv;   /* and their values */
    uint64_t limit, offset;
    int has_limit;
    uint32_t cursors;
    int own;       /* an index's: the docs handle does not count it */
};

/* A sorted result: the order fields ([u32 len][CBOR], len MISSING when
 * the field is absent), then the id. */
typedef struct sentry
{
    size_t size;
    uint32_t idlen, idoff;
    uint64_t el; /* a line: which element */
} sentry;
#define ENTRY_DATA(e) ((uint8_t *)((e) + 1))
#define MISSING 0xFFFFFFFFu

typedef struct irange
{
    uint8_t lo[HXQ_IKEY_MAX], hi[HXQ_IKEY_MAX]; /* inclusive, the index's width */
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
    uint8_t peek[HXQ_IKEY_MAX]; /* the key ix_peek last saw */
    size_t kw, rw;       /* the index's key width; a run's (its first paths') */
    int multi;           /* a multikey index: a document may come again */
    uint8_t *cov;        /* AGG: covered: what of the query the index's parts */
                         /* are (the query's cov; NULL: not covered), */
    uint32_t cused;      /* the parts it asks for (bits), */
    int fromkey;         /* the candidate is an entry, its values in cv, */
    keyval cv[HXQ_IX_PATHS]; /* not a document in val */
    uint64_t ndocs, nkeys; /* candidates of each kind (for tests) */
    uint64_t *seen;      /* ... the offsets of those read (0: a free slot), */
    size_t nseen, cseen; /* a hash set of cseen slots (a power of 2) */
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
    uint32_t *col;       /* AGG: the row field each order key names */
    int aplan;           /* AGG: AP_* (see "plans") */
    hxq_buf row;         /* a projection's row */
    const void *pid;     /* ... whose document's id this is, while */
    uint32_t pidl;       /* making it ran out of memory */
    int ppending;
    uint64_t total;      /* the collection's documents (AP_COUNT) */
    const uint8_t *mid;  /* STREAM: a candidate whose match ran out of */
    uint32_t midl;       /* memory, matched again by the next call */
    int rematch;
    int unwind;          /* rows per element (milestone 64): */
    hxq_path arr;        /* ... of the array here (its steps the query's) */
    int lines;           /* STREAM: c->val's lines are being given, document */
                         /* mid's; the next element is */
    uint64_t li, ln;     /* number li of ln, at lat */
    size_t lat;
    size_t el_at, el_n;  /* the line given: its element, */
    uint64_t el;         /* and number */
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

hxq_status hxq__query_new_own(hxq_docs *d, hxq_query **out)
{
    hxq_status s = hxq_query_new(d, out);
    if (s == HXQ_OK) {
        (*out)->own = 1;
        d->queries--;
    }
    return s;
}

hxq_mem *hxq__query_mem(const hxq_query *q)
{
    return q->mem;
}

int hxq__query_has_params(const hxq_query *q)
{
    return q->npar != 0;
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
    q->hroot = -1;
    q->each = -1;
    hxq__buf_init(&q->pool, docs->mem);
    hxq__buf_init(&q->names, docs->mem);
    hxq__buf_init(&q->xs, docs->mem);
    hxq__buf_init(&q->fold, docs->mem);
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
    hxq__free(q->mem, q->grp, (size_t)q->cgrp * sizeof *q->grp);
    hxq__free(q->mem, q->agg, (size_t)q->cagg * sizeof *q->agg);
    hxq__free(q->mem, q->fld, (size_t)q->cfld * sizeof *q->fld);
    hxq__free(q->mem, q->act, (size_t)q->cact * sizeof *q->act);
    hxq__free(q->mem, q->par, (size_t)q->cpar * sizeof *q->par);
    hxq__buf_free(&q->names);
    hxq__buf_free(&q->pool);
    hxq__buf_free(&q->xs);
    hxq__buf_free(&q->fold);
    if (!q->own)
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
enum { NO_STARS, IN_ROWS /* [*]: a line's element */, IN_FILTER /* and @ */ };
static hxq_status add_path(hxq_query *q, const char *text, size_t len,
                           uint32_t *idx, size_t *err_at, int stars)
{
    hxq_path *p;
    hxq_status s;
    if (!text)
        return HXQ_E_INVALID;
    if (GROW(q, path, cpath, (uint64_t)q->npath + 1) != 0)
        return HXQ_E_NOMEM;
    s = stars == IN_FILTER ? hxq__path_parse_elem(q->mem, text, len, &p, err_at)
               : hxq__path_parse(q->mem, text, len, &p, err_at);
    if (s != HXQ_OK)
        return s;
    if (p->nstar && stars == NO_STARS) {
        hxq__path_free(q->mem, p);
        if (err_at)
            *err_at = hxq__path_star_at(text, len);
        return HXQ_E_INVALID;
    }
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
    qv->expr = -1;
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
    nd->flags = 0;
    nd->depth = (uint16_t)depth;
    nd->path = path;
    nd->a = a;
    nd->n = n;
    nd->x = 0;
    nd->prev = -1;
    return (hxq_qn)q->nnode++;
}

static int is_expr(uint8_t kind)
{
    return kind >= N_XPATH;
}

/* The flag of a path's node: is it written with @? */
static uint8_t elem_flag(const hxq_query *q, uint32_t path)
{
    return q->path[path]->elem ? XF_ELEM : 0;
}

/* The flags of an expression over operands with these. */
static uint8_t x_flags(unsigned f)
{
    return (uint8_t)((f & (XF_PATHS | XF_AGG | XF_ELEM | XF_LINE)) |
                     (f & XF_STAR ? XF_LINE : 0));
}

/* k (if made) has the XF_ELEM and XF_LINE of these flags too. */
static hxq_qn elem_from(hxq_query *q, hxq_qn k, unsigned flags)
{
    if (k >= 0)
        q->node[k].flags |= (uint8_t)(flags & (XF_ELEM | XF_LINE));
    return k;
}

/* A node of the filter (a truth)? */
static int node_ok(const hxq_query *q, hxq_qn k)
{
    return k >= 0 && (uint32_t)k < q->nnode && !is_expr(q->node[k].kind);
}

/* A node of an expression (a value)? */
static int xnode_ok(const hxq_query *q, hxq_qn k)
{
    return k >= 0 && (uint32_t)k < q->nnode && is_expr(q->node[k].kind);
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
    s = add_path(q, path, plen, &pi, path_err, IN_FILTER);
    if (s != HXQ_OK)
        return fail(q, s);
    first = q->nval;
    for (i = 0; i < n; i++) {
        s = add_val(q, &v[i]);
        if (s != HXQ_OK)
            return fail(q, s);
    }
    return elem_from(q, add_node(q, (uint8_t)kind, (uint8_t)op, pi, first, n, 1),
                     elem_flag(q, pi));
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

/* ---- expressions ------------------------------------------------------------------------- */

hxq_qn hxq__x_path(hxq_query *q, const char *path, size_t plen, size_t *path_err)
{
    uint32_t pi;
    hxq_status s;
    hxq_qn k;
    if (q->err != HXQ_OK)
        return HXQ_QN_ERROR;
    s = add_path(q, path, plen, &pi, path_err, IN_FILTER);
    if (s != HXQ_OK)
        return fail(q, s);
    k = add_node(q, N_XPATH, 0, pi, 0, 0, 0);
    if (k >= 0)
        q->node[k].flags = (uint8_t)(XF_PATHS | (q->path[pi]->nstar ? XF_STAR : 0) |
                                     elem_flag(q, pi));
    return k;
}

hxq_qn hxq_x_path(hxq_query *q, const char *path)
{
    if (!q)
        return HXQ_QN_ERROR;
    if (!path)
        return fail(q, HXQ_E_INVALID);
    return hxq__x_path(q, path, strlen(path), NULL);
}

hxq_qn hxq_x_value(hxq_query *q, hxq_value v)
{
    hxq_status s;
    if (!q)
        return HXQ_QN_ERROR;
    if (q->err != HXQ_OK)
        return HXQ_QN_ERROR;
    s = add_val(q, &v);
    if (s != HXQ_OK)
        return fail(q, s);
    return add_node(q, N_XVAL, 0, 0, q->nval - 1, 1, 0);
}

hxq_qn hxq_x_arith(hxq_query *q, hxq_arith op, hxq_qn a, hxq_qn b)
{
    hxq_qn k;
    uint32_t depth;
    if (!q)
        return HXQ_QN_ERROR;
    if (q->err != HXQ_OK)
        return HXQ_QN_ERROR;
    if ((unsigned)op > (unsigned)HXQ_MOD || !xnode_ok(q, a) || !xnode_ok(q, b))
        return fail(q, HXQ_E_INVALID);
    depth = (q->node[a].depth > q->node[b].depth ? q->node[a].depth : q->node[b].depth) + 1u;
    k = add_node(q, N_XARITH, (uint8_t)op, 0, (uint32_t)a, 0, depth);
    if (k >= 0) {
        q->node[k].x = (uint32_t)b;
        q->node[k].flags = x_flags((unsigned)q->node[a].flags | q->node[b].flags);
    }
    return k;
}

hxq_qn hxq_x_neg(hxq_query *q, hxq_qn a)
{
    hxq_qn k;
    if (!q)
        return HXQ_QN_ERROR;
    if (q->err != HXQ_OK)
        return HXQ_QN_ERROR;
    if (!xnode_ok(q, a))
        return fail(q, HXQ_E_INVALID);
    k = add_node(q, N_XNEG, 0, 0, (uint32_t)a, 0, q->node[a].depth + 1u);
    if (k >= 0)
        q->node[k].flags = x_flags(q->node[a].flags);
    return k;
}

hxq_qn hxq_x_fn(hxq_query *q, hxq_fn f, const hxq_qn *args, uint32_t n)
{
    uint32_t i, depth = 0, at;
    uint8_t flags = 0;
    hxq_qn k;
    if (!q)
        return HXQ_QN_ERROR;
    if (q->err != HXQ_OK)
        return HXQ_QN_ERROR;
    if ((unsigned)f > (unsigned)HXQ_FN_COALESCE || !args ||
        (f == HXQ_FN_COALESCE ? n < 2 || n > 16 : n != 1))
        return fail(q, HXQ_E_INVALID);
    for (i = 0; i < n; i++) {
        if (!xnode_ok(q, args[i]))
            return fail(q, HXQ_E_INVALID);
        if (q->node[args[i]].depth > depth)
            depth = q->node[args[i]].depth;
        flags |= x_flags(q->node[args[i]].flags);
    }
    if (depth + 1u > HXQ_QUERY_MAX_DEPTH)
        return fail(q, HXQ_E_TOO_LARGE);
    if (GROW(q, kid, ckid, (uint64_t)q->nkid + n) != 0)
        return fail(q, HXQ_E_NOMEM);
    at = q->nkid;
    k = add_node(q, N_XFN, (uint8_t)f, 0, at, n, depth + 1u);
    if (k < 0)
        return k;
    for (i = 0; i < n; i++)
        q->kid[q->nkid++] = (uint32_t)args[i];
    q->node[k].flags = flags;
    return k;
}

hxq_qn hxq_x_agg(hxq_query *q, hxq_agg kind, hxq_qn e)
{
    hxq_qn k;
    if (!q)
        return HXQ_QN_ERROR;
    if (q->err != HXQ_OK)
        return HXQ_QN_ERROR;
    if ((unsigned)kind > (unsigned)HXQ_AGG_COUNT_DISTINCT ||
        (e < 0 ? e != -1 || kind != HXQ_AGG_COUNT
               : !xnode_ok(q, e) || (q->node[e].flags & (XF_AGG | XF_ELEM))))
        return fail(q, HXQ_E_INVALID); /* (no aggregate inside an aggregate) */
    k = add_node(q, N_XAGG, (uint8_t)kind, NO_PATH, e < 0 ? NO_NODE : (uint32_t)e, 0,
                 e < 0 ? 1u : q->node[e].depth + 1u);
    if (k >= 0)
        q->node[k].flags = XF_AGG;
    return k;
}

static uint8_t swapped(uint8_t op)
{
    switch (op) {
    case HXQ_LT: return HXQ_GT;
    case HXQ_LE: return HXQ_GE;
    case HXQ_GT: return HXQ_LT;
    case HXQ_GE: return HXQ_LE;
    default:     return op;
    }
}

hxq_qn hxq_q_cmpx(hxq_query *q, hxq_qn a, hxq_op op, hxq_qn b)
{
    const qnode *na, *nb;
    uint32_t depth;
    unsigned flags;
    hxq_qn k;
    if (!q)
        return HXQ_QN_ERROR;
    if (q->err != HXQ_OK)
        return HXQ_QN_ERROR;
    if ((unsigned)op > (unsigned)HXQ_GE || !xnode_ok(q, a) || !xnode_ok(q, b) ||
        ((q->node[a].flags | q->node[b].flags) & XF_AGG))
        return fail(q, HXQ_E_INVALID);
    na = &q->node[a];
    nb = &q->node[b];
    if ((na->flags & XF_STAR) && (nb->flags & XF_STAR))
        return fail(q, HXQ_E_INVALID); /* [*] on one side only */
    if ((nb->flags & XF_STAR) || (nb->kind == N_XPATH && !(na->flags & XF_PATHS))) {
        hxq_qn t = a; /* the path on the left */
        a = b;
        b = t;
        op = (hxq_op)swapped((uint8_t)op);
        na = &q->node[a];
        nb = &q->node[b];
    }
    flags = na->flags | nb->flags;
    if (na->kind == N_XPATH && nb->kind == N_XVAL)
        return elem_from(q, add_node(q, N_CMP, (uint8_t)op, na->path, nb->a, 1, 1), flags);
    if (na->kind == N_XPATH && !(nb->flags & XF_PATHS)) {
        /* a path and operands alone: computed at the open */
        uint32_t path = na->path;
        depth = nb->depth + 1u;
        if (GROW(q, val, cval, (uint64_t)q->nval + 1) != 0)
            return fail(q, HXQ_E_NOMEM);
        k = add_node(q, N_CMP, (uint8_t)op, path, q->nval, 1, depth);
        if (k >= 0) {
            qval *v = &q->val[q->nval++];
            memset(v, 0, sizeof *v);
            v->expr = b;
            v->len = MISSING;
        }
        return elem_from(q, k, flags);
    }
    depth = (na->depth > nb->depth ? na->depth : nb->depth) + 1u;
    if ((na->flags ^ nb->flags) & XF_PATHS) {
        /* an expression, and operands alone: a value, or one computed at
         * the open */
        uint32_t x = (uint32_t)a, vi = q->nval;
        if (!(na->flags & XF_PATHS)) {
            x = (uint32_t)b;
            b = a;
            nb = na;
            op = (hxq_op)swapped((uint8_t)op);
        }
        if (nb->kind == N_XVAL) {
            vi = nb->a;
        } else {
            qval *v;
            if (GROW(q, val, cval, (uint64_t)q->nval + 1) != 0)
                return fail(q, HXQ_E_NOMEM);
            v = &q->val[q->nval++];
            memset(v, 0, sizeof *v);
            v->expr = b;
            v->len = MISSING;
        }
        k = add_node(q, N_CMPV, (uint8_t)op, 0, vi, 1, depth);
        if (k >= 0)
            q->node[k].x = x;
        return elem_from(q, k, flags);
    }
    k = add_node(q, N_CMPX, (uint8_t)op, 0, (uint32_t)a, 0, depth);
    if (k >= 0)
        q->node[k].x = (uint32_t)b;
    return elem_from(q, k, flags);
}

hxq_qn hxq_q_inx(hxq_query *q, hxq_qn a, const hxq_value *v, uint32_t n)
{
    uint32_t first, i;
    hxq_status s;
    hxq_qn k;
    int path;
    if (!q)
        return HXQ_QN_ERROR;
    if (q->err != HXQ_OK)
        return HXQ_QN_ERROR;
    if (!xnode_ok(q, a) || (q->node[a].flags & XF_AGG) || (n && !v))
        return fail(q, HXQ_E_INVALID);
    first = q->nval;
    for (i = 0; i < n; i++) {
        s = add_val(q, &v[i]);
        if (s != HXQ_OK)
            return fail(q, s);
    }
    path = q->node[a].kind == N_XPATH;
    k = add_node(q, path ? N_IN : N_INX, 0, path ? q->node[a].path : 0, first, n,
                 q->node[a].depth + 1u);
    if (k >= 0 && !path)
        q->node[k].x = (uint32_t)a;
    return elem_from(q, k, q->node[a].flags);
}

/* An and / or of k[0..n). The deepest kid of the same kind is extended
 * (prev), the rest become kids. */
static hxq_qn combine(hxq_query *q, uint8_t kind, const hxq_qn *k, uint32_t n)
{
    uint32_t i, at, depth = 1, count = 0;
    unsigned flags = 0;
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
        flags |= q->node[k[i]].flags;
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
        return elem_from(q, made, flags);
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
    return elem_from(q, add_node(q, N_NOT, 0, 0, (uint32_t)a, 1, q->node[a].depth + 1u),
                     q->node[a].flags);
}

hxq_qn hxq__q_elem(hxq_query *q, const char *path, size_t plen, hxq_qn f, size_t *path_err)
{
    uint32_t pi;
    hxq_status s;
    if (q->err != HXQ_OK)
        return HXQ_QN_ERROR;
    if (!node_ok(q, f) || (q->node[f].flags & XF_LINE))
        return fail(q, HXQ_E_INVALID);
    s = add_path(q, path, plen, &pi, path_err, IN_FILTER);
    if (s != HXQ_OK)
        return fail(q, s);
    return elem_from(q, add_node(q, N_ELEM, 0, pi, (uint32_t)f, 1, q->node[f].depth + 1u),
                     elem_flag(q, pi)); /* (f's own @ are of this element) */
}

hxq_qn hxq_q_elem(hxq_query *q, const char *path, hxq_qn f)
{
    if (!q)
        return HXQ_QN_ERROR;
    if (!path)
        return fail(q, HXQ_E_INVALID);
    return hxq__q_elem(q, path, strlen(path), f, NULL);
}

hxq_status hxq_query_where(hxq_query *q, hxq_qn node)
{
    if (!q)
        return HXQ_E_INVALID;
    if (q->cursors)
        return HXQ_E_BUSY;
    if (q->err != HXQ_OK)
        return q->err;
    if (!node_ok(q, node) || (q->node[node].flags & (XF_ELEM | XF_LINE)))
        return HXQ_E_INVALID; /* (a path with @, outside an element; or [*]
                                  in an expression, outside a line) */
    q->root = node;
    return HXQ_OK;
}

hxq_status hxq_query_having(hxq_query *q, hxq_qn node)
{
    if (!q)
        return HXQ_E_INVALID;
    if (q->cursors)
        return HXQ_E_BUSY;
    if (q->err != HXQ_OK)
        return q->err;
    if (!node_ok(q, node) || (q->node[node].flags & XF_ELEM))
        return HXQ_E_INVALID; /* (a path with @, outside an element) */
    q->hroot = node;
    return HXQ_OK;
}

hxq_status hxq__query_each_n(hxq_query *q, const char *path, size_t plen, hxq_qn f,
                             size_t *path_err)
{
    hxq_qn k;
    if (!q)
        return HXQ_E_INVALID;
    if (q->cursors)
        return HXQ_E_BUSY;
    if (q->err != HXQ_OK)
        return q->err;
    if (!node_ok(q, f) || (q->node[f].flags & XF_LINE))
        return HXQ_E_INVALID;
    k = hxq__q_elem(q, path, plen, f, path_err);
    if (k < 0)
        return q->err;
    if (q->path[q->node[k].path]->nstar || (q->node[k].flags & XF_ELEM)) {
        if (path_err)
            *path_err = 0;
        return HXQ_E_INVALID; /* (one array) */
    }
    q->each = k;
    return HXQ_OK;
}

hxq_status hxq_query_each(hxq_query *q, const char *path, hxq_qn f)
{
    if (!path)
        return HXQ_E_INVALID;
    return hxq__query_each_n(q, path, strlen(path), f, NULL);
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
    s = add_path(q, path, plen, &pi, path_err, IN_ROWS);
    if (s != HXQ_OK)
        return s;
    q->ord[q->nord].path = pi;
    q->ord[q->nord].expr = -1;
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

hxq_status hxq_query_orderx(hxq_query *q, hxq_qn e, int desc)
{
    qorder *o;
    if (!q)
        return HXQ_E_INVALID;
    if (q->cursors)
        return HXQ_E_BUSY;
    if (q->err != HXQ_OK)
        return q->err;
    if (!xnode_ok(q, e) || (q->node[e].flags & (XF_AGG | XF_ELEM)))
        return HXQ_E_INVALID; /* ([*]: a line's, checked at the open) */
    if (GROW(q, ord, cord, (uint64_t)q->nord + 1) != 0)
        return HXQ_E_NOMEM;
    o = &q->ord[q->nord++];
    o->desc = desc != 0;
    if (q->node[e].kind == N_XPATH) { /* a plain path */
        o->path = q->node[e].path;
        o->expr = -1;
    } else {
        o->path = 0;
        o->expr = e;
    }
    return HXQ_OK;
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

/* ---- aggregates: group by, select ---------------------------------------------------- */

static int is_agg(const hxq_query *q)
{
    return q && (q->ngrp || q->nagg);
}

/* Is name[0..n) a field of the rows already? */
int hxq__query_has_name(const hxq_query *q, const char *name, size_t n)
{
    uint32_t i;
    for (i = 0; i < q->ngrp; i++)
        if (q->grp[i].nlen == n && memcmp(q->names.p + q->grp[i].name, name, n) == 0)
            return 1;
    for (i = 0; i < q->nagg; i++)
        if (q->agg[i].nlen == n && memcmp(q->names.p + q->agg[i].name, name, n) == 0)
            return 1;
    return 0;
}

/* A new field name, appended to q->names: *off. A name already there,
 * empty, too long, or not UTF-8: HXQ_E_INVALID. */
static hxq_status add_name_as(hxq_query *q, const char *a, size_t an, const char *b,
                              size_t bn, const char *c, size_t cn, size_t *off, uint32_t *len,
                              int unique)
{
    size_t start = q->names.n, n = an + bn + cn;
    if (n == 0 || n > 0xFFFF)
        return HXQ_E_INVALID;
    hxq__buf_put(&q->names, a, an);
    hxq__buf_put(&q->names, b, bn);
    hxq__buf_put(&q->names, c, cn);
    if (q->names.nomem) {
        q->names.n = start;
        q->names.nomem = 0;
        return HXQ_E_NOMEM;
    }
    q->names.n = start; /* (not ours yet: checked first) */
    if (hxq__utf8_bad(q->names.p + start, n) != n ||
        (unique && hxq__query_has_name(q, (const char *)q->names.p + start, n)))
        return HXQ_E_INVALID;
    q->names.n = start + n;
    *off = start;
    *len = (uint32_t)n;
    return HXQ_OK;
}

static hxq_status add_name(hxq_query *q, const char *a, size_t an, const char *b, size_t bn,
                           const char *c, size_t cn, size_t *off, uint32_t *len)
{
    return add_name_as(q, a, an, b, bn, c, cn, off, len, 1);
}

hxq_status hxq__query_group_n(hxq_query *q, const char *path, size_t plen, size_t *path_err)
{
    uint32_t pi;
    size_t off;
    uint32_t nlen;
    hxq_status s;
    if (!q || !path)
        return HXQ_E_INVALID;
    if (q->cursors)
        return HXQ_E_BUSY;
    if (GROW(q, grp, cgrp, (uint64_t)q->ngrp + 1) != 0)
        return HXQ_E_NOMEM;
    s = add_path(q, path, plen, &pi, path_err, IN_ROWS);
    if (s != HXQ_OK)
        return s;
    s = add_name(q, path, plen, NULL, 0, NULL, 0, &off, &nlen);
    if (s != HXQ_OK) {
        hxq__path_free(q->mem, q->path[--q->npath]);
        if (path_err)
            *path_err = (size_t)-1; /* (the name, not the path) */
        return s;
    }
    q->grp[q->ngrp].path = pi;
    q->grp[q->ngrp].expr = -1;
    q->grp[q->ngrp].name = off;
    q->grp[q->ngrp].nlen = nlen;
    q->ngrp++;
    return HXQ_OK;
}

hxq_status hxq_query_group(hxq_query *q, const char *path)
{
    if (!path)
        return HXQ_E_INVALID;
    return hxq__query_group_n(q, path, strlen(path), NULL);
}

static const char *const agg_word[] = { "count", "sum", "min", "max", "avg", "count" };

hxq_status hxq__query_agg_n(hxq_query *q, int kind, const char *path, size_t plen,
                            const char *name, size_t nlen, size_t *path_err)
{
    uint32_t pi = NO_PATH, len;
    size_t off;
    const char *w;
    hxq_status s;
    if (!q || kind < 0 || kind > (int)HXQ_AGG_COUNT_DISTINCT ||
        (!path && kind != HXQ_AGG_COUNT) ||
        (!name && nlen))
        return HXQ_E_INVALID;
    if (q->cursors)
        return HXQ_E_BUSY;
    if (GROW(q, agg, cagg, (uint64_t)q->nagg + 1) != 0)
        return HXQ_E_NOMEM;
    if (path) {
        s = add_path(q, path, plen, &pi, path_err, IN_ROWS);
        if (s != HXQ_OK)
            return s;
    }
    w = agg_word[kind];
    if (name)
        s = add_name(q, name, nlen, NULL, 0, NULL, 0, &off, &len);
    else if (kind == HXQ_AGG_COUNT_DISTINCT)
        s = add_name(q, "count(distinct ", 15, path, plen, ")", 1, &off, &len);
    else if (path) {
        char open[8];
        size_t wl = strlen(w);
        memcpy(open, w, wl);
        open[wl] = '(';
        s = add_name(q, open, wl + 1, path, plen, ")", 1, &off, &len);
    } else {
        s = add_name(q, "count(*)", 8, NULL, 0, NULL, 0, &off, &len);
    }
    if (s != HXQ_OK) {
        if (path)
            hxq__path_free(q->mem, q->path[--q->npath]);
        if (path_err)
            *path_err = (size_t)-1;
        return s;
    }
    q->agg[q->nagg].kind = (uint8_t)kind;
    q->agg[q->nagg].hidden = 0;
    q->agg[q->nagg].path = pi;
    q->agg[q->nagg].expr = -1;
    q->agg[q->nagg].name = off;
    q->agg[q->nagg].nlen = len;
    q->nagg++;
    return HXQ_OK;
}

hxq_status hxq_query_agg(hxq_query *q, hxq_agg kind, const char *path, const char *name)
{
    return hxq__query_agg_n(q, (int)kind, path, path ? strlen(path) : 0, name,
                            name ? strlen(name) : 0, NULL);
}

/* A plain item: path, named name (NULL: the path's text). Its name is
 * checked with the others when the query is opened (or parsed), since a
 * group path it names may come later. */
hxq_status hxq__query_field_n(hxq_query *q, const char *path, size_t plen, const char *name,
                              size_t nlen, size_t *path_err)
{
    uint32_t pi, len;
    size_t off;
    hxq_status s;
    if (!q || !path || (!name && nlen))
        return HXQ_E_INVALID;
    if (q->cursors)
        return HXQ_E_BUSY;
    if (GROW(q, fld, cfld, (uint64_t)q->nfld + 1) != 0)
        return HXQ_E_NOMEM;
    s = add_path(q, path, plen, &pi, path_err, IN_ROWS);
    if (s != HXQ_OK)
        return s;
    s = name ? add_name_as(q, name, nlen, NULL, 0, NULL, 0, &off, &len, 0)
             : add_name_as(q, path, plen, NULL, 0, NULL, 0, &off, &len, 0);
    if (s != HXQ_OK) {
        hxq__path_free(q->mem, q->path[--q->npath]);
        if (path_err)
            *path_err = (size_t)-1;
        return s;
    }
    q->fld[q->nfld].path = pi;
    q->fld[q->nfld].expr = -1;
    q->fld[q->nfld].name = off;
    q->fld[q->nfld].nlen = len;
    q->nfld++;
    return HXQ_OK;
}

hxq_status hxq_query_field(hxq_query *q, const char *path, const char *name)
{
    if (!path)
        return HXQ_E_INVALID;
    return hxq__query_field_n(q, path, strlen(path), name, name ? strlen(name) : 0, NULL);
}

hxq_status hxq__query_groupx_n(hxq_query *q, hxq_qn e, const char *name, size_t nlen)
{
    size_t off;
    uint32_t len;
    hxq_status s;
    if (!q)
        return HXQ_E_INVALID;
    if (q->cursors)
        return HXQ_E_BUSY;
    if (q->err != HXQ_OK)
        return q->err;
    if (!xnode_ok(q, e) || (q->node[e].flags & (XF_AGG | XF_ELEM)) || !name || !nlen)
        return HXQ_E_INVALID;
    if (GROW(q, grp, cgrp, (uint64_t)q->ngrp + 1) != 0)
        return HXQ_E_NOMEM;
    s = add_name(q, name, nlen, NULL, 0, NULL, 0, &off, &len);
    if (s != HXQ_OK)
        return s;
    q->grp[q->ngrp].path = 0;
    q->grp[q->ngrp].expr = e;
    q->grp[q->ngrp].name = off;
    q->grp[q->ngrp].nlen = len;
    q->ngrp++;
    return HXQ_OK;
}

hxq_status hxq_query_groupx(hxq_query *q, hxq_qn e, const char *name)
{
    return hxq__query_groupx_n(q, e, name, name ? strlen(name) : 0);
}

/* An aggregate of node x (an XAGG) into q->agg: hidden (an item's), or
 * named. Of a plain path, its path (so the plans see it). */
static hxq_status agg_of(hxq_query *q, uint32_t x, int hidden, size_t off, uint32_t len)
{
    const qnode *nd = &q->node[x];
    qagg *ag;
    if (GROW(q, agg, cagg, (uint64_t)q->nagg + 1) != 0)
        return HXQ_E_NOMEM;
    ag = &q->agg[q->nagg];
    ag->kind = nd->op;
    ag->hidden = (uint8_t)hidden;
    ag->path = NO_PATH;
    ag->expr = -1;
    if (nd->a != NO_NODE && q->node[nd->a].kind == N_XPATH)
        ag->path = q->node[nd->a].path;
    else if (nd->a != NO_NODE)
        ag->expr = (int32_t)nd->a;
    ag->name = off;
    ag->nlen = len;
    q->node[x].path = q->nagg++;
    return HXQ_OK;
}

/* Every aggregate in expression i, hidden, for an item over the rows. */
static hxq_status hide_aggs(hxq_query *q, uint32_t i)
{
    const qnode *nd = &q->node[i];
    hxq_status s = HXQ_OK;
    uint32_t k;
    if (!(nd->flags & XF_AGG))
        return HXQ_OK;
    switch (nd->kind) {
    case N_XAGG:
        return agg_of(q, i, 1, 0, 0);
    case N_XARITH:
        s = hide_aggs(q, nd->a);
        return s == HXQ_OK ? hide_aggs(q, nd->x) : s;
    case N_XNEG:
        return hide_aggs(q, nd->a);
    default: /* N_XFN */
        for (k = 0; k < nd->n && s == HXQ_OK; k++)
            s = hide_aggs(q, q->kid[nd->a + k]);
        return s;
    }
}

hxq_status hxq__query_selectx_n(hxq_query *q, hxq_qn e, const char *name, size_t nlen)
{
    size_t off;
    uint32_t len, nagg;
    hxq_status s;
    if (!q)
        return HXQ_E_INVALID;
    if (q->cursors)
        return HXQ_E_BUSY;
    if (q->err != HXQ_OK)
        return q->err;
    if (!xnode_ok(q, e) || (q->node[e].flags & XF_ELEM) || !name || !nlen)
        return HXQ_E_INVALID;
    if (q->node[e].kind == N_XAGG) { /* an aggregate, named */
        if (GROW(q, agg, cagg, (uint64_t)q->nagg + 1) != 0)
            return HXQ_E_NOMEM;
        s = add_name(q, name, nlen, NULL, 0, NULL, 0, &off, &len);
        return s == HXQ_OK ? agg_of(q, (uint32_t)e, 0, off, len) : s;
    }
    if (GROW(q, fld, cfld, (uint64_t)q->nfld + 1) != 0)
        return HXQ_E_NOMEM;
    s = add_name_as(q, name, nlen, NULL, 0, NULL, 0, &off, &len, 0);
    if (s != HXQ_OK)
        return s;
    nagg = q->nagg;
    s = hide_aggs(q, (uint32_t)e);
    if (s != HXQ_OK) {
        q->nagg = nagg; /* (as it was) */
        q->names.n = off;
        return s;
    }
    q->fld[q->nfld].path = q->node[e].kind == N_XPATH ? q->node[e].path : 0;
    q->fld[q->nfld].expr = q->node[e].kind == N_XPATH ? -1 : e; /* (a path: a plain item) */
    q->fld[q->nfld].name = off;
    q->fld[q->nfld].nlen = len;
    q->nfld++;
    return HXQ_OK;
}

hxq_status hxq_query_selectx(hxq_query *q, hxq_qn e, const char *name)
{
    return hxq__query_selectx_n(q, e, name, name ? strlen(name) : 0);
}

int hxq__query_is_agg(const hxq_query *q)
{
    return is_agg(q);
}

static int is_projection(const hxq_query *q)
{
    return q && q->nfld && !is_agg(q);
}

/* ---- rows per element (milestone 64) */

/* The array a query's rows are per element of: p's steps before its [*]
 * (n of them), p NULL while none is known. */
typedef struct unwound
{
    const hxq_path *p;
    uint32_t n;
    uint32_t bad; /* the first path that cannot go with it (NO_PATH: none) */
    int why;      /* 1: another array, 2: a second [*], 3: an order's, with
                     no rows per element */
} unwound;

static uint32_t star_seg(const hxq_path *p)
{
    uint32_t i = 0;
    while (!p->seg[i].star)
        i++;
    return i;
}

/* Path pi of the rows (or of a projection's order): is it of the array? */
static void line_path(const hxq_query *q, uint32_t pi, int order, unwound *u)
{
    const hxq_path *p = q->path[pi];
    uint32_t n;
    if (!p->nstar || u->bad != NO_PATH)
        return;
    n = star_seg(p);
    if (!u->p && !order) {
        u->p = p;
        u->n = n;
    }
    u->why = !u->p ? 3 : p->nstar > 1 ? 2 : u->n != n || !hxq__segs_eq(u->p->seg, p->seg, n);
    if (u->why)
        u->bad = pi;
}

/* The paths of expression i (not those inside an aggregate: its own). */
static void line_paths(const hxq_query *q, uint32_t i, int order, unwound *u)
{
    const qnode *nd = &q->node[i];
    uint32_t k;
    switch (nd->kind) {
    case N_XPATH:
        line_path(q, nd->path, order, u);
        break;
    case N_XARITH:
        line_paths(q, nd->a, order, u);
        line_paths(q, nd->x, order, u);
        break;
    case N_XNEG:
        line_paths(q, nd->a, order, u);
        break;
    case N_XFN:
        for (k = 0; k < nd->n; k++)
            line_paths(q, q->kid[nd->a + k], order, u);
        break;
    default:
        break;
    }
}

static void line_value(const hxq_query *q, uint32_t path, int32_t expr, int order, unwound *u)
{
    if (expr >= 0)
        line_paths(q, (uint32_t)expr, order, u);
    else if (path != NO_PATH)
        line_path(q, path, order, u);
}

static void find_unwound(const hxq_query *q, unwound *u)
{
    uint32_t i;
    u->p = NULL;
    u->n = 0;
    u->bad = NO_PATH;
    u->why = 0;
    if (q->each >= 0) {
        u->p = q->path[q->node[q->each].path];
        u->n = u->p->nseg;
    }
    for (i = 0; i < q->ngrp; i++)
        line_value(q, q->grp[i].path, q->grp[i].expr, 0, u);
    for (i = 0; i < q->nagg; i++)
        line_value(q, q->agg[i].path, q->agg[i].expr, 0, u);
    if (is_agg(q))
        return; /* (its items and orders name fields of the rows) */
    for (i = 0; i < q->nfld; i++)
        line_value(q, q->fld[i].path, q->fld[i].expr, 0, u);
    for (i = 0; i < q->nord; i++)
        line_value(q, q->ord[i].path, q->ord[i].expr, 1, u);
}

const hxq_path *hxq__query_bad_star(const hxq_query *q, int *why)
{
    unwound u;
    find_unwound(q, &u);
    *why = u.why;
    return u.bad == NO_PATH ? NULL : q->path[u.bad];
}

int hxq__query_has_rows(const hxq_query *q)
{
    return is_agg(q) || q->nfld;
}

const hxq_path *hxq__query_path_of(const hxq_query *q, hxq_qn x)
{
    return q->path[q->node[x].path];
}

/* Is path p one name, n[0..len)? */
static int path_is_name(const hxq_path *p, const uint8_t *n, uint32_t len)
{
    return p->nseg == 1 && p->seg[0].name && p->seg[0].len == len &&
           memcmp(p->seg[0].name, n, len) == 0;
}

/* The group a plain item names in an aggregate query (NO_PATH: none): a
 * group path (the same path), or a group expression (by its name). */
static uint32_t field_group(const hxq_query *q, uint32_t f)
{
    const hxq_path *p;
    uint32_t i;
    if (q->fld[f].expr >= 0)
        return NO_PATH;
    p = q->path[q->fld[f].path];
    for (i = 0; i < q->ngrp; i++)
        if (q->grp[i].expr < 0 ? hxq__path_eq(p, q->path[q->grp[i].path])
                               : path_is_name(p, q->names.p + q->grp[i].name, q->grp[i].nlen))
            return i;
    return NO_PATH;
}

/* Group k's name in a row: a plain item's that names it, else its text. */
static void group_name(const hxq_query *q, uint32_t k, size_t *off, uint32_t *len)
{
    uint32_t f;
    for (f = 0; f < q->nfld; f++)
        if (field_group(q, f) == k) {
            *off = q->fld[f].name;
            *len = q->fld[f].nlen;
            return;
        }
    *off = q->grp[k].name;
    *len = q->grp[k].nlen;
}

static int name_eq(const hxq_query *q, size_t a, uint32_t an, size_t b, uint32_t bn)
{
    return an == bn && memcmp(q->names.p + a, q->names.p + b, an) == 0;
}

/* The computed items of an aggregate query, before item f: f's column
 * after the groups and aggregates. */
static uint32_t comp_col(const hxq_query *q, uint32_t f)
{
    uint32_t i, n = 0;
    for (i = 0; i < f; i++)
        n += q->fld[i].expr >= 0;
    return q->ngrp + q->nagg + n;
}

/* The row field path p names: a group path (the same path), or a field
 * whose name is p written as one name (a group expression's, an
 * aggregate's, a plain item's for its group, or (unless items: an item's
 * own paths) a computed item's). NO_PATH: none. */
static uint32_t row_col(const hxq_query *q, const hxq_path *p, int items)
{
    uint32_t i;
    for (i = 0; i < q->ngrp; i++)
        if (q->grp[i].expr < 0 && hxq__path_eq(p, q->path[q->grp[i].path]))
            return i;
    if (p->nseg == 1 && p->seg[0].name) {
        for (i = 0; i < q->ngrp; i++)
            if (q->grp[i].expr >= 0 &&
                path_is_name(p, q->names.p + q->grp[i].name, q->grp[i].nlen))
                return i;
        for (i = 0; i < q->nagg; i++)
            if (!q->agg[i].hidden &&
                path_is_name(p, q->names.p + q->agg[i].name, q->agg[i].nlen))
                return q->ngrp + i;
        for (i = 0; i < q->nfld; i++)
            if (path_is_name(p, q->names.p + q->fld[i].name, q->fld[i].nlen)) {
                if (q->fld[i].expr < 0)
                    return field_group(q, i);
                if (!items)
                    return comp_col(q, i);
            }
    }
    return NO_PATH;
}

/* Does every path of expression i (but those inside an aggregate, which
 * are the documents') name a field of the rows? */
static int x_rows_ok(const hxq_query *q, uint32_t i, int items)
{
    const qnode *nd = &q->node[i];
    uint32_t k;
    switch (nd->kind) {
    case N_XPATH:
        return row_col(q, q->path[nd->path], items) != NO_PATH;
    case N_XARITH:
        return x_rows_ok(q, nd->a, items) && x_rows_ok(q, nd->x, items);
    case N_XNEG:
        return x_rows_ok(q, nd->a, items);
    case N_XFN:
        for (k = 0; k < nd->n; k++)
            if (!x_rows_ok(q, q->kid[nd->a + k], items))
                return 0;
        return 1;
    default: /* N_XVAL, N_XAGG */
        return 1;
    }
}

uint32_t hxq__query_bad_field(const hxq_query *q, int *why)
{
    uint32_t f, j, g, k;
    for (f = 0; f < q->nfld; f++) {
        const qfield *x = &q->fld[f];
        *why = 2; /* a name used twice */
        for (j = 0; j < f; j++)
            if (name_eq(q, x->name, x->nlen, q->fld[j].name, q->fld[j].nlen))
                return f;
        if (!is_agg(q))
            continue;
        g = field_group(q, f);
        if (x->expr >= 0) { /* an item over the rows: its paths name group fields */
            if (!x_rows_ok(q, (uint32_t)x->expr, 1)) {
                *why = 1;
                return f;
            }
        } else if (g == NO_PATH) {
            *why = 1;
            return f;
        } else {
            for (j = 0; j < f; j++)
                if (field_group(q, j) == g)
                    return f;
        }
        for (k = 0; k < q->nagg; k++)
            if (!q->agg[k].hidden && name_eq(q, x->name, x->nlen, q->agg[k].name, q->agg[k].nlen))
                return f;
        for (k = 0; k < q->ngrp; k++) {
            size_t off;
            uint32_t len;
            group_name(q, k, &off, &len);
            if (k != g && (name_eq(q, x->name, x->nlen, off, len) ||
                           name_eq(q, x->name, x->nlen, q->grp[k].name, q->grp[k].nlen)))
                return f; /* (a group path's own text stays taken) */
        }
    }
    return NO_PATH;
}

static int having_ok(const hxq_query *q, uint32_t i);

int hxq__query_leaf_row(const hxq_query *q, hxq_qn leaf)
{
    return having_ok(q, (uint32_t)leaf);
}

/* The computed items of an aggregate query (columns after its aggregates). */
static uint32_t ncomp(const hxq_query *q)
{
    return comp_col(q, q->nfld) - q->ngrp - q->nagg;
}

/* The column of order key k of an aggregate query: a row field, or (an
 * expression of them) one after the computed items. */
static uint32_t order_col(const hxq_query *q, uint32_t k)
{
    uint32_t i, n = 0;
    if (q->ord[k].expr < 0)
        return row_col(q, q->path[q->ord[k].path], 0);
    if (!x_rows_ok(q, (uint32_t)q->ord[k].expr, 0))
        return NO_PATH;
    for (i = 0; i < k; i++)
        n += q->ord[i].expr >= 0;
    return q->ngrp + q->nagg + ncomp(q) + n;
}

uint32_t hxq__query_bad_order(const hxq_query *q)
{
    uint32_t k;
    if (!is_agg(q))
        return NO_PATH;
    for (k = 0; k < q->nord; k++)
        if (order_col(q, k) == NO_PATH)
            return k;
    return NO_PATH;
}

/* Does every leaf of node i name row fields? */
static int having_ok(const hxq_query *q, uint32_t i)
{
    const qnode *nd = &q->node[i];
    uint32_t k;
    switch (nd->kind) {
    case N_AND:
    case N_OR:
        for (;;) {
            for (k = 0; k < nd->n; k++)
                if (!having_ok(q, q->kid[nd->a + k]))
                    return 0;
            if (nd->prev < 0)
                return 1;
            nd = &q->node[nd->prev];
        }
    case N_NOT:
        return having_ok(q, nd->a);
    case N_CMPX:
        return x_rows_ok(q, nd->a, 0) && x_rows_ok(q, nd->x, 0);
    case N_INX:
    case N_CMPV:
        return x_rows_ok(q, nd->x, 0);
    case N_ELEM:
        return 0; /* (as [*]: not in having) */
    default: /* (a side computed at the open has no path) */
        return row_col(q, q->path[nd->path], 0) != NO_PATH;
    }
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

/* ---- an update's actions (milestone 61) -------------------------------------------------- */

/* The order of paths, for removing: by their steps in turn, elements by
 * index; a prefix first. *inside: one is the other, or a prefix of it. */
static int path_order(const hxq_path *a, const hxq_path *b, int *inside)
{
    uint32_t i, n = a->nseg < b->nseg ? a->nseg : b->nseg;
    *inside = 0;
    for (i = 0; i < n; i++) {
        const hxq_pseg *x = &a->seg[i], *y = &b->seg[i];
        int c;
        if (!x->name != !y->name)
            return x->name ? 1 : -1;
        if (!x->name) {
            if (x->index != y->index)
                return x->index < y->index ? -1 : 1;
            continue;
        }
        if (x->len != y->len)
            return x->len < y->len ? -1 : 1;
        c = memcmp(x->name, y->name, x->len);
        if (c)
            return c;
    }
    *inside = 1;
    return a->nseg < b->nseg ? -1 : a->nseg > b->nseg;
}

hxq_status hxq__query_act_n(hxq_query *q, int kind, const char *path, size_t plen, hxq_qn e,
                            size_t *path_err)
{
    uint32_t pi, i, at;
    int cond;
    hxq_status s;
    if (!q)
        return HXQ_E_INVALID;
    if (q->cursors)
        return HXQ_E_BUSY;
    if (q->err != HXQ_OK)
        return q->err;
    cond = kind == HXQ__ACT_PULL && node_ok(q, e) && /* of the element: @ is its own */
           !(q->node[e].flags & XF_LINE);
    if (kind != HXQ__ACT_UNSET && !cond &&
        (!xnode_ok(q, e) || (q->node[e].flags & (XF_STAR | XF_LINE | XF_AGG | XF_ELEM)))) {
        fail(q, HXQ_E_INVALID); /* (a path with [*] names several values) */
        return q->err;
    }
    if (GROW(q, act, cact, (uint64_t)q->nact + 1) != 0) {
        fail(q, HXQ_E_NOMEM);
        return q->err;
    }
    s = add_path(q, path, plen, &pi, path_err, NO_STARS);
    if (s != HXQ_OK) {
        fail(q, s);
        return s;
    }
    at = q->nact; /* its place in the removing order */
    for (i = 0; i < q->nact; i++) {
        int inside, c = path_order(q->path[pi], q->path[q->act[q->act[i].last].path], &inside);
        if (inside) { /* on one path, or inside another's: which came first would matter */
            fail(q, HXQ_E_INVALID);
            return q->err;
        }
        if (c > 0 && at == q->nact)
            at = i;
    }
    for (i = q->nact; i > at; i--)
        q->act[i].last = q->act[i - 1].last;
    q->act[at].last = q->nact;
    q->act[q->nact].kind = (uint8_t)kind;
    q->act[q->nact].path = pi;
    q->act[q->nact].expr = kind == HXQ__ACT_UNSET || cond ? -1 : e;
    q->act[q->nact].cond = cond ? e : -1;
    q->nact++;
    return HXQ_OK;
}

static hxq_status act(hxq_query *q, int kind, const char *path, hxq_qn e)
{
    if (q && !path && q->err == HXQ_OK && !q->cursors)
        fail(q, HXQ_E_INVALID);
    return hxq__query_act_n(q, kind, path, path ? strlen(path) : 0, e, NULL);
}

hxq_status hxq_query_set(hxq_query *q, const char *path, hxq_qn e)
{
    return act(q, HXQ__ACT_SET, path, e);
}

hxq_status hxq_query_unset(hxq_query *q, const char *path)
{
    return act(q, HXQ__ACT_UNSET, path, -1);
}

hxq_status hxq_query_push(hxq_query *q, const char *path, hxq_qn e)
{
    return act(q, HXQ__ACT_PUSH, path, e);
}

hxq_status hxq_query_add(hxq_query *q, const char *path, hxq_qn e)
{
    return act(q, HXQ__ACT_ADD, path, e);
}

hxq_status hxq_query_pull(hxq_query *q, const char *path, hxq_qn e)
{
    return act(q, HXQ__ACT_PULL, path, e);
}

hxq_status hxq__query_update_ok(const hxq_docs *docs, const hxq_query *q, int one)
{
    uint32_t i;
    if (!docs || !q || q->d != docs)
        return HXQ_E_INVALID;
    if (q->err != HXQ_OK)
        return q->err;
    if (!q->nact || is_agg(q) || q->nfld || q->hroot >= 0 || q->each >= 0)
        return HXQ_E_INVALID;
    if (one && (q->root >= 0 || q->nord || q->has_limit || q->offset))
        return HXQ_E_INVALID; /* which document is given: these would be ignored */
    for (i = 0; i < q->npar; i++)
        if (!q->par[i].p)
            return HXQ_E_INVALID;
    return HXQ_OK;
}

uint32_t hxq__query_acts(const hxq_query *q)
{
    return q->nact;
}

void hxq__query_act(const hxq_query *q, uint32_t i, int removing, const hxq_buf *vals,
                    hxq__act *a)
{
    const qact *x = &q->act[removing ? q->act[i].last : i];
    a->kind = x->kind;
    a->path = q->path[x->path];
    a->cond = x->cond;
    a->v = x->len == MISSING ? NULL : vals->p + x->off;
    a->vn = x->len == MISSING ? 0 : x->len;
}

/* ---- evaluating ------------------------------------------------------------------------- */

static void operand(const hxq_query *q, uint32_t vi, const uint8_t **p, size_t *n)
{
    const qval *v = &q->val[vi];
    if (v->expr >= 0) {
        *p = q->fold.p + v->off;
        *n = v->len;
    } else if (v->param) {
        *p = q->par[v->param - 1].p;
        *n = q->par[v->param - 1].n;
    } else {
        *p = q->pool.p + v->off;
        *n = v->len;
    }
}

/* An operand computed at the open that came out missing? */
static int val_missing(const hxq_query *q, uint32_t vi)
{
    return q->val[vi].expr >= 0 && q->val[vi].len == MISSING;
}

static void row_field(const uint8_t *p, uint32_t col, const uint8_t **item, uint32_t *n);

/* Does f[0..fn) compare with o[0..on) as op says (!= taken as =)? */
static int cmp_holds(uint8_t op, const uint8_t *f, size_t fn, const uint8_t *o, size_t on)
{
    int c;
    if (hxq__cbor_class(f) != hxq__cbor_class(o))
        return 0;
    c = hxq__cbor_cmp(f, fn, o, on);
    switch (op) {
    case HXQ_EQ:
    case HXQ_NE: return c == 0;
    case HXQ_LT: return c < 0;
    case HXQ_LE: return c <= 0;
    case HXQ_GT: return c > 0;
    default:     return c >= 0;
    }
}

/* Does f[0..size) equal one of the operands val[a..a+n)? */
static int in_holds(const hxq_query *q, uint32_t a, uint32_t n, const uint8_t *f, size_t size)
{
    const uint8_t *o;
    size_t on;
    uint32_t k;
    for (k = 0; k < n; k++) {
        operand(q, a + k, &o, &on);
        if (cmp_holds(HXQ_EQ, f, size, o, on))
            return 1;
    }
    return 0;
}

/* Does the value f[0..size) satisfy leaf nd, != taken as = (its caller
 * negates)? */
static int leaf_holds(const hxq_query *q, const qnode *nd, const uint8_t *f, size_t size)
{
    const uint8_t *o;
    size_t on;
    if (nd->kind == N_EXISTS)
        return 1;
    if (nd->kind == N_IN)
        return in_holds(q, nd->a, nd->n, f, size);
    if (val_missing(q, nd->a))
        return 0;
    operand(q, nd->a, &o, &on);
    return cmp_holds(nd->op, f, size, o, on);
}

/* ---- the value of an expression ---------------------------------------------------------- */

/* A value: missing, an item at p[0..n) (a document, an operand), or one
 * computed into the query's scratch at xs[off..off+n). */
enum { XV_MISSING, XV_AT, XV_XS };

typedef struct xv
{
    int where;
    const uint8_t *p;
    size_t off, n;
} xv;

static const uint8_t *xv_ptr(const hxq_query *q, const xv *v)
{
    return v->where == XV_XS ? q->xs.p + v->off : v->p;
}

/* Append b[0..n) to the scratch as the value *out. */
static hxq_status xs_put(const hxq_query *q, const uint8_t *b, size_t n, xv *out)
{
    hxq_buf *xs = (hxq_buf *)&q->xs; /* (scratch: no part of the query's meaning) */
    if (hxq__buf_reserve(xs, n) != 0) {
        xs->nomem = 0;
        return HXQ_E_NOMEM;
    }
    out->where = XV_XS;
    out->off = xs->n;
    out->n = n;
    memcpy(xs->p + xs->n, b, n);
    xs->n += n;
    return HXQ_OK;
}

static size_t put_uint(uint8_t *out, uint64_t v)
{
    int k = v < 24 ? 0 : v <= 0xFF ? 1 : v <= 0xFFFF ? 2 : v <= 0xFFFFFFFFu ? 4 : 8, i;
    out[0] = (uint8_t)(k == 0 ? v : k == 1 ? 24 : k == 2 ? 25 : k == 4 ? 26 : 27);
    for (i = 0; i < k; i++)
        out[1 + i] = (uint8_t)(v >> (8 * (k - 1 - i)));
    return 1 + (size_t)k;
}

/* The value at p in doc[0..n): with [*], in the line's element. */
static hxq_status q_find(const hxq_query *q, const uint8_t *doc, size_t n, const hxq_path *p,
                         size_t *at, size_t *size)
{
    hxq_path rest;
    uint32_t k;
    hxq_status s;
    if (!p->nstar)
        return hxq__cbor_find(doc, n, p, at, size);
    k = star_seg(p) + 1;
    memset(&rest, 0, sizeof rest);
    rest.nseg = p->nseg - k;
    rest.seg = p->seg + k;
    s = hxq__cbor_find(doc + q->el_at, q->el_n, &rest, at, size);
    if (s == HXQ_OK)
        *at += q->el_at;
    return s;
}

/* What part of the index's entry being computed from is k, a path (or
 * npath + a node)? COV_NONE: none, or a document is computed from. */
static uint8_t cov_part(const hxq_query *q, uint32_t k)
{
    return q->cov ? q->cov[k] : COV_NONE;
}

/* The value of the entry's part m: HXQ_NOT_FOUND if missing. */
static hxq_status cov_value(const hxq_query *q, uint8_t m, const uint8_t **item, size_t *n)
{
    if (m >= HXQ_IX_PATHS || !q->cv[m].n)
        return HXQ_NOT_FOUND;
    *item = q->cv[m].v;
    *n = q->cv[m].n;
    return HXQ_OK;
}

/* The value at q's path pi, in the document or from the entry. */
static hxq_status path_value(const hxq_query *q, uint32_t pi, const uint8_t *doc, size_t n,
                             const uint8_t **item, size_t *size)
{
    size_t at;
    hxq_status s;
    if (q->cov)
        return cov_value(q, q->cov[pi], item, size);
    s = q_find(q, doc, n, q->path[pi], &at, size);
    if (s == HXQ_OK)
        *item = doc + at;
    return s;
}

static hxq_status xeval(const hxq_query *q, uint32_t i, const uint8_t *doc, size_t n,
                       const uint8_t *row, xv *out);

/* A function's value. */
static hxq_status xfn(const hxq_query *q, const qnode *nd, const uint8_t *doc, size_t n,
                      const uint8_t *row, xv *out)
{
    uint8_t tmp[9];
    size_t tn;
    xv a;
    hxq_chead h;
    const uint8_t *p;
    hxq_status s;
    uint32_t k;
    out->where = XV_MISSING;
    if (nd->op == HXQ_FN_COALESCE) {
        for (k = 0; k < nd->n; k++) {
            s = xeval(q, q->kid[nd->a + k], doc, n, row, out);
            if (s != HXQ_OK || out->where != XV_MISSING)
                return s;
        }
        return HXQ_OK;
    }
    s = xeval(q, q->kid[nd->a], doc, n, row, &a);
    if (s != HXQ_OK || a.where == XV_MISSING)
        return s;
    p = xv_ptr(q, &a);
    if (nd->op <= HXQ_FN_TRUNC)
        return hxq__num_round(nd->op, p, a.n, tmp, &tn) ? HXQ_OK : xs_put(q, tmp, tn, out);
    if (hxq__cbor_head(p, a.n, &h) != HXQ_OK)
        return HXQ_E_INVALID;
    if (nd->op == HXQ_FN_LENGTH) {
        uint64_t len = h.arg, j;
        if (h.major == 3)
            for (j = 0, len = 0; j < h.arg; j++)
                len += (p[h.len + j] & 0xC0) != 0x80; /* code points */
        else if (h.major != 2 && h.major != 4 && h.major != 5)
            return HXQ_OK;
        return xs_put(q, tmp, put_uint(tmp, len), out);
    }
    if (h.major != 3) /* lower, upper: text */
        return HXQ_OK;
    {
        hxq_buf *xs = (hxq_buf *)&q->xs;
        size_t total = h.len + (size_t)h.arg, j;
        uint8_t *d;
        if (hxq__buf_reserve(xs, total) != 0) {
            xs->nomem = 0;
            return HXQ_E_NOMEM;
        }
        p = xv_ptr(q, &a); /* (the scratch may have moved) */
        d = xs->p + xs->n;
        memcpy(d, p, total);
        for (j = h.len; j < total; j++) {
            if (nd->op == HXQ_FN_LOWER && d[j] >= 'A' && d[j] <= 'Z')
                d[j] = (uint8_t)(d[j] + 32);
            else if (nd->op == HXQ_FN_UPPER && d[j] >= 'a' && d[j] <= 'z')
                d[j] = (uint8_t)(d[j] - 32);
        }
        out->where = XV_XS;
        out->off = xs->n;
        out->n = total;
        xs->n += total;
        return HXQ_OK;
    }
}

/* The value of expression node i on doc[0..n) (NULL: no document, for an
 * expression of operands alone), or with row on that row's data (paths
 * name its fields, aggregates are their columns). HXQ_E_INVALID if doc is
 * malformed. */
static hxq_status xeval(const hxq_query *q, uint32_t i, const uint8_t *doc, size_t n,
                       const uint8_t *row, xv *out)
{
    const qnode *nd = &q->node[i];
    uint8_t tmp[9];
    size_t tn;
    xv a, b;
    hxq_status s;
    uint8_t m = row ? COV_NONE : cov_part(q, q->npath + i);
    out->where = XV_MISSING;
    if (m != COV_NONE) { /* the index is on this expression */
        if (cov_value(q, m, &out->p, &out->n) == HXQ_OK)
            out->where = XV_AT;
        return HXQ_OK;
    }
    switch (nd->kind) {
    case N_XPATH:
        if (row) {
            uint32_t il;
            row_field(row, row_col(q, q->path[nd->path], 0), &out->p, &il);
            out->n = il;
            out->where = out->p ? XV_AT : XV_MISSING;
            return HXQ_OK;
        }
        if (!doc && !q->cov)
            return HXQ_OK;
        s = path_value(q, nd->path, doc, n, &out->p, &out->n);
        if (s == HXQ_NOT_FOUND)
            return HXQ_OK;
        if (s != HXQ_OK)
            return s;
        out->where = XV_AT;
        return HXQ_OK;
    case N_XVAL:
        operand(q, nd->a, &out->p, &out->n);
        out->where = XV_AT;
        return HXQ_OK;
    case N_XNEG:
        s = xeval(q, nd->a, doc, n, row, &a);
        if (s != HXQ_OK || a.where == XV_MISSING)
            return s;
        if (hxq__num_neg(xv_ptr(q, &a), a.n, tmp, &tn))
            return HXQ_OK;
        return xs_put(q, tmp, tn, out);
    case N_XARITH:
        s = xeval(q, nd->a, doc, n, row, &a);
        if (s != HXQ_OK || a.where == XV_MISSING)
            return s;
        s = xeval(q, nd->x, doc, n, row, &b);
        if (s != HXQ_OK || b.where == XV_MISSING)
            return s;
        if (hxq__num_arith(nd->op, xv_ptr(q, &a), a.n, xv_ptr(q, &b), b.n, tmp, &tn))
            return HXQ_OK;
        return xs_put(q, tmp, tn, out);
    case N_XAGG:
        if (row) {
            uint32_t il;
            row_field(row, q->ngrp + nd->path, &out->p, &il);
            out->n = il;
            out->where = out->p ? XV_AT : XV_MISSING;
        }
        return HXQ_OK;
    default: /* N_XFN */
        return xfn(q, nd, doc, n, row, out);
    }
}

typedef struct cmpat
{
    uint8_t op;
    const uint8_t *o; /* the other side */
    size_t on;
    const uint8_t *doc;
} cmpat;

static int cmp_each(void *ctx, size_t at, size_t size)
{
    const cmpat *c = (const cmpat *)ctx;
    return cmp_holds(c->op, c->doc + at, size, c->o, c->on);
}

/* A comparison of two expressions (!= taken as =): *out. */
static hxq_status cmpx(const hxq_query *q, const qnode *nd, const uint8_t *doc, size_t n,
                       const uint8_t *row, int *out)
{
    xv a, b;
    hxq_status s;
    *out = 0;
    s = xeval(q, nd->x, doc, n, row, &b);
    if (s != HXQ_OK || b.where == XV_MISSING)
        return s;
    if ((q->node[nd->a].flags & XF_STAR) && !row) { /* any value the path reaches */
        cmpat c;
        c.op = nd->op;
        c.o = xv_ptr(q, &b);
        c.on = b.n;
        c.doc = doc;
        return hxq__cbor_each(doc, n, q->path[q->node[nd->a].path], cmp_each, &c, out);
    }
    s = xeval(q, nd->a, doc, n, row, &a);
    if (s != HXQ_OK || a.where == XV_MISSING)
        return s;
    *out = cmp_holds(nd->op, xv_ptr(q, &a), a.n, xv_ptr(q, &b), b.n);
    return HXQ_OK;
}

typedef struct anyat
{
    const hxq_query *q;
    const qnode *nd;
    const uint8_t *doc;
} anyat;

static int any_holds(void *ctx, size_t at, size_t size)
{
    const anyat *a = (const anyat *)ctx;
    return leaf_holds(a->q, a->nd, a->doc + at, size);
}

static hxq_status eval(const hxq_query *q, uint32_t i, const uint8_t *doc, size_t n,
                       const uint8_t *row, int *out);

/* Does the element p[0..n) satisfy node i, whose paths start at it? What
 * it computes in the scratch goes again. */
static hxq_status elem_holds(const hxq_query *q, uint32_t i, const uint8_t *p, size_t n,
                             int *out)
{
    size_t mark = q->xs.n;
    hxq_status s = eval(q, i, p, n, NULL, out);
    ((hxq_buf *)&q->xs)->n = mark;
    return s;
}

typedef struct elemat
{
    const hxq_query *q;
    uint32_t i; /* the condition on an element */
    const uint8_t *doc;
    hxq_status s;
} elemat;

/* The value at `at`: an array with an element that satisfies the node? */
static int some_elem(void *ctx, size_t at, size_t size)
{
    elemat *e = (elemat *)ctx;
    const uint8_t *p = e->doc + at;
    hxq_chead h;
    uint64_t j;
    size_t o, k;
    int r;
    if (hxq__cbor_head(p, size, &h) != HXQ_OK) {
        e->s = HXQ_E_INVALID;
        return 1;
    }
    if (h.major != 4)
        return 0;
    for (j = 0, o = h.len; j < h.arg; j++, o += k) {
        e->s = hxq__cbor_size(p + o, size - o, HXQ_DOC_MAX_DEPTH, &k);
        if (e->s == HXQ_OK)
            e->s = elem_holds(e->q, e->i, p + o, k, &r);
        if (e->s != HXQ_OK || r)
            return 1;
    }
    return 0;
}

/* Does doc[0..n) satisfy node i? HXQ_E_INVALID if it is malformed. With
 * row (having), the values are that row's fields, which the paths name. A
 * path with [*] reaches several values: a leaf holds when one of them
 * satisfies it (!=: when none equals its value). */
static hxq_status eval(const hxq_query *q, uint32_t i, const uint8_t *doc,
                       size_t n, const uint8_t *row, int *out)
{
    const qnode *nd = &q->node[i];
    const uint8_t *f = NULL;
    size_t size = 0;
    hxq_status s;
    uint32_t k;
    int r, ne;

    if (!row && cov_part(q, q->npath + i) == COV_TRUE) {
        *out = 1; /* the index's own condition: it has no entry otherwise */
        return HXQ_OK;
    }
    switch (nd->kind) {
    case N_AND:
    case N_OR: {
        int stop = nd->kind == N_OR; /* the result that settles it */
        for (;;) {
            for (k = 0; k < nd->n; k++) {
                s = eval(q, q->kid[nd->a + k], doc, n, row, &r);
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
        s = eval(q, nd->a, doc, n, row, &r);
        *out = !r;
        return s;
    case N_CMPX:
        s = cmpx(q, nd, doc, n, row, &r);
        *out = nd->op == HXQ_NE ? !r : r;
        return s;
    case N_CMPV: {
        xv a;
        const uint8_t *o;
        size_t on;
        s = val_missing(q, nd->a) ? HXQ_OK : xeval(q, nd->x, doc, n, row, &a);
        if (s != HXQ_OK)
            return s;
        r = 0;
        if (!val_missing(q, nd->a) && a.where != XV_MISSING) {
            operand(q, nd->a, &o, &on);
            r = cmp_holds(nd->op, xv_ptr(q, &a), a.n, o, on);
        }
        *out = nd->op == HXQ_NE ? !r : r;
        return HXQ_OK;
    }
    case N_INX: {
        xv a;
        s = xeval(q, nd->x, doc, n, row, &a);
        *out = s == HXQ_OK && a.where != XV_MISSING &&
               in_holds(q, nd->a, nd->n, xv_ptr(q, &a), a.n);
        return s;
    }
    case N_ELEM: {
        elemat e;
        e.q = q;
        e.i = nd->a;
        e.doc = doc;
        e.s = HXQ_OK;
        s = hxq__cbor_each(doc, n, q->path[nd->path], some_elem, &e, out);
        return s != HXQ_OK ? s : e.s;
    }
    default:
        break;
    }
    ne = nd->kind == N_CMP && nd->op == HXQ_NE;
    if (row) {
        uint32_t il;
        row_field(row, row_col(q, q->path[nd->path], 0), &f, &il);
        s = f ? HXQ_OK : HXQ_NOT_FOUND;
        size = il;
    } else if (q->path[nd->path]->nstar) {
        anyat a;
        a.q = q;
        a.nd = nd;
        a.doc = doc;
        s = hxq__cbor_each(doc, n, q->path[nd->path], any_holds, &a, &r);
        *out = ne ? !r : r;
        return s;
    } else {
        s = path_value(q, nd->path, doc, n, &f, &size);
    }
    if (s == HXQ_NOT_FOUND) {
        *out = ne;
        return HXQ_OK;
    }
    if (s != HXQ_OK)
        return s;
    r = leaf_holds(q, nd, f, size);
    *out = ne ? !r : r;
    return HXQ_OK;
}

hxq_status hxq__query_act_values(hxq_query *q, const uint8_t *doc, size_t n, hxq_buf *vals)
{
    uint32_t i;
    q->xs.n = 0;
    vals->n = 0;
    for (i = 0; i < q->nact; i++) {
        qact *a = &q->act[i];
        xv v;
        hxq_status s;
        a->len = MISSING;
        if (a->expr < 0)
            continue;
        s = xeval(q, (uint32_t)a->expr, doc, n, NULL, &v);
        if (s == HXQ_OK && v.where != XV_MISSING) {
            a->off = vals->n;
            s = hxq__cbor_canon(q->mem, xv_ptr(q, &v), v.n, HXQ_DOC_MAX_DEPTH, vals, NULL);
            a->len = vals->n - a->off;
        }
        if (s != HXQ_OK)
            return s == HXQ_E_INVALID ? HXQ_E_CORRUPT : s;
    }
    return HXQ_OK;
}

hxq_status hxq__query_elem(hxq_query *q, int32_t cond, const uint8_t *p, size_t n, int *out)
{
    hxq_status s;
    q->xs.n = 0;
    s = elem_holds(q, (uint32_t)cond, p, n, out);
    return s == HXQ_E_INVALID ? HXQ_E_CORRUPT : s;
}

static hxq_status matches(const hxq_query *q, const uint8_t *doc, size_t n, int *m)
{
    hxq_status s;
    if (!q || q->root < 0) {
        *m = 1;
        return HXQ_OK;
    }
    ((hxq_buf *)&q->xs)->n = 0;
    s = eval(q, (uint32_t)q->root, doc, n, NULL, m);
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
    if (a->idlen != b->idlen)
        return a->idlen < b->idlen ? -1 : 1;
    return a->el < b->el ? -1 : a->el > b->el; /* (lines of one document) */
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
    ((hxq_buf *)&q->xs)->n = 0;
    for (k = 0; k < q->nord; k++) {
        hxq_status s;
        if (q->ord[k].expr >= 0) { /* computed: copied to the scratch */
            xv v;
            s = xeval(q, (uint32_t)q->ord[k].expr, doc, n, NULL, &v);
            if (s == HXQ_OK && v.where == XV_AT)
                s = xs_put(q, v.p, v.n, &v);
            if (s == HXQ_OK && v.where == XV_MISSING)
                s = HXQ_NOT_FOUND;
            if (s == HXQ_OK) {
                c->kat[2 * k] = v.off;
                c->kat[2 * k + 1] = v.n;
            }
        } else {
            s = q_find(q, doc, n, q->path[q->ord[k].path], &c->kat[2 * k], &c->kat[2 * k + 1]);
        }
        if (s == HXQ_E_NOMEM)
            return s;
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
    e->el = c->el;
    p = ENTRY_DATA(e);
    at = 0;
    for (k = 0; k < q->nord; k++) {
        size_t sz = c->kat[2 * k + 1];
        uint32_t l = sz == (size_t)-1 ? MISSING : (uint32_t)sz;
        memcpy(p + at, &l, 4);
        at += 4;
        if (l != MISSING) {
            memcpy(p + at, (q->ord[k].expr >= 0 ? q->xs.p : doc) + c->kat[2 * k], sz);
            at += sz;
        }
    }
    e->idoff = (uint32_t)at;
    memcpy(p + at, id, idlen);
    *out = e;
    return HXQ_OK;
}

/* ---- an index's own query (12.0) ---------------------------------------------------------- */

int hxq__query_part_ok(const hxq_query *q, int32_t node)
{
    const qnode *nd = &q->node[node];
    return nd->kind != N_XPATH &&
           (nd->flags & (XF_PATHS | XF_STAR | XF_AGG | XF_ELEM | XF_LINE)) == XF_PATHS;
}

hxq_status hxq__query_holds(hxq_query *q, const uint8_t *doc, size_t n, int *holds)
{
    q->xs.n = 0;
    return eval(q, (uint32_t)q->root, doc, n, NULL, holds);
}

hxq_status hxq__query_key(hxq_query *q, int32_t node, const uint8_t *doc, size_t n,
                          uint8_t k[HXQ_IKEY])
{
    xv v;
    hxq_status s;
    q->xs.n = 0;
    s = xeval(q, (uint32_t)node, doc, n, NULL, &v);
    if (s == HXQ_OK)
        hxq__ikey_item(v.where == XV_MISSING ? NULL : xv_ptr(q, &v), k);
    return s;
}

hxq_status hxq__query_canon(hxq_query *q, int32_t node, const uint8_t *doc, size_t n,
                            hxq_buf *b)
{
    xv v;
    hxq_status s;
    q->xs.n = 0;
    s = xeval(q, (uint32_t)node, doc, n, NULL, &v);
    if (s != HXQ_OK)
        return s;
    if (v.where == XV_MISSING)
        return HXQ_NOT_FOUND;
    return hxq__cbor_canon_value(q->mem, xv_ptr(q, &v), v.n, b);
}

hxq_status hxq__query_same(hxq_query *q, int32_t node, const uint8_t *a, size_t an,
                           const uint8_t *b, size_t bn, int *same)
{
    xv va, vb;
    hxq_status s;
    *same = 0;
    q->xs.n = 0;
    s = xeval(q, (uint32_t)node, a, an, NULL, &va);
    if (s == HXQ_OK)
        s = xeval(q, (uint32_t)node, b, bn, NULL, &vb);
    if (s == HXQ_OK && va.where != XV_MISSING && vb.where != XV_MISSING)
        *same = hxq__cbor_cmp(xv_ptr(q, &va), va.n, xv_ptr(q, &vb), vb.n) == 0;
    return s;
}

/* Operands i of a and j of b: equal, in one encoding (or both computed
 * missing)? */
static int same_val(const hxq_query *a, uint32_t i, const hxq_query *b, uint32_t j)
{
    const uint8_t *p, *o;
    size_t pn, on;
    if (val_missing(a, i) || val_missing(b, j))
        return val_missing(a, i) && val_missing(b, j);
    operand(a, i, &p, &pn);
    operand(b, j, &o, &on);
    return pn == on && memcmp(p, o, pn) == 0;
}

static int same_vals(const hxq_query *a, uint32_t i, const hxq_query *b, uint32_t j, uint32_t n)
{
    uint32_t k;
    for (k = 0; k < n; k++)
        if (!same_val(a, i + k, b, j + k))
            return 0;
    return 1;
}

int hxq__query_same_expr(const hxq_query *a, int32_t i, const hxq_query *b, int32_t j)
{
    const qnode *x = &a->node[i], *y = &b->node[j];
    uint32_t k;
    if (x->kind != y->kind || x->op != y->op)
        return 0;
    switch (x->kind) {
    case N_XPATH:
        return a->path[x->path]->elem == b->path[y->path]->elem &&
               hxq__path_eq(a->path[x->path], b->path[y->path]);
    case N_XVAL:
        return same_val(a, x->a, b, y->a);
    case N_XNEG:
        return hxq__query_same_expr(a, (int32_t)x->a, b, (int32_t)y->a);
    case N_XARITH:
        return hxq__query_same_expr(a, (int32_t)x->a, b, (int32_t)y->a) &&
               hxq__query_same_expr(a, (int32_t)x->x, b, (int32_t)y->x);
    case N_XFN:
        if (x->n != y->n)
            return 0;
        for (k = 0; k < x->n; k++)
            if (!hxq__query_same_expr(a, (int32_t)a->kid[x->a + k], b,
                                      (int32_t)b->kid[y->a + k]))
                return 0;
        return 1;
    default:
        return 0; /* (an aggregate: never an index's) */
    }
}

/* Conditions i of a and j of b, written the same? */
static int same_cond(const hxq_query *a, uint32_t i, const hxq_query *b, uint32_t j)
{
    const qnode *x = &a->node[i], *y = &b->node[j];
    uint32_t k;
    if (x->kind != y->kind || x->op != y->op || x->n != y->n)
        return 0;
    switch (x->kind) {
    case N_AND:
    case N_OR:
        for (k = 0; k < x->n; k++)
            if (!same_cond(a, a->kid[x->a + k], b, b->kid[y->a + k]))
                return 0;
        if (x->prev < 0 || y->prev < 0)
            return x->prev < 0 && y->prev < 0;
        return same_cond(a, (uint32_t)x->prev, b, (uint32_t)y->prev);
    case N_NOT:
        return same_cond(a, x->a, b, y->a);
    case N_CMPX:
        return hxq__query_same_expr(a, (int32_t)x->a, b, (int32_t)y->a) &&
               hxq__query_same_expr(a, (int32_t)x->x, b, (int32_t)y->x);
    case N_CMPV:
    case N_INX:
        return hxq__query_same_expr(a, (int32_t)x->x, b, (int32_t)y->x) &&
               same_vals(a, x->a, b, y->a, x->n);
    case N_ELEM:
        return a->path[x->path]->elem == b->path[y->path]->elem &&
               hxq__path_eq(a->path[x->path], b->path[y->path]) && same_cond(a, x->a, b, y->a);
    default: /* N_CMP, N_IN, N_EXISTS */
        return a->path[x->path]->elem == b->path[y->path]->elem &&
               hxq__path_eq(a->path[x->path], b->path[y->path]) &&
               same_vals(a, x->a, b, y->a, x->n);
    }
}

int hxq__query_same_where(const hxq_query *a, const hxq_query *b)
{
    return same_cond(a, (uint32_t)a->root, b, (uint32_t)b->root);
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
 *   AGG      an aggregate query, one of (AP_*):
 *            ALL    every match goes into its group when the cursor opens;
 *                   the rows are made and sorted then;
 *            ENDS   min or max alone: the index of its path read from that
 *                   end, a run of equal keys at a time, until a run holds
 *                   a match (every later one holds greater values);
 *            ROWS   grouped by the index's path: a run of equal keys at a
 *                   time (its values differ from every other run's, and
 *                   come in order), so one run's groups are in memory and
 *                   its rows are the next ones;
 *            COUNT  count(*) of every document, with no clock to hide any:
 *                   the collection's count, nothing read;
 *            DISTINCT  count(distinct p) alone: the index of p, a run of
 *                   equal keys at a time (runs hold disjoint values), each
 *                   run's values in a set of their own, counted and freed.
 */
enum { SRC_SCAN, SRC_INDEX };
enum { M_STREAM, M_SORTED, M_GROUPED, M_AGG };
enum { AP_ALL, AP_ENDS, AP_ROWS, AP_COUNT, AP_DISTINCT };


/* Keys of the cursor's index (its width), and runs of its first paths. */
static int key_cmp(const hxq_cursor *c, const uint8_t *a, const uint8_t *b)
{
    return memcmp(a, b, c->kw);
}

static int run_eq(const hxq_cursor *c, const uint8_t *a, const uint8_t *b)
{
    return memcmp(a, b, c->rw) == 0;
}

/* Sort ranges by their low keys and drop repeats (equal low keys have
 * equal high keys here). Insertion sort: in lists are short. */
static uint32_t sort_keys(const hxq_cursor *c, irange *r, uint32_t n)
{
    uint32_t i, j, out = 0;
    for (i = 1; i < n; i++) {
        irange t = r[i];
        for (j = i; j > 0 && key_cmp(c, r[j - 1].lo, t.lo) > 0; j--)
            r[j] = r[j - 1];
        r[j] = t;
    }
    for (i = 0; i < n; i++)
        if (out == 0 || key_cmp(c, r[out - 1].lo, r[i].lo) != 0)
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

static size_t cov_size(const hxq_query *q)
{
    return (size_t)q->npath + q->nnode + 1;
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
    if (c->col)
        hxq__free(mem, c->col, (size_t)c->q->nord * sizeof *c->col);
    if (c->r)
        hxq__free(mem, c->r, (size_t)c->cr * sizeof *c->r);
    if (c->seen)
        hxq__free(mem, c->seen, c->cseen * sizeof *c->seen);
    if (c->cov)
        hxq__free(mem, c->cov, cov_size(c->q));
    hxq__buf_free(&c->val);
    hxq__buf_free(&c->row);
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
        if (k && (c->rev ? key_cmp(c, k, r->lo) >= 0 : key_cmp(c, k, r->hi) <= 0))
            return k;
        c->at.ri++;
        c->at.in_range = 0;
    }
    return NULL;
}

/* A multikey index's documents read: is off among them? (Offsets are
 * never 0: a record is after the header.) */
static size_t seen_slot(const hxq_cursor *c, uint64_t off)
{
    size_t m = c->cseen - 1, i = (size_t)((off * 0x9E3779B97F4A7C15ull) >> 32) & m;
    while (c->seen[i] != 0 && c->seen[i] != off)
        i = (i + 1) & m;
    return i;
}

static int seen_has(const hxq_cursor *c, uint64_t off)
{
    return c->cseen && c->seen[seen_slot(c, off)] == off;
}

/* Add off (not there): HXQ_E_NOMEM, the set as it was, if it cannot grow. */
static hxq_status seen_add(hxq_cursor *c, uint64_t off)
{
    if (2 * (c->nseen + 1) > c->cseen) { /* at most half full */
        size_t ncap = c->cseen ? 2 * c->cseen : 64, i;
        uint64_t *old = c->seen, *ns;
        size_t ocap = c->cseen;
        if (ncap > (size_t)-1 / 2 / sizeof *ns)
            return HXQ_E_NOMEM;
        ns = (uint64_t *)hxq__alloc(c->d->mem, ncap * sizeof *ns);
        if (!ns)
            return HXQ_E_NOMEM;
        memset(ns, 0, ncap * sizeof *ns);
        c->seen = ns;
        c->cseen = ncap;
        for (i = 0; i < ocap; i++)
            if (old[i])
                c->seen[seen_slot(c, old[i])] = old[i];
        if (old)
            hxq__free(c->d->mem, old, ocap * sizeof *old);
    }
    c->seen[seen_slot(c, off)] = off;
    c->nseen++;
    return HXQ_OK;
}

/* Does the key k of a covering index's entry say every value the query asks
 * for? Then they are in c->cv. */
static int key_says(hxq_cursor *c, const uint8_t *k)
{
    uint32_t m;
    for (m = 0; c->cused >> m; m++)
        if ((c->cused >> m & 1) &&
            !hxq__ikey_value(k + (size_t)m * HXQ_IKEY, c->cv[m].v, &c->cv[m].n))
            return 0;
    return 1;
}

static void ix_advance(hxq_cursor *c)
{
    if (!c->rev)
        hxq__dix_next(c->ix, &c->at.p);
    else if (!hxq__dix_prev(c->ix, &c->at.p))
        c->at.exhausted = 1;
}

/* The next candidate: its id and document (c->val), or in a covered query an
 * index entry (c->fromkey: no document, and no id to use). HXQ_NOT_FOUND at the
 * end. If there is no memory to read it, the source stays on it. An index
 * entry of an expired document is passed over as *id NULL: no candidate. */
static hxq_status candidate(hxq_cursor *c, const uint8_t **id, uint32_t *idlen)
{
    const void *kp;
    uint32_t kl, vl;
    hxq_status s;
    while (c->src == SRC_INDEX) {
        uint64_t off;
        const uint8_t *ek = ix_peek(c, &off);
        if (!ek) {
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
        if (c->multi && seen_has(c, off)) { /* met again in a multikey index */
            hxq__dix_next(c->ix, &c->at.p); /* (never walked backwards) */
            continue;
        }
        c->fromkey = c->cov && key_says(c, ek);
        if (c->fromkey) {
            ix_advance(c);
            c->nkeys++;
            *id = c->key;
            *idlen = 0;
            return HXQ_OK;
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
        if (c->multi) {
            hxq_status a = seen_add(c, off);
            if (a != HXQ_OK)
                return a; /* (the source stays on it) */
        }
        c->val.n = vl;
        ix_advance(c);
        c->ndocs++;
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
        c->ndocs++;
        c->val.n = vl;
        *id = k + 3 + c->nlen;
        *idlen = kl - 3 - c->nlen;
        return HXQ_OK;
    }
}

/* The lines of the document c->val: its array's elements, none taken yet. */
static hxq_status lines_begin(hxq_cursor *c)
{
    size_t at, size;
    hxq_chead h;
    hxq_status s = hxq__cbor_find(c->val.p, c->val.n, &c->arr, &at, &size);
    c->li = c->ln = 0;
    if (s == HXQ_NOT_FOUND)
        return HXQ_OK;
    if (s != HXQ_OK || hxq__cbor_head(c->val.p + at, size, &h) != HXQ_OK)
        return HXQ_E_CORRUPT;
    if (h.major == 4) {
        c->ln = h.arg;
        c->lat = at + h.len;
    }
    return HXQ_OK;
}

/* What the query computes next is of the cursor's line. (Other cursors of
 * the query have theirs.) */
static void line_set(const hxq_cursor *c)
{
    hxq_query *q = c->q;
    q->el_at = c->el_at;
    q->el_n = c->el_n;
}

/* The next line, of an element that satisfies each(): HXQ_NOT_FOUND after
 * the last. Out of memory, the next call tries the same one. */
static hxq_status next_line(hxq_cursor *c)
{
    const hxq_query *q = c->q;
    while (c->li < c->ln) {
        size_t k;
        int m = 1;
        hxq_status s = hxq__cbor_size(c->val.p + c->lat, c->val.n - c->lat, HXQ_DOC_MAX_DEPTH,
                                      &k);
        if (s == HXQ_OK && q->each >= 0) {
            ((hxq_buf *)&q->xs)->n = 0;
            s = elem_holds(q, q->node[q->each].a, c->val.p + c->lat, k, &m);
        }
        if (s != HXQ_OK)
            return s == HXQ_E_INVALID ? HXQ_E_CORRUPT : s;
        c->el = c->li++;
        c->el_at = c->lat;
        c->el_n = k;
        c->lat += k;
        if (m) {
            line_set(c);
            return HXQ_OK;
        }
    }
    return HXQ_NOT_FOUND;
}

/* Back to line el of the document c->val, as when it was kept. */
static hxq_status line_again(hxq_cursor *c, uint64_t el)
{
    hxq_status s = lines_begin(c);
    size_t k;
    if (s != HXQ_OK)
        return s;
    for (;; c->li++, c->lat += k) {
        if (c->li >= c->ln ||
            hxq__cbor_size(c->val.p + c->lat, c->val.n - c->lat, HXQ_DOC_MAX_DEPTH, &k) !=
                HXQ_OK)
            return HXQ_E_CORRUPT;
        if (c->li == el)
            break;
    }
    c->el = el;
    c->el_at = c->lat;
    c->el_n = k;
    return HXQ_OK;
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
    if (c->unwind) { /* each of its lines */
        s = lines_begin(c);
        while (s == HXQ_OK && (s = next_line(c)) == HXQ_OK) {
            s = make_entry(c, id, idlen, c->val.p, c->val.n, &e);
            if (s == HXQ_OK)
                s = keep_entry(c, e, bounded, keep);
        }
        return s == HXQ_NOT_FOUND ? HXQ_OK : s;
    }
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
    uint8_t g[HXQ_IKEY_MAX];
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
    memcpy(g, k, c->rw);
    start = c->at;
    keep_count(c->skip, c->left, &bounded, &keep); /* left > 0: keep > 0 */
    while ((k = ix_peek(c, NULL)) != NULL && run_eq(c, k, g)) {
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

/* ---- aggregating ------------------------------------------------------------------------ */

/*
 * A group: its key (for each group path, [u32 len][canonical value], len
 * MISSING when the path is missing) and a state for each aggregate. A row:
 * the same fields, then each aggregate's result as [u32 len][CBOR].
 */
/* count(distinct p): the canonical values met, in an open-addressed set. */
typedef struct dval
{
    uint64_t hash;
    size_t n; /* the value's bytes follow */
} dval;
#define DVAL_DATA(v) ((uint8_t *)((v) + 1))

typedef struct dset
{
    dval **slot;
    size_t cap, count;
} dset;

typedef struct astate
{
    uint64_t count;   /* (count(distinct p): set.count) */
    dset set;
    hxq_xsum x;   /* sum, avg */
    uint8_t *v;   /* min, max: the canonical value (NULL: none yet) */
    size_t vn;
} astate;

typedef struct agroup
{
    size_t size;
    uint64_t hash;
    uint32_t klen;
    astate st[1]; /* q->nagg of them (at least one), then the key */
} agroup;

#define GROUP_KEY(q, g) ((uint8_t *)&(g)->st[(q)->nagg ? (q)->nagg : 1])

typedef struct aggs
{
    agroup **g;
    size_t ng, cg;
    uint32_t *slot; /* open addressing: group index + 1 (0: empty) */
    size_t cslot;
    hxq_buf key, tmp;
} aggs;

static uint64_t fnv(const uint8_t *p, size_t n)
{
    uint64_t h = 1469598103934665603ull;
    size_t i;
    for (i = 0; i < n; i++)
        h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

static void put32(hxq_buf *b, uint32_t v)
{
    hxq__buf_put(b, &v, 4);
}

static void dset_free(hxq_mem *mem, dset *s)
{
    size_t i;
    for (i = 0; i < s->cap; i++)
        if (s->slot[i])
            hxq__free(mem, s->slot[i], sizeof(dval) + s->slot[i]->n);
    hxq__free(mem, s->slot, s->cap * sizeof *s->slot);
    s->slot = NULL;
    s->cap = s->count = 0;
}

/* Value p[0..n) into the set (nothing if it is there). A failure leaves
 * the set's values as they were. */
static hxq_status dset_add(hxq_mem *mem, dset *s, const uint8_t *p, size_t n)
{
    uint64_t h = fnv(p, n);
    size_t i, mask;
    dval *v;
    if (s->cap) {
        mask = s->cap - 1;
        for (i = (size_t)h & mask; s->slot[i]; i = (i + 1) & mask)
            if (s->slot[i]->hash == h && s->slot[i]->n == n &&
                (n == 0 || memcmp(DVAL_DATA(s->slot[i]), p, n) == 0))
                return HXQ_OK;
    }
    if (2 * (s->count + 1) > s->cap) { /* half full at most */
        size_t nc = s->cap ? 2 * s->cap : 16, j;
        dval **ns;
        if (nc > (size_t)-1 / sizeof *ns)
            return HXQ_E_NOMEM;
        ns = (dval **)hxq__alloc(mem, nc * sizeof *ns);
        if (!ns)
            return HXQ_E_NOMEM;
        memset(ns, 0, nc * sizeof *ns);
        for (j = 0; j < s->cap; j++)
            if (s->slot[j]) {
                size_t at = (size_t)s->slot[j]->hash & (nc - 1);
                while (ns[at])
                    at = (at + 1) & (nc - 1);
                ns[at] = s->slot[j];
            }
        hxq__free(mem, s->slot, s->cap * sizeof *s->slot);
        s->slot = ns;
        s->cap = nc;
    }
    if (n > (size_t)-1 - sizeof *v)
        return HXQ_E_NOMEM;
    v = (dval *)hxq__alloc(mem, sizeof *v + n);
    if (!v)
        return HXQ_E_NOMEM;
    v->hash = h;
    v->n = n;
    if (n)
        memcpy(DVAL_DATA(v), p, n);
    mask = s->cap - 1;
    for (i = (size_t)h & mask; s->slot[i]; i = (i + 1) & mask)
        ;
    s->slot[i] = v;
    s->count++;
    return HXQ_OK;
}

static void aggs_free(hxq_cursor *c, aggs *a)
{
    hxq_mem *mem = c->d->mem;
    size_t i;
    uint32_t k;
    for (i = 0; i < a->ng; i++) {
        agroup *g = a->g[i];
        for (k = 0; k < c->q->nagg; k++) {
            dset_free(mem, &g->st[k].set);
            hxq__xsum_free(mem, &g->st[k].x);
            if (g->st[k].v)
                hxq__free(mem, g->st[k].v, g->st[k].vn);
        }
        hxq__free(mem, g, g->size);
    }
    hxq__free(mem, a->g, a->cg * sizeof *a->g);
    hxq__free(mem, a->slot, a->cslot * sizeof *a->slot);
    hxq__buf_free(&a->key);
    hxq__buf_free(&a->tmp);
}

/* The group whose key is a->key (made if new): *out. */
static hxq_status group_of(hxq_cursor *c, aggs *a, agroup **out)
{
    const hxq_query *q = c->q;
    uint64_t h = fnv(a->key.p, a->key.n);
    size_t i, mask, total;
    agroup *g;
    uint32_t k;
    if (a->cslot) {
        mask = a->cslot - 1;
        for (i = (size_t)h & mask; a->slot[i]; i = (i + 1) & mask) {
            g = a->g[a->slot[i] - 1];
            if (g->hash == h && g->klen == a->key.n &&
                (a->key.n == 0 || memcmp(GROUP_KEY(q, g), a->key.p, a->key.n) == 0)) {
                *out = g;
                return HXQ_OK;
            }
        }
    }
    if (a->ng >= 0xFFFFFFFEu)
        return HXQ_E_NOMEM;
    if (2 * (a->ng + 1) > a->cslot) { /* half full at most */
        size_t nc = a->cslot ? 2 * a->cslot : 64, j;
        uint32_t *ns;
        if (nc > (size_t)-1 / sizeof *ns)
            return HXQ_E_NOMEM;
        ns = (uint32_t *)hxq__alloc(c->d->mem, nc * sizeof *ns);
        if (!ns)
            return HXQ_E_NOMEM;
        memset(ns, 0, nc * sizeof *ns);
        for (j = 0; j < a->ng; j++) {
            size_t at = (size_t)a->g[j]->hash & (nc - 1);
            while (ns[at])
                at = (at + 1) & (nc - 1);
            ns[at] = (uint32_t)(j + 1);
        }
        hxq__free(c->d->mem, a->slot, a->cslot * sizeof *a->slot);
        a->slot = ns;
        a->cslot = nc;
    }
    if (a->ng == a->cg) {
        size_t nc = a->cg ? 2 * a->cg : 16;
        agroup **ng;
        if (nc > (size_t)-1 / sizeof *ng)
            return HXQ_E_NOMEM;
        ng = (agroup **)hxq__realloc(c->d->mem, a->g, a->cg * sizeof *ng, nc * sizeof *ng);
        if (!ng)
            return HXQ_E_NOMEM;
        a->g = ng;
        a->cg = nc;
    }
    total = sizeof(agroup) + (size_t)(q->nagg ? q->nagg - 1 : 0) * sizeof(astate) + a->key.n;
    g = (agroup *)hxq__alloc(c->d->mem, total);
    if (!g)
        return HXQ_E_NOMEM;
    memset(g, 0, total - a->key.n);
    g->size = total;
    g->hash = h;
    g->klen = (uint32_t)a->key.n;
    for (k = 0; k < q->nagg; k++)
        hxq__xsum_init(&g->st[k].x);
    if (a->key.n)
        memcpy(GROUP_KEY(q, g), a->key.p, a->key.n);
    mask = a->cslot - 1;
    for (i = (size_t)h & mask; a->slot[i]; i = (i + 1) & mask)
        ;
    a->g[a->ng++] = g;
    a->slot[i] = (uint32_t)a->ng;
    *out = g;
    return HXQ_OK;
}

/* A document's value for a group or an aggregate: at its path, or of its
 * expression (expr >= 0): *item, *size; HXQ_NOT_FOUND when missing. */
static hxq_status value_of(const hxq_query *q, const uint8_t *doc, size_t n, uint32_t path,
                           int32_t expr, const uint8_t **item, size_t *size)
{
    hxq_status s;
    if (expr >= 0) {
        xv v;
        s = xeval(q, (uint32_t)expr, doc, n, NULL, &v);
        if (s != HXQ_OK)
            return s == HXQ_E_INVALID ? HXQ_E_CORRUPT : s;
        if (v.where == XV_MISSING)
            return HXQ_NOT_FOUND;
        *item = xv_ptr(q, &v);
        *size = v.n;
        return HXQ_OK;
    }
    s = path_value(q, path, doc, n, item, size);
    return s == HXQ_OK || s == HXQ_NOT_FOUND ? s : HXQ_E_CORRUPT;
}

/* Into its group, the matching document c->val (or its line). */
static hxq_status aggregate(hxq_cursor *c, aggs *a)
{
    const hxq_query *q = c->q;
    const uint8_t *doc = c->val.p, *item = NULL;
    size_t n = c->val.n, size;
    agroup *g;
    uint32_t k;
    hxq_status s;
    a->key.n = 0;
    for (k = 0; k < q->ngrp; k++) {
        size_t lat;
        ((hxq_buf *)&q->xs)->n = 0;
        s = value_of(q, doc, n, q->grp[k].path, q->grp[k].expr, &item, &size);
        if (s == HXQ_NOT_FOUND) {
            put32(&a->key, MISSING);
            continue;
        }
        if (s != HXQ_OK)
            return s;
        lat = a->key.n;
        put32(&a->key, 0);
        if (a->key.nomem)
            break;
        s = hxq__cbor_canon_value(c->d->mem, item, size, &a->key);
        if (s != HXQ_OK)
            return s;
        {
            uint32_t l = (uint32_t)(a->key.n - lat - 4);
            memcpy(a->key.p + lat, &l, 4);
        }
    }
    if (a->key.nomem) {
        a->key.nomem = 0;
        return HXQ_E_NOMEM;
    }
    s = group_of(c, a, &g);
    if (s != HXQ_OK)
        return s;
    for (k = 0; k < q->nagg; k++) {
        const qagg *ag = &q->agg[k];
        astate *st = &g->st[k];
        if (ag->path == NO_PATH && ag->expr < 0) {
            st->count++;
            continue;
        }
        ((hxq_buf *)&q->xs)->n = 0;
        s = value_of(q, doc, n, ag->path, ag->expr, &item, &size);
        if (s == HXQ_NOT_FOUND)
            continue;
        if (s != HXQ_OK)
            return s;
        switch (ag->kind) {
        case HXQ_AGG_COUNT:
            st->count++;
            break;
        case HXQ_AGG_COUNT_DISTINCT:
            a->tmp.n = 0;
            s = hxq__cbor_canon_value(c->d->mem, item, size, &a->tmp);
            if (s == HXQ_OK)
                s = dset_add(c->d->mem, &st->set, a->tmp.p, a->tmp.n);
            if (s != HXQ_OK)
                return s;
            st->count = st->set.count;
            break;
        case HXQ_AGG_SUM:
        case HXQ_AGG_AVG:
            s = hxq__xsum_add(c->d->mem, &st->x, item, size);
            if (s != HXQ_OK && s != HXQ_NOT_FOUND)
                return s == HXQ_E_INVALID ? HXQ_E_CORRUPT : s;
            break;
        default: {
            int cmp;
            uint8_t *nv;
            if (st->v) {
                cmp = hxq__cbor_cmp(item, size, st->v, st->vn);
                if (ag->kind == HXQ_AGG_MIN ? cmp >= 0 : cmp <= 0)
                    break;
            }
            a->tmp.n = 0;
            s = hxq__cbor_canon_value(c->d->mem, item, size, &a->tmp);
            if (s != HXQ_OK)
                return s;
            nv = (uint8_t *)hxq__alloc(c->d->mem, a->tmp.n);
            if (!nv)
                return HXQ_E_NOMEM;
            memcpy(nv, a->tmp.p, a->tmp.n);
            if (st->v)
                hxq__free(c->d->mem, st->v, st->vn);
            st->v = nv;
            st->vn = a->tmp.n;
            break;
        }
        }
    }
    return HXQ_OK;
}

/* An aggregate's result as CBOR, appended to b. */
static void agg_result(const qagg *ag, const astate *st, hxq_buf *b)
{
    int64_t si = 0;
    uint64_t ui = 0;
    double d = 0;
    uint8_t f[9];
    uint64_t u;
    int i;
    switch (ag->kind) {
    case HXQ_AGG_COUNT:
    case HXQ_AGG_COUNT_DISTINCT:
        hxq__cbor_put_head(b, 0, st->count);
        return;
    case HXQ_AGG_SUM:
        switch (hxq__xsum_result(&st->x, &si, &ui, &d)) {
        case 0:
            if (si < 0)
                hxq__cbor_put_head(b, 1, (uint64_t)(-(si + 1)));
            else
                hxq__cbor_put_head(b, 0, (uint64_t)si);
            return;
        case 1:
            hxq__cbor_put_head(b, 0, ui);
            return;
        default:
            break;
        }
        break;
    case HXQ_AGG_AVG:
        if (!st->x.n) {
            hxq__buf_byte(b, 0xF6);
            return;
        }
        d = hxq__xsum_mean(&st->x);
        break;
    default:
        if (st->v)
            hxq__buf_put(b, st->v, st->vn);
        else
            hxq__buf_byte(b, 0xF6);
        return;
    }
    memcpy(&u, &d, sizeof u);
    f[0] = 0xFB;
    for (i = 0; i < 8; i++)
        f[1 + i] = (uint8_t)(u >> (8 * (7 - i)));
    hxq__buf_put(b, f, 9);
}

/* The field at index col of a row's data: *item (NULL: missing) and *n. */
static void row_field(const uint8_t *p, uint32_t col, const uint8_t **item, uint32_t *n)
{
    uint32_t k, l;
    for (k = 0;; k++) {
        memcpy(&l, p, 4);
        p += 4;
        if (k == col) {
            *item = l == MISSING ? NULL : p;
            *n = l == MISSING ? 0 : l;
            return;
        }
        if (l != MISSING)
            p += l;
    }
}

static int field_cmp(const uint8_t *a, uint32_t an, const uint8_t *b, uint32_t bn)
{
    if (!a || !b)
        return a ? 1 : b ? -1 : 0; /* missing first */
    return hxq__cbor_cmp(a, an, b, bn);
}

/* Rows by the order keys, then by the group values. */
static int row_cmp(const hxq_cursor *c, const sentry *ra, const sentry *rb)
{
    const hxq_query *q = c->q;
    const uint8_t *a, *b;
    uint32_t an, bn, k;
    int r;
    for (k = 0; k < q->nord; k++) {
        row_field(ENTRY_DATA(ra), c->col[k], &a, &an);
        row_field(ENTRY_DATA(rb), c->col[k], &b, &bn);
        r = field_cmp(a, an, b, bn);
        if (q->ord[k].desc)
            r = -r;
        if (r)
            return r;
    }
    for (k = 0; k < q->ngrp; k++) {
        row_field(ENTRY_DATA(ra), k, &a, &an);
        row_field(ENTRY_DATA(rb), k, &b, &bn);
        r = field_cmp(a, an, b, bn);
        if (r)
            return r;
    }
    return 0;
}

static void row_sift(const hxq_cursor *c, sentry **e, size_t i, size_t n)
{
    for (;;) {
        size_t big = i, l = 2 * i + 1, r = l + 1;
        sentry *t;
        if (l < n && row_cmp(c, e[l], e[big]) > 0)
            big = l;
        if (r < n && row_cmp(c, e[r], e[big]) > 0)
            big = r;
        if (big == i)
            return;
        t = e[i];
        e[i] = e[big];
        e[big] = t;
        i = big;
    }
}

static void aggs_init(hxq_cursor *c, aggs *a)
{
    memset(a, 0, sizeof *a);
    hxq__buf_init(&a->key, c->d->mem);
    hxq__buf_init(&a->tmp, c->d->mem);
}

/* The candidate (if it matches) into its group. */
static hxq_status agg_take(hxq_cursor *c, aggs *a)
{
    int m;
    hxq_status s;
    if (c->fromkey) { /* the values are the entry's */
        c->q->cov = c->cov;
        c->q->cv = c->cv;
        s = matches(c->q, NULL, 0, &m);
        if (s == HXQ_OK && m)
            s = aggregate(c, a);
        c->q->cov = NULL;
        c->q->cv = NULL;
        return s;
    }
    s = matches(c->q, c->val.p, c->val.n, &m);
    if (s != HXQ_OK || !m)
        return s;
    if (!c->unwind)
        return aggregate(c, a);
    s = lines_begin(c);
    while (s == HXQ_OK && (s = next_line(c)) == HXQ_OK)
        s = aggregate(c, a);
    return s == HXQ_NOT_FOUND ? HXQ_OK : s;
}

/* Expression x of the row in a->tmp, appended to it as a column, in the
 * canonical form (a computed item never depends on encodings). */
static hxq_status row_value(hxq_cursor *c, aggs *a, uint32_t x)
{
    const hxq_query *q = c->q;
    hxq_buf *xs = (hxq_buf *)&q->xs;
    uint32_t l = MISSING;
    size_t lat;
    hxq_status s;
    xv v;
    xs->n = 0;
    s = xeval(q, x, NULL, 0, a->tmp.p, &v);
    if (s == HXQ_OK && v.where == XV_AT) /* (it may be in a->tmp, which moves) */
        s = xs_put(q, v.p, v.n, &v);
    if (s != HXQ_OK)
        return s == HXQ_E_INVALID ? HXQ_E_CORRUPT : s;
    lat = a->tmp.n;
    put32(&a->tmp, l);
    if (a->tmp.nomem)
        return HXQ_E_NOMEM;
    if (v.where == XV_MISSING)
        return HXQ_OK;
    s = hxq__cbor_canon_value(c->d->mem, xs->p + v.off, v.n, &a->tmp);
    if (s != HXQ_OK)
        return s;
    l = (uint32_t)(a->tmp.n - lat - 4);
    memcpy(a->tmp.p + lat, &l, 4);
    return HXQ_OK;
}

/* The groups' rows, sorted, in c->e[0..ne) (empty before). */
static hxq_status make_rows(hxq_cursor *c, aggs *a)
{
    const hxq_query *q = c->q;
    size_t i;
    uint32_t k;
    if (a->ng > c->ce) {
        sentry **ne;
        if (a->ng > (size_t)-1 / sizeof *ne)
            return HXQ_E_NOMEM;
        ne = (sentry **)hxq__realloc(c->d->mem, c->e, c->ce * sizeof *ne, a->ng * sizeof *ne);
        if (!ne)
            return HXQ_E_NOMEM;
        c->e = ne;
        c->ce = a->ng;
    }
    for (i = 0; i < a->ng; i++) {
        agroup *g = a->g[i];
        sentry *e;
        a->tmp.n = 0;
        hxq__buf_put(&a->tmp, GROUP_KEY(q, g), g->klen);
        for (k = 0; k < q->nagg; k++) {
            size_t lat = a->tmp.n;
            uint32_t l;
            put32(&a->tmp, 0);
            agg_result(&q->agg[k], &g->st[k], &a->tmp);
            l = (uint32_t)(a->tmp.n - lat - 4);
            if (!a->tmp.nomem)
                memcpy(a->tmp.p + lat, &l, 4);
        }
        if (a->tmp.nomem)
            return HXQ_E_NOMEM;
        {
            /* the computed items, then the order keys that are expressions,
             * each of the row so far */
            uint32_t f;
            hxq_status s;
            for (f = 0; f < q->nfld + q->nord; f++) {
                int32_t x = f < q->nfld ? q->fld[f].expr : q->ord[f - q->nfld].expr;
                if (x < 0)
                    continue;
                s = row_value(c, a, (uint32_t)x);
                if (s != HXQ_OK)
                    return s;
            }
        }
        if (q->hroot >= 0) { /* having: only the rows it holds for */
            int h;
            if (eval(q, (uint32_t)q->hroot, NULL, 0, a->tmp.p, &h) != HXQ_OK)
                return HXQ_E_CORRUPT;
            if (!h)
                continue;
        }
        e = (sentry *)hxq__alloc(c->d->mem, sizeof *e + a->tmp.n);
        if (!e)
            return HXQ_E_NOMEM;
        e->size = sizeof *e + a->tmp.n;
        e->idlen = 0;
        e->el = 0;
        e->idoff = (uint32_t)a->tmp.n;
        memcpy(ENTRY_DATA(e), a->tmp.p, a->tmp.n);
        c->e[c->ne++] = e;
    }
    /* in order (a heap sort: rows are distinct, so any sort gives one order) */
    for (i = c->ne / 2; i-- > 0;)
        row_sift(c, c->e, i, c->ne);
    for (i = c->ne; i > 1;) {
        sentry *t = c->e[0];
        i--;
        c->e[0] = c->e[i];
        c->e[i] = t;
        row_sift(c, c->e, 0, i);
    }
    return HXQ_OK;
}

/* AGG (but ROWS): run the whole query now; the rows in c->e[pos..end). */
static hxq_status agg_collect(hxq_cursor *c)
{
    const hxq_query *q = c->q;
    const uint8_t *id;
    uint32_t idlen, k;
    aggs a;
    hxq_status s;

    c->done = 1;
    aggs_init(c, &a);
    if (q->ngrp == 0) { /* one row, also over nothing */
        agroup *g;
        s = group_of(c, &a, &g);
        if (s != HXQ_OK)
            goto out;
    }
    if (c->aplan == AP_COUNT) {
        for (k = 0; k < q->nagg; k++)
            a.g[0]->st[k].count = c->total;
        s = HXQ_NOT_FOUND;
    } else if (c->aplan == AP_DISTINCT) {
        const uint8_t *key;
        uint8_t run[HXQ_IKEY_MAX];
        astate *st = &a.g[0]->st[0];
        uint64_t total = 0;
        s = HXQ_NOT_FOUND;
        while ((key = ix_peek(c, NULL)) != NULL) {
            memcpy(run, key, c->rw);
            while ((key = ix_peek(c, NULL)) != NULL && run_eq(c, key, run)) {
                s = candidate(c, &id, &idlen);
                if (s == HXQ_OK && id)
                    s = agg_take(c, &a);
                if (s != HXQ_OK)
                    goto out;
            }
            total += st->set.count; /* this run's values; the next run's differ */
            dset_free(c->d->mem, &st->set);
            s = HXQ_NOT_FOUND;
        }
        st->count = total;
    } else if (c->aplan == AP_ENDS) {
        const uint8_t *key;
        uint8_t run[HXQ_IKEY_MAX];
        s = HXQ_NOT_FOUND;
        while (!a.g[0]->st[0].v && (key = ix_peek(c, NULL)) != NULL) {
            memcpy(run, key, c->rw);
            while ((key = ix_peek(c, NULL)) != NULL && run_eq(c, key, run)) {
                s = candidate(c, &id, &idlen);
                if (s == HXQ_OK && id)
                    s = agg_take(c, &a);
                if (s != HXQ_OK)
                    goto out;
            }
            s = HXQ_NOT_FOUND;
        }
    } else {
        while ((s = candidate(c, &id, &idlen)) == HXQ_OK) {
            if (id)
                s = agg_take(c, &a);
            if (s != HXQ_OK)
                goto out;
        }
    }
    if (s != HXQ_NOT_FOUND)
        goto out;
    s = make_rows(c, &a);
    if (s != HXQ_OK)
        goto out;
    c->pos = q->offset < c->ne ? (size_t)q->offset : c->ne;
    c->end = c->ne;
    if (q->has_limit && q->limit < c->end - c->pos)
        c->end = c->pos + (size_t)q->limit;
out:
    aggs_free(c, &a);
    return s;
}

/* ROWS: the rows of the next run of equal keys, sorted, in c->e[pos..end),
 * past what is left to skip. A failure goes back to the run's start. */
static hxq_status next_rows(hxq_cursor *c)
{
    uint8_t run[HXQ_IKEY_MAX];
    const uint8_t *k, *id;
    uint32_t idlen;
    uint64_t n;
    ipos start;
    aggs a;
    hxq_status s = HXQ_OK;

    free_group(c);
    k = ix_peek(c, NULL);
    if (!k) {
        c->done = 1;
        return HXQ_OK;
    }
    memcpy(run, k, c->rw);
    start = c->at;
    aggs_init(c, &a);
    while (s == HXQ_OK && (k = ix_peek(c, NULL)) != NULL && run_eq(c, k, run)) {
        s = candidate(c, &id, &idlen);
        if (s == HXQ_OK && id)
            s = agg_take(c, &a);
    }
    if (s == HXQ_OK)
        s = make_rows(c, &a);
    aggs_free(c, &a);
    if (s != HXQ_OK) {
        free_group(c);
        c->at = start;
        return s;
    }
    n = c->skip < c->ne ? c->skip : c->ne;
    c->skip -= n;
    c->pos = (size_t)n;
    c->end = c->ne;
    if (c->left != UINT64_MAX && c->left < c->end - c->pos)
        c->end = c->pos + (size_t)c->left;
    return HXQ_OK;
}

/* AGG: the next row, as a canonical map of its fields. */
static hxq_status next_row(hxq_cursor *c, const void **id, uint32_t *idlen, const void **doc,
                           size_t *len)
{
    const hxq_query *q = c->q;
    const sentry *e;
    const uint8_t *item;
    uint32_t n, k, present = 0, nf = q->ngrp + q->nagg + ncomp(q), f = 0;
    hxq_buf t;
    hxq_status s;
    while (c->pos >= c->end) {
        if (c->aplan != AP_ROWS || c->done || c->left == 0)
            return HXQ_NOT_FOUND;
        s = next_rows(c);
        if (s != HXQ_OK)
            return s;
    }
    e = c->e[c->pos];
    for (k = 0; k < nf; k++) {
        row_field(ENTRY_DATA(e), k, &item, &n);
        present += item != NULL &&
                   !(k >= q->ngrp && k < q->ngrp + q->nagg && q->agg[k - q->ngrp].hidden);
    }
    hxq__buf_init(&t, c->d->mem);
    hxq__cbor_put_head(&t, 5, present);
    for (k = 0; k < nf; k++) {
        size_t off;
        uint32_t nl;
        if (k < q->ngrp) {
            group_name(q, k, &off, &nl);
        } else if (k < q->ngrp + q->nagg) {
            if (q->agg[k - q->ngrp].hidden)
                continue;
            off = q->agg[k - q->ngrp].name;
            nl = q->agg[k - q->ngrp].nlen;
        } else { /* the computed items, in order */
            while (q->fld[f].expr < 0)
                f++;
            off = q->fld[f].name;
            nl = q->fld[f++].nlen;
        }
        row_field(ENTRY_DATA(e), k, &item, &n);
        if (!item)
            continue;
        hxq__cbor_put_head(&t, 3, nl);
        hxq__buf_put(&t, q->names.p + off, nl);
        hxq__buf_put(&t, item, n);
    }
    c->val.n = 0;
    s = t.nomem ? HXQ_E_NOMEM
                : hxq__cbor_canon(c->d->mem, t.p, t.n, 2 * HXQ_DOC_MAX_DEPTH + 1, &c->val, NULL);
    hxq__buf_free(&t);
    if (s != HXQ_OK)
        return s == HXQ_E_INVALID ? HXQ_E_CORRUPT : s;
    c->pos++;
    if (c->aplan == AP_ROWS && c->left != UINT64_MAX)
        c->left--;
    if (id)
        *id = NULL;
    if (idlen)
        *idlen = 0;
    if (doc)
        *doc = c->val.p;
    if (len)
        *len = c->val.n;
    return HXQ_OK;
}

typedef int condfn(const hxq_query *q, const qnode *leaf, const qnode *el, void *ctx);

/* The conditions and-ed at the top of node nd, each passed to fn until it
 * returns nonzero: that. An any() is passed, then (el: it) the conditions
 * and-ed at the top of its own: all of one element. */
static int conds_of(const hxq_query *q, const qnode *nd, const qnode *el, condfn *fn, void *ctx)
{
    int single = nd->kind != N_AND, r;
    for (;;) {
        uint32_t j, cnt = single ? 1 : nd->n;
        for (j = 0; j < cnt; j++) {
            const qnode *leaf = single ? nd : &q->node[q->kid[nd->a + j]];
            if ((r = fn(q, leaf, el, ctx)) != 0)
                return r;
            if (leaf->kind == N_ELEM && !el && /* (one inside has two [*]: no index) */
                (r = conds_of(q, &q->node[leaf->a], leaf, fn, ctx)) != 0)
                return r;
        }
        if (single || nd->prev < 0)
            return 0;
        nd = &q->node[nd->prev];
    }
}

/* Those of q's filter, and of its each(p, f), which only a document that
 * any(p, f) holds for gives a line. */
static int each_cond(const hxq_query *q, condfn *fn, void *ctx)
{
    int r = q->root < 0 ? 0 : conds_of(q, &q->node[q->root], NULL, fn, ctx);
    return r || q->each < 0 ? r : conds_of(q, &q->node[q->each], NULL, fn, ctx);
}

/* Is p the path of leaf: its own, or in any(a, ...) a[*] and then its own? */
static int cond_path(const hxq_query *q, const qnode *leaf, const qnode *el, const hxq_path *p)
{
    const hxq_path *b = q->path[leaf->path], *a;
    if (!el)
        return hxq__path_eq(b, p);
    a = q->path[el->path];
    return p->nseg == a->nseg + 1 + b->nseg && p->seg[a->nseg].star &&
           hxq__segs_eq(a->seg, p->seg, a->nseg) &&
           hxq__segs_eq(b->seg, p->seg + a->nseg + 1, b->nseg);
}

/* A comparison of a path, or of an expression, with an operand (not one
 * computed missing). */
static int cmp_leaf(const hxq_query *q, const qnode *leaf)
{
    return (leaf->kind == N_CMP || leaf->kind == N_CMPV) && !val_missing(q, leaf->a);
}

static int in_leaf(const qnode *leaf)
{
    return leaf->kind == N_IN || leaf->kind == N_INX;
}

/* Is leaf (a comparison or an in) on index x's part m? */
static int on_part(const hxq_query *q, const qnode *leaf, const qnode *el, const hxq__cindex *x,
                   uint32_t m)
{
    int plain = leaf->kind == N_CMP || leaf->kind == N_IN;
    if (x->path[m])
        return plain && cond_path(q, leaf, el, x->path[m]);
    return !plain && !el && hxq__query_same_expr(q, (int32_t)leaf->x, x->q, x->node[m]);
}

/* Is a path (or, expr >= 0, an expression) of q's index x's part m? */
static int is_part(const hxq_query *q, uint32_t path, int32_t expr, const hxq__cindex *x,
                   uint32_t m)
{
    if (x->path[m])
        return expr < 0 && hxq__path_eq(q->path[path], x->path[m]);
    return expr >= 0 && hxq__query_same_expr(q, expr, x->q, x->node[m]);
}

static int is_range(const hxq_query *q, const qnode *leaf)
{
    return cmp_leaf(q, leaf) && leaf->op != HXQ_EQ && leaf->op != HXQ_NE;
}

static int is_eqin(const hxq_query *q, const qnode *leaf)
{
    return in_leaf(leaf) || (cmp_leaf(q, leaf) && leaf->op == HXQ_EQ);
}

/* Partial indexes: when does every document that satisfies q satisfy an
 * index's filter? When each condition and-ed at the top of the filter
 * follows from one and-ed at the top of q's. */

/* Does every value that o1 v1 holds for (= < <= > >=) satisfy o2 v2? */
static int cmp_implies(uint8_t o1, const uint8_t *v1, size_t n1, uint8_t o2, const uint8_t *v2,
                       size_t n2)
{
    int c;
    if (hxq__cbor_class(v1) != hxq__cbor_class(v2))
        return o2 == HXQ_NE; /* (it holds for values of v1's class only) */
    c = hxq__cbor_cmp(v1, n1, v2, n2);
    switch (o2) {
    case HXQ_EQ: return o1 == HXQ_EQ && c == 0;
    case HXQ_LT: return o1 == HXQ_LT ? c <= 0 : (o1 == HXQ_EQ || o1 == HXQ_LE) && c < 0;
    case HXQ_LE: return (o1 == HXQ_EQ || o1 == HXQ_LT || o1 == HXQ_LE) && c <= 0;
    case HXQ_GT: return o1 == HXQ_GT ? c >= 0 : (o1 == HXQ_EQ || o1 == HXQ_GE) && c > 0;
    case HXQ_GE: return (o1 == HXQ_EQ || o1 == HXQ_GT || o1 == HXQ_GE) && c >= 0;
    default: /* != */
        return o1 == HXQ_EQ   ? c != 0
               : o1 == HXQ_LT ? c <= 0
               : o1 == HXQ_LE ? c < 0
               : o1 == HXQ_GT ? c >= 0
                              : c > 0;
    }
}

/* Does every value that leaf l of q holds for satisfy leaf f of r (a
 * comparison or an in, of the same path or expression)? */
static int leaf_implies(const hxq_query *q, const qnode *l, const hxq_query *r, const qnode *f)
{
    uint32_t i, j, n = in_leaf(l) ? l->n : 1, m = in_leaf(f) ? f->n : 1;
    uint8_t o1 = in_leaf(l) ? HXQ_EQ : l->op, o2 = in_leaf(f) ? HXQ_EQ : f->op;
    for (i = 0; i < n; i++) { /* each value of l's satisfies one of f's */
        const uint8_t *v1, *v2;
        size_t n1, n2;
        operand(q, l->a + i, &v1, &n1);
        for (j = 0; j < m; j++) {
            operand(r, f->a + j, &v2, &n2);
            if (cmp_implies(o1, v1, n1, o2, v2, n2))
                break;
        }
        if (j == m)
            return 0;
    }
    return 1;
}

typedef struct impat
{
    const hxq_query *q; /* the query, and */
    const hxq_query *r; /* an index's own */
    const qnode *f;     /* a condition of its filter */
} impat;

/* Does q's condition leaf imply the filter's? */
static int implies(const hxq_query *q, const qnode *leaf, const qnode *el, void *ctx)
{
    const impat *m = (const impat *)ctx;
    const hxq_query *r = m->r;
    const qnode *f = m->f;
    if (el)
        return 0; /* (of an element, not of the document) */
    if (same_cond(q, (uint32_t)(leaf - q->node), r, (uint32_t)(f - r->node)))
        return 1;
    if (!in_leaf(leaf) && (!cmp_leaf(q, leaf) || leaf->op == HXQ_NE))
        return 0;
    if (f->kind == N_EXISTS)
        return (leaf->kind == N_CMP || leaf->kind == N_IN) &&
               hxq__path_eq(q->path[leaf->path], r->path[f->path]);
    if (!in_leaf(f) && !cmp_leaf(r, f))
        return 0;
    if (leaf->kind == N_CMP || leaf->kind == N_IN)
        return (f->kind == N_CMP || f->kind == N_IN) && !q->path[leaf->path]->nstar &&
               hxq__path_eq(q->path[leaf->path], r->path[f->path]) &&
               leaf_implies(q, leaf, r, f);
    return (f->kind == N_CMPV || f->kind == N_INX) &&
           hxq__query_same_expr(q, (int32_t)leaf->x, r, (int32_t)f->x) &&
           leaf_implies(q, leaf, r, f);
}

/* Is this condition of an index's filter not implied by any of q's? */
static int not_implied(const hxq_query *r, const qnode *f, const qnode *el, void *ctx)
{
    impat m;
    if (el)
        return 0; /* (inside an any(), which is a condition itself) */
    m.q = (const hxq_query *)ctx;
    m.r = r;
    m.f = f;
    return !conds_of(m.q, &m.q->node[m.q->root], NULL, implies, &m);
}

/* Does every document q asks for have entries in x? One of part of the
 * collection only if q asks for none outside it. */
static int implied(const hxq_query *q, const hxq__cindex *x)
{
    return !x->part ||
           (q->root >= 0 &&
            !conds_of(x->q, &x->q->node[x->q->root], NULL, not_implied, (void *)q));
}

/* May the plan of c use col's i-th index? A snapshot's cursor takes only one
 * built already (col is then the collection as it is now). */
static int usable(const hxq_cursor *c, const hxq__collection *col, uint32_t i)
{
    const hxq__cindex *x = &col->ix[i];
    return !(c->ds && !x->ix) && implied(c->q, x);
}

enum { COND_EQIN, COND_EQ, COND_RANGE };

typedef struct condat
{
    const hxq__cindex *x; /* conditions on its part m */
    uint32_t m;
    int kind;          /* COND_* */
    uint32_t n;        /* conditions seen */
    const qnode *found;
    uint32_t pos;      /* its place among the top-level conditions */
} condat;

static int find_cond(const hxq_query *q, const qnode *leaf, const qnode *el, void *ctx)
{
    condat *f = (condat *)ctx;
    int kind = f->kind == COND_EQIN ? is_eqin(q, leaf)
               : f->kind == COND_EQ ? cmp_leaf(q, leaf) && leaf->op == HXQ_EQ
                                    : is_range(q, leaf);
    f->n++;
    if (!kind || !on_part(q, leaf, el, f->x, f->m))
        return 0;
    f->found = leaf;
    f->pos = f->n - 1;
    return 1;
}

/* The first top-level condition of a kind (COND_*) on x's part m (NULL:
 * none), and its place among them. */
static const qnode *cond_on(const hxq_query *q, const hxq__cindex *x, uint32_t m, int kind,
                            uint32_t *pos)
{
    condat f;
    f.x = x;
    f.m = m;
    f.kind = kind;
    f.n = 0;
    f.found = NULL;
    f.pos = UINT32_MAX;
    each_cond(q, find_cond, &f);
    if (pos)
        *pos = f.pos;
    return f.found;
}

typedef struct rangeat
{
    const hxq__cindex *x;
    uint32_t m;       /* of its part m */
    uint8_t *lo, *hi; /* one path's keys, 16 bytes each */
    int empty, cls;
    int taken;         /* a [*] path: a range was, in any() el (NULL: none) */
    const qnode *el;
} rangeat;

/* A range on the path narrows [lo, hi]. On a path with [*] only the first
 * does: another may be met by another element (t[*] > 5 and t[*] < 3 by
 * [1, 10]), so no key need be in both. But with the first in an any(),
 * all of that any's do: they are of one element, which has one value
 * there (an index's path has one [*], the any's). */
static int narrow(const hxq_query *q, const qnode *leaf, const qnode *el, void *ctx)
{
    rangeat *ra = (rangeat *)ctx;
    const uint8_t *o;
    size_t on;
    uint8_t key[HXQ_IKEY];
    if (!is_range(q, leaf) || !on_part(q, leaf, el, ra->x, ra->m))
        return 0;
    if (ra->x->path[ra->m] && ra->x->path[ra->m]->nstar) {
        if (ra->taken && (!el || el != ra->el))
            return 0;
        ra->taken = 1;
        ra->el = el;
    }
    operand(q, leaf->a, &o, &on);
    hxq__ikey_item(o, key);
    if (ra->cls < 0) {
        ra->cls = key[0];
        memset(ra->lo + 1, 0x00, HXQ_IKEY - 1);
        memset(ra->hi + 1, 0xFF, HXQ_IKEY - 1);
        ra->lo[0] = ra->hi[0] = (uint8_t)ra->cls;
    } else if (ra->cls != key[0]) {
        ra->empty = 1; /* one value cannot be of two classes */
    }
    if ((leaf->op == HXQ_GT || leaf->op == HXQ_GE) && memcmp(key, ra->lo, HXQ_IKEY) > 0)
        memcpy(ra->lo, key, HXQ_IKEY);
    if ((leaf->op == HXQ_LT || leaf->op == HXQ_LE) && memcmp(key, ra->hi, HXQ_IKEY) < 0)
        memcpy(ra->hi, key, HXQ_IKEY);
    return 0;
}

/* The keys of x's part m the ranges on it allow (all and-ed; on a path with
 * [*], the first alone, or one any()'s), into lo and hi (16 bytes each): every key when
 * there is none. With skip_missing, not the missing values' (class 0). 0:
 * no key at all. */
static int path_keys(const hxq_query *q, const hxq__cindex *x, uint32_t m, int skip_missing,
                     uint8_t *lo, uint8_t *hi)
{
    rangeat ra;
    memset(lo, 0x00, HXQ_IKEY);
    memset(hi, 0xFF, HXQ_IKEY);
    ra.x = x;
    ra.m = m;
    ra.lo = lo;
    ra.hi = hi;
    ra.empty = 0;
    ra.cls = -1;
    ra.taken = 0;
    ra.el = NULL;
    each_cond(q, narrow, &ra);
    if (skip_missing && lo[0] == 0) {
        memset(lo, 0, HXQ_IKEY);
        lo[0] = 1;
    }
    return !ra.empty && memcmp(lo, hi, HXQ_IKEY) <= 0;
}

/*
 * A plan on one index: = or in on its first j paths (the first condition
 * of those on each), giving `combos` combinations of values; ranges on
 * path j (`range`); and whether its entries come in the order's first key
 * (`order`, that key being its path mo: its first, or with one
 * combination any of its first j + 1).
 */
#define MAX_COMBOS 256 /* combinations of in lists past the first path */

typedef struct ixplan
{
    uint32_t ix, j, mo;
    const qnode *eq[HXQ_IX_PATHS];
    uint64_t combos;
    int order, range, part;
    int cov;        /* covering: see "covered queries" */
    uint32_t np;
    uint32_t first; /* where its first condition is (UINT32_MAX: none) */
} ixplan;

static void ix_score(const hxq_query *q, const hxq__cindex *x, uint32_t nord, ixplan *p)
{
    uint32_t m, pos;
    p->j = 0;
    p->mo = x->np;
    p->combos = 1;
    p->order = p->range = p->cov = 0;
    p->part = x->part;
    p->np = x->np;
    p->first = UINT32_MAX;
    for (m = 0; m < x->np; m++) {
        const qnode *e = cond_on(q, x, m, COND_EQIN, &pos);
        uint64_t n;
        if (!e)
            break;
        n = in_leaf(e) ? e->n : 1;
        if (m > 0 && p->combos * n > MAX_COMBOS)
            break; /* (combos <= 256 here, n < 2^32: no overflow) */
        p->combos *= n;
        p->eq[m] = e;
        if (m == 0)
            p->first = pos;
        p->j++;
    }
    if (p->j < x->np && cond_on(q, x, p->j, COND_RANGE, &pos)) {
        p->range = 1;
        if (p->j == 0)
            p->first = pos;
    }
    if (nord && !x->multi) { /* (a multikey index gives no order) */
        for (m = 0; m < x->np; m++)
            if (is_part(q, q->ord[0].path, q->ord[0].expr, x, m))
                break;
        if (m == 0 || (m < x->np && m <= p->j && p->combos == 1)) {
            p->order = 1;
            p->mo = m;
        }
    }
}

/* Is plan a better than b? The longest prefix of = and in, then the
 * order, then ranges, then the first condition, then a covering one, then
 * one of part of the collection, then (covering, without a condition) the
 * one with the fewest parts, then the first declared:
 * for indexes of one path, = or in, then the order, then ranges, each on
 * the first condition's index. */
static int better(const ixplan *a, const ixplan *b)
{
    if (a->j != b->j)
        return a->j > b->j;
    if (a->order != b->order)
        return a->order;
    if (a->range != b->range)
        return a->range;
    if (a->first != b->first)
        return a->first < b->first;
    if (a->cov != b->cov)
        return a->cov;
    if (a->part != b->part)
        return a->part;
    if (a->cov && a->first == UINT32_MAX && a->np != b->np)
        return a->np < b->np;
    return a->ix < b->ix;
}

/* The ranges of plan p on index x: for each combination of the values of
 * its = and in (in key order), its paths' keys, then the ranges' part of
 * path j's, then every key of the paths after. */
static hxq_status make_ranges(hxq_cursor *c, const hxq__cindex *x, const ixplan *p,
                              int skip_missing)
{
    const hxq_query *q = c->q;
    uint8_t rlo[HXQ_IKEY], rhi[HXQ_IKEY];
    size_t w = (size_t)x->np * HXQ_IKEY, after = (size_t)(p->j + 1) * HXQ_IKEY;
    uint64_t t;
    uint32_t m;
    int some = 1;
    c->kw = w;
    c->rw = HXQ_IKEY;
    c->cr = p->combos ? (uint32_t)p->combos : 1;
    c->r = (irange *)hxq__alloc_array(c->d->mem, c->cr, sizeof *c->r);
    if (!c->r)
        return HXQ_E_NOMEM;
    if (p->j < x->np)
        some = path_keys(q, x, p->j, skip_missing, rlo, rhi);
    for (t = 0; t < p->combos; t++) {
        irange *r = &c->r[t];
        uint64_t rest = t;
        for (m = p->j; m-- > 0;) { /* the last path's values change fastest */
            uint32_t n = in_leaf(p->eq[m]) ? p->eq[m]->n : 1;
            const uint8_t *o;
            size_t on;
            operand(q, p->eq[m]->a + (uint32_t)(rest % n), &o, &on);
            rest /= n;
            hxq__ikey_item(o, r->lo + (size_t)m * HXQ_IKEY);
        }
        memcpy(r->hi, r->lo, (size_t)p->j * HXQ_IKEY);
        if (p->j < x->np) {
            memcpy(r->lo + (size_t)p->j * HXQ_IKEY, rlo, HXQ_IKEY);
            memcpy(r->hi + (size_t)p->j * HXQ_IKEY, rhi, HXQ_IKEY);
            memset(r->lo + after, 0x00, w - after);
            memset(r->hi + after, 0xFF, w - after);
        }
    }
    c->nr = some ? sort_keys(c, c->r, (uint32_t)p->combos) : 0;
    return HXQ_OK;
}

/* ---- covered queries (milestone 66) ------------------------------------------------------ */

/*
 * An aggregate query is covered by the index its plan reads when all it asks
 * of a document (in its filter, groups and aggregates) is a part of that
 * index, or a condition of its own filter: then an entry's key has the
 * values (hxq__ikey_value), and the document is read only when the key does
 * not say one. Never with a clock (an entry does not say its document has
 * expired), a snapshot (nor that it has changed), a multikey index or rows
 * per element.
 *
 * These find out: 0 if something is in no part. map (NULL: only asking)
 * gets each path's and node's part, *used the parts asked for, as bits.
 */
typedef struct covat
{
    const hxq_query *q;
    const hxq__cindex *x;
    uint8_t *map;
    uint32_t used;
} covat;

static int cov_is(covat *v, uint32_t k, uint32_t m)
{
    if (v->map)
        v->map[k] = (uint8_t)m;
    v->used |= 1u << m;
    return 1;
}

static int cov_path(covat *v, uint32_t pi)
{
    uint32_t m;
    for (m = 0; m < v->x->np; m++)
        if (is_part(v->q, pi, -1, v->x, m))
            return cov_is(v, pi, m);
    return 0;
}

static int cov_expr(covat *v, uint32_t i)
{
    const qnode *nd = &v->q->node[i];
    uint32_t m, k;
    for (m = 0; m < v->x->np; m++)
        if (is_part(v->q, 0, (int32_t)i, v->x, m))
            return cov_is(v, v->q->npath + i, m);
    switch (nd->kind) {
    case N_XPATH:
        return cov_path(v, nd->path);
    case N_XVAL:
        return 1;
    case N_XARITH:
        return cov_expr(v, nd->a) && cov_expr(v, nd->x);
    case N_XNEG:
        return cov_expr(v, nd->a);
    case N_XFN:
        for (k = 0; k < nd->n; k++)
            if (!cov_expr(v, v->q->kid[nd->a + k]))
                return 0;
        return 1;
    default:
        return 0;
    }
}

/* Is condition f of an index's filter this one of q's? */
typedef struct ownat
{
    const hxq_query *q;
    uint32_t leaf;
} ownat;

static int its_own(const hxq_query *r, const qnode *f, const qnode *el, void *ctx)
{
    const ownat *o = (const ownat *)ctx;
    return !el && same_cond(o->q, o->leaf, r, (uint32_t)(f - r->node));
}

/* Is condition i of q one of the index's own (its filter's)? */
static int own_cond(const hxq_query *q, uint32_t i, const hxq__cindex *x)
{
    ownat w;
    w.q = q;
    w.leaf = i;
    return x->part && conds_of(x->q, &x->q->node[x->q->root], NULL, its_own, &w);
}

/* top: i is and-ed at the top of the filter. */
static int cov_cond(covat *v, uint32_t i, int top)
{
    const hxq_query *q = v->q;
    const qnode *nd = &q->node[i];
    uint32_t k;
    if (top && own_cond(q, i, v->x)) {
        if (v->map)
            v->map[q->npath + i] = COV_TRUE;
        return 1;
    }
    switch (nd->kind) {
    case N_AND:
    case N_OR:
        top = top == 2 && nd->kind == N_AND; /* (its kids, once) */
        for (;;) {
            for (k = 0; k < nd->n; k++)
                if (!cov_cond(v, q->kid[nd->a + k], top))
                    return 0;
            if (nd->prev < 0)
                return 1;
            nd = &q->node[nd->prev];
        }
    case N_NOT:
        return cov_cond(v, nd->a, 0);
    case N_CMPX:
        return cov_expr(v, nd->a) && cov_expr(v, nd->x);
    case N_CMPV:
    case N_INX:
        return cov_expr(v, nd->x);
    case N_ELEM:
        return 0; /* (of an array: no key has one) */
    default:
        return cov_path(v, nd->path);
    }
}

/* Does index x cover q? */
static int covers(const hxq_cursor *c, const hxq__cindex *x, uint8_t *map, uint32_t *used)
{
    const hxq_query *q = c->q;
    covat v;
    uint32_t k;
    if (!is_agg(q) || c->ds || c->unwind || x->multi || hxq__db_has_clock(c->d->db))
        return 0;
    v.q = q;
    v.x = x;
    v.map = map;
    v.used = 0;
    if (q->root >= 0 && !cov_cond(&v, (uint32_t)q->root, 2))
        return 0;
    for (k = 0; k < q->ngrp; k++)
        if (!(q->grp[k].expr >= 0 ? cov_expr(&v, (uint32_t)q->grp[k].expr)
                                  : cov_path(&v, q->grp[k].path)))
            return 0;
    for (k = 0; k < q->nagg; k++) {
        const qagg *a = &q->agg[k];
        if (a->expr >= 0 ? !cov_expr(&v, (uint32_t)a->expr)
                         : a->path != NO_PATH && !cov_path(&v, a->path))
            return 0;
    }
    if (used)
        *used = v.used;
    return 1;
}

/* Read from index x of col: built now if it is not. */
static hxq_status use_index(hxq_cursor *c, hxq__collection *col, uint32_t i)
{
    if (!col->ix[i].ix) {
        hxq_status s = hxq__docs_ix_build(c->d, col);
        if (s != HXQ_OK)
            return s;
    }
    c->src = SRC_INDEX;
    c->ix = col->ix[i].ix;
    c->ixtext = col->ix[i].text;
    c->multi = col->ix[i].multi;
    return HXQ_OK;
}

typedef struct eqat
{
    const hxq_cursor *c;
    const hxq__collection *col;
} eqat;

/* An = or in on the first path of an index the plan may use? */
static int eqin_indexed(const hxq_query *q, const qnode *leaf, const qnode *el, void *ctx)
{
    const eqat *e = (const eqat *)ctx;
    uint32_t i;
    if (!is_eqin(q, leaf))
        return 0;
    for (i = 0; i < e->col->nix; i++)
        if (on_part(q, leaf, el, &e->col->ix[i], 0) && usable(e->c, e->col, i))
            return 1;
    return 0;
}

typedef struct onlyat
{
    const hxq__cindex *x;
    uint32_t m; /* the aggregate's path is x's path m */
} onlyat;

/* A condition other than ranges on x's part m, = on its parts before, and
 * those of its own filter (which every entry satisfies)? */
static int other_cond(const hxq_query *q, const qnode *leaf, const qnode *el, void *ctx)
{
    const onlyat *o = (const onlyat *)ctx;
    uint32_t k;
    if (el)
        return 0; /* (its any() was one, or the filter's own) */
    if (is_range(q, leaf) && on_part(q, leaf, el, o->x, o->m))
        return 0;
    if (cmp_leaf(q, leaf) && leaf->op == HXQ_EQ)
        for (k = 0; k < o->m; k++)
            if (on_part(q, leaf, el, o->x, k))
                return 0;
    return !own_cond(q, (uint32_t)(leaf - q->node), o->x);
}

/* Every aggregate count(*)? */
static int counts_only(const hxq_query *q)
{
    uint32_t k;
    for (k = 0; k < q->nagg; k++)
        if (q->agg[k].path != NO_PATH || q->agg[k].expr >= 0)
            return 0;
    return q->nagg > 0;
}

/* What a plan is, chosen (choose) apart from being carried out (plan):
 * choosing reads and builds nothing, and hxq_query_explain shows what it
 * says. */
typedef struct choice
{
    int src, mode, aplan, rev;
    uint32_t ix;      /* SRC_INDEX: which, */
    ixplan pl;        /* its ranges, */
    int skip_missing; /* without the missing values */
    size_t rw;        /* a run's width (0: a path's) */
    int cov;          /* covered by it */
} choice;

/* Can index i of col answer q, one min, max or count(distinct) without a
 * group? Its part *m is the aggregate's, with = on each part before it
 * (pl->eq), and nothing else but ranges on it (else some end may hold no
 * match): one combination, read a run of equal keys at a time (the runs
 * hold different values). */
static int ends_ok(const hxq_cursor *c, const hxq__collection *col, uint32_t i, ixplan *pl,
                   uint32_t *mp)
{
    const hxq_query *q = c->q;
    const hxq__cindex *x = &col->ix[i];
    onlyat o;
    uint32_t k, m;
    if (c->ds || c->unwind || q->ngrp || q->nagg != 1 || /* (never count(*)'s kind) */
        (q->agg[0].kind != HXQ_AGG_MIN && q->agg[0].kind != HXQ_AGG_MAX &&
         q->agg[0].kind != HXQ_AGG_COUNT_DISTINCT))
        return 0;
    if (x->multi)
        return 0;
    for (m = 0; m < x->np && !is_part(q, q->agg[0].path, q->agg[0].expr, x, m); m++)
        ;
    if (m == x->np || !usable(c, col, i))
        return 0;
    for (k = 0; k < m; k++)
        if ((pl->eq[k] = cond_on(q, x, k, COND_EQ, NULL)) == NULL)
            return 0;
    o.x = x;
    o.m = m;
    *mp = m;
    return !each_cond(q, other_cond, &o);
}

/* Can q's rows come in the order of index i, whose first part is q's first
 * group: one run's groups at a time? (rows_apt: could any index's?) */
static int rows_apt(const hxq_cursor *c, const hxq__collection *col)
{
    const hxq_query *q = c->q;
    eqat e;
    e.c = c;
    e.col = col;
    return !c->ds && !c->unwind && q->ngrp && (q->nord == 0 || order_col(q, 0) == 0) &&
           !each_cond(q, eqin_indexed, &e);
}

static int rows_ok(const hxq_cursor *c, const hxq__collection *col, uint32_t i)
{
    const hxq_query *q = c->q;
    return !col->ix[i].multi &&
           is_part(q, q->grp[0].path, q->grp[0].expr, &col->ix[i], 0) && usable(c, col, i);
}

/* An aggregate query answered from an index (ENDS, ROWS, DISTINCT), if one
 * can be. A snapshot's cursor never: its index is the database's, and the
 * documents changed since come after it, out of the index's order. */
static int agg_choose(const hxq_cursor *c, const hxq__collection *col, choice *h)
{
    const hxq_query *q = c->q;
    uint32_t i, m = 0, at = col->nix;
    ixplan pl;
    memset(&pl, 0, sizeof pl);
    pl.combos = 1;
    for (i = 0; i < col->nix; i++)
        if (ends_ok(c, col, i, &pl, &m)) {
            pl.j = m;
            h->skip_missing = 1;
            h->rw = (size_t)(m + 1) * HXQ_IKEY;
            h->aplan = q->agg[0].kind == HXQ_AGG_COUNT_DISTINCT ? AP_DISTINCT : AP_ENDS;
            h->rev = q->agg[0].kind == HXQ_AGG_MAX;
            at = i;
            break;
        }
    if (at == col->nix && rows_apt(c, col)) {
        for (i = 0; i < col->nix; i++) /* the first, or the first covering */
            if (rows_ok(c, col, i)) {
                int cov = covers(c, &col->ix[i], NULL, NULL);
                if (at == col->nix || cov)
                    at = i;
                if (cov)
                    break;
            }
        h->aplan = at == col->nix ? AP_ALL : AP_ROWS;
        h->rev = at != col->nix && q->nord && q->ord[0].desc;
    }
    if (at == col->nix)
        return 0;
    pl.ix = at;
    h->src = SRC_INDEX;
    h->ix = at;
    h->pl = pl;
    h->cov = covers(c, &col->ix[at], NULL, NULL);
    return 1;
}

/* Has index i of col something for c's query? Its plan then. */
static int helps(const hxq_cursor *c, const hxq__collection *col, uint32_t i, ixplan *t)
{
    const hxq_query *q = c->q;
    if (!usable(c, col, i))
        return 0;
    ix_score(q, &col->ix[i], is_agg(q) ? 0 : q->nord, t); /* (an aggregate query
                                                             orders its rows) */
    t->ix = i;
    t->cov = covers(c, &col->ix[i], NULL, NULL);
    return t->j || t->order || t->range || t->part || t->cov;
}

/* Index conditions among the top-level ands: choose a plan. col: the
 * collection whose indexes may be used (none: NULL). */
static void choose(const hxq_cursor *c, const hxq__collection *col, choice *h)
{
    const hxq_query *q = c->q;
    uint32_t i;
    ixplan t;

    memset(h, 0, sizeof *h);
    h->src = SRC_SCAN;
    h->mode = is_agg(q) ? M_AGG : q && q->nord ? M_SORTED : M_STREAM;
    h->aplan = AP_ALL;
    if (is_agg(q) && !c->unwind && q->ngrp == 0 && q->root < 0 && counts_only(q) &&
        !hxq__db_has_clock(c->d->db)) {
        h->aplan = AP_COUNT; /* (c->total is the count) */
        return;
    }
    if (!q || !col || col->nix == 0)
        return;
    if (is_agg(q) && agg_choose(c, col, h))
        return;
    for (i = 0; i < col->nix; i++)
        if (helps(c, col, i, &t) && (h->src != SRC_INDEX || better(&t, &h->pl))) {
            h->pl = t;
            h->src = SRC_INDEX;
        }
    if (h->src != SRC_INDEX)
        return;
    h->ix = h->pl.ix;
    h->cov = h->pl.cov;
    if (h->mode == M_AGG)
        return; /* (every candidate is taken at its open) */
    if (c->ds) {
        /* a snapshot's cursor takes every candidate at its open: the index
         * is the database's now, which later writes may change or free */
        h->mode = M_SORTED;
    } else if (h->pl.order) {
        h->mode = M_GROUPED;
        h->rev = q->ord[0].desc;
        h->rw = (size_t)(h->pl.mo + 1) * HXQ_IKEY;
    }
}

/* Choose c's plan and carry it out: an index is built if it is not. */
static hxq_status plan(hxq_cursor *c, hxq__collection *col)
{
    choice h;
    hxq_status s;
    choose(c, col, &h);
    c->mode = h.mode;
    c->aplan = h.aplan;
    c->rev = h.rev;
    c->src = SRC_SCAN;
    if (h.src != SRC_INDEX)
        return HXQ_OK;
    s = make_ranges(c, &col->ix[h.ix], &h.pl, h.skip_missing);
    if (s == HXQ_OK)
        s = use_index(c, col, h.ix);
    if (s != HXQ_OK)
        return s;
    if (h.rw)
        c->rw = h.rw;
    if (h.cov) {
        c->cov = (uint8_t *)hxq__alloc(c->d->mem, cov_size(c->q));
        if (!c->cov)
            return HXQ_E_NOMEM;
        memset(c->cov, COV_NONE, cov_size(c->q));
        covers(c, &col->ix[h.ix], c->cov, &c->cused);
    }
    return HXQ_OK;
}

/* The operands computed at the open (those of a path's comparison with an
 * expression of operands alone), into q->fold; when no cursor of q is
 * open (else they are made, and cannot have changed). */
hxq_status hxq__query_fold(hxq_query *q)
{
    uint32_t i;
    q->fold.n = 0;
    for (i = 0; i < q->nval; i++) {
        qval *v = &q->val[i];
        xv r;
        hxq_status s;
        if (v->expr < 0)
            continue;
        q->xs.n = 0;
        s = xeval(q, (uint32_t)v->expr, NULL, 0, NULL, &r);
        if (s != HXQ_OK)
            return s;
        v->off = q->fold.n;
        v->len = MISSING;
        if (r.where == XV_MISSING)
            continue;
        if (hxq__buf_put(&q->fold, xv_ptr(q, &r), r.n) != 0) {
            q->fold.nomem = 0;
            return HXQ_E_NOMEM;
        }
        v->len = (uint32_t)r.n;
    }
    return HXQ_OK;
}

/* May q be run (update: as one, its actions ignored)? The operands of
 * expressions alone are computed then; *u is the array of a query with rows
 * per element. */
static hxq_status query_ready(hxq_docs *docs, hxq_query *q, int update, unwound *u)
{
    uint32_t i;
    int why;
    u->p = NULL;
    u->n = 0;
    if (!docs || (q && q->d != docs))
        return HXQ_E_INVALID;
    if (!q)
        return HXQ_OK;
    if (q->err != HXQ_OK)
        return q->err;
    if (q->nact && !update)
        return HXQ_E_INVALID; /* an update: hxq_query_update runs it */
    for (i = 0; i < q->npar; i++)
        if (!q->par[i].p)
            return HXQ_E_INVALID;
    if (hxq__query_bad_order(q) != NO_PATH)
        return HXQ_E_INVALID; /* an order key that is no field of the rows */
    if (hxq__query_bad_field(q, &why) != NO_PATH)
        return HXQ_E_INVALID;
    find_unwound(q, u);
    if (u->bad != NO_PATH || (q->each >= 0 && !hxq__query_has_rows(q)))
        return HXQ_E_INVALID; /* [*] that names no line's element */
    if (q->hroot >= 0 && (!is_agg(q) || !having_ok(q, (uint32_t)q->hroot)))
        return HXQ_E_INVALID;
    return q->cursors ? HXQ_OK : hxq__query_fold(q);
}

/* c, zeroed, as a cursor of q on col (ds's if not NULL), before its plan. */
static void cursor_start(hxq_cursor *c, hxq_docs *docs, hxq_dsnap *ds, hxq_query *q,
                         const hxq__collection *col, const unwound *u)
{
    memset(c, 0, sizeof *c);
    c->d = docs;
    c->ds = ds;
    c->q = q;
    c->name = col->name; /* the list cannot change while a cursor is open (a
                            snapshot's never does) */
    c->nlen = col->len;
    c->total = col->count;
    if (u->p) {
        c->unwind = 1;
        c->arr.nseg = u->n;
        c->arr.seg = u->p->seg;
    }
    c->skip = q ? q->offset : 0;
    c->left = q && q->has_limit ? q->limit : UINT64_MAX;
    hxq__buf_init(&c->val, docs->mem);
    hxq__buf_init(&c->row, docs->mem);
}

/* The collection whose indexes a cursor on col may use: itself, or (ds) the
 * one of that name now, NULL if there is none. */
static hxq_status index_coll(hxq_docs *docs, hxq_dsnap *ds, const char *coll,
                             const hxq__collection *col, const hxq__collection **out)
{
    hxq_status s;
    *out = col;
    if (!ds)
        return HXQ_OK;
    s = hxq__docs_coll(docs, coll, out);
    if (s == HXQ_NOT_FOUND) {
        *out = NULL;
        return HXQ_OK;
    }
    return s;
}

/* A cursor on the database (ds NULL) or on a document snapshot. */
static hxq_status query_open(hxq_docs *docs, hxq_dsnap *ds, const char *coll, hxq_query *q,
                             int update, hxq_cursor **out)
{
    const hxq__collection *col, *now = NULL;
    hxq_cursor *c;
    hxq_status s;
    uint32_t i;
    unwound u;
    if (!out)
        return HXQ_E_INVALID;
    *out = NULL;
    s = query_ready(docs, q, update, &u);
    if (s != HXQ_OK)
        return s;
    s = ds ? hxq__dsnap_coll(ds, coll, &col) : hxq__docs_coll(docs, coll, &col);
    if (s != HXQ_OK)
        return s;
    c = (hxq_cursor *)hxq__alloc(docs->mem, sizeof *c);
    if (!c)
        return HXQ_E_NOMEM;
    cursor_start(c, docs, ds, q, col, &u);
    s = index_coll(docs, ds, coll, col, &now);
    if (s == HXQ_OK)
        s = plan(c, (hxq__collection *)now);
    if (s == HXQ_OK && ds && c->src == SRC_INDEX) {
        c->ixtext = NULL; /* (the collection now may go) */
        c->ixused = 1;
    }
    if (s == HXQ_OK && c->src == SRC_SCAN && !(c->mode == M_AGG && c->aplan == AP_COUNT))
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
    if (s == HXQ_OK && c->mode == M_AGG) {
        if (q->nord) {
            c->col = (uint32_t *)hxq__alloc(docs->mem, (size_t)q->nord * sizeof *c->col);
            if (!c->col)
                s = HXQ_E_NOMEM;
            for (i = 0; s == HXQ_OK && i < q->nord; i++)
                c->col[i] = order_col(q, i);
        }
        if (s == HXQ_OK && c->aplan != AP_ROWS)
            s = agg_collect(c);
        if (s == HXQ_OK && c->it) {
            hxq_iter_close(c->it);
            c->it = NULL;
        }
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
    return query_open(docs, NULL, coll, q, 0, out);
}

hxq_status hxq__query_open_update(hxq_docs *docs, const char *coll, hxq_query *q,
                                  hxq_cursor **out)
{
    return query_open(docs, NULL, coll, q, 1, out);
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
    return query_open(s->d, s, coll, q, 0, out);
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
        if (c->lines) { /* the document's next line */
            s = next_line(c);
            if (s == HXQ_NOT_FOUND) {
                c->lines = 0;
                continue;
            }
            if (s != HXQ_OK)
                return s;
            i = c->mid;
            il = c->midl;
            goto give;
        }
        if (c->rematch) { /* its match ran out of memory: c->val still holds it */
            c->rematch = 0;
            i = c->mid;
            il = c->midl;
            s = HXQ_OK;
        } else {
            s = candidate(c, &i, &il);
            if (s == HXQ_OK && !i)
                continue;
        }
        if (s == HXQ_OK) {
            s = matches(c->q, c->val.p, c->val.n, &m);
            if (s == HXQ_E_NOMEM) {
                c->rematch = 1;
                c->mid = i;
                c->midl = il;
            }
        }
        if (s != HXQ_OK)
            return s;
        if (!m)
            continue;
        if (c->unwind) {
            s = lines_begin(c);
            if (s != HXQ_OK)
                return s;
            c->lines = 1;
            c->mid = i;
            c->midl = il;
            continue;
        }
    give:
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
    if (c->unwind && (s = line_again(c, e->el)) != HXQ_OK)
        return s;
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

/* A projection's row of the document c->val, in c->row. */
static hxq_status project(hxq_cursor *c)
{
    const hxq_query *q = c->q;
    hxq_buf *xs = (hxq_buf *)&q->xs;
    uint32_t f, present = 0, l;
    size_t at, size, xat;
    hxq_buf t;
    hxq_status s;
    xs->n = 0;
    line_set(c);
    for (f = 0; f < q->nfld; f++) {
        if (q->fld[f].expr >= 0) {
            /* computed into the scratch: [u32 len (MISSING)][value] each */
            xv v;
            size_t lat = xs->n;
            l = MISSING;
            if (hxq__buf_put(xs, &l, 4) != 0) {
                xs->nomem = 0;
                return HXQ_E_NOMEM;
            }
            s = xeval(q, (uint32_t)q->fld[f].expr, c->val.p, c->val.n, NULL, &v);
            if (s != HXQ_OK)
                return s == HXQ_E_INVALID ? HXQ_E_CORRUPT : s;
            if (v.where == XV_MISSING) {
                xs->n = lat + 4; /* (what computing it left goes) */
                continue;
            }
            {
                /* in the canonical form, appended (the value is read before
                 * the scratch grows), then moved to its place */
                size_t from = xs->n;
                s = hxq__cbor_canon_value(c->d->mem, xv_ptr(q, &v), v.n, xs);
                if (s != HXQ_OK)
                    return s;
                l = (uint32_t)(xs->n - from);
                memmove(xs->p + lat + 4, xs->p + from, l);
                xs->n = lat + 4 + l;
            }
            memcpy(xs->p + lat, &l, 4);
            present++;
            continue;
        }
        s = q_find(q, c->val.p, c->val.n, q->path[q->fld[f].path], &at, &size);
        if (s != HXQ_OK && s != HXQ_NOT_FOUND)
            return HXQ_E_CORRUPT;
        present += s == HXQ_OK;
    }
    hxq__buf_init(&t, c->d->mem);
    hxq__cbor_put_head(&t, 5, present);
    xat = 0;
    for (f = 0; f < q->nfld; f++) {
        const uint8_t *item;
        if (q->fld[f].expr >= 0) {
            memcpy(&l, xs->p + xat, 4);
            xat += 4;
            if (l == MISSING)
                continue;
            item = xs->p + xat;
            size = l;
            xat += l;
        } else {
            if (q_find(q, c->val.p, c->val.n, q->path[q->fld[f].path], &at, &size) != HXQ_OK)
                continue;
            item = c->val.p + at;
        }
        hxq__cbor_put_head(&t, 3, q->fld[f].nlen);
        hxq__buf_put(&t, q->names.p + q->fld[f].name, q->fld[f].nlen);
        hxq__buf_put(&t, item, size);
    }
    c->row.n = 0;
    s = t.nomem ? HXQ_E_NOMEM
                : hxq__cbor_canon(c->d->mem, t.p, t.n, 2 * HXQ_DOC_MAX_DEPTH + 1, &c->row, NULL);
    hxq__buf_free(&t);
    return s == HXQ_E_INVALID ? HXQ_E_CORRUPT : s;
}

hxq_status hxq_cursor_next(hxq_cursor *cur, const void **id, uint32_t *idlen,
                           const void **doc, size_t *len)
{
    const void *i;
    uint32_t il;
    hxq_status s;
    if (!cur)
        return HXQ_E_INVALID;
    if (cur->mode == M_AGG)
        return next_row(cur, id, idlen, doc, len);
    if (!is_projection(cur->q))
        return cur->mode == M_STREAM ? next_streamed(cur, id, idlen, doc, len)
                                     : next_sorted(cur, id, idlen, doc, len);
    /* a projection: the document's row; if that runs out of memory, the
     * next call makes it again (the document is still in c->val) */
    if (cur->ppending) {
        i = cur->pid;
        il = cur->pidl;
    } else {
        s = cur->mode == M_STREAM ? next_streamed(cur, &i, &il, NULL, NULL)
                                  : next_sorted(cur, &i, &il, NULL, NULL);
        if (s != HXQ_OK)
            return s;
    }
    s = project(cur);
    cur->ppending = s == HXQ_E_NOMEM;
    cur->pid = i;
    cur->pidl = il;
    if (s != HXQ_OK)
        return s;
    if (id)
        *id = i;
    if (idlen)
        *idlen = il;
    if (doc)
        *doc = cur->row.p;
    if (len)
        *len = cur->row.n;
    return HXQ_OK;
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

/* ---- explaining a plan (milestone 66) ---------------------------------------------------- */

static void put_text(hxq_buf *b, const char *t)
{
    size_t n = strlen(t);
    hxq__cbor_put_head(b, 3, n);
    hxq__buf_put(b, t, n);
}

static void put_named(hxq_buf *b, const char *name, const char *t)
{
    put_text(b, name);
    put_text(b, t);
}

static void put_count(hxq_buf *b, const char *name, uint64_t v)
{
    put_text(b, name);
    hxq__cbor_put_head(b, 0, v);
}

static void put_flag(hxq_buf *b, const char *name, int v)
{
    put_text(b, name);
    hxq__buf_byte(b, v ? 0xF5 : 0xF4);
}

/* Why index i of col is, or is not, the one of plan h (docs/QUERY.md has
 * the list). */
static const char *why_index(const hxq_cursor *c, const hxq__collection *col, uint32_t i,
                             const choice *h)
{
    ixplan t;
    uint32_t m;
    if (h->src == SRC_INDEX && h->ix == i)
        return "used";
    if (h->aplan == AP_COUNT)
        return "nothing is read";
    if (!c->q)
        return "no condition on its first part";
    if (!implied(c->q, &col->ix[i]))
        return "the filter does not imply its own";
    if (c->ds && !col->ix[i].ix)
        return "not built (a snapshot builds none)";
    if (helps(c, col, i, &t) ||
        (is_agg(c->q) &&
         (ends_ok(c, col, i, &t, &m) || (rows_apt(c, col) && rows_ok(c, col, i)))))
        return "a better one was found";
    return "no condition on its first part";
}

/* Plan h of c as a document, its fields in any order, into b. */
static void put_plan(hxq_buf *b, const hxq_cursor *c, const hxq__collection *col,
                     const choice *h)
{
    static const char *const made[] = { "all", "end", "runs", NULL, "runs" }; /* AP_* */
    const hxq_query *q = c->q;
    int agg = is_agg(q), ix = h->src == SRC_INDEX, count = h->aplan == AP_COUNT;
    uint32_t i, nix = col ? col->nix : 0;
    const hxq__cindex *x = ix ? &col->ix[h->ix] : NULL;
    hxq__cbor_put_head(b, 5, 4u + (ix ? 3 : 0) + (ix && x->ix ? 1 : 0) + (agg && !count));
    put_named(b, "read", count ? "count" : ix ? "index" : "collection");
    if (ix) {
        put_named(b, "index", x->text);
        put_count(b, "ranges", c->nr);
        put_flag(b, "covered", h->cov);
        if (x->ix)
            put_count(b, "entries", hxq__dix_count(x->ix));
    }
    if (agg && !count)
        put_named(b, "rows", made[h->aplan]);
    put_named(b, "order",
              agg ? (!q->ngrp ? "none" : h->aplan == AP_ROWS ? "index" : "sort")
                  : (!q || !q->nord ? "none" : h->mode == M_GROUPED ? "index" : "sort"));
    put_count(b, "documents", c->total);
    put_text(b, "indexes");
    hxq__cbor_put_head(b, 4, nix);
    for (i = 0; i < nix; i++) {
        hxq__cbor_put_head(b, 5, 3);
        put_named(b, "index", col->ix[i].text);
        put_flag(b, "built", col->ix[i].ix != NULL);
        put_named(b, "why", why_index(c, col, i, h));
    }
}

static hxq_status explain(hxq_docs *docs, hxq_dsnap *ds, const char *coll, hxq_query *q,
                          void **doc, size_t *len)
{
    const hxq__collection *col, *now;
    hxq_cursor c; /* (never opened: only to choose with) */
    choice h;
    unwound u;
    hxq_buf b, t;
    hxq_status s;
    if (doc)
        *doc = NULL;
    if (len)
        *len = 0;
    if (!doc || !len || !docs)
        return HXQ_E_INVALID;
    s = q && q->nact ? hxq__query_update_ok(docs, q, 0) : HXQ_OK;
    if (s == HXQ_OK)
        s = query_ready(docs, q, 1, &u);
    if (s != HXQ_OK)
        return s;
    s = ds ? hxq__dsnap_coll(ds, coll, &col) : hxq__docs_coll(docs, coll, &col);
    if (s == HXQ_OK)
        s = index_coll(docs, ds, coll, col, &now);
    if (s != HXQ_OK)
        return s;
    cursor_start(&c, docs, ds, q, col, &u);
    choose(&c, now, &h);
    if (h.src == SRC_INDEX) { /* how many ranges */
        s = make_ranges(&c, &now->ix[h.ix], &h.pl, h.skip_missing);
        if (c.r)
            hxq__free(docs->mem, c.r, (size_t)c.cr * sizeof *c.r);
        if (s != HXQ_OK)
            return s;
    }
    hxq__buf_init(&b, docs->mem);
    hxq__buf_init(&t, docs->mem);
    put_plan(&b, &c, now, &h);
    s = b.nomem ? HXQ_E_NOMEM : hxq__cbor_canon(docs->mem, b.p, b.n, HXQ_DOC_MAX_DEPTH, &t, NULL);
    if (s == HXQ_OK) {
        uint8_t *p = hxq__doc_block(docs, t.n);
        if (p) {
            memcpy(p, t.p, t.n);
            *doc = p;
            *len = t.n;
        } else {
            s = HXQ_E_NOMEM;
        }
    }
    hxq__buf_free(&b);
    hxq__buf_free(&t);
    return s;
}

hxq_status hxq_query_explain(hxq_docs *docs, const char *coll, hxq_query *q, void **doc,
                             size_t *len)
{
    return explain(docs, NULL, coll, q, doc, len);
}

hxq_status hxq_dsnap_query_explain(hxq_dsnap *s, const char *coll, hxq_query *q, void **doc,
                                   size_t *len)
{
    return explain(s ? s->d : NULL, s, coll, q, doc, len);
}

int hxq__cursor_covered(const hxq_cursor *c, uint64_t *docs, uint64_t *keys)
{
    if (docs)
        *docs = c->ndocs;
    if (keys)
        *keys = c->nkeys;
    return c->cov != NULL;
}

const char *hxq__cursor_plan(const hxq_cursor *c, int *mode, uint32_t *ranges)
{
    if (mode)
        *mode = c->mode == M_AGG ? M_AGG + c->aplan : c->mode;
    if (ranges)
        *ranges = c->nr;
    if (c->ixused)
        return "(a snapshot's: an index)";
    return c->src == SRC_INDEX ? c->ixtext : NULL;
}

#else
typedef int hxq__query_not_built; /* ISO C wants something in a file */
#endif /* HXQ_ENABLE_DOCS */
