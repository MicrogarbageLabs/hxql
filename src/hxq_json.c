/*
 * hxq_json.c - JSON in and out of the documents layer's CBOR, and the
 * number conversions that needs: the shortest exact decimal for a double
 * (exact digits from a small bignum; strtod as the judge of "reads back
 * the same") and strtod that ignores the locale's decimal point.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_doc_internal.h"

#ifdef HXQ_ENABLE_DOCS

#include <locale.h> /* localeconv: strtod wants the locale's decimal point */
#include <stdlib.h> /* strtod */
#include <string.h>

/* ---- strtod, whatever the locale ---------------------------------------------- */

hxq_status hxq__strtod(hxq_mem *mem, const char *text, size_t len, double *out)
{
    char small[64], *buf = small, *end;
    const char *dp = ".";
    struct lconv *lc = localeconv();
    size_t dl, i, k = 0, cap;
    hxq_status s = HXQ_OK;

    if (lc && lc->decimal_point && lc->decimal_point[0])
        dp = lc->decimal_point;
    dl = strlen(dp);
    if (len > ((size_t)-1 - 1) / dl - 1)
        return HXQ_E_NOMEM;
    cap = len * dl + 1; /* every byte could be the point, in theory */
    if (cap > sizeof small) {
        if (!mem)
            return HXQ_E_INVALID;
        buf = (char *)hxq__alloc(mem, cap);
        if (!buf)
            return HXQ_E_NOMEM;
    }
    for (i = 0; i < len; i++) {
        if (text[i] == '.') {
            memcpy(buf + k, dp, dl);
            k += dl;
        } else {
            buf[k++] = text[i];
        }
    }
    buf[k] = 0;
    *out = strtod(buf, &end);
    if (len == 0 || end != buf + k)
        s = HXQ_E_INVALID;
    if (buf != small)
        hxq__free(mem, buf, cap);
    return s;
}

/* ---- the shortest decimal for a double ---------------------------------------------- */

#define BIG_LIMBS 84 /* 2^53 * 5^1074 needs 2547 bits */

typedef struct big
{
    uint32_t d[BIG_LIMBS]; /* little-endian */
    int n;
} big;

static void big_mul(big *b, uint32_t m)
{
    uint64_t carry = 0;
    int i;
    for (i = 0; i < b->n; i++) {
        uint64_t v = (uint64_t)b->d[i] * m + carry;
        b->d[i] = (uint32_t)v;
        carry = v >> 32;
    }
    if (carry)
        b->d[b->n++] = (uint32_t)carry;
}

static void big_shl(big *b, int k)
{
    int w = k / 32, r = k % 32, i;
    if (r) {
        uint32_t carry = 0;
        for (i = 0; i < b->n; i++) {
            uint32_t v = b->d[i];
            b->d[i] = (v << r) | carry;
            carry = v >> (32 - r);
        }
        if (carry)
            b->d[b->n++] = carry;
    }
    if (w) {
        for (i = b->n - 1; i >= 0; i--)
            b->d[i + w] = b->d[i];
        for (i = 0; i < w; i++)
            b->d[i] = 0;
        b->n += w;
    }
}

static uint32_t big_div(big *b, uint32_t m) /* b /= m; the remainder */
{
    uint64_t r = 0;
    int i;
    for (i = b->n - 1; i >= 0; i--) {
        uint64_t v = (r << 32) | b->d[i];
        b->d[i] = (uint32_t)(v / m);
        r = v % m;
    }
    while (b->n > 0 && b->d[b->n - 1] == 0)
        b->n--;
    return (uint32_t)r;
}

/*
 * The exact decimal digits of |d| (finite, not zero), without leading or
 * trailing zeros, into dig; *point: |d| = 0.dig * 10^point. The count.
 */
static int exact_digits(double d, char *dig, int *point)
{
    uint64_t u;
    int E, e, n = 0, i, total;
    uint64_t f;
    big b;
    char chunk[9];

    memcpy(&u, &d, sizeof u);
    E = (int)((u >> 52) & 0x7FF);
    f = u & ((1ull << 52) - 1);
    if (E) {
        f |= 1ull << 52;
        e = E - 1075;
    } else {
        e = -1074;
    }
    b.d[0] = (uint32_t)f;
    b.d[1] = (uint32_t)(f >> 32);
    b.n = b.d[1] ? 2 : 1;
    if (e >= 0) {
        big_shl(&b, e);
    } else { /* f * 2^e = f * 5^-e / 10^-e */
        for (i = -e; i >= 13; i -= 13)
            big_mul(&b, 1220703125u); /* 5^13 */
        for (; i > 0; i--)
            big_mul(&b, 5);
    }
    /* digits, least significant chunk first, then reversed */
    while (b.n > 0) {
        uint32_t r = big_div(&b, 1000000000u);
        for (i = 0; i < 9; i++) {
            chunk[i] = (char)('0' + r % 10);
            r /= 10;
        }
        for (i = 0; i < 9; i++)
            dig[n++] = chunk[i];
    }
    while (n > 0 && dig[n - 1] == '0') /* the leading zeros, reversed */
        n--;
    for (i = 0; i < n / 2; i++) {
        char t = dig[i];
        dig[i] = dig[n - 1 - i];
        dig[n - 1 - i] = t;
    }
    total = n;
    *point = total + (e < 0 ? e : 0);
    while (n > 0 && dig[n - 1] == '0')
        n--;
    return n;
}

/*
 * dig[0..n) cut to p digits, into out: the count; *point moves if a carry
 * adds a digit. mode 0: to the nearest (half to even: the digits are
 * exact); 1: the neighbour on the other side of the nearest. *exact: no
 * digit was dropped (then there is no other side).
 */
static int round_digits(const char *dig, int n, int p, int mode, char *out,
                        int *point, int *exact)
{
    int i, up;
    *exact = n <= p;
    if (n <= p) {
        memcpy(out, dig, (size_t)n);
        return n;
    }
    memcpy(out, dig, (size_t)p);
    if (dig[p] > '5') {
        up = 1;
    } else if (dig[p] < '5') {
        up = 0;
    } else {
        up = 0;
        for (i = p + 1; i < n; i++)
            if (dig[i] != '0')
                up = 1;
        if (!up) /* exactly half: to even */
            up = (out[p - 1] - '0') & 1;
    }
    if (mode == 1)
        up = !up;
    if (up) {
        for (i = p - 1; i >= 0 && out[i] == '9'; i--)
            out[i] = '0';
        if (i < 0) {
            out[0] = '1'; /* 99.9 -> 100: one digit, one place up */
            for (i = 1; i < p; i++)
                out[i] = '0';
            (*point)++;
        } else {
            out[i]++;
        }
    }
    while (p > 1 && out[p - 1] == '0')
        p--;
    return p;
}

/* 0.dig * 10^point as "d.ddde<x>": for strtod. */
static size_t sci(const char *dig, int n, int point, int neg, char *buf)
{
    size_t k = 0;
    int x = point - 1, i;
    char t[8];
    int tn = 0;
    if (neg)
        buf[k++] = '-';
    buf[k++] = dig[0];
    if (n > 1) {
        buf[k++] = '.';
        memcpy(buf + k, dig + 1, (size_t)(n - 1));
        k += (size_t)(n - 1);
    }
    buf[k++] = 'e';
    if (x < 0) {
        buf[k++] = '-';
        x = -x;
    } else {
        buf[k++] = '+';
    }
    do {
        t[tn++] = (char)('0' + x % 10);
        x /= 10;
    } while (x);
    for (i = tn - 1; i >= 0; i--)
        buf[k++] = t[i];
    return k;
}

size_t hxq__dtoa(double d, char *buf)
{
    char dig[800], r[20];
    int n, point, p, rn = 0, neg = d < 0 || (d == 0 && 1 / d < 0);
    size_t k = 0;
    int i;

    if (d == 0) {
        memcpy(buf, neg ? "-0.0" : "0.0", neg ? 4 : 3);
        return neg ? 4u : 3u;
    }
    n = exact_digits(neg ? -d : d, dig, &point);
    /* The fewest digits that read back as d: at each length the nearest
     * decimal, else its neighbour on the other side (an exact tie may round
     * the wrong way for that). 17 significant digits always read back. */
    for (p = 1; p <= 17; p++) {
        int mode, found = 0;
        for (mode = 0; mode < 2 && !found; mode++) {
            char t[40];
            double back = 0;
            int pt = point, exact;
            rn = round_digits(dig, n, p, mode, r, &pt, &exact);
            if (mode == 1 && exact)
                break;
            if (p == 17 ||
                (hxq__strtod(NULL, t, sci(r, rn, pt, neg, t), &back) == HXQ_OK &&
                 back == d)) {
                point = pt;
                found = 1;
            }
        }
        if (found)
            break;
    }
    if (neg)
        buf[k++] = '-';
    if (point > -6 && point <= 21) { /* plain */
        if (point <= 0) {
            buf[k++] = '0';
            buf[k++] = '.';
            for (i = 0; i < -point; i++)
                buf[k++] = '0';
            memcpy(buf + k, r, (size_t)rn);
            k += (size_t)rn;
        } else if (point >= rn) {
            memcpy(buf + k, r, (size_t)rn);
            k += (size_t)rn;
            for (i = rn; i < point; i++)
                buf[k++] = '0';
            buf[k++] = '.';
            buf[k++] = '0';
        } else {
            memcpy(buf + k, r, (size_t)point);
            k += (size_t)point;
            buf[k++] = '.';
            memcpy(buf + k, r + point, (size_t)(rn - point));
            k += (size_t)(rn - point);
        }
        return k;
    }
    return sci(r, rn, point, neg, buf);
}

/* ---- JSON text -> CBOR ------------------------------------------------------------- */

typedef struct jp
{
    hxq_mem *mem;
    const uint8_t *s;
    size_t n, i;
    uint32_t max_depth;
    hxq_buf *out;
    hxq_buf maps;   /* (CBOR offset, JSON offset) per object: for errors */
    size_t err_at;
} jp;

static hxq_status jbad(jp *p, size_t at)
{
    p->err_at = at;
    return HXQ_E_INVALID;
}

static void jws(jp *p)
{
    while (p->i < p->n && (p->s[p->i] == ' ' || p->s[p->i] == '\t' ||
                           p->s[p->i] == '\n' || p->s[p->i] == '\r'))
        p->i++;
}

/* A head with an 8-byte argument, patched once the count is known (the
 * canonical pass shortens it). Its offset. */
static size_t head8(hxq_buf *b, uint8_t major)
{
    static const uint8_t zero[8] = { 0 };
    size_t at = b->n;
    hxq__buf_byte(b, (uint8_t)((major << 5) | 27));
    hxq__buf_put(b, zero, 8);
    return at;
}

static void patch8(hxq_buf *b, size_t at, uint64_t v)
{
    int i;
    if (b->nomem)
        return;
    for (i = 0; i < 8; i++)
        b->p[at + 1 + i] = (uint8_t)(v >> (8 * (7 - i)));
}

static void put_utf8(hxq_buf *b, uint32_t cp)
{
    uint8_t u[4];
    size_t k;
    if (cp < 0x80) {
        u[0] = (uint8_t)cp;
        k = 1;
    } else if (cp < 0x800) {
        u[0] = (uint8_t)(0xC0 | (cp >> 6));
        u[1] = (uint8_t)(0x80 | (cp & 0x3F));
        k = 2;
    } else if (cp < 0x10000) {
        u[0] = (uint8_t)(0xE0 | (cp >> 12));
        u[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        u[2] = (uint8_t)(0x80 | (cp & 0x3F));
        k = 3;
    } else {
        u[0] = (uint8_t)(0xF0 | (cp >> 18));
        u[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
        u[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        u[3] = (uint8_t)(0x80 | (cp & 0x3F));
        k = 4;
    }
    hxq__buf_put(b, u, k);
}

static int hex4(const uint8_t *s, uint32_t *v)
{
    int i;
    *v = 0;
    for (i = 0; i < 4; i++) {
        uint8_t c = s[i];
        *v <<= 4;
        if (c >= '0' && c <= '9')
            *v |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f')
            *v |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            *v |= (uint32_t)(c - 'A' + 10);
        else
            return 0;
    }
    return 1;
}

static hxq_status jstring(jp *p)
{
    size_t start = p->i, head = head8(p->out, 3), body = p->out->n, u;
    p->i++; /* the opening quote */
    for (;;) {
        uint8_t c;
        if (p->i >= p->n)
            return jbad(p, p->n);
        c = p->s[p->i];
        if (c == '"')
            break;
        if (c < 0x20)
            return jbad(p, p->i); /* control characters must be escaped */
        if (c != '\\') {
            hxq__buf_byte(p->out, c);
            p->i++;
            continue;
        }
        if (p->i + 1 >= p->n)
            return jbad(p, p->n);
        c = p->s[p->i + 1];
        p->i += 2;
        switch (c) {
        case '"': case '\\': case '/':
            hxq__buf_byte(p->out, c);
            break;
        case 'b': hxq__buf_byte(p->out, 8); break;
        case 'f': hxq__buf_byte(p->out, 12); break;
        case 'n': hxq__buf_byte(p->out, 10); break;
        case 'r': hxq__buf_byte(p->out, 13); break;
        case 't': hxq__buf_byte(p->out, 9); break;
        case 'u': {
            uint32_t cp, lo;
            size_t at = p->i - 2;
            if (p->n - p->i < 4 || !hex4(p->s + p->i, &cp))
                return jbad(p, at);
            p->i += 4;
            if (cp >= 0xDC00 && cp <= 0xDFFF)
                return jbad(p, at); /* a low surrogate alone */
            if (cp >= 0xD800 && cp <= 0xDBFF) { /* needs its low half */
                if (p->n - p->i < 6 || p->s[p->i] != '\\' || p->s[p->i + 1] != 'u' ||
                    !hex4(p->s + p->i + 2, &lo) || lo < 0xDC00 || lo > 0xDFFF)
                    return jbad(p, at);
                p->i += 6;
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            }
            put_utf8(p->out, cp);
            break;
        }
        default:
            return jbad(p, p->i - 2);
        }
    }
    p->i++; /* the closing quote */
    if (p->out->nomem)
        return HXQ_E_NOMEM;
    u = hxq__utf8_bad(p->out->p + body, p->out->n - body);
    if (u != p->out->n - body)
        return jbad(p, start); /* raw bytes that are not UTF-8 */
    patch8(p->out, head, p->out->n - body);
    return HXQ_OK;
}

static hxq_status jnumber(jp *p)
{
    size_t start = p->i, d0;
    int neg = 0, real = 0;
    const uint8_t *s = p->s;

    if (s[p->i] == '-') {
        neg = 1;
        p->i++;
    }
    d0 = p->i;
    if (p->i >= p->n || s[p->i] < '0' || s[p->i] > '9')
        return jbad(p, p->i);
    if (s[p->i] == '0')
        p->i++;
    else
        while (p->i < p->n && s[p->i] >= '0' && s[p->i] <= '9')
            p->i++;
    if (p->i < p->n && s[p->i] == '.') {
        real = 1;
        p->i++;
        if (p->i >= p->n || s[p->i] < '0' || s[p->i] > '9')
            return jbad(p, p->i);
        while (p->i < p->n && s[p->i] >= '0' && s[p->i] <= '9')
            p->i++;
    }
    if (p->i < p->n && (s[p->i] == 'e' || s[p->i] == 'E')) {
        real = 1;
        p->i++;
        if (p->i < p->n && (s[p->i] == '+' || s[p->i] == '-'))
            p->i++;
        if (p->i >= p->n || s[p->i] < '0' || s[p->i] > '9')
            return jbad(p, p->i);
        while (p->i < p->n && s[p->i] >= '0' && s[p->i] <= '9')
            p->i++;
    }

    if (!real && !(neg && p->i - d0 == 1 && s[d0] == '0')) {
        uint64_t v = 0;
        size_t i;
        int over = 0;
        for (i = d0; i < p->i && !over; i++) {
            uint64_t dgt = (uint64_t)(s[i] - '0');
            if (v > (UINT64_MAX - dgt) / 10)
                over = 1;
            else
                v = v * 10 + dgt;
        }
        if (!over && !neg) {
            uint8_t h[9];
            int k;
            h[0] = 0x1B; /* major 0, 8 bytes: canon shortens it */
            for (k = 0; k < 8; k++)
                h[1 + k] = (uint8_t)(v >> (8 * (7 - k)));
            hxq__buf_put(p->out, h, 9);
            return HXQ_OK;
        }
        if (!over && v <= (uint64_t)INT64_MAX + 1) { /* -1 .. -2^63 */
            uint8_t h[9];
            int k;
            uint64_t a = v - 1;
            h[0] = 0x3B;
            for (k = 0; k < 8; k++)
                h[1 + k] = (uint8_t)(a >> (8 * (7 - k)));
            hxq__buf_put(p->out, h, 9);
            return HXQ_OK;
        }
    }
    { /* a double ("-0" too, to keep its sign) */
        double d;
        uint64_t u;
        uint8_t h[9];
        int k;
        hxq_status st = hxq__strtod(p->mem, (const char *)s + start, p->i - start, &d);
        if (st != HXQ_OK)
            return st == HXQ_E_NOMEM ? st : jbad(p, start);
        if (d - d != 0)
            return jbad(p, start); /* too large: no JSON number is infinite */
        memcpy(&u, &d, sizeof u);
        h[0] = 0xFB;
        for (k = 0; k < 8; k++)
            h[1 + k] = (uint8_t)(u >> (8 * (7 - k)));
        hxq__buf_put(p->out, h, 9);
    }
    return HXQ_OK;
}

static int jword(jp *p, const char *w, size_t n)
{
    if (p->n - p->i < n || memcmp(p->s + p->i, w, n) != 0)
        return 0;
    p->i += n;
    return 1;
}

static hxq_status jvalue(jp *p, uint32_t depth)
{
    hxq_status s;
    uint8_t c;
    jws(p);
    if (p->i >= p->n)
        return jbad(p, p->n);
    c = p->s[p->i];
    if (c == '{' || c == '[') {
        size_t start = p->i, head;
        uint64_t count = 0;
        int obj = c == '{';
        if (depth >= p->max_depth)
            return jbad(p, start);
        head = head8(p->out, obj ? 5 : 4);
        if (obj) {
            size_t pair[2];
            pair[0] = head;
            pair[1] = start;
            hxq__buf_put(&p->maps, pair, sizeof pair);
        }
        p->i++;
        jws(p);
        if (p->i < p->n && p->s[p->i] == (obj ? '}' : ']')) {
            p->i++;
        } else {
            for (;;) {
                if (obj) {
                    jws(p);
                    if (p->i >= p->n || p->s[p->i] != '"')
                        return jbad(p, p->i);
                    s = jstring(p);
                    if (s != HXQ_OK)
                        return s;
                    jws(p);
                    if (p->i >= p->n || p->s[p->i] != ':')
                        return jbad(p, p->i);
                    p->i++;
                }
                s = jvalue(p, depth + 1);
                if (s != HXQ_OK)
                    return s;
                count++;
                jws(p);
                if (p->i < p->n && p->s[p->i] == ',') {
                    p->i++;
                    continue;
                }
                if (p->i < p->n && p->s[p->i] == (obj ? '}' : ']')) {
                    p->i++;
                    break;
                }
                return jbad(p, p->i);
            }
        }
        patch8(p->out, head, count);
    } else if (c == '"') {
        s = jstring(p);
        if (s != HXQ_OK)
            return s;
    } else if (c == '-' || (c >= '0' && c <= '9')) {
        s = jnumber(p);
        if (s != HXQ_OK)
            return s;
    } else if (jword(p, "true", 4)) {
        hxq__buf_byte(p->out, 0xF5);
    } else if (jword(p, "false", 5)) {
        hxq__buf_byte(p->out, 0xF4);
    } else if (jword(p, "null", 4)) {
        hxq__buf_byte(p->out, 0xF6);
    } else {
        return jbad(p, p->i);
    }
    return p->out->nomem || p->maps.nomem ? HXQ_E_NOMEM : HXQ_OK;
}

hxq_status hxq__json_to_cbor(hxq_mem *mem, const char *text, size_t len,
                             uint32_t max_depth, hxq_buf *out, size_t *err_at)
{
    jp p;
    hxq_buf raw;
    hxq_status s;
    size_t at = 0;

    memset(&p, 0, sizeof p);
    p.mem = mem;
    p.s = (const uint8_t *)text;
    p.n = text ? len : 0;
    p.max_depth = max_depth;
    hxq__buf_init(&raw, mem);
    hxq__buf_init(&p.maps, mem);
    p.out = &raw;

    s = jvalue(&p, 0);
    if (s == HXQ_OK) {
        jws(&p);
        if (p.i != p.n)
            s = jbad(&p, p.i); /* something after the value */
    }
    if (s == HXQ_OK) {
        /* The canonical pass sorts keys and finds duplicates: its error
         * offset is in the raw CBOR, mapped back to the object's '{'. */
        s = hxq__cbor_canon(mem, raw.p, raw.n, max_depth, out, &at);
        if (s == HXQ_E_INVALID) {
            size_t i, k = p.maps.n / (2 * sizeof(size_t));
            p.err_at = 0;
            for (i = 0; i < k; i++) {
                size_t pair[2];
                memcpy(pair, p.maps.p + i * sizeof pair, sizeof pair);
                if (pair[0] == at)
                    p.err_at = pair[1];
            }
        }
    }
    hxq__buf_free(&raw);
    hxq__buf_free(&p.maps);
    if (s != HXQ_OK && err_at)
        *err_at = p.err_at;
    return s;
}

/* ---- CBOR -> JSON text ----------------------------------------------------------- */

static void out_uint(hxq_buf *b, uint64_t v)
{
    char t[24];
    int n = 0;
    do {
        t[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n > 0)
        hxq__buf_byte(b, (uint8_t)t[--n]);
}

static void out_string(hxq_buf *b, const uint8_t *s, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    size_t i;
    hxq__buf_byte(b, '"');
    for (i = 0; i < n; i++) {
        uint8_t c = s[i];
        if (c == '"' || c == '\\') {
            hxq__buf_byte(b, '\\');
            hxq__buf_byte(b, c);
        } else if (c >= 0x20) {
            hxq__buf_byte(b, c);
        } else if (c == '\n') {
            hxq__buf_put(b, "\\n", 2);
        } else if (c == '\t') {
            hxq__buf_put(b, "\\t", 2);
        } else if (c == '\r') {
            hxq__buf_put(b, "\\r", 2);
        } else if (c == '\b') {
            hxq__buf_put(b, "\\b", 2);
        } else if (c == '\f') {
            hxq__buf_put(b, "\\f", 2);
        } else {
            uint8_t e[6];
            e[0] = '\\';
            e[1] = 'u';
            e[2] = '0';
            e[3] = '0';
            e[4] = (uint8_t)hex[c >> 4];
            e[5] = (uint8_t)hex[c & 15];
            hxq__buf_put(b, e, 6);
        }
    }
    hxq__buf_byte(b, '"');
}

static void out_base64url(hxq_buf *b, const uint8_t *s, size_t n)
{
    static const char a[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t i;
    hxq__buf_byte(b, '"');
    for (i = 0; i + 2 < n; i += 3) {
        uint32_t v = ((uint32_t)s[i] << 16) | ((uint32_t)s[i + 1] << 8) | s[i + 2];
        hxq__buf_byte(b, (uint8_t)a[v >> 18]);
        hxq__buf_byte(b, (uint8_t)a[(v >> 12) & 63]);
        hxq__buf_byte(b, (uint8_t)a[(v >> 6) & 63]);
        hxq__buf_byte(b, (uint8_t)a[v & 63]);
    }
    if (n - i == 1) {
        uint32_t v = (uint32_t)s[i] << 16;
        hxq__buf_byte(b, (uint8_t)a[v >> 18]);
        hxq__buf_byte(b, (uint8_t)a[(v >> 12) & 63]);
    } else if (n - i == 2) {
        uint32_t v = ((uint32_t)s[i] << 16) | ((uint32_t)s[i + 1] << 8);
        hxq__buf_byte(b, (uint8_t)a[v >> 18]);
        hxq__buf_byte(b, (uint8_t)a[(v >> 12) & 63]);
        hxq__buf_byte(b, (uint8_t)a[(v >> 6) & 63]);
    }
    hxq__buf_byte(b, '"');
}

static hxq_status jout(const uint8_t *p, size_t n, size_t *pos, uint32_t depth,
                       uint32_t max_depth, hxq_buf *b)
{
    hxq_chead h;
    size_t at = *pos;
    uint64_t i;
    hxq_status s;

    if (hxq__cbor_head(p + at, n - at, &h) != HXQ_OK)
        return HXQ_E_INVALID;
    at += h.len;
    switch (h.major) {
    case 0:
        out_uint(b, h.arg);
        break;
    case 1:
        if (h.arg > (uint64_t)INT64_MAX)
            return HXQ_E_INVALID;
        hxq__buf_byte(b, '-');
        out_uint(b, h.arg + 1);
        break;
    case 2:
    case 3:
        if (h.arg > n - at)
            return HXQ_E_INVALID;
        if (h.major == 2) {
            out_base64url(b, p + at, (size_t)h.arg);
        } else {
            if (hxq__utf8_bad(p + at, (size_t)h.arg) != (size_t)h.arg)
                return HXQ_E_INVALID;
            out_string(b, p + at, (size_t)h.arg);
        }
        at += (size_t)h.arg;
        break;
    case 4:
    case 5:
        if (depth >= max_depth || h.arg > n - at)
            return HXQ_E_INVALID;
        hxq__buf_byte(b, h.major == 4 ? '[' : '{');
        for (i = 0; i < h.arg; i++) {
            if (i)
                hxq__buf_byte(b, ',');
            if (h.major == 5) {
                hxq_chead kh;
                if (hxq__cbor_head(p + at, n - at, &kh) != HXQ_OK || kh.major != 3)
                    return HXQ_E_INVALID;
                s = jout(p, n, &at, depth + 1, max_depth, b);
                if (s != HXQ_OK)
                    return s;
                hxq__buf_byte(b, ':');
            }
            s = jout(p, n, &at, depth + 1, max_depth, b);
            if (s != HXQ_OK)
                return s;
        }
        hxq__buf_byte(b, h.major == 4 ? ']' : '}');
        break;
    case 7:
        if (h.ai == 20) {
            hxq__buf_put(b, "false", 5);
        } else if (h.ai == 21) {
            hxq__buf_put(b, "true", 4);
        } else if (h.ai == 22) {
            hxq__buf_put(b, "null", 4);
        } else if (h.ai >= 25 && h.ai <= 27) {
            double d = hxq__cbor_float(&h);
            char t[40];
            if (d - d != 0) /* NaN, infinities: JSON has none */
                hxq__buf_put(b, "null", 4);
            else
                hxq__buf_put(b, t, hxq__dtoa(d, t));
        } else {
            return HXQ_E_INVALID;
        }
        break;
    default:
        return HXQ_E_INVALID;
    }
    *pos = at;
    return b->nomem ? HXQ_E_NOMEM : HXQ_OK;
}

hxq_status hxq__cbor_to_json(hxq_mem *mem, const uint8_t *doc, size_t n,
                             uint32_t max_depth, hxq_buf *out)
{
    size_t pos = 0, mark = out->n;
    hxq_status s;
    (void)mem;
    s = doc ? jout(doc, n, &pos, 0, max_depth, out) : HXQ_E_INVALID;
    if (s == HXQ_OK && pos != n)
        s = HXQ_E_INVALID;
    if (s != HXQ_OK) {
        out->n = mark;
        out->nomem = 0;
    }
    return s;
}

#else
typedef int hxq__json_not_built; /* ISO C wants something in a file */
#endif /* HXQ_ENABLE_DOCS */
