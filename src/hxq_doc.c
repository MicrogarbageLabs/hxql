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

typedef struct collection
{
    char *name;       /* a NUL-terminated copy */
    uint32_t len;
    uint64_t count;   /* documents */
    uint64_t next_id; /* for hxq_doc_insert; 0: none left */
    int has_meta;     /* hxq_coll_create wrote its 00 'm' key */
} collection;

struct hxq_docs
{
    hxq_db *db;
    hxq_mem *mem;
    collection *c;
    uint32_t n, cap;
    uint8_t *key;     /* max_key bytes: keys are built here */
    uint32_t max_key, max_value;
    hxq_buf buf;      /* the document being written or read */
    hxq_buf json;
    uint32_t cursors;
};

struct hxq_cursor
{
    hxq_docs *d;
    hxq_iter *it;
    const char *name;
    uint32_t nlen;
    hxq_buf val;
};

/* ---- blocks for hxq_doc_free ---------------------------------------------------- */

static uint8_t *block_alloc(hxq_docs *d, size_t n)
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

/* Where name is, or would go: *found says which. */
static uint32_t coll_find(const hxq_docs *d, const char *name, uint32_t len,
                          int *found)
{
    uint32_t lo = 0, hi = d->n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        int r = name_cmp(d->c[mid].name, d->c[mid].len, name, len);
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

/* ---- the handle ---------------------------------------------------------------- */

static void docs_free(hxq_docs *d)
{
    uint32_t i;
    for (i = 0; i < d->n; i++)
        hxq__free(d->mem, d->c[i].name, (size_t)d->c[i].len + 1);
    hxq__free(d->mem, d->c, (size_t)d->cap * sizeof *d->c);
    hxq__free(d->mem, d->key, d->max_key);
    hxq__buf_free(&d->buf);
    hxq__buf_free(&d->json);
    hxq__free(d->mem, d, sizeof *d);
}

/* Learn the collections: one pass over the store. */
static hxq_status docs_scan(hxq_docs *d)
{
    hxq_iter *it;
    const void *kp;
    uint32_t kl;
    hxq_status s = hxq_iter_open(d->db, &it);
    if (s != HXQ_OK)
        return s;
    while ((s = hxq_iter_next(it, &kp, &kl, NULL)) == HXQ_OK) {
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
    d->key = (uint8_t *)hxq__alloc(mem, d->max_key);
    s = d->key ? docs_scan(d) : HXQ_E_NOMEM;
    if (s == HXQ_OK)
        s = hxq__db_attach(db, +1);
    if (s != HXQ_OK) {
        docs_free(d);
        return s;
    }
    *out = d;
    return HXQ_OK;
}

hxq_status hxq_docs_close(hxq_docs *docs)
{
    if (!docs)
        return HXQ_OK;
    if (docs->cursors)
        return HXQ_E_BUSY;
    hxq__db_attach(docs->db, -1);
    docs_free(docs);
    return HXQ_OK;
}

hxq_status hxq_docs_compact(hxq_docs *docs)
{
    if (!docs)
        return HXQ_E_INVALID;
    if (docs->cursors)
        return HXQ_E_BUSY;
    return hxq__compact_raw(docs->db); /* no state of ours names an offset */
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
    if (!docs)
        return HXQ_E_INVALID;
    if (i >= docs->n)
        return HXQ_NOT_FOUND;
    if (name)
        *name = docs->c[i].name;
    if (count)
        *count = docs->c[i].count;
    return HXQ_OK;
}

/* Is key k[0..kl) a document of the collection name[0..nlen)? */
static int in_coll(const uint8_t *k, uint32_t kl, const char *name, uint32_t nlen)
{
    return kl > 3 + nlen && k[0] == 0 && k[1] == 'd' &&
           memcmp(k + 2, name, nlen) == 0 && k[2 + nlen] == 0;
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
    if (s != HXQ_OK)
        return s;
    if (docs->cursors)
        return HXQ_E_BUSY;
    idx = coll_find(docs, name, nlen, &found);
    if (!found)
        return HXQ_NOT_FOUND;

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
        s = hxq_iter_open(docs->db, &it);
        if (s != HXQ_OK)
            break;
        while ((s = hxq_iter_next(it, &kp, &kl, NULL)) == HXQ_OK) {
            if (!in_coll((const uint8_t *)kp, kl, name, nlen))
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
                        const void *id, uint32_t idlen, uint64_t *id_out)
{
    uint32_t idx, klen;
    int made;
    uint8_t num[8];
    hxq_status s, had;
    collection *c;

    if (d->cursors)
        return HXQ_E_BUSY;
    s = coll_make(d, name, nlen, &idx, &made);
    if (s != HXQ_OK)
        return s;
    c = &d->c[idx];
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
    had = hxq_exists(d->db, d->key, klen);
    if (had != HXQ_OK && had != HXQ_NOT_FOUND) {
        s = had;
        goto undo;
    }
    s = hxq__put_raw(d->db, d->key, klen, d->buf.p, (uint32_t)d->buf.n);
    if (s != HXQ_OK)
        goto undo;
    if (had == HXQ_NOT_FOUND)
        c->count++;
    if (id_out)
        *id_out = c->next_id;
    saw_id(c, (const uint8_t *)id, idlen);
    return HXQ_OK;

undo:
    if (made)
        coll_remove(d, idx);
    return s;
}

static hxq_status put_cbor(hxq_docs *d, const char *name, const void *id,
                           uint32_t idlen, const void *doc, size_t len,
                           uint64_t *id_out)
{
    uint32_t nlen;
    hxq_status s;
    if (!d)
        return HXQ_E_INVALID;
    s = name_ok(name, &nlen);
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
        s = store(d, name, nlen, id, idlen, id_out);
    return s;
}

static hxq_status put_json(hxq_docs *d, const char *name, const void *id,
                           uint32_t idlen, const char *json, size_t len,
                           uint64_t *id_out, size_t *err_at)
{
    uint32_t nlen;
    hxq_status s;
    if (!d)
        return HXQ_E_INVALID;
    s = name_ok(name, &nlen);
    if (s != HXQ_OK)
        return s;
    d->buf.n = 0;
    s = hxq__json_to_cbor(d->mem, json, len, HXQ_DOC_MAX_DEPTH, &d->buf, err_at);
    if (s == HXQ_OK)
        s = check_map(d);
    if (s == HXQ_OK)
        s = store(d, name, nlen, id, idlen, id_out);
    return s;
}

hxq_status hxq_doc_put(hxq_docs *docs, const char *coll, const void *id,
                       uint32_t idlen, const void *doc, size_t len)
{
    return put_cbor(docs, coll, id, idlen, doc, len, NULL);
}

hxq_status hxq_doc_put_json(hxq_docs *docs, const char *coll, const void *id,
                            uint32_t idlen, const char *json, size_t len,
                            size_t *err_at)
{
    return put_json(docs, coll, id, idlen, json, len, NULL, err_at);
}

hxq_status hxq_doc_insert(hxq_docs *docs, const char *coll, const void *doc,
                          size_t len, uint64_t *id)
{
    uint64_t got;
    hxq_status s = put_cbor(docs, coll, NULL, 0, doc, len, &got);
    if (s == HXQ_OK && id)
        *id = got;
    return s;
}

hxq_status hxq_doc_insert_json(hxq_docs *docs, const char *coll,
                               const char *json, size_t len, uint64_t *id,
                               size_t *err_at)
{
    uint64_t got;
    hxq_status s = put_json(docs, coll, NULL, 0, json, len, &got, err_at);
    if (s == HXQ_OK && id)
        *id = got;
    return s;
}

/* The document into d->buf. */
static hxq_status fetch(hxq_docs *d, const char *name, const void *id,
                        uint32_t idlen)
{
    uint32_t nlen, klen, vlen = 0;
    hxq_status s = name_ok(name, &nlen);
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
    b = block_alloc(docs, docs->buf.n);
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
    b = block_alloc(docs, docs->json.n + 1);
    if (!b)
        return HXQ_E_NOMEM;
    memcpy(b, docs->json.p, docs->json.n);
    b[docs->json.n] = 0;
    *json = (char *)b;
    if (len)
        *len = docs->json.n;
    return HXQ_OK;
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
    if (s != HXQ_OK)
        return s;
    if (docs->cursors)
        return HXQ_E_BUSY;
    idx = coll_find(docs, coll, nlen, &found);
    if (!found)
        return HXQ_NOT_FOUND;
    s = hxq__delete_raw(docs->db, docs->key, klen);
    if (s != HXQ_OK)
        return s;
    docs->c[idx].count--;
    coll_tidy(docs, idx);
    return HXQ_OK;
}

/* ---- cursors ---------------------------------------------------------------------------- */

hxq_status hxq_doc_scan(hxq_docs *docs, const char *coll, hxq_cursor **out)
{
    uint32_t nlen;
    collection *c;
    hxq_cursor *cur;
    hxq_status s;
    if (!out)
        return HXQ_E_INVALID;
    *out = NULL;
    if (!docs)
        return HXQ_E_INVALID;
    s = name_ok(coll, &nlen);
    if (s != HXQ_OK)
        return s;
    c = coll_get(docs, coll, nlen);
    if (!c)
        return HXQ_NOT_FOUND;
    cur = (hxq_cursor *)hxq__alloc(docs->mem, sizeof *cur);
    if (!cur)
        return HXQ_E_NOMEM;
    memset(cur, 0, sizeof *cur);
    cur->d = docs;
    cur->name = c->name; /* the list cannot change while a cursor is open */
    cur->nlen = nlen;
    hxq__buf_init(&cur->val, docs->mem);
    s = hxq_iter_open(docs->db, &cur->it);
    if (s != HXQ_OK) {
        hxq__free(docs->mem, cur, sizeof *cur);
        return s;
    }
    docs->cursors++;
    *out = cur;
    return HXQ_OK;
}

hxq_status hxq_cursor_next(hxq_cursor *cur, const void **id, uint32_t *idlen,
                           const void **doc, size_t *len)
{
    const void *kp;
    uint32_t kl, vl;
    hxq_status s;
    if (!cur)
        return HXQ_E_INVALID;
    while ((s = hxq_iter_next(cur->it, &kp, &kl, &vl)) == HXQ_OK) {
        const uint8_t *k = (const uint8_t *)kp;
        if (!in_coll(k, kl, cur->name, cur->nlen))
            continue;
        cur->val.n = 0;
        if (hxq__buf_reserve(&cur->val, vl ? vl : 1) != 0) {
            cur->val.nomem = 0;
            return HXQ_E_NOMEM;
        }
        s = hxq_iter_value(cur->it, cur->val.p, vl, &vl);
        if (s != HXQ_OK)
            return s;
        cur->val.n = vl;
        if (id)
            *id = k + 3 + cur->nlen;
        if (idlen)
            *idlen = kl - 3 - cur->nlen;
        if (doc)
            *doc = cur->val.p;
        if (len)
            *len = vl;
        return HXQ_OK;
    }
    return s;
}

void hxq_cursor_close(hxq_cursor *cur)
{
    hxq_docs *d;
    if (!cur)
        return;
    d = cur->d;
    hxq_iter_close(cur->it);
    hxq__buf_free(&cur->val);
    hxq__free(d->mem, cur, sizeof *cur);
    d->cursors--;
}

#else
typedef int hxq__doc_not_built; /* ISO C wants something in a file */
#endif /* HXQ_ENABLE_DOCS */
