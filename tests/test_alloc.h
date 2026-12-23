/*
 * test_alloc.h - a counting allocator that can be told to fail, for tests.
 * Include after hxql.h (or hxq_internal.h). Header-only: static functions.
 *
 * Every alloc and realloc call is numbered from 0 (c->calls). With
 * fail_after = N, call N fails, and so does every later one, unless
 * fail_once is set: then only call N fails, and later calls work, which
 * checks that a NOMEM leaves things usable. While `paused`, calls are not
 * numbered and never fail, so a test can inspect state without moving the
 * failure point.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQ_TEST_ALLOC_H
#define HXQ_TEST_ALLOC_H

#include <stdlib.h>
#include <string.h>

typedef struct
{
    long calls;      /* alloc + realloc calls numbered so far */
    long failures;   /* calls that were made to fail */
    long live;       /* blocks outstanding */
    size_t bytes;    /* bytes outstanding, by the sizes hxql passes */
    size_t peak;     /* the most bytes outstanding (a test may reset it) */
    long fail_after; /* < 0: never; otherwise the first call to fail */
    int fail_once;   /* only call fail_after fails */
    int paused;      /* not numbered, never fails */
} counting;

static int c_fails(counting *c)
{
    long n;
    if (c->paused)
        return 0;
    n = c->calls++;
    if (c->fail_after < 0 || n < c->fail_after ||
        (c->fail_once && n != c->fail_after))
        return 0;
    c->failures++;
    return 1;
}

static void *c_alloc(void *user, size_t size)
{
    counting *c = (counting *)user;
    void *p;
    if (c_fails(c))
        return NULL;
    p = malloc(size);
    if (p) {
        c->live++;
        c->bytes += size;
        if (c->bytes > c->peak)
            c->peak = c->bytes;
    }
    return p;
}

static void *c_realloc(void *user, void *p, size_t old_size, size_t new_size)
{
    counting *c = (counting *)user;
    void *q;
    if (c_fails(c))
        return NULL;
    q = realloc(p, new_size);
    if (q) {
        c->bytes = c->bytes - old_size + new_size;
        if (c->bytes > c->peak)
            c->peak = c->bytes;
    }
    return q;
}

static void c_free(void *user, void *p, size_t size)
{
    counting *c = (counting *)user;
    c->live--;
    c->bytes -= size;
    free(p);
}

static hxq_allocator counting_allocator(counting *c, long fail_after)
{
    hxq_allocator a;
    memset(c, 0, sizeof *c);
    c->fail_after = fail_after;
    a.alloc = c_alloc;
    a.realloc = c_realloc;
    a.free = c_free;
    a.user = c;
    return a;
}

#endif /* HXQ_TEST_ALLOC_H */
