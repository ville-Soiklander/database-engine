#pragma once
#include <memory>

#include "catalog/catalog.hpp"
#include "planner/plan_node.hpp"

namespace minidb {

/**
 * @brief Applies simple rule-based rewrites to a plan tree produced by Planner.
 *
 * Two rules are applied, in order:
 *
 * 1. push_down_predicates — merges a FilterPlanNode directly above a
 *    SeqScanPlanNode into that SeqScanPlanNode's predicate field,
 *    eliminating the separate Filter node. This avoids an extra
 *    iterator/dispatch step at execution time (Module 9) for the common
 *    case of "scan one table, filter its rows".
 *
 * 2. choose_index_scan — after predicate pushdown, replaces a
 *    SeqScanPlanNode whose predicate is a simple equality
 *    (ColumnRefExpr = LiteralExpr, in either operand order) with an
 *    IndexScanPlanNode, if the Catalog has an index on that table+column
 *    (via Catalog::get_table_indexes). If no matching index exists, the
 *    SeqScanPlanNode (with its pushed-down predicate) is left as-is.
 *
 * Both rules only apply to the specific node shapes described above; any
 * other plan shape (e.g. a Filter whose child is not a SeqScan, such as
 * Filter-over-Sort) is left untouched by this phase. There is no
 * reorder_joins rule because the current SQL grammar (Module 7) has no
 * JOIN syntax — that rule (and HashJoinPlanNode) will be added once joins
 * exist.
 *
 * Optimizer is stateless except for the Catalog pointer needed by
 * choose_index_scan to look up indexes.
 */
class Optimizer {
public:
    /**
     * @brief Constructs an Optimizer bound to a Catalog for index lookup.
     *
     * @param catalog Pointer to the Catalog used by choose_index_scan.
     *        Not owned; must outlive this Optimizer.
     */
    explicit Optimizer(Catalog* catalog);

    /**
     * @brief Applies all optimization rules to @p plan and returns the
     *        (possibly different) optimized root node.
     *
     * Ownership of @p plan is taken by this call; the returned unique_ptr
     * may point to the same node, a different node entirely (if the root
     * itself was rewritten), or a node deeper in what was @p plan's tree.
     *
     * @param plan The plan tree to optimize (typically Planner::plan()'s
     *        return value). Must not be nullptr.
     *
     * @return The optimized plan tree's root node.
     */
    std::unique_ptr<PlanNode> optimize(std::unique_ptr<PlanNode> plan);

private:
    /**
     * @brief The Catalog used by choose_index_scan to look up indexes.
     *
     * Not owned by this Optimizer; must outlive it. See the
     * constructor's documentation.
     */
    Catalog* catalog_;

    /**
     * @brief Recursively merges Filter-over-SeqScan into a single SeqScan
     *        with the predicate embedded.
     *
     * Walks @p node's children first (bottom-up), then checks whether
     * @p node itself is a FilterPlanNode whose single child is a
     * SeqScanPlanNode with no predicate yet set. If so, returns a new
     * node that IS that SeqScanPlanNode (moved out of the Filter's
     * children) with its predicate field set to the Filter's predicate;
     * the FilterPlanNode itself is discarded. Otherwise returns @p node
     * unchanged (but with its children already rewritten in place).
     *
     * @param node The subtree to rewrite. Ownership is taken; the
     *        returned unique_ptr replaces it in the caller's tree.
     *
     * @return The (possibly rewritten) subtree root.
     */
    std::unique_ptr<PlanNode> push_down_predicates(std::unique_ptr<PlanNode> node);

    /**
     * @brief Recursively replaces SeqScan(predicate=col=literal) with
     *        IndexScan if a matching Catalog index exists.
     *
     * Walks @p node's children first (bottom-up), then checks whether
     * @p node itself is a SeqScanPlanNode with a non-null predicate that
     * is a simple equality between a ColumnRefExpr and a LiteralExpr (in
     * either operand order). If so, queries
     * catalog_->get_table_indexes(table_name) for an IndexInfo whose
     * column_name matches the equality's column; if found, returns a new
     * IndexScanPlanNode (same output_schema, table_name, the matching
     * index's name, and the original predicate moved into key_predicate).
     * Otherwise returns @p node unchanged.
     *
     * @param node The subtree to rewrite. Ownership is taken; the
     *        returned unique_ptr replaces it in the caller's tree.
     *
     * @return The (possibly rewritten) subtree root.
     */
    std::unique_ptr<PlanNode> choose_index_scan(std::unique_ptr<PlanNode> node);
};

}  // namespace minidb
