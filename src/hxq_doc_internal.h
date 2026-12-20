/*
 * hxq_doc_internal.h - the documents layer's internals (Phase 3), built
 * only with -DHXQ_ENABLE_DOCS: a growable byte buffer, the CBOR subset
 * that documents are stored in, field paths, and JSON in and out.
 *
 * Documents are CBOR (RFC 8949) limited to: integers in [-2^63, 2^64-1],
 * byte strings, UTF-8 text, arrays, maps with text keys (no duplicates),
 * false, true, null, and floats; no tags, no undefined or other simple
 * values, no indefinite lengths, nesting at most max_depth deep. Stored
 * deterministically (RFC 8949 4.2.1): shortest heads, floats in the
 * shortest exact width (every NaN as f9 7e00), map keys sorted by their
 * encoded bytes.
 *
 * Floats assume IEEE 754 binary32 and binary64 (checked at compile time).
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQ_DOC_INTERNAL_H
#define HXQ_DOC_INTERNAL_H

#include "hxq_internal.h"
#include "hxq_doc.h"

#define HXQ_DOC_MAX_DEPTH 32 /* the default nesting limit */

/* ---- a growable byte buffer through the allocator ---------------------- */

typedef struct hxq_buf
{
    hxq_mem *mem;
    uint8_t *p;
    size_t n, cap;
    int nomem; /* a growth failed: every later put fails too */
} hxq_buf;

void hxq__buf_init(hxq_buf *b, hxq_mem *mem);
void hxq__buf_free(hxq_buf *b);
/* 0, or -1 when it cannot grow (then nothing is added, and b->nomem). */
int hxq__buf_put(hxq_buf *b, const void *d, size_t n);
int hxq__buf_byte(hxq_buf *b, uint8_t c);
/* Make room for n more bytes; 0 or -1. */
int hxq__buf_reserve(hxq_buf *b, size_t n);

/* UTF-8, strictly: no overlong forms, no surrogates, nothing past
 * U+10FFFF. The offset of the first bad byte, or n if there is none. */
size_t hxq__utf8_bad(const uint8_t *s, size_t n);

/* ---- CBOR -------------------------------------------------------------- */

/*
 * Check `in` (exactly one item, the whole n bytes) against the subset and
 * append its deterministic encoding to `out`. HXQ_E_INVALID for anything
 * outside the subset or malformed (*err_at: the input offset, if not
 * NULL), HXQ_E_NOMEM. On failure `out` is cut back to where it was.
 */
hxq_status hxq__cbor_canon(hxq_mem *mem, const uint8_t *in, size_t n,
                           uint32_t max_depth, hxq_buf *out, size_t *err_at);

/* A decoded head: major type 0..7, the additional info, its argument,
 * and how many bytes the head took. */
typedef struct hxq_chead
{
    uint8_t major, ai;
    uint64_t arg;
    size_t len;
} hxq_chead;

/* The head at p[0..n). HXQ_E_INVALID if cut short, reserved (ai 28-30)
 * or indefinite (ai 31). For floats (major 7, ai 25-27) arg holds the
 * raw bits. */
hxq_status hxq__cbor_head(const uint8_t *p, size_t n, hxq_chead *h);

/* The item at p[0..n) is how many bytes? HXQ_E_INVALID if it runs past n
 * or nests deeper than max_depth. (No other check: for checked data.) */
hxq_status hxq__cbor_size(const uint8_t *p, size_t n, uint32_t max_depth,
                          size_t *size);

/* A float's value from its head (ai 25, 26, 27). */
double hxq__cbor_float(const hxq_chead *h);

/* ---- field paths ------------------------------------------------------- */

/*
 * a.b.c, a.items[2], "odd.name".x, [0].a: names are unquoted (letters,
 * digits, _ $ - and any byte >= 0x80) or quoted ("..." with \" and \\),
 * indexes decimal (no leading zeros), at most 2^32 - 1.
 */
typedef struct hxq_pseg
{
    const uint8_t *name; /* NULL for an index */
    uint32_t len;
    uint32_t index;
} hxq_pseg;

typedef struct hxq_path
{
    uint32_t nseg;
    hxq_pseg *seg;  /* nseg of them, in the same block */
    size_t bytes;   /* the block's size, for free */
} hxq_path;

/* Parse; *out allocated (free with hxq__path_free). HXQ_E_INVALID with
 * *err_at (if not NULL) at the offending byte, HXQ_E_NOMEM. */
hxq_status hxq__path_parse(hxq_mem *mem, const char *text, size_t len,
                           hxq_path **out, size_t *err_at);
void hxq__path_free(hxq_mem *mem, hxq_path *path);

/* Find the value at `path` in the checked document doc[0..n): its offset
 * and size. HXQ_NOT_FOUND if a step is missing (or the wrong kind of
 * container), HXQ_E_INVALID if the document is malformed. */
hxq_status hxq__cbor_find(const uint8_t *doc, size_t n, const hxq_path *path,
                          size_t *at, size_t *size);

/* ---- JSON ---------------------------------------------------------------- */

/*
 * RFC 8259 text -> the deterministic CBOR of the same value, appended to
 * out. Integers (no fraction, no exponent) that fit int64, or uint64 when
 * not negative, become CBOR integers; other numbers doubles (a number
 * too large for one is invalid). Duplicate object keys are invalid.
 * HXQ_E_INVALID with *err_at, HXQ_E_NOMEM; `out` is cut back on failure.
 */
hxq_status hxq__json_to_cbor(hxq_mem *mem, const char *text, size_t len,
                             uint32_t max_depth, hxq_buf *out, size_t *err_at);

/*
 * CBOR (the subset) -> compact JSON, appended to out. Byte strings become
 * base64url text (no padding), NaN and infinities null, floats with an
 * integral value keep a ".0" (so they read back as floats); floats are
 * written in the fewest digits that read back exactly.
 */
hxq_status hxq__cbor_to_json(hxq_mem *mem, const uint8_t *doc, size_t n,
                             uint32_t max_depth, hxq_buf *out);

/* The shortest text (no NUL) that strtod reads back as d, d finite, into
 * buf (at least 32 bytes); its length. As JSON wants it: "-0.0", "1.0",
 * "1.5e+300", "0.001". */
size_t hxq__dtoa(double d, char *buf);

/* strtod on text[0..len) written with '.', whatever the locale: the value,
 * or HXQ_E_INVALID if it is not entirely a number. */
hxq_status hxq__strtod(hxq_mem *mem, const char *text, size_t len, double *out);

/* ---- comparing values (queries, order by) --------------------------------------- */

/* Value classes, in their sort order. */
enum
{
    HXQ_CL_NULL = 1, HXQ_CL_BOOL, HXQ_CL_NUM, HXQ_CL_TEXT, HXQ_CL_BYTES,
    HXQ_CL_ARRAY, HXQ_CL_MAP
};

/* The class of the item at p (a valid head). */
int hxq__cbor_class(const uint8_t *p);

/* Compare items a[0..an) and b[0..bn) (each exactly one item, as
 * hxq__cbor_size measured it): <0, 0, >0. A total order: by class, then
 * value (numbers exactly across integers and floats, NaN = NaN above all
 * else, -0.0 = 0; text and bytes bytewise then by length; arrays element
 * by element, maps entry by entry, then by count). */
int hxq__cbor_cmp(const uint8_t *a, size_t an, const uint8_t *b, size_t bn);

/* ---- the docs handle's insides (hxq_doc.c), for queries (hxq_query.c) ------------ */

#ifdef HXQ_ENABLE_DOCS /* hxq_doc.h declares hxq_docs only then */

typedef struct hxq__collection
{
    char *name;       /* a NUL-terminated copy */
    uint32_t len;
    uint64_t count;   /* documents */
    uint64_t next_id; /* for hxq_doc_insert; 0: none left */
    int has_meta;     /* hxq_coll_create wrote its 00 'm' key */
} hxq__collection;

struct hxq_docs
{
    hxq_db *db;
    hxq_mem *mem;
    hxq__collection *c;
    uint32_t n, cap;
    uint8_t *key;     /* max_key bytes: keys are built here */
    uint32_t max_key, max_value;
    hxq_buf buf;      /* the document being written or read */
    hxq_buf json;
    uint32_t cursors;
    uint32_t queries; /* hxq_query_new'd and not freed */
};

/* The collection called name: HXQ_E_INVALID (bad name), HXQ_NOT_FOUND. */
hxq_status hxq__docs_coll(hxq_docs *d, const char *name,
                          const hxq__collection **c);

/* Is key k[0..kl) a document of the collection name[0..nlen)? */
int hxq__docs_in_coll(const uint8_t *k, uint32_t kl, const char *name,
                      uint32_t nlen);

/* ---- the builders, for the QL (hxq_ql.c) ------------------------------------------ */

enum { HXQ__Q_CMP, HXQ__Q_IN, HXQ__Q_EXISTS };

/* hxq_q_cmp / hxq_q_in / hxq_q_exists (kind) with the path as text[0..plen);
 * a bad path is kept as HXQ_E_INVALID, and *path_err (if not NULL) gets
 * the offending byte. */
hxq_qn hxq__q_leaf(hxq_query *q, int kind, hxq_op op, const char *path,
                  size_t plen, const hxq_value *v, uint32_t n, size_t *path_err);

/* hxq_query_order with the path as text[0..plen). */
hxq_status hxq__query_order_n(hxq_query *q, const char *path, size_t plen,
                              int desc, size_t *path_err);

#endif /* HXQ_ENABLE_DOCS */

#endif /* HXQ_DOC_INTERNAL_H */
