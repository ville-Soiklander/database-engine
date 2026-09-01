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
 * If `SelectStatement::joins` is non-empty (Phase 4c-1+), every "Scan"
 * above is instead a `JoinPlanNode` combining the FROM table's scan with
 * each joined table's scan in turn (see `JoinPlanNode`'s own docs for the
 * left-deep tree shape and why each leaf scan's columns are alias-
 * qualified before joining) - every stage ABOVE it (Filter, Sort,
 * Projection, Limit, and the two aggregate shapes below) is completely
 * unaffected by this substitution: each one only ever sees "a single
 * child producing rows of some schema," never caring whether that child
 * is a plain scan or an entire join chain.
 *
 * For a whole-table aggregate SELECT (every `SelectStatement::select_items`
 * entry is an aggregate, `group_by` empty), the tree is instead always
 * exactly:
 *
 * @code
 *   Scan -> [Filter] -> Aggregate
 * @endcode
 *
 * No Sort/Projection/Limit ever wraps an `AggregatePlanNode` - see its own
 * docs for why.
 *
 * For a grouped aggregate SELECT (`SelectStatement::group_by` non-empty),
 * the tree is:
 *
 * @code
 *   Scan -> [Filter] -> GroupAggregate -> [Sort] -> [Limit]
 * @endcode
 *
 * Unlike the whole-table case, Sort/Limit MAY wrap a `GroupAggregatePlanNode`
 * - see its own docs for why. No Projection is ever needed in either
 * aggregate case, for the same reason: each aggregate node's output_schema
 * already matches the SELECT list exactly.
 *
 * A `HAVING` clause never adds a separate plan node to either tree above -
 * it is evaluated INSIDE `AggregatePlanNode`/`GroupAggregatePlanNode`
 * itself (see each one's own "HAVING" docs section), since HAVING's
 * filtering decision can only be made once that node's aggregates have
 * already been computed for the row/group in question.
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
 * parser supports it.
 */
enum class PlanNodeType {
    SeqScan,       ///< SeqScanPlanNode       — sequential scan over a table.
    IndexScan,     ///< IndexScanPlanNode     — B+Tree index scan on an equality predicate.
    Join,          ///< JoinPlanNode          — nested-loop join of two children on an ON condition.
    Filter,        ///< FilterPlanNode        — filters child rows against a predicate.
    Aggregate,     ///< AggregatePlanNode     — computes COUNT/SUM/AVG/MIN/MAX over all child rows (no GROUP BY).
    GroupAggregate,///< GroupAggregatePlanNode — computes COUNT/SUM/AVG/MIN/MAX per GROUP BY group.
    Projection,    ///< ProjectionPlanNode    — projects a subset of child columns.
    Sort,          ///< SortPlanNode          — sorts child rows by ORDER BY keys.
    Limit,         ///< LimitPlanNode         — limits/offsets child rows.
    Insert,        ///< InsertPlanNode        — INSERT INTO ... (leaf, no children).
    Update,        ///< UpdatePlanNode        — UPDATE ... SET ... (leaf, no children).
    Delete,        ///< DeletePlanNode        — DELETE FROM ... (leaf, no children).
    CreateTable,   ///< CreateTablePlanNode   — CREATE TABLE ... (leaf, no children).
    CreateIndex,   ///< CreateIndexPlanNode   — CREATE INDEX ... (leaf, no children).
    DropTable,     ///< DropTablePlanNode     — DROP TABLE ... (leaf, no children).
    DropIndex      ///< DropIndexPlanNode     — DROP INDEX ... (leaf, no children).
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
     * Row-producing single-child nodes (Filter, Aggregate, GroupAggregate,
     * Projection, Sort, Limit) always have exactly one child at
     * `children[0]`. Join always has exactly two children, at
     * `children[0]` (left/outer) and `children[1]` (right/inner) - see
     * JoinPlanNode's own docs. The two scan nodes (SeqScan, IndexScan) and
     * all DML/DDL leaf nodes have an empty `children` vector. Owned via
     * `unique_ptr` since each child has exactly one parent in the tree.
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
 * @brief Combines rows from two children via a nested-loop join on
 *        on_condition, per `kind`.
 *
 * Always has exactly two children: children[0] (the "left"/"outer" side)
 * and children[1] (the "right"/"inner" side). For a single `JOIN`,
 * children[0] is the FROM table's SeqScanPlanNode and children[1] is the
 * joined table's SeqScanPlanNode - both already alias-qualified (see
 * this struct's "Column aliasing" section below). For a 3+ table chain
 * (Phase 4c-2a+), Planner::build_from_clause() builds this LEFT-DEEP: the
 * second JoinPlanNode's children[0] is the FIRST JoinPlanNode in its
 * entirety, children[1] is the third table's scan - and so on for
 * further joins, each with its OWN independent `kind` (Inner or
 * LeftOuter - a chain may freely mix both).
 *
 * output_schema is exactly children[0]'s output_schema columns followed
 * by children[1]'s, concatenated in order, with NO further renaming at
 * this node - see "Column aliasing" below for why aliasing is already
 * done by the time a JoinPlanNode is built, never something this node
 * itself performs. This is true regardless of `kind` - LEFT OUTER's
 * unmatched-row behavior (below) only affects which VALUES populate a
 * row, never the schema's SHAPE.
 *
 * WHY nested-loop, not hash join or sort-merge join: this is the only
 * join algorithm this engine implements. For every left row, the ENTIRE
 * right child is re-iterated from the start (JoinExecutor calls the
 * right child's init() again for each left row) - O(left_rows *
 * right_rows), acceptable for a teaching engine over small tables, not a
 * production-scale design. See executor/join_executor.hpp for the exact
 * algorithm.
 *
 * ## LEFT OUTER unmatched rows (kind == JoinKind::LeftOuter)
 *
 * If a left row matches zero right rows under `on_condition`, JoinExecutor
 * still emits exactly one combined row for it - children[0]'s real
 * values, followed by a default-constructed SQL NULL `Value()` for EVERY
 * column children[1] would have contributed. This relies on `Schema`'s
 * per-tuple NULL bitmap (see `Schema::null_bitmap_bytes()`'s docs in
 * catalog.hpp) to actually survive being packed into the combined
 * `Tuple` JoinExecutor builds and read back out again - a NULL `Value`
 * does NOT survive an ordinary `Tuple` round-trip without that bitmap
 * (discovered while implementing this phase: even a purely in-memory,
 * never-persisted `Tuple` reconstructs every column via the SAME
 * `Value::serialize_to()`/`deserialize_from()` pair `TableHeap` uses for
 * real disk rows, so "never written to disk" alone does not preserve
 * `is_null()` - only the bitmap does). `Value()`'s NULL is always
 * `TypeId::INVALID` regardless of the "missing" column's real declared
 * type (this engine's `Value` has no constructor for a NULL of a
 * SPECIFIC type, despite value.hpp's class-level doc comment describing
 * that as a theoretical future possibility) - this is harmless because
 * nothing ever inspects a NULL Value's type tag: display always prints
 * "NULL" regardless of type, and every typed accessor (`get_integer()`
 * etc.) already throws on `is_null()` before ever looking at the type.
 * Whether such a NULL can be MEANINGFULLY COMPARED in a WHERE/ON/HAVING/
 * ORDER BY further up the tree is Phase 4c-2b's concern (three-valued
 * logic), not this phase's - see ExprEvaluator::compare_values()/evaluate_binary()'s
 * docs once that phase lands.
 *
 * ## Column aliasing
 *
 * Schema/Column (catalog.hpp) have no notion of "which table a column
 * came from" - column names are unique only WITHIN one table's own
 * Schema. A join's combined output_schema can easily contain two columns
 * with the SAME plain name (e.g. both `employees` and `departments` have
 * an `id` column), which would make an unqualified-by-table lookup
 * ambiguous and a qualified one (`e.id`) impossible to resolve by name
 * alone. Rather than adding a table-tag field to the frozen Column
 * struct (which is shared by every other module - storage, indexing,
 * catalog - and not something this phase should touch), Planner::
 * plan_select() instead renames each table's columns ONCE, at the leaf,
 * before any joining happens: every SeqScanPlanNode that takes part in a
 * JOIN query gets a schema where each Column::name is rewritten from
 * `"name"` to `"<effective_alias>.<name>"` (effective_alias = that
 * table's table_alias if given, else its real table name - see
 * SelectStatement::table_alias's docs). Only the NAME changes; type/
 * length/nullable/primary_key are copied through unchanged, so tuple
 * byte layout (which depends only on those fields, never on name) is
 * unaffected - SeqScanExecutor decodes exactly as it always has.
 * JoinPlanNode itself therefore never renames anything; it only
 * concatenates already-alias-qualified schemas. See ExprEvaluator::
 * evaluate_column_ref()'s docs for the resolution algorithm that reads
 * these dot-qualified names back out at evaluation time, and for why
 * this renaming is skipped entirely (preserving every pre-existing
 * query's plain, unqualified output column names) when a SELECT has no
 * JOIN at all.
 */
struct JoinPlanNode : PlanNode {
    /** @brief Inner or LeftOuter - see JoinKind's and this struct's "LEFT OUTER unmatched rows" docs. */
    JoinKind kind;

    /**
     * @brief The ON condition, evaluated against the CONCATENATED
     *        (children[0] ++ children[1]) row using this node's own
     *        output_schema. Never nullptr - every JoinClause requires ON.
     *        Never evaluated at all against a LeftOuter unmatched-row
     *        fallback (see "LEFT OUTER unmatched rows" above) - that row
     *        is emitted unconditionally once no real match was found.
     */
    std::unique_ptr<Expr> on_condition;

    /**
     * @brief Constructs a JoinPlanNode. Children must be added separately
     *        via `children.push_back(...)` (left first, then right) -
     *        mirroring every other multi-child-capable node in this file.
     *
     * @param schema The output schema: children[0]'s columns followed by
     *        children[1]'s, already alias-qualified (see class docs).
     * @param k      The join kind. Always Inner in Phase 4c-1.
     * @param on     The cloned ON condition expression. Must not be nullptr.
     */
    JoinPlanNode(Schema schema, JoinKind k, std::unique_ptr<Expr> on)
        : PlanNode(std::move(schema)), kind(k), on_condition(std::move(on)) {}

    /**
     * @brief Returns PlanNodeType::Join.
     *
     * @return PlanNodeType::Join.
     */
    PlanNodeType type() const override { return PlanNodeType::Join; }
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
    AggregateFunc func{};

    /** @brief True only for the COUNT(*) form. Mirrors AggregateExpr::is_count_star. */
    bool is_count_star = false;

    /** @brief True iff DISTINCT preceded the argument. Mirrors AggregateExpr::distinct. */
    bool distinct = false;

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
 *        by its single child, collapsing them into exactly one output row -
 *        or, if `having_predicate` is present and evaluates to false, into
 *        ZERO output rows.
 *
 * Always has exactly one child (children[0]), whose rows have already
 * passed through any WHERE-clause FilterPlanNode beneath this node -
 * aggregates are computed over already-filtered rows, never the other way
 * around. output_schema has exactly one column per entry in `aggregates`,
 * in order, each named via that entry's display_name.
 *
 * WHY this normally produces exactly one row: there is no GROUP BY clause in
 * the query that reaches this node - the whole (filtered) child result set
 * is always treated as a single group. A query WITH a GROUP BY clause is
 * instead handled entirely by GroupAggregatePlanNode (see its own docs) -
 * a separate node type, not a generalization of this one, since the two
 * cases differ fundamentally in row count (0-or-1 here, vs 0-or-more there)
 * and in what a plain SELECT-list column even means (forbidden here,
 * allowed there only for a column that is itself a grouping key).
 *
 * WHY Planner never places a SortPlanNode/ProjectionPlanNode/
 * LimitPlanNode around this node: with at most one output row, ORDER BY/
 * LIMIT/OFFSET would be meaningless, and a SELECT-list that reached this
 * node is, by construction, already exactly the aggregate list (no
 * separate projection step is needed) - see SelectStatement::select_items'
 * docs for the PlanError Planner::plan_select_aggregate() raises if a
 * query tries to combine any of these with a whole-table aggregate query.
 *
 * ## HAVING (having_predicate non-null)
 *
 * `having_predicate` may reference aggregates that do NOT appear in
 * `aggregates` at all (e.g. `SELECT 1 FROM t HAVING COUNT(*) > 5` never
 * projects COUNT(*) but still needs its value to evaluate HAVING) - every
 * AggregateExpr node `having_predicate`'s tree contains is captured in
 * `having_aggregates`/`having_aggregate_nodes` (computed independently of,
 * and not deduplicated against, `aggregates` - a deliberate simplicity
 * tradeoff; the same logical aggregate may be computed twice if it
 * appears in both places). AggregateExecutor finalizes every entry in
 * `having_aggregates`, pairs each with the matching pointer in
 * `having_aggregate_nodes` into the side table `ExprEvaluator`'s
 * aggregate-value constructor parameter expects, and evaluates
 * `having_predicate` against that - emitting the result row only if it
 * evaluates to true.
 */
struct AggregatePlanNode : PlanNode {
    /** @brief The aggregate functions to compute, in SELECT-list order. */
    std::vector<AggregateSpec> aggregates;

    /** @brief HAVING clause expression, or nullptr if absent. May contain AggregateExpr nodes - see class docs' "HAVING" section. */
    std::unique_ptr<Expr> having_predicate;

    /** @brief Every aggregate having_predicate's tree references, in encounter order. Empty iff having_predicate is nullptr. Not deduplicated against `aggregates`. */
    std::vector<AggregateSpec> having_aggregates;

    /** @brief having_aggregates[i] is the finalized value of the AggregateExpr node at having_aggregate_nodes[i], a pointer INTO having_predicate's own owned tree. Same length as having_aggregates. */
    std::vector<const AggregateExpr*> having_aggregate_nodes;

    /**
     * @brief Constructs an AggregatePlanNode with no HAVING clause.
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
 * @brief One item in a GroupAggregatePlanNode's output, in SELECT-list
 *        order - the planned counterpart of an AST SelectItem.
 *
 * Mirrors SelectItem's Column-vs-Aggregate shape exactly, except the
 * Aggregate case reuses the existing AggregateSpec (the same type
 * AggregatePlanNode uses) rather than introducing a parallel spec type.
 */
struct GroupSelectItem {
    /** @brief True iff this item is an aggregate call; false iff it is a plain group-by column reference. */
    bool is_aggregate = false;

    /**
     * @brief The column's name, valid iff !is_aggregate.
     *
     * Always one of GroupAggregatePlanNode::group_by_columns - Planner::
     * plan_select_group_by() rejects (via PlanError) any plain column item
     * whose name is not a grouping key, so this invariant always holds by
     * construction; the executor relies on it (see GroupAggregatePlanNode's
     * own docs) rather than re-validating it at execution time.
     */
    std::string column_name;

    /** @brief The aggregate function to compute, valid iff is_aggregate. */
    AggregateSpec aggregate;
};

/**
 * @brief Computes one or more aggregate functions over EACH group of rows
 *        produced by its single child, where rows belong to the same group
 *        iff they agree on every column in group_by_columns - one output
 *        row per distinct group.
 *
 * Always has exactly one child (children[0]), whose rows have already
 * passed through any WHERE-clause FilterPlanNode beneath this node -
 * exactly like AggregatePlanNode, grouping and aggregation both happen
 * over already-filtered rows. output_schema has exactly one column per
 * entry in `select_items`, in order, each named via that entry's
 * column_name (if a plain column) or its aggregate's display_name (if an
 * aggregate call) - this can freely interleave the two kinds, unlike
 * AggregatePlanNode, which only ever holds aggregate entries.
 *
 * WHY zero rows is possible here (unlike AggregatePlanNode, which always
 * produces exactly one row even over zero input rows): a group only
 * exists because at least one input row had that particular combination
 * of group_by_columns values. Zero input rows means zero groups, which
 * means zero output rows - there is no single fallback "the one group" to
 * report identity/throw values for, the way there is for a whole-table
 * aggregate. A direct, useful consequence: Avg/Min/Max's "throw on an
 * empty set" rule (see AggregateSpec's docs) can never actually fire here
 * - every group that exists has at least one row by construction.
 *
 * WHY a plain column item's value is well-defined per group: Planner::
 * plan_select_group_by() only ever allows a plain column item whose name
 * is itself one of group_by_columns (every row in a group agrees on that
 * value by definition of grouping), so the executor can read it from ANY
 * one row in the group - conventionally the first one encountered.
 *
 * Unlike AggregatePlanNode, a SortPlanNode and/or LimitPlanNode MAY wrap
 * this node - with potentially many output rows now, ORDER BY/LIMIT/OFFSET
 * are meaningful again (see SelectStatement::select_items' "Grouped
 * aggregate" docs). No ProjectionPlanNode is ever needed, for the same
 * reason as AggregatePlanNode: output_schema already matches the SELECT
 * list exactly.
 *
 * ## HAVING (having_predicate non-null)
 *
 * Filters OUT entire groups, evaluated once per group AFTER that group's
 * select_items have already been finalized - mirrors AggregatePlanNode's
 * "HAVING" docs exactly (same having_aggregates/having_aggregate_nodes
 * shape, same node-pointer-identity resolution via ExprEvaluator, same
 * "not deduplicated against select_items's aggregates" tradeoff), just
 * applied per-group instead of once for the whole table. A group whose
 * having_predicate evaluates to false contributes NO row to the output -
 * this is a further, independent way a GroupAggregatePlanNode can have
 * fewer output rows than it has groups (on top of the zero-groups-means-
 * zero-rows case the class docs already describe).
 */
struct GroupAggregatePlanNode : PlanNode {
    /** @brief GROUP BY column names, in SQL source order (as written, not necessarily in select_items' order). */
    std::vector<std::string> group_by_columns;

    /** @brief The output items, in SELECT-list order - may freely interleave plain columns and aggregate calls. */
    std::vector<GroupSelectItem> select_items;

    /** @brief HAVING clause expression, or nullptr if absent. May contain AggregateExpr nodes - see class docs' "HAVING" section. */
    std::unique_ptr<Expr> having_predicate;

    /** @brief Every aggregate having_predicate's tree references, in encounter order. Empty iff having_predicate is nullptr. Not deduplicated against `select_items`. */
    std::vector<AggregateSpec> having_aggregates;

    /** @brief having_aggregates[i] is the finalized (per-group) value of the AggregateExpr node at having_aggregate_nodes[i], a pointer INTO having_predicate's own owned tree. Same length as having_aggregates. */
    std::vector<const AggregateExpr*> having_aggregate_nodes;

    /**
     * @brief Constructs a GroupAggregatePlanNode with no HAVING clause.
     *
     * @param schema The output schema: one column per entry in @p items,
     *        in order, named per GroupSelectItem's docs.
     * @param group_cols GROUP BY column names, in SQL source order.
     * @param items  The output items, in SELECT-list order.
     */
    GroupAggregatePlanNode(Schema schema, std::vector<std::string> group_cols, std::vector<GroupSelectItem> items)
        : PlanNode(std::move(schema)), group_by_columns(std::move(group_cols)), select_items(std::move(items)) {}

    /**
     * @brief Returns PlanNodeType::GroupAggregate.
     *
     * @return PlanNodeType::GroupAggregate.
     */
    PlanNodeType type() const override { return PlanNodeType::GroupAggregate; }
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
