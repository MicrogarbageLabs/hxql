/*
 * hxql.h - an embeddable key-value store: an append-only log on a storage
 * adapter, with an in-memory hash index. Pure C99, no dependencies (hxds
 * and Monocypher are compiled in), no global mutable state, no threads.
 *
 * One hxq_db is single-writer, single-process: do not use one handle from
 * two threads at once (documented, not enforced). Files are locked: one
 * writer or many readers, across processes (see hxq_storage_file).
 *
 * The on-disk format is specified in docs/FORMAT.md; the plan, with what
 * is still to come, in docs/PLAN.md.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQL_H
#define HXQL_H

#include <stddef.h>
#include <stdint.h>

#include "hxq_storage.h"

/* What docs/STABILITY.md promises of this header: functions, statuses,
 * flags and fields are only added within a major version, and every number
 * here keeps its value. */
#define HXQ_VERSION_MAJOR 0
#define HXQ_VERSION_MINOR 1
#define HXQ_VERSION_PATCH 0
#define HXQ_VERSION (HXQ_VERSION_MAJOR * 10000 + HXQ_VERSION_MINOR * 100 + HXQ_VERSION_PATCH)

/*
 * On every public function. Nothing to set for the static library. A
 * program that links hxql's DLL on Windows defines HXQ_SHARED; a build of
 * the shared library defines HXQ_BUILD (and HXQ_SHARED on Windows), and
 * hides every other name.
 */
#ifndef HXQ_API
#  if defined(_WIN32) && defined(HXQ_SHARED)
#    ifdef HXQ_BUILD
#      define HXQ_API __declspec(dllexport)
#    else
#      define HXQ_API __declspec(dllimport)
#    endif
#  elif defined(__GNUC__) && defined(HXQ_BUILD)
#    define HXQ_API __attribute__((visibility("default")))
#  else
#    define HXQ_API
#  endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* The library's own version, as HXQ_VERSION: a program compares it with the
 * header's it was compiled with, when the two can differ (a shared library). */
HXQ_API uint32_t hxq_version(void);

/* A later version may add statuses: treat one you do not know as an error. */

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
    HXQ_E_BUSY,      /* not while something else is open or in progress (a
                        write while an iterator is, say) */
    HXQ_E_LOCKED,    /* the file is open elsewhere (another writer, or a
                        writer while readers have it) */
    HXQ_E_SYNTAX,    /* a query that does not parse (hxq_query_parse) */
    HXQ_E_STALE,     /* a change feed's position from before a compaction */
    HXQ_E_EXISTS,    /* a write would give two documents one value of a
                        unique index (hxq_index_create_unique) */
    HXQ_E_KEY,       /* an encrypted database's key is wrong or missing, or
                        a key was given for one that is not encrypted */
    HXQ_E_TYPE       /* a document's shape is not one an update can change so
                        (hxq_query_update, hxq_doc.h) */
} hxq_status;

/* Open flags. */
#define HXQ_OPEN_CREATE   0x1u /* create the database if it does not exist */
#define HXQ_OPEN_READONLY 0x2u
#define HXQ_OPEN_RAM      0x4u /* a growable RAM buffer; `path` is ignored */
#define HXQ_OPEN_SYNC_WRITES 0x8u /* every put and delete is synced before it
                                     returns (see hxq_sync) */
#define HXQ_OPEN_NOLOCK   0x10u /* the file adapter takes no lock: for file
                                   systems without locks; you keep writers
                                   apart yourself */
#define HXQ_OPEN_SHARED   0x20u /* a reader beside a writer: read-only, no
                                   lock, sees the last sync (hxq_refresh) */
#define HXQ_OPEN_CHECK_ALL 0x40u /* read and check every record at open, not
                                    only those after the last checkpoint */
#define HXQ_OPEN_SAVE_INDEXES 0x100u /* checkpoints save the documents' built
                                     indexes, which a docs open then loads
                                     (format 7.0: a new database is created
                                     so, and a compaction converts one) */
#define HXQ_OPEN_ORDERED  0x80u /* build the ordered index (for range and
                                   prefix iteration) at open, not when
                                   first wanted */
#define HXQ_OPEN_COMPOUND_INDEXES 0x200u /* the documents' indexes may have
                                     several paths, or one with [*]
                                     (format 10.0: a new database is
                                     created so, and a compaction
                                     converts one; 10.0 is 9.0 and more,
                                     9.0 8.0 and more) */

/* Limits. The defaults apply when an option is 0; the caps are hard. */
#define HXQ_DEFAULT_MAX_KEY   (1u << 10) /* 1 KiB */
#define HXQ_MAX_KEY_CAP       0xFFFFu    /* the record's u16 key length */
#define HXQ_DEFAULT_MAX_VALUE (1u << 24) /* 16 MiB */
#define HXQ_MAX_VALUE_CAP     (1u << 30) /* 1 GiB */

/*
 * Encryption at rest (format 13.0: docs/FORMAT.md): with a key, a new
 * database is created encrypted, and an encrypted one is opened (a wrong
 * key, or none, is HXQ_E_KEY; so is a key for a database not encrypted).
 * Keys and values, checkpoints included, are encrypted and authenticated
 * with ChaCha20-Poly1305 under a key derived from `key` for each copy of
 * the database; a changed record is HXQ_E_CORRUPT when it is read, never
 * another value. The record headers, their sizes and the sync markers are
 * not hidden. No record can be changed, left out, moved or made up; but
 * someone who can write the file can put back an older one, or cut off its
 * newest writes. A file encrypted before 13.0 (11.0, 12.0) promises less,
 * until a compaction makes it 13.0: docs/CRYPTO.md.
 * `random` fills buf with n random bytes (0: done), for the salts and
 * nonces a writer draws (hxq_random_os, below, where there is an OS); a
 * read-only open needs none, and one that fails is HXQ_E_IO with nothing
 * written. The handle copies all of it at the open, and wipes its copies
 * at the close. Everything reads as on a plain database: shared readers
 * (given the key), snapshots (whose copies are encrypted under the same
 * key, with a salt of their own), the change feed (its changes are the
 * plain ones), replicas (each encrypted, or not, as it was opened), the
 * flash adapter and the documents layer (whose checkpoint section and
 * saved indexes are encrypted with the checkpoint). The cipher is
 * Monocypher's (third_party/monocypher).
 */
typedef struct hxq_crypto
{
    uint8_t key[32];
    int (*random)(void *ctx, void *buf, size_t n);
    void *random_ctx;
    uint64_t reserved[4]; /* 0 (else HXQ_E_INVALID): room for later versions */
} hxq_crypto;

/* n random bytes from the operating system (/dev/urandom, or rand_s on
 * Windows): a `random` for hxq_crypto. ctx is unused. 0, or -1. */
HXQ_API int hxq_random_os(void *ctx, void *buf, size_t n);

typedef struct hxq_options
{
    const hxq_allocator *alloc;   /* NULL = malloc/realloc/free */
    const hxq_storage *storage;   /* NULL = the file adapter on `path` */
    uint32_t flags;               /* HXQ_OPEN_* */
    uint32_t max_key_len;         /* 0 = HXQ_DEFAULT_MAX_KEY */
    uint32_t max_value_len;       /* 0 = HXQ_DEFAULT_MAX_VALUE */
    uint32_t initial_buckets;     /* 0 = a default */
    uint32_t checkpoint_bytes;    /* write a checkpoint at a sync once the log
                                     grew this much (and twice the last
                                     checkpoint's size) since the last one;
                                     0 = 8 MiB, HXQ_CHECKPOINT_NEVER = never */
    uint32_t compress_min;        /* compress values at least this long (format
                                     5.0: a new database is created so; see
                                     hxq_stats.compress_in); 0 = never */
    uint32_t compact_step_bytes;  /* while an incremental compaction is in
                                     progress (hxq_compact_begin), every put
                                     and delete also does a step of this
                                     budget; 0 (the default) = none */
    uint64_t (*clock)(void *ctx); /* the time now, in units of your choosing
                                     (expiry times are in the same): keys may
                                     expire (hxq_put_expiring), and a new
                                     database is format 8.0 (6.0 before
                                     milestone 47); NULL (the
                                     default) = nothing expires */
    void *clock_ctx;
    uint32_t purge_step_bytes;    /* with a clock: every put and delete also
                                     does a purge step of this budget
                                     (hxq_purge_step; with documents,
                                     hxq_docs_purge_step); 0 (the
                                     default) = none */
    const hxq_crypto *crypto;     /* encrypted (format 13.0, above); NULL =
                                     not */
    uint32_t format;              /* the least format (docs/FORMAT.md) a new
                                     database is created as, and a compaction
                                     converts one to: 4 to 13 (11 and 13 only with
                                     crypto; HXQ_E_INVALID otherwise). 12.0
                                     is wanted for indexes on expressions
                                     and of part of a collection; 0 (the
                                     default) = the oldest with what the
                                     other options need */
    uint64_t reserved[8];         /* 0 (else HXQ_E_INVALID): room for later
                                     versions */
} hxq_options;

#define HXQ_CHECKPOINT_NEVER 0xFFFFFFFFu

typedef struct hxq_db hxq_db;
typedef struct hxq_iter hxq_iter;

/* Zero every field: the defaults. Always start from this (or from a struct
 * of zeros), so that fields a later version adds are their defaults too. */
HXQ_API void hxq_options_init(hxq_options *o);

/*
 * Check options against the limits and fill in the defaults: 0 limits
 * become the defaults. HXQ_E_INVALID for a limit over its cap, a flag it
 * does not know, a reserved field that is not 0, or for
 * HXQ_OPEN_RAM together with HXQ_OPEN_READONLY or a custom storage.
 */
HXQ_API hxq_status hxq_options_resolve(const hxq_options *in, hxq_options *out);

/* A short, static, English name for a status ("ok", "not found", ...). */
HXQ_API const char *hxq_status_str(hxq_status s);

/*
 * The built-in storage adapters. Each fills *out; out->close (called by
 * hxq_close, or by you if the storage is never handed to a database)
 * releases everything the adapter owns. `alloc` NULL = malloc/free.
 */

/* A growable buffer in RAM, empty at first. Gone at close. */
HXQ_API hxq_status hxq_storage_ram(const hxq_allocator *alloc, hxq_storage *out);

/*
 * Raw NOR-style flash (hxq_flash, hxq_storage.h), mounted. The flash is
 * two banks, its halves: the database is in one, and a compaction writes
 * the other. In a bank the log is kept in logical blocks, each in one
 * erase block with a 32-byte header (block_size - 32 bytes of data each);
 * a cut-back copies a block, so unsynced data hxql drops is never
 * programmed over. Blocks are taken round robin and erased just before
 * reuse, so wear spreads; one is kept free for those copies. When the
 * bank is full, an append fails (HXQ_E_IO): compact. A sync programs
 * nothing (programs are synchronous) except, the first time, the bank's
 * commit word: a mount takes the committed bank with the higher
 * generation. A mount trims trailing FF bytes, which hxql's synced data
 * never ends with. An erased flash is an empty storage. HXQ_E_INVALID for
 * a geometry under the minimums (256-byte blocks, 6 of them), HXQ_E_IO if
 * a read fails. The hxq_flash is copied: it need not outlive the call.
 */
HXQ_API hxq_status hxq_storage_flash(const hxq_flash *flash, const hxq_allocator *alloc,
                                     hxq_storage *out);

/*
 * The other bank of the flash storage *cur, erased now, as an empty
 * storage of the next generation: give it to hxq_compact_to (or
 * hxq_docs_compact_to), which on success makes it the database's storage
 * and closes *cur; on failure close it yourself. A compaction cut short
 * never commits the new bank, so a mount keeps the old one.
 *
 *     hxq_storage next;
 *     if (hxq_storage_flash_other(&cur, &next) == HXQ_OK) {
 *         if (hxq_compact_to(db, &next) == HXQ_OK)
 *             cur = next;            (the storage the handle uses now)
 *         else
 *             next.close(next.ctx);
 *     }
 *
 * HXQ_E_INVALID if *cur is not a flash storage; HXQ_E_IO if an erase or
 * read fails; HXQ_E_NOMEM.
 */
HXQ_API hxq_status hxq_storage_flash_other(const hxq_storage *cur, hxq_storage *out);

/*
 * Which bank of the flash (0, the first half, or 1) the flash storage *st
 * is on, and its generation. A storage given to hxq_open stays valid
 * while the database uses it, so a copy of it can be asked. HXQ_E_INVALID
 * if *st is not a flash storage.
 */
HXQ_API hxq_status hxq_storage_flash_bank(const hxq_storage *st, uint32_t *bank,
                                          uint32_t *generation);

/*
 * A file. flags: HXQ_OPEN_CREATE creates it if missing (otherwise a missing
 * file is HXQ_NOT_FOUND); HXQ_OPEN_READONLY opens it read-only: append and
 * truncate then fail, and sync does nothing; HXQ_OPEN_NOLOCK takes no lock.
 * Other flags are HXQ_E_INVALID. `path` is UTF-8 on every platform. sync
 * is fsync / FlushFileBuffers.
 *
 * Locking: a writable open takes an exclusive lock on the file, a read-only
 * one a shared lock, held until close; a conflict is HXQ_E_LOCKED. So one
 * writer, or any number of readers. (hxq_open with HXQ_OPEN_SHARED opens
 * the file with HXQ_OPEN_NOLOCK: a shared reader keeps nobody out.) A
 * process that dies lets its locks go. Linux and Windows: two opens in one
 * process conflict too. Other POSIX systems use fcntl record locks, which
 * only keep other processes out, and which a process loses when it closes
 * any descriptor of that file: do not open one database twice in one
 * process there.
 */
HXQ_API hxq_status hxq_storage_file(const char *path, uint32_t flags,
                                    const hxq_allocator *alloc, hxq_storage *out);

/* ---- the store ----------------------------------------------------------- */

/*
 * Open a database. `o` NULL = the defaults (a file at `path`, which must
 * exist). Storage, in order: o->storage if set (the handle takes it over on
 * success and closes it at hxq_close; on failure it is left to you), a RAM
 * buffer for HXQ_OPEN_RAM (`path` ignored), else the file at `path` with
 * o->flags' HXQ_OPEN_CREATE / HXQ_OPEN_READONLY / HXQ_OPEN_NOLOCK (see
 * hxq_storage_file: HXQ_E_LOCKED if another handle has it).
 *
 * An empty storage becomes a new database (its header is written), except
 * read-only, where it is HXQ_E_CORRUPT; so does an unfinished one (at most
 * a header's bytes, each the header's or zero). Otherwise every record is
 * checked (lengths, CRC) and indexed, until the first damaged record:
 *   - if a valid sync marker comes after it, synced data was damaged:
 *     HXQ_E_CORRUPT, and the storage is left as it was;
 *   - if not, the rest was never synced (a crash): a writable open cuts it
 *     off, a read-only one stops reading there. hxq_get_stats reports it.
 * (A format 1.x file has no markers: only a record cut short at the end,
 * or zeros, count as never synced.) A record over this handle's limits is
 * HXQ_E_TOO_LARGE; a newer format is HXQ_E_FORMAT.
 */
HXQ_API hxq_status hxq_open(const char *path, const hxq_options *o, hxq_db **out);

/* hxq_sync (unless read-only or failed), close the storage, free
 * everything. Returns the sync's status; the handle is gone either way.
 * NULL is HXQ_OK. While an iterator is open, or a docs handle attached, it
 * is HXQ_E_BUSY and nothing is closed: close those first. */
HXQ_API hxq_status hxq_close(hxq_db *db);

/*
 * Writes. Keys are 1..max_key_len bytes, values 0..max_value_len (over:
 * HXQ_E_TOO_LARGE; an empty key: HXQ_E_INVALID). Keys that start with byte
 * 00 are hxql's own (the documents layer's, hxq_doc.h): writes refuse them
 * (HXQ_E_INVALID); reads and iterators see them. A write is all or nothing:
 * on any error the log and the index are as they were. If that cannot be
 * guaranteed (the storage failed to roll a partial append back), the handle
 * turns failed and every later call returns HXQ_E_IO; close and reopen.
 * Read-only handles return HXQ_E_READONLY; while an iterator is open,
 * writes return HXQ_E_BUSY.
 *
 * A write is durable after the next hxq_sync (or hxq_close). With
 * HXQ_OPEN_SYNC_WRITES, each write syncs before it returns; if that sync
 * fails the handle turns failed, and whether the write survives is unknown.
 */
/*
 * Key expiry (format 6.0 and later; the handle needs a clock,
 * hxq_options.clock):
 * a put whose key reads as absent once clock() >= expires, by every read
 * (gets, exists, iterators, snapshots, copies), until a purge or a
 * compaction removes it; hxq_count counts it until then. A later put or
 * delete of the key replaces it as usual; expires 0 is a plain put.
 * HXQ_E_INVALID without a clock; HXQ_E_FORMAT on a database older than
 * 6.0 (a compaction with a clock converts it).
 */
HXQ_API hxq_status hxq_put_expiring(hxq_db *db, const void *key, uint32_t klen, const void *val,
                                    uint32_t vlen, uint64_t expires);

/* The key's expiry in *at (0: none). HXQ_NOT_FOUND if it is absent or
 * has expired. */
HXQ_API hxq_status hxq_expires(hxq_db *db, const void *key, uint32_t klen, uint64_t *at);

/*
 * Purge expired keys: walk the log from where the last step stopped, at
 * most `budget` bytes of it, and delete each key whose own record there
 * has expired (an ordinary DELETE: the change feed, replicas, snapshots
 * and hxq_count see it as one). *purged (if not NULL): how many. *done
 * (if not NULL) at the log's end: the pass is over, and the next step
 * starts another from its start (as one does after a compaction, and the
 * first of a handle). A pass that began there has seen every record.
 * A failure stops at that record, for the next step. HXQ_E_INVALID
 * without a clock or with budget 0; HXQ_E_BUSY in a transaction or with
 * an iterator open; HXQ_E_READONLY. Before 6.0 nothing can expire: *done
 * at once. Documents (keys 00 'd' ...) are left alone: with a docs
 * handle, hxq_docs_purge_step (hxq_doc.h) purges them too.
 */
HXQ_API hxq_status hxq_purge_step(hxq_db *db, uint64_t budget, uint64_t *purged, int *done);

HXQ_API hxq_status hxq_put(hxq_db *db, const void *key, uint32_t klen, const void *val,
                           uint32_t vlen);
/* HXQ_NOT_FOUND if the key is absent (and nothing is written). */
HXQ_API hxq_status hxq_delete(hxq_db *db, const void *key, uint32_t klen);
/* HXQ_OK if present, HXQ_NOT_FOUND if not. */
HXQ_API hxq_status hxq_exists(hxq_db *db, const void *key, uint32_t klen);

/*
 * Copy-out read into buf[0..cap). *vlen (if not NULL) is set to the value's
 * length whenever the key is found; if cap is smaller, the result is
 * HXQ_E_TOO_LARGE and buf is untouched, so buf NULL, cap 0 asks for the
 * length. The record's CRC is checked on every read: HXQ_E_CORRUPT if it
 * fails, and buf's contents are then unspecified.
 */
HXQ_API hxq_status hxq_get(hxq_db *db, const void *key, uint32_t klen, void *buf, uint32_t cap,
                           uint32_t *vlen);

/* Allocating read: *val is allocated through the handle's allocator and
 * released with hxq_free(db, *val). A 0-byte value gives *val NULL. */
HXQ_API hxq_status hxq_get_alloc(hxq_db *db, const void *key, uint32_t klen, void **val,
                                 uint32_t *vlen);
HXQ_API void hxq_free(hxq_db *db, void *p);

/*
 * Make every write so far durable: if anything was written since the last
 * sync, append a sync marker (format 2 and later), then sync the storage (fsync /
 * FlushFileBuffers for files). After it returns HXQ_OK, a crash loses
 * nothing written before the call. If the storage's sync fails, the handle
 * turns failed (HXQ_E_IO from then on): what reached the medium is unknown,
 * and retrying a failed fsync can falsely succeed. Close and reopen.
 * HXQ_E_NOMEM if the marker did not fit (RAM storage); nothing changed.
 * HXQ_E_BUSY while a transaction is open: it is made durable by its
 * commit.
 */
HXQ_API hxq_status hxq_sync(hxq_db *db);

/* Live keys. */
HXQ_API uint64_t hxq_count(const hxq_db *db);

typedef struct hxq_stats
{
    uint64_t keys;            /* live keys, as hxq_count */
    uint64_t log_bytes;       /* the log's size, header included */
    uint64_t live_bytes;      /* what the live records need, header
                                 included: about what hxq_compact leaves
                                 (it adds a checkpoint, and
                                 its sync marker) */
    uint64_t recovered_bytes; /* unsynced tail dropped (or, read-only,
                                 skipped) when this handle opened */
    uint32_t format_major;    /* the file's format: 1 to 13 */
    uint64_t checkpoint_at;   /* the newest checkpoint's offset, 0: none */
    uint64_t ordered_bytes;   /* the ordered index's memory, 0: not built */
    uint64_t epoch;           /* the log's epoch: one more at each compaction
                                 (format 4.1; 0 for an older file) */
    uint64_t compact_copied;  /* an incremental compaction in progress: bytes
                                 of the log read so far */
    uint64_t compact_left;    /* ... and still to read (writes add to it);
                                 both 0 with none in progress */
    uint64_t compress_in;     /* bytes of values this handle's puts stored
                                 compressed ... */
    uint64_t compress_out;    /* ... and what they took (prefix included) */
    uint64_t purged;          /* keys and documents this handle deleted
                                 by purging */
    uint32_t snapshots;       /* open snapshots ... */
    uint64_t snapshot_bytes;  /* ... and the memory their preimages take */
    uint32_t encrypted;       /* 1: the file is encrypted (11.0 to 13.0) */
    uint64_t reserved[8];     /* 0, until a later version says more */
} hxq_stats;

/* Fill *out. HXQ_E_INVALID for NULL arguments. */
HXQ_API hxq_status hxq_get_stats(const hxq_db *db, hxq_stats *out);

/* ---- compaction --------------------------------------------------------------- */

/*
 * Rewrite the log with only the live records (then a checkpoint), and
 * switch to it: the log stops growing with overwrites and deletes. Nothing
 * happens unless you call it; hxq_get_stats' log_bytes against live_bytes
 * tells when it is worth it. The result is synced, and of the
 * format the options ask for, or the file's own if that is newer (an older
 * file is upgraded: docs/FORMAT.md, "Compaction").
 *
 * File databases: the new log is written to <path>.compact, synced, and
 * renamed over <path> (POSIX: the directory is synced too), so a crash
 * leaves either the old database or the new one, never a mix; a writable
 * open deletes a leftover <path>.compact. RAM databases: a new buffer.
 * A custom storage: HXQ_E_INVALID; use hxq_compact_to.
 *
 * Every record is CRC-checked as it is copied (HXQ_E_CORRUPT stops it).
 * Any failure (NOMEM, I/O, CORRUPT) leaves the database exactly as it was,
 * except: if the rename happened but the directory sync after it failed,
 * the handle uses the new log and turns failed (HXQ_E_IO), as after any
 * failed sync. Needs memory for a second index while it runs.
 * HXQ_E_BUSY while an iterator or a transaction is open, or (Windows) while
 * a shared reader has the file open, which keeps Windows from renaming over
 * it; HXQ_E_READONLY on a read-only handle.
 */
HXQ_API hxq_status hxq_compact(hxq_db *db);

/*
 * The next compaction (whole or in steps, onto the database's own storage
 * or another) writes its copy encrypted under `to` (a new salt, so a new
 * key for the copy), or not encrypted with NULL: it encrypts, decrypts or
 * rekeys the database, which then goes on so (and needs `to` to be opened
 * from then on). Copied now. HXQ_E_BUSY while a compaction is in progress.
 */
HXQ_API hxq_status hxq_compact_crypto(hxq_db *db, const hxq_crypto *to);

/*
 * The same, into `dst`, an empty storage of yours (HXQ_E_INVALID if it is
 * not empty). On success the handle takes dst over (and closes it at
 * hxq_close) and closes its old storage. On failure dst is yours, cut back
 * to empty (if its truncate works). For custom storages: say, the other
 * bank of a two-bank flash.
 */
HXQ_API hxq_status hxq_compact_to(hxq_db *db, const hxq_storage *dst);

/*
 * Incremental compaction: the same compaction, in steps of bounded work,
 * between which the database is used as usual (reads, writes,
 * transactions, syncs, iterators, feeds).
 *
 *   hxq_compact_begin(db);      (or hxq_compact_begin_to(db, &dst))
 *   do ... hxq_compact_step(db, 64 << 10, &done) ... while (!done);
 *
 * begin starts the copy: `<path>.compact` for a file, a new buffer for
 * RAM, or dst (empty, as hxq_compact_to) for a custom storage, which the
 * handle takes over only when the compaction finishes. Each step reads on
 * through the log, at most `budget` bytes of it (at least one record),
 * copying the live records, and then those written since it began; the
 * step that reaches the log's end finishes it as hxq_compact does (a
 * checkpoint, a sync, the switch to the copy, a new epoch), and sets
 * *done. Writes made between steps are in the copy, and are read as the rest
 * is: a budget no larger than what is written between two steps never
 * reaches the end. hxq_stats' compact_copied and compact_left tell the
 * progress.
 *
 * begin: HXQ_E_BUSY while one is in progress, or while a transaction, an
 * iterator or a feed is open; otherwise as hxq_compact. step: HXQ_E_BUSY
 * while a transaction, an iterator or a feed is open; HXQ_E_INVALID with
 * none in progress or a budget of 0; HXQ_E_NOMEM stops the step where it
 * is, and the next one goes on from there; any other failure ends the
 * compaction (the database untouched) and is returned. hxq_compact_abort
 * drops it (a file's copy is deleted; a dst is cut back to empty and is
 * the caller's again); hxq_close does too. A crash before the switch
 * leaves the old database, as with hxq_compact.
 */
HXQ_API hxq_status hxq_compact_begin(hxq_db *db);
HXQ_API hxq_status hxq_compact_begin_to(hxq_db *db, const hxq_storage *dst);
HXQ_API hxq_status hxq_compact_step(hxq_db *db, uint64_t budget, int *done);
HXQ_API hxq_status hxq_compact_abort(hxq_db *db);

/*
 * Automatic steps (hxq_options.compact_step_bytes): while a compaction is
 * in progress, every hxq_put and hxq_delete that succeeds also does a step
 * of that budget, so the work spreads over the writes. A write inside a
 * transaction, or with a feed open, does none (a step could not run), nor
 * does any write while a docs handle is attached (use
 * hxq_docs_compact_step, hxq_doc.h). The write's own result is returned:
 * a step that runs out of memory is tried again at the next write; one
 * that fails otherwise ends the compaction, as hxq_compact_step does, and
 * hxq_stats then shows none in progress.
 */

/* ---- transactions ------------------------------------------------------------ */

/*
 * Several writes that take effect together, or not at all, also across a
 * crash:
 *
 *     hxq_begin(db);
 *     hxq_put(db, ...); hxq_delete(db, ...); ...
 *     if (all went well) hxq_commit(db); else hxq_rollback(db);
 *
 * Between hxq_begin and hxq_commit, hxq_put and hxq_delete belong to the
 * transaction, and every read (hxq_get, hxq_exists, iterators, hxq_count,
 * hxq_get_stats) sees its writes. A write that fails inside it leaves it
 * open and as it was without that write. One transaction at a time.
 *
 * hxq_begin: HXQ_E_BUSY if one is open already, or while a docs handle is
 * attached (use hxq_docs_begin, hxq_doc.h, which covers plain writes too;
 * hxq_commit and hxq_rollback are HXQ_E_BUSY for its transaction);
 * HXQ_E_READONLY on a read-only handle; HXQ_E_FORMAT on a file of format
 * 1 or 2 (hxq_compact upgrades it).
 *
 * hxq_commit appends the transaction's commit record. It is then durable
 * at the next hxq_sync or hxq_close, all of it; with HXQ_OPEN_SYNC_WRITES
 * the commit syncs (the writes inside do not sync one by one), and a
 * failed sync turns the handle failed. If the record cannot be appended
 * (HXQ_E_IO, HXQ_E_NOMEM), the transaction stays open: commit again or
 * roll back. A transaction that wrote nothing commits without writing.
 *
 * hxq_rollback puts the store back exactly as it was at hxq_begin (the
 * log is cut back too). It needs no memory; an I/O error turns the handle
 * failed (HXQ_E_IO), and the next open drops the unfinished transaction.
 * hxq_close rolls an open transaction back.
 *
 * While a transaction is open, hxq_sync, hxq_compact and hxq_compact_to
 * are HXQ_E_BUSY; hxq_commit and hxq_rollback are HXQ_E_BUSY while an
 * iterator is open. Both are HXQ_E_INVALID with no transaction open.
 * Memory: 24 bytes for each write in the transaction, until it ends.
 */
HXQ_API hxq_status hxq_begin(hxq_db *db);
HXQ_API hxq_status hxq_commit(hxq_db *db);
HXQ_API hxq_status hxq_rollback(hxq_db *db);

/* ---- checkpoints ----------------------------------------------------------------- */

/*
 * A checkpoint is the key index written into the log (22 bytes a key),
 * synced, and named by every sync marker after it: an open loads the
 * newest one and reads only the records after it, so opening costs what
 * was written since, not the whole log (format 4). hxq_sync and hxq_close
 * write one when it is due (see checkpoint_bytes), and a compaction ends
 * with one; hxq_checkpoint writes one now. Records before it are not read
 * at open, though every read still checks its record's CRC, and so does a
 * compaction; HXQ_OPEN_CHECK_ALL reads and checks them all.
 *
 * HXQ_E_FORMAT on a file of format 1 to 3 (hxq_compact upgrades it);
 * HXQ_E_TOO_LARGE if it would pass the 1 GiB value cap (about 48 million
 * keys; opens then read the whole log); HXQ_E_BUSY in a transaction or
 * with an iterator open; HXQ_E_READONLY; HXQ_E_NOMEM, HXQ_E_IO from the
 * storage (nothing is left of it; a failed sync fails the handle).
 */
HXQ_API hxq_status hxq_checkpoint(hxq_db *db);

/* ---- shared readers ----------------------------------------------------------- */

/*
 * A reader that runs beside a writer: open with HXQ_OPEN_SHARED (which is
 * read-only; with HXQ_OPEN_CREATE it is HXQ_E_INVALID). It takes no lock,
 * so it never keeps a writer out, and no writer keeps it out; a plain
 * read-only open still does both. It sees the database as of the writer's
 * last hxq_sync (or hxq_close, or synced write or commit): never part of a
 * transaction, never a write that is still unsynced. A database of format
 * 1 (no sync markers) is HXQ_E_FORMAT.
 *
 * hxq_refresh catches up to the writer's newest sync, all or nothing:
 * HXQ_E_NOMEM leaves the reader where it was; HXQ_E_CORRUPT if synced data
 * is damaged (nothing changes); a read error turns the handle failed. If
 * the writer compacted, the file now at the path is read from scratch,
 * into a second index swapped in when done (the reader keeps the old,
 * intact file until then). On Windows a writer cannot compact while a
 * shared reader has the file open (HXQ_E_BUSY). An encrypted database's
 * reader needs its key, and follows the writer's compactions under it. One
 * that encrypts, rekeys or decrypts (hxq_compact_crypto) is HXQ_E_KEY, the
 * reader staying where it was until opened again with the new key, or with
 * none: a reader with a key never takes a file that is not encrypted, whose
 * bytes nothing vouches for. HXQ_E_BUSY while an iterator or a docs handle
 * is open on the reader; HXQ_E_INVALID on a handle that is not shared.
 *
 * Handles share nothing: a writer handle and shared readers in one
 * process may each be used from their own thread (one thread at a time
 * per handle).
 */
HXQ_API hxq_status hxq_refresh(hxq_db *db);

/* ---- iteration ---------------------------------------------------------------- */

/*
 * Every live key once. The order is unspecified (today: the order in which
 * each key's current value was written). Any number of iterators may be
 * open; while one is, hxq_put and hxq_delete return HXQ_E_BUSY and
 * hxq_close refuses, so the set being walked cannot change. Reads are fine.
 *
 *     hxq_iter *it;
 *     const void *k; uint32_t kl, vl;
 *     if (hxq_iter_open(db, &it) == HXQ_OK) {
 *         while (hxq_iter_next(it, &k, &kl, &vl) == HXQ_OK)
 *             ...;   (hxq_iter_value(it, buf, cap, &vl) for the value)
 *         hxq_iter_close(it);
 *     }
 */
HXQ_API hxq_status hxq_iter_open(hxq_db *db, hxq_iter **out);

/*
 * Step to the next entry: *key points at its klen bytes, valid until the
 * next hxq_iter_next or hxq_iter_close; *vlen is its value's length. Any
 * of key, klen, vlen may be NULL. Each entry's record has its CRC checked.
 * HXQ_NOT_FOUND at the end; after the end or an error, every later call
 * returns the same status.
 */
HXQ_API hxq_status hxq_iter_next(hxq_iter *it, const void **key, uint32_t *klen,
                                 uint32_t *vlen);

/* The current entry's value, as hxq_get copies it out (TOO_LARGE with *vlen
 * set if cap is too small; the CRC is checked again). HXQ_E_INVALID if there
 * is no current entry: before the first next, or after the end or an error. */
HXQ_API hxq_status hxq_iter_value(hxq_iter *it, void *buf, uint32_t cap, uint32_t *vlen);

/* Free the iterator. NULL is fine. */
HXQ_API void hxq_iter_close(hxq_iter *it);

/*
 * Ordered iteration. Keys order bytewise: memcmp over the shorter length,
 * then the shorter key first (write numbers big-endian to keep them in
 * order). The first ordered iterator builds the ordered index from the
 * key index, reading each key's first bytes once; from then on every
 * write keeps it up to date, until the handle closes (HXQ_OPEN_ORDERED
 * builds it at open instead). It costs about 40 to 80 bytes a key
 * (hxq_stats.ordered_bytes), and a put of a new key may then also be
 * HXQ_E_NOMEM for it. It is memory only: the format does not change.
 * A compaction drops it (records move); it is built again when next
 * wanted, or at once with HXQ_OPEN_ORDERED.
 *
 * Entries come through hxq_iter_next, hxq_iter_value and hxq_iter_close,
 * and the rules of hxq_iter_open hold: writes are HXQ_E_BUSY while one is
 * open, and each entry's record has its CRC checked.
 */
#define HXQ_ITER_REVERSE 0x1u /* the largest key first */

/* The keys k with lo <= k < hi, in order (HXQ_ITER_REVERSE: backwards).
 * lo NULL: from the first key; hi NULL: to the last. lo >= hi: none.
 * HXQ_E_NOMEM if the ordered index does not fit; HXQ_E_IO, HXQ_E_CORRUPT
 * if a key cannot be read while building it. HXQ_E_INVALID for unknown
 * flags, or a length without its key. */
HXQ_API hxq_status hxq_iter_open_range(hxq_db *db, const void *lo, uint32_t lolen,
                                       const void *hi, uint32_t hilen, uint32_t flags,
                                       hxq_iter **out);

/* The keys that start with prefix[0..plen), in order (plen 0: every key). */
HXQ_API hxq_status hxq_iter_open_prefix(hxq_db *db, const void *prefix, uint32_t plen,
                                        uint32_t flags, hxq_iter **out);

/*
 * Go to key: the next hxq_iter_next gives the first key >= key in the
 * iterator's range (reverse: the last key <= key). It may go back as well
 * as forward, and after the end. HXQ_E_INVALID on an iterator from
 * hxq_iter_open; an error the iterator met before stays.
 */
HXQ_API hxq_status hxq_iter_seek(hxq_iter *it, const void *key, uint32_t klen);

/* ---- namespaces ---------------------------------------------------------------- */

/*
 * Independent keyspaces in one database: a namespace's keys are its own
 * (stored as 00 'n' name 00 key, docs/FORMAT.md), with the key-value API
 * below; one log, one sync and one transaction across them all, and the
 * change feed, replicas, snapshots, compaction and expiry as for any key.
 * A namespace exists while it has a key. hxq_count counts every key,
 * namespaces' too.
 *
 * hxq_ns_open: a handle on the namespace `name` (1 to 255 bytes); memory
 * only, nothing written. HXQ_E_TOO_LARGE if not even a one-byte key would
 * fit max_key_len after it. hxq_close is HXQ_E_BUSY while handles are open.
 * A key is 1 byte or more; with the namespace's 3 + name bytes before it,
 * it must fit max_key_len (HXQ_E_TOO_LARGE). Each call is as its
 * hxq_... namesake (status codes, busy rules, expiry).
 */
typedef struct hxq_ns hxq_ns;
HXQ_API hxq_status hxq_ns_open(hxq_db *db, const char *name, hxq_ns **out);
HXQ_API void hxq_ns_close(hxq_ns *ns);
HXQ_API hxq_status hxq_ns_put(hxq_ns *ns, const void *key, uint32_t klen, const void *val,
                              uint32_t vlen);
HXQ_API hxq_status hxq_ns_put_expiring(hxq_ns *ns, const void *key, uint32_t klen,
                                       const void *val, uint32_t vlen, uint64_t expires);
HXQ_API hxq_status hxq_ns_get(hxq_ns *ns, const void *key, uint32_t klen, void *buf,
                              uint32_t cap, uint32_t *vlen);
HXQ_API hxq_status hxq_ns_get_alloc(hxq_ns *ns, const void *key, uint32_t klen, void **val,
                                    uint32_t *vlen);
HXQ_API hxq_status hxq_ns_exists(hxq_ns *ns, const void *key, uint32_t klen);
HXQ_API hxq_status hxq_ns_expires(hxq_ns *ns, const void *key, uint32_t klen, uint64_t *at);
HXQ_API hxq_status hxq_ns_delete(hxq_ns *ns, const void *key, uint32_t klen);

/* Its keys (expired ones still there too, as hxq_count), counted in the
 * ordered index (built if it is not); kept until the next write. */
HXQ_API hxq_status hxq_ns_count(hxq_ns *ns, uint64_t *count);

/* Its keys in key order, as hxq_iter_open_range and _prefix within it:
 * keys are given (and hxq_iter_seek takes them) without the prefix. */
HXQ_API hxq_status hxq_ns_iter_open_range(hxq_ns *ns, const void *lo, uint32_t lolen,
                                          const void *hi, uint32_t hilen, uint32_t flags,
                                          hxq_iter **out);
HXQ_API hxq_status hxq_ns_iter_open_prefix(hxq_ns *ns, const void *prefix, uint32_t plen,
                                           uint32_t flags, hxq_iter **out);

/* Delete every key of the namespace: in one transaction of its own, or as
 * part of the one open. */
HXQ_API hxq_status hxq_ns_drop(hxq_ns *ns);

/* The i-th namespace in name order (bytewise): its name into name[0..cap)
 * (NUL-terminated; HXQ_E_TOO_LARGE if it does not fit) and its count.
 * HXQ_NOT_FOUND past the last. */
HXQ_API hxq_status hxq_ns_at(hxq_db *db, uint32_t i, char *name, uint32_t cap, uint64_t *count);

/* ---- snapshots ----------------------------------------------------------------- */

/* A position in a database's change feed: the log's epoch and an offset
 * in it (the change feed, below). */
typedef struct hxq_pos
{
    uint64_t epoch, off;
} hxq_pos;

/*
 * A consistent read view of the database as it was when the snapshot was
 * taken, kept while writes go on. The log is append-only and nothing is
 * cut back below a snapshot's end; what a write changes is the key index,
 * so while a snapshot is open every write first records, for each open
 * snapshot, what the key it writes held at that snapshot (its preimage),
 * the first time it writes that key. A snapshot costs memory in
 * proportion to the keys changed since it was taken (each one's key and
 * about 40 bytes: hxq_stats.snapshot_bytes), and nothing while none is
 * open.
 *
 * hxq_snapshot is HXQ_E_BUSY inside a transaction (a snapshot holds
 * committed state). While snapshots are open, writes may be HXQ_E_NOMEM
 * for a preimage (before anything is written); compaction, hxq_close and
 * hxq_refresh are HXQ_E_BUSY. A snapshot's iterators walk its view (CRC
 * checked, as hxq_iter_next does) and never make writes busy. Values
 * hxq_snap_get_alloc returns are freed with hxq_free on the database.
 */
typedef struct hxq_snap hxq_snap;

HXQ_API hxq_status hxq_snapshot(hxq_db *db, hxq_snap **out);
HXQ_API hxq_status hxq_snap_get(hxq_snap *s, const void *key, uint32_t klen, void *buf,
                                uint32_t cap, uint32_t *vlen);
HXQ_API hxq_status hxq_snap_get_alloc(hxq_snap *s, const void *key, uint32_t klen, void **val,
                                      uint32_t *vlen);
HXQ_API hxq_status hxq_snap_exists(hxq_snap *s, const void *key, uint32_t klen);
HXQ_API uint64_t hxq_snap_count(const hxq_snap *s);
/* An iterator over the snapshot's keys, as hxq_iter_open's (then
 * hxq_iter_next, hxq_iter_value, hxq_iter_close). */
HXQ_API hxq_status hxq_snap_iter_open(hxq_snap *s, hxq_iter **out);
/*
 * The snapshot's keys in key order, as hxq_iter_open_range and
 * hxq_iter_open_prefix give the database's (HXQ_ITER_REVERSE too; no
 * hxq_iter_seek). Built on the database's ordered index (built if it is
 * not) and the snapshot's preimages in key order (built by the first, and
 * kept up to date by the writes after it: about 40 bytes more a changed
 * key). Each step seeks both again from the last key given, so writes
 * between steps are fine.
 */
HXQ_API hxq_status hxq_snap_iter_open_range(hxq_snap *s, const void *lo, uint32_t lolen,
                                            const void *hi, uint32_t hilen, uint32_t flags,
                                            hxq_iter **out);
HXQ_API hxq_status hxq_snap_iter_open_prefix(hxq_snap *s, const void *prefix, uint32_t plen,
                                             uint32_t flags, hxq_iter **out);

/* HXQ_E_BUSY (nothing done) while one of its iterators is open; a copy of
 * it in progress is dropped. NULL is HXQ_OK. */
HXQ_API hxq_status hxq_snap_close(hxq_snap *s);

/*
 * The position in the change feed (hxql.h, below) that the snapshot is the
 * database at: its end, if the log was synced to there when it was taken
 * (hxq_sync, then hxq_snapshot). HXQ_NOT_FOUND if it was not.
 */
HXQ_API hxq_status hxq_snap_pos(const hxq_snap *s, hxq_pos *pos);

/*
 * A copy of the snapshot: a compacted database of its keys into dst (an
 * empty storage), while writes go on. The copy ends with a checkpoint and
 * a sync; it is the caller's (the database never uses it). If the snapshot
 * has a position (hxq_snap_pos), the copy is a replica at it: hxq_replicate
 * from the database goes on from there. The documents layer's checkpoint
 * section is left out (it describes the database now): a docs handle on
 * the copy learns its collections by reading it.
 *
 * In steps, as hxq_compact_step: begin, then steps of at most `budget`
 * bytes of the log read until *done. HXQ_E_NOMEM in a step stops it where
 * it is; another failure ends the copy, dst cut back to empty. abort (and
 * hxq_snap_close) drop a copy in progress the same way. hxq_snap_copy_to
 * is begin and one step to the end. HXQ_E_BUSY for a second copy of the
 * same snapshot at once; HXQ_E_INVALID for a dst that is not empty.
 */
HXQ_API hxq_status hxq_snap_copy_to(hxq_snap *s, const hxq_storage *dst);
HXQ_API hxq_status hxq_snap_copy_begin(hxq_snap *s, const hxq_storage *dst);
HXQ_API hxq_status hxq_snap_copy_step(hxq_snap *s, uint64_t budget, int *done);
HXQ_API hxq_status hxq_snap_copy_abort(hxq_snap *s);

/*
 * A namespace in a snapshot: as hxq_snap_get, _get_alloc, _exists and
 * _iter_open_range / _prefix, for the namespace of ns (a handle on the
 * snapshot's database), keys without its prefix.
 */
HXQ_API hxq_status hxq_snap_ns_get(hxq_snap *s, hxq_ns *ns, const void *key, uint32_t klen,
                                   void *buf, uint32_t cap, uint32_t *vlen);
HXQ_API hxq_status hxq_snap_ns_get_alloc(hxq_snap *s, hxq_ns *ns, const void *key,
                                         uint32_t klen, void **val, uint32_t *vlen);
HXQ_API hxq_status hxq_snap_ns_exists(hxq_snap *s, hxq_ns *ns, const void *key, uint32_t klen);
HXQ_API hxq_status hxq_snap_ns_iter_open_range(hxq_snap *s, hxq_ns *ns, const void *lo,
                                               uint32_t lolen, const void *hi, uint32_t hilen,
                                               uint32_t flags, hxq_iter **out);
HXQ_API hxq_status hxq_snap_ns_iter_open_prefix(hxq_snap *s, hxq_ns *ns, const void *prefix,
                                                uint32_t plen, uint32_t flags, hxq_iter **out);

/* ---- the change feed ------------------------------------------------------------ */

/*
 * The changes a database has committed and synced, from a position on.
 * A position is the log's epoch and an offset in it, at the end of a
 * unit: a write outside a transaction is a unit of one change, a
 * committed transaction a unit of all its changes. A compaction rewrites
 * the log in a new epoch (hxq_stats.epoch), so a position from before it
 * is HXQ_E_STALE: start again from the new epoch's beginning (from NULL),
 * which then gives every live key once.
 *
 * Only what is synced: a feed reads up to the last sync marker, so a
 * consumer never takes a write that a crash could lose, nor any part of a
 * transaction rolled back. On a writer, each hxq_sync (or a write with
 * HXQ_OPEN_SYNC_WRITES) lets it go further; on a shared reader, each
 * hxq_refresh. Writes go on while a feed is open; hxq_close, compaction,
 * and a refresh onto a file a writer compacted are HXQ_E_BUSY. A file of
 * format 1 (no markers) is HXQ_E_FORMAT.
 */
/* (hxq_pos: above, with the snapshots) */

typedef struct hxq_feed hxq_feed;

#define HXQ_CHANGE_PUT 1
#define HXQ_CHANGE_DELETE 2

typedef struct hxq_change
{
    int op;          /* HXQ_CHANGE_PUT or HXQ_CHANGE_DELETE */
    const void *key; /* valid until the next hxq_feed_next or the close */
    uint32_t klen;
    uint32_t vlen;   /* a put's value length: hxq_feed_value reads it */
    const void *val; /* for hxq_apply: a put's value (the feed sets NULL) */
    int last;        /* the last change of its unit */
    uint64_t expires; /* a put's expiry (hxq_put_expiring), 0: none; a
                         replica keeps it (it must have a clock) */
    uint64_t reserved[4]; /* 0 (else hxq_apply is HXQ_E_INVALID): start one of
                             your own from zeros */
} hxq_change;

/*
 * A feed from *from, a position a feed handed out (NULL: the start of the
 * current epoch). HXQ_E_STALE for another epoch; HXQ_E_INVALID for an
 * offset that is not a unit's end (the record there must be whole, with a
 * good CRC, and not a COMMIT; or it is the end of what is synced).
 */
HXQ_API hxq_status hxq_feed_open(hxq_db *db, const hxq_pos *from, hxq_feed **out);

/*
 * The next change, in log order. HXQ_NOT_FOUND when nothing more is
 * synced: call again after a sync or refresh, and it goes on from there.
 * Each record's CRC is checked; an error stays.
 */
HXQ_API hxq_status hxq_feed_next(hxq_feed *f, hxq_change *ch);

/* The current change's value, as hxq_get copies it out (the CRC checked
 * again). HXQ_E_INVALID with no current change. */
HXQ_API hxq_status hxq_feed_value(hxq_feed *f, void *buf, uint32_t cap, uint32_t *vlen);

/* The position after the last whole unit given: resume from it. */
HXQ_API hxq_status hxq_feed_pos(const hxq_feed *f, hxq_pos *pos);

HXQ_API void hxq_feed_close(hxq_feed *f); /* NULL is fine */

/* ---- replicas ------------------------------------------------------------------- */

/*
 * A replica is a database that takes a primary's units through hxq_apply
 * (or hxq_replicate), and keeps the position after the last one under a
 * key of its own (00 'r', which a feed of the replica leaves out, so a
 * replica can feed another). A replica takes no writes of its own: it is
 * the primary's copy as of that position, across a crash too.
 */
#define HXQ_APPLY_RESET 0x1u /* empty the replica first, in the same transaction */

/*
 * Apply one unit, changes ch[0..n) (each a put, with its value in val, or
 * a delete), and store end, the position after it: all in one transaction.
 * A delete of an absent key is no change. A unit at or before the stored
 * position (the same epoch) was applied already: HXQ_OK, nothing done.
 * HXQ_E_STALE if the stored position is of another epoch (the primary
 * compacted: apply its new epoch from the start, with HXQ_APPLY_RESET).
 * HXQ_E_BUSY with a transaction open or a docs handle attached (attach it
 * after applying); HXQ_E_FORMAT before format 3; HXQ_E_INVALID for a bad
 * change or flag. Anything that fails leaves the replica as it was.
 */
HXQ_API hxq_status hxq_apply(hxq_db *replica, const hxq_change *ch, size_t n,
                             const hxq_pos *end, uint32_t flags);

/* The position the replica has applied up to; HXQ_NOT_FOUND if none. */
HXQ_API hxq_status hxq_replica_pos(hxq_db *replica, hxq_pos *pos);

/* Empty the replica, its position too, in one transaction. */
HXQ_API hxq_status hxq_replica_reset(hxq_db *replica);

/*
 * Catch the replica up with the primary: a feed from the replica's
 * position (or, for a new replica or after the primary compacted, from the
 * start, the first unit emptying the replica first), each unit applied as
 * above; at most max_units (0: all that is synced). *applied (if not NULL)
 * gets how many. A failure stops it there: the units before it stay
 * applied, and the replica is the primary as of the last one.
 */
HXQ_API hxq_status hxq_replicate(hxq_db *primary, hxq_db *replica, uint64_t max_units,
                                 uint64_t *applied);

#ifdef __cplusplus
}
#endif

#endif /* HXQL_H */
