#include "index/b_plus_tree_internal_page.hpp"

#include <cstring>

#include "buffer/buffer_pool_manager.hpp"

/**
 * @file b_plus_tree_internal_page.cpp
 * @brief Implementation of `BPlusTreeInternalPage` per the locked contract
 *        in `b_plus_tree_internal_page.hpp`.
 *
 * See that header's class-level Doxygen for the "Index-0-key convention"
 * (key_at(0) is an unused sentinel; only indices [1, get_size()) are
 * meaningful separator keys) and the overall page layout
 * (`[BPlusTreePage header][key_array_][value_array_]`).
 */

namespace minidb {

template <typename KeyType, typename ValueType, typename KeyComparator>
void BPlusTreeInternalPage<KeyType, ValueType, KeyComparator>::init(page_id_t page_id,
                                                                      page_id_t parent_id,
                                                                      int max_size) {
    // WHY: this object is reinterpret_cast onto an existing Page::data
    // buffer - no constructor runs, so BPlusTreePage's default member
    // initializers (page_type_ = INVALID_INDEX_PAGE, size_ = 0, etc.) never
    // execute. Every inherited header field must be set explicitly here via
    // the inherited setters, otherwise the page would carry over whatever
    // bytes happened to be in the buffer before (e.g. zeroed disk content,
    // or a previous page's leftover header).
    set_page_type(IndexPageType::INTERNAL_PAGE);
    set_size(0);
    set_max_size(max_size);
    set_parent_page_id(parent_id);
    set_page_id(page_id);

    // Zero the key/value arrays so that uninitialized-memory reads of
    // not-yet-used slots (e.g. via a debugger, or a future bulk-copy that
    // touches the whole array) are deterministic rather than garbage.
    std::memset(key_array_, 0, sizeof(key_array_));
    std::memset(value_array_, 0, sizeof(value_array_));
}

template <typename KeyType, typename ValueType, typename KeyComparator>
KeyType BPlusTreeInternalPage<KeyType, ValueType, KeyComparator>::key_at(int index) const {
    return key_array_[index];
}

template <typename KeyType, typename ValueType, typename KeyComparator>
void BPlusTreeInternalPage<KeyType, ValueType, KeyComparator>::set_key_at(int index,
                                                                            const KeyType& key) {
    key_array_[index] = key;
}

template <typename KeyType, typename ValueType, typename KeyComparator>
ValueType BPlusTreeInternalPage<KeyType, ValueType, KeyComparator>::value_at(int index) const {
    return value_array_[index];
}

template <typename KeyType, typename ValueType, typename KeyComparator>
void BPlusTreeInternalPage<KeyType, ValueType, KeyComparator>::set_value_at(
    int index, const ValueType& value) {
    value_array_[index] = value;
}

template <typename KeyType, typename ValueType, typename KeyComparator>
int BPlusTreeInternalPage<KeyType, ValueType, KeyComparator>::value_index(
    const ValueType& value) const {
    // WHY linear scan: get_size() is bounded by INTERNAL_PAGE_SLOT_CNT
    // (a few hundred entries at most for int64_t/page_id_t), and
    // value_array_ is not kept sorted (only key_array_'s meaningful
    // range [1, size) is sorted) - a binary search over values is not
    // possible, so a linear scan is the correct and simplest approach.
    for (int i = 0; i < get_size(); ++i) {
        if (value_array_[i] == value) {
            return i;
        }
    }
    return -1;
}

template <typename KeyType, typename ValueType, typename KeyComparator>
ValueType BPlusTreeInternalPage<KeyType, ValueType, KeyComparator>::lookup(
    const KeyType& key, const KeyComparator& comparator) const {
    // WHY: per the index-0-key convention, key_at(0) is an unused sentinel
    // (conceptually -infinity), so the only meaningful keys are at indices
    // [1, get_size()). If get_size() == 1 there are no meaningful keys at
    // all, and value_at(0) is the only child - return it immediately.
    if (get_size() <= 1) {
        return value_at(0);
    }

    // Binary search for the largest index i in [1, get_size()) such that
    // key_at(i) <= key, i.e. !comparator(key, key_at(i)). This is
    // equivalent to finding the upper_bound of `key` among
    // key_at(1..size-1) and then stepping back one position: the routing
    // rule says "descend into child_i where key_i <= key < key_{i+1}".
    //
    // We binary-search for the first index `hi` in [1, get_size()) whose
    // key is STRICTLY GREATER than `key` (i.e. comparator(key, key_at(hi))
    // is true). The answer is then `hi - 1`:
    //   - if no such index exists, hi == get_size() and the answer is
    //     get_size() - 1 (key >= key_at(get_size()-1), descend rightmost).
    //   - if hi == 1, the answer is 0 (key < key_at(1), descend leftmost).
    int lo = 1;
    int hi = get_size();
    while (lo < hi) {
        const int mid = lo + (hi - lo) / 2;
        if (comparator(key, key_at(mid))) {
            // key < key_at(mid): mid is a candidate "first greater" index,
            // search the left half (including mid).
            hi = mid;
        } else {
            // key >= key_at(mid): mid cannot be the answer, search strictly
            // to the right of mid.
            lo = mid + 1;
        }
    }

    // lo is now the first index in [1, get_size()] with key_at(lo) > key
    // (or get_size() if no such index exists). The child to descend into
    // is the one immediately to its left.
    return value_at(lo - 1);
}

template <typename KeyType, typename ValueType, typename KeyComparator>
void BPlusTreeInternalPage<KeyType, ValueType, KeyComparator>::populate_new_root(
    const ValueType& old_value, const KeyType& new_key, const ValueType& new_value) {
    // WHY: a brand-new root always has exactly two children and one
    // meaningful separator key. key_at(0) stays the unused sentinel
    // (left as whatever init() zeroed it to); key_at(1) is the only
    // separator, matching value_at(1)'s lower bound per the routing rule.
    set_value_at(0, old_value);
    set_key_at(1, new_key);
    set_value_at(1, new_value);
    set_size(2);
}

template <typename KeyType, typename ValueType, typename KeyComparator>
int BPlusTreeInternalPage<KeyType, ValueType, KeyComparator>::insert_node_after(
    const ValueType& old_value, const KeyType& new_key, const ValueType& new_value) {
    // Find the existing child pointer after which the new (key, value)
    // pair must be inserted. The header's contract guarantees old_value is
    // present (value_index != -1) - callers are responsible for that.
    const int old_index = value_index(old_value);
    const int insert_index = old_index + 1;
    const int old_size = get_size();

    // Shift every entry at or after insert_index one slot to the right to
    // make room, working from the highest index down so we don't
    // overwrite a slot before it has been copied.
    for (int i = old_size; i > insert_index; --i) {
        key_array_[i] = key_array_[i - 1];
        value_array_[i] = value_array_[i - 1];
    }

    key_array_[insert_index] = new_key;
    value_array_[insert_index] = new_value;

    const int new_size = old_size + 1;
    set_size(new_size);
    return new_size;
}

template <typename KeyType, typename ValueType, typename KeyComparator>
void BPlusTreeInternalPage<KeyType, ValueType, KeyComparator>::remove(int index) {
    const int old_size = get_size();

    // Shift every entry after `index` one slot to the left, overwriting
    // the removed entry. Working from low to high index is safe here
    // because each source slot (i + 1) has not yet been written to.
    for (int i = index; i < old_size - 1; ++i) {
        key_array_[i] = key_array_[i + 1];
        value_array_[i] = value_array_[i + 1];
    }

    set_size(old_size - 1);
}

template <typename KeyType, typename ValueType, typename KeyComparator>
void BPlusTreeInternalPage<KeyType, ValueType, KeyComparator>::move_half_to(
    BPlusTreeInternalPage* recipient, BufferPoolManager* bpm) {
    const int old_size = get_size();

    // WHY get_size() / 2 (integer division, rounds down): this is the
    // literal split-point formula from the header contract. For an odd
    // old_size == N, this means `this` (left) keeps floor(N/2) entries
    // (indices [0, N/2)) and `recipient` (right) receives ceil(N/2)
    // entries (indices [N/2, N)) - the recipient gets the larger half for
    // odd N. See the resolved Doxygen comment on move_half_to in the
    // header for the full explanation of this (previously ambiguous)
    // split point.
    const int split_point = old_size / 2;
    const int move_count = old_size - split_point;

    for (int i = 0; i < move_count; ++i) {
        const int src_index = split_point + i;
        const KeyType moved_key = key_array_[src_index];
        const ValueType moved_value = value_array_[src_index];

        recipient->key_array_[i] = moved_key;
        recipient->value_array_[i] = moved_value;

        // WHY: every moved entry is a (separator key, child page_id) pair.
        // The child page itself stores its parent's page_id in its own
        // header (BPlusTreePage::parent_page_id_), and that child has just
        // changed parents from `this` to `recipient` - update it via the
        // buffer pool so the child's on-disk header stays consistent with
        // the tree's new shape.
        Page* child_page = bpm->fetch_page(moved_value);
        auto* child_tree_page = reinterpret_cast<BPlusTreePage*>(child_page->data);
        child_tree_page->set_parent_page_id(recipient->get_page_id());
        bpm->unpin_page(moved_value, /*is_dirty=*/true);
    }

    recipient->set_size(move_count);
    set_size(split_point);
}

// Explicit template instantiation for the int64_t / page_id_t /
// std::less<int64_t> instantiation used by table indexes (see
// b_plus_tree_internal_page.hpp's class-level "ValueType" section and
// src/index/README.md's "Next steps").
template class BPlusTreeInternalPage<int64_t, page_id_t, std::less<int64_t>>;

static_assert(sizeof(BPlusTreeInternalPage<int64_t, page_id_t, std::less<int64_t>>) <= PAGE_SIZE,
              "BPlusTreeInternalPage<int64_t, page_id_t, ...> must fit within one page");

}  // namespace minidb
