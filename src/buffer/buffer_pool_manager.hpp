#pragma once

#include <cstddef>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "buffer/lru_replacer.hpp"
#include "buffer/page.hpp"
#include "common/types.hpp"
#include "storage/disk_manager.hpp"

/**
 * @file buffer_pool_manager.hpp
 * @brief Public interface for managing the buffer pool.
 *
 * BufferPoolManager is a layer between the DiskManager (raw disk I/O) and
 * the higher-level modules (Table Heap, B+Tree index, Catalog). It keeps a
 * fixed number of pages in memory ("frames"), provides pin/unpin counting
 * for pages to manage their lifecycle, and decides via the LRUReplacer
 * which page is removed from memory (evicted) when a new page is needed
 * and no free frames are available.
 *
 * ## Basic concepts
 *
 * - **Frame**: one slot in the `pages_` array, identified by a
 *   `frame_id_t` (`[0, pool_size)`). A frame can hold any page, or be
 *   empty ("free").
 * - **Page**: a PAGE_SIZE-sized data area on disk (or newly allocated),
 *   identified by a `page_id_t`. `page_table_` maps page_id -> frame_id
 *   for the pages that are currently in memory.
 * - **Pin**: `pin_count > 0` means that at least one caller is currently
 *   using the page and it must not be evicted. `fetch_page`/`new_page`
 *   increment `pin_count`, `unpin_page` decrements it.
 * - **Dirty page**: `is_dirty == true` means the page's content has
 *   changed since it was last synchronized with disk. A dirty page must
 *   be written to disk before its frame can be reused (eviction) or
 *   during a `flush` call.
 *
 * ## General frame-acquisition logic
 *
 * Both `fetch_page` (when the page is not yet in memory) and `new_page`
 * need a free frame following the same principle:
 *
 * 1. If `free_list_` is not empty, take a frame from there (a frame that
 *    has never been used or has been freed).
 * 2. Otherwise, request `replacer_->evict(&frame_id)`. If this succeeds
 *    (returns `true`), the resulting frame holds some other page:
 *      - If the evicted page is `is_dirty`, it is written to disk
 *        (`disk_manager_->write_page`) before reuse, so that the changes
 *        are not lost.
 *      - The evicted page's page_id is removed from `page_table_`.
 * 3. If neither produces a frame (free_list is empty AND
 *    `replacer_->evict` returns `false` - i.e. all frames are pinned),
 *    the operation fails and returns `nullptr`.
 *
 * ## Threading / concurrency
 *
 * `latch_` (`std::mutex`) protects all internal state of the
 * BufferPoolManager (`pages_`, `page_table_`, `free_list_`,
 * `replacer_`). Every public method locks `latch_` immediately at the
 * start (e.g. via `std::lock_guard<std::mutex>`) and holds it for the
 * entire operation, releasing it automatically on return. This makes the
 * public interface of this module thread-safe as-is, and allows future
 * modules (e.g. concurrent transactions) to use the same
 * BufferPoolManager instance from multiple threads without further
 * changes to this interface.
 */

namespace minidb {

/**
 * @brief Manages a fixed-size set of in-memory pages (the buffer pool)
 *        on top of the DiskManager.
 *
 * BufferPoolManager is the only way for higher-level modules (Table Heap,
 * B+Tree, Catalog) to read and write pages - they never call the
 * DiskManager directly. This enables caching of pages in memory:
 * frequently used pages stay in memory and not every page operation
 * causes disk I/O.
 *
 * The class is neither copyable nor movable: it owns a `std::vector<Page>`
 * array (whose elements, `Page`, are themselves not copyable/movable
 * because of the `std::shared_mutex` member, see page.hpp) as well as a
 * `std::unique_ptr<LRUReplacer>`. Two BufferPoolManager instances pointing
 * to the same DiskManager would have no way to stay synchronized (each
 * would keep its own copy of pages in memory, leading to conflicting disk
 * writes).
 */
class BufferPoolManager {
public:
    /**
     * @brief Creates a new BufferPoolManager with the given pool size.
     *
     * Initializes:
     *   - `pages_`: `std::vector<Page>`, size `pool_size` (each `Page`
     *     with its default values, see page.hpp).
     *   - `replacer_`: `LRUReplacer(pool_size)`.
     *   - `free_list_`: initially contains all frame_id values in the
     *     range `[0, pool_size)` - all frames are initially free, since
     *     no page has been loaded into memory yet.
     *   - `page_table_`: empty (no pages in memory).
     *
     * @param pool_size How many PAGE_SIZE-sized pages are kept in memory
     *        at the same time. The typical default value is
     *        `DEFAULT_BUFFER_POOL_SIZE` (see common/config.hpp), but the
     *        caller can supply any positive value (e.g. a smaller value
     *        in tests to get deterministic eviction behavior).
     * @param disk_manager Pointer to the DiskManager used for reading and
     *        writing pages to disk. Not owned - the caller is responsible
     *        for the DiskManager's lifecycle, and the DiskManager must
     *        remain alive for the entire lifetime of the BufferPoolManager
     *        (at least until the BufferPoolManager's destructor runs,
     *        which calls `flush_all_pages` and thus uses
     *        `disk_manager`).
     *
     * @throws std::invalid_argument if `pool_size == 0` (a 0-size buffer
     *         pool could never hold a single page in memory - the same
     *         "real-world value" principle as the LRUReplacer's
     *         `num_frames` validation), or if `disk_manager == nullptr`
     *         (BufferPoolManager cannot function without the disk I/O
     *         layer - all `fetch_page`/`new_page`/`flush_*` calls need
     *         it).
     */
    BufferPoolManager(size_t pool_size, DiskManager* disk_manager);

    /**
     * @brief Destroys the BufferPoolManager.
     *
     * Calls `flush_all_pages()` before destroying its members, so that
     * all dirty (`is_dirty == true`) pages in memory are written to disk
     * and their changes are not lost when the process shuts down.
     *
     * WHY: this follows the same principle as the DiskManager's
     * destructor (see disk_manager.hpp) - data must not remain only in
     * RAM when the engine is shut down. The caller does not need to
     * remember to call `flush_all_pages` themselves before destroying
     * the BufferPoolManager, but an explicit call is still safe
     * (idempotent - flushing already-flushed pages again is harmless).
     *
     * NOTE: The destructor assumes that the `disk_manager_` pointer is
     * still valid at this point (see the constructor's documentation on
     * ownership) - it is the caller's responsibility to ensure the
     * DiskManager is not destroyed before the BufferPoolManager.
     */
    ~BufferPoolManager();

    /**
     * @brief The copy constructor is disabled.
     *
     * WHY: BufferPoolManager owns a fixed `std::vector<Page>` array
     * (Page is not copyable, see page.hpp) and a
     * `std::unique_ptr<LRUReplacer>`. Two copied instances would have
     * separate views of the same DiskManager, which would lead to
     * conflicting page states and disk writes.
     */
    BufferPoolManager(const BufferPoolManager&) = delete;

    /**
     * @brief The copy-assignment operator is disabled.
     *
     * Same rationale as the copy constructor.
     */
    BufferPoolManager& operator=(const BufferPoolManager&) = delete;

    /**
     * @brief Fetches a page from the buffer pool, loading it from disk
     *        if necessary, and pins it.
     *
     * Behavior:
     *
     * 1. **The page is already in memory** (`page_table_` contains
     *    `page_id`): increments that frame's `pin_count` by one. If
     *    `pin_count` rose from this call to 1 (i.e. the page was
     *    previously evictable, `pin_count == 0`), `replacer_->pin(
     *    frame_id)` is called so the page is not evicted while it is now
     *    in use. Returns a pointer to that `Page` object in the
     *    `pages_` array.
     *
     * 2. **The page is not in memory**: a free frame is acquired using
     *    the general logic described above (`free_list_` or
     *    `replacer_->evict`, flushing a dirty page if needed before
     *    reuse). If no free frame is found, returns `nullptr` without
     *    touching any state. Otherwise:
     *      - The page's data is read from disk:
     *        `disk_manager_->read_page(page_id, frame.data)`.
     *      - `page_table_[page_id] = frame_id` is updated.
     *      - `frame.page_id = page_id`, `frame.pin_count = 1`,
     *        `frame.is_dirty = false` are set.
     *      - `replacer_->pin(frame_id)` is called.
     *      - A pointer to that `Page` object is returned.
     *
     * @param page_id Identifier of the page to fetch. It is the caller's
     *        responsibility that `page_id` is valid (corresponds to a
     *        page previously created via `new_page`/
     *        `disk_manager_->allocate_page`) - this method does not
     *        itself validate the existence of `page_id` at the
     *        DiskManager level, but relies on `disk_manager_->
     *        read_page`'s own validation (see disk_manager.hpp - throws
     *        `InvalidPageException` for an invalid `page_id`).
     *
     * @return Pointer to the pinned `Page` object in the `pages_` array,
     *         or `nullptr` if all frames are currently pinned (the
     *         buffer pool is full and no evictable frame can be freed).
     *
     * @throws Any exceptions that `disk_manager_->read_page` or
     *         `disk_manager_->write_page` (in the dirty-evict case) may
     *         throw (`InvalidPageException`, `IOException`) propagate to
     *         the caller as-is.
     */
    Page* fetch_page(page_id_t page_id);

    /**
     * @brief Allocates a new page on disk, loads it into the buffer pool
     *        as empty, and pins it.
     *
     * Behavior:
     *
     * 1. A free frame is acquired using the same general logic as in
     *    `fetch_page` (`free_list_` or `replacer_->evict`, flushing a
     *    dirty page if needed). If no free frame is found, returns
     *    `nullptr` - **in this case `disk_manager_->allocate_page` is
     *    not called at all**, so that no "orphaned" allocated page is
     *    left on disk that no frame represents.
     *
     * 2. `disk_manager_->allocate_page()` is called to obtain a new,
     *    unused `page_id`.
     *
     * 3. The frame's data is initialized to zeros (new page - there is
     *    not yet anything useful to read on disk for this `page_id`, so
     *    `disk_manager_->read_page` is NOT called here). Sets
     *    `frame.page_id = new page_id`, `frame.pin_count = 1`,
     *    `frame.is_dirty = false`.
     *
     * 4. Updates `page_table_[new page_id] = frame_id` and calls
     *    `replacer_->pin(frame_id)`.
     *
     * 5. Returns a pointer to that `Page` object. The caller can find
     *    out the new page's `page_id` by reading the returned `Page`
     *    object's `page_id` member.
     *
     * @return Pointer to a pinned, empty `Page` object in the `pages_`
     *         array (whose `page_id` field contains the identifier of
     *         the newly allocated page), or `nullptr` if all frames are
     *         currently pinned and no free frame can be acquired.
     *
     * @throws Any exceptions that `disk_manager_->allocate_page` or
     *         `disk_manager_->write_page` (in the dirty-evict case) may
     *         throw (`IOException`) propagate to the caller as-is.
     */
    Page* new_page();

    /**
     * @brief Decrements a page's pin_count and marks the page dirty if
     *        needed.
     *
     * Behavior:
     *
     * - If `page_id` is not in `page_table_` (the page is not in
     *   memory), returns `false` and changes no state.
     * - If `is_dirty == true`, sets the frame's `is_dirty = true`. NOTE:
     *   if the parameter `is_dirty == false`, the frame's existing
     *   `is_dirty` flag is **never reset** by this method - once a page
     *   is marked dirty, it stays dirty until it is explicitly flushed
     *   (`flush_page`/`flush_all_pages`), which resets the flag. This
     *   prevents a situation where one caller marks a page dirty
     *   (`is_dirty=true`) and another, later
     *   `unpin_page(page_id, false)` call accidentally "cleans" the
     *   page without flushing it.
     * - If the frame's `pin_count` is already `0` before this call,
     *   returns `false` (cannot unpin a page that is not pinned - a
     *   logic error by the caller). State is not changed in this case
     *   (except for the possible `is_dirty` update above, which happens
     *   before or together with the pin_count check - in any case the
     *   implementation must return `false` when pin_count was already
     *   0).
     * - Otherwise decrements `pin_count` by one. If `pin_count` drops to
     *   zero, calls `replacer_->unpin(frame_id)`, which makes the frame
     *   evictable. Returns `true`.
     *
     * @param page_id Identifier of the page to unpin.
     * @param is_dirty `true` if the caller has modified the page's
     *        content since it was fetched (`fetch_page`/`new_page`).
     *        `false` if the caller only read the page and did not
     *        modify it - in this case the page's existing dirty state
     *        is left unchanged (see above).
     *
     * @return `true` if the unpin succeeded, `false` if the page was not
     *         found in `page_table_` or its `pin_count` was already `0`.
     */
    bool unpin_page(page_id_t page_id, bool is_dirty);

    /**
     * @brief Writes a page's current content to disk regardless of its
     *        pin state.
     *
     * If `page_id` is found in `page_table_`, the frame's `data` is
     * written to disk (`disk_manager_->write_page(page_id,
     * frame.data)`) and `frame.is_dirty = false` is set. If `page_id` is
     * not found in `page_table_` (the page is not in memory), returns
     * `false` and no disk I/O is performed.
     *
     * NOTE: This method does NOT depend on `pin_count` - even a pinned
     * (`pin_count > 0`) page can be flushed. This is intentionally
     * allowed, because flushing does not affect the page's in-memory
     * residency and does not invalidate other callers' pointers to it -
     * it merely synchronizes the current content to disk.
     *
     * @param page_id Identifier of the page to flush.
     *
     * @return `true` if the page was found and written to disk, `false`
     *         if the page was not in memory.
     *
     * @throws Any exceptions that `disk_manager_->write_page` may throw
     *         (`InvalidPageException`, `IOException`) propagate to the
     *         caller as-is. If an exception is thrown, the `is_dirty`
     *         flag is not reset (the write did not succeed).
     */
    bool flush_page(page_id_t page_id);

    /**
     * @brief Writes the content of all currently in-memory pages to
     *        disk.
     *
     * Calls `flush_page(page_id)` for every `page_id` in
     * `page_table_`, regardless of the pages' pin or dirty state
     * (`flush_page` itself is idempotent for non-dirty pages - it simply
     * writes the same content to disk again).
     *
     * Used, among other things, in the BufferPoolManager's destructor so
     * that all in-memory changes are saved to disk before shutdown.
     *
     * @throws Any exceptions that individual `flush_page` calls may
     *         throw propagate to the caller as-is (the first exception
     *         interrupts the flushing of the remaining pages).
     */
    void flush_all_pages();

    /**
     * @brief Returns the size of the buffer pool (total number of
     *        frames).
     *
     * Especially useful in tests where eviction behavior according to
     * pool size needs to be verified (e.g. fill the pool completely and
     * check that `fetch_page`/`new_page` for the `(pool_size + 1)`th
     * page causes an eviction or returns `nullptr` if everything is
     * pinned).
     *
     * @return The `pool_size` value given to the constructor. This value
     *         is constant for the entire lifetime of the
     *         BufferPoolManager.
     */
    size_t get_pool_size() const;

    /**
     * @brief Returns the total number of pages in the underlying database file.
     *
     * Forwards to `disk_manager_->get_num_pages()`. Added so that a Catalog
     * can tell, at construction time, whether it is opening a brand-new
     * database file (only the meta page exists, `get_num_pages() == 1`) or
     * an existing one with a system catalog page already on disk - see
     * `Catalog`'s constructor docs for how this drives its load-vs-
     * initialize decision.
     *
     * @return The total number of pages in the database file (at least 1,
     *         since the meta page always exists).
     */
    page_id_t get_num_pages() const;

private:
    /**
     * @brief Size of the buffer pool (number of frames) - constant for
     *        the entire lifetime, set in the constructor.
     */
    size_t pool_size_;

    /**
     * @brief Fixed-size array of in-memory pages (frames).
     *
     * The index into this array IS the `frame_id_t`. The size is
     * `pool_size_` for the entire lifetime - the array is never grown or
     * shrunk after the constructor, because `Page` is not movable (see
     * page.hpp), which would make `std::vector` reallocation (e.g.
     * `push_back`, which can move elements) impossible. Instead, the
     * entire array is allocated at once in the constructor.
     */
    std::vector<Page> pages_;

    /**
     * @brief Mapping of in-memory pages: page_id -> frame_id.
     *
     * Contains an entry only for pages that are currently in some frame
     * of the `pages_` array. Used in `fetch_page` to quickly check
     * (O(1) on average) whether the requested page is already in
     * memory, and in `unpin_page`/`flush_page` to find the frame
     * corresponding to a page.
     */
    std::unordered_map<page_id_t, frame_id_t> page_table_;

    /**
     * @brief LRU eviction policy for evictable frames (`pin_count == 0`).
     *
     * `std::unique_ptr`, because the BufferPoolManager owns the
     * LRUReplacer exclusively and its lifetime is exactly the same as
     * the BufferPoolManager's. `unique_ptr` also allows the LRUReplacer
     * to later be replaced by another eviction policy (e.g. Clock or
     * LRU-K) without changing the layout of the `BufferPoolManager`
     * class's members - only the type `std::unique_ptr<LRUReplacer>`
     * would change to a corresponding interface.
     */
    std::unique_ptr<LRUReplacer> replacer_;

    /**
     * @brief List of frames that have never been used or that have been
     *        freed and contain no page data.
     *
     * Initialized in the constructor to contain all frame_id values
     * `[0, pool_size_)`. `fetch_page`/`new_page` drain this list first
     * before resorting to `replacer_->evict` - using a free frame is
     * cheaper (no possible dirty flush nor page_table_ removal needed)
     * than evicting an existing page.
     *
     * `std::list` was chosen because frames are only added/removed at
     * the ends (push_front/pop_front-style) and no random-index access
     * is needed - `std::list` provides O(1) insertion/removal without
     * `std::vector`'s reallocation costs.
     */
    std::list<frame_id_t> free_list_;

    /**
     * @brief Pointer to the DiskManager used for reading and writing
     *        pages to disk.
     *
     * Not owned (raw pointer) - see the constructor's documentation.
     * BufferPoolManager never frees (`delete`) this pointer.
     */
    DiskManager* disk_manager_;

    /**
     * @brief Protects all of the internal state above (`pages_`,
     *        `page_table_`, `free_list_`, `replacer_`).
     *
     * Every public method locks this immediately at the start (e.g.
     * `std::lock_guard<std::mutex> lock(latch_);`) and holds the lock
     * for the entire operation. This makes BufferPoolManager
     * thread-safe: two threads cannot, for example, both evict the same
     * frame or update `page_table_` inconsistently at the same time.
     *
     * WHY `std::mutex` and not e.g. `std::shared_mutex`: almost all
     * operations (`fetch_page`, `new_page`, `unpin_page`,
     * `flush_page`) mutate internal state (pin_count, page_table_,
     * replacer_, free_list_), so separating read access from write
     * access would not yield significant benefit here - a simple
     * exclusive lock is sufficient and simpler to maintain.
     */
    std::mutex latch_;
};

}  // namespace minidb
