#include "planner/planner.hpp"

#include <algorithm>
#include <functional>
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

/**
 * @brief Resolves a (table_name, column_name) reference against @p schema to
 *        the ACTUAL Column::name it matches, raising PlanError if it does
 *        not resolve to exactly one column - the shared algorithm directly
 *        backing Planner::check_column_resolves_or_throw() (a thin wrapper
 *        needed only because this function is called from outside this
 *        translation unit's anonymous namespace - see planner.hpp),
 *        build_aggregate_spec()'s own column lookup, and (for any call site
 *        not already routed through check_column_resolves_or_throw())
 *        every other ahead-of-time column-name resolution in this file, all
 *        of which need the identical qualified/unqualified matching rules.
 *
 * Mirrors ExprEvaluator::evaluate_column_ref()'s resolution algorithm
 * exactly (see its docs in expr_evaluator.hpp) - qualified references first
 * try an exact `"table_name.column_name"` match, falling back to a bare
 * column_name match (ignoring table_name) if that fails; unqualified
 * references collect every column matching column_name exactly OR by
 * dot-suffix, throwing on zero or more-than-one match. Schema/Column
 * (catalog.hpp) carry no notion of "which table a column came from" - a
 * JOIN's combined output_schema instead encodes this directly into
 * Column::name as `"<alias>.<name>"` (see JoinPlanNode's "Column aliasing"
 * docs) - this function's resolution algorithm is built around that exact
 * convention, just like ExprEvaluator's.
 *
 * @param schema The schema to resolve against.
 * @param table_name The reference's table qualifier, or empty if unqualified.
 * @param column_name The column name to resolve.
 *
 * @return A reference to the matched Column::name string, owned by @p schema.
 *
 * @throws PlanError if the reference does not resolve to exactly one column.
 */
const std::string& resolve_column_actual_name(const Schema& schema, const std::string& table_name,
                                               const std::string& column_name) {
    if (!table_name.empty()) {
        const std::string qualified = table_name + "." + column_name;
        for (const Column& column : schema.columns) {
            if (column.name == qualified) {
                return column.name;
            }
        }
        // Fall back to matching by column_name alone, ignoring table_name -
        // preserves a non-join query's pre-existing "table.col" tolerance
        // (see ExprEvaluator::evaluate_column_ref()'s docs for why).
        for (const Column& column : schema.columns) {
            if (column.name == column_name) {
                return column.name;
            }
        }
        throw PlanError("column '" + table_name + "." + column_name + "' does not exist");
    }

    // Unqualified: collect every column matching column_name exactly OR by
    // dot-suffix (matches a dot-qualified column from a JOIN's combined
    // schema, e.g. plain "id" matching "e.id").
    const Column* match = nullptr;
    int match_count = 0;
    const std::string dot_suffix = "." + column_name;
    for (const Column& column : schema.columns) {
        const bool exact_match = (column.name == column_name);
        const bool suffix_match =
            column.name.size() > dot_suffix.size() &&
            column.name.compare(column.name.size() - dot_suffix.size(), dot_suffix.size(), dot_suffix) == 0;
        if (exact_match || suffix_match) {
            ++match_count;
            match = &column;
        }
    }

    if (match_count == 0) {
        throw PlanError("column '" + column_name + "' does not exist");
    }
    if (match_count > 1) {
        throw PlanError("ambiguous column reference '" + column_name + "'");
    }
    return match->name;
}

}  // namespace

std::string Planner::check_column_resolves_or_throw(const PlanNode& source, const std::string& table_name,
                                                     const std::string& column_name) {
    return resolve_column_actual_name(source.output_schema, table_name, column_name);
}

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

namespace {

/**
 * @brief Builds an alias-qualified copy of @p table_info's Catalog schema,
 *        renaming every Column::name from `"name"` to
 *        `"<effective_name>.<name>"` - the leaf-renaming step
 *        Planner::build_from_clause() applies to every table participating
 *        in a JOIN query, per JoinPlanNode's "Column aliasing" docs.
 *
 * Only Column::name changes; type/length/nullable/primary_key are copied
 * through unchanged via whichever Column constructor matches each source
 * column's type (mirroring how build_projection_schema()/build_aggregate_spec()
 * already copy a Column's other fields through unchanged elsewhere in this
 * file), so tuple byte layout is completely unaffected.
 *
 * @param table_info The table whose schema to rename.
 * @param effective_name The alias-or-table-name prefix to apply to every column.
 *
 * @return A new Schema with every column renamed to `effective_name + "." + name`.
 */
Schema build_alias_qualified_schema(const TableInfo& table_info, const std::string& effective_name) {
    std::vector<Column> renamed;
    renamed.reserve(table_info.schema.columns.size());
    for (const Column& column : table_info.schema.columns) {
        const std::string qualified_name = effective_name + "." + column.name;
        if (column.type == TypeId::VARCHAR) {
            renamed.emplace_back(qualified_name, column.length, column.nullable, column.primary_key);
        } else {
            renamed.emplace_back(qualified_name, column.type, column.nullable, column.primary_key);
        }
    }
    return Schema(std::move(renamed));
}

/**
 * @brief Recursively walks @p expr, invoking @p check_column for every
 *        ColumnRefExpr node found.
 *
 * Used by Planner::build_from_clause()/plan_select()/plan_select_aggregate()/
 * plan_select_group_by() to validate every column reference inside an ON
 * condition or WHERE clause - mirrors the existing collect_having_aggregates()
 * walk's recursion shape (Binary/Unary recurse into children, a leaf either
 * matches or does not), but simpler: no aggregate-specific handling is
 * needed for an ON condition's structure (an aggregate call is rejected
 * outright, see the Aggregate case below), and a WHERE clause is already
 * checked for aggregates by its own caller before this walk ever begins.
 *
 * WHY @p check_column is a callback rather than this function calling
 * Planner::check_column_resolves_or_throw() directly: this is a free
 * function (so the same recursion can be shared by build_from_clause()'s
 * ON-condition check and every plan_select*() method's WHERE-clause check),
 * but check_column_resolves_or_throw() is a private Planner member - a free
 * function cannot call it without being a friend (which would require
 * editing the frozen planner.hpp). Every call site instead passes a small
 * lambda that captures `this` and forwards to check_column_resolves_or_throw()
 * - see e.g. build_from_clause()'s call below - so each ColumnRefExpr this
 * walk finds is still ultimately validated through that exact member, per
 * its own documented contract ("every column-checking call site ... calls
 * this").
 *
 * @param expr The expression tree to walk (an ON/WHERE condition or a
 *        sub-tree of one).
 * @param check_column Invoked once per ColumnRefExpr found, with its
 *        (table_name, column_name) - expected to throw PlanError if the
 *        reference does not resolve.
 *
 * @throws PlanError if any ColumnRefExpr found does not resolve (via
 *         @p check_column), or if @p expr contains an AggregateExpr (not
 *         meaningful in an ON condition - see the Aggregate case below).
 */
void validate_columns_in_expr(const Expr& expr,
                               const std::function<void(const std::string&, const std::string&)>& check_column) {
    switch (expr.kind()) {
        case ExprKind::Literal:
            return;
        case ExprKind::ColumnRef: {
            const auto& col_ref = static_cast<const ColumnRefExpr&>(expr);
            check_column(col_ref.table_name, col_ref.column_name);
            return;
        }
        case ExprKind::Binary: {
            const auto& bin = static_cast<const BinaryExpr&>(expr);
            validate_columns_in_expr(*bin.left, check_column);
            validate_columns_in_expr(*bin.right, check_column);
            return;
        }
        case ExprKind::Unary:
            validate_columns_in_expr(*static_cast<const UnaryExpr&>(expr).operand, check_column);
            return;
        case ExprKind::Aggregate:
            // An ON condition is parsed via the general parse_expr() entry
            // point, which syntactically permits an aggregate call anywhere
            // (see parse_term()'s docs) - but an ON condition runs per
            // candidate row pair during the join itself, before any
            // aggregation could have happened, so this is rejected here
            // exactly like a WHERE clause rejects one (see plan_select()'s
            // contains_aggregate() check). A WHERE clause caller already
            // rejects this case before reaching this walk at all, via its
            // own contains_aggregate() check, so this case is only ever
            // actually reached for an ON condition in practice.
            throw PlanError("aggregate functions are not allowed in an ON condition");
    }
    // Unreachable as long as ExprKind's enumerator list (ast.hpp) stays in
    // sync with the cases above; kept to silence -Wreturn-type.
    throw PlanError("internal error: unknown ExprKind in validate_columns_in_expr");
}

}  // namespace

std::unique_ptr<PlanNode> Planner::build_from_clause(const SelectStatement& stmt) {
    if (stmt.joins.empty()) {
        // Ordinary, non-join query: a single SeqScanPlanNode over the
        // table's UNCHANGED Catalog schema - no renaming, exactly as every
        // query produced before Phase 4c-1.
        TableInfo* table_info = resolve_table(stmt.table);
        return std::make_unique<SeqScanPlanNode>(table_info->schema, stmt.table);
    }

    // Phase 4c-2a+: any number of JoinClause entries (a left-deep chain of
    // arbitrary length) is supported - the Phase 4c-1 cap of exactly one
    // JoinClause has been lifted.

    // 1. Compute every table's effective name (table_alias if non-empty,
    //    else the real table name) and reject duplicates up front, before
    //    any Catalog lookup or Schema construction happens.
    std::vector<std::string> effective_names;
    effective_names.reserve(stmt.joins.size() + 1);
    effective_names.push_back(stmt.table_alias.empty() ? stmt.table : stmt.table_alias);
    for (const JoinClause& join : stmt.joins) {
        effective_names.push_back(join.table_alias.empty() ? join.table_name : join.table_alias);
    }
    for (std::size_t i = 0; i < effective_names.size(); ++i) {
        for (std::size_t j = i + 1; j < effective_names.size(); ++j) {
            if (effective_names[i] == effective_names[j]) {
                throw PlanError("duplicate table alias '" + effective_names[i] + "'");
            }
        }
    }

    // 2. Resolve stmt.table's Catalog schema and build its alias-qualified
    //    leaf scan - see build_alias_qualified_schema()'s docs for the
    //    renaming rule this applies. This becomes the running left-deep
    //    chain's initial subtree, before any JoinPlanNode is built.
    TableInfo* from_table_info = resolve_table(stmt.table);
    Schema from_scan_schema = build_alias_qualified_schema(*from_table_info, effective_names[0]);
    std::unique_ptr<PlanNode> chain = std::make_unique<SeqScanPlanNode>(std::move(from_scan_schema), stmt.table);

    // 3. Fold in one JoinPlanNode per stmt.joins entry, left-deep: the
    //    running `chain` so far becomes children[0], and this entry's own
    //    alias-qualified scan becomes children[1] - see build_from_clause()'s
    //    docs (planner.hpp) for the exact shape this builds.
    for (std::size_t idx = 0; idx < stmt.joins.size(); ++idx) {
        const JoinClause& join = stmt.joins[idx];
        const std::string& join_effective_name = effective_names[idx + 1];

        TableInfo* join_table_info = resolve_table(join.table_name);
        Schema join_scan_schema = build_alias_qualified_schema(*join_table_info, join_effective_name);
        auto right_scan = std::make_unique<SeqScanPlanNode>(std::move(join_scan_schema), join.table_name);

        // Concatenate the running chain's columns, in order, followed by
        // this step's right scan's columns, into the new JoinPlanNode's own
        // output_schema - JoinPlanNode itself never renames anything, only
        // concatenates already-alias-qualified schemas (see its docs).
        std::vector<Column> combined_columns;
        combined_columns.reserve(chain->output_schema.columns.size() + right_scan->output_schema.columns.size());
        for (const Column& column : chain->output_schema.columns) {
            combined_columns.push_back(column);
        }
        for (const Column& column : right_scan->output_schema.columns) {
            combined_columns.push_back(column);
        }
        Schema join_output_schema(std::move(combined_columns));

        auto join_node = std::make_unique<JoinPlanNode>(std::move(join_output_schema), join.kind,
                                                         clone_expr(*join.on_condition));
        join_node->children.push_back(std::move(chain));
        join_node->children.push_back(std::move(right_scan));

        // Validate every column reference inside the (cloned) ON condition
        // against THIS JoinPlanNode's own already-built output_schema - an
        // ON condition may reference any table joined up to and including
        // this step, but not a table introduced by a later JoinClause (it
        // does not exist yet at this point in the chain). The lambda
        // forwards each (table_name, column_name) pair found to
        // check_column_resolves_or_throw() - see validate_columns_in_expr()'s
        // own docs for why this indirection is needed.
        const JoinPlanNode& join_node_ref = *join_node;
        validate_columns_in_expr(*join_node->on_condition, [this, &join_node_ref](const std::string& t, const std::string& c) {
            check_column_resolves_or_throw(join_node_ref, t, c);
        });

        chain = std::move(join_node);
    }

    return chain;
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

    // 1. Resolve the FROM/JOIN chain into a single subtree - a plain
    //    SeqScanPlanNode for an ordinary query, or a JoinPlanNode chain if
    //    stmt.joins is non-empty (see build_from_clause()'s docs). Every
    //    stage below treats this subtree as an opaque, single row-producing
    //    child.
    std::unique_ptr<PlanNode> node = build_from_clause(stmt);
    const Schema& from_schema = node->output_schema;

    // 2. Filter, if a WHERE clause is present. Every ColumnRefExpr inside it
    //    is validated against from_schema via check_column_resolves_or_throw()
    //    - this is what makes a table-qualified reference like `e.id`
    //    resolve correctly once a JOIN is present, while behaving exactly
    //    like the old single-table check for a non-join query. An aggregate
    //    function call inside WHERE is rejected - a WHERE predicate runs
    //    per-row during the scan, before any aggregation could have
    //    happened, so an aggregate there is never meaningful.
    if (stmt.where_clause) {
        if (contains_aggregate(*stmt.where_clause)) {
            throw PlanError("aggregate functions are not allowed in WHERE");
        }
        const PlanNode& where_source = *node;
        validate_columns_in_expr(*stmt.where_clause, [this, &where_source](const std::string& t, const std::string& c) {
            check_column_resolves_or_throw(where_source, t, c);
        });
        Schema schema_copy = node->output_schema;
        auto filter = std::make_unique<FilterPlanNode>(std::move(schema_copy), clone_expr(*stmt.where_clause));
        filter->children.push_back(std::move(node));
        node = std::move(filter);
    }

    // 3. Sort, if an ORDER BY clause is present. Each sort key's column
    //    (optionally table-qualified - see OrderByClause::table_name's docs,
    //    Phase 4c-1b+) is resolved against from_schema to its ACTUAL
    //    (possibly alias-qualified) name - SortExecutor itself only does an
    //    EXACT name match against its child's schema (see sort_executor.cpp),
    //    so a plain `name` (or an explicitly qualified `e.name`) must be
    //    rewritten to e.g. `e.name` here, exactly like the projection-
    //    column-name resolution above, for ORDER BY to resolve correctly
    //    once a JOIN is present.
    if (!stmt.order_by.empty()) {
        std::vector<OrderByClause> resolved_order_by;
        resolved_order_by.reserve(stmt.order_by.size());
        for (const OrderByClause& key : stmt.order_by) {
            resolved_order_by.push_back(
                OrderByClause{std::string(), check_column_resolves_or_throw(*node, key.table_name, key.column),
                              key.ascending});
        }
        Schema schema_copy = node->output_schema;
        auto sort = std::make_unique<SortPlanNode>(std::move(schema_copy), std::move(resolved_order_by));
        sort->children.push_back(std::move(node));
        node = std::move(sort);
    }

    // 4. Projection, unless this is SELECT * (per plan_node.hpp's documented
    //    convention: no ProjectionPlanNode is emitted for SELECT *, since
    //    the scan's own output_schema already matches the caller's request).
    //    Each select-list column name (optionally table-qualified - see
    //    SelectItem::table_name's docs, Phase 4c-1b+) is resolved against
    //    from_schema to its ACTUAL (possibly alias-qualified) name first,
    //    since build_projection_schema()'s contract requires an exact match
    //    against the schema it is given - this is what lets a SELECT-list
    //    column (qualified, e.g. `e.name`, or unqualified, e.g. plain
    //    `name`) resolve into a JOIN's dot-qualified output_schema (e.g.
    //    `e.name`) correctly.
    if (!stmt.select_star) {
        // Every select_items entry here is guaranteed SelectItemKind::Column
        // - the any_of() check above already ruled out an Aggregate entry
        // reaching this branch - so a simple filter-and-extract is safe.
        std::vector<std::string> column_names;
        column_names.reserve(stmt.select_items.size());
        for (const SelectItem& item : stmt.select_items) {
            if (item.item_kind == SelectItemKind::Column) {
                column_names.push_back(check_column_resolves_or_throw(*node, item.table_name, item.column_name));
            }
        }

        Schema proj_schema = build_projection_schema(from_schema, column_names, stmt.table);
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
        // resolve_column_actual_name() applies the same join-aware
        // qualified/unqualified/dot-suffix matching ExprEvaluator::
        // evaluate_column_ref() uses at execution time - this both
        // validates existence/ambiguity and yields the column's ACTUAL
        // (possibly alias-qualified) name, needed below for the exact-match
        // lookup against schema.columns.
        const std::string& actual_name =
            resolve_column_actual_name(schema, col_ref.table_name, col_ref.column_name);

        for (const Column& column : schema.columns) {
            if (column.name == actual_name) {
                resolved_column = &column;
                break;
            }
        }

        if ((spec.func == AggregateFunc::Sum || spec.func == AggregateFunc::Avg) &&
            !is_numeric_type(resolved_column->type)) {
            throw PlanError(aggregate_func_name(spec.func) +
                             " requires a numeric column (INTEGER/BIGINT/FLOAT/DOUBLE), but '" +
                             col_ref.column_name + "' in '" + table_name + "' is not");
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
    // With no GROUP BY, an aggregate query always produces exactly one
    // result row, for which ORDER BY/LIMIT/OFFSET are meaningless.
    if (!stmt.order_by.empty() || stmt.limit != -1 || stmt.offset != -1) {
        throw PlanError("ORDER BY/LIMIT/OFFSET are not supported with aggregate queries yet");
    }

    if (stmt.select_star) {
        throw PlanError("a query with aggregate functions cannot also select a plain column without GROUP BY");
    }

    // 1. Resolve the FROM/JOIN chain into a single subtree - a plain
    //    SeqScanPlanNode for an ordinary query, or a JOIN subtree if
    //    stmt.joins is non-empty (see build_from_clause()'s docs).
    std::unique_ptr<PlanNode> node = build_from_clause(stmt);
    const Schema& from_schema = node->output_schema;

    // 2. Filter, if a WHERE clause is present - aggregates are computed over
    //    already-filtered rows, never the other way around. An aggregate
    //    function call inside WHERE is rejected (see plan_select()'s
    //    matching comment for why).
    if (stmt.where_clause) {
        if (contains_aggregate(*stmt.where_clause)) {
            throw PlanError("aggregate functions are not allowed in WHERE");
        }
        const PlanNode& where_source = *node;
        validate_columns_in_expr(*stmt.where_clause, [this, &where_source](const std::string& t, const std::string& c) {
            check_column_resolves_or_throw(where_source, t, c);
        });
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
    //    aggregates share one interleaved vector). build_aggregate_spec()
    //    resolves its argument's column against from_schema (the FROM/JOIN
    //    subtree's output_schema), not a single table's Catalog schema
    //    directly - this is what makes an alias-qualified aggregate
    //    argument (e.g. `COUNT(e.id)`) resolve correctly once a JOIN is
    //    present.
    std::vector<AggregateSpec> specs;
    specs.reserve(stmt.select_items.size());
    std::vector<Column> output_columns;
    output_columns.reserve(stmt.select_items.size());

    for (const SelectItem& item : stmt.select_items) {
        if (item.item_kind != SelectItemKind::Aggregate) {
            throw PlanError("a query with aggregate functions cannot also select a plain column without GROUP BY");
        }

        AggregateSpecAndColumn built = build_aggregate_spec(*item.aggregate, from_schema, stmt.table);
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
        HavingPlan having = plan_having(*stmt.having_clause, from_schema, stmt.table);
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
    if (stmt.select_star) {
        throw PlanError("SELECT * cannot be combined with GROUP BY");
    }

    // 1. Resolve the FROM/JOIN chain into a single subtree - a plain
    //    SeqScanPlanNode for an ordinary query, or a JOIN subtree if
    //    stmt.joins is non-empty (see build_from_clause()'s docs).
    std::unique_ptr<PlanNode> node = build_from_clause(stmt);
    const Schema& from_schema = node->output_schema;

    // Every GROUP BY item (optionally table-qualified - see GroupByItem's
    // docs, Phase 4c-1b+) must resolve against from_schema. Resolved to its
    // ACTUAL (possibly alias-qualified) name so that both this method's own
    // grouping-key membership check below and GroupAggregateExecutor's
    // exact-match lookups (against GroupAggregatePlanNode::group_by_columns)
    // keep working unchanged for a JOIN query - exactly like plan_select()'s
    // projection-column-name resolution.
    std::vector<std::string> resolved_group_by;
    resolved_group_by.reserve(stmt.group_by.size());
    for (const GroupByItem& group_item : stmt.group_by) {
        resolved_group_by.push_back(check_column_resolves_or_throw(*node, group_item.table_name, group_item.column_name));
    }

    // 2. Filter, if a WHERE clause is present - grouping/aggregation both
    //    happen over already-filtered rows, never the other way around. An
    //    aggregate function call inside WHERE is rejected (see
    //    plan_select()'s matching comment for why).
    if (stmt.where_clause) {
        if (contains_aggregate(*stmt.where_clause)) {
            throw PlanError("aggregate functions are not allowed in WHERE");
        }
        const PlanNode& where_source = *node;
        validate_columns_in_expr(*stmt.where_clause, [this, &where_source](const std::string& t, const std::string& c) {
            check_column_resolves_or_throw(where_source, t, c);
        });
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
            // Resolve the select-list column's actual name the same way the
            // GROUP BY list itself was resolved above (honoring its own
            // optional table_name qualifier), then check THAT resolved name
            // appears in resolved_group_by - this lets `SELECT d.name ...
            // GROUP BY d.name` (both written identically) match correctly
            // even though d.name's actual schema column is dot-qualified,
            // AND lets an unqualified select-list item match a qualified
            // GROUP BY item (or vice versa) naming the same actual column,
            // since both sides compare resolved identities, not raw text.
            const std::string actual_name = check_column_resolves_or_throw(*node, item.table_name, item.column_name);
            const bool is_grouping_key =
                std::find(resolved_group_by.begin(), resolved_group_by.end(), actual_name) != resolved_group_by.end();
            if (!is_grouping_key) {
                throw PlanError("column '" + item.column_name +
                                 "' must appear in GROUP BY clause or be used in an aggregate function");
            }

            GroupSelectItem group_item;
            group_item.is_aggregate = false;
            group_item.column_name = actual_name;
            group_items.push_back(std::move(group_item));

            // The plain column's output type is the original table
            // column's own type - grouping never changes a column's type,
            // only collapses how many rows share each value.
            for (const Column& column : from_schema.columns) {
                if (column.name == actual_name) {
                    output_columns.push_back(column);
                    break;
                }
            }
        } else {
            AggregateSpecAndColumn built = build_aggregate_spec(*item.aggregate, from_schema, stmt.table);

            GroupSelectItem group_item;
            group_item.is_aggregate = true;
            group_item.aggregate = std::move(built.spec);
            group_items.push_back(std::move(group_item));

            output_columns.push_back(std::move(built.column));
        }
    }

    Schema output_schema(std::move(output_columns));

    auto group_node =
        std::make_unique<GroupAggregatePlanNode>(output_schema, resolved_group_by, std::move(group_items));

    // HAVING, if present: same approach as plan_select_aggregate() (see its
    // matching comment) - a plain ColumnRefExpr inside having_clause is
    // intentionally left unresolved here (not required to be a GROUP BY
    // key); it is resolved later, at execution time, against each group's
    // representative row - see plan_select_group_by()'s own docs in
    // planner.hpp.
    if (stmt.having_clause) {
        HavingPlan having = plan_having(*stmt.having_clause, from_schema, stmt.table);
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
        // Resolved to the grouped output's ACTUAL column name, exactly like
        // plan_select()'s ORDER BY handling - SortExecutor only does an
        // EXACT name match (see sort_executor.cpp), so a plain `dept_id` (or
        // an explicitly qualified `e.dept_id`) must be rewritten to e.g.
        // `e.dept_id` here if the grouped output schema's matching column is
        // alias-qualified.
        std::vector<OrderByClause> resolved_order_by;
        resolved_order_by.reserve(stmt.order_by.size());
        for (const OrderByClause& key : stmt.order_by) {
            resolved_order_by.push_back(
                OrderByClause{std::string(), check_column_resolves_or_throw(*node, key.table_name, key.column),
                              key.ascending});
        }
        Schema schema_copy = node->output_schema;
        auto sort = std::make_unique<SortPlanNode>(std::move(schema_copy), std::move(resolved_order_by));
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
