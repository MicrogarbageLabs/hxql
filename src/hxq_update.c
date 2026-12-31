/*
 * hxq_update.c - updates (milestone 61): a query's actions run on the
 * documents it matches, or on one (docs/QUERY.md, "Updates").
 *
 * A document's new bytes are made in place, in a copy of its old ones:
 * each action's value (computed from the old document, canonical) is
 * spliced in where its path leads, map entries at their place in the
 * canonical order, so the copy is canonical after every action. What
 * removes (unset, a set of a missing value) runs last, a later element of
 * an array before an earlier one, so every index is the old document's.
 *
 * An update of many documents collects their ids, sorts them, and reads,
 * changes and writes each in turn. With a transaction of its own a
 * refusal rolls that back. In the caller's, a pass before the writes
 * makes every new document once to check it: its shape, its size, and its
 * unique values against the store as it will be when it is written (the
 * documents before it as they will be, the others as they are).
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_doc_internal.h"

#ifdef HXQ_ENABLE_DOCS

#include <string.h>

#define NEST 256 /* while it is being made, a document may nest past the limit */

/* ---- a document in place ------------------------------------------------------------------ */

static size_t head_bytes(uint8_t out[9], uint8_t major, uint64_t arg)
{
    int k = arg < 24 ? 0 : arg <= 0xFF ? 1 : arg <= 0xFFFF ? 2 : arg <= 0xFFFFFFFFu ? 4 : 8, i;
    out[0] = (uint8_t)((major << 5) | (k == 0 ? arg : k == 1 ? 24 : k == 2 ? 25
                                                    : k == 4 ? 26 : 27));
    for (i = 0; i < k; i++)
        out[1 + i] = (uint8_t)(arg >> (8 * (k - 1 - i)));
    return 1 + (size_t)k;
}

/* b's bytes [at, at + old) become p[0..n) (not of b). */
static hxq_status splice(hxq_buf *b, size_t at, size_t old, const void *p, size_t n)
{
    if (n > old && hxq__buf_reserve(b, n - old) != 0) {
        b->nomem = 0;
        return HXQ_E_NOMEM;
    }
    memmove(b->p + at + n, b->p + at + old, b->n - at - old);
    if (n)
        memcpy(b->p + at, p, n);
    b->n = b->n - old + n;
    return HXQ_OK;
}

/* The array or map at `at` gets `count` items (its head only). */
static hxq_status recount(hxq_buf *b, size_t at, uint64_t count)
{
    uint8_t h[9];
    hxq_chead old;
    if (hxq__cbor_head(b->p + at, b->n - at, &old) != HXQ_OK)
        return HXQ_E_CORRUPT;
    return splice(b, at, old.len, h, head_bytes(h, old.major, count));
}

/* Where a path leads. */
enum { AT_VALUE, /* to a value */
       AT_FIELD, /* to a map without the field of step seg */
       AT_NONE   /* nowhere: a step into another kind of value, or past an
                    array's end */ };

typedef struct place
{
    int what;
    size_t at, size;  /* VALUE: the value */
    size_t box;       /* the map or array holding it (FIELD: that lacks it) */
    uint64_t count;   /* ... its items */
    size_t entry;     /* VALUE: where its entry starts (a map's: the key);
                         FIELD: where the new one goes */
    uint32_t seg;     /* FIELD: the step not found */
} place;

static hxq_status size_at(const hxq_buf *b, size_t at, size_t *size)
{
    return hxq__cbor_size(b->p + at, b->n - at, NEST, size) == HXQ_OK ? HXQ_OK : HXQ_E_CORRUPT;
}

static hxq_status find(const hxq_buf *b, const hxq_path *path, place *w)
{
    size_t at = 0, k;
    uint32_t s;
    memset(w, 0, sizeof *w);
    w->what = AT_NONE;
    for (s = 0; s < path->nseg; s++) {
        const hxq_pseg *seg = &path->seg[s];
        hxq_chead h;
        uint64_t i;
        if (hxq__cbor_head(b->p + at, b->n - at, &h) != HXQ_OK)
            return HXQ_E_CORRUPT;
        if (h.major != (seg->name ? 5 : 4) || (!seg->name && seg->index >= h.arg))
            return HXQ_OK;
        w->box = at;
        w->count = h.arg;
        at += h.len;
        for (i = 0; i < (seg->name ? h.arg : seg->index); i++) {
            if (seg->name) { /* the keys: shorter first, then bytewise */
                hxq_chead kh;
                int c;
                if (hxq__cbor_head(b->p + at, b->n - at, &kh) != HXQ_OK || kh.major != 3 ||
                    kh.arg > b->n - at - kh.len)
                    return HXQ_E_CORRUPT;
                c = kh.arg != seg->len ? (kh.arg < seg->len ? -1 : 1)
                                       : memcmp(b->p + at + kh.len, seg->name, seg->len);
                if (c > 0)
                    i = h.arg; /* it would be here */
                if (c >= 0)
                    break;
                at += kh.len + (size_t)kh.arg;
            }
            if (size_at(b, at, &k) != HXQ_OK)
                return HXQ_E_CORRUPT;
            at += k;
        }
        w->entry = at;
        if (seg->name) {
            uint8_t kh[9];
            if (i >= h.arg) {
                w->what = AT_FIELD;
                w->seg = s;
                return HXQ_OK;
            }
            at += head_bytes(kh, 3, seg->len) + seg->len;
        }
    }
    w->what = AT_VALUE;
    w->at = at;
    return size_at(b, at, &w->size);
}

/* v[0..vn) at path: in place of the value there, or a new field, with the
 * maps on the way to it. */
static hxq_status put_at(hxq_buf *b, const hxq_path *path, const place *w, const uint8_t *v,
                         size_t vn, hxq_buf *tmp)
{
    hxq_status s;
    uint32_t i;
    if (w->what == AT_VALUE)
        return splice(b, w->at, w->size, v, vn);
    if (w->what == AT_NONE)
        return HXQ_E_TYPE;
    for (i = w->seg; i < path->nseg; i++)
        if (!path->seg[i].name)
            return HXQ_E_TYPE; /* an element of an array that is not there */
    if (path->nseg > HXQ_DOC_MAX_DEPTH)
        return HXQ_E_TOO_LARGE;
    tmp->n = 0;
    for (i = w->seg; i < path->nseg; i++) {
        if (i > w->seg)
            hxq__buf_byte(tmp, 0xA1);
        hxq__cbor_put_head(tmp, 3, path->seg[i].len);
        hxq__buf_put(tmp, path->seg[i].name, path->seg[i].len);
    }
    hxq__buf_put(tmp, v, vn);
    if (tmp->nomem) {
        tmp->nomem = 0;
        return HXQ_E_NOMEM;
    }
    s = splice(b, w->entry, 0, tmp->p, tmp->n);
    return s == HXQ_OK ? recount(b, w->box, w->count + 1) : s;
}

/* The array at w: the action's value appended (an add: unless an element
 * equals it), or pulled out: every element that equals it, or satisfies
 * the pull's condition. (No other action is at or inside the path, so the
 * elements are the old document's.) */
static hxq_status change_array(hxq_query *q, hxq_buf *b, const place *w, const hxq__act *a)
{
    int kind = a->kind;
    const uint8_t *v = a->v;
    size_t vn = a->vn;
    hxq_chead h;
    size_t at, to, k;
    uint64_t i, left = 0;
    hxq_status s;
    if (hxq__cbor_head(b->p + w->at, b->n - w->at, &h) != HXQ_OK)
        return HXQ_E_CORRUPT;
    if (h.major != 4)
        return HXQ_E_TYPE;
    if (kind != HXQ__ACT_PUSH) {
        at = to = w->at + h.len;
        for (i = 0; i < h.arg; i++, at += k) {
            int same;
            if (size_at(b, at, &k) != HXQ_OK)
                return HXQ_E_CORRUPT;
            if (a->cond < 0)
                same = hxq__cbor_cmp(b->p + at, k, v, vn) == 0;
            else if ((s = hxq__query_elem(q, a->cond, b->p + at, k, &same)) != HXQ_OK)
                return s;
            if (kind == HXQ__ACT_ADD && same)
                return HXQ_OK;
            if (kind == HXQ__ACT_ADD || same)
                continue;
            memmove(b->p + to, b->p + at, k);
            to += k;
            left++;
        }
        if (kind == HXQ__ACT_PULL) {
            s = splice(b, to, at - to, NULL, 0);
            return s == HXQ_OK ? recount(b, w->at, left) : s;
        }
    }
    s = splice(b, w->at + w->size, 0, v, vn);
    return s == HXQ_OK ? recount(b, w->at, h.arg + 1) : s;
}

typedef struct upd
{
    hxq_docs *d;
    hxq_query *q;
    const char *name;
    uint32_t nlen;
    hxq_buf ids;     /* the matches: [u32 length][id] each */
    size_t *at;      /* where each starts in ids, sorted by id */
    size_t n, cap;
    hxq_buf old;     /* the document as it is */
    hxq_buf vals;    /* the actions' values */
    hxq_buf tmp;
    hxq_buf old2, new2; /* another match, made again to compare its values */
    hxq__dix *seen[HXQ_MAX_INDEXES]; /* the check: each unique index's keys
                                        of the matches before, by number */
} upd;

static void upd_init(upd *u, hxq_docs *d, hxq_query *q, const char *name, uint32_t nlen)
{
    memset(u, 0, sizeof *u);
    u->d = d;
    u->q = q;
    u->name = name;
    u->nlen = nlen;
    hxq__buf_init(&u->ids, d->mem);
    hxq__buf_init(&u->old, d->mem);
    hxq__buf_init(&u->vals, d->mem);
    hxq__buf_init(&u->tmp, d->mem);
    hxq__buf_init(&u->old2, d->mem);
    hxq__buf_init(&u->new2, d->mem);
}

static void upd_free(upd *u)
{
    uint32_t i;
    for (i = 0; i < HXQ_MAX_INDEXES; i++)
        hxq__dix_free(u->d->mem, u->seen[i]);
    hxq__free(u->d->mem, u->at, u->cap * sizeof *u->at);
    hxq__buf_free(&u->ids);
    hxq__buf_free(&u->old);
    hxq__buf_free(&u->vals);
    hxq__buf_free(&u->tmp);
    hxq__buf_free(&u->old2);
    hxq__buf_free(&u->new2);
}

/* The actions run on document old: out, canonical. */
static hxq_status make(upd *u, const hxq_buf *old, hxq_buf *out)
{
    uint32_t i, n = hxq__query_acts(u->q);
    size_t k;
    place w;
    hxq__act a;
    hxq_status s = hxq__query_act_values(u->q, old->p, old->n, &u->vals);
    if (s != HXQ_OK)
        return s;
    out->n = 0;
    if (hxq__buf_put(out, old->p, old->n) != 0) {
        out->nomem = 0;
        return HXQ_E_NOMEM;
    }
    for (i = 0; i < n; i++) { /* what gives values */
        hxq__query_act(u->q, i, 0, &u->vals, &a);
        if (!a.v && a.cond < 0)
            continue; /* (removals: below; nothing to push, add or pull) */
        s = find(out, a.path, &w);
        if (s != HXQ_OK)
            return s;
        if (a.kind == HXQ__ACT_SET) {
            s = put_at(out, a.path, &w, a.v, a.vn, &u->tmp);
        } else if (w.what == AT_VALUE) {
            s = change_array(u->q, out, &w, &a);
        } else if (a.kind != HXQ__ACT_PULL) { /* a new array of it */
            u->new2.n = 0;
            if (hxq__buf_byte(&u->new2, 0x81) != 0 || hxq__buf_put(&u->new2, a.v, a.vn) != 0) {
                u->new2.nomem = 0;
                return HXQ_E_NOMEM;
            }
            s = put_at(out, a.path, &w, u->new2.p, u->new2.n, &u->tmp);
        }
        if (s != HXQ_OK)
            return s;
    }
    for (i = 0; i < n; i++) { /* what removes */
        hxq__query_act(u->q, i, 1, &u->vals, &a);
        if (a.v || (a.kind != HXQ__ACT_SET && a.kind != HXQ__ACT_UNSET))
            continue;
        s = find(out, a.path, &w);
        if (s == HXQ_OK && w.what == AT_VALUE) {
            s = splice(out, w.entry, w.at + w.size - w.entry, NULL, 0);
            if (s == HXQ_OK)
                s = recount(out, w.box, w.count - 1);
        }
        if (s != HXQ_OK)
            return s;
    }
    if (out->n > u->d->max_value)
        return HXQ_E_TOO_LARGE;
    return hxq__cbor_size(out->p, out->n, HXQ_DOC_MAX_DEPTH, &k) == HXQ_OK ? HXQ_OK
                                                                            : HXQ_E_TOO_LARGE;
}

static int same_doc(const hxq_buf *a, const hxq_buf *b)
{
    return a->n == b->n && memcmp(a->p, b->p, a->n) == 0;
}

/* ---- the matches -------------------------------------------------------------------------- */

static const uint8_t *id_at(const upd *u, size_t i, uint32_t *len)
{
    memcpy(len, u->ids.p + u->at[i], 4);
    return u->ids.p + u->at[i] + 4;
}

static int id_cmp(const uint8_t *a, uint32_t an, const uint8_t *b, uint32_t bn)
{
    int c = memcmp(a, b, an < bn ? an : bn);
    return c ? c : an < bn ? -1 : an > bn;
}

static int match_cmp(const upd *u, size_t i, size_t j)
{
    uint32_t an, bn;
    const uint8_t *a = id_at(u, i, &an), *b = id_at(u, j, &bn);
    return id_cmp(a, an, b, bn);
}

static void match_sift(upd *u, size_t i, size_t n)
{
    for (;;) {
        size_t l = 2 * i + 1, m = i, t;
        if (l < n && match_cmp(u, l, m) > 0)
            m = l;
        if (l + 1 < n && match_cmp(u, l + 1, m) > 0)
            m = l + 1;
        if (m == i)
            return;
        t = u->at[i];
        u->at[i] = u->at[m];
        u->at[m] = t;
        i = m;
    }
}

/* The ids the query matches, sorted. */
static hxq_status collect(upd *u)
{
    hxq_cursor *c;
    const void *id;
    uint32_t idlen;
    size_t i;
    hxq_status s = hxq__query_open_update(u->d, u->name, u->q, &c);
    if (s != HXQ_OK)
        return s;
    while ((s = hxq_cursor_next(c, &id, &idlen, NULL, NULL)) == HXQ_OK) {
        if (u->n == u->cap) {
            size_t cap = u->cap ? 2 * u->cap : 16;
            size_t *at = cap > (size_t)-1 / sizeof *at / 2 ? NULL
                             : (size_t *)hxq__realloc(u->d->mem, u->at, u->cap * sizeof *at,
                                                      cap * sizeof *at);
            if (!at) {
                s = HXQ_E_NOMEM;
                break;
            }
            u->at = at;
            u->cap = cap;
        }
        u->at[u->n] = u->ids.n;
        hxq__buf_put(&u->ids, &idlen, 4);
        hxq__buf_put(&u->ids, id, idlen);
        if (u->ids.nomem) {
            s = HXQ_E_NOMEM;
            break;
        }
        u->n++;
    }
    hxq_cursor_close(c);
    if (s != HXQ_NOT_FOUND)
        return s;
    for (i = u->n / 2; i-- > 0;)
        match_sift(u, i, u->n);
    for (i = u->n; i > 1;) {
        size_t t;
        i--;
        t = u->at[0];
        u->at[0] = u->at[i];
        u->at[i] = t;
        match_sift(u, 0, i);
    }
    return HXQ_OK;
}

/* Match i's document as it is now, and where. Expired since it matched
 * or not. */
static hxq_status read_match(upd *u, size_t i, hxq_buf *b, uint64_t *off)
{
    uint32_t idlen, klen;
    const uint8_t *id = id_at(u, i, &idlen);
    hxq_status s = hxq__docs_key(u->d, u->name, u->nlen, id, idlen, &klen);
    if (s == HXQ_OK)
        s = hxq__db_offset(u->d->db, u->d->key, klen, off);
    if (s == HXQ_OK)
        s = hxq__docs_read(u->d, *off, b);
    return s == HXQ_NOT_FOUND ? HXQ_E_CORRUPT : s; /* (it was there a moment ago) */
}

/* ---- the check, inside the caller's transaction -------------------------------------------- */

/* Is the document with key[0..klen) a match before match i? */
static int before(const upd *u, const uint8_t *key, uint32_t klen, size_t i)
{
    size_t lo = 0, hi = i;
    uint32_t skip = 3 + u->nlen;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        uint32_t n;
        const uint8_t *id = id_at(u, mid, &n);
        int c = id_cmp(id, n, key + skip, klen - skip);
        if (c == 0)
            return 1;
        if (c < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return 0;
}

/* Would d->buf, match i's new document (its record at off now), take a
 * value of unique index x that another document has when it is written:
 * one before it in the update, as it will be, any other as it is? */
static hxq_status check_unique(upd *u, const hxq__cindex *x, const hxq__dix *seen,
                               const uint8_t *nk, size_t i, uint64_t off)
{
    hxq_docs *d = u->d;
    size_t w = hxq__dix_width(x->ix);
    uint8_t k[HXQ_IKEY_MAX];
    uint64_t at;
    hxq__ixpos p = hxq__dix_lower(x->ix, nk);
    hxq_status s = HXQ_OK;
    int same = 0;
    while (s == HXQ_OK && hxq__dix_at(x->ix, p, k, &at) && memcmp(k, nk, w) == 0) {
        uint32_t klen, vlen;
        hxq__dix_next(x->ix, &p);
        if (at == off)
            continue; /* the document itself */
        s = hxq__docs_read(d, at, &d->other);
        if (s == HXQ_OK)
            s = hxq__db_read_at(d->db, at, d->key, &klen, d->other.p, (uint32_t)d->other.cap,
                                &vlen);
        if (s != HXQ_OK || before(u, d->key, klen, i))
            continue; /* (it will have changed: below) */
        s = hxq__ix_same_values(x, d->buf.p, d->buf.n, d->other.p, d->other.n, &same);
        if (s == HXQ_OK && same)
            return HXQ_E_EXISTS;
    }
    p = hxq__dix_lower(seen, nk);
    while (s == HXQ_OK && hxq__dix_at(seen, p, k, &at) && memcmp(k, nk, w) == 0) {
        uint64_t o;
        hxq__dix_next(seen, &p);
        s = read_match(u, (size_t)at, &u->old2, &o);
        if (s == HXQ_OK)
            s = make(u, &u->old2, &d->other);
        if (s == HXQ_OK)
            s = hxq__ix_same_values(x, d->buf.p, d->buf.n, d->other.p, d->other.n, &same);
        if (s == HXQ_OK && same)
            return HXQ_E_EXISTS;
    }
    return s;
}

/* Everything that can refuse a document, before any is written. */
static hxq_status check(upd *u)
{
    hxq_docs *d = u->d;
    const hxq__collection *cc;
    hxq__collection *c;
    size_t i;
    uint32_t j;
    hxq_status s = hxq__docs_coll(d, u->name, &cc);
    if (s != HXQ_OK)
        return s;
    c = (hxq__collection *)cc;
    s = hxq__docs_ix_build_unique(d, c);
    for (j = 0; s == HXQ_OK && j < c->nix; j++)
        if (c->ix[j].unique) {
            u->seen[j] = hxq__dix_new(d->mem, hxq__dix_width(c->ix[j].ix));
            if (!u->seen[j])
                s = HXQ_E_NOMEM;
        }
    for (i = 0; s == HXQ_OK && i < u->n; i++) {
        uint64_t off;
        int same;
        s = read_match(u, i, &u->old, &off);
        if (s == HXQ_OK)
            s = make(u, &u->old, &d->buf);
        if (s != HXQ_OK)
            break;
        same = same_doc(&u->old, &d->buf); /* (not written, so not checked) */
        for (j = 0; s == HXQ_OK && j < c->nix; j++) {
            uint8_t nk[HXQ_IKEY_MAX];
            const hxq__cindex *x = &c->ix[j];
            int holds;
            if (!x->unique)
                continue;
            s = hxq__ix_holds(x, d->buf.p, d->buf.n, &holds);
            if (s == HXQ_OK && holds)
                s = hxq__ikeys_doc(d->buf.p, d->buf.n, x, nk);
            if (s != HXQ_OK)
                return s == HXQ_E_NOMEM ? s : HXQ_E_CORRUPT;
            if (!holds || hxq__ikey_missing(nk, x->np))
                continue;
            if (!same)
                s = check_unique(u, x, u->seen[j], nk, i, off);
            if (s == HXQ_OK)
                s = hxq__dix_put(d->mem, u->seen[j], nk, i);
        }
    }
    return s;
}

/* ---- running ------------------------------------------------------------------------------- */

/* Each match changed and written; *changed counts those written, also
 * when a later one fails. */
static hxq_status write_all(upd *u, uint64_t *changed)
{
    size_t i;
    hxq_status s = HXQ_OK;
    for (i = 0; s == HXQ_OK && i < u->n; i++) {
        uint64_t off, expires = 0;
        uint32_t idlen;
        const uint8_t *id = id_at(u, i, &idlen);
        s = read_match(u, i, &u->old, &off);
        if (s == HXQ_OK)
            s = make(u, &u->old, &u->d->buf);
        if (s != HXQ_OK || same_doc(&u->old, &u->d->buf))
            continue;
        s = hxq__db_expiry_at(u->d->db, off, &expires);
        if (s == HXQ_OK)
            s = hxq__docs_store(u->d, u->name, u->nlen, id, idlen, expires);
        if (s == HXQ_OK)
            ++*changed;
    }
    return s;
}

hxq_status hxq_query_update(hxq_docs *docs, const char *coll, hxq_query *q,
                            uint64_t *matched, uint64_t *changed)
{
    upd u;
    uint32_t nlen;
    uint64_t done = 0;
    int own;
    hxq_status s;
    if (matched)
        *matched = 0;
    if (changed)
        *changed = 0;
    s = hxq__query_update_ok(docs, q, 0);
    if (s == HXQ_OK)
        s = hxq__docs_name(docs, coll, &nlen);
    if (s == HXQ_OK)
        s = hxq__db_writable(docs->db);
    if (s != HXQ_OK)
        return s;
    if (docs->cursors)
        return HXQ_E_BUSY;
    own = !docs->txn;
    if (own) {
        s = hxq_docs_begin(docs);
        if (s != HXQ_OK)
            return s;
    }
    upd_init(&u, docs, q, coll, nlen);
    s = collect(&u);
    if (s == HXQ_OK && !own && u.n > 1) /* (one is written or refused alone) */
        s = check(&u);
    if (s == HXQ_OK)
        s = write_all(&u, &done);
    if (own && s == HXQ_OK)
        s = hxq_docs_commit(docs);
    if (own && s != HXQ_OK)
        hxq_docs_rollback(docs);
    if (!own && s != HXQ_OK && done)
        hxq__db_txn_fail(docs->db, s); /* some written: they cannot be taken back alone */
    if (s == HXQ_OK) {
        if (matched)
            *matched = u.n;
        if (changed)
            *changed = done;
        if (done)
            hxq__db_auto_purge(docs->db);
    }
    upd_free(&u);
    return s;
}

hxq_status hxq_doc_update(hxq_docs *docs, const char *coll, const void *id, uint32_t idlen,
                          hxq_query *q, uint32_t flags, int *changed)
{
    static const uint8_t empty = 0xA0;
    const hxq__collection *c;
    upd u;
    uint32_t nlen, klen, vlen;
    uint64_t off = 0, expires = 0;
    hxq_status s;
    if (changed)
        *changed = 0;
    s = hxq__query_update_ok(docs, q, 1);
    if (s == HXQ_OK && (flags & ~HXQ_UPDATE_UPSERT))
        s = HXQ_E_INVALID;
    if (s == HXQ_OK)
        s = hxq__docs_name(docs, coll, &nlen);
    if (s == HXQ_OK)
        s = hxq__docs_key(docs, coll, nlen, id, idlen, &klen);
    if (s == HXQ_OK)
        s = hxq__db_writable(docs->db);
    if (s != HXQ_OK)
        return s;
    if (docs->cursors)
        return HXQ_E_BUSY;
    upd_init(&u, docs, q, coll, nlen);
    s = hxq__docs_coll(docs, coll, &c);
    if (s == HXQ_OK)
        s = hxq__db_offset(docs->db, docs->key, klen, &off);
    if (s == HXQ_OK) { /* there, unless it has expired */
        s = hxq__docs_read(docs, off, &u.old);
        if (s == HXQ_OK)
            s = hxq__db_read_live_at(docs->db, off, NULL, &klen, u.old.p, (uint32_t)u.old.cap,
                                     &vlen);
        if (s == HXQ_OK)
            s = hxq__db_expiry_at(docs->db, off, &expires);
    }
    if (s == HXQ_NOT_FOUND && (flags & HXQ_UPDATE_UPSERT)) {
        off = 0;
        u.old.n = 0;
        s = HXQ_OK;
        if (hxq__buf_put(&u.old, &empty, 1) != 0)
            s = HXQ_E_NOMEM;
    }
    if (s == HXQ_OK)
        s = hxq__query_fold(q); /* (no open does it) */
    if (s == HXQ_OK)
        s = make(&u, &u.old, &docs->buf);
    if (s == HXQ_OK && (!off || !same_doc(&u.old, &docs->buf))) {
        s = hxq__docs_store(docs, coll, nlen, id, idlen, expires);
        if (s == HXQ_OK && changed)
            *changed = 1;
    }
    upd_free(&u);
    return s;
}

#endif /* HXQ_ENABLE_DOCS */
