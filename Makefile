# hxql -- nothing here is needed to use it: add include/ to your include path
# and compile src/*.c. This builds the tests and runs them.
#
#   make            the tests
#   make test       every suite, sanitized, run by hxci (HXCI=../hxci: built into
#                   build/hxci). HXCI_ARGS adds options: --affected (only what changed
#                   files reach, from the compilers' depfiles), -j N, --junit FILE
#   make test-alone the same test binaries without hxci: each runs its tests in one
#                   process, in order. Any build/tests/run_tests_* also runs alone:
#                   --list, or test names to run just those
#   make lib        build/libhxql.a, -O2, no sanitizers (hxds' avlhash included)
#   make examples   build/examples/*, linked against the library (make test builds
#                   them too, so they keep compiling)
#   make check-api  the headers alone in C and C++, and that a shared library exports
#                   exactly what they declare (make test does it too)
#   make test-win   every suite for Windows (MinGW-w64, no sanitizers), run alone under
#                   wine from Linux; on Windows under MSYS2: make test-win WIN_CC=gcc WINE=
#
# The key index is hxds' avlhash and the documents' indexes its hxds_tree
# (HXDS=../hxds, with hxds_tree's seeks and growth): their sources are compiled in.

CC     ?= cc
CFLAGS ?= -O2
WARN   := -std=c99 -Wall -Wextra -Wshadow -Wpedantic
HXDS   ?= ../hxds
INC    := -Iinclude -I$(HXDS)/include -I$(HXDS)/src
B      := build
CORE   := src/hxq_core.c src/hxq_format.c src/hxq_index.c src/hxq_storage_flash.c \
          src/hxq_storage_ram.c src/hxq_storage_file.c src/hxq_db.c src/hxq_ordered.c \
          src/hxq_feed.c src/hxq_crypto.c src/hxq_lz.c src/hxq_ns.c \
          third_party/monocypher/monocypher.c
# The documents layer (Phase 3): DOCS=1 (the default here) builds it in with
# -DHXQ_ENABLE_DOCS; DOCS=0 is the KV store alone. Its sources compile to
# nothing without the define, so compiling src/*.c by hand works either way.
DOCS   ?= 1
DOCS_SRC := src/hxq_cbor.c src/hxq_json.c src/hxq_doc.c src/hxq_query.c src/hxq_ql.c src/hxq_dindex.c src/hxq_agg.c src/hxq_expr.c src/hxq_update.c
ifeq ($(DOCS),1)
CORE   += $(DOCS_SRC)
WARN   += -DHXQ_ENABLE_DOCS
endif
HXDS_NAMES := hxds_avlhash hxds_avl_core hxds_tree
SAN    := -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all
HXCI   ?= ../hxci
TINC   := $(INC) -Isrc -I$(HXCI)/include

all: test

$(B):
	mkdir -p $(B)

# ---- the library ------------------------------------------------------------------------
LIBOBJ := $(CORE:%.c=$(B)/lib/%.o) $(HXDS_NAMES:%=$(B)/lib/hxds/%.o)
$(B)/lib/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(WARN) $(CFLAGS) $(INC) -MD -MP -c $< -o $@
$(B)/lib/hxds/%.o: $(HXDS)/src/%.c
	@mkdir -p $(@D)
	$(CC) $(WARN) $(CFLAGS) $(INC) -MD -MP -c $< -o $@
$(B)/libhxql.a: $(LIBOBJ)
	$(AR) rcs $@ $^
lib: $(B)/libhxql.a
-include $(LIBOBJ:.o=.d)

# ---- the examples, -Wpedantic like the library ----------------------------------------------
EXAMPLES := $(patsubst examples/%.c,$(B)/examples/%,$(wildcard examples/*.c))
$(B)/examples/%: examples/%.c $(B)/libhxql.a
	@mkdir -p $(@D)
	$(CC) $(WARN) $(CFLAGS) -Iinclude $< $(B)/libhxql.a -o $@
examples: $(EXAMPLES)

# ---- the tests: hxtests binaries (hxci's harness), build/tests/run_tests_<suite> ---------
# Each suite's objects go in build/tests/obj/<suite>/, compiled with -MD: each depfile names
# its object and its test binary, so `hxci run --affected` knows which sources reach which
# binary, and make which objects to rebuild. The harness itself is C99 but not -Wpedantic
# clean (HXTEST's trailing empty initializer), so tests build without -Wpedantic.
T           := $(B)/tests
TWARN       := -std=c99 -Wall -Wextra -Wshadow $(if $(filter 1,$(DOCS)),-DHXQ_ENABLE_DOCS)
TEST_SUITES := core api format lz crypto encrypt compress index storage flash kv txn shared ckpt ordered feed replica compact snapshot expire ns tool nomem crash lockfcntl
ifeq ($(DOCS),1)
TEST_SUITES += cbor json docs query ql dindex doctxn docshared docckpt docsnap docexpire agg expr unique update
endif

SRC_core   := tests/core.c $(CORE)
SRC_api    := tests/api.c $(CORE)
SRC_format := tests/format.c $(CORE)
SRC_lz     := tests/lz.c $(CORE)
SRC_crypto := tests/crypto.c $(CORE)
SRC_encrypt := tests/encrypt.c $(CORE)
SRC_compress := tests/compress.c $(CORE)
SRC_index  := tests/index.c $(CORE)
SRC_storage := tests/storage.c $(CORE)
SRC_flash   := tests/flash.c $(CORE)
# the tool, without its main(), called in-process
SRC_tool    := tests/tool.c tools/hxql.c $(CORE)
DEFS_tool   := -DHXQL_TOOL_NO_MAIN
SRC_kv      := tests/kv.c $(CORE)
SRC_txn     := tests/txn.c $(CORE)
SRC_shared  := tests/shared.c $(CORE)
SRC_ckpt    := tests/ckpt.c $(CORE)
SRC_ordered := tests/ordered.c $(CORE)
SRC_feed    := tests/feed.c $(CORE)
SRC_replica := tests/replica.c $(CORE)
SRC_compact := tests/compact.c $(CORE)
SRC_snapshot := tests/snapshot.c $(CORE)
SRC_expire  := tests/expire.c $(CORE)
SRC_ns      := tests/ns.c $(CORE)
SRC_nomem   := tests/nomem.c $(CORE)
SRC_crash   := tests/crash.c $(CORE)
# storage.c again, with the POSIX file lock forced onto fcntl record locks
SRC_lockfcntl  := tests/storage.c $(CORE)
DEFS_lockfcntl := -DHXQ_NO_OFD_LOCKS
SRC_cbor    := tests/cbor.c $(CORE)
SRC_json    := tests/json.c $(CORE)
SRC_docs    := tests/docs.c $(CORE)
SRC_query   := tests/query.c $(CORE)
SRC_ql      := tests/ql.c $(CORE)
SRC_dindex  := tests/dindex.c $(CORE)
SRC_doctxn  := tests/doctxn.c $(CORE)
SRC_docshared := tests/docshared.c $(CORE)
SRC_docckpt := tests/docckpt.c $(CORE)
SRC_docexpire := tests/docexpire.c $(CORE)
SRC_unique := tests/unique.c $(CORE)
SRC_docsnap := tests/docsnap.c $(CORE)
SRC_update  := tests/update.c $(CORE)
SRC_agg     := tests/agg.c $(CORE)
SRC_expr    := tests/expr.c $(CORE)

# hxds' sources are built once, in build/tests/obj/hxds/, for every suite (their
# depfiles name every test binary)
HXDS_TOBJ  := $(HXDS_NAMES:%=$(T)/obj/hxds/%.o)
test_objs  = $(patsubst %.c,$(T)/obj/$1/%.o,$(SRC_$1)) $(HXDS_TOBJ)
obj_suite  = $(firstword $(subst /, ,$(patsubst $(T)/obj/%,%,$1)))
obj_source = $(patsubst $(T)/obj/$(call obj_suite,$1)/%.o,%.c,$1)

$(foreach t,$(TEST_SUITES),$(eval $(T)/run_tests_$(t): $(call test_objs,$(t))))
$(T)/run_tests_%:
	$(CC) $(SAN) $(filter %.o,$^) -o $@

$(T)/obj/hxds/%.o: $(HXDS)/src/%.c
	@mkdir -p $(@D)
	$(CC) $(TWARN) $(SAN) $(TINC) -MD -MP -MT $@ $(TEST_SUITES:%=-MT $(T)/run_tests_%) -c $< -o $@

.SECONDEXPANSION:
$(T)/obj/%.o: $$(call obj_source,$$@)
	@mkdir -p $(@D)
	$(CC) $(TWARN) $(SAN) $(TINC) $(DEFS_$(call obj_suite,$@)) -MD -MP -MT $@ -MT $(T)/run_tests_$(call obj_suite,$@) -c $< -o $@

-include $(sort $(foreach t,$(TEST_SUITES),$(patsubst %.o,%.d,$(call test_objs,$(t)))))

# hxci itself, from its sources (its own ./build.sh also runs its self-tests)
HXCI_SRC := $(filter-out $(HXCI)/src/plat_win32.c,$(wildcard $(HXCI)/src/*.c))
$(B)/hxci: $(HXCI_SRC) | $(B)
	@test -n "$(HXCI_SRC)" || { echo "hxci not found at $(HXCI): clone it there, or set HXCI=path (make test-alone runs without it)"; exit 1; }
	$(CC) -std=c99 -O2 -I$(HXCI)/include $(HXCI_SRC) -pthread -o $@

test: $(TEST_SUITES:%=$(T)/run_tests_%) $(B)/hxci $(EXAMPLES) check-api
	$(B)/hxci run $(TEST_SUITES:%=%/) $(HXCI_ARGS)

test-alone: $(TEST_SUITES:%=$(T)/run_tests_%)
	@for t in $(TEST_SUITES); do echo "== $$t"; $(T)/run_tests_$$t || exit 1; done

# ---- the public names: headers, pinned lists, a shared library's exports (tests/api_check.sh) ---
CXX ?= c++
check-api:
	@mkdir -p $(B)
	@sh tests/api_check.sh "$(CC)" "$(CXX)" $(B) $(HXDS) $(DOCS) "$(CORE) $(HXDS_NAMES:%=$(HXDS)/src/%.c)"

# ---- Windows: the same suites, cross-compiled, each run alone ------------------------------
WIN_CC ?= x86_64-w64-mingw32-gcc
WINE   ?= wine
WT     := $(B)/win
WIN_HXDS := $(HXDS_NAMES:%=$(HXDS)/src/%.c)
$(WT)/run_tests_%.exe: tests/%.c $(CORE) $(WIN_HXDS) $(wildcard include/*.h src/*.h tests/*.h tools/* third_party/monocypher/*.h)
	@mkdir -p $(@D)
	$(WIN_CC) $(TWARN) -O1 -g $(TINC) $(DEFS_$*) tests/$*.c $(WIN_EXTRA_$*) $(CORE) $(WIN_HXDS) -o $@
WIN_EXTRA_tool := tools/hxql.c
WIN_SUITES := $(filter-out lockfcntl,$(TEST_SUITES)) # POSIX-only variant
test-win: $(WIN_SUITES:%=$(WT)/run_tests_%.exe)
	@for t in $(WIN_SUITES); do echo "== $$t (windows)"; $(WINE) $(WT)/run_tests_$$t.exe || exit 1; done

# ---- the command-line tool (tools/): build/hxql ------------------------------------------
tool: $(B)/hxql
$(B)/hxql: tools/hxql.c tools/hxql_tool.h $(B)/libhxql.a
	$(CC) $(WARN) -O2 $(INC) -Itools tools/hxql.c $(B)/libhxql.a -o $@

# ---- threads under ThreadSanitizer (POSIX): a writer and shared readers ------------------
TS := $(B)/tsan
$(TS)/run_tests_threads: tests/threads.c $(CORE) $(WIN_HXDS) $(wildcard include/*.h src/*.h tests/*.h)
	@mkdir -p $(@D)
	$(CC) $(TWARN) -O1 -g -fsanitize=thread -pthread $(TINC) tests/threads.c $(CORE) $(WIN_HXDS) -o $@
# setarch -R: newer kernels randomise mmap more than TSan accepts
test-tsan: $(TS)/run_tests_threads
	setarch -R $(TS)/run_tests_threads

clean:
	rm -rf $(B)

.PHONY: all lib examples check-api test test-alone test-win test-tsan tool clean
