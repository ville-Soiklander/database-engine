#include "buffer/lru_replacer.hpp"

#include <iterator>
#include <stdexcept>

/**
 * @file lru_replacer.cpp
 * @brief Implements the LRUReplacer contract documented in
 *        lru_replacer.hpp.
 *
 * All the detailed contract (data structure choice, idempotency
 * requirements, evict semantics, frame_id value range) is documented in
 * the header - this file implements it as-is and does not repeat the
 * rationale, except where the implementation order is not directly
 * inferable from the header.
 */

namespace minidb {

LRUReplacer::LRUReplacer(size_t num_frames) : num_frames_(num_frames) {
    // Real-world value validation (CLAUDE.md): a 0-sized replacer could
    // never contain a single evictable frame, so it is an invalid input
    // just like the BufferPoolManager's pool_size == 0.
    if (num_frames == 0) {
        throw std::invalid_argument("LRUReplacer: num_frames cannot be 0");
    }
}

LRUReplacer::~LRUReplacer() = default;

bool LRUReplacer::evict(frame_id_t* frame_id) {
    // An empty lru_list_ means no frame is evictable - *frame_id is not
    // touched at all, as documented in the header.
    if (lru_list_.empty()) {
        return false;
    }

    // front() is the LRU end: the oldest frame, which has gone the
    // longest without being touched since its unpin call. This is the
    // next one to be evicted.
    const frame_id_t victim = lru_list_.front();
    *frame_id = victim;

    // Remove the frame from both structures - it is no longer evictable
    // until it is possibly unpinned again.
    lru_list_.pop_front();
    frame_map_.erase(victim);

    return true;
}

void LRUReplacer::pin(frame_id_t frame_id) {
    // First look up frame_map_, since it tells us in O(1) time whether
    // frame_id is in lru_list_ at all. Without this check we could not
    // implement idempotency (pin for a frame_id that has never been
    // unpinned, or that is already pinned) without an O(n) linear search
    // of the list.
    auto it = frame_map_.find(frame_id);
    if (it == frame_map_.end()) {
        // Not evictable - pin is a no-op (idempotent).
        return;
    }

    // it->second is the stored iterator to frame_id's location in
    // lru_list_, so removal is O(1) without a linear search.
    lru_list_.erase(it->second);
    frame_map_.erase(it);
}

void LRUReplacer::unpin(frame_id_t frame_id) {
    // If frame_id is already evictable, the frame stays in its original
    // position in the ordering (idempotent no-op) - it is not moved back
    // to the MRU end. The check against frame_map_ is done before
    // modifying the list, to avoid duplicate entries in lru_list_.
    if (frame_map_.find(frame_id) != frame_map_.end()) {
        return;
    }

    // Append to the MRU end (lru_list_.back()): a just-unpinned frame is
    // evicted last among the other evictable frames.
    lru_list_.push_back(frame_id);

    // Store the iterator to the just-added element, so that a future pin
    // can remove it in O(1) time.
    frame_map_[frame_id] = std::prev(lru_list_.end());
}

size_t LRUReplacer::size() const {
    return lru_list_.size();
}

}  // namespace minidb
