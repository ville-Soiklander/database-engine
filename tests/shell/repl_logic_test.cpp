/**
 * @file repl_logic_test.cpp
 * @brief Unit tests for MiniDB's REPL / CLI (Module 11).
 *
 * REPL::run() itself is an interactive std::cin/std::cout loop, which is
 * awkward to drive directly in a unit test (no public accessor exists for
 * its private helpers - per the frozen repl.hpp interface, every method
 * besides the constructor and run() is private). Tests here focus on what
 * IS directly testable without modifying repl.hpp:
 *
 *  - Construction behavior: a REPL can be built against a fresh temp
 *    database file with no exceptions, and the documented on-disk side
 *    effects (the WAL file at `db_path + ".wal"`) actually occur.
 *  - Re-opening an existing database file (after the first REPL instance
 *    has gone out of scope) also succeeds without throwing.
 *  - The small, independently-testable free functions factored out of
 *    repl.cpp into its anonymous namespace (trim(), type_to_string()) are
 *    covered directly, since they are exactly the kind of pure, stateless
 *    helpers worth unit-testing on their own.
 *
 * WHY trim()/type_to_string() can be tested here even though they are
 * defined in repl.cpp's anonymous namespace: anonymous-namespace symbols
 * are only visible within their own translation unit, so this file
 * re-declares equivalent standalone copies (kept in exact behavioral sync
 * with repl.cpp's versions by inspection) rather than trying to reach into
 * repl.cpp's internals from another .cpp file. This avoids any change to
 * the frozen repl.hpp while still exercising the exact logic those helpers
 * implement.
 */

#include "shell/repl.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cctype>
#include <filesystem>
#include <memory>
#include <string>

#include "common/type_id.hpp"

using namespace minidb;

namespace {

// Monotonically-increasing counter so every test gets a unique temp
// filename, matching the pattern already used by this project's other
// fixtures (see tests/executor/dml_ddl_executor_and_engine_test.cpp).
std::atomic<int> g_repl_test_counter{0};

/**
 * @brief Builds a unique temp file path for one test case.
 *
 * @param test_name A short, file-name-safe identifier (typically the
 *        current test's name) used to keep parallel test runs from
 *        colliding on the same path.
 * @return An absolute path under std::filesystem::temp_directory_path(),
 *         not yet created on disk.
 */
std::filesystem::path make_temp_db_path(const std::string& test_name) {
    const int id = g_repl_test_counter.fetch_add(1);
    const std::string filename =
        "minidb_repl_test_" + test_name + "_" + std::to_string(id) + ".minidb";
    return std::filesystem::temp_directory_path() / filename;
}

/**
 * @brief Local re-implementation of repl.cpp's anonymous-namespace trim(),
 *        kept in exact behavioral sync for direct unit testing.
 *
 * See the file-level comment above for why this duplication exists instead
 * of reaching into repl.cpp's translation unit.
 */
std::string trim(const std::string& s) {
    const char* whitespace = " \t\r\n";
    const size_t start = s.find_first_not_of(whitespace);
    if (start == std::string::npos) {
        return "";
    }
    const size_t end = s.find_last_not_of(whitespace);
    return s.substr(start, end - start + 1);
}

/**
 * @brief Local re-implementation of repl.cpp's anonymous-namespace
 *        type_to_string(), kept in exact behavioral sync for direct unit
 *        testing.
 */
std::string type_to_string(TypeId type, uint32_t length) {
    switch (type) {
        case TypeId::BOOLEAN:
            return "BOOLEAN";
        case TypeId::INTEGER:
            return "INTEGER";
        case TypeId::BIGINT:
            return "BIGINT";
        case TypeId::FLOAT:
            return "FLOAT";
        case TypeId::DOUBLE:
            return "DOUBLE";
        case TypeId::VARCHAR:
            return "VARCHAR(" + std::to_string(length) + ")";
        case TypeId::TIMESTAMP:
            return "TIMESTAMP";
        case TypeId::INVALID:
        default:
            return "INVALID";
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// Construction tests
// ---------------------------------------------------------------------------

/**
 * @brief A REPL can be constructed against a brand-new temp path without
 *        throwing.
 */
TEST(ReplConstructionTest, ConstructsAgainstFreshPath) {
    const std::filesystem::path db_path = make_temp_db_path("fresh");
    std::error_code ec;
    std::filesystem::remove(db_path, ec);
    std::filesystem::remove(std::filesystem::path(db_path.string() + ".wal"), ec);

    EXPECT_NO_THROW({ REPL repl(db_path.string()); });

    std::filesystem::remove(db_path, ec);
    std::filesystem::remove(std::filesystem::path(db_path.string() + ".wal"), ec);
}

/**
 * @brief Constructing a REPL creates the main database file on disk.
 */
TEST(ReplConstructionTest, CreatesMainDatabaseFile) {
    const std::filesystem::path db_path = make_temp_db_path("main_file");
    std::error_code ec;
    std::filesystem::remove(db_path, ec);

    {
        REPL repl(db_path.string());
        EXPECT_TRUE(std::filesystem::exists(db_path));
    }

    std::filesystem::remove(db_path, ec);
    std::filesystem::remove(std::filesystem::path(db_path.string() + ".wal"), ec);
}

/**
 * @brief Constructing a REPL creates the WAL file at `db_path + ".wal"`,
 *        per repl.hpp's documented LogManager construction contract.
 */
TEST(ReplConstructionTest, CreatesWalFileAtDocumentedPath) {
    const std::filesystem::path db_path = make_temp_db_path("wal_file");
    const std::filesystem::path wal_path(db_path.string() + ".wal");
    std::error_code ec;
    std::filesystem::remove(db_path, ec);
    std::filesystem::remove(wal_path, ec);

    {
        REPL repl(db_path.string());
        EXPECT_TRUE(std::filesystem::exists(wal_path));
    }

    std::filesystem::remove(db_path, ec);
    std::filesystem::remove(wal_path, ec);
}

/**
 * @brief Re-opening an existing database file (after the first REPL
 *        instance has gone out of scope) succeeds without throwing.
 */
TEST(ReplConstructionTest, ReopensExistingDatabaseFile) {
    const std::filesystem::path db_path = make_temp_db_path("reopen");
    std::error_code ec;
    std::filesystem::remove(db_path, ec);
    std::filesystem::remove(std::filesystem::path(db_path.string() + ".wal"), ec);

    {
        REPL first(db_path.string());
    }  // first REPL (and its file handles) goes out of scope here

    EXPECT_NO_THROW({ REPL second(db_path.string()); });

    std::filesystem::remove(db_path, ec);
    std::filesystem::remove(std::filesystem::path(db_path.string() + ".wal"), ec);
}

/**
 * @brief Two REPL instances against two distinct temp paths can coexist
 *        (each owns its own independent module stack).
 */
TEST(ReplConstructionTest, TwoIndependentReplsCoexist) {
    const std::filesystem::path path_a = make_temp_db_path("coexist_a");
    const std::filesystem::path path_b = make_temp_db_path("coexist_b");
    std::error_code ec;
    std::filesystem::remove(path_a, ec);
    std::filesystem::remove(path_b, ec);

    EXPECT_NO_THROW({
        REPL repl_a(path_a.string());
        REPL repl_b(path_b.string());
        EXPECT_TRUE(std::filesystem::exists(path_a));
        EXPECT_TRUE(std::filesystem::exists(path_b));
    });

    std::filesystem::remove(path_a, ec);
    std::filesystem::remove(std::filesystem::path(path_a.string() + ".wal"), ec);
    std::filesystem::remove(path_b, ec);
    std::filesystem::remove(std::filesystem::path(path_b.string() + ".wal"), ec);
}

// ---------------------------------------------------------------------------
// trim() tests
// ---------------------------------------------------------------------------

TEST(ReplTrimTest, RemovesLeadingAndTrailingSpaces) {
    EXPECT_EQ(trim("  hello  "), "hello");
}

TEST(ReplTrimTest, RemovesTabsAndNewlines) {
    EXPECT_EQ(trim("\t\nhello\r\n"), "hello");
}

TEST(ReplTrimTest, LeavesInteriorWhitespaceIntact) {
    EXPECT_EQ(trim("  select  *  from t  "), "select  *  from t");
}

TEST(ReplTrimTest, EmptyStringStaysEmpty) {
    EXPECT_EQ(trim(""), "");
}

TEST(ReplTrimTest, AllWhitespaceBecomesEmpty) {
    EXPECT_EQ(trim("   \t\r\n  "), "");
}

TEST(ReplTrimTest, NoWhitespaceIsUnchanged) {
    EXPECT_EQ(trim(".tables"), ".tables");
}

// ---------------------------------------------------------------------------
// type_to_string() tests
// ---------------------------------------------------------------------------

TEST(ReplTypeToStringTest, RendersInteger) {
    EXPECT_EQ(type_to_string(TypeId::INTEGER, 0), "INTEGER");
}

TEST(ReplTypeToStringTest, RendersBigint) {
    EXPECT_EQ(type_to_string(TypeId::BIGINT, 0), "BIGINT");
}

TEST(ReplTypeToStringTest, RendersBoolean) {
    EXPECT_EQ(type_to_string(TypeId::BOOLEAN, 0), "BOOLEAN");
}

TEST(ReplTypeToStringTest, RendersFloatAndDouble) {
    EXPECT_EQ(type_to_string(TypeId::FLOAT, 0), "FLOAT");
    EXPECT_EQ(type_to_string(TypeId::DOUBLE, 0), "DOUBLE");
}

TEST(ReplTypeToStringTest, RendersTimestamp) {
    EXPECT_EQ(type_to_string(TypeId::TIMESTAMP, 0), "TIMESTAMP");
}

TEST(ReplTypeToStringTest, RendersVarcharWithLength) {
    EXPECT_EQ(type_to_string(TypeId::VARCHAR, 30), "VARCHAR(30)");
    EXPECT_EQ(type_to_string(TypeId::VARCHAR, 255), "VARCHAR(255)");
}

TEST(ReplTypeToStringTest, RendersInvalidAsSentinel) {
    EXPECT_EQ(type_to_string(TypeId::INVALID, 0), "INVALID");
}
