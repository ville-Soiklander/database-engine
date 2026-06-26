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

        // is_true() uniformly treats FALSE, UNKNOWN (a NULL boolean - see
        // its docs in expr_evaluator.hpp), and any non-boolean type as
        // "row does not match", so a malformed or three-valued predicate
        // result never crashes inside get_boolean()'s internal assertion.
        if (is_true(result)) {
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
