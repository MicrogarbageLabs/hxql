/*
 * hxq_feed.c - the change feed: the changes a database has committed and
 * synced, from a position on, unit by unit (docs/PLAN.md section 16).
 *
 * A feed walks the log from its position up to the end of the last sync
 * marker known synced (hxq__db_feed_view), which nothing ever cuts back.
 * A PUT or DELETE outside a transaction is a unit of one change; a
 * transaction's records, up to its COMMIT, are one unit. Markers and
 * checkpoints are skipped, and so is a replica's own position key (00 'r',
 * which hxq_apply writes first in each unit it applies), so that a replica
 * can feed another. Every record is read through the store and its CRC
 * checked; a value is read (and checked) again when asked for.
 *
 * Replicas: hxq_apply writes a unit's changes and the position after it in
 * one transaction; hxq_replicate is the loop from a feed to a replica.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_internal.h"

#include <string.h>

#define CHUNK 512 /* bytes CRC'd per read */

/* A replica's position: 00 'r' -> epoch u64, offset u64 (little-endian). */
static const uint8_t POSKEY[2] = { 0, 'r' };
#define POSLEN 16

struct hxq_feed
{
    hxq_db *db;
    hxq_mem *mem;
    uint64_t epoch;  /* the epoch it reads (the log's, at open) */
    uint64_t at;     /* the next record to read */
    uint64_t pos;    /* the end of the last whole unit given */
    uint64_t txn;    /* the unit being given: its transaction, or 0 */
    uint64_t cur;    /* the current change's record */
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    uint32_t len;    /* the current change's value length, as put */
    int has_cur;
    hxq_status err;  /* sticky: an error (never HXQ_NOT_FOUND, which ends
                        only until more is synced) */
    uint32_t max_key, max_value;
    uint8_t chunk[CHUNK];
    uint8_t *key;    /* max_key bytes, after the struct */
};

/* n bytes at `at` into *crc, and into dst if given. */
static hxq_status crc_bytes(hxq_feed *f, uint64_t at, uint32_t n, uint8_t *dst,
                            uint32_t *crc)
{
    while (n) {
        uint32_t k = n < CHUNK ? n : CHUNK;
        uint8_t *buf = dst ? dst : f->chunk;
        hxq_status s = hxq__db_read_bytes(f->db, at, buf, k);
        if (s != HXQ_OK)
            return s;
        *crc = hxq__crc32c(*crc, buf, k);
        if (dst)
            dst += k;
        at += k;
        n -= k;
    }
    return HXQ_OK;
}

/*
 * The record at `at`, before `end`: its header decoded into *r and hdr,
 * and its CRC checked (the key into f->key when `key`). HXQ_E_CORRUPT for
 * anything malformed or cut short.
 */
static hxq_status read_record(hxq_feed *f, uint64_t at, uint64_t end, int key,
                              uint8_t hdr[HXQ_RECORD_HEADER_SIZE], hxq_record *r)
{
    uint32_t crc;
    hxq_status s;
    if (end - at < HXQ_RECORD_HEADER_SIZE)
        return HXQ_E_CORRUPT;
    s = hxq__db_read_bytes(f->db, at, hdr, HXQ_RECORD_HEADER_SIZE);
    if (s == HXQ_OK)
        s = hxq__record_decode(hdr, hxq__db_major(f->db), f->max_key, f->max_value,
                               end - at, r);
    if (s != HXQ_OK)
        return s;
    if (key && r->klen > f->max_key)
        return HXQ_E_CORRUPT;
    crc = hxq__crc32c(0, hdr, 16);
    s = crc_bytes(f, at + HXQ_RECORD_HEADER_SIZE, r->klen, key ? f->key : NULL, &crc);
    if (s == HXQ_OK)
        s = crc_bytes(f, at + HXQ_RECORD_HEADER_SIZE + r->klen, r->vlen, NULL, &crc);
    if (s != HXQ_OK)
        return s;
    return crc == r->crc ? HXQ_OK : HXQ_E_CORRUPT;
}

static uint64_t rec_size(const hxq_record *r)
{
    return HXQ_RECORD_HEADER_SIZE + (uint64_t)r->klen + r->vlen;
}

hxq_status hxq_feed_open(hxq_db *db, const hxq_pos *from, hxq_feed **out)
{
    hxq_feed *f;
    hxq_mem *mem;
    uint64_t epoch, synced;
    uint32_t max_key, max_value;
    hxq_status s;
    if (!out)
        return HXQ_E_INVALID;
    *out = NULL;
    if (!db || hxq__db_encrypted(db))
        return HXQ_E_INVALID; /* (encrypted: not yet, milestone 60) */
    s = hxq__db_feed_view(db, &epoch, &synced);
    if (s != HXQ_OK)
        return s;
    if (from && from->epoch != epoch)
        return HXQ_E_STALE;
    if (from && (from->off < HXQ_HEADER_SIZE || from->off > synced))
        return HXQ_E_INVALID;
    hxq__db_limits(db, &max_key, &max_value);
    mem = hxq__db_mem(db);
    f = (hxq_feed *)hxq__alloc(mem, sizeof *f + max_key);
    if (!f)
        return HXQ_E_NOMEM;
    memset(f, 0, sizeof *f);
    f->db = db;
    f->mem = mem;
    f->epoch = epoch;
    f->at = f->pos = from ? from->off : HXQ_HEADER_SIZE;
    f->max_key = max_key;
    f->max_value = max_value;
    f->key = (uint8_t *)(f + 1);
    if (f->at < synced) { /* a unit's end: a whole record, not a COMMIT */
        uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
        hxq_record r;
        s = read_record(f, f->at, synced, 0, hdr, &r);
        if (s == HXQ_E_CORRUPT || (s == HXQ_OK && r.op == HXQ_OP_COMMIT))
            s = HXQ_E_INVALID;
        if (s != HXQ_OK) {
            hxq__free(mem, f, sizeof *f + max_key);
            return s;
        }
    }
    s = hxq__db_feeds(db, 1);
    if (s != HXQ_OK) {
        hxq__free(mem, f, sizeof *f + max_key);
        return s;
    }
    *out = f;
    return HXQ_OK;
}

/* Is the current record a replica's position key? */
static int is_poskey(const hxq_feed *f)
{
    return f->r.klen == sizeof POSKEY && memcmp(f->key, POSKEY, sizeof POSKEY) == 0;
}

/* The next change, into f->cur; whether it ends its unit. */
static hxq_status step(hxq_feed *f, uint64_t synced, int *last)
{
    for (;;) {
        hxq_status s;
        uint64_t next;
        if (f->at >= synced) /* a unit never straddles a marker */
            return f->txn ? HXQ_E_CORRUPT : HXQ_NOT_FOUND;
        s = read_record(f, f->at, synced, 1, f->hdr, &f->r);
        if (s != HXQ_OK)
            return s;
        next = f->at + rec_size(&f->r);
        if (f->r.op == HXQ_OP_SYNC || f->r.op == HXQ_OP_CHECKPOINT) {
            if (f->txn)
                return HXQ_E_CORRUPT; /* inside a transaction */
            f->at = next;
            f->pos = next; /* between units: a position past it is as good */
            continue;
        }
        if (f->r.op == HXQ_OP_COMMIT)
            return HXQ_E_CORRUPT; /* not where a unit can start */
        if (f->r.txn && f->txn && f->r.txn != f->txn)
            return HXQ_E_CORRUPT; /* another transaction before the COMMIT */
        if (!f->r.txn && f->txn)
            return HXQ_E_CORRUPT;
        f->cur = f->at;
        f->at = next;
        if (!f->r.txn) {
            f->pos = next;
            if (is_poskey(f))
                continue; /* (hxq_apply never writes it alone, but) */
            *last = 1;
            return HXQ_OK;
        }
        { /* in a transaction: is its COMMIT next? */
            uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
            hxq_record r;
            f->txn = f->r.txn;
            s = read_record(f, next, synced, 0, hdr, &r); /* (its COMMIT comes
                                                             before any marker) */
            if (s != HXQ_OK)
                return s;
            *last = r.op == HXQ_OP_COMMIT;
            if (*last) {
                if (r.txn != f->txn)
                    return HXQ_E_CORRUPT;
                f->txn = 0;
                f->at = next + rec_size(&r);
                f->pos = f->at;
            }
            if (is_poskey(f))
                continue; /* a replica's own: first in its unit (or alone) */
            return HXQ_OK;
        }
    }
}

hxq_status hxq_feed_next(hxq_feed *f, hxq_change *ch)
{
    uint64_t epoch, synced;
    hxq_status s;
    int last = 0;
    if (!f || !ch)
        return HXQ_E_INVALID;
    f->has_cur = 0;
    if (f->err != HXQ_OK)
        return f->err;
    s = hxq__db_feed_view(f->db, &epoch, &synced);
    if (s == HXQ_OK && epoch != f->epoch)
        s = HXQ_E_STALE;
    if (s == HXQ_OK)
        s = step(f, synced, &last);
    ch->expires = 0;
    if (s == HXQ_OK)
        s = f->r.op == HXQ_OP_PUT ? hxq__db_value_len(f->db, f->cur, &f->r, &f->len)
                                  : (f->len = 0, HXQ_OK);
    if (s == HXQ_OK && f->r.op == HXQ_OP_PUT)
        s = hxq__db_expiry(f->db, f->cur, &f->r, &ch->expires);
    if (s == HXQ_NOT_FOUND)
        return s; /* until more is synced */
    if (s != HXQ_OK) {
        f->err = s;
        return s;
    }
    f->has_cur = 1;
    ch->op = f->r.op == HXQ_OP_PUT ? HXQ_CHANGE_PUT : HXQ_CHANGE_DELETE;
    ch->key = f->key;
    ch->klen = f->r.klen;
    ch->vlen = f->len;
    ch->val = NULL; /* hxq_feed_value */
    ch->last = last;
    return HXQ_OK;
}

hxq_status hxq_feed_value(hxq_feed *f, void *buf, uint32_t cap, uint32_t *vlen)
{
    if (!f || !f->has_cur)
        return HXQ_E_INVALID;
    if (vlen)
        *vlen = f->len;
    if (f->len > cap || (f->len && !buf))
        return HXQ_E_TOO_LARGE;
    /* read again, the record's CRC checked again (and a compressed value
     * decoded) */
    return hxq__db_value(f->db, f->cur, f->hdr, &f->r, buf);
}

hxq_status hxq_feed_pos(const hxq_feed *f, hxq_pos *pos)
{
    if (!f || !pos)
        return HXQ_E_INVALID;
    pos->epoch = f->epoch;
    pos->off = f->pos;
    return HXQ_OK;
}

void hxq_feed_close(hxq_feed *f)
{
    if (!f)
        return;
    hxq__db_feeds(f->db, -1);
    hxq__free(f->mem, f, sizeof *f + f->max_key);
}

/* ---- replicas -------------------------------------------------------------------- */

static void pos_encode(uint8_t out[POSLEN], const hxq_pos *p)
{
    hxq__put_u64(out, p->epoch);
    hxq__put_u64(out + 8, p->off);
}

hxq_status hxq_replica_pos(hxq_db *replica, hxq_pos *pos)
{
    uint8_t buf[POSLEN];
    uint32_t n = 0;
    hxq_status s;
    if (!replica || !pos)
        return HXQ_E_INVALID;
    s = hxq_get(replica, POSKEY, sizeof POSKEY, buf, sizeof buf, &n);
    if (s == HXQ_E_TOO_LARGE || (s == HXQ_OK && n != POSLEN))
        return HXQ_E_CORRUPT;
    if (s != HXQ_OK)
        return s;
    pos->epoch = hxq__get_u64(buf);
    pos->off = hxq__get_u64(buf + 8);
    return HXQ_OK;
}

#define CLEAR_CHUNK 65536

/* Delete every key but the position key, inside the open transaction: a
 * chunk of keys at a time (no write while an iterator is open). */
static hxq_status clear_keys(hxq_db *db)
{
    hxq_mem *mem = hxq__db_mem(db);
    uint32_t max_key, max_value;
    size_t cap;
    uint8_t *chunk;
    hxq_status s = HXQ_OK;
    int more = 1;
    hxq__db_limits(db, &max_key, &max_value);
    cap = CLEAR_CHUNK > (size_t)max_key + 4 ? CLEAR_CHUNK : (size_t)max_key + 4;
    chunk = (uint8_t *)hxq__alloc(mem, cap);
    if (!chunk)
        return HXQ_E_NOMEM;
    while (s == HXQ_OK && more) {
        hxq_iter *it = NULL;
        const void *k;
        uint32_t kl;
        size_t used = 0, at;
        more = 0;
        s = hxq__iter_open_all(db, &it); /* expired keys too: every record goes */
        if (s != HXQ_OK)
            break;
        while ((s = hxq_iter_next(it, &k, &kl, NULL)) == HXQ_OK) {
            if (kl == sizeof POSKEY && memcmp(k, POSKEY, sizeof POSKEY) == 0)
                continue;
            if (cap - used < 4 + (size_t)kl) {
                more = 1; /* full: delete these, then look again */
                break;
            }
            memcpy(chunk + used, &kl, 4);
            memcpy(chunk + used + 4, k, kl);
            used += 4 + (size_t)kl;
        }
        hxq_iter_close(it);
        if (s != HXQ_OK && s != HXQ_NOT_FOUND)
            break;
        s = HXQ_OK;
        for (at = 0; s == HXQ_OK && at < used;) {
            memcpy(&kl, chunk + at, 4);
            s = hxq__delete_raw(db, chunk + at + 4, kl);
            at += 4 + (size_t)kl;
        }
    }
    hxq__free(mem, chunk, cap);
    return s;
}

hxq_status hxq_apply(hxq_db *replica, const hxq_change *ch, size_t n, const hxq_pos *end,
                     uint32_t flags)
{
    hxq_pos cur;
    uint8_t buf[POSLEN];
    hxq_status s;
    size_t i;
    if (!replica || !end || (n && !ch) || (flags & ~HXQ_APPLY_RESET))
        return HXQ_E_INVALID;
    for (i = 0; i < n; i++)
        if ((ch[i].op != HXQ_CHANGE_PUT && ch[i].op != HXQ_CHANGE_DELETE) || !ch[i].key ||
            ch[i].klen == 0 || (ch[i].vlen && !ch[i].val) ||
            (ch[i].op == HXQ_CHANGE_DELETE && ch[i].vlen) ||
            (ch[i].klen == sizeof POSKEY && memcmp(ch[i].key, POSKEY, sizeof POSKEY) == 0))
            return HXQ_E_INVALID;
    if (hxq__db_attached(replica))
        return HXQ_E_BUSY; /* its docs handle would not know */
    s = hxq_replica_pos(replica, &cur);
    if (s != HXQ_OK && s != HXQ_NOT_FOUND)
        return s;
    if (s == HXQ_OK && !(flags & HXQ_APPLY_RESET)) {
        if (cur.epoch != end->epoch)
            return HXQ_E_STALE; /* the primary compacted: start again */
        if (end->off <= cur.off)
            return HXQ_OK; /* applied already */
    }
    s = hxq_begin(replica);
    if (s != HXQ_OK)
        return s;
    pos_encode(buf, end); /* first: a feed of this replica skips it */
    s = hxq__put_raw(replica, POSKEY, sizeof POSKEY, buf, sizeof buf);
    if (s == HXQ_OK && (flags & HXQ_APPLY_RESET))
        s = clear_keys(replica);
    for (i = 0; s == HXQ_OK && i < n; i++) {
        if (ch[i].op == HXQ_CHANGE_PUT)
            s = hxq__put_raw_exp(replica, ch[i].key, ch[i].klen, ch[i].val, ch[i].vlen,
                                 ch[i].expires);
        else if ((s = hxq__delete_raw(replica, ch[i].key, ch[i].klen)) == HXQ_NOT_FOUND)
            s = HXQ_OK; /* gone already: the same end */
    }
    if (s == HXQ_OK)
        s = hxq_commit(replica);
    if (s != HXQ_OK)
        hxq_rollback(replica); /* nothing of it stays */
    return s;
}

hxq_status hxq_replica_reset(hxq_db *replica)
{
    hxq_status s;
    if (!replica)
        return HXQ_E_INVALID;
    if (hxq__db_attached(replica))
        return HXQ_E_BUSY;
    s = hxq_begin(replica);
    if (s != HXQ_OK)
        return s;
    s = clear_keys(replica);
    if (s == HXQ_OK && (s = hxq__delete_raw(replica, POSKEY, sizeof POSKEY)) == HXQ_NOT_FOUND)
        s = HXQ_OK;
    if (s == HXQ_OK)
        s = hxq_commit(replica);
    if (s != HXQ_OK)
        hxq_rollback(replica);
    return s;
}

/* A unit gathered from a feed: its changes (their bytes in one buffer). */
typedef struct gather
{
    hxq_mem *mem;
    hxq_change *ch;
    size_t *koff, *voff;
    size_t n, ccap, kcap, vcap; /* each array's own room */
    uint8_t *bytes;
    size_t used, bcap;
} gather;

/* *p (cap entries of size each) grown to hold n. */
static hxq_status grow(hxq_mem *mem, void **p, size_t *cap, size_t n, size_t each)
{
    void *q;
    size_t nc = *cap ? *cap : 16;
    if (n <= *cap)
        return HXQ_OK;
    while (nc < n) {
        if (nc > (size_t)-1 / 2)
            return HXQ_E_NOMEM;
        nc *= 2;
    }
    if (nc > (size_t)-1 / each)
        return HXQ_E_NOMEM;
    q = hxq__realloc(mem, *p, *cap * each, nc * each);
    if (!q)
        return HXQ_E_NOMEM;
    *p = q;
    *cap = nc;
    return HXQ_OK;
}

static hxq_status g_room(gather *g, size_t more)
{
    void *p;
    hxq_status s;
    p = g->ch;
    s = grow(g->mem, &p, &g->ccap, g->n + 1, sizeof *g->ch);
    g->ch = (hxq_change *)p;
    if (s == HXQ_OK) {
        p = g->koff;
        s = grow(g->mem, &p, &g->kcap, g->n + 1, sizeof *g->koff);
        g->koff = (size_t *)p;
    }
    if (s == HXQ_OK) {
        p = g->voff;
        s = grow(g->mem, &p, &g->vcap, g->n + 1, sizeof *g->voff);
        g->voff = (size_t *)p;
    }
    if (s != HXQ_OK)
        return s;
    if (more > g->bcap - g->used) {
        size_t nb = g->bcap ? g->bcap : 4096;
        uint8_t *b;
        while (nb - g->used < more) {
            if (nb > (size_t)-1 / 2)
                return HXQ_E_NOMEM;
            nb *= 2;
        }
        b = (uint8_t *)hxq__realloc(g->mem, g->bytes, g->bcap, nb);
        if (!b)
            return HXQ_E_NOMEM;
        g->bytes = b;
        g->bcap = nb;
    }
    return HXQ_OK;
}

static void g_free(gather *g)
{
    hxq__free(g->mem, g->ch, g->ccap * sizeof *g->ch);
    hxq__free(g->mem, g->koff, g->kcap * sizeof *g->koff);
    hxq__free(g->mem, g->voff, g->vcap * sizeof *g->voff);
    hxq__free(g->mem, g->bytes, g->bcap);
}

/* The feed's next unit into g (g->n 0 and HXQ_NOT_FOUND: none synced). */
static hxq_status g_unit(gather *g, hxq_feed *f)
{
    hxq_change c;
    hxq_status s;
    size_t i;
    g->n = 0;
    g->used = 0;
    for (;;) {
        s = hxq_feed_next(f, &c);
        if (s == HXQ_NOT_FOUND && g->n)
            s = HXQ_E_CORRUPT; /* never: units come whole */
        if (s != HXQ_OK)
            return s;
        s = g_room(g, (size_t)c.klen + c.vlen);
        if (s != HXQ_OK)
            return s;
        g->ch[g->n] = c;
        g->koff[g->n] = g->used;
        memcpy(g->bytes + g->used, c.key, c.klen);
        g->used += c.klen;
        g->voff[g->n] = g->used;
        if (c.op == HXQ_CHANGE_PUT && c.vlen) {
            uint32_t vl;
            s = hxq_feed_value(f, g->bytes + g->used, c.vlen, &vl);
            if (s != HXQ_OK)
                return s;
            g->used += c.vlen;
        }
        g->n++;
        if (c.last)
            break;
    }
    for (i = 0; i < g->n; i++) { /* the bytes stay put now */
        g->ch[i].key = g->bytes + g->koff[i];
        g->ch[i].val = g->ch[i].vlen ? g->bytes + g->voff[i] : NULL;
    }
    return HXQ_OK;
}

hxq_status hxq_replicate(hxq_db *primary, hxq_db *replica, uint64_t max_units,
                         uint64_t *applied)
{
    hxq_feed *f = NULL;
    hxq_pos at;
    gather g;
    hxq_status s;
    int reset = 0;
    uint64_t done = 0;
    if (applied)
        *applied = 0;
    if (!primary || !replica || primary == replica)
        return HXQ_E_INVALID;
    s = hxq_replica_pos(replica, &at);
    if (s == HXQ_NOT_FOUND) { /* a new replica: a full copy */
        reset = 1;
        s = hxq_feed_open(primary, NULL, &f);
    } else if (s == HXQ_OK) {
        s = hxq_feed_open(primary, &at, &f);
        if (s == HXQ_E_STALE) { /* the primary compacted: a full copy again */
            reset = 1;
            s = hxq_feed_open(primary, NULL, &f);
        }
    }
    if (s != HXQ_OK)
        return s;
    memset(&g, 0, sizeof g);
    g.mem = hxq__db_mem(primary);
    while (max_units == 0 || done < max_units) {
        s = g_unit(&g, f);
        if (s == HXQ_NOT_FOUND) {
            s = HXQ_OK;
            break;
        }
        if (s == HXQ_OK)
            s = hxq_feed_pos(f, &at);
        if (s == HXQ_OK)
            s = hxq_apply(replica, g.ch, g.n, &at, reset ? HXQ_APPLY_RESET : 0);
        if (s != HXQ_OK)
            break;
        reset = 0;
        done++;
    }
    if (s == HXQ_OK && reset) { /* nothing to copy: the replica empties all the same */
        hxq_feed_pos(f, &at);
        s = hxq_apply(replica, NULL, 0, &at, HXQ_APPLY_RESET);
    }
    g_free(&g);
    hxq_feed_close(f);
    if (applied)
        *applied = done;
    return s;
}
