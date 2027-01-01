# What hxql promises from 1.0

**In effect from version 1.0.0.** Until then the API and the formats may
still change, and this says what they are being prepared for.

## Versions

Versions are `MAJOR.MINOR.PATCH`. Within 1.x:

* A **patch** fixes faults.
* A **minor** version may add functions, statuses, flags, enum values, query
  features and formats.
* Nothing is taken away or changes meaning before 2.0. What should no longer
  be used is marked so in its comment, and keeps working until then.

`HXQ_VERSION` is the header's version and `hxq_version()` the library's.

## Programs (source)

The public API is what `include/hxql.h`, `include/hxq_storage.h` and
`include/hxq_doc.h` declare. A program written for 1.0 compiles with any 1.x
and behaves the same, if it:

* **starts structs it fills from zero**: `hxq_options` with
  `hxq_options_init`, `hxq_crypto` and `hxq_change` with zeros. A new field's
  zero always means "as before". Reserved fields must be 0; anything else is
  `HXQ_E_INVALID`.
* **treats a status it does not know as an error**. New ones may be added for
  new features, never in place of one a 1.0 call is documented to return.
* **does not pass flags it does not know**: an unknown flag is
  `HXQ_E_INVALID`, so that it can mean something later.
* **does not use names starting with `hxq__` or `HXQ__`**, nor anything under
  `src/`.

A fault's fix may change what a program sees, when what it saw was against
the documentation.

## Programs (binary)

A program built against the shared library 1.0 runs with any later 1.x of
it, on the same platform:

* Every status, flag and enum value keeps its number.
* Public structs keep their size, and their fields their place. New fields
  take reserved ones.
* `hxq_allocator`, `hxq_storage`, `hxq_flash`, `hxq_pos` and `hxq_value` are
  final: nothing is added to them.
* No exported function is removed or changes its arguments.

`tests/api.c` pins all of this, and `make check-api` compares it with the
headers and with what a shared library exports.

## Files

* **Every 1.x opens every format** from 1.0 to the newest it knows.
* **A file keeps its format** until a compaction, which never makes it an
  older one. (Decrypting is the exception that is none: the copy is what the
  file would be without encryption.)
* **A newer format is written only when it is asked for**, by an option or
  by a feature that needs it; but a compaction makes a file older than 4.1
  at least that. So an upgrade of hxql alone never makes a file
  that the version before could not read.
* `docs/FORMAT.md` is the specification, and each format it describes is
  frozen.

The one reason to break the third rule is security: if encryption needs a
new format to be safe, new encrypted files will use it, and the release will
say so.

## Queries

`docs/QUERY.md` is the specification of what a query means. A query text or
a built query gives the same results with any 1.x. New words of the language
never change what an existing text means.

An index never changes a result.

## The tool

The commands and options of `hxql` and its exit codes are kept, and only
added to. What `dump` writes, `load` of any later 1.x reads.

## Not promised

* **Which plan a query takes**, or that `explain` says the same of it.
* **The order** of results without an `order by`, and of a plain iterator.
* **Speed and memory use.**
* **The text** of `hxq_status_str`, of error messages, and of the tool's
  other output.
* **The bytes of a file** two versions write for the same calls: only that
  each can read the other's, if it knows the format.
* **A static library's inner names**, and mixing object files of two
  versions.
* **Encryption**: promised only once it has been reviewed
  ([CRYPTO.md](CRYPTO.md), section 7).

## What hxql is not for

These are its design, and do not change in 1.x:

* One writer at a time. Readers can run beside it.
* Every key has an entry in memory (not the key itself, its value or its
  document), so memory bounds the number of keys.
* One handle is used by one thread at a time.
* There is no server and no network.
