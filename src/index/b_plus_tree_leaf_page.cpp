#include "index/b_plus_tree_leaf_page.hpp"

#include <algorithm>
#include <functional>

/**
 * @file b_plus_tree_leaf_page.cpp
 * @brief Implementation of `BPlusTreeLeafPage` per the contract documented
 *        in `b_plus_tree_leaf_page.hpp`.
 *
 * This module is single-threaded only (see `src/index/README.md`), so no
 * latching is performed here - callers are responsible for serializing
 * access to a given `BPlusTree` instance.
 */

namespace minidb {

template <typename KeyType, typename ValueType, typename KeyComparator>
void BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>::init(page_id_t page_id, page_id_t parent_id,
                                                                  int max_size) {
    // WHY: objects of this type are reinterpret_cast onto an existing
    // Page::data byte buffer - no constructor runs, so BPlusTreePage's
    // default member initializers (e.g. parent_page_id_ = INVALID_PAGE_ID)
    // never execute. Every header field must therefore be set explicitly
    // here via the inherited setters.
    set_page_type(IndexPageType::LEAF_PAGE);
    set_size(0);
    set_max_size(max_size);
    set_parent_page_id(parent_id);
    set_page_id(page_id);

    // A freshly initialized leaf has no right sibling yet.
    next_page_id_ = INVALID_PAGE_ID;
}

template <typename KeyType, typename ValueType, typename KeyComparator>
page_id_t BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>::get_next_page_id() const {
    return next_page_id_;
}

template <typename KeyType, typename ValueType, typename KeyComparator>
void BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>::set_next_page_id(page_id_t next_page_id) {
    next_page_id_ = next_page_id;
}

template <typename KeyType, typename ValueType, typename KeyComparator>
KeyType BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>::key_at(int index) const {
    return array_[index].first;
}

template <typename KeyType, typename ValueType, typename KeyComparator>
const ValueType& BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>::value_at(int index) const {
    return array_[index].second;
}

template <typename KeyType, typename ValueType, typename KeyComparator>
const std::pair<KeyType, ValueType>& BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>::get_item(
    int index) const {
    return array_[index];
}

template <typename KeyType, typename ValueType, typename KeyComparator>
int BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>::key_index(const KeyType& key,
                                                                      const KeyComparator& comparator) const {
    // WHY: entries are kept in ascending key order, so a binary search for
    // the "lower bound" - the first index i with !(key_at(i) < key), i.e.
    // key_at(i) >= key - finds the insertion point in O(log n). We cannot
    // use std::lower_bound's default operator< because KeyType only
    // guarantees an ordering via KeyComparator, so a custom predicate is
    // supplied that applies `comparator` to the pair's key (`.first`)
    // against the search key.
    const auto begin = array_;
    const auto end = array_ + get_size();
    const auto it = std::lower_bound(
        begin, end, key,
        [&comparator](const std::pair<KeyType, ValueType>& entry, const KeyType& search_key) {
            return comparator(entry.first, search_key);
        });
    return static_cast<int>(it - begin);
}

template <typename KeyType, typename ValueType, typename KeyComparator>
bool BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>::lookup(const KeyType& key, ValueType* result,
                                                                    const KeyComparator& comparator) const {
    const int pos = key_index(key, comparator);

    // WHY: key_index returns the first index whose key is >= key (or
    // get_size() if no such index exists). The key is present iff pos is
    // in range AND the key at pos is neither < key nor > key, i.e. it
    // compares equal under `comparator` (a strict weak ordering, so
    // equality is "neither a < b nor b < a").
    if (pos < get_size() && !comparator(key_at(pos), key) && !comparator(key, key_at(pos))) {
        *result = value_at(pos);
        return true;
    }
    return false;
}

template <typename KeyType, typename ValueType, typename KeyComparator>
int BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>::insert(const KeyType& key, const ValueType& value,
                                                                   const KeyComparator& comparator) {
    const int pos = key_index(key, comparator);
    const int size = get_size();

    // WHY: shift entries [pos, size) one slot to the right to make room
    // for the new entry at `pos`, preserving ascending order. We iterate
    // from the back so each entry is copied into the slot vacated by the
    // entry to its right before that slot is overwritten.
    for (int i = size; i > pos; --i) {
        array_[i] = array_[i - 1];
    }

    array_[pos] = std::make_pair(key, value);
    increase_size(1);
    return get_size();
}

template <typename KeyType, typename ValueType, typename KeyComparator>
bool BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>::remove(const KeyType& key,
                                                                    const KeyComparator& comparator) {
    const int pos = key_index(key, comparator);
    const int size = get_size();

    // WHY: as in lookup, "key_at(pos) == key" is expressed via the
    // comparator (neither a < b nor b < a) rather than KeyType::operator==,
    // since KeyType is only guaranteed to provide a strict weak ordering.
    if (pos >= size || comparator(key_at(pos), key) || comparator(key, key_at(pos))) {
        return false;
    }

    // WHY: shift entries [pos + 1, size) one slot to the left to close the
    // gap left by the removed entry, preserving ascending order.
    for (int i = pos; i < size - 1; ++i) {
        array_[i] = array_[i + 1];
    }

    increase_size(-1);
    return true;
}

template <typename KeyType, typename ValueType, typename KeyComparator>
void BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>::move_half_to(BPlusTreeLeafPage* recipient) {
    const int size = get_size();
    // WHY: integer division rounds the split point down. For odd `size`,
    // this leaves `this` (left) with floor(size / 2) entries and gives
    // `recipient` (right) ceil(size / 2) entries - the strictly larger
    // half. See the updated class-level Doxygen for move_half_to.
    const int split_point = size / 2;
    const int move_count = size - split_point;

    for (int i = 0; i < move_count; ++i) {
        recipient->array_[i] = array_[split_point + i];
    }

    set_size(split_point);
    recipient->set_size(move_count);

    // WHY: splice `recipient` into the next_page_id linked list so range
    // scans can walk from `this` to `recipient` and onward to whatever
    // followed `this` before the split.
    recipient->set_next_page_id(this->get_next_page_id());
    this->set_next_page_id(recipient->get_page_id());
}

// Explicit template instantiation for the int64_t / RID / std::less<int64_t>
// configuration used by table indexes (see src/index/README.md).
template class BPlusTreeLeafPage<int64_t, RID, std::less<int64_t>>;

static_assert(sizeof(BPlusTreeLeafPage<int64_t, RID, std::less<int64_t>>) <= PAGE_SIZE,
              "BPlusTreeLeafPage<int64_t, RID, ...> must fit within one page");

}  // namespace minidb
