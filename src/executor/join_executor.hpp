#pragma once
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"
#include "storage/tuple.hpp"

namespace minidb {

/**
 * @brief Executes a JoinPlanNode: a nested-loop join of two children on
 *        an ON condition, per plan_->kind.
 *
 * Always has exactly two child executors (mirroring JoinPlanNode always
 * having exactly two children), `left_` (children[0]) and `right_`
 * (children[1]).
 *
 * ## Nested-loop algorithm
 *
 * For every row `left_` produces, in order, EVERY row `right_` produces
 * (from the start) is tried in turn: the two rows' values are concatenated
 * into one combined Tuple (per plan_->output_schema, which is exactly
 * left_'s output_schema columns followed by right_'s - see JoinPlanNode's
 * docs), `plan_->on_condition` is evaluated against it via an
 * ExprEvaluator bound to (combined_tuple, plan_->output_schema), and the
 * combined row is returned by next() iff it evaluates to true -
 * `current_left_matched_` is set true the first time this happens for the
 * current left row. Once `right_` is exhausted for the current left row:
 * if `plan_->kind == JoinKind::LeftOuter` and `current_left_matched_` is
 * STILL false (no right row ever matched this left row), one final
 * combined row is returned for it - current_left_'s real values followed
 * by a default-constructed NULL `Value` for every column `right_`
 * contributes (see JoinPlanNode's "LEFT OUTER unmatched rows" docs) -
 * before moving on. Either way, `right_->init()` is then called AGAIN to
 * restart it from the beginning, `current_left_matched_` is reset to
 * false, and the next left row is pulled from `left_`. Once `left_`
 * itself is exhausted, next() returns false permanently.
 *
 * WHY calling right_->init() more than once is safe despite Executor's
 * general "init() exactly once" contract (see executor.hpp): that
 * contract describes what an EXTERNAL caller does to an executor it
 * drives directly. JoinExecutor's repeated re-initialization of its OWN
 * right_ child is an internal implementation detail of the nested-loop
 * algorithm, not a violation from any external caller's point of view
 * (JoinExecutor itself is still init()'d exactly once by whatever drives
 * IT). This relies on every executor type that can appear as a JOIN's
 * right side tolerating a second, later init() call as a full reset -
 * true for SeqScanExecutor (the only executor type that ever appears on
 * the right side of a JoinPlanNode - a 3+ table chain's intermediate
 * JoinExecutor results are always the LEFT side, never the right, in
 * this engine's left-deep join trees), whose init() unconditionally
 * re-opens a fresh TableHeap and repositions its iterator at the
 * beginning, with no other accumulated state to corrupt.
 *
 * WHY nested-loop, not hash join or sort-merge join: this is the only
 * join algorithm this engine implements - see JoinPlanNode's own docs for
 * the same point made at the plan level.
 */
class JoinExecutor : public Executor {
public:
    /**
     * @brief Constructs a JoinExecutor.
     *
     * @param ctx   Shared executor dependencies (Catalog, BufferPoolManager).
     *        Not owned; must outlive this executor.
     * @param plan  The JoinPlanNode carrying the join kind and ON
     *        condition. Not owned; must outlive this executor.
     * @param left  The left/outer child executor. Ownership is
     *        transferred to this JoinExecutor.
     * @param right The right/inner child executor, re-initialized once
     *        per left row (see class docs). Ownership is transferred to
     *        this JoinExecutor.
     */
    JoinExecutor(ExecutorContext* ctx, const JoinPlanNode* plan,
                 std::unique_ptr<Executor> left, std::unique_ptr<Executor> right);

    /**
     * @brief Initializes both children, pulling the first left row (if
     *        any) and positioning right_ at its own first row.
     *
     * @throws ExecutionError if either child's init() throws.
     */
    void init() override;

    /**
     * @brief Produces the next combined row, per the class docs'
     *        nested-loop algorithm (matching plan_->on_condition rows,
     *        plus - for plan_->kind == JoinKind::LeftOuter - one
     *        NULL-filled row per left row that matched nothing).
     *
     * @param tuple Out-parameter populated with the next row. Must not be
     *        nullptr.
     *
     * @return true if *tuple was populated; false once left_ is fully
     *         exhausted with no further rows to produce.
     *
     * @throws ExecutionError if evaluating plan_->on_condition against any
     *         combined row throws (e.g. a referenced column does not
     *         resolve - see ExprEvaluator::evaluate_column_ref()'s docs).
     */
    bool next(Tuple* tuple) override;

    /**
     * @brief Returns the schema of the combined rows this join produces.
     *
     * @return plan_->output_schema - left_'s output_schema columns
     *         followed by right_'s.
     */
    const Schema& output_schema() const override;

private:
    /** Shared executor dependencies. Not owned. */
    ExecutorContext* ctx_;

    /** The plan node carrying the join kind and ON condition. Not owned. */
    const JoinPlanNode* plan_;

    /** The left/outer child executor. Owned. */
    std::unique_ptr<Executor> left_;

    /** The right/inner child executor, re-initialized once per left row. Owned. */
    std::unique_ptr<Executor> right_;

    /** The current left row, valid iff has_current_left_. */
    Tuple current_left_;

    /** True iff current_left_ holds a row not yet fully matched against every right_ row. */
    bool has_current_left_ = false;

    /** True iff current_left_ has already matched at least one right_ row under plan_->on_condition - used only when plan_->kind == JoinKind::LeftOuter, to decide whether to emit a NULL-filled fallback row once right_ is exhausted. Reset to false each time a new left row is pulled. */
    bool current_left_matched_ = false;
};

}  // namespace minidb
