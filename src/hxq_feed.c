/*
 * hxq_feed.c - the change feed: the changes a database has committed and
 * synced, from a position on, unit by unit (docs/PLAN.md section 16).
 *
 * A feed walks the log from its position up to the end of the last sync
 * marker known synced (hxq__db_feed_view), which nothing ever cuts back.
 * A PUT or DELETE outside a transaction is a unit of one change; a
 * transaction's records, up to its COMMIT, are one unit. Markers and
 * checkpoints are skipped. Every record is read through the store and
 * its CRC checked; a value is read (and checked) again when asked for.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_internal.h"

#include <string.h>

#define CHUNK 512 /* bytes CRC'd per read */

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
    if (!db)
        return HXQ_E_INVALID;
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
            *last = 1;
            f->pos = next;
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
    ch->vlen = f->r.vlen;
    ch->last = last;
    return HXQ_OK;
}

hxq_status hxq_feed_value(hxq_feed *f, void *buf, uint32_t cap, uint32_t *vlen)
{
    uint32_t crc;
    hxq_status s;
    uint64_t at;
    if (!f || !f->has_cur)
        return HXQ_E_INVALID;
    if (vlen)
        *vlen = f->r.vlen;
    if (f->r.vlen > cap || (f->r.vlen && !buf))
        return HXQ_E_TOO_LARGE;
    at = f->cur + HXQ_RECORD_HEADER_SIZE;
    crc = hxq__crc32c(0, f->hdr, 16);
    crc = hxq__crc32c(crc, f->key, f->r.klen);
    s = f->r.vlen ? hxq__db_read_bytes(f->db, at + f->r.klen, buf, f->r.vlen) : HXQ_OK;
    if (s != HXQ_OK)
        return s;
    crc = hxq__crc32c(crc, buf, f->r.vlen);
    return crc == f->r.crc ? HXQ_OK : HXQ_E_CORRUPT;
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
