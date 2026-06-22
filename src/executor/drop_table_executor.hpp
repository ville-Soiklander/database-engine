#pragma once
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"

namespace minidb {

/**
 * @brief Executes a DropTablePlanNode: DROP TABLE table.
 *
 * A DDL leaf executor (no children, per plan_node.hpp's leaf-node
 * convention). Performs the entire DROP TABLE statement's side effect on
 * its first next() call and always returns false.
 */
class DropTableExecutor : public Executor {
public:
    /**
     * @brief Constructs a DropTableExecutor.
     *
     * @param ctx  Shared executor dependencies (Catalog, BufferPoolManager).
     *        Not owned; must outlive this executor.
     * @param plan The DropTablePlanNode carrying the name of the table to
     *        drop. Not owned; must outlive this executor.
     */
    DropTableExecutor(ExecutorContext* ctx, const DropTablePlanNode* plan);

    /**
     * @brief Resets this executor's internal "already ran" flag.
     *
     * Performs no I/O itself; the actual drop happens lazily on the
     * first next() call (see next()'s documentation). Must be called
     * exactly once before next().
     */
    void init() override;

    /**
     * @brief Performs the DROP TABLE's side effect on the first call.
     *
     * Calls Catalog::drop_table(plan_->table_name). Note (matching
     * Catalog's own documented limitation) that this does not free the
     * table's on-disk pages — page-level deallocation is out of scope
     * for both the Catalog and this executor. Subsequent calls
     * (done_ == true) are a no-op.
     *
     * @param tuple Unused — never populated, since DROP TABLE produces
     *        no result rows.
     *
     * @return Always false.
     */
    bool next(Tuple* tuple) override;

    /**
     * @brief Returns the (empty) schema for this DDL statement.
     *
     * @return empty_schema_, matching DropTablePlanNode::output_schema.
     */
    const Schema& output_schema() const override;

private:
    /** Shared executor dependencies. Not owned. */
    ExecutorContext* ctx_;

    /** The plan node carrying the name of the table to drop. Not owned. */
    const DropTablePlanNode* plan_;

    /** Empty schema returned by output_schema(), matching the PlanNode's. */
    Schema empty_schema_{ {} };

    /** Set to true after next()'s first call performs the drop. */
    bool done_ = false;
};

}  // namespace minidb
