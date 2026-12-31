/*
 * hxq_doc.c - documents in named collections, over the KV store (Phase 3).
 *
 * Keys (docs/FORMAT.md): a document is 00 'd' <collection> 00 <id> ->
 * its canonical CBOR; a collection made by hxq_coll_create also has
 * 00 'm' <collection> -> its metadata (an empty map for now). The handle
 * keeps the collections in memory, sorted by name, with their document
 * counts and next number ids: always exactly what a fresh hxq_docs_open
 * would find, so a failed write leaves them as they were.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_doc_internal.h"
#include "hxq_doc.h"

#ifdef HXQ_ENABLE_DOCS

#include <string.h>

#define NAME_MAX_BYTES 255
#define BLOCK_PREFIX 16   /* hxq_doc_free's size header; keeps alignment */
#define DROP_CHUNK 16384  /* keys a drop collects per pass */
#define IKEYS_BYTES (2 * (size_t)HXQ_MAX_INDEXES * HXQ_IKEY_MAX)

typedef hxq__collection collection;

static hxq_status fresh(hxq_docs *d); /* a shared reader's collections are current */
static hxq_status docs_scan(hxq_docs *d); /* every key, at open */
static void purge_hook(void *ctx, uint32_t budget); /* purge_step_bytes */

/* ---- blocks for hxq_doc_free ---------------------------------------------------- */

uint8_t *hxq__doc_block(hxq_docs *d, size_t n)
{
    uint8_t *b;
    size_t total;
    if (n > (size_t)-1 - BLOCK_PREFIX)
        return NULL;
    total = BLOCK_PREFIX + n;
    b = (uint8_t *)hxq__alloc(d->mem, total);
    if (!b)
        return NULL;
    memcpy(b, &total, sizeof total);
    return b + BLOCK_PREFIX;
}

void hxq_doc_free(hxq_docs *docs, void *p)
{
    uint8_t *b;
    size_t total;
    if (!docs || !p)
        return;
    b = (uint8_t *)p - BLOCK_PREFIX;
    memcpy(&total, b, sizeof total);
    hxq__free(docs->mem, b, total);
}

/* ---- names, keys, collections ------------------------------------------------------ */

static hxq_status name_ok(const char *name, uint32_t *len)
{
    size_t n;
    if (!name)
        return HXQ_E_INVALID;
    n = strlen(name);
    if (n == 0 || n > NAME_MAX_BYTES ||
        hxq__utf8_bad((const uint8_t *)name, n) != n)
        return HXQ_E_INVALID;
    *len = (uint32_t)n;
    return HXQ_OK;
}

/* 00 'd' name 00 id, in d->key. */
static hxq_status doc_key(hxq_docs *d, const char *name, uint32_t nlen,
                          const void *id, uint32_t idlen, uint32_t *klen)
{
    uint64_t total = 3ull + nlen + idlen;
    if (!id || idlen == 0)
        return HXQ_E_INVALID;
    if (total > d->max_key)
        return HXQ_E_TOO_LARGE;
    d->key[0] = 0;
    d->key[1] = 'd';
    memcpy(d->key + 2, name, nlen);
    d->key[2 + nlen] = 0;
    memcpy(d->key + 3 + nlen, id, idlen);
    *klen = (uint32_t)total;
    return HXQ_OK;
}

/* 00 'm' name, in d->key. */
static hxq_status meta_key(hxq_docs *d, const char *name, uint32_t nlen,
                           uint32_t *klen)
{
    if (2ull + nlen > d->max_key)
        return HXQ_E_TOO_LARGE;
    d->key[0] = 0;
    d->key[1] = 'm';
    memcpy(d->key + 2, name, nlen);
    *klen = 2 + nlen;
    return HXQ_OK;
}

static int name_cmp(const char *a, uint32_t al, const char *b, uint32_t bl)
{
    int r = memcmp(a, b, al < bl ? al : bl);
    return r ? r : al < bl ? -1 : al > bl;
}

/* Where name is in c[0..n), or would go: *found says which. */
static uint32_t find_in(const collection *c, uint32_t n, const char *name, uint32_t len,
                        int *found)
{
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        int r = name_cmp(c[mid].name, c[mid].len, name, len);
        if (r == 0) {
            *found = 1;
            return mid;
        }
        if (r < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    *found = 0;
    return lo;
}

static uint32_t coll_find(const hxq_docs *d, const char *name, uint32_t len,
                          int *found)
{
    return find_in(d->c, d->n, name, len, found);
}

static collection *coll_get(hxq_docs *d, const char *name, uint32_t len)
{
    int found;
    uint32_t i = coll_find(d, name, len, &found);
    return found ? &d->c[i] : NULL;
}

/* The collection, made (empty, in memory only) if missing: *made. */
static hxq_status coll_make(hxq_docs *d, const char *name, uint32_t len,
                            uint32_t *idx, int *made)
{
    int found;
    uint32_t i = coll_find(d, name, len, &found);
    char *copy;
    *made = 0;
    if (found) {
        *idx = i;
        return HXQ_OK;
    }
    if (d->n == d->cap) {
        uint32_t cap = d->cap ? d->cap * 2 : 8;
        collection *nc;
        if (cap < d->cap)
            return HXQ_E_NOMEM;
        nc = (collection *)hxq__realloc(d->mem, d->c, (size_t)d->cap * sizeof *nc,
                                  (size_t)cap * sizeof *nc);
        if (!nc)
            return HXQ_E_NOMEM;
        d->c = nc;
        d->cap = cap;
    }
    copy = (char *)hxq__alloc(d->mem, (size_t)len + 1);
    if (!copy)
        return HXQ_E_NOMEM;
    memcpy(copy, name, len);
    copy[len] = 0;
    memmove(&d->c[i + 1], &d->c[i], (size_t)(d->n - i) * sizeof *d->c);
    memset(&d->c[i], 0, sizeof *d->c);
    d->c[i].name = copy;
    d->c[i].len = len;
    d->c[i].next_id = 1;
    d->n++;
    *idx = i;
    *made = 1;
    return HXQ_OK;
}

static void coll_remove(hxq_docs *d, uint32_t i)
{
    hxq__docs_ix_free(d, &d->c[i]);
    hxq__free(d->mem, d->c[i].name, (size_t)d->c[i].len + 1);
    memmove(&d->c[i], &d->c[i + 1], (size_t)(d->n - i - 1) * sizeof *d->c);
    d->n--;
}

/* A collection with no documents and no metadata is gone. */
static void coll_tidy(hxq_docs *d, uint32_t i)
{
    if (d->c[i].count == 0 && !d->c[i].has_meta)
        coll_remove(d, i);
}

static uint64_t be64(const uint8_t *p)
{
    uint64_t v = 0;
    int i;
    for (i = 0; i < 8; i++)
        v = (v << 8) | p[i];
    return v;
}

void hxq_doc_id(uint64_t n, uint8_t out[8])
{
    int i;
    for (i = 0; i < 8; i++)
        out[i] = (uint8_t)(n >> (8 * (7 - i)));
}

/* An 8-byte id n moves the next number id past it. */
static void saw_id(collection *c, const uint8_t *id, uint32_t idlen)
{
    uint64_t v;
    if (idlen != 8 || c->next_id == 0)
        return;
    v = be64(id);
    if (v >= c->next_id)
        c->next_id = v == UINT64_MAX ? 0 : v + 1;
}

/* ---- transactions: the collections as they were ------------------------------------- */

/*
 * A transaction's writes change the collections at once, as any write
 * does. At its begin the collections are copied (names, counts, next ids,
 * declared indexes, but no built index); a rollback puts the copy back,
 * with the built indexes of the collections the transaction did not touch
 * moved over (their records did not move). The others are built again
 * when next wanted. So a rollback needs no memory.
 */

static void colls_free(hxq_docs *d, collection *c, uint32_t n, uint32_t cap)
{
    uint32_t i;
    for (i = 0; i < n; i++) {
        hxq__docs_ix_free(d, &c[i]);
        hxq__free(d->mem, c[i].name, (size_t)c[i].len + 1);
    }
    hxq__free(d->mem, c, (size_t)cap * sizeof *c);
}

static void saved_free(hxq_docs *d)
{
    colls_free(d, d->saved, d->nsaved, d->nsaved);
    d->saved = NULL;
    d->nsaved = 0;
}

/* A copy of collection c into *o (zeroed by the caller), its indexes
 * declared but not built. */
static hxq_status coll_copy(hxq_docs *d, const collection *c, collection *o)
{
    uint32_t i;
    o->name = (char *)hxq__alloc(d->mem, (size_t)c->len + 1);
    if (!o->name)
        return HXQ_E_NOMEM;
    memcpy(o->name, c->name, (size_t)c->len + 1);
    o->len = c->len;
    o->count = c->count;
    o->next_id = c->next_id;
    o->has_meta = c->has_meta;
    if (!c->ix)
        return HXQ_OK;
    o->ix = (hxq__cindex *)hxq__alloc(d->mem, (size_t)c->cix * sizeof *o->ix);
    if (!o->ix)
        return HXQ_E_NOMEM;
    o->cix = c->cix;
    for (i = 0; i < c->nix; i++) {
        hxq__cindex *x = &o->ix[i];
        hxq_status s;
        memset(x, 0, sizeof *x);
        o->nix = i + 1; /* so that hxq__docs_ix_free frees it */
        s = hxq__ix_decl(d, c->ix[i].text, c->ix[i].tlen, x, NULL);
        if (s != HXQ_OK)
            return s; /* it parsed when it was declared: only NOMEM */
        x->unique = c->ix[i].unique;
    }
    return HXQ_OK;
}

/* A copy of the collections, their indexes declared but not built. */
static hxq_status colls_take(hxq_docs *d, collection **out, uint32_t *n)
{
    collection *c;
    uint32_t i;
    *out = NULL;
    *n = 0;
    if (d->n == 0)
        return HXQ_OK;
    c = (collection *)hxq__alloc_array(d->mem, d->n, sizeof *c);
    if (!c)
        return HXQ_E_NOMEM;
    memset(c, 0, (size_t)d->n * sizeof *c);
    for (i = 0; i < d->n; i++) {
        hxq_status s = coll_copy(d, &d->c[i], &c[i]);
        if (s != HXQ_OK) {
            colls_free(d, c, i + 1, d->n);
            return s;
        }
    }
    *out = c;
    *n = d->n;
    return HXQ_OK;
}

static hxq_status saved_take(hxq_docs *d)
{
    return colls_take(d, &d->saved, &d->nsaved);
}

/* The copy becomes the collections; needs no memory. */
static void saved_restore(hxq_docs *d)
{
    uint32_t i, j;
    for (i = 0; i < d->nsaved; i++) {
        collection *o = &d->saved[i];
        int found;
        collection *c;
        j = coll_find(d, o->name, o->len, &found);
        if (!found)
            continue;
        c = &d->c[j];
        if (c->touched)
            continue;
        for (j = 0; j < o->nix && j < c->nix; j++) /* the same declarations */
            if (hxq__ix_same(&o->ix[j], &c->ix[j])) {
                o->ix[j].ix = c->ix[j].ix;
                o->ix[j].loaded = c->ix[j].loaded;
                c->ix[j].ix = NULL;
            }
    }
    colls_free(d, d->c, d->n, d->cap);
    d->c = d->saved;
    d->n = d->cap = d->nsaved;
    d->saved = NULL;
    d->nsaved = 0;
}

static void untouch(hxq_docs *d)
{
    uint32_t i;
    for (i = 0; i < d->n; i++)
        d->c[i].touched = 0;
}

hxq_status hxq_docs_begin(hxq_docs *docs)
{
    hxq_status s;
    if (!docs)
        return HXQ_E_INVALID;
    if (docs->txn || docs->cursors || hxq__db_attached(docs->db) > 1)
        return HXQ_E_BUSY;
    s = fresh(docs);
    if (s == HXQ_OK)
        s = saved_take(docs);
    if (s != HXQ_OK)
        return s;
    s = hxq__begin_raw(docs->db);
    if (s != HXQ_OK) {
        saved_free(docs);
        return s;
    }
    untouch(docs);
    docs->txn = 1;
    return HXQ_OK;
}

hxq_status hxq_docs_commit(hxq_docs *docs)
{
    hxq_status s;
    if (!docs)
        return HXQ_E_INVALID;
    if (!docs->txn)
        return HXQ_E_INVALID;
    if (docs->cursors)
        return HXQ_E_BUSY;
    s = hxq__commit_raw(docs->db);
    if (s != HXQ_OK)
        return s; /* still open (or the handle failed: roll back) */
    saved_free(docs);
    docs->txn = 0;
    return HXQ_OK;
}

hxq_status hxq_docs_rollback(hxq_docs *docs)
{
    hxq_status s;
    if (!docs)
        return HXQ_E_INVALID;
    if (!docs->txn)
        return HXQ_E_INVALID;
    if (docs->cursors)
        return HXQ_E_BUSY;
    s = hxq__rollback_raw(docs->db);
    saved_restore(docs);
    docs->txn = 0;
    return s;
}

/* ---- the handle ---------------------------------------------------------------- */

/* ---- the collections in checkpoints, and catching up from notes ------------------ */

/*
 * The section the store puts in its checkpoints (docs/FORMAT.md): a CBOR
 * array of collections, each [name, count, next number id, has metadata,
 * [index paths]].
 */
/* The section: the collections cs[0..n), each with its built indexes'
 * entries when `save` (7.0: a sixth element). */
/* save: 0, the indexes' declarations only (before 7.0); 1, their entries
 * too; 2, the entries mapped into a compaction's copy. */
static hxq_status section_encode(hxq_docs *d, const collection *cs, uint32_t n, int save,
                                 const uint8_t **bytes, size_t *len)
{
    hxq_buf *b = &d->sect;
    uint32_t i, j;
    b->n = 0;
    hxq__cbor_put_head(b, 4, n);
    for (i = 0; i < n; i++) {
        const collection *c = &cs[i];
        hxq__cbor_put_head(b, 4, save ? 6 : 5);
        hxq__cbor_put_head(b, 3, c->len);
        hxq__buf_put(b, c->name, c->len);
        hxq__cbor_put_head(b, 0, c->count);
        hxq__cbor_put_head(b, 0, c->next_id);
        hxq__buf_byte(b, c->has_meta ? 0xF5 : 0xF4);
        hxq__cbor_put_head(b, 4, c->nix);
        for (j = 0; j < c->nix; j++)
            hxq__ix_decl_put(&c->ix[j], b);
        if (save) { /* each index's entries, or null: not built */
            hxq__cbor_put_head(b, 4, c->nix);
            for (j = 0; j < c->nix; j++) {
                const hxq__dix *x = save == 2 ? c->ix[j].mapped : c->ix[j].ix;
                if (!x) {
                    hxq__buf_byte(b, 0xF6);
                    continue;
                }
                hxq__cbor_put_head(b, 2,
                                   (uint64_t)hxq__dix_count(x) * (hxq__dix_width(x) + 8));
                hxq__docs_ix_save(x, b);
            }
        }
    }
    if (b->nomem) {
        b->nomem = 0;
        return HXQ_E_NOMEM;
    }
    *bytes = b->p;
    *len = b->n;
    return HXQ_OK;
}

static hxq_status section_make(void *ctx, const uint8_t **bytes, size_t *len)
{
    hxq_docs *d = (hxq_docs *)ctx;
    int copy = hxq__db_section_is_copy(d->db);
    if (d->stale)
        return HXQ_E_INVALID; /* not the store's: no section */
    if (hxq__db_section_major(d->db) < HXQ_FORMAT_SAVED_IX)
        return section_encode(d, d->c, d->n, 0, bytes, len);
    if (copy) { /* 7.0, a compaction's copy: the built indexes at its offsets
                   (one that does not map, for memory too, is saved as none) */
        uint32_t i, j;
        for (i = 0; i < d->n; i++)
            for (j = 0; j < d->c[i].nix; j++)
                hxq__docs_ix_map(d, &d->c[i], &d->c[i].ix[j]);
    }
    return section_encode(d, d->c, d->n, copy ? 2 : 1, bytes, len);
}

/* A document snapshot's copy: its collections as they were. */
static hxq_status dsnap_section(void *ctx, const uint8_t **bytes, size_t *len)
{
    hxq_dsnap *ds = (hxq_dsnap *)ctx;
    return section_encode(ds->d, ds->c, ds->n, 0, bytes, len); /* (none built) */
}

/* One CBOR head of the given major at p[*at..n), moving *at past it. */
static hxq_status sec_head(const uint8_t *p, size_t n, size_t *at, uint8_t major,
                           uint64_t *arg)
{
    hxq_chead h;
    if (*at >= n || hxq__cbor_head(p + *at, n - *at, &h) != HXQ_OK || h.major != major)
        return HXQ_E_CORRUPT;
    *at += h.len;
    *arg = h.arg;
    return HXQ_OK;
}

/* A text string's bytes at p[*at..n). */
static hxq_status sec_text(const uint8_t *p, size_t n, size_t *at,
                           const uint8_t **t, size_t *tlen)
{
    uint64_t len;
    hxq_status s = sec_head(p, n, at, 3, &len);
    if (s != HXQ_OK)
        return s;
    if (len > n - *at)
        return HXQ_E_CORRUPT;
    *t = p + *at;
    *tlen = (size_t)len;
    *at += (size_t)len;
    return HXQ_OK;
}

/* Collections from the section of the checkpoint the store opened from. */
static hxq_status section_load(hxq_docs *d, uint64_t off, uint32_t len)
{
    const uint8_t *p;
    size_t at = 0;
    uint64_t n, k;
    hxq_status s;

    p = hxq__db_section_bytes(d->db); /* read once, by the store's open */
    if (!p) {
        d->buf.n = 0;
        if (hxq__buf_reserve(&d->buf, len ? len : 1) != 0) {
            d->buf.nomem = 0;
            return HXQ_E_NOMEM;
        }
        s = hxq__db_read_bytes(d->db, off, d->buf.p, len);
        if (s != HXQ_OK)
            return s;
        p = d->buf.p;
    }
    s = sec_head(p, len, &at, 4, &n);
    for (k = 0; s == HXQ_OK && k < n; k++) {
        const uint8_t *name;
        size_t nlen;
        uint64_t five, count, next, nix, j;
        uint32_t idx;
        int made;
        collection *c;
        s = sec_head(p, len, &at, 4, &five);
        if (s == HXQ_OK && five != 5 &&
            !(five == 6 && hxq__db_major(d->db) >= HXQ_FORMAT_SAVED_IX))
            s = HXQ_E_CORRUPT;
        if (s == HXQ_OK)
            s = sec_text(p, len, &at, &name, &nlen);
        if (s == HXQ_OK && (nlen == 0 || nlen > NAME_MAX_BYTES))
            s = HXQ_E_CORRUPT;
        if (s == HXQ_OK)
            s = sec_head(p, len, &at, 0, &count);
        if (s == HXQ_OK)
            s = sec_head(p, len, &at, 0, &next);
        if (s == HXQ_OK && (at >= len || (p[at] != 0xF4 && p[at] != 0xF5)))
            s = HXQ_E_CORRUPT;
        if (s != HXQ_OK)
            break;
        s = coll_make(d, (const char *)name, (uint32_t)nlen, &idx, &made);
        if (s == HXQ_OK && !made)
            s = HXQ_E_CORRUPT; /* a name twice */
        if (s != HXQ_OK)
            break;
        c = &d->c[idx];
        c->count = count;
        c->next_id = next;
        c->has_meta = p[at++] == 0xF5;
        s = sec_head(p, len, &at, 4, &nix);
        if (s == HXQ_OK && nix > HXQ_MAX_INDEXES)
            s = HXQ_E_CORRUPT;
        if (s == HXQ_OK && nix) {
            c->ix = (hxq__cindex *)hxq__alloc(d->mem,
                                              (size_t)HXQ_MAX_INDEXES * sizeof *c->ix);
            if (!c->ix)
                s = HXQ_E_NOMEM;
            else
                c->cix = HXQ_MAX_INDEXES;
        }
        for (j = 0; s == HXQ_OK && j < nix; j++) {
            hxq__cindex *x = &c->ix[c->nix];
            size_t used;
            memset(x, 0, sizeof *x);
            s = hxq__ix_decl_cbor(d, p + at, len - at, &used, x);
            if (s != HXQ_OK)
                break;
            at += used;
            c->nix++;
        }
        if (s == HXQ_OK && five == 6) { /* the saved indexes (7.0) */
            uint64_t m;
            s = sec_head(p, len, &at, 4, &m);
            if (s == HXQ_OK && m != c->nix)
                s = HXQ_E_CORRUPT;
            for (j = 0; s == HXQ_OK && j < m; j++) {
                uint64_t blen;
                hxq_status ls;
                if (at < len && p[at] == 0xF6) { /* not built */
                    at++;
                    continue;
                }
                s = sec_head(p, len, &at, 2, &blen);
                if (s == HXQ_OK && blen > len - at)
                    s = HXQ_E_CORRUPT;
                if (s != HXQ_OK)
                    break;
                /* entries that are not an index of records before the
                 * checkpoint are never used: the index is built when wanted */
                ls = hxq__docs_ix_load(d, &c->ix[j], p + at, (size_t)blen, off);
                if (ls == HXQ_E_NOMEM)
                    s = ls;
                at += (size_t)blen;
            }
        }
    }
    if (s == HXQ_OK && at != len)
        s = HXQ_E_CORRUPT;
    return s;
}

/*
 * Apply one of the store's notes: the record at n->rec, of a key starting
 * 00, replaced the key's record at n->old (or made it). Counts, ids,
 * collections, index declarations and built indexes follow it.
 */
static hxq_status apply_note(hxq_docs *d, const hxq__note *n)
{
    uint32_t kl, idx;
    int op, made, existed = n->old != HXQ_NOTE_NONE;
    const uint8_t *k = d->key;
    hxq_status s = hxq__db_record_key(d->db, n->rec, &op, d->key, &kl);
    if (s != HXQ_OK)
        return s;
    if (kl < 3 || k[0] != 0)
        return HXQ_OK;
    if (k[1] == 'd') {
        const uint8_t *sep = (const uint8_t *)memchr(k + 2, 0, kl - 2);
        uint32_t nlen;
        collection *c;
        if (!sep || sep == k + 2 || sep == k + kl - 1)
            return HXQ_OK; /* not a document key */
        nlen = (uint32_t)(sep - (k + 2));
        if (op == HXQ_OP_PUT) {
            s = coll_make(d, (const char *)k + 2, nlen, &idx, &made);
            if (s != HXQ_OK)
                return s;
            c = &d->c[idx];
            if (!existed)
                c->count++;
            saw_id(c, sep + 1, kl - 3 - nlen);
            return hxq__docs_ix_move(d, c, n->old, n->rec);
        }
        if (!existed)
            return HXQ_OK; /* a delete of nothing changes nothing */
        idx = coll_find(d, (const char *)k + 2, nlen, &made);
        if (!made || d->c[idx].count == 0)
            return HXQ_E_CORRUPT; /* the store had it */
        c = &d->c[idx];
        s = hxq__docs_ix_move(d, c, n->old, HXQ_NOTE_NONE);
        if (s != HXQ_OK)
            return s;
        c->count--;
        coll_tidy(d, idx);
        return HXQ_OK;
    }
    if (k[1] == 'm') {
        collection *c;
        if (op == HXQ_OP_PUT) {
            uint32_t vl = 0;
            s = coll_make(d, (const char *)k + 2, kl - 2, &idx, &made);
            if (s != HXQ_OK)
                return s;
            c = &d->c[idx];
            c->has_meta = 1;
            hxq__docs_ix_free(d, c); /* declared anew: built when wanted */
            d->buf.n = 0;
            s = hxq__db_read_at(d->db, n->rec, NULL, &kl, d->buf.p,
                                (uint32_t)d->buf.cap, &vl);
            if (s == HXQ_E_TOO_LARGE) {
                if (hxq__buf_reserve(&d->buf, vl) != 0) {
                    d->buf.nomem = 0;
                    return HXQ_E_NOMEM;
                }
                s = hxq__db_read_at(d->db, n->rec, NULL, &kl, d->buf.p, vl, &vl);
            }
            if (s == HXQ_OK)
                s = hxq__docs_ix_meta(d, c, d->buf.p, vl);
            return s;
        }
        idx = coll_find(d, (const char *)k + 2, kl - 2, &made);
        if (!made)
            return existed ? HXQ_E_CORRUPT : HXQ_OK;
        c = &d->c[idx];
        c->has_meta = 0;
        hxq__docs_ix_free(d, c);
        coll_tidy(d, idx);
    }
    return HXQ_OK;
}

/* The collections at open: from the section of the checkpoint the store
 * opened from and its notes of what followed, if it has both; else by
 * reading every key. */
static hxq_status docs_load(hxq_docs *d)
{
    const hxq__note *notes;
    uint64_t off;
    uint32_t len;
    size_t n, i;
    hxq_status s;
    if (hxq__db_section(d->db, &off, &len) && hxq__db_notes(d->db, &notes, &n)) {
        s = section_load(d, off, len);
        for (i = 0; s == HXQ_OK && i < n; i++)
            s = apply_note(d, &notes[i]);
    } else {
        s = docs_scan(d);
    }
    hxq__db_notes_drop(d->db);
    return s;
}

static void docs_free(hxq_docs *d)
{
    uint32_t i;
    for (i = 0; i < d->n; i++) {
        hxq__docs_ix_free(d, &d->c[i]);
        hxq__free(d->mem, d->c[i].name, (size_t)d->c[i].len + 1);
    }
    hxq__free(d->mem, d->c, (size_t)d->cap * sizeof *d->c);
    saved_free(d);
    hxq__free(d->mem, d->key, d->max_key);
    if (d->ikeys)
        hxq__free(d->mem, d->ikeys, IKEYS_BYTES);
    hxq__buf_free(&d->buf);
    hxq__buf_free(&d->json);
    hxq__buf_free(&d->old);
    hxq__buf_free(&d->other);
    hxq__buf_free(&d->mk);
    hxq__buf_free(&d->sect);
    hxq__free(d->mem, d, sizeof *d);
}

/* Learn the collections and their declared indexes: one pass over the
 * store. (Indexes are built when a query first wants them.) */
static hxq_status docs_scan(hxq_docs *d)
{
    hxq_iter *it;
    const void *kp;
    uint32_t kl, vl;
    hxq_status s = hxq_iter_open(d->db, &it);
    if (s != HXQ_OK)
        return s;
    hxq__iter_show_all(it); /* expired documents count until a purge */
    while ((s = hxq_iter_next(it, &kp, &kl, &vl)) == HXQ_OK) {
        const uint8_t *k = (const uint8_t *)kp;
        uint32_t idx, nlen;
        int made;
        if (kl < 3 || k[0] != 0)
            continue;
        if (k[1] == 'm') {
            s = coll_make(d, (const char *)k + 2, kl - 2, &idx, &made);
            if (s != HXQ_OK)
                break;
            d->c[idx].has_meta = 1;
            d->buf.n = 0;
            if (hxq__buf_reserve(&d->buf, vl ? vl : 1) != 0) {
                s = HXQ_E_NOMEM;
                break;
            }
            s = hxq_iter_value(it, d->buf.p, vl, &vl);
            if (s == HXQ_OK && d->c[idx].ix == NULL)
                s = hxq__docs_ix_meta(d, &d->c[idx], d->buf.p, vl);
            if (s != HXQ_OK)
                break;
        } else if (k[1] == 'd') {
            const uint8_t *sep = (const uint8_t *)memchr(k + 2, 0, kl - 2);
            if (!sep || sep == k + 2 || sep == k + kl - 1)
                continue; /* not a document key */
            nlen = (uint32_t)(sep - (k + 2));
            s = coll_make(d, (const char *)k + 2, nlen, &idx, &made);
            if (s != HXQ_OK)
                break;
            d->c[idx].count++;
            saw_id(&d->c[idx], sep + 1, kl - 3 - nlen);
        }
    }
    hxq_iter_close(it);
    return s == HXQ_NOT_FOUND ? HXQ_OK : s;
}

/* ---- shared readers: catching up ------------------------------------------------- */

/* Learn the collections again from the store, into a new table that
 * replaces the old one when done: from the checkpoint the store switched
 * to and what follows it (`from_ckpt`, after a refresh to a compacted
 * file), with the indexes it saved, else by reading every key. On failure
 * the old table stays, but stale (d->stale): it is never used, only freed
 * or replaced. Built indexes go: they are built again when next wanted. */
static hxq_status rescan(hxq_docs *d, int from_ckpt)
{
    collection *oc = d->c;
    uint32_t on = d->n, ocap = d->cap;
    hxq_status s;
    d->c = NULL;
    d->n = d->cap = 0;
    s = from_ckpt ? docs_load(d) : docs_scan(d);
    if (s != HXQ_OK && s != HXQ_E_NOMEM && from_ckpt) {
        /* a section that does not load: learned by reading every key */
        colls_free(d, d->c, d->n, d->cap);
        d->c = NULL;
        d->n = d->cap = 0;
        s = docs_scan(d);
    }
    if (s != HXQ_OK) {
        colls_free(d, d->c, d->n, d->cap);
        d->c = oc;
        d->n = on;
        d->cap = ocap;
        hxq__docs_ix_unbuild(d); /* their records may have moved */
        d->stale = 1;
        return s;
    }
    colls_free(d, oc, on, ocap);
    d->stale = 0;
    return HXQ_OK;
}

/* Every call that looks at the collections first makes sure they are
 * the store's. */
static hxq_status fresh(hxq_docs *d)
{
    return d->stale ? rescan(d, 0) : HXQ_OK;
}

hxq_status hxq_docs_refresh(hxq_docs *docs)
{
    hxq_status s, r;
    int changed;
    if (!docs)
        return HXQ_E_INVALID;
    if (docs->cursors || hxq__db_attached(docs->db) > 1)
        return HXQ_E_BUSY; /* they would be left behind */
    s = hxq__refresh_raw(docs->db, &changed, 1);
    if (changed == 2) /* a compacted file: as at an open */
        return rescan(docs, 1);
    /* Record by record, from the store's notes; if they are incomplete,
     * or one cannot be applied (memory), everything is learned again. */
    if (changed && !docs->stale) {
        const hxq__note *notes;
        size_t n, i;
        if (s == HXQ_OK && hxq__db_notes(docs->db, &notes, &n)) {
            for (i = 0; i < n && !docs->stale; i++)
                if (apply_note(docs, &notes[i]) != HXQ_OK)
                    docs->stale = 1;
        } else {
            docs->stale = 1;
        }
    }
    hxq__db_notes_drop(docs->db);
    if (!docs->stale)
        return s;
    r = rescan(docs, 0);
    return s != HXQ_OK ? s : r;
}

hxq_status hxq_docs_open(hxq_db *db, hxq_docs **out)
{
    hxq_mem *mem;
    hxq_docs *d;
    hxq_status s;
    if (!out)
        return HXQ_E_INVALID;
    *out = NULL;
    if (!db)
        return HXQ_E_INVALID;
    mem = hxq__db_mem(db);
    d = (hxq_docs *)hxq__alloc(mem, sizeof *d);
    if (!d)
        return HXQ_E_NOMEM;
    memset(d, 0, sizeof *d);
    d->db = db;
    d->mem = mem;
    hxq__db_limits(db, &d->max_key, &d->max_value);
    hxq__buf_init(&d->buf, mem);
    hxq__buf_init(&d->json, mem);
    hxq__buf_init(&d->old, mem);
    hxq__buf_init(&d->other, mem);
    hxq__buf_init(&d->mk, mem);
    hxq__buf_init(&d->sect, mem);
    d->key = (uint8_t *)hxq__alloc(mem, d->max_key);
    d->ikeys = (uint8_t *)hxq__alloc(mem, IKEYS_BYTES);
    s = d->key && d->ikeys ? docs_load(d) : HXQ_E_NOMEM;
    if (s == HXQ_OK)
        s = hxq__db_attach(db, +1);
    if (s != HXQ_OK) {
        docs_free(d);
        return s;
    }
    if (hxq__db_attached(db) == 1) {
        hxq__db_set_section(db, section_make, d);
        hxq__db_set_purge(db, purge_hook, d);
    }
    *out = d;
    return HXQ_OK;
}

hxq_status hxq_docs_close(hxq_docs *docs)
{
    if (!docs)
        return HXQ_OK;
    if (docs->cursors || docs->queries || docs->dsnaps)
        return HXQ_E_BUSY;
    if (docs->txn)
        hxq_docs_rollback(docs);
    hxq__db_unset_section(docs->db, docs);
    hxq__db_unset_purge(docs->db, docs);
    hxq__db_attach(docs->db, -1);
    docs_free(docs);
    return HXQ_OK;
}

/* After a compaction's call: if it finished (records moved), each index
 * is the one mapped into the copy as its checkpoint was written, or is
 * built again when next wanted; else nothing mapped is kept. */
static void compacted(hxq_docs *docs, hxq_status s, int done)
{
    if (s == HXQ_OK && done)
        hxq__docs_ix_take_mapped(docs);
    else
        hxq__docs_ix_drop_mapped(docs);
}

hxq_status hxq_docs_compact_to(hxq_docs *docs, const hxq_storage *dst)
{
    hxq_status s;
    if (!docs)
        return HXQ_E_INVALID;
    if (docs->cursors)
        return HXQ_E_BUSY;
    s = hxq__compact_to_raw(docs->db, dst);
    compacted(docs, s, 1);
    return s;
}

hxq_status hxq_docs_compact(hxq_docs *docs)
{
    if (!docs)
        return HXQ_E_INVALID;
    if (docs->cursors)
        return HXQ_E_BUSY;
    {
        hxq_status s = hxq__compact_raw(docs->db);
        compacted(docs, s, 1);
        return s;
    }
}

static hxq_status compact_ok(hxq_docs *docs)
{
    if (!docs)
        return HXQ_E_INVALID;
    if (docs->cursors)
        return HXQ_E_BUSY;
    return HXQ_OK;
}

hxq_status hxq_docs_compact_begin(hxq_docs *docs)
{
    hxq_status s = compact_ok(docs);
    return s == HXQ_OK ? hxq__compact_begin_raw(docs->db, NULL) : s;
}

hxq_status hxq_docs_compact_begin_to(hxq_docs *docs, const hxq_storage *dst)
{
    hxq_status s = compact_ok(docs);
    if (s == HXQ_OK && !dst)
        s = HXQ_E_INVALID;
    return s == HXQ_OK ? hxq__compact_begin_raw(docs->db, dst) : s;
}

hxq_status hxq_docs_compact_step(hxq_docs *docs, uint64_t budget, int *done)
{
    int d = 0;
    hxq_status s = compact_ok(docs);
    if (done)
        *done = 0;
    if (s != HXQ_OK)
        return s;
    s = hxq__compact_step_raw(docs->db, budget, &d);
    compacted(docs, s, d);
    if (done)
        *done = d;
    return s;
}

hxq_status hxq_docs_compact_abort(hxq_docs *docs)
{
    if (!docs)
        return HXQ_E_INVALID;
    return hxq__compact_abort_raw(docs->db); /* (nothing mapped: see compacted) */
}

/* ---- collections ------------------------------------------------------------------- */

hxq_status hxq_coll_create(hxq_docs *docs, const char *name)
{
    uint32_t nlen, klen, idx;
    int made;
    static const uint8_t empty_map = 0xA0;
    hxq_status s;
    if (!docs)
        return HXQ_E_INVALID;
    s = fresh(docs);
    if (s != HXQ_OK)
        return s;
    s = name_ok(name, &nlen);
    if (s != HXQ_OK)
        return s;
    if (docs->cursors)
        return HXQ_E_BUSY;
    s = coll_make(docs, name, nlen, &idx, &made);
    if (s != HXQ_OK)
        return s;
    if (docs->c[idx].has_meta)
        return HXQ_OK;
    docs->c[idx].touched = 1;
    s = meta_key(docs, name, nlen, &klen);
    if (s == HXQ_OK)
        s = hxq__put_raw(docs->db, docs->key, klen, &empty_map, 1);
    if (s != HXQ_OK) {
        if (made)
            coll_remove(docs, idx);
        return s;
    }
    docs->c[idx].has_meta = 1;
    return HXQ_OK;
}

hxq_status hxq_coll_info(hxq_docs *docs, const char *name, uint64_t *count)
{
    uint32_t nlen;
    collection *c;
    hxq_status s;
    if (!docs)
        return HXQ_E_INVALID;
    s = fresh(docs);
    if (s != HXQ_OK)
        return s;
    s = name_ok(name, &nlen);
    if (s != HXQ_OK)
        return s;
    c = coll_get(docs, name, nlen);
    if (!c)
        return HXQ_NOT_FOUND;
    if (count)
        *count = c->count;
    return HXQ_OK;
}

hxq_status hxq_coll_at(hxq_docs *docs, uint32_t i, const char **name,
                       uint64_t *count)
{
    hxq_status s;
    if (!docs)
        return HXQ_E_INVALID;
    s = fresh(docs);
    if (s != HXQ_OK)
        return s;
    if (i >= docs->n)
        return HXQ_NOT_FOUND;
    if (name)
        *name = docs->c[i].name;
    if (count)
        *count = docs->c[i].count;
    return HXQ_OK;
}

int hxq__docs_in_coll(const uint8_t *k, uint32_t kl, const char *name,
                      uint32_t nlen)
{
    return kl > 3 + nlen && k[0] == 0 && k[1] == 'd' &&
           memcmp(k + 2, name, nlen) == 0 && k[2 + nlen] == 0;
}

hxq_status hxq__docs_iter(hxq_docs *d, const char *name, uint32_t nlen, int all,
                          hxq_iter **it)
{
    uint8_t p[3 + 255];
    hxq_status s;
    if (!hxq__db_ordered(d->db) || nlen > 255) {
        s = hxq_iter_open(d->db, it);
    } else {
        p[0] = 0; /* 00 'd' name 00: the collection's document keys */
        p[1] = 'd';
        memcpy(p + 2, name, nlen);
        p[2 + nlen] = 0;
        s = hxq_iter_open_prefix(d->db, p, 3 + nlen, 0, it);
    }
    if (s == HXQ_OK && all)
        hxq__iter_show_all(*it);
    return s;
}

hxq_status hxq_coll_drop(hxq_docs *docs, const char *name)
{
    uint32_t nlen, idx, klen;
    int found;
    size_t cap;
    uint8_t *chunk;
    hxq_status s;

    if (!docs)
        return HXQ_E_INVALID;
    s = name_ok(name, &nlen);
    if (s == HXQ_OK)
        s = fresh(docs);
    if (s != HXQ_OK)
        return s;
    if (docs->cursors)
        return HXQ_E_BUSY;
    idx = coll_find(docs, name, nlen, &found);
    if (!found)
        return HXQ_NOT_FOUND;
    docs->c[idx].touched = 1;
    /* the collection's built indexes go (no upkeep while its documents do);
     * if the drop stops part-way, they are built again when needed */
    {
        uint32_t i;
        for (i = 0; i < docs->c[idx].nix; i++)
            hxq__docs_ix_unbuild_one(docs, &docs->c[idx].ix[i]);
    }

    /* Collect keys a chunk at a time (no deletes while iterating), delete
     * them, and go again until none are left. */
    cap = DROP_CHUNK > (size_t)docs->max_key + 4 ? DROP_CHUNK : (size_t)docs->max_key + 4;
    chunk = (uint8_t *)hxq__alloc(docs->mem, cap);
    if (!chunk)
        return HXQ_E_NOMEM;
    while (s == HXQ_OK && docs->c[idx].count > 0) {
        hxq_iter *it;
        const void *kp;
        uint32_t kl;
        size_t used = 0, at;
        s = hxq__docs_iter(docs, name, nlen, 1, &it); /* expired ones too */
        if (s != HXQ_OK)
            break;
        while ((s = hxq_iter_next(it, &kp, &kl, NULL)) == HXQ_OK) {
            if (!hxq__docs_in_coll((const uint8_t *)kp, kl, name, nlen))
                continue;
            if (cap - used < 4 + (size_t)kl)
                break; /* full: delete these, then look again */
            memcpy(chunk + used, &kl, 4);
            memcpy(chunk + used + 4, kp, kl);
            used += 4 + (size_t)kl;
        }
        hxq_iter_close(it);
        if (s != HXQ_OK && s != HXQ_NOT_FOUND)
            break;
        s = HXQ_OK;
        if (used == 0) /* the count said more: the store disagrees */
            break;
        for (at = 0; at < used && s == HXQ_OK; at += 4 + (size_t)kl) {
            memcpy(&kl, chunk + at, 4);
            s = hxq__delete_raw(docs->db, chunk + at + 4, kl);
            if (s == HXQ_OK)
                docs->c[idx].count--;
        }
    }
    hxq__free(docs->mem, chunk, cap);
    if (s == HXQ_OK && docs->c[idx].has_meta) {
        s = meta_key(docs, name, nlen, &klen);
        if (s == HXQ_OK)
            s = hxq__delete_raw(docs->db, docs->key, klen);
        if (s == HXQ_OK)
            docs->c[idx].has_meta = 0;
    }
    if (s == HXQ_OK)
        docs->c[idx].count = 0;
    coll_tidy(docs, idx);
    return s;
}

/* ---- indexes ------------------------------------------------------------------------ */

/* c's metadata into d->buf: its indexes, without index `skip` (-1: none),
 * with add (NULL: none). */
static hxq_status meta_encode(hxq_docs *d, const collection *c, int64_t skip,
                              const hxq__cindex *add)
{
    uint32_t i, count = c->nix - (skip >= 0) + (add != NULL);
    d->buf.n = 0;
    if (count == 0) {
        hxq__buf_byte(&d->buf, 0xA0);
    } else {
        hxq__buf_byte(&d->buf, 0xA1);
        hxq__cbor_put_head(&d->buf, 3, 7);
        hxq__buf_put(&d->buf, "indexes", 7);
        hxq__cbor_put_head(&d->buf, 4, count);
        for (i = 0; i < c->nix; i++)
            if ((int64_t)i != skip)
                hxq__ix_decl_put(&c->ix[i], &d->buf);
        if (add)
            hxq__ix_decl_put(add, &d->buf);
    }
    if (d->buf.nomem) {
        d->buf.nomem = 0;
        return HXQ_E_NOMEM;
    }
    return HXQ_OK;
}

/* Parse the paths of an index into *x (zeroed here; free with
 * hxq__ix_decl_free). */
static hxq_status index_decl(hxq_docs *d, const char *paths, hxq__cindex *x)
{
    memset(x, 0, sizeof *x);
    if (!paths)
        return HXQ_E_INVALID;
    return hxq__ix_decl(d, paths, strlen(paths), x, NULL);
}

static hxq_status index_create(hxq_docs *docs, const char *coll, const char *paths,
                               int unique)
{
    uint32_t nlen, idx, klen, i;
    int made;
    hxq__cindex t;
    collection *c;
    hxq_status s;

    if (!docs)
        return HXQ_E_INVALID;
    s = name_ok(coll, &nlen);
    if (s == HXQ_OK)
        s = fresh(docs);
    if (s == HXQ_OK)
        s = index_decl(docs, paths, &t);
    if (s != HXQ_OK)
        return s;
    t.unique = unique;
    if (docs->cursors) {
        hxq__ix_decl_free(docs->mem, &t);
        return HXQ_E_BUSY;
    }
    if (unique && t.multi) {
        hxq__ix_decl_free(docs->mem, &t);
        return HXQ_E_INVALID; /* (a multikey unique index: not in this phase) */
    }
    if ((hxq__ix_wide(&t) && hxq__db_major(docs->db) < HXQ_FORMAT_INDEXES) ||
        (t.multi && hxq__db_major(docs->db) < HXQ_FORMAT_MULTIKEY) ||
        (t.q && hxq__db_major(docs->db) < HXQ_FORMAT_EXPR_IX)) {
        hxq__ix_decl_free(docs->mem, &t);
        return HXQ_E_FORMAT; /* several paths, or unique: 9.0; [*]: 10.0; an
                                expression, or a filter: 12.0 */
    }
    s = coll_make(docs, coll, nlen, &idx, &made);
    if (s != HXQ_OK) {
        hxq__ix_decl_free(docs->mem, &t);
        return s;
    }
    c = &docs->c[idx];
    c->touched = 1;
    for (i = 0; i < c->nix; i++)
        if (hxq__ix_same(&c->ix[i], &t)) {
            hxq__ix_decl_free(docs->mem, &t);
            /* already there; the other uniqueness is another index */
            return c->ix[i].unique == unique ? HXQ_OK : HXQ_E_INVALID;
        }
    if (c->nix == HXQ_MAX_INDEXES) {
        s = HXQ_E_TOO_LARGE;
        goto undo;
    }
    if (unique) { /* built now, refused if two documents share a value */
        s = hxq__docs_ix_build_one(docs, c, &t);
        if (s == HXQ_OK)
            s = hxq__docs_ix_dups(docs, &t);
        if (s != HXQ_OK)
            goto undo;
    }
    if (!c->ix) {
        c->ix = (hxq__cindex *)hxq__alloc(docs->mem, (size_t)HXQ_MAX_INDEXES * sizeof *c->ix);
        if (!c->ix) {
            s = HXQ_E_NOMEM;
            goto undo;
        }
        c->cix = HXQ_MAX_INDEXES;
    }
    s = meta_encode(docs, c, -1, &t);
    if (s == HXQ_OK)
        s = meta_key(docs, coll, nlen, &klen);
    if (s == HXQ_OK)
        s = hxq__put_raw(docs->db, docs->key, klen, docs->buf.p, (uint32_t)docs->buf.n);
    if (s != HXQ_OK)
        goto undo;
    c->ix[c->nix++] = t; /* (else built when a query first wants it) */
    c->has_meta = 1;
    return HXQ_OK;

undo:
    hxq__docs_ix_unbuild_one(docs, &t);
    hxq__ix_decl_free(docs->mem, &t);
    if (made)
        coll_remove(docs, idx);
    return s;
}

hxq_status hxq_index_create(hxq_docs *docs, const char *coll, const char *paths)
{
    return index_create(docs, coll, paths, 0);
}

hxq_status hxq_index_create_unique(hxq_docs *docs, const char *coll, const char *paths)
{
    return index_create(docs, coll, paths, 1);
}

hxq_status hxq_index_drop(hxq_docs *docs, const char *coll, const char *paths)
{
    uint32_t nlen, klen, i;
    hxq__cindex t;
    collection *c;
    hxq__cindex *x;
    hxq_status s;

    if (!docs)
        return HXQ_E_INVALID;
    s = name_ok(coll, &nlen);
    if (s == HXQ_OK)
        s = fresh(docs);
    if (s == HXQ_OK)
        s = index_decl(docs, paths, &t);
    if (s != HXQ_OK)
        return s;
    if (docs->cursors) {
        hxq__ix_decl_free(docs->mem, &t);
        return HXQ_E_BUSY;
    }
    c = coll_get(docs, coll, nlen);
    for (i = 0; c && i < c->nix; i++)
        if (hxq__ix_same(&c->ix[i], &t))
            break;
    hxq__ix_decl_free(docs->mem, &t);
    if (!c || i == c->nix)
        return HXQ_NOT_FOUND;
    c->touched = 1;
    s = meta_encode(docs, c, i, NULL);
    if (s == HXQ_OK)
        s = meta_key(docs, coll, nlen, &klen);
    if (s == HXQ_OK)
        s = hxq__put_raw(docs->db, docs->key, klen, docs->buf.p, (uint32_t)docs->buf.n);
    if (s != HXQ_OK)
        return s;
    x = &c->ix[i];
    hxq__docs_ix_unbuild_one(docs, x);
    hxq__ix_decl_free(docs->mem, x);
    memmove(x, x + 1, (size_t)(c->nix - i - 1) * sizeof *x);
    c->nix--;
    return HXQ_OK;
}

hxq_status hxq_index_at(hxq_docs *docs, const char *coll, uint32_t i,
                        const char **path)
{
    uint32_t nlen;
    collection *c;
    hxq_status s;
    if (!docs)
        return HXQ_E_INVALID;
    s = name_ok(coll, &nlen);
    if (s == HXQ_OK)
        s = fresh(docs);
    if (s != HXQ_OK)
        return s;
    c = coll_get(docs, coll, nlen);
    if (!c || i >= c->nix)
        return HXQ_NOT_FOUND;
    if (path)
        *path = c->ix[i].text;
    return HXQ_OK;
}

/* The collection's i-th index, for hxq_index_state and hxq_index_check. */
static hxq_status index_get(hxq_docs *docs, const char *coll, uint32_t i, collection **out)
{
    uint32_t nlen;
    hxq_status s;
    if (!docs)
        return HXQ_E_INVALID;
    s = name_ok(coll, &nlen);
    if (s == HXQ_OK)
        s = fresh(docs);
    *out = NULL;
    if (s != HXQ_OK)
        return s;
    *out = coll_get(docs, coll, nlen);
    return *out && i < (*out)->nix ? HXQ_OK : HXQ_NOT_FOUND;
}

hxq_status hxq_index_state(hxq_docs *docs, const char *coll, uint32_t i, uint32_t *flags,
                           uint64_t *entries)
{
    collection *c;
    const hxq__cindex *x;
    hxq_status s = index_get(docs, coll, i, &c);
    if (s != HXQ_OK)
        return s;
    x = &c->ix[i];
    if (flags)
        *flags = (x->ix ? HXQ_INDEX_BUILT | (x->loaded ? HXQ_INDEX_LOADED : 0u) : 0u) |
                 (x->unique ? HXQ_INDEX_UNIQUE : 0u);
    if (entries)
        *entries = x->ix ? (uint64_t)hxq__dix_count(x->ix) : 0;
    return HXQ_OK;
}

hxq_status hxq_index_build(hxq_docs *docs, const char *coll)
{
    collection *c;
    hxq_status s = index_get(docs, coll, 0, &c);
    if (s == HXQ_NOT_FOUND && c)
        return HXQ_OK; /* no index declared */
    return s == HXQ_OK ? hxq__docs_ix_build(docs, c) : s;
}

hxq_status hxq_index_check(hxq_docs *docs, const char *coll, uint32_t i)
{
    collection *c;
    hxq_status s = index_get(docs, coll, i, &c);
    if (s != HXQ_OK)
        return s;
    return c->ix[i].ix ? hxq__docs_ix_check(docs, c, i) : HXQ_OK;
}

/* ---- documents ------------------------------------------------------------------------ */

/* d->buf holds a canonical document: is it a map? */
static hxq_status check_map(hxq_docs *d)
{
    if (d->buf.n == 0 || (d->buf.p[0] >> 5) != 5)
        return HXQ_E_INVALID;
    if (d->buf.n > d->max_value)
        return HXQ_E_TOO_LARGE;
    return HXQ_OK;
}

/* Store d->buf as id in the collection. *id_out (number ids): if not NULL,
 * the next number id is used, and returned. */
static hxq_status store(hxq_docs *d, const char *name, uint32_t nlen,
                        const void *id, uint32_t idlen, uint64_t expires, uint64_t *id_out)
{
    uint32_t idx, klen;
    int made;
    uint8_t num[8];
    hxq_status s, had;
    collection *c;
    hxq__ixchange ch;

    if (d->cursors)
        return HXQ_E_BUSY;
    s = fresh(d);
    if (s == HXQ_OK)
        s = coll_make(d, name, nlen, &idx, &made);
    if (s != HXQ_OK)
        return s;
    c = &d->c[idx];
    c->touched = 1;
    if (id_out) {
        if (c->next_id == 0) {
            s = HXQ_E_TOO_LARGE; /* every number id is taken */
            goto undo;
        }
        hxq_doc_id(c->next_id, num);
        id = num;
        idlen = 8;
    }
    s = doc_key(d, name, nlen, id, idlen, &klen);
    if (s != HXQ_OK)
        goto undo;
    had = hxq__db_offset(d->db, d->key, klen, NULL); /* expired or not */
    if (had != HXQ_OK && had != HXQ_NOT_FOUND) {
        s = had;
        goto undo;
    }
    s = hxq__docs_ix_prepare(d, c, d->key, klen, d->buf.p, d->buf.n, &ch);
    if (s == HXQ_OK)
        s = hxq__put_raw_keep(d->db, d->key, klen, d->buf.p, (uint32_t)d->buf.n, expires);
    if (s != HXQ_OK)
        goto undo;
    hxq__docs_ix_apply(d, c, d->key, klen, 1, &ch);
    if (had == HXQ_NOT_FOUND)
        c->count++;
    if (id_out)
        *id_out = c->next_id;
    saw_id(c, (const uint8_t *)id, idlen);
    hxq__db_auto_purge(d->db);
    return HXQ_OK;

undo:
    if (made)
        coll_remove(d, idx);
    return s;
}

hxq_status hxq__docs_store(hxq_docs *d, const char *name, uint32_t nlen, const void *id,
                           uint32_t idlen, uint64_t expires)
{
    return store(d, name, nlen, id, idlen, expires, NULL);
}

hxq_status hxq__docs_key(hxq_docs *d, const char *name, uint32_t nlen, const void *id,
                         uint32_t idlen, uint32_t *klen)
{
    return doc_key(d, name, nlen, id, idlen, klen);
}

hxq_status hxq__docs_name(hxq_docs *d, const char *name, uint32_t *nlen)
{
    hxq_status s = name_ok(name, nlen);
    return s == HXQ_OK ? fresh(d) : s;
}

/* May a document be written with this expiry (0: none)? A clock, and 8.0. */
static hxq_status expiry_ok(hxq_docs *d, uint64_t expires)
{
    if (!expires)
        return HXQ_OK;
    if (!hxq__db_has_clock(d->db))
        return HXQ_E_INVALID; /* nothing would ever expire */
    if (hxq__db_major(d->db) < HXQ_FORMAT_DOC_EXPIRY)
        return HXQ_E_FORMAT; /* until a compaction with a clock */
    return HXQ_OK;
}

static hxq_status put_cbor(hxq_docs *d, const char *name, const void *id,
                           uint32_t idlen, const void *doc, size_t len,
                           uint64_t expires, uint64_t *id_out)
{
    uint32_t nlen;
    hxq_status s;
    if (!d)
        return HXQ_E_INVALID;
    s = name_ok(name, &nlen);
    if (s == HXQ_OK)
        s = expiry_ok(d, expires);
    if (s != HXQ_OK)
        return s;
    if (!doc && len)
        return HXQ_E_INVALID;
    d->buf.n = 0;
    s = hxq__cbor_canon(d->mem, (const uint8_t *)doc, len, HXQ_DOC_MAX_DEPTH,
                        &d->buf, NULL);
    if (s == HXQ_OK)
        s = check_map(d);
    if (s == HXQ_OK)
        s = store(d, name, nlen, id, idlen, expires, id_out);
    return s;
}

static hxq_status put_json(hxq_docs *d, const char *name, const void *id,
                           uint32_t idlen, const char *json, size_t len,
                           uint64_t expires, uint64_t *id_out, size_t *err_at)
{
    uint32_t nlen;
    hxq_status s;
    if (!d)
        return HXQ_E_INVALID;
    s = name_ok(name, &nlen);
    if (s == HXQ_OK)
        s = expiry_ok(d, expires);
    if (s != HXQ_OK)
        return s;
    d->buf.n = 0;
    s = hxq__json_to_cbor(d->mem, json, len, HXQ_DOC_MAX_DEPTH, &d->buf, err_at);
    if (s == HXQ_OK)
        s = check_map(d);
    if (s == HXQ_OK)
        s = store(d, name, nlen, id, idlen, expires, id_out);
    return s;
}

hxq_status hxq_doc_put(hxq_docs *docs, const char *coll, const void *id,
                       uint32_t idlen, const void *doc, size_t len)
{
    return put_cbor(docs, coll, id, idlen, doc, len, 0, NULL);
}

hxq_status hxq_doc_put_expiring(hxq_docs *docs, const char *coll, const void *id,
                                uint32_t idlen, const void *doc, size_t len, uint64_t expires)
{
    return put_cbor(docs, coll, id, idlen, doc, len, expires, NULL);
}

hxq_status hxq_doc_put_json_expiring(hxq_docs *docs, const char *coll, const void *id,
                                     uint32_t idlen, const char *json, size_t len,
                                     uint64_t expires, size_t *err_at)
{
    return put_json(docs, coll, id, idlen, json, len, expires, NULL, err_at);
}

hxq_status hxq_doc_put_json(hxq_docs *docs, const char *coll, const void *id,
                            uint32_t idlen, const char *json, size_t len,
                            size_t *err_at)
{
    return put_json(docs, coll, id, idlen, json, len, 0, NULL, err_at);
}

hxq_status hxq_doc_insert(hxq_docs *docs, const char *coll, const void *doc,
                          size_t len, uint64_t *id)
{
    uint64_t got;
    hxq_status s = put_cbor(docs, coll, NULL, 0, doc, len, 0, &got);
    if (s == HXQ_OK && id)
        *id = got;
    return s;
}

hxq_status hxq_doc_insert_expiring(hxq_docs *docs, const char *coll, const void *doc,
                                   size_t len, uint64_t expires, uint64_t *id)
{
    uint64_t got;
    hxq_status s = put_cbor(docs, coll, NULL, 0, doc, len, expires, &got);
    if (s == HXQ_OK && id)
        *id = got;
    return s;
}

hxq_status hxq_doc_insert_json(hxq_docs *docs, const char *coll,
                               const char *json, size_t len, uint64_t *id,
                               size_t *err_at)
{
    uint64_t got;
    hxq_status s = put_json(docs, coll, NULL, 0, json, len, 0, &got, err_at);
    if (s == HXQ_OK && id)
        *id = got;
    return s;
}

hxq_status hxq_doc_insert_json_expiring(hxq_docs *docs, const char *coll, const char *json,
                                        size_t len, uint64_t expires, uint64_t *id,
                                        size_t *err_at)
{
    uint64_t got;
    hxq_status s = put_json(docs, coll, NULL, 0, json, len, expires, &got, err_at);
    if (s == HXQ_OK && id)
        *id = got;
    return s;
}

hxq_status hxq_doc_expires(hxq_docs *docs, const char *coll, const void *id, uint32_t idlen,
                           uint64_t *at)
{
    uint32_t nlen, klen;
    hxq_status s;
    if (!docs || !at)
        return HXQ_E_INVALID;
    *at = 0;
    s = name_ok(coll, &nlen);
    if (s == HXQ_OK)
        s = fresh(docs);
    if (s == HXQ_OK)
        s = doc_key(docs, coll, nlen, id, idlen, &klen);
    if (s == HXQ_OK && !coll_get(docs, coll, nlen))
        s = HXQ_NOT_FOUND;
    if (s == HXQ_OK)
        s = hxq_expires(docs->db, docs->key, klen, at);
    return s;
}

/* The document into d->buf. */
static hxq_status fetch(hxq_docs *d, const char *name, const void *id,
                        uint32_t idlen)
{
    uint32_t nlen, klen, vlen = 0;
    hxq_status s = name_ok(name, &nlen);
    if (s == HXQ_OK)
        s = fresh(d);
    if (s == HXQ_OK)
        s = doc_key(d, name, nlen, id, idlen, &klen);
    if (s == HXQ_OK && !coll_get(d, name, nlen))
        s = HXQ_NOT_FOUND;
    if (s == HXQ_OK)
        s = hxq_get(d->db, d->key, klen, NULL, 0, &vlen);
    if (s == HXQ_E_TOO_LARGE) { /* it has a value: now read it */
        d->buf.n = 0;
        if (hxq__buf_reserve(&d->buf, vlen) != 0) {
            d->buf.nomem = 0;
            return HXQ_E_NOMEM;
        }
        s = hxq_get(d->db, d->key, klen, d->buf.p, vlen, &vlen);
        d->buf.n = vlen;
    } else if (s == HXQ_OK) {
        s = HXQ_E_CORRUPT; /* an empty value is no document */
    }
    return s;
}

hxq_status hxq_doc_get(hxq_docs *docs, const char *coll, const void *id,
                       uint32_t idlen, void **doc, size_t *len)
{
    uint8_t *b;
    hxq_status s;
    if (!docs || !doc)
        return HXQ_E_INVALID;
    *doc = NULL;
    s = fetch(docs, coll, id, idlen);
    if (s != HXQ_OK)
        return s;
    b = hxq__doc_block(docs, docs->buf.n);
    if (!b)
        return HXQ_E_NOMEM;
    memcpy(b, docs->buf.p, docs->buf.n);
    *doc = b;
    if (len)
        *len = docs->buf.n;
    return HXQ_OK;
}

hxq_status hxq_doc_get_json(hxq_docs *docs, const char *coll, const void *id,
                            uint32_t idlen, char **json, size_t *len)
{
    uint8_t *b;
    hxq_status s;
    if (!docs || !json)
        return HXQ_E_INVALID;
    *json = NULL;
    s = fetch(docs, coll, id, idlen);
    if (s != HXQ_OK)
        return s;
    docs->json.n = 0;
    s = hxq__cbor_to_json(docs->mem, docs->buf.p, docs->buf.n, HXQ_DOC_MAX_DEPTH,
                          &docs->json);
    if (s != HXQ_OK)
        return s == HXQ_E_INVALID ? HXQ_E_CORRUPT : s;
    b = hxq__doc_block(docs, docs->json.n + 1);
    if (!b)
        return HXQ_E_NOMEM;
    memcpy(b, docs->json.p, docs->json.n);
    b[docs->json.n] = 0;
    *json = (char *)b;
    if (len)
        *len = docs->json.n;
    return HXQ_OK;
}

/* The document at d->key[0..klen) in collection idx: out of its indexes
 * and its count, and deleted. */
static hxq_status remove_doc(hxq_docs *d, uint32_t idx, uint32_t klen)
{
    hxq__ixchange ch;
    hxq_status s;
    d->c[idx].touched = 1;
    s = hxq__docs_ix_prepare(d, &d->c[idx], d->key, klen, NULL, 0, &ch);
    if (s == HXQ_OK)
        s = hxq__delete_raw(d->db, d->key, klen);
    if (s != HXQ_OK)
        return s;
    hxq__docs_ix_apply(d, &d->c[idx], d->key, klen, 0, &ch);
    d->c[idx].count--;
    coll_tidy(d, idx);
    return HXQ_OK;
}

hxq_status hxq_doc_json(hxq_docs *docs, const void *doc, size_t n, char **json, size_t *len)
{
    hxq_buf c, j;
    uint8_t *b = NULL;
    hxq_status s;
    if (!docs || !json || (!doc && n))
        return HXQ_E_INVALID;
    *json = NULL;
    hxq__buf_init(&c, docs->mem);
    hxq__buf_init(&j, docs->mem);
    s = hxq__cbor_canon(docs->mem, (const uint8_t *)doc, n, 2 * HXQ_DOC_MAX_DEPTH + 1, &c, NULL);
    if (s == HXQ_OK && (c.n == 0 || (c.p[0] >> 5) != 5))
        s = HXQ_E_INVALID; /* not a map */
    if (s == HXQ_OK)
        s = hxq__cbor_to_json(docs->mem, c.p, c.n, 2 * HXQ_DOC_MAX_DEPTH + 1, &j);
    if (s == HXQ_OK) {
        b = hxq__doc_block(docs, j.n + 1);
        if (!b)
            s = HXQ_E_NOMEM;
    }
    if (s == HXQ_OK) {
        memcpy(b, j.p, j.n);
        b[j.n] = 0;
        *json = (char *)b;
        if (len)
            *len = j.n;
    }
    hxq__buf_free(&c);
    hxq__buf_free(&j);
    return s;
}

hxq_status hxq_doc_delete(hxq_docs *docs, const char *coll, const void *id,
                          uint32_t idlen)
{
    uint32_t nlen, klen, idx;
    int found;
    hxq_status s;
    if (!docs)
        return HXQ_E_INVALID;
    s = name_ok(coll, &nlen);
    if (s == HXQ_OK)
        s = doc_key(docs, coll, nlen, id, idlen, &klen);
    if (s == HXQ_OK)
        s = fresh(docs);
    if (s != HXQ_OK)
        return s;
    if (docs->cursors)
        return HXQ_E_BUSY;
    idx = coll_find(docs, coll, nlen, &found);
    if (!found)
        return HXQ_NOT_FOUND;
    s = remove_doc(docs, idx, klen);
    if (s == HXQ_OK)
        hxq__db_auto_purge(docs->db);
    return s;
}

/* hxq__purge_walk's: an expired document, deleted as hxq_doc_delete would. */
static hxq_status purge_doc(void *ctx, const uint8_t *key, uint32_t klen)
{
    hxq_docs *d = (hxq_docs *)ctx;
    const uint8_t *z = klen > 2 ? (const uint8_t *)memchr(key + 2, 0, klen - 2) : NULL;
    uint32_t nlen, idx;
    int found;
    if (!z || klen > d->max_key)
        return HXQ_NOT_FOUND; /* not a document's key: left alone */
    nlen = (uint32_t)(z - (key + 2));
    idx = coll_find(d, (const char *)key + 2, nlen, &found);
    if (!found)
        return HXQ_NOT_FOUND;
    memcpy(d->key, key, klen);
    return remove_doc(d, idx, klen);
}

hxq_status hxq_docs_purge_step(hxq_docs *docs, uint64_t budget, uint64_t *purged, int *done)
{
    hxq_status s;
    if (purged)
        *purged = 0;
    if (done)
        *done = 0;
    if (!docs || budget == 0)
        return HXQ_E_INVALID;
    if (docs->cursors || hxq__db_attached(docs->db) > 1)
        return HXQ_E_BUSY; /* (in a transaction: the walk says so) */
    s = fresh(docs);
    if (s != HXQ_OK)
        return s;
    return hxq__purge_walk(docs->db, budget, purged, done, purge_doc, docs);
}

/* hxq_options.purge_step_bytes, after a write (hxq__db_auto_purge). */
static void purge_hook(void *ctx, uint32_t budget)
{
    hxq_docs_purge_step((hxq_docs *)ctx, budget, NULL, NULL); /* (failures: hxql.h) */
}

hxq_status hxq__docs_coll(hxq_docs *d, const char *name,
                          const hxq__collection **c)
{
    uint32_t nlen;
    hxq_status s = name_ok(name, &nlen);
    if (s == HXQ_OK)
        s = fresh(d);
    if (s != HXQ_OK)
        return s;
    *c = coll_get(d, name, nlen);
    return *c ? HXQ_OK : HXQ_NOT_FOUND;
}

/* ---- document snapshots ------------------------------------------------------------- */

hxq_status hxq_docs_snapshot(hxq_docs *docs, hxq_dsnap **out)
{
    hxq_dsnap *ds;
    hxq_status s;
    if (!out)
        return HXQ_E_INVALID;
    *out = NULL;
    if (!docs)
        return HXQ_E_INVALID;
    if (docs->txn)
        return HXQ_E_BUSY; /* committed state only */
    s = fresh(docs);
    if (s != HXQ_OK)
        return s;
    ds = (hxq_dsnap *)hxq__alloc(docs->mem, sizeof *ds);
    if (!ds)
        return HXQ_E_NOMEM;
    memset(ds, 0, sizeof *ds);
    ds->d = docs;
    s = colls_take(docs, &ds->c, &ds->n);
    if (s == HXQ_OK)
        s = hxq_snapshot(docs->db, &ds->kv);
    if (s != HXQ_OK) {
        colls_free(docs, ds->c, ds->n, ds->n);
        hxq__free(docs->mem, ds, sizeof *ds);
        return s;
    }
    docs->dsnaps++;
    *out = ds;
    return HXQ_OK;
}

hxq_status hxq_dsnap_close(hxq_dsnap *ds)
{
    hxq_docs *d;
    hxq_status s;
    if (!ds)
        return HXQ_OK;
    if (ds->cursors)
        return HXQ_E_BUSY;
    s = hxq_snap_close(ds->kv); /* (busy while its own iterators are open) */
    if (s != HXQ_OK)
        return s;
    d = ds->d;
    colls_free(d, ds->c, ds->n, ds->n);
    hxq__free(d->mem, ds, sizeof *ds);
    d->dsnaps--;
    return HXQ_OK;
}

hxq_snap *hxq_dsnap_kv(hxq_dsnap *ds)
{
    return ds ? ds->kv : NULL;
}

static collection *dsnap_get(hxq_dsnap *ds, const char *name, uint32_t len)
{
    int found;
    uint32_t i = find_in(ds->c, ds->n, name, len, &found);
    return found ? &ds->c[i] : NULL;
}

hxq_status hxq__dsnap_coll(hxq_dsnap *ds, const char *name, const hxq__collection **c)
{
    uint32_t nlen;
    hxq_status s = name_ok(name, &nlen);
    if (s != HXQ_OK)
        return s;
    *c = dsnap_get(ds, name, nlen);
    return *c ? HXQ_OK : HXQ_NOT_FOUND;
}

hxq_status hxq__dsnap_iter(hxq_dsnap *ds, const char *name, uint32_t nlen, hxq_iter **it)
{
    uint8_t p[3 + NAME_MAX_BYTES];
    p[0] = 0; /* 00 'd' name 00: the collection's document keys */
    p[1] = 'd';
    memcpy(p + 2, name, nlen);
    p[2 + nlen] = 0;
    return hxq_snap_iter_open_prefix(ds->kv, p, 3 + nlen, 0, it);
}

hxq_status hxq__dsnap_changed_iter(hxq_dsnap *ds, const char *name, uint32_t nlen,
                                   hxq_iter **it)
{
    uint8_t p[3 + NAME_MAX_BYTES];
    p[0] = 0;
    p[1] = 'd';
    memcpy(p + 2, name, nlen);
    p[2 + nlen] = 0;
    return hxq__snap_iter_changed(ds->kv, p, 3 + nlen, it);
}

hxq_status hxq_dsnap_coll_info(hxq_dsnap *ds, const char *name, uint64_t *count)
{
    const collection *c;
    hxq_status s;
    if (!ds)
        return HXQ_E_INVALID;
    s = hxq__dsnap_coll(ds, name, &c);
    if (s == HXQ_OK && count)
        *count = c->count;
    return s;
}

hxq_status hxq_dsnap_coll_at(hxq_dsnap *ds, uint32_t i, const char **name, uint64_t *count)
{
    if (!ds)
        return HXQ_E_INVALID;
    if (i >= ds->n)
        return HXQ_NOT_FOUND;
    if (name)
        *name = ds->c[i].name;
    if (count)
        *count = ds->c[i].count;
    return HXQ_OK;
}

hxq_status hxq_dsnap_index_at(hxq_dsnap *ds, const char *coll, uint32_t i, const char **path)
{
    const collection *c;
    hxq_status s;
    if (!ds)
        return HXQ_E_INVALID;
    s = hxq__dsnap_coll(ds, coll, &c);
    if (s != HXQ_OK)
        return s;
    if (i >= c->nix)
        return HXQ_NOT_FOUND;
    if (path)
        *path = c->ix[i].text;
    return HXQ_OK;
}

/* The snapshot's document into d->buf. */
static hxq_status dsnap_fetch(hxq_dsnap *ds, const char *name, const void *id, uint32_t idlen)
{
    hxq_docs *d = ds->d;
    uint32_t nlen, klen, vlen = 0;
    hxq_status s = name_ok(name, &nlen);
    if (s == HXQ_OK)
        s = doc_key(d, name, nlen, id, idlen, &klen);
    if (s == HXQ_OK && !dsnap_get(ds, name, nlen))
        s = HXQ_NOT_FOUND;
    if (s == HXQ_OK)
        s = hxq_snap_get(ds->kv, d->key, klen, NULL, 0, &vlen);
    if (s == HXQ_E_TOO_LARGE) { /* it has a value: now read it */
        d->buf.n = 0;
        if (hxq__buf_reserve(&d->buf, vlen) != 0) {
            d->buf.nomem = 0;
            return HXQ_E_NOMEM;
        }
        s = hxq_snap_get(ds->kv, d->key, klen, d->buf.p, vlen, &vlen);
        d->buf.n = vlen;
    } else if (s == HXQ_OK) {
        s = HXQ_E_CORRUPT; /* an empty value is no document */
    }
    return s;
}

hxq_status hxq_dsnap_doc_get(hxq_dsnap *ds, const char *coll, const void *id, uint32_t idlen,
                             void **doc, size_t *len)
{
    uint8_t *b;
    hxq_status s;
    if (!ds || !doc)
        return HXQ_E_INVALID;
    *doc = NULL;
    s = dsnap_fetch(ds, coll, id, idlen);
    if (s != HXQ_OK)
        return s;
    b = hxq__doc_block(ds->d, ds->d->buf.n);
    if (!b)
        return HXQ_E_NOMEM;
    memcpy(b, ds->d->buf.p, ds->d->buf.n);
    *doc = b;
    if (len)
        *len = ds->d->buf.n;
    return HXQ_OK;
}

hxq_status hxq_dsnap_doc_get_json(hxq_dsnap *ds, const char *coll, const void *id,
                                  uint32_t idlen, char **json, size_t *len)
{
    hxq_docs *d;
    uint8_t *b;
    hxq_status s;
    if (!ds || !json)
        return HXQ_E_INVALID;
    *json = NULL;
    d = ds->d;
    s = dsnap_fetch(ds, coll, id, idlen);
    if (s != HXQ_OK)
        return s;
    d->json.n = 0;
    s = hxq__cbor_to_json(d->mem, d->buf.p, d->buf.n, HXQ_DOC_MAX_DEPTH, &d->json);
    if (s != HXQ_OK)
        return s == HXQ_E_INVALID ? HXQ_E_CORRUPT : s;
    b = hxq__doc_block(d, d->json.n + 1);
    if (!b)
        return HXQ_E_NOMEM;
    memcpy(b, d->json.p, d->json.n);
    b[d->json.n] = 0;
    *json = (char *)b;
    if (len)
        *len = d->json.n;
    return HXQ_OK;
}

hxq_status hxq_dsnap_copy_begin(hxq_dsnap *ds, const hxq_storage *dst)
{
    if (!ds)
        return HXQ_E_INVALID;
    return hxq__snap_copy_begin_sec(ds->kv, dst, dsnap_section, ds);
}

hxq_status hxq_dsnap_copy_step(hxq_dsnap *ds, uint64_t budget, int *done)
{
    if (done)
        *done = 0;
    return ds ? hxq_snap_copy_step(ds->kv, budget, done) : HXQ_E_INVALID;
}

hxq_status hxq_dsnap_copy_abort(hxq_dsnap *ds)
{
    return ds ? hxq_snap_copy_abort(ds->kv) : HXQ_E_INVALID;
}

hxq_status hxq_dsnap_copy_to(hxq_dsnap *ds, const hxq_storage *dst)
{
    int done = 0;
    hxq_status s = hxq_dsnap_copy_begin(ds, dst);
    if (s != HXQ_OK)
        return s;
    s = hxq_snap_copy_step(ds->kv, UINT64_MAX, &done);
    if (!done && s == HXQ_E_NOMEM) /* (still in progress: dropped, dst emptied) */
        hxq_snap_copy_abort(ds->kv);
    return s;
}

#else
typedef int hxq__doc_not_built; /* ISO C wants something in a file */
#endif /* HXQ_ENABLE_DOCS */
