/**
 * @file table_heap_test.cpp
 * @brief Integration tests for TableHeap, covering the full public API.
 *
 * Each test runs in an isolated DiskManager + BufferPoolManager environment
 * backed by a unique temporary file, so tests are fully independent and can
 * run in any order (or in parallel via CTest shards).
 *
 * Test suites:
 *   TableHeapCreate   — factory and open-existing behaviour
 *   TableHeapInsert   — basic insert correctness
 *   TableHeapGet      — get_tuple including edge-cases
 *   TableHeapDelete   — mark_delete / apply_delete
 *   TableHeapUpdate   — in-place update rules
 *   TableHeapIterator — full-table scan and skip-deleted logic
 *   TableHeapMultiPage — behaviour when the heap spans multiple pages
 *   TableHeapRedoInsert — redo_insert_tuple() behaviour for crash recovery
 *   TableHeapCrashFlush — proves TablePage::init() sites are flushed
 *                         synchronously so a real crash cannot leave a
 *                         page as literal zero bytes
 *
 * WHY 50 frames: the tests never need more than a handful of pages at once;
 * 50 frames is large enough that the BPM never becomes a bottleneck for the
 * test scenarios exercised here.
 */

#include "storage/table_heap.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "buffer/buffer_pool_manager.hpp"
#include "common/config.hpp"
#include "common/types.hpp"
#include "storage/disk_manager.hpp"
#include "storage/table_page.hpp"
#include "storage/tuple.hpp"

using namespace minidb;

// ---------------------------------------------------------------------------
// Fixture
// ---------------------------------------------------------------------------

namespace {

/// Monotonic counter so parallel test shards never collide on filenames.
std::atomic<int> g_counter{0};


/**
 * @brief Test fixture for TableHeap integration tests.
 *
 * SetUp() creates a unique temp file and a 50-frame BufferPoolManager.
 * TearDown() destroys both managers (BPM flushes dirty pages first) and
 * removes the temp files.
 */
class TableHeapTest : public ::testing::Test {
protected:
    static constexpr size_t kPoolSize = 50;

    void SetUp() override {
        const int id = g_counter.fetch_add(1);
        const ::testing::TestInfo* info =
            ::testing::UnitTest::GetInstance()->current_test_info();

        // Unique filename per test so parallel shards never share a file.
        const std::string fname = std::string("minidb_tableheap_test_") +
                                  info->name() + "_" + std::to_string(id) +
                                  ".minidb";

        db_path_ = std::filesystem::temp_directory_path() / fname;
        wal_path_ = db_path_;
        wal_path_ += ".wal";

        // Remove any leftovers from a previous crashed run.
        std::filesystem::remove(db_path_);
        std::filesystem::remove(wal_path_);

        dm_  = std::make_unique<DiskManager>(db_path_.string());
        bpm_ = std::make_unique<BufferPoolManager>(kPoolSize, dm_.get());
    }

    void TearDown() override {
        // Destroy BPM before DiskManager (BPM destructor flushes dirty pages).
        bpm_.reset();
        dm_.reset();

        std::error_code ec;
        std::filesystem::remove(db_path_, ec);
        std::filesystem::remove(wal_path_, ec);
    }

    // -----------------------------------------------------------------------
    // Helpers
    // -----------------------------------------------------------------------

    /**
     * @brief Creates a raw tuple of @p size bytes all set to @p fill_char.
     *
     * Uses Tuple::from_raw() so no Schema is required — the test operates
     * at the raw-byte level, matching how TablePage stores tuples.
     *
     * @param fill_char  Byte value repeated throughout the tuple.
     * @param size       Number of bytes in the tuple.
     * @return A Tuple with get_length() == size.
     */
    static Tuple make_raw_tuple(char fill_char, uint32_t size) {
        Tuple t;
        std::vector<char> raw(size, fill_char);
        t.from_raw(raw.data(), size);
        return t;
    }

    /**
     * @brief Counts the number of non-deleted tuples reachable by the iterator.
     *
     * @param heap  The heap to scan.
     * @return Total number of tuples yielded by [begin(), end()).
     */
    static uint32_t count_tuples(const TableHeap& heap) {
        uint32_t n = 0;
        for (auto it = heap.begin(); !it.is_end(); ++it) {
            ++n;
        }
        return n;
    }

    std::filesystem::path db_path_;
    std::filesystem::path wal_path_;
    std::unique_ptr<DiskManager> dm_;
    std::unique_ptr<BufferPoolManager> bpm_;
};

// ===========================================================================
// TableHeapCreate
// ===========================================================================

/**
 * @brief create() returns a valid heap and out_first_page_id != INVALID_PAGE_ID.
 */
TEST_F(TableHeapTest, CreateSucceeds) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    EXPECT_NE(pid, INVALID_PAGE_ID);
    EXPECT_EQ(heap.get_first_page_id(), pid);
}

/**
 * @brief A heap opened from an existing first_page_id can accept inserts.
 */
TEST_F(TableHeapTest, OpenExisting) {
    page_id_t pid = INVALID_PAGE_ID;
    {
        TableHeap heap = TableHeap::create(bpm_.get(), &pid);
        (void)heap;  // only side effect needed: pid is set via out_first_page_id
    }
    // Open the heap via the public constructor, not the factory.
    TableHeap heap2(bpm_.get(), pid);
    EXPECT_EQ(heap2.get_first_page_id(), pid);

    Tuple t = make_raw_tuple('X', 10);
    RID rid{INVALID_PAGE_ID, 0};
    EXPECT_TRUE(heap2.insert_tuple(t, &rid));
    EXPECT_NE(rid.page_id, INVALID_PAGE_ID);
}

/**
 * @brief A freshly created heap has no tuples; begin() is immediately end.
 */
TEST_F(TableHeapTest, CreateEmptyHeapIsIterable) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    EXPECT_TRUE(heap.begin().is_end());
}

// ===========================================================================
// TableHeapInsert
// ===========================================================================

/**
 * @brief Inserting a single small tuple succeeds and sets rid correctly.
 */
TEST_F(TableHeapTest, InsertSingle) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    Tuple t = make_raw_tuple('A', 20);
    RID rid{INVALID_PAGE_ID, 0};
    EXPECT_TRUE(heap.insert_tuple(t, &rid));

    EXPECT_NE(rid.page_id, INVALID_PAGE_ID);
    // First tuple on a fresh page is always slot 0.
    EXPECT_EQ(rid.slot_num, 0u);
}

/**
 * @brief Inserting 5 tuples gives each a unique (page_id, slot_num).
 */
TEST_F(TableHeapTest, InsertMultiple) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    std::vector<RID> rids;
    for (int i = 0; i < 5; ++i) {
        Tuple t = make_raw_tuple(static_cast<char>('A' + i), 20);
        RID rid{INVALID_PAGE_ID, 0};
        ASSERT_TRUE(heap.insert_tuple(t, &rid));
        rids.push_back(rid);
    }

    // Every (page_id, slot_num) pair must be unique.
    for (size_t i = 0; i < rids.size(); ++i) {
        for (size_t j = i + 1; j < rids.size(); ++j) {
            EXPECT_NE(rids[i], rids[j]);
        }
    }
}

/**
 * @brief Inserting a tuple and getting it back returns the same byte length.
 */
TEST_F(TableHeapTest, InsertAndGet) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    constexpr uint32_t kSize = 30;
    Tuple orig = make_raw_tuple('Z', kSize);
    RID rid{INVALID_PAGE_ID, 0};
    ASSERT_TRUE(heap.insert_tuple(orig, &rid));

    Tuple fetched;
    ASSERT_TRUE(heap.get_tuple(rid, &fetched));
    EXPECT_EQ(fetched.get_length(), kSize);
}

/**
 * @brief A small tuple lands on the first (and only) page after create().
 */
TEST_F(TableHeapTest, InsertPopulatesRid) {
    page_id_t first_pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &first_pid);

    Tuple t = make_raw_tuple('B', 8);
    RID rid{INVALID_PAGE_ID, 0};
    ASSERT_TRUE(heap.insert_tuple(t, &rid));

    // A single small tuple must fit on the first page.
    EXPECT_EQ(rid.page_id, first_pid);
}

// ===========================================================================
// TableHeapGet
// ===========================================================================

/**
 * @brief get_tuple retrieves the exact bytes that were inserted.
 */
TEST_F(TableHeapTest, GetExists) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    // Build a distinguishable pattern: bytes 0,1,2,...
    constexpr uint32_t kSize = 16;
    std::vector<char> raw(kSize);
    for (uint32_t i = 0; i < kSize; ++i) {
        raw[i] = static_cast<char>(i);
    }
    Tuple orig;
    orig.from_raw(raw.data(), kSize);

    RID rid{INVALID_PAGE_ID, 0};
    ASSERT_TRUE(heap.insert_tuple(orig, &rid));

    Tuple fetched;
    ASSERT_TRUE(heap.get_tuple(rid, &fetched));
    ASSERT_EQ(fetched.get_length(), kSize);
    EXPECT_EQ(std::memcmp(fetched.get_data(), raw.data(), kSize), 0);
}

/**
 * @brief get_tuple on a mark-deleted slot returns false.
 */
TEST_F(TableHeapTest, GetDeletedReturnsFalse) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    Tuple t = make_raw_tuple('D', 10);
    RID rid{INVALID_PAGE_ID, 0};
    ASSERT_TRUE(heap.insert_tuple(t, &rid));
    ASSERT_TRUE(heap.mark_delete(rid));

    Tuple fetched;
    EXPECT_FALSE(heap.get_tuple(rid, &fetched));
}

/**
 * @brief get_tuple with an out-of-range slot_num returns false gracefully.
 *
 * Tests that TableHeap::get_tuple() returns false rather than crashing when
 * the slot_num exceeds the page's tuple_count.  Using an existing, valid
 * page_id avoids triggering the DiskManager's InvalidPageException for
 * negative page ids.
 */
TEST_F(TableHeapTest, GetInvalidRid) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    // Insert one tuple so that slot 0 is valid; slot 999 must not exist.
    Tuple t = make_raw_tuple('X', 8);
    RID rid{INVALID_PAGE_ID, 0};
    ASSERT_TRUE(heap.insert_tuple(t, &rid));

    Tuple fetched;
    RID bad_slot{rid.page_id, 999u};
    EXPECT_FALSE(heap.get_tuple(bad_slot, &fetched));
}

// ===========================================================================
// TableHeapDelete
// ===========================================================================

/**
 * @brief mark_delete returns true; the slot is then unreadable via get_tuple.
 */
TEST_F(TableHeapTest, MarkDelete) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    Tuple t = make_raw_tuple('M', 12);
    RID rid{INVALID_PAGE_ID, 0};
    ASSERT_TRUE(heap.insert_tuple(t, &rid));
    EXPECT_TRUE(heap.mark_delete(rid));

    Tuple fetched;
    EXPECT_FALSE(heap.get_tuple(rid, &fetched));
}

/**
 * @brief Calling mark_delete on an already-deleted slot returns false.
 *
 * The second call should detect the slot is already at size=0 and report
 * that no change was made.
 */
TEST_F(TableHeapTest, MarkDeleteTwice) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    Tuple t = make_raw_tuple('N', 12);
    RID rid{INVALID_PAGE_ID, 0};
    ASSERT_TRUE(heap.insert_tuple(t, &rid));
    EXPECT_TRUE(heap.mark_delete(rid));
    // Second call: slot is already deleted.
    EXPECT_FALSE(heap.mark_delete(rid));
}

/**
 * @brief apply_delete also makes the slot unreadable.
 *
 * In Phase 2 apply_delete == mark_delete behaviour: slot_size is set to 0.
 */
TEST_F(TableHeapTest, ApplyDelete) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    Tuple t = make_raw_tuple('P', 15);
    RID rid{INVALID_PAGE_ID, 0};
    ASSERT_TRUE(heap.insert_tuple(t, &rid));
    EXPECT_TRUE(heap.apply_delete(rid));

    Tuple fetched;
    EXPECT_FALSE(heap.get_tuple(rid, &fetched));
}

/**
 * @brief Deleting the middle of three tuples leaves the other two readable.
 */
TEST_F(TableHeapTest, DeleteDoesNotAffectOthers) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    RID rids[3];
    for (int i = 0; i < 3; ++i) {
        Tuple t = make_raw_tuple(static_cast<char>('A' + i), 10);
        ASSERT_TRUE(heap.insert_tuple(t, &rids[i]));
    }

    // Delete only the middle tuple.
    ASSERT_TRUE(heap.mark_delete(rids[1]));

    // The first and last tuples must still be readable.
    Tuple fetched;
    EXPECT_TRUE(heap.get_tuple(rids[0], &fetched));
    EXPECT_EQ(fetched.get_length(), 10u);

    EXPECT_TRUE(heap.get_tuple(rids[2], &fetched));
    EXPECT_EQ(fetched.get_length(), 10u);
}

// ===========================================================================
// TableHeapUpdate
// ===========================================================================

/**
 * @brief Updating with a same-size tuple succeeds; get_tuple returns new bytes.
 */
TEST_F(TableHeapTest, UpdateSameSize) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    constexpr uint32_t kSize = 20;
    Tuple orig = make_raw_tuple('A', kSize);
    RID rid{INVALID_PAGE_ID, 0};
    ASSERT_TRUE(heap.insert_tuple(orig, &rid));

    Tuple updated = make_raw_tuple('B', kSize);
    EXPECT_TRUE(heap.update_tuple(updated, rid));

    Tuple fetched;
    ASSERT_TRUE(heap.get_tuple(rid, &fetched));
    ASSERT_EQ(fetched.get_length(), kSize);
    // Every byte must now be 'B'.
    for (uint32_t i = 0; i < kSize; ++i) {
        EXPECT_EQ(fetched.get_data()[i], 'B');
    }
}

/**
 * @brief Updating with a different-size tuple returns false (in-place only).
 */
TEST_F(TableHeapTest, UpdateDifferentSize) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    Tuple orig = make_raw_tuple('C', 10);
    RID rid{INVALID_PAGE_ID, 0};
    ASSERT_TRUE(heap.insert_tuple(orig, &rid));

    Tuple bigger = make_raw_tuple('D', 15);
    EXPECT_FALSE(heap.update_tuple(bigger, rid));
}

/**
 * @brief Updating a deleted slot returns false.
 */
TEST_F(TableHeapTest, UpdateDeleted) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    Tuple t = make_raw_tuple('E', 10);
    RID rid{INVALID_PAGE_ID, 0};
    ASSERT_TRUE(heap.insert_tuple(t, &rid));
    ASSERT_TRUE(heap.mark_delete(rid));

    Tuple replacement = make_raw_tuple('F', 10);
    EXPECT_FALSE(heap.update_tuple(replacement, rid));
}

// ===========================================================================
// TableHeapIterator
// ===========================================================================

/**
 * @brief An empty heap's begin() is immediately end.
 */
TEST_F(TableHeapTest, EmptyHeapIterator) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    auto it = heap.begin();
    EXPECT_TRUE(it.is_end());
}

/**
 * @brief A heap with one tuple: begin() is not end, ++begin() is end.
 */
TEST_F(TableHeapTest, SingleTupleIterator) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    Tuple t = make_raw_tuple('S', 8);
    RID rid{INVALID_PAGE_ID, 0};
    ASSERT_TRUE(heap.insert_tuple(t, &rid));

    auto it = heap.begin();
    ASSERT_FALSE(it.is_end());
    ++it;
    EXPECT_TRUE(it.is_end());
}

/**
 * @brief Iterating over 5 inserted tuples yields exactly 5.
 */
TEST_F(TableHeapTest, MultiTupleIterator) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    for (int i = 0; i < 5; ++i) {
        Tuple t = make_raw_tuple(static_cast<char>('A' + i), 10);
        RID rid{INVALID_PAGE_ID, 0};
        ASSERT_TRUE(heap.insert_tuple(t, &rid));
    }

    EXPECT_EQ(count_tuples(heap), 5u);
}

/**
 * @brief Iterator skips a mark-deleted slot; only non-deleted tuples appear.
 */
TEST_F(TableHeapTest, IteratorSkipsDeleted) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    RID rids[3];
    for (int i = 0; i < 3; ++i) {
        Tuple t = make_raw_tuple(static_cast<char>('A' + i), 10);
        ASSERT_TRUE(heap.insert_tuple(t, &rids[i]));
    }

    // Delete the middle tuple.
    ASSERT_TRUE(heap.mark_delete(rids[1]));

    EXPECT_EQ(count_tuples(heap), 2u);
}

/**
 * @brief Tuples appear in insertion order within a single page.
 *
 * We insert tuples with distinct fill bytes and verify that the iterator
 * yields them in the same order (slot 0, 1, 2, ...).
 */
TEST_F(TableHeapTest, IteratorOrder) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    constexpr int kCount = 4;
    for (int i = 0; i < kCount; ++i) {
        Tuple t = make_raw_tuple(static_cast<char>('A' + i), 8);
        RID rid{INVALID_PAGE_ID, 0};
        ASSERT_TRUE(heap.insert_tuple(t, &rid));
    }

    int expected = 0;
    for (auto it = heap.begin(); !it.is_end(); ++it, ++expected) {
        const Tuple& cur = *it;
        ASSERT_GT(cur.get_length(), 0u);
        // The fill byte for the i-th tuple is 'A' + i.
        EXPECT_EQ(cur.get_data()[0], static_cast<char>('A' + expected));
    }
    EXPECT_EQ(expected, kCount);
}

// ===========================================================================
// TableHeapMultiPage
// ===========================================================================

/**
 * @brief Inserting enough tuples to span at least 2 pages works correctly.
 *
 * Each page can hold approximately (PAGE_SIZE - HEADER_SIZE) / (kTupleSize
 * + SLOT_SIZE) tuples.  With 100-byte tuples:
 *   (4096 - 20) / (100 + 8) ≈ 37.7  →  38 per page
 * Inserting 80 tuples guarantees at least 2 pages are allocated.
 */
TEST_F(TableHeapTest, MultiPageInsert) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    constexpr int kCount = 80;
    constexpr uint32_t kTupleSize = 100;

    for (int i = 0; i < kCount; ++i) {
        Tuple t = make_raw_tuple(static_cast<char>(i % 127), kTupleSize);
        RID rid{INVALID_PAGE_ID, 0};
        ASSERT_TRUE(heap.insert_tuple(t, &rid))
            << "insert_tuple failed at i=" << i;
    }

    EXPECT_EQ(count_tuples(heap), static_cast<uint32_t>(kCount));
}

/**
 * @brief get_tuple works for tuples that landed on the second (or later) page.
 *
 * After a multi-page insert, at least one RID must have a page_id different
 * from first_page_id (meaning it is on an overflow page).  Verify that
 * get_tuple retrieves those tuples correctly.
 */
TEST_F(TableHeapTest, MultiPageGet) {
    page_id_t first_pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &first_pid);

    constexpr int kCount = 80;
    constexpr uint32_t kTupleSize = 100;

    std::vector<RID> rids(kCount);
    for (int i = 0; i < kCount; ++i) {
        Tuple t = make_raw_tuple(static_cast<char>(i % 127 + 1), kTupleSize);
        ASSERT_TRUE(heap.insert_tuple(t, &rids[i]));
    }

    // Find at least one RID that is NOT on the first page (i.e. page 2+).
    bool found_second_page = false;
    for (int i = 0; i < kCount; ++i) {
        if (rids[i].page_id != first_pid) {
            found_second_page = true;
            Tuple fetched;
            EXPECT_TRUE(heap.get_tuple(rids[i], &fetched))
                << "get_tuple failed for RID on overflow page";
            EXPECT_EQ(fetched.get_length(), kTupleSize);
        }
    }
    EXPECT_TRUE(found_second_page)
        << "All 80 tuples landed on a single page — expected at least 2 pages";
}

/**
 * @brief The iterator traverses all tuples across all pages in order.
 *
 * Insert 80 tuples, track their fill bytes in insertion order, then verify
 * the iterator delivers them in that same sequence.
 */
TEST_F(TableHeapTest, MultiPageIterate) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    constexpr int kCount = 80;
    constexpr uint32_t kTupleSize = 100;

    // Use a recognisable fill byte for each tuple: (i % 126) + 1 → never 0.
    std::vector<char> expected_fills(kCount);
    for (int i = 0; i < kCount; ++i) {
        expected_fills[i] = static_cast<char>((i % 126) + 1);
        Tuple t = make_raw_tuple(expected_fills[i], kTupleSize);
        RID rid{INVALID_PAGE_ID, 0};
        ASSERT_TRUE(heap.insert_tuple(t, &rid));
    }

    int idx = 0;
    for (auto it = heap.begin(); !it.is_end(); ++it, ++idx) {
        ASSERT_LT(idx, kCount) << "Iterator produced more tuples than inserted";
        const Tuple& cur = *it;
        EXPECT_EQ(cur.get_data()[0], expected_fills[idx])
            << "Mismatch at iteration position " << idx;
    }
    EXPECT_EQ(idx, kCount);
}

// ===========================================================================
// TableHeapRedoInsert
// ===========================================================================

/**
 * @brief redo_insert_tuple() against a RID that already holds the exact
 *        same tuple bytes (as if recovery's redo pass replayed a write
 *        whose effects already reached disk before the crash) is a safe,
 *        idempotent no-op.
 *
 * Mirrors what RecoveryManager's redo pass does: open a SECOND TableHeap
 * against the same BufferPoolManager/first_page_id (simulating recovery
 * re-fetching the same on-disk state) and confirm redo_insert_tuple() does
 * not corrupt or duplicate the row.
 */
TEST_F(TableHeapTest, RedoInsertIdempotentOnExistingRow) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    Tuple t = make_raw_tuple('R', 16);
    RID rid{INVALID_PAGE_ID, 0};
    ASSERT_TRUE(heap.insert_tuple(t, &rid));

    Tuple fetched;
    ASSERT_TRUE(heap.get_tuple(rid, &fetched));

    // A second TableHeap pointed at the same chain, as RecoveryManager
    // would construct after re-opening the on-disk state.
    TableHeap recovery_heap(bpm_.get(), pid);
    EXPECT_TRUE(recovery_heap.redo_insert_tuple(t, rid));

    // The row must still be readable, unduplicated, with the same bytes.
    Tuple after;
    ASSERT_TRUE(heap.get_tuple(rid, &after));
    EXPECT_EQ(after.get_length(), t.get_length());
    EXPECT_EQ(std::memcmp(after.get_data(), t.get_data(), t.get_length()), 0);
    EXPECT_EQ(count_tuples(heap), 1u);
}

/**
 * @brief redo_insert_tuple() against a slot that does NOT yet exist on the
 *        page correctly performs a fresh insert at that exact RID, exactly
 *        as if insert_tuple() had been called.
 *
 * Constructs a brand-new, empty table via TableHeap::create() and calls
 * redo_insert_tuple() directly, without ever calling insert_tuple() first -
 * this is the scenario where the actual data page never made it to disk
 * before a crash, and the WAL redo pass must recreate the row from scratch.
 */
TEST_F(TableHeapTest, RedoInsertCreatesMissingRow) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    Tuple t = make_raw_tuple('N', 12);
    RID rid{pid, 0};
    EXPECT_TRUE(heap.redo_insert_tuple(t, rid));

    Tuple fetched;
    ASSERT_TRUE(heap.get_tuple(rid, &fetched));
    EXPECT_EQ(fetched.get_length(), t.get_length());
    EXPECT_EQ(std::memcmp(fetched.get_data(), t.get_data(), t.get_length()), 0);
}

/**
 * @brief redo_insert_tuple() returns false when rid.page_id cannot be
 *        fetched from the buffer pool.
 *
 * WHY filling the pool rather than using an arbitrary out-of-range
 * page_id: BufferPoolManager::fetch_page() throws (via the DiskManager's
 * InvalidPageException) for a page_id that was never allocated on disk at
 * all, mirroring TableHeapGet.GetInvalidRid's same constraint. The
 * documented `false` return instead happens when the page_id IS valid on
 * disk but the pool has no free frame left to load it into - so this test
 * allocates a second, genuinely on-disk page and then exhausts the pool's
 * frames (by pinning every frame via new_page()) before attempting the
 * fetch inside redo_insert_tuple().
 */
TEST_F(TableHeapTest, RedoInsertFailsWhenPageCannotBeFetched) {
    page_id_t pid = INVALID_PAGE_ID;
    TableHeap heap = TableHeap::create(bpm_.get(), &pid);

    // Allocate a second, real on-disk page, then unpin and let it be
    // evicted from memory so a later fetch must go through page_table_
    // lookup + frame acquisition (not just return the already-pinned Page*).
    Page* second_page = bpm_->new_page();
    ASSERT_NE(second_page, nullptr);
    const page_id_t second_pid = second_page->page_id;
    bpm_->unpin_page(second_pid, /*is_dirty=*/false);

    // Exhaust every remaining frame in the pool by pinning new pages until
    // none are left, so the next fetch_page() call has no frame available.
    std::vector<page_id_t> pinned_ids;
    while (true) {
        Page* p = bpm_->new_page();
        if (p == nullptr) {
            break;
        }
        pinned_ids.push_back(p->page_id);
    }

    Tuple t = make_raw_tuple('X', 10);
    RID rid{second_pid, 0};
    EXPECT_FALSE(heap.redo_insert_tuple(t, rid));

    // Cleanup: unpin everything so TearDown()'s BPM destructor can flush
    // cleanly without leaving any page permanently pinned.
    for (const page_id_t id : pinned_ids) {
        bpm_->unpin_page(id, /*is_dirty=*/false);
    }
}

// ===========================================================================
// TableHeapCrashFlush
// ===========================================================================

/**
 * @brief Confirms the synchronous flush_page() calls added after each
 *        TablePage::init() call site mean a freshly created page's header
 *        survives even when the BufferPoolManager's destructor is skipped
 *        (simulating a real crash, not a clean shutdown).
 *
 * Builds a DiskManager + BufferPoolManager, creates a table heap via
 * TableHeap::create() (which calls TablePage::init() then, per this fix,
 * bpm_->flush_page()), then deliberately leaks the BufferPoolManager and
 * DiskManager (the same non-RAII "skip the destructor" technique used by
 * tests/concurrency/recovery_test.cpp's simulate_crash() helper) instead of
 * calling flush_all_pages() via a clean destructor. A FRESH DiskManager +
 * BufferPoolManager against the same underlying file must then see a
 * correctly initialized, empty TablePage header (tuple_count == 0) - not
 * raw zero bytes left over from DiskManager::allocate_page() having only
 * grown the file, which would misbehave if later treated as a TablePage
 * (e.g. free_space_ptr == 0 would underflow on the next insert).
 */
TEST_F(TableHeapTest, FreshlyCreatedPageHeaderSurvivesSkippedDestructor) {
    // WHY raw `new`/no destructor call: mirrors recovery_test.cpp's
    // simulate_crash() pattern exactly - a real crash never runs any
    // destructor, so flush behaviour must come from explicit flush_page()
    // calls made during normal operation, not cleanup-time logic.
    auto* pre_dm = new DiskManager(db_path_.string());
    auto* pre_bpm = new BufferPoolManager(kPoolSize, pre_dm);

    page_id_t pid = INVALID_PAGE_ID;
    {
        TableHeap heap = TableHeap::create(pre_bpm, &pid);
        (void)heap;
    }
    ASSERT_NE(pid, INVALID_PAGE_ID);

    // Deliberately skip delete pre_bpm_/pre_dm - simulating a crash where
    // neither destructor (and therefore no flush_all_pages()) ever runs.
    // The page's durability must rest entirely on TableHeap::create()'s
    // own bpm_->flush_page(pid) call made during init(), not on any
    // shutdown-time mechanism.

    // Fresh stack against the same underlying file, as if reopening after
    // a restart.
    DiskManager post_dm(db_path_.string());
    BufferPoolManager post_bpm(kPoolSize, &post_dm);

    Page* page = post_bpm.fetch_page(pid);
    ASSERT_NE(page, nullptr);
    const TablePage* tp = reinterpret_cast<const TablePage*>(page->data);

    // If the header had never been flushed, tuple_count would read back as
    // whatever DiskManager::allocate_page() left on disk (zero bytes,
    // which happens to also decode as tuple_count == 0 - but
    // free_space_ptr would then ALSO be 0 instead of PAGE_SIZE, which is
    // the real corruption signal: a future insert would underflow it).
    EXPECT_EQ(tp->get_tuple_count(), 0u);
    EXPECT_EQ(tp->get_free_space_remaining(),
              static_cast<uint32_t>(PAGE_SIZE) - TablePage::HEADER_SIZE);
    EXPECT_EQ(tp->get_page_id(), pid);

    post_bpm.unpin_page(pid, /*is_dirty=*/false);
}
}  // namespace
