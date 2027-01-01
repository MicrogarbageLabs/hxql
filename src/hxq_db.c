/*
 * hxq_db.c - the store: open (with the rebuild scan), close, put, get,
 * delete, exists, sync, and iteration.
 *
 * The log is the file header followed by records. The index maps each
 * live key to the offset of its newest PUT record. A write appends its
 * record and then updates the index; if either step fails, the append is
 * truncated away so the log and the index stay in step. If the truncate
 * fails too, the handle is marked failed and refuses everything after.
 *
 * Format 2 files get a sync marker (a SYNC record naming its own offset)
 * before every storage sync that follows a write; recovery uses them to
 * tell writes that were never synced from damage to synced ones. A put
 * reserves its index slot before it appends anything, so once its record
 * is in the log the index update cannot fail for memory.
 *
 * Transactions (format 3): a transaction's records carry its id and run
 * back to back up to its COMMIT record. Its writes change the index at
 * once; each one notes what it replaced (an undo entry), so a rollback
 * puts the index back and cuts the log back to the transaction's start.
 * The scan at open applies a transaction only when it reaches its COMMIT.
 *
 * Shared readers (HXQ_OPEN_SHARED) read the log only up to its last sync
 * marker: no writer ever cuts the log back below one, so that part holds
 * still while a writer appends. hxq_refresh reads on to the newest marker.
 *
 * The ordered index (hxq_ordered.c), once built, follows every change to
 * the key index: writes, rollbacks, refreshes. It is derived state: when
 * it cannot follow one (a read fails inside it), it is dropped, and built
 * again when next wanted; a write that reached the log stands. A put
 * reserves its node before it appends, as it does its key index slot.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_internal.h"

#include <string.h>

#define SCRATCH 4096         /* streaming CRC / value reads */
#define CKPT_DEFAULT_BYTES (8u << 20) /* checkpoint_bytes 0 */
#define ALLOC_PREFIX 16      /* hxq_get_alloc's size header; keeps alignment */

enum { ST_CUSTOM, ST_RAM, ST_FILE }; /* where the storage came from */

#define NO_OFF UINT64_MAX /* an undo entry's old_off: the key was absent */

/* What one write of a transaction replaced. */
typedef struct undo_entry
{
    uint64_t rec;     /* the write's record (its key is read back from it) */
    uint64_t old_off; /* the key's record before the write, or NO_OFF */
    uint32_t old_vlen;
    uint32_t klen;
} undo_entry;

/* An encrypted log's cipher (format 11.0, Phase 25): its key, the salt
 * it came from, and this writer's nonces: a prefix drawn when first wanted,
 * then a count (0: draw a new prefix). A record's nonce is never all zero
 * (the count starts at 1): nonce 0 is the KEY record's check. */
typedef struct crypt
{
    int on;
    uint8_t key[32];
    uint8_t salt[HXQ_SALT_SIZE];
    uint8_t prefix[8];
    uint32_t ctr;
    int chained;       /* 13.0: every tag covers the 16 bytes before its record */
    uint64_t chain_at; /* the last record written here ends at it (0: none), */
    uint8_t chain[HXQ_TAG_SIZE]; /* and this is its tag */
} crypt;

/* An incremental compaction in progress (docs/PLAN.md section 17). */
typedef struct compaction
{
    int on;
    int how;          /* ST_RAM, ST_FILE: the handle's; ST_CUSTOM: the caller's */
    hxq_storage dst;  /* the copy (its index reads it through &dst) */
    hxq_index *nix;   /* the copy's key index */
    uint64_t at;      /* the copy's size */
    uint64_t mark;    /* the old log's end when it began */
    uint64_t pos;     /* the next record of the old log to read */
    uint64_t copied;  /* bytes of the old log read so far */
    uint64_t dropped; /* live keys left out because they had expired */
    uint16_t major;   /* the copy's format */
    crypt cr;         /* the copy's cipher (cr.on: encrypted) */
    hxq_crypto cfg;   /* ... its master key and random source */
} compaction;

struct hxq_db
{
    hxq_mem mem;
    hxq_storage st;
    hxq_options opt;  /* resolved */
    hxq_index *ix;    /* heap: it must not move, and compaction swaps it */
    int kind;         /* ST_*: what the storage is, for compaction */
    uint64_t end;     /* the storage's size: where the next record goes */
    uint8_t *keybuf;  /* max_key_len bytes, for the rebuild */
    uint8_t *scratch; /* SCRATCH bytes */
    uint32_t iters;   /* open iterators: writes and close are HXQ_E_BUSY */
    uint32_t docs;    /* attached docs handles: close and compact are BUSY */
    uint16_t major;   /* the file's format major: 1 (no markers) or 2 */
    int enc;          /* the file is encrypted (its header says so) */
    int dirty;        /* records appended since the last marker */
    uint64_t recovered; /* bytes of unsynced tail dropped at open */
    uint64_t last_txn;  /* the largest transaction id written or seen */
    uint64_t ckpt;      /* the newest checkpoint (format 4), or 0 */
    uint64_t ckpt_size; /* its record's size */
    uint64_t ckpt_end;  /* the log's end after it and its marker */
    uint64_t ckpt_min;  /* write one when the log has grown this much since */
    /* for the documents layer: its section in the checkpoint an open loaded
     * (sec_len 0: none), and notes of the records with keys starting 00
     * applied after it, or by a refresh (notes_ok: complete, and still
     * true of the store) */
    uint64_t sec_off;
    uint32_t sec_len;
    uint8_t *sec_bytes; /* the section as the open read it, kept with the
                           notes (NULL: not kept, read it at sec_off) */
    hxq__note *notes;
    size_t nnotes, notes_cap;
    int notes_on, notes_ok;
    hxq__section_fn section;
    void *section_ctx;
    uint64_t txn;       /* the open transaction's id, or 0 */
    uint64_t txn_start; /* where it began: the log is cut back to here */
    int txn_dirty;      /* db->dirty when it began */
    int txn_docs;       /* the documents layer began it, and ends it */
    hxq_status txn_err; /* HXQ_OK, or why it can only be rolled back */
    undo_entry *undo;   /* its writes, in order */
    size_t nundo, undo_cap;
    int readonly;
    int shared;       /* HXQ_OPEN_SHARED: reads up to the last marker */
    int counting;     /* a refresh's check: count the PUTs it passes, and
                         the records with keys starting 00 */
    uint64_t counted, counted_notes;
    int failed;       /* log and index may disagree: refuse everything */
    hxq_ordered *ord; /* the ordered index, or NULL: not built */
    uint64_t epoch;   /* the log's epoch (4.1 header): a compaction raises it */
    uint64_t synced;  /* the end of the last sync marker known synced: what a
                         change feed reads up to */
    uint32_t feeds;   /* open change feeds: close and compaction are BUSY */
    compaction cp;    /* an incremental compaction, if cp.on */
    uint32_t *lz;     /* compress_min: the encoder's table (HXQ_LZ_TABLE) */
    hxq_snap *snaps;  /* open snapshots: each write records their preimages */
    uint32_t nsnaps;
    uint64_t compress_in, compress_out; /* values compressed, and to what */
    uint64_t purge_pos;   /* hxq_purge_step: the next record to look at ... */
    uint64_t purge_epoch; /* ... in the log of this epoch */
    uint64_t purged;      /* keys deleted by purging */
    int purging;          /* a purge step is writing its deletes */
    uint8_t *purge_key;   /* max_key_len bytes, a purge's key (made when first wanted) */
    hxq__purge_hook purge_hook; /* with a docs handle: the automatic purge step */
    void *purge_ctx;
    uint64_t gen;         /* one more at every append and cut: what the log holds moved */
    uint32_t nss;         /* namespace handles open: close is HXQ_E_BUSY */
    int section_copy;     /* the section is being written for a compaction's copy */
    hxq_crypto cfg;       /* the master key and the random source (has_cfg) */
    int has_cfg;
    crypt cr;             /* the log's cipher (cr.on: encrypted, format 11.0) */
    hxq_crypto next_cfg;  /* hxq_compact_crypto: the next compaction's, */
    int next_set, next_on; /* asked for (next_set), encrypted or not */
    uint64_t nonce_off, nonce_gen; /* the last record's nonce read, */
    uint8_t nonce[HXQ_NONCE_SIZE]; /* while gen says the log is as it was */
    int nonce_ok;
};

/*
 * An iterator walks the log from the first record and returns each PUT
 * record the index still points at, so every live key comes once, in the
 * order its newest value was written. Nothing is written while one is open,
 * so the log and the index hold still under it.
 */
struct hxq_iter
{
    hxq_db *db;
    hxq_snap *snap; /* a snapshot's iterator: its view, up to its end */
    int all;        /* expired keys too (hxq__iter_open_all) */
    uint32_t strip; /* a namespace's: keys given without their first strip
                       bytes (the prefix, which it->lo starts with) */
    int snap_ord;   /* ... in key order (hxq_snap_iter_open_range); 2: only
                       the keys changed since it (preimages) */
    uint8_t *last;  /* snap_ord: the last key given (max_key_len bytes) */
    uint32_t lastlen;
    int started;
    size_t size;   /* its allocation */
    int ordered;   /* from hxq_iter_open_range / _prefix */
    int reverse;
    uint32_t at;   /* ordered: the node to give next, or HXDS_TREE_NIL */
    const uint8_t *lo, *hi; /* ordered: the range's bounds (NULL: none), */
    uint32_t lolen, hilen;  /* copied in after the key buffer */
    uint64_t pos;  /* the next record to look at */
    uint64_t cur;  /* the current entry's record; valid if has_cur */
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    uint32_t len;   /* the current entry's value length, as put */
    hxq_status err; /* sticky: HXQ_NOT_FOUND at the end, or the error */
    int has_cur;
    uint8_t *key;  /* max_key_len bytes, right after this struct */
};

/* ---- storage helpers ------------------------------------------------------- */

/* An adapter's return value as a status. */
static hxq_status st_status(int r)
{
    if (r == 0)
        return HXQ_OK;
    return r == HXQ_E_NOMEM ? HXQ_E_NOMEM : HXQ_E_IO;
}

static hxq_status st_read(hxq_db *db, uint64_t at, void *buf, size_t n)
{
    return st_status(db->st.read(db->st.ctx, at, buf, n));
}

static hxq_status st_append(hxq_db *db, const void *buf, size_t n)
{
    uint64_t off;
    hxq_status s = st_status(db->st.append(db->st.ctx, buf, n, &off));
    if (s != HXQ_OK)
        return s;
    if (off != db->end) /* the adapter must append where it says the end is */
        return HXQ_E_IO;
    db->end += n;
    db->gen++;
    return HXQ_OK;
}

/* This file's sync marker size. */
static size_t msize(const hxq_db *db)
{
    return hxq__sync_size(db->major);
}

/* Drop everything after `to`, undoing a failed write. */
static void roll_back(hxq_db *db, uint64_t to)
{
    if (db->end == to)
        return;
    if (db->st.truncate(db->st.ctx, to) == 0)
        db->end = to;
    else
        db->failed = 1;
    db->gen++;
    if (db->purge_pos > to)
        db->purge_pos = to; /* (a purge goes on from a record's start) */
}

/* ---- encryption (format 11.0, Phase 25) ------------------------------------------- */

/*
 * An encrypted record's key and value are one message: encrypted from
 * block 1 of ChaCha20 under the copy's key and the record's nonce, which
 * follows them, with its tag after it. The tag covers the record's header
 * (its first 16 bytes: op, flags, lengths, transaction id) and its offset,
 * so a record moved, or its header changed, fails. A checkpoint's value
 * after its first 16 bytes likewise. The CRC is over the bytes as stored.
 *
 * 13.0 (chained): a COMMIT and a SYNC marker have a nonce and a tag too, and
 * every tag covers, after the offset, the 16 bytes before the record, which
 * are the tag of the record before it (every record ends with one), and
 * then what the record keeps plain (a marker's or a COMMIT's own fields, a
 * checkpoint's first 16 bytes). So a record left out, replaced or put back
 * fails the one after it. The KEY record's tag covers the file's header.
 */

#define AAD_MAX (16 + 8 + HXQ_TAG_SIZE + HXQ_SYNC4_VALUE_SIZE)

static const uint8_t key_magic[8] = { 'H', 'X', 'Q', 'L', 'K', 'E', 'Y', 0 };

/* n random bytes from cfg's source: HXQ_E_IO if it fails, or there is none. */
static hxq_status draw(const hxq_crypto *cfg, void *buf, size_t n)
{
    if (!cfg || !cfg->random || cfg->random(cfg->random_ctx, buf, n) != 0)
        return HXQ_E_IO;
    return HXQ_OK;
}

/* cr: the key of the copy with this salt, under master. */
static void crypt_from(crypt *cr, const uint8_t master[32], const uint8_t salt[HXQ_SALT_SIZE],
                       uint16_t major)
{
    memset(cr, 0, sizeof *cr);
    cr->on = 1;
    cr->chained = major >= HXQ_FORMAT_CHAINED;
    memcpy(cr->salt, salt, HXQ_SALT_SIZE);
    hxq__hchacha20(master, salt, cr->key);
}

/* A new copy's cipher, of format major: a salt drawn from cfg's source,
 * under its key. */
static hxq_status crypt_new(const hxq_crypto *cfg, crypt *cr, uint16_t major)
{
    uint8_t salt[HXQ_SALT_SIZE];
    hxq_status s = draw(cfg, salt, sizeof salt);
    if (s == HXQ_OK)
        crypt_from(cr, cfg->key, salt, major);
    return s;
}

/* The next record's nonce: this writer's prefix (drawn the first time, and
 * again when the count wraps), then the count. */
static hxq_status next_nonce(const hxq_crypto *cfg, crypt *cr, uint8_t nonce[HXQ_NONCE_SIZE])
{
    if (cr->ctr == 0) {
        hxq_status s = draw(cfg, cr->prefix, sizeof cr->prefix);
        if (s != HXQ_OK)
            return s;
        cr->ctr = 1;
    }
    memcpy(nonce, cr->prefix, sizeof cr->prefix);
    hxq__put_u32(nonce + 8, cr->ctr);
    cr->ctr++; /* (0 after the last: a new prefix) */
    return HXQ_OK;
}

/* The KEY record of cr's copy: its salt, and 16 zero bytes encrypted
 * under nonce 0 with their tag, which only the right key gives. fhdr: the
 * file's header, which the tag covers too (13.0). */
static void key_record(const crypt *cr, const uint8_t fhdr[HXQ_HEADER_SIZE],
                       uint8_t out[HXQ_KEY_SIZE])
{
    static const uint8_t zero_nonce[HXQ_NONCE_SIZE];
    uint8_t *v = out + HXQ_RECORD_HEADER_SIZE, aad[HXQ_HEADER_SIZE + 24];
    size_t n = 0;
    hxq__aead a;
    memset(out, 0, HXQ_KEY_SIZE);
    out[0] = HXQ_OP_KEY;
    hxq__put_u32(out + 4, HXQ_KEY_VALUE_SIZE);
    memcpy(v, key_magic, sizeof key_magic);
    memcpy(v + 8, cr->salt, HXQ_SALT_SIZE);
    hxq__chacha20_xor(cr->key, zero_nonce, 0, v + 24, 16);
    if (cr->chained) {
        memcpy(aad, fhdr, HXQ_HEADER_SIZE);
        n = HXQ_HEADER_SIZE;
    }
    memcpy(aad + n, v, 24);
    hxq__aead_init(&a, cr->key, zero_nonce, aad, n + 24);
    hxq__aead_ct(&a, v + 24, 16);
    hxq__aead_tag(&a, v + 40);
    hxq__put_u32(out + 16, hxq__crc32c(hxq__crc32c(0, out, 16), v, HXQ_KEY_VALUE_SIZE));
}

/* The tag before the record at `at` of a log on st (13.0): the last written
 * there, or read. Zeros in an older format, which does not use it. */
static hxq_status chain_before(const hxq_storage *st, const crypt *cr, uint64_t at,
                               uint8_t prev[HXQ_TAG_SIZE])
{
    memset(prev, 0, HXQ_TAG_SIZE);
    if (!cr->chained)
        return HXQ_OK;
    if (cr->chain_at == at) {
        memcpy(prev, cr->chain, HXQ_TAG_SIZE);
        return HXQ_OK;
    }
    return st_status(st->read(st->ctx, at - HXQ_TAG_SIZE, prev, HXQ_TAG_SIZE));
}

/* A record with this tag was written, ending at `end`. */
static void chain_set(crypt *cr, uint64_t end, const uint8_t tag[HXQ_TAG_SIZE])
{
    cr->chain_at = end;
    memcpy(cr->chain, tag, HXQ_TAG_SIZE);
}

/* The associated data of a sealed record, into aad; its size: its header's
 * first 16 bytes, its offset; and 13.0: the tag before it, and the nplain
 * bytes it keeps plain. */
static size_t seal_aad(const crypt *cr, const uint8_t hdr[HXQ_RECORD_HEADER_SIZE], uint64_t off,
                       const uint8_t prev[HXQ_TAG_SIZE], const uint8_t *plain, size_t nplain,
                       uint8_t aad[AAD_MAX])
{
    memcpy(aad, hdr, 16);
    hxq__put_u64(aad + 16, off);
    if (!cr->chained)
        return 24;
    memcpy(aad + 24, prev, HXQ_TAG_SIZE);
    if (nplain)
        memcpy(aad + 24 + HXQ_TAG_SIZE, plain, nplain);
    return 24 + HXQ_TAG_SIZE + nplain;
}

/* The tag of rec (size bytes: a marker or a COMMIT of 13.0, at `at`) under
 * the nonce in it, after prev. */
static void fixed_tag(const crypt *cr, const uint8_t *rec, size_t size, uint64_t at,
                      const uint8_t prev[HXQ_TAG_SIZE], uint8_t tag[HXQ_TAG_SIZE])
{
    uint8_t aad[AAD_MAX];
    hxq__aead a;
    size_t n = seal_aad(cr, rec, at, prev, rec + HXQ_RECORD_HEADER_SIZE,
                        size - HXQ_RECORD_HEADER_SIZE - HXQ_SEAL, aad);
    hxq__aead_init(&a, cr->key, rec + size - HXQ_SEAL, aad, n);
    hxq__aead_tag(&a, tag);
}

/* Seal rec, to be written at `at` of st: its nonce, its tag, its CRC again.
 * Nothing to do before 13.0. */
static hxq_status fixed_seal(const hxq_crypto *cfg, crypt *cr, const hxq_storage *st,
                             uint8_t *rec, size_t size, uint64_t at)
{
    uint8_t prev[HXQ_TAG_SIZE];
    hxq_status s;
    if (!cr->on || !cr->chained)
        return HXQ_OK;
    s = chain_before(st, cr, at, prev);
    if (s == HXQ_OK)
        s = next_nonce(cfg, cr, rec + size - HXQ_SEAL);
    if (s != HXQ_OK)
        return s;
    fixed_tag(cr, rec, size, at, prev, rec + size - HXQ_TAG_SIZE);
    hxq__put_u32(rec + 16, hxq__crc32c(hxq__crc32c(0, rec, 16), rec + HXQ_RECORD_HEADER_SIZE,
                                       size - HXQ_RECORD_HEADER_SIZE));
    return HXQ_OK;
}

/* Is the tag of rec, read at `at` of the handle's log, the one it should
 * have? (Its CRC holds: a difference is not a torn write.) */
static hxq_status fixed_check(hxq_db *db, const uint8_t *rec, size_t size, uint64_t at)
{
    uint8_t prev[HXQ_TAG_SIZE], want[HXQ_TAG_SIZE];
    hxq_status s;
    if (!db->cr.on || !db->cr.chained)
        return HXQ_OK;
    s = chain_before(&db->st, &db->cr, at, prev);
    if (s != HXQ_OK)
        return s;
    fixed_tag(&db->cr, rec, size, at, prev, want);
    return hxq__ct_eq(want, rec + size - HXQ_TAG_SIZE, sizeof want) ? HXQ_OK : HXQ_E_CORRUPT;
}

/* The nonce of the encrypted record at off of the handle's log. */
static hxq_status rec_nonce(hxq_db *db, uint64_t off, const hxq_record *r,
                            uint8_t nonce[HXQ_NONCE_SIZE])
{
    hxq_status s;
    if (db->nonce_ok && db->nonce_off == off && db->nonce_gen == db->gen) {
        memcpy(nonce, db->nonce, HXQ_NONCE_SIZE);
        return HXQ_OK;
    }
    s = st_read(db, off + HXQ_RECORD_HEADER_SIZE + r->klen + r->vlen - HXQ_SEAL, nonce,
                HXQ_NONCE_SIZE);
    if (s != HXQ_OK)
        return s;
    memcpy(db->nonce, nonce, HXQ_NONCE_SIZE);
    db->nonce_off = off;
    db->nonce_gen = db->gen;
    db->nonce_ok = 1;
    return HXQ_OK;
}

/* buf holds bytes [pos, pos + n) of the message (the key, then the value)
 * of the record at off, as stored: decrypt it, if the record is sealed. */
static hxq_status pay_xor(hxq_db *db, uint64_t off, const hxq_record *r, uint64_t pos, void *buf,
                          size_t n)
{
    uint8_t nonce[HXQ_NONCE_SIZE];
    hxq_status s;
    if (!r->seal || !n)
        return HXQ_OK;
    s = rec_nonce(db, off, r, nonce);
    if (s == HXQ_OK)
        hxq__chacha20_xor(db->cr.key, nonce, pos, (uint8_t *)buf, n);
    return s;
}

/*
 * A record of the handle's log checked as it is read: its CRC, and its tag
 * if it is sealed, over the very bytes that are used (never read again, as
 * the file may change under a handle). sum_begin; sum_read for each of its
 * bytes after its header, in order, to the seal; then sum_end.
 */
typedef struct rec_sum
{
    hxq_db *db;
    const hxq_record *r;
    uint64_t off, at;  /* the record; the next byte */
    uint32_t crc;
    uint8_t nonce[HXQ_NONCE_SIZE];
    hxq__aead a;
} rec_sum;

static hxq_status sum_begin(rec_sum *m, hxq_db *db, uint64_t off,
                            const uint8_t hdr[HXQ_RECORD_HEADER_SIZE], const hxq_record *r)
{
    uint8_t prev[HXQ_TAG_SIZE], aad[AAD_MAX];
    hxq_status s;
    size_t n;
    m->db = db;
    m->r = r;
    m->off = off;
    m->at = off + HXQ_RECORD_HEADER_SIZE;
    m->crc = hxq__crc32c(0, hdr, 16);
    if (!r->seal)
        return HXQ_OK;
    s = rec_nonce(db, off, r, m->nonce);
    if (s == HXQ_OK)
        s = chain_before(&db->st, &db->cr, off, prev);
    if (s != HXQ_OK)
        return s;
    n = seal_aad(&db->cr, hdr, off, prev, NULL, 0, aad);
    hxq__aead_init(&m->a, db->cr.key, m->nonce, aad, n);
    return HXQ_OK;
}

/* The next n bytes: into dst, decrypted; or only summed (dst NULL). */
static hxq_status sum_read(rec_sum *m, void *dst, uint64_t n)
{
    uint8_t buf[256];
    while (n) {
        uint8_t *p = dst ? (uint8_t *)dst : buf;
        size_t k = dst || n < sizeof buf ? (size_t)n : sizeof buf;
        hxq_status s = st_read(m->db, m->at, p, k);
        if (s != HXQ_OK)
            return s;
        m->crc = hxq__crc32c(m->crc, p, k);
        if (m->r->seal) {
            hxq__aead_ct(&m->a, p, k);
            if (dst)
                hxq__chacha20_xor(m->db->cr.key, m->nonce,
                                  m->at - m->off - HXQ_RECORD_HEADER_SIZE, p, k);
        }
        m->at += k;
        n -= k;
    }
    return HXQ_OK;
}

/* HXQ_E_CORRUPT unless what was read is what the record was. */
static hxq_status sum_end(rec_sum *m)
{
    uint8_t seal[HXQ_SEAL], want[HXQ_TAG_SIZE];
    if (m->r->seal) {
        hxq_status s = st_read(m->db, m->at, seal, sizeof seal);
        if (s != HXQ_OK)
            return s;
        m->crc = hxq__crc32c(m->crc, seal, sizeof seal);
        hxq__aead_tag(&m->a, want);
    }
    if (m->crc != m->r->crc)
        return HXQ_E_CORRUPT;
    if (m->r->seal && (memcmp(seal, m->nonce, HXQ_NONCE_SIZE) != 0 ||
                       !hxq__ct_eq(seal + HXQ_NONCE_SIZE, want, sizeof want)))
        return HXQ_E_CORRUPT;
    return HXQ_OK;
}

/* Where a record's bytes go: the handle's log, a compaction's copy. */
typedef hxq_status (*put_fn)(void *ctx, const void *buf, size_t n);

static hxq_status db_put(void *ctx, const void *buf, size_t n); /* (the handle's log) */

/*
 * The record op over key, then pre and val (its stored value), written
 * through put as the record at `at` of st: as it is, or encrypted under cr
 * (cfg the source of its nonces). Encrypted, it is made twice: once for its
 * CRC and tag, once to write. HXQ_E_INVALID as hxq__record_encode_pre;
 * HXQ_E_IO if the random source fails (nothing written).
 */
static hxq_status write_record(const hxq_crypto *cfg, crypt *cr, const hxq_storage *st,
                               put_fn put, void *ctx, uint64_t at, uint8_t op, uint8_t flags, uint64_t txn,
                               const void *key, uint32_t klen, const void *pre, uint32_t prelen,
                               const void *val, uint32_t vlen)
{
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE], nonce[HXQ_NONCE_SIZE], tag[HXQ_TAG_SIZE];
    uint8_t buf[256], prev[HXQ_TAG_SIZE], aad[AAD_MAX];
    size_t naad;
    const uint8_t *seg[3];
    uint32_t segn[3], crc;
    int pass, k;
    hxq__aead a;
    hxq_status s =
        hxq__record_encode_pre(hdr, op, flags, txn, key, klen, pre, prelen, val, vlen);
    if (s != HXQ_OK)
        return s;
    if (!cr || !cr->on) {
        s = put(ctx, hdr, sizeof hdr);
        if (s == HXQ_OK)
            s = put(ctx, key, klen);
        if (s == HXQ_OK && prelen)
            s = put(ctx, pre, prelen);
        if (s == HXQ_OK && vlen)
            s = put(ctx, val, vlen);
        return s;
    }
    if ((uint64_t)prelen + vlen + HXQ_SEAL > HXQ_MAX_VALUE_CAP + (uint64_t)HXQ_SEAL)
        return HXQ_E_INVALID;
    s = chain_before(st, cr, at, prev);
    if (s == HXQ_OK)
        s = next_nonce(cfg, cr, nonce);
    if (s != HXQ_OK)
        return s;
    hxq__put_u32(hdr + 4, prelen + vlen + HXQ_SEAL);
    naad = seal_aad(cr, hdr, at, prev, NULL, 0, aad);
    seg[0] = (const uint8_t *)key;
    segn[0] = klen;
    seg[1] = (const uint8_t *)pre;
    segn[1] = prelen;
    seg[2] = (const uint8_t *)val;
    segn[2] = vlen;
    hxq__aead_init(&a, cr->key, nonce, aad, naad);
    crc = hxq__crc32c(0, hdr, 16);
    for (pass = 0; pass < 2; pass++) { /* 0: the CRC and the tag; 1: the bytes */
        uint64_t pos = 0;
        if (pass == 1) {
            s = put(ctx, hdr, sizeof hdr);
            if (s != HXQ_OK)
                return s;
        }
        for (k = 0; k < 3; k++) {
            uint32_t done = 0;
            while (done < segn[k]) {
                size_t m = segn[k] - done < sizeof buf ? segn[k] - done : sizeof buf;
                memcpy(buf, seg[k] + done, m);
                hxq__chacha20_xor(cr->key, nonce, pos, buf, m);
                if (pass == 0) {
                    hxq__aead_ct(&a, buf, m);
                    crc = hxq__crc32c(crc, buf, m);
                } else if ((s = put(ctx, buf, m)) != HXQ_OK) {
                    return s;
                }
                done += (uint32_t)m;
                pos += m;
            }
        }
        if (pass == 0) {
            hxq__aead_tag(&a, tag);
            crc = hxq__crc32c(hxq__crc32c(crc, nonce, sizeof nonce), tag, sizeof tag);
            hxq__put_u32(hdr + 16, crc);
        }
    }
    s = put(ctx, nonce, sizeof nonce);
    if (s == HXQ_OK)
        s = put(ctx, tag, sizeof tag);
    if (s == HXQ_OK)
        chain_set(cr, at + HXQ_RECORD_HEADER_SIZE + klen + prelen + vlen + HXQ_SEAL, tag);
    hxq__wipe(buf, sizeof buf);
    return s;
}

/*
 * The key bytes [pos, pos + n) of the record at off of a log on st (the
 * handle's, or a compaction's copy), encrypted under cr if it is on: its
 * header and nonce are read first. (A key read for the index: its record
 * is checked whole when it is read.)
 */
static hxq_status log_key_read(const hxq_storage *st, const crypt *cr, uint64_t off,
                               uint32_t pos, void *buf, uint32_t n)
{
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE], nonce[HXQ_NONCE_SIZE];
    uint32_t klen, vlen;
    hxq_status s;
    if (!cr->on)
        return st_status(st->read(st->ctx, off + HXQ_RECORD_HEADER_SIZE + pos, buf, n));
    s = st_status(st->read(st->ctx, off, hdr, sizeof hdr));
    if (s != HXQ_OK)
        return s;
    klen = hxq__get_u16(hdr + 2);
    vlen = hxq__get_u32(hdr + 4);
    if (vlen < HXQ_SEAL || pos + (uint64_t)n > klen)
        return HXQ_E_CORRUPT;
    s = st_status(st->read(st->ctx, off + HXQ_RECORD_HEADER_SIZE + klen + vlen - HXQ_SEAL, nonce,
                           sizeof nonce));
    if (s == HXQ_OK)
        s = st_status(st->read(st->ctx, off + HXQ_RECORD_HEADER_SIZE + pos, buf, n));
    if (s == HXQ_OK)
        hxq__chacha20_xor(cr->key, nonce, pos, (uint8_t *)buf, n);
    return s;
}

/* The index reads keys back from the log: a key starts right after its
 * record header. */
static hxq_status key_read(void *ctx, uint64_t off, uint32_t pos, void *buf,
                           uint32_t n)
{
    hxq_db *db = (hxq_db *)ctx;
    if (db->cr.on)
        return log_key_read(&db->st, &db->cr, off, pos, buf, n);
    return st_read(db, off + HXQ_RECORD_HEADER_SIZE + pos, buf, n);
}

/* ---- the ordered index ---------------------------------------------------- */

static void ord_drop(hxq_db *db)
{
    hxq__ord_free(db->ord);
    db->ord = NULL;
}

typedef struct ord_build_ctx
{
    hxq__key_read_fn read;
    void *ctx;
    hxq_ordered *o;
    hxq_status s;
} ord_build_ctx;

static void ord_visit(const hxq_ientry *e, void *ctx)
{
    ord_build_ctx *b = (ord_build_ctx *)ctx;
    uint8_t pre[16];
    uint32_t n = e->klen < sizeof pre ? e->klen : (uint32_t)sizeof pre;
    if (b->s != HXQ_OK)
        return;
    b->s = b->read(b->ctx, e->off, 0, pre, n);
    if (b->s == HXQ_OK)
        b->s = hxq__ord_add(b->o, pre, e->klen, e->off);
}

/* An ordered index of the keys in ix, whose records `read` reads, with
 * room for `extra` more. */
static hxq_status ord_build_from(hxq_db *db, const hxq_index *ix, hxq__key_read_fn read,
                                 void *ctx, size_t extra, hxq_ordered **out)
{
    ord_build_ctx b;
    hxq_status s = hxq__ord_new(&db->mem, hxq__index_count(ix) + extra, read, ctx, &b.o);
    *out = NULL;
    if (s != HXQ_OK)
        return s;
    b.read = read;
    b.ctx = ctx;
    b.s = HXQ_OK;
    hxq__index_each(ix, ord_visit, &b);
    if (b.s != HXQ_OK) {
        hxq__ord_free(b.o);
        return b.s;
    }
    *out = b.o;
    return HXQ_OK;
}

/* Build the ordered index from the key index, if it is not built. On
 * failure there is none. */
static hxq_status ord_build(hxq_db *db)
{
    if (db->ord)
        return HXQ_OK;
    /* and room for the keys an open transaction's rollback puts back */
    return ord_build_from(db, db->ix, key_read, db, db->nundo, &db->ord);
}

/* The key index changed key (to off, or deleted it): follow, or drop the
 * ordered index if that fails. */
static void ord_follow(hxq_db *db, const void *key, uint32_t klen, uint64_t off,
                       int del)
{
    hxq_status s;
    if (!db->ord)
        return;
    s = del ? hxq__ord_delete(db->ord, key, klen) : hxq__ord_put(db->ord, key, klen, off);
    if (s != HXQ_OK && !(del && s == HXQ_NOT_FOUND))
        ord_drop(db);
}

/* Room for `more` new keys in the ordered index, if it is built. */
static hxq_status ord_reserve(hxq_db *db, uint64_t more)
{
    uint64_t n = hxq__index_count(db->ix) + more;
    if (!db->ord)
        return HXQ_OK;
    if (n > (size_t)-1)
        return HXQ_E_NOMEM;
    return hxq__ord_reserve(db->ord, (size_t)n);
}

/* CRC n bytes at `at` into *crc, through `dst` if given (which then holds
 * the bytes), else through the scratch buffer. */
static hxq_status crc_span(hxq_db *db, uint64_t at, uint32_t n, uint8_t *dst,
                           uint32_t *crc)
{
    hxq_status s;
    if (dst) {
        s = st_read(db, at, dst, n);
        if (s == HXQ_OK)
            *crc = hxq__crc32c(*crc, dst, n);
        return s;
    }
    while (n) {
        uint32_t k = n < SCRATCH ? n : SCRATCH;
        s = st_read(db, at, db->scratch, k);
        if (s != HXQ_OK)
            return s;
        *crc = hxq__crc32c(*crc, db->scratch, k);
        at += k;
        n -= k;
    }
    return HXQ_OK;
}

/* Read and check the record header at `off`. */
static hxq_status read_header(hxq_db *db, uint64_t off,
                              uint8_t hdr[HXQ_RECORD_HEADER_SIZE], hxq_record *r)
{
    uint64_t remaining = db->end - off;
    hxq_status s;
    if (remaining < HXQ_RECORD_HEADER_SIZE)
        return HXQ_E_CORRUPT;
    s = st_read(db, off, hdr, HXQ_RECORD_HEADER_SIZE);
    if (s != HXQ_OK)
        return s;
    return hxq__record_decode_enc(hdr, db->major, db->enc, db->opt.max_key_len,
                              db->opt.max_value_len, remaining, r);
}

/* Check the record at off (header hdr, r) whole: its CRC, and (sealed) its
 * tag; with keybuf, its key (decrypted) into that. */
static hxq_status rec_check(hxq_db *db, uint64_t off, const uint8_t hdr[HXQ_RECORD_HEADER_SIZE],
                            const hxq_record *r, uint8_t *keybuf)
{
    rec_sum m;
    hxq_status s;
    if (r->seal && (r->op == HXQ_OP_SYNC || r->op == HXQ_OP_COMMIT)) { /* (no text) */
        uint8_t rec[HXQ_SYNC_MAX_SIZE];
        size_t size = HXQ_RECORD_HEADER_SIZE + (size_t)r->vlen; /* (decoded: one of the two) */
        memcpy(rec, hdr, HXQ_RECORD_HEADER_SIZE);
        s = st_read(db, off + HXQ_RECORD_HEADER_SIZE, rec + HXQ_RECORD_HEADER_SIZE, r->vlen);
        if (s != HXQ_OK)
            return s;
        if (hxq__crc32c(hxq__crc32c(0, rec, 16), rec + HXQ_RECORD_HEADER_SIZE, r->vlen) != r->crc)
            return HXQ_E_CORRUPT;
        return fixed_check(db, rec, size, off);
    }
    s = sum_begin(&m, db, off, hdr, r);
    if (s == HXQ_OK)
        s = sum_read(&m, keybuf, r->klen);
    if (s == HXQ_OK)
        s = sum_read(&m, NULL, r->vlen - r->seal);
    return s == HXQ_OK ? sum_end(&m) : s;
}

/* The index met the record at off, of the hash of the key it looks for but
 * of another key: two keys of one hash, or damage, which must not read as
 * a key that is not there. */
static hxq_status entry_check(void *ctx, uint64_t off, const void *key, uint32_t klen, int *same)
{
    hxq_db *db = (hxq_db *)ctx;
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE], buf[HXQ_INDEX_CHUNK];
    const uint8_t *k = (const uint8_t *)key;
    hxq_record r;
    rec_sum m;
    uint32_t at;
    hxq_status s = read_header(db, off, hdr, &r);
    if (s == HXQ_OK)
        s = sum_begin(&m, db, off, hdr, &r);
    *same = key != NULL && s == HXQ_OK && r.klen == klen;
    for (at = 0; s == HXQ_OK && at < r.klen;) {
        uint32_t n = r.klen - at < sizeof buf ? r.klen - at : (uint32_t)sizeof buf;
        s = sum_read(&m, buf, n);
        if (s == HXQ_OK && *same && memcmp(buf, k + at, n) != 0)
            *same = 0;
        at += n;
    }
    if (s == HXQ_OK)
        s = sum_read(&m, NULL, r.vlen - r.seal);
    return s == HXQ_OK ? sum_end(&m) : s;
}

/* ---- notes for the documents layer --------------------------------------------- */

/* Room for `more` notes. */
static hxq_status notes_reserve(hxq_db *db, size_t more)
{
    size_t cap = db->notes_cap, want = db->nnotes + more;
    hxq__note *p;
    if (want <= cap)
        return HXQ_OK;
    while (cap < want)
        cap = cap ? cap * 2 : 64;
    if (cap > (size_t)-1 / sizeof *p)
        return HXQ_E_NOMEM;
    p = (hxq__note *)hxq__realloc(&db->mem, db->notes, db->notes_cap * sizeof *p,
                                  cap * sizeof *p);
    if (!p)
        return HXQ_E_NOMEM;
    db->notes = p;
    db->notes_cap = cap;
    return HXQ_OK;
}

/* The record at rec, of the key in db->keybuf, is about to be applied:
 * note where the key's record was. HXQ_E_NOMEM if the notes cannot grow (a
 * refresh made room first, so only an open's can fail, and the open
 * with it). */
static hxq_status note(hxq_db *db, uint64_t rec, uint32_t klen)
{
    hxq__note n;
    hxq_status s = notes_reserve(db, 1);
    if (s != HXQ_OK)
        return s;
    s = hxq__index_find(db->ix, db->keybuf, klen, &n.old);
    if (s == HXQ_NOT_FOUND)
        n.old = HXQ_NOTE_NONE;
    else if (s != HXQ_OK)
        return s;
    n.rec = rec;
    db->notes[db->nnotes++] = n;
    return HXQ_OK;
}

/* The section's bytes the open kept: a documents open reads them at
 * sec_off instead. */
static void sec_bytes_drop(hxq_db *db)
{
    if (db->sec_bytes)
        hxq__free(&db->mem, db->sec_bytes, db->sec_len);
    db->sec_bytes = NULL;
}

static void notes_drop(hxq_db *db)
{
    hxq__free(&db->mem, db->notes, db->notes_cap * sizeof *db->notes);
    db->notes = NULL;
    db->nnotes = db->notes_cap = 0;
    sec_bytes_drop(db);
    db->notes_on = db->notes_ok = 0;
}

static void notes_start(hxq_db *db)
{
    notes_drop(db);
    db->notes_on = db->notes_ok = 1;
}

/* ---- checkpoints (format 4) ------------------------------------------------ */

static const uint8_t ckpt_magic[8] = { 'H', 'X', 'Q', 'L', 'C', 'K', 'P', 'T' };

#define CKPT_CHUNK ((SCRATCH / HXQ_CKPT_ENTRY) * HXQ_CKPT_ENTRY) /* whole entries */

typedef struct ckpt_info
{
    uint64_t count, live, last_txn;
    uint64_t sec_off; /* the section's offset in the log */
    uint32_t sec_len;
    uint8_t *sec_bytes; /* asked for (keep): its bytes, or NULL if there is
                           none or no memory for them */
} ckpt_info;

/*
 * Check the checkpoint record at off (its header decoded in *r) whole: its
 * magic, its own offset, its lengths, its CRC; and with `into`, load its
 * entries into that (empty) index as they are read. With `keep`, keep the
 * section's bytes as they are read (info->sec_bytes), if there is memory
 * for them: the documents layer then does not read them again. HXQ_E_CORRUPT
 * for any fault: the record is damaged.
 */
static hxq_status ckpt_read(hxq_db *db, uint64_t off, const hxq_record *r,
                            hxq_index *into, int keep, ckpt_info *info)
{
    uint8_t *sec = NULL;
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE], fixed[HXQ_CKPT_FIXED];
    uint8_t nonce[HXQ_NONCE_SIZE], tag[HXQ_TAG_SIZE], want[HXQ_TAG_SIZE];
    uint8_t prev[HXQ_TAG_SIZE], aad[AAD_MAX];
    uint64_t at = off + HXQ_RECORD_HEADER_SIZE, count, left, pos = 0;
    uint32_t crc, seclen;
    hxq__aead a;
    hxq_status s;

    if (r->op != HXQ_OP_CHECKPOINT || r->vlen < HXQ_CKPT_FIXED + r->seal)
        return HXQ_E_CORRUPT;
    s = st_read(db, off, hdr, sizeof hdr);
    if (s == HXQ_OK)
        s = st_read(db, at, fixed, sizeof fixed);
    if (s == HXQ_OK && r->seal) /* (encrypted: its body after the first 16 bytes) */
        s = st_read(db, at + r->vlen - HXQ_SEAL, nonce, sizeof nonce);
    if (s == HXQ_OK && r->seal)
        s = chain_before(&db->st, &db->cr, off, prev);
    if (s != HXQ_OK)
        return s;
    crc = hxq__crc32c(hxq__crc32c(0, hdr, 16), fixed, sizeof fixed);
    if (r->seal) {
        size_t n = seal_aad(&db->cr, hdr, off, prev, fixed, HXQ_CKPT_PLAIN, aad);
        hxq__aead_init(&a, db->cr.key, nonce, aad, n);
        hxq__aead_ct(&a, fixed + HXQ_CKPT_PLAIN, HXQ_CKPT_FIXED - HXQ_CKPT_PLAIN);
        hxq__chacha20_xor(db->cr.key, nonce, 0, fixed + HXQ_CKPT_PLAIN,
                          HXQ_CKPT_FIXED - HXQ_CKPT_PLAIN);
        pos = HXQ_CKPT_FIXED - HXQ_CKPT_PLAIN;
    }
    count = hxq__get_u64(fixed + 16);
    seclen = hxq__get_u32(fixed + 40);
    if (memcmp(fixed, ckpt_magic, sizeof ckpt_magic) != 0 ||
        hxq__get_u64(fixed + 8) != off || count > HXQ_MAX_VALUE_CAP / HXQ_CKPT_ENTRY ||
        (uint64_t)HXQ_CKPT_FIXED + count * HXQ_CKPT_ENTRY + seclen + r->seal != r->vlen)
        return HXQ_E_CORRUPT;
    if (into) {
        s = hxq__index_reserve(into, (size_t)count);
        if (s != HXQ_OK)
            return s;
    }
    at += HXQ_CKPT_FIXED;
    for (left = count * HXQ_CKPT_ENTRY; left;) {
        size_t n = left < CKPT_CHUNK ? (size_t)left : CKPT_CHUNK, i;
        s = st_read(db, at, db->scratch, n);
        if (s != HXQ_OK)
            return s;
        crc = hxq__crc32c(crc, db->scratch, n);
        if (r->seal) {
            hxq__aead_ct(&a, db->scratch, n);
            hxq__chacha20_xor(db->cr.key, nonce, pos, db->scratch, n);
            pos += n;
        }
        for (i = 0; into && i < n; i += HXQ_CKPT_ENTRY) {
            const uint8_t *e = db->scratch + i;
            uint64_t eoff = hxq__get_u64(e + 8);
            uint32_t klen = hxq__get_u16(e + 16), vlen = hxq__get_u32(e + 18);
            if (eoff < HXQ_HEADER_SIZE || eoff >= off)
                return HXQ_E_CORRUPT; /* a live record comes before it */
            s = hxq__index_load(into, hxq__get_u64(e), eoff, klen, vlen);
            if (s != HXQ_OK)
                return s;
        }
        at += n;
        left -= n;
    }
    if (r->seal && seclen) /* (the section is decrypted: read it into memory) */
        keep = 1;
    if (keep && seclen) {
        sec = (uint8_t *)hxq__alloc(&db->mem, seclen); /* none: read it again */
        if (!sec && r->seal)
            return HXQ_E_NOMEM;
    }
    s = crc_span(db, at, seclen, sec, &crc);
    if (s == HXQ_OK && r->seal) {
        if (sec) {
            hxq__aead_ct(&a, sec, seclen);
            hxq__chacha20_xor(db->cr.key, nonce, pos, sec, seclen);
        }
        s = crc_span(db, at + seclen, HXQ_SEAL, NULL, &crc);
        if (s == HXQ_OK)
            s = st_read(db, at + seclen + HXQ_NONCE_SIZE, tag, sizeof tag);
        if (s == HXQ_OK) {
            hxq__aead_tag(&a, want);
            if (!hxq__ct_eq(tag, want, sizeof tag))
                s = HXQ_E_CORRUPT;
        }
    }
    if (s == HXQ_OK && crc != r->crc)
        s = HXQ_E_CORRUPT;
    if (s == HXQ_OK && into && hxq__index_live_bytes(into) != hxq__get_u64(fixed + 24))
        s = HXQ_E_CORRUPT;
    if (s != HXQ_OK || !info) {
        if (sec)
            hxq__free(&db->mem, sec, seclen);
        return s;
    }
    {
        info->sec_bytes = sec;
        info->sec_off = at;
        info->sec_len = seclen;
        info->count = count;
        info->live = hxq__get_u64(fixed + 24);
        info->last_txn = hxq__get_u64(fixed + 32);
    }
    return HXQ_OK;
}

/* Where a checkpoint's bytes go: the handle's log, or a compaction's. */
typedef hxq_status (*ckpt_put_fn)(void *ctx, const void *buf, size_t n);

typedef struct ckpt_out
{
    hxq_db *db;
    ckpt_put_fn put;
    void *ctx;
    uint8_t *buf;  /* CKPT_CHUNK bytes */
    size_t n;
    uint32_t crc;
    int writing;   /* 0: only the CRC (and the tag) */
    hxq_status s;
    const crypt *cr; /* encrypted: under cr->key and nonce, from pos */
    uint8_t nonce[HXQ_NONCE_SIZE];
    uint64_t pos;
    hxq__aead aead;
} ckpt_out;

/* Bytes of the checkpoint's body (after its first 16) through o: encrypted
 * in place first, if it is; then CRC'd and MAC'd, or written. */
static void ckpt_body(ckpt_out *o, uint8_t *p, size_t n)
{
    if (o->s != HXQ_OK || !n)
        return;
    if (o->cr) {
        hxq__chacha20_xor(o->cr->key, o->nonce, o->pos, p, n);
        o->pos += n;
    }
    if (o->writing) {
        o->s = o->put(o->ctx, p, n);
        return;
    }
    o->crc = hxq__crc32c(o->crc, p, n);
    if (o->cr)
        hxq__aead_ct(&o->aead, p, n);
}

static void ckpt_entry(const hxq_ientry *e, void *ctx)
{
    ckpt_out *o = (ckpt_out *)ctx;
    uint8_t *p = o->buf + o->n;
    if (o->s != HXQ_OK)
        return;
    hxq__put_u64(p, e->hash);
    hxq__put_u64(p + 8, e->off);
    hxq__put_u16(p + 16, (uint16_t)e->klen);
    hxq__put_u32(p + 18, e->vlen);
    o->n += HXQ_CKPT_ENTRY;
    if (o->n == CKPT_CHUNK) {
        ckpt_body(o, o->buf, o->n);
        o->n = 0;
    }
}

/*
 * Write a checkpoint of ix as the record at `at` through put: the CRC
 * first (a pass over the entries), then the bytes (a second pass, in the
 * same order; `at` is where in st). Encrypted under cr (when on; cfg: the nonce's source), its
 * body after the first 16 bytes is sealed as a record's message is. *size:
 * the record's size. HXQ_E_TOO_LARGE if it would pass the value cap
 * (nothing written).
 */
static hxq_status ckpt_write(hxq_db *db, const hxq_index *ix, uint64_t at,
                             uint64_t last_txn, ckpt_put_fn put, void *ctx,
                             uint64_t *size, hxq__section_fn sfn, void *sctx,
                             const hxq_crypto *cfg, crypt *cr, const hxq_storage *st)
{
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE], fixed[HXQ_CKPT_FIXED], body[HXQ_CKPT_FIXED];
    uint8_t aad[AAD_MAX], tag[HXQ_TAG_SIZE], prev[HXQ_TAG_SIZE];
    uint64_t count = hxq__index_count(ix);
    uint64_t vlen = HXQ_CKPT_FIXED + count * HXQ_CKPT_ENTRY;
    const uint8_t *sec = NULL;
    size_t seclen = 0;
    int pass;
    ckpt_out o;

    if (vlen > HXQ_MAX_VALUE_CAP)
        return HXQ_E_TOO_LARGE;
    /* The documents layer's section, if the caller has one (the store's:
     * while one docs handle is attached, as two could disagree) and it
     * fits: else none, and a docs open reads all. */
    if (sfn) {
        hxq_status s = sfn(sctx, &sec, &seclen);
        if (s == HXQ_E_NOMEM)
            return s; /* reported: the caller decides */
        if (s != HXQ_OK || vlen + seclen > HXQ_MAX_VALUE_CAP)
            sec = NULL, seclen = 0;
        vlen += seclen;
    }
    memset(&o, 0, sizeof o);
    if (cr && cr->on) {
        hxq_status s = chain_before(st, cr, at, prev);
        if (s == HXQ_OK)
            s = next_nonce(cfg, cr, o.nonce);
        if (s != HXQ_OK)
            return s;
        o.cr = cr;
        vlen += HXQ_SEAL;
    }
    memset(hdr, 0, sizeof hdr);
    hdr[0] = HXQ_OP_CHECKPOINT;
    hxq__put_u32(hdr + 4, (uint32_t)vlen);
    memcpy(fixed, ckpt_magic, sizeof ckpt_magic);
    hxq__put_u64(fixed + 8, at);
    hxq__put_u64(fixed + 16, count);
    hxq__put_u64(fixed + 24, hxq__index_live_bytes(ix));
    hxq__put_u64(fixed + 32, last_txn);
    hxq__put_u32(fixed + 40, (uint32_t)seclen);

    o.db = db;
    o.put = put;
    o.ctx = ctx;
    o.buf = db->scratch;
    o.s = HXQ_OK;
    if (o.cr) {
        size_t n = seal_aad(cr, hdr, at, prev, fixed, HXQ_CKPT_PLAIN, aad);
        hxq__aead_init(&o.aead, cr->key, o.nonce, aad, n);
    }
    for (pass = 0; pass < 2 && o.s == HXQ_OK; pass++) { /* the CRC and tag; the bytes */
        size_t done;
        o.writing = pass;
        o.pos = 0;
        o.n = 0;
        if (pass == 0) {
            o.crc = hxq__crc32c(hxq__crc32c(0, hdr, 16), fixed, HXQ_CKPT_PLAIN);
        } else {
            o.s = put(ctx, hdr, sizeof hdr);
            if (o.s == HXQ_OK)
                o.s = put(ctx, fixed, HXQ_CKPT_PLAIN);
        }
        memcpy(body, fixed, sizeof body);
        ckpt_body(&o, body + HXQ_CKPT_PLAIN, HXQ_CKPT_FIXED - HXQ_CKPT_PLAIN);
        hxq__index_each(ix, ckpt_entry, &o);
        ckpt_body(&o, o.buf, o.n);
        for (done = 0; done < seclen && o.s == HXQ_OK;) { /* (through the buffer: it
                                                             may be encrypted) */
            size_t k = seclen - done < CKPT_CHUNK ? seclen - done : CKPT_CHUNK;
            memcpy(o.buf, sec + done, k);
            ckpt_body(&o, o.buf, k);
            done += k;
        }
        if (pass == 0) {
            if (o.cr) {
                hxq__aead_tag(&o.aead, tag);
                o.crc = hxq__crc32c(hxq__crc32c(o.crc, o.nonce, sizeof o.nonce), tag, sizeof tag);
            }
            hxq__put_u32(hdr + 16, o.crc);
        }
    }
    if (o.s == HXQ_OK && o.cr)
        o.s = put(ctx, o.nonce, sizeof o.nonce);
    if (o.s == HXQ_OK && o.cr)
        o.s = put(ctx, tag, sizeof tag);
    *size = HXQ_RECORD_HEADER_SIZE + vlen;
    if (o.s == HXQ_OK && o.cr)
        chain_set(cr, at + *size, tag);
    return o.s;
}

/*
 * Open from the checkpoint at c, which the last marker (ending at mend)
 * names: load it into the (empty) index, and set *from to where the scan
 * goes on. A checkpoint that is not one is damage to synced data.
 */
static hxq_status ckpt_open(hxq_db *db, uint64_t c, uint64_t mend, uint64_t *from)
{
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    ckpt_info info;
    hxq_status s;
    if (c < HXQ_HEADER_SIZE || c >= mend)
        return HXQ_E_CORRUPT;
    s = st_read(db, c, hdr, sizeof hdr);
    if (s == HXQ_OK)
        s = hxq__record_decode_enc(hdr, db->major, db->enc, db->opt.max_key_len,
                               db->opt.max_value_len, mend - c, &r);
    if (s == HXQ_OK)
        s = ckpt_read(db, c, &r, db->ix, 1, &info);
    if (s != HXQ_OK)
        return s;
    db->ckpt = c;
    db->ckpt_size = HXQ_RECORD_HEADER_SIZE + (uint64_t)r.vlen;
    db->ckpt_end = c + db->ckpt_size + msize(db);
    db->last_txn = info.last_txn;
    db->dirty = 0;
    notes_start(db); /* what follows it, for the documents layer */
    db->sec_off = info.sec_off;
    db->sec_len = info.sec_len;
    db->sec_bytes = info.sec_bytes; /* kept with the notes */
    *from = c + db->ckpt_size;
    return HXQ_OK;
}

/* ---- open: the rebuild scan, and recovery -------------------------------- */

/*
 * Index the record at `off` and set *next past it. HXQ_E_CORRUPT means the
 * record is damaged (malformed, cut short, a bad CRC or marker); recovery
 * then decides what that means. A record over this handle's limits whose
 * CRC fails is damage too (garbage can look like a huge record); with a
 * good CRC it is HXQ_E_TOO_LARGE.
 */
static hxq_status scan_record(hxq_db *db, uint64_t off, int apply,
                              uint64_t *next)
{
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    uint32_t crc;
    uint64_t kat = off + HXQ_RECORD_HEADER_SIZE;
    hxq_status s = read_header(db, off, hdr, &r);

    if (s == HXQ_E_TOO_LARGE) {
        crc = hxq__crc32c(0, hdr, 16);
        s = crc_span(db, kat, r.klen, NULL, &crc);
        if (s == HXQ_OK)
            s = crc_span(db, kat + r.klen, r.vlen, NULL, &crc);
        if (s != HXQ_OK)
            return s;
        return crc == r.crc ? HXQ_E_TOO_LARGE : HXQ_E_CORRUPT;
    }
    if (s != HXQ_OK)
        return s;

    if (r.op == HXQ_OP_COMMIT)
        return HXQ_E_CORRUPT; /* outside a transaction (scan_txn takes them) */
    if (r.op == HXQ_OP_SYNC) {
        uint8_t mark[HXQ_SYNC_MAX_SIZE];
        s = st_read(db, off, mark, msize(db));
        if (s == HXQ_OK)
            s = hxq__sync_check_m(mark, db->major, off, NULL);
        if (s == HXQ_OK)
            s = fixed_check(db, mark, msize(db), off);
        if (s != HXQ_OK)
            return s;
        db->dirty = 0;
        *next = off + msize(db);
        if (apply && *next > db->synced)
            db->synced = *next; /* on disk at open, or a writer's sync (refresh) */
        return HXQ_OK;
    }
    if (r.op == HXQ_OP_CHECKPOINT) { /* checked whole; the scan needs no more */
        s = ckpt_read(db, off, &r, NULL, 0, NULL);
        if (s != HXQ_OK)
            return s;
        *next = kat + r.vlen;
        if (apply) {
            db->ckpt = off;
            db->ckpt_size = HXQ_RECORD_HEADER_SIZE + (uint64_t)r.vlen;
            db->ckpt_end = *next + msize(db);
        }
        return HXQ_OK;
    }

    if (r.op == HXQ_OP_KEY) { /* checked at the open; the first record only */
        if (off != HXQ_HEADER_SIZE)
            return HXQ_E_CORRUPT;
        *next = off + HXQ_KEY_SIZE;
        return HXQ_OK;
    }
    s = rec_check(db, off, hdr, &r, db->keybuf);
    if (s != HXQ_OK)
        return s;
    *next = kat + r.klen + r.vlen;
    if (!apply) {
        if (db->counting && r.op == HXQ_OP_PUT)
            db->counted++;
        if (db->counting && db->keybuf[0] == 0)
            db->counted_notes++;
        return HXQ_OK;
    }

    if (db->notes_on && db->keybuf[0] == 0) {
        s = note(db, off, r.klen);
        if (s != HXQ_OK)
            return s;
    }
    if (r.op == HXQ_OP_PUT)
        s = hxq__index_put(db->ix, db->keybuf, r.klen, off, r.vlen);
    else {
        s = hxq__index_delete(db->ix, db->keybuf, r.klen);
        if (s == HXQ_NOT_FOUND)
            s = HXQ_OK; /* never written by hxql, but harmless */
    }
    if (s != HXQ_OK)
        return s;
    ord_follow(db, db->keybuf, r.klen, off, r.op != HXQ_OP_PUT); /* a refresh's */
    db->dirty = 1;
    return HXQ_OK;
}

/*
 * A record with a transaction id starts the transaction at `first`: check
 * its records up to its COMMIT, then apply them, and set *next past the
 * COMMIT. HXQ_E_CORRUPT, the transaction is unfinished: the log ends or is
 * damaged before its COMMIT, or something else comes first (a record of
 * another transaction or none, a marker, a COMMIT that is not its own).
 */
static hxq_status scan_txn(hxq_db *db, uint64_t first, uint64_t txn,
                           int apply, uint64_t *next)
{
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
    uint8_t commit[HXQ_COMMIT_MAX_SIZE];
    size_t csize = hxq__commit_size(db->major);
    hxq_record r;
    uint64_t off = first, n;
    hxq_status s;

    for (;;) {
        s = read_header(db, off, hdr, &r);
        if (s != HXQ_OK && s != HXQ_E_CORRUPT && s != HXQ_E_TOO_LARGE)
            return s; /* a read error: nothing about the log */
        if (s == HXQ_OK && r.op == HXQ_OP_COMMIT)
            break;
        if (s == HXQ_OK && (r.txn != txn || r.op == HXQ_OP_SYNC))
            return HXQ_E_CORRUPT;
        s = scan_record(db, off, 0, &off); /* also tells damage from too large */
        if (s != HXQ_OK)
            return s;
    }
    s = st_read(db, off, commit, csize);
    if (s == HXQ_OK)
        s = hxq__commit_check_m(commit, db->major, txn, first);
    if (s == HXQ_OK)
        s = fixed_check(db, commit, csize, off);
    if (s != HXQ_OK)
        return s;
    for (n = first; apply && n < off;) {
        s = scan_record(db, n, 1, &n);
        if (s != HXQ_OK)
            return s;
    }
    if (txn > db->last_txn)
        db->last_txn = txn;
    *next = off + csize;
    return HXQ_OK;
}

/* Is there a valid sync marker anywhere in [from, end)? A byte search:
 * markers name their own offset, so no record boundary is needed. Chunks
 * overlap by a marker's size less one, so every position is tried. */
static hxq_status find_marker(hxq_db *db, uint64_t from, int *found)
{
    static const uint8_t magic[8] = { 'H', 'X', 'Q', 'L', 'S', 'Y', 'N', 'C' };
    uint64_t c = from;
    *found = 0;
    size_t ms = msize(db);
    while (db->end - c >= ms) {
        uint64_t left = db->end - c;
        size_t n = left < SCRATCH ? (size_t)left : SCRATCH, i;
        hxq_status s = st_read(db, c, db->scratch, n);
        if (s != HXQ_OK)
            return s;
        for (i = 0; i + ms <= n; i++) {
            const uint8_t *p = db->scratch + i;
            if (p[0] == HXQ_OP_SYNC &&
                memcmp(p + HXQ_RECORD_HEADER_SIZE, magic, sizeof magic) == 0 &&
                hxq__sync_check_m(p, db->major, c + i, NULL) == HXQ_OK) {
                *found = 1;
                return HXQ_OK;
            }
        }
        c += n - (ms - 1);
    }
    return HXQ_OK;
}

/* Are [from, end) all zero bytes? */
static hxq_status all_zero(hxq_db *db, uint64_t from, int *zero)
{
    *zero = 1;
    while (from < db->end) {
        uint64_t left = db->end - from;
        size_t n = left < SCRATCH ? (size_t)left : SCRATCH, i;
        hxq_status s = st_read(db, from, db->scratch, n);
        if (s != HXQ_OK)
            return s;
        for (i = 0; i < n; i++)
            if (db->scratch[i]) {
                *zero = 0;
                return HXQ_OK;
            }
        from += n;
    }
    return HXQ_OK;
}

/*
 * Format 1.x has no markers, so only damage that is plainly a write cut
 * short counts as a torn tail: under a record header left, a record that
 * reaches or runs past the end (the last record), or nothing but zeros.
 */
static hxq_status torn_v1(hxq_db *db, uint64_t at, int *torn)
{
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    hxq_status s;
    *torn = 1;
    if (db->end - at < HXQ_RECORD_HEADER_SIZE)
        return HXQ_OK;
    s = st_read(db, at, hdr, sizeof hdr);
    if (s != HXQ_OK)
        return s;
    s = hxq__record_decode_enc(hdr, db->major, db->enc, HXQ_MAX_KEY_CAP, HXQ_MAX_VALUE_CAP,
                           (uint64_t)-1, &r);
    if (s == HXQ_OK && at + HXQ_RECORD_HEADER_SIZE + r.klen + r.vlen >= db->end)
        return HXQ_OK;
    return all_zero(db, at, torn);
}

/*
 * The record at `at` is damaged. If a valid marker follows it, synced data
 * was damaged: HXQ_E_CORRUPT, nothing changed. Otherwise everything from
 * `at` on was never synced: a writable handle cuts it off (and syncs), a
 * read-only one stops reading there.
 */
static hxq_status recover(hxq_db *db, uint64_t at)
{
    hxq_status s;
    int unsynced;
    if (db->major >= 2) {
        int found;
        s = find_marker(db, at, &found);
        unsynced = !found;
    } else {
        s = torn_v1(db, at, &unsynced);
    }
    if (s != HXQ_OK)
        return s;
    if (!unsynced)
        return HXQ_E_CORRUPT;
    if (!db->readonly) {
        if (db->st.truncate(db->st.ctx, at) != 0)
            return HXQ_E_IO;
        s = st_status(db->st.sync(db->st.ctx));
        if (s != HXQ_OK)
            return s;
    }
    db->recovered += db->end - at;
    db->end = at;
    return HXQ_OK;
}

/* *txn: the transaction id of the record at off: 0 for a single write, a
 * marker, a 1.x or 2.0 file (which ignore the field), or a header that is
 * damaged or too large (which scan_record then judges). A read error is
 * returned: it says nothing about the log. */
static hxq_status txn_at(hxq_db *db, uint64_t off, uint64_t *txn)
{
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    hxq_status s;
    *txn = 0;
    if (db->major < 3)
        return HXQ_OK;
    s = read_header(db, off, hdr, &r);
    if (s == HXQ_E_CORRUPT || s == HXQ_E_TOO_LARGE)
        return HXQ_OK;
    if (s == HXQ_OK && (r.op == HXQ_OP_PUT || r.op == HXQ_OP_DELETE))
        *txn = r.txn;
    return s;
}

/* Check (apply 0) or apply the records in [from, db->end). *at: where
 * the first that failed starts. */
static hxq_status scan_span(hxq_db *db, uint64_t from, int apply, uint64_t *at)
{
    uint64_t off = from;
    while (off < db->end) {
        uint64_t next = off, txn;
        hxq_status s = txn_at(db, off, &txn);
        if (s == HXQ_OK)
            s = txn ? scan_txn(db, off, txn, apply, &next)
                    : scan_record(db, off, apply, &next);
        if (s != HXQ_OK) {
            *at = off;
            return s;
        }
        off = next;
    }
    return HXQ_OK;
}

static hxq_status rebuild(hxq_db *db, uint64_t from)
{
    uint64_t at = 0;
    hxq_status s = scan_span(db, from, 1, &at);
    return s == HXQ_E_CORRUPT ? recover(db, at) : s;
}

/*
 * The end of the last valid sync marker in [from, to), searched for from
 * the end back (a marker names its own offset, so no record boundary is
 * needed); 0 if there is none. HXQ_E_CORRUPT for one whose tag is wrong
 * (13.0, its CRC right: no torn write makes one).
 */
static hxq_status last_marker(hxq_db *db, uint64_t from, uint64_t to,
                              uint64_t *end, uint64_t *ckpt)
{
    uint64_t hi = to;
    size_t ms = msize(db);
    *end = 0;
    *ckpt = 0;
    while (hi >= from && hi - from >= ms) {
        uint64_t lo = hi - from > SCRATCH ? hi - SCRATCH : from;
        size_t n = (size_t)(hi - lo), i = n - ms + 1;
        hxq_status s = st_read(db, lo, db->scratch, n);
        if (s != HXQ_OK)
            return s;
        while (i-- > 0) {
            const uint8_t *p = db->scratch + i;
            if (p[0] == HXQ_OP_SYNC &&
                hxq__sync_check_m(p, db->major, lo + i, ckpt) == HXQ_OK) {
                s = fixed_check(db, p, ms, lo + i);
                if (s != HXQ_OK)
                    return s;
                *end = lo + i + ms;
                return HXQ_OK;
            }
        }
        if (lo == from)
            break;
        hi = lo + ms - 1; /* overlap: every position is tried */
    }
    return HXQ_OK;
}

#define SEEN_TRIES 8

/*
 * Where a shared reader's view can end: past the newest valid marker at
 * or after `from` (*end 0 if there is none). The storage's size is asked
 * again first. A writer may cut back its unsynced tail (a rollback)
 * while this reads it, and a read there then comes up short: so a failed
 * read is tried again, with the new size, a few times.
 */
static hxq_status visible_end(hxq_db *db, uint64_t from, uint64_t *end,
                              uint64_t *ckpt)
{
    hxq_status s = HXQ_E_IO;
    int tries;
    for (tries = 0; tries < SEEN_TRIES; tries++) {
        uint64_t size;
        s = st_status(db->st.size(db->st.ctx, &size));
        if (s != HXQ_OK)
            return s;
        s = last_marker(db, from, size, end, ckpt);
        if (s != HXQ_E_IO)
            return s;
    }
    return s;
}

/*
 * A storage of at most a header's size whose bytes are all either the new
 * header's or zero: a database whose creation never finished (a crash
 * between appending its header and syncing it). It holds no data, so a
 * writable open starts it again; *blank tells. A complete, valid header is
 * not blank.
 */
/* The format a new database, or a compaction's copy of db, is written as,
 * encrypted or not: 13.0 encrypted; else the oldest with what it uses. 12.0
 * for a copy of a 12.0 database, or of a 13.0 one (decrypted); 10.0 with
 * compound indexes, or for a copy of a 10.0 one (or an 11.0 one, decrypted); 9.0 for a copy of a 9.0 one; 8.0 with a clock (keys
 * and documents may expire), or for a copy of an 8.0 one; 7.0 with saved
 * indexes; 6.0 for a copy of a 6.0 one; 5.0 when values are compressed
 * (compress_min; else every value is written plain); else 4.1. Then at
 * least hxq_options.format. */
static uint16_t new_major(const hxq_db *db, int enc)
{
    uint16_t m = db->major, want = (uint16_t)db->opt.format;
    if (m >= HXQ_FORMAT_EXPR_IX)
        m = HXQ_FORMAT_EXPR_IX; /* (12.0 is 10.0 and more) */
    else if ((db->opt.flags & HXQ_OPEN_COMPOUND_INDEXES) || m >= HXQ_FORMAT_MULTIKEY)
        m = HXQ_FORMAT_MULTIKEY; /* (10.0 is 9.0 and more) */
    else if (m >= HXQ_FORMAT_INDEXES)
        m = HXQ_FORMAT_INDEXES; /* (9.0 is 8.0 and more) */
    else if (db->opt.clock || m >= HXQ_FORMAT_DOC_EXPIRY)
        m = HXQ_FORMAT_DOC_EXPIRY; /* (8.0 is 7.0 and more) */
    else if ((db->opt.flags & HXQ_OPEN_SAVE_INDEXES) || m >= HXQ_FORMAT_SAVED_IX)
        m = HXQ_FORMAT_SAVED_IX; /* (7.0 is 6.0 and more) */
    else if (m >= HXQ_FORMAT_EXPIRY)
        m = HXQ_FORMAT_EXPIRY;
    else
        m = db->opt.compress_min ? HXQ_FORMAT_COMPRESSED : HXQ_FORMAT_MAJOR;
    if (want == HXQ_FORMAT_ENCRYPTED && !enc)
        want = HXQ_FORMAT_MULTIKEY; /* (a compaction that decrypts) */
    if (want == HXQ_FORMAT_CHAINED && !enc)
        want = HXQ_FORMAT_EXPR_IX;
    if (enc)
        return HXQ_FORMAT_CHAINED; /* (12.0 and more) */
    if (m < want)
        m = want;
    return m;
}

static hxq_status append_marker(hxq_db *db);

/* A new encrypted database: its header, the KEY record of a new salt, a
 * marker, and a sync (so the KEY record is never an unsynced tail). */
static hxq_status start_encrypted(hxq_db *db)
{
    uint8_t buf[HXQ_HEADER_SIZE + HXQ_KEY_SIZE];
    hxq_status s = crypt_new(&db->cfg, &db->cr, db->major);
    if (s != HXQ_OK)
        return s;
    db->enc = 1;
    hxq__header_encode_enc(buf, db->major, db->epoch, 1);
    key_record(&db->cr, buf, buf + HXQ_HEADER_SIZE);
    s = st_append(db, buf, sizeof buf);
    if (s == HXQ_OK) {
        db->dirty = 1;
        s = append_marker(db);
    }
    if (s == HXQ_OK)
        s = st_status(db->st.sync(db->st.ctx));
    return s;
}

/*
 * An encrypted database's KEY record (at offset 32): its salt, and the
 * check only the right master key gives. HXQ_E_KEY with no key or the
 * wrong one. A KEY record that is damaged, or not there, before any
 * marker is a creation cut short: a writer starts the database again (it
 * held nothing), a reader sees it empty; after a marker, damage.
 */
static hxq_status key_check(hxq_db *db)
{
    uint8_t rec[HXQ_KEY_SIZE], want[HXQ_KEY_SIZE], fhdr[HXQ_HEADER_SIZE];
    hxq_record r;
    hxq_status s;
    if (!db->has_cfg)
        return HXQ_E_KEY;
    s = db->end >= HXQ_HEADER_SIZE + HXQ_KEY_SIZE ? st_read(db, HXQ_HEADER_SIZE, rec, sizeof rec)
                                                  : HXQ_E_CORRUPT;
    if (s == HXQ_OK)
        s = hxq__record_decode_enc(rec, db->major, db->enc, HXQ_MAX_KEY_CAP, HXQ_MAX_VALUE_CAP,
                               db->end - HXQ_HEADER_SIZE, &r);
    if (s == HXQ_OK && (r.op != HXQ_OP_KEY ||
                        hxq__crc32c(hxq__crc32c(0, rec, 16), rec + HXQ_RECORD_HEADER_SIZE,
                                    HXQ_KEY_VALUE_SIZE) != r.crc ||
                        memcmp(rec + HXQ_RECORD_HEADER_SIZE, key_magic, sizeof key_magic) != 0))
        s = HXQ_E_CORRUPT;
    if (s == HXQ_E_CORRUPT) {
        uint64_t mend = 0, ck = 0;
        hxq_status m = last_marker(db, HXQ_HEADER_SIZE, db->end, &mend, &ck);
        if (m != HXQ_OK)
            return m;
        if (mend)
            return HXQ_E_CORRUPT; /* synced data without its key */
        if (db->readonly) {
            db->end = HXQ_HEADER_SIZE; /* (nothing was synced: empty) */
            return HXQ_OK;
        }
        if (db->st.truncate(db->st.ctx, 0) != 0)
            return HXQ_E_IO;
        db->recovered = db->end;
        db->end = 0;
        db->gen++;
        return start_encrypted(db);
    }
    if (s != HXQ_OK)
        return s;
    s = st_read(db, 0, fhdr, sizeof fhdr);
    if (s != HXQ_OK)
        return s;
    crypt_from(&db->cr, db->cfg.key, rec + HXQ_RECORD_HEADER_SIZE + 8, db->major);
    key_record(&db->cr, fhdr, want);
    if (!hxq__ct_eq(want, rec, sizeof rec)) {
        hxq__wipe(&db->cr, sizeof db->cr);
        return HXQ_E_KEY;
    }
    return HXQ_OK;
}

static hxq_status blank_header(hxq_db *db, int *blank)
{
    uint8_t got[HXQ_HEADER_SIZE], want[HXQ_HEADER_SIZE];
    size_t n = (size_t)db->end, i;
    hxq_status s = st_read(db, 0, got, n);
    *blank = 0;
    if (s != HXQ_OK)
        return s;
    hxq__header_encode_enc(want, new_major(db, db->has_cfg), 0, db->has_cfg);
    if (n == HXQ_HEADER_SIZE && memcmp(got, want, n) == 0)
        return HXQ_OK;
    for (i = 0; i < n; i++)
        if (got[i] != want[i] && got[i] != 0)
            return HXQ_OK;
    *blank = 1;
    return HXQ_OK;
}

static hxq_status open_storage(const char *path, const hxq_options *o,
                               hxq_storage *st, int *owned, int *kind)
{
    *owned = 1;
    *kind = (o->flags & HXQ_OPEN_RAM) ? ST_RAM : ST_FILE;
    if (o->storage) {
        *kind = ST_CUSTOM;
        *st = *o->storage;
        *owned = 0; /* the caller's until open succeeds */
        if (!st->read || !st->append || !st->size || !st->sync ||
            !st->truncate || !st->close)
            return HXQ_E_INVALID;
        return HXQ_OK;
    }
    if (o->flags & HXQ_OPEN_RAM)
        return hxq_storage_ram(o->alloc, st);
    if (!path)
        return HXQ_E_INVALID;
    return hxq_storage_file(path,
                            (o->flags & (HXQ_OPEN_CREATE | HXQ_OPEN_READONLY |
                                         HXQ_OPEN_NOLOCK)) |
                                ((o->flags & HXQ_OPEN_SHARED) ? HXQ_OPEN_NOLOCK : 0),
                            o->alloc, st);
}

static void db_free(hxq_db *db)
{
    hxq_mem mem = db->mem;
    hxq__wipe(&db->cfg, sizeof db->cfg); /* (keys) */
    hxq__wipe(&db->next_cfg, sizeof db->next_cfg);
    hxq__wipe(&db->cr, sizeof db->cr);
    hxq__wipe(db->nonce, sizeof db->nonce);
    hxq__ord_free(db->ord);
    hxq__free(&mem, db->lz, HXQ_LZ_TABLE * sizeof *db->lz);
    if (db->ix) {
        hxq__index_free(db->ix);
        hxq__free(&mem, db->ix, sizeof *db->ix);
    }
    hxq__free(&mem, db->keybuf, db->opt.max_key_len);
    hxq__free(&mem, db->purge_key, db->opt.max_key_len);
    hxq__free(&mem, db->scratch, SCRATCH);
    hxq__free(&mem, db->undo, db->undo_cap * sizeof *db->undo);
    hxq__free(&mem, db->notes, db->notes_cap * sizeof *db->notes);
    if (db->sec_bytes)
        hxq__free(&mem, db->sec_bytes, db->sec_len);
    hxq__free(&mem, db, sizeof *db);
}

hxq_status hxq_open(const char *path, const hxq_options *o, hxq_db **out)
{
    hxq_options defaults, opt;
    hxq_mem mem;
    hxq_db *db;
    hxq_status s;
    int owned;
    uint64_t from = HXQ_HEADER_SIZE, mend = 0, ck = 0;

    if (!out)
        return HXQ_E_INVALID;
    *out = NULL;
    if (!o) {
        hxq_options_init(&defaults);
        o = &defaults;
    }
    s = hxq_options_resolve(o, &opt);
    if (s == HXQ_OK)
        s = hxq__mem_init(&mem, opt.alloc);
    if (s != HXQ_OK)
        return s;

    db = (hxq_db *)hxq__alloc(&mem, sizeof *db);
    if (!db)
        return HXQ_E_NOMEM;
    memset(db, 0, sizeof *db);
    db->mem = mem;
    db->opt = opt;
    db->opt.alloc = NULL;   /* copied into mem; the caller's need not live on */
    db->opt.storage = NULL;
    db->readonly = (opt.flags & HXQ_OPEN_READONLY) != 0;
    if (opt.crypto) { /* copied: the caller's need not live on */
        db->cfg = *opt.crypto;
        db->has_cfg = 1;
        db->opt.crypto = NULL;
    }
    db->ckpt_min = opt.checkpoint_bytes ? opt.checkpoint_bytes : CKPT_DEFAULT_BYTES;
    db->ckpt_end = HXQ_HEADER_SIZE;
    db->shared = (opt.flags & HXQ_OPEN_SHARED) != 0;

    db->keybuf = (uint8_t *)hxq__alloc(&db->mem, opt.max_key_len);
    db->scratch = (uint8_t *)hxq__alloc(&db->mem, SCRATCH);
    if (opt.compress_min && !(opt.flags & HXQ_OPEN_READONLY)) {
        db->lz = (uint32_t *)hxq__alloc_array(&db->mem, HXQ_LZ_TABLE, sizeof *db->lz);
        if (!db->lz) {
            db_free(db);
            return HXQ_E_NOMEM;
        }
        memset(db->lz, 0, HXQ_LZ_TABLE * sizeof *db->lz);
    }
    db->ix = (hxq_index *)hxq__alloc(&db->mem, sizeof *db->ix);
    if (db->ix)
        memset(db->ix, 0, sizeof *db->ix);
    if (!db->keybuf || !db->scratch || !db->ix) {
        db_free(db);
        return HXQ_E_NOMEM;
    }

    s = open_storage(path, &opt, &db->st, &owned, &db->kind);
    if (s != HXQ_OK) {
        db_free(db);
        return s;
    }
    s = st_status(db->st.size(db->st.ctx, &db->end));

    if (s == HXQ_OK && db->end > 0 && db->end <= HXQ_HEADER_SIZE) {
        int blank;
        s = blank_header(db, &blank);
        if (s == HXQ_OK && blank) {
            if (db->readonly)
                s = HXQ_E_CORRUPT; /* as an empty storage is */
            else if (db->st.truncate(db->st.ctx, 0) != 0)
                s = HXQ_E_IO;
            else {
                db->recovered = db->end;
                db->end = 0;
            }
        }
    }

    if (s == HXQ_OK && db->end == 0) {
        uint8_t hdr[HXQ_HEADER_SIZE];
        db->major = new_major(db, db->has_cfg);
        if (db->readonly)
            s = HXQ_E_CORRUPT;
        else if (db->has_cfg) /* the header, the KEY record, a marker: synced */
            s = start_encrypted(db);
        else {
            hxq__header_encode_enc(hdr, db->major, 0, 0);
            s = st_append(db, hdr, sizeof hdr);
            if (s == HXQ_OK)
                s = st_status(db->st.sync(db->st.ctx));
        }
    } else if (s == HXQ_OK) {
        uint8_t hdr[HXQ_HEADER_SIZE];
        hxq_header h;
        if (db->end < HXQ_HEADER_SIZE)
            s = HXQ_E_CORRUPT;
        else
            s = st_read(db, 0, hdr, sizeof hdr);
        if (s == HXQ_OK)
            s = hxq__header_decode(hdr, &h);
        if (s == HXQ_OK) {
            db->major = h.major;
            db->epoch = h.epoch;
            db->enc = h.enc;
        }
        if (s == HXQ_OK && db->enc)
            s = key_check(db); /* the key, before anything is read */
        else if (s == HXQ_OK && db->has_cfg)
            s = HXQ_E_KEY; /* a key for a database that is not encrypted */
        if (s == HXQ_OK && db->shared && db->major < 2)
            s = HXQ_E_FORMAT; /* no markers to stop at */
        if (s == HXQ_OK && db->shared) { /* see up to the last marker */
            s = visible_end(db, HXQ_HEADER_SIZE, &mend, &ck);
            if (s == HXQ_OK)
                db->end = mend ? mend : HXQ_HEADER_SIZE;
        } else if (s == HXQ_OK && db->major >= 4 && !(opt.flags & HXQ_OPEN_CHECK_ALL)) {
            s = last_marker(db, HXQ_HEADER_SIZE, db->end, &mend, &ck);
        }
    }

    if (s == HXQ_OK) {
        s = hxq__index_init(db->ix, &db->mem, opt.initial_buckets, NULL,
                            key_read, db);
        db->ix->check = entry_check;
    }
    /* From the checkpoint the last marker names, if there is one: the
     * records before it are not read (every read still checks its record). */
    if (s == HXQ_OK && ck && !(opt.flags & HXQ_OPEN_CHECK_ALL))
        s = ckpt_open(db, ck, mend, &from);
    db->synced = mend > HXQ_HEADER_SIZE ? mend : HXQ_HEADER_SIZE; /* and markers after */
    if (s == HXQ_OK)
        s = rebuild(db, from);
    if (s == HXQ_OK && !db->dirty && db->major >= 2)
        db->synced = db->end; /* it ends with a marker (or nothing was written) */
    db->notes_on = 0;
    if (s == HXQ_OK && (opt.flags & HXQ_OPEN_ORDERED))
        s = ord_build(db);

    if (s != HXQ_OK) {
        if (owned)
            db->st.close(db->st.ctx);
        db_free(db);
        return s;
    }
    /* A compaction a crash interrupted left its temp file: the database is
     * the old one, intact. Holding the lock, nothing else is compacting. */
    if (db->kind == ST_FILE)
        hxq__file_remove_leftover(&db->st);
    *out = db;
    return HXQ_OK;
}

/* ---- markers and syncs ------------------------------------------------------- */

/* Append a sync marker (format 2 only), rolled back on failure. */
static hxq_status append_marker(hxq_db *db)
{
    uint8_t mark[HXQ_SYNC_MAX_SIZE];
    uint64_t at = db->end;
    hxq_status s;
    if (db->major < 2)
        return HXQ_OK;
    hxq__sync_encode_m(mark, db->major, at, db->ckpt);
    s = fixed_seal(&db->cfg, &db->cr, &db->st, mark, msize(db), at);
    if (s == HXQ_OK)
        s = st_append(db, mark, msize(db));
    if (s != HXQ_OK) {
        roll_back(db, at);
        return s;
    }
    chain_set(&db->cr, db->end, mark + msize(db) - HXQ_TAG_SIZE);
    db->dirty = 0;
    return HXQ_OK;
}

/* The storage's sync. A failure fails the handle: after a failed fsync
 * what reached the medium is unknown, and a retry can falsely succeed. */
static hxq_status storage_sync(hxq_db *db)
{
    hxq_status s = st_status(db->st.sync(db->st.ctx));
    if (s != HXQ_OK)
        db->failed = 1;
    else if (!db->dirty && db->major >= 2)
        db->synced = db->end; /* the log ends with a marker, now on the medium */
    return s;
}

static hxq_status db_put(void *ctx, const void *buf, size_t n)
{
    return st_append((hxq_db *)ctx, buf, n);
}

/* A checkpoint of the index at the log's end, its marker, and a sync. If
 * the checkpoint or its marker cannot be appended, nothing is left of it. */
static hxq_status ckpt_now(hxq_db *db)
{
    uint64_t at = db->end, size, prev = db->ckpt;
    hxq_status s = ckpt_write(db, db->ix, at, db->last_txn, db_put, db, &size,
                              db->docs == 1 ? db->section : NULL, db->section_ctx, &db->cfg,
                              &db->cr, &db->st);
    if (s != HXQ_OK) {
        roll_back(db, at);
        return s;
    }
    db->ckpt = at; /* the marker names it */
    s = append_marker(db);
    if (s != HXQ_OK) {
        db->ckpt = prev;
        roll_back(db, at);
        return s;
    }
    db->ckpt_size = size;
    db->ckpt_end = db->end;
    return storage_sync(db);
}

/* Has the log grown enough since the last checkpoint for a new one? At
 * least checkpoint_bytes, and twice the last one's size: checkpoints are
 * then at most about a third of what is written. */
static int ckpt_due(const hxq_db *db)
{
    uint64_t grown = db->end - db->ckpt_end;
    return db->major >= 4 && !db->txn && !db->readonly &&
           db->ckpt_min != HXQ_CHECKPOINT_NEVER && grown >= db->ckpt_min &&
           grown >= 2 * db->ckpt_size;
}

hxq_status hxq_checkpoint(hxq_db *db)
{
    if (!db)
        return HXQ_E_INVALID;
    if (db->failed)
        return HXQ_E_IO;
    if (db->readonly)
        return HXQ_E_READONLY;
    if (db->txn || db->iters)
        return HXQ_E_BUSY;
    if (db->major < 4)
        return HXQ_E_FORMAT;
    return ckpt_now(db);
}

/* A marker if anything was written since the last one, then a sync; or,
 * when one is due, a checkpoint with its marker (if that cannot be
 * appended, the plain marker still is). */
static hxq_status sync_now(hxq_db *db)
{
    if (ckpt_due(db)) {
        hxq_status s = ckpt_now(db);
        if (s == HXQ_OK || db->failed)
            return s;
    }
    if (db->dirty) {
        hxq_status s = append_marker(db);
        if (s != HXQ_OK)
            return s;
    }
    return storage_sync(db);
}

static void cp_abort(hxq_db *db);

hxq_status hxq_close(hxq_db *db)
{
    hxq_status s = HXQ_OK;
    if (!db)
        return HXQ_OK;
    if (db->iters || db->docs || db->feeds || db->nsnaps || db->nss)
        return HXQ_E_BUSY; /* they hold pointers into the handle */
    if (db->txn)
        s = hxq__rollback_raw(db);
    cp_abort(db); /* a compaction in progress goes */
    if (!db->readonly && !db->failed)
        s = sync_now(db);
    db->st.close(db->st.ctx);
    db_free(db);
    return s;
}

/* An index update failed after its record was appended: drop the record.
 * An index left broken by a read error mid-insert fails the handle. */
static void undo(hxq_db *db, uint64_t off)
{
    roll_back(db, off);
    if (db->ix->broken)
        db->failed = 1;
}

/* ---- writes ----------------------------------------------------------------- */

static hxq_status check_key(hxq_db *db, const void *key, uint32_t klen)
{
    if (!db || !key || klen == 0)
        return HXQ_E_INVALID;
    if (db->failed)
        return HXQ_E_IO;
    if (klen > db->opt.max_key_len)
        return HXQ_E_TOO_LARGE;
    return HXQ_OK;
}

/* Append header + key + value as one record; rolled back on failure. */
/* A record whose stored value is pre[0..prelen) then val[0..vlen). */
static hxq_status append_record_pre(hxq_db *db, uint8_t op, uint8_t flags, const void *key,
                                    uint32_t klen, const void *pre, uint32_t prelen,
                                    const void *val, uint32_t vlen, uint64_t *off)
{
    hxq_status s;
    *off = db->end;
    s = write_record(&db->cfg, &db->cr, &db->st, db_put, db, db->end, op, flags, db->txn, key, klen, pre,
                     prelen, val, vlen);
    if (s != HXQ_OK)
        roll_back(db, *off);
    return s;
}

static hxq_status append_record(hxq_db *db, uint8_t op, uint8_t flags, const void *key,
                                uint32_t klen, const void *val, uint32_t vlen,
                                uint64_t *off)
{
    return append_record_pre(db, op, flags, key, klen, NULL, 0, val, vlen, off);
}

/*
 * A record was appended at `off`. With HXQ_OPEN_SYNC_WRITES, make it
 * durable now: a marker and a sync. If the marker cannot be appended the
 * record goes too; a failed sync fails the handle (the write may or may
 * not survive). Without the flag, the record waits for the next sync.
 */
static hxq_status commit_record(hxq_db *db, uint64_t off)
{
    hxq_status s;
    int was_dirty = db->dirty;
    db->dirty = 1;
    if (!(db->opt.flags & HXQ_OPEN_SYNC_WRITES) || db->txn)
        return HXQ_OK; /* a transaction syncs at its commit */
    s = append_marker(db);
    if (s != HXQ_OK) {
        roll_back(db, off);
        db->dirty = was_dirty;
        return s;
    }
    return storage_sync(db);
}

/* ---- transactions ------------------------------------------------------------ */

/* Inside a transaction, before a write of key: make room for its undo
 * entry and note what the key holds now (nothing changes on failure). */
static hxq_status undo_prepare(hxq_db *db, const void *key, uint32_t klen,
                               undo_entry *u)
{
    hxq_status s;
    if (!db->txn)
        return HXQ_OK;
    if (db->nundo == db->undo_cap) {
        size_t cap = db->undo_cap ? db->undo_cap * 2 : 16;
        undo_entry *p;
        if (cap > (size_t)-1 / sizeof *p)
            return HXQ_E_NOMEM;
        p = (undo_entry *)hxq__realloc(&db->mem, db->undo,
                                       db->undo_cap * sizeof *p, cap * sizeof *p);
        if (!p)
            return HXQ_E_NOMEM;
        db->undo = p;
        db->undo_cap = cap;
    }
    u->klen = klen;
    u->old_vlen = 0;
    s = hxq__index_get(db->ix, key, klen, &u->old_off, &u->old_vlen);
    if (s == HXQ_NOT_FOUND) {
        u->old_off = NO_OFF;
        s = HXQ_OK;
    }
    return s;
}

/* The write's record is at rec and the index has it: keep its entry. */
static void undo_push(hxq_db *db, undo_entry *u, uint64_t rec)
{
    if (!db->txn)
        return;
    u->rec = rec;
    db->undo[db->nundo++] = *u;
}

static void txn_end(hxq_db *db)
{
    hxq__free(&db->mem, db->undo, db->undo_cap * sizeof *db->undo);
    db->undo = NULL;
    db->nundo = db->undo_cap = 0;
    db->txn = 0;
    db->txn_docs = 0;
    db->txn_err = HXQ_OK;
}

/* docs: the documents layer begins it (and a docs handle may be
 * attached); else a docs handle must not be, as a rollback would leave
 * its state stale. */
static hxq_status begin(hxq_db *db, int docs)
{
    if (!db)
        return HXQ_E_INVALID;
    if (db->failed)
        return HXQ_E_IO;
    if (db->readonly)
        return HXQ_E_READONLY;
    if (db->txn || (db->docs && !docs))
        return HXQ_E_BUSY;
    if (db->major < 3)
        return HXQ_E_FORMAT;
    if (db->last_txn == UINT64_MAX)
        return HXQ_E_TOO_LARGE; /* never in practice */
    db->txn = ++db->last_txn;
    db->txn_start = db->end;
    db->txn_dirty = db->dirty;
    db->txn_docs = docs;
    return HXQ_OK;
}

hxq_status hxq_begin(hxq_db *db)
{
    return begin(db, 0);
}

hxq_status hxq__begin_raw(hxq_db *db)
{
    return begin(db, 1);
}

static hxq_status txn_check(hxq_db *db, int docs)
{
    if (!db)
        return HXQ_E_INVALID;
    if (!db->txn)
        return HXQ_E_INVALID;
    if (db->iters || db->txn_docs != docs)
        return HXQ_E_BUSY; /* a documents transaction ends through the layer */
    return HXQ_OK;
}

hxq_status hxq_commit(hxq_db *db)
{
    hxq_status s = txn_check(db, 0);
    return s == HXQ_OK ? hxq__commit_raw(db) : s;
}

hxq_status hxq_rollback(hxq_db *db)
{
    hxq_status s = txn_check(db, 0);
    return s == HXQ_OK ? hxq__rollback_raw(db) : s;
}

hxq_status hxq__commit_raw(hxq_db *db)
{
    uint8_t rec[HXQ_COMMIT_MAX_SIZE];
    size_t size;
    uint64_t at;
    int was_dirty;
    hxq_status s = txn_check(db, db ? db->txn_docs : 0);
    if (s != HXQ_OK)
        return s;
    if (db->failed)
        return HXQ_E_IO;
    if (db->txn_err != HXQ_OK)
        return db->txn_err;
    if (db->end == db->txn_start) { /* nothing written */
        txn_end(db);
        return HXQ_OK;
    }
    at = db->end;
    size = hxq__commit_size(db->major);
    hxq__commit_encode_m(rec, db->major, db->txn, db->txn_start);
    s = fixed_seal(&db->cfg, &db->cr, &db->st, rec, size, at);
    if (s == HXQ_OK)
        s = st_append(db, rec, size);
    if (s != HXQ_OK) {
        roll_back(db, at);
        return s;
    }
    chain_set(&db->cr, db->end, rec + size - HXQ_TAG_SIZE);
    was_dirty = db->dirty;
    db->dirty = 1;
    if (db->opt.flags & HXQ_OPEN_SYNC_WRITES) {
        s = append_marker(db);
        if (s != HXQ_OK) {
            roll_back(db, at);
            db->dirty = was_dirty;
            return s;
        }
        txn_end(db);
        return storage_sync(db);
    }
    txn_end(db);
    return HXQ_OK;
}

hxq_status hxq__rollback_raw(hxq_db *db)
{
    hxq_status s = txn_check(db, db ? db->txn_docs : 0);
    size_t i;
    if (s != HXQ_OK)
        return s;
    /* Newest first, so each key ends up as it was before its first write.
     * The records are still in the log, for their keys and for the index's
     * comparisons; every entry put back had a slot during the transaction
     * and the index never shrinks, so no memory is needed. */
    for (i = db->nundo; i-- > 0 && !db->failed;) {
        const undo_entry *u = &db->undo[i];
        s = key_read(db, u->rec, 0, db->keybuf, u->klen);
        if (s == HXQ_OK)
            s = u->old_off == NO_OFF
                    ? hxq__index_delete(db->ix, db->keybuf, u->klen)
                    : hxq__index_put(db->ix, db->keybuf, u->klen, u->old_off,
                                     u->old_vlen);
        if (s != HXQ_OK)
            db->failed = 1;
        else /* each state it passes through had its nodes: no memory */
            ord_follow(db, db->keybuf, u->klen, u->old_off, u->old_off == NO_OFF);
    }
    if (!db->failed) {
        roll_back(db, db->txn_start);
        db->dirty = db->txn_dirty;
    }
    txn_end(db);
    return db->failed ? HXQ_E_IO : HXQ_OK;
}

/* Keys that start with byte 00 are hxql's own (the documents layer's): the
 * public writes refuse them; the layer writes them through hxq__*_raw. */
static int reserved(const void *key, uint32_t klen)
{
    return key && klen > 0 && ((const uint8_t *)key)[0] == 0;
}

/* A document's key (00 'd' ...; a namespace's is 00 'n' ...). */
static int is_doc_key(const uint8_t *key, uint32_t klen)
{
    return klen >= 2 && key[0] == 0 && key[1] == 'd';
}

hxq_status hxq_put(hxq_db *db, const void *key, uint32_t klen,
                   const void *val, uint32_t vlen)
{
    hxq_status s;
    if (reserved(key, klen))
        return HXQ_E_INVALID;
    s = hxq__put_raw(db, key, klen, val, vlen);
    if (s == HXQ_OK)
        hxq__db_auto_purge(db);
    return s;
}

hxq_status hxq_put_expiring(hxq_db *db, const void *key, uint32_t klen, const void *val,
                            uint32_t vlen, uint64_t expires)
{
    hxq_status s;
    if (reserved(key, klen))
        return HXQ_E_INVALID;
    s = hxq__put_raw_exp(db, key, klen, val, vlen, expires);
    if (s == HXQ_OK)
        hxq__db_auto_purge(db);
    return s;
}

hxq_status hxq_delete(hxq_db *db, const void *key, uint32_t klen)
{
    hxq_status s;
    if (reserved(key, klen))
        return HXQ_E_INVALID;
    s = hxq__delete_raw(db, key, klen);
    if (s == HXQ_OK)
        hxq__db_auto_purge(db);
    return s;
}

static hxq_status step(hxq_db *db, uint64_t budget, int *done);
static hxq_status hide_expired(hxq_db *db, uint64_t off,
                               const uint8_t hdr[HXQ_RECORD_HEADER_SIZE], const hxq_record *r);
static hxq_status snaps_before_write(hxq_db *db, const void *key, uint32_t klen);
static uint64_t snaps_bytes(const hxq_db *db);

/* hxq_options.purge_step_bytes: may a purge step run after a write? */
static int auto_purge_ok(const hxq_db *db)
{
    return db->opt.purge_step_bytes && db->opt.clock && !db->txn && !db->iters &&
           !db->failed && !db->readonly;
}

/* With a docs handle attached, a write's purge step is the documents
 * layer's (hxq_docs_purge_step), run after the whole write, never inside
 * one of the layer's own. */
void hxq__db_auto_purge(hxq_db *db)
{
    if (db->docs && db->purge_hook && !db->purging && auto_purge_ok(db))
        db->purge_hook(db->purge_ctx, db->opt.purge_step_bytes);
}

void hxq__db_set_purge(hxq_db *db, hxq__purge_hook hook, void *ctx)
{
    db->purge_hook = hook;
    db->purge_ctx = ctx;
}

void hxq__db_unset_purge(hxq_db *db, void *ctx)
{
    if (db->purge_ctx == ctx) {
        db->purge_hook = NULL;
        db->purge_ctx = NULL;
    }
}

/* hxq_options.compact_step_bytes: a step after a write, when one can run. */
static void auto_step(hxq_db *db)
{
    int done;
    if (db->purging)
        return; /* a purge's own deletes: nothing moves under it */
    if (!db->docs && auto_purge_ok(db)) /* (with documents: hxq__db_auto_purge) */
        hxq_purge_step(db, db->opt.purge_step_bytes, NULL, NULL); /* (failures: hxql.h) */
    if (!db->cp.on || !db->opt.compact_step_bytes || db->txn || db->iters || db->feeds ||
        db->docs || db->failed || db->nsnaps)
        return;
    step(db, db->opt.compact_step_bytes, &done); /* (its failures: see hxql.h) */
}

hxq_status hxq_purge_step(hxq_db *db, uint64_t budget, uint64_t *purged, int *done)
{
    return hxq__purge_walk(db, budget, purged, done, NULL, NULL);
}

/* The purge walk. An expired document (00 'd' ...) goes to doc (NULL: it
 * is left alone): HXQ_OK when it deleted it. */
hxq_status hxq__purge_walk(hxq_db *db, uint64_t budget, uint64_t *purged, int *done,
                           hxq__purge_fn doc, void *ctx)
{
    uint64_t used = 0, n = 0;
    hxq_status s = HXQ_OK;
    if (purged)
        *purged = 0;
    if (done)
        *done = 0;
    if (!db || budget == 0 || !db->opt.clock)
        return HXQ_E_INVALID;
    if (db->readonly)
        return HXQ_E_READONLY;
    if (db->failed)
        return HXQ_E_IO;
    if (db->txn || db->iters || db->purging)
        return HXQ_E_BUSY;
    if (db->major < HXQ_FORMAT_EXPIRY) { /* nothing here can expire */
        if (done)
            *done = 1;
        return HXQ_OK;
    }
    if (!db->purge_key) {
        db->purge_key = (uint8_t *)hxq__alloc(&db->mem, db->opt.max_key_len);
        if (!db->purge_key)
            return HXQ_E_NOMEM;
    }
    if (db->purge_epoch != db->epoch || db->purge_pos < HXQ_HEADER_SIZE ||
        db->purge_pos > db->end) { /* a new log (a compaction): from its start */
        db->purge_epoch = db->epoch;
        db->purge_pos = HXQ_HEADER_SIZE;
    }
    db->purging = 1;
    while (db->purge_pos < db->end && used < budget) {
        uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
        hxq_record r;
        uint64_t off = db->purge_pos, size, live;
        s = read_header(db, off, hdr, &r);
        if (s != HXQ_OK)
            break;
        size = r.op == HXQ_OP_SYNC ? msize(db)
                                   : HXQ_RECORD_HEADER_SIZE + (uint64_t)r.klen + r.vlen;
        if (r.op == HXQ_OP_PUT && (r.flags & HXQ_REC_EXPIRES)) {
            s = st_read(db, off + HXQ_RECORD_HEADER_SIZE, db->purge_key, r.klen);
            if (s == HXQ_OK)
                s = pay_xor(db, off, &r, 0, db->purge_key, r.klen);
            if (s == HXQ_OK)
                s = hxq__index_find(db->ix, db->purge_key, r.klen, &live);
            if (s == HXQ_OK && !doc && is_doc_key(db->purge_key, r.klen))
                live = 0; /* a document: the documents layer's to purge */
            if (s == HXQ_OK && live == off) { /* the key's own: expired? */
                s = hide_expired(db, off, hdr, &r);
                if (s == HXQ_NOT_FOUND) {
                    s = is_doc_key(db->purge_key, r.klen)
                            ? doc(ctx, db->purge_key, r.klen) /* through the layer */
                            : hxq__delete_raw(db, db->purge_key, r.klen);
                    if (s == HXQ_OK)
                        n++;
                    else if (s == HXQ_NOT_FOUND)
                        s = HXQ_OK;
                }
            } else if (s == HXQ_NOT_FOUND || s == HXQ_OK) {
                s = HXQ_OK; /* deleted or written again since */
            }
            if (s != HXQ_OK)
                break; /* (this record again at the next step) */
        }
        db->purge_pos += size;
        used += size;
    }
    db->purging = 0;
    db->purged += n;
    if (purged)
        *purged = n;
    if (s == HXQ_OK && db->purge_pos >= db->end) {
        db->purge_pos = HXQ_HEADER_SIZE; /* the pass is over: the next from the start */
        if (done)
            *done = 1;
    }
    return s;
}

hxq_status hxq__put_raw(hxq_db *db, const void *key, uint32_t klen,
                        const void *val, uint32_t vlen)
{
    return hxq__put_raw_exp(db, key, klen, val, vlen, 0);
}

hxq_status hxq__put_raw_exp(hxq_db *db, const void *key, uint32_t klen, const void *val,
                            uint32_t vlen, uint64_t expires)
{
    if (expires && db && !db->opt.clock)
        return HXQ_E_INVALID; /* nothing would ever expire */
    return hxq__put_raw_keep(db, key, klen, val, vlen, expires);
}

hxq_status hxq__put_raw_keep(hxq_db *db, const void *key, uint32_t klen, const void *val,
                             uint32_t vlen, uint64_t expires)
{
    undo_entry u;
    uint64_t off;
    uint8_t *packed = NULL, flags = 0; /* a compressed value: what is stored */
    uint8_t pre[HXQ_EXPIRY_SIZE];      /* an expiry: stored first */
    uint32_t prelen = 0;
    size_t packed_cap = 0;
    const void *sval = val;
    uint32_t svlen = vlen;
    hxq_status s = check_key(db, key, klen);
    if (s != HXQ_OK)
        return s;
    if (db->txn_err != HXQ_OK)
        return db->txn_err;
    if (expires) {
        if (db->major < HXQ_FORMAT_EXPIRY)
            return HXQ_E_FORMAT; /* until a compaction with a clock */
        hxq__put_u64(pre, expires);
        prelen = HXQ_EXPIRY_SIZE;
        flags = HXQ_REC_EXPIRES;
    }
    if (db->notes)
        notes_drop(db); /* the store moves on without them */
    sec_bytes_drop(db); /* kept for a documents open: read again if one comes */
    if (vlen && !val)
        return HXQ_E_INVALID;
    if (vlen > db->opt.max_value_len)
        return HXQ_E_TOO_LARGE;
    if (db->readonly)
        return HXQ_E_READONLY;
    if (db->iters)
        return HXQ_E_BUSY;

    /* 5.0 with compress_min: compressed, if that saves a sixteenth */
    if (db->lz && db->major >= HXQ_FORMAT_COMPRESSED && vlen >= db->opt.compress_min &&
        vlen >= 16) {
        size_t limit = (size_t)vlen - vlen / 16 - 4, got = 0;
        packed_cap = limit + 4;
        packed = (uint8_t *)hxq__alloc(&db->mem, packed_cap);
        if (!packed)
            return HXQ_E_NOMEM;
        if (hxq__lz_encode(db->lz, (const uint8_t *)val, vlen, packed + 4, limit, &got) == 0) {
            hxq__put_u32(packed, vlen);
            sval = packed;
            svlen = (uint32_t)(got + 4);
            flags |= HXQ_REC_COMPRESSED;
        }
    }
    /* Room first: after the append, the index updates need no memory. */
    s = hxq__index_reserve(db->ix, hxq__index_count(db->ix) + 1);
    if (s == HXQ_OK)
        s = ord_reserve(db, 1);
    if (s == HXQ_OK)
        s = undo_prepare(db, key, klen, &u);
    if (s == HXQ_OK && db->snaps)
        s = snaps_before_write(db, key, klen);
    if (s == HXQ_OK)
        s = append_record_pre(db, HXQ_OP_PUT, flags, key, klen, pre, prelen, sval, svlen, &off);
    if (s == HXQ_OK)
        s = commit_record(db, off);
    if (s == HXQ_OK &&
        (s = hxq__index_put(db->ix, key, klen, off, prelen + svlen)) != HXQ_OK)
        undo(db, off);
    hxq__free(&db->mem, packed, packed_cap);
    if (s != HXQ_OK)
        return s;
    if (flags & HXQ_REC_COMPRESSED) {
        db->compress_in += vlen;
        db->compress_out += svlen;
    }
    undo_push(db, &u, off);
    ord_follow(db, key, klen, off, 0);
    auto_step(db);
    return HXQ_OK;
}

hxq_status hxq__delete_raw(hxq_db *db, const void *key, uint32_t klen)
{
    undo_entry u;
    uint64_t off;
    hxq_status s = check_key(db, key, klen);
    if (s != HXQ_OK)
        return s;
    if (db->txn_err != HXQ_OK)
        return db->txn_err;
    if (db->notes)
        notes_drop(db);
    sec_bytes_drop(db);
    if (db->readonly)
        return HXQ_E_READONLY;
    if (db->iters)
        return HXQ_E_BUSY;
    s = hxq__index_find(db->ix, key, klen, NULL);
    if (s != HXQ_OK)
        return s; /* HXQ_NOT_FOUND: nothing to delete, nothing written */

    s = undo_prepare(db, key, klen, &u);
    if (s == HXQ_OK && db->snaps)
        s = snaps_before_write(db, key, klen);
    if (s == HXQ_OK)
        s = append_record(db, HXQ_OP_DELETE, 0, key, klen, NULL, 0, &off);
    if (s == HXQ_OK)
        s = commit_record(db, off);
    if (s != HXQ_OK)
        return s;
    s = hxq__index_delete(db->ix, key, klen);
    if (s != HXQ_OK) {
        undo(db, off);
        return s;
    }
    undo_push(db, &u, off);
    ord_follow(db, key, klen, off, 1);
    auto_step(db);
    return HXQ_OK;
}

/* ---- reads ------------------------------------------------------------------ */

static hxq_status find_record(hxq_db *db, const void *key, uint32_t klen,
                              uint64_t *off, uint8_t hdr[HXQ_RECORD_HEADER_SIZE],
                              hxq_record *r);
static int may_expire(const hxq_db *db);

hxq_status hxq_exists(hxq_db *db, const void *key, uint32_t klen)
{
    hxq_status s = check_key(db, key, klen);
    if (s != HXQ_OK)
        return s;
    if (may_expire(db)) { /* the record says whether it has expired */
        uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
        hxq_record r;
        uint64_t off;
        hxq_status f = find_record(db, key, klen, &off, hdr, &r);
        if (f == HXQ_OK && (r.flags & HXQ_REC_EXPIRES))
            f = rec_check(db, off, hdr, &r, NULL); /* (its expiry is what was put) */
        return f;
    }
    return hxq__index_find(db->ix, key, klen, NULL);
}

/* A PUT's expiry (0: none). */
static hxq_status record_expiry(hxq_db *db, uint64_t off, const hxq_record *r, uint64_t *at)
{
    uint8_t b[HXQ_EXPIRY_SIZE];
    hxq_status s;
    *at = 0;
    if (!(r->flags & HXQ_REC_EXPIRES))
        return HXQ_OK;
    s = st_read(db, off + HXQ_RECORD_HEADER_SIZE + r->klen, b, sizeof b);
    if (s == HXQ_OK)
        s = pay_xor(db, off, r, r->klen, b, sizeof b);
    if (s == HXQ_OK)
        *at = hxq__get_u64(b);
    return s;
}

/* The same, the record checked whole by the same reading. */
static hxq_status checked_expiry(hxq_db *db, uint64_t off,
                                 const uint8_t hdr[HXQ_RECORD_HEADER_SIZE], const hxq_record *r,
                                 uint64_t *at)
{
    uint8_t b[HXQ_EXPIRY_SIZE] = { 0 };
    uint32_t n = (r->flags & HXQ_REC_EXPIRES) ? HXQ_EXPIRY_SIZE : 0;
    rec_sum m;
    hxq_status s = sum_begin(&m, db, off, hdr, r);
    *at = 0;
    if (s == HXQ_OK)
        s = sum_read(&m, NULL, r->klen);
    if (s == HXQ_OK && n)
        s = sum_read(&m, b, n);
    if (s == HXQ_OK)
        s = sum_read(&m, NULL, r->vlen - r->seal - n);
    if (s == HXQ_OK)
        s = sum_end(&m);
    if (s == HXQ_OK)
        *at = hxq__get_u64(b);
    return s;
}

/* HXQ_NOT_FOUND if the PUT at off has expired by the handle's clock (its
 * CRC checked first: damage never just hides a key), HXQ_OK if not. */
static hxq_status hide_expired(hxq_db *db, uint64_t off, const uint8_t hdr[HXQ_RECORD_HEADER_SIZE],
                               const hxq_record *r)
{
    uint64_t at;
    hxq_status s;
    if (!db->opt.clock || !(r->flags & HXQ_REC_EXPIRES))
        return HXQ_OK;
    s = record_expiry(db, off, r, &at);
    if (s != HXQ_OK || db->opt.clock(db->opt.clock_ctx) < at)
        return s;
    s = rec_check(db, off, hdr, r, NULL);
    return s == HXQ_OK ? HXQ_NOT_FOUND : s;
}

/* hide_expired for a copy (a compaction's, a snapshot's): a document is
 * copied expired or not, for the copy's collections and indexes to hold it
 * as the database's do, until a purge. */
static hxq_status leave_out_expired(hxq_db *db, uint64_t off,
                                    const uint8_t hdr[HXQ_RECORD_HEADER_SIZE], const hxq_record *r)
{
    if (is_doc_key(db->keybuf, r->klen))
        return HXQ_OK;
    return hide_expired(db, off, hdr, r);
}

/* May a key of this handle's have expired? (6.0, with a clock) */
static int may_expire(const hxq_db *db)
{
    return db->opt.clock && db->major >= HXQ_FORMAT_EXPIRY;
}

/* Find key's live record and check its header; an expired one is
 * HXQ_NOT_FOUND. */
static hxq_status find_record(hxq_db *db, const void *key, uint32_t klen,
                              uint64_t *off, uint8_t hdr[HXQ_RECORD_HEADER_SIZE],
                              hxq_record *r)
{
    hxq_status s = check_key(db, key, klen);
    if (s == HXQ_OK)
        s = hxq__index_find(db->ix, key, klen, off);
    if (s == HXQ_OK)
        s = read_header(db, *off, hdr, r);
    if (s == HXQ_OK && (r->op != HXQ_OP_PUT || r->klen != klen))
        s = HXQ_E_CORRUPT;
    if (s == HXQ_OK)
        s = hide_expired(db, *off, hdr, r);
    return s;
}

hxq_status hxq_expires(hxq_db *db, const void *key, uint32_t klen, uint64_t *at)
{
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    uint64_t off;
    hxq_status s;
    if (!db || !at)
        return HXQ_E_INVALID;
    *at = 0;
    s = find_record(db, key, klen, &off, hdr, &r);
    return s == HXQ_OK ? checked_expiry(db, off, hdr, &r, at) : s;
}

/* Where a stored value's own bytes start, past an expiry (6.0). */
static uint32_t vskip(const hxq_record *r)
{
    return (r->flags & HXQ_REC_EXPIRES) ? HXQ_EXPIRY_SIZE : 0;
}

/* The value's length as it was put: a compressed one's is its stored
 * first 4 bytes, after an expiry (over the handle's limit:
 * HXQ_E_TOO_LARGE). */
static hxq_status value_len(hxq_db *db, uint64_t off, const hxq_record *r, uint32_t *len)
{
    uint8_t b[4];
    hxq_status s;
    if (!(r->flags & HXQ_REC_COMPRESSED)) {
        *len = r->vlen - r->seal - vskip(r);
        return HXQ_OK;
    }
    s = st_read(db, off + HXQ_RECORD_HEADER_SIZE + r->klen + vskip(r), b, sizeof b);
    if (s == HXQ_OK)
        s = pay_xor(db, off, r, r->klen + vskip(r), b, sizeof b);
    if (s != HXQ_OK)
        return s;
    *len = hxq__get_u32(b);
    /* over this handle's limit: as a plain record over it is at open */
    return *len > db->opt.max_value_len ? HXQ_E_TOO_LARGE : HXQ_OK;
}

/* A compressed value's stream, pulled through the record's check. */
static hxq_status lz_fill(void *ctx, uint8_t *buf, size_t n)
{
    return sum_read((rec_sum *)ctx, buf, n);
}

/*
 * Read the value into buf, checking the record whole as it goes; a
 * compressed one is decoded on the way. len: what value_len said, which buf
 * holds: HXQ_E_CORRUPT if the record now says otherwise, or the stream does
 * not come to it. On any failure buf holds nothing to be used. With key,
 * its key too, and with pre its expiry's 8 bytes (if it has one), from the
 * same reading.
 */
static hxq_status read_value(hxq_db *db, uint64_t off,
                             const uint8_t hdr[HXQ_RECORD_HEADER_SIZE],
                             const hxq_record *r, void *buf, uint32_t len, uint8_t *key,
                             uint8_t *pre)
{
    uint32_t skip = vskip(r), own = r->vlen - r->seal - skip;
    rec_sum m;
    hxq_status s = sum_begin(&m, db, off, hdr, r);
    if (s == HXQ_OK)
        s = sum_read(&m, key, r->klen);
    if (s == HXQ_OK && skip)
        s = sum_read(&m, pre, skip);
    if (s == HXQ_OK && (r->flags & HXQ_REC_COMPRESSED)) {
        uint8_t b[4];
        hxq__lz_src src;
        s = sum_read(&m, b, sizeof b);
        if (s == HXQ_OK && hxq__get_u32(b) != len)
            s = HXQ_E_CORRUPT;
        if (s != HXQ_OK)
            return s;
        memset(&src, 0, sizeof src);
        src.fill = lz_fill;
        src.ctx = &m;
        src.left = own - 4;
        s = hxq__lz_decode(&src, (uint8_t *)buf, len);
    } else if (s == HXQ_OK && own != len) {
        s = HXQ_E_CORRUPT;
    } else if (s == HXQ_OK && own) {
        s = sum_read(&m, buf, own);
    }
    return s == HXQ_OK ? sum_end(&m) : s;
}

/* len does not fit the caller's buffer: HXQ_E_TOO_LARGE, if the record is
 * whole (so that len is its length). */
static hxq_status too_large(hxq_db *db, uint64_t off, const uint8_t hdr[HXQ_RECORD_HEADER_SIZE],
                            const hxq_record *r)
{
    hxq_status s = (r->flags & HXQ_REC_COMPRESSED) ? rec_check(db, off, hdr, r, NULL) : HXQ_OK;
    return s == HXQ_OK ? HXQ_E_TOO_LARGE : s;
}

hxq_status hxq_get(hxq_db *db, const void *key, uint32_t klen, void *buf,
                   uint32_t cap, uint32_t *vlen)
{
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    uint64_t off;
    uint32_t len = 0;
    hxq_status s = find_record(db, key, klen, &off, hdr, &r);
    if (s == HXQ_OK)
        s = value_len(db, off, &r, &len);
    if (s != HXQ_OK)
        return s;
    if (vlen)
        *vlen = len;
    if (len > cap || (len && !buf))
        return too_large(db, off, hdr, &r);
    return read_value(db, off, hdr, &r, buf, len, NULL, NULL);
}

hxq_status hxq_get_alloc(hxq_db *db, const void *key, uint32_t klen,
                         void **val, uint32_t *vlen)
{
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    uint64_t off;
    uint8_t *block;
    uint32_t len = 0;
    hxq_status s;

    if (!val)
        return HXQ_E_INVALID;
    *val = NULL;
    s = find_record(db, key, klen, &off, hdr, &r);
    if (s == HXQ_OK)
        s = value_len(db, off, &r, &len);
    if (s != HXQ_OK)
        return s;
    if (vlen)
        *vlen = len;
    if (len == 0)
        return read_value(db, off, hdr, &r, NULL, 0, NULL, NULL);

    block = (uint8_t *)hxq__alloc(&db->mem, (size_t)len + ALLOC_PREFIX);
    if (!block)
        return HXQ_E_NOMEM;
    hxq__put_u32(block, len);
    s = read_value(db, off, hdr, &r, block + ALLOC_PREFIX, len, NULL, NULL);
    if (s != HXQ_OK) {
        hxq__free(&db->mem, block, (size_t)len + ALLOC_PREFIX);
        return s;
    }
    *val = block + ALLOC_PREFIX;
    return HXQ_OK;
}

void hxq_free(hxq_db *db, void *p)
{
    uint8_t *block;
    if (!db || !p)
        return;
    block = (uint8_t *)p - ALLOC_PREFIX;
    hxq__free(&db->mem, block, (size_t)hxq__get_u32(block) + ALLOC_PREFIX);
}

hxq_status hxq_sync(hxq_db *db)
{
    if (!db)
        return HXQ_E_INVALID;
    if (db->failed)
        return HXQ_E_IO;
    if (db->readonly)
        return HXQ_OK;
    if (db->txn)
        return HXQ_E_BUSY;
    return sync_now(db);
}

uint64_t hxq_count(const hxq_db *db)
{
    return db ? hxq__index_count(db->ix) : 0;
}

hxq_status hxq_get_stats(const hxq_db *db, hxq_stats *out)
{
    if (!db || !out)
        return HXQ_E_INVALID;
    memset(out, 0, sizeof *out);
    out->keys = hxq__index_count(db->ix);
    out->log_bytes = db->end;
    out->live_bytes = HXQ_HEADER_SIZE + hxq__index_live_bytes(db->ix);
    out->recovered_bytes = db->recovered;
    out->format_major = db->major;
    out->encrypted = db->enc != 0;
    out->checkpoint_at = db->ckpt;
    out->ordered_bytes = hxq__ord_bytes(db->ord);
    out->epoch = db->epoch;
    out->compress_in = db->compress_in;
    out->compress_out = db->compress_out;
    out->purged = db->purged;
    out->snapshots = db->nsnaps;
    out->snapshot_bytes = snaps_bytes(db);
    if (db->cp.on) {
        out->compact_copied = db->cp.copied;
        out->compact_left = db->end - db->cp.pos;
    }
    return HXQ_OK;
}

/* ---- shared readers ---------------------------------------------------------- */


/* The path names a new file (a writer compacted): open it as a new shared
 * handle, and take over its storage and index; the old ones go with that
 * handle. On failure nothing changes. */
static hxq_status switch_file(hxq_db *db, hxq_storage *nst)
{
    hxq_options o = db->opt;
    hxq_db *n = NULL;
    hxq_storage st;
    hxq_index *ix;
    uint64_t end;
    uint16_t major;
    hxq_status s;

    o.alloc = &db->mem.a;
    o.storage = nst;
    o.crypto = db->has_cfg ? &db->cfg : NULL;
    s = hxq_open(NULL, &o, &n);
    if (s != HXQ_OK) { /* (HXQ_E_KEY under another key, or with a key for a
                          file not encrypted: nothing there has a tag) */
        nst->close(nst->ctx);
        return s;
    }
    { /* the new file's key (its own salt) */
        crypt cr = db->cr;
        int enc = db->enc;
        db->cr = n->cr;
        n->cr = cr;
        hxq__wipe(&cr, sizeof cr); /* (the old one is n's, wiped with it) */
        db->enc = n->enc;
        n->enc = enc;
        db->nonce_ok = 0;
    }
    st = db->st, ix = db->ix, end = db->end, major = db->major;
    db->st = n->st, db->ix = n->ix, db->end = n->end, db->major = n->major;
    n->st = st, n->ix = ix, n->end = end, n->major = major;
    db->epoch = n->epoch;
    db->synced = n->synced;
    { /* the documents layer's: the new file's section and the notes after
         it (the old ones are the old file's, and go with n) */
        hxq__note *notes = db->notes;
        size_t nn = db->nnotes, cap = db->notes_cap;
        uint8_t *sb = db->sec_bytes;
        uint32_t sl = db->sec_len;
        db->notes = n->notes, db->nnotes = n->nnotes, db->notes_cap = n->notes_cap;
        n->notes = notes, n->nnotes = nn, n->notes_cap = cap;
        db->notes_ok = n->notes_ok && n->sec_len != 0;
        db->sec_off = n->sec_off;
        db->sec_len = n->sec_len;
        db->sec_bytes = n->sec_bytes;
        n->sec_bytes = sb, n->sec_len = sl; /* freed with n */
    }
    db->ix->read_ctx = db; /* the index's callbacks and allocator are its handle's */
    db->ix->mem = &db->mem;
    n->ix->read_ctx = n;
    n->ix->mem = &n->mem;
    { /* the old ordered index's offsets are the old file's: it goes with n */
        hxq_ordered *old = db->ord;
        db->ord = n->ord; /* built at its open with HXQ_OPEN_ORDERED, else none */
        n->ord = old;
        if (db->ord)
            hxq__ord_set_ctx(db->ord, &db->mem, key_read, db);
        if (n->ord)
            hxq__ord_set_ctx(n->ord, &n->mem, key_read, n);
    }
    hxq_close(n);
    return HXQ_OK;
}

hxq_status hxq_refresh(hxq_db *db)
{
    int changed;
    if (db && db->docs)
        return HXQ_E_BUSY; /* hxq_docs_refresh: the docs handle must know */
    return hxq__refresh_raw(db, &changed, 0);
}

hxq_status hxq__refresh_raw(hxq_db *db, int *changed, int notes)
{
    uint64_t mend, old, at = 0;
    hxq_status s;

    *changed = 0;
    if (!db || !db->shared)
        return HXQ_E_INVALID;
    if (db->failed)
        return HXQ_E_IO;
    if (db->iters || db->nsnaps)
        return HXQ_E_BUSY; /* it relies on the index holding still (and a
                              refresh changes it without writes, so with no
                              preimages) */
    if (notes)
        notes_start(db);
    else
        notes_drop(db); /* what the store says now is not what they noted */
    db->notes_on = 0;
    if (db->kind == ST_FILE) {
        hxq_storage nst;
        int replaced;
        s = hxq__file_reopen_if_replaced(&db->st, &nst, &replaced);
        if (s != HXQ_OK)
            return s;
        if (replaced && db->feeds) {
            nst.close(nst.ctx);
            return HXQ_E_BUSY; /* a feed's positions are the old file's */
        }
        if (replaced) {
            /* every record may have moved: *changed 2, and the notes (if
             * asked for) are of what follows the new file's checkpoint */
            s = switch_file(db, &nst);
            *changed = s == HXQ_OK ? 2 : 0;
            if (!notes || s != HXQ_OK)
                notes_drop(db);
            return s;
        }
    }
    {
        uint64_t ck;
        s = visible_end(db, db->end, &mend, &ck);
    }
    if (s != HXQ_OK)
        return s;
    if (mend <= db->end)
        return HXQ_OK; /* nothing synced since */
    if (db->enc && !db->cr.on) {
        /* opened before its creation was synced: its KEY record now */
        old = db->end;
        db->end = mend;
        s = key_check(db);
        if (s == HXQ_OK && db->end == HXQ_HEADER_SIZE)
            s = HXQ_E_CORRUPT; /* (a marker, but no KEY record before it) */
        db->end = old;
        if (s != HXQ_OK)
            return s;
    }

    /* Check it all, counting the puts, and make room: after that, applying
     * it cannot fail for memory. */
    old = db->end;
    db->end = mend;
    db->counting = 1;
    db->counted = db->counted_notes = 0;
    s = scan_span(db, old, 0, &at);
    db->counting = 0;
    if (s == HXQ_OK)
        s = hxq__index_reserve(db->ix, hxq__index_count(db->ix) + db->counted);
    if (s == HXQ_OK)
        s = ord_reserve(db, db->counted);
    if (s == HXQ_OK && notes)
        s = db->counted_notes > (size_t)-1 ? HXQ_E_NOMEM
                                           : notes_reserve(db, (size_t)db->counted_notes);
    if (s != HXQ_OK) {
        db->end = old;
        return s;
    }
    db->notes_on = notes;
    s = scan_span(db, old, 1, &at);
    db->notes_on = 0;
    if (s != HXQ_OK)
        db->failed = 1; /* a read failed half-way: the index is part done */
    else
        db->synced = db->end; /* the writer's last marker */
    *changed = 1;
    return s;
}

/* ---- iteration -------------------------------------------------------------- */

/* A new iterator with room for `extra` bytes after its key buffer. */
static hxq_status iter_new(hxq_db *db, size_t extra, hxq_iter **out)
{
    hxq_iter *it;
    size_t size;
    *out = NULL;
    if (!db)
        return HXQ_E_INVALID;
    if (db->failed)
        return HXQ_E_IO;
    if (db->iters == (uint32_t)-1)
        return HXQ_E_BUSY;
    size = sizeof *it + db->opt.max_key_len;
    if (extra > (size_t)-1 - size)
        return HXQ_E_NOMEM;
    size += extra;
    it = (hxq_iter *)hxq__alloc(&db->mem, size);
    if (!it)
        return HXQ_E_NOMEM;
    memset(it, 0, sizeof *it);
    it->db = db;
    it->size = size;
    it->pos = HXQ_HEADER_SIZE;
    it->err = HXQ_OK;
    it->key = (uint8_t *)(it + 1);
    it->at = HXDS_TREE_NIL;
    *out = it;
    return HXQ_OK;
}

hxq_status hxq_iter_open(hxq_db *db, hxq_iter **out)
{
    hxq_status s;
    if (!out)
        return HXQ_E_INVALID;
    s = iter_new(db, 0, out);
    if (s == HXQ_OK)
        db->iters++;
    return s;
}

void hxq__iter_strip(hxq_iter *it, uint32_t n)
{
    it->strip = n;
}

void hxq__iter_show_all(hxq_iter *it)
{
    it->all = 1;
}

int hxq__db_in_txn(const hxq_db *db)
{
    return db->txn != 0;
}

void hxq__db_txn_fail(hxq_db *db, hxq_status why)
{
    if (db->txn && db->txn_err == HXQ_OK)
        db->txn_err = why;
}

hxq_status hxq__db_writable(const hxq_db *db)
{
    return db->failed ? HXQ_E_IO : db->readonly ? HXQ_E_READONLY : db->txn_err;
}

void hxq__db_state(const hxq_db *db, uint64_t *gen, uint64_t *end, uint64_t *epoch)
{
    *gen = db->gen;
    *end = db->end;
    *epoch = db->epoch;
}

hxq_status hxq__db_ns(hxq_db *db, int delta)
{
    if (delta > 0) {
        if (db->nss == (uint32_t)-1)
            return HXQ_E_BUSY;
        db->nss++;
    } else if (db->nss) {
        db->nss--;
    }
    return HXQ_OK;
}

hxq_status hxq__db_count_range(hxq_db *db, const void *lo, uint32_t lolen, const void *hi,
                               uint32_t hilen, uint64_t *count)
{
    hxq_status s = ord_build(db);
    uint32_t c, end;
    uint64_t n = 0;
    *count = 0;
    if (s != HXQ_OK)
        return s;
    c = hxq__ord_seek(db->ord, lo, lolen, 0, &s);
    if (s == HXQ_OK)
        end = hi ? hxq__ord_seek(db->ord, hi, hilen, 0, &s) : HXDS_TREE_NIL;
    if (s != HXQ_OK)
        return s;
    for (; c != end && c != HXDS_TREE_NIL; c = hxq__ord_next(db->ord, c))
        n++;
    *count = n;
    return HXQ_OK;
}

hxq_status hxq__iter_open_all(hxq_db *db, hxq_iter **out)
{
    hxq_status s = hxq_iter_open(db, out);
    if (s == HXQ_OK)
        (*out)->all = 1;
    return s;
}

/* Bytewise, then the shorter first. */
static int key_cmp(const uint8_t *a, uint32_t al, const uint8_t *b, uint32_t bl)
{
    int r = memcmp(a, b, al < bl ? al : bl);
    if (r)
        return r;
    return al < bl ? -1 : al > bl;
}

/* Where an ordered iterator starts: the first key >= lo (reverse: the
 * last key < hi). */
static hxq_status iter_start(hxq_iter *it)
{
    hxq_ordered *o = it->db->ord;
    hxq_status s = HXQ_OK;
    if (!it->reverse) {
        it->at = it->lo ? hxq__ord_seek(o, it->lo, it->lolen, 0, &s) : hxq__ord_first(o);
        return s;
    }
    if (!it->hi) {
        it->at = hxq__ord_last(o);
        return HXQ_OK;
    }
    it->at = hxq__ord_seek(o, it->hi, it->hilen, 0, &s);
    it->at = it->at == HXDS_TREE_NIL ? hxq__ord_last(o) : hxq__ord_prev(o, it->at);
    return s;
}

static hxq_status open_ordered(hxq_db *db, const void *lo, uint32_t lolen,
                               const void *hi, uint32_t hilen, uint32_t flags,
                               hxq_iter **out)
{
    hxq_iter *it;
    hxq_status s;
    uint8_t *at;
    if (!out)
        return HXQ_E_INVALID;
    *out = NULL;
    if ((flags & ~HXQ_ITER_REVERSE) || (lolen && !lo) || (hilen && !hi))
        return HXQ_E_INVALID;
    s = iter_new(db, (size_t)(lo ? lolen : 0) + (hi ? hilen : 0), &it);
    if (s != HXQ_OK)
        return s;
    s = ord_build(db); /* after the iterator: a failure leaves no trace */
    if (s != HXQ_OK) {
        hxq__free(&db->mem, it, it->size);
        return s;
    }
    it->ordered = 1;
    it->reverse = (flags & HXQ_ITER_REVERSE) != 0;
    at = it->key + db->opt.max_key_len;
    if (lo) {
        memcpy(at, lo, lolen);
        it->lo = at;
        it->lolen = lolen;
        at += lolen;
    }
    if (hi) {
        memcpy(at, hi, hilen);
        it->hi = at;
        it->hilen = hilen;
    }
    s = iter_start(it);
    if (s != HXQ_OK) {
        hxq__free(&db->mem, it, it->size);
        return s;
    }
    db->iters++;
    *out = it;
    return HXQ_OK;
}

hxq_status hxq_iter_open_range(hxq_db *db, const void *lo, uint32_t lolen,
                               const void *hi, uint32_t hilen, uint32_t flags,
                               hxq_iter **out)
{
    return open_ordered(db, lo, lolen, hi, hilen, flags, out);
}

hxq_status hxq_iter_open_prefix(hxq_db *db, const void *prefix, uint32_t plen,
                                uint32_t flags, hxq_iter **out)
{
    uint8_t end[64], *hi = end;
    uint32_t n = plen;
    hxq_status s;
    if (out)
        *out = NULL;
    if (plen && !prefix)
        return HXQ_E_INVALID;
    if (plen == 0)
        return open_ordered(db, NULL, 0, NULL, 0, flags, out);
    /* The range [prefix, the prefix's successor): the prefix without its
     * trailing FF bytes, its last byte one more. All FF: no end. */
    while (n > 0 && ((const uint8_t *)prefix)[n - 1] == 0xFF)
        n--;
    if (n == 0)
        return open_ordered(db, prefix, plen, NULL, 0, flags, out);
    if (n > sizeof end) {
        if (!db)
            return HXQ_E_INVALID;
        hi = (uint8_t *)hxq__alloc(&db->mem, n);
        if (!hi)
            return HXQ_E_NOMEM;
    }
    memcpy(hi, prefix, n);
    hi[n - 1]++;
    s = open_ordered(db, prefix, plen, hi, n, flags, out);
    if (hi != end)
        hxq__free(&db->mem, hi, n);
    return s;
}

hxq_status hxq_iter_seek(hxq_iter *it, const void *key, uint32_t klen)
{
    hxq_ordered *o;
    hxq_status s = HXQ_OK;
    if (!it || !it->ordered || (klen && !key))
        return HXQ_E_INVALID;
    if (it->strip) { /* a namespace's key: its prefix first (from it->lo) */
        if ((uint64_t)it->strip + klen > it->db->opt.max_key_len)
            return HXQ_E_TOO_LARGE;
        memmove(it->key + it->strip, key, klen); /* (key may be it->key's own) */
        memcpy(it->key, it->lo, it->strip);
        key = it->key;
        klen += it->strip;
    }
    it->has_cur = 0;
    if (it->err != HXQ_OK && it->err != HXQ_NOT_FOUND)
        return it->err;
    it->err = HXQ_OK;
    o = it->db->ord;
    if (!it->reverse) {
        if (it->lo && key_cmp((const uint8_t *)key, klen, it->lo, it->lolen) < 0)
            return iter_start(it);
        it->at = hxq__ord_seek(o, key, klen, 0, &s);
    } else {
        if (it->hi && key_cmp((const uint8_t *)key, klen, it->hi, it->hilen) >= 0)
            return iter_start(it);
        it->at = hxq__ord_seek(o, key, klen, 1, &s);
        it->at = it->at == HXDS_TREE_NIL ? hxq__ord_last(o) : hxq__ord_prev(o, it->at);
    }
    if (s != HXQ_OK)
        it->err = s;
    return s;
}

static uint64_t snap_end(const hxq_snap *sn);
static hxq_status snap_ord_step(hxq_iter *it);
static hxq_status snap_find(hxq_snap *sn, const void *key, uint32_t klen, uint64_t *off);
static void snap_iter_done(hxq_snap *sn);

/* An ordered iterator's next node, its record CRC-checked, into it->cur
 * (HXQ_NOT_FOUND: an expired key's, to be passed over). */
static hxq_status ord_node(hxq_iter *it)
{
    hxq_db *db = it->db;
    hxq_ordered *o = db->ord;
    uint64_t off;
    uint32_t c = it->at;
    hxq_status s;
    it->at = it->reverse ? hxq__ord_prev(o, c) : hxq__ord_next(o, c);
    off = hxq__ord_off(o, c);
    s = read_header(db, off, it->hdr, &it->r);
    if (s != HXQ_OK)
        return s;
    if (it->r.op != HXQ_OP_PUT)
        return HXQ_E_CORRUPT;
    s = rec_check(db, off, it->hdr, &it->r, it->key);
    if (s != HXQ_OK)
        return s;
    if (!it->reverse ? it->hi && key_cmp(it->key, it->r.klen, it->hi, it->hilen) >= 0
                     : it->lo && key_cmp(it->key, it->r.klen, it->lo, it->lolen) < 0) {
        it->at = HXDS_TREE_NIL; /* past the range's end */
        return HXQ_NOT_FOUND;
    }
    s = it->all ? HXQ_OK : hide_expired(db, off, it->hdr, &it->r);
    if (s == HXQ_OK)
        it->cur = off;
    return s;
}

static hxq_status ord_step(hxq_iter *it)
{
    hxq_status s;
    do {
        if (it->at == HXDS_TREE_NIL)
            return HXQ_NOT_FOUND;
        s = ord_node(it);
    } while (s == HXQ_NOT_FOUND && it->at != HXDS_TREE_NIL);
    return s;
}

/* The next live record at or after it->pos, CRC-checked, into it->cur. */
static hxq_status iter_step(hxq_iter *it)
{
    hxq_db *db = it->db;
    uint64_t end = it->snap ? snap_end(it->snap) : db->end;
    if (it->snap_ord)
        return snap_ord_step(it);
    if (it->ordered)
        return ord_step(it);
    while (it->pos < end) {
        uint64_t off = it->pos, kat = off + HXQ_RECORD_HEADER_SIZE, live;
        hxq_status s = read_header(db, off, it->hdr, &it->r);
        if (s != HXQ_OK)
            return s;
        it->pos = kat + it->r.klen + it->r.vlen;
        if (it->r.op != HXQ_OP_PUT)
            continue;
        s = rec_check(db, off, it->hdr, &it->r, it->key);
        if (s != HXQ_OK)
            return s;
        s = it->snap ? snap_find(it->snap, it->key, it->r.klen, &live)
                     : hxq__index_find(db->ix, it->key, it->r.klen, &live);
        if (s == HXQ_NOT_FOUND || (s == HXQ_OK && live != off))
            continue; /* deleted, or overwritten later in the log */
        if (s == HXQ_OK && !it->all)
            s = hide_expired(db, off, it->hdr, &it->r);
        if (s == HXQ_NOT_FOUND)
            continue; /* expired */
        if (s != HXQ_OK)
            return s;
        it->cur = off;
        return HXQ_OK;
    }
    return HXQ_NOT_FOUND;
}

hxq_status hxq_iter_next(hxq_iter *it, const void **key, uint32_t *klen,
                         uint32_t *vlen)
{
    hxq_status s;
    if (!it)
        return HXQ_E_INVALID;
    it->has_cur = 0;
    if (it->err != HXQ_OK)
        return it->err;
    if (it->db->failed)
        return HXQ_E_IO;
    s = iter_step(it);
    if (s == HXQ_OK)
        s = value_len(it->db, it->cur, &it->r, &it->len);
    if (s != HXQ_OK) {
        it->err = s;
        return s;
    }
    it->has_cur = 1;
    if (key)
        *key = it->key + it->strip;
    if (klen)
        *klen = it->r.klen - it->strip;
    if (vlen)
        *vlen = it->len;
    return HXQ_OK;
}

hxq_status hxq_iter_value(hxq_iter *it, void *buf, uint32_t cap, uint32_t *vlen)
{
    if (!it || !it->has_cur)
        return HXQ_E_INVALID;
    if (vlen)
        *vlen = it->len;
    if (it->len > cap || (it->len && !buf))
        return HXQ_E_TOO_LARGE;
    return read_value(it->db, it->cur, it->hdr, &it->r, buf, it->len, NULL, NULL);
}

void hxq_iter_close(hxq_iter *it)
{
    hxq_db *db;
    if (!it)
        return;
    db = it->db;
    if (it->snap)
        snap_iter_done(it->snap);
    else
        db->iters--;
    hxq__free(&db->mem, it, it->size);
}

/* ---- snapshots --------------------------------------------------------------- */

/*
 * A snapshot is the log's end when it was taken, and the preimage of
 * every key a write has changed since: what the key held at the snapshot
 * (its record's offset, before that end, or none). Each preimage is
 * [old offset u64][the key] in the snapshot's arena, found by key through
 * an hxq_index whose entries' offsets are arena positions and whose key
 * reads come from the arena: no preimage points at a record after the
 * end, which a rollback could cut away.
 */
#define PRE_NONE UINT64_MAX
#define PRE_HEAD 8

struct hxq_snap
{
    hxq_db *db;
    hxq_snap *next;   /* the handle's list */
    uint64_t end;     /* the log's end when it was taken */
    uint64_t count;   /* its keys */
    hxq_index pre;    /* key -> arena position of its preimage */
    uint8_t *arena;
    size_t used, cap;
    uint32_t iters;   /* its open iterators */
    hxq_ordered *opre; /* its preimages in key order: built by its first
                          ordered iterator, then kept up to date */
    int synced;       /* taken with the log synced to its end: a feed position */
    uint64_t epoch;   /* the log's epoch then */
    struct            /* a copy of it in progress (hxq_snap_copy_begin) */
    {
        int on;
        hxq_storage dst;  /* the caller's */
        hxq_index *nix;   /* the copy's key index */
        uint64_t at;      /* the copy's size */
        uint64_t pos;     /* the next record of the log to read */
        uint64_t keys;    /* the keys it must end with */
        uint16_t major;
        hxq__section_fn sec; /* its checkpoint's documents section, or NULL */
        void *sec_ctx;
        crypt cr;         /* an encrypted database's copy: its own salt */
    } copy;
};

static void snap_copy_drop(hxq_snap *sn);

static uint64_t snap_end(const hxq_snap *sn)
{
    return sn->end;
}

static void snap_iter_done(hxq_snap *sn)
{
    sn->iters--;
}

static hxq_status arena_read(void *ctx, uint64_t at, uint32_t pos, void *buf, uint32_t n)
{
    hxq_snap *sn = (hxq_snap *)ctx;
    memcpy(buf, sn->arena + (size_t)at + PRE_HEAD + pos, n);
    return HXQ_OK;
}

/* Where key's record is in the snapshot's view (HXQ_NOT_FOUND: absent). */
static hxq_status snap_find(hxq_snap *sn, const void *key, uint32_t klen, uint64_t *off)
{
    uint64_t at, old;
    hxq_status s = hxq__index_find(&sn->pre, key, klen, &at);
    if (s == HXQ_NOT_FOUND) /* unchanged since: the index has it as it was */
        return hxq__index_find(sn->db->ix, key, klen, off);
    if (s != HXQ_OK)
        return s;
    old = hxq__get_u64(sn->arena + (size_t)at);
    if (old == PRE_NONE)
        return HXQ_NOT_FOUND;
    *off = old;
    return HXQ_OK;
}

/* Before a write of key: every open snapshot that has no preimage of it
 * records one (what the key holds now). HXQ_E_NOMEM writes nothing; a
 * preimage recorded for another snapshot before it stays, true as ever. */
static hxq_status snaps_before_write(hxq_db *db, const void *key, uint32_t klen)
{
    hxq_snap *sn;
    uint64_t now = PRE_NONE;
    int looked = 0;
    for (sn = db->snaps; sn; sn = sn->next) {
        uint64_t at;
        size_t need = PRE_HEAD + (size_t)klen;
        hxq_status s = hxq__index_find(&sn->pre, key, klen, &at);
        if (s == HXQ_OK)
            continue; /* changed before: its preimage stands */
        if (s != HXQ_NOT_FOUND)
            return s;
        if (!looked) {
            s = hxq__index_find(db->ix, key, klen, &now);
            if (s == HXQ_NOT_FOUND)
                now = PRE_NONE;
            else if (s != HXQ_OK)
                return s;
            looked = 1;
        }
        if (need > sn->cap - sn->used) {
            size_t nc = sn->cap ? sn->cap : 1024;
            uint8_t *p;
            while (nc - sn->used < need) {
                if (nc > (size_t)-1 / 2)
                    return HXQ_E_NOMEM;
                nc *= 2;
            }
            p = (uint8_t *)hxq__realloc(&db->mem, sn->arena, sn->cap, nc);
            if (!p)
                return HXQ_E_NOMEM;
            sn->arena = p;
            sn->cap = nc;
        }
        s = hxq__index_reserve(&sn->pre, hxq__index_count(&sn->pre) + 1);
        if (s == HXQ_OK && sn->opre)
            s = hxq__ord_reserve(sn->opre, hxq__ord_count(sn->opre) + 1);
        if (s != HXQ_OK)
            return s;
        at = sn->used;
        hxq__put_u64(sn->arena + (size_t)at, now);
        memcpy(sn->arena + (size_t)at + PRE_HEAD, key, klen);
        s = hxq__index_put(&sn->pre, key, klen, at, 0);
        if (s != HXQ_OK)
            return s; /* (never: room was made, and the key is new to it) */
        sn->used += need;
        if (sn->opre && hxq__ord_put(sn->opre, key, klen, at) != HXQ_OK) {
            hxq__ord_free(sn->opre); /* (never: room was made, reads are memory) */
            sn->opre = NULL;
        }
    }
    return HXQ_OK;
}

static uint64_t snaps_bytes(const hxq_db *db)
{
    const hxq_snap *sn;
    uint64_t n = 0;
    for (sn = db->snaps; sn; sn = sn->next)
        n += sizeof *sn + sn->cap + hxq__index_bytes(&sn->pre) + hxq__ord_bytes(sn->opre);
    return n;
}

hxq_status hxq_snapshot(hxq_db *db, hxq_snap **out)
{
    hxq_snap *sn;
    hxq_status s;
    if (!out)
        return HXQ_E_INVALID;
    *out = NULL;
    if (!db)
        return HXQ_E_INVALID;
    if (db->failed)
        return HXQ_E_IO;
    if (db->txn)
        return HXQ_E_BUSY; /* committed state only */
    sn = (hxq_snap *)hxq__alloc(&db->mem, sizeof *sn);
    if (!sn)
        return HXQ_E_NOMEM;
    memset(sn, 0, sizeof *sn);
    s = hxq__index_init(&sn->pre, &db->mem, 0, NULL, arena_read, sn);
    if (s != HXQ_OK) {
        hxq__free(&db->mem, sn, sizeof *sn);
        return s;
    }
    sn->db = db;
    sn->end = db->end;
    sn->count = hxq__index_count(db->ix);
    sn->epoch = db->epoch;
    sn->synced = db->major >= 2 && db->synced == db->end;
    sn->next = db->snaps;
    db->snaps = sn;
    db->nsnaps++;
    *out = sn;
    return HXQ_OK;
}

hxq_status hxq_snap_close(hxq_snap *sn)
{
    hxq_db *db;
    hxq_snap **p;
    if (!sn)
        return HXQ_OK;
    if (sn->iters)
        return HXQ_E_BUSY;
    snap_copy_drop(sn); /* a copy in progress goes */
    db = sn->db;
    hxq__ord_free(sn->opre);
    for (p = &db->snaps; *p != sn; p = &(*p)->next)
        ;
    *p = sn->next;
    db->nsnaps--;
    hxq__index_free(&sn->pre);
    hxq__free(&db->mem, sn->arena, sn->cap);
    hxq__free(&db->mem, sn, sizeof *sn);
    return HXQ_OK;
}

/* key's record in the snapshot, its header checked. */
static hxq_status snap_record(hxq_snap *sn, const void *key, uint32_t klen, uint64_t *off,
                              uint8_t hdr[HXQ_RECORD_HEADER_SIZE], hxq_record *r)
{
    hxq_status s;
    if (!sn)
        return HXQ_E_INVALID;
    s = check_key(sn->db, key, klen);
    if (s == HXQ_OK)
        s = snap_find(sn, key, klen, off);
    if (s == HXQ_OK)
        s = read_header(sn->db, *off, hdr, r);
    if (s == HXQ_OK && (r->op != HXQ_OP_PUT || r->klen != klen))
        s = HXQ_E_CORRUPT;
    if (s == HXQ_OK)
        s = hide_expired(sn->db, *off, hdr, r);
    return s;
}

hxq_status hxq_snap_get(hxq_snap *sn, const void *key, uint32_t klen, void *buf, uint32_t cap,
                        uint32_t *vlen)
{
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    uint64_t off;
    uint32_t len = 0;
    hxq_status s = snap_record(sn, key, klen, &off, hdr, &r);
    if (s == HXQ_OK)
        s = value_len(sn->db, off, &r, &len);
    if (s != HXQ_OK)
        return s;
    if (vlen)
        *vlen = len;
    if (len > cap || (len && !buf))
        return too_large(sn->db, off, hdr, &r);
    return read_value(sn->db, off, hdr, &r, buf, len, NULL, NULL);
}

hxq_status hxq_snap_get_alloc(hxq_snap *sn, const void *key, uint32_t klen, void **val,
                              uint32_t *vlen)
{
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE], *block;
    hxq_record r;
    uint64_t off;
    uint32_t len = 0;
    hxq_status s;
    if (!val)
        return HXQ_E_INVALID;
    *val = NULL;
    s = snap_record(sn, key, klen, &off, hdr, &r);
    if (s == HXQ_OK)
        s = value_len(sn->db, off, &r, &len);
    if (s != HXQ_OK)
        return s;
    if (vlen)
        *vlen = len;
    if (len == 0)
        return read_value(sn->db, off, hdr, &r, NULL, 0, NULL, NULL);
    block = (uint8_t *)hxq__alloc(&sn->db->mem, (size_t)len + ALLOC_PREFIX);
    if (!block)
        return HXQ_E_NOMEM;
    hxq__put_u32(block, len);
    s = read_value(sn->db, off, hdr, &r, block + ALLOC_PREFIX, len, NULL, NULL);
    if (s != HXQ_OK) {
        hxq__free(&sn->db->mem, block, (size_t)len + ALLOC_PREFIX);
        return s;
    }
    *val = block + ALLOC_PREFIX; /* freed with hxq_free(db, ...) */
    return HXQ_OK;
}

hxq_status hxq_snap_exists(hxq_snap *sn, const void *key, uint32_t klen)
{
    uint64_t off;
    hxq_status s;
    if (!sn)
        return HXQ_E_INVALID;
    if (may_expire(sn->db)) { /* the record says whether it has expired */
        uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
        hxq_record r;
        s = snap_record(sn, key, klen, &off, hdr, &r);
        if (s == HXQ_OK && (r.flags & HXQ_REC_EXPIRES))
            s = rec_check(sn->db, off, hdr, &r, NULL);
        return s;
    }
    s = check_key(sn->db, key, klen);
    return s == HXQ_OK ? snap_find(sn, key, klen, &off) : s;
}

hxq_status hxq_snap_pos(const hxq_snap *sn, hxq_pos *pos)
{
    if (!sn || !pos)
        return HXQ_E_INVALID;
    if (!sn->synced)
        return HXQ_NOT_FOUND; /* taken with writes not yet synced */
    pos->epoch = sn->epoch;
    pos->off = sn->end;
    return HXQ_OK;
}

uint64_t hxq_snap_count(const hxq_snap *sn)
{
    return sn ? sn->count : 0;
}

/* ---- a snapshot in key order ----------------------------------------------- */

typedef struct opre_build
{
    hxq_snap *sn;
    hxq_status s;
} opre_build;

static void opre_visit(const hxq_ientry *e, void *ctx)
{
    opre_build *b = (opre_build *)ctx;
    if (b->s == HXQ_OK)
        b->s = hxq__ord_add(b->sn->opre, b->sn->arena + (size_t)e->off + PRE_HEAD, e->klen,
                            e->off);
}

/* The snapshot's preimages in key order, if not yet built. */
static hxq_status opre_build_now(hxq_snap *sn)
{
    opre_build b;
    hxq_status s;
    if (sn->opre)
        return HXQ_OK;
    s = hxq__ord_new(&sn->db->mem, hxq__index_count(&sn->pre), arena_read, sn, &sn->opre);
    if (s != HXQ_OK)
        return s;
    b.sn = sn;
    b.s = HXQ_OK;
    hxq__index_each(&sn->pre, opre_visit, &b);
    if (b.s != HXQ_OK) {
        hxq__ord_free(sn->opre);
        sn->opre = NULL;
    }
    return b.s;
}

/* In the iterator's direction: is key past its range's end? */
static int past_end(const hxq_iter *it, const uint8_t *k, uint32_t kl)
{
    return !it->reverse ? it->hi && key_cmp(k, kl, it->hi, it->hilen) >= 0
                        : it->lo && key_cmp(k, kl, it->lo, it->lolen) < 0;
}

/* Where a walk of o starts, or goes on after the last key given. */
static uint32_t walk_from(const hxq_iter *it, hxq_ordered *o, hxq_status *s)
{
    uint32_t c;
    *s = HXQ_OK;
    if (!it->started) {
        if (!it->reverse)
            return it->lo ? hxq__ord_seek(o, it->lo, it->lolen, 0, s) : hxq__ord_first(o);
        if (!it->hi)
            return hxq__ord_last(o);
        c = hxq__ord_seek(o, it->hi, it->hilen, 0, s);
        return c == HXDS_TREE_NIL ? hxq__ord_last(o) : hxq__ord_prev(o, c);
    }
    if (!it->reverse)
        return hxq__ord_seek(o, it->last, it->lastlen, 1, s);
    c = hxq__ord_seek(o, it->last, it->lastlen, 0, s);
    return c == HXDS_TREE_NIL ? hxq__ord_last(o) : hxq__ord_prev(o, c);
}

/*
 * The next entry of a snapshot in key order, from two walks, each sought
 * again from the last key given (writes between steps may reshape both):
 * the database's ordered index, for keys unchanged since the snapshot (no
 * preimage); and the snapshot's preimages in order, for the keys changed
 * since that it had. Whichever comes first in the iterator's direction.
 */
static hxq_status snap_ord_one(hxq_iter *it)
{
    hxq_db *db = it->db;
    hxq_snap *sn = it->snap;
    uint8_t *akey = it->key; /* (the A walk's candidate key: read into it) */
    uint64_t aoff = 0, boff = 0, pre;
    uint32_t c, aklen = 0, bklen = 0;
    int ahave = 0, bhave = 0;
    const uint8_t *bkey = NULL;
    hxq_status s = ord_build(db); /* (dropped by a failed write's read: again) */
    if (s == HXQ_OK)
        s = opre_build_now(sn); /* (never dropped while room is made first) */
    if (s != HXQ_OK)
        return s;
    /* A: the database's keys with no preimage */
    for (c = it->snap_ord == 2 ? HXDS_TREE_NIL : walk_from(it, db->ord, &s);
         s == HXQ_OK && c != HXDS_TREE_NIL;
         c = it->reverse ? hxq__ord_prev(db->ord, c) : hxq__ord_next(db->ord, c)) {
        uint64_t at;
        aoff = hxq__ord_off(db->ord, c);
        aklen = hxq__ord_klen(db->ord, c);
        s = key_read(db, aoff, 0, akey, aklen);
        if (s != HXQ_OK)
            break;
        if (past_end(it, akey, aklen))
            break;
        s = hxq__index_find(&sn->pre, akey, aklen, &at);
        if (s == HXQ_NOT_FOUND) {
            s = HXQ_OK;
            ahave = 1;
            break;
        }
    }
    if (s != HXQ_OK)
        return s;
    /* B: the preimages of keys the snapshot had */
    for (c = walk_from(it, sn->opre, &s); s == HXQ_OK && c != HXDS_TREE_NIL;
         c = it->reverse ? hxq__ord_prev(sn->opre, c) : hxq__ord_next(sn->opre, c)) {
        uint64_t at = hxq__ord_off(sn->opre, c);
        bkey = sn->arena + (size_t)at + PRE_HEAD;
        bklen = hxq__ord_klen(sn->opre, c);
        if (past_end(it, bkey, bklen))
            break;
        pre = hxq__get_u64(sn->arena + (size_t)at);
        if (pre != PRE_NONE) {
            boff = pre;
            bhave = 1;
            break;
        }
    }
    if (s != HXQ_OK)
        return s;
    if (!ahave && !bhave) {
        it->started = 1;
        return HXQ_NOT_FOUND;
    }
    if (ahave && bhave) { /* (never the same key: A's have no preimage) */
        int cmp = key_cmp(akey, aklen, bkey, bklen);
        if (it->reverse ? cmp < 0 : cmp > 0)
            ahave = 0;
    }
    {
        uint64_t off = ahave ? aoff : boff;
        s = read_header(db, off, it->hdr, &it->r);
        if (s == HXQ_OK && it->r.op != HXQ_OP_PUT)
            s = HXQ_E_CORRUPT;
        if (s == HXQ_OK)
            s = rec_check(db, off, it->hdr, &it->r, it->key);
        if (s != HXQ_OK)
            return s;
        it->cur = off;
        memcpy(it->last, it->key, it->r.klen);
        it->lastlen = it->r.klen;
        it->started = 1;
    }
    return HXQ_OK;
}

static hxq_status snap_range(hxq_snap *sn, const void *lo, uint32_t lolen, const void *hi,
                             uint32_t hilen, uint32_t flags, int changed, hxq_iter **out);
static hxq_status snap_prefix(hxq_snap *sn, const void *prefix, uint32_t plen, uint32_t flags,
                              int changed, hxq_iter **out);

/* The next of them that has not expired. */
static hxq_status snap_ord_step(hxq_iter *it)
{
    hxq_status s;
    while ((s = snap_ord_one(it)) == HXQ_OK) {
        s = hide_expired(it->db, it->cur, it->hdr, &it->r);
        if (s != HXQ_NOT_FOUND)
            return s; /* (an expired one: on from its key) */
    }
    return s;
}

hxq_status hxq_snap_iter_open_range(hxq_snap *sn, const void *lo, uint32_t lolen,
                                    const void *hi, uint32_t hilen, uint32_t flags,
                                    hxq_iter **out)
{
    return snap_range(sn, lo, lolen, hi, hilen, flags, 0, out);
}

hxq_status hxq_snap_iter_open_prefix(hxq_snap *sn, const void *prefix, uint32_t plen,
                                     uint32_t flags, hxq_iter **out)
{
    return snap_prefix(sn, prefix, plen, flags, 0, out);
}

hxq_status hxq__snap_iter_changed(hxq_snap *sn, const void *prefix, uint32_t plen,
                                  hxq_iter **out)
{
    return snap_prefix(sn, prefix, plen, 0, 1, out);
}

hxq_db *hxq__snap_db(const hxq_snap *sn)
{
    return sn->db;
}

int hxq__snap_changed(hxq_snap *sn, const void *key, uint32_t klen)
{
    return hxq__index_find(&sn->pre, key, klen, NULL) == HXQ_OK;
}

/* A range of the snapshot in key order; `changed`: only its keys that
 * writes have changed since (as they were then). */
static hxq_status snap_range(hxq_snap *sn, const void *lo, uint32_t lolen, const void *hi,
                             uint32_t hilen, uint32_t flags, int changed, hxq_iter **out)
{
    hxq_db *db;
    hxq_iter *it;
    hxq_status s;
    uint8_t *at;
    if (!out)
        return HXQ_E_INVALID;
    *out = NULL;
    if (!sn || (flags & ~HXQ_ITER_REVERSE) || (lolen && !lo) || (hilen && !hi))
        return HXQ_E_INVALID;
    if (sn->iters == (uint32_t)-1)
        return HXQ_E_BUSY;
    db = sn->db;
    s = iter_new(db, (size_t)db->opt.max_key_len + (lo ? lolen : 0) + (hi ? hilen : 0), &it);
    if (s != HXQ_OK)
        return s;
    s = ord_build(db);
    if (s == HXQ_OK)
        s = opre_build_now(sn);
    if (s != HXQ_OK) {
        hxq__free(&db->mem, it, it->size);
        return s;
    }
    it->snap = sn;
    it->snap_ord = changed ? 2 : 1;
    it->reverse = (flags & HXQ_ITER_REVERSE) != 0;
    it->last = it->key + db->opt.max_key_len;
    at = it->last + db->opt.max_key_len;
    if (lo) {
        memcpy(at, lo, lolen);
        it->lo = at;
        it->lolen = lolen;
        at += lolen;
    }
    if (hi) {
        memcpy(at, hi, hilen);
        it->hi = at;
        it->hilen = hilen;
    }
    sn->iters++;
    *out = it;
    return HXQ_OK;
}

static hxq_status snap_prefix(hxq_snap *sn, const void *prefix, uint32_t plen, uint32_t flags,
                              int changed, hxq_iter **out)
{
    uint8_t end[64], *hi = end;
    uint32_t n = plen;
    hxq_status s;
    if (out)
        *out = NULL;
    if (!sn || (plen && !prefix))
        return HXQ_E_INVALID;
    if (plen == 0)
        return snap_range(sn, NULL, 0, NULL, 0, flags, changed, out);
    while (n > 0 && ((const uint8_t *)prefix)[n - 1] == 0xFF)
        n--;
    if (n == 0)
        return snap_range(sn, prefix, plen, NULL, 0, flags, changed, out);
    if (n > sizeof end) {
        hi = (uint8_t *)hxq__alloc(&sn->db->mem, n);
        if (!hi)
            return HXQ_E_NOMEM;
    }
    memcpy(hi, prefix, n);
    hi[n - 1]++;
    s = snap_range(sn, prefix, plen, hi, n, flags, changed, out);
    if (hi != end)
        hxq__free(&sn->db->mem, hi, n);
    return s;
}

hxq_status hxq_snap_iter_open(hxq_snap *sn, hxq_iter **out)
{
    hxq_status s;
    if (!out)
        return HXQ_E_INVALID;
    *out = NULL;
    if (!sn)
        return HXQ_E_INVALID;
    if (sn->iters == (uint32_t)-1)
        return HXQ_E_BUSY;
    s = iter_new(sn->db, 0, out);
    if (s != HXQ_OK)
        return s;
    (*out)->snap = sn;
    sn->iters++;
    return HXQ_OK;
}

/* ---- compaction ------------------------------------------------------------- */

/* Key reads for an index being built over a storage the handle does not
 * use yet: ctx is that storage. */
static hxq_status key_read_from(void *ctx, uint64_t off, uint32_t pos,
                                void *buf, uint32_t n)
{
    hxq_storage *st = (hxq_storage *)ctx;
    return st_status(st->read(st->ctx, off + HXQ_RECORD_HEADER_SIZE + pos, buf, n));
}

/* Key reads of a compaction's copy, encrypted (ctx: the handle). */
static hxq_status cp_key_read(void *ctx, uint64_t off, uint32_t pos, void *buf, uint32_t n)
{
    hxq_db *db = (hxq_db *)ctx;
    return log_key_read(&db->cp.dst, &db->cp.cr, off, pos, buf, n);
}

/* Append to dst, which must put it at *at; *at moves past it. */
static hxq_status dst_append(hxq_storage *dst, const void *buf, size_t n,
                             uint64_t *at)
{
    uint64_t off;
    hxq_status s = st_status(dst->append(dst->ctx, buf, n, &off));
    if (s != HXQ_OK)
        return s;
    if (off != *at)
        return HXQ_E_IO;
    *at += n;
    return HXQ_OK;
}

typedef struct dst_sink
{
    hxq_storage *dst;
    uint64_t *at;
} dst_sink;

static hxq_status dst_put(void *ctx, const void *buf, size_t n);

/*
 * Append the PUT or DELETE record at `off` of the old log (header hdr and
 * r read, key in db->keybuf) to the copy, with transaction id 0: the copy
 * holds committed data only. The CRC covers the id, so a record of a
 * transaction is read twice: once for its new CRC (checking the old one),
 * once to copy. Every byte is checked against the old CRC.
 */
static hxq_status copy_record(hxq_db *db, uint64_t off, uint8_t hdr[HXQ_RECORD_HEADER_SIZE],
                              hxq_record *r, hxq_storage *dst, uint64_t *at)
{
    uint64_t kat = off + HXQ_RECORD_HEADER_SIZE, vat;
    uint32_t crc, left;
    hxq_status s = HXQ_OK;
    if (r->txn) {
        uint32_t old = hxq__crc32c(0, hdr, 16);
        hxq__put_u64(hdr + 8, 0);
        crc = hxq__crc32c(hxq__crc32c(0, hdr, 16), db->keybuf, r->klen);
        old = hxq__crc32c(old, db->keybuf, r->klen);
        for (vat = kat + r->klen, left = r->vlen; s == HXQ_OK && left;) {
            uint32_t k = left < SCRATCH ? left : SCRATCH;
            s = st_read(db, vat, db->scratch, k);
            old = hxq__crc32c(old, db->scratch, k);
            crc = hxq__crc32c(crc, db->scratch, k);
            vat += k;
            left -= k;
        }
        if (s == HXQ_OK && old != r->crc)
            s = HXQ_E_CORRUPT;
        if (s != HXQ_OK)
            return s;
        r->crc = crc;
        hxq__put_u32(hdr + 16, crc);
    }
    crc = hxq__crc32c(0, hdr, 16);
    crc = hxq__crc32c(crc, db->keybuf, r->klen);
    s = dst_append(dst, hdr, HXQ_RECORD_HEADER_SIZE, at);
    if (s == HXQ_OK)
        s = dst_append(dst, db->keybuf, r->klen, at);
    for (vat = kat + r->klen, left = r->vlen; s == HXQ_OK && left;) {
        uint32_t k = left < SCRATCH ? left : SCRATCH;
        s = st_read(db, vat, db->scratch, k);
        if (s == HXQ_OK)
            s = dst_append(dst, db->scratch, k, at);
        crc = hxq__crc32c(crc, db->scratch, k);
        vat += k;
        left -= k;
    }
    if (s == HXQ_OK && crc != r->crc)
        s = HXQ_E_CORRUPT;
    return s;
}

static hxq_status dst_put(void *ctx, const void *buf, size_t n)
{
    dst_sink *k = (dst_sink *)ctx;
    return dst_append(k->dst, buf, n, k->at);
}

/* A new index for the copy, reading keys from dst. */
static hxq_status new_index(hxq_db *db, hxq__key_read_fn read, void *ctx, hxq_index **out)
{
    hxq_index *nix = (hxq_index *)hxq__alloc(&db->mem, sizeof *nix);
    size_t n = hxq__index_count(db->ix);
    hxq_status s;
    *out = NULL;
    if (!nix)
        return HXQ_E_NOMEM;
    s = hxq__index_init(nix, &db->mem, n > 0x40000000u ? 0x40000000u : (uint32_t)n,
                        NULL, read, ctx);
    if (s == HXQ_OK)
        s = hxq__index_reserve(nix, n);
    if (s != HXQ_OK) {
        hxq__index_free(nix);
        hxq__free(&db->mem, nix, sizeof *nix);
        return s;
    }
    *out = nix;
    return HXQ_OK;
}

static void drop_index(hxq_db *db, hxq_index *ix)
{
    hxq__index_free(ix);
    hxq__free(&db->mem, ix, sizeof *ix);
}

/* With HXQ_OPEN_ORDERED, the copy's ordered index, built before the copy
 * becomes the database (so HXQ_E_NOMEM fails the compaction, changing
 * nothing); else none. */
static hxq_status new_ord(hxq_db *db, const hxq_index *nix, hxq__key_read_fn read, void *ctx,
                          hxq_ordered **out)
{
    *out = NULL;
    if (!(db->opt.flags & HXQ_OPEN_ORDERED))
        return HXQ_OK;
    return ord_build_from(db, nix, read, ctx, 0, out);
}

/* The copy is the database now: its indexes read from the handle's storage. */
static void take_index(hxq_db *db, hxq_index *nix, hxq_ordered *nord, uint64_t end,
                       uint64_t ckpt, uint64_t ckpt_size)
{
    notes_drop(db); /* records moved */
    db->sec_len = 0;
    db->ckpt = ckpt;
    db->ckpt_size = ckpt_size;
    db->ckpt_end = end;
    drop_index(db, db->ix);
    nix->read = key_read;
    nix->check = entry_check;
    nix->read_ctx = db;
    db->ix = nix;
    db->end = end;
    db->major = db->cp.major ? db->cp.major : HXQ_FORMAT_MAJOR;
    hxq__wipe(&db->cr, sizeof db->cr); /* the copy's cipher (and key) from now on */
    db->cr = db->cp.cr;
    db->enc = db->cr.on;
    db->nonce_ok = 0;
    if (db->next_set) {
        hxq__wipe(&db->cfg, sizeof db->cfg);
        db->cfg = db->next_cfg;
        db->has_cfg = db->next_on;
        hxq__wipe(&db->next_cfg, sizeof db->next_cfg);
        db->next_set = db->next_on = 0;
    }
    db->dirty = 0;
    db->epoch++;     /* the copy's header has it */
    db->synced = end; /* the copy ends with its checkpoint's marker, synced */
    ord_drop(db); /* every record moved */
    db->ord = nord;
    if (nord)
        hxq__ord_set_ctx(nord, &db->mem, key_read, db);
}

static hxq_status compact_check(hxq_db *db)
{
    if (!db)
        return HXQ_E_INVALID;
    if (db->failed)
        return HXQ_E_IO;
    if (db->readonly)
        return HXQ_E_READONLY;
    if (db->iters || db->txn || db->feeds || db->nsnaps)
        return HXQ_E_BUSY; /* (a snapshot's records must not move) */
    return HXQ_OK;
}

/* A copy's append failed part-way: cut it back to `to`, so that the next
 * step can try again on a whole copy. HXQ_E_IO if it cannot be. */
static hxq_status cp_cut(hxq_db *db, uint64_t to)
{
    compaction *c = &db->cp;
    if (c->at == to)
        return HXQ_OK;
    if (c->dst.truncate(c->dst.ctx, to) != 0)
        return HXQ_E_IO;
    c->at = to;
    return HXQ_OK;
}

/* Drop the compaction in progress: the copy and its index. A file's copy
 * is deleted; a storage of the caller's is cut back to empty and left to
 * it; a RAM copy is freed. */
static void cp_abort(hxq_db *db)
{
    compaction *c = &db->cp;
    if (!c->on)
        return;
    drop_index(db, c->nix);
    if (c->how == ST_FILE)
        hxq__file_compact_abort(&db->st, &c->dst);
    else if (c->how == ST_RAM)
        c->dst.close(c->dst.ctx);
    else
        c->dst.truncate(c->dst.ctx, 0); /* best effort: give it back empty */
    hxq__wipe(c, sizeof *c);
}

/* Start one into dst (how: ST_RAM, ST_FILE: the handle owns it; ST_CUSTOM:
 * the caller's). On failure nothing is left of it, and dst is still to be
 * disposed of by the caller (ST_CUSTOM) or here (the others: done). */
static hxq_status cp_begin(hxq_db *db, const hxq_storage *dst, int how)
{
    compaction *c = &db->cp;
    uint8_t hdr[HXQ_HEADER_SIZE];
    hxq_status s;
    if (db->epoch == UINT64_MAX)
        return HXQ_E_TOO_LARGE; /* never in practice */
    memset(c, 0, sizeof *c);
    c->dst = *dst;
    c->how = how;
    /* the copy's cipher: hxq_compact_crypto's, else the database's (a new
     * salt either way) */
    c->cfg = db->next_set ? db->next_cfg : db->cfg;
    if (db->next_set ? db->next_on : db->cr.on) {
        s = crypt_new(&c->cfg, &c->cr, new_major(db, 1));
        if (s != HXQ_OK) {
            hxq__wipe(c, sizeof *c);
            return s;
        }
    }
    s = c->cr.on ? new_index(db, cp_key_read, db, &c->nix)
                 : new_index(db, key_read_from, &c->dst, &c->nix);
    if (s == HXQ_OK) {
        c->major = new_major(db, c->cr.on);
        hxq__header_encode_enc(hdr, c->major, db->epoch + 1, c->cr.on); /* a new epoch */
        s = dst_append(&c->dst, hdr, sizeof hdr, &c->at);
        if (s == HXQ_OK && c->cr.on) {
            uint8_t key[HXQ_KEY_SIZE];
            key_record(&c->cr, hdr, key);
            s = dst_append(&c->dst, key, sizeof key, &c->at);
        }
        if (s != HXQ_OK)
            drop_index(db, c->nix);
    }
    if (s != HXQ_OK) {
        hxq__wipe(c, sizeof *c);
        return s;
    }
    c->on = 1;
    c->mark = db->end;
    c->pos = HXQ_HEADER_SIZE;
    return HXQ_OK;
}

/*
 * The live PUT at `off` written to the copy as a new record of the copy's
 * kind: decompressed, for a copy that does not compress; compressed, for
 * one that does, a plain value from compress_min on that saves a
 * sixteenth (else plain). The value is read whole (its CRC checked, a
 * compressed one decoded); memory is taken before anything is appended,
 * so HXQ_E_NOMEM appends nothing. *svlen: the new record's vlen.
 */
static hxq_status cp_rewrite(hxq_db *db, uint64_t off, const uint8_t hdr[HXQ_RECORD_HEADER_SIZE],
                             const hxq_record *r, int squeeze, uint32_t *svlen)
{
    compaction *c = &db->cp;
    uint8_t *plain, *packed = NULL, flags = 0;
    uint8_t pre[HXQ_EXPIRY_SIZE]; /* an expiry, kept */
    uint32_t prelen = 0;
    size_t pcap = 0, packed_cap = 0;
    const uint8_t *val;
    uint32_t len = 0, vl;
    hxq_status s = value_len(db, off, r, &len);
    if (s != HXQ_OK)
        return s;
    if (r->flags & HXQ_REC_EXPIRES) {
        prelen = HXQ_EXPIRY_SIZE;
        flags = HXQ_REC_EXPIRES;
    }
    pcap = len ? len : 1;
    plain = (uint8_t *)hxq__alloc(&db->mem, pcap);
    if (!plain)
        return HXQ_E_NOMEM;
    val = plain;
    vl = len;
    if (squeeze) {
        size_t limit = (size_t)len - len / 16 - 4;
        packed_cap = limit + 4;
        packed = (uint8_t *)hxq__alloc(&db->mem, packed_cap);
        if (!packed) {
            hxq__free(&db->mem, plain, pcap);
            return HXQ_E_NOMEM;
        }
    }
    s = read_value(db, off, hdr, r, plain, len, db->keybuf, pre);
    if (s == HXQ_OK && squeeze) {
        size_t got = 0;
        if (hxq__lz_encode(db->lz, plain, len, packed + 4, packed_cap - 4, &got) == 0) {
            hxq__put_u32(packed, len);
            val = packed;
            vl = (uint32_t)(got + 4);
            flags |= HXQ_REC_COMPRESSED;
        }
    }
    if (s == HXQ_OK) {
        dst_sink sink;
        sink.dst = &c->dst;
        sink.at = &c->at;
        s = write_record(&c->cfg, &c->cr, &c->dst, dst_put, &sink, c->at, HXQ_OP_PUT, flags, 0,
                         db->keybuf, r->klen, pre, prelen, val, vl);
    }
    hxq__free(&db->mem, plain, pcap);
    hxq__free(&db->mem, packed, packed_cap);
    *svlen = prelen + vl + (c->cr.on ? HXQ_SEAL : 0);
    return s;
}

/* A DELETE of the key in db->keybuf onto the copy (as its kind: encrypted
 * or not). */
static hxq_status cp_delete(hxq_db *db, uint32_t klen)
{
    compaction *c = &db->cp;
    dst_sink sink;
    sink.dst = &c->dst;
    sink.at = &c->at;
    return write_record(&c->cfg, &c->cr, &c->dst, dst_put, &sink, c->at, HXQ_OP_DELETE, 0, 0, db->keybuf,
                        klen, NULL, 0, NULL, 0);
}

/*
 * The live PUT at `off` onto a copy (dst, its size *at) as it is stored
 * (compressed or not, with its expiry), but sealed as the copy's records
 * are (cfg, cr): decrypted from the log, if it is encrypted; encrypted
 * under the copy's key, if it is. The key (into db->keybuf again) and the
 * stored value (into memory taken before anything is appended) are checked
 * whole, CRC and tag, by the reading that gives them. *svlen: the new record's
 * vlen.
 */
static hxq_status reseal(hxq_db *db, uint64_t off, const uint8_t hdr[HXQ_RECORD_HEADER_SIZE],
                         const hxq_record *r, const hxq_crypto *cfg, crypt *cr,
                         hxq_storage *dst, uint64_t *at, uint32_t *svlen)
{
    uint32_t own = r->vlen - r->seal;
    size_t cap = own ? own : 1;
    uint8_t *val;
    dst_sink sink;
    rec_sum m;
    hxq_status s;
    val = (uint8_t *)hxq__alloc(&db->mem, cap);
    if (!val)
        return HXQ_E_NOMEM;
    s = sum_begin(&m, db, off, hdr, r);
    if (s == HXQ_OK)
        s = sum_read(&m, db->keybuf, r->klen);
    if (s == HXQ_OK && own)
        s = sum_read(&m, val, own);
    if (s == HXQ_OK)
        s = sum_end(&m);
    sink.dst = dst;
    sink.at = at;
    if (s == HXQ_OK)
        s = write_record(cfg, cr, dst, dst_put, &sink, *at, HXQ_OP_PUT, r->flags, 0, db->keybuf,
                         r->klen, NULL, 0, val, own);
    hxq__wipe(val, own);
    hxq__free(&db->mem, val, cap);
    *svlen = own + (cr->on ? HXQ_SEAL : 0);
    return s;
}

/* reseal onto a compaction's copy. */
static hxq_status cp_reseal(hxq_db *db, uint64_t off, const uint8_t hdr[HXQ_RECORD_HEADER_SIZE],
                            const hxq_record *r, uint32_t *svlen)
{
    compaction *c = &db->cp;
    return reseal(db, off, hdr, r, &c->cfg, &c->cr, &c->dst, &c->at, svlen);
}

/*
 * The old log's record at c->pos onto the copy, if it belongs there: a
 * PUT the key index still points at (the key's newest value); a DELETE
 * at or after the mark of a key the copy holds and the database no longer
 * does (one written since the compaction began). Room in the copy's index
 * first, so HXQ_E_NOMEM leaves the record for the next step. *size: the
 * record's size in the old log.
 */
static hxq_status cp_record(hxq_db *db, uint64_t *size)
{
    compaction *c = &db->cp;
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    uint64_t off = c->pos, live, rec = c->at;
    hxq_status s = read_header(db, off, hdr, &r);
    if (s != HXQ_OK)
        return s;
    if (r.op == HXQ_OP_SYNC) {
        *size = msize(db);
        return HXQ_OK;
    }
    *size = HXQ_RECORD_HEADER_SIZE + (uint64_t)r.klen + r.vlen;
    if (r.op != HXQ_OP_PUT && !(r.op == HXQ_OP_DELETE && off >= c->mark))
        return HXQ_OK; /* COMMIT, CHECKPOINT, an old DELETE */
    s = st_read(db, off + HXQ_RECORD_HEADER_SIZE, db->keybuf, r.klen);
    if (s == HXQ_OK)
        s = pay_xor(db, off, &r, 0, db->keybuf, r.klen); /* (its record is checked when copied) */
    if (s == HXQ_OK)
        s = hxq__index_find(db->ix, db->keybuf, r.klen, &live);
    if (s != HXQ_OK && s != HXQ_NOT_FOUND)
        return s;
    if (r.op == HXQ_OP_PUT) {
        /* a record of another kind than the copy's is rewritten: a copy
         * that compresses squeezes plain values, one that does not
         * decompresses */
        int squeeze = c->major >= HXQ_FORMAT_COMPRESSED && db->lz &&
                      !(r.flags & HXQ_REC_COMPRESSED) &&
                      r.vlen - r.seal >= db->opt.compress_min && r.vlen - r.seal >= 16;
        int unsqueeze = c->major < HXQ_FORMAT_COMPRESSED && (r.flags & HXQ_REC_COMPRESSED);
        uint32_t sv = r.vlen;
        if (s == HXQ_NOT_FOUND || live != off)
            return HXQ_OK; /* deleted, or overwritten later */
        s = leave_out_expired(db, off, hdr, &r);
        if (s == HXQ_NOT_FOUND) { /* expired: left out, as a delete would be */
            c->dropped++;
            s = hxq__index_find(c->nix, db->keybuf, r.klen, NULL);
            if (s == HXQ_NOT_FOUND)
                return HXQ_OK;
            if (s == HXQ_OK) { /* the copy has an older value (copied before
                                  this was written): a delete for it */
                s = cp_delete(db, r.klen);
                if (s != HXQ_OK)
                    return s == HXQ_E_NOMEM && cp_cut(db, rec) != HXQ_OK ? HXQ_E_IO : s;
                s = hxq__index_delete(c->nix, db->keybuf, r.klen);
            }
            return s;
        }
        if (s != HXQ_OK)
            return s;
        s = hxq__index_reserve(c->nix, hxq__index_count(c->nix) + 1);
        if (s == HXQ_OK)
            s = squeeze || unsqueeze  ? cp_rewrite(db, off, hdr, &r, squeeze, &sv)
                : db->cr.on || c->cr.on ? cp_reseal(db, off, hdr, &r, &sv)
                                        : copy_record(db, off, hdr, &r, &c->dst, &c->at);
        if (s != HXQ_OK)
            return s == HXQ_E_NOMEM && cp_cut(db, rec) != HXQ_OK ? HXQ_E_IO : s;
        return hxq__index_put(c->nix, db->keybuf, r.klen, rec, sv);
    }
    /* a DELETE written since the compaction began */
    if (s == HXQ_OK)
        return HXQ_OK; /* written again after it: that record will come */
    s = hxq__index_find(c->nix, db->keybuf, r.klen, NULL);
    if (s == HXQ_NOT_FOUND)
        return HXQ_OK; /* the copy never had it */
    if (s == HXQ_OK && (s = db->cr.on || c->cr.on ? cp_delete(db, r.klen)
                                                  : copy_record(db, off, hdr, &r, &c->dst, &c->at)) !=
                           HXQ_OK)
        return s == HXQ_E_NOMEM && cp_cut(db, rec) != HXQ_OK ? HXQ_E_IO : s;
    if (s == HXQ_OK)
        s = hxq__index_delete(c->nix, db->keybuf, r.klen);
    return s;
}

/* The copy has every record: its ordered index (HXQ_OPEN_ORDERED), then a
 * checkpoint, its marker and a sync, and the switch. HXQ_E_NOMEM before
 * anything is written leaves the compaction where it was. */
static hxq_status cp_finish(hxq_db *db)
{
    compaction *c = &db->cp;
    hxq_ordered *nord = NULL;
    uint8_t buf[HXQ_SYNC_MAX_SIZE];
    uint64_t ck = 0, cksize = 0, at0 = c->at;
    int switched = 0;
    hxq_status s = c->cr.on ? new_ord(db, c->nix, cp_key_read, db, &nord)
                            : new_ord(db, c->nix, key_read_from, &c->dst, &nord);
    if (s == HXQ_E_NOMEM)
        return s;
    if (s == HXQ_OK) { /* a checkpoint of the copy at its end */
        dst_sink sink;
        uint64_t at = c->at;
        sink.dst = &c->dst;
        sink.at = &c->at;
        db->section_copy = 1; /* (the section saves no index: offsets differ) */
        s = ckpt_write(db, c->nix, at, db->last_txn, dst_put, &sink, &cksize,
                       db->docs == 1 ? db->section : NULL, db->section_ctx, &c->cfg, &c->cr, &c->dst);
        db->section_copy = 0;
        if (s == HXQ_OK) {
            ck = at;
        } else if (s == HXQ_E_TOO_LARGE) { /* nothing written: opens scan */
            s = HXQ_OK;
            cksize = 0;
        }
    }
    if (s == HXQ_OK) {
        hxq__sync_encode_m(buf, c->major, c->at, ck);
        s = fixed_seal(&c->cfg, &c->cr, &c->dst, buf, hxq__sync_size(c->major), c->at);
    }
    if (s == HXQ_OK) {
        s = dst_append(&c->dst, buf, hxq__sync_size(c->major), &c->at);
    }
    if (s == HXQ_OK)
        s = st_status(c->dst.sync(c->dst.ctx));
    /* every live key copied, but those left out as expired (one written
     * again since is copied, and counted among them too) */
    if (s == HXQ_OK && (hxq__index_count(c->nix) > hxq__index_count(db->ix) ||
                        hxq__index_count(c->nix) + c->dropped < hxq__index_count(db->ix)))
        s = HXQ_E_CORRUPT; /* a live key's record was not where the index said */
    if (s == HXQ_E_NOMEM && cp_cut(db, at0) == HXQ_OK) { /* (a RAM copy growing) */
        hxq__ord_free(nord);
        return s; /* the next step finishes it */
    }
    if (s != HXQ_OK) {
        hxq__ord_free(nord);
        cp_abort(db);
        return s;
    }
    if (c->how != ST_FILE) { /* the copy is the handle's storage now */
        hxq_storage old = db->st;
        db->st = c->dst;
        take_index(db, c->nix, nord, c->at, ck, cksize);
        if (c->how == ST_CUSTOM)
            db->kind = ST_CUSTOM;
        memset(c, 0, sizeof *c);
        old.close(old.ctx);
        return HXQ_OK;
    }
    s = hxq__file_compact_commit(&db->st, &c->dst, &switched);
    if (switched == 0) { /* the old file is still the database */
        hxq__ord_free(nord);
        if (s != HXQ_OK) {
            cp_abort(db);
            return s;
        }
        drop_index(db, c->nix); /* (never: a commit that did not switch failed) */
        memset(c, 0, sizeof *c);
        return s;
    }
    if (switched < 0) { /* neither file is usable (Windows) */
        drop_index(db, c->nix);
        hxq__ord_free(nord);
        memset(c, 0, sizeof *c);
        db->failed = 1;
        return s;
    }
    /* Renamed: the new file is the database, even if its directory sync
     * failed; then whether the rename survives a crash is unknown. */
    take_index(db, c->nix, nord, c->at, ck, cksize);
    memset(c, 0, sizeof *c);
    if (s != HXQ_OK)
        db->failed = 1;
    return s;
}

static hxq_status step(hxq_db *db, uint64_t budget, int *done)
{
    compaction *c = &db->cp;
    uint64_t used = 0;
    hxq_status s = HXQ_OK;
    *done = 0;
    while (c->pos < db->end && used < budget) {
        uint64_t size = 0;
        s = cp_record(db, &size);
        if (s != HXQ_OK)
            break;
        c->pos += size;
        c->copied += size;
        used += size;
    }
    if (s == HXQ_OK && c->pos >= db->end) {
        s = cp_finish(db);
        *done = s == HXQ_OK;
        return s;
    }
    if (s != HXQ_OK && s != HXQ_E_NOMEM)
        cp_abort(db); /* the copy cannot be trusted now */
    return s;
}

hxq_status hxq__compact_begin_raw(hxq_db *db, const hxq_storage *dst)
{
    hxq_storage tmp;
    uint64_t size = 1;
    hxq_status s = compact_check(db);
    if (s != HXQ_OK)
        return s;
    if (db->cp.on)
        return HXQ_E_BUSY; /* one at a time */
    if (dst) {
        if (!dst->read || !dst->append || !dst->size || !dst->sync || !dst->truncate ||
            !dst->close)
            return HXQ_E_INVALID;
        s = st_status(dst->size(dst->ctx, &size));
        if (s != HXQ_OK)
            return s;
        if (size != 0)
            return HXQ_E_INVALID;
        return cp_begin(db, dst, ST_CUSTOM);
    }
    if (db->kind == ST_RAM) {
        s = hxq_storage_ram(&db->mem.a, &tmp);
        if (s == HXQ_OK && (s = cp_begin(db, &tmp, ST_RAM)) != HXQ_OK)
            tmp.close(tmp.ctx);
        return s;
    }
    if (db->kind != ST_FILE)
        return HXQ_E_INVALID; /* a custom storage: hxq_compact_begin_to */
    s = hxq__file_compact_begin(&db->st, &tmp);
    if (s == HXQ_OK && (s = cp_begin(db, &tmp, ST_FILE)) != HXQ_OK)
        hxq__file_compact_abort(&db->st, &tmp);
    return s;
}

hxq_status hxq__compact_step_raw(hxq_db *db, uint64_t budget, int *done)
{
    int d = 0;
    hxq_status s;
    if (done)
        *done = 0;
    if (!db || budget == 0)
        return HXQ_E_INVALID;
    if (!db->cp.on)
        return HXQ_E_INVALID; /* none in progress */
    s = compact_check(db);
    if (s != HXQ_OK)
        return s;
    s = step(db, budget, &d);
    if (done)
        *done = d;
    return s;
}

hxq_status hxq__compact_abort_raw(hxq_db *db)
{
    if (!db || !db->cp.on)
        return HXQ_E_INVALID;
    cp_abort(db);
    return HXQ_OK;
}

/* Begin, then one step to the end; anything short of done is undone. */
static hxq_status compact_all(hxq_db *db, const hxq_storage *dst)
{
    int done = 0;
    hxq_status s = hxq__compact_begin_raw(db, dst);
    if (s != HXQ_OK)
        return s;
    s = step(db, UINT64_MAX, &done);
    if (db->cp.on) /* (HXQ_E_NOMEM: still in progress) */
        cp_abort(db);
    return s;
}

hxq_status hxq__compact_to_raw(hxq_db *db, const hxq_storage *dst)
{
    if (!dst)
        return HXQ_E_INVALID;
    return compact_all(db, dst);
}

hxq_status hxq__compact_raw(hxq_db *db)
{
    return compact_all(db, NULL);
}

hxq_status hxq_compact(hxq_db *db)
{
    if (db && db->docs)
        return HXQ_E_BUSY; /* hxq_docs_compact: the docs handle must know */
    return hxq__compact_raw(db);
}

hxq_status hxq_compact_to(hxq_db *db, const hxq_storage *dst)
{
    if (db && db->docs)
        return HXQ_E_BUSY;
    return hxq__compact_to_raw(db, dst);
}

hxq_status hxq_compact_crypto(hxq_db *db, const hxq_crypto *to)
{
    if (!db)
        return HXQ_E_INVALID;
    if (db->readonly)
        return HXQ_E_READONLY;
    if (db->cp.on)
        return HXQ_E_BUSY; /* (its copy is of the kind it began with) */
    if (to && !hxq__reserved_ok(to->reserved, sizeof to->reserved / sizeof *to->reserved))
        return HXQ_E_INVALID;
    hxq__wipe(&db->next_cfg, sizeof db->next_cfg);
    if (to)
        db->next_cfg = *to;
    db->next_set = 1;
    db->next_on = to != NULL;
    return HXQ_OK;
}

hxq_status hxq_compact_begin(hxq_db *db)
{
    if (db && db->docs)
        return HXQ_E_BUSY; /* hxq_docs_compact_begin (milestone 32) */
    return hxq__compact_begin_raw(db, NULL);
}

hxq_status hxq_compact_begin_to(hxq_db *db, const hxq_storage *dst)
{
    if (!dst)
        return HXQ_E_INVALID;
    if (db && db->docs)
        return HXQ_E_BUSY;
    return hxq__compact_begin_raw(db, dst);
}

hxq_status hxq_compact_step(hxq_db *db, uint64_t budget, int *done)
{
    if (db && db->docs) {
        if (done)
            *done = 0;
        return HXQ_E_BUSY;
    }
    return hxq__compact_step_raw(db, budget, done);
}

hxq_status hxq_compact_abort(hxq_db *db)
{
    return hxq__compact_abort_raw(db);
}

/* ---- copies of a snapshot ----------------------------------------------------- */

static const uint8_t SNAP_POSKEY[2] = { 0, 'r' }; /* a replica's position (hxq_feed.c) */

static void snap_copy_drop(hxq_snap *sn)
{
    if (!sn->copy.on)
        return;
    drop_index(sn->db, sn->copy.nix);
    sn->copy.dst.truncate(sn->copy.dst.ctx, 0); /* best effort: given back empty */
    hxq__wipe(&sn->copy.cr, sizeof sn->copy.cr);
    memset(&sn->copy, 0, sizeof sn->copy);
}

/* Key reads of an encrypted snapshot's copy (ctx: the snapshot). */
static hxq_status snap_key_read(void *ctx, uint64_t off, uint32_t pos, void *buf, uint32_t n)
{
    hxq_snap *sn = (hxq_snap *)ctx;
    return log_key_read(&sn->copy.dst, &sn->copy.cr, off, pos, buf, n);
}

static int is_poskey(const uint8_t *k, uint32_t kl)
{
    return kl == sizeof SNAP_POSKEY && memcmp(k, SNAP_POSKEY, sizeof SNAP_POSKEY) == 0;
}

hxq_status hxq_snap_copy_begin(hxq_snap *sn, const hxq_storage *dst)
{
    hxq_db *db;
    uint8_t hdr[HXQ_HEADER_SIZE + HXQ_KEY_SIZE];
    uint64_t size = 1, here = 0;
    size_t hlen = HXQ_HEADER_SIZE;
    hxq_status s;
    if (!sn || !dst || !dst->read || !dst->append || !dst->size || !dst->sync ||
        !dst->truncate || !dst->close)
        return HXQ_E_INVALID;
    if (sn->copy.on)
        return HXQ_E_BUSY;
    db = sn->db;
    if (db->failed)
        return HXQ_E_IO;
    s = st_status(dst->size(dst->ctx, &size));
    if (s != HXQ_OK)
        return s;
    if (size != 0)
        return HXQ_E_INVALID;
    sn->copy.dst = *dst;
    if (db->cr.on) { /* encrypted as the database is, under a salt of its own */
        s = crypt_new(&db->cfg, &sn->copy.cr, db->major);
        if (s != HXQ_OK) {
            memset(&sn->copy, 0, sizeof sn->copy);
            return s;
        }
    }
    s = db->cr.on ? new_index(db, snap_key_read, sn, &sn->copy.nix)
                  : new_index(db, key_read_from, &sn->copy.dst, &sn->copy.nix);
    if (s != HXQ_OK) {
        hxq__wipe(&sn->copy.cr, sizeof sn->copy.cr);
        memset(&sn->copy, 0, sizeof sn->copy);
        return s;
    }
    /* the records as they are: a compressing database's copy is 5.0 */
    sn->copy.major = db->major >= HXQ_FORMAT_COMPRESSED ? db->major : HXQ_FORMAT_MAJOR;
    hxq__header_encode_enc(hdr, sn->copy.major, 0, db->cr.on);
    if (db->cr.on) {
        key_record(&sn->copy.cr, hdr, hdr + HXQ_HEADER_SIZE);
        hlen += HXQ_KEY_SIZE;
    }
    s = dst_append(&sn->copy.dst, hdr, hlen, &here);
    if (s != HXQ_OK) {
        drop_index(db, sn->copy.nix);
        sn->copy.dst.truncate(sn->copy.dst.ctx, 0);
        hxq__wipe(&sn->copy.cr, sizeof sn->copy.cr);
        memset(&sn->copy, 0, sizeof sn->copy);
        return s;
    }
    sn->copy.on = 1;
    sn->copy.at = here;
    sn->copy.pos = HXQ_HEADER_SIZE;
    sn->copy.keys = sn->count;
    return HXQ_OK;
}

/* A record of the snapshot's view onto the copy, if live in it. With a
 * position (a synced snapshot), the copy is a replica at it: an old
 * position key is left out, the new one written at the end. */
static hxq_status snap_copy_record(hxq_snap *sn, uint64_t *size)
{
    hxq_db *db = sn->db;
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    uint64_t off = sn->copy.pos, live, rec = sn->copy.at;
    uint32_t sv = 0;
    hxq_status s = read_header(db, off, hdr, &r);
    if (s != HXQ_OK)
        return s;
    if (r.op == HXQ_OP_SYNC) {
        *size = msize(db);
        return HXQ_OK;
    }
    *size = HXQ_RECORD_HEADER_SIZE + (uint64_t)r.klen + r.vlen;
    if (r.op != HXQ_OP_PUT)
        return HXQ_OK;
    s = st_read(db, off + HXQ_RECORD_HEADER_SIZE, db->keybuf, r.klen);
    if (s == HXQ_OK)
        s = pay_xor(db, off, &r, 0, db->keybuf, r.klen); /* (checked when copied) */
    if (s == HXQ_OK)
        s = snap_find(sn, db->keybuf, r.klen, &live);
    if (s == HXQ_NOT_FOUND || (s == HXQ_OK && live != off))
        return HXQ_OK; /* not the snapshot's */
    if (s != HXQ_OK)
        return s;
    if (sn->synced && is_poskey(db->keybuf, r.klen)) {
        sn->copy.keys--; /* replaced by the snapshot's own position */
        return HXQ_OK;
    }
    s = leave_out_expired(db, off, hdr, &r);
    if (s == HXQ_NOT_FOUND) {
        sn->copy.keys--; /* expired: left out */
        return HXQ_OK;
    }
    if (s != HXQ_OK)
        return s;
    s = hxq__index_reserve(sn->copy.nix, hxq__index_count(sn->copy.nix) + 1);
    if (s != HXQ_OK)
        return s; /* nothing appended */
    sv = r.vlen;
    s = db->cr.on ? reseal(db, off, hdr, &r, &db->cfg, &sn->copy.cr, &sn->copy.dst,
                           &sn->copy.at, &sv)
                  : copy_record(db, off, hdr, &r, &sn->copy.dst, &sn->copy.at);
    if (s != HXQ_OK) {
        if (s == HXQ_E_NOMEM && sn->copy.at != rec) { /* cut back: retried next step */
            if (sn->copy.dst.truncate(sn->copy.dst.ctx, rec) != 0)
                return HXQ_E_IO;
            sn->copy.at = rec;
        }
        return s;
    }
    return hxq__index_put(sn->copy.nix, db->keybuf, r.klen, rec, sv);
}

/* The end: the position key (a synced snapshot), a checkpoint, a marker,
 * a sync. NOMEM before anything is appended leaves the copy where it was. */
static hxq_status snap_copy_finish(hxq_snap *sn)
{
    hxq_db *db = sn->db;
    uint8_t buf[HXQ_SYNC_MAX_SIZE > HXQ_RECORD_HEADER_SIZE + 16 ? HXQ_SYNC_MAX_SIZE
                                                                 : HXQ_RECORD_HEADER_SIZE + 16];
    uint64_t at0 = sn->copy.at, ck = 0, cksize = 0;
    hxq_status s = HXQ_OK;
    dst_sink sink;
    if (sn->synced) { /* the copy is a replica at the snapshot's position */
        uint8_t val[16];
        uint64_t rec = sn->copy.at;
        hxq__put_u64(val, sn->epoch);
        hxq__put_u64(val + 8, sn->end);
        s = hxq__index_reserve(sn->copy.nix, hxq__index_count(sn->copy.nix) + 1);
        sink.dst = &sn->copy.dst;
        sink.at = &sn->copy.at;
        if (s == HXQ_OK)
            s = write_record(&db->cfg, &sn->copy.cr, &sn->copy.dst, dst_put, &sink, sn->copy.at, HXQ_OP_PUT, 0,
                             0, SNAP_POSKEY, sizeof SNAP_POSKEY, NULL, 0, val, 16);
        if (s == HXQ_OK)
            s = hxq__index_put(sn->copy.nix, SNAP_POSKEY, sizeof SNAP_POSKEY, rec,
                               16 + (sn->copy.cr.on ? HXQ_SEAL : 0));
        if (s == HXQ_OK)
            sn->copy.keys++;
    }
    if (s == HXQ_OK) {
        sink.dst = &sn->copy.dst;
        sink.at = &sn->copy.at;
        ck = sn->copy.at;
        /* not the store's documents section, which describes now: the
         * snapshot's, when a document snapshot gives one */
        s = ckpt_write(db, sn->copy.nix, ck, db->last_txn, dst_put, &sink, &cksize,
                       sn->copy.sec, sn->copy.sec_ctx, sn->copy.cr.on ? &db->cfg : NULL,
                       sn->copy.cr.on ? &sn->copy.cr : NULL, &sn->copy.dst);
        if (s == HXQ_E_TOO_LARGE) { /* nothing written: opens scan */
            s = HXQ_OK;
            ck = 0;
        }
    }
    if (s == HXQ_OK) {
        hxq__sync_encode_m(buf, sn->copy.major, sn->copy.at, ck);
        s = fixed_seal(&db->cfg, &sn->copy.cr, &sn->copy.dst, buf,
                       hxq__sync_size(sn->copy.major), sn->copy.at);
    }
    if (s == HXQ_OK) {
        s = dst_append(&sn->copy.dst, buf, hxq__sync_size(sn->copy.major), &sn->copy.at);
    }
    if (s == HXQ_OK)
        s = st_status(sn->copy.dst.sync(sn->copy.dst.ctx));
    if (s == HXQ_OK && hxq__index_count(sn->copy.nix) != sn->copy.keys)
        s = HXQ_E_CORRUPT; /* a live key's record was not where the view said */
    if (s == HXQ_E_NOMEM) {
        if (sn->copy.dst.truncate(sn->copy.dst.ctx, at0) == 0) {
            sn->copy.at = at0;
            if (sn->synced && hxq__index_find(sn->copy.nix, SNAP_POSKEY, 2, NULL) == HXQ_OK) {
                hxq__index_delete(sn->copy.nix, SNAP_POSKEY, 2);
                sn->copy.keys--;
            }
            return s; /* the next step finishes it */
        }
        s = HXQ_E_IO;
    }
    if (s != HXQ_OK) {
        snap_copy_drop(sn);
        return s;
    }
    drop_index(db, sn->copy.nix); /* done: the copy is the caller's, whole and synced */
    hxq__wipe(&sn->copy.cr, sizeof sn->copy.cr);
    memset(&sn->copy, 0, sizeof sn->copy);
    return HXQ_OK;
}

hxq_status hxq_snap_copy_step(hxq_snap *sn, uint64_t budget, int *done)
{
    uint64_t used = 0;
    hxq_status s = HXQ_OK;
    if (done)
        *done = 0;
    if (!sn || budget == 0 || !sn->copy.on)
        return HXQ_E_INVALID;
    if (sn->db->failed)
        return HXQ_E_IO;
    while (sn->copy.pos < sn->end && used < budget) {
        uint64_t size = 0;
        s = snap_copy_record(sn, &size);
        if (s != HXQ_OK)
            break;
        sn->copy.pos += size;
        used += size;
    }
    if (s == HXQ_OK && sn->copy.pos >= sn->end) {
        s = snap_copy_finish(sn);
        if (s == HXQ_OK && done)
            *done = 1;
        return s;
    }
    if (s != HXQ_OK && s != HXQ_E_NOMEM)
        snap_copy_drop(sn);
    return s;
}

hxq_status hxq_snap_copy_abort(hxq_snap *sn)
{
    if (!sn || !sn->copy.on)
        return HXQ_E_INVALID;
    snap_copy_drop(sn);
    return HXQ_OK;
}

hxq_status hxq__snap_copy_begin_sec(hxq_snap *sn, const hxq_storage *dst, hxq__section_fn fn,
                                    void *ctx)
{
    hxq_status s = hxq_snap_copy_begin(sn, dst);
    if (s == HXQ_OK) {
        sn->copy.sec = fn;
        sn->copy.sec_ctx = ctx;
    }
    return s;
}

hxq_status hxq_snap_copy_to(hxq_snap *sn, const hxq_storage *dst)
{
    int done = 0;
    hxq_status s = hxq_snap_copy_begin(sn, dst);
    if (s != HXQ_OK)
        return s;
    s = hxq_snap_copy_step(sn, UINT64_MAX, &done);
    if (sn->copy.on) /* (HXQ_E_NOMEM: still in progress) */
        snap_copy_drop(sn);
    return s;
}

/* ---- for the documents layer (hxq_internal.h) ------------------------------------ */

hxq_status hxq__db_attach(hxq_db *db, int delta)
{
    if (!db)
        return HXQ_E_INVALID;
    if (delta > 0) {
        if (db->docs == (uint32_t)-1 || db->txn)
            return HXQ_E_BUSY;
        db->docs++;
    } else if (db->docs) {
        db->docs--;
    }
    return HXQ_OK;
}

void hxq__db_set_section(hxq_db *db, hxq__section_fn fn, void *ctx)
{
    db->section = fn;
    db->section_ctx = ctx;
}

void hxq__db_unset_section(hxq_db *db, void *ctx)
{
    if (db->section_ctx == ctx) {
        db->section = NULL;
        db->section_ctx = NULL;
    }
}

int hxq__db_notes(hxq_db *db, const hxq__note **notes, size_t *n)
{
    *notes = db->notes;
    *n = db->nnotes;
    return db->notes_ok;
}

void hxq__db_notes_drop(hxq_db *db)
{
    notes_drop(db);
}

int hxq__db_section(const hxq_db *db, uint64_t *off, uint32_t *len)
{
    *off = db->sec_off;
    *len = db->sec_len;
    return db->sec_len != 0;
}

const uint8_t *hxq__db_section_bytes(const hxq_db *db)
{
    return db->sec_len ? db->sec_bytes : NULL;
}

hxq_status hxq__db_read_bytes(hxq_db *db, uint64_t off, void *buf, size_t n)
{
    if (db->failed)
        return HXQ_E_IO;
    if (off > db->end || n > db->end - off)
        return HXQ_E_CORRUPT;
    return st_read(db, off, buf, n);
}

hxq_status hxq__db_rec_check(hxq_db *db, uint64_t off, const uint8_t hdr[HXQ_RECORD_HEADER_SIZE],
                             const hxq_record *r, uint8_t *key)
{
    if (db->failed)
        return HXQ_E_IO;
    if (off < HXQ_HEADER_SIZE || off > db->end ||
        HXQ_RECORD_HEADER_SIZE + (uint64_t)r->klen + r->vlen > db->end - off)
        return HXQ_E_CORRUPT;
    if (r->op == HXQ_OP_CHECKPOINT) { /* its CRC: its seal is ckpt_read's to check */
        hxq_record c = *r;
        c.seal = 0;
        return rec_check(db, off, hdr, &c, NULL);
    }
    return rec_check(db, off, hdr, r, key);
}

hxq_status hxq__db_record_key(hxq_db *db, uint64_t off, int *op, uint8_t *key,
                              uint32_t *klen)
{
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    hxq_status s;
    if (db->failed)
        return HXQ_E_IO;
    if (off < HXQ_HEADER_SIZE || off >= db->end)
        return HXQ_E_CORRUPT;
    s = read_header(db, off, hdr, &r);
    if (s != HXQ_OK)
        return s;
    if (r.op != HXQ_OP_PUT && r.op != HXQ_OP_DELETE)
        return HXQ_E_CORRUPT;
    s = rec_check(db, off, hdr, &r, key);
    *op = r.op;
    *klen = r.klen;
    return s;
}

uint32_t hxq__db_attached(const hxq_db *db)
{
    return db->docs;
}

hxq_mem *hxq__db_mem(hxq_db *db)
{
    return &db->mem;
}

void hxq__db_limits(const hxq_db *db, uint32_t *max_key, uint32_t *max_value)
{
    *max_key = db->opt.max_key_len;
    *max_value = db->opt.max_value_len;
}

hxq_status hxq__db_offset(hxq_db *db, const void *key, uint32_t klen, uint64_t *off)
{
    return hxq__index_find(db->ix, key, klen, off);
}

static hxq_status read_at(hxq_db *db, uint64_t off, uint8_t *key, uint32_t *klen,
                          void *val, uint32_t cap, uint32_t *vlen, int live);

hxq_status hxq__db_read_at(hxq_db *db, uint64_t off, uint8_t *key, uint32_t *klen,
                           void *val, uint32_t cap, uint32_t *vlen)
{
    return read_at(db, off, key, klen, val, cap, vlen, 0);
}

hxq_status hxq__db_read_live_at(hxq_db *db, uint64_t off, uint8_t *key, uint32_t *klen,
                                void *val, uint32_t cap, uint32_t *vlen)
{
    return read_at(db, off, key, klen, val, cap, vlen, 1);
}

hxq_status hxq__db_expiry_at(hxq_db *db, uint64_t off, uint64_t *at)
{
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    hxq_status s = read_header(db, off, hdr, &r);
    *at = 0;
    return s == HXQ_OK && (r.flags & HXQ_REC_EXPIRES) ? checked_expiry(db, off, hdr, &r, at) : s;
}

int hxq__db_has_clock(const hxq_db *db)
{
    return db->opt.clock != NULL;
}

static hxq_status read_at(hxq_db *db, uint64_t off, uint8_t *key, uint32_t *klen,
                          void *val, uint32_t cap, uint32_t *vlen, int live)
{
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    uint32_t len = 0;
    hxq_status s;
    if (db->failed)
        return HXQ_E_IO;
    if (off < HXQ_HEADER_SIZE || off >= db->end)
        return HXQ_E_CORRUPT;
    s = read_header(db, off, hdr, &r);
    if (s != HXQ_OK)
        return s;
    if (r.op != HXQ_OP_PUT)
        return HXQ_E_CORRUPT;
    s = value_len(db, off, &r, &len);
    if (s != HXQ_OK)
        return s;
    *vlen = len;
    if (len > cap || (len && !val))
        return HXQ_E_TOO_LARGE;
    s = read_value(db, off, hdr, &r, val, len, key, NULL);
    if (s == HXQ_OK && live)
        s = hide_expired(db, off, hdr, &r); /* (its CRC again, only if expired) */
    if (s == HXQ_OK)
        *klen = r.klen;
    return s;
}

hxq_status hxq__db_feed_view(hxq_db *db, uint64_t *epoch, uint64_t *synced)
{
    if (db->failed)
        return HXQ_E_IO;
    if (db->major < 2)
        return HXQ_E_FORMAT; /* no markers: nothing says what is synced */
    *epoch = db->epoch;
    *synced = db->synced;
    return HXQ_OK;
}

hxq_status hxq__db_feeds(hxq_db *db, int delta)
{
    if (delta > 0 && db->feeds == (uint32_t)-1)
        return HXQ_E_BUSY;
    db->feeds = (uint32_t)((int64_t)db->feeds + delta);
    return HXQ_OK;
}

int hxq__db_section_is_copy(const hxq_db *db)
{
    return db->section_copy;
}

uint16_t hxq__db_section_major(const hxq_db *db)
{
    return db->section_copy ? db->cp.major : db->major;
}

hxq_status hxq__db_copy_offset(hxq_db *db, uint64_t off, uint8_t *key, uint32_t *klen,
                               uint64_t *noff)
{
    uint8_t hdr[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    uint64_t live;
    hxq_status s;
    if (!db->section_copy)
        return HXQ_E_INVALID;
    if (off < HXQ_HEADER_SIZE || off >= db->end)
        return HXQ_E_CORRUPT;
    s = read_header(db, off, hdr, &r); /* (its key and value bounded by the log) */
    if (s == HXQ_OK && r.op != HXQ_OP_PUT)
        s = HXQ_E_CORRUPT;
    if (s == HXQ_OK)
        s = st_read(db, off + HXQ_RECORD_HEADER_SIZE, key, r.klen);
    if (s == HXQ_OK)
        s = pay_xor(db, off, &r, 0, key, r.klen);
    if (s != HXQ_OK)
        return s;
    *klen = r.klen;
    /* no CRC (that would read the value): the key index must say this is
     * the key's live record, which the copy then has */
    s = hxq__index_find(db->ix, key, r.klen, &live);
    if (s == HXQ_OK && live != off)
        s = HXQ_E_CORRUPT;
    if (s == HXQ_OK)
        s = hxq__index_find(db->cp.nix, key, r.klen, noff);
    return s == HXQ_NOT_FOUND ? HXQ_E_CORRUPT : s;
}

uint16_t hxq__db_major(const hxq_db *db)
{
    return db->major;
}

int hxq__db_encrypted(const hxq_db *db)
{
    return db->enc;
}

hxq_status hxq__db_expiry(hxq_db *db, uint64_t off, const uint8_t hdr[HXQ_RECORD_HEADER_SIZE],
                          const hxq_record *r, uint64_t *at)
{
    *at = 0;
    if (!(r->flags & HXQ_REC_EXPIRES))
        return HXQ_OK;
    return checked_expiry(db, off, hdr, r, at);
}

hxq_status hxq__db_value_len(hxq_db *db, uint64_t off, const hxq_record *r, uint32_t *len)
{
    return value_len(db, off, r, len);
}

hxq_status hxq__db_value(hxq_db *db, uint64_t off, const uint8_t hdr[HXQ_RECORD_HEADER_SIZE],
                         const hxq_record *r, void *buf, uint32_t len)
{
    return read_value(db, off, hdr, r, buf, len, NULL, NULL);
}

int hxq__db_ordered(const hxq_db *db)
{
    return db->ord != NULL;
}

uint64_t hxq__iter_offset(const hxq_iter *it)
{
    return it->cur;
}
