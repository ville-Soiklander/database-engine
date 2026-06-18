#include "index/b_plus_tree_internal_page.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

#include "buffer/buffer_pool_manager.hpp"
#include "common/config.hpp"
#include "common/types.hpp"
#include "index/b_plus_tree_page.hpp"
#include "storage/disk_manager.hpp"

// This test file targets only the public, locked interface of
// b_plus_tree_internal_page.hpp (see src/index/README.md). It follows the
// same temp-file BufferPoolManager fixture style as
// tests/buffer/buffer_pool_manager_test.cpp - a real BufferPoolManager is
// needed because move_half_to fetches "child" pages by page_id to update
// their parent_page_id.

using namespace minidb;

namespace {

// Running counter so that each test gets its own unique filename, the same
// way tests/buffer/buffer_pool_manager_test.cpp avoids collisions between
// parallel test runs.
std::atomic<int> g_unique_counter{0};

}  // namespace

using InternalPage = BPlusTreeInternalPage<int64_t, page_id_t, std::less<int64_t>>;

/**
 * @brief Test fixture providing a temp-file BufferPoolManager.
 *
 * SetUp() creates a unique, out-of-project database file (via
 * std::filesystem::temp_directory_path()) backed by a DiskManager and a
 * BufferPoolManager. TearDown() destroys both (in dependency order) and
 * removes the temp files.
 */
class BPlusTreeInternalPageTest : public ::testing::Test {
protected:
    static constexpr size_t kPoolSize = 16;

    void SetUp() override {
        const int id = g_unique_counter.fetch_add(1);
        const ::testing::TestInfo* info = ::testing::UnitTest::GetInstance()->current_test_info();

        const std::string filename = "minidb_internal_page_test_" + std::string(info->name()) +
                                      "_" + std::to_string(id) + ".minidb";

        db_path_ = std::filesystem::temp_directory_path() / filename;
        wal_path_ = db_path_;
        wal_path_ += ".wal";

        std::filesystem::remove(db_path_);
        std::filesystem::remove(wal_path_);

        disk_manager_ = std::make_unique<DiskManager>(db_path_.string());
        bpm_ = std::make_unique<BufferPoolManager>(kPoolSize, disk_manager_.get());
    }

    void TearDown() override {
        bpm_.reset();
        disk_manager_.reset();

        std::error_code ec;
        std::filesystem::remove(db_path_, ec);
        std::filesystem::remove(wal_path_, ec);
    }

    /**
     * @brief Allocates and initializes a new internal page via the
     *        BufferPoolManager, then immediately unpins it.
     *
     * @param parent_id Parent page_id to pass to init().
     * @param max_size Max size to pass to init().
     * @return The page_id of the newly created, initialized internal page.
     */
    page_id_t make_internal_page(page_id_t parent_id, int max_size) {
        Page* page = bpm_->new_page();
        const page_id_t new_id = page->page_id;
        auto* internal = reinterpret_cast<InternalPage*>(page->data);
        internal->init(new_id, parent_id, max_size);
        bpm_->unpin_page(new_id, /*is_dirty=*/true);
        return new_id;
    }

    /**
     * @brief Allocates a plain "child" page (not itself a B+Tree page,
     *        just something with a valid page_id) for use as a value in
     *        an internal page's value_array_, and as a target for
     *        move_half_to's parent_page_id updates.
     *
     * @return The page_id of the newly created page.
     */
    page_id_t make_child_page() {
        Page* page = bpm_->new_page();
        const page_id_t new_id = page->page_id;
        // Initialize as an (empty) internal page too, so get_parent_page_id
        // is well-defined after init() - move_half_to only needs the
        // BPlusTreePage header fields to be valid.
        auto* internal = reinterpret_cast<InternalPage*>(page->data);
        internal->init(new_id, INVALID_PAGE_ID, 4);
        bpm_->unpin_page(new_id, /*is_dirty=*/true);
        return new_id;
    }

    std::filesystem::path db_path_;
    std::filesystem::path wal_path_;
    std::unique_ptr<DiskManager> disk_manager_;
    std::unique_ptr<BufferPoolManager> bpm_;
};

// init() must set every inherited BPlusTreePage header field explicitly
// (page_type_, size_, max_size_, parent_page_id_, page_id_), since no
// constructor runs on a reinterpret_cast-ed buffer.
TEST_F(BPlusTreeInternalPageTest, InitSetsHeaderFields) {
    const page_id_t parent_id = 42;
    const page_id_t page_id = make_internal_page(parent_id, 5);

    Page* page = bpm_->fetch_page(page_id);
    auto* internal = reinterpret_cast<InternalPage*>(page->data);

    EXPECT_EQ(internal->get_page_type(), IndexPageType::INTERNAL_PAGE);
    EXPECT_FALSE(internal->is_leaf_page());
    EXPECT_EQ(internal->get_size(), 0);
    EXPECT_EQ(internal->get_max_size(), 5);
    EXPECT_EQ(internal->get_parent_page_id(), parent_id);
    EXPECT_EQ(internal->get_page_id(), page_id);

    bpm_->unpin_page(page_id, false);
}

// key_at/set_key_at and value_at/set_value_at round-trip values at
// arbitrary indices (independent of get_size(), since these are raw array
// accessors).
TEST_F(BPlusTreeInternalPageTest, KeyAndValueAccessorsRoundTrip) {
    const page_id_t page_id = make_internal_page(INVALID_PAGE_ID, 5);
    Page* page = bpm_->fetch_page(page_id);
    auto* internal = reinterpret_cast<InternalPage*>(page->data);

    internal->set_size(3);
    internal->set_key_at(1, 100);
    internal->set_key_at(2, 200);
    internal->set_value_at(0, 10);
    internal->set_value_at(1, 11);
    internal->set_value_at(2, 12);

    EXPECT_EQ(internal->key_at(1), 100);
    EXPECT_EQ(internal->key_at(2), 200);
    EXPECT_EQ(internal->value_at(0), 10);
    EXPECT_EQ(internal->value_at(1), 11);
    EXPECT_EQ(internal->value_at(2), 12);

    bpm_->unpin_page(page_id, true);
}

// value_index finds the index of an existing value and returns -1 for a
// value that is not present among the first get_size() entries.
TEST_F(BPlusTreeInternalPageTest, ValueIndexFindsOrReturnsMinusOne) {
    const page_id_t page_id = make_internal_page(INVALID_PAGE_ID, 5);
    Page* page = bpm_->fetch_page(page_id);
    auto* internal = reinterpret_cast<InternalPage*>(page->data);

    internal->set_size(3);
    internal->set_value_at(0, 10);
    internal->set_value_at(1, 11);
    internal->set_value_at(2, 12);

    EXPECT_EQ(internal->value_index(10), 0);
    EXPECT_EQ(internal->value_index(11), 1);
    EXPECT_EQ(internal->value_index(12), 2);
    EXPECT_EQ(internal->value_index(999), -1);

    bpm_->unpin_page(page_id, true);
}

// lookup() routing: with get_size() == 1, there are no meaningful keys
// (only the index-0 sentinel) - lookup must always return value_at(0)
// regardless of the search key.
TEST_F(BPlusTreeInternalPageTest, LookupSizeOneAlwaysReturnsFirstChild) {
    const page_id_t page_id = make_internal_page(INVALID_PAGE_ID, 5);
    Page* page = bpm_->fetch_page(page_id);
    auto* internal = reinterpret_cast<InternalPage*>(page->data);

    internal->set_size(1);
    internal->set_value_at(0, 100);

    std::less<int64_t> cmp;
    EXPECT_EQ(internal->lookup(-1000, cmp), 100);
    EXPECT_EQ(internal->lookup(0, cmp), 100);
    EXPECT_EQ(internal->lookup(1000, cmp), 100);

    bpm_->unpin_page(page_id, true);
}

// lookup() routing across a page with several separator keys:
//   children: [c0] k1=10 [c1] k2=20 [c2] k3=30 [c3]
// - key < key_at(1)        -> value_at(0)
// - key_at(i) <= key < key_at(i+1) -> value_at(i)
// - key >= key_at(N-1)     -> value_at(N-1)
TEST_F(BPlusTreeInternalPageTest, LookupRoutesToCorrectChild) {
    const page_id_t page_id = make_internal_page(INVALID_PAGE_ID, 5);
    Page* page = bpm_->fetch_page(page_id);
    auto* internal = reinterpret_cast<InternalPage*>(page->data);

    internal->set_size(4);
    internal->set_value_at(0, 100);
    internal->set_value_at(1, 101);
    internal->set_value_at(2, 102);
    internal->set_value_at(3, 103);
    internal->set_key_at(1, 10);
    internal->set_key_at(2, 20);
    internal->set_key_at(3, 30);

    std::less<int64_t> cmp;

    // key < key_at(1) -> child_0
    EXPECT_EQ(internal->lookup(5, cmp), 100);
    EXPECT_EQ(internal->lookup(9, cmp), 100);

    // key_at(1) <= key < key_at(2) -> child_1
    EXPECT_EQ(internal->lookup(10, cmp), 101);
    EXPECT_EQ(internal->lookup(15, cmp), 101);
    EXPECT_EQ(internal->lookup(19, cmp), 101);

    // key_at(2) <= key < key_at(3) -> child_2
    EXPECT_EQ(internal->lookup(20, cmp), 102);
    EXPECT_EQ(internal->lookup(25, cmp), 102);
    EXPECT_EQ(internal->lookup(29, cmp), 102);

    // key >= key_at(3) -> child_3 (rightmost)
    EXPECT_EQ(internal->lookup(30, cmp), 103);
    EXPECT_EQ(internal->lookup(1000, cmp), 103);

    bpm_->unpin_page(page_id, true);
}

// populate_new_root produces get_size() == 2, with value_at(0) ==
// old_value, value_at(1) == new_value, and key_at(1) == new_key.
TEST_F(BPlusTreeInternalPageTest, PopulateNewRoot) {
    const page_id_t page_id = make_internal_page(INVALID_PAGE_ID, 5);
    Page* page = bpm_->fetch_page(page_id);
    auto* internal = reinterpret_cast<InternalPage*>(page->data);

    internal->populate_new_root(/*old_value=*/77, /*new_key=*/500, /*new_value=*/88);

    EXPECT_EQ(internal->get_size(), 2);
    EXPECT_EQ(internal->value_at(0), 77);
    EXPECT_EQ(internal->value_at(1), 88);
    EXPECT_EQ(internal->key_at(1), 500);

    bpm_->unpin_page(page_id, true);
}

// insert_node_after shifts subsequent entries right and inserts the new
// (key, value) pair immediately after old_value's position, returning the
// new size.
TEST_F(BPlusTreeInternalPageTest, InsertNodeAfterShiftsAndInserts) {
    const page_id_t page_id = make_internal_page(INVALID_PAGE_ID, 10);
    Page* page = bpm_->fetch_page(page_id);
    auto* internal = reinterpret_cast<InternalPage*>(page->data);

    // Start with: [c0] k1=10 [c1] k2=20 [c2]
    internal->set_size(3);
    internal->set_value_at(0, 100);
    internal->set_value_at(1, 101);
    internal->set_value_at(2, 102);
    internal->set_key_at(1, 10);
    internal->set_key_at(2, 20);

    // Insert (k=15, v=999) after value 101 (index 1).
    const int new_size = internal->insert_node_after(/*old_value=*/101, /*new_key=*/15,
                                                       /*new_value=*/999);

    EXPECT_EQ(new_size, 4);
    EXPECT_EQ(internal->get_size(), 4);

    // Expected: [c0] k1=10 [c1] k=15 [new] k2=20 [c2]
    EXPECT_EQ(internal->value_at(0), 100);
    EXPECT_EQ(internal->key_at(1), 10);
    EXPECT_EQ(internal->value_at(1), 101);
    EXPECT_EQ(internal->key_at(2), 15);
    EXPECT_EQ(internal->value_at(2), 999);
    EXPECT_EQ(internal->key_at(3), 20);
    EXPECT_EQ(internal->value_at(3), 102);

    bpm_->unpin_page(page_id, true);
}

// remove(index) shifts subsequent entries left and decrements get_size().
TEST_F(BPlusTreeInternalPageTest, RemoveShiftsLeftAndDecrementsSize) {
    const page_id_t page_id = make_internal_page(INVALID_PAGE_ID, 10);
    Page* page = bpm_->fetch_page(page_id);
    auto* internal = reinterpret_cast<InternalPage*>(page->data);

    // [c0] k1=10 [c1] k2=20 [c2] k3=30 [c3]
    internal->set_size(4);
    internal->set_value_at(0, 100);
    internal->set_value_at(1, 101);
    internal->set_value_at(2, 102);
    internal->set_value_at(3, 103);
    internal->set_key_at(1, 10);
    internal->set_key_at(2, 20);
    internal->set_key_at(3, 30);

    // Remove index 1 (key=10, value=101).
    internal->remove(1);

    EXPECT_EQ(internal->get_size(), 3);
    // Expected: [c0] k2=20 [c2] k3=30 [c3]
    EXPECT_EQ(internal->value_at(0), 100);
    EXPECT_EQ(internal->key_at(1), 20);
    EXPECT_EQ(internal->value_at(1), 102);
    EXPECT_EQ(internal->key_at(2), 30);
    EXPECT_EQ(internal->value_at(2), 103);

    bpm_->unpin_page(page_id, true);
}

// move_half_to with an EVEN get_size(): both halves are equal, recipient
// gets indices [size/2, size). Also verifies that every moved child's
// parent_page_id is updated to point at the recipient.
TEST_F(BPlusTreeInternalPageTest, MoveHalfToEvenSizeSplitsEvenly) {
    const page_id_t left_id = make_internal_page(INVALID_PAGE_ID, 10);
    const page_id_t right_id = make_internal_page(INVALID_PAGE_ID, 10);

    // Four "child" pages, used as value_array_ entries so move_half_to can
    // fetch them and update their parent_page_id.
    const page_id_t child0 = make_child_page();
    const page_id_t child1 = make_child_page();
    const page_id_t child2 = make_child_page();
    const page_id_t child3 = make_child_page();

    Page* left_page = bpm_->fetch_page(left_id);
    auto* left = reinterpret_cast<InternalPage*>(left_page->data);

    // [child0] k1=10 [child1] k2=20 [child2] k3=30 [child3]  (size == 4)
    left->set_size(4);
    left->set_value_at(0, child0);
    left->set_value_at(1, child1);
    left->set_value_at(2, child2);
    left->set_value_at(3, child3);
    left->set_key_at(1, 10);
    left->set_key_at(2, 20);
    left->set_key_at(3, 30);

    Page* right_page = bpm_->fetch_page(right_id);
    auto* right = reinterpret_cast<InternalPage*>(right_page->data);

    // size == 4, split_point == 4/2 == 2: indices [2, 4) move to recipient.
    left->move_half_to(right, bpm_.get());

    EXPECT_EQ(left->get_size(), 2);
    EXPECT_EQ(right->get_size(), 2);

    // Left keeps indices [0, 2): [child0] k1=10 [child1]
    EXPECT_EQ(left->value_at(0), child0);
    EXPECT_EQ(left->value_at(1), child1);
    EXPECT_EQ(left->key_at(1), 10);

    // Right receives indices [2, 4), re-based to [0, 2):
    // [child2] k=30 (was key_at(3)) [child3]
    // Note: key_at(0) on the recipient is the moved key_array_[2], which
    // was the unused-sentinel slot's *new* position - per the index-0-key
    // convention this slot remains a sentinel on the recipient too, but
    // its raw value is whatever key_array_[2] held (key2 == 20 in this
    // setup, carried over verbatim by the move).
    EXPECT_EQ(right->value_at(0), child2);
    EXPECT_EQ(right->value_at(1), child3);
    EXPECT_EQ(right->key_at(1), 30);

    bpm_->unpin_page(left_id, true);
    bpm_->unpin_page(right_id, true);

    // Verify moved children's parent_page_id was updated to right_id.
    for (const page_id_t child_id : {child2, child3}) {
        Page* child_page = bpm_->fetch_page(child_id);
        auto* child = reinterpret_cast<BPlusTreePage*>(child_page->data);
        EXPECT_EQ(child->get_parent_page_id(), right_id);
        bpm_->unpin_page(child_id, false);
    }

    // Children that stayed on `left` must NOT have been touched.
    for (const page_id_t child_id : {child0, child1}) {
        Page* child_page = bpm_->fetch_page(child_id);
        auto* child = reinterpret_cast<BPlusTreePage*>(child_page->data);
        EXPECT_EQ(child->get_parent_page_id(), INVALID_PAGE_ID);
        bpm_->unpin_page(child_id, false);
    }
}

// move_half_to with an ODD get_size(): per the resolved split-point
// formula [size/2, size), the recipient (right) receives ceil(N/2)
// entries and `this` (left) keeps floor(N/2).
TEST_F(BPlusTreeInternalPageTest, MoveHalfToOddSizeRecipientGetsLargerHalf) {
    const page_id_t left_id = make_internal_page(INVALID_PAGE_ID, 10);
    const page_id_t right_id = make_internal_page(INVALID_PAGE_ID, 10);

    const page_id_t child0 = make_child_page();
    const page_id_t child1 = make_child_page();
    const page_id_t child2 = make_child_page();

    Page* left_page = bpm_->fetch_page(left_id);
    auto* left = reinterpret_cast<InternalPage*>(left_page->data);

    // [child0] k1=10 [child1] k2=20 [child2]  (size == 3)
    left->set_size(3);
    left->set_value_at(0, child0);
    left->set_value_at(1, child1);
    left->set_value_at(2, child2);
    left->set_key_at(1, 10);
    left->set_key_at(2, 20);

    Page* right_page = bpm_->fetch_page(right_id);
    auto* right = reinterpret_cast<InternalPage*>(right_page->data);

    // size == 3, split_point == 3/2 == 1: indices [1, 3) (2 entries) move
    // to recipient, index [0, 1) (1 entry) stays on `this`.
    left->move_half_to(right, bpm_.get());

    EXPECT_EQ(left->get_size(), 1);   // floor(3/2) == 1
    EXPECT_EQ(right->get_size(), 2);  // ceil(3/2) == 2

    // Left keeps index [0, 1): just [child0].
    EXPECT_EQ(left->value_at(0), child0);

    // Right receives indices [1, 3), re-based to [0, 2):
    // [child1] k=20 (was key_at(2)) [child2]
    EXPECT_EQ(right->value_at(0), child1);
    EXPECT_EQ(right->value_at(1), child2);
    EXPECT_EQ(right->key_at(1), 20);

    bpm_->unpin_page(left_id, true);
    bpm_->unpin_page(right_id, true);

    // child1 and child2 moved to `right`; child0 stayed on `left`.
    for (const page_id_t child_id : {child1, child2}) {
        Page* child_page = bpm_->fetch_page(child_id);
        auto* child = reinterpret_cast<BPlusTreePage*>(child_page->data);
        EXPECT_EQ(child->get_parent_page_id(), right_id);
        bpm_->unpin_page(child_id, false);
    }

    Page* child0_page = bpm_->fetch_page(child0);
    auto* child0_tree_page = reinterpret_cast<BPlusTreePage*>(child0_page->data);
    EXPECT_EQ(child0_tree_page->get_parent_page_id(), INVALID_PAGE_ID);
    bpm_->unpin_page(child0, false);
}
