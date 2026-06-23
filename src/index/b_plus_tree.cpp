/**
 * @file b_plus_tree.cpp
 * @brief Implements the insert/lookup/iterator side of `BPlusTree`.
 *
 * This translation unit covers: constructor, `get_value`, `insert`,
 * `start_new_tree`, `insert_into_leaf`, `split_leaf`, `split_internal`,
 * `insert_into_parent`, `find_leaf_page`, `begin()`, `begin(key)`, `end()`,
 * and the full `Iterator` class (default ctor, dtor, move ctor, move
 * assignment, `is_end`, `operator*`, `operator++`).
 *
 * The `remove` and `coalesce_or_redistribute` methods are intentionally
 * omitted here; they are implemented in `b_plus_tree_remove.cpp` which is
 * compiled as a separate translation unit but shares the same explicit
 * template instantiation, so there is no ODR violation.
 *
 * See `b_plus_tree.hpp` for the full algorithmic description and
 * pin/unpin discipline contract.
 */

#include "index/b_plus_tree.hpp"

#include <stdexcept>

#include "buffer/buffer_pool_manager.hpp"
#include "buffer/page.hpp"
#include "common/logger.hpp"
#include "common/types.hpp"
#include "index/b_plus_tree_internal_page.hpp"
#include "index/b_plus_tree_leaf_page.hpp"
#include "index/b_plus_tree_page.hpp"

namespace minidb {

// ---------------------------------------------------------------------------
// Convenience type aliases used throughout this file.
// ---------------------------------------------------------------------------

template <typename KeyType, typename ValueType, typename KeyComparator>
using InternalPage = BPlusTreeInternalPage<KeyType, page_id_t, KeyComparator>;

template <typename KeyType, typename ValueType, typename KeyComparator>
using LeafPage = BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>;

// ---------------------------------------------------------------------------
// BPlusTree constructor
// ---------------------------------------------------------------------------

/**
 * @brief Implements the constructor documented in b_plus_tree.hpp.
 *
 * @param name  Human-readable index name (diagnostics only, not persisted).
 * @param bpm   BufferPoolManager used for all page I/O. Not owned.
 * @param cmp   Key comparator defining ascending order.
 * @param leaf_max_size     Capacity of each leaf page before splitting.
 * @param internal_max_size Capacity of each internal page before splitting.
 * @param existing_root_page_id Root page_id of an already-populated tree to
 *        reopen, or INVALID_PAGE_ID (the default) to start an empty tree.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
BPlusTree<KeyType, ValueType, KeyComparator>::BPlusTree(const std::string& name,
                                                         BufferPoolManager* bpm,
                                                         KeyComparator cmp,
                                                         int leaf_max_size,
                                                         int internal_max_size,
                                                         page_id_t existing_root_page_id)
    : index_name_(name),
      // WHY: passing existing_root_page_id lets a caller (e.g.
      // Catalog::load_catalog()) reattach this handle to a tree whose pages
      // are already durable on disk from a prior process, instead of always
      // starting empty. The default value (INVALID_PAGE_ID) preserves the
      // original "start empty, allocate lazily on first insert" behavior.
      root_page_id_(existing_root_page_id),
      buffer_pool_manager_(bpm),
      comparator_(cmp),
      leaf_max_size_(leaf_max_size),
      internal_max_size_(internal_max_size) {}

// ---------------------------------------------------------------------------
// Iterator – private constructor (callable only by BPlusTree)
// ---------------------------------------------------------------------------

/**
 * @brief Private constructor used by begin() / begin(key) factories.
 *
 * @param bpm        BufferPoolManager for advancing and unpinning pages.
 * @param leaf_page  Already-pinned leaf Page*, or nullptr for is_end().
 * @param index      Initial in-leaf position (0-based).
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
BPlusTree<KeyType, ValueType, KeyComparator>::Iterator::Iterator(BufferPoolManager* bpm,
                                                                   Page* leaf_page,
                                                                   int index)
    : bpm_(bpm), leaf_page_(leaf_page), index_(index) {}

// ---------------------------------------------------------------------------
// Iterator – public special members
// ---------------------------------------------------------------------------

/**
 * @brief Default constructor — produces an is_end() iterator holding no page.
 *
 * @brief Implements the contract in b_plus_tree.hpp.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
BPlusTree<KeyType, ValueType, KeyComparator>::Iterator::Iterator()
    : bpm_(nullptr), leaf_page_(nullptr), index_(0) {}

/**
 * @brief Destroys the iterator, unpinning the currently held leaf page if any.
 *
 * @brief Implements the contract in b_plus_tree.hpp.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
BPlusTree<KeyType, ValueType, KeyComparator>::Iterator::~Iterator() {
    // WHY: if we hold a page, we must release the pin so the buffer pool can
    // eventually evict the frame.  is_end() iterators (leaf_page_ == nullptr)
    // and default-constructed iterators hold no page, so the unpin is skipped.
    if (leaf_page_ != nullptr) {
        bpm_->unpin_page(leaf_page_->page_id, /*is_dirty=*/false);
        leaf_page_ = nullptr;
    }
}

/**
 * @brief Move constructor — steals the source's pinned page so its destructor
 *        does not double-unpin.
 *
 * @param other The iterator to move from. Left is_end() afterwards.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
BPlusTree<KeyType, ValueType, KeyComparator>::Iterator::Iterator(Iterator&& other) noexcept
    : bpm_(other.bpm_), leaf_page_(other.leaf_page_), index_(other.index_) {
    // WHY: null out the source so its destructor is a no-op, preventing
    // double-unpin of the same pin count.
    other.leaf_page_ = nullptr;
    other.bpm_ = nullptr;
    other.index_ = 0;
}

/**
 * @brief Move assignment — unpins any currently held page, then steals other's.
 *
 * @param other The iterator to move from.
 * @return *this.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
typename BPlusTree<KeyType, ValueType, KeyComparator>::Iterator&
BPlusTree<KeyType, ValueType, KeyComparator>::Iterator::operator=(Iterator&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    // WHY: unpin whatever page *this is currently holding before overwriting
    // the pointer, so we don't leak a pin.
    if (leaf_page_ != nullptr) {
        bpm_->unpin_page(leaf_page_->page_id, /*is_dirty=*/false);
    }
    bpm_       = other.bpm_;
    leaf_page_ = other.leaf_page_;
    index_     = other.index_;
    // WHY: null out source to prevent its destructor from double-unpinning.
    other.leaf_page_ = nullptr;
    other.bpm_ = nullptr;
    other.index_ = 0;
    return *this;
}

// ---------------------------------------------------------------------------
// Iterator – is_end, operator*, operator++
// ---------------------------------------------------------------------------

/**
 * @brief Returns true when the iterator is past the last entry.
 *
 * @return true iff leaf_page_ == nullptr.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
bool BPlusTree<KeyType, ValueType, KeyComparator>::Iterator::is_end() const {
    return leaf_page_ == nullptr;
}

/**
 * @brief Returns a const reference to the current (key, value) pair.
 *
 * @return Reference into the leaf page's buffer (valid until advancement).
 * @throws std::logic_error if is_end() is true.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
const std::pair<KeyType, ValueType>&
BPlusTree<KeyType, ValueType, KeyComparator>::Iterator::operator*() {
    if (is_end()) {
        throw std::logic_error("BPlusTree::Iterator: dereference of end iterator");
    }
    auto* leaf = reinterpret_cast<BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>*>(
        leaf_page_->data);
    return leaf->get_item(index_);
}

/**
 * @brief Advances the iterator to the next entry in ascending key order.
 *
 * If already is_end(), this is a no-op.  Follows get_next_page_id() when
 * the current leaf is exhausted, unpinning the old leaf before fetching the
 * next one (or becoming is_end() if there is no next leaf).
 *
 * @return *this, now pointing at the next entry or is_end().
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
typename BPlusTree<KeyType, ValueType, KeyComparator>::Iterator&
BPlusTree<KeyType, ValueType, KeyComparator>::Iterator::operator++() {
    if (is_end()) {
        // WHY: calling ++ on an end iterator is documented as a no-op; it
        // must not crash or corrupt pin counts.
        return *this;
    }

    auto* leaf = reinterpret_cast<BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>*>(
        leaf_page_->data);
    ++index_;

    if (index_ < leaf->get_size()) {
        // Still within the same leaf — nothing else to do.
        return *this;
    }

    // We have walked past the end of this leaf.  Follow the next_page_id
    // linked list.
    const page_id_t next_id = leaf->get_next_page_id();
    // WHY: unpin the current leaf *before* fetching the next one so we don't
    // transiently hold two extra pins, which could exhaust the buffer pool in
    // a small pool + large tree scenario.
    bpm_->unpin_page(leaf_page_->page_id, /*is_dirty=*/false);
    leaf_page_ = nullptr;

    if (next_id == INVALID_PAGE_ID) {
        // This was the last leaf — become is_end().
        return *this;
    }

    leaf_page_ = bpm_->fetch_page(next_id);
    index_     = 0;
    return *this;
}

// ---------------------------------------------------------------------------
// find_leaf_page
// ---------------------------------------------------------------------------

/**
 * @brief Descends from the root to the leaf that contains (or would contain)
 *        `key`, unpinning every intermediate internal page along the way.
 *
 * Implements the contract documented in b_plus_tree.hpp.
 *
 * @param key The search key.
 * @return A pinned Page* for the matching leaf, or nullptr if the tree is
 *         empty (root_page_id_ == INVALID_PAGE_ID).
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
Page* BPlusTree<KeyType, ValueType, KeyComparator>::find_leaf_page(const KeyType& key) {
    if (root_page_id_ == INVALID_PAGE_ID) {
        return nullptr;
    }

    page_id_t cur_id = root_page_id_;

    while (true) {
        Page* page = buffer_pool_manager_->fetch_page(cur_id);
        auto* tree_page = reinterpret_cast<BPlusTreePage*>(page->data);

        if (tree_page->is_leaf_page()) {
            // WHY: this is the final leaf — return it still pinned.  Caller is
            // responsible for unpinning it.
            return page;
        }

        // Internal page: route to the appropriate child.
        auto* internal = reinterpret_cast<
            BPlusTreeInternalPage<KeyType, page_id_t, KeyComparator>*>(page->data);
        const page_id_t child_id = internal->lookup(key, comparator_);

        // WHY: unpin this internal page before descending — we no longer need
        // it and must not leave it permanently pinned (buffer-pool leak).
        buffer_pool_manager_->unpin_page(cur_id, /*is_dirty=*/false);
        cur_id = child_id;
    }
}

// ---------------------------------------------------------------------------
// get_value
// ---------------------------------------------------------------------------

/**
 * @brief Looks up all values associated with `key`.
 *
 * Implements the contract documented in b_plus_tree.hpp.
 *
 * @param key    The key to look up.
 * @param result Matching value is appended via push_back on success.
 * @return true if `key` was found, false if empty tree or key not found.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
bool BPlusTree<KeyType, ValueType, KeyComparator>::get_value(const KeyType& key,
                                                              std::vector<ValueType>* result) {
    Page* leaf_page = find_leaf_page(key);
    if (leaf_page == nullptr) {
        return false;
    }

    auto* leaf = reinterpret_cast<BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>*>(
        leaf_page->data);

    ValueType tmp{};
    const bool found = leaf->lookup(key, &tmp, comparator_);
    if (found) {
        result->push_back(tmp);
    }

    buffer_pool_manager_->unpin_page(leaf_page->page_id, /*is_dirty=*/false);
    return found;
}

// ---------------------------------------------------------------------------
// get_root_page_id
// ---------------------------------------------------------------------------

/** @brief Returns root_page_id_. See b_plus_tree.hpp for the full contract. */
template <typename KeyType, typename ValueType, typename KeyComparator>
page_id_t BPlusTree<KeyType, ValueType, KeyComparator>::get_root_page_id() const {
    return root_page_id_;
}

// ---------------------------------------------------------------------------
// insert / start_new_tree / insert_into_leaf
// ---------------------------------------------------------------------------

/**
 * @brief Inserts (key, value) into the index, splitting nodes as needed.
 *
 * Implements the contract documented in b_plus_tree.hpp.
 *
 * @param key   The key to insert.
 * @param value The value to associate with `key`.
 * @return true on success, false if `key` already exists.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
bool BPlusTree<KeyType, ValueType, KeyComparator>::insert(const KeyType& key,
                                                           const ValueType& value) {
    if (root_page_id_ == INVALID_PAGE_ID) {
        start_new_tree(key, value);
        return true;
    }
    return insert_into_leaf(key, value);
}

/**
 * @brief Allocates the first leaf page as the root and inserts the first entry.
 *
 * Implements the contract documented in b_plus_tree.hpp.
 *
 * @param key   The first key to insert.
 * @param value The first value to insert.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
void BPlusTree<KeyType, ValueType, KeyComparator>::start_new_tree(const KeyType& key,
                                                                    const ValueType& value) {
    Page* root_page = buffer_pool_manager_->new_page();
    // WHY: if new_page returns nullptr the buffer pool is exhausted; we
    // cannot do anything useful, so propagate the failure as a runtime_error.
    if (root_page == nullptr) {
        MINIDB_ERROR("BPlusTree::start_new_tree: buffer pool exhausted, cannot allocate root page");
        throw std::runtime_error("BPlusTree::start_new_tree: buffer pool exhausted");
    }

    auto* leaf = reinterpret_cast<BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>*>(
        root_page->data);
    leaf->init(root_page->page_id, INVALID_PAGE_ID, leaf_max_size_);
    leaf->insert(key, value, comparator_);

    root_page_id_ = root_page->page_id;

    buffer_pool_manager_->unpin_page(root_page->page_id, /*is_dirty=*/true);
}

/**
 * @brief Inserts (key, value) into the appropriate leaf, splitting if needed.
 *
 * Implements the contract documented in b_plus_tree.hpp.
 *
 * @param key   Key to insert.
 * @param value Value to insert.
 * @return true on success, false if `key` already exists.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
bool BPlusTree<KeyType, ValueType, KeyComparator>::insert_into_leaf(const KeyType& key,
                                                                      const ValueType& value) {
    Page* leaf_page = find_leaf_page(key);
    auto* leaf = reinterpret_cast<BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>*>(
        leaf_page->data);

    // Duplicate check before inserting.
    ValueType tmp{};
    if (leaf->lookup(key, &tmp, comparator_)) {
        // WHY: key already exists — reject the insert and release the pin
        // immediately to avoid a buffer-pool leak on this early-return path.
        buffer_pool_manager_->unpin_page(leaf_page->page_id, /*is_dirty=*/false);
        return false;
    }

    leaf->insert(key, value, comparator_);

    if (leaf->get_size() > leaf->get_max_size()) {
        // WHY: split_leaf takes ownership of unpinning leaf_page; we must
        // NOT also unpin it here, or we would decrement the pin count twice.
        split_leaf(leaf);
    } else {
        buffer_pool_manager_->unpin_page(leaf_page->page_id, /*is_dirty=*/true);
    }

    return true;
}

// ---------------------------------------------------------------------------
// split_leaf
// ---------------------------------------------------------------------------

/**
 * @brief Splits a full leaf page into two and propagates the separator key.
 *
 * Implements the contract documented in b_plus_tree.hpp.
 * Takes ownership of unpinning `leaf` (and the newly allocated sibling)
 * after insert_into_parent returns.
 *
 * @param leaf Pointer to the overlay of the full leaf page being split.
 *             The underlying Page must currently be pinned by the caller.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
void BPlusTree<KeyType, ValueType, KeyComparator>::split_leaf(
    BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>* leaf) {

    Page* new_page = buffer_pool_manager_->new_page();
    if (new_page == nullptr) {
        MINIDB_ERROR("BPlusTree::split_leaf: buffer pool exhausted, cannot allocate sibling leaf page");
        throw std::runtime_error("BPlusTree::split_leaf: buffer pool exhausted");
    }

    auto* new_leaf = reinterpret_cast<BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>*>(
        new_page->data);
    // WHY: new_leaf inherits the same parent as `leaf` at this point;
    // insert_into_parent will update new_leaf's parent_page_id_ once the
    // parent (or a brand-new root) is determined.
    new_leaf->init(new_page->page_id, leaf->get_parent_page_id(), leaf_max_size_);

    // Move the upper half of `leaf`'s entries to `new_leaf`, and splice
    // new_leaf into the next_page_id linked list (done inside move_half_to).
    leaf->move_half_to(new_leaf);

    // The separator key to push up is the minimum key of the new right leaf.
    const KeyType separator = new_leaf->key_at(0);

    // Propagate the split upward.  insert_into_parent may itself call
    // split_internal recursively, so we must keep both pages pinned until
    // it returns.
    insert_into_parent(leaf, separator, new_leaf);

    // WHY: split_leaf owns unpinning both pages.  insert_into_parent does NOT
    // unpin them — see the unpin-ownership contract in b_plus_tree.hpp.
    buffer_pool_manager_->unpin_page(leaf->get_page_id(), /*is_dirty=*/true);
    buffer_pool_manager_->unpin_page(new_leaf->get_page_id(), /*is_dirty=*/true);
}

// ---------------------------------------------------------------------------
// split_internal
// ---------------------------------------------------------------------------

/**
 * @brief Splits a full internal page into two and propagates the separator key.
 *
 * Implements the contract documented in b_plus_tree.hpp.
 * Takes ownership of unpinning `internal` (and the newly allocated sibling)
 * after insert_into_parent returns.
 *
 * @param internal Pointer to the overlay of the full internal page being split.
 *                 The underlying Page must currently be pinned by the caller.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
void BPlusTree<KeyType, ValueType, KeyComparator>::split_internal(
    BPlusTreeInternalPage<KeyType, page_id_t, KeyComparator>* internal) {

    Page* new_page = buffer_pool_manager_->new_page();
    if (new_page == nullptr) {
        MINIDB_ERROR("BPlusTree::split_internal: buffer pool exhausted, cannot allocate sibling internal page");
        throw std::runtime_error("BPlusTree::split_internal: buffer pool exhausted");
    }

    auto* new_internal =
        reinterpret_cast<BPlusTreeInternalPage<KeyType, page_id_t, KeyComparator>*>(
            new_page->data);
    // WHY: new_internal inherits the same parent as `internal` at this point;
    // insert_into_parent will set the correct parent_page_id_ afterwards.
    new_internal->init(new_page->page_id, internal->get_parent_page_id(), internal_max_size_);

    // Move the upper half to new_internal; move_half_to also re-parents
    // every moved child page to point at new_internal (fetches + unpins
    // each child through the buffer pool manager).
    internal->move_half_to(new_internal, buffer_pool_manager_);

    // WHY: new_internal->key_at(0) is the separator that was moved up from
    // `internal`.  Per the index-0-key convention it acts as the unused
    // sentinel inside new_internal AFTER being pushed to the parent; the
    // parent's routing logic will use it, but new_internal never routes on it.
    const KeyType separator = new_internal->key_at(0);

    // Propagate the split upward.
    insert_into_parent(internal, separator, new_internal);

    // WHY: split_internal owns unpinning both pages after insert_into_parent
    // returns, symmetric with split_leaf's ownership contract.
    buffer_pool_manager_->unpin_page(internal->get_page_id(), /*is_dirty=*/true);
    buffer_pool_manager_->unpin_page(new_internal->get_page_id(), /*is_dirty=*/true);
}

// ---------------------------------------------------------------------------
// insert_into_parent
// ---------------------------------------------------------------------------

/**
 * @brief Inserts a new separator key and child pointer into the parent of a
 *        just-split node, creating a new root if needed.
 *
 * Implements the contract documented in b_plus_tree.hpp.
 *
 * @param old_node The left ("original") node that was just split.
 * @param key      The separator key for new_node.
 * @param new_node The right ("new sibling") node produced by the split.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
void BPlusTree<KeyType, ValueType, KeyComparator>::insert_into_parent(BPlusTreePage* old_node,
                                                                        const KeyType& key,
                                                                        BPlusTreePage* new_node) {
    if (old_node->is_root_page()) {
        // The split reached the root — allocate a brand-new root.
        Page* new_root_page = buffer_pool_manager_->new_page();
        if (new_root_page == nullptr) {
            MINIDB_ERROR("BPlusTree::insert_into_parent: buffer pool exhausted, cannot allocate new root page");
            throw std::runtime_error(
                "BPlusTree::insert_into_parent: buffer pool exhausted (new root)");
        }

        auto* new_root =
            reinterpret_cast<BPlusTreeInternalPage<KeyType, page_id_t, KeyComparator>*>(
                new_root_page->data);
        new_root->init(new_root_page->page_id, INVALID_PAGE_ID, internal_max_size_);
        new_root->populate_new_root(old_node->get_page_id(), key, new_node->get_page_id());

        root_page_id_ = new_root_page->page_id;

        // WHY: both old_node and new_node now have a parent; update their
        // parent_page_id_ headers so that future lookups of get_parent_page_id()
        // (e.g. during the next split) return the correct value.
        old_node->set_parent_page_id(new_root_page->page_id);
        new_node->set_parent_page_id(new_root_page->page_id);

        // WHY: unpin the new root — it is now fully written and no longer
        // needed by this call.  The caller (split_leaf / split_internal)
        // retains pins on old_node and new_node.
        buffer_pool_manager_->unpin_page(new_root_page->page_id, /*is_dirty=*/true);
        return;
    }

    // Fetch the existing parent.
    const page_id_t parent_id = old_node->get_parent_page_id();
    Page* parent_page = buffer_pool_manager_->fetch_page(parent_id);
    auto* parent =
        reinterpret_cast<BPlusTreeInternalPage<KeyType, page_id_t, KeyComparator>*>(
            parent_page->data);

    // Insert the new sibling's pointer into the parent immediately after
    // old_node's pointer.
    parent->insert_node_after(old_node->get_page_id(), key, new_node->get_page_id());

    // WHY: update new_node's parent_page_id_ to point at the parent, since
    // insert_node_after only places the child pointer in the parent's array
    // but does not reach back into the child's header.
    new_node->set_parent_page_id(parent_id);

    if (parent->get_size() > parent->get_max_size()) {
        // WHY: parent has overflowed — we must split it.  split_internal
        // takes over unpinning `parent_page` (both the original and the new
        // sibling it creates), so we MUST NOT also unpin parent_page here.
        // Not doing so is the key invariant to avoid double-unpin corruption.
        split_internal(parent);
    } else {
        // Parent did not overflow — we own unpinning it.
        buffer_pool_manager_->unpin_page(parent_id, /*is_dirty=*/true);
    }
}

// ---------------------------------------------------------------------------
// begin() — leftmost leaf
// ---------------------------------------------------------------------------

/**
 * @brief Returns an iterator to the first (smallest) key in the index.
 *
 * Descends by always following value_at(0) at every internal page until a
 * leaf is reached.
 *
 * @return Iterator at the leftmost entry, or is_end() if the tree is empty.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
typename BPlusTree<KeyType, ValueType, KeyComparator>::Iterator
BPlusTree<KeyType, ValueType, KeyComparator>::begin() {
    if (root_page_id_ == INVALID_PAGE_ID) {
        return end();
    }

    page_id_t cur_id = root_page_id_;

    while (true) {
        Page* page = buffer_pool_manager_->fetch_page(cur_id);
        auto* tree_page = reinterpret_cast<BPlusTreePage*>(page->data);

        if (tree_page->is_leaf_page()) {
            auto* leaf =
                reinterpret_cast<BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>*>(
                    page->data);
            if (leaf->get_size() == 0) {
                // WHY: an empty leaf means the tree is effectively empty;
                // return end() and unpin the page to avoid a leak.
                buffer_pool_manager_->unpin_page(page->page_id, /*is_dirty=*/false);
                return end();
            }
            // Return the iterator holding this pinned page at position 0.
            return Iterator(buffer_pool_manager_, page, 0);
        }

        // Internal page: always follow the leftmost child (value_at(0)).
        auto* internal =
            reinterpret_cast<BPlusTreeInternalPage<KeyType, page_id_t, KeyComparator>*>(
                page->data);
        const page_id_t child_id = internal->value_at(0);

        // WHY: unpin this internal page before continuing the descent.
        buffer_pool_manager_->unpin_page(cur_id, /*is_dirty=*/false);
        cur_id = child_id;
    }
}

// ---------------------------------------------------------------------------
// begin(key) — first entry >= key
// ---------------------------------------------------------------------------

/**
 * @brief Returns an iterator to the first entry with key >= `key`.
 *
 * @param key Starting key (inclusive).
 * @return Iterator at the first matching entry, or is_end() if none exists.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
typename BPlusTree<KeyType, ValueType, KeyComparator>::Iterator
BPlusTree<KeyType, ValueType, KeyComparator>::begin(const KeyType& key) {
    Page* leaf_page = find_leaf_page(key);
    if (leaf_page == nullptr) {
        return end();
    }

    auto* leaf =
        reinterpret_cast<BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>*>(
            leaf_page->data);

    const int pos = leaf->key_index(key, comparator_);

    if (pos < leaf->get_size()) {
        // Found a valid position within this leaf.
        return Iterator(buffer_pool_manager_, leaf_page, pos);
    }

    // pos == get_size(): every key on this leaf is < key.
    // Try the next leaf in the linked list.
    const page_id_t next_id = leaf->get_next_page_id();
    buffer_pool_manager_->unpin_page(leaf_page->page_id, /*is_dirty=*/false);

    if (next_id == INVALID_PAGE_ID) {
        // No next leaf — key is beyond every entry in the tree.
        return end();
    }

    Page* next_page = buffer_pool_manager_->fetch_page(next_id);
    return Iterator(buffer_pool_manager_, next_page, 0);
}

// ---------------------------------------------------------------------------
// end()
// ---------------------------------------------------------------------------

/**
 * @brief Returns the end-of-range sentinel iterator.
 *
 * @return An is_end() iterator holding no pinned page.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
typename BPlusTree<KeyType, ValueType, KeyComparator>::Iterator
BPlusTree<KeyType, ValueType, KeyComparator>::end() {
    return Iterator();
}

// ---------------------------------------------------------------------------
// Explicit template instantiation
// ---------------------------------------------------------------------------
// WHY: `b_plus_tree.cpp` and `b_plus_tree_remove.cpp` are compiled as
// separate translation units (TUs) but together cover the full set of
// methods declared in b_plus_tree.hpp.  Each TU instantiates only the
// methods it defines, so there is no ODR violation: the linker sees two
// partial instantiation objects and merges them into one complete one.
template class BPlusTree<int64_t, RID, std::less<int64_t>>;

}  // namespace minidb
