#pragma once
#include <vector>
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"
#include "storage/value.hpp"

namespace minidb {

/**
 * @brief Accumulates one AggregateSpec's running state across however many
 *        rows it is fed, and finalizes that state into a single Value.
 *
 * Factored out so AggregateExecutor and GroupAggregateExecutor (see
 * group_aggregate_executor.hpp) share EXACTLY the same per-function
 * accumulation and finalization rules, rather than each reimplementing
 * the same subtle logic (the DISTINCT-skip-for-Min/Max rule, the empty-
 * set identity-vs-throw rule, reading the output type from the plan
 * instead of re-deriving it) independently and risking the two drifting
 * apart. AggregateExecutor uses exactly one instance per AggregateSpec,
 * fed every row from its child; GroupAggregateExecutor uses one instance
 * per (group, AggregateSpec) pair, each fed only that group's rows - the
 * accumulation/finalization rules themselves are identical either way,
 * only the row set fed in differs.
 *
 * ## Per-function accumulation rule
 *
 * For the bound AggregateSpec, independently of any other accumulator:
 *  - **NULL inputs are skipped first, before any of the per-function
 *    rules below apply** (Phase 4c-2b): unless `spec->is_count_star`,
 *    consume() evaluates `spec->argument` and - if the result is_null()
 *    (a real, observable NULL as of the storage layer's NULL bitmap, not
 *    merely a transient sentinel - see Schema::null_bitmap_bytes()'s
 *    docs in catalog.hpp) - returns immediately without updating ANY
 *    running state, for every function (Count/Sum/Avg/Min/Max alike).
 *    This matches the SQL standard: every aggregate function except
 *    COUNT(*) ignores NULL inputs. COUNT(*) never evaluates `argument`
 *    at all (is_count_star short-circuits before this check), so it is
 *    unaffected and keeps counting every row regardless of any NULL
 *    column.
 *  - Count: increments a running count for every row consume() is called
 *    with (if is_count_star) or for every row whose `argument` evaluates
 *    to a non-null Value (otherwise - see the NULL-skip rule above). If
 *    `distinct`, only the first occurrence of each distinct evaluated
 *    Value counts (compared via compare_values(), tracked in a
 *    linear-scan seen-list).
 *  - Sum: evaluates `argument` for every row (skipping NULLs per above),
 *    widens it to a running accumulator (int64_t if the output type is
 *    BIGINT, double if DOUBLE - decided by the constructor's output_type
 *    parameter, never re-derived here), honoring `distinct` exactly like
 *    Count.
 *  - Avg: evaluates `argument` for every row (skipping NULLs per above),
 *    accumulates BOTH a running double sum and a running count (honoring
 *    `distinct`), and divides at finalize() time.
 *  - Min/Max: evaluates `argument` for every row (skipping NULLs per
 *    above), tracks the smallest/largest Value seen so far via
 *    compare_values() (DISTINCT has no effect on Min/Max - a duplicate
 *    value cannot change which value is smallest/largest, so consume()
 *    does not bother deduplicating for these two even if `distinct`
 *    happens to be true).
 *
 * ## Empty result set (consume() was never called, or every call was a
 * DISTINCT-skipped duplicate)
 *
 * Count and Sum have a well-defined identity element and finalize() emits
 * it (0, typed per output_type): see AggregatePlanNode's docs - this is a
 * deliberate engine-specific convention chosen in place of standard SQL's
 * "return NULL", predating this engine's NULL bitmap (Phase 4c-2b) and
 * left unchanged now that one exists, for backward compatibility with
 * every existing Phase 4a/4b-1/4b-2 query. Avg, Min, and Max have no such
 * identity element and instead
 * finalize() throws ExecutionError - fabricating a value (e.g. 0) would
 * silently look like a real result rather than communicating "there was
 * nothing to aggregate".
 */
class AggregateAccumulator {
public:
    /**
     * @brief Constructs an accumulator for one AggregateSpec, with no rows
     *        consumed yet.
     *
     * @param spec   The aggregate spec to accumulate. Not owned; must
     *        outlive this accumulator.
     * @param output_type The TypeId finalize() must produce - read by the
     *        caller from the owning plan node's output_schema at this
     *        spec's column index (see AggregatePlanNode/
     *        GroupAggregatePlanNode's docs for how the Planner decided
     *        this type; it is never re-derived here).
     */
    AggregateAccumulator(const AggregateSpec* spec, TypeId output_type);

    /**
     * @brief Feeds one row into this accumulator's running state, per the
     *        class docs' "Per-function accumulation rule".
     *
     * @param row    The row to evaluate spec's argument against (not read
     *        at all if spec->is_count_star).
     * @param schema @p row's schema, for evaluating spec->argument via
     *        ExprEvaluator.
     *
     * @throws ExecutionError if evaluating spec->argument against @p row
     *         throws (e.g. a column it references does not exist in
     *         @p schema), or if a Min/Max comparison fails because the
     *         evaluated value is not comparable to the running extreme
     *         (see compare_values()).
     */
    void consume(const Tuple& row, const Schema& schema);

    /**
     * @brief Finalizes the accumulated state into a single Value, per the
     *        class docs' "Empty result set" section.
     *
     * @return The finalized Value, typed per the constructor's output_type.
     *
     * @throws ExecutionError if this accumulator's function is Avg, Min,
     *         or Max and consume() was never called, or every call was a
     *         DISTINCT-skipped duplicate (Count/Sum never throw here -
     *         they finalize to their identity element, 0, instead).
     */
    Value finalize() const;

private:
    /** The aggregate spec this accumulator computes. Not owned. */
    const AggregateSpec* spec_;

    /** The TypeId finalize() must produce. */
    TypeId output_type_;

    /** Running count, used by Count directly and by Avg alongside sum_. */
    int64_t count_ = 0;

    /** Running sum, used by Sum and Avg. Always accumulated as double regardless of output_type_; narrowed to int64_t in finalize() only if output_type_ is BIGINT. */
    double sum_ = 0.0;

    /** True once a Min/Max running extreme has been recorded at least once. */
    bool has_extreme_ = false;

    /** The current running minimum/maximum, valid iff has_extreme_. */
    Value extreme_;

    /** Values already counted/summed by a DISTINCT spec, for linear-scan dedup. Unused (stays empty) if !spec_->distinct or spec_'s function is Min/Max. */
    std::vector<Value> seen_;
};

/**
 * @brief Executes an AggregatePlanNode: computes COUNT/SUM/AVG/MIN/MAX over
 *        every row produced by its single child, collapsing them into
 *        exactly one output row - or, if plan_->having_predicate is
 *        present and evaluates to false, zero output rows.
 *
 * Always has exactly one child executor (mirroring AggregatePlanNode always
 * having exactly one child in children[0]). Like SortExecutor, this is not
 * purely pull-based end-to-end: init() must fully exhaust the child before
 * next() can yield the (single) result row, since no AggregateSpec's final
 * value is known until every row has been seen.
 *
 * Builds one AggregateAccumulator per entry in plan_->aggregates (see that
 * class's docs for the full per-function accumulation/empty-result rules
 * this executor relies on, rather than re-implementing them), feeds every
 * child row to every accumulator via consume(), then calls finalize() on
 * each to build the single result row.
 *
 * ## HAVING (plan_->having_predicate non-null)
 *
 * Builds a SECOND, independent set of AggregateAccumulators - one per
 * entry in plan_->having_aggregates (not deduplicated against
 * plan_->aggregates, even if the same aggregate appears in both - see
 * AggregatePlanNode's "HAVING" docs) - fed from the SAME child rows in the
 * SAME pass. After finalizing both sets, pairs each having_aggregates[i]'s
 * finalized Value with the pointer at plan_->having_aggregate_nodes[i]
 * into a `vector<pair<const AggregateExpr*, Value>>`, constructs an
 * ExprEvaluator over the (single) result row using the 3-argument
 * constructor with that side table, and evaluates plan_->having_predicate.
 * If it evaluates to false, has_emitted_ is set true immediately (so
 * next() returns false right away, producing zero rows) instead of ever
 * exposing result_.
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
     * @brief Exhausts the child, computes every AggregateSpec's final
     *        value, and applies HAVING if present.
     *
     * Builds one AggregateAccumulator per entry in plan_->aggregates, plus
     * (if plan_->having_predicate is non-null) one more per entry in
     * plan_->having_aggregates (reading each one's output type from
     * plan_->output_schema/the spec's own resolved type respectively -
     * never re-derived). Calls child_->init(), then repeatedly calls
     * child_->next(), calling every accumulator's (both sets') consume()
     * on each row. Once the child is exhausted, calls every accumulator's
     * finalize(), builds the single result Tuple from plan_->aggregates'
     * accumulators, and - if plan_->having_predicate is non-null -
     * evaluates it per this class's "HAVING" docs, setting has_emitted_ =
     * true immediately (skipping the result row) if it evaluates to
     * false. Otherwise sets has_emitted_ = false so the first next() call
     * returns the result row.
     *
     * @throws ExecutionError if any accumulator's consume() or finalize()
     *         throws (see AggregateAccumulator's docs), or if evaluating
     *         plan_->having_predicate throws.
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
