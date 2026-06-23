#include "executor/drop_index_executor.hpp"

namespace minidb {

DropIndexExecutor::DropIndexExecutor(ExecutorContext* ctx, const DropIndexPlanNode* plan)
    : ctx_(ctx), plan_(plan) {}

void DropIndexExecutor::init() {
    done_ = false;
}

bool DropIndexExecutor::next(Tuple* /*tuple*/) {
    if (done_) {
        return false;
    }
    done_ = true;

    // Catalog::drop_index is documented as a silent no-op for a
    // non-existent index, and the Planner deliberately does not validate
    // index existence beforehand (see Planner::plan_drop_index), so no
    // error handling is needed here.
    ctx_->catalog->drop_index(plan_->index_name);
    return false;
}

const Schema& DropIndexExecutor::output_schema() const {
    return empty_schema_;
}

}  // namespace minidb
