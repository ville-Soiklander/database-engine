# MiniDB Shell Module (Phase 3, Module 11: REPL / CLI)

## Purpose

The shell module is MiniDB's interactive front end: a read-SQL-execute-print
loop that opens a single database file, reads SQL statements (and a small set
of `.`-prefixed meta-commands) from standard input, and prints either a
result table or a confirmation/error message for each one. It is the only
module in this project meant to be run directly by a human at a terminal -
every other module is a library consumed by this one (or by tests).

```
REPL::run()
  loop:
    print "minidb> " prompt, read one line from std::cin
    if line is a meta-command (starts with '.') -> handle_meta_command(line), handled immediately
    else -> append line to the statement buffer
    if the buffer now ends in ';' -> execute_and_print(buffer), clear buffer
    if EOF reached, or a meta-command set running_ = false -> exit loop
```

## Construction chain

`REPL`'s constructor builds the entire dependency stack needed to run SQL
against one database file, in the same order this project's executor tests
already use (see `tests/executor/dml_ddl_executor_and_engine_test.cpp`):

```
DiskManager(db_path)
  -> BufferPoolManager(pool_size, &disk_manager)
    -> Catalog(&bpm)
  -> LogManager(db_path + ".wal")
  -> LockManager()
    -> TransactionManager(&log_manager, &lock_manager)
      -> ExecutorEngine(&catalog, &bpm, &txn_manager)
```

`REPL` owns every one of these objects (`std::unique_ptr` members) for its
entire lifetime - nothing about this construction chain is exposed to or
configurable by the caller beyond the single `db_path` argument. Because
`ExecutorEngine` is constructed with a non-null `TransactionManager*`, every
statement executed via `run()` runs inside its own implicit
`begin()`/`commit()` (or `begin()`/`abort()` on exception) pair - see
`executor/executor_engine.hpp`'s constructor docs. There are deliberately no
`BEGIN`/`COMMIT` meta-commands in this round: one transaction per statement is
the simplest correct behavior for an interactive shell with no other caller
needing to span a multi-statement transaction yet.

## Meta-commands

| Command | Effect |
|---|---|
| `.tables` | Lists every table currently in the Catalog (`Catalog::get_table_names()`). |
| `.schema <table>` | Prints `<table>`'s columns: name, type (including `VARCHAR(length)`), nullable, primary key. Errors (without crashing) if `<table>` does not exist. |
| `.indexes` | Lists every index on every table (`get_table_names()` + `Catalog::get_table_indexes()` per table), with each index's name, table, and indexed column. |
| `.help` | Prints this list of meta-commands. |
| `.quit` / `.exit` | Ends the `run()` loop. |

Meta-commands take effect immediately on their own line and do not need a
trailing `;` - ordinary SQL statements do (or end at EOF), since the
SQL grammar's own trailing-`;` is optional but the REPL needs *some* signal
that a (possibly multi-line) statement is complete before handing it to the
parser.

## Known limitation: abort() does not undo row mutations

If a statement's execution fails partway through after already mutating
table data (e.g. an `UPDATE` that touches several rows and then hits a type
error), the REPL's automatic `TransactionManager::abort()` call releases that
statement's locks and appends an Abort log record, but it does **not** revert
the rows already written. This is not a bug introduced by the REPL - it is
the exact, already-documented limitation of `TransactionManager::abort()`
itself (see `src/concurrency/README.md`, "WHY abort() cannot undo table
writes yet"): undoing a write requires calling back into Catalog/TableHeap,
which the concurrency module deliberately does not depend on. Real
undo-on-abort is deferred to a future round (alongside the RecoveryManager/
Executor-integration work that module's README also defers). The REPL only
reports the resulting exception's message to the user; it performs no
additional recovery of its own.
