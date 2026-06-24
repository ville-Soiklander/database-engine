#include "planner/planner.hpp"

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
        case ExprKind::Aggregate:
            // clone_expr() is only ever called on AggregateExpr::argument,
            // which by construction is never itself an AggregateExpr (the
            // parser only ever builds an AggregateExpr directly inside
            // SelectStatement::aggregates, never nested inside another
            // expression) - this case should be unreachable in practice, but
            // must exist so this switch stays exhaustive against ExprKind.
            throw PlanError("an aggregate expression cannot be cloned as a plain expression - this should never happen");
    }
    // Unreachable as long as ExprKind's enumerator list (ast.hpp) stays in
    // sync with the cases above; kept to silence -Wreturn-type and to fail
    // loudly instead of invoking undefined behavior if a new ExprKind is
    // ever added without updating this function.
    throw PlanError("internal error: unknown ExprKind in clone_expr");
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
    if (!stmt.aggregates.empty()) {
        return plan_select_aggregate(stmt);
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
    //    documented by plan_node.hpp/ast.hpp's resolution model.
    if (stmt.where_clause) {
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
        Schema proj_schema = build_projection_schema(full_schema, stmt.columns, stmt.table);
        auto proj = std::make_unique<ProjectionPlanNode>(std::move(proj_schema), stmt.columns);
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

}  // namespace

std::unique_ptr<PlanNode> Planner::plan_select_aggregate(const SelectStatement& stmt) {
    TableInfo* table_info = resolve_table(stmt.table);
    const Schema& full_schema = table_info->schema;

    // A plain column (or SELECT *) cannot appear alongside an aggregate
    // without a GROUP BY to make it well-defined - see SelectStatement::
    // aggregates' docs for the rationale.
    if (stmt.select_star || !stmt.columns.empty()) {
        throw PlanError("a query with aggregate functions cannot also select a plain column without GROUP BY");
    }

    // With no GROUP BY, an aggregate query always produces exactly one
    // result row, for which ORDER BY/LIMIT/OFFSET are meaningless.
    if (!stmt.order_by.empty() || stmt.limit != -1 || stmt.offset != -1) {
        throw PlanError("ORDER BY/LIMIT/OFFSET are not supported with aggregate queries yet");
    }

    // 1. SeqScan is always the innermost (leaf) node, exactly like the
    //    ordinary path above.
    std::unique_ptr<PlanNode> node = std::make_unique<SeqScanPlanNode>(full_schema, stmt.table);

    // 2. Filter, if a WHERE clause is present - aggregates are computed over
    //    already-filtered rows, never the other way around.
    if (stmt.where_clause) {
        Schema schema_copy = node->output_schema;
        auto filter = std::make_unique<FilterPlanNode>(std::move(schema_copy), clone_expr(*stmt.where_clause));
        filter->children.push_back(std::move(node));
        node = std::move(filter);
    }

    // 3. Build one AggregateSpec (and its output Column) per AggregateExpr,
    //    validating column existence and the SUM/AVG numeric-type gate
    //    along the way.
    std::vector<AggregateSpec> specs;
    specs.reserve(stmt.aggregates.size());
    std::vector<Column> output_columns;
    output_columns.reserve(stmt.aggregates.size());

    for (const std::unique_ptr<AggregateExpr>& expr : stmt.aggregates) {
        AggregateSpec spec;
        spec.func = expr->func;
        spec.is_count_star = expr->is_count_star;
        spec.distinct = expr->distinct;
        spec.argument = expr->is_count_star ? nullptr : clone_expr(*expr->argument);

        // Only a bare ColumnRefExpr argument is resolved against the
        // schema ahead of time - any other expression shape (e.g. a
        // LiteralExpr) is type-checked the same way a WHERE clause
        // expression already is, by evaluation-time failure rather than
        // ahead-of-time validation, since this engine has no arithmetic
        // operators to build a more complex argument out of today.
        //
        // resolved_column is non-null iff the argument is a bare
        // ColumnRefExpr that resolved successfully - used below both for
        // display_name rendering and for the output type/length decision,
        // computed exactly once per spec rather than re-scanning the
        // schema for each separate purpose.
        const Column* resolved_column = nullptr;
        bool table_qualified = false;

        if (!expr->is_count_star && expr->argument->kind() == ExprKind::ColumnRef) {
            const auto& col_ref = static_cast<const ColumnRefExpr&>(*expr->argument);
            check_column_exists(full_schema, col_ref.column_name, stmt.table);

            for (const Column& column : full_schema.columns) {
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
        if (expr->is_count_star) {
            rendered = "COUNT(*)";
        } else {
            std::string arg_text;
            if (resolved_column != nullptr) {
                arg_text = table_qualified
                               ? (static_cast<const ColumnRefExpr&>(*expr->argument).table_name + "." + resolved_column->name)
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
        // AggregateExecutor reads this back from output_schema rather than
        // re-deriving it, so it must be decided here, once, by the Planner.
        switch (spec.func) {
            case AggregateFunc::Count:
                output_columns.push_back(Column(rendered, TypeId::BIGINT, /*nullable=*/true, /*primary_key=*/false));
                break;
            case AggregateFunc::Sum: {
                // Only INTEGER/BIGINT widen the result to BIGINT; FLOAT/
                // DOUBLE (already gated above to one of the four numeric
                // types) and any statically-undetermined argument widen to
                // DOUBLE.
                const bool is_integral = resolved_column != nullptr &&
                                          (resolved_column->type == TypeId::INTEGER ||
                                           resolved_column->type == TypeId::BIGINT);
                output_columns.push_back(Column(rendered, is_integral ? TypeId::BIGINT : TypeId::DOUBLE,
                                                 /*nullable=*/true, /*primary_key=*/false));
                break;
            }
            case AggregateFunc::Avg:
                output_columns.push_back(Column(rendered, TypeId::DOUBLE, /*nullable=*/true, /*primary_key=*/false));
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
                    output_columns.push_back(Column(rendered, resolved_column->length, /*nullable=*/true,
                                                     /*primary_key=*/false));
                } else if (resolved_column != nullptr) {
                    output_columns.push_back(
                        Column(rendered, resolved_column->type, /*nullable=*/true, /*primary_key=*/false));
                } else {
                    // Non-ColumnRefExpr argument shape: the type cannot be
                    // statically determined ahead of time - default to
                    // DOUBLE (an arbitrary but harmless placeholder, since
                    // only ColumnRefExpr/LiteralExpr arguments are
                    // reachable here today, and a LiteralExpr's own type
                    // could be read directly, but no such case is exercised
                    // by this phase's grammar in practice for MIN/MAX).
                    output_columns.push_back(Column(rendered, TypeId::DOUBLE, /*nullable=*/true, /*primary_key=*/false));
                }
                break;
        }

        specs.push_back(std::move(spec));
    }

    Schema output_schema(std::move(output_columns));

    auto agg_node = std::make_unique<AggregatePlanNode>(std::move(output_schema), std::move(specs));
    agg_node->children.push_back(std::move(node));
    return agg_node;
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
