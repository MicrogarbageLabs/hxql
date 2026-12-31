/*
 * unique: unique indexes (format 9.0, milestone 54). A model of a
 * collection under random puts and deletes, transactions (some rolled
 * back), unique indexes of one to three paths declared (refused when two
 * documents already share a value), dropped and declared again, and docs
 * handles opened again (so the indexes are built by the next write): each
 * write is refused (HXQ_E_EXISTS) exactly when the model says, leaving the
 * store and the log as they were, and the documents are a reference
 * database's that took only the accepted writes. Values equal across
 * classes (1 and 1.0, 0 and -0.0, [1] and [1.0]) are one value; values
 * whose index keys collide but differ are two; missing paths are never
 * checked. Then the rules, expired documents holding their values until a
 * purge, a replica following without checking, and every allocation
 * failing.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "hxq_doc.h"
#include "hxq_doc_internal.h"
#include "test_alloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static hxq_db *open_ram9(uint64_t (*clock)(void *))
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM | HXQ_OPEN_COMPOUND_INDEXES;
    o.clock = clock;
    o.format = 12;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    return db;
}

static hxq_docs *docs_of(hxq_db *db)
{
    hxq_docs *d = NULL;
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    return d;
}

static hxq_status putj(hxq_docs *d, const char *coll, const char *id, const char *json)
{
    return hxq_doc_put_json(d, coll, id, (uint32_t)strlen(id), json, strlen(json), NULL);
}

static uint64_t log_size(hxq_db *db)
{
    hxq_stats st;
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    return st.log_bytes;
}

/* Is the document there? */
static hxq_status doc_there(hxq_docs *d, const char *coll, const char *id)
{
    void *doc = NULL;
    size_t n = 0;
    hxq_status s = hxq_doc_get(d, coll, id, (uint32_t)strlen(id), &doc, &n);
    hxq_doc_free(d, doc);
    return s;
}

static uint32_t index_flags(hxq_docs *d, const char *coll, uint32_t i)
{
    uint32_t f = 0;
    HXREQUIRE_EQ_INT(hxq_index_state(d, coll, i, &f, NULL), HXQ_OK);
    return f;
}

/* ---- the model ------------------------------------------------------------------- */

#define NPOOL 15
#define NIDS 40
#define NF 3 /* a, b, c */

/* Values, and their class of equality: equal values share one. */
static const char *const pool[NPOOL] = {
    "1", "1.0", "2", "0", "-0.0", "\"x\"", "null", "[1]", "[1.0]", "{\"m\":1}",
    "\"abcdefghijklmnopq1\"", "\"abcdefghijklmnopq2\"", "9007199254740993",
    "9007199254740992", "true",
};
static const int eqcls[NPOOL] = { 0, 0, 1, 2, 2, 3, 4, 5, 5, 6, 7, 8, 9, 10, 11 };
static const char *const fname[NF] = { "a", "b", "c" };

/* The unique indexes a round may declare: paths as field numbers. */
typedef struct mindex
{
    const char *text;
    int np, f[NF];
    int zero;  /* its first path missing counts as 0 */
    int where; /* 1: only documents whose c is 2; 2: with b, c not null */
} mindex;
#define NMIX 7
static const mindex mix[NMIX] = {
    { "a", 1, { 0 }, 0, 0 },
    { "a, b", 2, { 0, 1 }, 0, 0 },
    { "b, c", 2, { 1, 2 }, 0, 0 },
    { "c, a, b", 3, { 2, 0, 1 }, 0, 0 },
    /* 12.0 (milestone 65): an expression, and of part of the collection */
    { "coalesce(a, 0), b", 2, { 0, 1 }, 1, 0 },
    { "a where c = 2", 1, { 0 }, 0, 1 },
    { "coalesce(b, 0) where exists(b) and c != null", 1, { 1 }, 1, 2 },
};

typedef struct world
{
    int present[NIDS];
    int v[NIDS][NF];   /* pool index, -1: missing */
    int declared[NMIX];   /* which of mix are declared (unique) */
} world;

static uint32_t rng;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

/* Is a document with values v one of index m's? */
static int in_part(const mindex *m, const int *v)
{
    int c = v[2] < 0 ? -1 : eqcls[v[2]];
    return m->where == 0 || (m->where == 1 ? c == 1 : v[1] >= 0 && c != 4);
}

/* Do values v and w (pool indexes) hold one value at index m's paths, none
 * missing? */
static int same_at(const mindex *m, const int *v, const int *w)
{
    int k;
    if (!in_part(m, v) || !in_part(m, w))
        return 0;
    for (k = 0; k < m->np; k++) {
        int a = v[m->f[k]], b = w[m->f[k]];
        if (k == 0 && m->zero) {
            a = a < 0 ? 3 : a; /* (pool's 0) */
            b = b < 0 ? 3 : b;
        }
        if (a < 0 || b < 0 || eqcls[a] != eqcls[b])
            return 0;
    }
    return 1;
}

/* Would document v as id clash with another, under a declared index? */
static int clashes(const world *w, int id, const int *v)
{
    int k, j;
    for (k = 0; k < NMIX; k++) {
        if (!w->declared[k])
            continue;
        for (j = 0; j < NIDS; j++)
            if (j != id && w->present[j] && same_at(&mix[k], v, w->v[j]))
                return 1;
    }
    return 0;
}

/* Do two present documents already share a value of mix[k]? */
static int has_dups(const world *w, int k)
{
    int i, j;
    for (i = 0; i < NIDS; i++)
        for (j = 0; j < i; j++)
            if (w->present[i] && w->present[j] && same_at(&mix[k], w->v[i], w->v[j]))
                return 1;
    return 0;
}

static void doc_json(int id, const int *v, char *out, size_t cap)
{
    size_t at = 0;
    int k;
    at += (size_t)snprintf(out + at, cap - at, "{\"n\":%d", id);
    for (k = 0; k < NF; k++)
        if (v[k] >= 0)
            at += (size_t)snprintf(out + at, cap - at, ",\"%s\":%s", fname[k], pool[v[k]]);
    snprintf(out + at, cap - at, "}");
}

/* The documents of d and ref agree, id by id; so do the counts; every
 * built index of d is a build's. */
static int agree(hxq_docs *d, hxq_docs *ref, const world *w)
{
    int i, ok = 1;
    uint64_t n1 = 0, n2 = 0, live = 0;
    uint32_t k, f;
    for (i = 0; i < NIDS; i++) {
        char id[16];
        char *j1 = NULL, *j2 = NULL;
        hxq_status s1, s2;
        snprintf(id, sizeof id, "k%d", i);
        s1 = hxq_doc_get_json(d, "u", id, (uint32_t)strlen(id), &j1, NULL);
        s2 = hxq_doc_get_json(ref, "u", id, (uint32_t)strlen(id), &j2, NULL);
        if (s1 != s2 || (s1 == HXQ_OK && strcmp(j1, j2) != 0) ||
            (s1 == HXQ_OK) != w->present[i])
            ok = 0;
        hxq_doc_free(d, j1);
        hxq_doc_free(ref, j2);
        live += (uint64_t)w->present[i];
    }
    hxq_coll_info(d, "u", &n1);
    hxq_coll_info(ref, "u", &n2);
    if (n1 != n2 || n1 != live)
        ok = 0;
    for (k = 0; hxq_index_state(d, "u", k, &f, NULL) == HXQ_OK; k++)
        if ((f & HXQ_INDEX_BUILT) && hxq_index_check(d, "u", k) != HXQ_OK)
            ok = 0;
    return ok;
}

/* Declare mix[k] unique in d: refused exactly when the model has two
 * documents sharing its value. */
static void declare(hxq_docs *d, world *w, int k, int *refused)
{
    hxq_status s = hxq_index_create_unique(d, "u", mix[k].text);
    int dups = has_dups(w, k);
    HXCHECK_EQ_INT(s, dups ? HXQ_E_EXISTS : HXQ_OK);
    if (s == HXQ_OK) {
        uint32_t last = 0;
        w->declared[k] = 1;
        while (hxq_index_state(d, "u", last + 1, NULL, NULL) == HXQ_OK)
            last++;
        HXCHECK_EQ_UINT(index_flags(d, "u", last), HXQ_INDEX_BUILT | HXQ_INDEX_UNIQUE);
    }
    *refused += s == HXQ_E_EXISTS;
}

HXTEST(random_writes_against_a_model, .timeout_ms = 300000)
{
    int round, refused = 0, accepted = 0, decl_refused = 0, in_txn_refused = 0, built = 0;
    int compared = 0;
    for (round = 0; round < 8; round++) {
        hxq_db *db = open_ram9(NULL), *rdb = open_ram9(NULL);
        hxq_docs *d = docs_of(db), *ref = docs_of(rdb);
        world w, saved;
        int step, in_txn = 0, k;
        memset(&w, 0, sizeof w);
        rng = 0x5EED5u ^ (uint32_t)round * 2654435761u;
        HXREQUIRE_EQ_INT(hxq_coll_create(d, "u"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_coll_create(ref, "u"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_index_create(d, "u", "c"), HXQ_OK); /* (not unique) */
        for (k = 0; k < NMIX; k++) /* some declared before any document */
            if (round % 4 != 3 && rnd() % 3 == 0)
                declare(d, &w, k, &decl_refused);
        for (step = 0; step < 1500; step++) {
            uint32_t r = rnd() % 100;
            int id = (int)(rnd() % NIDS);
            char ids[16];
            snprintf(ids, sizeof ids, "k%d", id);
            if (r < 62) { /* a put */
                int v[NF], clash;
                char json[200];
                uint64_t before = log_size(db);
                hxq_status s;
                for (k = 0; k < NF; k++) /* a few values each: clashes are common */
                    v[k] = rnd() % 8 == 0 ? -1 : (int)(rnd() % (k == 0 ? NPOOL : 6 + k * 3));
                doc_json(id, v, json, sizeof json);
                clash = clashes(&w, id, v);
                s = putj(d, "u", ids, json);
                HXCHECK_EQ_INT(s, clash ? HXQ_E_EXISTS : HXQ_OK);
                if (s == HXQ_E_EXISTS) {
                    HXCHECK_EQ_UINT(log_size(db), before); /* nothing written */
                    refused++;
                    in_txn_refused += in_txn;
                } else if (s == HXQ_OK) {
                    HXREQUIRE_EQ_INT(putj(ref, "u", ids, json), HXQ_OK);
                    w.present[id] = 1;
                    memcpy(w.v[id], v, sizeof v);
                    accepted++;
                }
            } else if (r < 77) { /* a delete */
                hxq_status s = hxq_doc_delete(d, "u", ids, (uint32_t)strlen(ids));
                HXCHECK_EQ_INT(s, w.present[id] ? HXQ_OK : HXQ_NOT_FOUND);
                if (s == HXQ_OK)
                    HXREQUIRE_EQ_INT(hxq_doc_delete(ref, "u", ids, (uint32_t)strlen(ids)),
                                     HXQ_OK);
                w.present[id] = 0;
            } else if (r < 82 && !in_txn) {
                HXREQUIRE_EQ_INT(hxq_docs_begin(d), HXQ_OK);
                HXREQUIRE_EQ_INT(hxq_docs_begin(ref), HXQ_OK);
                saved = w;
                in_txn = 1;
            } else if (r < 87 && in_txn) {
                if (rnd() % 2) {
                    HXREQUIRE_EQ_INT(hxq_docs_commit(d), HXQ_OK);
                    HXREQUIRE_EQ_INT(hxq_docs_commit(ref), HXQ_OK);
                } else { /* its writes and declarations never happened */
                    HXREQUIRE_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
                    HXREQUIRE_EQ_INT(hxq_docs_rollback(ref), HXQ_OK);
                    w = saved;
                }
                in_txn = 0;
            } else if (r < 91) { /* declare one (in a transaction too) */
                k = (int)(rnd() % NMIX);
                if (!w.declared[k])
                    declare(d, &w, k, &decl_refused);
            } else if (r < 94) { /* drop one */
                k = (int)(rnd() % NMIX);
                HXCHECK_EQ_INT(hxq_index_drop(d, "u", mix[k].text),
                               w.declared[k] ? HXQ_OK : HXQ_NOT_FOUND);
                w.declared[k] = 0;
            } else if (r < 97 && !in_txn) { /* indexes built again by the next write */
                HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
                d = docs_of(db);
                for (k = 0; hxq_index_state(d, "u", (uint32_t)k, NULL, NULL) == HXQ_OK; k++)
                    HXCHECK_EQ_UINT(index_flags(d, "u", (uint32_t)k) & HXQ_INDEX_BUILT, 0);
                built++;
            } else if (r < 98 && !in_txn) {
                HXREQUIRE_EQ_INT(hxq_docs_compact(d), HXQ_OK);
            }
            if (step % 50 == 49) {
                HXCHECK(agree(d, ref, &w));
                compared++;
            }
        }
        if (in_txn) {
            HXREQUIRE_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_docs_rollback(ref), HXQ_OK);
            w = saved;
        }
        HXCHECK(agree(d, ref, &w));
        HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
        HXCHECK_EQ_INT(hxq_docs_close(ref), HXQ_OK);
        hxq_close(db);
        hxq_close(rdb);
    }
    hxtests_note("%d writes accepted, %d refused (%d in a transaction); %d declarations "
                 "refused; %d reopens; %d comparisons",
                 accepted, refused, in_txn_refused, decl_refused, built, compared);
    HXCHECK(accepted > 2000 && refused > 500 && in_txn_refused > 100 && decl_refused > 20);
}

/* ---- the rules ------------------------------------------------------------------- */

HXTEST(rules)
{
    hxq_db *db = open_ram9(NULL);
    hxq_docs *d = docs_of(db);
    uint64_t id1 = 0, id2 = 0;
    char *j = NULL;

    /* declaring */
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "p", "email"), HXQ_OK);
    HXCHECK_EQ_UINT(index_flags(d, "p", 0), HXQ_INDEX_BUILT | HXQ_INDEX_UNIQUE); /* at once */
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "p", "\"email\""), HXQ_OK); /* already */
    HXCHECK_EQ_INT(hxq_index_create(d, "p", "email"), HXQ_E_INVALID); /* the other kind */
    HXCHECK_EQ_INT(hxq_index_create(d, "p", "name"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "p", "name"), HXQ_E_INVALID);
    HXCHECK_EQ_UINT(index_flags(d, "p", 1), 0);
    HXCHECK_EQ_INT(hxq_index_create_unique(NULL, "p", "a"), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "p", "a..b"), HXQ_E_INVALID);

    /* one value per document, by the query's equality */
    HXCHECK_EQ_INT(putj(d, "p", "ann", "{\"email\":\"a@x\",\"n\":1}"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "p", "bob", "{\"email\":\"a@x\"}"), HXQ_E_EXISTS);
    HXCHECK_EQ_INT(hxq_doc_get_json(d, "p", "bob", 3, &j, NULL), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(putj(d, "p", "ann", "{\"email\":\"a@x\",\"n\":2}"), HXQ_OK); /* itself */
    HXCHECK_EQ_INT(putj(d, "p", "bob", "{\"email\":\"b@x\"}"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "p", "bob", "{\"email\":\"a@x\"}"), HXQ_E_EXISTS); /* another's */
    HXCHECK_EQ_INT(hxq_doc_get_json(d, "p", "bob", 3, &j, NULL), HXQ_OK); /* as it was */
    HXCHECK_EQ_STR(j, "{\"email\":\"b@x\"}");
    hxq_doc_free(d, j);
    HXCHECK_EQ_INT(putj(d, "p", "n1", "{\"email\":1}"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "p", "n2", "{\"email\":1.0}"), HXQ_E_EXISTS);
    HXCHECK_EQ_INT(putj(d, "p", "n3", "{\"email\":[1,{\"q\":-0.0}]}"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "p", "n4", "{\"email\":[1.0,{\"q\":0}]}"), HXQ_E_EXISTS);
    HXCHECK_EQ_INT(putj(d, "p", "n5", "{\"email\":[2]}"), HXQ_OK); /* a key it shares */
    HXCHECK_EQ_INT(putj(d, "p", "n6", "{\"email\":\"a@x and a long tail 1\"}"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "p", "n7", "{\"email\":\"a@x and a long tail 2\"}"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "p", "n8", "{\"email\":9007199254740993}"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "p", "n9", "{\"email\":9007199254740992}"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "p", "nA", "{\"email\":9007199254740992.0}"), HXQ_E_EXISTS);
    HXCHECK_EQ_INT(putj(d, "p", "z1", "{\"email\":null}"), HXQ_OK); /* null is a value */
    HXCHECK_EQ_INT(putj(d, "p", "z2", "{\"email\":null}"), HXQ_E_EXISTS);
    HXCHECK_EQ_INT(putj(d, "p", "m1", "{\"x\":1}"), HXQ_OK); /* missing: never checked */
    HXCHECK_EQ_INT(putj(d, "p", "m2", "{\"x\":1}"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_doc_delete(d, "p", "ann", 3), HXQ_OK); /* its value is free again */
    HXCHECK_EQ_INT(putj(d, "p", "bob", "{\"email\":\"a@x\"}"), HXQ_OK);

    /* number ids: a refused insert takes none */
    HXCHECK_EQ_INT(hxq_doc_insert_json(d, "q", "{\"k\":1}", 7, &id1, NULL), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "q", "k"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_doc_insert_json(d, "q", "{\"k\":1}", 7, &id2, NULL), HXQ_E_EXISTS);
    HXCHECK_EQ_INT(hxq_doc_insert_json(d, "q", "{\"k\":2}", 7, &id2, NULL), HXQ_OK);
    HXCHECK_EQ_UINT(id2, id1 + 1);

    /* several paths: the combination */
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "r", "a, b"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "r", "1", "{\"a\":1,\"b\":2}"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "r", "2", "{\"a\":1,\"b\":3}"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "r", "3", "{\"a\":2,\"b\":2}"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "r", "4", "{\"a\":1.0,\"b\":2}"), HXQ_E_EXISTS);
    HXCHECK_EQ_INT(putj(d, "r", "5", "{\"a\":1}"), HXQ_OK); /* b missing */
    HXCHECK_EQ_INT(putj(d, "r", "6", "{\"a\":1}"), HXQ_OK);

    /* declared on documents that share a value: refused, not declared */
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "r", "a"), HXQ_E_EXISTS);
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "r", "b, a"), HXQ_OK); /* (its order) */
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "r", "b"), HXQ_E_EXISTS);
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "new", "a"), HXQ_OK); /* made, empty */
    HXCHECK_EQ_INT(hxq_coll_info(d, "new", NULL), HXQ_OK);
    {
        const char *p = NULL;
        HXCHECK_EQ_INT(hxq_index_at(d, "r", 2, &p), HXQ_NOT_FOUND);
    }
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "s", "x"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "s", "1", "{\"x\":\"abcdefghijklmnop-1\"}"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_drop(d, "s", "x"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "s", "2", "{\"x\":\"abcdefghijklmnop-1\"}"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "s", "3", "{\"x\":\"abcdefghijklmnop-2\"}"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "s", "x"), HXQ_E_EXISTS); /* in one run */
    HXCHECK_EQ_INT(hxq_doc_delete(d, "s", "2", 1), HXQ_OK);
    HXCHECK_EQ_INT(hxq_index_create_unique(d, "s", "x"), HXQ_OK);

    /* built by the next put after a reopen, even one refused */
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    d = docs_of(db);
    HXCHECK_EQ_UINT(index_flags(d, "p", 0), HXQ_INDEX_UNIQUE);
    HXCHECK_EQ_INT(putj(d, "p", "zz", "{\"email\":\"a@x\"}"), HXQ_E_EXISTS);
    HXCHECK_EQ_UINT(index_flags(d, "p", 0), HXQ_INDEX_BUILT | HXQ_INDEX_UNIQUE);
    HXCHECK_EQ_UINT(index_flags(d, "p", 1), 0); /* (not the others) */

    /* in a transaction: against its own writes; a rollback frees them */
    HXCHECK_EQ_INT(hxq_docs_begin(d), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "p", "t1", "{\"email\":\"t@x\"}"), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "p", "t2", "{\"email\":\"t@x\"}"), HXQ_E_EXISTS);
    HXCHECK_EQ_INT(hxq_docs_rollback(d), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "p", "t2", "{\"email\":\"t@x\"}"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_begin(d), HXQ_OK);
    HXCHECK_EQ_INT(hxq_doc_delete(d, "p", "t2", 2), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "p", "t3", "{\"email\":\"t@x\"}"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_commit(d), HXQ_OK);
    HXCHECK_EQ_INT(putj(d, "p", "t2", "{\"email\":\"t@x\"}"), HXQ_E_EXISTS);

    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);

    { /* below 9.0: refused */
        hxq_options o;
        hxq_db *odb = NULL;
        hxq_docs *od;
        hxq_options_init(&o);
        o.flags = HXQ_OPEN_RAM;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &odb), HXQ_OK);
        od = docs_of(odb);
        HXCHECK_EQ_INT(hxq_index_create_unique(od, "p", "a"), HXQ_E_FORMAT);
        HXCHECK_EQ_INT(hxq_docs_close(od), HXQ_OK);
        hxq_close(odb);
    }
}

/* ---- expiry, replicas ---------------------------------------------------------------- */

static uint64_t now = 1;
static uint64_t test_clock(void *ctx)
{
    (void)ctx;
    return now;
}

/* An expired document holds its value until it is deleted. */
HXTEST(expired_documents_hold_their_values)
{
    hxq_db *db;
    hxq_docs *d;
    uint64_t purged = 0;
    int done = 0;
    now = 1;
    db = open_ram9(test_clock);
    d = docs_of(db);
    HXREQUIRE_EQ_INT(hxq_index_create_unique(d, "s", "token"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_doc_put_json_expiring(d, "s", "a", 1, "{\"token\":7}", 11, 5, NULL),
                     HXQ_OK);
    now = 10; /* expired: no read finds it */
    HXCHECK_EQ_INT(doc_there(d, "s", "a"), HXQ_NOT_FOUND);
    HXCHECK_EQ_INT(putj(d, "s", "b", "{\"token\":7}"), HXQ_E_EXISTS);
    HXCHECK_EQ_INT(putj(d, "s", "a", "{\"token\":7}"), HXQ_OK); /* its own id replaces it */
    HXREQUIRE_EQ_INT(hxq_doc_put_json_expiring(d, "s", "a", 1, "{\"token\":7}", 11, 5, NULL),
                     HXQ_OK); /* (expired at once) */
    HXCHECK_EQ_INT(putj(d, "s", "b", "{\"token\":7}"), HXQ_E_EXISTS);
    while (!done)
        HXREQUIRE_EQ_INT(hxq_docs_purge_step(d, 1 << 20, &purged, &done), HXQ_OK);
    HXCHECK(purged >= 1);
    HXCHECK_EQ_INT(putj(d, "s", "b", "{\"token\":7}"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    hxq_close(db);
}

/* A replica copies its primary, unchecked: even documents the store wrote
 * past the docs layer, sharing a value. Its docs handle knows the index,
 * and checks its own writes. */
HXTEST(a_replica_follows_without_checking)
{
    hxq_db *p = open_ram9(NULL), *r = open_ram9(NULL);
    hxq_docs *d = docs_of(p), *rd;
    static const uint8_t key[] = { 0, 'd', 'u', 0, 'z' };
    static const uint8_t doc[] = { 0xA1, 0x61, 'a', 0x01 }; /* {"a": 1} */
    uint64_t n = 0;
    HXREQUIRE_EQ_INT(hxq_index_create_unique(d, "u", "a"), HXQ_OK);
    HXREQUIRE_EQ_INT(putj(d, "u", "y", "{\"a\":1}"), HXQ_OK);
    HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq__put_raw(p, key, sizeof key, doc, sizeof doc), HXQ_OK); /* "z" */
    HXREQUIRE_EQ_INT(hxq_sync(p), HXQ_OK);
    HXCHECK_EQ_INT(hxq_replicate(p, r, 0, NULL), HXQ_OK);
    rd = docs_of(r);
    HXCHECK_EQ_INT(hxq_coll_info(rd, "u", &n), HXQ_OK);
    HXCHECK_EQ_UINT(n, 2);
    HXCHECK_EQ_UINT(index_flags(rd, "u", 0), HXQ_INDEX_UNIQUE);
    HXCHECK_EQ_INT(doc_there(rd, "u", "z"), HXQ_OK);
    HXCHECK_EQ_INT(putj(rd, "u", "x", "{\"a\":1}"), HXQ_E_EXISTS);
    HXCHECK_EQ_INT(hxq_docs_close(rd), HXQ_OK);
    hxq_close(p);
    hxq_close(r);
}

/* ---- allocation failure -------------------------------------------------------------- */

/* Declarations, checks and builds with allocation `fail` failing: each
 * call is HXQ_E_NOMEM or what it would be, and the handle agrees with a
 * fresh one after. */
static int script(long fail, int once)
{
    counting c;
    hxq_allocator a = counting_allocator(&c, fail);
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    int nomems = 0, i;
    hxq_status s;

    c.fail_once = once;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM | HXQ_OPEN_COMPOUND_INDEXES;
    o.format = 12;
    o.alloc = &a;
    s = hxq_open(NULL, &o, &db);
    if (s != HXQ_OK) {
        HXCHECK_EQ_INT(s, HXQ_E_NOMEM);
        HXCHECK_EQ_INT(c.live, 0);
        return c.failures == 0;
    }
    /* exactly `want` until something has failed (a put or declaration
     * that failed for memory may leave a later one nothing to clash with) */
#define STEP(call, want)                                                     \
    do {                                                                     \
        s = (call);                                                          \
        if (s == HXQ_E_NOMEM)                                                \
            nomems++;                                                        \
        else if (c.failures == 0)                                            \
            HXCHECK(s == (want) || s == HXQ_NOT_FOUND);                      \
        else                                                                 \
            HXCHECK(s == (want) || s == HXQ_OK || s == HXQ_NOT_FOUND);       \
    } while (0)
    STEP(hxq_docs_open(db, &d), HXQ_OK);
    if (s == HXQ_OK) {
        for (i = 0; i < 30; i++) {
            char id[16], json[96];
            snprintf(id, sizeof id, "d%d", i);
            snprintf(json, sizeof json, "{\"a\":%d,\"b\":\"%s a long text %d\",\"c\":%d}", i,
                     i % 2 ? "same" : "other", i, i % 3);
            STEP(putj(d, "u", id, json), HXQ_OK);
        }
        STEP(hxq_index_create_unique(d, "u", "a"), HXQ_OK);
        STEP(hxq_index_create_unique(d, "u", "b"), HXQ_OK);
        STEP(hxq_index_create_unique(d, "u", "c"), HXQ_E_EXISTS);
        STEP(hxq_index_create_unique(d, "u", "upper(b)"), HXQ_OK);
        STEP(hxq_index_create_unique(d, "u", "c + 1"), HXQ_E_EXISTS);
        STEP(hxq_index_create_unique(d, "u", "lower(b) where a >= 300"), HXQ_OK);
        STEP(putj(d, "u", "x", "{\"a\":400,\"b\":\"SAME a long text 1\"}"), HXQ_E_EXISTS);
        STEP(putj(d, "u", "x", "{\"a\":3}"), HXQ_E_EXISTS);
        STEP(putj(d, "u", "x", "{\"a\":300,\"b\":\"same a long text 1\"}"), HXQ_E_EXISTS);
        STEP(putj(d, "u", "x", "{\"a\":300}"), HXQ_OK);
        STEP(hxq_docs_begin(d), HXQ_OK);
        if (s == HXQ_OK) {
            STEP(putj(d, "u", "y", "{\"a\":301}"), HXQ_OK);
            STEP(putj(d, "u", "z", "{\"a\":301}"), HXQ_E_EXISTS);
            hxq_docs_rollback(d);
        }
        /* indexes gone (another handle); the next put builds them */
        {
            hxq_docs *d2 = NULL;
            hxq_docs_close(d);
            d = NULL;
            STEP(hxq_docs_open(db, &d2), HXQ_OK);
            d = d2;
        }
        if (d) {
            STEP(putj(d, "u", "w", "{\"a\":1}"), HXQ_E_EXISTS);
            STEP(putj(d, "u", "w", "{\"a\":302}"), HXQ_OK);
            /* whatever failed, the handle agrees with a fresh one */
            {
                hxq_docs *fresh = NULL;
                uint64_t n1 = 0, n2 = 0;
                uint32_t k, f;
                c.paused = 1;
                HXREQUIRE_EQ_INT(hxq_docs_open(db, &fresh), HXQ_OK);
                hxq_coll_info(d, "u", &n1);
                hxq_coll_info(fresh, "u", &n2);
                HXCHECK_EQ_UINT(n1, n2);
                for (k = 0; hxq_index_state(d, "u", k, &f, NULL) == HXQ_OK; k++)
                    if (f & HXQ_INDEX_BUILT)
                        HXCHECK_EQ_INT(hxq_index_check(d, "u", k), HXQ_OK);
                hxq_docs_close(fresh);
                c.paused = 0;
            }
            HXCHECK_EQ_INT(hxq_docs_close(d), HXQ_OK);
        }
    }
#undef STEP
    if (hxq_close(db) == HXQ_E_NOMEM)
        nomems++;
    HXCHECK_EQ_INT(c.live, 0);
    HXCHECK_EQ_UINT(c.bytes, 0);
    if (once)
        HXCHECK_EQ_INT(nomems, (int)c.failures);
    return c.failures == 0;
}

HXTEST(allocation_failure_at_every_step, .timeout_ms = 120000)
{
    long fail;
    int once;
    for (once = 0; once < 2; once++) {
        for (fail = 0; fail < 5000; fail++)
            if (script(fail, once))
                break;
        HXCHECK(fail < 5000);
        hxtests_note("%s: %ld allocation points", once ? "once" : "from there on", fail);
    }
}

HXTESTS_MAIN()
