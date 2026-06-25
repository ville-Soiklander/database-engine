#pragma once
#include <vector>
#include "executor/aggregate_executor.hpp"
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"
#include "storage/value.hpp"

namespace minidb {

/**
 * @brief Executes a GroupAggregatePlanNode: partitions every row produced
 *        by its single child into groups (rows agreeing on every
 *        plan_->group_by_columns value), then computes plan_->select_items
 *        per group, producing exactly one output row per group.
 *
 * Always has exactly one child executor (mirroring GroupAggregatePlanNode
 * always having exactly one child in children[0]). Like AggregateExecutor
 * and SortExecutor, this is not purely pull-based end-to-end: init() must
 * fully exhaust the child before next() can yield the first result row,
 * since group membership cannot be known until every row has been seen.
 *
 * ## Grouping algorithm
 *
 * Maintains an ordered list of groups, each identified by its
 * group_by_columns values (a small vector<Value>, compared component-wise
 * via compare_values() - this engine's Value type has no hash function, so
 * group lookup is a linear scan over the groups seen so far, exactly the
 * same complexity tradeoff AggregateAccumulator's DISTINCT dedup already
 * accepts). For each child row, in order: evaluates plan_->group_by_columns
 * against it to compute that row's key, linear-scans existing groups for a
 * matching key (compare_values() == 0 on every component) - if found,
 * feeds the row into that group's existing AggregateAccumulators; if not
 * found, creates a new group (in encounter order - groups are emitted in
 * the order their first row was seen, not sorted by key) with one fresh
 * AggregateAccumulator per `GroupSelectItem` where is_aggregate is true,
 * and records this row as that group's "representative row" (used to read
 * out each is_aggregate == false item's value - see below).
 *
 * For each `GroupSelectItem` where `is_aggregate` is false, the item's
 * value is read directly from the group's representative row at
 * `column_name` - well-defined because Planner::plan_select_group_by()
 * only ever allows such an item if `column_name` is itself one of
 * `group_by_columns`, so every row in the group agrees on that value.
 *
 * ## Why zero rows in means zero rows out (unlike AggregateExecutor)
 *
 * If the child produces zero rows, zero groups are ever created, so
 * next() simply returns false immediately - there is no single fallback
 * row the way AggregateExecutor always produces one even over zero input
 * rows (see GroupAggregatePlanNode's own docs for why). A direct
 * consequence: AggregateAccumulator::finalize()'s "Avg/Min/Max throw on
 * empty" case can never actually fire here - every group that exists has
 * at least one row by construction, so every accumulator created for that
 * group has consume() called on it at least once.
 *
 * ## HAVING (plan_->having_predicate non-null)
 *
 * Mirrors AggregateExecutor's "HAVING" docs exactly, just applied per
 * group instead of once for the whole child: each group also gets one
 * AggregateAccumulator per entry in plan_->having_aggregates (fed only
 * that group's rows, alongside the group's regular select_items
 * accumulators, in the same per-row loop), and after finalizing a group's
 * row, the (AggregateExpr*, Value) side table built from
 * having_aggregates/having_aggregate_nodes is used to evaluate
 * plan_->having_predicate against that group's representative row (via
 * the 3-argument ExprEvaluator constructor). A group whose
 * having_predicate evaluates to false contributes NO row to result_rows_
 * at all - it is simply skipped, not appended.
 */
class GroupAggregateExecutor : public Executor {
public:
    /**
     * @brief Constructs a GroupAggregateExecutor.
     *
     * @param ctx   Shared executor dependencies (Catalog, BufferPoolManager).
     *        Not owned; must outlive this executor.
     * @param plan  The GroupAggregatePlanNode carrying the grouping columns
     *        and select items to compute. Not owned; must outlive this
     *        executor.
     * @param child The executor producing the rows to group and aggregate
     *        over (already filtered, if a WHERE clause was present).
     *        Ownership is transferred to this GroupAggregateExecutor.
     */
    GroupAggregateExecutor(ExecutorContext* ctx, const GroupAggregatePlanNode* plan, std::unique_ptr<Executor> child);

    /**
     * @brief Exhausts the child, partitions its rows into groups, and
     *        computes every group's output row (applying HAVING if
     *        present).
     *
     * Runs the grouping algorithm described in the class docs (now also
     * feeding every having_aggregates accumulator alongside each group's
     * regular ones, if plan_->having_predicate is non-null), then - for
     * each group, in encounter order - finalizes every aggregate
     * accumulator and reads every plain-column item from the group's
     * representative row, builds that group's result Tuple, and - per
     * this class's "HAVING" docs - either appends it to result_rows_ or
     * skips it entirely. Sets cursor_ = 0 so the first next() call
     * returns result_rows_[0] (if any rows survived at all).
     *
     * @throws ExecutionError if evaluating any group_by_columns entry,
     *         any AggregateSpec's argument, or plan_->having_predicate
     *         against any row throws (e.g. a referenced column does not
     *         exist in the child's schema).
     */
    void init() override;

    /**
     * @brief Yields rows from result_rows_ in encounter order.
     *
     * @param tuple Out-parameter populated with result_rows_[cursor_],
     *        advancing cursor_. Must not be nullptr.
     *
     * @return true if *tuple was populated; false once every group's row
     *         has already been returned (including immediately, on the
     *         very first call, if zero groups were ever created).
     */
    bool next(Tuple* tuple) override;

    /**
     * @brief Returns the schema of the rows this node produces.
     *
     * @return plan_->output_schema - one column per GroupSelectItem, in
     *         plan_->select_items order.
     */
    const Schema& output_schema() const override;

private:
    /** Shared executor dependencies. Not owned. */
    ExecutorContext* ctx_;

    /** The plan node carrying the grouping columns and select items to compute. Not owned. */
    const GroupAggregatePlanNode* plan_;

    /** The single child executor whose rows are grouped and aggregated over. Owned. */
    std::unique_ptr<Executor> child_;

    /** Every group's computed result row, in encounter order, built by init(). */
    std::vector<Tuple> result_rows_;

    /** Index into result_rows_ of the next row to return from next(). */
    std::size_t cursor_ = 0;
};

}  // namespace minidb
