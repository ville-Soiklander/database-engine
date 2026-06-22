#include "buffer/buffer_pool_manager.hpp"

#include <cstring>
#include <stdexcept>

#include "common/logger.hpp"

/**
 * @file buffer_pool_manager.cpp
 * @brief Implements the BufferPoolManager contract documented in
 *        buffer_pool_manager.hpp.
 *
 * The entire detailed contract (general frame-acquisition logic,
 * dirty-flush during eviction, pin counting, the "stickiness" of the
 * is_dirty flag) is documented in the header in the form of class-level
 * and per-method Doxygen comments - this file implements it as-is and
 * adds only WHY comments at points where the implementation order is not
 * directly inferable from the header.
 *
 * NOTE (implementation deviation): buffer_pool_manager.hpp does not
 * contain a private member-function declaration for the "general
 * frame-acquisition logic", and the header must not be modified.
 * Therefore this shared logic is implemented as a function in an
 * anonymous namespace (`find_free_frame`), which is given the necessary
 * internal structures as reference parameters. `fetch_page` and
 * `new_page` (which, as member functions, see the private members) call
 * this function, passing `pages_`, `page_table_`, `free_list_`,
 * `replacer_`, and `disk_manager_` by reference - the public interface
 * does not change.
 */

namespace minidb {

namespace {

/**
 * @brief Acquires a free frame following the "General frame-acquisition
 *        logic" principle (see the class-level documentation in
 *        buffer_pool_manager.hpp).
 *
 * It is the caller's (fetch_page/new_page) responsibility to hold the
 * `latch_` lock for the entire call - this function does not lock
 * anything itself.
 *
 * @param pages Buffer pool frame array (BufferPoolManager::pages_).
 * @param page_table Page table page_id -> frame_id
 *        (BufferPoolManager::page_table_).
 * @param free_list List of free frames (BufferPoolManager::free_list_).
 * @param replacer LRU eviction policy (BufferPoolManager::replacer_).
 * @param disk_manager DiskManager for flushing a dirty page in the
 *        eviction case.
 * @param out_frame_id Output pointer: if the return value is true, the
 *        frame_id of the frame to use is written here.
 *
 * @return true if a frame was obtained (either from the free list or by
 *         eviction), false if all frames are pinned (free_list empty AND
 *         replacer->evict returns false).
 */
bool find_free_frame(std::vector<Page>& pages,
                      std::unordered_map<page_id_t, frame_id_t>& page_table,
                      std::list<frame_id_t>& free_list,
                      LRUReplacer& replacer,
                      DiskManager& disk_manager,
                      frame_id_t* out_frame_id) {
    // Step 1: free_list is the cheapest source - no dirty flush nor
    // page_table removal is needed, because the frame contains no
    // page's data.
    if (!free_list.empty()) {
        *out_frame_id = free_list.front();
        free_list.pop_front();
        return true;
    }

    // Step 2: free_list is empty - ask the LRUReplacer for the least
    // recently used evictable frame.
    frame_id_t victim_frame_id = 0;
    if (!replacer.evict(&victim_frame_id)) {
        // Step 3: no free nor evictable frames - all frames are pinned.
        // Internal state is not changed.
        return false;
    }

    Page& victim = pages[static_cast<size_t>(victim_frame_id)];

    // The evicted page must be written to disk before reuse if its
    // content has changed - otherwise the changes would be permanently
    // lost when the frame is overwritten with another page.
    if (victim.is_dirty) {
        disk_manager.write_page(victim.page_id, victim.data);
        victim.is_dirty = false;
    }

    // The evicted page is no longer in memory - remove its entry from
    // page_table so that later fetch_page calls for it notice the page
    // is absent from memory (cache miss).
    page_table.erase(victim.page_id);

    *out_frame_id = victim_frame_id;
    return true;
}

}  // namespace

BufferPoolManager::BufferPoolManager(size_t pool_size, DiskManager* disk_manager)
    : pool_size_(pool_size),
      // std::vector<Page>(pool_size) constructs pool_size Page objects
      // in-place within the vector's internal storage. This works even
      // though Page is not copyable/movable, because this constructor
      // form never copies or moves individual elements - it only
      // default-initializes them directly in place.
      pages_(pool_size),
      replacer_(std::make_unique<LRUReplacer>(pool_size)),
      disk_manager_(disk_manager) {
    // Real-world value validation (CLAUDE.md): a 0-size pool could never
    // hold a single page in memory, so it is an invalid input just like
    // the LRUReplacer's num_frames == 0.
    if (pool_size == 0) {
        throw std::invalid_argument("BufferPoolManager: pool_size cannot be 0");
    }

    // BufferPoolManager cannot function without the disk I/O layer -
    // all fetch_page/new_page/flush_* calls need disk_manager_.
    if (disk_manager == nullptr) {
        throw std::invalid_argument("BufferPoolManager: disk_manager cannot be nullptr");
    }

    // All frames are initially free, since no page has been loaded into
    // memory yet. free_list_ is filled with frame_id values [0,
    // pool_size) - the same index space as the pages_ array.
    for (frame_id_t frame_id = 0; frame_id < static_cast<frame_id_t>(pool_size); ++frame_id) {
        free_list_.push_back(frame_id);
    }
}

BufferPoolManager::~BufferPoolManager() {
    // Ensure that no dirty page in memory is lost when the process shuts
    // down - the same principle as in the DiskManager's destructor (see
    // disk_manager.hpp).
    flush_all_pages();
}

Page* BufferPoolManager::fetch_page(page_id_t page_id) {
    std::lock_guard<std::mutex> lock(latch_);

    // Case 1: the page is already in memory - increment pin_count and
    // return the pointer directly, no disk I/O.
    auto it = page_table_.find(page_id);
    if (it != page_table_.end()) {
        const frame_id_t frame_id = it->second;
        Page& frame = pages_[static_cast<size_t>(frame_id)];

        // replacer_->pin is called only if the page was evictable
        // (pin_count == 0) immediately before this call - this matches
        // exactly the "0->1" condition documented in the header.
        if (frame.pin_count == 0) {
            replacer_->pin(frame_id);
        }
        ++frame.pin_count;

        return &frame;
    }

    // Case 2: the page is not in memory (cache miss) - acquire a free
    // frame using the general logic.
    frame_id_t frame_id = 0;
    if (!find_free_frame(pages_, page_table_, free_list_, *replacer_, *disk_manager_, &frame_id)) {
        // All frames pinned - cannot load a new page.
        MINIDB_WARN("BufferPoolManager::fetch_page: pool exhausted, cannot load page_id={}", page_id);
        return nullptr;
    }

    Page& frame = pages_[static_cast<size_t>(frame_id)];

    // Read the requested page's data from disk into the new frame. Any
    // exceptions (InvalidPageException, IOException) propagate to the
    // caller as-is - the frame has not yet been recorded in
    // page_table_ at this point, so a failed read does not leave
    // page_table_ inconsistent.
    disk_manager_->read_page(page_id, frame.data);

    frame.page_id = page_id;
    frame.pin_count = 1;
    frame.is_dirty = false;

    page_table_[page_id] = frame_id;

    // pin_count rose from 0 to 1 - the frame is no longer evictable.
    replacer_->pin(frame_id);

    return &frame;
}

Page* BufferPoolManager::new_page() {
    std::lock_guard<std::mutex> lock(latch_);

    // The free frame is acquired BEFORE the call to
    // disk_manager_->allocate_page(). WHY: if there is no room in the
    // pool (all frames pinned), we do not want to allocate a new page on
    // disk that no frame ends up representing (an "orphaned" page) -
    // allocate_page would needlessly grow the file's size permanently.
    frame_id_t frame_id = 0;
    if (!find_free_frame(pages_, page_table_, free_list_, *replacer_, *disk_manager_, &frame_id)) {
        MINIDB_WARN("BufferPoolManager::new_page: pool exhausted, all {} frames pinned", pool_size_);
        return nullptr;
    }

    Page& frame = pages_[static_cast<size_t>(frame_id)];

    // Only now, once a frame is guaranteed to be available, request a
    // new page_id from the DiskManager.
    const page_id_t new_id = disk_manager_->allocate_page();

    // New page - there is not yet anything useful to read on disk for
    // this page_id (allocate_page writes zeros to disk, but we still
    // don't read them back needlessly), so the frame's data is zeroed
    // directly in memory.
    std::memset(frame.data, 0, PAGE_SIZE);
    frame.page_id = new_id;
    frame.pin_count = 1;
    frame.is_dirty = false;

    page_table_[new_id] = frame_id;

    // pin_count rose from 0 to 1 - the frame is no longer evictable.
    replacer_->pin(frame_id);

    return &frame;
}

bool BufferPoolManager::unpin_page(page_id_t page_id, bool is_dirty) {
    std::lock_guard<std::mutex> lock(latch_);

    auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
        // The page is not in memory - cannot unpin.
        MINIDB_WARN("BufferPoolManager::unpin_page: page_id={} not in pool", page_id);
        return false;
    }

    const frame_id_t frame_id = it->second;
    Page& frame = pages_[static_cast<size_t>(frame_id)];

    // The is_dirty flag is "sticky": it can be set to true here, but an
    // is_dirty == false parameter never resets an existing true state.
    // This prevents a situation where one caller marks the page dirty
    // and another, later unpin_page(page_id, false) accidentally
    // "cleans" it without a flush.
    if (is_dirty) {
        frame.is_dirty = true;
    }

    if (frame.pin_count == 0) {
        // Cannot unpin a page that is not pinned - a logic error by the
        // caller. State (apart from the possible is_dirty update above)
        // is not changed.
        MINIDB_WARN("BufferPoolManager::unpin_page: page_id={} already unpinned (pin_count=0)", page_id);
        return false;
    }

    --frame.pin_count;

    if (frame.pin_count == 0) {
        // The frame is no longer in use by anyone - it can be evicted if
        // needed.
        replacer_->unpin(frame_id);
    }

    return true;
}

bool BufferPoolManager::flush_page(page_id_t page_id) {
    std::lock_guard<std::mutex> lock(latch_);

    auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
        // The page is not in memory - no disk I/O.
        return false;
    }

    Page& frame = pages_[static_cast<size_t>(it->second)];

    // flush_page does not depend on pin_count - even a pinned page can
    // be flushed, because flushing does not affect the page's in-memory
    // residency.
    disk_manager_->write_page(page_id, frame.data);
    frame.is_dirty = false;

    return true;
}

void BufferPoolManager::flush_all_pages() {
    std::lock_guard<std::mutex> lock(latch_);

    // Flush every page currently in memory, regardless of its pin or
    // dirty state. The public flush_page method is not called, because
    // it would re-acquire latch_ (std::mutex is not recursive - re-
    // locking from the same thread would be undefined behavior /
    // deadlock).
    for (const auto& [page_id, frame_id] : page_table_) {
        Page& frame = pages_[static_cast<size_t>(frame_id)];
        disk_manager_->write_page(page_id, frame.data);
        frame.is_dirty = false;
    }
}

size_t BufferPoolManager::get_pool_size() const {
    // NOTE: latch_ is not "mutable" in the header, so it cannot be
    // locked from a const method. However, pool_size_ is constant for
    // the entire lifetime - it is set once in the constructor and never
    // changed afterward, so reading it without a lock is safe even
    // alongside other concurrent operations.
    return pool_size_;
}

page_id_t BufferPoolManager::get_num_pages() const {
    return disk_manager_->get_num_pages();
}

}  // namespace minidb
