/**
 * @file table_heap.cpp
 * @brief Implementation of TableHeap and its Iterator.
 *
 * A TableHeap is a singly-linked list of TablePages that together store all
 * rows of one table.  The first page's id is recorded by the Catalog in
 * TableInfo::first_page_id; subsequent pages are discovered by following
 * next_page_id chain links stored in each page's header.
 *
 * All page access follows the strict pin/unpin discipline required by the
 * BufferPoolManager: every fetch_page() is paired with an unpin_page() before
 * the caller returns or advances to the next page.  Holding more than one page
 * pinned at a time (which would happen inside a multi-page scan if we did not
 * unpin eagerly) would risk exhausting the buffer pool's pin slots.
 *
 * API notes:
 *   - BufferPoolManager::new_page() takes no parameters and returns a Page*
 *     whose page_id field carries the newly allocated page id.
 *   - Raw page data is accessed via page->data (a plain char[PAGE_SIZE] member),
 *     not via a GetData() method.
 *
 * WHY the Iterator copies the current tuple into cur_tuple_: the page is
 * unpinned immediately after reading the slot, so a reference into the page
 * frame would dangle.  Copying into cur_tuple_ lets operator*() return a
 * stable reference valid until the next operator++() call.
 */

#include "storage/table_heap.hpp"

#include <climits>
#include <stdexcept>

#include "buffer/buffer_pool_manager.hpp"
#include "common/types.hpp"
#include "storage/table_page.hpp"

namespace minidb {

// ---------------------------------------------------------------------------
// TableHeap construction
// ---------------------------------------------------------------------------

/**
 * @brief Opens an existing heap chain whose first page is already initialized.
 *
 * @param bpm            BufferPoolManager that manages all pages in this heap.
 * @param first_page_id  Page id of the first TablePage in the chain.
 */
TableHeap::TableHeap(BufferPoolManager* bpm, page_id_t first_page_id)
    : bpm_(bpm), first_page_id_(first_page_id) {}

/**
 * @brief Factory: allocates and initializes a brand-new first page.
 *
 * Calls bpm->new_page() to obtain a fresh frame, overlays it as a
 * TablePage, calls init(), and then unpins the page (dirty).  Returns a
 * TableHeap pointing at the newly allocated first page.
 *
 * @param bpm                BufferPoolManager; must not be nullptr.
 * @param out_first_page_id  Receives the new page's id on success.
 * @return A TableHeap ready for insert_tuple().
 * @throws std::runtime_error if new_page() returns nullptr (pool full).
 */
TableHeap TableHeap::create(BufferPoolManager* bpm, page_id_t* out_first_page_id) {
    Page* page = bpm->new_page();
    if (page == nullptr) {
        throw std::runtime_error("TableHeap::create: buffer pool is full");
    }
    const page_id_t pid = page->page_id;

    // Overlay the raw frame as a slotted TablePage and initialise its header.
    TablePage* tp = reinterpret_cast<TablePage*>(page->data);
    // WHY prev_page_id = INVALID_PAGE_ID: the first page in a chain has no
    // predecessor, so the prev pointer is left as the sentinel value.
    tp->init(pid, INVALID_PAGE_ID);
    bpm->unpin_page(pid, /*is_dirty=*/true);
    // Flush immediately so this page's header survives a crash before any
    // later flush - see RecoveryManager's docs on why table-row redo
    // depends on this (DiskManager::allocate_page() is synchronous, but
    // TablePage::init()'s header write is not, unless flushed here).
    bpm->flush_page(pid);
    *out_first_page_id = pid;
    return TableHeap(bpm, pid);
}

// ---------------------------------------------------------------------------
// Row mutation
// ---------------------------------------------------------------------------

/**
 * @brief Inserts @p tuple into the first page in the chain with enough space.
 *
 * Scans the page chain from first_page_id_.  For each page, attempts
 * TablePage::insert_tuple().  If the page is full (insert returns false),
 * advances to next_page_id.  If the chain end is reached without finding
 * space, allocates a new page, links it at the chain's tail, and inserts
 * into the new page.
 *
 * @param tuple  Tuple to insert; must fit on a single page.
 * @param rid    Out-parameter: receives {page_id, slot_num} on success.
 * @return true on success, false if a new page could not be allocated.
 */
bool TableHeap::insert_tuple(const Tuple& tuple, RID* rid) {
    page_id_t cur_pid = first_page_id_;

    while (cur_pid != INVALID_PAGE_ID) {
        Page* page = bpm_->fetch_page(cur_pid);
        if (page == nullptr) {
            return false;
        }
        TablePage* tp = reinterpret_cast<TablePage*>(page->data);

        uint32_t slot_num = 0;
        if (tp->insert_tuple(tuple, &slot_num)) {
            // Success: record the physical location and release the pin.
            rid->page_id = cur_pid;
            rid->slot_num = slot_num;
            bpm_->unpin_page(cur_pid, /*is_dirty=*/true);
            return true;
        }

        // Page is full; check whether there is a next page in the chain.
        page_id_t next_pid = tp->get_next_page_id();
        bpm_->unpin_page(cur_pid, /*is_dirty=*/false);

        if (next_pid == INVALID_PAGE_ID) {
            // WHY we allocate here: we have scanned all existing pages and
            // none had space, so a new page must be appended to the chain.
            Page* new_page = bpm_->new_page();
            if (new_page == nullptr) {
                // Buffer pool is completely full; cannot grow the heap.
                return false;
            }
            const page_id_t new_pid = new_page->page_id;

            // Initialise the new page before linking so that its header
            // fields are valid if another thread (or future code) reads them.
            // prev pointer = cur_pid (the old tail).
            TablePage* new_tp = reinterpret_cast<TablePage*>(new_page->data);
            new_tp->init(new_pid, cur_pid);
            // Flush immediately so this page's header survives a crash
            // before any later flush - see RecoveryManager's docs on why
            // table-row redo depends on this.
            bpm_->flush_page(new_pid);

            // Link the old tail page to the new page.
            // WHY re-fetch after new_page(): new_page() may evict frames,
            // so the old tail page could have been evicted and its pointer
            // invalidated.  Re-fetching guarantees a valid, pinned pointer.
            Page* last_page = bpm_->fetch_page(cur_pid);
            if (last_page != nullptr) {
                TablePage* last_tp =
                    reinterpret_cast<TablePage*>(last_page->data);
                last_tp->set_next_page_id(new_pid);
                bpm_->unpin_page(cur_pid, /*is_dirty=*/true);
            }

            // Insert into the new (empty) page.  Must succeed: the page is
            // empty so any single tuple that fits within PAGE_SIZE will land.
            uint32_t new_slot = 0;
            new_tp->insert_tuple(tuple, &new_slot);
            rid->page_id = new_pid;
            rid->slot_num = new_slot;
            bpm_->unpin_page(new_pid, /*is_dirty=*/true);
            return true;
        }

        cur_pid = next_pid;
    }

    // Chain is empty (first_page_id_ == INVALID_PAGE_ID) — should not happen
    // after a successful create(), but guard against it.
    return false;
}

/**
 * @brief Retrieves the tuple at physical location @p rid.
 *
 * Fetches the page, reads the slot into @p tuple via TablePage::get_tuple(),
 * and immediately unpins the page.
 *
 * @param rid    Physical location (page_id, slot_num).
 * @param tuple  Out-parameter: populated with raw bytes on success.
 * @return true on success, false if the page cannot be fetched or the slot
 *         is deleted or out of range.
 */
bool TableHeap::get_tuple(const RID& rid, Tuple* tuple) const {
    Page* page = bpm_->fetch_page(rid.page_id);
    if (page == nullptr) {
        return false;
    }
    const TablePage* tp = reinterpret_cast<const TablePage*>(page->data);
    bool ok = tp->get_tuple(rid.slot_num, tuple);
    bpm_->unpin_page(rid.page_id, /*is_dirty=*/false);
    return ok;
}

/**
 * @brief Logically deletes the row at @p rid (marks the slot as deleted).
 *
 * Delegates to TablePage::mark_delete(); the slot's size field is set to 0.
 * The bytes on the page are NOT zeroed; space is not reclaimed in Phase 2.
 *
 * @param rid  Physical location of the row to delete.
 * @return true on success, false if the page is unavailable or the slot is
 *         already deleted or out of range.
 */
bool TableHeap::mark_delete(const RID& rid) {
    Page* page = bpm_->fetch_page(rid.page_id);
    if (page == nullptr) {
        return false;
    }
    TablePage* tp = reinterpret_cast<TablePage*>(page->data);
    bool ok = tp->mark_delete(rid.slot_num);
    // WHY dirty=ok: only mark the page dirty if the deletion actually changed
    // a slot (to avoid unnecessary write-back for no-op calls).
    bpm_->unpin_page(rid.page_id, /*is_dirty=*/ok);
    return ok;
}

/**
 * @brief Phase 2 alias for mark_delete() — sets slot_size to 0.
 *
 * In a future Phase 4 this method may also compact the page.  For now it
 * forwards to TablePage::apply_delete() which is identical to mark_delete()
 * minus the return value.
 *
 * @param rid  Physical location of the row to delete.
 * @return true if the page was fetched successfully; false if fetch failed.
 */
bool TableHeap::apply_delete(const RID& rid) {
    Page* page = bpm_->fetch_page(rid.page_id);
    if (page == nullptr) {
        return false;
    }
    TablePage* tp = reinterpret_cast<TablePage*>(page->data);
    tp->apply_delete(rid.slot_num);
    bpm_->unpin_page(rid.page_id, /*is_dirty=*/true);
    return true;
}

/**
 * @brief Replaces the tuple data at @p rid with @p new_tuple (in-place).
 *
 * Only succeeds if new_tuple.get_length() exactly matches the slot's stored
 * size.  Size-changing updates must be performed as mark_delete + insert_tuple.
 *
 * @param new_tuple  Replacement tuple data.
 * @param rid        Physical location of the row to update.
 * @return true on success, false if the page is unavailable, the slot is
 *         deleted, or the sizes do not match.
 */
bool TableHeap::update_tuple(const Tuple& new_tuple, const RID& rid) {
    Page* page = bpm_->fetch_page(rid.page_id);
    if (page == nullptr) {
        return false;
    }
    TablePage* tp = reinterpret_cast<TablePage*>(page->data);
    bool ok = tp->update_tuple(new_tuple, rid.slot_num);
    bpm_->unpin_page(rid.page_id, /*is_dirty=*/ok);
    return ok;
}

/**
 * @brief Re-inserts @p tuple at the exact physical location @p rid, for
 *        crash recovery's redo pass.
 *
 * Unlike insert_tuple(), this never scans the chain or allocates a new
 * page: rid.page_id is assumed to already exist on disk (page ids are
 * handed out synchronously by DiskManager::allocate_page()), so the page
 * is fetched directly and the call is delegated to
 * TablePage::redo_insert_tuple(), which itself handles the idempotent
 * already-exists case.
 *
 * @param tuple  Tuple to (re-)insert, from the WAL record's new_tuple field.
 * @param rid    Exact physical location to (re-)insert at.
 * @return true if the page was fetched and TablePage::redo_insert_tuple()
 *         succeeded (including its no-op case); false if the page could
 *         not be fetched or the TablePage-level call itself failed.
 */
bool TableHeap::redo_insert_tuple(const Tuple& tuple, const RID& rid) {
    Page* page = bpm_->fetch_page(rid.page_id);
    if (page == nullptr) {
        return false;
    }
    TablePage* tp = reinterpret_cast<TablePage*>(page->data);
    bool ok = tp->redo_insert_tuple(rid.slot_num, tuple);
    // WHY always unpin dirty=true: a redundant flush of an unchanged page
    // (the no-op "slot already existed" case) is harmless, and this keeps
    // the call simple without needing to distinguish "no-op" from "freshly
    // written" at this layer.
    bpm_->unpin_page(rid.page_id, /*is_dirty=*/true);
    return ok;
}

// ---------------------------------------------------------------------------
// Chain metadata
// ---------------------------------------------------------------------------

/**
 * @brief Returns the page_id of the first page in the heap chain.
 *
 * @return first_page_id_ as recorded by the constructor or create().
 */
page_id_t TableHeap::get_first_page_id() const {
    return first_page_id_;
}

// ---------------------------------------------------------------------------
// Iterator — construction and advance_to_valid
// ---------------------------------------------------------------------------

/**
 * @brief Private constructor; only called by TableHeap::begin() and end().
 *
 * When first_page_id is INVALID_PAGE_ID the iterator is an end-sentinel
 * (is_end() == true immediately).  Otherwise advance_to_valid() is called
 * to position at the first non-deleted tuple.
 *
 * @param bpm            BufferPoolManager used to fetch pages during iteration.
 * @param first_page_id  Id of the first page to scan, or INVALID_PAGE_ID.
 */
TableHeap::Iterator::Iterator(BufferPoolManager* bpm, page_id_t first_page_id)
    : bpm_(bpm),
      cur_page_id_(first_page_id),
      cur_slot_num_(UINT32_MAX) {
    if (cur_page_id_ != INVALID_PAGE_ID) {
        // UINT32_MAX signals advance_to_valid() to use get_first_valid_tuple_index()
        // rather than get_next_valid_tuple_index(), so that slot 0 is not skipped.
        advance_to_valid();
    }
}

/**
 * @brief Scans forward until a non-deleted tuple is found or the chain ends.
 *
 * Starting state:
 *  - cur_page_id_  : the page to begin (or continue) scanning.
 *  - cur_slot_num_ : UINT32_MAX  → scan from the first slot on cur_page_id_.
 *                    any other value → scan AFTER that slot on cur_page_id_.
 *
 * On return:
 *  - If a valid tuple was found: cur_page_id_ and cur_slot_num_ identify it,
 *    and cur_tuple_ holds a copy of its raw bytes.
 *  - If no more valid tuples exist: cur_page_id_ == INVALID_PAGE_ID
 *    (is_end() == true).
 *
 * WHY fetch-read-unpin per page: keeping at most one page pinned at a time
 * prevents exhausting the buffer pool's pin quota during a full table scan
 * over a large heap (many pages → many simultaneous pins would be needed if
 * we held all pages open).
 */
void TableHeap::Iterator::advance_to_valid() {
    while (cur_page_id_ != INVALID_PAGE_ID) {
        Page* page = bpm_->fetch_page(cur_page_id_);
        if (page == nullptr) {
            // Cannot access this page; treat as end of iteration.
            cur_page_id_ = INVALID_PAGE_ID;
            return;
        }
        TablePage* tp = reinterpret_cast<TablePage*>(page->data);

        // Choose the correct lookup depending on whether we are starting a
        // fresh page or continuing from a known slot.
        uint32_t idx = 0;
        if (cur_slot_num_ == UINT32_MAX) {
            idx = tp->get_first_valid_tuple_index();
        } else {
            idx = tp->get_next_valid_tuple_index(cur_slot_num_);
        }

        if (idx != UINT32_MAX) {
            // Found a valid slot on this page; copy the tuple bytes and unpin.
            tp->get_tuple(idx, &cur_tuple_);
            cur_slot_num_ = idx;
            bpm_->unpin_page(cur_page_id_, /*is_dirty=*/false);
            return;
        }

        // No valid slots remain on this page; move to the next page.
        page_id_t next_pid = tp->get_next_page_id();
        bpm_->unpin_page(cur_page_id_, /*is_dirty=*/false);
        cur_page_id_ = next_pid;
        // UINT32_MAX signals that the next page should be scanned from slot 0.
        cur_slot_num_ = UINT32_MAX;
    }
    // cur_page_id_ == INVALID_PAGE_ID: iteration complete.
}

// ---------------------------------------------------------------------------
// Iterator — public interface
// ---------------------------------------------------------------------------

/**
 * @brief Dereferences the iterator to the current tuple.
 *
 * @pre is_end() == false.
 * @return Const reference to cur_tuple_; valid until the next operator++().
 */
const Tuple& TableHeap::Iterator::operator*() const {
    return cur_tuple_;
}

/**
 * @brief Returns the physical location (RID) of the current tuple.
 *
 * @pre is_end() == false.
 * @return The RID {cur_page_id_, cur_slot_num_} of the current tuple.
 */
RID TableHeap::Iterator::get_rid() const {
    return RID{cur_page_id_, cur_slot_num_};
}

/**
 * @brief Advances to the next non-deleted tuple.
 *
 * Looks for the next valid slot after cur_slot_num_ on the current page.
 * If none exists, falls through to the next page via advance_to_valid().
 *
 * @return Reference to this iterator (for chaining, though typical use is
 *         ++it in a loop).
 */
TableHeap::Iterator& TableHeap::Iterator::operator++() {
    // Fetch the current page to learn the next_page_id and the next valid
    // slot index in one trip.
    Page* page = bpm_->fetch_page(cur_page_id_);
    if (page == nullptr) {
        cur_page_id_ = INVALID_PAGE_ID;
        return *this;
    }
    TablePage* tp = reinterpret_cast<TablePage*>(page->data);
    page_id_t next_page_on_chain = tp->get_next_page_id();
    uint32_t next_slot = tp->get_next_valid_tuple_index(cur_slot_num_);
    bpm_->unpin_page(cur_page_id_, /*is_dirty=*/false);

    if (next_slot != UINT32_MAX) {
        // Another valid tuple exists on the same page.
        cur_slot_num_ = next_slot;
        // Re-fetch to copy the tuple bytes.  The page must be re-pinned
        // because we already unpinned it above.
        Page* p2 = bpm_->fetch_page(cur_page_id_);
        if (p2 != nullptr) {
            reinterpret_cast<TablePage*>(p2->data)
                ->get_tuple(next_slot, &cur_tuple_);
            bpm_->unpin_page(cur_page_id_, /*is_dirty=*/false);
        } else {
            // Cannot re-fetch — fall back to end state.
            cur_page_id_ = INVALID_PAGE_ID;
        }
    } else {
        // No more valid slots on this page; advance to the next page in the
        // chain.  advance_to_valid() will scan from slot 0 there.
        cur_page_id_ = next_page_on_chain;
        cur_slot_num_ = UINT32_MAX;
        advance_to_valid();
    }

    return *this;
}

/**
 * @brief Returns true when the iterator has passed the last tuple.
 *
 * @return true if cur_page_id_ == INVALID_PAGE_ID.
 */
bool TableHeap::Iterator::is_end() const {
    return cur_page_id_ == INVALID_PAGE_ID;
}

// ---------------------------------------------------------------------------
// begin() / end()
// ---------------------------------------------------------------------------

/**
 * @brief Returns an iterator positioned at the first non-deleted tuple.
 *
 * @return Iterator at the first valid tuple, or an end iterator if the
 *         heap is empty or all slots are deleted.
 */
TableHeap::Iterator TableHeap::begin() const {
    return Iterator(bpm_, first_page_id_);
}

/**
 * @brief Returns a sentinel iterator representing end-of-heap.
 *
 * @return Iterator with is_end() == true.
 */
TableHeap::Iterator TableHeap::end() const {
    return Iterator(bpm_, INVALID_PAGE_ID);
}

}  // namespace minidb
