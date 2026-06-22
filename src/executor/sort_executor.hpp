#pragma once
#include <cstddef>
#include <vector>
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"

namespace minidb {

/**
 * @brief Executes a SortPlanNode: sorts its child's rows by ORDER BY
 *        keys.
 *
 * Always has exactly one child executor (mirroring SortPlanNode always
 * having exactly one child in children[0]). Unlike the other
 * row-producing executors, SortExecutor is not purely pull-based
 * end-to-end: init() must fully exhaust its child before next() can
 * yield the first (sorted) row, since the correct ordering of any row
 * cannot be known until every row has been seen.
 */
class SortExecutor : public Executor {
public:
    /**
     * @brief Constructs a SortExecutor.
     *
     * @param ctx   Shared executor dependencies (Catalog, BufferPoolManager).
     *        Not owned; must outlive this executor.
     * @param plan  The SortPlanNode carrying the ORDER BY keys, applied
     *        left-to-right (primary key first). Not owned; must outlive
     *        this executor.
     * @param child The executor producing the rows to sort. Ownership is
     *        transferred to this SortExecutor.
     */
    SortExecutor(ExecutorContext* ctx, const SortPlanNode* plan, std::unique_ptr<Executor> child);

    /**
     * @brief Exhausts the child and sorts every row it produced.
     *
     * Calls child_->init(), then repeatedly calls child_->next() until
     * exhausted, collecting every row into sorted_rows_. Sorts
     * sorted_rows_ using a stable sort (so that ties on earlier ORDER BY
     * keys are broken by later keys rather than reordered arbitrarily),
     * comparing each pair of rows key-by-key via plan_->order_by
     * (resolved against child_->output_schema()) and compare_values()
     * from expr_evaluator.hpp, honoring each key's ascending/descending
     * direction.
     */
    void init() override;

    /**
     * @brief Yields rows from sorted_rows_ in sorted order.
     *
     * @param tuple Out-parameter populated with sorted_rows_[cursor_],
     *        advancing cursor_. Must not be nullptr.
     *
     * @return true if *tuple was populated; false once every row in
     *         sorted_rows_ has already been returned.
     */
    bool next(Tuple* tuple) override;

    /**
     * @brief Returns the schema of the rows this sort produces.
     *
     * @return plan_->output_schema, identical to the child's schema
     *         (sorting does not change row shape).
     */
    const Schema& output_schema() const override;

private:
    /** Shared executor dependencies. Not owned. */
    ExecutorContext* ctx_;

    /** The plan node carrying the ORDER BY keys. Not owned. */
    const SortPlanNode* plan_;

    /** The single child executor whose rows are sorted. Owned. */
    std::unique_ptr<Executor> child_;

    /** Every row pulled from child_ during init(), sorted in place. */
    std::vector<Tuple> sorted_rows_;

    /** Index into sorted_rows_ of the next row to return from next(). */
    std::size_t cursor_ = 0;
};

}  // namespace minidb
