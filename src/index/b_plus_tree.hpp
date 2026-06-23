#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "buffer/buffer_pool_manager.hpp"
#include "common/types.hpp"
#include "index/b_plus_tree_internal_page.hpp"
#include "index/b_plus_tree_leaf_page.hpp"
#include "index/b_plus_tree_page.hpp"

/**
 * @file b_plus_tree.hpp
 * @brief Public interface of the on-disk B+Tree index.
 *
 * `BPlusTree` is the top-level orchestrator for a single ordered index
 * (key -> value, where `ValueType = RID` for the table indexes built by
 * this module). It composes `BPlusTreeInternalPage` and
 * `BPlusTreeLeafPage` on top of pages obtained from a
 * `BufferPoolManager`, implementing point lookups, range scans, inserts
 * (with node splitting) and removes (with coalesce/redistribute on
 * underflow).
 */

namespace minidb {

/**
 * @brief An on-disk B+Tree index mapping `KeyType` to `ValueType`.
 *
 * ## Overall algorithm
 *
 * - **Point lookup** (`get_value`): starting from `root_page_id_`,
 *   repeatedly call `BPlusTreeInternalPage::lookup(key, comparator_)` to
 *   pick the next child page_id, descending one level per step
 *   (`find_leaf_page`), until a leaf page is reached. Then call
 *   `BPlusTreeLeafPage::lookup` on that leaf.
 * - **Range scan** (`Iterator`): `begin()` / `begin(key)` descend to the
 *   left-most leaf / the leaf containing the first key `>= key` (via
 *   `find_leaf_page`), and position the iterator at the corresponding
 *   in-leaf index. `operator++` advances the in-leaf index; when it runs
 *   past the end of the current leaf, the iterator follows
 *   `BPlusTreeLeafPage::get_next_page_id()` to continue on the next leaf
 *   (fetching it via `buffer_pool_manager_`), or becomes `is_end()` if
 *   there is no next leaf.
 * - **Insert** (`insert`): if the tree is empty
 *   (`root_page_id_ == INVALID_PAGE_ID`), `start_new_tree` allocates the
 *   first leaf page as the root. Otherwise `insert_into_leaf` descends to
 *   the target leaf and calls `BPlusTreeLeafPage::insert`. If this causes
 *   `get_size() > get_max_size()`, `split_leaf` allocates a new sibling
 *   leaf, moves the upper half of entries into it
 *   (`BPlusTreeLeafPage::move_half_to`), and `insert_into_parent` inserts
 *   a separator key for the new sibling into the parent internal page
 *   (which may itself overflow and require `split_internal`, recursing
 *   upward). If the split propagates past the current root,
 *   `insert_into_parent` allocates a brand-new root page
 *   (`BPlusTreeInternalPage::populate_new_root`) and updates
 *   `root_page_id_`.
 * - **Remove** (`remove`): descends to the target leaf and calls
 *   `BPlusTreeLeafPage::remove`. If this causes the leaf (or, after
 *   recursing upward, an internal page) to underflow
 *   (`get_size() < get_max_size() / 2`, or `get_size() < 2` for an
 *   internal page that is not the root), `coalesce_or_redistribute` either
 *   borrows an entry from a sibling (redistribute) or merges with a
 *   sibling and removes the now-empty page (coalesce), propagating the
 *   parent-key removal upward as needed. If the root becomes empty or
 *   ends up with a single child, the tree shrinks by one level
 *   (`root_page_id_` is updated, possibly to `INVALID_PAGE_ID` for an
 *   empty tree).
 *
 * ## Pin/unpin discipline
 *
 * Every `buffer_pool_manager_->fetch_page(...)` and
 * `buffer_pool_manager_->new_page()` call returns a *pinned* page and MUST
 * be matched by exactly one `buffer_pool_manager_->unpin_page(page_id,
 * is_dirty)` call once the caller is done reading/writing that page's
 * `data` buffer:
 *
 * - `is_dirty = true` if the method wrote to the page's `BPlusTreePage` /
 *   `BPlusTreeInternalPage` / `BPlusTreeLeafPage` overlay (e.g.
 *   `insert`, `remove`, `set_*`, `move_half_to`, `init`,
 *   `populate_new_root`); `is_dirty = false` if the page was only read
 *   (e.g. a lookup that did not match and is moving on to another page).
 * - Helper methods that fetch a page as part of their work (e.g.
 *   `find_leaf_page` fetching each internal page while descending) are
 *   expected to unpin every *intermediate* page they fetch themselves -
 *   only the page(s) that the helper's contract says it "returns" (e.g.
 *   `find_leaf_page`'s returned leaf `Page*`) remain pinned for the
 *   caller to unpin.
 * - `Iterator` holds a pinned leaf page for its entire lifetime (so that
 *   `operator*` can return a stable reference into that page's buffer).
 *   When the iterator advances past the end of a leaf, it must unpin the
 *   old leaf before (or immediately after) fetching and pinning the next
 *   one. `Iterator`'s destructor must unpin whatever leaf page it is
 *   currently holding, if any (an end iterator, or a default-constructed
 *   iterator, holds no page).
 * - Because of the above, every non-trivial method on this class should be
 *   reviewed for "does every `fetch_page`/`new_page` on this code path
 *   have a corresponding `unpin_page`, including on early-return/error
 *   paths?" - this is the most common source of buffer-pool leaks (pages
 *   that remain permanently pinned and can never be evicted).
 *
 * ## NOTE: single-threaded use only
 *
 * This module does **not** implement latch crabbing or any other
 * concurrency control: it assumes a single thread is calling `insert`,
 * `remove`, `get_value`, and iterating `Iterator`s at a time (no
 * concurrent mutation, and no concurrent reads during a mutation). This is
 * a deliberate, documented scope limitation for this module - the
 * `Page::rwlatch` member exists (see `buffer/page.hpp`) precisely so that
 * a *future* concurrency-control module can add proper latch-crabbing
 * (acquiring read/write latches top-down while descending, and releasing
 * ancestors' latches once "safe" - i.e. non-overflowing/non-underflowing -
 * nodes are reached) without changing this class's public interface.
 * Until that module exists, callers must serialize all access to a given
 * `BPlusTree` instance (e.g. behind a single mutex) if used from multiple
 * threads.
 */
template <typename KeyType, typename ValueType, typename KeyComparator = std::less<KeyType>>
class BPlusTree {
public:
    /**
     * @brief Creates a (possibly empty) B+Tree index handle.
     *
     * Does not allocate any pages by itself - the tree starts with
     * `root_page_id_ == INVALID_PAGE_ID` (empty tree) and the first leaf
     * page is allocated lazily by `start_new_tree` on the first
     * `insert`.
     *
     * @param name A human-readable name for this index (e.g. the index's
     *        catalog name), used only for diagnostics/debugging - not
     *        persisted as part of the on-disk page format in this module.
     * @param bpm The `BufferPoolManager` used for all page I/O performed
     *        by this tree. Not owned - must remain alive for the entire
     *        lifetime of this `BPlusTree` instance.
     * @param cmp The key comparator (`KeyComparator`), defining the
     *        ascending order used by all leaf pages and the routing
     *        logic of all internal pages. Stored by value.
     * @param leaf_max_size The maximum number of (key, value) pairs a
     *        leaf page may hold before it is split. Passed to
     *        `BPlusTreeLeafPage::init` whenever a new leaf page is
     *        created.
     * @param internal_max_size The maximum number of (key, child page_id)
     *        pairs an internal page may hold before it is split. Passed
     *        to `BPlusTreeInternalPage::init` whenever a new internal page
     *        is created.
     * @param existing_root_page_id Reopens an already-populated tree whose
     *        root page (leaf or internal) is already at this `page_id` -
     *        used by `Catalog::load_catalog()` to restore a persisted
     *        index after a restart, since every B+Tree page allocated by
     *        a prior process is already durable on disk (ordinary pages
     *        in the same file/buffer pool as everything else) and only
     *        the in-memory `BPlusTree` handle itself needs to be
     *        recreated. Defaults to `INVALID_PAGE_ID`, which preserves the
     *        original "start empty, allocate the first leaf lazily on the
     *        first `insert`" behavior for every existing caller.
     */
    BPlusTree(const std::string& name, BufferPoolManager* bpm, KeyComparator cmp,
              int leaf_max_size, int internal_max_size,
              page_id_t existing_root_page_id = INVALID_PAGE_ID);

    /**
     * @brief Inserts a (key, value) pair into the index.
     *
     * If the tree is currently empty, allocates the first leaf page as
     * the root (`start_new_tree`). Otherwise descends to the appropriate
     * leaf and inserts there (`insert_into_leaf`), splitting nodes and
     * propagating a new separator key upward as needed (see the
     * class-level "Overall algorithm" section).
     *
     * Duplicate keys are rejected: if `key` already exists anywhere in
     * the index, no insertion happens and `false` is returned.
     *
     * @param key The key to insert.
     * @param value The value (RID) to associate with `key`.
     *
     * @return `true` if the (key, value) pair was inserted, `false` if
     *         `key` already existed in the index (no change made).
     */
    bool insert(const KeyType& key, const ValueType& value);

    /**
     * @brief Removes the entry for `key` from the index, if present.
     *
     * Descends to the leaf that would contain `key` and removes it if
     * found (`BPlusTreeLeafPage::remove`). If this causes the leaf (or,
     * after recursing upward, an ancestor internal page) to underflow,
     * `coalesce_or_redistribute` rebalances the tree (see the class-level
     * "Overall algorithm" section). If the index becomes empty as a
     * result, `root_page_id_` is reset to `INVALID_PAGE_ID`.
     *
     * @param key The key to remove.
     *
     * @return `true` if `key` was found and removed, `false` if `key`
     *         was not present in the index (no change made).
     */
    bool remove(const KeyType& key);

    /**
     * @brief Looks up all values associated with `key`.
     *
     * Since this index rejects duplicate keys on `insert`, `*result`
     * will contain at most one element on a successful lookup. The
     * `std::vector<ValueType>*` return shape is kept for forward
     * compatibility with a possible future non-unique index variant and
     * mirrors common B+Tree reference implementations.
     *
     * @param key The key to look up.
     * @param[out] result Existing elements are preserved; on a successful
     *        lookup, the matching value is appended via `push_back`. Left
     *        unmodified if `key` is not found. Must not be `nullptr`.
     *
     * @return `true` if `key` was found (and a value was appended to
     *         `*result`), `false` if the index is empty or `key` was not
     *         found.
     */
    bool get_value(const KeyType& key, std::vector<ValueType>* result);

    /**
     * @brief Returns this tree's current root page_id.
     *
     * Used by `Catalog::persist_catalog()` to serialize an index's current
     * root page so a later process can pass it back to the
     * `existing_root_page_id` constructor parameter and resume using the
     * same on-disk tree without rebuilding it.
     *
     * @return `root_page_id_` - `INVALID_PAGE_ID` if the tree is empty
     *         (no `insert` has ever succeeded), otherwise the page_id of
     *         the current root (leaf or internal) page.
     */
    page_id_t get_root_page_id() const;

    /**
     * @brief Forward iterator over (key, value) pairs in ascending key
     *        order.
     *
     * An `Iterator` represents a position within a single leaf page: it
     * holds a pinned `Page*` for that leaf (fetched from
     * `buffer_pool_manager_`) plus an in-leaf index. `operator*` returns
     * a reference into that leaf page's overlay buffer
     * (`BPlusTreeLeafPage::get_item`), so the reference remains valid only
     * until the iterator advances past that entry (or is destroyed).
     *
     * `Iterator` is constructed only by `BPlusTree::begin()`,
     * `BPlusTree::begin(key)`, and `BPlusTree::end()` - it holds a pointer
     * back to the owning `BPlusTree` (specifically, to
     * `buffer_pool_manager_`) so that `operator++` can fetch the next leaf
     * page via `BPlusTreeLeafPage::get_next_page_id()` when it runs past
     * the end of the current leaf.
     *
     * ## Pin lifetime
     *
     * While an `Iterator` holds a non-null leaf `Page*`, that page remains
     * pinned in the buffer pool. The pin is released (`unpin_page`) when:
     * - `operator++` moves on to the next leaf (the old leaf is unpinned
     *   before/while the new one is fetched), or
     * - the current leaf was the last one and the iterator becomes
     *   `is_end()` (the leaf is unpinned, and the internal `Page*`
     *   becomes `nullptr`), or
     * - the `Iterator` is destroyed while still holding a pinned leaf.
     *
     * An `is_end()` iterator (including the one returned by `end()`)
     * holds no pinned page.
     */
    class Iterator {
    public:
        /**
         * @brief Constructs an `is_end()` iterator that holds no page.
         *
         * WHY a default constructor is provided: `BPlusTree::end()`
         * returns such an iterator, and `Iterator` must be usable in
         * standard "compare against `end()`" loop idioms
         * (`for (auto it = tree.begin(); it != tree.end(); ++it)`),
         * which requires `Iterator` to be at least move-constructible and
         * comparable in this state.
         */
        Iterator();

        /**
         * @brief Destroys the iterator, unpinning its current leaf page
         *        (if any).
         *
         * If this iterator currently holds a pinned leaf `Page*` (i.e.
         * `!is_end()`), calls
         * `buffer_pool_manager_->unpin_page(leaf_page_id, false)`
         * (is_dirty = false) exactly once. Safe to call on an
         * `is_end()`/default-constructed iterator (no-op).
         */
        ~Iterator();

        /**
         * @brief Move constructor.
         *
         * Transfers ownership of the source iterator's pinned leaf page
         * (if any) to the new iterator; the source becomes `is_end()`
         * (holds no page) so that its destructor does not double-unpin.
         *
         * @param other The iterator to move from. Left in a valid but
         *        unspecified (`is_end()`) state.
         */
        Iterator(Iterator&& other) noexcept;

        /**
         * @brief Move assignment operator.
         *
         * If this iterator currently holds a pinned leaf page, it is
         * unpinned before taking ownership of `other`'s state. `other` is
         * left `is_end()` afterwards.
         *
         * @param other The iterator to move from.
         * @return `*this`.
         */
        Iterator& operator=(Iterator&& other) noexcept;

        /**
         * @brief The copy constructor is disabled.
         *
         * WHY: an `Iterator` represents exclusive ownership of one pin on
         * its current leaf page. Copying would either double-pin (two
         * live iterators independently unpinning the same pin count, an
         * under-count bug) or require an extra `fetch_page` call to
         * acquire a second, independent pin - the latter is possible in
         * principle but is not needed by any current caller, so copying
         * is disabled until a concrete use case requires it.
         */
        Iterator(const Iterator&) = delete;

        /**
         * @brief The copy assignment operator is disabled.
         *
         * Same rationale as the copy constructor.
         */
        Iterator& operator=(const Iterator&) = delete;

        /**
         * @brief Returns whether this iterator is past the last entry.
         *
         * @return `true` if there are no more entries to visit (this
         *         iterator was returned by `end()`, was advanced past the
         *         last entry of the last leaf, or is
         *         default-constructed), `false` if `operator*` may be
         *         called.
         */
        bool is_end() const;

        /**
         * @brief Returns the (key, value) pair at the current position.
         *
         * @return A const reference to the (key, value) pair, valid only
         *         until the iterator is advanced (`operator++`) or
         *         destroyed.
         *
         * @throws MiniDBException (or a `std::logic_error`-family
         *         exception - exact type left to Step 2, but it must be
         *         documented and consistent with this project's exception
         *         hierarchy) if `is_end()` is `true`. Step 2 implementers
         *         should pick one consistent failure mode (exception
         *         preferred over UB) and document it here.
         */
        const std::pair<KeyType, ValueType>& operator*();

        /**
         * @brief Advances the iterator to the next (key, value) pair in
         *        ascending key order.
         *
         * If the current leaf has more entries, simply advances the
         * in-leaf index. Otherwise, follows
         * `BPlusTreeLeafPage::get_next_page_id()`: unpins the current
         * leaf, and if there is a next leaf
         * (`next_page_id != INVALID_PAGE_ID`), fetches and pins it and
         * resets the in-leaf index to 0; if there is no next leaf, this
         * iterator becomes `is_end()`.
         *
         * Calling `operator++` on an `is_end()` iterator is a no-op (the
         * iterator remains `is_end()`) - Step 2 should document whether
         * this is enforced via an assertion/exception or is simply
         * harmless, but it must not crash or corrupt buffer-pool pin
         * counts.
         *
         * @return A reference to `*this`, now positioned at the next
         *         entry (or `is_end()`).
         */
        Iterator& operator++();

    private:
        // WHY private constructor: only BPlusTree::begin()/begin(key)/end()
        // are allowed to create non-default iterators, enforcing that every
        // pinned page obtained via fetch_page is correctly tracked by an
        // Iterator and eventually unpinned.
        Iterator(BufferPoolManager* bpm, Page* leaf_page, int index);
        friend class BPlusTree<KeyType, ValueType, KeyComparator>;

        /** @brief BufferPoolManager used for fetching next leaves and unpinning. */
        BufferPoolManager* bpm_ = nullptr;

        /**
         * @brief Currently-held leaf page (pinned), or nullptr when is_end().
         *
         * WHY nullptr encodes end: avoids a separate boolean field and
         * makes the is_end() test a single pointer comparison.
         */
        Page* leaf_page_ = nullptr;

        /** @brief Current position within the leaf page's entry array. */
        int index_ = 0;
    };

    /**
     * @brief Returns an iterator to the first (key, value) pair in
     *        ascending key order.
     *
     * Descends to the left-most leaf page (repeatedly following
     * `value_at(0)` from the root) and positions the iterator at index 0
     * of that leaf.
     *
     * @return An iterator positioned at the smallest key in the index, or
     *         `is_end()` if the index is empty
     *         (`root_page_id_ == INVALID_PAGE_ID`).
     */
    Iterator begin();

    /**
     * @brief Returns an iterator to the first (key, value) pair with key
     *        `>= key`.
     *
     * Descends via `find_leaf_page(key)` to the leaf that would contain
     * `key`, then uses `BPlusTreeLeafPage::key_index(key, comparator_)` to
     * find the first entry `>= key` within that leaf.
     *
     * @param key The starting key (inclusive). Need not exist in the
     *        index.
     *
     * @return An iterator positioned at the first entry with key
     *         `>= key`, or `is_end()` if the index is empty or every key
     *         in the index is `< key`.
     */
    Iterator begin(const KeyType& key);

    /**
     * @brief Returns the end-of-range sentinel iterator.
     *
     * @return An `is_end()` iterator holding no pinned page. Comparing
     *         any iterator returned by `begin()`/`begin(key)` against the
     *         result of `end()` (after enough `operator++` calls)
     *         eventually yields equality in the `is_end()` sense, per the
     *         usual "half-open range" iteration idiom.
     */
    Iterator end();

private:
    /**
     * @brief Human-readable name of this index, for diagnostics only.
     */
    std::string index_name_;

    /**
     * @brief page_id of the current root page (leaf or internal), or
     *        `INVALID_PAGE_ID` if the tree is empty.
     */
    page_id_t root_page_id_ = INVALID_PAGE_ID;

    /**
     * @brief The buffer pool used for all page I/O. Not owned - see the
     *        constructor's documentation.
     */
    BufferPoolManager* buffer_pool_manager_;

    /**
     * @brief Strict "less than" comparator over `KeyType`, defining the
     *        ascending order of all keys in this index.
     */
    KeyComparator comparator_;

    /**
     * @brief Maximum number of (key, value) pairs per leaf page before a
     *        split is triggered. Passed to `BPlusTreeLeafPage::init` for
     *        every newly created leaf.
     */
    int leaf_max_size_;

    /**
     * @brief Maximum number of (key, child page_id) pairs per internal
     *        page before a split is triggered. Passed to
     *        `BPlusTreeInternalPage::init` for every newly created
     *        internal page.
     */
    int internal_max_size_;

    /**
     * @brief Descends from the root to the leaf page that contains (or
     *        would contain) `key`.
     *
     * Starting at `root_page_id_`, repeatedly:
     * 1. `fetch_page` the current page_id.
     * 2. `reinterpret_cast` to `BPlusTreePage*` and check
     *    `is_leaf_page()`.
     * 3. If it is a leaf, stop and return this page (still pinned).
     * 4. Otherwise `reinterpret_cast` to the internal page type, call
     *    `lookup(key, comparator_)` to get the next child page_id, unpin
     *    the current (internal) page (`is_dirty = false` - lookup does
     *    not modify it), and continue with the child.
     *
     * Per the pin/unpin discipline (see the class-level section), every
     * *intermediate* internal page fetched during the descent is unpinned
     * by this method itself; only the final, returned leaf page remains
     * pinned for the caller.
     *
     * @param key The search key used to choose among children at each
     *        internal level.
     *
     * @return A pinned `Page*` for the leaf page that contains (or would
     *         contain) `key`, or `nullptr` if the tree is empty
     *         (`root_page_id_ == INVALID_PAGE_ID`).
     */
    Page* find_leaf_page(const KeyType& key);

    /**
     * @brief Allocates the first page of a new, empty tree as the root
     *        leaf, and inserts the first entry into it.
     *
     * Called by `insert` when `root_page_id_ == INVALID_PAGE_ID`.
     * Allocates a new page via `buffer_pool_manager_->new_page()`,
     * initializes it as a leaf (`BPlusTreeLeafPage::init` with
     * `parent_id = INVALID_PAGE_ID`, `max_size = leaf_max_size_`), inserts
     * `(key, value)` into it, sets `root_page_id_` to the new page's
     * page_id, and unpins the page (`is_dirty = true`).
     *
     * @param key The first key to insert.
     * @param value The first value to insert.
     */
    void start_new_tree(const KeyType& key, const ValueType& value);

    /**
     * @brief Inserts `(key, value)` into the appropriate leaf of a
     *        non-empty tree, splitting if necessary.
     *
     * Calls `find_leaf_page(key)` to locate the target leaf. If `key`
     * already exists on that leaf (`BPlusTreeLeafPage::lookup`), unpins
     * the leaf and returns `false` without modifying the tree. Otherwise
     * calls `BPlusTreeLeafPage::insert`; if the resulting
     * `get_size() > get_max_size()`, calls `split_leaf` (which itself
     * handles unpinning the original leaf and the new sibling, and
     * propagates the split via `insert_into_parent`). If no split was
     * needed, unpins the leaf with `is_dirty = true` and returns `true`.
     *
     * @param key The key to insert. Caller (`insert`) guarantees
     *        `root_page_id_ != INVALID_PAGE_ID`.
     * @param value The value to insert.
     *
     * @return `true` if the insertion succeeded, `false` if `key` already
     *         existed (no change made).
     */
    bool insert_into_leaf(const KeyType& key, const ValueType& value);

    /**
     * @brief Splits a full leaf page into two and propagates the new
     *        separator key to the parent.
     *
     * Allocates a new leaf page (`buffer_pool_manager_->new_page()`,
     * `BPlusTreeLeafPage::init` with the same `parent_id` as `leaf`'s
     * current parent and `max_size = leaf_max_size_`), calls
     * `leaf->move_half_to(new_leaf)` to move the upper half of entries
     * (this also splices `new_leaf` into the next_page_id linked list, see
     * `BPlusTreeLeafPage::move_half_to`), and then calls
     * `insert_into_parent(leaf, new_leaf->key_at(0), new_leaf)` to insert a
     * separator key for `new_leaf` into the shared parent (creating a new
     * root if `leaf` was the root).
     *
     * This method is responsible for unpinning both `leaf` and the newly
     * allocated `new_leaf` page (`is_dirty = true` for both) once
     * `insert_into_parent` returns.
     *
     * @param leaf Pointer to the overlay of the full leaf page that is
     *        being split. The underlying `Page` must currently be pinned
     *        by the caller (`insert_into_leaf`); this method takes over
     *        responsibility for unpinning it.
     */
    void split_leaf(BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>* leaf);

    /**
     * @brief Splits a full internal page into two and propagates the new
     *        separator key to the parent.
     *
     * Allocates a new internal page (`buffer_pool_manager_->new_page()`,
     * `BPlusTreeInternalPage::init` with the same `parent_id` as
     * `internal`'s current parent and `max_size = internal_max_size_`),
     * calls `internal->move_half_to(new_internal, buffer_pool_manager_)`
     * to move the upper half of entries (this also re-parents the moved
     * children, see `BPlusTreeInternalPage::move_half_to`), and then calls
     * `insert_into_parent(internal, new_internal->key_at(0), new_internal)`
     * to insert a separator key for `new_internal` into the shared parent
     * (creating a new root if `internal` was the root). Note that
     * `new_internal->key_at(0)` is the moved-up separator and becomes the
     * unused index-0 sentinel on `new_internal` per the index-0-key
     * convention - the caller must not also leave a duplicate copy of it
     * within `new_internal`'s "meaningful" keys.
     *
     * This method is responsible for unpinning both `internal` and the
     * newly allocated `new_internal` page (`is_dirty = true` for both)
     * once `insert_into_parent` returns.
     *
     * @param internal Pointer to the overlay of the full internal page
     *        that is being split. The underlying `Page` must currently be
     *        pinned by the caller; this method takes over responsibility
     *        for unpinning it.
     */
    void split_internal(BPlusTreeInternalPage<KeyType, page_id_t, KeyComparator>* internal);

    /**
     * @brief Inserts a new separator key and child pointer into the
     *        parent of a just-split node, creating a new root if needed.
     *
     * If `old_node` (the just-split, "left" node) was the root
     * (`old_node->is_root_page()`), allocates a brand-new root internal
     * page (`buffer_pool_manager_->new_page()`,
     * `BPlusTreeInternalPage::init` with `parent_id = INVALID_PAGE_ID`,
     * `max_size = internal_max_size_`), calls
     * `populate_new_root(old_node->get_page_id(), key,
     * new_node->get_page_id())` on it, updates `root_page_id_` to the new
     * root's page_id, sets both `old_node` and `new_node`'s
     * `parent_page_id_` to the new root's page_id, and unpins the new root
     * (`is_dirty = true`).
     *
     * Otherwise, fetches `old_node`'s parent
     * (`old_node->get_parent_page_id()`), calls
     * `insert_node_after(old_node->get_page_id(), key,
     * new_node->get_page_id())` on it, sets `new_node`'s
     * `parent_page_id_` to that parent's page_id, and - if the parent's
     * `get_size() > get_max_size()` as a result - calls `split_internal`
     * on the parent (which recurses into this method again for the
     * grandparent). Unpins the parent (`is_dirty = true`) once done,
     * unless `split_internal` already took ownership of unpinning it (see
     * `split_internal`'s documentation - exact unpin ownership between
     * this method and `split_internal` is an implementation detail for
     * Step 2 to settle consistently).
     *
     * @param old_node The left ("original") node that was just split.
     *        Its `BPlusTreePage` header fields (`parent_page_id_`)
     *        determine whether a new root is needed.
     * @param key The separator key for `new_node`.
     * @param new_node The right ("new sibling") node produced by the
     *        split.
     */
    void insert_into_parent(BPlusTreePage* old_node, const KeyType& key, BPlusTreePage* new_node);

    /**
     * @brief Rebalances the tree after `node` has underflowed
     *        (`get_size()` below the minimum threshold), via
     *        redistribution or coalescing with a sibling.
     *
     * Underflow thresholds: a leaf page has underflowed if
     * `get_size() < leaf_max_size_ / 2` (Step 2 may adjust the exact
     * ceil/floor rounding); an internal page has underflowed if
     * `get_size() < internal_max_size_ / 2`, except the root, which is
     * allowed to have as few as 1 child (internal root) or 0 entries
     * (empty leaf root, meaning the whole tree is now empty).
     *
     * If `node` is the root, this method instead handles root-shrinking:
     * - If `node` is an internal root with exactly 1 child, that child
     *   becomes the new root (`root_page_id_` updated,
     *   `parent_page_id_ = INVALID_PAGE_ID` set on it) and `node`'s page
     *   is deallocated/discarded.
     * - If `node` is a leaf root with 0 entries, the tree becomes empty
     *   (`root_page_id_ = INVALID_PAGE_ID`).
     *
     * Otherwise, fetches `node`'s parent and a sibling (preferring, e.g.,
     * the left sibling if it exists, else the right sibling - exact choice
     * left to Step 2 but must be documented there):
     * - **Redistribute**: if the sibling has more than the minimum number
     *   of entries, move one entry from the sibling to `node` (and update
     *   the shared separator key in the parent accordingly). No further
     *   propagation needed.
     * - **Coalesce**: otherwise, merge `node`'s entries into the sibling
     *   (or vice versa), remove the now-empty page from the parent
     *   (`BPlusTreeInternalPage::remove`), deallocate the emptied page,
     *   and recursively call `coalesce_or_redistribute` on the parent if
     *   *it* has now underflowed.
     *
     * This method is responsible for unpinning every page it fetches
     * (`node`, parent, sibling) with the appropriate `is_dirty` flag
     * before returning.
     *
     * @param node Pointer to the overlay of the page that has underflowed.
     *        The underlying `Page` must currently be pinned by the caller
     *        (`remove`, or a recursive call from this method itself for
     *        an ancestor); this method takes over responsibility for
     *        unpinning it.
     */
    void coalesce_or_redistribute(BPlusTreePage* node);
};

}  // namespace minidb
