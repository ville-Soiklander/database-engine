/**
 * @file db_session_test.cpp
 * @brief Unit tests for DbSession::run_sql() and ensure_directory_exists()
 *        (src/gui/db_session.hpp / .cpp).
 *
 * Fixture mirrors the unique-temp-file-per-test pattern used by
 * tests/executor/dml_ddl_executor_and_engine_test.cpp's DmlDdlExecutorTest:
 * an atomic counter plus the current test's name builds a collision-free
 * filename under std::filesystem::temp_directory_path(), and TearDown()
 * removes both the .db and .db.wal files so repeated runs never accumulate
 * stale artifacts.
 */

#include "gui/db_session.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>

namespace minidb {
namespace {

std::atomic<int> g_db_session_test_counter{0};

/**
 * @brief Shared fixture: builds a unique temp .db path per test and cleans
 *        up the .db/.db.wal files it (and the DbSession under test) create.
 */
class DbSessionTest : public ::testing::Test {
protected:
    void SetUp() override {
        const int id = g_db_session_test_counter.fetch_add(1);
        const ::testing::TestInfo* info = ::testing::UnitTest::GetInstance()->current_test_info();

        const std::string filename =
            "minidb_gui_session_test_" + std::string(info->name()) + "_" + std::to_string(id) + ".db";

        db_path_ = (std::filesystem::temp_directory_path() / filename).string();
        wal_path_ = db_path_ + ".wal";

        // Remove stale files from a previous crashed run, same as
        // DmlDdlExecutorTest's SetUp().
        std::filesystem::remove(db_path_);
        std::filesystem::remove(wal_path_);
    }

    void TearDown() override {
        std::filesystem::remove(db_path_);
        std::filesystem::remove(wal_path_);
    }

    std::string db_path_;
    std::string wal_path_;
};

TEST_F(DbSessionTest, CreateTableReturnsOkWithNoColumnsAndZeroRowsAffected) {
    DbSession session(db_path_);

    const QueryResult result = session.run_sql(
        "CREATE TABLE employees (id INTEGER PRIMARY KEY, name VARCHAR(30), dept_id INTEGER, salary DOUBLE)");

    EXPECT_TRUE(result.ok);
    EXPECT_TRUE(result.error_message.empty());
    EXPECT_TRUE(result.column_names.empty());
    EXPECT_TRUE(result.rows.empty());
    EXPECT_EQ(result.rows_affected, 0);
}

TEST_F(DbSessionTest, InsertReturnsOkWithZeroRowsAffected) {
    // WHY rows_affected is 0, not 1: ExecutorEngine::execute_with_schema()
    // returns an empty row vector for every DML/DDL statement (the insert
    // itself is a side effect, not a row "returned" by the executor tree -
    // see executor_engine.hpp's execute() docs) - rows_affected mirrors
    // that vector's size exactly, same as what REPL prints as "(0 rows)"
    // for an INSERT (see db_session.hpp's run_sql() docs).
    DbSession session(db_path_);
    ASSERT_TRUE(session.run_sql("CREATE TABLE departments (id INTEGER PRIMARY KEY, name VARCHAR(30))").ok);

    const QueryResult result = session.run_sql("INSERT INTO departments VALUES (1, 'Engineering')");

    EXPECT_TRUE(result.ok);
    EXPECT_TRUE(result.error_message.empty());
    EXPECT_TRUE(result.column_names.empty());
    EXPECT_TRUE(result.rows.empty());
    EXPECT_EQ(result.rows_affected, 0);
}

TEST_F(DbSessionTest, SelectReturnsColumnsAndRowsWithNullRenderedAsLiteralText) {
    // Reuses docs/kayttoohje.md's LEFT JOIN scenario: Dave's dept_id (99)
    // matches no department, so the joined department name must render as
    // the literal string "NULL".
    DbSession session(db_path_);
    ASSERT_TRUE(session.run_sql(
                           "CREATE TABLE employees (id INTEGER PRIMARY KEY, name VARCHAR(30), "
                           "dept_id INTEGER, salary DOUBLE)")
                    .ok);
    ASSERT_TRUE(session.run_sql("CREATE TABLE departments (id INTEGER PRIMARY KEY, name VARCHAR(30))").ok);
    ASSERT_TRUE(session.run_sql("INSERT INTO departments VALUES (1, 'Engineering')").ok);
    ASSERT_TRUE(session.run_sql("INSERT INTO employees VALUES (1, 'Alice', 1, 3500.0)").ok);
    ASSERT_TRUE(session.run_sql("INSERT INTO employees VALUES (4, 'Dave', 99, 2600.0)").ok);

    const QueryResult result = session.run_sql(
        "SELECT e.name, d.name FROM employees e LEFT JOIN departments d ON e.dept_id = d.id "
        "ORDER BY e.id");

    ASSERT_TRUE(result.ok) << result.error_message;
    EXPECT_TRUE(result.error_message.empty());
    ASSERT_EQ(result.column_names.size(), 2u);
    EXPECT_EQ(result.column_names[0], "e.name");
    EXPECT_EQ(result.column_names[1], "d.name");

    ASSERT_EQ(result.rows.size(), 2u);
    EXPECT_EQ(result.rows_affected, static_cast<int64_t>(result.rows.size()));

    ASSERT_EQ(result.rows[0].size(), 2u);
    EXPECT_EQ(result.rows[0][0], "Alice");
    EXPECT_EQ(result.rows[0][1], "Engineering");

    ASSERT_EQ(result.rows[1].size(), 2u);
    EXPECT_EQ(result.rows[1][0], "Dave");
    EXPECT_EQ(result.rows[1][1], "NULL");
}

TEST_F(DbSessionTest, InvalidStatementReturnsErrorWithoutThrowing) {
    DbSession session(db_path_);

    QueryResult result;
    EXPECT_NO_THROW(result = session.run_sql("THIS IS NOT VALID SQL"));

    EXPECT_FALSE(result.ok);
    EXPECT_FALSE(result.error_message.empty());
    EXPECT_TRUE(result.column_names.empty());
    EXPECT_TRUE(result.rows.empty());
    EXPECT_EQ(result.rows_affected, 0);
}

TEST(EnsureDirectoryExistsTest, CreatesMissingNestedParentDirectory) {
    const std::filesystem::path base =
        std::filesystem::temp_directory_path() /
        ("minidb_gui_ensure_dir_test_" + std::to_string(
                                              std::chrono::steady_clock::now().time_since_epoch().count()));
    const std::filesystem::path nested_file = base / "a" / "b" / "c" / "demo.db";

    // Defensive cleanup in case a previous interrupted run left this exact
    // (timestamp-derived, effectively unique) directory behind.
    std::filesystem::remove_all(base);
    ASSERT_FALSE(std::filesystem::exists(base));

    ensure_directory_exists(nested_file.string());

    EXPECT_TRUE(std::filesystem::exists(nested_file.parent_path()));
    EXPECT_TRUE(std::filesystem::is_directory(nested_file.parent_path()));

    std::filesystem::remove_all(base);
}

TEST(EnsureDirectoryExistsTest, BareFilenameWithNoParentIsNoOp) {
    EXPECT_NO_THROW(ensure_directory_exists("minidb.db"));
}

}  // namespace
}  // namespace minidb
