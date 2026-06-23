#pragma once

#include <cstdint>
#include <stdexcept>

#include "buffer/buffer_pool_manager.hpp"
#include "common/types.hpp"
#include "storage/table_page.hpp"
#include "storage/tuple.hpp"

/**
 * @file table_heap.hpp
 * @brief Singly-linked chain of TablePages for one table's row storage.
 *
 * A TableHeap manages the linked list of TablePages that together store all
 * rows of one table.  The Catalog records first_page_id in TableInfo; the
 * TableHeap is constructed from that id when the table is opened.
 *
 * Page chain layout:
 *   first_page → page2 → … → last_page (next_page_id == INVALID_PAGE_ID)
 *
 * Insert policy: scan pages from first to last; write to the first page with
 * enough free space.  If no existing page can hold the tuple, allocate a new
 * page and append it to the chain.
 */

namespace minidb {

/**
 * @brief Row storage manager: a linked list of slotted TablePages.
 *
 * One TableHeap object corresponds to one table.  It owns no pages itself;
 * all page memory is managed by the BufferPoolManager.  Callers pin a page
 * via bpm_->fetch_page(), read or write through the TablePage overlay, then
 * call bpm_->unpin_page() to release the pin.
 *
 * Thread safety: not specified — the same single-threaded execution model as
 * the Catalog applies here.
 */
class TableHeap {
public:
    // -----------------------------------------------------------------------
    // Construction
    // -----------------------------------------------------------------------

    /**
     * @brief Opens an existing table heap whose first page is already
     *        initialized as a TablePage.
     *
     * Does not modify any pages; simply records the first_page_id and bpm
     * pointer for subsequent operations.
     *
     * @param bpm            Pointer to the BufferPoolManager that manages
     *                       all pages in this heap.  Not owned; must remain
     *                       alive for the lifetime of this TableHeap.
     * @param first_page_id  page_id_t of the first page in the chain, as
     *                       stored in TableInfo::first_page_id.
     */
    TableHeap(BufferPoolManager* bpm, page_id_t first_page_id);

    /**
     * @brief Factory: allocates and initializes a brand-new first page and
     *        returns a TableHeap that owns that chain.
     *
     * Calls bpm->new_page() to allocate the first page, casts it to a
     * TablePage, calls TablePage::init(), unpins the page, and returns a
     * TableHeap pointing at it.
     *
     * @param bpm                Pointer to the BufferPoolManager.  Must not
     *                           be nullptr.
     * @param out_first_page_id  Out-parameter: receives the page_id of the
     *                           newly allocated first page on success.  Must
     *                           not be nullptr.
     *
     * @return A fully initialized TableHeap ready for insert_tuple().
     *
     * @throws std::runtime_error if bpm->new_page() returns nullptr (the
     *         buffer pool is full and no page could be allocated).
     */
    static TableHeap create(BufferPoolManager* bpm, page_id_t* out_first_page_id);

    // -----------------------------------------------------------------------
    // Row mutation
    // -----------------------------------------------------------------------

    /**
     * @brief Inserts @p tuple into the first page in the chain that has
     *        sufficient free space.
     *
     * Scans pages from first_page_id_ through the chain.  For each page,
     * calls TablePage::insert_tuple(); if it returns false (page full),
     * advances to the next page.  If the end of the chain is reached
     * without finding space, allocates a new page, links it at the end of
     * the chain, and inserts there.
     *
     * On success, *rid receives {page_id, slot_num} of the inserted row,
     * and tuple.rid is not modified (the caller must copy *rid if needed).
     *
     * @param tuple  The tuple to insert.  tuple.get_length() must be > 0
     *               and must fit on a single page
     *               (tuple.get_length() + TablePage::SLOT_SIZE <=
     *                PAGE_SIZE - TablePage::HEADER_SIZE).
     * @param rid    Out-parameter: receives the physical location of the
     *               inserted row on success.  Must not be nullptr.
     *
     * @return true on success, false if a new page could not be allocated
     *         (bpm_->new_page() returned nullptr).
     */
    bool insert_tuple(const Tuple& tuple, RID* rid);

    /**
     * @brief Retrieves the tuple at physical location @p rid.
     *
     * Fetches the page identified by rid.page_id, reads the slot, and
     * copies the raw bytes into @p tuple via TablePage::get_tuple().
     * Unpins the page before returning.
     *
     * @param rid    Physical location of the row, as returned by a prior
     *               insert_tuple() call or obtained from an index.
     * @param tuple  Out-parameter: populated with the raw tuple bytes on
     *               success.  Must not be nullptr.
     *
     * @return true on success, false if the page could not be fetched or
     *         the slot is deleted.
     */
    bool get_tuple(const RID& rid, Tuple* tuple) const;

    /**
     * @brief Logically deletes the row at @p rid.
     *
     * Delegates to TablePage::mark_delete(); in Phase 2 this is equivalent
     * to apply_delete() (sets slot_size = 0, no compaction).
     *
     * @param rid  Physical location of the row to delete.
     *
     * @return true on success, false if the page could not be fetched or
     *         the slot is already deleted / out of range.
     */
    bool mark_delete(const RID& rid);

    /**
     * @brief Phase 2 alias for mark_delete() — sets slot_size to 0.
     *
     * Provided for API symmetry with a future Phase 4 implementation where
     * apply_delete() may compact the page.
     *
     * @param rid  Physical location of the row to delete.
     *
     * @return true on success, false if the page could not be fetched or
     *         the slot is out of range.
     */
    bool apply_delete(const RID& rid);

    /**
     * @brief Replaces the tuple data at @p rid with @p new_tuple.
     *
     * Only succeeds if new_tuple.get_length() equals the size of the
     * existing slot (in-place update only; same constraint as
     * TablePage::update_tuple()).  Size-changing updates must be performed
     * by the caller as mark_delete() + insert_tuple().
     *
     * @param new_tuple  The replacement tuple data.
     * @param rid        Physical location of the row to update.
     *
     * @return true on success, false if the page could not be fetched, the
     *         slot is deleted/out of range, or the sizes do not match.
     */
    bool update_tuple(const Tuple& new_tuple, const RID& rid);

    /**
     * @brief Re-inserts @p tuple at the exact physical location @p rid, for
     *        crash recovery's redo pass.
     *
     * Unlike insert_tuple() (which scans the chain for free space and
     * assigns a fresh RID), this fetches rid.page_id directly and delegates
     * to TablePage::redo_insert_tuple(rid.slot_num, tuple) - the caller
     * (RecoveryManager) already knows the exact page/slot this row
     * originally landed at, from the WAL record's own RID, and redo must
     * land it back there rather than wherever this page's current state
     * would otherwise assign next.
     *
     * rid.page_id is assumed to already exist (DiskManager::allocate_page()
     * is synchronous - a page_id handed out once is always durably present
     * on disk, regardless of crash timing), so unlike insert_tuple() this
     * never allocates a new page itself.
     *
     * @param tuple  The tuple to (re-)insert, taken from the WAL record's
     *               new_tuple field. tuple.get_length() must be > 0.
     * @param rid    The exact physical location to (re-)insert at, taken
     *               from the WAL record's own rid.
     *
     * @return true if the page could be fetched and
     *         TablePage::redo_insert_tuple() succeeded (including its own
     *         already-exists no-op case); false if the page could not be
     *         fetched, or if TablePage::redo_insert_tuple() itself returned
     *         false (insufficient free space - should not happen in
     *         practice, see that method's contract).
     */
    bool redo_insert_tuple(const Tuple& tuple, const RID& rid);

    // -----------------------------------------------------------------------
    // Chain metadata
    // -----------------------------------------------------------------------

    /**
     * @brief Returns the page_id of the first page in the heap chain.
     *
     * @return first_page_id_ as set by the constructor or create().
     */
    page_id_t get_first_page_id() const;

    // -----------------------------------------------------------------------
    // Iterator
    // -----------------------------------------------------------------------

    /**
     * @brief Forward iterator over all non-deleted tuples in the heap.
     *
     * Iterates in page order (first_page_id_ → next_page_id → …) and within
     * each page in slot-index order.  Deleted slots are skipped.
     *
     * Usage:
     * @code
     *   for (auto it = heap.begin(); !it.is_end(); ++it) {
     *       const Tuple& t = *it;
     *       // ...
     *   }
     * @endcode
     *
     * WHY fetch+read+unpin per page: keeping at most one page pinned at a
     * time avoids exhausting the buffer pool's pin quota during a full table
     * scan over a large heap.
     */
    class Iterator {
    public:
        /**
         * @brief Dereferences the iterator to the current tuple.
         *
         * @return Const reference to the current tuple.  The reference is
         *         valid until operator++() is called.
         *
         * @pre is_end() == false.
         */
        const Tuple& operator*() const;

        /**
         * @brief Returns the physical location (RID) of the current tuple.
         *
         * Used by callers (e.g. the future Executor module) that need to
         * mutate or delete the exact row the iterator is currently
         * visiting, via TableHeap::mark_delete()/update_tuple().
         *
         * @pre is_end() == false.
         * @return The RID {cur_page_id_, cur_slot_num_} of the current tuple.
         */
        RID get_rid() const;

        /**
         * @brief Advances the iterator to the next non-deleted tuple.
         *
         * Calls advance_to_valid() to move cur_slot_num_ to the next valid
         * slot on the current page, or to the first valid slot on the next
         * page, fetching and unpinning pages as needed.  When no more valid
         * tuples exist, cur_page_id_ is set to INVALID_PAGE_ID.
         *
         * @return Reference to this iterator (for chaining, though the
         *         conventional use is @c ++it in a loop).
         */
        Iterator& operator++();

        /**
         * @brief Returns true when the iterator has passed the last tuple.
         *
         * @return true if cur_page_id_ == INVALID_PAGE_ID.
         */
        bool is_end() const;

    private:
        /**
         * @brief Private constructor — only TableHeap::begin() creates iterators.
         *
         * @param bpm            BufferPoolManager used to fetch pages.
         * @param first_page_id  The id of the first page in the heap chain.
         */
        Iterator(BufferPoolManager* bpm, page_id_t first_page_id);

        /**
         * @brief Advances cur_slot_num_ / cur_page_id_ until a valid
         *        (non-deleted) tuple is found, or the chain is exhausted.
         *
         * Within the current page: calls TablePage::get_next_valid_tuple_index()
         * (or get_first_valid_tuple_index() if at the start of a page).
         * If no valid slot remains on the current page, reads
         * next_page_id from the page header, unpins the current page,
         * fetches the next page, and repeats.  When cur_page_id_ reaches
         * INVALID_PAGE_ID, is_end() becomes true.
         *
         * WHY advance_to_valid as a separate helper: the same logic is
         * needed both in the constructor (to position at the first valid
         * tuple) and in operator++(), so extracting it avoids duplication.
         */
        void advance_to_valid();

        /** BufferPoolManager used to fetch/unpin pages. */
        BufferPoolManager* bpm_;

        /** Page being scanned; INVALID_PAGE_ID when iteration is complete. */
        page_id_t cur_page_id_;

        /** Slot index currently being visited within cur_page_id_. */
        uint32_t cur_slot_num_;

        /** The current tuple, updated by advance_to_valid() / operator++(). */
        Tuple cur_tuple_;

        /** TableHeap::begin() / end() construct iterators. */
        friend class TableHeap;
    };

    /**
     * @brief Returns an iterator positioned at the first non-deleted tuple.
     *
     * @return Iterator pointing at the first valid tuple, or an end
     *         iterator if the heap is empty or all slots are deleted.
     */
    Iterator begin() const;

    /**
     * @brief Returns a sentinel iterator representing end-of-heap.
     *
     * @return Iterator with is_end() == true.
     */
    Iterator end() const;

private:
    /** BufferPoolManager used for all page fetch/unpin/new_page calls. */
    BufferPoolManager* bpm_;

    /** page_id of the first page in the heap's linked-list chain. */
    page_id_t first_page_id_;
};

}  // namespace minidb
