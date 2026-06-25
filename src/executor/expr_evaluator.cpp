#include "executor/expr_evaluator.hpp"

#include "executor/execution_error.hpp"

namespace minidb {

// ExecutionError has no dedicated .cpp file in this module, so its single
// definition lives here (the constructor just forwards to std::runtime_error).
ExecutionError::ExecutionError(const std::string& message) : std::runtime_error(message) {}

namespace {

/**
 * @brief Widens a "numeric" Value (BOOLEAN/INTEGER/BIGINT/FLOAT/DOUBLE/
 *        TIMESTAMP) to a double so two values of different numeric types
 *        can be compared on a common scale.
 *
 * WHY widen to double instead of comparing same-typed values directly: SQL
 * predicates routinely compare columns/literals of different numeric
 * TypeIds (e.g. an INTEGER column against a BIGINT literal). Converting
 * both sides to double avoids writing every pairwise combination of
 * integer/float comparison logic by hand.
 *
 * @param v The value to widen. Must be non-null and one of the numeric
 *        TypeIds listed above.
 *
 * @return The value's data as a double.
 *
 * @throws ExecutionError if v is VARCHAR or NULL (not numeric).
 */
double to_numeric(const Value& v) {
    switch (v.get_type_id()) {
        case TypeId::BOOLEAN:   return v.get_boolean() ? 1.0 : 0.0;
        case TypeId::INTEGER:   return static_cast<double>(v.get_integer());
        case TypeId::BIGINT:    return static_cast<double>(v.get_bigint());
        case TypeId::FLOAT:     return static_cast<double>(v.get_float());
        case TypeId::DOUBLE:    return v.get_double();
        case TypeId::TIMESTAMP: return static_cast<double>(v.get_timestamp());
        default:
            throw ExecutionError("value is not comparable (VARCHAR mixed with a numeric type, or NULL)");
    }
}

}  // namespace

int compare_values(const Value& a, const Value& b) {
    // NULL has no defined ordering in this engine's comparison semantics —
    // reject both VARCHAR/numeric mismatches and NULLs up front so the rest
    // of this function can assume both operands are well-formed.
    if (a.is_null() || b.is_null()) {
        throw ExecutionError("cannot compare a NULL value");
    }

    const bool a_is_varchar = (a.get_type_id() == TypeId::VARCHAR);
    const bool b_is_varchar = (b.get_type_id() == TypeId::VARCHAR);

    if (a_is_varchar || b_is_varchar) {
        // Mixing VARCHAR with a numeric type has no sensible ordering, so
        // both sides must be VARCHAR to take the lexicographic path.
        if (!a_is_varchar || !b_is_varchar) {
            throw ExecutionError("cannot compare a VARCHAR value with a non-VARCHAR value");
        }
        const int cmp = a.get_varchar().compare(b.get_varchar());
        return (cmp < 0) ? -1 : (cmp > 0 ? 1 : 0);
    }

    // Both sides are some combination of BOOLEAN/INTEGER/BIGINT/FLOAT/
    // DOUBLE/TIMESTAMP — widen to double for a uniform comparison.
    const double da = to_numeric(a);
    const double db = to_numeric(b);
    return (da < db) ? -1 : (da > db ? 1 : 0);
}

ExprEvaluator::ExprEvaluator(const Tuple* tuple, const Schema* schema)
    : tuple_(tuple), schema_(schema), aggregate_values_(nullptr) {}

ExprEvaluator::ExprEvaluator(const Tuple* tuple, const Schema* schema,
                              const std::vector<std::pair<const AggregateExpr*, Value>>* aggregate_values)
    : tuple_(tuple), schema_(schema), aggregate_values_(aggregate_values) {}

Value ExprEvaluator::evaluate(const Expr& expr) const {
    switch (expr.kind()) {
        case ExprKind::Literal:
            return static_cast<const LiteralExpr&>(expr).value;
        case ExprKind::ColumnRef:
            return evaluate_column_ref(static_cast<const ColumnRefExpr&>(expr));
        case ExprKind::Binary:
            return evaluate_binary(static_cast<const BinaryExpr&>(expr));
        case ExprKind::Unary:
            return evaluate_unary(static_cast<const UnaryExpr&>(expr));
        case ExprKind::Aggregate:
            // Only reachable (without throwing) when this evaluator was
            // constructed with a non-null aggregate_values_ side table -
            // see evaluate_aggregate()'s own docs for the resolution rule.
            return evaluate_aggregate(static_cast<const AggregateExpr&>(expr));
    }
    // Unreachable: ExprKind is a closed enum and every value is handled above.
    // Kept only to satisfy compilers that warn on a switch with no default.
    throw ExecutionError("unknown expression kind");
}

Value ExprEvaluator::evaluate_column_ref(const ColumnRefExpr& expr) const {
    if (tuple_ == nullptr || schema_ == nullptr) {
        // This evaluator was constructed for a row-context-free expression
        // (e.g. an INSERT VALUES literal); a column reference is meaningless
        // without a current row to read from.
        throw ExecutionError("column reference is not allowed in this context");
    }

    // Linear scan: schemas in this engine are small (a handful of columns),
    // so there is no need for a name->index map here.
    if (!expr.table_name.empty()) {
        // Qualified reference (e.g. "e.id"): first try an exact match
        // against "table_name.column_name" - the normal case once a JOIN's
        // combined schema has dot-qualified column names (see this method's
        // docs in expr_evaluator.hpp).
        const std::string qualified = expr.table_name + "." + expr.column_name;
        for (uint32_t i = 0; i < schema_->get_column_count(); ++i) {
            if (schema_->get_column(i).name == qualified) {
                return tuple_->get_value(schema_, i);
            }
        }
        // Fall back to matching by column_name alone, ignoring table_name -
        // preserves a non-join query's pre-existing "table.col" tolerance
        // byte-for-byte (a non-join schema's columns are never dotted, so
        // the exact-match attempt above always fails there and this
        // fallback always fires).
        for (uint32_t i = 0; i < schema_->get_column_count(); ++i) {
            if (schema_->get_column(i).name == expr.column_name) {
                return tuple_->get_value(schema_, i);
            }
        }
        throw ExecutionError("column '" + expr.table_name + "." + expr.column_name + "' does not exist");
    }

    // Unqualified reference: collect every column matching column_name
    // exactly OR by dot-suffix (matches a dot-qualified column from a
    // JOIN's combined schema, e.g. plain "id" matching "e.id").
    int32_t match_index = -1;
    int match_count = 0;
    const std::string dot_suffix = "." + expr.column_name;
    for (uint32_t i = 0; i < schema_->get_column_count(); ++i) {
        const std::string& name = schema_->get_column(i).name;
        const bool exact_match = (name == expr.column_name);
        const bool suffix_match =
            name.size() > dot_suffix.size() &&
            name.compare(name.size() - dot_suffix.size(), dot_suffix.size(), dot_suffix) == 0;
        if (exact_match || suffix_match) {
            ++match_count;
            match_index = static_cast<int32_t>(i);
        }
    }

    if (match_count == 0) {
        throw ExecutionError("column '" + expr.column_name + "' does not exist");
    }
    if (match_count > 1) {
        throw ExecutionError("ambiguous column reference '" + expr.column_name + "'");
    }
    return tuple_->get_value(schema_, static_cast<uint32_t>(match_index));
}

Value ExprEvaluator::evaluate_binary(const BinaryExpr& expr) const {
    Value left = evaluate(*expr.left);
    Value right = evaluate(*expr.right);

    switch (expr.op) {
        case BinaryOp::Eq:  return Value(compare_values(left, right) == 0);
        case BinaryOp::Neq: return Value(compare_values(left, right) != 0);
        case BinaryOp::Lt:  return Value(compare_values(left, right) < 0);
        case BinaryOp::Gt:  return Value(compare_values(left, right) > 0);
        case BinaryOp::Leq: return Value(compare_values(left, right) <= 0);
        case BinaryOp::Geq: return Value(compare_values(left, right) >= 0);
        case BinaryOp::And:
            // AND/OR require genuinely boolean operands (not just "truthy"
            // numerics) so that e.g. `1 AND 2` is rejected as a type error
            // rather than silently evaluating to some implicit truthiness.
            if (left.get_type_id() != TypeId::BOOLEAN || right.get_type_id() != TypeId::BOOLEAN) {
                throw ExecutionError("AND requires boolean operands");
            }
            return Value(left.get_boolean() && right.get_boolean());
        case BinaryOp::Or:
            if (left.get_type_id() != TypeId::BOOLEAN || right.get_type_id() != TypeId::BOOLEAN) {
                throw ExecutionError("OR requires boolean operands");
            }
            return Value(left.get_boolean() || right.get_boolean());
    }
    throw ExecutionError("unknown binary operator");
}

Value ExprEvaluator::evaluate_unary(const UnaryExpr& expr) const {
    Value operand = evaluate(*expr.operand);
    // UnaryOp currently only has Not, but switch (rather than an `if`) keeps
    // this consistent with evaluate_binary's style and makes a future new
    // UnaryOp value trigger a compiler warning here.
    switch (expr.op) {
        case UnaryOp::Not:
            if (operand.get_type_id() != TypeId::BOOLEAN) {
                throw ExecutionError("NOT requires a boolean operand");
            }
            return Value(!operand.get_boolean());
    }
    throw ExecutionError("unknown unary operator");
}

Value ExprEvaluator::evaluate_aggregate(const AggregateExpr& expr) const {
    if (aggregate_values_ == nullptr) {
        // Constructed via the 2-argument constructor (or the 3-argument one
        // with an explicit nullptr) - preserves every pre-existing Phase
        // 4a/4b-1 test's expectation that evaluating an AggregateExpr always
        // throws outside of AggregateExecutor/GroupAggregateExecutor's own
        // internal bookkeeping.
        throw ExecutionError("an aggregate function call cannot be evaluated as a plain expression");
    }

    // Linear scan for the entry whose node pointer matches &expr exactly -
    // this engine's small per-query aggregate counts make a linear scan
    // perfectly adequate, mirroring the same tradeoff already accepted by
    // AggregateAccumulator's DISTINCT dedup and GroupAggregateExecutor's
    // group lookup.
    for (const auto& pair : *aggregate_values_) {
        if (pair.first == &expr) {
            return pair.second;
        }
    }

    // Defensive: should never happen if the Planner built having_aggregates/
    // having_aggregate_nodes correctly (see AggregatePlanNode/
    // GroupAggregatePlanNode's "HAVING" docs).
    throw ExecutionError("no precomputed value found for this aggregate expression");
}

}  // namespace minidb
