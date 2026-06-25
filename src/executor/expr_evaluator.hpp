#pragma once
#include <utility>
#include <vector>
#include "catalog/catalog.hpp"
#include "parser/ast.hpp"
#include "storage/tuple.hpp"
#include "storage/value.hpp"

namespace minidb {

/**
 * @brief Compares two Values for ordering, returning -1, 0, or 1.
 *
 * WHY this free function exists instead of Value::operator<: Value
 * (Module 5/Phase 2, already shipped) only defines operator==/!=, not a
 * full ordering. Rather than modifying that frozen header, comparison
 * logic needed for relational operators (<, >, <=, >=) and for
 * SortExecutor's multi-key sort lives here instead, local to the
 * Executor module that actually needs it.
 *
 * Two Values are comparable if they are both VARCHAR (compared
 * lexicographically via get_varchar()) or both "numeric" — BOOLEAN,
 * INTEGER, BIGINT, FLOAT, DOUBLE, or TIMESTAMP, in any combination
 * (each side is independently widened to double for the comparison, so
 * e.g. an INTEGER column compared against a BIGINT literal works
 * correctly).
 *
 * @param a First value.
 * @param b Second value.
 *
 * @return -1 if a < b, 0 if a == b, 1 if a > b.
 *
 * @throws ExecutionError if a and b are not comparable (e.g. one is
 *         VARCHAR and the other is numeric, or either is NULL).
 */
int compare_values(const Value& a, const Value& b);

/**
 * @brief Evaluates Expr AST nodes against one row's data.
 *
 * Used by every executor that needs to evaluate a WHERE predicate
 * (SeqScanExecutor, IndexScanExecutor, FilterExecutor, UpdateExecutor,
 * DeleteExecutor) or a SET/VALUES expression (InsertExecutor,
 * UpdateExecutor). One ExprEvaluator instance is bound to a single
 * (Tuple, Schema) pair — construct a fresh one for each row.
 *
 * For expressions that do not need row context (e.g. INSERT's constant
 * VALUES list), construct with tuple = nullptr and schema = nullptr;
 * evaluating any ColumnRefExpr in that mode throws ExecutionError, since
 * "column X" has no meaning without a current row.
 */
class ExprEvaluator {
public:
    /**
     * @brief Binds this evaluator to one row, with no aggregate-value
     *        side table (the default, ordinary case).
     *
     * @param tuple  The current row, or nullptr if no row context exists
     *        (e.g. evaluating a constant expression with no column
     *        references). Not owned; must outlive this evaluator.
     * @param schema The Schema describing @p tuple's column layout, or
     *        nullptr iff @p tuple is nullptr. Not owned; must outlive
     *        this evaluator.
     */
    ExprEvaluator(const Tuple* tuple, const Schema* schema);

    /**
     * @brief Binds this evaluator to one row, ALSO supplying a side table
     *        of precomputed aggregate values - for evaluating a HAVING
     *        clause, whose expression tree may contain AggregateExpr
     *        nodes (see SelectStatement::having_clause's docs for why).
     *
     * @param tuple  Same as the other constructor - typically a group's
     *        representative row (for resolving any plain ColumnRefExpr
     *        nodes HAVING also references, e.g. a GROUP BY column).
     * @param schema Same as the other constructor.
     * @param aggregate_values Pairs of (AggregateExpr node pointer, its
     *        precomputed Value for the current row/group) - AggregateExecutor/
     *        GroupAggregateExecutor build this once per row/group, by
     *        finalizing each AggregateSpec in AggregatePlanNode::
     *        having_aggregates/GroupAggregatePlanNode::having_aggregates
     *        and pairing each result with the matching pointer in that
     *        same node's having_aggregate_nodes (same index in both
     *        vectors). Not owned; must outlive this evaluator. May be
     *        nullptr (equivalent to the other constructor) if this
     *        evaluator will never be asked to evaluate an AggregateExpr.
     */
    ExprEvaluator(const Tuple* tuple, const Schema* schema,
                  const std::vector<std::pair<const AggregateExpr*, Value>>* aggregate_values);

    /**
     * @brief Evaluates @p expr against the bound row and returns its value.
     *
     * @param expr The expression to evaluate (Literal, ColumnRef, Binary,
     *        Unary, or - only if this evaluator was constructed with a
     *        non-null aggregate_values side table - Aggregate; see
     *        ast.hpp's ExprKind).
     *
     * @return The resulting Value. For a BinaryExpr using a comparison
     *         operator (Eq/Neq/Lt/Gt/Leq/Geq) or a UnaryExpr (Not), this
     *         is always a boolean Value. For And/Or, both operands must
     *         themselves evaluate to boolean Values. For an AggregateExpr
     *         (only reachable with a non-null aggregate_values side
     *         table), the precomputed Value paired with that exact node
     *         pointer.
     *
     * @throws ExecutionError if expr is a ColumnRefExpr and this
     *         evaluator has no row context (tuple/schema are nullptr),
     *         if a referenced column name does not exist in the bound
     *         Schema, if a comparison's operands are not comparable (see
     *         compare_values), if And/Or/Not is applied to a non-boolean
     *         operand, or if expr is an AggregateExpr and EITHER this
     *         evaluator has no aggregate_values side table (constructed
     *         via the other constructor, or this one with nullptr) OR
     *         the side table has no entry whose pointer matches @p expr
     *         exactly (would mean the caller's having_aggregate_nodes
     *         bookkeeping is inconsistent with the tree being evaluated -
     *         should never happen if the Planner built both correctly).
     */
    Value evaluate(const Expr& expr) const;

private:
    const Tuple* tuple_;
    const Schema* schema_;
    const std::vector<std::pair<const AggregateExpr*, Value>>* aggregate_values_;

    /** @brief Resolves a ColumnRefExpr to its Value in the bound row. */
    Value evaluate_column_ref(const ColumnRefExpr& expr) const;

    /** @brief Evaluates a BinaryExpr (comparison or logical operator). */
    Value evaluate_binary(const BinaryExpr& expr) const;

    /** @brief Evaluates a UnaryExpr (currently only NOT). */
    Value evaluate_unary(const UnaryExpr& expr) const;

    /** @brief Resolves an AggregateExpr to its precomputed Value via aggregate_values_ (by node pointer identity). */
    Value evaluate_aggregate(const AggregateExpr& expr) const;
};

}  // namespace minidb
