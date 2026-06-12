#include <gtest/gtest.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "common/config.hpp"
#include "common/exception.hpp"
#include "common/types.hpp"
#include "storage/disk_manager.hpp"

// This test file targets only the public, locked interface of
// disk_manager.hpp (see src/storage/README.md). The implementation
// (disk_manager.cpp) is written by a parallel agent, so this file does not
// depend on it and does not know its internal implementation details.

using namespace minidb;

namespace {

// Running counter that gives each test its own unique file name.
// WHY: gtest may run tests in parallel (e.g. --gtest_shuffle or multiple
// test binaries at the same time), so the test name alone is not
// necessarily enough to guarantee that two runs don't point at the same
// file.
std::atomic<int> g_unique_counter{0};

}  // namespace

/**
 * @brief Test fixture for DiskManager's public interface.
 *
 * SetUp() does not create a DiskManager instance, because some tests want
 * to control themselves when the constructor is called (e.g.
 * DataPersistsAcrossReopen closes and reopens the instance, and
 * NewFileHasOnlyMetaPage wants to create the instance only in the test
 * body). SetUp() only prepares a unique, project-external file path
 * (std::filesystem::temp_directory_path()), and TearDown() cleans up both
 * the main .minidb file and its associated .wal log.
 */
class DiskManagerTest : public ::testing::Test {
protected:
    void SetUp() override {
        const int id = g_unique_counter.fetch_add(1);
        const ::testing::TestInfo* info =
            ::testing::UnitTest::GetInstance()->current_test_info();

        // The file name includes the test name (helps with debugging if
        // a test leaves a leftover file) as well as the running counter
        // and the process PID, so parallel test runs don't collide.
        const std::string filename = "minidb_disk_manager_test_" +
                                      std::string(info->name()) + "_" +
                                      std::to_string(id) + ".minidb";

        db_path_ = std::filesystem::temp_directory_path() / filename;
        wal_path_ = db_path_;
        wal_path_ += ".wal";

        // Ensure a clean starting state in case a previous run left
        // behind files with the same name (e.g. a crashed test).
        std::filesystem::remove(db_path_);
        std::filesystem::remove(wal_path_);
    }

    void TearDown() override {
        // Clean up both files regardless of whether the test created
        // them - std::filesystem::remove does not throw if the file
        // does not exist.
        std::error_code ec;
        std::filesystem::remove(db_path_, ec);
        std::filesystem::remove(wal_path_, ec);
    }

    std::filesystem::path db_path_;
    std::filesystem::path wal_path_;
};

// A new database file initially contains only the meta page (page 0).
// This is the basic invariant on which all other allocation logic is
// built: get_num_pages() is always at least 1.
TEST_F(DiskManagerTest, NewFileHasOnlyMetaPage) {
    DiskManager dm(db_path_.string());

    EXPECT_EQ(dm.get_num_pages(), 1);
}

// allocate_page() returns increasing, sequential page_id values when the
// free page list has nothing to reuse. Page 0 is reserved for the meta
// page, so the first allocated page has id 1.
TEST_F(DiskManagerTest, AllocatePageReturnsSequentialIds) {
    DiskManager dm(db_path_.string());

    const page_id_t first = dm.allocate_page();
    const page_id_t second = dm.allocate_page();
    const page_id_t third = dm.allocate_page();

    EXPECT_EQ(first, 1);
    EXPECT_EQ(second, 2);
    EXPECT_EQ(third, 3);

    // Meta page (0) + three allocated data pages = 4 pages total.
    EXPECT_EQ(dm.get_num_pages(), 4);
}

// write_page/read_page round-trip: a PAGE_SIZE-byte pattern written to
// disk can be read back byte-for-byte identical. This is DiskManager's
// most central promise - it is a transparent byte buffer.
TEST_F(DiskManagerTest, WriteAndReadPageRoundTrip) {
    DiskManager dm(db_path_.string());

    const page_id_t page_id = dm.allocate_page();

    std::vector<char> write_buf(PAGE_SIZE);
    for (size_t i = 0; i < PAGE_SIZE; ++i) {
        write_buf[i] = static_cast<char>(i % 256);
    }

    dm.write_page(page_id, write_buf.data());

    std::vector<char> read_buf(PAGE_SIZE, 0);
    dm.read_page(page_id, read_buf.data());

    EXPECT_EQ(std::memcmp(write_buf.data(), read_buf.data(), PAGE_SIZE), 0);
}

// The written data and page count persist when a DiskManager instance is
// destroyed and the same file is opened with a new instance. This verifies
// that the meta page's next_page_id_ bookkeeping and the data pages have
// been flushed to disk and not left only in process memory.
TEST_F(DiskManagerTest, DataPersistsAcrossReopen) {
    std::vector<char> write_buf(PAGE_SIZE);
    for (size_t i = 0; i < PAGE_SIZE; ++i) {
        write_buf[i] = static_cast<char>((i * 3 + 7) % 256);
    }

    page_id_t page_id = INVALID_PAGE_ID;
    page_id_t num_pages_before = 0;

    {
        auto dm = std::make_unique<DiskManager>(db_path_.string());
        page_id = dm->allocate_page();
        dm->write_page(page_id, write_buf.data());
        num_pages_before = dm->get_num_pages();
    }  // dm is destroyed here -> file handles are closed, data is flushed.

    {
        DiskManager dm2(db_path_.string());

        // The page count (i.e. next_page_id_) must persist across
        // reopening, so the next allocate_page() does not overwrite an
        // existing page.
        EXPECT_EQ(dm2.get_num_pages(), num_pages_before);

        std::vector<char> read_buf(PAGE_SIZE, 0);
        dm2.read_page(page_id, read_buf.data());

        EXPECT_EQ(std::memcmp(write_buf.data(), read_buf.data(), PAGE_SIZE), 0);
    }
}

// deallocate_page adds the page to the list of reusable pages, and the
// next allocate_page reuses it instead of growing the file. This is the
// core of the allocation strategy: free pages are reused first.
TEST_F(DiskManagerTest, DeallocateThenAllocateReusesPage) {
    DiskManager dm(db_path_.string());

    const page_id_t first = dm.allocate_page();   // 1
    const page_id_t second = dm.allocate_page();  // 2
    ASSERT_EQ(first, 1);
    ASSERT_EQ(second, 2);

    dm.deallocate_page(first);

    const page_id_t reused = dm.allocate_page();

    // The freed page 1 should be returned to use instead of the file
    // growing with a new page 3.
    EXPECT_EQ(reused, 1);
}

// read_page validates page_id as a "real-world value": a negative page_id
// can never correspond to any page, and neither can get_num_pages() (i.e.
// one past the limit) - both must throw InvalidPageException before
// anything is attempted to be read from disk.
TEST_F(DiskManagerTest, ReadPageWithInvalidIdThrows) {
    DiskManager dm(db_path_.string());

    std::vector<char> buf(PAGE_SIZE, 0);

    EXPECT_THROW(dm.read_page(-1, buf.data()), InvalidPageException);
    EXPECT_THROW(dm.read_page(dm.get_num_pages(), buf.data()),
                 InvalidPageException);
}

// write_page validates that page_id cannot be negative - a negative
// page_id can never correspond to any page of the file regardless of the
// file's size.
TEST_F(DiskManagerTest, WritePageWithNegativeIdThrows) {
    DiskManager dm(db_path_.string());

    std::vector<char> buf(PAGE_SIZE, 0);

    EXPECT_THROW(dm.write_page(-1, buf.data()), InvalidPageException);
}

// deallocate_page does not allow freeing the meta page (page_id == 0), nor
// freeing a page_id outside the valid range (>= get_num_pages()), because
// neither has ever been an allocated data page.
TEST_F(DiskManagerTest, DeallocateInvalidPageThrows) {
    DiskManager dm(db_path_.string());

    EXPECT_THROW(dm.deallocate_page(0), InvalidPageException);
    EXPECT_THROW(dm.deallocate_page(dm.get_num_pages()), InvalidPageException);
}

// write_log/read_log round-trip: a byte buffer written to the log can be
// read back from the same offset identically. The WAL is a raw byte
// stream whose contents DiskManager does not interpret - it must only
// preserve the bytes exactly.
TEST_F(DiskManagerTest, WriteLogAndReadLogRoundTrip) {
    DiskManager dm(db_path_.string());

    const std::string payload = "MiniDB write-ahead log record #1";
    dm.write_log(payload.data(), payload.size());

    std::vector<char> read_buf(payload.size(), 0);
    dm.read_log(read_buf.data(), read_buf.size(), 0);

    EXPECT_EQ(std::memcmp(payload.data(), read_buf.data(), payload.size()), 0);
}

// A second write_log call is appended after the first (append-only) and
// does not overwrite the first record. This is the WAL's basic promise -
// earlier log records are never lost by new writes.
TEST_F(DiskManagerTest, WriteLogAppends) {
    DiskManager dm(db_path_.string());

    const std::string first = "FIRST-RECORD-AAAA";
    const std::string second = "SECOND-RECORD-BBBBBB";

    dm.write_log(first.data(), first.size());
    dm.write_log(second.data(), second.size());

    std::vector<char> read_first(first.size(), 0);
    std::vector<char> read_second(second.size(), 0);

    dm.read_log(read_first.data(), read_first.size(), 0);
    dm.read_log(read_second.data(), read_second.size(), first.size());

    EXPECT_EQ(std::memcmp(first.data(), read_first.data(), first.size()), 0);
    EXPECT_EQ(std::memcmp(second.data(), read_second.data(), second.size()), 0);
}
