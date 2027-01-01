# hxql: plan

Status: Phase 1 (sections 1-7, milestones 1-7), Phase 2 (section 8: durability, recovery, locking, compaction; milestones 8-11) and Phase 3 (section 9: documents and queries, milestones 12-16) are done. Phase 4 (section 10: transactions, milestones 17-18) is done. Phase 5 (section 11: concurrent readers, milestones 19-20) is done. Phase 6 (section 12: fast open, milestones 21-22) is done. Phase 7 (section 13: flash storage, milestones 23-24) is done. Phase 8 (section 14: a command-line tool, milestones 25-26) is done. Phase 9 (section 15: ordered keys, milestones 27-28) is done. Phase 10 (section 16: a change feed, milestones 29-30) is done. Phase 11 (section 17: incremental compaction, milestones 31-32) is done. Phase 12 (section 18: value compression, milestones 33-34) is done. Phase 13 (section 19: snapshots, milestones 35-36) is done. Phase 14 (section 20: document snapshots, milestones 37-38) is done. Phase 15 (section 21: key expiry, milestones 39-40) is done. Phase 16 (section 22: namespaces, milestones 41-42) is done. Phase 17 (section 23: indexes in checkpoints, milestones 43-44) is done. Phase 18 (section 24: indexes kept through compactions, milestones 45-46) is done. Phase 19 (section 25: document expiry, milestones 47-48) is done. Phase 20 (section 26: aggregates, milestones 49-50) is done. Phase 21 (section 27: rows, finished, milestones 51-52) is done. Phase 22 (section 28: better indexes, milestones 53-54) is done. Phase 23 (section 29: array elements, milestones 55-56) is done. Phase 24 (section 30: expressions, milestones 57-58) is done. The road to 1.0 (section 31: Phases 25-29, milestones 59-74) is planned; Phase 25 (section 32: encryption at rest, milestones 59-60) is done. Phase 26 (section 33: partial updates, milestones 61-62) is done. Phase 27 (section 34: element match and unwind, milestones 63-64) is done. Phase 28 (section 35: better indexes and explain) is done (milestones 65-66). Phase 29 (section 36: 1.0 readiness, milestones 67-74) is next. `include/hxql.h` declares only what exists.

## 1. Architecture

```
application
  -> hxql.h                public API (opaque handles, status codes)
  -> [hxq_doc / query]    Phase 3, optional, built only with HXQ_ENABLE_DOCS (section 9)
  -> kv engine             append-only log + in-memory hash index
  -> hxq_storage vtable   RAM adapter, file adapter (POSIX / Win32), later flash
  -> hxq_alloc hooks      malloc/realloc/free + user pointer
```

* Pure C99, no third-party dependencies (but Monocypher, vendored, for the cipher: Phase 25), no global mutable state, no threads.
* Every allocation goes through the allocator hooks on the handle. Every byte of I/O goes through the storage vtable, so the core never includes `<stdio.h>` or OS headers.
* Single writer, single process. One `hxq_db*` must not be used from two threads at once; this is documented, not enforced. Files are locked (Phase 2, milestone 10): one writer or many readers.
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
* Phase 2 adds: unsynced writes reaching the medium in any order; a failed fsync; two processes opening one file; a crash in the middle of a compaction.

## 8. Phase 2: durability, crash recovery, locking, compaction

Decided (2026-12-20): recovery by **sync markers** (a format change, major 2); compaction is **explicit**, with stats so the application decides when; **OS file locks** on the file adapter.

### Crash model

Writes reach the medium only at a sync, and between syncs in any order: after a power cut, the unsynced part of the log can be cut short, missing pieces, zero-filled, or hold pieces of later records without earlier ones. Everything appended before a sync that returned OK survives. Phase 2's promise: after a crash, open gives the state after some prefix of the writes, at least everything up to the last successful sync; and real damage to synced data is reported (`HXQ_E_CORRUPT`), never silently dropped.

### Format 2.0: sync markers

* New databases are written as major 2. A 1.x file still opens and is written as 1.x (no markers; Phase 1's strict reading), until a compaction rewrites it as 2.0. A 1.0 reader refuses a 2.0 file with `HXQ_E_FORMAT`, as FORMAT.md 1.0 already says.
* New op 3, SYNC: key length 0, value length 16, the value is the 8 bytes `"HXQLSYNC"` then the u64 offset of the marker itself; flags and txn 0; the usual CRC. Anything else with op 3 is corrupt.
* `hxq_sync` (and `hxq_close`) append a marker if anything was written since the last one, then sync the storage. A marker names its own offset so that it can be recognised by a byte search, without the record boundaries before it.

### Recovery at open (2.0 files)

The scan stops at the first bad record, at offset X (a malformed header, a length past the end, a CRC mismatch, a bad marker). It then searches [X, end) byte by byte for a valid marker (header, magic, own offset = its position, CRC):

* found: synced data is damaged: `HXQ_E_CORRUPT`, nothing changed (as in Phase 1);
* not found: [X, end) was never synced: a writable open truncates it (and syncs); a read-only open ignores it. `hxq_stats` reports the bytes dropped.

The valid records before X are kept even if they come after the last marker. A record over the handle's limits stays `HXQ_E_TOO_LARGE`, not damage.

### Durability

* `HXQ_OPEN_SYNC_WRITES`: every put and delete appends a marker and syncs before it returns.
* A failed storage sync fails the handle (every later call `HXQ_E_IO`): after a failed fsync the page cache's state is unknown, and retrying can falsely succeed.
* The POSIX file adapter syncs the directory after creating the file (and after a compaction's rename), so the file's name is durable too.

### Locking

The file adapter locks the file: exclusive for a writable open, shared for read-only. A conflict is the new status `HXQ_E_LOCKED`. POSIX: open file description locks (`F_OFD_SETLK`, Linux) where available, so two handles in one process conflict too; else `fcntl` record locks, which only exclude other processes (documented). Windows: `LockFileEx` on a byte range past any real data, so reads are never blocked. `HXQ_OPEN_NOLOCK` skips it (for file systems without locks). Custom storages do their own.

### Compaction and stats

* `hxq_stats(db, &st)`: live keys, live bytes, log bytes, bytes dropped by recovery at open, the format major.
* `hxq_compact(db)`: rewrite the live records into a new log, ending with a marker, and switch to it atomically. File: a temp file next to the database (`<path>.compact`), synced, renamed over it, directory synced; RAM: a new buffer. The new index is built while copying, so a failure at any point (NOMEM, I/O) leaves the database exactly as it was. Memory: a second index, briefly.
* `hxq_compact_to(db, dst)`: the same into a caller's empty storage, which the handle then takes over (closing its old one); for custom storages, e.g. the other flash bank.
* Both are `HXQ_E_BUSY` while an iterator is open, `HXQ_E_READONLY` on a read-only handle. Compaction upgrades a 1.x file to 2.0.
* A crash during compaction leaves `<path>.compact` behind: a writable open of `<path>` deletes it once it holds the lock (the rename had not happened, so the database is the old one, intact).
* Windows cannot rename over a file that is open without `FILE_SHARE_DELETE`; the adapter opens with it, and the replace uses `MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)` while the old handle is still open, so the lock is never let go. To be checked under wine, and on real Windows when available.

### Milestones (each a separate commit)

8. Format 2.0 and sync markers: encode/decode, new databases as 2.0, 1.x still read and written; markers from `hxq_sync`/`hxq_close`; `HXQ_OPEN_SYNC_WRITES`; failed sync fails the handle; directory sync on create; FORMAT.md 2.0. Done. A put now reserves its index slot before appending (`hxq__index_reserve`), so after the append nothing can fail for memory; with `HXQ_OPEN_SYNC_WRITES` the record and its marker are synced before the index changes, and a marker that cannot be appended takes its record with it.
9. Recovery: the marker search; truncate or ignore the unsynced tail; `hxq_stats` (first fields). Tested with a storage that simulates power cuts: the unsynced tail cut short, zeroed, or with pieces dropped, at every point of a script, checked against a model that allows exactly the prefixes from the last sync on. Done, with two additions: an unfinished new database (at most 32 bytes, each the header's or zero) is started again by a writable open; and 1.x files, which have no markers, drop a tail that is plainly a write cut short (under a record header left, a last record reaching or running past the end, or zeros), so a crash cannot leave one unopenable. A record over the handle's limits whose CRC fails counts as damage (garbage can look like a huge record). The stats call is `hxq_get_stats(db, &st)` (a function cannot share the `hxq_stats` type's name). `tests/crash.c` runs 3000 simulated power cuts.
10. Locking: `HXQ_E_LOCKED`, `HXQ_OPEN_NOLOCK`, POSIX and Windows (under wine). Done. The Windows adapter now opens with every share mode (the lock decides; `FILE_SHARE_DELETE` is there for milestone 11's rename) and maps a sharing violation to `HXQ_E_LOCKED`. Tests: two handles in one process (Linux, Windows), a forked process, a process that dies holding the lock; `tests/storage.c` is also built as the suite `lockfcntl` with `-DHXQ_NO_OFD_LOCKS`, so the fcntl record-lock fallback (macOS, BSDs) runs on Linux too.
11. Compaction: `hxq_compact`, `hxq_compact_to`, `hxq_stats` live bytes (the index entry keeps the value length); the atomic replace in the file adapter; failure injection at every step, and the `nomem` script extended. Done. The database holds its index by pointer, so the copy's index is built beside it and swapped in. Each live record is copied with its header unchanged (the CRC covers no offsets) and CRC-checked on the way; a copy whose live count differs from the index is HXQ_E_CORRUPT. The file adapter keeps its path, the temp's path and (POSIX) the directory's, made at open in the OS's form, so the rename, the delete of a temp and the leftover cleanup allocate nothing. Windows: `MoveFileExW(REPLACE_EXISTING | WRITE_THROUGH)` with the old handle open; if Windows refuses, the old handle is closed and the move tried again, and if that fails too the old file is reopened and relocked (or the handle fails). Under wine the first move always succeeds, so that fallback is unverified until it runs on real Windows. Tests: kv.c (files, RAM, rules, `hxq_compact_to`, 651 failed appends/reads/syncs in turn, rot, no temp file, 1.x upgrade, leftovers), the nomem script compacts on every storage, and the crash simulator compacts onto a second medium in about half its trials.

Phase 2 is complete.

## 9. Phase 3: documents and queries

Decided (2026-12-20): documents are **CBOR** (a deterministic subset); queries are a **text QL compiled to a filter tree** that C can also build directly; queries **scan first**, and declared **secondary indexes** come in a later milestone; documents live in **named collections** inside one database. The smaller choices below marked *(default)* were made while writing this plan; any of them can be overruled before its milestone starts.

### Shape

* Optional: built only with `-DHXQ_ENABLE_DOCS` (the Makefile's test build turns it on). Without it the library is exactly the KV store. New sources `src/hxq_cbor.c`, `src/hxq_json.c`, `src/hxq_doc.c`, `src/hxq_query.c`, `src/hxq_ql.c`, `src/hxq_dindex.c`; one public header, `include/hxq_doc.h`. Same rules as the rest: C99, allocator hooks, no globals, no OS headers.
* A **docs handle** over an open database: `hxq_docs_open(db, &docs)` scans the store once to learn its collections (and, later, build indexes); `hxq_docs_close`. Document writes go through it, so its in-memory state stays in step. While a docs handle is open, `hxq_compact` on the database is `HXQ_E_BUSY`; `hxq_docs_compact` compacts and rebuilds what depends on record offsets.
* **Keys** *(default)*: keys starting with byte `0x00` are reserved for hxql. A document is the KV pair `00 'd' <collection> 00 <id>` → CBOR bytes; a collection's metadata (declared indexes) is `00 'm' <collection>`. Collection names are 1..255 bytes of UTF-8 without `00`. From milestone 13 on, `hxq_put` / `hxq_delete` refuse keys starting with `00` (`HXQ_E_INVALID`), on every build, so a database means the same with or without the docs layer. Plain iterators still see every key. FORMAT.md gains a section for this layout (it is a convention over the KV format, not a format change: no new major).
* **Ids** *(default)*: a document's id is the caller's bytes (`hxq_doc_put(docs, coll, id, idlen, doc, len)`), or `hxq_doc_insert` assigns the next unsigned 64-bit id (8 bytes big-endian, so ids sort in insertion order), one past the largest found at open.

### Documents: a CBOR subset

* Accepted (RFC 8949): unsigned and negative integers (the range of int64, plus uint64 above it), byte strings, UTF-8 text strings (validated), arrays, maps whose keys are text, `false`, `true`, `null`, and floats (half, single, double). Not accepted: tags, `undefined`, simple values other than those, indefinite lengths, duplicate map keys, and nesting deeper than 32 (an option).
* Stored **deterministically** (RFC 8949 section 4.2.1): shortest integer and length heads, floats in the shortest form that keeps the value exactly, map keys sorted by their encoded bytes. hxql canonicalises what it is given, so two equal documents have equal bytes.
* **JSON** in and out: `hxq_doc_put_json`, `hxq_doc_to_json`. A JSON number without fraction or exponent that fits int64 is an integer, otherwise a double. CBOR byte strings come out as base64url text *(default)*, so a JSON round trip of a document with bytes is lossy; documented.
* **Field paths**: `a.b.c`, array elements `a.items[2]`, quoted names for anything else (`"odd.name".x`).

### Queries

* A **filter tree** built in C (`hxq_q_cmp(q, "age", HXQ_GE, hxq_v_int(30))`, `hxq_q_and`, ...) or compiled from text: `age >= 30 and name = "Ann" order by age desc limit 10`. Operators: `= != < <= > >=`, `and or not`, parentheses, `exists(path)`, `path in [v, ...]`, and `?` parameters bound from C, so program values never need formatting or escaping. Then `order by path [asc|desc], ...`, `limit n`, `offset n`.
* **Semantics** *(default)*: a comparison is true only when the field exists and its value is of the same class as the operand: numbers (integers and floats compared by value), text (by code point), bytes, booleans, null. `a != v` is exactly `not (a = v)`, so it also matches documents without `a`. No implicit matching inside arrays: an array element is reached by index. `order by` sorts by class, then value, with missing fields first; ties keep id order.
* **Results** through a cursor: `hxq_query_open(docs, coll, q, &cur)`, `hxq_cursor_next(cur, &id, &idlen, &doc, &len)`. Writes are `HXQ_E_BUSY` while a cursor is open, as with iterators. `order by` without an index sorts in memory: all matches, or a bounded heap of `offset + limit` when a limit is given; `HXQ_E_NOMEM` if they do not fit.
* **Errors**: a new status `HXQ_E_SYNTAX` for a bad query, with the byte position and a short message from `hxq_query_error(q)`. Invalid CBOR or JSON is `HXQ_E_INVALID`.
* The grammar and the semantics get their own normative document, `docs/QUERY.md`.

### Secondary indexes

* `hxq_index_create(docs, coll, path)` declares an index (kept in the collection's metadata, so it is rebuilt on every open); `hxq_index_drop`. Indexes live in memory, in hxds' AVL tree (`hxds_tree`), ordered as `order by` orders: an entry is a short order-preserving prefix of the field's value plus the document's record offset, and ties on the prefix are settled by reading the document, as the key index reads keys. Memory per entry stays fixed whatever the values' size.
* The planner uses one index per query: for an `=`, range or `in` on an indexed path inside the top-level `and`s, or for `order by` on it; the rest of the filter is applied to what the index yields. Indexed and scanned results must be identical; the tests check exactly that.
* Compaction moves records, so `hxq_docs_compact` rebuilds the indexes after it.

### Milestones (each a separate commit)

12. CBOR and JSON: the subset's decoder and validator, the deterministic encoder (canonicalising input), field-path lookup, JSON to CBOR and back. Tests: RFC 8949 Appendix A vectors (accepted ones round-trip, rejected ones refused), canonical form, every truncation and bit flip of valid documents refused or decoded without overrun, random documents round-tripped, allocation failure at every step. Done, internal for now (`src/hxq_doc_internal.h`; the public API comes with milestone 13). One change to the plan: a JSON integer that fits uint64 (not only int64) stays an integer. Floats are printed in the fewest digits that read back exactly (exact digits from a small bignum, `strtod` as the judge, both neighbours tried at each length so exact ties come out shortest), and parsed with the locale's decimal point swapped in, since `<stdio.h>` stays out of the core. `make DOCS=0` builds and tests the KV store alone. Tests: `tests/cbor.c` (RFC 8949 Appendix A, canonical rules, limits, UTF-8, every cut and bit flip, 200000 random byte strings, 20000 random documents written two ways), `tests/json.c` (values, errors with positions, 300000 random doubles shortest and exact, round trips, the locale), allocation failure in both.
13. Documents and collections: `HXQ_ENABLE_DOCS`, the reserved keyspace (and the KV API refusing it), the docs handle, put/get/delete/insert, JSON put/get, collection list and drop, a scan cursor; FORMAT.md's document-key section. Tests: a random run against a model, reopen, crash simulation over document writes, nomem. Done. Changes to the plan: a collection is made by its first document without writing its metadata key (a put stays one write: a failure, or a crash, cannot leave an empty collection behind); `hxq_coll_create` writes the metadata key, and only such a collection stays when its last document goes. Documents must be maps. Results come back in blocks for `hxq_doc_free`. The handle's collection list (names, counts, next number ids) is always what a fresh open would build; the allocation sweep checks exactly that after every failure. Tests: `tests/docs.c` (the API, the rules, number ids across reopens, 3000-document drops, cursors and the busy rules, read-only, 4000 random operations against a model with reopens, 239 allocation points failed once and from there on) and 1500 power cuts over document writes in `tests/crash.c`.
14. Queries: the filter tree, its evaluation, cursors, `order by` / `limit` / `offset`, parameters. Tests: hand-written cases for every operator and class rule, properties over random documents and filters (`f and not f` is empty, `f or not f` is everything, `order by` output sorted and a permutation of the unordered output), nomem. Done (`src/hxq_query.c`). The builder is `hxq_query_new`, `hxq_q_cmp` / `hxq_q_in` / `hxq_q_exists` / `hxq_q_and` / `hxq_q_or` / `hxq_q_not` / `hxq_q_all` / `hxq_q_any` (nodes are int32 handles; a builder's failure is kept in the query and reported by `hxq_query_where` and `hxq_query_open`), `hxq_query_where`, `hxq_query_order`, `hxq_query_limit`, `hxq_query_offset`, `hxq_query_bind` (parameters numbered from 1), `hxq_query_open`; `hxq_doc_scan` is a query without a filter. Changes to the plan: NaN equals NaN and sorts above every other number (a total order for `order by`); arrays order element by element, maps entry by entry; `desc` reverses a key entirely, but ties still go by ascending id. An and / or node extends another of its kind instead of copying it, so a chain built one term at a time is flat and linear in memory; other nesting is limited to 64 levels (`HXQ_E_TOO_LARGE`). A query must be freed before its docs handle closes (`HXQ_E_BUSY`). A sorted query keeps each match's id and order fields, not the document, and reads the document again as it is returned. `HXQ_E_SYNTAX` and `hxq_query_error` come with the QL (milestone 15). Tests: `tests/query.c` (every operator and class, exact integer/float comparison at the edges of int64, uint64 and 2^53, text and bytes order, paths, parameters, the builder's errors, nesting limits, 40000-term chains, order / limit / offset, the busy rules, malformed documents, 1600 random filters and orders against a model written in the test, and 82 allocation points failed once and from there on).
15. The QL: lexer and parser to the filter tree, `HXQ_E_SYNTAX` with positions, `docs/QUERY.md`. Tests: every grammar rule, error positions, text and builder forms giving identical results, random byte strings parsed without a crash or a leak (ASan), nomem. Done (`src/hxq_ql.c`, `docs/QUERY.md`). `hxq_query_parse(docs, text, len, &q, &err_at, &err_msg)` makes a new query through the same builders. Changes to the plan: the error's offset and message come back from the parse itself (a failed parse makes no query) rather than from `hxq_query_error(q)`; `?` is one more than the highest parameter before it and `?N` names one; keywords match in any case and eleven are reserved at the start of a path (quote them); string and number literals are JSON's, read by the JSON reader; bytes are `h"00ff"`; `nan`, `inf`, `-inf` are values; clauses come in any order after the filter. Parameters are now kept by number only where used (a query with `?2147483647` allocated a table of 2^31 slots before). Tests: `tests/ql.c` (every rule and literal, precedence, keywords and blanks, nesting at its limits, 64 error cases with offset and message, 300000 random byte strings and token runs under ASan with a leak count, 48 allocation points failed once and from there on) and, in `tests/query.c`, each of the 1600 random queries written in the QL and checked to give the builder's results in the same order.
16. Secondary indexes: declare, persist, rebuild at open, the planner, `hxq_docs_compact`. Tests: random collections and queries with and without indexes give identical results, indexes after reopen and compaction, the crash simulator, nomem. Done (`src/hxq_dindex.c`, the planner in `src/hxq_query.c`). `hxq_index_create`, `hxq_index_drop`, `hxq_index_at`; declarations kept in the collection's metadata (`{"indexes": [paths]}`, FORMAT.md). Changes to the plan: hxds' `hxds_tree` did not fit at first (it had no seek to a lower bound and a fixed node pool), so an index was a chunked sorted array written here; hxds then gained lower/upper-bound seeks and `hxds_tree_grow` (hxds 4db4e7d), and indexes now use `hxds_tree` (AVL) over a pool that doubles as it fills. An entry is a 16-byte order-preserving key and the record offset, and ties on the key are settled by sorting each group of equal keys by the full order, outside the structure, so nothing that can fail runs inside a comparison. Indexes are built when a query first wants one (not at every open), and after compaction they are dropped and built again on next use instead of rebuilt by `hxq_docs_compact`. Every write makes room in each built index before the KV write, so the index update after it cannot fail. A query whose order is the index's path reads the index in order a group of equal keys at a time, so `order by x limit 10` reads about ten documents. A failed partial `hxq_coll_drop` drops the collection's built indexes; they are rebuilt when next needed. Tests: `tests/dindex.c` (the API, metadata bytes and reopen, bad metadata, which plan each kind of query gets, values whose keys collide still in order, 10000-document collections with deletes, rewrites and compaction, 1721 allocation points failed once and from there on); in `tests/query.c`, 1800 random queries with random writes, reopens and compactions, the indexed database giving the same results as the plain one and the model; and `tests/crash.c`'s 1500 document power cuts with an index whose order is checked after each recovery.

Phase 3 is complete.

## 10. Phase 4: transactions

Decided (2026-12-20): Phase 4 is **transactions**: several writes that take effect together or not at all, also across a crash. As in section 9, the choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### Shape

* **On the handle** *(default)*: `hxq_begin(db)`, then the ordinary `hxq_put` / `hxq_delete`, then `hxq_commit(db)` or `hxq_rollback(db)`. One transaction at a time; there is one writer, so there is nothing to isolate from, and reads (`hxq_get`, `hxq_exists`, iterators, `hxq_count`, stats) see the transaction's own writes.
* **Writes go to the log at once**, tagged with the transaction's id, and the index changes at once, as for any write. A list of what each write replaced (24 bytes a write) lets a rollback put the index back; the log is then cut back to where the transaction began. A rollback needs no memory (the index never shrinks, so every entry it restores has a slot), so it cannot fail for memory; an I/O error in it fails the handle.
* **Commit** appends one COMMIT record. Without `HXQ_OPEN_SYNC_WRITES` the transaction is durable at the next sync, as a single write is; with it, the commit appends a marker and syncs (the writes inside a transaction do not sync one by one). A commit whose record cannot be appended leaves the transaction open, to be committed again or rolled back.
* **No markers inside a transaction**: `hxq_sync`, `hxq_compact` and `hxq_compact_to` are `HXQ_E_BUSY` while one is open. A rollback truncates the log, and the bytes it cuts must never hold a synced marker, or a crash soon after could bring the marker back past unsynced data and make recovery call the database corrupt.
* `hxq_close` with a transaction open rolls it back. A failed write inside a transaction leaves the transaction open and as it was without that write.

### Format 3.0

* New databases are written as major 3. 1.x and 2.0 files are still read and written as they are; `hxq_begin` on one is `HXQ_E_FORMAT`, and a compaction upgrades it to 3.0. A 2.0 reader refuses a 3.0 file (it would apply uncommitted writes).
* PUT and DELETE records with transaction id 0 are single writes, as before. A nonzero id puts the record in that transaction. New op 4, COMMIT: key length 0, value length 8, the value is the offset of the transaction's first record, the transaction id is its id (nonzero). 28 bytes.
* A transaction's records are consecutive: from its first record to its COMMIT there is nothing but its own PUTs and DELETEs. A writer gives each transaction a larger id than the last.
* **Recovery**: a reader that meets a record with a nonzero id reads on to the COMMIT and applies the transaction only then. A transaction without its COMMIT (the log ends, or is damaged, or holds anything else first) is damage at the transaction's first record: Phase 2's rule decides, from there: no marker after it means unsynced, and it is dropped. Since a writer never puts a marker inside a transaction, a crash in the middle of one, or before its commit was synced, drops all of it.
* Compaction writes every live record with transaction id 0 (and a new CRC): the copy has only committed data.

### Documents

The documents layer keeps state beside the log (collections, ids, secondary indexes), which a KV rollback would leave stale, so in milestone 17 a transaction and a docs handle exclude each other (`HXQ_E_BUSY`). Milestone 18 brings transactions to documents: `hxq_docs_begin` copies the collections (names, counts, next ids, index declarations; not the built indexes), and `hxq_docs_rollback` rolls the store back and puts the copy in place. Built indexes of the collections the transaction did not write to are moved over; the others are built again when next wanted. So a rollback needs no memory, and a whole `hxq_coll_drop` in a transaction is atomic.

### Milestones (each a separate commit)

17. KV transactions: format 3.0 (txn ids, COMMIT), `hxq_begin` / `hxq_commit` / `hxq_rollback`, recovery of unfinished transactions, compaction to txn id 0, FORMAT.md 3.0. Tests: random runs of writes, commits and rollbacks against a model (after a rollback the store, its stats and its log size are exactly as before), the status rules, failures injected at every write, commit and rollback, the format's golden bytes and the reader's checks, power cuts in the middle of transactions (each one all or nothing), nomem. Done. `hxq_begin`, `hxq_commit`, `hxq_rollback` in `include/hxql.h`; `hxq__index_get` gives a lookup the value length too, for the undo entry. The scan reads a transaction twice (checked to its COMMIT, then applied), and a too-large record inside one is still `HXQ_E_TOO_LARGE`. A compaction reads a transaction's record once more, for its CRC with id 0. Tests: `tests/txn.c` (commit and the records it writes, rollback back to the same stats and log size, the status rules, older formats, a failed handle, `HXQ_OPEN_SYNC_WRITES`, a second transaction cut at every byte, damage in and around transactions, hand-built logs breaking each rule, compaction, storage failures at every append, read and truncate of a transaction ending in a commit or a rollback, allocation failures, 30000 random steps against a model with reopens and compactions); `tests/format.c` (the 3.0 header, a transaction's record and COMMIT as golden bytes, the COMMIT's checks); `tests/nomem.c`'s script commits and rolls back a transaction; `tests/crash.c`'s 3000 power cuts now include transactions, committed, rolled back and open at the crash. `include/hxq_storage.h` now says what the code already relied on: a failed append adds nothing.
18. Documents in transactions: `hxq_docs_begin` / `hxq_docs_commit` / `hxq_docs_rollback` *(default)*, with the layer's state (collections, next ids, secondary indexes) put back by a rollback. Tests: random document writes in transactions, queries after rollbacks equal to those before, with and without indexes, the crash simulator over document transactions, nomem. Done. A docs transaction is a store transaction the layer begins (`hxq__begin_raw`) and alone ends: `hxq_commit` / `hxq_rollback` are `HXQ_E_BUSY` for it, and `hxq_begin` stays `HXQ_E_BUSY` while a docs handle is attached, so with documents every transaction goes through the layer (plain `hxq_put` / `hxq_delete` inside it are part of it). `hxq_docs_begin` is also `HXQ_E_BUSY` with a cursor open or a second docs handle attached (which a rollback would leave stale). Each collection notes whether the open transaction wrote to it, to know which built indexes stay valid. Tests: `tests/doctxn.c` (commit and reopen, a rollback back to the same collections, counts, number ids, index declarations, queries and log size, which built indexes survive (moved only onto the same declaration), the status rules, a collection drop all or nothing and cut at every byte, 20000 random steps on a database with an index and one without against a model, 165 allocation points failed once and from there on, ending in a commit or a rollback); `tests/crash.c`'s 1500 document power cuts now include transactions, committed, rolled back (checked in memory too) and open at the crash.

Phase 4 is complete.

## 11. Phase 5: concurrent readers

Decided (2026-12-20): Phase 5 lets **readers run while a writer writes**, on the same file, in other processes or in the same one. As before, the choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### Shape

* **Shared readers** *(default)*: a new open flag, `HXQ_OPEN_SHARED`, implies `HXQ_OPEN_READONLY`. A shared reader sees the database as of the writer's last sync marker, and catches up with `hxq_refresh(db)`. It never blocks the writer, and the writer never blocks it. A plain read-only open is unchanged: it still excludes a writer, and still reads valid records past the last marker.
* **Why the last marker is safe to read up to**: no writer ever cuts the log back below its last valid marker. A rollback cuts back only a transaction, and a transaction holds no marker. A failed write's undo and recovery's truncation both start past the last marker. Compaction writes a new file and renames it over the old one. So everything up to a marker stays put while the writer goes on, and a marker only ever follows whole transactions. A shared reader therefore sees only synced (or syncing) single writes and whole committed transactions. It never sees part of a transaction, or a write that a rollback will take back.
* **Threads**: handles share nothing (no globals), so a writer handle and shared reader handles in one process can each be used from their own thread. One handle is still one thread at a time. This is documented, and a test runs it under ThreadSanitizer (POSIX).
* **Formats**: a shared open of a 1.x file, which has no markers, is `HXQ_E_FORMAT`. 2.0 and 3.0 files work.

### Refresh

* `hxq_refresh(db)` on a shared handle: check the records after the reader's end up to the furthest valid marker, then apply them. A record that cannot be read whole past that marker is the writer still appending, not damage. Damage before a marker is `HXQ_E_CORRUPT`, as at open.
* **All or nothing**: room in the index is reserved for every PUT in the span before anything is applied, so `HXQ_E_NOMEM` leaves the reader where it was. An I/O error fails the handle. `HXQ_E_BUSY` while an iterator is open on the reader (its index must hold still). `HXQ_E_INVALID` on a handle that is not shared.
* **Compaction**: the writer's compaction renames a new file over the old one. The reader's open file stays the old file, intact and frozen, so the reader keeps reading the database as it was. A refresh that finds the path now names another file *(default)* opens the new one, scans it into a new index, and swaps both in, as compaction itself does: on any failure the reader keeps the old file. Custom storages have no path: their refresh only reads what was appended.
* **Windows**: renaming over a file that a reader has open needs every handle to allow deleting. The adapter already opens with `FILE_SHARE_DELETE`; whether the rename succeeds is to be checked under wine. If Windows refuses, the writer's compaction returns `HXQ_E_BUSY` while shared readers have the file *(default)*.

### Locks

* A writer takes the exclusive lock as now, and a plain read-only open takes the shared lock, so they still exclude each other.
* A shared reader takes no lock: nothing it does needs excluding. A writer that opens after a crash truncates only past the last marker and deletes only a leftover `<path>.compact`, so a shared reader is never hurt by it.

### Documents

* A docs handle on a shared database is read-only: every write is `HXQ_E_READONLY`, and transactions too. Queries work as on any handle.
* `hxq_docs_refresh(docs)` refreshes the database, then *(default)* rebuilds the layer's state (collections, counts, ids, index declarations) by the open's scan into a new table, swapped in on success. Built indexes are built again when next wanted. This costs time in proportion to the documents; keeping indexes up to date record by record is left for later. If the KV refresh succeeds and the docs rebuild runs out of memory, the docs handle is marked stale, and every later docs call tries the rebuild again first (`HXQ_E_NOMEM` until it fits). A query never sees collections that disagree with the store.

### Milestones (each a separate commit)

19. Shared readers on the key-value store: `HXQ_OPEN_SHARED`, reading up to the last marker, `hxq_refresh` (all or nothing), the lock rules, compaction seen by a refresh. Tests:
    * a writer and shared readers as separate handles in one process, and across `fork`;
    * random runs where, after every refresh, a reader equals the writer's state at its last sync (the model keeps the state at each sync), with transactions committed, rolled back and left open;
    * a custom storage that shows a reader half of an append;
    * compaction under open readers, including Windows under wine;
    * a writer that crashes while readers are open (the crash simulator);
    * allocation failure in a refresh (nomem);
    * a writer thread and reader threads under ThreadSanitizer (POSIX).

    Done. `HXQ_OPEN_SHARED` (it implies `HXQ_OPEN_READONLY`; with `HXQ_OPEN_CREATE` or `HXQ_OPEN_RAM` it is `HXQ_E_INVALID`) and `hxq_refresh` in `include/hxql.h`. Changes and findings:
    * The last marker is found by searching back from the end in 4 KiB pieces that overlap by a marker's size less one.
    * A writer may cut its unsynced tail back (a rollback) while a reader reads it, so a read that fails during that search is tried again with the storage's new size, up to 8 times.
    * A refresh checks the new records first, counting the puts, reserves that many index slots, then applies them. A read error in the apply step fails the handle.
    * The file adapter asks the OS for a read-only file's size again at each `size()` call.
    * A compaction seen by a refresh: the file now at the path is opened as a second shared handle, whose storage and index are swapped in.
    * Windows (wine) refuses to rename over a file another handle has open, so a writer's compaction is `HXQ_E_BUSY` while shared readers have the file, as planned for that case.
    * Found and fixed a bug from milestone 17: a read error at a transaction's first record or at its COMMIT was taken for damage, so a writable open could cut committed transactions off as an unsynced tail. Read errors now pass through.

    Tests: `tests/shared.c` covers:
    * handles in one process on a file;
    * a log opened, and refreshed as it grows, at every cut;
    * a last marker across a read piece;
    * a tail that shrinks while read;
    * damage before a marker;
    * read failures in a refresh;
    * compaction under readers (Windows: `HXQ_E_BUSY`);
    * allocation failures in a refresh, plain and after a compaction;
    * a writer in a forked process.

    Elsewhere:
    * `tests/threads.c`, run by `make test-tsan`: three reader threads and a writer thread.
    * `tests/txn.c`: read errors at every read of a writable open never cut anything.
    * `tests/nomem.c`'s file script has a shared reader.
    * `tests/crash.c`: a shared reader follows each trial (11729 checks), and one opens each crashed image before any writer recovers it.
20. Documents for shared readers: read-only docs handles on shared databases, `hxq_docs_refresh`, the stale state after a failed rebuild. Tests:
    * queries on a reader equal the same queries on the writer at its last sync, with and without indexes, through document writes, transactions, index declarations, collection drops and compaction;
    * allocation failure at every step of a refresh.

    Done. `hxq_docs_refresh` in `include/hxq_doc.h`. Changes and findings:
    * The store's refresh reports whether it moved on (`hxq__refresh_raw`), and the collection table is learned again only then, or when the handle is stale.
    * A new table is scanned beside the old one, which is freed when it is done. On failure the old one stays, marked stale, with its built indexes dropped. Every docs call that looks at collections (reads, queries, `hxq_coll_at`, writes, `hxq_docs_begin`) learns them again first, and returns its failure.
    * `hxq_docs_refresh` is `HXQ_E_BUSY` with a cursor open, or with a second docs handle attached, which would be left behind.
    * Writes on a shared docs handle were already `HXQ_E_READONLY` through the store.

    Tests: `tests/docshared.c` covers:
    * a reader beside a writer on a file: syncs, unsynced writes, a rolled back and a committed transaction that drops and makes collections and declares an index;
    * the status rules, including a cursor on an index, which holds no store iterator;
    * six random runs of 1500 steps checking 1653 refreshes: document writes, number ids, index declarations and drops, collection drops, transactions and 63 compactions. After every refresh, the reader's collections, index declarations and the results of three queries are the writer's at its last sync;
    * every allocation of a refresh failed once and from there on, plain and after a compaction: 76 runs leave the handle stale, and every later call then tries again.

Not in this phase: refreshing on its own (a reader decides when), snapshots inside a writer handle, readers on another machine.

Phase 5 is complete.

## 12. Phase 6: fast open

Decided (2026-12-20): Phase 6 makes opening **cost what was written since the last checkpoint**, not the whole log. Today an open, a shared reader's open, and a reader that follows a compaction all read every record to rebuild the key index, and a docs open or docs refresh reads every key to learn the collections. As before, the choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### Checkpoints

* A **checkpoint** is a new record, op 5: the key index as it stands at that point of the log, one entry per live key. Each entry is the key's 64-bit hash (FNV-1a 64, which FORMAT.md then names), its record's offset, the key length and the value length: 22 bytes a key. The record also holds the live-bytes total, the largest transaction id so far, and its own offset (as a marker does). The record's CRC covers all of it.
* **Where**: only outside a transaction, and always followed at once by a sync marker and a sync. So a checkpoint is only ever trusted once it is synced, and no writer cuts it back.
* **Finding it**: the sync marker grows by 8 bytes, to the offset of the newest checkpoint before it (0: none). An open already finds the last marker by searching back from the end (as shared readers do), and goes straight to the checkpoint. This changes the marker, so it is **format 4.0**. 1.x to 3.0 files are read and written as they are, and a compaction upgrades them.
* **When** *(default)*: at an `hxq_sync` or `hxq_close`, if the log has grown since the last checkpoint by at least `checkpoint_bytes` (a new option; 0 means 8 MiB) and by twice the last checkpoint's size. So checkpoints cost at most about a third of what is written. `hxq_checkpoint(db)` writes one now. A compaction ends its new log with one. A checkpoint that would pass the 1 GiB value cap (about 48 million keys) is not written, and opens scan as now.
* **Open**: find the last marker. Load its checkpoint's entries into the index: keys are not read, except to tell apart two keys with the same hash and length, as the index always does. Then scan from the checkpoint to the end, with Phase 2's recovery rules for what comes after. Records before the checkpoint are not CRC-checked at open, but every read still checks its record, and so does a compaction. A new open flag, `HXQ_OPEN_CHECK_ALL`, scans and checks everything as now. Shared readers open the same way, and so does a refresh that follows a compaction.
* **Damage**: a checkpoint is followed by a synced marker, so a checkpoint whose CRC fails is damage to synced data: `HXQ_E_CORRUPT`, as damage before a marker is now.

### Documents

* A docs handle attached to the writer adds the documents layer's collection table (names, counts, next ids, index declarations) to each checkpoint, as a section the store carries without reading it *(default)*.
* `hxq_docs_open` starts from that section and applies only the document keys written after the checkpoint. To count right, it needs to know whether each such key was there before. The store's open scan notes that for every record after the checkpoint (a bit a record), and the layer reads those bits.
* **Incremental refresh**: `hxq_docs_refresh` gets the same notes from the store's refresh, plus each replaced record's offset. With them it keeps the collections and the built secondary indexes up to date record by record, reading the replaced document to remove its index entries. If that fails for memory, it falls back to milestone 20's rebuild and stale state.

### Milestones (each a separate commit)

21. Checkpoints of the key index: format 4.0 (the checkpoint record, the longer marker), `hxq_checkpoint`, the `checkpoint_bytes` option, checkpoints at syncs and at the end of compactions, opening from the last checkpoint (writers, readers, a reader following a compaction), `HXQ_OPEN_CHECK_ALL`, FORMAT.md 4.0. Tests:
    * on random logs with checkpoints, an open gives exactly what a full scan gives (index entries, stats, iteration order), and reads only the checkpoint and what follows it (a storage that counts the bytes read);
    * the format's golden bytes and the reader's checks;
    * damage in a checkpoint;
    * the crash simulator with checkpoints at random syncs;
    * shared readers opening from a checkpoint;
    * nomem.

    Done. `hxq_checkpoint`, `HXQ_OPEN_CHECK_ALL`, the `checkpoint_bytes` option (`HXQ_CHECKPOINT_NEVER`) and the stats field `checkpoint_at`, in `include/hxql.h`. Changes and findings:
    * A checkpoint also holds the live-bytes total, which a load checks against its entries.
    * It is written in two passes over the index, the CRC first and then the bytes, so it needs no memory of its own.
    * Loading one reserves room for all its entries at once. Keys are read back only to tell apart entries with the same hash and length.
    * A due checkpoint that cannot be appended leaves nothing, and the sync goes on with a plain marker.
    * A full check (`HXQ_OPEN_CHECK_ALL`) reads a checkpoint as a record: its CRC and own offset, not its entries.

    Tests: `tests/ckpt.c` covers:
    * the record's bytes, as written by the store;
    * twelve random logs (719 reopens, 218 compactions), each opened from its checkpoint, with a full check, and as a shared reader, all the same;
    * an open of a 1.16 MB log reading 94 KB (its checkpoint was 88 KB);
    * when checkpoints come, and the status rules;
    * damage in and before a checkpoint, a checkpoint whose CRC holds but whose content lies (four ways), a marker naming an impossible offset;
    * failures at every append of a checkpoint, and a due one that fails;
    * shared readers from checkpoints, and allocation failures at an open from one.

    Elsewhere:
    * `tests/format.c` has 4.0's golden bytes.
    * `tests/crash.c`'s power cuts write about 1900 checkpoints, a third of them at a checkpoint at every sync. Damage at or after the newest checkpoint is refused at a plain open; damage anywhere, with a full check.
    * `tests/nomem.c`'s script writes a checkpoint and reopens from one.
22. Documents from checkpoints: the documents section, docs open from it, the per-record notes, incremental `hxq_docs_refresh` with the rebuild as fallback. Tests:
    * docs opens and refreshes give exactly what milestone 20's full rebuild gives (collections, counts, ids, declarations, query results with and without built indexes), through random writes, transactions, drops and compactions;
    * the fallback after an allocation failure;
    * the crash simulator's document trials;
    * nomem.

    Done. Changes and findings:
    * **The section** is a CBOR array of `[name, count, next id, has metadata, [index paths]]` (FORMAT.md). It is written only while exactly one docs handle is attached to the writer. A section that cannot be built fails an explicit checkpoint or a compaction with `HXQ_E_NOMEM`; a checkpoint that comes due at a sync is then written plainly.
    * **The store's notes** are, for each record with a key starting `00`, where it is and where the key's record was before it. They are kept from an open that loaded a checkpoint until the first docs open takes them. Any write of such a key, a compaction, or a refresh without notes makes them untrue, and drops them.
    * **A refresh** counts the notes it will need while checking and reserves room for them, as for the index, so applying cannot fail for them. If the notes cannot be followed (memory), the layer falls back to milestone 20's rebuild.
    * **Number ids** from a checkpoint never go back: a docs open keeps the section's next id. Reading every key still gives one past the largest present (FORMAT.md says "never less").
    * **Index upkeep**: `hxq__docs_ix_move` keeps built indexes up to date from a record's old and new offsets.

    Tests: `tests/docckpt.c` covers:
    * eight random runs, 108 docs opens, 103 of them from a checkpoint's collections, each equal to a full read (with number ids at least as high);
    * a section only from one docs handle;
    * number ids that never go back;
    * a plain refresh before a docs open;
    * six random runs of a shared reader: 2311 refreshes equal to the writer at its last sync and to a reader learning everything, many of those that moved it on keeping their built indexes (none would without the notes);
    * allocation failures in a refresh (with the fallback) and in a docs open from a checkpoint.

    Elsewhere: `tests/crash.c`'s document trials write checkpoints, and 1124 of the docs opens after a crash start from one's collections.

Not in this phase: a checkpoint of the secondary indexes themselves (they are still built when first wanted), and checkpoints split over several records.

Phase 6 is complete.

## 13. Phase 7: flash storage

Decided (2026-12-20): Phase 7 is a **storage adapter for raw flash**, which the plan has named since section 1. As before, the choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### The medium

* **NOR-style flash** *(default)*: erase works on whole blocks and sets every bit to 1. A program writes any range of bytes and can only turn bits from 1 to 0. A byte is programmed once between erases. Reads are anywhere, at any time. The caller describes it with `hxq_flash`: `read`, `program`, `erase` (one block), the block size and count, and a context. This fits SPI NOR and many MCU flashes.
* **Not in this phase**: flash whose program unit is larger than a byte and can be written only once (NAND pages, or MCU flash with ECC words). A partial unit at a sync could not be finished later, so the log would need padding the format does not have.
* **What a power cut does**: a program cut short leaves its bytes anywhere between their old and new values. An erase cut short leaves its block in any state. hxql's crash model (section 8) already allows that of anything not yet synced, and the adapter must keep it true of the blocks it manages.

### The adapter (milestone 23)

* `hxq_storage_flash(&flash, alloc, &st)` mounts the flash and gives an `hxq_storage`. The log is a sequence of **logical blocks**, each held in one physical erase block. A physical block in use starts with a small header (magic, logical block number, a sequence number, a CRC), then data.
* **Mount**: read every block's header. For each logical number take the highest sequence, and keep logical block `L + 1` only if its sequence is above `L`'s. The size is the last block's data up to its last byte that is not `FF`. That is exact for synced data: hxql's last synced bytes are a marker, whose last byte is never `FF`, or a 4.0 header, whose CRC's last byte is `24`. An unsynced tail that ends in `FF` bytes loses them, which recovery allows.
* **Appends** program bytes in place. A new block is taken when one fills: its header is programmed first, then data. **Sync** has nothing to flush, since programs are synchronous.
* **Truncate** (hxql cuts back only what was never synced): if everything past the cut in that block is still erased, and no block follows, only the size moves. Otherwise the block's part before the cut is copied to a fresh block, its data first and its header (with a new, higher sequence) last. So a power cut before the header leaves the old mapping, whose tail recovery cuts again. The higher sequence also drops every later logical block. A cut on a block boundary takes an empty block with a new sequence.
* **Wear**: free blocks are taken round robin from the last one taken. Blocks that are no longer mapped are erased just before reuse, not when they stop being used. So erases spread over the whole region.

### Two banks and compaction (milestone 24)

* hxql compacts into a fresh storage (`hxq_compact_to`), so the flash is split into **two banks**, and a compaction writes the other one. `hxq_storage_flash_other(&st, &dst)` erases the other bank and gives it as a storage.
* **Which bank is current**: each bank's first block header holds a generation. It also holds a **commit word**, left erased until the bank's first sync and then programmed. For a compaction, that sync is the one at its very end. A mount takes the committed bank with the higher generation. A bank whose commit word is not erased counts as committed even if the program was cut short: by then its data was synced. A crash before the commit leaves the old bank current, and the half-written one is erased when next used. After a successful compaction hxql closes the old bank's storage, and its blocks wait, below the new generation, to be erased by the next compaction.
* **Wear**: banks alternate, so each compaction rewrites the other half.

### Milestones (each a separate commit)

23. The flash adapter, one bank: `hxq_flash`, `hxq_storage_flash`, block headers and sequences, mount, appends, truncation by block copy, round robin allocation and erase on reuse. Also a simulated NOR flash for the tests: programs that can only clear bits, erases to `FF`, power cuts in the middle of a program or an erase (bytes left between old and new), erase counts. Tests:
    * the storage conformance tests (`tests/storage.c`) on flash;
    * the key-value, transaction and checkpoint scripts on flash;
    * the crash simulator on flash, with cuts at any program or erase;
    * wear: after a long run, erase counts within a small factor of each other;
    * nomem.

    Done. `hxq_flash` in `include/hxq_storage.h`, `hxq_storage_flash` in `include/hxql.h`, `src/hxq_storage_flash.c`, and the block layout in FORMAT.md. Changes and findings:
    * A program that fails leaves the adapter "dirty": the next append first cuts back to the size, which copies the block, so nothing is programmed over bytes that are not erased.
    * When the flash is full an append fails (`HXQ_E_IO`).
    * A block not known to be erased is read whole before use, and erased only if it is not, which saves erases.

    Tests: `tests/flash.c` covers:
    * the arguments;
    * twenty random runs of appends, cut-backs and reads against a model of the bytes, with 2421 remounts;
    * a full flash;
    * a program or erase failing at each operation in turn;
    * allocation failures at mount;
    * hxql on flash (20000 steps with transactions, checkpoints and reopens);
    * 675 power cuts, one at each program and erase of four scripts, each recovering a prefix that ends outside a transaction and is at least the last sync;
    * wear under 400 rolled back transactions: every block erased 67 or 68 times;
    * wear over 300 remounts (27 or 28 times), since round robin carries on from the last block in use;
    * no erase at all while filling a flash as shipped;
    * a header that looks right but whose CRC fails.

    The simulated flash (`tests/flash_sim.h`) counted no program over a byte that was not erased. `tests/storage.c` runs its conformance tests on flash too, and `tests/nomem.c` runs its script on flash (63 allocation points).
24. Two banks and compaction: the generation and commit word, `hxq_storage_flash_other`, compaction into the other bank, mount choosing the bank. Tests:
    * compaction cut at every program and erase (the old bank, or the new one whole, never a mix);
    * the documents layer on flash;
    * wear over many compactions.

    Done. `hxq_storage_flash_other` in `include/hxql.h`, and `hxq_docs_compact_to` in `include/hxq_doc.h`, since `hxq_docs_compact` handles only files and RAM. Changes and findings:
    * The header is version 2: the generation is at offset 12, inside the CRC, and the commit word at 28, outside it.
    * A flash needs at least 6 blocks, two banks of 3.
    * A new bank's generation is one more than the highest seen in either bank, not just the current one. A compaction that was cut short and then tried again must not share a generation with the leftovers of the first try.
    * A new bank starts taking blocks at a point spread by its generation. Starting at its first block wore the same blocks out at every compaction while the rest went unused (0 to 75 erases over 150 compactions, before).
    * The milestone-23 layout (version 1, unreleased) reads as free blocks.

    Tests in `tests/flash.c`:
    * a compaction into the other bank and back, across remounts;
    * the other bank's arguments and allocation failures;
    * a power cut at each of the 213 operations of a first compaction and the 248 of a second (whose erase meets an older generation). Every mount gave the old bank or the new one, whole and with the same keys, and a compaction after it worked;
    * wear over 150 compactions: every block erased 42 to 53 times;
    * documents on flash, compacted with `hxq_docs_compact_to` and reopened from the new bank's checkpoint.
    * a cut-back inside block 0 of a committed bank (its copy carries the commit word, even once the old copy is reused);
    * blocks reused in the second bank;
    * a committed leftover of an older generation in the current bank, which is ignored.

    Mutation checks: 13 planted bugs; the tests catch 10. The other 3 are safeguards the full erase before a compaction makes unreachable: the generation filter at mount (its test plants a leftover by hand), and a new bank's generation going above every leftover.

Phase 7 is complete.

## 14. Phase 8: a command-line tool

Decided (2026-12-21): Phase 8 is **`hxql`, a command-line tool** for looking into and working on databases. It is built only on the public API, so it is also an example of using it. As before, the choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### Shape

* **Where**: `tools/hxql.c`, built by `make tool` into `build/hxql`. It is not part of the library. A program may use stdio and `main`, which the library's rules keep out of the library (AGENTS.md says so).
* **Testable** *(default)*: all of it is one function, `hxql_main(argc, argv, out, err)`, which writes to the streams it is given and returns the exit status. `main` only calls it. A test suite (`tests/tool.c`) calls it in-process on temporary files, under wine too, with no child processes.
* **Usage**: `hxql [options] <database> <command> [arguments]`.
  * Options: `--readonly`, `--shared` (beside a running writer, `HXQ_OPEN_SHARED`), and `--flash BLOCK` (milestone 26).
  * Exit status: 0 for success; 1 for an hxql error, printed with `hxq_status_str` and what it was doing; 2 for a usage error.
* **Keys and values on the command line** *(default)*: as given, or `x:` and hex digits for any bytes.
* **Output**: keys and values printed as text, with `\xHH` for any byte that is not printable ASCII, or `\\` for a backslash. Dumps are JSON lines (below).

### Commands

* `info`: the format, keys, log and live bytes, the newest checkpoint, the bytes recovery dropped, and (milestone 26) the collections with their counts and indexes.
* `check`: opens with `HXQ_OPEN_CHECK_ALL` read-only, so every record's CRC and lengths are read; then reads every live value back through iteration. With documents, it also reads every document and every collection's indexes, building each and checking it against a scan. It reports the first fault, with exit status 1.
* `get KEY`, `put KEY VALUE`, `delete KEY`, `keys [PREFIX]`.
* `dump`: every key and value as JSON lines, `{"k": ..., "v": ...}`. Text that is valid UTF-8 goes as a JSON string; any other bytes go under `"k64"` / `"v64"` in base64. Keys starting `00` (documents) are left out: they go through `export`.
* `load`: reads such lines from standard input and writes them in one transaction, so all of them or none.
* `compact`, `checkpoint`, `sync`.
* `backup FILE`: a compaction into a new file (`hxq_compact_to` with a file storage). It is an exact copy of the live database, documents and checkpoint included. The compaction writes only the new file and then switches the handle to it, which the tool closes; the source file is never written. Like any compaction it needs the writer's lock, so it cannot run beside a writer *(default)*.

### Documents and flash images (milestone 26)

* `collections`; `find COLL [QUERY]`, a QL query whose documents print as JSON lines with their ids; `doc-get COLL ID`, `doc-put COLL ID JSON` and `doc-delete COLL ID` (ids as text, `x:`hex, or `#N` for number ids); `doc-insert COLL JSON`; `index-create COLL PATH` and `index-drop COLL PATH`.
* `export COLL` and `import COLL`: JSON lines of `{"id": ..., "doc": {...}}`, with import in one transaction.
* `--flash BLOCK`: the database argument is a raw flash image, a file whose size is a multiple of BLOCK, read and written as an `hxq_flash` over it. `info` then also names the current bank and its generation. Compacting a flash image writes the other bank. This is for inspecting a dump read out of a device.

### Milestones (each a separate commit)

25. The tool, keys and values: `hxql_main`, the options, `info`, `check`, `get`, `put`, `delete`, `keys`, `dump`, `load`, `compact`, `checkpoint`, `sync`, `backup`, and the encodings. Tests (`tests/tool.c`):
    * each command's output and exit status;
    * `dump` then `load` into a new database gives the same keys and values, binary ones included;
    * `check` finds damage placed by hand;
    * usage errors;
    * `--shared` beside an open writer;
    * a `load` that fails half-way leaves nothing.

    Done. `tools/hxql.c`, `tools/hxql_tool.h`, and `make tool`. Changes and findings:
    * `hxql_main` also takes the input stream (for `load`).
    * Keys and dumps leave out keys starting `00`. A put of one is refused by the store (`invalid argument`).
    * `check` iterates every key, documents' included. Iteration already checks every PUT record, live or not; `HXQ_OPEN_CHECK_ALL` adds the deletes, markers and checkpoints.
    * `dump` checks UTF-8 strictly (no surrogates, overlong forms, or code points past U+10FFFF), so its JSON strings are always valid.
    * The Windows test build compiles the tool into its suite too (`WIN_EXTRA_tool`).

    Tests: `tests/tool.c` (11) covers:
    * usage errors;
    * put, get, delete, keys, info, checkpoint, sync, compact and read-only;
    * dump then load of 300 random keys and values (quotes, backslashes, controls, every UTF-8 length, bytes that are not UTF-8), equal through the API;
    * JSON forms that load reads (any field order, whitespace, escapes, surrogate pairs, CRLF);
    * twelve bad lines, each failing a load and leaving nothing;
    * almost-UTF-8 going as base64;
    * documents left out of keys and dump;
    * `check` finding damage in a value and in a delete record, both before a checkpoint;
    * `--shared` beside a writer;
    * a backup that leaves the source's bytes untouched.

    Mutation checks: all 12 planted bugs caught, 3 of them after tests added for them.
26. Documents and flash images: the document commands, `export` and `import`, `--flash`. Tests:
    * export then import gives the same documents;
    * `find` with queries matches the API;
    * `check` on documents and indexes;
    * a flash image written by the simulated flash, then read and compacted through the tool.

    Done. Changes and findings:
    * **A new public function**, `hxq_storage_flash_bank`, says which bank a flash storage is on and its generation. The tool keeps a copy of the storage it gave `hxq_open` and asks it, so `info` does not read headers itself.
    * **Ids in JSON lines**: an 8-byte id below 2^53 (a number id, as `hxq_doc_insert` makes) is a JSON number. Any other id is text, or `"id64"` in base64. A text id never looks like a number, since it would start with byte 00, so every id goes out and comes back as the same bytes.
    * **`import`**: a line without an id is inserted under the next number id. The collection is made even when the input is empty, inside the transaction, so a failed import leaves no collection either.
    * **`check` on documents**:
      * every collection's documents are read through a scan and counted against the collection's count;
      * each index is checked with two runs of the same order: `order by P`, which the index serves (QUERY.md, rule 2), and `order by [0], P`, which no index can serve, since `[0]` is never in a document (a document is a map), so the second run is a scan, sorted;
      * the two must give the same ids, in the same order, as many as the count;
      * the documents line is printed only for a database that has collections.
    * **Document handles**: the tool attaches one for `info`, `compact`, `checkpoint` and `backup` as well as the document commands. So compactions go through `hxq_docs_compact` / `hxq_docs_compact_to`, and checkpoints carry the collections.
    * **`--flash BLOCK`**:
      * the image is read and written with stdio, and a program only clears bits, as on NOR;
      * `compact` uses `hxq_storage_flash_other`;
      * an image whose size is not a whole number of blocks is refused, and so is `--shared` with `--flash`;
      * the image is not created: an erased one (all `FF`) is an empty database.
    * **JSON's limits**: export cannot keep byte strings (they come out as base64url text) or NaN and infinities (null). The README says so.

    Tests:
    * `tests/tool.c` (now 20; one POSIX-only):
      * flash images: written on the simulated flash, read, written and compacted through the tool, then mounted again with keys, documents and the new bank; images that are not images;
      * an erased image, then twelve compactions back and forth;
      * a read-only image file under `--readonly`;
      * every document command, with its errors and how ids print;
      * export then import of 300 random documents under every kind of id, equal byte for byte, with number ids going on from the same place;
      * the JSON forms import reads, and 19 bad lines, each leaving nothing behind;
      * `find` against the API on eight queries, with an index;
      * `check` finding a document whose CRC is right but whose CBOR is not in the subset.
    * `tests/flash.c`: banks and generations through compactions, and the argument checks.
    * `tests/nomem.c`: the new call in its flash script.

    Mutation checks: 22 of 25 planted bugs caught, 3 of them after tests were added. The three that survive cannot be caught while the library is right:
    * a program that overwrites instead of clearing bits (the library never programs a byte that is not erased);
    * the index comparison;
    * the document count comparison.


## 15. Phase 9: ordered keys

Decided (2026-12-21): Phase 9 is **ordered keys**: iteration over a range of keys, or the keys with a prefix, in key order, forwards or backwards. Today the key index is a hash and iteration walks the log in no order. As before, the choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### What it is

* **No format change.** The order lives in memory, beside the hash index, like the documents' secondary indexes. Format 4.0 stays as it is, and so do the crash tests' promises.
* **The order** is bytewise: `memcmp` over the shorter length, then the shorter key first. There is no custom comparator *(default)*: callers who want numbers in order write them big-endian, as `hxq_doc_id` does.
* **Built when first wanted** *(default)*: the first range or prefix iterator builds the ordered index from the hash index, and every write keeps it up to date from then until the handle closes. The open flag `HXQ_OPEN_ORDERED` builds it at open instead, so the cost comes at a known time. Plain `hxq_iter_open` is unchanged and never builds it.

### The ordered index

* **A node per key** *(default)*: the key's first 16 bytes, its length and its record's offset, in an `hxds_tree` (an AVL tree in a pool that doubles, as the documents' indexes do). That is about 40 to 80 bytes a key, whatever the keys' lengths. A key held whole would cost its length again.
* **Comparing**:
  * two keys are compared by their first 16 bytes and their lengths;
  * only when both are longer than 16 bytes and those bytes are equal are the rest read from storage;
  * a key being written, sought or removed is in memory, so a tie costs at most one read.
* **When a read fails** inside the tree (`HXQ_E_IO`, `HXQ_E_CORRUPT`), the ordered index is dropped: it is derived state. The next call that wants it builds it again, and meets the error there. A write that has already reached the log is not failed by the ordered index.
* **Memory**: a write that would add a node takes room in the pool first: `HXQ_E_NOMEM` before anything is written, so a failed allocation leaves everything as it was (AGENTS.md). A delete returns its node to the pool's free list. So a rollback, which puts deleted keys back, finds their nodes and needs no memory, as it must not.
* **Keeping it right**:
  * a put adds or moves a node; a delete removes one;
  * a rollback undoes in reverse, as the hash index does;
  * a refresh on a shared reader follows each record it applies;
  * a compaction, or a refresh that follows one, moves every offset: the ordered index is dropped and built again when next wanted *(default)*, or at once with `HXQ_OPEN_ORDERED`.
* **Stats**: `hxq_stats` gains `ordered_bytes`, the memory the ordered index uses (0 when it is not built).

### The API

```c
#define HXQ_ITER_REVERSE 0x1u   /* largest key first */

/* Keys k with lo <= k < hi, in order; lo NULL: from the first key, hi NULL:
   to the last. Builds the ordered index if it is not built (HXQ_E_NOMEM). */
hxq_status hxq_iter_open_range(hxq_db *db, const void *lo, uint32_t lolen,
                               const void *hi, uint32_t hilen, uint32_t flags,
                               hxq_iter **out);
/* The keys that start with prefix, in order. */
hxq_status hxq_iter_open_prefix(hxq_db *db, const void *prefix, uint32_t plen,
                                uint32_t flags, hxq_iter **out);
/* Go to key: the next hxq_iter_next gives the first key >= key in the
   iterator's range (<= key, reverse). HXQ_E_INVALID on an unordered one. */
hxq_status hxq_iter_seek(hxq_iter *it, const void *key, uint32_t klen);
```

* Results come through `hxq_iter_next`, `hxq_iter_value` and `hxq_iter_close`, as before, and the same rules hold: writes are `HXQ_E_BUSY` while an iterator is open, so the tree cannot change under one.
* Each entry's record is read and its CRC checked, as plain iteration does.

### Milestones (each a separate commit)

27. **The ordered index and range iteration**: the node, the comparison, building, keeping it right through writes, transactions, refreshes and compactions, `HXQ_OPEN_ORDERED`, the three functions, and `ordered_bytes`. Tests (`tests/ordered.c`):
    * random puts, deletes and ranges, prefixes and seeks, forwards and backwards, against a sorted model;
      * keys share long prefixes (past 16 bytes), are prefixes of each other, and hold 00 and FF bytes;
      * through reopens, checkpoint opens, compactions and transactions rolled back;
    * a shared reader's ranges after each refresh are the writer's at its last sync;
    * a storage whose reads fail inside the tree: the index is dropped, and the next range is right or reports the error;
    * every allocation failing, once and from there on, in its own sweep, and the new calls in `tests/nomem.c`'s script.

    Done. `src/hxq_ordered.c` holds the tree; `src/hxq_db.c` builds it, keeps it beside each change to the key index, and runs the ordered iterators. Changes and findings:
    * **Room for a rollback**: an ordered index built inside a transaction is given room for the transaction's undo entries too. A rollback can put back keys deleted before the build, and it must not need memory.
    * **A shared reader that follows a compaction** takes the new handle's ordered index, built at its open with `HXQ_OPEN_ORDERED` and otherwise none. The old one's offsets are the old file's.
    * **Seeks**: a seek clears the end of an iteration, but not an error. A forward seek below the range's `lo`, or a reverse seek at or past its `hi`, starts from the range's start.
    * **Prefixes**: a prefix becomes the range from the prefix to its successor (trailing FF bytes dropped, the last byte one more). A prefix of all FF bytes has no end. A successor longer than 64 bytes is allocated, and may be `HXQ_E_NOMEM`.
    * **The test's "unknown flag" in `tests/core.c`** was 0x80, which is now `HXQ_OPEN_ORDERED`; it is 0x100 now.
    * **On Windows** the shared-reader test's compaction is refused (`HXQ_E_BUSY`: a reader holds the file), as in `tests/shared.c`, so the reader's following of a compaction is tested on POSIX only.

    Tests:
    * `tests/ordered.c` (10):
      * 1200 random ranges, prefixes and seeks against the model as it changes, with keys of every kind; writes never drop the ordered index;
      * built at open, or only by the first ordered iterator (a plain one never builds it);
      * through reopens, checkpoint and full-check opens, and compactions;
      * transactions committed and rolled back, with the index built before them or inside them;
      * a rollback after deletes that left fewer keys than the build's room;
      * damage before a checkpoint, reported by the ordered iterator;
      * two shared readers (one with `HXQ_OPEN_ORDERED`) through refreshes and a compaction;
      * reads failing in turn during the build, puts, deletes and a seek;
      * every allocation failing, once and from there on, with and without `HXQ_OPEN_ORDERED`;
      * arguments and edges.
    * `tests/nomem.c`: ordered and prefix iteration, a seek, and writes with the index built, in its script.

    Mutation checks: all 34 planted bugs caught, 6 of them after tests were added. Four of those six dropped the ordered index on an ordinary write or refresh, which no result showed, because the next range built it again; the tests now check that it stays.
28. **Using it**:
    * **Document scans**: `hxq_doc_scan` and queries that read a collection whole walk its key prefix through the ordered index when it is built. So a scan costs the collection's size, not the database's, and comes in id order (number ids in insertion order). QUERY.md says results without an order still come in no particular order.
    * **The tool**: `keys` and `dump` in key order; `keys PREFIX` through a prefix iterator; a new `range FROM TO` (either may be empty: unbounded); and a `--reverse` option.
    * **README and examples**.

    Tests:
    * `tests/docs.c`: scans with and without the ordered index give the same documents;
    * `tests/query.c`: its model runs again with the ordered index built;
    * `tests/tool.c`: the new commands.

    Done. Changes and findings:
    * **Every walk of one collection** goes through `hxq__docs_iter`: a prefix iterator over the collection's keys (`00 'd' name 00`) when the ordered index is built, and otherwise every key, as before. That covers scans and queries that read a collection whole, `hxq_coll_drop`, and the build of a secondary index. It never builds the ordered index itself *(default)*, so plain users pay nothing for it.
    * **Compaction with `HXQ_OPEN_ORDERED`** used to build the new ordered index after switching to the copy, and to ignore a failure there. The documents' allocation sweep, run with the flag, caught one allocation failure that no call reported. Now the index is built over the copy before the switch, so `HXQ_E_NOMEM` fails the compaction and changes nothing. `hxq__ord_set_ctx` takes the read function too, since the copy's index reads the copy until it takes over.
    * **The tool**:
      * `keys`, `dump` and the new `range FROM TO` go in key order on an ordered iterator, which starts at byte 01, past the documents' keys;
      * `--reverse` runs them backwards;
      * an empty `FROM` or `TO` is unbounded.
    * **A new example**, `examples/kv_ordered.c`: readings under sensor and big-endian time, read by prefix, newest first, by a time range, and by a reverse seek for "the latest at or before t".

    Tests:
    * `tests/docs.c`:
      * a new test counts storage reads: a scan of a 12-document collection beside 400 others reads under a tenth as much with the ordered index, and gives the same documents, in id order;
      * so do a query, an index built from the collection's keys alone, and a drop that leaves the collections whose names begin the same;
      * its allocation sweep runs again with `HXQ_OPEN_ORDERED`.
    * `tests/query.c`: the random model runs two more rounds, and the index comparison one more, with the ordered index built and neighbouring collections (`q`, `r!`, `rr`, `s`) beside `r`.
    * `tests/tool.c`: key order, prefixes, ranges with empty bounds, `--reverse`, the documents left out (also from a prefix or range that starts at 00), and the dumps' order.

    Mutation checks: 11 of 13 planted bugs caught, 3 of them after tests were added. One of those three dropped the trailing 00 from a collection's prefix: the results stayed right, since every walk still filters by collection, but a scan read its neighbours' keys too, and only counting reads shows it. The two that survive make the tool start its walk at the documents' keys, or pass an empty bound on, rather than skip them: the same output, with more reads.

Not in this phase: a custom key order, the ordered index in checkpoints (it is built from the hash index, reading each key's first bytes once), and counting a range without walking it.

## 16. Phase 10: a change feed

Decided (2026-12-21): Phase 10 is **a change feed**: reading the changes a database has committed since a position, and applying them to a replica, in process or through the tool, for backup streams or for syncing a device to a host. As before, the choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### Positions and epochs (format 4.1)

* **A position** is `{epoch, offset}`: the log's epoch, and an offset in its log that is the end of a whole unit (below). The feed hands positions out; a consumer stores one and resumes from it.
* **The epoch** changes when the log is rewritten. A compaction moves every record, so an offset from before it means nothing after it.
  * The header's reserved bytes 16..23 hold the epoch (u64, little-endian). They are under the header's CRC, and every reader ignores them, so this is a minor version: **4.1**. A new database has epoch 0, and a compaction writes the copy's header with the epoch one higher.
  * A 4.0 reader reads a 4.1 file as before. A file written before 4.1 reads as epoch 0. *(default)* A compaction by an older hxql writes epoch 0 again; FORMAT.md says that positions must not outlive one.
* **A position from another epoch** is refused with a new status, **`HXQ_E_STALE`**: start again from the epoch's beginning (milestone 30's resync). An offset that is not the end of a unit is `HXQ_E_INVALID`: the record there must decode with a good CRC, or it must be the log's end. That also catches most positions taken from another database.

### What the feed gives

* **Only what is synced**: changes up to the last sync marker *(default)*, as a shared reader sees them.
  * A replica therefore never holds a write that a crash of the primary could lose.
  * On a writer the feed follows each sync as it is made; on a shared reader, each `hxq_refresh`.
  * A database of format 1 (no markers) is `HXQ_E_FORMAT`.
* **Units**: a write outside a transaction is a unit of one change; a transaction is a unit of all its changes, up to its COMMIT. A rolled-back transaction never reached a marker, so it never appears. The feed gives units whole: a position is only ever between units.
* **Changes**: each is a put (key and value) or a delete (key), in log order, a key as many times as it was written. Markers and checkpoints are skipped. Documents' keys (00...) are changes like any other, except the replica's own position key (below).
* **While a feed is open**, writes go on: the feed reads only what is synced, which nothing cuts back. Compaction, and a refresh that follows one, are `HXQ_E_BUSY`.

```c
typedef struct hxq_pos { uint64_t epoch, off; } hxq_pos;
typedef struct hxq_feed hxq_feed;

typedef struct hxq_change {
    int op;                     /* HXQ_CHANGE_PUT or HXQ_CHANGE_DELETE */
    const void *key; uint32_t klen;
    uint32_t vlen;              /* the value: hxq_feed_value */
    int last;                   /* the last change of its unit */
} hxq_change;

/* From *from (NULL: the start of the current epoch). */
hxq_status hxq_feed_open(hxq_db *db, const hxq_pos *from, hxq_feed **out);
/* The next change, or HXQ_NOT_FOUND when nothing more is synced (call
   again after a sync or refresh: the feed goes on from there). */
hxq_status hxq_feed_next(hxq_feed *f, hxq_change *ch);
hxq_status hxq_feed_value(hxq_feed *f, void *buf, uint32_t cap, uint32_t *vlen);
/* The position after the last whole unit given. */
hxq_status hxq_feed_pos(const hxq_feed *f, hxq_pos *pos);
void hxq_feed_close(hxq_feed *f);
```

### Replicas (milestone 30)

* **Applying a unit**: `hxq_apply(replica, changes, n, &end)` writes a unit's changes in one transaction, together with the position after it, under a reserved key (`00 'r'`). So a replica holds exactly the primary at some position, across a crash too.
* **Resuming**: `hxq_replica_pos(replica, &pos)` gives where to resume, or `HXQ_NOT_FOUND` for a replica that has applied nothing.
* **Resyncing**: when the feed says `HXQ_E_STALE`, `hxq_replica_reset(replica)` empties the replica (keys, documents, its position) and is then fed from the new epoch's start. A compacted log holds only live records, so that is a full copy. The reset and the first unit go in one transaction *(default)*, so a crash never leaves the replica empty.
* **`hxq_replicate(primary_feed, replica, max_units)`**: the loop over both, in process.
* **While a docs handle is attached**, `hxq_apply` is `HXQ_E_BUSY`; open the docs handle after applying, or refresh it.
* **The tool**:
  * `hxql DB feed [POS]` writes JSON lines, one per change, with the position after each unit;
  * `hxql REPLICA apply` reads them from standard input and applies them, unit by unit;
  * so `hxql primary.db feed POS | ssh host hxql replica.db apply` replicates across machines;
  * `hxql REPLICA replica-pos` prints where to resume.

### Milestones (each a separate commit)

29. **Epochs and the feed**: format 4.1 (the epoch in the header; compaction raises it), `HXQ_E_STALE`, the feed API. Tests (`tests/feed.c`):
    * the feed against a model of the committed history: random puts, deletes and transactions, committed and rolled back, with syncs between;
    * resuming from every position it handed out gives the rest exactly;
    * nothing past the last sync, and units always whole;
    * a shared reader's feed through refreshes;
    * after a compaction, an old position is `HXQ_E_STALE`, and the new epoch's feed from its start is the live keys;
    * positions that are not unit ends, or from another database, are refused;
    * every allocation failing.
    * Elsewhere: a 4.1 golden header in `tests/format.c`; 4.0 files read as epoch 0; `tests/crash.c`: after a power cut, the feed of the reopened database never gives a change that the reopen dropped.

    Done. `src/hxq_feed.c` holds the feed. It reads through the store's own reads (`hxq__db_read_bytes`) and checks every record's CRC. The store keeps the epoch, the end of the last synced marker (`synced`) and a count of open feeds. Changes and findings:
    * **Where "synced" comes from**: the end of the last marker known to be on the medium.
      * An open sets it from the markers it reads (or the one its checkpoint names), and to the log's end when that ends with a marker.
      * A storage sync after a marker moves it to the end; a refresh moves it to the reader's new end; a compaction to the copy's end.
      * A transaction never has a marker inside it, so a rollback never cuts below it.
    * **Positions**:
      * Inside a transaction, the position stays before it until its COMMIT, so a consumer never stores half of one.
      * A marker or checkpoint between units moves the position past itself.
      * Checking a position: the record there must be whole with a good CRC, and not a COMMIT. A position that lands on a later record of the same transaction passes that check, so it is the consumer's to keep positions it was given.
    * **Statuses**: `HXQ_E_STALE` is new (the status list grows by one). `hxq_stats` gains `epoch`.
    * **While a feed is open**, `hxq_close` and compaction are `HXQ_E_BUSY`, and so is a refresh that finds the writer compacted; until then the old file's positions are the feed's.
    * **The header**: `hxq__header_encode` keeps writing x.0 for older majors (the tests that make old files use it), and 4.1 with epoch 0 for a new database. `hxq__header_encode_epoch` writes a compaction's copy.

    Tests:
    * `tests/feed.c` (8):
      * 750 random units (single writes, transactions committed and rolled back), each sync followed by a whole feed and a feed from every position it handed out;
      * one feed left open the whole time, following along as writes go on;
      * `HXQ_OPEN_SYNC_WRITES`;
      * reopens (positions hold), compactions (old positions stale, the new epoch's feed gives each live key once, the epoch kept in the file);
      * a shared reader through refreshes, and a refresh onto a compacted file waiting for its feed (POSIX);
      * positions that are not unit ends: inside the header, inside a record, at a COMMIT, past the synced end, from another database;
      * format 1;
      * damage;
      * allocation failures.
    * `tests/format.c`: 4.1 golden headers, with epoch 0 and with an epoch; an older major written without one; a 4.0 header with bytes in its reserved field read as epoch 0.
    * `tests/crash.c`: after each of 3000 power cuts, the shared reader's feed and the recovered writer's feed both replay to exactly the last sync's state.
    * `tests/feed.c` also has a test where a value's stored bytes change between `hxq_feed_next` and `hxq_feed_value` (through a storage the test controls), so the value is checked again.
    * `tests/crash.c` reopens a third of its crashed images with `HXQ_OPEN_CHECK_ALL`, so the synced end comes from the markers a full scan meets.
    * `tests/nomem.c`: a whole feed in its script.

    Mutation checks: all 32 planted bugs caught, 6 of them after tests were added. One of the six was a real gap: the compaction test's feed loop stopped at the first status that was not OK without checking it was `HXQ_NOT_FOUND`, so a feed that read past a compacted log's end (an I/O error) looked like one that ended. The others covered:
      * where the position stands after a trailing marker;
      * the synced end found by a full-check open;
      * a value checked again.

    Under wine, one test failed that passed on Linux: it read a key number with `atoi`, but a key is `klen` bytes and not a C string, and the byte after it was a digit there. The test now parses the two digits itself.
30. **Replicas**: `hxq_apply`, `hxq_replica_pos`, `hxq_replica_reset`, `hxq_replicate`, and the tool's `feed`, `apply` and `replica-pos`. Tests:
    * a replica equals the primary as of each position, through compactions and resyncs;
    * documents and collections are the same on the replica once a docs handle opens;
    * a power cut in the middle of an apply (`tests/crash.c`): the replica is the primary as of the position it stored;
    * `feed` piped to `apply` through the tool;
    * every allocation failing.

    Done. The replica functions are in `src/hxq_feed.c`, beside the feed. Changes and findings:
    * **`hxq_change` gains `val`**: the feed sets it NULL, and `hxq_apply` reads a put's value from it, so one type serves both ways.
    * **The reset is a flag, `HXQ_APPLY_RESET`**, on `hxq_apply`, so a resync empties the replica in the same transaction as its first unit, as planned. `hxq_replica_reset` is there too, on its own.
    * **The position key comes first in each unit `hxq_apply` writes**, so a feed of the replica can leave it out without hiding the end of a unit. (Were it last, the change before it would have gone out as not the last of its unit.) A unit that is only the position key (a full copy of nothing) is skipped whole.
    * **Units already applied are no-ops**: the same epoch, and an end at or before the stored position. So a feed delivered twice through a pipe does no harm.
    * **A delete of an absent key is no change**, and a change can never be the position key.
    * **`hxq_replicate`**:
      * a replica with no position gets a full copy, and so does one whose position the primary calls stale;
      * a full copy of an empty epoch still empties the replica, and stores the epoch's start;
      * a unit is gathered into buffers from the primary's allocator, then applied; a failure stops it there, with the units before it applied.
    * **Durability**: `hxq_apply` does not sync. A crash may lose the last units applied, never part of one: the replica comes back as of an earlier position and goes on from there. `tests/crash.c` shows both, and 702 of its 1,500 replicas came back behind their last unit.
    * **The tool**:
      * `feed [EPOCH:OFFSET]` writes `{"start": POS}` first when it starts from an epoch's beginning, then each change, with `{"end": POS}` after each unit;
      * `apply` takes `start` as "a full copy: empty first", applies each unit at its `end`, and leaves out a unit cut short at the end of the input;
      * `replica-pos` prints nothing for a replica with no position, so `feed $pos` feeds it all;
      * from a shell, read the position first: in `feed $(hxql r.db replica-pos) | hxql r.db apply` the two `hxql`s on the replica may run at once and meet its lock.

    Tests:
    * `tests/replica.c` (6):
      * step by step, a few units at a time, the replica is the primary as of its position (the primary's feed replayed to there), through 40 rounds with compactions; a stray key goes with the first copy;
      * a replica of a replica, through a compaction of each;
      * `hxq_apply`'s rules: order, no-ops, stale, reset, bad changes, a unit that fails half-way leaving nothing, inside a transaction of its own;
      * read-only and format-2 replicas;
      * documents, collections and index declarations, with number ids going on from the same place; and `HXQ_E_BUSY` while a docs handle is attached;
      * every allocation failing on either side, with a compaction (a resync) and without.
    * `tests/crash.c`: 1,500 replicas through power cuts, each back as the snapshot of its stored position, then caught up.
    * `tests/tool.c`: `feed` into `apply`: a full copy, from a position, again (a no-op), after a compaction (stale, then a full copy), and bad lines.
    * `tests/nomem.c`: a replica caught up in its script.
    * `tests/replica.c` also has a full copy of an empty primary (as stray keys, more than one 64 KiB pass of the clearing holds, go), and a resync after the primary compacted down to nothing; `tests/tool.c` the same through `feed` and `apply`.

    Mutation checks: 25 of 26 planted bugs caught, 3 of them after tests were added: a clearing that stopped after its first pass, and a full copy of nothing that did not empty the replica (in the library and in the tool). The one that survives drops `hxq_apply`'s own check for an attached docs handle, which `hxq_begin` makes anyway.

Not in this phase: a replica taking writes of its own (it is the primary's copy), a feed of unsynced writes, positions that survive a compaction, and pushing changes to a network peer (the tool's pipe does that).

## 17. Phase 11: incremental compaction

Decided (2026-12-21): Phase 11 is **incremental compaction**: a compaction done in steps of bounded work, between which the database is used as usual (reads, writes, syncs), so that a device with little time per call can spread it out. Today `hxq_compact` copies the whole log in one call. As before, the choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### How it works

* **Begin**:
  * `hxq_compact_begin` notes the log's end, **M**;
  * it opens the copy: `<path>.compact` for a file, a new buffer for RAM, or the caller's storage with `hxq_compact_begin_to` (a flash storage's other bank, say);
  * it writes the copy's header, with the next epoch;
  * it makes the copy's key index.
* **Copy** (steps): each `hxq_compact_step(db, budget, &done)` reads on through the old log below M, at most `budget` bytes of it, and appends each record the key index still points at to the copy, entering it in the copy's index. A record overwritten or deleted before its turn is not live then, and is skipped: the newer write is after M.
* **Catch up** (steps): then the records written since M, `[M, end)`, are applied to the copy in order. A put is appended and entered; a delete of a key the copy holds is appended as a tombstone and the key removed, and a delete of a key it does not hold is nothing. Markers and checkpoints are skipped. Transactions are copied as their writes *(default: with transaction id 0)*: the copy becomes the database only whole and synced, so its own units do not matter for recovery. That is already true of today's copy, which a feed of the new epoch also reads as single puts.
* **Switch**: the step that reaches the log's end finishes it in the same call.
  * It writes a checkpoint, a marker and a sync, as today.
  * It switches the handle to the copy: a rename for a file, the handle's storage otherwise.
  * The copy's key index becomes the handle's, and the epoch moves on.
  * With `HXQ_OPEN_ORDERED`, the ordered index is built over the copy before the switch, as now.
  * Nothing can be written between the catch-up's last record and the switch, since they are in one call. So the copy holds exactly what the database holds.
* **One engine** *(default)*: `hxq_compact` and `hxq_compact_to` become begin, then one step with no limit. There is one compaction, and every compaction test runs it.

### Rules

* **While a compaction is in progress**:
  * reads, writes, transactions, syncs, checkpoints, iterators and feeds all work on the old log, as before;
  * a step is `HXQ_E_BUSY` while a transaction, an iterator or a feed is open (a rollback could cut back what a step copied, and the switch moves every offset);
  * a second `hxq_compact_begin` is `HXQ_E_BUSY`;
  * `hxq_compact_abort` drops the copy (a file: deletes `<path>.compact`), as does `hxq_close`.
* **Failures**:
  * `HXQ_E_NOMEM` in a step (the copy's index growing) stops the step where it is, with nothing lost: the next step goes on from there.
  * An I/O error writing the copy aborts the compaction and returns it; the database is untouched.
  * A crash anywhere before the switch leaves the old log as the database. The file's leftover `<path>.compact` is deleted at the next writable open, as now, and a flash bank never committed stays unmounted. The switch itself is as atomic as today's.
* **Progress**: `hxq_stats` gains `compact_copied` (bytes of the old log read so far) and `compact_left` (bytes still to read, the catch-up included, as of now), both 0 with no compaction in progress. Writes during a compaction add to `compact_left`, so a step budget smaller than the write rate never finishes; the caller sees it there.

### Milestones (each a separate commit)

31. **The engine**: `hxq_compact_begin`, `hxq_compact_begin_to`, `hxq_compact_step`, `hxq_compact_abort`, the progress stats, and `hxq_compact` / `hxq_compact_to` on top. Tests (`tests/compact.c`):
    * random writes, deletes and transactions between steps of random budgets (1 byte to everything), on RAM, a file and a custom storage: after the switch, the database is a model of every write, and so is a reopen;
    * the new log holds each live key once (plus tombstones for what the catch-up deleted), and its feed from the start gives the live keys;
    * aborts, and closes in the middle;
    * BUSY with a transaction, an iterator or a feed open;
    * every allocation failing in a step (it goes on from there) and at begin;
    * an I/O error writing the copy;
    * a shared reader through an incremental compaction.
    * Elsewhere: `tests/crash.c`: a power cut at any point of an incremental compaction leaves the old database, or after the switch the new one, whole; `tests/nomem.c`: a compaction in steps in its script.

    Done. The engine is in `src/hxq_db.c`: `cp_begin`, `cp_record` (one record of the old log), `cp_finish`, `cp_abort`, and the copying of a record, `copy_record`, taken out of the old `copy_live`. `hxq_compact` and `hxq_compact_to` are begin, then one step with no limit, and every existing compaction test passed on the new engine unchanged. Changes and findings:
    * **One rule for every record**, wherever it is in the log:
      * a PUT is copied if the key index points at it now;
      * a DELETE at or after the mark is copied as a tombstone if the copy holds the key and the database does not.
      So the copy and the catch-up are the same loop; the mark only decides which DELETEs count.
    * **A partly copied record is cut back.** Found by the allocation sweep in `tests/compact.c`: the copy of a RAM database is a RAM buffer on the same allocator, so an append can run out of memory part-way through a record (its header written, its key not). The step returned `HXQ_E_NOMEM` as planned, but left the partial record, and the retry appended the record again after it. The key index pointed at the good copy, so reads were right, but a feed of the new epoch met the fragment and said `HXQ_E_CORRUPT`. Now a record whose copy fails part-way is cut back to where it began (`cp_cut`), and so is the finish's checkpoint. Anything else that fails ends the compaction with its own status (`HXQ_E_CORRUPT` stays `HXQ_E_CORRUPT`).
    * **The finish** builds the ordered index (with `HXQ_OPEN_ORDERED`) before it writes anything, so running out of memory there leaves the compaction where it was. The same holds for a RAM copy growing for its checkpoint.
    * **Ownership**: a dst given to `hxq_compact_begin_to` stays the caller's until the switch. An abort, or a failure, cuts it back to empty and leaves it to them.
    * **A step needs a budget of at least 1** (a step reads at least one record). With writes outpacing the budget it never ends, and `compact_left` shows that; two of the new tests first did exactly that.

    Tests:
    * `tests/compact.c` (11):
      * random writes, deletes and transactions (committed and rolled back), syncs and checkpoints between steps of random budgets, on RAM, a file and a custom storage, against a model; then a reopen (the file, plain and full-check) and the new epoch's feed replayed, against the model;
      * with no writes between steps, the copy is byte for byte what `hxq_compact` writes;
      * aborts and closes in the middle (the file's copy deleted, a dst given back empty);
      * the busy rules;
      * an I/O error at each append of the copy in turn, and at its sync;
      * every allocation failing, with and without `HXQ_OPEN_ORDERED`;
      * the ordered index after;
      * a shared reader beside it (POSIX).
    * `tests/crash.c`: half its compactions now go in steps between the trial's writes; 272 of the 3000 power cuts came in the middle of one.
    * `tests/nomem.c`: a compaction in steps, with a put between steps, in its script.

    Mutation checks: 21 of 25 planted bugs caught, 3 of them after tests were added:
    * a compaction into a caller's storage that did not mark the handle's storage as theirs (a later `hxq_compact` must then say to use `hxq_compact_to`);
    * `compact_left` checked exactly (read plus still to read is the log after its header);
    * the copy's index not reserved before a record is appended. An allocation failure then left a whole extra record in the copy: harmless to reads, but no longer "nothing lost or doubled". The allocation sweep now also writes each key exactly once, half after the compaction began, so the copy's index must grow, and its feed must give each key once.

    The four that survive cannot change a result:
    * two let DELETEs from before the mark count (none can match a key the copy holds);
    * one adds a tombstone the later put overrides;
    * one drops the count check at the finish, which only a broken index could trip.
32. **Using it**:
    * **Documents**: `hxq_docs_compact_begin`, `hxq_docs_compact_step` and `hxq_docs_compact_abort`. Document writes go on between steps, and at the switch the docs handle rebuilds what depends on record offsets, as `hxq_docs_compact` does.
    * **Flash**: `hxq_compact_begin_to` with `hxq_storage_flash_other`, so a device fills the other bank a little at a time.
    * **Automatic steps** *(default)*: an option `compact_step_bytes`. While a compaction is in progress, every write also does a step of that budget, so the work spreads over the writes without the caller stepping. It is 0 by default: nothing happens behind the caller's back unless asked for.
    * **The tool**: `compact --steps N` compacts in steps of N bytes and prints the progress.
    * **README and an example.**

    Tests:
    * documents written between steps, equal to a model after the switch (`tests/docs.c`), and through a power cut (`tests/crash.c`);
    * a flash compaction in steps, cut at every flash operation (`tests/flash.c`);
    * automatic steps finishing on their own under a steady write load;
    * the tool's progress output.

    Done. Changes and findings:
    * **Documents**: `hxq_docs_compact_begin`, `_begin_to`, `_step` and `_abort` are thin. They refuse while a cursor is open, and the step that switches drops the built indexes, as `hxq_docs_compact` does. A documents transaction makes a step `HXQ_E_BUSY` through the store's own rule.
    * **Automatic steps** (`compact_step_bytes`) follow a successful `hxq_put` or `hxq_delete`. They never run:
      * in a transaction, or with an iterator or a feed open (a step could not run);
      * on a failed handle;
      * while a docs handle is attached *(default)*: a step that switches would move records under the docs handle's built indexes without its knowing. With documents, call `hxq_docs_compact_step` after writes.
      A step that fails ends the compaction as any step does, or, out of memory, is tried again at the next write; the write's own result is returned.
    * **The tool**: it takes `compact STEP` (an optional argument) rather than an option, as its options come before the database. It prints `step N: R bytes read, L to go` after each step and the new log's size at the end. On a flash image, the steps fill the other bank.
    * **The example**, `examples/kv_compact_steps.c`: a device loop that writes four readings a pass and, once the log is more than twice the live data, begins a compaction and does a 512-byte step each pass. In 2000 passes it compacts 62 times, each in about 10 passes, and the log stays near a kilobyte.

    Tests:
    * `tests/docs.c`:
      * documents written and deleted between steps, against a model (every document, every count, an indexed query); the busy rules; an abort;
      * its allocation sweep runs a compaction in steps, with a document written between them.
    * `tests/crash.c`: the documents' trial compacts in steps into the other medium. 174 compactions ran in steps; 342 of 1500 power cuts came in the middle of one, and every reopened database's documents and index order were one the writes allow.
    * `tests/flash.c`: the cut-at-every-flash-operation test runs again with the compaction in 300-byte steps: 213 and 248 cuts, each mount giving the old bank or the new one whole.
    * `tests/compact.c`:
      * automatic steps finishing a compaction under a steady write load, and none in a transaction, with a feed open, or with a docs handle attached;
      * a failing automatic step that leaves the write standing and the compaction going.
    * `tests/tool.c`: `compact STEP` on a database with documents and on a flash image (into the other bank, and back).

    Mutation checks: 14 of 16 planted bugs caught, 1 after a test was added. Dropping the documents step's own cursor check survived at first: a cursor reading through a secondary index holds no store iterator, so the store's busy rule did not stop the step, and a switch would free the index under it. The test now holds such a cursor (checked to be using the index) across a step. The two that survive are in the tool: the plain branch of `compact STEP`, which a build with documents never takes, and the tool's copy of the flash storage after the switch, which nothing uses before the command ends.

Not in this phase: compacting in place (without a second copy's space), compaction choosing its own time, and compacting part of the log.

## 18. Phase 12: value compression

Decided (2026-12-21): Phase 12 is **value compression**: values stored compressed, record by record, when that saves space, with a small codec of hxql's own (no dependencies), transparent to every read. Space is what an embedded store, and above all flash, runs out of first. As before, the choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### The format: 5.0, only for databases that compress

* **Why a major**: a compressed value needs a mark on its record, and the only room is the record flags byte. Every reader since 1.0 refuses a record with nonzero flags (FORMAT.md, Checks), so a reader of 4.x would call a compressed record corrupt. A minor may only add what older readers can skip, so this is **5.0**.
* **Only when asked** *(default)*: a database becomes 5.0 only when compression is turned on, so everyone else keeps writing 4.1 files that older versions read.
  * A new database opened with compression on is created as 5.0.
  * An existing 4.x database stays as it is, and its puts are stored uncompressed, until a compaction with compression on rewrites it as 5.0 (milestone 34).
  * hxql reads 1.0 to 5.0.
* **The record**: flags bit 0 set on a PUT means its value is compressed. The stored value is the value's length (u32, little-endian), then the compressed stream. `vlen` in the header is the stored size, and the CRC covers the stored bytes, as for any record. In 5.0:
  * any other flag bit, or the bit on a record that is not a PUT, is corrupt;
  * a decoded length over the handle's `max_value_len`, or a stream that does not decode to exactly that length, is corrupt.
* **The codec** (FORMAT.md will specify it normatively, and `tests/format.c` pins example bytes): an LZ77 block format in the style of LZ4.
  * The stream is a sequence of runs. Each run is a token byte (literal count in the high nibble, match length minus 4 in the low one, 15 meaning more bytes follow, each adding up to 255), then the literals, then a match: a 2-byte little-endian offset back into the output (1 to 65535, never before its start) and the extra length bytes.
  * The last run has literals only.
  * Decoding needs no memory but the output: a match copies from bytes already written, so a value decodes straight into the caller's buffer, the stream read through the store in chunks.
  * Encoding uses a hash table of 4096 entries (16 KiB), allocated once per handle when compression is on.

### Writing

* **The option** `hxq_options.compress_min`: values at least this long are compressed (0, the default: never). The handle's compressor state is allocated at open.
* **Stored compressed only when smaller** *(default)*: the stream plus its 4-byte length must be smaller than the value, by at least 1/16 of it. Otherwise the value is stored as it is, flags 0.
* **Memory**: a put compresses into a buffer from the handle's allocator. `HXQ_E_NOMEM` there fails the put with nothing written, as every allocation failure does *(default)*.
* **Stats**: `hxq_stats` gains `compress_in` and `compress_out`: the bytes of values this handle's puts compressed, and what they became.

### Reading (transparent)

* `hxq_get` and `hxq_get_alloc`, `hxq_iter_next` and `hxq_iter_value` (plain and ordered), the change feed, the documents layer (gets, scans, indexes, cursors) and the tool all give the value as it was put.
* Lengths reported are the value's own: `hxq_get`'s `*vlen`, the iterator's and the feed's `vlen`.
* Reading a compressed value's length reads its first 4 bytes. Checking it, as every read does, reads the whole stored record for its CRC and decodes it.
* Compaction copies a compressed record as it is (milestone 34 adds recompressing). Checkpoints and the live-bytes total count stored sizes, which is what space means.

### Milestones (each a separate commit)

33. **The codec, format 5.0 and transparent reads**: `src/hxq_lz.c` (encode, decode), the record flag, `compress_min`, compression on put, every read path, and the stats. Tests:
    * `tests/lz.c`: the codec on random, repetitive and structured data of every length from 0 to 70 KiB, and pinned streams; the decoder never writes or reads out of bounds, on truncated, garbled and hostile streams (fuzzed, under the sanitizers);
    * `tests/format.c`: a 5.0 header and a compressed record, golden; the checks on flags;
    * `tests/compress.c`: a random model with compression on, mixed compressed and uncompressed values, through every read path (get, iterators, the ordered index, the feed, a replica, documents), reopens, checkpoints and compactions; a 4.1 database opened with compression on stays 4.1 and writes plainly;
    * `tests/crash.c`: power cuts with compression on;
    * `tests/nomem.c`: compression in its script.

    Done. `src/hxq_lz.c` is the codec. The store decodes in `read_value`, which every read goes through: gets, iterators, `hxq__db_read_at` (the documents layer), and the feed through `hxq__db_value`. It gets a value's length as put from `value_len`. Changes and findings:
    * **The 5.0 header is 4.1's with major 5 and minor 0**: the epoch is where 4.1 keeps it. `HXQ_FORMAT_MAJOR` stays 4, what new databases are written as; `new_major` makes it 5 when `compress_min` is set, or when a compaction copies a 5.0 database (whose compressed records it copies as they are, until milestone 34).
    * **A compressed value over the handle's `max_value_len` is `HXQ_E_TOO_LARGE`, not corrupt** *(changed from the plan)*. That is what a plain record over the limit is at open; an open cannot see the length inside a compressed value without reading it.
    * **Decoding streams the stored bytes through the CRC**: a 256-byte source buffer pulls from the store and adds to the record's CRC as it goes, so a value of any size decodes straight into the caller's buffer with no memory of its own, and its CRC is checked in the same pass. A stream that decodes but does not end where its record does is corrupt.
    * **The encoder's table is never cleared**: an entry left by an earlier value is only a candidate, checked against the bytes before use, so a put pays for its own bytes only.
    * **The key index keeps stored sizes** (`live_bytes` and checkpoints count what is on disk); the iterator and the feed report the length as put.
    * **Two tests used major 5 for "a format from the future"**; they use 6 now.

    Tests:
    * `tests/lz.c` (5):
      * round trips of five kinds of data (random, one byte, a pattern, text-like words, runs and noise) at about 450 lengths each up to 70 000 bytes: text comes to 47%, repetition to under 1%, noise grows 0.4% (and is stored plain);
      * matches exactly 65 535 back, and just past it; long runs and literals; a cap too small;
      * two pinned streams;
      * nine hand-made bad streams;
      * 20 000 streams cut short, bit-flipped, or noise, decoded into heap blocks exactly their claimed length, under the sanitizers.
    * `tests/format.c`: the 5.0 header and a compressed record, golden; what a database with compression writes, byte for byte; the record checks on flags; major 5 read, 6 refused.
    * `tests/compress.c` (7):
      * a model through get, get_alloc, both iterators and the feed, across reopens (plain and full-check), compactions whole and in steps (5.0 stays 5.0): 83 KB of values stored in 36 KB;
      * replicas both ways (a plain replica of a compressing primary, and the reverse);
      * a 4.1 database opened with compression on stays 4.1 and writes plainly; a 5.0 one opened without it reads its values and writes plainly;
      * a value over a handle's limit;
      * damage in a compressed stream (a get and a full-check open find it);
      * documents with an indexed query;
      * every allocation failing (a failed put changes no stat).
    * `tests/crash.c`: a third of the 3000 trials compress, with compressible values half the time; 896 of them stored compressed values, and every recovery was right.
    * `tests/nomem.c`: `ON_RAM_COMPRESSED`, its script with `compress_min` 16, swept both ways.

    Mutation checks: 25 of 27 planted bugs caught, 5 of them after tests were added:
    * the encoder's farthest offset: random data never kept the table's entry 65 535 back alive, so an encoder allowed 65 536 (stored as 0) went unseen. The new test builds an input that keeps it: a pattern, one long run of a single byte, the pattern again;
    * the 1/16 rule, and `compress_min`;
    * the key index counting the value as put instead of as stored (a compaction rebuilds it from the records and hid it; the test now checks the live total grows by what the log grew);
    * an iterator over a value past the handle's limit.

    The two that survive cannot change a result: the decoder's early stop on a length longer than any output (the output bounds catch the same streams), and a flag check that a DELETE could never reach (its `vlen` is 0).
34. **Using it**:
    * **Compaction with compression on**: compresses what it copies, and upgrades a 4.x database to 5.0. With it off, it decompresses, and writes 4.1 again if nothing compressed is left *(default)*.
    * **The tool**: a `--compress MIN` option, and `info` showing the space compression saves.
    * **Flash**: a bank holds more (a test of how much more, on text-like data).
    * **README and an example.**

    Done. Changes and findings:
    * **Compaction picks the copy's format from `compress_min`**: set, 5.0; not set, 4.1. A record of the other kind is rewritten (`cp_rewrite`): read whole (its CRC checked, a compressed one decoded), then compressed, or written plain. Its buffers are taken before anything is appended, so running out of memory still loses nothing in a step. A compressed record copied into a compressing copy, and a plain one below `compress_min`, are copied as they are.
    * **Compression works within a value**, which the flash test showed first: one line of a reading (140 bytes, no repeats inside it) did not compress at all, and a bank held 63 readings either way. Batches of lines (a minute's readings as one value) are what pays: a bank of 20 blocks holds 14 batches plain and 41 compressed. The README says so; a shared dictionary is outside this phase.
    * **The tool**:
      * `--compress MIN` is an option (before the database), since it applies to every command that writes, `compact` included;
      * `info` on a 5.0 database adds `values N bytes, stored in M`, from the values' lengths as put against the live records.
    * **The example**, `examples/kv_compressed.c`: an hour of pump logs, a minute per value, takes 196 KB plain and 39 KB compressed.

    Tests:
    * `tests/compress.c`:
      * a 4.1 database compacted with compression on becomes 5.0 (its live data down by more than a third), and back to 4.1 without it, which a full-check open of the 4.x file then accepts (it refuses any record flag); whole, and in steps with writes between;
      * the allocation sweep compacts too, whole and in steps.
    * `tests/flash.c`: a bank filled with batches of readings, plain and compressed.
    * `tests/tool.c`: `--compress` (converting both ways, `info`'s line, a new database made 5.0, bad arguments).
    * `tests/compress.c` also checks that a converting compaction compresses only what a put would: nothing below `compress_min`, and no noise (the live data does not grow).
    * The crash trials that compress already compacted with `compress_min` set, so their compactions now rewrite the values stored plain.

    Mutation checks: 10 of 11 planted bugs caught, 2 of them after that test was added (a compaction compressing below `compress_min`, and one ignoring the 1/16 rule). The one that survives compresses again a value already compressed, which decodes and re-encodes to the same record.

Not in this phase: compressing keys, compressing across records (a shared dictionary), other codecs, and choosing per collection.

## 19. Phase 13: snapshots

Decided (2026-12-21): Phase 13 is **snapshots**: a consistent read view of the database at a moment (gets and iteration), kept while writes go on, for backups and long reads without stopping the writer. As before, the choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### How it works

* **The log holds still below a snapshot's end.** The log is append-only, and nothing cuts it back below a point a snapshot was taken at:
  * a failed write cuts back only its own record;
  * a rollback cuts back to its transaction's start, and a snapshot is not taken inside a transaction (below).
  * So a snapshot is the log's end, **E**, and every record before E stays where it is.
* **What changes is the key index**, in place. A snapshot keeps the **preimage** of every key changed since it was taken: the first time a write after the snapshot touches a key (put or delete), the snapshot records what that key held at the snapshot. That is its record's offset (always before E), or "absent".
  * Each preimage holds its own copy of the key, in an arena of the snapshot's. So nothing it holds points at a record after E, which a rollback could cut away.
  * The preimages are kept in an `hxq_index` whose key reads come from that arena, so lookups by key cost what the database's own do.
* **A lookup in a snapshot**: the key's preimage if it has one, otherwise the database's key index. A key with no preimage has not changed since the snapshot, so the index still points at its record from before E.
* **Iterating a snapshot** walks the log up to E and gives each PUT record that a lookup in the snapshot points at, as plain iteration does, CRC-checked.
* **Cost** *(default)*: memory in proportion to the keys changed since the snapshot (each change's key, and about 40 bytes), and one lookup per open snapshot on every write. Nothing at all while no snapshot is open.
  * Copying the whole key index at the snapshot instead would cost memory in proportion to every key, and time to copy it. That is not done.

### Rules *(default)*

* `hxq_snapshot` is `HXQ_E_BUSY` inside a transaction: it takes committed state only.
* **While a snapshot is open**:
  * writes, transactions, syncs, checkpoints, iterators and feeds work as usual; a snapshot's own iterators never make writes `HXQ_E_BUSY`;
  * a write may be `HXQ_E_NOMEM` for a preimage, before anything is written;
  * compaction, `hxq_close` and `hxq_refresh` (a shared reader's, which changes the index without writes) are `HXQ_E_BUSY`.
* **Documents**: a snapshot reads the documents' keys like any others, but the documents layer's view (collections, queries) of a snapshot is not in this phase.

### The API

```c
typedef struct hxq_snap hxq_snap;
hxq_status hxq_snapshot(hxq_db *db, hxq_snap **out);
hxq_status hxq_snap_get(hxq_snap *s, const void *key, uint32_t klen, void *buf, uint32_t cap, uint32_t *vlen);
hxq_status hxq_snap_get_alloc(hxq_snap *s, const void *key, uint32_t klen, void **val, uint32_t *vlen);
hxq_status hxq_snap_exists(hxq_snap *s, const void *key, uint32_t klen);
uint64_t   hxq_snap_count(const hxq_snap *s);
hxq_status hxq_snap_iter_open(hxq_snap *s, hxq_iter **out);  /* then hxq_iter_next / _value / _close */
hxq_status hxq_snap_close(hxq_snap *s);                       /* HXQ_E_BUSY while its iterators are open */
```

### Milestones (each a separate commit)

35. **Snapshots**: the preimages, the lookups, gets and iteration, the rules, and the stats (`hxq_stats.snapshots` and `snapshot_bytes`). Tests (`tests/snapshot.c`):
    * random writes, deletes and transactions (committed and rolled back) with several snapshots open, taken at different moments: each one equals a model of the database as it was when it was taken, by get and by iteration, all along;
    * a snapshot iterated while writes go on;
    * the rules (busy, a snapshot in a transaction);
    * compressed values;
    * every allocation failing (a write that cannot record its preimage writes nothing), with `tests/nomem.c`'s script taking a snapshot.

    Done. The snapshots are in `src/hxq_db.c`, beside the iterators they share. Changes and findings:
    * **The preimages' index is an `hxq_index` like the database's**, with a key reader of its own: an entry's offset is a position in the snapshot's arena, where the old record's offset (8 bytes) is followed by the key. So lookups and collisions work exactly as the database's own, and nothing a preimage holds can be cut away.
    * **A write records the preimages before it appends** (after its other reservations): it looks the key up once in the database's index, then gives that to every open snapshot that has none for it. A snapshot that records one before another runs out of memory keeps it; it is true either way.
    * **A rollback needs nothing from the snapshots**: a preimage says what the key held at the snapshot, which a rollback does not change, and the records it points at are before the snapshot's end, which a rollback (of a transaction begun after the snapshot) does not reach.
    * **Snapshot iterators share `hxq_iter`**: a snapshot pointer gives its end and its lookups. They count against their snapshot (`hxq_snap_close` waits for them), not against the database, so they never make writes busy.
    * **Automatic compaction steps** do not run while a snapshot is open, as a compaction cannot.
    * **The hash index gained `hxq__index_bytes`**, for `snapshot_bytes`.

    Tests:
    * `tests/snapshot.c` (6):
      * up to four snapshots, taken and closed at random over 60 rounds of random writes, deletes, transactions (a third rolled back), syncs and checkpoints, each checked by get, get_alloc, exists, count and iteration against a model of its moment after every round; with values compressed too;
      * a snapshot's iterator read through 3 writes after each entry;
      * the rules (in a transaction, compaction, close, a shared reader's refresh, a second snapshot beside an iterator, arguments);
      * every allocation failing (two snapshots, writes between: a failed write leaves the log and the keys as they were, every snapshot stays its model).
    * `tests/nomem.c`: a snapshot taken, writes after it, and the snapshot checked, in its script.

    Mutation checks: 17 of 19 planted bugs caught. The two that survive cannot change a result:
    * stopping the preimage loop at the first snapshot that already has the key's: snapshots are listed newest first, and every older one was open at the write that gave the newest its preimage, so they all have one too;
    * a snapshot's iterator walking past its end: no record there can match the snapshot's lookups, which all point before it, so the walk only reads more.
36. **Backups from a snapshot**:
    * `hxq_snap_copy_to(snap, dst)`: a compacted copy of the snapshot into an empty storage, while writes go on. With `HXQ_SNAP_SYNCED` (a sync first), it also records a feed position, the snapshot's end, so a replica can start from the copy and follow the feed from there.
    * `hxq_snap_copy_begin` / `_step`, in steps like compaction.
    * **The tool**: `backup` uses it, so it no longer switches the handle to the copy, and it prints the position.
    * **Ordered iteration of a snapshot** (`hxq_snap_iter_open_range`), from the database's ordered index and the preimages *(default)*.
    * Tests:
      * a copy equal to its snapshot under writes;
      * a replica started from a copy and its position equal to the primary;
      * the copy cut by a power cut (`tests/crash.c`).

    Done. The copies and the ordered iterators are in `src/hxq_db.c`, beside the compaction engine whose record copying they share. Changes and findings:
    * **No `HXQ_SNAP_SYNCED` flag**: a snapshot records whether the log was synced to its end when it was taken, and `hxq_snap_pos` gives the position only then (`HXQ_NOT_FOUND` otherwise). So the caller syncs, then snapshots; the tool's `backup` does exactly that.
    * **A copy is the snapshot's live records, copied as they are**: a record is copied when the snapshot's view of its key points at it, so a compressed record stays compressed and the copy's major is the database's (5 or 4). It ends with the position key (a synced snapshot), a checkpoint, a marker and a sync, and checks that it wrote as many keys as the snapshot has.
    * **A replica's own position is left out**: a copy of a replica's snapshot has the snapshot's position (in the replica's log) or none, never the replica's, which would describe another database's feed.
    * **The checkpoint has no documents section**: the documents layer's section describes the database now, not the snapshot. A docs handle on a copy learns its collections by reading it.
    * **A step that cannot grow the copy's index stops before it appends** and goes on at the next step; a bug that went on to index a record it never wrote was found by the new allocation-failure test (a fail-once allocation in a step lost a key).
    * **Ordered iteration merges two walks**, each sought again from the last key given at every step, so writes between steps are safe: the database's ordered index, skipping keys with a preimage; and the snapshot's preimages in key order (an `hxq_ordered` over the arena, built by the first ordered iterator and kept up to date by each write's preimage after it, with its room reserved before the write). Seeks are `HXQ_E_INVALID` on them.
    * **The tool's `backup`** syncs, snapshots and copies into the new file, and prints the copy's position; it no longer compacts, so the handle stays on the database and attaches no docs handle.

    Tests:
    * `tests/snapshot.c` (now 13):
      * copies in steps of random budgets with writes between, on plain and compressed databases, through compactions: each opens as its snapshot's model, and, from a synced snapshot, stores the snapshot's position and replicates on to the database;
      * a copy of a replica's snapshot, which replicates from that replica;
      * the copy rules (arguments, a storage not empty, a second copy, a step with no budget, abort and close cutting the copy back to empty);
      * ordered ranges, prefixes and reverses against the sorted model, with writes after every step, across 60 snapshots and compactions;
      * every allocation failing in a copy (the copy's index made to grow) and an ordered iterator;
      * a copy opens from its checkpoint (reading 5 KB of an 82 KB copy);
      * prefixes that end in 0xFF bytes.
    * `tests/crash.c`: 1,500 copies with the power cut after a random step (both media crashed): the database is its last sync; a finished copy is its snapshot (and catches up as a replica); one cut short holds only the snapshot's values and no position.
    * `tests/tool.c`: `backup` prints a position that is the copy's `replica-pos`, and the source's feed from there, applied to the copy, makes it the source.
    * `tests/nomem.c`: the script's snapshot is iterated in key order and copied.

    Mutation checks: 21 of 22 planted bugs caught; two of them only after tests were added for them (a copy's marker not pointing at its checkpoint, which opens fine by reading everything; prefixes that end in 0xFF). The one that survives cannot change a result: not reserving room in the sorted preimages before a write. A failed insert then drops them, and the next step of an iterator builds them again.

Not in this phase: the documents layer's view of a snapshot, snapshots on a shared reader across refreshes, and snapshots kept across a close.

## 20. Phase 14: document snapshots

Decided (2026-12-22): Phase 14 is **document snapshots**: the documents layer's view of a snapshot (collections, gets, scans and queries, with indexes), kept while writes go on, and backups of a documents database from one. As before, the choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### How it works

* **A document snapshot is a key-value snapshot** (Phase 13) **and the collections as they stood when it was taken**: each one's name, document count, next number id and declared index paths. They are copied from the docs handle when the snapshot is taken *(default)*: memory per collection, not per document. Working them out later from the preimages would cost nothing up front, but every call would pay for it.
* **Documents are keys**, `00 'd'` *name* `00` *id* (docs/FORMAT.md). So:
  * a get is `hxq_snap_get` of that key;
  * a scan is the snapshot's ordered prefix iteration over `00 'd'` *name* `00` (milestone 36), in id order, reading only the collection's keys.
* **A query without an index** runs over that scan: the same filter, order, offset and limit as `hxq_query_open`, so it gives what the same query gave on the database at the moment.
* **A query with an index** (milestone 38) merges two sources, as ordered snapshot iteration does:
  * **the index as it is now**, for the documents unchanged since the snapshot. An index entry is a value key and a record offset. The entry belongs to the snapshot if the document's key has no preimage, since the record it points at is then the snapshot's;
  * **the documents changed since**, which the snapshot's preimages in key order list (the prefix of the collection). Each is read as the snapshot had it, given its value key, and sorted.
  * The merge goes in value-key order. A streaming cursor seeks the index again from the last (value key, offset) it gave at every step, so writes between steps are safe. Indexes only choose candidates: the filter decides. So an index declared or dropped since the snapshot changes nothing but speed: the planner uses the indexes built now, and a snapshot never builds one *(default)*.
* **Snapshot cursors never make writes busy.** A database cursor does, because it walks state that writes change; a snapshot's does not.

### Rules *(default)*

* `hxq_docs_snapshot` is `HXQ_E_BUSY` inside a documents transaction, as `hxq_snapshot` is inside a transaction. It returns `HXQ_E_NOMEM` while the docs handle has collections still to learn (as its other calls do).
* **While a document snapshot is open:**
  * document writes, transactions and syncs work, and so do the handle's own cursors;
  * `hxq_docs_close`, `hxq_docs_compact*` and `hxq_docs_refresh` are `HXQ_E_BUSY` (the key-value rules already say so for compaction, close and refresh);
  * `hxq_dsnap_close` is `HXQ_E_BUSY` while one of its cursors is open.
* Queries are made by the docs handle (`hxq_query_new`, `hxq_query_parse`) and opened on either; a query is not changed while a snapshot cursor uses it.

### The API

```c
typedef struct hxq_dsnap hxq_dsnap;
hxq_status hxq_docs_snapshot(hxq_docs *docs, hxq_dsnap **out);
hxq_status hxq_dsnap_close(hxq_dsnap *s);
hxq_snap  *hxq_dsnap_kv(hxq_dsnap *s);   /* its key-value snapshot: hxq_snap_pos, gets */
hxq_status hxq_dsnap_coll_info(hxq_dsnap *s, const char *name, uint64_t *count);
hxq_status hxq_dsnap_coll_at(hxq_dsnap *s, uint32_t i, const char **name, uint64_t *count);
hxq_status hxq_dsnap_index_at(hxq_dsnap *s, const char *coll, uint32_t i, const char **path);
hxq_status hxq_dsnap_doc_get(hxq_dsnap *s, const char *coll, const void *id, uint32_t idlen,
                             void **doc, size_t *len);
hxq_status hxq_dsnap_doc_get_json(hxq_dsnap *s, const char *coll, const void *id, uint32_t idlen,
                                  char **json, size_t *len);
hxq_status hxq_dsnap_scan(hxq_dsnap *s, const char *coll, hxq_cursor **out);
hxq_status hxq_dsnap_query_open(hxq_dsnap *s, const char *coll, hxq_query *q, hxq_cursor **out);
/* milestone 38: a copy with the documents' checkpoint section */
hxq_status hxq_dsnap_copy_to(hxq_dsnap *s, const hxq_storage *dst);
hxq_status hxq_dsnap_copy_begin(hxq_dsnap *s, const hxq_storage *dst);
hxq_status hxq_dsnap_copy_step(hxq_dsnap *s, uint64_t budget, int *done);
hxq_status hxq_dsnap_copy_abort(hxq_dsnap *s);
```

Cursors are the existing `hxq_cursor` (`hxq_cursor_next`, `hxq_cursor_close`); documents from `hxq_dsnap_doc_get*` are freed with `hxq_doc_free` on the docs handle.

### Milestones (each a separate commit)

37. **Document snapshots**: taking one (the collections copied), the collection and index listings, gets, scans, and queries planned without indexes; the rules. The query model now in `tests/query.c` moves to `tests/query_model.h`, so both suites check against it. Tests (`tests/docsnap.c`, a docs build only):
    * random documents (`tests/doc_gen.h`) written, replaced and deleted, collections created and dropped, indexes declared and dropped, in transactions committed and rolled back, with several document snapshots open: each equals a model of its moment, by listing, get, scan, and random filters and orders checked against the query model, all along;
    * a snapshot cursor read with writes after each document;
    * the rules;
    * every allocation failing.

    Done. Document snapshots are in `src/hxq_doc.c`, their cursors in `src/hxq_query.c` (the same `hxq_cursor`, with a snapshot to read from). Changes and findings:
    * **The collections are copied as a transaction saves them**: the copy `hxq_docs_begin` takes for a rollback (names, counts, next ids, index paths, nothing built) now also serves the snapshot.
    * **A snapshot cursor is a database cursor with a different source**: its collection comes from the snapshot's table, its scan from the snapshot's ordered prefix iterator, and a sorted result's document from `hxq_snap_get`. It counts against the snapshot, not the docs handle, so writes and transactions go on while it is open. Its plan never takes an index (until milestone 38).
    * **The rules came almost free**: compaction and a shared reader's refresh were already `HXQ_E_BUSY` under the key-value snapshot. Only `hxq_docs_close` (the snapshot points at the handle) and taking one in a transaction needed checks of their own.
    * **The query model moved to `tests/query_model.h`**: the pool of values, the random documents and filters, their QL text and the model's verdicts and orders. Its set function takes the documents to judge, so a suite can keep a model per moment.

    Tests:
    * `tests/docsnap.c` (5):
      * up to three snapshots open over 40 rounds of random writes (documents put and deleted, a second collection filled and dropped, indexes declared and dropped, a third of the transactions rolled back): each checked after every round by its collections and counts, index declarations, every get (CBOR and JSON), its scans (one collection maybe dropped since), and six random queries (filters, orders, limits, offsets, and the same in the QL);
      * a scan, a streamed query and a sorted one read with writes and transactions after every document;
      * the rules, and a shared reader whose refresh waits for its snapshot;
      * every allocation failing (87 points, from each and alone).

    Mutation checks: 14 of 17 planted bugs caught; one of them (a snapshot taken without first learning a shared reader's stale collections) only after `tests/docshared.c` took snapshots in its allocation-failure runs. The three that survive cannot change a result:
    * no check for a documents transaction: the key-value snapshot inside it is `HXQ_E_BUSY` anyway;
    * a get not checking that the snapshot had the collection: a collection it did not have has no keys in it;
    * a scan's prefix without its closing `00`: candidates outside the collection are passed over anyway, so it only reads more.
38. **Indexed snapshot queries and backups**:
    * the planner's index plans on a snapshot (the merge above), in each mode (stream, sorted, grouped): every query of the random tests run again with every path indexed must give the same results;
    * `hxq_dsnap_copy_*`: the key-value copy, with the checkpoint's documents section written from the snapshot's collections, so a docs open of the copy starts from it;
    * the tool's `backup` attaches a docs handle again and copies through it.
    * Tests:
      * `tests/docsnap.c`: indexed and unindexed results equal, through writes between cursor steps; a copy whose docs open from its section equals one that learned everything; a replica from a synced copy;
      * `tests/crash.c`: a document copy cut by a power cut;
      * `tests/tool.c`: a backup of documents.

    Done. Changes and findings:
    * **A snapshot query on an index takes all its candidates when it opens** (the plan above had it seek the index again at every step). The index is the database's, and a write between steps may drop it, or drop its collection, and free it. So the cursor never holds on to it: it walks the ranges once, then the changed documents, and sorts what matched (by id when there is no order). The memory is that of an ordered query.
    * **The index gives only documents unchanged since the snapshot**: an entry is skipped when the snapshot has a preimage of its key. The changed ones come from an ordered snapshot iterator that walks only the preimages of the collection's prefix, as they were. The filter decides on both, so a changed document outside the index's ranges costs a read, never a wrong answer.
    * **Only indexes built now are used, of the collection as it is now**; a snapshot never builds one. An index declared since the snapshot can serve it, and one dropped since cannot.
    * **Checkpoints take their section from the caller**: `ckpt_write` gets a section function instead of a flag. The store passes its docs handle's (while one is attached), a document snapshot's copy its own, which encodes the snapshot's collections with the same writer.
    * **The tool's `backup`** attaches a docs handle again, and copies through a document snapshot.

    Tests:
    * `tests/docsnap.c` (now 6): the random runs build the declared indexes three rounds in four (392 of 666 snapshot queries planned on one), and the allocation-failure runs query on one too; a snapshot query that builds nothing; a cursor on an index that reads on after its index and collection are dropped; ten snapshots each copied twice (once in steps with writes between), one copy opened from its collections and the other reading everything, both the snapshot (number ids to come included), the synced ones replicated on to the database; a copy under allocation failure.
    * `tests/crash.c`: 800 document copies with the power cut after a random step: a finished copy opens as the snapshot from its collections, and the same reading everything; one cut short holds only the snapshot's documents.
    * `tests/tool.c`: a backup of documents gives the same collections, indexes and queries, and number ids go on from the source's.
    * `tests/docckpt.c`: a documents compaction's checkpoint carries the collections.

    Mutation checks: all 13 planted bugs caught, three of them only after tests were added for them:
    * a documents compaction whose checkpoint dropped the collections: `tests/docckpt.c` now reopens after one, and number ids must not go back;
    * the tool's backup without the collections: its test now deletes the top number id after a checkpoint, which only the copy's collections remember;
    * `hxq_dsnap_copy_to` leaving a failed copy in progress: the allocation-failure runs now check that dst is empty and no copy is going.

Not in this phase: writes through a snapshot, a snapshot that builds indexes of its own, and snapshots kept across a close.

## 21. Phase 15: key expiry

Decided (2026-12-22): Phase 15 is **key expiry**: puts that carry an expiry time, after which the key reads as absent everywhere, until a purge turns it into a real delete (which the feed, replicas and snapshots then see) or a compaction leaves it out. For caches, sessions and readings that are worthless after a while, on devices that cannot afford a sweep of their own. As before, the choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### Time

* **The library has no clock** (no OS headers outside the adapters). The caller gives one: `hxq_options.clock`, a function `uint64_t (*)(void *ctx)` with `clock_ctx`, returning the time now in units of the caller's choosing (milliseconds since an epoch, seconds since boot: hxql only compares). An expiry is an absolute time in the same units.
* **Expired means `clock() >= expires`**, evaluated when a read looks at the key *(default)*. A handle without a clock never treats anything as expired, and refuses expiring puts (`HXQ_E_INVALID`).
* **Time can go backwards** (a clock reset): a key that read as expired reads as live again until it is purged. hxql never writes anything because of an expiry except in a purge or a compaction.

### The format: 6.0, only for databases that expire

* **Why a major**: the mark is a record flag, and every reader before 6.0 refuses an unknown flag bit (5.0 accepts only bit 0). So **6.0**, made as 5.0 was:
  * a new database opened with a clock is created as 6.0;
  * an existing older database refuses expiring puts (`HXQ_E_FORMAT`) until a compaction with a clock rewrites it as 6.0;
  * hxql reads 1.0 to 6.0. A 6.0 database without expiring records is otherwise the 5.0 layout (compression keeps its bit).
* **The record**: flags bit 1 on a PUT means the stored value starts with the expiry, a u64 little-endian, then the value as it would be stored without it (compressed, bit 0, or not). `vlen` and the CRC cover all of it, as ever. Bit 1 on a record that is not a PUT, or a PUT too short for the 8 bytes, is corrupt.

### Reading

* **Every read path hides an expired key**: `hxq_get`, `hxq_get_alloc`, `hxq_exists`, plain, range and prefix iterators, snapshots (their gets, iterators and copies), the documents layer through them, and the tool. A length reported is the value's own, without the 8 bytes.
* **`hxq_count` counts keys an expired put still holds**, until a purge or a compaction removes them *(default)*: counting exactly would mean reading every expiring record at every count. `hxq_stats` gains `expiring` (live keys with an expiry, expired or not), kept by every write from what the index knows.
* **The expiry of a key**: `hxq_expires(db, key, klen, &at)` gives it (`HXQ_NOT_FOUND` with none, or an absent or expired key).

### Writing

* `hxq_put_expiring(db, key, klen, val, vlen, expires)`: a put with an expiry (in a transaction too). A plain `hxq_put` of the same key replaces it with one that never expires.
* **Compaction leaves expired records out**, as it does deleted ones: the copy has fewer keys, and its feed starts afresh (a new epoch) as always.
* **The change feed carries the expiry**: `hxq_change` gains `expires` (0: none). `hxq_apply` stores it (a replica must be 6.0, or the change is `HXQ_E_FORMAT`), so a replica hides what its primary hides, by its own clock.

### Purging (milestone 40)

* **`hxq_purge_step(db, budget, &purged, &done)`** walks the log from where the last step stopped, `budget` bytes at a time, as an incremental compaction does, and writes a DELETE for each expired key whose live record it meets. So the feed, replicas, snapshots and `hxq_count` see expiry as ordinary deletes. A pass ends at the log's end (`*done`); the next begins at its start.
* **Automatic purging** *(default)*: `hxq_options.purge_step_bytes`, a step of that budget after every put and delete, as `compact_step_bytes` does.
* `hxq_stats` gains `purged` (keys this handle deleted by purging).

### The tool

* `put --expires T` (an absolute time) and `--ttl N` (now plus N), with the tool's clock in seconds since 1970 *(default)*; `purge`; `info` shows the format and the expiring keys; `dump` writes each key's expiry and `load` keeps it.

### Milestones (each a separate commit)

39. **Expiring keys**: format 6.0, the clock, `hxq_put_expiring`, `hxq_expires`, every read path hiding expired keys, `expiring` in the stats, compaction dropping expired records (and converting to 6.0), the feed and `hxq_apply` carrying expiry; the tool's `--expires`, `--ttl`, `dump` and `load`. Tests (`tests/expire.c`):
    * a model with a test clock moved forwards and backwards, random puts with and without expiry, deletes, transactions (some rolled back): every read path against the model after every step, plain and compressed;
    * compaction (in steps) drops exactly the expired keys of its moment;
    * a replica hides what its primary hides;
    * the rules (no clock, an old format, arguments);
    * `tests/format.c`: 6.0 pinned bytes, and older readers' refusal; `tests/crash.c` and `tests/nomem.c` with expiring puts.

    Done. Changes and findings:
    * **No `expiring` stat** (the plan had one): counting exactly means knowing, at every overwrite and delete, whether the record it replaces expires. That is a read of the old header per write, or a bit in every index entry and checkpoint entry, and an open from a checkpoint reads no headers. The tool's `info` counts the keys that expire by walking them instead.
    * **`hxq_expires` gives 0 for a key that never expires**, and `HXQ_NOT_FOUND` only for one that is absent or has expired (the plan had `HXQ_NOT_FOUND` for both).
    * **Every value read goes through two functions** (`value_len`, `read_value`), so the 8-byte prefix needed handling only there, in the compaction's rewrite, and in the encoder, which now takes a prefix (`hxq__record_encode_pre`) so the value is never copied to put its expiry in front.
    * **Hiding checks the CRC first**: a key whose expiry bytes say it has expired is hidden only after its record's CRC holds, so damage never just makes a key vanish.
    * **Two bugs that the model test found:**
      * an incremental compaction that had copied a key's older value, then met a newer PUT of it that had already expired, left the older value in the copy: it came back to life. The compaction now writes a DELETE for it in the copy;
      * a replica's reset (a full copy after the primary compacted) found the keys to delete with an iterator, which hides expired keys: they stayed, and came back when the clock went back. The reset now walks every record (`hxq__iter_open_all`).
    * **The compaction's final check** (the copy holds every live key) allows for the keys it left out as expired: copied keys ≤ live keys ≤ copied + left out.
    * **The tool** has no clock unless asked (`--clock`, or `--now`, `--expires`, `--ttl`), so it keeps making 4.1 databases; it reopens a 6.0 one with its clock, so expired keys are hidden there.
    * **A replica of a primary whose keys expire needs a clock** (`HXQ_E_INVALID` from the change otherwise), and so does the database a dump with expiries is loaded into.

    Tests:
    * `tests/expire.c` (6): two runs of 80 rounds (plain and compressed) of random puts, a third of them expiring (some already past), deletes, transactions (a third rolled back), the clock moved forwards and back, a snapshot open now and then, a replica caught up after every round, and 16 compactions (half in steps with writes between): get, get_alloc, exists, expires, count, and plain, range, reverse and prefix iteration against the model after every round, the snapshot against its own, and the replica's expiries against the primary's; a snapshot's copy; the rules; damage under an expiry reported, not hidden; every allocation failing (48 points) in expiring puts and a converting compaction.
    * `tests/format.c`: the 6.0 header and an expiring record pinned (`a_database_with_a_clock_writes_it` writes exactly them), and the refusals: 5.0 and older readers, short values, unknown flags, a flag on a DELETE.
    * `tests/crash.c`: 2,000 runs of expiring puts and deletes with the power cut: the database comes back as one of the states from the last sync on, expiries included.
    * `tests/nomem.c`: its compressed runs have a clock now, and put odd keys with an expiry.
    * `tests/tool.c`: `--ttl`, `--expires`, `--now`, `--clock`, `info`, `dump` and `load`, `feed` and `apply`, a conversion by compaction, a compaction leaving the expired out.

    Mutation checks: all 23 planted bugs caught, one only after a test was added for it: hiding an expired record without checking its CRC (`damage_is_not_hidden` damages one's value after a checkpoint, and both a live and an expired read must say corrupt).
40. **Purging**: `hxq_purge_step`, automatic purging, `purged` in the stats, the tool's `purge`. Tests: purges in steps between random writes, against the model (count exact after a whole pass); the deletes in the feed and on a replica; snapshots taken before a purge still seeing the purged keys as they were (live or expired, by the clock); `tests/crash.c` cuts the power in the middle of a pass.

    Done. Purging is in `src/hxq_db.c`, beside the automatic compaction steps. Changes and findings:
    * **A step deletes a key only at its own record**: the key's index entry must point at the expiring PUT the walk is on. A key written again, or deleted, since is left alone; the walk meets its newer record later.
    * **The walk's position survives what moves the log**: a rollback that cuts below it pulls it back to the cut (a record's start); a compaction (a new epoch) starts the walk at the copy's start. A pass that finishes may have begun part way: a pass begun at the start has seen every record (the tests run two to be sure).
    * **The purge's deletes run no automatic steps of their own**: no purge inside a purge, and no compaction finishing (and moving the log) under it.
    * **A failure stops at the record** (a delete that cannot record a snapshot's preimage, say): the next step tries it again.
    * **The tool's `purge`** runs one pass; on a database before 6.0 it purges nothing.

    Tests:
    * `tests/expire.c` (now 11): purge steps of random budgets between random writes, the model following each step (the records left, read with an iterator that shows expired keys: only expired ones may go), a whole pass every fourth round (then `hxq_count` is exactly the visible keys), compactions between passes, and a replica following the feed, deletes and all; a snapshot that keeps a purged key; automatic purging over 2,000 short-lived keys; the rules (no clock, a transaction, an iterator, a rollback below the walk, the budget kept, a walk across compactions); every allocation failing in steps with a snapshot open.
    * `tests/crash.c`: 2,000 purges cut by a power cut: the visible keys exactly, the count between them and the records, and a pass after finishing the job.
    * `tests/tool.c`: `purge` by a given clock and by the real one, a pass of many steps, its deletes in the feed, and a 4.1 database.

    Mutation checks: 10 of 13 planted bugs caught, three of them only after tests were added for them (a walk left part way across a compaction, a step that ignores its budget, the tool's pass stopping after one step: its steps are 4 KiB now, and a test purges 300 keys). The three that survive cannot change a result:
    * not pulling the walk back at a rollback: no purge runs in a transaction, so no rollback cuts below the walk (it stays, as a guard);
    * a SYNC record's size taken from its header instead of the handle's marker size: in a 6.0 log they are the same;
    * automatic purging inside a transaction: the purge refuses it (`HXQ_E_BUSY`) itself.

Not in this phase: expiry for documents (a document's own TTL), relative expiry stored in the record, and a purge that finds expired keys without walking the log (an index of expiry times).

## 22. Phase 16: namespaces

Decided (2026-12-22): Phase 16 is **namespaces**: several independent keyspaces in one database, opened by name, each with the key-value API of its own (gets, puts, expiry, iteration, a count), and one log, one sync and one transaction across them all. For an application that keeps settings, sessions and a cache apart without three files. As before, the choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### How it works

* **A convention over keys** *(default)*, as the documents layer is: no new record type, and no format change. A namespace's key *k* is stored as `00 6E` (`"n"`) *name* `00` *k*. The key-value API already refuses keys that start with `00`, so nothing else writes there.
  * *name*: 1 to 255 bytes, none of them `00`.
  * The whole key must fit the database's `max_key_len` (`HXQ_E_TOO_LARGE` otherwise).
* **So everything below the key works as it is**: transactions (one across namespaces), syncs, checkpoints, the change feed and replicas, snapshots and their copies, compaction, expiry and purging, compression.
* **A namespace exists while it has a key.** There is nothing to create, and no metadata.
* **Iteration in a namespace is in key order**, on the database's ordered index (Phase 9: built when first wanted), over the namespace's prefix. Keys come back without the prefix.
* **Counts** *(default)*: a namespace's count is the number of its keys in the ordered index, counted when asked. The answer is kept until the next write, so asking twice costs once. Like `hxq_count`, it counts keys whose expired records are still there.
* **The default namespace** is the plain keys, as before. `hxq_count` still counts every key: plain, namespaces' and documents'.

### The API

```c
typedef struct hxq_ns hxq_ns;
hxq_status hxq_ns_open(hxq_db *db, const char *name, hxq_ns **out); /* a handle: memory only */
void       hxq_ns_close(hxq_ns *ns);
hxq_status hxq_ns_put(hxq_ns *ns, const void *key, uint32_t klen, const void *val, uint32_t vlen);
hxq_status hxq_ns_put_expiring(hxq_ns *ns, ..., uint64_t expires);
hxq_status hxq_ns_get(hxq_ns *ns, const void *key, uint32_t klen, void *buf, uint32_t cap, uint32_t *vlen);
hxq_status hxq_ns_get_alloc(hxq_ns *ns, const void *key, uint32_t klen, void **val, uint32_t *vlen);
hxq_status hxq_ns_exists(hxq_ns *ns, const void *key, uint32_t klen);
hxq_status hxq_ns_expires(hxq_ns *ns, const void *key, uint32_t klen, uint64_t *at);
hxq_status hxq_ns_delete(hxq_ns *ns, const void *key, uint32_t klen);
hxq_status hxq_ns_count(hxq_ns *ns, uint64_t *count);
hxq_status hxq_ns_iter_open_range(hxq_ns *ns, lo, lolen, hi, hilen, flags, hxq_iter **out);
hxq_status hxq_ns_iter_open_prefix(hxq_ns *ns, prefix, plen, flags, hxq_iter **out);
hxq_status hxq_ns_drop(hxq_ns *ns);                   /* every key, in one transaction */
hxq_status hxq_ns_at(hxq_db *db, uint32_t i, char *name, uint32_t cap, uint64_t *count); /* the i-th by name */
```

Iterators are the existing `hxq_iter` (`hxq_iter_next`, `_value`, `_seek`, `_close`), giving the keys without the namespace's prefix. While one is open, writes are `HXQ_E_BUSY`, as ever. An `hxq_ns` handle holds no state the database depends on. Closing the database while handles are open is `HXQ_E_BUSY` *(default)*, so a handle never outlives its database.

### Milestones (each a separate commit)

41. **Namespaces**: the key layout (FORMAT.md: a convention over the records), the handle, puts, gets, deletes and expiry, iteration in key order, counts, listing, and drop. Tests (`tests/ns.c`):
    * several namespaces, the default one and documents side by side, through random writes, deletes, expiring puts, transactions (some rolled back), syncs, reopens and compactions: each namespace against a model of its own, by every read, count and iteration (forwards, backwards, ranges, prefixes, seeks), and the listing;
    * names and keys at their limits (255-byte names, keys that just fit `max_key_len`, bytes `00` and `FF` inside keys);
    * a drop, rolled back with its transaction, and committed;
    * a replica that replicates every namespace;
    * the rules, and every allocation failing (with the script in `tests/nomem.c` writing to a namespace).

    Done. Namespaces are `src/hxq_ns.c`, on the raw key paths of `src/hxq_db.c`. Changes and findings:
    * **An iterator can give its keys without a prefix** (`hxq__iter_strip`): the namespace's iterators are the database's ordered ones over its range, and a seek puts the prefix back in front of the key it is given (taken from the iterator's lower bound, which always starts with it).
    * **Counts are a walk of the ordered index between two seeks**, with no record read. A count is kept with what the log held when it was taken: a generation the store moves at every append and every cut, the end and the epoch. Any write, rollback, compaction or refresh makes it count again.
    * **Listing and drop see expired keys too**, as counts do: a namespace whose keys have all expired still exists until they are purged. Ordered iterators gained the same switch the plain one has (`hxq__iter_show_all`).
    * **A drop is a transaction of its own, or part of the one open**: its keys are gathered a chunk at a time with an iterator, which is closed before they are deleted.
    * **Plain transactions wait while a docs handle is attached** (as they did): the test attaches one only to look at its collection between rounds.

    Tests:
    * `tests/ns.c` (5): three namespaces (one with a 255-byte name), the default one and a document collection, over 60 rounds of random puts (a third expiring), deletes, transactions (a third rolled back, some with drops in them), drops of their own and the clock moving, a reopen and a compaction every ten rounds: every key by get, get_alloc, exists and expires, the count, and iteration forwards, backwards, over a range, two prefixes (one all FF) and seeks both ways, against each one's model after every round; the listing; a replica of them all; the limits (a 255-byte name, keys that just fit `max_key_len`, one that leaves no room for a key, names that share a start, "q" beside "q\x01", a count across a rollback); the rules (a handle keeps `hxq_close` busy, an iterator keeps writes busy, read-only, arguments); a drop over many chunks, rolled back and then kept; every allocation failing (18 points, a drop of 107 keys among them).
    * `tests/nomem.c`: its script opens a namespace, writes to it, counts it, iterates it and drops it.

    Mutation checks: all 21 planted bugs caught, seven of them only after tests were added for them: a count kept past a rollback and a write that leaves the log as long as it was (three bugs: the generation not moved by appends, by cuts, or not looked at), a namespace's end that takes in "q\x01"'s keys as "q"'s, a drop that keeps what it deleted before failing (the drop now spans 107 keys, so its transaction grows mid-way), a name buffer one byte short, and a name too long for any key accepted at open.
42. **Namespaces through the rest**:
    * snapshots of a namespace (`hxq_snap_ns_get`, `_exists`, `_iter_open_range` / `_prefix`);
    * the tool: `--ns NAME` for `get`, `put`, `delete`, `keys`, `range`, `dump` and `load`, and `namespaces`, which lists them with their counts;
    * an example (`examples/kv_namespaces.c`).
    * Tests: snapshot reads against the model through writes; the tool's commands; `tests/crash.c` with writes to namespaces.

    Done. Changes and findings:
    * **Snapshot reads of a namespace** are the snapshot's own calls on the namespace's keys, built in the handle as its live calls are; the snapshot and the handle must be of the same database (`HXQ_E_INVALID` otherwise). `hxq_snap_ns_get_alloc` joined the four the plan named.
    * **The tool** opens a handle when given `--ns`, for the seven commands that take one (any other is a usage error), and routes puts, gets, deletes, expiries, iteration and loading through it. Inside a namespace a key may start with `00`: only the database's own listing leaves those out. `namespaces` lists names (escaped as keys are) and counts.
    * **The example** keeps settings, sessions that expire (purged after a while) and a cache that is dropped whole.

    Tests:
    * `tests/ns.c` (5): a snapshot held over rounds of writes, transactions and drops, each namespace in it checked against its moment's model by get, get_alloc, exists, a range (reverse) and a prefix; a snapshot of another database refused.
    * `tests/crash.c`: 2,000 runs of writes to two namespaces and the default one, single and in transactions across them, with the power cut: the database comes back as a state from the last sync on, at a transaction's edge (counts included).
    * `tests/tool.c`: `--ns` with get, put, delete, keys (forwards, backwards, a key starting `00`), range, dump and load into another database's namespace, expiry in one, `namespaces`, and the usage errors.

    Mutation checks: all 10 planted bugs caught, one only after a test was added for it (the tool leaving out a namespace's keys that start with `00`).

Not in this phase: a feed or a replica of one namespace alone, per-namespace limits or options, and namespaces inside the documents layer (collections are its own).

## 23. Phase 17: indexes in checkpoints

Decided (2026-12-22): Phase 17 is **secondary indexes saved in checkpoints**. A documents open that starts from a checkpoint (Phase 6) already learns its collections without reading every key; its declared indexes are still built when a query first wants them, by reading and parsing every document of the collection. Saved with the collections, a built index comes back at open from the checkpoint, and only the documents written after it are read. On a device with thousands of documents that is the difference between a fast first query and a slow one. As before, the choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### Why a format step

* **The documents section cannot grow as it is.** A reader parses the section to its exact end, and anything it does not know makes the docs open fail as corrupt. An older hxql would then refuse the documents of a database a newer one checkpointed. A minor version may only add what older readers can skip, so this is a major: **7.0**, made as 5.0 and 6.0 were.
  * **Only when asked** *(default)*: `HXQ_OPEN_SAVE_INDEXES` creates a new database as 7.0, and a compaction with it converts an older one.
  * A 7.0 database is 6.0's layout with the section's second form allowed. Without the flag, a 7.0 database is still written as it is: its checkpoints keep saving indexes.
  * hxql reads 1.0 to 7.0.
* **The section's second form** (7.0): each collection's entry may have a sixth element, an array with one item per declared index, in the order of the declarations: `null` for an index not built, or a byte string of its entries. Each entry is 24 bytes: the 16-byte value key, then the document's record offset (u64, little-endian), in the index's order. A reader of 7.0 accepts entries of 5 elements or 6.

### Saving and loading

* **A checkpoint of the store saves the indexes built then** (the docs handle's, when one is attached, as the section is now). Their offsets are records of that log.
* **A compaction's copy, and a snapshot's copy, save none** (`null`): the copy's offsets are not the old log's. A compaction unbuilds the indexes anyway, and the next checkpoint after them saves them again once built *(default)*.
  * Mapping offsets through the copy would save the rebuild; it is not in this phase.
* **A docs open from a checkpoint** builds each saved index from its entries, reading no document. It then applies the records after the checkpoint (the store's notes) as it already does for collections, and a refresh does for indexes: each document written or deleted since moves its entries.
  * An entry that is not a document of its collection where it says makes the open learn everything again, never use it.
* **Cost**: 24 bytes per entry per built index in every checkpoint, which the checkpoint's size rule (twice the last one) already paces. `hxq_stats` is unchanged; `hxq_docs` gains nothing public but the flag's effect.

### Milestones (each a separate commit)

43. **Saved indexes**: format 7.0 (`HXQ_OPEN_SAVE_INDEXES`, conversion by compaction), the section's second form (FORMAT.md, pinned bytes in `tests/format.c`), saving at store checkpoints, nothing saved by copies, loading at docs open with the notes applied after. Tests (`tests/docckpt.c`):
    * a docs open from a checkpoint with saved indexes gives exactly what learning everything gives: collections, counts, declarations, and every random query's results with the loaded indexes, through writes, deletes, index drops and declarations, transactions and compactions after the checkpoint;
    * the open reads no document a saved index covers: the bytes read, counted, stay under the documents' size;
    * damage: an entry that points elsewhere makes the open learn everything again (and say so in the result: none of its indexes from the section);
    * `tests/crash.c` with saved indexes, and every allocation failing at open.

    Done. Saving and loading are in `src/hxq_doc.c` (the section) and `src/hxq_dindex.c` (the entries). Changes and findings:
    * **Entries the open does not trust are not used, and the open goes on** (the plan had it learn everything again): saved entries out of order, torn, or with an offset outside [the header, the checkpoint) leave that index unbuilt, to be built when a query wants it. The section is under the checkpoint record's CRC, so only a writer's bug could make one; the checks are structural, and an entry that passes them but is wrong would show as `HXQ_E_CORRUPT` when a query reads it, as any disagreement of an index and the store does.
    * **A compaction's checkpoint saves no index**: the store marks the section it asks for as a copy's (`hxq__db_section_is_copy`), and the docs layer writes `null` for each index. The next checkpoint of the new log saves them once built again.
    * **The records after the checkpoint move the loaded entries** through the same path a shared reader's refresh uses (each document's old and new value keys), so nothing new was needed there.
    * **The open reads the section twice** (the store reads the checkpoint, the docs layer its section): 24 bytes an entry, twice. Reading it once is left for later (done in milestone 46).

    Tests:
    * `tests/docckpt.c` (now 14): eight runs of 1,200 random steps (documents, index declarations and drops, collections, transactions, compactions) with the writer's queries building indexes, a fast open every 60 steps compared with a full read (views, ids) and every loaded index compared entry by entry with one built from the documents (186 loaded); the bytes read by an open and an indexed query, against building the index (145 KB to 372 KB); bad entries refused; the section's second form pinned; a conversion by compaction (and nothing saved by its own checkpoint); every allocation failing at an open that loads.
    * `tests/crash.c`: half of the documents' power-cut runs save their index, and the index order is checked after each cut.
    * `tests/format.c` and `tests/kv.c`: 7 reads, 8 is the newer major refused.

    Mutation checks: 13 of 14 planted bugs caught. The one that survives is the check that a collection's saved indexes are as many as its declarations: no writer of hxql makes a section where they differ, and the section is under its checkpoint's CRC; it stays, as a guard against a foreign writer.
    * Two older tests used flag `0x100` as the unknown one; they use `0x200` now.
44. **Saved indexes through the rest**:
    * a shared reader's refresh that finds a newer checkpoint after the writer compacted (it learns everything again) loads the saved indexes too;
    * the tool: `--save-indexes`, `info` saying which indexes were loaded from the checkpoint, and `check` comparing each saved index with one built from the documents;
    * `tests/docshared.c` and `tests/tool.c`.

    Done. Changes and findings:
    * **A refresh to a compacted file learns as an open does.** The store's switch to the new file (`switch_file`) now keeps that open's checkpoint section and its notes of what followed, and says so (`*changed` 2). The docs handle then loads the collections from the section, with its saved indexes, and applies the notes, as `hxq_docs_open` does. A section that does not load falls back to reading every key.
    * **A compaction's own checkpoint saves no index**, so a refresh straight after one loads none. The writer's next checkpoint, once its indexes are built again, saves them, and the reader's next refresh to a compacted file loads those.
    * **The tool needed three public calls**, since it uses only the public API:
      * `hxq_index_state`: built, and loaded from a checkpoint (`HXQ_INDEX_BUILT`, `HXQ_INDEX_LOADED`), with the entry count;
      * `hxq_index_build`: build a collection's declared indexes now;
      * `hxq_index_check`: compare a built index with one built from the documents.
    * **Each tool run is its own process**, so nothing a query built survives to a `checkpoint` run. On a 7.0 database the tool's `checkpoint` therefore builds every declared index first.
    * **`check` on a 7.0 database opens it a second time**, normally, from its checkpoint, and checks each index loaded from there. Its first open reads every record (`HXQ_OPEN_CHECK_ALL`), which loads no saved index.
    * **`info` and `collections` mark the loaded indexes**, as "(from the checkpoint, N entries)".
    * A build marks its index as not loaded, so the flag never outlives the entries it describes.

    Tests:
    * `tests/docshared.c`: random runs where odd seeds save indexes and the writer checkpoints after syncs and after compactions. After each refresh that follows a compaction, the loaded indexes are compared entry by entry with the writer's (14 refreshes loaded them). The allocation sweep gains a third run: a compaction, then a checkpoint saving the rebuilt indexes, then writes.
    * `tests/docckpt.c` (now 17): the three calls through declaration, build, load, writes, rollback, redeclaration and compaction; `hxq_index_check` finding a difference in the count alone, the offsets alone and the keys alone; every allocation failing in a build and a check.
    * `tests/tool.c`: `--save-indexes`, `checkpoint`, `collections`, `info`, `check`, `--shared`, and a conversion by compaction. `check` fails on a checkpoint whose two indexes were saved holding each other's entries.

    Mutation checks: 21 of 23 planted bugs caught. Two survive:
    * keeping the new file's notes after a plain `hxq_refresh`: they are true of the store, and the next refresh drops them;
    * the refresh's fallback when the section does not load: the section is under its checkpoint's CRC, so only a writer's bug could reach it.

Not in this phase: mapping offsets through a compaction, saving indexes in a snapshot's copy, and saving the ordered index of keys (Phase 9's, which is built from the key index without reading values).

## 24. Phase 18: indexes kept through compactions

Decided (2026-12-22): Phase 18 is **saved indexes kept by compactions**. Since Phase 17, a checkpoint keeps the documents' built indexes, but a compaction throws them away: its copy moves every record, the indexes' offsets are the old log's, and its own checkpoint saves none (`null`). After every compaction the first query of each indexed collection reads and parses all of its documents again, and so does a shared reader's after its refresh. This phase maps the indexes through the compaction instead. As before, the choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### No format step

* The copy's checkpoint uses the section's second form (7.0) as any checkpoint does, with offsets in the copy. Nothing new is written, and older 7.0 readers read it.

### Mapping

* **When**: as the compaction finishes (`cp_finish`), the old log, its key index and the copy's key index all exist. For each built index, each entry (value key, old offset) is mapped to the new offset:
  * read the key of the record at the old offset (its header and key only, never the document);
  * find that key in the copy's index.
  
  This is the same in whole and stepped compactions: writes between steps keep the indexes up to date on the old log, and the copy catches up with them before it finishes.
* **Order**: entries order by value key, then offset. Within one value key, new offsets may not keep the old order, so each mapped index is built anew (inserts into a fresh index), not rewritten in place.
* **The copy's checkpoint saves the mapped entries** (the section function writes them when the store marks the section a copy's, where it writes `null` now). After the switch, the docs handle keeps the mapped indexes, built, instead of unbuilding them. `hxq_index_state` says built, not loaded.
* **Nothing goes wrong for an index**:
  * a key that is not in the copy, or a record that is not a document of its collection, leaves that index unbuilt and saved as `null` (a bug's trace, never a wrong index);
  * running out of memory while mapping does the same for that index *(default)*. The compaction itself never fails for an index.
  * A compaction that fails, or is aborted, frees the mapped indexes and leaves the old ones as they were.
* **Every compaction**: `hxq_docs_compact`, `_compact_to` (the flash image's other bank), and the stepped `_begin`, `_begin_to` and `_step`; on a file, RAM and a custom storage.
  * A copy that saves no indexes (before 7.0) maps nothing: its indexes are unbuilt as now *(default)*. A compaction that converts a database to 7.0 maps them, and its copy's checkpoint is the first to save them.
* **Cost**: a key read (header and key) per entry, against reading and parsing every document of each indexed collection; memory for the mapped copy of each index until the switch.

### Milestones (each a separate commit)

45. **Mapping indexes through compactions**: the mapping, saved in the copy's checkpoint, kept by the docs handle; every compaction path. Tests:
    * `tests/docckpt.c`: random runs as `saved_indexes_are_what_a_build_gives`, with compactions (whole and in steps of random budgets, writes and transactions between steps) where each index kept after a compaction, and each one loaded from the copy's checkpoint, is entry for entry the one a build from the documents gives;
    * a compaction reads no document: the bytes it reads, counted, stay under the documents' size plus the keys;
    * every allocation failing in a compaction with built indexes: the compaction succeeds or fails as before, and each index is either kept right or unbuilt;
    * a damaged mapping (a key the copy lacks, planted in a test) leaves that index unbuilt;
    * `tests/compact.c` and `tests/crash.c`: power cuts in the middle of a compaction with saved indexes, after which the open's indexes must be the build's.

    Done. The mapping is in `src/hxq_dindex.c` (`hxq__docs_ix_map`), and the store's part in `src/hxq_db.c` (`hxq__db_copy_offset`, `hxq__db_section_major`). Changes and findings:
    * **No CRC per entry.** `hxq__db_record_key` checks a record's CRC, which reads its value, so the mapping uses a new call instead. It reads the header and key, then requires the old key index to name that very record as its key's live one. A stale entry, a DELETE or garbage fails that check, and its index is not kept.
    * **Each index on its own.** Out of memory, or an entry that does not map, leaves only that index unbuilt, and saved as `null` (the plan had memory stop every index after it; no test could tell the two apart, and this is simpler).
    * **The section knows the copy's format** (`hxq__db_section_major`), so a compaction that converts a database to 7.0 saves its mapped indexes in its very first checkpoint. Before, a converted copy's section had the older form.
    * **Mapped indexes live only inside the call that finishes the compaction.** The docs layer keeps them if that call switched to the copy, and frees them otherwise, so nothing mapped outlives a failed, unfinished or aborted step.
    * **Cost, measured**: 2,000 documents, one index. A compaction read 194 KB without keeping the index and 282 KB keeping it: 44 bytes an entry (the header, the key, and the key again when the key index confirms a match), where the documents are 119 KB.
    * `tests/compact.c` was not changed: its model is of keys. The compaction paths are covered by `tests/docckpt.c` (a file, whole and in steps), the bytes test (a custom storage, `hxq_docs_compact_to`), the allocation sweep (RAM) and `tests/crash.c` (a custom storage, in steps).

    Tests:
    * `tests/docckpt.c` (now 21):
      * six random runs with 137 compactions, 61 of them in several steps with writes between. Every index built before a compaction is kept on 7.0 and none on 4.1. Each kept index (166) and each loaded again from the copy's checkpoint is checked against a build.
      * the bytes read;
      * every allocation failing in a compaction with six built indexes: it fails with all six as they were, or succeeds with each kept right or unbuilt (18 runs kept some);
      * indexes that do not map (two holding each other's entries, one with a stale offset) are neither kept nor saved, and the right one is both;
      * a conversion by compaction keeps and saves the index.
    * `tests/crash.c`: the writer's index after each stepped compaction is checked against a build (82). After each power cut, a loaded index is checked too (584, 76 of them on a compaction's copy).
    * `tests/tool.c`: `compact` now keeps the indexes it loaded.

    Mutation checks: 11 of 13 planted bugs caught. Two survive, both equivalent:
    * accepting a DELETE record at an entry's offset: the key index never names one as a key's live record;
    * keeping a mapping after a step that did not finish: the step that finishes maps everything again first.
46. **Kept indexes through the rest**:
    * a shared reader's refresh after a compaction loads the indexes from the copy's checkpoint at once (`tests/docshared.c`: every compaction now gives the reader its indexes);
    * the tool's `compact` keeps the indexes it loaded (`tests/tool.c`: `collections` after `compact` still says they are there);
    * the open reads the section once: the store hands the docs layer the bytes it already read, not their offset *(default; left for later in Phase 17)*;
    * README, FORMAT.md's note on the copy's checkpoint, AGENTS.md.

    Done. The refresh and the tool needed no code: milestone 44 made a refresh after a compaction learn as an open, and milestone 45 made the copy's checkpoint save what the compaction kept, so both only gained tests. The open's part is in `src/hxq_db.c` (`ckpt_read` keeps the bytes, `hxq__db_section_bytes` hands them over). Changes and findings:
    * **The store keeps the bytes it checked.** The open reads the checkpoint's section for its CRC into a buffer of its own instead of the scratch, and keeps it with the notes. The docs open parses it there (no copy), and dropping the notes frees it.
    * **No memory to keep it is not a failure**: the open goes on, and the docs open reads the section again as before.
    * **A first write lets it go**, so a plain key-value user of a documents database holds it only until then (a read-only open, until close). The docs open then reads it again at its offset.
    * **A refresh to a compacted file takes the temporary handle's bytes** with its notes, so the reader's rescan reads none of the section either.

    Tests:
    * `tests/docckpt.c` (now 22): the docs open reads none of the section the store's open read (counted by a storage that counts the bytes read in it), and lets the store's copy go; every allocation of both opens failing once, where only the one keeping it makes the docs open read it again, to the same collections and indexes; after a write, it is read again; a plain compaction frees it.
    * `tests/docshared.c`: the refresh right after a 7.0 compaction has every index the writer kept, each entry for entry the writer's; the allocation sweep gains a run where the compaction keeps the indexes and no checkpoint follows.
    * `tests/tool.c`: `compact 64` (in steps), after a write, keeps the indexes, and `check` and an indexed `find` agree.

    Mutation checks: 7 of 8 planted bugs caught, two only after checks were added for them (the bytes kept after the docs open used them, and freed with the wrong size by a plain compaction). The one that survives cannot change a result: a refresh to a compacted file that drops the temporary handle's bytes makes the reader read the section again.

Not in this phase: saving indexes in a snapshot's copy (it has no indexes of its own to map), and saving the ordered index of keys.

## 25. Phase 19: document expiry

Decided (2026-12-23): Phase 19 is **document expiry**: a document written with an expiry time, after which it is absent from every read of the documents layer, until a purge deletes it as an ordinary document delete (which counts, indexes, shared readers, the feed, replicas and snapshots then see). For readings, sessions and events that are worthless after a while, kept as documents to be queried. It is Phase 15's key expiry, carried up to documents: the same clock, the same record, the same purge walk. As before, the choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### Why a format step: 8.0

* **The record is 6.0's**: a document written with an expiry is an expiring PUT of its key (flags bit 1, the u64 expiry before the value). Nothing new is written.
* **But an older reader would get it wrong**: it hides an expired document from gets and scans, but not from an index's candidates, and its compaction leaves the record out while the checkpoint's counts and indexes still have it. Readers accept any minor, so this takes a major: **8.0**, "documents may expire", made as 6.0 and 7.0 were:
  * a new database opened with a clock is created as 8.0 (it was 6.0) *(default)*;
  * an older database refuses expiring document writes (`HXQ_E_FORMAT`) until a compaction with a clock rewrites it as 8.0;
  * hxql reads 1.0 to 8.0. 8.0 is 7.0 and more, so its checkpoints save the built indexes, as with `HXQ_OPEN_SAVE_INDEXES` *(default; the other way is a header flag, which older readers ignore)*.
* **Plain keys are unchanged**: `hxq_put_expiring` works on 6.0, 7.0 and 8.0 as before.

### Writing

* `hxq_doc_put_expiring(docs, coll, id, idlen, doc, len, expires)` and `hxq_doc_insert_expiring(...)`, with `_json` forms of both *(default: four calls, so readings with number ids need no id of their own)*. A plain put of the same id replaces the document with one that never expires. In a transaction too.
* `hxq_doc_expires(docs, coll, id, idlen, &at)`: 0 for a document that never expires, `HXQ_NOT_FOUND` for one that is absent or has expired (as `hxq_expires`).
* A metadata key (a collection's index declarations) never expires.
* No clock: `HXQ_E_INVALID`, as for keys.

### Reading

* **Expired means `clock() >= expires`**, when a read looks at the document, as for keys; time going back brings one back until it is purged.
* **Every read path hides an expired document**: `hxq_doc_get` and `_get_json`, scans, queries (filters, orders, limits and offsets, on an index or not), document snapshots (their gets, scans, queries and copies), shared readers, and the tool. `docs/QUERY.md` says so: an expired document is not in its collection.
* **Indexes hold expired documents until a purge** *(default)*: an index lists every document record, expired or not; a query reads each candidate's record anyway, and drops an expired one there. So a build, a saved index, a kept (mapped) index and one kept up to date write by write all agree (`hxq_index_check` stays exact), and an index still never changes a query's results.
* **Counts include expired documents until a purge** *(default)*: `hxq_coll_info` and `hxq_coll_at`, as `hxq_count` does for keys. Counting exactly would read every expiring record at every count.
* **Internal reads see everything**: a delete or an overwrite of an expired document takes its old values out of the indexes, and a refresh, a note, an index build and a compaction's mapping all read expired records as they are.

### Compaction and purging

* **A compaction keeps expired documents** *(default)*: it leaves out expired plain keys as before, but a document's record is copied, so the copy's counts and indexes (kept by mapping, milestone 45) stay whole. Only a purge removes an expired document.
* **`hxq_docs_purge_step(docs, budget, &purged, &done)`** is `hxq_purge_step` for a database with a docs handle attached: the same walk, and for each expired document whose live record it meets, a document delete through the layer (count, indexes, the feed); expired plain keys as before. `hxq_purge_step` leaves keys starting 00 alone, so it never deletes a document behind the layer's back.
* **Automatic purging**: with `purge_step_bytes`, a document write runs a docs purge step after it, as a put runs a key purge step.
* `purged` in `hxq_stats` counts documents too.

### The tool

* `doc-put` and `doc-insert` take `--expires T` and `--ttl N`, as `put` does; `doc-get` hides an expired document; `purge` purges documents too in a docs build; `export` writes `"expires": T` on a document that has one, and `import` keeps it; `info` counts the expiring documents per collection.

### Milestones (each a separate commit)

47. **Expiring documents**: format 8.0, the four calls and `hxq_doc_expires`, every read path hiding expired documents, indexes and counts holding them, compactions keeping them, internal reads seeing them; `QUERY.md`; the tool's `--expires`, `--ttl`, `export` and `import`. Tests:
    * `tests/docexpire.c` (new): a model of documents with expiries and a test clock moved both ways, through random puts (a third expiring, some already past), deletes, overwrites, index declarations and drops, transactions (some rolled back), compactions (whole and in steps) and reopens: gets, expiries, scans, counts and random queries (against `tests/query_model.h`, which learns expiry), each on a database with indexes too; a document snapshot held over rounds against its moment; every allocation failing in expiring writes;
    * `tests/query.c`: its random filters and orders over a collection with expired documents, in the QL too, with and without indexes;
    * `tests/docckpt.c`: saved and kept indexes holding expired documents are the build's, and `hxq_index_check` passes;
    * `tests/format.c`: the 8.0 header pinned, an expiring document's record, older readers refusing 8.0;
    * `tests/crash.c`: expiring documents through power cuts; `tests/tool.c`: the new flags, export and import.

    Done. The store's part is in `src/hxq_db.c` (8.0, copies keeping documents, the key purge leaving them, `hxq__db_read_live_at`), the layer's in `src/hxq_doc.c`, `src/hxq_query.c` and `src/hxq_dindex.c`. Changes and findings:
    * **Indexes, counts and drops read everything; readers do not.** The layer's iterator takes `all`: an index build, a collection's drop and the count of a full read see expired documents (the store's `hxq__iter_show_all`), a scan or a query does not. A query's index candidates are read with `hxq__db_read_live_at`, which says `HXQ_NOT_FOUND` for an expired one after its CRC holds.
    * **A write asks the key index, not `hxq_exists`**, whether its document was there: an overwrite of an expired document is not a new one for the count.
    * **A delete of an expired document deletes its record** (`HXQ_OK`), as `hxq_delete` does for a key, so the count follows.
    * **A document is a key starting 00 'd'.** A first version kept every key starting 00 through compactions, and the namespaces' model test caught it: a namespace's keys (00 'n') expire as plain keys do.
    * **A bug the expiring rounds of `tests/query.c` found:** an index entry of an expired document was passed over inside the call that gives one candidate, so a grouped order (an index's order, a group of equal keys at a time) ran on into the next group and placed its first document among the last group's. The call now gives one entry each time, an expired one as no candidate.
    * **The key purge leaves documents alone already** (planned for milestone 48): with `purge_step_bytes` it would otherwise delete expired documents behind the layer's back.
    * **A clock means 8.0, for keys too.** A 6.0 or 7.0 database compacted by a handle with a clock becomes 8.0; so does one the tool compacts, since it opens every 6.0 and later database with its clock. Old tests that expected 6.0 for a clock now expect 8.0, and `tests/format.c` pins the 8.0 header as what such a database writes.
    * `tests/docckpt.c` was not changed: `tests/docexpire.c` checks that saved and kept indexes holding expired documents are the build's (a compaction's copy, opened from its checkpoint). The expiring document's record is 6.0's, pinned already.
    * **The tool**: `doc-put` and `doc-insert` take `--expires` and `--ttl`; `find` and `export` write `"expires"` after the document, and `import` keeps it (and says `--clock` without one); `collections` and `info` count the visible documents that expire, by a scan, when the tool has a clock.

    Tests:
    * `tests/docexpire.c` (new, 6): four runs of 900 random steps (two compressed) of puts, inserts, deletes, index declarations and drops, builds, transactions (some rolled back), 130 compactions (half in steps with writes between), reopens and snapshots, the clock moved both ways: gets, expiries, counts, scans, "e"'s inserts, every built index against a build, and random queries (some in the QL; 669 on an index) against the model, a held snapshot against its moment (84 checks); the rules (a 4.1 and a 7.0 database refusing expiring documents until a compaction, a drop taking expired documents too); the key purge and a compaction keeping documents, with the copy's checkpoint; a document snapshot's copy keeping them; a shared reader; every allocation failing in expiring writes and a query (41 points).
    * `tests/query.c`: expiring rounds in both random tests (16,197 expired documents hidden across their queries, on indexes and not).
    * `tests/crash.c`: a third of the documents' power-cut runs write expiring documents (2,315), some already expired.
    * `tests/tool.c`: `expiring_documents`; `tests/format.c`, `tests/kv.c`, `tests/expire.c`: 8.0.

    Mutation checks: 15 of 16 planted bugs caught, three only after tests were added for them (a drop that leaves expired documents behind, a snapshot's copy that leaves them out, and no format check, which only a 6.0 or 7.0 database shows: the store refuses any expiry below 6.0). The one that survives cannot change a result: `hxq_doc_expires` without its collection check, since a collection that is not there has no document keys.
48. **Purging documents**: `hxq_docs_purge_step`, `hxq_purge_step` leaving documents alone, automatic purging, the tool's `purge`. Tests:
    * `tests/docexpire.c`: purge steps of random budgets between random writes, the model following (only expired documents go; after a whole pass, counts are exactly the visible documents, and every index the build's); a shared reader following the purge's deletes; a replica (its docs open) following the feed; a snapshot taken before a purge still seeing what it saw; automatic purging over many short-lived readings; every allocation failing in steps;
    * `tests/crash.c`: power cuts in the middle of a docs purge pass;
    * `tests/tool.c`: `purge` on documents;
    * README, FORMAT.md (8.0), AGENTS.md, an example (`examples/doc_readings.c`: readings that expire, purged as they go).

    Done. The walk is the store's (`hxq__purge_walk` in `src/hxq_db.c`, which `hxq_purge_step` now calls with no document function); the layer's part is `hxq_docs_purge_step` in `src/hxq_doc.c`. Changes and findings:
    * **One walk, one position.** An expired document's key goes to the layer's function, which finds its collection from the key and deletes it as `hxq_doc_delete` does (the two now share `remove_doc`: its indexes, its count, a collection with nothing left gone). So a key purge and a documents purge go on from the same place, and `purged` counts both.
    * **A whole pass means one from the log's start.** `done` ends the pass under way, which may have begun in the middle (after automatic steps); the tests, the tool and the example run to the end of the next one too. The example showed it: one `done` left the last hour's readings.
    * **Automatic purging runs after the write, not inside it.** With a docs handle attached, the store's write no longer runs a key purge step inside itself; the layer's writes (a put or an insert, a delete) and the public ones (`hxq_put`, `hxq_put_expiring`, `hxq_delete`, a namespace's put and delete) call `hxq__db_auto_purge` once they are whole, which runs the handle's step (a hook set while exactly one docs handle is attached, as the checkpoint's section is). A step inside a document write would have deleted documents while the layer was between its record and its indexes.
    * **Busy, as a write is**: a cursor open, a transaction, another docs handle attached; and as `hxq_purge_step`: a plain iterator open, read-only, no clock.
    * **The tool's `purge`** attaches the documents in a docs build and says how many of each it purged (`purged K keys, D documents`), from the collections' counts before and after.
    * A replica needs a clock to apply expiring records (the test found it); nothing new: the same is true of expiring keys.

    Tests:
    * `tests/docexpire.c` (10, from 6): the random runs purge between writes and between a compaction's steps (225 documents purged, each learned by the model from the store's key index, the count of each step checked against them and the `purged` stat; whole passes leave no expired document); a pass deleting documents and keys together, with the rules (busy, no clock, budget 0); a shared reader following a purge (its index, loaded from the checkpoint, kept up to date through the deletes), a replica, a snapshot taken before it, and a reopen; automatic purging over 3,000 readings that live 50 ticks (at most 492 held, the log growing without a compaction), plain puts purging documents, nothing in a transaction; every allocation failing in purge steps (41 points, from there on and once).
    * `tests/crash.c`: `document_purges_through_power_cuts`, 1,500 runs: the documents come back exactly as visible, the count between that and every record (248 in between), the index the build's (1,135 loaded from a checkpoint), and two passes then leave exactly the visible ones.
    * `tests/tool.c`: `purge` on documents and keys, with an index; the purge line says documents in a docs build.

    Mutation checks: 11 of 15 planted bugs caught, one (a purge that leaves an emptied collection behind) only after a test was added for it, and one (a purge's delete that does not mark its collection written) only by `tests/doctxn.c`, since it is `hxq_doc_delete`'s too. The four that survive cannot change a result: counting a document the layer did not find (every document key has its collection), and three checks that another check makes anyway (a cursor open, or a transaction, makes the walk busy by itself; a key step inside a document write, besides the layer's after it, only walks again).

Not in this phase: expiry for a whole collection (a default TTL), relative expiry, exact counts of the visible documents, and an index of expiry times (a purge still walks the log).

## 26. Phase 20: aggregates

Decided (2026-12-23): Phase 20 is **aggregates**: a query that, instead of its documents, gives rows computed from them: `count`, `sum`, `min`, `max` and `avg`, over the whole match or per group (`group by`). For "how many sessions are open", "the hour's mean per sensor" or "the newest reading", answered in the store rather than by draining a cursor in the caller. It is a query like any other (a filter, the same planner, snapshots, shared readers, expired documents left out), with rows where the documents were. The choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### No format step

Aggregates read documents; nothing new is written. Every database, from 1.0 on, can be asked.

### The language (`docs/QUERY.md` changes with it)

```
temp > 20 group by sensor select count(*), avg(temp) as mean, max(t) order by mean desc limit 3
```

* **Two clauses**, each at most once and in any order among the others: `group by path {, path}` and `select item {, item}`, where `item = agg [ "as" name ]` and `agg = "count" "(" "*" ")" | ("count" | "sum" | "min" | "max" | "avg") "(" path ")"`.
* **No new reserved words** *(default)*: `group` begins a clause only when `by` follows it, `select` only where a clause may begin, `as` only after an aggregate, and the five names only before `(` inside `select`. A filter can never contain those sequences, so every query that parses today means what it meant (`group = 1` still compares the field `group`). The other way, reserving them, would break unquoted fields of those names.
* **Either clause makes an aggregate query.** `group by` without `select` gives the distinct groups; `select` without `group by` gives one row over the whole match (also when nothing matched).
* **The C builders**: `hxq_query_group(q, path)` and `hxq_query_agg(q, kind, path, name)` (`HXQ_AGG_COUNT`, `_SUM`, `_MIN`, `_MAX`, `_AVG`; path NULL for `count(*)`; name NULL for the default name), each in the order of the QL text; the QL and the builders give identical rows, as for filters.

### The meaning

* **Rows are documents**: each row is a canonical CBOR map, through the same cursor (`hxq_cursor_next` gives it, with `idlen` 0: a row has no id) *(default)*. A row holds each group path under its text (`"sensor"`, `"a.b"`; absent from the row when the group is the documents where the path is missing), then each aggregate under its name: the `as` name, else its text as written canonically (`"count(*)"`, `"avg(temp)"`). Two fields of a row with the same name are an error (`HXQ_E_SYNTAX`, "name used twice"; `HXQ_E_INVALID` from the builders).
* **Groups**: documents whose values at every group path are equal by the query's rules (`1` and `1.0` are one group, so are `0` and `-0.0`, and all NaNs), and the documents where a path is missing make their own group. A group's value in the row is the canonical form of that class of equal values: a number that is integral and fits int64 or uint64 is written as an integer, any other as a double, inside arrays and maps too *(default)*, so the row never depends on which document was read first.
* **The aggregates** (over a group's documents, or the whole match):
  * `count(*)`: the documents; `count(path)`: those where the path is present (null included, as `exists`).
  * `sum(path)`: the numbers at the path (other classes are passed over). **Exact**: the total is computed exactly whatever the order the documents come in, and rounded once, so an index never changes it. An integer when every value summed is an integer and the total fits int64 (or uint64); else the exact total rounded to the nearest double (ties to even), infinite past the largest. Any NaN, or +inf with -inf, gives NaN. 0 over no numbers.
  * `avg(path)`: the exact mean of the numbers, rounded once to a double; null over no numbers.
  * `min(path)`, `max(path)`: the least and greatest value present at the path, of any class, by the query's total order (`docs/QUERY.md`), in its canonical form (as a group's value, so a tie never depends on which document came first); null when no document has one.
  * The exact sum is a fixed accumulator wide enough for any total of doubles (about 2,100 bits, the integers exactly too), kept only by groups that meet a double: an integer sum stays two 64-bit words *(default; the other way, a compensated double sum, depends on the order)*.
* **Order, limit, offset apply to the rows.** `order by` names fields of the rows (a group path or an aggregate's name; anything else is an error); ties, and a query without `order by`, go by the group values in `group by` order, missing first, so the rows' order is always defined.
* **Everything else is a query's**: the filter selects the documents first (on an index or not); expired documents are not in their collection; a document snapshot's query and a shared reader's give the rows of their state; while the cursor is open, writes are busy.
* **Memory**: the groups are in memory (a tree, keyed by their values), `HXQ_E_NOMEM` if they do not fit, as an order's matches are today.

### The planner

* **The filter's index as before.** The rows are computed from what it reads.
* **Answers from an index** (milestone 50):
  * `min(p)` or `max(p)` alone, with `p` indexed and no filter but ranges on `p`: read from that end of the index (its range) until a live document, instead of every document;
  * `group by p` with `p` indexed (and no `=` or `in` index chosen): documents read in the index's order, a group at a time, so only one group is in memory, and a `limit` without an order stops early;
  * `count(*)` with no filter, no group, and a database without a clock (nothing can be hidden): the collection's count, reading nothing.
* `hxq__cursor_plan` says which (for the tests and the tool); **an index must never change a row**.

### The tool

* `find COLL QUERY` with an aggregate query prints each row as a JSON line (without `"id"`).

### Milestones (each a separate commit)

49. **Aggregates**: the two clauses and the builders, groups and their canonical values, the five aggregates with exact sums and means, rows through the cursor, order, limit and offset on rows, document snapshots, `QUERY.md`, the tool's `find`. Tests:
    * `tests/agg.c` (new): the exact accumulator against a slow model (a plain big integer in the test) on random integers and doubles of every magnitude, subnormals, infinities and NaN, in every order: always the same double, the nearest; integer sums at int64's and uint64's edges; means;
    * `tests/query.c`: random aggregate queries (random filters, one or two group paths, random aggregates, orders, limits and offsets on rows) against `tests/query_model.h`, which learns them (its sums and means through the accumulator `tests/agg.c` checks), in the QL too, with and without indexes, and in its expiring rounds; its allocation sweep;
    * `tests/ql.c`: the grammar and its errors, the contextual words (`group`, `select`, `as`, `count` still fields elsewhere), every name used twice;
    * `tests/docsnap.c`: a snapshot's aggregates against its moment; `tests/tool.c`: `find` with rows.

    Done. The arithmetic is `src/hxq_agg.c` (new: the exact sum and mean, the canonical form of a value); the builders, the groups and the rows are in `src/hxq_query.c` (a fourth cursor mode, `M_AGG`), the clauses in `src/hxq_ql.c`. Changes and findings:
    * **The exact sum is two totals.** Integers go into 192 bits of two's complement, finite doubles into 36 words of fixed point in units of 2^-1074 (made at a group's first double); a result adds them and rounds once, by its own rounding (no `math.h`: the bits are put together by hand). A mean divides the exact total by the count a bit at a time, keeping where the remainder falls (under, at or over half a unit) for the rounding.
    * **A row's keys are in the deterministic encoding's order**, as every document's are (shorter names first): the plan said group paths, then aggregates, but a row is a document, so it is canonical. `QUERY.md` says so.
    * **`hxq_doc_json`** (new): any document in CBOR as JSON. A row has no id to fetch it by, so neither the tool nor a caller could turn one into text with the public API; the tool's `find` now prints rows with it.
    * **An order key names a row field** two ways: a group path by path equality (so `"n".x` is `n.x`), an aggregate by its name written as one name (`order by mean`, or quoted: `order by "count(*)"`); the C builders take the same text. A key that names nothing is refused when the query is parsed (at the key) or opened (`HXQ_E_INVALID`).
    * **No new reserved words**: `group` is a clause only before `by`, `select` only before an aggregate and `(` at the start (anywhere a clause may begin after a filter), so `group = 1`, `select > 1 group by group select count(count)` and `count = 7` work. `select` alone, or `group x`, are paths, and the errors say so.
    * **The planner ignores an aggregate query's order** (it orders rows, not documents): the filter's index is chosen as before, and every candidate is taken when the cursor opens.
    * Two test expectations were wrong, not the code: `select count(*) as select group by select` uses one name twice, and documents with no number at a summed path sum to 0.

    Tests:
    * `tests/agg.c` (new, 4): 6,000 random sets of up to 40 numbers (doubles of any bit pattern, close magnitudes that cancel, magnitudes near overflow; int64 and uint64 of every size; infinities and NaN), each summed in 4 orders that must give the same bits, every sum and mean the nearest double to the model's exact value (a 2,560-bit integer in the test; its neighbours compared exactly, ties to even), 1,465 integer totals exact, 584 infinite; the edges (int64 and uint64 overflowing into each other and into doubles, cancellation, overflow and back, subnormals, -0.0); means; canonical values.
    * `tests/query.c`: `random_aggregates_against_a_model`, 1,800 random aggregate queries (782 with several groups, 15,254 rows), each built in C on a database without indexes and written in the QL on one with three indexes (457 of them on an index), through writes, rounds with the ordered index and expiring rounds, every row byte for byte the model's (`tests/agg_model.h`, new); the allocation sweep runs two aggregate queries, parsed and built, and `hxq_doc_json` (427 points).
    * `tests/ql.c`: `aggregate_clauses` (one row over everything and over nothing, groups with missing values and equal numbers, order, limit and offset on rows, names, the words as fields, the builders' refusals, `hxq_doc_json`), 29 new errors, and the new words in the token soup.
    * `tests/docsnap.c`: 336 aggregate queries on held snapshots against their moments, half of them again in the QL.
    * `tests/tool.c`: `aggregate_rows`.

    Mutation checks: 18 of 20 planted bugs caught, three only after tests were added for them (a tie half the smallest subnormal from zero in a mean, an exact mean on a halfway point, and an order key `t.u` taken for the aggregate `t`). The two that survive cannot change a result: the integer total's third word checked for int64 (it differs only after 2^63 additions), and the planner choosing a source by an aggregate query's order (which changes where documents come from, not the rows).
50. **Aggregates on indexes**: `min`/`max` from an index's ends, `group by` in an index's order with one group in memory, `count(*)` from the collection's count; the tool. Tests:
    * `tests/dindex.c`: each plan chosen when it should be, and not otherwise, with the rows those plans give equal to a full read's (expired documents at the index's ends, empty ranges, a group spanning a whole collection);
    * `tests/query.c`: its random aggregate queries on databases with indexes now take these plans too (counted);
    * README, AGENTS.md, an example (`examples/doc_stats.c`: readings counted and averaged per sensor, in the sensor index's order, and the newest reading from the time index's end).

    Done. The plans are a part of the cursor's aggregate mode (`src/hxq_query.c`: `agg_plan`, `next_rows`; `hxq__cursor_plan` reports them as modes 4, 5 and 6). Changes and findings:
    * **An end is read a run of equal keys at a time.** Keys collide (integers that round to one double, text past 14 bytes), so the first key's documents are all read and the least of those that match is taken; every later run holds greater values. The range starts past the missing values (class 0), which hold none.
    * **Rows in an index's order go a run at a time too.** Equal values have equal keys, and a smaller value never has a greater key, so a run's values differ from every other run's and come in order: its groups' rows are final, made and sorted (by the order's later keys, then the group values), given, and freed before the next run. The documents where the path is missing are class 0, first in the index, where the rows want them. A failure goes back to the run's start, as the grouped document cursor does. The plan's "no `=` or `in` index chosen" is "no `=` or `in` on an indexed path".
    * **The count is the cursor's collection's**, so a document snapshot's query takes it too (its count is its moment's); a snapshot's never reads an index's end or order, since the documents changed since come after the index's.
    * **The tool needed nothing**: the plans are inside the cursor, and `find` already printed rows.
    * `tests/test_alloc.h` keeps the peak of bytes outstanding.

    Tests:
    * `tests/dindex.c`: `aggregates_on_an_index`, 52 queries on a collection whose keys collide in every class (and NaN, arrays, maps, missing values), one where every document is one group, one where the path is always missing, each with and without a clock (expired documents at both ends of the index and inside a group): the plan each must take, and the rows equal to a database's without indexes; `rows_in_the_index_order_hold_one_run`, 3,000 groups: 2,255 bytes at the peak in the index's order against 966,892 for every group, and with a limit 25 allocations against 9,032.
    * `tests/query.c`: the random aggregate queries are shaped a fifth of the time as `min`/`max` alone (with ranges on its path or none) or `count(*)` alone; of 1,800, 183 read an index's end, 418 rows in an index's order, 129 the collection's count, all equal to the model. The allocation sweep has an index and runs a query of each plan (640 points).
    * `tests/docsnap.c`: the same shapes on snapshots: 33 answered by the snapshot's count, none from an index's end or order.
    * `examples/doc_stats.c`.

    Mutation checks: 14 of 15 planted bugs caught. The one that survives cannot change a row: an end read from the documents missing the path, which only costs the reads of those documents.

Not in this phase: conditions on the rows (`having`), projecting documents (`select` of plain paths), expressions inside aggregates (`sum(a * b)`), `count(distinct p)`, and aggregates kept up to date as documents are written (materialized views).

## 27. Phase 21: rows, finished

Decided (2026-12-23): Phase 21 **finishes the rows** Phase 20 began: `select` of plain paths (a query that gives a few fields of each document instead of all of it, and names a group's field), `having` (conditions on the rows), and `count(distinct p)`. Each was set aside in section 26. The choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### No format step

Nothing new is written; every database can be asked.

### The language (`docs/QUERY.md` changes with it)

```
age >= 30 select name, address.city as city order by age desc limit 10
group by sensor select sensor as s, count(distinct day) as days, avg(temp) as m having m > 25 and days >= 3
```

* **`select` items may be plain paths**: `item = agg [ "as" name ] | path [ "as" name ]`. A plain path is told from an aggregate by what follows its first word (an aggregate's word is followed by `(`).
* **`having filter`**, a clause (at most once, in any order among the others): a filter whose paths name fields of the rows, as `order by`'s keys do (a group path, or a name written as one name); anything else is an error at the path ("not a field of the rows").
* **`count(distinct path)`**: `distinct` is a word only right after `count(`; its default name is `count(distinct path)`.
* **Still no new reserved words** *(default)*: `having` begins a clause anywhere a clause may begin except at the very start of the query, where it is a path (`having > 3` compares the field `having`); a query whose only clauses need it at the start writes another clause first, as their order is free. `select` at the start begins a clause unless an operator, `in`, `.` or `[` follows it, or nothing does (then it is a path, as now: `select > 1`, `select.x = 1`).
* **The C builders**: `hxq_query_field(q, path, name)` (a plain item; name NULL for the path's text), `hxq_query_having(q, node)` (a node built with the `hxq_q_*` builders, as for `hxq_query_where`), and `HXQ_AGG_COUNT_DISTINCT` (appended to `hxq_agg`, so the others keep their numbers) for `hxq_query_agg`.

### The meaning

* **A projection** is a query with plain `select` items and no aggregate or `group by`: it selects, orders and slices **documents**, exactly as without the `select` (its `order by` names document paths, the planner and indexes as before), and gives each as a row of its items: a map with each item's name (its text as written, or the `as` name) and the document's value at the path, as stored (not in a canonical form: the row is one document's), absent when the path is missing. A cursor gives each row **with its document's id** *(default)*; two items with one name are an error, as for aggregates.
* **In an aggregate query** a plain item must be a group path ("not a group path: use an aggregate" otherwise); it names that group's field (`group by sensor select sensor as s`), which is in the row with or without the item. Plain items and aggregates without `group by`: the same error.
* **`having`** keeps the rows for which its filter holds, evaluated on the row by the filter rules (missing fields, classes, `exists`, `in`, `not`, parameters) **before** `order by`, `offset` and `limit`. It is an error in a query that is not an aggregate query (`HXQ_E_SYNTAX` "having needs group by or select"; `HXQ_E_INVALID` from `hxq_query_open`).
* **`count(distinct p)`**: the number of distinct values present at `p` in the group, by the query's equality (`1` and `1.0` are one value, so is every NaN; null counts as a value). Each group keeps a set of the canonical values it met; `HXQ_E_NOMEM` if they do not fit, as for groups.
* **Plans**: a projection is planned as its query without the `select`. `having` runs on finished rows, so it changes no plan: on an index's order (section 26) a run's rows are filtered before they are given, and a `limit` still stops early. `count(distinct p)` alone (or per group on the index's order), with `p` indexed and only ranges on `p`, counts a run of equal keys at a time: runs hold disjoint values, so only one run's set is in memory *(default)*.

### The tool

* `find COLL QUERY`: a projection's rows print as `{"id": ..., "doc": {row}}`, the same shape as documents (today a row with an id would print the whole document); aggregate rows as now.

### Milestones (each a separate commit)

51. **Projections and having**: plain `select` items (projections, and group paths named in aggregate queries), `having`, the builders, `QUERY.md`, the tool's `find`. Tests:
    * `tests/query.c`: random projections (random filters, orders, limits and offsets, random items with and without `as`, paths missing in some documents) against `tests/query_model.h`, which learns them, in the QL too, with and without indexes and in the expiring rounds; random aggregate queries gain random `having` filters (over group fields and aggregates, with parameters) and group-path items, against `tests/agg_model.h`; the allocation sweep runs a projection and a `having`;
    * `tests/ql.c`: the grammar, the contextual words (`having` and `select` as fields at the start, `having` after a filter, `select a` against `select > 1`), every new error;
    * `tests/dindex.c`: a projection takes its query's plan; `having` on rows in an index's order with a `limit`;
    * `tests/docsnap.c`: a snapshot's projections and `having` against its moment; `tests/tool.c`: `find` with a projection.

    Done. The builders and the rules are in `src/hxq_query.c` (plain items, their names, `having` evaluated by the filter's own evaluator on a row's fields), the clauses in `src/hxq_ql.c`. Changes and findings:
    * **A projection is its query, then a row**: the cursor runs the query as without the items and turns each document into its row as it is given (`hxq_cursor_next`); a row that runs out of memory is made again by the next call from the document still held, so no document is lost.
    * **`having` runs where the rows are made**, before they are sorted or sliced, so it holds on every plan: on an index's order a run's rows are filtered before they are given.
    * **Names are checked once the whole query is known** (at the open, and at the end of parsing, at the item): a plain item may name a group path that comes later in the text. A group path's own text stays taken when an item renames it, as it already was for aggregates, so `group by a, b select b as c, a as b` is a name used twice.
    * **A name is the path as written**: `select "k"` gives a field named `"k"`, quotes included, as `group by` and the aggregates' default names already do. A path is UTF-8, so its text is always a valid name.
    * The order-key error now reads "not a field of the rows: a group path or a name in select", since plain items' names count too; `tests/ql.c`'s old messages changed with it.
    * The tool's `find` prints what the cursor gives (`hxq_doc_json`) instead of fetching the document again by its id, so a projection prints its row.

    Tests:
    * `tests/query.c`: `random_projections_against_a_model`, 1,200 random projections (random filters, orders, limits, offsets and items, some named), each built in C and against the same query without its items (the same documents in the same order), each row the model's for its document, written in the QL with the `select` anywhere among the clauses and run on a database with three indexes (726 of them on an index), and against the model's set; 34,341 rows. The random aggregate queries gain plain items naming group paths (533) and random `having` filters (440, with parameters) against `tests/agg_model.h`; the allocation sweep runs a projection and a `having` (825 points).
    * `tests/ql.c`: `projections_and_having` (projections, items naming groups, `having` before order and slices, the filter rules on rows, parameters, the words as fields, the builders and what an open refuses), 28 new errors, the new words in the token soup.
    * `tests/dindex.c`: `projections_and_having_on_indexes`: eight projections planned exactly as their queries, and `having` on rows in an index's order with limits and offsets, equal to a full read's.
    * `tests/docsnap.c`: projections on held snapshots (3,447 rows) against their moments, and `having` in their aggregate queries; `tests/tool.c`: `find` with projections and `having`.

    Mutation checks: 15 of 15 planted bugs caught, one only after a test was added for it (a `having` with no condition at all on a projection, which an open must refuse).
52. **count(distinct p)**: the sets, their index plan, the tool, README, AGENTS.md, an example (`examples/doc_stats.c` gains distinct days per sensor and a `having`). Tests:
    * `tests/agg_model.h` learns `count(distinct p)` (`tests/query.c` random queries with it, in the QL too, on indexes, in the allocation sweep);
    * `tests/dindex.c`: the plan chosen when it should be, and the counts a full read's (values whose keys collide in every class, expired documents, empty ranges); its memory one run's;
    * `tests/ql.c`: `distinct` as a field elsewhere, its errors.

    Done. Each `count(distinct p)` keeps an open-addressed set of the canonical values its group met (`src/hxq_query.c`), and its plan (`AP_DISTINCT`, `hxq__cursor_plan`'s mode 7) reads the index of `p` from past its missing values, a run of equal keys at a time, counting each run's set and freeing it. Changes and findings:
    * **`distinct` is a word only right after `count(` with a path after it**: `count(distinct)` and `count(distinct.x)` count a field called `distinct` (the plan's wording left `count(distinct)` an error). `count(distinct *)` says "expected a path".
    * **The canonical form decides equality**, as for groups: `1` and `1.0` are one value, so are `0` and `-0.0` and every NaN; the model counts distinct pool ranks, so it checks that independently.
    * **Per group on an index's order it needed nothing new**: each group's set lives with its group, and only one run's groups are in memory there.
    * The tool needed nothing: `find` prints rows already.

    Tests:
    * `tests/query.c`: the random aggregate queries draw `count(distinct p)` among the aggregates, and a shape with it alone (with ranges on its path or none): 542 of them among 1,800 queries, 114 counted a run of the index at a time, every row the model's; the allocation sweep's `having` query counts distinct values too.
    * `tests/dindex.c`: 14 more cases (the plan chosen alone, with ranges, empty ranges, a whole collection one value, a path always missing; not chosen beside another condition or aggregate, or on an unindexed path; per group on the index's order with `having`), with and without a clock, each equal to a database's without indexes; 15 distinct values among keys that collide in every class; 3,000 distinct values: 2,195 bytes at the peak a run at a time against 140,256 in one set.
    * `tests/ql.c`: `count(distinct p)` in rows, `having` on it, `distinct` as a field, the builders, five new errors, the words in the token soup.
    * `examples/doc_stats.c`: distinct hours per sensor, the sensors warm on average (`having`), the hours from the hour index a run at a time, and a projection with ids.

    Mutation checks: 10 of 11 planted bugs caught. The one that survives cannot change a count: the plan reading the documents missing the path too, which add nothing to a set.

Not in this phase: `select *` and computed fields (`select a + b`), nesting a projection's fields (`a.b` stays one flat field named `a.b`), `distinct` on whole rows or on other aggregates (`sum(distinct p)`), and ordering a projection by an item's `as` name.

## 28. Phase 22: better indexes

Decided (2026-12-24): Phase 22 makes the documents' indexes **compound** (an index on several paths, ordered by the first, then the next) and **unique** (an index that refuses a write giving two documents one value). Both were never planned before; section 26's plans (an index's end, its order, a run at a time) carry over to them. The choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### Why a format step: 9.0

A declaration is an item of the metadata's `"indexes"` array (and of a checkpoint section entry's fifth element), and every reader before 9.0 refuses an item that is not one path's text (`HXQ_E_CORRUPT`). Worse, a writer before 9.0 that did read it would not keep a unique index's promise, and would drop the declaration the next time it rewrote the metadata. So:

* **9.0 is 8.0 and more**: a declaration may be a map, `{"paths": [text, ...], "unique": bool}` (1 to 4 paths *(default)*, canonical key order); a one-path index that is not unique is still written as its text, so every declaration that exists today keeps its bytes. A saved index's entries (7.0) are then `16 × paths` bytes of keys (each path's key, as today, in the order of the paths) and the offset: `16k + 8` bytes each, in order of the keys, then the offset.
* **How a database becomes 9.0** *(default)*: a new open flag, `HXQ_OPEN_COMPOUND_INDEXES` (compound and unique indexes may be declared). A new database is then created as 9.0, and a compaction converts an older one, as `HXQ_OPEN_SAVE_INDEXES` does for 7.0. On a 9.0 file either kind may be declared whatever the flags; on a file below 9.0 it is `HXQ_E_FORMAT` (compact it first, with the flag). A compaction never takes a 9.0 file back down.

### The API

* **`hxq_index_create(docs, coll, "a, b")`**: the path argument becomes a list of 1 to 4 paths separated by commas (a comma is never part of a path outside a quoted name, so `"a,b"` with its quotes is still one field). One path is today's index. The list is what `hxq_index_at` gives, `hxq_index_drop` takes (matched by the parsed paths, so `a,b` drops `a, b`) and the tool prints.
* **`hxq_index_create_unique(docs, coll, paths)`**: the same, unique. Declaring the same paths again with the same uniqueness is `HXQ_OK` as now, and with the other is `HXQ_E_INVALID` *(default)*: drop it first.
* `hxq_index_state`'s flags gain `HXQ_INDEX_UNIQUE`.
* **`HXQ_E_EXISTS`** (a new status, before `HXQ_STATUS_COUNT_`): a write would give two documents one value of a unique index, or a unique index is declared on documents that already do.

### Compound indexes: the meaning and the planner (`docs/QUERY.md` section 5 changes with them)

* An entry's key is each path's key in turn, so the index is ordered by the first path's value, then the next's, and so on (missing first, at each path). It still never changes a result.
* **A query uses a prefix of an index's paths**: `=` or `in` on its first `j` paths (`j` may be 0), then either ranges on path `j + 1`, or an `order by` whose first key is path `j + 1` (with `=` only, so that one combination is read in one order), or both, as for one path today. `in` lists multiply: a prefix of more than 256 combinations uses fewer of its paths *(default)*. Only those combinations, and only the ranges' part of each, are read.
* **Choosing among indexes**: the longest prefix of `=`/`in` wins, then an index that gives the order, then one with ranges after its prefix, then the first declared. For a one-path index this is today's order (`=`/`in`, then the order, then ranges), so no query that plans on today's indexes changes its plan.
* **Collisions stay safe**: two values may share a key at any path, so the entries of one key at path `i` may hold several values there, ordered among themselves by path `i + 1`'s key; the filter drops the others, and an order is still read a run of equal keys at a time and sorted within the run, as today.
* **Aggregate plans after an `=` prefix**: `min(p)`/`max(p)` and `count(distinct p)` alone, with `p` path `j + 1` and `=` on the paths before it (and only ranges on `p`), read the index of that combination from its end, or a run at a time; `group by` on the first paths reads in the index's order as today. So `sensor = "s1" select max(t)` on an index `sensor, t` reads one run from its end.

### Unique indexes: the meaning

* **No two documents of the collection hold one value** of the index (one combination, for several paths), by the query's equality: `1` and `1.0` are one value; `null` is a value. A document missing any of the paths is not checked *(default)*, so many may lack one.
* **Checked at every write through the docs handle** (insert, put, patch, and in a transaction against the transaction's own state) before anything is written: the entries of the new value's key are read, and their documents compared by value, the document's own id aside. `HXQ_E_EXISTS`, and nothing is written.
* **An expired document still holds its value** *(default)*, until it is deleted (`hxq_docs_purge_step`): the index holds it, and a reader without a clock sees it.
* **A unique index is always built where a write needs it**: at its declaration (refused with `HXQ_E_EXISTS` if two documents already share a value, and then not declared), and again before the next write to its collection whenever it was dropped (compaction without 7.0, rollback, a refresh that could not follow), so a write may be `HXQ_E_NOMEM` with nothing written.
* **Not checked**: a replica's `hxq_apply` (it copies the primary, which checked), the store's own KV writes of document keys, and an open or refresh (a database is taken as it is; its later writes are checked against the index it builds).

### The tool

* `index-create DB COLL PATHS` with `--unique` (a flag before the database, as the tool's others are): `PATHS` may be a list (`"sensor, t"`); `--unique` declares a unique index. `info` prints each index's paths and `unique`. A refused write prints `exists`. The tool opens new databases with `HXQ_OPEN_COMPOUND_INDEXES` *(default)* only when asked (`--compound`), so the files it makes stay readable by older hxql unless wanted.

### Milestones (each a separate commit)

53. **Compound indexes**: format 9.0 and the flag, declarations of several paths (metadata, section entries, saved entries of `16k + 8` bytes, mapped through compactions), building and upkeep, the planner (an `=`/`in` prefix, ranges or an order after it, the aggregate plans after an `=` prefix), `FORMAT.md`, `QUERY.md`, the tool. Tests:
    * `tests/query.c`: random filters, orders and aggregate queries on databases with random compound indexes (and their one-path prefixes) against the model, in the QL too, plans counted (each kind used often enough);
    * `tests/dindex.c`: the plan chosen when it should be (prefixes of every length, `in` products past the cap, an order after `=`, ties between indexes, every one-path case of today unchanged), keys that collide at each path, the aggregate plans after a prefix, each equal to a full read's;
    * `tests/format.c` pins a 9.0 header, a metadata of a compound declaration, and a section with a compound index saved; a reader before 9.0's refusal is the `HXQ_E_FORMAT` of a newer major;
    * `tests/docckpt.c`, `tests/docshared.c`, `tests/compact.c`'s docs runs: compound indexes saved, loaded, refreshed and mapped through compactions entry for entry a build's; `tests/docs.c`'s allocation sweep declares, builds and queries one; `tests/crash.c` power cuts under a compaction that converts to 9.0.

    Done. An index's entry is each path's 16-byte key in turn and the offset (`src/hxq_dindex.c`: hxds' tree with a comparator that knows the width), declarations are read and written in one place (`hxq__ix_decl`, `hxq__ix_decl_cbor`, `hxq__ix_decl_put`), and the planner scores each index (`src/hxq_query.c`: `ix_score`, `better`, `make_ranges`). Changes and findings:
    * **The list is kept joined by ", "**, not as written: a 9.0 declaration stores each path's text, so `"a,b"` declared comes back as `a, b` (one path is still its text as written). Blanks around the commas are allowed; an empty piece, a path twice and a fifth path are refused.
    * **Every key read is padded to the index's width**: the ranges of a plan are the combinations' keys, the ranges' part of path `j + 1`, then zeros (low) or `FF` (high) for the paths after, so the old readers of an index (a run at a time, its ends, its order) needed only a width: a run is the keys of the first paths the plan's order or aggregate names (`rw`), a range end the whole key (`kw`).
    * **Ties keep today's plans**: among equal scores the index whose first condition comes first in the filter wins, then the first declared, which is how one-path indexes were chosen; every plan in `tests/dindex.c` from before is unchanged.
    * **`in` lists multiply only past the first path**: the first path's list is taken whole, as before; a later path joins the prefix only while the combinations stay at most 256.
    * **An order is given** by the index's first path whatever the combinations (they are read in key order), and by any of its first `j + 1` paths with one combination (the paths before it then hold one key each).
    * **min, max and count(distinct p) after `=`**: an index where every path before `p` has an `=` (not `in`) and nothing else but ranges on `p` is a condition; `in` or another condition leaves the plan to read the candidates (mode 3).
    * **A reader takes a map declaration in any file**, so a replica of a 9.0 primary still opens; only declaring one needs 9.0 (`HXQ_E_FORMAT` below it). A declaration's `"unique"` is read and written back; milestone 54 gives it its meaning.
    * The two places that choose a new file's major (a new database, a compaction's copy) put 9.0 first; a copy still chooses 4.1 for a 5.0 file without `compress_min`, as before.
    * `tests/compact.c` has no documents runs; compactions of compound indexes, whole and in steps, are in `tests/docckpt.c`.

    Tests:
    * `tests/dindex.c`: `compound_declarations` (the list's forms and errors, the metadata pinned, `HXQ_E_FORMAT` below 9.0), `bad_compound_declarations_are_corrupt` (17 maps and texts), `unique_is_kept_through_rewrites`, `compound_kept_and_converted` (an 8.0 file refused until a compaction with the flag, 9.0 kept without it), `compound_plans` (49 queries on indexes `a, b`, `b` and `a, b, c` over values whose keys collide at each path, `in` lists past the cap among them: each plan as expected, each result a collection's without indexes), `compound_plans_hold_one_run` (after `a = 1`, an order by `b` with a limit makes 7 allocations against 1,006 for a sorted read, and `count(distinct b)` peaks at 2,355 bytes against 37,544 in one set);
    * `tests/query.c`: three more rounds of random filters on compound indexes, with up to three more `=`, `in` and ranges on their paths (1,383 queries through an index of several paths, 507 in its order, every one the model's), and three of random aggregates with `=` before the aggregate's path (48 from an end, 48 distinct values a run at a time, 85 rows in order on indexes of several paths);
    * `tests/docckpt.c`: the 9.0 section pinned and loaded; compound rounds in the open from a checkpoint, the saved indexes (65 of two paths checked entry for entry), the compactions (140) and the refreshes; `tests/docshared.c`: compound runs of a writer and a reader;
    * `tests/docs.c`: the allocation sweep declares two compound indexes, builds them, queries one in its order and keeps it through both compactions (a compaction that cannot map it does not keep it: that failure is counted, not reported);
    * `tests/crash.c`: files made below 9.0 and opened with the flag: 43 conversions finished, 64 cut in the middle, 18 compound indexes loaded after a cut, each as built; `tests/format.c`: the 9.0 header pinned, major 10 refused; `tests/tool.c`: `--compound`, `index-create` refused before the conversion.

    Mutation checks: 19 of 20 planted bugs caught, three only after tests were added for them (a run of an order or of an aggregate as wide as the whole combination, which gives the right rows from more memory, and a unique flag dropped when the metadata is rewritten). The survivor cannot change a plan: taking an `in` before the aggregate's path for `min`/`max`, which the check for other conditions refuses anyway.

54. **Unique indexes**: `hxq_index_create_unique`, `HXQ_E_EXISTS`, the check at every write, building where writes need it, the tool's `--unique`, README, AGENTS.md, an example (`examples/doc_stats.c` opens with the flag and declares a unique index `sensor, t`: a second reading of one sensor at one time is refused, and the newest reading of one sensor is read from its end). Tests:
    * `tests/docs.c` (or a new `tests/unique.c`): random writes (inserts, puts, patches, deletes, values that are equal across classes, missing paths) on collections with random unique indexes of one and several paths, each write refused exactly when a model says, the store unchanged by a refusal; declarations refused on duplicates; every allocation failing on the check;
    * `tests/doctxn.c`: checks inside transactions against their own writes, a rollback putting the index back; `tests/docexpire.c`: an expired document holds its value until purged; `tests/replica.c`: a replica follows without checking;
    * `tests/tool.c`: `--unique`, a refused write.

    Done. The check is in `hxq__docs_ix_prepare` (`src/hxq_dindex.c`), which every put and insert already passed through before its write: a put first builds its collection's unique indexes that are not built, then, for each unique index, reads the documents whose key is the new value's (the document's own record aside) and compares their values (`hxq__cbor_cmp`). A declaration builds the index, then sorts each run of equal keys' canonical values to find two alike (`hxq__docs_ix_dups`), so a run that holds many values (arrays, maps, long text sharing its start) is not compared pair by pair. Changes and findings:
    * **`--unique` is a flag before the database**, as the tool's others are, not an argument after the paths.
    * **A refused write takes nothing**: the check runs before the record is written, so the log keeps its size, a number id is not used up, and a document being replaced stays as it was.
    * **An index declared in a transaction** is checked against the transaction's documents, and a rollback forgets it with the rest.
    * The checks inside transactions, on expired documents and on a replica are in `tests/unique.c` with the rest, not in `tests/doctxn.c`, `tests/docexpire.c` and `tests/replica.c`; its allocation sweep is there too.

    Tests:
    * `tests/unique.c` (a new suite): `random_writes_against_a_model` (8 rounds of 1,500 steps: puts, deletes, transactions, unique indexes of one to three paths declared, dropped and declared again, reopens and compactions; 6,674 writes accepted and 709 refused, 260 of them in a transaction, each as the model says with the log unchanged by a refusal; 576 declarations refused; the documents, counts and indexes compared with a reference database every 50 steps); `rules` (declaring, the other kind refused, values equal across classes and keys that collide, null, missing paths, number ids, several paths, declarations refused on shared values, a build by the next put after a reopen, transactions); `expired_documents_hold_their_values`; `a_replica_follows_without_checking`; `allocation_failure_at_every_step` (317 points, every failure reported);
    * `tests/core.c`: the new status's name; `tests/tool.c`: `--unique`, `collections` marking it, a refused `doc-put`;
    * `examples/doc_stats.c`: a unique index `sensor, t`, a second reading refused, one sensor's newest time from its end.

    Mutation checks: 13 of 15 planted bugs caught. The two that survive cannot change a result: checking a value that is missing (the comparison already finds a missing value unequal), and comparing canonical tuples without their lengths (each value in a tuple carries its own, so no tuple is a prefix of another).

Not in this phase: indexes on the elements of an array (multikey), partial indexes (on the documents a filter selects), answering a query from an index's keys alone (covering reads), using two indexes in one query, sorting a path of an index in descending order, unique among the documents that have not expired, and uniqueness across collections.

## 29. Phase 23: array elements

Decided (2026-12-24): Phase 23 lets queries look **inside arrays**: a path step `[*]` reaches each element, a condition on such a path holds when any value it reaches satisfies it, and **multikey indexes** (an entry for each value a document has there) answer those conditions. Today arrays are never searched (`tags = "a"` compares the whole array). The choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### The language (`docs/QUERY.md` changes with it)

```
tags[*] = "urgent"
items[*].price > 100 and items[*].sku in ["a1", "b2"]
exists(items[*].discount)
matrix[*][*] = 0
```

* **`[*]` is a path step**, beside `[N]`: `segment { "." segment | "[" index "]" | "[*]" }`. A path may have several (`m[*][*]`, `a[*].b[*].c`); a quoted name `"[*]"` is still a field so named.
* **A path with `[*]` reaches a set of values**: for each element of the array at that step, the rest of the path from it. A step into something that is not an array reaches nothing *(default; a scalar is not taken as a one-element array)*, and so does an empty array.
* **Conditions on it are "any"**: `p op v` holds when some value `p` reaches has `v`'s class and compares as `op` says; `p in [...]` when some value equals one of them; `exists(p)` when it reaches any value. **`p != v` is still exactly `not (p = v)`**: true when no value it reaches equals `v`. Each condition stands alone: `items[*].a = 1 and items[*].b = 2` may be met by two different elements *(default; one element meeting several conditions is not in this phase)*.
* **Only filters** take `[*]` *(default)*: in `order by`, `group by`, `select` (plain items and aggregates) and `having` a path with `[*]` names several values, and is an error at the path ("[*] only in a filter"; `HXQ_E_INVALID` from the C builders and `hxq_query_open`).
* The C builders take the same paths: `hxq_q_cmp(q, "tags[*]", HXQ_EQ, v)`.

### Multikey indexes

* **`hxq_index_create(d, "posts", "tags[*]")`** declares one, and so does a compound index with one `[*]` path among its paths (`"author, tags[*]"`); **at most one `[*]` path an index** *(default)*, so a document's entries are one per value it has there, never a product. A unique index with a `[*]` path is `HXQ_E_INVALID` in this phase *(default)*.
* **Entries**: for each distinct key among the values a document reaches at the `[*]` path (equal values have one key, so `[1, 1.0]` gives one entry), the keys of its other paths with it; a document that reaches no value there has one entry with that path missing, so that a compound index's other paths still find it.
* **Format 10.0** (9.0 and more): a declaration may name a `[*]` path, which every reader before 10.0 refuses (as a bad path). `HXQ_OPEN_COMPOUND_INDEXES` now creates 10.0 *(default; it made 9.0 in milestones 53-54, as a clock went from 6.0 to 8.0)*, and a compaction with it converts a 9.0 file; declaring a `[*]` path below 10.0 is `HXQ_E_FORMAT`. Saved entries keep their form; there are just more of them. The tool's `--compound` follows.
* **The planner** uses a multikey index for `=`, `in` and ranges on its `[*]` path (as a prefix's step, as any path), but **never for an order or an aggregate's index plan** (an end, rows in order, a run at a time) *(default)*: a document may come once for each of its values. So a cursor reading one keeps the record offsets of the documents it has read and passes over one met again (8 to 16 bytes a document, `HXQ_E_NOMEM` if they do not fit); the results are those of the query without the index, as always.

### Milestones (each a separate commit)

55. **`[*]` in queries**: the path step (parser, the builders' paths, documents' paths walked to a set of values), the meaning of each condition on it, the errors outside filters, `QUERY.md`, the tool's help. Tests:
    * `tests/query_model.h` learns arrays of pool values at a new path and `[*]` paths into them (and into arrays of maps); `tests/query.c`'s random filters use them, in the QL too, with and without indexes (on the other paths), and in the expiring rounds; the allocation sweep runs one;
    * `tests/ql.c`: the grammar (`[*]` beside `[N]`, several, a quoted `"[*]"`), every new error; `tests/cbor.c` or `tests/query.c`: paths that reach nothing (scalars, empty arrays, missing fields), nested arrays, `!=` and `not` against "any";
    * `tests/docsnap.c`: a snapshot's queries with `[*]` against its moment.
    Done. A path's step may be `[*]` (`hxq_pseg.star`, and each path counts its stars), `hxq__cbor_each` walks a document to every value a path reaches, and a leaf on such a path is tested against each (`src/hxq_query.c`: `leaf_holds`, the same test as for one value). Changes and findings:
    * **`!=` is `not =` here too**: a leaf on a `[*]` path holds when one value satisfies it, `!=` when none equals its value, so `f and not f` still selects nothing.
    * **The builders refuse `[*]` where several values cannot go** (orders, groups, aggregates, plain items) with `HXQ_E_INVALID` and keep the query as it was, so a QL error names the `[*]` itself; an index declaration refuses one until milestone 56, and a metadata naming one is corrupt.
    * **`a.[0]` already parsed** as `a[0]`, so `a.[*]` is `a[*]`; the plan's grammar left that out.
    * `tests/query_model.h` gains `qm_arrays`: off, nothing is drawn for arrays, so every older round's documents and queries are as they were.

    Tests:
    * `tests/query.c`: three rounds of random filters on documents with arrays (of values, of maps, or a scalar where an array may be), 473 filters with `[*]` among 1,200, each the model's, in the QL too; three rounds of the index test with them beside indexed paths; the allocation sweep runs a `[*]` filter on an index (its result worked out by hand);
    * `tests/ql.c`: `array_elements` (26 filters over arrays, nested arrays, empty ones, scalars and a field named `"[*]"` (in an order, a group and a `having` too), the builders, an index of `tags[0]` never used for `tags[*]`), 10 new errors, the token soup;
    * `tests/docsnap.c`: from round 20 documents have arrays, and the snapshots' queries and aggregates filter with `[*]`.

    Mutation checks: 11 of 11 planted bugs caught, two only after tests were added for them (an index of `tags[0]` taken for `tags[*]`, and a quoted `"[*]"` refused where only a filter may have `[*]`).

56. **Multikey indexes**: format 10.0, declarations with a `[*]` path, entries per value (upkeep, build, save, load, mapping through compactions), the planner and the cursors' passing over documents met again, the tool, README, AGENTS.md, an example (`examples/doc_tags.c`: posts with tags, `tags[*] = "x"` on an index of `tags[*]`, and `author, tags[*]`). Tests:
    * `tests/query.c`: random filters with `[*]` on databases with multikey indexes (alone and in compound ones) against the model, plans counted;
    * `tests/dindex.c`: the plans (each kind, never an order or an aggregate's index plan), documents with several values in one range or `in` list given once, values whose keys collide, empty arrays and scalars, each result a full read's; the declaration's errors (two `[*]` paths, unique, below 10.0);
    * `tests/docckpt.c`, `tests/docshared.c`: multikey indexes saved, loaded, refreshed and mapped entry for entry a build's; `tests/docs.c`'s allocation sweep builds, queries and keeps one; `tests/crash.c`: a compaction converting to 10.0 under power cuts; `tests/format.c`: the 10.0 header; `tests/tool.c`.
    Done. A declaration's path may have `[*]` (`hxq__cindex.multi`), and `hxq__ikeys_all` gives a document's entries: one per distinct key of the values that path reaches, sorted and each once, or one with it missing. Upkeep keeps a multikey index's old and new keys in `hxq_docs.mk` between a write's prepare (which makes room for all of them) and its apply (which cannot fail); a build, a refresh's notes, a compaction's mapping and a checkpoint's entries take them as they come. The planner never scores an order on a multikey index and the aggregate plans pass it over; a cursor reading one keeps the offsets it has read in a hash set (`seen`, at most half full) and passes over one met again, adding it only once the document is read, so a read that runs out of memory comes back to it. Changes and findings:
    * **A 9.0 file stays 9.0** without the flag: a compaction keeps its major (10.0 only with `HXQ_OPEN_COMPOUND_INDEXES`, which now makes new databases 10.0), so `tests/dindex.c` makes one by setting a 10.0 file's header back.
    * **`hxql check` compares a multikey index with a build** (`hxq_index_check`): it checked each index by `order by` its paths, which a `[*]` path cannot take.
    * **A refresh's upkeep works out every key before it removes one** (old keys, then new, into `hxq_docs.mk`), for any index: a failure leaves the index as it was.
    * The test expectations that pinned 9.0 for `--compound` and the flag (`tests/format.c`, `tests/kv.c`'s newest major, `tests/tool.c`, `tests/dindex.c`, `tests/docckpt.c`, `tests/crash.c`) are 10.0 now.

    Tests:
    * `tests/query.c`: three rounds on multikey indexes (alone and in compound ones; one declared after the documents, two expiring, one ordered): 1,176 random queries through a multikey index, each the model's and a plain read's, never in its order;
    * `tests/dindex.c`: `multikey_declarations`, `multikey_needs_10` (a 9.0 file kept and converted), `multikey_entries` (each entry pinned: repeats, `1` and `1.0`, colliding texts, arrays and maps as values, empty arrays, scalars, rewrites and deletes), `multikey_plans` (43 queries, each plan pinned and each result a full read's), `multikey_pool_grows` (a document of 20 values written, or built, at every fill of the pool around its first doubling), and two corrupt declarations;
    * `tests/docckpt.c`, `tests/docshared.c`: documents with arrays and multikey indexes in the compound rounds (52 multikey indexes checked entry for entry after opens from checkpoints, 148 after compactions, 87 against the writer's after refreshes); `tests/docs.c`: the allocation sweep builds, queries, updates and keeps one, and checks every built index against a build after each failure; `tests/crash.c`: the conversions go to 10.0 and declare a multikey index (19 loaded after a cut, each a build's); `tests/format.c`: the 10.0 header; `tests/tool.c`: `multikey_indexes`.

    Mutation checks: 17 of 18 planted bugs caught, two only after `multikey_pool_grows` was added (a write, or a build, making room for one entry where a document has several); the one left is equivalent (a document's repeated keys not dropped: the tree refuses an entry it has, and a second remove finds none).

Not in this phase: one element meeting several conditions (`any(items, a = 1 and b = 2)`), `[*]` in orders, groups and selects (unwinding an array into rows), a scalar taken as a one-element array, multikey unique indexes, an order read from a multikey index, and more than one `[*]` path in an index.

## 30. Phase 24: expressions

Decided (2026-12-25): Phase 24 adds **expressions** to queries: arithmetic and a few functions over a document's values, wherever a query names a value today. A filter can compare two fields (`end > start`) or a computed value (`price * qty > 100`), an order or a group can be computed (`group by floor(t / 3600) as hour`), and the rows can hold computed values (`sum(price * qty)`, `max(temp) - min(temp) as spread`). Today each condition is a path against a literal, and every item of a row is a path or an aggregate of one. The choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### No format step

Expressions are computed when a query reads; nothing new is written, and every database from 1.0 on can be asked. Indexes stay indexes of paths.

### The language (`docs/QUERY.md` changes with it)

```
end > start
price * qty >= 100 and abs(delta) < 0.5
t % 3600 in [0, 1800] order by price * qty desc
lower(name) = "ann" and length(tags) > 2
group by sensor, floor(t / 3600) as hour select avg(temp) as mean, max(temp) - min(temp) as spread
```

* **Operators**: `+`, `-`, `*`, `/`, `%` and a unary `-`, with the usual precedence (`*`, `/`, `%` over `+`, `-`, left-associative), brackets, and below them the comparisons, then `not`, `and`, `or`. A comparison takes two expressions; comparisons do not chain (`a < b < c` is an error, "one comparison at a time").
* **Functions** *(default)*, each name a word only right before `(`, any case, as the aggregates' names are, so none is reserved: `abs`, `floor`, `ceil`, `round` (halves away from zero), `trunc` (numbers); `length` (text in code points, bytes in bytes, an array's elements, a map's entries); `lower`, `upper` (text, ASCII letters only: no Unicode case tables in the library); `coalesce(e1, ..., en)` (the first that is present, 2 to 16 of them). A wrong count of arguments, or a name that is no function, is an error at the name.
* **Every query that parses today means what it meant.** So:
  * **A condition's first operand is read as today**: at the start of the filter, and right after `and`, `or`, `not` or `(`, a name, digits, a value word or a quoted name is a path (`null = 1` and `1 = x` still compare fields called `null` and `1`). Everywhere else an operand is read as a value is today (`"x"` a string, `1` a number, `true`, `nan`, `?2`), and any other name is a path: `x = y` (an error today) compares two fields. A path that needs quotes, or a field named like a number or value word, goes first: `"odd name" > y`.
  * **`-` inside a name is the name's** (it is a name byte): `a-b` is one field, `a - b` a difference, `a -1` too. Where a value is read, `-` before a number is that number's sign (`x = -1`), else negation (`x = -y`); at a condition's start `-y` is still a path.
  * `+`, `*`, `/` and `%` are not name bytes, so `a+b` and `a*b` need no blanks; `[*]` and `count(*)` keep their stars.
* **`in`**: its left side may be an expression (`t % 7 in [0, 6]`), its list still values. **`exists`** still takes a path.
* **`[*]`** only as a whole side of a comparison (or `in`'s left), the other side without one *(default)*: `items[*].price > budget / 2` holds when some price is greater. Inside arithmetic or a function it is an error ("[*] not in an expression"): `items[*].price * items[*].qty` would pair any price with any quantity, not one item's (one element's values together is not in this phase).
* **Names**: an item of `select` or `group by` that is not a plain path, `count(*)` or an aggregate of a plain path needs `as` ("name it with as"; NULL from the builders is `HXQ_E_INVALID`), so a row's names stay short and never depend on how an expression was spaced.
* **Nesting**: each operator and function adds a level, as `not` does, under the same 64.

### The meaning

* **Arithmetic is on numbers, exact, rounded once** *(default)*: `+`, `-`, `*`, `/` give the exact result, as an integer when it is integral and fits int64 (or uint64), and otherwise rounded once to the nearest double (ties to even, infinite beyond the largest): the canonical form rows already use. A result then depends on the operands' values and never on their encodings (`1` and `1.0` give one result, as they are one group), and integers stay exact past 2^53. `%` is the remainder of the division truncated toward zero (the dividend's sign), also exact. The other way, converting to doubles and using the machine's arithmetic, would make `x + y` differ for `x` as `1` and as `1.0`.
* **Infinities and NaN** as their limits: NaN in, NaN out; `inf - inf`, `0 * inf`, `inf / inf` and `inf % y` NaN; `x / inf` 0, `x % inf` x. **`x / 0` and `x % 0` are missing** *(default)*: no number is the answer, and `1 / 0` must equal `1.0 / 0.0`.
* **Missing in, missing out**: an operand that is missing or not a number (an argument of the wrong class, for a function) makes the expression missing, so `a + b > 3` is false where `b` is missing or text, and `a + b != 3` true, as every condition on a missing path is today. `coalesce` is the way past a missing value.
* **Functions** give canonical numbers too (`floor(2.5)` is `2`, an integer; a double beyond 2^64 is already integral and stays itself; NaN and infinities pass through); `lower` and `upper` change only `A`-`Z` and `a`-`z`.
* **Comparisons** of two expressions follow the rules of today's: true when both sides are present, of one class, and compare as the operator says; `!=` is exactly `not =`.
* **Orders**: `order by e` orders documents (or rows) by `e`'s value, missing first, then by id as today.
* **The planner**: a side with only literals and parameters is computed when the query opens, so `t > 3600 * 24` is `t > 86400` and uses an index on `t`; such a side that is missing (`1 / 0`) makes its condition false. A condition with paths on both sides, or one whose path side is an expression, never uses an index, nor does an order or a group by an expression; they read the candidates the rest of the filter gives, as `!=` does. An index still never changes a result.
* **Memory**: an expression's values are computed into a buffer the cursor keeps (`lower` and `upper` make text), `HXQ_E_NOMEM` if it cannot grow; a failed read can be called again, as today.

### The API (`include/hxq_doc.h`)

An expression is a node of the query, as a filter's are (`hxq_qn`), so the builders say everything the QL says:

```c
hxq_qn hxq_x_path(hxq_query *q, const char *path);         /* the value at a path */
hxq_qn hxq_x_value(hxq_query *q, hxq_value v);             /* a literal or a parameter */
hxq_qn hxq_x_arith(hxq_query *q, hxq_arith op, hxq_qn a, hxq_qn b); /* HXQ_ADD, _SUB, _MUL, _DIV, _MOD */
hxq_qn hxq_x_neg(hxq_query *q, hxq_qn a);
hxq_qn hxq_x_fn(hxq_query *q, hxq_fn f, const hxq_qn *args, uint32_t n); /* HXQ_FN_ABS, ... */
hxq_qn hxq_q_cmpx(hxq_query *q, hxq_qn a, hxq_op op, hxq_qn b);
hxq_qn hxq_q_inx(hxq_query *q, hxq_qn a, const hxq_value *v, uint32_t n);
hxq_status hxq_query_orderx(hxq_query *q, hxq_qn e, int desc);
/* milestone 58 */
hxq_qn hxq_x_agg(hxq_query *q, hxq_agg kind, hxq_qn e);   /* e -1: count(*) */
hxq_status hxq_query_selectx(hxq_query *q, hxq_qn e, const char *name);
hxq_status hxq_query_groupx(hxq_query *q, hxq_qn e, const char *name);
```

An expression node where a filter is wanted (or the other way) is `HXQ_E_INVALID`, kept as the query's error as today. `hxq_q_cmp(q, path, op, v)` is `hxq_q_cmpx(q, hxq_x_path(q, path), op, hxq_x_value(q, v))`, and every older builder keeps its meaning.

### Rows (milestone 58)

* **Projections**: `select price * qty as total, name` gives each document's computed field, absent when it is missing.
* **Aggregates of expressions**: `sum(price * qty) as revenue`, `avg(abs(delta)) as dev`, `count(distinct lower(name)) as names`; their meaning is the aggregate's over each document's value.
* **Groups by expressions**: `group by floor(t / 3600) as hour`: documents whose values of the expression are equal are a group, those where it is missing one more; the row's field is the name. Several group items may mix paths and expressions.
* **Items over a row**: in an aggregate query, an item may combine aggregates and group fields: `max(temp) - min(temp) as spread`, `sum(x) / count(*) as m`, `hour * 3600 as start`. Its paths name group fields (a group path by path, a group expression by its name), and every path outside an aggregate must be one ("not a group path: use an aggregate"); an aggregate inside an aggregate is an error.
* **`having` and the rows' `order by`** take expressions of row fields (`having spread > 5`, `order by revenue / n desc`).
* **The planner's aggregate plans** (an end, rows in an index's order, a run at a time, the collection's count) are chosen only for aggregates and groups of plain paths, as today; an item over a row is computed from its row and changes no plan.

### The tool

* `find` takes them as any query; its help lists the operators and functions.

### Milestones (each a separate commit)

57. **Expressions in filters and orders**: the grammar (one expression parser under the comparisons, the compatibility rules above), the exact arithmetic and the functions (`src/hxq_expr.c`, new, beside `src/hxq_agg.c`'s exact sum), missing values, comparisons of two expressions, `in` on an expression, `order by` an expression, constant sides computed at open for the planner, the builders, `QUERY.md`, the tool's help. Tests:
    * `tests/expr.c` (new): each operator and function on random numbers of every class and magnitude (int64 and uint64 edges, doubles of any bit pattern, subnormals, infinities, NaN, -0.0) against an exact model (a big rational in the test): every result the exact integer or the nearest double, ties to even; equal values in different encodings giving identical bytes; division and remainder by zero missing; `length`, `lower`, `upper` and `coalesce` on every class;
    * `tests/query_model.h` learns expressions (`qm_exprs`: off, every older round draws as it did); `tests/query.c`'s random filters compare expressions (both sides, missing operands, constant sides on indexed paths) and order by them, built in C and written in the QL, with and without indexes, in the expiring rounds, every result the model's; the allocation sweep runs one with `lower`;
    * `tests/ql.c`: precedence and brackets, every compatibility rule (`null = 1`, `1 = x`, `a-b`, `a - b`, `x = -y`, `x = y`, `"a" > y`), functions and their errors, `[*]` in an expression refused, the token soup;
    * `tests/dindex.c`: constant sides planned on an index (and a missing one reading nothing), conditions with paths on both sides never, each result a full read's; `tests/docsnap.c`: a snapshot's queries with expressions against its moment.
    Done. The arithmetic is `src/hxq_expr.c` (new): a finite number is a sign, 64 bits and a power of two; a sum is exact in a fixed point total of 35 words, a product in 128 bits, a quotient 126 or 127 bits of it with the divisor made odd first (so a remainder means a fraction), a remainder by doubling modulo the divisor; one rounding gives the integer when it fits, else the nearest double. Expressions are nodes of the query (`N_XPATH`, `N_XVAL`, `N_XARITH`, `N_XNEG`, `N_XFN`), compared by `N_CMPX` and `N_INX`; a path compared with operands alone is a plain `N_CMP` whose operand (`qval.expr`) is computed into `q->fold` when the first cursor opens, so the planner sees it as any other. Computed values go into the query's scratch buffer, emptied for each document; `lower` and `upper` are the only ones that can need more of it. The QL has one parser for conditions and expressions (`src/hxq_ql.c`: `or_` down to `atom`, each giving a truth or a value). Changes and findings:
    * **A bug found by the model**: `hxq__cbor_cmp` took every integer below -2^63 as below every double, so CBOR's -2^64 was not the double -2^64 (and the integers between them compared wrongly with doubles there). Fixed (`int_dbl`); `tests/expr.c` pins it.
    * **A match that runs out of memory is matched again**: a streamed cursor keeps the candidate it was matching (`rematch`), so the next call goes on from it; before, a filter never allocated.
    * **The comparison is a level too**: `a = 0 + 1 + ... + 1` takes 63 `+`, not 64 (each operator a level above its operands, the comparison one above its sides), as QUERY.md's nesting says now.
    * **A side computed missing makes its condition false and uses no index**; the plan said it would read nothing, which only a condition in every combination could. It reads what the rest of the filter gives.
    * **Errors that are now queries, or other errors**: `a = b` compares two fields; `a = -infinity` is `a = -(infinity)`, a field; `a = -` says "expected a value"; `count (*) = 1` says "no such function" (at the name). `x = [1]` stays an error: where a value is read, a path starts with a name byte. In a number a sign is taken only first and after `e`, so `x = 1+2` and `x = 1-2` are sums (they were bad numbers).
    * **Expressions are of documents for now**: `having` compares a field with a value ("having compares a field with a value"), and an aggregate query's order key names a row field (an expression there is "not a field of the rows"; `hxq_query_orderx` is `HXQ_E_INVALID` at the open); milestone 58 lifts both.
    * `hxq__cbor_float_bytes` (`src/hxq_cbor.c`): a double in its shortest width, into bytes, for results that need no buffer.

    Tests:
    * `tests/expr.c` (new, 6) against `tests/num_model.h` (new: fractions of 5,120-bit integers, rounded by bisecting the doubles' bit patterns and comparing exactly): 4,000 pairs of random numbers (int64 and uint64 at their edges, CBOR's least integers, doubles of any bit pattern in every float width, powers of two and their neighbours, subnormals, infinities, NaN, -0.0), each through the five operators, every result the model's bytes (6,547 integers, 1,828 infinite, 1,387 NaN, 112 missing, 930 subnormal); negation and the five rounding functions on 4,000 more; 48 pinned edges; 2,000 integers as an integer, a wide double and a narrow one, giving identical bytes through every operation; what is not a number, missing; 20,000 pairs ordered as the model orders them.
    * `tests/query.c`: rounds 11 to 13 of the random filters have expressions (`qm_exprs`; with arrays, expiring, on the ordered index): 643 filters comparing expressions and 459 orders by one, each the model's, built in C and written in the QL; rounds 12 and 13 of the index test (indexes of one path, compound ones): 1,200 queries with expressions, 1,009 through an index, each a plain read's and the model's, never in an index's order when the first key is an expression; the allocation sweep runs one streamed with `upper` and `lower` and one sorted on the index by computed keys (980 points).
    * `tests/ql.c`: `expressions` (56 queries: precedence, every compatibility rule, the functions, `[*]` as a side, orders; the builders, their refusals, a computed side rebound), `expressions_nest_64_deep`, 25 new errors (and three old ones that are queries now or say otherwise), and the operators and functions in the token soup.
    * `tests/dindex.c`: `expression_plans` (22 queries, each plan pinned and each result a full read's); `tests/docsnap.c`: rounds 30 to 39 have expressions (99 queries comparing them, 133 orders by one); `tests/tool.c`: `expressions_in_find`.

    Mutation checks: 23 of 24 planted bugs caught, one only after the allocation sweep's streamed query was made to match its first document (whose match is the first to want the scratch: a match that ran out of memory and was not tried again lost no matching document before). The one left is equivalent: a division's remainder left out of its rounding. Whenever there is a remainder, some bit of the 126-bit quotient below the rounding position is set already (the numerator is shifted 63 places or more, so a quotient with its lowest 72 bits zero leaves a remainder that is a multiple of 2^63, and of 2^72 when the divisor passes 2^63, which shifts it 126: below the divisor, only zero), so the remainder never changes a result.
58. **Expressions in rows**: computed fields in projections, aggregates of expressions, groups by expressions, items over a row, `having` and the rows' order on expressions, the builders' `hxq_x_agg`, `hxq_query_selectx`, `hxq_query_groupx`; README, AGENTS.md, an example (`examples/doc_hourly.c`: readings per sensor and hour, the mean and the spread, the hours with a spread over a bound). Tests:
    * `tests/agg_model.h` learns them; `tests/query.c`'s random aggregate queries and projections use them (in C and the QL, with indexes, and counting that the aggregate plans are taken only for plain paths), row for row the model's; the allocation sweep runs a group by an expression with an item over its rows;
    * `tests/ql.c`: names needed with `as`, items naming group expressions, an aggregate inside one, plain paths outside a group, the builders' refusals; `tests/dindex.c`: groups by an expression never in an index's order, each a full read's;
    * `tests/docsnap.c`: computed rows on snapshots; `tests/tool.c`: `find` with expressions in a filter and in rows.
    Done. A row's columns are now the groups, the aggregates (an item's own ones among them, hidden: no name, no field), the computed items, then the order keys that are expressions; an expression over a row reads a path as the field it names (`row_col`) and an aggregate node (`N_XAGG`, new) as its column. `hxq_query_selectx` takes an aggregate as a named one, a path alone as a plain item, and anything else as a computed item, whose aggregates it registers hidden; a group or aggregate of an expression keeps it (`qgroup.expr`, `qagg.expr`) and computes it for each document. The QL reads a `select` item as an expression in which an aggregate is an operand (its argument's first operand a path, as before), and classifies it: a path or an aggregate of a path or `*` goes the old way (default names), anything else needs `as`. Changes and findings:
    * **A computed item is written in the canonical form**, in a projection too (the plan said "absent when missing" and nothing more): `coalesce(x, 0)` and a literal would otherwise show their encodings (`-0.0`, `1.0`), so a row would depend on how a value was written, which rows never do. A plain path item stays the document's value. `QUERY.md` says so.
    * **`group by a as h` is allowed**: a path named is a group of one expression, its field `h`; the random queries' group expressions are sometimes a path alone, and the builders took one, so the QL does too. Its path then names no field (`order by a` is "not a field of the rows").
    * **An item's paths name group fields and aggregates' names, never another computed item** (they are computed in turn, each from the groups and aggregates); `having` and the order name computed items too. A path alone given to `hxq_query_selectx` is `hxq_query_field`'s plain item, which names a group.
    * **Aggregate words are operands anywhere in a `select` item** now (`select a + count(*)`), still only there: elsewhere `count(...)` is "no such function", and `select median(a)` says so at the name.
    * The random model of rows (`tests/agg_model.h`) works on the model's values (`qv`) instead of ranks, and sums a document's own encoding (a double stays a double, as the library sums it); the older rounds draw and compare as before.

    Tests:
    * `tests/query.c`: rounds 9 to 11 of the random aggregate queries have expressions in rows and filters (one expiring on the ordered index, one on compound indexes): of 3,600 queries, 211 groups by expressions, 292 aggregates of them, 626 items over the rows with 350 aggregates of their own, 207 order keys and 167 `having` comparisons, every row the model's, built in C and written in the QL, and never an aggregate plan for a group or aggregate of an expression; rounds 4 and 5 of the projections: 604 computed items, each row the model's; the allocation sweep runs a group by an expression with aggregates of expressions, an item over the rows, `having` and an order on expressions, and a projection of computed items (1,324 points).
    * `tests/ql.c`: `expressions_in_rows` (33 queries: computed items, aggregates and groups of expressions, items over the rows, `having` and orders on expressions, names and every error; the builders and their refusals; a plain item's value beside a computed one); `tests/dindex.c`: `row_expression_plans` (14 queries, each plan pinned and each row a full read's); `tests/docsnap.c`: from round 30, snapshots' aggregate queries have them (98 groups by expressions and items); `tests/tool.c`: `expressions_in_find` in rows; `examples/doc_hourly.c`.

    Mutation checks: 17 of 18 planted bugs caught, two only after tests were added for them (two order keys that are expressions both read from the first one's column, and an item after one that starts with an aggregate losing its place for error messages), and three by tests written for them before the run (an item naming another computed item, an aggregate's argument read as a value, a path alone given to `hxq_query_selectx` made computed). The one left was equivalent, and is gone: the end plan's check that its aggregate is of no expression, which its check for a path already makes (an aggregate of an expression has none).

Not in this phase: indexes of expressions, `[*]` inside an expression (one element's values together), conditions as values (`select a > b as big`), text concatenation and other text functions, Unicode case, scalar `least` and `greatest`, dates and times, expressions in `in` lists, chained comparisons, aggregates written in `having` or the rows' order (they name an item instead), and items that use other computed items.

## 31. The road to 1.0 (Phases 25-29)

Decided (2026-12-26): hxql goes to a **1.0 release** after four more feature phases and a phase of readiness, and 1.0 is capped there: what is not below comes after 1.0, additively (the promise below allows new formats and new functions). The features come first, so that the API review, the fuzzing and the documents cover what 1.0 ships. Each feature phase is planned in detail (its own section, as before) when it starts; the milestone numbers below are their places, not yet their plans. The choices marked *(default)* were made while writing this and can be overruled before their milestone starts.

### The phases

* **Phase 25: encryption at rest** (milestones 59-60). Records encrypted and authenticated with a key the caller gives (ChaCha20-Poly1305 from Monocypher, vendored: never a cipher of our own), keys and values both, and the checkpoints and saved indexes; a wrong key or a changed byte is `HXQ_E_CORRUPT`, never wrong data. A format step; a compaction encrypts a database, decrypts one, or changes its key; the tool and the flash adapter follow.
* **Phase 26: partial updates** (milestones 61-62). A document changed in place without the caller reading and rewriting it: set, unset, increment (an atomic counter), push to and pull from an array, each written as expressions (`n = n + 1`), to one document or every match of a query, in one transaction; indexes, unique ones and the feed kept right. In the C API, the QL and the tool.
* **Phase 27: element match and unwind** (milestones 63-64). One array element meeting several conditions (`any(items, sku = "x" and qty > 2)`), on a multikey index where one fits; and `[*]` in `group by` and `select`, a row per element (`group by tags[*] select count(*)`, `sum(items[*].price * items[*].qty)` of one element's values together).
* **Phase 28: better indexes and explain** (milestones 65-66). Indexes of an expression (`lower(email)`, unique too; `floor(t / 3600)`), used by a query that writes the same expression; partial indexes, of the documents a filter selects; covering, an aggregate query answered from an index's keys alone without reading documents (not projections: section 35); and a public `hxq_query_explain` (the plan a query takes, and why), with the tool's `explain`.
* **Phase 29: 1.0 readiness** (milestones 67-74, planned in section 36): below, beginning with a review of the cryptography by an outside person.

Not before 1.0: full-text search, joins across collections, schema validation beyond unique indexes, values streamed in parts (blobs), sorts and groups that spill out of memory, language bindings, a CMake build, an amalgamated single file, and keys' index out of RAM (a 2.0 question, if ever).

### What 1.0 promises (`docs/STABILITY.md`, new)

* **Versions are semantic** *(default)*: within 1.x, the public API (`include/hxql.h`, `hxq_storage.h`, `hxq_doc.h`) only grows; a program written for 1.0 compiles and behaves the same with any 1.x. Every status code, flag value and enum value keeps its number. A function or field may be deprecated (said in its comment) and is removed only in 2.0.
* **Files are forever** *(default)*: every 1.x opens every format from 1.0 to the newest it knows, and writes a newer format only when asked (an open flag or option, as today); a compaction never takes a file to an older one. `docs/FORMAT.md` is the format's specification and is frozen for each major it describes.
* **The ABI** is promised within 1.x for the shared library *(default)*: public structs whose size callers see (`hxq_options`, `hxq_value`, `hxq_storage`, ...) get reserved room now, or grow only through a size field, so that a program built against 1.0 runs with a later 1.x `libhxql.so.1`.
* **What is not promised**: anything named `hxq__` or declared outside `include/`; the exact plan a query takes (an index never changes a result, as `QUERY.md` says, but which one is used may); performance; the tool's output (but its exit codes are).
* **Non-goals, written down**: one writer at a time; every key's index entry held in RAM (values and documents are on storage, keys' hashes and offsets are not), so a database's key count is bounded by memory; no network server. These are design, not omissions.

### Phase 29: 1.0 readiness (milestones, each a separate commit)

(The outline. Section 36 is the plan: there the review's findings are milestone 73 and the release 74.)

67. **Cryptography review**: once every 1.0 feature is in (Phases 25 to 28) and before the API and formats freeze, a person with experience in cryptography, not the author and not an AI, reviews what is ours around Monocypher. Monocypher itself is not in question (its own audit and releases stand for it); the vendored copy is checked against its release.
    * **What is reviewed**: `src/hxq_crypto.c` (RFC 8439's framing, in pieces) and its use in `src/hxq_db.c`: how the caller's key and a file's salt give the keys used; nonces (a random prefix and a counter) never repeating under a key, through reopens, crashes, copies, compactions and replicas; what each tag covers, and what someone who can change the file can still do (records swapped, dropped or cut off, an old file put back); rekeying, encrypting and decrypting; shared readers; the randomness and the key the caller gives; wiping.
    * **Prepared here**: `docs/CRYPTO.md` (new): the design, the threat model, what is promised and what is not (lengths, and how many records there are, show), and where each part is in the code and the tests, so that the reviewer need not work it out.
    * **The reviewer is found by the user.** Every finding is fixed or written down in `docs/CRYPTO.md` with its reason; a fix that changes the format is a format step, made before the freeze. Who reviewed, which commit and when are recorded there. A later change to that code before 1.0 goes back to the reviewer.
    * **1.0.0 waits for it**: without a finished review, 1.0 does not promise encryption at rest (it is documented as experimental, outside `STABILITY.md`'s promise), or is not released: the user's choice then.
68. **API review and freeze**: every public declaration read once more, against `STABILITY.md`'s promise. What is wrong or will be is fixed now, while nothing depends on it:
    * **Formats chosen by number** *(default)*: `hxq_options.format` (0: the default, the oldest format with what the database uses, as now) names the least major an open creates or a compaction converts to (made in milestone 65, section 35; here it is reviewed with the rest); `HXQ_OPEN_SAVE_INDEXES` and `HXQ_OPEN_COMPOUND_INDEXES` stay as names for 7 and 10, documented as such (`HXQ_OPEN_COMPOUND_INDEXES` already means 10.0 and multikey, which its name does not say).
    * **Room to grow**: reserved fields (or a leading size) in the public structs callers allocate; `hxq_version()` (the library's version at run time, beside the macros) so a program can check what it is linked with.
    * **Duplicates and names**: the builders' pairs (`hxq_q_cmp` / `hxq_q_cmpx`, `hxq_query_order` / `_orderx`, `hxq_query_field` / `_selectx`) stay, documented as path shorthands of the expression forms; any name that reads wrongly now (each listed in the milestone's notes) is renamed with no alias, since nothing depends on it yet.
    * **Exported symbols**: an `HXQ_API` mark on every public function (visibility on GCC and clang, `dllexport`/`dllimport` on Windows), the rest hidden in a shared build; a test that lists the shared library's symbols and finds exactly `include/`'s.
    * `docs/STABILITY.md`; the version stays 0.x until milestone 73.
    Tests: `tests/api.c` (new): every public function and constant is there and has the value the headers promise (pinned numbers for every status, flag and enum, so a renumbering fails); `hxq_version()`; the options with reserved room zeroed by `hxq_options_init`; and every existing suite, changed only as the renames require.
69. **Packaging**: `make install` (`PREFIX`, `DESTDIR`) of the headers, the static library, a shared library (`libhxql.so.1`, its soname the major; `hxql.dll` with its import library under mingw), `hxql.pc` for pkg-config, and the tool; `make uninstall`; the documents layer in by default, `DOCS=0` too. Tests: a test (in `make test`, and under wine for the DLL) that installs into a scratch prefix and builds and runs `examples/` against it with only `pkg-config --cflags --libs hxql`, statically and shared; the symbol check of milestone 68 on the installed library.
70. **Hostile files**: whatever a file holds, opening and reading it returns a status (`HXQ_E_CORRUPT`, `HXQ_E_FORMAT`, ...) and never crashes, reads out of bounds, leaks, loops, or allocates more than the file's size justifies. Tests:
    * `tests/fuzz/` (new): entry points for libFuzzer (`make fuzz`, clang `-fsanitize=fuzzer,address,undefined`, outside `make test`): a database image opened (RAM storage holding the bytes, every open flag that changes reading: check-all, shared, ordered) and read through (iteration, the feed, `hxq_docs_open`, every collection scanned and every index built and checked); a checkpoint section; a query text; JSON and CBOR documents; the LZ decoder (as `tests/lz.c` does now). Seeds: images of every format from 1.0 to 10.0 made by the tests, kept in `tests/fuzz/corpus/`.
    * `tests/hostile.c` (new, in `make test`): the same entry points driven deterministically: every seed image with each byte changed in turn (and bits flipped, lengths set huge, records cut, sections swapped), each run under the sanitizers with an allocation budget of a multiple of the image's size; any open that succeeds must then pass `HXQ_OPEN_CHECK_ALL`'s checks or report corruption, never something else.
    * Whatever the fuzzer finds is fixed, and its input added to the seeds.
71. **Portability**: the suites on a **32-bit** target and a **big-endian** one, besides Linux x86-64 and Windows (wine) as now. `make test-32` (gcc `-m32`, or i686 mingw under wine) and `make test-be` (a big-endian cross compiler, s390x or ppc64, run with qemu-user, which this machine has); each target says what it needs and skips when that is missing. **They need packages this machine does not have** *(default: installed by the user before the milestone)*: `gcc-multilib` (or `gcc-mingw-w64-i686`) and `gcc-s390x-linux-gnu` with its libc. Everything that is not portable is fixed (sizes assumed 64-bit, `size_t` against `uint64_t` lengths, alignment); the golden format tests must give the same bytes everywhere.
72. **Benchmarks and documents**:
    * `make bench` (`tools/bench.c`, new: not a test): puts, gets, deletes, scans, ordered ranges, opens (from a checkpoint and not), compactions, document writes with and without indexes, queries with and without one, aggregates; and memory per key and per index entry. Its results on this machine, with the machine named, in `docs/PERF.md`; a rerun says how far it moved.
    * `docs/GUIDE.md` (new): getting started, keys then documents then queries, the choices an embedder makes (storage, sync, compaction, flash, checkpoints, the allocator), and what not to do (one writer; cursors make writes busy; snapshots for long reads).
    * `docs/API.md` (new): every public function, grouped, with its statuses, generated from nothing but kept beside the headers (a test checks every public function is in it).
    * `CHANGELOG.md` (new): the 28 phases as what a user gets, and the format majors.
    * README trimmed to an introduction that links the rest; `PLAN.md` stays as the history.
73. **1.0.0**: the version macros and `hxq_version()` say 1.0.0, the shared library is `libhxql.so.1.0.0`, `STABILITY.md` takes effect, every check runs once more (hxci, `DOCS=0`, TSan, wine, the 32-bit and big-endian targets, a fuzzing run of an hour per entry point with nothing found, mutation checks of milestones 68 to 70), and the release is tagged `v1.0.0` (pushed only on approval).


## 32. Phase 25: encryption at rest

Decided (2026-12-26): Phase 25 encrypts a database with a key the caller gives: whoever has the file, or a flash image, without the key reads no key and no value, and a changed byte, or a wrong key, is an error, never wrong data. It is the first phase of the road to 1.0 (section 31). The choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### Why a format step: 11.0

Every reader before 11.0 would take ciphertext for keys and values. So an encrypted database is **format 11.0** (10.0 and more); a database that is not encrypted never becomes 11.0. A new database is created encrypted when a key is given, and a compaction encrypts one, decrypts one (the one way a compaction writes an older major: the copy is what it would be without encryption), or changes its key.

### The cipher

* **ChaCha20-Poly1305** (RFC 8439), with **HChaCha20** to derive keys, from **Monocypher** 4.0.3, vendored (`third_party/monocypher`, its CC0 option) *(decided 2026-12-25: no cipher of our own; changed from "in C99, in the library" during milestone 59)*; `src/hxq_crypto.c` (new) is RFC 8439's AEAD construction over it, in pieces. ChaCha20-Poly1305 is fast in plain C on any CPU (no tables, so no cache-timing leaks), small, and specified with test vectors. AES-GCM would want hardware to be fast and constant-time.
* **Keys**: the caller gives a 32-byte master key. Each copy of a database (a new file, a compaction's copy, a snapshot's copy) draws a random 16-byte **salt**, and its records are encrypted under the key HChaCha20(master key, salt): a compaction starts afresh under a key of its own. A passphrase is the caller's to turn into a key (no KDF in the library) *(default)*.
* **Nonces**: 12 random bytes for each record, drawn from a random source the caller gives *(default)*. Under a key per copy, 2^32 records a copy keep the chance of a repeat negligible; a compaction (a new copy) starts the count again. Deriving nonces from offsets was the other way, and fails: a rollback, or a cut-off unsynced tail, writes new records at old offsets.
* **Randomness**: the library has no OS access, so the caller gives `random(ctx, buf, n)`; the file adapter's source offers `hxq_random_os` (getrandom or /dev/urandom on POSIX, BCryptGenRandom on Windows) for those who have an OS. A database opened read-only needs none. A random source that fails is `HXQ_E_IO`, and nothing is written.

### What is encrypted (`docs/FORMAT.md` changes with it)

* **A KEY record** (op 6, new), the first record of every encrypted copy: `"HXQLKEY\0"`, the salt, and 16 zero bytes encrypted with nonce 0 under the copy's key, with their tag: an open checks it, and a wrong key (or none) is **`HXQ_E_KEY`** *(default; new status)*, not `HXQ_E_CORRUPT`, so a caller can tell a wrong key from a damaged file.
* **PUT and DELETE**: the key and the stored value (with the 6.0 expiry time and the 5.0 compressed stream inside it: compression comes first) are one AEAD message. The record's key field holds the encrypted key (`klen` bytes, the same length); its value field is the nonce, the tag, then the encrypted value (`vlen` 28 more than without encryption). The associated data is the record's header (op, flags, lengths, transaction id) and its offset, so a record moved, or its header changed, fails.
* **CHECKPOINT**: its first 16 bytes (the magic, its offset) stay plain; the rest (the counts, every entry with its key's hash, and the documents' section: collections, declarations, saved indexes) is one AEAD message, as above.
* **Plain**: the file header (with major 11 and a header flag saying so), the record headers (lengths, ops, transaction ids), SYNC markers (which a reader finds by searching bytes) and COMMITs. So the file shows how many records there are, their sizes and kinds, and when it was synced; not what they hold. `FORMAT.md` says exactly this.
* **When a tag is checked**: wherever a CRC is checked today (every record read, and every record after the checkpoint at an open; every record with `HXQ_OPEN_CHECK_ALL`). Comparing a key on a hash hit decrypts the key's bytes alone (a stream cipher allows it), as today it reads them without the CRC; the tag is checked when the record is read. The CRC stays, over the ciphertext, so recovery after a power cut is unchanged.
* **Not promised**: protection against someone who can write the file cutting it back to an earlier state (a rollback of whole synced records): each record is authentic, the log's length is not. A counter kept outside the file would be needed, and is not in this phase.

### The API

```c
typedef struct hxq_crypto
{
    uint8_t key[32];                                 /* the master key */
    int (*random)(void *ctx, void *buf, size_t n);  /* 0: buf filled */
    void *random_ctx;
} hxq_crypto;

hxq_options.crypto;    /* const hxq_crypto *, NULL: none; copied at the open */
/* The next compaction (whole, in steps, or to another storage) writes its
 * copy under `to` (NULL: not encrypted); the database then goes on so. */
hxq_status hxq_compact_crypto(hxq_db *db, const hxq_crypto *to);
int hxq_random_os(void *ctx, void *buf, size_t n);   /* the file adapter's */
HXQ_E_KEY              /* a wrong key, a key missing, or one for a plain file */
```

The library wipes its copies of keys when it closes (and any key it derives). Everything else reads as before: gets, iteration, documents, queries, the feed (whose units are the plain changes), replicas (encrypted or not, each as opened), snapshots (whose copies are encrypted under the database's key, with a salt of their own).

### The tool

* `--key-file FILE` (32 raw bytes, or 64 hex digits), for every command; `info` says whether a database is encrypted; `encrypt`, `decrypt` and `rekey --new-key-file FILE` compact it so (randomness from `hxq_random_os`).

### Milestones (each a separate commit)

59. **The cipher and encrypted records**: `src/hxq_crypto.c` (ChaCha20, Poly1305, the AEAD, HChaCha20, constant-time tag comparison, wiping), format 11.0 (the KEY record, encrypted PUTs, DELETEs and CHECKPOINTs, the header flag), opens with a key (`HXQ_E_KEY`), the random source, compactions that encrypt, decrypt and change the key (whole and in steps), `hxq_random_os`, `FORMAT.md` (with a worked example under a fixed key and nonces). Tests:
    * `tests/crypto.c` (new): RFC 8439's vectors for ChaCha20, Poly1305 and the AEAD, the HChaCha20 vector; random messages through every length around the block sizes, encrypted and decrypted, every changed byte refused; the comparison constant in time (no early exit: checked by reading every byte whatever the first difference);
    * `tests/encrypt.c` (new): a model of random writes, deletes, transactions (rolled back too), expiring and compressed values, through reopens and compactions (whole and in steps, writes between), on RAM and a file: every read the model's; no key or value ever in the file's bytes (each written with a marker the image is searched for); every record's nonce different (the random source counted, the file's nonces collected); the wrong key, no key, and a key for a plain file each `HXQ_E_KEY`; every byte of a small encrypted image changed in turn: an open or a read says `HXQ_E_CORRUPT` or `HXQ_E_KEY`, never gives other data; records swapped or moved: refused; encrypting, decrypting and rekeying compactions give the same store; a failing random source writes nothing;
    * `tests/format.c`: the 11.0 header and records, pinned under a fixed key and random source; `tests/crash.c`: power cuts on an encrypted database, through an encrypting compaction; `tests/nomem.c`: its script on an encrypted database.
    Done. The cipher is Monocypher's (`third_party/monocypher`), and `src/hxq_crypto.c` builds RFC 8439's AEAD over it in pieces; the store's part is `src/hxq_db.c`, where every read of a record decrypts through `pay_xor`, every whole check goes through `rec_check` (the CRC, then the tag) and every write through `write_record`. Changes and findings:
    * **The cipher is vendored, not written** (decided 2026-12-25, in another session; the plan above had it in C99 in the library): Monocypher 4.0.3, its release checked against the SHA-512 Yocto's recipe pins, renamed `hxq__mc_` by its own `change-prefix.sh` (so it never clashes with a program's own Monocypher; its test suite passes renamed). Only the AEAD's framing is ours (the MAC key from block 0, the padding, the lengths), because Monocypher's AEAD takes each call as a message and a record is read and written in chunks. The bytes did not change: RFC 8439's vectors, tags pinned from pyca/cryptography and the 11.0 worked example pass on it as they did on the code it replaced.
    * **A nonce is a random 8-byte prefix and a count** (the plan said 12 random bytes a record): the prefix is drawn when a writer first seals a record, and again if its 32-bit count wraps, so a random source is asked once per session instead of once per record, and two records of one session never share a nonce whatever the source. A rollback or a cut-off tail that writes at an old offset is under a later count.
    * **Creating an encrypted database writes the header, the KEY record, a marker and a sync** before anything else; a KEY record damaged before any marker is a creation cut short: a writer starts it again, a reader sees an empty database.
    * **`HXQ_E_KEY` is appended to the statuses** (a wrong key, a key missing, or one given for a plain database); a major 11 header without its flag is `HXQ_E_CORRUPT`, 12 and up `HXQ_E_FORMAT`.
    * **A compaction re-seals each record** it copies (`cp_reseal`, `cp_delete`: checked, decrypted, sealed under the copy's key; a copy that compresses or decompresses goes through `cp_rewrite`, which seals too), so a record changed in the file while the database is open is refused, not given a tag of its own. A decrypting compaction writes 10.0.
    * **Not yet encrypted, refused with `HXQ_E_INVALID` until milestone 60**: `HXQ_OPEN_SHARED` with a key, snapshots, the change feed (and so replicas) and the documents layer on an encrypted database.

    Tests:
    * `tests/crypto.c` (new, 6 tests): RFC 8439's vectors (the block, the stream from any position, Poly1305 in two pieces split anywhere, the AEAD), the HChaCha20 vector; 20 AEAD tags pinned from pyca for lengths around the block sizes, each computed in chunks of 1 to 130 bytes, every changed byte of a message or its associated data another tag; the comparison at every length to 40, any bit anywhere.
    * `tests/encrypt.c` (new, 10 tests): a model through 8 rounds of writes, deletes, transactions, compressed and expiring values, compactions whole and in steps and reopens (3,022 sealed records seen, every nonce once, no key or value in the bytes); the wrong key, no key, a key for a plain file; every byte of a small image changed (852: 540 opens refused, 312 opened, never other data), again with the CRC made right (624: all refused); records swapped or moved; a compaction under a record changed beneath the open handle (190 bytes: all refused); encrypting, decrypting and rekeying compactions; a failing random source writing nothing; nonces after a rollback and a reopen.
    * `tests/format.c`: the 11.0 worked example pinned (its bytes computed apart from hxql in Python too); `tests/crash.c`: 2,000 power-cut trials on encrypted databases, some encrypted by a compaction midway; `tests/nomem.c`: its script on an encrypted file (291 allocation points, each failing once and from each on).

    Mutation checks: 23 planted bugs caught, two only after tests were added for them (a compaction copying a record without checking its tag, and the comparison passing over a last piece shorter than 16 bytes).
60. **Everything on top, encrypted**: shared readers (`hxq_refresh` with the key), the feed and replicas, snapshots and their copies, the flash adapter, the documents layer (its checkpoint section, saved indexes and their mapping through compactions), the tool, README, AGENTS.md, an example (`examples/kv_encrypted.c`: a database created encrypted, reopened with the wrong key and the right one, then rekeyed). Tests:
    * `tests/shared.c`, `tests/feed.c`, `tests/replica.c`, `tests/snapshot.c`, `tests/flash.c`: each runs its model again on an encrypted database (a replica encrypted, plain, or under another key); `tests/docckpt.c`, `tests/docshared.c`: indexes saved in encrypted checkpoints, loaded and mapped entry for entry a build's; `tests/docs.c`: its allocation sweep encrypted;
    * `tests/crash.c`: documents and a flash image encrypted under power cuts; `tests/tool.c`: `--key-file`, `info`, `encrypt`, `decrypt`, `rekey`, a wrong key's message and exit code.
    Done. No new format: the store's part is in `src/hxq_db.c` (readers given the key, their switch to a compaction's file, snapshot copies sealed under a salt of their own through `reseal`, `hxq__db_rec_check`), the feed's in `src/hxq_feed.c`, the tool's in `tools/hxql.c`. Changes and findings:
    * **The feed reads records through the store's checks** (`hxq__db_rec_check`: the CRC, then the tag, the key decrypted) instead of its own CRC loop, and passes over the KEY record as it does markers and checkpoints; a CHECKPOINT's seal is not checked there (the feed never reads its contents), only its CRC. A new database's feed starts after its KEY record and marker, so an empty encrypted primary's position is there, not at 32.
    * **A reader follows the writer's compactions under its key**: the new file is opened with the reader's key; a copy under another key (a rekey), or not encrypted (a decrypting compaction's, or a file someone put there: nothing in it has a tag; milestone 60 as committed followed it, changed right after), is `HXQ_E_KEY`, the reader staying where it was until opened again with the new key, or with none. A reader opened before the database's creation was synced sees it empty and checks the KEY record at the refresh that first finds a marker.
    * **A snapshot's copy is encrypted as its database is**, under a salt of its own (a KEY record of its own, each record re-sealed for its new offset, the position key and the checkpoint sealed); `cp_reseal` became `reseal`, which a compaction and a snapshot copy share. A document snapshot's copy carries its section in that checkpoint.
    * **The documents layer and the flash adapter needed no code**: documents are read through the store's decrypting reads, the checkpoint section and saved indexes are sealed with the checkpoint, and the flash adapter is below encryption.
    * **The tool**: `--key-file FILE` (32 bytes, or 64 hex digits) for every command, `info` saying `encrypted yes|no`, and `encrypt` (the key file's key is the copy's: the database is opened without it), `decrypt` and `rekey --new-key-file FILE`; a file that is not a key, or cannot be read, exits 1 with why, a key option a command does not take exits 2. Its usage text passed C99's 4095-byte limit for a string and is now three.
    * **Tests run encrypted through one switch** (`tests/test_key.h`): every open of a suite sets `o.crypto = test_key`, and a model test's body runs again through `tk_run` with a fixed key and a deterministic random source. Each plain twin sets `test_key` to NULL first, since a failed check jumps out of an encrypted body before `tk_run` can.
    * **A bug the encrypted twins found**: ordered iteration over a snapshot returned keys not decrypted and never checked their tags (it read records by their CRC alone); it now reads through `rec_check`.
    * **A step's budget has to exceed what is written between two steps**, or a compaction in steps never reaches the log's end: a sealed record is 28 bytes longer, and the documents' allocation sweep, writing one document before each 64-byte step, never finished encrypted. `hxql.h` says so now; the sweep's encrypted steps are 128 bytes.
    * An encrypted database is 11.0, so 7.0's saved indexes and 10.0's compound and multikey indexes are there from its creation: the crash suite's encrypted document trials declare compound and multikey indexes at once instead of converting.

    Tests:
    * encrypted twins of the model tests in `tests/shared.c` (5, and readers through compactions that encrypt, rekey and decrypt, and readers opened before the key was synced), `tests/feed.c` (7), `tests/replica.c` (5, and a chain of replicas each plain or under one of two keys), `tests/snapshot.c` (10), `tests/flash.c` (5, power cuts at every operation and compactions cut at every operation among them), `tests/docs.c` (5, its allocation sweep among them), `tests/docckpt.c` (6: saved indexes, compactions keeping them, refreshes following the notes, each entry for entry a build's), `tests/docshared.c` (3), `tests/docsnap.c` (4) and `tests/crash.c` (5: documents, replicas, snapshot and document copies and document purges under power cuts);
    * `tests/tool.c`: `keys_and_encryption` (created encrypted, no key or value in the file, a wrong key's message and exit code, read-only and shared, a backup encrypted under a salt of its own, rekey, decrypt, encrypt, documents and indexes, every usage error) and `flash_image_encrypted`;
    * `tests/encrypt.c`: 200 bytes of live records changed in turn under an open handle, their CRCs made right: the feed, an ordered snapshot and a snapshot's copy each refuse every one.

    Mutation checks: 15 planted bugs caught, three only after tests were added or corrected for them (a snapshot's copy sharing its database's salt, a reader keeping the old file's nonce through a compaction, and the feed's record check passing over the tag).

Not in this phase: a passphrase KDF, keys from a hardware store, protection from rollback to an earlier synced state, hiding record sizes and counts (padding), encrypting only some namespaces or collections, and a cipher other than ChaCha20-Poly1305.

## 33. Phase 26: partial updates

Decided (2026-12-26): Phase 26 changes documents **in place**: a caller says what to change (`set n = n + 1`, `unset draft`, `push tags "new"`) and hxql reads, changes and writes each document itself, in one transaction, for one document or every document a filter selects. A counter needs no read by the caller and no retry: one writer and one transaction make each update atomic. It is the second phase of the road to 1.0 (section 31). The choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### No format step

An update writes each changed document whole, as `hxq_doc_put` does: a PUT record of its canonical bytes. Nothing new is written, so any database the documents layer opens can be updated, and the feed, replicas, snapshots, shared readers, checkpoints and compactions see ordinary puts.

### The actions (`docs/QUERY.md` gains a section, "Updates")

```
set n = coalesce(n, 0) + 1
set price = price * 1.1, updated = ? where kind = "book" and price < 20
unset draft, set state = "published" where reviewed = true
push tags "new", pull tags "old" where tags[*] = "old"
add tags "seen" order by t desc limit 10
```

* **`set p = e`**: the value of expression `e` (section 30's expressions: arithmetic, functions, paths, values, parameters) at path `p`. Missing maps on the way are made (`set a.b.c = 1` on `{}` gives `{"a": {"b": {"c": 1}}}`); an array index must exist (`set a[2] = x` on a shorter array is a failure, not a pad of nulls) *(default)*. **A missing result unsets `p`** *(default)*: "missing in, missing out" carries through, so `set n = n + 1` leaves a document without `n` without one; `coalesce(n, 0) + 1` starts a counter.
* **`unset p`**: removes the field (an array's element: removed, the later ones moving up), nothing if absent.
* **`push p e`**: appends `e`'s value to the array at `p`, making `[e]` if `p` is missing; nothing if `e` is missing. **`add p e`**: the same, unless an element already equals it (equality as `=` has it: `1` and `1.0` are one value) *(default; a set's "add to set")*. **`pull p e`**: removes every element equal to `e`'s value; nothing if `p` is missing or `e` is.
* **Every right side is computed from the document as it was** *(default; as SQL's `UPDATE` does)*, then the actions apply in order: `set a = b, b = a` swaps. Two actions on one path, or one on a path inside another's (`set a = 1, unset a.b`), are refused when the update is built (`HXQ_E_INVALID`): their order would matter.
* **Paths** are plain (names and indexes); `[*]` in an action's path is refused (every element changed is a later question).
* **What an update may not make** is refused for that document and so for the whole update (nothing written): a path through a value that is not a map or array (`set a.b = 1` where `a` is a number), an index past an array's end, a `push` onto a value that is not an array, a document that would exceed `max_value_len` (`HXQ_E_TOO_LARGE`), a unique index's value already held (`HXQ_E_EXISTS`). The first three are **`HXQ_E_TYPE`** *(default; a new status, appended)*: a document's shape, not the update's text, is wrong, and the caller can tell the two apart.

### Which documents

* **One document**: by collection and id (`HXQ_NOT_FOUND` if absent or expired). With `HXQ_UPDATE_UPSERT` *(default)*, an absent one is updated from an empty map and stored (a counter made by its first increment).
* **Every match**: the query's filter selects them (no filter: all), and `order by` with `limit` and `offset` choose some (`... order by t desc limit 10`: the newest ten). Expired documents are never matched.
* **The matches are found first, then changed** *(default)*: their ids are collected (in memory, as a sort's keys are: `HXQ_E_NOMEM` if they do not fit), and each is read, changed and written in id order. So an update of an indexed path, read through that index, never meets a document it has already changed (the "Halloween problem"), and the documents it changes are exactly those that matched before it began.
* **A document left as it was is not written**: when its new canonical bytes equal its old, no record, no feed unit, and it counts as matched, not changed.
* **Expiry is kept**: an updated document expires when it did *(default; unlike a put, which replaces it with one that never expires)*.

### Atomicity

* **An update is a transaction**: on its own (none open), it begins and commits one: every document changed or none, across a crash too.
* **Inside the caller's transaction** it is part of it. Everything that can refuse a document (types, sizes, unique values) is checked for every match before anything is written: computing each new document once to check it, and once more to write it, so the memory held is one document at a time. A failure after that (`HXQ_E_NOMEM`, `HXQ_E_IO` in the middle of the writes) cannot be taken back alone, so it **fails the transaction** *(default)*: every later write in it and its commit return that status, and only `hxq_docs_rollback` ends it.
* **Unique indexes** are checked document by document in the order written, against the store as it then is: an update that would swap two documents' unique values is refused *(default; checks deferred to the commit would be a larger change)*. The check of the first pass sees the values the update's own earlier documents would take, so a refusal is never discovered in the second.
* **The counts, the indexes** (multikey, compound, unique), **the feed** (one unit per changed document, the whole update one transaction's units) and **shared readers** follow, each as for puts; a cursor open makes an update `HXQ_E_BUSY`, as it does a put.

### The API (`include/hxq_doc.h`)

```c
/* Actions, on a query (its expression builders give the values): */
hxq_status hxq_query_set(hxq_query *q, const char *path, hxq_qn e);
hxq_status hxq_query_unset(hxq_query *q, const char *path);
hxq_status hxq_query_push(hxq_query *q, const char *path, hxq_qn e);
hxq_status hxq_query_add(hxq_query *q, const char *path, hxq_qn e);
hxq_status hxq_query_pull(hxq_query *q, const char *path, hxq_qn e);

/* Every match of q (its filter, order, offset, limit): *matched, *changed. */
hxq_status hxq_query_update(hxq_docs *docs, const char *coll, hxq_query *q,
                            uint64_t *matched, uint64_t *changed);
/* One document; flags: HXQ_UPDATE_UPSERT. *changed: 0 or 1. */
hxq_status hxq_doc_update(hxq_docs *docs, const char *coll, const void *id, uint32_t idlen,
                          hxq_query *q, uint32_t flags, int *changed);
HXQ_E_TYPE   /* a document whose shape an update cannot change so */
```

An update is a query with actions *(default)*: the actions' values are expressions, which are nodes of a query, and the filter and order an update selects with are a query's. A query with actions cannot be opened as a cursor, and one with groups, aggregates or projected items cannot have actions (`HXQ_E_INVALID`); `hxq_doc_update` uses only the actions (a filter given is `HXQ_E_INVALID`, not silently ignored). Parameters bind as for any query.

### The QL and the tool

* An update's text is its actions, separated by commas (`set` taking several assignments, `set a = 1, b = 2`), then optionally `where` and the filter, then `order by`, `limit`, `offset` as today *(default)*. A text that starts with `set`, `unset`, `push`, `add` or `pull` followed by a path is an update; anything else parses as today, so a field named `set` can still be filtered on (`set = 1`).
* `hxql update DB COLL 'TEXT'` prints the matched and changed counts; `--id ID` updates one document (`--upsert`); parameters as `find` takes them.

### Milestones (each a separate commit)

61. **Updates in the C API**: the actions and their checks (`src/hxq_update.c`, new: a document's new canonical bytes from its old and the actions, never more than one document in memory besides the old), `hxq_query_update`, `hxq_doc_update`, upserts, the two passes and the failed transaction, `HXQ_E_TYPE`, `QUERY.md`'s "Updates" (normative: the meaning and the refusals). Tests:
    * `tests/update.c` (new): a model of updates (`tests/update_model.h`, new: actions applied to the query model's documents, refusals included) against random documents and random actions with random expressions, filters, orders and limits, on collections with indexes (one-path, compound, multikey, unique) and without, through transactions (rolled back too, and failed ones), reopens, compactions (whole and in steps, updates between) and expiry with a test clock: every document the model's, every index entry for entry a build's, every count right; updates that refuse leave the store, its stats and the log's size exactly as before; the feed replayed gives the same documents; a snapshot taken before an update keeps the old ones; a document left as it was writes nothing; the Halloween case (an update of `n` matched through the index on `n`) changes each document once.
    * the allocation sweep in `tests/update.c` (every allocation failing once and from each point, in and out of a caller's transaction: as before, or a failed transaction that rolls back to as before); `tests/crash.c`: power cuts in the middle of updates of many documents (each comes back all or none); `tests/docshared.c`: a shared reader sees an update whole at the writer's sync.
    Done. The code is `src/hxq_update.c` (new: a document changed in place in its canonical bytes, the matches, the check, the writes); the actions are kept in the query (`src/hxq_query.c`), the store gained a transaction that can only be rolled back and a put that keeps an expiry (`src/hxq_db.c`). Changes and findings:
    * **An array's indexes are those of the document as it was.** The plan refused actions whose order would matter, but `unset a[0], unset a[1]`, or a `set` of an element that comes out missing, moves elements too, and only the document tells. So what removes runs last, a later element before an earlier one, and the order given never matters.
    * **An update of one document is one put**, so it begins no transaction (and copies no collections), and works below format 3; so is a single match inside the caller's transaction, which needs no check pass.
    * **With a transaction of its own an update makes no check pass**: a refusal rolls it back. That reads and computes each document once instead of twice; a refusal then costs the collection's built indexes, built again when next wanted.
    * **The check pass finds unique values with an index of its own** of the new keys, and tells the store's entries of documents that will have changed by their ids. Documents that already share a value (a replica's, unchecked) refuse an update that writes one of them, as a put would, before anything is written.
    * **A transaction fails only when something was written**: a failure at the first write leaves it as it was. The status is kept in the store, so plain puts, deletes and namespaces in that transaction return it too.
    * **An expiry is kept without a clock** (a put of an expiring document needs one). Nesting past 32 is `HXQ_E_TOO_LARGE`.
    * **Memory**: the old document, the new one and the actions' values; and while a unique value is compared with an earlier match's, that one old and new.
    * **Found on the way: a value within 8 bytes of `max_value_len` that expires could be written, but not read**, nor its file opened again with that limit (`HXQ_E_TOO_LARGE`): the header's check counted the stored expiry (6.0, Phase 15) as part of the value. Fixed in `hxq__record_decode` (`tests/expire.c`: `values_at_the_limit_that_expire`); such a file, written by an earlier version, opens now.
    * Tests: 4,166 random updates (13,955 matches) on 12 databases, plain and encrypted; 1,200 power cuts each way; 31 planted bugs, all caught (one after a test was added: an update inside a transaction that leaves alone two documents already sharing a unique value).
62. **Updates in the QL and the tool**: the grammar, `hxql update`, README, AGENTS.md, an example (`examples/doc_counters.c`: page views counted with upserts, tags pushed and pulled, a price change over a filter). Tests: `tests/ql.c` (the grammar, every error with its offset, a field named `set`); `tests/update.c` runs its random updates again written in the QL (rendered from the model's actions); `tests/tool.c`: `update` with and without `--id`, its output and exit codes.
    Done. The parser is in `src/hxq_ql.c` (`act_at`, `actions`); it makes the actions through the same builder call as C. Decisions and limits:
    * **An update is a text no filter could be**: `set`, `unset`, `push`, `add` or `pull` with a path after it. Three texts look so and stay filters: `set in [1]`, `set -1 > 2` (a `-` begins a name, but there it always was a difference) and `set[0] = 1`.
    * **`unset` goes on without its word too** (`unset a, b`), as `set` does; `push`, `add` and `pull` do not, so that `push t 1, 2` is an error.
    * **A field whose name needs quotes cannot be read in an action's value** in the QL: the grammar of expressions (Phase 24) reads a quoted string there as text. It can be in C.
    * **The tool**: `--id` and `--upsert` are options before the database, as its others are; `--upsert` creates the database, as `doc-put` does; it has no parameters, as `find` has none.
    * Tests: 3,932 random updates run from their text against the model (234 more, with a quoted name in a value, from the builders); 23 planted bugs in the parser and the tool, all caught.

Not in this phase: `[*]` in an action's path (every element changed), conditions on elements in `pull` (Phase 27's element match), update operators beyond these (`rename`, `min`/`max` of a value, `pop`), returning the changed documents, deferred unique checks (a swap), and savepoints inside a transaction.

## 34. Phase 27: element match and unwind

Decided (2026-12-29): Phase 27 lets a query speak of **one element** of an array. A filter can ask for an element that meets several conditions at once (`any(items, sku = "x" and qty > 2)`), and rows can be computed per element instead of per document (`group by tags[*] select count(*)`, `sum(items[*].price * items[*].qty)`). It is the third phase of the road to 1.0 (section 31). The choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### First: a multikey index changes results (a bug, found while planning)

Two ranges on one `[*]` path may be met by two elements: `t[*] > 5 and t[*] < 3` selects `{"t": [1, 10]}`. The planner narrows one key range by both (`narrow`, `path_keys` in `src/hxq_query.c`), as is right for a path with one value, so on an index of `t[*]` it reads no key and the document is lost; so it is for ranges of two classes (`t[*] < 5 and t[*] > "a"`) and for a closed range that no single element is in. It has been so since multikey indexes (milestone 56), and an update's matches are lost with it. The random tests did not find it, and `tests/dindex.c` pins one such plan (`t[*] > 3 and t[*] < 1`: no range) on documents that do not show it.

**The fix, a commit of its own before milestone 63**: on a `[*]` path only one range condition narrows the index (the first, as for `=`), the rest being checked on each document; `QUERY.md` section 5 says so. Tests: the cases above in `tests/dindex.c`, alone and past a prefix of a compound index, each a full read's; `tests/query.c`'s multikey rounds draw pairs of ranges on one `[*]` path often enough to fail without the fix; an update through such a filter in `tests/update.c`. `any` (below) is then how a query asks for both of one element, and gets the narrow range back.

Done: `narrow` stops at the first range on a path with `[*]`. Every new test fails without it (`multikey_plans`, `indexes_give_the_same_results` with 450 pairs of ranges, `matches_by_two_elements`). A query with a closed range on a `[*]` path now reads the documents of its first range, not only those of both: write the narrower one first until `any` comes.

### No format step

Nothing new is written. Any database can be asked, and the multikey indexes of format 10.0 serve as they are.

### One element meeting conditions: `any`

```
any(items, sku = "x" and qty > 2)
author = "ann" and any(scores, @ >= 5 and @ < 7)
not any(items, not qty > 0)                            (every element)
any(orders, any(lines, sku = ?) and total > 100)
```

* **`any(p, f)`** is a condition: true when the value at `p` is an array and some element of it satisfies the filter `f`. Not an array, or empty: false. If `p` has `[*]`, any of the arrays it reaches will do.
* **Paths in `f` start at the element**: `sku` is the element's field. **`@` is the element itself** *(default)*: `@ > 3` for an array of numbers, `@[0]` for one of arrays, and `@.sku` is `sku`. `@` is no name byte, so no query uses it today; outside `any`, `each` and `pull` it is an error, and a field so named is `"@"`.
* `f` is any filter: expressions (`price * qty > 100`, one element's), `[*]` paths, `in`, `exists`, an `any` inside. **It cannot name the document's own fields** *(default)*: `any(items, price > budget)` compares two fields of the element.
* `any` is a word only right before `(`, where it is an error today (`no such function`). It is refused in `having`, and as a value.
* **On an index**: the conditions joined by `and` at the top of `f`, on a path `r`, are conditions on `p[*].r` (`p[*]` for `@`), and a multikey index of that path serves them as it does the same condition outside. **Ranges inside one `any` on a path without `[*]` narrow together**, since one value meets them all. Conditions of two `any`s never combine. One entry per document found is still read once.

### Rows per element

```
group by tags[*] select count(*) as posts order by posts desc
kind = "order" group by items[*].sku select sum(items[*].price * items[*].qty) as revenue
select name, items[*].sku as sku order by items[*].price desc limit 10
group by items[*].sku select sum(items[*].qty) as n each(items, price > 100)
```

* **A `[*]` path in `group by` or `select` unwinds its array**: the rows are computed from one **line** per element of each matching document, not one per document. In a line, every `[*]` path means the same element, so `items[*].price * items[*].qty` is that element's product; a path without `[*]` is the document's, the same in each of its lines. So `count(*)` counts elements, and `["a", "a"]` counts twice.
* **One array a query** *(default)*: every `[*]` path in the rows must be the same up to its `[*]`, and have only one; another is an error ("one array at a time"), not a product.
* **A document with no element there gives no line** *(default; as SQL's join and MongoDB's unwind do)*: missing, empty or not an array.
* **The filter still chooses documents**, before unwinding: `items[*].price > 100 group by items[*].sku` counts every item of an order that has a dear one. **`each(p, f)`**, a clause *(default)*, chooses the lines: `f` is a filter on the element, as in `any`. `each(p)` alone unwinds with no condition. It needs `select` or `group by`, at most once, and is a word only before `(` where a clause may begin.
* **A projection** gives a row per line, its document's id on each. `order by` may take `[*]` paths of the same array when the query unwinds already; ties go by id, then by the element's place. `limit` and `offset` count rows.
* **Names**: a plain item or group is named by its text, `items[*].sku`, as today; `having` and the rows' `order by` name a group path by the same path.
* **Without `select` or `group by`** nothing changes: `[*]` in `order by` stays an error.
* **Plans** *(default)*: the filter uses an index as today, and so do `each`'s conditions (a document with no such element gives nothing: they are `any(p, f)` for the plan). The plans that answer an aggregate from an index's end or order are not used when a query unwinds: a multikey index has one entry for `["a", "a"]`, which is two lines.
* **Memory** is as for rows and orders today, counted in lines.

### `pull` with a condition

* **`pull items (qty = 0 or gone = true)`** removes every element that satisfies a filter on the element *(default)*, where `pull` takes a value today. The brackets are needed: `pull t (n + 1)` is a value and `pull t (n > 1)` a condition, told apart by what they are. **A condition reads the element, a value the document as it was**, and `QUERY.md` says so beside both.

### The C API (`include/hxq_doc.h`)

```c
/* Some element of the array at path satisfies f, whose paths start at the
 * element ("@": the element itself). */
hxq_qn hxq_q_elem(hxq_query *q, const char *path, hxq_qn f);
/* Rows per element of the array at path, of those that satisfy f
 * (hxq_q_all(q, NULL, 0): every one). */
hxq_status hxq_query_each(hxq_query *q, const char *path, hxq_qn f);
/* hxq_query_pull also takes a condition: a filter on the element. */
```

`hxq_q_any` is taken (an `or` of a list), hence `hxq_q_elem`. A node may be used both inside and outside an element: its paths start where it is used. So a path with `@` is refused where the query is run or its filter set, not where it is made. `[*]` in groups, items and aggregates, refused by the builders today, is accepted there.

### Milestones (each a separate commit, after the fix above)

63. **Element match**: `any` and `@` (parser, builders, evaluation at an element), the planner's use of its conditions, `pull` with a condition, `QUERY.md`, README, AGENTS.md, the tool's help. Tests:
    * `tests/query_model.h` learns `any` over arrays of scalars and of maps, nested ones, and `@` (off, every older round draws as it did); `tests/query.c` runs random filters with it, in the QL too, on databases with multikey indexes (alone and in compound ones) and without, plans counted, in expiring rounds;
    * `tests/dindex.c`: the plans pinned (`=`, `in`, ranges narrowed together inside one `any` and never across two, after a compound prefix), each a full read's;
    * `tests/ql.c`: the grammar, every error with its offset, a field named `any`, `each` or `"@"`; `tests/update_model.h` and `tests/update.c`: random conditions in `pull`, from C and from the text; `tests/docsnap.c`: a snapshot's queries; the allocation sweeps run one of each.
    Done. `any` is a node of the filter (`N_ELEM`) whose condition is evaluated with the element as its document; `@` is a mark on a path (`hxq_path.elem`), which steps nowhere. Decisions and limits:
    * **A condition knows whether it has an `@` of its own** (`XF_ELEM`, cleared by the `any` around it), so where a filter, order, group, item or value is set, one outside an element is refused, and nothing is kept: `HXQ_E_INVALID`, and in the QL a syntax error at the `@`.
    * **The planner passes an `any`'s conditions with the node they are in**: ranges narrow together when that node is the same, and the `any` itself counts as a condition, so an index's end never answers `any(...) select max(a)`.
    * **A closed range on an index's `[*]` path is narrow again**, written with `any`.
    * **In a `pull`'s condition the first operand is read as a value** (it could be one until its bracket closes), so a name that needs quotes is written `@."a b"` there.
    * **An update of one document computes the operands of its condition itself** (`hxq__query_fold`): no cursor's open does it.
    * Nested `any`s are in fixed tests only (`tests/ql.c`), not in the random model, whose arrays hold no arrays of maps.
    * Tests: 900 random filters with an `any`, 766 queries with one through a multikey index, about 295 pulls by condition a run (plain, encrypted, from their text), each the model's; 29 planted bugs, 28 caught (three after tests were added), the one left equivalent (the scratch emptied, not cut back, after an element: nothing in it is still in use).
64. **Unwind**: `[*]` in `group by` and `select`, `each`, orders of a projection's lines, `QUERY.md`, README, AGENTS.md, the tool, an example (`examples/doc_orders.c`: orders with items; revenue by sku, the dearest lines, an order with one item both large and late). Tests:
    * `tests/agg_model.h` learns lines (off, every older round draws as it did): random groups, aggregates, expressions, items over the rows, `having`, orders and `each` against the model, row for row, in the QL too, with and without indexes; projections of lines with ties, limits and offsets;
    * `tests/dindex.c`: `each` read through an index, and no aggregate index plan for an unwinding query (`["a", "a"]` pinned); `tests/ql.c`: the grammar and the errors (two arrays, two `[*]`, `each` without rows); `tests/docsnap.c`, `tests/tool.c`; the allocation sweeps.
    Done. A cursor walks a matching document's elements (`lines_begin`, `next_line`), and a path with `[*]` is read from the element it is at (`q_find`). Decisions and changes:
    * **`[*]` in arithmetic is made by the builders and refused where it is used** (a filter, `any`, `each`, an action: `XF_LINE`), as `@` is: a builder cannot know where its node will go. So `hxq_x_arith` of a `[*]` path no longer fails, `hxq_query_where` of a condition on it does; and `hxq_query_order`, `_group`, `_agg` and `_field` take such paths, `hxq_query_open` refusing what names no line.
    * **`each(p, f)` is kept as the node of `any(p, f)`**, so the planner reads it as one.
    * **The random test is not a model** (`tests/agg_model.h` is as it was) **but the engine against itself**: each query is run on a second database that holds each line as a document, where nothing unwinds and which the older models already check. It covers whole elements (maps, arrays), ids, ties and limits too.
    * Tests: 3,500 random queries, 48,014 rows, each those of the lines; 27 planted bugs, 26 caught (two after tests were added), the one left equivalent (the parser's mark that it is in the rows, kept after an order: no filter outside an element is read after one).

Not in this phase: naming the document's fields inside `any` or `each`, several arrays or nested ones unwound in one query, a line for a document with no element (an outer unwind), an element's place as a value, an index over two paths of one element (`items[*].sku, items[*].qty`: a format step), aggregates read from a multikey index, `[*]` in the path of an update's action, and functions over arrays (`sum(items[*].qty)` of one document inside a filter).

## 35. Phase 28: better indexes and explain

Decided (2026-12-30): Phase 28 finishes the indexes before 1.0: an index on an **expression** (`lower(email)`), an index of **part of a collection** (`t where status = "open"`), aggregates answered from an index's **keys alone**, and **`hxq_query_explain`**, which says what plan a query takes and why. It is the fourth phase of the road to 1.0 (section 31) and the last with features. The choices marked *(default)* were made while writing this plan and can be overruled before their milestone starts.

### What planning changed in the road's outline

* **A projection is not covered** *(the outline in section 31 said it would be)*. A row of a projection comes with its document's id, and an index entry holds a record's offset, not its id. The id is in the record's key, and a record has one CRC (and, encrypted, one tag) over its key and value together: to read the id checked is to read the document. Keeping ids in the entries would make every index larger for every user. Nor does a key say whether a number was written `1` or `1.0`, which a projection shows. So covering serves **aggregate queries**, whose rows have no id.
* **`sum` gets a rule that does not depend on how numbers were written** *(default; it changes a result)*. Today `sum` is an integer only when every number summed was *encoded* as one: `[1, 2]` gives `3`, `[1.0, 2]` gives `3.0`, though `1` and `1.0` are one value everywhere else, and an index's key cannot tell them apart. From milestone 66 it is an integer when the **exact total** is one that fits int64 or uint64, and else the nearest double, as a group's value, a `min` and an expression's result are written already. It must change before the 1.0 freeze or never. `avg` stays a double.
* **`hxq_options.format` comes now**, from milestone 68: the format below needs a way to be asked for, and a third flag beside `HXQ_OPEN_SAVE_INDEXES` and `HXQ_OPEN_COMPOUND_INDEXES` would be made only to be retired.

### Why a format step: 12.0

A reader before this phase takes a declaration of `lower(email)` for a bad path and one with a filter for a corrupt map, and a writer that ignored either would leave a unique index unchecked. So they need **format 12.0** (10.0 and more), which older libraries refuse cleanly (`HXQ_E_FORMAT`).

* **Encrypted or not, by the header's flag.** 11.0 means encrypted; 12.0 is either, and header flag 1 says which. The places that today read `major >= HXQ_FORMAT_ENCRYPTED` as "encrypted" (the header, the record checks, opens, compactions, copies) ask the flag instead. In 11.0 the flag must still be there; in 12.0 its absence with a key given is `HXQ_E_KEY`, as for any database that is not encrypted.
* **`hxq_options.format`**: 0 (as today) or the least major a new database is created as and a compaction converts to; what the other options need still raises it. 12 is the only way to 12.0. Values that name no format, or 11 without a key, are `HXQ_E_INVALID`. A compaction never lowers 12.0, but decrypts and encrypts it like any other. The tool's `--format N`.
* **A declaration** in 12.0 is 9.0's map with an optional `"where"`, the filter's text (between `"paths"` and `"unique"`, where the deterministic encoding puts it); and an entry of `"paths"` may be an expression's text. What could be declared before is written as before, byte for byte. Saved indexes keep their form (`16k + 8` bytes an entry); a partial index has entries only for its documents.
* **Meaning is now part of the format**: a saved index of `lower(email)` holds what `lower` gave when it was written. `FORMAT.md` says so, and names `QUERY.md`'s rules for expressions and filters as normative for it: after 1.0 they cannot change for what 12.0 can declare.

### Indexes on expressions

```
hxq_index_create(d, "users", "lower(email)")
hxq_index_create_unique(d, "users", "lower(email)")
hxq_index_create(d, "log", "sensor, floor(t / 3600)")
```

* **A part of the list may be an expression** of paths and values, in the QL's grammar: at least one path, no parameter, no `[*]`, no `@` *(default)*. A part that reads as a path is that path, as today (`a-b` is a field; the difference is `a - b`). Commas inside brackets belong to the expression. Four parts at most, as now, in any mix; one may still be a path with `[*]`.
* **The key is the value's**, 16 bytes, as a path's; a missing result (`lower` of a number) is a missing value.
* **A query uses it by writing the same expression**: the same functions and operators on the same operands in the same order, whatever the blanks and brackets. `price * qty` does not serve `qty * price` *(default: no algebra)*. Values are the same when they are equal and of one encoding; a parameter counts as the value bound to it.
* It then serves as a path does: `=`, `in`, ranges against values, and the order; and for aggregates the ends (`max(floor(t / 3600))`), rows in its order (`group by floor(t / 3600) as hour`) and `count(distinct lower(name))`. An expression that is not indexed uses no index, as today.
* **Unique**: no two documents with one value of the expression; missing is not checked. The values are computed and compared, not only the keys.
* **Evaluation without a query.** Expressions are nodes of an `hxq_query`; an index keeps a small one of its own, made when its declaration is read and not counted among the caller's. Computing a key may need memory: a write finds that out before it writes (`HXQ_E_NOMEM`, nothing changed).

### Partial indexes

```
hxq_index_create(d, "orders", "t where status = \"open\"")
hxq_index_create_unique(d, "users", "email where exists(email) and deleted = false")
```

* **`where` and a filter** after the parts: any filter without a parameter. The index has entries only for the documents it selects, so it is smaller, and a write that touches none of them costs the filter alone. An expired document is held as in any index.
* **A query uses it only when its own filter implies the index's**, by these rules and no others *(default)*. Each condition joined by `and` at the top of the index's filter must follow from one condition at the top of the query's:
    * the same condition, written the same (as for expressions);
    * a comparison of the same path or expression that allows no value outside it: `n > 5`, `n = 7` or `n in [6, 7]` for `n > 0`; never on a path with `[*]`;
    * for `exists(p)`: any `=`, `in` or range on `p`.
  Conditions of a query's `each` do not count, nor do those inside an `any`: they are not of the document.
* The conditions that are the index's own are met by every entry, so they do not stop an aggregate's index plan: `status = "open" select max(t)` reads one end of the index above.
* **Unique among its documents**: two users may share an email if one is deleted. A document that comes to satisfy the filter is checked then.
* Two indexes with one list and different filters are two indexes. `hxq_index_drop` takes the whole declaration, filter too. Among plans otherwise equal, a partial index is taken before a whole one; no choice between today's indexes changes.

### Covering: aggregates from the keys

* **An aggregate query reads no document** when every path and expression it names (filter, groups, aggregates) is a part of the index its plan reads, or is a condition of a partial index's own filter. The values are made again from each entry's key.
* **Where a key does not say the value, that document is read**, entry by entry: text and bytes over 14 bytes, arrays, maps, and numbers of 2^53 or more in size. Smaller numbers, booleans, null, missing, short text and bytes are exact in a key. Results are the same bytes either way (which is why `sum` changes).
* **A query with no condition an index helps with** reads a covering index instead of the collection: the one with the fewest parts, then the first declared. `select sum(n), avg(n)` on an index of `n` then reads no document. The index is built if it is not, as for any plan.
* **Never** *(default)*: with a clock (an entry does not say that its document has expired), at a document snapshot (which changed documents are its own is known by id), on a multikey index, for rows per element, for an update.
* A covered query does not read the documents, so it cannot find one damaged; `QUERY.md` says so. `hxq_index_check` does.

### `hxq_query_explain`

```c
/* The plan q would take on the collection now, as a document (canonical
 * CBOR, in a block for hxq_doc_free); nothing is read or built. */
hxq_status hxq_query_explain(hxq_docs *docs, const char *coll, hxq_query *q,
                             void **doc, size_t *len);
/* The same at a document snapshot. */
hxq_status hxq_dsnap_query_explain(hxq_dsnap *s, const char *coll, hxq_query *q,
                                   void **doc, size_t *len);
```

* **A document, not a struct** *(default)*: it prints with `hxq_doc_json`, and later versions can add fields. Its shape is described in `QUERY.md`; which plan is chosen stays outside the 1.0 promise.
* It says: `read` (`"collection"`, `"index"`, or `"count"` when nothing is), `index` (its declaration), `ranges` of keys, `order` (`"index"`, `"sort"` or `"none"`), for an aggregate how its rows are made (`"all"`, `"end"`, `"runs"`), `covered`, `documents` (the collection's count) and `entries` (the index's, when built).
* **And why**: `indexes`, one item for each declared index, with whether it is built and a `why`: `"used"`, `"no condition on its first part"`, `"the filter does not imply its own"`, `"a better one was found"`, `"not built (a snapshot builds none)"`. The list of reasons is in `QUERY.md`.
* It refuses what an open would refuse, with the same status (an unbound parameter, say). A query with actions is explained as the search for its matches.
* **The plan is chosen apart from being carried out**: `plan` splits into a choice, which reads and builds nothing, and its use. Cursors and explain share the choice, so they cannot disagree.
* The tool: `hxql my.db explain COLL 'QUERY'`, readable by default, `--json` for the document.

### Milestones (each a separate commit)

65. **Expression and partial indexes**: format 12.0 and `hxq_options.format`, declarations, their evaluation in every path that makes keys (writes, builds, unique checks, updates, refreshes, checks), the planner's matching and implication, the tool (`--format`, `index-create` and `index-drop` with the new texts), `FORMAT.md` (with a worked example), `QUERY.md`, README, AGENTS.md. Tests:
    * `tests/format.c`: 12.0's header plain and encrypted, declarations pinned byte for byte, every older declaration unchanged; `tests/encrypt.c` and `tests/compact.c`: every conversion among 4.1, 10.0, 11.0 and 12.0, with and without a key;
    * `tests/dindex.c`: declarations and their errors, the plans pinned, each implication rule at its edges (`n >= 0` does not imply `n > 0`; other classes; `[*]`; `any`; `or`; `not`), each result a full read's;
    * `tests/query.c`: random queries on random expression and partial indexes, alone and in compound ones, against the model and an unindexed twin, with a count of how often each kind was used;
    * `tests/unique.c`: unique expression and partial indexes against the model, documents moving in and out of the filter; `tests/update.c`: the same through updates;
    * `tests/docckpt.c`, `tests/docshared.c`, `tests/docsnap.c`, `tests/replica.c`, `tests/crash.c`: entry for entry a build's, encrypted too; the allocation sweeps in `tests/docs.c`.
    Done. An index with an expression or a filter keeps a small query of its own (`hxq__cindex.q`), whose nodes the evaluator, the parser and the planner's comparisons already understand. Decisions and changes:
    * **A comparison of an expression with values alone is a node of its own** (`N_CMPV`; its side of values computed once, at the open), as one of a path already was: the planner reads both alike.
    * **Expressions of operands are as they are written**: `lower("s")` is of the text, as in a query, and `(a)`, a path in brackets, is refused (write `a`).
    * **`!=` in an index's filter is implied too** (`status = "open"` for `status != "done"`), and an `in` by an `in` within it.
    * **A document outside a filter has no entry**, so upkeep keeps a partial index's keys as a multikey index's: none or more for each document.
    * **`hxq_stats.encrypted`** (new): the major no longer says it. Every reader of records is told it by the header's flag (`db->enc`); the feed was found asking the major by the tests of `update` and `replica`.
    * **Format 11 asked for by a database being decrypted** gives 10.0, as 11.0's own decryption does.
    * The tool's `check` compares a partial index with one built anew, as it does a multikey one (no order gives all its documents).
    * **The random queries are in `tests/dindex.c`**, not `tests/query.c`: against an unindexed twin, whose engine the models already check.
    * Tests: 6,912 pairs of comparisons (filter and query), 984 of them implied, none wrongly and none missed that the rules cover; 4,200 random queries on random sets of these indexes, 2,462 through one (1,515 with an expression, 513 partial), each the unindexed twin's rows, 1,328 indexes checked against a build; twenty steps between formats, each whole and in steps; 43 planted bugs, 41 caught (three after tests were added), the two left equivalent (a reader's file never changes from encrypted to not, and format 11 without a key is 10.0 by another way too).
66. **Covering and explain**: values from keys, the covering plans, `sum`'s rule, `hxq_query_explain` and its snapshot twin, the tool's `explain`, an example (`examples/doc_explain.c`: users found by `lower(email)`, open orders, a covered report, each with its plan), the documents. Tests:
    * every value class at the edge of what a key says (14 and 15 bytes, 2^53 either side, both zeros, NaN, infinities, text with zero bytes): the value from the key is the document's, or the document is read;
    * `tests/query.c`: random aggregate queries on covering indexes against the model, byte for byte, with the documents read counted (none for a covered query of exact keys); `tests/agg_model.h` and `tests/agg.c` learn `sum`'s rule;
    * explain's plan is the cursor's for every random query of `tests/query.c`, and explaining builds nothing and leaves the store and its stats as they were; `tests/dindex.c`: each `why`; the allocation sweeps; `tests/tool.c`.
    Done. The evaluator reads a document's values in two places (`path_value`, and an expression an index is on in `xeval`); while an entry is computed these give the values its key says (`hxq__ikey_value`), so filters, groups and aggregates are the same code either way. Decisions and changes:
    * **A covering index wins a tie** *(new)*: after the first condition and before a partial one, in the choice between indexes; and for rows in an index's order, the first that covers. Else an index `a` declared before `a, b` would hide what `a, b` answers alone. It changed three plans pinned before, and no result.
    * **An entry's document is read only for the parts asked for**: a long text in a part the query does not name costs nothing.
    * **One reason more**: `"nothing is read"` (the collection's count); the list is in `QUERY.md`.
    * **The tool covers nothing on 6.0 and later**, which it opens with a clock: its `explain` says `covered no` where a program without a clock is covered (documented).
    * **`sum`'s model** (`tests/agg_model.h`) now sums canonical values while the library sums a document's own encodings, so every random aggregate checks that the encoding is nothing to it.
    * Tests: 9,000 random sets of numbers against the exact model of sums; 1,260 covered queries of `tests/query.c` against the aggregate model (41,596 entries from their keys, 29,081 documents read), 525 in `tests/dindex.c` against an unindexed twin; explain against the cursor for 17,100 random queries in `tests/query.c` alone, and every one of `dindex` and `docsnap`; every allocation of three covered queries and their explaining; 43 planted bugs, 41 caught (three after tests were added), the two left equivalent.

Both end with the full native run, `DOCS=0`, TSan, planted bugs, and the changed suites under wine.

Not in this phase: ids or whole values in index entries (covered projections), covering with a clock or at a snapshot, algebra on expressions (`qty * price` for `price * qty`), expressions of `[*]` paths in an index, unique multikey indexes, a plan using two indexes, statistics or costs in the choice of a plan, choosing an index by hand, and the documents a query really read (`explain` says what it would do, not what it did).

## 36. Phase 29: 1.0 readiness

Decided (2026-12-31): the last phase before 1.0.0. It adds no feature: it has the cryptography reviewed, fixes what the API and the formats promise, makes the library installable, and tries it where it has not been tried. Section 31 has the promises and the outline of milestones 67 to 73; this section settles how, from what was measured while writing it, and says where it differs. The choices marked *(default)* can be overruled before their milestone starts.

### What was measured

* **Fuzzing works here** (clang 18, libFuzzer), and a trial of two entry points (a query text run on a small collection; a database image, its CRCs made right again after each mutation, opened and read through) found one fault in seconds: `src/hxq_ql.c:396` adds an offset of 0 to a null pointer when a query has no literal and only parameters (undefined in C, harmless on every compiler in use). With that check off, 1.1 million queries and 1.2 million images found no crash, no bad access and no leak. Without making the CRCs right, nearly every mutated image would stop at its first record.
* **A small file can ask for much memory**: images of about 250 bytes made opening or reading them take 16 MiB, the default `max_value_len`. Within the caller's limits, but not "what the file's size justifies". Its cause is to be found in milestone 70.
* **32-bit needs nothing installed**: `arm-linux-gnueabihf-gcc` and `qemu-arm` are here. The library builds without a warning, and `format`, `lz`, `ckpt`, `cbor`, `expr`, `agg` and `ql` pass; `json` was still running at 100 seconds, with nothing failed (emulation is slow). gcc for a Cortex-M7 at `-Os` warns twice (`src/hxq_db.c`, a variable it cannot see is set).
* **Big-endian needs a package**: `gcc-s390x-linux-gnu` and its libc (`qemu-s390x` is here).
* **The static library exports 358 names that are not the API's**: 266 `hxq__`, 45 of Monocypher's (renamed) and **47 of hxds'**. A program that uses hxds itself, as the other hx* projects do, may then link two copies of one name, perhaps of two versions.
* **A checkout of hxql alone does not build**: it needs hxds beside it, at a commit only README and AGENTS.md name.
* The API is 193 functions, each declared one defined and none undeclared, 9 structs and 6 enums; the three headers compile as C++11. `hxq_flash.block_count` says at least 3 in `hxq_storage.h`, where the code and `hxql.h` want 6.

### What planning changed in the outline

* **The review does not hold up the rest** *(default)*. Milestone 67 is what is prepared for it; the reviewer then works on the commit it names while milestones 68 to 72 go on, which leave `src/hxq_crypto.c` and its use in `src/hxq_db.c` alone. If a later one must change that code, the reviewer is told. Its findings are a milestone of their own before the release, 73, and **the formats are frozen there, not in 68**: a finding may need a format step.
* So the release is **milestone 74**.
* **32-bit is ARM under qemu**, not `-m32`: nothing to install, and it is a target hxql is for.
* **Seeds are of every format to 12.0.**

### Milestones (each a separate commit)

67. **For the reviewer**: `docs/CRYPTO.md`, no code.
    * The design in one place: keys (master, salt, copy), nonces, what each tag covers byte by byte, the KEY record, checkpoints, when a tag is checked, copies, rekeying, readers, wiping; each with its file and function, and the tests that hold it.
    * The threat model as claims to be tried, numbered, so that a finding can name one: what someone who reads the file learns (sizes, counts, kinds, when it was synced), what someone who writes it can do (put back an older state, cut to an earlier marker, delete the file) and cannot (change, move, swap or make a record; give a reader with a key a plain file).
    * What we are least sure of, asked outright: a random 8-byte nonce prefix with a 32-bit count, and how many sessions one salt can bear; HChaCha20 as the derivation; the CRC outside the tag; keys decrypted alone, before their record's tag is checked, for a comparison; what a weak random source costs.
    * A short brief to send (`docs/CRYPTO.md`'s first section): the commit, about how many lines there are to read, how to build and run the tests, and what an answer should hold. **Finding and asking the reviewer is the user's.**
    * `tests/crypto.c` and `tests/encrypt.c` gain a test for any claim that has none; a check that the vendored Monocypher is its release's, by the README's recipe.
    Done. `docs/CRYPTO.md`: the brief (AI tools allowed beside the reviewer's own judgement), the attacker, the design, claims with the tests that hold them, limits, and what we are least sure of. Milestone 67b changed it before it was committed: the L numbers here are those of its first draft. Changes and findings:
    * **The file protects less than Phase 25 said** (section 32, `FORMAT.md`, `hxql.h` and the README promised that only a cut to an earlier synced state was possible; the last three are corrected). COMMITs, SYNC markers and the header have no tag, and no tag covers the record before it. So someone who can write the file, without the key, can cut it at any record (L1), write markers over a record whose size is a multiple of 44 and bring back a key's older value or a deleted key (L2), apply part of a transaction (L3), put back a rolled-back record (L4) and change the header's epoch (L5). Secrecy is not touched, and no value that was never written can be made.
    * **A record before the last checkpoint is checked only when its value is read** (L6): until then a changed key byte reads as `HXQ_NOT_FOUND`, and `hxq_expires` and a compressed value's length can be wrong. `HXQ_OPEN_CHECK_ALL` finds them.
    * **Closing L1 to L5 needs a format step** (tags on COMMITs and markers, each tag covering the one before). Decided: before the review, as milestone 67b.
    * The vendored Monocypher is its release's, byte for byte.

    Tests: `tests/encrypt.c` carries out each of L1 to L7 without the key, and gains `keys_are_wiped_before_memory_is_given_back`.
67b. **A chained encrypted format, 13.0** (decided 2026-12-31: L1 to L5 above are closed before the review). 13.0 is 12.0 and more, always encrypted; a new encrypted database is 13.0, and a compaction makes an 11.0 or an encrypted 12.0 one so. Those two stay readable and writable as they are until then. A decrypting compaction of a 13.0 database writes 12.0.
    * **Every record ends with a tag**: COMMITs and SYNC markers get a nonce and a tag too (an AEAD of an empty message: 28 bytes more each, so 56 and 72), as the KEY record has.
    * **Every tag covers the one before it**: the associated data becomes the header's 16 bytes, the offset, the 16 bytes before the record (the previous record's tag, wherever one starts reading), then what the record keeps plain (a marker's 24 bytes, a COMMIT's 8, a checkpoint's first 16). A record left out, replaced or put back changes what the next one covers. Reading one record alone costs one more read of 16 bytes; nothing else is kept.
    * **The KEY record's tag covers the file header** (format, flags, epoch). A 13.0 header changed to 11 or 12 then fails as a wrong key does.
    * **A marker whose CRC is right and whose tag is not** is `HXQ_E_CORRUPT`, never passed over: a torn write fails the CRC.
    * **What is left**: cutting the file, where what opens is always a state the log went through, its transactions whole (a power cut can do the same, so no format can tell); putting back a whole older file, one from before this format included; and a rolled-back record put back before the last checkpoint, which only `HXQ_OPEN_CHECK_ALL` finds, since an open does not read the record after it.
    * **Checked before an answer is given** (L6, in every format): a lookup that meets an entry of the key's 64-bit hash but another key checks that record before it says `HXQ_NOT_FOUND`; `hxq_expires`, `hxq_exists` of a key that may expire, and a length given without its value check the record first.
    * Tests: the `limit_*` forgeries become refusals on 13.0 (and stay pinned as they are on 11.0, which still has them); every byte of a 13.0 image changed, every record left out, repeated, swapped or replaced by one seen earlier at its offset, each CRC made right; a 13.0 image pinned, made apart from hxql; the encrypted twins run on 13.0, and a model on 11.0 and 12.0 files kept from before, through a compaction to 13.0; power cuts, allocation failures, shared readers, the feed from every position.
    Done, as planned. In `src/hxq_db.c`, a record is read and checked through `rec_sum` (`sum_begin`, `sum_read`, `sum_end`), COMMITs and markers through `fixed_seal` and `fixed_check`. Findings:
    * **What was checked was read again before it was used**: `hxq_get` and the copies computed a tag over one reading of a record and used another, so someone changing the file between the two could have a compaction seal a forged value. A compressed value's length was read twice too, and the second could pass the buffer of the first. Both are so in every format, encrypted or not; now one reading is checked and used, and the length must be the one the buffer was made for.
    * **A key that differs is compared again by the reading that checks it**, or a change put back in time still read as `HXQ_NOT_FOUND`.
    * A snapshot's copy keeps its database's format: an 11.0 database's is 11.0.
    * `switch_file` left a copy of the old derived key on the stack; it is wiped.

    Tests: `tests/encrypt.c`: the forgeries on 11.0, 12.0 (taken, pinned) and 13.0 (refused); `damage_never_hides_a_key` on four formats; `a_record_changed_between_two_reads`, a storage that changes a record at each read in turn; the model on files that start as 11.0 and encrypted 12.0 (`tk_old_image` in `tests/test_key.h`, as hxql no longer creates them). `tests/format.c`: `chained_golden`.

    Mutation checks: 30 planted bugs: 27 caught, four only after tests were added for them (the feed passing over a marker or COMMIT unchecked, lookups unchecked after a compaction, two keys of one hash taken for one, a snapshot's copy of an 11.0 file sealed as 13.0) and one pinned in `tests/format.c` (a 13.0 header without its flag); the other three change no result (two check again what another check refuses, one is the cache of the last tag).
68. **API review**:
    * **Every declaration read against section 31's promise**, the list of what was found and changed in the milestone's notes. Known already: `block_count` above; `HXQ_STATUS_COUNT_` is public and would change with each new status (it moves out of the header); the version macros are `HXQL_VERSION_*` where all else is `HXQ_` (renamed `HXQ_VERSION_*`).
    * **Room to grow** *(default)*: `hxq_options`, `hxq_stats`, `hxq_crypto` and `hxq_change` get reserved fields, zero; one that is not zero in a struct the caller fills is `HXQ_E_INVALID`, so a program cannot come to depend on them. `hxq_allocator`, `hxq_storage`, `hxq_flash`, `hxq_pos` and `hxq_value` are final: callers fill them without an init function, or keep them; an addition to those would be a new struct and function. A size field was the other way: it needs every caller to set it, for structs that rarely grow.
    * `hxq_version()`; `HXQ_API` on every function, everything else hidden in a shared build.
    * `docs/STABILITY.md`, saying it holds from 1.0.0.
    * `tests/api.c`: every status, flag and enum value pinned, every reserved field refused when not zero, each struct's size and offsets pinned for 64-bit and 32-bit; the headers alone in C99 and C++11 with every warning.
    Done. All 194 declarations read; no function was renamed or changed its arguments. Changes and findings:
    * **The headers had no `extern "C"`**: a C++ program compiled against them and did not link. They have it now.
    * **Renamed, with no alias**: `HXQL_VERSION_MAJOR`, `_MINOR`, `_PATCH` to `HXQ_VERSION_*` (and `HXQ_VERSION`, one number, which `hxq_version()` gives for the library). `HXQ_STATUS_COUNT_` left the header (`HXQ__STATUS_COUNT`).
    * **Reserved fields** (`uint64_t`, so that a pointer fits one on every target): 8 in `hxq_options` and `hxq_stats`, 4 in `hxq_crypto` and `hxq_change`. `hxq_options_resolve`, `hxq_open`, `hxq_compact_crypto` and `hxq_apply` refuse one that is not 0; `hxq_get_stats` and `hxq_feed_next` write zeros.
    * **Comments that were no longer true**: a compaction's result is not "format 3.0", nor ends with "a 36-byte sync marker"; a flash needs 6 blocks, not 3; `HXQ_E_BUSY` is not only for iterators.
    * **The pairs of builders stay** (`hxq_q_cmp` and `hxq_q_cmpx`, ...): the comment says that the one is the other for a path alone. `HXQ_OPEN_SAVE_INDEXES` and `HXQ_OPEN_COMPOUND_INDEXES` stay, as names for formats 7 and 10.
    * Every function that takes flags already refused unknown ones; that is tested now.
    * `docs/STABILITY.md` keeps one exception to "a newer format only when asked": encryption, if it needs a new format to be safe (as 13.0 was).

    Tests: `tests/api.c` (6), its layouts the same on Linux and Windows and checked on ARM under qemu; `tests/api_check.sh` (`make check-api`, part of `make test`): the headers alone in C99 and C++11 with warnings as errors, `tests/api.c`'s lists the headers', a shared library exporting exactly their functions, a C++ program linked with it.

    Mutation checks: 10 planted bugs (a status put in between, a field moved, a reserved field let through or left unwritten, a name unmarked, unpinned or without `extern "C"`), all caught.
69. **Packaging**:
    * `make install`, `uninstall`, `hxql.pc`, `libhxql.so.1`, `hxql.dll`, as outlined. `DOCS=0` does not install `hxq_doc.h`.
    * **The static library shows only the API**: its objects are joined (`ld -r`) and every name but the `HXQ_API` ones made local (`objcopy`), so a program may use its own hxds and Monocypher beside it.
    * **A release builds alone**: `make dist` makes `hxql-X.Y.Z.tar.gz` with hxds' three sources and their headers in it (`third_party/hxds`, with its commit and licence, CC0 as hxql's), which the Makefile uses when there is no `HXDS` beside. In the repository hxds stays a sibling *(default)*.
    * Tests: the tarball unpacked elsewhere, built, installed into a scratch prefix, and every example built against it by `pkg-config` alone, static and shared, and under wine for the DLL; a program with an hxds of its own linked to the static library; the installed libraries' names are exactly the headers'.
70. **Hostile files**:
    * The fault above is fixed first, with a test.
    * `tests/fuzz/`: entry points for a database image (each open flag; its CRCs made right, or left, by a byte of the input), an encrypted one under a known key (tags made right too, or nothing past them is reached), a flash image, a query text (parsed, bound, explained, run, and as an update), JSON, CBOR, the LZ decoder and the feed applied to a replica. `make fuzz` runs each for `FUZZ_SECONDS` (60).
    * **Memory is bounded by the file**: an open, a read and a decompression ask for no more than a small multiple of the bytes they have read, besides fixed costs; where a length in the file must be believed, it is compared with what the file can hold first. The entry points' allocator checks it.
    * `tests/hostile.c`, in `make test`: every seed (formats 1.0 to 12.0, plain and encrypted, with documents and saved indexes) with each byte changed, records cut, repeated and swapped, and lengths set to their edges, CRCs made right, split into tests that run side by side.
    * An open that loops, or takes time out of proportion, is a fault too: each input has a limit on the storage reads it may cost.
71. **Portability**:
    * `make test-arm`: every suite but the threads', static, under `qemu-arm`, one `hxci` job a core. The slowest tests take a smaller number of rounds there, given by the test build (`HXQ_TEST_SLOW`), and say so.
    * `make test-be`: the same on s390x. **The user installs `gcc-s390x-linux-gnu` and `libc6-dev-s390x-cross` before it** *(default)*; without them the target says so and stops.
    * Files made on each target are opened on the others: a database of every format, plain, encrypted and with saved indexes, byte for byte the same.
    * A build for a Cortex-M7 (`arm-none-eabi-gcc`, `-Os`, no OS, the flash and RAM adapters) without a warning, its code size and its RAM for a small database in `docs/PERF.md`.
72. **Benchmarks and documents**: as outlined (`make bench`, `PERF.md`, `GUIDE.md`, `API.md`, `CHANGELOG.md`, the README cut to an introduction). `API.md` is checked by a test against the headers: every function, and every status it says a function returns named in the header's comment. The guide's code is compiled: each block is a file in `examples/`, or cut from one by a mark.
73. **The review's findings**: each fixed, with a test that fails without it, or written down in `docs/CRYPTO.md` with why it stays; a format step if one is needed; the reviewer, the commit and the date recorded there. Then the formats and the API are frozen: `tests/format.c`'s pinned images and `tests/api.c`'s numbers may only be added to. A fix goes back to the reviewer.
    * **If there is no finished review**, the user chooses: wait, or release with encryption marked experimental, outside `STABILITY.md`'s promise, in the header, the README and the tool's help.
74. **1.0.0**: the version, `STABILITY.md` in effect, and every check once more on the release's own tarball: hxci, `DOCS=0`, TSan, every suite under wine, ARM, s390x, an hour of fuzzing for each entry point, planted bugs for milestones 68 to 71. The tag `v1.0.0` and the release on GitHub, each only when the user approves it.

Milestones 68 to 73 end as the earlier ones did (the full native run, `DOCS=0`, TSan, planted bugs where there is code, the changed suites under wine).

### Order

67 first, since a reviewer takes time to find. 68 before 69 (names before they are installed) and before 72 (nothing documented twice). 70 before 71: a fault the fuzzer finds is cheaper to fix once. 73 when the review is in, whatever is done by then, but before 74.

Not in this phase: continuous integration on GitHub (hxci and hxds would have to be fetched there; a question for after 1.0), a CMake build, packages for distributions, signed releases, a security contact's process beyond a line in the README, and what section 31 leaves for after 1.0.
