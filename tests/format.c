/*
 * format: little-endian helpers, CRC32C, the file header and record header
 * (on-disk format, docs/FORMAT.md). The golden bytes here pin the format: if one of them
 * has to change, the format changed.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxq_internal.h"
#include "test_key.h"

#include <stdio.h>
#include <string.h>

/* ---- little-endian ----------------------------------------------------- */

HXTEST(le_layout)
{
    uint8_t b[8];
    static const uint8_t want16[2] = { 0x34, 0x12 };
    static const uint8_t want32[4] = { 0x78, 0x56, 0x34, 0x12 };
    static const uint8_t want64[8] = { 0xEF, 0xCD, 0xAB, 0x89,
                                       0x67, 0x45, 0x23, 0x01 };
    hxq__put_u16(b, 0x1234);
    HXCHECK_EQ_MEM(b, want16, 2);
    hxq__put_u32(b, 0x12345678u);
    HXCHECK_EQ_MEM(b, want32, 4);
    hxq__put_u64(b, 0x0123456789ABCDEFull);
    HXCHECK_EQ_MEM(b, want64, 8);
}

HXTEST(le_roundtrip_unaligned)
{
    uint8_t buf[16];
    uint64_t v64[] = { 0, 1, 0x80, 0xFFFFFFFFull, 0x100000000ull,
                       0x8000000000000000ull, 0xFFFFFFFFFFFFFFFFull };
    size_t i, off;
    for (off = 0; off < 8; off++)
        for (i = 0; i < sizeof v64 / sizeof v64[0]; i++) {
            hxq__put_u64(buf + off, v64[i]);
            HXCHECK_EQ_UINT(hxq__get_u64(buf + off), v64[i]);
            hxq__put_u32(buf + off, (uint32_t)v64[i]);
            HXCHECK_EQ_UINT(hxq__get_u32(buf + off), (uint32_t)v64[i]);
            hxq__put_u16(buf + off, (uint16_t)v64[i]);
            HXCHECK_EQ_UINT(hxq__get_u16(buf + off), (uint16_t)v64[i]);
        }
}

/* ---- CRC32C ------------------------------------------------------------ */

HXTEST(crc32c_known_vectors)
{
    uint8_t zeros[32], ones[32];
    memset(zeros, 0, sizeof zeros);
    memset(ones, 0xFF, sizeof ones);
    HXCHECK_EQ_UINT(hxq__crc32c(0, "123456789", 9), 0xE3069283u);
    HXCHECK_EQ_UINT(hxq__crc32c(0, zeros, 32), 0x8A9136AAu); /* RFC 3720 */
    HXCHECK_EQ_UINT(hxq__crc32c(0, ones, 32), 0x62A8AB43u);  /* RFC 3720 */
    HXCHECK_EQ_UINT(hxq__crc32c(0, NULL, 0), 0);
}

HXTEST(crc32c_chains)
{
    const char *s = "the quick brown fox jumps over the lazy dog";
    size_t n = strlen(s), cut;
    uint32_t whole = hxq__crc32c(0, s, n);
    for (cut = 0; cut <= n; cut++)
        HXCHECK_EQ_UINT(hxq__crc32c(hxq__crc32c(0, s, cut), s + cut, n - cut),
                        whole);
}

/* ---- file header -------------------------------------------------------- */

/* Format 1.0, as Phase 1 wrote it; still read. */
static const uint8_t golden_header[HXQ_HEADER_SIZE] = {
    'H', 'X', 'Q', 'L', 'D', 'B', 0, 1, /* magic */
    1, 0, 0, 0,                         /* major 1, minor 0 */
    0, 0, 0, 0,                         /* flags */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* reserved */
    0xED, 0x2C, 0x25, 0xCE,             /* CRC32C of 0..27 */
};

/* Format 2.0: sync markers; still read and written. */
static const uint8_t golden_header2[HXQ_HEADER_SIZE] = {
    'H', 'X', 'Q', 'L', 'D', 'B', 0, 1, /* magic */
    2, 0, 0, 0,                         /* major 2, minor 0 */
    0, 0, 0, 0,                         /* flags */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* reserved */
    0x2A, 0x34, 0xE1, 0x97,             /* CRC32C of 0..27 */
};

/* Format 3.0: transactions; still read and written. */
static const uint8_t golden_header3[HXQ_HEADER_SIZE] = {
    'H', 'X', 'Q', 'L', 'D', 'B', 0, 1, /* magic */
    3, 0, 0, 0,                         /* major 3, minor 0 */
    0, 0, 0, 0,                         /* flags */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* reserved */
    0x97, 0xC3, 0xA2, 0xA0,             /* CRC32C of 0..27 */
};

/* Format 4.0: checkpoints; what new files get. */
static const uint8_t golden_header4[HXQ_HEADER_SIZE] = {
    'H', 'X', 'Q', 'L', 'D', 'B', 0, 1, /* magic */
    4, 0, 1, 0,                         /* major 4, minor 1 */
    0, 0, 0, 0,                         /* flags */
    0, 0, 0, 0, 0, 0, 0, 0,             /* epoch 0 */
    0, 0, 0, 0,                         /* reserved */
    0x8F, 0x07, 0x00, 0x2B,             /* CRC32C of 0..27 */
};

/* 4.1 with epoch 0x0102030405060708 (a compaction's copy, many times over) */
static const uint8_t golden_header41_epoch[HXQ_HEADER_SIZE] = {
    'H', 'X', 'Q', 'L', 'D', 'B', 0, 1, /* magic */
    4, 0, 1, 0,                         /* major 4, minor 1 */
    0, 0, 0, 0,                         /* flags */
    8, 7, 6, 5, 4, 3, 2, 1,             /* epoch, little-endian */
    0, 0, 0, 0,                         /* reserved */
    0xB7, 0x54, 0x5A, 0xAF,             /* CRC32C of 0..27 */
};

/* 4.0 (before epochs) with something in its reserved bytes: read as epoch 0 */
static const uint8_t header40_reserved[HXQ_HEADER_SIZE] = {
    'H', 'X', 'Q', 'L', 'D', 'B', 0, 1, 4, 0, 0, 0, 0, 0, 0, 0,
    9, 9, 9, 9, 9, 9, 9, 9, 0, 0, 0, 0, 0, 0, 0, 0, /* CRC: resealed in the test */
};

HXTEST(header_golden)
{
    uint8_t b[HXQ_HEADER_SIZE];
    hxq_header h;
    hxq__header_encode(b, 1);
    HXCHECK_EQ_MEM(b, golden_header, HXQ_HEADER_SIZE);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);
    HXCHECK_EQ_UINT(h.major, 1);
    HXCHECK_EQ_UINT(h.minor, 0);
    HXCHECK_EQ_UINT(h.flags, 0);

    hxq__header_encode(b, 2);
    HXCHECK_EQ_MEM(b, golden_header2, HXQ_HEADER_SIZE);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);
    HXCHECK_EQ_UINT(h.major, 2);

    hxq__header_encode(b, 3);
    HXCHECK_EQ_MEM(b, golden_header3, HXQ_HEADER_SIZE);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);
    HXCHECK_EQ_UINT(h.major, 3);

    HXCHECK_EQ_UINT(HXQ_FORMAT_MAJOR, 4);
    hxq__header_encode(b, HXQ_FORMAT_MAJOR);
    HXCHECK_EQ_MEM(b, golden_header4, HXQ_HEADER_SIZE);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);
    HXCHECK_EQ_UINT(h.major, 4);
    HXCHECK_EQ_UINT(h.minor, 1);
    HXCHECK_EQ_UINT(h.epoch, 0);

    hxq__header_encode_epoch(b, HXQ_FORMAT_MAJOR, 0x0102030405060708ull);
    HXCHECK_EQ_MEM(b, golden_header41_epoch, HXQ_HEADER_SIZE);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);
    HXCHECK_EQ_UINT(h.epoch, 0x0102030405060708ull);
    hxq__header_encode_epoch(b, 3, 7); /* an older major has no epoch */
    HXCHECK_EQ_MEM(b, golden_header3, HXQ_HEADER_SIZE);

    memcpy(b, header40_reserved, HXQ_HEADER_SIZE);
    hxq__put_u32(b + 28, hxq__crc32c(0, b, 28));
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);
    HXCHECK_EQ_UINT(h.minor, 0);
    HXCHECK_EQ_UINT(h.epoch, 0);
}

/* Rewrite a header's CRC after editing its fields. */
static void reseal(uint8_t *b)
{
    hxq__put_u32(b + 28, hxq__crc32c(0, b, 28));
}

HXTEST(header_every_bit_flip_is_caught)
{
    uint8_t b[HXQ_HEADER_SIZE];
    hxq_header h;
    int byte, bit;
    for (byte = 0; byte < HXQ_HEADER_SIZE; byte++)
        for (bit = 0; bit < 8; bit++) {
            memcpy(b, golden_header, sizeof b);
            b[byte] ^= (uint8_t)(1u << bit);
            HXCHECK_EQ_INT(hxq__header_decode(b, &h), HXQ_E_CORRUPT);
        }
}

HXTEST(header_versions)
{
    uint8_t b[HXQ_HEADER_SIZE];
    hxq_header h;

    memcpy(b, golden_header, sizeof b);
    hxq__put_u16(b + 10, 7); /* a newer minor reads fine */
    hxq__put_u32(b + 12, 0x5u);
    b[20] = 0x99;
    reseal(b);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);
    HXCHECK_EQ_UINT(h.minor, 7);
    HXCHECK_EQ_UINT(h.flags, 5);

    memcpy(b, golden_header, sizeof b);
    hxq__put_u16(b + 8, 2); /* major 2 reads */
    reseal(b);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);
    HXCHECK_EQ_UINT(h.major, 2);

    hxq__put_u16(b + 8, 3); /* and 3 */
    reseal(b);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);
    HXCHECK_EQ_UINT(h.major, 3);

    hxq__put_u16(b + 8, 4); /* and 4 */
    reseal(b);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);

    hxq__put_u16(b + 8, 5); /* and 5 (compressed values) */
    reseal(b);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);

    hxq__put_u16(b + 8, 6); /* and 6 (keys that expire) */
    reseal(b);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);

    hxq__put_u16(b + 8, 7); /* and 7 (saved indexes) */
    reseal(b);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);

    hxq__put_u16(b + 8, 8); /* and 8 (documents that expire) */
    reseal(b);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);

    hxq__put_u16(b + 8, 9); /* and 9 (compound indexes) */
    reseal(b);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);

    hxq__put_u16(b + 8, 10); /* and 10 (multikey indexes) */
    reseal(b);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);

    hxq__put_u16(b + 8, 11); /* 11 (encrypted), which must say so */
    reseal(b);
    HXCHECK_EQ_INT(hxq__header_decode(b, &h), HXQ_E_CORRUPT);
    hxq__put_u32(b + 12, 1);
    reseal(b);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);
    HXCHECK_EQ_INT(h.flags, 1);
    hxq__put_u32(b + 12, 0);

    hxq__put_u16(b + 8, HXQ_FORMAT_MAJOR_MAX + 1); /* a newer major is refused */
    reseal(b);
    HXCHECK_EQ_INT(hxq__header_decode(b, &h), HXQ_E_FORMAT);

    hxq__put_u16(b + 8, 0); /* major 0 never existed */
    reseal(b);
    HXCHECK_EQ_INT(hxq__header_decode(b, &h), HXQ_E_CORRUPT);

    memcpy(b, golden_header, sizeof b);
    b[7] = 2; /* magic is checked even with a good CRC */
    reseal(b);
    HXCHECK_EQ_INT(hxq__header_decode(b, &h), HXQ_E_CORRUPT);
}

/* ---- records ------------------------------------------------------------ */

#define BIG 0xFFFFFFFFull /* plenty of file left */

static const uint8_t golden_put[HXQ_RECORD_HEADER_SIZE + 8] = {
    1, 0, 3, 0,             /* PUT, flags 0, klen 3 */
    5, 0, 0, 0,             /* vlen 5 */
    0, 0, 0, 0, 0, 0, 0, 0, /* txn 0 */
    0x3B, 0x0F, 0xEE, 0x54, /* CRC32C of 0..15 + key + value */
    'k', 'e', 'y', 'v', 'a', 'l', 'u', 'e',
};

HXTEST(record_golden)
{
    uint8_t b[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    HXREQUIRE_EQ_INT(hxq__record_encode(b, HXQ_OP_PUT, "key", 3, "value", 5),
                     HXQ_OK);
    HXCHECK_EQ_MEM(b, golden_put, HXQ_RECORD_HEADER_SIZE);

    HXREQUIRE_EQ_INT(hxq__record_decode(golden_put, 2, 16, 16, sizeof golden_put, &r),
                     HXQ_OK);
    HXCHECK_EQ_UINT(r.op, HXQ_OP_PUT);
    HXCHECK_EQ_UINT(r.klen, 3);
    HXCHECK_EQ_UINT(r.vlen, 5);
    HXCHECK_EQ_UINT(r.txn, 0);
    HXCHECK_EQ_INT(hxq__record_verify(golden_put, &r, golden_put + 20,
                                      golden_put + 23), HXQ_OK);
}

/* docs/FORMAT.md's tombstone example. */
HXTEST(tombstone_golden)
{
    static const uint8_t golden_del[] = {
        0x02, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x94, 0x32, 0xe4, 0x02, 'k', 'e', 'y'
    };
    uint8_t b[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    HXREQUIRE_EQ_INT(hxq__record_encode(b, HXQ_OP_DELETE, "key", 3, NULL, 0),
                     HXQ_OK);
    HXCHECK_EQ_MEM(b, golden_del, HXQ_RECORD_HEADER_SIZE);
    HXREQUIRE_EQ_INT(hxq__record_decode(golden_del, 2, 16, 16, sizeof golden_del, &r),
                     HXQ_OK);
    HXCHECK_EQ_UINT(r.op, HXQ_OP_DELETE);
    HXCHECK_EQ_UINT(r.vlen, 0);
    HXCHECK_EQ_INT(hxq__record_verify(golden_del, &r, golden_del + 20, NULL),
                   HXQ_OK);
}

HXTEST(record_roundtrip)
{
    uint8_t b[HXQ_RECORD_HEADER_SIZE], key[300], val[1000];
    uint32_t klens[] = { 1, 2, 255, 256, 300 };
    uint32_t vlens[] = { 0, 1, 999, 1000 };
    hxq_record r;
    size_t i, j;
    for (i = 0; i < sizeof key; i++)
        key[i] = (uint8_t)(i * 7 + 1);
    for (i = 0; i < sizeof val; i++)
        val[i] = (uint8_t)(i * 13 + 5);

    for (i = 0; i < sizeof klens / sizeof klens[0]; i++)
        for (j = 0; j < sizeof vlens / sizeof vlens[0]; j++) {
            HXREQUIRE_EQ_INT(hxq__record_encode(b, HXQ_OP_PUT, key, klens[i],
                                                val, vlens[j]), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq__record_decode(b, 2, 1024, 1024, BIG, &r), HXQ_OK);
            HXCHECK_EQ_UINT(r.klen, klens[i]);
            HXCHECK_EQ_UINT(r.vlen, vlens[j]);
            HXCHECK_EQ_INT(hxq__record_verify(b, &r, key, val), HXQ_OK);
        }

    HXREQUIRE_EQ_INT(hxq__record_encode(b, HXQ_OP_DELETE, key, 10, NULL, 0),
                     HXQ_OK);
    HXREQUIRE_EQ_INT(hxq__record_decode(b, 2, 1024, 1024, BIG, &r), HXQ_OK);
    HXCHECK_EQ_UINT(r.op, HXQ_OP_DELETE);
    HXCHECK_EQ_INT(hxq__record_verify(b, &r, key, NULL), HXQ_OK);
}

HXTEST(record_encode_rejects)
{
    uint8_t b[HXQ_RECORD_HEADER_SIZE];
    HXCHECK_EQ_INT(hxq__record_encode(b, 0, "k", 1, "v", 1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__record_encode(b, 3, "k", 1, "v", 1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__record_encode(b, HXQ_OP_PUT, "k", 0, "v", 1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__record_encode(b, HXQ_OP_PUT, NULL, 1, "v", 1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__record_encode(b, HXQ_OP_PUT, "k", 1, NULL, 1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__record_encode(b, HXQ_OP_PUT, "k", HXQ_MAX_KEY_CAP + 1, "v", 1),
                   HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__record_encode(b, HXQ_OP_PUT, "k", 1, "v", HXQ_MAX_VALUE_CAP + 1),
                   HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__record_encode(b, HXQ_OP_DELETE, "k", 1, "v", 1), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__record_encode(b, HXQ_OP_PUT, "k", 1, NULL, 0), HXQ_OK);
}

/* Patch one header field of golden_put; the CRC is left stale on purpose:
 * decode must reject on structure alone, before any CRC is computed. */
static hxq_status decode_patched(int at, uint32_t v, int width)
{
    uint8_t b[HXQ_RECORD_HEADER_SIZE];
    hxq_record r;
    memcpy(b, golden_put, sizeof b);
    if (width == 1)
        b[at] = (uint8_t)v;
    else if (width == 2)
        hxq__put_u16(b + at, (uint16_t)v);
    else
        hxq__put_u32(b + at, v);
    return hxq__record_decode(b, 2, HXQ_MAX_KEY_CAP, HXQ_MAX_VALUE_CAP, BIG, &r);
}

HXTEST(record_decode_rejects_malformed)
{
    HXCHECK_EQ_INT(decode_patched(0, 0, 1), HXQ_E_CORRUPT);    /* op 0 */
    HXCHECK_EQ_INT(decode_patched(0, 3, 1), HXQ_E_CORRUPT);    /* op reserved */
    HXCHECK_EQ_INT(decode_patched(0, 0xFF, 1), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(decode_patched(1, 1, 1), HXQ_E_CORRUPT);    /* flags */
    HXCHECK_EQ_INT(decode_patched(2, 0, 2), HXQ_E_CORRUPT);    /* klen 0 */
    HXCHECK_EQ_INT(decode_patched(4, HXQ_MAX_VALUE_CAP + 1, 4), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(decode_patched(4, 0xFFFFFFFFu, 4), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(decode_patched(0, HXQ_OP_DELETE, 1), HXQ_E_CORRUPT); /* tombstone, vlen 5 */
}

HXTEST(record_decode_limits)
{
    hxq_record r;
    /* golden_put is klen 3, vlen 5 */
    HXCHECK_EQ_INT(hxq__record_decode(golden_put, 2, 3, 5, BIG, &r), HXQ_OK);
    HXCHECK_EQ_INT(hxq__record_decode(golden_put, 2, 2, 5, BIG, &r), HXQ_E_TOO_LARGE);
    HXCHECK_EQ_INT(hxq__record_decode(golden_put, 2, 3, 4, BIG, &r), HXQ_E_TOO_LARGE);
}

HXTEST(record_decode_short_file)
{
    hxq_record r;
    uint64_t need = sizeof golden_put, rem;
    for (rem = 0; rem < need; rem++)
        HXCHECK_EQ_INT(hxq__record_decode(golden_put, 2, 16, 16, rem, &r),
                       HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq__record_decode(golden_put, 2, 16, 16, need, &r), HXQ_OK);

    /* the largest lengths the fields allow, against a file one byte short */
    {
        uint8_t b[HXQ_RECORD_HEADER_SIZE];
        memcpy(b, golden_put, sizeof b);
        hxq__put_u16(b + 2, 0xFFFF);
        hxq__put_u32(b + 4, HXQ_MAX_VALUE_CAP);
        rem = (uint64_t)HXQ_RECORD_HEADER_SIZE + 0xFFFF + HXQ_MAX_VALUE_CAP;
        HXCHECK_EQ_INT(hxq__record_decode(b, 2, HXQ_MAX_KEY_CAP, HXQ_MAX_VALUE_CAP,
                                          rem - 1, &r), HXQ_E_CORRUPT);
        HXCHECK_EQ_INT(hxq__record_decode(b, 2, HXQ_MAX_KEY_CAP, HXQ_MAX_VALUE_CAP,
                                          rem, &r), HXQ_OK);
    }
}

HXTEST(record_every_bit_flip_is_caught)
{
    /* Each flip is caught by decode (structure) or verify (CRC). */
    uint8_t b[sizeof golden_put];
    hxq_record r;
    size_t byte;
    int bit;
    for (byte = 0; byte < sizeof b; byte++)
        for (bit = 0; bit < 8; bit++) {
            hxq_status s;
            memcpy(b, golden_put, sizeof b);
            b[byte] ^= (uint8_t)(1u << bit);
            s = hxq__record_decode(b, 2, HXQ_MAX_KEY_CAP, HXQ_MAX_VALUE_CAP,
                                   sizeof b, &r);
            if (s == HXQ_OK)
                s = hxq__record_verify(b, &r, b + 20, b + 20 + r.klen);
            HXCHECK_EQ_INT(s, HXQ_E_CORRUPT);
        }
}

/* ---- sync markers (format 2) ------------------------------------------- */

/* docs/FORMAT.md's marker example: right after a 2.0 header. */
static const uint8_t golden_sync32[HXQ_SYNC_SIZE] = {
    0x03, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, /* op 3, klen 0, vlen 16 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* txn */
    0x56, 0xD4, 0x27, 0xEB,                         /* CRC32C */
    'H', 'X', 'Q', 'L', 'S', 'Y', 'N', 'C',
    0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* its own offset, 32 */
};

HXTEST(sync_marker_golden)
{
    uint8_t b[HXQ_SYNC_SIZE];
    hxq_record r;
    hxq__sync_encode(b, 32);
    HXCHECK_EQ_MEM(b, golden_sync32, HXQ_SYNC_SIZE);
    HXCHECK_EQ_INT(hxq__sync_check(golden_sync32, 32), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq__record_decode(golden_sync32, 2, 1, 1, BIG, &r), HXQ_OK);
    HXCHECK_EQ_UINT(r.op, HXQ_OP_SYNC);
    HXCHECK_EQ_UINT(r.klen, 0);
    HXCHECK_EQ_UINT(r.vlen, 16);
    /* An ordinary record check passes it too. */
    HXCHECK_EQ_INT(hxq__record_verify(golden_sync32, &r, NULL, golden_sync32 + 20),
                   HXQ_OK);
}

HXTEST(sync_marker_rules)
{
    uint8_t b[HXQ_SYNC_SIZE];
    hxq_record r;
    int byte, bit;

    /* Only in major 2, only at its own offset, never cut short. */
    HXCHECK_EQ_INT(hxq__record_decode(golden_sync32, 1, 64, 64, BIG, &r), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq__sync_check(golden_sync32, 33), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq__record_decode(golden_sync32, 2, 64, 64, HXQ_SYNC_SIZE - 1, &r),
                   HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq__record_decode(golden_sync32, 2, 64, 64, HXQ_SYNC_SIZE, &r),
                   HXQ_OK);

    /* Every bit matters: as a header (lengths, txn) or to sync_check. */
    for (byte = 0; byte < HXQ_SYNC_SIZE; byte++)
        for (bit = 0; bit < 8; bit++) {
            memcpy(b, golden_sync32, sizeof b);
            b[byte] ^= (uint8_t)(1u << bit);
            HXCHECK_EQ_INT(hxq__sync_check(b, 32), HXQ_E_CORRUPT);
        }
    memcpy(b, golden_sync32, sizeof b);
    b[2] = 1; /* klen 1 */
    HXCHECK_EQ_INT(hxq__record_decode(b, 2, 64, 64, BIG, &r), HXQ_E_CORRUPT);
    memcpy(b, golden_sync32, sizeof b);
    b[4] = 17; /* vlen 17 */
    HXCHECK_EQ_INT(hxq__record_decode(b, 2, 64, 64, BIG, &r), HXQ_E_CORRUPT);
    memcpy(b, golden_sync32, sizeof b);
    b[8] = 1; /* txn 1 */
    HXCHECK_EQ_INT(hxq__record_decode(b, 2, 64, 64, BIG, &r), HXQ_E_CORRUPT);
    memcpy(b, golden_sync32, sizeof b);
    b[0] = 4; /* no op 4 */
    HXCHECK_EQ_INT(hxq__record_decode(b, 2, 64, 64, BIG, &r), HXQ_E_CORRUPT);
}

/* ---- transactions (format 3) -------------------------------------------- */

/* docs/FORMAT.md's transaction example: PUT "key" = "value" in
 * transaction 1, at offset 32, and its COMMIT. */
static const uint8_t golden_txn_put[28] = {
    0x01, 0x00, 0x03, 0x00, 0x05, 0x00, 0x00, 0x00, /* op 1, klen 3, vlen 5 */
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* txn 1 */
    0xC5, 0x02, 0xE2, 0xA6,                         /* CRC32C */
    'k', 'e', 'y', 'v', 'a', 'l', 'u', 'e',
};
static const uint8_t golden_commit[HXQ_COMMIT_SIZE] = {
    0x04, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, /* op 4, klen 0, vlen 8 */
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* txn 1 */
    0x4A, 0xA8, 0xE3, 0x26,                         /* CRC32C */
    0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* first record at 32 */
};

HXTEST(txn_golden)
{
    uint8_t b[HXQ_COMMIT_SIZE];
    hxq_record r;
    HXREQUIRE_EQ_INT(hxq__record_encode_txn(b, HXQ_OP_PUT, 1, "key", 3, "value", 5),
                     HXQ_OK);
    HXCHECK_EQ_MEM(b, golden_txn_put, 20);
    HXREQUIRE_EQ_INT(hxq__record_decode(golden_txn_put, 3, 64, 64, BIG, &r), HXQ_OK);
    HXCHECK_EQ_UINT(r.txn, 1);
    HXCHECK_EQ_INT(hxq__record_verify(golden_txn_put, &r, golden_txn_put + 20,
                                      golden_txn_put + 23),
                   HXQ_OK);
    /* A 2.0 reader ignores the field (hxql writes 0 there). */
    HXCHECK_EQ_INT(hxq__record_decode(golden_txn_put, 2, 64, 64, BIG, &r), HXQ_OK);

    hxq__commit_encode(b, 1, 32);
    HXCHECK_EQ_MEM(b, golden_commit, HXQ_COMMIT_SIZE);
    HXCHECK_EQ_INT(hxq__commit_check(golden_commit, 1, 32), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq__record_decode(golden_commit, 3, 1, 1, BIG, &r), HXQ_OK);
    HXCHECK_EQ_UINT(r.op, HXQ_OP_COMMIT);
    HXCHECK_EQ_UINT(r.klen, 0);
    HXCHECK_EQ_UINT(r.vlen, 8);
    HXCHECK_EQ_UINT(r.txn, 1);
    HXCHECK_EQ_INT(hxq__record_verify(golden_commit, &r, NULL, golden_commit + 20),
                   HXQ_OK);
}

HXTEST(commit_rules)
{
    uint8_t b[HXQ_COMMIT_SIZE];
    hxq_record r;
    int byte, bit;

    /* Only in major 3, only for its transaction and first record, never
     * cut short. */
    HXCHECK_EQ_INT(hxq__record_decode(golden_commit, 2, 64, 64, BIG, &r), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq__record_decode(golden_commit, 1, 64, 64, BIG, &r), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq__commit_check(golden_commit, 2, 32), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq__commit_check(golden_commit, 1, 60), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq__record_decode(golden_commit, 3, 64, 64, HXQ_COMMIT_SIZE - 1, &r),
                   HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq__record_decode(golden_commit, 3, 64, 64, HXQ_COMMIT_SIZE, &r),
                   HXQ_OK);

    for (byte = 0; byte < HXQ_COMMIT_SIZE; byte++)
        for (bit = 0; bit < 8; bit++) {
            memcpy(b, golden_commit, sizeof b);
            b[byte] ^= (uint8_t)(1u << bit);
            HXCHECK_EQ_INT(hxq__commit_check(b, 1, 32), HXQ_E_CORRUPT);
        }
    memcpy(b, golden_commit, sizeof b);
    b[2] = 1; /* klen 1 */
    HXCHECK_EQ_INT(hxq__record_decode(b, 3, 64, 64, BIG, &r), HXQ_E_CORRUPT);
    memcpy(b, golden_commit, sizeof b);
    b[4] = 9; /* vlen 9 */
    HXCHECK_EQ_INT(hxq__record_decode(b, 3, 64, 64, BIG, &r), HXQ_E_CORRUPT);
    memcpy(b, golden_commit, sizeof b);
    b[8] = 0; /* txn 0 */
    HXCHECK_EQ_INT(hxq__record_decode(b, 3, 64, 64, BIG, &r), HXQ_E_CORRUPT);
    memcpy(b, golden_commit, sizeof b);
    b[1] = 1; /* flags */
    HXCHECK_EQ_INT(hxq__record_decode(b, 3, 64, 64, BIG, &r), HXQ_E_CORRUPT);
    memcpy(b, golden_commit, sizeof b);
    b[0] = 5; /* no op 5 */
    HXCHECK_EQ_INT(hxq__record_decode(b, 3, 64, 64, BIG, &r), HXQ_E_CORRUPT);
    /* A marker is still a marker in 3.0. */
    HXCHECK_EQ_INT(hxq__record_decode(golden_sync32, 3, 64, 64, BIG, &r), HXQ_OK);
}

/* ---- checkpoints (format 4) ---------------------------------------------- */

/* docs/FORMAT.md's 4.0 example: a marker right after the header naming no
 * checkpoint; PUT "key" = "value" at 32, a checkpoint of it at 60, and the
 * marker after that (at 146) naming it. */
static const uint8_t golden_sync4_32[HXQ_SYNC4_SIZE] = {
    0x03, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00, /* op 3, klen 0, vlen 24 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* txn */
    0x27, 0xCE, 0x62, 0x40,                         /* CRC32C */
    'H', 'X', 'Q', 'L', 'S', 'Y', 'N', 'C',
    0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* its own offset, 32 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* no checkpoint */
};
static const uint8_t golden_ckpt60[20 + 44 + 22] = {
    0x05, 0x00, 0x00, 0x00, 0x42, 0x00, 0x00, 0x00, /* op 5, klen 0, vlen 66 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* txn */
    0x8B, 0x7B, 0xD4, 0x03,                         /* CRC32C */
    'H', 'X', 'Q', 'L', 'C', 'K', 'P', 'T',
    0x3C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* its own offset, 60 */
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* 1 entry */
    0x1C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* live bytes 28 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* largest txn id */
    0x00, 0x00, 0x00, 0x00,                         /* no section */
    0xEC, 0x10, 0x5B, 0x36, 0x19, 0x4A, 0xC9, 0x3D, /* FNV-1a 64 of "key" */
    0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* its record, at 32 */
    0x03, 0x00,                                     /* klen 3 */
    0x05, 0x00, 0x00, 0x00,                         /* vlen 5 */
};
static const uint8_t golden_sync4_146[HXQ_SYNC4_SIZE] = {
    0x03, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x89, 0x75, 0x9D, 0xC0,
    'H', 'X', 'Q', 'L', 'S', 'Y', 'N', 'C',
    0x92, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* 146 */
    0x3C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* the checkpoint at 60 */
};

HXTEST(format4_markers)
{
    uint8_t b[HXQ_SYNC4_SIZE];
    hxq_record r;
    uint64_t ck = 7;
    HXCHECK_EQ_UINT(hxq__sync_size(4), 44);
    HXCHECK_EQ_UINT(hxq__sync_size(3), 36);
    HXCHECK_EQ_UINT(hxq__sync_size(2), 36);
    hxq__sync_encode_m(b, 4, 32, 0);
    HXCHECK_EQ_MEM(b, golden_sync4_32, HXQ_SYNC4_SIZE);
    hxq__sync_encode_m(b, 4, 146, 60);
    HXCHECK_EQ_MEM(b, golden_sync4_146, HXQ_SYNC4_SIZE);
    HXCHECK_EQ_INT(hxq__sync_check_m(golden_sync4_146, 4, 146, &ck), HXQ_OK);
    HXCHECK_EQ_UINT(ck, 60);
    HXCHECK_EQ_INT(hxq__sync_check_m(golden_sync4_146, 4, 147, &ck), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq__record_decode(golden_sync4_32, 4, 1, 1, BIG, &r), HXQ_OK);
    HXCHECK_EQ_UINT(r.vlen, 24);
    /* Each format's marker only in its own. */
    HXCHECK_EQ_INT(hxq__record_decode(golden_sync4_32, 3, 1, 1, BIG, &r), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq__record_decode(golden_sync32, 4, 1, 1, BIG, &r), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq__record_decode(golden_sync4_32, 4, 1, 1, HXQ_SYNC4_SIZE - 1, &r),
                   HXQ_E_CORRUPT);
    {
        int byte, bit;
        for (byte = 0; byte < HXQ_SYNC4_SIZE; byte++)
            for (bit = 0; bit < 8; bit++) {
                memcpy(b, golden_sync4_146, sizeof b);
                b[byte] ^= (uint8_t)(1u << bit);
                HXCHECK_EQ_INT(hxq__sync_check_m(b, 4, 146, NULL), HXQ_E_CORRUPT);
            }
    }
}

HXTEST(format4_checkpoint_record)
{
    uint8_t b[sizeof golden_ckpt60];
    hxq_record r;
    HXCHECK_EQ_UINT(hxq__hash64("key", 3), 0x3DC94A19365B10ECull);
    HXREQUIRE_EQ_INT(hxq__record_decode(golden_ckpt60, 4, 1, 1, BIG, &r), HXQ_OK);
    HXCHECK_EQ_UINT(r.op, HXQ_OP_CHECKPOINT);
    HXCHECK_EQ_UINT(r.vlen, HXQ_CKPT_FIXED + HXQ_CKPT_ENTRY);
    HXCHECK_EQ_INT(hxq__record_verify(golden_ckpt60, &r, NULL, golden_ckpt60 + 20),
                   HXQ_OK);
    /* Only in 4.0; klen 0, txn 0, at least the fixed part, not cut short. */
    HXCHECK_EQ_INT(hxq__record_decode(golden_ckpt60, 3, 64, 64, BIG, &r), HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq__record_decode(golden_ckpt60, 4, 64, 64, sizeof b - 1, &r),
                   HXQ_E_CORRUPT);
    memcpy(b, golden_ckpt60, sizeof b);
    b[2] = 1;
    HXCHECK_EQ_INT(hxq__record_decode(b, 4, 64, 64, BIG, &r), HXQ_E_CORRUPT);
    memcpy(b, golden_ckpt60, sizeof b);
    b[8] = 1;
    HXCHECK_EQ_INT(hxq__record_decode(b, 4, 64, 64, BIG, &r), HXQ_E_CORRUPT);
    memcpy(b, golden_ckpt60, sizeof b);
    b[4] = 43;
    b[5] = 0;
    HXCHECK_EQ_INT(hxq__record_decode(b, 4, 64, 64, BIG, &r), HXQ_E_CORRUPT);
    memcpy(b, golden_ckpt60, sizeof b);
    b[0] = 6; /* no op 6 */
    HXCHECK_EQ_INT(hxq__record_decode(b, 4, 64, 64, BIG, &r), HXQ_E_CORRUPT);
}

/* ---- 5.0: compressed values --------------------------------------------------- */

static const uint8_t golden_header5[HXQ_HEADER_SIZE] = {
    'H', 'X', 'Q', 'L', 'D', 'B', 0, 1, /* magic */
    5, 0, 0, 0,                         /* major 5, minor 0 */
    0, 0, 0, 0,                         /* flags */
    0, 0, 0, 0, 0, 0, 0, 0,             /* epoch 0 */
    0, 0, 0, 0,                         /* reserved */
    0x19, 0xF2, 0x2A, 0x13,             /* CRC32C of 0..27 */
};

/* PUT "key" = "abc" x 35 bytes, compressed: its length, then the stream */
static const uint8_t golden_compressed[] = {
    0x01, 0x01, 0x03, 0x00, 0x0C, 0x00, 0x00, 0x00, /* PUT, compressed, klen 3, vlen 12 */
    0, 0, 0, 0, 0, 0, 0, 0,                         /* txn 0 */
    0x42, 0x94, 0xEF, 0x96,                         /* CRC32C */
    'k', 'e', 'y',
    35, 0, 0, 0,                                    /* the value's length */
    0x3F, 'a', 'b', 'c', 0x03, 0x00, 0x0D,          /* 3 literals; 32 from 3 back */
    0x00,                                           /* the last run: nothing */
};

HXTEST(compressed_record_golden)
{
    uint8_t b[HXQ_HEADER_SIZE], rec[HXQ_RECORD_HEADER_SIZE];
    hxq_header h;
    hxq_record r;
    const uint8_t *val = golden_compressed + HXQ_RECORD_HEADER_SIZE + 3;
    hxq__header_encode(b, 5);
    HXCHECK_EQ_MEM(b, golden_header5, HXQ_HEADER_SIZE);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);
    HXCHECK(h.major == 5 && h.minor == 0 && h.epoch == 0);
    hxq__header_encode_epoch(b, 5, 9);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);
    HXCHECK_EQ_UINT(h.epoch, 9); /* 5.0 keeps the epoch where 4.1 does */

    HXREQUIRE_EQ_INT(hxq__record_encode_flags(rec, HXQ_OP_PUT, HXQ_REC_COMPRESSED, 0, "key", 3,
                                              val, 12),
                     HXQ_OK);
    HXCHECK_EQ_MEM(rec, golden_compressed, HXQ_RECORD_HEADER_SIZE);
    HXREQUIRE_EQ_INT(hxq__record_decode(rec, 5, 1024, 1 << 20, sizeof golden_compressed, &r),
                     HXQ_OK);
    HXCHECK(r.flags == HXQ_REC_COMPRESSED && r.vlen == 12);
    /* not before 5.0, and no other flag, nor on any other record */
    HXCHECK_EQ_INT(hxq__record_decode(rec, 4, 1024, 1 << 20, sizeof golden_compressed, &r),
                   HXQ_E_CORRUPT);
    rec[1] = 0x02;
    HXCHECK_EQ_INT(hxq__record_decode(rec, 5, 1024, 1 << 20, sizeof golden_compressed, &r),
                   HXQ_E_CORRUPT);
    rec[1] = 0x03;
    HXCHECK_EQ_INT(hxq__record_decode(rec, 5, 1024, 1 << 20, sizeof golden_compressed, &r),
                   HXQ_E_CORRUPT);
    HXREQUIRE_EQ_INT(hxq__record_encode(rec, HXQ_OP_DELETE, "key", 3, NULL, 0), HXQ_OK);
    rec[1] = HXQ_REC_COMPRESSED;
    HXCHECK_EQ_INT(hxq__record_decode(rec, 5, 1024, 1 << 20, 64, &r), HXQ_E_CORRUPT);
    HXREQUIRE_EQ_INT(hxq__record_encode(rec, HXQ_OP_PUT, "key", 3, "abc", 3), HXQ_OK);
    rec[1] = HXQ_REC_COMPRESSED; /* too short to hold its length */
    HXCHECK_EQ_INT(hxq__record_decode(rec, 5, 1024, 1 << 20, 64, &r), HXQ_E_CORRUPT);
    /* the encoder refuses what a reader would */
    HXCHECK_EQ_INT(hxq__record_encode_flags(rec, HXQ_OP_DELETE, HXQ_REC_COMPRESSED, 0, "k", 1,
                                            NULL, 0),
                   HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__record_encode_flags(rec, HXQ_OP_PUT, 0x02, 0, "k", 1, "abcd", 4),
                   HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__record_encode_flags(rec, HXQ_OP_PUT, HXQ_REC_COMPRESSED, 0, "k", 1,
                                            "abc", 3),
                   HXQ_E_INVALID);
}

/* What a database with compression writes: the 5.0 header, then exactly
 * the golden record; and it reads back as it was put. */
HXTEST(a_database_writes_it)
{
    hxq_storage st;
    hxq_options o;
    hxq_db *db = NULL;
    uint8_t img[256], v[64], value[35];
    uint64_t size = 0;
    uint32_t n = 0, i;
    for (i = 0; i < 35; i++)
        value[i] = (uint8_t)"abc"[i % 3];
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &st), HXQ_OK);
    hxq_options_init(&o);
    o.storage = &st;
    o.compress_min = 16;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "key", 3, value, 35), HXQ_OK);
    HXREQUIRE_EQ_INT(st.size(st.ctx, &size), 0);
    HXREQUIRE(size >= HXQ_HEADER_SIZE + sizeof golden_compressed);
    HXREQUIRE_EQ_INT(st.read(st.ctx, 0, img, HXQ_HEADER_SIZE + sizeof golden_compressed), 0);
    HXCHECK_EQ_MEM(img, golden_header5, HXQ_HEADER_SIZE);
    HXCHECK_EQ_MEM(img + HXQ_HEADER_SIZE, golden_compressed, sizeof golden_compressed);
    HXREQUIRE_EQ_INT(hxq_get(db, "key", 3, v, sizeof v, &n), HXQ_OK);
    HXCHECK(n == 35 && memcmp(v, value, 35) == 0);
    hxq_close(db);
}

/* ---- 6.0: keys that expire ---------------------------------------------------- */

static const uint8_t golden_header6[HXQ_HEADER_SIZE] = {
    0x48, 0x58, 0x51, 0x4C, 0x44, 0x42, 0x00, 0x01, /* HXQLDB 00 01 */
    0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* major 6, minor 0, flags 0 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* epoch 0 */
    0x00, 0x00, 0x00, 0x00, 0xDE, 0xEA, 0xEE, 0x4A, /* reserved, CRC */
};

/* 8.0 (milestone 47): what a database with a clock is made as now. */
static const uint8_t golden_header8[HXQ_HEADER_SIZE] = {
    0x48, 0x58, 0x51, 0x4C, 0x44, 0x42, 0x00, 0x01, /* HXQLDB 00 01 */
    0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* major 8, minor 0, flags 0 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* epoch 0 */
    0x00, 0x00, 0x00, 0x00, 0x49, 0x10, 0x95, 0x46, /* reserved, CRC */
};

/* 9.0 (milestone 53): indexes of several paths; nothing else differs. */
static const uint8_t golden_header9[HXQ_HEADER_SIZE] = {
    0x48, 0x58, 0x51, 0x4C, 0x44, 0x42, 0x00, 0x01, /* HXQLDB 00 01 */
    0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* major 9, minor 0, flags 0 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* epoch 0 */
    0x00, 0x00, 0x00, 0x00, 0xF4, 0xE7, 0xD6, 0x71, /* reserved, CRC */
};

static const uint8_t golden_header10[HXQ_HEADER_SIZE] = {
    0x48, 0x58, 0x51, 0x4C, 0x44, 0x42, 0x00, 0x01, /* HXQLDB 00 01 */
    0x0A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* major 10, minor 0, flags 0 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* epoch 0 */
    0x00, 0x00, 0x00, 0x00, 0x33, 0xFF, 0x12, 0x28, /* reserved, CRC */
};

/* PUT "key" = "abc", expiring at 0x0102030405060708: flags 2, vlen 11. */
static const uint8_t golden_expiring[HXQ_RECORD_HEADER_SIZE + 3 + 11] = {
    0x01, 0x02, 0x03, 0x00, 0x0B, 0x00, 0x00, 0x00, /* op 1, flags 2, klen 3, vlen 11 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* txn 0 */
    0x45, 0x82, 0xA8, 0xBB,                         /* CRC */
    'k', 'e', 'y',
    0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, /* the expiry, LE */
    'a', 'b', 'c',
};

static uint64_t clock_at;
static uint64_t fixed_clock(void *ctx)
{
    (void)ctx;
    return clock_at;
}

HXTEST(expiring_record_golden)
{
    uint8_t b[HXQ_HEADER_SIZE], rec[HXQ_RECORD_HEADER_SIZE];
    const uint8_t *pre = golden_expiring + HXQ_RECORD_HEADER_SIZE + 3;
    hxq_header h;
    hxq_record r;
    hxq__header_encode(b, 6);
    HXCHECK_EQ_MEM(b, golden_header6, HXQ_HEADER_SIZE);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);
    HXCHECK(h.major == 6 && h.minor == 0 && h.epoch == 0);
    hxq__header_encode(b, 8);
    HXCHECK_EQ_MEM(b, golden_header8, HXQ_HEADER_SIZE);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);
    HXCHECK(h.major == 8 && h.minor == 0 && h.epoch == 0);
    hxq__header_encode(b, 9);
    HXCHECK_EQ_MEM(b, golden_header9, HXQ_HEADER_SIZE);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);
    HXCHECK(h.major == 9 && h.minor == 0 && h.epoch == 0);
    HXCHECK_EQ_INT(hxq__record_decode(golden_expiring, 9, 1024, 1 << 20, sizeof golden_expiring,
                                      &r),
                   HXQ_OK); /* (9.0 reads it too) */
    hxq__header_encode(b, 10);
    HXCHECK_EQ_MEM(b, golden_header10, HXQ_HEADER_SIZE);
    HXREQUIRE_EQ_INT(hxq__header_decode(b, &h), HXQ_OK);
    HXCHECK(h.major == 10 && h.minor == 0 && h.epoch == 0);
    HXCHECK_EQ_INT(hxq__record_decode(golden_expiring, 10, 1024, 1 << 20,
                                      sizeof golden_expiring, &r),
                   HXQ_OK); /* (and 10.0) */
    HXREQUIRE_EQ_INT(hxq__record_encode_pre(rec, HXQ_OP_PUT, HXQ_REC_EXPIRES, 0, "key", 3, pre,
                                            8, "abc", 3),
                     HXQ_OK);
    HXCHECK_EQ_INT(hxq__record_decode(rec, 8, 1024, 1 << 20, sizeof golden_expiring, &r),
                   HXQ_OK); /* (8.0 reads 6.0's record) */
    HXREQUIRE_EQ_INT(hxq__record_encode_pre(rec, HXQ_OP_PUT, HXQ_REC_EXPIRES, 0, "key", 3, pre,
                                            8, "abc", 3),
                     HXQ_OK);
    HXCHECK_EQ_MEM(rec, golden_expiring, HXQ_RECORD_HEADER_SIZE);
    /* the same as one stored value */
    HXREQUIRE_EQ_INT(hxq__record_encode_flags(rec, HXQ_OP_PUT, HXQ_REC_EXPIRES, 0, "key", 3, pre,
                                              11),
                     HXQ_OK);
    HXCHECK_EQ_MEM(rec, golden_expiring, HXQ_RECORD_HEADER_SIZE);
    HXREQUIRE_EQ_INT(hxq__record_decode(rec, 6, 1024, 1 << 20, sizeof golden_expiring, &r),
                     HXQ_OK);
    HXCHECK(r.flags == HXQ_REC_EXPIRES && r.vlen == 11);
    /* 5.0 and older refuse it */
    HXCHECK_EQ_INT(hxq__record_decode(rec, 5, 1024, 1 << 20, sizeof golden_expiring, &r),
                   HXQ_E_CORRUPT);
    HXCHECK_EQ_INT(hxq__record_decode(rec, 4, 1024, 1 << 20, sizeof golden_expiring, &r),
                   HXQ_E_CORRUPT);
    /* both flags: at least 12 bytes; an unknown one; not on a delete */
    rec[1] = HXQ_REC_EXPIRES | HXQ_REC_COMPRESSED;
    HXCHECK_EQ_INT(hxq__record_decode(rec, 6, 1024, 1 << 20, sizeof golden_expiring, &r),
                   HXQ_E_CORRUPT);
    hxq__put_u32(rec + 4, 12);
    HXCHECK_EQ_INT(hxq__record_decode(rec, 6, 1024, 1 << 20, 64, &r), HXQ_OK);
    rec[1] = 0x04;
    HXCHECK_EQ_INT(hxq__record_decode(rec, 6, 1024, 1 << 20, 64, &r), HXQ_E_CORRUPT);
    HXREQUIRE_EQ_INT(hxq__record_encode(rec, HXQ_OP_DELETE, "key", 3, NULL, 0), HXQ_OK);
    rec[1] = HXQ_REC_EXPIRES;
    HXCHECK_EQ_INT(hxq__record_decode(rec, 6, 1024, 1 << 20, 64, &r), HXQ_E_CORRUPT);
    HXREQUIRE_EQ_INT(hxq__record_encode(rec, HXQ_OP_PUT, "key", 3, "abcdefg", 7), HXQ_OK);
    rec[1] = HXQ_REC_EXPIRES; /* too short for its expiry */
    HXCHECK_EQ_INT(hxq__record_decode(rec, 6, 1024, 1 << 20, 64, &r), HXQ_E_CORRUPT);
    /* the encoder refuses what a reader would */
    HXCHECK_EQ_INT(hxq__record_encode_flags(rec, HXQ_OP_PUT, HXQ_REC_EXPIRES, 0, "k", 1,
                                            "abcdefg", 7),
                   HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__record_encode_flags(rec, HXQ_OP_PUT, 0x03, 0, "k", 1, "abcdefghijk", 11),
                   HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq__record_encode_flags(rec, HXQ_OP_PUT, 0x04, 0, "k", 1, "abcdefghijkl", 12),
                   HXQ_E_INVALID);
}

/* What a database with a clock writes: the 8.0 header (6.0 before
 * milestone 47), then exactly the golden record; it reads back until its
 * time, and then not. */
HXTEST(a_database_with_a_clock_writes_it)
{
    hxq_storage st;
    hxq_options o;
    hxq_db *db = NULL;
    uint8_t img[256], v[16];
    uint64_t size = 0;
    uint32_t n = 0;
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &st), HXQ_OK);
    hxq_options_init(&o);
    o.storage = &st;
    o.clock = fixed_clock;
    clock_at = 5;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put_expiring(db, "key", 3, "abc", 3, 0x0102030405060708ull), HXQ_OK);
    HXREQUIRE_EQ_INT(st.size(st.ctx, &size), 0);
    HXREQUIRE(size >= HXQ_HEADER_SIZE + sizeof golden_expiring);
    HXREQUIRE_EQ_INT(st.read(st.ctx, 0, img, HXQ_HEADER_SIZE + sizeof golden_expiring), 0);
    HXCHECK_EQ_MEM(img, golden_header8, HXQ_HEADER_SIZE);
    HXCHECK_EQ_MEM(img + HXQ_HEADER_SIZE, golden_expiring, sizeof golden_expiring);
    HXREQUIRE_EQ_INT(hxq_get(db, "key", 3, v, sizeof v, &n), HXQ_OK);
    HXCHECK(n == 3 && memcmp(v, "abc", 3) == 0);
    clock_at = 0x0102030405060708ull;
    HXCHECK_EQ_INT(hxq_get(db, "key", 3, v, sizeof v, &n), HXQ_NOT_FOUND);
    hxq_close(db);
}

/* Format 11.0 (milestone 59): a new encrypted database under the key
 * 00 01 .. 1f, its random source giving 00 01 02 ... in turn (the salt
 * 00..0f, then the writer's nonce prefix 10..17), and PUT "key" = "abc":
 * its header (flag 1), the KEY record, the marker of its creation, the
 * PUT (at offset 152; nonce 10..17 01 00 00 00). These bytes were made
 * again, apart from hxql, with HChaCha20 in Python and the AEAD of
 * pyca/cryptography, and agreed; docs/FORMAT.md shows them. */
static const char golden_encrypted[] =
    /* header */
    "4858514c444200010b0000000100000000000000000000000000000070055ded"
    /* KEY record */
    "060000003800000000000000000000001f8af3d84858514c4b45590000010203"
    "0405060708090a0b0c0d0e0f6828258a4001cdc3eb21200d962b9d55ac27b5f6"
    "2b9daa1a8e8f31980e045ec8"
    /* marker */
    "0300000018000000000000000000000017ef1b574858514c53594e436c000000"
    "000000000000000000000000"
    /* PUT */
    "010003001f0000000000000000000000f829df654e13d4a7b588101112131415"
    "16170100000011f40ff723b19f12144d4e3d2353a8b0"
;

static unsigned char counting_next;
static int counting(void *ctx, void *buf, size_t n)
{
    unsigned char *p = (unsigned char *)buf;
    (void)ctx;
    while (n--)
        *p++ = counting_next++;
    return 0;
}

/* Format 12.0's headers: not encrypted, and encrypted (flag 1); an 11.0 one
 * must have the flag. */
HXTEST(format_12_headers)
{
    static const char *const want[2] = {
        "4858514c444200010c00000000000000000000000000000000000000bdce9a9b",
        "4858514c444200010c0000000100000000000000000000000000000043c39669",
    };
    int enc, i;
    for (enc = 0; enc < 2; enc++) {
        uint8_t h[HXQ_HEADER_SIZE];
        char hex[2 * HXQ_HEADER_SIZE + 1];
        hxq_header d;
        hxq__header_encode_enc(h, 12, 0, enc);
        for (i = 0; i < HXQ_HEADER_SIZE; i++)
            sprintf(hex + 2 * i, "%02x", h[i]);
        HXCHECK_EQ_STR(hex, want[enc]);
        HXREQUIRE_EQ_INT(hxq__header_decode(h, &d), HXQ_OK);
        HXCHECK(d.major == 12 && d.minor == 0 && d.enc == enc);
        hxq__header_encode_enc(h, 11, 0, enc);
        HXCHECK_EQ_INT(hxq__header_decode(h, &d), enc ? HXQ_OK : HXQ_E_CORRUPT);
        hxq__header_encode_enc(h, 13, 0, enc);
        HXCHECK_EQ_INT(hxq__header_decode(h, &d), enc ? HXQ_OK : HXQ_E_CORRUPT);
        hxq__header_encode_enc(h, 10, 0, enc);
        HXREQUIRE_EQ_INT(hxq__header_decode(h, &d), HXQ_OK);
        HXCHECK_EQ_INT(d.enc, 0);
    }
}

/* Format 13.0, the same way: the database created, PUT "key" = "abc", a
 * transaction of one PUT, "k2" = "de", and a sync. Its bytes are from a
 * program apart from hxql, written from docs/FORMAT.md (HChaCha20 in
 * Python, the AEAD of pyca/cryptography). */
static const char golden_chained[] =
    /* header */
    "4858514c444200010d00000001000000000000000000000000000000fe34d55e"
    /* KEY */
    "060000003800000000000000000000008023195f4858514c4b45590000010203"
    "0405060708090a0b0c0d0e0f6828258a4001cdc3eb21200d962b9d555ef65b96"
    "81a85fcd1dc0970ea87a9ad0"
    /* SYNC at 108 */
    "03000000340000000000000000000000b87300b04858514c53594e436c000000"
    "000000000000000000000000101112131415161701000000ac5f86fd641737ab"
    "e250cd50c595538d"
    /* PUT at 180 */
    "010003001f000000000000000000000003d51da3fe4244cb8c65101112131415"
    "1617020000001115d4790339ea95193716e2269c5e6b"
    /* PUT txn 1 at 234 */
    "010002001e0000000100000000000000fb202f381a4d74fa1011121314151617"
    "0300000027d3ee8c679a50bb705eb31e3282ed58"
    /* COMMIT at 286 */
    "04000000240000000100000000000000f5058e8eea0000000000000010111213"
    "1415161704000000f195e5f00c316b116fd41999d0ab8bbf"
    /* SYNC at 342 */
    "030000003400000000000000000000004efa22644858514c53594e4356010000"
    "000000000000000000000000101112131415161705000000ebaa7706c934363a"
    "a579a578085ed34d"
;

static size_t unhex(const char *hex, uint8_t *out)
{
    size_t i, n = strlen(hex) / 2;
    for (i = 0; i < n; i++) {
        unsigned v;
        sscanf(hex + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
    return n;
}

static hxq_crypto counting_key(void)
{
    hxq_crypto c;
    int k;
    memset(&c, 0, sizeof c);
    for (k = 0; k < 32; k++)
        c.key[k] = (uint8_t)k;
    c.random = counting;
    c.random_ctx = NULL;
    counting_next = 0;
    return c;
}

/* 11.0: no longer created, still read and written as it is. */
HXTEST(encrypted_golden)
{
    hxq_crypto c = counting_key();
    hxq_options o;
    hxq_db *db = NULL;
    hxq_storage ram;
    uint8_t b[512], want[512], got[8], old[TK_OLD_SIZE];
    uint64_t n = 0;
    uint32_t gn = 0;
    size_t wn = unhex(golden_encrypted, want);
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &ram), HXQ_OK);
    tk_old_image(old, &c, 11);
    HXREQUIRE_EQ_INT(ram.append(ram.ctx, old, sizeof old, &n), 0);
    hxq_options_init(&o);
    o.storage = &ram;
    o.crypto = &c;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXCHECK_EQ_UINT(hxq__db_major(db), 11);
    HXREQUIRE_EQ_INT(hxq_put(db, "key", 3, "abc", 3), HXQ_OK);
    HXREQUIRE_EQ_INT(ram.size(ram.ctx, &n), 0);
    HXREQUIRE_EQ_UINT(n, wn);
    HXREQUIRE_EQ_INT(ram.read(ram.ctx, 0, b, (size_t)n), 0);
    HXCHECK(memcmp(b, want, wn) == 0);
    HXCHECK_EQ_INT(hxq_get(db, "key", 3, got, sizeof got, &gn), HXQ_OK);
    HXCHECK(gn == 3 && memcmp(got, "abc", 3) == 0);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

HXTEST(chained_golden)
{
    hxq_crypto c = counting_key();
    hxq_options o;
    hxq_db *db = NULL;
    hxq_storage ram;
    uint8_t b[1024], want[1024], got[8];
    uint64_t n = 0;
    uint32_t gn = 0;
    size_t wn = unhex(golden_chained, want);
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &ram), HXQ_OK);
    hxq_options_init(&o);
    o.storage = &ram;
    o.crypto = &c;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXCHECK_EQ_UINT(hxq__db_major(db), 13);
    HXREQUIRE_EQ_INT(hxq_put(db, "key", 3, "abc", 3), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "k2", 2, "de", 2), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    HXREQUIRE_EQ_INT(ram.size(ram.ctx, &n), 0);
    HXREQUIRE_EQ_UINT(n, wn);
    HXREQUIRE_EQ_INT(ram.read(ram.ctx, 0, b, (size_t)n), 0);
    HXCHECK(memcmp(b, want, wn) == 0);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
    /* and read, every record checked */
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &ram), HXQ_OK);
    HXREQUIRE_EQ_INT(ram.append(ram.ctx, want, wn, &n), 0);
    o.flags = HXQ_OPEN_CHECK_ALL;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(db, "k2", 2, got, sizeof got, &gn), HXQ_OK);
    HXCHECK(gn == 2 && memcmp(got, "de", 2) == 0);
    HXCHECK_EQ_INT(hxq_close(db), HXQ_OK);
}

HXTESTS_MAIN()
