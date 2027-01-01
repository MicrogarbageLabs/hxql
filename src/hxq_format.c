/*
 * hxq_format.c - the on-disk format v1: little-endian helpers, CRC32C, the
 * file header and the record header. Pure functions over byte buffers; no
 * I/O and no allocation. The layout is specified in docs/FORMAT.md.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_internal.h"

#include <string.h>

/* ---- little-endian ----------------------------------------------------- */

void hxq__put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

void hxq__put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

void hxq__put_u64(uint8_t *p, uint64_t v)
{
    hxq__put_u32(p, (uint32_t)v);
    hxq__put_u32(p + 4, (uint32_t)(v >> 32));
}

uint16_t hxq__get_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

uint32_t hxq__get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

uint64_t hxq__get_u64(const uint8_t *p)
{
    return (uint64_t)hxq__get_u32(p) | ((uint64_t)hxq__get_u32(p + 4) << 32);
}

/* ---- CRC32C (Castagnoli, reflected polynomial 0x82F63B78) --------------- */

static const uint32_t crc32c_table[256] = {
    0x00000000u, 0xF26B8303u, 0xE13B70F7u, 0x1350F3F4u, 0xC79A971Fu, 0x35F1141Cu,
    0x26A1E7E8u, 0xD4CA64EBu, 0x8AD958CFu, 0x78B2DBCCu, 0x6BE22838u, 0x9989AB3Bu,
    0x4D43CFD0u, 0xBF284CD3u, 0xAC78BF27u, 0x5E133C24u, 0x105EC76Fu, 0xE235446Cu,
    0xF165B798u, 0x030E349Bu, 0xD7C45070u, 0x25AFD373u, 0x36FF2087u, 0xC494A384u,
    0x9A879FA0u, 0x68EC1CA3u, 0x7BBCEF57u, 0x89D76C54u, 0x5D1D08BFu, 0xAF768BBCu,
    0xBC267848u, 0x4E4DFB4Bu, 0x20BD8EDEu, 0xD2D60DDDu, 0xC186FE29u, 0x33ED7D2Au,
    0xE72719C1u, 0x154C9AC2u, 0x061C6936u, 0xF477EA35u, 0xAA64D611u, 0x580F5512u,
    0x4B5FA6E6u, 0xB93425E5u, 0x6DFE410Eu, 0x9F95C20Du, 0x8CC531F9u, 0x7EAEB2FAu,
    0x30E349B1u, 0xC288CAB2u, 0xD1D83946u, 0x23B3BA45u, 0xF779DEAEu, 0x05125DADu,
    0x1642AE59u, 0xE4292D5Au, 0xBA3A117Eu, 0x4851927Du, 0x5B016189u, 0xA96AE28Au,
    0x7DA08661u, 0x8FCB0562u, 0x9C9BF696u, 0x6EF07595u, 0x417B1DBCu, 0xB3109EBFu,
    0xA0406D4Bu, 0x522BEE48u, 0x86E18AA3u, 0x748A09A0u, 0x67DAFA54u, 0x95B17957u,
    0xCBA24573u, 0x39C9C670u, 0x2A993584u, 0xD8F2B687u, 0x0C38D26Cu, 0xFE53516Fu,
    0xED03A29Bu, 0x1F682198u, 0x5125DAD3u, 0xA34E59D0u, 0xB01EAA24u, 0x42752927u,
    0x96BF4DCCu, 0x64D4CECFu, 0x77843D3Bu, 0x85EFBE38u, 0xDBFC821Cu, 0x2997011Fu,
    0x3AC7F2EBu, 0xC8AC71E8u, 0x1C661503u, 0xEE0D9600u, 0xFD5D65F4u, 0x0F36E6F7u,
    0x61C69362u, 0x93AD1061u, 0x80FDE395u, 0x72966096u, 0xA65C047Du, 0x5437877Eu,
    0x4767748Au, 0xB50CF789u, 0xEB1FCBADu, 0x197448AEu, 0x0A24BB5Au, 0xF84F3859u,
    0x2C855CB2u, 0xDEEEDFB1u, 0xCDBE2C45u, 0x3FD5AF46u, 0x7198540Du, 0x83F3D70Eu,
    0x90A324FAu, 0x62C8A7F9u, 0xB602C312u, 0x44694011u, 0x5739B3E5u, 0xA55230E6u,
    0xFB410CC2u, 0x092A8FC1u, 0x1A7A7C35u, 0xE811FF36u, 0x3CDB9BDDu, 0xCEB018DEu,
    0xDDE0EB2Au, 0x2F8B6829u, 0x82F63B78u, 0x709DB87Bu, 0x63CD4B8Fu, 0x91A6C88Cu,
    0x456CAC67u, 0xB7072F64u, 0xA457DC90u, 0x563C5F93u, 0x082F63B7u, 0xFA44E0B4u,
    0xE9141340u, 0x1B7F9043u, 0xCFB5F4A8u, 0x3DDE77ABu, 0x2E8E845Fu, 0xDCE5075Cu,
    0x92A8FC17u, 0x60C37F14u, 0x73938CE0u, 0x81F80FE3u, 0x55326B08u, 0xA759E80Bu,
    0xB4091BFFu, 0x466298FCu, 0x1871A4D8u, 0xEA1A27DBu, 0xF94AD42Fu, 0x0B21572Cu,
    0xDFEB33C7u, 0x2D80B0C4u, 0x3ED04330u, 0xCCBBC033u, 0xA24BB5A6u, 0x502036A5u,
    0x4370C551u, 0xB11B4652u, 0x65D122B9u, 0x97BAA1BAu, 0x84EA524Eu, 0x7681D14Du,
    0x2892ED69u, 0xDAF96E6Au, 0xC9A99D9Eu, 0x3BC21E9Du, 0xEF087A76u, 0x1D63F975u,
    0x0E330A81u, 0xFC588982u, 0xB21572C9u, 0x407EF1CAu, 0x532E023Eu, 0xA145813Du,
    0x758FE5D6u, 0x87E466D5u, 0x94B49521u, 0x66DF1622u, 0x38CC2A06u, 0xCAA7A905u,
    0xD9F75AF1u, 0x2B9CD9F2u, 0xFF56BD19u, 0x0D3D3E1Au, 0x1E6DCDEEu, 0xEC064EEDu,
    0xC38D26C4u, 0x31E6A5C7u, 0x22B65633u, 0xD0DDD530u, 0x0417B1DBu, 0xF67C32D8u,
    0xE52CC12Cu, 0x1747422Fu, 0x49547E0Bu, 0xBB3FFD08u, 0xA86F0EFCu, 0x5A048DFFu,
    0x8ECEE914u, 0x7CA56A17u, 0x6FF599E3u, 0x9D9E1AE0u, 0xD3D3E1ABu, 0x21B862A8u,
    0x32E8915Cu, 0xC083125Fu, 0x144976B4u, 0xE622F5B7u, 0xF5720643u, 0x07198540u,
    0x590AB964u, 0xAB613A67u, 0xB831C993u, 0x4A5A4A90u, 0x9E902E7Bu, 0x6CFBAD78u,
    0x7FAB5E8Cu, 0x8DC0DD8Fu, 0xE330A81Au, 0x115B2B19u, 0x020BD8EDu, 0xF0605BEEu,
    0x24AA3F05u, 0xD6C1BC06u, 0xC5914FF2u, 0x37FACCF1u, 0x69E9F0D5u, 0x9B8273D6u,
    0x88D28022u, 0x7AB90321u, 0xAE7367CAu, 0x5C18E4C9u, 0x4F48173Du, 0xBD23943Eu,
    0xF36E6F75u, 0x0105EC76u, 0x12551F82u, 0xE03E9C81u, 0x34F4F86Au, 0xC69F7B69u,
    0xD5CF889Du, 0x27A40B9Eu, 0x79B737BAu, 0x8BDCB4B9u, 0x988C474Du, 0x6AE7C44Eu,
    0xBE2DA0A5u, 0x4C4623A6u, 0x5F16D052u, 0xAD7D5351u,
};

uint32_t hxq__crc32c(uint32_t crc, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    crc = ~crc;
    while (n--)
        crc = crc32c_table[(crc ^ *p++) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}

/* ---- file header -------------------------------------------------------- */

static const uint8_t magic[8] = { 'H', 'X', 'Q', 'L', 'D', 'B', 0, 1 };
static const uint8_t sync_magic[8] = { 'H', 'X', 'Q', 'L', 'S', 'Y', 'N', 'C' };

void hxq__header_encode_enc(uint8_t out[HXQ_HEADER_SIZE], uint16_t major,
                            uint64_t epoch, int enc)
{
    memset(out, 0, HXQ_HEADER_SIZE);
    memcpy(out, magic, sizeof magic);
    hxq__put_u16(out + 8, major);
    hxq__put_u16(out + 10, major == 4 ? HXQ_FORMAT_MINOR : 0); /* 4.1, or x.0 */
    if (enc)
        hxq__put_u32(out + 12, HXQ_HDR_ENCRYPTED);
    /* flags (12..15) otherwise 0; 4.1 and 5.0: the epoch (16..23); reserved
     * (24..27) 0 */
    if (major >= 4)
        hxq__put_u64(out + 16, epoch);
    hxq__put_u32(out + 28, hxq__crc32c(0, out, 28));
}

void hxq__header_encode_epoch(uint8_t out[HXQ_HEADER_SIZE], uint16_t major,
                              uint64_t epoch)
{
    hxq__header_encode_enc(out, major, epoch,
                           major == HXQ_FORMAT_ENCRYPTED || major == HXQ_FORMAT_CHAINED);
}

void hxq__header_encode(uint8_t out[HXQ_HEADER_SIZE], uint16_t major)
{
    hxq__header_encode_epoch(out, major, 0);
}

hxq_status hxq__header_decode(const uint8_t in[HXQ_HEADER_SIZE], hxq_header *h)
{
    if (memcmp(in, magic, sizeof magic) != 0)
        return HXQ_E_CORRUPT;
    if (hxq__get_u32(in + 28) != hxq__crc32c(0, in, 28))
        return HXQ_E_CORRUPT;
    h->major = hxq__get_u16(in + 8);
    h->minor = hxq__get_u16(in + 10);
    h->flags = hxq__get_u32(in + 12);
    /* 4.1's epoch; an older minor's reserved bytes were 0 (and a reader of
     * any minor ignores them otherwise) */
    h->epoch = (h->major == 4 && h->minor >= 1) || h->major >= 5 ? hxq__get_u64(in + 16) : 0;
    if (h->major == 0)
        return HXQ_E_CORRUPT;
    if (h->major > HXQ_FORMAT_MAJOR_MAX)
        return HXQ_E_FORMAT;
    /* 11.0 and 13.0 are encrypted, and say so (an older major's flags are ignored);
     * 12.0 says whether it is */
    h->enc = h->major >= HXQ_FORMAT_ENCRYPTED && (h->flags & HXQ_HDR_ENCRYPTED);
    if ((h->major == HXQ_FORMAT_ENCRYPTED || h->major == HXQ_FORMAT_CHAINED) && !h->enc)
        return HXQ_E_CORRUPT;
    return HXQ_OK;
}

/* ---- records ------------------------------------------------------------ */

static uint32_t record_crc(const uint8_t *hdr, const void *key, uint32_t klen,
                           const void *val, uint32_t vlen)
{
    uint32_t crc = hxq__crc32c(0, hdr, 16);
    crc = hxq__crc32c(crc, key, klen);
    return hxq__crc32c(crc, val, vlen);
}

hxq_status hxq__record_encode(uint8_t out[HXQ_RECORD_HEADER_SIZE], uint8_t op,
                              const void *key, uint32_t klen,
                              const void *val, uint32_t vlen)
{
    return hxq__record_encode_txn(out, op, 0, key, klen, val, vlen);
}

hxq_status hxq__record_encode_txn(uint8_t out[HXQ_RECORD_HEADER_SIZE], uint8_t op,
                                  uint64_t txn, const void *key, uint32_t klen,
                                  const void *val, uint32_t vlen)
{
    return hxq__record_encode_flags(out, op, 0, txn, key, klen, val, vlen);
}

uint32_t hxq__flags_min_vlen(uint8_t flags)
{
    return ((flags & HXQ_REC_COMPRESSED) ? 4u : 0u) +
           ((flags & HXQ_REC_EXPIRES) ? (uint32_t)HXQ_EXPIRY_SIZE : 0u);
}

hxq_status hxq__record_encode_flags(uint8_t out[HXQ_RECORD_HEADER_SIZE], uint8_t op,
                                    uint8_t flags, uint64_t txn, const void *key,
                                    uint32_t klen, const void *val, uint32_t vlen)
{
    return hxq__record_encode_pre(out, op, flags, txn, key, klen, NULL, 0, val, vlen);
}

hxq_status hxq__record_encode_pre(uint8_t out[HXQ_RECORD_HEADER_SIZE], uint8_t op,
                                  uint8_t flags, uint64_t txn, const void *key, uint32_t klen,
                                  const void *pre, uint32_t prelen, const void *val,
                                  uint32_t vlen)
{
    uint64_t total = (uint64_t)prelen + vlen;
    uint32_t crc;
    if ((op != HXQ_OP_PUT && op != HXQ_OP_DELETE) || klen == 0 ||
        klen > HXQ_MAX_KEY_CAP || total > HXQ_MAX_VALUE_CAP || !key ||
        (vlen && !val) || (prelen && !pre) || (op == HXQ_OP_DELETE && total != 0) ||
        (flags & ~(HXQ_REC_COMPRESSED | HXQ_REC_EXPIRES)) ||
        (flags && (op != HXQ_OP_PUT || total < hxq__flags_min_vlen(flags))))
        return HXQ_E_INVALID;
    out[0] = op;
    out[1] = flags;
    hxq__put_u16(out + 2, (uint16_t)klen);
    hxq__put_u32(out + 4, (uint32_t)total);
    hxq__put_u64(out + 8, txn);
    crc = record_crc(out, key, klen, pre, prelen);
    hxq__put_u32(out + 16, hxq__crc32c(crc, val, vlen));
    return HXQ_OK;
}

hxq_status hxq__record_decode(const uint8_t in[HXQ_RECORD_HEADER_SIZE],
                              uint16_t major, uint32_t max_key,
                              uint32_t max_value, uint64_t remaining,
                              hxq_record *r)
{
    return hxq__record_decode_enc(in, major,
                                  major == HXQ_FORMAT_ENCRYPTED || major == HXQ_FORMAT_CHAINED,
                                  max_key, max_value, remaining, r);
}

hxq_status hxq__record_decode_enc(const uint8_t in[HXQ_RECORD_HEADER_SIZE],
                                  uint16_t major, int enc, uint32_t max_key,
                                  uint32_t max_value, uint64_t remaining,
                                  hxq_record *r)
{
    uint32_t own;
    if (remaining < HXQ_RECORD_HEADER_SIZE)
        return HXQ_E_CORRUPT;
    r->op = in[0];
    r->flags = in[1];
    r->klen = hxq__get_u16(in + 2);
    r->vlen = hxq__get_u32(in + 4);
    r->txn = hxq__get_u64(in + 8);
    r->crc = hxq__get_u32(in + 16);
    /* encrypted: a PUT's, a DELETE's and a CHECKPOINT's value ends with a
     * nonce and a tag */
    r->seal = enc && (r->op == HXQ_OP_PUT || r->op == HXQ_OP_DELETE ||
                      r->op == HXQ_OP_CHECKPOINT ||
                      (major >= HXQ_FORMAT_CHAINED &&
                       (r->op == HXQ_OP_SYNC || r->op == HXQ_OP_COMMIT)))
                  ? HXQ_SEAL
                  : 0;
    if (r->vlen < r->seal)
        return HXQ_E_CORRUPT;

    /* 5.0: one flag, on a PUT, whose value starts with its length; 6.0:
     * another, whose value starts with its expiry (then the rest) */
    if (r->flags != 0) {
        uint8_t known = major >= HXQ_FORMAT_EXPIRY      ? HXQ_REC_COMPRESSED | HXQ_REC_EXPIRES
                        : major >= HXQ_FORMAT_COMPRESSED ? HXQ_REC_COMPRESSED
                                                         : 0;
        if ((r->flags & ~known) || r->op != HXQ_OP_PUT ||
            r->vlen - r->seal < hxq__flags_min_vlen(r->flags))
            return HXQ_E_CORRUPT;
    }
    if (r->op == HXQ_OP_KEY) {
        if (!enc || r->klen != 0 || r->txn != 0 ||
            r->vlen != HXQ_KEY_VALUE_SIZE || remaining < HXQ_KEY_SIZE)
            return HXQ_E_CORRUPT;
        return HXQ_OK;
    }
    if (r->op == HXQ_OP_SYNC) {
        if (major < 2 || r->klen != 0 || r->txn != 0 ||
            r->vlen != hxq__sync_size(major) - HXQ_RECORD_HEADER_SIZE ||
            remaining < hxq__sync_size(major))
            return HXQ_E_CORRUPT;
        return HXQ_OK; /* fixed size: the handle's limits do not apply */
    }
    if (r->op == HXQ_OP_CHECKPOINT) {
        if (major < 4 || r->klen != 0 || r->txn != 0 || r->vlen < HXQ_CKPT_FIXED + r->seal ||
            r->vlen > HXQ_MAX_VALUE_CAP ||
            (uint64_t)HXQ_RECORD_HEADER_SIZE + r->vlen > remaining)
            return HXQ_E_CORRUPT;
        return HXQ_OK; /* the handle's limits do not apply */
    }
    if (r->op == HXQ_OP_COMMIT) {
        if (major < 3 || r->klen != 0 || r->vlen != HXQ_COMMIT_VALUE_SIZE + r->seal ||
            r->txn == 0 || remaining < (uint64_t)HXQ_COMMIT_SIZE + r->seal)
            return HXQ_E_CORRUPT;
        return HXQ_OK;
    }
    if (r->op != HXQ_OP_PUT && r->op != HXQ_OP_DELETE)
        return HXQ_E_CORRUPT;
    /* the value as it was given: without the seal, or the expiry before it */
    own = r->vlen - r->seal - ((r->flags & HXQ_REC_EXPIRES) ? HXQ_EXPIRY_SIZE : 0);
    if (r->klen == 0 || own > HXQ_MAX_VALUE_CAP ||
        (r->op == HXQ_OP_DELETE && r->vlen != r->seal))
        return HXQ_E_CORRUPT;
    /* 64-bit sums: klen + vlen + 20 is at most 2^30 + 2^16 + 20 + 28 + 8 */
    if ((uint64_t)HXQ_RECORD_HEADER_SIZE + r->klen + r->vlen > remaining)
        return HXQ_E_CORRUPT;
    if (r->klen > max_key || own > max_value)
        return HXQ_E_TOO_LARGE;
    return HXQ_OK;
}

hxq_status hxq__record_verify(const uint8_t in[HXQ_RECORD_HEADER_SIZE],
                              const hxq_record *r, const void *key,
                              const void *val)
{
    if (record_crc(in, key, r->klen, val, r->vlen) != r->crc)
        return HXQ_E_CORRUPT;
    return HXQ_OK;
}

/* ---- sync markers (format 2) --------------------------------------------- */

size_t hxq__sync_size(uint16_t major)
{
    return major >= HXQ_FORMAT_CHAINED ? HXQ_SYNC13_SIZE
           : major >= 4                ? HXQ_SYNC4_SIZE
                                       : HXQ_SYNC_SIZE;
}

void hxq__sync_encode_m(uint8_t *out, uint16_t major, uint64_t at, uint64_t ckpt)
{
    size_t vlen = hxq__sync_size(major) - HXQ_RECORD_HEADER_SIZE;
    uint8_t *val = out + HXQ_RECORD_HEADER_SIZE;
    memset(out, 0, hxq__sync_size(major));
    out[0] = HXQ_OP_SYNC;
    hxq__put_u32(out + 4, (uint32_t)vlen);
    memcpy(val, sync_magic, sizeof sync_magic);
    hxq__put_u64(val + 8, at);
    if (major >= 4)
        hxq__put_u64(val + 16, ckpt);
    hxq__put_u32(out + 16, record_crc(out, NULL, 0, val, (uint32_t)vlen));
}

/* rec (size bytes, sealed) with in's seal, and its CRC again. */
static void as_sealed(uint8_t *rec, const uint8_t *in, size_t size)
{
    memcpy(rec + size - HXQ_SEAL, in + size - HXQ_SEAL, HXQ_SEAL);
    hxq__put_u32(rec + 16, record_crc(rec, NULL, 0, rec + HXQ_RECORD_HEADER_SIZE,
                                      (uint32_t)(size - HXQ_RECORD_HEADER_SIZE)));
}

hxq_status hxq__sync_check_m(const uint8_t *in, uint16_t major, uint64_t at,
                             uint64_t *ckpt)
{
    uint8_t want[HXQ_SYNC_MAX_SIZE];
    uint64_t c = major >= 4 ? hxq__get_u64(in + HXQ_RECORD_HEADER_SIZE + 16) : 0;
    hxq__sync_encode_m(want, major, at, c);
    if (major >= HXQ_FORMAT_CHAINED)
        as_sealed(want, in, HXQ_SYNC13_SIZE);
    if (memcmp(in, want, hxq__sync_size(major)) != 0)
        return HXQ_E_CORRUPT;
    if (ckpt)
        *ckpt = c;
    return HXQ_OK;
}

void hxq__sync_encode(uint8_t out[HXQ_SYNC_SIZE], uint64_t at)
{
    hxq__sync_encode_m(out, 3, at, 0);
}

hxq_status hxq__sync_check(const uint8_t in[HXQ_SYNC_SIZE], uint64_t at)
{
    return hxq__sync_check_m(in, 3, at, NULL);
}

/* ---- transaction commits (format 3) ------------------------------------------ */

size_t hxq__commit_size(uint16_t major)
{
    return major >= HXQ_FORMAT_CHAINED ? HXQ_COMMIT_MAX_SIZE : HXQ_COMMIT_SIZE;
}

void hxq__commit_encode_m(uint8_t *out, uint16_t major, uint64_t txn, uint64_t first)
{
    size_t size = hxq__commit_size(major);
    uint32_t vlen = (uint32_t)(size - HXQ_RECORD_HEADER_SIZE);
    uint8_t *val = out + HXQ_RECORD_HEADER_SIZE;
    memset(out, 0, size);
    out[0] = HXQ_OP_COMMIT;
    hxq__put_u32(out + 4, vlen);
    hxq__put_u64(out + 8, txn);
    hxq__put_u64(val, first);
    hxq__put_u32(out + 16, record_crc(out, NULL, 0, val, vlen));
}

hxq_status hxq__commit_check_m(const uint8_t *in, uint16_t major, uint64_t txn, uint64_t first)
{
    uint8_t want[HXQ_COMMIT_MAX_SIZE];
    hxq__commit_encode_m(want, major, txn, first);
    if (major >= HXQ_FORMAT_CHAINED)
        as_sealed(want, in, HXQ_COMMIT_MAX_SIZE);
    return memcmp(in, want, hxq__commit_size(major)) == 0 ? HXQ_OK : HXQ_E_CORRUPT;
}

void hxq__commit_encode(uint8_t out[HXQ_COMMIT_SIZE], uint64_t txn, uint64_t first)
{
    hxq__commit_encode_m(out, 3, txn, first);
}

hxq_status hxq__commit_check(const uint8_t in[HXQ_COMMIT_SIZE], uint64_t txn,
                             uint64_t first)
{
    return hxq__commit_check_m(in, 3, txn, first);
}
