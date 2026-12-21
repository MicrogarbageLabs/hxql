/*
 * hxql.c (tools) - the hxql command-line tool, on hxql's public API only.
 *
 *     hxql [--readonly | --shared] DATABASE COMMAND [ARGUMENTS]
 *
 * Commands: info, check, get KEY, put KEY VALUE, delete KEY,
 * keys [PREFIX], dump, load, compact, checkpoint, sync, backup FILE.
 * Keys and values are given as text, or as x: and hex digits. Output
 * escapes bytes that are not printable ASCII as \xHH (a backslash as \\).
 * dump and load use JSON lines: {"k": ..., "v": ...}, with "k64" / "v64"
 * (base64) for bytes that are not UTF-8. Keys that start with byte 00
 * (documents) are left out of keys and dump.
 *
 * Exit status: 0 success, 1 an hxql error (printed), 2 a usage error.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxql_tool.h"
#include "hxql.h"

#include <stdlib.h>
#include <string.h>

#define USAGE                                                                          \
    "usage: hxql [--readonly | --shared] DATABASE COMMAND [ARGUMENTS]\n"               \
    "commands:\n"                                                                      \
    "  info                  format, keys, sizes, checkpoint\n"                       \
    "  check                 read and check every record and value\n"                 \
    "  get KEY               print a value\n"                                         \
    "  put KEY VALUE         set a value (creates the database)\n"                    \
    "  delete KEY            delete a key\n"                                          \
    "  keys [PREFIX]         list keys\n"                                             \
    "  dump                  every key and value as JSON lines\n"                     \
    "  load                  JSON lines from standard input, in one transaction\n"    \
    "  compact | checkpoint | sync\n"                                                  \
    "  backup FILE           a compacted copy into a new file\n"                      \
    "keys and values: text, or x:HEX\n"

typedef struct cli
{
    FILE *in, *out, *err;
    const char *path, *cmd;
    int readonly, shared;
    hxq_db *db;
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
    fputs(USAGE, c->err);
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
static int parse_kv(const char *line, size_t n, bytes *k, bytes *v)
{
    jp p;
    int have_k = 0, have_v = 0;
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

/* ---- commands ------------------------------------------------------------------- */

static hxq_status open_db(cli *c, uint32_t flags)
{
    hxq_options o;
    hxq_options_init(&o);
    o.flags = flags;
    if (c->shared)
        o.flags = HXQ_OPEN_SHARED;
    else if (c->readonly)
        o.flags = HXQ_OPEN_READONLY | (flags & HXQ_OPEN_CHECK_ALL);
    return hxq_open(c->path, &o, &c->db);
}

static int cmd_info(cli *c)
{
    hxq_stats st;
    hxq_status s = hxq_get_stats(c->db, &st);
    if (s != HXQ_OK)
        return fail(c, "info", s);
    fprintf(c->out, "format %u\n", (unsigned)st.format_major);
    fprintf(c->out, "keys %llu\n", (unsigned long long)st.keys);
    fprintf(c->out, "log bytes %llu\n", (unsigned long long)st.log_bytes);
    fprintf(c->out, "live bytes %llu\n", (unsigned long long)st.live_bytes);
    if (st.checkpoint_at)
        fprintf(c->out, "checkpoint at %llu\n", (unsigned long long)st.checkpoint_at);
    else
        fprintf(c->out, "checkpoint none\n");
    fprintf(c->out, "recovered bytes %llu\n", (unsigned long long)st.recovered_bytes);
    return 0;
}

/* Iterate the plain keys (not 00...), with prefix, calling fn. */
typedef int (*each_fn)(cli *c, const unsigned char *k, uint32_t kl, hxq_iter *it,
                       uint32_t vl);

static int each_key(cli *c, const bytes *prefix, each_fn fn)
{
    hxq_iter *it = NULL;
    const void *k;
    uint32_t kl, vl;
    hxq_status s = hxq_iter_open(c->db, &it);
    int r = 0;
    if (s != HXQ_OK)
        return fail(c, c->cmd, s);
    while ((s = hxq_iter_next(it, &k, &kl, &vl)) == HXQ_OK) {
        const unsigned char *kb = (const unsigned char *)k;
        if (kl && kb[0] == 0)
            continue; /* documents */
        if (prefix && (kl < prefix->n || memcmp(kb, prefix->p, prefix->n) != 0))
            continue;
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
    fputc('{', c->out);
    put_field(c->out, "k", k, kl);
    fputs(", ", c->out);
    put_field(c->out, "v", v, vl);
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
    return 0;
}

static int cmd_get(cli *c, const char *key)
{
    bytes k;
    void *v = NULL;
    uint32_t vl = 0;
    hxq_status s;
    if (arg_bytes(key, &k) != 0)
        return usage(c, "bad key");
    s = hxq_get_alloc(c->db, k.p, (uint32_t)k.n, &v, &vl);
    free(k.p);
    if (s != HXQ_OK)
        return fail(c, "get", s);
    put_escaped(c->out, v, vl);
    fputc('\n', c->out);
    hxq_free(c->db, v);
    return 0;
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
    s = hxq_put(c->db, k.p, (uint32_t)k.n, v.p, (uint32_t)v.n);
    free(k.p);
    free(v.p);
    return s == HXQ_OK ? 0 : fail(c, "put", s);
}

static int cmd_delete(cli *c, const char *key)
{
    bytes k;
    hxq_status s;
    if (arg_bytes(key, &k) != 0)
        return usage(c, "bad key");
    s = hxq_delete(c->db, k.p, (uint32_t)k.n);
    free(k.p);
    return s == HXQ_OK ? 0 : fail(c, "delete", s);
}

static int cmd_keys(cli *c, const char *prefix)
{
    bytes p;
    int r;
    if (!prefix)
        return each_key(c, NULL, print_key);
    if (arg_bytes(prefix, &p) != 0)
        return usage(c, "bad prefix");
    r = each_key(c, &p, print_key);
    free(p.p);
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
        if (parse_kv(line, len, &k, &v) != 0) {
            free(k.p);
            free(v.p);
            fprintf(c->err, "hxql: load: line %ld: not {\"k\": ..., \"v\": ...}\n", lineno);
            hxq_rollback(c->db);
            free(line);
            return 1;
        }
        s = hxq_put(c->db, k.p, (uint32_t)k.n, v.p, (uint32_t)v.n);
        free(k.p);
        free(v.p);
        if (s != HXQ_OK) {
            fprintf(c->err, "hxql: load: line %ld: %s\n", lineno, hxq_status_str(s));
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

static int cmd_backup(cli *c, const char *file)
{
    hxq_storage dst;
    uint64_t size = 1;
    hxq_status s = hxq_storage_file(file, HXQ_OPEN_CREATE, NULL, &dst);
    if (s != HXQ_OK)
        return fail(c, "backup", s);
    if (dst.size(dst.ctx, &size) != 0 || size != 0) {
        dst.close(dst.ctx);
        fprintf(c->err, "hxql: backup: %s is not empty\n", file);
        return 1;
    }
    s = hxq_compact_to(c->db, &dst); /* the handle now uses the copy */
    if (s != HXQ_OK) {
        dst.close(dst.ctx);
        return fail(c, "backup", s);
    }
    fprintf(c->out, "backed up to %s\n", file);
    return 0;
}

/* ---- the command line ------------------------------------------------------------ */

typedef struct command
{
    const char *name;
    int min, max;     /* arguments */
    int writes;       /* opens writable (and creates, for put and load) */
} command;

static const command commands[] = {
    { "info", 0, 0, 0 },       { "check", 0, 0, 0 },       { "get", 1, 1, 0 },
    { "put", 2, 2, 2 },        { "delete", 1, 1, 1 },      { "keys", 0, 1, 0 },
    { "dump", 0, 0, 0 },       { "load", 0, 0, 2 },        { "compact", 0, 0, 1 },
    { "checkpoint", 0, 0, 1 }, { "sync", 0, 0, 1 },        { "backup", 1, 1, 1 },
};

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
        else if (strcmp(argv[i], "--shared") == 0)
            c.shared = 1;
        else if (strcmp(argv[i], "--help") == 0) {
            fputs(USAGE, out);
            return 0;
        } else
            return usage(&c, "unknown option");
    }
    if (c.readonly && c.shared)
        return usage(&c, "--readonly or --shared, not both");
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
    if (strcmp(c.cmd, "check") == 0)
        flags |= HXQ_OPEN_CHECK_ALL;
    s = open_db(&c, flags);
    if (s != HXQ_OK)
        return fail(&c, c.path, s);

    if (strcmp(c.cmd, "info") == 0)
        r = cmd_info(&c);
    else if (strcmp(c.cmd, "check") == 0)
        r = cmd_check(&c);
    else if (strcmp(c.cmd, "get") == 0)
        r = cmd_get(&c, args[0]);
    else if (strcmp(c.cmd, "put") == 0)
        r = cmd_put(&c, args[0], args[1]);
    else if (strcmp(c.cmd, "delete") == 0)
        r = cmd_delete(&c, args[0]);
    else if (strcmp(c.cmd, "keys") == 0)
        r = cmd_keys(&c, nargs ? args[0] : NULL);
    else if (strcmp(c.cmd, "dump") == 0)
        r = each_key(&c, NULL, dump_line);
    else if (strcmp(c.cmd, "load") == 0)
        r = cmd_load(&c);
    else if (strcmp(c.cmd, "compact") == 0)
        r = (s = hxq_compact(c.db)) == HXQ_OK ? 0 : fail(&c, "compact", s);
    else if (strcmp(c.cmd, "checkpoint") == 0)
        r = (s = hxq_checkpoint(c.db)) == HXQ_OK ? 0 : fail(&c, "checkpoint", s);
    else if (strcmp(c.cmd, "sync") == 0)
        r = (s = hxq_sync(c.db)) == HXQ_OK ? 0 : fail(&c, "sync", s);
    else
        r = cmd_backup(&c, args[0]);

    s = hxq_close(c.db);
    if (s != HXQ_OK && r == 0)
        r = fail(&c, "close", s);
    return r;
}

#ifndef HXQL_TOOL_NO_MAIN
int main(int argc, char **argv)
{
    return hxql_main(argc, argv, stdin, stdout, stderr);
}
#endif
