/*
 * hxq_ql.c - the query language (Phase 3): text to the same filter tree,
 * order, limit and offset that the builders make. The grammar and its
 * meaning are in docs/QUERY.md.
 *
 * A recursive-descent parser straight over the bytes (no token list).
 * The aggregate clauses' words (group, select, as, count...) are not
 * reserved: each is one only where a filter could not go on, so every
 * query that parsed before they came means what it meant.
 * String and number literals are JSON's, read by the JSON reader, so they
 * mean in a query exactly what they mean in a document. Nesting (brackets
 * and `not`) is limited to HXQ_QUERY_MAX_DEPTH, which bounds the
 * recursion whatever the text.
 *
 * Public domain (CC0). No warranty.
 */
#include "hxq_doc_internal.h"

#ifdef HXQ_ENABLE_DOCS

#include <string.h>

/* An operand as read: a literal (CBOR at lit[off..off+len)) or a
 * parameter. Turned into hxq_values once the literals stop moving. */
typedef struct operand
{
    uint32_t param;
    size_t off, len;
} operand;

typedef struct ql
{
    hxq_query *q;
    hxq_mem *mem;
    const uint8_t *s;
    size_t n, i;
    size_t err_at;
    const char *msg;
    uint32_t depth;
    uint32_t params; /* the highest parameter so far */
    hxq_buf lit;     /* literals, as CBOR */
    hxq_buf ops;     /* operands of the leaf being read */
    hxq_buf vals;    /* the same as hxq_values */
    hxq_buf ord_at;  /* where each order key began (size_t each) */
    hxq_buf fld_at;  /* where each plain select item began (size_t each) */
    hxq_buf leaf_at; /* having's leaves: the node, then where its path began */
    int in_having;
} ql;

/* ---- errors ------------------------------------------------------------------------- */

static hxq_status bad(ql *p, size_t at, const char *msg)
{
    p->err_at = at;
    p->msg = msg;
    return HXQ_E_SYNTAX;
}

/* A builder failed: say why. */
static hxq_status built(ql *p, size_t at, size_t path_at, size_t path_err)
{
    hxq_status s = hxq_query_status(p->q);
    if (s == HXQ_E_NOMEM)
        return s;
    if (s == HXQ_E_TOO_LARGE)
        return bad(p, at, "nested too deep");
    return bad(p, path_at + path_err, "bad path");
}

/* ---- characters ---------------------------------------------------------------------- */

static void ws(ql *p)
{
    while (p->i < p->n && (p->s[p->i] == ' ' || p->s[p->i] == '\t' ||
                           p->s[p->i] == '\n' || p->s[p->i] == '\r'))
        p->i++;
}

/* A byte of an unquoted name (as paths have them). */
static int name_byte(uint8_t c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '$' || c == '-' ||
           c >= 0x80;
}

/* Is the word at i the keyword kw (any case), standing alone? */
static int word_at(const ql *p, size_t i, const char *kw)
{
    size_t k = 0;
    while (kw[k]) {
        uint8_t c;
        if (i + k >= p->n)
            return 0;
        c = p->s[i + k];
        if (c >= 'A' && c <= 'Z')
            c = (uint8_t)(c + 32);
        if (c != (uint8_t)kw[k])
            return 0;
        k++;
    }
    return i + k == p->n || !name_byte(p->s[i + k]);
}

/* Skip blanks, then take the keyword if it is there. */
static int keyword(ql *p, const char *kw)
{
    ws(p);
    if (!word_at(p, p->i, kw))
        return 0;
    p->i += strlen(kw);
    return 1;
}

static int punct(ql *p, char c)
{
    ws(p);
    if (p->i < p->n && p->s[p->i] == (uint8_t)c) {
        p->i++;
        return 1;
    }
    return 0;
}

/* The offset of the next token after the word at i (len bytes). */
static size_t after_word(const ql *p, size_t i, size_t len)
{
    i += len;
    while (i < p->n && (p->s[i] == ' ' || p->s[i] == '\t' || p->s[i] == '\n' ||
                        p->s[i] == '\r'))
        i++;
    return i;
}

static const char *const agg_words[] = { "count", "sum", "min", "max", "avg", NULL };

/* An aggregate's word at i, followed by '(': which (-1: none). */
static int agg_at(const ql *p, size_t i)
{
    int k;
    for (k = 0; agg_words[k]; k++)
        if (word_at(p, i, agg_words[k])) {
            size_t j = after_word(p, i, strlen(agg_words[k]));
            return j < p->n && p->s[j] == '(' ? k : -1;
        }
    return -1;
}

/* Does a clause begin at i? order, limit, offset; group by; select and an
 * aggregate (which no filter can begin with). */
static int clause_at(const ql *p, size_t i)
{
    if (word_at(p, i, "order") || word_at(p, i, "limit") || word_at(p, i, "offset"))
        return 1;
    if (word_at(p, i, "group"))
        return word_at(p, after_word(p, i, 5), "by");
    if (word_at(p, i, "select")) { /* unless a filter's path: select = 1, select.x */
        size_t j = after_word(p, i, 6);
        uint8_t c;
        if (i + 6 < p->n && (p->s[i + 6] == '.' || p->s[i + 6] == '['))
            return 0;
        if (j >= p->n)
            return 0;
        c = p->s[j];
        return c != '=' && c != '!' && c != '<' && c != '>' && !word_at(p, j, "in");
    }
    return 0;
}

static const char *const reserved[] = {
    "and", "or", "not", "in", "exists", "order", "by", "asc", "desc",
    "limit", "offset", NULL
};

/* ---- paths ------------------------------------------------------------------------------ */

/* The extent of a path at i (the path parser judges it): *start, *len. */
static hxq_status path_span(ql *p, size_t *start, size_t *len)
{
    size_t i;
    int k;
    ws(p);
    i = p->i;
    *start = i;
    if (i >= p->n)
        return bad(p, i, "expected a path");
    for (k = 0; reserved[k]; k++)
        if (word_at(p, i, reserved[k]))
            return bad(p, i, "a keyword is not a field name: quote it");
    if (p->s[i] != '"' && p->s[i] != '[' && !name_byte(p->s[i]))
        return bad(p, i, "expected a path");
    for (;;) {
        if (i < p->n && p->s[i] == '"') { /* a quoted name, \" and \\ inside */
            i++;
            while (i < p->n && p->s[i] != '"')
                i += p->s[i] == '\\' && i + 1 < p->n ? 2 : 1;
            if (i >= p->n)
                return bad(p, *start, "unterminated name");
            i++;
        } else {
            while (i < p->n && name_byte(p->s[i]))
                i++;
        }
        while (i < p->n && p->s[i] == '[') { /* indexes */
            while (i < p->n && p->s[i] != ']')
                i++;
            if (i >= p->n)
                return bad(p, *start, "unterminated index");
            i++;
        }
        if (i < p->n && p->s[i] == '.') {
            i++;
            continue;
        }
        break;
    }
    *len = i - *start;
    p->i = i;
    return HXQ_OK;
}

/* ---- literals ------------------------------------------------------------------------------ */

static void lit_head(hxq_buf *b, uint8_t major, uint64_t arg)
{
    uint8_t h[9];
    int k = arg < 24 ? 0 : arg <= 0xFF ? 1 : arg <= 0xFFFF ? 2
          : arg <= 0xFFFFFFFFu ? 4 : 8, i;
    h[0] = (uint8_t)((major << 5) | (k == 0 ? arg : k == 1 ? 24 : k == 2 ? 25
                                                  : k == 4 ? 26 : 27));
    for (i = 0; i < k; i++)
        h[1 + i] = (uint8_t)(arg >> (8 * (k - 1 - i)));
    hxq__buf_put(b, h, 1 + (size_t)k);
}

static int hexdig(uint8_t c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static hxq_status add_op(ql *p, uint32_t param, size_t off)
{
    operand o;
    o.param = param;
    o.off = off;
    o.len = p->lit.n - off;
    if (p->lit.nomem || hxq__buf_put(&p->ops, &o, sizeof o) != 0)
        return HXQ_E_NOMEM;
    return HXQ_OK;
}

/* A value: a literal or a parameter, appended to p->ops. */
static hxq_status value(ql *p)
{
    size_t at, off = p->lit.n, i;
    uint8_t c;
    ws(p);
    at = i = p->i;
    if (i >= p->n)
        return bad(p, i, "expected a value");
    c = p->s[i];
    if (c == '?') { /* ? or ?N */
        uint64_t v = 0;
        i++;
        if (i < p->n && p->s[i] >= '0' && p->s[i] <= '9') {
            if (p->s[i] == '0')
                return bad(p, at, "parameters are numbered from 1");
            while (i < p->n && p->s[i] >= '0' && p->s[i] <= '9') {
                v = v * 10 + (uint64_t)(p->s[i] - '0');
                if (v > 0x7FFFFFFF)
                    return bad(p, at, "parameter number too large");
                i++;
            }
        } else {
            if (p->params == 0x7FFFFFFF)
                return bad(p, at, "parameter number too large");
            v = p->params + 1u;
        }
        if (i < p->n && name_byte(p->s[i]))
            return bad(p, at, "bad parameter");
        if (v > p->params)
            p->params = (uint32_t)v;
        p->i = i;
        return add_op(p, (uint32_t)v, off);
    }
    if (c == '"' || c == '-' || (c >= '0' && c <= '9')) {
        size_t err = 0;
        hxq_status s;
        if (c == '-' && word_at(p, i + 1, "inf")) {
            p->i = i + 4;
            hxq__buf_put(&p->lit, "\xF9\xFC\x00", 3);
            return add_op(p, 0, off);
        }
        if (c == '"') {
            i++;
            while (i < p->n && p->s[i] != '"')
                i += p->s[i] == '\\' && i + 1 < p->n ? 2 : 1;
            if (i >= p->n)
                return bad(p, at, "unterminated string");
            i++;
        } else {
            while (i < p->n && ((p->s[i] >= '0' && p->s[i] <= '9') || p->s[i] == '.' ||
                                p->s[i] == 'e' || p->s[i] == 'E' || p->s[i] == '+' ||
                                p->s[i] == '-'))
                i++;
            if (i < p->n && name_byte(p->s[i]))
                return bad(p, i, "bad number");
        }
        s = hxq__json_to_cbor(p->mem, (const char *)p->s + at, i - at, 1, &p->lit, &err);
        if (s == HXQ_E_INVALID)
            return bad(p, at + err, c == '"' ? "bad string" : "bad number");
        if (s != HXQ_OK)
            return s;
        p->i = i;
        return add_op(p, 0, off);
    }
    if ((c == 'h' || c == 'H') && i + 1 < p->n && p->s[i + 1] == '"') { /* h"00ff" */
        size_t j = i + 2, k;
        while (j < p->n && p->s[j] != '"')
            j++;
        if (j >= p->n)
            return bad(p, at, "unterminated bytes");
        if ((j - (i + 2)) % 2)
            return bad(p, j, "bytes need an even number of hex digits");
        for (k = i + 2; k < j; k++)
            if (hexdig(p->s[k]) < 0)
                return bad(p, k, "not a hex digit");
        lit_head(&p->lit, 2, (j - (i + 2)) / 2);
        for (k = i + 2; k < j; k += 2)
            hxq__buf_byte(&p->lit, (uint8_t)(hexdig(p->s[k]) << 4 | hexdig(p->s[k + 1])));
        p->i = j + 1;
        return add_op(p, 0, off);
    }
    if (keyword(p, "true"))
        hxq__buf_byte(&p->lit, 0xF5);
    else if (keyword(p, "false"))
        hxq__buf_byte(&p->lit, 0xF4);
    else if (keyword(p, "null"))
        hxq__buf_byte(&p->lit, 0xF6);
    else if (keyword(p, "nan"))
        hxq__buf_put(&p->lit, "\xF9\x7E\x00", 3);
    else if (keyword(p, "inf"))
        hxq__buf_put(&p->lit, "\xF9\x7C\x00", 3);
    else
        return bad(p, at, "expected a value");
    return add_op(p, 0, off);
}

/* The operands read so far as hxq_values, in p->vals (pointing into
 * p->lit, which no longer moves for this leaf). */
static hxq_status operands(ql *p, const hxq_value **v, uint32_t *n)
{
    size_t k, count = p->ops.n / sizeof(operand);
    p->vals.n = 0;
    if (count > 0xFFFFFFFFu)
        return HXQ_E_NOMEM;
    if (hxq__buf_reserve(&p->vals, count * sizeof(hxq_value) + 1) != 0)
        return HXQ_E_NOMEM;
    for (k = 0; k < count; k++) {
        operand o;
        hxq_value x;
        hxq_chead h;
        const uint8_t *c;
        memcpy(&o, p->ops.p + k * sizeof o, sizeof o);
        c = p->lit.p + o.off;
        if (o.param) {
            x = hxq_v_param(o.param);
        } else {
            hxq__cbor_head(c, o.len, &h); /* our own CBOR: a scalar */
            switch (h.major) {
            case 0: x = hxq_v_uint(h.arg); break;
            case 1: x = hxq_v_int(-1 - (int64_t)h.arg); break;
            case 2: x = hxq_v_bytes(c + h.len, (size_t)h.arg); break;
            case 3: x = hxq_v_textn((const char *)c + h.len, (size_t)h.arg); break;
            default:
                if (h.ai == 20 || h.ai == 21)
                    x = hxq_v_bool(h.ai == 21);
                else if (h.ai == 22)
                    x = hxq_v_null();
                else
                    x = hxq_v_float(hxq__cbor_float(&h));
                break;
            }
        }
        hxq__buf_put(&p->vals, &x, sizeof x);
    }
    *v = (const hxq_value *)(void *)p->vals.p;
    *n = (uint32_t)count;
    return HXQ_OK;
}

/* ---- the filter ------------------------------------------------------------------------------ */

static hxq_status expr_or(ql *p, hxq_qn *out);

static hxq_status deeper(ql *p, size_t at)
{
    if (++p->depth > HXQ_QUERY_MAX_DEPTH)
        return bad(p, at, "nested too deep");
    return HXQ_OK;
}

/* A path with [*] where only a filter on documents may have one: the
 * error at it; else HXQ_OK. */
static hxq_status no_star(ql *p, size_t pstart, size_t plen, const char *msg)
{
    size_t at = hxq__path_star_at((const char *)p->s + pstart, plen);
    return at == (size_t)-1 ? HXQ_OK : bad(p, pstart + at, msg);
}

/* A leaf made: in having, where its path began, checked at the end. */
static hxq_status leaf_taken(ql *p, hxq_qn leaf, size_t pstart, size_t plen)
{
    if (p->in_having && no_star(p, pstart, plen, "[*] not in having") != HXQ_OK)
        return HXQ_E_SYNTAX;
    if (p->in_having && (hxq__buf_put(&p->leaf_at, &leaf, sizeof leaf) != 0 ||
                         hxq__buf_put(&p->leaf_at, &pstart, sizeof pstart) != 0))
        return HXQ_E_NOMEM;
    return HXQ_OK;
}

/* path op value | path in [values] | exists(path) | ( expr ) */
static hxq_status primary(ql *p, hxq_qn *out)
{
    size_t at, pstart = 0, plen = 0, perr = 0;
    int kind;
    hxq_op op = HXQ_EQ;
    const hxq_value *v = NULL;
    uint32_t nv = 0;
    hxq_status s;

    ws(p);
    at = p->i;
    if (punct(p, '(')) {
        s = deeper(p, at);
        if (s == HXQ_OK)
            s = expr_or(p, out);
        if (s != HXQ_OK)
            return s;
        if (!punct(p, ')'))
            return bad(p, p->i, "expected ')'");
        p->depth--;
        return HXQ_OK;
    }
    if (word_at(p, at, "exists")) {
        size_t save = p->i;
        p->i += 6;
        if (!punct(p, '(')) {
            p->i = save;
            return bad(p, at, "a keyword is not a field name: quote it");
        }
        s = path_span(p, &pstart, &plen);
        if (s != HXQ_OK)
            return s;
        if (!punct(p, ')'))
            return bad(p, p->i, "expected ')'");
        *out = hxq__q_leaf(p->q, HXQ__Q_EXISTS, HXQ_EQ, (const char *)p->s + pstart,
                           plen, NULL, 0, &perr);
        return *out >= 0 ? leaf_taken(p, *out, pstart, plen) : built(p, at, pstart, perr);
    }
    s = path_span(p, &pstart, &plen);
    if (s != HXQ_OK)
        return s;
    p->ops.n = 0;
    p->lit.n = 0; /* the last leaf's literals are copied into the query */
    p->lit.nomem = 0;
    ws(p);
    if (keyword(p, "in")) {
        kind = HXQ__Q_IN;
        if (!punct(p, '['))
            return bad(p, p->i, "expected '['");
        if (!punct(p, ']')) {
            do {
                s = value(p);
                if (s != HXQ_OK)
                    return s;
            } while (punct(p, ','));
            if (!punct(p, ']'))
                return bad(p, p->i, "expected ',' or ']'");
        }
    } else {
        const uint8_t *c = p->s + p->i;
        size_t left = p->n - p->i;
        kind = HXQ__Q_CMP;
        if (left >= 2 && c[0] == '!' && c[1] == '=') {
            op = HXQ_NE;
            p->i += 2;
        } else if (left >= 2 && c[0] == '<' && c[1] == '=') {
            op = HXQ_LE;
            p->i += 2;
        } else if (left >= 2 && c[0] == '>' && c[1] == '=') {
            op = HXQ_GE;
            p->i += 2;
        } else if (left >= 1 && c[0] == '=') {
            op = HXQ_EQ;
            p->i += 1;
        } else if (left >= 1 && c[0] == '<') {
            op = HXQ_LT;
            p->i += 1;
        } else if (left >= 1 && c[0] == '>') {
            op = HXQ_GT;
            p->i += 1;
        } else {
            return bad(p, p->i, "expected an operator or 'in'");
        }
        s = value(p);
        if (s != HXQ_OK)
            return s;
    }
    s = operands(p, &v, &nv);
    if (s != HXQ_OK)
        return s;
    *out = hxq__q_leaf(p->q, kind, op, (const char *)p->s + pstart, plen, v, nv, &perr);
    return *out >= 0 ? leaf_taken(p, *out, pstart, plen) : built(p, at, pstart, perr);
}

static hxq_status expr_not(ql *p, hxq_qn *out)
{
    size_t at;
    hxq_status s;
    hxq_qn x;
    ws(p);
    at = p->i;
    if (!keyword(p, "not"))
        return primary(p, out);
    s = deeper(p, at);
    if (s == HXQ_OK)
        s = expr_not(p, &x);
    if (s != HXQ_OK)
        return s;
    p->depth--;
    *out = hxq_q_not(p->q, x);
    return *out >= 0 ? HXQ_OK : built(p, at, at, 0);
}

static hxq_status expr_and(ql *p, hxq_qn *out)
{
    hxq_status s = expr_not(p, out);
    while (s == HXQ_OK) {
        size_t at;
        hxq_qn b;
        ws(p);
        at = p->i;
        if (!keyword(p, "and"))
            break;
        s = expr_not(p, &b);
        if (s != HXQ_OK)
            break;
        *out = hxq_q_and(p->q, *out, b);
        if (*out < 0)
            s = built(p, at, at, 0);
    }
    return s;
}

static hxq_status expr_or(ql *p, hxq_qn *out)
{
    hxq_status s = expr_and(p, out);
    while (s == HXQ_OK) {
        size_t at;
        hxq_qn b;
        ws(p);
        at = p->i;
        if (!keyword(p, "or"))
            break;
        s = expr_and(p, &b);
        if (s != HXQ_OK)
            break;
        *out = hxq_q_or(p->q, *out, b);
        if (*out < 0)
            s = built(p, at, at, 0);
    }
    return s;
}

/* ---- the query --------------------------------------------------------------------------------- */

static hxq_status count(ql *p, uint64_t *out)
{
    uint64_t v = 0;
    size_t at;
    ws(p);
    at = p->i;
    if (p->i >= p->n || p->s[p->i] < '0' || p->s[p->i] > '9')
        return bad(p, at, "expected a count");
    while (p->i < p->n && p->s[p->i] >= '0' && p->s[p->i] <= '9') {
        uint64_t d = (uint64_t)(p->s[p->i] - '0');
        if (v > (UINT64_MAX - d) / 10)
            return bad(p, at, "count too large");
        v = v * 10 + d;
        p->i++;
    }
    if (p->i < p->n && name_byte(p->s[p->i]))
        return bad(p, at, "expected a count");
    *out = v;
    return HXQ_OK;
}

static hxq_status order(ql *p)
{
    hxq_status s;
    if (!keyword(p, "by"))
        return bad(p, p->i, "expected 'by'");
    do {
        size_t pstart, plen, perr = 0;
        int desc = 0;
        s = path_span(p, &pstart, &plen);
        if (s != HXQ_OK)
            return s;
        if (hxq__buf_put(&p->ord_at, &pstart, sizeof pstart) != 0)
            return HXQ_E_NOMEM;
        if (no_star(p, pstart, plen, "[*] only in a filter") != HXQ_OK)
            return HXQ_E_SYNTAX;
        if (keyword(p, "desc"))
            desc = 1;
        else
            keyword(p, "asc");
        s = hxq__query_order_n(p->q, (const char *)p->s + pstart, plen, desc, &perr);
        if (s == HXQ_E_INVALID)
            return bad(p, pstart + perr, "bad path");
        if (s != HXQ_OK)
            return s;
    } while (punct(p, ','));
    return HXQ_OK;
}

/* group by path {, path} ("group" taken) */
static hxq_status group(ql *p)
{
    hxq_status s;
    if (!keyword(p, "by"))
        return bad(p, p->i, "expected 'by'");
    do {
        size_t pstart, plen, perr = 0;
        s = path_span(p, &pstart, &plen);
        if (s != HXQ_OK)
            return s;
        if (no_star(p, pstart, plen, "[*] only in a filter") != HXQ_OK)
            return HXQ_E_SYNTAX;
        s = hxq__query_group_n(p->q, (const char *)p->s + pstart, plen, &perr);
        if (s == HXQ_E_INVALID)
            return perr == (size_t)-1 ? bad(p, pstart, "name used twice")
                                      : bad(p, pstart + perr, "bad path");
        if (s != HXQ_OK)
            return s;
    } while (punct(p, ','));
    return HXQ_OK;
}

/* A name after "as": one path segment, unquoted or quoted; its bytes in
 * *name (allocated: *path to free). */
static hxq_status as_name(ql *p, hxq_path **path, const char **name, size_t *nlen)
{
    size_t start, len, err = 0;
    hxq_status s = path_span(p, &start, &len);
    if (s != HXQ_OK)
        return s;
    s = hxq__path_parse(p->mem, (const char *)p->s + start, len, path, &err);
    if (s == HXQ_E_INVALID)
        return bad(p, start + err, "bad name");
    if (s != HXQ_OK)
        return s;
    if ((*path)->nseg != 1 || !(*path)->seg[0].name) {
        hxq__path_free(p->mem, *path);
        *path = NULL;
        return bad(p, start, "a name is one word, or quoted");
    }
    *name = (const char *)(*path)->seg[0].name;
    *nlen = (*path)->seg[0].len;
    if (*nlen == 0 || hxq__utf8_bad((const uint8_t *)*name, *nlen) != *nlen) {
        hxq__path_free(p->mem, *path);
        *path = NULL;
        return bad(p, start, "a name must be UTF-8, and not empty");
    }
    return HXQ_OK;
}

/* select item {, item} ("select" taken): agg ( * | path ) [ as name ],
 * or path [ as name ] */
static hxq_status select_(ql *p)
{
    hxq_status s;
    do {
        size_t at, pstart = 0, plen = 0, perr = 0, nlen = 0;
        const char *name = NULL;
        hxq_path *np = NULL;
        int kind, star = 0;
        ws(p);
        at = p->i;
        kind = agg_at(p, at);
        if (kind < 0) { /* a plain item: path [ as name ] */
            s = path_span(p, &pstart, &plen);
            if (s != HXQ_OK)
                return s;
            if (no_star(p, pstart, plen, "[*] only in a filter") != HXQ_OK)
                return HXQ_E_SYNTAX;
            if (hxq__buf_put(&p->fld_at, &pstart, sizeof pstart) != 0)
                return HXQ_E_NOMEM;
            ws(p);
            if (word_at(p, p->i, "as")) {
                p->i += 2;
                s = as_name(p, &np, &name, &nlen);
                if (s != HXQ_OK)
                    return s;
            }
            s = hxq__query_field_n(p->q, (const char *)p->s + pstart, plen, name, nlen, &perr);
            if (np)
                hxq__path_free(p->mem, np);
            if (s == HXQ_E_INVALID)
                return perr == (size_t)-1 ? bad(p, at, "a name must be UTF-8, and not empty")
                                          : bad(p, pstart + perr, "bad path");
            if (s != HXQ_OK)
                return s;
            continue;
        }
        p->i = after_word(p, at, strlen(agg_words[kind])) + 1; /* past '(' */
        ws(p);
        if (kind == HXQ_AGG_COUNT && p->i < p->n && p->s[p->i] == '*') {
            star = 1;
            p->i++;
        } else {
            /* count(distinct path); distinct alone, or followed by . or [,
             * is a field's name */
            if (kind == HXQ_AGG_COUNT && word_at(p, p->i, "distinct")) {
                size_t j = after_word(p, p->i, 8);
                uint8_t nx = p->i + 8 < p->n ? p->s[p->i + 8] : 0;
                if (nx != '.' && nx != '[' && j < p->n && p->s[j] != ')') {
                    kind = HXQ_AGG_COUNT_DISTINCT;
                    p->i = j;
                }
            }
            if (p->i < p->n && p->s[p->i] == '*')
                return bad(p, p->i, kind == HXQ_AGG_COUNT_DISTINCT ? "expected a path"
                                                                   : "only count takes '*'");
            s = path_span(p, &pstart, &plen);
            if (s != HXQ_OK)
                return s;
            if (no_star(p, pstart, plen, "[*] only in a filter") != HXQ_OK)
                return HXQ_E_SYNTAX;
        }
        if (!punct(p, ')'))
            return bad(p, p->i, "expected ')'");
        ws(p);
        if (word_at(p, p->i, "as")) {
            p->i += 2;
            s = as_name(p, &np, &name, &nlen);
            if (s != HXQ_OK)
                return s;
        }
        s = hxq__query_agg_n(p->q, kind, star ? NULL : (const char *)p->s + pstart, plen, name,
                             nlen, &perr);
        if (np)
            hxq__path_free(p->mem, np);
        if (s == HXQ_E_INVALID)
            return perr == (size_t)-1 ? bad(p, at, "name used twice")
                                      : bad(p, pstart + perr, "bad path");
        if (s != HXQ_OK)
            return s;
    } while (punct(p, ','));
    return HXQ_OK;
}

static hxq_status query(ql *p)
{
    hxq_status s = HXQ_OK;
    int had_order = 0, had_limit = 0, had_offset = 0, had_group = 0, had_select = 0;
    int had_having = 0;
    size_t having_at = 0;
    uint64_t v;
    ws(p);
    if (p->i < p->n && !clause_at(p, p->i)) {
        hxq_qn root;
        s = expr_or(p, &root);
        if (s == HXQ_OK)
            s = hxq_query_where(p->q, root);
    }
    while (s == HXQ_OK) {
        size_t at;
        ws(p);
        at = p->i;
        if (p->i >= p->n)
            break;
        if (keyword(p, "order")) {
            if (had_order++)
                return bad(p, at, "a second 'order by'");
            s = order(p);
        } else if (keyword(p, "limit")) {
            if (had_limit++)
                return bad(p, at, "a second 'limit'");
            s = count(p, &v);
            if (s == HXQ_OK)
                s = hxq_query_limit(p->q, v);
        } else if (keyword(p, "offset")) {
            if (had_offset++)
                return bad(p, at, "a second 'offset'");
            s = count(p, &v);
            if (s == HXQ_OK)
                s = hxq_query_offset(p->q, v);
        } else if (keyword(p, "group")) {
            if (had_group++)
                return bad(p, at, "a second 'group by'");
            s = group(p);
        } else if (keyword(p, "select")) {
            if (had_select++)
                return bad(p, at, "a second 'select'");
            s = select_(p);
        } else if (keyword(p, "having")) {
            hxq_qn root;
            if (had_having++)
                return bad(p, at, "a second 'having'");
            having_at = at;
            p->in_having = 1;
            s = expr_or(p, &root);
            p->in_having = 0;
            if (s == HXQ_OK)
                s = hxq_query_having(p->q, root);
        } else {
            return bad(p, at, had_order || had_limit || had_offset || had_group || had_select ||
                                      had_having
                                  ? "expected 'order by', 'group by', 'select', 'having', "
                                    "'limit' or 'offset'"
                                  : "expected 'and', 'or', 'order by', 'group by', 'select', "
                                    "'having', 'limit' or 'offset'");
        }
    }
    if (s == HXQ_OK) { /* select's plain items: a projection's, or group paths */
        int why;
        uint32_t k = hxq__query_bad_field(p->q, &why);
        if (k != 0xFFFFFFFFu) {
            size_t kat;
            memcpy(&kat, p->fld_at.p + (size_t)k * sizeof kat, sizeof kat);
            return bad(p, kat, why == 1 ? "not a group path: use an aggregate"
                                        : "name used twice");
        }
    }
    if (s == HXQ_OK && had_having) { /* on rows: their fields */
        size_t k, n = p->leaf_at.n / (sizeof(hxq_qn) + sizeof(size_t));
        if (!hxq__query_is_agg(p->q))
            return bad(p, having_at, "having needs group by or select");
        for (k = 0; k < n; k++) {
            hxq_qn leaf;
            size_t lat;
            const uint8_t *e = p->leaf_at.p + k * (sizeof leaf + sizeof lat);
            memcpy(&leaf, e, sizeof leaf);
            memcpy(&lat, e + sizeof leaf, sizeof lat);
            if (!hxq__query_leaf_row(p->q, leaf))
                return bad(p, lat, "not a field of the rows: a group path or a name in select");
        }
    }
    if (s == HXQ_OK) { /* an aggregate query orders its rows: by their fields */
        uint32_t k = hxq__query_bad_order(p->q);
        if (k != 0xFFFFFFFFu) {
            size_t kat;
            memcpy(&kat, p->ord_at.p + (size_t)k * sizeof kat, sizeof kat);
            return bad(p, kat, "not a field of the rows: a group path or a name in select");
        }
    }
    return s;
}

hxq_status hxq_query_parse(hxq_docs *docs, const char *text, size_t len,
                           hxq_query **out, size_t *err_at, const char **err_msg)
{
    ql p;
    hxq_status s;
    if (err_at)
        *err_at = 0;
    if (err_msg)
        *err_msg = NULL;
    if (!out)
        return HXQ_E_INVALID;
    *out = NULL;
    if (!docs || (!text && len))
        return HXQ_E_INVALID;
    memset(&p, 0, sizeof p);
    p.mem = docs->mem;
    p.s = (const uint8_t *)text;
    p.n = len;
    s = hxq_query_new(docs, &p.q);
    if (s != HXQ_OK)
        return s;
    hxq__buf_init(&p.lit, p.mem);
    hxq__buf_init(&p.ops, p.mem);
    hxq__buf_init(&p.vals, p.mem);
    hxq__buf_init(&p.ord_at, p.mem);
    hxq__buf_init(&p.fld_at, p.mem);
    hxq__buf_init(&p.leaf_at, p.mem);
    s = query(&p);
    hxq__buf_free(&p.fld_at);
    hxq__buf_free(&p.leaf_at);
    hxq__buf_free(&p.lit);
    hxq__buf_free(&p.ops);
    hxq__buf_free(&p.vals);
    hxq__buf_free(&p.ord_at);
    if (s != HXQ_OK) {
        hxq_query_free(p.q);
        if (s == HXQ_E_SYNTAX) {
            if (err_at)
                *err_at = p.err_at;
            if (err_msg)
                *err_msg = p.msg;
        }
        return s;
    }
    *out = p.q;
    return HXQ_OK;
}

#else
typedef int hxq__ql_not_built; /* ISO C wants something in a file */
#endif /* HXQ_ENABLE_DOCS */
