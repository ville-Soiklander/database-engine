#pragma once
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"

namespace minidb {

/**
 * @brief Executes a ProjectionPlanNode: projects a subset of columns
 *        from its child's rows.
 *
 * Always has exactly one child executor (mirroring ProjectionPlanNode
 * always having exactly one child in children[0]). Produced by the
 * Planner for every non-`SELECT *` query; absent entirely for
 * `SELECT *` since the scan's own output already matches what the
 * caller wants.
 */
class ProjectionExecutor : public Executor {
public:
    /**
     * @brief Constructs a ProjectionExecutor.
     *
     * @param ctx   Shared executor dependencies (Catalog, BufferPoolManager).
     *        Not owned; must outlive this executor.
     * @param plan  The ProjectionPlanNode carrying the column names to
     *        project, in SELECT list order. Not owned; must outlive this
     *        executor.
     * @param child The executor producing the rows to project from.
     *        Ownership is transferred to this ProjectionExecutor.
     */
    ProjectionExecutor(ExecutorContext* ctx, const ProjectionPlanNode* plan, std::unique_ptr<Executor> child);

    /**
     * @brief Initializes this executor's child.
     *
     * Calls child_->init(). Must be called exactly once before next().
     */
    void init() override;

    /**
     * @brief Pulls one row from child_ and projects it down to
     *        plan_->column_names.
     *
     * For each column in plan_->column_names, resolves its value from
     * the pulled row using child_->output_schema() to locate the source
     * column index, then builds a new Tuple laid out according to
     * plan_->output_schema (which contains exactly the projected
     * columns, in projection order).
     *
     * @param tuple Out-parameter populated with the next projected row.
     *        Must not be nullptr.
     *
     * @return true if *tuple was populated; false once child_ is
     *         exhausted.
     */
    bool next(Tuple* tuple) override;

    /**
     * @brief Returns the schema of the rows this projection produces.
     *
     * @return plan_->output_schema, containing only the projected
     *         columns in plan_->column_names order.
     */
    const Schema& output_schema() const override;

private:
    /** Shared executor dependencies. Not owned. */
    ExecutorContext* ctx_;

    /** The plan node carrying the projected column names. Not owned. */
    const ProjectionPlanNode* plan_;

    /** The single child executor whose rows are projected. Owned. */
    std::unique_ptr<Executor> child_;
};

}  // namespace minidb
