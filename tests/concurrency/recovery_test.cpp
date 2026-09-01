/**
 * @file recovery_test.cpp
 * @brief Integration tests for RecoveryManager's ARIES-style crash recovery
 *        (analysis pass + redo pass + undo pass over the WAL).
 *
 * This file builds the SAME full stack as
 * tests/concurrency/executor_transaction_integration_test.cpp /
 * explicit_transaction_test.cpp - DiskManager, BufferPoolManager, Catalog,
 * LogManager, LockManager, TransactionManager, and an ExecutorEngine wired
 * to all of the above - but the central technique this file adds on top is
 * SIMULATING A CRASH: constructing that whole stack as raw heap pointers
 * (rather than the usual std::unique_ptr members), running some statements
 * "before the crash", then deliberately NEVER calling delete on the
 * BufferPoolManager/LogManager pointers at the simulated crash point. Both
 * classes' destructors (BufferPoolManager::~BufferPoolManager() calls
 * flush_all_pages(); LogManager::~LogManager() flushes any still-buffered
 * records - see both classes' header docs) would otherwise make an ordinary
 * C++ object teardown look exactly like a clean shutdown, silently undoing
 * the whole point of a crash test (a clean shutdown leaves nothing for undo
 * to fix). Skipping those destructors mid-test means whatever was actually
 * written through to disk via explicit flush_page()/flush_all_pages() calls
 * (or evicted under a deliberately small buffer pool) survives exactly as a
 * real crash would leave it, and whatever was only sitting in memory does
 * not - then a FRESH DiskManager/BufferPoolManager/Catalog/LogManager set is
 * constructed against the SAME on-disk files (simulating the process
 * restarting), a RecoveryManager is run against that fresh stack, and a
 * fresh ExecutorEngine is used to SELECT and verify the post-recovery state.
 *
 * The original (pre-crash) BufferPoolManager/LogManager pointers are only
 * ever deleted at the very end of each test body, AFTER recovery has
 * already run and been verified against the separate fresh instances -
 * deleting them late does not retroactively "undo" the simulated crash,
 * since recovery already consumed the on-disk state the crash left behind.
 *
 * Test #4 (an aborted transaction whose write was never actually undone
 * in-process) cannot be reached through ExecutorEngine's normal SQL path,
 * since ExecutorEngine::run()'s catch block now calls
 * undo_transaction_writes() before TransactionManager::abort() for any
 * statement that throws, and handle_rollback() does the same for an
 * explicit ROLLBACK - both already undo the live write before this file's
 * RecoveryManager would ever get a chance to. To recreate "what an Abort
 * record with un-undone writes looks like on disk" (the scenario
 * TransactionManager::abort() alone cannot fix - see
 * concurrency/transaction_manager.hpp's documented limitation), this file
 * bypasses ExecutorEngine entirely for that one test: it drives
 * TransactionManager::begin()/abort() and a raw TableHeap::insert_tuple() +
 * LogManager::append_log(LogRecordType::Insert) call directly, mimicking
 * exactly what InsertExecutor would have appended to the WAL, then calls
 * txn_manager_->abort() WITHOUT ever calling
 * ExecutorEngine::undo_transaction_writes() - leaving the row physically on
 * disk with only an Abort record (no Commit) in the WAL, which is precisely
 * the on-disk shape RecoveryManager::analysis_pass() must classify as a
 * loser and undo_pass() must fix up independently of any live abort.
 */

#include "concurrency/recovery_manager.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "buffer/buffer_pool_manager.hpp"
#include "catalog/catalog.hpp"
#include "concurrency/lock_manager.hpp"
#include "concurrency/log_manager.hpp"
#include "concurrency/transaction.hpp"
#include "concurrency/transaction_manager.hpp"
#include "executor/executor_engine.hpp"
#include "storage/disk_manager.hpp"
#include "storage/table_heap.hpp"
#include "storage/tuple.hpp"
#include "storage/value.hpp"

using namespace minidb;

namespace {

/// Monotonically-increasing counter so every test gets unique temp
/// filenames, matching the pattern used throughout this codebase's tests
/// (executor_transaction_integration_test, explicit_transaction_test).
std::atomic<int> g_counter{0};


/**
 * @brief Shared fixture for crash-recovery tests.
 *
 * Unlike the existing transaction integration test fixtures (which hold
 * the stack in std::unique_ptr members so TearDown() can rely on ordinary
 * destruction order), this fixture intentionally constructs every module
 * as a raw, manually-`new`'d pointer. This is the only way to skip a
 * destructor mid-test (the "simulated crash" point) while keeping the
 * SAME object alive for the rest of that one test's pre-crash setup - a
 * std::unique_ptr would need an explicit `.reset()` to achieve the same
 * effect, which is equivalent but less obviously intentional than a plain
 * `delete` at the exact line documenting the simulated crash.
 *
 * SetUp() only picks unique temp file paths and removes any stale files
 * from a previous crashed run; it does NOT construct the database stack
 * itself, since each test needs a different pre-crash statement sequence
 * and a different small/large buffer-pool size. TearDown() deletes
 * whichever of this fixture's pointer members are still non-null (every
 * test is expected to have already deleted its own pointers by the time
 * it returns, but TearDown() is a defensive backstop against a leak if an
 * ASSERT_* macro returns early) and removes both temp files.
 */
class RecoveryTest : public ::testing::Test {
protected:
    void SetUp() override {
        const int id = g_counter.fetch_add(1);
        const ::testing::TestInfo* info =
            ::testing::UnitTest::GetInstance()->current_test_info();

        const std::string base_name =
            "minidb_recovery_test_" + std::string(info->name()) + "_" + std::to_string(id);

        db_path_  = std::filesystem::temp_directory_path() / (base_name + ".minidb");
        wal_path_ = std::filesystem::temp_directory_path() / (base_name + ".wal");

        // Remove stale files from a previous crashed run.
        std::filesystem::remove(db_path_);
        std::filesystem::remove(wal_path_);
    }

    void TearDown() override {
        // Defensive backstop: delete anything a test left non-null (every
        // test is expected to have already cleaned up its own pointers,
        // but an early ASSERT_* failure could skip that cleanup code).
        delete pre_engine_;
        delete pre_txn_manager_;
        delete pre_lock_manager_;
        delete pre_log_manager_;
        delete pre_catalog_;
        delete pre_bpm_;
        delete pre_disk_manager_;

        delete post_engine_;
        delete post_txn_manager_;
        delete post_lock_manager_;
        delete post_log_manager_;
        delete post_catalog_;
        delete post_bpm_;
        delete post_disk_manager_;

        std::error_code ec;
        std::filesystem::remove(db_path_, ec);
        std::filesystem::remove(wal_path_, ec);
    }

    /**
     * @brief Builds the "before the crash" stack: a fresh DiskManager,
     *        BufferPoolManager (with the given pool size, small for tests
     *        that need to force eviction), Catalog, LogManager,
     *        LockManager, TransactionManager, and an ExecutorEngine wired
     *        to all of the above, plus the standard "accounts" table.
     *
     * @param pool_size Buffer pool size for the pre-crash BufferPoolManager.
     *        Pass a small value (e.g. 2-3) to force eviction of dirty
     *        pages under enough INSERTs; pass a large value (e.g. 50) when
     *        a test wants to guarantee NO eviction happens.
     */
    void build_pre_crash_stack(size_t pool_size) {
        pre_disk_manager_ = new DiskManager(db_path_.string());
        pre_bpm_          = new BufferPoolManager(pool_size, pre_disk_manager_);
        pre_catalog_      = new Catalog(pre_bpm_);
        pre_log_manager_  = new LogManager(wal_path_.string());
        pre_lock_manager_ = new LockManager();
        pre_txn_manager_  = new TransactionManager(pre_log_manager_, pre_lock_manager_);

        Schema accounts_schema(std::vector<Column>{
            Column{"id", TypeId::INTEGER, /*nullable=*/false, /*primary_key=*/true},
            Column{"balance", TypeId::INTEGER, /*nullable=*/true, /*primary_key=*/false},
        });
        ASSERT_NE(pre_catalog_->create_table("accounts", accounts_schema), nullptr);

        pre_engine_ = new ExecutorEngine(pre_catalog_, pre_bpm_, pre_txn_manager_);
    }

    /**
     * @brief Forces BOTH the buffer pool's dirty pages AND the WAL's
     *        currently-buffered log records durable, immediately before a
     *        simulated crash point.
     *
     * WHY both, together, in one helper: BufferPoolManager and LogManager
     * are two entirely independent durability mechanisms (see each class's
     * own header docs) - flush_all_pages() does not touch the WAL, and
     * LogManager::flush() does not touch table data pages. A test that
     * calls only pre_bpm_->flush_all_pages() (the original, pre-Catalog-
     * reload version of this fixture's pattern) makes the affected ROW
     * durable, but leaves its describing LogRecord(s) (Begin/Insert/Update/
     * Delete - whichever this transaction appended via append_log(), which
     * only buffers in memory until flush() is explicitly called, per
     * LogManager::flush()'s own contract) sitting purely in
     * pre_log_manager_'s in-memory log_buffer_, which is silently lost the
     * moment pre_log_manager_'s destructor is skipped by simulate_crash()
     * below. Without this, RecoveryManager::analysis_pass() (which reads
     * records back via a FRESH LogManager's read_all_records(), itself
     * reading only log_file_ from disk - see log_manager.cpp) would never
     * even learn this transaction existed, so undo_pass() could never
     * undo its write - silently defeating the very scenario most of this
     * file's tests are written to exercise. Only TransactionManager::
     * commit() flushes the WAL on its own (the WAL durability rule for a
     * commit's own record); begin()/abort() and every raw append_log() call
     * do not, so any test whose last write-relevant action before the
     * simulated crash is anything other than a commit must call this
     * helper (or otherwise ensure a later commit's flush covers the
     * relevant LSNs, as the eviction-pressure test's repeated COMMITs
     * already do) to make its WAL records visible to recovery at all.
     *
     * Passes lsn_t's maximum value to LogManager::flush() so that every
     * record currently buffered (regardless of its actual LSN) is written
     * out - this mirrors flush_all_pages()'s "everything currently dirty,
     * not just one specific page" breadth on the WAL side.
     */
    void flush_everything_before_crash() {
        pre_bpm_->flush_all_pages();
        pre_log_manager_->flush(std::numeric_limits<lsn_t>::max());
    }

    /**
     * @brief Simulates the crash: deliberately does NOT call delete on
     *        pre_bpm_/pre_log_manager_ (skipping their destructors, which
     *        would otherwise flush everything and erase the whole point of
     *        this test). Only pre_catalog_/pre_lock_manager_/
     *        pre_txn_manager_/pre_engine_ - none of which do anything
     *        destructive on teardown - are deleted now, since nothing past
     *        this point needs them and leaving them allocated until
     *        TearDown() would not change what is on disk either way.
     *
     * WHY pre_disk_manager_ is deliberately NOT deleted here (corrected from
     * an earlier version of this fixture that DID delete it at this point):
     * pre_bpm_ is a non-owning raw BufferPoolManager* that holds a raw,
     * non-owning DiskManager* pointing at pre_disk_manager_ (see
     * BufferPoolManager's constructor) - pre_bpm_ is deliberately KEPT ALIVE
     * past this method (see above), and its eventual destruction (at the end
     * of each test, in TearDown()'s defensive delete pre_bpm_) calls
     * flush_all_pages(), which dereferences disk_manager_ to write any still
     * -dirty pages. Deleting pre_disk_manager_ here, before pre_bpm_ is
     * deleted, would leave pre_bpm_ holding a dangling DiskManager* - a
     * use-after-free the moment pre_bpm_ is later destroyed, which manifests
     * as nondeterministic heap corruption / crashes at SEEMINGLY unrelated
     * later points in the test run (exactly the symptom this fixture must
     * avoid). pre_disk_manager_ is instead deleted together with pre_bpm_ at
     * the end of each test (or by TearDown()'s defensive backstop), strictly
     * AFTER pre_bpm_ itself has already been deleted.
     */
    void simulate_crash() {
        delete pre_engine_;
        pre_engine_ = nullptr;
        delete pre_txn_manager_;
        pre_txn_manager_ = nullptr;
        delete pre_lock_manager_;
        pre_lock_manager_ = nullptr;
        delete pre_catalog_;
        pre_catalog_ = nullptr;
        // pre_disk_manager_/pre_bpm_/pre_log_manager_ deliberately NOT
        // deleted here - see this method's docs. pre_bpm_/pre_log_manager_
        // are kept alive so undeleted dirty pages/buffered WAL records
        // mirror what a real crash would leave behind; pre_disk_manager_
        // must outlive pre_bpm_ (which holds a raw, non-owning pointer to
        // it) and so is deleted together with it - at the very end of each
        // test, after recovery has already run and been verified.
    }

    /**
     * @brief Builds the "after the crash" (post-restart) stack: a fresh
     *        DiskManager/BufferPoolManager/Catalog/LogManager pointed at
     *        the SAME file paths, then runs RecoveryManager::recover()
     *        against them, then wires up a fresh ExecutorEngine (with its
     *        own fresh LockManager/TransactionManager, since recovery
     *        itself needs neither) for post-recovery SELECT verification.
     *
     * @param pool_size Buffer pool size for the post-crash BufferPoolManager.
     */
    void build_post_crash_stack_and_recover(size_t pool_size) {
        post_disk_manager_ = new DiskManager(db_path_.string());
        post_bpm_          = new BufferPoolManager(pool_size, post_disk_manager_);
        post_catalog_      = new Catalog(post_bpm_);
        post_log_manager_  = new LogManager(wal_path_.string());

        RecoveryManager recovery(post_log_manager_, post_catalog_, post_bpm_);
        recovery.recover();

        post_lock_manager_ = new LockManager();
        post_txn_manager_  = new TransactionManager(post_log_manager_, post_lock_manager_);
        post_engine_       = new ExecutorEngine(post_catalog_, post_bpm_, post_txn_manager_);
    }

    std::filesystem::path db_path_;
    std::filesystem::path wal_path_;

    // "Before the crash" stack - constructed by build_pre_crash_stack(),
    // partially destroyed by simulate_crash() (see its docs for exactly
    // which pointers survive past that call).
    DiskManager* pre_disk_manager_ = nullptr;
    BufferPoolManager* pre_bpm_ = nullptr;
    Catalog* pre_catalog_ = nullptr;
    LogManager* pre_log_manager_ = nullptr;
    LockManager* pre_lock_manager_ = nullptr;
    TransactionManager* pre_txn_manager_ = nullptr;
    ExecutorEngine* pre_engine_ = nullptr;

    // "After the crash" (post-restart) stack - constructed by
    // build_post_crash_stack_and_recover().
    DiskManager* post_disk_manager_ = nullptr;
    BufferPoolManager* post_bpm_ = nullptr;
    Catalog* post_catalog_ = nullptr;
    LogManager* post_log_manager_ = nullptr;
    LockManager* post_lock_manager_ = nullptr;
    TransactionManager* post_txn_manager_ = nullptr;
    ExecutorEngine* post_engine_ = nullptr;
};

// ===========================================================================
// 1. A committed transaction's effects survive recovery untouched
// ===========================================================================

/**
 * @brief A row INSERTed and COMMITted before the crash, with its page
 *        explicitly flushed to disk beforehand, is present and correct
 *        after recovery - a winner transaction's writes are never undone.
 */
TEST_F(RecoveryTest, CommittedTransactionSurvivesRecoveryUntouched) {
    build_pre_crash_stack(/*pool_size=*/50);

    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (1, 100);");
    // Force the page durable on purpose, for a deterministic test rather
    // than relying on eviction timing.
    pre_bpm_->flush_all_pages();

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    std::vector<Tuple> rows = post_engine_->execute("SELECT * FROM accounts WHERE id = 1;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = post_catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 100);
}

// ===========================================================================
// 2. An uncommitted transaction's write, forced to disk, is undone
// ===========================================================================

/**
 * @brief An explicit BEGIN + INSERT that never reaches COMMIT, with its
 *        dirty page forced to disk before the simulated crash, has its row
 *        REMOVED by recovery - this is the core "undo fixes real on-disk
 *        corruption" scenario, proving undo is not a no-op against data
 *        that was never durable.
 */
TEST_F(RecoveryTest, UncommittedTransactionWriteForcedToDiskIsUndone) {
    build_pre_crash_stack(/*pool_size=*/50);

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (2, 200);");
    // Deliberately never COMMIT. Force the dirty page AND this transaction's
    // Begin/Insert WAL records durable anyway (see flush_everything_before_
    // crash()'s docs - without the WAL half, analysis_pass() would never
    // even learn this transaction existed, defeating this test's entire
    // point), to prove undo is what removes the row, not the page simply
    // never having reached disk in the first place.
    flush_everything_before_crash();

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    std::vector<Tuple> rows = post_engine_->execute("SELECT * FROM accounts WHERE id = 2;");
    EXPECT_TRUE(rows.empty()) << "the uncommitted INSERT's row must have been undone by recovery";
}

// ===========================================================================
// 3. An uncommitted write that never reached disk is a safe no-op for undo
// ===========================================================================

/**
 * @brief Same scenario as test 2, but the dirty page is NEVER explicitly
 *        flushed and the buffer pool is large enough that no eviction
 *        happens either - the row never reaches disk at all before the
 *        simulated crash. Recovery must still leave the database in a
 *        correct, queryable state (the row is absent, but for a different
 *        reason: it was never durable, not because undo removed it).
 */
TEST_F(RecoveryTest, UncommittedWriteNeverReachingDiskIsSafeNoOpForUndo) {
    build_pre_crash_stack(/*pool_size=*/50);

    // Flush here, BEFORE the uncommitted INSERT below, so the table's own
    // creation (which dirties both the system catalog page and the table's
    // first heap page - see Catalog::create_table's persist_catalog() call)
    // is durable. Without this, the post-crash Catalog would try to reload
    // table metadata from a system catalog page that was never actually
    // written to disk (only allocated - DiskManager::allocate_page() grows
    // the file immediately, but the SERIALIZED catalog content is a separate,
    // still-in-memory dirty page at this point), making "accounts" itself
    // undiscoverable after the simulated crash for a reason unrelated to
    // this test's actual point (which is about the INSERT's row, not the
    // table's own existence).
    pre_bpm_->flush_all_pages();

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (3, 300);");
    // Deliberately no flush_page/flush_all_pages call here, and the pool
    // (size 50) is far larger than the single page this needs, so no
    // eviction-driven flush happens either - this row, and only this row,
    // never reaches disk before the simulated crash.

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    // The point of this test is that recover() does not crash/corrupt
    // anything when undo's target was never on disk - the database must
    // still be fully queryable afterward.
    std::vector<Tuple> rows;
    EXPECT_NO_THROW(rows = post_engine_->execute("SELECT * FROM accounts WHERE id = 3;"));
    EXPECT_TRUE(rows.empty());

    // Confirm the table itself is still usable afterward (not just that
    // the SELECT didn't throw).
    EXPECT_NO_THROW(post_engine_->execute("INSERT INTO accounts (id, balance) VALUES (30, 1);"));
    std::vector<Tuple> after = post_engine_->execute("SELECT * FROM accounts WHERE id = 30;");
    ASSERT_EQ(after.size(), 1u);
}

// ===========================================================================
// 4. An aborted transaction's never-actually-undone write is fixed by
//    recovery (the scenario TransactionManager::abort() alone cannot fix)
// ===========================================================================

/**
 * @brief Bypasses ExecutorEngine to recreate "what an Abort record with
 *        un-undone writes looks like on disk": drives TransactionManager
 *        directly, inserts a row via a raw TableHeap + manually appends the
 *        matching WAL Insert record (mimicking InsertExecutor), forces the
 *        page durable, then calls txn_manager_->abort() WITHOUT ever
 *        calling ExecutorEngine::undo_transaction_writes() - leaving the
 *        row physically present with only an Abort record (no Commit) in
 *        the WAL. Confirms recovery's independent undo pass removes the row
 *        even though the live abort never touched it.
 *
 * Approximation note: a real ExecutorEngine-driven abort (a statement
 * throwing inside an implicit transaction, or an explicit ROLLBACK) now
 * always calls undo_transaction_writes() before txn_manager_->abort() (see
 * executor_engine.cpp), so this exact "Abort record with a live, un-undone
 * write" shape is not reachable through the public SQL pipeline anymore -
 * it could only really happen if the process crashed BETWEEN appending the
 * Abort record and undo_transaction_writes() finishing its in-process undo.
 * Driving TransactionManager/TableHeap/LogManager directly is the most
 * faithful way to reconstruct that exact on-disk shape without relying on
 * timing a real crash mid-undo.
 */
TEST_F(RecoveryTest, AbortedTransactionWithUnUndoneWriteIsFixedByRecovery) {
    build_pre_crash_stack(/*pool_size=*/50);

    TableInfo* info = pre_catalog_->get_table("accounts");
    ASSERT_NE(info, nullptr);

    Transaction* txn = pre_txn_manager_->begin();

    TableHeap table_heap(pre_bpm_, info->first_page_id);
    Tuple new_tuple(std::vector<Value>{Value(4), Value(400)}, &info->schema);
    RID rid{};
    ASSERT_TRUE(table_heap.insert_tuple(new_tuple, &rid));

    // Manually append the WAL Insert record InsertExecutor would have
    // appended, so analysis_pass() sees this row's write under txn's id.
    LogRecord insert_record;
    insert_record.txn_id    = txn->get_txn_id();
    insert_record.type      = LogRecordType::Insert;
    insert_record.rid       = rid;
    insert_record.table_name = "accounts";
    insert_record.new_tuple = new_tuple;
    pre_log_manager_->append_log(insert_record);

    // Force the row durable on purpose, so this test does not depend on
    // eviction timing.
    pre_bpm_->flush_all_pages();

    // Abort WITHOUT calling undo_transaction_writes() first - this is the
    // exact gap TransactionManager::abort() itself cannot close (see its
    // documented limitation), reproducing "an Abort record exists, but the
    // row it describes was never actually undone in-process."
    pre_txn_manager_->abort(txn);

    // abort() only append_log()s the Abort record - like begin(), it never
    // flushes (only commit() does, per the WAL durability rule for commits
    // specifically). Flush now so the Begin + manually-appended Insert +
    // Abort records this test's whole premise depends on are all actually
    // readable by the post-crash analysis_pass(), not silently lost along
    // with pre_log_manager_'s in-memory buffer when simulate_crash() skips
    // its destructor below.
    pre_log_manager_->flush(std::numeric_limits<lsn_t>::max());

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    std::vector<Tuple> rows = post_engine_->execute("SELECT * FROM accounts WHERE id = 4;");
    EXPECT_TRUE(rows.empty())
        << "recovery must undo the aborted transaction's write independently of the live abort";
}

// ===========================================================================
// 5. Multiple loser transactions are all undone independently
// ===========================================================================

/**
 * @brief Two separate uncommitted explicit transactions, each inserting a
 *        different row and each forced durable, are BOTH undone by a single
 *        recover() call - confirms undo_pass() correctly iterates every key
 *        of loser_writes_, not just the first.
 */
TEST_F(RecoveryTest, MultipleLoserTransactionsAreAllUndoneIndependently) {
    build_pre_crash_stack(/*pool_size=*/50);

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (5, 500);");
    pre_engine_->execute("COMMIT;");

    // Two more explicit transactions, neither ever committed.
    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (6, 600);");
    pre_bpm_->flush_all_pages();
    // (Deliberately left open - no COMMIT/ROLLBACK. A fresh BEGIN on the
    // SAME engine would throw "already open", so a second ExecutorEngine
    // sharing the stack is used for the second loser transaction.)

    ExecutorEngine second_engine(pre_catalog_, pre_bpm_, pre_txn_manager_);
    second_engine.execute("BEGIN;");
    second_engine.execute("INSERT INTO accounts (id, balance) VALUES (7, 700);");
    // Final pre-crash flush: covers both loser transactions' rows (buffer
    // pool) AND both their Begin/Insert WAL records (neither transaction
    // ever commits, so nothing else would flush their WAL records before
    // the simulated crash - see flush_everything_before_crash()'s docs).
    flush_everything_before_crash();

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    std::vector<Tuple> winner = post_engine_->execute("SELECT * FROM accounts WHERE id = 5;");
    ASSERT_EQ(winner.size(), 1u) << "the committed row must survive";

    std::vector<Tuple> loser_a = post_engine_->execute("SELECT * FROM accounts WHERE id = 6;");
    EXPECT_TRUE(loser_a.empty()) << "the first uncommitted transaction's row must be undone";

    std::vector<Tuple> loser_b = post_engine_->execute("SELECT * FROM accounts WHERE id = 7;");
    EXPECT_TRUE(loser_b.empty()) << "the second uncommitted transaction's row must be undone too";
}

// ===========================================================================
// 6. A loser transaction's UPDATE-then-DELETE on the same row is undone
//    correctly via rid_remap, restoring the ORIGINAL pre-transaction state
// ===========================================================================

/**
 * @brief Mirrors the rid_remap bug this project's ROLLBACK feature found:
 *        a transaction that UPDATEs then DELETEs the same row, never
 *        commits, crashes - recovery must restore the row to its ORIGINAL
 *        pre-transaction value, not the intermediate UPDATE value,
 *        exercising RecoveryManager::undo_write_record()'s rid_remap path
 *        (the Delete-undo's re-insertion may relocate the row to a new
 *        RID, which the earlier-in-the-reverse-loop Update-undo must still
 *        find via rid_remap).
 */
TEST_F(RecoveryTest, UpdateThenDeleteOnSameRowUndoneCorrectlyViaRidRemap) {
    build_pre_crash_stack(/*pool_size=*/50);

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (8, 1);");
    pre_engine_->execute("COMMIT;");

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("UPDATE accounts SET balance = 999 WHERE id = 8;");
    pre_engine_->execute("DELETE FROM accounts WHERE id = 8;");
    // Deliberately never COMMIT/ROLLBACK - so nothing else flushes this
    // transaction's Begin/Update/Delete WAL records; flush both halves
    // explicitly here.
    flush_everything_before_crash();

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    std::vector<Tuple> rows = post_engine_->execute("SELECT * FROM accounts WHERE id = 8;");
    ASSERT_EQ(rows.size(), 1u) << "row must be restored, not left deleted";
    TableInfo* table = post_catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 1)
        << "must be the ORIGINAL pre-transaction value 1, not the intermediate UPDATE's 999";
}

// ===========================================================================
// 7. recover() on a WAL with only winners is a safe no-op
// ===========================================================================

/**
 * @brief A WAL containing only committed transactions leaves recover() with
 *        nothing to undo - every row inserted before the crash remains
 *        exactly as committed.
 */
TEST_F(RecoveryTest, RecoverWithOnlyWinnersIsSafeNoOp) {
    build_pre_crash_stack(/*pool_size=*/50);

    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (9, 900);");
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (10, 1000);");
    pre_engine_->execute("UPDATE accounts SET balance = 1001 WHERE id = 10;");
    pre_bpm_->flush_all_pages();

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    std::vector<Tuple> rows = post_engine_->execute("SELECT * FROM accounts ORDER BY id;");
    ASSERT_EQ(rows.size(), 2u);
    TableInfo* table = post_catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 9);
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 900);
    EXPECT_EQ(rows[1].get_value(&table->schema, 0).get_integer(), 10);
    EXPECT_EQ(rows[1].get_value(&table->schema, 1).get_integer(), 1001);
}

// ===========================================================================
// 8. recover() on a completely fresh/empty database does not crash
// ===========================================================================

/**
 * @brief A database that has never had any statement run against it (empty
 *        WAL, empty table) survives recover() without error and remains
 *        queryable - the simplest possible "no crash recovery work to do"
 *        case (distinct from test 7, which has a non-empty but
 *        all-winners WAL).
 */
TEST_F(RecoveryTest, RecoverOnFreshEmptyDatabaseDoesNotCrash) {
    build_pre_crash_stack(/*pool_size=*/50);
    // No statements at all before the simulated crash.
    pre_bpm_->flush_all_pages();

    simulate_crash();

    EXPECT_NO_THROW(build_post_crash_stack_and_recover(/*pool_size=*/50));

    std::vector<Tuple> rows;
    EXPECT_NO_THROW(rows = post_engine_->execute("SELECT * FROM accounts;"));
    EXPECT_TRUE(rows.empty());
}

// ===========================================================================
// 9. An uncommitted, read-only transaction (no writes) is handled safely
// ===========================================================================

/**
 * @brief An explicit BEGIN followed only by a SELECT (no INSERT/UPDATE/
 *        DELETE at all), never committed, crashes - this transaction is a
 *        loser with an EMPTY write list (loser_writes_[txn_id] == {}, per
 *        analysis_pass()'s Begin-record handling). Confirms undo_pass()
 *        does not error out iterating an empty vector for this txn_id.
 */
TEST_F(RecoveryTest, UncommittedReadOnlyTransactionIsHandledSafely) {
    build_pre_crash_stack(/*pool_size=*/50);

    // Implicit (no surrounding BEGIN) - this statement begins and commits
    // its own transaction internally, so there is no separate explicit
    // COMMIT to issue for it (an explicit COMMIT here would throw "no
    // transaction is in progress", since ExecutorEngine::handle_commit()
    // requires an active_txn_ that only an explicit BEGIN establishes).
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (11, 1100);");

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("SELECT * FROM accounts WHERE id = 11;");
    // Deliberately never COMMIT/ROLLBACK - a pure-read loser transaction.
    // Flush the WAL too (not just the buffer pool) so this transaction's
    // Begin record actually reaches disk and analysis_pass() really does
    // exercise its "Begin with an empty write list" handling post-crash -
    // without this, the Begin record would be silently lost along with
    // pre_log_manager_'s in-memory buffer, and this test would pass for the
    // wrong reason (recovery never even seeing txn 2 existed, rather than
    // seeing it and correctly doing nothing for it).
    flush_everything_before_crash();

    simulate_crash();

    EXPECT_NO_THROW(build_post_crash_stack_and_recover(/*pool_size=*/50));

    std::vector<Tuple> rows = post_engine_->execute("SELECT * FROM accounts WHERE id = 11;");
    ASSERT_EQ(rows.size(), 1u) << "the earlier COMMITted row must be unaffected by the read-only loser";
    TableInfo* table = post_catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 1100);
}

// ===========================================================================
// 10. Post-recovery database is fully usable, not just read-only-checkable
// ===========================================================================

/**
 * @brief After recover() runs, the database can be written to normally
 *        with a fresh ExecutorEngine/TransactionManager - confirms recovery
 *        leaves the Catalog/BufferPoolManager in a fully usable state
 *        rather than merely "queryable for verification purposes."
 */
TEST_F(RecoveryTest, DatabaseIsFullyUsableAfterRecovery) {
    build_pre_crash_stack(/*pool_size=*/50);

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (12, 1200);");
    // Never committed - flush both the row's page and this transaction's
    // Begin/Insert WAL records, so recovery actually has something to undo
    // (rather than this row merely being absent because its WAL record was
    // silently lost along with pre_log_manager_'s in-memory buffer).
    flush_everything_before_crash();

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    std::vector<Tuple> before = post_engine_->execute("SELECT * FROM accounts WHERE id = 12;");
    EXPECT_TRUE(before.empty());

    // The post-recovery engine must support ordinary new statements -
    // INSERT, UPDATE, and DELETE - exactly like any freshly started engine.
    EXPECT_NO_THROW(post_engine_->execute("INSERT INTO accounts (id, balance) VALUES (13, 1300);"));
    EXPECT_NO_THROW(post_engine_->execute("UPDATE accounts SET balance = 1301 WHERE id = 13;"));

    std::vector<Tuple> rows = post_engine_->execute("SELECT * FROM accounts WHERE id = 13;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = post_catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 1301);

    EXPECT_NO_THROW(post_engine_->execute("DELETE FROM accounts WHERE id = 13;"));
    std::vector<Tuple> after_delete = post_engine_->execute("SELECT * FROM accounts WHERE id = 13;");
    EXPECT_TRUE(after_delete.empty());
}

// ===========================================================================
// 11. Eviction-driven (not explicit-flush-driven) dirty page reaching disk
//     is also undone - proves undo against a genuinely evicted STEAL
// ===========================================================================

/**
 * @brief Using a SINGLE-FRAME buffer pool, with the catalog page repeatedly
 *        re-fetched between INSERTs to force genuine contention for that one
 *        frame, the table heap page holding an uncommitted row is evicted
 *        (and thus written to disk as a side effect of eviction, never via
 *        an explicit flush call) - recovery still undoes that row, proving
 *        undo fixes a genuinely-evicted STEAL, not just a deliberately
 *        flushed page.
 *
 * WHY the catalog page must be explicitly re-fetched in the loop below
 * (discovered the hard way: an earlier version of this test relied solely on
 * a small pool_size and a pressure loop of plain INSERTs, expecting the
 * buffer pool to need MORE pages than the pool could hold - but
 * Catalog::get_table() is a pure in-memory map lookup that never touches the
 * buffer pool, and "accounts"'s 2-INTEGER-column rows are small enough that
 * even 41 of them fit on a SINGLE TablePage, so a plain INSERT-only loop
 * only ever fetches ONE page (the table's own first heap page) - it never
 * gets evicted no matter how small the pool is, since nothing else ever
 * asks for a different page_id, and the row data sits in memory, unflushed,
 * until simulate_crash() discards it entirely - both id=14's row AND every
 * "committed" row from the loop, defeating the test's premise): this
 * version explicitly calls pre_bpm_->fetch_page(1) (the catalog page) once
 * per iteration to manufacture real contention against the table's heap
 * page within a single-frame pool, forcing BufferPoolManager's internal
 * eviction path (not any explicit flush call) to write the table page's
 * current content - including id=14's still-uncommitted row, the first
 * several iterations - to disk.
 */
TEST_F(RecoveryTest, EvictionDrivenDirtyPageFromUncommittedTransactionIsUndone) {
    build_pre_crash_stack(/*pool_size=*/1);

    // Flush here, BEFORE the uncommitted INSERT below, so the table's own
    // creation (which dirties the system catalog page - see Catalog::
    // create_table's persist_catalog() call) is durable on its own,
    // independently of whatever eviction churn the pressure loop below
    // causes.
    pre_bpm_->flush_all_pages();

    Transaction* loser_txn = pre_txn_manager_->begin();
    TableInfo* info = pre_catalog_->get_table("accounts");
    ASSERT_NE(info, nullptr);
    {
        // INSERT id=14 directly via TableHeap (bypassing ExecutorEngine, the
        // same pattern test 4 uses) so this row's transaction is NOT the one
        // ExecutorEngine::execute("BEGIN;")/("COMMIT;") would manage - this
        // avoids the structural trap an ExecutorEngine-driven "BEGIN; INSERT
        // 14; <loop of independent implicit statements>;" would fall into:
        // ExecutorEngine only ever tracks ONE active_txn_ at a time, so any
        // subsequent explicit BEGIN/COMMIT in the SAME engine would either
        // throw ("already open") or - worse - silently operate on/commit
        // THIS transaction instead of a fresh implicit one, accidentally
        // turning id=14 into a winner.
        TableHeap table_heap(pre_bpm_, info->first_page_id);
        Tuple new_tuple(std::vector<Value>{Value(14), Value(1400)}, &info->schema);
        RID rid{};
        ASSERT_TRUE(table_heap.insert_tuple(new_tuple, &rid));

        LogRecord begin_record;
        begin_record.txn_id = loser_txn->get_txn_id();
        begin_record.type = LogRecordType::Begin;
        pre_log_manager_->append_log(begin_record);

        LogRecord insert_record;
        insert_record.txn_id = loser_txn->get_txn_id();
        insert_record.type = LogRecordType::Insert;
        insert_record.rid = rid;
        insert_record.table_name = "accounts";
        insert_record.new_tuple = new_tuple;
        pre_log_manager_->append_log(insert_record);
    }

    // Force eviction pressure: each iteration fetches+unpins the catalog
    // page (page 1) BEFORE its own implicit INSERT+COMMIT - with only ONE
    // frame available, fetching page 1 necessarily evicts the table's page
    // (writing its current dirty content, including id=14's row early on,
    // to disk via BufferPoolManager's internal eviction path - never an
    // explicit flush call from this test), and the subsequent INSERT then
    // evicts page 1 right back out to re-fetch the table's page. Each
    // iteration's own implicit transaction (no surrounding BEGIN) commits
    // itself, independently of loser_txn above.
    for (int i = 100; i < 140; ++i) {
        Page* catalog_page = pre_bpm_->fetch_page(1);
        ASSERT_NE(catalog_page, nullptr);
        pre_bpm_->unpin_page(1, /*is_dirty=*/false);

        pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (" + std::to_string(i) + ", 1);");
    }
    // loser_txn (holding id=14) is deliberately never committed/aborted -
    // its row has nonetheless been written to disk several times over by
    // the eviction pressure above, well before the simulated crash.

    // One final fetch_page(1) to evict-and-write the table's page ONE more
    // time after the loop's last INSERT (id=139) - without this, that last
    // INSERT's dirty content sits unevicted in the single frame right up to
    // the simulated crash and would be lost, since nothing after the loop
    // would otherwise ever need a different page_id to force one final
    // eviction.
    {
        Page* catalog_page = pre_bpm_->fetch_page(1);
        ASSERT_NE(catalog_page, nullptr);
        pre_bpm_->unpin_page(1, /*is_dirty=*/false);
    }

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/1);

    std::vector<Tuple> rows = post_engine_->execute("SELECT * FROM accounts WHERE id = 14;");
    EXPECT_TRUE(rows.empty()) << "the uncommitted row, evicted to disk under pool pressure, must be undone";

    // The 40 committed rows from the pressure loop must all still be
    // present, confirming undo only touched the loser's row.
    std::vector<Tuple> committed = post_engine_->execute("SELECT * FROM accounts WHERE id >= 100;");
    EXPECT_EQ(committed.size(), 40u);
}

// ===========================================================================
// 12. A loser transaction's pure DELETE (no prior write in this txn) is
//     undone by re-inserting the row with its original content
// ===========================================================================

/**
 * @brief An explicit transaction that only DELETEs a previously-committed
 *        row (no INSERT/UPDATE of its own), never commits, crashes -
 *        recovery re-inserts the row via undo_write_record()'s Delete-undo
 *        path, restoring its original column values.
 */
TEST_F(RecoveryTest, LoserPureDeleteIsUndoneByReinsertingOriginalRow) {
    build_pre_crash_stack(/*pool_size=*/50);

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (15, 1500);");
    pre_engine_->execute("COMMIT;");

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("DELETE FROM accounts WHERE id = 15;");
    // Deliberately never COMMIT/ROLLBACK - flush both halves so this
    // transaction's Begin/Delete WAL records (never flushed by a commit of
    // their own) are actually visible to the post-crash analysis_pass().
    flush_everything_before_crash();

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    std::vector<Tuple> rows = post_engine_->execute("SELECT * FROM accounts WHERE id = 15;");
    ASSERT_EQ(rows.size(), 1u) << "the deleted row must be restored by recovery's Delete-undo";
    TableInfo* table = post_catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 0).get_integer(), 15);
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 1500);
}

// ===========================================================================
// 13. A committed INSERT whose page was NEVER flushed survives recovery via
//     redo - the headline scenario the old undo-only RecoveryManager could
//     never have recovered
// ===========================================================================

/**
 * @brief A row INSERTed and COMMITted before the crash - so its WAL Insert
 *        and Commit records are durable - but with NO explicit flush of the
 *        buffer pool at all (and a buffer pool large enough that no
 *        eviction happens either), so the data page holding that row is
 *        still only sitting dirty in memory at the moment of the simulated
 *        crash. Confirms redo_pass() reconstructs the row from the WAL even
 *        though it never reached disk before the crash - the old undo-only
 *        RecoveryManager had no mechanism to recover this case at all (a
 *        winner transaction's writes were simply never touched by either
 *        pass), since only undo existed and undo only ever removes rows.
 */
TEST_F(RecoveryTest, CommittedInsertNeverFlushedIsReconstructedByRedo) {
    build_pre_crash_stack(/*pool_size=*/50);

    // Make sure the table's own creation (system catalog page + first heap
    // page init()) is durable first, so this test isolates the ROW's
    // missing flush specifically - not the table's own existence.
    pre_bpm_->flush_all_pages();

    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (16, 1600);");
    // Deliberately flush only the WAL (so the Insert+Commit records are
    // durable), never the buffer pool - the row's page is still purely
    // in-memory, dirty, at the simulated crash point.
    pre_log_manager_->flush(std::numeric_limits<lsn_t>::max());

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    std::vector<Tuple> rows = post_engine_->execute("SELECT * FROM accounts WHERE id = 16;");
    ASSERT_EQ(rows.size(), 1u) << "redo_pass() must reconstruct a committed row never flushed before the crash";
    TableInfo* table = post_catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 1600);
}

// ===========================================================================
// 14. Multiple committed INSERTs on the same never-flushed page are all
//     reconstructed by redo
// ===========================================================================

/**
 * @brief Three separate committed transactions, each inserting one row onto
 *        what ends up being the SAME table page, with that page never
 *        flushed before the simulated crash. Confirms redo_insert_tuple()'s
 *        sequential slot-matching behavior is correct across multiple
 *        records replayed against the same page in order.
 */
TEST_F(RecoveryTest, MultipleCommittedInsertsOnSameUnflushedPageAreReconstructed) {
    build_pre_crash_stack(/*pool_size=*/50);
    pre_bpm_->flush_all_pages();

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (17, 1700);");
    pre_engine_->execute("COMMIT;");

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (18, 1800);");
    pre_engine_->execute("COMMIT;");

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (19, 1900);");
    pre_engine_->execute("COMMIT;");

    // Flush only the WAL - all three rows' pages stay purely in-memory.
    pre_log_manager_->flush(std::numeric_limits<lsn_t>::max());

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    TableInfo* table = post_catalog_->get_table("accounts");
    std::vector<Tuple> row17 = post_engine_->execute("SELECT * FROM accounts WHERE id = 17;");
    ASSERT_EQ(row17.size(), 1u);
    EXPECT_EQ(row17[0].get_value(&table->schema, 1).get_integer(), 1700);

    std::vector<Tuple> row18 = post_engine_->execute("SELECT * FROM accounts WHERE id = 18;");
    ASSERT_EQ(row18.size(), 1u);
    EXPECT_EQ(row18[0].get_value(&table->schema, 1).get_integer(), 1800);

    std::vector<Tuple> row19 = post_engine_->execute("SELECT * FROM accounts WHERE id = 19;");
    ASSERT_EQ(row19.size(), 1u);
    EXPECT_EQ(row19[0].get_value(&table->schema, 1).get_integer(), 1900);
}

// ===========================================================================
// 15. A committed UPDATE whose page was never flushed shows the UPDATED
//     value after recovery
// ===========================================================================

/**
 * @brief Insert+commit a row, then in a SEPARATE committed transaction
 *        UPDATE it, with the crash happening before the page reflecting
 *        that update is ever flushed. Confirms the row shows the UPDATED
 *        value after recovery (redo_pass() replays the Update record),
 *        not the original INSERT value.
 */
TEST_F(RecoveryTest, CommittedUpdateNeverFlushedShowsUpdatedValueAfterRecovery) {
    build_pre_crash_stack(/*pool_size=*/50);

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (20, 2000);");
    pre_engine_->execute("COMMIT;");
    // This first commit's own flush rule already makes the INSERT durable -
    // explicit flush here too just for a deterministic starting point.
    pre_bpm_->flush_all_pages();

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("UPDATE accounts SET balance = 2001 WHERE id = 20;");
    pre_engine_->execute("COMMIT;");
    // Flush only the WAL - the UPDATE's effect on the page stays purely
    // in-memory, dirty, at the simulated crash point.
    pre_log_manager_->flush(std::numeric_limits<lsn_t>::max());

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    std::vector<Tuple> rows = post_engine_->execute("SELECT * FROM accounts WHERE id = 20;");
    ASSERT_EQ(rows.size(), 1u);
    TableInfo* table = post_catalog_->get_table("accounts");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 2001)
        << "redo_pass() must replay the committed UPDATE, not leave the original INSERT value";
}

// ===========================================================================
// 16. A committed DELETE whose page was never flushed leaves the row GONE
//     after recovery
// ===========================================================================

/**
 * @brief Insert+commit a row, then in a SEPARATE committed transaction
 *        DELETE it, with the crash happening before the page reflecting
 *        that delete is ever flushed. Confirms the row is GONE after
 *        recovery - not still present from a stale on-disk page state -
 *        proving redo_pass() replays the Delete record too.
 */
TEST_F(RecoveryTest, CommittedDeleteNeverFlushedLeavesRowGoneAfterRecovery) {
    build_pre_crash_stack(/*pool_size=*/50);

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (21, 2100);");
    pre_engine_->execute("COMMIT;");
    pre_bpm_->flush_all_pages();

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("DELETE FROM accounts WHERE id = 21;");
    pre_engine_->execute("COMMIT;");
    // Flush only the WAL - the page's slot is still marked non-deleted in
    // the on-disk image at the simulated crash point.
    pre_log_manager_->flush(std::numeric_limits<lsn_t>::max());

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    std::vector<Tuple> rows = post_engine_->execute("SELECT * FROM accounts WHERE id = 21;");
    EXPECT_TRUE(rows.empty())
        << "redo_pass() must replay the committed DELETE, even though the on-disk page predates it";
}

// ===========================================================================
// 17. A winner and a loser INSERT on the same never-flushed page: the
//     winner survives, the loser does not - proving redo-then-undo ordering
// ===========================================================================

/**
 * @brief The single most important test in this file: one committed INSERT
 *        (row A) and one uncommitted/loser INSERT (row B, no Commit record
 *        at all), both landing on the SAME table page, with that page never
 *        flushed before the simulated crash. After recovery: row A must be
 *        present (reconstructed by redo_pass(), since its Insert+Commit
 *        records are both in the WAL) and row B must be ABSENT (also
 *        reconstructed by redo_pass() - "repeat history" replays losers'
 *        writes too - but then correctly removed again by undo_pass(),
 *        since row B's transaction never committed). This directly
 *        exercises the documented design: redo_pass() does not distinguish
 *        winners from losers, and undo_pass() running strictly AFTER
 *        redo_pass() is what makes a loser's net effect correctly vanish
 *        even when its write was never durable in the first place.
 */
TEST_F(RecoveryTest, MixedWinnerAndLoserInsertOnSameUnflushedPageNetCorrectly) {
    build_pre_crash_stack(/*pool_size=*/50);
    pre_bpm_->flush_all_pages();

    // Row A: a committed INSERT (the winner).
    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (22, 2200);");
    pre_engine_->execute("COMMIT;");

    // Row B: an uncommitted INSERT (the loser) - same engine's next implicit
    // transaction would conflict with an open BEGIN, so a second engine
    // sharing the same pre-crash stack drives this one, matching this
    // file's existing multi-loser test pattern.
    ExecutorEngine second_engine(pre_catalog_, pre_bpm_, pre_txn_manager_);
    second_engine.execute("BEGIN;");
    second_engine.execute("INSERT INTO accounts (id, balance) VALUES (23, 2300);");
    // Deliberately never committed/rolled back.

    // Flush only the WAL - both rows' shared page stays purely in-memory,
    // dirty, at the simulated crash point. Row A's Insert+Commit records
    // and row B's Begin+Insert (no Commit) records are all made durable by
    // this single flush.
    pre_log_manager_->flush(std::numeric_limits<lsn_t>::max());

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    TableInfo* table = post_catalog_->get_table("accounts");
    std::vector<Tuple> winner = post_engine_->execute("SELECT * FROM accounts WHERE id = 22;");
    ASSERT_EQ(winner.size(), 1u) << "the committed row must be reconstructed by redo_pass()";
    EXPECT_EQ(winner[0].get_value(&table->schema, 1).get_integer(), 2200);

    std::vector<Tuple> loser = post_engine_->execute("SELECT * FROM accounts WHERE id = 23;");
    EXPECT_TRUE(loser.empty())
        << "the uncommitted row must be redone then immediately undone again, netting out absent";
}

// ===========================================================================
// 18. A brand-new table's first committed INSERT survives recovery even
//     though only its TablePage::init() header (not the row data) was made
//     synchronously durable
// ===========================================================================

/**
 * @brief Confirms the synchronous-flush fix (TableHeap::create()/
 *        Catalog::create_table() flushing immediately after
 *        TablePage::init()) and the new TableHeap::redo_insert_tuple()
 *        mechanism work correctly TOGETHER, end-to-end: a freshly created
 *        table's first page header is durable the instant the table is
 *        created (thanks to the synchronous-flush fix), but the row this
 *        test inserts into that page is never itself flushed before the
 *        simulated crash. Recovery must still reconstruct the row.
 */
TEST_F(RecoveryTest, FreshTableFirstCommittedInsertSurvivesUnflushedRowData) {
    pre_disk_manager_ = new DiskManager(db_path_.string());
    pre_bpm_          = new BufferPoolManager(/*pool_size=*/50, pre_disk_manager_);
    pre_catalog_      = new Catalog(pre_bpm_);
    pre_log_manager_  = new LogManager(wal_path_.string());
    pre_lock_manager_ = new LockManager();
    pre_txn_manager_  = new TransactionManager(pre_log_manager_, pre_lock_manager_);

    // Create a brand-new table here (rather than relying on
    // build_pre_crash_stack()'s "accounts" table) so this test's table
    // creation and first row INSERT are clearly the only two things that
    // happen before the simulated crash. Catalog::create_table() already
    // flushes the new table's first page synchronously after init() (the
    // prerequisite fix this test is verifying interoperates correctly).
    Schema widgets_schema(std::vector<Column>{
        Column{"id", TypeId::INTEGER, /*nullable=*/false, /*primary_key=*/true},
        Column{"qty", TypeId::INTEGER, /*nullable=*/true, /*primary_key=*/false},
    });
    ASSERT_NE(pre_catalog_->create_table("widgets", widgets_schema), nullptr);
    // create_table() synchronously flushes the new table's own first page
    // (the prerequisite fix this test exercises), but the SYSTEM CATALOG
    // page (page 1, holding the table-name-to-first_page_id mapping itself)
    // is only marked dirty, not flushed, by persist_catalog() - so the
    // post-crash Catalog must still be able to discover "widgets" exists at
    // all. Flushing it here keeps this test's focus on the table's OWN row
    // data durability, matching the same prerequisite step every other test
    // in this file relies on for its table's continued discoverability.
    pre_bpm_->flush_all_pages();

    pre_engine_ = new ExecutorEngine(pre_catalog_, pre_bpm_, pre_txn_manager_);
    pre_engine_->execute("INSERT INTO widgets (id, qty) VALUES (1, 42);");
    // Flush only the WAL - the row's data is never itself flushed, but the
    // page's init() header already reached disk synchronously when the
    // table was created above.
    pre_log_manager_->flush(std::numeric_limits<lsn_t>::max());

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    std::vector<Tuple> rows = post_engine_->execute("SELECT * FROM widgets WHERE id = 1;");
    ASSERT_EQ(rows.size(), 1u) << "the row must be reconstructed even though only the page header, not "
                                  "the row data, was synchronously durable";
    TableInfo* table = post_catalog_->get_table("widgets");
    EXPECT_EQ(rows[0].get_value(&table->schema, 1).get_integer(), 42);
}

// ===========================================================================
// 19. A committed INSERT's index entry, with the INDEX's own pages never
//     flushed, is reconstructed by redo - the headline index-redo scenario
// ===========================================================================

/**
 * @brief Creates a table, creates an index on an INTEGER column, then
 *        commits an INSERT that the index-maintenance code indexes - with
 *        the crash happening before the INDEX's own B+Tree pages (not just
 *        the table's heap page) are ever flushed. Confirms
 *        redo_write_record()'s new index-maintenance code reconstructs the
 *        index entry, not just the table row (already covered by test 13).
 */
TEST_F(RecoveryTest, CommittedInsertIndexEntryNeverFlushedIsReconstructedByRedo) {
    build_pre_crash_stack(/*pool_size=*/50);

    // Index creation itself touches catalog/index pages - flush those first
    // so this test isolates the INSERT's own (row + index) effect.
    ASSERT_NE(pre_catalog_->create_index("idx_accounts_id", "accounts", "id"), nullptr);
    pre_bpm_->flush_all_pages();

    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (40, 4000);");
    // Flush only the WAL - the table's row page AND the index's B+Tree pages
    // (the root leaf gaining its first entry) stay purely in-memory, dirty,
    // at the simulated crash point.
    pre_log_manager_->flush(std::numeric_limits<lsn_t>::max());

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    IndexInfo* index = post_catalog_->get_index("idx_accounts_id");
    ASSERT_NE(index, nullptr);
    std::vector<RID> result;
    EXPECT_TRUE(index->index->get_value(40, &result))
        << "redo_write_record() must replay the committed INSERT's effect onto the index too";
    ASSERT_EQ(result.size(), 1u);

    std::vector<Tuple> rows = post_engine_->execute("SELECT * FROM accounts WHERE id = 40;");
    ASSERT_EQ(rows.size(), 1u);
}

// ===========================================================================
// 20. A committed UPDATE that changed the indexed column's value, with the
//     index's pages never flushed, finds the row under the NEW key only
// ===========================================================================

/**
 * @brief Insert+commit a row (indexed), then in a separate committed
 *        transaction UPDATE the indexed column to a new value, crashing
 *        before any of this is flushed. Confirms the index finds the row
 *        under the NEW key and not the OLD key - proving the remove-old/
 *        insert-new logic works purely from the LogRecord's old_tuple/
 *        new_tuple, without any page read.
 */
TEST_F(RecoveryTest, CommittedUpdateChangingIndexedColumnIndexReflectsNewKeyOnly) {
    build_pre_crash_stack(/*pool_size=*/50);

    ASSERT_NE(pre_catalog_->create_index("idx_accounts_id", "accounts", "id"), nullptr);
    pre_bpm_->flush_all_pages();

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (41, 4100);");
    pre_engine_->execute("COMMIT;");
    pre_bpm_->flush_all_pages();

    // A separate committed transaction that changes the INDEXED column
    // itself (id), not just balance - this is what forces the index's
    // remove-old/insert-new path, rather than leaving the key untouched.
    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("UPDATE accounts SET id = 42 WHERE id = 41;");
    pre_engine_->execute("COMMIT;");
    // Flush only the WAL - neither the table's page nor the index's pages
    // reflect this UPDATE before the simulated crash.
    pre_log_manager_->flush(std::numeric_limits<lsn_t>::max());

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    IndexInfo* index = post_catalog_->get_index("idx_accounts_id");
    ASSERT_NE(index, nullptr);

    std::vector<RID> new_key_result;
    EXPECT_TRUE(index->index->get_value(42, &new_key_result))
        << "the index must find the row under the NEW key after redo";
    ASSERT_EQ(new_key_result.size(), 1u);

    std::vector<RID> old_key_result;
    EXPECT_FALSE(index->index->get_value(41, &old_key_result))
        << "the index must NOT still find the row under the OLD key after redo";
}

// ===========================================================================
// 21. A committed DELETE's index entry removal, with the index's pages
//     never flushed, is reflected after recovery
// ===========================================================================

/**
 * @brief Insert+commit a row (indexed), delete+commit it in a separate
 *        transaction, crashing before any of this is flushed. Confirms the
 *        index does NOT find the row after recovery - the key was
 *        correctly removed by redo_write_record()'s Delete case.
 */
TEST_F(RecoveryTest, CommittedDeleteIndexEntryRemovalNeverFlushedIsReflectedAfterRecovery) {
    build_pre_crash_stack(/*pool_size=*/50);

    ASSERT_NE(pre_catalog_->create_index("idx_accounts_id", "accounts", "id"), nullptr);
    pre_bpm_->flush_all_pages();

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (43, 4300);");
    pre_engine_->execute("COMMIT;");
    pre_bpm_->flush_all_pages();

    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("DELETE FROM accounts WHERE id = 43;");
    pre_engine_->execute("COMMIT;");
    // Flush only the WAL - the index's pages still show id=43 present at
    // the simulated crash point.
    pre_log_manager_->flush(std::numeric_limits<lsn_t>::max());

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    IndexInfo* index = post_catalog_->get_index("idx_accounts_id");
    ASSERT_NE(index, nullptr);
    std::vector<RID> result;
    EXPECT_FALSE(index->index->get_value(43, &result))
        << "redo_write_record() must replay the committed DELETE's removal from the index too";

    std::vector<Tuple> rows = post_engine_->execute("SELECT * FROM accounts WHERE id = 43;");
    EXPECT_TRUE(rows.empty());
}

// ===========================================================================
// 22. A winner and a loser INSERT, both indexed, on the same never-flushed
//     index/page: the winner's key survives, the loser's does not
// ===========================================================================

/**
 * @brief Index-level analogue of test 17: a committed INSERT (row A,
 *        indexed) and an uncommitted/loser INSERT (row B, indexed) on the
 *        SAME table, both unflushed before the simulated crash. Confirms
 *        redo_pass() (which redoes both, winners and losers alike) followed
 *        by undo_pass() (which removes the loser's effect again) leaves the
 *        INDEX - not just the table - correctly consistent: row A's key is
 *        findable, row B's key is not.
 */
TEST_F(RecoveryTest, MixedWinnerAndLoserInsertBothIndexedNetCorrectlyOnIndex) {
    build_pre_crash_stack(/*pool_size=*/50);

    ASSERT_NE(pre_catalog_->create_index("idx_accounts_id", "accounts", "id"), nullptr);
    pre_bpm_->flush_all_pages();

    // Row A: a committed INSERT (the winner).
    pre_engine_->execute("BEGIN;");
    pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (44, 4400);");
    pre_engine_->execute("COMMIT;");

    // Row B: an uncommitted INSERT (the loser), via a second engine sharing
    // the same pre-crash stack (matching test 17's established pattern).
    ExecutorEngine second_engine(pre_catalog_, pre_bpm_, pre_txn_manager_);
    second_engine.execute("BEGIN;");
    second_engine.execute("INSERT INTO accounts (id, balance) VALUES (45, 4500);");
    // Deliberately never committed/rolled back.

    // Flush only the WAL - both rows' table page AND the index's pages stay
    // purely in-memory, dirty, at the simulated crash point.
    pre_log_manager_->flush(std::numeric_limits<lsn_t>::max());

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    IndexInfo* index = post_catalog_->get_index("idx_accounts_id");
    ASSERT_NE(index, nullptr);

    std::vector<RID> winner_result;
    EXPECT_TRUE(index->index->get_value(44, &winner_result))
        << "the committed row's index entry must be reconstructed by redo_pass()";
    ASSERT_EQ(winner_result.size(), 1u);

    std::vector<RID> loser_result;
    EXPECT_FALSE(index->index->get_value(45, &loser_result))
        << "the uncommitted row's index entry must be redone then immediately undone again";

    TableInfo* table = post_catalog_->get_table("accounts");
    std::vector<Tuple> winner_row = post_engine_->execute("SELECT * FROM accounts WHERE id = 44;");
    ASSERT_EQ(winner_row.size(), 1u);
    EXPECT_EQ(winner_row[0].get_value(&table->schema, 1).get_integer(), 4400);

    std::vector<Tuple> loser_row = post_engine_->execute("SELECT * FROM accounts WHERE id = 45;");
    EXPECT_TRUE(loser_row.empty());
}

// ===========================================================================
// 23. A leaf split forced during original execution, entirely unflushed,
//     is correctly reconstructed by replaying every insert in order
// ===========================================================================

/**
 * @brief Creates an index with a small leaf_max_size/internal_max_size (3),
 *        then inserts+commits enough rows in sequence to force at least one
 *        leaf split - with the crash happening before ANY of the index's
 *        pages (including the pre-split state) are ever flushed. Confirms
 *        EVERY inserted key is still findable via the index after recovery -
 *        directly exercising the "replay in order reconstructs the same
 *        split" correctness argument documented in recovery_manager.hpp's
 *        "How index redo works without any B+Tree-level WAL logging"
 *        section, not just simple no-split inserts (already covered by
 *        test 19).
 */
TEST_F(RecoveryTest, ForcedLeafSplitEntirelyUnflushedIsReconstructedByRedo) {
    build_pre_crash_stack(/*pool_size=*/50);

    ASSERT_NE(pre_catalog_->create_index("idx_accounts_id", "accounts", "id",
                                          /*leaf_max_size=*/3, /*internal_max_size=*/3),
              nullptr);
    pre_bpm_->flush_all_pages();

    // leaf_max_size=3 mathematically guarantees at least one split well
    // before 10 sequential keys are inserted (mirrors catalog_test.cpp's
    // own "idx_deep" forced-split test convention).
    for (int i = 50; i < 60; ++i) {
        pre_engine_->execute("BEGIN;");
        pre_engine_->execute("INSERT INTO accounts (id, balance) VALUES (" + std::to_string(i) + ", 1);");
        pre_engine_->execute("COMMIT;");
    }
    // Flush only the WAL - every row's table page AND every index page the
    // splits touched (old root, new root, both halves of any split leaf)
    // stay purely in-memory, dirty, at the simulated crash point.
    pre_log_manager_->flush(std::numeric_limits<lsn_t>::max());

    simulate_crash();
    build_post_crash_stack_and_recover(/*pool_size=*/50);

    IndexInfo* index = post_catalog_->get_index("idx_accounts_id");
    ASSERT_NE(index, nullptr);
    for (int i = 50; i < 60; ++i) {
        std::vector<RID> result;
        EXPECT_TRUE(index->index->get_value(i, &result)) << "key " << i << " not found after recovery";
    }

    std::vector<Tuple> rows = post_engine_->execute("SELECT * FROM accounts WHERE id >= 50;");
    EXPECT_EQ(rows.size(), 10u);
}
}  // namespace
