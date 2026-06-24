#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "catalog/catalog.hpp"   // Schema, Column
#include "parser/ast.hpp"        // Expr, ColumnDef, OrderByClause, Assignment

/**
 * @file plan_node.hpp
 * @brief Physical plan tree node types produced by the Planner and rewritten
 *        by the Optimizer (Module 8).
 *
 * A `PlanNode` tree is the output of `Planner::plan()` (see planner.hpp) and
 * the input/output of `Optimizer::optimize()` (see optimizer.hpp). The
 * future Executor (Module 9, not yet built) will walk the optimized tree
 * with a Volcano-style pull-based iterator model: each `PlanNode` will map
 * to one iterator that pulls rows from its children's iterators.
 *
 * ## Two categories of node
 *
 * - **Row-producing nodes** (`SeqScanPlanNode`, `IndexScanPlanNode`,
 *   `FilterPlanNode`, `ProjectionPlanNode`, `SortPlanNode`,
 *   `LimitPlanNode`): each has a meaningful `output_schema` describing the
 *   shape of the rows it produces, and (except for the two scan nodes,
 *   which are leaves) exactly one child in `children[0]` whose rows it
 *   consumes and transforms.
 * - **DML/DDL leaf nodes** (`InsertPlanNode`, `UpdatePlanNode`,
 *   `DeletePlanNode`, `CreateTablePlanNode`, `CreateIndexPlanNode`,
 *   `DropTablePlanNode`): these correspond to statements that do not
 *   produce a result set of rows for the caller. Each has an empty
 *   `output_schema` (`Schema({})`) and no children — all the information
 *   the Executor needs is carried directly in the node's own fields.
 *
 * ## kind() + static_cast dispatch
 *
 * Exactly like `ast.hpp`'s `Stmt`/`Expr` hierarchies: callers call
 * `type()` to get the `PlanNodeType` discriminator, then `static_cast` to
 * the concrete subclass. This avoids RTTI/`dynamic_cast` overhead in what
 * will become the Executor's per-node dispatch (a tight loop executed once
 * per row, in some cases). See `ast.hpp`'s `@file` docblock for the
 * detailed rationale; the same reasoning applies here unchanged.
 *
 * ## Physical operator order for SELECT
 *
 * For an ordinary (non-aggregate) SELECT, the Planner always builds the
 * plan tree in this fixed order, innermost (closest to the scan) to
 * outermost (closest to the root):
 *
 * @code
 *   Scan -> Filter -> Sort -> Projection -> Limit
 * @endcode
 *
 * Each stage is only present if the corresponding SQL clause was written
 * (WHERE / ORDER BY / LIMIT) or is structurally required (Projection is
 * always present for a non-`SELECT *` query; for `SELECT *` no
 * `ProjectionPlanNode` is emitted at all since the scan's own
 * `output_schema` already matches what the caller wants).
 *
 * For an aggregate SELECT (`SelectStatement::aggregates` non-empty), the
 * tree is instead always exactly:
 *
 * @code
 *   Scan -> [Filter] -> Aggregate
 * @endcode
 *
 * No Sort/Projection/Limit ever wraps an `AggregatePlanNode` today - see
 * its own docs for why, and for what is expected to change once GROUP BY
 * support exists.
 *
 * WHY Sort comes before Projection: `ORDER BY` may reference a column
 * that is not present in the `SELECT` list (e.g.
 * `SELECT name FROM t ORDER BY age`). If Projection ran first, the column
 * needed for sorting could already have been dropped from each row,
 * making the sort impossible. Sorting on the full (pre-projection) row
 * and only then projecting down to the requested columns keeps every
 * `ORDER BY` key available no matter what the `SELECT` list contains.
 *
 * WHY Limit is outermost: `LIMIT`/`OFFSET` must apply to the final,
 * fully filtered, sorted, and projected result set — slicing rows at any
 * earlier stage would select the wrong rows whenever a `WHERE`, `ORDER
 * BY`, or projection step still has work left to do above it. Placing
 * `LimitPlanNode` as the last (outermost) node guarantees it only ever
 * sees the rows that would actually be returned to the caller, in their
 * final order.
 */

namespace minidb {

// ===========================================================================
// PlanNode discriminator
// ===========================================================================

/**
 * @brief Discriminator for PlanNode subclasses.
 *
 * No HASH_JOIN/NESTED_LOOP_JOIN type exists yet because the current SQL
 * grammar (Module 7) has no JOIN syntax — that will be added once the
 * parser supports it. GROUP BY syntax also does not exist yet — Aggregate
 * currently only ever appears for a SELECT with no GROUP BY clause (see
 * AggregatePlanNode's own docs).
 */
enum class PlanNodeType {
    SeqScan,     ///< SeqScanPlanNode     — sequential scan over a table.
    IndexScan,   ///< IndexScanPlanNode   — B+Tree index scan on an equality predicate.
    Filter,      ///< FilterPlanNode      — filters child rows against a predicate.
    Aggregate,   ///< AggregatePlanNode   — computes COUNT/SUM/AVG/MIN/MAX over all child rows.
    Projection,  ///< ProjectionPlanNode  — projects a subset of child columns.
    Sort,        ///< SortPlanNode        — sorts child rows by ORDER BY keys.
    Limit,       ///< LimitPlanNode       — limits/offsets child rows.
    Insert,      ///< InsertPlanNode      — INSERT INTO ... (leaf, no children).
    Update,      ///< UpdatePlanNode      — UPDATE ... SET ... (leaf, no children).
    Delete,      ///< DeletePlanNode      — DELETE FROM ... (leaf, no children).
    CreateTable, ///< CreateTablePlanNode — CREATE TABLE ... (leaf, no children).
    CreateIndex, ///< CreateIndexPlanNode — CREATE INDEX ... (leaf, no children).
    DropTable,   ///< DropTablePlanNode   — DROP TABLE ... (leaf, no children).
    DropIndex    ///< DropIndexPlanNode   — DROP INDEX ... (leaf, no children).
};

// ===========================================================================
// PlanNode base
// ===========================================================================

/**
 * @brief Abstract base for all physical plan nodes.
 *
 * A PlanNode tree is produced by Planner::plan() and rewritten in place
 * by Optimizer::optimize(). The future Executor (Module 9) will walk this
 * tree to build a corresponding tree of pull-based iterators.
 *
 * output_schema describes the shape of the rows this node produces (for
 * row-producing nodes: SeqScan, IndexScan, Filter, Projection, Sort,
 * Limit). For statement nodes that do not produce rows (Insert, Update,
 * Delete, CreateTable, CreateIndex, DropTable), output_schema is an empty
 * Schema (Schema({})) — see each concrete struct's docs.
 *
 * WHY virtual destructor: PlanNode trees are owned via
 * `unique_ptr<PlanNode>` (see `children` below); without a virtual
 * destructor, deleting through a base pointer would not invoke the
 * correct concrete subclass destructor.
 */
struct PlanNode {
    /**
     * @brief The shape (columns) of the rows this node produces.
     *
     * Meaningful for row-producing nodes only. For DML/DDL leaf nodes
     * this is always an empty Schema (`Schema({})`), since those
     * statements do not produce a row set for the caller.
     */
    Schema output_schema;

    /**
     * @brief This node's child plan nodes, if any.
     *
     * Row-producing non-scan nodes (Filter, Projection, Sort, Limit)
     * always have exactly one child at `children[0]`. The two scan nodes
     * (SeqScan, IndexScan) and all DML/DDL leaf nodes have an empty
     * `children` vector. Owned via `unique_ptr` since each child has
     * exactly one parent in the tree.
     */
    std::vector<std::unique_ptr<PlanNode>> children;

    /**
     * @brief Returns the PlanNodeType discriminator for this node.
     *
     * @return The PlanNodeType value that identifies the concrete subclass.
     */
    virtual PlanNodeType type() const = 0;

    /** @brief Virtual destructor — required for correct deletion via base pointer. */
    virtual ~PlanNode() = default;

protected:
    /**
     * @brief Constructs the base with its output schema.
     *
     * Protected because PlanNode is abstract; every concrete subclass
     * must pass a Schema up to this base from its own constructor.
     *
     * @param schema The output schema for this node (or `Schema({})` for
     *        a non-row-producing DML/DDL leaf node).
     */
    explicit PlanNode(Schema schema) : output_schema(std::move(schema)) {}
};

// ===========================================================================
// Row-producing nodes
// ===========================================================================

/**
 * @brief Sequential scan over every tuple of a table.
 *
 * If predicate is non-null, only tuples for which the predicate evaluates
 * to true are produced — this field is populated by the Optimizer's
 * push_down_predicates rule when it merges a FilterPlanNode directly
 * above a SeqScanPlanNode into a single node (see optimizer.hpp). The
 * Planner itself never sets this field; it always emits a separate
 * FilterPlanNode for a WHERE clause.
 *
 * Leaf node — `children` is always empty.
 */
struct SeqScanPlanNode : PlanNode {
    /** @brief Name of the table being scanned. */
    std::string table_name;

    /**
     * @brief Optional predicate pushed down from a FilterPlanNode, or
     *        nullptr if no filter has been merged into this scan.
     */
    std::unique_ptr<Expr> predicate;  // nullptr if no pushed-down filter

    /**
     * @brief Constructs a SeqScanPlanNode with no predicate yet set.
     *
     * @param schema The schema of the rows this scan produces (the
     *        table's full schema).
     * @param table  Name of the table to scan.
     */
    SeqScanPlanNode(Schema schema, std::string table)
        : PlanNode(std::move(schema)), table_name(std::move(table)) {}

    /**
     * @brief Returns PlanNodeType::SeqScan.
     *
     * @return PlanNodeType::SeqScan.
     */
    PlanNodeType type() const override { return PlanNodeType::SeqScan; }
};

/**
 * @brief Index scan using a B+Tree index to satisfy an equality predicate.
 *
 * Produced only by the Optimizer's choose_index_scan rule (see
 * optimizer.hpp), which replaces a SeqScanPlanNode whose predicate is a
 * simple `column = literal` equality with this node when a matching
 * Catalog index exists for that table+column. The Planner never produces
 * this node type directly.
 *
 * Leaf node — `children` is always empty.
 */
struct IndexScanPlanNode : PlanNode {
    /** @brief Name of the table this index scan reads from. */
    std::string table_name;

    /** @brief Name of the Catalog index used to satisfy key_predicate. */
    std::string index_name;

    /**
     * @brief The original `column = literal` equality expression that
     *        this index scan satisfies.
     *
     * Preserved (rather than decomposed into separate column/value
     * fields) so the future Executor can re-derive both the lookup key
     * and a human-readable plan description from a single field.
     */
    std::unique_ptr<Expr> key_predicate;  // the original `column = literal` expr

    /**
     * @brief Constructs an IndexScanPlanNode.
     *
     * @param schema The schema of the rows this index scan produces (the
     *        table's full schema).
     * @param table  Name of the table being scanned.
     * @param index  Name of the Catalog index used for the lookup.
     */
    IndexScanPlanNode(Schema schema, std::string table, std::string index)
        : PlanNode(std::move(schema)), table_name(std::move(table)), index_name(std::move(index)) {}

    /**
     * @brief Returns PlanNodeType::IndexScan.
     *
     * @return PlanNodeType::IndexScan.
     */
    PlanNodeType type() const override { return PlanNodeType::IndexScan; }
};

/**
 * @brief Filters rows produced by its single child against a predicate.
 *
 * Always has exactly one child (children[0]). The Planner wraps a scan
 * node in a FilterPlanNode whenever a WHERE clause is present; the
 * Optimizer's push_down_predicates rule eliminates this node by merging
 * its predicate into a SeqScanPlanNode child when possible.
 */
struct FilterPlanNode : PlanNode {
    /** @brief The boolean expression each child row must satisfy to pass through. */
    std::unique_ptr<Expr> predicate;

    /**
     * @brief Constructs a FilterPlanNode.
     *
     * @param schema The output schema, identical to the child's
     *        output_schema (filtering does not change row shape).
     * @param pred   The filter predicate. Ownership is transferred to
     *        this node.
     */
    FilterPlanNode(Schema schema, std::unique_ptr<Expr> pred)
        : PlanNode(std::move(schema)), predicate(std::move(pred)) {}

    /**
     * @brief Returns PlanNodeType::Filter.
     *
     * @return PlanNodeType::Filter.
     */
    PlanNodeType type() const override { return PlanNodeType::Filter; }
};

/**
 * @brief One aggregate function call to compute, as carried by an
 *        AggregatePlanNode - the planned counterpart of an AggregateExpr.
 *
 * Fields mirror AggregateExpr's exactly (func/is_count_star/distinct/
 * argument); the Planner produces one AggregateSpec per AggregateExpr in
 * SelectStatement::aggregates, via clone_expr() for the argument (the same
 * AST-to-plan-tree ownership transfer already used for FilterPlanNode's
 * predicate and SortPlanNode's order_by keys), plus the output column's
 * display name.
 */
struct AggregateSpec {
    /** @brief Which aggregate function to compute. Mirrors AggregateExpr::func. */
    AggregateFunc func;

    /** @brief True only for the COUNT(*) form. Mirrors AggregateExpr::is_count_star. */
    bool is_count_star;

    /** @brief True iff DISTINCT preceded the argument. Mirrors AggregateExpr::distinct. */
    bool distinct;

    /** @brief The expression to aggregate, or nullptr iff is_count_star. Mirrors AggregateExpr::argument. */
    std::unique_ptr<Expr> argument;

    /**
     * @brief Display name for this aggregate's output column, e.g.
     *        "COUNT(*)", "AVG(salary)", "COUNT(DISTINCT dept)".
     *
     * A literal rendering of the aggregate call as written in the SQL
     * (there is no SELECT-list aliasing syntax yet), used as this output
     * column's Column::name in AggregatePlanNode's output_schema.
     */
    std::string display_name;
};

/**
 * @brief Computes one or more aggregate functions over ALL rows produced
 *        by its single child, collapsing them into exactly one output row.
 *
 * Always has exactly one child (children[0]), whose rows have already
 * passed through any WHERE-clause FilterPlanNode beneath this node -
 * aggregates are computed over already-filtered rows, never the other way
 * around. output_schema has exactly one column per entry in `aggregates`,
 * in order, each named via that entry's display_name.
 *
 * WHY this always produces exactly one row (for now): there is no GROUP BY
 * syntax yet (see PlanNodeType's docs), so an aggregate query has no notion
 * of "groups" - the whole (filtered) child result set is always treated as
 * a single group. A future GROUP BY phase is expected to either extend
 * this node with a grouping-key list or introduce a separate node type for
 * the grouped case; this node's current single-row behavior must keep
 * working unchanged for a query with aggregates but no GROUP BY.
 *
 * WHY Planner never places a SortPlanNode/ProjectionPlanNode/
 * LimitPlanNode around this node today: with exactly one output row,
 * ORDER BY/LIMIT/OFFSET would be meaningless, and a SELECT-list that
 * reached this node is, by construction, already exactly the aggregate
 * list (no separate projection step is needed) - see SelectStatement::
 * aggregates' docs for the PlanError Planner::plan_select() raises if a
 * query tries to combine any of these with a non-empty aggregates list.
 */
struct AggregatePlanNode : PlanNode {
    /** @brief The aggregate functions to compute, in SELECT-list order. */
    std::vector<AggregateSpec> aggregates;

    /**
     * @brief Constructs an AggregatePlanNode.
     *
     * @param schema The output schema: one column per entry in @p aggs,
     *        in order, named via each entry's display_name.
     * @param aggs   The aggregate functions to compute, in SELECT-list order.
     */
    AggregatePlanNode(Schema schema, std::vector<AggregateSpec> aggs)
        : PlanNode(std::move(schema)), aggregates(std::move(aggs)) {}

    /**
     * @brief Returns PlanNodeType::Aggregate.
     *
     * @return PlanNodeType::Aggregate.
     */
    PlanNodeType type() const override { return PlanNodeType::Aggregate; }
};

/**
 * @brief Projects a subset of columns from its single child's rows.
 *
 * Always has exactly one child (children[0]). output_schema contains only
 * the selected columns, in the order they were written in the SELECT list.
 */
struct ProjectionPlanNode : PlanNode {
    /** @brief Names of the projected columns, in projection (SELECT list) order. */
    std::vector<std::string> column_names;  // in projection order

    /**
     * @brief Constructs a ProjectionPlanNode.
     *
     * @param schema The output schema containing only the projected
     *        columns, in @p cols order.
     * @param cols   Names of the columns to project, in SELECT list order.
     */
    ProjectionPlanNode(Schema schema, std::vector<std::string> cols)
        : PlanNode(std::move(schema)), column_names(std::move(cols)) {}

    /**
     * @brief Returns PlanNodeType::Projection.
     *
     * @return PlanNodeType::Projection.
     */
    PlanNodeType type() const override { return PlanNodeType::Projection; }
};

/**
 * @brief Sorts rows produced by its single child according to ORDER BY keys.
 *
 * Always has exactly one child (children[0]). output_schema is identical
 * to the child's output_schema (sorting does not change row shape).
 */
struct SortPlanNode : PlanNode {
    /** @brief Sort keys, applied left-to-right (primary key first), as written in ORDER BY. */
    std::vector<OrderByClause> order_by;

    /**
     * @brief Constructs a SortPlanNode.
     *
     * @param schema The output schema, identical to the child's
     *        output_schema.
     * @param keys   The ORDER BY sort keys, in SQL source order.
     */
    SortPlanNode(Schema schema, std::vector<OrderByClause> keys)
        : PlanNode(std::move(schema)), order_by(std::move(keys)) {}

    /**
     * @brief Returns PlanNodeType::Sort.
     *
     * @return PlanNodeType::Sort.
     */
    PlanNodeType type() const override { return PlanNodeType::Sort; }
};

/**
 * @brief Limits/offsets the rows produced by its single child.
 *
 * Always has exactly one child (children[0]). output_schema is identical
 * to the child's output_schema.
 */
struct LimitPlanNode : PlanNode {
    /** @brief Maximum number of rows to produce, or -1 for "no limit". */
    int64_t limit;   // -1 means "no limit"

    /** @brief Number of rows to skip before producing any, or -1 for "no offset". */
    int64_t offset;  // -1 means "no offset"

    /**
     * @brief Constructs a LimitPlanNode.
     *
     * @param schema The output schema, identical to the child's
     *        output_schema.
     * @param lim    Maximum number of rows to produce, or -1 for no limit.
     * @param off    Number of rows to skip, or -1 for no offset.
     */
    LimitPlanNode(Schema schema, int64_t lim, int64_t off)
        : PlanNode(std::move(schema)), limit(lim), offset(off) {}

    /**
     * @brief Returns PlanNodeType::Limit.
     *
     * @return PlanNodeType::Limit.
     */
    PlanNodeType type() const override { return PlanNodeType::Limit; }
};

// ===========================================================================
// DML / DDL leaf nodes (no children; output_schema is always an empty Schema)
// ===========================================================================

/**
 * @brief INSERT INTO table [(cols)] VALUES (exprs).
 *
 * Leaf node — no children. output_schema is always `Schema({})` since an
 * INSERT does not produce a row set for the caller.
 */
struct InsertPlanNode : PlanNode {
    /** @brief Name of the table to insert into. */
    std::string table_name;

    /**
     * @brief Resolved column names that @c values are assigned to, by
     *        position: values[i] goes into column_names[i].
     *
     * Resolved by the Planner: either the explicit column list written
     * in the SQL, or — if the SQL omitted the column list — the full
     * table schema's column names in declaration order.
     */
    std::vector<std::string> column_names;       // resolved: explicit list, or full schema order if SQL omitted it

    /** @brief Value expressions to insert, one per entry in column_names, in the same order. */
    std::vector<std::unique_ptr<Expr>> values;

    /**
     * @brief Constructs an InsertPlanNode.
     *
     * @param table Name of the target table.
     * @param cols  Resolved column names (see column_names).
     * @param vals  Value expressions, one per column. Ownership of each
     *        expression is transferred to this node.
     */
    InsertPlanNode(std::string table, std::vector<std::string> cols, std::vector<std::unique_ptr<Expr>> vals)
        : PlanNode(Schema({})), table_name(std::move(table)), column_names(std::move(cols)), values(std::move(vals)) {}

    /**
     * @brief Returns PlanNodeType::Insert.
     *
     * @return PlanNodeType::Insert.
     */
    PlanNodeType type() const override { return PlanNodeType::Insert; }
};

/**
 * @brief UPDATE table SET ... [WHERE expr].
 *
 * Leaf node — no children. output_schema is always `Schema({})` since an
 * UPDATE does not produce a row set for the caller.
 */
struct UpdatePlanNode : PlanNode {
    /** @brief Name of the table to update. */
    std::string table_name;

    /** @brief Column assignments to apply, in SQL source order. */
    std::vector<Assignment> assignments;

    /** @brief WHERE clause filter expression, or nullptr if absent (update all rows). */
    std::unique_ptr<Expr> where_clause;  // nullptr if no WHERE

    /**
     * @brief Constructs an UpdatePlanNode.
     *
     * @param table Name of the table to update.
     * @param asn   Column assignments, in SQL source order. Ownership of
     *        each assignment (and its value expression) is transferred
     *        to this node.
     * @param where WHERE clause expression, or nullptr if absent.
     *        Ownership is transferred to this node.
     */
    UpdatePlanNode(std::string table, std::vector<Assignment> asn, std::unique_ptr<Expr> where)
        : PlanNode(Schema({})), table_name(std::move(table)), assignments(std::move(asn)), where_clause(std::move(where)) {}

    /**
     * @brief Returns PlanNodeType::Update.
     *
     * @return PlanNodeType::Update.
     */
    PlanNodeType type() const override { return PlanNodeType::Update; }
};

/**
 * @brief DELETE FROM table [WHERE expr].
 *
 * Leaf node — no children. output_schema is always `Schema({})` since a
 * DELETE does not produce a row set for the caller.
 */
struct DeletePlanNode : PlanNode {
    /** @brief Name of the table to delete rows from. */
    std::string table_name;

    /** @brief WHERE clause filter expression, or nullptr if absent (delete all rows). */
    std::unique_ptr<Expr> where_clause;  // nullptr if no WHERE

    /**
     * @brief Constructs a DeletePlanNode.
     *
     * @param table Name of the table to delete rows from.
     * @param where WHERE clause expression, or nullptr if absent.
     *        Ownership is transferred to this node.
     */
    DeletePlanNode(std::string table, std::unique_ptr<Expr> where)
        : PlanNode(Schema({})), table_name(std::move(table)), where_clause(std::move(where)) {}

    /**
     * @brief Returns PlanNodeType::Delete.
     *
     * @return PlanNodeType::Delete.
     */
    PlanNodeType type() const override { return PlanNodeType::Delete; }
};

/**
 * @brief CREATE TABLE table (col_defs).
 *
 * Leaf node — no children. output_schema is always `Schema({})` since a
 * CREATE TABLE does not produce a row set for the caller.
 */
struct CreateTablePlanNode : PlanNode {
    /** @brief Name of the table to create. */
    std::string table_name;

    /** @brief Ordered column definitions, as written in the CREATE TABLE statement. */
    std::vector<ColumnDef> columns;

    /**
     * @brief Constructs a CreateTablePlanNode.
     *
     * @param table Name of the table to create.
     * @param cols  Ordered column definitions.
     */
    CreateTablePlanNode(std::string table, std::vector<ColumnDef> cols)
        : PlanNode(Schema({})), table_name(std::move(table)), columns(std::move(cols)) {}

    /**
     * @brief Returns PlanNodeType::CreateTable.
     *
     * @return PlanNodeType::CreateTable.
     */
    PlanNodeType type() const override { return PlanNodeType::CreateTable; }
};

/**
 * @brief CREATE INDEX name ON table (column).
 *
 * Leaf node — no children. output_schema is always `Schema({})` since a
 * CREATE INDEX does not produce a row set for the caller.
 */
struct CreateIndexPlanNode : PlanNode {
    /** @brief Name to assign to the new index. */
    std::string index_name;

    /** @brief Name of the table the index is built on. */
    std::string table_name;

    /** @brief Name of the single column being indexed. */
    std::string column_name;

    /**
     * @brief Constructs a CreateIndexPlanNode.
     *
     * @param idx   Name of the new index.
     * @param table Name of the table to index.
     * @param col   Name of the column to index.
     */
    CreateIndexPlanNode(std::string idx, std::string table, std::string col)
        : PlanNode(Schema({})), index_name(std::move(idx)), table_name(std::move(table)), column_name(std::move(col)) {}

    /**
     * @brief Returns PlanNodeType::CreateIndex.
     *
     * @return PlanNodeType::CreateIndex.
     */
    PlanNodeType type() const override { return PlanNodeType::CreateIndex; }
};

/**
 * @brief DROP TABLE table.
 *
 * Leaf node — no children. output_schema is always `Schema({})` since a
 * DROP TABLE does not produce a row set for the caller.
 */
struct DropTablePlanNode : PlanNode {
    /** @brief Name of the table to drop. */
    std::string table_name;

    /**
     * @brief Constructs a DropTablePlanNode.
     *
     * @param table Name of the table to drop.
     */
    explicit DropTablePlanNode(std::string table)
        : PlanNode(Schema({})), table_name(std::move(table)) {}

    /**
     * @brief Returns PlanNodeType::DropTable.
     *
     * @return PlanNodeType::DropTable.
     */
    PlanNodeType type() const override { return PlanNodeType::DropTable; }
};

/**
 * @brief DROP INDEX index_name.
 *
 * Leaf node — no children. output_schema is always `Schema({})` since a
 * DROP INDEX does not produce a row set for the caller.
 */
struct DropIndexPlanNode : PlanNode {
    /** @brief Name of the index to drop. */
    std::string index_name;

    /**
     * @brief Constructs a DropIndexPlanNode.
     *
     * @param index_name Name of the index to drop.
     */
    explicit DropIndexPlanNode(std::string index_name)
        : PlanNode(Schema({})), index_name(std::move(index_name)) {}

    /**
     * @brief Returns PlanNodeType::DropIndex.
     *
     * @return PlanNodeType::DropIndex.
     */
    PlanNodeType type() const override { return PlanNodeType::DropIndex; }
};

}  // namespace minidb
