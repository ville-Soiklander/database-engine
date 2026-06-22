/**
 * @file repl.cpp
 * @brief Implementation of MiniDB's interactive REPL / CLI (Module 11).
 *
 * Implements every method declared in repl.hpp exactly per its documented
 * contract (see that header for the full behavioral specification). This
 * file only wires together modules that already exist (DiskManager,
 * BufferPoolManager, Catalog, LogManager, LockManager, TransactionManager,
 * ExecutorEngine) and adds the human-facing read/print loop on top.
 */

#include "shell/repl.hpp"

#include <cctype>
#include <iostream>
#include <sstream>

#include "concurrency/recovery_manager.hpp"
#include "executor/execution_error.hpp"
#include "parser/parse_error.hpp"
#include "planner/plan_error.hpp"

namespace minidb {

namespace {

/// WHY pool_size is a local constant rather than a constructor parameter:
/// repl.hpp's constructor takes only db_path (it is a frozen interface) and
/// no test in this project varies the REPL's buffer pool size - 128 frames
/// is a reasonable default for an interactive session, matching the kind of
/// constant already used as a default elsewhere in this codebase (see
/// common/config.hpp's DEFAULT_BUFFER_POOL_SIZE for the equivalent idea at
/// the BufferPoolManager layer).
constexpr size_t kReplBufferPoolSize = 128;

/**
 * @brief Strips leading and trailing ASCII whitespace from a string.
 *
 * WHY a free function in an anonymous namespace rather than a private
 * REPL method: trimming is a pure, stateless string operation with no
 * dependency on any REPL member - keeping it here lets it be unit-tested
 * directly (see tests/shell/repl_logic_test.cpp) without needing a REPL
 * instance, and keeps repl.hpp's frozen interface untouched.
 *
 * @param s The string to trim. Not modified; a new string is returned.
 * @return A copy of @p s with leading/trailing whitespace (space, tab,
 *         carriage return, newline) removed. Empty if @p s is all
 *         whitespace.
 */
std::string trim(const std::string& s) {
    const char* whitespace = " \t\r\n";
    const size_t start = s.find_first_not_of(whitespace);
    if (start == std::string::npos) {
        return "";
    }
    const size_t end = s.find_last_not_of(whitespace);
    return s.substr(start, end - start + 1);
}

/**
 * @brief Renders a TypeId (plus, for VARCHAR, its declared length) as a
 *        human-readable SQL type name, for print_schema()'s `.schema`
 *        output.
 *
 * WHY this lives here instead of inside type_id.hpp: type_id.hpp is
 * intentionally kept free of any formatting/string concerns (see its own
 * file-level docs) so that the storage layer can include it without
 * pulling in <string> formatting helpers it does not need - the REPL is
 * the only module in this project that needs a human-readable rendering
 * of a TypeId, so the helper lives next to its only caller.
 *
 * @param type   The column's type.
 * @param length The column's declared length (only meaningful for
 *        TypeId::VARCHAR; ignored for every other type).
 * @return A readable type name, e.g. "INTEGER", "VARCHAR(30)", "DOUBLE".
 */
std::string type_to_string(TypeId type, uint32_t length) {
    switch (type) {
        case TypeId::BOOLEAN:
            return "BOOLEAN";
        case TypeId::INTEGER:
            return "INTEGER";
        case TypeId::BIGINT:
            return "BIGINT";
        case TypeId::FLOAT:
            return "FLOAT";
        case TypeId::DOUBLE:
            return "DOUBLE";
        case TypeId::VARCHAR:
            return "VARCHAR(" + std::to_string(length) + ")";
        case TypeId::TIMESTAMP:
            return "TIMESTAMP";
        case TypeId::INVALID:
        default:
            // WHY "INVALID" rather than an exception: a Schema actually
            // stored in a TableInfo should never contain an INVALID column
            // (see catalog.hpp's validation contract), but print_schema()
            // must not crash the interactive session even on a corrupted/
            // unexpected value - it just prints what it sees.
            return "INVALID";
    }
}

}  // namespace

REPL::REPL(const std::string& db_path) {
    // WHY exactly this order: each later object's constructor takes a raw
    // pointer to an earlier one and requires it to already be alive (see
    // repl.hpp's class-level docs and constructor docs for the full
    // dependency chain rationale).
    disk_manager_ = std::make_unique<DiskManager>(db_path);
    bpm_ = std::make_unique<BufferPoolManager>(kReplBufferPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());
    log_manager_ = std::make_unique<LogManager>(db_path + ".wal");

    // WHY recovery runs here, right after Catalog/LogManager/BufferPoolManager
    // exist but before TransactionManager/ExecutorEngine are constructed:
    // RecoveryManager::recover() must undo every "loser" transaction's
    // writes (left behind by a previous, uncleanly-terminated process)
    // before this session accepts a single new statement - see
    // recovery_manager.hpp's class docs. RecoveryManager itself is
    // stateless after recover() returns, so a local, non-owned instance is
    // enough; nothing needs to keep it alive for the REPL's lifetime.
    RecoveryManager recovery_manager(log_manager_.get(), catalog_.get(), bpm_.get());
    recovery_manager.recover();

    lock_manager_ = std::make_unique<LockManager>();
    txn_manager_ = std::make_unique<TransactionManager>(log_manager_.get(), lock_manager_.get());
    engine_ = std::make_unique<ExecutorEngine>(catalog_.get(), bpm_.get(), txn_manager_.get());
}

void REPL::run() {
    std::string buffer;

    while (running_) {
        std::cout << "minidb> ";
        std::string line;
        if (!std::getline(std::cin, line)) {
            // EOF (Ctrl-D / Ctrl-Z+Enter) reached - end the loop gracefully,
            // matching run()'s documented exit condition.
            break;
        }

        const std::string trimmed_for_check = trim(line);
        if (!trimmed_for_check.empty() && trimmed_for_check.front() == '.') {
            // Meta-commands take effect immediately on their own line and
            // are never added to the SQL statement buffer (see run()'s docs).
            handle_meta_command(line);
            continue;
        }

        if (trimmed_for_check.empty()) {
            // An empty (or all-whitespace) line contributes nothing to a
            // statement and would otherwise insert a stray separator into
            // the buffer - simplest correct behavior is to just skip it.
            continue;
        }

        if (!buffer.empty()) {
            // Separate accumulated lines with a space so a statement split
            // across multiple lines (e.g. a multi-column CREATE TABLE)
            // still tokenizes as if it had been typed on one line.
            buffer += " ";
        }
        buffer += line;

        // A statement is considered complete once its last non-whitespace
        // character is ';' - see run()'s WHY for why buffering until ';'
        // (rather than treating every line as a full statement) is needed.
        const std::string trimmed_buffer = trim(buffer);
        if (!trimmed_buffer.empty() && trimmed_buffer.back() == ';') {
            execute_and_print(buffer);
            buffer.clear();
        }
    }
}

void REPL::execute_and_print(const std::string& sql) {
    try {
        auto [rows, schema] = engine_->execute_with_schema(sql);
        if (schema.get_column_count() > 0) {
            print_table(rows, schema);
        } else {
            // DML/DDL statements produce no rows/columns - print a short
            // confirmation instead so the user knows the statement ran.
            std::cout << "OK (" << rows.size() << " rows)" << std::endl;
        }
    } catch (const ParseError& e) {
        std::cout << "Error: " << e.what() << std::endl;
    } catch (const PlanError& e) {
        std::cout << "Error: " << e.what() << std::endl;
    } catch (const ExecutionError& e) {
        std::cout << "Error: " << e.what() << std::endl;
    }
}

void REPL::print_table(const std::vector<Tuple>& rows, const Schema& schema) {
    // Header row: column names, space-separated. Simplicity over alignment
    // per repl.hpp's docs - no padding/column-width computation needed.
    std::ostringstream header;
    for (uint32_t i = 0; i < schema.get_column_count(); ++i) {
        if (i > 0) {
            header << " ";
        }
        header << schema.get_column(i).name;
    }
    std::cout << header.str() << std::endl;

    for (const Tuple& row : rows) {
        std::ostringstream line;
        for (uint32_t i = 0; i < schema.get_column_count(); ++i) {
            if (i > 0) {
                line << " ";
            }
            line << row.get_value(&schema, i).to_string();
        }
        std::cout << line.str() << std::endl;
    }

    std::cout << "(" << rows.size() << " rows)" << std::endl;
}

void REPL::print_help() {
    std::cout << ".tables          list every table in the database\n"
                 ".schema <table>  show <table>'s columns (name, type, nullable, primary key)\n"
                 ".indexes         list every index on every table\n"
                 ".help            show this list of meta-commands\n"
                 ".quit / .exit    exit the REPL"
              << std::endl;
}

bool REPL::handle_meta_command(const std::string& line) {
    const std::string trimmed = trim(line);
    if (trimmed.empty() || trimmed.front() != '.') {
        // Not a meta-command at all - caller should treat it as SQL.
        return false;
    }

    if (trimmed == ".tables") {
        print_tables();
        return true;
    }

    // ".schema <table>" - the table name is whatever remains after the
    // ".schema" prefix and any surrounding whitespace, trimmed.
    const std::string schema_prefix = ".schema";
    if (trimmed.size() >= schema_prefix.size() &&
        trimmed.compare(0, schema_prefix.size(), schema_prefix) == 0 &&
        (trimmed.size() == schema_prefix.size() || std::isspace(static_cast<unsigned char>(trimmed[schema_prefix.size()])))) {
        const std::string table_name = trim(trimmed.substr(schema_prefix.size()));
        print_schema(table_name);
        return true;
    }

    if (trimmed == ".indexes") {
        print_indexes();
        return true;
    }

    if (trimmed == ".help") {
        print_help();
        return true;
    }

    if (trimmed == ".quit" || trimmed == ".exit") {
        running_ = false;
        return true;
    }

    // Unrecognized '.' command: still "handled" (return true) so run()
    // does not try to feed it to the SQL pipeline, but report it clearly.
    std::cout << "Unknown command: " << trimmed << " (try .help)" << std::endl;
    return true;
}

void REPL::print_tables() {
    const std::vector<std::string> names = catalog_->get_table_names();
    if (names.empty()) {
        std::cout << "No tables." << std::endl;
        return;
    }
    for (const std::string& name : names) {
        std::cout << name << std::endl;
    }
}

void REPL::print_schema(const std::string& table_name) {
    TableInfo* table = catalog_->get_table(table_name);
    if (table == nullptr) {
        std::cout << "Error: no such table: " << table_name << std::endl;
        return;
    }

    const Schema& schema = table->schema;
    for (uint32_t i = 0; i < schema.get_column_count(); ++i) {
        const Column& col = schema.get_column(i);
        std::cout << col.name << " " << type_to_string(col.type, col.length)
                   << (col.nullable ? " NULL" : " NOT NULL")
                   << (col.primary_key ? " PRIMARY KEY" : "") << std::endl;
    }
}

void REPL::print_indexes() {
    const std::vector<std::string> table_names = catalog_->get_table_names();

    bool printed_any = false;
    for (const std::string& table_name : table_names) {
        const std::vector<IndexInfo*> indexes = catalog_->get_table_indexes(table_name);
        for (const IndexInfo* index : indexes) {
            std::cout << index->name << " on " << index->table_name;
            if (!index->column_name.empty()) {
                std::cout << "(" << index->column_name << ")";
            }
            std::cout << std::endl;
            printed_any = true;
        }
    }

    if (!printed_any) {
        std::cout << "No indexes." << std::endl;
    }
}

}  // namespace minidb
