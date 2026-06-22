#pragma once
#include <cstddef>
#include <vector>
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"
#include "storage/table_heap.hpp"

namespace minidb {

/**
 * @brief Executes an IndexScanPlanNode: a B+Tree index lookup satisfying
 *        an equality predicate.
 *
 * Leaf executor — has no child executor, mirroring IndexScanPlanNode
 * being a leaf in the PlanNode tree. Produced only when the Optimizer's
 * choose_index_scan rule replaced a SeqScanPlanNode with this node, so
 * plan_->key_predicate is guaranteed to be a `column = literal`
 * BinaryExpr at this point.
 *
 * WHY only equality lookups on INTEGER/BIGINT columns are supported: the
 * Phase 1 B+Tree's key type is hardcoded to int64_t (see
 * catalog.hpp's IndexInfo::index), so this executor can only look up
 * keys that are exactly representable as an int64_t. A literal that does
 * not convert cleanly to int64_t (e.g. a VARCHAR or FLOAT literal) causes
 * init() to throw ExecutionError.
 */
class IndexScanExecutor : public Executor {
public:
    /**
     * @brief Constructs an IndexScanExecutor.
     *
     * @param ctx  Shared executor dependencies (Catalog, BufferPoolManager).
     *        Not owned; must outlive this executor.
     * @param plan The IndexScanPlanNode describing the table, index, and
     *        equality predicate to satisfy. Not owned; must outlive this
     *        executor.
     */
    IndexScanExecutor(ExecutorContext* ctx, const IndexScanPlanNode* plan);

    /**
     * @brief Performs the index lookup and buffers the resulting RIDs.
     *
     * Extracts the literal operand from plan_->key_predicate (the
     * `column = literal` equality expression guaranteed by the
     * Optimizer), converts it to int64_t, looks up
     * ctx_->catalog->get_index(plan_->index_name), and calls its
     * IndexInfo::index->get_value(key, &matching_rids_) to collect every
     * RID matching the key. Also opens the target TableHeap so next()
     * can fetch each matching row's data.
     *
     * @throws ExecutionError if the literal operand cannot be converted
     *         to int64_t (i.e. is not an INTEGER/BIGINT-compatible
     *         value), or if plan_->index_name does not resolve to an
     *         existing index.
     */
    void init() override;

    /**
     * @brief Produces the next row identified by matching_rids_.
     *
     * Walks matching_rids_ in order starting at cursor_, fetching each
     * RID's tuple via table_heap_->get_tuple(). RIDs that no longer
     * resolve to a live tuple (e.g. concurrently deleted) are skipped.
     *
     * @param tuple Out-parameter populated with the next matching row.
     *        Must not be nullptr.
     *
     * @return true if *tuple was populated; false once matching_rids_ is
     *         exhausted.
     */
    bool next(Tuple* tuple) override;

    /**
     * @brief Returns the schema of the rows this index scan produces.
     *
     * @return plan_->output_schema (the table's full schema).
     */
    const Schema& output_schema() const override;

private:
    /** Shared executor dependencies. Not owned. */
    ExecutorContext* ctx_;

    /** The plan node describing the table, index, and key predicate. Not owned. */
    const IndexScanPlanNode* plan_;

    /** Owns the TableHeap opened in init() for fetching matched rows. */
    std::unique_ptr<TableHeap> table_heap_;

    /** RIDs returned by the index lookup performed in init(). */
    std::vector<RID> matching_rids_;

    /** Index into matching_rids_ of the next RID to fetch in next(). */
    std::size_t cursor_ = 0;
};

}  // namespace minidb
