/*
 * kv_namespaces.c - three keyspaces in one database: settings, sessions
 * that expire, and a cache that is thrown away whole. Each namespace has
 * its own keys (the same key in two is two keys), counts and iterates
 * alone, and one transaction can write to several.
 *
 *     make examples && build/examples/kv_namespaces
 *
 * The clock is the example's own, so that it can move time on: a real
 * program passes one that reads the time (seconds since 1970, say).
 *
 * Public domain (CC0). No warranty.
 */
#include "hxql.h"

#include <stdio.h>
#include <string.h>

static uint64_t now = 1000;

static uint64_t example_clock(void *ctx)
{
    (void)ctx;
    return now;
}

static int ok(hxq_status s, const char *what)
{
    if (s == HXQ_OK)
        return 1;
    fprintf(stderr, "%s: %s\n", what, hxq_status_str(s));
    return 0;
}

static int put(hxq_ns *ns, const char *k, const char *v, uint64_t expires)
{
    return ok(hxq_ns_put_expiring(ns, k, (uint32_t)strlen(k), v, (uint32_t)strlen(v), expires),
              k);
}

/* Every key of a namespace, in key order. */
static int show(const char *title, hxq_ns *ns)
{
    hxq_iter *it = NULL;
    const void *k;
    uint32_t kl, vl;
    uint64_t count = 0;
    hxq_status s;
    if (!ok(hxq_ns_count(ns, &count), "count") ||
        !ok(hxq_ns_iter_open_range(ns, NULL, 0, NULL, 0, 0, &it), "iterate"))
        return 0;
    printf("%s (%llu):", title, (unsigned long long)count);
    while ((s = hxq_iter_next(it, &k, &kl, &vl)) == HXQ_OK)
        printf(" %.*s", (int)kl, (const char *)k);
    printf("\n");
    hxq_iter_close(it);
    return s == HXQ_NOT_FOUND;
}

int main(void)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_ns *settings = NULL, *sessions = NULL, *cache = NULL;
    char name[256];
    uint64_t count, purged = 0;
    uint32_t i;
    int done = 0;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_RAM;
    o.clock = example_clock;
    if (!ok(hxq_open(NULL, &o, &db), "open") ||
        !ok(hxq_ns_open(db, "settings", &settings), "settings") ||
        !ok(hxq_ns_open(db, "sessions", &sessions), "sessions") ||
        !ok(hxq_ns_open(db, "cache", &cache), "cache"))
        return 1;

    /* one transaction across namespaces: a login */
    if (!ok(hxq_begin(db), "begin") || !put(settings, "theme", "dark", 0) ||
        !put(sessions, "ann", "token-1", now + 60) || !put(sessions, "bo", "token-2", now + 600) ||
        !ok(hxq_commit(db), "commit"))
        return 1;
    /* the same key in two namespaces is two keys */
    if (!put(cache, "theme", "rendered css", 0) || !put(cache, "page:/", "<html>", 0))
        return 1;
    if (!show("settings", settings) || !show("sessions", sessions) || !show("cache", cache))
        return 1;

    now += 120; /* ann's session has expired: hidden at once, deleted by a purge */
    while (!done) {
        uint64_t n = 0;
        if (!ok(hxq_purge_step(db, 4096, &n, &done), "purge"))
            return 1;
        purged += n;
    }
    printf("after two minutes, %llu purged\n", (unsigned long long)purged);
    if (!show("sessions", sessions))
        return 1;

    if (!ok(hxq_ns_drop(cache), "drop")) /* the cache, thrown away whole */
        return 1;
    printf("the namespaces now:");
    for (i = 0; hxq_ns_at(db, i, name, sizeof name, &count) == HXQ_OK; i++)
        printf(" %s (%llu)", name, (unsigned long long)count);
    printf("\n");

    hxq_ns_close(settings);
    hxq_ns_close(sessions);
    hxq_ns_close(cache);
    return ok(hxq_close(db), "close") ? 0 : 1;
}
