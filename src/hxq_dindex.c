/*
 * hxq_dindex.c - secondary indexes (Phase 3): the ordered structure, the
 * order-preserving keys, building an index from the store, reading the
 * declarations from a collection's metadata, and keeping built indexes
 * in step with document writes.
 *
 * The structure is hxds' AVL tree (hxds_tree) over a pool of nodes that
 * doubles as it fills. Each entry is a 16-byte key and a record offset,
 * ordered by both. A free node is made sure of before each write
 * (hxq__docs_ix_prepare), so the insert after the KV write cannot fail.
 *
 * Keys: byte 0 is the class (0 for a missing value, then the classes in
 * their order), then:
 *   booleans  1 byte (0, 1);
 *   numbers   the value as a double, 8 bytes, ordered as unsigned integers
 *             (-0.0 as 0; NaN above everything); integers round to the
 *             nearest double, so two may share a key;
 *   text and  the first 14 bytes, zero-padded, then the length (255 when
 *   bytes     over 14), which orders as the values do;
 *   arrays,   nothing more.
 *   maps
 * Equal values get equal keys and a < b gives key(a) <= key(b): a range of
 * keys holds every document whose value is in the range, and perhaps
 * some others, which the query's filter then drops.
 *
 * Multikey indexes (format 10.0): one path of an index may have [*]. A
 * document then has an entry for each distinct key among the values it
 * reaches there (the other paths' keys with it), or one with that path
 * missing if it reaches none; so it may be in a range several times.
 *
 * Format 12.0: a part of an index may be an expression, and an index may
 * have a filter (a partial index: a document that does not satisfy it has
 * no entry). Both are kept as a small query of the index's own (x->q),
 * evaluated by hxq_query.c.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_doc_internal.h"

#ifdef HXQ_ENABLE_DOCS

#include <string.h>

#include "hxds_tree.h"

#define FIRST_NODES 64 /* an index's first pool; it doubles as it fills */

/* An entry: the key (w bytes), then the offset (8 bytes, as in memory). */
struct hxq__dix
{
    hxds_tree t;     /* AVL, over pool */
    uint8_t *pool;
    size_t bytes;    /* the pool's size */
    size_t w;        /* the key's width: 16 a path */
};

#define ENTRY_MAX (HXQ_IKEY_MAX + 8)

/* ---- keys ------------------------------------------------------------------------------ */

static void put_be64(uint8_t *p, uint64_t v)
{
    int i;
    for (i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * (7 - i)));
}

static void num_key(double d, uint8_t *p)
{
    uint64_t u;
    if (d != d) {
        memset(p, 0xFF, 8);
        return;
    }
    if (d == 0)
        d = 0; /* -0.0 too */
    memcpy(&u, &d, 8);
    u = (u >> 63) ? ~u : u | 0x8000000000000000ull;
    put_be64(p, u);
}

void hxq__ikey_item(const uint8_t *item, uint8_t k[HXQ_IKEY])
{
    hxq_chead h;
    size_t n;
    memset(k, 0, HXQ_IKEY);
    if (!item)
        return; /* missing: class 0 */
    k[0] = (uint8_t)hxq__cbor_class(item);
    if (hxq__cbor_head(item, 9, &h) != HXQ_OK) /* a head is at most 9 bytes */
        return;
    switch (k[0]) {
    case HXQ_CL_BOOL:
        k[1] = h.ai == 21;
        break;
    case HXQ_CL_NUM:
        if (h.major == 0)
            num_key((double)h.arg, k + 1);
        else if (h.major == 1)
            num_key(h.arg == UINT64_MAX ? -((double)h.arg + 1.0) : -(double)(h.arg + 1), k + 1);
        else
            num_key(hxq__cbor_float(&h), k + 1);
        break;
    case HXQ_CL_TEXT:
    case HXQ_CL_BYTES:
        n = h.arg < 14 ? (size_t)h.arg : 14;
        memcpy(k + 1, item + h.len, n);
        k[15] = h.arg <= 14 ? (uint8_t)h.arg : 255;
        break;
    default:
        break;
    }
}

int hxq__ikey_value(const uint8_t k[HXQ_IKEY], uint8_t v[HXQ_IVAL_MAX], size_t *n)
{
    uint64_t u = 0, m;
    double d;
    int i, w;
    *n = 0;
    switch (k[0]) {
    case 0:
        return 1; /* missing */
    case HXQ_CL_NULL:
        v[0] = 0xF6;
        *n = 1;
        return 1;
    case HXQ_CL_BOOL:
        v[0] = k[1] ? 0xF5 : 0xF4;
        *n = 1;
        return 1;
    case HXQ_CL_TEXT:
    case HXQ_CL_BYTES:
        if (k[15] > 14)
            return 0;
        v[0] = (uint8_t)((k[0] == HXQ_CL_TEXT ? 0x60 : 0x40) | k[15]);
        memcpy(v + 1, k + 1, k[15]);
        *n = 1 + (size_t)k[15];
        return 1;
    case HXQ_CL_NUM:
        break;
    default:
        return 0;
    }
    for (i = 0; i < 8; i++)
        u = u << 8 | k[1 + i];
    if (u == UINT64_MAX) {
        u = 0x7FF8000000000000ull; /* NaN */
    } else {
        u = (u >> 63) ? u & 0x7FFFFFFFFFFFFFFFull : ~u;
        memcpy(&d, &u, 8);
        if (!(d > -9007199254740992.0 && d < 9007199254740992.0))
            return 0; /* integers past 2^53 share keys */
        if (d == (double)(int64_t)d) { /* an integer, as canonical values are */
            m = d < 0 ? (uint64_t)(-(int64_t)d - 1) : (uint64_t)d;
            w = m < 24 ? 0 : m <= 0xFF ? 1 : m <= 0xFFFF ? 2 : m <= 0xFFFFFFFFu ? 4 : 8;
            v[0] = (uint8_t)((d < 0 ? 0x20 : 0) |
                             (w == 0 ? m : w == 1 ? 24 : w == 2 ? 25 : w == 4 ? 26 : 27));
            for (i = 0; i < w; i++)
                v[1 + i] = (uint8_t)(m >> (8 * (w - 1 - i)));
            *n = 1 + (size_t)w;
            return 1;
        }
    }
    v[0] = 0xFB;
    put_be64(v + 1, u);
    *n = 9;
    return 1;
}

hxq_status hxq__ikey_doc(const uint8_t *doc, size_t n, const hxq_path *path,
                         uint8_t k[HXQ_IKEY])
{
    size_t at, size;
    hxq_status s = hxq__cbor_find(doc, n, path, &at, &size);
    if (s == HXQ_NOT_FOUND) {
        hxq__ikey_item(NULL, k);
        return HXQ_OK;
    }
    if (s != HXQ_OK)
        return s;
    hxq__ikey_item(doc + at, k);
    return HXQ_OK;
}

/* ---- the structure ---------------------------------------------------------------------- */

/* Entries order by key, then offset (so every entry is distinct). */
static int dent_cmp(const void *pa, const void *pb, void *user)
{
    const uint8_t *a = (const uint8_t *)pa, *b = (const uint8_t *)pb;
    size_t w = ((const hxq__dix *)user)->w;
    uint64_t ao, bo;
    int r = memcmp(a, b, w);
    if (r)
        return r;
    memcpy(&ao, a + w, 8);
    memcpy(&bo, b + w, 8);
    return ao < bo ? -1 : ao > bo;
}

static void dent_make(uint8_t *e, const uint8_t *k, size_t w, uint64_t off)
{
    memcpy(e, k, w);
    memcpy(e + w, &off, 8);
}

/* An empty index of keys w bytes wide. */
static hxq__dix *dix_new(hxq_mem *mem, size_t w)
{
    hxq__dix *x = (hxq__dix *)hxq__alloc(mem, sizeof *x);
    if (!x)
        return NULL;
    x->w = w;
    x->bytes = hxds_tree_pool_bytes(FIRST_NODES, w + 8);
    x->pool = (uint8_t *)hxq__alloc(mem, x->bytes);
    if (!x->pool || !hxds_tree_init_user(&x->t, HXDS_TREE_AVL, dent_cmp, x, x->pool, x->bytes,
                                         w + 8)) {
        if (x->pool)
            hxq__free(mem, x->pool, x->bytes);
        hxq__free(mem, x, sizeof *x);
        return NULL;
    }
    return x;
}

static void dix_free(hxq_mem *mem, hxq__dix *x)
{
    if (!x)
        return;
    hxq__free(mem, x->pool, x->bytes);
    hxq__free(mem, x, sizeof *x);
}

/* Room for `need` inserts: free nodes, the pool doubled until there are. */
static hxq_status dix_reserve_n(hxq_mem *mem, hxq__dix *x, size_t need)
{
    size_t cap = hxds_tree_capacity(&x->t), cnt = hxds_tree_count(&x->t), ncap, nbytes;
    uint8_t *np;
    if (cap - cnt >= need)
        return HXQ_OK;
    for (ncap = cap; ncap - cnt < need;) {
        if (ncap > (size_t)-1 / 2)
            return HXQ_E_NOMEM;
        ncap *= 2;
    }
    /* checked before the realloc, so the grow below cannot refuse */
    if (ncap >= HXDS_TREE_NIL || ncap > (size_t)-1 / (x->t.stride))
        return HXQ_E_NOMEM;
    nbytes = hxds_tree_pool_bytes(ncap, x->w + 8);
    np = (uint8_t *)hxq__realloc(mem, x->pool, x->bytes, nbytes);
    if (!np)
        return HXQ_E_NOMEM;
    x->pool = np;
    x->bytes = nbytes;
    hxds_tree_grow(&x->t, np, nbytes);
    return HXQ_OK;
}

/* Room for one insert. */
static hxq_status dix_reserve(hxq_mem *mem, hxq__dix *x)
{
    return dix_reserve_n(mem, x, 1);
}

/* After dix_reserve: cannot fail (the offset makes every entry new). */
static void dix_insert(hxq__dix *x, const uint8_t *k, uint64_t off)
{
    uint8_t e[ENTRY_MAX];
    dent_make(e, k, x->w, off);
    hxds_tree_insert(&x->t, e);
}

/* Remove (k, off) if there; 1 if it was. Never allocates. */
static int dix_remove(hxq__dix *x, const uint8_t *k, uint64_t off)
{
    uint8_t e[ENTRY_MAX];
    dent_make(e, k, x->w, off);
    return hxds_tree_remove(&x->t, e, NULL);
}

hxq__ixpos hxq__dix_lower(const hxq__dix *x, const uint8_t *k)
{
    hxq__ixpos p;
    uint8_t e[ENTRY_MAX];
    dent_make(e, k, x->w, 0); /* before every entry with this key */
    p.node = hxds_tree_lower_bound(&x->t, e);
    return p;
}

hxq__ixpos hxq__dix_upper(const hxq__dix *x, const uint8_t *k)
{
    hxq__ixpos p;
    uint8_t e[ENTRY_MAX];
    dent_make(e, k, x->w, UINT64_MAX); /* after every entry with this key */
    p.node = hxds_tree_upper_bound(&x->t, e);
    return p;
}

int hxq__dix_at(const hxq__dix *x, hxq__ixpos pos, uint8_t *k, uint64_t *off)
{
    uint8_t e[ENTRY_MAX];
    if (pos.node == HXDS_TREE_NIL || !hxds_tree_get(&x->t, pos.node, e))
        return 0;
    memcpy(k, e, x->w);
    if (off)
        memcpy(off, e + x->w, 8);
    return 1;
}

size_t hxq__dix_width(const hxq__dix *x)
{
    return x->w;
}

void hxq__dix_next(const hxq__dix *x, hxq__ixpos *pos)
{
    if (pos->node != HXDS_TREE_NIL)
        pos->node = hxds_tree_next(&x->t, pos->node);
}

int hxq__dix_prev(const hxq__dix *x, hxq__ixpos *pos)
{
    uint32_t n = pos->node == HXDS_TREE_NIL ? hxds_tree_rbegin(&x->t)
                                            : hxds_tree_prev(&x->t, pos->node);
    if (n == HXDS_TREE_NIL)
        return 0;
    pos->node = n;
    return 1;
}

size_t hxq__dix_count(const hxq__dix *x)
{
    return hxds_tree_count(&x->t);
}

/* ---- per collection --------------------------------------------------------------------- */

void hxq__docs_ix_free(hxq_docs *d, hxq__collection *c)
{
    uint32_t i;
    for (i = 0; i < c->nix; i++) {
        hxq__cindex *x = &c->ix[i];
        dix_free(d->mem, x->ix);
        dix_free(d->mem, x->mapped);
        hxq__ix_decl_free(d->mem, x);
    }
    hxq__free(d->mem, c->ix, (size_t)c->cix * sizeof *c->ix);
    c->ix = NULL;
    c->nix = c->cix = 0;
}

void hxq__docs_ix_unbuild_one(hxq_docs *d, hxq__cindex *x)
{
    dix_free(d->mem, x->ix);
    x->ix = NULL;
    x->loaded = 0;
}

static void unbuild(hxq_docs *d, hxq__collection *c)
{
    uint32_t i;
    for (i = 0; i < c->nix; i++)
        hxq__docs_ix_unbuild_one(d, &c->ix[i]);
}

void hxq__docs_ix_unbuild(hxq_docs *d)
{
    uint32_t i;
    for (i = 0; i < d->n; i++)
        unbuild(d, &d->c[i]);
}

/* The entries of c's documents into each fresh[i] (i < n) that is not
 * NULL, by the paths of xs[i]. */
static hxq_status fill(hxq_docs *d, const hxq__collection *c, hxq__cindex *const *xs,
                       hxq__dix **fresh, uint32_t n)
{
    uint32_t i;
    hxq_iter *it = NULL;
    hxq_buf v, keys;
    const void *kp;
    uint32_t kl, vl;
    hxq_status s;
    hxq__buf_init(&v, d->mem);
    hxq__buf_init(&keys, d->mem);
    s = hxq__docs_iter(d, c->name, c->len, 1, &it); /* expired ones too */
    while (s == HXQ_OK && (s = hxq_iter_next(it, &kp, &kl, &vl)) == HXQ_OK) {
        uint64_t off = hxq__iter_offset(it);
        if (!hxq__docs_in_coll((const uint8_t *)kp, kl, c->name, c->len))
            continue;
        v.n = 0;
        if (hxq__buf_reserve(&v, vl ? vl : 1) != 0) {
            s = HXQ_E_NOMEM;
            break;
        }
        s = hxq_iter_value(it, v.p, vl, &vl);
        for (i = 0; s == HXQ_OK && i < n; i++) {
            size_t cnt, e;
            if (!fresh[i])
                continue;
            keys.n = 0;
            s = hxq__ikeys_all(v.p, vl, xs[i], &keys, &cnt);
            if (s == HXQ_E_INVALID)
                s = HXQ_E_CORRUPT;
            if (s == HXQ_OK)
                s = dix_reserve_n(d->mem, fresh[i], cnt);
            for (e = 0; s == HXQ_OK && e < cnt; e++)
                dix_insert(fresh[i], keys.p + e * fresh[i]->w, off);
        }
    }
    if (s == HXQ_NOT_FOUND)
        s = HXQ_OK;
    hxq_iter_close(it);
    hxq__buf_free(&v);
    hxq__buf_free(&keys);
    return s;
}

/* Build c's declared indexes that are not built (unique_only: only the
 * unique ones). */
static hxq_status build(hxq_docs *d, hxq__collection *c, int unique_only)
{
    hxq__dix *fresh[HXQ_MAX_INDEXES];
    hxq__cindex *xs[HXQ_MAX_INDEXES];
    uint32_t i, todo = 0;
    hxq_status s = HXQ_OK;

    memset(fresh, 0, sizeof fresh);
    for (i = 0; i < c->nix; i++)
        xs[i] = &c->ix[i];
    for (i = 0; i < c->nix; i++)
        if (!c->ix[i].ix && (!unique_only || c->ix[i].unique)) {
            fresh[i] = dix_new(d->mem, (size_t)c->ix[i].np * HXQ_IKEY);
            if (!fresh[i]) {
                s = HXQ_E_NOMEM;
                break;
            }
            todo++;
        }
    if (s == HXQ_OK && todo == 0)
        return HXQ_OK;
    if (s == HXQ_OK)
        s = fill(d, c, xs, fresh, c->nix);
    for (i = 0; i < c->nix; i++) {
        if (!fresh[i])
            continue;
        if (s == HXQ_OK) {
            c->ix[i].ix = fresh[i];
            c->ix[i].loaded = 0; /* from the documents */
        }
        else
            dix_free(d->mem, fresh[i]);
    }
    return s;
}

hxq_status hxq__docs_ix_build(hxq_docs *d, hxq__collection *c)
{
    return build(d, c, 0);
}

hxq_status hxq__docs_ix_build_one(hxq_docs *d, const hxq__collection *c, hxq__cindex *x)
{
    hxq__dix *fresh = dix_new(d->mem, (size_t)x->np * HXQ_IKEY);
    hxq_status s;
    if (!fresh)
        return HXQ_E_NOMEM;
    s = fill(d, c, &x, &fresh, 1);
    if (s != HXQ_OK) {
        dix_free(d->mem, fresh);
        return s;
    }
    x->ix = fresh;
    x->loaded = 0;
    return HXQ_OK;
}

/* ---- declarations ---------------------------------------------------------------------- */

static int blank(char ch)
{
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';
}

#define PIECES_DONE ((size_t)-1)

/* "where" at t[i], after a blank, a bracket or a quote, and before
 * something that is no more of a path. */
static int where_at(const char *t, size_t len, size_t i)
{
    static const char w[] = "where";
    size_t k;
    char c;
    if (i == 0 || !(blank(t[i - 1]) || t[i - 1] == ')' || t[i - 1] == ']' || t[i - 1] == '"'))
        return 0;
    for (k = 0; k < 5; k++)
        if (i + k >= len || (t[i + k] | 0x20) != w[k])
            return 0;
    if (i + 5 == len)
        return 1;
    c = t[i + 5];
    return blank(c) || c == '(' || c == '"';
}

/* The next part of a declaration, from *at (0 at first): its bytes
 * [*start, *start + *plen), blanks around it left out; *at moves past its
 * comma, or to PIECES_DONE after the last. *where: where a filter after it
 * begins (0: none). 0 when there is none left (an empty text is one empty
 * part, so is what follows a last comma). A comma in brackets is an
 * expression's; a field called where is one where a part begins. */
static int next_part(const char *t, size_t len, size_t *at, size_t *start, size_t *plen,
                     size_t *where)
{
    size_t i = *at, e;
    uint32_t depth = 0;
    int quoted = 0;
    if (i == PIECES_DONE)
        return 0;
    while (i < len && blank(t[i]))
        i++;
    *start = i;
    *where = 0;
    while (i < len && (quoted || depth || t[i] != ',')) {
        if (t[i] == '"')
            quoted = !quoted;
        else if (quoted) {
            if (t[i] == '\\' && i + 1 < len)
                i++;
        } else if (t[i] == '(')
            depth++;
        else if (t[i] == ')' && depth)
            depth--;
        else if (!depth && i > *start && where_at(t, len, i)) {
            *where = i + 5;
            break;
        }
        i++;
    }
    e = i;
    while (e > *start && blank(t[e - 1]))
        e--;
    *plen = e - *start;
    *at = i < len && !*where ? i + 1 : PIECES_DONE;
    return 1;
}

void hxq__ix_decl_free(hxq_mem *mem, hxq__cindex *x)
{
    uint32_t i;
    for (i = 0; i < x->np; i++)
        hxq__path_free(mem, x->path[i]);
    x->np = 0;
    if (x->text)
        hxq__free(mem, x->text, x->tlen + 1);
    x->text = NULL;
    hxq_query_free(x->q); /* (no cursor is ever open on it) */
    x->q = NULL;
}

/* Is part i of a part j of b? */
static int same_part(const hxq__cindex *a, uint32_t i, const hxq__cindex *b, uint32_t j)
{
    if (!a->path[i] || !b->path[j])
        return !a->path[i] && !b->path[j] &&
               hxq__query_same_expr(a->q, a->node[i], b->q, b->node[j]);
    return hxq__path_eq(a->path[i], b->path[j]);
}

int hxq__ix_same(const hxq__cindex *a, const hxq__cindex *b)
{
    uint32_t i;
    if (a->np != b->np || a->part != b->part)
        return 0;
    for (i = 0; i < a->np; i++)
        if (!same_part(a, i, b, i))
            return 0;
    return !a->part || hxq__query_same_where(a->q, b->q);
}

int hxq__ix_wide(const hxq__cindex *x)
{
    return x->np > 1 || x->unique || x->q;
}

/* x->q, made if there is none. */
static hxq_status own_query(hxq_docs *d, hxq__cindex *x)
{
    return x->q ? HXQ_OK : hxq__query_new_own(d, &x->q);
}

/* x's part np from t[0..n), a path or else (exprs) an expression, unless
 * it repeats one before it. */
static hxq_status add_part(hxq_docs *d, hxq__cindex *x, const char *t, size_t n, int exprs,
                           size_t *err_at)
{
    uint32_t i, k = x->np;
    size_t e = 0, xe = 0;
    hxq_status s = hxq__path_parse(d->mem, t, n, &x->path[k], &e);
    if (s == HXQ_E_INVALID && exprs) {
        x->path[k] = NULL;
        s = own_query(d, x);
        if (s == HXQ_OK)
            s = hxq__ql_part(x->q, t, n, &x->node[k], &xe);
        if (s == HXQ_E_INVALID && xe > e)
            e = xe;
    }
    if (s != HXQ_OK) {
        if (err_at)
            *err_at = e;
        return s;
    }
    if (x->path[k] && x->path[k]->nstar && x->multi) { /* one [*] path an index */
        hxq__path_free(d->mem, x->path[k]);
        if (err_at)
            *err_at = hxq__path_star_at(t, n);
        return HXQ_E_INVALID;
    }
    for (i = 0; i < k; i++)
        if (same_part(x, i, x, k)) {
            hxq__path_free(d->mem, x->path[k]);
            if (err_at)
                *err_at = 0;
            return HXQ_E_INVALID; /* a part twice */
        }
    if (x->path[k] && x->path[k]->nstar)
        x->multi = 1;
    x->np++;
    return HXQ_OK;
}

/* x's filter from t[0..n). */
static hxq_status add_where(hxq_docs *d, hxq__cindex *x, const char *t, size_t n,
                            size_t *err_at)
{
    hxq_status s = own_query(d, x);
    if (s == HXQ_OK)
        s = hxq__ql_where(x->q, t, n, err_at);
    if (s == HXQ_OK)
        x->part = 1;
    return s;
}

/* x is read: its text, the parts t[i][0..len[i]) joined by ", " and the
 * filter w[0..wl) (wl 0: none) after " where "; its own query made ready. */
static hxq_status finish(hxq_docs *d, hxq__cindex *x, const char *const *t, const size_t *len,
                         const char *w, size_t wl)
{
    uint32_t i;
    size_t n = 0;
    for (i = 0; i < x->np; i++)
        n += len[i] + (i ? 2 : 0);
    n += wl ? 7 + wl : 0;
    x->text = (char *)hxq__alloc(d->mem, n + 1);
    if (!x->text)
        return HXQ_E_NOMEM;
    x->tlen = n;
    n = 0;
    for (i = 0; i < x->np; i++) {
        if (i) {
            x->text[n++] = ',';
            x->text[n++] = ' ';
        }
        memcpy(x->text + n, t[i], len[i]);
        x->at[i] = n;
        x->len[i] = len[i];
        n += len[i];
    }
    if (wl) {
        memcpy(x->text + n, " where ", 7);
        x->wat = n + 7;
        x->wlen = wl;
        memcpy(x->text + x->wat, w, wl);
        n = x->wat + wl;
    }
    x->text[n] = 0;
    return x->q ? hxq__query_fold(x->q) : HXQ_OK;
}

hxq_status hxq__ix_decl(hxq_docs *d, const char *text, size_t len, hxq__cindex *x,
                        size_t *err_at)
{
    const char *t[HXQ_IX_PATHS], *w = NULL;
    size_t tl[HXQ_IX_PATHS], at = 0, start, plen, where = 0, wl = 0;
    hxq_status s = HXQ_OK;
    if (!text) {
        if (err_at)
            *err_at = 0;
        return HXQ_E_INVALID;
    }
    while (s == HXQ_OK && next_part(text, len, &at, &start, &plen, &where)) {
        size_t e = 0;
        if (x->np == HXQ_IX_PATHS) {
            s = HXQ_E_TOO_LARGE;
            break;
        }
        t[x->np] = text + start;
        tl[x->np] = plen;
        s = add_part(d, x, text + start, plen, 1, &e);
        if (s == HXQ_E_INVALID && err_at)
            *err_at = start + e;
    }
    if (s == HXQ_OK && where) {
        size_t e = 0;
        while (where < len && blank(text[where]))
            where++;
        while (len > where && blank(text[len - 1]))
            len--;
        w = text + where;
        wl = len - where;
        s = add_where(d, x, w, wl, &e);
        if (s == HXQ_E_INVALID && err_at)
            *err_at = where + e;
    }
    if (s == HXQ_OK)
        s = finish(d, x, t, tl, w, wl);
    if (s != HXQ_OK)
        hxq__ix_decl_free(d->mem, x);
    return s;
}

/* A text string at p[*at..n): its bytes. */
static hxq_status cbor_text(const uint8_t *p, size_t n, size_t *at, const char **t,
                            size_t *tl)
{
    hxq_chead h;
    if (*at >= n || hxq__cbor_head(p + *at, n - *at, &h) != HXQ_OK || h.major != 3 ||
        h.arg > n - *at - h.len)
        return HXQ_E_CORRUPT;
    *t = (const char *)p + *at + h.len;
    *tl = (size_t)h.arg;
    *at += h.len + (size_t)h.arg;
    return HXQ_OK;
}

static int text_is(const char *t, size_t tl, const char *name)
{
    return tl == strlen(name) && memcmp(t, name, tl) == 0;
}

hxq_status hxq__ix_decl_cbor(hxq_docs *d, const uint8_t *p, size_t n, size_t *used,
                             hxq__cindex *x)
{
    const char *t[HXQ_IX_PATHS], *k, *w = NULL;
    size_t tl[HXQ_IX_PATHS], at = 0, kl, wl = 0;
    hxq_chead h;
    uint64_t e, m, entries;
    hxq_status s;
    if (n == 0 || hxq__cbor_head(p, n, &h) != HXQ_OK)
        return HXQ_E_CORRUPT;
    entries = h.arg;
    if (h.major == 3) { /* one path */
        s = cbor_text(p, n, &at, &t[0], &tl[0]);
        if (s == HXQ_OK)
            s = add_part(d, x, t[0], tl[0], 0, NULL);
    } else if (h.major == 5 && h.arg >= 1 && h.arg <= 3) { /* 9.0, 12.0 */
        at = h.len;
        s = cbor_text(p, n, &at, &k, &kl);
        if (s == HXQ_OK && !text_is(k, kl, "paths"))
            s = HXQ_E_CORRUPT;
        if (s == HXQ_OK && (at >= n || hxq__cbor_head(p + at, n - at, &h) != HXQ_OK ||
                            h.major != 4 || h.arg < 1 || h.arg > HXQ_IX_PATHS))
            s = HXQ_E_CORRUPT;
        if (s == HXQ_OK) {
            m = h.arg;
            at += h.len;
            for (e = 0; s == HXQ_OK && e < m; e++) {
                s = cbor_text(p, n, &at, &t[e], &tl[e]);
                if (s == HXQ_OK)
                    s = add_part(d, x, t[e], tl[e], 1, NULL);
            }
        }
        for (e = 1; s == HXQ_OK && e < entries; e++) { /* "where", then "unique" */
            s = cbor_text(p, n, &at, &k, &kl);
            if (s != HXQ_OK)
                break;
            if (e == 1 && text_is(k, kl, "where")) {
                s = cbor_text(p, n, &at, &w, &wl);
                if (s == HXQ_OK)
                    s = add_where(d, x, w, wl, NULL);
            } else if (e + 1 == entries && text_is(k, kl, "unique") && at < n &&
                       (p[at] == 0xF4 || p[at] == 0xF5)) {
                x->unique = p[at++] == 0xF5;
            } else {
                s = HXQ_E_CORRUPT;
            }
        }
        if (s == HXQ_OK && x->unique && x->multi)
            s = HXQ_E_CORRUPT; /* (never declared) */
    } else {
        s = HXQ_E_CORRUPT;
    }
    if (s == HXQ_E_INVALID)
        s = HXQ_E_CORRUPT;
    if (s == HXQ_OK)
        s = finish(d, x, t, tl, w, wl);
    if (s != HXQ_OK) {
        hxq__ix_decl_free(d->mem, x);
        return s;
    }
    *used = at;
    return HXQ_OK;
}

static void put_text(hxq_buf *b, const char *t, size_t n)
{
    hxq__cbor_put_head(b, 3, n);
    hxq__buf_put(b, t, n);
}

void hxq__ix_decl_put(const hxq__cindex *x, hxq_buf *b)
{
    uint32_t i;
    if (!hxq__ix_wide(x)) {
        put_text(b, x->text, x->tlen);
        return;
    }
    hxq__buf_byte(b, x->part ? 0xA3 : 0xA2);
    put_text(b, "paths", 5);
    hxq__cbor_put_head(b, 4, x->np);
    for (i = 0; i < x->np; i++)
        put_text(b, x->text + x->at[i], x->len[i]);
    if (x->part) {
        put_text(b, "where", 5);
        put_text(b, x->text + x->wat, x->wlen);
    }
    put_text(b, "unique", 6);
    hxq__buf_byte(b, x->unique ? 0xF5 : 0xF4);
}

hxq_status hxq__ix_holds(const hxq__cindex *x, const uint8_t *doc, size_t n, int *holds)
{
    *holds = 1;
    return x->part ? hxq__query_holds(x->q, doc, n, holds) : HXQ_OK;
}

/* The key of doc's value at x's part i. */
static hxq_status part_key(const uint8_t *doc, size_t n, const hxq__cindex *x, uint32_t i,
                           uint8_t k[HXQ_IKEY])
{
    return x->path[i] ? hxq__ikey_doc(doc, n, x->path[i], k)
                      : hxq__query_key(x->q, x->node[i], doc, n, k);
}

hxq_status hxq__ikeys_doc(const uint8_t *doc, size_t n, const hxq__cindex *x, uint8_t *k)
{
    uint32_t i;
    for (i = 0; i < x->np; i++) {
        hxq_status s = part_key(doc, n, x, i, k + (size_t)i * HXQ_IKEY);
        if (s != HXQ_OK)
            return s;
    }
    return HXQ_OK;
}

typedef struct keyat
{
    const uint8_t *doc;
    hxq_buf *b;
    uint8_t k[HXQ_IKEY_MAX]; /* the entry's key: the other paths' keys */
    size_t w, slot;          /* its width; where the [*] path's key goes */
} keyat;

static int key_of(void *ctx, size_t at, size_t size)
{
    keyat *a = (keyat *)ctx;
    (void)size;
    hxq__ikey_item(a->doc + at, a->k + a->slot);
    hxq__buf_put(a->b, a->k, a->w);
    return a->b->nomem;
}

static void key_swap(uint8_t *a, uint8_t *b, size_t w)
{
    uint8_t t[HXQ_IKEY_MAX];
    memcpy(t, a, w);
    memcpy(a, b, w);
    memcpy(b, t, w);
}

static void key_sift(uint8_t *p, size_t w, size_t i, size_t n)
{
    for (;;) {
        size_t l = 2 * i + 1, m = i;
        if (l < n && memcmp(p + l * w, p + m * w, w) > 0)
            m = l;
        if (l + 1 < n && memcmp(p + (l + 1) * w, p + m * w, w) > 0)
            m = l + 1;
        if (m == i)
            return;
        key_swap(p + i * w, p + m * w, w);
        i = m;
    }
}

/* The keys p[0..n) (w bytes each) sorted, each once: how many. */
static size_t keys_unique(uint8_t *p, size_t n, size_t w)
{
    size_t i, out;
    for (i = n / 2; i-- > 0;)
        key_sift(p, w, i, n);
    for (i = n; i > 1;) {
        i--;
        key_swap(p, p + i * w, w);
        key_sift(p, w, 0, i);
    }
    for (i = out = 0; i < n; i++)
        if (out == 0 || memcmp(p + (out - 1) * w, p + i * w, w) != 0) {
            if (out != i)
                memcpy(p + out * w, p + i * w, w);
            out++;
        }
    return out;
}

hxq_status hxq__ikeys_all(const uint8_t *doc, size_t n, const hxq__cindex *x, hxq_buf *b,
                          size_t *count)
{
    keyat a;
    size_t start = b->n;
    uint32_t i;
    int stopped = 0, holds;
    hxq_status s = hxq__ix_holds(x, doc, n, &holds);
    if (s != HXQ_OK || !holds) {
        *count = 0;
        return s;
    }
    a.doc = doc;
    a.b = b;
    a.w = (size_t)x->np * HXQ_IKEY;
    a.slot = a.w; /* (none) */
    for (i = 0; s == HXQ_OK && i < x->np; i++)
        if (x->path[i] && x->path[i]->nstar)
            a.slot = (size_t)i * HXQ_IKEY;
        else
            s = part_key(doc, n, x, i, a.k + (size_t)i * HXQ_IKEY);
    if (s == HXQ_OK && a.slot < a.w)
        s = hxq__cbor_each(doc, n, x->path[a.slot / HXQ_IKEY], key_of, &a, &stopped);
    if (s == HXQ_OK && b->n == start) { /* one entry: no [*], or no value there */
        if (a.slot < a.w)
            hxq__ikey_item(NULL, a.k + a.slot);
        hxq__buf_put(b, a.k, a.w);
    }
    if (s == HXQ_OK && b->nomem)
        s = HXQ_E_NOMEM;
    if (s != HXQ_OK) {
        b->nomem = 0;
        b->n = start;
        return s;
    }
    *count = keys_unique(b->p + start, (b->n - start) / a.w, a.w);
    b->n = start + *count * a.w;
    return HXQ_OK;
}

/* ---- metadata ------------------------------------------------------------------------------- */

hxq_status hxq__docs_ix_meta(hxq_docs *d, hxq__collection *c, const uint8_t *v,
                             size_t n)
{
    static const uint8_t name[] = "indexes";
    hxq_pseg seg;
    hxq_path p;
    size_t at, size, pos;
    hxq_chead h;
    uint64_t k;
    hxq_status s;

    if (n == 0 || (v[0] >> 5) != 5)
        return HXQ_E_CORRUPT;
    seg.name = name;
    seg.len = 7;
    seg.index = 0;
    seg.star = 0;
    p.nseg = 1;
    p.nstar = 0;
    p.seg = &seg;
    p.bytes = 0;
    s = hxq__cbor_find(v, n, &p, &at, &size);
    if (s == HXQ_NOT_FOUND)
        return HXQ_OK;
    if (s != HXQ_OK || hxq__cbor_head(v + at, size, &h) != HXQ_OK || h.major != 4 ||
        h.arg > HXQ_MAX_INDEXES)
        return HXQ_E_CORRUPT;
    c->ix = (hxq__cindex *)hxq__alloc(d->mem, (size_t)HXQ_MAX_INDEXES * sizeof *c->ix);
    if (!c->ix)
        return HXQ_E_NOMEM;
    c->cix = HXQ_MAX_INDEXES;
    pos = at + h.len;
    for (k = 0; k < h.arg; k++) {
        hxq__cindex *x = &c->ix[c->nix];
        size_t used;
        memset(x, 0, sizeof *x);
        s = hxq__ix_decl_cbor(d, v + pos, at + size - pos, &used, x);
        if (s != HXQ_OK)
            return s;
        c->nix++;
        pos += used;
    }
    return HXQ_OK;
}

/* Read the document record at off into b (its value). */
static hxq_status read_doc(hxq_docs *d, uint64_t off, hxq_buf *b)
{
    uint32_t kl, vl = 0;
    hxq_status s;
    b->n = 0;
    s = hxq__db_read_at(d->db, off, NULL, &kl, b->p, (uint32_t)b->cap, &vl);
    if (s == HXQ_E_TOO_LARGE) {
        if (hxq__buf_reserve(b, vl) != 0) {
            b->nomem = 0;
            return HXQ_E_NOMEM;
        }
        s = hxq__db_read_at(d->db, off, NULL, &kl, b->p, vl, &vl);
    }
    if (s == HXQ_OK)
        b->n = vl;
    return s;
}

/* ---- unique indexes (milestone 54) -------------------------------------------------- */

/* Does key k (an index of np paths) have a missing value at a path? */
static int key_missing(const uint8_t *k, uint32_t np)
{
    uint32_t i;
    for (i = 0; i < np; i++)
        if (k[(size_t)i * HXQ_IKEY] == 0)
            return 1;
    return 0;
}

/* Do documents a and b have equal values at each of x's paths (the
 * query's equality)? HXQ_OK with *same, HXQ_E_CORRUPT, or HXQ_E_NOMEM (an
 * expression's). */
static hxq_status same_values(const hxq__cindex *x, const uint8_t *a, size_t an,
                              const uint8_t *b, size_t bn, int *same)
{
    uint32_t i;
    *same = 1;
    for (i = 0; i < x->np && *same; i++) {
        size_t aa, as, ba, bs;
        hxq_status s, t;
        if (!x->path[i]) {
            s = hxq__query_same(x->q, x->node[i], a, an, b, bn, same);
            if (s != HXQ_OK)
                return s == HXQ_E_NOMEM ? s : HXQ_E_CORRUPT;
            continue;
        }
        s = hxq__cbor_find(a, an, x->path[i], &aa, &as);
        t = hxq__cbor_find(b, bn, x->path[i], &ba, &bs);
        if (s == HXQ_NOT_FOUND || t == HXQ_NOT_FOUND) {
            *same = 0; /* (one key with a value missing: never here) */
            break;
        }
        if (s != HXQ_OK || t != HXQ_OK)
            return HXQ_E_CORRUPT;
        *same = hxq__cbor_cmp(a + aa, as, b + ba, bs) == 0;
    }
    return HXQ_OK;
}

/* Would newdoc (the document at old_off now, had_old) give a value of
 * unique index x (built) that another document has? Its key nk. */
static hxq_status unique_check(hxq_docs *d, const hxq__cindex *x, const uint8_t *nk,
                               const uint8_t *newdoc, size_t newn, int had_old,
                               uint64_t old_off)
{
    uint8_t k[HXQ_IKEY_MAX];
    uint64_t off;
    hxq__ixpos p;
    if (key_missing(nk, x->np))
        return HXQ_OK; /* a missing value is never checked */
    p = hxq__dix_lower(x->ix, nk);
    while (hxq__dix_at(x->ix, p, k, &off) && memcmp(k, nk, x->ix->w) == 0) {
        int same;
        hxq_status s;
        hxq__dix_next(x->ix, &p);
        if (had_old && off == old_off)
            continue; /* the document itself */
        s = read_doc(d, off, &d->other);
        if (s == HXQ_OK)
            s = same_values(x, newdoc, newn, d->other.p, d->other.n, &same);
        if (s != HXQ_OK)
            return s;
        if (same)
            return HXQ_E_EXISTS;
    }
    return HXQ_OK;
}

/* A run's canonical tuples: [u32 length][value] for each path, one after
 * another in t; tuple i at t.p + at[2i], at[2i + 1] bytes. */
typedef struct tuples
{
    hxq_buf t;
    size_t *at;
    size_t n, cap;
} tuples;

static int tup_cmp(const tuples *u, size_t i, size_t j)
{
    size_t an = u->at[2 * i + 1], bn = u->at[2 * j + 1];
    int r = memcmp(u->t.p + u->at[2 * i], u->t.p + u->at[2 * j], an < bn ? an : bn);
    return r ? r : an < bn ? -1 : an > bn;
}

static void tup_swap(tuples *u, size_t i, size_t j)
{
    size_t a = u->at[2 * i], b = u->at[2 * i + 1];
    u->at[2 * i] = u->at[2 * j];
    u->at[2 * i + 1] = u->at[2 * j + 1];
    u->at[2 * j] = a;
    u->at[2 * j + 1] = b;
}

static void tup_sift(tuples *u, size_t i, size_t n)
{
    for (;;) {
        size_t l = 2 * i + 1, m = i;
        if (l < n && tup_cmp(u, l, m) > 0)
            m = l;
        if (l + 1 < n && tup_cmp(u, l + 1, m) > 0)
            m = l + 1;
        if (m == i)
            return;
        tup_swap(u, i, m);
        i = m;
    }
}

/* Two equal tuples among them? (A heap sort, then neighbours.) */
static int tup_dups(tuples *u)
{
    size_t i;
    for (i = u->n / 2; i-- > 0;)
        tup_sift(u, i, u->n);
    for (i = u->n; i > 1;) {
        i--;
        tup_swap(u, 0, i);
        tup_sift(u, 0, i);
    }
    for (i = 1; i < u->n; i++)
        if (tup_cmp(u, i - 1, i) == 0)
            return 1;
    return 0;
}

/* doc's canonical values at x's paths, as one tuple of u. */
static hxq_status tup_add(hxq_docs *d, tuples *u, const hxq__cindex *x, const uint8_t *doc,
                          size_t n)
{
    size_t start = u->t.n;
    uint32_t i;
    if (u->n == u->cap) {
        size_t cap = u->cap ? 2 * u->cap : 16;
        size_t *na = (size_t *)hxq__realloc(d->mem, u->at, 2 * u->cap * sizeof *na,
                                            2 * cap * sizeof *na);
        if (!na)
            return HXQ_E_NOMEM;
        u->at = na;
        u->cap = cap;
    }
    for (i = 0; i < x->np; i++) {
        size_t at = 0, size = 0, lat;
        uint32_t l;
        hxq_status s;
        if (x->path[i] && hxq__cbor_find(doc, n, x->path[i], &at, &size) != HXQ_OK)
            return HXQ_E_CORRUPT; /* (its key has every value) */
        lat = u->t.n;
        hxq__buf_put(&u->t, "\0\0\0\0", 4);
        if (u->t.nomem)
            break;
        s = x->path[i] ? hxq__cbor_canon_value(d->mem, doc + at, size, &u->t)
                       : hxq__query_canon(x->q, x->node[i], doc, n, &u->t);
        if (s != HXQ_OK)
            return s == HXQ_NOT_FOUND ? HXQ_E_CORRUPT : s;
        l = (uint32_t)(u->t.n - lat - 4);
        memcpy(u->t.p + lat, &l, 4);
    }
    if (u->t.nomem) {
        u->t.nomem = 0;
        return HXQ_E_NOMEM;
    }
    u->at[2 * u->n] = start;
    u->at[2 * u->n + 1] = u->t.n - start;
    u->n++;
    return HXQ_OK;
}

hxq_status hxq__docs_ix_build_unique(hxq_docs *d, hxq__collection *c)
{
    return build(d, c, 1);
}

int hxq__ikey_missing(const uint8_t *k, uint32_t np)
{
    return key_missing(k, np);
}

hxq_status hxq__ix_same_values(const hxq__cindex *x, const uint8_t *a, size_t an,
                               const uint8_t *b, size_t bn, int *same)
{
    return same_values(x, a, an, b, bn, same);
}

hxq_status hxq__docs_read(hxq_docs *d, uint64_t off, hxq_buf *b)
{
    return read_doc(d, off, b);
}

hxq__dix *hxq__dix_new(hxq_mem *mem, size_t width)
{
    return dix_new(mem, width);
}

void hxq__dix_free(hxq_mem *mem, hxq__dix *x)
{
    dix_free(mem, x);
}

hxq_status hxq__dix_put(hxq_mem *mem, hxq__dix *x, const uint8_t *k, uint64_t off)
{
    hxq_status s = dix_reserve(mem, x);
    if (s == HXQ_OK)
        dix_insert(x, k, off);
    return s;
}

hxq_status hxq__docs_ix_dups(hxq_docs *d, const hxq__cindex *x)
{
    static const uint8_t first[HXQ_IKEY_MAX] = { 0 };
    uint8_t run[HXQ_IKEY_MAX], k[HXQ_IKEY_MAX];
    uint64_t off;
    hxq__ixpos p = hxq__dix_lower(x->ix, first);
    tuples u;
    hxq_status s = HXQ_OK;
    hxq__buf_init(&u.t, d->mem);
    u.at = NULL;
    u.n = u.cap = 0;
    while (s == HXQ_OK && hxq__dix_at(x->ix, p, run, &off)) {
        int skip = key_missing(run, x->np);
        u.t.n = 0;
        u.n = 0;
        while (s == HXQ_OK && hxq__dix_at(x->ix, p, k, &off) && memcmp(k, run, x->ix->w) == 0) {
            hxq__dix_next(x->ix, &p);
            if (skip)
                continue;
            s = read_doc(d, off, &d->other);
            if (s == HXQ_OK)
                s = tup_add(d, &u, x, d->other.p, d->other.n);
        }
        if (s == HXQ_OK && u.n > 1 && tup_dups(&u))
            s = HXQ_E_EXISTS;
    }
    hxq__buf_free(&u.t);
    hxq__free(d->mem, u.at, 2 * u.cap * sizeof *u.at);
    return s;
}

/* ---- upkeep ----------------------------------------------------------------------------------- */

hxq_status hxq__docs_ix_prepare(hxq_docs *d, hxq__collection *c,
                                const uint8_t *key, uint32_t klen,
                                const uint8_t *newdoc, size_t newn,
                                hxq__ixchange *ch)
{
    uint32_t i, kl, vl = 0;
    hxq_status s;
    memset(ch, 0, sizeof *ch);
    d->mk.n = 0;
    if (newdoc) /* a put: its unique indexes are built now, to check it */
        for (i = 0; i < c->nix; i++)
            if (c->ix[i].unique && !c->ix[i].ix) {
                s = build(d, c, 1);
                if (s != HXQ_OK)
                    return s;
                break;
            }
    for (i = 0; i < c->nix; i++)
        if (c->ix[i].ix)
            ch->any = 1;
    if (!ch->any)
        return HXQ_OK;
    s = hxq__db_offset(d->db, key, klen, &ch->old_off);
    if (s == HXQ_OK) {
        ch->had_old = 1;
        d->old.n = 0;
        s = hxq__db_read_at(d->db, ch->old_off, NULL, &kl, d->old.p, (uint32_t)d->old.cap, &vl);
        if (s == HXQ_E_TOO_LARGE) {
            if (hxq__buf_reserve(&d->old, vl) != 0) {
                d->old.nomem = 0;
                return HXQ_E_NOMEM;
            }
            s = hxq__db_read_at(d->db, ch->old_off, NULL, &kl, d->old.p, vl, &vl);
        }
        if (s != HXQ_OK)
            return s;
        d->old.n = vl;
    } else if (s != HXQ_NOT_FOUND) {
        return s;
    }
    for (i = 0; i < c->nix; i++) {
        hxq__cindex *x = &c->ix[i];
        uint8_t *ok = d->ikeys + (2 * (size_t)i) * HXQ_IKEY_MAX, *nk = ok + HXQ_IKEY_MAX;
        if (!x->ix)
            continue;
        if (x->multi || x->part) { /* its entries, 0 or more, in d->mk */
            ch->mat[i] = d->mk.n;
            if (ch->had_old) {
                s = hxq__ikeys_all(d->old.p, d->old.n, x, &d->mk, &ch->nold[i]);
                if (s != HXQ_OK)
                    return s == HXQ_E_NOMEM ? s : HXQ_E_CORRUPT;
            }
            if (newdoc) {
                s = hxq__ikeys_all(newdoc, newn, x, &d->mk, &ch->nnew[i]);
                if (s == HXQ_OK)
                    s = dix_reserve_n(d->mem, x->ix, ch->nnew[i]);
                if (s != HXQ_OK)
                    return s == HXQ_E_NOMEM ? s : HXQ_E_INVALID;
                if (x->unique && ch->nnew[i]) { /* (one: never multikey) */
                    s = unique_check(d, x, d->mk.p + ch->mat[i] + ch->nold[i] * x->ix->w,
                                     newdoc, newn, ch->had_old, ch->old_off);
                    if (s != HXQ_OK)
                        return s;
                }
            }
            continue;
        }
        if (ch->had_old && (s = hxq__ikeys_doc(d->old.p, d->old.n, x, ok)) != HXQ_OK)
            return s == HXQ_E_NOMEM ? s : HXQ_E_CORRUPT;
        if (newdoc) {
            s = hxq__ikeys_doc(newdoc, newn, x, nk);
            if (s != HXQ_OK) /* (checked documents always have one) */
                return s == HXQ_E_NOMEM ? s : HXQ_E_INVALID;
            if (x->unique) {
                s = unique_check(d, x, nk, newdoc, newn, ch->had_old, ch->old_off);
                if (s != HXQ_OK)
                    return s;
            }
            s = dix_reserve(d->mem, x->ix);
            if (s != HXQ_OK)
                return s;
        }
    }
    return HXQ_OK;
}

void hxq__docs_ix_apply(hxq_docs *d, hxq__collection *c, const uint8_t *key,
                        uint32_t klen, int put, const hxq__ixchange *ch)
{
    uint64_t off = 0;
    uint32_t i;
    if (!ch->any)
        return;
    if (put && hxq__db_offset(d->db, key, klen, &off) != HXQ_OK)
        return; /* cannot happen: the put just succeeded */
    for (i = 0; i < c->nix; i++) {
        hxq__cindex *x = &c->ix[i];
        const uint8_t *ok = d->ikeys + (2 * (size_t)i) * HXQ_IKEY_MAX, *nk = ok + HXQ_IKEY_MAX;
        if (!x->ix)
            continue;
        if (x->multi || x->part) {
            const uint8_t *k = d->mk.p + ch->mat[i];
            size_t e, w = x->ix->w;
            for (e = 0; e < ch->nold[i]; e++, k += w)
                dix_remove(x->ix, k, ch->old_off);
            for (e = 0; put && e < ch->nnew[i]; e++, k += w)
                dix_insert(x->ix, k, off);
            continue;
        }
        if (ch->had_old)
            dix_remove(x->ix, ok, ch->old_off);
        if (put)
            dix_insert(x->ix, nk, off);
    }
}

hxq_status hxq__docs_ix_move(hxq_docs *d, hxq__collection *c, uint64_t old_off,
                             uint64_t new_off)
{
    uint32_t i;
    int any = 0;
    hxq_status s;
    for (i = 0; i < c->nix; i++)
        if (c->ix[i].ix)
            any = 1;
    if (!any)
        return HXQ_OK;
    if (old_off != HXQ_NOTE_NONE && (s = read_doc(d, old_off, &d->old)) != HXQ_OK)
        return s;
    if (new_off != HXQ_NOTE_NONE && (s = read_doc(d, new_off, &d->buf)) != HXQ_OK)
        return s;
    for (i = 0; i < c->nix; i++) {
        hxq__cindex *x = &c->ix[i];
        size_t no = 0, nn = 0, e;
        const uint8_t *k;
        if (!x->ix)
            continue;
        d->mk.n = 0; /* the old document's keys, then the new one's */
        s = HXQ_OK;
        if (old_off != HXQ_NOTE_NONE)
            s = hxq__ikeys_all(d->old.p, d->old.n, x, &d->mk, &no);
        if (s == HXQ_OK && new_off != HXQ_NOTE_NONE)
            s = hxq__ikeys_all(d->buf.p, d->buf.n, x, &d->mk, &nn);
        if (s == HXQ_E_INVALID)
            s = HXQ_E_CORRUPT;
        if (s == HXQ_OK)
            s = dix_reserve_n(d->mem, x->ix, nn);
        if (s != HXQ_OK)
            return s;
        k = d->mk.p;
        for (e = 0; e < no; e++, k += x->ix->w)
            dix_remove(x->ix, k, old_off);
        for (e = 0; e < nn; e++, k += x->ix->w)
            dix_insert(x->ix, k, new_off);
    }
    return HXQ_OK;
}

hxq_status hxq__docs_ix_check(hxq_docs *d, hxq__collection *c, uint32_t i)
{
    static const uint8_t first[HXQ_IKEY_MAX] = { 0 };
    hxq__dix *fresh[HXQ_MAX_INDEXES];
    hxq__ixpos p, q;
    uint8_t a[HXQ_IKEY_MAX], b[HXQ_IKEY_MAX];
    uint64_t ao, bo;
    hxq_status s;
    memset(fresh, 0, sizeof fresh);
    fresh[i] = dix_new(d->mem, c->ix[i].ix->w);
    if (!fresh[i])
        return HXQ_E_NOMEM;
    {
        hxq__cindex *xs[HXQ_MAX_INDEXES];
        uint32_t j;
        for (j = 0; j < c->nix; j++)
            xs[j] = &c->ix[j];
        s = fill(d, c, xs, fresh, c->nix);
    }
    if (s == HXQ_OK && hxq__dix_count(fresh[i]) != hxq__dix_count(c->ix[i].ix))
        s = HXQ_E_CORRUPT;
    p = hxq__dix_lower(c->ix[i].ix, first);
    q = hxq__dix_lower(fresh[i], first);
    while (s == HXQ_OK && hxq__dix_at(c->ix[i].ix, p, a, &ao)) {
        if (!hxq__dix_at(fresh[i], q, b, &bo) || memcmp(a, b, fresh[i]->w) != 0 || ao != bo)
            s = HXQ_E_CORRUPT;
        hxq__dix_next(c->ix[i].ix, &p);
        hxq__dix_next(fresh[i], &q);
    }
    dix_free(d->mem, fresh[i]);
    return s;
}

/* ---- through compactions ------------------------------------------------------------ */

hxq_status hxq__docs_ix_map(hxq_docs *d, const hxq__collection *c, hxq__cindex *x)
{
    static const uint8_t first[HXQ_IKEY_MAX] = { 0 };
    hxq__dix *m;
    hxq__ixpos p;
    uint8_t k[HXQ_IKEY_MAX];
    uint64_t off, noff;
    uint32_t kl;
    hxq_status s = HXQ_OK;
    dix_free(d->mem, x->mapped);
    x->mapped = NULL;
    if (!x->ix)
        return HXQ_OK;
    m = dix_new(d->mem, x->ix->w);
    if (!m)
        return HXQ_E_NOMEM;
    /* each entry's record, by its key, where the copy has it; the order
     * within one value key may change, so into a new index */
    p = hxq__dix_lower(x->ix, first);
    while (s == HXQ_OK && hxq__dix_at(x->ix, p, k, &off)) {
        s = hxq__db_copy_offset(d->db, off, d->key, &kl, &noff);
        if (s == HXQ_OK && !hxq__docs_in_coll(d->key, kl, c->name, c->len))
            s = HXQ_E_CORRUPT;
        if (s == HXQ_OK)
            s = dix_reserve(d->mem, m);
        if (s == HXQ_OK)
            dix_insert(m, k, noff);
        hxq__dix_next(x->ix, &p);
    }
    if (s != HXQ_OK) {
        dix_free(d->mem, m);
        return s == HXQ_E_NOMEM ? s : HXQ_OK; /* not mapped: built when wanted */
    }
    x->mapped = m;
    return HXQ_OK;
}

void hxq__docs_ix_take_mapped(hxq_docs *d)
{
    uint32_t i, j;
    for (i = 0; i < d->n; i++)
        for (j = 0; j < d->c[i].nix; j++) {
            hxq__cindex *x = &d->c[i].ix[j];
            hxq__dix *m = x->mapped;
            x->mapped = NULL;
            hxq__docs_ix_unbuild_one(d, x);
            x->ix = m;
        }
}

void hxq__docs_ix_drop_mapped(hxq_docs *d)
{
    uint32_t i, j;
    for (i = 0; i < d->n; i++)
        for (j = 0; j < d->c[i].nix; j++) {
            hxq__cindex *x = &d->c[i].ix[j];
            dix_free(d->mem, x->mapped);
            x->mapped = NULL;
        }
}

/* ---- saved in checkpoints (7.0) ---------------------------------------------------- */

void hxq__docs_ix_save(const hxq__dix *x, hxq_buf *b)
{
    static const uint8_t first[HXQ_IKEY_MAX] = { 0 };
    hxq__ixpos p = hxq__dix_lower(x, first);
    uint8_t e[ENTRY_MAX];
    uint64_t off;
    while (hxq__dix_at(x, p, e, &off)) {
        hxq__put_u64(e + x->w, off);
        hxq__buf_put(b, e, x->w + 8);
        hxq__dix_next(x, &p);
    }
}

hxq_status hxq__docs_ix_load(hxq_docs *d, hxq__cindex *x, const uint8_t *e, size_t n,
                             uint64_t limit)
{
    hxq__dix *ix;
    size_t i, w = (size_t)x->np * HXQ_IKEY;
    if (n % (w + 8) != 0)
        return HXQ_E_CORRUPT;
    ix = dix_new(d->mem, w);
    if (!ix)
        return HXQ_E_NOMEM;
    for (i = 0; i < n; i += w + 8) {
        uint64_t off = hxq__get_u64(e + i + w);
        hxq_status s;
        /* in the index's order, each a record before the checkpoint */
        int order = 1;
        if (i) { /* after the one before: by key, then offset */
            int c = memcmp(e + i - w - 8, e + i, w);
            order = c < 0 || (c == 0 && hxq__get_u64(e + i - 8) < off);
        }
        if (off < HXQ_HEADER_SIZE || off >= limit || !order) {
            dix_free(d->mem, ix);
            return HXQ_E_CORRUPT;
        }
        s = dix_reserve(d->mem, ix);
        if (s != HXQ_OK) {
            dix_free(d->mem, ix);
            return s;
        }
        dix_insert(ix, e + i, off);
    }
    x->ix = ix;
    x->loaded = 1;
    return HXQ_OK;
}

int hxq__path_eq(const hxq_path *a, const hxq_path *b)
{
    return a->nseg == b->nseg && hxq__segs_eq(a->seg, b->seg, a->nseg);
}

int hxq__segs_eq(const hxq_pseg *a, const hxq_pseg *b, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++) {
        const hxq_pseg *x = &a[i], *y = &b[i];
        if ((x->name == NULL) != (y->name == NULL) || x->star != y->star)
            return 0;
        if (x->name ? x->len != y->len || memcmp(x->name, y->name, x->len) != 0
                    : x->index != y->index)
            return 0;
    }
    return 1;
}

#else
typedef int hxq__dindex_not_built; /* ISO C wants something in a file */
#endif /* HXQ_ENABLE_DOCS */
