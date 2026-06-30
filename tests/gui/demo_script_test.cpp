/**
 * @file demo_script_test.cpp
 * @brief Unit tests for build_demo_script() (structural checks, pure data,
 *        no DbSession) plus one integration test that actually runs every
 *        statement from every step against a real DbSession.
 *
 * The integration test is the critical regression check: build_demo_script()
 * returning well-formed-looking strings is not enough on its own - this
 * test proves every statement, run in the documented order against one
 * shared session, is genuinely valid and executes successfully end-to-end
 * against the real engine (mirrors docs/kayttoohje.md's already-verified
 * examples, see demo_script.cpp).
 */

#include "gui/demo_script.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <string>

#include "gui/db_session.hpp"

namespace minidb {
namespace {

/**
 * @brief True iff @p haystack contains @p needle as a substring.
 *
 * Small helper for the light structural "does this step look like a CREATE
 * TABLE / JOIN / etc." checks below - these are not full SQL validation,
 * just sanity checks on step ordering (see demo_script_test.cpp's docs).
 */
bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

/**
 * @brief True iff any statement in @p statements contains @p needle.
 */
bool any_statement_contains(const std::vector<std::string>& statements, const std::string& needle) {
    return std::any_of(statements.begin(), statements.end(),
                        [&](const std::string& stmt) { return contains(stmt, needle); });
}

TEST(DemoScriptTest, ReturnsNonEmptyVector) {
    const std::vector<DemoStep> steps = build_demo_script();
    EXPECT_FALSE(steps.empty());
}

TEST(DemoScriptTest, EveryStepHasNonEmptyTitleDescriptionAndStatements) {
    const std::vector<DemoStep> steps = build_demo_script();
    ASSERT_FALSE(steps.empty());

    for (const DemoStep& step : steps) {
        EXPECT_FALSE(step.title.empty());
        EXPECT_FALSE(step.description.empty());
        ASSERT_FALSE(step.statements.empty()) << "step: " << step.title;
        for (const std::string& stmt : step.statements) {
            EXPECT_FALSE(stmt.empty()) << "step: " << step.title;
        }
    }
}

TEST(DemoScriptTest, StepOrderingMatchesDocumentedSequence) {
    const std::vector<DemoStep> steps = build_demo_script();

    // Light structural checks against demo_script.hpp's documented order:
    // CREATE TABLE, INSERT, SELECT/WHERE/ORDER BY/LIMIT, INNER JOIN,
    // LEFT OUTER JOIN, GROUP BY/HAVING/aggregates, UPDATE, DELETE,
    // BEGIN/INSERT/ROLLBACK, CREATE INDEX.
    ASSERT_GE(steps.size(), 10u);

    EXPECT_TRUE(any_statement_contains(steps[0].statements, "CREATE TABLE"));
    EXPECT_TRUE(any_statement_contains(steps[1].statements, "INSERT INTO"));
    EXPECT_TRUE(any_statement_contains(steps[2].statements, "ORDER BY"));
    EXPECT_TRUE(any_statement_contains(steps[2].statements, "LIMIT"));
    EXPECT_TRUE(any_statement_contains(steps[3].statements, "JOIN"));
    EXPECT_FALSE(any_statement_contains(steps[3].statements, "LEFT"));
    EXPECT_TRUE(any_statement_contains(steps[4].statements, "LEFT"));
    EXPECT_TRUE(any_statement_contains(steps[4].statements, "JOIN"));
    EXPECT_TRUE(any_statement_contains(steps[5].statements, "GROUP BY"));
    EXPECT_TRUE(any_statement_contains(steps[5].statements, "HAVING"));
    EXPECT_TRUE(any_statement_contains(steps[6].statements, "UPDATE"));
    EXPECT_TRUE(any_statement_contains(steps[7].statements, "DELETE"));
    EXPECT_TRUE(any_statement_contains(steps[8].statements, "BEGIN"));
    EXPECT_TRUE(any_statement_contains(steps[8].statements, "ROLLBACK"));
    EXPECT_TRUE(any_statement_contains(steps[9].statements, "CREATE INDEX"));
}

/**
 * @brief Integration test: runs every statement from every demo step, in
 *        order, against one fresh DbSession, asserting each succeeds.
 *
 * Uses a unique temp .db path (same pattern as db_session_test.cpp's
 * fixture) and removes the .db/.db.wal files afterward.
 */
TEST(DemoScriptIntegrationTest, EveryStatementRunsSuccessfullyInOrder) {
    static std::atomic<int> counter{0};
    const int id = counter.fetch_add(1);

    const std::string db_path =
        (std::filesystem::temp_directory_path() /
         ("minidb_gui_demo_script_integration_test_" + std::to_string(id) + ".db"))
            .string();
    const std::string wal_path = db_path + ".wal";

    std::filesystem::remove(db_path);
    std::filesystem::remove(wal_path);

    {
        DbSession session(db_path);
        const std::vector<DemoStep> steps = build_demo_script();
        ASSERT_FALSE(steps.empty());

        for (const DemoStep& step : steps) {
            for (const std::string& stmt : step.statements) {
                const QueryResult result = session.run_sql(stmt);
                EXPECT_TRUE(result.ok) << "step: " << step.title << ", statement: " << stmt
                                        << ", error: " << result.error_message;
            }
        }
    }

    std::filesystem::remove(db_path);
    std::filesystem::remove(wal_path);
}

}  // namespace
}  // namespace minidb
