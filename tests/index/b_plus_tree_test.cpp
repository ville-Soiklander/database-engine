/**
 * @file b_plus_tree_test.cpp
 * @brief Integration tests for the BPlusTree public interface.
 *
 * Tests cover: empty-tree behavior, single-leaf operations, iterator
 * traversal, multi-leaf splits, redistribute/coalesce on remove, shrink
 * to single-leaf root, remove-all, and larger-scale scenarios.
 *
 * WHY a separate BPlusTreeTest fixture: each test needs a clean, isolated
 * on-disk B+Tree with its own DiskManager and BufferPoolManager so that
 * side-effects (dirty pages, residual page allocations) from one test
 * cannot affect another. The fixture handles temp-file creation and
 * teardown automatically.
 */

#include "index/b_plus_tree.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <numeric>
#include <string>
#include <vector>

#include "buffer/buffer_pool_manager.hpp"
#include "common/types.hpp"
#include "storage/disk_manager.hpp"

using namespace minidb;

// Concrete instantiation used in all tests.
using Tree = BPlusTree<int64_t, RID, std::less<int64_t>>;

namespace {

/// Running counter so concurrent test shards do not collide on filenames.
std::atomic<int> g_counter{0};

/// Helper: construct an RID from two integers (convenience for tests).
RID make_rid(page_id_t pid, uint32_t slot) { return RID{pid, slot}; }

/// Helper: construct an RID whose fields encode the key (deterministic).
RID rid_for(int64_t key) {
    return make_rid(static_cast<page_id_t>(key + 1),
                    static_cast<uint32_t>(key));
}


// ---------------------------------------------------------------------------
// Fixture
// ---------------------------------------------------------------------------

/**
 * @brief Test fixture for BPlusTree integration tests.
 *
 * SetUp() creates a unique temp file, a DiskManager on that file, and a
 * BufferPoolManager with 100 frames (large enough that the BPM never
 * becomes the bottleneck for any test). TearDown() destroys both managers
 * and removes the temp file (and its .wal companion if the DiskManager
 * created one).
 *
 * WHY pool_size=100: the tests need to exercise tree structures with many
 * leaf pages pinned simultaneously (e.g. during iterator traversal), so the
 * pool must be large enough to hold all pages created by the tree operations
 * without forcing eviction that could interfere with the test logic.
 */
class BPlusTreeTest : public ::testing::Test {
protected:
    static constexpr size_t kPoolSize = 100;

    void SetUp() override {
        const int id = g_counter.fetch_add(1);
        const ::testing::TestInfo* info =
            ::testing::UnitTest::GetInstance()->current_test_info();

        // Unique filename per test, so parallel shards never share a file.
        const std::string fname = std::string("minidb_bptree_test_") +
                                  info->name() + "_" + std::to_string(id) +
                                  ".minidb";

        db_path_ = std::filesystem::temp_directory_path() / fname;
        wal_path_ = db_path_;
        wal_path_ += ".wal";

        // Remove leftovers from a previous crashed run.
        std::filesystem::remove(db_path_);
        std::filesystem::remove(wal_path_);

        disk_manager_ = std::make_unique<DiskManager>(db_path_.string());
        bpm_ = std::make_unique<BufferPoolManager>(kPoolSize,
                                                   disk_manager_.get());
    }

    void TearDown() override {
        // Destroy BPM before DiskManager (BPM destructor flushes pages).
        bpm_.reset();
        disk_manager_.reset();

        std::error_code ec;
        std::filesystem::remove(db_path_, ec);
        std::filesystem::remove(wal_path_, ec);
    }

    /**
     * @brief Creates a tree with the given leaf and internal max sizes.
     *
     * @param leaf_max    Maximum entries per leaf page before a split.
     * @param internal_max Maximum entries per internal page before a split.
     * @return Unique-ptr to the constructed BPlusTree.
     */
    std::unique_ptr<Tree> make_tree(int leaf_max = 4, int internal_max = 4) {
        return std::make_unique<Tree>(
            "test_index", bpm_.get(), std::less<int64_t>{},
            leaf_max, internal_max);
    }

    std::filesystem::path db_path_;
    std::filesystem::path wal_path_;
    std::unique_ptr<DiskManager> disk_manager_;
    std::unique_ptr<BufferPoolManager> bpm_;
};

// ===========================================================================
// Empty-tree tests
// ===========================================================================

/// get_value on a completely empty tree must return false.
TEST_F(BPlusTreeTest, EmptyTree_GetValueReturnsFalse) {
    auto tree = make_tree();
    std::vector<RID> result;
    EXPECT_FALSE(tree->get_value(42, &result));
    EXPECT_TRUE(result.empty());
}

/// remove on an empty tree must return false (nothing to remove).
TEST_F(BPlusTreeTest, EmptyTree_RemoveReturnsFalse) {
    auto tree = make_tree();
    EXPECT_FALSE(tree->remove(1));
}

/// begin() on an empty tree must be is_end().
TEST_F(BPlusTreeTest, EmptyTree_BeginEqualsEnd) {
    auto tree = make_tree();
    auto it = tree->begin();
    EXPECT_TRUE(it.is_end());
}

/// A single insert into an empty tree must succeed (return true).
TEST_F(BPlusTreeTest, EmptyTree_InsertSucceeds) {
    auto tree = make_tree();
    EXPECT_TRUE(tree->insert(7, rid_for(7)));
}

// ===========================================================================
// Single-leaf (no split) tests
// ===========================================================================

/// Insert 3 keys into a leaf-only tree and verify each is found.
TEST_F(BPlusTreeTest, SingleLeaf_InsertAndGetValue) {
    auto tree = make_tree();
    ASSERT_TRUE(tree->insert(10, rid_for(10)));
    ASSERT_TRUE(tree->insert(20, rid_for(20)));
    ASSERT_TRUE(tree->insert(30, rid_for(30)));

    for (const int64_t key : {10, 20, 30}) {
        std::vector<RID> res;
        EXPECT_TRUE(tree->get_value(key, &res)) << "key=" << key;
        ASSERT_EQ(res.size(), 1u) << "key=" << key;
        EXPECT_EQ(res[0], rid_for(key)) << "key=" << key;
    }
}

/// get_value for a key never inserted must return false.
TEST_F(BPlusTreeTest, SingleLeaf_GetValueMissingKeyReturnsFalse) {
    auto tree = make_tree();
    ASSERT_TRUE(tree->insert(1, rid_for(1)));
    ASSERT_TRUE(tree->insert(2, rid_for(2)));

    std::vector<RID> res;
    EXPECT_FALSE(tree->get_value(99, &res));
    EXPECT_TRUE(res.empty());
}

/// Inserting the same key twice must return false on the second call.
TEST_F(BPlusTreeTest, SingleLeaf_DuplicateInsertReturnsFalse) {
    auto tree = make_tree();
    ASSERT_TRUE(tree->insert(5, rid_for(5)));
    EXPECT_FALSE(tree->insert(5, rid_for(5)));

    // Only one entry should exist for the key.
    std::vector<RID> res;
    EXPECT_TRUE(tree->get_value(5, &res));
    EXPECT_EQ(res.size(), 1u);
}

/// Insert 3, remove the middle, verify it is gone and the others remain.
TEST_F(BPlusTreeTest, SingleLeaf_Remove) {
    auto tree = make_tree();
    ASSERT_TRUE(tree->insert(10, rid_for(10)));
    ASSERT_TRUE(tree->insert(20, rid_for(20)));
    ASSERT_TRUE(tree->insert(30, rid_for(30)));

    EXPECT_TRUE(tree->remove(20));

    std::vector<RID> res;
    EXPECT_FALSE(tree->get_value(20, &res));

    res.clear();
    EXPECT_TRUE(tree->get_value(10, &res));
    res.clear();
    EXPECT_TRUE(tree->get_value(30, &res));
}

/// remove for a key that was never inserted must return false.
TEST_F(BPlusTreeTest, SingleLeaf_RemoveMissingReturnsFalse) {
    auto tree = make_tree();
    ASSERT_TRUE(tree->insert(1, rid_for(1)));
    EXPECT_FALSE(tree->remove(999));
}

// ===========================================================================
// Iterator over a single leaf
// ===========================================================================

/// Iterating a 3-entry single-leaf tree yields all entries in ascending order.
TEST_F(BPlusTreeTest, Iterator_SingleLeaf_TraversesAllEntries) {
    auto tree = make_tree();
    // Insert out of order to verify the iterator sorts them.
    ASSERT_TRUE(tree->insert(30, rid_for(30)));
    ASSERT_TRUE(tree->insert(10, rid_for(10)));
    ASSERT_TRUE(tree->insert(20, rid_for(20)));

    std::vector<int64_t> keys;
    for (auto it = tree->begin(); !it.is_end(); ++it) {
        keys.push_back((*it).first);
    }

    ASSERT_EQ(keys.size(), 3u);
    EXPECT_EQ(keys[0], 10);
    EXPECT_EQ(keys[1], 20);
    EXPECT_EQ(keys[2], 30);
}

/// begin(key) with key equal to an existing middle entry starts at that entry.
TEST_F(BPlusTreeTest, Iterator_BeginKey_StartsAtCorrectEntry) {
    auto tree = make_tree();
    ASSERT_TRUE(tree->insert(10, rid_for(10)));
    ASSERT_TRUE(tree->insert(20, rid_for(20)));
    ASSERT_TRUE(tree->insert(30, rid_for(30)));

    auto it = tree->begin(static_cast<int64_t>(20));
    ASSERT_FALSE(it.is_end());
    EXPECT_EQ((*it).first, 20);
    ++it;
    ASSERT_FALSE(it.is_end());
    EXPECT_EQ((*it).first, 30);
    ++it;
    EXPECT_TRUE(it.is_end());
}

// ===========================================================================
// Multi-leaf (with splits)
// ===========================================================================

/// Insert 20 keys sequentially; every key must be findable.
TEST_F(BPlusTreeTest, MultiLeaf_SequentialInsert_GetValue) {
    auto tree = make_tree();
    for (int64_t k = 0; k < 20; ++k) {
        ASSERT_TRUE(tree->insert(k, rid_for(k))) << "k=" << k;
    }
    for (int64_t k = 0; k < 20; ++k) {
        std::vector<RID> res;
        EXPECT_TRUE(tree->get_value(k, &res)) << "k=" << k;
        ASSERT_EQ(res.size(), 1u) << "k=" << k;
        EXPECT_EQ(res[0], rid_for(k)) << "k=" << k;
    }
}

/// Insert 20 keys in non-sequential order; every key must be findable.
TEST_F(BPlusTreeTest, MultiLeaf_RandomInsert_GetValue) {
    auto tree = make_tree();
    // Insert even keys first, then odd — exercises splits in a non-trivial order.
    for (int64_t k = 0; k < 20; k += 2) {
        ASSERT_TRUE(tree->insert(k, rid_for(k)));
    }
    for (int64_t k = 1; k < 20; k += 2) {
        ASSERT_TRUE(tree->insert(k, rid_for(k)));
    }
    for (int64_t k = 0; k < 20; ++k) {
        std::vector<RID> res;
        EXPECT_TRUE(tree->get_value(k, &res)) << "k=" << k;
        ASSERT_EQ(res.size(), 1u) << "k=" << k;
        EXPECT_EQ(res[0], rid_for(k)) << "k=" << k;
    }
}

/// After 20 sequential inserts, the iterator yields exactly those 20 keys
/// in strictly ascending order.
TEST_F(BPlusTreeTest, MultiLeaf_Iterator_AscendingOrder) {
    auto tree = make_tree();
    for (int64_t k = 0; k < 20; ++k) {
        ASSERT_TRUE(tree->insert(k, rid_for(k)));
    }

    std::vector<int64_t> keys;
    for (auto it = tree->begin(); !it.is_end(); ++it) {
        keys.push_back((*it).first);
    }

    ASSERT_EQ(keys.size(), 20u);
    for (size_t i = 0; i < keys.size(); ++i) {
        EXPECT_EQ(keys[i], static_cast<int64_t>(i));
    }
}

/// begin(10) on a tree with keys 0..19 yields exactly keys 10..19.
TEST_F(BPlusTreeTest, MultiLeaf_RangeScan_BeginKey) {
    auto tree = make_tree();
    for (int64_t k = 0; k < 20; ++k) {
        ASSERT_TRUE(tree->insert(k, rid_for(k)));
    }

    int64_t expected = 10;
    for (auto it = tree->begin(static_cast<int64_t>(10)); !it.is_end();
         ++it, ++expected) {
        EXPECT_EQ((*it).first, expected);
    }
    EXPECT_EQ(expected, 20) << "expected exactly 10 entries (10..19)";
}

/// begin(key) with key larger than every inserted key must be is_end().
TEST_F(BPlusTreeTest, MultiLeaf_BeginKeyBeyondAll_IsEnd) {
    auto tree = make_tree();
    for (int64_t k = 0; k < 20; ++k) {
        ASSERT_TRUE(tree->insert(k, rid_for(k)));
    }
    auto it = tree->begin(static_cast<int64_t>(100));
    EXPECT_TRUE(it.is_end());
}

/// begin(key) with key smaller than every inserted key is equivalent to begin().
TEST_F(BPlusTreeTest, MultiLeaf_BeginKeyBeforeAll_EqualsBegin) {
    auto tree = make_tree();
    for (int64_t k = 10; k < 30; ++k) {
        ASSERT_TRUE(tree->insert(k, rid_for(k)));
    }

    // begin(-1) should land on the smallest key (10).
    auto it = tree->begin(static_cast<int64_t>(-1));
    ASSERT_FALSE(it.is_end());
    EXPECT_EQ((*it).first, 10);
}

// ===========================================================================
// Remove with redistribution
// ===========================================================================

/// Fill two leaves then remove from the left leaf, triggering a borrow from
/// the right sibling. All remaining keys must still be findable.
TEST_F(BPlusTreeTest, Remove_RedistributeFromRightSibling) {
    // leaf_max=4: two leaves each get 4 entries after 8 inserts.
    auto tree = make_tree(/*leaf_max=*/4, /*internal_max=*/4);
    for (int64_t k = 0; k < 8; ++k) {
        ASSERT_TRUE(tree->insert(k, rid_for(k)));
    }
    // Remove two entries from the left leaf to trigger underflow → borrow.
    EXPECT_TRUE(tree->remove(0));
    EXPECT_TRUE(tree->remove(1));

    // All remaining keys (2..7) must still be found.
    for (int64_t k = 2; k < 8; ++k) {
        std::vector<RID> res;
        EXPECT_TRUE(tree->get_value(k, &res)) << "k=" << k;
        ASSERT_EQ(res.size(), 1u) << "k=" << k;
        EXPECT_EQ(res[0], rid_for(k)) << "k=" << k;
    }
    // Removed keys must not be found.
    for (int64_t k : {0, 1}) {
        std::vector<RID> res;
        EXPECT_FALSE(tree->get_value(k, &res)) << "k=" << k;
    }
}

/// Fill multiple leaves then remove from the right leaf to trigger a borrow
/// from the left sibling. All remaining keys must still be findable.
TEST_F(BPlusTreeTest, Remove_RedistributeFromLeftSibling) {
    auto tree = make_tree(/*leaf_max=*/4, /*internal_max=*/4);
    for (int64_t k = 0; k < 8; ++k) {
        ASSERT_TRUE(tree->insert(k, rid_for(k)));
    }
    // Remove entries from the right leaf to trigger underflow → borrow left.
    EXPECT_TRUE(tree->remove(6));
    EXPECT_TRUE(tree->remove(7));

    for (int64_t k = 0; k < 6; ++k) {
        std::vector<RID> res;
        EXPECT_TRUE(tree->get_value(k, &res)) << "k=" << k;
        ASSERT_EQ(res.size(), 1u) << "k=" << k;
        EXPECT_EQ(res[0], rid_for(k)) << "k=" << k;
    }
    for (int64_t k : {6, 7}) {
        std::vector<RID> res;
        EXPECT_FALSE(tree->get_value(k, &res)) << "k=" << k;
    }
}

// ===========================================================================
// Remove with coalescing
// ===========================================================================

/// Create two leaf pages then remove enough entries from one to force a merge.
/// All remaining keys must still be findable.
TEST_F(BPlusTreeTest, Remove_Coalesce_LeafPages) {
    auto tree = make_tree(/*leaf_max=*/4, /*internal_max=*/4);
    // 8 inserts → two leaves with 4 entries each.
    for (int64_t k = 0; k < 8; ++k) {
        ASSERT_TRUE(tree->insert(k, rid_for(k)));
    }
    // Remove 3 entries from the right leaf: 5, 6, 7
    // This leaves that leaf with 1 entry < min_size (2), forcing a coalesce.
    EXPECT_TRUE(tree->remove(5));
    EXPECT_TRUE(tree->remove(6));
    EXPECT_TRUE(tree->remove(7));

    for (int64_t k = 0; k < 5; ++k) {
        std::vector<RID> res;
        EXPECT_TRUE(tree->get_value(k, &res)) << "k=" << k;
        ASSERT_EQ(res.size(), 1u) << "k=" << k;
        EXPECT_EQ(res[0], rid_for(k)) << "k=" << k;
    }
}

/// Mirror image of Remove_Coalesce_LeafPages: force the LEFT leaf to underflow
/// so it must merge into its RIGHT sibling (instead of the right leaf merging
/// into the left). This exercises the opposite coalesce orientation, where the
/// surviving node is the right sibling and the separator key in the parent is
/// updated/removed accordingly.
TEST_F(BPlusTreeTest, Remove_Coalesce_LeafPages_MergeIntoRightSibling) {
    auto tree = make_tree(/*leaf_max=*/4, /*internal_max=*/4);
    // 8 inserts → two leaves with 4 entries each (keys 0..3 left, 4..7 right).
    for (int64_t k = 0; k < 8; ++k) {
        ASSERT_TRUE(tree->insert(k, rid_for(k)));
    }
    // Remove 3 entries from the LEFT leaf: 0, 1, 2.
    // This leaves that leaf with 1 entry < min_size (2), forcing a coalesce in
    // which the left leaf is merged into the right sibling.
    EXPECT_TRUE(tree->remove(0));
    EXPECT_TRUE(tree->remove(1));
    EXPECT_TRUE(tree->remove(2));

    // All remaining keys (3..7) must still be findable via a full tree descent.
    for (int64_t k = 3; k < 8; ++k) {
        std::vector<RID> res;
        EXPECT_TRUE(tree->get_value(k, &res)) << "k=" << k;
        ASSERT_EQ(res.size(), 1u) << "k=" << k;
        EXPECT_EQ(res[0], rid_for(k)) << "k=" << k;
    }
    // The removed keys must no longer be present.
    for (int64_t k : {0, 1, 2}) {
        std::vector<RID> res;
        EXPECT_FALSE(tree->get_value(k, &res)) << "k=" << k;
    }
}

/// Build a three-level tree (root + internal level + leaves), then remove
/// enough keys that an INTERNAL node underflows and must coalesce with a
/// sibling. This is the only test that targets the internal-node coalesce path
/// specifically (leaf coalesce is covered above).
///
/// WHY the cross-check between two access paths is the heart of this test:
/// when two internal nodes are merged, the parent's separator key for the
/// merged range must be pulled down into the surviving node in exactly the
/// right slot. If that separator key is wrong, the child pointers to the
/// right-hand subtree of the merged node become unreachable through a top-down
/// descent — get_value() would take the wrong branch and return false for a
/// key that is still physically in the tree. The leaf-level sibling chain,
/// however, is untouched by a bad separator, so the iterator (which walks
/// leaf-to-leaf via next-pointers) would STILL report that key as present.
/// Therefore the iterator set (leaf-chain traversal) and the get_value set
/// (root-to-leaf descent) must be identical; any divergence is precisely the
/// signature of a wrong separator key produced during internal coalesce.
TEST_F(BPlusTreeTest, Remove_Coalesce_InternalPages) {
    auto tree = make_tree(/*leaf_max=*/4, /*internal_max=*/4);

    // 40 sequential inserts with small node fan-out (4) force multiple leaf
    // splits, then internal splits, producing a root + internal level + leaves
    // (at least three levels).
    constexpr int64_t N = 40;
    for (int64_t k = 0; k < N; ++k) {
        ASSERT_TRUE(tree->insert(k, rid_for(k)));
    }

    // Remove a large contiguous block from the middle/low range. Deleting many
    // adjacent keys collapses whole leaves, which in turn shrinks their parent
    // internal nodes below min_size and forces internal-node coalescing (not
    // just leaf coalescing). We keep the high range (28..39) intact so that a
    // wrong separator key produced while merging internal nodes would strand
    // those still-present keys on an unreachable subtree.
    std::vector<int64_t> removed;
    for (int64_t k = 0; k < 28; ++k) {
        EXPECT_TRUE(tree->remove(k)) << "k=" << k;
        removed.push_back(k);
    }

    // Surviving keys: 28..39 must all be findable via a full tree descent.
    for (int64_t k = 28; k < N; ++k) {
        std::vector<RID> res;
        EXPECT_TRUE(tree->get_value(k, &res)) << "k=" << k;
        ASSERT_EQ(res.size(), 1u) << "k=" << k;
        EXPECT_EQ(res[0], rid_for(k)) << "k=" << k;
    }
    // Removed keys must no longer be present via descent.
    for (int64_t k : removed) {
        std::vector<RID> res;
        EXPECT_FALSE(tree->get_value(k, &res)) << "k=" << k;
    }

    // WHY: cross-check the two independent access paths (see test header). The
    // iterator walks the leaf sibling chain; get_value descends the tree from
    // the root through the internal nodes. A wrong separator key from internal
    // coalesce corrupts only the descent path, so these two views would diverge
    // exactly on the stranded keys. They must be identical.
    std::vector<int64_t> keys_via_iterator;
    for (auto it = tree->begin(); !it.is_end(); ++it) {
        keys_via_iterator.push_back((*it).first);
    }
    for (int64_t k : keys_via_iterator) {
        std::vector<RID> res;
        EXPECT_TRUE(tree->get_value(k, &res))
            << "key " << k << " is reachable via the leaf chain (iterator) but "
            << "NOT via top-down descent (get_value) — this is the signature "
            << "of a wrong separator key during internal-node coalesce";
    }
    // And the counts must match: iterator sees exactly the surviving keys.
    EXPECT_EQ(keys_via_iterator.size(), static_cast<size_t>(N - 28));

    // The iterator must also enumerate exactly keys 28..39 in ascending order.
    int64_t expected = 28;
    for (int64_t k : keys_via_iterator) {
        EXPECT_EQ(k, expected) << "iterator order/content mismatch";
        ++expected;
    }
}

/// Build a two-level tree (root + leaf children), then remove all but one
/// entry. The tree must shrink to a single-leaf root. get_value and the
/// iterator must still work correctly afterward.
TEST_F(BPlusTreeTest, Remove_ShrinkTree_InternalRootToLeafRoot) {
    auto tree = make_tree(/*leaf_max=*/4, /*internal_max=*/4);
    // Insert enough to force at least one split → at least a 2-level tree.
    for (int64_t k = 0; k < 10; ++k) {
        ASSERT_TRUE(tree->insert(k, rid_for(k)));
    }
    // Remove all keys except key 0, collapsing the tree to a single leaf root.
    for (int64_t k = 1; k < 10; ++k) {
        EXPECT_TRUE(tree->remove(k)) << "k=" << k;
    }

    // The one remaining key must still be findable.
    std::vector<RID> res;
    EXPECT_TRUE(tree->get_value(0, &res));
    ASSERT_EQ(res.size(), 1u);
    EXPECT_EQ(res[0], rid_for(0));

    // The iterator must yield exactly one entry.
    int count = 0;
    for (auto it = tree->begin(); !it.is_end(); ++it) {
        EXPECT_EQ((*it).first, 0);
        ++count;
    }
    EXPECT_EQ(count, 1);
}

// ===========================================================================
// Remove all entries
// ===========================================================================

/// Insert N keys, remove all of them, then verify the tree is empty:
/// get_value returns false and begin().is_end() is true. A subsequent
/// insert must succeed (the tree accepts new entries again).
TEST_F(BPlusTreeTest, Remove_AllEntries_TreeBecomesEmpty) {
    auto tree = make_tree();
    constexpr int N = 12;
    for (int64_t k = 0; k < N; ++k) {
        ASSERT_TRUE(tree->insert(k, rid_for(k)));
    }
    for (int64_t k = 0; k < N; ++k) {
        EXPECT_TRUE(tree->remove(k)) << "k=" << k;
    }

    // Tree must be empty.
    std::vector<RID> res;
    EXPECT_FALSE(tree->get_value(0, &res));
    EXPECT_TRUE(tree->begin().is_end());

    // Must accept new inserts after becoming empty.
    EXPECT_TRUE(tree->insert(42, rid_for(42)));
    res.clear();
    EXPECT_TRUE(tree->get_value(42, &res));
}

// ===========================================================================
// Larger-scale tests
// ===========================================================================

/**
 * @brief Insert 100 keys (shuffled), then iterate with begin()..end() and
 *        verify that exactly 100 entries appear in strictly ascending order.
 *
 * WHY shuffled: sequential inserts always split at the rightmost boundary;
 * a random order exercises more diverse split locations and separator-key
 * promotions, producing a more realistic tree structure.
 */
TEST_F(BPlusTreeTest, LargeScale_Insert100_IteratorCoversAll) {
    auto tree = make_tree(/*leaf_max=*/8, /*internal_max=*/8);

    // Build a shuffled sequence of 100 distinct keys.
    std::vector<int64_t> keys(100);
    std::iota(keys.begin(), keys.end(), 0);
    // WHY deterministic shuffle: reproducible failures are easier to debug.
    for (size_t i = keys.size() - 1; i > 0; --i) {
        const size_t j = static_cast<size_t>((i * 6364136223846793005ULL + 1442695040888963407ULL) % (i + 1));
        std::swap(keys[i], keys[j]);
    }

    for (int64_t k : keys) {
        ASSERT_TRUE(tree->insert(k, rid_for(k))) << "k=" << k;
    }

    int64_t expected = 0;
    int count = 0;
    for (auto it = tree->begin(); !it.is_end(); ++it, ++expected, ++count) {
        EXPECT_EQ((*it).first, expected);
        EXPECT_EQ((*it).second, rid_for(expected));
    }
    EXPECT_EQ(count, 100) << "iterator must yield exactly 100 entries";
}

/**
 * @brief Insert 100 keys, remove every even key, then verify:
 *        - all odd keys are still findable with correct RIDs,
 *        - all even keys are not found,
 *        - iteration yields exactly 50 keys (odd only) in ascending order.
 */
TEST_F(BPlusTreeTest, LargeScale_Insert100_Remove50_AllConsistent) {
    auto tree = make_tree(/*leaf_max=*/8, /*internal_max=*/8);

    for (int64_t k = 0; k < 100; ++k) {
        ASSERT_TRUE(tree->insert(k, rid_for(k)));
    }
    for (int64_t k = 0; k < 100; k += 2) {
        EXPECT_TRUE(tree->remove(k)) << "k=" << k;
    }

    // Odd keys must still be findable.
    for (int64_t k = 1; k < 100; k += 2) {
        std::vector<RID> res;
        EXPECT_TRUE(tree->get_value(k, &res)) << "k=" << k;
        ASSERT_EQ(res.size(), 1u) << "k=" << k;
        EXPECT_EQ(res[0], rid_for(k)) << "k=" << k;
    }
    // Even keys must not be found.
    for (int64_t k = 0; k < 100; k += 2) {
        std::vector<RID> res;
        EXPECT_FALSE(tree->get_value(k, &res)) << "k=" << k;
    }

    // Iterator must yield exactly 50 keys, all odd, in ascending order.
    int count = 0;
    int64_t expected_key = 1;
    for (auto it = tree->begin(); !it.is_end(); ++it, expected_key += 2, ++count) {
        EXPECT_EQ((*it).first, expected_key);
    }
    EXPECT_EQ(count, 50) << "iterator must yield exactly 50 entries";
}

// ===========================================================================
// get_root_page_id() / existing_root_page_id reopening
// ===========================================================================

/// A freshly constructed, never-inserted-into tree must report
/// get_root_page_id() == INVALID_PAGE_ID.
TEST_F(BPlusTreeTest, GetRootPageId_FreshTree_IsInvalid) {
    auto tree = make_tree();
    EXPECT_EQ(tree->get_root_page_id(), INVALID_PAGE_ID);
}

/// After at least one successful insert, get_root_page_id() must report a
/// valid (non-INVALID_PAGE_ID) page_id — the root leaf allocated lazily by
/// start_new_tree().
TEST_F(BPlusTreeTest, GetRootPageId_AfterInsert_IsValid) {
    auto tree = make_tree();
    ASSERT_TRUE(tree->insert(1, rid_for(1)));
    EXPECT_NE(tree->get_root_page_id(), INVALID_PAGE_ID);
}

/// Constructing a tree WITHOUT the trailing existing_root_page_id argument
/// must preserve the original "start empty, allocate lazily" behavior —
/// confirms the new defaulted parameter introduces no behavior change for
/// every pre-existing call site (all of which omit the argument).
TEST_F(BPlusTreeTest, GetRootPageId_DefaultConstruction_StartsEmptyThenAllocatesLazily) {
    auto tree = make_tree();
    // Before any insert: still empty, exactly like the pre-existing behavior.
    EXPECT_EQ(tree->get_root_page_id(), INVALID_PAGE_ID);

    ASSERT_TRUE(tree->insert(5, rid_for(5)));
    // After the first insert: a root leaf page must now exist.
    EXPECT_NE(tree->get_root_page_id(), INVALID_PAGE_ID);

    std::vector<RID> res;
    EXPECT_TRUE(tree->get_value(5, &res));
    ASSERT_EQ(res.size(), 1u);
    EXPECT_EQ(res[0], rid_for(5));
}

/**
 * @brief Core reopening scenario: a second, independent BPlusTree handle
 *        constructed with existing_root_page_id == tree_a's root must see
 *        every key inserted via tree_a, and must remain fully writable.
 *
 * WHY this simulates a restart: tree_a and tree_b are two distinct C++
 * objects, but they share the same BufferPoolManager/DiskManager — i.e. the
 * same underlying on-disk pages. This is exactly the situation after a
 * process restart, where the original BPlusTree object is gone (destructed)
 * but its pages are still durable on disk; Catalog::load_catalog() would
 * recreate the BPlusTree handle by passing the previously-persisted root
 * page_id as existing_root_page_id.
 */
TEST_F(BPlusTreeTest, Reopen_SecondHandle_SeesEntriesFromFirstHandle) {
    auto tree_a = make_tree(/*leaf_max=*/4, /*internal_max=*/4);
    for (int64_t k = 0; k < 3; ++k) {
        ASSERT_TRUE(tree_a->insert(k, rid_for(k)));
    }

    const page_id_t root_id = tree_a->get_root_page_id();
    ASSERT_NE(root_id, INVALID_PAGE_ID);

    // tree_b is an independent handle over the SAME buffer pool, reopened at
    // tree_a's root page_id — it must see tree_a's data without any of
    // tree_a's inserts having gone through it.
    Tree tree_b("test_index_reopened", bpm_.get(), std::less<int64_t>{},
                /*leaf_max_size=*/4, /*internal_max_size=*/4, root_id);

    EXPECT_EQ(tree_b.get_root_page_id(), root_id);

    for (int64_t k = 0; k < 3; ++k) {
        std::vector<RID> res;
        EXPECT_TRUE(tree_b.get_value(k, &res)) << "k=" << k;
        ASSERT_EQ(res.size(), 1u) << "k=" << k;
        EXPECT_EQ(res[0], rid_for(k)) << "k=" << k;
    }
}

/// The reopened handle (tree_b) must remain fully functional, not just
/// read-only: a brand-new key inserted via tree_b must be findable via
/// tree_b afterward.
TEST_F(BPlusTreeTest, Reopen_SecondHandle_RemainsWritable) {
    auto tree_a = make_tree(/*leaf_max=*/4, /*internal_max=*/4);
    for (int64_t k = 0; k < 3; ++k) {
        ASSERT_TRUE(tree_a->insert(k, rid_for(k)));
    }
    const page_id_t root_id = tree_a->get_root_page_id();

    Tree tree_b("test_index_reopened", bpm_.get(), std::less<int64_t>{},
                /*leaf_max_size=*/4, /*internal_max_size=*/4, root_id);

    // Insert a brand-new key through the reopened handle.
    ASSERT_TRUE(tree_b.insert(100, rid_for(100)));

    std::vector<RID> res;
    EXPECT_TRUE(tree_b.get_value(100, &res));
    ASSERT_EQ(res.size(), 1u);
    EXPECT_EQ(res[0], rid_for(100));

    // The pre-existing keys inserted via tree_a must still be findable too.
    for (int64_t k = 0; k < 3; ++k) {
        res.clear();
        EXPECT_TRUE(tree_b.get_value(k, &res)) << "k=" << k;
    }
}

/**
 * @brief Deep-tree variant: reopening must also work when the root is an
 *        INTERNAL page (i.e. at least one split has already promoted a
 *        separator key up past the original leaf root).
 *
 * leaf_max=4/internal_max=4 with 20 sequential inserts forces multiple leaf
 * splits (see MultiLeaf_SequentialInsert_GetValue above, which uses the same
 * sizing), guaranteeing the root is internal by the time we record its
 * page_id for reopening.
 */
TEST_F(BPlusTreeTest, Reopen_SecondHandle_WorksWithInternalRoot) {
    auto tree_a = make_tree(/*leaf_max=*/4, /*internal_max=*/4);
    for (int64_t k = 0; k < 20; ++k) {
        ASSERT_TRUE(tree_a->insert(k, rid_for(k)));
    }
    const page_id_t root_id = tree_a->get_root_page_id();
    ASSERT_NE(root_id, INVALID_PAGE_ID);

    Tree tree_b("test_index_reopened", bpm_.get(), std::less<int64_t>{},
                /*leaf_max_size=*/4, /*internal_max_size=*/4, root_id);

    // Spread checks across keys that necessarily live on different leaves
    // after multiple splits (0, 5, 10, 15, 19 cover the low/mid/high range).
    for (int64_t k : {0, 5, 10, 15, 19}) {
        std::vector<RID> res;
        EXPECT_TRUE(tree_b.get_value(k, &res)) << "k=" << k;
        ASSERT_EQ(res.size(), 1u) << "k=" << k;
        EXPECT_EQ(res[0], rid_for(k)) << "k=" << k;
    }

    // Every one of the 20 originally-inserted keys must be reachable.
    for (int64_t k = 0; k < 20; ++k) {
        std::vector<RID> res;
        EXPECT_TRUE(tree_b.get_value(k, &res)) << "k=" << k;
    }
}
}  // namespace
