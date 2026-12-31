/*
 * hxq_ql.c - the query language (Phase 3): text to the same filter tree,
 * order, limit and offset that the builders make. The grammar and its
 * meaning are in docs/QUERY.md.
 *
 * A recursive-descent parser straight over the bytes (no token list).
 * The aggregate clauses' words (group, select, as, count...) are not
 * reserved: each is one only where a filter could not go on, so every
 * query that parsed before they came means what it meant. Nor are an
 * update's (set, unset, push, add, pull, where): a text is an update when
 * it begins with an action's word and a path, which no filter does.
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
    int in_select; /* an aggregate may be an operand (select's items) */
    int in_agg;    /* ... but not inside another */
    int in_rows;   /* rows, or their order: [*] is a line's element */
    hxq_buf star_at; /* their paths with [*]: the node, then where the [*] is */
    uint32_t in_elem; /* inside any(p, ...): paths start at the element */
    int in_pull;      /* in a pull's value, or its condition on the element */
    size_t at_elem;   /* ... the first @ there outside an any ((size_t)-1: none) */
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
    if (word_at(p, i, "each")) {
        size_t j = after_word(p, i, 4);
        return j < p->n && p->s[j] == '(';
    }
    if (word_at(p, i, "select")) { /* unless a filter's path: select = 1, select.x */
        size_t j = after_word(p, i, 6);
        uint8_t c;
        if (i + 6 < p->n && (p->s[i + 6] == '.' || p->s[i + 6] == '['))
            return 0;
        if (j >= p->n)
            return 0;
        c = p->s[j];
        return c != '=' && c != '!' && c != '<' && c != '>' && c != '+' && c != '*' &&
               c != '/' && c != '%' && !word_at(p, j, "in");
    }
    return 0;
}

static const char *const reserved[] = {
    "and", "or", "not", "in", "exists", "order", "by", "asc", "desc",
    "limit", "offset", NULL
};

/* ---- paths ------------------------------------------------------------------------------ */

#define ONLY_ELEM "'@' only inside any(), each() or a pull's condition"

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
    if (p->s[i] == '@') { /* the element */
        if (!p->in_elem && !p->in_pull)
            return bad(p, i, ONLY_ELEM);
        if (!p->in_elem && p->at_elem == (size_t)-1)
            p->at_elem = i;
        i++;
    } else if (p->s[i] != '"' && p->s[i] != '[' && !name_byte(p->s[i]))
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
        } else { /* (a sign only first and after e: 1-2 and 1+2 are sums) */
            if (c == '-')
                i++;
            while (i < p->n && ((p->s[i] >= '0' && p->s[i] <= '9') || p->s[i] == '.' ||
                                p->s[i] == 'e' || p->s[i] == 'E' ||
                                ((p->s[i] == '+' || p->s[i] == '-') &&
                                 (p->s[i - 1] == 'e' || p->s[i - 1] == 'E'))))
                i++;
            if (i < p->n && name_byte(p->s[i]) && p->s[i] != '-')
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

/*
 * Conditions and expressions are read by one parser: or, and, not, then a
 * comparison of two expressions (arith: + and -, term: * / %, unary -,
 * atoms), each level giving what it read as an xr, a truth (a condition)
 * or a value. Where a condition begins (the filter's start, after and,
 * or, not or '(': cstart), its first operand is read as it always was: a
 * name, digits, a value word or a quoted name is a path. Elsewhere an
 * operand is read as a value is (a string, a number, true, ?2), and any
 * other name is a path.
 */
typedef struct xr
{
    hxq_qn n;
    int is_bool;    /* a truth, not a value */
    int is_path;    /* a path alone */
    int is_value;   /* a value or parameter alone */
    size_t at;      /* where it began */
    size_t end;     /* a path alone: where it ends */
    size_t star_at; /* a path alone with [*]: the [*]; else (size_t)-1 */
    int agg;        /* an aggregate alone: its kind (-1: none) */
    int agg_plain;  /* ... of a path alone or *: its text at arg[0..arg_len) */
    size_t arg, arg_len;
} xr;

static hxq_status or_(ql *p, int cstart, xr *out);
static hxq_status arith(ql *p, int cstart, xr *out);

static hxq_status deeper(ql *p, size_t at)
{
    if (++p->depth > HXQ_QUERY_MAX_DEPTH)
        return bad(p, at, "nested too deep");
    return HXQ_OK;
}

/* x where a value must be: not a condition, nor a path with [*]. */
static hxq_status a_value(ql *p, const xr *x)
{
    if (x->is_bool)
        return bad(p, x->at, "a condition is not a value");
    if (x->star_at != (size_t)-1)
        return bad(p, x->star_at, "[*] not in an expression");
    return HXQ_OK;
}

/* x where a condition must be. */
static hxq_status a_cond(ql *p, const xr *x)
{
    if (x->is_bool)
        return HXQ_OK;
    ws(p);
    return bad(p, p->i, "expected an operator or 'in'");
}

static void xr_init(xr *x, hxq_qn n, size_t at)
{
    x->n = n;
    x->is_bool = x->is_path = x->is_value = 0;
    x->at = x->end = at;
    x->star_at = (size_t)-1;
    x->agg = -1;
    x->agg_plain = 0;
    x->arg = x->arg_len = 0;
}

/* An aggregate, the word at p->i (kind k) and '(' after it: count(*),
 * count(distinct e) or kind(e), its argument's first operand a path as a
 * select item's was. */
static hxq_status aggregate(ql *p, int k, xr *out)
{
    size_t at = p->i;
    hxq_status s;
    xr a;
    int star = 0;
    if (p->in_agg)
        return bad(p, at, "an aggregate inside an aggregate");
    p->i = after_word(p, at, strlen(agg_words[k])) + 1; /* past '(' */
    ws(p);
    xr_init(&a, -1, p->i);
    if (k == HXQ_AGG_COUNT && p->i < p->n && p->s[p->i] == '*') {
        star = 1;
        p->i++;
    } else {
        /* count(distinct e); distinct alone, or followed by . or [, is a
         * field's name */
        if (k == HXQ_AGG_COUNT && word_at(p, p->i, "distinct")) {
            size_t j = after_word(p, p->i, 8);
            uint8_t nx = p->i + 8 < p->n ? p->s[p->i + 8] : 0;
            if (nx != '.' && nx != '[' && j < p->n && p->s[j] != ')') {
                k = HXQ_AGG_COUNT_DISTINCT;
                p->i = j;
            }
        }
        if (p->i < p->n && p->s[p->i] == '*')
            return bad(p, p->i, k == HXQ_AGG_COUNT_DISTINCT ? "expected a path"
                                                             : "only count takes '*'");
        p->in_agg = 1;
        s = arith(p, 1, &a);
        p->in_agg = 0;
        if (s != HXQ_OK)
            return s;
        if (a.is_bool)
            return bad(p, a.at, "a condition is not a value");
    }
    if (!punct(p, ')'))
        return bad(p, p->i, "expected ')'");
    xr_init(out, hxq_x_agg(p->q, (hxq_agg)k, star ? -1 : a.n), at);
    out->agg = k;
    out->agg_plain = star || a.is_path;
    out->arg = a.at;
    out->arg_len = star ? 0 : a.end - a.at;
    return out->n >= 0 ? HXQ_OK : built(p, at, at, 0);
}

/* A leaf made: in having, where its path began, checked at the end. */
static hxq_status leaf_taken(ql *p, hxq_qn leaf, size_t pstart)
{
    if (p->in_having && (hxq__buf_put(&p->leaf_at, &leaf, sizeof leaf) != 0 ||
                         hxq__buf_put(&p->leaf_at, &pstart, sizeof pstart) != 0))
        return HXQ_E_NOMEM;
    return HXQ_OK;
}

static const char *const fn_words[] = {
    "abs", "floor", "ceil", "round", "trunc", "length", "lower", "upper", "coalesce", NULL
};

/* A name at i followed by '(': its length (0: none). */
static size_t call_at(const ql *p, size_t i)
{
    size_t j = i;
    while (j < p->n && name_byte(p->s[j]))
        j++;
    if (j == i)
        return 0;
    return after_word(p, i, j - i) < p->n && p->s[after_word(p, i, j - i)] == '(' ? j - i : 0;
}

/* name ( expr {, expr} ), the name at p->i, len bytes */
static hxq_status call(ql *p, size_t len, xr *out)
{
    size_t at = p->i;
    hxq_qn args[16];
    uint32_t n = 0;
    hxq_status s;
    int f;
    for (f = 0; fn_words[f] && !word_at(p, at, fn_words[f]); f++)
        ;
    if (!fn_words[f])
        return bad(p, at, "no such function");
    s = deeper(p, at);
    if (s != HXQ_OK)
        return s;
    p->i = after_word(p, at, len) + 1; /* past '(' */
    do {
        xr a;
        if (n == 16)
            return bad(p, at, f == HXQ_FN_COALESCE ? "coalesce takes 2 to 16 values"
                                                   : "takes one value");
        s = arith(p, 0, &a);
        if (s == HXQ_OK)
            s = a_value(p, &a);
        if (s != HXQ_OK)
            return s;
        args[n++] = a.n;
    } while (punct(p, ','));
    if (!punct(p, ')'))
        return bad(p, p->i, "expected ',' or ')'");
    if (f == HXQ_FN_COALESCE ? n < 2 : n != 1)
        return bad(p, at, f == HXQ_FN_COALESCE ? "coalesce takes 2 to 16 values"
                                               : "takes one value");
    p->depth--;
    xr_init(out, hxq_x_fn(p->q, (hxq_fn)f, args, n), at);
    return out->n >= 0 ? HXQ_OK : built(p, at, at, 0);
}

/* A value where one is read as a value: appended to the query. */
static hxq_status value_x(ql *p, xr *out)
{
    const hxq_value *v;
    uint32_t nv;
    hxq_status s;
    ws(p);
    p->ops.n = 0;
    p->lit.n = 0;
    p->lit.nomem = 0;
    xr_init(out, HXQ_QN_ERROR, p->i);
    s = value(p);
    if (s == HXQ_OK)
        s = operands(p, &v, &nv);
    if (s != HXQ_OK)
        return s;
    out->n = hxq_x_value(p->q, v[0]);
    out->is_value = 1;
    return out->n >= 0 ? HXQ_OK : built(p, out->at, out->at, 0);
}

/* Does a value begin at i (where a value is read)? */
static int value_at(const ql *p, size_t i)
{
    uint8_t c = p->s[i];
    if (c == '?' || c == '"' || (c >= '0' && c <= '9'))
        return 1;
    if (c == '-')
        return (i + 1 < p->n && p->s[i + 1] >= '0' && p->s[i + 1] <= '9') ||
               word_at(p, i + 1, "inf");
    if ((c == 'h' || c == 'H') && i + 1 < p->n && p->s[i + 1] == '"')
        return 1;
    return word_at(p, i, "true") || word_at(p, i, "false") || word_at(p, i, "null") ||
           word_at(p, i, "nan") || word_at(p, i, "inf");
}

static hxq_status filter(ql *p, hxq_qn *root);

/* any ( path , filter ), the word at p->i and '(' after it */
static hxq_status any_(ql *p, xr *out)
{
    size_t at = p->i, pstart = 0, plen = 0, perr = 0;
    int in_select = p->in_select;
    hxq_qn f = -1;
    hxq_status s;
    if (p->in_having)
        return bad(p, at, "any() not in having");
    s = deeper(p, at);
    if (s != HXQ_OK)
        return s;
    p->i = after_word(p, at, 3) + 1; /* past '(' */
    s = path_span(p, &pstart, &plen);
    if (s != HXQ_OK)
        return s;
    if (!punct(p, ','))
        return bad(p, p->i, "expected ','");
    p->in_elem++;
    p->in_select = 0; /* (no aggregate inside) */
    s = filter(p, &f);
    p->in_select = in_select;
    p->in_elem--;
    if (s != HXQ_OK)
        return s;
    if (!punct(p, ')'))
        return bad(p, p->i, "expected ')'");
    p->depth--;
    xr_init(out, hxq__q_elem(p->q, (const char *)p->s + pstart, plen, f, &perr), at);
    out->is_bool = 1;
    return out->n >= 0 ? HXQ_OK : built(p, at, pstart, perr);
}

static hxq_status atom(ql *p, int cstart, xr *out)
{
    size_t at, pstart = 0, plen = 0, perr = 0, len;
    hxq_status s;
    int k;
    ws(p);
    at = p->i;
    if (at >= p->n)
        return bad(p, at, cstart ? "expected a path" : "expected a value");
    if (punct(p, '(')) {
        s = deeper(p, at);
        if (s == HXQ_OK)
            s = or_(p, cstart, out);
        if (s != HXQ_OK)
            return s;
        if (!punct(p, ')'))
            return bad(p, p->i, "expected ')'");
        p->depth--;
        out->at = at;
        return HXQ_OK;
    }
    if (word_at(p, at, "exists")) {
        p->i += 6;
        if (!punct(p, '(')) {
            p->i = at;
            return bad(p, at, cstart ? "a keyword is not a field name: quote it"
                                     : "expected a value");
        }
        s = path_span(p, &pstart, &plen);
        if (s != HXQ_OK)
            return s;
        if (!punct(p, ')'))
            return bad(p, p->i, "expected ')'");
        xr_init(out, hxq__q_leaf(p->q, HXQ__Q_EXISTS, HXQ_EQ, (const char *)p->s + pstart,
                                 plen, NULL, 0, &perr), at);
        out->is_bool = 1;
        if (out->n < 0)
            return built(p, at, pstart, perr);
        return leaf_taken(p, out->n, pstart);
    }
    if (p->in_select && (k = agg_at(p, at)) >= 0)
        return aggregate(p, k, out);
    if (word_at(p, at, "any") && call_at(p, at))
        return any_(p, out);
    if ((len = call_at(p, at)) != 0) {
        for (k = 0; reserved[k]; k++)
            if (word_at(p, at, reserved[k]))
                break;
        if (!reserved[k])
            return call(p, len, out);
    }
    if (!cstart) {
        if (value_at(p, at))
            return value_x(p, out);
        for (k = 0; reserved[k]; k++)
            if (word_at(p, at, reserved[k]))
                return bad(p, at, "expected a value");
        if (!name_byte(p->s[at]) && p->s[at] != '@') /* ([1] is no value: arrays are not) */
            return bad(p, at, "expected a value");
    }
    s = path_span(p, &pstart, &plen);
    if (s != HXQ_OK)
        return s;
    xr_init(out, hxq__x_path(p->q, (const char *)p->s + pstart, plen, &perr), pstart);
    if (out->n < 0)
        return built(p, at, pstart, perr);
    out->is_path = 1;
    out->end = pstart + plen;
    perr = hxq__path_star_at((const char *)p->s + pstart, plen);
    if (perr != (size_t)-1 && p->in_rows && !p->in_elem) { /* (judged at the end) */
        perr += pstart;
        if (hxq__buf_put(&p->star_at, &out->n, sizeof out->n) != 0 ||
            hxq__buf_put(&p->star_at, &perr, sizeof perr) != 0)
            return HXQ_E_NOMEM;
    } else if (perr != (size_t)-1) {
        out->star_at = pstart + perr;
    }
    return HXQ_OK;
}

/* - unary, where a value is read; else an atom */
static hxq_status unary(ql *p, int cstart, xr *out)
{
    size_t at;
    hxq_status s;
    xr a;
    ws(p);
    at = p->i;
    if (cstart || at >= p->n || p->s[at] != '-' || value_at(p, at))
        return atom(p, cstart, out);
    p->i++;
    s = deeper(p, at);
    if (s == HXQ_OK)
        s = unary(p, 0, &a);
    if (s == HXQ_OK)
        s = a_value(p, &a);
    if (s != HXQ_OK)
        return s;
    p->depth--;
    xr_init(out, hxq_x_neg(p->q, a.n), at);
    return out->n >= 0 ? HXQ_OK : built(p, at, at, 0);
}

/* left op right, for arith and term */
static hxq_status binary(ql *p, xr *left, int op, size_t at, const xr *right)
{
    hxq_status s = a_value(p, left);
    if (s == HXQ_OK)
        s = a_value(p, right);
    if (s != HXQ_OK)
        return s;
    left->n = hxq_x_arith(p->q, (hxq_arith)op, left->n, right->n);
    left->is_path = left->is_value = 0;
    left->agg = -1; /* (no aggregate alone any more) */
    left->agg_plain = 0;
    return left->n >= 0 ? HXQ_OK : built(p, at, at, 0);
}

static hxq_status term(ql *p, int cstart, xr *out)
{
    hxq_status s = unary(p, cstart, out);
    while (s == HXQ_OK) {
        size_t at;
        int op;
        xr b;
        ws(p);
        at = p->i;
        if (at >= p->n)
            break;
        op = p->s[at] == '*' ? HXQ_MUL : p->s[at] == '/' ? HXQ_DIV
           : p->s[at] == '%' ? HXQ_MOD : -1;
        if (op < 0)
            break;
        p->i++;
        s = unary(p, 0, &b);
        if (s == HXQ_OK)
            s = binary(p, out, op, at, &b);
    }
    return s;
}

static hxq_status arith(ql *p, int cstart, xr *out)
{
    hxq_status s = term(p, cstart, out);
    while (s == HXQ_OK) {
        size_t at;
        int op;
        xr b;
        ws(p);
        at = p->i;
        if (at >= p->n || (p->s[at] != '+' && p->s[at] != '-'))
            break;
        op = p->s[at] == '+' ? HXQ_ADD : HXQ_SUB;
        p->i++;
        s = term(p, 0, &b);
        if (s == HXQ_OK)
            s = binary(p, out, op, at, &b);
    }
    return s;
}

/* A comparison operator at p->i, taken: 1 and *op, else 0. */
static int cmp_op(ql *p, hxq_op *op)
{
    const uint8_t *c;
    size_t left;
    ws(p);
    c = p->s + p->i;
    left = p->n - p->i;
    if (left >= 2 && c[0] == '!' && c[1] == '=') {
        *op = HXQ_NE;
        p->i += 2;
    } else if (left >= 2 && c[0] == '<' && c[1] == '=') {
        *op = HXQ_LE;
        p->i += 2;
    } else if (left >= 2 && c[0] == '>' && c[1] == '=') {
        *op = HXQ_GE;
        p->i += 2;
    } else if (left >= 1 && c[0] == '=') {
        *op = HXQ_EQ;
        p->i += 1;
    } else if (left >= 1 && c[0] == '<') {
        *op = HXQ_LT;
        p->i += 1;
    } else if (left >= 1 && c[0] == '>') {
        *op = HXQ_GT;
        p->i += 1;
    } else {
        return 0;
    }
    return 1;
}

/* arith [ op arith | in [values] ]: a truth, or (with neither) the value */
static hxq_status comparison(ql *p, int cstart, xr *out)
{
    size_t at;
    hxq_op op = HXQ_EQ;
    xr l, r;
    hxq_status s;
    ws(p);
    at = p->i;
    s = arith(p, cstart, &l);
    if (s != HXQ_OK)
        return s;
    ws(p);
    if (keyword(p, "in")) {
        const hxq_value *v = NULL;
        uint32_t nv = 0;
        if (l.is_bool)
            return bad(p, l.at, "a condition is not a value");
        p->ops.n = 0;
        p->lit.n = 0;
        p->lit.nomem = 0;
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
        s = operands(p, &v, &nv);
        if (s != HXQ_OK)
            return s;
        xr_init(out, hxq_q_inx(p->q, l.n, v, nv), at);
        out->is_bool = 1;
        if (out->n < 0)
            return built(p, at, at, 0);
        return leaf_taken(p, out->n, l.at);
    }
    if (!cmp_op(p, &op)) {
        *out = l; /* a value, or a truth in brackets */
        return HXQ_OK;
    }
    if (l.is_bool)
        return bad(p, l.at, "a condition is not a value");
    s = arith(p, 0, &r);
    if (s != HXQ_OK)
        return s;
    if (r.is_bool)
        return bad(p, r.at, "a condition is not a value");
    if (l.star_at != (size_t)-1 && r.star_at != (size_t)-1)
        return bad(p, r.star_at, "[*] on one side only");
    xr_init(out, hxq_q_cmpx(p->q, l.n, op, r.n), at);
    out->is_bool = 1;
    if (out->n < 0)
        return built(p, at, at, 0);
    {
        size_t opat;
        hxq_op o2;
        ws(p);
        opat = p->i;
        if (cmp_op(p, &o2))
            return bad(p, opat, "one comparison at a time");
    }
    return leaf_taken(p, out->n, l.at);
}

static hxq_status not_(ql *p, int cstart, xr *out)
{
    size_t at;
    hxq_status s;
    xr x;
    ws(p);
    at = p->i;
    if (!keyword(p, "not"))
        return comparison(p, cstart, out);
    s = deeper(p, at);
    if (s == HXQ_OK)
        s = not_(p, 1, &x);
    if (s == HXQ_OK)
        s = a_cond(p, &x);
    if (s != HXQ_OK)
        return s;
    p->depth--;
    xr_init(out, hxq_q_not(p->q, x.n), at);
    out->is_bool = 1;
    return out->n >= 0 ? HXQ_OK : built(p, at, at, 0);
}

static hxq_status and_(ql *p, int cstart, xr *out)
{
    hxq_status s = not_(p, cstart, out);
    while (s == HXQ_OK) {
        size_t at;
        xr b;
        ws(p);
        at = p->i;
        if (!word_at(p, at, "and"))
            break;
        s = a_cond(p, out);
        if (s != HXQ_OK)
            break;
        p->i += 3;
        s = not_(p, 1, &b);
        if (s == HXQ_OK)
            s = a_cond(p, &b);
        if (s != HXQ_OK)
            break;
        out->n = hxq_q_and(p->q, out->n, b.n);
        if (out->n < 0)
            s = built(p, at, at, 0);
    }
    return s;
}

static hxq_status or_(ql *p, int cstart, xr *out)
{
    hxq_status s = and_(p, cstart, out);
    while (s == HXQ_OK) {
        size_t at;
        xr b;
        ws(p);
        at = p->i;
        if (!word_at(p, at, "or"))
            break;
        s = a_cond(p, out);
        if (s != HXQ_OK)
            break;
        p->i += 2;
        s = and_(p, 1, &b);
        if (s == HXQ_OK)
            s = a_cond(p, &b);
        if (s != HXQ_OK)
            break;
        out->n = hxq_q_or(p->q, out->n, b.n);
        if (out->n < 0)
            s = built(p, at, at, 0);
    }
    return s;
}

/* A whole filter: a truth. */
static hxq_status filter(ql *p, hxq_qn *root)
{
    xr x;
    hxq_status s = or_(p, 1, &x);
    if (s == HXQ_OK)
        s = a_cond(p, &x);
    if (s == HXQ_OK)
        *root = x.n;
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
        int desc = 0;
        xr k;
        s = arith(p, 1, &k); /* (its first operand a path, as always) */
        if (s != HXQ_OK)
            return s;
        if (hxq__buf_put(&p->ord_at, &k.at, sizeof k.at) != 0)
            return HXQ_E_NOMEM;
        if (k.is_bool)
            return bad(p, k.at, "a condition is not a value");
        if (keyword(p, "desc"))
            desc = 1;
        else
            keyword(p, "asc");
        s = hxq_query_orderx(p->q, k.n, desc);
        if (s != HXQ_OK)
            return s;
    } while (punct(p, ','));
    return HXQ_OK;
}

static hxq_status as_name(ql *p, hxq_path **path, const char **name, size_t *nlen);

/* group by item {, item} ("group" taken): a path, or an expression (a
 * path too) named with as */
static hxq_status group(ql *p)
{
    hxq_status s;
    if (!keyword(p, "by"))
        return bad(p, p->i, "expected 'by'");
    do {
        size_t perr = 0, nlen = 0;
        const char *name = NULL;
        hxq_path *np = NULL;
        xr g;
        s = arith(p, 1, &g); /* (its first operand a path, as always) */
        if (s != HXQ_OK)
            return s;
        if (g.is_bool)
            return bad(p, g.at, "a condition is not a value");
        ws(p);
        if (g.is_path && !word_at(p, p->i, "as")) {
            s = hxq__query_group_n(p->q, (const char *)p->s + g.at, g.end - g.at, &perr);
            if (s == HXQ_E_INVALID)
                return perr == (size_t)-1 ? bad(p, g.at, "name used twice")
                                          : bad(p, g.at + perr, "bad path");
            if (s != HXQ_OK)
                return s;
            continue;
        }
        if (!word_at(p, p->i, "as"))
            return bad(p, g.at, "name it with as");
        p->i += 2;
        s = as_name(p, &np, &name, &nlen);
        if (s != HXQ_OK)
            return s;
        s = hxq__query_groupx_n(p->q, g.n, name, nlen);
        hxq__path_free(p->mem, np);
        if (s == HXQ_E_INVALID)
            return bad(p, g.at, "name used twice");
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

/* select item {, item} ("select" taken): a path or an aggregate of a path
 * or *, [as name]; any other expression (aggregates in it too), as name */
static hxq_status select_(ql *p)
{
    hxq_status s;
    do {
        size_t at, perr = 0, nlen = 0;
        const char *name = NULL;
        hxq_path *np = NULL;
        xr x;
        ws(p);
        at = p->i;
        p->in_select = 1;
        s = arith(p, 1, &x); /* (its first operand a path, as always) */
        p->in_select = 0;
        if (s != HXQ_OK)
            return s;
        if (x.is_bool)
            return bad(p, x.at, "a condition is not a value");
        if (x.is_path || x.agg < 0) { /* a plain item, or computed: a field */
            if (hxq__buf_put(&p->fld_at, &at, sizeof at) != 0)
                return HXQ_E_NOMEM;
        }
        ws(p);
        if (word_at(p, p->i, "as")) {
            p->i += 2;
            s = as_name(p, &np, &name, &nlen);
            if (s != HXQ_OK)
                return s;
        }
        if (x.is_path) {
            s = hxq__query_field_n(p->q, (const char *)p->s + x.at, x.end - x.at, name, nlen,
                                   &perr);
            if (s == HXQ_E_INVALID && perr != (size_t)-1)
                s = bad(p, x.at + perr, "bad path");
            else if (s == HXQ_E_INVALID)
                s = bad(p, at, "a name must be UTF-8, and not empty");
        } else if (x.agg >= 0 && x.agg_plain) {
            s = hxq__query_agg_n(p->q, x.agg, x.arg_len ? (const char *)p->s + x.arg : NULL,
                                 x.arg_len, name, nlen, &perr);
            if (s == HXQ_E_INVALID)
                s = perr == (size_t)-1 ? bad(p, at, "name used twice")
                                       : bad(p, x.arg + perr, "bad path");
        } else if (!name) {
            s = bad(p, at, "name it with as");
        } else {
            s = hxq__query_selectx_n(p->q, x.n, name, nlen);
            if (s == HXQ_E_INVALID)
                s = bad(p, at, x.agg >= 0 ? "name used twice" : "a name must be UTF-8, and not empty");
        }
        if (np)
            hxq__path_free(p->mem, np);
        if (s != HXQ_OK)
            return s;
    } while (punct(p, ','));
    return HXQ_OK;
}

/* in the order of HXQ__ACT_* */
static const char *const act_words[] = { "set", "unset", "push", "add", "pull", NULL };

/* An action's word at i with a path after it: which (-1: none). Not
 * before `in`, '-' or a '[' that touches it: set in [1], set -1 > 2 and
 * set[0] = 1 are filters. */
static int act_at(const ql *p, size_t i)
{
    int k;
    for (k = 0; act_words[k]; k++)
        if (word_at(p, i, act_words[k])) {
            size_t end = i + strlen(act_words[k]), j = after_word(p, end, 0);
            uint8_t c = j < p->n ? p->s[j] : 0;
            if (c == '"' || (c == '[' && j > end))
                return k;
            return j < p->n && c != '-' && name_byte(c) && !word_at(p, j, "in") ? k : -1;
        }
    return -1;
}

/* action {, action}: set and unset go on without their word (set a = 1,
 * b = 2) */
static hxq_status actions(ql *p)
{
    int kind = -1;
    do {
        size_t start = 0, len = 0, star, perr = (size_t)-1;
        hxq_status s;
        int k;
        xr v;
        ws(p);
        k = act_at(p, p->i);
        if (k >= 0) {
            p->i += strlen(act_words[k]);
            kind = k;
        } else if (kind != HXQ__ACT_SET && kind != HXQ__ACT_UNSET) {
            return bad(p, p->i, "expected 'set', 'unset', 'push', 'add' or 'pull'");
        }
        s = path_span(p, &start, &len);
        if (s != HXQ_OK)
            return s;
        star = hxq__path_star_at((const char *)p->s + start, len);
        if (star != (size_t)-1)
            return bad(p, start + star, "[*] not in an action's path");
        xr_init(&v, -1, p->i);
        if (kind == HXQ__ACT_SET && !punct(p, '='))
            return bad(p, p->i, "expected '='");
        if (kind != HXQ__ACT_UNSET) {
            p->in_pull = kind == HXQ__ACT_PULL;
            p->at_elem = (size_t)-1;
            s = arith(p, 0, &v);
            if (s == HXQ_OK && !(p->in_pull && v.is_bool)) { /* (else a condition) */
                s = a_value(p, &v);
                if (s == HXQ_OK && p->at_elem != (size_t)-1)
                    s = bad(p, p->at_elem, ONLY_ELEM);
            }
            p->in_pull = 0;
            if (s != HXQ_OK)
                return s;
        }
        s = hxq__query_act_n(p->q, kind, (const char *)p->s + start, len, v.n, &perr);
        if (s == HXQ_E_INVALID)
            return perr == (size_t)-1
                       ? bad(p, start, "a second action on this path, or inside it")
                       : bad(p, start + perr, "bad path");
        if (s != HXQ_OK)
            return s;
    } while (punct(p, ','));
    return HXQ_OK;
}

/* each ( path [, filter] ), the word at p->i and '(' after it */
static hxq_status each(ql *p)
{
    size_t start = 0, len = 0, star, perr = 0;
    hxq_qn f = -1;
    hxq_status s;
    p->i = after_word(p, p->i, 4) + 1; /* past '(' */
    s = path_span(p, &start, &len);
    if (s != HXQ_OK)
        return s;
    star = hxq__path_star_at((const char *)p->s + start, len);
    if (star != (size_t)-1)
        return bad(p, start + star, "[*] not in each()'s path");
    if (punct(p, ',')) {
        p->in_elem++;
        s = filter(p, &f);
        p->in_elem--;
    } else {
        f = hxq_q_all(p->q, NULL, 0);
        s = f >= 0 ? HXQ_OK : built(p, start, start, 0);
    }
    if (s != HXQ_OK)
        return s;
    if (!punct(p, ')'))
        return bad(p, p->i, "expected ',' or ')'");
    s = hxq__query_each_n(p->q, (const char *)p->s + start, len, f, &perr);
    return s == HXQ_OK ? s : built(p, start, start, perr);
}

/* The [*] of the rows' paths: one array's, one a path. */
static hxq_status stars(ql *p)
{
    int why = 0;
    const hxq_path *b = hxq__query_bad_star(p->q, &why);
    size_t k, at = 0;
    hxq_qn x;
    if (!b)
        return HXQ_OK;
    for (k = 0; k + sizeof x + sizeof at <= p->star_at.n; k += sizeof x + sizeof at) {
        memcpy(&x, p->star_at.p + k, sizeof x);
        memcpy(&at, p->star_at.p + k + sizeof x, sizeof at);
        if (hxq__path_eq(hxq__query_path_of(p->q, x), b))
            break;
    }
    return bad(p, at, why == 1 ? "one array at a time"
                      : why == 2 ? "only one [*] in a row's path"
                                 : "[*] in order by needs rows per element");
}

static hxq_status query(ql *p)
{
    hxq_status s = HXQ_OK;
    int update, had_where = 0;
    int had_order = 0, had_limit = 0, had_offset = 0, had_group = 0, had_select = 0;
    int had_having = 0, had_each = 0;
    size_t having_at = 0, each_at = 0;
    uint64_t v;
    ws(p);
    update = act_at(p, p->i) >= 0;
    if (update) {
        s = actions(p);
        had_where = s == HXQ_OK && keyword(p, "where");
    }
    if (update ? had_where : p->i < p->n && !clause_at(p, p->i)) {
        hxq_qn root;
        s = filter(p, &root);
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
            p->in_rows = 1;
            s = order(p);
            p->in_rows = 0;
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
        } else if (update) {
            if (word_at(p, at, "group") || word_at(p, at, "select") || word_at(p, at, "having") ||
                (word_at(p, at, "each") && clause_at(p, at)))
                return bad(p, at, "an update gives no rows");
            return bad(p, at, had_order || had_limit || had_offset
                                  ? "expected 'order by', 'limit' or 'offset'"
                              : had_where
                                  ? "expected 'and', 'or', 'order by', 'limit' or 'offset'"
                                  : "expected ',', 'where', 'order by', 'limit' or 'offset'");
        } else if (keyword(p, "group")) {
            if (had_group++)
                return bad(p, at, "a second 'group by'");
            p->in_rows = 1;
            s = group(p);
            p->in_rows = 0;
        } else if (keyword(p, "select")) {
            if (had_select++)
                return bad(p, at, "a second 'select'");
            p->in_rows = 1;
            s = select_(p);
            p->in_rows = 0;
        } else if (word_at(p, at, "each") && clause_at(p, at)) {
            if (had_each++)
                return bad(p, at, "a second 'each'");
            each_at = at;
            s = each(p);
        } else if (keyword(p, "having")) {
            hxq_qn root;
            if (had_having++)
                return bad(p, at, "a second 'having'");
            having_at = at;
            p->in_having = p->in_rows = 1;
            s = filter(p, &root);
            p->in_having = p->in_rows = 0;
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
    if (s == HXQ_OK && had_each && !hxq__query_has_rows(p->q))
        return bad(p, each_at, "each() needs group by or select");
    if (s == HXQ_OK)
        s = stars(p);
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

static void ql_begin(ql *p, hxq_mem *mem, const char *text, size_t len)
{
    memset(p, 0, sizeof *p);
    p->mem = mem;
    p->s = (const uint8_t *)text;
    p->n = len;
    hxq__buf_init(&p->lit, mem);
    hxq__buf_init(&p->ops, mem);
    hxq__buf_init(&p->vals, mem);
    hxq__buf_init(&p->ord_at, mem);
    hxq__buf_init(&p->fld_at, mem);
    hxq__buf_init(&p->leaf_at, mem);
    hxq__buf_init(&p->star_at, mem);
}

static void ql_end(ql *p)
{
    hxq__buf_free(&p->fld_at);
    hxq__buf_free(&p->leaf_at);
    hxq__buf_free(&p->star_at);
    hxq__buf_free(&p->lit);
    hxq__buf_free(&p->ops);
    hxq__buf_free(&p->vals);
    hxq__buf_free(&p->ord_at);
}

/* An index's expression (out) or filter (out NULL), read as an order key's
 * and a query's are, and nothing after it. */
static hxq_status ix_text(hxq_query *q, const char *text, size_t n, int32_t *out,
                          size_t *err_at)
{
    ql p;
    hxq_status s;
    hxq_qn root = -1;
    xr x;
    ql_begin(&p, hxq__query_mem(q), text, n);
    p.q = q;
    if (out) {
        s = arith(&p, 1, &x);
        if (s == HXQ_OK)
            s = a_value(&p, &x);
        root = x.n;
    } else {
        s = filter(&p, &root);
    }
    if (s == HXQ_OK) {
        ws(&p);
        if (p.i < p.n)
            s = bad(&p, p.i, "");
        else if (out ? !hxq__query_part_ok(q, root) : hxq_query_where(q, root) != HXQ_OK)
            s = bad(&p, 0, "");
        else if (hxq__query_has_params(q))
            s = bad(&p, 0, "");
    }
    ql_end(&p);
    if (s == HXQ_OK && out)
        *out = root;
    if (s != HXQ_E_SYNTAX)
        return s;
    if (err_at)
        *err_at = p.err_at;
    return HXQ_E_INVALID;
}

hxq_status hxq__ql_part(hxq_query *q, const char *text, size_t n, int32_t *out, size_t *err_at)
{
    return ix_text(q, text, n, out, err_at);
}

hxq_status hxq__ql_where(hxq_query *q, const char *text, size_t n, size_t *err_at)
{
    return ix_text(q, text, n, NULL, err_at);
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
    ql_begin(&p, docs->mem, text, len);
    s = hxq_query_new(docs, &p.q);
    if (s != HXQ_OK)
        return s;
    s = query(&p);
    ql_end(&p);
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
