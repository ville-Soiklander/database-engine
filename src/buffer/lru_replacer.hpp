#pragma once

#include <cstddef>
#include <list>
#include <unordered_map>

#include "common/types.hpp"

/**
 * @file lru_replacer.hpp
 * @brief LRU (Least Recently Used) based eviction policy for the
 *        BufferPoolManager.
 *
 * LRUReplacer tracks which buffer pool frames (frame_id_t) are currently
 * "evictable" - i.e. the page they hold is not in use by any caller
 * (`pin_count == 0`), and the frame can therefore be reused for another
 * page if needed. When the BufferPoolManager needs a free frame and
 * `free_list_` is empty, it asks the LRUReplacer for the least recently
 * used evictable frame.
 */

namespace minidb {

/**
 * @brief Tracks the eviction eligibility of buffer pool frames and
 *        selects the next frame to evict in LRU order.
 *
 * ## Data structure choice (WHY)
 *
 * Internally, a combination of `std::list<frame_id_t>` +
 * `std::unordered_map<frame_id_t, std::list<frame_id_t>::iterator>` is
 * used:
 *
 * - `std::list` preserves the usage order of evictable frames: the
 *   front of the list (`front`) is the LRU end (least recently used,
 *   evicted first) and the back (`back`) is the MRU end (just unpinned,
 *   evicted last). `unpin` always appends to the back of the list and
 *   `evict` always removes from the front of the list - both O(1).
 * - `std::unordered_map` enables an O(1) lookup of "is frame_id
 *   evictable, and if so, where in the list is it located" - without
 *   this map, `pin`/`unpin` would have to perform an O(n) linear scan
 *   of the list on every call, which would be too slow for large
 *   buffer pools (the BufferPoolManager calls `pin`/`unpin` on every
 *   `fetch_page`/`unpin_page` call).
 *
 * Together these two structures give O(1) time complexity for all
 * public operations (`evict`, `pin`, `unpin`, `size`).
 *
 * ## frame_id value range
 *
 * All `frame_id` values passed to this class's methods are assumed to
 * lie in `[0, num_frames)`, where `num_frames` is the value given to
 * the constructor (corresponding to the BufferPoolManager's pool size,
 * i.e. the index space of the `pages_` array). LRUReplacer does not
 * validate this range separately - the BufferPoolManager is the only
 * caller, and it always uses valid frame_id values from its own
 * `pages_` array.
 */
class LRUReplacer {
public:
    /**
     * @brief Creates a new LRUReplacer that can track at most
     *        `num_frames` frames.
     *
     * Initially no frame is evictable - frames are added as eviction
     * candidates only via `unpin` calls (the BufferPoolManager calls
     * `unpin` when it sets a frame's state to `pin_count == 0`).
     *
     * @param num_frames How many frames the replacer can track at most
     *        simultaneously. Corresponds to the BufferPoolManager's
     *        `pool_size` value.
     *
     * @throws std::invalid_argument if `num_frames == 0`. WHY: a
     *         0-sized replacer could never contain a single evictable
     *         frame, and the BufferPoolManager could never operate
     *         with a 0-sized pool - this is the same "real-world
     *         value" validation principle as the BufferPoolManager's
     *         `pool_size` parameter.
     */
    explicit LRUReplacer(size_t num_frames);

    /**
     * @brief Destroys the LRUReplacer.
     *
     * Does not release any external resources (the replacer does not
     * own any disk or file handles) - the default destructor would
     * suffice, but the destructor is made explicit so that the class's
     * lifecycle is consistent with the other classes in this module.
     */
    ~LRUReplacer();

    /**
     * @brief The copy constructor is disabled.
     *
     * WHY: LRUReplacer represents the BufferPoolManager's internal,
     * shared state (one replacer per buffer pool). Two copied
     * instances would have no way to stay synchronized with each
     * other, which would lead to incorrect eviction decisions.
     */
    LRUReplacer(const LRUReplacer&) = delete;

    /**
     * @brief The copy assignment operator is disabled.
     *
     * Same rationale as the copy constructor.
     */
    LRUReplacer& operator=(const LRUReplacer&) = delete;

    /**
     * @brief Selects and removes the least recently used (LRU)
     *        evictable frame.
     *
     * If the replacer has at least one evictable frame, the oldest one
     * in LRU order is selected (the one that has gone longest without
     * a `pin` call since it was last `unpin`ned), its frame_id is
     * written to `*frame_id`, the frame is removed from the replacer's
     * internal state (it is no longer evictable until it is possibly
     * `unpin`ned again), and `true` is returned.
     *
     * If no frame is evictable (the replacer is "empty"), `*frame_id`
     * is not touched at all and `false` is returned.
     *
     * @param frame_id Output pointer: if the return value is `true`,
     *        the frame_id of the evicted frame is written here.
     *        If the return value is `false`, the pointed-to value is
     *        not modified. Must not be `nullptr` if the return value
     *        is to be used in the `true` case (the BufferPoolManager
     *        always passes the address of a local variable).
     *
     * @return `true` if a frame was evicted (`*frame_id` set),
     *         `false` if there was no evictable frame.
     */
    bool evict(frame_id_t* frame_id);

    /**
     * @brief Marks a frame as "non-evictable", i.e. removes it from
     *        the set of eviction candidates.
     *
     * Called when the BufferPoolManager pins a page (the frame's
     * `pin_count` rises to 1 in a `fetch_page`/`new_page` call). A
     * pinned frame cannot be evicted, because some caller is holding a
     * pointer to it.
     *
     * Idempotent: if `frame_id` is not currently evictable (either
     * because it has never been `unpin`ned, or because it has already
     * been `pin`ned before), the call does nothing and is not an
     * error. In other words, repeating `pin` calls for the same
     * `frame_id` is safe and does not create duplicates in the
     * internal structures.
     *
     * @param frame_id The identifier of the frame to pin, in the range
     *        `[0, num_frames)`.
     */
    void pin(frame_id_t frame_id);

    /**
     * @brief Marks a frame as "evictable", i.e. adds it to the set of
     *        eviction candidates at the MRU end (it will be evicted
     *        last among the other evictable frames, until it is
     *        possibly no longer used and "ages" toward the LRU end as
     *        other `unpin` calls occur).
     *
     * Called when the BufferPoolManager unpins a page and the frame's
     * `pin_count` drops to zero (`unpin_page`).
     *
     * Idempotent: if `frame_id` is already evictable (e.g. `unpin` was
     * already called previously without an intervening `pin` call),
     * this call does not add a duplicate and does not move the frame
     * back to the MRU end - the frame stays in its original position
     * in the list. This matches the BufferPoolManager's contract:
     * `unpin_page` returns `false` if the page is already unpinned
     * (`pin_count == 0`), so LRUReplacer::unpin should in practice
     * never be called for the same frame_id consecutively via the
     * BufferPoolManager - this idempotency is nevertheless documented
     * and guaranteed as a defensive contract directly for
     * LRUReplacer-level tests.
     *
     * @param frame_id The identifier of the frame to unpin, in the
     *        range `[0, num_frames)`.
     */
    void unpin(frame_id_t frame_id);

    /**
     * @brief Returns the current number of evictable frames.
     *
     * @return How many frames are currently eviction candidates (i.e.
     *         for how many `frame_id` values `unpin` has been called
     *         without a subsequent `pin` or `evict` call).
     */
    size_t size() const;

private:
    /**
     * @brief The maximum number of frames this replacer can track.
     *
     * Stored mainly for documentation and debugging purposes - the
     * algorithm itself does not need this value during its operations,
     * since `lru_list_`/`frame_map_` grow and shrink dynamically based
     * only on the actual evictable frames.
     */
    size_t num_frames_;

    /**
     * @brief The frame_ids of evictable frames in LRU order.
     *
     * `front()` = LRU end (oldest, evicted first by `evict`).
     * `back()` = MRU end (most recent, added by the most recent
     * `unpin` call).
     */
    std::list<frame_id_t> lru_list_;

    /**
     * @brief Lookup structure: frame_id -> iterator to its location in
     *        `lru_list_`.
     *
     * Enables an O(1) `pin` operation (remove frame_id from the list
     * without a linear search) and an O(1) `unpin` check (whether
     * frame_id is already evictable). A key is present in the map if
     * and only if the corresponding frame_id is currently in
     * `lru_list_` (i.e. evictable).
     */
    std::unordered_map<frame_id_t, std::list<frame_id_t>::iterator> frame_map_;
};

}  // namespace minidb
