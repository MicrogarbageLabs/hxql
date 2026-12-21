/*
 * tool: the hxql command-line tool (tools/hxql.c), run in-process through
 * hxql_main on temporary files: each command's output and exit status,
 * usage errors, dump then load (binary bytes, escapes, all UTF-8 cases),
 * a load that fails half-way leaving nothing, check finding damage,
 * --shared beside a writer, backups.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "../tools/hxql_tool.h"
#ifdef HXQ_ENABLE_DOCS
#  include "hxq_doc.h"
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char out_buf[1 << 16], err_buf[1 << 14];

static const char *path(const char *name)
{
    static char p[4][1100];
    static int k;
    k = (k + 1) % 4;
    snprintf(p[k], sizeof p[k], "%s/%s", hxtests_dir(), name);
    return p[k];
}

static void fresh(const char *name)
{
    remove(path(name));
}

/* Read all of f (from its start) into buf, NUL-terminated. */
static void slurp_stream(FILE *f, char *buf, size_t cap)
{
    size_t n;
    rewind(f);
    n = fread(buf, 1, cap - 1, f);
    buf[n] = 0;
}

/* Run hxql with these arguments (NULL-terminated) and this standard
 * input: the exit status; out_buf and err_buf get what it wrote. */
static int run(const char *input, ...)
{
    char *argv[16];
    int argc = 0;
    va_list ap;
    FILE *in, *out, *err;
    int r;
    argv[argc++] = (char *)"hxql";
    va_start(ap, input);
    for (;;) {
        char *a = va_arg(ap, char *);
        if (!a)
            break;
        HXREQUIRE(argc < 15);
        argv[argc++] = a;
    }
    va_end(ap);
    argv[argc] = NULL;
    { /* its own names: path()'s buffers may hold the arguments */
        char pin[1100], pout[1100], perr[1100];
        snprintf(pin, sizeof pin, "%s/in.txt", hxtests_dir());
        snprintf(pout, sizeof pout, "%s/out.txt", hxtests_dir());
        snprintf(perr, sizeof perr, "%s/err.txt", hxtests_dir());
        in = fopen(pin, "w+b");
        out = fopen(pout, "w+b");
        err = fopen(perr, "w+b");
    }
    HXREQUIRE(in && out && err);
    if (input)
        fwrite(input, 1, strlen(input), in);
    rewind(in);
    r = hxql_main(argc, argv, in, out, err);
    slurp_stream(out, out_buf, sizeof out_buf);
    slurp_stream(err, err_buf, sizeof err_buf);
    fclose(in);
    fclose(out);
    fclose(err);
    return r;
}

#define DB(name) ((char *)path(name))

/* ---- usage ------------------------------------------------------------------- */

HXTEST(usage_errors)
{
    HXCHECK_EQ_INT(run(NULL, NULL), 2);
    HXCHECK(strstr(err_buf, "usage:") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("u.db"), NULL), 2);
    HXCHECK_EQ_INT(run(NULL, DB("u.db"), "frob", NULL), 2);
    HXCHECK(strstr(err_buf, "unknown command") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--frob", DB("u.db"), "info", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, DB("u.db"), "get", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, DB("u.db"), "put", "a", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, DB("u.db"), "info", "extra", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--readonly", "--shared", DB("u.db"), "info", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, DB("u.db"), "put", "x:0", "v", NULL), 2); /* odd hex */
    HXCHECK_EQ_INT(run(NULL, DB("u.db"), "put", "x:zz", "v", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--help", NULL), 0);
    HXCHECK(strstr(out_buf, "usage:") != NULL);
    fresh("u.db");
    HXCHECK_EQ_INT(run(NULL, DB("u.db"), "info", NULL), 1); /* not there */
    HXCHECK(strstr(err_buf, "not found") != NULL);
}

/* ---- keys and values ------------------------------------------------------------ */

HXTEST(put_get_delete_keys_info)
{
    fresh("k.db");
    HXCHECK_EQ_INT(run(NULL, DB("k.db"), "put", "apple", "red", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("k.db"), "put", "apricot", "orange", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("k.db"), "put", "x:01ff5c", "x:0aff", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("k.db"), "put", "x:00aa", "v", NULL), 1); /* reserved */
    HXCHECK(strstr(err_buf, "invalid") != NULL);

    HXCHECK_EQ_INT(run(NULL, DB("k.db"), "get", "apple", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "red\n");
    HXCHECK_EQ_INT(run(NULL, DB("k.db"), "get", "x:01ff5c", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "\\x0a\\xff\n");
    HXCHECK_EQ_INT(run(NULL, DB("k.db"), "get", "pear", NULL), 1);
    HXCHECK(strstr(err_buf, "not found") != NULL);

    HXCHECK_EQ_INT(run(NULL, DB("k.db"), "keys", "ap", NULL), 0);
    HXCHECK(strstr(out_buf, "apple\n") && strstr(out_buf, "apricot\n"));
    HXCHECK(!strstr(out_buf, "\\x01"));
    HXCHECK_EQ_INT(run(NULL, DB("k.db"), "keys", NULL), 0);
    HXCHECK(strstr(out_buf, "\\x01\\xff\\\\\n") != NULL); /* 5c is a backslash */

    HXCHECK_EQ_INT(run(NULL, DB("k.db"), "delete", "apple", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("k.db"), "delete", "apple", NULL), 1);
    HXCHECK_EQ_INT(run(NULL, DB("k.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "format 4\nkeys 2\nlog bytes ") == out_buf);
    HXCHECK(strstr(out_buf, "checkpoint none\n") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("k.db"), "checkpoint", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("k.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "checkpoint at ") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("k.db"), "sync", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("k.db"), "compact", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("k.db"), "get", "apricot", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "orange\n");

    /* read-only */
    HXCHECK_EQ_INT(run(NULL, "--readonly", DB("k.db"), "put", "a", "b", NULL), 1);
    HXCHECK(strstr(err_buf, "read-only") != NULL || strstr(err_buf, "readonly") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--readonly", DB("k.db"), "get", "apricot", NULL), 0);
}

/* ---- dump and load --------------------------------------------------------------- */

static uint32_t rng;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

/* Random bytes: ASCII with quotes, backslashes and controls; valid UTF-8
 * of every length; and bytes that are not UTF-8. */
static size_t random_bytes(unsigned char *b, int key)
{
    size_t n = 0, len = (size_t)(key ? 1 + rnd() % 20 : rnd() % 60);
    while (n < len) {
        uint32_t r = rnd() % 10;
        if (r < 4) {
            static const char tricky[] = "\"\\/\b\f\n\r\t\x01\x1f\x7f az";
            b[n++] = (unsigned char)tricky[rnd() % (sizeof tricky - 1)];
        } else if (r < 6) {
            b[n++] = (unsigned char)(0x20 + rnd() % 0x5f);
        } else if (r < 7) { /* two-byte */
            b[n++] = 0xC3;
            b[n++] = 0xA9;
        } else if (r < 8) { /* three-byte, and four-byte (needs a surrogate pair) */
            static const unsigned char e[] = { 0xE2, 0x82, 0xAC, 0xF0, 0x9F, 0x98, 0x80 };
            memcpy(b + n, rnd() % 2 ? e : e + 3, rnd() % 2 ? 3 : 4);
            n += b[n] == 0xE2 ? 3 : 4;
        } else {
            b[n++] = (unsigned char)(0x80 + rnd() % 0x80); /* not UTF-8, likely */
        }
    }
    if (key && b[0] == 0)
        b[0] = 1;
    return n;
}

HXTEST(dump_then_load, .timeout_ms = 60000)
{
    static char dump1[1 << 16];
    hxq_options o;
    hxq_db *a = NULL, *b = NULL;
    hxq_iter *it = NULL;
    const void *k;
    uint32_t kl, vl;
    int i;
    long n = 0;
    fresh("d1.db");
    fresh("d2.db");
    rng = 99;
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(path("d1.db"), &o, &a), HXQ_OK);
    for (i = 0; i < 300; i++) {
        unsigned char kb[80], vb[260];
        size_t kn = random_bytes(kb, 1), vn = random_bytes(vb, 0);
        HXREQUIRE_EQ_INT(hxq_put(a, kb, (uint32_t)kn, vb, (uint32_t)vn), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_close(a), HXQ_OK);

    HXCHECK_EQ_INT(run(NULL, DB("d1.db"), "dump", NULL), 0);
    strcpy(dump1, out_buf);
    HXCHECK(strstr(dump1, "\"k64\"") && strstr(dump1, "\\u0001") && strstr(dump1, "\\\""));
    HXCHECK_EQ_INT(run(dump1, DB("d2.db"), "load", NULL), 0);
    HXCHECK(strstr(out_buf, "loaded ") == out_buf);

    /* Every key and value the same, through the API. */
    HXREQUIRE_EQ_INT(hxq_open(path("d1.db"), NULL, &a), HXQ_OK);
    o.flags = HXQ_OPEN_READONLY;
    HXREQUIRE_EQ_INT(hxq_open(path("d2.db"), &o, &b), HXQ_OK);
    HXCHECK_EQ_UINT(hxq_count(a), hxq_count(b));
    HXREQUIRE_EQ_INT(hxq_iter_open(a, &it), HXQ_OK);
    while (hxq_iter_next(it, &k, &kl, &vl) == HXQ_OK) {
        unsigned char va[300], vb[300];
        uint32_t na = 0, nb = 0;
        HXREQUIRE_EQ_INT(hxq_iter_value(it, va, sizeof va, &na), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_get(b, k, kl, vb, sizeof vb, &nb), HXQ_OK);
        HXCHECK(na == nb && memcmp(va, vb, na) == 0);
        n++;
    }
    hxq_iter_close(it);
    HXCHECK_EQ_UINT(n, hxq_count(a));
    hxq_close(a);
    hxq_close(b);
    HXCHECK_EQ_INT(run(NULL, DB("d2.db"), "dump", NULL), 0);
    HXCHECK_EQ_UINT(strlen(out_buf), strlen(dump1)); /* same lines (any order) */
}

HXTEST(load_reads_json)
{
    fresh("j.db");
    HXCHECK_EQ_INT(run("{\"v\": \"after\", \"k\": \"order\"}\n"
                       "{ \"k64\" : \"AQI=\" , \"v64\":\"\"}\r\n"
                       "\n"
                       "{\"k\": \"esc\", \"v\": \"\\u00e9\\ud83d\\ude00\\/\\n\"}\n",
                       DB("j.db"), "load", NULL),
                   0);
    HXCHECK_EQ_STR(out_buf, "loaded 3 keys\n");
    HXCHECK_EQ_INT(run(NULL, DB("j.db"), "get", "order", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "after\n");
    HXCHECK_EQ_INT(run(NULL, DB("j.db"), "get", "x:0102", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "\n");
    HXCHECK_EQ_INT(run(NULL, DB("j.db"), "get", "esc", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "\\xc3\\xa9\\xf0\\x9f\\x98\\x80/\\x0a\n");
}

/* A bad line, or a value too large, anywhere: nothing of the load stays. */
HXTEST(a_load_that_fails_leaves_nothing)
{
    static const char *const bad[] = {
        "{\"k\": \"b\"}",                          /* no value */
        "{\"k\": \"b\", \"v\": \"1\", \"k\": \"c\"}", /* a key twice */
        "{\"k\": \"b\", \"v\": \"1\"} junk",
        "{\"k\": \"b\", \"x\": \"1\"}",
        "{\"k64\": \"A\", \"v\": \"1\"}",          /* bad base64 */
        "{\"k64\": \"A=AA\", \"v\": \"1\"}",
        "{\"k\": \"b\\q\", \"v\": \"1\"}",        /* bad escape */
        "{\"k\": \"b\\ud800\", \"v\": \"1\"}",    /* a lone surrogate */
        "{\"k\": \"b\", \"v\": \"1\"",
        "[\"k\", \"v\"]",
        "{\"k\": \"\", \"v\": \"1\"}",            /* an empty key: put fails */
        "{\"k64\": \"AA==\", \"v\": \"1\"}",      /* a reserved key */
    };
    size_t i;
    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char input[512];
        fresh("f.db");
        HXREQUIRE_EQ_INT(run(NULL, DB("f.db"), "put", "keep", "1", NULL), 0);
        snprintf(input, sizeof input, "{\"k\": \"a\", \"v\": \"1\"}\n%s\n{\"k\": \"c\", \"v\": \"1\"}\n",
                 bad[i]);
        HXCHECK_EQ_INT(run(input, DB("f.db"), "load", NULL), 1);
        HXCHECK(strstr(err_buf, "line 2") != NULL);
        HXCHECK_EQ_INT(run(NULL, DB("f.db"), "keys", NULL), 0);
        HXCHECK_EQ_STR(out_buf, "keep\n");
    }
}

/* Bytes that look like UTF-8 but are not (a surrogate, overlong forms,
 * past U+10FFFF) are dumped in base64: JSON strings must be UTF-8. */
HXTEST(not_quite_utf8_goes_as_base64)
{
    static const char *const bad[] = {
        "x:eda080",   /* U+D800, a surrogate */
        "x:e08080",   /* an overlong 3-byte form */
        "x:f0808080", /* an overlong 4-byte form */
        "x:f4908080", /* past U+10FFFF */
        "x:c3",       /* cut short */
    };
    size_t i;
    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        fresh("u8.db");
        HXREQUIRE_EQ_INT(run(NULL, DB("u8.db"), "put", "k", bad[i], NULL), 0);
        HXCHECK_EQ_INT(run(NULL, DB("u8.db"), "dump", NULL), 0);
        HXCHECK(strstr(out_buf, "\"v64\"") != NULL);
    }
    fresh("u8.db");
    HXREQUIRE_EQ_INT(run(NULL, DB("u8.db"), "put", "k", "x:f48fbfbf", NULL), 0); /* U+10FFFF */
    HXCHECK_EQ_INT(run(NULL, DB("u8.db"), "dump", NULL), 0);
    HXCHECK(strstr(out_buf, "\"v\": ") != NULL);
}

#ifdef HXQ_ENABLE_DOCS
/* Documents' keys (00...) are not plain keys: keys and dump leave them
 * out (export, in milestone 26, has them). */
HXTEST(documents_are_not_keys)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    fresh("dk.db");
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(path("dk.db"), &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_doc_put_json(d, "c", "a", 1, "{\"n\":1}", 7, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(db, "plain", 5, "1", 1), HXQ_OK);
    hxq_docs_close(d);
    hxq_close(db);
    HXCHECK_EQ_INT(run(NULL, DB("dk.db"), "keys", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "plain\n");
    HXCHECK_EQ_INT(run(NULL, DB("dk.db"), "dump", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"k\": \"plain\", \"v\": \"1\"}\n");
    HXCHECK_EQ_INT(run(NULL, DB("dk.db"), "check", NULL), 0); /* checks them, though */
    HXCHECK_EQ_STR(out_buf, "ok: 2 keys, 5 value bytes\n"); /* a1 61 6e 01, and "1" */
}
#endif

/* Damage to a delete record before the checkpoint: no read of a live
 * value meets it, only the full check at open. */
HXTEST(check_reads_every_record)
{
    FILE *f;
    int ch;
    long at = 32 + (20 + 1 + 1) + (20 + 1 + 1) + 20; /* the delete's key byte */
    fresh("cd.db");
    HXREQUIRE_EQ_INT(run(NULL, DB("cd.db"), "put", "a", "1", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("cd.db"), "put", "b", "2", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("cd.db"), "delete", "a", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("cd.db"), "checkpoint", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("cd.db"), "check", NULL), 0);
    /* the log: header, PUT a (22, then its close's marker), ... find the
     * delete by its op byte instead of counting markers */
    f = fopen(path("cd.db"), "r+b");
    HXREQUIRE(f != NULL);
    {
        static unsigned char img[4096];
        size_t n = fread(img, 1, sizeof img, f), i;
        at = -1;
        for (i = 32; i + 21 < n; i++)
            if (img[i] == 2 && img[i + 2] == 1 && img[i + 4] == 0 && img[i + 20] == 'a') {
                at = (long)i + 20; /* a DELETE of "a": its key */
                break;
            }
    }
    HXREQUIRE(at > 0);
    fseek(f, at, SEEK_SET);
    ch = fgetc(f);
    fseek(f, at, SEEK_SET);
    fputc(ch ^ 0x01, f);
    fclose(f);
    HXCHECK_EQ_INT(run(NULL, DB("cd.db"), "keys", NULL), 0); /* not seen */
    HXCHECK_EQ_INT(run(NULL, DB("cd.db"), "check", NULL), 1);
    HXCHECK(strstr(err_buf, "corrupt") != NULL);
}

/* ---- check, shared, backup -------------------------------------------------------- */

HXTEST(check_finds_damage)
{
    FILE *f;
    long size;
    int ch;
    fresh("c.db");
    HXREQUIRE_EQ_INT(run(NULL, DB("c.db"), "put", "first", "a value to damage", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("c.db"), "put", "second", "b", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("c.db"), "checkpoint", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("c.db"), "check", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "ok: 2 keys, 18 value bytes\n");
    /* flip a byte of the first record's value: before the checkpoint, so a
     * plain open does not read it */
    f = fopen(path("c.db"), "r+b");
    HXREQUIRE(f != NULL);
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    HXREQUIRE(size > 80);
    fseek(f, 32 + 20 + 5 + 3, SEEK_SET);
    ch = fgetc(f);
    fseek(f, 32 + 20 + 5 + 3, SEEK_SET);
    fputc(ch ^ 0x20, f);
    fclose(f);
    HXCHECK_EQ_INT(run(NULL, DB("c.db"), "info", NULL), 0); /* from the checkpoint */
    HXCHECK_EQ_INT(run(NULL, DB("c.db"), "check", NULL), 1);
    HXCHECK(strstr(err_buf, "corrupt") != NULL);
}

HXTEST(shared_beside_a_writer)
{
    hxq_options o;
    hxq_db *w = NULL;
    fresh("s.db");
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(path("s.db"), &o, &w), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(w, "a", 1, "1", 1), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_sync(w), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_put(w, "b", 1, "2", 1), HXQ_OK); /* not synced */
    HXCHECK_EQ_INT(run(NULL, DB("s.db"), "info", NULL), 1); /* locked out */
    HXCHECK(strstr(err_buf, "locked") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--shared", DB("s.db"), "keys", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "a\n"); /* the last sync */
    HXCHECK_EQ_INT(run(NULL, "--shared", DB("s.db"), "put", "c", "3", NULL), 1);
    hxq_close(w);
}

HXTEST(backup)
{
    static char before[1 << 12];
    FILE *f;
    size_t n0, n1;
    static unsigned char img0[1 << 16], img1[1 << 16];
    fresh("src.db");
    fresh("copy.db");
    HXREQUIRE_EQ_INT(run(NULL, DB("src.db"), "put", "a", "1", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("src.db"), "put", "a", "2", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("src.db"), "put", "b", "3", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("src.db"), "dump", NULL), 0);
    strcpy(before, out_buf);
    f = fopen(path("src.db"), "rb");
    n0 = fread(img0, 1, sizeof img0, f);
    fclose(f);
    HXCHECK_EQ_INT(run(NULL, DB("src.db"), "backup", DB("copy.db"), NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("copy.db"), "dump", NULL), 0);
    HXCHECK_EQ_STR(out_buf, before);
    HXCHECK_EQ_INT(run(NULL, DB("copy.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "checkpoint at ") != NULL); /* a compaction's */
    f = fopen(path("src.db"), "rb"); /* the source was not written */
    n1 = fread(img1, 1, sizeof img1, f);
    fclose(f);
    HXCHECK(n0 == n1 && memcmp(img0, img1, n0) == 0);
    HXCHECK_EQ_INT(run(NULL, DB("src.db"), "backup", DB("copy.db"), NULL), 1); /* not empty */
    HXCHECK(strstr(err_buf, "not empty") != NULL);
}

HXTESTS_MAIN()
