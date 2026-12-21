/*
 * flash_sim.h - a simulated NOR flash for tests, as an hxq_flash.
 * Header-only: static functions. Include after hxql.h.
 *
 * Erase sets a block to FF and counts it. Program clears bits only (AND),
 * and counts a violation if any byte it touches was not erased (FF): each
 * byte is programmed once between erases. A power cut at the program or
 * erase numbered `cut_at` (counting both, from 0) leaves that operation's
 * bytes anywhere between their old and new states (bits cleared at random
 * for a program, set at random for an erase); from then on every call
 * fails until flash_revive (the reboot). `fail_at` makes one operation
 * fail cleanly instead (nothing changed).
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQ_TEST_FLASH_SIM_H
#define HXQ_TEST_FLASH_SIM_H

#include <stdlib.h>
#include <string.h>

typedef struct
{
    uint8_t *mem;
    uint32_t block_size, block_count;
    uint32_t *erases;     /* per block */
    long ops;             /* programs and erases so far */
    long cut_at, fail_at; /* -1: never */
    int dead;             /* the power is gone */
    long violations;      /* programs over bytes that were not erased */
    uint32_t rng;
} flash_sim;

static uint32_t fs_rnd(flash_sim *f)
{
    f->rng ^= f->rng << 13;
    f->rng ^= f->rng >> 17;
    f->rng ^= f->rng << 5;
    return f->rng;
}

static int fs_read(void *ctx, uint64_t addr, void *buf, size_t n)
{
    flash_sim *f = (flash_sim *)ctx;
    uint64_t total = (uint64_t)f->block_size * f->block_count;
    if (f->dead || addr > total || n > total - addr)
        return -1;
    memcpy(buf, f->mem + addr, n);
    return 0;
}

/* The operation about to happen: 1 if it is cut (the power goes), -1 if
 * it fails cleanly, 0 to go ahead. */
static int fs_op(flash_sim *f)
{
    long op;
    if (f->dead)
        return -1;
    op = f->ops++;
    if (op == f->cut_at) {
        f->dead = 1;
        return 1;
    }
    return op == f->fail_at ? -1 : 0;
}

static int fs_program(void *ctx, uint64_t addr, const void *buf, size_t n)
{
    flash_sim *f = (flash_sim *)ctx;
    const uint8_t *b = (const uint8_t *)buf;
    uint64_t total = (uint64_t)f->block_size * f->block_count;
    size_t i;
    int r;
    if (addr > total || n > total - addr)
        return -1;
    r = fs_op(f);
    if (r < 0)
        return -1;
    for (i = 0; i < n; i++) {
        uint8_t *m = f->mem + addr + i;
        if (*m != 0xFF && b[i] != 0xFF)
            f->violations++;
        if (r == 1) /* cut: some of the bits it would clear */
            *m &= (uint8_t)(b[i] | (uint8_t)fs_rnd(f));
        else
            *m &= b[i];
    }
    return r == 1 ? -1 : 0;
}

static int fs_erase(void *ctx, uint32_t block)
{
    flash_sim *f = (flash_sim *)ctx;
    uint8_t *m;
    uint32_t i;
    int r;
    if (block >= f->block_count)
        return -1;
    r = fs_op(f);
    if (r < 0)
        return -1;
    m = f->mem + (uint64_t)block * f->block_size;
    if (r == 1) { /* cut: some bits set */
        for (i = 0; i < f->block_size; i++)
            m[i] |= (uint8_t)fs_rnd(f);
        return -1;
    }
    memset(m, 0xFF, f->block_size);
    f->erases[block]++;
    return 0;
}

/* A flash of blocks blocks, as shipped: every byte FF. */
static void flash_init(flash_sim *f, uint32_t block_size, uint32_t blocks)
{
    memset(f, 0, sizeof *f);
    f->block_size = block_size;
    f->block_count = blocks;
    f->mem = (uint8_t *)malloc((size_t)block_size * blocks);
    f->erases = (uint32_t *)calloc(blocks, sizeof *f->erases);
    if (f->mem)
        memset(f->mem, 0xFF, (size_t)block_size * blocks);
    f->cut_at = f->fail_at = -1;
    f->rng = 0x2545F491u;
}

static void flash_free(flash_sim *f)
{
    free(f->mem);
    free(f->erases);
    f->mem = NULL;
    f->erases = NULL;
}

/* After a power cut: on again. */
#define flash_revive(f) ((f)->dead = 0, (f)->cut_at = -1)

static hxq_flash flash_ops(flash_sim *f)
{
    hxq_flash h;
    h.read = fs_read;
    h.program = fs_program;
    h.erase = fs_erase;
    h.block_size = f->block_size;
    h.block_count = f->block_count;
    h.ctx = f;
    return h;
}

#endif /* HXQ_TEST_FLASH_SIM_H */
