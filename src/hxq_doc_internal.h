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

/* d as a CBOR float in the shortest width that holds it exactly, into
 * out (9 bytes at most): how many bytes. Every NaN is f9 7e00. */
size_t hxq__cbor_float_bytes(double d, uint8_t *out);

/* Append the shortest head for major / arg (b->nomem on failure). */
void hxq__cbor_put_head(hxq_buf *b, uint8_t major, uint64_t arg);

/* The item at p[0..n) is how many bytes? HXQ_E_INVALID if it runs past n
 * or nests deeper than max_depth. (No other check: for checked data.) */
hxq_status hxq__cbor_size(const uint8_t *p, size_t n, uint32_t max_depth,
                          size_t *size);

/* A float's value from its head (ai 25, 26, 27). */
double hxq__cbor_float(const hxq_chead *h);

/* ---- field paths ------------------------------------------------------- */

/*
 * a.b.c, a.items[2], "odd.name".x, [0].a, tags[*]: names are unquoted
 * (letters, digits, _ $ - and any byte >= 0x80) or quoted ("..." with \"
 * and \\), indexes decimal (no leading zeros), at most 2^32 - 1, and [*]
 * each element (milestone 55: only filters take it).
 */
typedef struct hxq_pseg
{
    const uint8_t *name; /* NULL for an index, or [*] */
    uint32_t len;
    uint32_t index;
    int star;            /* [*] */
} hxq_pseg;

typedef struct hxq_path
{
    uint32_t nseg;
    uint32_t nstar; /* its [*] steps */
    int elem;       /* written with @ first: of an array's element (nseg 0:
                       the element itself) */
    hxq_pseg *seg;  /* nseg of them, in the same block */
    size_t bytes;   /* the block's size, for free */
} hxq_path;

/* Parse; *out allocated (free with hxq__path_free). HXQ_E_INVALID with
 * *err_at (if not NULL) at the offending byte, HXQ_E_NOMEM. */
hxq_status hxq__path_parse(hxq_mem *mem, const char *text, size_t len,
                           hxq_path **out, size_t *err_at);
/* The same, and @ (the element), @.a, @[0]: a filter's paths. */
hxq_status hxq__path_parse_elem(hxq_mem *mem, const char *text, size_t len,
                                hxq_path **out, size_t *err_at);
void hxq__path_free(hxq_mem *mem, hxq_path *path);

/* Where the first [*] of a path's text is (the '['), or (size_t)-1. */
size_t hxq__path_star_at(const char *text, size_t len);

/* Find the value at `path` (no [*]) in the checked document doc[0..n): its
 * offset and size. HXQ_NOT_FOUND if a step is missing (or the wrong kind
 * of container), HXQ_E_INVALID if the document is malformed. */
hxq_status hxq__cbor_find(const uint8_t *doc, size_t n, const hxq_path *path,
                          size_t *at, size_t *size);

/* Each value `path` reaches in doc[0..n) ([*]: each element of an array;
 * a step into anything else reaches nothing): fn(ctx, at, size) for each,
 * in document order, until it returns nonzero (then *stopped). HXQ_E_INVALID
 * if the document is malformed. */
hxq_status hxq__cbor_each(const uint8_t *doc, size_t n, const hxq_path *path,
                          int (*fn)(void *ctx, size_t at, size_t size), void *ctx,
                          int *stopped);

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

/* ---- aggregates' arithmetic (hxq_agg.c) ----------------------------------------- */

/*
 * An exact sum of numbers (CBOR items), whatever their order: integers in
 * a 192-bit two's complement total, finite doubles in a fixed point one
 * (made at the first double) of HXQ_XSUM_WORDS words in units of 2^-1074.
 */
#define HXQ_XSUM_WORDS 36

typedef struct hxq_xsum
{
    uint64_t i[3];   /* the integers' total */
    uint64_t *big;   /* the doubles' total (NULL: none yet) */
    uint64_t n;      /* numbers added */
    uint8_t flt;     /* a double among them */
    uint8_t nan, pinf, ninf;
} hxq_xsum;

void hxq__xsum_init(hxq_xsum *x);
void hxq__xsum_free(hxq_mem *mem, hxq_xsum *x);
/* Add the item if it is a number (HXQ_NOT_FOUND if not); HXQ_E_NOMEM
 * leaves x as it was. */
hxq_status hxq__xsum_add(hxq_mem *mem, hxq_xsum *x, const uint8_t *item, size_t n);
/* The sum: 0 and *si (the exact total is an integer that fits int64), 1
 * and *ui (one that fits uint64), or 2 and *d: the exact total rounded
 * once, to nearest, ties to even (NaN for any NaN or both infinities). It
 * does not depend on whether 1 was written 1 or 1.0. */
int hxq__xsum_result(const hxq_xsum *x, int64_t *si, uint64_t *ui, double *d);
/* The exact mean, rounded once (x->n > 0). */
double hxq__xsum_mean(const hxq_xsum *x);

/* d as hxql writes a number it computed: an integer when it is integral
 * and fits int64 or uint64, else a double. */
void hxq__put_number(hxq_buf *b, double d);
/* Expressions' arithmetic (src/hxq_expr.c), on numbers as CBOR items:
 * a op b (hxq_arith), -a, and the functions HXQ_FN_ABS to HXQ_FN_TRUNC.
 * 0: the result, exact or the nearest double, in out[0..*on) (9 bytes at
 * most); 1: missing (an operand that is no number, x / 0, x % 0). */
int hxq__num_arith(int op, const uint8_t *a, size_t an, const uint8_t *b, size_t bn,
                   uint8_t *out, size_t *on);
int hxq__num_neg(const uint8_t *a, size_t an, uint8_t *out, size_t *on);
int hxq__num_round(int fn, const uint8_t *a, size_t an, uint8_t *out, size_t *on);

/* The canonical form of a value: every number as hxq__put_number writes
 * it, inside arrays and maps too, in the deterministic encoding; equal
 * values (as hxq__cbor_cmp compares them) have the same bytes. */
hxq_status hxq__cbor_canon_value(hxq_mem *mem, const uint8_t *item, size_t n, hxq_buf *out);

/* ---- the docs handle's insides (hxq_doc.c), for queries (hxq_query.c) ------------ */

#ifdef HXQ_ENABLE_DOCS /* hxq_doc.h declares hxq_docs only then */

/* ---- secondary indexes (hxq_dindex.c) ------------------------------------------- */

/*
 * An index orders a collection's documents by the values at its paths
 * (one to HXQ_IX_PATHS; several from format 9.0): an entry is each path's
 * 16-byte key in turn, a key that preserves the order of values (as order
 * by orders them, missing first; equal values have equal keys, but unequal
 * values may share one), and the document's record offset. Kept in memory
 * in hxds' AVL tree, built when first needed.
 */
#define HXQ_IKEY 16 /* one path's key */
#define HXQ_IX_PATHS 4 /* an index's paths, at most */
#define HXQ_IKEY_MAX (HXQ_IX_PATHS * HXQ_IKEY)
#define HXQ_MAX_INDEXES 32 /* per collection */

typedef struct hxq__dix hxq__dix;

typedef struct hxq__ixpos
{
    uint32_t node; /* a tree cursor; HXDS_TREE_NIL: the end */
} hxq__ixpos;

/* The key of a value (item: one CBOR item, or NULL for missing). */
void hxq__ikey_item(const uint8_t *item, uint8_t k[HXQ_IKEY]);
/* The value whose key is k, when the key says it: 1, its canonical CBOR in
 * v[0..*n) (*n 0: missing), a double in 8 bytes. 0: several values have this
 * key (text and bytes over 14 bytes, arrays, maps, numbers of 2^53 and more
 * in size, infinities), and only the document has it. */
#define HXQ_IVAL_MAX 16
int hxq__ikey_value(const uint8_t k[HXQ_IKEY], uint8_t v[HXQ_IVAL_MAX], size_t *n);
/* The key of the value at path in a document; HXQ_E_INVALID if malformed. */
hxq_status hxq__ikey_doc(const uint8_t *doc, size_t n, const hxq_path *path,
                         uint8_t k[HXQ_IKEY]);

/* Keys are hxq__dix_width(x) bytes (16 a path). The first entry whose key
 * is >= k (upper: > k); the end if none. */
hxq__ixpos hxq__dix_lower(const hxq__dix *x, const uint8_t *k);
hxq__ixpos hxq__dix_upper(const hxq__dix *x, const uint8_t *k);
/* The entry at pos: its key into k (the width), and *off; 0 at the end. */
int hxq__dix_at(const hxq__dix *x, hxq__ixpos pos, uint8_t *k, uint64_t *off);
size_t hxq__dix_width(const hxq__dix *x);
void hxq__dix_next(const hxq__dix *x, hxq__ixpos *pos);
/* Step back; 0 (pos unchanged) at the first entry. */
int hxq__dix_prev(const hxq__dix *x, hxq__ixpos *pos);
size_t hxq__dix_count(const hxq__dix *x);

typedef struct hxq__cindex
{
    char *text;       /* the declaration, NUL-terminated: its parts as
                         written, joined by ", ", then " where " and its
                         filter if it has one */
    size_t tlen;
    size_t at[HXQ_IX_PATHS], len[HXQ_IX_PATHS]; /* each part in text */
    size_t wat, wlen; /* the filter in text (wlen 0: none) */
    hxq_path *path[HXQ_IX_PATHS]; /* path[0..np): a part's path, or NULL: */
    int32_t node[HXQ_IX_PATHS];   /* an expression (12.0), that node of q */
    uint32_t np;
    hxq_query *q;     /* the expressions and the filter (its root); NULL:
                         neither */
    int unique;       /* (format 9.0) */
    int multi;        /* a path has [*] (format 10.0): an entry per value */
    int part;         /* it has a filter (12.0): entries only for the
                         documents that satisfy it */
    hxq__dix *ix;     /* NULL until built */
    int loaded;       /* ix came from a checkpoint's saved entries */
    hxq__dix *mapped; /* ix at the offsets of a compaction's copy, while
                         it finishes (NULL: none) */
} hxq__cindex;

typedef struct hxq__collection
{
    char *name;       /* a NUL-terminated copy */
    uint32_t len;
    uint64_t count;   /* documents */
    uint64_t next_id; /* for hxq_doc_insert; 0: none left */
    int has_meta;     /* hxq_coll_create wrote its 00 'm' key */
    int touched;      /* written in the open transaction */
    hxq__cindex *ix;  /* declared indexes: NULL, or room for HXQ_MAX_INDEXES */
    uint32_t nix, cix;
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
    hxq_buf old;      /* the document a write replaces (index upkeep) */
    hxq_buf other;    /* another document a unique index's check reads */
    uint8_t *ikeys;   /* 2 * HXQ_MAX_INDEXES keys: old and new, per index */
    hxq_buf mk;       /* ... a multikey index's: old ones, then new ones */
    int txn;          /* a transaction is open */
    hxq__collection *saved; /* the collections as they were at its begin */
    uint32_t nsaved;
    int stale;        /* a refresh moved the store on, and learning the
                         collections again ran out of memory: every call
                         tries again first */
    hxq_buf sect;     /* the section for the store's checkpoints */
    uint32_t dsnaps;  /* document snapshots open (hxq_docs_close waits) */
};

/* A document snapshot: a key-value snapshot, and the collections as they
 * were when it was taken (their indexes declared, never built). */
struct hxq_dsnap
{
    hxq_docs *d;
    hxq_snap *kv;
    hxq__collection *c;
    uint32_t n;
    uint32_t cursors; /* its cursors open (hxq_dsnap_close waits) */
};

/* The snapshot's collection called name; HXQ_NOT_FOUND if it had none. */
hxq_status hxq__dsnap_coll(hxq_dsnap *s, const char *name, const hxq__collection **c);
/* Every document key of a collection in the snapshot, in key order. */
hxq_status hxq__dsnap_iter(hxq_dsnap *s, const char *name, uint32_t nlen, hxq_iter **it);
/* ... only those that writes have changed since (as they were then). */
hxq_status hxq__dsnap_changed_iter(hxq_dsnap *s, const char *name, uint32_t nlen,
                                   hxq_iter **it);

/* Free every index of collection c (declared and built). */
void hxq__docs_ix_free(hxq_docs *d, hxq__collection *c);
/* Forget every built index (records moved): they are built again when
 * next needed. */
void hxq__docs_ix_unbuild(hxq_docs *d);
void hxq__docs_ix_unbuild_one(hxq_docs *d, hxq__cindex *x);
/* Build c's declared indexes that are not built. */
hxq_status hxq__docs_ix_build(hxq_docs *d, hxq__collection *c);
/* Build x->ix (unbuilt) from c's documents, by x's paths (x need not be
 * one of c's yet). */
hxq_status hxq__docs_ix_build_one(hxq_docs *d, const hxq__collection *c, hxq__cindex *x);
/* Unique indexes (milestone 54): HXQ_E_EXISTS if two documents in x (built)
 * have one value at its paths, none missing (the query's equality). A put
 * through hxq__docs_ix_prepare builds its collection's unique indexes and
 * is HXQ_E_EXISTS if it would give another document's value. */
hxq_status hxq__docs_ix_dups(hxq_docs *d, const hxq__cindex *x);
/* For an update's check of its unique values before it writes (hxq_update.c):
 * build c's unique indexes that are not built; is a path's value missing in
 * key k of np paths; do documents a and b have equal values at x's paths;
 * an index of entries of its own (put: HXQ_E_NOMEM leaves it as it was). */
hxq_status hxq__docs_ix_build_unique(hxq_docs *d, hxq__collection *c);
int hxq__ikey_missing(const uint8_t *k, uint32_t np);
hxq_status hxq__ix_same_values(const hxq__cindex *x, const uint8_t *a, size_t an,
                               const uint8_t *b, size_t bn, int *same);
hxq__dix *hxq__dix_new(hxq_mem *mem, size_t width);
void hxq__dix_free(hxq_mem *mem, hxq__dix *x);
hxq_status hxq__dix_put(hxq_mem *mem, hxq__dix *x, const uint8_t *k, uint64_t off);
/* Through a compaction (milestone 45): while the store writes the copy's
 * checkpoint, x->mapped is x->ix at the copy's offsets (replacing any
 * there), or NULL if an entry does not map (HXQ_OK still) or memory ran
 * out (HXQ_E_NOMEM). Mapped indexes exist only within the call that
 * finishes a compaction: take: after the switch, each index becomes its
 * mapped one (unbuilt if none); drop: the mapped ones go. */
hxq_status hxq__docs_ix_map(hxq_docs *d, const hxq__collection *c, hxq__cindex *x);
void hxq__docs_ix_take_mapped(hxq_docs *d);
void hxq__docs_ix_drop_mapped(hxq_docs *d);
/* c's i-th index (built) against one built from the documents now:
 * HXQ_E_CORRUPT if they differ. */
hxq_status hxq__docs_ix_check(hxq_docs *d, hxq__collection *c, uint32_t i);
/* Declarations. decl: x (zeroed by the caller) from text[0..len), one
 * path or a list of 1 to HXQ_IX_PATHS separated by commas (blanks around
 * them allowed): HXQ_E_INVALID (*err_at the offending byte, if not NULL),
 * HXQ_E_TOO_LARGE for too many paths. A part may be an expression, and
 * "where" and a filter may follow the last (12.0). decl_cbor: x from the CBOR
 * item at p[0..n) (a text string, one path; or, format 9.0, a map {"paths":
 * [text, ...], "where": text (12.0, if it has one), "unique": bool}), *used
 * its bytes; HXQ_E_CORRUPT if it is not one. decl_put: x's item appended
 * to b (a text string for one path, not unique; the map else). decl_free:
 * what decl made. same: the same parts in the same order, and filter. */
hxq_status hxq__ix_decl(hxq_docs *d, const char *text, size_t len, hxq__cindex *x,
                        size_t *err_at);
hxq_status hxq__ix_decl_cbor(hxq_docs *d, const uint8_t *p, size_t n, size_t *used,
                             hxq__cindex *x);
void hxq__ix_decl_put(const hxq__cindex *x, hxq_buf *b);
void hxq__ix_decl_free(hxq_mem *mem, hxq__cindex *x);
int hxq__ix_same(const hxq__cindex *a, const hxq__cindex *b);
/* Does a document have entries in x (it satisfies its filter, if any)? */
hxq_status hxq__ix_holds(const hxq__cindex *x, const uint8_t *doc, size_t n, int *holds);
/* Is the declaration a map (9.0: several paths, or unique; 12.0)? */
int hxq__ix_wide(const hxq__cindex *x);
/* The keys of a document's values at x's parts: 16 bytes each, into k (its
 * filter not asked). HXQ_E_INVALID (malformed), HXQ_E_NOMEM (an expression's). */
hxq_status hxq__ikeys_doc(const uint8_t *doc, size_t n, const hxq__cindex *x, uint8_t *k);
/* The keys of a document's entries in x, appended to b in order, each
 * once: one (as hxq__ikeys_doc), or for a multikey index one for each
 * distinct key of the values its [*] path reaches (one with that path
 * missing if none); none if x's filter does not hold. *count of them; b as it was on a failure (HXQ_E_NOMEM,
 * HXQ_E_INVALID). */
hxq_status hxq__ikeys_all(const uint8_t *doc, size_t n, const hxq__cindex *x, hxq_buf *b,
                          size_t *count);
/* Read c's metadata value (at open). HXQ_E_CORRUPT if it is not one. */
hxq_status hxq__docs_ix_meta(hxq_docs *d, hxq__collection *c, const uint8_t *v,
                             size_t n);

/* Index upkeep around a document write (key: the document's KV key):
 * prepare (reads the old document, works out the keys, makes room) before
 * the write; nothing changed if it fails. apply after the write succeeded:
 * it cannot fail. newdoc NULL: a delete. */
typedef struct hxq__ixchange
{
    int any;      /* some index is built */
    int had_old;
    uint64_t old_off;
    /* a multikey index i: its old keys (nold[i]), then its new ones, at
     * d->mk.p + mat[i] */
    size_t mat[HXQ_MAX_INDEXES], nold[HXQ_MAX_INDEXES], nnew[HXQ_MAX_INDEXES];
} hxq__ixchange;
hxq_status hxq__docs_ix_prepare(hxq_docs *d, hxq__collection *c,
                                const uint8_t *key, uint32_t klen,
                                const uint8_t *newdoc, size_t newn,
                                hxq__ixchange *ch);
void hxq__docs_ix_apply(hxq_docs *d, hxq__collection *c, const uint8_t *key,
                        uint32_t klen, int put, const hxq__ixchange *ch);

/* A record of c's moved from old_off to new_off (either HXQ_NOTE_NONE:
 * new, or deleted): its built indexes follow. A failure (NOMEM, a read)
 * may leave them part done: the caller then learns everything again. */
hxq_status hxq__docs_ix_move(hxq_docs *d, hxq__collection *c, uint64_t old_off,
                             uint64_t new_off);

/* Saved in a checkpoint's section (7.0): an index's entries appended to
 * b, each its key (16 bytes a path) then its record offset (u64 LE), in
 * order; and
 * an index built again from n bytes of them into x (unbuilt before).
 * HXQ_E_CORRUPT (nothing built) for entries out of order, or offsets
 * outside [the header, limit). */
void hxq__docs_ix_save(const hxq__dix *x, hxq_buf *b);
hxq_status hxq__docs_ix_load(hxq_docs *d, hxq__cindex *x, const uint8_t *e, size_t n,
                             uint64_t limit);

/* For tests: the cursor's plan. The index's paths (NULL: no index), *mode
 * (0 stream, 1 sorted, 2 grouped by the index; an aggregate query's: 3
 * every candidate read, 4 min or max from an index's end, 5 rows in an
 * index's order, 6 count(*) from the collection's count, 7 count(distinct
 * p) a run of an index at a time), *ranges of keys. */
const char *hxq__cursor_plan(const hxq_cursor *c, int *mode, uint32_t *ranges);
/* ... Is its query answered from an index's keys (covered), and how many
 * documents an aggregate's cursor has read so far, how many entries it took
 * from their keys alone. */
int hxq__cursor_covered(const hxq_cursor *c, uint64_t *docs, uint64_t *keys);

/* n bytes for hxq_doc_free (NULL: no memory). */
uint8_t *hxq__doc_block(hxq_docs *d, size_t n);

/* Do two parsed paths name the same value? */
int hxq__path_eq(const hxq_path *a, const hxq_path *b);
/* The same for n steps. */
int hxq__segs_eq(const hxq_pseg *a, const hxq_pseg *b, uint32_t n);

/* The collection called name: HXQ_E_INVALID (bad name), HXQ_NOT_FOUND. */
hxq_status hxq__docs_coll(hxq_docs *d, const char *name,
                          const hxq__collection **c);

/* 00 'd' name 00 id into d->key, *klen (HXQ_E_INVALID for no id,
 * HXQ_E_TOO_LARGE); the document record at off into b (expired or not);
 * d->buf, a canonical map, stored as id with that expiry (one the document
 * already had needs no clock). */
hxq_status hxq__docs_key(hxq_docs *d, const char *name, uint32_t nlen, const void *id,
                         uint32_t idlen, uint32_t *klen);
hxq_status hxq__docs_read(hxq_docs *d, uint64_t off, hxq_buf *b);
hxq_status hxq__docs_store(hxq_docs *d, const char *name, uint32_t nlen, const void *id,
                           uint32_t idlen, uint64_t expires);
/* A collection's name checked, and its length; a shared reader's
 * collections current. */
hxq_status hxq__docs_name(hxq_docs *d, const char *name, uint32_t *nlen);

/* Is key k[0..kl) a document of the collection name[0..nlen)? */
int hxq__docs_in_coll(const uint8_t *k, uint32_t kl, const char *name,
                      uint32_t nlen);

/* An iterator for the documents of the collection name[0..nlen): when the
 * database's ordered index is built, over that collection's keys alone,
 * in id order; else over every key (keep those hxq__docs_in_coll takes).
 * `all`: expired documents too (what the layer holds: an index build, a
 * drop); else as a reader sees them. */
hxq_status hxq__docs_iter(hxq_docs *d, const char *name, uint32_t nlen, int all,
                          hxq_iter **it);

/* ---- the builders, for the QL (hxq_ql.c) ------------------------------------------ */

enum { HXQ__Q_CMP, HXQ__Q_IN, HXQ__Q_EXISTS };

/* hxq_q_cmp / hxq_q_in / hxq_q_exists (kind) with the path as text[0..plen);
 * a bad path is kept as HXQ_E_INVALID, and *path_err (if not NULL) gets
 * the offending byte. */
hxq_qn hxq__q_leaf(hxq_query *q, int kind, hxq_op op, const char *path,
                  size_t plen, const hxq_value *v, uint32_t n, size_t *path_err);

/* hxq_x_path with the path as text[0..plen) (*path_err as above). */
hxq_qn hxq__x_path(hxq_query *q, const char *path, size_t plen, size_t *path_err);

/* hxq_q_elem with the path as path[0..plen). */
hxq_qn hxq__q_elem(hxq_query *q, const char *path, size_t plen, hxq_qn f, size_t *path_err);
/* Rows per element (milestone 64). each_n: hxq_query_each with the path as
 * path[0..plen). bad_star: the first path of the rows (or of a projection's
 * order) whose [*] names no line's element (NULL: none), *why 1 of another
 * array, 2 with a second [*], 3 an order's with no rows per element.
 * has_rows: groups, aggregates or items? path_of: an XPATH node's path. */
hxq_status hxq__query_each_n(hxq_query *q, const char *path, size_t plen, hxq_qn f,
                             size_t *path_err);
const hxq_path *hxq__query_bad_star(const hxq_query *q, int *why);
int hxq__query_has_rows(const hxq_query *q);
const hxq_path *hxq__query_path_of(const hxq_query *q, hxq_qn x);
/* hxq_query_order with the path as text[0..plen). */
/* Aggregates, for the QL: paths and names with lengths (*path_err
 * (size_t)-1: the name was refused, not the path); is a name taken; the
 * first order key that names no field of the rows (0xFFFFFFFF: none). */
hxq_status hxq__query_group_n(hxq_query *q, const char *path, size_t plen, size_t *path_err);
hxq_status hxq__query_agg_n(hxq_query *q, int kind, const char *path, size_t plen,
                            const char *name, size_t nlen, size_t *path_err);
int hxq__query_has_name(const hxq_query *q, const char *name, size_t n);
uint32_t hxq__query_bad_order(const hxq_query *q);
/* select's plain items (milestone 51): a name for path (name NULL: its
 * text); path_err (size_t)-1: the name was refused. */
hxq_status hxq__query_field_n(hxq_query *q, const char *path, size_t plen, const char *name,
                              size_t nlen, size_t *path_err);
/* The first plain item that is wrong (NO_PATH, 0xFFFFFFFF: none), *why 1
 * when it is no group path of an aggregate query, 2 when its name is
 * used twice. */
uint32_t hxq__query_bad_field(const hxq_query *q, int *why);
/* Does the path of leaf (a comparison, in or exists) name a field of the
 * rows, as having's paths must? */
int hxq__query_leaf_row(const hxq_query *q, hxq_qn leaf);
/* hxq_query_groupx, hxq_query_selectx with the name as name[0..nlen). */
hxq_status hxq__query_groupx_n(hxq_query *q, hxq_qn e, const char *name, size_t nlen);
hxq_status hxq__query_selectx_n(hxq_query *q, hxq_qn e, const char *name, size_t nlen);
/* An update's actions (milestone 61). act_n: hxq_query_set and the others
 * with the path as path[0..plen) (e unused for unset). update_ok: can q run
 * as an update (one: of one document, by id)? act_values: every action's
 * value on doc[0..n), canonical, into vals. act: the i-th action, as given
 * or in the order to remove in (a later element of an array before an
 * earlier one), with its value (v NULL: missing, or an unset).
 * open_update: hxq_query_open, for a query with actions. */
enum { HXQ__ACT_SET, HXQ__ACT_UNSET, HXQ__ACT_PUSH, HXQ__ACT_ADD, HXQ__ACT_PULL };
typedef struct hxq__act
{
    int kind;
    const hxq_path *path;
    const uint8_t *v;
    size_t vn;
    int32_t cond; /* >= 0: a pull of the elements that satisfy it (v NULL) */
} hxq__act;
hxq_status hxq__query_act_n(hxq_query *q, int kind, const char *path, size_t plen, hxq_qn e,
                            size_t *path_err);
hxq_status hxq__query_update_ok(const hxq_docs *docs, const hxq_query *q, int one);
hxq_status hxq__query_act_values(hxq_query *q, const uint8_t *doc, size_t n, hxq_buf *vals);
/* A pull's condition on the element p[0..n). */
hxq_status hxq__query_elem(hxq_query *q, int32_t cond, const uint8_t *p, size_t n, int *out);
/* An index's own query (12.0): its expressions and its filter. new_own: as
 * hxq_query_new, not one of the caller's (hxq_docs_close does not wait for
 * it). ql_part: the expression text[0..n) as a node of q, *out; ql_where:
 * the filter text[0..n) as q's. HXQ_E_INVALID (*err_at the offending byte)
 * for what does not parse, or an index cannot have: a parameter, [*] or @
 * in an expression, one with no path, or a path alone (in brackets). */
hxq_status hxq__query_new_own(hxq_docs *d, hxq_query **out);
hxq_status hxq__ql_part(hxq_query *q, const char *text, size_t n, int32_t *out, size_t *err_at);
hxq_status hxq__ql_where(hxq_query *q, const char *text, size_t n, size_t *err_at);
int hxq__query_part_ok(const hxq_query *q, int32_t node);
int hxq__query_has_params(const hxq_query *q);
hxq_mem *hxq__query_mem(const hxq_query *q);
/* The filter of q on a document; the key of node's value; that value in
 * the canonical form appended to b (missing: HXQ_NOT_FOUND); whether two
 * documents give equal values of it (one missing: not). */
hxq_status hxq__query_holds(hxq_query *q, const uint8_t *doc, size_t n, int *holds);
hxq_status hxq__query_key(hxq_query *q, int32_t node, const uint8_t *doc, size_t n,
                          uint8_t k[HXQ_IKEY]);
hxq_status hxq__query_canon(hxq_query *q, int32_t node, const uint8_t *doc, size_t n,
                            hxq_buf *b);
hxq_status hxq__query_same(hxq_query *q, int32_t node, const uint8_t *a, size_t an,
                           const uint8_t *b, size_t bn, int *same);
/* Are two expressions, or two filters (of nodes; -1: none), written the
 * same: the same operators on the same operands in the same order? */
int hxq__query_same_expr(const hxq_query *a, int32_t i, const hxq_query *b, int32_t j);
int hxq__query_same_where(const hxq_query *a, const hxq_query *b);
/* The operands computed before a query runs (its open does it). */
hxq_status hxq__query_fold(hxq_query *q);
uint32_t hxq__query_acts(const hxq_query *q);
void hxq__query_act(const hxq_query *q, uint32_t i, int removing, const hxq_buf *vals,
                    hxq__act *a);
hxq_status hxq__query_open_update(hxq_docs *docs, const char *coll, hxq_query *q,
                                  hxq_cursor **out);
/* Has q a group path or an aggregate? */
int hxq__query_is_agg(const hxq_query *q);
hxq_status hxq__query_order_n(hxq_query *q, const char *path, size_t plen,
                              int desc, size_t *path_err);

#endif /* HXQ_ENABLE_DOCS */

#endif /* HXQ_DOC_INTERNAL_H */
