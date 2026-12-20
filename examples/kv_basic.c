/*
 * kv_basic.c - hxql in a page: open a file, write, read, delete, compact,
 * then reopen it read-only, iterate, and see that everything survived.
 *
 *     make examples && build/examples/kv_basic [path]    (default: kv_basic.db)
 *
 * Public domain (CC0). No warranty.
 */
#include "hxql.h"

#include <stdio.h>
#include <string.h>

/* Report a failed call and say so. */
static int ok(hxq_status s, const char *what)
{
    if (s == HXQ_OK)
        return 1;
    fprintf(stderr, "%s: %s\n", what, hxq_status_str(s));
    return 0;
}

static hxq_status put(hxq_db *db, const char *k, const char *v)
{
    return hxq_put(db, k, (uint32_t)strlen(k), v, (uint32_t)strlen(v));
}

/* Every live key and its value. */
static int list(hxq_db *db)
{
    hxq_iter *it;
    const void *k;
    uint32_t kl, vl;
    char v[64];
    hxq_status s;

    if (!ok(hxq_iter_open(db, &it), "iter_open"))
        return 0;
    while ((s = hxq_iter_next(it, &k, &kl, &vl)) == HXQ_OK) {
        if (vl >= sizeof v) {
            printf("  %.*s = (%u bytes)\n", (int)kl, (const char *)k, (unsigned)vl);
            continue;
        }
        s = hxq_iter_value(it, v, sizeof v - 1, &vl);
        if (s != HXQ_OK)
            break;
        v[vl] = 0;
        printf("  %.*s = %s\n", (int)kl, (const char *)k, v);
    }
    hxq_iter_close(it);
    return s == HXQ_NOT_FOUND || ok(s, "iteration");
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "kv_basic.db";
    hxq_options o;
    hxq_db *db;
    char buf[64];
    uint32_t n;

    /* Create the file if needed; hxq_open rebuilds the index from the log. */
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    if (!ok(hxq_open(path, &o, &db), path))
        return 1;

    if (!ok(put(db, "lang", "C99"), "put") ||
        !ok(put(db, "name", "hxql"), "put") ||
        !ok(put(db, "temp", "scratch"), "put") ||
        !ok(put(db, "name", "hxql, an embeddable KV store"), "put"))
        goto fail;
    if (!ok(hxq_delete(db, "temp", 4), "delete"))
        goto fail;

    if (!ok(hxq_get(db, "name", 4, buf, sizeof buf - 1, &n), "get"))
        goto fail;
    buf[n] = 0;
    printf("name = %s\n", buf);
    printf("temp is %s\n", hxq_exists(db, "temp", 4) == HXQ_OK ? "there" : "gone");
    printf("%lu live keys\n", (unsigned long)hxq_count(db));

    /* Overwrites and deletes leave dead records; compaction drops them. */
    {
        hxq_stats st;
        if (!ok(hxq_get_stats(db, &st), "stats"))
            goto fail;
        printf("log %lu bytes, %lu of them live\n",
               (unsigned long)st.log_bytes, (unsigned long)st.live_bytes);
        if (st.log_bytes > 2 * st.live_bytes && !ok(hxq_compact(db), "compact"))
            goto fail;
    }

    /* Close syncs; every record is on disk. */
    if (!ok(hxq_close(db), "close"))
        return 1;

    o.flags = HXQ_OPEN_READONLY;
    if (!ok(hxq_open(path, &o, &db), path))
        return 1;
    printf("after reopening %s:\n", path);
    if (!list(db))
        goto fail;
    return ok(hxq_close(db), "close") ? 0 : 1;

fail:
    hxq_close(db);
    return 1;
}
