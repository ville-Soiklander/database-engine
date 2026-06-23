#pragma once
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"

namespace minidb {

/**
 * @brief Executes a DropIndexPlanNode: DROP INDEX index_name.
 *
 * A DDL leaf executor (no children, per plan_node.hpp's leaf-node
 * convention). Performs the entire DROP INDEX statement's side effect on
 * its first next() call and always returns false.
 */
class DropIndexExecutor : public Executor {
public:
    /**
     * @brief Constructs a DropIndexExecutor.
     *
     * @param ctx  Shared executor dependencies (Catalog, BufferPoolManager).
     *        Not owned; must outlive this executor.
     * @param plan The DropIndexPlanNode carrying the name of the index to
     *        drop. Not owned; must outlive this executor.
     */
    DropIndexExecutor(ExecutorContext* ctx, const DropIndexPlanNode* plan);

    /**
     * @brief Resets this executor's internal "already ran" flag.
     *
     * Performs no I/O itself; the actual drop happens lazily on the
     * first next() call (see next()'s documentation). Must be called
     * exactly once before next().
     */
    void init() override;

    /**
     * @brief Performs the DROP INDEX's side effect on the first call.
     *
     * Calls Catalog::drop_index(plan_->index_name). Note (matching
     * Catalog's own documented limitation) that this does not free the
     * index's on-disk B+Tree pages — page-level deallocation is out of
     * scope for both the Catalog and this executor. Subsequent calls
     * (done_ == true) are a no-op.
     *
     * @param tuple Unused — never populated, since DROP INDEX produces
     *        no result rows.
     *
     * @return Always false.
     */
    bool next(Tuple* tuple) override;

    /**
     * @brief Returns the (empty) schema for this DDL statement.
     *
     * @return empty_schema_, matching DropIndexPlanNode::output_schema.
     */
    const Schema& output_schema() const override;

private:
    /** Shared executor dependencies. Not owned. */
    ExecutorContext* ctx_;

    /** The plan node carrying the name of the index to drop. Not owned. */
    const DropIndexPlanNode* plan_;

    /** Empty schema returned by output_schema(), matching the PlanNode's. */
    Schema empty_schema_{ {} };

    /** Set to true after next()'s first call performs the drop. */
    bool done_ = false;
};

}  // namespace minidb
