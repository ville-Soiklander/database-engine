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
#include <cstring>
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
// LogManager::read_all_records()
// ===========================================================================

/**
 * @brief read_all_records() on a freshly constructed (empty) log file
 *        returns an empty vector.
 *
 * No append_log()/flush() calls have happened yet, so there is nothing on
 * disk to read back.
 */
TEST_F(LogManagerTest, ReadAllRecordsOnEmptyLogReturnsEmptyVector) {
    LogManager lm(log_path_.string());

    std::vector<LogRecord> records = lm.read_all_records();
    EXPECT_TRUE(records.empty());
}

/**
 * @brief append_log()/flush() still durably write to disk after an earlier
 *        read_all_records() call on the same LogManager instance.
 *
 * Regression test for a real bug: read_all_records()'s loop always exits by
 * reading past the end of the file, which leaves eofbit/failbit set on the
 * underlying std::fstream. A stream with failbit set silently no-ops every
 * later operation - including the seekp()/write() calls write_record_to_disk()
 * performs - until explicitly cleared. Before the fix, calling
 * read_all_records() even once (e.g. RecoveryManager::analysis_pass(), which
 * runs at startup before any new statement is logged) permanently broke
 * every later append_log()/flush() on that same LogManager for the rest of
 * the process - records still got buffered and "flushed" without any
 * exception, but the bytes never reached disk. This was invisible to every
 * other test in this file (none of them write through the SAME instance
 * after reading), and only surfaced via a real REPL session bridging a
 * restart (RecoveryManager calls read_all_records() once at construction,
 * then the long-lived REPL keeps using the same LogManager for the rest of
 * the session).
 */
TEST_F(LogManagerTest, AppendAndFlushStillWorkAfterAnEarlierReadAllRecordsCall) {
    LogManager lm(log_path_.string());

    // Read first, on an empty log - this is exactly what reaches EOF and
    // (before the fix) left the stream permanently broken for writes.
    EXPECT_TRUE(lm.read_all_records().empty());

    LogRecord record;
    record.type = LogRecordType::Begin;
    record.txn_id = 7;
    lsn_t lsn = lm.append_log(record);
    lm.flush(lsn);

    const auto size_after_write = std::filesystem::file_size(log_path_);
    EXPECT_GT(size_after_write, 0u) << "flush() after an earlier read_all_records() call must still "
                                        "persist real bytes to disk, not silently no-op";

    // Confirm the record is genuinely durable (not just "file grew" for some
    // unrelated reason) by reading it back through a SEPARATE LogManager
    // instance pointed at the same file.
    LogManager reopened(log_path_.string());
    std::vector<LogRecord> records = reopened.read_all_records();
    ASSERT_EQ(records.size(), 1u);
    EXPECT_EQ(records[0].txn_id, 7);
    EXPECT_EQ(records[0].type, LogRecordType::Begin);
}

/**
 * @brief A second read_all_records() call, interleaved with writes, also
 *        does not break subsequent writes.
 *
 * Same regression as above, but exercises read -> write -> read -> write in
 * sequence on one instance, confirming the fix (clear() at the end of
 * read_all_records()) holds across repeated read/write interleaving, not
 * just a single read followed by writes.
 */
TEST_F(LogManagerTest, RepeatedReadAllRecordsInterleavedWithWritesAllPersist) {
    LogManager lm(log_path_.string());

    EXPECT_TRUE(lm.read_all_records().empty());

    LogRecord first;
    first.type = LogRecordType::Begin;
    first.txn_id = 1;
    lm.flush(lm.append_log(first));

    ASSERT_EQ(lm.read_all_records().size(), 1u);

    LogRecord second;
    second.type = LogRecordType::Commit;
    second.txn_id = 1;
    lm.flush(lm.append_log(second));

    std::vector<LogRecord> records = lm.read_all_records();
    ASSERT_EQ(records.size(), 2u);
    EXPECT_EQ(records[0].type, LogRecordType::Begin);
    EXPECT_EQ(records[1].type, LogRecordType::Commit);
}

/**
 * @brief read_all_records() round-trips every field of several different
 *        LogRecordType records exactly, after flush() forces them to disk.
 *
 * Builds one record per LogRecordType that carries meaningful rid/table_name/
 * tuple data (Begin, Commit, Insert, Delete, Update), each with distinct
 * lsn/txn_id/rid/table_name content, flushes them all, then re-reads and
 * checks every field - including old_tuple/new_tuple content, verified both
 * by raw byte comparison (get_length()/get_data()) and by re-extracting
 * column Values with the same Schema used to build them.
 */
TEST_F(LogManagerTest, ReadAllRecordsRoundTripsEveryFieldForMixedRecordTypes) {
    LogManager lm(log_path_.string());

    // Two-column schema (INTEGER, VARCHAR) so old_tuple/new_tuple exercise
    // both a fixed-size and a variable-content column.
    Schema schema(std::vector<Column>{
        Column("id", TypeId::INTEGER, /*nullable=*/false, /*primary_key=*/true),
        Column("name", /*length=*/16, /*nullable=*/true, /*primary_key=*/false),
    });

    LogRecord begin_rec;
    begin_rec.txn_id = 100;
    begin_rec.type = LogRecordType::Begin;
    begin_rec.prev_lsn = INVALID_LSN;
    const lsn_t begin_lsn = lm.append_log(begin_rec);

    Tuple insert_new(std::vector<Value>{Value(int32_t{1}), Value(std::string("alice"))}, &schema);
    LogRecord insert_rec;
    insert_rec.txn_id = 100;
    insert_rec.type = LogRecordType::Insert;
    insert_rec.prev_lsn = begin_lsn;
    insert_rec.rid = RID{7, 3};
    insert_rec.table_name = "accounts";
    insert_rec.new_tuple = insert_new;
    const lsn_t insert_lsn = lm.append_log(insert_rec);

    Tuple delete_old(std::vector<Value>{Value(int32_t{2}), Value(std::string("bob"))}, &schema);
    LogRecord delete_rec;
    delete_rec.txn_id = 100;
    delete_rec.type = LogRecordType::Delete;
    delete_rec.prev_lsn = insert_lsn;
    delete_rec.rid = RID{8, 4};
    delete_rec.table_name = "users";
    delete_rec.old_tuple = delete_old;
    const lsn_t delete_lsn = lm.append_log(delete_rec);

    Tuple update_old(std::vector<Value>{Value(int32_t{3}), Value(std::string("carl"))}, &schema);
    Tuple update_new(std::vector<Value>{Value(int32_t{3}), Value(std::string("carla"))}, &schema);
    LogRecord update_rec;
    update_rec.txn_id = 100;
    update_rec.type = LogRecordType::Update;
    update_rec.prev_lsn = delete_lsn;
    update_rec.rid = RID{9, 5};
    update_rec.table_name = "profiles";
    update_rec.old_tuple = update_old;
    update_rec.new_tuple = update_new;
    const lsn_t update_lsn = lm.append_log(update_rec);

    LogRecord commit_rec;
    commit_rec.txn_id = 100;
    commit_rec.type = LogRecordType::Commit;
    commit_rec.prev_lsn = update_lsn;
    const lsn_t commit_lsn = lm.append_log(commit_rec);

    lm.flush(commit_lsn);

    std::vector<LogRecord> records = lm.read_all_records();
    ASSERT_EQ(records.size(), 5u);

    // --- Begin ---
    EXPECT_EQ(records[0].lsn, begin_lsn);
    EXPECT_EQ(records[0].txn_id, 100);
    EXPECT_EQ(records[0].type, LogRecordType::Begin);
    EXPECT_EQ(records[0].prev_lsn, INVALID_LSN);
    EXPECT_EQ(records[0].rid.page_id, RID{}.page_id);
    EXPECT_TRUE(records[0].table_name.empty());

    // --- Insert ---
    const LogRecord& r_insert = records[1];
    EXPECT_EQ(r_insert.lsn, insert_lsn);
    EXPECT_EQ(r_insert.txn_id, 100);
    EXPECT_EQ(r_insert.type, LogRecordType::Insert);
    EXPECT_EQ(r_insert.prev_lsn, begin_lsn);
    EXPECT_EQ(r_insert.rid.page_id, 7);
    EXPECT_EQ(r_insert.rid.slot_num, 3u);
    EXPECT_EQ(r_insert.table_name, "accounts");
    ASSERT_EQ(r_insert.new_tuple.get_length(), insert_new.get_length());
    EXPECT_EQ(std::memcmp(r_insert.new_tuple.get_data(), insert_new.get_data(), insert_new.get_length()), 0);
    EXPECT_EQ(r_insert.new_tuple.get_value(&schema, 0).get_integer(), 1);
    EXPECT_EQ(r_insert.new_tuple.get_value(&schema, 1).get_varchar(), "alice");

    // --- Delete ---
    const LogRecord& r_delete = records[2];
    EXPECT_EQ(r_delete.lsn, delete_lsn);
    EXPECT_EQ(r_delete.type, LogRecordType::Delete);
    EXPECT_EQ(r_delete.prev_lsn, insert_lsn);
    EXPECT_EQ(r_delete.rid.page_id, 8);
    EXPECT_EQ(r_delete.rid.slot_num, 4u);
    EXPECT_EQ(r_delete.table_name, "users");
    ASSERT_EQ(r_delete.old_tuple.get_length(), delete_old.get_length());
    EXPECT_EQ(std::memcmp(r_delete.old_tuple.get_data(), delete_old.get_data(), delete_old.get_length()), 0);
    EXPECT_EQ(r_delete.old_tuple.get_value(&schema, 0).get_integer(), 2);
    EXPECT_EQ(r_delete.old_tuple.get_value(&schema, 1).get_varchar(), "bob");

    // --- Update ---
    const LogRecord& r_update = records[3];
    EXPECT_EQ(r_update.lsn, update_lsn);
    EXPECT_EQ(r_update.type, LogRecordType::Update);
    EXPECT_EQ(r_update.prev_lsn, delete_lsn);
    EXPECT_EQ(r_update.rid.page_id, 9);
    EXPECT_EQ(r_update.rid.slot_num, 5u);
    EXPECT_EQ(r_update.table_name, "profiles");
    ASSERT_EQ(r_update.old_tuple.get_length(), update_old.get_length());
    EXPECT_EQ(std::memcmp(r_update.old_tuple.get_data(), update_old.get_data(), update_old.get_length()), 0);
    ASSERT_EQ(r_update.new_tuple.get_length(), update_new.get_length());
    EXPECT_EQ(std::memcmp(r_update.new_tuple.get_data(), update_new.get_data(), update_new.get_length()), 0);
    EXPECT_EQ(r_update.old_tuple.get_value(&schema, 1).get_varchar(), "carl");
    EXPECT_EQ(r_update.new_tuple.get_value(&schema, 1).get_varchar(), "carla");

    // --- Commit ---
    const LogRecord& r_commit = records[4];
    EXPECT_EQ(r_commit.lsn, commit_lsn);
    EXPECT_EQ(r_commit.type, LogRecordType::Commit);
    EXPECT_EQ(r_commit.prev_lsn, update_lsn);
    EXPECT_TRUE(r_commit.table_name.empty());
}

/**
 * @brief read_all_records() does not include records still sitting in
 *        log_buffer_ that were never flushed.
 *
 * Flushes one record first (so the file is non-empty), then appends several
 * more WITHOUT flushing them - read_all_records() must report only the
 * already-flushed record, proving it reads exclusively from disk, not from
 * the in-memory buffer.
 */
TEST_F(LogManagerTest, ReadAllRecordsExcludesUnflushedBufferedRecords) {
    LogManager lm(log_path_.string());

    LogRecord flushed_rec;
    flushed_rec.txn_id = 1;
    flushed_rec.type = LogRecordType::Begin;
    const lsn_t flushed_lsn = lm.append_log(flushed_rec);
    lm.flush(flushed_lsn);

    // These three are appended but never flushed.
    for (int i = 0; i < 3; ++i) {
        LogRecord unflushed_rec;
        unflushed_rec.txn_id = 1;
        unflushed_rec.type = LogRecordType::Insert;
        unflushed_rec.rid = RID{i, 0};
        lm.append_log(unflushed_rec);
    }

    std::vector<LogRecord> records = lm.read_all_records();
    ASSERT_EQ(records.size(), 1u);
    EXPECT_EQ(records[0].lsn, flushed_lsn);
    EXPECT_EQ(records[0].type, LogRecordType::Begin);
}

/**
 * @brief A record with an empty table_name (e.g. Begin/Commit/Abort) does not
 *        corrupt the read of the NEXT record after it.
 *
 * Writes Begin (empty table_name) immediately followed by an Insert (
 * non-empty table_name) and flushes both, then confirms read_all_records()
 * recovers both correctly - in particular that the Insert's table_name and
 * rid were not shifted by an off-by-one in the zero-length-prefix path.
 */
TEST_F(LogManagerTest, RecordWithEmptyTableNameDoesNotCorruptNextRecord) {
    LogManager lm(log_path_.string());

    LogRecord begin_rec;
    begin_rec.txn_id = 1;
    begin_rec.type = LogRecordType::Begin;
    const lsn_t begin_lsn = lm.append_log(begin_rec);

    LogRecord insert_rec;
    insert_rec.txn_id = 1;
    insert_rec.type = LogRecordType::Insert;
    insert_rec.rid = RID{42, 9};
    insert_rec.table_name = "widgets";
    const lsn_t insert_lsn = lm.append_log(insert_rec);

    lm.flush(insert_lsn);

    std::vector<LogRecord> records = lm.read_all_records();
    ASSERT_EQ(records.size(), 2u);

    EXPECT_EQ(records[0].lsn, begin_lsn);
    EXPECT_TRUE(records[0].table_name.empty());

    EXPECT_EQ(records[1].lsn, insert_lsn);
    EXPECT_EQ(records[1].table_name, "widgets");
    EXPECT_EQ(records[1].rid.page_id, 42);
    EXPECT_EQ(records[1].rid.slot_num, 9u);
}

/**
 * @brief The destructor flushes every still-buffered record (not just the
 *        most recent one) before closing the file.
 *
 * Appends two records and deliberately never calls flush(); destroying the
 * LogManager (via an explicit nested scope) must flush both per this
 * round's new destructor behavior (see log_manager.hpp's docblock). A fresh
 * LogManager re-opened against the SAME file path must then see both
 * records via read_all_records() - proving neither was silently dropped.
 */
TEST_F(LogManagerTest, DestructorFlushesAllUnflushedRecordsNotJustLatest) {
    lsn_t lsn1 = INVALID_LSN;
    lsn_t lsn2 = INVALID_LSN;
    {
        LogManager lm(log_path_.string());

        LogRecord rec1;
        rec1.txn_id = 21;
        rec1.type = LogRecordType::Begin;
        lsn1 = lm.append_log(rec1);

        LogRecord rec2;
        rec2.txn_id = 21;
        rec2.type = LogRecordType::Insert;
        rec2.rid = RID{3, 1};
        rec2.table_name = "orders";
        lsn2 = lm.append_log(rec2);

        // Intentionally no flush() call - the destructor (end of this
        // scope) must flush both records on its own.
    }

    // Re-open a NEW LogManager against the same file to read back what the
    // destructor above actually persisted.
    LogManager reopened(log_path_.string());
    std::vector<LogRecord> records = reopened.read_all_records();

    ASSERT_EQ(records.size(), 2u);
    EXPECT_EQ(records[0].lsn, lsn1);
    EXPECT_EQ(records[0].type, LogRecordType::Begin);
    EXPECT_EQ(records[1].lsn, lsn2);
    EXPECT_EQ(records[1].type, LogRecordType::Insert);
    EXPECT_EQ(records[1].table_name, "orders");
    EXPECT_EQ(records[1].rid.page_id, 3);
    EXPECT_EQ(records[1].rid.slot_num, 1u);
}

/**
 * @brief A fresh LogManager constructed over a file that already has
 *        durable records does NOT resume LSN numbering from where the
 *        previous LogManager left off - next_lsn_ always starts at 0 for a
 *        newly constructed instance, regardless of file content.
 *
 * WHY this test exists (documenting actual, not assumed, behavior): per
 * log_manager.cpp's constructor, next_lsn_ is a freshly default-initialized
 * std::atomic<lsn_t>{0} member with no logic that inspects the just-opened
 * file to compute a resume point. This means a second LogManager re-opened
 * against a file already containing records 0..N will re-assign LSNs
 * starting at 0 again, colliding with the previous instance's numbering.
 * There is no RecoveryManager yet to need a correct resume point (that is
 * explicitly future work - see log_manager.hpp), so this test exists only
 * to pin down the CURRENT behavior and fail loudly if it silently changes
 * (e.g. if a future patch adds resume logic without updating this test).
 */
TEST_F(LogManagerTest, ReopenedLogManagerRestartsLsnNumberingFromZero) {
    lsn_t first_instance_lsn2 = INVALID_LSN;
    {
        LogManager lm(log_path_.string());

        LogRecord rec1;
        rec1.txn_id = 1;
        rec1.type = LogRecordType::Begin;
        const lsn_t lsn1 = lm.append_log(rec1);

        LogRecord rec2;
        rec2.txn_id = 1;
        rec2.type = LogRecordType::Commit;
        first_instance_lsn2 = lm.append_log(rec2);

        lm.flush(first_instance_lsn2);
        EXPECT_LT(lsn1, first_instance_lsn2);
    }

    // Re-open a NEW LogManager against the same (non-empty) file.
    LogManager reopened(log_path_.string());

    LogRecord rec3;
    rec3.txn_id = 2;
    rec3.type = LogRecordType::Begin;
    const lsn_t lsn3 = reopened.append_log(rec3);

    // Document the ACTUAL behavior: the new instance's first assigned LSN
    // is 0 again (the same starting point as any brand-new LogManager),
    // not first_instance_lsn2 + 1. If this ever changes (e.g. a future
    // RecoveryManager-driven fix scans the file to resume numbering), this
    // assertion should be updated deliberately rather than silently broken.
    EXPECT_EQ(lsn3, 0);

    // Flushing and reading back must still work normally after the reopen,
    // appending after whatever was already in the file rather than
    // overwriting it.
    reopened.flush(lsn3);
    std::vector<LogRecord> records = reopened.read_all_records();
    ASSERT_EQ(records.size(), 3u);
    EXPECT_EQ(records[2].lsn, lsn3);
    EXPECT_EQ(records[2].txn_id, 2);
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

// ===========================================================================
// Transaction: savepoints and write-set truncation
// ===========================================================================

/**
 * @brief push_savepoint() appends entries to get_savepoints() in the order
 *        they were pushed, each recording write_set_.size() at push time.
 */
TEST(TransactionTest, PushSavepointPreservesOrderingAndWriteSetIndex) {
    Transaction txn(1);

    WriteRecord rec;
    rec.rid = RID{1, 0};
    rec.type = LogRecordType::Insert;
    rec.table_name = "t";

    txn.push_savepoint("sp1", /*is_implicit=*/false);
    txn.add_write_record(rec);
    txn.push_savepoint("sp2", /*is_implicit=*/false);
    txn.add_write_record(rec);
    txn.add_write_record(rec);
    txn.push_savepoint("", /*is_implicit=*/true);

    const auto& savepoints = txn.get_savepoints();
    ASSERT_EQ(savepoints.size(), 3u);
    EXPECT_EQ(savepoints[0].name, "sp1");
    EXPECT_FALSE(savepoints[0].is_implicit);
    EXPECT_EQ(savepoints[0].write_set_index, 0u);

    EXPECT_EQ(savepoints[1].name, "sp2");
    EXPECT_FALSE(savepoints[1].is_implicit);
    EXPECT_EQ(savepoints[1].write_set_index, 1u);

    EXPECT_EQ(savepoints[2].name, "");
    EXPECT_TRUE(savepoints[2].is_implicit);
    EXPECT_EQ(savepoints[2].write_set_index, 3u);
}

/**
 * @brief find_savepoint() resolves a duplicated name to the MOST RECENTLY
 *        pushed savepoint with that name (shadowing), not the first.
 */
TEST(TransactionTest, FindSavepointReturnsMostRecentMatchForShadowedName) {
    Transaction txn(1);

    txn.push_savepoint("sp", /*is_implicit=*/false);  // index 0
    txn.push_savepoint("other", /*is_implicit=*/false);  // index 1
    txn.push_savepoint("sp", /*is_implicit=*/false);  // index 2 - shadows index 0

    EXPECT_EQ(txn.find_savepoint("sp"), 2u);
    EXPECT_EQ(txn.find_savepoint("other"), 1u);
}

/**
 * @brief find_savepoint() returns get_savepoints().size() when no savepoint
 *        with the given name exists - including on an empty stack.
 */
TEST(TransactionTest, FindSavepointReturnsSizeWhenNotFound) {
    Transaction txn(1);
    EXPECT_EQ(txn.find_savepoint("nosuch"), txn.get_savepoints().size());
    EXPECT_EQ(txn.find_savepoint("nosuch"), 0u);

    txn.push_savepoint("sp1", /*is_implicit=*/false);
    EXPECT_EQ(txn.find_savepoint("sp2"), txn.get_savepoints().size());
    EXPECT_EQ(txn.find_savepoint("sp2"), 1u);
}

/**
 * @brief erase_savepoints_from(index) removes exactly the suffix starting
 *        at @p index, leaving everything before it untouched.
 */
TEST(TransactionTest, EraseSavepointsFromRemovesCorrectSuffix) {
    Transaction txn(1);
    txn.push_savepoint("sp1", /*is_implicit=*/false);
    txn.push_savepoint("sp2", /*is_implicit=*/false);
    txn.push_savepoint("sp3", /*is_implicit=*/false);
    ASSERT_EQ(txn.get_savepoints().size(), 3u);

    txn.erase_savepoints_from(1);

    const auto& savepoints = txn.get_savepoints();
    ASSERT_EQ(savepoints.size(), 1u);
    EXPECT_EQ(savepoints[0].name, "sp1");
}

/**
 * @brief erase_savepoints_from(get_savepoints().size()) is a no-op (erasing
 *        an empty suffix at the end).
 */
TEST(TransactionTest, EraseSavepointsFromEndIsNoOp) {
    Transaction txn(1);
    txn.push_savepoint("sp1", /*is_implicit=*/false);

    txn.erase_savepoints_from(txn.get_savepoints().size());

    EXPECT_EQ(txn.get_savepoints().size(), 1u);
}

/**
 * @brief truncate_write_set() shrinks the write set to the requested size,
 *        discarding everything from that index onward.
 */
TEST(TransactionTest, TruncateWriteSetShrinksWriteSet) {
    Transaction txn(1);

    WriteRecord rec1;
    rec1.rid = RID{1, 0};
    rec1.type = LogRecordType::Insert;
    rec1.table_name = "a";

    WriteRecord rec2;
    rec2.rid = RID{2, 0};
    rec2.type = LogRecordType::Insert;
    rec2.table_name = "b";

    WriteRecord rec3;
    rec3.rid = RID{3, 0};
    rec3.type = LogRecordType::Insert;
    rec3.table_name = "c";

    txn.add_write_record(rec1);
    txn.add_write_record(rec2);
    txn.add_write_record(rec3);
    ASSERT_EQ(txn.get_write_set().size(), 3u);

    txn.truncate_write_set(1);

    const auto& write_set = txn.get_write_set();
    ASSERT_EQ(write_set.size(), 1u);
    EXPECT_EQ(write_set[0].table_name, "a");
}

/**
 * @brief truncate_write_set(0) empties the write set entirely.
 */
TEST(TransactionTest, TruncateWriteSetToZeroEmptiesWriteSet) {
    Transaction txn(1);

    WriteRecord rec;
    rec.rid = RID{1, 0};
    rec.type = LogRecordType::Insert;
    rec.table_name = "a";
    txn.add_write_record(rec);

    txn.truncate_write_set(0);

    EXPECT_TRUE(txn.get_write_set().empty());
}
