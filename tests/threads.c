/*
 * threads: a writer thread and shared reader threads, each with its own
 * handle on one file (POSIX threads; run under ThreadSanitizer by
 * `make test-tsan`). Handles share nothing, so TSan must find no race;
 * and every state a reader sees is whole: the writer puts keys in pairs,
 * in transactions, and compacts now and then.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define PAIRS 600
#define READERS 3

static char path[1024];

typedef struct
{
    int ok;
    long refreshes;
    int last;
} reader_out;

static hxq_status put_s(hxq_db *db, const char *k)
{
    return hxq_put(db, k, (uint32_t)strlen(k), "v", 1);
}

static void *writer(void *arg)
{
    hxq_options o;
    hxq_db *w = NULL;
    int i, ok;
    (void)arg;
    hxq_options_init(&o);
    ok = hxq_open(path, &o, &w) == HXQ_OK;
    for (i = 0; ok && i < PAIRS; i++) {
        char k[32];
        ok = hxq_begin(w) == HXQ_OK;
        sprintf(k, "a%d", i);
        ok = ok && put_s(w, k) == HXQ_OK;
        sprintf(k, "b%d", i);
        ok = ok && put_s(w, k) == HXQ_OK;
        ok = ok && hxq_commit(w) == HXQ_OK;
        if (i % 4 == 0)
            ok = ok && hxq_sync(w) == HXQ_OK;
        if (i % 150 == 149)
            ok = ok && hxq_compact(w) == HXQ_OK;
    }
    ok = ok && put_s(w, "done") == HXQ_OK && hxq_close(w) == HXQ_OK;
    return ok ? (void *)1 : NULL;
}

static void *reader(void *arg)
{
    reader_out *out = (reader_out *)arg;
    hxq_options o;
    hxq_db *rd = NULL;
    int done = 0;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_SHARED;
    out->ok = hxq_open(path, &o, &rd) == HXQ_OK;
    while (out->ok && !done && out->refreshes < 5000000) {
        uint64_t n;
        int i;
        out->ok = hxq_refresh(rd) == HXQ_OK;
        out->refreshes++;
        done = hxq_exists(rd, "done", 4) == HXQ_OK;
        n = hxq_count(rd) - (uint64_t)done;
        if (n % 2 != 0 || (int)(n / 2) < out->last)
            out->ok = 0; /* half a transaction, or going back */
        out->last = (int)(n / 2);
        for (i = 0; out->ok && i < out->last; i += 37) {
            char k[32];
            sprintf(k, "b%d", i);
            out->ok = hxq_exists(rd, k, (uint32_t)strlen(k)) == HXQ_OK;
        }
    }
    if (rd)
        hxq_close(rd);
    out->ok = out->ok && done;
    return NULL;
}

HXTEST(a_writer_and_readers_on_threads, .timeout_ms = 300000)
{
    hxq_options o;
    hxq_db *w = NULL;
    pthread_t wt, rt[READERS];
    reader_out outs[READERS];
    void *wres = NULL;
    int i;

    snprintf(path, sizeof path, "%s/threads.db", hxtests_dir());
    remove(path);
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(path, &o, &w), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(w), HXQ_OK);

    memset(outs, 0, sizeof outs);
    for (i = 0; i < READERS; i++)
        HXREQUIRE_EQ_INT(pthread_create(&rt[i], NULL, reader, &outs[i]), 0);
    HXREQUIRE_EQ_INT(pthread_create(&wt, NULL, writer, NULL), 0);
    HXREQUIRE_EQ_INT(pthread_join(wt, &wres), 0);
    for (i = 0; i < READERS; i++)
        HXREQUIRE_EQ_INT(pthread_join(rt[i], NULL), 0);
    HXCHECK(wres != NULL);
    for (i = 0; i < READERS; i++) {
        HXCHECK(outs[i].ok);
        HXCHECK_EQ_INT(outs[i].last, PAIRS);
        hxtests_note("reader %d: %ld refreshes", i, outs[i].refreshes);
    }
    remove(path);
}

HXTESTS_MAIN()
