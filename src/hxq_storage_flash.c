/*
 * hxq_storage_flash.c - an hxq_storage on raw NOR-style flash (hxq_flash).
 *
 * The flash is two banks, its first and second halves; one holds the
 * database, and a compaction writes the other. In a bank, the storage's
 * bytes are cut into logical blocks of D = block_size - 32 bytes, each held
 * in one physical erase block after a 32-byte header:
 *
 *     0  "HXQF"           4  version 2 (u16)   6  0 (u16)
 *     8  logical block (u32)                    12 the bank's generation (u32)
 *     16 sequence (u64)   24 CRC32C of 0..23   28 commit word (u32)
 *
 * A bank's generation is one more than the bank it was compacted from.
 * Its commit word, in logical block 0's header, stays FF FF FF FF until
 * the bank's first sync and is then programmed to 0; a header written
 * later for logical block 0 carries it programmed. A mount takes the
 * committed bank with the higher generation, and reads only that
 * generation's blocks in it. A compaction cut short never committed its
 * bank, so the old one stays current.
 *
 * A mount reads every header, takes for each logical block the copy with
 * the highest sequence, and keeps logical block L + 1 only while its
 * sequence is above L's. So a block rewritten with a new sequence drops
 * every later one. The size is the last block's data up to its last byte
 * that is not FF (hxql's synced data never ends with one).
 *
 * Appends program in place: a new block gets its header first. A cut back
 * (truncate) that leaves programmed bytes past the cut copies the block's
 * part before it to a fresh block, data first and header last, so a power
 * cut before the header leaves the old block in force. Blocks are taken
 * round robin after the last one taken; a block not known to be erased is
 * read whole and erased if it is not. One free block is kept for copies.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_internal.h"

#include <string.h>

#define HDR 32
#define VERSION 2
#define CHUNK 256

enum { B_FREE, B_ERASED, B_USED }; /* free: maybe not erased */

typedef struct flash
{
    hxq_mem mem;
    hxq_flash f;
    uint32_t B, D, N;  /* block size, data per block, blocks in the bank */
    uint32_t first;    /* the bank's first block */
    uint32_t gen;      /* its generation */
    uint32_t max_gen;  /* the highest generation seen in either bank */
    int committed;     /* its commit word is programmed */
    uint32_t *map;     /* logical block -> physical, nmap of them */
    uint32_t nmap;
    uint8_t *state;    /* B_* per physical block */
    uint32_t nfree;    /* blocks not B_USED */
    uint64_t seq;      /* the highest sequence seen or given */
    uint64_t size;
    uint32_t last;     /* the last block taken */
    int dirty;         /* a failed program may have left bytes past size */
    uint8_t buf[CHUNK];
} flash;

static const uint8_t magic[4] = { 'H', 'X', 'Q', 'F' };

/* Where bank block p starts. */
static uint64_t base(const flash *fl, uint32_t p)
{
    return ((uint64_t)fl->first + p) * fl->B;
}

static int fl_read(flash *fl, uint64_t addr, void *buf, size_t n)
{
    return n && fl->f.read(fl->f.ctx, addr, buf, n) != 0 ? -1 : 0;
}

static int fl_program(flash *fl, uint64_t addr, const void *buf, size_t n)
{
    return n && fl->f.program(fl->f.ctx, addr, buf, n) != 0 ? -1 : 0;
}

/* A header for logical block `logical` of this bank; logical block 0's
 * carries the commit word programmed once the bank is committed. */
static void header_encode(const flash *fl, uint8_t h[HDR], uint32_t logical,
                          uint64_t seq)
{
    memset(h, 0, HDR);
    memcpy(h, magic, sizeof magic);
    hxq__put_u16(h + 4, VERSION);
    hxq__put_u32(h + 8, logical);
    hxq__put_u32(h + 12, fl->gen);
    hxq__put_u64(h + 16, seq);
    hxq__put_u32(h + 24, hxq__crc32c(0, h, 24));
    memset(h + 28, logical == 0 && fl->committed ? 0x00 : 0xFF, 4);
}

typedef struct hinfo
{
    uint32_t logical, gen;
    uint64_t seq;
    int committed; /* the commit word is not all FF (programmed, maybe cut) */
} hinfo;

static int header_ok(const uint8_t h[HDR], hinfo *i)
{
    if (memcmp(h, magic, sizeof magic) != 0 || hxq__get_u16(h + 4) != VERSION ||
        hxq__get_u32(h + 24) != hxq__crc32c(0, h, 24))
        return 0;
    i->logical = hxq__get_u32(h + 8);
    i->gen = hxq__get_u32(h + 12);
    i->seq = hxq__get_u64(h + 16);
    i->committed = hxq__get_u32(h + 28) != 0xFFFFFFFFu;
    return 1;
}

/* Are [addr, addr + n) all FF? -1 if a read fails. */
static int erased(flash *fl, uint64_t addr, uint64_t n)
{
    while (n) {
        size_t k = n < CHUNK ? (size_t)n : CHUNK, i;
        if (fl_read(fl, addr, fl->buf, k) != 0)
            return -1;
        for (i = 0; i < k; i++)
            if (fl->buf[i] != 0xFF)
                return 0;
        addr += k;
        n -= k;
    }
    return 1;
}

/*
 * A free block, erased, round robin after the last one taken. Unless it
 * is for a copy, one more must stay free (for the next copy). The block
 * is marked used: the caller programs its header next.
 */
static int take_block(flash *fl, int for_copy, uint32_t *out)
{
    uint32_t i;
    if (fl->nfree < (for_copy ? 1u : 2u))
        return -1; /* full */
    for (i = 1; i <= fl->N; i++) {
        uint32_t p = (fl->last + i) % fl->N;
        int e;
        if (fl->state[p] == B_USED)
            continue;
        if (fl->state[p] == B_FREE) {
            e = erased(fl, base(fl, p), fl->B);
            if (e < 0)
                return -1;
            if (!e && fl->f.erase(fl->f.ctx, fl->first + p) != 0)
                return -1;
        }
        fl->state[p] = B_USED;
        fl->nfree--;
        fl->last = p;
        *out = p;
        return 0;
    }
    return -1;
}

/* Give back a block no logical block uses now: free, to erase on reuse. */
static void drop_block(flash *fl, uint32_t p)
{
    if (fl->state[p] == B_USED) {
        fl->state[p] = B_FREE;
        fl->nfree++;
    }
}

/* Logical block L's new home, its header programmed (data still to come). */
static int new_block(flash *fl, uint32_t L, int for_copy, uint32_t *out)
{
    uint8_t h[HDR];
    uint32_t p;
    if (take_block(fl, for_copy, &p) != 0)
        return -1;
    header_encode(fl, h, L, ++fl->seq);
    if (fl_program(fl, base(fl, p), h, HDR) != 0) {
        drop_block(fl, p); /* half programmed: erased on reuse */
        return -1;
    }
    *out = p;
    return 0;
}

/* ---- the storage ----------------------------------------------------------- */

static int f_read(void *ctx, uint64_t at, void *buf, size_t n)
{
    flash *fl = (flash *)ctx;
    uint8_t *b = (uint8_t *)buf;
    if (at > fl->size || n > fl->size - at)
        return -1;
    while (n) {
        uint32_t L = (uint32_t)(at / fl->D), o = (uint32_t)(at % fl->D);
        size_t k = fl->D - o < n ? fl->D - o : n;
        if (fl_read(fl, base(fl, fl->map[L]) + HDR + o, b, k) != 0)
            return -1;
        b += k;
        at += k;
        n -= k;
    }
    return 0;
}

static int f_truncate(void *ctx, uint64_t size);

static int f_append(void *ctx, const void *buf, size_t n, uint64_t *offset)
{
    flash *fl = (flash *)ctx;
    const uint8_t *b = (const uint8_t *)buf;
    uint64_t at = fl->size;
    if (n > (uint64_t)fl->N * fl->D - fl->size)
        return -1; /* more than the flash holds */
    if (fl->dirty && f_truncate(ctx, fl->size) != 0)
        return -1; /* bytes a failed program left: copied away first */
    while (n) {
        uint32_t L = (uint32_t)(at / fl->D), o = (uint32_t)(at % fl->D);
        size_t k = fl->D - o < n ? fl->D - o : n;
        if (L == fl->nmap) { /* a new block */
            uint32_t p;
            if (new_block(fl, L, 0, &p) != 0)
                goto fail;
            fl->map[fl->nmap++] = p;
        }
        if (fl_program(fl, base(fl, fl->map[L]) + HDR + o, b, k) != 0)
            goto fail;
        b += k;
        at += k;
        n -= k;
    }
    if (offset)
        *offset = fl->size;
    fl->size = at;
    return 0;
fail:
    fl->dirty = 1; /* what was programmed past size is copied away next */
    return -1;
}

static int f_size(void *ctx, uint64_t *size)
{
    *size = ((flash *)ctx)->size;
    return 0;
}

/* Programs are synchronous: a sync only commits the bank, the first time
 * (for a compaction's new bank, that is at its very end). */
static int f_sync(void *ctx)
{
    flash *fl = (flash *)ctx;
    static const uint8_t zero[4] = { 0, 0, 0, 0 };
    if (fl->committed || fl->nmap == 0)
        return 0;
    if (fl_program(fl, base(fl, fl->map[0]) + 28, zero, sizeof zero) != 0)
        return -1;
    fl->committed = 1;
    return 0;
}

/*
 * Cut the storage back to `size`. When nothing was programmed past it in
 * its block and no block follows, only the size moves. Otherwise its block
 * is copied up to the cut into a fresh block (data, then header with a new
 * sequence, which drops every later block); a cut on a block boundary
 * takes an empty block instead.
 */
static int f_truncate(void *ctx, uint64_t size)
{
    flash *fl = (flash *)ctx;
    uint32_t L = (uint32_t)(size / fl->D), o = (uint32_t)(size % fl->D), p, i;
    uint64_t from, to;
    uint8_t h[HDR];
    int e;

    if (size > fl->size)
        return -1;
    if (o == 0 && L == fl->nmap) { /* nothing at or past the cut */
        fl->size = size;
        fl->dirty = 0;
        return 0;
    }
    if (L + 1 == fl->nmap && o != 0) {
        e = erased(fl, base(fl, fl->map[L]) + HDR + o, fl->D - o);
        if (e < 0)
            return -1;
        if (e) {
            fl->size = size;
            fl->dirty = 0;
            return 0;
        }
    }
    if (o == 0) { /* on a boundary: an empty block L, with a new sequence */
        if (new_block(fl, L, 1, &p) != 0)
            return -1;
    } else {
        if (take_block(fl, 1, &p) != 0)
            return -1;
        from = base(fl, fl->map[L]) + HDR;
        to = base(fl, p) + HDR;
        for (i = 0; i < o;) {
            uint32_t k = o - i < CHUNK ? o - i : CHUNK;
            if (fl_read(fl, from + i, fl->buf, k) != 0 ||
                fl_program(fl, to + i, fl->buf, k) != 0) {
                drop_block(fl, p);
                return -1;
            }
            i += k;
        }
        header_encode(fl, h, L, ++fl->seq); /* last: until here, the old block holds */
        if (fl_program(fl, base(fl, p), h, HDR) != 0) {
            drop_block(fl, p);
            return -1;
        }
    }
    for (i = L; i < fl->nmap; i++)
        drop_block(fl, fl->map[i]);
    fl->map[L] = p;
    fl->nmap = L + 1;
    fl->size = size;
    fl->dirty = 0;
    return 0;
}

static void f_close(void *ctx)
{
    flash *fl = (flash *)ctx;
    hxq_mem mem = fl->mem;
    hxq__free(&mem, fl->map, (size_t)fl->N * sizeof *fl->map);
    hxq__free(&mem, fl->state, fl->N);
    hxq__free(&mem, fl, sizeof *fl);
}

/* ---- mount ------------------------------------------------------------------- */

static hxq_status mount(flash *fl)
{
    uint64_t *best_seq;
    uint32_t *best, p, L;
    hxq_status s = HXQ_OK;

    best = (uint32_t *)hxq__alloc_array(&fl->mem, fl->N, sizeof *best);
    best_seq = (uint64_t *)hxq__alloc_array(&fl->mem, fl->N, sizeof *best_seq);
    if (!best || !best_seq) {
        hxq__free(&fl->mem, best, (size_t)fl->N * sizeof *best);
        hxq__free(&fl->mem, best_seq, (size_t)fl->N * sizeof *best_seq);
        return HXQ_E_NOMEM;
    }
    for (L = 0; L < fl->N; L++)
        best[L] = UINT32_MAX;
    for (p = 0; p < fl->N; p++) {
        uint8_t h[HDR];
        uint32_t l;
        uint64_t q;
        hinfo hi;
        if (fl_read(fl, base(fl, p), h, HDR) != 0) {
            s = HXQ_E_IO;
            break;
        }
        if (!header_ok(h, &hi) || hi.gen != fl->gen || hi.logical >= fl->N)
            continue; /* free, garbage, or another generation: erased on reuse */
        l = hi.logical;
        q = hi.seq;
        if (q > fl->seq)
            fl->seq = q;
        if (best[l] == UINT32_MAX || q > best_seq[l]) {
            best[l] = p;
            best_seq[l] = q;
        }
    }
    for (L = 0; s == HXQ_OK && L < fl->N && best[L] != UINT32_MAX; L++) {
        if (L > 0 && best_seq[L] <= best_seq[L - 1])
            break; /* written before L - 1 was rewritten: dropped */
        fl->map[L] = best[L];
        fl->state[best[L]] = B_USED;
        fl->nfree--;
        fl->last = best[L];
    }
    fl->nmap = L;
    if (s == HXQ_OK && fl->nmap) { /* is the bank committed? */
        uint8_t h[HDR];
        hinfo hi;
        if (fl_read(fl, base(fl, fl->map[0]), h, HDR) != 0)
            s = HXQ_E_IO;
        else
            fl->committed = header_ok(h, &hi) && hi.committed;
    }
    if (s == HXQ_OK && fl->nmap) { /* the last block's data, trailing FF trimmed */
        uint64_t at = base(fl, fl->map[fl->nmap - 1]) + HDR;
        uint32_t used = fl->D;
        while (used) {
            uint32_t k = used < CHUNK ? used : CHUNK, i;
            if (fl_read(fl, at + used - k, fl->buf, k) != 0) {
                s = HXQ_E_IO;
                break;
            }
            for (i = k; i > 0 && fl->buf[i - 1] == 0xFF; i--)
                ;
            if (i) {
                used = used - k + i;
                break;
            }
            used -= k;
        }
        fl->size = (uint64_t)(fl->nmap - 1) * fl->D + used;
    }
    hxq__free(&fl->mem, best, (size_t)fl->N * sizeof *best);
    hxq__free(&fl->mem, best_seq, (size_t)fl->N * sizeof *best_seq);
    return s;
}

/* A storage on bank `bank` (0 or 1), generation gen, not yet mounted. */
static flash *flash_new(hxq_mem *mem, const hxq_flash *f, int bank, uint32_t gen)
{
    flash *fl = (flash *)hxq__alloc(mem, sizeof *fl);
    if (!fl)
        return NULL;
    memset(fl, 0, sizeof *fl);
    fl->mem = *mem;
    fl->f = *f;
    fl->B = f->block_size;
    fl->D = f->block_size - HDR;
    fl->N = f->block_count / 2;
    fl->first = bank ? fl->N : 0;
    fl->gen = gen;
    fl->max_gen = gen;
    fl->nfree = fl->N;
    /* Where a new bank starts taking blocks: spread by generation, so that
     * compactions, which may fill a bank only in part, wear all of it.
     * (A mount carries on from the last block in use instead.) */
    fl->last = (uint32_t)(((uint64_t)gen * 0x9E3779B1u) % fl->N);
    fl->map = (uint32_t *)hxq__alloc_array(mem, fl->N, sizeof *fl->map);
    fl->state = (uint8_t *)hxq__alloc(mem, fl->N);
    if (!fl->map || !fl->state) {
        f_close(fl);
        return NULL;
    }
    memset(fl->state, B_FREE, fl->N);
    return fl;
}

/*
 * Which bank holds the database: the committed one with the higher
 * generation; with neither committed (a new database, never synced),
 * bank 0 at its highest generation. *max_gen: the highest generation in
 * either bank, so a new bank's is above every leftover.
 */
static hxq_status choose_bank(const hxq_flash *f, int *bank, uint32_t *gen,
                              uint32_t *max_gen)
{
    uint32_t half = f->block_count / 2, p, best = 0, any0 = 0;
    int b = -1;
    *max_gen = 0;
    for (p = 0; p < 2 * half; p++) {
        uint8_t h[HDR];
        hinfo hi;
        if (f->read(f->ctx, (uint64_t)p * f->block_size, h, HDR) != 0)
            return HXQ_E_IO;
        if (!header_ok(h, &hi))
            continue;
        if (hi.gen > *max_gen)
            *max_gen = hi.gen;
        if (p < half && hi.gen > any0)
            any0 = hi.gen;
        if (hi.logical == 0 && hi.committed && hi.gen > best) {
            best = hi.gen;
            b = p >= half;
        }
    }
    if (b < 0) { /* nothing committed */
        *bank = 0;
        *gen = any0 ? any0 : 1;
    } else {
        *bank = b;
        *gen = best;
    }
    if (*gen > *max_gen)
        *max_gen = *gen;
    return HXQ_OK;
}

static int f_read(void *ctx, uint64_t at, void *buf, size_t n);

static void fill(hxq_storage *out, flash *fl);

hxq_status hxq_storage_flash(const hxq_flash *f, const hxq_allocator *alloc,
                             hxq_storage *out)
{
    hxq_mem mem;
    flash *fl;
    hxq_status s;
    int bank;
    uint32_t gen, max_gen;

    if (!f || !out || !f->read || !f->program || !f->erase || f->block_size < 256 ||
        f->block_count < 6 || f->block_size > 0x40000000u)
        return HXQ_E_INVALID;
    s = hxq__mem_init(&mem, alloc);
    if (s != HXQ_OK)
        return s;
    s = choose_bank(f, &bank, &gen, &max_gen);
    if (s != HXQ_OK)
        return s;
    fl = flash_new(&mem, f, bank, gen);
    if (!fl)
        return HXQ_E_NOMEM;
    fl->max_gen = max_gen;
    s = mount(fl);
    if (s != HXQ_OK) {
        f_close(fl);
        return s;
    }
    fill(out, fl);
    return HXQ_OK;
}

hxq_status hxq_storage_flash_other(const hxq_storage *cur, hxq_storage *out)
{
    const flash *c;
    flash *fl;
    hxq_mem mem;
    uint32_t p;
    if (!cur || !out || cur->read != f_read)
        return HXQ_E_INVALID;
    c = (const flash *)cur->ctx;
    if (c->max_gen == UINT32_MAX)
        return HXQ_E_TOO_LARGE;
    mem = c->mem;
    fl = flash_new(&mem, &c->f, c->first == 0, c->max_gen + 1);
    if (!fl)
        return HXQ_E_NOMEM;
    for (p = 0; p < fl->N; p++) { /* the whole bank erased, now */
        int e = erased(fl, base(fl, p), fl->B);
        if (e < 0 || (!e && fl->f.erase(fl->f.ctx, fl->first + p) != 0)) {
            f_close(fl);
            return HXQ_E_IO;
        }
        fl->state[p] = B_ERASED;
    }
    ((flash *)c)->max_gen = fl->gen; /* the next one goes higher still */
    fill(out, fl);
    return HXQ_OK;
}

hxq_status hxq_storage_flash_bank(const hxq_storage *st, uint32_t *bank,
                                  uint32_t *generation)
{
    const flash *fl;
    if (!st || st->read != f_read)
        return HXQ_E_INVALID;
    fl = (const flash *)st->ctx;
    if (bank)
        *bank = fl->first != 0;
    if (generation)
        *generation = fl->gen;
    return HXQ_OK;
}

static void fill(hxq_storage *out, flash *fl)
{
    out->read = f_read;
    out->append = f_append;
    out->size = f_size;
    out->sync = f_sync;
    out->truncate = f_truncate;
    out->close = f_close;
    out->ctx = fl;
}
