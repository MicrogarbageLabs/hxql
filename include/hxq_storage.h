/*
 * hxq_storage.h - the two seams hxql reaches the outside world through:
 * memory (hxq_allocator) and bytes (hxq_storage). Include it to write your
 * own adapter; plain users only need hxql.h.
 *
 * Every allocation hxql makes goes through the allocator on the handle, and
 * every byte of I/O through the storage, so the core includes no <stdio.h>
 * and no OS header.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQ_STORAGE_H
#define HXQ_STORAGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* These three structs are final: you fill them yourself, so nothing is ever
 * added to them (docs/STABILITY.md). */

/*
 * Memory. Sizes are passed back to realloc and free so allocators that keep
 * no headers (pools, arenas, embedded heaps) can use them. alloc and realloc
 * return NULL on failure; hxql then leaves its state as it was and reports
 * HXQ_E_NOMEM. A NULL allocator on the options means malloc/realloc/free.
 */
typedef struct hxq_allocator
{
    void *(*alloc)(void *user, size_t size);
    void *(*realloc)(void *user, void *p, size_t old_size, size_t new_size);
    void (*free)(void *user, void *p, size_t size);
    void *user;
} hxq_allocator;

/*
 * Bytes: positional reads, appends at the end, and truncation. Nothing ever
 * overwrites bytes in place, so the same interface fits flash later.
 *
 * Every function returns 0 on success, or else an hxq_status: HXQ_E_NOMEM
 * when the adapter ran out of memory, HXQ_E_IO otherwise (any other
 * nonzero value is taken as HXQ_E_IO). read must fill all n bytes or fail;
 * a read past size() is a failure. append adds all n bytes at the end, or
 * fails and adds none (the file adapter cuts a partial write off, and keeps
 * its size). close is called once, by hxq_close, and also frees whatever
 * the adapter itself owns.
 */
typedef struct hxq_storage
{
    int (*read)(void *ctx, uint64_t at, void *buf, size_t n);
    int (*append)(void *ctx, const void *buf, size_t n, uint64_t *offset);
    int (*size)(void *ctx, uint64_t *size);
    int (*sync)(void *ctx);
    int (*truncate)(void *ctx, uint64_t size);
    void (*close)(void *ctx);
    void *ctx;
} hxq_storage;

/*
 * Raw NOR-style flash, for hxq_storage_flash (hxql.h). Erase sets a whole
 * block to FF; program writes bytes, clearing bits only, each byte once
 * between erases; read reads anywhere. Addresses are bytes from the start
 * of the region: block b spans [b * block_size, (b + 1) * block_size).
 * Each function returns 0, or nonzero for a failure. A power cut in the
 * middle of a program or an erase may leave its bytes in any state.
 */
typedef struct hxq_flash
{
    int (*read)(void *ctx, uint64_t addr, void *buf, size_t n);
    int (*program)(void *ctx, uint64_t addr, const void *buf, size_t n);
    int (*erase)(void *ctx, uint32_t block);
    uint32_t block_size;  /* bytes: at least 256 */
    uint32_t block_count; /* at least 6 */
    void *ctx;
} hxq_flash;

#ifdef __cplusplus
}
#endif

#endif /* HXQ_STORAGE_H */
