/*
 * storage: the RAM and file adapters. The conformance tests run the same
 * checks against both; the rest are adapter-specific. The Makefile builds
 * this file twice: as the suite "storage", and as "lockfcntl" with
 * -DHXQ_NO_OFD_LOCKS, so the fcntl record-lock path runs on Linux too.
 *
 * Public domain (CC0). No warranty.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L /* fork, waitpid: the cross-process lock test */
#endif
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "test_alloc.h"
#include "flash_sim.h"

#include <stdio.h>
#include <string.h>

#ifndef _WIN32
#  include <stdlib.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

/* Where a second open in this process conflicts with the first (open file
 * description locks, or Windows); elsewhere only other processes do. */
#if (defined(__linux__) && !defined(HXQ_NO_OFD_LOCKS)) || defined(_WIN32)
#  define LOCKS_PER_OPEN 1
#else
#  define LOCKS_PER_OPEN 0
#endif

/* ---- adapters under test ------------------------------------------------- */

static char path_buf[1024];

static const char *test_path(const char *name)
{
    snprintf(path_buf, sizeof path_buf, "%s/%s", hxtests_dir(), name);
    remove(path_buf); /* a standalone run reuses the directory */
    return path_buf;
}

static hxq_status make_ram(hxq_storage *st)
{
    return hxq_storage_ram(NULL, st);
}

static hxq_status make_file(hxq_storage *st)
{
    return hxq_storage_file(test_path("conformance.db"), HXQ_OPEN_CREATE, NULL, st);
}

/* A fresh simulated flash each time (the last one's is freed). */
static flash_sim conform_flash;
static hxq_status make_flash(hxq_storage *st)
{
    hxq_flash ops;
    flash_free(&conform_flash);
    flash_init(&conform_flash, 4096, 600); /* 2.4 MB */
    ops = flash_ops(&conform_flash);
    return hxq_storage_flash(&ops, NULL, st);
}

typedef struct
{
    const char *name;
    hxq_status (*make)(hxq_storage *st);
} adapter;

static const adapter adapters[] = {
    { "ram", make_ram },
    { "file", make_file },
    { "flash", make_flash },
};
#define N_ADAPTERS (sizeof adapters / sizeof adapters[0])

static uint64_t size_of(hxq_storage *st)
{
    uint64_t n = 0xDEADu;
    HXCHECK_EQ_INT(st->size(st->ctx, &n), 0);
    return n;
}

/* ---- conformance ----------------------------------------------------------- */

HXTEST(conform_empty)
{
    size_t i;
    for (i = 0; i < N_ADAPTERS; i++) {
        hxq_storage st;
        uint8_t b[4];
        hxtests_note("adapter %s", adapters[i].name);
        HXREQUIRE_EQ_INT(adapters[i].make(&st), HXQ_OK);
        HXCHECK_EQ_UINT(size_of(&st), 0);
        HXCHECK_EQ_INT(st.read(st.ctx, 0, b, 0), 0);
        HXCHECK(st.read(st.ctx, 0, b, 1) != 0);
        HXCHECK(st.read(st.ctx, 1, b, 0) != 0);
        HXCHECK_EQ_INT(st.sync(st.ctx), 0);
        st.close(st.ctx);
    }
}

HXTEST(conform_append_read)
{
    size_t i;
    for (i = 0; i < N_ADAPTERS; i++) {
        hxq_storage st;
        uint64_t off = 99;
        uint8_t b[16];
        hxtests_note("adapter %s", adapters[i].name);
        HXREQUIRE_EQ_INT(adapters[i].make(&st), HXQ_OK);

        HXCHECK_EQ_INT(st.append(st.ctx, "hello", 5, &off), 0);
        HXCHECK_EQ_UINT(off, 0);
        HXCHECK_EQ_INT(st.append(st.ctx, "", 0, &off), 0); /* empty append */
        HXCHECK_EQ_UINT(off, 5);
        HXCHECK_EQ_INT(st.append(st.ctx, " world", 6, &off), 0);
        HXCHECK_EQ_UINT(off, 5);
        HXCHECK_EQ_INT(st.append(st.ctx, "!", 1, NULL), 0); /* offset optional */
        HXCHECK_EQ_UINT(size_of(&st), 12);

        HXREQUIRE_EQ_INT(st.read(st.ctx, 0, b, 12), 0);
        HXCHECK_EQ_MEM(b, "hello world!", 12);
        HXREQUIRE_EQ_INT(st.read(st.ctx, 3, b, 5), 0); /* across appends */
        HXCHECK_EQ_MEM(b, "lo wo", 5);
        HXCHECK_EQ_INT(st.read(st.ctx, 12, b, 0), 0);  /* empty, at the end */

        HXCHECK(st.read(st.ctx, 8, b, 5) != 0);         /* past the end */
        HXCHECK(st.read(st.ctx, 13, b, 0) != 0);
        HXCHECK(st.read(st.ctx, UINT64_MAX, b, 1) != 0);
        HXCHECK(st.read(st.ctx, 1, b, (size_t)-1) != 0);
        st.close(st.ctx);
    }
}

HXTEST(conform_large)
{
    enum { N = (1 << 20) + 13 }; /* through several growths */
    static uint8_t in[N], back[N];
    size_t i, j;
    for (j = 0; j < N; j++)
        in[j] = (uint8_t)(j * 31 + (j >> 9));

    for (i = 0; i < N_ADAPTERS; i++) {
        hxq_storage st;
        uint64_t off;
        size_t at = 0, step = 1;
        hxtests_note("adapter %s", adapters[i].name);
        HXREQUIRE_EQ_INT(adapters[i].make(&st), HXQ_OK);
        while (at < N) { /* appends of growing size: 1, 2, 3, ... bytes */
            size_t n = step < N - at ? step : N - at;
            HXREQUIRE_EQ_INT(st.append(st.ctx, in + at, n, &off), 0);
            HXCHECK_EQ_UINT(off, at);
            at += n;
            step++;
        }
        HXCHECK_EQ_UINT(size_of(&st), N);
        memset(back, 0, sizeof back);
        HXREQUIRE_EQ_INT(st.read(st.ctx, 0, back, N), 0);
        HXCHECK(memcmp(in, back, N) == 0);
        st.close(st.ctx);
    }
}

HXTEST(conform_truncate)
{
    size_t i;
    for (i = 0; i < N_ADAPTERS; i++) {
        hxq_storage st;
        uint64_t off;
        uint8_t b[8];
        hxtests_note("adapter %s", adapters[i].name);
        HXREQUIRE_EQ_INT(adapters[i].make(&st), HXQ_OK);
        HXREQUIRE_EQ_INT(st.append(st.ctx, "abcdefgh", 8, NULL), 0);

        HXCHECK(st.truncate(st.ctx, 9) != 0); /* never grows */
        HXCHECK_EQ_UINT(size_of(&st), 8);
        HXCHECK_EQ_INT(st.truncate(st.ctx, 8), 0);
        HXCHECK_EQ_INT(st.truncate(st.ctx, 3), 0);
        HXCHECK_EQ_UINT(size_of(&st), 3);
        HXCHECK(st.read(st.ctx, 2, b, 2) != 0);

        HXCHECK_EQ_INT(st.append(st.ctx, "XYZ", 3, &off), 0);
        HXCHECK_EQ_UINT(off, 3);
        HXREQUIRE_EQ_INT(st.read(st.ctx, 0, b, 6), 0);
        HXCHECK_EQ_MEM(b, "abcXYZ", 6);

        HXCHECK_EQ_INT(st.truncate(st.ctx, 0), 0);
        HXCHECK_EQ_UINT(size_of(&st), 0);
        st.close(st.ctx);
    }
}

/* ---- RAM ------------------------------------------------------------------- */

HXTEST(ram_uses_allocator_and_frees_all)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, -1);
    hxq_storage st;
    static uint8_t blob[5000];
    int k;
    HXREQUIRE_EQ_INT(hxq_storage_ram(&a, &st), HXQ_OK);
    for (k = 0; k < 10; k++)
        HXREQUIRE_EQ_INT(st.append(st.ctx, blob, sizeof blob, NULL), 0);
    HXCHECK(c.calls >= 2);
    st.close(st.ctx);
    HXCHECK_EQ_INT(c.live, 0);
    HXCHECK_EQ_UINT(c.bytes, 0);
}

HXTEST(ram_failed_growth_keeps_contents)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, 2); /* the context + one buffer */
    hxq_storage st;
    static uint8_t big[4096];
    uint8_t b[4];
    uint64_t off;
    HXREQUIRE_EQ_INT(hxq_storage_ram(&a, &st), HXQ_OK);
    HXREQUIRE_EQ_INT(st.append(st.ctx, "abcd", 4, NULL), 0);
    HXCHECK(st.append(st.ctx, big, sizeof big, &off) != 0);
    HXCHECK_EQ_UINT(size_of(&st), 4);
    HXREQUIRE_EQ_INT(st.read(st.ctx, 0, b, 4), 0);
    HXCHECK_EQ_MEM(b, "abcd", 4);
    HXCHECK_EQ_INT(st.append(st.ctx, "e", 1, &off), 0); /* fits, no growth */
    HXCHECK_EQ_UINT(off, 4);
    st.close(st.ctx);
    HXCHECK_EQ_INT(c.live, 0);
}

HXTEST(ram_open_failures)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, 0);
    hxq_storage st;
    HXCHECK_EQ_INT(hxq_storage_ram(&a, &st), HXQ_E_NOMEM);
    HXCHECK_EQ_INT(hxq_storage_ram(NULL, NULL), HXQ_E_INVALID);
    a.free = NULL;
    HXCHECK_EQ_INT(hxq_storage_ram(&a, &st), HXQ_E_INVALID);
    HXCHECK_EQ_INT(c.live, 0);
}

/* ---- file ------------------------------------------------------------------ */

HXTEST(file_persists_across_reopen)
{
    const char *p = test_path("persist.db");
    hxq_storage st;
    uint8_t b[10];
    uint64_t off;

    HXREQUIRE_EQ_INT(hxq_storage_file(p, HXQ_OPEN_CREATE, NULL, &st), HXQ_OK);
    HXREQUIRE_EQ_INT(st.append(st.ctx, "0123456789", 10, NULL), 0);
    HXCHECK_EQ_INT(st.sync(st.ctx), 0);
    st.close(st.ctx);

    HXREQUIRE_EQ_INT(hxq_storage_file(p, 0, NULL, &st), HXQ_OK);
    HXCHECK_EQ_UINT(size_of(&st), 10);
    HXREQUIRE_EQ_INT(st.read(st.ctx, 0, b, 10), 0);
    HXCHECK_EQ_MEM(b, "0123456789", 10);
    HXCHECK_EQ_INT(st.append(st.ctx, "ab", 2, &off), 0); /* appends at the end */
    HXCHECK_EQ_UINT(off, 10);
    HXCHECK_EQ_INT(st.truncate(st.ctx, 11), 0);
    st.close(st.ctx);

    HXREQUIRE_EQ_INT(hxq_storage_file(p, HXQ_OPEN_CREATE, NULL, &st), HXQ_OK);
    HXCHECK_EQ_UINT(size_of(&st), 11); /* CREATE opens an existing file as is */
    HXREQUIRE_EQ_INT(st.read(st.ctx, 9, b, 2), 0);
    HXCHECK_EQ_MEM(b, "9a", 2);
    st.close(st.ctx);
}

HXTEST(file_missing)
{
    hxq_storage st;
    const char *p = test_path("missing.db");
    HXCHECK_EQ_INT(hxq_storage_file(p, 0, NULL, &st), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(hxq_storage_file(p, HXQ_OPEN_READONLY, NULL, &st), HXQ_NOT_FOUND);
    p = test_path("no-such-dir/x.db");
    HXCHECK_EQ_INT(hxq_storage_file(p, HXQ_OPEN_CREATE, NULL, &st), HXQ_NOT_FOUND);
}

HXTEST(file_readonly)
{
    const char *p = test_path("ro.db");
    hxq_storage st;
    uint8_t b[3];

    HXREQUIRE_EQ_INT(hxq_storage_file(p, HXQ_OPEN_CREATE, NULL, &st), HXQ_OK);
    HXREQUIRE_EQ_INT(st.append(st.ctx, "abc", 3, NULL), 0);
    st.close(st.ctx);

    HXREQUIRE_EQ_INT(hxq_storage_file(p, HXQ_OPEN_READONLY, NULL, &st), HXQ_OK);
    HXREQUIRE_EQ_INT(st.read(st.ctx, 0, b, 3), 0);
    HXCHECK_EQ_MEM(b, "abc", 3);
    HXCHECK(st.append(st.ctx, "d", 1, NULL) != 0);
    HXCHECK(st.truncate(st.ctx, 0) != 0);
    HXCHECK_EQ_INT(st.sync(st.ctx), 0);
    HXCHECK_EQ_UINT(size_of(&st), 3);
    st.close(st.ctx);
}

HXTEST(file_bad_arguments)
{
    hxq_storage st;
    const char *p = test_path("args.db");
    HXCHECK_EQ_INT(hxq_storage_file(NULL, HXQ_OPEN_CREATE, NULL, &st), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_storage_file("", HXQ_OPEN_CREATE, NULL, &st), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_storage_file(p, HXQ_OPEN_CREATE, NULL, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_storage_file(p, HXQ_OPEN_CREATE | HXQ_OPEN_READONLY, NULL, &st),
                   HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_storage_file(p, HXQ_OPEN_RAM, NULL, &st), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_storage_file(p, HXQ_OPEN_SYNC_WRITES, NULL, &st), HXQ_E_INVALID);
}

HXTEST(file_utf8_path)
{
    const char *p = test_path("d\xC3\xA9j\xC3\xA0-\xE2\x9C\x93.db"); /* déjà-✓ */
    hxq_storage st;
    uint8_t b[2];
    HXREQUIRE_EQ_INT(hxq_storage_file(p, HXQ_OPEN_CREATE, NULL, &st), HXQ_OK);
    HXREQUIRE_EQ_INT(st.append(st.ctx, "ok", 2, NULL), 0);
    st.close(st.ctx);
    HXREQUIRE_EQ_INT(hxq_storage_file(p, 0, NULL, &st), HXQ_OK);
    HXREQUIRE_EQ_INT(st.read(st.ctx, 0, b, 2), 0);
    HXCHECK_EQ_MEM(b, "ok", 2);
    st.close(st.ctx);
}

HXTEST(file_allocation_failure)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, 0);
    hxq_storage st;
    HXCHECK_EQ_INT(hxq_storage_file(test_path("nomem.db"), HXQ_OPEN_CREATE, &a, &st),
                   HXQ_E_NOMEM);
    HXCHECK_EQ_INT(c.live, 0);

    a = counting_allocator(&c, -1);
    HXREQUIRE_EQ_INT(hxq_storage_file(test_path("mem.db"), HXQ_OPEN_CREATE, &a, &st),
                     HXQ_OK);
    st.close(st.ctx);
    HXCHECK_EQ_INT(c.live, 0);
}

/* ---- locking ---------------------------------------------------------------- */

HXTEST(file_lock_one_writer_or_many_readers)
{
    const char *p = test_path("lock.db");
    counting c;
    hxq_allocator a = counting_allocator(&c, -1);
    hxq_storage w, w2, r1, r2;

    if (!LOCKS_PER_OPEN) {
        hxtests_note("locks here are per process: see the fork test");
        return;
    }
    HXREQUIRE_EQ_INT(hxq_storage_file(p, HXQ_OPEN_CREATE, &a, &w), HXQ_OK);
    HXCHECK_EQ_INT(hxq_storage_file(p, 0, &a, &w2), HXQ_E_LOCKED);
    HXCHECK_EQ_INT(hxq_storage_file(p, HXQ_OPEN_CREATE, &a, &w2), HXQ_E_LOCKED);
    HXCHECK_EQ_INT(hxq_storage_file(p, HXQ_OPEN_READONLY, &a, &r1), HXQ_E_LOCKED);
    HXCHECK_EQ_INT(c.live, 2); /* the writer's own two: refused opens kept nothing */

    /* The writer can still write, and readers wait for its close. */
    HXCHECK_EQ_INT(w.append(w.ctx, "data", 4, NULL), 0);
    w.close(w.ctx);

    HXREQUIRE_EQ_INT(hxq_storage_file(p, HXQ_OPEN_READONLY, &a, &r1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_storage_file(p, HXQ_OPEN_READONLY, &a, &r2), HXQ_OK);
    HXCHECK_EQ_INT(hxq_storage_file(p, 0, &a, &w), HXQ_E_LOCKED);
    r1.close(r1.ctx);
    HXCHECK_EQ_INT(hxq_storage_file(p, 0, &a, &w), HXQ_E_LOCKED); /* r2 still */
    r2.close(r2.ctx);
    HXREQUIRE_EQ_INT(hxq_storage_file(p, 0, &a, &w), HXQ_OK);

    /* HXQ_OPEN_NOLOCK neither takes nor checks one. */
    HXREQUIRE_EQ_INT(hxq_storage_file(p, HXQ_OPEN_NOLOCK, &a, &w2), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_storage_file(p, HXQ_OPEN_READONLY | HXQ_OPEN_NOLOCK, &a,
                                      &r1), HXQ_OK);
    r1.close(r1.ctx);
    w2.close(w2.ctx);
    w.close(w.ctx);
    HXCHECK_EQ_INT(c.live, 0);
}

#ifndef _WIN32
/* Run hxq_storage_file(p, flags) in a child process: its status. */
static int open_in_child(const char *p, uint32_t flags)
{
    int st = 0;
    pid_t pid = fork();
    if (pid == 0) {
        hxq_storage s;
        hxq_status r = hxq_storage_file(p, flags, NULL, &s);
        if (r == HXQ_OK)
            s.close(s.ctx);
        _exit((int)r);
    }
    HXREQUIRE(pid > 0);
    HXREQUIRE(waitpid(pid, &st, 0) == pid);
    HXREQUIRE(WIFEXITED(st));
    return WEXITSTATUS(st);
}

HXTEST(file_lock_keeps_other_processes_out)
{
    const char *p = test_path("lockproc.db");
    hxq_storage w, r;

    HXREQUIRE_EQ_INT(hxq_storage_file(p, HXQ_OPEN_CREATE, NULL, &w), HXQ_OK);
    HXCHECK_EQ_INT(open_in_child(p, 0), HXQ_E_LOCKED);
    HXCHECK_EQ_INT(open_in_child(p, HXQ_OPEN_READONLY), HXQ_E_LOCKED);
    HXCHECK_EQ_INT(open_in_child(p, HXQ_OPEN_NOLOCK), HXQ_OK);
    w.close(w.ctx);
    HXCHECK_EQ_INT(open_in_child(p, 0), HXQ_OK); /* closing let it go */

    HXREQUIRE_EQ_INT(hxq_storage_file(p, HXQ_OPEN_READONLY, NULL, &r), HXQ_OK);
    HXCHECK_EQ_INT(open_in_child(p, HXQ_OPEN_READONLY), HXQ_OK);
    HXCHECK_EQ_INT(open_in_child(p, 0), HXQ_E_LOCKED);
    r.close(r.ctx);
}

HXTEST(a_dead_process_lets_its_lock_go)
{
    const char *p = test_path("lockdead.db");
    hxq_storage w;
    int st = 0;
    pid_t pid;
    HXREQUIRE_EQ_INT(hxq_storage_file(p, HXQ_OPEN_CREATE, NULL, &w), HXQ_OK);
    w.close(w.ctx);
    pid = fork();
    if (pid == 0) { /* lock it, then die without closing */
        hxq_storage s;
        if (hxq_storage_file(p, 0, NULL, &s) != HXQ_OK)
            _exit(1);
        _exit(0);
    }
    HXREQUIRE(pid > 0);
    HXREQUIRE(waitpid(pid, &st, 0) == pid);
    HXREQUIRE(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    HXREQUIRE_EQ_INT(hxq_storage_file(p, 0, NULL, &w), HXQ_OK);
    w.close(w.ctx);
}
#endif

HXTESTS_MAIN()
