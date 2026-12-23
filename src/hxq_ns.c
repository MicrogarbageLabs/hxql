/*
 * hxq_ns.c - namespaces (docs/PLAN.md section 22): independent keyspaces
 * in one database, as a convention over keys (docs/FORMAT.md). A
 * namespace's key k is stored as 00 'n' name 00 k, which the key-value
 * API refuses to write, so only namespaces write there; everything below
 * the key (transactions, syncs, the feed, snapshots, compaction, expiry)
 * works on them as it is.
 *
 * A handle keeps the namespace's prefix with room for a key after it, and
 * its count, good while the log holds what it did when counted.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_internal.h"

#include <string.h>

#define NAME_MAX_BYTES 255
#define DROP_CHUNK 16384 /* keys a drop collects per pass */

struct hxq_ns
{
    hxq_db *db;
    hxq_mem *mem;
    uint32_t plen;    /* the prefix: 00 'n' name 00 */
    uint32_t max_key;
    uint8_t *buf;     /* max_key bytes: the prefix, then a key */
    uint8_t end[3 + NAME_MAX_BYTES]; /* the prefix's successor: 00 'n' name 01 */
    int counted;      /* count is good while the log is as at gen, end, epoch */
    uint64_t count, gen, at_end, epoch;
};

/* The key in ns->buf after the prefix; its whole length. */
static hxq_status full_key(hxq_ns *ns, const void *key, uint32_t klen, uint32_t *flen)
{
    if (!key || klen == 0)
        return HXQ_E_INVALID;
    if ((uint64_t)ns->plen + klen > ns->max_key)
        return HXQ_E_TOO_LARGE;
    memcpy(ns->buf + ns->plen, key, klen);
    *flen = ns->plen + klen;
    return HXQ_OK;
}

hxq_status hxq_ns_open(hxq_db *db, const char *name, hxq_ns **out)
{
    hxq_ns *ns;
    uint32_t max_key, max_value;
    size_t nlen;
    hxq_status s;
    if (!out)
        return HXQ_E_INVALID;
    *out = NULL;
    if (!db || !name)
        return HXQ_E_INVALID;
    nlen = strlen(name);
    if (nlen == 0 || nlen > NAME_MAX_BYTES)
        return HXQ_E_INVALID;
    hxq__db_limits(db, &max_key, &max_value);
    if (3 + nlen + 1 > max_key)
        return HXQ_E_TOO_LARGE; /* not even a one-byte key would fit */
    ns = (hxq_ns *)hxq__alloc(hxq__db_mem(db), sizeof *ns);
    if (!ns)
        return HXQ_E_NOMEM;
    memset(ns, 0, sizeof *ns);
    ns->db = db;
    ns->mem = hxq__db_mem(db);
    ns->max_key = max_key;
    ns->plen = (uint32_t)(3 + nlen);
    ns->buf = (uint8_t *)hxq__alloc(ns->mem, max_key);
    s = ns->buf ? hxq__db_ns(db, +1) : HXQ_E_NOMEM;
    if (s != HXQ_OK) {
        if (ns->buf)
            hxq__free(ns->mem, ns->buf, max_key);
        hxq__free(ns->mem, ns, sizeof *ns);
        return s;
    }
    ns->buf[0] = 0;
    ns->buf[1] = 'n';
    memcpy(ns->buf + 2, name, nlen);
    ns->buf[2 + nlen] = 0;
    memcpy(ns->end, ns->buf, ns->plen);
    ns->end[ns->plen - 1] = 1;
    *out = ns;
    return HXQ_OK;
}

void hxq_ns_close(hxq_ns *ns)
{
    if (!ns)
        return;
    hxq__db_ns(ns->db, -1);
    hxq__free(ns->mem, ns->buf, ns->max_key);
    hxq__free(ns->mem, ns, sizeof *ns);
}

hxq_status hxq_ns_put(hxq_ns *ns, const void *key, uint32_t klen, const void *val,
                      uint32_t vlen)
{
    return hxq_ns_put_expiring(ns, key, klen, val, vlen, 0);
}

hxq_status hxq_ns_put_expiring(hxq_ns *ns, const void *key, uint32_t klen, const void *val,
                               uint32_t vlen, uint64_t expires)
{
    uint32_t fl;
    hxq_status s;
    if (!ns)
        return HXQ_E_INVALID;
    s = full_key(ns, key, klen, &fl);
    if (s == HXQ_OK)
        s = hxq__put_raw_exp(ns->db, ns->buf, fl, val, vlen, expires);
    if (s == HXQ_OK)
        hxq__db_auto_purge(ns->db);
    return s;
}

hxq_status hxq_ns_get(hxq_ns *ns, const void *key, uint32_t klen, void *buf, uint32_t cap,
                      uint32_t *vlen)
{
    uint32_t fl;
    hxq_status s;
    if (!ns)
        return HXQ_E_INVALID;
    s = full_key(ns, key, klen, &fl);
    return s == HXQ_OK ? hxq_get(ns->db, ns->buf, fl, buf, cap, vlen) : s;
}

hxq_status hxq_ns_get_alloc(hxq_ns *ns, const void *key, uint32_t klen, void **val,
                            uint32_t *vlen)
{
    uint32_t fl;
    hxq_status s;
    if (val)
        *val = NULL;
    if (!ns)
        return HXQ_E_INVALID;
    s = full_key(ns, key, klen, &fl);
    return s == HXQ_OK ? hxq_get_alloc(ns->db, ns->buf, fl, val, vlen) : s;
}

hxq_status hxq_ns_exists(hxq_ns *ns, const void *key, uint32_t klen)
{
    uint32_t fl;
    hxq_status s;
    if (!ns)
        return HXQ_E_INVALID;
    s = full_key(ns, key, klen, &fl);
    return s == HXQ_OK ? hxq_exists(ns->db, ns->buf, fl) : s;
}

hxq_status hxq_ns_expires(hxq_ns *ns, const void *key, uint32_t klen, uint64_t *at)
{
    uint32_t fl;
    hxq_status s;
    if (!ns)
        return HXQ_E_INVALID;
    s = full_key(ns, key, klen, &fl);
    return s == HXQ_OK ? hxq_expires(ns->db, ns->buf, fl, at) : s;
}

hxq_status hxq_ns_delete(hxq_ns *ns, const void *key, uint32_t klen)
{
    uint32_t fl;
    hxq_status s;
    if (!ns)
        return HXQ_E_INVALID;
    s = full_key(ns, key, klen, &fl);
    if (s == HXQ_OK)
        s = hxq__delete_raw(ns->db, ns->buf, fl);
    if (s == HXQ_OK)
        hxq__db_auto_purge(ns->db);
    return s;
}

hxq_status hxq_ns_count(hxq_ns *ns, uint64_t *count)
{
    uint64_t gen, end, epoch;
    hxq_status s;
    if (!ns || !count)
        return HXQ_E_INVALID;
    hxq__db_state(ns->db, &gen, &end, &epoch);
    if (!ns->counted || gen != ns->gen || end != ns->at_end || epoch != ns->epoch) {
        s = hxq__db_count_range(ns->db, ns->buf, ns->plen, ns->end, ns->plen, &ns->count);
        if (s != HXQ_OK) {
            ns->counted = 0;
            return s;
        }
        ns->counted = 1;
        ns->gen = gen;
        ns->at_end = end;
        ns->epoch = epoch;
    }
    *count = ns->count;
    return HXQ_OK;
}

/* prefix + b (or prefix's end when b is NULL) in a block of its own. */
static hxq_status bound(hxq_ns *ns, const void *b, uint32_t blen, uint8_t **out, size_t *n)
{
    *out = NULL;
    *n = (size_t)ns->plen + (b ? blen : 0);
    *out = (uint8_t *)hxq__alloc(ns->mem, *n);
    if (!*out)
        return HXQ_E_NOMEM;
    if (b) {
        memcpy(*out, ns->buf, ns->plen);
        memcpy(*out + ns->plen, b, blen);
    } else {
        memcpy(*out, ns->end, ns->plen);
    }
    return HXQ_OK;
}

hxq_status hxq_ns_iter_open_range(hxq_ns *ns, const void *lo, uint32_t lolen, const void *hi,
                                  uint32_t hilen, uint32_t flags, hxq_iter **out)
{
    uint8_t *l = NULL, *h = NULL;
    size_t ln = 0, hn = 0;
    hxq_status s;
    if (out)
        *out = NULL;
    if (!ns || !out || (lolen && !lo) || (hilen && !hi))
        return HXQ_E_INVALID;
    /* the namespace's own range: from its prefix (lo: and after it), up to
     * hi after it, or its end */
    s = bound(ns, lo ? lo : "", lo ? lolen : 0, &l, &ln);
    if (s == HXQ_OK)
        s = bound(ns, hi, hilen, &h, &hn);
    if (s == HXQ_OK)
        s = hxq_iter_open_range(ns->db, l, (uint32_t)ln, h, (uint32_t)hn, flags, out);
    if (s == HXQ_OK)
        hxq__iter_strip(*out, ns->plen);
    hxq__free(ns->mem, l, ln);
    hxq__free(ns->mem, h, hn);
    return s;
}

hxq_status hxq_ns_iter_open_prefix(hxq_ns *ns, const void *prefix, uint32_t plen,
                                   uint32_t flags, hxq_iter **out)
{
    uint8_t *p = NULL;
    size_t n = 0;
    hxq_status s;
    if (out)
        *out = NULL;
    if (!ns || !out || (plen && !prefix))
        return HXQ_E_INVALID;
    s = bound(ns, prefix ? prefix : "", prefix ? plen : 0, &p, &n);
    if (s == HXQ_OK) /* (its end: within the namespace's, FF bytes and all) */
        s = hxq_iter_open_prefix(ns->db, p, (uint32_t)n, flags, out);
    if (s == HXQ_OK)
        hxq__iter_strip(*out, ns->plen);
    hxq__free(ns->mem, p, n);
    return s;
}

/* Delete every key of the namespace, a chunk at a time: the keys (and
 * expired ones) gathered with an iterator, then deleted once it is closed. */
static hxq_status drop_keys(hxq_ns *ns)
{
    uint8_t *chunk = (uint8_t *)hxq__alloc(ns->mem, DROP_CHUNK + ns->max_key + 4);
    hxq_status s = HXQ_OK;
    int more = 1;
    if (!chunk)
        return HXQ_E_NOMEM;
    while (s == HXQ_OK && more) {
        hxq_iter *it = NULL;
        const void *k;
        uint32_t kl;
        size_t used = 0, at;
        more = 0;
        s = hxq_ns_iter_open_range(ns, NULL, 0, NULL, 0, 0, &it);
        if (s != HXQ_OK)
            break;
        hxq__iter_show_all(it);
        while ((s = hxq_iter_next(it, &k, &kl, NULL)) == HXQ_OK) {
            memcpy(chunk + used, &kl, 4);
            memcpy(chunk + used + 4, k, kl);
            used += 4 + (size_t)kl;
            if (used >= DROP_CHUNK) {
                more = 1; /* full: delete these, then look again */
                break;
            }
        }
        hxq_iter_close(it);
        if (s != HXQ_OK && s != HXQ_NOT_FOUND)
            break;
        s = HXQ_OK;
        for (at = 0; s == HXQ_OK && at < used;) {
            uint32_t fl;
            memcpy(&kl, chunk + at, 4);
            s = full_key(ns, chunk + at + 4, kl, &fl);
            if (s == HXQ_OK)
                s = hxq__delete_raw(ns->db, ns->buf, fl);
            at += 4 + (size_t)kl;
        }
    }
    hxq__free(ns->mem, chunk, DROP_CHUNK + ns->max_key + 4);
    return s;
}

hxq_status hxq_ns_drop(hxq_ns *ns)
{
    hxq_status s;
    if (!ns)
        return HXQ_E_INVALID;
    if (hxq__db_in_txn(ns->db)) /* part of the transaction open */
        return drop_keys(ns);
    s = hxq__begin_raw(ns->db);
    if (s != HXQ_OK)
        return s;
    s = drop_keys(ns);
    if (s == HXQ_OK)
        s = hxq__commit_raw(ns->db);
    if (s != HXQ_OK)
        hxq__rollback_raw(ns->db); /* none of it */
    return s;
}

hxq_status hxq_ns_at(hxq_db *db, uint32_t i, char *name, uint32_t cap, uint64_t *count)
{
    static const uint8_t lo[2] = { 0, 'n' }, hi[2] = { 0, 'o' };
    uint8_t seek[3 + NAME_MAX_BYTES];
    hxq_iter *it = NULL;
    uint32_t j;
    hxq_status s;
    if (!db || (cap && !name))
        return HXQ_E_INVALID;
    s = hxq_iter_open_range(db, lo, 2, hi, 2, 0, &it);
    if (s != HXQ_OK)
        return s;
    hxq__iter_show_all(it); /* (a namespace of expired keys has keys still) */
    for (j = 0;; j++) {
        const uint8_t *k;
        const void *kp;
        uint32_t kl, n;
        s = hxq_iter_next(it, &kp, &kl, NULL);
        if (s != HXQ_OK)
            break;
        k = (const uint8_t *)kp;
        for (n = 2; n < kl && k[n] != 0; n++)
            ;
        n -= 2; /* the name: k[2 .. 2 + n) */
        if (n == 0 || n > NAME_MAX_BYTES || 2 + n >= kl) {
            s = HXQ_E_CORRUPT; /* not a namespace's key */
            break;
        }
        memcpy(seek, k, 2 + (size_t)n);
        seek[2 + n] = 1; /* past every key of this one */
        if (j == i) {
            if (n + 1 > cap) {
                s = HXQ_E_TOO_LARGE;
                break;
            }
            memcpy(name, k + 2, n);
            name[n] = 0;
            if (count) {
                seek[2 + n] = 0;
                hxq_iter_close(it);
                it = NULL;
                {
                    uint8_t end[3 + NAME_MAX_BYTES];
                    memcpy(end, seek, 3 + (size_t)n);
                    end[2 + n] = 1;
                    s = hxq__db_count_range(db, seek, 3 + n, end, 3 + n, count);
                }
            }
            break;
        }
        s = hxq_iter_seek(it, seek, 3 + n);
        if (s != HXQ_OK)
            break;
    }
    hxq_iter_close(it);
    return s;
}

/* ---- snapshots of a namespace ------------------------------------------------------- */

hxq_status hxq_snap_ns_get(hxq_snap *sn, hxq_ns *ns, const void *key, uint32_t klen, void *buf,
                           uint32_t cap, uint32_t *vlen)
{
    uint32_t fl;
    hxq_status s;
    if (!sn || !ns || hxq__snap_db(sn) != ns->db)
        return HXQ_E_INVALID;
    s = full_key(ns, key, klen, &fl);
    return s == HXQ_OK ? hxq_snap_get(sn, ns->buf, fl, buf, cap, vlen) : s;
}

hxq_status hxq_snap_ns_get_alloc(hxq_snap *sn, hxq_ns *ns, const void *key, uint32_t klen,
                                 void **val, uint32_t *vlen)
{
    uint32_t fl;
    hxq_status s;
    if (val)
        *val = NULL;
    if (!sn || !ns || hxq__snap_db(sn) != ns->db)
        return HXQ_E_INVALID;
    s = full_key(ns, key, klen, &fl);
    return s == HXQ_OK ? hxq_snap_get_alloc(sn, ns->buf, fl, val, vlen) : s;
}

hxq_status hxq_snap_ns_exists(hxq_snap *sn, hxq_ns *ns, const void *key, uint32_t klen)
{
    uint32_t fl;
    hxq_status s;
    if (!sn || !ns || hxq__snap_db(sn) != ns->db)
        return HXQ_E_INVALID;
    s = full_key(ns, key, klen, &fl);
    return s == HXQ_OK ? hxq_snap_exists(sn, ns->buf, fl) : s;
}

hxq_status hxq_snap_ns_iter_open_range(hxq_snap *sn, hxq_ns *ns, const void *lo, uint32_t lolen,
                                       const void *hi, uint32_t hilen, uint32_t flags,
                                       hxq_iter **out)
{
    uint8_t *l = NULL, *h = NULL;
    size_t ln = 0, hn = 0;
    hxq_status s;
    if (out)
        *out = NULL;
    if (!sn || !ns || !out || hxq__snap_db(sn) != ns->db || (lolen && !lo) || (hilen && !hi))
        return HXQ_E_INVALID;
    s = bound(ns, lo ? lo : "", lo ? lolen : 0, &l, &ln);
    if (s == HXQ_OK)
        s = bound(ns, hi, hilen, &h, &hn);
    if (s == HXQ_OK)
        s = hxq_snap_iter_open_range(sn, l, (uint32_t)ln, h, (uint32_t)hn, flags, out);
    if (s == HXQ_OK)
        hxq__iter_strip(*out, ns->plen);
    hxq__free(ns->mem, l, ln);
    hxq__free(ns->mem, h, hn);
    return s;
}

hxq_status hxq_snap_ns_iter_open_prefix(hxq_snap *sn, hxq_ns *ns, const void *prefix,
                                        uint32_t plen, uint32_t flags, hxq_iter **out)
{
    uint8_t *p = NULL;
    size_t n = 0;
    hxq_status s;
    if (out)
        *out = NULL;
    if (!sn || !ns || !out || hxq__snap_db(sn) != ns->db || (plen && !prefix))
        return HXQ_E_INVALID;
    s = bound(ns, prefix ? prefix : "", prefix ? plen : 0, &p, &n);
    if (s == HXQ_OK)
        s = hxq_snap_iter_open_prefix(sn, p, (uint32_t)n, flags, out);
    if (s == HXQ_OK)
        hxq__iter_strip(*out, ns->plen);
    hxq__free(ns->mem, p, n);
    return s;
}
