#pragma once
#include <memory>

#include "catalog/catalog.hpp"
#include "parser/ast.hpp"
#include "planner/plan_error.hpp"
#include "planner/plan_node.hpp"

namespace minidb {

/**
 * @brief Converts an AST Stmt into an (unoptimized) physical plan tree.
 *
 * Planner performs semantic resolution against the Catalog (table exists?
 * column exists?) and raises PlanError for any failure, so the future
 * Executor never has to handle "table not found" at execution time — by
 * the time a PlanNode tree exists, all names have already been validated.
 *
 * Planner deliberately does NOT optimize: for a SELECT with a WHERE
 * clause it always emits a separate FilterPlanNode above a SeqScanPlanNode
 * (never an IndexScanPlanNode, and never a SeqScanPlanNode with an
 * embedded predicate). The Optimizer (see optimizer.hpp) is solely
 * responsible for those rewrites. This separation keeps Planner's output
 * simple and easy to test independently of any optimization rule.
 *
 * ## Physical operator order for SELECT
 *
 * SeqScan -> [Filter] -> [Sort] -> [Projection] -> [Limit]
 *
 * Each bracketed stage is only present if the corresponding SQL clause
 * (WHERE / ORDER BY / explicit column list / LIMIT) was specified.
 */
class Planner {
public:
    /**
     * @brief Constructs a Planner bound to a Catalog for name resolution.
     *
     * @param catalog Pointer to the Catalog used to resolve table/column
     *        names. Not owned; must outlive this Planner.
     */
    explicit Planner(Catalog* catalog);

    /**
     * @brief Converts @p stmt into a physical plan tree.
     *
     * @param stmt The statement to plan (any concrete Stmt subclass).
     *
     * @return The root of the resulting (unoptimized) plan tree.
     *
     * @throws PlanError if @p stmt references a table or column that does
     *         not exist in the Catalog, or if an INSERT's explicit value
     *         count does not match its column count, or if a CREATE TABLE
     *         statement declares two columns with the same name.
     */
    std::unique_ptr<PlanNode> plan(const Stmt& stmt);

private:
    /**
     * @brief The Catalog used to resolve table/column names.
     *
     * Not owned by this Planner; must outlive it. See the constructor's
     * documentation.
     */
    Catalog* catalog_;

    /**
     * @brief Builds the plan tree for a SELECT statement.
     *
     * FIRST calls build_from_clause(stmt) to resolve `stmt.table` and
     * (if `stmt.joins` is non-empty) its JOIN chain into a single subtree
     * - either a plain SeqScanPlanNode (the ordinary, non-join case,
     *   producing byte-for-byte the same result as before Phase 4c-1) or
     *   a chain of JoinPlanNodes (see build_from_clause()'s and
     *   JoinPlanNode's own docs). Every subsequent stage below treats
     *   this subtree as an opaque, single row-producing child - WHERE/
     *   SELECT-list/GROUP BY/ORDER BY/aggregate-argument/HAVING column
     *   references are all validated against ITS output_schema (via
     *   check_column_resolves_or_throw(), which mirrors ExprEvaluator::
     *   evaluate_column_ref()'s qualified/unqualified resolution rules -
     *   see its docs), not against a single table's Catalog schema
     *   directly - this is what makes table-qualified references like
     *   `e.id` resolve correctly once a JOIN is present, while every
     *   pre-existing, non-join query's column resolution is completely
     *   unaffected (build_from_clause() never renames a non-join query's
     *   columns - see its docs).
     *
     * Dispatch order onto that subtree (see SelectStatement::select_items'
     * docs for the full description of these three shapes):
     *  1. If `stmt.group_by` is non-empty, dispatches to
     *     plan_select_group_by() - checked FIRST, since a grouped query's
     *     `select_items` may itself be non-empty and contain aggregates,
     *     which would otherwise look like case 2 below.
     *  2. Else if `stmt.select_star` is false and at least one
     *     `stmt.select_items` entry is `SelectItemKind::Aggregate`,
     *     dispatches to plan_select_aggregate().
     *  3. Otherwise (the ordinary, non-aggregate, non-grouped path - by far
     *     the common case): if `stmt.having_clause` is non-null, raises
     *     PlanError immediately (HAVING has no defined meaning without
     *     GROUP BY or an aggregate in the SELECT list - see
     *     SelectStatement::having_clause's docs). Otherwise emits,
     *     innermost to outermost: the FROM/JOIN subtree built above, then
     *     (if present) a FilterPlanNode for the WHERE clause, then
     *     (if present) a SortPlanNode for ORDER BY (each `OrderByClause`'s
     *     optional `table_name` resolved via check_column_resolves_or_throw()
     *     against the FROM/JOIN subtree, then rewritten to the ACTUAL
     *     resolved schema column name before building SortPlanNode - which,
     *     like ProjectionPlanNode below, only ever looks up by exact name),
     *     then (unless @p stmt is `SELECT *`) a ProjectionPlanNode for the
     *     explicit column list (every `select_items` entry here is
     *     guaranteed `SelectItemKind::Column` - see case 2's condition -
     *     each one's optional `table_name` resolved and rewritten to its
     *     ACTUAL resolved schema column name the same way), then (if
     *     present) a LimitPlanNode for LIMIT/OFFSET.
     *
     * @param stmt The SELECT statement to plan.
     *
     * @return The root of the resulting plan subtree.
     *
     * @throws PlanError if @p stmt's table or any joined table does not
     *         exist, if two tables in the FROM/JOIN chain share the same
     *         effective name, or if any referenced column (in the column
     *         list, WHERE clause, ORDER BY clause, an aggregate's
     *         argument, GROUP BY, HAVING, or an ON condition) does not
     *         resolve unambiguously against the relevant subtree's
     *         output_schema, or any of the restrictions
     *         plan_select_aggregate()/plan_select_group_by() document
     *         are violated.
     */
    std::unique_ptr<PlanNode> plan_select(const SelectStatement& stmt);

    /**
     * @brief Resolves `stmt.table` and its JOIN chain (if any) into a
     *        single plan subtree, per this class's "Physical operator
     *        order for SELECT" docs and JoinPlanNode's "Column aliasing"
     *        docs.
     *
     * If `stmt.joins` is empty: looks up `stmt.table` in the Catalog
     * (PlanError if it does not exist) and returns a single
     * SeqScanPlanNode over its UNCHANGED Catalog schema - column names
     * stay plain, exactly as every query produced before Phase 4c-1. No
     * aliasing, no PlanError about duplicate names is possible in this
     * branch (there is only one table).
     *
     * If `stmt.joins` is non-empty:
     *  1. Computes the "effective name" of `stmt.table` (its
     *     `table_alias` if non-empty, else `stmt.table` itself) and of
     *     each `JoinClause` (same rule, against its own `table_alias`/
     *     `table_name`). Raises PlanError ("duplicate table alias '...'")
     *     if any two effective names are equal.
     *  2. For `stmt.table` and each `JoinClause::table_name`, looks up
     *     the table in the Catalog (PlanError if it does not exist, same
     *     message as the non-join case), then builds a NEW Schema whose
     *     Columns are copies of the Catalog schema's, each renamed from
     *     `"name"` to `"<effective_name>.<name>"` (type/length/nullable/
     *     primary_key unchanged), and constructs a SeqScanPlanNode with
     *     that renamed schema.
     *  3. Builds a left-deep chain of JoinPlanNodes, ONE per entry in
     *     `stmt.joins` (Phase 4c-2a+: any length, not capped at one -
     *     Phase 4c-1 temporarily rejected a second JoinClause with
     *     PlanError; that restriction is lifted as of this phase):
     *     `stmt.table`'s scan becomes the first JoinPlanNode's
     *     children[0]; the first JoinClause's table scan becomes its
     *     children[1]; for each FURTHER JoinClause, the PREVIOUS
     *     JoinPlanNode becomes the new one's children[0] and that
     *     clause's table scan becomes children[1]. Each JoinPlanNode's
     *     `kind` is copied directly from its OWN JoinClause's `kind`
     *     (Inner or LeftOuter - see JoinKind's docs; each join in a chain
     *     is independent, e.g. `t1 JOIN t2 ON ... LEFT JOIN t3 ON ...` is
     *     valid and builds an Inner JoinPlanNode whose children[0] feeds
     *     a LeftOuter JoinPlanNode). Each JoinPlanNode's output_schema is
     *     simply its two children's output_schema columns concatenated,
     *     in order - regardless of kind (a LeftOuter join's unmatched-row
     *     NULL-filling is purely an EXECUTION-time concern - see
     *     JoinPlanNode's "LEFT OUTER unmatched rows" docs - the planned
     *     schema shape is identical either way). Each JoinPlanNode's
     *     on_condition is `clone_expr(*join.on_condition)`, with every
     *     ColumnRefExpr inside it validated via
     *     check_column_resolves_or_throw() against THAT JoinPlanNode's own
     *     (already-built) output_schema - so an ON condition may reference
     *     any table joined up to and including this step, but not a table
     *     introduced by a LATER JoinClause (it does not exist yet at this
     *     point in the chain).
     *
     * @param stmt The SELECT statement whose FROM/JOIN chain to build.
     *
     * @return A single SeqScanPlanNode if `stmt.joins` is empty, otherwise
     *         the final (outermost) JoinPlanNode in the chain.
     *
     * @throws PlanError if any table name does not exist in the Catalog,
     *         if two effective table names collide, or if any ON
     *         condition references a column that does not resolve
     *         unambiguously (see check_column_resolves_or_throw()).
     */
    std::unique_ptr<PlanNode> build_from_clause(const SelectStatement& stmt);

    /**
     * @brief Validates that a column reference resolves unambiguously
     *        against @p source's output_schema, returning its ACTUAL
     *        resolved schema column name - the ahead-of-time counterpart
     *        of ExprEvaluator::evaluate_column_ref()'s resolution
     *        algorithm (see its docs for the exact qualified/unqualified
     *        matching rules this method mirrors).
     *
     * Every column-checking call site in plan_select()/
     * plan_select_aggregate()/plan_select_group_by() (WHERE, SELECT list,
     * GROUP BY, ORDER BY, an aggregate's argument, HAVING) calls this
     * instead of a single-table existence check, so that table-qualified
     * references resolve correctly once `source` is a JOIN subtree, while
     * behaving identically to the old single-table check when `source` is
     * a plain (non-join) SeqScanPlanNode - whose column names never
     * contain a `.`, so the qualified-fallback and dot-suffix-matching
     * branches of the algorithm never have anything extra to match
     * against (and the returned name is simply @p column_name unchanged
     * in that case).
     *
     * The RETURNED actual name matters whenever a plan node built further
     * up needs to look a column up by exact name rather than re-running
     * this resolution itself (ProjectionPlanNode, SortPlanNode,
     * GroupAggregatePlanNode - none of which know anything about table
     * qualifiers) - callers rewrite a SelectItem/OrderByClause/GroupByItem
     * (or an AggregateSpec's bare-ColumnRefExpr argument) to carry this
     * returned name before handing it to one of those plan nodes. Two
     * references that resolve to the SAME actual column (e.g. an
     * unqualified select-list item and an explicitly-qualified GROUP BY
     * item naming the same column) are then trivially comparable by
     * comparing their two returned strings, even though their original
     * written table_name/column_name text need not match syntactically.
     *
     * @param source       The already-built subtree whose output_schema
     *        to validate against (a SeqScanPlanNode, a JoinPlanNode, or
     *        any other already-built node in the chain so far).
     * @param table_name   The reference's table qualifier, or empty if
     *        unqualified (ColumnRefExpr::table_name).
     * @param column_name  The column name to resolve (ColumnRefExpr::column_name).
     *
     * @return The matched column's actual name in @p source's
     *         output_schema (identical to @p column_name for any non-join
     *         subtree; alias-qualified, e.g. `"e.id"`, for a JOIN subtree).
     *
     * @throws PlanError if the column does not resolve to exactly one
     *         column of `source`'s output_schema.
     */
    std::string check_column_resolves_or_throw(const PlanNode& source, const std::string& table_name, const std::string& column_name);

    /**
     * @brief Builds the plan tree for a whole-table aggregate SELECT
     *        statement (`stmt.group_by` empty, every `stmt.select_items`
     *        entry is `SelectItemKind::Aggregate`).
     *
     * Emits build_from_clause(stmt) (a plain SeqScanPlanNode for an
     * ordinary query, or a JOIN subtree if `stmt.joins` is non-empty -
     * see that method's docs; every column-existence check below uses
     * check_column_resolves_or_throw() against this subtree's
     * output_schema, not a single table's Catalog schema directly), then
     * (if present) a FilterPlanNode for the WHERE clause, then a single
     * AggregatePlanNode on top - see plan_node.hpp's "Physical operator
     * order for SELECT" docs and AggregatePlanNode's own docs for why no
     * Sort/Projection/Limit node is ever added here.
     *
     * For each `SelectItem` in `stmt.select_items` (every one of which is
     * `SelectItemKind::Aggregate` here - callers must check this first),
     * builds one `AggregateSpec` from its `aggregate` field: clones the
     * argument expression (via the same `clone_expr()` helper used for
     * `FilterPlanNode::predicate`) and resolves it against the table's
     * schema if it is a bare `ColumnRefExpr` (the only argument shape this
     * phase needs to validate column existence for - a more general
     * expression argument is type-checked the same way a WHERE clause
     * expression already is, by evaluation-time failure, not ahead of
     * time). Computes each spec's `display_name` by rendering the
     * aggregate call as written (e.g. `"COUNT(*)"`, `"AVG(salary)"`,
     * `"COUNT(DISTINCT dept)"`).
     *
     * If `stmt.having_clause` is non-null, clones it into the resulting
     * `AggregatePlanNode::having_predicate` (via `clone_expr()`), then
     * walks the CLONED tree collecting every `AggregateExpr` node it
     * contains (via the same per-item spec-building logic as above, reused
     * - not duplicated) into `having_aggregates`/`having_aggregate_nodes`
     * (parallel vectors, same index meaning the same aggregate - see
     * `AggregatePlanNode`'s "HAVING" docs for exactly how these are
     * consumed at execution time). An aggregate referenced only in HAVING
     * does NOT need to also appear in `stmt.select_items`.
     *
     * @param stmt The SELECT statement to plan. Every `stmt.select_items`
     *        entry must be `SelectItemKind::Aggregate` and `stmt.group_by`
     *        must be empty (callers - i.e. plan_select() - must check
     *        this first).
     *
     * @return The root of the resulting plan subtree - always an
     *         AggregatePlanNode.
     *
     * @throws PlanError if @p stmt's table does not exist; if any
     *         aggregate's argument (in `select_items` OR `having_clause`)
     *         references a column that does not exist in the table's
     *         schema; if SUM or AVG is applied to a non-numeric column
     *         (anything other than TypeId::INTEGER/BIGINT/FLOAT/DOUBLE);
     *         if `stmt.select_star` is true or any `stmt.select_items`
     *         entry is `SelectItemKind::Column` (a plain column cannot
     *         appear alongside an aggregate without GROUP BY); or if
     *         `stmt.order_by` is non-empty or `stmt.limit`/`stmt.offset`
     *         is not -1 (meaningless without GROUP BY, since the result
     *         is at most one row).
     */
    std::unique_ptr<PlanNode> plan_select_aggregate(const SelectStatement& stmt);

    /**
     * @brief Builds the plan tree for a grouped aggregate SELECT statement
     *        (`stmt.group_by` non-empty).
     *
     * Emits build_from_clause(stmt) (a plain SeqScanPlanNode for an
     * ordinary query, or a JOIN subtree if `stmt.joins` is non-empty -
     * see that method's docs), then (if present) a FilterPlanNode for the
     * WHERE clause, then a single GroupAggregatePlanNode on top, then (if
     * present) a SortPlanNode for ORDER BY, then (if present) a
     * LimitPlanNode for LIMIT/OFFSET - see plan_node.hpp's "Physical
     * operator order for SELECT" docs and GroupAggregatePlanNode's own
     * docs for why Sort/Limit (but never Projection) may wrap this node,
     * unlike plan_select_aggregate()'s result.
     *
     * First resolves and validates every item in `stmt.group_by` (each
     * one's optional `table_name` honored exactly like a WHERE/ON
     * clause's `ColumnRefExpr::table_name` - see GroupByItem's docs) via
     * check_column_resolves_or_throw() against the FROM/JOIN subtree's
     * output_schema (not a single table's Catalog schema directly - see
     * that method's docs), recording each one's ACTUAL resolved schema
     * column name (which, for a JOIN query, is the alias-qualified
     * `"<alias>.<name>"` form - see JoinPlanNode's "Column aliasing"
     * docs). Then, for each `SelectItem` in `stmt.select_items`, in
     * order, builds one `GroupSelectItem`:
     *  - `SelectItemKind::Column`: resolves the item's own (optional
     *    `table_name` +) `column_name` against the SAME subtree, and
     *    checks the resulting ACTUAL schema column matches one of
     *    `stmt.group_by`'s already-resolved actual columns - comparing
     *    resolved identities, NOT the raw written table_name/column_name
     *    text (which need not match syntactically even when they refer to
     *    the same column - e.g. an unqualified select-list item resolving
     *    via dot-suffix matching to the same column a qualified GROUP BY
     *    item named explicitly). Otherwise PlanError. `GroupSelectItem::
     *    is_aggregate = false`, `column_name` set to the ACTUAL resolved
     *    name (so GroupAggregatePlanNode/GroupAggregateExecutor, which
     *    only ever look up by exact name - see their own docs, unchanged
     *    from Phase 4b-1 - keep working without needing to know anything
     *    about qualifiers themselves).
     *  - `SelectItemKind::Aggregate`: builds an `AggregateSpec` exactly
     *    the same way plan_select_aggregate() does for each of its items
     *    (same `clone_expr()`/column-resolution/SUM-AVG-numeric-gate/
     *    display_name logic - shared, not duplicated, between the two
     *    methods). `GroupSelectItem::is_aggregate = true`.
     *
     * If `stmt.having_clause` is non-null, populates
     * `GroupAggregatePlanNode::having_predicate`/`having_aggregates`/
     * `having_aggregate_nodes` exactly the same way
     * plan_select_aggregate() does (see its docs) - an aggregate
     * referenced only in HAVING does not need to also appear in
     * `stmt.select_items`, and a plain `ColumnRefExpr` referenced in
     * HAVING (e.g. `HAVING dept = 'eng'`) is resolved against the GROUPED
     * output's representative row at execution time, not validated ahead
     * of time the way a `SelectItemKind::Column` select-list item is (it
     * is NOT required to be one of `stmt.group_by` - HAVING may reference
     * any column the underlying scan produces, since it runs against
     * each group's representative row, which still has every original
     * column available).
     *
     * @param stmt The SELECT statement to plan. `stmt.group_by` must be
     *        non-empty (callers - i.e. plan_select() - must check this
     *        first).
     *
     * @return The root of the resulting plan subtree - a
     *         GroupAggregatePlanNode, optionally wrapped in a SortPlanNode
     *         and/or LimitPlanNode.
     *
     * @throws PlanError if @p stmt's table does not exist; if
     *         `stmt.select_star` is true; if any name in `stmt.group_by`
     *         does not exist as a column in the table's schema; if any
     *         `SelectItemKind::Column` item's name is not itself one of
     *         `stmt.group_by`; if any aggregate's argument (in
     *         `select_items` OR `having_clause`) references a column that
     *         does not exist in the table's schema; if SUM or AVG is
     *         applied to a non-numeric column; or if any ORDER BY
     *         key does not exist in the resulting output_schema (a sort
     *         key must be one of the SELECT-list's own output columns -
     *         unlike the ordinary, non-aggregate SELECT path, which can
     *         sort on any column of the full pre-projection row, sorting
     *         here happens AFTER grouping/aggregation collapses the row
     *         shape, so only the grouped output's own columns remain
     *         available to sort by).
     */
    std::unique_ptr<PlanNode> plan_select_group_by(const SelectStatement& stmt);

    /**
     * @brief Builds the plan tree for an INSERT statement.
     *
     * Resolves the target column list (the explicit list in @p stmt, or
     * the full table schema in declaration order if @p stmt's column
     * list was omitted) and produces a single InsertPlanNode leaf.
     *
     * @param stmt The INSERT statement to plan.
     *
     * @return The resulting InsertPlanNode, as a PlanNode root.
     *
     * @throws PlanError if @p stmt's table does not exist, if any
     *         explicit column name does not exist in the table's schema,
     *         or if the number of values does not match the number of
     *         resolved columns.
     */
    std::unique_ptr<PlanNode> plan_insert(const InsertStatement& stmt);

    /**
     * @brief Builds the plan tree for an UPDATE statement.
     *
     * Produces a single UpdatePlanNode leaf carrying @p stmt's
     * assignments and WHERE clause.
     *
     * @param stmt The UPDATE statement to plan.
     *
     * @return The resulting UpdatePlanNode, as a PlanNode root.
     *
     * @throws PlanError if @p stmt's table does not exist, or if any
     *         assigned column or any column referenced in the WHERE
     *         clause does not exist in the table's schema.
     */
    std::unique_ptr<PlanNode> plan_update(const UpdateStatement& stmt);

    /**
     * @brief Builds the plan tree for a DELETE statement.
     *
     * Produces a single DeletePlanNode leaf carrying @p stmt's WHERE
     * clause.
     *
     * @param stmt The DELETE statement to plan.
     *
     * @return The resulting DeletePlanNode, as a PlanNode root.
     *
     * @throws PlanError if @p stmt's table does not exist, or if any
     *         column referenced in the WHERE clause does not exist in
     *         the table's schema.
     */
    std::unique_ptr<PlanNode> plan_delete(const DeleteStatement& stmt);

    /**
     * @brief Builds the plan tree for a CREATE TABLE statement.
     *
     * Produces a single CreateTablePlanNode leaf carrying @p stmt's
     * column definitions.
     *
     * @param stmt The CREATE TABLE statement to plan.
     *
     * @return The resulting CreateTablePlanNode, as a PlanNode root.
     *
     * @throws PlanError if a table named @p stmt's table already exists
     *         in the Catalog, or if @p stmt declares two columns with the
     *         same name.
     */
    std::unique_ptr<PlanNode> plan_create_table(const CreateTableStatement& stmt);

    /**
     * @brief Builds the plan tree for a CREATE INDEX statement.
     *
     * Produces a single CreateIndexPlanNode leaf carrying @p stmt's
     * index name, table name, and column name.
     *
     * @param stmt The CREATE INDEX statement to plan.
     *
     * @return The resulting CreateIndexPlanNode, as a PlanNode root.
     *
     * @throws PlanError if @p stmt's table does not exist, or if
     *         @p stmt's column does not exist in the table's schema.
     */
    std::unique_ptr<PlanNode> plan_create_index(const CreateIndexStatement& stmt);

    /**
     * @brief Builds the plan tree for a DROP TABLE statement.
     *
     * Produces a single DropTablePlanNode leaf carrying @p stmt's table
     * name.
     *
     * @param stmt The DROP TABLE statement to plan.
     *
     * @return The resulting DropTablePlanNode, as a PlanNode root.
     *
     * @throws PlanError if @p stmt's table does not exist.
     */
    std::unique_ptr<PlanNode> plan_drop_table(const DropTableStatement& stmt);

    /**
     * @brief Builds the plan tree for a DROP INDEX statement.
     *
     * Produces a single DropIndexPlanNode leaf carrying @p stmt's index
     * name. Unlike plan_drop_table(), this does not validate the index's
     * existence against the Catalog - Catalog::drop_index() is already
     * documented as a silent no-op for a missing index (consistent with
     * DROP TABLE semantics elsewhere in this codebase), so there is no
     * Catalog-lookup failure mode to surface as a PlanError here.
     *
     * @param stmt The DROP INDEX statement to plan.
     *
     * @return The resulting DropIndexPlanNode, as a PlanNode root.
     */
    std::unique_ptr<PlanNode> plan_drop_index(const DropIndexStatement& stmt);

    /**
     * @brief Looks up @p table_name in the Catalog or throws PlanError.
     *
     * Centralizes the "table not found" check so every plan_* method can
     * call this instead of repeating the nullptr check + error message.
     *
     * @param table_name Name of the table to resolve.
     *
     * @return A non-owning pointer to the table's TableInfo. Valid for as
     *         long as the Catalog itself (see Catalog::get_table).
     *
     * @throws PlanError if no table named @p table_name exists.
     */
    TableInfo* resolve_table(const std::string& table_name) const;

    /**
     * @brief Verifies that @p column_name exists in @p schema, or throws.
     *
     * @param schema The schema to search.
     * @param column_name Name of the column that must exist in @p schema.
     * @param table_name Name of the table @p schema belongs to, used only
     *        to produce a clear error message.
     *
     * @throws PlanError if no column named @p column_name exists in
     *         @p schema.
     */
    void check_column_exists(const Schema& schema, const std::string& column_name,
                              const std::string& table_name) const;

    /**
     * @brief Builds the output Schema for a Projection over @p column_names.
     *
     * Copies each named column's Column entry (in @p column_names order)
     * from @p full_schema into a new Schema.
     *
     * @param full_schema The schema to copy columns from (typically the
     *        scanned table's full schema).
     * @param column_names Names of the columns to include, in projection
     *        order.
     * @param table_name Name of the table @p full_schema belongs to, used
     *        only to produce a clear error message.
     *
     * @return A new Schema containing exactly the columns named in
     *         @p column_names, in that order.
     *
     * @throws PlanError if any name in @p column_names is not a column of
     *         @p full_schema (via check_column_exists).
     */
    Schema build_projection_schema(const Schema& full_schema,
                                    const std::vector<std::string>& column_names,
                                    const std::string& table_name) const;
};

}  // namespace minidb
