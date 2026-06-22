#pragma once
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"

namespace minidb {

/**
 * @brief Executes a DeletePlanNode: DELETE FROM table [WHERE expr].
 *
 * A DML leaf executor (no children — DeletePlanNode carries no child
 * SeqScan plan node, by design; see plan_node.hpp). Like
 * UpdateExecutor, performs its own internal sequential scan of the
 * target table via a TableHeap::Iterator, using
 * Iterator::get_rid() to recover the exact RID of each row it visits.
 * Performs the entire DELETE statement's side effect on its first
 * next() call and always returns false.
 */
class DeleteExecutor : public Executor {
public:
    /**
     * @brief Constructs a DeleteExecutor.
     *
     * @param ctx  Shared executor dependencies (Catalog, BufferPoolManager).
     *        Not owned; must outlive this executor.
     * @param plan The DeletePlanNode carrying the target table and
     *        optional WHERE clause. Not owned; must outlive this
     *        executor.
     */
    DeleteExecutor(ExecutorContext* ctx, const DeletePlanNode* plan);

    /**
     * @brief Resets this executor's internal "already ran" flag.
     *
     * Performs no I/O itself; the actual scan-and-delete happens lazily
     * on the first next() call (see next()'s documentation). Must be
     * called exactly once before next().
     */
    void init() override;

    /**
     * @brief Performs the DELETE's side effect on the first call.
     *
     * Opens a TableHeap for plan_->table_name and iterates every tuple
     * via TableHeap::Iterator. For each row matching plan_->where_clause
     * (evaluated via ExprEvaluator bound to the row and the table's
     * schema; every row matches if where_clause is null), calls
     * TableHeap::mark_delete() using the RID obtained from
     * Iterator::get_rid(), and removes the corresponding entries from
     * every index on the table (via Catalog::get_table_indexes).
     * Subsequent calls (done_ == true) are a no-op.
     *
     * @param tuple Unused — never populated, since DELETE produces no
     *        result rows.
     *
     * @return Always false.
     *
     * @throws ExecutionError if the target table does not exist, or if
     *         the WHERE clause expression fails to evaluate.
     */
    bool next(Tuple* tuple) override;

    /**
     * @brief Returns the (empty) schema for this DML statement.
     *
     * @return empty_schema_, matching DeletePlanNode::output_schema.
     */
    const Schema& output_schema() const override;

private:
    /** Shared executor dependencies. Not owned. */
    ExecutorContext* ctx_;

    /** The plan node carrying the target table and WHERE clause. Not owned. */
    const DeletePlanNode* plan_;

    /** Empty schema returned by output_schema(), matching the PlanNode's. */
    Schema empty_schema_{ {} };

    /** Set to true after next()'s first call performs the scan-and-delete. */
    bool done_ = false;
};

}  // namespace minidb
