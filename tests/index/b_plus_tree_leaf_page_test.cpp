#include "index/b_plus_tree_leaf_page.hpp"

#include <gtest/gtest.h>

#include <functional>

#include "buffer/page.hpp"
#include "common/types.hpp"

// This test file targets only BPlusTreeLeafPage's public, locked interface
// (see src/index/README.md and src/index/b_plus_tree_leaf_page.hpp).
// BPlusTreeLeafPage never calls BufferPoolManager - it is a pure overlay
// over a PAGE_SIZE-byte buffer - so tests use plain stack-allocated
// minidb::Page objects (Page's default constructor zero-initializes
// Page::data) instead of a DiskManager/BufferPoolManager fixture.

using namespace minidb;

namespace {

// Concrete instantiation used by table indexes (see README.md): int64_t
// keys, RID values, std::less<int64_t> ordering.
using LeafPage = BPlusTreeLeafPage<int64_t, RID, std::less<int64_t>>;

// Convenience helper: builds an RID from a single integer so test data is
// easy to read and to compare (page_id carries the "identity" of the value,
// slot_num is fixed at 0).
RID MakeRid(int32_t page_id) {
    return RID{page_id, /*slot_num=*/0};
}

}  // namespace

// init() must set every inherited BPlusTreePage header field, plus
// next_page_id_ = INVALID_PAGE_ID. Since leaf pages are reinterpret_cast
// onto a raw buffer (no constructor runs), init() is the only place these
// fields are established - this test checks all of them explicitly.
TEST(BPlusTreeLeafPageTest, InitSetsHeaderFields) {
    Page page;
    auto* leaf = reinterpret_cast<LeafPage*>(page.data);

    leaf->init(/*page_id=*/1, /*parent_id=*/INVALID_PAGE_ID, /*max_size=*/4);

    EXPECT_EQ(leaf->get_page_type(), IndexPageType::LEAF_PAGE);
    EXPECT_TRUE(leaf->is_leaf_page());
    EXPECT_EQ(leaf->get_size(), 0);
    EXPECT_EQ(leaf->get_max_size(), 4);
    EXPECT_EQ(leaf->get_parent_page_id(), INVALID_PAGE_ID);
    EXPECT_TRUE(leaf->is_root_page());
    EXPECT_EQ(leaf->get_page_id(), 1);
    EXPECT_EQ(leaf->get_next_page_id(), INVALID_PAGE_ID);
}

// init() with a non-root parent_id should be stored as-is (is_root_page()
// becomes false), exercising the other branch of the root/non-root check.
TEST(BPlusTreeLeafPageTest, InitWithParentIsNotRoot) {
    Page page;
    auto* leaf = reinterpret_cast<LeafPage*>(page.data);

    leaf->init(/*page_id=*/5, /*parent_id=*/2, /*max_size=*/4);

    EXPECT_EQ(leaf->get_parent_page_id(), 2);
    EXPECT_FALSE(leaf->is_root_page());
}

// get_next_page_id/set_next_page_id must round-trip: after init() the value
// is INVALID_PAGE_ID, and an explicit set must be reflected by a subsequent
// get.
TEST(BPlusTreeLeafPageTest, NextPageIdRoundTrips) {
    Page page;
    auto* leaf = reinterpret_cast<LeafPage*>(page.data);
    leaf->init(/*page_id=*/1, INVALID_PAGE_ID, /*max_size=*/4);

    EXPECT_EQ(leaf->get_next_page_id(), INVALID_PAGE_ID);

    leaf->set_next_page_id(7);
    EXPECT_EQ(leaf->get_next_page_id(), 7);

    leaf->set_next_page_id(INVALID_PAGE_ID);
    EXPECT_EQ(leaf->get_next_page_id(), INVALID_PAGE_ID);
}

// key_at/value_at/get_item must reflect the entries written by insert(), in
// ascending key order, for a simple in-order insertion sequence.
TEST(BPlusTreeLeafPageTest, KeyValueItemAccessorsAfterInserts) {
    Page page;
    auto* leaf = reinterpret_cast<LeafPage*>(page.data);
    leaf->init(/*page_id=*/1, INVALID_PAGE_ID, /*max_size=*/4);
    std::less<int64_t> cmp;

    EXPECT_EQ(leaf->insert(10, MakeRid(100), cmp), 1);
    EXPECT_EQ(leaf->insert(20, MakeRid(200), cmp), 2);
    EXPECT_EQ(leaf->insert(30, MakeRid(300), cmp), 3);

    ASSERT_EQ(leaf->get_size(), 3);

    EXPECT_EQ(leaf->key_at(0), 10);
    EXPECT_EQ(leaf->key_at(1), 20);
    EXPECT_EQ(leaf->key_at(2), 30);

    EXPECT_EQ(leaf->value_at(0), MakeRid(100));
    EXPECT_EQ(leaf->value_at(1), MakeRid(200));
    EXPECT_EQ(leaf->value_at(2), MakeRid(300));

    const auto& item1 = leaf->get_item(1);
    EXPECT_EQ(item1.first, 20);
    EXPECT_EQ(item1.second, MakeRid(200));
}

// key_index must behave as a "lower bound": smaller-than-all -> 0,
// larger-than-all -> get_size(), and an exact match -> that entry's index.
TEST(BPlusTreeLeafPageTest, KeyIndexLowerBoundCases) {
    Page page;
    auto* leaf = reinterpret_cast<LeafPage*>(page.data);
    leaf->init(/*page_id=*/1, INVALID_PAGE_ID, /*max_size=*/8);
    std::less<int64_t> cmp;

    leaf->insert(20, MakeRid(20), cmp);
    leaf->insert(40, MakeRid(40), cmp);
    leaf->insert(60, MakeRid(60), cmp);

    // Smaller than every key -> insertion point is index 0.
    EXPECT_EQ(leaf->key_index(10, cmp), 0);

    // Larger than every key -> insertion point is get_size().
    EXPECT_EQ(leaf->key_index(100, cmp), 3);

    // Exact match -> index of the matching entry.
    EXPECT_EQ(leaf->key_index(40, cmp), 1);

    // Between two existing keys -> index of the first key >= search key.
    EXPECT_EQ(leaf->key_index(50, cmp), 2);
}

// lookup must return true and write *result for a present key, and return
// false (leaving *result untouched) for an absent key.
TEST(BPlusTreeLeafPageTest, LookupFoundAndNotFound) {
    Page page;
    auto* leaf = reinterpret_cast<LeafPage*>(page.data);
    leaf->init(/*page_id=*/1, INVALID_PAGE_ID, /*max_size=*/8);
    std::less<int64_t> cmp;

    leaf->insert(5, MakeRid(50), cmp);
    leaf->insert(15, MakeRid(150), cmp);

    RID result{};
    EXPECT_TRUE(leaf->lookup(15, &result, cmp));
    EXPECT_EQ(result, MakeRid(150));

    // A sentinel value that must remain unchanged when lookup fails.
    RID sentinel = MakeRid(-1);
    RID not_found = sentinel;
    EXPECT_FALSE(leaf->lookup(999, &not_found, cmp));
    EXPECT_EQ(not_found, sentinel);
}

// insert must keep entries in ascending key order regardless of insertion
// order, and each call must return the new size.
TEST(BPlusTreeLeafPageTest, InsertMaintainsAscendingOrder) {
    Page page;
    auto* leaf = reinterpret_cast<LeafPage*>(page.data);
    leaf->init(/*page_id=*/1, INVALID_PAGE_ID, /*max_size=*/8);
    std::less<int64_t> cmp;

    // Insert out of order: 30, 10, 20.
    EXPECT_EQ(leaf->insert(30, MakeRid(30), cmp), 1);
    EXPECT_EQ(leaf->insert(10, MakeRid(10), cmp), 2);
    EXPECT_EQ(leaf->insert(20, MakeRid(20), cmp), 3);

    ASSERT_EQ(leaf->get_size(), 3);
    EXPECT_EQ(leaf->key_at(0), 10);
    EXPECT_EQ(leaf->key_at(1), 20);
    EXPECT_EQ(leaf->key_at(2), 30);

    EXPECT_EQ(leaf->value_at(0), MakeRid(10));
    EXPECT_EQ(leaf->value_at(1), MakeRid(20));
    EXPECT_EQ(leaf->value_at(2), MakeRid(30));
}

// remove on an existing key shifts subsequent entries left and shrinks the
// size; remove on a missing key returns false and leaves the page
// unchanged.
TEST(BPlusTreeLeafPageTest, RemoveExistingAndMissingKeys) {
    Page page;
    auto* leaf = reinterpret_cast<LeafPage*>(page.data);
    leaf->init(/*page_id=*/1, INVALID_PAGE_ID, /*max_size=*/8);
    std::less<int64_t> cmp;

    leaf->insert(10, MakeRid(10), cmp);
    leaf->insert(20, MakeRid(20), cmp);
    leaf->insert(30, MakeRid(30), cmp);

    // Removing a missing key must return false and not change the size or
    // existing entries.
    EXPECT_FALSE(leaf->remove(99, cmp));
    ASSERT_EQ(leaf->get_size(), 3);
    EXPECT_EQ(leaf->key_at(0), 10);
    EXPECT_EQ(leaf->key_at(1), 20);
    EXPECT_EQ(leaf->key_at(2), 30);

    // Removing the middle key must shift the right entry left by one.
    EXPECT_TRUE(leaf->remove(20, cmp));
    ASSERT_EQ(leaf->get_size(), 2);
    EXPECT_EQ(leaf->key_at(0), 10);
    EXPECT_EQ(leaf->key_at(1), 30);
    EXPECT_EQ(leaf->value_at(1), MakeRid(30));

    // The removed key must no longer be found.
    RID result{};
    EXPECT_FALSE(leaf->lookup(20, &result, cmp));
}

// move_half_to (even size): with 4 entries the split point is
// 4 / 2 = 2, so both this and recipient end up with 2 entries each.
// Verifies entry contents on both sides and the next_page_id splice.
TEST(BPlusTreeLeafPageTest, MoveHalfToEvenSizeSplitsEqually) {
    Page left_page;
    Page right_page;
    auto* left = reinterpret_cast<LeafPage*>(left_page.data);
    auto* right = reinterpret_cast<LeafPage*>(right_page.data);

    left->init(/*page_id=*/1, INVALID_PAGE_ID, /*max_size=*/4);
    right->init(/*page_id=*/2, INVALID_PAGE_ID, /*max_size=*/4);

    // Give `left` a pre-existing right sibling, to verify it gets spliced
    // out to `right` (the new recipient) by move_half_to.
    left->set_next_page_id(99);

    std::less<int64_t> cmp;
    left->insert(10, MakeRid(10), cmp);
    left->insert(20, MakeRid(20), cmp);
    left->insert(30, MakeRid(30), cmp);
    left->insert(40, MakeRid(40), cmp);

    left->move_half_to(right);

    // split_point = 4 / 2 = 2: left keeps indices [0, 2), right gets [2, 4).
    ASSERT_EQ(left->get_size(), 2);
    ASSERT_EQ(right->get_size(), 2);

    EXPECT_EQ(left->key_at(0), 10);
    EXPECT_EQ(left->key_at(1), 20);

    EXPECT_EQ(right->key_at(0), 30);
    EXPECT_EQ(right->key_at(1), 40);
    EXPECT_EQ(right->value_at(0), MakeRid(30));
    EXPECT_EQ(right->value_at(1), MakeRid(40));

    // next_page_id splice: right inherits left's old next_page_id (99),
    // and left now points at right.
    EXPECT_EQ(right->get_next_page_id(), 99);
    EXPECT_EQ(left->get_next_page_id(), right->get_page_id());
}

// move_half_to (odd size): with 5 entries the split point is
// 5 / 2 = 2 (integer division), so this/left keeps floor(5/2) = 2 entries
// and recipient/right receives ceil(5/2) = 3 entries - the larger half.
TEST(BPlusTreeLeafPageTest, MoveHalfToOddSizeGivesRecipientLargerHalf) {
    Page left_page;
    Page right_page;
    auto* left = reinterpret_cast<LeafPage*>(left_page.data);
    auto* right = reinterpret_cast<LeafPage*>(right_page.data);

    left->init(/*page_id=*/1, INVALID_PAGE_ID, /*max_size=*/5);
    right->init(/*page_id=*/2, INVALID_PAGE_ID, /*max_size=*/5);

    std::less<int64_t> cmp;
    left->insert(10, MakeRid(10), cmp);
    left->insert(20, MakeRid(20), cmp);
    left->insert(30, MakeRid(30), cmp);
    left->insert(40, MakeRid(40), cmp);
    left->insert(50, MakeRid(50), cmp);

    left->move_half_to(right);

    // split_point = 5 / 2 = 2: left keeps indices [0, 2) (2 entries),
    // right gets indices [2, 5) (3 entries) - the larger half.
    ASSERT_EQ(left->get_size(), 2);
    ASSERT_EQ(right->get_size(), 3);

    EXPECT_EQ(left->key_at(0), 10);
    EXPECT_EQ(left->key_at(1), 20);

    EXPECT_EQ(right->key_at(0), 30);
    EXPECT_EQ(right->key_at(1), 40);
    EXPECT_EQ(right->key_at(2), 50);

    // next_page_id splice still applies: right inherits left's previous
    // next_page_id (INVALID_PAGE_ID, since left had no sibling), and left
    // now points at right.
    EXPECT_EQ(right->get_next_page_id(), INVALID_PAGE_ID);
    EXPECT_EQ(left->get_next_page_id(), right->get_page_id());
}
