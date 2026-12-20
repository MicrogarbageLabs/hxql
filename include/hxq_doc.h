/*
 * hxq_doc.h - documents: CBOR maps in named collections, inside an hxql
 * database (Phase 3). Built only with -DHXQ_ENABLE_DOCS; without it this
 * header declares nothing.
 *
 * A document is a CBOR map (RFC 8949), stored deterministically: hxql
 * checks what it is given against its subset (integers in [-2^63, 2^64-1],
 * byte and UTF-8 text strings, arrays, text-keyed maps without duplicate
 * keys, booleans, null, floats; no tags, no indefinite lengths, at most 32
 * deep) and rewrites it canonically, so equal documents have equal bytes.
 * JSON goes in and comes out too.
 *
 * A collection has a name (1..255 bytes of UTF-8, a C string) and holds
 * documents by id: your bytes, or numbers that hxq_doc_insert hands out
 * (stored as 8 big-endian bytes, so they sort in insertion order). A
 * collection exists while it holds documents, or once hxq_coll_create
 * made it. On disk each document is one key-value pair under a key that
 * starts with byte 00 (docs/FORMAT.md): those keys are hxql's, and
 * hxq_put / hxq_delete refuse them.
 *
 * Every write is one key-value write, all or nothing, durable after
 * hxq_sync as any other; except hxq_coll_drop, which deletes document by
 * document (a crash part-way leaves the rest: drop again).
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQ_DOC_H
#define HXQ_DOC_H

#include "hxql.h"

#ifdef HXQ_ENABLE_DOCS

typedef struct hxq_docs hxq_docs;
typedef struct hxq_cursor hxq_cursor;

/* ---- the docs handle ---------------------------------------------------------- */

/*
 * Attach a docs handle to an open database: it reads the store once to
 * learn the collections. While it is attached, hxq_close and hxq_compact
 * on the database are HXQ_E_BUSY (use hxq_docs_compact, and close the
 * docs handle first). Plain key-value use of other keys goes on as before.
 */
hxq_status hxq_docs_open(hxq_db *db, hxq_docs **out);

/* Detach and free. HXQ_E_BUSY (nothing done) while a cursor is open.
 * NULL is HXQ_OK. */
hxq_status hxq_docs_close(hxq_docs *docs);

/* hxq_compact for a database with a docs handle attached. */
hxq_status hxq_docs_compact(hxq_docs *docs);

/* Free what hxq_doc_get / hxq_doc_get_json returned. NULL is fine. */
void hxq_doc_free(hxq_docs *docs, void *p);

/* ---- collections ----------------------------------------------------------------- */

/* Make an empty collection (it stays when its last document goes). Already
 * there: HXQ_OK. HXQ_E_INVALID for a bad name. */
hxq_status hxq_coll_create(hxq_docs *docs, const char *name);

/* Delete every document of the collection, and the collection.
 * HXQ_NOT_FOUND if there is none. Not atomic (see above). */
hxq_status hxq_coll_drop(hxq_docs *docs, const char *name);

/* How many documents; HXQ_NOT_FOUND if there is no such collection. */
hxq_status hxq_coll_info(hxq_docs *docs, const char *name, uint64_t *count);

/* The i-th collection in name order (bytewise): its name (valid until the
 * next write through this handle) and document count. HXQ_NOT_FOUND past
 * the last. */
hxq_status hxq_coll_at(hxq_docs *docs, uint32_t i, const char **name,
                       uint64_t *count);

/* ---- documents ------------------------------------------------------------------- */

/*
 * Store doc (CBOR, len bytes) as id[0..idlen) in the collection, replacing
 * any document there. The document must be a map in the subset
 * (HXQ_E_INVALID otherwise); it is stored canonically. The collection is
 * made if it does not exist. The key is 3 + name + idlen bytes, and must
 * fit the database's max_key_len; the canonical document its max_value_len
 * (HXQ_E_TOO_LARGE). idlen 0 is HXQ_E_INVALID.
 */
hxq_status hxq_doc_put(hxq_docs *docs, const char *coll, const void *id,
                       uint32_t idlen, const void *doc, size_t len);

/* The same from JSON text (an object). *err_at (if not NULL) gets the
 * offset of a syntax error. */
hxq_status hxq_doc_put_json(hxq_docs *docs, const char *coll, const void *id,
                            uint32_t idlen, const char *json, size_t len,
                            size_t *err_at);

/* Store doc under the next number id (one past the largest 8-byte id in
 * the collection, starting at 1): *id (if not NULL) gets it. */
hxq_status hxq_doc_insert(hxq_docs *docs, const char *coll, const void *doc,
                          size_t len, uint64_t *id);
hxq_status hxq_doc_insert_json(hxq_docs *docs, const char *coll,
                               const char *json, size_t len, uint64_t *id,
                               size_t *err_at);

/* The id hxq_doc_insert used for n: 8 bytes, big-endian. */
void hxq_doc_id(uint64_t n, uint8_t out[8]);

/* The document (canonical CBOR) in a block for hxq_doc_free. */
hxq_status hxq_doc_get(hxq_docs *docs, const char *coll, const void *id,
                       uint32_t idlen, void **doc, size_t *len);

/* The document as compact JSON, NUL-terminated (*len without the NUL), in
 * a block for hxq_doc_free. Byte strings come out as base64url text, NaN
 * and infinities as null. */
hxq_status hxq_doc_get_json(hxq_docs *docs, const char *coll, const void *id,
                            uint32_t idlen, char **json, size_t *len);

/* HXQ_NOT_FOUND if absent. A collection made only by its documents goes
 * with its last one. */
hxq_status hxq_doc_delete(hxq_docs *docs, const char *coll, const void *id,
                          uint32_t idlen);

/* ---- reading a whole collection ---------------------------------------------------- */

/*
 * Every document of the collection, in no particular order (today: as
 * they were last written). HXQ_NOT_FOUND if there is no such collection.
 * While a cursor is open, writes are HXQ_E_BUSY, as with iterators.
 */
hxq_status hxq_doc_scan(hxq_docs *docs, const char *coll, hxq_cursor **out);

/* The next document: its id and canonical CBOR, valid until the next call
 * or the close. HXQ_NOT_FOUND at the end. */
hxq_status hxq_cursor_next(hxq_cursor *cur, const void **id, uint32_t *idlen,
                           const void **doc, size_t *len);

void hxq_cursor_close(hxq_cursor *cur);

#endif /* HXQ_ENABLE_DOCS */
#endif /* HXQ_DOC_H */
