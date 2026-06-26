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

/**
 * @brief Derives the output TypeId for one having_aggregates entry, since -
 *        unlike a regular AggregateSpec in plan_->aggregates - it has no
 *        corresponding column in plan_->output_schema to read the type back
 *        from.
 *
 * Replicates EXACTLY the same per-function rule Planner's build_aggregate_spec()
 * (planner.cpp, anonymous namespace) used when it first decided this type for
 * the regular aggregates: Count always produces BIGINT; Sum produces BIGINT
 * if its argument is a bare ColumnRefExpr resolving to an INTEGER/BIGINT
 * column, DOUBLE otherwise; Avg always produces DOUBLE; Min/Max preserve the
 * argument's own resolved column type (DOUBLE as a harmless fallback if the
 * argument is not a bare ColumnRefExpr, mirroring the Planner's own
 * fallback for that same shape).
 *
 * @param spec The having-clause aggregate spec to derive an output type for.
 * @param child_schema The schema of the rows fed into this spec's
 *        accumulator, for resolving spec.argument's column type if it is a
 *        bare ColumnRefExpr.
 *
 * @return The TypeId this spec's AggregateAccumulator must finalize() to.
 */
TypeId resolve_having_output_type(const AggregateSpec& spec, const Schema& child_schema) {
    const Column* resolved_column = nullptr;
    if (!spec.is_count_star && spec.argument->kind() == ExprKind::ColumnRef) {
        const auto& col_ref = static_cast<const ColumnRefExpr&>(*spec.argument);
        for (uint32_t i = 0; i < child_schema.get_column_count(); ++i) {
            if (child_schema.get_column(i).name == col_ref.column_name) {
                resolved_column = &child_schema.get_column(i);
                break;
            }
        }
    }

    switch (spec.func) {
        case AggregateFunc::Count:
            return TypeId::BIGINT;
        case AggregateFunc::Sum: {
            const bool is_integral = resolved_column != nullptr &&
                                      (resolved_column->type == TypeId::INTEGER ||
                                       resolved_column->type == TypeId::BIGINT);
            return is_integral ? TypeId::BIGINT : TypeId::DOUBLE;
        }
        case AggregateFunc::Avg:
            return TypeId::DOUBLE;
        case AggregateFunc::Min:
        case AggregateFunc::Max:
            return resolved_column != nullptr ? resolved_column->type : TypeId::DOUBLE;
    }
    // Unreachable as long as AggregateFunc's enumerator list (ast.hpp) stays
    // in sync with the cases above; kept to silence -Wreturn-type.
    throw ExecutionError("internal error: unknown AggregateFunc in resolve_having_output_type");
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
    Value v = evaluator.evaluate(*spec_->argument);

    // NULL inputs are skipped before any per-function rule, for every
    // function except COUNT(*) (already short-circuited above) - matches
    // the SQL standard: every aggregate function except COUNT(*) ignores
    // NULL inputs (Phase 4c-2b; see this class's "Per-function
    // accumulation rule" docs in aggregate_executor.hpp).
    if (v.is_null()) {
        return;
    }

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
    const Schema& child_schema = child_->output_schema();

    // One AggregateAccumulator per spec, reading each one's output type
    // from plan_->output_schema at the matching index - never re-derived.
    std::vector<std::unique_ptr<AggregateAccumulator>> accumulators;
    accumulators.reserve(specs.size());
    for (size_t i = 0; i < specs.size(); ++i) {
        const TypeId output_type = plan_->output_schema.get_column(static_cast<uint32_t>(i)).type;
        accumulators.push_back(std::make_unique<AggregateAccumulator>(&specs[i], output_type));
    }

    // HAVING's own, independent set of accumulators - one per
    // plan_->having_aggregates entry, fed from the SAME child rows in the
    // SAME pass below (see AggregatePlanNode's "HAVING" docs: not
    // deduplicated against `specs` above, even if the same aggregate
    // appears in both). Each one's output type has no corresponding
    // output_schema column to read back, so it is re-derived here via
    // resolve_having_output_type(), replicating the Planner's own rule.
    const std::vector<AggregateSpec>& having_specs = plan_->having_aggregates;
    std::vector<std::unique_ptr<AggregateAccumulator>> having_accumulators;
    having_accumulators.reserve(having_specs.size());
    for (const AggregateSpec& having_spec : having_specs) {
        const TypeId output_type = resolve_having_output_type(having_spec, child_schema);
        having_accumulators.push_back(std::make_unique<AggregateAccumulator>(&having_spec, output_type));
    }

    Tuple row;
    while (child_->next(&row)) {
        for (auto& acc : accumulators) {
            acc->consume(row, child_schema);
        }
        for (auto& acc : having_accumulators) {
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

    // HAVING: finalize its own accumulators, pair each with the matching
    // AggregateExpr node pointer, and evaluate plan_->having_predicate
    // against the (already built) result row. A false result skips the row
    // entirely - has_emitted_ is set true immediately so the first next()
    // call returns false right away, producing zero rows instead of one.
    if (plan_->having_predicate != nullptr) {
        std::vector<std::pair<const AggregateExpr*, Value>> aggregate_values;
        aggregate_values.reserve(having_accumulators.size());
        for (size_t i = 0; i < having_accumulators.size(); ++i) {
            aggregate_values.emplace_back(plan_->having_aggregate_nodes[i], having_accumulators[i]->finalize());
        }

        ExprEvaluator having_eval(&result_, &plan_->output_schema, &aggregate_values);
        Value having_result = having_eval.evaluate(*plan_->having_predicate);
        // is_true() treats both FALSE and UNKNOWN (a NULL boolean) as
        // "exclude" uniformly - see its docs in expr_evaluator.hpp.
        if (!is_true(having_result)) {
            has_emitted_ = true;
        }
    }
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
