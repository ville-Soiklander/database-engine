/**
 * @file b_plus_tree_remove.cpp
 * @brief Implements the `remove` and `coalesce_or_redistribute` private
 *        methods of `BPlusTree<KeyType, ValueType, KeyComparator>`.
 *
 * Insert, lookup, iterator, and all split helpers live in b_plus_tree.cpp
 * (compiled in a separate translation unit). The linker resolves calls such
 * as `find_leaf_page` to that TU.
 *
 * Pin/unpin discipline:
 *   - `remove` calls `find_leaf_page` which returns a *pinned* leaf.
 *   - `coalesce_or_redistribute` *takes over* responsibility for unpinning
 *     its `node` argument (and every other page it fetches) before returning.
 */

#include "index/b_plus_tree.hpp"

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
template <typename K, typename V, typename C>
using InternalPage = BPlusTreeInternalPage<K, page_id_t, C>;

template <typename K, typename V, typename C>
using LeafPage = BPlusTreeLeafPage<K, V, C>;

// ---------------------------------------------------------------------------
// BPlusTree::remove
// ---------------------------------------------------------------------------

/**
 * @brief Removes the entry for `key` from the index, if present.
 *
 * Descends to the leaf via find_leaf_page, delegates the deletion to
 * BPlusTreeLeafPage::remove, and then calls coalesce_or_redistribute if the
 * leaf underflows below the minimum occupancy threshold (leaf_max_size_ / 2).
 *
 * @param key The key to delete from the index.
 * @return true if the key was found and removed; false otherwise.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
bool BPlusTree<KeyType, ValueType, KeyComparator>::remove(const KeyType& key) {
    // Step 1: find the leaf that contains (or would contain) the key.
    // find_leaf_page returns nullptr when the tree is empty.
    Page* leaf_raw = find_leaf_page(key);
    if (leaf_raw == nullptr) {
        return false;  // WHY: empty tree — nothing to remove
    }

    auto* leaf = reinterpret_cast<LeafPage<KeyType, ValueType, KeyComparator>*>(leaf_raw->data);

    // Step 2: attempt the in-page deletion.
    bool removed = leaf->remove(key, comparator_);
    if (!removed) {
        // Key was not on this leaf.  Unpin with dirty=false (no mutation).
        buffer_pool_manager_->unpin_page(leaf->get_page_id(), false);
        return false;
    }

    // Step 3: handle the special case where the leaf is also the root.
    if (leaf->is_root_page()) {
        if (leaf->get_size() == 0) {
            // WHY: the entire tree is now empty; reset the root pointer so
            // future inserts allocate a fresh page instead of using this one.
            root_page_id_ = INVALID_PAGE_ID;
        }
        // The root leaf never needs to satisfy a minimum-occupancy threshold.
        buffer_pool_manager_->unpin_page(leaf->get_page_id(), true);
        return true;
    }

    // Step 4: check for underflow (leaf has too few entries).
    // WHY threshold is leaf_max_size_ / 2: standard B+Tree invariant —
    // every non-root leaf must be at least half-full.
    if (leaf->get_size() < leaf_max_size_ / 2) {
        // coalesce_or_redistribute takes over ownership of the leaf's pin.
        coalesce_or_redistribute(reinterpret_cast<BPlusTreePage*>(leaf));
    } else {
        buffer_pool_manager_->unpin_page(leaf->get_page_id(), true);
    }

    return true;
}

// ---------------------------------------------------------------------------
// BPlusTree::coalesce_or_redistribute
// ---------------------------------------------------------------------------

/**
 * @brief Rebalances the tree after `node` has underflowed.
 *
 * Handles three situations:
 *  1. `node` is the root  — shrink the tree by one level if possible.
 *  2. A sibling has surplus entries — redistribute (borrow one entry).
 *  3. No sibling has surplus entries — coalesce (merge), then recurse on
 *     the parent if it also underflows.
 *
 * This method takes over pin ownership of `node`; it unpins `node` (as well
 * as every other page it fetches) before returning.
 *
 * Sibling preference: prefer the *left* sibling if one exists (node_idx > 0),
 * otherwise use the right sibling.  WHY: using the left sibling first is the
 * conventional choice because the separator key in the parent is immediately
 * to the right of the left sibling's last child pointer, which matches the
 * index-0-key convention used by BPlusTreeInternalPage.
 *
 * @param node Pinned BPlusTreePage that has underflowed (or is the root that
 *             needs to shrink).
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
void BPlusTree<KeyType, ValueType, KeyComparator>::coalesce_or_redistribute(BPlusTreePage* node) {

    // =======================================================================
    // CASE A — node is the root
    // =======================================================================
    if (node->is_root_page()) {
        if (!node->is_leaf_page() && node->get_size() == 1) {
            // WHY: an internal root with a single child is wasteful; promote
            // the child to root, shrinking the tree height by one level.
            auto* internal = reinterpret_cast<InternalPage<KeyType, ValueType, KeyComparator>*>(node);
            page_id_t child_id = internal->value_at(0);

            Page* child_raw = buffer_pool_manager_->fetch_page(child_id);
            auto* child = reinterpret_cast<BPlusTreePage*>(child_raw->data);
            child->set_parent_page_id(INVALID_PAGE_ID);  // new root has no parent
            root_page_id_ = child_id;

            buffer_pool_manager_->unpin_page(child_id, true);
            // The old root page is "freed" by simply unpinning it dirty=false.
            // WHY no deallocation call: BufferPoolManager has no
            // deallocate_page — we just let the page_id go waste on disk
            // (documented deferral, same pattern as drop_table).
            buffer_pool_manager_->unpin_page(node->get_page_id(), false);

        } else if (node->is_leaf_page() && node->get_size() == 0) {
            // WHY: a leaf root with zero entries means the tree is empty.
            root_page_id_ = INVALID_PAGE_ID;
            buffer_pool_manager_->unpin_page(node->get_page_id(), false);
        } else {
            // Root is not underflowing in a way that requires action — this
            // branch should not be reached if callers are correct, but we
            // still unpin to avoid a buffer-pool leak.
            buffer_pool_manager_->unpin_page(node->get_page_id(), true);
        }
        return;
    }

    // =======================================================================
    // CASE B — node is not the root: fetch parent and choose a sibling
    // =======================================================================

    // Fetch the parent.
    Page* parent_raw = buffer_pool_manager_->fetch_page(node->get_parent_page_id());
    auto* parent = reinterpret_cast<InternalPage<KeyType, ValueType, KeyComparator>*>(parent_raw->data);

    // Find which slot in the parent holds a pointer to `node`.
    int node_idx = parent->value_index(node->get_page_id());

    // Choose sibling: prefer LEFT (node_idx > 0), else take RIGHT.
    // WHY prefer left: avoids having to update the separator key at position 0
    // (which would require fetching the grandparent) — the left-sibling
    // separator already sits at `separator_idx = node_idx` in the parent.
    // WHY the -1 defaults: both indices are always assigned in the if/else
    // below, so these initializers are defensive only; -1 is an out-of-range
    // sentinel that would surface a bug immediately if a future edit ever left
    // a path that reaches the use without assigning them.
    int sibling_idx = -1;
    int separator_idx = -1;  // index of the separator key between node and sibling
    if (node_idx > 0) {
        sibling_idx   = node_idx - 1;
        separator_idx = node_idx;       // key between left-sib and node
    } else {
        sibling_idx   = node_idx + 1;
        separator_idx = node_idx + 1;   // key between node and right-sib
    }

    // Fetch the sibling page.
    page_id_t sib_id = parent->value_at(sibling_idx);
    Page* sib_raw    = buffer_pool_manager_->fetch_page(sib_id);
    auto* sib_page   = reinterpret_cast<BPlusTreePage*>(sib_raw->data);

    // Compute the minimum occupancy threshold for this type of node.
    // WHY separate thresholds: leaves store (key, value) pairs directly
    // (leaf_max_size_ governs them); internal pages store child pointers
    // (internal_max_size_ governs them).
    int min_size = node->is_leaf_page()
                       ? leaf_max_size_ / 2
                       : internal_max_size_ / 2;

    // =======================================================================
    // REDISTRIBUTE if the sibling has more than the minimum number of entries
    // =======================================================================
    if (sib_page->get_size() > min_size) {

        if (node->is_leaf_page()) {
            // ---------------------------------------------------------------
            // Redistribute — LEAF
            // ---------------------------------------------------------------
            auto* leaf = reinterpret_cast<LeafPage<KeyType, ValueType, KeyComparator>*>(node);

            if (node_idx > 0) {
                // Borrow LAST entry from LEFT sibling.
                auto* left_sib = reinterpret_cast<LeafPage<KeyType, ValueType, KeyComparator>*>(sib_raw->data);
                int last = left_sib->get_size() - 1;
                KeyType  borrow_key = left_sib->key_at(last);
                ValueType borrow_val = left_sib->value_at(last);

                // Remove from the left sibling and insert at front of `node`.
                left_sib->remove(borrow_key, comparator_);
                leaf->insert(borrow_key, borrow_val, comparator_);

                // WHY update separator_idx in parent: after borrowing, the
                // smallest key in `node` has changed — the parent separator
                // between left_sib and node must reflect node's new minimum.
                parent->set_key_at(separator_idx, leaf->key_at(0));
            } else {
                // Borrow FIRST entry from RIGHT sibling.
                auto* right_sib = reinterpret_cast<LeafPage<KeyType, ValueType, KeyComparator>*>(sib_raw->data);
                KeyType   borrow_key = right_sib->key_at(0);
                ValueType borrow_val = right_sib->value_at(0);

                right_sib->remove(borrow_key, comparator_);
                leaf->insert(borrow_key, borrow_val, comparator_);

                // WHY update separator_idx in parent: after removing its first
                // entry, the right sibling's new minimum key must be stored as
                // the separator between `node` and `right_sib`.
                parent->set_key_at(separator_idx, right_sib->key_at(0));
            }

        } else {
            // ---------------------------------------------------------------
            // Redistribute — INTERNAL
            // ---------------------------------------------------------------
            auto* internal = reinterpret_cast<InternalPage<KeyType, ValueType, KeyComparator>*>(node);

            if (node_idx > 0) {
                // Borrow LAST child from LEFT sibling.
                auto* left_sib = reinterpret_cast<InternalPage<KeyType, ValueType, KeyComparator>*>(sib_raw->data);

                // Shift internal's entire (key, value) array right by one to
                // make room at position 0.
                // WHY: the parent separator goes DOWN into internal as the
                // separator between left_sib's last child and internal's first
                // child (which becomes internal's new value_at(0)).  Because of
                // the index-0-key convention we shift pairs (key[i], value[i])
                // for i going from the current last slot down to 0.
                int sz = internal->get_size();
                for (int i = sz; i > 0; --i) {
                    internal->set_key_at(i, internal->key_at(i - 1));
                    internal->set_value_at(i, internal->value_at(i - 1));
                }
                // Parent separator descends as the new key_at(1) separator in
                // `internal` (key_at(0) remains the unused sentinel).
                internal->set_key_at(1, parent->key_at(separator_idx));
                // Left sibling's last child pointer becomes internal's new
                // value_at(0) (leftmost child).
                int left_last = left_sib->get_size() - 1;
                internal->set_value_at(0, left_sib->value_at(left_last));
                internal->increase_size(1);

                // Update the moved child's parent pointer.
                page_id_t moved_child = left_sib->value_at(left_last);
                Page* mc = buffer_pool_manager_->fetch_page(moved_child);
                reinterpret_cast<BPlusTreePage*>(mc->data)->set_parent_page_id(internal->get_page_id());
                buffer_pool_manager_->unpin_page(moved_child, true);

                // The parent separator is replaced by left_sib's last
                // meaningful separator key (which "moves up" to take the place
                // of the separator that just moved down).
                parent->set_key_at(separator_idx, left_sib->key_at(left_last));

                // Remove left sibling's last entry (the child we just moved).
                left_sib->remove(left_last);

            } else {
                // Borrow FIRST child from RIGHT sibling.
                auto* right_sib = reinterpret_cast<InternalPage<KeyType, ValueType, KeyComparator>*>(sib_raw->data);

                // Parent separator descends as the new rightmost separator in
                // `internal`; right_sib's value_at(0) becomes internal's new
                // rightmost child.
                int sz = internal->get_size();
                internal->set_key_at(sz, parent->key_at(separator_idx));
                internal->set_value_at(sz, right_sib->value_at(0));
                internal->increase_size(1);

                // Update the moved child's parent pointer.
                page_id_t moved_child = right_sib->value_at(0);
                Page* mc = buffer_pool_manager_->fetch_page(moved_child);
                reinterpret_cast<BPlusTreePage*>(mc->data)->set_parent_page_id(internal->get_page_id());
                buffer_pool_manager_->unpin_page(moved_child, true);

                // WHY update separator_idx: right_sib's old key_at(1) (the
                // separator between value_at(0) and value_at(1)) moves up to
                // replace the parent separator that just moved down.
                parent->set_key_at(separator_idx, right_sib->key_at(1));

                // Remove right_sib's first (key, value) pair.  After
                // BPlusTreeInternalPage::remove(0), what was at [1..] shifts
                // to [0..], so the old key_at(1) becomes the new key_at(0)
                // (the unused sentinel slot) — which is correct.
                right_sib->remove(0);
            }
        }

        // Redistribute is complete — unpin everything (all dirty).
        buffer_pool_manager_->unpin_page(sib_id,                      true);
        buffer_pool_manager_->unpin_page(parent->get_page_id(),        true);
        buffer_pool_manager_->unpin_page(node->get_page_id(),          true);

    } else {
        // =======================================================================
        // COALESCE — merge node and sibling (right into left)
        // =======================================================================
        // Always merge the RIGHT node into the LEFT node, then remove the
        // right node's entry from the parent.
        // WHY right-into-left: this keeps the left node (with the smaller
        // keys) as the survivor, so the parent's separator at `right_idx`
        // correctly identifies the removed right node.

        bool node_is_left = (node_idx < sibling_idx);
        BPlusTreePage* left_node  = node_is_left ? node     : sib_page;
        BPlusTreePage* right_node = node_is_left ? sib_page : node;

        page_id_t freed_page_id = right_node->get_page_id();

        // Index of the right node's entry in the parent.
        int right_idx = node_is_left ? sibling_idx : node_idx;

        if (node->is_leaf_page()) {
            // -----------------------------------------------------------------
            // Coalesce — LEAF
            // -----------------------------------------------------------------
            auto* left_leaf  = reinterpret_cast<LeafPage<KeyType, ValueType, KeyComparator>*>(left_node);
            auto* right_leaf = reinterpret_cast<LeafPage<KeyType, ValueType, KeyComparator>*>(right_node);

            // Move all entries from right_leaf into left_leaf.
            for (int i = 0; i < right_leaf->get_size(); ++i) {
                left_leaf->insert(right_leaf->key_at(i), right_leaf->value_at(i), comparator_);
            }

            // Splice right_leaf out of the next-page linked list.
            // WHY: otherwise the iterator would follow a stale pointer to
            // a page that is no longer a valid leaf.
            left_leaf->set_next_page_id(right_leaf->get_next_page_id());

            // Remove the right node's entry from the parent.
            parent->remove(right_idx);

            // "Deallocate" the freed page by unpinning with dirty=false.
            buffer_pool_manager_->unpin_page(freed_page_id, false);

        } else {
            // -----------------------------------------------------------------
            // Coalesce — INTERNAL
            // -----------------------------------------------------------------
            auto* left_int  = reinterpret_cast<InternalPage<KeyType, ValueType, KeyComparator>*>(left_node);
            auto* right_int = reinterpret_cast<InternalPage<KeyType, ValueType, KeyComparator>*>(right_node);

            // The parent's separator key between left and right descends into
            // left_int as the separator between left_int's last child and
            // right_int's first child (value_at(0)).
            // WHY: the separator key that was in the parent must "come down"
            // to maintain B+Tree ordering within the merged node.
            int left_size = left_int->get_size();
            // WHY no orientation check here: under the index-0-key convention
            // key_at(i) is the separator between value_at(i-1) and value_at(i),
            // so the key between left and right always lives at `right_idx`.
            // Both sibling orientations already set separator_idx == right_idx:
            //   - node_idx > 0  (left sibling):  right_idx = node_idx    and
            //                                    separator_idx = node_idx
            //   - node_idx == 0 (right sibling): right_idx = sibling_idx = 1
            //                                    and separator_idx = 1
            // Hence separator_idx can be used directly for either orientation.
            int sep_idx   = separator_idx;
            KeyType sep   = parent->key_at(sep_idx);

            left_int->set_key_at(left_size, sep);
            left_int->set_value_at(left_size, right_int->value_at(0));
            left_int->increase_size(1);

            // Update right_int->value_at(0)'s parent pointer.
            page_id_t first_child = right_int->value_at(0);
            Page* mc = buffer_pool_manager_->fetch_page(first_child);
            reinterpret_cast<BPlusTreePage*>(mc->data)->set_parent_page_id(left_int->get_page_id());
            buffer_pool_manager_->unpin_page(first_child, true);

            // Copy remaining entries [1..right_size-1] from right into left.
            for (int i = 1; i < right_int->get_size(); ++i) {
                int dst = left_size + i;
                left_int->set_key_at(dst, right_int->key_at(i));
                left_int->set_value_at(dst, right_int->value_at(i));

                // Re-parent each moved child.
                page_id_t child_id = right_int->value_at(i);
                Page* child_raw = buffer_pool_manager_->fetch_page(child_id);
                reinterpret_cast<BPlusTreePage*>(child_raw->data)->set_parent_page_id(left_int->get_page_id());
                buffer_pool_manager_->unpin_page(child_id, true);
            }

            left_int->set_size(left_size + right_int->get_size());

            // Remove the right node's entry from the parent.
            parent->remove(right_idx);

            // "Deallocate" the freed internal page.
            buffer_pool_manager_->unpin_page(freed_page_id, false);
        }

        // Unpin the surviving (left) node — it was modified.
        page_id_t left_node_id = left_node->get_page_id();
        buffer_pool_manager_->unpin_page(left_node_id, true);

        // Check whether the parent itself now underflows.
        // WHY recursive call rather than a loop: each level of the tree
        // may independently decide to coalesce or redistribute, and the
        // code is simplest with a tail-recursive call.  The recursion depth
        // is bounded by the tree height (O(log N)).
        //
        // Root threshold: an internal root is allowed to have as few as 1
        // child; only when it reaches 0 (or 1, for the "promote child" case
        // handled in CASE A) do we shrink.
        int parent_min = internal_max_size_ / 2;
        bool parent_underflows = parent->is_root_page()
            ? (parent->get_size() <= 1)   // WHY <=1: internal root with 1 child should be collapsed
            : (parent->get_size() < parent_min);

        if (parent_underflows) {
            // Transfer pin ownership of the parent to the recursive call.
            coalesce_or_redistribute(reinterpret_cast<BPlusTreePage*>(parent));
        } else {
            buffer_pool_manager_->unpin_page(parent->get_page_id(), true);
        }
    }
}

// ---------------------------------------------------------------------------
// Explicit template instantiation
// ---------------------------------------------------------------------------
// Only instantiates the two methods defined in this translation unit.
// The remaining BPlusTree methods (insert, get_value, find_leaf_page, etc.)
// are instantiated in b_plus_tree.cpp.
// WHY explicit instantiation here: without it the compiler would not emit
// object code for these template method bodies in this TU, causing linker
// errors.
template class BPlusTree<int64_t, RID, std::less<int64_t>>;

}  // namespace minidb
