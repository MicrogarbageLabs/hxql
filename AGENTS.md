# AGENTS.md - working on hxql

hxql is a C99 key-value store: append-only log + in-memory hash index.
The plan, milestones, API and on-disk format are in `docs/PLAN.md`; follow
its milestones in order, one commit each.

## Rules

- C99, no compiler extensions, no third-party dependencies (hxds, a sibling
  hx* library at `HXDS ?= ../hxds`, provides the key index's avlhash and
  the documents' indexes' `hxds_tree`, which needs its lower/upper-bound
  seeks and `hxds_tree_grow` (hxds 4db4e7d or later); the three sources
  are compiled in; Monocypher 4.0.3, vendored in `third_party/monocypher`
  with its names renamed `hxq__mc_`, is the cipher: never write a cipher,
  a MAC or a comparison of secrets of our own, and change those two files
  only by taking a new release the way its README says). The library
  builds clean with `-Wall -Wextra -Wshadow -Wpedantic`.
- Every allocation goes through `hxq__alloc` / `hxq__realloc` /
  `hxq__free` (`src/hxq_internal.h`), never `malloc` directly. Every byte of
  I/O goes through `hxq_storage`. Only the storage adapters may include OS or
  stdio headers.
- No global mutable state. A failed allocation leaves state as it was and
  returns `HXQ_E_NOMEM`.
- Names: public `hxq_` / `HXQ_`, internal `hxq__`. `include/hxql.h` declares
  only functions that exist.
- On-disk integers are little-endian, encoded byte by byte (no struct I/O).

## The tool

- `tools/hxql.c` is the `hxql` command-line tool (`make tool`). It is not
  the library: it may use stdio and `main`, and uses only the public API.
  All of it is `hxql_main(argc, argv, in, out, err)` (`tools/hxql_tool.h`);
  `tests/tool.c` calls that in-process (built with `-DHXQL_TOOL_NO_MAIN`).
  Its document commands exist only with `HXQ_ENABLE_DOCS`; `--flash`
  images are made in the tests with `tests/flash_sim.h`.

## Tests

- hxci's `hxtests.h` (`../hxci/include`). One binary per `tests/<suite>.c`;
  add a suite to `TEST_SUITES` and `SRC_<suite>` in the Makefile.
- `tests/api.c` pins the public API (`docs/STABILITY.md`): every function,
  number and struct layout. A new public function, status, flag, enum value
  or struct is added there too, and gets `HXQ_API`; `make check-api` (part of
  `make test`) compares both with the headers and with what a shared library
  exports. Nothing pinned is changed from 1.0 on. A new field takes a
  reserved one; a public struct's reserved fields must be 0.
- `make test` runs everything through hxci, sanitized; `make test-alone`
  runs without it. A single binary: `build/tests/run_tests_core --list`, or
  pass test names.
- Tests may include `hxq_internal.h` (`-Isrc`). `tests/test_alloc.h` is the
  counting allocator for allocation-failure tests: fail from call N on, or
  only call N (`fail_once`), and `paused` to inspect without moving N.
- `tests/nomem.c` fails every allocation of a script that uses the whole
  API. A new allocation, or a new API call, belongs in that script.
- The documents layer (Phase 3) is built with `-DHXQ_ENABLE_DOCS` (the
  Makefile's `DOCS=1`, the default); its sources compile to nothing
  without it, and `make test DOCS=0` must keep passing. `tests/doc_gen.h`
  makes random documents, each in two encodings. Its allocation sweeps
  live in its own suites (`tests/docs.c`, `tests/query.c`,
  `tests/docsnap.c`), not nomem.c.
- `docs/QUERY.md` is normative for the query language and the meaning of
  queries. `tests/query.c` checks random filters and orders against a
  model of those rules (`tests/query_model.h`; with `qm_arrays`, documents
  have arrays and filters `[*]` paths), and each one again written in
  the QL, and again on a database with indexes; `tests/ql.c` checks the
  grammar and the errors, `tests/dindex.c` the indexes and the planner.
  A change to the rules changes QUERY.md, the model and the code
  together. An index must never change a query's results. Aggregate
  queries (`group by`, `select`) are checked the same way against
  `tests/agg_model.h`, row for row; `tests/agg.c` checks the exact sums
  and means (`src/hxq_agg.c`) against a big-integer model: every result
  the nearest double, whatever the order of the numbers. The plans that
  answer them from an index (an end for `min`/`max`, the index's order
  for `group by`, a run at a time for `count(distinct p)`, the
  collection's count for `count(*)`) are checked in
  `tests/dindex.c` (each chosen when it should be, the rows a full
  read's) and counted in `tests/query.c`. Projections (`select` of plain
  paths) must give the documents of the same query without the items,
  in its order, each row the model's for its document; `having` and
  plain items naming group paths are in `tests/agg_model.h`.
- Expressions (milestone 57): arithmetic and functions in filters and
  orders. `tests/expr.c` checks the arithmetic (`src/hxq_expr.c`: exact,
  rounded once) against `tests/num_model.h`, an exact model of big
  fractions that rounds by searching the doubles: every result the bytes
  the model gives, equal values in other encodings the same bytes.
  `tests/query_model.h` computes its expressions with that model
  (`qm_exprs`; off, every older round draws as it did), and
  `tests/query.c`, `tests/docsnap.c` run them against it, in the QL too
  (a condition's first operand is read as a path there: the renderer
  wraps an operand in `coalesce(e, e)`); `tests/ql.c` checks the grammar
  and its compatibility rules, `tests/dindex.c` the plans (a side of
  operands alone computed at the open, on an index; anything else never).
  In rows (milestone 58): `tests/agg_model.h` (`ag_exprs`; off, every
  older round draws as it did) models groups by expressions, aggregates
  of them, items over the rows (with hidden aggregates of their own) and
  expressions in having and the rows' order, its values the model's
  (`qv`), computed items in the canonical form; `tests/query.c` runs them
  and computed projection items against it, `tests/dindex.c` pins that
  only plain paths take the aggregate plans.
- Updates (milestone 61, `src/hxq_update.c`; `docs/QUERY.md`, "Updates",
  is normative): `tests/update.c` runs random updates of one document and
  of every match against `tests/update_model.h` (documents as trees, the
  actions on them another way than the code's splicing of bytes; its
  arithmetic is `num_model.h`'s), with and without indexes (a unique one
  too), in transactions and out, through reopens, compactions, expiry,
  snapshots and a replica. In a caller's transaction every refusal must be
  found by the check pass, before anything is written (the log's size is
  compared): the model test commits what a refusal left open. A failure
  after a write fails the transaction (`hxq__db_txn_fail`; the allocation
  sweep). `tests/crash.c` cuts the power in the middle of updates, and
  `tests/docshared.c`'s writer makes them under its readers. In the QL
  (milestone 62): the random updates run again from their text (`um_text`;
  one with a quoted name where a value is read has none), `tests/ql.c`
  has the grammar, its errors, and the filters on fields named `set`,
  `push`, ..., which must go on parsing as filters. A rule
  changed there changes QUERY.md, the model and the code together.
- Encryption at rest (format 13.0; 11.0 and encrypted 12.0 still read and
  written, never created; milestones 59-60, 67b): `tests/crypto.c`
  checks the cipher (`src/hxq_crypto.c`: RFC 8439's AEAD over Monocypher)
  against RFC 8439's vectors and tags pinned from another implementation;
  `tests/encrypt.c` runs a model on an encrypted database (no key or value
  in the file's bytes, no nonce twice), every byte of a small image
  changed (again with its CRC made right: only the tag can tell), the
  forgeries (refused on 13.0, pinned as taken on the older two; `limit_*`
  for what no format stops: `docs/CRYPTO.md` lists the claims and limits,
  and changes with them), a file changed between any two reads, the
  wrong key, swapped records, compactions that encrypt, decrypt and rekey;
  `tests/format.c` pins 11.0 and 13.0 bytes made apart from hxql too;
  `tests/crash.c` and `tests/nomem.c` (`ON_FILE_ENCRYPTED`) cover it.
  Everything on top runs encrypted too: `tests/test_key.h` gives a
  suite's opens `o.crypto = test_key` (NULL unless a test runs encrypted),
  and the model tests of `shared`, `feed`, `replica`, `snapshot`,
  `flash`, `docs`, `docckpt`, `docshared`, `docsnap` and `crash` each have
  an `_encrypted` twin (the body a function, run again through `tk_run`);
  a new model test there gets one. A record's reads decrypt through
  `pay_xor`, its whole checks go through `rec_check` (CRC, then tag;
  `hxq__db_rec_check` outside `src/hxq_db.c`), and every write through
  `write_record` (a copy's re-sealed records through `reseal`; a COMMIT's
  and a marker's seal is `fixed_seal`'s): a new read or write of records
  uses them. Bytes that are given out or copied are read through `rec_sum`
  (`sum_read`), which checks the reading that is used: never check a record
  and then read it again.
- `tests/txn.c` covers transactions (format 3): a rollback must leave the
  store, its stats and the log's size exactly as at `hxq_begin`, and an
  unfinished transaction must vanish at the next open. `tests/doctxn.c`
  does the same for documents (a docs build only).
- `tests/shared.c` covers shared readers (`HXQ_OPEN_SHARED`, `hxq_refresh`):
  a reader sees exactly the writer's state at its last sync. `make
  test-tsan` runs `tests/threads.c` (a writer and readers on threads)
  under ThreadSanitizer, POSIX only, outside `make test`. `tests/docshared.c`
  does the same for documents: a reader's collections and queries are the
  writer's at its last sync, and after the writer compacted, the indexes
  its checkpoint saved are loaded, entry for entry the writer's (right
  after a compaction, every index it kept).
- `tests/ckpt.c` covers checkpoints (format 4): an open from the last one
  must give exactly what `HXQ_OPEN_CHECK_ALL` (reading every record) gives.
  `tests/docckpt.c` does the same for documents: a docs open from a
  checkpoint's collections, and a refresh that follows the notes, must
  give what learning everything again gives. With saved indexes (format
  7.0) the indexes loaded must be, entry for entry, those a build from the
  documents gives, and so must those a compaction keeps (mapped into its
  copy, whole or in steps, with writes between) and its copy's
  checkpoint saves. A docs open parses the section the store's open read
  and kept, reading none of it again (unless that memory failed, or a
  write let it go).
- Compound indexes (format 9.0, `HXQ_OPEN_COMPOUND_INDEXES`): an index of
  up to four paths, its keys each path's 16 bytes in turn. `tests/dindex.c`
  pins their plans (a prefix of `=` and `in`, then ranges or an order, and
  the aggregate plans after `=`), each a full read's, and `tests/query.c`
  runs random queries on them against the model; one-path plans must not
  change. `tests/docckpt.c`, `tests/docshared.c` and `tests/crash.c` carry
  them through checkpoints, refreshes, compactions (one converting a file
  to 10.0) and power cuts, entry for entry a build's.
- Multikey indexes (format 10.0): one path of an index may have `[*]`; a
  document has an entry per distinct key of the values it reaches there
  (one with it missing if none). `tests/dindex.c` pins their entries,
  declarations and plans (never an order or an aggregate's index plan; a
  document met again passed over), each a full read's; `tests/query.c`
  runs random queries on them (`qm_arrays`), and `tests/docckpt.c`,
  `tests/docshared.c`, `tests/docs.c` (its allocation sweep) and
  `tests/crash.c` carry them entry for entry a build's.
- One element (milestone 63: `any(p, f)`, `hxq_q_elem`, `@`):
  `tests/query_model.h`'s `qm_elems` (off, every older round draws as it
  did) has filters on an element of `t`; `tests/query.c` runs them in the QL
  and on multikey indexes, `tests/docsnap.c` on snapshots, `tests/ql.c`
  the grammar, nested ones and the errors. The planner takes the
  conditions of an `any` with the node it is in (`conds_of`,
  `cond_path`): ranges on a `[*]` path narrow together only within one
  `any` (`tests/dindex.c` pins the plans). A `pull`'s condition is one
  too: `um_conds` in `tests/update_model.h`.
- Rows per element (milestone 64: `[*]` in `group by` and `select`,
  `each(p, f)`): `tests/query.c`'s `rows_are_those_of_lines` runs random
  ones, projections and aggregates, against the same query on a database
  where each line is a document of its own (the element its field `l`), row
  for row; a rule changed there changes `line_docs` or `lq_text` with
  QUERY.md. In the code a line's element is `q->el_at`, set from the
  cursor before anything is computed (`line_set`): two cursors of a query
  each have theirs. No aggregate's index plan when a query unwinds
  (`tests/dindex.c`).
- Indexes on expressions and of part of a collection (format 12.0,
  milestone 65; `hxq_options.format = 12`): a declaration keeps a small
  query of its own (`hxq__cindex.q`: its expressions, its filter), evaluated
  by `hxq__query_key` and `_holds`; what they give is in saved indexes, so
  the rules of `docs/QUERY.md` for them are part of the format. 12.0 is
  encrypted or not: ask `db->enc` (`hxq__db_encrypted`), never the major.
  `tests/dindex.c` pins their declarations, entries, plans and what a filter
  implies (every pair of comparisons), and runs random queries on them
  against an unindexed twin; `docckpt`, `docshared`, `docsnap`, `unique`,
  `update`, `replica` and `crash` carry them too (entry for entry a
  build's), and `tests/encrypt.c` every step between formats.
- Covered queries and explain (milestone 66): an aggregate query whose
  paths and expressions are all parts of its index is computed from the
  keys (`hxq__ikey_value`; `c->cov` maps the query's paths and nodes to
  parts, and `path_value` and `xeval` read `q->cov` while an entry is
  computed), and a document is read only when a key does not say a value.
  Anything new the evaluator reads of a document must go through those, or
  make `covers` say no. A plan is chosen by `choose`, which reads and builds
  nothing, and carried out by `plan`; explain shows the choice.
  `tests/plan_check.h`'s `plan_agrees` checks explain against the cursor for
  every random query of `query`, `dindex` and `docsnap`; `tests/dindex.c`
  pins the values keys say, the covered plans with the documents each reads,
  and every `why`; `tests/query.c`'s rounds 12 to 14 are the aggregate
  model's on covering indexes. `sum` does not depend on how its numbers were
  written (`tests/agg.c`).
- `tests/unique.c` covers unique indexes (9.0): random writes against a
  model of which ones a unique index refuses (`HXQ_E_EXISTS`, the store
  and log unchanged), the documents a reference database's that took
  only the accepted ones, through transactions, declarations (refused on
  shared values), drops and reopens; values equal across classes are one,
  values whose keys collide are not; expired documents hold their values
  until purged; a replica copies without checking; every allocation
  failing.
- `tests/ordered.c` covers ordered iteration (ranges, prefixes, seeks)
  against a sorted model, through reopens, compactions, transactions,
  shared readers, reads that fail inside the tree, and every allocation
  failing. The ordered index is memory only: it must never change what a
  plain iterator, a get or the file holds.
- `tests/feed.c` covers the change feed (format 4.1) against a model of
  the committed history: whole units, only what is synced, resuming from
  every position it hands out, epochs through compactions, shared
  readers, bad positions. `tests/crash.c` replays the feed after every
  power cut: it must give exactly the last sync's state.
- `tests/replica.c` covers replicas (`hxq_apply`, `hxq_replicate`): a
  replica is the primary as of its stored position, checked against the
  primary's own feed replayed up to there. `tests/crash.c` cuts the power
  under a replica: it comes back as the snapshot of its stored position.
- `tests/compact.c` covers incremental compaction: random writes between
  steps of random budgets, on RAM, a file and a custom storage, against a
  model; `hxq_compact` is the same engine in one step, so every compaction
  test runs it. `tests/crash.c` cuts the power in the middle of one.
- `tests/ns.c` covers namespaces: several, the default one and documents
  side by side, each against a model of its own through writes, expiry,
  transactions and drops, reopens and compactions, by every read, count,
  iteration (ranges, prefixes, seeks, reverse) and the listing, and a
  replica, and a snapshot of each held over rounds of writes; names and
  keys at their limits. `tests/nomem.c` writes to one, and
  `tests/crash.c` cuts the power under transactions across them.
- `tests/expire.c` covers key expiry (format 6.0) against a model with a
  test clock moved both ways: every read path (gets, exists, plain, range,
  prefix and reverse iterators, snapshots, copies, a replica through the
  feed) hides exactly the expired keys, plain and compressed, through
  transactions and compactions (whole and in steps, writes between).
  Purge steps must delete only expired keys, as plain DELETEs (a replica
  follows), and a whole pass leaves `hxq_count` exactly the visible keys.
  `tests/format.c` pins a 6.0 record; `tests/crash.c` and `tests/nomem.c`
  (its `ON_RAM_COMPRESSED` runs, which have a clock) cover it too.
- `tests/docexpire.c` covers document expiry (format 8.0; a docs build
  only) against a model with a test clock moved both ways: gets, expiries,
  scans, snapshots and random queries (`tests/query_model.h` knows expiry)
  hide exactly the expired documents, on an index or not, while counts and
  indexes hold them (each index entry for entry the build's) through
  transactions, compactions (which keep expired documents) and reopens; a
  reference database without a clock gives the canonical bytes.
  `hxq_purge_step` must never delete a document; `hxq_docs_purge_step`
  must delete only expired ones, through the layer (counts, indexes, the
  feed), the model following each step between random writes, and after
  a whole pass every count is exactly the visible documents; shared
  readers, replicas and snapshots taken before it follow, and so does
  automatic purging (`purge_step_bytes`, after every write). `tests/query.c`
  has expiring rounds too, and `tests/crash.c` expiring documents and
  power cuts in the middle of a documents' purge.
- `tests/lz.c` covers the value codec (format 5.0): round trips, pinned
  streams, and a decoder that stays in bounds on any input (fuzzed, under
  the sanitizers). `tests/compress.c` runs a model with compression on
  through every read path; `tests/crash.c` and `tests/nomem.c` (its
  `ON_RAM_COMPRESSED` runs) cover it too.
- `tests/snapshot.c` covers snapshots: several open at once, taken at
  different moments of random writes and transactions (rolled back too),
  each equal to a model of its moment by get and iteration, all along.
  A write records each open snapshot's preimage of its key before it
  writes; `tests/nomem.c` takes one in its script. Copies of a snapshot
  (in steps, under writes) must open as exactly the snapshot, and, from
  a synced one, replicate on to the database; its ordered iterators are
  checked against the sorted model with writes between steps.
  `tests/crash.c` cuts the power in the middle of a copy.
- `tests/docsnap.c` covers document snapshots (a docs build only): several
  open at once through random document writes, collections made and
  dropped, indexes declared and dropped, and transactions; each equal to
  a model of its moment by listing, get, scan and random queries against
  the query model, all along, most of them planned on an index built
  now (which must never change a result). Their cursors never make
  writes busy. Copies must open as the snapshot from their checkpoint's
  collections, as they would reading everything; `tests/crash.c` cuts
  the power in the middle of one.
- `tests/flash.c` covers the flash adapter on `tests/flash_sim.h`, a
  simulated NOR flash that counts any program over a byte that is not
  erased (there must be none) and cuts the power mid-program or erase;
  `tests/storage.c` runs its conformance tests on flash too, and
  `tests/nomem.c` its script.
- `tests/crash.c` simulates power cuts on a storage that knows which bytes
  were synced. Anything that changes what is written, or when it is
  synced, must keep it passing.
