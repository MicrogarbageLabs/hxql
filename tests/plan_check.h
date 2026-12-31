/*
 * plan_check.h - hxq_query_explain against the cursor opened: they must say
 * the same plan, and explaining must build and write nothing. For the
 * random queries of query.c, dindex.c and docsnap.c.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQL_PLAN_CHECK_H
#define HXQL_PLAN_CHECK_H

static int plans_checked;

/* The text or number at a field of explain's document ("": none; numbers
 * and booleans as JSON has them), out of its JSON, which has no blanks. */
static const char *plan_field(const char *json, const char *name)
{
    static char out[4][400];
    static int which;
    char key[40], *o = out[which = (which + 1) % 4];
    const char *p;
    size_t n = 0;
    int quoted;
    snprintf(key, sizeof key, "\"%s\":", name);
    /* (the top level's fields: "indexes" comes with items of its own) */
    for (p = json; (p = strstr(p, key)) != NULL; p++) {
        const char *q;
        int depth = 0, in = 0;
        for (q = json; q < p; q++) {
            if (in && *q == '\\')
                q++;
            else if (*q == '"')
                in = !in;
            else if (!in)
                depth += (*q == '{' || *q == '[') - (*q == '}' || *q == ']');
        }
        if (depth == 1 && !in)
            break;
    }
    if (!p) {
        o[0] = 0;
        return o;
    }
    p += strlen(key);
    quoted = *p == '"';
    p += quoted;
    while (*p && n < sizeof out[0] - 1 && (quoted ? *p != '"' : *p != ',' && *p != '}')) {
        if (quoted && *p == '\\')
            p++;
        o[n++] = *p++;
    }
    o[n] = 0;
    return o;
}

/* Explain q (ds: at that snapshot) as JSON, freed by the next call. */
static const char *explained(hxq_docs *d, hxq_dsnap *ds, const char *coll, hxq_query *q)
{
    static char out[8192];
    void *doc = NULL;
    char *j = NULL;
    size_t len = 0;
    hxq_status s = ds ? hxq_dsnap_query_explain(ds, coll, q, &doc, &len)
                      : hxq_query_explain(d, coll, q, &doc, &len);
    if (s != HXQ_OK) {
        HXCHECK(doc == NULL && len == 0);
        snprintf(out, sizeof out, "<%s>", hxq_status_str(s));
        return out;
    }
    HXREQUIRE_EQ_INT(hxq_doc_json(d, doc, len, &j, NULL), HXQ_OK);
    snprintf(out, sizeof out, "%s", j);
    hxq_doc_free(d, j);
    hxq_doc_free(d, doc);
    return out;
}

/* Does explain say what cursor cur, just opened with q, does? */
static void plan_agrees(hxq_docs *d, hxq_dsnap *ds, const char *coll, hxq_query *q,
                        const hxq_cursor *cur)
{
    static const char *const rows[] = { "all", "end", "runs", "", "runs" };
    int mode, covered = hxq__cursor_covered(cur, NULL, NULL);
    uint32_t ranges;
    const char *ix = hxq__cursor_plan(cur, &mode, &ranges), *e = explained(d, ds, coll, q);
    char num[20];
    int bad;
    snprintf(num, sizeof num, "%u", (unsigned)ranges);
    bad = strcmp(plan_field(e, "read"), mode == 6 ? "count" : ix ? "index" : "collection") != 0;
    if (ix) {
        bad |= !ds && strcmp(plan_field(e, "index"), ix) != 0;
        bad |= strcmp(plan_field(e, "ranges"), num) != 0;
        bad |= strcmp(plan_field(e, "covered"), covered ? "true" : "false") != 0;
    }
    if (mode >= 3)
        bad |= strcmp(plan_field(e, "rows"), rows[mode - 3]) != 0;
    else
        bad |= (mode == 2) != (strcmp(plan_field(e, "order"), "index") == 0);
    if (bad)
        hxtests_note("%s mode %d ranges %u covered %d, explained: %s", ix ? ix : "scan", mode,
                     (unsigned)ranges, covered, e);
    HXCHECK(!bad);
    plans_checked++;
}

#endif
