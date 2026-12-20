# AGENTS.md - working on hxql

hxql is a C99 key-value store: append-only log + in-memory hash index.
The plan, milestones, API and on-disk format are in `docs/PLAN.md`; follow
its milestones in order, one commit each.

## Rules

- C99, no compiler extensions, no third-party dependencies (hxds, a sibling
  hx* library at `HXDS ?= ../hxds`, provides the index's avlhash; its two
  sources are compiled in). The library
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

## Tests

- hxci's `hxtests.h` (`../hxci/include`). One binary per `tests/<suite>.c`;
  add a suite to `TEST_SUITES` and `SRC_<suite>` in the Makefile.
- `make test` runs everything through hxci, sanitized; `make test-alone`
  runs without it. A single binary: `build/tests/run_tests_core --list`, or
  pass test names.
- Tests may include `hxq_internal.h` (`-Isrc`). The counting/failing
  allocator in `tests/core.c` is the pattern for allocation-failure tests.
