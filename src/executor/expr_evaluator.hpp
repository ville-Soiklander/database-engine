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
 * ## NULL handling (Phase 4c-2b)
 *
 * This function NEVER throws on a NULL operand (unlike earlier phases).
 * Two NULLs compare equal (returns 0); a NULL compared against any
 * non-null value sorts FIRST, i.e. "less than" it (returns -1 if @p a is
 * null and @p b is not; 1 if @p b is null and @p a is not) - an
 * arbitrary but consistent NULLS-FIRST convention, since standard SQL
 * leaves NULL's sort position implementation-defined. This is what lets
 * SortExecutor order rows containing a LEFT JOIN's NULL-filled columns
 * without throwing, and incidentally makes GroupAggregateExecutor's
 * linear-scan grouping put every NULL-key row into the same group for
 * free (multiple NULLs now compare equal here, with no
 * GroupAggregateExecutor change needed).
 *
 * WHY this function alone is not how WHERE/ON/HAVING decide whether a
 * row passes: a NULL ordering result (0/-1/1 from THIS function) is not
 * the same thing as SQL's three-valued (TRUE/FALSE/UNKNOWN) predicate
 * logic - evaluate_binary()'s comparison operators (Eq/Neq/Lt/Gt/Leq/Geq)
 * intercept a NULL operand BEFORE ever calling this function, returning
 * an UNKNOWN (NULL boolean) result directly instead - see its docs and
 * is_true()'s. This function's NULLS-FIRST behavior is consulted only by
 * callers that need a genuine three-way ORDERING (SortExecutor, and
 * Min/Max's running-extreme tracking in AggregateAccumulator), never by
 * predicate evaluation.
 *
 * @param a First value.
 * @param b Second value.
 *
 * @return -1 if a < b (or a is null and b is not), 0 if a == b (including
 *         both null), 1 if a > b (or b is null and a is not).
 *
 * @throws ExecutionError if a and b are both non-null but not comparable
 *         (e.g. one is VARCHAR and the other is numeric).
 */
int compare_values(const Value& a, const Value& b);

/**
 * @brief Returns true iff @p v is a non-null boolean Value equal to true.
 *
 * The single, shared definition of "did this predicate pass" used
 * everywhere a WHERE/ON/HAVING-style predicate's result is checked
 * (FilterExecutor, SeqScanExecutor's pushed-down predicate,
 * JoinExecutor's ON condition, UpdateExecutor's/DeleteExecutor's WHERE
 * check, and HAVING in AggregateExecutor/GroupAggregateExecutor) - all of
 * which must treat both FALSE and UNKNOWN (a NULL boolean - see
 * evaluate_binary()'s three-valued docs) as "exclude this row", with only
 * TRUE letting a row through. Centralizing this here (rather than each
 * call site re-deriving `v.get_type_id() == TypeId::BOOLEAN && !v.is_null()
 * && v.get_boolean()` independently) is what makes three-valued NULL
 * logic actually visible to the rest of the engine - every predicate
 * check funnels through this one function.
 *
 * @param v The Value to test - typically a predicate expression's result,
 *        which may legitimately be NULL (UNKNOWN) per evaluate_binary()'s
 *        three-valued semantics, or even a non-boolean type if a caller's
 *        own validation (e.g. requiring a WHERE clause to be boolean
 *        before evaluating row-by-row) has not already rejected that.
 *
 * @return true iff v.get_type_id() == TypeId::BOOLEAN, !v.is_null(), and
 *         v.get_boolean() == true. False for FALSE, UNKNOWN/NULL, or any
 *         non-boolean type.
 */
bool is_true(const Value& v);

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
     *         operator (Eq/Neq/Lt/Gt/Leq/Geq), a boolean Value - UNLESS
     *         either operand is NULL, in which case the result ITSELF is
     *         a NULL boolean Value (UNKNOWN; see evaluate_binary()'s
     *         three-valued docs and is_true()). For And/Or, a boolean
     *         Value per the standard SQL three-valued truth tables
     *         (either operand may itself be NULL/UNKNOWN; the result may
     *         be NULL/UNKNOWN too) - both operands must still be either
     *         boolean or NULL, never some other type. For a UnaryExpr
     *         (Not), a boolean Value, or NULL if the operand is NULL. For
     *         an AggregateExpr (only reachable with a non-null
     *         aggregate_values side table), the precomputed Value paired
     *         with that exact node pointer.
     *
     * @throws ExecutionError if expr is a ColumnRefExpr and this
     *         evaluator has no row context (tuple/schema are nullptr),
     *         if a referenced column does not resolve unambiguously to
     *         exactly one column in the bound Schema (see
     *         evaluate_column_ref()'s docs for the exact resolution
     *         algorithm, including the join-aware qualified/unqualified
     *         matching rules), if a comparison's NON-NULL operands are
     *         not comparable (see compare_values - a NULL operand never
     *         reaches compare_values from this path, see
     *         evaluate_binary()'s docs), if And/Or/Not is applied to an
     *         operand that is neither boolean nor NULL, or if expr is an
     *         AggregateExpr and EITHER this evaluator has no
     *         aggregate_values side table (constructed via the other
     *         constructor, or this one with nullptr) OR the side table
     *         has no entry whose pointer matches @p expr exactly (would
     *         mean the caller's having_aggregate_nodes bookkeeping is
     *         inconsistent with the tree being evaluated - should never
     *         happen if the Planner built both correctly).
     */
    Value evaluate(const Expr& expr) const;

private:
    const Tuple* tuple_;
    const Schema* schema_;
    const std::vector<std::pair<const AggregateExpr*, Value>>* aggregate_values_;

    /**
     * @brief Resolves a ColumnRefExpr to its Value in the bound row.
     *
     * Schema/Column (catalog.hpp) carry no notion of "which table a
     * column came from" - a JOIN's combined output_schema instead
     * encodes this directly into Column::name itself, as `"<alias>.
     * <name>"` (see JoinPlanNode's "Column aliasing" docs and Planner::
     * build_from_clause()) - a plain, non-join schema's column names
     * never contain a `.` at all. This method's resolution algorithm is
     * built around that convention, and is designed to behave IDENTICALLY
     * to its pre-JOIN form (a bare name-equality check, ignoring
     * expr.table_name entirely) for every non-join schema, while
     * correctly resolving alias-qualified references once dotted names
     * are present:
     *
     *  - **expr.table_name non-empty** ("qualified", e.g. `e.id`): first
     *    looks for a column whose name is EXACTLY
     *    `expr.table_name + "." + expr.column_name`. If found, use it -
     *    this is the normal case for a real JOIN query. If NOT found,
     *    falls back to matching by `expr.column_name` alone, ignoring
     *    expr.table_name completely - this fallback is what makes a
     *    table-qualified reference in a NON-join query (e.g. `SELECT
     *    employees.id FROM employees`, legal before JOINs existed) keep
     *    working exactly as before: a non-join schema's columns are never
     *    dotted, so the exact-match attempt always fails there and the
     *    fallback always fires, replicating this method's pre-JOIN
     *    behavior byte-for-byte. (This fallback also means an incorrect
     *    alias in a non-join query is silently ignored rather than
     *    rejected - an existing, pre-JOIN quirk this change deliberately
     *    preserves rather than tightens.)
     *  - **expr.table_name empty** ("unqualified", e.g. `id`): collects
     *    every column whose name equals `expr.column_name` exactly (the
     *    plain, non-join case) OR whose name ENDS WITH
     *    `"." + expr.column_name` (matches a dot-qualified column by its
     *    suffix, for an unqualified reference into a JOIN's combined
     *    schema - e.g. plain `id` matching `"e.id"`). Throws if zero
     *    matches; throws "ambiguous column reference" if more than one
     *    (e.g. plain `id` against a schema containing both `"e.id"` and
     *    `"d.id"`).
     *
     * @param expr The column reference to resolve.
     *
     * @return The resolved column's Value in the bound row.
     */
    Value evaluate_column_ref(const ColumnRefExpr& expr) const;

    /**
     * @brief Evaluates a BinaryExpr (comparison or logical operator), with
     *        SQL three-valued NULL semantics (Phase 4c-2b).
     *
     * Both operands are always evaluated first (this engine never
     * short-circuits And/Or - matching its pre-existing style), then:
     *
     *  - **Comparisons (Eq/Neq/Lt/Gt/Leq/Geq)**: if EITHER operand
     *    is_null(), returns a NULL boolean Value (UNKNOWN) immediately,
     *    WITHOUT calling compare_values() at all - compare_values() is
     *    never reached with a NULL operand from this path (its own
     *    NULLS-FIRST ordering behavior is for SortExecutor/Min-Max, not
     *    predicate truth). Otherwise, returns compare_values(left, right)
     *    `<op> 0` as before.
     *  - **And**: standard three-valued AND - both operands must be
     *    boolean-or-NULL (anything else throws, same as before); TRUE
     *    AND TRUE = TRUE; FALSE AND anything = FALSE (even if the other
     *    side is UNKNOWN - FALSE dominates); UNKNOWN AND TRUE = UNKNOWN;
     *    UNKNOWN AND UNKNOWN = UNKNOWN.
     *  - **Or**: standard three-valued OR - both operands must be
     *    boolean-or-NULL; TRUE OR anything = TRUE (TRUE dominates); FALSE
     *    OR FALSE = FALSE; FALSE OR UNKNOWN = UNKNOWN; UNKNOWN OR UNKNOWN
     *    = UNKNOWN.
     *
     * @param expr The binary expression to evaluate.
     *
     * @return A boolean Value, or a NULL boolean Value (UNKNOWN) per the
     *         rules above.
     *
     * @throws ExecutionError if a comparison's two NON-NULL operands are
     *         not comparable (see compare_values), or if And/Or is
     *         applied to an operand that is neither boolean nor NULL.
     */
    Value evaluate_binary(const BinaryExpr& expr) const;

    /**
     * @brief Evaluates a UnaryExpr (currently only NOT), with SQL
     *        three-valued NULL semantics (Phase 4c-2b).
     *
     * NOT UNKNOWN (a NULL boolean operand) = UNKNOWN - returns a NULL
     * boolean Value immediately if the operand is_null(), without
     * inspecting get_boolean(). Otherwise, the operand must be boolean
     * (throws otherwise) and the result is its logical negation, as
     * before.
     *
     * @param expr The unary expression to evaluate.
     *
     * @return The boolean negation of a non-null boolean operand, or a
     *         NULL boolean Value (UNKNOWN) if the operand is NULL.
     *
     * @throws ExecutionError if the operand is neither boolean nor NULL.
     */
    Value evaluate_unary(const UnaryExpr& expr) const;

    /** @brief Resolves an AggregateExpr to its precomputed Value via aggregate_values_ (by node pointer identity). */
    Value evaluate_aggregate(const AggregateExpr& expr) const;
};

}  // namespace minidb
