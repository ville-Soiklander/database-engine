#include "executor/aggregate_executor.hpp"

#include <utility>
#include <vector>

#include "executor/execution_error.hpp"
#include "executor/expr_evaluator.hpp"

namespace minidb {

namespace {

/**
 * @brief Widens a numeric Value (INTEGER/BIGINT/FLOAT/DOUBLE) to a double
 *        for SUM/AVG accumulation.
 *
 * WHY only these four types: the Planner already gated SUM/AVG's argument
 * to one of these four TypeIds when building the AggregatePlanNode (see
 * Planner::plan_select_aggregate()'s docs), so reaching any other type here
 * should never happen in practice - this is a defensive fallback, not a
 * reachable path for a query that passed planning.
 *
 * @param v The value to widen.
 *
 * @return The value's data as a double.
 *
 * @throws ExecutionError if v's type is not one of the four numeric types.
 */
double to_double(const Value& v) {
    switch (v.get_type_id()) {
        case TypeId::INTEGER: return static_cast<double>(v.get_integer());
        case TypeId::BIGINT:  return static_cast<double>(v.get_bigint());
        case TypeId::FLOAT:   return static_cast<double>(v.get_float());
        case TypeId::DOUBLE:  return v.get_double();
        default:
            throw ExecutionError("SUM/AVG argument is not a numeric value (INTEGER/BIGINT/FLOAT/DOUBLE)");
    }
}

/**
 * @brief Returns true iff @p candidate is already present in @p seen
 *        (compared via compare_values()), and appends it to @p seen if not.
 *
 * WHY a linear scan: schemas/result sets in this engine are small, so a
 * full hash/sort-based distinct set would be unnecessary complexity for the
 * scale this engine targets - mirrors the linear-scan style already used
 * elsewhere in this codebase (e.g. ExprEvaluator::evaluate_column_ref()).
 *
 * @param seen The per-spec list of distinct values observed so far.
 * @param candidate The newly evaluated value to check/insert.
 *
 * @return true if @p candidate was already in @p seen (caller should skip
 *         accumulating it again); false if it was newly inserted.
 */
bool already_seen_or_insert(std::vector<Value>& seen, const Value& candidate) {
    for (const Value& v : seen) {
        if (compare_values(candidate, v) == 0) {
            return true;
        }
    }
    seen.push_back(candidate);
    return false;
}

}  // namespace

// ===========================================================================
// AggregateAccumulator
// ===========================================================================

AggregateAccumulator::AggregateAccumulator(const AggregateSpec* spec, TypeId output_type)
    : spec_(spec), output_type_(output_type) {}

void AggregateAccumulator::consume(const Tuple& row, const Schema& schema) {
    if (spec_->is_count_star) {
        // COUNT(*) counts every row unconditionally - no expression to
        // evaluate at all.
        ++count_;
        return;
    }

    ExprEvaluator evaluator(&row, &schema);
    // This engine has no NULL representation for stored data (see
    // Value::is_null()'s docs: it is a transient, never-persisted
    // sentinel), so every successfully evaluated argument always counts -
    // there is no "skip NULL" branch to handle here.
    Value v = evaluator.evaluate(*spec_->argument);

    switch (spec_->func) {
        case AggregateFunc::Count:
            if (spec_->distinct && already_seen_or_insert(seen_, v)) {
                break;
            }
            ++count_;
            break;
        case AggregateFunc::Sum:
            if (spec_->distinct && already_seen_or_insert(seen_, v)) {
                break;
            }
            sum_ += to_double(v);
            break;
        case AggregateFunc::Avg:
            if (spec_->distinct && already_seen_or_insert(seen_, v)) {
                break;
            }
            sum_ += to_double(v);
            ++count_;
            break;
        case AggregateFunc::Min:
            // DISTINCT has no effect on Min/Max - a duplicate value cannot
            // change which value is smallest/largest, so `seen_` is never
            // consulted for these two funcs even if `distinct` happens to
            // be true.
            if (!has_extreme_ || compare_values(v, extreme_) < 0) {
                extreme_ = v;
                has_extreme_ = true;
            }
            break;
        case AggregateFunc::Max:
            if (!has_extreme_ || compare_values(v, extreme_) > 0) {
                extreme_ = v;
                has_extreme_ = true;
            }
            break;
    }
}

Value AggregateAccumulator::finalize() const {
    switch (spec_->func) {
        case AggregateFunc::Count:
            // Count has a well-defined identity element (0) and emits it
            // for an empty result set - a deliberate engine-specific
            // convention in place of standard SQL's "return NULL", since
            // this engine has no NULL representation for stored data.
            return Value(static_cast<int64_t>(count_), TypeId::BIGINT);
        case AggregateFunc::Sum:
            // Sum also has a well-defined identity element (0): if zero
            // rows contributed, sum_ is naturally still 0.0, which
            // correctly yields integer 0 for a BIGINT output column.
            if (output_type_ == TypeId::BIGINT) {
                return Value(static_cast<int64_t>(sum_), TypeId::BIGINT);
            }
            return Value(sum_);
        case AggregateFunc::Avg:
            // Avg has no identity element - fabricating a value (e.g. 0)
            // would silently look like a real result rather than
            // communicating "there was nothing to aggregate".
            if (count_ == 0) {
                throw ExecutionError("AVG of zero rows");
            }
            return Value(sum_ / static_cast<double>(count_));
        case AggregateFunc::Min:
            if (!has_extreme_) {
                throw ExecutionError("MIN of zero rows");
            }
            return extreme_;
        case AggregateFunc::Max:
            if (!has_extreme_) {
                throw ExecutionError("MAX of zero rows");
            }
            return extreme_;
    }
    // Unreachable as long as AggregateFunc's enumerator list (ast.hpp) stays
    // in sync with the cases above; kept to silence -Wreturn-type.
    throw ExecutionError("internal error: unknown AggregateFunc in AggregateAccumulator::finalize");
}

// ===========================================================================
// AggregateExecutor
// ===========================================================================

AggregateExecutor::AggregateExecutor(ExecutorContext* ctx, const AggregatePlanNode* plan,
                                      std::unique_ptr<Executor> child)
    : ctx_(ctx), plan_(plan), child_(std::move(child)) {}

void AggregateExecutor::init() {
    child_->init();

    const std::vector<AggregateSpec>& specs = plan_->aggregates;

    // One AggregateAccumulator per spec, reading each one's output type
    // from plan_->output_schema at the matching index - never re-derived.
    std::vector<std::unique_ptr<AggregateAccumulator>> accumulators;
    accumulators.reserve(specs.size());
    for (size_t i = 0; i < specs.size(); ++i) {
        const TypeId output_type = plan_->output_schema.get_column(static_cast<uint32_t>(i)).type;
        accumulators.push_back(std::make_unique<AggregateAccumulator>(&specs[i], output_type));
    }

    const Schema& child_schema = child_->output_schema();
    Tuple row;
    while (child_->next(&row)) {
        for (auto& acc : accumulators) {
            acc->consume(row, child_schema);
        }
    }

    // Finalize each spec's accumulator into one Value, matching
    // output_schema()'s column types EXACTLY - the Planner already decided
    // each output column's type when building the plan, so this executor
    // never re-derives it from scratch.
    std::vector<Value> results;
    results.reserve(specs.size());
    for (auto& acc : accumulators) {
        results.push_back(acc->finalize());
    }

    result_ = Tuple(results, &plan_->output_schema);
    has_emitted_ = false;
}

bool AggregateExecutor::next(Tuple* tuple) {
    if (!has_emitted_) {
        *tuple = result_;
        has_emitted_ = true;
        return true;
    }
    return false;
}

const Schema& AggregateExecutor::output_schema() const {
    return plan_->output_schema;
}

}  // namespace minidb
