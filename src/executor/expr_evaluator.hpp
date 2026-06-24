#pragma once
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
     * @brief Binds this evaluator to one row.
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
     * @brief Evaluates @p expr against the bound row and returns its value.
     *
     * @param expr The expression to evaluate (Literal, ColumnRef, Binary,
     *        or Unary — see ast.hpp's ExprKind).
     *
     * @return The resulting Value. For a BinaryExpr using a comparison
     *         operator (Eq/Neq/Lt/Gt/Leq/Geq) or a UnaryExpr (Not), this
     *         is always a boolean Value. For And/Or, both operands must
     *         themselves evaluate to boolean Values.
     *
     * @throws ExecutionError if expr is a ColumnRefExpr and this
     *         evaluator has no row context (tuple/schema are nullptr),
     *         if a referenced column name does not exist in the bound
     *         Schema, if a comparison's operands are not comparable (see
     *         compare_values), if And/Or/Not is applied to a non-boolean
     *         operand, or if expr is an AggregateExpr - aggregate function
     *         calls are never evaluated through this generic dispatcher;
     *         only AggregateExecutor ever inspects an AggregateExpr
     *         (specifically its `argument` sub-expression, which IS a
     *         normal evaluate() call), so reaching this case here would
     *         mean an AggregateExpr ended up somewhere other than
     *         SelectStatement::aggregates, which should never happen.
     */
    Value evaluate(const Expr& expr) const;

private:
    const Tuple* tuple_;
    const Schema* schema_;

    /** @brief Resolves a ColumnRefExpr to its Value in the bound row. */
    Value evaluate_column_ref(const ColumnRefExpr& expr) const;

    /** @brief Evaluates a BinaryExpr (comparison or logical operator). */
    Value evaluate_binary(const BinaryExpr& expr) const;

    /** @brief Evaluates a UnaryExpr (currently only NOT). */
    Value evaluate_unary(const UnaryExpr& expr) const;
};

}  // namespace minidb
