#include "executor/join_executor.hpp"

#include <vector>

#include "executor/execution_error.hpp"
#include "executor/expr_evaluator.hpp"

namespace minidb {

JoinExecutor::JoinExecutor(ExecutorContext* ctx, const JoinPlanNode* plan, std::unique_ptr<Executor> left,
                            std::unique_ptr<Executor> right)
    : ctx_(ctx), plan_(plan), left_(std::move(left)), right_(std::move(right)) {}

void JoinExecutor::init() {
    left_->init();
    right_->init();
    has_current_left_ = left_->next(&current_left_);
}

bool JoinExecutor::next(Tuple* tuple) {
    // Nested-loop algorithm (see this class's docs in join_executor.hpp):
    // for the current left row, pull right rows one at a time; once right_
    // is exhausted, emit a LEFT OUTER fallback row if nothing matched, then
    // restart right_ via init() and pull the next left row.
    while (has_current_left_) {
        const Schema& left_schema = left_->output_schema();
        const Schema& right_schema = right_->output_schema();

        Tuple right_tuple;
        while (right_->next(&right_tuple)) {
            // Build the combined row's values by concatenating the left
            // row's columns followed by the right row's, exactly mirroring
            // plan_->output_schema's own column order (see JoinPlanNode's
            // "Column aliasing" docs) - the same "read every child column,
            // build a Value vector, wrap in a Tuple against the target
            // schema" pattern ProjectionExecutor/GroupAggregateExecutor
            // already use elsewhere in this codebase.
            std::vector<Value> combined_values;
            combined_values.reserve(left_schema.get_column_count() + right_schema.get_column_count());
            for (uint32_t i = 0; i < left_schema.get_column_count(); ++i) {
                combined_values.push_back(current_left_.get_value(&left_schema, i));
            }
            for (uint32_t i = 0; i < right_schema.get_column_count(); ++i) {
                combined_values.push_back(right_tuple.get_value(&right_schema, i));
            }

            Tuple combined(combined_values, &plan_->output_schema);

            ExprEvaluator eval(&combined, &plan_->output_schema);
            Value result = eval.evaluate(*plan_->on_condition);

            // is_true() uniformly treats FALSE and UNKNOWN (a NULL boolean -
            // see its docs in expr_evaluator.hpp) as "not matched", which is
            // what lets a second join's ON condition reference a column
            // that a prior LEFT OUTER join already NULL-filled without
            // throwing (Phase 4c-2b) - that row simply falls through to the
            // LEFT OUTER fallback below, exactly like a FALSE match would.
            if (is_true(result)) {
                current_left_matched_ = true;
                *tuple = combined;
                return true;
            }
        }

        // right_ is exhausted for the current left row. If this is a LEFT
        // OUTER join and nothing ever matched this left row, emit exactly
        // one fallback row - the left row's real values followed by a
        // default-constructed (transient NULL) Value for every right-side
        // column - before moving on (see JoinPlanNode's "LEFT OUTER
        // unmatched rows" docs). The has_current_left_/right_->init() reset
        // below ensures this fallback is produced only once per unmatched
        // left row: by the time next() is called again, right_ has been
        // restarted and the left row has already advanced.
        const bool emit_fallback = plan_->kind == JoinKind::LeftOuter && !current_left_matched_;
        if (emit_fallback) {
            std::vector<Value> combined_values;
            combined_values.reserve(left_schema.get_column_count() + right_schema.get_column_count());
            for (uint32_t i = 0; i < left_schema.get_column_count(); ++i) {
                combined_values.push_back(current_left_.get_value(&left_schema, i));
            }
            for (uint32_t i = 0; i < right_schema.get_column_count(); ++i) {
                combined_values.push_back(Value());
            }
            *tuple = Tuple(combined_values, &plan_->output_schema);
        }

        // Restart right_ from the beginning and pull the next left row. See
        // this class's docs in join_executor.hpp for why calling
        // right_->init() again here is safe despite Executor's general
        // "init() exactly once" contract.
        right_->init();
        current_left_matched_ = false;
        has_current_left_ = left_->next(&current_left_);

        if (emit_fallback) {
            return true;
        }
    }
    return false;
}

const Schema& JoinExecutor::output_schema() const {
    return plan_->output_schema;
}

}  // namespace minidb
