/**
 * @file explicit_transaction_test.cpp
 * @brief Tests for ExecutorEngine's explicit transaction control statements
 *        (BEGIN/COMMIT/ROLLBACK), as implemented in
 *        ExecutorEngine::handle_begin()/handle_commit()/handle_rollback()/
 *        undo_write_record() (see executor_engine.cpp/hpp).
 *
 * This file builds the SAME full stack as
 * tests/concurrency/executor_transaction_integration_test.cpp (which covers
 * the implicit, auto-commit-per-statement transaction behavior introduced in
 * the previous round) - DiskManager, BufferPoolManager, Catalog, LogManager,
 * LockManager, TransactionManager, and an ExecutorEngine wired to all of the
 * above, with the same "accounts(id INTEGER PRIMARY KEY, balance INTEGER)"
 * table - but exercises the NEW explicit BEGIN/COMMIT/ROLLBACK path: multiple
 * statements sharing one Transaction, real undo-on-ROLLBACK (not just lock
 * release), and the various error conditions documented on
 * ExecutorEngine::handle_begin()/handle_commit()/handle_rollback().
 *
 * Any blocking wait in this file (the cross-engine lock-visibility test) is
 * bounded with a short std::future::wait_for() timeout, mirroring the
 * existing integration test file's idiom, so a regression elsewhere (e.g. a
 * deadlock or a lock that is not actually held across statements) fails this
 * test quickly rather than hanging the whole suite.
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
/// (catalog_index_test, table_heap_test, executor_transaction_integration_test).
std::atomic<int> g_counter{0};


/**
 * @brief Shared fixture building the full Executor+TransactionManager stack,
 *        identical in construction to ExecutorTxnIntegrationTest in
 *        executor_transaction_integration_test.cpp - duplicated here (rather
 *        than shared) since that file must not be modified, and this file's
 *        tests need the exact same stack to exercise explicit transactions.
 *
 * SetUp() creates a uniquely-named temp .minidb file plus a separate .wal
 * file, then constructs (in dependency order): DiskManager,
 * BufferPoolManager, Catalog, LogManager, LockManager, TransactionManager,
 * and an ExecutorEngine wired to all of the above. It also registers an
 * "accounts(id INTEGER PRIMARY KEY, balance INTEGER)" table used by most
 * tests. TearDown() destroys everything in reverse-dependency order and
 * removes both temp files.
 */
class ExplicitTransactionTest : public ::testing::Test {
protected:
    static constexpr size_t kPoolSize = 50;

    void SetUp() override {
        const int id = g_counter.fetch_add(1);
        const ::testing::TestInfo* info =
            ::testing::UnitTest::GetInstance()->current_test_info();

        const std::string base_name =
            "minidb_explicit_txn_test_" + std::string(info->name()) + "_" + std::to_string(id);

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
// 1. BEGIN + multiple statements + COMMIT makes everything durable/visible
// ===========================================================================

/**
 * @brief BEGIN, two INSERTs and an UPDATE through one explicit transaction,
 *        then COMMIT, all make their combined effect visible to a follow-up
 *        SELECT that runs in its own separate implicit transaction (no BEGIN
 *        is open anymore once COMMIT has run).
 */
TEST_F(ExplicitTransactionTest, BeginMultipleStatementsCommitMakesEverythingVisible) {
    EXPECT_NO_THROW(engine_->execute("BEGIN;"));
    EXPECT_NO_THROW(engine_->execute("INSERT INTO accounts (id, balance) VALUES (1, 100);"));
    EXPECT_NO_THROW(engine_->execute("INSERT INTO accounts (id, balance) VALUES (2, 200);"));
    EXPECT_NO_THROW(engine_->execute("UPDATE accounts SET balance = 150 WHERE id = 1;"));
    EXPECT_NO_THROW(engine_->execute("COMMIT;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts ORDER BY id;");
    ASSERT_EQ(rows.size(), 2u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 1);
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 150);
    EXPECT_EQ(rows[1].get_value(&table->schema, 0).get_integer(), 2);
    EXPECT_EQ(rows[1].get_value(&table->schema, 1).get_integer(), 200);
}

// ===========================================================================
// 2. BEGIN + statements + ROLLBACK undoes everything (core new behavior)
// ===========================================================================

/**
 * @brief A row seeded by its own committed transaction is left UNCHANGED
 *        (original balance, row still present) after a later explicit
 *        transaction updates then deletes it and then ROLLBACKs - proving
 *        real undo (TableHeap re-insert/overwrite), not just lock release.
 */
TEST_F(ExplicitTransactionTest, RollbackUndoesUpdateAndDeleteRestoringOriginalRow) {
    engine_->execute("BEGIN;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (1, 100);");
    engine_->execute("COMMIT;");

    engine_->execute("BEGIN;");
    EXPECT_NO_THROW(engine_->execute("UPDATE accounts SET balance = 999 WHERE id = 1;"));
    EXPECT_NO_THROW(engine_->execute("DELETE FROM accounts WHERE id = 1;"));
    EXPECT_NO_THROW(engine_->execute("ROLLBACK;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 1;");
    ASSERT_EQ(rows.size(), 1u) << "row must still be present after ROLLBACK undid the DELETE";
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 100)
        << "balance must be restored to its pre-transaction value, not the rolled-back UPDATE's 999";
}

// ===========================================================================
// 3. ROLLBACK undoes a pure INSERT
// ===========================================================================

/**
 * @brief A row inserted inside an explicit transaction that is then rolled
 *        back never becomes visible at all.
 */
TEST_F(ExplicitTransactionTest, RollbackUndoesPureInsert) {
    engine_->execute("BEGIN;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (2, 50);");
    engine_->execute("ROLLBACK;");

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 2;");
    EXPECT_TRUE(rows.empty());
}

// ===========================================================================
// 4. ROLLBACK undoes a pure DELETE
// ===========================================================================

/**
 * @brief A row deleted inside an explicit transaction that is then rolled
 *        back comes back with its original column values (possibly at a new
 *        physical RID, per undo_write_record()'s Delete-undo path - this
 *        test asserts only on column values via SELECT, never on RID).
 */
TEST_F(ExplicitTransactionTest, RollbackUndoesPureDelete) {
    engine_->execute("BEGIN;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (3, 300);");
    engine_->execute("COMMIT;");

    engine_->execute("BEGIN;");
    EXPECT_NO_THROW(engine_->execute("DELETE FROM accounts WHERE id = 3;"));
    EXPECT_NO_THROW(engine_->execute("ROLLBACK;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 3;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 3);
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 300);
}

// ===========================================================================
// 5. ROLLBACK undoes multiple writes in reverse chronological order
// ===========================================================================

/**
 * @brief Two sequential UPDATEs on the same row inside one explicit
 *        transaction, followed by ROLLBACK, restore the value from BEFORE
 *        either UPDATE - not the intermediate value written by the first
 *        UPDATE - proving handle_rollback() replays the write set in REVERSE
 *        order (see its docs: "the most recent write must be undone first,
 *        in case an earlier write touched the same row").
 */
TEST_F(ExplicitTransactionTest, RollbackUndoesMultipleWritesInReverseOrder) {
    engine_->execute("BEGIN;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (4, 1);");
    engine_->execute("COMMIT;");

    engine_->execute("BEGIN;");
    EXPECT_NO_THROW(engine_->execute("UPDATE accounts SET balance = 10 WHERE id = 4;"));
    EXPECT_NO_THROW(engine_->execute("UPDATE accounts SET balance = 20 WHERE id = 4;"));
    EXPECT_NO_THROW(engine_->execute("ROLLBACK;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 4;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 1)
        << "must be the pre-transaction value 1, not the intermediate 10 written by the first UPDATE";
}

// ===========================================================================
// 6. ROLLBACK with an index present
// ===========================================================================

/**
 * @brief A row inserted then rolled back inside an explicit transaction is
 *        not found by an index-based SELECT (an equality predicate on the
 *        indexed column, which the Optimizer's choose_index_scan rule turns
 *        into an IndexScanPlanNode - see optimizer_test.cpp's
 *        ChooseIndexScan_EqualityWithMatchingIndex_BecomesIndexScan), proving
 *        undo_write_record()'s Insert-undo path also removes the index entry
 *        (idx->index->remove(key)), not just the table row.
 */
TEST_F(ExplicitTransactionTest, RollbackUndoesInsertWithIndexPresent) {
    EXPECT_TRUE(engine_->execute("CREATE INDEX idx_acc_id ON accounts (id);").empty());

    engine_->execute("BEGIN;");
    EXPECT_NO_THROW(engine_->execute("INSERT INTO accounts (id, balance) VALUES (5, 500);"));
    EXPECT_NO_THROW(engine_->execute("ROLLBACK;"));

    // Equality predicate on the indexed column "id" - triggers IndexScan.
    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 5;");
    EXPECT_TRUE(rows.empty());
}

// ===========================================================================
// 7. BEGIN while already in a transaction throws, original txn unaffected
// ===========================================================================

/**
 * @brief A second BEGIN while one is already open no longer throws - it
 *        pushes an implicit savepoint onto the already-open transaction
 *        (see ExecutorEngine::handle_begin()'s updated contract: nested
 *        BEGIN/COMMIT pairs now behave like a nested transaction rather
 *        than erroring). The original transaction stays open throughout,
 *        and a subsequent COMMIT closes the WHOLE thing (since this is the
 *        OUTER COMMIT, not the inner one) and makes everything visible.
 */
TEST_F(ExplicitTransactionTest, NestedBeginPushesImplicitSavepointAndOriginalTransactionUnaffected) {
    engine_->execute("BEGIN;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (6, 60);");

    EXPECT_NO_THROW(engine_->execute("BEGIN;"));

    // The original explicit transaction must still be open and usable.
    EXPECT_NO_THROW(engine_->execute("INSERT INTO accounts (id, balance) VALUES (7, 70);"));
    EXPECT_NO_THROW(engine_->execute("COMMIT;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts ORDER BY id;");
    ASSERT_EQ(rows.size(), 2u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 6);
    EXPECT_EQ(rows[1].get_value(&table->schema, 0).get_integer(), 7);
}

// ===========================================================================
// 8. COMMIT with no transaction open throws ExecutionError
// ===========================================================================

/**
 * @brief Running COMMIT with no BEGIN ever issued throws ExecutionError,
 *        per handle_commit()'s documented contract.
 */
TEST_F(ExplicitTransactionTest, CommitWithNoTransactionOpenThrows) {
    EXPECT_THROW(engine_->execute("COMMIT;"), ExecutionError);
}

/**
 * @brief Running COMMIT a second time (after the first COMMIT already
 *        closed the transaction) throws ExecutionError too - active_txn_ is
 *        cleared by the first handle_commit() call, so the second COMMIT
 *        sees "no transaction open" exactly like the never-began case.
 */
TEST_F(ExplicitTransactionTest, DoubleCommitSecondCallThrows) {
    engine_->execute("BEGIN;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (8, 80);");
    EXPECT_NO_THROW(engine_->execute("COMMIT;"));

    EXPECT_THROW(engine_->execute("COMMIT;"), ExecutionError);
}

// ===========================================================================
// 9. ROLLBACK with no transaction open throws ExecutionError
// ===========================================================================

/**
 * @brief Running ROLLBACK with no BEGIN ever issued throws ExecutionError,
 *        per handle_rollback()'s documented contract.
 */
TEST_F(ExplicitTransactionTest, RollbackWithNoTransactionOpenThrows) {
    EXPECT_THROW(engine_->execute("ROLLBACK;"), ExecutionError);
}

/**
 * @brief Running ROLLBACK a second time (after the first ROLLBACK already
 *        closed the transaction) throws ExecutionError too, for the same
 *        reason as DoubleCommitSecondCallThrows above.
 */
TEST_F(ExplicitTransactionTest, DoubleRollbackSecondCallThrows) {
    engine_->execute("BEGIN;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (9, 90);");
    EXPECT_NO_THROW(engine_->execute("ROLLBACK;"));

    EXPECT_THROW(engine_->execute("ROLLBACK;"), ExecutionError);
}

// ===========================================================================
// 10. A statement that throws inside an explicit transaction leaves it open
// ===========================================================================

/**
 * @brief An UPDATE referencing a nonexistent column inside an open explicit
 *        transaction throws PlanError (the Planner validates assignment
 *        column names against the schema before any executor runs - same
 *        finding as ThrowingStatementDoesNotBlockSubsequentStatements in
 *        executor_transaction_integration_test.cpp), but does NOT close the
 *        explicit transaction - a subsequent COMMIT still works, rather than
 *        throwing "no transaction in progress", and the earlier INSERT
 *        (made before the throw) is visible once committed.
 */
TEST_F(ExplicitTransactionTest, ThrowingStatementInsideExplicitTransactionLeavesItOpen) {
    engine_->execute("BEGIN;");
    EXPECT_NO_THROW(engine_->execute("INSERT INTO accounts (id, balance) VALUES (10, 10);"));

    EXPECT_THROW(engine_->execute("UPDATE accounts SET no_such_column = 1 WHERE id = 10;"), PlanError);

    // The transaction must still be open: COMMIT (not "no transaction in
    // progress") closes it normally, and the earlier INSERT's effect is
    // durable and visible afterward.
    EXPECT_NO_THROW(engine_->execute("COMMIT;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 10;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 10);
}

/**
 * @brief Same as above, but the explicit transaction is recovered with
 *        ROLLBACK instead of COMMIT afterward - the earlier INSERT (made
 *        before the throw) must be undone too, since ROLLBACK undoes
 *        EVERY write the transaction made, including ones from statements
 *        before the one that threw.
 */
TEST_F(ExplicitTransactionTest, ThrowingStatementInsideExplicitTransactionCanStillBeRolledBack) {
    engine_->execute("BEGIN;");
    EXPECT_NO_THROW(engine_->execute("INSERT INTO accounts (id, balance) VALUES (11, 11);"));

    EXPECT_THROW(engine_->execute("DELETE FROM no_such_table WHERE id = 1;"), PlanError);

    EXPECT_NO_THROW(engine_->execute("ROLLBACK;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 11;");
    EXPECT_TRUE(rows.empty()) << "ROLLBACK must undo the INSERT made before the throwing statement too";
}

// ===========================================================================
// 11. Locks taken inside an open explicit transaction are not released
//     until COMMIT/ROLLBACK
// ===========================================================================

/**
 * @brief An UPDATE issued inside an open (not yet committed) explicit
 *        transaction on engine_ holds its exclusive lock on that row past
 *        the statement's own completion - a concurrent UPDATE on the SAME
 *        row from a second ExecutorEngine instance (sharing the same
 *        Catalog/BPM/TransactionManager, mirroring
 *        ConcurrentUpdatesOnDifferentRowsDoNotBlockEachOther's pattern in
 *        executor_transaction_integration_test.cpp) must NOT complete within
 *        a short bounded timeout while the first transaction stays open.
 *        Once engine_ commits, the second engine's blocked call completes
 *        promptly - proving the lock really was held across the boundary
 *        between two separate execute() calls on the same explicit
 *        transaction, not released at the end of the first UPDATE statement
 *        the way an implicit transaction's lock would be.
 */
TEST_F(ExplicitTransactionTest, LockFromOpenExplicitTransactionBlocksConcurrentUpdateUntilCommit) {
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (12, 0);");

    engine_->execute("BEGIN;");
    EXPECT_NO_THROW(engine_->execute("UPDATE accounts SET balance = 111 WHERE id = 12;"));
    // Deliberately NOT committed yet - the exclusive lock on id=12 must
    // still be held by engine_'s open explicit transaction.

    ExecutorEngine engine_b(catalog_.get(), bpm_.get(), txn_manager_.get());
    std::future<void> future_b = std::async(std::launch::async, [&]() {
        engine_b.execute("UPDATE accounts SET balance = 222 WHERE id = 12;");
    });

    ASSERT_EQ(future_b.wait_for(250ms), std::future_status::timeout)
        << "second engine's UPDATE on the same row must still be blocked while engine_'s "
           "explicit transaction has not yet committed.";

    // Releasing the lock by committing engine_'s explicit transaction must
    // let the blocked second UPDATE proceed promptly.
    EXPECT_NO_THROW(engine_->execute("COMMIT;"));

    ASSERT_EQ(future_b.wait_for(2s), std::future_status::ready)
        << "second engine's UPDATE must complete promptly once the lock is released by COMMIT.";

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 12;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 222);
}

/**
 * @brief Same blocking setup as above, but the first engine's explicit
 *        transaction is ROLLED BACK instead of committed - the second
 *        engine's blocked UPDATE must still be unblocked promptly (abort()
 *        also releases every lock the transaction holds, exactly like
 *        commit() does), and observes the value the rollback restored
 *        rather than racing the undo.
 */
TEST_F(ExplicitTransactionTest, LockFromOpenExplicitTransactionIsReleasedByRollbackToo) {
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (13, 0);");

    engine_->execute("BEGIN;");
    EXPECT_NO_THROW(engine_->execute("UPDATE accounts SET balance = 111 WHERE id = 13;"));

    ExecutorEngine engine_b(catalog_.get(), bpm_.get(), txn_manager_.get());
    std::future<void> future_b = std::async(std::launch::async, [&]() {
        engine_b.execute("UPDATE accounts SET balance = 333 WHERE id = 13;");
    });

    ASSERT_EQ(future_b.wait_for(250ms), std::future_status::timeout)
        << "second engine's UPDATE on the same row must still be blocked before ROLLBACK.";

    EXPECT_NO_THROW(engine_->execute("ROLLBACK;"));

    ASSERT_EQ(future_b.wait_for(2s), std::future_status::ready)
        << "second engine's UPDATE must complete promptly once the lock is released by ROLLBACK.";

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 13;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 333)
        << "the second engine's UPDATE (333) must win, having run strictly after the first "
           "transaction's own ROLLBACK restored balance to 0 and released the row.";
}

// ===========================================================================
// 12. Backward compatibility: no BEGIN at all behaves like before
// ===========================================================================

/**
 * @brief Without ever calling BEGIN, ordinary statements through engine_
 *        still behave exactly like the pre-existing implicit, auto-commit-
 *        per-statement behavior already exhaustively covered by
 *        ExecutorTxnIntegrationTest in executor_transaction_integration_test.cpp
 *        - a smoke-test-level INSERT/UPDATE/SELECT/DELETE cycle is enough
 *        here since the exhaustive coverage lives in that other file.
 */
TEST_F(ExplicitTransactionTest, BackwardCompatibleWithoutAnyBegin) {
    EXPECT_NO_THROW(engine_->execute("INSERT INTO accounts (id, balance) VALUES (14, 40);"));
    EXPECT_NO_THROW(engine_->execute("UPDATE accounts SET balance = 41 WHERE id = 14;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 14;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 41);

    EXPECT_NO_THROW(engine_->execute("DELETE FROM accounts WHERE id = 14;"));
    std::vector<Tuple> after_delete = engine_->execute("SELECT * FROM accounts WHERE id = 14;");
    EXPECT_TRUE(after_delete.empty());
}

/**
 * @brief COMMIT/ROLLBACK still correctly throw ExecutionError on an engine
 *        that was never given a BEGIN, mirroring CommitWithNoTransactionOpenThrows/
 *        RollbackWithNoTransactionOpenThrows above but specifically as a
 *        "backward compatibility" smoke test: an application that never
 *        adopts explicit transactions at all must see the exact same
 *        rejection behavior as before this feature existed.
 */
TEST_F(ExplicitTransactionTest, CommitAndRollbackBothThrowWhenNoBeginEverIssuedInThisSession) {
    EXPECT_NO_THROW(engine_->execute("INSERT INTO accounts (id, balance) VALUES (15, 1);"));
    EXPECT_THROW(engine_->execute("COMMIT;"), ExecutionError);
    EXPECT_THROW(engine_->execute("ROLLBACK;"), ExecutionError);
}

// ===========================================================================
// Additional edge cases
// ===========================================================================

/**
 * @brief BEGIN immediately followed by COMMIT with no statements in between
 *        is a legal, no-op explicit transaction - it must not throw, and
 *        does not disturb the table's contents.
 */
TEST_F(ExplicitTransactionTest, EmptyTransactionBeginThenCommitIsANoOp) {
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (16, 16);");

    EXPECT_NO_THROW(engine_->execute("BEGIN;"));
    EXPECT_NO_THROW(engine_->execute("COMMIT;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 16;");
    ASSERT_EQ(rows.size(), 1u);
}

/**
 * @brief BEGIN immediately followed by ROLLBACK with no statements in
 *        between is equally legal - nothing to undo, but must not throw.
 */
TEST_F(ExplicitTransactionTest, EmptyTransactionBeginThenRollbackIsANoOp) {
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (17, 17);");

    EXPECT_NO_THROW(engine_->execute("BEGIN;"));
    EXPECT_NO_THROW(engine_->execute("ROLLBACK;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts WHERE id = 17;");
    ASSERT_EQ(rows.size(), 1u);
}

/**
 * @brief After COMMIT closes an explicit transaction, a fresh BEGIN can
 *        open a brand new one normally - handle_commit() fully clears
 *        active_txn_ rather than leaving it in some unusable state.
 */
TEST_F(ExplicitTransactionTest, NewBeginAfterCommitStartsFreshTransaction) {
    engine_->execute("BEGIN;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (18, 1);");
    engine_->execute("COMMIT;");

    EXPECT_NO_THROW(engine_->execute("BEGIN;"));
    EXPECT_NO_THROW(engine_->execute("INSERT INTO accounts (id, balance) VALUES (19, 2);"));
    EXPECT_NO_THROW(engine_->execute("COMMIT;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts ORDER BY id;");
    ASSERT_EQ(rows.size(), 2u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 18);
    EXPECT_EQ(rows[1].get_value(&table->schema, 0).get_integer(), 19);
}

/**
 * @brief After ROLLBACK closes an explicit transaction, a fresh BEGIN can
 *        open a brand new one normally too - handle_rollback() also fully
 *        clears active_txn_.
 */
TEST_F(ExplicitTransactionTest, NewBeginAfterRollbackStartsFreshTransaction) {
    engine_->execute("BEGIN;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (20, 1);");
    engine_->execute("ROLLBACK;");

    EXPECT_NO_THROW(engine_->execute("BEGIN;"));
    EXPECT_NO_THROW(engine_->execute("INSERT INTO accounts (id, balance) VALUES (21, 2);"));
    EXPECT_NO_THROW(engine_->execute("COMMIT;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts ORDER BY id;");
    ASSERT_EQ(rows.size(), 1u) << "id=20's INSERT must have been undone by the earlier ROLLBACK";
    EXPECT_EQ(rows[0].get_value(&catalog_->get_table("accounts")->schema, 0).get_integer(), 21);
}

/**
 * @brief A multi-row, no-WHERE UPDATE inside an explicit transaction that is
 *        then rolled back restores every affected row's original value -
 *        exercising undo_write_record()'s Update-undo path across more than
 *        one WriteRecord generated by a single statement.
 */
TEST_F(ExplicitTransactionTest, RollbackUndoesMultiRowUpdateFromSingleStatement) {
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (22, 1);");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (23, 2);");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (24, 3);");

    engine_->execute("BEGIN;");
    EXPECT_NO_THROW(engine_->execute("UPDATE accounts SET balance = 0;"));
    EXPECT_NO_THROW(engine_->execute("ROLLBACK;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts ORDER BY id;");
    ASSERT_EQ(rows.size(), 3u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 1);
    EXPECT_EQ(rows[1].get_value(&table->schema, 1).get_integer(), 2);
    EXPECT_EQ(rows[2].get_value(&table->schema, 1).get_integer(), 3);
}

/**
 * @brief A SELECT executed inside an open explicit transaction (a read-only
 *        statement sharing the same Transaction as the writes around it)
 *        works normally and observes the transaction's own uncommitted
 *        writes - confirming SELECT is not rejected or special-cased while
 *        an explicit transaction is open.
 */
TEST_F(ExplicitTransactionTest, SelectInsideOpenExplicitTransactionSeesOwnUncommittedWrites) {
    engine_->execute("BEGIN;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (25, 25);");

    std::vector<Tuple> rows;
    EXPECT_NO_THROW(rows = engine_->execute("SELECT * FROM accounts WHERE id = 25;"));
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].get_value(&catalog_->get_table("accounts")->schema, 1).get_integer(), 25);

    engine_->execute("COMMIT;");
}

// ===========================================================================
// SAVEPOINT / RELEASE SAVEPOINT / ROLLBACK TO SAVEPOINT
// ===========================================================================

/**
 * @brief A named savepoint plus ROLLBACK TO SAVEPOINT undoes only the
 *        writes made after the savepoint - the row inserted before it
 *        survives the rollback and is committed.
 */
TEST_F(ExplicitTransactionTest, RollbackToNamedSavepointUndoesOnlyWritesAfterIt) {
    engine_->execute("BEGIN;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (100, 1);");
    engine_->execute("SAVEPOINT sp1;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (101, 2);");
    EXPECT_NO_THROW(engine_->execute("ROLLBACK TO SAVEPOINT sp1;"));
    engine_->execute("COMMIT;");

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts ORDER BY id;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 100);
}

/**
 * @brief ROLLBACK TO SAVEPOINT keeps both the transaction AND the named
 *        savepoint itself alive - a second ROLLBACK TO SAVEPOINT targeting
 *        the SAME name later in the same transaction must still succeed
 *        and undo whatever was written since the first rollback-to.
 */
TEST_F(ExplicitTransactionTest, RollbackToSavepointCanBeRepeatedAgainstTheSameSavepoint) {
    engine_->execute("BEGIN;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (102, 1);");
    engine_->execute("SAVEPOINT sp1;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (103, 2);");
    EXPECT_NO_THROW(engine_->execute("ROLLBACK TO SAVEPOINT sp1;"));

    engine_->execute("INSERT INTO accounts (id, balance) VALUES (104, 3);");
    EXPECT_NO_THROW(engine_->execute("ROLLBACK TO SAVEPOINT sp1;"));

    engine_->execute("COMMIT;");

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts ORDER BY id;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 102);
}

/**
 * @brief RELEASE SAVEPOINT discards the savepoint marker WITHOUT undoing
 *        any data - both rows made before and after the savepoint survive
 *        the commit. A later ROLLBACK TO SAVEPOINT (in a fresh transaction)
 *        naming the released savepoint must throw, since it no longer
 *        exists.
 */
TEST_F(ExplicitTransactionTest, ReleaseSavepointDoesNotUndoData) {
    engine_->execute("BEGIN;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (105, 1);");
    engine_->execute("SAVEPOINT sp1;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (106, 2);");
    EXPECT_NO_THROW(engine_->execute("RELEASE SAVEPOINT sp1;"));
    engine_->execute("COMMIT;");

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts ORDER BY id;");
    ASSERT_EQ(rows.size(), 2u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 105);
    EXPECT_EQ(rows[1].get_value(&table->schema, 0).get_integer(), 106);

    // sp1 no longer exists - a fresh transaction targeting it must throw.
    engine_->execute("BEGIN;");
    EXPECT_THROW(engine_->execute("ROLLBACK TO SAVEPOINT sp1;"), ExecutionError);
    engine_->execute("ROLLBACK;");
}

/**
 * @brief RELEASE SAVEPOINT on an outer savepoint also discards every
 *        savepoint nested inside it - a later ROLLBACK TO SAVEPOINT naming
 *        the now-discarded inner savepoint must throw. The data made under
 *        both savepoints is still committed normally (release never undoes
 *        data, even when cascading over nested savepoints).
 */
TEST_F(ExplicitTransactionTest, ReleaseSavepointCascadesToNestedSavepoints) {
    engine_->execute("BEGIN;");
    engine_->execute("SAVEPOINT outer_sp;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (107, 1);");
    engine_->execute("SAVEPOINT inner_sp;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (108, 2);");

    EXPECT_NO_THROW(engine_->execute("RELEASE SAVEPOINT outer_sp;"));
    EXPECT_THROW(engine_->execute("ROLLBACK TO SAVEPOINT inner_sp;"), ExecutionError);

    engine_->execute("COMMIT;");

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts ORDER BY id;");
    ASSERT_EQ(rows.size(), 2u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 107);
    EXPECT_EQ(rows[1].get_value(&table->schema, 0).get_integer(), 108);
}

/**
 * @brief A nested BEGIN/COMMIT pair closes only the inner level: after the
 *        inner BEGIN...COMMIT, the transaction is still open (a following
 *        statement succeeds without a fresh BEGIN), and the outer COMMIT
 *        later persists everything written at both levels.
 */
TEST_F(ExplicitTransactionTest, NestedBeginCommitPairClosesOnlyInnerLevel) {
    engine_->execute("BEGIN;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (109, 1);");

    EXPECT_NO_THROW(engine_->execute("BEGIN;"));
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (110, 2);");
    EXPECT_NO_THROW(engine_->execute("COMMIT;"));

    // The transaction must still be open - a normal statement, including a
    // fresh nested BEGIN, must succeed without "no transaction in progress".
    EXPECT_NO_THROW(engine_->execute("INSERT INTO accounts (id, balance) VALUES (111, 3);"));

    // The OUTER commit closes the whole thing.
    EXPECT_NO_THROW(engine_->execute("COMMIT;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts ORDER BY id;");
    ASSERT_EQ(rows.size(), 3u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 109);
    EXPECT_EQ(rows[1].get_value(&table->schema, 0).get_integer(), 110);
    EXPECT_EQ(rows[2].get_value(&table->schema, 0).get_integer(), 111);
}

/**
 * @brief A nested BEGIN/ROLLBACK pair undoes only the inner level's
 *        writes: row B (inserted after the inner BEGIN) is gone immediately
 *        after the inner ROLLBACK, while the transaction stays open and row
 *        A (inserted before the inner BEGIN) is untouched. The outer COMMIT
 *        then persists only row A.
 */
TEST_F(ExplicitTransactionTest, NestedBeginRollbackPairUndoesOnlyInnerLevelWrites) {
    engine_->execute("BEGIN;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (112, 1);");

    EXPECT_NO_THROW(engine_->execute("BEGIN;"));
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (113, 2);");
    EXPECT_NO_THROW(engine_->execute("ROLLBACK;"));

    // Mid-transaction: only row A (112) must be visible now - row B (113)
    // was undone by the inner ROLLBACK, and the transaction is still open
    // (this SELECT runs against the SAME still-open Transaction).
    std::vector<Tuple> mid_rows = engine_->execute("SELECT * FROM accounts ORDER BY id;");
    ASSERT_EQ(mid_rows.size(), 1u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(mid_rows[0].get_value(&table->schema, 0).get_integer(), 112);

    EXPECT_NO_THROW(engine_->execute("COMMIT;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts ORDER BY id;");
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 112);
}

/**
 * @brief A named savepoint sitting on top of the savepoint stack does NOT
 *        make a bare COMMIT behave like the nested-BEGIN-closing case - the
 *        documented exception to the nested-BEGIN rule (see
 *        ExecutorEngine's "Nested BEGIN and savepoints" docs: a bare
 *        COMMIT/ROLLBACK only takes the "close just the innermost level"
 *        branch when the MOST RECENT savepoint is implicit). Here the most
 *        recent savepoint is the NAMED sp1, so bare COMMIT must commit the
 *        WHOLE transaction and fully close it.
 */
TEST_F(ExplicitTransactionTest, BareCommitWithNamedSavepointOnTopEndsWholeTransaction) {
    engine_->execute("BEGIN;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (114, 1);");
    engine_->execute("SAVEPOINT sp1;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (115, 2);");

    EXPECT_NO_THROW(engine_->execute("COMMIT;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts ORDER BY id;");
    ASSERT_EQ(rows.size(), 2u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 114);
    EXPECT_EQ(rows[1].get_value(&table->schema, 0).get_integer(), 115);

    // The transaction is now fully closed - a bare COMMIT/ROLLBACK with no
    // new BEGIN must throw "no transaction in progress", same as today's
    // pre-existing behavior for a transaction with no savepoints at all.
    EXPECT_THROW(engine_->execute("COMMIT;"), ExecutionError);
    EXPECT_THROW(engine_->execute("ROLLBACK;"), ExecutionError);
}

/**
 * @brief SAVEPOINT/RELEASE SAVEPOINT/ROLLBACK TO SAVEPOINT each throw
 *        ExecutionError when issued with no active transaction at all (no
 *        prior BEGIN in this session).
 */
TEST_F(ExplicitTransactionTest, SavepointStatementsThrowWithNoActiveTransaction) {
    EXPECT_THROW(engine_->execute("SAVEPOINT sp1;"), ExecutionError);
    EXPECT_THROW(engine_->execute("RELEASE SAVEPOINT sp1;"), ExecutionError);
    EXPECT_THROW(engine_->execute("ROLLBACK TO SAVEPOINT sp1;"), ExecutionError);
}

/**
 * @brief ROLLBACK TO SAVEPOINT / RELEASE SAVEPOINT naming a savepoint that
 *        does not exist in the currently-open transaction both throw
 *        ExecutionError.
 */
TEST_F(ExplicitTransactionTest, SavepointStatementsThrowForUnknownNameInsideActiveTransaction) {
    engine_->execute("BEGIN;");
    engine_->execute("INSERT INTO accounts (id, balance) VALUES (116, 1);");

    EXPECT_THROW(engine_->execute("ROLLBACK TO SAVEPOINT nosuch;"), ExecutionError);
    EXPECT_THROW(engine_->execute("RELEASE SAVEPOINT nosuch;"), ExecutionError);

    engine_->execute("COMMIT;");
}

/**
 * @brief BEGIN TRANSACTION and START TRANSACTION work identically to bare
 *        BEGIN end-to-end - one full INSERT+COMMIT cycle using each
 *        spelling makes the row persist normally.
 */
TEST_F(ExplicitTransactionTest, BeginTransactionAndStartTransactionWorkLikeBareBegin) {
    EXPECT_NO_THROW(engine_->execute("BEGIN TRANSACTION;"));
    EXPECT_NO_THROW(engine_->execute("INSERT INTO accounts (id, balance) VALUES (117, 1);"));
    EXPECT_NO_THROW(engine_->execute("COMMIT;"));

    EXPECT_NO_THROW(engine_->execute("START TRANSACTION;"));
    EXPECT_NO_THROW(engine_->execute("INSERT INTO accounts (id, balance) VALUES (118, 2);"));
    EXPECT_NO_THROW(engine_->execute("COMMIT;"));

    std::vector<Tuple> rows = engine_->execute("SELECT * FROM accounts ORDER BY id;");
    ASSERT_EQ(rows.size(), 2u);
    TableInfo* table = catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 117);
    EXPECT_EQ(rows[1].get_value(&table->schema, 0).get_integer(), 118);
}
}  // namespace
