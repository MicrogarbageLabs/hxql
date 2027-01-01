# hxql on-disk format, version 13.0

This is the normative description of an hxql database. A database is a single
byte stream: a file, a RAM buffer, or whatever a storage adapter provides. Any
reader that follows this document can read what hxql writes.

Version 2.0 adds one record type to 1.0: the **sync marker**, written at
every sync, so that a reader can tell writes that were never synced from
damage to synced data. Version 3.0 adds **transactions**: a transaction id
on PUT and DELETE records, and a COMMIT record, so that several writes take
effect together or not at all. Version 4.0 adds **checkpoints**: the key
index written into the stream, named by every sync marker after it (which
grows by 8 bytes for that), so that a reader can start from the last one
instead of reading every record. Version 4.1 adds the log's **epoch** to the
header, in bytes a 4.0 reader already ignores: it changes when the log is
rewritten (a compaction), so that a position in the log taken by a change
feed can be told from a position in another log. Version 5.0 adds
**compressed values**: a record flag, which every reader before 5.0 refuses
(hence a major), marks a PUT whose value is stored compressed (Compressed
values, below). Version 6.0 adds **expiring keys**: another record flag,
which every reader before 6.0 refuses, marks a PUT whose stored value
starts with the time it expires (Expiring keys, below). Version 7.0 lets a
checkpoint's documents section carry the **documents' built indexes**, in
a form of the section every reader before 7.0 refuses (In checkpoints,
under Documents, below). Version 8.0 lets **documents expire**: their
records are 6.0's expiring PUTs, but a reader before 8.0 would hide an
expired document in some reads and not others, and compact it away under
its collection's count (Expiring documents, under Documents, below); 8.0
is 7.0 and more. Version 9.0 lets a documents' index have **several
paths** (and declares whether one is unique): its declaration is a map,
which every reader before 9.0 refuses, and which a writer before 9.0
would drop the next time it rewrote the metadata (Metadata, under
Documents, below); 9.0 is 8.0 and more. Version 10.0 lets one path of an
index step into arrays with `[*]` (a **multikey index**, with an entry
for each value a document has there), which every reader before 10.0
refuses as a bad path (Metadata, and Saved indexes, under Documents,
below); 10.0 is 9.0 and more. Version 11.0 is **encrypted**: the keys,
values and checkpoints of an 11.0 stream are encrypted and authenticated
(Encrypted streams, below), which every reader before 11.0 would take for
the data itself; 11.0 is 10.0 and more, and every 11.0 stream is
encrypted. Version 12.0 lets a documents' index be on an **expression**,
and of the **part of its collection** a filter selects: declarations every
reader before 12.0 refuses, and an index a writer before it would not keep
(Metadata, and Saved indexes, under Documents, below); 12.0 is 10.0 and
more, and may be encrypted as 11.0 is, or not (the header's flag says).
Version 13.0 is encrypted with every record **chained** to the one before
it (Chained streams, below), COMMITs and SYNC markers sealed too and the
header covered: a reader before it would take their seals for damage. 13.0
is 12.0 and more, and every 13.0 stream is encrypted.
Everything else is unchanged.
hxql writes new databases as 4.1, as 5.0 when it is asked to compress
values, as 7.0 when it is asked to save indexes, as 8.0 when it is given
a clock (it wrote 6.0 then before 8.0 existed), as 10.0 when it is
asked for compound indexes (it wrote 9.0 then before 10.0 existed), as
13.0 when it is given a key (it wrote 11.0, or an encrypted 12.0, then
before 13.0 existed), or as the format it is asked for
(`hxq_options.format`, the only way to a plain 12.0) when that is newer. It
still reads and writes every older file as what it is: 1.0 without
markers, only 3.0 and later with transactions, 1.0 to 3.0 without
checkpoints or epochs, only 5.0 and later with compressed values, only
6.0 and later with expiring keys, only 8.0 and later with expiring
documents, only 9.0 and later with declarations of several paths, and
only 10.0 and later with paths with `[*]` in declarations, and only 12.0
and later with expressions or filters in them. Where the versions
differ, this document says so.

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
| 8 | 2 | format major | 4; 5 for a database that compresses values; 6 for one whose keys may expire; 7 for one whose checkpoints save indexes; 8 for one whose documents may expire too; 9 for one whose indexes may have several paths; 10 for one whose indexes may have a path with `[*]`; 11 for one that is encrypted; 12 for one whose indexes may be on expressions or of part of a collection (1, 2 or 3 for an older file) |
| 10 | 2 | format minor | 1 for 4.1; 0 for 5.0 and later majors, and any older file |
| 12 | 4 | flags | 0; 11.0: 1 (bit 0: encrypted); 12.0: 0 or 1; 13.0: 1 |
| 16 | 8 | epoch (4.1 and later) | 0 for a new database; reserved, 0, before 4.1 |
| 24 | 4 | reserved | 0 |
| 28 | 4 | CRC32C of bytes 0..27 | |

A reader checks the header like this:

1. If the magic differs, or the CRC does not match, the stream is corrupt.
2. If the major is 0, the stream is corrupt.
3. If the major is anything other than 1 to 13, the format is unknown:
   refuse it (hxql reports `HXQ_E_FORMAT`). An older reader refuses a
   newer major this way: a 2.0 reader would otherwise apply the writes of
   transactions that never committed.
4. 11.0 and 13.0: flag bit 0 must be set (else the stream is corrupt); 12.0: it is
   set in an encrypted stream only. Otherwise
   accept any minor, and ignore the flags and the reserved bytes. A later
   minor version may only add things that an x.0 reader of the same major
   can safely skip. Anything else needs a new major.
5. 4.1 and later: the epoch is bytes 16..23 (u64); a 4.0 file has epoch 0. A
   writer that rewrites the log (a compaction) gives the copy's header the
   epoch one higher. A 4.0 writer compacts to epoch 0 again: a position
   taken in a 4.1 log must not be used after a 4.0 writer compacted it.

A stream shorter than 32 bytes is corrupt, except an empty one. hxql treats
an empty stream as a new database and writes a header to it when it opens it
for writing.

## Records (20-byte header, then the key and the value)

| offset | size | field |
|---:|---:|---|
| 0 | 1 | op: `1` PUT, `2` DELETE (a tombstone), `3` SYNC (2.0 and later), `4` COMMIT (3.0 and later), `5` CHECKPOINT (4.0), `6` KEY (11.0) |
| 1 | 1 | record flags: 0; on a PUT, bit 0 (1) from 5.0: its value is compressed; bit 1 (2) from 6.0: it expires |
| 2 | 2 | key length `klen`, 1..65535 (always 0 for a SYNC, a COMMIT or a CHECKPOINT) |
| 4 | 4 | value length `vlen`, 0..2^30 (always 0 for a DELETE; 16 for a SYNC, 24 in 4.0; 8 for a COMMIT; 13.0: 28 more for both; at least 44 for a CHECKPOINT; 6.0: 8 more for a PUT that expires; 11.0: 28 more for a PUT, a DELETE and a CHECKPOINT, and 56 for a KEY) |
| 8 | 8 | transaction id: 0 for a single write; from 3.0, nonzero puts a PUT or DELETE in that transaction (1.0 and 2.0 readers ignore the field, and their writers write 0) |
| 16 | 4 | CRC32C over header bytes 0..15, then the key, then the value |
| 20 | `klen` | key |
| 20 + `klen` | `vlen` | value |

The next record starts at `offset + 20 + klen + vlen`.

### Checks

A reader checks the following from the 20-byte header alone, before reading
anything after it. Any one of them failing means the stream is corrupt:

* op is not 1 or 2, or 3 in a 2.0 file or later, or 4 in a 3.0 file or
  later, or 5 in a 4.0 file, or 6 in an 11.0 file. Ops 7 and above are
  reserved; adding one needs a new major version.
* 11.0: a PUT, DELETE or CHECKPOINT with `vlen` under 28 (its seal: a
  DELETE's `vlen` is exactly 28; the minimums and limits below apply to
  `vlen - 28`), or a KEY with `klen`, transaction id or `vlen` other than
  0, 0 and 56
* record flags are not 0, except on a PUT: in 5.0, flags 1 with `vlen` of
  at least 4; from 6.0, flags 1, 2 or 3, with `vlen` of at least 4, 8 or 12
  (the prefixes the flags say the value starts with)
* a PUT or DELETE with `klen` 0
* a SYNC with `klen` other than 0, `vlen` other than 16 (24 in 4.0), or a
  transaction id other than 0
* a CHECKPOINT with `klen` other than 0, `vlen` under 44, or a
  transaction id other than 0
* a COMMIT with `klen` other than 0, `vlen` other than 8, or a transaction
  id of 0
* `vlen` is over 2^30 (not counting a PUT's expiry or seal)
* a DELETE with `vlen` other than 0
* `20 + klen + vlen` runs past the end of the stream. A record that would be
  cut off is treated the same way: a torn write at the tail is corrupt, not
  skipped.

Then the CRC is checked over the header's first 16 bytes, the key and the
value. A mismatch means the stream is corrupt.

A SYNC record is also checked against its offset, a COMMIT against its
transaction, and a CHECKPOINT against its offset and its lengths (see
below). The limits that follow apply to none of them.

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
* **COMMIT** ends a transaction: its PUTs and DELETEs take effect here, in
  their order, all at once (see Transactions).
* **CHECKPOINT** changes no key. It records the live keys at that point.

Keys are compared as raw bytes. The live set is whatever remains after
applying every PUT and DELETE in order.

## Compressed values (5.0)

A PUT with record flags 1 stores its value compressed. Its stored value
(`vlen` bytes, under the CRC as any value) is the value's own length, u32,
then a **stream** that decodes to exactly that many bytes. A reader that
reads the value decodes it; the value as put is what every read gives. A
decoded length over the reader's own value limit is that limit exceeded,
as a plain value over it is.

The stream is a sequence of **runs**. Each run is:

| part | size | meaning |
|---|---|---|
| token | 1 | high 4 bits: the literal count `L`; low 4 bits: the match length minus 4, `M` |
| more literal count | 0 or more | if `L` is 15: bytes added to `L`, each 0..255, the last one below 255 |
| literals | `L` | copied to the output |
| offset | 2 | u16, 1..65535: the match starts this many bytes back from the output's end, never before its start |
| more match length | 0 or more | if `M` is 15: bytes added to `M`, as for `L` |

after which the match, `M + 4` bytes, is copied from the output starting at
the offset back, one byte at a time (so a match may overlap the bytes it
writes: offset 1 repeats the last byte). The **last run** ends after its
literals: the stream ends there, with no offset. A stream is corrupt if it
ends anywhere else, if a length or an offset reaches outside the output, or
if it does not decode to exactly the stored length.

hxql stores a value compressed only when that saves at least a sixteenth of
it (the stream and its 4-byte length come to at most `vlen - vlen/16`); a
reader need not know this. The encoder is greedy: it looks up the previous
position whose next 4 bytes hash the same (a table of 4096 entries), checks
the bytes, extends the match as far as it goes, and moves on; any encoder
that writes valid streams is fine.

For example, `abc` repeated to 35 bytes is the stream `3F 61 62 63 03 00 0D
00`: a token of 3 literals and a match length of 15 (more follows), `abc`,
offset 3, 13 more (so 4 + 15 + 13 = 32 bytes of match), then the last run,
a token of 0 literals. The whole record, `PUT "key"` with that value:

```
01 01 03 00 0C 00 00 00  00 00 00 00 00 00 00 00   op 1, flags 1, klen 3, vlen 12, txn 0
42 94 EF 96                                        CRC32C 0x96EF9442
6b 65 79                                           "key"
23 00 00 00                                        the value's length: 35
3f 61 62 63 03 00 0d 00                            the stream
```

## Expiring keys (6.0)

A PUT with record flag bit 1 set expires: its stored value (`vlen` bytes,
under the CRC as any value) starts with the time it expires, a u64, then
the value as it would be stored without it (compressed, if bit 0 is set
too, as above). The time is in the units of the writer's clock, which this
format does not fix; hxql only compares it with the clock of the reader.

A reader with a clock treats the key as absent once its clock reads that
time or later: every read hides it, until a DELETE of the key, or a newer
PUT, takes its place in the stream. A reader without a clock never treats
a key as expired. A record that has expired is still a record: the key
index holds it, and a checkpoint names it, as any PUT. A compaction (below)
leaves out the PUTs that have expired by its own clock when it copies them
(but not a document's, 8.0: Expiring documents, below),
as it leaves out deleted keys; one that has already copied an older value
of the key writes a DELETE for it in the copy. Purging an expired key is
an ordinary DELETE record: nothing in the stream says why it was written.

For example, `PUT "key" = "abc"` expiring at `0x0102030405060708`, after
the 6.0 header (as 4.1's, with `06 00` at offset 8, minor `00`, and the
CRC32C `0x4AEEEADE`):

```
01 02 03 00 0B 00 00 00  00 00 00 00 00 00 00 00   op 1, flags 2, klen 3, vlen 11, txn 0
45 82 A8 BB                                        CRC32C 0xBBA88245
6b 65 79                                           "key"
08 07 06 05 04 03 02 01                            expires: 0x0102030405060708
61 62 63                                           "abc"
```

## Encrypted streams (11.0)

(13.0 seals its records the same way, but for what Chained streams, below,
changes.)

(What this document says of 11.0's encryption, here and elsewhere, is so of
a 12.0 stream whose header has flag bit 0 set, and not of one without.)
An 11.0 stream is encrypted with **ChaCha20-Poly1305** (RFC 8439) under
a key of its own: **HChaCha20**(the master key, the stream's 16-byte
salt). The master key is 32 bytes the writer and readers are given; a
copy of a database (a compaction's, a snapshot's) draws a new salt, so it
has a key of its own. Integers are little-endian as everywhere.

**The KEY record** is the first record, at offset 32: op 6, flags 0,
`klen` 0, transaction id 0, `vlen` 56, and its value:

| offset in the value | size | field |
|---:|---:|---|
| 0 | 8 | `48 58 51 4C 4B 45 59 00` (`"HXQLKEY\0"`) |
| 8 | 16 | the salt |
| 24 | 16 | 16 zero bytes, encrypted (as below) under the stream's key and nonce 0 |
| 40 | 16 | their tag, with the value's first 24 bytes as the associated data |

A reader derives the stream's key from the master key and the salt, and
makes the record again: if it differs (its CRC holding), the master key
is the wrong one (hxql: `HXQ_E_KEY`). hxql writes the header, the KEY
record and a SYNC marker, and syncs, before anything else; a KEY record
damaged before any marker is a creation cut short, which a writer starts
again (it held no data) and a reader sees empty.

**A sealed record** (a PUT or a DELETE): its key field holds the key and
its value field the stored value (the 6.0 expiry and the 5.0 compressed
stream inside it, as without encryption), as one message, encrypted; then
the record's **nonce** (12 bytes) and the message's **tag** (16 bytes):

```
| header (20) | key (klen, encrypted) | value (vlen - 28, encrypted) | nonce (12) | tag (16) |
```

* The message is XORed with ChaCha20's stream under the stream's key and
  the nonce, from block 1 (counter 1); block 0 gives the Poly1305 key, as
  RFC 8439's AEAD does.
* The **associated data** is the record header's first 16 bytes (op,
  flags, `klen`, `vlen` with the 28, transaction id) followed by the
  record's offset in the stream (u64): a record moved, or its header
  changed, has another tag. The tag is RFC 8439's: Poly1305 over the
  associated data, zeros to a multiple of 16, the ciphertext, zeros to a
  multiple of 16, the two lengths as u64.
* The CRC covers the record as stored (ciphertext, nonce and tag). A
  reader checks the tag wherever it checks the CRC; a tag that differs is
  damage (`HXQ_E_CORRUPT`), however good the CRC.
* **A nonce is never used twice under one key**: hxql draws 8 random bytes
  for each writer of a stream (each open that writes, each compaction's
  copy), and counts records from 1 after them (drawing again when the
  count wraps); nonce 0 is the KEY record's. Any rule that never repeats
  a nonce under a stream's key is fine.

**A CHECKPOINT**'s value keeps its first 16 bytes (the magic, its offset)
as they are; the rest (from the entry count to the end of the section) is
the message, sealed as a record's, its nonce and tag after it (`vlen` 28
more). The entries' hashes are the plain keys', as in 4.0.

**Not encrypted**: the file header, every record's header (so the stream
shows how many records there are, of which kinds, and how long), SYNC
markers (which a reader must find by searching bytes) and COMMITs. None
of these has a tag, and no record's tag covers the record before it. So in
11.0 and 12.0 each sealed record is authentic, but the stream as a whole is
not: someone who can change it can cut it at any record, write markers over
whole records, or make a COMMIT. 13.0 is the answer to that.

For example, the stream a new database is under the master key `00 01 ..
1f`, its random source giving `00 01 02 ...` in turn (the salt `00..0f`,
then the writer's prefix `10..17`), after `PUT "key" = "abc"`:

```
48 58 51 4c 44 42 00 01 0b 00 00 00 01 00 00 00 
00 00 00 00 00 00 00 00 00 00 00 00 70 05 5d ed 
                                                 header: major 11, flags 1
06 00 00 00 38 00 00 00 00 00 00 00 00 00 00 00 
1f 8a f3 d8 48 58 51 4c 4b 45 59 00 00 01 02 03 
04 05 06 07 08 09 0a 0b 0c 0d 0e 0f 68 28 25 8a 
40 01 cd c3 eb 21 20 0d 96 2b 9d 55 ac 27 b5 f6 
2b 9d aa 1a 8e 8f 31 98 0e 04 5e c8             
                                                 KEY: salt 00..0f, check, tag
03 00 00 00 18 00 00 00 00 00 00 00 00 00 00 00 
17 ef 1b 57 48 58 51 4c 53 59 4e 43 6c 00 00 00 
00 00 00 00 00 00 00 00 00 00 00 00             
                                                 SYNC at 108
01 00 03 00 1f 00 00 00 00 00 00 00 00 00 00 00 
f8 29 df 65 4e 13 d4 a7 b5 88 10 11 12 13 14 15 
16 17 01 00 00 00 11 f4 0f f7 23 b1 9f 12 14 4d 
4e 3d 23 53 a8 b0                               
                                                 PUT at 152: klen 3, vlen 31; "key" "abc"
                                                 encrypted, nonce 10..17 01000000, tag
```

`tests/format.c` pins these bytes, which were also made apart from hxql
(HChaCha20 in Python, the AEAD of pyca/cryptography).

## Chained streams (13.0)

A 13.0 stream is sealed as an 11.0 one is, with these differences. Every
record then ends with a tag, and every tag covers the one before it.

* **A SYNC and a COMMIT are sealed too**: their value is as in 4.0 (24 and 8
  bytes, not encrypted), then a nonce (12) and the tag (16) of a message of
  no bytes. So `vlen` is 52 and 36, and the records are 72 and 56 bytes. The
  nonces are from the same sequence as the other records'.
* **The associated data** of every record but the KEY record is:

| offset | size | field |
|---:|---:|---|
| 0 | 16 | the record header's first 16 bytes |
| 16 | 8 | the record's offset in the stream |
| 24 | 16 | the 16 bytes before the record: the tag of the one before it |
| 40 | 0, 8, 16 or 24 | what the record keeps plain: nothing for a PUT or a DELETE, a COMMIT's 8 bytes, a CHECKPOINT's first 16, a SYNC's 24 |

* **The KEY record's associated data** is the file header's 32 bytes, then
  the value's first 24. A header that was changed, its format number
  included, fails as a wrong key does.
* **A reader checks the tag of a marker and of a COMMIT** wherever it relies
  on one. A marker whose CRC is right but whose tag is not is damage
  (`HXQ_E_CORRUPT`), wherever it is: no torn write makes one. (Recovery,
  below, still looks for markers by their CRC alone, after damage.)

So a record left out, replaced, or put back from an earlier moment fails the
record after it. What is left is the end: a stream cut short is one that a
power cut could have left, and nothing in it can tell them apart.

For example, under the key and the random source of the example above: a new
database, `PUT "key" = "abc"`, a transaction of `PUT "k2" = "de"`, and a
sync:

```
48 58 51 4c 44 42 00 01 0d 00 00 00 01 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 fe 34 d5 5e
                                                 header: major 13, flags 1
06 00 00 00 38 00 00 00 00 00 00 00 00 00 00 00
80 23 19 5f 48 58 51 4c 4b 45 59 00 00 01 02 03
04 05 06 07 08 09 0a 0b 0c 0d 0e 0f 68 28 25 8a
40 01 cd c3 eb 21 20 0d 96 2b 9d 55 5e f6 5b 96
81 a8 5f cd 1d c0 97 0e a8 7a 9a d0
                                                 KEY: salt 00..0f, check, tag (of the header too)
03 00 00 00 34 00 00 00 00 00 00 00 00 00 00 00
b8 73 00 b0 48 58 51 4c 53 59 4e 43 6c 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 10 11 12 13
14 15 16 17 01 00 00 00 ac 5f 86 fd 64 17 37 ab
e2 50 cd 50 c5 95 53 8d
                                                 SYNC at 108
01 00 03 00 1f 00 00 00 00 00 00 00 00 00 00 00
03 d5 1d a3 fe 42 44 cb 8c 65 10 11 12 13 14 15
16 17 02 00 00 00 11 15 d4 79 03 39 ea 95 19 37
16 e2 26 9c 5e 6b
                                                 PUT at 180
01 00 02 00 1e 00 00 00 01 00 00 00 00 00 00 00
fb 20 2f 38 1a 4d 74 fa 10 11 12 13 14 15 16 17
03 00 00 00 27 d3 ee 8c 67 9a 50 bb 70 5e b3 1e
32 82 ed 58
                                                 PUT txn 1 at 234
04 00 00 00 24 00 00 00 01 00 00 00 00 00 00 00
f5 05 8e 8e ea 00 00 00 00 00 00 00 10 11 12 13
14 15 16 17 04 00 00 00 f1 95 e5 f0 0c 31 6b 11
6f d4 19 99 d0 ab 8b bf
                                                 COMMIT at 286
03 00 00 00 34 00 00 00 00 00 00 00 00 00 00 00
4e fa 22 64 48 58 51 4c 53 59 4e 43 56 01 00 00
00 00 00 00 00 00 00 00 00 00 00 00 10 11 12 13
14 15 16 17 05 00 00 00 eb aa 77 06 c9 34 36 3a
a5 79 a5 78 08 5e d3 4d
                                                 SYNC at 342
```

`tests/format.c` pins these bytes. They come from a program apart from hxql,
written from this section (HChaCha20 in Python, the AEAD of
pyca/cryptography).

## Sync markers (2.0 and later)

A SYNC record is always exactly 36 bytes (44 in 4.0; 72 in 13.0, with its
seal), and its value is:

| offset in the value | size | field |
|---:|---:|---|
| 0 | 8 | `48 58 51 4C 53 59 4E 43` (`"HXQLSYNC"`) |
| 8 | 8 | the offset of this SYNC record in the stream |
| 16 | 8 | 4.0 only: the offset of the newest CHECKPOINT before it, or 0 |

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

## Transactions (3.0)

A PUT or DELETE with a nonzero transaction id belongs to that transaction.
A COMMIT record is always exactly 28 bytes (56 in 13.0, with its seal); its transaction id is the
transaction's, and its value is:

| offset in the value | size | field |
|---:|---:|---|
| 0 | 8 | the offset of the transaction's first record |

A transaction is one run of records: from its first record to its COMMIT
there is nothing but PUTs and DELETEs with its id (no single write, no
other transaction's record, no SYNC), and the COMMIT names that first
record. A reader that meets a record with a nonzero id reads on to the
COMMIT and only then applies the transaction's records, in order. Anything
else is an **unfinished transaction**: the stream ends first, or holds
damage, or a record that does not belong, or a COMMIT with another id or
first record. An unfinished transaction counts as damage at its first
record (see Recovery).

A writer gives each transaction a larger id than the one before, never
writes a marker inside a transaction, and writes nothing after an
unfinished one: it either commits, or cuts the transaction off the end of
the stream (a rollback). A compaction writes the live records with
transaction id 0: the copy holds only committed data, as single writes.

## Checkpoints (4.0)

A CHECKPOINT holds the live keys as they stand right after it: one entry
per key whose last write before it is a PUT. Its value is:

| offset in the value | size | field |
|---:|---:|---|
| 0 | 8 | `48 58 51 4C 43 4B 50 54` (`"HXQLCKPT"`) |
| 8 | 8 | the offset of this CHECKPOINT record in the stream |
| 16 | 8 | `n`, the number of entries |
| 24 | 8 | the live records' total size: `20 + klen + vlen`, summed over the entries |
| 32 | 8 | the largest transaction id in the stream so far |
| 40 | 4 | `m`, the length of a section after the entries (0; reserved for the documents layer) |
| 44 | 22 × `n` | the entries |
| 44 + 22`n` | `m` | the section |

`vlen` is exactly `44 + 22n + m`. Each entry, in no particular order:

| offset | size | field |
|---:|---:|---|
| 0 | 8 | the key's FNV-1a 64 hash: start from `0xCBF29CE484222325`; for each byte, XOR it in, then multiply by `0x100000001B3` (mod 2^64) |
| 8 | 8 | the offset of the key's live PUT record, before the CHECKPOINT |
| 16 | 2 | the key's length |
| 18 | 4 | the value's length |

No key appears twice. A writer writes a CHECKPOINT only outside a
transaction, follows it at once with a SYNC (which names it) and syncs,
and names it in every SYNC after it until the next. So a reader that
starts from the last valid SYNC finds the newest checkpoint directly. It
loads the entries, and reads only the records after the checkpoint, with
the rules below. The records before it are covered by a sync, so damage
there is damage to synced data. A reader that does not check them at
open must check each one when it reads it, as hxql does. A CHECKPOINT
whose checks fail (its offset, its lengths, its CRC, a key twice, an entry
at or after its own offset, a live total that differs from its entries')
is damage to synced data.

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
offset X: a malformed or cut-short header, a CRC mismatch, a bad marker or
checkpoint, a COMMIT outside a transaction, or the first record of an
unfinished transaction (3.0 and later). (From a checkpoint, as above,
reading starts after it.)
A record over the reader's limits counts as damaged only if its CRC fails;
otherwise it is too large (`HXQ_E_TOO_LARGE`) for this reader.

* **2.0 to 4.0:** search [X, end) byte by byte for a valid sync marker. If one is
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

Since no marker is ever written inside a transaction, a crash before a
transaction's COMMIT and the sync after it reached the medium leaves an
unfinished transaction with no marker after it: it is dropped, all of it.
A transaction is all or nothing.

**Readers beside a writer.** A reader that runs while a writer appends
(hxql's shared readers) reads only up to the stream's last valid marker:
a writer never cuts the stream back below its last marker (a rollback, an
undone write and recovery all cut only after it; a compaction writes a
new stream), and only whole transactions come before a marker. It finds
that marker by searching back from the end, and treats whatever follows
it as not there yet. A record it cannot read whole after the marker is
the writer still appending, not damage; damage before it is.

What this cannot see: a crash that loses the last marker together with
everything after the previous synced point looks like an unsynced tail, so
a stream truncated by damage exactly there is accepted, shorter.

## On raw flash (hxq_storage_flash)

A storage, not the format: on raw NOR-style flash, hxql's stream above is
kept in one of two banks, the flash's halves. In a bank it is kept in
logical blocks of `block_size - 32` bytes, each in one erase block after a
32-byte header:

| offset | size | field |
|---:|---:|---|
| 0 | 4 | `48 58 51 46` (`"HXQF"`) |
| 4 | 2 | version, 2 |
| 6 | 2 | 0 |
| 8 | 4 | the logical block number |
| 12 | 4 | the bank's generation |
| 16 | 8 | the sequence number |
| 24 | 4 | CRC32C of bytes 0..23 |
| 28 | 4 | the commit word: `FF FF FF FF` until the bank is committed, then 0 (logical block 0 only) |

A block whose header fails these checks is free. The current bank is the
one whose logical block 0 has a commit word that is not all `FF`, with the
higher generation (with none committed: the first bank). In it, only blocks
of its generation count. The stream is logical blocks 0, 1, 2, ..., each the
valid copy with the highest sequence number, for as long as each next
block's sequence is higher than the one before it. Its length is the last
block's data up to its last byte that is not `FF`.

A writer gives every header a sequence higher than any before it. It
programs a block's header before its data when it extends the stream, and
after its data when it copies a block to cut the stream back. It programs
the commit word at the bank's first sync; a header written later for
logical block 0 carries it programmed. A compaction erases the other bank,
writes the stream there with a generation above every one in either bank,
and commits it with its last sync. A cut before that leaves the old bank
current.

## Worked example

The file header that hxql writes:

```
00: 48 58 51 4c 44 42 00 01  04 00 01 00 00 00 00 00   HXQLDB.. major 4, minor 1, flags 0
10: 00 00 00 00 00 00 00 00  00 00 00 00 8f 07 00 2b   epoch 0, reserved, CRC32C 0x2B00078F
```

(The same with epoch `0x0102030405060708` has `08 07 06 05 04 03 02 01` at
offset 16 and the CRC32C `0xAF5A54B7`. A 5.0 header, with epoch 0, has
`05 00` at offset 8 and minor `00`, and the CRC32C `0x132AF219`. A 4.0
header has minor `00` and the CRC32C `0x246905A4`. A 1.0 header has `01` at offset 8, and its CRC32C is `0xCE252CED`; a 2.0
header has `02` there and the CRC32C `0x97E1342A`; a 3.0 header `03` and
`0xA0A2C397`.)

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

A 3.0 sync marker right after the header, at offset 32 (`0x20`), 36 bytes:

```
03 00 00 00 10 00 00 00  00 00 00 00 00 00 00 00   op 3, flags 0, klen 0, vlen 16, txn 0
56 d4 27 eb                                        CRC32C 0xEB27D456
48 58 51 4c 53 59 4e 43  20 00 00 00 00 00 00 00   "HXQLSYNC", offset 32
```

`PUT "key" = "value"` as the only write of transaction 1, right after the
header (offset 32), and its COMMIT at offset 60:

```
01 00 03 00 05 00 00 00  01 00 00 00 00 00 00 00   op 1, flags 0, klen 3, vlen 5, txn 1
c5 02 e2 a6                                        CRC32C 0xA6E202C5
6b 65 79 76 61 6c 75 65                            "key" "value"

04 00 00 00 08 00 00 00  01 00 00 00 00 00 00 00   op 4, flags 0, klen 0, vlen 8, txn 1
4a a8 e3 26                                        CRC32C 0x26E3A84A
20 00 00 00 00 00 00 00                            first record at 32
```

The same in 4.0, 44 bytes, naming no checkpoint:

```
03 00 00 00 18 00 00 00  00 00 00 00 00 00 00 00   op 3, flags 0, klen 0, vlen 24, txn 0
27 ce 62 40                                        CRC32C 0x4062CE27
48 58 51 4c 53 59 4e 43  20 00 00 00 00 00 00 00   "HXQLSYNC", offset 32
00 00 00 00 00 00 00 00                            no checkpoint
```

A 4.0 stream with `PUT "key" = "value"` at 32 (as above), a checkpoint of
it at 60, 86 bytes:

```
05 00 00 00 42 00 00 00  00 00 00 00 00 00 00 00   op 5, flags 0, klen 0, vlen 66, txn 0
8b 7b d4 03                                        CRC32C 0x03D47B8B
48 58 51 4c 43 4b 50 54  3c 00 00 00 00 00 00 00   "HXQLCKPT", offset 60
01 00 00 00 00 00 00 00  1c 00 00 00 00 00 00 00   1 entry, live 28 bytes
00 00 00 00 00 00 00 00  00 00 00 00               largest txn id 0, section 0
ec 10 5b 36 19 4a c9 3d  20 00 00 00 00 00 00 00   FNV-1a 64 of "key"; its PUT at 32
03 00 05 00 00 00                                  klen 3, vlen 5
```

and the marker after it, at 146 (`0x92`), naming it:

```
03 00 00 00 18 00 00 00  00 00 00 00 00 00 00 00
89 75 9d c0                                        CRC32C 0xC09D7589
48 58 51 4c 53 59 4e 43  92 00 00 00 00 00 00 00   "HXQLSYNC", offset 146
3c 00 00 00 00 00 00 00                            the checkpoint at 60
```

## Namespaces (a convention over the records)

Namespaces add no record type either: a namespace's key *k* is stored as
an ordinary key, `00 6E` (`"n"`) *name* `00` *k*, where *name* is 1 to 255
bytes, none of them `00`, and *k* is 1 byte or more. A namespace exists
while it has a key; nothing else records it. The key-value API refuses to
write keys that start with `00`, so only namespaces write these; a reader
that does not know them sees plain keys.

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
  one past the largest 8-byte id in the collection, or (from a checkpoint's
  section, below) one past the largest it has ever had: never less.
* Other keys starting with `00` are reserved; a reader must ignore them.

**In checkpoints (4.0).** A checkpoint's section, when it has one, holds
the collections as they stand at the checkpoint, so that a reader need
not read every key to learn them. It is one CBOR array, with one entry per
collection, in any order. Each entry is a 5-element array:

1. the name, a text string;
2. the number of documents;
3. the next number id (0: every id is taken);
4. `true` if the metadata key is there;
5. an array of the declared indexes, in the order of the metadata, each
   as the metadata has it (a text string, or from 9.0 on a map).

No name appears twice. A reader that starts from it applies the document
and metadata keys after the checkpoint in log order. A PUT of a document
key that was absent adds one to its collection, and any PUT of an 8-byte
id moves the next number id past it. A DELETE of one that was there takes
one away. A PUT of a metadata key declares its indexes anew, and a DELETE
removes them. A collection with no documents and no metadata key is gone.
Whether a key was there before a record is what the key index said just
before it was applied.

**Saved indexes (7.0).** In a 7.0 stream, an entry may have a sixth
element: an array with one item per declared index, in the order of the
fifth: `null` for an index not built when the checkpoint was written, or
a byte string of its entries, `16k + 8` bytes each for an index of `k`
paths (24 for one): each path's value's 16-byte key in turn (as the
documents layer orders values: a class byte, then the value; a missing
value is 16 zero bytes), then the document's record offset (u64), in
order of key, then offset. Every offset is a document of the collection,
before the checkpoint, whose values at the paths have those keys. In
10.0, a multikey index (a path with `[*]`) has, for each document, an
entry for each distinct key among the values that path reaches (the
other paths' keys with it), or one with that path's key missing (16
zero bytes) when it reaches none: no array there, or an empty one;
entries of one document differ in their keys, so the order by key, then
offset, is still strict. In 12.0, a part that is an expression has the
key of its value for the document, and an index with a filter has entries
only for the documents that satisfy it. So what `docs/QUERY.md` says of the
value of an expression and of when a filter holds is part of this format:
an index saved by one version of hxql is read by the next. A reader that starts from the checkpoint may build the
index from them, reading no document, and then apply the records after
the checkpoint as for the rest. A reader before 7.0 refuses a sixth
element (8.0 is 7.0 and more: the same). hxql saves the indexes built in the checkpoints of the stream
itself, and in a compaction's copy, whose checkpoint has each entry's
offset in the copy (the record of the same key there); never in a
snapshot's copy.

For example, the section of one collection `c` of two documents, `a`
`{"n": 2}` at offset 67 and `b` `{"n": 1}` at offset 96, its index on `n`
saved:

```
81 86 61 63 02 01 F5 81 61 6E       [["c", 2, 1, true, ["n"],
81 58 30                             [h'... (48 bytes)'
03 BF F0 00 00 00 00 00 00 00 00 00 00 00 00 00   key: the number 1.0
60 00 00 00 00 00 00 00                            at 96 ("b")
03 C0 00 00 00 00 00 00 00 00 00 00 00 00 00 00   key: the number 2.0
43 00 00 00 00 00 00 00                            at 67 ("a")
                                     ]]]
```

And in 9.0, the same with `a` `{"n": 2, "m": "x"}` at offset 85 and `b`
`{"n": 1}` at offset 118, its index on `n` then `m` saved (`tests/docckpt.c`
pins both):

```
81 86 61 63 02 01 F5 81              [["c", 2, 1, true, [
A2 65 70 61 74 68 73 82 61 6E 61 6D  {"paths": ["n", "m"],
66 75 6E 69 71 75 65 F4               "unique": false}],
81 58 50                             [h'... (80 bytes)'
03 BF F0 00 00 00 00 00 00 00 00 00 00 00 00 00   n: the number 1.0
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00   m: missing
76 00 00 00 00 00 00 00                            at 118 ("b")
03 C0 00 00 00 00 00 00 00 00 00 00 00 00 00 00   n: the number 2.0
04 78 00 00 00 00 00 00 00 00 00 00 00 00 00 01   m: the text "x"
55 00 00 00 00 00 00 00                            at 85 ("a")
                                     ]]]
```

hxql writes a section only while one documents
handle is attached to the writer, which is then what that handle knows;
and in the checkpoint of a document snapshot's copy, where it is the
collections as the snapshot had them.

**Expiring documents (8.0).** A document key's PUT may expire (record
flag bit 1, as for any key: Expiring keys, above). A reader with a clock
then treats the document as absent once its clock reads that time, in
every read: by its key, in its collection's documents, and among an
index's entries. But it is still a record of its collection until a
DELETE of its key or a newer PUT takes its place: the collection's count
in a checkpoint's section counts it, a saved index has its entry, and a
compaction copies it (unlike an expired plain key) with the rest of its
collection, so that the copy's section and indexes stay true. Only a
DELETE removes it: hxql's documents purge (`hxq_docs_purge_step`) writes
an ordinary DELETE of its key, after which the count, the indexes, a
checkpoint's section, the change feed and replicas no longer have it, as
for any document deleted; the store's own purge of expired keys never
deletes a document key. A writer before 8.0 never writes such a PUT, and
a reader before 8.0 refuses the stream.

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
at most 32 declarations, one for each secondary index of the collection,
in the order they were declared; with no indexes the map is empty
(`a0`). A reader ignores keys it does not know. A declaration is a text
string, a field path (`docs/QUERY.md`): an index on that path. In 9.0 it
may also be a map with the key `"paths"`, an array of 1 to 4 text
strings, each a field path, no path twice (an index ordered by the first
path's values, then the next's), and optionally `"unique"`, `true` or
`false`, in that order and nothing else; hxql writes a map only for
several paths or a unique index, always with both keys. `"unique": true`
promises that no two documents of the collection hold one value at the
paths (by `docs/QUERY.md`'s equality), none missing: a writer must refuse
a write that would break it (hxql does, through its documents layer); a
reader may take it as true. A reader before
9.0 refuses a map. In 10.0 one path of a declaration (no more than one)
may have `[*]` steps (`tags[*]`, `a, items[*].sku`): a multikey index,
never unique (a map with one and `"unique": true` is corrupt). hxql
writes a single such path as a text string, like any other; a reader
before 10.0 refuses it as a path it cannot parse, and a 10.0 reader
refuses two of them, or one in a unique index, as corrupt. In 12.0 a
string of `"paths"` that is not a field path is an expression
(`docs/QUERY.md`: `lower(email)`, `floor(t / 3600)`), of at least one path,
with no parameter, `[*]` or `@`; and the map may have, between `"paths"` and
`"unique"`, the key `"where"`: a text string, a filter without parameters
(`docs/QUERY.md`), the index then being of the documents that satisfy it
(and `"unique": true` a promise about those alone). hxql always writes such
a declaration as a map, with `"unique"`. The indexes
themselves are not stored: they are built in memory from the documents.
Example, indexes on `a` and `n.x`:

```
value  a1 67 69 6e 64 65 78 65 73 82 61 61 63 6e 2e 78  {"indexes": ["a", "n.x"]}
```

and in 9.0, indexes on `a` and on `a` then `n.x`:

```
value  a1 67 69 6e 64 65 78 65 73 82 61 61              {"indexes": ["a",
       a2 65 70 61 74 68 73 82 61 61 63 6e 2e 78          {"paths": ["a", "n.x"],
       66 75 6e 69 71 75 65 f4                             "unique": false}]}
```

and in 12.0, indexes on `a`, on `lower(s)` then `a`, and a unique one on
`b` of the documents with `a > 1`:

```
value  a1 67 69 6e 64 65 78 65 73 83 61 61              {"indexes": ["a",
       a2 65 70 61 74 68 73 82                            {"paths": [
       68 6c 6f 77 65 72 28 73 29 61 61                    "lower(s)", "a"],
       66 75 6e 69 71 75 65 f4                             "unique": false},
       a3 65 70 61 74 68 73 81 61 62                      {"paths": ["b"],
       65 77 68 65 72 65 65 61 20 3e 20 31                 "where": "a > 1",
       66 75 6e 69 71 75 65 f5                             "unique": true}]}
```

## Not in the format

The index (key hash to record offset) lives in memory. hxql builds it at
every open from the last checkpoint and the records after it (or, without
one, from all the records). The documents layer's secondary indexes are
not in checkpoints: they are built from the documents the first time a query wants
one, and again after compaction.

The ordered index (range and prefix iteration) lives in memory only, too:
it is built from the key index, reading each key's first bytes, and kept
up to date by the writes after that.

Compaction (`hxq_compact`, or the same in steps, `hxq_compact_step`)
is not a format operation either: it writes a
new 4.1 stream, its epoch one higher, with the live records in their old
order, all with transaction id 0 (and, when the writer is asked to
compress values, each written as 5.0 would: compressed where that pays;
when it is not, decompressed, and the copy 4.1 again; a writer with a
clock, or a copy of a 6.0 stream, writes 6.0, each expiry kept, and leaves
out what has expired); then, for one done
in steps, the writes
made while it ran (each newest value, and a DELETE for a key the copy holds
that was deleted meanwhile); then a checkpoint of them and a sync marker
naming it, and replaces the old stream with it. A file database does
that by writing `<path>.compact` and renaming it over `<path>`, so a crash
leaves one stream or the other; a leftover `<path>.compact` is not part of
the database, and hxql deletes it on a writable open.
An encrypted stream's copy is 13.0, under a new salt (its records
decrypted and sealed again under the copy's key, compressed ones as they
were); asked to (`hxq_compact_crypto`), a compaction encrypts a stream
(the copy 13.0, under the master key it is given), changes its master
key, or decrypts it (the copy of an 11.0 stream 10.0, of an
encrypted 12.0 or a 13.0 one 12.0: what each is without encryption). A
plain 12.0 stream's copy is 12.0, unless it is encrypted. (A snapshot's copy
keeps its database's format.)
