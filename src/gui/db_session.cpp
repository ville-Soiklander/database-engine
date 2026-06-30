/**
 * @file db_session.cpp
 * @brief Implementation of DbSession and ensure_directory_exists() (see
 *        db_session.hpp for the full contract each must satisfy).
 *
 * Mirrors shell/repl.cpp's construction order and execute_and_print()/
 * print_table() logic exactly, differing only in that results are
 * collected into a QueryResult instead of being written to stdout - see
 * db_session.hpp's file-level WHY for why this duplicates REPL's chain
 * instead of reusing REPL itself.
 */

#include "gui/db_session.hpp"

#include <filesystem>

#include "executor/execution_error.hpp"
#include "parser/parse_error.hpp"
#include "planner/plan_error.hpp"

namespace minidb {

namespace {

/// WHY this matches shell/repl.cpp's kReplBufferPoolSize exactly: DbSession
/// is REPL's sibling with the identical module stack (see db_session.hpp's
/// file-level WHY) - there is no reason for the GUI's interactive session to
/// use a different buffer pool size than the text REPL's, and no test in
/// this project varies it.
constexpr size_t kSessionBufferPoolSize = 128;

}  // namespace

DbSession::DbSession(const std::string& db_path) {
    // WHY exactly this order: each later object's constructor takes a raw
    // pointer to an earlier one and requires it to already be alive - same
    // dependency chain as REPL::REPL() (see shell/repl.cpp), since both
    // build the identical module stack.
    disk_manager_ = std::make_unique<DiskManager>(db_path);
    bpm_ = std::make_unique<BufferPoolManager>(kSessionBufferPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());
    log_manager_ = std::make_unique<LogManager>(db_path + ".wal");
    lock_manager_ = std::make_unique<LockManager>();
    txn_manager_ = std::make_unique<TransactionManager>(log_manager_.get(), lock_manager_.get());
    engine_ = std::make_unique<ExecutorEngine>(catalog_.get(), bpm_.get(), txn_manager_.get());
}

DbSession::~DbSession() = default;

QueryResult DbSession::run_sql(const std::string& sql) {
    QueryResult result;

    try {
        auto [rows, schema] = engine_->execute_with_schema(sql);

        if (schema.get_column_count() > 0) {
            // A SELECT: populate column_names/rows from the returned Schema
            // and Tuples, same rendering REPL's print_table() uses, so NULL
            // values render as the literal text "NULL" - see
            // db_session.hpp's run_sql() docs.
            result.column_names.reserve(schema.get_column_count());
            for (uint32_t i = 0; i < schema.get_column_count(); ++i) {
                result.column_names.push_back(schema.get_column(i).name);
            }

            result.rows.reserve(rows.size());
            for (const Tuple& row : rows) {
                std::vector<std::string> rendered_row;
                rendered_row.reserve(schema.get_column_count());
                for (uint32_t i = 0; i < schema.get_column_count(); ++i) {
                    rendered_row.push_back(row.get_value(&schema, i).to_string());
                }
                result.rows.push_back(std::move(rendered_row));
            }
        }

        // For DDL/DML (empty schema) this is the only place the row count
        // is available; for a SELECT it is redundant with rows.size(),
        // provided for caller convenience - matches db_session.hpp's docs.
        result.rows_affected = static_cast<int64_t>(rows.size());
        result.ok = true;
    } catch (const ParseError& e) {
        result.ok = false;
        result.error_message = e.what();
    } catch (const PlanError& e) {
        result.ok = false;
        result.error_message = e.what();
    } catch (const ExecutionError& e) {
        result.ok = false;
        result.error_message = e.what();
    }

    return result;
}

void ensure_directory_exists(const std::string& file_path) {
    const std::filesystem::path parent = std::filesystem::path(file_path).parent_path();
    if (!parent.empty()) {
        // create_directories() is already a no-op if the directory exists,
        // per its own contract - no need to check existence first.
        std::filesystem::create_directories(parent);
    }
}

}  // namespace minidb
