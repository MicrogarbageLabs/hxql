/*
 * hxq_storage_ram.c - the RAM storage adapter: one growable buffer, grown
 * by doubling through the allocator. A failed growth leaves the buffer as
 * it was and the append fails.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_internal.h"

#include <string.h>

typedef struct ram
{
    hxq_mem mem;
    uint8_t *buf;
    size_t size, cap;
} ram;

#define RAM_MIN_CAP 256

static int ram_read(void *ctx, uint64_t at, void *buf, size_t n)
{
    ram *r = (ram *)ctx;
    if (at > r->size || n > r->size - (size_t)at)
        return -1;
    if (n)
        memcpy(buf, r->buf + (size_t)at, n);
    return 0;
}

static int ram_append(void *ctx, const void *buf, size_t n, uint64_t *offset)
{
    ram *r = (ram *)ctx;
    if (n > (size_t)-1 - r->size)
        return -1;
    if (r->size + n > r->cap) {
        size_t cap = r->cap ? r->cap : RAM_MIN_CAP;
        uint8_t *nb;
        while (cap < r->size + n)
            cap = cap > (size_t)-1 / 2 ? r->size + n : cap * 2;
        nb = (uint8_t *)hxq__realloc(&r->mem, r->buf, r->cap, cap);
        if (!nb)
            return HXQ_E_NOMEM;
        r->buf = nb;
        r->cap = cap;
    }
    if (n)
        memcpy(r->buf + r->size, buf, n);
    if (offset)
        *offset = r->size;
    r->size += n;
    return 0;
}

static int ram_size(void *ctx, uint64_t *size)
{
    *size = ((ram *)ctx)->size;
    return 0;
}

static int ram_sync(void *ctx)
{
    (void)ctx;
    return 0;
}

static int ram_truncate(void *ctx, uint64_t size)
{
    ram *r = (ram *)ctx;
    if (size > r->size)
        return -1;
    r->size = (size_t)size;
    return 0;
}

static void ram_close(void *ctx)
{
    ram *r = (ram *)ctx;
    hxq_mem mem = r->mem;
    hxq__free(&mem, r->buf, r->cap);
    hxq__free(&mem, r, sizeof *r);
}

hxq_status hxq_storage_ram(const hxq_allocator *alloc, hxq_storage *out)
{
    hxq_mem mem;
    ram *r;
    hxq_status s;

    if (!out)
        return HXQ_E_INVALID;
    s = hxq__mem_init(&mem, alloc);
    if (s != HXQ_OK)
        return s;
    r = (ram *)hxq__alloc(&mem, sizeof *r);
    if (!r)
        return HXQ_E_NOMEM;
    memset(r, 0, sizeof *r);
    r->mem = mem;

    out->read = ram_read;
    out->append = ram_append;
    out->size = ram_size;
    out->sync = ram_sync;
    out->truncate = ram_truncate;
    out->close = ram_close;
    out->ctx = r;
    return HXQ_OK;
}
