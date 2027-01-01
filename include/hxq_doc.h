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
 * document (a crash part-way leaves the rest: drop again), unless it is
 * in a transaction (below).
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQ_DOC_H
#define HXQ_DOC_H

#include "hxql.h"

#ifdef HXQ_ENABLE_DOCS

#ifdef __cplusplus
extern "C" {
#endif

typedef struct hxq_docs hxq_docs;
typedef struct hxq_cursor hxq_cursor;

/* ---- the docs handle ---------------------------------------------------------- */

/*
 * Attach a docs handle to an open database: it learns the collections, from
 * the checkpoint the database opened from and the keys written after it
 * (format 4; the checkpoint carries them while one docs handle is attached
 * to the writer), or else by reading every key once. The checkpoint's part
 * is the bytes hxq_open read and kept for it, until a first write (then it
 * is read again). While it is attached, hxq_close and hxq_compact on the
 * database are HXQ_E_BUSY (use hxq_docs_compact, and close the docs handle
 * first). Plain key-value use of other keys goes on as before.
 */
HXQ_API hxq_status hxq_docs_open(hxq_db *db, hxq_docs **out);

/* Detach and free. HXQ_E_BUSY (nothing done) while a cursor or a query
 * is open. NULL is HXQ_OK. */
HXQ_API hxq_status hxq_docs_close(hxq_docs *docs);

/*
 * hxq_compact for a database with a docs handle attached. Records move,
 * so the built indexes go with them: on a database that saves indexes
 * (format 7.0, HXQ_OPEN_SAVE_INDEXES) each is mapped into the copy, by
 * reading each entry's record header and key (not its document), kept
 * built and saved in the copy's checkpoint. An index that cannot be
 * mapped (memory) is built again when next wanted, as every index is on
 * an older database. A compaction never fails for an index.
 */
HXQ_API hxq_status hxq_docs_compact(hxq_docs *docs);
/* hxq_compact_to for a database with a docs handle attached (its storage
 * a custom one: flash, say). */
HXQ_API hxq_status hxq_docs_compact_to(hxq_docs *docs, const hxq_storage *dst);

/*
 * hxq_compact_begin, _begin_to, _step and _abort (hxql.h) for a database
 * with a docs handle attached: document writes go on between steps, and
 * the step that switches to the copy keeps or drops the built indexes as
 * hxq_docs_compact does. A step is HXQ_E_BUSY while a cursor or a documents
 * transaction is open. hxql.h's automatic steps do not run while a docs
 * handle is attached: call hxq_docs_compact_step after writes instead.
 */
HXQ_API hxq_status hxq_docs_compact_begin(hxq_docs *docs);
HXQ_API hxq_status hxq_docs_compact_begin_to(hxq_docs *docs, const hxq_storage *dst);
HXQ_API hxq_status hxq_docs_compact_step(hxq_docs *docs, uint64_t budget, int *done);
HXQ_API hxq_status hxq_docs_compact_abort(hxq_docs *docs);

/*
 * Transactions: everything written through the docs handle between
 * hxq_docs_begin and hxq_docs_commit (documents, collections, index
 * declarations, a whole hxq_coll_drop) takes effect together or not at
 * all, across a crash too, as hxql.h's transactions do; plain hxq_put /
 * hxq_delete on the same database are part of it. Reads and queries see
 * its writes. hxq_docs_rollback puts the store and the collections back
 * as they were at hxq_docs_begin; it needs no memory. Indexes of the
 * collections the transaction wrote to are built again when next wanted.
 *
 * hxq_docs_begin copies the collections' names, counts and index
 * declarations (HXQ_E_NOMEM if that copy does not fit), and is
 * HXQ_E_BUSY with a transaction or a cursor open, or while another docs
 * handle is attached to the database; HXQ_E_READONLY, HXQ_E_FORMAT as
 * hxq_begin. With a docs handle attached, use these, not hxq_begin:
 * hxq_begin, hxq_commit and hxq_rollback are HXQ_E_BUSY. A commit that
 * fails leaves the transaction open; a rollback's I/O error fails the
 * database handle. hxq_docs_commit and hxq_docs_rollback are HXQ_E_BUSY
 * while a cursor is open, HXQ_E_INVALID with no transaction open (a
 * transaction that hxq_query_update failed can only be rolled back);
 * hxq_docs_close rolls an open one back. hxq_docs_compact is HXQ_E_BUSY
 * inside one.
 */
HXQ_API hxq_status hxq_docs_begin(hxq_docs *docs);
HXQ_API hxq_status hxq_docs_commit(hxq_docs *docs);
HXQ_API hxq_status hxq_docs_rollback(hxq_docs *docs);

/*
 * On a shared reader (HXQ_OPEN_SHARED, hxql.h), a docs handle is
 * read-only (writes and transactions are HXQ_E_READONLY) and sees the
 * writer's last sync. hxq_docs_refresh catches it up: hxq_refresh, then
 * the collections (names, counts, ids, index declarations) and the built
 * indexes follow each document and metadata record read, in time
 * proportional to what was written. If the writer compacted, they are
 * learned as at an open: from the new file's checkpoint and what follows
 * it, with the indexes it saved (7.0: the ones the writer's compaction
 * kept, or a later checkpoint's), the rest built again when next wanted. If
 * that cannot be done (memory), the collections are learned again from the
 * whole store. Use it, not hxq_refresh, while a docs handle is attached
 * (hxq_refresh is HXQ_E_BUSY then).
 *
 * If the store moved on but learning the collections ran out of memory
 * (HXQ_E_NOMEM), the docs handle tries again at the start of every later
 * call, which returns HXQ_E_NOMEM until it fits: no call ever sees
 * collections that disagree with the store. HXQ_E_BUSY while a cursor is
 * open, or while another docs handle is attached to the database (it
 * would be left behind); HXQ_E_INVALID on a database that is not shared.
 */
HXQ_API hxq_status hxq_docs_refresh(hxq_docs *docs);

/* Free what hxq_doc_get / hxq_doc_get_json returned. NULL is fine. */
HXQ_API void hxq_doc_free(hxq_docs *docs, void *p);

/* ---- collections ----------------------------------------------------------------- */

/* Make an empty collection (it stays when its last document goes). Already
 * there: HXQ_OK. HXQ_E_INVALID for a bad name. */
HXQ_API hxq_status hxq_coll_create(hxq_docs *docs, const char *name);

/* Delete every document of the collection, and the collection.
 * HXQ_NOT_FOUND if there is none. Not atomic (see above). */
HXQ_API hxq_status hxq_coll_drop(hxq_docs *docs, const char *name);

/* How many documents; HXQ_NOT_FOUND if there is no such collection. */
HXQ_API hxq_status hxq_coll_info(hxq_docs *docs, const char *name, uint64_t *count);

/* The i-th collection in name order (bytewise): its name (valid until the
 * next write, rollback or refresh through this handle) and document count.
 * HXQ_NOT_FOUND past the last. */
HXQ_API hxq_status hxq_coll_at(hxq_docs *docs, uint32_t i, const char **name, uint64_t *count);

/* ---- secondary indexes ----------------------------------------------------------- */

/*
 * Declare an index on the values at paths (as in queries: "age", "a.b",
 * "items[0]") in a collection: one path, or (a compound index, format
 * 9.0: HXQ_OPEN_COMPOUND_INDEXES) a list of 2 to 4 separated by commas,
 * "sensor, t", ordered by the first path's value, then the next's. It is
 * kept in the collection's metadata, so it stays across reopens (and
 * keeps the collection when its last document goes). An index lives in
 * memory: it is built from the documents when a query first wants it (or
 * loaded at open from a checkpoint that saved it, with
 * HXQ_OPEN_SAVE_INDEXES: hxq_index_state), kept up to date by every write
 * after that, and through hxq_docs_compact (7.0; else built again when
 * next wanted). Queries use an index on their own (docs/QUERY.md);
 * results never depend on it. One path may step into arrays with [*]
 * ("tags[*]", "author, tags[*]": a multikey index, format 10.0): an entry
 * for each distinct value a document has there, used for =, in and
 * ranges, never for an order. In format 12.0 (hxq_options.format) a part
 * may be an expression ("lower(email)", "sensor, floor(t / 3600)"), used
 * by queries that write the same one, and a filter may follow the parts
 * ("t where status = \"open\""): entries only for the documents that
 * satisfy it, used by queries whose filter implies it (docs/QUERY.md). No
 * parameters in either, nor [*] in an expression: HXQ_E_INVALID. The same
 * paths (and filter) again: HXQ_OK.
 * HXQ_E_INVALID for a bad name or path (one path twice, two with [*]),
 * HXQ_E_TOO_LARGE past 4 paths or 32 indexes in a collection,
 * HXQ_E_FORMAT for several paths below format 9.0, [*] below 10.0
 * (compact with HXQ_OPEN_COMPOUND_INDEXES first), or an expression or a
 * filter below 12.0. The collection is made
 * if it does not exist.
 */
HXQ_API hxq_status hxq_index_create(hxq_docs *docs, const char *coll, const char *paths);

/*
 * The same, a unique index (format 9.0; never multikey: HXQ_E_INVALID for
 * a path with [*]): no two documents of the
 * collection may hold one value at its paths (one combination, for
 * several), by the query's equality (1 and 1.0 are one value; null is a
 * value). A document missing any of the paths, or that does not satisfy the
 * index's filter, is not checked. Every put
 * and insert through the docs handle is checked before anything is
 * written (in a transaction, against its own writes): HXQ_E_EXISTS, and
 * nothing written. An expired document holds its value until it is
 * deleted (hxq_docs_purge_step). The index is built at once, and again by
 * the next write to its collection whenever it is not (so a write may be
 * HXQ_E_NOMEM). HXQ_E_EXISTS if two documents already share a value (not
 * declared then); the same paths declared not unique: HXQ_E_INVALID (drop
 * that first). Not checked: hxq_apply (a replica copies its primary) and
 * the store's own writes of document keys.
 */
HXQ_API hxq_status hxq_index_create_unique(hxq_docs *docs, const char *coll, const char *paths);

/* Forget the index on paths (the same paths, however written: "a,b" for
 * "a, b"; and the same filter); HXQ_NOT_FOUND if there is none. */
HXQ_API hxq_status hxq_index_drop(hxq_docs *docs, const char *coll, const char *paths);

/* The i-th index of a collection, as its paths were written (one path as
 * declared, several joined by ", ", then " where " and its filter; valid
 * until the next write through this handle). HXQ_NOT_FOUND past the last. */
HXQ_API hxq_status hxq_index_at(hxq_docs *docs, const char *coll, uint32_t i,
                                const char **path);

/* hxq_index_state's flags. */
#define HXQ_INDEX_BUILT 1u  /* built: in memory, kept up to date by writes */
#define HXQ_INDEX_LOADED 2u /* built from the entries a checkpoint saved
                               (format 7.0, HXQ_OPEN_SAVE_INDEXES), not from
                               the documents, and kept since */
#define HXQ_INDEX_UNIQUE 4u /* declared with hxq_index_create_unique */

/* The i-th index of a collection: *flags (0: not built now, not unique) and, built,
 * its *entries (one per document, of those its filter selects if it has
 * one; a multikey index's, one per distinct value of each). Either may be
 * NULL. HXQ_NOT_FOUND past the last. */
HXQ_API hxq_status hxq_index_state(hxq_docs *docs, const char *coll, uint32_t i,
                                   uint32_t *flags, uint64_t *entries);

/* Build a collection's declared indexes that are not built now, from its
 * documents, as a query does when it first wants one: before a checkpoint
 * that should save them, say. HXQ_NOT_FOUND: no such collection. */
HXQ_API hxq_status hxq_index_build(hxq_docs *docs, const char *coll);

/* Check the i-th index of a collection, if it is built, against one built
 * now from the collection's documents (which reads every one of them):
 * HXQ_E_CORRUPT if an entry differs. Not built: HXQ_OK, nothing read. */
HXQ_API hxq_status hxq_index_check(hxq_docs *docs, const char *coll, uint32_t i);

/* ---- documents ------------------------------------------------------------------- */

/*
 * Store doc (CBOR, len bytes) as id[0..idlen) in the collection, replacing
 * any document there. The document must be a map in the subset
 * (HXQ_E_INVALID otherwise); it is stored canonically. The collection is
 * made if it does not exist. The key is 3 + name + idlen bytes, and must
 * fit the database's max_key_len; the canonical document its max_value_len
 * (HXQ_E_TOO_LARGE). idlen 0 is HXQ_E_INVALID.
 */
HXQ_API hxq_status hxq_doc_put(hxq_docs *docs, const char *coll, const void *id, uint32_t idlen,
                               const void *doc, size_t len);

/* The same from JSON text (an object). *err_at (if not NULL) gets the
 * offset of a syntax error. */
HXQ_API hxq_status hxq_doc_put_json(hxq_docs *docs, const char *coll, const void *id,
                                    uint32_t idlen, const char *json, size_t len,
                                    size_t *err_at);

/* Store doc under the next number id (one past the largest 8-byte id in
 * the collection, starting at 1; and, since the last checkpoint, never
 * one it has had before): *id (if not NULL) gets it. */
HXQ_API hxq_status hxq_doc_insert(hxq_docs *docs, const char *coll, const void *doc, size_t len,
                                  uint64_t *id);
HXQ_API hxq_status hxq_doc_insert_json(hxq_docs *docs, const char *coll, const char *json,
                                       size_t len, uint64_t *id, size_t *err_at);

/*
 * Expiring documents (format 8.0; the database needs a clock,
 * hxq_options.clock in hxql.h): as hxq_doc_put, _put_json, _insert and
 * _insert_json, the document expiring at `expires` (the clock's units; 0:
 * never). From when clock() >= expires, every read hides it: gets, scans,
 * queries (on an index or not), document snapshots, shared readers. Its
 * collection's count and its indexes still hold it until a purge deletes
 * it (as hxq_count does for an expired key), and a compaction keeps it.
 * A plain put of the same id replaces it with one that never expires, and
 * a delete deletes it (HXQ_OK). No clock: HXQ_E_INVALID; a database before
 * 8.0: HXQ_E_FORMAT (until a compaction with a clock converts it).
 */
HXQ_API hxq_status hxq_doc_put_expiring(hxq_docs *docs, const char *coll, const void *id,
                                        uint32_t idlen, const void *doc, size_t len,
                                        uint64_t expires);
HXQ_API hxq_status hxq_doc_put_json_expiring(hxq_docs *docs, const char *coll, const void *id,
                                             uint32_t idlen, const char *json, size_t len,
                                             uint64_t expires, size_t *err_at);
HXQ_API hxq_status hxq_doc_insert_expiring(hxq_docs *docs, const char *coll, const void *doc,
                                           size_t len, uint64_t expires, uint64_t *id);
HXQ_API hxq_status hxq_doc_insert_json_expiring(hxq_docs *docs, const char *coll,
                                                const char *json, size_t len, uint64_t expires,
                                                uint64_t *id, size_t *err_at);

/* When the document expires: *at, 0 if never. HXQ_NOT_FOUND if it is
 * absent or has expired. */
HXQ_API hxq_status hxq_doc_expires(hxq_docs *docs, const char *coll, const void *id,
                                   uint32_t idlen, uint64_t *at);

/*
 * Purge expired documents and keys: hxq_purge_step (hxql.h) for a
 * database with this handle attached, the same walk, which goes on from
 * where the last step of either stopped. Each expired document whose own
 * record it meets is deleted as hxq_doc_delete would (its count, its
 * indexes, the change feed, shared readers, replicas and snapshots see an
 * ordinary delete); each expired key as hxq_purge_step deletes it, which
 * leaves documents alone. *purged: how many of both (the `purged` stat
 * counts them too); *done: the pass is over. After a whole pass from the
 * log's start, every count is exactly its visible documents. With
 * hxq_options.purge_step_bytes, every write through this handle, and
 * every public write to the database (hxq_put, hxq_delete, a namespace's),
 * runs a step of that budget after it (failures, as for keys: hxql.h),
 * while exactly one docs handle is attached. HXQ_E_BUSY with a cursor
 * open, in a transaction, or with another docs handle attached;
 * otherwise as hxq_purge_step.
 */
HXQ_API hxq_status hxq_docs_purge_step(hxq_docs *docs, uint64_t budget, uint64_t *purged,
                                       int *done);

/* The id hxq_doc_insert used for n: 8 bytes, big-endian. */
HXQ_API void hxq_doc_id(uint64_t n, uint8_t out[8]);

/* The document (canonical CBOR) in a block for hxq_doc_free. */
HXQ_API hxq_status hxq_doc_get(hxq_docs *docs, const char *coll, const void *id, uint32_t idlen,
                               void **doc, size_t *len);

/* The document as compact JSON, NUL-terminated (*len without the NUL), in
 * a block for hxq_doc_free. Byte strings come out as base64url text, NaN
 * and infinities as null. */
HXQ_API hxq_status hxq_doc_get_json(hxq_docs *docs, const char *coll, const void *id,
                                    uint32_t idlen, char **json, size_t *len);

/* A document in CBOR (as a cursor gives it, or an aggregate query's row)
 * as JSON, as hxq_doc_get_json writes it, NUL-terminated, in a block for
 * hxq_doc_free; *len (if not NULL) its length. HXQ_E_INVALID if doc is
 * not a document (one CBOR map of the subset). */
HXQ_API hxq_status hxq_doc_json(hxq_docs *docs, const void *doc, size_t n, char **json,
                                size_t *len);

/* HXQ_NOT_FOUND if absent. A collection made only by its documents goes
 * with its last one. */
HXQ_API hxq_status hxq_doc_delete(hxq_docs *docs, const char *coll, const void *id,
                                  uint32_t idlen);

/* ---- queries ----------------------------------------------------------------------- */

/*
 * A query is a filter tree with an order, a limit and an offset, built
 * here in C or parsed from text (hxq_query_parse, below). It belongs to the
 * docs handle it was made with, and can be run any number of times.
 *
 *   hxq_query *q;
 *   hxq_query_new(docs, &q);
 *   hxq_query_where(q, hxq_q_and(q, hxq_q_cmp(q, "age", HXQ_GE, hxq_v_int(30)),
 *                                   hxq_q_cmp(q, "name", HXQ_EQ, hxq_v_param(1))));
 *   hxq_query_order(q, "age", 1);
 *   hxq_query_limit(q, 10);
 *   hxq_query_bind(q, 1, hxq_v_text("Ann"));
 *   hxq_query_open(docs, "people", q, &cur);  ... hxq_cursor_next ...
 *
 * Semantics (docs/QUERY.md):
 *  - A comparison is true only when the field exists and holds a value of
 *    the operand's class: null, booleans, numbers (integers and floats
 *    compared by value, exactly), text (by code point), bytes. Arrays and
 *    maps match no comparison. NaN equals NaN and is above every other
 *    number; -0.0 equals 0.
 *  - HXQ_NE is exactly "not HXQ_EQ": it also matches documents without
 *    the field, or with a value of another class.
 *  - Paths (a.b, items[2], "odd.name") reach into maps and arrays; an
 *    array is never searched implicitly.
 *  - Order: by each order path in turn, then by id (bytewise). Values
 *    order by class first (missing < null < booleans < numbers < text <
 *    bytes < arrays < maps), then by value (arrays element by element,
 *    maps entry by entry); descending is the exact reverse, per path.
 *  - Without an order, results come in no particular order.
 */
typedef struct hxq_query hxq_query;

/* A node of a query's filter tree; negative when building it failed. */
typedef int32_t hxq_qn;
#define HXQ_QN_ERROR (-1)

/* Filters nest at most this deep (and / or chains stay flat). */
#define HXQ_QUERY_MAX_DEPTH 64

typedef enum hxq_op
{
    HXQ_EQ, HXQ_NE, HXQ_LT, HXQ_LE, HXQ_GT, HXQ_GE
} hxq_op;

typedef enum hxq_vtype
{
    HXQ_V_NULL, HXQ_V_BOOL, HXQ_V_INT, HXQ_V_UINT, HXQ_V_FLOAT,
    HXQ_V_TEXT, HXQ_V_BYTES, HXQ_V_PARAM
} hxq_vtype;

/* An operand. Text and bytes are copied when used, so they need only
 * live through the call. */
typedef struct hxq_value
{
    hxq_vtype type;
    union
    {
        int b;
        int64_t i;
        uint64_t u;
        double f;
        struct { const void *p; size_t n; } s;
        uint32_t param; /* 1, 2, ...: bound with hxq_query_bind */
    } v;
} hxq_value;

HXQ_API hxq_value hxq_v_null(void);
HXQ_API hxq_value hxq_v_bool(int b);
HXQ_API hxq_value hxq_v_int(int64_t i);
HXQ_API hxq_value hxq_v_uint(uint64_t u);
HXQ_API hxq_value hxq_v_float(double f);
HXQ_API hxq_value hxq_v_text(const char *s);                /* NUL-terminated UTF-8 */
HXQ_API hxq_value hxq_v_textn(const char *s, size_t n);     /* UTF-8, n bytes */
HXQ_API hxq_value hxq_v_bytes(const void *p, size_t n);
HXQ_API hxq_value hxq_v_param(uint32_t i);                  /* i >= 1 */

/* A new query: every document, in no order, no limit. Free it before
 * closing the docs handle (hxq_docs_close is HXQ_E_BUSY until then). */
HXQ_API hxq_status hxq_query_new(hxq_docs *docs, hxq_query **out);

/* HXQ_E_BUSY (nothing done) while a cursor of it is open. NULL is OK. */
HXQ_API hxq_status hxq_query_free(hxq_query *q);

/*
 * The builders return a node, or HXQ_QN_ERROR. A failure (a bad path or
 * value, an operand that is HXQ_QN_ERROR, a node of another query, too
 * deep, out of memory) is kept: hxq_query_status, hxq_query_where and
 * hxq_query_open return it, and the query cannot be run. Nodes can be
 * used any number of times.
 */
HXQ_API hxq_qn hxq_q_cmp(hxq_query *q, const char *path, hxq_op op, hxq_value v);
/* The field equals one of v[0..n) (n 0: never). (hxq_q_cmp, hxq_q_in,
 * hxq_query_order, _group, _agg and _field take a path; hxq_q_cmpx,
 * hxq_q_inx, hxq_query_orderx, _groupx and _selectx, below, take any
 * expression, and mean the same for a path alone.) */
HXQ_API hxq_qn hxq_q_in(hxq_query *q, const char *path, const hxq_value *v, uint32_t n);
HXQ_API hxq_qn hxq_q_exists(hxq_query *q, const char *path);
/* Some element of the array at path satisfies f (any(path, f) in the QL):
 * one element, all of f. f's paths start at the element, and "@" is the
 * element itself ("@.a" is "a", "@[0]" its first): "@" is
 * HXQ_E_INVALID in a filter outside one. False when path has no array. */
HXQ_API hxq_qn hxq_q_elem(hxq_query *q, const char *path, hxq_qn f);

/*
 * Rows per element (docs/QUERY.md, "Rows per element"): a path with [*]
 * among the groups, aggregates or items (items[*].sku) makes the rows
 * from one line for each element of that array in each document, in which
 * every such path is of the same element. One array and one [*] a path,
 * else hxq_query_open is HXQ_E_INVALID, as for one in the order of a query
 * with no such rows. hxq_query_each: of the array at path (no [*]), only
 * the elements that satisfy f, a condition as hxq_q_elem's
 * (hxq_q_all(q, NULL, 0): every one). It needs groups, aggregates or items.
 */
HXQ_API hxq_status hxq_query_each(hxq_query *q, const char *path, hxq_qn f);
HXQ_API hxq_qn hxq_q_and(hxq_query *q, hxq_qn a, hxq_qn b);
HXQ_API hxq_qn hxq_q_or(hxq_query *q, hxq_qn a, hxq_qn b);
HXQ_API hxq_qn hxq_q_not(hxq_query *q, hxq_qn a);
/* Every / any of k[0..n): all of none is true, any of none false. */
HXQ_API hxq_qn hxq_q_all(hxq_query *q, const hxq_qn *k, uint32_t n);
HXQ_API hxq_qn hxq_q_any(hxq_query *q, const hxq_qn *k, uint32_t n);

/*
 * Expressions (docs/QUERY.md, "Expressions"): nodes too, that give a value
 * instead of a truth, compared with hxq_q_cmpx and hxq_q_inx or ordered
 * by with hxq_query_orderx. Arithmetic is on numbers, exact, then rounded
 * once: an integer when the exact result is integral and fits int64 or
 * uint64, else the nearest double. An operand that is missing or not a
 * number (or a function's argument of the wrong class) makes the result
 * missing, and so does x / 0 or x % 0; a comparison with a missing side is
 * false (HXQ_NE true). A path with [*] may only be a whole side of a
 * comparison, the other side without one (HXQ_E_INVALID). A side of only
 * values and parameters is computed when the query opens, so a path
 * compared with it can be answered from an index, as with hxq_q_cmp.
 *   HXQ_FN_ABS, _FLOOR, _CEIL, _ROUND (halves away from zero), _TRUNC: one
 *          number; HXQ_FN_LENGTH: text in code points, bytes, an array's
 *          elements, a map's entries; HXQ_FN_LOWER, _UPPER: text, ASCII
 *          letters only; HXQ_FN_COALESCE: the first of 2 to 16 that is
 *          present.
 */
typedef enum hxq_arith
{
    HXQ_ADD, HXQ_SUB, HXQ_MUL, HXQ_DIV, HXQ_MOD
} hxq_arith;

typedef enum hxq_fn
{
    HXQ_FN_ABS, HXQ_FN_FLOOR, HXQ_FN_CEIL, HXQ_FN_ROUND, HXQ_FN_TRUNC,
    HXQ_FN_LENGTH, HXQ_FN_LOWER, HXQ_FN_UPPER, HXQ_FN_COALESCE
} hxq_fn;

HXQ_API hxq_qn hxq_x_path(hxq_query *q, const char *path);          /* the value at a path */
HXQ_API hxq_qn hxq_x_value(hxq_query *q, hxq_value v);              /* a value or parameter */
HXQ_API hxq_qn hxq_x_arith(hxq_query *q, hxq_arith op, hxq_qn a, hxq_qn b);
HXQ_API hxq_qn hxq_x_neg(hxq_query *q, hxq_qn a);
HXQ_API hxq_qn hxq_x_fn(hxq_query *q, hxq_fn f, const hxq_qn *args, uint32_t n);
/* a op b, two expressions; hxq_q_cmp(q, p, op, v) is
 * hxq_q_cmpx(q, hxq_x_path(q, p), op, hxq_x_value(q, v)). */
HXQ_API hxq_qn hxq_q_cmpx(hxq_query *q, hxq_qn a, hxq_op op, hxq_qn b);
/* The expression a equals one of v[0..n). */
HXQ_API hxq_qn hxq_q_inx(hxq_query *q, hxq_qn a, const hxq_value *v, uint32_t n);

/* HXQ_OK, or the failure a builder kept. */
HXQ_API hxq_status hxq_query_status(const hxq_query *q);

/* Run the filter rooted at node (it replaces any earlier one). */
HXQ_API hxq_status hxq_query_where(hxq_query *q, hxq_qn node);

/* Then order by path (appended to the order so far); desc: descending. */
HXQ_API hxq_status hxq_query_order(hxq_query *q, const char *path, int desc);
/* Then order by the value of expression e (missing first, as a missing
 * path). In an aggregate query its paths name fields of the rows, as
 * order by's do (HXQ_E_INVALID at the open if one does not). */
HXQ_API hxq_status hxq_query_orderx(hxq_query *q, hxq_qn e, int desc);

/* At most limit results, after skipping offset of them. */
HXQ_API hxq_status hxq_query_limit(hxq_query *q, uint64_t limit);
HXQ_API hxq_status hxq_query_offset(hxq_query *q, uint64_t offset);

/*
 * Aggregates (docs/QUERY.md, "Aggregates"): a query with a group path or
 * an aggregate gives rows instead of documents, one for each group of the
 * matching documents whose values at the group paths are equal (one row
 * over all of them without a group path, also when none match). A row is
 * a canonical CBOR map: each group path's value under the path as written
 * (absent where the path is missing), then each aggregate's result under
 * its name (NULL: "count(*)", "sum(a.b)", ... with the path as written).
 * hxq_cursor_next gives it with *idlen 0 (a row has no id). order by names
 * fields of the rows (a group path, or an aggregate's name written as one
 * name: HXQ_E_INVALID at the open if one is neither); ties, and rows
 * without an order, go by the group values. A name used twice, empty or
 * not UTF-8: HXQ_E_INVALID.
 *   HXQ_AGG_COUNT  path NULL: the documents; else those where it is present
 *   HXQ_AGG_SUM    the numbers there, exactly: an integer when the exact total
 *                  is one that fits int64 or uint64 (1 and 1.0 are the same
 *                  here too), else that total rounded once to a double; 0
 *                  over none
 *   HXQ_AGG_AVG    their exact mean, rounded once to a double; null over none
 *   HXQ_AGG_MIN, HXQ_AGG_MAX  the least, greatest value there of any class,
 *                  in the query order; null when none has one
 *   HXQ_AGG_COUNT_DISTINCT  how many distinct values are there, by the
 *                  query's equality (1 and 1.0 are one, so is every NaN);
 *                  its default name "count(distinct a.b)"
 * Group values, min and max are written in a canonical form: a number that
 * is integral and fits int64 or uint64 as an integer, any other as a
 * double, inside arrays and maps too (so 1 and 1.0 are one group, "1").
 */
typedef enum hxq_agg
{
    HXQ_AGG_COUNT, HXQ_AGG_SUM, HXQ_AGG_MIN, HXQ_AGG_MAX, HXQ_AGG_AVG,
    HXQ_AGG_COUNT_DISTINCT
} hxq_agg;

HXQ_API hxq_status hxq_query_group(hxq_query *q, const char *path);
HXQ_API hxq_status hxq_query_agg(hxq_query *q, hxq_agg kind, const char *path,
                                 const char *name);

/*
 * A plain item of select (docs/QUERY.md): path, named name (NULL: the
 * path as written). Without a group path or an aggregate, the query is a
 * projection: its documents, filtered, ordered and sliced as without the
 * items, each given (with its id) as a canonical map of the items present
 * in it, their values as the document has them. In an aggregate query an
 * item must be a group path, and names that group's field in the rows.
 * A name used twice, or an item that is no group path of an aggregate
 * query: HXQ_E_INVALID at the open.
 */
HXQ_API hxq_status hxq_query_field(hxq_query *q, const char *path, const char *name);

/*
 * Expressions in rows (docs/QUERY.md, "Expressions in rows"), each named
 * name (required: HXQ_E_INVALID for NULL or ""):
 *   hxq_x_agg      an aggregate of expression e (-1: count(*)), as a node
 *                  for hxq_query_selectx (an aggregate inside one is
 *                  HXQ_E_INVALID, and so is one anywhere else: filters,
 *                  orders, groups)
 *   hxq_query_selectx  an item of select: an aggregate (hxq_x_agg), a value
 *                  computed from each document (a projection's), or in an
 *                  aggregate query an item over the rows, of aggregates
 *                  and of the row fields its paths name (group fields and
 *                  aggregates' names: HXQ_E_INVALID at the open otherwise),
 *                  e.g. max(t) - min(t)
 *   hxq_query_groupx   group by expression e's value (missing values one
 *                  group more); its field is name, which plain items and
 *                  expressions over the rows name it by
 * A path alone in hxq_query_selectx is hxq_query_field's plain item.
 */
HXQ_API hxq_qn hxq_x_agg(hxq_query *q, hxq_agg kind, hxq_qn e);
HXQ_API hxq_status hxq_query_selectx(hxq_query *q, hxq_qn e, const char *name);
HXQ_API hxq_status hxq_query_groupx(hxq_query *q, hxq_qn e, const char *name);

/* Keep only the rows of an aggregate query that satisfy the filter rooted
 * at node (built with hxq_q_*, expressions too), whose paths name fields
 * of the rows as order by's do; checked before order, offset and limit.
 * HXQ_E_INVALID at the open in a query that is not an aggregate one, or for
 * a path that names no field of the rows. */
HXQ_API hxq_status hxq_query_having(hxq_query *q, hxq_qn node);

/*
 * Updates (docs/QUERY.md, "Updates"): a query with actions changes the
 * documents it matches instead of giving them (hxq_query_update), or one
 * document by id (hxq_doc_update). An action's value is an expression,
 * computed from the document as it was before the update, so
 * set a = b, set b = a swaps two fields:
 *   hxq_query_set    the value of e at path, the maps on the way made if
 *                    missing; e missing: as unset
 *   hxq_query_unset  the field, or an array's element (the later ones move
 *                    up), removed; nothing if absent
 *   hxq_query_push   e's value appended to the array at path (made, if
 *                    path is missing); nothing if e is missing
 *   hxq_query_add    the same, unless an element equals it already
 *   hxq_query_pull   every element equal to e's value removed; nothing if
 *                    path or e is missing. Or e a condition (hxq_q_cmp...):
 *                    every element that satisfies it, its paths starting
 *                    at the element as in hxq_q_elem
 * An array's indexes are those of the document as it was, whatever other
 * elements are removed. A path with [*], or two actions on one path or on
 * a path inside another's, is HXQ_E_INVALID; a failure other than
 * HXQ_E_BUSY (a cursor of q open) is kept, as the builders' are.
 */
HXQ_API hxq_status hxq_query_set(hxq_query *q, const char *path, hxq_qn e);
HXQ_API hxq_status hxq_query_unset(hxq_query *q, const char *path);
HXQ_API hxq_status hxq_query_push(hxq_query *q, const char *path, hxq_qn e);
HXQ_API hxq_status hxq_query_add(hxq_query *q, const char *path, hxq_qn e);
HXQ_API hxq_status hxq_query_pull(hxq_query *q, const char *path, hxq_qn e);

/*
 * Run q's actions on every document it matches (its filter; order, offset
 * and limit choose some): all of them or, if one cannot be changed, none.
 * *matched: how many it matched; *changed: how many of them came out
 * different, the only ones written (either may be NULL; both 0 after a
 * failure). The matches are found first, their ids kept in memory, then
 * changed in id order, so none is met twice. A document expires when it
 * did before (no clock needed), and becomes no other id.
 *
 * With no transaction open the update is one of its own (HXQ_E_FORMAT
 * below format 3, HXQ_E_BUSY with another docs handle attached). Inside
 * one, every refusal is found before anything is written, and leaves the
 * transaction open and as it was; but if memory or the storage fails after
 * a first document was written, the transaction has failed: every later
 * write in it and hxq_docs_commit return that status, and only
 * hxq_docs_rollback (or a close) ends it.
 *
 * Refused: HXQ_E_TYPE for a document whose shape does not allow an action
 * (a step into a value that is no map or array, an index past an array's
 * end, push, add or pull on a value that is no array); HXQ_E_TOO_LARGE for
 * one that would pass max_value_len or nest too deep; HXQ_E_EXISTS for a
 * value of a unique index that another document has at that moment (so
 * swapping two is refused). HXQ_E_INVALID: no actions, a parameter not
 * bound, or q has groups, aggregates or select items (and hxq_query_open
 * refuses a query with actions). HXQ_NOT_FOUND: no such collection.
 * HXQ_E_BUSY while a cursor is open.
 */
HXQ_API hxq_status hxq_query_update(hxq_docs *docs, const char *coll, hxq_query *q,
                                    uint64_t *matched, uint64_t *changed);

/* hxq_doc_update's flag: a document that is absent (or has expired) is
 * made, the actions run on an empty map; it never expires. */
#define HXQ_UPDATE_UPSERT 1u

/* The same for the document id: HXQ_NOT_FOUND if it is absent or has
 * expired, unless flags has HXQ_UPDATE_UPSERT. One write, so no
 * transaction of its own. *changed (if not NULL): 1 if it was written. A
 * filter, order, limit or offset in q is HXQ_E_INVALID, not ignored. */
HXQ_API hxq_status hxq_doc_update(hxq_docs *docs, const char *coll, const void *id,
                                  uint32_t idlen, hxq_query *q, uint32_t flags, int *changed);

/* Give parameter i (as in hxq_v_param(i)) a value; HXQ_E_INVALID if no
 * node uses it, or v is itself a parameter. Rebinding is fine. */
HXQ_API hxq_status hxq_query_bind(hxq_query *q, uint32_t i, hxq_value v);

/*
 * Run q over the collection: a cursor over the matching documents.
 * HXQ_NOT_FOUND if there is no such collection; HXQ_E_INVALID if a
 * parameter is not bound, or q has actions (hxq_query_update runs those).
 * With an order, every match is collected and sorted here (keeping only
 * offset + limit of them when there is a limit): the ids and order fields
 * in memory, HXQ_E_NOMEM if they do not fit. While a cursor is open,
 * document writes are HXQ_E_BUSY, and so are changes to q. q NULL: every
 * document, as hxq_doc_scan.
 */
HXQ_API hxq_status hxq_query_open(hxq_docs *docs, const char *coll, hxq_query *q,
                                  hxq_cursor **out);

/*
 * The plan q would take over the collection now, as a document (canonical
 * CBOR, in a block for hxq_doc_free; hxq_doc_json makes it text): whether it
 * reads the collection or an index, which, and for every index declared why
 * it is used or not. docs/QUERY.md, "The plan of a query", has its fields;
 * a later version may add some, and may choose other plans. Nothing is read
 * or built. An update is explained as the search for its matches. It is
 * refused as hxq_query_open (or hxq_query_update) would refuse q.
 */
HXQ_API hxq_status hxq_query_explain(hxq_docs *docs, const char *coll, hxq_query *q, void **doc,
                                     size_t *len);

/*
 * Parse a query in the QL (docs/QUERY.md) into a new query, the same one
 * the builders would make:
 *
 *   age >= 30 and (name = ? or tags[0] in ["a", "b"]) order by age desc limit 10
 *
 * or, from a text that starts with actions, an update for hxq_query_update
 * or hxq_doc_update (hxq_query_open refuses it):
 *
 *   set n = n + 1, unset draft, push tags ? where n < 10 order by t limit 5
 *
 * (so a text from someone who may only read is run with hxq_query_open,
 * never with hxq_query_update: it may bring actions of its own).
 *
 * text[0..len) need not be NUL-terminated. Then bind its parameters and
 * open it as any other. HXQ_E_SYNTAX if it does not parse: *err_at (if
 * not NULL) is the offset of the byte where it went wrong, and *err_msg
 * (if not NULL) a short message (static); no query is made.
 */
HXQ_API hxq_status hxq_query_parse(hxq_docs *docs, const char *text, size_t len,
                                   hxq_query **out, size_t *err_at, const char **err_msg);

/* ---- cursors -------------------------------------------------------------------------- */

/*
 * Every document of the collection, in no particular order (today: in id
 * order when the database's ordered index is built, hxql.h, and then
 * only the collection's keys are read; else as they were last written,
 * reading every key). HXQ_NOT_FOUND if there is no such collection.
 * While a cursor is open, writes are HXQ_E_BUSY, as with iterators.
 */
HXQ_API hxq_status hxq_doc_scan(hxq_docs *docs, const char *coll, hxq_cursor **out);

/* The next document: its id and canonical CBOR, valid until the next call
 * or the close. HXQ_NOT_FOUND at the end; HXQ_E_CORRUPT if a stored
 * document is malformed. */
HXQ_API hxq_status hxq_cursor_next(hxq_cursor *cur, const void **id, uint32_t *idlen,
                                   const void **doc, size_t *len);

HXQ_API void hxq_cursor_close(hxq_cursor *cur);

/* ---- document snapshots ------------------------------------------------------------ */

/*
 * A document snapshot: the documents as they are now (a key-value
 * snapshot, hxql.h) and the collections as they are now (names, counts,
 * index declarations), kept while writes go on. Gets, scans and queries
 * on it give what they gave on the database at the moment it was taken.
 *
 * HXQ_E_BUSY inside a transaction. While one is open, document writes and
 * transactions work as usual; hxq_docs_close, compaction and
 * hxq_docs_refresh are HXQ_E_BUSY. Its cursors never make writes busy;
 * hxq_dsnap_close is HXQ_E_BUSY while one is open. A write may be
 * HXQ_E_NOMEM for the snapshot's record of what it replaced, before
 * anything is written.
 */
typedef struct hxq_dsnap hxq_dsnap;
HXQ_API hxq_status hxq_docs_snapshot(hxq_docs *docs, hxq_dsnap **out);
HXQ_API hxq_status hxq_dsnap_close(hxq_dsnap *s);

/* Its key-value snapshot: hxq_snap_pos, hxq_snap_get and the rest (not
 * hxq_snap_close: hxq_dsnap_close closes it). */
HXQ_API hxq_snap *hxq_dsnap_kv(hxq_dsnap *s);

/* As hxq_coll_info, hxq_coll_at and hxq_index_at, at the snapshot. */
HXQ_API hxq_status hxq_dsnap_coll_info(hxq_dsnap *s, const char *name, uint64_t *count);
HXQ_API hxq_status hxq_dsnap_coll_at(hxq_dsnap *s, uint32_t i, const char **name,
                                     uint64_t *count);
HXQ_API hxq_status hxq_dsnap_index_at(hxq_dsnap *s, const char *coll, uint32_t i,
                                      const char **path);

/* As hxq_doc_get and hxq_doc_get_json, at the snapshot (hxq_doc_free on
 * its docs handle frees what they give). */
HXQ_API hxq_status hxq_dsnap_doc_get(hxq_dsnap *s, const char *coll, const void *id,
                                     uint32_t idlen, void **doc, size_t *len);
HXQ_API hxq_status hxq_dsnap_doc_get_json(hxq_dsnap *s, const char *coll, const void *id,
                                          uint32_t idlen, char **json, size_t *len);

/*
 * As hxq_doc_scan and hxq_query_open, at the snapshot: q is a query of
 * the snapshot's docs handle. A scan goes in id order. A query may use an
 * index the database has built now (it never builds one): the index gives
 * the documents unchanged since the snapshot, and those changed since are
 * read as they were. Such a cursor takes all its results when it opens,
 * as an ordered query does (memory for their ids and order fields).
 */
HXQ_API hxq_status hxq_dsnap_scan(hxq_dsnap *s, const char *coll, hxq_cursor **out);
HXQ_API hxq_status hxq_dsnap_query_open(hxq_dsnap *s, const char *coll, hxq_query *q,
                                        hxq_cursor **out);
/* The plan q would take there (as hxq_query_explain). */
HXQ_API hxq_status hxq_dsnap_query_explain(hxq_dsnap *s, const char *coll, hxq_query *q,
                                           void **doc, size_t *len);

/*
 * A copy of the snapshot, as hxq_snap_copy_to and its steps (hxql.h),
 * whose checkpoint carries the snapshot's collections: a docs handle on
 * the copy starts from them instead of reading every key.
 */
HXQ_API hxq_status hxq_dsnap_copy_to(hxq_dsnap *s, const hxq_storage *dst);
HXQ_API hxq_status hxq_dsnap_copy_begin(hxq_dsnap *s, const hxq_storage *dst);
HXQ_API hxq_status hxq_dsnap_copy_step(hxq_dsnap *s, uint64_t budget, int *done);
HXQ_API hxq_status hxq_dsnap_copy_abort(hxq_dsnap *s);

#ifdef __cplusplus
}
#endif

#endif /* HXQ_ENABLE_DOCS */
#endif /* HXQ_DOC_H */
