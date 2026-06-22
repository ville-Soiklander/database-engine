#pragma once
#include <string>
#include <utility>
#include <vector>
#include "buffer/buffer_pool_manager.hpp"
#include "catalog/catalog.hpp"
#include "concurrency/transaction_manager.hpp"
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"

namespace minidb {

/**
 * @brief Factory + convenience entry point tying the whole SQL pipeline together.
 *
 * ExecutorEngine is the single class application code (the REPL/CLI,
 * Module 11) needs to interact with: give it a SQL string, get back the
 * resulting rows. Internally it chains every module built so far:
 * Tokenizer (6) -> Parser (7) -> Planner + Optimizer (8) -> Executor (9),
 * optionally wrapped in a Transaction Manager (10) -driven transaction.
 */
class ExecutorEngine {
public:
    /**
     * @brief Constructs an ExecutorEngine bound to a Catalog and BufferPoolManager.
     *
     * @param catalog     Used to resolve table/index names. Not owned.
     * @param bpm         Used to read/write table pages. Not owned.
     * @param txn_manager Optional. If non-null, every execute()/
     *        execute_with_schema() call begins a fresh Transaction before
     *        running the statement and commits it afterward (or aborts it
     *        if the statement throws), giving every executor in the tree
     *        access to a live Transaction via ExecutorContext::txn so it
     *        can take row locks and append WAL records. If null (the
     *        default), statements run exactly as they did before this
     *        round's Module 9/10 integration: no locking, no logging -
     *        this is what every pre-existing test in this project still
     *        does. Not owned.
     */
    explicit ExecutorEngine(Catalog* catalog, BufferPoolManager* bpm, TransactionManager* txn_manager = nullptr);

    /**
     * @brief Recursively builds an Executor tree matching @p plan.
     *
     * Dispatches on `plan->type()`, `static_cast`s to the concrete
     * PlanNode subtype, recursively builds an Executor for each of
     * `plan->children` first (for the row-producing non-leaf node types:
     * Filter, Projection, Sort, Limit), then constructs the matching
     * concrete Executor.
     *
     * @param plan The plan node to build an executor for. Must not be
     *        nullptr.
     *
     * @return A heap-allocated Executor matching @p plan's node type.
     */
    std::unique_ptr<Executor> create_executor(const PlanNode* plan);

    /**
     * @brief Runs a SQL string end-to-end and returns its result rows.
     *
     * Tokenizes, parses, plans, optimizes, and executes @p sql, then
     * collects every row produced by `next()` into a vector. For
     * statements that produce no rows (DML/DDL), returns an empty vector
     * after the statement's side effect has already taken place. If this
     * engine was constructed with a TransactionManager, the whole
     * statement runs inside its own begin()/commit() (or begin()/abort()
     * on exception) - see the constructor's docs.
     *
     * @param sql A single SQL statement (a trailing ';' is optional, per
     *        Parser's contract).
     *
     * @return The result rows, in the order produced by the executor
     *         tree. Empty for DML/DDL statements or a SELECT with no
     *         matching rows.
     *
     * @throws ParseError, PlanError, or ExecutionError, matching whichever
     *         stage of the pipeline first detects a problem with @p sql.
     */
    std::vector<Tuple> execute(const std::string& sql);

    /**
     * @brief Same as execute(), but also returns the result rows' Schema.
     *
     * Added for the REPL/CLI (Module 11), which needs column names to
     * print a result table header - information execute() alone doesn't
     * expose. Returns an empty Schema alongside an empty row vector for
     * DML/DDL statements, matching the corresponding PlanNode's own empty
     * output_schema (see plan_node.hpp).
     *
     * @param sql A single SQL statement, same contract as execute().
     *
     * @return A pair of (result rows, their Schema).
     *
     * @throws ParseError, PlanError, or ExecutionError, same as execute().
     */
    std::pair<std::vector<Tuple>, Schema> execute_with_schema(const std::string& sql);

private:
    /**
     * @brief Shared implementation behind execute() and execute_with_schema().
     *
     * Pipeline plus the optional begin()/commit()/abort() transaction
     * wrapping live here once so both public methods stay in lock-step
     * rather than duplicating the pipeline.
     */
    std::pair<std::vector<Tuple>, Schema> run(const std::string& sql);

    ExecutorContext ctx_;
    TransactionManager* txn_manager_;
};

}  // namespace minidb
