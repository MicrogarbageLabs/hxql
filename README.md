# hxql

An embeddable key-value store in pure C99: an append-only log on a pluggable
storage adapter, with an in-memory hash index. No dependencies beyond two
source files of [hxds](../hxds) (its avlhash, compiled in), no global
mutable state, no threads; every allocation goes through allocator hooks and
every byte of I/O through a storage interface, so it fits embedded targets.

**Status:** Phase 1, milestones 1-4 of 7. Status codes, options, the
allocator hooks, the on-disk format (encode/decode, CRC32C), the RAM and file
storage adapters (POSIX and Win32) and the key index (on hxds' avlhash)
exist; the store itself (open/put/get/delete) does not yet. The plan, API and
on-disk format are in [docs/PLAN.md](docs/PLAN.md).

## Using it

Nothing in the Makefile is needed: add `include/` to your include path and
compile `src/*.c`, plus `src/hxds_avlhash.c` and `src/hxds_avl_core.c` from
hxds (a sibling checkout at `../hxds`, or `HXDS=path`) with
`-I../hxds/include -I../hxds/src`.

## Building and testing

```sh
make test         # every suite, sanitized, through hxci (HXCI=../hxci)
make test-alone   # the same binaries without hxci
make lib          # build/libhxql.a
make test-win     # the suites for Windows (MinGW-w64), run under wine
```

Tests use [hxci](https://github.com/MicrogarbageLabs/hxci)'s `hxtests.h`
harness; `make test` builds hxci from `../hxci` (or `HXCI=path`).
`HXCI_ARGS=--affected make test` runs only what changed files reach.

## Licence

CC0 1.0: public domain where possible. See `LICENSE`.
