#pragma once
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"

namespace minidb {

/**
 * @brief Executes an InsertPlanNode: INSERT INTO table [(cols)] VALUES (exprs).
 *
 * A DML leaf executor (no children, per plan_node.hpp's leaf-node
 * convention for InsertPlanNode). Performs the entire INSERT statement's
 * side effect on its first next() call and always returns false — there
 * is no result row set to pull, matching InsertPlanNode's empty
 * output_schema.
 */
class InsertExecutor : public Executor {
public:
    /**
     * @brief Constructs an InsertExecutor.
     *
     * @param ctx  Shared executor dependencies (Catalog, BufferPoolManager).
     *        Not owned; must outlive this executor.
     * @param plan The InsertPlanNode carrying the target table, resolved
     *        column names, and value expressions. Not owned; must
     *        outlive this executor.
     */
    InsertExecutor(ExecutorContext* ctx, const InsertPlanNode* plan);

    /**
     * @brief Resets this executor's internal "already ran" flag.
     *
     * Performs no I/O itself; the actual insert happens lazily on the
     * first next() call (see next()'s documentation). Must be called
     * exactly once before next().
     */
    void init() override;

    /**
     * @brief Performs the INSERT's side effect on the first call.
     *
     * Evaluates plan_->values (constant expressions — no row context, so
     * any ColumnRefExpr inside them is a semantic error caught at
     * evaluation time via ExprEvaluator constructed with
     * tuple = nullptr) and builds one Tuple matching the target table's
     * full schema column order; columns not named in
     * plan_->column_names are left as SQL NULL. Inserts the resulting
     * Tuple via TableHeap::insert_tuple(), then inserts the appropriate
     * key into every index on that table (via
     * Catalog::get_table_indexes). Subsequent calls (done_ == true) are
     * a no-op.
     *
     * @param tuple Unused — never populated, since INSERT produces no
     *        result rows.
     *
     * @return Always false.
     *
     * @throws ExecutionError if the target table does not exist, if a
     *         value expression fails to evaluate, or if
     *         TableHeap::insert_tuple() fails (buffer pool full).
     */
    bool next(Tuple* tuple) override;

    /**
     * @brief Returns the (empty) schema for this DML statement.
     *
     * @return empty_schema_, matching InsertPlanNode::output_schema.
     */
    const Schema& output_schema() const override;

private:
    /** Shared executor dependencies. Not owned. */
    ExecutorContext* ctx_;

    /** The plan node carrying the target table, columns, and values. Not owned. */
    const InsertPlanNode* plan_;

    /** Empty schema returned by output_schema(), matching the PlanNode's. */
    Schema empty_schema_{ {} };

    /** Set to true after next()'s first call performs the insert. */
    bool done_ = false;
};

}  // namespace minidb
