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

#endif /* HXQ_INTERNAL_H */
