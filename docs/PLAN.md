# hxql: Phase 1 plan

Status: accepted with the decisions in section 6. Milestone 1 (skeleton) is done; the API in section 3 is the target, and `include/hxql.h` declares only what exists so far.

## 1. Architecture

```
application
  -> hxql.h                public API (opaque handles, status codes)
  -> [hxq_doc / query]    Phase 3, optional, compiled out by HXQ_ENABLE_DOCS
  -> kv engine             append-only log + in-memory hash index
  -> hxq_storage vtable   RAM adapter, file adapter (POSIX / Win32), later flash
  -> hxq_alloc hooks      malloc/realloc/free + user pointer
```

* Pure C99, no third-party dependencies, no global mutable state, no threads.
* Every allocation goes through the allocator hooks on the handle. Every byte of I/O goes through the storage vtable, so the core never includes `<stdio.h>` or OS headers.
* Single writer, single process. One `hxq_db*` must not be used from two threads at once; this is documented, not enforced (locking is Phase 2).
* The KV engine is fully usable without the document layer.

## 2. File layout

```
hxql/
  Makefile                  make test (through hxci), make test-alone, make lib
  hxci.toml                 the test binaries hxci runs
  LICENSE                   CC0 1.0
  README.md, AGENTS.md, CLAUDE.md
  include/hxql.h            public KV API, status codes, options
  include/hxq_storage.h     storage + allocator interfaces (for custom adapters)
  src/hxq_core.c            options, status, allocator hooks
  src/hxq_db.c              open (rebuild scan)/close/put/get/delete/exists/sync; iteration
  src/hxq_index.c           the key index (hash -> offset), on hxds' avlhash
  src/hxq_format.c          header + record encode/decode, little-endian helpers, CRC32C
  src/hxq_storage_ram.c     growable RAM buffer adapter
  src/hxq_storage_file.c    file adapter; POSIX and Win32 sections behind #ifdef
  src/hxq_internal.h        shared by the sources and the tests
  docs/FORMAT.md            on-disk format spec (normative)
  tests/<suite>.c           one hxtests binary per suite: build/tests/run_tests_<suite>
  examples/kv_basic.c
```

The brief's `db_*` names become `hxq_*`, matching the short prefixes of the other hx* libraries (`hxm_`, `hxu_`).

## 3. Public API (Phase 1)

```c
typedef enum {
  HXQ_OK = 0, HXQ_NOT_FOUND, HXQ_E_INVALID, HXQ_E_NOMEM, HXQ_E_IO,
  HXQ_E_CORRUPT, HXQ_E_TOO_LARGE, HXQ_E_FORMAT /* version mismatch */,
  HXQ_E_READONLY, HXQ_E_BUSY /* iterator open during write */
} hxq_status;

typedef struct hxq_db hxq_db;
typedef struct hxq_iter hxq_iter;

typedef struct {
  const hxq_allocator* alloc;    /* NULL = malloc/free */
  const hxq_storage*   storage;  /* NULL = file adapter on `path` */
  uint32_t flags;                 /* HXQ_OPEN_CREATE | HXQ_OPEN_READONLY | HXQ_OPEN_RAM */
  uint32_t max_key_len;           /* 0 = default 1 KiB, hard cap 64 KiB */
  uint32_t max_value_len;         /* 0 = default 16 MiB, hard cap 1 GiB */
  uint32_t initial_buckets;       /* 0 = default */
} hxq_options;

void        hxq_options_init(hxq_options* o);
hxq_status hxq_open(const char* path, const hxq_options* o, hxq_db** out);
hxq_status hxq_close(hxq_db* db);                      /* flushes, frees */

hxq_status hxq_put(hxq_db*, const void* key, uint32_t klen, const void* val, uint32_t vlen);
hxq_status hxq_delete(hxq_db*, const void* key, uint32_t klen); /* NOT_FOUND if absent */
hxq_status hxq_exists(hxq_db*, const void* key, uint32_t klen);

/* Copy-out read: caller's buffer. If cap is too small, returns HXQ_E_TOO_LARGE
   and sets *vlen to the needed size, so a NULL/0 call queries the length. */
hxq_status hxq_get(hxq_db*, const void* key, uint32_t klen, void* buf, uint32_t cap, uint32_t* vlen);
/* Allocating read: *val allocated with the db's allocator, release with hxq_free(db, val). */
hxq_status hxq_get_alloc(hxq_db*, const void* key, uint32_t klen, void** val, uint32_t* vlen);
void        hxq_free(hxq_db*, void* p);

/* Iteration over live keys, unspecified order. Writes while an iterator is open
   return HXQ_E_BUSY. Key/value pointers are valid until the next hxq_iter_next. */
hxq_status hxq_iter_open(hxq_db*, hxq_iter** out);
hxq_status hxq_iter_next(hxq_iter*, const void** key, uint32_t* klen, uint32_t* vlen); /* NOT_FOUND at end */
hxq_status hxq_iter_value(hxq_iter*, void* buf, uint32_t cap, uint32_t* vlen);
void        hxq_iter_close(hxq_iter*);

hxq_status hxq_sync(hxq_db*);   /* Phase 1: flush to adapter; Phase 2 adds fsync semantics */
const char* hxq_status_str(hxq_status);
```

Changes made while building it: `hxq_count(db)` returns the number of live keys; the storage functions return 0 or an `hxq_status` (`HXQ_E_NOMEM` from an adapter that ran out of memory, anything else nonzero is `HXQ_E_IO`); `hxq_open` with `o->storage` takes the storage over only on success. Writes are all or nothing: a failed append or index update is truncated away, and if that truncate fails the handle refuses everything with `HXQ_E_IO`. Every `hxq_get` checks the record's CRC. Iteration (milestone 6) walks the log and returns each PUT record the index still points at, so it needs no memory per key; every entry's CRC is checked. While an iterator is open, `hxq_close` returns `HXQ_E_BUSY` and closes nothing, as writes do.

Ownership rules: the library never keeps pointers to caller buffers after a call returns; everything the library allocates is freed by `hxq_free`, `hxq_iter_close` or `hxq_close`.

Storage interface (`hxq_storage.h`): `read(at, buf, n)`, `append(buf, n, &offset)`, `size()`, `sync()`, `truncate(n)`, `close()`, plus a `void* ctx`. Positional reads plus append only, which maps cleanly to flash later.

## 4. On-disk format v1 (all integers little-endian)

The normative specification is [FORMAT.md](FORMAT.md); this section is the design record.

File header, 32 bytes:

| off | size | field |
|---|---|---|
| 0 | 8 | magic `"HXQLDB\0\x01"` |
| 8 | 2 | format major (1) |
| 10 | 2 | format minor (0) |
| 12 | 4 | flags (0) |
| 16 | 8 | reserved (0) |
| 24 | 4 | reserved (0) |
| 28 | 4 | CRC32C of bytes 0..27 |

Record, 20-byte header then payload:

| off | size | field |
|---|---|---|
| 0 | 1 | op: 1 = PUT, 2 = DELETE (tombstone); 3+ reserved for commit markers |
| 1 | 1 | record flags (0) |
| 2 | 2 | key length |
| 4 | 4 | value length (0 for tombstone) |
| 8 | 8 | txn id (0 in Phase 1; reserved for Phase 4) |
| 16 | 4 | CRC32C over header bytes 0..15 + key + value |
| 20 | klen + vlen | key, value |

* CRC32C is in Phase 1 (a ~40-line table implementation, no dependency) because the format should not change shape in Phase 2. Phase 2 adds the recovery policy around it.
* Reading rules (milestone 2, `src/hxq_format.c`, pinned by golden bytes in `tests/format.c`):
  * Header: bad magic, bad CRC or major 0 is `HXQ_E_CORRUPT`; any other major than 1 is `HXQ_E_FORMAT`. Any minor of major 1 is accepted, and header flags and reserved bytes are ignored, so a later minor may only add what older readers can safely skip.
  * Record: an op other than PUT/DELETE, nonzero record flags, key length 0, value length over 1 GiB, a tombstone with a value, or a payload past the end of the file is `HXQ_E_CORRUPT`, decided from the 20-byte header before anything after it is read. A well-formed record over this handle's `max_key_len` / `max_value_len` is `HXQ_E_TOO_LARGE`. The txn id is not checked in Phase 1. New ops (commit markers) therefore need a new major.
  * Keys are 1..65535 bytes; an empty key is invalid.
* Open/rebuild scans records, validates every length against the limits and the remaining file size before reading, checks the CRC, and inserts into the index. Phase 1 policy: a bad or short record at the tail is reported as `HXQ_E_CORRUPT` and the file is left untouched; Phase 2 decides tail truncation vs mid-file corruption.
* Index entry: 64-bit key hash (FNV-1a 64 or a small seeded hash) + record offset + key length; collisions are resolved by comparing the actual key read from storage (decision 4).

## 5. Phase 1 milestones (each a separate commit)

1. Skeleton: Makefile, headers, status codes, allocator hooks, hxci wired up with one passing test.
2. Format: LE helpers, CRC32C, header + record encode/decode, with round-trip and malformed-input tests.
3. Storage adapters: RAM and file, with a shared adapter conformance test run against both.
4. Index: hash table with growth and deletion, tested with forced collisions.
5. KV core: open/put/get/delete/exists/close + rebuild-on-reopen; randomized CRUD against a reference model.
6. Iteration, example program, `docs/FORMAT.md`, README.
7. Failed-allocation injection via the allocator hooks; ASan/UBSan are on for every test build already. Done as `tests/nomem.c`: one script over the whole API, run with each allocation failing (once, and from there on), on RAM, file and custom storage; after each call the store must agree with a model, and nothing may leak.

## 6. Decisions

1. **License**: CC0 1.0, like the other hx* projects.
2. **Build and tests**: a plain Makefile, like hxmix and hxui. `HXCI ?= ../hxci`; `make test` builds hxci from its sources into `build/hxci` and runs every suite through it; `make test-alone` runs the same binaries without it. Tests use hxci's `hxtests.h` (`HXTEST`, `HXCHECK_*`, `HXREQUIRE_*`, `HXTESTS_MAIN`); each `tests/<suite>.c` is one binary, compiled with `-MD` depfiles so `hxci run --affected` works, and sanitized (ASan + UBSan).
3. **Name prefix**: `hxq_` / `HXQ_`, flat headers `include/hxql.h` and `include/hxq_storage.h`. Internal functions are `hxq__name`.
4. **Index**: hash + offset only, keys re-read from storage on a hash match. Built on hxds (`../hxds`, the containers extracted from microgarbage): avlhash with a context pointer on its callbacks and caller-driven growth into new buffers from hxql's allocator.
5. **Limits**: key 64 KiB cap (u16 field), value 1 GiB cap, defaults 1 KiB and 16 MiB.
6. **C standard**: C99, `-Wall -Wextra -Wshadow -Wpedantic` for the library (tests drop `-Wpedantic`: the harness's `HXTEST` macro is not pedantic-clean).

## 7. Failure modes to design around

* Torn or short write at the tail (crash during append).
* Length fields that point past end-of-file or would overflow `size_t` on 32-bit targets.
* Allocation failure in the middle of index growth: the index must stay usable.
* Writes during iteration (blocked with `HXQ_E_BUSY`).
* Opening a file with a newer format major (refuse with `HXQ_E_FORMAT`).
* Unbounded log growth until compaction exists (Phase 2); documented.
