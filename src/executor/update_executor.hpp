#pragma once
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"

namespace minidb {

/**
 * @brief Executes an UpdatePlanNode: UPDATE table SET ... [WHERE expr].
 *
 * A DML leaf executor (no children — UpdatePlanNode carries no child
 * SeqScan plan node, by design; see plan_node.hpp). Because it has no
 * child to pull rows from, UpdateExecutor performs its own internal
 * sequential scan of the target table via a TableHeap::Iterator,
 * using the Iterator::get_rid() accessor (added as a prerequisite to
 * this module) to recover the exact RID of each row it visits, since
 * mutating a row in place requires that row's physical location.
 * Performs the entire UPDATE statement's side effect on its first
 * next() call and always returns false.
 */
class UpdateExecutor : public Executor {
public:
    /**
     * @brief Constructs an UpdateExecutor.
     *
     * @param ctx  Shared executor dependencies (Catalog, BufferPoolManager).
     *        Not owned; must outlive this executor.
     * @param plan The UpdatePlanNode carrying the target table,
     *        assignments, and optional WHERE clause. Not owned; must
     *        outlive this executor.
     */
    UpdateExecutor(ExecutorContext* ctx, const UpdatePlanNode* plan);

    /**
     * @brief Resets this executor's internal "already ran" flag.
     *
     * Performs no I/O itself; the actual scan-and-update happens lazily
     * on the first next() call (see next()'s documentation). Must be
     * called exactly once before next().
     */
    void init() override;

    /**
     * @brief Performs the UPDATE's side effect on the first call.
     *
     * Opens a TableHeap for plan_->table_name and iterates every tuple
     * via TableHeap::Iterator. For each row matching plan_->where_clause
     * (evaluated via ExprEvaluator bound to the row and the table's
     * schema; every row matches if where_clause is null), applies
     * plan_->assignments to produce a modified Tuple and writes it back
     * in place via TableHeap::update_tuple() using the RID obtained from
     * Iterator::get_rid(). Also refreshes any index entries (via
     * Catalog::get_table_indexes) on columns that were changed by the
     * assignments. Subsequent calls (done_ == true) are a no-op.
     *
     * @param tuple Unused — never populated, since UPDATE produces no
     *        result rows.
     *
     * @return Always false.
     *
     * @throws ExecutionError if the target table does not exist, if the
     *         WHERE clause or an assignment expression fails to
     *         evaluate, or if TableHeap::update_tuple() fails.
     */
    bool next(Tuple* tuple) override;

    /**
     * @brief Returns the (empty) schema for this DML statement.
     *
     * @return empty_schema_, matching UpdatePlanNode::output_schema.
     */
    const Schema& output_schema() const override;

private:
    /** Shared executor dependencies. Not owned. */
    ExecutorContext* ctx_;

    /** The plan node carrying the target table, assignments, and WHERE clause. Not owned. */
    const UpdatePlanNode* plan_;

    /** Empty schema returned by output_schema(), matching the PlanNode's. */
    Schema empty_schema_{ {} };

    /** Set to true after next()'s first call performs the scan-and-update. */
    bool done_ = false;
};

}  // namespace minidb
