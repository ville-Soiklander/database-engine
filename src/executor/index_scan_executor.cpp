#include "executor/index_scan_executor.hpp"

#include "executor/execution_error.hpp"
#include "parser/ast.hpp"

namespace minidb {

namespace {

/**
 * @brief Converts a literal Value to the int64_t key type required by the
 *        Phase 1 B+Tree index.
 *
 * WHY only INTEGER/BIGINT are accepted: the Phase 1 B+Tree's key type is
 * hardcoded to int64_t (see catalog.hpp's IndexInfo::index), so only values
 * that are exactly representable as an int64_t can ever be looked up.
 *
 * @param v The literal value to convert.
 *
 * @return The value as an int64_t.
 *
 * @throws ExecutionError if v's type is not INTEGER or BIGINT.
 */
int64_t value_to_index_key(const Value& v) {
    switch (v.get_type_id()) {
        case TypeId::INTEGER: return static_cast<int64_t>(v.get_integer());
        case TypeId::BIGINT:  return v.get_bigint();
        default:
            throw ExecutionError("index keys must be an INTEGER or BIGINT column (Phase 1 B+Tree limitation)");
    }
}

}  // namespace

IndexScanExecutor::IndexScanExecutor(ExecutorContext* ctx, const IndexScanPlanNode* plan) : ctx_(ctx), plan_(plan) {}

void IndexScanExecutor::init() {
    // The Optimizer's choose_index_scan rule guarantees key_predicate is a
    // `column = literal` equality BinaryExpr — see index_scan_executor.hpp's
    // class-level documentation. Determine which side holds the literal so
    // this works regardless of whether the SQL was written `col = 5` or
    // `5 = col`.
    const auto* bin = static_cast<const BinaryExpr*>(plan_->key_predicate.get());
    const Expr* literal_side = (bin->left->kind() == ExprKind::Literal) ? bin->left.get() : bin->right.get();

    const int64_t key = value_to_index_key(static_cast<const LiteralExpr*>(literal_side)->value);

    IndexInfo* idx = ctx_->catalog->get_index(plan_->index_name);
    if (idx == nullptr) {
        throw ExecutionError("index '" + plan_->index_name + "' does not exist");
    }
    idx->index->get_value(key, &matching_rids_);

    TableInfo* info = ctx_->catalog->get_table(plan_->table_name);
    if (info == nullptr) {
        throw ExecutionError("table '" + plan_->table_name + "' does not exist");
    }
    table_heap_ = std::make_unique<TableHeap>(ctx_->bpm, info->first_page_id);
}

bool IndexScanExecutor::next(Tuple* tuple) {
    while (cursor_ < matching_rids_.size()) {
        RID rid = matching_rids_[cursor_++];
        // A matched RID's row may have been deleted since the index entry
        // was written (no concurrent index/heap update happens in this
        // phase, but defending against it costs nothing and matches the
        // documented "skip silently" contract).
        if (table_heap_->get_tuple(rid, tuple)) {
            // WHY: under strict 2PL every row this statement reads must be
            // locked for the duration of the surrounding transaction - see
            // TransactionManager::commit()'s release-all-at-once policy in
            // concurrency/transaction_manager.hpp. Only rows that still
            // exist (get_tuple returned true) are locked.
            if (ctx_->txn != nullptr) {
                ctx_->lock_manager->lock_shared(ctx_->txn, rid);
            }
            return true;
        }
    }
    return false;
}

const Schema& IndexScanExecutor::output_schema() const {
    return plan_->output_schema;
}

}  // namespace minidb
