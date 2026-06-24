#pragma once
#include <vector>
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"
#include "storage/value.hpp"

namespace minidb {

/**
 * @brief Executes an AggregatePlanNode: computes COUNT/SUM/AVG/MIN/MAX over
 *        every row produced by its single child, collapsing them into
 *        exactly one output row.
 *
 * Always has exactly one child executor (mirroring AggregatePlanNode always
 * having exactly one child in children[0]). Like SortExecutor, this is not
 * purely pull-based end-to-end: init() must fully exhaust the child before
 * next() can yield the (single) result row, since no AggregateSpec's final
 * value is known until every row has been seen.
 *
 * ## Per-function accumulation rule
 *
 * For each AggregateSpec in plan_->aggregates, independently:
 *  - Count: increments a running count for every child row (if
 *    is_count_star) or for every row whose `argument` evaluates without
 *    error (otherwise) - this engine has no NULL representation for stored
 *    data (see Value::is_null()'s docs: it is a transient, never-persisted
 *    sentinel), so every evaluated argument always counts. If `distinct`,
 *    only the first occurrence of each distinct evaluated Value counts
 *    (compared via compare_values(), tracked in a per-spec linear-scan
 *    seen-list - see DistinctValueSet below).
 *  - Sum: evaluates `argument` for every row, widens it to a running
 *    accumulator (int64_t if the output column's type is BIGINT, double if
 *    DOUBLE - the Planner already decided this when building output_schema,
 *    so this executor never re-derives it), honoring `distinct` exactly
 *    like Count.
 *  - Avg: evaluates `argument` for every row, accumulates BOTH a running
 *    double sum and a running count (honoring `distinct`), and divides at
 *    the end.
 *  - Min/Max: evaluates `argument` for every row, tracks the
 *    smallest/largest Value seen so far via compare_values() (DISTINCT has
 *    no effect on Min/Max - a duplicate value cannot change which value is
 *    smallest/largest, so this executor does not bother deduplicating for
 *    these two even if `distinct` happens to be true).
 *
 * ## Empty result set (the child produced zero rows)
 *
 * Count and Sum have a well-defined identity element and emit it (0,
 * typed per output_schema): see AggregatePlanNode's docs - this is a
 * deliberate engine-specific convention chosen in place of standard SQL's
 * "return NULL", since this engine has no NULL representation for stored
 * data. Avg, Min, and Max have no such identity element and instead throw
 * ExecutionError - fabricating a value (e.g. 0) would silently look like a
 * real result rather than communicating "there was nothing to aggregate".
 *
 * This decision applies per-spec, independently - e.g.
 * `SELECT COUNT(*), MAX(salary) FROM empty_table` throws (because of
 * MAX), even though COUNT(*) alone would have succeeded with 0.
 */
class AggregateExecutor : public Executor {
public:
    /**
     * @brief Constructs an AggregateExecutor.
     *
     * @param ctx   Shared executor dependencies (Catalog, BufferPoolManager).
     *        Not owned; must outlive this executor.
     * @param plan  The AggregatePlanNode carrying the aggregate specs to
     *        compute. Not owned; must outlive this executor.
     * @param child The executor producing the rows to aggregate over
     *        (already filtered, if a WHERE clause was present). Ownership
     *        is transferred to this AggregateExecutor.
     */
    AggregateExecutor(ExecutorContext* ctx, const AggregatePlanNode* plan, std::unique_ptr<Executor> child);

    /**
     * @brief Exhausts the child and computes every AggregateSpec's final value.
     *
     * Calls child_->init(), then repeatedly calls child_->next(), feeding
     * each row to every AggregateSpec's accumulator per this class's
     * per-function accumulation rule (see class docs). Once the child is
     * exhausted, finalizes each accumulator into one Value per spec (in
     * plan_->aggregates order), builds the single result Tuple, and sets
     * has_emitted_ = false so the first next() call returns it.
     *
     * @throws ExecutionError if Avg, Min, or Max's accumulator never saw a
     *         single row (see class docs' "Empty result set" section), or
     *         if evaluating any spec's argument against any row throws
     *         (e.g. a comparison inside Min/Max's compare_values() call
     *         fails because the column's type is not comparable).
     */
    void init() override;

    /**
     * @brief Yields the single computed result row, then signals exhaustion.
     *
     * @param tuple Out-parameter populated with the result row on the
     *        first call. Must not be nullptr.
     *
     * @return true on the first call (after init() has computed the
     *         result); false on every call after that.
     */
    bool next(Tuple* tuple) override;

    /**
     * @brief Returns the schema of the single row this aggregate produces.
     *
     * @return plan_->output_schema - one column per AggregateSpec, in
     *         plan_->aggregates order, named via each spec's display_name.
     */
    const Schema& output_schema() const override;

private:
    /** Shared executor dependencies. Not owned. */
    ExecutorContext* ctx_;

    /** The plan node carrying the aggregate specs to compute. Not owned. */
    const AggregatePlanNode* plan_;

    /** The single child executor whose rows are aggregated over. Owned. */
    std::unique_ptr<Executor> child_;

    /** The single computed result row, built by init(). */
    Tuple result_;

    /** True once next() has already returned result_ once. */
    bool has_emitted_ = false;
};

}  // namespace minidb
