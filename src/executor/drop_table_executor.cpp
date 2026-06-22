#include "executor/drop_table_executor.hpp"

namespace minidb {

DropTableExecutor::DropTableExecutor(ExecutorContext* ctx, const DropTablePlanNode* plan)
    : ctx_(ctx), plan_(plan) {}

void DropTableExecutor::init() {
    done_ = false;
}

bool DropTableExecutor::next(Tuple* /*tuple*/) {
    if (done_) {
        return false;
    }
    done_ = true;

    // Catalog::drop_table is documented as a silent no-op for a
    // non-existent table, and the Planner already validated the table's
    // existence earlier in the pipeline, so no error handling is needed here.
    ctx_->catalog->drop_table(plan_->table_name);
    return false;
}

const Schema& DropTableExecutor::output_schema() const {
    return empty_schema_;
}

}  // namespace minidb
