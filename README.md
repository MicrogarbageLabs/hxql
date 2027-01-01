# hxql

An embeddable key-value store in pure C99: an append-only log on a pluggable
storage adapter, with an in-memory hash index. No dependencies beyond three
source files of [hxds](../hxds) (its avlhash and AVL tree, compiled in) and
[Monocypher](https://monocypher.org) 4.0.3 (the cipher of encrypted databases,
vendored in `third_party/monocypher`), no global
mutable state, no threads; every allocation goes through allocator hooks and
every byte of I/O through a storage interface, so it fits embedded targets.

**Status:** twenty-five phases are done.

1. **The store:** open, put, get, get_alloc, delete, exists, count,
   iteration, sync, stats and close, on the RAM or file storage adapters
   (POSIX and Win32) or your own.
2. **Durability:** sync markers, crash recovery, file locking and
   compaction.
3. **Documents and queries** (optional, `include/hxq_doc.h`): documents in
   named collections, CBOR or JSON in, canonical CBOR or JSON out, and
   number ids. Queries cover comparisons, `in`, `exists`, and / or / not,
   conditions on any element of an array (`tags[*] = "x"`),
   parameters, order by, limit and offset, built in C or written in a small
   query language ([docs/QUERY.md](docs/QUERY.md)). Secondary indexes, on
   one path or (format 9.0) several, are used by queries on their own.
   Multikey ones (format 10.0) index each element of an array; others
   (format 12.0) an expression, or part of a collection.
4. **Transactions** (format 3.0), on keys and on documents.
5. **Shared readers** beside a writer, for keys and documents
   (`hxq_refresh`, `hxq_docs_refresh`).
6. **Checkpoints** (format 4.0): an open reads the last one and what
   follows it, not the whole log. They carry the documents layer's
   collections, and a shared reader's `hxq_docs_refresh` follows the
   writer record by record.
7. **Flash storage**: `hxq_storage_flash` keeps the log on raw NOR-style
   flash (`hxq_flash`: read, program, erase), in two banks that compaction
   alternates between, spreading wear.
8. **The command-line tool** `hxql`, for keys, documents and flash images
   (below).
9. **Ordered keys**: ranges and prefixes of keys in key order, forwards
   or backwards, with seeks (`hxq_iter_open_range`,
   `hxq_iter_open_prefix`, `hxq_iter_seek`;
   [examples/kv_ordered.c](examples/kv_ordered.c)). With the ordered index
   built, a document scan reads only its own collection, in id order.
10. **A change feed and replicas** (format 4.1): the changes a database
    has committed and synced, unit by unit (a write, or a whole
    transaction), from a position a consumer stored; and replicas that
    take them, each unit with its position in one transaction (below).
11. **Incremental compaction**: a compaction in steps of bounded work,
    with the database in use between them; for documents and flash too,
    and optionally a step with every write
    ([examples/kv_compact_steps.c](examples/kv_compact_steps.c)).
12. **Value compression** (format 5.0): with `compress_min` set, values at
    least that long are stored compressed (a small LZ codec of hxql's own)
    when that saves space, and every read gives them back as they were; a
    compaction converts a database either way
    ([examples/kv_compressed.c](examples/kv_compressed.c)).
13. **Snapshots**: consistent read views kept while writes go on (gets,
    iteration, key order), and copies of them in steps: a backup that,
    taken after a sync, is a replica at the snapshot's feed position.
14. **Document snapshots**: the same for documents: collections, gets,
    scans and queries (on the indexes built now) as they were, and copies
    whose checkpoint carries the collections.
15. **Key expiry** (format 6.0): keys put with the time they expire, by a
    clock the caller gives, hidden from every read from then on, and
    purged (deleted for real, so replicas and feeds see it) a step at a
    time or as writes go.
16. **Namespaces**: keyspaces of their own in one database, with the
    key-value API each, one transaction across them, snapshots of them and
    the tool's `--ns`
    ([examples/kv_namespaces.c](examples/kv_namespaces.c)).
17. **Document expiry** (format 8.0): documents written with the time they
    expire, hidden from every read from then on (queries on an index too),
    and purged through the documents layer, out of their counts and
    indexes, a step at a time or as writes go
    ([examples/doc_readings.c](examples/doc_readings.c)).
18. **Aggregates**: queries that give rows computed from the documents
    they select, `count`, `sum`, `min`, `max`, `avg` and
    `count(distinct p)`, over the whole match or per group (`group by`,
    filtered by `having`), with exact sums and means, on an index where
    one helps; and projections, a few fields of each document
    ([examples/doc_stats.c](examples/doc_stats.c)).
19. **Compound and unique indexes** (format 9.0): indexes of up to four
    paths, used through a prefix of `=` and `in`, and unique ones that
    refuse a write giving two documents one value.
20. **Array elements**: conditions on any element of an array
    (`tags[*] = "x"`, `items[*].price > 100`), and multikey indexes
    (format 10.0) with an entry for each element, alone or among other
    paths ([examples/doc_tags.c](examples/doc_tags.c)).
21. **Expressions**: arithmetic and functions (`abs`, `floor`, `round`,
    `length`, `lower`, `coalesce`, ...) in filters, orders and rows:
    `end > start`, `price * qty >= 100`, `sum(price * qty)`, `group by
    floor(t / 3600) as hour`, `max(temp) - min(temp) as spread`; exact,
    rounded once ([examples/doc_hourly.c](examples/doc_hourly.c)).
22. **Encryption at rest** (format 13.0): with a key, keys, values,
    documents, checkpoints and saved indexes are encrypted and
    authenticated (ChaCha20-Poly1305, from Monocypher); a wrong key is
    `HXQ_E_KEY`, a changed byte `HXQ_E_CORRUPT`, never other data. A
    compaction encrypts, decrypts or rekeys a database; shared readers,
    snapshots, the feed, replicas, flash and the tool all work encrypted
    ([examples/kv_encrypted.c](examples/kv_encrypted.c)).
23. **Covered queries and explain**: totals and groups answered from an
    index's keys without reading a document, and the plan of any query, with
    why each index is used or not
    ([examples/doc_explain.c](examples/doc_explain.c)).

The tests fail every allocation in turn, simulate thousands of power cuts,
and run on Linux and (cross-compiled) under wine. The plan
and API are in [docs/PLAN.md](docs/PLAN.md); the on-disk format is
specified in [docs/FORMAT.md](docs/FORMAT.md). What stays the same from
version 1.0 on is in [docs/STABILITY.md](docs/STABILITY.md).

```c
#include <stdio.h>
#include "hxql.h"

hxq_options o;
hxq_db *db;
char buf[64];
uint32_t n;

hxq_options_init(&o);
o.flags = HXQ_OPEN_CREATE;
if (hxq_open("my.db", &o, &db) == HXQ_OK) {
    hxq_put(db, "name", 4, "hxql", 4);
    if (hxq_get(db, "name", 4, buf, sizeof buf, &n) == HXQ_OK)
        printf("%.*s\n", (int)n, buf);
    hxq_close(db);   /* syncs */
}
```

[examples/kv_basic.c](examples/kv_basic.c) does a little more: deletes,
iteration and a read-only reopen. Every call returns an `hxq_status`
(`hxq_status_str` names it); [include/hxql.h](include/hxql.h) documents each
one.

### What to know

* **Writes are all or nothing.** A failed put or delete leaves the log and
  the index as they were.
* **Transactions.** Between `hxq_begin` and `hxq_commit`, writes take
  effect together or not at all, across a crash too; `hxq_rollback` puts
  everything back. Reads see the open transaction's writes. With a docs
  handle attached, `hxq_docs_begin` / `hxq_docs_commit` /
  `hxq_docs_rollback` do the same for documents, collections and indexes.
* **Writes are durable after `hxq_sync`** (or `hxq_close`), or at once with
  `HXQ_OPEN_SYNC_WRITES`. Each sync after a write appends a small sync
  marker, so recovery can tell lost unsynced writes from damage. A failed
  sync fails the handle: close and reopen.
* **Out of memory is survivable.** Every call that allocates returns
  `HXQ_E_NOMEM` when the allocator returns NULL, with nothing changed and
  nothing leaked; the handle stays usable. Closing never allocates.
* **Opening is quick.** The key index is checkpointed into the log at
  syncs once the log has grown enough (`checkpoint_bytes`, 8 MiB by
  default), at the end of every compaction, and by `hxq_checkpoint`; an
  open loads the last checkpoint and reads only what follows it.
* **Data is checked.** Opening checks the lengths and CRC of every record
  it reads (all of them with `HXQ_OPEN_CHECK_ALL`), and every get checks
  the record's CRC again.
* **A crash loses only unsynced writes.** On open, a damaged tail that no
  sync covered is cut off (a read-only open just stops before it), and
  `hxq_get_stats` says how many bytes went. Damage to synced data is
  refused with `HXQ_E_CORRUPT`, and the file is left untouched.
* **Iterators freeze the store.** While one is open, writes and
  `hxq_close` return `HXQ_E_BUSY`; reads still work.
* **Snapshots don't.** `hxq_snapshot` takes a consistent read view of the
  database (`hxq_snap_get`, `hxq_snap_exists`, `hxq_snap_count`,
  `hxq_snap_iter_open`) that stays as it was while writes, transactions and
  syncs go on, and its iterators never make writes busy. It costs memory
  only for the keys written since it was taken (`snapshot_bytes` in the
  stats). While one is open, compaction and `hxq_close` wait for it.
  `hxq_snap_iter_open_range` / `_prefix` give its keys in key order, and
  `hxq_snap_copy_to` (or `_begin` / `_step`) copies it, compacted, into
  another storage while writes go on: a backup. Taken right after a sync,
  the copy is a replica at the snapshot's feed position (`hxq_snap_pos`),
  so `hxq_replicate` carries it on from there. `hxq_docs_snapshot` does
  the same for documents: collections, gets, scans and queries as they
  were, with cursors that never make writes busy, and `hxq_dsnap_copy_to`
  copies one with its collections in the copy's checkpoint.
* **Ordered iteration costs memory.** `hxq_iter_open` walks the log in no
  order. A range or prefix iterator goes in key order (bytewise; write
  numbers big-endian), on an ordered index the first one builds and every
  write then keeps up to date. It holds each key's first 16 bytes, about
  40 to 80 bytes a key (`ordered_bytes` in the stats), and reads the rest
  of a key back only when two keys share those 16 bytes.
  `HXQ_OPEN_ORDERED` builds it at open. It is never written to the file.
* **Indexes can come back at open.** With `HXQ_OPEN_SAVE_INDEXES` (format
  7.0) a checkpoint saves the documents' built indexes, and a docs open
  from it loads them without reading the documents: the first query is
  as fast as the rest. A compaction keeps them too: it maps each entry to
  its record's new place, reading keys, not documents, and its copy's
  checkpoint saves them, so a shared reader's refresh after it loads them
  at once. The open reads the checkpoint once, keeping its documents' part
  for the docs open (until a first write). `hxq_index_state` says which
  were loaded, `hxq_index_build` builds them before a checkpoint, and
  `hxq_index_check` compares one with a build from the documents.
* **An index can have several paths.** With `HXQ_OPEN_COMPOUND_INDEXES`
  (format 9.0: a new database is made 10.0, which is 9.0 and more, or a
  compaction converts one),
  `hxq_index_create(d, "readings", "sensor, t")` orders the documents by
  sensor, then time: `sensor = "s1" and t > 100` reads only that sensor's
  part, `sensor = "s1" order by t desc limit 5` stops after five, and
  `sensor = "s1" select max(t)` reads one entry from its end. Several
  values (`in`) read each combination. A query uses the index with the
  most leading paths it has `=` or `in` on.
* **Or index each element of an array.** `hxq_index_create(d, "posts",
  "tags[*]")` (format 10.0, with `HXQ_OPEN_COMPOUND_INDEXES` as above) has
  an entry for each distinct tag of each post, so `tags[*] = "db"` and
  `tags[*] in ["c", "db"]` read only the posts with those tags, each
  once; `"author, tags[*]"` serves `author = "ann" and tags[*] = "db"`.
  One path of an index may have `[*]`; such an index is never used for
  an order, and is never unique.
* **Or be unique.** `hxq_index_create_unique(d, "users", "email")` (9.0)
  refuses, with `HXQ_E_EXISTS` and nothing written, a put or insert that
  would give two documents one email (`1` and `1.0` count as one value; a
  document without the field is not checked), in a transaction against
  its own writes; declaring one where two documents already share a value
  is refused too.
* **Or be on an expression, or of part of a collection** (format 12.0:
  `hxq_options.format = 12` makes a new database so, and a compaction
  converts one). `hxq_index_create(d, "users", "lower(email)")` serves
  `lower(email) = "ann@example.com"`, its order and its groups, for queries
  that write the same expression; `"t where status = \"open\""` has entries
  for the open documents alone, and serves the queries whose own filter
  asks for no others. Either may be unique: `"email where deleted = false"`
  lets a deleted user share an email.
* **Namespaces keep keys apart.** `hxq_ns_open(db, "sessions", &ns)` gives
  a keyspace of its own, with the key-value API (`hxq_ns_put`, `_get`,
  `_delete`, `_count`, iteration in key order, `hxq_ns_drop`): one log,
  one sync and one transaction across all of them, and replicas, snapshots
  and expiry as for any key (`hxq_snap_ns_get` and the rest read one in
  a snapshot). `hxq_ns_at` lists them.
* **Keys can expire.** Give the handle a clock (`hxq_options.clock`, in any
  units) and `hxq_put_expiring` stores a key with the time it expires
  (format 6.0; a new database with a clock is 8.0). From then on every
  read hides it, by the clock: gets,
  iterators, snapshots, copies, replicas (the feed carries the expiry).
  It still takes a record, and `hxq_count` counts it, until a purge
  (`hxq_purge_step`, or `purge_step_bytes` with every write) deletes it
  for real, or a compaction leaves it out. A clock set back brings it
  back until then.
* **Documents can expire too** (format 8.0): `hxq_doc_put_expiring`,
  `hxq_doc_insert_expiring` and their JSON forms. An expired document is
  hidden from gets, scans, queries (on an index or not) and snapshots,
  but its collection's count and indexes hold it until it is deleted, and
  a compaction keeps it, so counts and saved indexes stay exact.
  `hxq_doc_expires` says when one expires. `hxq_docs_purge_step` purges
  expired documents (and keys) as ordinary document deletes; with
  `purge_step_bytes`, every write runs a step of it. `hxq_purge_step`
  alone leaves documents to the layer.
* **Ask the store for totals.** `temp > 20 group by sensor select
  count(*), avg(temp) as mean order by mean desc` gives one row a sensor
  instead of every reading (`hxq_query_group` and `hxq_query_agg` in C).
  A row is a document with no id (`idlen` 0), and `hxq_doc_json` turns
  it, or any document's CBOR, into JSON. Sums and means are exact,
  whatever order the documents come in. `having n > 1` keeps only some
  rows, and `count(distinct day)` counts distinct values. Groups are held
  in memory, except when grouping by an indexed path (rows then come in
  its order, one group at a time); `min` or `max` alone of an indexed
  path reads from the index's end, `count(distinct p)` alone reads it a
  run of equal values at a time, and `count(*)` of everything, without a
  clock, is the collection's count.
* **Compute in queries.** `end > start`, `price * qty >= 100 order by
  price * qty desc`, `lower(name) = "ann"`: either side of a comparison
  and an order key may be an expression (`+ - * / %` and `abs`, `floor`,
  `ceil`, `round`, `trunc`, `length`, `lower`, `upper`, `coalesce`;
  `hxq_x_*` and `hxq_q_cmpx` in C). Arithmetic is exact, then rounded
  once: an integer when the result is one that fits, else the nearest
  double, so `1` and `1.0` give the same results. A missing or non-number
  operand, and `x / 0`, give no value, and a comparison with none is
  false. `t > 3600 * 24` still uses an index on `t`. In rows:
  `sum(price * qty) as revenue`, `group by floor(t / 3600) as hour`,
  `max(temp) - min(temp) as spread`, `having spread > 2`, and computed
  fields in a projection (`select price * qty as total`).
* **Or for a few fields.** `age >= 30 select name, address.city as city`
  gives each matching document (with its id) as just those fields, in
  the query's order and on its index (`hxq_query_field` in C).
* **One element, several conditions.** `any(items, sku = "x" and qty > 2)`
  holds when a single element of the array meets all of them, where
  `items[*].sku = "x" and items[*].qty > 2` may be met by two; `@` is the
  element itself (`any(scores, @ >= 5 and @ < 7)`). A multikey index on
  `items[*].sku` or `scores[*]` answers it (`hxq_q_elem` in C).
* **Rows per element.** `group by tags[*] select count(*)` counts tags,
  not documents, and `group by items[*].sku select sum(items[*].price *
  items[*].qty) as revenue` adds up each item: a `[*]` path in the rows
  makes a line per element, in which every such path is of that element.
  `each(items, price > 100)` keeps only those elements
  ([examples/doc_orders.c](examples/doc_orders.c)).
* **See what a query reads.** `hxq_query_explain(d, "books", q, &doc, &len)`
  gives its plan as a document: the index it reads or none, whether that
  index's keys alone answer it, and for every other index why not. Nothing
  is read or built (docs/QUERY.md, "The plan of a query";
  [examples/doc_explain.c](examples/doc_explain.c)).
* **Change documents in place.** `set n = n + 1, unset draft, add tags
  "new" where price < 20` is an update: actions (`set`, `unset`, `push`,
  `add`, which is push unless it is there, and `pull`, of a value or of
  the elements that meet a condition: `pull items (qty = 0)`), each value an
  expression over the document as it was, so a counter needs no read
  first. Parse it as any query (or build it: `hxq_query_set` and the
  others), then `hxq_query_update(d, "books", q, &matched, &changed)`
  changes every match, all of them or none; `hxq_doc_update` changes one
  document by id, or makes it (`HXQ_UPDATE_UPSERT`). Indexes, expiry, the
  feed and snapshots follow as for puts (docs/QUERY.md, "Updates";
  [examples/doc_counters.c](examples/doc_counters.c)).
* **Compact when it pays.** Overwrites and deletes add records, so the log
  grows. `hxq_get_stats` gives the log's size and what the live records
  need; `hxq_compact` rewrites the log with only those (a temp file renamed
  over the database, so a crash leaves one or the other), and
  `hxq_compact_to` does it into a storage of yours. Nothing compacts
  behind your back. The index is rebuilt in memory on every open.
* **Values can be compressed.** `hxq_options.compress_min` (0 = never):
  values at least that long are stored compressed, when that saves at
  least a sixteenth, and read back transparently everywhere (gets,
  iterators, the feed, replicas, documents). A database that compresses is
  format 5.0, which hxql versions before it cannot read, so a new database
  becomes 5.0 only when created with it; a 4.x one stays 4.x, written
  plainly, until a compaction with it converts it (and a compaction
  without it turns a 5.0 database back into a plain 4.1 one). It works
  within a value, so it pays on values that repeat themselves: a batch of
  log lines, JSON with its field names. `hxq_stats` gives `compress_in`
  and `compress_out`.
* **Compaction can be spread out.** `hxq_compact_begin`, then
  `hxq_compact_step(db, budget, &done)` as often as suits you: each step
  reads at most `budget` bytes of the log, the database is used as usual
  between steps (writes made meanwhile end up in the copy), and the step
  that reaches the end switches to the copy, as `hxq_compact` does.
  `hxq_stats` tells the progress (`compact_copied`, `compact_left`). With
  `hxq_options.compact_step_bytes` set, every write also does a step, so
  a compaction once begun finishes on its own under a steady write load.
  With documents, `hxq_docs_compact_begin` and `hxq_docs_compact_step`;
  on flash, `hxq_compact_begin_to` the other bank fills it a little at a
  time.
* **One writer, and readers beside it.** A file is locked while open: a
  second writer, or a writer while plain read-only handles have it, gets
  `HXQ_E_LOCKED`, in this process or another (on Linux and Windows;
  elsewhere on POSIX, only other processes are kept out).
  `HXQ_OPEN_NOLOCK` skips the lock. A shared reader (`HXQ_OPEN_SHARED`)
  takes none: it runs beside the writer, in another process or thread,
  sees the database as of the writer's last sync (never part of a
  transaction), and catches up with `hxq_refresh`. A handle is not
  thread-safe, but handles share nothing: one thread per handle.

## The change feed

A feed reads what a database has committed and synced since a position:

```c
hxq_feed *f;
hxq_change c;
hxq_pos pos;                       /* stored by the consumer: epoch, offset */
if (hxq_feed_open(db, have_pos ? &pos : NULL, &f) == HXQ_OK) {
    while (hxq_feed_next(f, &c) == HXQ_OK) {
        /* c.op (put or delete), c.key, c.klen; hxq_feed_value for a put's
         * value; c.last ends a unit: a write, or a whole transaction */
        if (c.last)
            hxq_feed_pos(f, &pos); /* resume from here */
    }
    hxq_feed_close(f);
}
```

It stops at the last sync, so it never gives a write that a crash could
lose, nor any part of a transaction that was rolled back; call
`hxq_feed_next` again after the next sync (or, on a shared reader, the
next `hxq_refresh`) and it goes on. A compaction starts a new **epoch**
(`hxq_stats.epoch`): a position from before it is `HXQ_E_STALE`, and a
feed from the new epoch's start gives every live key once.

A **replica** takes them: `hxq_replicate(primary, replica, 0, NULL)`
catches it up, in process. Each unit is applied with `hxq_apply`, which
writes the unit and the position after it in one transaction, so after a
crash the replica is the primary as of the position it stored, and goes on
from there (`hxq_replica_pos`). When the primary has compacted, the replica
starts again from a full copy, emptying itself in the same transaction as
the first unit. Between machines, the tool does it through a pipe:

```sh
pos=$(hxql replica.db replica-pos)        # empty the first time: a full copy
hxql primary.db feed $pos | ssh host hxql replica.db apply
```

## Encrypted at rest

Give a key, and a random source for the salts and nonces a writer draws
(`hxq_random_os` where there is an OS; a read-only open needs none):

```c
hxq_crypto key;
memset(&key, 0, sizeof key);
key.random = hxq_random_os;
memcpy(key.key, my_32_byte_key, 32);   /* from a key store, or a KDF */
hxq_options_init(&o);
o.flags = HXQ_OPEN_CREATE;
o.crypto = &key;                       /* copied; wiped at the close */
hxq_open("secret.db", &o, &db);        /* a new database: format 13.0 */
```

Every key and value (with documents, checkpoints and the indexes they
save) is then encrypted and authenticated, each copy of the database
under a key of its own derived from yours. Opening with another key, or
none, is `HXQ_E_KEY`; a record changed in the file is `HXQ_E_CORRUPT` when
it is read, never another value. What is not hidden: the record headers
(how many records, their sizes and kinds) and when the file was synced.
Records cannot be changed, left out, reordered or made up: each one's tag
covers the one before it. **What is not prevented**: someone who can write
the file can put back an older one, or cut off its newest writes, as a power
cut would. Files encrypted before format 13.0 promise less, until they are
compacted. [docs/CRYPTO.md](docs/CRYPTO.md) says all of this in full; no one
outside the project has reviewed the encryption yet. A compaction changes the key, or
encrypts or decrypts the database:

```c
hxq_compact_crypto(db, &new_key);   /* NULL: decrypt */
hxq_compact(db);                    /* the database goes on under new_key */
```

A shared reader then gets `HXQ_E_KEY` from `hxq_refresh`, and stays where it
was until opened again with the new key, or with none.

The cipher is [Monocypher](https://monocypher.org)'s, vendored in
`third_party/monocypher` (see its README); hxql writes no cipher of its own.

## On flash

Describe the flash with an `hxq_flash` (its read, program and erase
functions, block size and count), and open the database on
`hxq_storage_flash`:

```c
hxq_flash fl = { my_read, my_program, my_erase, 4096, 256, my_ctx };
hxq_storage st;
hxq_options o;
hxq_db *db;
hxq_storage_flash(&fl, NULL, &st);
hxq_options_init(&o);
o.storage = &st;
hxq_open(NULL, &o, &db);   /* the handle takes the storage over */
```

The flash is two banks, its halves: the database lives in one. Each erase
block holds 32 bytes of header and `block_size - 32` bytes of the log, and
one block is kept free. When the bank fills, writes fail until a
compaction, which writes the other bank and switches to it, atomically
across a power cut:

```c
hxq_storage next;
if (hxq_storage_flash_other(&st, &next) == HXQ_OK) {
    if (hxq_compact_to(db, &next) == HXQ_OK)   /* hxq_docs_compact_to with documents */
        st = next;
    else
        next.close(next.ctx);
}
```

`hxq_storage_flash_bank` says which bank a flash storage is on, and its
generation.

## The command-line tool

`make tool` builds `build/hxql`, which works on a database from the shell:

```sh
hxql my.db put greeting hello        # creates the database
hxql my.db get greeting
hxql my.db keys gr                   # keys starting "gr", in key order
hxql my.db range a m                 # keys from "a" up to "m" ("": unbounded)
hxql --reverse my.db keys            # backwards
hxql my.db info                      # format, keys, sizes, checkpoint
hxql my.db check                     # read and check every record
hxql my.db dump > keys.jsonl         # JSON lines; base64 for non-UTF-8 bytes
hxql other.db load < keys.jsonl      # in one transaction
hxql my.db backup copy.db            # a compacted copy (a replica: prints its position)
hxql my.db compact 65536             # compact in steps of 64 KiB, showing progress
hxql --compress 64 my.db compact     # convert to compressed values (5.0); info shows the saving
hxql --ttl 3600 my.db put session x  # expires in an hour (8.0: --clock compact converts one)
hxql my.db purge                     # delete what has expired, documents too (replicas see the deletes)
hxql --ns cfg my.db put theme dark   # a key of namespace "cfg" (get, keys, dump... too)
hxql my.db namespaces                # the namespaces, with their counts
hxql --shared my.db keys             # beside a running writer
hxql my.db feed [POS]                # committed, synced changes, as JSON lines
hxql replica.db apply < changes      # ... applied to a replica
hxql --key-file k my.db put a b      # encrypted (13.0): k holds 32 bytes, or 64 hex digits
hxql --key-file k my.db info         # "encrypted yes"; a wrong key: exit 1
hxql --key-file k plain.db encrypt   # compact into a copy under k
hxql --key-file k --new-key-file k2 my.db rekey
hxql --key-file k my.db decrypt
```

Built with documents (the default), it works on them too:

```sh
hxql my.db doc-insert people '{"name": "Ann", "age": 31}'   # prints the new id
hxql my.db doc-put people ann '{"name": "Ann", "age": 31}'
hxql my.db update people 'set age = age + 1 where name = "Ann"'
hxql --id home --upsert my.db update pages 'set views = coalesce(views, 0) + 1'
hxql my.db doc-get people '#1'       # #N: a number id
hxql my.db index-create people age
hxql my.db find people 'age >= 30 order by age desc limit 10'
hxql my.db find people 'group by city select count(*), avg(age)'   # rows
hxql my.db find people 'age > 30 select name, city'                 # fields
hxql my.db find orders 'price * qty > 100 select price * qty as total'  # computed
hxql my.db explain people 'age > 30 select name'    # the plan, and why
hxql my.db collections               # names, counts, indexes
hxql --ttl 60 my.db doc-insert readings '{"t": 21.5}'   # gone in a minute (8.0)
hxql --save-indexes my.db compact    # checkpoints keep the indexes (7.0),
                                     # and compactions
hxql --compound my.db compact        # indexes of several paths, or of [*] (10.0):
hxql my.db index-create readings 'sensor, t'
hxql my.db index-create posts 'tags[*]'
hxql --unique my.db index-create users email   # a shared email: "exists"
hxql --format 12 my.db compact       # indexes on expressions, or of a part (12.0):
hxql my.db index-create users 'lower(email)'
hxql my.db index-create orders 't where status = "open"'
hxql my.db checkpoint                # (builds them first, for it to save)
hxql my.db export people > people.jsonl   # {"id": ..., "doc": {...}} lines
hxql other.db import people < people.jsonl
```

`check` then also reads every document, and builds every index and
checks it against a scan; on a 7.0 database it opens it again from its
checkpoint and compares each index loaded from there with a build from
the documents. `info` and `collections` mark the indexes loaded from the
checkpoint. JSON cannot hold everything a document can:
byte strings come out of `export` as base64url text, and NaN and
infinities as null.

With `--flash BLOCK`, the database is a raw flash image, read out of a
device: a file of erase blocks of `BLOCK` bytes. `info` names its current
bank and generation, and `compact` writes the other bank:

```sh
hxql --flash 4096 dump.bin info
hxql --flash 4096 dump.bin compact
```

Keys and values are text, or `x:` and hex digits; document ids the same,
or `#N`. `hxql --help` lists the rest.

## Using it

Nothing in the Makefile is needed: add `include/` to your include path and
compile `src/*.c` and `third_party/monocypher/monocypher.c`, plus
`src/hxds_avlhash.c`, `src/hxds_avl_core.c` and `src/hxds_tree.c` from hxds
(a sibling checkout at `../hxds`, or `HXDS=path`) with
`-I../hxds/include -I../hxds/src`.

## Building and testing

```sh
make test         # every suite, sanitized, through hxci (HXCI=../hxci)
make test-alone   # the same binaries without hxci
make lib          # build/libhxql.a (DOCS=0: without the documents layer)
make examples     # build/examples/kv_basic
make test-win     # the suites for Windows (MinGW-w64), run under wine
make test-tsan    # a writer and shared readers on threads, under ThreadSanitizer
make tool         # build/hxql, the command-line tool
```

Tests use [hxci](https://github.com/MicrogarbageLabs/hxci)'s `hxtests.h`
harness; `make test` builds hxci from `../hxci` (or `HXCI=path`).
`HXCI_ARGS=--affected make test` runs only what changed files reach.

## Licence

CC0 1.0: public domain where possible. See `LICENSE`.
