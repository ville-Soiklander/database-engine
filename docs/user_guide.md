# MiniDB – User Guide

MiniDB is a SQLite-style relational database engine written in C++17: a
disk-backed database used via SQL through an interactive command line
(REPL). This guide briefly explains how to build the engine, run it, and
what SQL commands it supports – with examples that genuinely work.

## 1. Building (Windows, MinGW-w64 + CMake)

If the `build` directory does not exist yet, create and configure it:

```sh
cmake -S . -B build -G "MinGW Makefiles"
```

Build (this is also enough after later changes, once `build` already
exists):

```sh
cmake --build build
```

After a successful build, the executable is at `build/minidb.exe`.

You can run the tests (not required just to use the engine) with:

```sh
ctest --test-dir build --output-on-failure
```

## 2. Starting the program (REPL)

Start an interactive session by giving the database file's path on the
command line:

```sh
build\minidb.exe my_database.db
```

If no path is given, MiniDB defaults to a file called `minidb.db` in the
current working directory. The file is created automatically if it does
not already exist. A `.wal`-suffixed log file (write-ahead log) is also
created in the same directory, used by the engine for transaction
durability and recovery.

The session shows a `minidb> ` prompt. Every SQL statement is terminated
with a semicolon `;` – the engine keeps reading lines until it finds one,
so a long statement may be split across multiple lines. Pressing Enter
alone is not enough.

End the session with `.quit` or `.exit`, or by pressing Ctrl+Z and Enter
(the Windows console's end-of-file marker).

Other useful so-called dot-commands (do not need a semicolon):

| Command | What it does |
|---|---|
| `.tables` | lists every table in the database |
| `.schema <table>` | shows a table's columns, types, and keys |
| `.indexes` | lists every index |
| `.help` | shows help for the dot-commands |
| `.quit` / `.exit` | closes the session |

Example of starting and quitting:

```
build\minidb.exe test.db
minidb> CREATE TABLE t (id INTEGER);
OK (0 rows)
minidb> .quit
```

## 3. Supported SQL commands

Below is a short explanation of each command plus one example that
genuinely works. Every example has been tested directly against
`minidb.exe`.

### CREATE TABLE

Creates a new table. Supported column types: `INT` / `INTEGER`,
`BIGINT`, `FLOAT`, `DOUBLE`, `VARCHAR(n)`, `BOOLEAN` / `BOOL`,
`TIMESTAMP`. A column may be marked `NOT NULL` and/or `PRIMARY KEY` (see
"Known limitations" – these are not enforced at execution time).

```sql
CREATE TABLE employees (id INTEGER PRIMARY KEY, name VARCHAR(30), dept_id INTEGER, salary DOUBLE);
CREATE TABLE departments (id INTEGER PRIMARY KEY, name VARCHAR(30));
```

### INSERT

Adds a row to a table. The column list is optional: if omitted, the
values must match the table's column order. If a column is left out of
the column list, its value becomes the type's zero value (e.g. `0`), NOT
NULL – if you specifically want a NULL value, write it explicitly as
`NULL` in the SQL.

```sql
INSERT INTO departments VALUES (1, 'Engineering');
INSERT INTO departments VALUES (2, 'Sales');
INSERT INTO employees VALUES (1, 'Alice', 1, 3500.0);
INSERT INTO employees VALUES (2, 'Bob', 1, 3200.0);
INSERT INTO employees VALUES (3, 'Carol', 2, 2800.0);
INSERT INTO employees VALUES (4, 'Dave', 99, 2600.0);
```

### SELECT, WHERE, ORDER BY, LIMIT

A basic query supports `WHERE` filtering, `ORDER BY ... ASC|DESC`
sorting, and `LIMIT n [OFFSET m]` row limiting. `*` selects every
column.

```sql
SELECT name, salary FROM employees WHERE salary > 3000 ORDER BY salary DESC;
SELECT name FROM employees ORDER BY salary DESC LIMIT 2;
```

### JOIN (INNER and LEFT OUTER), table aliases

Supported join kinds are `[INNER] JOIN ... ON ...` and
`LEFT [OUTER] JOIN ... ON ...`. A table alias is written directly after
the table name (the `AS` keyword is optional). Columns can – and in a
JOIN query often must – be qualified as `alias.column`.

INNER JOIN shows only rows that have a matching pair in both tables:

```sql
SELECT e.name, d.name FROM employees e JOIN departments d ON e.dept_id = d.id;
```

LEFT OUTER JOIN also keeps left-table rows with no matching pair – the
right-hand columns are then `NULL` (e.g. Dave's `dept_id` of 99 does not
match any department):

```sql
SELECT e.name, d.name FROM employees e LEFT JOIN departments d ON e.dept_id = d.id;
```

The result includes the row `Dave NULL`, where the NULL value is
correctly displayed in the query result.

### GROUP BY, HAVING, and aggregate functions

Supported aggregate functions are `COUNT(*)`, `COUNT(expr)`, `SUM`,
`AVG`, `MIN`, and `MAX` (a `DISTINCT` variant is also supported for
`COUNT`/`SUM`/`AVG`, e.g. `COUNT(DISTINCT dept_id)`). `GROUP BY` groups
rows, and `HAVING` filters groups (unlike `WHERE`, `HAVING` may contain
aggregate calls).

```sql
SELECT dept_id, COUNT(*), AVG(salary) FROM employees GROUP BY dept_id HAVING COUNT(*) > 1;
SELECT COUNT(*), SUM(salary), AVG(salary), MIN(salary), MAX(salary) FROM employees;
```

### UPDATE

Updates row values. `WHERE` is optional – if omitted, the update applies
to every row. Note: the right-hand side of an assignment may be a
literal or another column's value, but arithmetic expressions (e.g.
`val + 1`) do NOT work in this engine (see "Known limitations") – use a
pre-computed literal instead.

```sql
UPDATE employees SET salary = 3600.0 WHERE name = 'Alice';
```

### DELETE

Deletes rows. `WHERE` is optional – if omitted, the entire table's
contents are deleted.

```sql
DELETE FROM employees WHERE name = 'Dave';
```

### Transactions (BEGIN / COMMIT / ROLLBACK / SAVEPOINT)

MiniDB supports real ACID transactions via a log file (WAL). `BEGIN` (or
`BEGIN TRANSACTION` / `START TRANSACTION`) opens a transaction, `COMMIT`
confirms it, and `ROLLBACK` undoes every change made during the
transaction. `SAVEPOINT name`, `RELEASE SAVEPOINT name`, and
`ROLLBACK TO SAVEPOINT name` also work. If statements are run without an
explicit `BEGIN`, each statement automatically runs in its own
transaction.

```sql
BEGIN;
INSERT INTO departments VALUES (3, 'Marketing');
ROLLBACK;
SELECT * FROM departments;
```

The example above does not add the Marketing department, because
`ROLLBACK` undoes it. If `COMMIT` were used instead of `ROLLBACK`, the
row would remain in the table permanently.

### CREATE INDEX

Creates a B+Tree index on one column. This speeds up equality lookups
(`WHERE column = value`) on that column. Only `INTEGER`/`BIGINT`-typed
columns can be indexed.

```sql
CREATE INDEX idx_emp_id ON employees (id);
```

An index can be dropped with `DROP INDEX idx_emp_id;`.

## 4. Known limitations

MiniDB is a teaching/learning engine and does not match a production
database in every respect. The following is worth knowing in advance:

- **`NOT NULL`, `PRIMARY KEY`, and `UNIQUE` are not enforced.** They are
  accepted in `CREATE TABLE`'s syntax, and `NOT NULL`/`PRIMARY KEY` are
  even stored in the table's metadata (visible via `.schema`), but
  `INSERT`/`UPDATE` do not check them at all – inserting a NULL value
  into a `NOT NULL` column succeeds without an error. `UNIQUE` is
  accepted syntactically but is neither stored nor enforced in any way.
- **The `DEFAULT`, `REFERENCES`, `CHECK`, and `CONSTRAINT` keywords are
  not usable.** The tokenizer recognizes them, but the parser does not
  accept them in any clause – writing them in SQL causes a parse error.
- **`IS NULL`, `IS NOT NULL`, and `LIKE` do not work.** The `IS` and
  `LIKE` keywords are tokenized, but the parser does not support them in
  any expression – attempting to use them produces a parse error.
- **Arithmetic operators (`+`, `-`, `*`, `/`) do not work in
  expressions.** The engine only supports comparison and logical
  operators (`=`, `<>`, `<`, `>`, `<=`, `>=`, `AND`, `OR`, `NOT`) – e.g.
  `SELECT salary + 100 FROM t` or `UPDATE t SET val = val + 1` do NOT do
  what you would expect: parsing either fails outright, or the latter
  part of the arithmetic expression silently disappears. Use
  pre-computed literal values instead.
- **Omitting a column from an `INSERT` list gives a zero value, not
  NULL.** If you want a NULL value, write it explicitly.
- **No automatic rollback after an error partway through a multi-row
  operation.** If a statement fails partway through a multi-row update,
  the REPL does not automatically undo row changes already made within
  the implicit transaction – use an explicit `BEGIN`/`ROLLBACK` pair if
  you need that guarantee.
- **Indexes only support `INTEGER`/`BIGINT` keys.** `CREATE INDEX` on a
  VARCHAR or DOUBLE column does not work.
- **No `RIGHT JOIN`, `FULL OUTER JOIN`, or `CROSS JOIN` support.** Only
  `[INNER] JOIN ... ON ...` and `LEFT [OUTER] JOIN ... ON ...` are
  available; a `RIGHT JOIN` can be achieved by writing the tables in the
  opposite order and using `LEFT JOIN`.
