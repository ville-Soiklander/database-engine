#pragma once

#include <cstddef>

#include "common/config.hpp"
#include "common/types.hpp"
#include "index/b_plus_tree_page.hpp"

/**
 * @file b_plus_tree_internal_page.hpp
 * @brief Internal (non-leaf) node page of a B+Tree index.
 *
 * An internal page stores `size_` child pointers (`page_id_t`) and
 * `size_ - 1` separator keys, used to route a search key to the correct
 * child subtree. See the class-level documentation of
 * `BPlusTreeInternalPage` for the exact layout convention.
 */

namespace minidb {

class BufferPoolManager;

/**
 * @brief An internal (non-leaf) node of a B+Tree index.
 *
 * `BPlusTreeInternalPage` overlays the raw `Page::data` buffer (a
 * `char[PAGE_SIZE]` array, see `buffer/page.hpp`) via `reinterpret_cast`.
 * Its first `sizeof(BPlusTreePage)` bytes are the common header (inherited
 * from `BPlusTreePage`); the remaining bytes hold a flexible array of
 * (key, child page_id) pairs.
 *
 * ## Index-0-key convention
 *
 * An internal page with `N = get_size()` children (`page_id_t` values at
 * indices `[0, N)`) stores `N - 1` *meaningful* separator keys at indices
 * `[1, N)`. **The key at index 0 is an unused sentinel** - it does not
 * separate anything, because there is no child to the left of
 * `value_at(0)`. Conceptually:
 *
 * ```
 * children:  [ child_0 ]  key_1  [ child_1 ]  key_2  [ child_2 ] ... key_{N-1} [ child_{N-1} ]
 * keys:      [ key_0=?  , key_1 , key_2 , ... , key_{N-1} ]   (key_0 unused)
 * ```
 *
 * A search for `key` descends into:
 * - `child_0` if `key < key_1`,
 * - `child_i` (for `1 <= i <= N-2`) if `key_i <= key < key_{i+1}`,
 * - `child_{N-1}` if `key >= key_{N-1}`.
 *
 * This convention keeps the number of keys and number of children
 * naturally paired at the same index (`value_at(i)` is the child reached
 * when `key_at(i) <= key < key_at(i+1)`, with `key_at(0)` conceptually
 * `-infinity`), which simplifies `insert_node_after` /
 * `populate_new_root` / `remove` (they only ever shift parallel
 * (key, value) pairs, never need to special-case "the children array has
 * one more element than the keys array").
 *
 * ## Storage layout and sizing (left to Step 2)
 *
 * The (key, child page_id) pairs are expected to be stored as a flexible
 * array immediately following the `BPlusTreePage` header within the page's
 * `PAGE_SIZE`-byte buffer, e.g. conceptually:
 *
 * ```cpp
 * // Conceptual layout - exact field name/placement decided in Step 2.
 * KeyType key_array_[INTERNAL_PAGE_SLOT_CNT];
 * page_id_t value_array_[INTERNAL_PAGE_SLOT_CNT];
 * ```
 *
 * where `INTERNAL_PAGE_SLOT_CNT` is a `constexpr` derived from
 * `PAGE_SIZE`, `sizeof(BPlusTreePage)`, `sizeof(KeyType)`, and
 * `sizeof(page_id_t)`, e.g.:
 *
 * ```cpp
 * static constexpr size_t INTERNAL_PAGE_SLOT_CNT =
 *     (PAGE_SIZE - sizeof(BPlusTreePage)) / (sizeof(KeyType) + sizeof(page_id_t));
 * ```
 *
 * `init()` is expected to set `max_size` to a value `<= INTERNAL_PAGE_SLOT_CNT`
 * (the `BPlusTree` constructor may pass a smaller `internal_max_size` for
 * easier testing of splits, as the BusTub-style tests do). The exact
 * field layout, padding and casting details are left to the Step 2
 * implementer; this header only fixes the *semantics* of each method.
 *
 * ## ValueType
 *
 * For this module, `ValueType = page_id_t` (child page identifiers). The
 * class remains a template over `ValueType` for symmetry with
 * `BPlusTreeLeafPage` and in case a future module needs a differently
 * typed internal page.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
class BPlusTreeInternalPage : public BPlusTreePage {
public:
    /**
     * @brief Initializes this page as an empty internal node.
     *
     * Must be called once, immediately after the page is obtained via
     * `BufferPoolManager::new_page()`, before any other method on this
     * page is used. Sets the inherited `BPlusTreePage` header fields
     * (`page_type_ = IndexPageType::INTERNAL_PAGE`, `size_ = 0`,
     * `max_size_ = max_size`, `parent_page_id_ = parent_id`,
     * `page_id_ = page_id`) and leaves the key/value arrays in a
     * zero-initialized (or otherwise well-defined but empty) state.
     *
     * @param page_id This page's own `page_id_t` (as returned by
     *        `BufferPoolManager::new_page()`).
     * @param parent_id The `page_id_t` of this page's parent node, or
     *        `INVALID_PAGE_ID` if this page is (becoming) the root.
     * @param max_size The maximum number of children this page may hold
     *        before it must be split. Expected to be
     *        `<= INTERNAL_PAGE_SLOT_CNT` (see the class-level layout
     *        note).
     */
    void init(page_id_t page_id, page_id_t parent_id, int max_size);

    /**
     * @brief Returns the separator key stored at the given index.
     *
     * @param index Index in `[0, get_size())`. Per the index-0-key
     *        convention, the key at index 0 is an unused sentinel and its
     *        value is unspecified/meaningless - callers should not rely
     *        on `key_at(0)` for routing decisions.
     *
     * @return A copy of the key stored at `index`.
     */
    KeyType key_at(int index) const;

    /**
     * @brief Overwrites the separator key stored at the given index.
     *
     * @param index Index in `[0, get_size())`.
     * @param key The new key value to store at `index`.
     */
    void set_key_at(int index, const KeyType& key);

    /**
     * @brief Returns the child page_id stored at the given index.
     *
     * @param index Index in `[0, get_size())`.
     *
     * @return The child `page_id_t` stored at `index`.
     */
    ValueType value_at(int index) const;

    /**
     * @brief Overwrites the child page_id stored at the given index.
     *
     * @param index Index in `[0, get_size())`.
     * @param value The new child `page_id_t` to store at `index`.
     */
    void set_value_at(int index, const ValueType& value);

    /**
     * @brief Finds the index at which a given child page_id is stored.
     *
     * Used after a child page splits: the parent needs to find where its
     * old pointer to that child lives, so it can insert the new sibling's
     * pointer immediately after it (`insert_node_after`).
     *
     * @param value The child `page_id_t` to search for.
     *
     * @return The index `i` in `[0, get_size())` such that
     *         `value_at(i) == value`, or `-1` if `value` is not found
     *         among this page's children.
     */
    int value_index(const ValueType& value) const;

    /**
     * @brief Finds which child subtree to descend into for a search key.
     *
     * Performs the routing decision described in the class-level
     * "Index-0-key convention" section: finds the largest index `i` such
     * that `key_at(i) <= key` (using `comparator` for the `<=`
     * comparison, i.e. `!comparator(key, key_at(i))`), considering only
     * indices `[1, get_size())` since `key_at(0)` is the unused sentinel,
     * and returns `value_at(i)`. If `key < key_at(1)` (or `get_size() ==
     * 1`, i.e. there are no meaningful keys yet), returns `value_at(0)`.
     *
     * @param key The search key.
     * @param comparator Strict "less than" comparator over `KeyType`,
     *        consistent with the one used by `BPlusTree` and by
     *        `BPlusTreeLeafPage::key_index`.
     *
     * @return The `page_id_t` of the child subtree that may contain
     *         `key`.
     */
    ValueType lookup(const KeyType& key, const KeyComparator& comparator) const;

    /**
     * @brief Populates a brand-new root page with exactly one separator
     *        key and two children.
     *
     * Called by `BPlusTree::insert_into_parent` when the old root (a leaf
     * or internal page) just split and there was no parent to insert the
     * new sibling into - a new root must be created. After this call,
     * `get_size() == 2`, `value_at(0) == old_value`,
     * `value_at(1) == new_value`, and `key_at(1) == new_key` (`key_at(0)`
     * remains the unused sentinel).
     *
     * @param old_value The `page_id_t` of the previous root, which
     *        becomes this new root's first (leftmost) child.
     * @param new_key The separator key between `old_value` and
     *        `new_value`.
     * @param new_value The `page_id_t` of the newly created sibling page,
     *        which becomes this new root's second child.
     */
    void populate_new_root(const ValueType& old_value, const KeyType& new_key,
                            const ValueType& new_value);

    /**
     * @brief Inserts a new (key, child page_id) pair immediately after an
     *        existing child pointer.
     *
     * Used when a child page splits: the parent finds its pointer to the
     * old (now-smaller) child via `value_index(old_value)`, and inserts
     * the new sibling's `(new_key, new_value)` pair at the position right
     * after it, shifting subsequent entries one slot to the right. Does
     * NOT check whether this overflows `get_max_size()` - the caller
     * (`BPlusTree::insert_into_parent`) is responsible for calling
     * `split_internal`/`move_half_to` afterwards if
     * `get_size() > get_max_size()`.
     *
     * @param old_value The `page_id_t` of the existing child after which
     *        the new pair is inserted. Must be present on this page
     *        (`value_index(old_value) != -1`).
     * @param new_key The separator key for the newly inserted child.
     * @param new_value The `page_id_t` of the newly inserted child.
     *
     * @return The new `get_size()` value after the insertion (i.e. the
     *         size including the just-inserted pair).
     */
    int insert_node_after(const ValueType& old_value, const KeyType& new_key,
                           const ValueType& new_value);

    /**
     * @brief Removes the (key, child page_id) pair at the given index.
     *
     * Shifts all subsequent entries one slot to the left and decrements
     * `get_size()` by one. Used during `coalesce_or_redistribute` when a
     * child page is merged into its sibling and the parent's pointer to
     * the now-empty child (and its associated separator key) must be
     * dropped.
     *
     * @param index Index in `[0, get_size())` of the entry to remove.
     */
    void remove(int index);

    /**
     * @brief Moves the second half of this page's entries to `recipient`,
     *        as part of splitting a full internal page.
     *
     * Moves entries at indices `[get_size() / 2, get_size())` (i.e. the
     * upper half, with the split point computed via integer division
     * which rounds down) to `recipient`. For an even `get_size()`, both
     * halves are equal. For an *odd* `get_size() == N`, `this` (left)
     * keeps `floor(N / 2)` entries (indices `[0, N/2)`) and `recipient`
     * (right) receives `ceil(N / 2)` entries (indices `[N/2, N)`) - i.e.
     * the recipient gets the (possibly) larger half for odd sizes.
     * `recipient` must be an empty, freshly-`init()`-ed internal page.
     * After the call, `get_size()` on this page is reduced by the number
     * of moved entries, and `recipient->get_size()` equals that count.
     *
     * For every moved child page_id, this method updates that child
     * page's `parent_page_id_` (via `BufferPoolManager::fetch_page` +
     * `set_parent_page_id` + `unpin_page` with the dirty flag set) to
     * point at `recipient->get_page_id()`, since the child now belongs to
     * a different parent page. This is why `bpm` is required.
     *
     * The caller (`BPlusTree::split_internal`) is responsible for then
     * inserting `(recipient's first remaining separator key,
     * recipient->get_page_id())` into the shared parent via
     * `insert_into_parent`.
     *
     * @param recipient The destination internal page, which must already
     *        be initialized (via `init()`) and empty
     *        (`recipient->get_size() == 0`).
     * @param bpm The `BufferPoolManager` used to fetch and update the
     *        `parent_page_id_` of every moved child page.
     */
    void move_half_to(BPlusTreeInternalPage* recipient, BufferPoolManager* bpm);

private:
    /**
     * @brief Maximum number of (key, child page_id) slots that fit in the
     *        space remaining after the inherited `BPlusTreePage` header.
     *
     * WHY this formula: the page-overlay layout is
     * `[BPlusTreePage header][key_array_][value_array_]`, both arrays
     * sized `INTERNAL_PAGE_SLOT_CNT`. Each "slot" therefore costs
     * `sizeof(KeyType) + sizeof(ValueType)` bytes (one key + one child
     * page_id), and the number of slots that fit is the remaining space
     * divided by that per-slot cost. `init()`'s `max_size` parameter is
     * expected to be `<= INTERNAL_PAGE_SLOT_CNT` (see the class-level
     * "Storage layout and sizing" note); this constant is the hard upper
     * bound enforced by `static_assert` at the bottom of the .cpp.
     */
    static constexpr size_t INTERNAL_PAGE_SLOT_CNT =
        (PAGE_SIZE - sizeof(BPlusTreePage)) / (sizeof(KeyType) + sizeof(ValueType));

    /**
     * @brief Separator keys, indices `[0, INTERNAL_PAGE_SLOT_CNT)`.
     *
     * Only indices `[0, get_size())` are meaningful storage; of those,
     * index 0 is the unused sentinel described in the class-level
     * "Index-0-key convention" section. Parallel to `value_array_`: the
     * pair `(key_array_[i], value_array_[i])` is always moved/shifted
     * together.
     */
    KeyType key_array_[INTERNAL_PAGE_SLOT_CNT];

    /**
     * @brief Child page_id pointers, indices `[0, INTERNAL_PAGE_SLOT_CNT)`.
     *
     * Only indices `[0, get_size())` are meaningful storage. See
     * `key_array_` for the parallel-array convention.
     */
    ValueType value_array_[INTERNAL_PAGE_SLOT_CNT];
};

}  // namespace minidb
