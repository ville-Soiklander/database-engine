/**
 * @file lock_manager_and_transaction_manager_test.cpp
 * @brief Unit tests for LockManager (row-level shared/exclusive locking
 *        under strict 2PL) and TransactionManager (begin/commit/abort
 *        lifecycle, including lock release at commit/abort time).
 *
 * LockManager's non-blocking paths (no contention, idempotent re-entry,
 * upgrade-in-place, shared-shared compatibility, unlock bookkeeping) are
 * exercised single-threaded on the main test thread - none of these calls
 * can ever block, so there is no risk of hanging the suite.
 *
 * LockManager's blocking paths (a request that genuinely must wait for a
 * conflicting lock to be released) are exercised with the contending
 * request running on a background thread via std::async, combined with
 * std::future::wait_for() and a hard timeout. This lets each test assert
 * both "the request has NOT completed yet" (a bounded wait_for() that
 * times out) and "the request DOES complete soon after the blocker
 * releases" (a bounded wait_for() that becomes ready) - never an
 * unbounded join() that could freeze the whole test binary if the
 * implementation regresses and a thread blocks forever.
 *
 * TransactionManager tests follow the same temp-log-file fixture pattern
 * as tests/concurrency/log_manager_and_transaction_test.cpp, since a
 * TransactionManager needs a real LogManager (backed by a real file) to
 * construct.
 */

#include "concurrency/lock_manager.hpp"
#include "concurrency/transaction_manager.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <string>
#include <thread>

#include "common/types.hpp"
#include "concurrency/log_manager.hpp"
#include "concurrency/transaction.hpp"

using namespace minidb;
using namespace std::chrono_literals;

namespace {

/// Monotonic counter so parallel test shards never collide on log filenames.
std::atomic<int> g_counter{0};

}  // namespace

/**
 * @brief Shared fixture for both LockManager and TransactionManager tests.
 *
 * SetUp() builds a unique temp WAL file (mirroring the atomic-counter
 * pattern used elsewhere in tests/storage and tests/concurrency), then
 * constructs a LogManager over it, a plain LockManager member, and a
 * TransactionManager wired to both. TearDown() removes the temp file.
 */
class LockAndTxnManagerTest : public ::testing::Test {
protected:
    void SetUp() override {
        const int id = g_counter.fetch_add(1);
        const ::testing::TestInfo* info =
            ::testing::UnitTest::GetInstance()->current_test_info();

        const std::string fname = std::string("minidb_lock_txn_mgr_test_") +
                                   info->name() + "_" + std::to_string(id) + ".wal";
        log_path_ = std::filesystem::temp_directory_path() / fname;

        // Remove any leftovers from a previous crashed run.
        std::filesystem::remove(log_path_);

        log_manager_ = std::make_unique<LogManager>(log_path_.string());
        txn_manager_ = std::make_unique<TransactionManager>(log_manager_.get(), &lock_manager_);
    }

    void TearDown() override {
        // Destroy the TransactionManager/LogManager before removing the
        // file, so the file handle is closed first.
        txn_manager_.reset();
        log_manager_.reset();
        std::error_code ec;
        std::filesystem::remove(log_path_, ec);
    }

    std::filesystem::path log_path_;
    std::unique_ptr<LogManager> log_manager_;
    LockManager lock_manager_;
    std::unique_ptr<TransactionManager> txn_manager_;
};

// ===========================================================================
// LockManager - non-blocking paths
// ===========================================================================

/**
 * @brief A fresh lock_shared() call succeeds and is recorded on the transaction.
 */
TEST_F(LockAndTxnManagerTest, LockSharedSucceedsAndRecordsRid) {
    Transaction txn(1);
    const RID rid{1, 0};

    EXPECT_TRUE(lock_manager_.lock_shared(&txn, rid));
    EXPECT_EQ(txn.get_shared_locks().count(rid), 1u);
}

/**
 * @brief A fresh lock_exclusive() call succeeds and is recorded on the transaction.
 */
TEST_F(LockAndTxnManagerTest, LockExclusiveSucceedsAndRecordsRid) {
    Transaction txn(1);
    const RID rid{2, 0};

    EXPECT_TRUE(lock_manager_.lock_exclusive(&txn, rid));
    EXPECT_EQ(txn.get_exclusive_locks().count(rid), 1u);
}

/**
 * @brief Calling lock_shared() twice for the same (txn, rid) is idempotent.
 *
 * Per lock_manager.hpp's docblock, a transaction that already holds a
 * shared (or exclusive) lock on rid gets an immediate true return with no
 * further bookkeeping - this must not double-insert into the shared lock
 * set (which is a std::unordered_set anyway, so a double-insert would be
 * harmless for the set itself) and, more importantly, must not block.
 */
TEST_F(LockAndTxnManagerTest, LockSharedTwiceBySameTxnIsIdempotent) {
    Transaction txn(1);
    const RID rid{3, 0};

    EXPECT_TRUE(lock_manager_.lock_shared(&txn, rid));
    EXPECT_TRUE(lock_manager_.lock_shared(&txn, rid));

    EXPECT_EQ(txn.get_shared_locks().count(rid), 1u);
    EXPECT_EQ(txn.get_shared_locks().size(), 1u);
}

/**
 * @brief A transaction holding a shared lock can upgrade to exclusive in-place.
 *
 * Since no other transaction is involved, lock_exclusive()'s wait
 * predicate excludes the calling transaction's own granted request (see
 * the WHY comment in lock_manager.cpp), so this must return immediately
 * rather than blocking on itself. After the upgrade, the rid must have
 * moved entirely from the shared set to the exclusive set - never present
 * in both at once.
 */
TEST_F(LockAndTxnManagerTest, UpgradeFromSharedToExclusiveDoesNotBlock) {
    Transaction txn(1);
    const RID rid{4, 0};

    ASSERT_TRUE(lock_manager_.lock_shared(&txn, rid));
    ASSERT_EQ(txn.get_shared_locks().count(rid), 1u);

    EXPECT_TRUE(lock_manager_.lock_exclusive(&txn, rid));

    EXPECT_EQ(txn.get_exclusive_locks().count(rid), 1u);
    EXPECT_EQ(txn.get_shared_locks().count(rid), 0u);
}

/**
 * @brief Two different transactions may both hold a shared lock on the same rid.
 *
 * Per the compatibility table, Shared+Shared is the one case where two
 * different transactions can simultaneously hold a lock on the same row.
 * Both calls happen sequentially on the main thread - since shared/shared
 * never conflicts, txn_b's request is guaranteed to be granted immediately
 * without ever needing a background thread.
 */
TEST_F(LockAndTxnManagerTest, TwoTransactionsCanShareSameRid) {
    Transaction txn_a(1);
    Transaction txn_b(2);
    const RID rid{5, 0};

    EXPECT_TRUE(lock_manager_.lock_shared(&txn_a, rid));
    EXPECT_TRUE(lock_manager_.lock_shared(&txn_b, rid));

    EXPECT_EQ(txn_a.get_shared_locks().count(rid), 1u);
    EXPECT_EQ(txn_b.get_shared_locks().count(rid), 1u);
}

/**
 * @brief unlock() releases a held lock once, and returns false on a second call.
 *
 * The first unlock() genuinely removes the (txn, rid) entry, so a second
 * call finds nothing left to release for that pair.
 */
TEST_F(LockAndTxnManagerTest, UnlockReleasesOnceThenReturnsFalse) {
    Transaction txn(1);
    const RID rid{6, 0};

    ASSERT_TRUE(lock_manager_.lock_exclusive(&txn, rid));

    EXPECT_TRUE(lock_manager_.unlock(&txn, rid));
    EXPECT_EQ(txn.get_exclusive_locks().count(rid), 0u);

    EXPECT_FALSE(lock_manager_.unlock(&txn, rid));
}

/**
 * @brief unlock() for a rid the transaction never locked returns false, not a crash.
 */
TEST_F(LockAndTxnManagerTest, UnlockOnNeverLockedRidReturnsFalse) {
    Transaction txn(1);
    const RID rid{7, 0};

    EXPECT_FALSE(lock_manager_.unlock(&txn, rid));
}

/**
 * @brief After one txn releases its exclusive lock, a different txn can lock the same rid.
 *
 * Purely sequential: txn_a's unlock() happens-before txn_b's lock request,
 * so txn_b's call is guaranteed grantable immediately and must not block -
 * no background thread needed here.
 */
TEST_F(LockAndTxnManagerTest, LockIsAvailableAfterPriorHolderUnlocks) {
    Transaction txn_a(1);
    Transaction txn_b(2);
    const RID rid{8, 0};

    ASSERT_TRUE(lock_manager_.lock_exclusive(&txn_a, rid));
    ASSERT_TRUE(lock_manager_.unlock(&txn_a, rid));

    EXPECT_TRUE(lock_manager_.lock_shared(&txn_b, rid));
    EXPECT_EQ(txn_b.get_shared_locks().count(rid), 1u);
}

/**
 * @brief Same as above, but the second transaction requests exclusive instead of shared.
 */
TEST_F(LockAndTxnManagerTest, ExclusiveLockIsAvailableAfterPriorHolderUnlocks) {
    Transaction txn_a(1);
    Transaction txn_b(2);
    const RID rid{9, 0};

    ASSERT_TRUE(lock_manager_.lock_exclusive(&txn_a, rid));
    ASSERT_TRUE(lock_manager_.unlock(&txn_a, rid));

    EXPECT_TRUE(lock_manager_.lock_exclusive(&txn_b, rid));
    EXPECT_EQ(txn_b.get_exclusive_locks().count(rid), 1u);
}

// ===========================================================================
// LockManager - blocking paths
// ===========================================================================

/**
 * @brief Transaction B's lock_shared() blocks while A holds an exclusive lock, then unblocks.
 *
 * This is the single most important test in this file: it proves
 * lock_exclusive()'s grant genuinely excludes other waiters until
 * unlock() is called, and that unlock()'s cv_.notify_all() genuinely
 * wakes a blocked waiter back up.
 *
 * Sequencing: A takes the exclusive lock on the main thread first (so it
 * is guaranteed to be granted before B's request is ever issued). B's
 * request is then launched via std::async so it runs on its own thread;
 * we use future::wait_for() with a short timeout to assert it has NOT
 * completed yet (the timeout must fire, not the future), while A still
 * holds the lock. Only then does the main thread call unlock() for A, and
 * we use a second, longer wait_for() to assert B's future does become
 * ready promptly - if the implementation never grants the lock or never
 * notifies, this second wait_for() also times out, failing the test
 * quickly rather than hanging forever.
 */
TEST_F(LockAndTxnManagerTest, SharedBlocksOnExclusiveThenUnblocksAfterUnlock) {
    Transaction txn_a(1);
    Transaction txn_b(2);
    const RID rid{10, 0};

    ASSERT_TRUE(lock_manager_.lock_exclusive(&txn_a, rid));

    std::future<bool> b_future = std::async(std::launch::async, [&]() {
        return lock_manager_.lock_shared(&txn_b, rid);
    });

    // B's request conflicts with A's still-held exclusive lock, so it
    // must still be blocked a short while later.
    EXPECT_EQ(b_future.wait_for(50ms), std::future_status::timeout)
        << "B's lock_shared() should still be blocked while A holds the exclusive lock.";

    ASSERT_TRUE(lock_manager_.unlock(&txn_a, rid));

    // Releasing A's lock must notify B's waiting thread, letting its
    // request be granted promptly.
    ASSERT_EQ(b_future.wait_for(2s), std::future_status::ready)
        << "B's lock_shared() should complete shortly after A releases the exclusive lock.";
    EXPECT_TRUE(b_future.get());
    EXPECT_EQ(txn_b.get_shared_locks().count(rid), 1u);
}

/**
 * @brief Transaction B's lock_exclusive() blocks while A holds a shared lock, then unblocks.
 *
 * Mirrors the previous test but with the roles of mode swapped: per the
 * compatibility table, Exclusive is blocked by an existing Shared holder
 * too (not just by another Exclusive holder), so this exercises a
 * different cell of the table.
 */
TEST_F(LockAndTxnManagerTest, ExclusiveBlocksOnSharedThenUnblocksAfterUnlock) {
    Transaction txn_a(1);
    Transaction txn_b(2);
    const RID rid{11, 0};

    ASSERT_TRUE(lock_manager_.lock_shared(&txn_a, rid));

    std::future<bool> b_future = std::async(std::launch::async, [&]() {
        return lock_manager_.lock_exclusive(&txn_b, rid);
    });

    EXPECT_EQ(b_future.wait_for(50ms), std::future_status::timeout)
        << "B's lock_exclusive() should still be blocked while A holds the shared lock.";

    ASSERT_TRUE(lock_manager_.unlock(&txn_a, rid));

    ASSERT_EQ(b_future.wait_for(2s), std::future_status::ready)
        << "B's lock_exclusive() should complete shortly after A releases the shared lock.";
    EXPECT_TRUE(b_future.get());
    EXPECT_EQ(txn_b.get_exclusive_locks().count(rid), 1u);
}

/**
 * @brief Two transactions both requesting EXCLUSIVE locks: the second blocks until the first releases.
 *
 * Exercises the Exclusive-vs-Exclusive cell of the compatibility table,
 * which is the classic single-writer-at-a-time case.
 */
TEST_F(LockAndTxnManagerTest, SecondExclusiveRequestBlocksUntilFirstUnlocks) {
    Transaction txn_a(1);
    Transaction txn_b(2);
    const RID rid{12, 0};

    ASSERT_TRUE(lock_manager_.lock_exclusive(&txn_a, rid));

    std::future<bool> b_future = std::async(std::launch::async, [&]() {
        return lock_manager_.lock_exclusive(&txn_b, rid);
    });

    EXPECT_EQ(b_future.wait_for(50ms), std::future_status::timeout)
        << "B's lock_exclusive() should still be blocked while A holds its own exclusive lock.";

    ASSERT_TRUE(lock_manager_.unlock(&txn_a, rid));

    ASSERT_EQ(b_future.wait_for(2s), std::future_status::ready)
        << "B's lock_exclusive() should complete shortly after A releases its exclusive lock.";
    EXPECT_TRUE(b_future.get());
    EXPECT_EQ(txn_b.get_exclusive_locks().count(rid), 1u);
    // A's lock must be fully gone - it should not still appear granted.
    EXPECT_EQ(txn_a.get_exclusive_locks().count(rid), 0u);
}

// ===========================================================================
// TransactionManager
// ===========================================================================

/**
 * @brief begin() returns a non-null Transaction* in the Growing state.
 */
TEST_F(LockAndTxnManagerTest, BeginReturnsNonNullGrowingTransaction) {
    Transaction* txn = txn_manager_->begin();

    ASSERT_NE(txn, nullptr);
    EXPECT_EQ(txn->get_state(), TxnState::Growing);
}

/**
 * @brief Two consecutive begin() calls return transactions with different ids.
 */
TEST_F(LockAndTxnManagerTest, BeginAssignsDistinctTxnIds) {
    Transaction* txn_a = txn_manager_->begin();
    Transaction* txn_b = txn_manager_->begin();

    ASSERT_NE(txn_a, nullptr);
    ASSERT_NE(txn_b, nullptr);
    EXPECT_NE(txn_a->get_txn_id(), txn_b->get_txn_id());
}

/**
 * @brief commit() sets the transaction's state to Committed.
 */
TEST_F(LockAndTxnManagerTest, CommitSetsCommittedState) {
    Transaction* txn = txn_manager_->begin();

    txn_manager_->commit(txn);

    EXPECT_EQ(txn->get_state(), TxnState::Committed);
}

/**
 * @brief abort() sets the transaction's state to Aborted.
 */
TEST_F(LockAndTxnManagerTest, AbortSetsAbortedState) {
    Transaction* txn = txn_manager_->begin();

    txn_manager_->abort(txn);

    EXPECT_EQ(txn->get_state(), TxnState::Aborted);
}

/**
 * @brief commit() releases every lock the transaction held.
 *
 * We acquire an exclusive lock for txn before committing, then confirm a
 * different transaction can immediately acquire a (shared) lock on the
 * same rid afterward. This call happens on the main thread with no
 * background thread involved - if commit() had failed to release the
 * lock, lock_shared() below would block forever and the test would hang
 * rather than fail cleanly, so this also implicitly relies on commit()
 * being correct; that risk is exactly why the dedicated blocking tests
 * above exist to pin down LockManager's blocking behavior in isolation
 * first.
 */
TEST_F(LockAndTxnManagerTest, CommitReleasesHeldLocks) {
    Transaction* txn = txn_manager_->begin();
    Transaction other_txn(999);
    const RID rid{20, 0};

    ASSERT_TRUE(lock_manager_.lock_exclusive(txn, rid));

    txn_manager_->commit(txn);

    // If commit() did not release the lock, this would block forever.
    EXPECT_TRUE(lock_manager_.lock_shared(&other_txn, rid));
    EXPECT_EQ(other_txn.get_shared_locks().count(rid), 1u);
}

/**
 * @brief abort() releases every lock the transaction held.
 *
 * Same verification pattern as CommitReleasesHeldLocks, but for abort().
 */
TEST_F(LockAndTxnManagerTest, AbortReleasesHeldLocks) {
    Transaction* txn = txn_manager_->begin();
    Transaction other_txn(999);
    const RID rid{21, 0};

    ASSERT_TRUE(lock_manager_.lock_exclusive(txn, rid));

    txn_manager_->abort(txn);

    // If abort() did not release the lock, this would block forever.
    EXPECT_TRUE(lock_manager_.lock_exclusive(&other_txn, rid));
    EXPECT_EQ(other_txn.get_exclusive_locks().count(rid), 1u);
}

/**
 * @brief commit() does not throw/crash for a transaction holding zero locks.
 *
 * Exercises the empty-lock-set edge case of the copy-then-iterate release
 * pattern in TransactionManager::commit() - an empty snapshot vector must
 * simply produce a no-op loop, not a crash.
 */
TEST_F(LockAndTxnManagerTest, CommitWithNoLocksHeldDoesNotThrow) {
    Transaction* txn = txn_manager_->begin();

    EXPECT_NO_THROW(txn_manager_->commit(txn));
    EXPECT_EQ(txn->get_state(), TxnState::Committed);
}

/**
 * @brief abort() does not throw/crash for a transaction holding zero locks.
 */
TEST_F(LockAndTxnManagerTest, AbortWithNoLocksHeldDoesNotThrow) {
    Transaction* txn = txn_manager_->begin();

    EXPECT_NO_THROW(txn_manager_->abort(txn));
    EXPECT_EQ(txn->get_state(), TxnState::Aborted);
}

/**
 * @brief Committing a transaction holding both a shared and an exclusive lock releases both.
 *
 * txn holds a shared lock on rid_shared and an exclusive lock on a
 * DIFFERENT rid_exclusive at the same time. commit() must release both
 * sets (shared_locks_ and exclusive_locks_ are released in two separate
 * loops in the implementation) - we confirm both rids are free afterward
 * by having two other transactions lock them immediately.
 */
TEST_F(LockAndTxnManagerTest, CommitReleasesBothSharedAndExclusiveLocks) {
    Transaction* txn = txn_manager_->begin();
    Transaction other_shared(901);
    Transaction other_exclusive(902);
    const RID rid_shared{22, 0};
    const RID rid_exclusive{23, 0};

    ASSERT_TRUE(lock_manager_.lock_shared(txn, rid_shared));
    ASSERT_TRUE(lock_manager_.lock_exclusive(txn, rid_exclusive));

    txn_manager_->commit(txn);

    // Both rids must be free now - neither call below should block.
    EXPECT_TRUE(lock_manager_.lock_exclusive(&other_shared, rid_shared));
    EXPECT_TRUE(lock_manager_.lock_shared(&other_exclusive, rid_exclusive));
}

/**
 * @brief Aborting a transaction holding both a shared and an exclusive lock releases both.
 *
 * Same scenario as CommitReleasesBothSharedAndExclusiveLocks, but via
 * abort() instead of commit(), since abort() has its own separate
 * (duplicated) release loops in the implementation that must both behave
 * correctly too.
 */
TEST_F(LockAndTxnManagerTest, AbortReleasesBothSharedAndExclusiveLocks) {
    Transaction* txn = txn_manager_->begin();
    Transaction other_shared(903);
    Transaction other_exclusive(904);
    const RID rid_shared{24, 0};
    const RID rid_exclusive{25, 0};

    ASSERT_TRUE(lock_manager_.lock_shared(txn, rid_shared));
    ASSERT_TRUE(lock_manager_.lock_exclusive(txn, rid_exclusive));

    txn_manager_->abort(txn);

    // Both rids must be free now - neither call below should block.
    EXPECT_TRUE(lock_manager_.lock_exclusive(&other_shared, rid_shared));
    EXPECT_TRUE(lock_manager_.lock_shared(&other_exclusive, rid_exclusive));
}
