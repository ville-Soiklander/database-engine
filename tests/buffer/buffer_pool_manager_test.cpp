#include "buffer/buffer_pool_manager.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/config.hpp"
#include "common/types.hpp"
#include "storage/disk_manager.hpp"

// This test file targets only the public, locked interface of
// buffer_pool_manager.hpp (see src/buffer/README.md). The implementation
// (buffer_pool_manager.cpp) and LRUReplacer (lru_replacer.cpp, whose
// public interface BufferPoolManager uses) were written in parallel
// agents - this file does not depend on, nor is it aware of, the
// internal details of either implementation.

using namespace minidb;

namespace {

// Running counter so that each test gets its own unique filename.
// WHY: gtest may run tests in parallel (e.g. --gtest_shuffle or
// multiple test binaries at the same time), so the test name alone
// may not be enough to guarantee that two runs don't point at the same file.
std::atomic<int> g_unique_counter{0};

/**
 * @brief Test fixture for BufferPoolManager's public interface.
 *
 * SetUp() prepares a unique, out-of-project file path
 * (std::filesystem::temp_directory_path()), creates a DiskManager and
 * a BufferPoolManager (pool_size = kDefaultPoolSize in most tests, so
 * that eviction can be triggered deterministically with a small number
 * of new_page/fetch_page calls). TearDown() cleans up both the main
 * .minidb file and its associated .wal log.
 */
class BufferPoolManagerTest : public ::testing::Test {
protected:
    // Small pool size so that all frames can be filled and eviction
    // is triggered after a few new_page calls.
    static constexpr size_t kDefaultPoolSize = 4;

    void SetUp() override {
        const int id = g_unique_counter.fetch_add(1);
        const ::testing::TestInfo* info =
            ::testing::UnitTest::GetInstance()->current_test_info();

        // The filename includes the test name (makes debugging easier if
        // a test leaves a leftover file) and a running number, so that
        // parallel test runs don't collide.
        const std::string filename = "minidb_buffer_pool_manager_test_" +
                                      std::string(info->name()) + "_" +
                                      std::to_string(id) + ".minidb";

        db_path_ = std::filesystem::temp_directory_path() / filename;
        wal_path_ = db_path_;
        wal_path_ += ".wal";

        // Ensure a clean starting state in case a previous run left
        // behind files with the same name (e.g. a crashed test).
        std::filesystem::remove(db_path_);
        std::filesystem::remove(wal_path_);

        disk_manager_ = std::make_unique<DiskManager>(db_path_.string());
        bpm_ = std::make_unique<BufferPoolManager>(kDefaultPoolSize, disk_manager_.get());
    }

    void TearDown() override {
        // Destroy BufferPoolManager before DiskManager, so that its
        // destructor's flush_all_pages call uses a still-alive
        // disk_manager_ (see the constructor ownership contract in
        // buffer_pool_manager.hpp).
        bpm_.reset();
        disk_manager_.reset();

        std::error_code ec;
        std::filesystem::remove(db_path_, ec);
        std::filesystem::remove(wal_path_, ec);
    }

    /**
     * @brief Writes the given string to the start of the page's data
     *        buffer and zeroes out the rest.
     *
     * WHY: in tests we want to write a recognizable "fingerprint" into
     * the page's data, so that we can later prove that the same data
     * survives between disk and memory (eviction, flush, reopen).
     */
    static void write_pattern(Page* page, const std::string& pattern) {
        std::memset(page->data, 0, PAGE_SIZE);
        std::memcpy(page->data, pattern.data(), pattern.size());
    }

    /**
     * @brief Reads the page page_id directly from disk using the given
     *        DiskManager and checks that the data starts with the given
     *        string.
     */
    static void expect_disk_pattern(DiskManager* dm, page_id_t page_id, const std::string& pattern) {
        std::vector<char> buf(PAGE_SIZE, 0);
        dm->read_page(page_id, buf.data());
        EXPECT_EQ(std::memcmp(buf.data(), pattern.data(), pattern.size()), 0);
    }

    std::filesystem::path db_path_;
    std::filesystem::path wal_path_;
    std::unique_ptr<DiskManager> disk_manager_;
    std::unique_ptr<BufferPoolManager> bpm_;
};

// The constructor validates pool_size as a "real-world value" (CLAUDE.md):
// a pool of size 0 could never hold a single page in memory, so it is an
// invalid input.
TEST_F(BufferPoolManagerTest, ConstructorThrowsOnZeroPoolSize) {
    EXPECT_THROW(BufferPoolManager(0, disk_manager_.get()), std::invalid_argument);
}

// disk_manager == nullptr would mean BufferPoolManager could never do
// disk I/O - this is an invalid input just like pool_size == 0.
TEST_F(BufferPoolManagerTest, ConstructorThrowsOnNullDiskManager) {
    EXPECT_THROW(BufferPoolManager(kDefaultPoolSize, nullptr), std::invalid_argument);
}

// get_pool_size returns the value given to the constructor unchanged.
TEST_F(BufferPoolManagerTest, GetPoolSizeReturnsConstructorValue) {
    EXPECT_EQ(bpm_->get_pool_size(), kDefaultPoolSize);
}

// new_page allocates a new page, returns a pinned pointer, and the page's
// page_id is a valid data page (>= 1, since page 0 is the meta page).
TEST_F(BufferPoolManagerTest, NewPageReturnsPinnedPageWithValidId) {
    Page* page = bpm_->new_page();

    ASSERT_NE(page, nullptr);
    EXPECT_NE(page->page_id, INVALID_PAGE_ID);
    EXPECT_GE(page->page_id, 1);
    EXPECT_EQ(page->pin_count, 1);
}

// fetch_page for a page that is already in memory (and not evicted)
// returns the same data and page_id - this is the basic job of the
// buffer pool: a frequently used page stays in memory and not every
// fetch causes disk I/O.
TEST_F(BufferPoolManagerTest, FetchPageReturnsSamePageFromCache) {
    Page* created = bpm_->new_page();
    ASSERT_NE(created, nullptr);
    const page_id_t id = created->page_id;

    write_pattern(created, "cached-page-data");
    ASSERT_TRUE(bpm_->unpin_page(id, false));

    Page* fetched = bpm_->fetch_page(id);
    ASSERT_NE(fetched, nullptr);

    EXPECT_EQ(fetched->page_id, id);
    EXPECT_EQ(std::memcmp(fetched->data, "cached-page-data", 17), 0);

    bpm_->unpin_page(id, false);
}

// Round-trip: write data to a page, mark it dirty and unpin it, fill the
// pool with other pages until the original frame is evicted (and thus
// flushed to disk), and prove that fetch_page returns the same data
// read back from disk.
TEST_F(BufferPoolManagerTest, WriteThenFetchAfterEvictionPersistsData) {
    Page* original = bpm_->new_page();
    ASSERT_NE(original, nullptr);
    const page_id_t original_id = original->page_id;

    const std::string pattern = "dirty-page-survives-eviction";
    write_pattern(original, pattern);

    // is_dirty = true: the page has changed since it was loaded -
    // the eviction logic must flush it to disk before reuse.
    ASSERT_TRUE(bpm_->unpin_page(original_id, true));

    // Fill the remaining frames (pool_size - 1 left) and unpin them
    // immediately, so they are evictable candidates in LRU order
    // before the original page... but since the original page was
    // unpinned FIRST, it is the oldest in LRU order and gets evicted
    // first once all frames are full and a new page is needed.
    for (size_t i = 0; i < kDefaultPoolSize; ++i) {
        Page* filler = bpm_->new_page();
        ASSERT_NE(filler, nullptr);
        ASSERT_TRUE(bpm_->unpin_page(filler->page_id, false));
    }

    // At this point the original page has been evicted (and its dirty
    // data flushed to disk), because it was the first unpinned page in
    // LRU order and the pool is now full of new pages.
    Page* refetched = bpm_->fetch_page(original_id);
    ASSERT_NE(refetched, nullptr);

    EXPECT_EQ(std::memcmp(refetched->data, pattern.data(), pattern.size()), 0);

    bpm_->unpin_page(original_id, false);
}

// If all frames are pinned (pin_count > 0) and there is no room in
// free_list_, both new_page and fetch_page (for a new page residing on
// disk) return nullptr - the buffer pool is full and no frame can be
// freed.
TEST_F(BufferPoolManagerTest, PoolFullAllPinnedFetchReturnsNullptr) {
    std::vector<page_id_t> pinned_ids;
    pinned_ids.reserve(kDefaultPoolSize);

    for (size_t i = 0; i < kDefaultPoolSize; ++i) {
        Page* page = bpm_->new_page();
        ASSERT_NE(page, nullptr);
        pinned_ids.push_back(page->page_id);
        // Not unpinned - all frames remain pinned.
    }

    // The pool is full of pinned pages - a new page does not fit in memory.
    EXPECT_EQ(bpm_->new_page(), nullptr);

    // The same applies to fetch_page for a page that is not in memory:
    // a new page must first be allocated directly on disk using
    // DiskManager, because BufferPoolManager cannot do so while the
    // pool is full.
    const page_id_t extra_id = disk_manager_->allocate_page();
    EXPECT_EQ(bpm_->fetch_page(extra_id), nullptr);

    // Cleanup: unpin everything so the destructor can flush cleanly.
    for (const page_id_t id : pinned_ids) {
        bpm_->unpin_page(id, false);
    }
}

// unpin_page for a page that was never fetched (not in page_table_)
// returns false - there is nothing to unpin.
TEST_F(BufferPoolManagerTest, UnpinNonExistentPageReturnsFalse) {
    EXPECT_FALSE(bpm_->unpin_page(999, false));
}

// A second unpin_page call for the same page without an intervening
// fetch_page/new_page returns false, because pin_count is already 0 -
// a logic error by the caller must not accidentally change the state
// twice.
TEST_F(BufferPoolManagerTest, UnpinAlreadyUnpinnedPageReturnsFalse) {
    Page* page = bpm_->new_page();
    ASSERT_NE(page, nullptr);
    const page_id_t id = page->page_id;

    EXPECT_TRUE(bpm_->unpin_page(id, false));
    EXPECT_FALSE(bpm_->unpin_page(id, false));
}

// The is_dirty flag is "sticky": once a page has been marked dirty
// (unpin_page(id, true)), a later unpin_page(id, false) does not clear
// the flag. We prove this indirectly: the page is evicted after the
// unpin_page(id, false) call, and if the flag had been incorrectly
// cleared, eviction would not flush the changed data to disk.
TEST_F(BufferPoolManagerTest, DirtyFlagIsStickyAcrossUnpinFalse) {
    Page* original = bpm_->new_page();
    ASSERT_NE(original, nullptr);
    const page_id_t original_id = original->page_id;

    const std::string pattern = "sticky-dirty-flag-data";
    write_pattern(original, pattern);

    // Mark as dirty.
    ASSERT_TRUE(bpm_->unpin_page(original_id, true));

    // Fetch again (pin_count 0 -> 1, replacer_->pin is called).
    Page* refetched = bpm_->fetch_page(original_id);
    ASSERT_NE(refetched, nullptr);
    // WHY NOLINT: the ASSERT_NE above returns from the test if refetched is
    // null, so it cannot be null here. The clang static analyzer does not model
    // GoogleTest's ASSERT_* early-return, so it wrongly treats refetched as
    // possibly-null when reading refetched->data. This is a false positive.
    // NOLINTNEXTLINE(clang-analyzer-unix.cstring.NullArg)
    EXPECT_EQ(std::memcmp(refetched->data, pattern.data(), pattern.size()), 0);

    // unpin_page(id, false): is_dirty == true must not be cleared here.
    ASSERT_TRUE(bpm_->unpin_page(original_id, false));

    // Fill the pool so that original_id gets evicted.
    for (size_t i = 0; i < kDefaultPoolSize; ++i) {
        Page* filler = bpm_->new_page();
        ASSERT_NE(filler, nullptr);
        ASSERT_TRUE(bpm_->unpin_page(filler->page_id, false));
    }

    // If is_dirty had been cleared by the unpin_page(id, false) call,
    // eviction would not have written the "sticky-dirty-flag-data"
    // content to disk, and the next fetch_page would instead read the
    // original empty (zeroed) data.
    Page* after_eviction = bpm_->fetch_page(original_id);
    ASSERT_NE(after_eviction, nullptr);
    EXPECT_EQ(std::memcmp(after_eviction->data, pattern.data(), pattern.size()), 0);

    bpm_->unpin_page(original_id, false);
}

// flush_page writes the page's current contents to disk regardless of
// pin_count and returns true. The data read back from disk matches the
// data that was written.
TEST_F(BufferPoolManagerTest, FlushPageWritesToDisk) {
    Page* page = bpm_->new_page();
    ASSERT_NE(page, nullptr);
    const page_id_t id = page->page_id;

    const std::string pattern = "flush-page-direct-write";
    write_pattern(page, pattern);

    // flush_page also works for a pinned page (pin_count == 1 here).
    EXPECT_TRUE(bpm_->flush_page(id));

    // Read the page directly using the same DiskManager instance that
    // BufferPoolManager uses - there must not be two DiskManagers on the
    // same file at the same time (see disk_manager.hpp).
    expect_disk_pattern(disk_manager_.get(), id, pattern);

    bpm_->unpin_page(id, false);
}

// flush_page for an unknown page_id (never in memory) returns false and
// performs no disk I/O.
TEST_F(BufferPoolManagerTest, FlushPageUnknownIdReturnsFalse) {
    EXPECT_FALSE(bpm_->flush_page(999));
}

// flush_all_pages flushes every dirty page currently in memory.
// Two pages are written and marked dirty, flush_all_pages writes both
// to disk, and both can be read back with the same DiskManager.
TEST_F(BufferPoolManagerTest, FlushAllPagesFlushesEveryDirtyPage) {
    Page* first = bpm_->new_page();
    ASSERT_NE(first, nullptr);
    const page_id_t first_id = first->page_id;
    const std::string first_pattern = "flush-all-first-page";
    write_pattern(first, first_pattern);

    Page* second = bpm_->new_page();
    ASSERT_NE(second, nullptr);
    const page_id_t second_id = second->page_id;
    const std::string second_pattern = "flush-all-second-page";
    write_pattern(second, second_pattern);

    ASSERT_TRUE(bpm_->unpin_page(first_id, true));
    ASSERT_TRUE(bpm_->unpin_page(second_id, true));

    bpm_->flush_all_pages();

    expect_disk_pattern(disk_manager_.get(), first_id, first_pattern);
    expect_disk_pattern(disk_manager_.get(), second_id, second_pattern);
}

// The destructor calls flush_all_pages: a written, dirty-marked page ends
// up on disk even if the caller does not explicitly call
// flush_page/flush_all_pages before destroying the BufferPoolManager.
TEST_F(BufferPoolManagerTest, DestructorFlushesDirtyPages) {
    Page* page = bpm_->new_page();
    ASSERT_NE(page, nullptr);
    const page_id_t id = page->page_id;

    const std::string pattern = "destructor-flush-on-shutdown";
    write_pattern(page, pattern);

    ASSERT_TRUE(bpm_->unpin_page(id, true));

    // Destroy BufferPoolManager - the destructor should flush the dirty
    // page to disk. disk_manager_ stays alive, so we can read the page
    // directly afterwards.
    bpm_.reset();

    expect_disk_pattern(disk_manager_.get(), id, pattern);
}

}  // namespace
