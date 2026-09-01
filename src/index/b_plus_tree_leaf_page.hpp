#pragma once

#include <cstddef>
#include <utility>

#include "common/config.hpp"
#include "common/types.hpp"
#include "index/b_plus_tree_page.hpp"

/**
 * @file b_plus_tree_leaf_page.hpp
 * @brief Leaf node page of a B+Tree index.
 *
 * A leaf page stores `size_` (key, value) pairs in ascending key order
 * (`ValueType = RID` for this module), plus a `next_page_id` pointer that
 * threads all leaf pages into a singly-linked list in key order. See the
 * class-level documentation of `BPlusTreeLeafPage` for the exact layout
 * convention.
 */

namespace minidb {

/**
 * @brief A leaf node of a B+Tree index, storing (key, RID) entries.
 *
 * `BPlusTreeLeafPage` overlays the raw `Page::data` buffer (a
 * `char[PAGE_SIZE]` array, see `buffer/page.hpp`) via `reinterpret_cast`.
 * Its first `sizeof(BPlusTreePage)` bytes are the common header (inherited
 * from `BPlusTreePage`); the remaining bytes hold a `next_page_id_` field
 * followed by a flexible array of `get_size()` (key, value) pairs, kept in
 * ascending key order (per `KeyComparator`) at all times.
 *
 * ## next_page_id linked list (range scans)
 *
 * Every leaf page stores the `page_id_t` of the next leaf page in key
 * order (`get_next_page_id()`), or `INVALID_PAGE_ID` if this is the
 * right-most leaf. This threads all leaves into a singly-linked list
 * ordered by key, independent of the internal-node tree structure above
 * them. `BPlusTree::Iterator` uses this list to advance from the last
 * entry of one leaf to the first entry of the next leaf during a range
 * scan, without needing to walk back up to the root.
 *
 * Maintaining this list is the responsibility of split/merge code
 * (`move_half_to` on insert-driven splits, and the remove-side
 * coalesce/redistribute helpers in `BPlusTree`):
 * - When a leaf splits, the new right sibling's `next_page_id` is set to
 *   the old leaf's `next_page_id`, and the old (now-left) leaf's
 *   `next_page_id` is set to the new sibling's `page_id`.
 * - When two leaves merge, the surviving leaf's `next_page_id` is set to
 *   the removed leaf's `next_page_id`, splicing it out of the list.
 *
 * ## Storage layout and sizing (left to Step 2)
 *
 * The (key, value) pairs are expected to be stored as a flexible array
 * immediately following `next_page_id_`, e.g. conceptually:
 *
 * ```cpp
 * // Conceptual layout - exact field name/placement decided in Step 2.
 * page_id_t next_page_id_;
 * std::pair<KeyType, ValueType> array_[LEAF_PAGE_SLOT_CNT];
 * ```
 *
 * where `LEAF_PAGE_SLOT_CNT` is a `constexpr` derived from `PAGE_SIZE`,
 * `sizeof(BPlusTreePage)`, `sizeof(page_id_t)`, and
 * `sizeof(std::pair<KeyType, ValueType>)`, e.g.:
 *
 * ```cpp
 * static constexpr size_t LEAF_PAGE_SLOT_CNT =
 *     (PAGE_SIZE - sizeof(BPlusTreePage) - sizeof(page_id_t)) /
 *     sizeof(std::pair<KeyType, ValueType>);
 * ```
 *
 * `init()` is expected to set `max_size` to a value `<= LEAF_PAGE_SLOT_CNT`
 * (the `BPlusTree` constructor may pass a smaller `leaf_max_size` for
 * easier testing of splits, as the BusTub-style tests do). The exact field
 * layout, padding and casting details are left to the Step 2 implementer;
 * this header only fixes the *semantics* of each method.
 *
 * ## ValueType
 *
 * For this module, `ValueType = RID` (see `common/types.hpp`). The class
 * remains a template over `ValueType` for symmetry with
 * `BPlusTreeInternalPage` and in case a future module needs a differently
 * typed leaf page.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
class BPlusTreeLeafPage : public BPlusTreePage {
public:
    /**
     * @brief Initializes this page as an empty leaf node.
     *
     * Must be called once, immediately after the page is obtained via
     * `BufferPoolManager::new_page()`, before any other method on this
     * page is used. Sets the inherited `BPlusTreePage` header fields
     * (`page_type_ = IndexPageType::LEAF_PAGE`, `size_ = 0`,
     * `max_size_ = max_size`, `parent_page_id_ = parent_id`,
     * `page_id_ = page_id`), sets `next_page_id_ = INVALID_PAGE_ID`, and
     * leaves the (key, value) array in a zero-initialized (or otherwise
     * well-defined but empty) state.
     *
     * @param page_id This page's own `page_id_t` (as returned by
     *        `BufferPoolManager::new_page()`).
     * @param parent_id The `page_id_t` of this page's parent internal
     *        node, or `INVALID_PAGE_ID` if this leaf is (becoming) the
     *        root (a tree with a single leaf page).
     * @param max_size The maximum number of (key, value) pairs this page
     *        may hold before it must be split. Expected to be
     *        `<= LEAF_PAGE_SLOT_CNT` (see the class-level layout note).
     */
    void init(page_id_t page_id, page_id_t parent_id, int max_size);

    /**
     * @brief Returns the page_id of the next leaf page in key order.
     *
     * @return The `page_id_t` of the next leaf in the linked list (see
     *         the class-level "next_page_id linked list" section), or
     *         `INVALID_PAGE_ID` if this is the right-most leaf.
     */
    page_id_t get_next_page_id() const;

    /**
     * @brief Sets the page_id of the next leaf page in key order.
     *
     * @param next_page_id The new next-leaf `page_id_t`, or
     *        `INVALID_PAGE_ID` to mark this as the right-most leaf.
     */
    void set_next_page_id(page_id_t next_page_id);

    /**
     * @brief Returns the key stored at the given index.
     *
     * @param index Index in `[0, get_size())`.
     *
     * @return A copy of the key stored at `index`.
     */
    KeyType key_at(int index) const;

    /**
     * @brief Returns the value (RID) stored at the given index.
     *
     * @param index Index in `[0, get_size())`.
     *
     * @return A const reference to the value stored at `index`. The
     *         reference is valid only as long as the underlying page
     *         buffer is not modified or unpinned.
     */
    const ValueType& value_at(int index) const;

    /**
     * @brief Returns the (key, value) pair stored at the given index.
     *
     * Used by `BPlusTree::Iterator::operator*`, which returns
     * `const std::pair<KeyType, ValueType>&` and therefore needs a stable
     * reference into this page's backing storage (rather than a
     * by-value pair that would dangle once returned).
     *
     * @param index Index in `[0, get_size())`.
     *
     * @return A const reference to the (key, value) pair stored at
     *         `index`. The reference is valid only as long as the
     *         underlying page buffer is not modified or unpinned.
     */
    const std::pair<KeyType, ValueType>& get_item(int index) const;

    /**
     * @brief Finds the first index whose key is `>= key`.
     *
     * Since entries are kept in ascending key order, this performs a
     * binary search for the insertion point of `key` (the position at
     * which `key` would be inserted to keep the array sorted, i.e. the
     * standard "lower bound").
     *
     * Used by:
     * - `lookup`/`get_value`: if `key_at(result) == key`, the key was
     *   found at `result`.
     * - `insert`: the new (key, value) pair is inserted at `result`,
     *   shifting subsequent entries right.
     * - `BPlusTree::begin(key)`: the range-scan iterator starts at
     *   `result` (the first entry `>= key`).
     *
     * @param key The search key.
     * @param comparator Strict "less than" comparator over `KeyType`. An
     *        entry's key `k` is considered `< key` iff
     *        `comparator(k, key)` is `true`.
     *
     * @return The index `i` in `[0, get_size()]` such that all entries at
     *         indices `< i` have keys `< key`, and all entries at indices
     *         `>= i` (if any) have keys `>= key`. Returns `get_size()` if
     *         every key on this page is `< key`.
     */
    int key_index(const KeyType& key, const KeyComparator& comparator) const;

    /**
     * @brief Looks up the value associated with `key` on this page.
     *
     * @param key The search key.
     * @param[out] result If the key is found, `*result` is set to the
     *        corresponding value. Left unmodified if the key is not
     *        found. Must not be `nullptr`.
     * @param comparator Strict "less than" comparator over `KeyType`,
     *        consistent with `key_index`.
     *
     * @return `true` if `key` was found on this page (and `*result` was
     *         written), `false` otherwise.
     */
    bool lookup(const KeyType& key, ValueType* result, const KeyComparator& comparator) const;

    /**
     * @brief Inserts a new (key, value) pair into this page, preserving
     *        ascending key order.
     *
     * Finds the insertion point via `key_index`, shifts subsequent
     * entries one slot to the right, and writes `(key, value)` at that
     * position. Increments `get_size()` by one. Does NOT check whether
     * this overflows `get_max_size()` - the caller
     * (`BPlusTree::insert_into_leaf`) is responsible for calling
     * `split_leaf`/`move_half_to` afterwards if
     * `get_size() > get_max_size()`.
     *
     * If `key` already exists on this page, behavior follows the
     * `BPlusTree`-level uniqueness contract: duplicate keys are expected
     * to be rejected by the caller (`BPlusTree::insert` returns `false`
     * without calling this method again) rather than silently allowing
     * two entries with the same key. This method itself does not perform
     * the duplicate check - it always inserts at `key_index(key,
     * comparator)`.
     *
     * @param key The key to insert.
     * @param value The value (RID) to associate with `key`.
     * @param comparator Strict "less than" comparator over `KeyType`,
     *        consistent with `key_index`.
     *
     * @return The new `get_size()` value after the insertion (i.e. the
     *         size including the just-inserted pair).
     */
    int insert(const KeyType& key, const ValueType& value, const KeyComparator& comparator);

    /**
     * @brief Removes the entry for `key` from this page, if present.
     *
     * Finds `key` via `key_index`; if present, shifts all subsequent
     * entries one slot to the left and decrements `get_size()` by one.
     * Does NOT itself trigger or perform coalesce/redistribute on
     * underflow - the caller (`BPlusTree::remove` /
     * `coalesce_or_redistribute`) is responsible for checking
     * `get_size() < get_max_size() / 2` (or the project's chosen
     * underflow threshold) afterwards.
     *
     * @param key The key to remove.
     * @param comparator Strict "less than" comparator over `KeyType`,
     *        consistent with `key_index`.
     *
     * @return `true` if `key` was found and removed, `false` if `key`
     *         was not present on this page (in which case the page is
     *         left unchanged).
     */
    bool remove(const KeyType& key, const KeyComparator& comparator);

    /**
     * @brief Moves the second half of this page's entries to `recipient`,
     *        as part of splitting a full leaf page.
     *
     * Moves entries at indices `[get_size() / 2, get_size())` (i.e. the
     * upper half, using integer division to compute the split point) to
     * `recipient`, which must be an empty, freshly-`init()`-ed leaf page.
     * After the call, `get_size()` on this page is reduced by the number of
     * moved entries, and `recipient->get_size()` equals that count.
     *
     * For an even `get_size()`, both halves are equal
     * (`get_size() / 2` entries each). For an odd `get_size()`, integer
     * division rounds the split point down, so `this` (the left page)
     * keeps `floor(get_size() / 2)` entries and `recipient` (the right
     * page) receives `ceil(get_size() / 2)` entries - i.e. `recipient`
     * gets the strictly larger half when the original size is odd.
     *
     * Also splices `recipient` into the next_page_id linked list (see the
     * class-level section): sets `recipient->set_next_page_id(this->
     * get_next_page_id())` and then `this->set_next_page_id(recipient->
     * get_page_id())`.
     *
     * The caller (`BPlusTree::split_leaf`) is responsible for then
     * inserting `(recipient's first key, recipient->get_page_id())` into
     * the shared parent via `insert_into_parent`.
     *
     * @param recipient The destination leaf page, which must already be
     *        initialized (via `init()`) and empty
     *        (`recipient->get_size() == 0`).
     */
    void move_half_to(BPlusTreeLeafPage* recipient);

private:
    /**
     * @brief Number of (key, value) slots available in `array_`.
     *
     * Derived from the remaining space in the `PAGE_SIZE`-byte page buffer
     * after subtracting the inherited `BPlusTreePage` header
     * (`sizeof(BPlusTreePage)`) and this class's own `next_page_id_` field
     * (`sizeof(page_id_t)`). This is the hard upper bound on `max_size`
     * passed to `init()` - `BPlusTree` may choose a smaller `max_size` for
     * easier testing of splits, but never a larger one (it would not fit
     * in the page).
     */
    static constexpr size_t LEAF_PAGE_SLOT_CNT =
        (PAGE_SIZE - sizeof(BPlusTreePage) - sizeof(page_id_t)) / sizeof(std::pair<KeyType, ValueType>);

    /**
     * @brief page_id of the next leaf page in key order, or
     *        `INVALID_PAGE_ID` if this is the right-most leaf.
     *
     * See the class-level "next_page_id linked list" section.
     */
    page_id_t next_page_id_ = INVALID_PAGE_ID;

    /**
     * @brief Flexible array of (key, value) pairs, kept in ascending key
     *        order (per `KeyComparator`) within `[0, get_size())`.
     *
     * Entries at indices `>= get_size()` are unused/stale and must not be
     * read.
     */
    std::pair<KeyType, ValueType> array_[LEAF_PAGE_SLOT_CNT];
};

}  // namespace minidb
