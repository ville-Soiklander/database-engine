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
 * @brief Per-spec running accumulator state, one instance per AggregateSpec.
 *
 * Kept as a single local struct (rather than several parallel vectors) so
 * each spec's running state travels together through the accumulation loop
 * in AggregateExecutor::init().
 */
struct Accumulator {
    /** @brief Running row/value count. Used directly by Count; also doubles as AVG's per-spec divisor. */
    int64_t count = 0;

    /** @brief Running sum for Sum/Avg, widened to double regardless of the eventual output type. */
    double sum = 0.0;

    /** @brief Smallest/largest Value seen so far for Min/Max. */
    Value extreme;

    /** @brief True once `extreme` holds a real value (Min/Max saw at least one row). */
    bool has_extreme = false;

    /**
     * @brief Distinct-value tracker for Count/Sum/Avg when `distinct` is
     *        true. Never consulted for Min/Max (DISTINCT has no effect on
     *        which value is smallest/largest).
     */
    std::vector<Value> seen;
};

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

AggregateExecutor::AggregateExecutor(ExecutorContext* ctx, const AggregatePlanNode* plan,
                                      std::unique_ptr<Executor> child)
    : ctx_(ctx), plan_(plan), child_(std::move(child)) {}

void AggregateExecutor::init() {
    child_->init();

    const std::vector<AggregateSpec>& specs = plan_->aggregates;
    std::vector<Accumulator> accs(specs.size());

    const Schema& child_schema = child_->output_schema();
    Tuple row;
    while (child_->next(&row)) {
        ExprEvaluator evaluator(&row, &child_schema);

        for (size_t i = 0; i < specs.size(); ++i) {
            const AggregateSpec& spec = specs[i];
            Accumulator& acc = accs[i];

            if (spec.is_count_star) {
                // COUNT(*) counts every child row unconditionally - no
                // expression to evaluate at all.
                ++acc.count;
                continue;
            }

            // This engine has no NULL representation for stored data (see
            // Value::is_null()'s docs: it is a transient, never-persisted
            // sentinel), so every successfully evaluated argument always
            // counts - there is no "skip NULL" branch to handle here.
            Value v = evaluator.evaluate(*spec.argument);

            switch (spec.func) {
                case AggregateFunc::Count:
                    if (spec.distinct) {
                        if (already_seen_or_insert(acc.seen, v)) {
                            break;
                        }
                    }
                    ++acc.count;
                    break;
                case AggregateFunc::Sum:
                    if (spec.distinct) {
                        if (already_seen_or_insert(acc.seen, v)) {
                            break;
                        }
                    }
                    acc.sum += to_double(v);
                    break;
                case AggregateFunc::Avg:
                    if (spec.distinct) {
                        if (already_seen_or_insert(acc.seen, v)) {
                            break;
                        }
                    }
                    acc.sum += to_double(v);
                    ++acc.count;
                    break;
                case AggregateFunc::Min:
                    // DISTINCT has no effect on Min/Max - a duplicate value
                    // cannot change which value is smallest/largest, so
                    // `seen` is never consulted for these two funcs even if
                    // `distinct` happens to be true.
                    if (!acc.has_extreme || compare_values(v, acc.extreme) < 0) {
                        acc.extreme = v;
                        acc.has_extreme = true;
                    }
                    break;
                case AggregateFunc::Max:
                    if (!acc.has_extreme || compare_values(v, acc.extreme) > 0) {
                        acc.extreme = v;
                        acc.has_extreme = true;
                    }
                    break;
            }
        }
    }

    // Finalize each spec's accumulator into one Value, matching
    // output_schema()'s column types EXACTLY - the Planner already decided
    // each output column's type when building the plan, so this executor
    // never re-derives it from scratch.
    std::vector<Value> results;
    results.reserve(specs.size());

    for (size_t i = 0; i < specs.size(); ++i) {
        const AggregateSpec& spec = specs[i];
        const Accumulator& acc = accs[i];
        const TypeId output_type = plan_->output_schema.get_column(static_cast<uint32_t>(i)).type;

        switch (spec.func) {
            case AggregateFunc::Count:
                // Count has a well-defined identity element (0) and emits
                // it for an empty result set - a deliberate engine-specific
                // convention in place of standard SQL's "return NULL",
                // since this engine has no NULL representation for stored
                // data.
                results.push_back(Value(static_cast<int64_t>(acc.count), TypeId::BIGINT));
                break;
            case AggregateFunc::Sum:
                // Sum also has a well-defined identity element (0): if zero
                // rows contributed, acc.sum is naturally still 0.0, which
                // correctly yields integer 0 for a BIGINT output column.
                if (output_type == TypeId::BIGINT) {
                    results.push_back(Value(static_cast<int64_t>(acc.sum), TypeId::BIGINT));
                } else {
                    results.push_back(Value(acc.sum));
                }
                break;
            case AggregateFunc::Avg:
                // Avg has no identity element - fabricating a value (e.g.
                // 0) would silently look like a real result rather than
                // communicating "there was nothing to aggregate".
                if (acc.count == 0) {
                    throw ExecutionError("AVG of zero rows");
                }
                results.push_back(Value(acc.sum / static_cast<double>(acc.count)));
                break;
            case AggregateFunc::Min:
                if (!acc.has_extreme) {
                    throw ExecutionError("MIN of zero rows");
                }
                results.push_back(acc.extreme);
                break;
            case AggregateFunc::Max:
                if (!acc.has_extreme) {
                    throw ExecutionError("MAX of zero rows");
                }
                results.push_back(acc.extreme);
                break;
        }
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
