/**
 * @file log_manager_and_transaction_test.cpp
 * @brief Unit tests for LogManager (WAL append/flush) and Transaction
 *        (per-transaction state, lock sets, write set bookkeeping).
 *
 * LogManager tests use a unique temp file per test (mirroring the
 * atomic-counter pattern from tests/storage/table_heap_test.cpp) since
 * LogManager owns a real file on disk independent of DiskManager.
 *
 * Transaction tests need no disk access at all - Transaction is a plain
 * in-memory bookkeeping object (see transaction.hpp's class docblock).
 */

#include "concurrency/log_manager.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

#include "catalog/catalog.hpp"
#include "common/types.hpp"
#include "concurrency/log_record.hpp"
#include "concurrency/transaction.hpp"
#include "storage/tuple.hpp"
#include "storage/value.hpp"

using namespace minidb;

// ===========================================================================
// LogManager
// ===========================================================================

namespace {

/// Monotonic counter so parallel test shards never collide on filenames.
std::atomic<int> g_log_counter{0};

/**
 * @brief Builds a unique temp file path for one LogManager test.
 *
 * Mirrors tests/storage/table_heap_test.cpp's pattern: a per-test-name,
 * per-counter filename under the system temp directory, so tests can run
 * in any order (or in parallel via CTest shards) without colliding.
 *
 * @param test_name The current test's name (from TestInfo::name()).
 * @return A path that does not yet exist (leftovers from a crashed
 *         previous run are removed before returning).
 */
std::filesystem::path make_unique_log_path(const std::string& test_name) {
    const int id = g_log_counter.fetch_add(1);
    const std::string fname =
        "minidb_log_manager_test_" + test_name + "_" + std::to_string(id) + ".wal";
    std::filesystem::path path = std::filesystem::temp_directory_path() / fname;

    // Remove any leftovers from a previous crashed run.
    std::filesystem::remove(path);
    return path;
}

}  // namespace

/**
 * @brief Test fixture for LogManager tests.
 *
 * SetUp() picks a unique path (but does not create the LogManager itself,
 * since one test - LogManagerCreatesFile - needs to observe the file not
 * existing before construction). TearDown() removes the temp file.
 */
class LogManagerTest : public ::testing::Test {
protected:
    void SetUp() override {
        const ::testing::TestInfo* info =
            ::testing::UnitTest::GetInstance()->current_test_info();
        log_path_ = make_unique_log_path(info->name());
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove(log_path_, ec);
    }

    std::filesystem::path log_path_;
};

/**
 * @brief append_log() assigns strictly increasing LSNs across successive calls.
 *
 * We don't hardcode the starting LSN value (next_lsn_ defaults to 0 in the
 * header, but we assert relative ordering rather than the exact value to
 * stay robust to that implementation detail).
 */
TEST_F(LogManagerTest, AppendLogReturnsIncreasingLsns) {
    LogManager lm(log_path_.string());

    LogRecord r1;
    r1.txn_id = 1;
    r1.type = LogRecordType::Begin;
    const lsn_t lsn1 = lm.append_log(r1);

    LogRecord r2;
    r2.txn_id = 1;
    r2.type = LogRecordType::Commit;
    const lsn_t lsn2 = lm.append_log(r2);

    LogRecord r3;
    r3.txn_id = 1;
    r3.type = LogRecordType::Insert;
    const lsn_t lsn3 = lm.append_log(r3);

    EXPECT_LT(lsn1, lsn2);
    EXPECT_LT(lsn2, lsn3);
}

/**
 * @brief append_log() succeeds for every LogRecordType value, returning valid LSNs.
 */
TEST_F(LogManagerTest, AppendLogAcceptsAllRecordTypes) {
    LogManager lm(log_path_.string());

    const LogRecordType types[] = {
        LogRecordType::Begin,  LogRecordType::Commit,   LogRecordType::Abort,
        LogRecordType::Insert, LogRecordType::Delete,   LogRecordType::Update,
        LogRecordType::Checkpoint,
    };

    lsn_t prev = INVALID_LSN;
    for (const auto type : types) {
        LogRecord rec;
        rec.txn_id = 42;
        rec.type = type;
        const lsn_t lsn = lm.append_log(rec);

        EXPECT_NE(lsn, INVALID_LSN);
        // Each append must move the LSN forward, regardless of type.
        EXPECT_GT(lsn, prev);
        prev = lsn;
    }
}

/**
 * @brief flush() on a freshly appended record neither crashes nor throws.
 */
TEST_F(LogManagerTest, FlushDoesNotThrow) {
    LogManager lm(log_path_.string());

    LogRecord rec;
    rec.txn_id = 7;
    rec.type = LogRecordType::Begin;
    const lsn_t lsn = lm.append_log(rec);

    EXPECT_NO_THROW(lm.flush(lsn));
}

/**
 * @brief After flush(), the on-disk log file has grown.
 *
 * Before any flush, the file should be empty (or near-empty) since
 * append_log() only buffers in memory. After flushing, the serialized
 * record's bytes must actually have reached disk.
 */
TEST_F(LogManagerTest, FlushGrowsFileSize) {
    LogManager lm(log_path_.string());

    const auto size_before_flush = std::filesystem::file_size(log_path_);
    EXPECT_EQ(size_before_flush, 0u);

    LogRecord rec;
    rec.txn_id = 3;
    rec.type = LogRecordType::Begin;
    const lsn_t lsn = lm.append_log(rec);
    lm.flush(lsn);

    const auto size_after_flush = std::filesystem::file_size(log_path_);
    EXPECT_GT(size_after_flush, size_before_flush);
}

/**
 * @brief Constructing a LogManager over a non-existent path creates the file.
 */
TEST_F(LogManagerTest, ConstructorCreatesFile) {
    EXPECT_FALSE(std::filesystem::exists(log_path_));

    LogManager lm(log_path_.string());

    EXPECT_TRUE(std::filesystem::exists(log_path_));
}

/**
 * @brief A partial flush() (up to an earlier LSN) persists less than a full flush.
 *
 * We append three records, flush only up to the first LSN, then flush up
 * to the last LSN. If the partial flush genuinely left the later records
 * unflushed, the file must grow further on the second (full) flush.
 */
TEST_F(LogManagerTest, PartialFlushThenFullFlushGrowsFurther) {
    LogManager lm(log_path_.string());

    LogRecord r1;
    r1.txn_id = 1;
    r1.type = LogRecordType::Begin;
    const lsn_t lsn1 = lm.append_log(r1);

    LogRecord r2;
    r2.txn_id = 1;
    r2.type = LogRecordType::Insert;
    lm.append_log(r2);

    LogRecord r3;
    r3.txn_id = 1;
    r3.type = LogRecordType::Commit;
    const lsn_t lsn3 = lm.append_log(r3);

    // Flush only the first record.
    lm.flush(lsn1);
    const auto size_after_partial = std::filesystem::file_size(log_path_);
    EXPECT_GT(size_after_partial, 0u);

    // Flush everything up to (and including) the last record.
    lm.flush(lsn3);
    const auto size_after_full = std::filesystem::file_size(log_path_);

    // The remaining two records must have added more bytes, proving the
    // partial flush genuinely left them unflushed.
    EXPECT_GT(size_after_full, size_after_partial);
}

/**
 * @brief A LogRecord with a populated rid round-trips through append_log()/flush().
 *
 * This only exercises the write path (no reader exists yet in this
 * module) - it confirms a non-default RID does not crash serialization.
 */
TEST_F(LogManagerTest, AppendLogWithRidSucceeds) {
    LogManager lm(log_path_.string());

    LogRecord rec;
    rec.txn_id = 5;
    rec.type = LogRecordType::Delete;
    rec.rid = RID{5, 2};

    const lsn_t lsn = lm.append_log(rec);
    EXPECT_NE(lsn, INVALID_LSN);
    EXPECT_NO_THROW(lm.flush(lsn));
}

/**
 * @brief A LogRecord with non-empty old_tuple/new_tuple is accepted without crashing.
 *
 * Exercises the length-prefixed tuple-bytes serialization path described
 * in log_manager.hpp's write_record_to_disk() docblock.
 */
TEST_F(LogManagerTest, AppendLogWithTuplesSucceeds) {
    LogManager lm(log_path_.string());

    // Minimal one-column INTEGER schema, just to build real Tuple objects.
    Schema schema(std::vector<Column>{Column("id", TypeId::INTEGER, false, false)});

    Tuple old_tuple(std::vector<Value>{Value(int32_t{1})}, &schema);
    Tuple new_tuple(std::vector<Value>{Value(int32_t{2})}, &schema);

    LogRecord rec;
    rec.txn_id = 9;
    rec.type = LogRecordType::Update;
    rec.rid = RID{1, 0};
    rec.old_tuple = old_tuple;
    rec.new_tuple = new_tuple;

    const lsn_t lsn = lm.append_log(rec);
    EXPECT_NE(lsn, INVALID_LSN);
    EXPECT_NO_THROW(lm.flush(lsn));

    // The tuple bytes must have actually been written to disk.
    EXPECT_GT(std::filesystem::file_size(log_path_), 0u);
}

/**
 * @brief Two LogManager instances over two different files assign LSNs independently.
 */
TEST_F(LogManagerTest, IndependentLogManagersDoNotShareLsns) {
    LogManager lm_a(log_path_.string());

    const std::filesystem::path other_path = make_unique_log_path("IndependentOther");
    LogManager lm_b(other_path.string());

    LogRecord rec_a;
    rec_a.txn_id = 1;
    rec_a.type = LogRecordType::Begin;
    const lsn_t lsn_a1 = lm_a.append_log(rec_a);
    const lsn_t lsn_a2 = lm_a.append_log(rec_a);

    // lm_b's first append must not be affected by lm_a's prior appends -
    // each LogManager owns its own next_lsn_ counter.
    LogRecord rec_b;
    rec_b.txn_id = 2;
    rec_b.type = LogRecordType::Begin;
    const lsn_t lsn_b1 = lm_b.append_log(rec_b);

    EXPECT_LT(lsn_a1, lsn_a2);
    EXPECT_EQ(lsn_b1, lsn_a1)
        << "Two independent LogManagers should both start numbering from "
           "the same initial LSN, since neither has observed the other's appends.";

    std::error_code ec;
    std::filesystem::remove(other_path, ec);
}

/**
 * @brief Destroying a LogManager after appending but not flushing does not crash.
 *
 * WHY this is expected/acceptable: there is no RecoveryManager yet to care
 * about buffered-but-unflushed records, so losing them on destruction is
 * fine for this module's current scope (see log_manager.hpp's "In-memory
 * buffer + flush model" docblock). This test only confirms the destructor
 * itself closes the file handle cleanly without crashing.
 */
TEST_F(LogManagerTest, DestructorWithUnflushedRecordsDoesNotCrash) {
    {
        LogManager lm(log_path_.string());

        LogRecord rec;
        rec.txn_id = 11;
        rec.type = LogRecordType::Begin;
        lm.append_log(rec);
        // Intentionally no flush() call before lm goes out of scope.
    }

    // Reaching this point without a crash/abort is the test's assertion.
    SUCCEED();
}

// ===========================================================================
// Transaction
// ===========================================================================

/**
 * @brief A freshly constructed Transaction starts in the Growing state.
 */
TEST(TransactionTest, NewTransactionStartsGrowing) {
    Transaction txn(1);
    EXPECT_EQ(txn.get_state(), TxnState::Growing);
}

/**
 * @brief set_state()/get_state() round-trip correctly for every TxnState value.
 */
TEST(TransactionTest, SetStateRoundTripsForAllStates) {
    Transaction txn(1);

    const TxnState states[] = {TxnState::Growing, TxnState::Shrinking,
                                TxnState::Committed, TxnState::Aborted};
    for (const auto state : states) {
        txn.set_state(state);
        EXPECT_EQ(txn.get_state(), state);
    }
}

/**
 * @brief get_txn_id() returns the id passed to the constructor.
 */
TEST(TransactionTest, GetTxnIdReturnsConstructorArgument) {
    Transaction txn(123);
    EXPECT_EQ(txn.get_txn_id(), 123);
}

/**
 * @brief add_write_record() followed by get_write_set() contains exactly that record.
 */
TEST(TransactionTest, AddWriteRecordStoresRecord) {
    Transaction txn(1);

    WriteRecord rec;
    rec.rid = RID{4, 1};
    rec.type = LogRecordType::Insert;
    rec.table_name = "users";

    txn.add_write_record(rec);

    const auto& write_set = txn.get_write_set();
    ASSERT_EQ(write_set.size(), 1u);
    EXPECT_EQ(write_set[0].rid, rec.rid);
    EXPECT_EQ(write_set[0].type, rec.type);
    EXPECT_EQ(write_set[0].table_name, rec.table_name);
}

/**
 * @brief Multiple add_write_record() calls preserve insertion order.
 */
TEST(TransactionTest, AddWriteRecordPreservesInsertionOrder) {
    Transaction txn(1);

    WriteRecord rec1;
    rec1.rid = RID{1, 0};
    rec1.type = LogRecordType::Insert;
    rec1.table_name = "a";

    WriteRecord rec2;
    rec2.rid = RID{2, 0};
    rec2.type = LogRecordType::Update;
    rec2.table_name = "b";

    WriteRecord rec3;
    rec3.rid = RID{3, 0};
    rec3.type = LogRecordType::Delete;
    rec3.table_name = "c";

    txn.add_write_record(rec1);
    txn.add_write_record(rec2);
    txn.add_write_record(rec3);

    const auto& write_set = txn.get_write_set();
    ASSERT_EQ(write_set.size(), 3u);
    EXPECT_EQ(write_set[0].table_name, "a");
    EXPECT_EQ(write_set[1].table_name, "b");
    EXPECT_EQ(write_set[2].table_name, "c");
}

/**
 * @brief add_shared_lock() followed by get_shared_locks() contains that rid.
 */
TEST(TransactionTest, AddSharedLockIsRecorded) {
    Transaction txn(1);
    const RID rid{1, 0};

    txn.add_shared_lock(rid);

    EXPECT_EQ(txn.get_shared_locks().count(rid), 1u);
}

/**
 * @brief add_exclusive_lock() followed by get_exclusive_locks() contains that rid.
 */
TEST(TransactionTest, AddExclusiveLockIsRecorded) {
    Transaction txn(1);
    const RID rid{2, 0};

    txn.add_exclusive_lock(rid);

    EXPECT_EQ(txn.get_exclusive_locks().count(rid), 1u);
}

/**
 * @brief remove_lock() removes the rid from the shared lock set.
 */
TEST(TransactionTest, RemoveLockClearsSharedLock) {
    Transaction txn(1);
    const RID rid{3, 0};

    txn.add_shared_lock(rid);
    ASSERT_EQ(txn.get_shared_locks().count(rid), 1u);

    txn.remove_lock(rid);

    EXPECT_EQ(txn.get_shared_locks().count(rid), 0u);
}

/**
 * @brief remove_lock() removes the rid from the exclusive lock set.
 */
TEST(TransactionTest, RemoveLockClearsExclusiveLock) {
    Transaction txn(1);
    const RID rid{4, 0};

    txn.add_exclusive_lock(rid);
    ASSERT_EQ(txn.get_exclusive_locks().count(rid), 1u);

    txn.remove_lock(rid);

    EXPECT_EQ(txn.get_exclusive_locks().count(rid), 0u);
}

/**
 * @brief remove_lock() on a rid present in both sets clears both simultaneously.
 *
 * Although a real transaction would not normally hold both a shared and an
 * exclusive lock on the same rid at once, remove_lock()'s contract (per
 * transaction.hpp) is to remove the rid from BOTH sets unconditionally -
 * this test exercises that contract directly.
 */
TEST(TransactionTest, RemoveLockClearsBothSetsAtOnce) {
    Transaction txn(1);
    const RID rid{5, 0};

    txn.add_shared_lock(rid);
    txn.add_exclusive_lock(rid);
    ASSERT_EQ(txn.get_shared_locks().count(rid), 1u);
    ASSERT_EQ(txn.get_exclusive_locks().count(rid), 1u);

    txn.remove_lock(rid);

    EXPECT_EQ(txn.get_shared_locks().count(rid), 0u);
    EXPECT_EQ(txn.get_exclusive_locks().count(rid), 0u);
}
