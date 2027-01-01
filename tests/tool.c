/*
 * tool: the hxql command-line tool (tools/hxql.c), run in-process through
 * hxql_main on temporary files: each command's output and exit status,
 * usage errors, dump then load (binary bytes, escapes, all UTF-8 cases),
 * a load that fails half-way leaving nothing, check finding damage,
 * --shared beside a writer, backups; documents (export then import, find
 * against the API, check on documents and indexes, saved indexes), and
 * flash images written by the simulated flash.
 *
 * Public domain (CC0). No warranty.
 */
#define HXTESTS_IMPLEMENTATION
#include "hxtests.h"

#include "hxql.h"
#include "hxq_internal.h" /* hxq__crc32c, to damage a record by hand */
#include "../tools/hxql_tool.h"
#include "flash_sim.h"
#ifdef HXQ_ENABLE_DOCS
#  include "hxq_doc.h"
#  include "hxq_doc_internal.h" /* to save a wrong index by hand */
#  include "doc_gen.h"
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The tool's purge line: a docs build counts documents too. */
#ifdef HXQ_ENABLE_DOCS
#define PURGED_KEYS(n) "purged " n " keys, 0 documents\n"
#else
#define PURGED_KEYS(n) "purged " n " keys\n"
#endif

static char out_buf[1 << 20], err_buf[1 << 14];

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
    HXCHECK(strstr(out_buf, "format 4\nencrypted no\nkeys 2\nlog bytes ") == out_buf);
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
 * out (export has them). */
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
    HXCHECK_EQ_STR(out_buf, "ok: 2 keys, 5 value bytes\n" /* a1 61 6e 01, and "1" */
                            "ok: 1 collections, 1 documents, 0 indexes\n");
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
    HXCHECK(strstr(out_buf, "backed up to ") != NULL && strstr(out_buf, " at 0:") != NULL);
    {
        char pos[64];
        const char *at = strstr(out_buf, " at ");
        size_t n = strcspn(at + 4, "\n");
        memcpy(pos, at + 4, n);
        pos[n] = 0;
        /* the copy is a replica at the position printed */
        HXCHECK_EQ_INT(run(NULL, DB("copy.db"), "replica-pos", NULL), 0);
        HXCHECK(strncmp(out_buf, pos, n) == 0 && out_buf[n] == '\n');
    }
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
    { /* the source goes on; the copy follows its feed from the position */
        static char feed[1 << 12];
        HXREQUIRE_EQ_INT(run(NULL, DB("src.db"), "put", "c", "4", NULL), 0);
        HXREQUIRE_EQ_INT(run(NULL, DB("copy.db"), "replica-pos", NULL), 0);
        out_buf[strcspn(out_buf, "\n")] = 0;
        {
            char pos[64];
            strcpy(pos, out_buf);
            HXREQUIRE_EQ_INT(run(NULL, DB("src.db"), "feed", pos, NULL), 0);
        }
        strcpy(feed, out_buf);
        HXREQUIRE_EQ_INT(run(feed, DB("copy.db"), "apply", NULL), 0);
        HXREQUIRE_EQ_INT(run(NULL, DB("src.db"), "dump", NULL), 0);
        strcpy(before, out_buf);
        HXCHECK_EQ_INT(run(NULL, DB("copy.db"), "dump", NULL), 0);
        HXCHECK_EQ_STR(out_buf, before);
    }
}

/* ---- key order ------------------------------------------------------------------------ */

/* ---- keys that expire ------------------------------------------------------------------- */

HXTEST(keys_that_expire)
{
    static char feed[1 << 12], dumped[1 << 12];
    fresh("ex.db");
    fresh("ex2.db");
    fresh("ex3.db");
    fresh("ex4.db");
    /* a put with --ttl makes an 8.0 database (6.0 before milestone 47), by
     * the clock it is given */
    HXCHECK_EQ_INT(run(NULL, "--now", "1000", "--ttl", "10", DB("ex.db"), "put", "a", "1", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--now", "1000", DB("ex.db"), "put", "b", "2", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--now", "1000", "--expires", "2000", DB("ex.db"), "put", "c", "3",
                       NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--now", "1000", DB("ex.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "format 8\n") != NULL);
    HXCHECK(strstr(out_buf, "expiring keys 2\n") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--now", "1009", DB("ex.db"), "get", "a", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "1\n");
    HXCHECK_EQ_INT(run(NULL, "--now", "1010", DB("ex.db"), "get", "a", NULL), 1);
    HXCHECK(strstr(err_buf, "not found") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "get", "a", NULL), 1); /* (by the real clock: long gone) */
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "keys", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "b\n");
    /* dump writes the expiries, load keeps them */
    HXCHECK_EQ_INT(run(NULL, "--now", "1000", DB("ex.db"), "dump", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"k\": \"a\", \"v\": \"1\", \"expires\": 1010}\n"
                            "{\"k\": \"b\", \"v\": \"2\"}\n"
                            "{\"k\": \"c\", \"v\": \"3\", \"expires\": 2000}\n");
    strcpy(dumped, out_buf);
    HXCHECK_EQ_INT(run(dumped, DB("ex2.db"), "load", NULL), 1); /* (no clock: a 4.1 database) */
    HXCHECK(strstr(err_buf, "--clock") != NULL);
    fresh("ex2.db");
    HXCHECK_EQ_INT(run(dumped, "--clock", DB("ex2.db"), "load", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--now", "1000", DB("ex2.db"), "dump", NULL), 0);
    HXCHECK_EQ_STR(out_buf, dumped);
    /* the feed carries them, and apply keeps them */
    HXCHECK_EQ_INT(run(NULL, "--now", "1000", DB("ex.db"), "feed", NULL), 0);
    HXCHECK(strstr(out_buf, "\"expires\": 1010}") != NULL);
    strcpy(feed, out_buf);
    HXCHECK_EQ_INT(run(feed, "--clock", DB("ex3.db"), "apply", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--now", "1000", DB("ex3.db"), "dump", NULL), 0);
    HXCHECK_EQ_STR(out_buf, dumped);
    /* an older database: no expiring puts until a compaction with a clock */
    HXCHECK_EQ_INT(run(NULL, DB("ex4.db"), "put", "p", "1", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--ttl", "5", DB("ex4.db"), "put", "q", "1", NULL), 1);
    HXCHECK(strstr(err_buf, "compact it with --clock") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--clock", DB("ex4.db"), "compact", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ex4.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "format 8\n") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--ttl", "500", DB("ex4.db"), "put", "q", "1", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ex4.db"), "get", "q", NULL), 0);
    /* a compaction leaves out what has expired */
    HXCHECK_EQ_INT(run(NULL, "--now", "1500", DB("ex.db"), "compact", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--now", "1500", DB("ex.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "keys 2\n") != NULL && strstr(out_buf, "expiring keys 1\n") != NULL);
    /* purge: the expired keys deleted (a feed shows the deletes) */
    HXCHECK_EQ_INT(run(NULL, "--now", "1500", "--ttl", "5", DB("ex.db"), "put", "t", "1", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--now", "1500", DB("ex.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "keys 3\n") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--now", "1503", DB("ex.db"), "purge", NULL), 0);
    HXCHECK_EQ_STR(out_buf, PURGED_KEYS("0"));
    HXCHECK_EQ_INT(run(NULL, "--now", "2001", DB("ex.db"), "purge", NULL), 0);
    HXCHECK_EQ_STR(out_buf, PURGED_KEYS("2")); /* c (2000) and t (1505) */
    HXCHECK_EQ_INT(run(NULL, "--now", "2001", DB("ex.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "keys 1\n") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "feed", NULL), 0);
    HXCHECK(strstr(out_buf, "{\"op\": \"del\", \"k\": \"t\"}") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("ex4.db"), "purge", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ex2.db"), "purge", NULL), 0); /* (by the real clock) */
    HXCHECK_EQ_STR(out_buf, PURGED_KEYS("2")); /* a and c; b never expires */
    { /* a pass of many steps */
        static char lines[1 << 16];
        size_t at = 0;
        int i;
        fresh("ex6.db");
        for (i = 0; i < 400; i++)
            at += (size_t)sprintf(lines + at, "{\"k\": \"key%03d\", \"v\": \"value\", "
                                              "\"expires\": %d}\n",
                                  i, i % 4 ? 1100 : 9000);
        HXCHECK_EQ_INT(run(lines, "--now", "1000", DB("ex6.db"), "load", NULL), 0);
        HXCHECK_EQ_INT(run(NULL, "--now", "2000", DB("ex6.db"), "purge", NULL), 0);
        HXCHECK_EQ_STR(out_buf, PURGED_KEYS("300"));
    }
    fresh("ex5.db");
    HXCHECK_EQ_INT(run(NULL, DB("ex5.db"), "put", "a", "1", NULL), 0); /* 4.1: nothing expires */
    HXCHECK_EQ_INT(run(NULL, DB("ex5.db"), "purge", NULL), 0);
    HXCHECK_EQ_STR(out_buf, PURGED_KEYS("0"));
    /* the options */
    HXCHECK_EQ_INT(run(NULL, "--ttl", "5", "--expires", "9", DB("ex.db"), "put", "z", "1", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--ttl", "x", DB("ex.db"), "put", "z", "1", NULL), 2);
    HXCHECK_EQ_INT(run("{\"k\": \"z\", \"v\": \"1\", \"expires\": 0}\n", "--clock", DB("ex2.db"),
                       "load", NULL), 1);
    HXCHECK_EQ_INT(run("{\"k\": \"z\", \"v\": \"1\", \"expires\": \"9\"}\n", "--clock",
                       DB("ex2.db"), "load", NULL), 1);
}

/* ---- namespaces ----------------------------------------------------------------------- */

HXTEST(namespaces)
{
    static char dumped[1 << 12];
    fresh("ns.db");
    fresh("ns2.db");
    HXCHECK_EQ_INT(run(NULL, "--ns", "cfg", DB("ns.db"), "put", "theme", "dark", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--ns", "cfg", DB("ns.db"), "put", "lang", "en", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--ns", "cache", DB("ns.db"), "put", "theme", "css", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ns.db"), "put", "theme", "plain", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--ns", "cfg", DB("ns.db"), "get", "theme", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "dark\n");
    HXCHECK_EQ_INT(run(NULL, "--ns", "cache", DB("ns.db"), "get", "theme", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "css\n");
    HXCHECK_EQ_INT(run(NULL, DB("ns.db"), "get", "theme", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "plain\n");
    HXCHECK_EQ_INT(run(NULL, "--ns", "cfg", DB("ns.db"), "keys", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "lang\ntheme\n");
    HXCHECK_EQ_INT(run(NULL, "--ns", "cfg", "--reverse", DB("ns.db"), "keys", "t", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "theme\n");
    HXCHECK_EQ_INT(run(NULL, "--ns", "cfg", DB("ns.db"), "range", "", "m", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "lang\n");
    HXCHECK_EQ_INT(run(NULL, DB("ns.db"), "keys", NULL), 0); /* the database's own only */
    HXCHECK_EQ_STR(out_buf, "theme\n");
    HXCHECK_EQ_INT(run(NULL, "--ns", "bin", DB("ns.db"), "put", "x:00ab", "v", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--ns", "bin", DB("ns.db"), "keys", NULL), 0); /* a 00 key is its */
    HXCHECK_EQ_STR(out_buf, "\\x00\\xab\n");
    HXCHECK_EQ_INT(run(NULL, "--ns", "bin", DB("ns.db"), "delete", "x:00ab", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ns.db"), "namespaces", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "cache 1\ncfg 2\n");
    /* dump and load within one */
    HXCHECK_EQ_INT(run(NULL, "--ns", "cfg", DB("ns.db"), "dump", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"k\": \"lang\", \"v\": \"en\"}\n{\"k\": \"theme\", \"v\": \"dark\"}\n");
    strcpy(dumped, out_buf);
    HXCHECK_EQ_INT(run(dumped, "--ns", "other", DB("ns2.db"), "load", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--ns", "other", DB("ns2.db"), "dump", NULL), 0);
    HXCHECK_EQ_STR(out_buf, dumped);
    HXCHECK_EQ_INT(run(NULL, DB("ns2.db"), "namespaces", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "other 2\n");
    /* delete, and expiry in one */
    HXCHECK_EQ_INT(run(NULL, "--ns", "cfg", DB("ns.db"), "delete", "lang", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--ns", "cfg", DB("ns.db"), "get", "lang", NULL), 1);
    fresh("ns3.db"); /* (a --ttl makes it 8.0) */
    HXCHECK_EQ_INT(run(NULL, "--ns", "s", "--now", "100", "--ttl", "10", DB("ns3.db"), "put",
                       "tok", "x", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--ns", "s", "--now", "105", DB("ns3.db"), "get", "tok", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--ns", "s", "--now", "110", DB("ns3.db"), "get", "tok", NULL), 1);
    /* the options */
    HXCHECK_EQ_INT(run(NULL, "--ns", "cfg", DB("ns.db"), "info", NULL), 2);
    HXCHECK(strstr(err_buf, "--ns is for") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--ns", "", DB("ns.db"), "keys", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--ns", DB("ns.db"), NULL), 2);
}

HXTEST(keys_in_order_ranges_and_reverse)
{
    static const char *const keys[] = { "b", "a", "ab", "c", "x:ff", "x:01", "aa", "b\\" };
    size_t i;
    fresh("o.db");
    for (i = 0; i < sizeof keys / sizeof keys[0]; i++)
        HXREQUIRE_EQ_INT(run(NULL, DB("o.db"), "put", keys[i], "v", NULL), 0);
#ifdef HXQ_ENABLE_DOCS
    HXREQUIRE_EQ_INT(run(NULL, DB("o.db"), "doc-put", "c", "d", "{}", NULL), 0); /* left out */
#endif
    HXCHECK_EQ_INT(run(NULL, DB("o.db"), "keys", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "\\x01\na\naa\nab\nb\nb\\\\\nc\n\\xff\n");
    HXCHECK_EQ_INT(run(NULL, "--reverse", DB("o.db"), "keys", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "\\xff\nc\nb\\\\\nb\nab\naa\na\n\\x01\n");
    HXCHECK_EQ_INT(run(NULL, DB("o.db"), "keys", "a", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "a\naa\nab\n");
    HXCHECK_EQ_INT(run(NULL, "--reverse", "--readonly", DB("o.db"), "keys", "a", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "ab\naa\na\n");
    HXCHECK_EQ_INT(run(NULL, DB("o.db"), "range", "aa", "b\\", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "aa\nab\nb\n");
    HXCHECK_EQ_INT(run(NULL, DB("o.db"), "range", "", "ab", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "\\x01\na\naa\n");
    HXCHECK_EQ_INT(run(NULL, DB("o.db"), "range", "c", "", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "c\n\\xff\n");
    HXCHECK_EQ_INT(run(NULL, "--reverse", DB("o.db"), "range", "a", "b", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "ab\naa\na\n");
    HXCHECK_EQ_INT(run(NULL, DB("o.db"), "range", "x:01", "x:02", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "\\x01\n");
    HXCHECK_EQ_INT(run(NULL, DB("o.db"), "range", "c", "a", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "");
    /* a prefix or range that starts at 00, where the documents are */
    HXCHECK_EQ_INT(run(NULL, DB("o.db"), "keys", "x:00", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "");
    HXCHECK_EQ_INT(run(NULL, DB("o.db"), "range", "x:00", "x:02", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "\\x01\n");
    HXCHECK_EQ_INT(run(NULL, DB("o.db"), "range", "x:0", "", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, DB("o.db"), "range", "a", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--reverse", DB("o.db"), "dump", NULL), 0);
    HXCHECK(strstr(out_buf, "{\"k64\": \"/w==\", \"v\": \"v\"}\n{\"k\": \"c\"") == out_buf);
    HXCHECK_EQ_INT(run(NULL, DB("o.db"), "dump", NULL), 0);
    HXCHECK(strstr(out_buf, "{\"k\": \"\\u0001\", \"v\": \"v\"}\n{\"k\": \"a\"") == out_buf);
}

/* ---- the feed and replicas ------------------------------------------------------------ */

static char feed_buf[1 << 16];

HXTEST(feed_and_apply)
{
    char pos[64];
    fresh("fp.db");
    fresh("fr.db");
    HXREQUIRE_EQ_INT(run(NULL, DB("fp.db"), "put", "a", "1", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("fp.db"), "put", "x:00ff", "bin", NULL), 1); /* reserved */
    HXREQUIRE_EQ_INT(run(NULL, DB("fp.db"), "put", "x:ff", "x:00ff", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("fp.db"), "delete", "a", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("fp.db"), "put", "b", "2", NULL), 0);
#ifdef HXQ_ENABLE_DOCS
    HXREQUIRE_EQ_INT(run(NULL, DB("fp.db"), "doc-put", "c", "d", "{\"n\":1}", NULL), 0);
#endif
    HXCHECK_EQ_INT(run(NULL, DB("fr.db"), "replica-pos", NULL), 1); /* no file yet */
    HXREQUIRE_EQ_INT(run(NULL, DB("fr.db"), "put", "stray", "1", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("fr.db"), "replica-pos", NULL), 0);
    HXCHECK_EQ_STR(out_buf, ""); /* none */

    /* a full copy */
    HXREQUIRE_EQ_INT(run(NULL, DB("fp.db"), "feed", NULL), 0);
    HXCHECK(strstr(out_buf, "{\"start\": \"0:32\"}\n{\"op\": \"put\", \"k\": \"a\", \"v\": \"1\"}\n"
                            "{\"end\": \"0:54\"}\n") == out_buf);
    HXCHECK(strstr(out_buf, "{\"op\": \"put\", \"k64\": \"/w==\", \"v64\": \"AP8=\"}\n") != NULL);
    HXCHECK(strstr(out_buf, "{\"op\": \"del\", \"k\": \"a\"}\n") != NULL);
    strcpy(feed_buf, out_buf);
    HXREQUIRE_EQ_INT(run(feed_buf, DB("fr.db"), "apply", NULL), 0);
#ifdef HXQ_ENABLE_DOCS
    HXCHECK_EQ_STR(out_buf, "applied 5 units\n");
    HXCHECK_EQ_INT(run(NULL, DB("fr.db"), "doc-get", "c", "d", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"n\":1}\n");
#else
    HXCHECK_EQ_STR(out_buf, "applied 4 units\n");
#endif
    HXCHECK_EQ_INT(run(NULL, DB("fr.db"), "keys", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "b\n\\xff\n"); /* the stray went with the full copy */
    HXCHECK_EQ_INT(run(feed_buf, DB("fr.db"), "apply", NULL), 0); /* again: a full copy again */
    HXCHECK_EQ_INT(run(NULL, DB("fr.db"), "keys", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "b\n\\xff\n");

    /* from where it is */
    HXREQUIRE_EQ_INT(run(NULL, DB("fr.db"), "replica-pos", NULL), 0);
    HXREQUIRE(strlen(out_buf) > 3 && strlen(out_buf) < sizeof pos);
    strcpy(pos, out_buf);
    pos[strlen(pos) - 1] = 0;
    HXREQUIRE_EQ_INT(run(NULL, DB("fp.db"), "put", "c", "3", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("fp.db"), "feed", pos, NULL), 0);
    HXCHECK(strstr(out_buf, "{\"op\": \"put\", \"k\": \"c\", \"v\": \"3\"}\n{\"end\": ") == out_buf);
    strcpy(feed_buf, out_buf);
    HXREQUIRE_EQ_INT(run(feed_buf, DB("fr.db"), "apply", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "applied 1 units\n");
    HXREQUIRE_EQ_INT(run(feed_buf, DB("fr.db"), "apply", NULL), 0); /* again: applied already */
    HXCHECK_EQ_INT(run(NULL, DB("fr.db"), "keys", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "b\nc\n\\xff\n");

    /* the primary compacts: its old positions are stale, and the replica
     * takes a full copy */
    HXREQUIRE_EQ_INT(run(NULL, DB("fp.db"), "compact", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("fp.db"), "feed", pos, NULL), 1);
    HXCHECK(strstr(err_buf, "stale") != NULL);
    HXREQUIRE_EQ_INT(run(NULL, DB("fp.db"), "delete", "b", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("fp.db"), "feed", NULL), 0);
    HXCHECK(strstr(out_buf, "{\"start\": \"1:32\"}\n") == out_buf);
    strcpy(feed_buf, out_buf);
    HXREQUIRE_EQ_INT(run(feed_buf, DB("fr.db"), "apply", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("fr.db"), "keys", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "c\n\\xff\n");
    HXCHECK_EQ_INT(run(NULL, DB("fr.db"), "replica-pos", NULL), 0);
    HXCHECK(strncmp(out_buf, "1:", 2) == 0);
    /* a unit of the old epoch, without a start: stale */
    HXCHECK_EQ_INT(run("{\"op\": \"put\", \"k\": \"q\", \"v\": \"1\"}\n{\"end\": \"0:9999\"}\n",
                       DB("fr.db"), "apply", NULL), 1);
    HXCHECK(strstr(err_buf, "stale") != NULL);

    /* a unit cut short is left out; one that does not parse stops it all */
    HXCHECK_EQ_INT(run("{\"op\": \"put\", \"k\": \"q\", \"v\": \"1\"}\n", DB("fr.db"), "apply",
                       NULL), 0);
    HXCHECK(strstr(err_buf, "inside a unit") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("fr.db"), "get", "q", NULL), 1);
    {
        static const char *const bad[] = {
            "{\"op\": \"put\", \"k\": \"q\"}",             /* a put without a value */
            "{\"op\": \"del\", \"k\": \"q\", \"v\": \"1\"}", /* a delete with one */
            "{\"op\": \"set\", \"k\": \"q\", \"v\": \"1\"}",
            "{\"op\": \"put\", \"v\": \"1\"}",
            "{\"end\": \"1\"}",
            "{\"end\": \"1:2:3\"}",
            "{\"start\": \"x:1\"}",
            "{\"end\": \"1:2\", \"k\": \"q\"}",
            "{\"op\": \"put\", \"k64\": \"A\", \"v\": \"1\"}",
            "{\"op\": \"put\", \"k\": \"q\", \"v\": \"1\", \"x\": \"1\"}",
            "{\"op\": \"put\", \"k\": \"q\", \"v\": \"1\"} junk",
        };
        size_t i;
        for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
            char in[256];
            snprintf(in, sizeof in, "%s\n{\"end\": \"1:99999\"}\n", bad[i]);
            HXCHECK_EQ_INT(run(in, DB("fr.db"), "apply", NULL), 1);
            HXCHECK(strstr(err_buf, "line 1") != NULL);
            HXCHECK_EQ_INT(run(NULL, DB("fr.db"), "get", "q", NULL), 1);
        }
    }
    /* a full copy of an empty primary empties the replica */
    fresh("fe.db");
    HXREQUIRE_EQ_INT(run(NULL, DB("fe.db"), "put", "gone", "1", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("fe.db"), "delete", "gone", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("fe.db"), "compact", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("fe.db"), "feed", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"start\": \"1:32\"}\n");
    strcpy(feed_buf, out_buf);
    HXREQUIRE_EQ_INT(run(feed_buf, DB("fr.db"), "apply", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "applied 0 units\n");
    HXCHECK_EQ_INT(run(NULL, DB("fr.db"), "keys", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "");
    HXCHECK_EQ_INT(run(NULL, DB("fr.db"), "replica-pos", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "1:32\n");

    HXCHECK_EQ_INT(run(NULL, DB("fp.db"), "feed", "12", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, DB("fp.db"), "feed", "1:x", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, DB("fp.db"), "feed", "1:5", NULL), 1); /* inside the header */
}

/* ---- compaction in steps ----------------------------------------------------------------- */

HXTEST(compact_in_steps)
{
    int i;
    char k[16], v[32];
    fresh("cs.db");
    for (i = 0; i < 30; i++) {
        sprintf(k, "k%02d", i % 10);
        sprintf(v, "value number %d", i);
        HXREQUIRE_EQ_INT(run(NULL, DB("cs.db"), "put", k, v, NULL), 0);
    }
#ifdef HXQ_ENABLE_DOCS
    HXREQUIRE_EQ_INT(run(NULL, DB("cs.db"), "doc-put", "c", "d", "{\"n\":1}", NULL), 0);
#endif
    HXREQUIRE_EQ_INT(run(NULL, DB("cs.db"), "dump", NULL), 0);
    {
        static char before[1 << 12];
        strcpy(before, out_buf);
        HXCHECK_EQ_INT(run(NULL, DB("cs.db"), "compact", "200", NULL), 0);
        HXCHECK(strstr(out_buf, "step 1: ") == out_buf); /* (a record may pass 200) */
        HXCHECK(strstr(out_buf, "\ncompacted in ") != NULL);
        HXCHECK(strstr(out_buf, " steps: ") != NULL);
        HXCHECK_EQ_INT(run(NULL, DB("cs.db"), "dump", NULL), 0);
        HXCHECK_EQ_STR(out_buf, before);
#ifdef HXQ_ENABLE_DOCS
        HXCHECK_EQ_INT(run(NULL, DB("cs.db"), "doc-get", "c", "d", NULL), 0);
        HXCHECK_EQ_STR(out_buf, "{\"n\":1}\n");
#endif
        HXCHECK_EQ_INT(run(NULL, DB("cs.db"), "info", NULL), 0);
        HXCHECK(strstr(out_buf, "checkpoint at ") != NULL); /* the compaction's */
    }
    HXCHECK_EQ_INT(run(NULL, DB("cs.db"), "compact", "100000", NULL), 0); /* one step */
    HXCHECK(strstr(out_buf, "compacted in 1 steps: ") == out_buf);
    HXCHECK_EQ_INT(run(NULL, DB("cs.db"), "compact", "0", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, DB("cs.db"), "compact", "x", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--readonly", DB("cs.db"), "compact", "100", NULL), 1);
}

/* ---- compression ----------------------------------------------------------------------- */

HXTEST(compress_option)
{
    char v[400];
    int i;
    fresh("z.db");
    memset(v, 0, sizeof v);
    for (i = 0; i < 4; i++)
        strcat(v, "the valve pressure is nominal; the valve temperature is nominal. ");
    for (i = 0; i < 10; i++) {
        char k[24];
        sprintf(k, "log%d", i);
        HXREQUIRE_EQ_INT(run(NULL, DB("z.db"), "put", k, v, NULL), 0);
    }
    HXCHECK_EQ_INT(run(NULL, DB("z.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "format 4\n") == out_buf);
    HXCHECK(strstr(out_buf, "values ") == NULL);
    /* compacted with --compress: 5.0, and the saving shown */
    HXCHECK_EQ_INT(run(NULL, "--compress", "32", DB("z.db"), "compact", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("z.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "format 5\n") == out_buf);
    {
        unsigned long long as_put = 0, stored = 0;
        const char *line = strstr(out_buf, "values ");
        HXREQUIRE(line != NULL);
        HXREQUIRE(sscanf(line, "values %llu bytes, stored in %llu", &as_put, &stored) == 2);
        HXCHECK_EQ_UINT(as_put, 10 * strlen(v));
        HXCHECK(stored * 4 < as_put);
    }
    HXCHECK_EQ_INT(run(NULL, DB("z.db"), "get", "log3", NULL), 0);
    HXCHECK(strncmp(out_buf, v, strlen(v)) == 0);
    HXCHECK_EQ_INT(run(NULL, DB("z.db"), "check", NULL), 0);
    /* compacted without it: 4.1 again */
    HXCHECK_EQ_INT(run(NULL, DB("z.db"), "compact", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("z.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "format 4\n") == out_buf);
    HXCHECK_EQ_INT(run(NULL, DB("z.db"), "get", "log3", NULL), 0);
    HXCHECK(strncmp(out_buf, v, strlen(v)) == 0);
    /* a new database made with it is 5.0 from the start */
    fresh("z2.db");
    HXCHECK_EQ_INT(run(NULL, "--compress", "16", DB("z2.db"), "put", "a", v, NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("z2.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "format 5\n") == out_buf);
    HXCHECK_EQ_INT(run(NULL, "--compress", "0", DB("z2.db"), "info", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--compress", "x", DB("z2.db"), "info", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--compress", NULL), 2);
}

/* ---- flash images -------------------------------------------------------------------- */

static void sim_to_file(const flash_sim *f, const char *p)
{
    FILE *fp = fopen(p, "wb");
    HXREQUIRE(fp != NULL);
    HXREQUIRE(fwrite(f->mem, 1, (size_t)f->block_size * f->block_count, fp) ==
              (size_t)f->block_size * f->block_count);
    fclose(fp);
}

static void file_to_sim(const char *p, flash_sim *f)
{
    FILE *fp = fopen(p, "rb");
    HXREQUIRE(fp != NULL);
    HXREQUIRE(fread(f->mem, 1, (size_t)f->block_size * f->block_count, fp) ==
              (size_t)f->block_size * f->block_count);
    HXREQUIRE(fgetc(fp) == EOF);
    fclose(fp);
}

static hxq_status open_sim(flash_sim *f, hxq_storage *st, hxq_db **db)
{
    hxq_options o;
    hxq_flash ops = flash_ops(f);
    hxq_status s = hxq_storage_flash(&ops, NULL, st);
    if (s != HXQ_OK)
        return s;
    hxq_options_init(&o);
    o.storage = st;
    o.flags = HXQ_OPEN_CREATE;
    s = hxq_open(NULL, &o, db);
    if (s != HXQ_OK)
        st->close(st->ctx);
    return s;
}

/* A database written on the simulated flash, its image read, written and
 * compacted (into the other bank) through the tool, then mounted again. */
HXTEST(flash_image)
{
    flash_sim f;
    hxq_storage st;
    hxq_db *db = NULL;
    char k[16], v[16], img[1100];
    uint32_t i, bank = 9, generation = 0, n;
    snprintf(img, sizeof img, "%s", path("flash.img"));
    flash_init(&f, 512, 64);
    HXREQUIRE_EQ_INT(open_sim(&f, &st, &db), HXQ_OK);
    for (i = 0; i < 50; i++) {
        sprintf(k, "k%u", (unsigned)i);
        sprintf(v, "v%u", (unsigned)i);
        HXREQUIRE_EQ_INT(hxq_put(db, k, (uint32_t)strlen(k), v, (uint32_t)strlen(v)), HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_delete(db, "k3", 2), HXQ_OK);
#ifdef HXQ_ENABLE_DOCS
    {
        hxq_docs *d = NULL;
        HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
        for (i = 0; i < 5; i++)
            HXREQUIRE_EQ_INT(hxq_doc_insert_json(d, "c", "{\"a\":1}", 7, NULL, NULL), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "a"), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
    }
#endif
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    sim_to_file(&f, img);

    HXCHECK_EQ_INT(run(NULL, "--flash", "512", img, "info", NULL), 0);
    HXCHECK(strstr(out_buf, "flash bank 0 generation 1\n") != NULL);
#ifdef HXQ_ENABLE_DOCS
    HXCHECK(strstr(out_buf, "collection c 5\n  index a\n") != NULL);
#endif
    HXCHECK_EQ_INT(run(NULL, "--flash", "512", img, "get", "k7", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "v7\n");
    HXCHECK_EQ_INT(run(NULL, "--flash", "512", img, "get", "k3", NULL), 1);
    HXCHECK_EQ_INT(run(NULL, "--flash", "512", img, "put", "new", "x", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--flash", "512", img, "check", NULL), 0);
    HXCHECK(strstr(out_buf, "ok: ") == out_buf);
    HXCHECK_EQ_INT(run(NULL, "--readonly", "--flash", "512", img, "put", "no", "x", NULL), 1);
    HXCHECK(strstr(err_buf, "read-only") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--flash", "512", img, "compact", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--flash", "512", img, "info", NULL), 0);
    HXCHECK(strstr(out_buf, "flash bank 1 generation 2\n") != NULL);
    HXCHECK(strstr(out_buf, "checkpoint at ") != NULL); /* a compaction's */
    /* and in steps, back into the first bank */
    HXCHECK_EQ_INT(run(NULL, "--flash", "512", img, "compact", "300", NULL), 0);
    HXCHECK(strstr(out_buf, "step 1: ") == out_buf);
    HXCHECK_EQ_INT(run(NULL, "--flash", "512", img, "info", NULL), 0);
    HXCHECK(strstr(out_buf, "flash bank 0 generation 3\n") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--flash", "512", img, "compact", NULL), 0); /* and over */

    file_to_sim(img, &f); /* mounted again: the second bank, everything in it */
    HXREQUIRE_EQ_INT(open_sim(&f, &st, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_storage_flash_bank(&st, &bank, &generation), HXQ_OK);
    HXCHECK_EQ_UINT(bank, 1);
    HXCHECK_EQ_UINT(generation, 4);
    for (i = 0; i < 50; i++) {
        char got[16];
        sprintf(k, "k%u", (unsigned)i);
        sprintf(v, "v%u", (unsigned)i);
        n = 0;
        if (i == 3) {
            HXCHECK_EQ_INT(hxq_get(db, k, 2, got, sizeof got, &n), HXQ_NOT_FOUND);
            continue;
        }
        HXCHECK_EQ_INT(hxq_get(db, k, (uint32_t)strlen(k), got, sizeof got, &n), HXQ_OK);
        HXCHECK(n == strlen(v) && memcmp(got, v, n) == 0);
    }
    HXCHECK_EQ_INT(hxq_get(db, "new", 3, v, sizeof v, &n), HXQ_OK);
#ifdef HXQ_ENABLE_DOCS
    {
        hxq_docs *d = NULL;
        uint64_t count = 0;
        const char *ip = NULL;
        HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
        HXCHECK_EQ_INT(hxq_coll_info(d, "c", &count), HXQ_OK);
        HXCHECK_EQ_UINT(count, 5);
        HXCHECK_EQ_INT(hxq_index_at(d, "c", 0, &ip), HXQ_OK);
        hxq_docs_close(d);
    }
    HXCHECK_EQ_UINT(hxq_count(db), 49 + 1 + 5 + 1); /* and the collection's metadata */
#else
    HXCHECK_EQ_UINT(hxq_count(db), 49 + 1);
#endif
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_INT(f.violations, 0);
    flash_free(&f);

    /* images that are not */
    HXCHECK_EQ_INT(run(NULL, "--flash", "500", img, "info", NULL), 1);
    HXCHECK(strstr(err_buf, "whole number") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--flash", "8192", img, "info", NULL), 1); /* 4 blocks */
    HXCHECK(strstr(err_buf, "invalid") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--flash", "512", DB("no.img"), "info", NULL), 1);
    HXCHECK_EQ_INT(run(NULL, "--flash", "0", img, "info", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--flash", "5x", img, "info", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--flash", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--shared", "--flash", "512", img, "info", NULL), 2);
}

/* An erased image is an empty database: the tool makes one in it. Then
 * compactions back and forth, each erasing blocks written before. */
HXTEST(flash_image_from_erased)
{
    flash_sim f;
    hxq_storage st;
    hxq_db *db = NULL;
    char img[1100], got[8], want[16], gline[64];
    uint32_t n = 0, round;
    snprintf(img, sizeof img, "%s", path("erased.img"));
    flash_init(&f, 256, 16);
    sim_to_file(&f, img);
    HXCHECK_EQ_INT(run(NULL, "--flash", "256", img, "put", "a", "1", NULL), 0);
    for (round = 0; round < 12; round++) {
        char k[8], v[8];
        sprintf(k, "r%u", (unsigned)round);
        sprintf(v, "%u", (unsigned)round);
        HXCHECK_EQ_INT(run(NULL, "--flash", "256", img, "put", k, v, NULL), 0);
        HXCHECK_EQ_INT(run(NULL, "--flash", "256", img, "put", "a", v, NULL), 0);
        HXCHECK_EQ_INT(run(NULL, "--flash", "256", img, "compact", NULL), 0);
        HXCHECK_EQ_INT(run(NULL, "--flash", "256", img, "dump", NULL), 0);
        HXCHECK(strstr(out_buf, "{\"k\": \"r0\", \"v\": \"0\"}\n") != NULL);
    }
    HXCHECK_EQ_INT(run(NULL, "--flash", "256", img, "info", NULL), 0);
    sprintf(gline, "flash bank %u generation %u\n", 12u % 2, 13u);
    HXCHECK(strstr(out_buf, gline) != NULL);
    file_to_sim(img, &f);
    HXREQUIRE_EQ_INT(open_sim(&f, &st, &db), HXQ_OK);
    HXCHECK_EQ_INT(hxq_get(db, "a", 1, got, sizeof got, &n), HXQ_OK);
    sprintf(want, "%u", 11u);
    HXCHECK(n == strlen(want) && memcmp(got, want, n) == 0);
    HXCHECK_EQ_UINT(hxq_count(db), 13);
    hxq_close(db);
    flash_free(&f);
}

#ifndef _WIN32
#  include <sys/stat.h>
/* --readonly reads an image it may not write. */
HXTEST(flash_image_read_only_file)
{
    flash_sim f;
    char img[1100];
    snprintf(img, sizeof img, "%s", path("ro.img"));
    remove(img);
    flash_init(&f, 256, 16);
    sim_to_file(&f, img);
    flash_free(&f);
    HXCHECK_EQ_INT(run(NULL, "--flash", "256", img, "put", "a", "1", NULL), 0);
    HXREQUIRE(chmod(img, 0444) == 0);
    HXCHECK_EQ_INT(run(NULL, "--readonly", "--flash", "256", img, "get", "a", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "1\n");
    HXCHECK_EQ_INT(run(NULL, "--flash", "256", img, "put", "b", "2", NULL), 1);
    chmod(img, 0644);
}
#endif

#ifdef HXQ_ENABLE_DOCS
/* ---- documents ------------------------------------------------------------------------ */

/* A key file: 32 bytes, or hex. */
static void key_file(const char *name, const char *bytes, size_t n)
{
    FILE *f = fopen(path(name), "wb");
    HXREQUIRE(f != NULL);
    HXREQUIRE_EQ_UINT(fwrite(bytes, 1, n, f), n);
    fclose(f);
}

/* Does the file hold s anywhere? */
static int file_holds(const char *name, const char *s)
{
    static unsigned char buf[1 << 18];
    size_t n, k = strlen(s), i;
    FILE *f = fopen(path(name), "rb");
    HXREQUIRE(f != NULL);
    n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    for (i = 0; i + k <= n; i++)
        if (memcmp(buf + i, s, k) == 0)
            return 1;
    return 0;
}

HXTEST(keys_and_encryption)
{
    char ka[1100], kb[1100], kbad[1100];
    fresh("enc.db");
    fresh("enc_copy.db");
    key_file("a.key", "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\n", 65);
    key_file("b.key", "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB", 32); /* raw */
    key_file("bad.key", "0011", 4);
    snprintf(ka, sizeof ka, "%s", path("a.key"));
    snprintf(kb, sizeof kb, "%s", path("b.key"));
    snprintf(kbad, sizeof kbad, "%s", path("bad.key"));
    /* created encrypted; every command needs the key */
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, DB("enc.db"), "put", "card", "4111-SECRET", NULL), 0);
    HXCHECK(!file_holds("enc.db", "SECRET") && !file_holds("enc.db", "card"));
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, DB("enc.db"), "get", "card", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "4111-SECRET\n");
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, DB("enc.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "format 13\nencrypted yes\n") == out_buf);
    HXCHECK_EQ_INT(run(NULL, DB("enc.db"), "get", "card", NULL), 1); /* none */
    HXCHECK(strstr(err_buf, "wrong key") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--key-file", kb, DB("enc.db"), "get", "card", NULL), 1);
    HXCHECK(strstr(err_buf, "wrong key") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--readonly", "--key-file", ka, DB("enc.db"), "dump", NULL), 0);
    HXCHECK(strstr(out_buf, "4111-SECRET") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--shared", "--key-file", ka, DB("enc.db"), "keys", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "card\n");
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, DB("enc.db"), "check", NULL), 0);
    /* a backup is encrypted under the same key, a salt of its own */
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, DB("enc.db"), "backup", DB("enc_copy.db"), NULL), 0);
    HXCHECK(!file_holds("enc_copy.db", "SECRET"));
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, DB("enc_copy.db"), "get", "card", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "4111-SECRET\n");
    /* rekey, decrypt, encrypt */
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, "--new-key-file", kb, DB("enc.db"), "rekey", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, DB("enc.db"), "get", "card", NULL), 1);
    HXCHECK_EQ_INT(run(NULL, "--key-file", kb, DB("enc.db"), "get", "card", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--key-file", kb, DB("enc.db"), "decrypt", NULL), 0);
    HXCHECK(file_holds("enc.db", "SECRET"));
    HXCHECK_EQ_INT(run(NULL, DB("enc.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "encrypted no\n") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, DB("enc.db"), "get", "card", NULL), 1); /* plain */
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, DB("enc.db"), "encrypt", NULL), 0);
    HXCHECK(!file_holds("enc.db", "SECRET"));
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, DB("enc.db"), "get", "card", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "4111-SECRET\n");
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, DB("enc.db"), "encrypt", NULL), 1); /* already */
#ifdef HXQ_ENABLE_DOCS
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, DB("enc.db"), "doc-put", "people", "ann",
                       "{\"name\": \"Ann SECRET\", \"age\": 41}", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, DB("enc.db"), "index-create", "people", "age",
                       NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, DB("enc.db"), "compact", NULL), 0);
    HXCHECK(!file_holds("enc.db", "SECRET") && !file_holds("enc.db", "people"));
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, DB("enc.db"), "find", "people", "age > 40", NULL),
                   0);
    HXCHECK(strstr(out_buf, "Ann SECRET") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, DB("enc.db"), "check", NULL), 0);
#endif
    /* usage */
    HXCHECK_EQ_INT(run(NULL, DB("enc.db"), "decrypt", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, DB("enc.db"), "rekey", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--key-file", ka, "--new-key-file", kb, DB("enc.db"), "get", "card",
                       NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--key-file", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--key-file", kbad, DB("enc.db"), "get", "card", NULL), 1);
    HXCHECK(strstr(err_buf, "not a key") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--key-file", path("no-such.key"), DB("enc.db"), "info", NULL), 1);
    HXCHECK(strstr(err_buf, "cannot be read") != NULL);
}

/* A flash image, encrypted: created, read, compacted into the other bank,
 * rekeyed there. */
HXTEST(flash_image_encrypted)
{
    flash_sim f;
    char img[1100], ka[1100], kb[1100];
    snprintf(img, sizeof img, "%s", path("flash_enc.img"));
    key_file("fa.key", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 64);
    key_file("fb.key", "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", 64);
    snprintf(ka, sizeof ka, "%s", path("fa.key"));
    snprintf(kb, sizeof kb, "%s", path("fb.key"));
    flash_init(&f, 512, 64);
    sim_to_file(&f, img); /* erased */
    HXCHECK_EQ_INT(run(NULL, "--flash", "512", "--key-file", ka, img, "put", "pin", "SECRET-1234",
                       NULL), 0);
    HXCHECK(!file_holds("flash_enc.img", "SECRET"));
    HXCHECK_EQ_INT(run(NULL, "--flash", "512", img, "get", "pin", NULL), 1);
    HXCHECK_EQ_INT(run(NULL, "--flash", "512", "--key-file", ka, img, "compact", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--flash", "512", "--key-file", ka, "--new-key-file", kb, img,
                       "rekey", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--flash", "512", "--key-file", kb, img, "info", NULL), 0);
    HXCHECK(strstr(out_buf, "encrypted yes\n") != NULL);
    HXCHECK(strstr(out_buf, "flash bank 0 generation 3\n") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--flash", "512", "--key-file", kb, img, "get", "pin", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "SECRET-1234\n");
    HXCHECK(!file_holds("flash_enc.img", "SECRET"));
    flash_free(&f);
}

HXTEST(document_commands)
{
    fresh("dc.db");
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-insert", "people", "{\"name\":\"Ann\",\"age\":31}", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "1\n");
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-insert", "people", "{\"name\":\"Bo\",\"age\":25}", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "2\n");
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-put", "people", "anna", "{\"name\":\"Anna\",\"age\":40}", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-put", "people", "x:00ff", "{\"age\":7}", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-put", "people", "#77", "{\"age\":1}", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-get", "people", "#1", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"age\":31,\"name\":\"Ann\"}\n");
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-get", "people", "anna", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"age\":40,\"name\":\"Anna\"}\n");
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-get", "people", "x:00FF", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"age\":7}\n");
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-get", "people", "x:000000000000004d", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"age\":1}\n"); /* #77 */
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-get", "people", "#9", NULL), 1);
    HXCHECK(strstr(err_buf, "not found") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-get", "nobody", "#1", NULL), 1);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-get", "people", "#", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-get", "people", "#1x", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-get", "people", "#-1", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-get", "people", "#18446744073709551616", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-get", "people", "#18446744073709551615", NULL), 1);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-delete", "people", "x:0", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-put", "people", "x:zz", "{}", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-put", "people", "b", "{\"a\": tru}", NULL), 1);
    HXCHECK(strstr(err_buf, "at byte 6 of the JSON") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-insert", "people", "[1]", NULL), 1);
    HXCHECK(strstr(err_buf, "invalid") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-put", "people", "a", NULL), 2);

    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "index-create", "people", "age", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "index-create", "people", "a..b", NULL), 1);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "index-create", "tags", "t[0]", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "collections", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "people 5\n  index age\ntags 0\n  index t[0]\n");
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "\ncollection people 5\n  index age\ncollection tags 0\n  index t[0]\n") != NULL);

    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "find", "people", "age >= 31 order by age desc", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"id\": \"anna\", \"doc\": {\"age\":40,\"name\":\"Anna\"}}\n"
                            "{\"id\": 1, \"doc\": {\"age\":31,\"name\":\"Ann\"}}\n");
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "find", "people", "age < 10 order by age", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"id\": 77, \"doc\": {\"age\":1}}\n"
                            "{\"id64\": \"AP8=\", \"doc\": {\"age\":7}}\n");
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "find", "people", "age >", NULL), 1);
    HXCHECK(strstr(err_buf, "at byte 5") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "find", "people", "age = ?", NULL), 1); /* unbound */
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "find", "nobody", NULL), 1);
    HXCHECK(strstr(err_buf, "not found") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "find", "tags", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "");

    HXCHECK_EQ_INT(run(NULL, "--readonly", DB("dc.db"), "doc-delete", "people", "#2", NULL), 1);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-delete", "people", "#2", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "doc-delete", "people", "#2", NULL), 1);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "index-drop", "people", "age", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "index-drop", "people", "age", NULL), 1);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "collections", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "people 4\ntags 0\n  index t[0]\n");
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "check", NULL), 0);
    HXCHECK(strstr(out_buf, "\nok: 2 collections, 4 documents, 1 indexes\n") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "compact", NULL), 0); /* through the docs handle */
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "checkpoint at ") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("dc.db"), "export", "people", NULL), 0);
    HXCHECK(strstr(out_buf, "{\"id\": \"anna\", \"doc\": {\"age\":40,\"name\":\"Anna\"}}\n") != NULL);

    /* how ids print: numbers below 2^53 only; 8 bytes of text stay text */
    fresh("ids.db");
    HXCHECK_EQ_INT(run(NULL, DB("ids.db"), "doc-put", "c", "abcdefgh", "{}", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ids.db"), "doc-put", "c", "#9007199254740991", "{\"n\":1}", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ids.db"), "doc-put", "c", "#9007199254740992", "{\"n\":2}", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ids.db"), "doc-put", "c", "#0", "{\"n\":3}", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ids.db"), "find", "c", "order by n", NULL), 0);
    HXCHECK_EQ_STR(out_buf,
                   "{\"id\": \"abcdefgh\", \"doc\": {}}\n"
                   "{\"id\": 9007199254740991, \"doc\": {\"n\":1}}\n"
                   "{\"id\": \"\\u0000 \\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\", \"doc\": {\"n\":2}}\n"
                   "{\"id\": 0, \"doc\": {\"n\":3}}\n");
}

HXTEST(explains)
{
    fresh("ex.db");
    HXCHECK_EQ_INT(run(NULL, "--format", "12", DB("ex.db"), "doc-put", "c", "k",
                       "{\"n\":1,\"s\":\"open\"}", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "explain", "c", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "read       collection\norder      none\ndocuments  1\n");
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "index-create", "c", "n", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "index-create", "c", "n where s = \"open\"", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "explain", "c", "n > 0 order by n", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "read       index\n"
                            "index      n\n"
                            "order      index\n"
                            "ranges     1\n"
                            "covered    no\n"
                            "indexes\n"
                            "  n: used; not built now\n"
                            "  n where s = \"open\": the filter does not imply its own; not built now\n"
                            "documents  1\n");
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "explain", "c", "n > 1 and n < \"a\" select sum(n)",
                       NULL), 0);
    HXCHECK(strstr(out_buf, "rows       all\n") != NULL);
    HXCHECK(strstr(out_buf, "ranges     0\n") != NULL);
    HXCHECK(strstr(out_buf, "covered    no\n") != NULL); /* (12.0: opened with a clock) */
    fresh("ex4.db"); /* a 4.1 one: without */
    HXCHECK_EQ_INT(run(NULL, DB("ex4.db"), "index-create", "c", "n", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ex4.db"), "explain", "c", "select sum(n)", NULL), 0);
    HXCHECK(strstr(out_buf, "covered    yes\n") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--json", DB("ex4.db"), "explain", "c", "select count(*)", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"read\":\"count\",\"order\":\"none\",\"indexes\":["
                            "{\"why\":\"nothing is read\",\"built\":false,\"index\":\"n\"}],"
                            "\"documents\":0}\n");
    /* an update's search, and nothing changed by it */
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "explain", "c", "set n = 2 where n = 1", NULL), 0);
    HXCHECK(strstr(out_buf, "index      n\n") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "doc-get", "c", "k", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"n\":1,\"s\":\"open\"}\n");
    /* what is wrong */
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "explain", "c", "n = ?", NULL), 1);
    HXCHECK(strstr(err_buf, "no parameters") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "explain", "c", "n = ", NULL), 1);
    HXCHECK(strstr(err_buf, "hxql: explain: ") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "explain", "nobody", NULL), 1);
    HXCHECK(strstr(err_buf, "not found") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "explain", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--json", DB("ex.db"), "find", "c", NULL), 2);
}

HXTEST(updates)
{
    static const char *const docs[3] = { "{\"n\":1,\"t\":[\"a\"]}", "{\"n\":2}",
                                         "{\"n\":3,\"t\":\"b\"}" };
    int i;
    fresh("up.db");
    for (i = 0; i < 3; i++)
        HXCHECK_EQ_INT(run(NULL, DB("up.db"), "doc-insert", "c", docs[i], NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("up.db"), "update", "c", "set n = n * 10 where n >= 2", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "matched 2, changed 2\n");
    HXCHECK_EQ_INT(run(NULL, DB("up.db"), "update", "c", "set n = 30", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "matched 3, changed 2\n");
    HXCHECK_EQ_INT(run(NULL, DB("up.db"), "update", "c", "unset n where n = 0", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "matched 0, changed 0\n");
    /* one refuses: none changes */
    HXCHECK_EQ_INT(run(NULL, DB("up.db"), "update", "c", "push t \"x\"", NULL), 1);
    HXCHECK_EQ_STR(out_buf, "");
    HXCHECK(strstr(err_buf, "hxql: update: wrong type") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("up.db"), "find", "c", "exists(t[1])", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "");
    /* one document */
    HXCHECK_EQ_INT(run(NULL, "--id", "#1", DB("up.db"), "update", "c", "add t \"x\"", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "changed 1\n");
    HXCHECK_EQ_INT(run(NULL, "--id", "#1", DB("up.db"), "update", "c", "add t \"x\"", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "changed 0\n");
    HXCHECK_EQ_INT(run(NULL, DB("up.db"), "doc-get", "c", "#1", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"n\":30,\"t\":[\"a\",\"x\"]}\n");
    HXCHECK_EQ_INT(run(NULL, "--id", "z", DB("up.db"), "update", "c", "set n = 1", NULL), 1);
    HXCHECK(strstr(err_buf, "not found") != NULL);
    for (i = 1; i <= 2; i++) {
        HXCHECK_EQ_INT(run(NULL, "--id", "z", "--upsert", DB("up.db"), "update", "c",
                           "set n = coalesce(n, 0) + 1", NULL), 0);
        HXCHECK_EQ_STR(out_buf, "changed 1\n");
    }
    HXCHECK_EQ_INT(run(NULL, DB("up.db"), "doc-get", "c", "z", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"n\":2}\n");
    HXCHECK_EQ_INT(run(NULL, "--id", "#1", DB("up.db"), "update", "c", "pull t (@ >= \"b\")",
                       NULL), 0);
    HXCHECK_EQ_STR(out_buf, "changed 1\n");
    HXCHECK_EQ_INT(run(NULL, DB("up.db"), "find", "c", "any(t, @ >= \"a\" and @ < \"b\")", NULL),
                   0);
    HXCHECK_EQ_STR(out_buf, "{\"id\": 1, \"doc\": {\"n\":30,\"t\":[\"a\"]}}\n");
    HXCHECK_EQ_INT(run(NULL, DB("up.db"), "find", "c", "select n, t[*] as t", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"id\": 1, \"doc\": {\"n\":30,\"t\":\"a\"}}\n");
    /* an upsert makes the database, as doc-put does; an update does not */
    fresh("up2.db");
    HXCHECK_EQ_INT(run(NULL, DB("up2.db"), "update", "c", "set n = 1", NULL), 1);
    HXCHECK_EQ_INT(run(NULL, "--id", "a", "--upsert", DB("up2.db"), "update", "c", "set n = 1",
                       NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("up2.db"), "find", "c", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"id\": \"a\", \"doc\": {\"n\":1}}\n");
    /* what is wrong */
    HXCHECK_EQ_INT(run(NULL, DB("up.db"), "update", "c", "set n 1", NULL), 1);
    HXCHECK_EQ_STR(err_buf, "hxql: update: expected '=' at byte 6\n");
    HXCHECK_EQ_INT(run(NULL, DB("up.db"), "update", "c", "n = 1", NULL), 1);
    HXCHECK(strstr(err_buf, "it takes actions") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("up.db"), "update", "c", "set n = ?", NULL), 1);
    HXCHECK(strstr(err_buf, "no parameters") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("up.db"), "update", "nobody", "set n = 1", NULL), 1);
    HXCHECK(strstr(err_buf, "not found") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--id", "z", DB("up.db"), "update", "c", "set n = 9 where n = 2",
                       NULL), 1);
    HXCHECK(strstr(err_buf, "with --id no where") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("up.db"), "find", "c", "set n = 9", NULL), 1);
    HXCHECK(strstr(err_buf, "are for update") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--readonly", DB("up.db"), "update", "c", "set n = 9", NULL), 1);
    HXCHECK_EQ_INT(run(NULL, DB("up.db"), "find", "c", "n = 9", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "");
    HXCHECK_EQ_INT(run(NULL, DB("up.db"), "update", "c", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--id", "#x", DB("up.db"), "update", "c", "set n = 1", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--upsert", DB("up.db"), "update", "c", "set n = 1", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--id", "z", DB("up.db"), "find", "c", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--upsert", DB("up.db"), "find", "c", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, DB("up.db"), "check", NULL), 0);
}

/* Random documents (JSON keeps everything in them: no byte strings or
 * NaN) under every kind of id: exported, imported into a new database,
 * equal through the API, byte for byte. */
HXTEST(export_then_import, .timeout_ms = 60000)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    static char exported[1 << 20];
    uint32_t i, seed = 99;
    uint64_t c1 = 0, c2 = 0, next1 = 0, next2 = 0;
    fresh("e1.db");
    fresh("e2.db");
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(path("e1.db"), &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    for (i = 0; i < 300; i++) {
        gen gd;
        uint8_t id[12];
        uint32_t idlen = 0, j, kind = gen_rnd(&seed) % 6;
        memset(&gd, 0, sizeof gd);
        gen_doc(&gd, i * 7 + 1, i + 5, 0);
        switch (kind) {
        case 0: /* a number id */
            HXREQUIRE_EQ_INT(hxq_doc_insert(d, "c", gd.out, gd.n, NULL), HXQ_OK);
            break;
        case 1: /* text */
            idlen = (uint32_t)sprintf((char *)id, "t\"%u\\", (unsigned)i);
            break;
        case 2: /* bytes */
            idlen = 1 + gen_rnd(&seed) % 11;
            for (j = 0; j < idlen; j++)
                id[j] = (uint8_t)gen_rnd(&seed);
            break;
        case 3: /* 8 bytes, 00 then bytes: a number below 2^53, or not */
        case 4:
            idlen = 8;
            for (j = 0; j < 8; j++)
                id[j] = (uint8_t)gen_rnd(&seed);
            id[0] = 0;
            id[1] = (uint8_t)(kind == 3 ? id[1] % 0x20 : 0x1F + id[1] % 0xE0);
            break;
        default: /* past 2^53, as a number id may be */
            hxq_doc_id(((uint64_t)1 << 53) + i, id);
            idlen = 8;
            break;
        }
        if (idlen)
            HXREQUIRE_EQ_INT(hxq_doc_put(d, "c", id, idlen, gd.out, gd.n), HXQ_OK);
        free(gd.out);
    }
    HXREQUIRE_EQ_INT(hxq_doc_put_json(d, "other", "x", 1, "{\"a\":1}", 7, NULL), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_coll_info(d, "c", &c1), HXQ_OK);
    hxq_docs_close(d);
    hxq_close(db);

    HXREQUIRE_EQ_INT(run(NULL, DB("e1.db"), "export", "c", NULL), 0);
    HXREQUIRE(strlen(out_buf) < sizeof exported - 1);
    strcpy(exported, out_buf);
    HXCHECK(strstr(exported, "\"other\"") == NULL);
    HXCHECK(strstr(exported, "{\"id64\": ") != NULL);
    HXCHECK_EQ_INT(run(exported, DB("e2.db"), "import", "c", NULL), 0);
    {
        char want[64];
        sprintf(want, "imported %llu documents\n", (unsigned long long)c1);
        HXCHECK_EQ_STR(out_buf, want);
    }

    { /* the same documents, the same bytes */
        hxq_db *a = NULL, *b = NULL;
        hxq_docs *da = NULL, *dbb = NULL;
        hxq_cursor *cur = NULL;
        const void *id, *doc;
        uint32_t idlen;
        size_t len;
        uint64_t seen = 0;
        o.flags = HXQ_OPEN_READONLY;
        HXREQUIRE_EQ_INT(hxq_open(path("e1.db"), &o, &a), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_open(path("e2.db"), &o, &b), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_open(a, &da), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_open(b, &dbb), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_coll_info(dbb, "c", &c2), HXQ_OK);
        HXCHECK_EQ_UINT(c2, c1);
        HXCHECK_EQ_INT(hxq_coll_info(dbb, "other", &c2), HXQ_NOT_FOUND);
        HXREQUIRE_EQ_INT(hxq_doc_scan(da, "c", &cur), HXQ_OK);
        while (hxq_cursor_next(cur, &id, &idlen, &doc, &len) == HXQ_OK) {
            void *got = NULL;
            size_t gl = 0;
            HXCHECK_EQ_INT(hxq_doc_get(dbb, "c", id, idlen, &got, &gl), HXQ_OK);
            HXCHECK(gl == len && got && memcmp(got, doc, len) == 0);
            hxq_doc_free(dbb, got);
            seen++;
        }
        hxq_cursor_close(cur);
        HXCHECK_EQ_UINT(seen, c1);
        hxq_docs_close(da);
        hxq_docs_close(dbb);
        hxq_close(a);
        hxq_close(b);
    }
    /* a number id goes on from the same place */
    HXCHECK_EQ_INT(run(NULL, DB("e1.db"), "doc-insert", "c", "{}", NULL), 0);
    next1 = strtoull(out_buf, NULL, 10);
    HXCHECK_EQ_INT(run(NULL, DB("e2.db"), "doc-insert", "c", "{}", NULL), 0);
    next2 = strtoull(out_buf, NULL, 10);
    HXCHECK_EQ_UINT(next1, next2);
    HXCHECK(next1 > ((uint64_t)1 << 53));
}

HXTEST(import_reads_json)
{
    fresh("ij.db");
    HXCHECK_EQ_INT(run("{\"doc\": {\"n\": [1, {\"x\": \"}]\"}]}, \"id\": 5}\n"
                       "\r\n"
                       "{ \"id64\" : \"AP8=\" , \"doc\":{}}\r\n"
                       "{\"doc\": {\"auto\": true}}\n"
                       "{\"id\": \"t\\u00e9\", \"doc\": {}}\n",
                       DB("ij.db"), "import", "c", NULL),
                   0);
    HXCHECK_EQ_STR(out_buf, "imported 4 documents\n");
    HXCHECK_EQ_INT(run(NULL, DB("ij.db"), "doc-get", "c", "#5", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"n\":[1,{\"x\":\"}]\"}]}\n");
    HXCHECK_EQ_INT(run(NULL, DB("ij.db"), "doc-get", "c", "x:00ff", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ij.db"), "doc-get", "c", "#6", NULL), 0); /* inserted */
    HXCHECK_EQ_STR(out_buf, "{\"auto\":true}\n");
    HXCHECK_EQ_INT(run(NULL, DB("ij.db"), "doc-get", "c", "x:74c3a9", NULL), 0);
    HXCHECK_EQ_INT(run("", DB("ij.db"), "import", "empty", NULL), 0); /* it makes the collection */
    HXCHECK_EQ_INT(run(NULL, DB("ij.db"), "collections", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "c 4\nempty 0\n");
}

/* A bad line anywhere: nothing of the import stays. */
HXTEST(an_import_that_fails_leaves_nothing)
{
    static const char *const bad[] = {
        "{\"id\": 1}",                              /* no document */
        "{\"id\": 1, \"id\": 2, \"doc\": {}}",      /* an id twice */
        "{\"id\": 1, \"id64\": \"AA==\", \"doc\": {}}",
        "{\"id\": 1, \"doc\": {}, \"doc\": {}}",
        "{\"id\": 1, \"doc\": [1]}",                /* not an object */
        "{\"id\": 1, \"doc\": 1}",
        "{\"id\": 1, \"doc\": {\"a\":}}",           /* not JSON */
        "{\"id\": 1, \"doc\": {\"a\":1]}",
        "{\"id\": 1, \"doc\": {\"a\":\"1}}",
        "{\"id\": 1, \"doc\": {\"a\":1}",
        "{\"id\": 1, \"doc\": {}} junk",
        "{\"id\": 1, \"doc\": {}, \"x\": 1}",
        "{\"id\": -1, \"doc\": {}}",
        "{\"id\": 1.5, \"doc\": {}}",
        "{\"id\": 18446744073709551616, \"doc\": {}}",
        "{\"id64\": \"A\", \"doc\": {}}",
        "{\"id\": \"\", \"doc\": {}}",             /* an empty id: the put fails */
        "{\"id\": \"q\", \"doc\": {\"a\": 1, \"a\": 2}}",
        "[]",
    };
    size_t i;
    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char input[512];
        fresh("if.db");
        HXREQUIRE_EQ_INT(run(NULL, DB("if.db"), "doc-put", "c", "keep", "{}", NULL), 0);
        snprintf(input, sizeof input, "{\"id\": \"a\", \"doc\": {}}\n%s\n{\"id\": \"b\", \"doc\": {}}\n",
                 bad[i]);
        HXCHECK_EQ_INT(run(input, DB("if.db"), "import", "c", NULL), 1);
        HXCHECK(strstr(err_buf, "line 2") != NULL);
        if (i < 3) /* not the form, before any document is stored */
            HXCHECK(strstr(err_buf, "not {") != NULL);
        HXCHECK_EQ_INT(run(NULL, DB("if.db"), "export", "c", NULL), 0);
        HXCHECK_EQ_STR(out_buf, "{\"id\": \"keep\", \"doc\": {}}\n");
        HXCHECK_EQ_INT(run(input, DB("if.db"), "import", "new", NULL), 1);
        HXCHECK_EQ_INT(run(NULL, DB("if.db"), "collections", NULL), 0);
        HXCHECK_EQ_STR(out_buf, "c 1\n"); /* not even the collection */
    }
}

/* What find prints is what the API's query gives, in its order. */
HXTEST(find_matches_the_api)
{
    static const char *const queries[] = {
        NULL,
        "n < 30",
        "g = 3 order by n desc",
        "s >= \"t5\" order by s, n limit 7 offset 2",
        "g in [1, 2] and n > 50 order by g desc, n",
        "g = 4 or s = \"t1\"",
        "n >= 90 and g != 2",
        "order by g limit 3",
    };
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    static char want[1 << 16];
    size_t qi;
    uint32_t i;
    fresh("fq.db");
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE;
    HXREQUIRE_EQ_INT(hxq_open(path("fq.db"), &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "g"), HXQ_OK);
    for (i = 0; i < 100; i++) {
        char id[16], json[96];
        int jl;
        sprintf(id, "d%u", (unsigned)i);
        jl = sprintf(json, "{\"n\": %u, \"g\": %u, \"s\": \"t%u\"}", (unsigned)i,
                     (unsigned)(i * 5 % 7), (unsigned)(i % 13));
        HXREQUIRE_EQ_INT(hxq_doc_put_json(d, "c", id, (uint32_t)strlen(id), json, (size_t)jl, NULL),
                         HXQ_OK);
    }
    hxq_docs_close(d);
    hxq_close(db);
    for (qi = 0; qi < sizeof queries / sizeof queries[0]; qi++) {
        hxq_query *q = NULL;
        hxq_cursor *cur = NULL;
        const void *id, *doc;
        uint32_t idlen;
        size_t len, at = 0;
        int lines = 0;
        o.flags = HXQ_OPEN_READONLY;
        HXREQUIRE_EQ_INT(hxq_open(path("fq.db"), &o, &db), HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
        if (queries[qi])
            HXREQUIRE_EQ_INT(hxq_query_parse(d, queries[qi], strlen(queries[qi]), &q, NULL, NULL),
                             HXQ_OK);
        HXREQUIRE_EQ_INT(hxq_query_open(d, "c", q, &cur), HXQ_OK);
        want[0] = 0;
        while (hxq_cursor_next(cur, &id, &idlen, &doc, &len) == HXQ_OK) {
            char *json = NULL;
            size_t jl = 0;
            HXREQUIRE_EQ_INT(hxq_doc_get_json(d, "c", id, idlen, &json, &jl), HXQ_OK);
            at += (size_t)sprintf(want + at, "{\"id\": \"%.*s\", \"doc\": %s}\n", (int)idlen,
                                  (const char *)id, json);
            hxq_doc_free(d, json);
            lines++;
        }
        hxq_cursor_close(cur);
        hxq_query_free(q);
        hxq_docs_close(d);
        hxq_close(db);
        HXCHECK(lines > 0);
        if (queries[qi])
            HXCHECK_EQ_INT(run(NULL, DB("fq.db"), "find", "c", queries[qi], NULL), 0);
        else
            HXCHECK_EQ_INT(run(NULL, DB("fq.db"), "find", "c", NULL), 0);
        HXCHECK_EQ_STR(out_buf, want);
    }
}

/* The record holding `mark` in the file: a byte of its value changed and
 * its CRC made right again, so only reading the document finds it. */
static void damage_document(const char *file, const char *mark, unsigned char to)
{
    static unsigned char img[1 << 16];
    FILE *f = fopen(file, "r+b");
    size_t n, at, rec = 32, ml = strlen(mark);
    HXREQUIRE(f != NULL);
    n = fread(img, 1, sizeof img, f);
    HXREQUIRE(n < sizeof img);
    for (at = 0; at + ml <= n && memcmp(img + at, mark, ml) != 0; at++)
        ;
    HXREQUIRE(at + ml <= n);
    for (;;) { /* the record it is in */
        size_t size = 20 + hxq__get_u16(img + rec + 2) + hxq__get_u32(img + rec + 4);
        if (at < rec + size)
            break;
        rec += size;
        HXREQUIRE(rec + 20 <= n);
    }
    img[at - 1] = to; /* the text's head */
    {
        size_t kv = hxq__get_u16(img + rec + 2) + (size_t)hxq__get_u32(img + rec + 4);
        uint32_t crc = hxq__crc32c(0, img + rec, 16);
        crc = hxq__crc32c(crc, img + rec + 20, kv);
        hxq__put_u32(img + rec + 16, crc);
    }
    rewind(f);
    HXREQUIRE(fwrite(img, 1, n, f) == n);
    fclose(f);
}

HXTEST(check_documents)
{
    fresh("cdoc.db");
    HXREQUIRE_EQ_INT(run("{\"id\": 1, \"doc\": {\"a\": 3, \"b\": \"zzmark\"}}\n"
                         "{\"id\": 2, \"doc\": {\"a\": 1, \"b\": [2]}}\n"
                         "{\"id\": 3, \"doc\": {\"b\": null}}\n"
                         "{\"id\": 4, \"doc\": {\"a\": \"x\", \"b\": 1.5}}\n",
                         DB("cdoc.db"), "import", "p", NULL),
                     0);
    HXREQUIRE_EQ_INT(run(NULL, DB("cdoc.db"), "index-create", "p", "a", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("cdoc.db"), "index-create", "p", "b[0]", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("cdoc.db"), "doc-put", "q", "k", "{}", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("cdoc.db"), "put", "plain", "1", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("cdoc.db"), "check", NULL), 0);
    HXCHECK(strstr(out_buf, "\nok: 2 collections, 5 documents, 2 indexes\n") != NULL);
    /* a document that is no longer CBOR in hxql's subset (an indefinite
     * length), in a record whose CRC is right */
    damage_document(path("cdoc.db"), "zzmark", 0x7F);
    HXCHECK_EQ_INT(run(NULL, DB("cdoc.db"), "keys", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("cdoc.db"), "check", NULL), 1);
    HXCHECK(strstr(out_buf, "ok: ") == out_buf); /* every record is whole */
    HXCHECK(strstr(err_buf, "corrupt") != NULL);
}

/* A backup of documents: the copy's collections, indexes, documents and
 * queries are the source's; the copy's checkpoint carries them. */
HXTEST(backup_of_documents)
{
    static char want[1 << 13];
    fresh("bd.db");
    fresh("bdcopy.db");
    HXREQUIRE_EQ_INT(run(NULL, DB("bd.db"), "doc-put", "people", "ann", "{\"age\":31}", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("bd.db"), "doc-put", "people", "bo", "{\"age\":25}", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("bd.db"), "doc-insert", "people", "{\"age\":7}", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("bd.db"), "doc-insert", "people", "{\"age\":8}", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("bd.db"), "checkpoint", NULL), 0); /* (then it knows) */
    HXREQUIRE_EQ_INT(run(NULL, DB("bd.db"), "doc-delete", "people", "#2", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("bd.db"), "index-create", "people", "age", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("bd.db"), "index-create", "tags", "t", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("bd.db"), "doc-delete", "people", "bo", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("bd.db"), "collections", NULL), 0);
    strcpy(want, out_buf);
    HXCHECK_EQ_INT(run(NULL, DB("bd.db"), "backup", DB("bdcopy.db"), NULL), 0);
    HXCHECK(strstr(out_buf, "backed up to ") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("bdcopy.db"), "collections", NULL), 0);
    HXCHECK_EQ_STR(out_buf, want);
    HXREQUIRE_EQ_INT(run(NULL, DB("bd.db"), "find", "people", "age > 10 order by age", NULL), 0);
    strcpy(want, out_buf);
    HXCHECK_EQ_INT(run(NULL, DB("bdcopy.db"), "find", "people", "age > 10 order by age", NULL), 0);
    HXCHECK_EQ_STR(out_buf, want);
    /* the next number id goes on from the source's, which only the
     * collections in the copy's checkpoint know (#2 is gone) */
    HXCHECK_EQ_INT(run(NULL, DB("bdcopy.db"), "doc-insert", "people", "{}", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "3\n");
    HXCHECK_EQ_INT(run(NULL, DB("bdcopy.db"), "check", NULL), 0);
}
/* Expiring documents (format 8.0, milestone 47): doc-put and doc-insert
 * with --ttl and --expires; doc-get, find and export hide them by the clock;
 * collections counts them and those that expire; export writes the expiry
 * and import keeps it; an older database says to compact it first. */
/* find with an aggregate query (milestone 49): each row a JSON line. */
HXTEST(aggregate_rows)
{
    fresh("ag.db");
    HXREQUIRE_EQ_INT(run("{\"id\": 1, \"doc\": {\"s\": \"a\", \"t\": 20.5}}\n"
                         "{\"id\": 2, \"doc\": {\"s\": \"b\", \"t\": 22}}\n"
                         "{\"id\": 3, \"doc\": {\"s\": \"a\", \"t\": 19.5}}\n"
                         "{\"id\": 4, \"doc\": {\"t\": 1.0}}\n",
                         DB("ag.db"), "import", "r", NULL),
                     0);
    HXCHECK_EQ_INT(run(NULL, DB("ag.db"), "find", "r",
                       "t > 5 group by s select count(*) as n, avg(t), max(t) order by n desc",
                       NULL),
                   0);
    HXCHECK_EQ_STR(out_buf, "{\"n\":2,\"s\":\"a\",\"avg(t)\":20.0,\"max(t)\":20.5}\n"
                            "{\"n\":1,\"s\":\"b\",\"avg(t)\":22.0,\"max(t)\":22}\n");
    HXCHECK_EQ_INT(run(NULL, DB("ag.db"), "find", "r", "select sum(t), count(s)", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"sum(t)\":63,\"count(s)\":3}\n");
    HXCHECK_EQ_INT(run(NULL, DB("ag.db"), "find", "r", "group by s order by x", NULL), 1);
    HXCHECK(strstr(err_buf, "not a field of the rows") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--help", NULL), 0);
    HXCHECK(strstr(out_buf, "group by") != NULL);
    /* projections (milestone 51): each document's fields, with its id */
    HXCHECK_EQ_INT(run(NULL, DB("ag.db"), "find", "r", "t > 5 select s, t as temp order by t",
                       NULL),
                   0);
    HXCHECK_EQ_STR(out_buf, "{\"id\": 3, \"doc\": {\"s\":\"a\",\"temp\":19.5}}\n"
                            "{\"id\": 1, \"doc\": {\"s\":\"a\",\"temp\":20.5}}\n"
                            "{\"id\": 2, \"doc\": {\"s\":\"b\",\"temp\":22}}\n");
    HXCHECK_EQ_INT(run(NULL, DB("ag.db"), "find", "r", "select s order by t limit 1", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"id\": 4, \"doc\": {}}\n");
    HXCHECK_EQ_INT(run(NULL, DB("ag.db"), "find", "r",
                       "group by s select s as k, count(*) as n having n > 1", NULL),
                   0);
    HXCHECK_EQ_STR(out_buf, "{\"k\":\"a\",\"n\":2}\n");
    HXCHECK_EQ_INT(run(NULL, DB("ag.db"), "find", "r", "select s, count(*)", NULL), 1);
    HXCHECK(strstr(err_buf, "not a group path") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--help", NULL), 0);
    HXCHECK(strstr(out_buf, "select a, b.c") != NULL);
}

HXTEST(expiring_documents)
{
    static char exported[4096];
    fresh("de.db");
    fresh("de2.db");
    fresh("de3.db");
    HXCHECK_EQ_INT(run(NULL, "--now", "1000", "--ttl", "10", DB("de.db"), "doc-put", "p", "a",
                       "{\"v\": 1}", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--now", "1000", DB("de.db"), "doc-put", "p", "b", "{\"v\": 2}",
                       NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--now", "1000", "--expires", "2000", DB("de.db"), "doc-insert",
                       "p", "{\"v\": 3}", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "1\n");
    HXCHECK_EQ_INT(run(NULL, "--now", "1000", DB("de.db"), "info", NULL), 0);
    HXCHECK(strncmp(out_buf, "format 8\n", 9) == 0);
    HXCHECK_EQ_INT(run(NULL, "--now", "1009", DB("de.db"), "doc-get", "p", "a", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"v\":1}\n");
    HXCHECK_EQ_INT(run(NULL, "--now", "1010", DB("de.db"), "doc-get", "p", "a", NULL), 1);
    HXCHECK(strstr(err_buf, "not found") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--now", "1010", DB("de.db"), "find", "p", "v > 0 order by v",
                       NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"id\": \"b\", \"doc\": {\"v\":2}}\n"
                            "{\"id\": 1, \"doc\": {\"v\":3}, \"expires\": 2000}\n");
    /* counted until purged; and those that expire, among the visible */
    HXCHECK_EQ_INT(run(NULL, "--now", "1010", DB("de.db"), "collections", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "p 3\n  expiring 1\n");
    HXCHECK_EQ_INT(run(NULL, "--now", "1000", DB("de.db"), "export", "p", NULL), 0);
    HXCHECK(strstr(out_buf, "{\"id\": \"a\", \"doc\": {\"v\":1}, \"expires\": 1010}\n") != NULL);
    HXCHECK(strstr(out_buf, "{\"id\": \"b\", \"doc\": {\"v\":2}}\n") != NULL);
    strcpy(exported, out_buf);
    /* import keeps them; it needs a clock for them */
    HXCHECK_EQ_INT(run(exported, DB("de2.db"), "import", "p", NULL), 1);
    HXCHECK(strstr(err_buf, "--clock") != NULL);
    fresh("de2.db"); /* (made as 4.1 by that run, without a clock) */
    HXCHECK_EQ_INT(run(exported, "--clock", DB("de2.db"), "import", "p", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "imported 3 documents\n");
    HXCHECK_EQ_INT(run(NULL, "--now", "1000", DB("de2.db"), "export", "p", NULL), 0);
    HXCHECK_EQ_STR(out_buf, exported);
    HXCHECK_EQ_INT(run("{\"id\": 9, \"doc\": {}, \"expires\": 0}\n", "--clock", DB("de2.db"),
                       "import", "p", NULL), 1); /* (0 is no expiry: not written so) */
    { /* purge: the expired documents deleted, and the keys, each counted */
        HXCHECK_EQ_INT(run(NULL, "--now", "1000", "--ttl", "10", DB("de.db"), "put", "k", "1",
                           NULL), 0);
        HXCHECK_EQ_INT(run(NULL, "--now", "1000", DB("de.db"), "index-create", "p", "v", NULL),
                       0);
        HXCHECK_EQ_INT(run(NULL, "--now", "1009", DB("de.db"), "purge", NULL), 0);
        HXCHECK_EQ_STR(out_buf, "purged 0 keys, 0 documents\n");
        HXCHECK_EQ_INT(run(NULL, "--now", "1010", DB("de.db"), "purge", NULL), 0);
        HXCHECK_EQ_STR(out_buf, "purged 1 keys, 1 documents\n");
        HXCHECK_EQ_INT(run(NULL, "--now", "1010", DB("de.db"), "collections", NULL), 0);
        HXCHECK_EQ_STR(out_buf, "p 2\n  expiring 1\n  index v\n");
        HXCHECK_EQ_INT(run(NULL, "--now", "1010", DB("de.db"), "check", NULL), 0);
        HXCHECK_EQ_INT(run(NULL, DB("de.db"), "feed", NULL), 0);
        HXCHECK(strstr(out_buf, "\"op\": \"del\"") != NULL);
        HXCHECK_EQ_INT(run(NULL, "--now", "2000", DB("de.db"), "purge", NULL), 0);
        HXCHECK_EQ_STR(out_buf, "purged 0 keys, 1 documents\n");
        HXCHECK_EQ_INT(run(NULL, "--now", "2000", DB("de.db"), "collections", NULL), 0);
        HXCHECK_EQ_STR(out_buf, "p 1\n  index v\n");
    }
    /* an older database: not until a compaction with a clock */
    HXCHECK_EQ_INT(run(NULL, DB("de3.db"), "doc-put", "p", "a", "{}", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--ttl", "5", DB("de3.db"), "doc-put", "p", "b", "{}", NULL), 1);
    HXCHECK(strstr(err_buf, "compact it with --clock") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--clock", DB("de3.db"), "compact", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--ttl", "500", DB("de3.db"), "doc-put", "p", "b", "{}", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("de3.db"), "doc-get", "p", "b", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("de3.db"), "check", NULL), 0);
}

/* --format 12 (milestone 65): indexes on expressions, and of part of a
 * collection, in a new database and in one that compact converts. */
HXTEST(format_12_indexes)
{
    static const char docs[] = "{\"id\":\"1\",\"doc\":{\"e\":\"Ann@x\",\"on\":true,\"n\":1}}\n"
                               "{\"id\":\"2\",\"doc\":{\"e\":\"bob@x\",\"on\":false,\"n\":2}}\n"
                               "{\"id\":\"3\",\"doc\":{\"e\":\"ANN@x\",\"on\":false,\"n\":3}}\n";
    fresh("f12.db");
    HXCHECK_EQ_INT(run(NULL, "--help", NULL), 0);
    HXCHECK(strstr(out_buf, "--format N") != NULL);
    HXREQUIRE_EQ_INT(run(docs, DB("f12.db"), "import", "u", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("f12.db"), "index-create", "u", "lower(e)", NULL), 1);
    HXCHECK(strstr(err_buf, "--format 12") != NULL);
    HXREQUIRE_EQ_INT(run(NULL, "--format", "12", DB("f12.db"), "compact", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("f12.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "format 12\nencrypted no\n") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--unique", DB("f12.db"), "index-create", "u", "lower(e)", NULL), 1);
    HXCHECK(strstr(err_buf, "exists") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--unique", DB("f12.db"), "index-create", "u",
                       "lower(e) where on = true", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("f12.db"), "index-create", "u", "n % 2, n", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("f12.db"), "doc-put", "u", "4",
                       "{\"e\":\"ann@X\",\"on\":true}", NULL), 1);
    HXCHECK(strstr(err_buf, "exists") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("f12.db"), "doc-put", "u", "4",
                       "{\"e\":\"ann@X\",\"on\":false}", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("f12.db"), "find", "u",
                       "lower(e) = \"ann@x\" and on = true", NULL), 0);
    HXCHECK(strstr(out_buf, "Ann@x") != NULL && strstr(out_buf, "ANN@x") == NULL);
    HXCHECK_EQ_INT(run(NULL, DB("f12.db"), "check", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("f12.db"), "index-drop", "u", "lower(e)", NULL), 1);
    HXCHECK_EQ_INT(run(NULL, DB("f12.db"), "index-drop", "u", "lower( e ) where on=true", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, "--format", "3", DB("f12.db"), "info", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--format", "14", DB("f12.db"), "info", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--format", "11", DB("f12.db"), "info", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--format", "13", DB("f12.db"), "info", NULL), 2);
    HXCHECK_EQ_INT(run(NULL, "--format", NULL), 2);
}

/* --compound (format 9.0, milestone 53): indexes of several paths; an
 * older database refuses them until a compaction with the flag. */
HXTEST(compound_indexes)
{
    fresh("ci.db");
    HXCHECK_EQ_INT(run(NULL, "--help", NULL), 0);
    HXCHECK(strstr(out_buf, "--compound") != NULL);
    HXREQUIRE_EQ_INT(run("{\"id\": 1, \"doc\": {\"a\": 1, \"b\": \"y\"}}\n"
                         "{\"id\": 2, \"doc\": {\"a\": 2, \"b\": \"x\"}}\n"
                         "{\"id\": 3, \"doc\": {\"a\": 1, \"b\": \"x\"}}\n",
                         DB("ci.db"), "import", "p", NULL),
                     0);
    HXCHECK_EQ_INT(run(NULL, DB("ci.db"), "index-create", "p", "a, b", NULL), 1);
    HXCHECK(strstr(err_buf, "compact it with --compound first") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--compound", DB("ci.db"), "info", NULL), 0);
    HXCHECK(strncmp(out_buf, "format 4\n", 9) == 0); /* until a compaction */
    HXREQUIRE_EQ_INT(run(NULL, "--compound", DB("ci.db"), "compact", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ci.db"), "info", NULL), 0);
    HXCHECK(strncmp(out_buf, "format 10\n", 10) == 0);
    HXCHECK_EQ_INT(run(NULL, DB("ci.db"), "index-create", "p", "a,b", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ci.db"), "index-create", "p", "a, b, c, d, e", NULL), 1);
    HXCHECK_EQ_INT(run(NULL, DB("ci.db"), "collections", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "p 3\n  index a, b\n");
    HXCHECK_EQ_INT(run(NULL, DB("ci.db"), "find", "p", "a = 1 order by b", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"id\": 3, \"doc\": {\"a\":1,\"b\":\"x\"}}\n"
                            "{\"id\": 1, \"doc\": {\"a\":1,\"b\":\"y\"}}\n");
    HXCHECK_EQ_INT(run(NULL, DB("ci.db"), "find", "p", "a = 1 select max(b)", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"max(b)\":\"y\"}\n");
    HXCHECK_EQ_INT(run(NULL, DB("ci.db"), "index-drop", "p", "a,  b", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ci.db"), "collections", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "p 3\n");
    /* unique (milestone 54): declared, listed, a write refused */
    HXCHECK_EQ_INT(run(NULL, "--unique", DB("ci.db"), "index-create", "p", "a", NULL), 1);
    HXCHECK(strstr(err_buf, "exists") != NULL); /* a and a share 1 */
    HXCHECK_EQ_INT(run(NULL, "--unique", DB("ci.db"), "index-create", "p", "a, b", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("ci.db"), "collections", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "p 3\n  index a, b unique\n");
    HXCHECK_EQ_INT(run(NULL, DB("ci.db"), "doc-put", "p", "#9", "{\"a\": 1.0, \"b\": \"x\"}",
                       NULL),
                   1);
    HXCHECK(strstr(err_buf, "hxql: doc-put: exists") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("ci.db"), "doc-put", "p", "#9", "{\"a\": 1, \"b\": \"z\"}",
                       NULL),
                   0);
    HXCHECK_EQ_INT(run(NULL, DB("ci.db"), "index-drop", "p", "a, b", NULL), 0);
    /* a new database made with the flag is 10.0 at once */
    fresh("ci2.db");
    HXREQUIRE_EQ_INT(run(NULL, "--compound", DB("ci2.db"), "index-create", "p", "a, b", NULL),
                     0);
    HXCHECK_EQ_INT(run(NULL, DB("ci2.db"), "info", NULL), 0);
    HXCHECK(strncmp(out_buf, "format 10\n", 10) == 0);
}

/* Multikey indexes (milestone 56): an index of tags[*] on a 10.0
 * database, listed, used by find (each post once), refused below 10.0. */
HXTEST(multikey_indexes)
{
    static const char posts[] =
        "{\"id\": \"p1\", \"doc\": {\"author\": \"ann\", \"tags\": [\"c\", \"db\", \"c\"]}}\n"
        "{\"id\": \"p2\", \"doc\": {\"author\": \"bob\", \"tags\": [\"db\"]}}\n"
        "{\"id\": \"p3\", \"doc\": {\"author\": \"ann\", \"tags\": []}}\n"
        "{\"id\": \"p4\", \"doc\": {\"author\": \"ann\"}}\n";
    fresh("mk.db");
    fresh("mk_old.db");
    HXCHECK_EQ_INT(run(NULL, "--help", NULL), 0);
    HXCHECK(strstr(out_buf, "tags[*]: an entry per element") != NULL);
    HXREQUIRE_EQ_INT(run(posts, DB("mk_old.db"), "import", "p", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("mk_old.db"), "index-create", "p", "tags[*]", NULL), 1);
    HXCHECK(strstr(err_buf, "one of [*] (10.0)") != NULL);
    HXREQUIRE_EQ_INT(run(posts, "--compound", DB("mk.db"), "import", "p", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("mk.db"), "index-create", "p", "tags[*]", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("mk.db"), "index-create", "p", "author, tags[*]", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("mk.db"), "index-create", "p", "tags[*], author[*]", NULL), 1);
    HXCHECK_EQ_INT(run(NULL, "--unique", DB("mk.db"), "index-create", "p", "tags[*]", NULL), 1);
    HXCHECK_EQ_INT(run(NULL, DB("mk.db"), "collections", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "p 4\n  index tags[*]\n  index author, tags[*]\n");
    HXCHECK_EQ_INT(run(NULL, DB("mk.db"), "find", "p", "tags[*] in [\"c\", \"db\"]", NULL), 0);
    HXCHECK_EQ_STR(out_buf,
                   "{\"id\": \"p1\", \"doc\": {\"tags\":[\"c\",\"db\",\"c\"],\"author\":\"ann\"}}\n"
                   "{\"id\": \"p2\", \"doc\": {\"tags\":[\"db\"],\"author\":\"bob\"}}\n");
    HXCHECK_EQ_INT(run(NULL, DB("mk.db"), "find", "p",
                       "author = \"ann\" and tags[*] = \"db\" select count(*)", NULL),
                   0);
    HXCHECK_EQ_STR(out_buf, "{\"count(*)\":1}\n");
    HXCHECK_EQ_INT(run(NULL, DB("mk.db"), "check", NULL), 0);
}

/* Expressions (milestone 57): find takes them in a filter and an order;
 * the help lists them; their errors say where. */
HXTEST(expressions_in_find)
{
    fresh("ex.db");
    HXCHECK_EQ_INT(run(NULL, "--help", NULL), 0);
    HXCHECK(strstr(out_buf, "price * qty > 100") != NULL);
    HXREQUIRE_EQ_INT(run("{\"id\": 1, \"doc\": {\"price\": 30, \"qty\": 4, \"name\": \"Ann\"}}\n"
                         "{\"id\": 2, \"doc\": {\"price\": 2.5, \"qty\": 10}}\n"
                         "{\"id\": 3, \"doc\": {\"price\": 99, \"qty\": 1, \"name\": \"bob\"}}\n",
                         DB("ex.db"), "import", "o", NULL),
                     0);
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "find", "o", "price * qty > 50 order by price * qty desc",
                       NULL),
                   0);
    HXCHECK_EQ_STR(out_buf, "{\"id\": 1, \"doc\": {\"qty\":4,\"name\":\"Ann\",\"price\":30}}\n"
                            "{\"id\": 3, \"doc\": {\"qty\":1,\"name\":\"bob\",\"price\":99}}\n");
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "find", "o", "lower(name) = \"ann\" or qty / 4 = 2.5",
                       NULL),
                   0);
    HXCHECK_EQ_STR(out_buf, "{\"id\": 1, \"doc\": {\"qty\":4,\"name\":\"Ann\",\"price\":30}}\n"
                            "{\"id\": 2, \"doc\": {\"qty\":10,\"price\":2.5}}\n");
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "find", "o", "price < qty < 3", NULL), 1);
    HXCHECK(strstr(err_buf, "one comparison at a time") != NULL);
    /* in rows (milestone 58): computed items, aggregates of expressions,
     * groups by them, items over the rows */
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "find", "o",
                       "select price * qty as total order by price * qty limit 2", NULL),
                   0);
    HXCHECK_EQ_STR(out_buf, "{\"id\": 2, \"doc\": {\"total\":25}}\n"
                            "{\"id\": 3, \"doc\": {\"total\":99}}\n");
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "find", "o",
                       "group by qty * 2 select sum(price * qty) as revenue", NULL),
                   1);
    HXCHECK(strstr(err_buf, "name it with as") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("ex.db"), "find", "o",
                       "group by floor(qty / 4) as size select sum(price * qty) as revenue, "
                       "max(price) - min(price) as spread order by size",
                       NULL),
                   0);
    HXCHECK_EQ_STR(out_buf, "{\"size\":0,\"spread\":0,\"revenue\":99}\n"
                            "{\"size\":1,\"spread\":0,\"revenue\":120}\n"
                            "{\"size\":2,\"spread\":0,\"revenue\":25}\n");
}

/* --save-indexes (format 7.0): checkpoints keep the built indexes, which
 * the tool's own checkpoint builds first; info and collections say which
 * were loaded from the checkpoint, check compares each with a build from
 * the documents; a compaction keeps the indexes the open loaded, whole or
 * in steps, and its copy's checkpoint saves them. */
HXTEST(saved_indexes)
{
    fresh("si.db");
    fresh("si_plain.db");
    HXCHECK_EQ_INT(run(NULL, "--help", NULL), 0);
    HXCHECK(strstr(out_buf, "--save-indexes") != NULL);
    HXREQUIRE_EQ_INT(run("{\"id\": 1, \"doc\": {\"a\": 3, \"b\": \"x\"}}\n"
                         "{\"id\": 2, \"doc\": {\"a\": 1}}\n"
                         "{\"id\": 3, \"doc\": {\"b\": \"y\"}}\n",
                         "--save-indexes", DB("si.db"), "import", "p", NULL),
                     0);
    HXREQUIRE_EQ_INT(run(NULL, DB("si.db"), "index-create", "p", "a", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("si.db"), "index-create", "p", "b", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("si.db"), "index-create", "q", "c", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("si.db"), "info", NULL), 0);
    HXCHECK(strncmp(out_buf, "format 7\n", 9) == 0);
    HXCHECK(strstr(out_buf, "from the checkpoint") == NULL); /* none saved yet */
    HXREQUIRE_EQ_INT(run(NULL, DB("si.db"), "checkpoint", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("si.db"), "doc-put", "p", "#4", "{\"a\": 2}", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("si.db"), "collections", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "p 4\n"
                            "  index a (from the checkpoint, 4 entries)\n"
                            "  index b (from the checkpoint, 4 entries)\n"
                            "q 0\n"
                            "  index c (from the checkpoint, 0 entries)\n");
    HXCHECK_EQ_INT(run(NULL, DB("si.db"), "info", NULL), 0);
    HXCHECK(strstr(out_buf, "collection p 4\n  index a (from the checkpoint, 4 entries)\n") !=
            NULL);
    HXCHECK_EQ_INT(run(NULL, DB("si.db"), "check", NULL), 0);
    HXCHECK(strstr(out_buf, "\nok: 3 indexes from the checkpoint, each as built from the "
                            "documents\n") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("si.db"), "find", "p", "a > 1 order by a", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"id\": 4, \"doc\": {\"a\":2}}\n"
                            "{\"id\": 1, \"doc\": {\"a\":3,\"b\":\"x\"}}\n");
    /* a compaction keeps the indexes it loaded: its copy's checkpoint
     * saves them, mapped (milestone 45) */
    HXREQUIRE_EQ_INT(run(NULL, DB("si.db"), "compact", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("si.db"), "collections", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "p 4\n"
                            "  index a (from the checkpoint, 4 entries)\n"
                            "  index b (from the checkpoint, 4 entries)\n"
                            "q 0\n"
                            "  index c (from the checkpoint, 0 entries)\n");
    HXCHECK_EQ_INT(run(NULL, DB("si.db"), "check", NULL), 0);
    HXCHECK(strstr(out_buf, "\nok: 3 indexes from the checkpoint") != NULL);
    HXCHECK_EQ_INT(run(NULL, "--shared", DB("si.db"), "collections", NULL), 0);
    HXCHECK(strstr(out_buf, "  index a (from the checkpoint, 4 entries)\n") != NULL);
    /* in steps, after a write the open's indexes follow (milestone 46) */
    HXREQUIRE_EQ_INT(run(NULL, DB("si.db"), "doc-put", "p", "#5", "{\"b\": \"z\"}", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("si.db"), "compact", "64", NULL), 0);
    HXCHECK(strstr(out_buf, "step 2: ") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("si.db"), "collections", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "p 5\n"
                            "  index a (from the checkpoint, 5 entries)\n"
                            "  index b (from the checkpoint, 5 entries)\n"
                            "q 0\n"
                            "  index c (from the checkpoint, 0 entries)\n");
    HXCHECK_EQ_INT(run(NULL, DB("si.db"), "check", NULL), 0);
    HXCHECK(strstr(out_buf, "\nok: 3 indexes from the checkpoint") != NULL);
    HXCHECK_EQ_INT(run(NULL, DB("si.db"), "find", "p", "b >= \"y\" order by b", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "{\"id\": 3, \"doc\": {\"b\":\"y\"}}\n"
                            "{\"id\": 5, \"doc\": {\"b\":\"z\"}}\n");

    /* without it: format 4, nothing saved, no such line from check; a
     * compaction with it converts */
    HXREQUIRE_EQ_INT(run(NULL, DB("si_plain.db"), "doc-put", "p", "1", "{\"a\": 1}", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("si_plain.db"), "index-create", "p", "a", NULL), 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("si_plain.db"), "checkpoint", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("si_plain.db"), "collections", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "p 1\n  index a\n");
    HXCHECK_EQ_INT(run(NULL, DB("si_plain.db"), "check", NULL), 0);
    HXCHECK(strstr(out_buf, "from the checkpoint") == NULL);
    HXREQUIRE_EQ_INT(run(NULL, "--save-indexes", DB("si_plain.db"), "compact", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("si_plain.db"), "info", NULL), 0);
    HXCHECK(strncmp(out_buf, "format 7\n", 9) == 0);
    HXREQUIRE_EQ_INT(run(NULL, DB("si_plain.db"), "checkpoint", NULL), 0);
    HXCHECK_EQ_INT(run(NULL, DB("si_plain.db"), "collections", NULL), 0);
    HXCHECK_EQ_STR(out_buf, "p 1\n  index a (from the checkpoint, 1 entries)\n");
}

/* check finds a saved index that is not the documents': each of two
 * indexes saved with the other's entries (whole and in order, so the open
 * loads them), which only a build to compare with shows. */
HXTEST(check_finds_a_wrong_saved_index)
{
    hxq_options o;
    hxq_db *db = NULL;
    hxq_docs *d = NULL;
    int i;
    fresh("wsi.db");
    hxq_options_init(&o);
    o.flags = HXQ_OPEN_CREATE | HXQ_OPEN_SAVE_INDEXES;
    HXREQUIRE_EQ_INT(hxq_open(path("wsi.db"), &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    for (i = 0; i < 10; i++) {
        char id[16], j[48];
        sprintf(id, "d%d", i);
        sprintf(j, "{\"n\":%d,\"s\":\"%c\"}", i % 4, (char)('a' + i % 3));
        HXREQUIRE_EQ_INT(hxq_doc_put_json(d, "c", id, (uint32_t)strlen(id), j, strlen(j), NULL),
                         HXQ_OK);
    }
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "n"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_create(d, "c", "s"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_index_build(d, "c"), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK); /* right */
    HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_INT(run(NULL, DB("wsi.db"), "check", NULL), 0);
    HXCHECK(strstr(out_buf, "\nok: 2 indexes from the checkpoint") != NULL);

    o.flags = 0;
    HXREQUIRE_EQ_INT(hxq_open(path("wsi.db"), &o, &db), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_docs_open(db, &d), HXQ_OK);
    {
        hxq__dix *t = d->c[0].ix[0].ix;
        HXREQUIRE(t != NULL && d->c[0].ix[1].ix != NULL);
        d->c[0].ix[0].ix = d->c[0].ix[1].ix;
        d->c[0].ix[1].ix = t;
    }
    HXREQUIRE_EQ_INT(hxq_checkpoint(db), HXQ_OK); /* wrong */
    HXREQUIRE_EQ_INT(hxq_docs_close(d), HXQ_OK);
    HXREQUIRE_EQ_INT(hxq_close(db), HXQ_OK);
    HXCHECK_EQ_INT(run(NULL, DB("wsi.db"), "check", NULL), 1);
    HXCHECK(strstr(out_buf, "ok: 2 indexes") == NULL);
    HXCHECK_EQ_STR(err_buf, "hxql: check: collection c, index n: the checkpoint's saved "
                            "entries are not the documents'\n");
}
#endif /* HXQ_ENABLE_DOCS */

HXTESTS_MAIN()
