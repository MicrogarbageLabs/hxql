/*
 * test_alloc.h - a counting allocator that can be told to fail, for tests.
 * Include after hxql.h (or hxq_internal.h). Header-only: static functions.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQ_TEST_ALLOC_H
#define HXQ_TEST_ALLOC_H

#include <stdlib.h>
#include <string.h>

typedef struct
{
    long calls;      /* alloc + realloc calls that reached it */
    long live;       /* blocks outstanding */
    size_t bytes;    /* bytes outstanding, by the sizes hxql passes */
    long fail_after; /* < 0: never; otherwise fail once calls reaches it */
} counting;

static void *c_alloc(void *user, size_t size)
{
    counting *c = (counting *)user;
    if (c->fail_after >= 0 && c->calls++ >= c->fail_after)
        return NULL;
    if (c->fail_after < 0)
        c->calls++;
    c->live++;
    c->bytes += size;
    return malloc(size);
}

static void *c_realloc(void *user, void *p, size_t old_size, size_t new_size)
{
    counting *c = (counting *)user;
    void *q;
    if (c->fail_after >= 0 && c->calls++ >= c->fail_after)
        return NULL;
    if (c->fail_after < 0)
        c->calls++;
    q = realloc(p, new_size);
    if (q)
        c->bytes = c->bytes - old_size + new_size;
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
