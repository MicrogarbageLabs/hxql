/*
 * hxq_internal.h - shared by hxql's sources and its tests; not installed.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQ_INTERNAL_H
#define HXQ_INTERNAL_H

#include "hxql.h"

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

#define HXQ_FORMAT_MAJOR 1
#define HXQ_FORMAT_MINOR 0
#define HXQ_HEADER_SIZE 32
#define HXQ_RECORD_HEADER_SIZE 20

#define HXQ_OP_PUT 1
#define HXQ_OP_DELETE 2 /* a tombstone: vlen 0 */

typedef struct hxq_header
{
    uint16_t major, minor;
    uint32_t flags;
} hxq_header;

/* The header of a new file: format 1.0, flags 0. */
void hxq__header_encode(uint8_t out[HXQ_HEADER_SIZE]);

/* HXQ_E_CORRUPT: bad magic, bad CRC or major 0. HXQ_E_FORMAT: another
 * major. Any minor of major 1 is accepted; flags and reserved bytes are
 * ignored (a newer minor may use them only for what older readers can
 * safely skip). */
hxq_status hxq__header_decode(const uint8_t in[HXQ_HEADER_SIZE], hxq_header *h);

typedef struct hxq_record
{
    uint8_t op, flags;
    uint32_t klen, vlen;
    uint64_t txn;
    uint32_t crc;
} hxq_record;

/* Fill a record header for op over key/val, CRC included. HXQ_E_INVALID
 * for an unknown op, klen 0 or over the cap, vlen over the cap, or a
 * tombstone with a value. */
hxq_status hxq__record_encode(uint8_t out[HXQ_RECORD_HEADER_SIZE], uint8_t op,
                              const void *key, uint32_t klen,
                              const void *val, uint32_t vlen);

/*
 * Parse and check a record header before anything is read past it.
 * `remaining` is the bytes from the record's start to the end of the file.
 * HXQ_E_CORRUPT: shorter than a header, unknown op, nonzero flags, klen 0,
 * vlen over the hard cap, a tombstone with a value, or a payload past the
 * end. HXQ_E_TOO_LARGE: well-formed, but over this handle's max_key /
 * max_value. Neither check reads the payload; record_verify does.
 */
hxq_status hxq__record_decode(const uint8_t in[HXQ_RECORD_HEADER_SIZE],
                              uint32_t max_key, uint32_t max_value,
                              uint64_t remaining, hxq_record *r);

/* HXQ_E_CORRUPT unless r->crc matches the header bytes + key + value. */
hxq_status hxq__record_verify(const uint8_t in[HXQ_RECORD_HEADER_SIZE],
                              const hxq_record *r, const void *key,
                              const void *val);

#endif /* HXQ_INTERNAL_H */
