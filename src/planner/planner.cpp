#include "planner/planner.hpp"

#include <algorithm>
#include <set>
#include <utility>

/**
 * @file planner.cpp
 * @brief Implementation of PlanError and Planner (Module 8: Query Planner).
 *
 * Converts an AST Stmt (Module 7) into an unoptimized physical PlanNode tree
 * (see plan_node.hpp), resolving table/column names against the Catalog and
 * raising PlanError on any semantic mismatch. No optimization (predicate
 * push-down, index selection, etc.) happens here — that is Module 8's
 * Optimizer, a separate class.
 */

namespace minidb {

// ===========================================================================
// PlanError
// ===========================================================================

PlanError::PlanError(const std::string& message) : std::runtime_error(message) {}

// ===========================================================================
// File-local helpers
// ===========================================================================

namespace {

/**
 * @brief Deep-clones an Expr tree.
 *
 * WHY this function exists: Planner::plan() and all plan_* helpers receive
 * their Stmt by const reference, but the PlanNode tree being built owns its
 * own std::unique_ptr<Expr> fields (e.g. FilterPlanNode::predicate,
 * InsertPlanNode::values, Assignment::value). A unique_ptr<Expr> cannot be
 * moved out of a const-qualified AST node, so the only way to transplant an
 * expression from the (borrowed, const) input statement into the (owned)
 * output plan node is to allocate a brand-new, independent copy of it.
 *
 * @param expr The expression tree to clone.
 *
 * @return A newly allocated deep copy of @p expr, with its own ownership of
 *         every descendant node.
 *
 * @throws PlanError if @p expr's kind() is not one of the four enumerators
 *         currently defined by ExprKind (should be unreachable in practice).
 */
std::unique_ptr<Expr> clone_expr(const Expr& expr) {
    switch (expr.kind()) {
        case ExprKind::Literal: {
            const auto& lit = static_cast<const LiteralExpr&>(expr);
            // Value is a copyable type (see value.hpp), so a plain copy of
            // the wrapped value is sufficient — no deep clone needed here.
            return std::make_unique<LiteralExpr>(lit.value);
        }
        case ExprKind::ColumnRef: {
            const auto& col = static_cast<const ColumnRefExpr&>(expr);
            return std::make_unique<ColumnRefExpr>(col.table_name, col.column_name);
        }
        case ExprKind::Binary: {
            const auto& bin = static_cast<const BinaryExpr&>(expr);
            // Recurse into both operands so the entire subtree is
            // independently owned by the clone.
            return std::make_unique<BinaryExpr>(clone_expr(*bin.left), bin.op, clone_expr(*bin.right));
        }
        case ExprKind::Unary: {
            const auto& un = static_cast<const UnaryExpr&>(expr);
            return std::make_unique<UnaryExpr>(un.op, clone_expr(*un.operand));
        }
        case ExprKind::Aggregate: {
            // Reachable since HAVING's having_clause tree may legitimately
            // contain an AggregateExpr node anywhere a sub-expression is
            // expected (e.g. `HAVING COUNT(*) > 5`) - plan_having() (below,
            // in the SELECT-aggregate-path anonymous namespace) clones the
            // ENTIRE having_clause tree via this function before walking it
            // to collect having_aggregates/having_aggregate_nodes, so this
            // case must produce a real, independently-owned clone rather
            // than throwing. argument's own clone_expr() call recurses
            // exactly like Binary/Unary's children do.
            const auto& agg = static_cast<const AggregateExpr&>(expr);
            std::unique_ptr<Expr> cloned_argument = agg.is_count_star ? nullptr : clone_expr(*agg.argument);
            return std::make_unique<AggregateExpr>(agg.func, agg.is_count_star, agg.distinct,
                                                    std::move(cloned_argument));
        }
    }
    // Unreachable as long as ExprKind's enumerator list (ast.hpp) stays in
    // sync with the cases above; kept to silence -Wreturn-type and to fail
    // loudly instead of invoking undefined behavior if a new ExprKind is
    // ever added without updating this function.
    throw PlanError("internal error: unknown ExprKind in clone_expr");
}

/**
 * @brief Returns true iff @p node's tree contains an AggregateExpr node
 *        anywhere (including @p node itself).
 *
 * Used to reject a WHERE clause that references an aggregate function: a
 * WHERE predicate runs per-row during the scan, before any aggregation could
 * have happened, so an aggregate there is never meaningful (unlike HAVING,
 * which runs after aggregation - see SelectStatement::having_clause's docs).
 * Declared in this (the first) anonymous namespace, alongside clone_expr(),
 * rather than the second one further down (where the HAVING-specific
 * aggregate-spec-building helpers live), since Planner::plan_select() calls
 * this before any of those helpers are declared in this translation unit.
 *
 * @param node The expression tree to search.
 *
 * @return true if @p node or any descendant is an AggregateExpr.
 */
bool contains_aggregate(const Expr& node) {
    switch (node.kind()) {
        case ExprKind::Literal:
        case ExprKind::ColumnRef:
            return false;
        case ExprKind::Binary: {
            const auto& bin = static_cast<const BinaryExpr&>(node);
            return contains_aggregate(*bin.left) || contains_aggregate(*bin.right);
        }
        case ExprKind::Unary:
            return contains_aggregate(*static_cast<const UnaryExpr&>(node).operand);
        case ExprKind::Aggregate:
            return true;
    }
    // Unreachable as long as ExprKind's enumerator list (ast.hpp) stays in
    // sync with the cases above; kept to silence -Wreturn-type.
    throw PlanError("internal error: unknown ExprKind in contains_aggregate");
}

}  // namespace

// ===========================================================================
// Planner construction
// ===========================================================================

Planner::Planner(Catalog* catalog) : catalog_(catalog) {}

// ===========================================================================
// Name resolution helpers
// ===========================================================================

TableInfo* Planner::resolve_table(const std::string& table_name) const {
    TableInfo* info = catalog_->get_table(table_name);
    if (info == nullptr) {
        throw PlanError("table '" + table_name + "' does not exist");
    }
    return info;
}

void Planner::check_column_exists(const Schema& schema, const std::string& column_name,
                                   const std::string& table_name) const {
    for (const Column& column : schema.columns) {
        if (column.name == column_name) {
            return;
        }
    }
    throw PlanError("column '" + column_name + "' does not exist in table '" + table_name + "'");
}

Schema Planner::build_projection_schema(const Schema& full_schema,
                                         const std::vector<std::string>& column_names,
                                         const std::string& table_name) const {
    std::vector<Column> projected;
    projected.reserve(column_names.size());
    for (const std::string& name : column_names) {
        // Throws PlanError if `name` is not a column of full_schema — this
        // both validates the projection list and guarantees the linear scan
        // below always finds a match.
        check_column_exists(full_schema, name, table_name);
        for (const Column& column : full_schema.columns) {
            if (column.name == name) {
                projected.push_back(column);
                break;
            }
        }
    }
    return Schema(std::move(projected));
}

// ===========================================================================
// Top-level dispatch
// ===========================================================================

std::unique_ptr<PlanNode> Planner::plan(const Stmt& stmt) {
    switch (stmt.kind()) {
        case StmtKind::Select:
            return plan_select(static_cast<const SelectStatement&>(stmt));
        case StmtKind::Insert:
            return plan_insert(static_cast<const InsertStatement&>(stmt));
        case StmtKind::Update:
            return plan_update(static_cast<const UpdateStatement&>(stmt));
        case StmtKind::Delete:
            return plan_delete(static_cast<const DeleteStatement&>(stmt));
        case StmtKind::CreateTable:
            return plan_create_table(static_cast<const CreateTableStatement&>(stmt));
        case StmtKind::DropTable:
            return plan_drop_table(static_cast<const DropTableStatement&>(stmt));
        case StmtKind::CreateIndex:
            return plan_create_index(static_cast<const CreateIndexStatement&>(stmt));
        case StmtKind::DropIndex:
            return plan_drop_index(static_cast<const DropIndexStatement&>(stmt));
        case StmtKind::Begin:
        case StmtKind::Commit:
        case StmtKind::Rollback:
        case StmtKind::Savepoint:
        case StmtKind::ReleaseSavepoint:
        case StmtKind::RollbackToSavepoint:
            // Unreachable through ExecutorEngine::run(), which recognizes
            // these StmtKinds immediately after parsing and handles them
            // directly (see executor_engine.hpp/cpp) - they never reach the
            // Planner in practice, since a transaction-control statement
            // references no table and has nothing to plan. Kept as an
            // explicit, throwing case (rather than omitting it and relying
            // on the trailing throw below) so this switch stays exhaustive
            // against StmtKind with no -Wswitch warning.
            throw PlanError("internal error: transaction-control statement reached the Planner");
    }
    // Unreachable if StmtKind's enumerator list (ast.hpp) stays in sync with
    // the cases above; kept to silence -Wreturn-type.
    throw PlanError("internal error: unknown StmtKind in Planner::plan");
}

// ===========================================================================
// SELECT
// ===========================================================================

std::unique_ptr<PlanNode> Planner::plan_select(const SelectStatement& stmt) {
    // Dispatch order matters: group_by is checked FIRST, since a grouped
    // query's select_items may itself contain aggregate entries, which
    // would otherwise look like the whole-table aggregate case below.
    if (!stmt.group_by.empty()) {
        return plan_select_group_by(stmt);
    }

    if (!stmt.select_star &&
        std::any_of(stmt.select_items.begin(), stmt.select_items.end(),
                    [](const SelectItem& item) { return item.item_kind == SelectItemKind::Aggregate; })) {
        return plan_select_aggregate(stmt);
    }

    // Neither GROUP BY nor any aggregate in the SELECT list - the ordinary,
    // non-aggregate, non-grouped path. HAVING has no defined meaning here
    // (see SelectStatement::having_clause's docs), so reject it up front,
    // before building any of the plan tree below.
    if (stmt.having_clause) {
        throw PlanError("HAVING requires GROUP BY or an aggregate function in the SELECT list");
    }

    TableInfo* table_info = resolve_table(stmt.table);
    const Schema& full_schema = table_info->schema;

    // 1. SeqScan is always the innermost (leaf) node. Schema's copy
    //    constructor is implicit (no user-declared special members in
    //    Schema/Column prevent it), so passing full_schema by value here
    //    copies it — the live Catalog Schema itself is never touched.
    std::unique_ptr<PlanNode> node = std::make_unique<SeqScanPlanNode>(full_schema, stmt.table);

    // 2. Filter, if a WHERE clause is present. Validate referenced columns
    //    lazily is not done here — column existence in WHERE/ORDER BY is not
    //    separately enforced beyond what the executor would need; the AST
    //    does not give us a structured column list to walk for WHERE, so we
    //    rely on the executor to resolve ColumnRefExpr names at run time, as
    //    documented by plan_node.hpp/ast.hpp's resolution model. An aggregate
    //    function call inside WHERE, however, IS rejected here - a WHERE
    //    predicate runs per-row during the scan, before any aggregation
    //    could have happened, so an aggregate there is never meaningful.
    if (stmt.where_clause) {
        if (contains_aggregate(*stmt.where_clause)) {
            throw PlanError("aggregate functions are not allowed in WHERE");
        }
        Schema schema_copy = node->output_schema;
        auto filter = std::make_unique<FilterPlanNode>(std::move(schema_copy), clone_expr(*stmt.where_clause));
        filter->children.push_back(std::move(node));
        node = std::move(filter);
    }

    // 3. Sort, if an ORDER BY clause is present. OrderByClause is a plain
    //    copyable struct, so the vector is copied directly.
    if (!stmt.order_by.empty()) {
        Schema schema_copy = node->output_schema;
        auto sort = std::make_unique<SortPlanNode>(std::move(schema_copy), stmt.order_by);
        sort->children.push_back(std::move(node));
        node = std::move(sort);
    }

    // 4. Projection, unless this is SELECT * (per plan_node.hpp's documented
    //    convention: no ProjectionPlanNode is emitted for SELECT *, since
    //    the scan's own output_schema already matches the caller's request).
    //    Projected against full_schema (the original table schema) rather
    //    than node->output_schema, since Filter/Sort both pass the full row
    //    shape through unchanged — full_schema is always correct here.
    if (!stmt.select_star) {
        // Every select_items entry here is guaranteed SelectItemKind::Column
        // - the any_of() check above already ruled out an Aggregate entry
        // reaching this branch - so a simple filter-and-extract is safe.
        std::vector<std::string> column_names;
        column_names.reserve(stmt.select_items.size());
        for (const SelectItem& item : stmt.select_items) {
            if (item.item_kind == SelectItemKind::Column) {
                column_names.push_back(item.column_name);
            }
        }

        Schema proj_schema = build_projection_schema(full_schema, column_names, stmt.table);
        auto proj = std::make_unique<ProjectionPlanNode>(std::move(proj_schema), column_names);
        proj->children.push_back(std::move(node));
        node = std::move(proj);
    }

    // 5. Limit/Offset, outermost, if either was specified.
    if (stmt.limit != -1 || stmt.offset != -1) {
        Schema schema_copy = node->output_schema;
        auto limit = std::make_unique<LimitPlanNode>(std::move(schema_copy), stmt.limit, stmt.offset);
        limit->children.push_back(std::move(node));
        node = std::move(limit);
    }

    return node;
}

// ===========================================================================
// SELECT (aggregate path)
// ===========================================================================

namespace {

/**
 * @brief Renders an AggregateExpr's uppercase function name, e.g. "COUNT".
 *
 * WHY a free function rather than inline at each call site: display_name
 * construction needs this prefix in three different branches below
 * (COUNT(*), the DISTINCT form, and the plain form) - factoring it out
 * avoids repeating the same switch three times.
 *
 * @param func The aggregate function to name.
 *
 * @return The function's canonical uppercase SQL name.
 */
std::string aggregate_func_name(AggregateFunc func) {
    switch (func) {
        case AggregateFunc::Count: return "COUNT";
        case AggregateFunc::Sum:   return "SUM";
        case AggregateFunc::Avg:   return "AVG";
        case AggregateFunc::Min:   return "MIN";
        case AggregateFunc::Max:   return "MAX";
    }
    throw PlanError("internal error: unknown AggregateFunc");
}

/**
 * @brief Returns true iff @p type is one of the four numeric types SUM/AVG
 *        accept (INTEGER, BIGINT, FLOAT, DOUBLE).
 *
 * @param type The TypeId to check.
 *
 * @return true if @p type is numeric in the sense SUM/AVG require.
 */
bool is_numeric_type(TypeId type) {
    return type == TypeId::INTEGER || type == TypeId::BIGINT ||
           type == TypeId::FLOAT || type == TypeId::DOUBLE;
}

/**
 * @brief Verifies that @p column_name exists in @p schema, or throws.
 *
 * WHY a free function duplicating Planner::check_column_exists() rather
 * than calling it directly: build_aggregate_spec() below is itself a free
 * function (not a Planner member - see its own WHY comment), since
 * planner.hpp's class declaration is frozen and has no slot reserved for
 * a new private member. A free function cannot call a private Planner
 * method, so this tiny linear-scan check is duplicated here instead of
 * shared - the same tradeoff Planner::build_projection_schema() already
 * makes by calling the member version inline.
 *
 * @param schema The schema to search.
 * @param column_name Name of the column that must exist in @p schema.
 * @param table_name Name of the table @p schema belongs to, used only to
 *        produce a clear error message.
 *
 * @throws PlanError if no column named @p column_name exists in @p schema.
 */
void check_column_exists_or_throw(const Schema& schema, const std::string& column_name,
                                   const std::string& table_name) {
    for (const Column& column : schema.columns) {
        if (column.name == column_name) {
            return;
        }
    }
    throw PlanError("column '" + column_name + "' does not exist in table '" + table_name + "'");
}

/**
 * @brief Bundles one AggregateSpec together with its output Column - the
 *        return type of build_aggregate_spec() below.
 */
struct AggregateSpecAndColumn {
    AggregateSpec spec;
    Column column;
};

/**
 * @brief Builds one AggregateSpec (and its output Column) from an
 *        AggregateExpr, validated against @p schema.
 *
 * WHY a free function rather than a Planner method: Planner::
 * plan_select_aggregate() and Planner::plan_select_group_by() both need
 * this EXACT same logic - clone the argument via clone_expr(), resolve
 * column existence + the SUM/AVG numeric-type gate if the argument is a
 * bare ColumnRefExpr, determine the output TypeId per the rules
 * established for whole-table aggregates, and render display_name -
 * "shared, not duplicated" between the two call sites (per
 * Planner::plan_select_group_by()'s own doc comment in planner.hpp).
 * Since planner.hpp's class declaration is frozen with no reserved slot
 * for a new private member, the shared logic lives here instead, as a
 * free function in this translation unit, taking exactly the inputs a
 * Planner method would have used (schema + table name) rather than the
 * Planner instance itself - it needs no other Planner state.
 *
 * @param expr The aggregate function call to build a spec for.
 * @param schema The table's full schema, for resolving @p expr's argument.
 * @param table_name Name of the table @p schema belongs to, used only for
 *        error messages.
 *
 * @return The built AggregateSpec and its corresponding output Column.
 *
 * @throws PlanError if @p expr's argument references a column that does
 *         not exist in @p schema, or if SUM/AVG is applied to a
 *         non-numeric column.
 */
AggregateSpecAndColumn build_aggregate_spec(const AggregateExpr& expr, const Schema& schema,
                                             const std::string& table_name) {
    AggregateSpec spec;
    spec.func = expr.func;
    spec.is_count_star = expr.is_count_star;
    spec.distinct = expr.distinct;
    spec.argument = expr.is_count_star ? nullptr : clone_expr(*expr.argument);

    // Only a bare ColumnRefExpr argument is resolved against the schema
    // ahead of time - any other expression shape (e.g. a LiteralExpr) is
    // type-checked the same way a WHERE clause expression already is, by
    // evaluation-time failure rather than ahead-of-time validation, since
    // this engine has no arithmetic operators to build a more complex
    // argument out of today.
    //
    // resolved_column is non-null iff the argument is a bare ColumnRefExpr
    // that resolved successfully - used below both for display_name
    // rendering and for the output type/length decision, computed exactly
    // once per spec rather than re-scanning the schema for each separate
    // purpose.
    const Column* resolved_column = nullptr;
    bool table_qualified = false;

    if (!expr.is_count_star && expr.argument->kind() == ExprKind::ColumnRef) {
        const auto& col_ref = static_cast<const ColumnRefExpr&>(*expr.argument);
        check_column_exists_or_throw(schema, col_ref.column_name, table_name);

        for (const Column& column : schema.columns) {
            if (column.name == col_ref.column_name) {
                resolved_column = &column;
                break;
            }
        }

        if ((spec.func == AggregateFunc::Sum || spec.func == AggregateFunc::Avg) &&
            !is_numeric_type(resolved_column->type)) {
            throw PlanError(aggregate_func_name(spec.func) +
                             " requires a numeric column (INTEGER/BIGINT/FLOAT/DOUBLE), but '" +
                             col_ref.column_name + "' is not");
        }

        table_qualified = !col_ref.table_name.empty();
    }

    // Render display_name literally as written, e.g. "COUNT(*)",
    // "AVG(salary)", "COUNT(DISTINCT dept)". This is cosmetic only - it
    // is never parsed back, only shown as the output column's name.
    std::string rendered;
    if (expr.is_count_star) {
        rendered = "COUNT(*)";
    } else {
        std::string arg_text;
        if (resolved_column != nullptr) {
            arg_text = table_qualified
                           ? (static_cast<const ColumnRefExpr&>(*expr.argument).table_name + "." + resolved_column->name)
                           : resolved_column->name;
        } else {
            // Non-ColumnRefExpr argument shape (e.g. a LiteralExpr) -
            // no general expression-to-SQL-text renderer is needed for
            // this phase, so a simple placeholder is used instead.
            arg_text = "...";
        }
        rendered = aggregate_func_name(spec.func) + "(" + (spec.distinct ? "DISTINCT " : "") + arg_text + ")";
    }
    spec.display_name = rendered;

    // Determine the OUTPUT TypeId for this spec's result column. The
    // AggregateExecutor/GroupAggregateExecutor reads this back from
    // output_schema rather than re-deriving it, so it must be decided
    // here, once, by the Planner.
    Column output_column = Column(rendered, TypeId::BIGINT, /*nullable=*/true, /*primary_key=*/false);
    switch (spec.func) {
        case AggregateFunc::Count:
            output_column = Column(rendered, TypeId::BIGINT, /*nullable=*/true, /*primary_key=*/false);
            break;
        case AggregateFunc::Sum: {
            // Only INTEGER/BIGINT widen the result to BIGINT; FLOAT/
            // DOUBLE (already gated above to one of the four numeric
            // types) and any statically-undetermined argument widen to
            // DOUBLE.
            const bool is_integral = resolved_column != nullptr &&
                                      (resolved_column->type == TypeId::INTEGER ||
                                       resolved_column->type == TypeId::BIGINT);
            output_column = Column(rendered, is_integral ? TypeId::BIGINT : TypeId::DOUBLE,
                                    /*nullable=*/true, /*primary_key=*/false);
            break;
        }
        case AggregateFunc::Avg:
            output_column = Column(rendered, TypeId::DOUBLE, /*nullable=*/true, /*primary_key=*/false);
            break;
        case AggregateFunc::Min:
        case AggregateFunc::Max:
            // Exactly the argument's resolved type - no gating beyond
            // "the column must exist"; an inherently incomparable type
            // fails later at runtime in compare_values(), exactly like
            // a WHERE-clause comparison already does.
            if (resolved_column != nullptr && resolved_column->type == TypeId::VARCHAR) {
                // VARCHAR needs an explicit length, taken directly from
                // the source column (already validated to exist above),
                // matching build_projection_schema()'s own approach of
                // copying the original Column rather than re-deriving one.
                output_column = Column(rendered, resolved_column->length, /*nullable=*/true,
                                        /*primary_key=*/false);
            } else if (resolved_column != nullptr) {
                output_column = Column(rendered, resolved_column->type, /*nullable=*/true, /*primary_key=*/false);
            } else {
                // Non-ColumnRefExpr argument shape: the type cannot be
                // statically determined ahead of time - default to
                // DOUBLE (an arbitrary but harmless placeholder, since
                // only ColumnRefExpr/LiteralExpr arguments are
                // reachable here today, and a LiteralExpr's own type
                // could be read directly, but no such case is exercised
                // by this phase's grammar in practice for MIN/MAX).
                output_column = Column(rendered, TypeId::DOUBLE, /*nullable=*/true, /*primary_key=*/false);
            }
            break;
    }

    return AggregateSpecAndColumn{std::move(spec), std::move(output_column)};
}

/**
 * @brief Bundles the three HAVING-related fields AggregatePlanNode/
 *        GroupAggregatePlanNode both carry - the return type of
 *        collect_having_aggregates() below.
 */
struct HavingPlan {
    std::unique_ptr<Expr> having_predicate;
    std::vector<AggregateSpec> having_aggregates;
    std::vector<const AggregateExpr*> having_aggregate_nodes;
};

/**
 * @brief Recursively walks @p node (a node INSIDE the tree owned by
 *        @p having_plan->having_predicate) collecting one AggregateSpec
 *        per AggregateExpr encountered, in encounter order.
 *
 * WHY a separate walk from build_aggregate_spec() rather than extending it:
 * build_aggregate_spec() converts exactly one already-located AggregateExpr
 * into a spec; this function's job is locating every AggregateExpr inside an
 * arbitrary boolean expression tree (HAVING may nest one beneath AND/OR/NOT,
 * e.g. `HAVING COUNT(*) > 5 AND dept = 'eng'`), then delegating the actual
 * spec construction to build_aggregate_spec() so the column-resolution/
 * SUM-AVG-numeric-gate/display_name logic is never duplicated.
 *
 * A ColumnRefExpr or LiteralExpr leaf needs no recursion (neither can contain
 * a nested AggregateExpr) - HAVING's plain ColumnRefExpr references (e.g.
 * `HAVING dept = 'eng'`) are intentionally left unresolved here; they are
 * resolved later, at execution time, against the group's representative row
 * (see SelectStatement::having_clause's and plan_select_group_by()'s docs).
 *
 * @param node The expression node to walk - the first call passes the root
 *        of the cloned having_predicate tree; recursive calls pass its
 *        descendants.
 * @param schema The table's full schema, forwarded to build_aggregate_spec()
 *        for resolving any AggregateExpr's argument found.
 * @param table_name Name of the table @p schema belongs to, forwarded to
 *        build_aggregate_spec() for error messages.
 * @param having_aggregates Appended to, in encounter order, with one
 *        AggregateSpec per AggregateExpr node found.
 * @param having_aggregate_nodes Appended to in lockstep with @p
 *        having_aggregates - having_aggregate_nodes[i] is the pointer to the
 *        AggregateExpr node (within the CLONED tree, not the original AST)
 *        that produced having_aggregates[i].
 *
 * @throws PlanError if any AggregateExpr's argument references a column that
 *         does not exist in @p schema, or if SUM/AVG is applied to a
 *         non-numeric column (via build_aggregate_spec()).
 */
void collect_having_aggregates(const Expr& node, const Schema& schema, const std::string& table_name,
                                std::vector<AggregateSpec>& having_aggregates,
                                std::vector<const AggregateExpr*>& having_aggregate_nodes) {
    switch (node.kind()) {
        case ExprKind::Literal:
        case ExprKind::ColumnRef:
            // Neither can contain a nested AggregateExpr - nothing to do.
            return;
        case ExprKind::Binary: {
            const auto& bin = static_cast<const BinaryExpr&>(node);
            collect_having_aggregates(*bin.left, schema, table_name, having_aggregates, having_aggregate_nodes);
            collect_having_aggregates(*bin.right, schema, table_name, having_aggregates, having_aggregate_nodes);
            return;
        }
        case ExprKind::Unary: {
            const auto& un = static_cast<const UnaryExpr&>(node);
            collect_having_aggregates(*un.operand, schema, table_name, having_aggregates, having_aggregate_nodes);
            return;
        }
        case ExprKind::Aggregate: {
            const auto& agg_expr = static_cast<const AggregateExpr&>(node);
            AggregateSpecAndColumn built = build_aggregate_spec(agg_expr, schema, table_name);
            having_aggregates.push_back(std::move(built.spec));
            having_aggregate_nodes.push_back(&agg_expr);
            return;
        }
    }
    // Unreachable as long as ExprKind's enumerator list (ast.hpp) stays in
    // sync with the cases above; kept to silence -Wreturn-type.
    throw PlanError("internal error: unknown ExprKind in collect_having_aggregates");
}

/**
 * @brief Clones @p having_clause and collects every AggregateExpr node it
 *        contains into a HavingPlan, ready to be assigned onto an
 *        AggregatePlanNode/GroupAggregatePlanNode's three HAVING fields.
 *
 * @param having_clause The (un-cloned, AST-owned) HAVING expression to plan.
 * @param schema The table's full schema, for resolving each AggregateExpr's
 *        argument.
 * @param table_name Name of the table @p schema belongs to, for error
 *        messages.
 *
 * @return A HavingPlan whose having_predicate is an independent clone of
 *         @p having_clause, and whose having_aggregates/having_aggregate_nodes
 *         describe every AggregateExpr found inside that SAME clone (not the
 *         original @p having_clause) - the pointers in having_aggregate_nodes
 *         are only valid for as long as having_predicate itself is owned.
 *
 * @throws PlanError if any AggregateExpr's argument references a column that
 *         does not exist in @p schema, or if SUM/AVG is applied to a
 *         non-numeric column.
 */
HavingPlan plan_having(const Expr& having_clause, const Schema& schema, const std::string& table_name) {
    HavingPlan result;
    result.having_predicate = clone_expr(having_clause);
    collect_having_aggregates(*result.having_predicate, schema, table_name, result.having_aggregates,
                               result.having_aggregate_nodes);
    return result;
}

}  // namespace

std::unique_ptr<PlanNode> Planner::plan_select_aggregate(const SelectStatement& stmt) {
    TableInfo* table_info = resolve_table(stmt.table);
    const Schema& full_schema = table_info->schema;

    // With no GROUP BY, an aggregate query always produces exactly one
    // result row, for which ORDER BY/LIMIT/OFFSET are meaningless.
    if (!stmt.order_by.empty() || stmt.limit != -1 || stmt.offset != -1) {
        throw PlanError("ORDER BY/LIMIT/OFFSET are not supported with aggregate queries yet");
    }

    if (stmt.select_star) {
        throw PlanError("a query with aggregate functions cannot also select a plain column without GROUP BY");
    }

    // 1. SeqScan is always the innermost (leaf) node, exactly like the
    //    ordinary path above.
    std::unique_ptr<PlanNode> node = std::make_unique<SeqScanPlanNode>(full_schema, stmt.table);

    // 2. Filter, if a WHERE clause is present - aggregates are computed over
    //    already-filtered rows, never the other way around. An aggregate
    //    function call inside WHERE is rejected (see plan_select()'s
    //    matching comment for why).
    if (stmt.where_clause) {
        if (contains_aggregate(*stmt.where_clause)) {
            throw PlanError("aggregate functions are not allowed in WHERE");
        }
        Schema schema_copy = node->output_schema;
        auto filter = std::make_unique<FilterPlanNode>(std::move(schema_copy), clone_expr(*stmt.where_clause));
        filter->children.push_back(std::move(node));
        node = std::move(filter);
    }

    // 3. Build one AggregateSpec (and its output Column) per select_items
    //    entry, via the helper shared with plan_select_group_by(). A plain
    //    column item cannot appear here - without GROUP BY there is no
    //    well-defined per-row value for it, checked per-item (rather than
    //    via a single "stmt.columns non-empty" check, now that columns and
    //    aggregates share one interleaved vector).
    std::vector<AggregateSpec> specs;
    specs.reserve(stmt.select_items.size());
    std::vector<Column> output_columns;
    output_columns.reserve(stmt.select_items.size());

    for (const SelectItem& item : stmt.select_items) {
        if (item.item_kind != SelectItemKind::Aggregate) {
            throw PlanError("a query with aggregate functions cannot also select a plain column without GROUP BY");
        }

        AggregateSpecAndColumn built = build_aggregate_spec(*item.aggregate, full_schema, stmt.table);
        output_columns.push_back(std::move(built.column));
        specs.push_back(std::move(built.spec));
    }

    Schema output_schema(std::move(output_columns));

    auto agg_node = std::make_unique<AggregatePlanNode>(std::move(output_schema), std::move(specs));

    // HAVING, if present: clone the clause, collect every AggregateExpr it
    // references (independently of, and not deduplicated against, `specs`
    // above - see AggregatePlanNode's "HAVING" docs for why), and assign all
    // three fields directly (they default to null/empty for a HAVING-less
    // query).
    if (stmt.having_clause) {
        HavingPlan having = plan_having(*stmt.having_clause, full_schema, stmt.table);
        agg_node->having_predicate = std::move(having.having_predicate);
        agg_node->having_aggregates = std::move(having.having_aggregates);
        agg_node->having_aggregate_nodes = std::move(having.having_aggregate_nodes);
    }

    agg_node->children.push_back(std::move(node));
    return agg_node;
}

// ===========================================================================
// SELECT (grouped aggregate path)
// ===========================================================================

std::unique_ptr<PlanNode> Planner::plan_select_group_by(const SelectStatement& stmt) {
    TableInfo* table_info = resolve_table(stmt.table);
    const Schema& full_schema = table_info->schema;

    if (stmt.select_star) {
        throw PlanError("SELECT * cannot be combined with GROUP BY");
    }

    // Every GROUP BY column name must exist in the table's schema.
    for (const std::string& group_col : stmt.group_by) {
        check_column_exists(full_schema, group_col, stmt.table);
    }

    // 1. SeqScan is always the innermost (leaf) node, exactly like the other
    //    two SELECT paths.
    std::unique_ptr<PlanNode> node = std::make_unique<SeqScanPlanNode>(full_schema, stmt.table);

    // 2. Filter, if a WHERE clause is present - grouping/aggregation both
    //    happen over already-filtered rows, never the other way around. An
    //    aggregate function call inside WHERE is rejected (see
    //    plan_select()'s matching comment for why).
    if (stmt.where_clause) {
        if (contains_aggregate(*stmt.where_clause)) {
            throw PlanError("aggregate functions are not allowed in WHERE");
        }
        Schema schema_copy = node->output_schema;
        auto filter = std::make_unique<FilterPlanNode>(std::move(schema_copy), clone_expr(*stmt.where_clause));
        filter->children.push_back(std::move(node));
        node = std::move(filter);
    }

    // 3. Build one GroupSelectItem per select_items entry, in order: a plain
    //    column item must itself be a grouping key (every row in a group
    //    agrees on that value by definition of grouping - see
    //    GroupAggregatePlanNode's docs), and an aggregate item is built via
    //    the SAME build_aggregate_spec() helper plan_select_aggregate() uses
    //    - shared, not duplicated, so the two paths can never silently drift
    //    apart on the column-resolution/SUM-AVG-numeric-gate/display_name
    //    rules.
    std::vector<GroupSelectItem> group_items;
    group_items.reserve(stmt.select_items.size());
    std::vector<Column> output_columns;
    output_columns.reserve(stmt.select_items.size());

    for (const SelectItem& item : stmt.select_items) {
        if (item.item_kind == SelectItemKind::Column) {
            const bool is_grouping_key =
                std::find(stmt.group_by.begin(), stmt.group_by.end(), item.column_name) != stmt.group_by.end();
            if (!is_grouping_key) {
                throw PlanError("column '" + item.column_name +
                                 "' must appear in GROUP BY clause or be used in an aggregate function");
            }

            GroupSelectItem group_item;
            group_item.is_aggregate = false;
            group_item.column_name = item.column_name;
            group_items.push_back(std::move(group_item));

            // The plain column's output type is the original table
            // column's own type - grouping never changes a column's type,
            // only collapses how many rows share each value.
            for (const Column& column : full_schema.columns) {
                if (column.name == item.column_name) {
                    output_columns.push_back(column);
                    break;
                }
            }
        } else {
            AggregateSpecAndColumn built = build_aggregate_spec(*item.aggregate, full_schema, stmt.table);

            GroupSelectItem group_item;
            group_item.is_aggregate = true;
            group_item.aggregate = std::move(built.spec);
            group_items.push_back(std::move(group_item));

            output_columns.push_back(std::move(built.column));
        }
    }

    Schema output_schema(std::move(output_columns));

    auto group_node =
        std::make_unique<GroupAggregatePlanNode>(output_schema, stmt.group_by, std::move(group_items));

    // HAVING, if present: same approach as plan_select_aggregate() (see its
    // matching comment) - a plain ColumnRefExpr inside having_clause is
    // intentionally left unresolved here (not required to be a GROUP BY
    // key); it is resolved later, at execution time, against each group's
    // representative row - see plan_select_group_by()'s own docs in
    // planner.hpp.
    if (stmt.having_clause) {
        HavingPlan having = plan_having(*stmt.having_clause, full_schema, stmt.table);
        group_node->having_predicate = std::move(having.having_predicate);
        group_node->having_aggregates = std::move(having.having_aggregates);
        group_node->having_aggregate_nodes = std::move(having.having_aggregate_nodes);
    }

    group_node->children.push_back(std::move(node));
    node = std::move(group_node);

    // 4. Sort, if an ORDER BY clause is present. Unlike the ordinary SELECT
    //    path, a sort key here must be one of the grouped OUTPUT's own
    //    columns (not the original table schema) - grouping has already
    //    collapsed the row shape by the time Sort would run, so any column
    //    dropped by grouping/aggregation is simply no longer available to
    //    sort by.
    if (!stmt.order_by.empty()) {
        for (const OrderByClause& key : stmt.order_by) {
            check_column_exists(output_schema, key.column, stmt.table);
        }
        Schema schema_copy = node->output_schema;
        auto sort = std::make_unique<SortPlanNode>(std::move(schema_copy), stmt.order_by);
        sort->children.push_back(std::move(node));
        node = std::move(sort);
    }

    // 5. Limit/Offset, outermost, if either was specified - meaningful here
    //    (unlike the whole-table aggregate path) since a grouped query can
    //    produce many output rows.
    if (stmt.limit != -1 || stmt.offset != -1) {
        Schema schema_copy = node->output_schema;
        auto limit = std::make_unique<LimitPlanNode>(std::move(schema_copy), stmt.limit, stmt.offset);
        limit->children.push_back(std::move(node));
        node = std::move(limit);
    }

    return node;
}

// ===========================================================================
// INSERT
// ===========================================================================

std::unique_ptr<PlanNode> Planner::plan_insert(const InsertStatement& stmt) {
    TableInfo* table_info = resolve_table(stmt.table);
    const Schema& schema = table_info->schema;

    std::vector<std::string> column_names;

    if (stmt.columns.empty()) {
        // No explicit column list: target columns are the full schema, in
        // declaration order.
        column_names.reserve(schema.columns.size());
        for (const Column& column : schema.columns) {
            column_names.push_back(column.name);
        }
        if (stmt.values.size() != schema.columns.size()) {
            throw PlanError("INSERT into '" + stmt.table + "' has " +
                             std::to_string(stmt.values.size()) + " value(s) but the table has " +
                             std::to_string(schema.columns.size()) + " column(s)");
        }
    } else {
        // Explicit column list: validate each name exists, then validate
        // the value count matches the column count.
        column_names = stmt.columns;
        for (const std::string& name : column_names) {
            check_column_exists(schema, name, stmt.table);
        }
        if (stmt.columns.size() != stmt.values.size()) {
            throw PlanError("INSERT into '" + stmt.table + "' has " +
                             std::to_string(stmt.columns.size()) + " column(s) but " +
                             std::to_string(stmt.values.size()) + " value(s)");
        }
    }

    std::vector<std::unique_ptr<Expr>> cloned_values;
    cloned_values.reserve(stmt.values.size());
    for (const auto& value_expr : stmt.values) {
        cloned_values.push_back(clone_expr(*value_expr));
    }

    return std::make_unique<InsertPlanNode>(stmt.table, std::move(column_names), std::move(cloned_values));
}

// ===========================================================================
// UPDATE
// ===========================================================================

std::unique_ptr<PlanNode> Planner::plan_update(const UpdateStatement& stmt) {
    TableInfo* table_info = resolve_table(stmt.table);

    std::vector<Assignment> new_assignments;
    new_assignments.reserve(stmt.assignments.size());
    for (const Assignment& assignment : stmt.assignments) {
        check_column_exists(table_info->schema, assignment.column, stmt.table);
        new_assignments.emplace_back(assignment.column, clone_expr(*assignment.value));
    }

    std::unique_ptr<Expr> where_clause =
        stmt.where_clause ? clone_expr(*stmt.where_clause) : nullptr;

    return std::make_unique<UpdatePlanNode>(stmt.table, std::move(new_assignments), std::move(where_clause));
}

// ===========================================================================
// DELETE
// ===========================================================================

std::unique_ptr<PlanNode> Planner::plan_delete(const DeleteStatement& stmt) {
    resolve_table(stmt.table);

    std::unique_ptr<Expr> where_clause =
        stmt.where_clause ? clone_expr(*stmt.where_clause) : nullptr;

    return std::make_unique<DeletePlanNode>(stmt.table, std::move(where_clause));
}

// ===========================================================================
// CREATE TABLE
// ===========================================================================

std::unique_ptr<PlanNode> Planner::plan_create_table(const CreateTableStatement& stmt) {
    // Detect duplicate column names within the statement itself. Whether the
    // table name itself already exists in the Catalog is NOT checked here —
    // that is Catalog::create_table's own nullptr-on-duplicate-name policy,
    // applied at execution time.
    std::set<std::string> seen_names;
    for (const ColumnDef& column_def : stmt.columns) {
        if (!seen_names.insert(column_def.name).second) {
            throw PlanError("CREATE TABLE '" + stmt.table + "' declares column '" + column_def.name +
                             "' more than once");
        }
    }

    return std::make_unique<CreateTablePlanNode>(stmt.table, std::vector<ColumnDef>(stmt.columns));
}

// ===========================================================================
// CREATE INDEX
// ===========================================================================

std::unique_ptr<PlanNode> Planner::plan_create_index(const CreateIndexStatement& stmt) {
    TableInfo* table_info = resolve_table(stmt.table);
    check_column_exists(table_info->schema, stmt.column, stmt.table);

    return std::make_unique<CreateIndexPlanNode>(stmt.index_name, stmt.table, stmt.column);
}

// ===========================================================================
// DROP TABLE
// ===========================================================================

std::unique_ptr<PlanNode> Planner::plan_drop_table(const DropTableStatement& stmt) {
    // No IF EXISTS clause exists in this grammar, so dropping a non-existent
    // table is a semantic error.
    resolve_table(stmt.table);

    return std::make_unique<DropTablePlanNode>(stmt.table);
}

// ===========================================================================
// DROP INDEX
// ===========================================================================

std::unique_ptr<PlanNode> Planner::plan_drop_index(const DropIndexStatement& stmt) {
    // Unlike plan_drop_table(), no Catalog lookup is performed here —
    // Catalog::drop_index() is already a documented silent no-op for a
    // missing index name, so there is no failure mode to surface as a
    // PlanError at this stage.
    return std::make_unique<DropIndexPlanNode>(stmt.index_name);
}

}  // namespace minidb
