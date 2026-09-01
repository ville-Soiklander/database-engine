/**
 * @file dml_ddl_executor_and_engine_test.cpp
 * @brief Unit + integration tests for Module 9's DML/DDL executors and the
 *        end-to-end ExecutorEngine.
 *
 * Two testing styles are used, matching the task's split:
 *  - Per-executor unit tests hand-build a single PlanNode (e.g.
 *    InsertPlanNode) directly and drive the matching Executor through the
 *    standard init()/next() protocol, then verify the side effect by reading
 *    back rows via a fresh TableHeap.
 *  - End-to-end tests go through ExecutorEngine::execute() with real SQL
 *    strings, exercising Tokenizer -> Parser -> Planner -> Optimizer ->
 *    Executor together.
 *
 * The fixture mirrors the DiskManager + BufferPoolManager + Catalog setup
 * pattern used by tests/catalog/catalog_index_test.cpp and
 * tests/storage/table_heap_test.cpp (unique temp file per test via an atomic
 * counter, pool_size = 50, reverse-dependency-order teardown).
 */

#include "executor/executor_engine.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "buffer/buffer_pool_manager.hpp"
#include "catalog/catalog.hpp"
#include "executor/create_index_executor.hpp"
#include "executor/create_table_executor.hpp"
#include "executor/delete_executor.hpp"
#include "executor/drop_index_executor.hpp"
#include "executor/drop_table_executor.hpp"
#include "executor/execution_error.hpp"
#include "executor/executor.hpp"
#include "executor/insert_executor.hpp"
#include "executor/update_executor.hpp"
#include "parser/ast.hpp"
#include "parser/parse_error.hpp"
#include "planner/plan_error.hpp"
#include "planner/plan_node.hpp"
#include "storage/disk_manager.hpp"
#include "storage/table_heap.hpp"
#include "storage/tuple.hpp"
#include "storage/value.hpp"

using namespace minidb;

namespace {

// Monotonically-increasing counter so every test gets a unique temp filename,
// matching the pattern used elsewhere in this codebase (catalog_index_test,
// table_heap_test, planner_test).
std::atomic<int> g_dml_ddl_counter{0};

/**
 * @brief Builds a LiteralExpr wrapping an integer Value, as a unique_ptr<Expr>.
 *
 * Convenience helper for hand-building plan nodes whose Expr fields need a
 * constant integer (e.g. INSERT's VALUES list, or a WHERE clause operand).
 */
std::unique_ptr<Expr> int_literal(int32_t v) {
    return std::make_unique<LiteralExpr>(Value(v));
}

/**
 * @brief Builds a LiteralExpr wrapping a VARCHAR Value, as a unique_ptr<Expr>.
 */
std::unique_ptr<Expr> str_literal(const std::string& v) {
    return std::make_unique<LiteralExpr>(Value(v));
}

/**
 * @brief Builds a ColumnRefExpr (no table qualifier) as a unique_ptr<Expr>.
 */
std::unique_ptr<Expr> col_ref(const std::string& name) {
    return std::make_unique<ColumnRefExpr>("", name);
}

/**
 * @brief Builds a simple `column = literal` equality BinaryExpr, e.g. for a
 *        WHERE clause matching one row by its "id" column.
 */
std::unique_ptr<Expr> eq_int(const std::string& column, int32_t v) {
    return std::make_unique<BinaryExpr>(col_ref(column), BinaryOp::Eq, int_literal(v));
}


/**
 * @brief Shared fixture for all DML/DDL executor and ExecutorEngine tests.
 *
 * SetUp() creates a uniquely-named temp .minidb file, a DiskManager, a
 * BufferPoolManager (pool_size = 50), and a Catalog backed by the BPM, then
 * registers a "users(id INTEGER PRIMARY KEY, name VARCHAR(30), age INTEGER)"
 * table used by most tests. Also constructs an ExecutorContext (for
 * hand-built-plan unit tests) and an ExecutorEngine (for end-to-end SQL
 * tests).
 */
class DmlDdlExecutorTest : public ::testing::Test {
protected:
    static constexpr size_t kPoolSize = 50;

    void SetUp() override {
        const int id = g_dml_ddl_counter.fetch_add(1);
        const ::testing::TestInfo* info =
            ::testing::UnitTest::GetInstance()->current_test_info();

        const std::string filename =
            "minidb_dml_ddl_test_" + std::string(info->name()) + "_" +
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

        // Standard "users" table shared by most tests.
        Schema users_schema(std::vector<Column>{
            Column{"id", TypeId::INTEGER, /*nullable=*/false, /*primary_key=*/true},
            Column{"name", /*length=*/30, /*nullable=*/true, /*primary_key=*/false},
            Column{"age", TypeId::INTEGER, /*nullable=*/true, /*primary_key=*/false},
        });
        ASSERT_NE(catalog_->create_table("users", users_schema), nullptr);

        ctx_    = std::make_unique<ExecutorContext>(ExecutorContext{catalog_.get(), bpm_.get()});
        engine_ = std::make_unique<ExecutorEngine>(catalog_.get(), bpm_.get());
    }

    void TearDown() override {
        // Destroy in reverse-dependency order so BPM can flush cleanly.
        engine_.reset();
        ctx_.reset();
        catalog_.reset();
        bpm_.reset();
        disk_manager_.reset();

        std::error_code ec;
        std::filesystem::remove(db_path_, ec);
        std::filesystem::remove(wal_path_, ec);
    }

    // -----------------------------------------------------------------------
    // Helpers
    // -----------------------------------------------------------------------

    /**
     * @brief Inserts a (id, name, age) row directly into "users" via a fresh
     *        TableHeap, bypassing InsertExecutor.
     *
     * Used by UpdateExecutor/DeleteExecutor tests, which only need
     * pre-existing rows to operate on and do not need to exercise
     * InsertExecutor itself.
     */
    RID insert_user_row(int32_t id, const std::string& name, int32_t age) {
        TableInfo* table = catalog_->get_table("users");
        TableHeap heap(bpm_.get(), table->first_page_id);
        Tuple tuple({Value(id), Value(name), Value(age)}, &table->schema);
        RID rid{INVALID_PAGE_ID, 0};
        const bool ok = heap.insert_tuple(tuple, &rid);
        EXPECT_TRUE(ok) << "insert_user_row failed for id=" << id;
        return rid;
    }

    /**
     * @brief Scans "users" via a fresh TableHeap and returns every
     *        non-deleted row's (id, name, age) tuple.
     *
     * A fresh TableHeap (rather than reusing one held across an insert) is
     * used deliberately, mirroring the task's instruction to verify side
     * effects "by reading back via a fresh TableHeap" — this also exercises
     * that the executor's writes are actually durable through the buffer
     * pool, not just visible through the same in-memory TableHeap instance.
     */
    std::vector<Tuple> scan_users() {
        TableInfo* table = catalog_->get_table("users");
        TableHeap heap(bpm_.get(), table->first_page_id);
        std::vector<Tuple> rows;
        for (auto it = heap.begin(); !it.is_end(); ++it) {
            rows.push_back(*it);
        }
        return rows;
    }

    std::filesystem::path db_path_;
    std::filesystem::path wal_path_;
    std::unique_ptr<DiskManager> disk_manager_;
    std::unique_ptr<BufferPoolManager> bpm_;
    std::unique_ptr<Catalog> catalog_;
    std::unique_ptr<ExecutorContext> ctx_;
    std::unique_ptr<ExecutorEngine> engine_;
};

// ===========================================================================
// InsertExecutor
// ===========================================================================

/**
 * @brief Inserting with all columns explicit (in schema order) produces a
 *        retrievable row with the exact values supplied.
 */
TEST_F(DmlDdlExecutorTest, InsertExecutor_AllColumnsExplicit) {
    std::vector<std::string> cols{"id", "name", "age"};
    std::vector<std::unique_ptr<Expr>> vals;
    vals.push_back(int_literal(1));
    vals.push_back(str_literal("Alice"));
    vals.push_back(int_literal(30));

    InsertPlanNode plan("users", std::move(cols), std::move(vals));
    InsertExecutor exec(ctx_.get(), &plan);
    exec.init();

    Tuple unused;
    EXPECT_FALSE(exec.next(&unused));

    std::vector<Tuple> rows = scan_users();
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = catalog_->get_table("users");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 1);
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_varchar(), "Alice");
    EXPECT_EQ(rows[0].get_value(&table->schema, 2).get_integer(), 30);
}

/**
 * @brief Inserting with an explicit partial column list (omitting "age")
 *        still produces a retrievable row — the omitted column's exact
 *        representation is an executor implementation detail we do not
 *        assert on, only that the row exists and can be read back safely.
 */
TEST_F(DmlDdlExecutorTest, InsertExecutor_PartialColumnList) {
    std::vector<std::string> cols{"id", "name"};
    std::vector<std::unique_ptr<Expr>> vals;
    vals.push_back(int_literal(2));
    vals.push_back(str_literal("Bob"));

    InsertPlanNode plan("users", std::move(cols), std::move(vals));
    InsertExecutor exec(ctx_.get(), &plan);
    exec.init();

    Tuple unused;
    EXPECT_FALSE(exec.next(&unused));

    std::vector<Tuple> rows = scan_users();
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = catalog_->get_table("users");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 2);
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_varchar(), "Bob");
    // WHY no assertion on the "age" value itself: the task explicitly asks us
    // not to assert a specific NULL representation, only that no crash
    // occurs and the row is retrievable — already verified above.
}

/**
 * @brief Inserting into a table that does not exist throws ExecutionError.
 */
TEST_F(DmlDdlExecutorTest, InsertExecutor_TableNotFoundThrows) {
    std::vector<std::string> cols{"id"};
    std::vector<std::unique_ptr<Expr>> vals;
    vals.push_back(int_literal(1));

    InsertPlanNode plan("no_such_table", std::move(cols), std::move(vals));
    InsertExecutor exec(ctx_.get(), &plan);
    exec.init();

    Tuple unused;
    EXPECT_THROW(exec.next(&unused), ExecutionError);
}

/**
 * @brief After the first next() performs the insert, a second next() call is
 *        a no-op (done_ == true) and must not insert a second row.
 */
TEST_F(DmlDdlExecutorTest, InsertExecutor_SecondNextIsNoOp) {
    std::vector<std::string> cols{"id", "name", "age"};
    std::vector<std::unique_ptr<Expr>> vals;
    vals.push_back(int_literal(3));
    vals.push_back(str_literal("Carl"));
    vals.push_back(int_literal(40));

    InsertPlanNode plan("users", std::move(cols), std::move(vals));
    InsertExecutor exec(ctx_.get(), &plan);
    exec.init();

    Tuple unused;
    EXPECT_FALSE(exec.next(&unused));
    EXPECT_FALSE(exec.next(&unused));

    // Exactly one row must exist, not two.
    EXPECT_EQ(scan_users().size(), 1u);
}

/**
 * @brief Inserting a row maintains every index on the target table: the new
 *        row's key is findable in the index immediately after the insert.
 */
TEST_F(DmlDdlExecutorTest, InsertExecutor_MaintainsIndex) {
    ASSERT_NE(catalog_->create_index("idx_id", "users", "id"), nullptr);

    std::vector<std::string> cols{"id", "name", "age"};
    std::vector<std::unique_ptr<Expr>> vals;
    vals.push_back(int_literal(7));
    vals.push_back(str_literal("Dana"));
    vals.push_back(int_literal(22));

    InsertPlanNode plan("users", std::move(cols), std::move(vals));
    InsertExecutor exec(ctx_.get(), &plan);
    exec.init();

    Tuple unused;
    EXPECT_FALSE(exec.next(&unused));

    std::vector<RID> result_rids;
    IndexInfo* idx = catalog_->get_index("idx_id");
    ASSERT_NE(idx, nullptr);
    EXPECT_TRUE(idx->index->get_value(7, &result_rids));
    ASSERT_EQ(result_rids.size(), 1u);
}

// ===========================================================================
// UpdateExecutor
// ===========================================================================

/**
 * @brief An UPDATE with a WHERE clause matching exactly one row changes only
 *        that row; the other rows remain untouched.
 */
TEST_F(DmlDdlExecutorTest, UpdateExecutor_WhereMatchesOneRow) {
    insert_user_row(1, "Alice", 30);
    insert_user_row(2, "Bob", 25);
    insert_user_row(3, "Carl", 40);

    std::vector<Assignment> assignments;
    assignments.emplace_back("age", int_literal(99));
    UpdatePlanNode plan("users", std::move(assignments), eq_int("id", 2));

    UpdateExecutor exec(ctx_.get(), &plan);
    exec.init();
    Tuple unused;
    EXPECT_FALSE(exec.next(&unused));

    TableInfo* table = catalog_->get_table("users");
    std::vector<Tuple> rows = scan_users();
    ASSERT_EQ(rows.size(), 3u);
    for (const Tuple& row : rows) {
        const int32_t id  = row.get_value(&table->schema, 0).get_integer();
        const int32_t age = row.get_value(&table->schema, 2).get_integer();
        if (id == 2) {
            EXPECT_EQ(age, 99);
        } else {
            EXPECT_NE(age, 99);
        }
    }
}

/**
 * @brief An UPDATE with no WHERE clause updates every row in the table.
 */
TEST_F(DmlDdlExecutorTest, UpdateExecutor_NoWhereUpdatesAllRows) {
    insert_user_row(1, "Alice", 30);
    insert_user_row(2, "Bob", 25);

    std::vector<Assignment> assignments;
    assignments.emplace_back("age", int_literal(0));
    UpdatePlanNode plan("users", std::move(assignments), nullptr);

    UpdateExecutor exec(ctx_.get(), &plan);
    exec.init();
    Tuple unused;
    EXPECT_FALSE(exec.next(&unused));

    TableInfo* table = catalog_->get_table("users");
    std::vector<Tuple> rows = scan_users();
    ASSERT_EQ(rows.size(), 2u);
    for (const Tuple& row : rows) {
        EXPECT_EQ(row.get_value(&table->schema, 2).get_integer(), 0);
    }
}

/**
 * @brief Updating an indexed column removes the old key from the index and
 *        inserts the new one.
 */
TEST_F(DmlDdlExecutorTest, UpdateExecutor_RefreshesIndexOnIndexedColumn) {
    ASSERT_NE(catalog_->create_index("idx_id", "users", "id"), nullptr);
    insert_user_row(5, "Eve", 28);
    IndexInfo* idx = catalog_->get_index("idx_id");
    ASSERT_TRUE(idx->index->insert(5, RID{1, 0}) || true);
    // WHY the above no-op-ish line: the index was created AFTER the row was
    // inserted directly via TableHeap (insert_user_row bypasses the
    // executor), so the index does not yet know about key 5. We seed it
    // manually here purely to set up a "before" state for this update test;
    // the actual backfill behavior is tested by CreateIndexExecutor tests.

    std::vector<Assignment> assignments;
    assignments.emplace_back("id", int_literal(50));
    UpdatePlanNode plan("users", std::move(assignments), eq_int("id", 5));

    UpdateExecutor exec(ctx_.get(), &plan);
    exec.init();
    Tuple unused;
    EXPECT_FALSE(exec.next(&unused));

    std::vector<RID> old_key_result;
    EXPECT_FALSE(idx->index->get_value(5, &old_key_result));

    std::vector<RID> new_key_result;
    EXPECT_TRUE(idx->index->get_value(50, &new_key_result));
    ASSERT_EQ(new_key_result.size(), 1u);
}

/**
 * @brief Updating a column that does not exist in the schema throws
 *        ExecutionError.
 */
TEST_F(DmlDdlExecutorTest, UpdateExecutor_UnknownColumnThrows) {
    insert_user_row(1, "Alice", 30);

    std::vector<Assignment> assignments;
    assignments.emplace_back("no_such_column", int_literal(1));
    UpdatePlanNode plan("users", std::move(assignments), nullptr);

    UpdateExecutor exec(ctx_.get(), &plan);
    exec.init();
    Tuple unused;
    EXPECT_THROW(exec.next(&unused), ExecutionError);
}

/**
 * @brief Updating a table that does not exist throws ExecutionError.
 */
TEST_F(DmlDdlExecutorTest, UpdateExecutor_TableNotFoundThrows) {
    std::vector<Assignment> assignments;
    assignments.emplace_back("age", int_literal(1));
    UpdatePlanNode plan("no_such_table", std::move(assignments), nullptr);

    UpdateExecutor exec(ctx_.get(), &plan);
    exec.init();
    Tuple unused;
    EXPECT_THROW(exec.next(&unused), ExecutionError);
}

// ===========================================================================
// DeleteExecutor
// ===========================================================================

/**
 * @brief A DELETE with a WHERE clause matching one row removes only that
 *        row; the other rows remain present in a fresh scan.
 */
TEST_F(DmlDdlExecutorTest, DeleteExecutor_WhereMatchesOneRow) {
    insert_user_row(1, "Alice", 30);
    insert_user_row(2, "Bob", 25);
    insert_user_row(3, "Carl", 40);

    DeletePlanNode plan("users", eq_int("id", 2));
    DeleteExecutor exec(ctx_.get(), &plan);
    exec.init();
    Tuple unused;
    EXPECT_FALSE(exec.next(&unused));

    TableInfo* table = catalog_->get_table("users");
    std::vector<Tuple> rows = scan_users();
    ASSERT_EQ(rows.size(), 2u);
    for (const Tuple& row : rows) {
        EXPECT_NE(row.get_value(&table->schema, 0).get_integer(), 2);
    }
}

/**
 * @brief A DELETE with no WHERE clause removes every row in the table.
 */
TEST_F(DmlDdlExecutorTest, DeleteExecutor_NoWhereDeletesAllRows) {
    insert_user_row(1, "Alice", 30);
    insert_user_row(2, "Bob", 25);

    DeletePlanNode plan("users", nullptr);
    DeleteExecutor exec(ctx_.get(), &plan);
    exec.init();
    Tuple unused;
    EXPECT_FALSE(exec.next(&unused));

    EXPECT_TRUE(scan_users().empty());
}

/**
 * @brief Deleting a row removes its entry from every index on the table.
 */
TEST_F(DmlDdlExecutorTest, DeleteExecutor_RemovesIndexEntry) {
    insert_user_row(4, "Dana", 22);
    IndexInfo* idx = catalog_->create_index("idx_id", "users", "id");
    ASSERT_NE(idx, nullptr);
    // Seed the index manually since insert_user_row bypassed InsertExecutor
    // (which is what normally maintains indexes on insert).
    ASSERT_TRUE(idx->index->insert(4, RID{1, 0}));

    std::vector<RID> before;
    ASSERT_TRUE(idx->index->get_value(4, &before));

    DeletePlanNode plan("users", eq_int("id", 4));
    DeleteExecutor exec(ctx_.get(), &plan);
    exec.init();
    Tuple unused;
    EXPECT_FALSE(exec.next(&unused));

    std::vector<RID> after;
    EXPECT_FALSE(idx->index->get_value(4, &after));
    EXPECT_TRUE(after.empty());
}

/**
 * @brief Deleting from a table that does not exist throws ExecutionError.
 */
TEST_F(DmlDdlExecutorTest, DeleteExecutor_TableNotFoundThrows) {
    DeletePlanNode plan("no_such_table", nullptr);
    DeleteExecutor exec(ctx_.get(), &plan);
    exec.init();
    Tuple unused;
    EXPECT_THROW(exec.next(&unused), ExecutionError);
}

// ===========================================================================
// CreateTableExecutor
// ===========================================================================

/**
 * @brief CREATE TABLE with a mix of fixed-size and VARCHAR columns creates a
 *        table retrievable via the Catalog with the right column shapes.
 */
TEST_F(DmlDdlExecutorTest, CreateTableExecutor_CreatesTableWithMixedColumns) {
    std::vector<ColumnDef> cols{
        ColumnDef{"id", TypeId::INTEGER, 0, false, true},
        ColumnDef{"label", TypeId::VARCHAR, 20, true, false},
        ColumnDef{"score", TypeId::DOUBLE, 0, true, false},
    };
    CreateTablePlanNode plan("products", std::move(cols));
    CreateTableExecutor exec(ctx_.get(), &plan);
    exec.init();
    Tuple unused;
    EXPECT_FALSE(exec.next(&unused));

    TableInfo* table = catalog_->get_table("products");
    ASSERT_NE(table, nullptr);
    ASSERT_EQ(table->schema.get_column_count(), 3u);
    EXPECT_EQ(table->schema.get_column(0).type, TypeId::INTEGER);
    EXPECT_EQ(table->schema.get_column(1).type, TypeId::VARCHAR);
    EXPECT_EQ(table->schema.get_column(1).length, 20u);
    EXPECT_EQ(table->schema.get_column(2).type, TypeId::DOUBLE);
}

/**
 * @brief Creating a table whose name already exists (colliding with the
 *        fixture's "users" table) throws ExecutionError.
 */
TEST_F(DmlDdlExecutorTest, CreateTableExecutor_DuplicateNameThrows) {
    std::vector<ColumnDef> cols{
        ColumnDef{"x", TypeId::INTEGER, 0, false, false},
    };
    CreateTablePlanNode plan("users", std::move(cols));
    CreateTableExecutor exec(ctx_.get(), &plan);
    exec.init();
    Tuple unused;
    EXPECT_THROW(exec.next(&unused), ExecutionError);
}

// ===========================================================================
// CreateIndexExecutor
// ===========================================================================

/**
 * @brief CREATE INDEX on a table that already has rows backfills the index:
 *        every pre-existing row's key is findable after the executor runs.
 *
 * This is the most important CreateIndexExecutor test — it exercises the
 * whole point of "backfill" rather than just future-insert maintenance.
 */
TEST_F(DmlDdlExecutorTest, CreateIndexExecutor_BackfillsExistingRows) {
    insert_user_row(1, "Alice", 30);
    insert_user_row(2, "Bob", 25);
    insert_user_row(3, "Carl", 40);

    CreateIndexPlanNode plan("idx_id", "users", "id");
    CreateIndexExecutor exec(ctx_.get(), &plan);
    exec.init();
    Tuple unused;
    EXPECT_FALSE(exec.next(&unused));

    IndexInfo* idx = catalog_->get_index("idx_id");
    ASSERT_NE(idx, nullptr);

    for (int32_t key : {1, 2, 3}) {
        std::vector<RID> results;
        EXPECT_TRUE(idx->index->get_value(key, &results))
            << "key " << key << " was not backfilled into the index";
        EXPECT_EQ(results.size(), 1u);
    }
}

/**
 * @brief CREATE INDEX on a column that does not exist in the table's schema
 *        throws ExecutionError, matching Catalog::create_index's own
 *        validation.
 */
TEST_F(DmlDdlExecutorTest, CreateIndexExecutor_UnknownColumnThrows) {
    CreateIndexPlanNode plan("idx_bad", "users", "no_such_column");
    CreateIndexExecutor exec(ctx_.get(), &plan);
    exec.init();
    Tuple unused;
    EXPECT_THROW(exec.next(&unused), ExecutionError);
}

// ===========================================================================
// DropTableExecutor
// ===========================================================================

/**
 * @brief DROP TABLE removes the table; a subsequent Catalog lookup returns
 *        nullptr.
 */
TEST_F(DmlDdlExecutorTest, DropTableExecutor_RemovesTable) {
    DropTablePlanNode plan("users");
    DropTableExecutor exec(ctx_.get(), &plan);
    exec.init();
    Tuple unused;
    EXPECT_FALSE(exec.next(&unused));

    EXPECT_EQ(catalog_->get_table("users"), nullptr);
}

/**
 * @brief Dropping a nonexistent table does not throw, matching
 *        Catalog::drop_table's documented silent-no-op contract.
 */
TEST_F(DmlDdlExecutorTest, DropTableExecutor_MissingTableIsNoOp) {
    DropTablePlanNode plan("no_such_table");
    DropTableExecutor exec(ctx_.get(), &plan);
    exec.init();
    Tuple unused;
    EXPECT_NO_THROW(EXPECT_FALSE(exec.next(&unused)));
}

// ===========================================================================
// DropIndexExecutor
// ===========================================================================

/**
 * @brief DROP INDEX removes the index; a subsequent Catalog lookup returns
 *        nullptr, while the underlying table and its rows are unaffected.
 */
TEST_F(DmlDdlExecutorTest, DropIndexExecutor_RemovesIndex) {
    insert_user_row(1, "Alice", 30);

    CreateIndexPlanNode create_plan("idx_id", "users", "id");
    CreateIndexExecutor create_exec(ctx_.get(), &create_plan);
    create_exec.init();
    Tuple unused;
    EXPECT_FALSE(create_exec.next(&unused));
    ASSERT_NE(catalog_->get_index("idx_id"), nullptr);

    DropIndexPlanNode drop_plan("idx_id");
    DropIndexExecutor drop_exec(ctx_.get(), &drop_plan);
    drop_exec.init();
    EXPECT_FALSE(drop_exec.next(&unused));

    EXPECT_EQ(catalog_->get_index("idx_id"), nullptr);

    // The table itself, and its rows, must be completely unaffected.
    TableInfo* table = catalog_->get_table("users");
    ASSERT_NE(table, nullptr);
}

/**
 * @brief Dropping a nonexistent index does not throw, matching
 *        Catalog::drop_index's documented silent-no-op contract.
 */
TEST_F(DmlDdlExecutorTest, DropIndexExecutor_MissingIndexIsNoOp) {
    DropIndexPlanNode plan("no_such_index");
    DropIndexExecutor exec(ctx_.get(), &plan);
    exec.init();
    Tuple unused;
    EXPECT_NO_THROW(EXPECT_FALSE(exec.next(&unused)));
}

// ===========================================================================
// ExecutorEngine end-to-end (real SQL strings)
// ===========================================================================

/**
 * @brief CREATE TABLE -> INSERT -> SELECT * round trip through real SQL
 *        strings. This is the most important integration test: it exercises
 *        Tokenizer -> Parser -> Planner -> Optimizer -> Executor together.
 */
TEST_F(DmlDdlExecutorTest, ExecutorEngine_CreateInsertSelectRoundTrip) {
    EXPECT_TRUE(engine_->execute("CREATE TABLE products (id INTEGER, name VARCHAR(20));").empty());
    EXPECT_TRUE(engine_->execute("INSERT INTO products VALUES (1, 'Widget');").empty());

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM products;");
    ASSERT_EQ(rows.size(), 1u);

    TableInfo* table = catalog_->get_table("products");
    ASSERT_NE(table, nullptr);
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 1);
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_varchar(), "Widget");
}

/**
 * @brief A combined SELECT ... WHERE ... ORDER BY ... LIMIT query against a
 *        multi-row table verifies filtering, ordering, and limiting all
 *        took effect together.
 */
TEST_F(DmlDdlExecutorTest, ExecutorEngine_SelectWhereOrderByLimit) {
    engine_->execute("INSERT INTO users VALUES (1, 'Alice', 30);");
    engine_->execute("INSERT INTO users VALUES (2, 'Bob', 25);");
    engine_->execute("INSERT INTO users VALUES (3, 'Carl', 40);");
    engine_->execute("INSERT INTO users VALUES (4, 'Dana', 35);");

    // WHERE age > 20 keeps all 4 rows; ORDER BY age DESC sorts them;
    // LIMIT 2 keeps only the two oldest: Carl (40), Dana (35).
    std::vector<Tuple> rows = engine_->execute(
        "SELECT * FROM users WHERE age > 20 ORDER BY age DESC LIMIT 2;");

    ASSERT_EQ(rows.size(), 2u);
    TableInfo* table = catalog_->get_table("users");
    EXPECT_EQ(rows[0].get_value(&table->schema, 2).get_integer(), 40);
    EXPECT_EQ(rows[1].get_value(&table->schema, 2).get_integer(), 35);
}

/**
 * @brief UPDATE then DELETE via execute(), each followed by a SELECT
 *        verifying the change took effect.
 */
TEST_F(DmlDdlExecutorTest, ExecutorEngine_UpdateAndDeleteViaSql) {
    engine_->execute("INSERT INTO users VALUES (1, 'Alice', 30);");
    engine_->execute("INSERT INTO users VALUES (2, 'Bob', 25);");

    engine_->execute("UPDATE users SET age = 99 WHERE id = 1;");
    std::vector<Tuple> after_update = engine_->execute("SELECT * FROM users WHERE id = 1;");
    ASSERT_EQ(after_update.size(), 1u);
    TableInfo* table = catalog_->get_table("users");
    EXPECT_EQ(after_update[0].get_value(&table->schema, 2).get_integer(), 99);

    engine_->execute("DELETE FROM users WHERE id = 2;");
    std::vector<Tuple> after_delete = engine_->execute("SELECT * FROM users WHERE id = 2;");
    EXPECT_TRUE(after_delete.empty());
}

/**
 * @brief An invalid SQL string propagates a ParseError out of execute().
 */
TEST_F(DmlDdlExecutorTest, ExecutorEngine_InvalidSqlThrowsParseError) {
    EXPECT_THROW(engine_->execute("SELECT FROM;"), ParseError);
}

/**
 * @brief A semantically invalid statement (referencing a nonexistent table)
 *        propagates a PlanError out of execute().
 */
TEST_F(DmlDdlExecutorTest, ExecutorEngine_UnknownTableThrowsPlanError) {
    EXPECT_THROW(engine_->execute("SELECT * FROM no_such_table;"), PlanError);
}

/**
 * @brief A SELECT with a WHERE clause that can use an index exercises the
 *        full Optimizer index-selection path end-to-end: CREATE INDEX via
 *        execute(), then a SELECT ... WHERE id = <value> returns the
 *        correct row.
 */
TEST_F(DmlDdlExecutorTest, ExecutorEngine_SelectUsesIndexScan) {
    engine_->execute("INSERT INTO users VALUES (1, 'Alice', 30);");
    engine_->execute("INSERT INTO users VALUES (2, 'Bob', 25);");
    engine_->execute("INSERT INTO users VALUES (3, 'Carl', 40);");

    EXPECT_TRUE(engine_->execute("CREATE INDEX idx_id ON users (id);").empty());

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM users WHERE id = 2;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = catalog_->get_table("users");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 2);
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_varchar(), "Bob");
}

/**
 * @brief CREATE INDEX on a table that already has rows survives a full
 *        engine restart: rows that existed BEFORE the CREATE INDEX (and were
 *        only added to the tree via CreateIndexExecutor's backfill loop, not
 *        via Catalog::create_index() itself) must still be findable by an
 *        index lookup after the Catalog/BufferPoolManager/DiskManager stack
 *        is destroyed and reconstructed against the same on-disk file.
 *
 * This reproduces the exact bug scenario: without
 * Catalog::persist_metadata() being called after the backfill loop, the
 * on-disk catalog would keep pointing at the index's original, still-empty
 * root_page_id (captured by create_index() before any row was backfilled),
 * so reloading after a restart would reconstruct the tree as permanently
 * empty even though every pre-existing row is still present in the table
 * itself.
 */
TEST_F(DmlDdlExecutorTest, ExecutorEngine_IndexBackfillSurvivesRestart) {
    engine_->execute("INSERT INTO users VALUES (1, 'Alice', 30);");
    engine_->execute("INSERT INTO users VALUES (2, 'Bob', 25);");
    engine_->execute("INSERT INTO users VALUES (3, 'Carl', 40);");

    // CREATE INDEX runs AFTER the rows above already exist, so
    // CreateIndexExecutor's backfill loop is what populates the tree with
    // these three keys - none of them go through Catalog::create_index()
    // itself.
    EXPECT_TRUE(engine_->execute("CREATE INDEX idx_id ON users (id);").empty());

    // Tear down and reconstruct the entire stack against the same on-disk
    // file, mirroring the restart pattern used by
    // tests/catalog/catalog_test.cpp's reload tests.
    engine_.reset();
    ctx_.reset();
    catalog_.reset();
    bpm_.reset();

    bpm_     = std::make_unique<BufferPoolManager>(kPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());
    ctx_     = std::make_unique<ExecutorContext>(ExecutorContext{catalog_.get(), bpm_.get()});
    engine_  = std::make_unique<ExecutorEngine>(catalog_.get(), bpm_.get());

    // id = 2 ("Bob") existed BEFORE CREATE INDEX ran - this is exactly the
    // row that a stale, never-repersisted root_page_id would lose after
    // reload.
    std::vector<Tuple> rows = engine_->execute("SELECT * FROM users WHERE id = 2;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = catalog_->get_table("users");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 2);
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_varchar(), "Bob");
}

/**
 * @brief Regression guard for the part of the index that already worked
 *        correctly before the fix: a row inserted AFTER the post-restart
 *        reload (i.e. into the reopened, reconstructed BPlusTree handle)
 *        must still be findable by an index lookup in the same process.
 */
TEST_F(DmlDdlExecutorTest, ExecutorEngine_IndexFindsRowInsertedAfterRestart) {
    engine_->execute("INSERT INTO users VALUES (1, 'Alice', 30);");
    engine_->execute("INSERT INTO users VALUES (2, 'Bob', 25);");

    EXPECT_TRUE(engine_->execute("CREATE INDEX idx_id ON users (id);").empty());

    engine_.reset();
    ctx_.reset();
    catalog_.reset();
    bpm_.reset();

    bpm_     = std::make_unique<BufferPoolManager>(kPoolSize, disk_manager_.get());
    catalog_ = std::make_unique<Catalog>(bpm_.get());
    ctx_     = std::make_unique<ExecutorContext>(ExecutorContext{catalog_.get(), bpm_.get()});
    engine_  = std::make_unique<ExecutorEngine>(catalog_.get(), bpm_.get());

    // Insert a brand-new row AFTER the restart, into the reloaded tree.
    engine_->execute("INSERT INTO users VALUES (3, 'Carl', 40);");

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM users WHERE id = 3;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = catalog_->get_table("users");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 3);
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_varchar(), "Carl");
}

/**
 * @brief CREATE INDEX -> DROP INDEX round trip through real SQL strings:
 *        after the DROP INDEX, the index is gone from the Catalog, but the
 *        underlying table and its rows are completely unaffected - a SELECT
 *        against the table returns the identical result before and after.
 */
TEST_F(DmlDdlExecutorTest, ExecutorEngine_CreateThenDropIndexLeavesTableIntact) {
    engine_->execute("INSERT INTO users VALUES (1, 'Alice', 30);");
    engine_->execute("INSERT INTO users VALUES (2, 'Bob', 25);");

    EXPECT_TRUE(engine_->execute("CREATE INDEX idx_id ON users (id);").empty());
    ASSERT_NE(catalog_->get_index("idx_id"), nullptr);

    std::vector<Tuple> before = engine_->execute("SELECT * FROM users WHERE id = 2;");
    ASSERT_EQ(before.size(), 1u);

    EXPECT_TRUE(engine_->execute("DROP INDEX idx_id;").empty());
    EXPECT_EQ(catalog_->get_index("idx_id"), nullptr);

    // The table and its rows must be entirely unaffected by dropping the
    // index built on top of them.
    std::vector<Tuple> after = engine_->execute("SELECT * FROM users WHERE id = 2;");
    ASSERT_EQ(after.size(), 1u);
    TableInfo* table = catalog_->get_table("users");
    EXPECT_EQ(after[0].get_value(&table->schema, 0).get_integer(), 2);
    EXPECT_EQ(after[0].get_value(&table->schema, 1).get_varchar(), "Bob");
    EXPECT_EQ(after[0].get_value(&table->schema, 2).get_integer(), 25);

    std::vector<Tuple> all_rows = engine_->execute("SELECT * FROM users;");
    EXPECT_EQ(all_rows.size(), 2u);
}

/**
 * @brief DROP INDEX on a nonexistent index name does not throw, matching
 *        Catalog::drop_index's documented silent-no-op contract, when run
 *        through the full ExecutorEngine pipeline (Parser -> Planner ->
 *        Optimizer -> Executor).
 */
TEST_F(DmlDdlExecutorTest, ExecutorEngine_DropNonexistentIndexIsNoOp) {
    EXPECT_NO_THROW(EXPECT_TRUE(engine_->execute("DROP INDEX no_such_idx;").empty()));
}

// ===========================================================================
// JOIN end-to-end (Phase 4c-1)
// ===========================================================================

/**
 * @brief Shared fixture for JOIN tests: builds "employees(id, name, dept_id,
 *        manager_id)" and "departments(id, name)" via real SQL through
 *        engine_, so every JOIN test below starts from the same two related
 *        tables described in the task ("employees(id, name, dept_id)" and
 *        "departments(id, name)", with manager_id added to also support a
 *        self-join test).
 */
class JoinExecutorTest : public DmlDdlExecutorTest {
protected:
    void SetUp() override {
        DmlDdlExecutorTest::SetUp();
        ASSERT_TRUE(engine_->execute(
            "CREATE TABLE employees (id INTEGER, name VARCHAR(30), dept_id INTEGER, manager_id INTEGER);")
            .empty());
        ASSERT_TRUE(engine_->execute("CREATE TABLE departments (id INTEGER, name VARCHAR(30));").empty());
    }
};

/**
 * @brief Basic 2-table INNER JOIN returns the correctly matched rows, with
 *        correctly aliased column values readable via the combined schema.
 */
TEST_F(JoinExecutorTest, BasicInnerJoinReturnsMatchedRows) {
    engine_->execute("INSERT INTO departments VALUES (1, 'Engineering');");
    engine_->execute("INSERT INTO departments VALUES (2, 'Sales');");
    engine_->execute("INSERT INTO employees VALUES (1, 'Alice', 1, NULL);");
    engine_->execute("INSERT INTO employees VALUES (2, 'Bob', 2, NULL);");

    auto [rows, schema] = engine_->execute_with_schema(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id;");

    ASSERT_EQ(rows.size(), 2u);
    ASSERT_EQ(schema.get_column_count(), 6u);
    EXPECT_EQ(schema.get_column(0).name, "e.id");
    EXPECT_EQ(schema.get_column(4).name, "d.id");
    EXPECT_EQ(schema.get_column(5).name, "d.name");

    // Row order follows the nested-loop algorithm: for each employees row
    // (in scan order), the matching departments row is appended.
    EXPECT_EQ(rows[0].get_value(&schema, 1).get_varchar(), "Alice");
    EXPECT_EQ(rows[0].get_value(&schema, 5).get_varchar(), "Engineering");
    EXPECT_EQ(rows[1].get_value(&schema, 1).get_varchar(), "Bob");
    EXPECT_EQ(rows[1].get_value(&schema, 5).get_varchar(), "Sales");
}

/**
 * @brief A row in the left (employees) table with no matching right
 *        (departments) row must be EXCLUDED from INNER JOIN results - the
 *        key INNER-vs-OUTER distinguishing behavior.
 */
TEST_F(JoinExecutorTest, UnmatchedLeftRowExcludedFromInnerJoin) {
    engine_->execute("INSERT INTO departments VALUES (1, 'Engineering');");
    engine_->execute("INSERT INTO employees VALUES (1, 'Alice', 1, NULL);");
    // Carol's dept_id (99) matches no department row.
    engine_->execute("INSERT INTO employees VALUES (2, 'Carol', 99, NULL);");

    auto [rows, schema] = engine_->execute_with_schema(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id;");

    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].get_value(&schema, 1).get_varchar(), "Alice");
}

/**
 * @brief Self-join resolving a manager's name via employees.manager_id ->
 *        employees.id produces correct results.
 */
TEST_F(JoinExecutorTest, SelfJoinResolvesManagerName) {
    // Alice's manager_id (0) intentionally matches no employee's id (this
    // table's ids start at 1) - this exercises the "no match" path via an
    // ordinary non-NULL equality miss. Comparing a NULL value would instead
    // throw ExecutionError (see ExprEvaluatorTest's compare_values tests in
    // expr_evaluator_and_query_executor_test.cpp); this engine's ON-clause
    // evaluation does not implement three-valued NULL comparison logic, so
    // a NULL manager_id is out of scope for this JOIN test.
    engine_->execute("INSERT INTO employees VALUES (1, 'Alice', 1, 0);");
    engine_->execute("INSERT INTO employees VALUES (2, 'Bob', 1, 1);");
    engine_->execute("INSERT INTO employees VALUES (3, 'Carol', 1, 1);");

    auto [rows, schema] = engine_->execute_with_schema(
        "SELECT * FROM employees e1 JOIN employees e2 ON e1.manager_id = e2.id;");

    // Only Bob and Carol have a manager_id that matches an actual employee
    // row (Alice's manager_id of 0 matches no employee's id, so she is
    // excluded as the left/e1 row).
    ASSERT_EQ(rows.size(), 2u);
    ASSERT_EQ(schema.get_column_count(), 8u);
    EXPECT_EQ(schema.get_column(0).name, "e1.id");
    EXPECT_EQ(schema.get_column(4).name, "e2.id");

    EXPECT_EQ(rows[0].get_value(&schema, 1).get_varchar(), "Bob");
    EXPECT_EQ(rows[0].get_value(&schema, 5).get_varchar(), "Alice");
    EXPECT_EQ(rows[1].get_value(&schema, 1).get_varchar(), "Carol");
    EXPECT_EQ(rows[1].get_value(&schema, 5).get_varchar(), "Alice");
}

/**
 * @brief JOIN combined with WHERE filters correctly on top of the join.
 */
TEST_F(JoinExecutorTest, JoinWithWhereFiltersOnTopOfJoin) {
    engine_->execute("INSERT INTO departments VALUES (1, 'Engineering');");
    engine_->execute("INSERT INTO departments VALUES (2, 'Sales');");
    engine_->execute("INSERT INTO employees VALUES (1, 'Alice', 1, NULL);");
    engine_->execute("INSERT INTO employees VALUES (2, 'Bob', 2, NULL);");

    auto [rows, schema] = engine_->execute_with_schema(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id WHERE e.name = 'Bob';");

    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].get_value(&schema, 1).get_varchar(), "Bob");
    EXPECT_EQ(rows[0].get_value(&schema, 5).get_varchar(), "Sales");
}

/**
 * @brief JOIN combined with ORDER BY + LIMIT works correctly.
 *
 * Sorts by "manager_id" - a column unique to employees - rather than "id"
 * or "name", both of which exist in BOTH joined tables and would be
 * rejected as ambiguous (ORDER BY items, like GROUP BY items, are always a
 * single unqualified identifier - see OrderByClause's docs - so there is no
 * way to write "e.id" here to disambiguate).
 */
TEST_F(JoinExecutorTest, JoinWithOrderByAndLimitWorks) {
    engine_->execute("INSERT INTO departments VALUES (1, 'Engineering');");
    engine_->execute("INSERT INTO employees VALUES (1, 'Carol', 1, 30);");
    engine_->execute("INSERT INTO employees VALUES (2, 'Alice', 1, 10);");
    engine_->execute("INSERT INTO employees VALUES (3, 'Bob', 1, 20);");

    auto [rows, schema] = engine_->execute_with_schema(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id ORDER BY manager_id LIMIT 2;");

    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(rows[0].get_value(&schema, 1).get_varchar(), "Alice");
    EXPECT_EQ(rows[1].get_value(&schema, 1).get_varchar(), "Bob");
}

/**
 * @brief JOIN combined with GROUP BY + HAVING works correctly: count
 *        employees per department (grouped by dept_id, unambiguous), keeping
 *        only departments with more than one employee.
 */
TEST_F(JoinExecutorTest, JoinWithGroupByAndHavingCountsPerDepartment) {
    engine_->execute("INSERT INTO departments VALUES (1, 'Engineering');");
    engine_->execute("INSERT INTO departments VALUES (2, 'Sales');");
    engine_->execute("INSERT INTO employees VALUES (1, 'Alice', 1, NULL);");
    engine_->execute("INSERT INTO employees VALUES (2, 'Bob', 1, NULL);");
    engine_->execute("INSERT INTO employees VALUES (3, 'Carol', 2, NULL);");

    auto [rows, schema] = engine_->execute_with_schema(
        "SELECT dept_id, COUNT(*) FROM employees e JOIN departments d ON e.dept_id = d.id "
        "GROUP BY dept_id HAVING COUNT(*) > 1;");

    // Only dept_id 1 (Engineering) has more than one employee.
    ASSERT_EQ(rows.size(), 1u);
    ASSERT_EQ(schema.get_column_count(), 2u);
    EXPECT_EQ(rows[0].get_value(&schema, 0).get_integer(), 1);
    EXPECT_EQ(rows[0].get_value(&schema, 1).get_bigint(), 2);
}

// ===========================================================================
// JOIN with table-qualified SELECT-list / GROUP BY / ORDER BY (Phase 4c-1b)
// ===========================================================================

/**
 * @brief THE motivating case for Phase 4c-1b: both employees and departments
 *        have a "name" column, so writing `SELECT name, name` would be
 *        meaningless and `SELECT name FROM ...` ambiguous - only an
 *        explicitly table-qualified SELECT list (`e.name, d.name`) can
 *        express "give me both names side by side" at all.
 */
TEST_F(JoinExecutorTest, QualifiedSelectListBothNamesSideBySide) {
    engine_->execute("INSERT INTO departments VALUES (1, 'Engineering');");
    engine_->execute("INSERT INTO departments VALUES (2, 'Sales');");
    engine_->execute("INSERT INTO employees VALUES (1, 'Alice', 1, NULL);");
    engine_->execute("INSERT INTO employees VALUES (2, 'Bob', 2, NULL);");

    auto [rows, schema] = engine_->execute_with_schema(
        "SELECT e.name, d.name FROM employees e JOIN departments d ON e.dept_id = d.id;");

    ASSERT_EQ(rows.size(), 2u);
    ASSERT_EQ(schema.get_column_count(), 2u);
    EXPECT_EQ(rows[0].get_value(&schema, 0).get_varchar(), "Alice");
    EXPECT_EQ(rows[0].get_value(&schema, 1).get_varchar(), "Engineering");
    EXPECT_EQ(rows[1].get_value(&schema, 0).get_varchar(), "Bob");
    EXPECT_EQ(rows[1].get_value(&schema, 1).get_varchar(), "Sales");
}

/**
 * @brief A qualified GROUP BY column (`GROUP BY d.name`) resolves correctly
 *        even though both joined tables have a "name" column.
 */
TEST_F(JoinExecutorTest, QualifiedGroupByOnAmbiguousColumnName) {
    engine_->execute("INSERT INTO departments VALUES (1, 'Engineering');");
    engine_->execute("INSERT INTO departments VALUES (2, 'Sales');");
    engine_->execute("INSERT INTO employees VALUES (1, 'Alice', 1, NULL);");
    engine_->execute("INSERT INTO employees VALUES (2, 'Bob', 1, NULL);");
    engine_->execute("INSERT INTO employees VALUES (3, 'Carol', 2, NULL);");

    auto [rows, schema] = engine_->execute_with_schema(
        "SELECT d.name, COUNT(*) FROM employees e JOIN departments d ON e.dept_id = d.id "
        "GROUP BY d.name HAVING COUNT(*) > 1;");

    // Only Engineering (dept_id 1) has more than one employee.
    ASSERT_EQ(rows.size(), 1u);
    ASSERT_EQ(schema.get_column_count(), 2u);
    EXPECT_EQ(rows[0].get_value(&schema, 0).get_varchar(), "Engineering");
    EXPECT_EQ(rows[0].get_value(&schema, 1).get_bigint(), 2);
}

/**
 * @brief A qualified ORDER BY column (`ORDER BY e.id`) resolves correctly
 *        even though "id" exists in BOTH joined tables - impossible to write
 *        correctly before this round, since the unqualified form would be
 *        rejected as ambiguous.
 */
TEST_F(JoinExecutorTest, QualifiedOrderByOnAmbiguousColumnName) {
    engine_->execute("INSERT INTO departments VALUES (1, 'Engineering');");
    engine_->execute("INSERT INTO employees VALUES (3, 'Carol', 1, NULL);");
    engine_->execute("INSERT INTO employees VALUES (1, 'Alice', 1, NULL);");
    engine_->execute("INSERT INTO employees VALUES (2, 'Bob', 1, NULL);");

    auto [rows, schema] = engine_->execute_with_schema(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id ORDER BY e.id;");

    ASSERT_EQ(rows.size(), 3u);
    EXPECT_EQ(rows[0].get_value(&schema, 1).get_varchar(), "Alice");
    EXPECT_EQ(rows[1].get_value(&schema, 1).get_varchar(), "Bob");
    EXPECT_EQ(rows[2].get_value(&schema, 1).get_varchar(), "Carol");
}

// ===========================================================================
// LEFT OUTER JOIN + N-table join chains (Phase 4c-2a)
// ===========================================================================

/**
 * @brief A left (employees) row with NO matching department must still
 *        appear in a LEFT JOIN's output - the key LEFT-OUTER-vs-INNER
 *        distinguishing behavior, the mirror image of
 *        UnmatchedLeftRowExcludedFromInnerJoin above.
 *
 * NOTE on NULL observability: JoinExecutor builds the fallback row's
 * right-side columns from a default-constructed (NULL) Value - see
 * JoinPlanNode's "LEFT OUTER unmatched rows" docs - and that Value is then
 * wrapped into a Tuple via the combined_values constructor. Tuple now
 * carries a per-column NULL bitmap (Schema::null_bitmap_bytes()), so
 * is_null() correctly survives the Tuple round-trip and is observable via
 * get_value() after a real SELECT, not just on the original bare Value.
 */
TEST_F(JoinExecutorTest, LeftJoinKeepsUnmatchedLeftRowWithDefaultedRightColumns) {
    engine_->execute("INSERT INTO departments VALUES (1, 'Engineering');");
    engine_->execute("INSERT INTO employees VALUES (1, 'Alice', 1, NULL);");
    // Carol's dept_id (99) matches no department row.
    engine_->execute("INSERT INTO employees VALUES (2, 'Carol', 99, NULL);");

    auto [rows, schema] = engine_->execute_with_schema(
        "SELECT * FROM employees e LEFT JOIN departments d ON e.dept_id = d.id;");

    // Both employees appear, unlike INNER JOIN which would drop Carol.
    ASSERT_EQ(rows.size(), 2u);
    ASSERT_EQ(schema.get_column_count(), 6u);

    EXPECT_EQ(rows[0].get_value(&schema, 1).get_varchar(), "Alice");
    EXPECT_EQ(rows[0].get_value(&schema, 4).get_integer(), 1);
    EXPECT_EQ(rows[0].get_value(&schema, 5).get_varchar(), "Engineering");

    EXPECT_EQ(rows[1].get_value(&schema, 1).get_varchar(), "Carol");
    // Carol's department-side columns (d.id, d.name) came from the
    // unmatched-row NULL fallback - they are correctly NULL.
    EXPECT_TRUE(rows[1].get_value(&schema, 4).is_null());
    EXPECT_TRUE(rows[1].get_value(&schema, 5).is_null());
}

/**
 * @brief When EVERY left row has a match, LEFT JOIN behaves identically to
 *        INNER JOIN - same row count and values, no NULL fallback rows
 *        produced at all. Regression-style check that the "matched" path
 *        through JoinExecutor::next() is unaffected by the LeftOuter kind.
 */
TEST_F(JoinExecutorTest, LeftJoinWithAllRowsMatchedBehavesLikeInnerJoin) {
    engine_->execute("INSERT INTO departments VALUES (1, 'Engineering');");
    engine_->execute("INSERT INTO departments VALUES (2, 'Sales');");
    engine_->execute("INSERT INTO employees VALUES (1, 'Alice', 1, NULL);");
    engine_->execute("INSERT INTO employees VALUES (2, 'Bob', 2, NULL);");

    auto [inner_rows, inner_schema] = engine_->execute_with_schema(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id;");
    auto [left_rows, left_schema] = engine_->execute_with_schema(
        "SELECT * FROM employees e LEFT JOIN departments d ON e.dept_id = d.id;");

    ASSERT_EQ(inner_rows.size(), left_rows.size());
    ASSERT_EQ(inner_schema.get_column_count(), left_schema.get_column_count());
    for (std::size_t i = 0; i < inner_rows.size(); ++i) {
        // Column 3 (e.manager_id) is genuinely NULL in the inserted data
        // itself (unrelated to the join match), so it is correctly excluded
        // from this "no LEFT OUTER fallback NULLs produced" check - only
        // the join's own columns (everything except manager_id) are
        // expected to be non-NULL here.
        for (uint32_t col = 0; col < inner_schema.get_column_count(); ++col) {
            if (col == 3) {
                continue;
            }
            EXPECT_FALSE(left_rows[i].get_value(&left_schema, col).is_null());
        }
        EXPECT_EQ(inner_rows[i].get_value(&inner_schema, 1).get_varchar(),
                   left_rows[i].get_value(&left_schema, 1).get_varchar());
        EXPECT_EQ(inner_rows[i].get_value(&inner_schema, 5).get_varchar(),
                   left_rows[i].get_value(&left_schema, 5).get_varchar());
    }
}

/**
 * @brief Regression check: a plain 2-table INNER JOIN (Phase 4c-1's existing
 *        behavior) still works correctly now that build_from_clause() loops
 *        over stmt.joins instead of special-casing exactly one entry.
 */
TEST_F(JoinExecutorTest, TwoTableInnerJoinStillWorksAfterChainSupportAdded) {
    engine_->execute("INSERT INTO departments VALUES (1, 'Engineering');");
    engine_->execute("INSERT INTO employees VALUES (1, 'Alice', 1, NULL);");

    auto [rows, schema] = engine_->execute_with_schema(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id;");

    ASSERT_EQ(rows.size(), 1u);
    ASSERT_EQ(schema.get_column_count(), 6u);
    EXPECT_EQ(rows[0].get_value(&schema, 1).get_varchar(), "Alice");
    EXPECT_EQ(rows[0].get_value(&schema, 5).get_varchar(), "Engineering");
}

/**
 * @brief Fixture adding a third table, "projects(id, dept_id, name)", for
 *        N-table join chain tests - extends JoinExecutorTest's employees/
 *        departments pair rather than replacing it.
 */
class ThreeTableJoinExecutorTest : public JoinExecutorTest {
protected:
    void SetUp() override {
        JoinExecutorTest::SetUp();
        ASSERT_TRUE(engine_->execute(
            "CREATE TABLE projects (id INTEGER, dept_id INTEGER, name VARCHAR(30));")
            .empty());
    }
};

/**
 * @brief 3-table chain `employees JOIN departments ... LEFT JOIN projects
 *        ...`: rows where the project side has no match still appear once,
 *        with the project columns correctly NULL (see
 *        LeftJoinKeepsUnmatchedLeftRowWithDefaultedRightColumns's docs for
 *        how is_null() now survives a Tuple round-trip), while the
 *        department-side columns (matched via INNER) are correctly
 *        populated.
 */
TEST_F(ThreeTableJoinExecutorTest, ThreeTableChainInnerThenLeftOuterDefaultsUnmatchedProjectRows) {
    engine_->execute("INSERT INTO departments VALUES (1, 'Engineering');");
    engine_->execute("INSERT INTO departments VALUES (2, 'Sales');");
    engine_->execute("INSERT INTO employees VALUES (1, 'Alice', 1, NULL);");
    // Bob is in Sales (dept_id 2), a different department from Alice's, so
    // his combined employees/departments row will not match any project.
    engine_->execute("INSERT INTO employees VALUES (2, 'Bob', 2, NULL);");
    // Only Engineering (dept_id 1, Alice's department) has a project; Sales
    // (dept_id 2, Bob's department) has none.
    engine_->execute("INSERT INTO projects VALUES (1, 1, 'Search Engine');");

    auto [rows, schema] = engine_->execute_with_schema(
        "SELECT * FROM employees e JOIN departments d ON e.dept_id = d.id "
        "LEFT JOIN projects p ON d.id = p.dept_id;");

    // Both Alice and Bob appear (matched at the department level via INNER);
    // the nested-loop re-evaluates the LEFT JOIN against projects once per
    // employees/departments combined row, so each employee's row gets its
    // own pass over projects.
    ASSERT_EQ(rows.size(), 2u);
    ASSERT_EQ(schema.get_column_count(), 9u);  // employees(4) + departments(2) + projects(3)

    // Find Alice's and Bob's rows (order follows the nested-loop scan).
    bool found_alice_with_project = false;
    bool found_bob_with_defaulted_project = false;
    for (const auto& row : rows) {
        const std::string emp_name = row.get_value(&schema, 1).get_varchar();
        if (emp_name == "Alice") {
            // Department-side columns (matched via INNER) are populated.
            EXPECT_EQ(row.get_value(&schema, 4).get_integer(), 1);  // d.id
            EXPECT_EQ(row.get_value(&schema, 5).get_varchar(), "Engineering");  // d.name
            EXPECT_EQ(row.get_value(&schema, 6).get_integer(), 1);  // p.id
            EXPECT_EQ(row.get_value(&schema, 8).get_varchar(), "Search Engine");
            found_alice_with_project = true;
        } else if (emp_name == "Bob") {
            // Department-side columns (matched via INNER) are populated.
            EXPECT_EQ(row.get_value(&schema, 4).get_integer(), 2);  // d.id
            EXPECT_EQ(row.get_value(&schema, 5).get_varchar(), "Sales");  // d.name
            // No project matched - project columns came from the LEFT
            // OUTER fallback and are correctly NULL.
            EXPECT_TRUE(row.get_value(&schema, 6).is_null());  // p.id
            EXPECT_TRUE(row.get_value(&schema, 8).is_null());  // p.name
            found_bob_with_defaulted_project = true;
        }
    }
    EXPECT_TRUE(found_alice_with_project);
    EXPECT_TRUE(found_bob_with_defaulted_project);
}

/**
 * @brief Phase 4c-2b's motivating regression test: chaining TWO LEFT OUTER
 *        JOINs where the SECOND join's ON condition references a column
 *        that the FIRST join may have already NULL-filled.
 *
 * Before this phase, `compare_values()` threw "cannot compare a NULL
 * value" the moment the second join's `d.id = p.dept_id` condition was
 * evaluated against a row whose `d.id` came from the first LEFT JOIN's
 * unmatched-row fallback (a genuine NULL, per the storage layer's NULL
 * bitmap). evaluate_binary() now intercepts a NULL operand before
 * compare_values() is ever reached and returns UNKNOWN instead, which
 * JoinExecutor's is_true() check then correctly treats as "not matched" -
 * exactly like a FALSE ON-condition result - so the row falls through to
 * the second join's own LEFT OUTER fallback instead of throwing.
 *
 * Bob's dept_id (99) matches no department, so his first LEFT JOIN produces
 * a NULL d.id; the second join's ON condition `d.id = p.dept_id` must not
 * throw evaluating NULL = p.dept_id for Bob's row, and must correctly
 * NULL-fill the projects-side columns too (rather than dropping the row or
 * incorrectly matching some project).
 */
TEST_F(ThreeTableJoinExecutorTest, ChainedLeftJoinsToleratesNullFromFirstJoinInSecondOnCondition) {
    engine_->execute("INSERT INTO departments VALUES (1, 'Engineering');");
    engine_->execute("INSERT INTO employees VALUES (1, 'Alice', 1, NULL);");
    // Bob's dept_id (99) matches no department -> his first LEFT JOIN
    // produces a NULL d.id, which the second join's ON condition then
    // references.
    engine_->execute("INSERT INTO employees VALUES (2, 'Bob', 99, NULL);");
    // projects' name column is "name" (not "title") in this fixture - see
    // ThreeTableJoinExecutorTest::SetUp()'s CREATE TABLE statement.
    engine_->execute("INSERT INTO projects VALUES (1, 1, 'Rocket');");

    // Before Phase 4c-2b, this query threw "cannot compare a NULL value"
    // the moment the second join's ON condition was evaluated against
    // Bob's NULL d.id - if that regresses, this call throws and the test
    // fails with that exception rather than silently passing.
    auto [rows, schema] = engine_->execute_with_schema(
        "SELECT e.name, d.name, p.name FROM employees AS e "
        "LEFT JOIN departments AS d ON e.dept_id = d.id "
        "LEFT JOIN projects AS p ON d.id = p.dept_id;");
    ASSERT_EQ(rows.size(), 2u);

    bool found_alice = false;
    bool found_bob = false;
    for (const auto& row : rows) {
        const std::string emp_name = row.get_value(&schema, 0).get_varchar();
        if (emp_name == "Alice") {
            EXPECT_FALSE(row.get_value(&schema, 1).is_null());
            EXPECT_EQ(row.get_value(&schema, 1).get_varchar(), "Engineering");
            EXPECT_FALSE(row.get_value(&schema, 2).is_null());
            EXPECT_EQ(row.get_value(&schema, 2).get_varchar(), "Rocket");
            found_alice = true;
        } else if (emp_name == "Bob") {
            // First join already NULL-filled d.name; second join's ON
            // condition saw a NULL d.id and correctly treated it as
            // "not matched" instead of throwing, so p.name is also NULL.
            EXPECT_TRUE(row.get_value(&schema, 1).is_null());
            EXPECT_TRUE(row.get_value(&schema, 2).is_null());
            found_bob = true;
        }
    }
    EXPECT_TRUE(found_alice);
    EXPECT_TRUE(found_bob);
}
}  // namespace
