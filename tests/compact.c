/*
 * compact: incremental compaction (hxq_compact_begin / _step / _abort).
 * Random writes, deletes and transactions between steps of random budgets,
 * on RAM, a file and a custom storage: after the switch the database is a
 * model of every write, and so is a reopen, and its feed replays to it.
 * Aborts, closes in the middle, the busy rules, every allocation failing,
 * I/O errors writing the copy, a shared reader, the ordered index.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "hxq_internal.h"
#include "test_alloc.h"
#ifdef HXQ_ENABLE_DOCS
#  include "hxq_doc.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NKEYS 40

typedef struct model
{
    int live[NKEYS];
    char val[NKEYS][40];
} model;

static uint32_t rng = 1;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

/* Some keys long, so records are of many sizes. */
static uint32_t kname(int k, char *out)
{
    if (k % 5 == 0)
        return (uint32_t)sprintf(out, "a-much-longer-key-number-%02u-for-size", (unsigned)k % 100u);
    return (uint32_t)sprintf(out, "k%02u", (unsigned)k % 100u);
}

static int key_index(const void *key, uint32_t klen)
{
    char k[64];
    int i;
    for (i = 0; i < NKEYS; i++)
        if (kname(i, k) == klen && memcmp(k, key, klen) == 0)
            return i;
    return -1;
}

/* Random writes between steps: puts, deletes, transactions committed or
 * rolled back, syncs, checkpoints. */
static void churn(hxq_db *db, model *m, int n)
{
    int u;
    for (u = 0; u < n; u++) {
        int r = (int)(rnd() % 12), i, w, txn;
        if (r == 0) {
            HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
            continue;
        }
        if (r == 1) {
            HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK);
            continue;
        }
        txn = r == 2 || r == 3;
        w = txn ? 1 + (int)(rnd() % 5) : 1;
        {
            model save = *m;
            if (txn)
                HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
            for (i = 0; i < w; i++) {
                char key[64];
                int k = (int)(rnd() % NKEYS);
                uint32_t kl = kname(k, key);
                if (rnd() % 3) {
                    char v[40];
                    int vl = sprintf(v, "v%u-%u", (unsigned)(rnd() % 100000),
                                     (unsigned)(rnd() % 1000));
                    HXREQUIRE_EQ_INT(hxq_put(db, key, kl, v, (uint32_t)vl), HXQ_OK);
                    m->live[k] = 1;
                    strcpy(m->val[k], v);
                } else {
                    hxq_status s = hxq_delete(db, key, kl);
                    HXREQUIRE_EQ_INT(s, m->live[k] ? HXQ_OK : HXQ_NOT_FOUND);
                    m->live[k] = 0;
                }
            }
            if (txn && rnd() % 3 == 0) {
                HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
                *m = save;
            } else if (txn) {
                HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
            }
        }
    }
}

static void matches(hxq_db *db, const model *m)
{
    int k;
    uint64_t live = 0;
    for (k = 0; k < NKEYS; k++) {
        char key[64], v[48];
        uint32_t kl = kname(k, key), n = 0;
        hxq_status s = hxq_get(db, key, kl, v, sizeof v, &n);
        if (m->live[k]) {
            live++;
            HXREQUIRE_EQ_INT(s, HXQ_OK);
            HXREQUIRE(n == strlen(m->val[k]) && memcmp(v, m->val[k], n) == 0);
        } else {
            HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
        }
    }
    HXREQUIRE_EQ_UINT(hxq_count(db), live);
}

/* The feed from the start of the epoch, replayed: the model. */
static void feed_matches(hxq_db *db, const model *m)
{
    model got;
    hxq_feed *f = NULL;
    hxq_change c;
    hxq_status s;
    int k;
    memset(&got, 0, sizeof got);
    HXREQUIRE_EQ_INT(hxq_feed_open(db, NULL, &f), HXQ_OK);
    while ((s = hxq_feed_next(f, &c)) == HXQ_OK) {
        k = key_index(c.key, c.klen);
        HXREQUIRE(k >= 0);
        got.live[k] = c.op == HXQ_CHANGE_PUT;
        if (got.live[k]) {
            uint32_t n = 0;
            HXREQUIRE_EQ_INT(hxq_feed_value(f, got.val[k], sizeof got.val[k] - 1, &n), HXQ_OK);
            got.val[k][n] = 0;
        }
    }
    HXREQUIRE_EQ_INT(s, HXQ_NOT_FOUND);
    hxq_feed_close(f);
    for (k = 0; k < NKEYS; k++) {
        HXREQUIRE_EQ_INT(got.live[k], m->live[k]);
        if (m->live[k])
            HXREQUIRE_EQ_STR(got.val[k], m->val[k]);
    }
}

static hxq_stats stats(hxq_db *db)
{
    hxq_stats st;
    HXREQUIRE_EQ_INT(hxq_get_stats(db, &st), HXQ_OK);
    return st;
}

/* A compaction in steps of random budgets, writes between them: until
 * done. Returns the number of steps. */
static int compact_in_steps(hxq_db *db, model *m, int writes_between)
{
    int done = 0, steps = 0;
    uint64_t copied = 0;
    while (!done) {
        uint64_t budget = rnd() % 4 == 0 ? UINT64_MAX : 1 + rnd() % 300;
        hxq_stats st;
        churn(db, m, (int)(rnd() % (unsigned)(writes_between + 1)));
        HXREQUIRE_EQ_INT(hxq_compact_step(db, budget, &done), HXQ_OK);
        steps++;
        st = stats(db);
        if (!done) {
            HXREQUIRE(st.compact_copied > copied); /* it goes on */
            copied = st.compact_copied;
            HXREQUIRE(st.compact_left > 0);
            /* read and still to read: the log after its header, writes included */
            HXREQUIRE_EQ_UINT(st.compact_copied + st.compact_left + HXQ_HEADER_SIZE,
                              st.log_bytes);
            matches(db, m); /* the database, as ever */
        } else {
            HXREQUIRE_EQ_UINT(st.compact_copied, 0);
            HXREQUIRE_EQ_UINT(st.compact_left, 0);
        }
        HXREQUIRE(steps < 100000);
    }
    return steps;
}

static char path_buf[1100];
static const char *test_path(const char *name)
{
    snprintf(path_buf, sizeof path_buf, "%s/%s", hxtests_dir(), name);
    return path_buf;
}

static int file_exists(const char *p)
{
    FILE *f = fopen(p, "rb");
    if (f)
        fclose(f);
    return f != NULL;
}

/* ---- the tests ---------------------------------------------------------------- */

static void against_a_model(int where)
{
    hxq_db *db = NULL;
    hxq_options o;
    hxq_storage cur, next;
    model m;
    int round;
    char path[1100];
    uint64_t epoch = 0;
    memset(&m, 0, sizeof m);
    hxq_options_init(&o);
    o.checkpoint_bytes = 2048;
    snprintf(path, sizeof path, "%s", test_path("compact.db"));
    remove(path);
    if (where == 0)
        o.flags = HXQ_OPEN_RAM;
    if (where == 1)
        o.flags = HXQ_OPEN_CREATE;
    if (where == 2) {
        HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &cur), HXQ_OK);
        o.storage = &cur;
    }
    HXREQUIRE_EQ_INT(hxq_open(where == 1 ? path : NULL, &o, &db), HXQ_OK);
    for (round = 0; round < 12; round++) {
        churn(db, &m, 60);
        if (where == 2) {
            HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &next), HXQ_OK);
            HXREQUIRE_EQ_INT(hxq_compact_begin_to(db, &next), HXQ_OK);
        } else {
            HXREQUIRE_EQ_INT(hxq_compact_begin(db), HXQ_OK);
        }
        if (where == 1)
            HXCHECK(file_exists(strcat(strcpy(path_buf, path), ".compact")));
        compact_in_steps(db, &m, round % 3 == 0 ? 0 : 8);
        HXCHECK_EQ_UINT(stats(db).epoch, ++epoch);
        matches(db, &m);
        feed_matches(db, &m);
        if (where == 1) {
            HXCHECK(!file_exists(strcat(strcpy(path_buf, path), ".compact")));
            HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
            o.flags = round % 2 ? HXQ_OPEN_CHECK_ALL : 0;
            HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
            matches(db, &m);
            HXCHECK_EQ_UINT(stats(db).epoch, epoch);
        }
    }
    hxq_close(db);
}

HXTEST(in_steps_against_a_model_ram, .timeout_ms = 120000)
{
    rng = 11;
    against_a_model(0);
}

HXTEST(in_steps_against_a_model_file, .timeout_ms = 120000)
{
    rng = 13;
    against_a_model(1);
}

HXTEST(in_steps_against_a_model_custom, .timeout_ms = 120000)
{
    rng = 17;
    against_a_model(2);
}

/* The copy keeps each live key's newest value once, and what was written
 * during the compaction after it: a log not much bigger than the live
 * data, with no writes between steps exactly as hxq_compact's. */
HXTEST(the_copy_is_compact)
{
    hxq_db *a = NULL, *b = NULL;
    hxq_options o;
    model m1, m2;
    int done = 0;
    hxq_stats sa, sb;
    memset(&m1, 0, sizeof m1);
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &a), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &b), HXQ_OK);
    rng = 23;
    churn(a, &m1, 300);
    rng = 23;
    memset(&m2, 0, sizeof m2);
    churn(b, &m2, 300);
    HXREQUIRE_EQ_INT(hxq_compact(a), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact_begin(b), HXQ_OK);
    while (!done)
        HXREQUIRE_EQ_INT(hxq_compact_step(b, 50, &done), HXQ_OK);
    sa = stats(a);
    sb = stats(b);
    HXCHECK_EQ_UINT(sb.log_bytes, sa.log_bytes); /* the same bytes */
    matches(b, &m2);
    hxq_close(a);
    hxq_close(b);
}

HXTEST(abort_and_close)
{
    hxq_db *db = NULL;
    hxq_options o;
    hxq_storage cur, next;
    model m;
    int done = 0;
    const char *p;
    char path[1100];
    hxq_stats before;
    uint64_t sz = 1;
    memset(&m, 0, sizeof m);
    rng = 29;
    snprintf(path, sizeof path, "%s", test_path("abort.db"));
    remove(path);
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    churn(db, &m, 80);
    before = stats(db);
    HXREQUIRE_EQ_INT(hxq_compact_begin(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact_step(db, 100, &done), HXQ_OK);
    HXCHECK(!done);
    p = strcat(strcpy(path_buf, path), ".compact");
    HXCHECK(file_exists(p));
    HXREQUIRE_EQ_INT(hxq_compact_abort(db), HXQ_OK);
    HXCHECK(!file_exists(p)); /* deleted */
    HXCHECK_EQ_UINT(stats(db).epoch, before.epoch);
    HXCHECK_EQ_UINT(stats(db).compact_left, 0);
    HXCHECK_EQ_UINT(stats(db).log_bytes, before.log_bytes);
    HXCHECK_EQ_INT(hxq_compact_abort(db), HXQ_E_INVALID); /* none now */
    HXCHECK_EQ_INT(hxq_compact_step(db, 10, &done), HXQ_E_INVALID);
    matches(db, &m);
    /* a close in the middle: the same */
    HXREQUIRE_EQ_INT(hxq_compact_begin(db), HXQ_OK);
    churn(db, &m, 10);
    HXREQUIRE_EQ_INT(hxq_compact_step(db, 100, &done), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK(!file_exists(p));
    o.flags = 0;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &db), HXQ_OK);
    matches(db, &m);
    HXCHECK_EQ_UINT(stats(db).epoch, before.epoch);
    /* a storage of the caller's: cut back to empty, and the caller's again */
    hxq_close(db);
    memset(&m, 0, sizeof m); /* a new database */
    hxq_options_init(&o);
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &cur), HXQ_OK);
    o.storage = &cur;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    churn(db, &m, 40);
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &next), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact_begin_to(db, &next), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact_step(db, 100, &done), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact_abort(db), HXQ_OK);
    HXREQUIRE_EQ_INT(next.size(next.ctx, &sz), 0);
    HXCHECK_EQ_UINT(sz, 0);
    HXREQUIRE_EQ_INT(hxq_compact_begin_to(db, &next), HXQ_OK); /* usable again */
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    next.close(next.ctx);
}

HXTEST(busy_rules)
{
    hxq_db *db = NULL;
    hxq_iter *it = NULL;
    hxq_feed *f = NULL;
    hxq_options o;
    hxq_storage other;
    model m;
    int done = 0;
    memset(&m, 0, sizeof m);
    rng = 31;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    churn(db, &m, 50);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    /* begin: not with an iterator, a feed or a transaction open */
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
    HXCHECK_EQ_INT(hxq_compact_begin(db), HXQ_E_BUSY);
    hxq_iter_close(it);
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_compact_begin(db), HXQ_E_BUSY);
    HXREQUIRE_EQ_INT(hxq_rollback(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact_begin(db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_compact_begin(db), HXQ_E_BUSY); /* one at a time */
    HXCHECK_EQ_INT(hxq_compact(db), HXQ_E_BUSY);
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &other), HXQ_OK);
    HXCHECK_EQ_INT(hxq_compact_begin_to(db, &other), HXQ_E_BUSY);
    HXCHECK_EQ_INT(hxq_compact_to(db, &other), HXQ_E_BUSY);
    other.close(other.ctx);
    /* steps: not with them open either; writes and reads go on */
    HXREQUIRE_EQ_INT(hxq_iter_open(db, &it), HXQ_OK);
    HXCHECK_EQ_INT(hxq_compact_step(db, 100, &done), HXQ_E_BUSY);
    hxq_iter_close(it);
    HXREQUIRE_EQ_INT(hxq_feed_open(db, NULL, &f), HXQ_OK);
    HXCHECK_EQ_INT(hxq_compact_step(db, 100, &done), HXQ_E_BUSY);
    hxq_feed_close(f);
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "k01", 3, "in a txn", 8), HXQ_OK);
    HXCHECK_EQ_INT(hxq_compact_step(db, 100, &done), HXQ_E_BUSY);
    HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
    m.live[1] = 1;
    strcpy(m.val[1], "in a txn");
    HXCHECK_EQ_INT(hxq_compact_step(db, 0, &done), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_compact_step(NULL, 10, &done), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_compact_abort(NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_compact_begin(NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_compact_begin_to(db, NULL), HXQ_E_INVALID);
    HXCHECK_EQ_INT(hxq_close(db) == HXQ_OK, 1); /* a close drops it */
    /* a RAM database compacted into a storage of the caller's has that
     * storage now: a plain compaction is for its own kind only */
    {
        hxq_storage mine;
        int d = 0;
        hxq_options_init(&o);
        o.flags = HXQ_OPEN_RAM;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_put(db, "x", 1, "1", 1), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &mine), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_compact_begin_to(db, &mine), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_compact_step(db, 1000, &d), HXQ_OK);
        HXREQUIRE(d);
        HXCHECK_EQ_INT(hxq_compact(db), HXQ_E_INVALID);
        HXCHECK_EQ_INT(hxq_compact_begin(db), HXQ_E_INVALID);
        hxq_close(db);
    }
    /* a full storage, a read-only handle, a custom storage without a dst */
    {
        hxq_storage cur;
        hxq_options_init(&o);
        HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &cur), HXQ_OK);
        o.storage = &cur;
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
        HXCHECK_EQ_INT(hxq_compact_begin(db), HXQ_E_INVALID); /* custom: begin_to */
        HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &other), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_put(db, "x", 1, "1", 1), HXQ_OK);
        {
            uint64_t at;
            HXREQUIRE_EQ_INT(other.append(other.ctx, "junk", 4, &at), 0);
            HXCHECK_EQ_INT(hxq_compact_begin_to(db, &other), HXQ_E_INVALID); /* not empty */
        }
        other.close(other.ctx);
        hxq_close(db);
    }
}

/* A storage whose appends fail from the n-th on, over RAM. */
typedef struct failing
{
    hxq_storage in;
    long appends, fail_at, syncs, fail_sync;
} failing;
static int fa_read(void *c, uint64_t at, void *b, size_t n)
{
    failing *f = (failing *)c;
    return f->in.read(f->in.ctx, at, b, n);
}
static int fa_append(void *c, const void *b, size_t n, uint64_t *o)
{
    failing *f = (failing *)c;
    if (f->fail_at >= 0 && f->appends++ >= f->fail_at)
        return HXQ_E_IO;
    return f->in.append(f->in.ctx, b, n, o);
}
static int fa_size(void *c, uint64_t *s)
{
    failing *f = (failing *)c;
    return f->in.size(f->in.ctx, s);
}
static int fa_sync(void *c)
{
    failing *f = (failing *)c;
    if (f->fail_sync)
        return HXQ_E_IO;
    return f->in.sync(f->in.ctx);
}
static int fa_truncate(void *c, uint64_t n)
{
    failing *f = (failing *)c;
    return f->in.truncate(f->in.ctx, n);
}
static void fa_close(void *c)
{
    failing *f = (failing *)c;
    f->in.close(f->in.ctx);
}

/* One compaction in steps into a failing storage: appends fail from
 * fail_at on (-1: never), or the sync does. HXQ_OK if it got through. */
static hxq_status io_run(long fail_at, int fail_sync)
{
    hxq_db *db = NULL;
    hxq_options o;
    failing f;
    hxq_storage dst;
    model m;
    hxq_stats before;
    int done = 0;
    hxq_status s;
    memset(&m, 0, sizeof m);
    rng = 37;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    churn(db, &m, 60);
    before = stats(db);
    memset(&f, 0, sizeof f);
    HXREQUIRE_EQ_INT(hxq_storage_ram(NULL, &f.in), HXQ_OK);
    f.fail_at = fail_at;
    f.fail_sync = fail_sync;
    dst.read = fa_read;
    dst.append = fa_append;
    dst.size = fa_size;
    dst.sync = fa_sync;
    dst.truncate = fa_truncate;
    dst.close = fa_close;
    dst.ctx = &f;
    s = hxq_compact_begin_to(db, &dst);
    while (s == HXQ_OK && !done)
        s = hxq_compact_step(db, 64, &done);
    if (s == HXQ_OK) { /* the handle took dst over */
        HXREQUIRE(done);
        matches(db, &m);
        hxq_close(db);
        return s;
    }
    HXCHECK_EQ_INT(s, HXQ_E_IO);
    HXCHECK_EQ_UINT(stats(db).compact_left, 0); /* over */
    HXCHECK_EQ_UINT(stats(db).epoch, before.epoch);
    HXCHECK_EQ_UINT(stats(db).log_bytes, before.log_bytes);
    HXCHECK_EQ_INT(hxq_compact_step(db, 64, &done), HXQ_E_INVALID);
    matches(db, &m);
    {
        uint64_t sz = 1;
        HXREQUIRE_EQ_INT(dst.size(dst.ctx, &sz), 0);
        HXCHECK_EQ_UINT(sz, 0); /* given back empty */
    }
    dst.close(dst.ctx);
    HXREQUIRE_EQ_INT(hxq_compact(db), HXQ_OK); /* and a compaction works */
    matches(db, &m);
    hxq_close(db);
    return s;
}

/* Writing the copy fails (each append in turn, then its sync): the step
 * says so, the compaction is over, and the database is untouched. */
HXTEST(io_errors_writing_the_copy)
{
    long n;
    for (n = 0; io_run(n, 0) != HXQ_OK; n++)
        HXREQUIRE(n < 100000);
    HXCHECK(n > 20);
    HXCHECK_EQ_INT(io_run(-1, 1), HXQ_E_IO);
}

static void once_put(hxq_db *db, model *m, int k)
{
    char key[64];
    uint32_t kl = kname(k, key);
    sprintf(m->val[k], "once-%d", k);
    HXREQUIRE_EQ_INT(hxq_put(db, key, kl, m->val[k], (uint32_t)strlen(m->val[k])), HXQ_OK);
    m->live[k] = 1;
}

/* Every allocation failing in turn (once, and from there on): begin may
 * fail, leaving nothing; a step may fail, and the next goes on; at the
 * end the database is the model, and nothing leaks. */
static void alloc_run(long k, int once, uint32_t flags, int quiet, int *nomems,
                      long *failures)
{
    counting c;
    hxq_allocator a;
    hxq_options o;
    hxq_db *db = NULL;
    model m;
    int done = 0, steps = 0;
    hxq_status s;
    memset(&c, 0, sizeof c);
    c.fail_after = -1;
    a = counting_allocator(&c, -1);
    memset(&m, 0, sizeof m);
    rng = 41;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM | flags;
    o.alloc = &a;
    o.initial_buckets = 4; /* the copy's index grows */
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    if (!quiet) {
        churn(db, &m, 40);
    } else { /* each key written once: half now, half once it has begun */
        int i;
        for (i = 0; i < NKEYS / 2; i++)
            once_put(db, &m, i);
    }
    c.calls = 0;
    c.fail_after = k;
    c.fail_once = once;
    s = hxq_compact_begin(db);
    if (s == HXQ_E_NOMEM) {
        (*nomems)++;
        c.paused = 1;
        HXREQUIRE_EQ_UINT(stats(db).compact_left, 0);
        s = hxq_compact_begin(db);
        c.paused = 0;
    }
    HXREQUIRE_EQ_INT(s, HXQ_OK);
    if (quiet) { /* the copy's index must grow for these, in the catch-up */
        int i;
        c.paused = 1;
        for (i = NKEYS / 2; i < NKEYS; i++)
            once_put(db, &m, i);
        c.paused = 0;
    }
    while (!done) {
        c.paused = 1;
        if (!quiet)
            churn(db, &m, (int)(rnd() % 3)); /* the writes may not fail here (and
                                                 stay below the steps' pace) */
        c.paused = 0;
        s = hxq_compact_step(db, 1 + rnd() % 400, &done);
        if (s == HXQ_E_NOMEM) {
            (*nomems)++;
            HXREQUIRE(!done);
            c.paused = 1;
            matches(db, &m);
            c.paused = 0;
            if (!once) { /* every later call fails too: go on without failing */
                c.paused = 1;
                s = hxq_compact_step(db, 1 + rnd() % 200, &done);
                c.paused = 0;
            } else {
                s = HXQ_OK;
            }
        }
        HXREQUIRE_EQ_INT(s, HXQ_OK);
        HXREQUIRE(++steps < 100000);
    }
    c.paused = 1;
    matches(db, &m);
    feed_matches(db, &m);
    if (quiet) { /* no writes between steps: each live key once, no record twice */
        hxq_feed *f = NULL;
        hxq_change ch;
        uint64_t n = 0;
        HXREQUIRE_EQ_INT(hxq_feed_open(db, NULL, &f), HXQ_OK);
        while (hxq_feed_next(f, &ch) == HXQ_OK)
            n++;
        hxq_feed_close(f);
        HXREQUIRE_EQ_UINT(n, hxq_count(db));
    }
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXREQUIRE_EQ_INT(c.live, 0);
    HXREQUIRE_EQ_UINT(c.bytes, 0);
    *failures = c.failures;
}

HXTEST(every_allocation_failing, .timeout_ms = 120000)
{
    int once, ord, quiet, nomems = 0;
    for (quiet = 0; quiet <= 1; quiet++)
        for (ord = 0; ord <= 1; ord++)
            for (once = 0; once <= 1; once++) {
                long k;
                for (k = 0;; k++) {
                    long failures = 0;
                    alloc_run(k, once, ord ? HXQ_OPEN_ORDERED : 0u, quiet, &nomems,
                              &failures);
                    if (failures == 0)
                        break;
                }
                hxtests_note("%s%s%s: %ld allocation points",
                             once ? "once" : "from there on", ord ? ", ordered" : "",
                             quiet ? ", no writes between steps" : "", k);
                HXCHECK(k > 5);
            }
    HXCHECK(nomems > 20);
}

/* With HXQ_OPEN_ORDERED, the copy's ordered index is built before the
 * switch: ranges work at once after it. */
HXTEST(ordered_index_after)
{
    hxq_db *db = NULL;
    hxq_options o;
    hxq_iter *it = NULL;
    model m;
    uint64_t n = 0;
    memset(&m, 0, sizeof m);
    rng = 43;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM | HXQ_OPEN_ORDERED;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    churn(db, &m, 80);
    HXREQUIRE_EQ_INT(hxq_compact_begin(db), HXQ_OK);
    compact_in_steps(db, &m, 6);
    HXCHECK(stats(db).ordered_bytes > 0);
    HXREQUIRE_EQ_INT(hxq_iter_open_range(db, NULL, 0, NULL, 0, 0, &it), HXQ_OK);
    while (hxq_iter_next(it, NULL, NULL, NULL) == HXQ_OK)
        n++;
    hxq_iter_close(it);
    HXCHECK_EQ_UINT(n, hxq_count(db));
    hxq_close(db);
}

#ifndef _WIN32 /* (Windows: a compaction waits for readers to close the file) */
/* A shared reader beside a writer compacting in steps: the writer's last
 * sync all along, and after the switch, a refresh follows it. */
HXTEST(a_shared_reader_beside_it)
{
    hxq_db *w = NULL, *r = NULL;
    hxq_options o;
    model m, synced;
    int done = 0;
    const char *p = test_path("sh.db");
    char path[1100];
    snprintf(path, sizeof path, "%s", p);
    remove(path);
    memset(&m, 0, sizeof m);
    rng = 47;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &w), HXQ_OK);
    churn(w, &m, 40);
    HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
    synced = m;
    o.flags = HXQ_OPEN_SHARED;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &r), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact_begin(w), HXQ_OK);
    while (!done) {
        churn(w, &m, 2);
        HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
        synced = m;
        HXREQUIRE_EQ_INT(hxq_refresh(r), HXQ_OK);
        matches(r, &synced);
        /* (a budget above the writes' pace, or it never ends: compact_left
         * says so) */
        HXREQUIRE_EQ_INT(hxq_compact_step(w, 600, &done), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_refresh(r), HXQ_OK);
    matches(r, &m); /* the copy, synced, with everything */
    HXCHECK_EQ_UINT(stats(r).epoch, 1);
    hxq_close(r);
    hxq_close(w);
}
#endif

/* hxq_options.compact_step_bytes: under a steady write load, a compaction
 * that was only begun finishes on its own; writes in a transaction, or
 * with a feed or a docs handle open, do no step. */
HXTEST(automatic_steps)
{
    hxq_db *db = NULL;
    hxq_options o;
    hxq_feed *f = NULL;
    model m;
    int writes = 0;
    uint64_t copied;
    memset(&m, 0, sizeof m);
    rng = 53;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.compact_step_bytes = 256;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    churn(db, &m, 150);
    HXREQUIRE_EQ_INT(hxq_sync(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_compact_begin(db), HXQ_OK);
    HXCHECK_EQ_UINT(stats(db).compact_copied, 0);
    /* no step: a transaction, a feed */
    HXREQUIRE_EQ_INT(hxq_begin(db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "k01", 3, "t", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_commit(db), HXQ_OK);
    m.live[1] = 1;
    strcpy(m.val[1], "t");
    HXCHECK_EQ_UINT(stats(db).compact_copied, 0);
    HXREQUIRE_EQ_INT(hxq_feed_open(db, NULL, &f), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "k02", 3, "f", 1), HXQ_OK);
    m.live[2] = 1;
    strcpy(m.val[2], "f");
    HXCHECK_EQ_UINT(stats(db).compact_copied, 0);
    hxq_feed_close(f);
    /* then each write moves it on, until it is done */
    while (stats(db).compact_left) {
        copied = stats(db).compact_copied;
        churn(db, &m, 1);
        writes++;
        HXREQUIRE(stats(db).compact_copied > copied || stats(db).compact_left == 0 ||
                  stats(db).compact_copied == copied); /* (a sync or checkpoint: no write) */
        HXREQUIRE(writes < 10000);
    }
    HXCHECK(writes > 3);
    HXCHECK_EQ_UINT(stats(db).epoch, 1);
    matches(db, &m);
    feed_matches(db, &m);
    hxq_close(db);
#ifdef HXQ_ENABLE_DOCS
    { /* none while a docs handle is attached */
        hxq_docs *d = NULL;
        memset(&m, 0, sizeof m); /* a new database */
        HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
        churn(db, &m, 50);
        HXREQUIRE_EQ_INT(hxq_compact_begin(db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_put(db, "k03", 3, "d", 1), HXQ_OK);
        HXCHECK_EQ_UINT(stats(db).compact_copied, 0);
        hxq_docs_close(d);
        HXREQUIRE_EQ_INT(hxq_put(db, "k03", 3, "d", 1), HXQ_OK);
        HXCHECK(stats(db).compact_copied > 0); /* and now one */
        hxq_close(db);
    }
#endif
}

/* An automatic step that fails: out of memory, it is tried again at the
 * next write; otherwise it ends the compaction. The write succeeds. */
HXTEST(automatic_steps_that_fail)
{
    counting c;
    hxq_allocator a;
    hxq_options o;
    hxq_db *db = NULL;
    model m;
    int i;
    memset(&m, 0, sizeof m);
    memset(&c, 0, sizeof c);
    c.fail_after = -1;
    a = counting_allocator(&c, -1);
    rng = 59;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.alloc = &a;
    o.compact_step_bytes = 64;
    o.initial_buckets = 4;
    HXREQUIRE_EQ_INT(hxq_open(NULL, &o, &db), HXQ_OK);
    for (i = 0; i < NKEYS / 2; i++)
        once_put(db, &m, i);
    HXREQUIRE_EQ_INT(hxq_compact_begin(db), HXQ_OK);
    c.calls = 0;
    c.fail_after = 0; /* the next allocation fails, and every one after it */
    for (i = NKEYS / 2; i < NKEYS && c.failures == 0; i++) {
        char key[64];
        uint32_t kl = kname(i, key);
        hxq_status s = hxq_put(db, key, kl, "x", 1);
        if (s == HXQ_OK) { /* the write stands, whatever its step met */
            m.live[i] = 1;
            strcpy(m.val[i], "x");
        } else {
            HXREQUIRE_EQ_INT(s, HXQ_E_NOMEM);
        }
    }
    HXCHECK(c.failures > 0);
    c.fail_after = -1;
    HXCHECK(stats(db).compact_left > 0); /* still in progress */
    while (stats(db).compact_left)
        churn(db, &m, 1);
    matches(db, &m);
    hxq_close(db);
    HXCHECK_EQ_INT(c.live, 0);
}

HXTESTS_MAIN()
