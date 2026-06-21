#include "planner/optimizer.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "buffer/buffer_pool_manager.hpp"
#include "catalog/catalog.hpp"
#include "common/config.hpp"
#include "parser/ast.hpp"
#include "parser/parser.hpp"
#include "parser/tokenizer.hpp"
#include "planner/plan_node.hpp"
#include "planner/planner.hpp"
#include "storage/disk_manager.hpp"

// Tests for Optimizer (Module 8): push_down_predicates and choose_index_scan
// rewrite rules, exercised through the public Optimizer::optimize() entry
// point. Plans are normally built from SQL strings via Planner::plan() (the
// realistic path), with a couple of hand-built PlanNode trees for edge cases
// the Planner itself would never produce.

using namespace minidb;

namespace {

// Monotonically-increasing counter so every test gets a unique temp filename,
// regardless of test ordering or potential parallelism.
std::atomic<int> g_opt_counter{0};

}  // namespace

/**
 * @brief Test fixture for Optimizer tests.
 *
 * SetUp() creates a uniquely-named temp .minidb file, a DiskManager, a
 * BufferPoolManager, and a Catalog backed by the BPM (same pattern as
 * tests/catalog/catalog_index_test.cpp), then registers a "users" table and
 * constructs Planner/Optimizer instances bound to that Catalog.
 */
class OptimizerTest : public ::testing::Test {
protected:
    static constexpr size_t kPoolSize = 50;

    void SetUp() override {
        const int id = g_opt_counter.fetch_add(1);
        const ::testing::TestInfo* info =
            ::testing::UnitTest::GetInstance()->current_test_info();

        const std::string filename =
            "minidb_optimizer_test_" + std::string(info->name()) + "_" +
            std::to_string(id) + ".minidb";

        db_path_  = std::filesystem::temp_directory_path() / filename;
        wal_path_ = db_path_;
        wal_path_ += ".wal";

        // Remove stale files from a previous crashed run.
        std::filesystem::remove(db_path_);
        std::filesystem::remove(wal_path_);

        disk_manager_ = std::make_unique<DiskManager>(db_path_.string());
        bpm_          = std::make_unique<BufferPoolManager>(kPoolSize, disk_manager_.get());
        catalog_      = std::make_unique<Catalog>(bpm_.get());

        // users(id BIGINT PRIMARY KEY, name VARCHAR(50), age INTEGER)
        Schema users_schema{std::vector<Column>{
            Column{"id", TypeId::BIGINT, /*nullable=*/false, /*primary_key=*/true},
            Column{"name", /*length=*/50, /*nullable=*/true, /*primary_key=*/false},
            Column{"age", TypeId::INTEGER, /*nullable=*/true, /*primary_key=*/false}}};
        ASSERT_NE(catalog_->create_table("users", users_schema), nullptr);

        planner_   = std::make_unique<Planner>(catalog_.get());
        optimizer_ = std::make_unique<Optimizer>(catalog_.get());
    }

    void TearDown() override {
        // Destroy in reverse-dependency order so BPM can flush cleanly.
        optimizer_.reset();
        planner_.reset();
        catalog_.reset();
        bpm_.reset();
        disk_manager_.reset();

        std::error_code ec;
        std::filesystem::remove(db_path_, ec);
        std::filesystem::remove(wal_path_, ec);
    }

    /**
     * @brief Parses @p sql, plans it (unoptimized), then optimizes it.
     *
     * This is the realistic end-to-end path: Tokenizer -> Parser ->
     * Planner::plan() -> Optimizer::optimize(). Most tests use this helper
     * instead of hand-building PlanNode trees.
     *
     * @param sql A single SQL statement string.
     * @return The optimized plan tree's root node.
     */
    std::unique_ptr<PlanNode> plan_and_optimize(const std::string& sql) {
        Tokenizer tokenizer;
        auto tokens = tokenizer.tokenize(sql);
        Parser parser;
        auto stmt = parser.parse(tokens);
        auto plan = planner_->plan(*stmt);
        return optimizer_->optimize(std::move(plan));
    }

    /**
     * @brief Parses and plans @p sql WITHOUT optimizing it.
     *
     * Used by tests that need to inspect/assert on the "before optimize"
     * shape that Planner::plan() alone produces.
     *
     * @param sql A single SQL statement string.
     * @return The unoptimized plan tree's root node.
     */
    std::unique_ptr<PlanNode> plan_only(const std::string& sql) {
        Tokenizer tokenizer;
        auto tokens = tokenizer.tokenize(sql);
        Parser parser;
        auto stmt = parser.parse(tokens);
        return planner_->plan(*stmt);
    }

    std::filesystem::path              db_path_;
    std::filesystem::path              wal_path_;
    std::unique_ptr<DiskManager>       disk_manager_;
    std::unique_ptr<BufferPoolManager> bpm_;
    std::unique_ptr<Catalog>           catalog_;
    std::unique_ptr<Planner>           planner_;
    std::unique_ptr<Optimizer>         optimizer_;
};

// ===========================================================================
// push_down_predicates rule
// ===========================================================================

/**
 * @brief Before optimize, "SELECT * FROM users WHERE age = 30" is
 *        Filter -> SeqScan (per Planner's documented contract). After
 *        optimize, the Filter is merged away into a single SeqScanPlanNode
 *        with a non-null Binary predicate.
 */
TEST_F(OptimizerTest, PushDown_FilterOverSeqScan_BeforeIsFilterOverScan) {
    auto before = plan_only("SELECT * FROM users WHERE age = 30;");
    ASSERT_EQ(before->type(), PlanNodeType::Filter);
    ASSERT_EQ(before->children.size(), 1u);
    EXPECT_EQ(before->children[0]->type(), PlanNodeType::SeqScan);

    auto optimized = plan_and_optimize("SELECT * FROM users WHERE age = 30;");
    ASSERT_EQ(optimized->type(), PlanNodeType::SeqScan);
    auto& scan = static_cast<SeqScanPlanNode&>(*optimized);
    EXPECT_EQ(scan.table_name, "users");
    ASSERT_NE(scan.predicate, nullptr);
    EXPECT_EQ(scan.predicate->kind(), ExprKind::Binary);
}

/**
 * @brief The predicate merged into the SeqScan after pushdown is
 *        structurally the same equality that appeared in the original
 *        Filter: op == Eq, left side is a ColumnRefExpr named "age".
 */
TEST_F(OptimizerTest, PushDown_MergedPredicateIsStructurallyTheOriginalEquality) {
    auto optimized = plan_and_optimize("SELECT * FROM users WHERE age = 30;");
    ASSERT_EQ(optimized->type(), PlanNodeType::SeqScan);
    auto& scan = static_cast<SeqScanPlanNode&>(*optimized);
    ASSERT_NE(scan.predicate, nullptr);

    auto& bin = static_cast<BinaryExpr&>(*scan.predicate);
    EXPECT_EQ(bin.op, BinaryOp::Eq);
    ASSERT_NE(bin.left, nullptr);
    ASSERT_EQ(bin.left->kind(), ExprKind::ColumnRef);
    EXPECT_EQ(static_cast<ColumnRefExpr&>(*bin.left).column_name, "age");
}

/**
 * @brief A SELECT with no WHERE clause has nothing to push down: the rule is
 *        a no-op, and optimize() still produces a plain SeqScanPlanNode with
 *        predicate == nullptr.
 */
TEST_F(OptimizerTest, PushDown_NoWhereClause_RemainsPlainSeqScan) {
    auto optimized = plan_and_optimize("SELECT * FROM users;");
    ASSERT_EQ(optimized->type(), PlanNodeType::SeqScan);
    auto& scan = static_cast<SeqScanPlanNode&>(*optimized);
    EXPECT_EQ(scan.table_name, "users");
    EXPECT_EQ(scan.predicate, nullptr);
}

/**
 * @brief With both WHERE and ORDER BY, the Sort node's child becomes the
 *        merged SeqScan directly (no intervening Filter node anywhere in the
 *        tree).
 */
TEST_F(OptimizerTest, PushDown_WithOrderBy_SortsDirectlyOverMergedScan) {
    auto optimized = plan_and_optimize("SELECT * FROM users WHERE age = 30 ORDER BY name;");
    ASSERT_EQ(optimized->type(), PlanNodeType::Sort);
    ASSERT_EQ(optimized->children.size(), 1u);

    PlanNode* child = optimized->children[0].get();
    ASSERT_EQ(child->type(), PlanNodeType::SeqScan);
    auto& scan = static_cast<SeqScanPlanNode&>(*child);
    EXPECT_NE(scan.predicate, nullptr);
}

/**
 * @brief With an explicit projection ("SELECT id ..."), pushdown still
 *        merges the Filter into the SeqScan beneath the Projection node; no
 *        separate Filter node remains in the tree.
 */
TEST_F(OptimizerTest, PushDown_WithProjection_MergesBeneathProjection) {
    auto optimized = plan_and_optimize("SELECT id FROM users WHERE age = 30;");
    ASSERT_EQ(optimized->type(), PlanNodeType::Projection);
    ASSERT_EQ(optimized->children.size(), 1u);

    PlanNode* child = optimized->children[0].get();
    ASSERT_EQ(child->type(), PlanNodeType::SeqScan);
    auto& scan = static_cast<SeqScanPlanNode&>(*child);
    EXPECT_NE(scan.predicate, nullptr);
}

/**
 * @brief push_down_predicates only applies to Filter-directly-over-SeqScan.
 *        A hand-built Filter wrapping a Projection (a shape the Planner
 *        never actually produces) must be left untouched by optimize(): no
 *        crash, and the Filter node remains in place.
 */
TEST_F(OptimizerTest, PushDown_FilterOverNonSeqScan_LeftUnchanged) {
    // Build: Filter -> Projection -> SeqScan, none of which is the
    // "Filter directly over SeqScan" shape the rule targets (the Filter's
    // immediate child here is a Projection, not a SeqScan).
    Schema scan_schema{std::vector<Column>{
        Column{"id", TypeId::BIGINT, false, true},
        Column{"name", 50u, true, false},
        Column{"age", TypeId::INTEGER, true, false}}};
    auto seq_scan = std::make_unique<SeqScanPlanNode>(scan_schema, "users");

    Schema proj_schema{std::vector<Column>{
        Column{"id", TypeId::BIGINT, false, true}}};
    auto projection = std::make_unique<ProjectionPlanNode>(proj_schema, std::vector<std::string>{"id"});
    projection->children.push_back(std::move(seq_scan));

    auto pred = std::make_unique<BinaryExpr>(
        std::make_unique<ColumnRefExpr>("", "id"),
        BinaryOp::Eq,
        std::make_unique<LiteralExpr>(Value(static_cast<int64_t>(1))));
    auto filter = std::make_unique<FilterPlanNode>(proj_schema, std::move(pred));
    filter->children.push_back(std::move(projection));

    auto optimized = optimizer_->optimize(std::move(filter));

    // The rule's restraint: this shape is not Filter-over-SeqScan, so the
    // Filter node must still be the root after optimize().
    ASSERT_EQ(optimized->type(), PlanNodeType::Filter);
    ASSERT_EQ(optimized->children.size(), 1u);
    EXPECT_EQ(optimized->children[0]->type(), PlanNodeType::Projection);
}

// ===========================================================================
// choose_index_scan rule
// ===========================================================================

/**
 * @brief With an index on "age", a SeqScan(age = 30) pushed-down predicate
 *        is rewritten into an IndexScanPlanNode referencing that index, and
 *        key_predicate carries the original equality.
 */
TEST_F(OptimizerTest, ChooseIndexScan_EqualityWithMatchingIndex_BecomesIndexScan) {
    ASSERT_NE(catalog_->create_index("idx_age", "users", "age"), nullptr);

    auto optimized = plan_and_optimize("SELECT * FROM users WHERE age = 30;");

    ASSERT_EQ(optimized->type(), PlanNodeType::IndexScan);
    auto& idx_scan = static_cast<IndexScanPlanNode&>(*optimized);
    EXPECT_EQ(idx_scan.table_name, "users");
    EXPECT_EQ(idx_scan.index_name, "idx_age");
    ASSERT_NE(idx_scan.key_predicate, nullptr);
    EXPECT_EQ(idx_scan.key_predicate->kind(), ExprKind::Binary);
}

/**
 * @brief An equality predicate on a column ("id") with NO index created on
 *        it stays a SeqScanPlanNode (with the predicate still pushed down);
 *        choose_index_scan must not invent a match.
 */
TEST_F(OptimizerTest, ChooseIndexScan_EqualityWithoutMatchingIndex_RemainsSeqScan) {
    // Only "idx_age" exists; "id" has no index.
    ASSERT_NE(catalog_->create_index("idx_age", "users", "age"), nullptr);

    auto optimized = plan_and_optimize("SELECT * FROM users WHERE id = 5;");

    ASSERT_EQ(optimized->type(), PlanNodeType::SeqScan);
    auto& scan = static_cast<SeqScanPlanNode&>(*optimized);
    EXPECT_NE(scan.predicate, nullptr);
}

/**
 * @brief Non-equality operators (">" here) are not eligible for index scan
 *        selection even when a matching index exists on the column: the
 *        rule only matches BinaryOp::Eq.
 */
TEST_F(OptimizerTest, ChooseIndexScan_NonEqualityOperator_RemainsSeqScan) {
    ASSERT_NE(catalog_->create_index("idx_age", "users", "age"), nullptr);

    auto optimized = plan_and_optimize("SELECT * FROM users WHERE age > 30;");

    ASSERT_EQ(optimized->type(), PlanNodeType::SeqScan);
    auto& scan = static_cast<SeqScanPlanNode&>(*optimized);
    EXPECT_NE(scan.predicate, nullptr);
}

/**
 * @brief A top-level AND predicate ("age = 30 AND name = 'x'") is not itself
 *        a simple equality (its top-level BinaryOp is And, not Eq), so even
 *        with a matching index on "age" present, choose_index_scan must
 *        leave this as a SeqScanPlanNode. The rule inspects only the
 *        predicate's own top-level shape, not nested subexpressions.
 */
TEST_F(OptimizerTest, ChooseIndexScan_TopLevelAnd_DoesNotBecomeIndexScan) {
    ASSERT_NE(catalog_->create_index("idx_age", "users", "age"), nullptr);

    auto optimized = plan_and_optimize("SELECT * FROM users WHERE age = 30 AND name = 'x';");

    ASSERT_EQ(optimized->type(), PlanNodeType::SeqScan);
    auto& scan = static_cast<SeqScanPlanNode&>(*optimized);
    ASSERT_NE(scan.predicate, nullptr);
    EXPECT_EQ(static_cast<BinaryExpr&>(*scan.predicate).op, BinaryOp::And);
}

// NOTE: a "literal = column" reversed-operand-order test (e.g. "30 = age")
// is intentionally omitted here. The parser's `term` grammar rule does not
// special-case a bare leading integer literal followed by '=' in a way that
// is meaningfully distinct from any other comparison's right-hand term, and
// confirming the exact reversed-order parse tree would require inspecting
// Parser internals beyond what optimizer.hpp's public contract documents.
// Rather than guess at parser behavior, this slot is filled by the two
// column-specific index-selection tests below, which exercise the same
// underlying "equality operand matching" logic from a different angle (does
// choose_index_scan pick the *correct* index by column, not just *some*
// index).

/**
 * @brief With two indexes on two different columns, a query filtering on
 *        "age" picks "idx_age" specifically (not "idx_id").
 */
TEST_F(OptimizerTest, ChooseIndexScan_TwoIndexes_PicksMatchingOneForAge) {
    ASSERT_NE(catalog_->create_index("idx_age", "users", "age"), nullptr);
    ASSERT_NE(catalog_->create_index("idx_id", "users", "id"), nullptr);

    auto optimized = plan_and_optimize("SELECT * FROM users WHERE age = 30;");

    ASSERT_EQ(optimized->type(), PlanNodeType::IndexScan);
    auto& idx_scan = static_cast<IndexScanPlanNode&>(*optimized);
    EXPECT_EQ(idx_scan.index_name, "idx_age");
}

/**
 * @brief With two indexes on two different columns, a query filtering on
 *        "id" picks "idx_id" specifically (not "idx_age"). Companion test to
 *        the "age" case above, verifying index selection is column-specific
 *        rather than "first index found".
 */
TEST_F(OptimizerTest, ChooseIndexScan_TwoIndexes_PicksMatchingOneForId) {
    ASSERT_NE(catalog_->create_index("idx_age", "users", "age"), nullptr);
    ASSERT_NE(catalog_->create_index("idx_id", "users", "id"), nullptr);

    auto optimized = plan_and_optimize("SELECT * FROM users WHERE id = 5;");

    ASSERT_EQ(optimized->type(), PlanNodeType::IndexScan);
    auto& idx_scan = static_cast<IndexScanPlanNode&>(*optimized);
    EXPECT_EQ(idx_scan.index_name, "idx_id");
}

/**
 * @brief Sanity check on the Catalog setup used by the two-index tests
 *        above: get_table_indexes("users") returns both created indexes.
 *        Not strictly an Optimizer test, but guards against a fixture bug
 *        silently making the index-selection tests above vacuously true.
 */
TEST_F(OptimizerTest, Sanity_GetTableIndexesReturnsBothCreatedIndexes) {
    IndexInfo* idx_age = catalog_->create_index("idx_age", "users", "age");
    IndexInfo* idx_id  = catalog_->create_index("idx_id", "users", "id");
    ASSERT_NE(idx_age, nullptr);
    ASSERT_NE(idx_id, nullptr);

    auto indexes = catalog_->get_table_indexes("users");
    ASSERT_EQ(indexes.size(), 2u);
}

/**
 * @brief With NO indexes created on "users" at all, an equality predicate
 *        stays a SeqScanPlanNode (with the pushed-down predicate set) — no
 *        crash, no false-positive index match against an empty index list.
 */
TEST_F(OptimizerTest, ChooseIndexScan_NoIndexesAtAll_RemainsSeqScan) {
    auto optimized = plan_and_optimize("SELECT * FROM users WHERE age = 30;");

    ASSERT_EQ(optimized->type(), PlanNodeType::SeqScan);
    auto& scan = static_cast<SeqScanPlanNode&>(*optimized);
    EXPECT_NE(scan.predicate, nullptr);
}

// ===========================================================================
// End-to-end combined tests
// ===========================================================================

/**
 * @brief Full structure check with an index present: a query combining
 *        WHERE + ORDER BY + projection + LIMIT must end up as
 *        Limit -> Projection -> Sort -> IndexScan, with no Filter and no
 *        SeqScan anywhere in the tree.
 */
TEST_F(OptimizerTest, EndToEnd_WithIndex_FullPipelineBecomesIndexScan) {
    ASSERT_NE(catalog_->create_index("idx_age", "users", "age"), nullptr);

    auto optimized = plan_and_optimize(
        "SELECT name FROM users WHERE age = 30 ORDER BY id LIMIT 5;");

    ASSERT_EQ(optimized->type(), PlanNodeType::Limit);
    ASSERT_EQ(optimized->children.size(), 1u);

    PlanNode* projection = optimized->children[0].get();
    ASSERT_EQ(projection->type(), PlanNodeType::Projection);
    ASSERT_EQ(projection->children.size(), 1u);

    PlanNode* sort = projection->children[0].get();
    ASSERT_EQ(sort->type(), PlanNodeType::Sort);
    ASSERT_EQ(sort->children.size(), 1u);

    PlanNode* scan = sort->children[0].get();
    ASSERT_EQ(scan->type(), PlanNodeType::IndexScan);
    auto& idx_scan = static_cast<IndexScanPlanNode&>(*scan);
    EXPECT_EQ(idx_scan.index_name, "idx_age");
    ASSERT_NE(idx_scan.key_predicate, nullptr);
}

/**
 * @brief Same query as above but WITHOUT an index on "age": the final
 *        structure is Limit -> Projection -> Sort -> SeqScan, with
 *        predicate set on the SeqScan (pushdown still happened; no index
 *        was available so choose_index_scan left it as a SeqScan).
 */
TEST_F(OptimizerTest, EndToEnd_WithoutIndex_FullPipelineStaysSeqScan) {
    auto optimized = plan_and_optimize(
        "SELECT name FROM users WHERE age = 30 ORDER BY id LIMIT 5;");

    ASSERT_EQ(optimized->type(), PlanNodeType::Limit);
    ASSERT_EQ(optimized->children.size(), 1u);

    PlanNode* projection = optimized->children[0].get();
    ASSERT_EQ(projection->type(), PlanNodeType::Projection);
    ASSERT_EQ(projection->children.size(), 1u);

    PlanNode* sort = projection->children[0].get();
    ASSERT_EQ(sort->type(), PlanNodeType::Sort);
    ASSERT_EQ(sort->children.size(), 1u);

    PlanNode* scan = sort->children[0].get();
    ASSERT_EQ(scan->type(), PlanNodeType::SeqScan);
    auto& seq_scan = static_cast<SeqScanPlanNode&>(*scan);
    EXPECT_NE(seq_scan.predicate, nullptr);
}

/**
 * @brief An equality predicate on a VARCHAR column ("name = 'alice'") with a
 *        matching index also triggers choose_index_scan — the rule is not
 *        limited to numeric-typed columns.
 */
TEST_F(OptimizerTest, ChooseIndexScan_VarcharEquality_BecomesIndexScan) {
    ASSERT_NE(catalog_->create_index("idx_name", "users", "name"), nullptr);

    auto optimized = plan_and_optimize("SELECT * FROM users WHERE name = 'alice';");

    ASSERT_EQ(optimized->type(), PlanNodeType::IndexScan);
    auto& idx_scan = static_cast<IndexScanPlanNode&>(*optimized);
    EXPECT_EQ(idx_scan.index_name, "idx_name");
    ASSERT_NE(idx_scan.key_predicate, nullptr);
}

/**
 * @brief ORDER BY ... DESC still results in a Sort directly over the merged
 *        IndexScan (descending direction does not change the pushdown or
 *        index-selection behavior, only the ORDER BY metadata carried by
 *        SortPlanNode).
 */
TEST_F(OptimizerTest, EndToEnd_OrderByDesc_StillProducesSortOverIndexScan) {
    ASSERT_NE(catalog_->create_index("idx_age", "users", "age"), nullptr);

    auto optimized = plan_and_optimize("SELECT * FROM users WHERE age = 30 ORDER BY id DESC;");

    ASSERT_EQ(optimized->type(), PlanNodeType::Sort);
    ASSERT_EQ(optimized->children.size(), 1u);
    EXPECT_EQ(optimized->children[0]->type(), PlanNodeType::IndexScan);
}

/**
 * @brief A DML statement with a WHERE clause but no scan node at all
 *        (DeletePlanNode is a leaf carrying where_clause directly, not a
 *        Filter-over-SeqScan tree) must pass through optimize() unchanged —
 *        push_down_predicates/choose_index_scan only ever rewrite
 *        row-producing SELECT-shaped subtrees, never DML leaf nodes.
 */
TEST_F(OptimizerTest, NonSelectStatement_DeleteLeaf_PassesThroughUnchanged) {
    auto optimized = plan_and_optimize("DELETE FROM users WHERE age = 30;");

    ASSERT_EQ(optimized->type(), PlanNodeType::Delete);
    EXPECT_TRUE(optimized->children.empty());
    auto& del = static_cast<DeletePlanNode&>(*optimized);
    EXPECT_EQ(del.table_name, "users");
    EXPECT_NE(del.where_clause, nullptr);
}

/**
 * @brief A CREATE TABLE statement's plan (a CreateTablePlanNode leaf with no
 *        children and an empty output_schema) passes through optimize()
 *        unchanged: neither rule has anything to match against a DDL leaf.
 */
TEST_F(OptimizerTest, NonSelectStatement_CreateTableLeaf_PassesThroughUnchanged) {
    auto optimized = plan_and_optimize("CREATE TABLE orders (id BIGINT PRIMARY KEY);");

    ASSERT_EQ(optimized->type(), PlanNodeType::CreateTable);
    EXPECT_TRUE(optimized->children.empty());
    auto& create = static_cast<CreateTablePlanNode&>(*optimized);
    EXPECT_EQ(create.table_name, "orders");
}
