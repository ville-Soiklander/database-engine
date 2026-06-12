#include "buffer/lru_replacer.hpp"

#include <gtest/gtest.h>

#include <stdexcept>
#include <vector>

// This test file targets only lru_replacer.hpp's public, locked interface
// (see src/buffer/README.md). LRUReplacer is a purely in-memory data
// structure with no external resources, so no separate fixture or
// filesystem is needed - each test creates its own LRUReplacer instance as
// a local variable.

using namespace minidb;

// The constructor validates num_frames as a "real-world value" (CLAUDE.md):
// a 0-sized replacer could never contain a single evictable frame, so it is
// an invalid input.
TEST(LRUReplacerTest, ConstructorThrowsOnZeroFrames) {
    EXPECT_THROW(LRUReplacer(0), std::invalid_argument);
}

// A fresh replacer contains no evictable frames: size() is 0 and evict
// returns false without touching the output pointer at all. We set frame_id
// to a known value beforehand so we can verify that evict does not change it
// on a false return value.
TEST(LRUReplacerTest, EmptyReplacerEvictReturnsFalse) {
    LRUReplacer replacer(4);

    EXPECT_EQ(replacer.size(), 0u);

    frame_id_t frame_id = 42;
    EXPECT_FALSE(replacer.evict(&frame_id));

    // *frame_id must not change when evict returns false.
    EXPECT_EQ(frame_id, 42);
}

// unpin adds the frame to the evictable set. After a single unpin call,
// size() is 1, evict returns that frame_id, and size() drops back to 0 -
// the frame left the replacer's state as a result of the eviction.
TEST(LRUReplacerTest, UnpinAddsToEvictableSet) {
    LRUReplacer replacer(4);

    replacer.unpin(2);
    EXPECT_EQ(replacer.size(), 1u);

    frame_id_t frame_id = -1;
    EXPECT_TRUE(replacer.evict(&frame_id));
    EXPECT_EQ(frame_id, 2);

    EXPECT_EQ(replacer.size(), 0u);
}

// evict always selects from the LRU end: three unpin calls in the order
// 0, 1, 2 -> three evict calls return the same order (oldest first),
// because unpin always appends to the MRU end (back) and evict always
// removes from the LRU end (front).
TEST(LRUReplacerTest, EvictReturnsLRUOrder) {
    LRUReplacer replacer(4);

    replacer.unpin(0);
    replacer.unpin(1);
    replacer.unpin(2);

    frame_id_t frame_id = -1;

    ASSERT_TRUE(replacer.evict(&frame_id));
    EXPECT_EQ(frame_id, 0);

    ASSERT_TRUE(replacer.evict(&frame_id));
    EXPECT_EQ(frame_id, 1);

    ASSERT_TRUE(replacer.evict(&frame_id));
    EXPECT_EQ(frame_id, 2);
}

// pin removes the frame from the evictable set before evict can select it.
// unpin(1), unpin(2), pin(1) -> only frame 2 remains an evictable candidate.
TEST(LRUReplacerTest, PinRemovesFromEvictableSet) {
    LRUReplacer replacer(4);

    replacer.unpin(1);
    replacer.unpin(2);
    replacer.pin(1);

    EXPECT_EQ(replacer.size(), 1u);

    frame_id_t frame_id = -1;
    ASSERT_TRUE(replacer.evict(&frame_id));
    EXPECT_EQ(frame_id, 2);
}

// pin for a frame that has never been unpinned is an idempotent no-op:
// it does not crash the program and does not change the size() value.
TEST(LRUReplacerTest, PinOnNonEvictableFrameIsNoOp) {
    LRUReplacer replacer(4);

    EXPECT_EQ(replacer.size(), 0u);
    replacer.pin(5);
    EXPECT_EQ(replacer.size(), 0u);
}

// Calling unpin twice in a row for the same frame_id does not create a
// duplicate in lru_list_ - size() stays at 1, it does not rise to 2.
TEST(LRUReplacerTest, UnpinIdempotent) {
    LRUReplacer replacer(4);

    replacer.unpin(3);
    replacer.unpin(3);

    EXPECT_EQ(replacer.size(), 1u);
}

// Calling pin twice in a row (on the second call the frame is no longer
// evictable) is an idempotent no-op and does not crash the program -
// size() stays at 0.
TEST(LRUReplacerTest, PinIdempotent) {
    LRUReplacer replacer(4);

    replacer.unpin(3);
    replacer.pin(3);
    replacer.pin(3);

    EXPECT_EQ(replacer.size(), 0u);
}

// unpin on an already-evictable frame is a no-op, i.e. the frame does NOT
// move back to the MRU end. But if the frame is first pinned (removed from
// the list) and then unpinned again, it is reinserted at the MRU end as a
// fresh element. unpin(0), unpin(1), pin(0), unpin(0) -> the evict order is
// 1, 0 (1 was the oldest the whole time, 0 was reinserted as the most
// recent).
TEST(LRUReplacerTest, UnpinAfterPinReinsertsAtMRUEnd) {
    LRUReplacer replacer(4);

    replacer.unpin(0);
    replacer.unpin(1);
    replacer.pin(0);
    replacer.unpin(0);

    frame_id_t frame_id = -1;

    ASSERT_TRUE(replacer.evict(&frame_id));
    EXPECT_EQ(frame_id, 1);

    ASSERT_TRUE(replacer.evict(&frame_id));
    EXPECT_EQ(frame_id, 0);
}

// A broader sequence scenario: five frames are unpinned in the order
// 0..4, then frame 2 is pinned (removed from the middle of the list) and
// unpinned again (reinserted at the MRU end). The expected evict order is
// 0, 1, 3, 4, 2 - this verifies that a pin/unpin combination in the middle
// of the list does not break the relative order of the other elements or
// the frame_map_ iterators.
TEST(LRUReplacerTest, MixedSequenceMatchesExpectedOrder) {
    LRUReplacer replacer(5);

    replacer.unpin(0);
    replacer.unpin(1);
    replacer.unpin(2);
    replacer.unpin(3);
    replacer.unpin(4);

    replacer.pin(2);
    replacer.unpin(2);

    const std::vector<frame_id_t> expected = {0, 1, 3, 4, 2};

    for (const frame_id_t expected_frame : expected) {
        frame_id_t frame_id = -1;
        ASSERT_TRUE(replacer.evict(&frame_id));
        EXPECT_EQ(frame_id, expected_frame);
    }

    EXPECT_EQ(replacer.size(), 0u);
}
