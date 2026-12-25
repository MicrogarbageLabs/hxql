# hxql queries

This document defines hxql's query language (the QL) and the meaning of a
query, whether it is written in the QL or built in C. It is normative: the
code (`src/hxq_query.c`, `src/hxq_ql.c`) and the tests (`tests/query.c`,
`tests/ql.c`) follow it.

A query selects documents of one collection, and optionally orders them and
takes a slice of them:

```
age >= 30 and (name = ? or tags[0] in ["a", "b"]) order by age desc limit 10
```

or, with `group by` or `select`, gives rows computed from them instead
(section 3, "Aggregates"):

```
temp > 20 group by sensor select count(*), avg(temp) as mean order by mean desc limit 3
```

and `select` of plain paths gives a few fields of each document (a
projection, section 3, "Projections"):

```
age >= 30 select name, address.city as city order by age desc limit 10
```

```c
hxq_query *q;
hxq_cursor *cur;
size_t at;
const char *msg;
if (hxq_query_parse(docs, text, strlen(text), &q, &at, &msg) == HXQ_E_SYNTAX)
    printf("at byte %zu: %s\n", at, msg);
hxq_query_bind(q, 1, hxq_v_text("Ann"));
hxq_query_open(docs, "people", q, &cur);
```

## 1. Text

A query is a sequence of bytes, of a given length (a NUL is just a byte,
and never ends the text). It is not required to be UTF-8, except inside
string literals, where JSON's rules apply.

**Blanks** are space, tab, CR and LF. They may appear between any two
tokens and are needed only where two tokens would otherwise run together:
between two words, and between a number and a word (`x = 1or y = 2` is a
bad number, `1or`).

**Keywords** are matched without regard to ASCII case (`and`, `AND`,
`And`). A keyword is a whole word: `nota` and `orders` are names. These
keywords are **reserved**, and cannot begin a path unquoted:

```
and  or  not  in  exists  order  by  asc  desc  limit  offset
```

The value words `true`, `false`, `null`, `nan`, `inf` are keywords only
where a value is expected; elsewhere they are names (`null = 1` compares
the field called `null`). So are the words of rows, which are **not
reserved**: `group` begins a clause only when `by` follows it; `select`
begins one where a clause may begin, and at the very start of a query
unless an operator, `in`, `.` or `[` follows it, or nothing does;
`having` begins one where a clause may begin except at the very start
(there it is a path); `as` is a word only after a `select` item, the
aggregates' names only before `(` inside `select`, and `distinct` only
right after `count(` with a path after it (`count(distinct)` and
`count(distinct.x)` count a field called `distinct`). Anywhere else each
is a name (`group = 1`, `select > 2`, `having = 1` and `count = 3`
compare fields). A query whose only clause would be a `having` at the
start writes another clause first, as their order is free.

A **name byte** is an ASCII letter or digit, `_`, `$`, `-`, or any byte
from 0x80 up.

## 2. Grammar

```
query      = blanks [ filter ] { clause }                      (each clause at most once)
clause     = "order" "by" key { "," key }
           | "limit" count
           | "offset" count
           | "group" "by" path { "," path }
           | "select" item { "," item }
           | "having" filter
key        = path [ "asc" | "desc" ]
item       = agg [ "as" name ] | path [ "as" name ]
agg        = "count" "(" "*" ")"
           | "count" "(" "distinct" path ")"
           | ( "count" | "sum" | "min" | "max" | "avg" ) "(" path ")"
name       = one path segment: a name, or quoted

filter     = and-expr { "or" and-expr }
and-expr   = not-expr { "and" not-expr }
not-expr   = "not" not-expr | primary
primary    = "(" filter ")"
           | "exists" "(" path ")"
           | path "in" "[" [ value { "," value } ] "]"
           | path op value
op         = "=" | "!=" | "<" | "<=" | ">" | ">="

value      = string | number | bytes | "true" | "false" | "null"
           | "nan" | "inf" | "-inf" | param
param      = "?" | "?" digit1-9 { digit }
count      = digit { digit }                               (at most 2^64 - 1)
```

`not` binds tighter than `and`, and `and` tighter than `or`; both are
left-associative and their order does not change the result. The clauses
may come in any order, but only after the filter: `limit 3 order by a` is
the same as `order by a limit 3`. A query that is empty or only blanks
selects every document.

### Paths

A path names a value inside a document, the same way everywhere in hxql:

```
path     = step0 { "." segment | "[" index "]" | "[*]" }
step0    = segment | "[" index "]" | "[*]"
segment  = name-byte { name-byte } | quoted
quoted   = '"' { any byte but '"' and '\', or '\"', or '\\' } '"'
index    = "0" | digit1-9 { digit }                        (at most 2^32 - 1)
```

`a.b.c`, `items[2]`, `items[0].name`, `"odd.name".x`, `"order"`,
`tags[*]`, `items[*].price`, `m[*][*]`. No blanks inside a path. `[*]` is
each element of an array (Filters, below); only a filter takes a path
with it: in `order by`, `group by`, `select` and `having` it is an error
("[*] only in a filter", "[*] not in having"), and so it is from the C
builders (`HXQ_E_INVALID`). A quoted `"[*]"` is a field so named. A quoted segment takes any bytes (it is how a reserved word,
or a name with `.` or blanks in it, is written); only `\"` and `\\` are
escapes there.

### Literals

* **Strings** are JSON strings (RFC 8259): `"Ann"`, `"café"`, with
  JSON's escapes, and must be valid UTF-8.
* **Numbers** are JSON numbers, read as a document's numbers are: a number
  without fraction or exponent that fits int64 (or uint64, when not
  negative) is an integer; any other is a double (`1.0`, `1e3`,
  `18446744073709551616`). A number too large for a double is an error.
  `-0` is the double -0.0 (which equals 0). `nan`, `inf` and `-inf` are
  those doubles.
* **Bytes** are `h"..."` (or `H"..."`) with an even number of hex digits:
  `h""`, `h"00ff"`.
* **Parameters**: `?N` is parameter N (N from 1 to 2^31 - 1); a bare `?` is
  one more than the highest parameter before it (so `? ? ?` are 1, 2, 3,
  and `?5 ?` are 5, 6). Each is given a value with `hxq_query_bind` before
  the query runs; running it with one unbound is `HXQ_E_INVALID`.

Arrays and maps are not values: a comparison has a scalar on its right.

## 3. Meaning

### Values and classes

Every value in a document has a **class**, and the classes are ordered:

| order | class    | values                                                   |
|-------|----------|----------------------------------------------------------|
| 1     | null     | `null`                                                   |
| 2     | boolean  | `false` < `true`                                         |
| 3     | number   | integers and floats together, by their exact value       |
| 4     | text     | by UTF-8 bytes (which is code point order), then length  |
| 5     | bytes    | by bytes, then length                                    |
| 6     | array    | element by element, then by length                       |
| 7     | map      | entry by entry (key as text, then value), then by count  |

Numbers compare by exact mathematical value, whatever their encoding:
`1 = 1.0`, `9007199254740993 > 9007199254740992.0`, `18446744073709551615
< 18446744073709551616.0`. `-0.0 = 0`. **NaN equals NaN and is greater
than every other number**, including infinity. These rules give a total
order on all values, which `order by` uses.

### Filters

A path that leads nowhere (a field that is not there, an index past the
end, a step into something that is not a map or an array) is **missing**.
Arrays are searched only by `[*]`: `tags = "a"` compares the whole `tags`
value, `tags[0] = "a"` its first element, and `tags[*] = "a"` each of its
elements.

A path with `[*]` **reaches a set of values**: at each `[*]`, every element
of the array there, and the rest of the path from each (`items[*].price`:
each element's `price`, where it has one; `m[*][*]`: each element of each
element). A `[*]` step into anything but an array reaches nothing, and
so does one into an empty array: a value that is not an array is not
taken as an array of one. A condition on such a path holds when **any**
value it reaches satisfies it, as below for one value; `exists(p)` when
it reaches any; and `p != v` is still exactly `not (p = v)`: no value it
reaches equals `v`. Each condition stands alone: `items[*].a = 1 and
items[*].b = 2` holds when one element has `a` 1 and another (or the
same) `b` 2.

* `path op value` is true when the value at `path` is present, has the
  same class as `value`, and compares as `op` says. Otherwise it is false.
  So `age > 30` is false for `"age": "old"`, and `x < 5` is false for
  `x: null`.
* `path != value` is exactly `not (path = value)`: true also when `path`
  is missing or of another class.
* `path in [v1, v2, ...]` is `path = v1 or path = v2 or ...`; `in []` is
  false.
* `exists(path)` is true when `path` is present (with any value,
  `null` included).
* `and`, `or`, `not` are the usual two-valued logic: for any filter `f`,
  `f and not f` selects nothing and `f or not f` everything.

### Expired documents

A document written with an expiry (format 8.0, `hxq_doc_put_expiring`)
is **not in its collection** once the database's clock reads that time:
no filter selects it, no order places it, and `limit` and `offset` never
count it; a query sees exactly the documents a get would find. The clock
is read when the query reads each document, so time set back brings one
back (until it is deleted). Its collection's count still includes it
until then.

### Order, limit, offset

Without `order by`, results come in no defined order. (Today: a query
that reads its collection whole reads it in id order when the database's
ordered index is built, reading only that collection's keys, and else in
the order the documents were last written, reading every key. Neither is
promised.)

With `order by k1, k2, ...`, documents are ordered by the value at `k1`,
then `k2`, ..., then by **id** (bytewise, shorter first on a tie), so the
order is total. A missing value comes before every present value. `desc`
reverses one key entirely (missing values then come last); ids still break
ties in ascending order.

`offset n` skips the first n results and `limit n` returns at most n of
the rest. They apply after ordering; without an order they apply to the
unordered results.

### Projections

A query with `select` items that are all plain paths, and no `group by`,
is a **projection**: it selects, orders and slices documents exactly as
it would without the `select` (its `order by` names document paths, and
it uses indexes as that query does), and gives each document as a
**row** of its items: a map (in the deterministic encoding) with each
item's name (its text as written, `n.x` or `"a"`, or its `as` name) and
the document's value at the path, as the document has it (not in the
canonical form below: the row is one document's), absent when the path
is missing there. A cursor gives each row with its document's id. Two
items with one name are an error (`name used twice`); a path's field
stays one flat field (`a.b`, not `a` holding `b`).

### Aggregates

A query with `group by` or `select` (or, in C, `hxq_query_group` or
`hxq_query_agg`) is an **aggregate query**: its filter selects documents
as any query's does (expired documents are not among them), and it gives
**rows** computed from them instead.

**Groups.** The matching documents are grouped by their values at the
`group by` paths: two documents are in one group when, at every group
path, both values are equal (`=` above: `1` and `1.0` are one group, so
are `0` and `-0.0`, and every NaN) or both are missing. Without
`group by` there is one group, of every matching document, and it gives
a row even when nothing matched; with it, a group per distinct key, and
no rows when nothing matched.

**Rows.** A row is a document: a map (in the deterministic encoding, its
keys in that order) with

* for each group path, its text as written (`sensor`, `a.b`) and the
  group's value there; the field is absent from the row when the group is
  the documents where that path is missing;
* for each aggregate, its name (the `as` name, else its text as written:
  `count(*)`, `avg(temp)`, `sum(a.b)`) and its result.

Two fields of a row may not have the same name (`name used twice`). A
cursor gives each row with an empty id.

A plain path among the `select` items must be a group path (`not a group
path: use an aggregate`), and gives that group's field its name:
`group by sensor select sensor as s, count(*)` has fields `s` and
`count(*)`. The field is in the row with or without the item. A group
path's own text stays taken: no other field may be named so. Plain
items and aggregates without `group by` are the same error.

**Canonical values.** A group's value, and a `min` or `max`, is written
in one form for all the values equal to it, so that a row never depends
on which document was read first: a number that is integral and fits
int64 or uint64 is an integer, any other number a double, and so on
inside arrays and maps. (`1.0` shows as `1`, `-0.0` as `0`.)

**The aggregates**, over a group's documents:

| aggregate     | result                                                                      |
|---------------|-----------------------------------------------------------------------------|
| `count(*)`    | how many documents                                                          |
| `count(p)`    | how many have `p` present (with any value, `null` too, as `exists(p)`)       |
| `sum(p)`      | the total of the numbers at `p` (values of other classes are passed over)    |
| `avg(p)`      | their mean; `null` when there are none                                      |
| `min(p)`      | the least value at `p`, of any class, in the order above; `null` if none     |
| `max(p)`      | the greatest                                                                |
| `count(distinct p)` | how many distinct values `p` has, by `=` above (`1` and `1.0` are one, so is every NaN; `null` is one); `0` if none |

Sums and means are **exact**: the total is computed exactly, whatever the
order the documents come in, and rounded once, so an index never changes
it. `sum` is an integer when every number summed is an integer and the
total fits int64 (or uint64); otherwise it is the exact total rounded to
the nearest double (ties to even), infinite beyond the largest. `avg` is
the exact mean rounded to the nearest double. Either is NaN when a NaN
was among the numbers, or both infinities; infinite when one infinity
was. `sum` over no numbers is `0`.

**Having** keeps the rows that satisfy its filter, before `order by`,
`offset` and `limit`. Its paths name fields of the rows as `order by`'s
keys do (below); the filter rules are the same as on documents (a
missing field, classes, `exists`, `in`, `not`, parameters):
`group by sensor select avg(temp) as m, count(*) as n having m > 25 and
n >= 3`. It is an error in a query that is not an aggregate query
("having needs group by or select").

**Order, limit, offset** apply to the rows. `order by` names a field of
the rows: a group path (the same path, however written), or a name in
`select` written as one name (an aggregate's, `order by mean`, `order by
"count(*)"`, or a plain item's for its group); anything else is an error
("not a field of the rows"). A
missing field comes first, as for documents. Rows that tie, and every
row of a query without `order by`, go by their group values (in
`group by` order, missing first), so the rows' order is always defined.

**Memory**: every group is held in memory while the rows are computed
(`HXQ_E_NOMEM` if they do not fit), as an order's matches are, with a
`count(distinct p)`'s set of the distinct values it met, except when the
groups come in an index's order (section 5): then one group's values at
a time.

### Nesting

A filter is a tree. A comparison, `in` or `exists` is one level; each `not`
adds one, and so does each `and` inside an `or` or `or` inside an `and`.
Brackets add nothing, and neither does a chain: `a and b and c and ...` is
one level above its parts however long it is. A tree deeper than 64 levels
is refused (`HXQ_E_SYNTAX`, "nested too deep", from the QL;
`HXQ_E_TOO_LARGE` from the builders). So that a pathological text cannot
exhaust the stack, the parser also refuses more than 64 brackets or `not`s
open at once.

## 4. Errors

`hxq_query_parse` returns `HXQ_E_SYNTAX` for text that does not follow
this grammar, with the byte offset where it went wrong and a short message;
no query is made. The offset is the start of the token that could not be
taken (or the length of the text, at its end), except:

* inside a string or number, the byte JSON's reader stopped at (a string
  with bad UTF-8 is reported at its opening quote);
* inside a path, the offending byte of the path (an index too large: its
  last digit);
* an unterminated string, name, index or bytes literal: where it began;
* a tree too deep: the `not`, `and` or `or` that made it too deep.

Other statuses: `HXQ_E_INVALID` for bad arguments (no output pointer, no
docs handle, NULL text with a length); `HXQ_E_NOMEM`. Running a query is
described with `hxq_query_open` in `include/hxq_doc.h`: `HXQ_NOT_FOUND`
for a collection that is not there, `HXQ_E_INVALID` for an unbound
parameter, `HXQ_E_CORRUPT` for a stored document that is not well formed.

## 5. Indexes

`hxq_index_create(docs, coll, paths)` declares a secondary index on the
values at a path, or (a **compound** index, format 9.0) at a list of 2 to
4 paths, `"sensor, t"`, ordered by the first path's value, then the
next's, and so on (a missing value first at each). **An index never
changes a result**: a query gives the same documents, in the same order
where it has one, with or without indexes; it only changes how many
documents are read. (Without an order, the order results come in may
differ, and so may which ones `limit` and `offset` pick.)

A query uses at most one index, through the conditions joined by the
top-level `and`s on its paths. On an index of paths `p1, ..., pk` it uses:

* `pi = v` or `pi in [...]` on its first `j` paths (`j` may be 0; the
  first such condition on each path): only the combinations of those
  values are read. Past the first path, a prefix whose `in` lists make
  more than 256 combinations uses fewer of its paths;
* then ranges (`<`, `<=`, `>`, `>=`) on path `j + 1`, combined: only their
  part of each combination is read;
* and an `order by` whose first key is `p1`, or (with one combination)
  any of `p1` to `p(j+1)`: documents are read in that order, and with a
  `limit` reading stops early.

Among the indexes, the one with the longest prefix of `=` and `in` wins,
then one that gives the order, then one with ranges, then the one whose
first such condition comes first in the filter, then the first declared.
For indexes of one path this is: `path = v` or `path in [...]` on an
indexed path; otherwise an `order by` whose first key is an indexed path;
otherwise ranges on an indexed path.

`!=`, `exists`, `not` and conditions under an `or` do not use an index.

A **multikey** index (format 10.0) has one path with `[*]`, at most one
(`"tags[*]"`, `"author, tags[*]"`, `"items[*].sku"`): a document has an
entry for each distinct key among the values that path reaches (`[1,
1.0]` gives one), each with the keys of its other paths, or one entry
with that path missing when it reaches nothing. Its conditions are those
on the path as written: `tags[*] = "x"`, `tags[*] in [...]` and ranges on
`tags[*]` use it, `tags = ...` and `tags[0] = ...` do not (nor does an
index of `tags` or `tags[0]` serve `tags[*]`). It is planned as above for
`=`, `in` and ranges on any of its paths, but **never for an order**, nor
for an aggregate's index plan below (an end, rows in its order, a run at
a time): a document may come once for each of its values. So a cursor
reading one keeps the record offsets of the documents it has read (8 to
16 bytes each, `HXQ_E_NOMEM` if they do not fit) and passes over one met
again: a post tagged `c` and `db` comes once from `tags[*] in ["c",
"db"]`. A multikey index is never unique (`HXQ_E_INVALID`); declaring one
below 10.0 is `HXQ_E_FORMAT`, two `[*]` paths `HXQ_E_INVALID`.

A **unique** index (`hxq_index_create_unique`, format 9.0) is planned as
any other; it also refuses a write that would give two documents of its
collection one value at its paths (one combination, for several), by
the equality of `=` here: `1` and `1.0` are one value, so are `[1]` and
`[1.0]`, and `null` is a value. A document missing any of its paths is
not checked. A write reads the documents whose index key is its new
value's, to compare their values: one for most values, more when values
share a key (text or bytes longer than 14 bytes that share their first
14, integers past 2^53 that round to one double, and every array or map
of a class).

An aggregate query chooses the same way (its `order by` orders the
rows, not the documents), except that, before that, an index can answer
it more directly:

* `min(p)` or `max(p)` alone, on an index where `p` is a path that
  every path before it has an `=` (`=`, not `in`), with no condition
  other than those and ranges on `p`: the index is read from that end
  (of the ranges' part of that combination), a run of equal keys at a
  time, until a run holds a document that matches and has not expired,
  instead of every document. So `sensor = "s1" select max(t)` reads one
  run of an index `sensor, t`;
* `group by p, ...` with `p` an index's first path, no `=` or `in` on an
  index's first path, and no `order by` or one whose first key is `p`:
  documents are read in the index's order, a run of equal keys at a
  time, so only that run's groups are in memory, and a `limit` stops the
  reading early;
* `count(distinct p)` alone, on an index as for `min` and `max`: the
  index is read a run of equal keys at a time, each run's distinct values
  counted in a set of its own and dropped, so only one run's values are
  in memory (runs hold different values);
* `count(*)` alone (once or more), with no filter and no `group by`, on a
  database without a clock (none can be hidden): the collection's count,
  with nothing read. With a clock, its count holds expired documents,
  so every one is read.

A document snapshot's query never reads an index's end or order: the
documents changed since come after the index's, out of its order.

Each document read is checked against the whole filter, and dropped if
it has expired: an index holds an expired document until it is deleted,
so its entry only costs a read.

An index lives in memory, in an AVL tree (hxds' `hxds_tree`): 40 to 80
bytes an entry, as its pool doubles when it fills, and 16 to 32 more for
each path of a compound index past the first; an entry a document, or for
a multikey index one for each distinct value it has there. It is built from the
collection's documents the first time a query wants it (so that query may
be slow, or `HXQ_E_NOMEM`), kept up to date by every write through the
docs handle, and built again after `hxq_docs_compact`, after
`hxq_docs_rollback` for the collections the transaction wrote to, and
after an `hxq_docs_refresh` that could not follow the writer record by
record (out of memory, or the writer compacted).

## 6. The same query in C

Every QL query is a call sequence on the builders, and the two give
identical results (the tests check this on random queries):

| QL                                  | C                                                          |
|-------------------------------------|------------------------------------------------------------|
| `a.b >= 30`                         | `hxq_q_cmp(q, "a.b", HXQ_GE, hxq_v_int(30))`               |
| `name = "Ann"`                      | `hxq_q_cmp(q, "name", HXQ_EQ, hxq_v_text("Ann"))`          |
| `x = 1.5`, `x = h"00ff"`            | `hxq_v_float(1.5)`, `hxq_v_bytes("\x00\xff", 2)`           |
| `x = true`, `x = null`              | `hxq_v_bool(1)`, `hxq_v_null()`                            |
| `x = ?2`                            | `hxq_v_param(2)`                                           |
| `x in [1, "a"]`                     | `hxq_q_in(q, "x", (hxq_value[]){...}, 2)`                  |
| `exists(x)`                         | `hxq_q_exists(q, "x")`                                     |
| `f and g`, `f or g`, `not f`        | `hxq_q_and(q, f, g)`, `hxq_q_or(q, f, g)`, `hxq_q_not(q, f)` |
| *(the whole filter)*                | `hxq_query_where(q, node)`                                 |
| `order by a desc, b`                | `hxq_query_order(q, "a", 1); hxq_query_order(q, "b", 0)`   |
| `limit 10 offset 20`                | `hxq_query_limit(q, 10); hxq_query_offset(q, 20)`          |
| `group by a, b.c`                   | `hxq_query_group(q, "a"); hxq_query_group(q, "b.c")`       |
| `select count(*), sum(x) as t`      | `hxq_query_agg(q, HXQ_AGG_COUNT, NULL, NULL); hxq_query_agg(q, HXQ_AGG_SUM, "x", "t")` |
| `count(distinct x)`                 | `hxq_query_agg(q, HXQ_AGG_COUNT_DISTINCT, "x", NULL)`      |
| `select a, b.c as c`                | `hxq_query_field(q, "a", NULL); hxq_query_field(q, "b.c", "c")` |
| `having n > 1`                      | `hxq_query_having(q, hxq_q_cmp(q, "n", HXQ_GT, hxq_v_int(1)))` |

The builders also have `hxq_q_all` / `hxq_q_any` (an and / or of a list,
true / false when it is empty), which the QL writes as a chain.
