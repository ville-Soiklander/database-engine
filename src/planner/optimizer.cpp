#include "planner/optimizer.hpp"

#include <string>
#include <vector>

#include "parser/ast.hpp"

/**
 * @file optimizer.cpp
 * @brief Implementation of the rule-based Query Optimizer (Module 8).
 *
 * See optimizer.hpp for the full design rationale. This file implements two
 * rewrite rules, applied in order by optimize(): push_down_predicates (merge
 * Filter-over-SeqScan into a single SeqScan) and choose_index_scan (replace
 * an equality-filtered SeqScan with an IndexScan when a matching Catalog
 * index exists).
 */

namespace minidb {

/**
 * @brief Constructs an Optimizer bound to a Catalog for index lookup.
 *
 * @param catalog Pointer to the Catalog used by choose_index_scan. Not
 *        owned; must outlive this Optimizer.
 */
Optimizer::Optimizer(Catalog* catalog) : catalog_(catalog) {}

/**
 * @brief Applies all optimization rules to @p plan, in order.
 *
 * @param plan The plan tree to optimize. Must not be nullptr.
 *
 * @return The optimized plan tree's root node.
 */
std::unique_ptr<PlanNode> Optimizer::optimize(std::unique_ptr<PlanNode> plan) {
    plan = push_down_predicates(std::move(plan));
    plan = choose_index_scan(std::move(plan));
    return plan;
}

/**
 * @brief Recursively merges Filter-over-SeqScan into a single SeqScan with
 *        the predicate embedded.
 *
 * Walks children first (bottom-up) so that any nested Filter/SeqScan pairs
 * deeper in the tree are merged before this node itself is inspected. Only
 * a FilterPlanNode whose single child is a SeqScanPlanNode with no
 * predicate yet set is eligible for merging; any other shape is returned
 * unchanged (but with already-rewritten children).
 *
 * @param node The subtree to rewrite. Ownership is taken.
 * @return The (possibly rewritten) subtree root.
 */
std::unique_ptr<PlanNode> Optimizer::push_down_predicates(std::unique_ptr<PlanNode> node) {
    if (node == nullptr) {
        return node;
    }

    // Recurse into children first (bottom-up), rewriting each in place.
    for (auto& child : node->children) {
        child = push_down_predicates(std::move(child));
    }

    if (node->type() == PlanNodeType::Filter) {
        auto* filter = static_cast<FilterPlanNode*>(node.get());
        if (!filter->children.empty() && filter->children[0]->type() == PlanNodeType::SeqScan) {
            auto* seq = static_cast<SeqScanPlanNode*>(filter->children[0].get());
            if (seq->predicate == nullptr) {
                // WHY this ordering is safe: we first detach the SeqScan
                // child out of filter->children (moving it into
                // scan_node), then move filter->predicate into the
                // detached scan. Although the move out of
                // filter->children[0] leaves that slot empty, `filter`
                // (== node.get()) is still a valid pointer into `node`,
                // which is still alive at this point — only the vector
                // element was moved-from, not the FilterPlanNode object
                // itself. We finish reading/moving filter->predicate
                // before returning scan_node, and only then does `node`
                // (along with the now-empty Filter shell it owns) get
                // destroyed by the caller discarding its old unique_ptr in
                // favor of our returned value. No use of `filter` happens
                // after `node` could possibly be destroyed.
                std::unique_ptr<PlanNode> scan_node = std::move(filter->children[0]);
                auto* scan_ptr = static_cast<SeqScanPlanNode*>(scan_node.get());
                scan_ptr->predicate = std::move(filter->predicate);
                return scan_node;
            }
        }
    }

    return node;
}

/**
 * @brief Recursively replaces SeqScan(predicate = col = literal) with
 *        IndexScan if a matching Catalog index exists.
 *
 * Walks children first (bottom-up). For a SeqScanPlanNode with a non-null
 * predicate that is a simple equality between a ColumnRefExpr and a
 * LiteralExpr (in either operand order), looks up the table's indexes via
 * catalog_->get_table_indexes() and, if one matches the equality's column,
 * replaces the scan with an IndexScanPlanNode carrying the original
 * predicate as its key_predicate.
 *
 * @param node The subtree to rewrite. Ownership is taken.
 * @return The (possibly rewritten) subtree root.
 */
std::unique_ptr<PlanNode> Optimizer::choose_index_scan(std::unique_ptr<PlanNode> node) {
    if (node == nullptr) {
        return node;
    }

    for (auto& child : node->children) {
        child = choose_index_scan(std::move(child));
    }

    if (node->type() == PlanNodeType::SeqScan) {
        auto* seq = static_cast<SeqScanPlanNode*>(node.get());
        if (seq->predicate != nullptr && seq->predicate->kind() == ExprKind::Binary) {
            auto* bin = static_cast<BinaryExpr*>(seq->predicate.get());
            if (bin->op == BinaryOp::Eq) {
                // The equality may be written with the column reference on
                // either side ("col = 1" or "1 = col"); check both operand
                // orders to find which side is the column and which is the
                // literal.
                std::string column_name;
                bool found_column = false;
                if (bin->left->kind() == ExprKind::ColumnRef && bin->right->kind() == ExprKind::Literal) {
                    column_name = static_cast<ColumnRefExpr*>(bin->left.get())->column_name;
                    found_column = true;
                } else if (bin->right->kind() == ExprKind::ColumnRef && bin->left->kind() == ExprKind::Literal) {
                    column_name = static_cast<ColumnRefExpr*>(bin->right.get())->column_name;
                    found_column = true;
                }

                if (found_column) {
                    std::vector<IndexInfo*> indexes = catalog_->get_table_indexes(seq->table_name);
                    for (IndexInfo* idx : indexes) {
                        if (idx->column_name == column_name) {
                            Schema schema_copy = seq->output_schema;
                            auto index_scan = std::make_unique<IndexScanPlanNode>(
                                std::move(schema_copy), seq->table_name, idx->name);
                            index_scan->key_predicate = std::move(seq->predicate);
                            return index_scan;
                        }
                    }
                }
            }
        }
    }

    return node;
}

}  // namespace minidb
