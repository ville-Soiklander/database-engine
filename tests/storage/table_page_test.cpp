/**
 * @file table_page_test.cpp
 * @brief Unit tests for the TablePage slotted-page implementation.
 *
 * TablePage operates as an overlay on a raw PAGE_SIZE byte buffer.  These
 * tests allocate a plain char array on the stack and reinterpret_cast it to
 * TablePage* so that no BufferPoolManager is required.  Tuples are created
 * via Tuple::from_raw() so that no Schema is needed either.
 *
 * Test organisation:
 *  - TablePageInit       (3 tests)  — header state after init()
 *  - TablePageInsert     (5 tests)  — insert_tuple() behaviour
 *  - TablePageGetTuple   (4 tests)  — get_tuple() behaviour
 *  - TablePageDelete     (4 tests)  — mark_delete() / apply_delete()
 *  - TablePageUpdate     (3 tests)  — update_tuple() behaviour
 *  - TablePageIteration  (3 tests)  — get_first/next_valid_tuple_index()
 *  - TablePageRedoInsert (5 tests)  — redo_insert_tuple() behaviour
 */

#include <gtest/gtest.h>

#include <cstring>
#include <stdexcept>
#include <vector>

#include "common/config.hpp"
#include "common/types.hpp"
#include "storage/table_page.hpp"
#include "storage/tuple.hpp"

using namespace minidb;

// Everything below has internal linkage via this anonymous namespace, which is
// preferred over per-function `static` (misc-use-anonymous-namespace).
namespace {

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/**
 * @brief Creates a raw Tuple filled with @p size bytes all equal to @p fill.
 *
 * WHY no Schema: TablePage tests operate at the raw-byte level.  Using
 * from_raw() avoids the circular dependency through Catalog/Schema and keeps
 * these tests self-contained.
 *
 * @param fill  The byte value that every byte of the tuple data will hold.
 * @param size  The number of bytes in the tuple.
 * @return A Tuple whose internal buffer contains @p size copies of @p fill.
 */
Tuple make_raw_tuple(char fill, uint32_t size) {
    std::vector<char> raw(size, fill);
    Tuple t;
    t.from_raw(raw.data(), size);
    return t;
}

/**
 * @brief Returns a zeroed PAGE_SIZE buffer cast as a TablePage and initialised.
 *
 * The buffer is heap-allocated so that individual tests can own its lifetime
 * through a unique_ptr<char[]>.
 *
 * @param page_id       Passed to TablePage::init().
 * @param prev_page_id  Passed to TablePage::init().
 * @param out_buf       Set to the owning unique_ptr for the raw buffer.
 * @return Pointer to the TablePage overlay (alias of out_buf.get()).
 */
TablePage* make_page(page_id_t page_id, page_id_t prev_page_id,
                            std::unique_ptr<char[]>& out_buf) {
    out_buf = std::make_unique<char[]>(PAGE_SIZE);
    std::memset(out_buf.get(), 0, PAGE_SIZE);
    TablePage* tp = reinterpret_cast<TablePage*>(out_buf.get());
    tp->init(page_id, prev_page_id);
    return tp;
}

// ---------------------------------------------------------------------------
// Suite: TablePageInit
// ---------------------------------------------------------------------------

/**
 * @brief After init(1, INVALID_PAGE_ID) all header fields are in a known state.
 *
 * Verifies: page_id, prev_page_id, next_page_id, tuple_count, and the
 * initial free-space calculation (PAGE_SIZE - HEADER_SIZE, because there
 * are zero slots so the slot array contributes nothing).
 */
TEST(TablePageInit, InitialState) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    EXPECT_EQ(tp->get_page_id(), 1);
    EXPECT_EQ(tp->get_prev_page_id(), INVALID_PAGE_ID);
    EXPECT_EQ(tp->get_next_page_id(), INVALID_PAGE_ID);
    EXPECT_EQ(tp->get_tuple_count(), 0u);

    // With zero slots: free = PAGE_SIZE - HEADER_SIZE.
    const uint32_t expected_free =
        static_cast<uint32_t>(PAGE_SIZE) - TablePage::HEADER_SIZE;
    EXPECT_EQ(tp->get_free_space_remaining(), expected_free);
}

/**
 * @brief init() with a non-INVALID prev_page_id stores the value correctly.
 */
TEST(TablePageInit, InitWithPrev) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(2, 1, buf);

    EXPECT_EQ(tp->get_page_id(), 2);
    EXPECT_EQ(tp->get_prev_page_id(), 1);
}

/**
 * @brief set_next_page_id / set_prev_page_id update the header in-place.
 */
TEST(TablePageInit, PageChainSetters) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(5, INVALID_PAGE_ID, buf);

    tp->set_next_page_id(3);
    EXPECT_EQ(tp->get_next_page_id(), 3);

    tp->set_prev_page_id(7);
    EXPECT_EQ(tp->get_prev_page_id(), 7);
}

// ---------------------------------------------------------------------------
// Suite: TablePageInsert
// ---------------------------------------------------------------------------

/**
 * @brief Inserting a single tuple returns true and bumps tuple_count to 1.
 */
TEST(TablePageInsert, InsertSingle) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    Tuple t = make_raw_tuple('X', 20);
    uint32_t slot = 999;
    EXPECT_TRUE(tp->insert_tuple(t, &slot));
    EXPECT_EQ(tp->get_tuple_count(), 1u);
}

/**
 * @brief Inserting 10 tuples of 50 bytes each succeeds and count equals 10.
 */
TEST(TablePageInsert, InsertMultiple) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    for (int i = 0; i < 10; ++i) {
        Tuple t = make_raw_tuple(static_cast<char>(i), 50);
        uint32_t slot = 0;
        EXPECT_TRUE(tp->insert_tuple(t, &slot));
    }
    EXPECT_EQ(tp->get_tuple_count(), 10u);
}

/**
 * @brief Inserting until the page is full: the last insert that cannot fit
 *        returns false, and tuple_count matches the number of successes.
 */
TEST(TablePageInsert, InsertFull) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    // Each tuple costs TUPLE_BYTES + SLOT_SIZE bytes of usable space.
    constexpr uint32_t TUPLE_BYTES = 100;
    uint32_t inserted = 0;
    uint32_t slot = 0;

    while (true) {
        Tuple t = make_raw_tuple('F', TUPLE_BYTES);
        if (!tp->insert_tuple(t, &slot)) {
            break;
        }
        ++inserted;
    }

    // The count must match exactly the number of successful inserts.
    EXPECT_EQ(tp->get_tuple_count(), inserted);
    // At least one tuple should have fit on a 4096-byte page.
    EXPECT_GT(inserted, 0u);
}

/**
 * @brief After inserting an N-byte tuple, free_space_remaining decreases by
 *        N + SLOT_SIZE.
 */
TEST(TablePageInsert, InsertDecreasesFreeSpace) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    const uint32_t free_before = tp->get_free_space_remaining();
    constexpr uint32_t N = 40;
    Tuple t = make_raw_tuple('A', N);
    uint32_t slot = 0;
    ASSERT_TRUE(tp->insert_tuple(t, &slot));

    const uint32_t free_after = tp->get_free_space_remaining();
    EXPECT_EQ(free_before - free_after, N + TablePage::SLOT_SIZE);
}

/**
 * @brief The first insert receives slot_num == 0; the second receives 1.
 */
TEST(TablePageInsert, InsertZeroSlotNum) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    Tuple t0 = make_raw_tuple('0', 10);
    Tuple t1 = make_raw_tuple('1', 10);
    uint32_t s0 = 999, s1 = 999;

    ASSERT_TRUE(tp->insert_tuple(t0, &s0));
    ASSERT_TRUE(tp->insert_tuple(t1, &s1));

    EXPECT_EQ(s0, 0u);
    EXPECT_EQ(s1, 1u);
}

// ---------------------------------------------------------------------------
// Suite: TablePageGetTuple
// ---------------------------------------------------------------------------

/**
 * @brief A tuple inserted with known bytes can be read back intact.
 */
TEST(TablePageGetTuple, GetInserted) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    // Fill tuple with a recognisable pattern.
    constexpr uint32_t SZ = 16;
    std::vector<char> pattern(SZ);
    for (uint32_t i = 0; i < SZ; ++i) {
        pattern[i] = static_cast<char>(i + 1);
    }
    Tuple t;
    t.from_raw(pattern.data(), SZ);

    uint32_t slot = 0;
    ASSERT_TRUE(tp->insert_tuple(t, &slot));

    Tuple out;
    ASSERT_TRUE(tp->get_tuple(slot, &out));
    EXPECT_EQ(out.get_length(), SZ);
    EXPECT_EQ(std::memcmp(out.get_data(), pattern.data(), SZ), 0);
}

/**
 * @brief Requesting a slot beyond tuple_count returns false.
 */
TEST(TablePageGetTuple, GetOutOfRange) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    Tuple t = make_raw_tuple('A', 8);
    uint32_t slot = 0;
    ASSERT_TRUE(tp->insert_tuple(t, &slot));

    Tuple out;
    EXPECT_FALSE(tp->get_tuple(99, &out));
}

/**
 * @brief After mark_delete(), get_tuple() on that slot returns false.
 */
TEST(TablePageGetTuple, GetDeleted) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    Tuple t = make_raw_tuple('D', 12);
    uint32_t slot = 0;
    ASSERT_TRUE(tp->insert_tuple(t, &slot));
    ASSERT_TRUE(tp->mark_delete(slot));

    Tuple out;
    EXPECT_FALSE(tp->get_tuple(slot, &out));
}

/**
 * @brief After update_tuple(), get_tuple() returns the new bytes.
 */
TEST(TablePageGetTuple, GetAfterUpdate) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    constexpr uint32_t SZ = 8;
    Tuple original = make_raw_tuple('A', SZ);
    uint32_t slot = 0;
    ASSERT_TRUE(tp->insert_tuple(original, &slot));

    Tuple replacement = make_raw_tuple('B', SZ);
    ASSERT_TRUE(tp->update_tuple(replacement, slot));

    Tuple out;
    ASSERT_TRUE(tp->get_tuple(slot, &out));
    EXPECT_EQ(out.get_length(), SZ);
    // Every byte should now be 'B'.
    for (uint32_t i = 0; i < SZ; ++i) {
        EXPECT_EQ(out.get_data()[i], 'B') << "Byte " << i << " differs";
    }
}

// ---------------------------------------------------------------------------
// Suite: TablePageDelete
// ---------------------------------------------------------------------------

/**
 * @brief mark_delete() on a valid slot returns true and is_deleted() becomes true.
 */
TEST(TablePageDelete, MarkDelete) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    Tuple t = make_raw_tuple('Z', 10);
    uint32_t slot = 0;
    ASSERT_TRUE(tp->insert_tuple(t, &slot));

    EXPECT_TRUE(tp->mark_delete(slot));
    EXPECT_TRUE(tp->is_deleted(slot));
}

/**
 * @brief Calling mark_delete() a second time on an already-deleted slot
 *        returns false (no double-delete).
 */
TEST(TablePageDelete, MarkDeleteAlreadyDeleted) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    Tuple t = make_raw_tuple('Z', 10);
    uint32_t slot = 0;
    ASSERT_TRUE(tp->insert_tuple(t, &slot));
    ASSERT_TRUE(tp->mark_delete(slot));

    // Second call: slot is already deleted.
    EXPECT_FALSE(tp->mark_delete(slot));
}

/**
 * @brief mark_delete() on an out-of-range slot returns false.
 */
TEST(TablePageDelete, MarkDeleteOOB) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    Tuple t = make_raw_tuple('Q', 10);
    uint32_t slot = 0;
    ASSERT_TRUE(tp->insert_tuple(t, &slot));

    EXPECT_FALSE(tp->mark_delete(99));
}

/**
 * @brief apply_delete() has the same effect as mark_delete(): is_deleted() is true.
 */
TEST(TablePageDelete, ApplyDelete) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    Tuple t = make_raw_tuple('P', 15);
    uint32_t slot = 0;
    ASSERT_TRUE(tp->insert_tuple(t, &slot));

    tp->apply_delete(slot);
    EXPECT_TRUE(tp->is_deleted(slot));
}

// ---------------------------------------------------------------------------
// Suite: TablePageUpdate
// ---------------------------------------------------------------------------

/**
 * @brief In-place update with the same byte length succeeds and changes the data.
 */
TEST(TablePageUpdate, UpdateSameSize) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    constexpr uint32_t SZ = 20;
    Tuple original = make_raw_tuple('A', SZ);
    uint32_t slot = 0;
    ASSERT_TRUE(tp->insert_tuple(original, &slot));

    Tuple replacement = make_raw_tuple('B', SZ);
    EXPECT_TRUE(tp->update_tuple(replacement, slot));

    Tuple out;
    ASSERT_TRUE(tp->get_tuple(slot, &out));
    for (uint32_t i = 0; i < SZ; ++i) {
        EXPECT_EQ(out.get_data()[i], 'B') << "Byte " << i << " differs";
    }
}

/**
 * @brief update_tuple() with a different size returns false (no partial write).
 */
TEST(TablePageUpdate, UpdateDifferentSize) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    Tuple original = make_raw_tuple('A', 10);
    uint32_t slot = 0;
    ASSERT_TRUE(tp->insert_tuple(original, &slot));

    // 11 bytes != 10 bytes: must be rejected.
    Tuple bigger = make_raw_tuple('B', 11);
    EXPECT_FALSE(tp->update_tuple(bigger, slot));
}

/**
 * @brief update_tuple() on a deleted slot returns false.
 */
TEST(TablePageUpdate, UpdateDeleted) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    constexpr uint32_t SZ = 8;
    Tuple original = make_raw_tuple('A', SZ);
    uint32_t slot = 0;
    ASSERT_TRUE(tp->insert_tuple(original, &slot));
    ASSERT_TRUE(tp->mark_delete(slot));

    Tuple replacement = make_raw_tuple('B', SZ);
    EXPECT_FALSE(tp->update_tuple(replacement, slot));
}

// ---------------------------------------------------------------------------
// Suite: TablePageIteration
// ---------------------------------------------------------------------------

/**
 * @brief On an empty page get_first_valid_tuple_index() returns UINT32_MAX.
 */
TEST(TablePageIteration, EmptyPage) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    EXPECT_EQ(tp->get_first_valid_tuple_index(), UINT32_MAX);
}

/**
 * @brief After inserting 3 tuples (none deleted) the first valid index is 0.
 */
TEST(TablePageIteration, FirstValidAfterInserts) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    for (int i = 0; i < 3; ++i) {
        Tuple t = make_raw_tuple(static_cast<char>('A' + i), 10);
        uint32_t slot = 0;
        ASSERT_TRUE(tp->insert_tuple(t, &slot));
    }

    EXPECT_EQ(tp->get_first_valid_tuple_index(), 0u);
}

/**
 * @brief Iteration skips deleted slots correctly.
 *
 * Insert 3 tuples at slots 0, 1, 2.
 *   - Delete slot 0: first valid becomes 1.
 *   - Delete slot 1: first valid becomes 2.
 *   - get_next_valid_tuple_index(2) returns UINT32_MAX (nothing after slot 2).
 */
TEST(TablePageIteration, NextValidSkipsDeleted) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    for (int i = 0; i < 3; ++i) {
        Tuple t = make_raw_tuple(static_cast<char>('A' + i), 10);
        uint32_t slot = 0;
        ASSERT_TRUE(tp->insert_tuple(t, &slot));
    }

    // Delete slot 0: first valid should advance to 1.
    ASSERT_TRUE(tp->mark_delete(0));
    EXPECT_EQ(tp->get_first_valid_tuple_index(), 1u);

    // Delete slot 1: first valid should advance to 2.
    ASSERT_TRUE(tp->mark_delete(1));
    EXPECT_EQ(tp->get_first_valid_tuple_index(), 2u);

    // No slot after 2 is valid.
    EXPECT_EQ(tp->get_next_valid_tuple_index(2), UINT32_MAX);
}

// ---------------------------------------------------------------------------
// Suite: TablePageRedoInsert
// ---------------------------------------------------------------------------

/**
 * @brief redo_insert_tuple() at slot_num == get_tuple_count() on a fresh,
 *        empty page inserts the tuple successfully and is readable back.
 */
TEST(TablePageRedoInsert, InsertsAtNextSlotOnEmptyPage) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    Tuple t = make_raw_tuple('R', 20);
    ASSERT_EQ(tp->get_tuple_count(), 0u);
    EXPECT_TRUE(tp->redo_insert_tuple(0, t));
    EXPECT_EQ(tp->get_tuple_count(), 1u);

    Tuple out;
    ASSERT_TRUE(tp->get_tuple(0, &out));
    EXPECT_EQ(out.get_length(), t.get_length());
    EXPECT_EQ(std::memcmp(out.get_data(), t.get_data(), t.get_length()), 0);
}

/**
 * @brief Calling redo_insert_tuple() again at an already-existing slot with
 *        the same tuple bytes is an idempotent no-op (still returns true,
 *        page content is unchanged).
 */
TEST(TablePageRedoInsert, IdempotentOnExistingSlot) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    Tuple t = make_raw_tuple('R', 20);
    ASSERT_TRUE(tp->redo_insert_tuple(0, t));

    const uint32_t count_before = tp->get_tuple_count();
    const uint32_t free_before = tp->get_free_space_remaining();

    // Re-apply the same WAL record: must be a true no-op.
    EXPECT_TRUE(tp->redo_insert_tuple(0, t));

    EXPECT_EQ(tp->get_tuple_count(), count_before);
    EXPECT_EQ(tp->get_free_space_remaining(), free_before);

    Tuple out;
    ASSERT_TRUE(tp->get_tuple(0, &out));
    EXPECT_EQ(std::memcmp(out.get_data(), t.get_data(), t.get_length()), 0);
}

/**
 * @brief redo_insert_tuple() with slot_num strictly greater than
 *        get_tuple_count() throws std::invalid_argument — this would mean
 *        an earlier slot on this page was never redone.
 */
TEST(TablePageRedoInsert, ThrowsOnGapAboveTupleCount) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    Tuple t = make_raw_tuple('R', 20);
    EXPECT_THROW(tp->redo_insert_tuple(1, t), std::invalid_argument);
}

/**
 * @brief A sequence of redo_insert_tuple() calls at slot 0, 1, 2 (each
 *        exactly matching get_tuple_count() at the time) builds up a
 *        3-row page correctly, readable back via get_tuple() for each slot.
 */
TEST(TablePageRedoInsert, SequentialRedoBuildsUpPage) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    for (uint32_t i = 0; i < 3; ++i) {
        Tuple t = make_raw_tuple(static_cast<char>('A' + i), 10);
        ASSERT_TRUE(tp->redo_insert_tuple(i, t));
    }
    EXPECT_EQ(tp->get_tuple_count(), 3u);

    for (uint32_t i = 0; i < 3; ++i) {
        Tuple out;
        ASSERT_TRUE(tp->get_tuple(i, &out));
        EXPECT_EQ(out.get_length(), 10u);
        EXPECT_EQ(out.get_data()[0], static_cast<char>('A' + i));
    }
}

/**
 * @brief redo_insert_tuple() returns false when there is genuinely not
 *        enough free space remaining for a fresh write at
 *        slot_num == get_tuple_count(), mirroring insert_tuple()'s same
 *        failure mode.
 */
TEST(TablePageRedoInsert, ReturnsFalseWhenPageFull) {
    std::unique_ptr<char[]> buf;
    TablePage* tp = make_page(1, INVALID_PAGE_ID, buf);

    // Fill the page with large tuples via the ordinary insert_tuple(), just
    // like TablePageInsert.InsertFull, until no more space remains.
    constexpr uint32_t TUPLE_BYTES = 100;
    uint32_t slot = 0;
    uint32_t inserted = 0;
    while (true) {
        Tuple t = make_raw_tuple('F', TUPLE_BYTES);
        if (!tp->insert_tuple(t, &slot)) {
            break;
        }
        ++inserted;
    }
    ASSERT_GT(inserted, 0u);

    // The next slot (== current tuple_count) cannot fit: redo must report
    // false rather than corrupt the page.
    Tuple overflow = make_raw_tuple('O', TUPLE_BYTES);
    EXPECT_FALSE(tp->redo_insert_tuple(tp->get_tuple_count(), overflow));
}
}  // namespace
