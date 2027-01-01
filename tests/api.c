/*
 * api: the public interface pinned (docs/STABILITY.md). Every function is
 * there, every status, flag and enum has its number, every struct its size
 * and fields where they are, for 64-bit and 32-bit targets. A line here may
 * be added; from 1.0 on, none may be changed or taken away. Reserved fields
 * must be 0. tests/api_check.sh compares these lists, and a shared
 * library's names, with the headers.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#ifdef HXQ_ENABLE_DOCS
#  include "hxq_doc.h"
#endif

#include <string.h>

typedef void (*fn)(void);
typedef struct named_fn
{
    const char *name;
    fn f;
} named_fn;
#define P(f) { #f, (fn)f }

static const named_fn functions[] = {
    P(hxq_version),
    P(hxq_random_os),
    P(hxq_options_init),
    P(hxq_options_resolve),
    P(hxq_status_str),
    P(hxq_storage_ram),
    P(hxq_storage_flash),
    P(hxq_storage_flash_other),
    P(hxq_storage_flash_bank),
    P(hxq_storage_file),
    P(hxq_open),
    P(hxq_close),
    P(hxq_put_expiring),
    P(hxq_expires),
    P(hxq_purge_step),
    P(hxq_put),
    P(hxq_delete),
    P(hxq_exists),
    P(hxq_get),
    P(hxq_get_alloc),
    P(hxq_free),
    P(hxq_sync),
    P(hxq_count),
    P(hxq_get_stats),
    P(hxq_compact),
    P(hxq_compact_crypto),
    P(hxq_compact_to),
    P(hxq_compact_begin),
    P(hxq_compact_begin_to),
    P(hxq_compact_step),
    P(hxq_compact_abort),
    P(hxq_begin),
    P(hxq_commit),
    P(hxq_rollback),
    P(hxq_checkpoint),
    P(hxq_refresh),
    P(hxq_iter_open),
    P(hxq_iter_next),
    P(hxq_iter_value),
    P(hxq_iter_close),
    P(hxq_iter_open_range),
    P(hxq_iter_open_prefix),
    P(hxq_iter_seek),
    P(hxq_ns_open),
    P(hxq_ns_close),
    P(hxq_ns_put),
    P(hxq_ns_put_expiring),
    P(hxq_ns_get),
    P(hxq_ns_get_alloc),
    P(hxq_ns_exists),
    P(hxq_ns_expires),
    P(hxq_ns_delete),
    P(hxq_ns_count),
    P(hxq_ns_iter_open_range),
    P(hxq_ns_iter_open_prefix),
    P(hxq_ns_drop),
    P(hxq_ns_at),
    P(hxq_snapshot),
    P(hxq_snap_get),
    P(hxq_snap_get_alloc),
    P(hxq_snap_exists),
    P(hxq_snap_count),
    P(hxq_snap_iter_open),
    P(hxq_snap_iter_open_range),
    P(hxq_snap_iter_open_prefix),
    P(hxq_snap_close),
    P(hxq_snap_pos),
    P(hxq_snap_copy_to),
    P(hxq_snap_copy_begin),
    P(hxq_snap_copy_step),
    P(hxq_snap_copy_abort),
    P(hxq_snap_ns_get),
    P(hxq_snap_ns_get_alloc),
    P(hxq_snap_ns_exists),
    P(hxq_snap_ns_iter_open_range),
    P(hxq_snap_ns_iter_open_prefix),
    P(hxq_feed_open),
    P(hxq_feed_next),
    P(hxq_feed_value),
    P(hxq_feed_pos),
    P(hxq_feed_close),
    P(hxq_apply),
    P(hxq_replica_pos),
    P(hxq_replica_reset),
    P(hxq_replicate),
#ifdef HXQ_ENABLE_DOCS
    P(hxq_docs_open),
    P(hxq_docs_close),
    P(hxq_docs_compact),
    P(hxq_docs_compact_to),
    P(hxq_docs_compact_begin),
    P(hxq_docs_compact_begin_to),
    P(hxq_docs_compact_step),
    P(hxq_docs_compact_abort),
    P(hxq_docs_begin),
    P(hxq_docs_commit),
    P(hxq_docs_rollback),
    P(hxq_docs_refresh),
    P(hxq_doc_free),
    P(hxq_coll_create),
    P(hxq_coll_drop),
    P(hxq_coll_info),
    P(hxq_coll_at),
    P(hxq_index_create),
    P(hxq_index_create_unique),
    P(hxq_index_drop),
    P(hxq_index_at),
    P(hxq_index_state),
    P(hxq_index_build),
    P(hxq_index_check),
    P(hxq_doc_put),
    P(hxq_doc_put_json),
    P(hxq_doc_insert),
    P(hxq_doc_insert_json),
    P(hxq_doc_put_expiring),
    P(hxq_doc_put_json_expiring),
    P(hxq_doc_insert_expiring),
    P(hxq_doc_insert_json_expiring),
    P(hxq_doc_expires),
    P(hxq_docs_purge_step),
    P(hxq_doc_id),
    P(hxq_doc_get),
    P(hxq_doc_get_json),
    P(hxq_doc_json),
    P(hxq_doc_delete),
    P(hxq_v_null),
    P(hxq_v_bool),
    P(hxq_v_int),
    P(hxq_v_uint),
    P(hxq_v_float),
    P(hxq_v_text),
    P(hxq_v_textn),
    P(hxq_v_bytes),
    P(hxq_v_param),
    P(hxq_query_new),
    P(hxq_query_free),
    P(hxq_q_cmp),
    P(hxq_q_in),
    P(hxq_q_exists),
    P(hxq_q_elem),
    P(hxq_query_each),
    P(hxq_q_and),
    P(hxq_q_or),
    P(hxq_q_not),
    P(hxq_q_all),
    P(hxq_q_any),
    P(hxq_x_path),
    P(hxq_x_value),
    P(hxq_x_arith),
    P(hxq_x_neg),
    P(hxq_x_fn),
    P(hxq_q_cmpx),
    P(hxq_q_inx),
    P(hxq_query_status),
    P(hxq_query_where),
    P(hxq_query_order),
    P(hxq_query_orderx),
    P(hxq_query_limit),
    P(hxq_query_offset),
    P(hxq_query_group),
    P(hxq_query_agg),
    P(hxq_query_field),
    P(hxq_x_agg),
    P(hxq_query_selectx),
    P(hxq_query_groupx),
    P(hxq_query_having),
    P(hxq_query_set),
    P(hxq_query_unset),
    P(hxq_query_push),
    P(hxq_query_add),
    P(hxq_query_pull),
    P(hxq_query_update),
    P(hxq_doc_update),
    P(hxq_query_bind),
    P(hxq_query_open),
    P(hxq_query_explain),
    P(hxq_query_parse),
    P(hxq_doc_scan),
    P(hxq_cursor_next),
    P(hxq_cursor_close),
    P(hxq_docs_snapshot),
    P(hxq_dsnap_close),
    P(hxq_dsnap_kv),
    P(hxq_dsnap_coll_info),
    P(hxq_dsnap_coll_at),
    P(hxq_dsnap_index_at),
    P(hxq_dsnap_doc_get),
    P(hxq_dsnap_doc_get_json),
    P(hxq_dsnap_scan),
    P(hxq_dsnap_query_open),
    P(hxq_dsnap_query_explain),
    P(hxq_dsnap_copy_to),
    P(hxq_dsnap_copy_begin),
    P(hxq_dsnap_copy_step),
    P(hxq_dsnap_copy_abort),
#endif
};

HXTEST(every_function_is_there)
{
    size_t i, j, n = sizeof functions / sizeof *functions;
    for (i = 0; i < n; i++) {
        HXCHECK(functions[i].f != NULL);
        for (j = i + 1; j < n; j++)
            HXCHECK(strcmp(functions[i].name, functions[j].name) != 0);
    }
}

typedef struct named_value
{
    const char *name;
    long long is, want;
} named_value;
#define V(n, v) { #n, (long long)(n), v }

static const named_value values[] = {
    V(HXQ_OK, 0),
    V(HXQ_NOT_FOUND, 1),
    V(HXQ_E_INVALID, 2),
    V(HXQ_E_NOMEM, 3),
    V(HXQ_E_IO, 4),
    V(HXQ_E_CORRUPT, 5),
    V(HXQ_E_TOO_LARGE, 6),
    V(HXQ_E_FORMAT, 7),
    V(HXQ_E_READONLY, 8),
    V(HXQ_E_BUSY, 9),
    V(HXQ_E_LOCKED, 10),
    V(HXQ_E_SYNTAX, 11),
    V(HXQ_E_STALE, 12),
    V(HXQ_E_EXISTS, 13),
    V(HXQ_E_KEY, 14),
    V(HXQ_E_TYPE, 15),
    V(HXQ_OPEN_CREATE, 0x1),
    V(HXQ_OPEN_READONLY, 0x2),
    V(HXQ_OPEN_RAM, 0x4),
    V(HXQ_OPEN_SYNC_WRITES, 0x8),
    V(HXQ_OPEN_NOLOCK, 0x10),
    V(HXQ_OPEN_SHARED, 0x20),
    V(HXQ_OPEN_CHECK_ALL, 0x40),
    V(HXQ_OPEN_SAVE_INDEXES, 0x100),
    V(HXQ_OPEN_ORDERED, 0x80),
    V(HXQ_OPEN_COMPOUND_INDEXES, 0x200),
    V(HXQ_DEFAULT_MAX_KEY, 1024),
    V(HXQ_MAX_KEY_CAP, 65535),
    V(HXQ_DEFAULT_MAX_VALUE, 16777216),
    V(HXQ_MAX_VALUE_CAP, 1073741824),
    V(HXQ_CHECKPOINT_NEVER, 4294967295),
    V(HXQ_ITER_REVERSE, 1),
    V(HXQ_CHANGE_PUT, 1),
    V(HXQ_CHANGE_DELETE, 2),
    V(HXQ_APPLY_RESET, 1),
#ifdef HXQ_ENABLE_DOCS
    V(HXQ_INDEX_BUILT, 1),
    V(HXQ_INDEX_LOADED, 2),
    V(HXQ_INDEX_UNIQUE, 4),
    V(HXQ_QN_ERROR, -1),
    V(HXQ_QUERY_MAX_DEPTH, 64),
    V(HXQ_UPDATE_UPSERT, 1),
    V(HXQ_EQ, 0),
    V(HXQ_NE, 1),
    V(HXQ_LT, 2),
    V(HXQ_LE, 3),
    V(HXQ_GT, 4),
    V(HXQ_GE, 5),
    V(HXQ_V_NULL, 0),
    V(HXQ_V_BOOL, 1),
    V(HXQ_V_INT, 2),
    V(HXQ_V_UINT, 3),
    V(HXQ_V_FLOAT, 4),
    V(HXQ_V_TEXT, 5),
    V(HXQ_V_BYTES, 6),
    V(HXQ_V_PARAM, 7),
    V(HXQ_ADD, 0),
    V(HXQ_SUB, 1),
    V(HXQ_MUL, 2),
    V(HXQ_DIV, 3),
    V(HXQ_MOD, 4),
    V(HXQ_FN_ABS, 0),
    V(HXQ_FN_FLOOR, 1),
    V(HXQ_FN_CEIL, 2),
    V(HXQ_FN_ROUND, 3),
    V(HXQ_FN_TRUNC, 4),
    V(HXQ_FN_LENGTH, 5),
    V(HXQ_FN_LOWER, 6),
    V(HXQ_FN_UPPER, 7),
    V(HXQ_FN_COALESCE, 8),
    V(HXQ_AGG_COUNT, 0),
    V(HXQ_AGG_SUM, 1),
    V(HXQ_AGG_MIN, 2),
    V(HXQ_AGG_MAX, 3),
    V(HXQ_AGG_AVG, 4),
    V(HXQ_AGG_COUNT_DISTINCT, 5),
#endif
};

HXTEST(every_number_is_what_it_was)
{
    size_t i;
    for (i = 0; i < sizeof values / sizeof *values; i++) {
        if (values[i].is != values[i].want)
            hxtests_note("%s is %lld, not %lld", values[i].name, values[i].is, values[i].want);
        HXCHECK(values[i].is == values[i].want);
    }
}

/* A struct's size, or a field's offset: where pointers are 8 bytes (Linux
 * and Windows alike), and where they are 4 and uint64_t is aligned to 8
 * (ARM). */
typedef struct place
{
    const char *name;
    size_t is, want64, want32;
} place;
#define S(t, a, b) { #t, sizeof(t), a, b }
#define F(t, f, a, b) { #t "." #f, offsetof(t, f), a, b }

static const place places[] = {
    S(hxq_allocator, 32, 16),
    F(hxq_allocator, alloc, 0, 0),
    F(hxq_allocator, realloc, 8, 4),
    F(hxq_allocator, free, 16, 8),
    F(hxq_allocator, user, 24, 12),
    S(hxq_storage, 56, 28),
    F(hxq_storage, read, 0, 0),
    F(hxq_storage, append, 8, 4),
    F(hxq_storage, size, 16, 8),
    F(hxq_storage, sync, 24, 12),
    F(hxq_storage, truncate, 32, 16),
    F(hxq_storage, close, 40, 20),
    F(hxq_storage, ctx, 48, 24),
    S(hxq_flash, 40, 24),
    F(hxq_flash, read, 0, 0),
    F(hxq_flash, program, 8, 4),
    F(hxq_flash, erase, 16, 8),
    F(hxq_flash, block_size, 24, 12),
    F(hxq_flash, block_count, 28, 16),
    F(hxq_flash, ctx, 32, 20),
    S(hxq_crypto, 80, 72),
    F(hxq_crypto, key, 0, 0),
    F(hxq_crypto, random, 32, 32),
    F(hxq_crypto, random_ctx, 40, 36),
    F(hxq_crypto, reserved, 48, 40),
    S(hxq_options, 152, 120),
    F(hxq_options, alloc, 0, 0),
    F(hxq_options, storage, 8, 4),
    F(hxq_options, flags, 16, 8),
    F(hxq_options, max_key_len, 20, 12),
    F(hxq_options, max_value_len, 24, 16),
    F(hxq_options, initial_buckets, 28, 20),
    F(hxq_options, checkpoint_bytes, 32, 24),
    F(hxq_options, compress_min, 36, 28),
    F(hxq_options, compact_step_bytes, 40, 32),
    F(hxq_options, clock, 48, 36),
    F(hxq_options, clock_ctx, 56, 40),
    F(hxq_options, purge_step_bytes, 64, 44),
    F(hxq_options, crypto, 72, 48),
    F(hxq_options, format, 80, 52),
    F(hxq_options, reserved, 88, 56),
    S(hxq_stats, 192, 192),
    F(hxq_stats, keys, 0, 0),
    F(hxq_stats, log_bytes, 8, 8),
    F(hxq_stats, live_bytes, 16, 16),
    F(hxq_stats, recovered_bytes, 24, 24),
    F(hxq_stats, format_major, 32, 32),
    F(hxq_stats, checkpoint_at, 40, 40),
    F(hxq_stats, ordered_bytes, 48, 48),
    F(hxq_stats, epoch, 56, 56),
    F(hxq_stats, compact_copied, 64, 64),
    F(hxq_stats, compact_left, 72, 72),
    F(hxq_stats, compress_in, 80, 80),
    F(hxq_stats, compress_out, 88, 88),
    F(hxq_stats, purged, 96, 96),
    F(hxq_stats, snapshots, 104, 104),
    F(hxq_stats, snapshot_bytes, 112, 112),
    F(hxq_stats, encrypted, 120, 120),
    F(hxq_stats, reserved, 128, 128),
    S(hxq_pos, 16, 16),
    F(hxq_pos, epoch, 0, 0),
    F(hxq_pos, off, 8, 8),
    S(hxq_change, 80, 64),
    F(hxq_change, op, 0, 0),
    F(hxq_change, key, 8, 4),
    F(hxq_change, klen, 16, 8),
    F(hxq_change, vlen, 20, 12),
    F(hxq_change, val, 24, 16),
    F(hxq_change, last, 32, 20),
    F(hxq_change, expires, 40, 24),
    F(hxq_change, reserved, 48, 32),
#ifdef HXQ_ENABLE_DOCS
    S(hxq_value, 24, 16),
    F(hxq_value, type, 0, 0),
    F(hxq_value, v, 8, 8),
#endif
};

HXTEST(every_struct_is_laid_out_as_it_was)
{
    struct align
    {
        char c;
        uint64_t u;
    };
    size_t i;
    if (sizeof(void *) != 8 && !(sizeof(void *) == 4 && offsetof(struct align, u) == 8)) {
        hxtests_note("no layout is pinned for this target");
        return;
    }
    for (i = 0; i < sizeof places / sizeof *places; i++) {
        size_t want = sizeof(void *) == 8 ? places[i].want64 : places[i].want32;
        if (places[i].is != want)
            hxtests_note("%s is at (or of) %u, not %u", places[i].name, (unsigned)places[i].is,
                         (unsigned)want);
        HXCHECK_EQ_UINT(places[i].is, want);
    }
}

HXTEST(version_and_unknown_statuses)
{
    HXCHECK_EQ_UINT(hxq_version(), HXQ_VERSION);
    HXCHECK_EQ_UINT(HXQ_VERSION,
                    HXQ_VERSION_MAJOR * 10000 + HXQ_VERSION_MINOR * 100 + HXQ_VERSION_PATCH);
    HXCHECK_EQ_STR(hxq_status_str((hxq_status)999), "unknown status");
    HXCHECK_EQ_STR(hxq_status_str((hxq_status)-1), "unknown status");
}

static int a_random(void *ctx, void *buf, size_t n)
{
    (void)ctx;
    memset(buf, 7, n);
    return 0;
}

#define COUNT(a) (sizeof(a) / sizeof *(a))

/* A reserved field that is not 0 is refused wherever the caller fills the
 * struct, and is 0 in what the library fills, whatever was there. */
HXTEST(reserved_fields)
{
    hxq_options o, r;
    hxq_crypto k;
    hxq_stats st;
    hxq_change ch, got;
    hxq_pos end = { 1, 40 };
    hxq_db *db = NULL;
    hxq_feed *f = NULL;
    size_t i;

    memset(&o, 0xff, sizeof o);
    hxq_options_init(&o);
    for (i = 0; i < COUNT(o.reserved); i++) {
        HXCHECK(o.reserved[i] == 0);
        o.flags = HXQ_OPEN_RAM;
        o.reserved[i] = 1;
        HXCHECK_EQ_INT(hxq_options_resolve(&o, &r), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_open(NULL, &o, &db), HXQ_E_INVALID);
        o.reserved[i] = 0;
    }
    memset(&k, 0, sizeof k);
    k.random = a_random;
    o.crypto = &k;
    for (i = 0; i < COUNT(k.reserved); i++) {
        k.reserved[i] = 1;
        HXCHECK_EQ_INT(hxq_open(NULL, &o, &db), HXQ_E_INVALID);
        k.reserved[i] = 0;
    }
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    for (i = 0; i < COUNT(k.reserved); i++) {
        k.reserved[i] = 1;
        HXCHECK_EQ_INT(hxq_compact_crypto(db, &k), HXQ_E_INVALID);
        k.reserved[i] = 0;
    }
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_OK); /* (nothing of a refused one was kept) */

    memset(&ch, 0, sizeof ch);
    ch.op = HXQ_CHANGE_PUT;
    ch.key = "k";
    ch.klen = 1;
    for (i = 0; i < COUNT(ch.reserved); i++) {
        ch.reserved[i] = 1;
        HXCHECK_EQ_INT(hxq_apply(db, &ch, 1, &end, 0), HXQ_E_INVALID);
        ch.reserved[i] = 0;
    }
    HXCHECK_EQ_UINT(hxq_count(db), 0);
    HXREQUIRE_EQ_INT(hxq_apply(db, &ch, 1, &end, 0), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);

    memset(&st, 0xff, sizeof st);
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    for (i = 0; i < COUNT(st.reserved); i++)
        HXCHECK(st.reserved[i] == 0);
    memset(&got, 0xff, sizeof got);
    HXREQUIRE_EQ_INT(hxq_feed_open(db, NULL, &f), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_feed_next(f, &got), HXQ_OK);
    for (i = 0; i < COUNT(got.reserved); i++)
        HXCHECK(got.reserved[i] == 0);
    hxq_feed_close(f);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
}

/* A flag no version has is refused, so that a later one may mean something. */
HXTEST(unknown_flags)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_iter *it = NULL;
    hxq_storage st;
    hxq_pos end = { 1, 40 };
    int b;
    hxq_options_init(&o);
    for (b = 10; b < 32; b++) {
        o.flags = HXQ_OPEN_RAM | 1u << b;
        HXCHECK_EQ_INT(hxq_open(NULL, &o, &db), HXQ_E_INVALID);
    }
    o.flags = HXQ_OPEN_RAM;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    for (b = 1; b < 32; b++) {
        HXCHECK_EQ_INT(hxq_iter_open_range(db, NULL, 0, NULL, 0, 1u << b, &it), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_iter_open_prefix(db, "a", 1, 1u << b, &it), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_apply(db, NULL, 0, &end, 1u << b), HXQ_E_INVALID);
    }
    HXCHECK_EQ_INT(hxq_storage_file("never made", HXQ_OPEN_RAM, NULL, &st), HXQ_E_INVALID);
#ifdef HXQ_ENABLE_DOCS
    {
        hxq_docs *d = NULL;
        hxq_query *q = NULL;
        HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_parse(d, "set a = 1", 9, &q, NULL, NULL), HXQ_OK);
        for (b = 1; b < 32; b++)
            HXCHECK_EQ_INT(hxq_doc_update(d, "c", "i", 1, q, 1u << b, NULL), HXQ_E_INVALID);
        HXREQUIRE_EQ_INT(hxq_query_free(q), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
    }
#endif
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
}

HXTESTS_MAIN()
