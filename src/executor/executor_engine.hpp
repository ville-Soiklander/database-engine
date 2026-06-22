#pragma once
#include <string>
#include <vector>
#include "buffer/buffer_pool_manager.hpp"
#include "catalog/catalog.hpp"
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"

namespace minidb {

/**
 * @brief Factory + convenience entry point tying the whole SQL pipeline together.
 *
 * ExecutorEngine is the single class application code (a future REPL/CLI,
 * Module 11) needs to interact with: give it a SQL string, get back the
 * resulting rows. Internally it chains every module built so far:
 * Tokenizer (6) -> Parser (7) -> Planner + Optimizer (8) -> Executor (9).
 */
class ExecutorEngine {
public:
    /**
     * @brief Constructs an ExecutorEngine bound to a Catalog and BufferPoolManager.
     *
     * @param catalog Used to resolve table/index names. Not owned.
     * @param bpm     Used to read/write table pages. Not owned.
     */
    ExecutorEngine(Catalog* catalog, BufferPoolManager* bpm);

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
     * after the statement's side effect has already taken place.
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

private:
    ExecutorContext ctx_;
};

}  // namespace minidb
