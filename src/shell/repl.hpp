#pragma once

#include <memory>
#include <string>
#include <vector>

#include "buffer/buffer_pool_manager.hpp"
#include "catalog/catalog.hpp"
#include "concurrency/lock_manager.hpp"
#include "concurrency/log_manager.hpp"
#include "concurrency/transaction_manager.hpp"
#include "executor/executor_engine.hpp"
#include "storage/disk_manager.hpp"
#include "storage/tuple.hpp"

/**
 * @file repl.hpp
 * @brief Public interface for MiniDB's interactive REPL / CLI (Module 11).
 *
 * REPL is the application-facing entry point that ties together every
 * module built so far (Storage, Buffer Pool, Catalog, Concurrency, SQL
 * pipeline) into a single interactive command line: open a database file,
 * read SQL statements (or meta-commands) from standard input one at a
 * time, execute them, and print the results.
 *
 * ## WHY this header owns the entire construction chain rather than just
 *    holding an ExecutorEngine* (as the original plan sketch suggested)
 *
 * The plan sketch's `REPL` shows only `std::unique_ptr<ExecutorEngine>
 * engine_` as a member. That cannot work standalone: ExecutorEngine itself
 * only borrows non-owning pointers to a Catalog, a BufferPoolManager, and
 * optionally a TransactionManager (see executor/executor_engine.hpp) - it
 * owns none of them. Something has to own the full dependency chain for as
 * long as the REPL is alive, and the REPL is the natural (and only) owner
 * at this layer, since main.cpp (a later round) should not need to know
 * the construction order itself. This mirrors exactly the fixture pattern
 * already used by this project's executor tests (DiskManager ->
 * BufferPoolManager -> Catalog -> LogManager -> LockManager ->
 * TransactionManager -> ExecutorEngine, see e.g.
 * tests/executor/dml_ddl_executor_and_engine_test.cpp), just packaged as a
 * long-lived class instead of a per-test fixture.
 *
 * ## Why every statement runs inside its own transaction
 *
 * The REPL constructs its ExecutorEngine with a non-null
 * TransactionManager*, so every statement run via run()/execute_and_print()
 * executes inside its own begin()/commit()/abort() pair (see
 * executor_engine.hpp's constructor docs) rather than running unlocked and
 * unlogged. This gives the REPL real WAL durability and row-level locking
 * "for free" - there is no interactive use case in this round for letting
 * the user span an explicit multi-statement transaction (no `BEGIN`/
 * `COMMIT` meta-commands are defined here), so one transaction per
 * statement is the simplest correct behavior.
 *
 * ## Known limitation inherited from TransactionManager::abort()
 *
 * If a statement throws after it has already mutated table data (e.g. a
 * multi-row UPDATE that fails partway through), the REPL's automatic
 * abort() call releases locks and logs the abort, but does NOT undo the
 * rows already written - this is the same documented limitation as
 * TransactionManager::abort() itself (see concurrency/README.md). The
 * REPL does not work around this; it only reports the error to the user.
 */

namespace minidb {

/**
 * @brief Interactive read-SQL-execute-print loop over a single MiniDB
 *        database file.
 *
 * Owns the full module stack needed to run SQL against one database file:
 * DiskManager, BufferPoolManager, Catalog, LogManager, LockManager,
 * TransactionManager, and the ExecutorEngine that ties them together. A
 * REPL instance corresponds to exactly one open database file for its
 * entire lifetime - there is no "open a different file" operation in this
 * round (the user would exit and restart the process with a different
 * `db_path` argument instead).
 *
 * Not copyable or movable: it owns `std::unique_ptr`-held resources with
 * cross-references to each other via raw pointers (e.g. the
 * TransactionManager points at the LogManager and LockManager, the
 * ExecutorEngine points at the Catalog/BufferPoolManager/
 * TransactionManager), so moving or copying this class would require
 * re-pointing every cross-reference - no use case in this round needs
 * that, so the implicitly-deleted copy/move (due to the unique_ptr
 * members) is left as-is rather than writing custom move support.
 */
class REPL {
public:
    /**
     * @brief Opens (or creates) a database file and prepares the REPL to run.
     *
     * Constructs the full stack needed to execute SQL against @p db_path,
     * in dependency order: DiskManager -> BufferPoolManager -> Catalog ->
     * LogManager (WAL file at `db_path + ".wal"`) -> LockManager ->
     * TransactionManager -> ExecutorEngine (bound to the
     * TransactionManager, so every statement run via run() executes inside
     * its own begin()/commit()/abort() - see executor_engine.hpp's
     * constructor docs and this header's class-level WHY).
     *
     * WHY the LogManager's path is derived here rather than reusing
     * DiskManager's own `.wal` file: DiskManager already opens
     * `db_path + ".wal"` for its own (currently unused by this stack)
     * `write_log`/`read_log` byte-stream methods, but LogManager owns an
     * entirely independent `std::fstream` against whatever path it is
     * constructed with (see concurrency/log_manager.hpp's class-level WHY
     * for why LogManager does not share DiskManager's file). Reusing the
     * exact same suffix here keeps the on-disk naming convention
     * consistent for a human inspecting the directory, even though the two
     * `.wal` "concepts" are not actually backed by the same file handle.
     *
     * @param db_path Path to the database file. Created if it does not
     *        already exist (DiskManager's own contract). The caller is
     *        responsible for validating/resolving this path before
     *        constructing a REPL (see CLAUDE.md: no hardcoded paths, path
     *        sanitization happens in the caller, e.g. a future main.cpp
     *        parsing argv).
     *
     * @throws IOException if the database file or its WAL file cannot be
     *         opened or created (propagated from DiskManager/LogManager).
     */
    explicit REPL(const std::string& db_path);

    /**
     * @brief Runs the interactive read-SQL-execute-print loop until the
     *        user exits.
     *
     * Reads lines from std::cin, accumulating them into a statement buffer
     * until a line ending in ';' is seen (at which point the accumulated
     * buffer is passed to execute_and_print() and the buffer is cleared),
     * or a recognized meta-command starting with '.' is seen on its own
     * line, which takes effect immediately via handle_meta_command()
     * without needing a trailing ';' and without being added to the
     * statement buffer. Prints a "minidb> " prompt before each line is
     * read. Exits the loop on EOF (Ctrl-D on Unix / Ctrl-Z then Enter on
     * Windows) or when a meta-command sets `running_ = false` (i.e.
     * `.quit`/`.exit`).
     *
     * WHY accumulate until ';' rather than treat every line as a complete
     * statement: this project's Tokenizer/Parser (Modules 6-7) accept a
     * trailing ';' as optional but otherwise parse exactly one statement
     * per call - allowing a statement to be split across multiple input
     * lines (e.g. a long CREATE TABLE with many columns, one per line) is
     * a standard REPL convenience and costs nothing beyond buffering text
     * the REPL never otherwise interprets.
     */
    void run();

private:
    /**
     * @brief Executes one complete SQL statement and prints its result (or
     *        error) to standard output.
     *
     * Calls `engine_->execute_with_schema(sql)`. If the result Schema has
     * one or more columns (a SELECT), prints the result rows via
     * print_table(). If the Schema is empty (DML/DDL: INSERT/UPDATE/
     * DELETE/CREATE/DROP), prints a short confirmation instead (e.g. the
     * number of affected/returned rows) - there are no column headers to
     * show for those statement kinds.
     *
     * Catches ParseError, PlanError, and ExecutionError (the three
     * exception types every stage of the SQL pipeline may throw, see
     * executor_engine.hpp's execute()/execute_with_schema() docs) and
     * prints a one-line, user-facing error message instead of letting the
     * exception propagate and crash the REPL - a single bad statement must
     * not end the interactive session.
     *
     * @param sql A single SQL statement, with or without a trailing ';'.
     */
    void execute_and_print(const std::string& sql);

    /**
     * @brief Prints a result set as a column-aligned text table.
     *
     * Prints a header row built from `schema.get_column(i).name` for every
     * column, then one row per element of @p rows with each column's value
     * rendered via `Tuple::get_value(&schema, i).to_string()` (which already
     * renders NULL as "NULL" and gives every type a readable form - see
     * value.hpp). Finally prints a row count summary line (e.g.
     * "(3 rows)"), matching the convention of common SQL CLIs (e.g. psql,
     * sqlite3) so the user always knows how many rows were returned even
     * when the table itself is empty.
     *
     * @param rows   The result rows to print, in the order they should be
     *        displayed (already the final order produced by the executor
     *        tree - print_table does no further sorting/filtering).
     * @param schema The Schema describing @p rows' columns. Used for both
     *        the header row and to interpret each row's raw bytes via
     *        Tuple::get_value.
     */
    void print_table(const std::vector<Tuple>& rows, const Schema& schema);

    /**
     * @brief Prints the list of recognized meta-commands and a one-line
     *        description of each, for the `.help` meta-command.
     *
     * Lists `.tables`, `.schema <table>`, `.indexes`, `.help`, and
     * `.quit`/`.exit` - see handle_meta_command()'s docs for each
     * command's exact behavior.
     */
    void print_help();

    /**
     * @brief Recognizes and, if matched, immediately executes a
     *        meta-command.
     *
     * A meta-command is a line whose first non-whitespace character is
     * '.'. Recognized meta-commands (case-sensitive, matching sqlite3's
     * own convention):
     *
     * - `.tables`        - calls print_tables().
     * - `.schema <table>` - calls print_schema(table_name), where
     *   `table_name` is the (required) remainder of the line after
     *   `.schema` and any surrounding whitespace, trimmed.
     * - `.indexes`       - calls print_indexes().
     * - `.help`          - calls print_help().
     * - `.quit` / `.exit` - sets `running_ = false`, ending run()'s loop
     *   after this call returns.
     *
     * An unrecognized line starting with '.' is still treated as a
     * "handled" meta-command for the purposes of the return value (so
     * run() does not also try to feed it to the SQL pipeline as if it were
     * a malformed statement), but prints a one-line "unknown command"
     * message naming the unrecognized command and suggesting `.help`.
     *
     * @param line One line of input, as read by run(), not yet trimmed of
     *        leading/trailing whitespace.
     *
     * @return true if @p line was a recognized meta-command (handled
     *         internally; caller should not also treat it as SQL); false
     *         if @p line does not start with '.' (an ordinary SQL line,
     *         which the caller should append to its statement buffer
     *         instead).
     */
    bool handle_meta_command(const std::string& line);

    /**
     * @brief Prints the name of every table in the Catalog, one per line,
     *        for the `.tables` meta-command.
     *
     * Calls `catalog_->get_table_names()`. If the result is empty, prints
     * a one-line "no tables" message instead of an empty list, so the user
     * gets unambiguous feedback rather than silence.
     */
    void print_tables();

    /**
     * @brief Prints the column layout of one named table, for the
     *        `.schema <table>` meta-command.
     *
     * Looks up @p table_name via `catalog_->get_table(table_name)`. If
     * found, prints one line per column with its name, type (rendered as
     * a human-readable type name, e.g. "INTEGER", "VARCHAR(255)" -
     * including the declared length for VARCHAR via `Column::length`),
     * whether it is nullable, and whether it is (part of) the primary key.
     * If no table named @p table_name exists, prints a one-line error
     * message naming the missing table instead of throwing - consistent
     * with this class's general policy of never letting a user-facing
     * lookup failure crash the interactive session.
     *
     * @param table_name The table to describe, as typed by the user after
     *        `.schema` (already trimmed by handle_meta_command()).
     */
    void print_schema(const std::string& table_name);

    /**
     * @brief Prints every index on every table, for the `.indexes`
     *        meta-command.
     *
     * Iterates `catalog_->get_table_names()`, and for each table calls
     * `catalog_->get_table_indexes(table_name)`, printing one line per
     * returned IndexInfo with its name, table name, and indexed column
     * name (if set - see IndexInfo::column_name's own docs on the empty
     * string meaning "not specified"). If no table has any index, prints
     * a one-line "no indexes" message instead of nothing.
     */
    void print_indexes();

    /**
     * @brief Owns page-level I/O for the main database file and (the
     *        DiskManager's own, currently unused by this stack) WAL file.
     *
     * Constructed first, since every other member below either directly
     * or transitively depends on it being alive (BufferPoolManager reads/
     * writes pages through it).
     */
    std::unique_ptr<DiskManager> disk_manager_;

    /**
     * @brief Owns the in-memory page cache backing the Catalog and every
     *        table/index this REPL session touches.
     *
     * Constructed after `disk_manager_` (which it points at and requires
     * to remain alive for its own entire lifetime, see
     * buffer/buffer_pool_manager.hpp's constructor docs).
     */
    std::unique_ptr<BufferPoolManager> bpm_;

    /**
     * @brief Owns the table/column/index metadata for this database file.
     *
     * Constructed after `bpm_` (which it points at, see
     * catalog/catalog.hpp's constructor docs). Used directly by
     * print_tables()/print_schema()/print_indexes(), and indirectly by
     * `engine_` for every statement that resolves a table or index name.
     */
    std::unique_ptr<Catalog> catalog_;

    /**
     * @brief Owns the write-ahead log this REPL session's transactions
     *        append to.
     *
     * Opens its own file at `db_path + ".wal"`, independent of
     * `disk_manager_` (see concurrency/log_manager.hpp's class-level WHY).
     * Constructed before `txn_manager_`, which points at it.
     */
    std::unique_ptr<LogManager> log_manager_;

    /**
     * @brief Owns the row-level lock table for this REPL session's
     *        transactions.
     *
     * Default-constructed (LockManager() takes no arguments). Constructed
     * before `txn_manager_`, which points at it.
     */
    std::unique_ptr<LockManager> lock_manager_;

    /**
     * @brief Owns the begin/commit/abort lifecycle of every transaction
     *        this REPL session runs (one per statement - see this header's
     *        class-level WHY).
     *
     * Points at `log_manager_` and `lock_manager_` (both must remain alive
     * for its entire lifetime, see concurrency/transaction_manager.hpp's
     * constructor docs). Constructed before `engine_`, which points at it.
     */
    std::unique_ptr<TransactionManager> txn_manager_;

    /**
     * @brief The SQL pipeline entry point: tokenizes, parses, plans,
     *        optimizes, and executes every statement run() reads.
     *
     * Constructed last, after every dependency it points at (`catalog_`,
     * `bpm_`, `txn_manager_`) is already alive. Bound to a non-null
     * TransactionManager*, so every execute_with_schema() call wraps its
     * statement in its own transaction - see this header's class-level WHY.
     */
    std::unique_ptr<ExecutorEngine> engine_;

    /**
     * @brief Whether run()'s read loop should keep going.
     *
     * Starts `true`. Set to `false` by handle_meta_command() when it sees
     * `.quit`/`.exit`, or by run() itself upon reaching EOF on std::cin -
     * either condition ends the loop after the current iteration.
     */
    bool running_ = true;
};

}  // namespace minidb
