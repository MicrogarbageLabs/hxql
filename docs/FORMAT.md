# hxql on-disk format, version 2.0

This is the normative description of an hxql database. A database is a single
byte stream: a file, a RAM buffer, or whatever a storage adapter provides. Any
reader that follows this document can read what hxql writes.

Version 2.0 adds one record type to 1.0: the **sync marker**, written at
every sync, so that a reader can tell writes that were never synced from
damage to synced data. Everything else is unchanged. hxql writes new
databases as 2.0, and still reads and writes 1.0 files (as 1.0, without
markers). Where the two differ, this document says so.

The code that implements it is `src/hxq_format.c` (encoding) and
`src/hxq_db.c` (the scan and the index). `tests/format.c` pins the example
bytes below.

## Conventions

* Every integer is unsigned and **little-endian**, written byte by byte.
* **CRC32C** is the Castagnoli CRC: reflected polynomial `0x82F63B78`,
  initial value `0xFFFFFFFF`, final XOR `0xFFFFFFFF`. This is the same CRC
  that iSCSI, ext4 and SSE4.2's `crc32` instruction use. Check value:
  CRC32C(`"123456789"`) = `0xE3069283`.
* Offsets are counted from the start of the stream.

## Layout

```
+-------------+----------+----------+-----+----------+
| file header | record 0 | record 1 | ... | record n |
|  32 bytes   |          |          |     |          |
+-------------+----------+----------+-----+----------+
```

The stream is append-only. A writer only ever adds records at the end; it
never changes bytes that are already written. The only exception is cutting
off a record it has just failed to finish writing. The records run back to
back, from offset 32 to the end of the stream, with no padding and no
trailer.

## File header (32 bytes)

| offset | size | field | value |
|---:|---:|---|---|
| 0 | 8 | magic | `48 58 51 4C 44 42 00 01` (`"HXQLDB\0\x01"`) |
| 8 | 2 | format major | 2 (1 for a 1.0 file) |
| 10 | 2 | format minor | 0 |
| 12 | 4 | flags | 0 |
| 16 | 12 | reserved | 0 |
| 28 | 4 | CRC32C of bytes 0..27 | |

A reader checks the header like this:

1. If the magic differs, or the CRC does not match, the stream is corrupt.
2. If the major is 0, the stream is corrupt.
3. If the major is anything other than 1 or 2, the format is unknown:
   refuse it (hxql reports `HXQ_E_FORMAT`). A 1.0 reader refuses a 2.0
   file this way.
4. Accept any minor, and ignore the flags and the reserved bytes. A later
   minor version may only add things that an x.0 reader of the same major
   can safely skip. Anything else needs a new major.

A stream shorter than 32 bytes is corrupt, except an empty one. hxql treats
an empty stream as a new database and writes a header to it when it opens it
for writing.

## Records (20-byte header, then the key and the value)

| offset | size | field |
|---:|---:|---|
| 0 | 1 | op: `1` PUT, `2` DELETE (a tombstone), `3` SYNC (2.0 only) |
| 1 | 1 | record flags: 0 |
| 2 | 2 | key length `klen`, 1..65535 (always 0 for a SYNC) |
| 4 | 4 | value length `vlen`, 0..2^30 (always 0 for a DELETE, 16 for a SYNC) |
| 8 | 8 | transaction id: written 0; PUT and DELETE readers ignore it |
| 16 | 4 | CRC32C over header bytes 0..15, then the key, then the value |
| 20 | `klen` | key |
| 20 + `klen` | `vlen` | value |

The next record starts at `offset + 20 + klen + vlen`.

### Checks

A reader checks the following from the 20-byte header alone, before reading
anything after it. Any one of them failing means the stream is corrupt:

* op is not 1 or 2, or 3 in a 2.0 file. Ops 4 and above are reserved (for
  example for transaction commits); adding one needs a new major version.
* record flags are not 0
* a PUT or DELETE with `klen` 0
* a SYNC with `klen` other than 0, `vlen` other than 16, or a transaction
  id other than 0
* `vlen` is over 2^30
* a DELETE with `vlen` other than 0
* `20 + klen + vlen` runs past the end of the stream. A record that would be
  cut off is treated the same way: a torn write at the tail is corrupt, not
  skipped.

Then the CRC is checked over the header's first 16 bytes, the key and the
value. A mismatch means the stream is corrupt.

A SYNC record is also checked against its offset (see below). The limits
that follow do not apply to it.

A PUT or DELETE can pass every check and still exceed the limits a reader
was opened with (`max_key_len`, `max_value_len`). hxql then refuses to open the
stream with `HXQ_E_TOO_LARGE`, not `HXQ_E_CORRUPT`, so that a reader with
larger limits can still open it.

### Meaning

Records are read in stream order:

* **PUT** sets the key's value. A later PUT of the same key replaces it.
* **DELETE** removes the key. A DELETE of a key that is not present is
  allowed and does nothing. hxql never writes one, but accepts it.
* **SYNC** changes no key. It records that everything before it was synced.

Keys are compared as raw bytes. The live set is whatever remains after
applying every PUT and DELETE in order.

## Sync markers (2.0)

A SYNC record is always exactly 36 bytes, and its value is:

| offset in the value | size | field |
|---:|---:|---|
| 0 | 8 | `48 58 51 4C 53 59 4E 43` (`"HXQLSYNC"`) |
| 8 | 8 | the offset of this SYNC record in the stream |

A SYNC whose stored offset is not its own offset is corrupt. The offset
makes a marker recognisable where it stands, without knowing where any
record before it begins: 36 bytes at offset `p` are a valid marker exactly
when they equal the marker a writer would write at `p`. A reader can find
markers by searching bytes, even past damage.

A writer appends a marker before each storage sync that follows a write,
and nowhere else. The 1.0 format has no markers. How a reader uses them
after a crash is under Recovery, below.

### Crash model and what markers promise

Between syncs, a medium may keep appended bytes in any order, or lose
them: after a crash, the part of the stream after the last sync can be cut
short, have holes, be zero-filled, or hold later bytes without earlier
ones. A sync that returned success means every byte before it, marker
included, survived. So damage before the last valid marker is damage to
synced data; damage after it can only be lost, unsynced writes.

## Recovery (reader policy)

How hxql reads a stream that a crash may have damaged. This is policy, not
format: another reader may be stricter.

**The header.** A stream of at most 32 bytes in which every byte is either
the new-database header's byte at that position or zero is an unfinished
database: a crash came between appending the header and syncing it, so it
holds no data. A writable open starts it again (truncates it and writes a
header); a read-only open refuses it, as it does an empty stream. Anything
else that is not a valid header is corrupt.

**The records.** Records are read in order up to the first damaged one, at
offset X: a malformed or cut-short header, a CRC mismatch, or a bad marker.
A record over the reader's limits counts as damaged only if its CRC fails;
otherwise it is too large (`HXQ_E_TOO_LARGE`) for this reader.

* **2.0:** search [X, end) byte by byte for a valid sync marker. If one is
  found, synced data was damaged: the stream is corrupt (`HXQ_E_CORRUPT`)
  and left as it is. If none is, [X, end) was never synced: it is dropped.
* **1.x** (no markers): [X, end) is dropped only if it is plainly a write
  cut short: fewer than 20 bytes, a well-formed record header whose record
  reaches or runs past the end, or nothing but zero bytes. Anything else is
  corrupt.

Dropping means: a writable open truncates the stream to X and syncs; a
read-only open leaves the stream alone and reads only up to X. The valid
records before X are kept, even those after the last marker: they reached
the medium, though no sync covered them. hxql reports the dropped bytes
(`hxq_get_stats`, `recovered_bytes`).

What this cannot see: a crash that loses the last marker together with
everything after the previous synced point looks like an unsynced tail, so
a stream truncated by damage exactly there is accepted, shorter.

## Worked example

The file header that hxql writes:

```
00: 48 58 51 4c 44 42 00 01  02 00 00 00 00 00 00 00   HXQLDB.. major 2, minor 0, flags 0
10: 00 00 00 00 00 00 00 00  00 00 00 00 2a 34 e1 97   reserved, CRC32C 0x97E1342A
```

(A 1.0 header has `01` at offset 8, and its CRC32C is `0xCE252CED`.)

`PUT "key" = "value"`, 28 bytes:

```
01 00 03 00 05 00 00 00  00 00 00 00 00 00 00 00   op 1, flags 0, klen 3, vlen 5, txn 0
3b 0f ee 54                                        CRC32C 0x54EE0F3B
6b 65 79 76 61 6c 75 65                            "key" "value"
```

`DELETE "key"`, 23 bytes:

```
02 00 03 00 00 00 00 00  00 00 00 00 00 00 00 00   op 2, flags 0, klen 3, vlen 0, txn 0
94 32 e4 02                                        CRC32C 0x02E43294
6b 65 79                                           "key"
```

Together these make an 83-byte stream in which `key` is no longer present.

A sync marker right after the header, at offset 32 (`0x20`), 36 bytes:

```
03 00 00 00 10 00 00 00  00 00 00 00 00 00 00 00   op 3, flags 0, klen 0, vlen 16, txn 0
56 d4 27 eb                                        CRC32C 0xEB27D456
48 58 51 4c 53 59 4e 43  20 00 00 00 00 00 00 00   "HXQLSYNC", offset 32
```

## Documents (a convention over the records)

The documents layer (`hxq_doc.h`, built with `HXQ_ENABLE_DOCS`) adds no
record type: it stores documents as ordinary PUT and DELETE records under
keys that start with byte `00`. The key-value API refuses to write such
keys, so they only ever hold what is described here. A reader without the
documents layer sees them as plain keys.

| key | value |
|---|---|
| `00 64` (`"d"`) *name* `00` *id* | the document: one CBOR map, deterministic, in the subset below |
| `00 6D` (`"m"`) *name* | the collection's metadata: a CBOR map (below) |

* *name*: the collection's name, 1..255 bytes of UTF-8 without `00`. A
  collection exists while it has a document key or a metadata key.
* *id*: one or more bytes, any value. Ids that the layer hands out are
  8 bytes, an unsigned integer big-endian, counting from 1; the next is
  one past the largest 8-byte id in the collection.
* Other keys starting with `00` are reserved; a reader must ignore them.

**The CBOR subset.** A document is one CBOR data item (RFC 8949), a map at
the top, made of: unsigned and negative integers (values from -2^63 to
2^64-1), byte strings, UTF-8 text strings (strictly valid), arrays, maps
whose keys are text strings with no two equal, `false`, `true`, `null`, and
floats of 16, 32 or 64 bits. No tags, no `undefined` or other simple
values, no indefinite lengths; at most 32 levels of arrays and maps.

**Deterministic.** As RFC 8949 section 4.2.1 describes: every head
(integer, length, count) in its shortest form; every float in the shortest
of the three widths that holds its value exactly, and every NaN as
`f9 7e00`; the entries of every map sorted by the bytes of their encoded
keys. So two equal documents are equal bytes.

Example: `{"name": "Ann", "age": 31}` in the collection `people` with the
id `ann`:

```
key    00 64 70 65 6f 70 6c 65 00 61 6e 6e            00 "d" "people" 00 "ann"
value  a2 63 61 67 65 18 1f 64 6e 61 6d 65 63 41 6e 6e  {"age": 31, "name": "Ann"}
```

**Metadata.** A CBOR map. The key `"indexes"`, if there, is an array of
at most 32 text strings, each a field path (`docs/QUERY.md`) on which the
collection has a secondary index, in the order they were declared; with
no indexes the map is empty (`a0`). A reader ignores keys it does not
know. The indexes themselves are not stored: they are built in memory from
the documents. Example, indexes on `a` and `n.x`:

```
value  a1 67 69 6e 64 65 78 65 73 82 61 61 63 6e 2e 78  {"indexes": ["a", "n.x"]}
```

## Not in the format

The index (key hash to record offset) lives only in memory. hxql rebuilds
it on every open by scanning the records. So do the documents layer's
secondary indexes, built from the documents the first time a query wants
one, and again after compaction.

Compaction (`hxq_compact`) is not a format operation either: it writes a
new 2.0 stream with only the live records, in their old order, ending in
a sync marker, and replaces the old stream with it. A file database does
that by writing `<path>.compact` and renaming it over `<path>`, so a crash
leaves one stream or the other; a leftover `<path>.compact` is not part of
the database, and hxql deletes it on a writable open.
