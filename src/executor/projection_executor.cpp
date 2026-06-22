#include "executor/projection_executor.hpp"

#include <cstdint>
#include <vector>

#include "executor/execution_error.hpp"

namespace minidb {

ProjectionExecutor::ProjectionExecutor(ExecutorContext* ctx, const ProjectionPlanNode* plan,
                                        std::unique_ptr<Executor> child)
    : ctx_(ctx), plan_(plan), child_(std::move(child)) {}

void ProjectionExecutor::init() {
    child_->init();
}

bool ProjectionExecutor::next(Tuple* tuple) {
    Tuple child_tuple;
    if (!child_->next(&child_tuple)) {
        return false;
    }

    const Schema& child_schema = child_->output_schema();
    std::vector<Value> values;
    values.reserve(plan_->column_names.size());

    for (const std::string& name : plan_->column_names) {
        // Linear-scan the child schema for the matching column index. The
        // Planner already validated that every projected column exists in
        // the child's schema, so this scan should always find a match; we
        // still guard against the "not found" case defensively below.
        uint32_t idx = 0;
        bool found = false;
        for (uint32_t i = 0; i < child_schema.get_column_count(); ++i) {
            if (child_schema.get_column(i).name == name) {
                idx = i;
                found = true;
                break;
            }
        }
        if (!found) {
            throw ExecutionError("column '" + name + "' not found in child schema");
        }
        values.push_back(child_tuple.get_value(&child_schema, idx));
    }

    *tuple = Tuple(values, &plan_->output_schema);
    return true;
}

const Schema& ProjectionExecutor::output_schema() const {
    return plan_->output_schema;
}

}  // namespace minidb
