/**
 * @file planner_test.cpp
 * @brief Unit tests for Planner (Module 8): AST Stmt -> unoptimized PlanNode tree.
 *
 * Each test parses a SQL string via the real Tokenizer + Parser (so the AST
 * fed into the Planner is exactly what the SQL layer would produce), then
 * calls Planner::plan() and inspects the resulting PlanNode tree using the
 * kind()/type() + static_cast dispatch pattern documented in plan_node.hpp.
 *
 * The fixture sets up an isolated DiskManager + BufferPoolManager + Catalog
 * (mirroring tests/catalog/catalog_index_test.cpp and
 * tests/storage/table_heap_test.cpp) and pre-creates a "users" table so every
 * test can resolve real table/column names against the Catalog.
 */

#include "planner/planner.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "buffer/buffer_pool_manager.hpp"
#include "catalog/catalog.hpp"
#include "parser/ast.hpp"
#include "parser/parser.hpp"
#include "parser/tokenizer.hpp"
#include "planner/plan_error.hpp"
#include "planner/plan_node.hpp"
#include "storage/disk_manager.hpp"

using namespace minidb;

namespace {

// Monotonically-increasing counter so every test gets a unique temp filename,
// matching the pattern used by catalog_index_test.cpp / table_heap_test.cpp.
std::atomic<int> g_planner_counter{0};

}  // namespace

/**
 * @brief Test fixture for Planner tests.
 *
 * SetUp() creates a uniquely-named temp .minidb file, a DiskManager, a
 * BufferPoolManager (pool_size = 50), and a Catalog backed by the BPM, then
 * registers a standard "users" table (id INTEGER PK, name VARCHAR(50)
 * nullable, age INTEGER nullable). TearDown() destroys all three managers in
 * reverse-dependency order and removes the temp files.
 */
class PlannerTest : public ::testing::Test {
protected:
    static constexpr size_t kPoolSize = 50;

    void SetUp() override {
        const int id = g_planner_counter.fetch_add(1);
        const ::testing::TestInfo* info =
            ::testing::UnitTest::GetInstance()->current_test_info();

        const std::string filename =
            "minidb_planner_test_" + std::string(info->name()) + "_" +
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

        // Standard "users" table shared by most tests: id (PK), name (VARCHAR
        // nullable), age (INTEGER nullable).
        Schema users_schema(std::vector<Column>{
            Column("id", TypeId::INTEGER, /*nullable=*/false, /*primary_key=*/true),
            Column("name", /*length=*/50, /*nullable=*/true, /*primary_key=*/false),
            Column("age", TypeId::INTEGER, /*nullable=*/true, /*primary_key=*/false),
        });
        ASSERT_NE(catalog_->create_table("users", users_schema), nullptr);

        // "employees"/"departments" pair shared by the JOIN tests (Phase
        // 4c-1): employees(id PK, name, dept_id, manager_id - the last two
        // support both a normal JOIN on dept_id and a self-join on
        // manager_id), departments(id PK, name).
        Schema employees_schema(std::vector<Column>{
            Column("id", TypeId::INTEGER, /*nullable=*/false, /*primary_key=*/true),
            Column("name", /*length=*/50, /*nullable=*/true, /*primary_key=*/false),
            Column("dept_id", TypeId::INTEGER, /*nullable=*/true, /*primary_key=*/false),
            Column("manager_id", TypeId::INTEGER, /*nullable=*/true, /*primary_key=*/false),
        });
        ASSERT_NE(catalog_->create_table("employees", employees_schema), nullptr);

        Schema departments_schema(std::vector<Column>{
            Column("id", TypeId::INTEGER, /*nullable=*/false, /*primary_key=*/true),
            Column("name", /*length=*/50, /*nullable=*/true, /*primary_key=*/false),
        });
        ASSERT_NE(catalog_->create_table("departments", departments_schema), nullptr);

        planner_ = std::make_unique<Planner>(catalog_.get());
    }

    void TearDown() override {
        planner_.reset();
        catalog_.reset();
        bpm_.reset();
        disk_manager_.reset();

        std::error_code ec;
        std::filesystem::remove(db_path_, ec);
        std::filesystem::remove(wal_path_, ec);
    }

    /**
     * @brief Tokenizes and parses @p sql into an AST Stmt.
     *
     * Centralizes the Tokenizer -> Parser pipeline so individual tests stay
     * focused on Planner behavior rather than AST construction boilerplate.
     *
     * @param sql The SQL source string to parse.
     * @return The resulting Stmt node. Never nullptr for the non-empty SQL
     *         strings used in this test file.
     */
    std::unique_ptr<Stmt> parse_sql(const std::string& sql) {
        Tokenizer tokenizer;
        auto tokens = tokenizer.tokenize(sql);
        Parser parser;
        return parser.parse(tokens);
    }

    std::filesystem::path              db_path_;
    std::filesystem::path              wal_path_;
    std::unique_ptr<DiskManager>       disk_manager_;
    std::unique_ptr<BufferPoolManager> bpm_;
    std::unique_ptr<Catalog>           catalog_;
    std::unique_ptr<Planner>           planner_;
};

// ===========================================================================
// SELECT planning
// ===========================================================================

// SELECT * FROM users: no Filter/Sort/Projection/Limit needed, so the root
// plan node is the SeqScan itself.
TEST_F(PlannerTest, SelectStarProducesBareSeqScan) {
    auto stmt = parse_sql("SELECT * FROM users;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::SeqScan);

    auto& scan = static_cast<SeqScanPlanNode&>(*plan);
    EXPECT_EQ(scan.table_name, "users");
    // Planner never sets SeqScan's predicate; only the Optimizer does.
    EXPECT_EQ(scan.predicate, nullptr);
    EXPECT_TRUE(scan.children.empty());
    EXPECT_EQ(scan.output_schema.get_column_count(), 3u);
}

// Verify the scan's output_schema columns match the fixture's "users" schema
// exactly, in declaration order (names and types).
TEST_F(PlannerTest, SelectStarOutputSchemaMatchesTableSchema) {
    auto stmt = parse_sql("SELECT * FROM users;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::SeqScan);
    auto& scan = static_cast<SeqScanPlanNode&>(*plan);

    ASSERT_EQ(scan.output_schema.get_column_count(), 3u);
    EXPECT_EQ(scan.output_schema.get_column(0).name, "id");
    EXPECT_EQ(scan.output_schema.get_column(0).type, TypeId::INTEGER);
    EXPECT_EQ(scan.output_schema.get_column(1).name, "name");
    EXPECT_EQ(scan.output_schema.get_column(1).type, TypeId::VARCHAR);
    EXPECT_EQ(scan.output_schema.get_column(2).name, "age");
    EXPECT_EQ(scan.output_schema.get_column(2).type, TypeId::INTEGER);
}

// An explicit column list produces a ProjectionPlanNode wrapping a SeqScan.
TEST_F(PlannerTest, SelectExplicitColumnsProducesProjection) {
    auto stmt = parse_sql("SELECT id, name FROM users;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Projection);

    auto& proj = static_cast<ProjectionPlanNode&>(*plan);
    ASSERT_EQ(proj.column_names.size(), 2u);
    EXPECT_EQ(proj.column_names[0], "id");
    EXPECT_EQ(proj.column_names[1], "name");
    EXPECT_EQ(proj.output_schema.get_column_count(), 2u);

    ASSERT_EQ(proj.children.size(), 1u);
    EXPECT_EQ(proj.children[0]->type(), PlanNodeType::SeqScan);
}

// A WHERE clause wraps the scan in a FilterPlanNode; the Planner never pushes
// the predicate into the SeqScan node itself (that is the Optimizer's job).
TEST_F(PlannerTest, SelectWhereProducesFilterOverSeqScan) {
    auto stmt = parse_sql("SELECT * FROM users WHERE id = 1;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Filter);

    auto& filter = static_cast<FilterPlanNode&>(*plan);
    ASSERT_NE(filter.predicate, nullptr);
    EXPECT_EQ(filter.predicate->kind(), ExprKind::Binary);

    ASSERT_EQ(filter.children.size(), 1u);
    ASSERT_EQ(filter.children[0]->type(), PlanNodeType::SeqScan);
    auto& scan = static_cast<SeqScanPlanNode&>(*filter.children[0]);
    EXPECT_EQ(scan.predicate, nullptr);
}

// The Filter's child SeqScan keeps the table's full 3-column schema since the
// SQL was SELECT * (no projection happened above the filter).
TEST_F(PlannerTest, SelectWhereChildScanKeepsFullSchema) {
    auto stmt = parse_sql("SELECT * FROM users WHERE id = 1;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Filter);
    auto& filter = static_cast<FilterPlanNode&>(*plan);

    ASSERT_EQ(filter.children.size(), 1u);
    auto& scan = static_cast<SeqScanPlanNode&>(*filter.children[0]);
    EXPECT_EQ(scan.output_schema.get_column_count(), 3u);
}

// ORDER BY produces a SortPlanNode wrapping the scan.
TEST_F(PlannerTest, SelectOrderByProducesSort) {
    auto stmt = parse_sql("SELECT * FROM users ORDER BY age;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Sort);

    auto& sort = static_cast<SortPlanNode&>(*plan);
    ASSERT_EQ(sort.order_by.size(), 1u);
    EXPECT_EQ(sort.order_by[0].column, "age");

    ASSERT_EQ(sort.children.size(), 1u);
    EXPECT_EQ(sort.children[0]->type(), PlanNodeType::SeqScan);
}

// LIMIT without OFFSET: offset defaults to -1 ("no offset").
TEST_F(PlannerTest, SelectLimitWithoutOffset) {
    auto stmt = parse_sql("SELECT * FROM users LIMIT 5;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Limit);

    auto& limit = static_cast<LimitPlanNode&>(*plan);
    EXPECT_EQ(limit.limit, 5);
    EXPECT_EQ(limit.offset, -1);
}

// LIMIT with OFFSET: both fields are carried through verbatim.
TEST_F(PlannerTest, SelectLimitWithOffset) {
    auto stmt = parse_sql("SELECT * FROM users LIMIT 5 OFFSET 2;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Limit);

    auto& limit = static_cast<LimitPlanNode&>(*plan);
    EXPECT_EQ(limit.limit, 5);
    EXPECT_EQ(limit.offset, 2);
}

// The single most important structural test: verify the full node nesting
// order top-to-bottom is Limit -> Projection -> Sort -> Filter -> SeqScan.
//
// WHY this exact order matters (see plan_node.hpp's @file docblock):
// Sort must run before Projection so ORDER BY can reference a column that is
// not in the SELECT list (the sort key must still be present in the row).
// Limit must be outermost so it slices only the final, fully filtered,
// sorted, and projected result set.
TEST_F(PlannerTest, SelectFullClauseNestingOrder) {
    auto stmt = parse_sql(
        "SELECT id FROM users WHERE age > 18 ORDER BY name LIMIT 10;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);

    ASSERT_EQ(plan->type(), PlanNodeType::Limit);
    ASSERT_EQ(plan->children.size(), 1u);

    PlanNode* projection = plan->children[0].get();
    ASSERT_EQ(projection->type(), PlanNodeType::Projection);
    ASSERT_EQ(projection->children.size(), 1u);

    PlanNode* sort = projection->children[0].get();
    ASSERT_EQ(sort->type(), PlanNodeType::Sort);
    ASSERT_EQ(sort->children.size(), 1u);

    PlanNode* filter = sort->children[0].get();
    ASSERT_EQ(filter->type(), PlanNodeType::Filter);
    ASSERT_EQ(filter->children.size(), 1u);

    PlanNode* scan = filter->children[0].get();
    ASSERT_EQ(scan->type(), PlanNodeType::SeqScan);
    EXPECT_TRUE(scan->children.empty());
}

// SELECT * ... ORDER BY ... LIMIT (no WHERE, no explicit column list):
// verify Limit -> Sort -> SeqScan nesting with neither Filter nor Projection
// present, since SELECT * needs no projection and no WHERE clause was given.
TEST_F(PlannerTest, SelectOrderByAndLimitNoFilterNoProjection) {
    auto stmt = parse_sql("SELECT * FROM users ORDER BY age LIMIT 3;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Limit);
    auto& limit = static_cast<LimitPlanNode&>(*plan);
    EXPECT_EQ(limit.limit, 3);

    ASSERT_EQ(limit.children.size(), 1u);
    PlanNode* sort = limit.children[0].get();
    ASSERT_EQ(sort->type(), PlanNodeType::Sort);

    ASSERT_EQ(sort->children.size(), 1u);
    EXPECT_EQ(sort->children[0]->type(), PlanNodeType::SeqScan);
}

// Selecting from a table that does not exist in the Catalog must raise
// PlanError rather than crash or silently produce a bogus plan.
TEST_F(PlannerTest, SelectFromNonexistentTableThrows) {
    auto stmt = parse_sql("SELECT * FROM no_such_table;");
    ASSERT_NE(stmt, nullptr);

    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// Selecting a column that does not exist in the resolved table's schema must
// also raise PlanError (caught at plan time, not deferred to execution).
TEST_F(PlannerTest, SelectNonexistentColumnThrows) {
    auto stmt = parse_sql("SELECT nonexistent_col FROM users;");
    ASSERT_NE(stmt, nullptr);

    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// A WHERE clause combined with an explicit column list (no ORDER BY/LIMIT):
// verify Projection -> Filter -> SeqScan nesting with no Sort/Limit present.
TEST_F(PlannerTest, SelectProjectionOverFilterNoSortOrLimit) {
    auto stmt = parse_sql("SELECT id, age FROM users WHERE id = 1;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Projection);
    auto& proj = static_cast<ProjectionPlanNode&>(*plan);
    EXPECT_EQ(proj.column_names, std::vector<std::string>({"id", "age"}));

    ASSERT_EQ(proj.children.size(), 1u);
    PlanNode* filter = proj.children[0].get();
    ASSERT_EQ(filter->type(), PlanNodeType::Filter);

    ASSERT_EQ(filter->children.size(), 1u);
    EXPECT_EQ(filter->children[0]->type(), PlanNodeType::SeqScan);
}

// ===========================================================================
// SELECT aggregate planning
// ===========================================================================

// SELECT COUNT(*) FROM users: produces a bare AggregatePlanNode wrapping a
// SeqScan, with a single BIGINT "COUNT(*)" output column.
TEST_F(PlannerTest, SelectCountStarProducesAggregateNode) {
    auto stmt = parse_sql("SELECT COUNT(*) FROM users;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Aggregate);
    auto& agg = static_cast<AggregatePlanNode&>(*plan);

    ASSERT_EQ(agg.aggregates.size(), 1u);
    EXPECT_EQ(agg.aggregates[0].func, AggregateFunc::Count);
    EXPECT_TRUE(agg.aggregates[0].is_count_star);
    EXPECT_EQ(agg.aggregates[0].argument, nullptr);
    EXPECT_EQ(agg.aggregates[0].display_name, "COUNT(*)");

    ASSERT_EQ(agg.output_schema.get_column_count(), 1u);
    EXPECT_EQ(agg.output_schema.get_column(0).name, "COUNT(*)");
    EXPECT_EQ(agg.output_schema.get_column(0).type, TypeId::BIGINT);

    ASSERT_EQ(agg.children.size(), 1u);
    EXPECT_EQ(agg.children[0]->type(), PlanNodeType::SeqScan);
}

// All 5 aggregate functions over the INTEGER "age" column, in one query:
// verify 5 specs, in order, each with the right func and output type.
TEST_F(PlannerTest, SelectAllFiveFunctionsProducesFiveSpecs) {
    auto stmt = parse_sql("SELECT COUNT(age), SUM(age), AVG(age), MIN(age), MAX(age) FROM users;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Aggregate);
    auto& agg = static_cast<AggregatePlanNode&>(*plan);

    ASSERT_EQ(agg.aggregates.size(), 5u);
    ASSERT_EQ(agg.output_schema.get_column_count(), 5u);

    EXPECT_EQ(agg.aggregates[0].func, AggregateFunc::Count);
    EXPECT_EQ(agg.output_schema.get_column(0).type, TypeId::BIGINT);

    EXPECT_EQ(agg.aggregates[1].func, AggregateFunc::Sum);
    // age is INTEGER, so SUM widens to BIGINT.
    EXPECT_EQ(agg.output_schema.get_column(1).type, TypeId::BIGINT);

    EXPECT_EQ(agg.aggregates[2].func, AggregateFunc::Avg);
    EXPECT_EQ(agg.output_schema.get_column(2).type, TypeId::DOUBLE);

    EXPECT_EQ(agg.aggregates[3].func, AggregateFunc::Min);
    // MIN/MAX keep the argument's own type (INTEGER).
    EXPECT_EQ(agg.output_schema.get_column(3).type, TypeId::INTEGER);

    EXPECT_EQ(agg.aggregates[4].func, AggregateFunc::Max);
    EXPECT_EQ(agg.output_schema.get_column(4).type, TypeId::INTEGER);
}

// SUM/AVG on a VARCHAR column ("name") must raise PlanError - neither
// function accepts a non-numeric argument.
TEST_F(PlannerTest, SumOnVarcharColumnThrows) {
    auto stmt = parse_sql("SELECT SUM(name) FROM users;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

TEST_F(PlannerTest, AvgOnVarcharColumnThrows) {
    auto stmt = parse_sql("SELECT AVG(name) FROM users;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// A plain column alongside an aggregate (no GROUP BY) must raise PlanError.
TEST_F(PlannerTest, MixedPlainColumnAndAggregateThrows) {
    auto stmt = parse_sql("SELECT name, COUNT(*) FROM users;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// ORDER BY alongside an aggregate query must raise PlanError - the result is
// always exactly one row, for which ORDER BY is meaningless.
TEST_F(PlannerTest, AggregateWithOrderByThrows) {
    auto stmt = parse_sql("SELECT COUNT(*) FROM users ORDER BY age;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// LIMIT alongside an aggregate query must raise PlanError for the same
// reason as ORDER BY above.
TEST_F(PlannerTest, AggregateWithLimitThrows) {
    auto stmt = parse_sql("SELECT COUNT(*) FROM users LIMIT 5;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// An aggregate referencing a nonexistent column must raise PlanError, caught
// at plan time rather than deferred to execution.
TEST_F(PlannerTest, AggregateOnNonexistentColumnThrows) {
    auto stmt = parse_sql("SELECT SUM(nonexistent_col) FROM users;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// An aggregate query on a nonexistent table must raise PlanError.
TEST_F(PlannerTest, AggregateOnNonexistentTableThrows) {
    auto stmt = parse_sql("SELECT COUNT(*) FROM no_such_table;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// A WHERE clause combined with an aggregate produces Aggregate -> Filter ->
// SeqScan, proving the Filter is correctly placed beneath the Aggregate.
TEST_F(PlannerTest, AggregateWithWhereProducesFilterBeneathAggregate) {
    auto stmt = parse_sql("SELECT COUNT(*) FROM users WHERE age = 30;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Aggregate);
    auto& agg = static_cast<AggregatePlanNode&>(*plan);

    ASSERT_EQ(agg.children.size(), 1u);
    PlanNode* filter = agg.children[0].get();
    ASSERT_EQ(filter->type(), PlanNodeType::Filter);
    ASSERT_EQ(filter->children.size(), 1u);
    EXPECT_EQ(filter->children[0]->type(), PlanNodeType::SeqScan);
}

// ===========================================================================
// SELECT GROUP BY planning
// ===========================================================================

// SELECT name, COUNT(*) FROM users GROUP BY name: a GroupAggregatePlanNode
// wrapping a bare SeqScan (no WHERE), with select_items in source order:
// Column "name" first, then the Aggregate.
TEST_F(PlannerTest, GroupBySimpleColumnThenCount) {
    auto stmt = parse_sql("SELECT name, COUNT(*) FROM users GROUP BY name;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::GroupAggregate);
    auto& grp = static_cast<GroupAggregatePlanNode&>(*plan);

    ASSERT_EQ(grp.group_by_columns.size(), 1u);
    EXPECT_EQ(grp.group_by_columns[0], "name");

    ASSERT_EQ(grp.select_items.size(), 2u);
    EXPECT_FALSE(grp.select_items[0].is_aggregate);
    EXPECT_EQ(grp.select_items[0].column_name, "name");
    EXPECT_TRUE(grp.select_items[1].is_aggregate);
    EXPECT_TRUE(grp.select_items[1].aggregate.is_count_star);

    ASSERT_EQ(grp.output_schema.get_column_count(), 2u);
    EXPECT_EQ(grp.output_schema.get_column(0).name, "name");
    EXPECT_EQ(grp.output_schema.get_column(1).name, "COUNT(*)");

    ASSERT_EQ(grp.children.size(), 1u);
    EXPECT_EQ(grp.children[0]->type(), PlanNodeType::SeqScan);
}

// SELECT COUNT(*), name FROM users GROUP BY name: the REVERSED order is
// preserved through planning, not just parsing - proving order-preservation
// survives the AST -> PlanNode translation too.
TEST_F(PlannerTest, GroupByCountThenColumnPreservesReversedOrder) {
    auto stmt = parse_sql("SELECT COUNT(*), name FROM users GROUP BY name;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::GroupAggregate);
    auto& grp = static_cast<GroupAggregatePlanNode&>(*plan);

    ASSERT_EQ(grp.select_items.size(), 2u);
    EXPECT_TRUE(grp.select_items[0].is_aggregate);
    EXPECT_FALSE(grp.select_items[1].is_aggregate);
    EXPECT_EQ(grp.select_items[1].column_name, "name");

    ASSERT_EQ(grp.output_schema.get_column_count(), 2u);
    EXPECT_EQ(grp.output_schema.get_column(0).name, "COUNT(*)");
    EXPECT_EQ(grp.output_schema.get_column(1).name, "name");
}

// A plain column item whose name is NOT in GROUP BY must raise PlanError -
// every plain output column must itself be a grouping key.
TEST_F(PlannerTest, GroupByPlainColumnNotInGroupByThrows) {
    auto stmt = parse_sql("SELECT name, age, COUNT(*) FROM users GROUP BY name;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// SELECT * combined with GROUP BY must raise PlanError.
TEST_F(PlannerTest, GroupByWithSelectStarThrows) {
    auto stmt = parse_sql("SELECT * FROM users GROUP BY name;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// A GROUP BY clause referencing a column that does not exist in the table's
// schema must raise PlanError.
TEST_F(PlannerTest, GroupByNonexistentColumnThrows) {
    auto stmt = parse_sql("SELECT nonexistent_col, COUNT(*) FROM users GROUP BY nonexistent_col;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// SUM/AVG on a non-numeric column inside a GROUP BY query must still raise
// PlanError, proving the shared build_aggregate_spec() helper's SUM/AVG
// numeric-type gate applies here exactly as it does for the whole-table
// aggregate path.
TEST_F(PlannerTest, GroupBySumOnVarcharColumnThrows) {
    auto stmt = parse_sql("SELECT name, SUM(name) FROM users GROUP BY name;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// GROUP BY + ORDER BY on a plain group-by column builds a SortPlanNode
// wrapping the GroupAggregatePlanNode correctly.
TEST_F(PlannerTest, GroupByWithOrderByOnGroupColumnBuildsSortNode) {
    auto stmt = parse_sql("SELECT name, COUNT(*) FROM users GROUP BY name ORDER BY name;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Sort);
    auto& sort = static_cast<SortPlanNode&>(*plan);
    ASSERT_EQ(sort.order_by.size(), 1u);
    EXPECT_EQ(sort.order_by[0].column, "name");

    ASSERT_EQ(sort.children.size(), 1u);
    EXPECT_EQ(sort.children[0]->type(), PlanNodeType::GroupAggregate);
}

// GROUP BY + ORDER BY on a column that does NOT exist in the grouped
// output (here, "age" was never selected nor grouped on) must raise
// PlanError - a sort key must be one of the grouped output's own columns,
// since grouping has already collapsed the row shape by the time Sort
// would run.
TEST_F(PlannerTest, GroupByOrderByColumnNotInOutputSchemaThrows) {
    auto stmt = parse_sql("SELECT name, COUNT(*) FROM users GROUP BY name ORDER BY age;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// GROUP BY + LIMIT builds a LimitPlanNode on top correctly - unlike the
// whole-table aggregate path, LIMIT is meaningful here since a grouped
// query can produce many rows.
TEST_F(PlannerTest, GroupByWithLimitBuildsLimitNode) {
    auto stmt = parse_sql("SELECT name, COUNT(*) FROM users GROUP BY name LIMIT 1;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Limit);
    auto& limit = static_cast<LimitPlanNode&>(*plan);
    EXPECT_EQ(limit.limit, 1);

    ASSERT_EQ(limit.children.size(), 1u);
    EXPECT_EQ(limit.children[0]->type(), PlanNodeType::GroupAggregate);
}

// ===========================================================================
// SELECT HAVING planning
// ===========================================================================

// Grouped aggregate + HAVING referencing an aggregate IN the select list:
// having_predicate/having_aggregates/having_aggregate_nodes must all be
// populated on the resulting GroupAggregatePlanNode.
TEST_F(PlannerTest, GroupByHavingReferencingSelectedAggregateBuildsHavingFields) {
    auto stmt = parse_sql("SELECT name, COUNT(*) FROM users GROUP BY name HAVING COUNT(*) > 2;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::GroupAggregate);
    auto& grp = static_cast<GroupAggregatePlanNode&>(*plan);

    ASSERT_NE(grp.having_predicate, nullptr);
    ASSERT_EQ(grp.having_aggregates.size(), 1u);
    ASSERT_EQ(grp.having_aggregate_nodes.size(), 1u);
    EXPECT_EQ(grp.having_aggregates[0].func, AggregateFunc::Count);
    EXPECT_TRUE(grp.having_aggregates[0].is_count_star);

    // having_aggregate_nodes[0] must point INTO the cloned having_predicate
    // tree, not the original AST - it should be the AggregateExpr inside
    // the `COUNT(*) > 2` BinaryExpr.
    ASSERT_EQ(grp.having_predicate->kind(), ExprKind::Binary);
    auto& having_bin = static_cast<BinaryExpr&>(*grp.having_predicate);
    EXPECT_EQ(grp.having_aggregate_nodes[0], having_bin.left.get());
}

// The critical case: HAVING references an aggregate NOT in the select list
// at all (COUNT(*) is never projected, only dept is) - having_aggregates
// must still be populated so the executor can compute it.
TEST_F(PlannerTest, GroupByHavingReferencingAggregateNotInSelectListStillWorks) {
    auto stmt = parse_sql("SELECT name FROM users GROUP BY name HAVING COUNT(*) > 2;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::GroupAggregate);
    auto& grp = static_cast<GroupAggregatePlanNode&>(*plan);

    // select_items contains only the plain "name" column - no aggregate.
    ASSERT_EQ(grp.select_items.size(), 1u);
    EXPECT_FALSE(grp.select_items[0].is_aggregate);
    ASSERT_EQ(grp.output_schema.get_column_count(), 1u);

    // Yet having_aggregates/having_aggregate_nodes are populated, proving
    // COUNT(*) is still computed even though it is never projected.
    ASSERT_NE(grp.having_predicate, nullptr);
    ASSERT_EQ(grp.having_aggregates.size(), 1u);
    EXPECT_EQ(grp.having_aggregates[0].func, AggregateFunc::Count);
    EXPECT_TRUE(grp.having_aggregates[0].is_count_star);
}

// Whole-table aggregate + HAVING: AggregatePlanNode gains the same three
// fields, populated the same way.
TEST_F(PlannerTest, WholeTableAggregateHavingBuildsHavingFields) {
    auto stmt = parse_sql("SELECT COUNT(*) FROM users HAVING COUNT(*) > 100;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Aggregate);
    auto& agg = static_cast<AggregatePlanNode&>(*plan);

    ASSERT_NE(agg.having_predicate, nullptr);
    ASSERT_EQ(agg.having_aggregates.size(), 1u);
    ASSERT_EQ(agg.having_aggregate_nodes.size(), 1u);
    EXPECT_EQ(agg.having_aggregates[0].func, AggregateFunc::Count);
    EXPECT_TRUE(agg.having_aggregates[0].is_count_star);
}

// Whole-table aggregate + HAVING referencing an aggregate not in the select
// list - same "critical case" as the grouped test above, but for the
// ungrouped path.
TEST_F(PlannerTest, WholeTableAggregateHavingReferencingAggregateNotInSelectList) {
    auto stmt = parse_sql("SELECT SUM(age) FROM users HAVING COUNT(*) > 1;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Aggregate);
    auto& agg = static_cast<AggregatePlanNode&>(*plan);

    ASSERT_EQ(agg.aggregates.size(), 1u);
    EXPECT_EQ(agg.aggregates[0].func, AggregateFunc::Sum);

    ASSERT_EQ(agg.having_aggregates.size(), 1u);
    EXPECT_EQ(agg.having_aggregates[0].func, AggregateFunc::Count);
    EXPECT_TRUE(agg.having_aggregates[0].is_count_star);
}

// HAVING with neither GROUP BY nor any aggregate in the SELECT list must
// raise PlanError - HAVING has no defined meaning on the ordinary,
// non-aggregate, non-grouped SELECT path.
TEST_F(PlannerTest, HavingWithoutGroupByOrAggregateThrows) {
    auto stmt = parse_sql("SELECT name FROM users HAVING age > 5;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// A WHERE clause containing an aggregate function must raise PlanError - a
// WHERE predicate runs per-row, before any aggregation could have happened.
// Reachable via the ordinary SELECT path (no GROUP BY, no aggregate in the
// select list) since aggregates are syntactically legal in any expression
// position per parse_term()'s docs.
TEST_F(PlannerTest, WhereClauseContainingAggregateThrows) {
    auto stmt = parse_sql("SELECT name FROM users WHERE COUNT(*) > 5;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// Same check, but reachable via the whole-table aggregate path.
TEST_F(PlannerTest, WhereClauseContainingAggregateThrowsOnAggregatePath) {
    auto stmt = parse_sql("SELECT COUNT(*) FROM users WHERE SUM(age) > 5;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// Same check, but reachable via the grouped aggregate path.
TEST_F(PlannerTest, WhereClauseContainingAggregateThrowsOnGroupByPath) {
    auto stmt = parse_sql("SELECT name, COUNT(*) FROM users WHERE SUM(age) > 5 GROUP BY name;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// ===========================================================================
// INSERT planning
// ===========================================================================

// No explicit column list: the Planner resolves column_names from the full
// table schema, in declaration order.
TEST_F(PlannerTest, InsertWithoutColumnListResolvesFullSchemaOrder) {
    auto stmt = parse_sql("INSERT INTO users VALUES (1, 'Alice', 30);");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Insert);

    auto& insert = static_cast<InsertPlanNode&>(*plan);
    EXPECT_EQ(insert.table_name, "users");
    EXPECT_EQ(insert.column_names, std::vector<std::string>({"id", "name", "age"}));
    EXPECT_EQ(insert.values.size(), 3u);
}

// An explicit column list is carried through as-is (subset of the schema).
TEST_F(PlannerTest, InsertWithExplicitColumnList) {
    auto stmt = parse_sql("INSERT INTO users (id, name) VALUES (1, 'Bob');");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Insert);

    auto& insert = static_cast<InsertPlanNode&>(*plan);
    EXPECT_EQ(insert.column_names, std::vector<std::string>({"id", "name"}));
    EXPECT_EQ(insert.values.size(), 2u);
}

// Omitting the column list but supplying fewer values than the table has
// columns is a mismatch the Planner must reject.
TEST_F(PlannerTest, InsertValueCountMismatchWithoutColumnListThrows) {
    auto stmt = parse_sql("INSERT INTO users VALUES (1, 'Alice');");
    ASSERT_NE(stmt, nullptr);

    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// An explicit column list referencing a column that does not exist in the
// table's schema must raise PlanError.
TEST_F(PlannerTest, InsertExplicitColumnNotInSchemaThrows) {
    auto stmt = parse_sql("INSERT INTO users (id, nonexistent_col) VALUES (1, 2);");
    ASSERT_NE(stmt, nullptr);

    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// Inserting into a table that does not exist must raise PlanError.
TEST_F(PlannerTest, InsertIntoNonexistentTableThrows) {
    auto stmt = parse_sql("INSERT INTO no_such_table VALUES (1);");
    ASSERT_NE(stmt, nullptr);

    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// ===========================================================================
// UPDATE planning
// ===========================================================================

// A single assignment plus a WHERE clause: both are carried through intact.
TEST_F(PlannerTest, UpdateWithWhereClause) {
    auto stmt = parse_sql("UPDATE users SET name = 'Carol' WHERE id = 1;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Update);

    auto& update = static_cast<UpdatePlanNode&>(*plan);
    EXPECT_EQ(update.table_name, "users");
    ASSERT_EQ(update.assignments.size(), 1u);
    EXPECT_EQ(update.assignments[0].column, "name");
    ASSERT_NE(update.where_clause, nullptr);
}

// Multiple assignments without a WHERE clause: where_clause must be nullptr
// (update all rows), and assignments.size() reflects the SET list.
TEST_F(PlannerTest, UpdateMultipleAssignmentsNoWhere) {
    auto stmt = parse_sql("UPDATE users SET name = 'Carol', age = 40;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Update);

    auto& update = static_cast<UpdatePlanNode&>(*plan);
    EXPECT_EQ(update.assignments.size(), 2u);
    EXPECT_EQ(update.where_clause, nullptr);
}

// Assigning to a column that does not exist in the schema must raise
// PlanError.
TEST_F(PlannerTest, UpdateAssignmentToNonexistentColumnThrows) {
    auto stmt = parse_sql("UPDATE users SET nonexistent_col = 1;");
    ASSERT_NE(stmt, nullptr);

    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// Updating a table that does not exist must raise PlanError.
TEST_F(PlannerTest, UpdateNonexistentTableThrows) {
    auto stmt = parse_sql("UPDATE no_such_table SET name = 'x';");
    ASSERT_NE(stmt, nullptr);

    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// Verify the assignment's value expression survives cloning/transfer through
// the Planner intact: for "SET age = 99", the resulting UpdatePlanNode's
// assignment value must still be a LiteralExpr carrying the integer 99.
TEST_F(PlannerTest, UpdateAssignmentValueExpressionPreserved) {
    auto stmt = parse_sql("UPDATE users SET age = 99;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Update);
    auto& update = static_cast<UpdatePlanNode&>(*plan);

    ASSERT_EQ(update.assignments.size(), 1u);
    ASSERT_NE(update.assignments[0].value, nullptr);
    ASSERT_EQ(update.assignments[0].value->kind(), ExprKind::Literal);

    auto* literal = static_cast<LiteralExpr*>(update.assignments[0].value.get());
    ASSERT_EQ(literal->value.get_type_id(), TypeId::INTEGER);
    EXPECT_EQ(literal->value.get_integer(), 99);
}

// ===========================================================================
// DELETE planning
// ===========================================================================

// DELETE with no WHERE clause: where_clause must be nullptr (delete all rows).
TEST_F(PlannerTest, DeleteWithoutWhereClause) {
    auto stmt = parse_sql("DELETE FROM users;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Delete);

    auto& del = static_cast<DeletePlanNode&>(*plan);
    EXPECT_EQ(del.table_name, "users");
    EXPECT_EQ(del.where_clause, nullptr);
}

// DELETE with a WHERE clause: where_clause must be non-null.
TEST_F(PlannerTest, DeleteWithWhereClause) {
    auto stmt = parse_sql("DELETE FROM users WHERE id = 1;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Delete);

    auto& del = static_cast<DeletePlanNode&>(*plan);
    ASSERT_NE(del.where_clause, nullptr);
}

// Deleting from a nonexistent table must raise PlanError.
TEST_F(PlannerTest, DeleteFromNonexistentTableThrows) {
    auto stmt = parse_sql("DELETE FROM no_such_table;");
    ASSERT_NE(stmt, nullptr);

    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// ===========================================================================
// CREATE TABLE planning
// ===========================================================================

// A 2-column CREATE TABLE: table_name and the full column list are carried
// through into the CreateTablePlanNode.
TEST_F(PlannerTest, CreateTableTwoColumns) {
    auto stmt = parse_sql("CREATE TABLE products (id INT, name VARCHAR(30));");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::CreateTable);

    auto& create = static_cast<CreateTablePlanNode&>(*plan);
    EXPECT_EQ(create.table_name, "products");
    ASSERT_EQ(create.columns.size(), 2u);
    EXPECT_EQ(create.columns[0].name, "id");
    EXPECT_EQ(create.columns[1].name, "name");
}

// A single-column CREATE TABLE: smallest possible valid statement.
TEST_F(PlannerTest, CreateTableSingleColumn) {
    auto stmt = parse_sql("CREATE TABLE counters (value INT);");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::CreateTable);

    auto& create = static_cast<CreateTablePlanNode&>(*plan);
    EXPECT_EQ(create.table_name, "counters");
    ASSERT_EQ(create.columns.size(), 1u);
    EXPECT_EQ(create.columns[0].name, "value");
}

// A 3-column CREATE TABLE with mixed types, exercising a slightly larger
// column list than the 2-column case above.
TEST_F(PlannerTest, CreateTableThreeColumnsMixedTypes) {
    auto stmt = parse_sql(
        "CREATE TABLE orders (id INT, total DOUBLE, label VARCHAR(20));");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::CreateTable);

    auto& create = static_cast<CreateTablePlanNode&>(*plan);
    EXPECT_EQ(create.table_name, "orders");
    ASSERT_EQ(create.columns.size(), 3u);
    EXPECT_EQ(create.columns[0].type, TypeId::INTEGER);
    EXPECT_EQ(create.columns[1].type, TypeId::DOUBLE);
    EXPECT_EQ(create.columns[2].type, TypeId::VARCHAR);
}

// Duplicate column names within the same CREATE TABLE statement must raise
// PlanError. Column name comparison is exact (case-sensitive): "id" and "id"
// are flagged here as a literal duplicate.
TEST_F(PlannerTest, CreateTableDuplicateColumnNameThrows) {
    auto stmt = parse_sql("CREATE TABLE bad (id INT, id INT);");
    ASSERT_NE(stmt, nullptr);

    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// ===========================================================================
// CREATE INDEX planning
// ===========================================================================

// A valid CREATE INDEX on an existing table/column resolves cleanly.
TEST_F(PlannerTest, CreateIndexOnExistingColumn) {
    auto stmt = parse_sql("CREATE INDEX idx1 ON users (id);");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::CreateIndex);

    auto& idx = static_cast<CreateIndexPlanNode&>(*plan);
    EXPECT_EQ(idx.index_name, "idx1");
    EXPECT_EQ(idx.table_name, "users");
    EXPECT_EQ(idx.column_name, "id");
}

// Indexing a column that does not exist in the table's schema must raise
// PlanError.
TEST_F(PlannerTest, CreateIndexOnNonexistentColumnThrows) {
    auto stmt = parse_sql("CREATE INDEX idx2 ON users (nonexistent_col);");
    ASSERT_NE(stmt, nullptr);

    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// Creating an index on a table that does not exist must raise PlanError.
TEST_F(PlannerTest, CreateIndexOnNonexistentTableThrows) {
    auto stmt = parse_sql("CREATE INDEX idx3 ON no_such_table (id);");
    ASSERT_NE(stmt, nullptr);

    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// ===========================================================================
// DROP TABLE planning
// ===========================================================================

// Dropping an existing table resolves cleanly to a DropTablePlanNode.
TEST_F(PlannerTest, DropExistingTable) {
    auto stmt = parse_sql("DROP TABLE users;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::DropTable);

    auto& drop = static_cast<DropTablePlanNode&>(*plan);
    EXPECT_EQ(drop.table_name, "users");
}

// Dropping a nonexistent table must raise PlanError.
TEST_F(PlannerTest, DropNonexistentTableThrows) {
    auto stmt = parse_sql("DROP TABLE no_such_table;");
    ASSERT_NE(stmt, nullptr);

    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// ===========================================================================
// DROP INDEX planning
// ===========================================================================

// Dropping an index by name resolves cleanly to a DropIndexPlanNode with an
// empty output_schema, matching plan_node.hpp's leaf-node convention for
// DML/DDL statements that produce no result rows.
TEST_F(PlannerTest, DropIndexProducesDropIndexPlanNode) {
    auto stmt = parse_sql("DROP INDEX idx1;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::DropIndex);

    auto& drop = static_cast<DropIndexPlanNode&>(*plan);
    EXPECT_EQ(drop.index_name, "idx1");
    EXPECT_EQ(drop.output_schema.get_column_count(), 0u);
    EXPECT_TRUE(drop.children.empty());
}

// Unlike DROP TABLE, dropping an index that does not exist must NOT raise
// PlanError - Planner::plan_drop_index() deliberately performs no Catalog
// lookup (see planner.hpp's documented rationale), since
// Catalog::drop_index() is already a silent no-op for a missing index. This
// test pins down the intentional asymmetry with DropNonexistentTableThrows
// above.
TEST_F(PlannerTest, DropNonexistentIndexDoesNotThrow) {
    auto stmt = parse_sql("DROP INDEX no_such_index;");
    ASSERT_NE(stmt, nullptr);

    std::unique_ptr<PlanNode> plan;
    EXPECT_NO_THROW(plan = planner_->plan(*stmt));
    ASSERT_NE(plan, nullptr);
    ASSERT_EQ(plan->type(), PlanNodeType::DropIndex);

    auto& drop = static_cast<DropIndexPlanNode&>(*plan);
    EXPECT_EQ(drop.index_name, "no_such_index");
}

// ===========================================================================
// JOIN planning (Phase 4c-1)
// ===========================================================================

// Basic 2-table JOIN with aliases on both sides: the resulting JoinPlanNode's
// output_schema must concatenate the alias-qualified columns from both
// sides, in left-then-right order.
TEST_F(PlannerTest, JoinWithAliasesBuildsJoinPlanNode) {
    auto stmt = parse_sql(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Join);
    auto& join = static_cast<JoinPlanNode&>(*plan);

    EXPECT_EQ(join.kind, JoinKind::Inner);
    ASSERT_EQ(join.children.size(), 2u);
    EXPECT_EQ(join.children[0]->type(), PlanNodeType::SeqScan);
    EXPECT_EQ(join.children[1]->type(), PlanNodeType::SeqScan);

    // employees has 4 columns, departments has 2 - concatenated in order.
    ASSERT_EQ(join.output_schema.get_column_count(), 6u);
    EXPECT_EQ(join.output_schema.get_column(0).name, "e.id");
    EXPECT_EQ(join.output_schema.get_column(1).name, "e.name");
    EXPECT_EQ(join.output_schema.get_column(2).name, "e.dept_id");
    EXPECT_EQ(join.output_schema.get_column(3).name, "e.manager_id");
    EXPECT_EQ(join.output_schema.get_column(4).name, "d.id");
    EXPECT_EQ(join.output_schema.get_column(5).name, "d.name");
}

// No alias on either side: effective names fall back to the real table
// names, so columns are qualified as "employees.col"/"departments.col".
TEST_F(PlannerTest, JoinWithNoAliasUsesRealTableNames) {
    auto stmt = parse_sql(
        "SELECT * FROM employees JOIN departments ON employees.dept_id = departments.id;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Join);
    auto& join = static_cast<JoinPlanNode&>(*plan);

    ASSERT_EQ(join.output_schema.get_column_count(), 6u);
    EXPECT_EQ(join.output_schema.get_column(0).name, "employees.id");
    EXPECT_EQ(join.output_schema.get_column(4).name, "departments.id");
}

// Self-join: the same real table appears on both sides, distinguished only
// by their effective (alias) names - two distinctly-qualified copies of
// employees' own schema must appear in the combined output_schema.
TEST_F(PlannerTest, SelfJoinBuildsTwoDistinctlyQualifiedCopies) {
    auto stmt = parse_sql(
        "SELECT * FROM employees e1 JOIN employees e2 ON e1.manager_id = e2.id;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Join);
    auto& join = static_cast<JoinPlanNode&>(*plan);

    ASSERT_EQ(join.output_schema.get_column_count(), 8u);
    EXPECT_EQ(join.output_schema.get_column(0).name, "e1.id");
    EXPECT_EQ(join.output_schema.get_column(3).name, "e1.manager_id");
    EXPECT_EQ(join.output_schema.get_column(4).name, "e2.id");
    EXPECT_EQ(join.output_schema.get_column(7).name, "e2.manager_id");
}

// Both sides resolving to the same effective name (no alias on either side
// of a self-join) must raise PlanError - "duplicate table alias".
TEST_F(PlannerTest, DuplicateEffectiveAliasThrows) {
    auto stmt = parse_sql(
        "SELECT * FROM employees e JOIN departments e ON e.dept_id = e.id;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// Joining a nonexistent table must raise PlanError.
TEST_F(PlannerTest, JoinNonexistentTableThrows) {
    auto stmt = parse_sql(
        "SELECT * FROM employees e JOIN no_such_table x ON e.dept_id = x.id;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// An ON condition referencing a column that exists in neither joined table
// must raise PlanError.
TEST_F(PlannerTest, OnConditionReferencingNonexistentColumnThrows) {
    auto stmt = parse_sql(
        "SELECT * FROM employees e JOIN departments d ON e.no_such_col = d.id;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// Both joined tables have an "id" column; referencing it unqualified in
// WHERE is ambiguous and must raise PlanError.
TEST_F(PlannerTest, AmbiguousUnqualifiedColumnInWhereThrows) {
    auto stmt = parse_sql(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id WHERE id = 1;");
    ASSERT_NE(stmt, nullptr);
    EXPECT_THROW(planner_->plan(*stmt), PlanError);
}

// A non-join query with an explicitly table-qualified column reference (in
// WHERE here; SelectItem/OrderByClause/GroupByItem may also carry a
// table_name qualifier since Phase 4c-1b, see their docs) must still plan
// successfully exactly as before JOIN existed - regression check for
// ExprEvaluator-style fallback behavior (the qualifier is simply ignored
// since a non-join schema's columns are never dotted).
TEST_F(PlannerTest, NonJoinQueryWithTableQualifiedColumnStillPlans) {
    auto stmt = parse_sql("SELECT id FROM users WHERE users.id = 1;");
    ASSERT_NE(stmt, nullptr);

    std::unique_ptr<PlanNode> plan;
    EXPECT_NO_THROW(plan = planner_->plan(*stmt));
    ASSERT_NE(plan, nullptr);
    ASSERT_EQ(plan->type(), PlanNodeType::Projection);
    auto& proj = static_cast<ProjectionPlanNode&>(*plan);
    ASSERT_EQ(proj.output_schema.get_column_count(), 1u);
    EXPECT_EQ(proj.output_schema.get_column(0).name, "id");
}

// JOIN combined with WHERE plans successfully, with the Filter wrapping the
// JoinPlanNode.
TEST_F(PlannerTest, JoinWithWherePlansSuccessfully) {
    auto stmt = parse_sql(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id WHERE e.name = 'Alice';");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Filter);
    ASSERT_EQ(plan->children.size(), 1u);
    EXPECT_EQ(plan->children[0]->type(), PlanNodeType::Join);
}

// JOIN combined with ORDER BY plans successfully, with Sort wrapping the
// JoinPlanNode (no Projection for SELECT *). Sorts by dept_id (unique to
// employees) rather than "name" (ambiguous - exists in both joined tables).
TEST_F(PlannerTest, JoinWithOrderByPlansSuccessfully) {
    auto stmt = parse_sql(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id ORDER BY dept_id;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Sort);
    ASSERT_EQ(plan->children.size(), 1u);
    EXPECT_EQ(plan->children[0]->type(), PlanNodeType::Join);
}

// JOIN combined with a whole-table aggregate plans successfully.
TEST_F(PlannerTest, JoinWithWholeTableAggregatePlansSuccessfully) {
    auto stmt = parse_sql(
        "SELECT COUNT(*) FROM employees e JOIN departments d ON e.dept_id = d.id;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Aggregate);
    ASSERT_EQ(plan->children.size(), 1u);
    EXPECT_EQ(plan->children[0]->type(), PlanNodeType::Join);
}

// JOIN combined with GROUP BY + HAVING plans successfully - the canonical
// "count employees per department, filter by HAVING" query from the task
// description. Groups by dept_id (unique to employees, so unambiguous)
// rather than "name" (which exists in BOTH joined tables and would be
// rejected as an ambiguous unqualified reference - see
// AmbiguousUnqualifiedColumnInWhereThrows above for that same rule applied
// to WHERE).
TEST_F(PlannerTest, JoinWithGroupByAndHavingPlansSuccessfully) {
    auto stmt = parse_sql(
        "SELECT dept_id, COUNT(*) FROM employees e JOIN departments d ON e.dept_id = d.id "
        "GROUP BY dept_id HAVING COUNT(*) > 1;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::GroupAggregate);
    auto& grp = static_cast<GroupAggregatePlanNode&>(*plan);
    ASSERT_NE(grp.having_predicate, nullptr);
    ASSERT_EQ(grp.children.size(), 1u);
    EXPECT_EQ(grp.children[0]->type(), PlanNodeType::Join);

    // The GROUP BY column resolved to its actual (alias-qualified) name.
    ASSERT_EQ(grp.group_by_columns.size(), 1u);
    EXPECT_EQ(grp.group_by_columns[0], "e.dept_id");
}

// Phase 4c-2a: a JOIN chain of 2+ JoinClause entries (3+ tables) now builds
// successfully - the previous Phase 4c-1 cap of exactly one JoinClause has
// been lifted. The resulting tree is left-deep: the outermost JoinPlanNode's
// children[0] is itself a JoinPlanNode (the first two tables), children[1]
// is the third table's scan.
TEST_F(PlannerTest, ThreeTableJoinChainBuildsLeftDeep) {
    auto stmt = parse_sql(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id "
        "JOIN departments d2 ON d.id = d2.id;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Join);
    auto& outer_join = static_cast<JoinPlanNode&>(*plan);
    EXPECT_EQ(outer_join.kind, JoinKind::Inner);

    ASSERT_EQ(outer_join.children.size(), 2u);
    EXPECT_EQ(outer_join.children[0]->type(), PlanNodeType::Join);
    EXPECT_EQ(outer_join.children[1]->type(), PlanNodeType::SeqScan);

    auto& inner_join = static_cast<JoinPlanNode&>(*outer_join.children[0]);
    EXPECT_EQ(inner_join.kind, JoinKind::Inner);
    ASSERT_EQ(inner_join.children.size(), 2u);
    EXPECT_EQ(inner_join.children[0]->type(), PlanNodeType::SeqScan);
    EXPECT_EQ(inner_join.children[1]->type(), PlanNodeType::SeqScan);

    // Combined schema: employees(4) + departments(2) + departments(2) = 8.
    ASSERT_EQ(outer_join.output_schema.get_column_count(), 8u);
    EXPECT_EQ(outer_join.output_schema.get_column(0).name, "e.id");
    EXPECT_EQ(outer_join.output_schema.get_column(4).name, "d.id");
    EXPECT_EQ(outer_join.output_schema.get_column(6).name, "d2.id");
}

// A 2-table LEFT JOIN builds a single JoinPlanNode with kind == LeftOuter.
TEST_F(PlannerTest, TwoTableLeftJoinBuildsLeftOuterKind) {
    auto stmt = parse_sql(
        "SELECT * FROM employees e LEFT JOIN departments d ON e.dept_id = d.id;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Join);
    auto& join = static_cast<JoinPlanNode&>(*plan);
    EXPECT_EQ(join.kind, JoinKind::LeftOuter);
    ASSERT_EQ(join.output_schema.get_column_count(), 6u);
}

// LEFT OUTER JOIN (with explicit OUTER keyword) builds identically to a bare
// LEFT JOIN.
TEST_F(PlannerTest, TwoTableLeftOuterJoinBuildsLeftOuterKind) {
    auto stmt = parse_sql(
        "SELECT * FROM employees e LEFT OUTER JOIN departments d ON e.dept_id = d.id;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Join);
    auto& join = static_cast<JoinPlanNode&>(*plan);
    EXPECT_EQ(join.kind, JoinKind::LeftOuter);
}

// A 3-table chain may freely mix Inner and LeftOuter - each JoinPlanNode's
// kind matches its own source JoinClause's kind, independent of the others.
TEST_F(PlannerTest, ThreeTableChainMixesInnerAndLeftOuterKinds) {
    auto stmt = parse_sql(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id "
        "LEFT JOIN departments d2 ON d.id = d2.id;");
    ASSERT_NE(stmt, nullptr);

    auto plan = planner_->plan(*stmt);
    ASSERT_EQ(plan->type(), PlanNodeType::Join);
    auto& outer_join = static_cast<JoinPlanNode&>(*plan);
    EXPECT_EQ(outer_join.kind, JoinKind::LeftOuter);

    ASSERT_EQ(outer_join.children.size(), 2u);
    auto& inner_join = static_cast<JoinPlanNode&>(*outer_join.children[0]);
    EXPECT_EQ(inner_join.kind, JoinKind::Inner);
}
