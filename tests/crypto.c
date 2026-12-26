/*
 * crypto: the cipher of encrypted databases (milestone 59, src/hxq_crypto.c).
 * RFC 8439's vectors for the ChaCha20 block, ChaCha20, Poly1305 and the
 * AEAD; the HChaCha20 vector (draft-irtf-cfrg-xchacha); AEAD tags for
 * messages of every length around the block sizes (computed with another
 * implementation, pinned here), each also computed in chunks of every
 * size; every changed byte of a message or its associated data changing
 * the tag; and the comparison and wiping.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxq_internal.h"

#include <stdio.h>
#include <string.h>

static size_t unhex(const char *h, uint8_t *out)
{
    size_t n = 0;
    while (h[0] && h[1]) {
        unsigned v;
        sscanf(h, "%2x", &v);
        out[n++] = (uint8_t)v;
        h += 2;
    }
    return n;
}

static const char *hex(const uint8_t *p, size_t n)
{
    static char out[1024];
    size_t i;
    for (i = 0; i < n && i < 500; i++)
        sprintf(out + 2 * i, "%02x", p[i]);
    out[2 * i] = 0;
    return out;
}

static const char sunscreen[] = "Ladies and Gentlemen of the class of '99: If I could offer you "
                                "only one tip for the future, sunscreen would be it.";

HXTEST(chacha20_block_and_stream)
{
    uint8_t key[32], nonce[12], out[64], msg[sizeof sunscreen - 1];
    int i;
    for (i = 0; i < 32; i++)
        key[i] = (uint8_t)i;
    unhex("000000090000004a00000000", nonce);
    hxq__chacha20_block(key, 1, nonce, out); /* section 2.3.2 */
    HXCHECK_EQ_STR(hex(out, 64), "10f1e7e4d13b5915500fdd1fa32071c4c7d1f4c733c068030422aa9ac3d46c4e"
                                 "d2826446079faa0914c2d705d98b02a2b5129cd1de164eb9cbd083e8a2503c4e");
    unhex("000000000000004a00000000", nonce); /* section 2.4.2: from block 1 */
    memcpy(msg, sunscreen, sizeof msg);
    hxq__chacha20_xor(key, nonce, 0, msg, sizeof msg);
    HXCHECK_EQ_STR(hex(msg, sizeof msg),
                   "6e2e359a2568f98041ba0728dd0d6981e97e7aec1d4360c20a27afccfd9fae0bf91b65c552473"
                   "3ab8f593dabcd62b3571639d624e65152ab8f530c359f0861d807ca0dbf500d6a6156a38e088a"
                   "22b65e52bc514d16ccf806818ce91ab77937365af90bbf74a35be6b40b8eedf2785e42874d");
    /* any piece of the stream, from any position, is the same stream */
    {
        size_t a, b;
        for (a = 0; a < sizeof msg; a += 7)
            for (b = a; b <= sizeof msg; b += 13) {
                uint8_t part[sizeof sunscreen];
                memcpy(part, msg + a, b - a);
                hxq__chacha20_xor(key, nonce, a, part, b - a);
                HXCHECK(memcmp(part, sunscreen + a, b - a) == 0);
            }
    }
}

HXTEST(hchacha20)
{
    uint8_t key[32], nonce[16], out[32];
    int i;
    for (i = 0; i < 32; i++)
        key[i] = (uint8_t)i;
    unhex("000000090000004a0000000031415927", nonce);
    hxq__hchacha20(key, nonce, out);
    HXCHECK_EQ_STR(hex(out, 32), "82413b4227b27bfed30e42508a877d73a0f9e4d58a74a853c12ec41326d3ecdc");
}

HXTEST(poly1305)
{
    uint8_t key[32], tag[16];
    hxq__poly p;
    size_t split;
    const char *msg = "Cryptographic Forum Research Group";
    unhex("85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b", key);
    for (split = 0; split <= strlen(msg); split++) { /* (in two pieces, anywhere) */
        hxq__poly_init(&p, key);
        hxq__poly_update(&p, (const uint8_t *)msg, split);
        hxq__poly_update(&p, (const uint8_t *)msg + split, strlen(msg) - split);
        hxq__poly_finish(&p, tag);
        HXCHECK_EQ_STR(hex(tag, 16), "a8061dc1305136c6c22b8baf0c0127a9");
    }
}

/* The AEAD of pt under key and nonce with aad, its message given in chunks
 * of `chunk` bytes: ciphertext into ct, the tag into tag. */
static void seal(const uint8_t *key, const uint8_t *nonce, const uint8_t *aad, size_t aadlen,
                 const uint8_t *pt, size_t n, size_t chunk, uint8_t *ct, uint8_t *tag)
{
    hxq__aead a;
    size_t at;
    memcpy(ct, pt, n);
    hxq__aead_init(&a, key, nonce, aad, aadlen);
    for (at = 0; at < n; at += chunk) {
        size_t k = n - at < chunk ? n - at : chunk;
        hxq__chacha20_xor(key, nonce, at, ct + at, k);
        hxq__aead_ct(&a, ct + at, k);
    }
    hxq__aead_tag(&a, tag);
}

HXTEST(aead_vector)
{
    uint8_t key[32], nonce[12], aad[12], ct[sizeof sunscreen], tag[16];
    int i;
    for (i = 0; i < 32; i++)
        key[i] = (uint8_t)(0x80 + i);
    unhex("070000004041424344454647", nonce);
    unhex("50515253c0c1c2c3c4c5c6c7", aad); /* section 2.8.2 */
    seal(key, nonce, aad, sizeof aad, (const uint8_t *)sunscreen, sizeof sunscreen - 1, 1000, ct,
         tag);
    HXCHECK_EQ_STR(hex(ct, sizeof sunscreen - 1),
                   "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d63dbea45e8ca96"
                   "71282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b3692ddbd7f2d778b8c9803aee328"
                   "091b58fab324e4fad675945585808b4831d7bc3ff4def08e4b7a9de576d26586cec64b6116");
    HXCHECK_EQ_STR(hex(tag, 16), "1ae10b594f09e26a7e902ecbd0600691");
}

/* Tags computed by pyca/cryptography for messages of these lengths (key,
 * nonce, aad and message from the length, as below). */
static const struct
{
    size_t len;
    const char *tag;
} tags[] = {
    { 0, "8dda000cf4057e4b5850f2226b360ac1" },    { 1, "8637dfbb7a7e7a3851510081f132b579" },
    { 15, "4c91323dee1b191e67d4ce7c825bd82a" },   { 16, "41c1606c0a14821401b585cad8bde2b3" },
    { 17, "d9ecf427ab0e150e43408bc20c1f2b61" },   { 31, "2ed4372ca8419e1efa797896ced28a0a" },
    { 32, "c7aa65e28df3df637d47145cfe95df97" },   { 33, "cc3c1c160b6e72094b7fe687617da62c" },
    { 63, "1fee8ed6ea8c896fc63058866be6dedb" },   { 64, "5a68d2e4044e16533d5d0266fda17526" },
    { 65, "48c41beae268f06eedd9a439a1aa233b" },   { 127, "c38e6dcd48e142259eff8d9015a5e8b7" },
    { 128, "581c57fecd7ccadc99aa78b7e9fe17b9" },  { 129, "0e9118338bd02be5ec53ab681efbc1eb" },
    { 255, "9158aac8a166be196879d7ca815283b0" },  { 256, "58559f0592155c2595e3b0ce075eff28" },
    { 257, "f26b9107ce1ab828a169fdbe64720816" },  { 1000, "b02c4d217174cb0a33e69244ec420614" },
    { 4096, "4bbc0e28d010457f5ccd4b8fd776934c" }, { 4099, "e55403ceb13c0d4a371f7d9ae82d11c7" },
};

static uint8_t pt[4100], ct[4100], back[4100];

HXTEST(aead_tags_of_every_length, .timeout_ms = 60000)
{
    size_t t, i;
    for (t = 0; t < sizeof tags / sizeof tags[0]; t++) {
        size_t L = tags[t].len, aadlen = L % 37, chunk;
        uint8_t key[32], nonce[12], aad[40], tag[16], want[16];
        for (i = 0; i < 32; i++)
            key[i] = (uint8_t)(i * 7 + 3 + L);
        for (i = 0; i < 12; i++)
            nonce[i] = (uint8_t)(i * 11 + 5 + L);
        for (i = 0; i < aadlen; i++)
            aad[i] = (uint8_t)(i * 5 + 1);
        for (i = 0; i < L; i++)
            pt[i] = (uint8_t)(i * 13 + L);
        unhex(tags[t].tag, want);
        for (chunk = 1; chunk <= 130; chunk += chunk < 20 ? 1 : 37) {
            seal(key, nonce, aad, aadlen, pt, L, chunk, ct, tag);
            if (!hxq__ct_eq(tag, want, 16)) {
                hxtests_note("length %u, chunks of %u: %s", (unsigned)L, (unsigned)chunk,
                             hex(tag, 16));
                HXCHECK(0);
            }
        }
        /* decrypted, the message; every byte changed, another tag */
        memcpy(back, ct, L);
        hxq__chacha20_xor(key, nonce, 0, back, L);
        HXCHECK(memcmp(back, pt, L) == 0);
        for (i = 0; i < L + aadlen && i < 300; i++) {
            hxq__aead a;
            uint8_t t2[16];
            if (i < L)
                ct[i] ^= 0x20;
            else
                aad[i - L] ^= 0x20;
            hxq__aead_init(&a, key, nonce, aad, aadlen);
            hxq__aead_ct(&a, ct, L);
            hxq__aead_tag(&a, t2);
            HXCHECK(!hxq__ct_eq(t2, want, 16));
            if (i < L)
                ct[i] ^= 0x20;
            else
                aad[i - L] ^= 0x20;
        }
    }
}

HXTEST(compare_and_wipe)
{
    uint8_t a[40], b[40];
    size_t i, n;
    for (i = 0; i < 40; i++)
        a[i] = b[i] = (uint8_t)(i * 3);
    for (n = 0; n <= 40; n++) { /* every length, whole 16s or not */
        HXCHECK(hxq__ct_eq(a, b, n));
        for (i = 0; i < n; i++) { /* a difference anywhere, of any bit */
            int bit;
            for (bit = 0; bit < 8; bit++) {
                b[i] ^= (uint8_t)(1 << bit);
                HXCHECK(!hxq__ct_eq(a, b, n));
                b[i] ^= (uint8_t)(1 << bit);
            }
        }
        b[n < 40 ? n : 0] ^= n < 40 ? 1 : 0; /* past the end: not compared */
        HXCHECK(hxq__ct_eq(a, b, n));
        b[n < 40 ? n : 0] ^= n < 40 ? 1 : 0;
    }
    hxq__wipe(a, sizeof a);
    for (i = 0; i < 40; i++)
        HXCHECK_EQ_INT(a[i], 0);
}

HXTESTS_MAIN()
