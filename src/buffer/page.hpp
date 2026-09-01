#pragma once

#include <cstring>
#include <shared_mutex>

#include "common/config.hpp"
#include "common/types.hpp"

/**
 * @file page.hpp
 * @brief The in-memory page held by a single buffer pool frame.
 *
 * Page represents a single PAGE_SIZE raw data block that has been read
 * from disk via the DiskManager (or that is a new page not yet written
 * to disk). BufferPoolManager owns a fixed `std::vector<Page>` array,
 * whose indices correspond to frame_id values - one Page instance per
 * "frame" in the buffer pool, for the entire lifetime of the pool.
 */

namespace minidb {

/**
 * @brief A single PAGE_SIZE-byte page in memory, held by a buffer pool frame.
 *
 * Page is a plain data structure (POD-style data + metadata) that holds
 * both the page's raw content (`data`) and the bookkeeping fields needed
 * by the BufferPoolManager (`page_id`, `pin_count`, `is_dirty`), as well
 * as the lock (`rwlatch`) needed by future concurrency modules.
 *
 * WHY Page is neither copyable nor movable: `rwlatch` is a
 * `std::shared_mutex`, which is neither copyable nor movable, so Page
 * inherits this property automatically. This is also appropriate by
 * design: BufferPoolManager owns a fixed `std::vector<Page>` array (of
 * size `pool_size`) that is allocated once in the constructor and is
 * never grown, shrunk, or reordered element by element during use.
 * Copying or moving would carry the frame's lock state along with it,
 * which would break any threads waiting on that lock - hence the
 * copy/move operations are explicitly removed, so that such mistakes are
 * caught at compile time rather than at run time.
 */
struct Page {
    /**
     * @brief The page's raw content, exactly PAGE_SIZE bytes.
     *
     * Interpretation (slotted page format, B+Tree node, etc.) is the
     * responsibility of the higher-level modules (Table Heap, B+Tree
     * index, Catalog). BufferPoolManager and Page do not interpret this
     * buffer in any way - they merely move it between disk and memory.
     */
    char data[PAGE_SIZE];

    /**
     * @brief The identifier of the page currently held by this frame.
     *
     * The value is `INVALID_PAGE_ID` when the frame holds no page (e.g.
     * a just-initialized frame on the free list).
     */
    page_id_t page_id = INVALID_PAGE_ID;

    /**
     * @brief How many callers currently hold a "pin" on this page.
     *
     * A page with `pin_count > 0` must not be evicted by the
     * BufferPoolManager (removed from the buffer to be replaced by
     * another page), because some caller is still holding a pointer to
     * it. `pin_count == 0` means the page is evictable (an eviction
     * candidate tracked by the LRUReplacer).
     */
    int pin_count = 0;

    /**
     * @brief Whether the page's content has changed since it was last
     *        written to disk (or read from disk).
     *
     * When `is_dirty == true`, the BufferPoolManager must write the
     * page's data to disk (`disk_manager_->write_page`) before the
     * frame can be reused for another page (eviction) or as part of a
     * `flush_page`/`flush_all_pages` call. The flag is cleared only
     * after a successful flush operation.
     */
    bool is_dirty = false;

    /**
     * @brief Read/write lock for this page.
     *
     * `mutable`, so that `const` methods (e.g. future read-only
     * operations) can also take a read lock without needing to modify
     * the whole Page object.
     *
     * NOTE (for future modules): this module (Buffer Pool Manager +
     * LRU Replacer) does NOT yet lock `rwlatch` anywhere - the field
     * exists now so that the Lock Manager / concurrency control module
     * (a later phase) can use it without breaking this interface
     * (changing public header files afterwards would require
     * coordination with all modules using them).
     */
    mutable std::shared_mutex rwlatch;

    /**
     * @brief Creates a new, empty page.
     *
     * Zeroes out the entire `data` buffer (`std::memset`), so that a
     * new frame does not contain leftover garbage data from a previous
     * user or uninitialized memory before the first `read_page` or
     * write operation. The other members are initialized to their
     * default values (`page_id = INVALID_PAGE_ID`, `pin_count = 0`,
     * `is_dirty = false`).
     */
    // WHY NOLINT: clang-tidy's cppcoreguidelines-pro-type-member-init flags
    // `data` as uninitialized because it cannot see that the constructor body
    // zeroes the whole buffer via std::memset. Adding a default member
    // initializer would force a redundant 4 KB double zero-fill on every
    // frame, so we suppress the false positive instead.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
    Page() {
        std::memset(data, 0, PAGE_SIZE);
    }

    /**
     * @brief The copy constructor is disabled.
     *
     * WHY: `rwlatch` (std::shared_mutex) is not copyable, so Page could
     * not be copyable regardless of this field. In addition,
     * BufferPoolManager owns a fixed `std::vector<Page>` array that is
     * never copied element by element - copying is never appropriate
     * for this type.
     */
    Page(const Page&) = delete;

    /**
     * @brief The copy assignment operator is disabled.
     *
     * Same rationale as the copy constructor.
     */
    Page& operator=(const Page&) = delete;

    /**
     * @brief The move constructor is disabled.
     *
     * WHY: `rwlatch` (std::shared_mutex) is not movable. In addition,
     * the `std::vector<Page>` in BufferPoolManager is allocated once at
     * the full pool size and is never grown or shrunk during use, so
     * move semantics are neither needed nor provided.
     */
    Page(Page&&) = delete;

    /**
     * @brief The move assignment operator is disabled.
     *
     * Same rationale as the move constructor.
     */
    Page& operator=(Page&&) = delete;
};

}  // namespace minidb
