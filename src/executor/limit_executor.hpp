#pragma once
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"

namespace minidb {

/**
 * @brief Executes a LimitPlanNode: limits/offsets its child's rows.
 *
 * Always has exactly one child executor (mirroring LimitPlanNode always
 * having exactly one child in children[0]). Always the outermost node
 * in a SELECT's executor tree when LIMIT/OFFSET is present, so it only
 * ever sees rows that have already been filtered, sorted, and projected.
 */
class LimitExecutor : public Executor {
public:
    /**
     * @brief Constructs a LimitExecutor.
     *
     * @param ctx   Shared executor dependencies (Catalog, BufferPoolManager).
     *        Not owned; must outlive this executor.
     * @param plan  The LimitPlanNode carrying the limit/offset values
     *        (-1 meaning "no limit"/"no offset" respectively). Not
     *        owned; must outlive this executor.
     * @param child The executor producing the rows to limit. Ownership
     *        is transferred to this LimitExecutor.
     */
    LimitExecutor(ExecutorContext* ctx, const LimitPlanNode* plan, std::unique_ptr<Executor> child);

    /**
     * @brief Initializes this executor's child and resets internal counters.
     *
     * Calls child_->init() and resets skipped_/produced_ to 0. Must be
     * called exactly once before next().
     */
    void init() override;

    /**
     * @brief Discards plan_->offset rows, then yields up to plan_->limit
     *        rows from child_.
     *
     * On the first calls, pulls and discards rows from child_ until
     * skipped_ == plan_->offset (skipped entirely if plan_->offset ==
     * -1). Once past the offset, each call pulls one row from child_ and
     * returns it, incrementing produced_, until produced_ ==
     * plan_->limit (never capped if plan_->limit == -1) or child_ is
     * exhausted, after which next() always returns false.
     *
     * @param tuple Out-parameter populated with the next row to return
     *        to the caller. Must not be nullptr.
     *
     * @return true if *tuple was populated; false once the limit has
     *         been reached or child_ is exhausted.
     */
    bool next(Tuple* tuple) override;

    /**
     * @brief Returns the schema of the rows this limit produces.
     *
     * @return plan_->output_schema, identical to the child's schema.
     */
    const Schema& output_schema() const override;

private:
    /** Shared executor dependencies. Not owned. */
    ExecutorContext* ctx_;

    /** The plan node carrying the limit/offset values. Not owned. */
    const LimitPlanNode* plan_;

    /** The single child executor whose rows are limited. Owned. */
    std::unique_ptr<Executor> child_;

    /** Number of rows already discarded to satisfy plan_->offset. */
    int64_t skipped_ = 0;

    /** Number of rows already returned to the caller via next(). */
    int64_t produced_ = 0;
};

}  // namespace minidb
