/*
 * hxq_internal.h - shared by hxql's sources and its tests; not installed.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQ_INTERNAL_H
#define HXQ_INTERNAL_H

#include "hxql.h"

#define HXQ__STATUS_COUNT (HXQ_E_TYPE + 1) /* the last status; each has a name */

/* Are r[0..n), a public struct's reserved fields, all 0? */
int hxq__reserved_ok(const uint64_t *r, size_t n);

/*
 * The allocator a handle uses, copied in at open so the caller's
 * hxq_allocator need not outlive the call. All hxql allocation goes
 * through these four functions, never malloc directly.
 */
typedef struct hxq_mem
{
    hxq_allocator a;
} hxq_mem;

/* NULL = the malloc/realloc/free allocator. An allocator must set alloc,
 * realloc and free: HXQ_E_INVALID otherwise. */
hxq_status hxq__mem_init(hxq_mem *m, const hxq_allocator *a);

/* NULL for size 0 (without calling the allocator) or on failure. */
void *hxq__alloc(hxq_mem *m, size_t size);

/* count * size bytes; NULL without calling the allocator if that
 * overflows size_t or is 0. */
void *hxq__alloc_array(hxq_mem *m, size_t count, size_t size);

/* On failure returns NULL and p is untouched and still owned by the caller.
 * p may be NULL (old_size 0): then it is hxq__alloc. new_size 0 is invalid
 * here (returns NULL); free with hxq__free instead. */
void *hxq__realloc(hxq_mem *m, void *p, size_t old_size, size_t new_size);

/* p may be NULL. */
void hxq__free(hxq_mem *m, void *p, size_t size);

/* ---- on-disk format v1 (hxq_format.c; layout in docs/PLAN.md §4) ------- */

/* Little-endian, byte by byte: no alignment needed. */
void hxq__put_u16(uint8_t *p, uint16_t v);
void hxq__put_u32(uint8_t *p, uint32_t v);
void hxq__put_u64(uint8_t *p, uint64_t v);
uint16_t hxq__get_u16(const uint8_t *p);
uint32_t hxq__get_u32(const uint8_t *p);
uint64_t hxq__get_u64(const uint8_t *p);

/* CRC32C (Castagnoli). Start from 0; chaining calls equals one call over
 * the concatenation. */
uint32_t hxq__crc32c(uint32_t crc, const void *data, size_t n);

/* ---- the cipher (hxq_crypto.c, Phase 25): RFC 8439 on Monocypher ------------- */

#include "../third_party/monocypher/monocypher.h" /* (its names: hxq__mc_) */

void hxq__chacha20_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12],
                         uint8_t out[64]);
/* XOR ChaCha20's stream into buf, from byte pos of the stream that starts
 * at block 1 (block 0 is the AEAD's MAC key). */
void hxq__chacha20_xor(const uint8_t key[32], const uint8_t nonce[12], uint64_t pos,
                       uint8_t *buf, size_t n);
void hxq__hchacha20(const uint8_t key[32], const uint8_t nonce[16], uint8_t out[32]);

typedef hxq__mc_poly1305_ctx hxq__poly;

void hxq__poly_init(hxq__poly *p, const uint8_t key[32]);
void hxq__poly_update(hxq__poly *p, const uint8_t *m, size_t n);
void hxq__poly_finish(hxq__poly *p, uint8_t tag[16]);

/* The AEAD's tag in pieces: init with the associated data, then the
 * ciphertext in any chunks, then the tag. */
typedef struct hxq__aead
{
    hxq__poly poly;
    size_t aadlen;
    uint64_t ctlen;
} hxq__aead;

void hxq__aead_init(hxq__aead *a, const uint8_t key[32], const uint8_t nonce[12],
                    const uint8_t *aad, size_t aadlen);
void hxq__aead_ct(hxq__aead *a, const uint8_t *ct, size_t n);
void hxq__aead_tag(hxq__aead *a, uint8_t tag[16]);

int hxq__ct_eq(const void *a, const void *b, size_t n); /* in constant time */
void hxq__wipe(void *p, size_t n);                     /* not optimised away */

#define HXQ_FORMAT_MAJOR 4 /* what new files are written as; 1 to 13 are read */
#define HXQ_FORMAT_COMPRESSED 5 /* 5.0: a database that compresses values */
#define HXQ_FORMAT_EXPIRY 6     /* 6.0: a database with a clock: keys may expire */
#define HXQ_FORMAT_SAVED_IX 7   /* 7.0: checkpoints may save documents' indexes */
#define HXQ_FORMAT_DOC_EXPIRY 8 /* 8.0: 7.0, and documents may expire */
#define HXQ_FORMAT_INDEXES 9    /* 9.0: 8.0, and indexes of several paths, or unique */
#define HXQ_FORMAT_MULTIKEY 10  /* 10.0: 9.0, and indexes of a [*] path */
#define HXQ_FORMAT_ENCRYPTED 11 /* 11.0: 10.0, encrypted (header flag 1) */
#define HXQ_FORMAT_EXPR_IX 12   /* 12.0: 10.0, encrypted or not (header flag 1), and
                                   indexes on expressions or of part of a collection */
#define HXQ_FORMAT_CHAINED 13   /* 13.0: 12.0, always encrypted, every record but the
                                   KEY sealed, each tag covering the one before */
#define HXQ_FORMAT_MAJOR_MAX 13
#define HXQ_HDR_ENCRYPTED 0x1u  /* header flags (11.0, 13.0: always; 12.0: or not): the
                                   records are encrypted */
#define HXQ_REC_COMPRESSED 0x01 /* record flags (5.0): a PUT's value is compressed:
                                   u32 its length, then the stream (hxq_lz.c) */
#define HXQ_REC_EXPIRES 0x02    /* (6.0): a PUT's stored value starts with its
                                   expiry (u64), then the value as it would be
                                   stored without (compressed or not) */
#define HXQ_EXPIRY_SIZE 8
#define HXQ_FORMAT_MINOR 1 /* 4.1: the log's epoch in the header (bytes 16..23) */
#define HXQ_HEADER_SIZE 32
#define HXQ_RECORD_HEADER_SIZE 20

#define HXQ_OP_PUT 1
#define HXQ_OP_DELETE 2 /* a tombstone: vlen 0 */
#define HXQ_OP_SYNC 3   /* major 2: a sync marker, klen 0, vlen 16 */
#define HXQ_OP_COMMIT 4 /* major 3: a transaction's end, klen 0, vlen 8 */
#define HXQ_OP_CHECKPOINT 5 /* major 4: the key index at that point */
#define HXQ_OP_KEY 6        /* major 11: the copy's salt and its key's check,
                               the first record, at offset 32 */

/* 11.0: an encrypted record's value ends with its nonce and its tag (the
 * key and the value before them are encrypted, from block 1 of ChaCha20
 * under the copy's key and that nonce); a checkpoint's value after its
 * first 16 bytes likewise. The KEY record's value: "HXQLKEY\0", the salt,
 * 16 zero bytes encrypted under nonce 0, and their tag. */
#define HXQ_NONCE_SIZE 12
#define HXQ_TAG_SIZE 16
#define HXQ_SEAL (HXQ_NONCE_SIZE + HXQ_TAG_SIZE)
#define HXQ_SALT_SIZE 16
#define HXQ_KEY_VALUE_SIZE (8 + HXQ_SALT_SIZE + 16 + HXQ_TAG_SIZE)
#define HXQ_KEY_SIZE (HXQ_RECORD_HEADER_SIZE + HXQ_KEY_VALUE_SIZE)
#define HXQ_CKPT_PLAIN 16 /* a checkpoint's magic and offset, not encrypted */

#define HXQ_SYNC_VALUE_SIZE 16 /* "HXQLSYNC" + the marker's own offset */
#define HXQ_SYNC_SIZE (HXQ_RECORD_HEADER_SIZE + HXQ_SYNC_VALUE_SIZE)
/* major 4: and the offset of the newest checkpoint before it (0: none) */
#define HXQ_SYNC4_VALUE_SIZE 24
#define HXQ_SYNC4_SIZE (HXQ_RECORD_HEADER_SIZE + HXQ_SYNC4_VALUE_SIZE)
/* major 13: and a seal (a nonce, and the tag of no text) */
#define HXQ_SYNC13_SIZE (HXQ_SYNC4_SIZE + HXQ_SEAL)
#define HXQ_SYNC_MAX_SIZE HXQ_SYNC13_SIZE

/* A checkpoint's value: "HXQLCKPT", its own offset, the entry count, the
 * live bytes, the largest transaction id, a section's length (u32), then
 * the entries (hash u64, record offset u64, klen u16, vlen u32), then the
 * section's bytes. */
#define HXQ_CKPT_FIXED 44
#define HXQ_CKPT_ENTRY 22
#define HXQ_COMMIT_VALUE_SIZE 8 /* the offset of the transaction's first record */
#define HXQ_COMMIT_SIZE (HXQ_RECORD_HEADER_SIZE + HXQ_COMMIT_VALUE_SIZE)
#define HXQ_COMMIT_MAX_SIZE (HXQ_COMMIT_SIZE + HXQ_SEAL) /* major 13: and a seal */

typedef struct hxq_header
{
    uint16_t major, minor;
    uint32_t flags;
    uint64_t epoch; /* bytes 16..23: 0 before 4.1 */
    int enc;        /* the file is encrypted */
} hxq_header;

/* The header of a new file: format major.minor (the current major: 4.1;
 * an older one, for tests that need an old file: x.0), flags 0, epoch 0.
 * The _epoch form writes that epoch (4.1: a compaction's copy); both are
 * of an encrypted file when major is 11 or 13, and of one that is not for any
 * other: the _enc form says (12.0 may be either). */
void hxq__header_encode(uint8_t out[HXQ_HEADER_SIZE], uint16_t major);
void hxq__header_encode_epoch(uint8_t out[HXQ_HEADER_SIZE], uint16_t major,
                              uint64_t epoch);
void hxq__header_encode_enc(uint8_t out[HXQ_HEADER_SIZE], uint16_t major,
                            uint64_t epoch, int enc);

/* HXQ_E_CORRUPT: bad magic, bad CRC or major 0. HXQ_E_FORMAT: a major
 * other than 1 to 3. Any minor is accepted; flags and reserved bytes are
 * ignored (a newer minor may use them only for what older readers can
 * safely skip). */
hxq_status hxq__header_decode(const uint8_t in[HXQ_HEADER_SIZE], hxq_header *h);

typedef struct hxq_record
{
    uint8_t op, flags;
    uint32_t klen, vlen; /* as stored: an encrypted one's vlen counts its seal */
    uint64_t txn;
    uint32_t crc;
    uint32_t seal;       /* 11.0: HXQ_SEAL for a PUT, a DELETE or a CHECKPOINT,
                            and 13.0: for a SYNC and a COMMIT too
                            (vlen - seal: the value's own length), else 0 */
} hxq_record;

/* Fill a record header for op over key/val, CRC included. HXQ_E_INVALID
 * for an unknown op, klen 0 or over the cap, vlen over the cap, or a
 * tombstone with a value. The _txn form puts the record in transaction
 * txn (0: a single write). */
hxq_status hxq__record_encode(uint8_t out[HXQ_RECORD_HEADER_SIZE], uint8_t op,
                              const void *key, uint32_t klen,
                              const void *val, uint32_t vlen);
hxq_status hxq__record_encode_txn(uint8_t out[HXQ_RECORD_HEADER_SIZE], uint8_t op,
                                  uint64_t txn, const void *key, uint32_t klen,
                                  const void *val, uint32_t vlen);
/* With record flags (5.0: HXQ_REC_COMPRESSED on a PUT, val the stored value). */
hxq_status hxq__record_encode_flags(uint8_t out[HXQ_RECORD_HEADER_SIZE], uint8_t op,
                                    uint8_t flags, uint64_t txn, const void *key,
                                    uint32_t klen, const void *val, uint32_t vlen);
/* ... whose stored value is pre[0..prelen) then val[0..vlen) (6.0: the
 * expiry first). */
hxq_status hxq__record_encode_pre(uint8_t out[HXQ_RECORD_HEADER_SIZE], uint8_t op,
                                  uint8_t flags, uint64_t txn, const void *key, uint32_t klen,
                                  const void *pre, uint32_t prelen, const void *val,
                                  uint32_t vlen);
/* The bytes a PUT with these flags must store at least (its prefixes). */
uint32_t hxq__flags_min_vlen(uint8_t flags);

/*
 * Parse and check a record header of a file of format `major` before
 * anything is read past it. `remaining` is the bytes from the record's
 * start to the end of the file. HXQ_E_CORRUPT: shorter than a header, an
 * op the major does not have, nonzero flags, klen 0 (a SYNC: not klen 0,
 * vlen 16, txn 0; a COMMIT: not klen 0, vlen 8, txn nonzero), vlen over
 * the hard cap, a tombstone with a value, or a payload
 * past the end. HXQ_E_TOO_LARGE: a PUT or DELETE that is well-formed, but
 * over this handle's max_key / max_value. Neither check reads the payload;
 * record_verify (and for a SYNC, sync_check) does. The _enc form is told
 * whether the file is encrypted (its header's flag); without, only 11.0 and 13.0 are.
 */
hxq_status hxq__record_decode(const uint8_t in[HXQ_RECORD_HEADER_SIZE],
                              uint16_t major, uint32_t max_key,
                              uint32_t max_value, uint64_t remaining,
                              hxq_record *r);
hxq_status hxq__record_decode_enc(const uint8_t in[HXQ_RECORD_HEADER_SIZE],
                                  uint16_t major, int enc, uint32_t max_key,
                                  uint32_t max_value, uint64_t remaining,
                                  hxq_record *r);

/* A whole sync marker for offset `at`: header, magic, `at`, CRC. */
void hxq__sync_encode(uint8_t out[HXQ_SYNC_SIZE], uint64_t at);

/* HXQ_OK if `in` is exactly the marker hxq__sync_encode(at) makes (so a
 * byte search can recognise one), else HXQ_E_CORRUPT. */
hxq_status hxq__sync_check(const uint8_t in[HXQ_SYNC_SIZE], uint64_t at);

/* A file of format `major`'s marker: its size; encode one at `at` naming
 * checkpoint `ckpt` (major 4; ignored before); check one (*ckpt, if not
 * NULL, gets the checkpoint it names, 0 before major 4). Major 13: one is
 * encoded with its seal zeros, and checked but for its tag. */
size_t hxq__sync_size(uint16_t major);
void hxq__sync_encode_m(uint8_t *out, uint16_t major, uint64_t at, uint64_t ckpt);
hxq_status hxq__sync_check_m(const uint8_t *in, uint16_t major, uint64_t at,
                             uint64_t *ckpt);

/* A whole COMMIT record for transaction txn whose first record is at
 * `first`. */
void hxq__commit_encode(uint8_t out[HXQ_COMMIT_SIZE], uint64_t txn, uint64_t first);

/* HXQ_OK if `in` is exactly the COMMIT hxq__commit_encode(txn, first)
 * makes, else HXQ_E_CORRUPT. */
hxq_status hxq__commit_check(const uint8_t in[HXQ_COMMIT_SIZE], uint64_t txn,
                             uint64_t first);

/* A file of format `major`'s COMMIT: its size, one to write (major 13: its
 * seal zeros, for the store to fill and sum again), and a check (major 13:
 * of all but what only the key can tell). */
size_t hxq__commit_size(uint16_t major);
void hxq__commit_encode_m(uint8_t *out, uint16_t major, uint64_t txn, uint64_t first);
hxq_status hxq__commit_check_m(const uint8_t *in, uint16_t major, uint64_t txn, uint64_t first);

/* HXQ_E_CORRUPT unless r->crc matches the header bytes + key + value. */
hxq_status hxq__record_verify(const uint8_t in[HXQ_RECORD_HEADER_SIZE],
                              const hxq_record *r, const void *key,
                              const void *val);

/* ---- the value codec (hxq_lz.c), format 5.0 ------------------------------ */

#define HXQ_LZ_HASH_BITS 12
#define HXQ_LZ_TABLE (1u << HXQ_LZ_HASH_BITS) /* entries (uint32) of an encoder's table */

/* in[0..n) compressed into out[0..cap): 0 and *outn, or -1 if it does not
 * fit in cap. table: HXQ_LZ_TABLE entries, any contents (never cleared). */
int hxq__lz_encode(uint32_t *table, const uint8_t *in, size_t n, uint8_t *out, size_t cap,
                   size_t *outn);

/* A decoder's input: `left` bytes, pulled through fill in chunks. */
typedef hxq_status (*hxq__lz_fill_fn)(void *ctx, uint8_t *buf, size_t n);
typedef struct hxq__lz_src
{
    hxq__lz_fill_fn fill;
    void *ctx;
    uint64_t left;   /* bytes not yet pulled */
    hxq_status err;  /* a fill's failure */
    size_t pos, len; /* in buf */
    uint8_t buf[256];
} hxq__lz_src;

/* The whole of src decoded into exactly out[0..out_len). HXQ_E_CORRUPT for
 * a stream that does not (it never reads or writes out of bounds), or the
 * fill's error. */
hxq_status hxq__lz_decode(hxq__lz_src *src, uint8_t *out, size_t out_len);

/* ---- the key index (hxq_index.c), on hxds' avlhash --------------------- */

#include "hxds_avlhash.h"
#include "hxds_tree.h" /* HXDS_TREE_NIL: the ordered index's cursors */

/*
 * Maps a key to the offset of its live record. An entry holds only the
 * key's 64-bit hash, the record offset and the key length; the key bytes
 * stay in storage and are read back through `read` when two entries share
 * a hash and a length (a real collision), so keys are never held in RAM.
 * Within a bucket, entries are ordered by (hash, klen, key bytes).
 *
 * The index grows by itself: when the pool is full, a put allocates
 * buffers twice the size through the handle's allocator and rehashes into
 * them. If that allocation fails, the put returns HXQ_E_NOMEM and the
 * index is exactly as it was.
 *
 * The hxq_index must not move after init (its address is the callbacks'
 * context).
 */

/* Read n bytes of the key of the record at `off`, starting `pos` bytes
 * into the key, into buf (keys are compared in chunks of HXQ_INDEX_CHUNK). */
typedef hxq_status (*hxq__key_read_fn)(void *ctx, uint64_t off, uint32_t pos,
                                       void *buf, uint32_t n);

/* The key hash; NULL at init means hxq__hash64. */
typedef uint64_t (*hxq__key_hash_fn)(const void *key, uint32_t klen);

/* FNV-1a, 64-bit. */
uint64_t hxq__hash64(const void *key, uint32_t klen);

typedef struct hxq_ientry
{
    uint64_t hash;
    uint64_t off;
    uint32_t klen;
    uint32_t vlen; /* the record's value length: for the live-bytes total */
} hxq_ientry;

#define HXQ_INDEX_CHUNK 256 /* key bytes compared per storage read */

/* Is the record at off whole? And, by the same reading, *same: is its key
 * key[0..klen) after all (key NULL: not asked)? */
typedef hxq_status (*hxq__entry_check_fn)(void *ctx, uint64_t off, const void *key,
                                          uint32_t klen, int *same);

typedef struct hxq_index
{
    hxds_avlhash h;
    hxq_mem *mem;
    hxq__key_hash_fn hash;
    hxq__key_read_fn read;
    void *read_ctx;
    const void *probe;  /* the call's key bytes; NULL during a rehash */
    hxq__entry_check_fn check; /* NULL, or asked about a record whose hash is the
                                  key's but whose key is not (two keys of one
                                  64-bit hash, or damage) */
    hxq_status err;     /* a read error inside a comparison */
    int broken;         /* an insert met a read error: rebuild the index */
    uint64_t live_bytes; /* the live records' sizes, record headers included */
    uint8_t chunk[2][HXQ_INDEX_CHUNK];
} hxq_index;

/* Room for `initial` keys before the first growth (0: 64). HXQ_E_NOMEM,
 * or HXQ_E_INVALID for a NULL read or mem. */
hxq_status hxq__index_init(hxq_index *ix, hxq_mem *mem, uint32_t initial,
                           hxq__key_hash_fn hash, hxq__key_read_fn read,
                           void *read_ctx);
void hxq__index_free(hxq_index *ix);

/* HXQ_OK with *off set, HXQ_NOT_FOUND, or the read's error. */
hxq_status hxq__index_find(hxq_index *ix, const void *key, uint32_t klen,
                           uint64_t *off);
/* The same, with the record's value length too (either pointer may be
 * NULL). */
hxq_status hxq__index_get(hxq_index *ix, const void *key, uint32_t klen,
                          uint64_t *off, uint32_t *vlen);

/* Insert key -> off (a record with a vlen-byte value), or point an
 * existing key at off. HXQ_E_NOMEM (growth
 * failed) and a read error before anything changed leave the index as it
 * was. A read error during the insert itself (after the lookup read the
 * same keys successfully) leaves it broken: every call then returns
 * HXQ_E_IO until it is freed and rebuilt. */
hxq_status hxq__index_put(hxq_index *ix, const void *key, uint32_t klen,
                          uint64_t off, uint32_t vlen);

/* Grow until `n` keys fit, so that the next puts up to n need no memory.
 * HXQ_E_NOMEM or a read error leave the index as it was. */
hxq_status hxq__index_reserve(hxq_index *ix, size_t n);

/* HXQ_OK, HXQ_NOT_FOUND, or the read's error (nothing removed). */
hxq_status hxq__index_delete(hxq_index *ix, const void *key, uint32_t klen);

/* A checkpoint's entry, by its stored hash (keys are read back only to
 * tell apart entries with the same hash and length). HXQ_E_CORRUPT if the
 * key is there already. */
hxq_status hxq__index_load(hxq_index *ix, uint64_t hash, uint64_t off,
                           uint32_t klen, uint32_t vlen);

/* Every entry, in an order that is the same while the index is not
 * changed. */
void hxq__index_each(const hxq_index *ix,
                     void (*visit)(const hxq_ientry *e, void *ctx), void *ctx);

size_t hxq__index_count(const hxq_index *ix);

/* Its memory: buckets and pool. */
size_t hxq__index_bytes(const hxq_index *ix);

/* The live records' total size: (20 + klen + vlen) summed over the keys. */
uint64_t hxq__index_live_bytes(const hxq_index *ix);

/* ---- the ordered index (hxq_ordered.c), on hxds' tree ------------------- */

/*
 * The live keys in key order (bytewise, then the shorter first), for
 * range and prefix iteration. A node holds a key's first 16 bytes, its
 * length and its record's offset; the rest of a key is read back through
 * `read` only when two keys longer than 16 bytes share their first 16.
 * Cursors are the tree's (HXDS_TREE_NIL: none); they hold while the tree
 * is not changed. A put or delete that meets a read error inside a
 * comparison returns it, and may leave the tree misordered: drop it then.
 * A seek that meets one leaves the tree as it was.
 */
typedef struct hxq_ordered hxq_ordered;

/* Room for n nodes. HXQ_E_NOMEM. */
hxq_status hxq__ord_new(hxq_mem *mem, size_t n, hxq__key_read_fn read, void *ctx,
                        hxq_ordered **out);
void hxq__ord_free(hxq_ordered *o); /* NULL is fine */
/* Its allocator and its reads, after the handle or storage it reads
 * from changes. */
void hxq__ord_set_ctx(hxq_ordered *o, hxq_mem *mem, hxq__key_read_fn read, void *ctx);
/* Room for n nodes in all, so that puts up to n need no memory.
 * HXQ_E_NOMEM leaves it as it was. */
hxq_status hxq__ord_reserve(hxq_ordered *o, size_t n);
/* key -> off, moving the key's node if it has one; needs a free node. */
hxq_status hxq__ord_put(hxq_ordered *o, const void *key, uint32_t klen, uint64_t off);
/* HXQ_OK, HXQ_NOT_FOUND, or a read's error. */
hxq_status hxq__ord_delete(hxq_ordered *o, const void *key, uint32_t klen);
/* While building: a key by its first min(klen, 16) bytes. HXQ_E_CORRUPT if
 * it is there already. */
hxq_status hxq__ord_add(hxq_ordered *o, const uint8_t *pre, uint32_t klen, uint64_t off);
/* The first node >= key (upper: > key), or HXDS_TREE_NIL; *s a read's error. */
uint32_t hxq__ord_seek(hxq_ordered *o, const void *key, uint32_t klen, int upper,
                       hxq_status *s);
uint32_t hxq__ord_first(const hxq_ordered *o);
uint32_t hxq__ord_last(const hxq_ordered *o);
uint32_t hxq__ord_next(const hxq_ordered *o, uint32_t c);
uint32_t hxq__ord_prev(const hxq_ordered *o, uint32_t c);
uint64_t hxq__ord_off(const hxq_ordered *o, uint32_t c); /* the node's record */
uint32_t hxq__ord_klen(const hxq_ordered *o, uint32_t c); /* its key's length */
size_t hxq__ord_count(const hxq_ordered *o);
size_t hxq__ord_bytes(const hxq_ordered *o); /* its memory; 0 for NULL */

/* ---- compaction's temp file (hxq_storage_file.c) ------------------------ */

/*
 * For a file storage `st` from hxq_storage_file: begin makes <path>.compact
 * (truncating a leftover), locked as `st` is, as the storage *tmp. commit
 * renames it over <path> (POSIX: and syncs the directory) and makes `st`
 * the new file, freeing *tmp's handle; *switched says whether the rename
 * happened (then `st` is the new file even if the result is HXQ_E_IO: its
 * directory sync failed); -1: it did not, and the old file is lost too
 * (Windows only), so the handle must fail. abort closes *tmp and deletes
 * the file.
 * remove_leftover deletes a <path>.compact a crash left, if `st` is a
 * writable, locked open (so no compaction can be running).
 */
hxq_status hxq__file_compact_begin(const hxq_storage *st, hxq_storage *tmp);
hxq_status hxq__file_compact_commit(hxq_storage *st, hxq_storage *tmp,
                                    int *switched);
void hxq__file_compact_abort(const hxq_storage *st, hxq_storage *tmp);
void hxq__file_remove_leftover(const hxq_storage *st);

/* For a shared reader: if the path now names another file than `st` reads
 * (a writer compacted), open that one read-only and unlocked as *out, and
 * *replaced = 1. No file there, or the same one: *replaced = 0. */
hxq_status hxq__file_reopen_if_replaced(const hxq_storage *st, hxq_storage *out,
                                        int *replaced);

/* ---- the store, for the documents layer (hxq_db.c) ---------------------- */

/* A record with a key that starts 00, applied after the checkpoint an open
 * loaded, or by a refresh: where it is, and where the key's record was
 * before it (HXQ_NOTE_NONE: the key was absent). */
typedef struct hxq__note
{
    uint64_t rec, old;
} hxq__note;
#define HXQ_NOTE_NONE UINT64_MAX

/* The documents layer's section for a checkpoint: its bytes, valid until
 * the next call; anything but HXQ_OK writes the checkpoint without one. */
typedef hxq_status (*hxq__section_fn)(void *ctx, const uint8_t **bytes, size_t *len);

/* hxq_put / hxq_delete without the reserved-key check: keys starting with
 * byte 00 are the documents layer's. */
hxq_status hxq__put_raw_exp(hxq_db *db, const void *key, uint32_t klen, const void *val,
                            uint32_t vlen, uint64_t expires);
/* The same with the expiry a record already had: no clock needed. */
hxq_status hxq__put_raw_keep(hxq_db *db, const void *key, uint32_t klen, const void *val,
                             uint32_t vlen, uint64_t expires);
/* The expiry of the PUT record at off (0: none). */
hxq_status hxq__db_expiry_at(hxq_db *db, uint64_t off, uint64_t *at);
/* A PUT's expiry at off (0: none). */
hxq_status hxq__db_expiry(hxq_db *db, uint64_t off, const uint8_t hdr[HXQ_RECORD_HEADER_SIZE],
                          const hxq_record *r, uint64_t *at);
hxq_status hxq__put_raw(hxq_db *db, const void *key, uint32_t klen,
                        const void *val, uint32_t vlen);
hxq_status hxq__delete_raw(hxq_db *db, const void *key, uint32_t klen);

/* hxq_compact / hxq_compact_to without the attached-docs check. */
hxq_status hxq__compact_raw(hxq_db *db);
hxq_status hxq__compact_to_raw(hxq_db *db, const hxq_storage *dst);
/* The incremental ones (dst NULL: the handle's own kind of copy). */
hxq_status hxq__compact_begin_raw(hxq_db *db, const hxq_storage *dst);
hxq_status hxq__compact_step_raw(hxq_db *db, uint64_t budget, int *done);
hxq_status hxq__compact_abort_raw(hxq_db *db);

/* A docs handle attaches (+1) and detaches (-1): while one is attached,
 * hxq_close and hxq_compact are HXQ_E_BUSY. */
hxq_status hxq__db_attach(hxq_db *db, int delta);
hxq_mem *hxq__db_mem(hxq_db *db);
/* How many docs handles are attached. */
uint32_t hxq__db_attached(const hxq_db *db);

/* The section function (NULL: none); a checkpoint carries a section only
 * while exactly one docs handle is attached. */
void hxq__db_set_section(hxq_db *db, hxq__section_fn fn, void *ctx);

/* Snapshots, for the documents layer: did a write change key since the
 * snapshot? The keys under prefix that writes have changed since, as the
 * snapshot had them (those it had), in key order. A copy whose checkpoint
 * carries fn's section. */
hxq_db *hxq__snap_db(const hxq_snap *sn); /* its database */
int hxq__snap_changed(hxq_snap *sn, const void *key, uint32_t klen);
/* A plain iterator that gives expired keys too (a replica's reset deletes
 * every record). */
hxq_status hxq__iter_open_all(hxq_db *db, hxq_iter **out);

/* For namespaces (hxq_ns.c): an iterator whose keys are given without
 * their first n bytes (its lower bound starts with them; a seek puts them
 * back); what the log holds, to know an answer is still good; namespace
 * handles open (close waits); the keys of [lo, hi) (hi NULL: unbounded) in
 * the ordered index (built if it is not). */
void hxq__iter_strip(hxq_iter *it, uint32_t n);
/* Expired keys too, from now on (as hxq__iter_open_all). */
void hxq__iter_show_all(hxq_iter *it);
int hxq__db_in_txn(const hxq_db *db);
/* The open transaction can only be rolled back from now on: every write in
 * it and its commit return `why`. */
void hxq__db_txn_fail(hxq_db *db, hxq_status why);
/* HXQ_OK, or what a write would return before looking at its arguments:
 * HXQ_E_IO, HXQ_E_READONLY, a failed transaction's status. */
hxq_status hxq__db_writable(const hxq_db *db);
void hxq__db_state(const hxq_db *db, uint64_t *gen, uint64_t *end, uint64_t *epoch);
hxq_status hxq__db_ns(hxq_db *db, int delta);
hxq_status hxq__db_count_range(hxq_db *db, const void *lo, uint32_t lolen, const void *hi,
                               uint32_t hilen, uint64_t *count);
hxq_status hxq__snap_iter_changed(hxq_snap *sn, const void *prefix, uint32_t plen,
                                  hxq_iter **out);
hxq_status hxq__snap_copy_begin_sec(hxq_snap *sn, const hxq_storage *dst, hxq__section_fn fn,
                                    void *ctx);
/* Clear it, if ctx is the one set. */
void hxq__db_unset_section(hxq_db *db, void *ctx);

/* Purging documents (hxq_docs_purge_step): hxq_purge_step's walk, each
 * expired document whose own record it meets given to doc (which deletes
 * it through the layer: HXQ_OK; HXQ_NOT_FOUND if it did not). */
typedef hxq_status (*hxq__purge_fn)(void *ctx, const uint8_t *key, uint32_t klen);
hxq_status hxq__purge_walk(hxq_db *db, uint64_t budget, uint64_t *purged, int *done,
                           hxq__purge_fn doc, void *ctx);
/* With a docs handle attached, hxq_options.purge_step_bytes runs hook
 * (set while exactly one is) after each public write, and after each of
 * the layer's (hxq__db_auto_purge), instead of a key purge step inside
 * the write. */
typedef void (*hxq__purge_hook)(void *ctx, uint32_t budget);
void hxq__db_set_purge(hxq_db *db, hxq__purge_hook hook, void *ctx);
void hxq__db_unset_purge(hxq_db *db, void *ctx);
void hxq__db_auto_purge(hxq_db *db);

/* The notes so far; 1 if they are complete and still true of the store
 * (no write of a 00 key, no compaction, no refresh without notes since). */
int hxq__db_notes(hxq_db *db, const hxq__note **notes, size_t *n);
void hxq__db_notes_drop(hxq_db *db);

/* The section of the checkpoint the open loaded: 1 if there is one. */
int hxq__db_section(const hxq_db *db, uint64_t *off, uint32_t *len);
/* Its bytes, as the open read them (kept with the notes, and freed with
 * them), or NULL: read them at its offset. */
const uint8_t *hxq__db_section_bytes(const hxq_db *db);
hxq_status hxq__db_read_bytes(hxq_db *db, uint64_t off, void *buf, size_t n);
/* The record at off (its header hdr, decoded into r) checked whole: its
 * CRC, then its tag if sealed (a CHECKPOINT's CRC alone: its contents are
 * checked where they are read); with key, its key (decrypted) into it. */
hxq_status hxq__db_rec_check(hxq_db *db, uint64_t off, const uint8_t hdr[HXQ_RECORD_HEADER_SIZE],
                             const hxq_record *r, uint8_t *key);

/* The PUT or DELETE record at off, CRC-checked: its op, its key into key
 * (max_key bytes), *klen. */
hxq_status hxq__db_record_key(hxq_db *db, uint64_t off, int *op, uint8_t *key,
                              uint32_t *klen);

/* A transaction of the documents layer: begun while a docs handle is
 * attached, and ended only through these (hxq_commit and hxq_rollback
 * are HXQ_E_BUSY for it, as they are for the layer on a plain one). */
hxq_status hxq__begin_raw(hxq_db *db);
hxq_status hxq__commit_raw(hxq_db *db);
hxq_status hxq__rollback_raw(hxq_db *db);

/* hxq_refresh without the attached-docs check; *changed: 1, it moved on;
 * 2, to a compacted file (with notes, hxq__db_section and hxq__db_notes are
 * then the new file's checkpoint and what follows it, as at an open). */
hxq_status hxq__refresh_raw(hxq_db *db, int *changed, int notes);
void hxq__db_limits(const hxq_db *db, uint32_t *max_key, uint32_t *max_value);

/* Where key's live record starts (HXQ_NOT_FOUND if it has none). */
hxq_status hxq__db_offset(hxq_db *db, const void *key, uint32_t klen, uint64_t *off);

/* The put record at off, CRC-checked: its key into key (max_key bytes),
 * *klen; its value into val[0..cap), *vlen (HXQ_E_TOO_LARGE, with *vlen
 * set and nothing read, if cap is short). Not a put record, or no record
 * there: HXQ_E_CORRUPT. */
hxq_status hxq__db_read_at(hxq_db *db, uint64_t off, uint8_t *key, uint32_t *klen,
                           void *val, uint32_t cap, uint32_t *vlen);
/* hxq__db_read_at for a reader: HXQ_NOT_FOUND (after the CRC holds) if the
 * record has expired by the handle's clock. */
hxq_status hxq__db_read_live_at(hxq_db *db, uint64_t off, uint8_t *key, uint32_t *klen,
                                void *val, uint32_t cap, uint32_t *vlen);
/* Does the handle have a clock (expiring writes need one)? */
int hxq__db_has_clock(const hxq_db *db);

/* For a change feed (hxq_feed.c): the log's epoch and the end of its last
 * synced marker. HXQ_E_IO on a failed handle, HXQ_E_FORMAT before format 2
 * (no markers). */
hxq_status hxq__db_feed_view(hxq_db *db, uint64_t *epoch, uint64_t *synced);
/* A feed opens (+1) or closes (-1): while one is open, hxq_close,
 * compaction and a refresh onto a compacted file are HXQ_E_BUSY. */
hxq_status hxq__db_feeds(hxq_db *db, int delta);
uint16_t hxq__db_major(const hxq_db *db);
/* Is the log encrypted (format 11.0, or 12.0)? */
int hxq__db_encrypted(const hxq_db *db);
/* Is the store's section being written into a compaction's copy (whose
 * record offsets are not this log's)? */
int hxq__db_section_is_copy(const hxq_db *db);
/* The format of the log the section is written into: the copy's while
 * hxq__db_section_is_copy, else this log's. */
uint16_t hxq__db_section_major(const hxq_db *db);
/* While hxq__db_section_is_copy: the PUT record at this log's offset off,
 * its key into key (max_key bytes) and *klen, and where the copy has it,
 * *noff. Reads the record's header and key only; HXQ_E_CORRUPT unless it
 * is its key's live record (the key index says so) and the copy has the
 * key. HXQ_E_INVALID at any other time. */
hxq_status hxq__db_copy_offset(hxq_db *db, uint64_t off, uint8_t *key, uint32_t *klen,
                               uint64_t *noff);

/* A PUT record's value: its length as put (a compressed one's stored
 * prefix), and the value itself into buf (len: what value_len said), its
 * record checked whole and a compressed one decoded. */
hxq_status hxq__db_value_len(hxq_db *db, uint64_t off, const hxq_record *r, uint32_t *len);
hxq_status hxq__db_value(hxq_db *db, uint64_t off, const uint8_t hdr[HXQ_RECORD_HEADER_SIZE],
                         const hxq_record *r, void *buf, uint32_t len);

/* Whether the ordered index is built (so that a prefix iterator costs only
 * the keys it gives). */
int hxq__db_ordered(const hxq_db *db);

/* The record the iterator is on (after a successful hxq_iter_next). */
uint64_t hxq__iter_offset(const hxq_iter *it);

#endif /* HXQ_INTERNAL_H */
