/*
 * hxql.h - an embeddable key-value store: an append-only log on a storage
 * adapter, with an in-memory hash index. Pure C99, no dependencies, no
 * global mutable state, no threads.
 *
 * One hxq_db is single-writer, single-process: do not use one handle from
 * two threads at once. (Documented, not enforced.)
 *
 * Phase 1 is being built a milestone at a time; this header declares only
 * what exists so far. The full planned API is in docs/PLAN.md.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQL_H
#define HXQL_H

#include <stddef.h>
#include <stdint.h>

#include "hxq_storage.h"

#define HXQL_VERSION_MAJOR 0
#define HXQL_VERSION_MINOR 1
#define HXQL_VERSION_PATCH 0

typedef enum hxq_status
{
    HXQ_OK = 0,
    HXQ_NOT_FOUND,   /* no such key; also the end of an iteration */
    HXQ_E_INVALID,   /* a bad argument or option */
    HXQ_E_NOMEM,     /* the allocator returned NULL; state is unchanged */
    HXQ_E_IO,        /* the storage adapter failed */
    HXQ_E_CORRUPT,   /* a record or header failed its checks */
    HXQ_E_TOO_LARGE, /* over a limit, or the caller's buffer is too small */
    HXQ_E_FORMAT,    /* a file of a newer, unknown format major */
    HXQ_E_READONLY,  /* a write on a handle opened read-only */
    HXQ_E_BUSY,      /* a write while an iterator is open */
    HXQ_STATUS_COUNT_
} hxq_status;

/* Open flags. */
#define HXQ_OPEN_CREATE   0x1u /* create the database if it does not exist */
#define HXQ_OPEN_READONLY 0x2u
#define HXQ_OPEN_RAM      0x4u /* a growable RAM buffer; `path` is ignored */

/* Limits. The defaults apply when an option is 0; the caps are hard. */
#define HXQ_DEFAULT_MAX_KEY   (1u << 10) /* 1 KiB */
#define HXQ_MAX_KEY_CAP       0xFFFFu    /* the record's u16 key length */
#define HXQ_DEFAULT_MAX_VALUE (1u << 24) /* 16 MiB */
#define HXQ_MAX_VALUE_CAP     (1u << 30) /* 1 GiB */

typedef struct hxq_options
{
    const hxq_allocator *alloc;   /* NULL = malloc/realloc/free */
    const hxq_storage *storage;   /* NULL = the file adapter on `path` */
    uint32_t flags;               /* HXQ_OPEN_* */
    uint32_t max_key_len;         /* 0 = HXQ_DEFAULT_MAX_KEY */
    uint32_t max_value_len;       /* 0 = HXQ_DEFAULT_MAX_VALUE */
    uint32_t initial_buckets;     /* 0 = a default */
} hxq_options;

typedef struct hxq_db hxq_db;
typedef struct hxq_iter hxq_iter;

/* Zero every field: the defaults. */
void hxq_options_init(hxq_options *o);

/*
 * Check options against the limits and fill in the defaults: 0 limits
 * become the defaults. HXQ_E_INVALID for a limit over its cap, or for
 * HXQ_OPEN_RAM together with HXQ_OPEN_READONLY or a custom storage.
 */
hxq_status hxq_options_resolve(const hxq_options *in, hxq_options *out);

/* A short, static, English name for a status ("ok", "not found", ...). */
const char *hxq_status_str(hxq_status s);

/*
 * The built-in storage adapters. Each fills *out; out->close (called by
 * hxq_close, or by you if the storage is never handed to a database)
 * releases everything the adapter owns. `alloc` NULL = malloc/free.
 */

/* A growable buffer in RAM, empty at first. Gone at close. */
hxq_status hxq_storage_ram(const hxq_allocator *alloc, hxq_storage *out);

/*
 * A file. flags: HXQ_OPEN_CREATE creates it if missing (otherwise a missing
 * file is HXQ_NOT_FOUND); HXQ_OPEN_READONLY opens it read-only: append and
 * truncate then fail, and sync does nothing. Other flags are HXQ_E_INVALID. `path` is
 * UTF-8 on every platform. sync is fsync / FlushFileBuffers.
 */
hxq_status hxq_storage_file(const char *path, uint32_t flags,
                            const hxq_allocator *alloc, hxq_storage *out);

#endif /* HXQL_H */
