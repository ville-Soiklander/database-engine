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
