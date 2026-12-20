/*
 * core: status names, options, and the allocator hooks.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxq_internal.h"

#include <stdlib.h>
#include <string.h>

/* ---- a counting allocator that can be told to fail --------------------- */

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

/* ---- status ------------------------------------------------------------ */

HXTEST(status_names)
{
    int s, t;
    HXCHECK_EQ_STR(hxq_status_str(HXQ_OK), "ok");
    HXCHECK_EQ_STR(hxq_status_str(HXQ_NOT_FOUND), "not found");
    HXCHECK_EQ_STR(hxq_status_str((hxq_status)HXQ_STATUS_COUNT_), "unknown status");
    HXCHECK_EQ_STR(hxq_status_str((hxq_status)-1), "unknown status");

    /* every status has its own name */
    for (s = 0; s < HXQ_STATUS_COUNT_; s++) {
        HXCHECK(hxq_status_str((hxq_status)s) != NULL);
        HXCHECK(strcmp(hxq_status_str((hxq_status)s), "unknown status") != 0);
        for (t = 0; t < s; t++)
            HXCHECK(strcmp(hxq_status_str((hxq_status)s),
                           hxq_status_str((hxq_status)t)) != 0);
    }
}

/* ---- options ----------------------------------------------------------- */

HXTEST(options_defaults)
{
    hxq_options o, r;
    memset(&o, 0xAB, sizeof o);
    hxq_options_init(&o);
    HXCHECK(o.alloc == NULL);
    HXCHECK(o.storage == NULL);
    HXCHECK_EQ_UINT(o.flags, 0);
    HXCHECK_EQ_UINT(o.max_key_len, 0);

    HXREQUIRE_EQ_INT(hxq_options_resolve(&o, &r), HXQ_OK);
    HXCHECK_EQ_UINT(r.max_key_len, HXQ_DEFAULT_MAX_KEY);
    HXCHECK_EQ_UINT(r.max_value_len, HXQ_DEFAULT_MAX_VALUE);

    hxq_options_init(NULL); /* harmless */
    HXCHECK_EQ_INT(hxq_options_resolve(NULL, &r), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_options_resolve(&o, NULL), HXQ_E_INVALID);
}

HXTEST(options_limits)
{
    hxq_options o, r;
    hxq_options_init(&o);

    o.max_key_len = HXQ_MAX_KEY_CAP;
    o.max_value_len = HXQ_MAX_VALUE_CAP;
    HXREQUIRE_EQ_INT(hxq_options_resolve(&o, &r), HXQ_OK);
    HXCHECK_EQ_UINT(r.max_key_len, HXQ_MAX_KEY_CAP);
    HXCHECK_EQ_UINT(r.max_value_len, HXQ_MAX_VALUE_CAP);

    o.max_key_len = HXQ_MAX_KEY_CAP + 1;
    HXCHECK_EQ_INT(hxq_options_resolve(&o, &r), HXQ_E_INVALID);
    o.max_key_len = 16;
    o.max_value_len = HXQ_MAX_VALUE_CAP + 1;
    HXCHECK_EQ_INT(hxq_options_resolve(&o, &r), HXQ_E_INVALID);
}

HXTEST(options_flags)
{
    hxq_options o, r;
    hxq_storage st;
    memset(&st, 0, sizeof st);
    hxq_options_init(&o);

    o.flags = HXQ_OPEN_CREATE | HXQ_OPEN_RAM;
    HXCHECK_EQ_INT(hxq_options_resolve(&o, &r), HXQ_OK);
    o.flags = HXQ_OPEN_RAM | HXQ_OPEN_READONLY;
    HXCHECK_EQ_INT(hxq_options_resolve(&o, &r), HXQ_E_INVALID);
    o.flags = HXQ_OPEN_RAM;
    o.storage = &st;
    HXCHECK_EQ_INT(hxq_options_resolve(&o, &r), HXQ_E_INVALID);
    o.storage = NULL;
    o.flags = 0x80u; /* unknown */
    HXCHECK_EQ_INT(hxq_options_resolve(&o, &r), HXQ_E_INVALID);
}

/* ---- memory ------------------------------------------------------------ */

HXTEST(mem_default_allocator)
{
    hxq_mem m;
    unsigned char *p;
    HXREQUIRE_EQ_INT(hxq__mem_init(&m, NULL), HXQ_OK);
    p = (unsigned char *)hxq__alloc(&m, 16);
    HXREQUIRE(p != NULL);
    memset(p, 7, 16);
    p = (unsigned char *)hxq__realloc(&m, p, 16, 64);
    HXREQUIRE(p != NULL);
    HXCHECK_EQ_INT(p[15], 7);
    hxq__free(&m, p, 64);
    hxq__free(&m, NULL, 0); /* harmless */
}

HXTEST(mem_hooks_route_everything)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, -1);
    hxq_mem m;
    void *p, *q;

    HXREQUIRE_EQ_INT(hxq__mem_init(&m, &a), HXQ_OK);
    p = hxq__alloc(&m, 10);
    q = hxq__alloc_array(&m, 4, 8);
    HXREQUIRE(p && q);
    HXCHECK_EQ_INT(c.live, 2);
    HXCHECK_EQ_UINT(c.bytes, 42);

    p = hxq__realloc(&m, p, 10, 100);
    HXREQUIRE(p != NULL);
    HXCHECK_EQ_UINT(c.bytes, 132);

    hxq__free(&m, p, 100);
    hxq__free(&m, q, 32);
    HXCHECK_EQ_INT(c.live, 0);
    HXCHECK_EQ_UINT(c.bytes, 0);
    HXCHECK_EQ_INT(c.calls, 3);
}

HXTEST(mem_rejects_incomplete_allocator)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, -1);
    hxq_mem m;
    a.realloc = NULL;
    HXCHECK_EQ_INT(hxq__mem_init(&m, &a), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__mem_init(NULL, NULL), HXQ_E_INVALID);
}

HXTEST(mem_zero_and_overflow_never_reach_allocator)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, -1);
    hxq_mem m;
    HXREQUIRE_EQ_INT(hxq__mem_init(&m, &a), HXQ_OK);

    HXCHECK(hxq__alloc(&m, 0) == NULL);
    HXCHECK(hxq__alloc_array(&m, 0, 8) == NULL);
    HXCHECK(hxq__alloc_array(&m, 8, 0) == NULL);
    HXCHECK(hxq__alloc_array(&m, (size_t)-1 / 2 + 1, 2) == NULL);
    HXCHECK(hxq__alloc_array(&m, (size_t)-1, (size_t)-1) == NULL);
    HXCHECK_EQ_INT(c.calls, 0);
}

HXTEST(mem_failed_realloc_keeps_block)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, 1); /* first call works */
    hxq_mem m;
    unsigned char *p, *q;
    HXREQUIRE_EQ_INT(hxq__mem_init(&m, &a), HXQ_OK);

    p = (unsigned char *)hxq__alloc(&m, 8);
    HXREQUIRE(p != NULL);
    memset(p, 0x5A, 8);
    q = (unsigned char *)hxq__realloc(&m, p, 8, 1024);
    HXCHECK(q == NULL);
    HXCHECK_EQ_INT(p[7], 0x5A); /* still ours, still intact */
    HXCHECK(hxq__alloc(&m, 1) == NULL);
    hxq__free(&m, p, 8);
    HXCHECK_EQ_INT(c.live, 0);
}

HXTESTS_MAIN()
