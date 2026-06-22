#include "executor/limit_executor.hpp"

#include <cstdint>

namespace minidb {

LimitExecutor::LimitExecutor(ExecutorContext* ctx, const LimitPlanNode* plan, std::unique_ptr<Executor> child)
    : ctx_(ctx), plan_(plan), child_(std::move(child)) {}

void LimitExecutor::init() {
    child_->init();
    skipped_ = 0;
    produced_ = 0;
}

bool LimitExecutor::next(Tuple* tuple) {
    Tuple t;

    // Discard offset rows. WHY this loop is safe to call on every next():
    // once skipped_ reaches plan_->offset, the loop condition is
    // permanently false, so the offset-skipping work only ever happens
    // once total across this executor's lifetime, not per next() call.
    while (plan_->offset != -1 && skipped_ < plan_->offset) {
        if (!child_->next(&t)) {
            return false;
        }
        ++skipped_;
    }

    if (plan_->limit != -1 && produced_ >= plan_->limit) {
        return false;
    }

    if (!child_->next(&t)) {
        return false;
    }

    ++produced_;
    *tuple = t;
    return true;
}

const Schema& LimitExecutor::output_schema() const {
    return plan_->output_schema;
}

}  // namespace minidb
