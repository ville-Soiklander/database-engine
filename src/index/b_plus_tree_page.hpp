#pragma once

#include <cstdint>

#include "common/types.hpp"

/**
 * @file b_plus_tree_page.hpp
 * @brief Common header layout shared by all B+Tree index page types.
 *
 * This header defines the metadata that every B+Tree node (internal page
 * or leaf page) stores at the very beginning of its raw `Page::data`
 * buffer. It is intentionally a plain, non-template base class so that
 * `BPlusTree` can inspect a page's type before knowing which concrete
 * (templated) overlay type to use.
 */

namespace minidb {

/**
 * @brief Identifies the concrete type of a B+Tree node page.
 *
 * Stored as the first field of `BPlusTreePage` so that any code holding a
 * raw `Page*` can determine, without further type information, whether the
 * page is an internal node, a leaf node, or not yet initialized.
 */
enum class IndexPageType : int8_t {
    /** The page has not been initialized as a B+Tree node yet. */
    INVALID_INDEX_PAGE = 0,
    /** The page is a leaf node (`BPlusTreeLeafPage`), storing (key, RID)
     *  entries. */
    LEAF_PAGE,
    /** The page is an internal node (`BPlusTreeInternalPage`), storing
     *  (key, child page_id) entries. */
    INTERNAL_PAGE,
};

/**
 * @brief Common header fields and accessors shared by every B+Tree node
 *        page (internal or leaf).
 *
 * ## WHY this class exists
 *
 * `BPlusTreeInternalPage<KeyType, ValueType, KeyComparator>` and
 * `BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>` are both class
 * templates that overlay a raw `Page::data` buffer (via
 * `reinterpret_cast`). However, `BPlusTree` frequently needs to inspect a
 * page (e.g. "is this the page I should descend into, or is it a leaf and
 * I should stop here?") *before* it knows which of the two templated types
 * applies.
 *
 * By giving both templated page types the exact same memory layout for
 * their first `sizeof(BPlusTreePage)` bytes - achieved by making
 * `BPlusTreePage` their common base class - `BPlusTree` can do:
 *
 * ```cpp
 * auto* tree_page = reinterpret_cast<BPlusTreePage*>(page->data);
 * if (tree_page->is_leaf_page()) {
 *     auto* leaf = reinterpret_cast<LeafPage*>(page->data);
 *     // ...
 * } else {
 *     auto* internal = reinterpret_cast<InternalPage*>(page->data);
 *     // ...
 * }
 * ```
 *
 * without any virtual dispatch (B+Tree pages are raw bytes on disk, not
 * polymorphic C++ objects with vtables - a vtable pointer would corrupt
 * the on-disk layout). `BPlusTreePage` therefore has NO virtual methods and
 * NO virtual destructor; it is a plain-old-data (POD-style) layout class.
 *
 * ## Inline accessors
 *
 * Unlike the templated page classes (which will get `.cpp`
 * implementations in Step 2 via explicit template instantiation),
 * `BPlusTreePage` is not a template, so a `.cpp` file would be possible.
 * However, every accessor here is a trivial one-line getter/setter over a
 * POD member, so they are defined inline in this header. This avoids an
 * extra translation unit for a handful of one-liners and lets the compiler
 * trivially inline them in the hot lookup/insert/remove paths.
 */
class BPlusTreePage {
public:
    /**
     * @brief Returns whether this page is a leaf node.
     *
     * @return `true` if `get_page_type() == IndexPageType::LEAF_PAGE`,
     *         `false` otherwise (internal page or not yet initialized).
     */
    bool is_leaf_page() const {
        return page_type_ == IndexPageType::LEAF_PAGE;
    }

    /**
     * @brief Returns whether this page is the root of the B+Tree.
     *
     * A page is the root if and only if it has no parent, represented by
     * `parent_page_id_ == INVALID_PAGE_ID`.
     *
     * @return `true` if this page has no parent (it is the tree root),
     *         `false` otherwise.
     */
    bool is_root_page() const {
        return parent_page_id_ == INVALID_PAGE_ID;
    }

    /**
     * @brief Returns the concrete type of this page.
     *
     * @return `IndexPageType::LEAF_PAGE`, `IndexPageType::INTERNAL_PAGE`,
     *         or `IndexPageType::INVALID_INDEX_PAGE` if `init()` has not
     *         been called on this page yet.
     */
    IndexPageType get_page_type() const {
        return page_type_;
    }

    /**
     * @brief Sets the concrete type of this page.
     *
     * Called once by the concrete page type's `init()` method
     * (`BPlusTreeInternalPage::init` / `BPlusTreeLeafPage::init`).
     *
     * @param page_type The new page type (`LEAF_PAGE` or
     *        `INTERNAL_PAGE`).
     */
    void set_page_type(IndexPageType page_type) {
        page_type_ = page_type;
    }

    /**
     * @brief Returns the number of entries currently stored on this page.
     *
     * For an internal page, this counts the number of valid child
     * pointers (the number of valid keys is `get_size() - 1`, since
     * index 0's key is an unused sentinel - see
     * `b_plus_tree_internal_page.hpp`). For a leaf page, this counts the
     * number of valid (key, value) pairs.
     *
     * @return The current entry count, in the range `[0, get_max_size()]`.
     */
    int get_size() const {
        return size_;
    }

    /**
     * @brief Sets the number of entries currently stored on this page.
     *
     * Typically used after a bulk operation (e.g. `move_half_to`, split,
     * merge) that recomputes the entry count directly, as an alternative
     * to incrementally calling `increase_size`.
     *
     * @param size The new entry count. Callers are expected to pass a
     *        value in `[0, get_max_size()]`; this method does not itself
     *        validate the range.
     */
    void set_size(int size) {
        size_ = size;
    }

    /**
     * @brief Adjusts the number of entries currently stored on this page
     *        by `delta`.
     *
     * Used after inserting (`delta > 0`) or removing (`delta < 0`) one or
     * more entries, instead of recomputing and calling `set_size`
     * directly.
     *
     * @param delta The signed change to apply to the current size. May be
     *        negative.
     */
    void increase_size(int delta) {
        size_ += delta;
    }

    /**
     * @brief Returns the maximum number of entries this page can hold.
     *
     * This is the capacity threshold used to decide when a page must be
     * split (on insert, `get_size() > get_max_size()` or
     * `get_size() == get_max_size()` depending on the chosen
     * split-trigger convention - see `b_plus_tree.hpp`) or when it has
     * underflowed and needs coalescing/redistribution (on remove).
     *
     * @return The page's capacity, as set by `init()` (derived from
     *         `leaf_max_size_`/`internal_max_size_` passed to the
     *         `BPlusTree` constructor).
     */
    int get_max_size() const {
        return max_size_;
    }

    /**
     * @brief Sets the maximum number of entries this page can hold.
     *
     * Normally set once by `init()`. Exposed as a separate setter mainly
     * for testing and for any future rebalancing logic that might need to
     * adjust capacity dynamically.
     *
     * @param max_size The new capacity value.
     */
    void set_max_size(int max_size) {
        max_size_ = max_size;
    }

    /**
     * @brief Returns the page_id of this page's parent node.
     *
     * @return The parent's `page_id_t`, or `INVALID_PAGE_ID` if this page
     *         is the root (see `is_root_page()`).
     */
    page_id_t get_parent_page_id() const {
        return parent_page_id_;
    }

    /**
     * @brief Sets the page_id of this page's parent node.
     *
     * Updated whenever this page is attached under a (possibly new)
     * parent, e.g. during a split or during root creation/replacement.
     *
     * @param parent_page_id The new parent's `page_id_t`, or
     *        `INVALID_PAGE_ID` to mark this page as the root.
     */
    void set_parent_page_id(page_id_t parent_page_id) {
        parent_page_id_ = parent_page_id;
    }

    /**
     * @brief Returns this page's own page_id.
     *
     * @return The `page_id_t` under which this page is stored in the
     *         `BufferPoolManager` / on disk.
     */
    page_id_t get_page_id() const {
        return page_id_;
    }

    /**
     * @brief Sets this page's own page_id.
     *
     * Set once by `init()` to the page_id under which the page was
     * allocated (`BufferPoolManager::new_page()`'s result). Storing the
     * page's own id alongside it allows code that holds only a
     * `BPlusTreePage*` (e.g. during a parent-pointer update after a
     * split) to recover which page_id it is looking at.
     *
     * @param page_id This page's own `page_id_t`.
     */
    void set_page_id(page_id_t page_id) {
        page_id_ = page_id;
    }

private:
    /**
     * @brief Whether this page is a leaf or internal B+Tree node (or not
     *        yet initialized).
     */
    IndexPageType page_type_ = IndexPageType::INVALID_INDEX_PAGE;

    /**
     * @brief Current number of entries stored on this page.
     *
     * See `get_size()` for the precise meaning for internal vs. leaf
     * pages.
     */
    int size_ = 0;

    /**
     * @brief Maximum number of entries this page can hold before it must
     *        be split.
     */
    int max_size_ = 0;

    /**
     * @brief page_id of this page's parent internal node, or
     *        `INVALID_PAGE_ID` if this page is the root.
     */
    page_id_t parent_page_id_ = INVALID_PAGE_ID;

    /**
     * @brief This page's own page_id (as allocated via
     *        `BufferPoolManager::new_page()`).
     */
    page_id_t page_id_ = INVALID_PAGE_ID;
};

}  // namespace minidb
