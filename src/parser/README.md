# MiniDB Parser Module (Phase 2)

## Purpose

The parser module is the first stage of the MiniDB SQL-to-execution pipeline.
It converts a raw SQL string into a flat sequence of typed tokens. This output
is consumed by the Parser (Module 7) to build an Abstract Syntax Tree (AST),
which is then handed to the query planner and executor.

## Status

| File | Status |
|---|---|
| `tokenizer.hpp` | [x] header done |
| `tokenizer.cpp` | [ ] todo |
| `tests/parser/tokenizer_test.cpp` | [ ] todo |
| `parser.hpp` | [ ] todo (Module 7) |

## Supported SQL Subset (Phase 2)

- **DML**: SELECT, INSERT, UPDATE, DELETE
- **DDL**: CREATE TABLE, DROP TABLE, CREATE INDEX
- **Clauses**: WHERE, ORDER BY, LIMIT, OFFSET, DISTINCT
- **Expressions**: column references, integer/float/string literals,
  comparison operators, arithmetic operators, AND / OR / NOT logic

## Token Categories

| Category | Examples |
|---|---|
| DML keywords | SELECT, FROM, WHERE, INSERT, INTO, VALUES, UPDATE, SET, DELETE |
| DDL keywords | CREATE, TABLE, DROP, INDEX, ON |
| Clause keywords | ORDER, BY, ASC, DESC, LIMIT, OFFSET, DISTINCT |
| Type keywords | INT_KW, INTEGER_KW, BIGINT_KW, FLOAT_KW, DOUBLE_KW, VARCHAR_KW, BOOLEAN_KW, BOOL_KW, TIMESTAMP_KW |
| NULL/bool literals | NULL_KW, TRUE_KW, FALSE_KW |
| Constraint keywords | PRIMARY, KEY, UNIQUE, DEFAULT, REFERENCES, CHECK, CONSTRAINT |
| Logical operators | AND, OR, NOT, IS, LIKE |
| Arithmetic operators | PLUS(+), MINUS(-), SLASH(/) |
| Comparison operators | EQ(=), NEQ(<>/!=), LT(<), GT(>), LEQ(<=), GEQ(>=) |
| Literals | INTEGER_LITERAL, FLOAT_LITERAL, STRING_LITERAL |
| Identifiers | IDENTIFIER |
| Punctuation | STAR(*), COMMA(,), SEMICOLON(;), LPAREN((), RPAREN()), DOT(.) |
| Special | EOF_TOKEN, INVALID |

## Tokenizer Behaviour Rules

These rules follow directly from the `Tokenizer::tokenize()` contract:

- **Keywords are case-insensitive.** `SELECT`, `select`, and `Select` all
  produce the same token (type=SELECT, value="SELECT").
- **Identifiers preserve original casing.** `myTable` is stored as `"myTable"`.
- **STRING_LITERAL value omits quotes.** The content between single quotes is
  stored verbatim; escape sequences are not processed. An unterminated string
  (no closing `'` before end-of-input) produces an INVALID token.
- **FLOAT_LITERAL requires a leading digit.** `3.14` is valid; `.5` is not
  (the `.` produces INVALID).
- **Negative numbers are two tokens.** `-42` tokenizes as MINUS + INTEGER_LITERAL
  `"42"`; the Parser combines them.
- **`--` line comments are skipped silently** (everything from `--` to the next
  newline).
- **`/* ... */` block comments are skipped silently** when properly closed. An
  unterminated block comment produces INVALID tokens for the remaining input.
- **`!=` and `<>` are both NEQ.**
- **Unrecognised characters produce INVALID**, not exceptions. Tokenization
  continues after the bad character. The `value` field holds the one-character
  string of the unrecognised input.
- **The result always ends with exactly one EOF_TOKEN.** Even an empty input
  string returns a vector containing only EOF_TOKEN.
- **`tokenize()` never throws.**

## Module 7: SQL Parser

### Purpose

Module 7 takes the flat token stream produced by Module 6 (Tokenizer) and
builds a typed Abstract Syntax Tree (AST).  The root of the tree is a
heap-allocated `Stmt` node that the query planner and executor consume.
The parser is a hand-written recursive-descent implementation that follows
the BNF grammar documented in `parser.hpp`.

### Files

| File | Status |
|---|---|
| `parse_error.hpp` | [x] header done |
| `ast.hpp` | [x] header done |
| `parser.hpp` | [x] header done |
| `parser.cpp` | [ ] todo |
| `parser_test.cpp` | [ ] todo |

### AST Node Inventory

#### Expression nodes (ExprKind)

| ExprKind | Concrete struct | Description |
|---|---|---|
| `Literal` | `LiteralExpr` | Constant value: int, float, string, bool, or NULL |
| `ColumnRef` | `ColumnRefExpr` | Reference to a column, optionally table-qualified |
| `Binary` | `BinaryExpr` | Binary operation: comparison (=, <>, <, >, <=, >=) or logic (AND, OR) |
| `Unary` | `UnaryExpr` | Unary NOT operation on a boolean sub-expression |

#### Statement nodes (StmtKind)

| StmtKind | Concrete struct | SQL form |
|---|---|---|
| `Select` | `SelectStatement` | `SELECT [DISTINCT] (* | cols) FROM tbl [WHERE] [ORDER BY] [LIMIT] [OFFSET]` |
| `Insert` | `InsertStatement` | `INSERT INTO tbl [(cols)] VALUES (vals)` |
| `Update` | `UpdateStatement` | `UPDATE tbl SET col=val [, ...] [WHERE]` |
| `Delete` | `DeleteStatement` | `DELETE FROM tbl [WHERE]` |
| `CreateTable` | `CreateTableStatement` | `CREATE TABLE tbl (col_defs)` |
| `DropTable` | `DropTableStatement` | `DROP TABLE tbl` |
| `CreateIndex` | `CreateIndexStatement` | `CREATE INDEX name ON tbl (col)` |

### Key Design Decisions

#### WHY kind() + static_cast over dynamic_cast

`kind()` returns a plain integer discriminator (O(1)) so the executor can
dispatch on statement or expression type in a single comparison or switch.
`dynamic_cast` walks the runtime type-info hierarchy (O(depth)), requires
RTTI to be enabled, and is measurably slower in micro-benchmark loops where
the same expression tree is evaluated once per row.  Because each concrete
type appears at most once per dispatch chain, static_cast after a kind()
check is fully safe and has no additional overhead.

#### WHY unique_ptr<Expr> children

AST nodes have exactly one owner: the tree itself.  `unique_ptr` models this
ownership precisely, documents the transfer-on-construction pattern (move
semantics), and handles deep-deletion of an arbitrarily nested expression
tree automatically when the root goes out of scope.  Shared ownership
(`shared_ptr`) would add a reference-count increment/decrement per node
visit, which is unnecessary overhead since the AST is never shared.

#### WHY Assignment is move-only

`Assignment` contains a `unique_ptr<Expr>` for the right-hand side.
`unique_ptr` is non-copyable by design; marking the copy operations as
`= delete` on `Assignment` makes this constraint explicit at the struct
level so the compiler produces a clear error at copy call sites rather than
a cryptic link error deep in a template instantiation.  `std::vector<Assignment>`
uses move semantics when growing its buffer, so the move-only constraint
causes no practical inconvenience.

#### WHY parser is stateless per call (pos_ reset at start of parse())

Resetting `pos_` to 0 at the start of each `parse()` call means the same
`Parser` instance can be reused for successive SQL statements (e.g. inside
a REPL loop) without constructing a new `Parser` on every call.  The
alternative — making pos_ a local variable and passing it by reference through
every helper — would require every private method to carry an extra parameter,
adding noise to a grammar that already has many small methods.  Making pos_ a
member and resetting it at entry is the standard practice for hand-written
recursive-descent parsers.

---

## Key Design Decisions

### INVALID tokens instead of exceptions

The Tokenizer reports bad input via INVALID tokens rather than throwing
exceptions. This keeps the tokenization step infallible and lets the Parser
accumulate multiple errors in a single pass. The Parser has full line/column
context for each INVALID token, so it can emit user-friendly messages such as:

```
Syntax error near '$' at line 1 col 8
```

If the Tokenizer threw, the caller would only see the first error and would
need try/catch wrapping around what should be a simple loop.

### Line and column tracking on every token

Every Token stores a 1-based line number and column offset pointing to the
first character of that token in the original SQL string. This enables precise
error messages in the future CLI:

```
ERROR: unexpected token '(' at line 3 col 12
```

Tracking position at the tokenizer level is the cheapest point to do so;
reconstructing positions from the AST or executor layer would require storing
the original string and re-scanning it.

### `_KW` suffix on type keywords and NULL/TRUE/FALSE/EOF

Several SQL keywords collide with names already in use:

- `NULL`, `TRUE`, `FALSE` — C/C++ macros or reserved words in standard headers.
- `EOF` — a POSIX macro defined as `-1` in `<cstdio>`.
- `INT`, `INTEGER`, `FLOAT`, `DOUBLE`, `BOOLEAN` — these match the enumerator
  names in `TypeId` (`TypeId::INTEGER`, `TypeId::FLOAT`, etc.) defined in
  `src/common/type_id.hpp`. Including both headers in a `.cpp` file without
  the suffix would make the names ambiguous.

The `_KW` suffix resolves all of these collisions without requiring `using`
declarations or fully-qualified names everywhere. The Parser maps
`INTEGER_KW` → `TypeId::INTEGER`, `VARCHAR_KW` → `TypeId::VARCHAR`, and so on
when constructing column definitions during DDL parsing.
