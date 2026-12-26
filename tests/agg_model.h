/*
 * agg_model.h - the model of aggregate queries (milestone 49), over the
 * query model's documents (query_model.h, included first): a random
 * aggregate query built through the builders and written in the QL, and
 * the rows the model gives for it. tests/query.c and tests/docsnap.c use
 * it. Header-only: static functions and state.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQ_TEST_AGG_MODEL_H
#define HXQ_TEST_AGG_MODEL_H

#include "query_model.h"
#include "hxq_doc_internal.h"

/*
 * A random aggregate query (0-2 group paths, 0-3 aggregates, an order of
 * the rows), built through the builders and written in the QL, and the
 * rows the model gives for it: groups by rank, each value shown in its
 * canonical form (the first of its rank in the pool is that form), sums
 * and means through the exact accumulator (tests/agg.c checks it against
 * a big-integer model), each row a canonical map. */

#define MAXG 2
#define MAXA 3
#define MAXH 4 /* hidden aggregates: those of items over the rows (milestone 58) */
#define MAXI 2 /* items over the rows */
#define AG_MAXC (MAXG + MAXA + MAXH + MAXI)
#define MAXROWS (NDOC + 1)

static int ag_ngrp, ag_grp[MAXG];
static int ag_nagg, ag_kind[MAXA + MAXH], ag_path[MAXA + MAXH]; /* path -1: count(*) */
static int ag_nord, ag_ocol[2], ag_odesc[2];
static char ag_name[AG_MAXC][24]; /* each row field's name */
static char ag_key[AG_MAXC][28];  /* ... as an order key (quoted when it must be) */
static const char *const ag_word[6] = { "count", "sum", "min", "max", "avg", "count" };
/*
 * Milestone 58, with ag_exprs (off: every older round draws as it did):
 * a group by an expression (ag_gx[k] >= 0, named hK), an aggregate of an
 * expression (ag_ax[k] >= 0, named xK), items over the rows (ag_ix[j],
 * named yK, of row fields and of aggregates of their own: ag_nhid hidden
 * ones after the ag_nagg), an order by an expression of row fields
 * (ag_ox[k] >= 0), and having comparing expressions of them. The model's
 * columns: the groups, the aggregates (hidden ones too), the items.
 */
static int ag_exprs;
static int ag_gx[MAXG], ag_ax[MAXA + MAXH], ag_nhid, ag_nitem, ag_ix[MAXI], ag_ox[2];
/* The next query's shape (then back to 0): 0 any; 1 min or max alone, of
 * paths[ag_shape_path]; 2 count(*) alone, once or more (milestone 50's
 * plans answer those from an index's end, or the collection's count); 3
 * count(distinct paths[ag_shape_path]) alone (milestone 52: a run of the
 * index at a time). */
static int ag_shape, ag_shape_path;
/* Milestone 51: a group path named by a plain item (ag_gsel 1: as itself,
 * 2: as "gK"), and a having filter (when ag_having_ok) over the rows'
 * fields, its model in hn[] (path: the row field), each leaf's path as
 * written in hpath[]. */
static int ag_gsel[MAXG], ag_having_ok, ag_hroot = -1, nhn;
static mnode hn[256];
static int hparam[256][3];
static char hpath[256][32];

typedef struct mrow
{
    uint8_t b[512];
    size_t n;
    uint8_t col[AG_MAXC][48];
    size_t coln[AG_MAXC];
    int miss[AG_MAXC];
    qv cv[AG_MAXC]; /* each column's value */
    qv gv[MAXG];    /* the group's values */
    qv ov[2];       /* order keys that are expressions */
} mrow;

static mrow ag_rows[MAXROWS];

/* The model's column of item j (after the groups and every aggregate). */
static int ag_icol(int j)
{
    return ag_ngrp + ag_nagg + ag_nhid + j;
}

/* The row whose columns expressions over the rows read. */
static const mrow *ag_cur;

static qv ag_colv(int c)
{
    return ag_cur->cv[c];
}

static const char *ag_colname(int c)
{
    return ag_key[c];
}

/* Can a row expression name column c? Groups, aggregates named xK, and
 * (not in an item: mode 0) items; never a hidden aggregate. */
static int ag_col_ok(int c, int mode)
{
    if (c < ag_ngrp)
        return 1;
    if (c < ag_ngrp + ag_nagg)
        return ag_name[c][0] == 'x';
    return mode == 0 && c >= ag_icol(0) && c < ag_icol(ag_nitem);
}

/* A random expression over the rows, built in both: its model node through
 * *x. mode 1 (an item): its aggregates are hidden ones of its own. */
static hxq_qn gen_rx(hxq_query *q, int depth, int mode, int *x)
{
    mx *e = &mxs[*x = nmx++];
    int r = (int)(rnd() % 10), p;
    memset(e, 0, sizeof *e);
    if (depth == 0 || r < 4) {
        int c = (int)(rnd() % (uint32_t)AG_MAXC);
        if (mode == 1 && ag_nhid < MAXH && rnd() % 3 == 0) { /* an aggregate */
            int k = ag_nagg + ag_nhid++, a = -1;
            hxq_qn arg = -1;
            e->kind = X_AGG;
            e->op = ag_kind[k] = (int)(rnd() % 6);
            ag_path[k] = -1;
            ag_ax[k] = -1;
            if (!(e->op == 0 && rnd() % 2)) {
                if (rnd() % 2) {
                    mx *pe = &mxs[a = nmx++];
                    memset(pe, 0, sizeof *pe);
                    pe->kind = X_PATH;
                    pe->path = ag_path[k] = (int)(rnd() % NPATH);
                    arg = hxq_x_path(q, paths[pe->path]);
                } else {
                    arg = gen_x(q, 1, 0, &a);
                    ag_ax[k] = a;
                }
            }
            mxs[*x].kid[0] = a;
            mxs[*x].path = ag_ngrp + k;
            return hxq_x_agg(q, (hxq_agg)mxs[*x].op, arg);
        }
        if (rnd() % 3 && ag_col_ok(c, mode)) {
            e->kind = X_COL;
            e->path = c;
            return hxq_x_path(q, ag_key[c]);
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
        ka = gen_rx(q, depth - 1, mode, &a);
        kb = gen_rx(q, depth - 1, mode, &b);
        mxs[*x].kid[0] = a;
        mxs[*x].kid[1] = b;
        return hxq_x_arith(q, (hxq_arith)mxs[*x].op, ka, kb);
    }
    if (r < 8) {
        int a;
        hxq_qn ka;
        e->kind = X_NEG;
        ka = gen_rx(q, depth - 1, mode, &a);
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
            ks[k] = gen_rx(q, depth - 1, mode, &a);
            mxs[*x].kid[k] = a;
        }
        return hxq_x_fn(q, (hxq_fn)mxs[*x].op, ks, (uint32_t)mxs[*x].nk);
    }
}

static hxq_mem *qm_mem(void)
{
    static hxq_mem m;
    hxq__mem_init(&m, NULL);
    return &m;
}

/* A random having filter over the rows' fields, built in q: its model
 * node through *h. Parameters as gen_filter's (numbered after them). */
static hxq_qn gen_having(hxq_query *q, int depth, int *h)
{
    mnode *x = &hn[*h = nhn++];
    int r = (int)(rnd() % 10), i, p, c;
    memset(x, 0, sizeof *x);
    memset(hparam[*h], 0, sizeof hparam[*h]);
    if ((depth == 0 || r < 5) && ag_exprs && rnd() % 2) { /* expressions of row fields */
        int a, b;
        hxq_qn ka, kb;
        x->kind = M_CMPX;
        x->op = (int)(rnd() % 6);
        ka = gen_rx(q, 2, 0, &a);
        kb = gen_rx(q, 2, 0, &b);
        hn[*h].xl = a;
        hn[*h].xr = b;
        return hxq_q_cmpx(q, ka, (hxq_op)hn[*h].op, kb);
    }
    if (depth == 0 || r < 5) {
        c = (int)(rnd() % (uint32_t)(ag_ngrp + ag_nagg));
        if (ag_exprs && ag_nitem && rnd() % 3 == 0) /* an item's field */
            c = ag_icol((int)(rnd() % (uint32_t)ag_nitem));
        x->path = c;
        if (c < ag_ngrp)
            snprintf(hpath[*h], sizeof hpath[*h], "%s",
                     ag_gsel[c] == 2 && rnd() % 2 ? ag_name[c]
                     : ag_gx[c] >= 0              ? ag_key[c]
                                                  : paths[ag_grp[c]]);
        else
            snprintf(hpath[*h], sizeof hpath[*h], "%s", ag_key[c]);
        r = (int)(rnd() % 8);
        if (r < 5) {
            hxq_value v;
            x->kind = M_CMP;
            x->op = (int)(rnd() % 6);
            x->v[0] = (int)(rnd() % NOPERAND);
            v = operand_for(q, x->v[0], &p);
            hparam[*h][0] = p ? nbind : 0;
            return hxq_q_cmp(q, hpath[*h], (hxq_op)x->op, v);
        }
        if (r < 7) {
            hxq_value v[3];
            x->kind = M_IN;
            x->nv = (int)(rnd() % 4);
            for (i = 0; i < x->nv; i++) {
                x->v[i] = (int)(rnd() % NOPERAND);
                v[i] = operand_for(q, x->v[i], &p);
                hparam[*h][i] = p ? nbind : 0;
            }
            return hxq_q_in(q, hpath[*h], v, (uint32_t)x->nv);
        }
        x->kind = M_EXISTS;
        return hxq_q_exists(q, hpath[*h]);
    }
    if (r < 7) {
        int kid;
        hxq_qn n;
        x->kind = M_NOT;
        x->nk = 1;
        n = gen_having(q, depth - 1, &kid);
        hn[*h].kid[0] = kid;
        return hxq_q_not(q, n);
    } else {
        hxq_qn k[3];
        int kind = r < 9 ? M_AND : M_OR, nk = 1 + (int)(rnd() % 3);
        x->kind = kind;
        x->nk = nk;
        for (i = 0; i < nk; i++) {
            int kid;
            k[i] = gen_having(q, depth - 1, &kid);
            hn[*h].kid[i] = kid;
        }
        return kind == M_AND ? hxq_q_all(q, k, (uint32_t)nk) : hxq_q_any(q, k, (uint32_t)nk);
    }
}

static void render_having(int i, char *out, size_t cap, size_t *at)
{
    const mnode *x = &hn[i];
    int k;
#define HPUT(...) (*at += (size_t)snprintf(out + *at, cap - *at, __VA_ARGS__))
    switch (x->kind) {
    case M_AND:
    case M_OR:
        HPUT("(");
        for (k = 0; k < x->nk; k++) {
            if (k)
                HPUT(x->kind == M_AND ? " and " : " or ");
            render_having(x->kid[k], out, cap, at);
        }
        HPUT(")");
        return;
    case M_NOT:
        HPUT("not ");
        render_having(x->kid[0], out, cap, at);
        return;
    case M_EXISTS:
        HPUT("exists(%s)", hpath[i]);
        return;
    case M_CMPX:
        render_x(x->xl, 1, out, cap, at);
        HPUT(" %s ", op_ql[x->op]);
        render_x(x->xr, 0, out, cap, at);
        return;
    case M_IN:
        HPUT("%s in [", hpath[i]);
        for (k = 0; k < x->nv; k++) {
            if (hparam[i][k])
                HPUT("%s?%d", k ? ", " : "", hparam[i][k]);
            else
                HPUT("%s%s", k ? ", " : "", pool_ql[x->v[k]]);
        }
        HPUT("]");
        return;
    default:
        HPUT("%s %s ", hpath[i], op_ql[x->op]);
        if (hparam[i][0])
            HPUT("?%d", hparam[i][0]);
        else
            HPUT("%s", pool_ql[x->v[0]]);
        return;
    }
#undef HPUT
}

/* Does the row satisfy having node i? The filter rules: a missing field
 * is unequal to everything and nothing else; values compare only within
 * their class, by the query order. */
static int m_having(int i, const mrow *row)
{
    const mnode *x = &hn[i];
    const uint8_t *f;
    size_t fn;
    wbuf w;
    int k, c;
    switch (x->kind) {
    case M_AND:
        for (k = 0; k < x->nk; k++)
            if (!m_having(x->kid[k], row))
                return 0;
        return 1;
    case M_OR:
        for (k = 0; k < x->nk; k++)
            if (m_having(x->kid[k], row))
                return 1;
        return 0;
    case M_NOT:
        return !m_having(x->kid[0], row);
    case M_CMPX: {
        qv a, b;
        int any;
        ag_cur = row;
        a = m_xeval(x->xl, NULL);
        b = m_xeval(x->xr, NULL);
        any = b.cls && qv_holds(x->op, &a, &b);
        return x->op == HXQ_NE ? !any : any;
    }
    default:
        break;
    }
    if (row->miss[x->path])
        return x->kind == M_CMP && x->op == HXQ_NE;
    f = row->col[x->path];
    fn = row->coln[x->path];
    if (x->kind == M_EXISTS)
        return 1;
    if (x->kind == M_IN) {
        for (k = 0; k < x->nv; k++) {
            w.n = 0;
            w_value(&w, x->v[k]);
            if (hxq__cbor_class(f) == hxq__cbor_class(w.b) &&
                hxq__cbor_cmp(f, fn, w.b, w.n) == 0)
                return 1;
        }
        return 0;
    }
    w.n = 0;
    w_value(&w, x->v[0]);
    if (hxq__cbor_class(f) != hxq__cbor_class(w.b))
        return x->op == HXQ_NE;
    c = hxq__cbor_cmp(f, fn, w.b, w.n);
    switch (x->op) {
    case HXQ_EQ: return c == 0;
    case HXQ_NE: return c != 0;
    case HXQ_LT: return c < 0;
    case HXQ_LE: return c <= 0;
    case HXQ_GT: return c > 0;
    default:     return c >= 0;
    }
}

/* A random aggregate spec, built into q; at least one group or aggregate. */
static void gen_agg(hxq_query *q)
{
    int k, j;
    hxq_qn axn[MAXA], ixn[MAXI];
    qm_colv = ag_colv;
    qm_colname = ag_colname;
    do {
        ag_ngrp = (int)(rnd() % (MAXG + 1));
        ag_nagg = (int)(rnd() % (MAXA + 1));
    } while (ag_ngrp + ag_nagg == 0);
    if (ag_shape) {
        ag_ngrp = 0;
        ag_nagg = ag_shape != 2 ? 1 : 1 + (int)(rnd() % MAXA);
    }
    ag_nhid = ag_nitem = 0;
    for (k = 0; k < MAXG; k++)
        ag_gx[k] = -1;
    for (k = 0; k < MAXA + MAXH; k++)
        ag_ax[k] = -1;
    ag_ox[0] = ag_ox[1] = -1;
    for (k = 0; k < ag_ngrp; k++) {
        if (ag_exprs && rnd() % 3 == 0) { /* by an expression, named hK */
            hxq_qn e = gen_x(q, 2, 0, &ag_gx[k]);
            ag_grp[k] = -1;
            snprintf(ag_name[k], sizeof ag_name[k], "h%d", k);
            snprintf(ag_key[k], sizeof ag_key[k], "h%d", k);
            HXREQUIRE_EQ_INT(hxq_query_groupx(q, e, ag_name[k]), HXQ_OK);
            continue;
        }
        do
            ag_grp[k] = (int)(rnd() % NPATH);
        while (k == 1 && ag_grp[1] == ag_grp[0]);
        snprintf(ag_name[k], sizeof ag_name[k], "%s", paths[ag_grp[k]]);
        snprintf(ag_key[k], sizeof ag_key[k], "%s", paths[ag_grp[k]]);
        HXREQUIRE_EQ_INT(hxq_query_group(q, paths[ag_grp[k]]), HXQ_OK);
    }
    for (k = 0; k < ag_ngrp; k++) { /* plain items naming group paths */
        char own[24]; /* the group's own text: its path, or its name */
        snprintf(own, sizeof own, "%s", ag_name[k]);
        ag_gsel[k] = ag_shape ? 0 : (int)(rnd() % 3);
        if (ag_gsel[k] == 2) {
            snprintf(ag_name[k], sizeof ag_name[k], "g%d", k);
            if (rnd() % 2)
                snprintf(ag_key[k], sizeof ag_key[k], "g%d", k);
        }
        if (ag_gsel[k])
            HXREQUIRE_EQ_INT(hxq_query_field(q, own, ag_gsel[k] == 2 ? ag_name[k] : NULL),
                             HXQ_OK);
    }
    for (k = 0; k < ag_nagg; k++) {
        char *nm = ag_name[ag_ngrp + k];
        int alias, dup;
        axn[k] = -1;
        do {
            ag_kind[k] = (int)(rnd() % 6);
            ag_path[k] = ag_kind[k] == 0 && rnd() % 2 ? -1 : (int)(rnd() % NPATH);
            if (ag_shape == 1) {
                ag_kind[k] = HXQ_AGG_MIN + (int)(rnd() % 2);
                ag_path[k] = ag_shape_path;
            } else if (ag_shape == 2) {
                ag_kind[k] = HXQ_AGG_COUNT;
                ag_path[k] = -1;
            } else if (ag_shape == 3) {
                ag_kind[k] = HXQ_AGG_COUNT_DISTINCT;
                ag_path[k] = ag_shape_path;
            }
            ag_ax[k] = -1;
            if (ag_exprs && !ag_shape && ag_path[k] >= 0 && rnd() % 3 == 0) {
                axn[k] = gen_x(q, 2, 0, &ag_ax[k]); /* of an expression: named xK */
                ag_path[k] = -1;
            }
            alias = ag_ax[k] >= 0 || rnd() % 3 == 0;
            if (alias)
                snprintf(nm, 24, "x%d", k);
            else if (ag_path[k] < 0)
                snprintf(nm, 24, "count(*)");
            else if (ag_kind[k] == HXQ_AGG_COUNT_DISTINCT)
                snprintf(nm, 24, "count(distinct %s)", paths[ag_path[k]]);
            else
                snprintf(nm, 24, "%s(%s)", ag_word[ag_kind[k]], paths[ag_path[k]]);
            dup = 0;
            for (j = 0; j < ag_ngrp + k; j++)
                dup |= strcmp(ag_name[j], nm) == 0;
        } while (dup);
        snprintf(ag_key[ag_ngrp + k], sizeof ag_key[0], alias ? "%s" : "\"%s\"", nm);
        if (ag_ax[k] >= 0)
            HXREQUIRE_EQ_INT(hxq_query_selectx(q, hxq_x_agg(q, (hxq_agg)ag_kind[k], axn[k]), nm),
                             HXQ_OK);
        else
            HXREQUIRE_EQ_INT(hxq_query_agg(q, (hxq_agg)ag_kind[k],
                                           ag_path[k] < 0 ? NULL : paths[ag_path[k]],
                                           alias ? nm : NULL),
                             HXQ_OK);
    }
    if (ag_exprs && !ag_shape) { /* items over the rows, named yK */
        ag_nitem = (int)(rnd() % (MAXI + 1));
        for (j = 0; j < ag_nitem; j++)
            do /* (a row field alone is a plain item, which names a group) */
                ixn[j] = gen_rx(q, 2, 1, &ag_ix[j]);
            while (mxs[ag_ix[j]].kind == X_COL);
        for (j = 0; j < ag_nitem; j++) { /* (their columns follow every aggregate) */
            snprintf(ag_name[ag_icol(j)], sizeof ag_name[0], "y%d", j);
            snprintf(ag_key[ag_icol(j)], sizeof ag_key[0], "y%d", j);
            HXREQUIRE_EQ_INT(hxq_query_selectx(q, ixn[j], ag_name[ag_icol(j)]), HXQ_OK);
        }
        for (k = 0; k < ag_nhid; k++)
            ag_name[ag_ngrp + ag_nagg + k][0] = 0;
    }
    ag_nord = (int)(rnd() % 3);
    for (k = 0; k < ag_nord; k++) {
        ag_ocol[k] = (int)(rnd() % (uint32_t)(ag_ngrp + ag_nagg));
        ag_odesc[k] = (int)(rnd() % 2);
        ag_ox[k] = -1;
        if (ag_exprs && !ag_shape && rnd() % 3 == 0) { /* by an expression of row fields */
            hxq_qn e = gen_rx(q, 2, 0, &ag_ox[k]);
            HXREQUIRE_EQ_INT(hxq_query_orderx(q, e, ag_odesc[k]), HXQ_OK);
            continue;
        }
        if (ag_exprs && ag_nitem && rnd() % 3 == 0)
            ag_ocol[k] = ag_icol((int)(rnd() % (uint32_t)ag_nitem));
        HXREQUIRE_EQ_INT(hxq_query_order(q, ag_key[ag_ocol[k]], ag_odesc[k]), HXQ_OK);
    }
    ag_hroot = -1;
    nhn = 0;
    if (ag_having_ok && !ag_shape && rnd() % 3 == 0) {
        hxq_qn h = gen_having(q, 2, &ag_hroot);
        HXREQUIRE(h >= 0);
        HXREQUIRE_EQ_INT(hxq_query_having(q, h), HXQ_OK);
    }
    ag_shape = 0;
}

/* The clauses in the QL, in a random order among themselves. */
static void render_agg(char *out, size_t cap, size_t *at)
{
    int part, k, first = (int)(rnd() % 3), hat = 1 + (int)(rnd() % 3), items = 0, had = 0;
    size_t start = *at;
#define APUT(...) (*at += (size_t)snprintf(out + *at, cap - *at, __VA_ARGS__))
    for (part = 0; part < 3; part++) {
        if (part == hat && ag_hroot >= 0 && *at > start) { /* never first: a path there */
            APUT(" having ");
            render_having(ag_hroot, out, cap, at);
            had = 1;
        }
        switch ((part + first) % 3) {
        case 0:
            for (k = 0; k < ag_ngrp; k++) {
                APUT("%s", k ? ", " : rnd() % 2 ? " group by " : "\nGROUP  BY ");
                if (ag_gx[k] >= 0) {
                    render_x(ag_gx[k], 1, out, cap, at);
                    APUT(" as h%d", k);
                } else {
                    APUT("%s", paths[ag_grp[k]]);
                }
            }
            break;
        case 1:
            for (k = 0; k < ag_ngrp; k++) /* plain items: group paths (or names) */
                if (ag_gsel[k]) {
                    if (ag_gx[k] >= 0)
                        APUT("%sh%d", items++ ? ", " : " select ", k);
                    else
                        APUT("%s%s", items++ ? ", " : " select ", paths[ag_grp[k]]);
                    if (ag_gsel[k] == 2)
                        APUT(" as %s", ag_name[k]);
                }
            for (k = 0; k < ag_nagg; k++) {
                const char *nm = ag_name[ag_ngrp + k];
                APUT("%s", items++ ? ", " : rnd() % 2 ? " select " : " Select\t");
                if (ag_ax[k] >= 0) {
                    APUT("%s(%s", ag_word[ag_kind[k]],
                         ag_kind[k] == HXQ_AGG_COUNT_DISTINCT ? "distinct " : "");
                    render_x(ag_ax[k], 1, out, cap, at);
                    APUT(")");
                } else if (ag_path[k] < 0)
                    APUT("%s(*)", rnd() % 2 ? "count" : "COUNT");
                else
                    APUT(ag_kind[k] == HXQ_AGG_COUNT_DISTINCT
                             ? (rnd() % 2 ? "%s(distinct %s)" : "%s( DISTINCT\t%s )")
                             : "%s( %s )",
                         ag_word[ag_kind[k]], paths[ag_path[k]]);
                if (nm[0] == 'x')
                    APUT(" as %s", nm);
            }
            for (k = 0; k < ag_nitem; k++) {
                APUT("%s", items++ ? ", " : " select ");
                render_x(ag_ix[k], 1, out, cap, at);
                APUT(" as y%d", k);
            }
            break;
        default:
            for (k = 0; k < ag_nord; k++) {
                APUT("%s", k ? ", " : " order by ");
                if (ag_ox[k] >= 0)
                    render_x(ag_ox[k], 1, out, cap, at);
                else
                    APUT("%s", ag_key[ag_ocol[k]]);
                APUT("%s", ag_odesc[k] ? " desc" : "");
            }
            break;
        }
    }
    if (!had && ag_hroot >= 0) {
        APUT(" having ");
        render_having(ag_hroot, out, cap, at);
    }
#undef APUT
}

/* The canonical form of pool value k: the first of its rank. */
static void canon_pool(int k, uint8_t *out, size_t *n)
{
    wbuf w;
    hxq_buf b;
    int r = 0;
    while (pool[r].rank != pool[k].rank)
        r++;
    w.n = 0;
    w_value(&w, r);
    hxq__buf_init(&b, qm_mem());
    HXREQUIRE_EQ_INT(hxq__cbor_canon(qm_mem(), w.b, w.n, 8, &b, NULL), HXQ_OK);
    HXREQUIRE(b.n <= 48);
    memcpy(out, b.p, b.n);
    *n = b.n;
    hxq__buf_free(&b);
}

static void put_uint_head(uint8_t *out, size_t *n, int major, uint64_t v)
{
    hxq_buf b;
    hxq__buf_init(&b, qm_mem());
    hxq__cbor_put_head(&b, (uint8_t)major, v);
    memcpy(out, b.p, b.n);
    *n = b.n;
    hxq__buf_free(&b);
}

/* A value's canonical bytes (as rows show it). */
static void qv_bytes(const qv *v, uint8_t *out, size_t *n)
{
    if (v->pool >= 0) {
        canon_pool(v->pool, out, n);
    } else if (v->cls == 3) { /* (the model's numbers are written as rows write them) */
        if (v->num.t == 'f')
            *n = hxq__cbor_float_bytes(v->num.f, out);
        else if (v->num.t == 'u' || v->num.i >= 0)
            put_uint_head(out, n, 0, v->num.t == 'u' ? v->num.u : (uint64_t)v->num.i);
        else
            put_uint_head(out, n, 1, (uint64_t)(-(v->num.i + 1)));
    } else { /* computed text */
        size_t h;
        put_uint_head(out, &h, 3, v->tn);
        memcpy(out + h, v->text, v->tn);
        *n = h + v->tn;
    }
}

static int col_cmp(const mrow *a, const mrow *b, int c)
{
    if (a->miss[c] || b->miss[c])
        return a->miss[c] == b->miss[c] ? 0 : a->miss[c] ? -1 : 1; /* missing first */
    return hxq__cbor_cmp(a->col[c], a->coln[c], b->col[c], b->coln[c]);
}

static int row_order(const void *pa, const void *pb)
{
    const mrow *a = (const mrow *)pa, *b = (const mrow *)pb;
    int k, c;
    for (k = 0; k < ag_nord; k++) {
        c = ag_ox[k] >= 0 ? qv_order(&a->ov[k], &b->ov[k]) : col_cmp(a, b, ag_ocol[k]);
        if (ag_odesc[k])
            c = -c;
        if (c)
            return c;
    }
    for (k = 0; k < ag_ngrp; k++)
        if ((c = qv_order(&a->gv[k], &b->gv[k])) != 0)
            return c;
    return 0;
}

/* A count as a value. */
static qv qv_count(uint64_t v)
{
    exr n;
    memset(&n, 0, sizeof n);
    n.t = 'i';
    n.i = (int64_t)v;
    return qv_num(n);
}

/* The model's rows for filter m (all for m < 0) over ms: ag_rows[0..n). */
static int m_agg(const mdoc *ms, int m)
{
    enum { NA = MAXA + MAXH };
    static hxq_xsum xs[MAXROWS][NA];
    static uint64_t cnt[MAXROWS][NA];
    static qv best[MAXROWS][NA];
    static struct /* count(distinct): the canonical values met */
    {
        int g, k;
        uint8_t b[48];
        size_t n;
    } dv[NDOC * NA];
    int nd = 0, ng = 0, na = ag_nagg + ag_nhid, nc = ag_icol(ag_nitem), i, k, g, j;
    qm_colv = ag_colv;
    if (ag_ngrp == 0) {
        ng = 1;
        memset(&ag_rows[0], 0, sizeof ag_rows[0]);
    }
    for (g = 0; g < MAXROWS; g++)
        for (k = 0; k < NA; k++) {
            hxq__xsum_init(&xs[g][k]);
            cnt[g][k] = 0;
            best[g][k] = qv_missing();
        }
    for (i = 0; i < NDOC; i++) {
        const mdoc *d = &ms[i];
        qv r[MAXG];
        if (!qm_live(d) || (m >= 0 && !m_eval(m, d)))
            continue;
        for (k = 0; k < ag_ngrp; k++)
            r[k] = ag_gx[k] >= 0              ? m_xeval(ag_gx[k], d)
                   : d->f[ag_grp[k]] >= 0     ? qv_pool(d->f[ag_grp[k]])
                                              : qv_missing();
        for (g = 0; g < ng; g++) {
            for (k = 0; k < ag_ngrp && qv_order(&ag_rows[g].gv[k], &r[k]) == 0; k++)
                ;
            if (k == ag_ngrp)
                break;
        }
        if (g == ng) {
            memset(&ag_rows[g], 0, sizeof ag_rows[g]);
            for (k = 0; k < ag_ngrp; k++)
                ag_rows[g].gv[k] = r[k];
            ng++;
        }
        for (k = 0; k < na; k++) {
            qv v;
            if (ag_ax[k] < 0 && ag_path[k] < 0) { /* count(*) */
                cnt[g][k]++;
                continue;
            }
            v = ag_ax[k] >= 0               ? m_xeval(ag_ax[k], d)
                : d->f[ag_path[k]] >= 0     ? qv_pool(d->f[ag_path[k]])
                                            : qv_missing();
            if (!v.cls)
                continue;
            if (ag_kind[k] == HXQ_AGG_COUNT) {
                cnt[g][k]++;
            } else if (ag_kind[k] == HXQ_AGG_COUNT_DISTINCT) {
                uint8_t b[48];
                size_t n;
                qv_bytes(&v, b, &n);
                for (j = 0; j < nd; j++)
                    if (dv[j].g == g && dv[j].k == k && dv[j].n == n && memcmp(dv[j].b, b, n) == 0)
                        break;
                if (j == nd) {
                    dv[nd].g = g;
                    dv[nd].k = k;
                    memcpy(dv[nd].b, b, n);
                    dv[nd++].n = n;
                    cnt[g][k]++;
                }
            } else if (ag_kind[k] == HXQ_AGG_SUM || ag_kind[k] == HXQ_AGG_AVG) {
                uint8_t b[48];
                size_t n;
                hxq_status s;
                if (v.cls != 3)
                    continue;
                if (v.pool >= 0) { /* a document's own value: a double stays one */
                    wbuf w;
                    w.n = 0;
                    w_value(&w, v.pool);
                    memcpy(b, w.b, w.n);
                    n = w.n;
                } else {
                    qv_bytes(&v, b, &n);
                }
                s = hxq__xsum_add(qm_mem(), &xs[g][k], b, n);
                HXREQUIRE(s == HXQ_OK);
            } else if (!best[g][k].cls ||
                       (ag_kind[k] == HXQ_AGG_MIN ? qv_order(&v, &best[g][k]) < 0
                                                  : qv_order(&v, &best[g][k]) > 0)) {
                best[g][k] = v;
            }
        }
    }
    for (g = 0; g < ng; g++) {
        mrow *row = &ag_rows[g];
        hxq_buf t, out;
        int present = 0;
        for (k = 0; k < ag_ngrp; k++)
            row->cv[k] = row->gv[k];
        for (k = 0; k < na; k++) {
            qv *v = &row->cv[ag_ngrp + k];
            if (ag_kind[k] == 0 || ag_kind[k] == HXQ_AGG_COUNT_DISTINCT) {
                *v = qv_count(cnt[g][k]);
            } else if (ag_kind[k] == HXQ_AGG_SUM) {
                int64_t si;
                uint64_t ui;
                exr n;
                int kind;
                memset(&n, 0, sizeof n);
                kind = hxq__xsum_result(&xs[g][k], &si, &ui, &n.f);
                if (kind == 0) {
                    n.t = 'i';
                    n.i = si;
                } else if (kind == 1) {
                    n.t = 'u';
                    n.u = ui;
                } else {
                    n.t = 'f'; /* a double, even when integral */
                }
                *v = qv_num(n);
            } else if (ag_kind[k] == HXQ_AGG_AVG) {
                exr n;
                memset(&n, 0, sizeof n);
                n.t = 'f';
                if (xs[g][k].n) {
                    n.f = hxq__xsum_mean(&xs[g][k]);
                    *v = qv_num(n);
                } else {
                    *v = qv_pool(0);
                }
            } else {
                *v = best[g][k].cls ? best[g][k] : qv_pool(0);
            }
            hxq__xsum_free(qm_mem(), &xs[g][k]);
        }
        ag_cur = row; /* the items, of the groups and aggregates */
        for (j = 0; j < ag_nitem; j++)
            row->cv[ag_icol(j)] = m_xeval(ag_ix[j], NULL);
        for (k = 0; k < ag_nord; k++)
            if (ag_ox[k] >= 0)
                row->ov[k] = m_xeval(ag_ox[k], NULL);
        for (j = 0; j < nc; j++) {
            row->miss[j] = !row->cv[j].cls;
            if (!row->miss[j])
                qv_bytes(&row->cv[j], row->col[j], &row->coln[j]);
        }
        /* the row: a canonical map of the fields shown */
        for (j = 0; j < nc; j++)
            present += !row->miss[j] && ag_name[j][0];
        hxq__buf_init(&t, qm_mem());
        hxq__cbor_put_head(&t, 5, (uint64_t)present);
        for (j = 0; j < nc; j++) {
            if (row->miss[j] || !ag_name[j][0])
                continue;
            hxq__cbor_put_head(&t, 3, strlen(ag_name[j]));
            hxq__buf_put(&t, ag_name[j], strlen(ag_name[j]));
            hxq__buf_put(&t, row->col[j], row->coln[j]);
        }
        hxq__buf_init(&out, qm_mem());
        HXREQUIRE_EQ_INT(hxq__cbor_canon(qm_mem(), t.p, t.n, 8, &out, NULL), HXQ_OK);
        HXREQUIRE(out.n <= sizeof row->b);
        memcpy(row->b, out.p, out.n);
        row->n = out.n;
        hxq__buf_free(&t);
        hxq__buf_free(&out);
    }
    if (ag_hroot >= 0) { /* having: only the rows it holds for */
        int kept = 0;
        for (g = 0; g < ng; g++)
            if (m_having(ag_hroot, &ag_rows[g]))
                ag_rows[kept++] = ag_rows[g];
        ng = kept;
    }
    qsort(ag_rows, (size_t)ng, sizeof *ag_rows, row_order);
    return ng;
}

/* A row (or document) as hex, for messages. */
static const char *hexof(const uint8_t *p, size_t n)
{
    static char out[1100];
    size_t k;
    for (k = 0; k < n && k < 512; k++)
        sprintf(out + 2 * k, "%02x", p[k]);
    out[2 * k] = 0;
    return out;
}

#endif /* HXQ_TEST_AGG_MODEL_H */
