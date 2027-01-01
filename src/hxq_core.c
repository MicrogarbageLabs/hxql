/*
 * hxq_core.c - options, status names, allocator hooks.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_internal.h"

#include <stdlib.h> /* the default allocator only */
#include <string.h>

uint32_t hxq_version(void)
{
    return HXQ_VERSION;
}

/* Are all of a struct's reserved fields 0? */
int hxq__reserved_ok(const uint64_t *r, size_t n)
{
    while (n--)
        if (r[n])
            return 0;
    return 1;
}

/* ---- status ------------------------------------------------------------ */

static const char *const status_names[HXQ__STATUS_COUNT] = {
    "ok",
    "not found",
    "invalid argument",
    "out of memory",
    "i/o error",
    "corrupt data",
    "too large",
    "unsupported format version",
    "read-only",
    "busy (iterator open)",
    "locked (open elsewhere)",
    "syntax error",
    "stale position (the log was compacted)",
    "exists (a unique index has that value)",
    "wrong key (or a key missing, or given for a database not encrypted)",
    "wrong type (an update cannot change a document of this shape)",
};

const char *hxq_status_str(hxq_status s)
{
    if ((unsigned)s >= (unsigned)HXQ__STATUS_COUNT)
        return "unknown status";
    return status_names[s];
}

/* ---- options ----------------------------------------------------------- */

void hxq_options_init(hxq_options *o)
{
    if (o)
        memset(o, 0, sizeof *o);
}

hxq_status hxq_options_resolve(const hxq_options *in, hxq_options *out)
{
    hxq_options r;

    if (!in || !out)
        return HXQ_E_INVALID;
    r = *in;

    if (r.flags & ~(HXQ_OPEN_CREATE | HXQ_OPEN_READONLY | HXQ_OPEN_RAM |
                    HXQ_OPEN_SYNC_WRITES | HXQ_OPEN_NOLOCK | HXQ_OPEN_SHARED |
                    HXQ_OPEN_CHECK_ALL | HXQ_OPEN_ORDERED | HXQ_OPEN_SAVE_INDEXES |
                    HXQ_OPEN_COMPOUND_INDEXES))
        return HXQ_E_INVALID;
    if (!hxq__reserved_ok(r.reserved, sizeof r.reserved / sizeof *r.reserved) ||
        (r.crypto && !hxq__reserved_ok(r.crypto->reserved,
                                       sizeof r.crypto->reserved / sizeof *r.crypto->reserved)))
        return HXQ_E_INVALID;
    if (r.flags & HXQ_OPEN_SHARED) {
        if (r.flags & HXQ_OPEN_CREATE)
            return HXQ_E_INVALID;
        r.flags |= HXQ_OPEN_READONLY;
    }
    if ((r.flags & HXQ_OPEN_RAM) &&
        ((r.flags & HXQ_OPEN_READONLY) || r.storage))
        return HXQ_E_INVALID;

    if (r.format && (r.format < HXQ_FORMAT_MAJOR || r.format > HXQ_FORMAT_MAJOR_MAX ||
                     ((r.format == HXQ_FORMAT_ENCRYPTED || r.format == HXQ_FORMAT_CHAINED) &&
                      !r.crypto)))
        return HXQ_E_INVALID; /* no format, or an encrypted one without a key */

    if (r.max_key_len == 0)
        r.max_key_len = HXQ_DEFAULT_MAX_KEY;
    else if (r.max_key_len > HXQ_MAX_KEY_CAP)
        return HXQ_E_INVALID;

    if (r.max_value_len == 0)
        r.max_value_len = HXQ_DEFAULT_MAX_VALUE;
    else if (r.max_value_len > HXQ_MAX_VALUE_CAP)
        return HXQ_E_INVALID;

    *out = r;
    return HXQ_OK;
}

/* ---- memory ------------------------------------------------------------ */

static void *std_alloc(void *user, size_t size)
{
    (void)user;
    return malloc(size);
}

static void *std_realloc(void *user, void *p, size_t old_size, size_t new_size)
{
    (void)user;
    (void)old_size;
    return realloc(p, new_size);
}

static void std_free(void *user, void *p, size_t size)
{
    (void)user;
    (void)size;
    free(p);
}

hxq_status hxq__mem_init(hxq_mem *m, const hxq_allocator *a)
{
    if (!m)
        return HXQ_E_INVALID;
    if (!a) {
        m->a.alloc = std_alloc;
        m->a.realloc = std_realloc;
        m->a.free = std_free;
        m->a.user = NULL;
        return HXQ_OK;
    }
    if (!a->alloc || !a->realloc || !a->free)
        return HXQ_E_INVALID;
    m->a = *a;
    return HXQ_OK;
}

void *hxq__alloc(hxq_mem *m, size_t size)
{
    if (size == 0)
        return NULL;
    return m->a.alloc(m->a.user, size);
}

void *hxq__alloc_array(hxq_mem *m, size_t count, size_t size)
{
    if (count == 0 || size == 0 || count > (size_t)-1 / size)
        return NULL;
    return m->a.alloc(m->a.user, count * size);
}

void *hxq__realloc(hxq_mem *m, void *p, size_t old_size, size_t new_size)
{
    if (new_size == 0)
        return NULL;
    if (!p)
        return m->a.alloc(m->a.user, new_size);
    return m->a.realloc(m->a.user, p, old_size, new_size);
}

void hxq__free(hxq_mem *m, void *p, size_t size)
{
    if (p)
        m->a.free(m->a.user, p, size);
}
