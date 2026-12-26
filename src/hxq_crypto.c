/*
 * hxq_crypto.c - the cipher of encrypted databases (Phase 25), on
 * Monocypher (third_party/monocypher: version 4.0.3, its functions renamed
 * hxq__mc_ by its own change-prefix.sh). No cipher is written here:
 * ChaCha20, HChaCha20, Poly1305, the comparison and the wiping are
 * Monocypher's. What is here is RFC 8439's AEAD construction (section
 * 2.8: the MAC key from block 0, the stream from block 1, the padding and
 * the lengths) over them, taken in pieces, because a record's message is
 * read and written in chunks and Monocypher's own AEAD takes each call as
 * a message of its own.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_internal.h"

#include <string.h>

void hxq__chacha20_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12],
                         uint8_t out[64])
{
    hxq__mc_chacha20_ietf(out, NULL, 64, key, nonce, counter);
}

void hxq__chacha20_xor(const uint8_t key[32], const uint8_t nonce[12], uint64_t pos,
                       uint8_t *buf, size_t n)
{
    uint64_t block = 1 + pos / 64;
    size_t skip = (size_t)(pos % 64);
    if (n == 0)
        return;
    if (skip) { /* the rest of a block the piece starts inside */
        uint8_t ks[64];
        size_t k = 64 - skip < n ? 64 - skip : n, i;
        hxq__chacha20_block(key, (uint32_t)block, nonce, ks);
        for (i = 0; i < k; i++)
            buf[i] ^= ks[skip + i];
        hxq__mc_wipe(ks, sizeof ks);
        buf += k;
        n -= k;
        block++;
    }
    if (n)
        hxq__mc_chacha20_ietf(buf, buf, n, key, nonce, (uint32_t)block);
}

void hxq__hchacha20(const uint8_t key[32], const uint8_t nonce[16], uint8_t out[32])
{
    hxq__mc_chacha20_h(out, key, nonce);
}

void hxq__poly_init(hxq__poly *p, const uint8_t key[32])
{
    hxq__mc_poly1305_init(p, key);
}

void hxq__poly_update(hxq__poly *p, const uint8_t *m, size_t n)
{
    hxq__mc_poly1305_update(p, m, n);
}

void hxq__poly_finish(hxq__poly *p, uint8_t tag[16])
{
    hxq__mc_poly1305_final(p, tag); /* (wipes the context) */
}

/* ---- the AEAD (RFC 8439, section 2.8), in pieces ------------------------------------ */

static const uint8_t zeros[16];

static void pad16(hxq__poly *p, uint64_t len)
{
    if (len % 16)
        hxq__mc_poly1305_update(p, zeros, (size_t)(16 - len % 16));
}

void hxq__aead_init(hxq__aead *a, const uint8_t key[32], const uint8_t nonce[12],
                    const uint8_t *aad, size_t aadlen)
{
    uint8_t block[64];
    hxq__chacha20_block(key, 0, nonce, block);
    hxq__mc_poly1305_init(&a->poly, block); /* its first 32 bytes */
    hxq__mc_wipe(block, sizeof block);
    hxq__mc_poly1305_update(&a->poly, aad, aadlen);
    pad16(&a->poly, aadlen);
    a->aadlen = aadlen;
    a->ctlen = 0;
}

void hxq__aead_ct(hxq__aead *a, const uint8_t *ct, size_t n)
{
    hxq__mc_poly1305_update(&a->poly, ct, n);
    a->ctlen += n;
}

void hxq__aead_tag(hxq__aead *a, uint8_t tag[16])
{
    uint8_t lens[16];
    pad16(&a->poly, a->ctlen);
    hxq__put_u64(lens, (uint64_t)a->aadlen);
    hxq__put_u64(lens + 8, a->ctlen);
    hxq__mc_poly1305_update(&a->poly, lens, sizeof lens);
    hxq__mc_poly1305_final(&a->poly, tag);
}

/* ---- comparing and wiping ---------------------------------------------------------- */

/* Monocypher's comparison of 16 bytes, over each 16 in turn (the last
 * padded with zeros on both sides), every one compared whatever the
 * first difference. */
int hxq__ct_eq(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    int d = 0;
    size_t at;
    for (at = 0; at < n; at += 16) {
        uint8_t u[16] = { 0 }, v[16] = { 0 };
        size_t k = n - at < 16 ? n - at : 16;
        memcpy(u, x + at, k);
        memcpy(v, y + at, k);
        d |= hxq__mc_verify16(u, v);
        hxq__mc_wipe(u, sizeof u);
        hxq__mc_wipe(v, sizeof v);
    }
    return d == 0;
}

void hxq__wipe(void *p, size_t n)
{
    hxq__mc_wipe(p, n);
}
