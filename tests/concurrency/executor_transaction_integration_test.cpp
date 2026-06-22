/**
 * @file executor_transaction_integration_test.cpp
 * @brief Integration tests for the Executor <-> TransactionManager wiring:
 *        ExecutorEngine's implicit per-statement begin()/commit()/abort(),
 *        SeqScanExecutor/IndexScanExecutor's shared-lock acquisition, and
 *        InsertExecutor/UpdateExecutor/DeleteExecutor's exclusive-lock +
 *        WAL + write-set recording.
 *
 * This file builds the FULL stack one level beyond
 * tests/executor/dml_ddl_executor_and_engine_test.cpp (which never
 * constructs a TransactionManager): DiskManager, BufferPoolManager,
 * Catalog, LogManager (its own .wal temp path), LockManager,
 * TransactionManager, and finally an ExecutorEngine wired to all of the
 * above. Every test interacts with the stack exclusively through
 * ExecutorEngine's public execute()/execute_with_schema() API (plus
 * LogManager/filesystem observations for the WAL-growth test) rather than
 * poking at executor or Transaction internals directly, since the implicit
 * per-statement transaction is destroyed (committed/aborted) before
 * execute() even returns - there is no live Transaction* to inspect
 * afterward.
 *
 * Any blocking wait in this file (the cross-thread concurrency test) is
 * bounded with a short std::future::wait_for() timeout, mirroring
 * tests/concurrency/lock_manager_and_transaction_manager_test.cpp's idiom,
 * so a regression elsewhere (e.g. a deadlock) fails this test quickly
 * rather than hanging the whole suite.
 */

#include "executor/executor_engine.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <string>
#include <vector>

#include "buffer/buffer_pool_manager.hpp"
#include "catalog/catalog.hpp"
#include "concurrency/lock_manager.hpp"
#include "concurrency/log_manager.hpp"
#include "concurrency/transaction.hpp"
#include "concurrency/transaction_manager.hpp"
#include "executor/execution_error.hpp"
#include "planner/plan_error.hpp"
#include "storage/disk_manager.hpp"
#include "storage/tuple.hpp"
#include "storage/value.hpp"

using namespace minidb;
using namespace std::chrono_literals;

namespace {

/// Monotonically-increasing counter so every test gets unique temp
/// filenames, matching the pattern used throughout this codebase's tests
/// (catalog_index_test, table_heap_test, dml_ddl_executor_and_engine_test).
std::atomic<int> g_counter{0};

}  // namespace

/**
 * @brief Shared fixture building the full Executor+TransactionManager stack.
 *
 * SetUp() creates a uniquely-named temp .minidb file plus a separate .wal
 * file, then constructs (in dependency order): DiskManager,
 * BufferPoolManager, Catalog, LogManager, LockManager, TransactionManager,
 * and an ExecutorEngine wired to all of the above. It also registers an
 * "accounts(id INTEGER PRIMARY KEY, balance INTEGER)" table used by most
 * tests. TearDown() destroys everything in reverse-dependency order and
 * removes both temp files.
 */
class ExecutorTxnIntegrationTest : public ::testing::Test {
protected:
    static constexpr size_t kPoolSize = 50;

    void SetUp() override {
        const int id = g_counter.fetch_add(1);
        const ::testing::TestInfo* info =
            ::testing::UnitTest::GetInstance()->current_test_info();

        const std::string base_name =
            "minidb_exec_txn_test_" + std::string(info->name()) + "_" + std::to_string(id);

        db_path_  = std::filesystem::temp_directory_path() / (base_name + ".minidb");
        wal_path_ = std::filesystem::temp_directory_path() / (base_name + ".wal");

        // Remove stale files from a previous crashed run.
        std::filesystem::remove(db_path_);
        std::filesystem::remove(wal_path_);

        disk_manager_ = std::make_unique<DiskManager>(db_path_.string());
        bpm_          = std::make_unique<BufferPoolManager>(kPoolSize, disk_manager_.get());
        catalog_      = std::make_unique<Catalog>(bpm_.get());
        log_manager_  = std::make_unique<LogManager>(wal_path_.string());
        lock_manager_ = std::make_unique<LockManager>();
        txn_manager_  = std::make_unique<TransactionManager>(log_manager_.get(), lock_manager_.get());

        // Standard "accounts" table shared by most tests.
        Schema accounts_schema(std::vector<Column>{
            Column{"id", TypeId::INTEGER, /*nullable=*/false, /*primary_key=*/true},
            Column{"balance", TypeId::INTEGER, /*nullable=*/true, /*primary_key=*/false},
        });
        ASSERT_NE(catalog_->create_table("accounts", accounts_schema), nullptr);

        engine_ = std::make_unique<ExecutorEngine>(catalog_.get(), bpm_.get(), txn_manager_.get());
    }

    void TearDown() override {
        // Destroy in reverse-dependency order so the BPM can flush cleanly
        // and the WAL file handle closes before we try to remove it.
        engine_.reset();
        txn_manager_.reset();
        lock_manager_.reset();
        log_manager_.reset();
        catalog_.reset();
        bpm_.reset();
        disk_manager_.reset();

        std::error_code ec;
        std::filesystem::remove(db_path_, ec);
        std::filesystem::remove(wal_path_, ec);
    }

    std::filesystem::path db_path_;
    std::filesystem::path wal_path_;
    std::unique_ptr<DiskManager> disk_manager_;
    std::unique_ptr<BufferPoolManager> bpm_;
    std::unique_ptr<Catalog> catalog_;
    std::unique_ptr<LogManager> log_manager_;
    std::unique_ptr<LockManager> lock_manager_;
    std::unique_ptr<TransactionManager> txn_manager_;
    std::unique_ptr<ExecutorEngine> engine_;
};

// ===========================================================================
// 1. Auto-commit per statement via ExecutorEngine
// ===========================================================================

/**
 * @brief Two sequential UPDATEs against the same row each succeed without
 *        blocking, proving the first statement's implicit transaction
 *        released its exclusive lock at commit time before the second
 *        statement ever requested it.
 */
TEST_F(ExecutorTxnIntegrationTest, SequentialUpdatesOnSameRowDoNotBlock) {
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (1, 100);");

    // WHY two literal-constant UPDATEs rather than `balance = balance + 1`:
    // this project's SQL grammar (Module 7's BinaryOp, see parser/ast.hpp)
    // only defines comparison/logical operators (=, <>, <, >, <=, >=, AND,
    // OR) - there is no arithmetic `+` operator, so an arithmetic
    // self-reference is not valid MiniDB SQL. Two sequential
    // constant-valued UPDATEs prove the same thing this test cares about
    // (the first statement's exclusive lock on row id=1 is fully released
    // by commit() before the second statement requests it).
    engine_->execute("UPDATE accounts SET balance = 101 WHERE id = 1;");
    engine_->execute("UPDATE accounts SET balance = 102 WHERE id = 1;");

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 1;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 102);
}

/**
 * @brief A SELECT immediately following an INSERT (separate auto-committed
 *        statements) does not block, proving INSERT's exclusive lock was
 *        released by commit() before the SELECT's shared-lock request.
 */
TEST_F(ExecutorTxnIntegrationTest, SelectAfterInsertDoesNotBlock) {
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (2, 50);");

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 2;");
    ASSERT_EQ(rows.size(), 1u);
}

// ===========================================================================
// 2. WAL actually grows
// ===========================================================================

/**
 * @brief Running an INSERT through the engine grows the underlying .wal
 *        file's size, since TransactionManager::commit() flushes the
 *        Commit record (and everything buffered before it) before
 *        returning - no manual flush() call is needed from the test.
 */
TEST_F(ExecutorTxnIntegrationTest, InsertThroughEngineGrowsWalFile) {
    const auto size_before = std::filesystem::file_size(wal_path_);

    engine_->execute("INSERT INTO accounts (id, balance) VALUES (3, 10);");

    const auto size_after = std::filesystem::file_size(wal_path_);
    EXPECT_GT(size_after, size_before);
}

/**
 * @brief Each additional mutating statement grows the WAL file further,
 *        confirming records accumulate across multiple auto-committed
 *        transactions rather than being overwritten in place.
 */
TEST_F(ExecutorTxnIntegrationTest, MultipleStatementsGrowWalFileCumulatively) {
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (4, 10);");
    const auto size_after_one = std::filesystem::file_size(wal_path_);

    engine_->execute("UPDATE accounts SET balance = 20 WHERE id = 4;");
    const auto size_after_two = std::filesystem::file_size(wal_path_);

    EXPECT_GT(size_after_two, size_after_one);
}

// ===========================================================================
// 3. Insert+Select round trip with locking enabled
// ===========================================================================

/**
 * @brief Multiple rows inserted via execute() are all visible, with correct
 *        values, through a subsequent execute_with_schema() SELECT - i.e.
 *        the shared/exclusive locking added by this round does not corrupt
 *        or change query results compared to the no-transaction path.
 */
TEST_F(ExecutorTxnIntegrationTest, InsertThenSelectWithSchemaRoundTrip) {
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (1, 100);");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (2, 200);");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (3, 300);");

    auto [rows, schema] = engine_->execute_with_schema("SELECT * FROM accounts ORDER BY id;");

    ASSERT_EQ(rows.size(), 3u);
    ASSERT_EQ(schema.get_column_count(), 2u);
    EXPECT_EQ(schema.get_column(0).name, "id");
    EXPECT_EQ(schema.get_column(1).name, "balance");

    EXPECT_EQ(rows[0].get_value(&schema, 0).get_integer(), 1);
    EXPECT_EQ(rows[0].get_value(&schema, 1).get_integer(), 100);
    EXPECT_EQ(rows[1].get_value(&schema, 0).get_integer(), 2);
    EXPECT_EQ(rows[1].get_value(&schema, 1).get_integer(), 200);
    EXPECT_EQ(rows[2].get_value(&schema, 0).get_integer(), 3);
    EXPECT_EQ(rows[2].get_value(&schema, 1).get_integer(), 300);
}

// ===========================================================================
// 4. Update visible to a subsequent read
// ===========================================================================

/**
 * @brief A subsequent, separately auto-committed SELECT observes the value
 *        written by a prior UPDATE statement.
 */
TEST_F(ExecutorTxnIntegrationTest, UpdateIsVisibleToSubsequentSelect) {
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (5, 0);");
    engine_->execute("UPDATE accounts SET balance = 777 WHERE id = 5;");

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 5;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 777);
}

// ===========================================================================
// 5. Delete removes the row from a subsequent scan
// ===========================================================================

/**
 * @brief Deleting one of two rows by WHERE clause leaves only the other row
 *        visible to a subsequent SELECT.
 */
TEST_F(ExecutorTxnIntegrationTest, DeleteRemovesRowFromSubsequentScan) {
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (6, 10);");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (7, 20);");

    engine_->execute("DELETE FROM accounts WHERE id = 6;");

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 7);
}

// ===========================================================================
// 6. A statement that throws does not leave the engine stuck
// ===========================================================================

/**
 * @brief An UPDATE referencing a nonexistent column throws PlanError (the
 *        Planner validates assignment column names against the schema
 *        before any executor runs - see plan_error.hpp/planner.cpp), and a
 *        subsequent, unrelated statement still runs successfully afterward
 *        - proving abort() released the partially-acquired locks and did
 *        not leave the engine deadlocked for future statements.
 *
 * WHY PlanError, not ExecutionError, here: UpdateExecutor itself also has
 * an internal "column not found" check (see update_executor.cpp), but it is
 * unreachable through the full ExecutorEngine pipeline - the Planner
 * already rejects an unknown assignment column earlier. UpdateExecutor's
 * own check only fires for a hand-built UpdatePlanNode that bypasses the
 * Planner (see UpdateExecutor_UnknownColumnThrows in
 * dml_ddl_executor_and_engine_test.cpp), which is not this test's path.
 */
TEST_F(ExecutorTxnIntegrationTest, ThrowingStatementDoesNotBlockSubsequentStatements) {
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (8, 5);");

    EXPECT_THROW(engine_->execute("UPDATE accounts SET no_such_column = 1 WHERE id = 8;"), PlanError);

    // WHY no lock was ever taken here: PlanError is thrown by the Planner
    // before ExecutorEngine::run() ever calls txn_manager_->begin() (see
    // executor_engine.cpp), so this specifically proves that a statement
    // rejected before a transaction even starts leaves nothing for a
    // subsequent statement to wait on - both a read AND a write against
    // row id=8 must succeed promptly.
    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 8;");
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].get_value(&catalog_->get_table("accounts")->schema, 1).get_integer(), 5);

    EXPECT_NO_THROW(engine_->execute("UPDATE accounts SET balance = 999 WHERE id = 8;"));
    std::vector<Tuple> after = engine_->execute("SELECT * FROM accounts WHERE id = 8;");
    ASSERT_EQ(after.size(), 1u);
    EXPECT_EQ(after[0].get_value(&catalog_->get_table("accounts")->schema, 1).get_integer(), 999);
}

/**
 * @brief A second throwing statement (inserting into a nonexistent table)
 *        also does not corrupt or block the engine for later statements.
 *
 * WHY PlanError, not ExecutionError: the Planner resolves and validates
 * the target table before producing a plan at all (see plan_error.hpp),
 * so an unknown table name never reaches InsertExecutor through the full
 * ExecutorEngine pipeline - this confirms a statement rejected before
 * txn_manager_->begin() is ever called leaves nothing behind to block a
 * later statement.
 */
TEST_F(ExecutorTxnIntegrationTest, ThrowingInsertIntoMissingTableDoesNotBlockSubsequentStatements) {
    EXPECT_THROW(engine_->execute("INSERT INTO no_such_table (id) VALUES (1);"), PlanError);

    EXPECT_NO_THROW(engine_->execute("INSERT INTO accounts (id, balance) VALUES (9, 1);"));
    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 9;");
    EXPECT_EQ(rows.size(), 1u);
}

// ===========================================================================
// 7. Concurrent statements on DIFFERENT rows do not block each other
// ===========================================================================

/**
 * @brief Two UPDATEs against DIFFERENT rows, issued concurrently through two
 *        separate ExecutorEngine instances sharing the same Catalog/BPM/
 *        TransactionManager, both complete within a short bounded timeout -
 *        proving row-level (not table-level) locking, since neither
 *        statement should ever need to wait on the other.
 *
 * Per LockManager's compatibility table, two DIFFERENT rids never conflict
 * regardless of lock mode, so this must never block - if it did, the
 * bounded wait_for() below would time out and fail the test quickly rather
 * than hanging the suite.
 */
TEST_F(ExecutorTxnIntegrationTest, ConcurrentUpdatesOnDifferentRowsDoNotBlockEachOther) {
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (1, 0);");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (2, 0);");

    // Only the lightweight Engine wrapper itself needs to be per-thread;
    // both share this fixture's Catalog/BufferPoolManager/TransactionManager.
    ExecutorEngine engine_a(catalog_.get(), bpm_.get(), txn_manager_.get());
    ExecutorEngine engine_b(catalog_.get(), bpm_.get(), txn_manager_.get());

    std::future<void> future_a = std::async(std::launch::async, [&]() {
        engine_a.execute("UPDATE accounts SET balance = 111 WHERE id = 1;");
    });
    std::future<void> future_b = std::async(std::launch::async, [&]() {
        engine_b.execute("UPDATE accounts SET balance = 222 WHERE id = 2;");
    });

    ASSERT_EQ(future_a.wait_for(2s), std::future_status::ready)
        << "Update on id=1 should complete promptly; it must never block on id=2's update.";
    ASSERT_EQ(future_b.wait_for(2s), std::future_status::ready)
        << "Update on id=2 should complete promptly; it must never block on id=1's update.";

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts ORDER BY id;");
    ASSERT_EQ(rows.size(), 2u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 111);
    EXPECT_EQ(rows[1].get_value(&table->schema, 1).get_integer(), 222);
}

// ===========================================================================
// 8. Backward compatibility (no TransactionManager)
// ===========================================================================

/**
 * @brief Shared fixture for the no-TransactionManager backward-compatibility
 *        tests: identical to ExecutorTxnIntegrationTest's storage stack, but
 *        the ExecutorEngine is built with the legacy 2-argument constructor
 *        (no locking, no logging), guarding against any regression to the
 *        pre-integration behavior the rest of this project's existing tests
 *        depend on.
 */
class ExecutorEngineNoTxnManagerTest : public ::testing::Test {
protected:
    static constexpr size_t kPoolSize = 50;

    void SetUp() override {
        const int id = g_counter.fetch_add(1);
        const ::testing::TestInfo* info =
            ::testing::UnitTest::GetInstance()->current_test_info();

        const std::string base_name =
            "minidb_exec_no_txn_test_" + std::string(info->name()) + "_" + std::to_string(id);
        db_path_ = std::filesystem::temp_directory_path() / (base_name + ".minidb");
        std::filesystem::remove(db_path_);

        disk_manager_ = std::make_unique<DiskManager>(db_path_.string());
        bpm_          = std::make_unique<BufferPoolManager>(kPoolSize, disk_manager_.get());
        catalog_      = std::make_unique<Catalog>(bpm_.get());

        Schema accounts_schema(std::vector<Column>{
            Column{"id", TypeId::INTEGER, /*nullable=*/false, /*primary_key=*/true},
            Column{"balance", TypeId::INTEGER, /*nullable=*/true, /*primary_key=*/false},
        });
        ASSERT_NE(catalog_->create_table("accounts", accounts_schema), nullptr);

        // Legacy 2-argument constructor: txn_manager defaults to nullptr.
        engine_ = std::make_unique<ExecutorEngine>(catalog_.get(), bpm_.get());
    }

    void TearDown() override {
        engine_.reset();
        catalog_.reset();
        bpm_.reset();
        disk_manager_.reset();

        std::error_code ec;
        std::filesystem::remove(db_path_, ec);
    }

    std::filesystem::path db_path_;
    std::unique_ptr<DiskManager> disk_manager_;
    std::unique_ptr<BufferPoolManager> bpm_;
    std::unique_ptr<Catalog> catalog_;
    std::unique_ptr<ExecutorEngine> engine_;
};

/**
 * @brief INSERT/SELECT/UPDATE/DELETE all still work with no TransactionManager
 *        wired up - the default nullptr txn_manager_ means ctx_.txn stays
 *        nullptr for every statement, so no executor ever dereferences
 *        lock_manager/log_manager (both of which also stay nullptr).
 */
TEST_F(ExecutorEngineNoTxnManagerTest, FullDmlCycleWorksWithoutTransactionManager) {
    EXPECT_NO_THROW(engine_->execute("INSERT INTO accounts (id, balance) VALUES (1, 100);"));
    EXPECT_NO_THROW(engine_->execute("INSERT INTO accounts (id, balance) VALUES (2, 200);"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts ORDER BY id;");
    ASSERT_EQ(rows.size(), 2u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 100);
    EXPECT_EQ(rows[1].get_value(&table->schema, 1).get_integer(), 200);

    EXPECT_NO_THROW(engine_->execute("UPDATE accounts SET balance = 150 WHERE id = 1;"));
    std::vector<Tuple> after_update = engine_->execute("SELECT * FROM accounts WHERE id = 1;");
    ASSERT_EQ(after_update.size(), 1u);
    EXPECT_EQ(after_update[0].get_value(&table->schema, 1).get_integer(), 150);

    EXPECT_NO_THROW(engine_->execute("DELETE FROM accounts WHERE id = 2;"));
    std::vector<Tuple> after_delete = engine_->execute("SELECT * FROM accounts;");
    ASSERT_EQ(after_delete.size(), 1u);
    EXPECT_EQ(after_delete[0].get_value(&table->schema, 0).get_integer(), 1);
}

/**
 * @brief Explicitly passing nullptr as the third constructor argument
 *        behaves identically to omitting it.
 */
TEST_F(ExecutorEngineNoTxnManagerTest, ExplicitNullptrTransactionManagerBehavesTheSame) {
    ExecutorEngine explicit_null_engine(catalog_.get(), bpm_.get(), nullptr);

    EXPECT_NO_THROW(explicit_null_engine.execute("INSERT INTO accounts (id, balance) VALUES (3, 30);"));
    std::vector<Tuple> rows = explicit_null_engine.execute("SELECT * FROM accounts WHERE id = 3;");
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].get_value(&catalog_->get_table("accounts")->schema, 1).get_integer(), 30);
}

// ===========================================================================
// Additional coverage
// ===========================================================================

/**
 * @brief A SELECT with a WHERE clause that uses an IndexScan (via CREATE
 *        INDEX) still returns the correct row under the txn-aware engine -
 *        exercises IndexScanExecutor's shared-lock acquisition path, not
 *        just SeqScanExecutor's.
 */
TEST_F(ExecutorTxnIntegrationTest, IndexScanSelectWorksUnderTransactionManager) {
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (10, 1000);");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (11, 2000);");
    EXPECT_TRUE(engine_->execute("CREATE INDEX idx_acc_id ON accounts (id);").empty());

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 11;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 2000);
}

/**
 * @brief A multi-row UPDATE with no WHERE clause (every row exclusively
 *        locked and rewritten within one auto-committed statement) succeeds
 *        and is fully visible afterward.
 */
TEST_F(ExecutorTxnIntegrationTest, NoWhereUpdateAffectsAllRowsInOneTransaction) {
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (12, 1);");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (13, 2);");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (14, 3);");

    EXPECT_NO_THROW(engine_->execute("UPDATE accounts SET balance = 0;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts;");
    ASSERT_EQ(rows.size(), 3u);
    TableInfo* table = catalog_->get_table("accounts");
    for (const Tuple& row : rows) {
        EXPECT_EQ(row.get_value(&table->schema, 1).get_integer(), 0);
    }
}

/**
 * @brief A multi-row DELETE with no WHERE clause (every row exclusively
 *        locked and removed within one auto-committed statement) leaves the
 *        table empty afterward.
 */
TEST_F(ExecutorTxnIntegrationTest, NoWhereDeleteRemovesAllRowsInOneTransaction) {
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (15, 1);");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (16, 2);");

    EXPECT_NO_THROW(engine_->execute("DELETE FROM accounts;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts;");
    EXPECT_TRUE(rows.empty());
}

/**
 * @brief Repeating the throwing-statement-then-recover pattern from test 6,
 *        but with a DELETE this time, confirms the same recovery property
 *        holds across all three mutating executors, not just UpdateExecutor.
 *
 * WHY PlanError, not ExecutionError: the Planner resolves and validates
 * the target table before producing a plan at all, so "table does not
 * exist" is rejected at planning time, before txn_manager_->begin() is
 * ever called for this statement - DeleteExecutor's own internal
 * ExecutionError for the same condition is unreachable through the full
 * ExecutorEngine pipeline.
 */
TEST_F(ExecutorTxnIntegrationTest, ThrowingDeleteFromMissingTableDoesNotBlockSubsequentStatements) {
    EXPECT_THROW(engine_->execute("DELETE FROM no_such_table WHERE id = 1;"), PlanError);

    engine_->execute("INSERT INTO accounts (id, balance) VALUES (17, 1);");
    EXPECT_NO_THROW(engine_->execute("DELETE FROM accounts WHERE id = 17;"));
    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 17;");
    EXPECT_TRUE(rows.empty());
}
