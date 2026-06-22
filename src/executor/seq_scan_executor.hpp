#pragma once
#include <optional>
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"
#include "storage/table_heap.hpp"

namespace minidb {

/**
 * @brief Executes a SeqScanPlanNode: a sequential scan over every tuple
 *        of a table.
 *
 * Leaf executor — has no child executor, mirroring SeqScanPlanNode being
 * a leaf in the PlanNode tree. If the plan carries a pushed-down
 * predicate (set by the Optimizer's push_down_predicates rule), only
 * tuples satisfying it are produced; rows that fail the predicate are
 * silently skipped rather than returned.
 */
class SeqScanExecutor : public Executor {
public:
    /**
     * @brief Constructs a SeqScanExecutor.
     *
     * @param ctx  Shared executor dependencies (Catalog, BufferPoolManager).
     *        Not owned; must outlive this executor.
     * @param plan The SeqScanPlanNode describing which table to scan and
     *        (optionally) which predicate to apply. Not owned; must
     *        outlive this executor.
     */
    SeqScanExecutor(ExecutorContext* ctx, const SeqScanPlanNode* plan);

    /**
     * @brief Opens the target table and positions the internal iterator
     *        at the first tuple.
     *
     * Looks up plan_->table_name in ctx_->catalog, constructs table_heap_
     * from the resulting TableInfo::first_page_id and ctx_->bpm, and sets
     * iter_ to table_heap_->begin(). Must be called exactly once before
     * next().
     */
    void init() override;

    /**
     * @brief Advances iter_ until a tuple matching plan_->predicate is
     *        found, or the heap is exhausted.
     *
     * If plan_->predicate is null, every tuple produced by the heap
     * iterator matches. Otherwise each candidate tuple is evaluated via
     * an ExprEvaluator bound to (tuple, plan_->output_schema), and only
     * tuples for which the predicate evaluates to a true boolean Value
     * are returned.
     *
     * @param tuple Out-parameter populated with the next matching row.
     *        Must not be nullptr.
     *
     * @return true if *tuple was populated; false once the heap is
     *         exhausted with no further matching rows.
     */
    bool next(Tuple* tuple) override;

    /**
     * @brief Returns the schema of the rows this scan produces.
     *
     * @return plan_->output_schema (the table's full schema).
     */
    const Schema& output_schema() const override;

private:
    /** Shared executor dependencies. Not owned. */
    ExecutorContext* ctx_;

    /** The plan node describing the table and optional predicate. Not owned. */
    const SeqScanPlanNode* plan_;

    /** Owns the TableHeap opened in init() for the scanned table. */
    std::unique_ptr<TableHeap> table_heap_;

    /**
     * @brief The current scan position, or std::nullopt before init() runs.
     *
     * std::optional is used because TableHeap::Iterator has no default
     * constructor; this member can only be assigned a real value once
     * table_heap_ exists (in init()).
     */
    std::optional<TableHeap::Iterator> iter_;
};

}  // namespace minidb
