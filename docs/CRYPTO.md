# hxql's encryption, for a reviewer

This describes encryption at rest as it is, for someone asked to find what
is wrong with it. `docs/FORMAT.md` ("Encrypted streams") is the normative
description of the bytes; "Chained streams" is what is written now (format
13.0). No one outside the project has reviewed this yet.

## 1. The brief

hxql is an embeddable key-value store in C99: one append-only file (or
flash image) and an index in memory. With a 32-byte key, keys and values
are encrypted and authenticated in that file.

**What is asked**: is the construction sound for what section 4 claims, does
the code do what section 3 says, and is section 5 complete? Section 6 lists
what we are least sure of. Attacks on the design matter more than style.

**Which code**: the commit that last changed this file
(`git log -1 --format=%H -- docs/CRYPTO.md`).

| To read | Lines, about |
|---|---:|
| `src/hxq_crypto.c`: the AEAD's framing over Monocypher | 130 |
| `src/hxq_db.c`: "encryption" (from `draw` to `key_read`), `rec_check`, `entry_check`, `ckpt_read`, `ckpt_write`, `last_marker`, `start_encrypted`, `key_check`, `append_marker`, `read_value`, `switch_file`, `cp_begin`, `reseal` | 1,100 |
| `src/hxq_format.c`: `hxq__record_decode_enc`, markers, COMMITs | 200 |
| `src/hxq_storage_file.c`: `hxq_random_os` | 40 |
| `docs/FORMAT.md`: "Encrypted streams", "Chained streams" | 190 |

Monocypher 4.0.3 (`third_party/monocypher`) is not in question, only our use
of it. It is its release's but for a prefix on its names;
`third_party/monocypher/README.md` says how to check that.

**To build and test**: a C99 compiler and GNU make, with the `hxds` and
`hxci` repositories beside this one.

```
make build/tests/run_tests_crypto build/tests/run_tests_encrypt
build/tests/run_tests_crypto && build/tests/run_tests_encrypt
```

**Tools, AI ones included, are welcome**: the code is public domain (CC0), so
it may be given to any of them. We ask that a person with experience in
cryptography checks every finding, and every "this holds", and stands behind
it; that the answer says which tools were used and for what; and that only
made-up keys and databases are used. (The code was itself written with an
AI's help, which is a reason for a person to judge it.)

**What an answer should hold**: for each finding, the claim (C1...) or limit
(L1...) it concerns, or that it is a new one; what the attacker needs; what
they gain; and, if there is one, a fix. Also, for each claim, whether it was
examined and held. The reviewer, the commit and the date are then recorded
in section 7.

## 2. Who the attacker is

* **A reader** has the file at one or several moments: a lost disk, a
  backup, a flash chip read out. They do not have the key.
* **A writer** can also change the file, while it is closed or open, and
  knows this document. They may know, or have chosen, some keys and values.
* **Out of scope**: someone who can read the process's memory, or measure
  its time or power closely; and someone who has the key.

## 3. The design

**Keys.** The caller gives a 32-byte master key; hxql has no passphrase
KDF. Each copy of a database (a new file, a compaction's copy, a snapshot's
copy) draws a random 16-byte salt, and is encrypted under
`HChaCha20(master key, salt)`. (`crypt_from`, `crypt_new`)

**The KEY record** is the first record: the salt, then 16 zero bytes
encrypted under nonce 0 with their tag, which also covers the file's header
(format, an "encrypted" flag, an epoch that counts compactions). An open
makes it again and compares it in constant time; a difference is
`HXQ_E_KEY`. (`key_record`, `key_check`)

**Nonces** (12 bytes) are an 8-byte random prefix and a 32-bit count from 1.
A handle draws its prefix when it first writes, and another when the count
wraps. The count never goes back: not after a rollback, nor a failed write.
(`next_nonce`)

**A sealed record** (PUT, DELETE) is one message, the key then the stored
value, under RFC 8439's ChaCha20-Poly1305. The nonce and the tag follow the
ciphertext. (`write_record`, `seal_aad`, `sum_begin` to `sum_end`)

```
| op flags klen vlen txn | crc | key, value: encrypted | nonce 12 | tag 16 |
 \___ 16: in the tag ___/  \4: not   \___ in the tag ___/
```

**The chain.** The associated data is the record header's first 16 bytes,
the record's offset (8), then **the 16 bytes before the record**, which are
the tag of the record before it. So a record that is left out, replaced or
put back changes what the next tag covers. To read one record alone costs
one more read of 16 bytes. (`chain_before`)

**COMMITs and SYNC markers** are sealed the same way, their own fields plain
and in the associated data, with an empty message. A marker says "all before
this was synced", and where the last checkpoint is; a COMMIT names its
transaction and that one's first record. (`fixed_seal`, `fixed_check`)

**A CHECKPOINT** (the index, saved so that an open need not read
everything) is sealed too, but for its first 16 bytes, a magic and its own
offset, which are plain and in the associated data. (`ckpt_write`,
`ckpt_read`)

**Compression** comes before encryption, each value on its own, if the
caller turns it on. An expiry time is in the encrypted value.

**The CRC** (CRC32C) is over the bytes as stored and has no key. It tells a
torn write from a whole one after a power cut; it protects nothing from an
attacker. After damage, recovery looks for a later marker by its CRC alone:
one means that synced data was damaged, which is an error, and none that
the rest is an unsynced tail, which is cut off.

**When a tag is checked.** An open checks the last marker, the checkpoint it
names, and every record after that; with `HXQ_OPEN_CHECK_ALL`, every record.
An earlier record is checked when its value, expiry or length is given, when
an iterator or the feed reaches it, and when a copy takes it. Looking a key
up decrypts the stored key alone, to compare it; if it differs (and the
64-bit hash did not), the record is checked whole before the key is said to
be absent. **What is checked is what is used**: the bytes that go to the
caller or into a copy are the ones the tag was computed over, never read
again. `hxq_get` decrypts into the caller's buffer as it goes: if it returns
an error, the buffer may hold bytes that are not authentic. (`rec_check`,
`read_value`, `entry_check`)

**Copies.** A compaction or a snapshot's copy checks each record, decrypts
it, and seals it again in the copy's own chain, under the copy's key. So a
rekeying is a compaction. (`reseal`)

**Shared readers** open the file with the same key. When a writer's
compaction has replaced it, a reader opens the new one under its own key,
and refuses one under another key or not encrypted. (`switch_file`)

**Randomness** comes from a function the caller gives. `hxq_random_os` reads
`/dev/urandom`, or uses `rand_s` on Windows.

**Wiping.** Master keys, derived keys and AEAD state are wiped after use.
Decrypted keys and values are not. (`db_free`)

**Older files.** hxql wrote 11.0 and encrypted 12.0 before 13.0, and still
reads and writes them as they are until a compaction makes them 13.0. They
have no chain, no tag on COMMITs, markers or the header, and the associated
data stops at the offset. Section 4 is about 13.0 only.

## 4. What we claim

| | Claim | Held by (in `tests/`) |
|---|---|---|
| C1 | A reader learns no byte of a key, a value or a checkpoint beyond what L6 and L7 say. | `encrypt.c`: `a_model_on_an_encrypted_database` (searches for the text; it cannot prove secrecy) |
| C2 | A record or a header changed in any byte fails its check. So no get, iterator, feed or copy gives a value that was not written under this key for that key. | `encrypt.c`: `every_byte_changed`, `changed_bytes_with_their_crc_made_right`, `records_swapped_or_moved`, `readers_refuse_a_record_changed_under_them` |
| C3 | What opens is a state the log went through: no record left out, none made up, transactions whole. (But for L3.) | `encrypt.c`: `a_record_left_out`, `part_of_a_transaction`, `limit_cut_and_forged_markers`, `the_header_changed` |
| C4 | A compaction or a copy never gives a forged record a tag of its own, even if the file changes while it runs. | `encrypt.c`: `a_compaction_refuses_a_record_changed_under_it`, `a_record_changed_between_two_reads` |
| C5 | Damage is never reported as an absent key. | `encrypt.c`: `damage_never_hides_a_key` |
| C6 | With a key, a file that is not encrypted, or is under another key, is refused, whatever its header says; also by a reader already open. | `encrypt.c`: `the_key_must_be_the_one`, `the_header_changed`; `shared.c`: `a_reader_through_encrypting_compactions` |
| C7 | If the random source is good, no nonce is used twice under one key, but for the chance in section 6. | `encrypt.c`: `a_model_on_an_encrypted_database`, `nonces_after_a_rollback_and_a_reopen` |
| C8 | If the random source reports a failure, nothing is written. | `encrypt.c`: `a_random_source_that_fails` |
| C9 | Memory given back to the allocator holds no master or derived key. | `encrypt.c`: `keys_are_wiped_before_memory_is_given_back` |
| C10 | The AEAD is RFC 8439's, in pieces of any size. | `crypto.c`: RFC vectors, and tags from pyca/cryptography; `format.c`: `chained_golden`, a whole file made apart from hxql |

## 5. What we know it does not do

Tests called `limit_*` in `tests/encrypt.c` carry out L1, L3 and L5, and
expect them to work.

**By a writer of the file:**

* **L1. Cut off the newest writes**, at any record. A power cut can leave the
  same file, so nothing in it can tell. A counter kept outside the file
  would be needed.
* **L2. Put back a whole older file**, or another database under the same
  master key: nothing in a file says which database it is. This includes a
  copy from before 13.0, with that format's faults, until the master key is
  changed.
* **L3. Put back a rolled-back record before the last checkpoint**, if they
  read the file before the rollback, over a record of the same size at the
  same offset. Its own tag is right, and an ordinary open does not read the
  record after it, whose tag would fail. `HXQ_OPEN_CHECK_ALL` does.
* **L4. Destroy it, or make it fail to open.** With its KEY record damaged
  and no marker left, a file looks like a creation cut short, and a writer
  starts it again, empty.

**By the random source:**

* **L5. A source that repeats** its bytes at each start (a badly seeded
  microcontroller) gives two sessions the same nonces. The XOR of their
  messages is then open to a reader, and Poly1305's keys are used twice,
  which allows forgery. Nothing detects it. So does a process forked, or a
  virtual machine restored, after its handle first wrote.

**By a reader of the file:**

* **L6. Sizes and counts**: each record's kind, key length, stored value
  length and transaction; where syncs and checkpoints fall; how often it
  was compacted. Two versions of the file also show what was added between.
* **L7. Compression leaks through length.** With compression on, someone who
  chooses part of a value and sees its stored length can learn about the
  rest of that value, as in CRIME. Values are not compressed together.
* **L8. Old copies.** Encrypting a plain database, or rekeying one, writes a
  new file. The old one's bytes may stay on the disk, as with any deleted
  file.

**In memory:** decrypted data is not wiped, nor is the AEAD state of a
check that a failed read cut short.

**In files from before 13.0:** a writer can also leave single records out
(by writing markers over them), apply part of a transaction (by making a
COMMIT), and change the header's epoch. The tests pin that too.

## 6. What we are least sure of

1. **The chain.** We use a Poly1305 tag as the link. Poly1305 is not
   collision-resistant to someone who has its key, but an attacker here has
   no key: to keep the chain they need a record hxql itself sealed for that
   offset, after that same tag, whose own tag equals the one it replaces. We
   take that to be a 2⁻¹²⁸ chance for each pair of such records. Is the
   argument right, and is anything lost by the links being visible?
2. **Is a 64-bit prefix enough?** With *s* writing sessions under one salt,
   the chance that two share a prefix is about *s*² / 2⁶⁵: 2⁻³³ for 2¹⁶
   sessions, 2⁻²⁵ for 2²⁰, 2⁻¹⁷ for 2²⁴. A compaction draws a new salt and
   starts again. Should hxql refuse, or compact, after some number? It does
   not count sessions. XChaCha20 with a 24-byte random nonce would be the
   other way, for 12 more bytes a record.
3. **HChaCha20 as the derivation**, the master key used for nothing else:
   is the 16-byte random salt enough, with no label for the purpose?
4. **The KEY record** gives a reader a known plaintext, and a way to test a
   guessed master key. That is why the key must not be a passphrase. Is
   anything else lost by it?
5. **Keys decrypted before their tag is checked**, for a comparison in
   memory. We see no way to turn this into an oracle without also measuring
   the process's time.
6. **The CRC beside the tag**: it is computed from the ciphertext alone, so
   we believe it tells nothing. An attacker makes it right at will.
7. **The tag is not committing**: a file could be made that opens under two
   keys. We know of no harm in it here.

## 7. Reviews

None yet.
