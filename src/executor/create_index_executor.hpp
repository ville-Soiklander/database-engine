#pragma once
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"

namespace minidb {

/**
 * @brief Executes a CreateIndexPlanNode: CREATE INDEX name ON table (column).
 *
 * A DDL leaf executor (no children, per plan_node.hpp's leaf-node
 * convention). Performs the entire CREATE INDEX statement's side effect
 * on its first next() call and always returns false.
 */
class CreateIndexExecutor : public Executor {
public:
    /**
     * @brief Constructs a CreateIndexExecutor.
     *
     * @param ctx  Shared executor dependencies (Catalog, BufferPoolManager).
     *        Not owned; must outlive this executor.
     * @param plan The CreateIndexPlanNode carrying the new index's name,
     *        target table, and target column. Not owned; must outlive
     *        this executor.
     */
    CreateIndexExecutor(ExecutorContext* ctx, const CreateIndexPlanNode* plan);

    /**
     * @brief Resets this executor's internal "already ran" flag.
     *
     * Performs no I/O itself; the actual index creation happens lazily
     * on the first next() call (see next()'s documentation). Must be
     * called exactly once before next().
     */
    void init() override;

    /**
     * @brief Performs the CREATE INDEX's side effect on the first call.
     *
     * Calls Catalog::create_index(plan_->index_name, plan_->table_name,
     * plan_->column_name), then backfills the new index by scanning
     * every existing row in the table (via a TableHeap::Iterator) and
     * inserting its key (the indexed column's value, converted to
     * int64_t) into the freshly created index — so CREATE INDEX on a
     * non-empty table indexes the existing data, not just future
     * inserts. Subsequent calls (done_ == true) are a no-op.
     *
     * @param tuple Unused — never populated, since CREATE INDEX produces
     *        no result rows.
     *
     * @return Always false.
     *
     * @throws ExecutionError if Catalog::create_index() returns nullptr
     *         (the index name is empty or already exists, the table
     *         does not exist, or the column does not exist), or if an
     *         existing row's indexed column value cannot be converted to
     *         int64_t.
     */
    bool next(Tuple* tuple) override;

    /**
     * @brief Returns the (empty) schema for this DDL statement.
     *
     * @return empty_schema_, matching CreateIndexPlanNode::output_schema.
     */
    const Schema& output_schema() const override;

private:
    /** Shared executor dependencies. Not owned. */
    ExecutorContext* ctx_;

    /** The plan node carrying the new index's name, table, and column. Not owned. */
    const CreateIndexPlanNode* plan_;

    /** Empty schema returned by output_schema(), matching the PlanNode's. */
    Schema empty_schema_{ {} };

    /** Set to true after next()'s first call performs the index creation. */
    bool done_ = false;
};

}  // namespace minidb
