#include "executor/seq_scan_executor.hpp"

#include "executor/execution_error.hpp"
#include "executor/expr_evaluator.hpp"

namespace minidb {

SeqScanExecutor::SeqScanExecutor(ExecutorContext* ctx, const SeqScanPlanNode* plan) : ctx_(ctx), plan_(plan) {}

void SeqScanExecutor::init() {
    TableInfo* info = ctx_->catalog->get_table(plan_->table_name);
    if (info == nullptr) {
        throw ExecutionError("table '" + plan_->table_name + "' does not exist");
    }
    table_heap_ = std::make_unique<TableHeap>(ctx_->bpm, info->first_page_id);
    // iter_ is std::optional because TableHeap::Iterator has no default
    // constructor — it can only be assigned a real value once table_heap_
    // exists, which happens here in init() rather than in the constructor.
    iter_ = table_heap_->begin();
}

bool SeqScanExecutor::next(Tuple* tuple) {
    while (iter_.has_value() && !iter_->is_end()) {
        Tuple candidate = **iter_;
        RID rid = iter_->get_rid();
        ++(*iter_);

        // WHY: under strict 2PL every row this statement reads must be locked
        // for the duration of the surrounding transaction, regardless of
        // whether the predicate below ends up rejecting it - see
        // TransactionManager::commit()'s release-all-at-once policy in
        // concurrency/transaction_manager.hpp.
        if (ctx_->txn != nullptr) {
            ctx_->lock_manager->lock_shared(ctx_->txn, rid);
        }

        if (plan_->predicate == nullptr) {
            *tuple = candidate;
            return true;
        }

        ExprEvaluator eval(&candidate, &plan_->output_schema);
        Value result = eval.evaluate(*plan_->predicate);

        // Defensively check get_type_id() == BOOLEAN rather than assuming
        // it: a malformed predicate (e.g. a bare column reference of a
        // non-boolean type used as a WHERE clause) would otherwise crash on
        // get_boolean()'s internal type assertion instead of being treated
        // as "row does not match".
        if (result.get_type_id() == TypeId::BOOLEAN && result.get_boolean()) {
            *tuple = candidate;
            return true;
        }
    }
    return false;
}

const Schema& SeqScanExecutor::output_schema() const {
    return plan_->output_schema;
}

}  // namespace minidb
