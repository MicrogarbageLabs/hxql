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

Either side of a comparison, and an order key, may be an expression:
arithmetic and a few functions over the document's values (section 3,
"Expressions"):

```
end > start and price * qty >= 100 and lower(name) = "ann" order by price * qty desc
```

A text of actions changes the documents it matches instead (an update,
section 7):

```
set price = price * 1.1, unset draft, add tags "sale" where kind = "book" and price < 20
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
bad number, `1or`). `-` is a name byte, so a difference of two names needs
its blanks: `a-b` is the field `a-b`, `a - b` (or `a -b`) a difference;
`+`, `*`, `/` and `%` are not, so `a+b` and `a*2` need none.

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
compare fields). The functions' names (`abs`, `lower`, ...) are words
only right before `(` (blanks between allowed), and so is `any`; `each`
begins a clause only before `(` where a clause may begin, or at the very
start; any other name
before `(` that is no function is an error (`no such function`). A query whose only clause would be a `having` at the
start writes another clause first, as their order is free.

Nor are the words of updates reserved: `set`, `unset`, `push`, `add` and
`pull` begin an action only at the start of the text, or after an
action's comma, and only when a path follows (section 7); `where` is a
word only after the actions. `set = 1`, `push[0] > 2` and `where = 3`
are filters on fields so named.

A **name byte** is an ASCII letter or digit, `_`, `$`, `-`, or any byte
from 0x80 up.

## 2. Grammar

```
text       = query | update
query      = blanks [ filter ] { clause }                      (each clause at most once)
update     = action { "," action } [ "where" filter ] { clause }    (order by, limit, offset)
action     = "set" set { "," set } | "unset" path { "," path }
           | ( "push" | "add" | "pull" ) path expr
           | "pull" path "(" filter ")"                      (a condition on the element)
set        = path "=" expr
clause     = "order" "by" key { "," key }
           | "limit" count
           | "offset" count
           | "group" "by" group { "," group }
           | "select" item { "," item }
           | "having" filter
           | "each" "(" path [ "," filter ] ")"               (rows per element)
key        = expr [ "asc" | "desc" ]
group      = path | expr "as" name                           (a path too, named)
item       = path [ "as" name ] | agg [ "as" name ]          (agg of a path, or *)
           | expr "as" name                                  (agg an operand in it)
agg        = "count" "(" "*" ")"
           | "count" "(" "distinct" expr ")"
           | ( "count" | "sum" | "min" | "max" | "avg" ) "(" expr ")"
name       = one path segment: a name, or quoted

filter     = and-expr { "or" and-expr }
and-expr   = not-expr { "and" not-expr }
not-expr   = "not" not-expr | primary
primary    = "(" filter ")"
           | "exists" "(" path ")"
           | "any" "(" path "," filter ")"                    (one element of an array)
           | expr "in" "[" [ value { "," value } ] "]"
           | expr op expr                                     (one op: a < b < c is an error)
op         = "=" | "!=" | "<" | "<=" | ">" | ">="

expr       = term { ( "+" | "-" ) term }
term       = unary { ( "*" | "/" | "%" ) unary }
unary      = "-" unary | operand
operand    = path | value | "(" expr ")" | function "(" expr { "," expr } ")"
function   = "abs" | "floor" | "ceil" | "round" | "trunc"
           | "length" | "lower" | "upper" | "coalesce"

value      = string | number | bytes | "true" | "false" | "null"
           | "nan" | "inf" | "-inf" | param
param      = "?" | "?" digit1-9 { digit }
count      = digit { digit }                               (at most 2^64 - 1)
```

Arithmetic binds tighter than the comparisons: `*`, `/` and `%` tighter
than `+` and `-`, each left-associative (`a - b - c` is `(a - b) - c`),
and a unary `-` tighter than both. `not` binds tighter than `and`, and
`and` tighter than `or`; both are left-associative and their order does
not change the result.

**Reading operands.** So that every query written before expressions
came means what it meant:

* **A condition's first operand is read as a path**, as it always was: at
  the start of the filter (and of an order key), and right after `and`,
  `or`, `not` or `(`, a name, digits, a value word or a quoted name is a
  path. `null = 1` and `1 = x` compare the fields called `null` and `1`,
  `"a" > y` the field `a`, and `-a = 1` the field `-a`. A constant
  first goes inside a function: `coalesce(-a, 0) = 1`.
* **Everywhere else an operand is read as a value is**: a string, a
  number, `h"..."`, `true`, `false`, `null`, `nan`, `inf`, `-inf` or a
  parameter, and any other name is a path (`x = y` compares two fields;
  `x = null` is the value). A path there starts with a name byte: `[1]`
  is no value (arrays are not values), and a field named like a value
  word, or one that needs quotes, goes first: `"odd name" > y`.
* **A `-`** where a value is read is a number's sign when a number (or
  `inf`) follows it (`x = -1`), and else negation (`x = -y`, `x = -(a +
  b)`). In a number a sign is taken only first and after `e`, so `x =
  1+2` and `x = 1-2` are sums. The clauses
may come in any order, but only after the filter: `limit 3 order by a` is
the same as `order by a limit 3`. A query that is empty or only blanks
selects every document.

### Paths

A path names a value inside a document, the same way everywhere in hxql:

```
path     = step0 { "." segment | "[" index "]" | "[*]" }
step0    = segment | "[" index "]" | "[*]" | "@"           ("@" only of an element)
segment  = name-byte { name-byte } | quoted
quoted   = '"' { any byte but '"' and '\', or '\"', or '\\' } '"'
index    = "0" | digit1-9 { digit }                        (at most 2^32 - 1)
```

`a.b.c`, `items[2]`, `items[0].name`, `"odd.name".x`, `"order"`,
`tags[*]`, `items[*].price`, `m[*][*]`. No blanks inside a path. `[*]` is
each element of an array (Filters, below), and `@` the element an `any`
is at: `@`, `@.a` (the same as `a` there), `@[0]`; anywhere but in an
`any`, an `each` or a pull's condition it is an error, and a field so
named is `"@"`. In a filter, a condition on a path with `[*]` is about any
of them; in `group by` and `select` it makes rows per element ("Rows per
element", below). A quoted `"[*]"` is a field so named. A quoted segment
takes any bytes (it is how a reserved word, or a name with `.` or blanks
in it, is written); only `\"` and `\\` are escapes there.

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

Arrays and maps are not values: a literal is a scalar.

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

**`any(p, f)`** asks for one element that meets several conditions: it is
true when the value at `p` is an array and some element of it satisfies
the filter `f`, all of it: `any(items, a = 1 and b = 2)`. When `p` is
missing, empty or not an array it is false; when `p` has `[*]`, any of
the arrays it reaches will do. **The paths in `f` start at the element**:
`a` is the element's field, never the document's (which `f` cannot name),
and `@` the element itself (`any(tags, @ >= "a" and @ < "b")`). `f` may be
any filter, with expressions (`any(items, price * qty > 100)`, the two of
one element), `[*]` and an `any` inside, whose paths start at its own
element. `not any(p, not f)` is true when every element satisfies `f` (or
there is none). `any` is not a value, and is refused in `having`.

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

### Expressions

An expression gives a value, or none (it is **missing**, as a missing
path is). A path in one gives the document's value there (missing where
the path is); a value or parameter, itself.

* **Arithmetic** (`+`, `-`, `*`, `/`, `%`, and `-` of one value) is on
  numbers, **exactly, then rounded once**: the result is the exact
  value as an integer when it is integral and fits int64 or uint64, and
  otherwise the nearest double (ties to even; infinite beyond the
  largest). So a result depends only on the operands' values, never on
  their encodings (`1` and `1.0` give one result: they are one group),
  and integers stay exact past 2^53: `9007199254740993 + 0.0` is
  `9007199254740993`. A result is written as rows write a number (an
  integral double in that range as an integer, `-0.0` as `0`).
  `%` is the remainder of the division truncated toward zero, with the
  dividend's sign (`-7 % 3` is `-1`, `5.5 % 2` is `1.5`), also exact.
* **Infinities and NaN** go as their limits: any NaN gives NaN; `inf -
  inf`, `0 * inf`, `inf / inf` and `inf % y` are NaN; `x / inf` is 0 and
  `x % inf` is x. **`x / 0` and `x % 0` are missing**, whatever x: no
  number is the answer (and `1 / 0` must be `1.0 / 0.0`).
* **An operand that is missing, or not a number, makes the result
  missing**, and so does an argument of the wrong class to a function: so
  `a + b > 3` is false where `b` is missing or text, and `a + b != 3`
  true, as for a missing path.
* **Functions**: `abs`, `floor`, `ceil`, `round` (halves away from zero:
  `round(-2.5)` is `-3`) and `trunc` of one number, written as above
  (`floor(2.5)` is the integer `2`; NaN and infinities pass); `length` of
  text in code points, of bytes in bytes, of an array its elements, of a
  map its entries (missing for anything else); `lower` and `upper` of
  text, changing the ASCII letters only (`lower("ÉCOLE")` is `"École"`);
  `coalesce(e1, ..., en)`, 2 to 16 of them: the first that is present
  (`null` is present).
* **A comparison of two expressions** follows the rules of filters above:
  true when both sides are present, of one class, and compare as the
  operator says; `!=` is exactly `not =`. `e in [...]` is true when `e`
  is present and equals one of the values.
* **`[*]`** may be only a whole side of a comparison (or the left of
  `in`), the other side without one: `items[*].price > budget / 2` holds
  when some price is greater, the other side computed once. Inside
  arithmetic or a function it is an error (`[*] not in an expression`):
  `items[*].price * items[*].qty` would pair any price with any quantity,
  not one item's (inside an `any`, `price * qty` is one item's, and in rows
  per element, below, that very expression is); and so is `[*]` on both sides (`[*] on one side
  only`).
* **Orders**: `order by e` orders by `e`'s value as by a path's, missing
  first.

Expressions go in filters and orders, and in rows (below: "Projections"
and "Aggregates"). An item or group that is not a plain path, `count(*)`
or an aggregate of a plain path needs a name (`name it with as`), so a
row's names never depend on how an expression was spaced. **A computed
item is written in the canonical form** (below, "Canonical values"), as a
group's value is: `coalesce(x, 0)` shows `1.0` as `1`, so no row depends
on how a value was encoded.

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

A query with `select` items that are plain paths or expressions without
aggregates, and no `group by`, is a **projection**: it selects, orders
and slices documents exactly as it would without the `select` (its
`order by` names document paths, and it uses indexes as that query
does), and gives each document as a **row** of its items: a map (in the
deterministic encoding) with each item's name (its text as written, `n.x`
or `"a"`, or its `as` name) and the document's value at the path, as the
document has it (not in the canonical form below: the row is one
document's), absent when the path is missing there. An expression item
(`select price * qty as total`) is that expression's value for the
document, in the canonical form, absent when it is missing. A cursor gives each row with its document's id. Two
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

**Expressions in rows.**

* **An aggregate of an expression**, `sum(price * qty) as revenue`,
  `count(distinct lower(name)) as names`, is the aggregate's result over
  each document's value of the expression (where it is missing, as where
  a path is). Its argument's first operand is read as a path, as an
  aggregate's path was.
* **A group by an expression**, `group by floor(t / 3600) as hour`: the
  documents whose values of it are equal are one group (as for a path),
  those where it is missing one more; the row's field is its name, by
  which a plain item (`select hour as h`) and expressions over the rows
  name it. A plain path may be named this way too (`group by sensor as
  s`): its field is `s`, and the path does not name it.
* **An item over the rows** is an expression of aggregates and of the
  row's fields: `max(temp) - min(temp) as spread`, `sum(x) / count(*) as
  m`, `hour * 3600 as start`. An aggregate in it is computed as any (and
  is no field of the rows); its paths outside aggregates name the row's
  group fields (a group path by path, a group expression or a plain item
  by its name) or another aggregate's name (`select count(*) as n, n * 2
  as m`), not another computed item (`not a group path: use an
  aggregate`). An aggregate inside an aggregate is an error, and so is
  one outside `select`.
* **`having` and the rows' `order by`** take expressions whose paths name
  fields of the rows, computed items too: `having spread > 5`, `order by
  revenue / n desc`. A path that names none is an error ("not a field of
  the rows").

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
it. `sum` is an integer when the exact total is one that fits int64 or
uint64, however its numbers were written (`1.0` and `2` give `3`, `0.5`
and `0.5` give `1`); otherwise it is the exact total rounded to the
nearest double (ties to even), infinite beyond the largest. `avg` is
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
"count(*)"`, a computed item's, a group expression's, or a plain item's
for its group), or is an expression of them; anything else is an error
("not a field of the rows"). A
missing field comes first, as for documents. Rows that tie, and every
row of a query without `order by`, go by their group values (in
`group by` order, missing first), so the rows' order is always defined.

**Memory**: every group is held in memory while the rows are computed
(`HXQ_E_NOMEM` if they do not fit), as an order's matches are, with a
`count(distinct p)`'s set of the distinct values it met, except when the
groups come in an index's order (section 5): then one group's values at
a time.

### Rows per element

```
group by tags[*] select count(*) as posts order by posts desc
kind = "order" group by items[*].sku select sum(items[*].price * items[*].qty) as revenue
select name, items[*].sku as sku order by items[*].price desc limit 10
group by items[*].sku select sum(items[*].qty) as n each(items, price > 100)
```

A path with `[*]` in `group by` or `select` **unwinds** its array: the
rows are computed from one **line** for each element of the array in each
matching document, instead of one for the document.

* In a line, **every path with `[*]` is of the same element**: its value
  is the one value the rest of the path has there, or missing. So it goes
  anywhere a path does, in expressions and aggregates too, and
  `items[*].price * items[*].qty` is one item's. A path without `[*]` is
  the document's, the same in each of its lines: `sum(total)` adds a
  document's `total` once per element.
* **One array a query**: all those paths have the same steps before their
  `[*]` (`one array at a time`), and no second `[*]` (`only one [*] in a
  row's path`).
* **A document with no element there gives no line**: its array empty,
  missing, or not an array. Equal elements are lines of their own: `["a",
  "a"]` counts twice.
* **The filter chooses documents**, before any is unwound:
  `items[*].price > 100 group by items[*].sku` counts every item of each
  document that has a dear one.
* **`each(p, f)` chooses lines**: only elements of the array at `p` that
  satisfy `f`, a filter as `any`'s, its paths starting at the element.
  `each(p)` takes every one, and unwinds a query with no `[*]` in its rows
  (`select count(*) each(items)`). `p` has no `[*]`; a query has one
  `each` at most, and needs `group by` or `select` for it.
* **A projection** gives a row for each line, with its document's id. Its
  `order by` may then use `[*]` paths of the array (elsewhere: `[*] in
  order by needs rows per element`); ties go by id, then by the element's
  place. `limit` and `offset` count rows.
* **An aggregate query** groups lines as it does documents. A group path
  with `[*]` names its field by its text (`tags[*]`), and `having` and the
  rows' `order by` name it by the same path.

### Nesting

A filter is a tree. A comparison, `in` or `exists` is one level above its
expressions; each `not` and `any` adds one, and so does each `and` inside an `or`
or `or` inside an `and`. In an expression a path or value is none, and
each operator, negation or function one above its operands (so `a = 0 +
1 + ... + 1` with 64 `+` is 65 levels). Brackets add nothing, and neither
does a chain of `and` or `or`: `a and b and c and ...` is one level above
its parts however long it is. A tree deeper than 64 levels
is refused (`HXQ_E_SYNTAX`, "nested too deep", from the QL;
`HXQ_E_TOO_LARGE` from the builders). So that a pathological text cannot
exhaust the stack, the parser also refuses more than 64 brackets, `not`s,
`any`s, negations and functions open at once.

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
  part of each combination is read (on a path with `[*]` the first range
  alone: `t[*] > 5 and t[*] < 3` may be met by two elements of one array,
  so the others are only checked on each document read);
* and an `order by` whose first key is `p1`, or (with one combination)
  any of `p1` to `p(j+1)`: documents are read in that order, and with a
  `limit` reading stops early.

Among the indexes, the one with the longest prefix of `=` and `in` wins,
then one that gives the order, then one with ranges, then the one whose
first such condition comes first in the filter, then one that covers the
query (below), then one of part of the collection, then the first declared.
For indexes of one path this is: `path = v` or `path in [...]` on an
indexed path; otherwise an `order by` whose first key is an indexed path;
otherwise ranges on an indexed path.

`!=`, `exists`, `not` and conditions under an `or` do not use an index.

**`any(p, f)`** among those `and`s brings the conditions joined by `and` at
the top of `f`: one on a path `r` is a condition on `p[*].r` (on `p[*]`
for `@`), and uses a multikey index of that path as the same condition
written with `[*]` does: `any(items, sku = "x" and qty > 2)` reads an index
of `items[*].sku`. All of them are of one element, so **its ranges on one
path are combined**: `any(t, @ >= 10 and @ < 20)` reads only the keys from
10 to 20, where `t[*] >= 10 and t[*] < 20` reads every one from 10 on.
The conditions of an `each(p, f)` are used as those of an `any(p, f)`: a
document no element of which satisfies `f` gives no line. Ranges of two `any`s, or of one and a condition outside, are not combined:
the first alone (with those of its `any`) narrows what is read.

**Expressions**: a comparison of a path with an expression of values and
parameters alone is computed when the query opens and is then `path op
value` above: `t > 3600 * 24` uses an index on `t` as `t > 86400` does
(and so does `coalesce(3, 3) = a`, turned round). Such a side that is
missing (`a = 1 / 0`) makes its condition false, and uses no index. A
condition with paths on both sides (`a > b`) never uses an index; one whose
path is inside an expression (`a + 0 = 3`, `abs(a) = 3`), and an order whose
first key is an expression, use only an index on that expression. Else they
read the candidates the rest of the filter gives, as `!=` does.

An index **on an expression** (format 12.0): a part of an index may be an
expression where a path may, `"lower(email)"`, `"sensor, floor(t / 3600)"`,
written as an order key is (so its first operand is read as a path), with at
least one path and no parameter, `[*]` or `@` (`HXQ_E_INVALID`); below 12.0
it is `HXQ_E_FORMAT`. A part that reads as a path is that path: `a-b` is a
field, `a - b` a difference. A query uses it by **writing the same
expression**: the same functions and operators on the same operands in the
same order, blanks and brackets apart. `price * qty` does not serve `qty *
price`; two values are the same when they are equal and of one encoding (`3`
is not `3.0`), and a parameter is the value bound to it. Then everything
said here of a path is so of the expression: `=`, `in` and ranges against
values, the order, and the aggregate plans below. A document for which the
expression is missing has an entry with it missing, and a unique index does
not check it.

An index **of part of a collection** (a **partial** index, format 12.0) has
a filter after its parts: `"t where status = \"open\""`. The filter is any
without a parameter. Only the documents that satisfy it have entries, and a
unique one checks only those: `"email where deleted = false"` lets a deleted
user share an email. (A field called `where` is a path where a part begins.)
A query uses it **only when its own filter implies the index's**: when each
condition joined by `and` at the top of the index's filter follows from one
joined by `and` at the top of the query's, by one of these:

* it is written the same (as for expressions above);
* both compare the same path (without `[*]`) or expression with values, by
  `=`, `!=` (the index's), `in` or ranges, and no value satisfies the
  query's and not the index's: `n > 5`, `n >= 5`, `n = 7` and `n in [6, 7]`
  each imply `n > 2` and `n != 3`;
* it is `exists(p)`, and the query's is `=`, `in` or a range on `p`.

The conditions of an `any` or an `each` imply nothing (they are of an
element), though an `any` written the same does. A query that implies the
filter and has nothing else for an index reads the whole of the partial
index instead of the collection.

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
it more directly, for aggregates and groups of plain paths, or of
expressions the index is on (an item over the rows, computed from each row, changes
nothing: `select max(t) * 2 as m` reads the end of an index on `t`):

* `min(p)` or `max(p)` alone, on an index where `p` is a path that
  every path before it has an `=` (`=`, not `in`), with no condition
  other than those, ranges on `p` and a partial index's own: the index is read from that end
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

A query with rows per element uses an index only to find its documents (and
a projection's for the order of a path without `[*]`), never in these
ways: an index has one entry for a document's equal elements.

A document snapshot's query never reads an index's end or order: the
documents changed since come after the index's, out of its order.

**Covered queries.** An aggregate query reads no document when everything it
asks of one, in its filter, groups and aggregates, is a part of the index its
plan reads (a path, an expression the index is on, or an expression of
those), or a condition of a partial index's own filter: the values are made
again from the index's keys. With an index of `sensor, t`, `sensor = "s1"
group by floor(t / 3600) as hour select count(*), max(t)` is covered. The
result is the same, byte for byte. A key does not say every value: for text
and bytes over 14 bytes, arrays, maps, infinities and numbers of 2^53 or more
in size, that entry's document is read, and only that one.

* A query no index would help otherwise reads a covering one instead of the
  collection: one of part of the collection first, then the one with the
  fewest parts, then the first declared. So `select sum(n), avg(n)` reads an
  index of `n`, which is built if it is not, as for any plan.
* For rows in an index's order, the first index that covers the query is
  taken before the first that gives the order.
* Never covered: a query on a database with a clock (an entry does not say
  that its document has expired) or at a document snapshot; one through a
  multikey index, or with rows per element; one with an `any`, unless it is a
  partial index's own condition; and one that gives documents or projections,
  whose rows carry their document's id.
* A covered query cannot find a document it does not read damaged;
  `hxq_index_check` compares an index with its documents.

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

### The plan of a query

`hxq_query_explain` (at a snapshot, `hxq_dsnap_query_explain`; in the tool,
`hxql my.db explain COLL 'QUERY'`) gives the plan a query would take now, as
a document. It reads no document and builds no index. It chooses as an open
does, so the plan is the one the next open takes, unless a write, a
declaration or a build comes between. An update is explained as the search
for its matches. A query an open would refuse is refused with the same status.

| field       | value                                                                       |
|-------------|-----------------------------------------------------------------------------|
| `read`      | `"collection"`, `"index"`, or `"count"`: the collection's count, nothing read |
| `index`     | the index read, as declared                                                 |
| `ranges`    | how many ranges of its keys are read (0: no document can match)             |
| `covered`   | whether the query is answered from the keys, as above                       |
| `entries`   | the index's entries, if it is built                                         |
| `rows`      | an aggregate query's: `"all"` (every match, then the rows), `"end"` (`min` or `max` from an end), `"runs"` (a run of equal keys at a time) |
| `order`     | `"index"` (results come in it), `"sort"`, or `"none"`; an aggregate query's rows are always in order when it has groups |
| `documents` | the collection's documents                                                  |
| `indexes`   | for each index declared: `index`, `built`, and `why`                        |

`index`, `ranges` and `covered` are there when an index is read, `rows` when
an aggregate query reads anything. `why` is one of:

* `"used"`;
* `"a better one was found"`: it could have served;
* `"no condition on its first part"`: nor an order, a group or an aggregate it
  could serve, nor does it cover the query;
* `"the filter does not imply its own"`: a partial index, which may lack
  documents the query asks for;
* `"not built (a snapshot builds none)"`;
* `"nothing is read"`: the plan is the collection's count.

Which plan is chosen, and these reasons, may change in a later version, and
fields may be added; the results may not. The tool opens a database of format
6.0 or later with a clock, and never covers a query there, where a program
that gives no clock does.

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
| `a + 1 > b`                         | `hxq_q_cmpx(q, hxq_x_arith(q, HXQ_ADD, hxq_x_path(q, "a"), hxq_x_value(q, hxq_v_int(1))), HXQ_GT, hxq_x_path(q, "b"))` |
| `-x`, `abs(x)`, `coalesce(x, y)`    | `hxq_x_neg(q, x)`, `hxq_x_fn(q, HXQ_FN_ABS, &x, 1)`, `hxq_x_fn(q, HXQ_FN_COALESCE, xy, 2)` |
| `a % 7 in [0, 6]`                   | `hxq_q_inx(q, hxq_x_arith(q, HXQ_MOD, ...), (hxq_value[]){...}, 2)` |
| `exists(x)`                         | `hxq_q_exists(q, "x")`                                     |
| `any(p, a = 1 and @.b > 2)`         | `hxq_q_elem(q, "p", hxq_q_and(q, hxq_q_cmp(q, "a", ...), hxq_q_cmp(q, "@.b", ...)))` |
| `f and g`, `f or g`, `not f`        | `hxq_q_and(q, f, g)`, `hxq_q_or(q, f, g)`, `hxq_q_not(q, f)` |
| *(the whole filter)*                | `hxq_query_where(q, node)`                                 |
| `order by a desc, b`                | `hxq_query_order(q, "a", 1); hxq_query_order(q, "b", 0)`   |
| `order by a * b`                    | `hxq_query_orderx(q, hxq_x_arith(q, HXQ_MUL, ...), 0)`     |
| `limit 10 offset 20`                | `hxq_query_limit(q, 10); hxq_query_offset(q, 20)`          |
| `group by a, b.c`                   | `hxq_query_group(q, "a"); hxq_query_group(q, "b.c")`       |
| `select count(*), sum(x) as t`      | `hxq_query_agg(q, HXQ_AGG_COUNT, NULL, NULL); hxq_query_agg(q, HXQ_AGG_SUM, "x", "t")` |
| `count(distinct x)`                 | `hxq_query_agg(q, HXQ_AGG_COUNT_DISTINCT, "x", NULL)`      |
| `select a, b.c as c`                | `hxq_query_field(q, "a", NULL); hxq_query_field(q, "b.c", "c")` |
| `select a * 2 as d`                 | `hxq_query_selectx(q, hxq_x_arith(q, HXQ_MUL, ...), "d")` |
| `select sum(p * q) as r`            | `hxq_query_selectx(q, hxq_x_agg(q, HXQ_AGG_SUM, hxq_x_arith(...)), "r")` |
| `max(t) - min(t) as w`              | `hxq_query_selectx(q, hxq_x_arith(q, HXQ_SUB, hxq_x_agg(q, HXQ_AGG_MAX, t), hxq_x_agg(q, HXQ_AGG_MIN, t)), "w")` |
| `count(*)` in an expression         | `hxq_x_agg(q, HXQ_AGG_COUNT, -1)`                          |
| `group by floor(t / 60) as m`       | `hxq_query_groupx(q, hxq_x_fn(q, HXQ_FN_FLOOR, ...), "m")` |
| `each(items, price > 5)`            | `hxq_query_each(q, "items", hxq_q_cmp(q, "price", HXQ_GT, hxq_v_int(5)))` |
| `having n > 1`                      | `hxq_query_having(q, hxq_q_cmp(q, "n", HXQ_GT, hxq_v_int(1)))` |

The builders also have `hxq_q_all` / `hxq_q_any` (an and / or of a list,
true / false when it is empty), which the QL writes as a chain.
An update's actions, where the QL has them before `where`, may be given at
any time (`set n = n + 1, unset d where x > 1`: `hxq_query_set(q, "n",
hxq_x_arith(q, HXQ_ADD, ...))`, `hxq_query_unset(q, "d")`,
`hxq_query_where(q, ...)`; `hxq_query_push`, `_add` and `_pull` for the
others).
`hxq_q_cmp(q, p, op, v)` is `hxq_q_cmpx(q, hxq_x_path(q, p), op,
hxq_x_value(q, v))`; an expression node where a filter is wanted, or the
other way, is `HXQ_E_INVALID`.

## 7. Updates

An update changes the documents a query matches, instead of giving them.
It is a query with **actions**, written in the QL or built in C
(`hxq_query_set` and the others), and run with `hxq_query_update` on every
match, or with `hxq_doc_update` on one document by id (its actions alone:
no `where` or clause). `hxq_query_open` refuses it. The code is
`src/hxq_update.c`, the tests `tests/update.c` and `tests/ql.c`.

```
set n = coalesce(n, 0) + 1, add tags "seen" where kind = "page"
```

or

```c
/* n = coalesce(n, 0) + 1, and "seen" among the tags, where kind = "page" */
hxq_query_set(q, "n", hxq_x_arith(q, HXQ_ADD, coalesce_n_0, one));
hxq_query_add(q, "tags", hxq_x_value(q, hxq_v_text("seen")));
hxq_query_where(q, hxq_q_cmp(q, "kind", HXQ_EQ, hxq_v_text("page")));
hxq_query_update(docs, "pages", q, &matched, &changed);
```

### In the QL

An update is its actions, separated by commas, then `where` and a filter
(none: every document), then `order by`, `limit` and `offset` in any order:

```
set a = b, b = a                                       (one set, two assignments)
unset draft, old.name, set state = "published" where reviewed = true
push tags "new", pull seen ? where tags[*] = "old"
add tags "top" order by votes desc limit 10
```

* After `set` and `unset` the word may be left out while the actions go on
  as they were; `push`, `add` and `pull` are written each time, so that
  `push t 1, 2` is an error, not a second path.
* **What is an update**: a text that starts with one of the five words and
  a path after it, which no filter does. The path is not `in`, does not
  start with `-` (`set -1 > 2` is a filter on `set`), and one that starts
  with `[` has a blank before it (`set[0] = 1` is a filter). The same tells
  a word from a field's name after a comma: in `set a = 1, set = 2` and
  `unset a, set` the second `set` is a field. One right before `where` or a
  clause's word reads as an action, and is quoted: `unset a, "set" where
  b = 1`.
* A path is written as in a filter: a reserved word, or a name with blanks,
  is quoted (`set "limit" = 3`).
* A value is an expression whose every operand is **read as a value**
  (section 2, "Reading operands"): `set a = "b"` is the text, `set a = b`
  the field `b`. So a field whose own name needs quotes, or is a value
  word, cannot be read there; in C `hxq_x_path` takes any path. An
  aggregate or a condition is no value.
* `pull` also takes a condition on the element, in brackets (an `any` or
  `exists` needs none): `pull items (qty = 0 or gone = true)`, `pull t (@ >
  3)`. Its paths start at the element, a value's at the document: `pull t
  (n)` pulls the elements equal to the document's `n`, `pull t (n = 2)` those
  whose own `n` is 2. Right after that bracket an operand is read as a
  value: a name that needs quotes goes after `@.` there (`(@."a b" = 1)`).
* `group by`, `select` and `having` are errors (`an update gives no rows`).
* Parameters are numbered through the whole text, the actions' first.

### Actions

Each has a path, and all but unset a value: an expression (section 3),
computed **from the document as it was before the update**, whatever the
other actions do. So `a` set to `b` and `b` set to `a` swaps them.

* **set**: the value is put at the path, in place of any value there. Maps
  missing on the way are made (`a.b.c` set to 1 in `{}` gives
  `{"a": {"b": {"c": 1}}}`); arrays are not, and an element must exist to
  be set. If the value is missing, the path is **unset**: `n + 1` leaves a
  document without `n` without one, `coalesce(n, 0) + 1` starts it at 1.
* **unset**: the field is removed, or the array's element, those after it
  moving up. Nothing happens if there is no value at the path.
* **push**: the value is appended to the array at the path; if the path is
  missing, it is made as set would make it, an array of that value alone.
* **add**: as push, but nothing happens if an element already equals the
  value.
* **pull**: every element equal to the value is removed from the array at
  the path, which stays, empty if need be. Nothing happens if the path is
  missing. Given a condition instead of a value, it removes every element
  that satisfies it, as `any` would test it (section 3, Filters).

With a missing value, push, add and pull do nothing. Equality is `=`'s (`1`
equals `1.0`), and two arrays or two maps are equal when they compare so
in an order.

A path has no `[*]`. Two actions may not have the same path, nor one a path
inside the other's (`a` and `a.b`): `HXQ_E_INVALID` when the second is
given (in the QL, a syntax error at its path). For the rest their order
does not matter: an array's indexes are those of the document as it was, so unsetting `a[0]` and `a[1]` removes
the first two elements, in whichever order they were given.

### Refusals

A document that an action cannot change refuses the whole update, and
nothing is written:

* `HXQ_E_TYPE`: set, push or add with a path that steps into a value that
  is not a map (for a name) or an array (for an index), or to an element
  that does not exist; push, add or pull on a value that is not an array.
  `null` is a value, not a missing one. (Where there is nothing to remove,
  unset and pull find nothing, whatever is in the way.)
* `HXQ_E_TOO_LARGE`: the new document is over `max_value_len`, or nests
  deeper than 32.
* `HXQ_E_EXISTS`: the new document has a value of a unique index that
  another document has. Documents are changed in id order, and each is
  checked against the others as they are at that moment: those before it
  changed, those after it not yet. So an update that swaps two documents'
  unique values is refused, and one that adds 1 to each of 1, 2, 3 is
  refused or not by the order of their ids.

When several documents refuse, the status is the first one's, in id order.

### Which documents, and what is written

* The matches are the query's: its filter, then its order, offset and
  limit. They are all found before any document is changed, so a document
  is changed once, also when the change moves it in the index the matches
  were read from, and one that matches only because of the update is not
  changed.
* A document whose canonical bytes come out as they were is not written: it
  counts as matched, not as changed.
* A document that expires goes on expiring when it did. Expired ones are not
  matched; `hxq_doc_update` finds them absent.
* `HXQ_UPDATE_UPSERT`: the actions of `hxq_doc_update` on an absent document
  run on an empty map, and the result is stored, even if it is empty.
* The update takes effect whole or not at all, across a crash too. In a
  transaction of the caller's it is part of that; every refusal above
  leaves it open and as it was. Only a failure of memory or storage after
  the first write (`HXQ_E_NOMEM`, `HXQ_E_IO`) fails the transaction: its
  later writes and its commit return that status, until it is rolled back.
