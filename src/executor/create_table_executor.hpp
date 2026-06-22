#pragma once
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"

namespace minidb {

/**
 * @brief Executes a CreateTablePlanNode: CREATE TABLE table (col_defs).
 *
 * A DDL leaf executor (no children, per plan_node.hpp's leaf-node
 * convention). Performs the entire CREATE TABLE statement's side effect
 * on its first next() call and always returns false.
 */
class CreateTableExecutor : public Executor {
public:
    /**
     * @brief Constructs a CreateTableExecutor.
     *
     * @param ctx  Shared executor dependencies (Catalog, BufferPoolManager).
     *        Not owned; must outlive this executor.
     * @param plan The CreateTablePlanNode carrying the new table's name
     *        and column definitions. Not owned; must outlive this
     *        executor.
     */
    CreateTableExecutor(ExecutorContext* ctx, const CreateTablePlanNode* plan);

    /**
     * @brief Resets this executor's internal "already ran" flag.
     *
     * Performs no I/O itself; the actual table creation happens lazily
     * on the first next() call (see next()'s documentation). Must be
     * called exactly once before next().
     */
    void init() override;

    /**
     * @brief Performs the CREATE TABLE's side effect on the first call.
     *
     * Builds a Catalog Schema from plan_->columns, mapping each
     * ColumnDef to a Column (choosing the VARCHAR-length constructor
     * when a column's type == TypeId::VARCHAR, and the fixed-size
     * constructor otherwise), then calls
     * Catalog::create_table(plan_->table_name, schema). Subsequent calls
     * (done_ == true) are a no-op.
     *
     * @param tuple Unused — never populated, since CREATE TABLE produces
     *        no result rows.
     *
     * @return Always false.
     *
     * @throws ExecutionError if Catalog::create_table() returns nullptr
     *         (the table name is empty, already exists, or the buffer
     *         pool is full).
     */
    bool next(Tuple* tuple) override;

    /**
     * @brief Returns the (empty) schema for this DDL statement.
     *
     * @return empty_schema_, matching CreateTablePlanNode::output_schema.
     */
    const Schema& output_schema() const override;

private:
    /** Shared executor dependencies. Not owned. */
    ExecutorContext* ctx_;

    /** The plan node carrying the new table's name and columns. Not owned. */
    const CreateTablePlanNode* plan_;

    /** Empty schema returned by output_schema(), matching the PlanNode's. */
    Schema empty_schema_{ {} };

    /** Set to true after next()'s first call performs the table creation. */
    bool done_ = false;
};

}  // namespace minidb
