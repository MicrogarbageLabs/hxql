/*
 * hxql.c (tools) - the hxql command-line tool, on hxql's public API only.
 *
 *     hxql [--readonly | --shared | --flash BLOCK] [--reverse] DATABASE COMMAND [ARGUMENTS]
 *
 * Commands: info, check, get KEY, put KEY VALUE, delete KEY,
 * keys [PREFIX], range FROM TO, dump, load, compact, checkpoint, sync,
 * backup FILE, encrypt, decrypt, rekey; and,
 * built with documents (HXQ_ENABLE_DOCS), collections, find COLL [QUERY],
 * doc-get COLL ID, doc-put COLL ID JSON, doc-insert COLL JSON,
 * doc-delete COLL ID, update COLL TEXT, index-create COLL PATHS, index-drop COLL PATHS,
 * export COLL, import COLL.
 *
 * Keys and values are given as text, or as x: and hex digits; document
 * ids the same, or #N for a number id. Output escapes bytes that are not
 * printable ASCII as \xHH (a backslash as \\). dump and load use JSON
 * lines: {"k": ..., "v": ...}, with "k64" / "v64" (base64) for bytes that
 * are not UTF-8. Keys that start with byte 00 (documents) are left out of
 * keys, range and dump, which go in key order (on the ordered index:
 * hxql.h). find, export and import use {"id": ..., "doc": {...}}:
 * the id a number for a number id (8 bytes, below 2^53), else text, or
 * "id64" (base64).
 *
 * --flash BLOCK: DATABASE is a raw flash image (a file of erase blocks of
 * BLOCK bytes), mounted with hxq_storage_flash; compact writes its other
 * bank.
 *
 * --key-file FILE: the database is encrypted under the key in FILE (32
 * bytes, or 64 hex digits); encrypt compacts a database that is not into
 * one under that key, decrypt one that is into one that is not, rekey one
 * under it into one under --new-key-file's (randomness from
 * hxq_random_os).
 *
 * Exit status: 0 success, 1 an hxql error (printed), 2 a usage error.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxql_tool.h"
#include "hxql.h"

#ifdef HXQ_ENABLE_DOCS
#  include "hxq_doc.h"
#endif

#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef HXQ_ENABLE_DOCS
#  define USAGE_DOCS                                                                   \
    "  collections           collections, their documents and indexes\n"              \
    "  find COLL [QUERY]     documents matching a query, as JSON lines (an aggregate\n"  \
    "                        query's rows: group by ... select count(*), avg(x) ...;\n" \
    "                        select a, b.c: only those fields of each;\n"             \
    "                        tags[*] = \"x\": any element of an array;\n"            \
    "                        any(items, sku = \"x\" and qty > 2): one element, all of\n" \
    "                        it; any(tags, @ > 3): @ is the element;\n"               \
    "                        group by tags[*], sum(items[*].p * items[*].q): a line\n" \
    "                        per element; each(items, p > 3): of those alone;\n"      \
    "                        price * qty > 100, end > start, order by a - b:\n"      \
    "                        + - * / %, abs floor ceil round trunc length lower\n"   \
    "                        upper coalesce)\n"                                       \
    "  doc-get COLL ID       print a document as JSON\n"                              \
    "  doc-put COLL ID JSON  store a document\n"                                      \
    "  doc-insert COLL JSON  store a document under the next number id\n"            \
    "  doc-delete COLL ID    delete a document\n"                                     \
    "  update COLL TEXT      change every document matched, all or none:\n"          \
    "                        set n = n + 1, unset x, push tags \"a\" where n > 3\n" \
    "                        order by n limit 10 (also add, a push unless there, and\n" \
    "                        pull, by value or pull t (@ > 3)); with --id ID, the actions alone, on that document\n" \
    "  explain COLL [QUERY]  the plan of a find or update: what it reads, the index,\n" \
    "                        and why each index is used or not (--json: as JSON)\n" \
    "  index-create COLL PATHS | index-drop COLL PATHS\n"                             \
    "                        PATHS: a path, or several (\"a, b\": --compound)\n"     \
    "                        (a path tags[*]: an entry per element, --compound)\n"  \
    "                        or expressions (\"lower(email)\"), and then maybe a filter:\n" \
    "                        only its documents (\"t where open = true\"): --format 12\n" \
    "                        (--unique: no two documents with one value there)\n"  \
    "  export COLL           a collection's documents as JSON lines\n"                \
    "  import COLL           JSON lines from standard input, in one transaction\n"    \
    "ids: text, x:HEX, or #N for a number id\n"                                       \
    "--json: explain prints the plan as a JSON object\n" \
    "--id ID: update changes that document; --upsert: made first if it is absent\n"
#else
#  define USAGE_DOCS ""
#endif

#define USAGE_HEAD                                                                         \
    "usage: hxql [--readonly | --shared | --flash BLOCK] [--reverse] [--compress MIN]\n"   \
    "            [--clock] [--now T] [--expires T | --ttl N] [--ns NAME]\n"            \
    "            [--save-indexes] [--compound] [--unique] [--id ID [--upsert]] [--json]\n"                   \
    "            [--format N]\n"                                                          \
    "            [--key-file FILE] [--new-key-file FILE]\n"                             \
    "            DATABASE COMMAND [ARGS]\n"                                               \
    "commands:\n"                                                                      \
    "  info                  format, keys, sizes, checkpoint (and indexes it saved)\n" \
    "  check                 read and check every record and value\n"                 \
    "  get KEY               print a value\n"                                         \
    "  put KEY VALUE         set a value (creates the database)\n"                    \
    "  delete KEY            delete a key\n"                                          \
    "  keys [PREFIX]         list keys, in key order\n"                                \
    "  range FROM TO         keys from FROM up to TO (\"\": unbounded)\n"               \
    "  dump                  every key and value as JSON lines, in key order\n"       \
    "  load                  JSON lines from standard input, in one transaction\n"    \
    "  compact [STEP]        compact (in steps of STEP bytes, showing progress)\n"     \
    "  checkpoint | sync\n"                                                          \
    "  purge                 delete every key (and document) that has expired\n"       \
    "  backup FILE           a compacted copy into a new file (a replica)\n"        \
    "  feed [POS]            committed, synced changes since POS (EPOCH:OFFSET)\n"     \
    "  apply                 a feed from standard input, into this replica\n"         \
    "  replica-pos           where this replica's feed resumes\n"                     \
    "  namespaces            the namespaces, with their counts\n"                     \
    "  encrypt | decrypt     compact into a copy encrypted under --key-file's key,\n" \
    "                        or not encrypted (format 13.0: ChaCha20-Poly1305)\n"    \
    "  rekey                 compact into a copy under --new-key-file's key\n"

#define USAGE_TAIL                                                                     \
    "keys and values: text, or x:HEX\n"                                                \
    "--flash BLOCK: DATABASE is a raw flash image of BLOCK-byte erase blocks\n"   \
    "--reverse: keys, range and dump go backwards\n"                                 \
    "--compress MIN: store values from MIN bytes on compressed (format 5.0: a new\n"   \
    "  database is created so, and compact converts one, or back without it)\n"      \
    "--clock: keys and documents may expire, by the time in seconds since 1970\n" \
    "  (format 8.0: a new database is created so, and compact converts one; a\n" \
    "  6.0 or 8.0 one has it anyway)\n" \
    "--now T: the clock says T (implies --clock)\n"                                   \
    "--expires T, --ttl N: put's key (doc-put's, doc-insert's document) expires\n"   \
    "  at T, or N seconds from now (implies --clock); dump and export write each\n"    \
    "  expiry, and load and import keep it\n"                                          \
    "--ns NAME: get, put, delete, keys, range, dump and load work in namespace NAME\n" \
    "--save-indexes: checkpoints keep the documents' built indexes (format 7.0: a\n"  \
    "  new database is created so, and compact converts one; a 7.0 one has it anyway)\n" \
    "--compound: indexes may have several paths, be unique, or have a path with\n"  \
    "  [*] (format 10.0: a new database is created so, and compact converts one;\n" \
    "  a 10.0 one has it anyway; a 9.0 one has all but [*])\n"                    \
    "--unique: index-create declares a unique index (9.0)\n"                        \
    "--format N: a new database is created as format N at least, and compact\n"      \
    "  converts one to it (12: indexes on expressions, and of part of a collection)\n" \
    "--key-file FILE: the database's key (32 bytes, or 64 hex digits); a new\n"   \
    "  database is created encrypted (format 13.0); a wrong key is an error\n"     \
    "--new-key-file FILE: rekey's new key\n"

typedef struct image
{
    FILE *f;
    uint32_t block;
} image;

typedef struct cli
{
    FILE *in, *out, *err;
    const char *path, *cmd;
    int readonly, shared, reverse;
    uint32_t compress_min; /* --compress MIN */
    int clock;             /* --clock (or implied): the handle has a clock */
    int fixed;             /* --now: the clock says `now` */
    uint64_t now;
    int expiry;            /* --expires (1) or --ttl (2): put's expiry */
    uint64_t exp_arg;
    const char *ns;        /* --ns NAME */
    int save_ix;           /* --save-indexes */
    int compound;          /* --compound */
    uint32_t format;       /* --format N */
    int unique;            /* --unique */
    const char *id;        /* --id ID: update's document */
    int upsert;            /* --upsert */
    int json;              /* --json: explain's */
    int has_key, has_new;  /* --key-file, --new-key-file */
    hxq_crypto key, new_key;
    hxq_ns *nsh;           /* its handle */
    hxq_db *db;
    image img;      /* --flash: the image (img.block 0: none) */
    hxq_storage st; /* --flash: a copy of the flash storage the handle uses */
#ifdef HXQ_ENABLE_DOCS
    hxq_docs *docs;
#endif
} cli;

static int fail(cli *c, const char *what, hxq_status s)
{
    fprintf(c->err, "hxql: %s: %s\n", what, hxq_status_str(s));
    return 1;
}

static int usage(cli *c, const char *why)
{
    if (why)
        fprintf(c->err, "hxql: %s\n", why);
    fputs(USAGE_HEAD, c->err);
    fputs(USAGE_DOCS, c->err);
    fputs(USAGE_TAIL, c->err);
    return 2;
}

/* ---- bytes on the command line and on output --------------------------------- */

typedef struct bytes
{
    unsigned char *p;
    size_t n;
} bytes;

static int hexval(int ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    if (ch >= 'a' && ch <= 'f')
        return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F')
        return ch - 'A' + 10;
    return -1;
}

/* Decimal digits [0, n) of s as a u64. 0, or -1. */
static int parse_u64(const char *s, size_t n, uint64_t *v)
{
    size_t i;
    *v = 0;
    if (n == 0 || n > 20)
        return -1;
    for (i = 0; i < n; i++) {
        unsigned d;
        if (s[i] < '0' || s[i] > '9')
            return -1;
        d = (unsigned)(s[i] - '0');
        if (*v > (UINT64_MAX - d) / 10)
            return -1;
        *v = *v * 10 + d;
    }
    return 0;
}

static int parse_number(const char *s, uint64_t *v)
{
    return parse_u64(s, strlen(s), v);
}

/* An argument's bytes: as given, or x: then hex digits. 0, or -1 for bad
 * hex (b->p is malloc'd, or NULL for none). */
static int arg_bytes(const char *a, bytes *b)
{
    size_t i, n;
    b->p = NULL;
    b->n = 0;
    if (strncmp(a, "x:", 2) != 0) {
        n = strlen(a);
        b->p = (unsigned char *)malloc(n + 1);
        if (!b->p)
            return -1;
        memcpy(b->p, a, n);
        b->n = n;
        return 0;
    }
    a += 2;
    n = strlen(a);
    if (n % 2)
        return -1;
    b->p = (unsigned char *)malloc(n / 2 + 1);
    if (!b->p)
        return -1;
    for (i = 0; i < n / 2; i++) {
        int hi = hexval(a[2 * i]), lo = hexval(a[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            free(b->p);
            b->p = NULL;
            return -1;
        }
        b->p[i] = (unsigned char)(hi << 4 | lo);
    }
    b->n = n / 2;
    return 0;
}

static void put_escaped(FILE *f, const void *p, size_t n)
{
    const unsigned char *b = (const unsigned char *)p;
    size_t i;
    for (i = 0; i < n; i++) {
        if (b[i] == '\\')
            fputs("\\\\", f);
        else if (b[i] >= 0x20 && b[i] < 0x7F)
            fputc(b[i], f);
        else
            fprintf(f, "\\x%02x", b[i]);
    }
}

/* ---- JSON lines ------------------------------------------------------------------ */

/* Valid UTF-8 (no overlongs, surrogates, or past U+10FFFF)? */
static int utf8_ok(const unsigned char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        unsigned c = s[i], need, cp, k;
        if (c < 0x80) {
            i++;
            continue;
        }
        if (c >= 0xC2 && c <= 0xDF)
            need = 1, cp = c & 0x1F;
        else if (c >= 0xE0 && c <= 0xEF)
            need = 2, cp = c & 0x0F;
        else if (c >= 0xF0 && c <= 0xF4)
            need = 3, cp = c & 0x07;
        else
            return 0;
        if (n - i - 1 < need)
            return 0;
        for (k = 1; k <= need; k++) {
            if ((s[i + k] & 0xC0) != 0x80)
                return 0;
            cp = cp << 6 | (s[i + k] & 0x3F);
        }
        if ((need == 2 && cp < 0x800) || (need == 3 && cp < 0x10000) ||
            (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF)
            return 0;
        i += need + 1;
    }
    return 1;
}

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void put_json_string(FILE *f, const unsigned char *s, size_t n)
{
    size_t i;
    fputc('"', f);
    for (i = 0; i < n; i++) {
        unsigned char ch = s[i];
        if (ch == '"' || ch == '\\')
            fprintf(f, "\\%c", ch);
        else if (ch < 0x20 || ch == 0x7F)
            fprintf(f, "\\u%04x", ch);
        else
            fputc(ch, f);
    }
    fputc('"', f);
}

static void put_base64(FILE *f, const unsigned char *s, size_t n)
{
    size_t i;
    fputc('"', f);
    for (i = 0; i + 2 < n; i += 3) {
        unsigned v = (unsigned)s[i] << 16 | (unsigned)s[i + 1] << 8 | s[i + 2];
        fprintf(f, "%c%c%c%c", b64[v >> 18], b64[v >> 12 & 63], b64[v >> 6 & 63],
                b64[v & 63]);
    }
    if (n - i == 1) {
        unsigned v = (unsigned)s[i] << 16;
        fprintf(f, "%c%c==", b64[v >> 18], b64[v >> 12 & 63]);
    } else if (n - i == 2) {
        unsigned v = (unsigned)s[i] << 16 | (unsigned)s[i + 1] << 8;
        fprintf(f, "%c%c%c=", b64[v >> 18], b64[v >> 12 & 63], b64[v >> 6 & 63]);
    }
    fputc('"', f);
}

/* "k": "text" or "k64": "base64" */
static void put_field(FILE *f, const char *name, const unsigned char *s, size_t n)
{
    if (utf8_ok(s, n)) {
        fprintf(f, "\"%s\": ", name);
        put_json_string(f, s, n);
    } else {
        fprintf(f, "\"%s64\": ", name);
        put_base64(f, s, n);
    }
}

/* A line of input, without its newline, in *line (grown as needed). 1, or
 * 0 at the end of input; -1 out of memory. */
static int read_line(FILE *in, char **line, size_t *cap, size_t *len)
{
    size_t n = 0;
    int ch;
    while ((ch = fgetc(in)) != EOF && ch != '\n') {
        if (n + 1 >= *cap) {
            size_t nc = *cap ? *cap * 2 : 256;
            char *p = (char *)realloc(*line, nc);
            if (!p)
                return -1;
            *line = p;
            *cap = nc;
        }
        (*line)[n++] = (char)ch;
    }
    if (ch == EOF && n == 0)
        return 0;
    if (n && (*line)[n - 1] == '\r')
        n--;
    *len = n;
    return 1;
}

typedef struct jp
{
    const char *s;
    size_t n, i;
} jp;

static void ws(jp *p)
{
    while (p->i < p->n && (p->s[p->i] == ' ' || p->s[p->i] == '\t'))
        p->i++;
}

static int lit(jp *p, char ch)
{
    ws(p);
    if (p->i < p->n && p->s[p->i] == ch) {
        p->i++;
        return 1;
    }
    return 0;
}

static void put_utf8(bytes *b, unsigned long cp)
{
    if (cp < 0x80) {
        b->p[b->n++] = (unsigned char)cp;
    } else if (cp < 0x800) {
        b->p[b->n++] = (unsigned char)(0xC0 | cp >> 6);
        b->p[b->n++] = (unsigned char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        b->p[b->n++] = (unsigned char)(0xE0 | cp >> 12);
        b->p[b->n++] = (unsigned char)(0x80 | (cp >> 6 & 0x3F));
        b->p[b->n++] = (unsigned char)(0x80 | (cp & 0x3F));
    } else {
        b->p[b->n++] = (unsigned char)(0xF0 | cp >> 18);
        b->p[b->n++] = (unsigned char)(0x80 | (cp >> 12 & 0x3F));
        b->p[b->n++] = (unsigned char)(0x80 | (cp >> 6 & 0x3F));
        b->p[b->n++] = (unsigned char)(0x80 | (cp & 0x3F));
    }
}

static int hex4(jp *p, unsigned long *v)
{
    int k;
    *v = 0;
    if (p->n - p->i < 4)
        return -1;
    for (k = 0; k < 4; k++) {
        int h = hexval(p->s[p->i++]);
        if (h < 0)
            return -1;
        *v = *v << 4 | (unsigned)h;
    }
    return 0;
}

/* A JSON string's bytes into *b (malloc'd). 0, or -1. */
static int json_string(jp *p, bytes *b)
{
    ws(p);
    b->p = NULL;
    b->n = 0;
    if (p->i >= p->n || p->s[p->i] != '"')
        return -1;
    p->i++;
    b->p = (unsigned char *)malloc(p->n - p->i + 4); /* never longer */
    if (!b->p)
        return -1;
    while (p->i < p->n && p->s[p->i] != '"') {
        unsigned char ch = (unsigned char)p->s[p->i++];
        unsigned long cp, lo;
        if (ch < 0x20)
            return -1;
        if (ch != '\\') {
            b->p[b->n++] = ch;
            continue;
        }
        if (p->i >= p->n)
            return -1;
        switch (p->s[p->i++]) {
        case '"': b->p[b->n++] = '"'; break;
        case '\\': b->p[b->n++] = '\\'; break;
        case '/': b->p[b->n++] = '/'; break;
        case 'b': b->p[b->n++] = '\b'; break;
        case 'f': b->p[b->n++] = '\f'; break;
        case 'n': b->p[b->n++] = '\n'; break;
        case 'r': b->p[b->n++] = '\r'; break;
        case 't': b->p[b->n++] = '\t'; break;
        case 'u':
            if (hex4(p, &cp) != 0)
                return -1;
            if (cp >= 0xD800 && cp <= 0xDBFF) { /* a surrogate pair */
                if (p->n - p->i < 2 || p->s[p->i] != '\\' || p->s[p->i + 1] != 'u')
                    return -1;
                p->i += 2;
                if (hex4(p, &lo) != 0 || lo < 0xDC00 || lo > 0xDFFF)
                    return -1;
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                return -1;
            }
            put_utf8(b, cp);
            break;
        default:
            return -1;
        }
    }
    if (p->i >= p->n)
        return -1;
    p->i++;
    return 0;
}

static int b64val(int ch)
{
    const char *at = ch ? strchr(b64, ch) : NULL;
    return at ? (int)(at - b64) : -1;
}

/* The base64 text in b decoded in place. 0, or -1. */
static int unbase64(bytes *b)
{
    size_t i, o = 0;
    if (b->n % 4)
        return -1;
    for (i = 0; i < b->n; i += 4) {
        int a = b64val(b->p[i]), c = b64val(b->p[i + 1]);
        int d = b->p[i + 2] == '=' ? 0 : b64val(b->p[i + 2]);
        int e = b->p[i + 3] == '=' ? 0 : b64val(b->p[i + 3]);
        int pad = (b->p[i + 2] == '=') + (b->p[i + 3] == '=');
        unsigned v;
        if (a < 0 || c < 0 || d < 0 || e < 0 || (pad && i + 4 != b->n) ||
            (b->p[i + 2] == '=' && b->p[i + 3] != '='))
            return -1;
        v = (unsigned)a << 18 | (unsigned)c << 12 | (unsigned)d << 6 | (unsigned)e;
        b->p[o++] = (unsigned char)(v >> 16);
        if (pad < 2)
            b->p[o++] = (unsigned char)(v >> 8);
        if (pad < 1)
            b->p[o++] = (unsigned char)v;
    }
    b->n = o;
    return 0;
}

/* {"k": ..., "v": ...} (or k64, v64, in either order). 0, or -1. */
/* A JSON number, a whole one from 1 up to 2^64-1. 0, or -1. */
static int json_u64(jp *p, uint64_t *out)
{
    uint64_t v = 0;
    size_t start;
    ws(p);
    start = p->i;
    while (p->i < p->n && p->s[p->i] >= '0' && p->s[p->i] <= '9') {
        unsigned d = (unsigned)(p->s[p->i] - '0');
        if (v > (UINT64_MAX - d) / 10)
            return -1;
        v = v * 10 + d;
        p->i++;
    }
    if (p->i == start || v == 0 || (p->s[start] == '0' && p->i - start > 1))
        return -1;
    *out = v;
    return 0;
}

static int parse_kv(const char *line, size_t n, bytes *k, bytes *v, uint64_t *exp)
{
    jp p;
    int have_k = 0, have_v = 0, have_e = 0;
    *exp = 0;
    p.s = line;
    p.n = n;
    p.i = 0;
    k->p = v->p = NULL;
    k->n = v->n = 0;
    if (!lit(&p, '{'))
        return -1;
    do {
        bytes name, val;
        int is64, which;
        val.p = NULL;
        val.n = 0;
        if (json_string(&p, &name) != 0) {
            free(name.p);
            return -1;
        }
        if (name.n == 7 && memcmp(name.p, "expires", 7) == 0) { /* an expiry */
            free(name.p);
            if (have_e || !lit(&p, ':') || json_u64(&p, exp) != 0)
                return -1;
            have_e = 1;
            continue;
        }
        which = name.n >= 1 && name.n <= 3 && (name.p[0] == 'k' || name.p[0] == 'v') &&
                        (name.n == 1 || (name.n == 3 && name.p[1] == '6' && name.p[2] == '4'))
                    ? name.p[0]
                    : 0;
        is64 = name.n == 3;
        free(name.p);
        if (!which || !lit(&p, ':') || json_string(&p, &val) != 0 ||
            (is64 && unbase64(&val) != 0) || (which == 'k' ? have_k : have_v)) {
            free(val.p);
            return -1;
        }
        if (which == 'k') {
            *k = val;
            have_k = 1;
        } else {
            *v = val;
            have_v = 1;
        }
    } while (lit(&p, ','));
    if (!lit(&p, '}') || !have_k || !have_v)
        return -1;
    ws(&p);
    return p.i == p.n ? 0 : -1;
}

/* ---- a flash image: an hxq_flash over a file ------------------------------------ */

static int img_seek(FILE *f, uint64_t addr)
{
    if (addr > 0x7FFFFFFFu)
        return -1;
    return fseek(f, (long)addr, SEEK_SET);
}

static int img_read(void *ctx, uint64_t addr, void *buf, size_t n)
{
    image *im = (image *)ctx;
    if (img_seek(im->f, addr) != 0)
        return -1;
    return fread(buf, 1, n, im->f) == n ? 0 : -1;
}

/* As NOR flash does: a program only clears bits. */
static int img_program(void *ctx, uint64_t addr, const void *buf, size_t n)
{
    image *im = (image *)ctx;
    const unsigned char *b = (const unsigned char *)buf;
    unsigned char tmp[512];
    while (n) {
        size_t k = n < sizeof tmp ? n : sizeof tmp, i;
        if (img_read(im, addr, tmp, k) != 0)
            return -1;
        for (i = 0; i < k; i++)
            tmp[i] &= b[i];
        if (img_seek(im->f, addr) != 0 || fwrite(tmp, 1, k, im->f) != k)
            return -1;
        addr += k;
        b += k;
        n -= k;
    }
    return 0;
}

static int img_erase(void *ctx, uint32_t block)
{
    image *im = (image *)ctx;
    unsigned char ff[512];
    uint32_t left = im->block;
    memset(ff, 0xFF, sizeof ff);
    if (img_seek(im->f, (uint64_t)block * im->block) != 0)
        return -1;
    while (left) {
        size_t k = left < sizeof ff ? left : sizeof ff;
        if (fwrite(ff, 1, k, im->f) != k)
            return -1;
        left -= (uint32_t)k;
    }
    return 0;
}

/* Open the image and mount it into c->st. 0, or the exit status. */
static int open_image(cli *c, int readonly)
{
    hxq_flash fl;
    long size;
    hxq_status s;
    c->img.f = fopen(c->path, readonly ? "rb" : "r+b");
    if (!c->img.f)
        return fail(c, c->path, HXQ_NOT_FOUND);
    if (fseek(c->img.f, 0, SEEK_END) != 0 || (size = ftell(c->img.f)) < 0) {
        fclose(c->img.f);
        return fail(c, c->path, HXQ_E_IO);
    }
    if (size == 0 || (unsigned long)size % c->img.block != 0) {
        fprintf(c->err, "hxql: %s: not a whole number of %lu-byte blocks\n", c->path,
                (unsigned long)c->img.block);
        fclose(c->img.f);
        return 1;
    }
    memset(&fl, 0, sizeof fl);
    fl.read = img_read;
    fl.program = img_program;
    fl.erase = img_erase;
    fl.block_size = c->img.block;
    fl.block_count = (uint32_t)((unsigned long)size / c->img.block);
    fl.ctx = &c->img;
    s = hxq_storage_flash(&fl, NULL, &c->st);
    if (s != HXQ_OK) {
        fclose(c->img.f);
        return fail(c, c->path, s);
    }
    return 0;
}

/* ---- commands ------------------------------------------------------------------- */

/* The handle's clock: seconds since 1970, or --now. */
static uint64_t tool_clock(void *ctx)
{
    const cli *c = (const cli *)ctx;
    time_t t;
    if (c->fixed)
        return c->now;
    t = time(NULL);
    return t < 0 ? 0 : (uint64_t)t;
}

/* Open the database. 0, or the exit status. A 6.0 or 8.0 database (keys
 * may expire) is opened again with the clock, which hides expired keys. */
static int open_db(cli *c, uint32_t flags)
{
    hxq_options o;
    hxq_status s;
    int r;
    hxq_options_init(&o);
    o.flags = flags;
    if (c->clock) {
        o.clock = tool_clock;
        o.clock_ctx = c;
    }
    if (c->shared)
        o.flags = HXQ_OPEN_SHARED;
    else if (c->readonly)
        o.flags = HXQ_OPEN_READONLY | (flags & HXQ_OPEN_CHECK_ALL);
    o.compress_min = c->compress_min;
    if (c->save_ix && !(o.flags & (HXQ_OPEN_READONLY | HXQ_OPEN_SHARED)))
        o.flags |= HXQ_OPEN_SAVE_INDEXES;
    o.format = c->format;
    if (c->compound && !(o.flags & (HXQ_OPEN_READONLY | HXQ_OPEN_SHARED)))
        o.flags |= HXQ_OPEN_COMPOUND_INDEXES;
    if (c->has_key && strcmp(c->cmd, "encrypt") != 0) /* (encrypt's is the copy's) */
        o.crypto = &c->key;
    if (!c->img.block)
        s = hxq_open(c->path, &o, &c->db);
    else {
        r = open_image(c, (o.flags & HXQ_OPEN_READONLY) != 0);
        if (r)
            return r;
        o.storage = &c->st;
        s = hxq_open(NULL, &o, &c->db);
        if (s != HXQ_OK) { /* the storage is still ours */
            c->st.close(c->st.ctx);
            fclose(c->img.f);
        }
    }
    if (s == HXQ_OK && !c->clock) {
        hxq_stats st;
        if (hxq_get_stats(c->db, &st) == HXQ_OK && st.format_major >= 6) {
            hxq_close(c->db);
            c->db = NULL;
            if (c->img.f)
                fclose(c->img.f);
            c->img.f = NULL;
            c->clock = 1;
            return open_db(c, flags & ~(uint32_t)HXQ_OPEN_CREATE);
        }
    }
    return s == HXQ_OK ? 0 : fail(c, c->path, s);
}

/* hxq_compact_to through the docs handle when there is one. */
static hxq_status compact_to(cli *c, const hxq_storage *dst)
{
#ifdef HXQ_ENABLE_DOCS
    if (c->docs)
        return hxq_docs_compact_to(c->docs, dst);
#endif
    return hxq_compact_to(c->db, dst);
}

/* compact STEP: in steps of STEP bytes, the progress after each. */
static int compact_steps(cli *c, uint64_t budget)
{
    hxq_storage next;
    hxq_stats st;
    hxq_status s;
    int done = 0, own = c->img.block != 0;
    long steps = 0;
    if (own) { /* into the flash image's other bank */
        s = hxq_storage_flash_other(&c->st, &next);
        if (s != HXQ_OK)
            return fail(c, "compact", s);
    }
#ifdef HXQ_ENABLE_DOCS
    if (c->docs)
        s = own ? hxq_docs_compact_begin_to(c->docs, &next) : hxq_docs_compact_begin(c->docs);
    else
#endif
        s = own ? hxq_compact_begin_to(c->db, &next) : hxq_compact_begin(c->db);
    while (s == HXQ_OK && !done) {
#ifdef HXQ_ENABLE_DOCS
        if (c->docs)
            s = hxq_docs_compact_step(c->docs, budget, &done);
        else
#endif
            s = hxq_compact_step(c->db, budget, &done);
        steps++;
        if (s == HXQ_OK && !done && hxq_get_stats(c->db, &st) == HXQ_OK)
            fprintf(c->out, "step %ld: %llu bytes read, %llu to go\n", steps,
                    (unsigned long long)st.compact_copied, (unsigned long long)st.compact_left);
    }
    if (s != HXQ_OK) {
        if (own)
            next.close(next.ctx); /* (given back by a failed step, or never taken) */
        return fail(c, "compact", s);
    }
    if (own)
        c->st = next;
    if (hxq_get_stats(c->db, &st) == HXQ_OK)
        fprintf(c->out, "compacted in %ld steps: %llu bytes\n", steps,
                (unsigned long long)st.log_bytes);
    return 0;
}

static int cmd_compact(cli *c, const char *steparg)
{
    hxq_status s;
    if (steparg) {
        uint64_t budget;
        if (parse_number(steparg, &budget) != 0 || budget == 0)
            return usage(c, "compact takes a step size in bytes");
        return compact_steps(c, budget);
    }
    if (c->img.block) { /* into the other bank */
        hxq_storage next;
        s = hxq_storage_flash_other(&c->st, &next);
        if (s == HXQ_OK) {
            s = compact_to(c, &next);
            if (s == HXQ_OK)
                c->st = next;
            else
                next.close(next.ctx);
        }
    } else {
#ifdef HXQ_ENABLE_DOCS
        s = c->docs ? hxq_docs_compact(c->docs) : hxq_compact(c->db);
#else
        s = hxq_compact(c->db);
#endif
    }
    return s == HXQ_OK ? 0 : fail(c, "compact", s);
}

#ifdef HXQ_ENABLE_DOCS
static int list_collections(cli *c, const char *prefix);
static int check_docs(cli *c);
#endif

/* checkpoint: a database that saves indexes (7.0) has every declared one
 * built first, for the checkpoint to keep. */
static int cmd_checkpoint(cli *c)
{
    hxq_status s = HXQ_OK;
#ifdef HXQ_ENABLE_DOCS
    hxq_stats st;
    const char *name;
    uint64_t count;
    uint32_t i;
    s = hxq_get_stats(c->db, &st);
    if (s == HXQ_OK && st.format_major >= 7) {
        for (i = 0; (s = hxq_coll_at(c->docs, i, &name, &count)) == HXQ_OK; i++) {
            s = hxq_index_build(c->docs, name);
            if (s != HXQ_OK)
                break;
        }
        if (s == HXQ_NOT_FOUND)
            s = HXQ_OK;
    }
#endif
    if (s == HXQ_OK)
        s = hxq_checkpoint(c->db);
    return s == HXQ_OK ? 0 : fail(c, "checkpoint", s);
}

static int cmd_info(cli *c)
{
    hxq_stats st;
    hxq_status s = hxq_get_stats(c->db, &st);
    if (s != HXQ_OK)
        return fail(c, "info", s);
    fprintf(c->out, "format %u\n", (unsigned)st.format_major);
    fprintf(c->out, "encrypted %s\n", st.encrypted ? "yes" : "no");
    fprintf(c->out, "keys %llu\n", (unsigned long long)st.keys);
    fprintf(c->out, "log bytes %llu\n", (unsigned long long)st.log_bytes);
    fprintf(c->out, "live bytes %llu\n", (unsigned long long)st.live_bytes);
    if (st.checkpoint_at)
        fprintf(c->out, "checkpoint at %llu\n", (unsigned long long)st.checkpoint_at);
    else
        fprintf(c->out, "checkpoint none\n");
    fprintf(c->out, "recovered bytes %llu\n", (unsigned long long)st.recovered_bytes);
    if (st.format_major >= 5) { /* values as put, and what they take */
        hxq_iter *it = NULL;
        const void *k;
        uint32_t kl, vl;
        unsigned long long as_put = 0, keys_and_headers = 0;
        s = hxq_iter_open(c->db, &it);
        if (s != HXQ_OK)
            return fail(c, "info", s);
        while ((s = hxq_iter_next(it, &k, &kl, &vl)) == HXQ_OK) {
            as_put += vl;
            keys_and_headers += 20 + (unsigned long long)kl;
        }
        hxq_iter_close(it);
        if (s != HXQ_NOT_FOUND)
            return fail(c, "info", s);
        fprintf(c->out, "values %llu bytes, stored in %llu\n", as_put,
                (unsigned long long)(st.live_bytes - 32 - keys_and_headers));
    }
    if (st.format_major >= 6) { /* keys that will expire (and have not) */
        hxq_iter *it = NULL;
        const void *k;
        uint32_t kl, vl;
        unsigned long long n = 0;
        s = hxq_iter_open(c->db, &it);
        if (s != HXQ_OK)
            return fail(c, "info", s);
        while ((s = hxq_iter_next(it, &k, &kl, &vl)) == HXQ_OK) {
            uint64_t at = 0;
            n += hxq_expires(c->db, k, kl, &at) == HXQ_OK && at;
        }
        hxq_iter_close(it);
        if (s != HXQ_NOT_FOUND)
            return fail(c, "info", s);
        fprintf(c->out, "expiring keys %llu\n", n);
    }
    if (c->img.block) {
        uint32_t bank, gen;
        s = hxq_storage_flash_bank(&c->st, &bank, &gen);
        if (s != HXQ_OK)
            return fail(c, "info", s);
        fprintf(c->out, "flash bank %lu generation %lu\n", (unsigned long)bank,
                (unsigned long)gen);
    }
#ifdef HXQ_ENABLE_DOCS
    return list_collections(c, "collection ");
#else
    return 0;
#endif
}

/* The key-value calls, in the namespace of --ns or the database's own. */
static hxq_status t_put(cli *c, const void *k, uint32_t kl, const void *v, uint32_t vl,
                        uint64_t exp)
{
    if (c->nsh)
        return hxq_ns_put_expiring(c->nsh, k, kl, v, vl, exp);
    return exp ? hxq_put_expiring(c->db, k, kl, v, vl, exp) : hxq_put(c->db, k, kl, v, vl);
}

static hxq_status t_get_alloc(cli *c, const void *k, uint32_t kl, void **v, uint32_t *vl)
{
    return c->nsh ? hxq_ns_get_alloc(c->nsh, k, kl, v, vl) : hxq_get_alloc(c->db, k, kl, v, vl);
}

static hxq_status t_delete(cli *c, const void *k, uint32_t kl)
{
    return c->nsh ? hxq_ns_delete(c->nsh, k, kl) : hxq_delete(c->db, k, kl);
}

static hxq_status t_expires(cli *c, const void *k, uint32_t kl, uint64_t *at)
{
    return c->nsh ? hxq_ns_expires(c->nsh, k, kl, at) : hxq_expires(c->db, k, kl, at);
}

/* Iterate the plain keys (not 00...) in key order (--reverse: backwards):
 * those with prefix, or in [lo, hi) (NULL: unbounded), calling fn. */
typedef int (*each_fn)(cli *c, const unsigned char *k, uint32_t kl, hxq_iter *it,
                       uint32_t vl);

static int each_key(cli *c, const bytes *prefix, const bytes *lo, const bytes *hi,
                    each_fn fn)
{
    hxq_iter *it = NULL;
    const void *k;
    uint32_t kl, vl, flags = c->reverse ? HXQ_ITER_REVERSE : 0;
    static const unsigned char plain[1] = { 1 }; /* past the documents' 00 keys */
    hxq_status s;
    int r = 0;
    if (c->nsh && prefix)
        s = hxq_ns_iter_open_prefix(c->nsh, prefix->p, (uint32_t)prefix->n, flags, &it);
    else if (c->nsh)
        s = hxq_ns_iter_open_range(c->nsh, lo ? lo->p : NULL, lo ? (uint32_t)lo->n : 0,
                                   hi ? hi->p : NULL, hi ? (uint32_t)hi->n : 0, flags, &it);
    else if (prefix)
        s = hxq_iter_open_prefix(c->db, prefix->p, (uint32_t)prefix->n, flags, &it);
    else
        s = hxq_iter_open_range(c->db, lo ? lo->p : plain, lo ? (uint32_t)lo->n : 1,
                                hi ? hi->p : NULL, hi ? (uint32_t)hi->n : 0, flags, &it);
    if (s != HXQ_OK)
        return fail(c, c->cmd, s);
    while ((s = hxq_iter_next(it, &k, &kl, &vl)) == HXQ_OK) {
        const unsigned char *kb = (const unsigned char *)k;
        if (kl && kb[0] == 0 && !c->nsh)
            continue; /* documents, namespaces */
        r = fn(c, kb, kl, it, vl);
        if (r)
            break;
    }
    hxq_iter_close(it);
    if (!r && s != HXQ_NOT_FOUND)
        return fail(c, c->cmd, s);
    return r;
}

static int print_key(cli *c, const unsigned char *k, uint32_t kl, hxq_iter *it,
                     uint32_t vl)
{
    (void)it;
    (void)vl;
    put_escaped(c->out, k, kl);
    fputc('\n', c->out);
    return 0;
}

/* The current entry's value into a malloc'd buffer. */
static int iter_value(cli *c, hxq_iter *it, uint32_t vl, unsigned char **v)
{
    hxq_status s;
    *v = (unsigned char *)malloc(vl ? vl : 1);
    if (!*v)
        return fail(c, c->cmd, HXQ_E_NOMEM);
    s = hxq_iter_value(it, *v, vl, &vl);
    if (s != HXQ_OK) {
        free(*v);
        return fail(c, c->cmd, s);
    }
    return 0;
}

static int dump_line(cli *c, const unsigned char *k, uint32_t kl, hxq_iter *it,
                     uint32_t vl)
{
    unsigned char *v;
    int r = iter_value(c, it, vl, &v);
    if (r)
        return r;
    uint64_t at = 0;
    fputc('{', c->out);
    put_field(c->out, "k", k, kl);
    fputs(", ", c->out);
    put_field(c->out, "v", v, vl);
    if (t_expires(c, k, kl, &at) == HXQ_OK && at)
        fprintf(c->out, ", \"expires\": %llu", (unsigned long long)at);
    fputs("}\n", c->out);
    free(v);
    return 0;
}

static int cmd_check(cli *c)
{
    hxq_iter *it = NULL;
    const void *k;
    uint32_t kl, vl;
    hxq_status s;
    long keys = 0;
    unsigned long long bytes_read = 0;
    /* every key, documents too: each entry's CRC, then its value read back */
    s = hxq_iter_open(c->db, &it);
    if (s != HXQ_OK)
        return fail(c, "check", s);
    while ((s = hxq_iter_next(it, &k, &kl, &vl)) == HXQ_OK) {
        unsigned char *v;
        if (iter_value(c, it, vl, &v)) {
            hxq_iter_close(it);
            return 1;
        }
        free(v);
        keys++;
        bytes_read += vl;
    }
    hxq_iter_close(it);
    if (s != HXQ_NOT_FOUND)
        return fail(c, "check", s);
    fprintf(c->out, "ok: %ld keys, %llu value bytes\n", keys, bytes_read);
#ifdef HXQ_ENABLE_DOCS
    return check_docs(c);
#else
    return 0;
#endif
}

static int cmd_get(cli *c, const char *key)
{
    bytes k;
    void *v = NULL;
    uint32_t vl = 0;
    hxq_status s;
    if (arg_bytes(key, &k) != 0)
        return usage(c, "bad key");
    s = t_get_alloc(c, k.p, (uint32_t)k.n, &v, &vl);
    free(k.p);
    if (s != HXQ_OK)
        return fail(c, "get", s);
    put_escaped(c->out, v, vl);
    fputc('\n', c->out);
    hxq_free(c->db, v);
    return 0;
}

/* --expires or --ttl: when put's key (or a document) expires; 0: never. */
static uint64_t expiry_of(cli *c)
{
    uint64_t at;
    if (!c->expiry)
        return 0;
    at = c->expiry == 1 ? c->exp_arg : tool_clock(c) + c->exp_arg;
    return at ? at : 1;
}

static int cmd_put(cli *c, const char *key, const char *val)
{
    bytes k, v;
    hxq_status s;
    if (arg_bytes(key, &k) != 0)
        return usage(c, "bad key");
    if (arg_bytes(val, &v) != 0) {
        free(k.p);
        return usage(c, "bad value");
    }
    s = t_put(c, k.p, (uint32_t)k.n, v.p, (uint32_t)v.n, expiry_of(c));
    free(k.p);
    free(v.p);
    if (s == HXQ_E_FORMAT)
        fprintf(c->err, "hxql: put: keys expire only in a 6.0 database: compact it with "
                        "--clock first\n");
    return s == HXQ_OK ? 0 : fail(c, "put", s);
}

static int cmd_delete(cli *c, const char *key)
{
    bytes k;
    hxq_status s;
    if (arg_bytes(key, &k) != 0)
        return usage(c, "bad key");
    s = t_delete(c, k.p, (uint32_t)k.n);
    free(k.p);
    return s == HXQ_OK ? 0 : fail(c, "delete", s);
}

static int cmd_keys(cli *c, const char *prefix)
{
    bytes p;
    int r;
    if (!prefix)
        return each_key(c, NULL, NULL, NULL, print_key);
    if (arg_bytes(prefix, &p) != 0)
        return usage(c, "bad prefix");
    r = each_key(c, &p, NULL, NULL, print_key);
    free(p.p);
    return r;
}

/* range FROM TO: either may be empty (unbounded). */
static int cmd_range(cli *c, const char *from, const char *to)
{
    bytes lo, hi;
    int r;
    lo.p = hi.p = NULL;
    if ((*from && arg_bytes(from, &lo) != 0) || (*to && arg_bytes(to, &hi) != 0)) {
        free(lo.p);
        return usage(c, "bad bound");
    }
    r = each_key(c, NULL, *from ? &lo : NULL, *to ? &hi : NULL, print_key);
    free(lo.p);
    free(hi.p);
    return r;
}

static int cmd_load(cli *c)
{
    char *line = NULL;
    size_t cap = 0, len = 0;
    long lineno = 0, n = 0;
    hxq_status s = hxq_begin(c->db);
    int r;
    if (s != HXQ_OK)
        return fail(c, "load", s);
    while ((r = read_line(c->in, &line, &cap, &len)) == 1) {
        bytes k, v;
        lineno++;
        if (len == 0)
            continue;
        uint64_t exp = 0;
        if (parse_kv(line, len, &k, &v, &exp) != 0) {
            free(k.p);
            free(v.p);
            fprintf(c->err, "hxql: load: line %ld: not {\"k\": ..., \"v\": ...}\n", lineno);
            hxq_rollback(c->db);
            free(line);
            return 1;
        }
        s = t_put(c, k.p, (uint32_t)k.n, v.p, (uint32_t)v.n, exp);
        free(k.p);
        free(v.p);
        if (s != HXQ_OK) {
            fprintf(c->err, "hxql: load: line %ld: %s%s\n", lineno, hxq_status_str(s),
                    s == HXQ_E_FORMAT || s == HXQ_E_INVALID ? " (an expiry: --clock, 6.0)"
                                                            : "");
            hxq_rollback(c->db);
            free(line);
            return 1;
        }
        n++;
    }
    free(line);
    if (r < 0) {
        hxq_rollback(c->db);
        return fail(c, "load", HXQ_E_NOMEM);
    }
    s = hxq_commit(c->db);
    if (s != HXQ_OK) {
        hxq_rollback(c->db);
        return fail(c, "load", s);
    }
    fprintf(c->out, "loaded %ld keys\n", n);
    return 0;
}

/* The namespaces, in name order: each name (escaped) and its count. */
static int cmd_namespaces(cli *c)
{
    char name[256];
    uint64_t count;
    uint32_t i;
    hxq_status s;
    for (i = 0; (s = hxq_ns_at(c->db, i, name, sizeof name, &count)) == HXQ_OK; i++) {
        put_escaped(c->out, name, strlen(name));
        fprintf(c->out, " %llu\n", (unsigned long long)count);
    }
    return s == HXQ_NOT_FOUND ? 0 : fail(c, "namespaces", s);
}

#ifdef HXQ_ENABLE_DOCS
/* Every collection's count, expired documents included. */
static uint64_t docs_total(cli *c)
{
    const char *name;
    uint64_t count, total = 0;
    uint32_t i;
    for (i = 0; hxq_coll_at(c->docs, i, &name, &count) == HXQ_OK; i++)
        total += count;
    return total;
}
#endif

/* A whole pass of purging (documents too, in a docs build); without a
 * clock (not 6.0) nothing can expire. */
static int cmd_purge(cli *c)
{
    uint64_t total = 0;
    int done = 0;
#ifdef HXQ_ENABLE_DOCS
    uint64_t before = docs_total(c), gone;
#endif
    while (c->clock && !done) {
        uint64_t n = 0;
#ifdef HXQ_ENABLE_DOCS
        hxq_status s = hxq_docs_purge_step(c->docs, 4096, &n, &done);
#else
        hxq_status s = hxq_purge_step(c->db, 4096, &n, &done);
#endif
        total += n;
        if (s != HXQ_OK)
            return fail(c, "purge", s);
    }
#ifdef HXQ_ENABLE_DOCS
    gone = before - docs_total(c);
    fprintf(c->out, "purged %llu keys, %llu documents\n",
            (unsigned long long)(total - gone), (unsigned long long)gone);
#else
    fprintf(c->out, "purged %llu keys\n", (unsigned long long)total);
#endif
    return 0;
}

/* A synced snapshot copied into a new file, while the handle stays on the
 * database; the copy is a replica at the position printed. */
static int cmd_backup(cli *c, const char *file)
{
    hxq_storage dst;
    hxq_snap *sn = NULL;
    hxq_pos p;
    uint64_t size = 1;
    hxq_status s = hxq_storage_file(file, HXQ_OPEN_CREATE, NULL, &dst);
    if (s != HXQ_OK)
        return fail(c, "backup", s);
    if (dst.size(dst.ctx, &size) != 0 || size != 0) {
        dst.close(dst.ctx);
        fprintf(c->err, "hxql: backup: %s is not empty\n", file);
        return 1;
    }
    s = hxq_sync(c->db);
#ifdef HXQ_ENABLE_DOCS
    if (c->docs) { /* the copy's checkpoint carries the collections */
        hxq_dsnap *ds = NULL;
        if (s == HXQ_OK)
            s = hxq_docs_snapshot(c->docs, &ds);
        if (s == HXQ_OK)
            s = hxq_dsnap_copy_to(ds, &dst);
        if (s == HXQ_OK)
            s = hxq_snap_pos(hxq_dsnap_kv(ds), &p);
        hxq_dsnap_close(ds);
        dst.close(dst.ctx);
        if (s != HXQ_OK)
            return fail(c, "backup", s);
        fprintf(c->out, "backed up to %s at %llu:%llu\n", file, (unsigned long long)p.epoch,
                (unsigned long long)p.off);
        return 0;
    }
#endif
    if (s == HXQ_OK)
        s = hxq_snapshot(c->db, &sn);
    if (s == HXQ_OK)
        s = hxq_snap_copy_to(sn, &dst);
    if (s == HXQ_OK)
        s = hxq_snap_pos(sn, &p);
    hxq_snap_close(sn);
    dst.close(dst.ctx);
    if (s != HXQ_OK)
        return fail(c, "backup", s);
    fprintf(c->out, "backed up to %s at %llu:%llu\n", file, (unsigned long long)p.epoch,
            (unsigned long long)p.off);
    return 0;
}

#ifdef HXQ_ENABLE_DOCS
/* ---- documents ------------------------------------------------------------------ */

static int number_id(uint64_t v, bytes *b)
{
    b->p = (unsigned char *)malloc(8);
    if (!b->p)
        return -1;
    hxq_doc_id(v, b->p);
    b->n = 8;
    return 0;
}

/* An id argument: #N, x:HEX, or text. 0, or -1. */
static int arg_id(const char *a, bytes *b)
{
    uint64_t v;
    if (a[0] != '#')
        return arg_bytes(a, b);
    b->p = NULL;
    b->n = 0;
    if (parse_u64(a + 1, strlen(a + 1), &v) != 0)
        return -1;
    return number_id(v, b);
}

/* "id": N for a number id below 2^53 (no text id looks like one: its
 * first byte would be 00); else "id": "text" or "id64": "base64". */
static void put_id(FILE *f, const unsigned char *id, uint32_t n)
{
    if (n == 8 && id[0] == 0 && id[1] < 0x20) {
        uint64_t v = 0;
        uint32_t i;
        for (i = 0; i < 8; i++)
            v = v << 8 | id[i];
        fprintf(f, "\"id\": %llu", (unsigned long long)v);
    } else {
        put_field(f, "id", id, n);
    }
}

/* {"id": ..., "doc": JSON}, and "expires": T if it expires */
/* {"id": ..., "doc": ...} for the document (or a projection's row) doc as
 * a cursor gave it. */
static int put_doc_line(cli *c, const char *coll, const void *id, uint32_t idlen,
                        const void *doc, size_t dlen)
{
    char *json = NULL;
    size_t len = 0;
    uint64_t at = 0;
    hxq_status s = hxq_doc_json(c->docs, doc, dlen, &json, &len);
    if (s != HXQ_OK)
        return fail(c, c->cmd, s);
    fputc('{', c->out);
    put_id(c->out, (const unsigned char *)id, idlen);
    fputs(", \"doc\": ", c->out);
    fwrite(json, 1, len, c->out);
    if (hxq_doc_expires(c->docs, coll, id, idlen, &at) == HXQ_OK && at)
        fprintf(c->out, ", \"expires\": %llu", (unsigned long long)at);
    fputs("}\n", c->out);
    hxq_doc_free(c->docs, json);
    return 0;
}

static int list_collections(cli *c, const char *prefix)
{
    const char *name, *path;
    uint64_t count;
    uint32_t i, j;
    hxq_status s;
    for (i = 0; (s = hxq_coll_at(c->docs, i, &name, &count)) == HXQ_OK; i++) {
        uint64_t expiring = 0;
        fputs(prefix, c->out);
        put_escaped(c->out, name, strlen(name));
        fprintf(c->out, " %llu\n", (unsigned long long)count);
        if (c->clock) { /* documents may expire: those that will, by a scan */
            hxq_cursor *cur = NULL;
            const void *id, *doc;
            uint32_t idlen;
            size_t len;
            uint64_t at;
            s = hxq_doc_scan(c->docs, name, &cur);
            while (s == HXQ_OK && (s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK)
                expiring += hxq_doc_expires(c->docs, name, id, idlen, &at) == HXQ_OK && at;
            hxq_cursor_close(cur);
            if (s != HXQ_NOT_FOUND)
                return fail(c, c->cmd, s);
            if (expiring)
                fprintf(c->out, "  expiring %llu\n", (unsigned long long)expiring);
        }
        for (j = 0; hxq_index_at(c->docs, name, j, &path) == HXQ_OK; j++) {
            uint32_t flags = 0;
            uint64_t entries = 0;
            fputs("  index ", c->out);
            put_escaped(c->out, path, strlen(path));
            if (hxq_index_state(c->docs, name, j, &flags, &entries) != HXQ_OK)
                flags = 0;
            if (flags & HXQ_INDEX_UNIQUE)
                fputs(" unique", c->out);
            if (flags & HXQ_INDEX_LOADED)
                fprintf(c->out, " (from the checkpoint, %llu entries)",
                        (unsigned long long)entries);
            fputc('\n', c->out);
        }
    }
    return s == HXQ_NOT_FOUND ? 0 : fail(c, c->cmd, s);
}

/* text parsed into *q: 0, or 1 with the reason printed. */
static int parse_text(cli *c, const char *text, hxq_query **q)
{
    size_t at = 0;
    const char *msg = "";
    hxq_status s = hxq_query_parse(c->docs, text, strlen(text), q, &at, &msg);
    if (s == HXQ_E_SYNTAX) {
        fprintf(c->err, "hxql: %s: %s at byte %lu\n", c->cmd, msg, (unsigned long)at);
        return 1;
    }
    return s == HXQ_OK ? 0 : fail(c, c->cmd, s);
}

/* find COLL [QUERY] and export COLL. */
static int cmd_find(cli *c, const char *coll, const char *text)
{
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id, *doc;
    uint32_t idlen;
    size_t len;
    hxq_status s;
    int r = 0;
    if (text && parse_text(c, text, &q) != 0)
        return 1;
    s = hxq_query_open(c->docs, coll, q, &cur);
    if (s != HXQ_OK) { /* NOT_FOUND here: no such collection */
        hxq_query_free(q);
        if (s == HXQ_E_INVALID && text)
            fprintf(c->err, "hxql: %s: a query has no parameters (?) here, and actions (set, "
                            "...) are for update\n",
                    c->cmd);
        return fail(c, c->cmd, s);
    }
    while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
        if (idlen == 0) { /* an aggregate query's row */
            char *json = NULL;
            size_t jl = 0;
            s = hxq_doc_json(c->docs, doc, len, &json, &jl);
            if (s != HXQ_OK) {
                r = fail(c, c->cmd, s);
                break;
            }
            fwrite(json, 1, jl, c->out);
            fputc('\n', c->out);
            hxq_doc_free(c->docs, json);
        } else if ((r = put_doc_line(c, coll, id, idlen, doc, len)) != 0) {
            break;
        }
    }
    hxq_cursor_close(cur);
    hxq_query_free(q);
    if (!r && s != HXQ_NOT_FOUND)
        r = fail(c, c->cmd, s);
    return r;
}

/* A scalar of explain's JSON as text: a string's bytes, a number, or yes
 * and no. 0, or -1 (out of memory). */
static int plan_scalar(jp *p, bytes *b)
{
    size_t at;
    if (json_string(p, b) == 0)
        return 0;
    for (at = p->i; p->i < p->n && !strchr(",}]", p->s[p->i]); p->i++)
        ;
    if (p->i == at || (b->p = (unsigned char *)malloc(p->i - at + 4)) == NULL)
        return -1;
    b->n = p->i - at;
    memcpy(b->p, p->s + at, b->n);
    if (b->p[0] == 't' || b->p[0] == 'f') {
        b->n = b->p[0] == 't' ? 3 : 2;
        memcpy(b->p, b->n == 3 ? "yes" : "no", b->n);
    }
    return 0;
}

/* The object of explain's JSON at p, a line for each field in their order;
 * or (index) one of its indexes, on one line. 0, or -1. */
static int print_plan(cli *c, jp *p, int index)
{
    bytes name, v, ix, why;
    int r = lit(p, '{') ? 0 : -1, built = 1, first = 1;
    memset(&ix, 0, sizeof ix);
    memset(&why, 0, sizeof why);
    while (r == 0) {
        r = json_string(p, &name) != 0 || !lit(p, ':') ? -1 : 0;
        if (r == 0 && lit(p, '[')) { /* the indexes */
            while (r == 0 && !lit(p, ']')) {
                if (first)
                    fprintf(c->out, "indexes\n");
                first = 0;
                r = print_plan(c, p, 1);
                lit(p, ',');
            }
        } else if (r == 0 && (r = plan_scalar(p, &v)) == 0) {
            if (!index) {
                fprintf(c->out, "%-10.*s %.*s\n", (int)name.n, (const char *)name.p, (int)v.n,
                        (const char *)v.p);
                free(v.p);
            } else if (name.n == 3) { /* why */
                why = v;
            } else if (v.n && name.p[0] == 'i') { /* index */
                ix = v;
            } else { /* built */
                built = v.n == 3;
                free(v.p);
            }
        }
        free(name.p);
        if (r == 0 && !lit(p, ','))
            break;
    }
    if (r == 0 && !lit(p, '}'))
        r = -1;
    if (r == 0 && index)
        fprintf(c->out, "  %.*s: %.*s%s\n", (int)ix.n, (const char *)ix.p, (int)why.n,
                (const char *)why.p, built ? "" : "; not built now");
    free(ix.p);
    free(why.p);
    return r;
}

/* explain COLL [QUERY]: the plan of a find, or of an update's search. */
static int cmd_explain(cli *c, const char *coll, const char *text)
{
    hxq_query *q = NULL;
    void *doc = NULL;
    char *json = NULL;
    size_t len = 0;
    jp p;
    hxq_status s;
    if (text && parse_text(c, text, &q) != 0)
        return 1;
    s = hxq_query_explain(c->docs, coll, q, &doc, &len);
    if (s == HXQ_E_INVALID)
        fprintf(c->err, "hxql: explain: a query has no parameters (?) here\n");
    hxq_query_free(q);
    if (s == HXQ_OK)
        s = hxq_doc_json(c->docs, doc, len, &json, &len);
    if (s == HXQ_OK && c->json)
        fprintf(c->out, "%.*s\n", (int)len, json);
    p.s = json;
    p.n = len;
    p.i = 0;
    if (s == HXQ_OK && !c->json && print_plan(c, &p, 0) != 0)
        s = HXQ_E_NOMEM;
    hxq_doc_free(c->docs, json);
    hxq_doc_free(c->docs, doc);
    return s == HXQ_OK ? 0 : fail(c, "explain", s);
}

/* update COLL TEXT: every match, or --id's document. */
static int cmd_update(cli *c, const char *coll, const char *text)
{
    hxq_query *q = NULL;
    uint64_t matched = 0, changed = 0;
    int one = 0;
    bytes id;
    hxq_status s;
    id.p = NULL;
    id.n = 0;
    if (c->id && arg_id(c->id, &id) != 0)
        return usage(c, "bad id");
    if (parse_text(c, text, &q) != 0) {
        free(id.p);
        return 1;
    }
    s = c->id ? hxq_doc_update(c->docs, coll, id.p, (uint32_t)id.n, q,
                               c->upsert ? HXQ_UPDATE_UPSERT : 0, &one)
              : hxq_query_update(c->docs, coll, q, &matched, &changed);
    free(id.p);
    hxq_query_free(q);
    if (s == HXQ_E_INVALID)
        fprintf(c->err, "hxql: update: it takes actions (set, unset, push, add, pull), no "
                        "parameters (?)%s\n",
                c->id ? ", and with --id no where, order by, limit or offset" : "");
    if (s != HXQ_OK)
        return fail(c, "update", s);
    if (c->id)
        fprintf(c->out, "changed %d\n", one);
    else
        fprintf(c->out, "matched %llu, changed %llu\n", (unsigned long long)matched,
                (unsigned long long)changed);
    return 0;
}

static int cmd_doc_get(cli *c, const char *coll, const char *ida)
{
    bytes id;
    char *json = NULL;
    size_t len = 0;
    hxq_status s;
    if (arg_id(ida, &id) != 0)
        return usage(c, "bad id");
    s = hxq_doc_get_json(c->docs, coll, id.p, (uint32_t)id.n, &json, &len);
    free(id.p);
    if (s != HXQ_OK)
        return fail(c, "doc-get", s);
    fwrite(json, 1, len, c->out);
    fputc('\n', c->out);
    hxq_doc_free(c->docs, json);
    return 0;
}

/* A failed JSON write: where it went wrong, when that is known. */
static int fail_json(cli *c, hxq_status s, size_t at)
{
    if (s == HXQ_E_INVALID && at != (size_t)-1) {
        fprintf(c->err, "hxql: %s: %s (at byte %lu of the JSON)\n", c->cmd,
                hxq_status_str(s), (unsigned long)at);
        return 1;
    }
    return fail(c, c->cmd, s);
}

/* A document write that failed for its expiry: what to do. */
static void expiry_hint(cli *c, hxq_status s, uint64_t exp)
{
    if (exp && s == HXQ_E_FORMAT)
        fprintf(c->err, "hxql: %s: documents expire only in an 8.0 database: compact it with "
                        "--clock first\n",
                c->cmd);
    else if (exp && s == HXQ_E_INVALID)
        fprintf(c->err, "hxql: %s: an expiry needs a clock (--clock)\n", c->cmd);
}

static int cmd_doc_put(cli *c, const char *coll, const char *ida, const char *json)
{
    bytes id;
    size_t at = (size_t)-1;
    uint64_t exp = expiry_of(c);
    hxq_status s;
    if (arg_id(ida, &id) != 0)
        return usage(c, "bad id");
    s = hxq_doc_put_json_expiring(c->docs, coll, id.p, (uint32_t)id.n, json, strlen(json), exp,
                                  &at);
    free(id.p);
    expiry_hint(c, s, exp);
    return s == HXQ_OK ? 0 : fail_json(c, s, at);
}

static int cmd_doc_insert(cli *c, const char *coll, const char *json)
{
    size_t at = (size_t)-1;
    uint64_t id = 0, exp = expiry_of(c);
    hxq_status s = hxq_doc_insert_json_expiring(c->docs, coll, json, strlen(json), exp, &id, &at);
    expiry_hint(c, s, exp);
    if (s != HXQ_OK)
        return fail_json(c, s, at);
    fprintf(c->out, "%llu\n", (unsigned long long)id);
    return 0;
}

static int cmd_doc_delete(cli *c, const char *coll, const char *ida)
{
    bytes id;
    hxq_status s;
    if (arg_id(ida, &id) != 0)
        return usage(c, "bad id");
    s = hxq_doc_delete(c->docs, coll, id.p, (uint32_t)id.n);
    free(id.p);
    return s == HXQ_OK ? 0 : fail(c, "doc-delete", s);
}

/* Past one JSON object (it is checked when stored). 0, or -1. */
static int skip_object(jp *p)
{
    int depth = 0;
    ws(p);
    if (p->i >= p->n || p->s[p->i] != '{')
        return -1;
    do {
        char ch;
        if (p->i >= p->n)
            return -1;
        ch = p->s[p->i];
        if (ch == '"') {
            bytes t;
            int bad = json_string(p, &t) != 0;
            free(t.p);
            if (bad)
                return -1;
            continue;
        }
        if (ch == '{' || ch == '[')
            depth++;
        else if (ch == '}' || ch == ']')
            depth--;
        p->i++;
    } while (depth > 0);
    return 0;
}

/* {"id": N | "text", or "id64": "base64", "doc": {...}, and "expires": T},
 * in any order; without an id, *has_id is 0; without an expiry, *exp 0.
 * 0, or -1. */
static int parse_doc_line(const char *line, size_t n, bytes *id, int *has_id,
                          size_t *doc_at, size_t *doc_len, uint64_t *exp)
{
    jp p;
    int have_doc = 0, have_exp = 0;
    p.s = line;
    p.n = n;
    p.i = 0;
    id->p = NULL;
    id->n = 0;
    *has_id = 0;
    *exp = 0;
    if (!lit(&p, '{'))
        return -1;
    do {
        bytes name;
        int what; /* 1 id, 2 id64, 3 doc */
        if (json_string(&p, &name) != 0) {
            free(name.p);
            return -1;
        }
        what = name.n == 2 && memcmp(name.p, "id", 2) == 0       ? 1
               : name.n == 4 && memcmp(name.p, "id64", 4) == 0   ? 2
               : name.n == 3 && memcmp(name.p, "doc", 3) == 0    ? 3
               : name.n == 7 && memcmp(name.p, "expires", 7) == 0 ? 4
                                                                  : 0;
        free(name.p);
        if (!what || !lit(&p, ':') ||
            (what == 3 ? have_doc : what == 4 ? have_exp : *has_id))
            return -1;
        ws(&p);
        if (what == 4) { /* a number, not 0 */
            size_t at = p.i;
            while (p.i < p.n && p.s[p.i] >= '0' && p.s[p.i] <= '9')
                p.i++;
            if (parse_u64(p.s + at, p.i - at, exp) != 0 || *exp == 0)
                return -1;
            have_exp = 1;
            continue;
        }
        if (what == 3) {
            size_t at = p.i;
            if (skip_object(&p) != 0)
                return -1;
            *doc_at = at;
            *doc_len = p.i - at;
            have_doc = 1;
            continue;
        }
        if (what == 1 && p.i < p.n && p.s[p.i] >= '0' && p.s[p.i] <= '9') {
            size_t at = p.i;
            uint64_t v;
            while (p.i < p.n && p.s[p.i] >= '0' && p.s[p.i] <= '9')
                p.i++;
            if (parse_u64(p.s + at, p.i - at, &v) != 0 || number_id(v, id) != 0)
                return -1;
        } else if (json_string(&p, id) != 0 || (what == 2 && unbase64(id) != 0)) {
            return -1;
        }
        *has_id = 1;
    } while (lit(&p, ','));
    if (!lit(&p, '}') || !have_doc)
        return -1;
    ws(&p);
    return p.i == p.n ? 0 : -1;
}

static int cmd_import(cli *c, const char *coll)
{
    char *line = NULL;
    size_t cap = 0, len = 0;
    long lineno = 0, n = 0;
    hxq_status s = hxq_docs_begin(c->docs);
    int r;
    if (s != HXQ_OK)
        return fail(c, "import", s);
    s = hxq_coll_create(c->docs, coll);
    if (s != HXQ_OK) {
        hxq_docs_rollback(c->docs);
        return fail(c, "import", s);
    }
    while ((r = read_line(c->in, &line, &cap, &len)) == 1) {
        bytes id;
        int has_id;
        size_t at = 0, dl = 0, err_at = (size_t)-1;
        uint64_t exp = 0;
        lineno++;
        if (len == 0)
            continue;
        if (parse_doc_line(line, len, &id, &has_id, &at, &dl, &exp) != 0) {
            free(id.p);
            fprintf(c->err, "hxql: import: line %ld: not {\"id\": ..., \"doc\": {...}}\n",
                    lineno);
            hxq_docs_rollback(c->docs);
            free(line);
            return 1;
        }
        if (has_id)
            s = hxq_doc_put_json_expiring(c->docs, coll, id.p, (uint32_t)id.n, line + at, dl,
                                          exp, &err_at);
        else
            s = hxq_doc_insert_json_expiring(c->docs, coll, line + at, dl, exp, NULL, &err_at);
        free(id.p);
        if (s != HXQ_OK) {
            expiry_hint(c, s, exp);
            fprintf(c->err, "hxql: import: line %ld: %s\n", lineno, hxq_status_str(s));
            hxq_docs_rollback(c->docs);
            free(line);
            return 1;
        }
        n++;
    }
    free(line);
    if (r < 0) {
        hxq_docs_rollback(c->docs);
        return fail(c, "import", HXQ_E_NOMEM);
    }
    s = hxq_docs_commit(c->docs);
    if (s != HXQ_OK) {
        hxq_docs_rollback(c->docs);
        return fail(c, "import", s);
    }
    fprintf(c->out, "imported %ld documents\n", n);
    return 0;
}

/* The ids a query gives, in order, each as 4 bytes of length then the
 * bytes, into *ids (malloc'd); *n of them. 0, or the exit status. */
static int query_ids(cli *c, const char *coll, const char *text, bytes *ids,
                     uint64_t *n)
{
    hxq_query *q = NULL;
    hxq_cursor *cur = NULL;
    const void *id, *doc;
    uint32_t idlen;
    size_t len, cap = 0;
    hxq_status s = hxq_query_parse(c->docs, text, strlen(text), &q, NULL, NULL);
    ids->p = NULL;
    ids->n = 0;
    *n = 0;
    if (s == HXQ_OK)
        s = hxq_query_open(c->docs, coll, q, &cur);
    if (s != HXQ_OK) {
        hxq_query_free(q);
        return fail(c, "check", s);
    }
    while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK) {
        if (ids->n + 4 + idlen > cap) {
            size_t nc = (cap ? cap * 2 : 256) + idlen + 4;
            unsigned char *p = (unsigned char *)realloc(ids->p, nc);
            if (!p) {
                s = HXQ_E_NOMEM;
                break;
            }
            ids->p = p;
            cap = nc;
        }
        memcpy(ids->p + ids->n, &idlen, 4);
        memcpy(ids->p + ids->n + 4, id, idlen);
        ids->n += 4 + idlen;
        (*n)++;
    }
    hxq_cursor_close(cur);
    hxq_query_free(q);
    if (s != HXQ_NOT_FOUND) {
        free(ids->p);
        ids->p = NULL;
        return fail(c, "check", s);
    }
    return 0;
}

/* The index on path, built by a query ordered by it, gives the same
 * documents in the same order as one ordered first by [0], which no
 * document has (it is a map) and so no index serves: a scan, sorted. A
 * multikey index (a path with [*]) gives no order, and one of part of the
 * collection (with a filter) not all of it: built, it is compared entry
 * for entry with one built from the documents. */
static int check_index(cli *c, const char *coll, uint32_t i, const char *path, uint64_t count)
{
    size_t pl = strlen(path);
    char *a, *b;
    bytes x, y;
    uint64_t nx = 0, ny = 0;
    int r = 1;
    if (strstr(path, "[*]") || strstr(path, " where ")) {
        hxq_status s = hxq_index_build(c->docs, coll);
        if (s == HXQ_OK)
            s = hxq_index_check(c->docs, coll, i);
        if (s == HXQ_OK)
            return 0;
        fputs("hxql: check: collection ", c->err);
        put_escaped(c->err, coll, strlen(coll));
        fputs(", index ", c->err);
        put_escaped(c->err, path, pl);
        fprintf(c->err, ": %s\n", hxq_status_str(s));
        return 1;
    }
    a = (char *)malloc(pl + 16);
    b = (char *)malloc(pl + 16);
    x.p = y.p = NULL;
    if (!a || !b) {
        r = fail(c, "check", HXQ_E_NOMEM);
        goto done;
    }
    sprintf(a, "order by %s", path);
    sprintf(b, "order by [0], %s", path);
    if ((r = query_ids(c, coll, a, &x, &nx)) != 0 || (r = query_ids(c, coll, b, &y, &ny)) != 0)
        goto done;
    if (nx != count || ny != count || x.n != y.n || (x.n && memcmp(x.p, y.p, x.n) != 0)) {
        fputs("hxql: check: collection ", c->err);
        put_escaped(c->err, coll, strlen(coll));
        fputs(", index ", c->err);
        put_escaped(c->err, path, pl);
        fprintf(c->err, ": %llu documents through it, %llu in a scan\n",
                (unsigned long long)nx, (unsigned long long)ny);
        r = 1;
    }
done:
    free(a);
    free(b);
    free(x.p);
    free(y.p);
    return r;
}

/* A database that saves indexes (7.0): opened again as an open does, from
 * its checkpoint, each index loaded from there checked against one built
 * from the documents. */
static int check_saved(cli *c)
{
    const char *name, *path;
    uint64_t count;
    uint32_t i, j;
    unsigned long n = 0;
    hxq_stats st;
    hxq_status s = hxq_get_stats(c->db, &st);
    int r;
    if (s != HXQ_OK)
        return fail(c, "check", s);
    if (st.format_major < 7)
        return 0;
    s = hxq_docs_close(c->docs);
    c->docs = NULL;
    if (s == HXQ_OK)
        s = hxq_close(c->db);
    c->db = NULL;
    if (c->img.f)
        fclose(c->img.f);
    c->img.f = NULL;
    if (s != HXQ_OK)
        return fail(c, "check", s);
    r = open_db(c, HXQ_OPEN_READONLY);
    if (r)
        return r;
    s = hxq_docs_open(c->db, &c->docs);
    if (s != HXQ_OK)
        return fail(c, "check: documents", s);
    for (i = 0; (s = hxq_coll_at(c->docs, i, &name, &count)) == HXQ_OK; i++)
        for (j = 0; hxq_index_at(c->docs, name, j, &path) == HXQ_OK; j++) {
            uint32_t flags = 0;
            s = hxq_index_state(c->docs, name, j, &flags, NULL);
            if (s == HXQ_OK && (flags & HXQ_INDEX_LOADED)) {
                s = hxq_index_check(c->docs, name, j);
                n++;
            }
            if (s != HXQ_OK) {
                fputs("hxql: check: collection ", c->err);
                put_escaped(c->err, name, strlen(name));
                fputs(", index ", c->err);
                put_escaped(c->err, path, strlen(path));
                if (s == HXQ_E_CORRUPT)
                    fputs(": the checkpoint's saved entries are not the documents'\n", c->err);
                else
                    fprintf(c->err, ": %s\n", hxq_status_str(s));
                return 1;
            }
        }
    if (s != HXQ_NOT_FOUND)
        return fail(c, "check", s);
    fprintf(c->out, "ok: %lu indexes from the checkpoint, each as built from the documents\n",
            n);
    return 0;
}

/* Every collection: its documents read (and counted), its indexes built
 * and checked against scans. */
static int check_docs(cli *c)
{
    const char *name, *path;
    uint64_t count, docs = 0;
    uint32_t i, j, nix = 0;
    hxq_status s = hxq_docs_open(c->db, &c->docs);
    if (s != HXQ_OK)
        return fail(c, "check: documents", s);
    for (i = 0; (s = hxq_coll_at(c->docs, i, &name, &count)) == HXQ_OK; i++) {
        hxq_cursor *cur = NULL;
        const void *id, *doc;
        uint32_t idlen;
        size_t len;
        uint64_t seen = 0;
        s = hxq_doc_scan(c->docs, name, &cur);
        if (s != HXQ_OK)
            return fail(c, "check", s);
        while ((s = hxq_cursor_next(cur, &id, &idlen, &doc, &len)) == HXQ_OK)
            seen++;
        hxq_cursor_close(cur);
        if (s != HXQ_NOT_FOUND || seen != count) {
            fputs("hxql: check: collection ", c->err);
            put_escaped(c->err, name, strlen(name));
            if (s != HXQ_NOT_FOUND)
                fprintf(c->err, ": %s\n", hxq_status_str(s));
            else
                fprintf(c->err, ": %llu documents, %llu read\n", (unsigned long long)count,
                        (unsigned long long)seen);
            return 1;
        }
        docs += count;
        for (j = 0; hxq_index_at(c->docs, name, j, &path) == HXQ_OK; j++, nix++)
            if (check_index(c, name, j, path, count) != 0)
                return 1;
    }
    if (s != HXQ_NOT_FOUND)
        return fail(c, "check", s);
    if (i) /* (none: a database of keys alone) */
        fprintf(c->out, "ok: %lu collections, %llu documents, %lu indexes\n",
                (unsigned long)i, (unsigned long long)docs, (unsigned long)nix);
    return check_saved(c);
}
#endif /* HXQ_ENABLE_DOCS */

/* ---- the change feed and replicas ----------------------------------------------- */

/* EPOCH:OFFSET. 0, or -1. */
static int parse_pos(const char *a, size_t n, hxq_pos *p)
{
    size_t i;
    for (i = 0; i < n && a[i] != ':'; i++)
        ;
    if (i == n || parse_u64(a, i, &p->epoch) != 0 ||
        parse_u64(a + i + 1, n - i - 1, &p->off) != 0)
        return -1;
    return 0;
}

static void put_pos_field(FILE *f, const char *name, const hxq_pos *p)
{
    fprintf(f, "{\"%s\": \"%llu:%llu\"}\n", name, (unsigned long long)p->epoch,
            (unsigned long long)p->off);
}

/* feed [POS]: JSON lines; {"start": POS} first when from the epoch's
 * start (the consumer starts again from nothing), then each change, and
 * {"end": POS} after each unit. */
static int cmd_feed(cli *c, const char *posarg)
{
    hxq_feed *f = NULL;
    hxq_change ch;
    hxq_pos p;
    hxq_status s;
    if (posarg && parse_pos(posarg, strlen(posarg), &p) != 0)
        return usage(c, "a position is EPOCH:OFFSET");
    s = hxq_feed_open(c->db, posarg ? &p : NULL, &f);
    if (s == HXQ_E_STALE) {
        fprintf(c->err, "hxql: feed: %s: the database was compacted since; feed it from "
                        "the start (no position), which apply takes as a full copy\n",
                hxq_status_str(s));
        return 1;
    }
    if (s != HXQ_OK)
        return fail(c, "feed", s);
    if (!posarg) {
        hxq_feed_pos(f, &p);
        put_pos_field(c->out, "start", &p);
    }
    while ((s = hxq_feed_next(f, &ch)) == HXQ_OK) {
        fprintf(c->out, "{\"op\": \"%s\", ", ch.op == HXQ_CHANGE_PUT ? "put" : "del");
        put_field(c->out, "k", (const unsigned char *)ch.key, ch.klen);
        if (ch.op == HXQ_CHANGE_PUT) {
            unsigned char *v = (unsigned char *)malloc(ch.vlen ? ch.vlen : 1);
            uint32_t vl = 0;
            if (!v) {
                hxq_feed_close(f);
                return fail(c, "feed", HXQ_E_NOMEM);
            }
            s = hxq_feed_value(f, v, ch.vlen, &vl);
            if (s != HXQ_OK) {
                free(v);
                break;
            }
            fputs(", ", c->out);
            put_field(c->out, "v", v, vl);
            free(v);
            if (ch.expires)
                fprintf(c->out, ", \"expires\": %llu", (unsigned long long)ch.expires);
        }
        fputs("}\n", c->out);
        if (ch.last) {
            hxq_feed_pos(f, &p);
            put_pos_field(c->out, "end", &p);
        }
    }
    hxq_feed_close(f);
    return s == HXQ_NOT_FOUND ? 0 : fail(c, "feed", s);
}

/* A line of a feed: which kind (0 a change, 1 start, 2 end), and its
 * parts (k and v malloc'd). 0, or -1. */
static int parse_feed_line(const char *line, size_t n, int *kind, int *op, bytes *k,
                           bytes *v, hxq_pos *pos, uint64_t *exp)
{
    jp p;
    int have_op = 0, have_k = 0, have_v = 0, have_e = 0;
    *exp = 0;
    p.s = line;
    p.n = n;
    p.i = 0;
    k->p = v->p = NULL;
    k->n = v->n = 0;
    *kind = -1;
    if (!lit(&p, '{'))
        return -1;
    do {
        bytes name, val;
        int is64;
        val.p = NULL;
        if (json_string(&p, &name) != 0) {
            free(name.p);
            return -1;
        }
        if (name.n == 7 && memcmp(name.p, "expires", 7) == 0 && !have_e && *kind < 0) {
            free(name.p); /* a put's expiry: a number */
            if (!lit(&p, ':') || json_u64(&p, exp) != 0)
                return -1;
            have_e = 1;
            continue;
        }
        if (!lit(&p, ':') || json_string(&p, &val) != 0) {
            free(name.p);
            free(val.p);
            return -1;
        }
#define NAME_IS(t) (name.n == sizeof(t) - 1 && memcmp(name.p, t, sizeof(t) - 1) == 0)
        is64 = NAME_IS("k64") || NAME_IS("v64");
        if ((NAME_IS("start") || NAME_IS("end")) && *kind < 0 && !have_op) {
            *kind = NAME_IS("start") ? 1 : 2;
            if (parse_pos((const char *)val.p, val.n, pos) != 0)
                *kind = -2;
            free(val.p);
        } else if (NAME_IS("op") && !have_op && *kind < 0) {
            have_op = 1;
            *op = val.n == 3 && memcmp(val.p, "put", 3) == 0   ? HXQ_CHANGE_PUT
                  : val.n == 3 && memcmp(val.p, "del", 3) == 0 ? HXQ_CHANGE_DELETE
                                                               : 0;
            free(val.p);
        } else if ((NAME_IS("k") || NAME_IS("k64")) && !have_k && *kind < 0) {
            have_k = 1;
            *k = val;
            if (is64 && unbase64(k) != 0)
                *kind = -2;
        } else if ((NAME_IS("v") || NAME_IS("v64")) && !have_v && *kind < 0) {
            have_v = 1;
            *v = val;
            if (is64 && unbase64(v) != 0)
                *kind = -2;
        } else {
            free(val.p);
            free(name.p);
            return -1;
        }
#undef NAME_IS
        free(name.p);
        if (*kind == -2)
            return -1;
    } while (lit(&p, ','));
    if (!lit(&p, '}'))
        return -1;
    ws(&p);
    if (p.i != p.n)
        return -1;
    if (*kind > 0)
        return have_op || have_k || have_v || have_e ? -1 : 0;
    *kind = 0;
    if (!have_op || !*op || !have_k || (*op == HXQ_CHANGE_PUT) != have_v ||
        (have_e && *op != HXQ_CHANGE_PUT))
        return -1;
    return 0;
}

typedef struct units
{
    hxq_change *ch;
    size_t n, cap;
} units;

static void units_clear(units *u)
{
    size_t i;
    for (i = 0; i < u->n; i++) {
        free((void *)u->ch[i].key);
        free((void *)u->ch[i].val);
    }
    u->n = 0;
}

/* apply: a feed's lines from standard input, each unit applied with its
 * end position (after {"start": ...}, the first one empties the replica
 * first). A unit cut short at the end of the input is left out. */
static int cmd_apply(cli *c)
{
    char *line = NULL;
    size_t cap = 0, len = 0;
    long lineno = 0, applied = 0;
    units u;
    hxq_pos start;
    int reset = 0, r, kind, op = 0, bad = 0;
    hxq_status s = HXQ_OK;
    memset(&u, 0, sizeof u);
    while (!bad && (r = read_line(c->in, &line, &cap, &len)) == 1) {
        bytes k, v;
        hxq_pos pos;
        uint64_t exp = 0;
        lineno++;
        if (len == 0)
            continue;
        if (parse_feed_line(line, len, &kind, &op, &k, &v, &pos, &exp) != 0) {
            free(k.p);
            free(v.p);
            fprintf(c->err, "hxql: apply: line %ld: not a line of a feed\n", lineno);
            bad = 1;
            break;
        }
        if (kind == 1) { /* a full copy: the first unit empties the replica */
            if (u.n) {
                fprintf(c->err, "hxql: apply: line %ld: a start inside a unit\n", lineno);
                bad = 1;
                break;
            }
            reset = 1;
            start = pos;
        } else if (kind == 2) {
            s = hxq_apply(c->db, u.ch, u.n, &pos, reset ? HXQ_APPLY_RESET : 0);
            units_clear(&u);
            if (s != HXQ_OK) {
                fprintf(c->err, "hxql: apply: line %ld: %s%s\n", lineno, hxq_status_str(s),
                        s == HXQ_E_STALE ? ": the replica is of another epoch; apply a feed "
                                           "from the start (no position)"
                                         : "");
                bad = 1;
                break;
            }
            reset = 0;
            applied++;
        } else {
            if (u.n == u.cap) {
                size_t nc = u.cap ? u.cap * 2 : 16;
                hxq_change *p = (hxq_change *)realloc(u.ch, nc * sizeof *p);
                if (!p) {
                    free(k.p);
                    free(v.p);
                    s = HXQ_E_NOMEM;
                    bad = 1;
                    fprintf(c->err, "hxql: apply: %s\n", hxq_status_str(s));
                    break;
                }
                u.ch = p;
                u.cap = nc;
            }
            memset(&u.ch[u.n], 0, sizeof u.ch[u.n]);
            u.ch[u.n].op = op;
            u.ch[u.n].key = k.p;
            u.ch[u.n].klen = (uint32_t)k.n;
            u.ch[u.n].val = v.p;
            u.ch[u.n].vlen = (uint32_t)v.n;
            u.ch[u.n].expires = exp;
            u.n++;
        }
    }
    free(line);
    if (!bad && u.n)
        fprintf(c->err, "hxql: apply: the input ends inside a unit: left out\n");
    if (!bad && reset) { /* a full copy of nothing: empty all the same */
        s = hxq_apply(c->db, NULL, 0, &start, HXQ_APPLY_RESET);
        if (s != HXQ_OK) {
            fprintf(c->err, "hxql: apply: %s\n", hxq_status_str(s));
            bad = 1;
        }
    }
    units_clear(&u);
    free(u.ch);
    if (bad)
        return 1;
    fprintf(c->out, "applied %ld units\n", applied);
    return 0;
}

static int cmd_replica_pos(cli *c)
{
    hxq_pos p;
    hxq_status s = hxq_replica_pos(c->db, &p);
    if (s == HXQ_NOT_FOUND)
        return 0; /* none: nothing printed, so `feed $(... replica-pos)` feeds it all */
    if (s != HXQ_OK)
        return fail(c, "replica-pos", s);
    fprintf(c->out, "%llu:%llu\n", (unsigned long long)p.epoch, (unsigned long long)p.off);
    return 0;
}

/* ---- the command line ------------------------------------------------------------ */

typedef struct command
{
    const char *name;
    int min, max; /* arguments */
    int writes;   /* opens writable (and creates, for 2) */
    int docs;     /* attaches a docs handle (when built with documents) */
} command;

static const command commands[] = {
    { "info", 0, 0, 0, 1 },        { "check", 0, 0, 0, 0 },     { "get", 1, 1, 0, 0 },
    { "put", 2, 2, 2, 0 },         { "delete", 1, 1, 1, 0 },    { "keys", 0, 1, 0, 0 },
    { "range", 2, 2, 0, 0 },
    { "dump", 0, 0, 0, 0 },        { "load", 0, 0, 2, 0 },      { "compact", 0, 1, 1, 1 },
    { "checkpoint", 0, 0, 1, 1 },  { "purge", 0, 0, 1, 1 },      { "namespaces", 0, 0, 0, 0 },  { "sync", 0, 0, 1, 0 },      { "backup", 1, 1, 1, 1 },
    { "feed", 0, 1, 0, 0 },        { "apply", 0, 0, 2, 0 },     { "replica-pos", 0, 0, 0, 0 },
    { "encrypt", 0, 0, 1, 1 },     { "decrypt", 0, 0, 1, 1 },   { "rekey", 0, 0, 1, 1 },
#ifdef HXQ_ENABLE_DOCS
    { "collections", 0, 0, 0, 1 }, { "find", 1, 2, 0, 1 },      { "doc-get", 2, 2, 0, 1 },
    { "doc-put", 3, 3, 2, 1 },     { "doc-insert", 2, 2, 2, 1 }, { "doc-delete", 2, 2, 1, 1 },
    { "index-create", 2, 2, 2, 1 }, { "index-drop", 2, 2, 1, 1 }, { "export", 1, 1, 0, 1 },
    { "import", 1, 1, 2, 1 },       { "update", 2, 2, 1, 1 },
    { "explain", 1, 2, 0, 1 },
#endif
};

static int is(const cli *c, const char *name)
{
    return strcmp(c->cmd, name) == 0;
}

/* --key-file FILE: 32 bytes, or 64 hex digits (and white space after). 0,
 * or 1 with the reason printed. */
static int read_key(cli *c, const char *file, hxq_crypto *k)
{
    unsigned char buf[160];
    size_t n, i;
    FILE *f = fopen(file, "rb");
    if (!f) {
        fprintf(c->err, "hxql: %s: cannot be read\n", file);
        return 1;
    }
    n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    memset(k, 0, sizeof *k);
    k->random = hxq_random_os;
    if (n == 32) {
        memcpy(k->key, buf, 32);
        memset(buf, 0, sizeof buf);
        return 0;
    }
    while (n > 64 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ' ||
                      buf[n - 1] == '\t'))
        n--;
    for (i = 0; n == 64 && i < 32; i++) {
        int hi = hexval(buf[2 * i]), lo = hexval(buf[2 * i + 1]);
        if (hi < 0 || lo < 0)
            break;
        k->key[i] = (uint8_t)(hi * 16 + lo);
    }
    memset(buf, 0, sizeof buf);
    if (n == 64 && i == 32)
        return 0;
    memset(k, 0, sizeof *k);
    fprintf(c->err, "hxql: %s: not a key (32 bytes, or 64 hex digits)\n", file);
    return 1;
}

static void wipe_keys(cli *c)
{
    volatile unsigned char *p = (volatile unsigned char *)&c->key;
    size_t i;
    for (i = 0; i < sizeof c->key; i++)
        p[i] = 0;
    p = (volatile unsigned char *)&c->new_key;
    for (i = 0; i < sizeof c->new_key; i++)
        p[i] = 0;
}

/* The key options against the command: 0, or the exit status. */
static int key_options(cli *c, const char *cmd)
{
    int r = 0;
    if ((strcmp(cmd, "encrypt") == 0 || strcmp(cmd, "decrypt") == 0 ||
         strcmp(cmd, "rekey") == 0) &&
        !c->has_key)
        r = usage(c, "encrypt, decrypt and rekey need --key-file");
    else if (strcmp(cmd, "rekey") == 0 && !c->has_new)
        r = usage(c, "rekey needs --new-key-file");
    else if (c->has_new && strcmp(cmd, "rekey") != 0)
        r = usage(c, "--new-key-file is for rekey");
    if (r)
        wipe_keys(c);
    return r;
}

static int run_command(cli *c, char **args, int nargs)
{
    hxq_status s;
    if (is(c, "info"))
        return cmd_info(c);
    if (is(c, "check"))
        return cmd_check(c);
    if (is(c, "get"))
        return cmd_get(c, args[0]);
    if (is(c, "put"))
        return cmd_put(c, args[0], args[1]);
    if (is(c, "delete"))
        return cmd_delete(c, args[0]);
    if (is(c, "keys"))
        return cmd_keys(c, nargs ? args[0] : NULL);
    if (is(c, "dump"))
        return each_key(c, NULL, NULL, NULL, dump_line);
    if (is(c, "range"))
        return cmd_range(c, args[0], args[1]);
    if (is(c, "load"))
        return cmd_load(c);
    if (is(c, "compact"))
        return cmd_compact(c, nargs ? args[0] : NULL);
    if (is(c, "encrypt") || is(c, "decrypt") || is(c, "rekey")) {
        s = hxq_compact_crypto(c->db, is(c, "encrypt") ? &c->key
                                      : is(c, "rekey") ? &c->new_key
                                                       : NULL);
        return s == HXQ_OK ? cmd_compact(c, NULL) : fail(c, c->cmd, s);
    }
    if (is(c, "checkpoint"))
        return cmd_checkpoint(c);
    if (is(c, "sync"))
        return (s = hxq_sync(c->db)) == HXQ_OK ? 0 : fail(c, "sync", s);
    if (is(c, "feed"))
        return cmd_feed(c, nargs ? args[0] : NULL);
    if (is(c, "apply"))
        return cmd_apply(c);
    if (is(c, "replica-pos"))
        return cmd_replica_pos(c);
    if (is(c, "backup"))
        return cmd_backup(c, args[0]);
    if (is(c, "purge"))
        return cmd_purge(c);
    if (is(c, "namespaces"))
        return cmd_namespaces(c);
#ifdef HXQ_ENABLE_DOCS
    if (is(c, "collections"))
        return list_collections(c, "");
    if (is(c, "find") || is(c, "export"))
        return cmd_find(c, args[0], nargs > 1 ? args[1] : NULL);
    if (is(c, "doc-get"))
        return cmd_doc_get(c, args[0], args[1]);
    if (is(c, "doc-put"))
        return cmd_doc_put(c, args[0], args[1], args[2]);
    if (is(c, "doc-insert"))
        return cmd_doc_insert(c, args[0], args[1]);
    if (is(c, "doc-delete"))
        return cmd_doc_delete(c, args[0], args[1]);
    if (is(c, "index-create")) {
        s = c->unique ? hxq_index_create_unique(c->docs, args[0], args[1])
                      : hxq_index_create(c->docs, args[0], args[1]);
        if (s == HXQ_E_FORMAT)
            fprintf(c->err, "hxql: index-create: an index of several paths, a unique one "
                            "(9.0) or one of [*] (10.0) needs a newer format: compact it "
                            "with --compound first (an expression, or a filter: 12.0, "
                            "--format 12)\n");
        return s == HXQ_OK ? 0 : fail(c, "index-create", s);
    }
    if (is(c, "index-drop"))
        return (s = hxq_index_drop(c->docs, args[0], args[1])) == HXQ_OK
                   ? 0
                   : fail(c, "index-drop", s);
    if (is(c, "update"))
        return cmd_update(c, args[0], args[1]);
    if (is(c, "explain"))
        return cmd_explain(c, args[0], nargs > 1 ? args[1] : NULL);
    if (is(c, "import"))
        return cmd_import(c, args[0]);
#endif
    return usage(c, "unknown command");
}

int hxql_main(int argc, char **argv, FILE *in, FILE *out, FILE *err)
{
    cli c;
    const command *cmd = NULL;
    char **args;
    int i, nargs, r;
    uint32_t flags;
    hxq_status s;

    memset(&c, 0, sizeof c);
    c.in = in;
    c.out = out;
    c.err = err;
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1] == '-'; i++) {
        if (strcmp(argv[i], "--readonly") == 0)
            c.readonly = 1;
        else if (strcmp(argv[i], "--reverse") == 0)
            c.reverse = 1;
        else if (strcmp(argv[i], "--compress") == 0) {
            uint64_t n;
            if (i + 1 >= argc || parse_number(argv[i + 1], &n) != 0 || n == 0 ||
                n > 0xFFFFFFFFu)
                return usage(&c, "--compress takes the length from which values are compressed");
            c.compress_min = (uint32_t)n;
            i++;
        }
        else if (strcmp(argv[i], "--clock") == 0)
            c.clock = 1;
        else if (strcmp(argv[i], "--save-indexes") == 0)
            c.save_ix = 1;
        else if (strcmp(argv[i], "--compound") == 0)
            c.compound = 1;
        else if (strcmp(argv[i], "--format") == 0) {
            uint64_t n;
            if (i + 1 >= argc || parse_number(argv[i + 1], &n) != 0 || n < 4 || n > 13)
                return usage(&c, "--format takes a format's number, 4 to 13");
            c.format = (uint32_t)n;
            i++;
        }
        else if (strcmp(argv[i], "--unique") == 0)
            c.unique = 1;
        else if (strcmp(argv[i], "--json") == 0)
            c.json = 1;
        else if (strcmp(argv[i], "--upsert") == 0)
            c.upsert = 1;
        else if (strcmp(argv[i], "--id") == 0) {
            if (i + 1 >= argc)
                return usage(&c, "--id takes a document's id");
            c.id = argv[++i];
        }
        else if (strcmp(argv[i], "--ns") == 0) {
            if (i + 1 >= argc || !argv[i + 1][0])
                return usage(&c, "--ns takes a namespace's name");
            c.ns = argv[++i];
        }
        else if (strcmp(argv[i], "--now") == 0 || strcmp(argv[i], "--expires") == 0 ||
                 strcmp(argv[i], "--ttl") == 0) {
            uint64_t n;
            if (i + 1 >= argc || parse_number(argv[i + 1], &n) != 0)
                return usage(&c, "--now, --expires and --ttl take a number of seconds");
            if (argv[i][2] == 'n') {
                c.fixed = 1;
                c.now = n;
            } else {
                if (c.expiry)
                    return usage(&c, "--expires or --ttl, not both");
                c.expiry = argv[i][2] == 'e' ? 1 : 2;
                c.exp_arg = n;
            }
            c.clock = 1;
            i++;
        }
        else if (strcmp(argv[i], "--shared") == 0)
            c.shared = 1;
        else if (strcmp(argv[i], "--key-file") == 0 || strcmp(argv[i], "--new-key-file") == 0) {
            int nw = argv[i][2] == 'n';
            if (i + 1 >= argc)
                return usage(&c, "--key-file and --new-key-file take a file");
            if (read_key(&c, argv[i + 1], nw ? &c.new_key : &c.key) != 0) {
                wipe_keys(&c);
                return 1;
            }
            *(nw ? &c.has_new : &c.has_key) = 1;
            i++;
        }
        else if (strcmp(argv[i], "--flash") == 0) {
            uint64_t b;
            if (i + 1 >= argc || parse_number(argv[i + 1], &b) != 0 || b == 0 ||
                b > 0x40000000u)
                return usage(&c, "--flash takes a block size in bytes");
            c.img.block = (uint32_t)b;
            i++;
        } else if (strcmp(argv[i], "--help") == 0) {
            fputs(USAGE_HEAD, out);
            fputs(USAGE_DOCS, out);
            fputs(USAGE_TAIL, out);
            return 0;
        } else
            return usage(&c, "unknown option");
    }
    r = key_options(&c, argc - i >= 2 ? argv[i + 1] : "");
    if (r)
        return r;
    if ((c.format == 11 || c.format == 13) && !c.has_key)
        return usage(&c, "formats 11 and 13 are encrypted: they need --key-file");
    if (c.readonly && c.shared)
        return usage(&c, "--readonly or --shared, not both");
    if (c.shared && c.img.block)
        return usage(&c, "--shared is for files, not flash images");
    if (argc - i < 2)
        return usage(&c, NULL);
    c.path = argv[i];
    c.cmd = argv[i + 1];
    args = argv + i + 2;
    nargs = argc - i - 2;
    for (i = 0; i < (int)(sizeof commands / sizeof commands[0]); i++)
        if (strcmp(commands[i].name, c.cmd) == 0)
            cmd = &commands[i];
    if (!cmd)
        return usage(&c, "unknown command");
    if (nargs < cmd->min || nargs > cmd->max)
        return usage(&c, "wrong number of arguments");

    flags = cmd->writes == 2 ? HXQ_OPEN_CREATE : cmd->writes ? 0 : HXQ_OPEN_READONLY;
    if (c.upsert) /* (update --id, checked below: as doc-put) */
        flags = HXQ_OPEN_CREATE;
    if (is(&c, "check"))
        flags |= HXQ_OPEN_CHECK_ALL;
    if ((c.id || c.upsert) && !is(&c, "update"))
        return usage(&c, "--id and --upsert are for update");
    if (c.json && !is(&c, "explain"))
        return usage(&c, "--json is for explain");
    if (c.upsert && !c.id)
        return usage(&c, "--upsert needs --id");
    if (c.ns && !is(&c, "get") && !is(&c, "put") && !is(&c, "delete") && !is(&c, "keys") &&
        !is(&c, "range") && !is(&c, "dump") && !is(&c, "load"))
        return usage(&c, "--ns is for get, put, delete, keys, range, dump and load");
    r = open_db(&c, flags);
    if (r)
        return r;
    if (c.ns && (s = hxq_ns_open(c.db, c.ns, &c.nsh)) != HXQ_OK) {
        r = fail(&c, c.ns, s);
        hxq_close(c.db);
        if (c.img.f)
            fclose(c.img.f);
        return r;
    }
#ifdef HXQ_ENABLE_DOCS
    if (cmd->docs && (s = hxq_docs_open(c.db, &c.docs)) != HXQ_OK)
        r = fail(&c, "documents", s);
#endif
    if (!r)
        r = run_command(&c, args, nargs);
#ifdef HXQ_ENABLE_DOCS
    s = hxq_docs_close(c.docs);
    if (s != HXQ_OK && r == 0)
        r = fail(&c, "close", s);
#endif
    hxq_ns_close(c.nsh);
    s = hxq_close(c.db);
    if (s != HXQ_OK && r == 0)
        r = fail(&c, "close", s);
    if (c.img.f && fclose(c.img.f) != 0 && r == 0)
        r = fail(&c, c.path, HXQ_E_IO);
    wipe_keys(&c);
    return r;
}

#ifndef HXQL_TOOL_NO_MAIN
int main(int argc, char **argv)
{
    return hxql_main(argc, argv, stdin, stdout, stderr);
}
#endif
