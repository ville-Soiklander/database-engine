#pragma once
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"

namespace minidb {

/**
 * @brief Executes a FilterPlanNode: filters its child's rows against a
 *        predicate.
 *
 * Always has exactly one child executor (mirroring FilterPlanNode always
 * having exactly one child in children[0]). Produced by the Planner for
 * every WHERE clause; eliminated by the Optimizer's push_down_predicates
 * rule whenever the predicate can be merged directly into a
 * SeqScanPlanNode, so a FilterExecutor only appears in the final
 * executor tree when that merge was not possible (e.g. the child is not
 * a plain scan).
 */
class FilterExecutor : public Executor {
public:
    /**
     * @brief Constructs a FilterExecutor.
     *
     * @param ctx   Shared executor dependencies (Catalog, BufferPoolManager).
     *        Not owned; must outlive this executor.
     * @param plan  The FilterPlanNode carrying the predicate to apply.
     *        Not owned; must outlive this executor.
     * @param child The executor producing the rows to filter. Ownership
     *        is transferred to this FilterExecutor.
     */
    FilterExecutor(ExecutorContext* ctx, const FilterPlanNode* plan, std::unique_ptr<Executor> child);

    /**
     * @brief Initializes this executor's child.
     *
     * Calls child_->init(). Must be called exactly once before next().
     */
    void init() override;

    /**
     * @brief Pulls rows from child_ until one satisfies plan_->predicate.
     *
     * Repeatedly calls child_->next(), evaluating plan_->predicate via an
     * ExprEvaluator bound to (row, child_->output_schema()) for each
     * candidate row, until a row evaluates to a true boolean Value or
     * the child is exhausted.
     *
     * @param tuple Out-parameter populated with the next matching row.
     *        Must not be nullptr.
     *
     * @return true if *tuple was populated; false once child_ is
     *         exhausted with no further matching rows.
     */
    bool next(Tuple* tuple) override;

    /**
     * @brief Returns the schema of the rows this filter produces.
     *
     * @return plan_->output_schema, identical to the child's schema
     *         (filtering does not change row shape).
     */
    const Schema& output_schema() const override;

private:
    /** Shared executor dependencies. Not owned. */
    ExecutorContext* ctx_;

    /** The plan node carrying the filter predicate. Not owned. */
    const FilterPlanNode* plan_;

    /** The single child executor whose rows are filtered. Owned. */
    std::unique_ptr<Executor> child_;
};

}  // namespace minidb
