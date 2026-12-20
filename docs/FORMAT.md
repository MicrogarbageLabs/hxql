# hxql on-disk format, version 1.0

This is the normative description of an hxql database. A database is a single
byte stream: a file, a RAM buffer, or whatever a storage adapter provides. Any
reader that follows this document can read what hxql writes.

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
| 8 | 2 | format major | 1 |
| 10 | 2 | format minor | 0 |
| 12 | 4 | flags | 0 |
| 16 | 12 | reserved | 0 |
| 28 | 4 | CRC32C of bytes 0..27 | |

A reader checks the header like this:

1. If the magic differs, or the CRC does not match, the stream is corrupt.
2. If the major is 0, the stream is corrupt.
3. If the major is anything other than 1, the format is unknown: refuse it
   (hxql reports `HXQ_E_FORMAT`).
4. Accept any minor of major 1, and ignore the flags and the reserved bytes.
   A later minor version may only add things that a 1.0 reader can safely
   skip. Anything else needs a new major.

A stream shorter than 32 bytes is corrupt, except an empty one. hxql treats
an empty stream as a new database and writes a header to it when it opens it
for writing.

## Records (20-byte header, then the key and the value)

| offset | size | field |
|---:|---:|---|
| 0 | 1 | op: `1` PUT, `2` DELETE (a tombstone) |
| 1 | 1 | record flags: 0 |
| 2 | 2 | key length `klen`, 1..65535 |
| 4 | 4 | value length `vlen`, 0..2^30 (always 0 for a DELETE) |
| 8 | 8 | transaction id: written 0; readers ignore it in 1.0 |
| 16 | 4 | CRC32C over header bytes 0..15, then the key, then the value |
| 20 | `klen` | key |
| 20 + `klen` | `vlen` | value |

The next record starts at `offset + 20 + klen + vlen`.

### Checks

A reader checks the following from the 20-byte header alone, before reading
anything after it. Any one of them failing means the stream is corrupt:

* op is not 1 or 2. Ops 3 and above are reserved, for example for commit
  markers. Adding one needs a new major version.
* record flags are not 0
* `klen` is 0
* `vlen` is over 2^30
* a DELETE with `vlen` other than 0
* `20 + klen + vlen` runs past the end of the stream. A record that would be
  cut off is treated the same way: a torn write at the tail is corrupt, not
  skipped.

Then the CRC is checked over the header's first 16 bytes, the key and the
value. A mismatch means the stream is corrupt.

A record can pass every check and still exceed the limits a reader was
opened with (`max_key_len`, `max_value_len`). hxql then refuses to open the
stream with `HXQ_E_TOO_LARGE`, not `HXQ_E_CORRUPT`, so that a reader with
larger limits can still open it.

### Meaning

Records are read in stream order:

* **PUT** sets the key's value. A later PUT of the same key replaces it.
* **DELETE** removes the key. A DELETE of a key that is not present is
  allowed and does nothing. hxql never writes one, but accepts it.

Keys are compared as raw bytes. The live set is whatever remains after
applying every record in order.

### Error policy (version 1.0 readers)

hxql 1.0 repairs nothing. Any corrupt header or record, including a torn
record at the tail, refuses the open, and the stream is left exactly as it
was. A later version may choose to cut a torn tail off. That is a reader
policy and does not change this format.

## Worked example

The file header that hxql writes:

```
00: 48 58 51 4c 44 42 00 01  01 00 00 00 00 00 00 00   HXQLDB.. major 1, minor 0, flags 0
10: 00 00 00 00 00 00 00 00  00 00 00 00 ed 2c 25 ce   reserved, CRC32C 0xCE252CED
```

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

## Not in the format

The index (key hash to record offset) lives only in memory. hxql rebuilds
it on every open by scanning the records. Version 1.0 has no compaction, so
the stream grows with every write, including overwrites and deletes.
