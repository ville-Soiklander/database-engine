#pragma once

#include <cstdint>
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

/**
 * @file db_session.hpp
 * @brief A reusable, UI-framework-agnostic wrapper around one open MiniDB
 *        database file, exposing structured query results instead of
 *        printed text.
 *
 * This is the GUI's equivalent of shell/repl.hpp's REPL class: it owns the
 * exact same module stack (DiskManager -> BufferPoolManager -> Catalog ->
 * LogManager -> LockManager -> TransactionManager -> ExecutorEngine) and
 * runs SQL through the same ExecutorEngine::execute_with_schema() entry
 * point REPL uses - but returns a QueryResult instead of printing to
 * stdout, so any caller (this project's ImGui-based GUI, or in principle
 * any other UI) can render results however it likes.
 *
 * WHY this duplicates REPL's construction chain instead of reusing REPL
 * itself: REPL's public interface is built entirely around an interactive
 * stdin/stdout loop (run()), with no method that returns structured
 * results - retrofitting one would mean changing REPL's already-frozen,
 * tested public interface for a caller (this GUI) that does not want
 * REPL's print-to-stdout behavior at all, and does not read from stdin.
 * DbSession is REPL's sibling, not a wrapper around it: identical
 * dependency chain and per-statement execution semantics (both call the
 * same ExecutorEngine::execute_with_schema()), different output contract.
 * This mirrors the project's established pattern of small, single-purpose
 * classes over one another's frozen interfaces (e.g. JoinExecutor never
 * wraps SeqScanExecutor's higher-level behavior, only its next()).
 */

namespace minidb {

/**
 * @brief One executed SQL statement's result, in a UI-friendly structured
 *        form - no Tuple/Schema/Value exposed beyond this boundary, so a
 *        rendering layer (e.g. an ImGui table widget) never needs to link
 *        against minidb_executor's lower-level types directly.
 */
struct QueryResult {
    /**
     * @brief False iff ParseError, PlanError, or ExecutionError was
     *        caught while running the statement.
     *
     * When false, error_message is non-empty and column_names/rows/
     * rows_affected are all left at their default-constructed (empty/
     * zero) state - callers should check ok before reading anything else.
     */
    bool ok = false;

    /** @brief Empty iff ok is true; otherwise the caught exception's what(). */
    std::string error_message;

    /**
     * @brief Result column names, in order. Empty for a DDL/DML statement
     *        (CREATE/DROP/INSERT/UPDATE/DELETE) - those have no columns to
     *        display, see rows_affected instead.
     */
    std::vector<std::string> column_names;

    /**
     * @brief Result rows. Each inner vector has exactly column_names.size()
     *        elements, one already-rendered string per column (via
     *        Value::to_string(), the same rendering REPL's print_table()
     *        uses - so NULL renders as the literal text "NULL" and every
     *        type gets a human-readable form). Empty for a DDL/DML
     *        statement, same as column_names.
     */
    std::vector<std::vector<std::string>> rows;

    /**
     * @brief Number of rows this statement returned or affected.
     *
     * For a SELECT, equals rows.size() (redundant, provided for caller
     * convenience). For DDL/DML, this is the only place the row count is
     * available, since column_names/rows are empty - matches what REPL's
     * print_table() shows as "(N rows)" for non-SELECT statements.
     */
    int64_t rows_affected = 0;
};

/**
 * @brief Owns one open MiniDB database file's full module stack and
 *        exposes a single run_sql() entry point returning structured
 *        results.
 *
 * A DbSession instance corresponds to exactly one open database file for
 * its entire lifetime, exactly like REPL - there is no "open a different
 * file" operation.
 *
 * Not copyable or movable: owns unique_ptr-held resources with
 * cross-references to each other via raw pointers (same reasoning as
 * REPL - see shell/repl.hpp's class docs).
 */
class DbSession {
public:
    /**
     * @brief Opens (or creates) a database file, constructing the full
     *        module stack needed to execute SQL against it.
     *
     * Same construction order as REPL's constructor (DiskManager ->
     * BufferPoolManager -> Catalog -> LogManager -> LockManager ->
     * TransactionManager -> ExecutorEngine, the LogManager's WAL file at
     * `db_path + ".wal"`).
     *
     * @param db_path Path to the database file. Created if it does not
     *        already exist. This constructor does NOT create the
     *        containing directory if it is missing - call
     *        ensure_directory_exists(db_path) first if that is not
     *        already guaranteed (see its docs).
     *
     * @throws IOException if the database file or its WAL file cannot be
     *         opened or created.
     */
    explicit DbSession(const std::string& db_path);

    /** @brief Releases the module stack in reverse construction order (default destructor order is already correct for unique_ptr members). */
    ~DbSession();

    DbSession(const DbSession&) = delete;
    DbSession& operator=(const DbSession&) = delete;
    DbSession(DbSession&&) = delete;
    DbSession& operator=(DbSession&&) = delete;

    /**
     * @brief Executes one complete SQL statement and returns its result
     *        as structured data, never throwing.
     *
     * Calls `engine_->execute_with_schema(sql)` - identical execution
     * semantics to REPL's execute_and_print() (same call, same per-
     * statement transaction handling, since both are thin callers of the
     * same ExecutorEngine), differing only in how the result is reported:
     *
     *  - If the returned Schema has one or more columns (a SELECT),
     *    populates column_names from it and rows from every result row's
     *    values via `Tuple::get_value(...).to_string()`.
     *  - If the Schema is empty (DDL/DML), leaves column_names/rows empty
     *    and sets rows_affected to the returned row vector's size
     *    (matches what REPL prints as "(N rows)" for these statement
     *    kinds).
     *  - On success either way, ok is true and error_message is empty.
     *
     * Catches ParseError, PlanError, and ExecutionError (the same three
     * exception types REPL's execute_and_print() catches) and returns a
     * QueryResult with ok=false and error_message set to the caught
     * exception's what(), instead of letting the exception propagate - a
     * single bad statement must not crash the caller, exactly like REPL's
     * existing policy.
     *
     * @param sql A single SQL statement, with or without a trailing ';'.
     *
     * @return A QueryResult describing success/failure and, on success,
     *         the result columns/rows (empty for DDL/DML) or the affected
     *         row count.
     */
    QueryResult run_sql(const std::string& sql);

private:
    std::unique_ptr<DiskManager> disk_manager_;
    std::unique_ptr<BufferPoolManager> bpm_;
    std::unique_ptr<Catalog> catalog_;
    std::unique_ptr<LogManager> log_manager_;
    std::unique_ptr<LockManager> lock_manager_;
    std::unique_ptr<TransactionManager> txn_manager_;
    std::unique_ptr<ExecutorEngine> engine_;
};

/**
 * @brief Ensures the directory containing @p file_path exists, creating it
 *        (and any missing parent directories) if necessary.
 *
 * Used by the GUI's startup code to guarantee its demo database's
 * containing directory exists before constructing a DbSession there. Per
 * this project's "no hardcoded paths" convention, callers resolve
 * @p file_path dynamically (e.g. relative to the current working
 * directory) - this function itself has no knowledge of any specific path
 * and performs no resolution beyond what std::filesystem::path does.
 *
 * @param file_path Path to a file (not a directory) whose PARENT
 *        directory should be created if missing. If @p file_path has no
 *        parent component (a bare filename, e.g. "minidb.db"), this is a
 *        no-op - the current working directory is assumed to already
 *        exist.
 *
 * @throws std::filesystem::filesystem_error if directory creation fails
 *         (e.g. a permissions problem).
 */
void ensure_directory_exists(const std::string& file_path);

}  // namespace minidb
