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
#define AG_MAXC (MAXG + MAXA)
#define MAXROWS (NDOC + 1)

static int ag_ngrp, ag_grp[MAXG];
static int ag_nagg, ag_kind[MAXA], ag_path[MAXA]; /* path -1: count(*) */
static int ag_nord, ag_ocol[2], ag_odesc[2];
static char ag_name[AG_MAXC][16]; /* each row field's name */
static char ag_key[AG_MAXC][20];  /* ... as an order key (quoted when it must be) */
static const char *const ag_word[5] = { "count", "sum", "min", "max", "avg" };
/* The next query's shape (then back to 0): 0 any; 1 min or max alone, of
 * paths[ag_shape_path]; 2 count(*) alone, once or more (milestone 50's
 * plans answer those from an index's end, or the collection's count). */
static int ag_shape, ag_shape_path;

typedef struct mrow
{
    uint8_t b[512];
    size_t n;
    uint8_t col[AG_MAXC][48];
    size_t coln[AG_MAXC];
    int miss[AG_MAXC];
    int grank[MAXG];
} mrow;

static mrow ag_rows[MAXROWS];

static hxq_mem *qm_mem(void)
{
    static hxq_mem m;
    hxq__mem_init(&m, NULL);
    return &m;
}

/* A random aggregate spec, built into q; at least one group or aggregate. */
static void gen_agg(hxq_query *q)
{
    int k, j;
    do {
        ag_ngrp = (int)(rnd() % (MAXG + 1));
        ag_nagg = (int)(rnd() % (MAXA + 1));
    } while (ag_ngrp + ag_nagg == 0);
    if (ag_shape) {
        ag_ngrp = 0;
        ag_nagg = ag_shape == 1 ? 1 : 1 + (int)(rnd() % MAXA);
    }
    for (k = 0; k < ag_ngrp; k++) {
        do
            ag_grp[k] = (int)(rnd() % NPATH);
        while (k == 1 && ag_grp[1] == ag_grp[0]);
        snprintf(ag_name[k], sizeof ag_name[k], "%s", paths[ag_grp[k]]);
        snprintf(ag_key[k], sizeof ag_key[k], "%s", paths[ag_grp[k]]);
        HXREQUIRE_EQ_INT(hxq_query_group(q, paths[ag_grp[k]]), HXQ_OK);
    }
    for (k = 0; k < ag_nagg; k++) {
        char *nm = ag_name[ag_ngrp + k];
        int alias, dup;
        do {
            ag_kind[k] = (int)(rnd() % 5);
            ag_path[k] = ag_kind[k] == 0 && rnd() % 2 ? -1 : (int)(rnd() % NPATH);
            if (ag_shape == 1) {
                ag_kind[k] = HXQ_AGG_MIN + (int)(rnd() % 2);
                ag_path[k] = ag_shape_path;
            } else if (ag_shape == 2) {
                ag_kind[k] = HXQ_AGG_COUNT;
                ag_path[k] = -1;
            }
            alias = rnd() % 3 == 0;
            if (alias)
                snprintf(nm, 16, "x%d", k);
            else if (ag_path[k] < 0)
                snprintf(nm, 16, "count(*)");
            else
                snprintf(nm, 16, "%s(%s)", ag_word[ag_kind[k]], paths[ag_path[k]]);
            dup = 0;
            for (j = 0; j < ag_ngrp + k; j++)
                dup |= strcmp(ag_name[j], nm) == 0;
        } while (dup);
        snprintf(ag_key[ag_ngrp + k], 20, alias ? "%s" : "\"%s\"", nm);
        HXREQUIRE_EQ_INT(hxq_query_agg(q, (hxq_agg)ag_kind[k],
                                       ag_path[k] < 0 ? NULL : paths[ag_path[k]],
                                       alias ? nm : NULL),
                         HXQ_OK);
    }
    ag_nord = (int)(rnd() % 3);
    for (k = 0; k < ag_nord; k++) {
        ag_ocol[k] = (int)(rnd() % (uint32_t)(ag_ngrp + ag_nagg));
        ag_odesc[k] = (int)(rnd() % 2);
        HXREQUIRE_EQ_INT(hxq_query_order(q, ag_key[ag_ocol[k]], ag_odesc[k]), HXQ_OK);
    }
    ag_shape = 0;
}

/* The clauses in the QL, in a random order among themselves. */
static void render_agg(char *out, size_t cap, size_t *at)
{
    int part, k, first = (int)(rnd() % 3);
#define APUT(...) (*at += (size_t)snprintf(out + *at, cap - *at, __VA_ARGS__))
    for (part = 0; part < 3; part++) {
        switch ((part + first) % 3) {
        case 0:
            for (k = 0; k < ag_ngrp; k++)
                APUT("%s%s", k ? ", " : rnd() % 2 ? " group by " : "\nGROUP  BY ",
                     paths[ag_grp[k]]);
            break;
        case 1:
            for (k = 0; k < ag_nagg; k++) {
                const char *nm = ag_name[ag_ngrp + k];
                APUT("%s", k ? ", " : rnd() % 2 ? " select " : " Select\t");
                if (ag_path[k] < 0)
                    APUT("%s(*)", rnd() % 2 ? "count" : "COUNT");
                else
                    APUT("%s( %s )", ag_word[ag_kind[k]], paths[ag_path[k]]);
                if (nm[0] == 'x')
                    APUT(" as %s", nm);
            }
            break;
        default:
            for (k = 0; k < ag_nord; k++)
                APUT("%s%s%s", k ? ", " : " order by ", ag_key[ag_ocol[k]],
                     ag_odesc[k] ? " desc" : "");
            break;
        }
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

static void put_dbl(uint8_t *out, size_t *n, double d)
{
    uint64_t u;
    int i;
    memcpy(&u, &d, 8);
    out[0] = 0xFB;
    for (i = 0; i < 8; i++)
        out[1 + i] = (uint8_t)(u >> (8 * (7 - i)));
    *n = 9;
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
        c = col_cmp(a, b, ag_ocol[k]);
        if (ag_odesc[k])
            c = -c;
        if (c)
            return c;
    }
    for (k = 0; k < ag_ngrp; k++)
        if (a->grank[k] != b->grank[k])
            return a->grank[k] < b->grank[k] ? -1 : 1;
    return 0;
}

/* The model's rows for filter m (all for m < 0) over ms: ag_rows[0..n). */
static int m_agg(const mdoc *ms, int m)
{
    static hxq_xsum xs[MAXROWS][MAXA];
    static uint64_t cnt[MAXROWS][MAXA];
    static int best[MAXROWS][MAXA];
    int ng = 0, i, k, g, j;
    if (ag_ngrp == 0) {
        ng = 1;
        memset(&ag_rows[0], 0, sizeof ag_rows[0]);
    }
    for (g = 0; g < MAXROWS; g++)
        for (k = 0; k < MAXA; k++) {
            hxq__xsum_init(&xs[g][k]);
            cnt[g][k] = 0;
            best[g][k] = -1;
        }
    for (i = 0; i < NDOC; i++) {
        const mdoc *d = &ms[i];
        int r[MAXG];
        if (!qm_live(d) || (m >= 0 && !m_eval(m, d)))
            continue;
        for (k = 0; k < ag_ngrp; k++)
            r[k] = d->f[ag_grp[k]] < 0 ? -1 : pool[d->f[ag_grp[k]]].rank;
        for (g = 0; g < ng; g++) {
            for (k = 0; k < ag_ngrp && ag_rows[g].grank[k] == r[k]; k++)
                ;
            if (k == ag_ngrp)
                break;
        }
        if (g == ng) {
            memset(&ag_rows[g], 0, sizeof ag_rows[g]);
            for (k = 0; k < ag_ngrp; k++) {
                ag_rows[g].grank[k] = r[k];
                ag_rows[g].miss[k] = r[k] < 0;
                if (r[k] >= 0)
                    canon_pool(d->f[ag_grp[k]], ag_rows[g].col[k], &ag_rows[g].coln[k]);
            }
            ng++;
        }
        for (k = 0; k < ag_nagg; k++) {
            int f = ag_path[k] < 0 ? -2 : d->f[ag_path[k]];
            if (f == -1)
                continue;
            if (ag_kind[k] == 0)
                cnt[g][k]++;
            else if (ag_kind[k] == 1 || ag_kind[k] == 4) {
                wbuf w;
                hxq_status s;
                w.n = 0;
                w_value(&w, f);
                s = hxq__xsum_add(qm_mem(), &xs[g][k], w.b, w.n);
                HXREQUIRE(s == HXQ_OK || s == HXQ_NOT_FOUND);
            } else if (best[g][k] < 0 ||
                       (ag_kind[k] == 2 ? pool[f].rank < pool[best[g][k]].rank
                                        : pool[f].rank > pool[best[g][k]].rank)) {
                best[g][k] = f;
            }
        }
    }
    for (g = 0; g < ng; g++) {
        mrow *row = &ag_rows[g];
        hxq_buf t, out;
        int present = 0;
        for (k = 0; k < ag_nagg; k++) {
            int c = ag_ngrp + k;
            uint8_t *o = row->col[c];
            size_t *on = &row->coln[c];
            row->miss[c] = 0;
            if (ag_kind[k] == 0) {
                put_uint_head(o, on, 0, cnt[g][k]);
            } else if (ag_kind[k] == 1) {
                int64_t si;
                uint64_t ui;
                double d;
                int kind = hxq__xsum_result(&xs[g][k], &si, &ui, &d);
                if (kind == 0)
                    put_uint_head(o, on, si < 0 ? 1 : 0,
                                  si < 0 ? (uint64_t)(-(si + 1)) : (uint64_t)si);
                else if (kind == 1)
                    put_uint_head(o, on, 0, ui);
                else
                    put_dbl(o, on, d);
            } else if (ag_kind[k] == 4) {
                if (xs[g][k].n)
                    put_dbl(o, on, hxq__xsum_mean(&xs[g][k]));
                else
                    o[0] = 0xF6, *on = 1;
            } else if (best[g][k] >= 0) {
                canon_pool(best[g][k], o, on);
            } else {
                o[0] = 0xF6, *on = 1;
            }
            hxq__xsum_free(qm_mem(), &xs[g][k]);
        }
        /* the row: a canonical map; doubles made short in the columns too,
         * so the order compares what the row has */
        for (j = 0; j < ag_ngrp + ag_nagg; j++) {
            if (row->miss[j])
                continue;
            hxq__buf_init(&out, qm_mem());
            HXREQUIRE_EQ_INT(hxq__cbor_canon(qm_mem(), row->col[j], row->coln[j], 8, &out, NULL),
                             HXQ_OK);
            memcpy(row->col[j], out.p, out.n);
            row->coln[j] = out.n;
            hxq__buf_free(&out);
            present++;
        }
        hxq__buf_init(&t, qm_mem());
        hxq__cbor_put_head(&t, 5, (uint64_t)present);
        for (j = 0; j < ag_ngrp + ag_nagg; j++) {
            if (row->miss[j])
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
