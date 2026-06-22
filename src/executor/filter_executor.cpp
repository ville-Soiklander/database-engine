#include "executor/filter_executor.hpp"

#include "executor/expr_evaluator.hpp"

namespace minidb {

FilterExecutor::FilterExecutor(ExecutorContext* ctx, const FilterPlanNode* plan, std::unique_ptr<Executor> child)
    : ctx_(ctx), plan_(plan), child_(std::move(child)) {}

void FilterExecutor::init() {
    child_->init();
}

bool FilterExecutor::next(Tuple* tuple) {
    Tuple candidate;
    while (child_->next(&candidate)) {
        ExprEvaluator eval(&candidate, &child_->output_schema());
        Value result = eval.evaluate(*plan_->predicate);

        // Defensively check get_type_id() == BOOLEAN rather than assuming
        // it: a malformed predicate evaluating to a non-boolean Value is
        // treated as "row does not match" instead of crashing inside
        // get_boolean()'s internal type assertion.
        if (result.get_type_id() == TypeId::BOOLEAN && result.get_boolean()) {
            *tuple = candidate;
            return true;
        }
    }
    return false;
}

const Schema& FilterExecutor::output_schema() const {
    return plan_->output_schema;
}

}  // namespace minidb
