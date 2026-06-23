/**
 * @file table_page.cpp
 * @brief Implementation of the TablePage slotted-page overlay.
 *
 * A TablePage is always obtained by reinterpret_cast-ing a raw PAGE_SIZE buffer
 * frame; it is never heap- or stack-allocated directly.  All header and slot
 * fields are accessed through read_field / write_field (defined inline in the
 * header) to guarantee correct unaligned-memcpy behaviour on all architectures.
 *
 * See table_page.hpp for the full layout contract and algorithm descriptions.
 */

#include "storage/table_page.hpp"

#include <cstring>
#include <stdexcept>

namespace minidb {

// ---------------------------------------------------------------------------
// Initialization
// ---------------------------------------------------------------------------

/**
 * @brief Initializes the page header for a freshly allocated page.
 *
 * Writes the five header fields: page_id, prev_page_id, next_page_id
 * (set to INVALID_PAGE_ID), free_space_ptr (set to PAGE_SIZE so that the
 * entire data area is available), and tuple_count (set to 0).
 *
 * @param page_id       The logical page identifier assigned by the buffer pool.
 * @param prev_page_id  The predecessor page in the table heap chain, or
 *                      INVALID_PAGE_ID if this is the first page.
 */
void TablePage::init(page_id_t page_id, page_id_t prev_page_id) {
    write_field<int32_t>(0, page_id);
    write_field<int32_t>(4, prev_page_id);
    write_field<int32_t>(8, INVALID_PAGE_ID);   // next_page_id: none yet
    write_field<uint32_t>(12, static_cast<uint32_t>(PAGE_SIZE)); // free_space_ptr starts at end
    write_field<uint32_t>(16, 0);               // tuple_count: empty page
}

// ---------------------------------------------------------------------------
// Tuple mutation
// ---------------------------------------------------------------------------

/**
 * @brief Inserts a tuple into this page using the slotted-page algorithm.
 *
 * Allocation policy: tuple data grows inward from the end of the page;
 * slot entries grow outward from after the header.  Free space is the gap
 * between the two regions.
 *
 * WHY we check for both tuple data AND the new slot entry: adding a slot
 * entry consumes SLOT_SIZE bytes from the free-space gap just as much as
 * the tuple data itself does.  Forgetting the slot cost leads to overlap.
 *
 * @param tuple     Source tuple whose raw bytes will be copied to the page.
 * @param slot_num  Out-parameter: set to the zero-based slot index on success.
 * @return true if the tuple was inserted; false if insufficient free space.
 */
bool TablePage::insert_tuple(const Tuple& tuple, uint32_t* slot_num) {
    const uint32_t needed = tuple.get_length() + SLOT_SIZE;

    // Check that both the tuple bytes and the new slot entry will fit.
    if (get_free_space_remaining() < needed) {
        return false;
    }

    // Move the free-space pointer down to accommodate the tuple data.
    const uint32_t fsp = get_free_space_ptr() - tuple.get_length();
    std::memcpy(data_ + fsp, tuple.get_data(), tuple.get_length());

    // Record the slot and bump the tuple count.
    const uint32_t count = get_tuple_count();
    set_slot(count, fsp, tuple.get_length());
    *slot_num = count;
    set_tuple_count(count + 1);
    set_free_space_ptr(fsp);

    return true;
}

/**
 * @brief Re-inserts a tuple at a specific, caller-supplied slot index, used
 *        only by crash recovery's redo pass.
 *
 * WHY this differs from insert_tuple(): the WAL record being redone already
 * carries the exact slot_num the original insert produced (as part of its
 * RID), so the slot index is an INPUT here rather than an output. The three-
 * way branch on slot_num vs. get_tuple_count() reflects redo's forward-
 * replay-in-order invariant - see this method's declaration in
 * table_page.hpp for the full contract.
 *
 * @param slot_num  The exact slot index to (re-)insert at.
 * @param tuple     The tuple bytes to write.
 * @return true if the slot already existed (no-op) or was freshly written;
 *         false if there is not enough free space for a fresh write.
 * @throws std::invalid_argument if slot_num > get_tuple_count().
 */
bool TablePage::redo_insert_tuple(uint32_t slot_num, const Tuple& tuple) {
    const uint32_t count = get_tuple_count();

    if (slot_num < count) {
        // This slot was already redone (or never lost) - by the forward-
        // replay-in-order invariant, its bytes already match this exact
        // WAL record, so there is nothing to do.
        return true;
    }

    if (slot_num > count) {
        // A gap would mean an earlier slot on this page was never redone,
        // which violates the invariant this method relies on - a logic
        // error in the caller, not a recoverable condition.
        throw std::invalid_argument(
            "TablePage::redo_insert_tuple: slot_num is beyond get_tuple_count() "
            "(an earlier slot on this page was never redone)");
    }

    // slot_num == count: same mechanics as insert_tuple(), just using the
    // caller-supplied index instead of reading get_tuple_count() into an
    // out-parameter (they are equal in this branch).
    const uint32_t needed = tuple.get_length() + SLOT_SIZE;
    if (get_free_space_remaining() < needed) {
        return false;
    }

    const uint32_t fsp = get_free_space_ptr() - tuple.get_length();
    std::memcpy(data_ + fsp, tuple.get_data(), tuple.get_length());

    set_slot(slot_num, fsp, tuple.get_length());
    set_tuple_count(slot_num + 1);
    set_free_space_ptr(fsp);

    return true;
}

/**
 * @brief Reads a stored tuple out of the page into the caller's Tuple object.
 *
 * Uses Tuple::from_raw() so that no Schema is required at the page layer;
 * schema-aware column extraction is handled by the TableHeap layer above.
 *
 * @param slot_num  Zero-based slot index of the desired tuple.
 * @param tuple     Output parameter filled with the raw bytes on success.
 * @return true on success; false if slot_num is out of range or the slot
 *         has been logically deleted (slot_size == 0).
 */
bool TablePage::get_tuple(uint32_t slot_num, Tuple* tuple) const {
    if (slot_num >= get_tuple_count()) {
        return false;
    }
    if (get_slot_size(slot_num) == 0) {
        // Slot is marked deleted; refuse to read stale bytes.
        return false;
    }
    tuple->from_raw(data_ + get_slot_offset(slot_num), get_slot_size(slot_num));
    return true;
}

/**
 * @brief Logically deletes a tuple by zeroing its slot size field.
 *
 * The tuple bytes remain on the page (no compaction in Phase 2).
 * The space will not be reclaimed until a future compaction phase.
 *
 * @param slot_num  Zero-based slot index to mark as deleted.
 * @return true on success; false if slot_num is out of range or the slot
 *         is already deleted.
 */
bool TablePage::mark_delete(uint32_t slot_num) {
    if (slot_num >= get_tuple_count()) {
        return false;
    }
    if (get_slot_size(slot_num) == 0) {
        // Already deleted — idempotent call is not an error for the caller
        // but we still return false to signal that no change was made.
        return false;
    }
    // WHY offset is also set to 0: a deleted slot carries no meaningful
    // offset; clearing both fields makes the deleted state unambiguous.
    set_slot(slot_num, 0, 0);
    return true;
}

/**
 * @brief Replaces the tuple data in an existing slot in-place.
 *
 * Only same-size updates are supported in Phase 2.  A size change would
 * require moving the tuple data, updating offsets, or compacting the page —
 * all of which are deferred to a later phase.
 *
 * @param new_tuple  Replacement tuple; must have the same byte length as the
 *                   currently stored tuple.
 * @param slot_num   Zero-based slot index to update.
 * @return true on success; false if slot_num is out of range, the slot is
 *         deleted, or the byte lengths differ.
 */
bool TablePage::update_tuple(const Tuple& new_tuple, uint32_t slot_num) {
    if (slot_num >= get_tuple_count()) {
        return false;
    }
    if (get_slot_size(slot_num) == 0) {
        return false;  // Cannot update a deleted slot.
    }
    if (get_slot_size(slot_num) != new_tuple.get_length()) {
        // Size mismatch: only in-place (same-size) updates are supported.
        return false;
    }
    std::memcpy(data_ + get_slot_offset(slot_num),
                new_tuple.get_data(),
                new_tuple.get_length());
    return true;
}

/**
 * @brief Phase 2 alias for mark_delete() — sets the slot's size to 0.
 *
 * In Phase 4+ this method may trigger page compaction and space reclamation.
 * For now it is identical to mark_delete() minus the return value.
 *
 * @param slot_num  Zero-based slot index to mark as deleted.
 */
void TablePage::apply_delete(uint32_t slot_num) {
    if (slot_num >= get_tuple_count()) {
        return;  // No-op for out-of-range slot.
    }
    // Zero both offset and size to mark the slot as permanently deleted.
    set_slot(slot_num, 0, 0);
}

// ---------------------------------------------------------------------------
// Page-chain accessors
// ---------------------------------------------------------------------------

/** @brief Returns the page_id stored in header bytes 0-3. */
page_id_t TablePage::get_page_id() const {
    return read_field<int32_t>(0);
}

/** @brief Returns the previous page's id stored in header bytes 4-7. */
page_id_t TablePage::get_prev_page_id() const {
    return read_field<int32_t>(4);
}

/** @brief Returns the next page's id stored in header bytes 8-11. */
page_id_t TablePage::get_next_page_id() const {
    return read_field<int32_t>(8);
}

/**
 * @brief Updates the next-page pointer in the header.
 *
 * @param next_page_id  New successor page id, or INVALID_PAGE_ID.
 */
void TablePage::set_next_page_id(page_id_t next_page_id) {
    write_field<int32_t>(8, next_page_id);
}

/**
 * @brief Updates the previous-page pointer in the header.
 *
 * @param prev_page_id  New predecessor page id, or INVALID_PAGE_ID.
 */
void TablePage::set_prev_page_id(page_id_t prev_page_id) {
    write_field<int32_t>(4, prev_page_id);
}

// ---------------------------------------------------------------------------
// Space / slot accounting
// ---------------------------------------------------------------------------

/**
 * @brief Returns the number of bytes currently available for new data.
 *
 * Computed as the gap between the free-space pointer (top of tuple data
 * region) and the end of the slot array (bottom of the header + slots region).
 *
 * @return Free bytes usable for new tuple data plus slot entries combined.
 */
uint32_t TablePage::get_free_space_remaining() const {
    return get_free_space_ptr() - (HEADER_SIZE + get_tuple_count() * SLOT_SIZE);
}

/**
 * @brief Returns the total number of allocated slots, including deleted ones.
 *
 * WHY "including deleted": the slot array is append-only in Phase 2; deleted
 * slots leave gaps that are NOT reclaimed until compaction.  tuple_count
 * therefore always reflects the highest slot index + 1.
 *
 * @return Current value of the tuple_count header field.
 */
uint32_t TablePage::get_tuple_count() const {
    return read_field<uint32_t>(16);
}

/**
 * @brief Returns whether the given slot is deleted or out of range.
 *
 * @param slot_num  Zero-based slot index.
 * @return true if slot_num >= tuple_count or the slot's size field is 0.
 */
bool TablePage::is_deleted(uint32_t slot_num) const {
    return slot_num >= get_tuple_count() || get_slot_size(slot_num) == 0;
}

// ---------------------------------------------------------------------------
// Iteration helpers
// ---------------------------------------------------------------------------

/**
 * @brief Returns the index of the first non-deleted slot on this page.
 *
 * Used by TableHeap::Iterator to start a full-table scan without skipping
 * the first valid row.
 *
 * @return Zero-based index of the first valid slot, or UINT32_MAX if no
 *         valid slot exists (empty page or all slots deleted).
 */
uint32_t TablePage::get_first_valid_tuple_index() const {
    const uint32_t count = get_tuple_count();
    for (uint32_t i = 0; i < count; ++i) {
        if (get_slot_size(i) > 0) {
            return i;
        }
    }
    return UINT32_MAX;
}

/**
 * @brief Returns the index of the next non-deleted slot after @p cur.
 *
 * Used by TableHeap::Iterator to advance one position during a scan.
 * The search starts at cur+1 so that the current slot is excluded.
 *
 * @param cur  The index of the slot that was just processed (exclusive).
 * @return Zero-based index of the next valid slot, or UINT32_MAX if none.
 */
uint32_t TablePage::get_next_valid_tuple_index(uint32_t cur) const {
    const uint32_t count = get_tuple_count();
    for (uint32_t i = cur + 1; i < count; ++i) {
        if (get_slot_size(i) > 0) {
            return i;
        }
    }
    return UINT32_MAX;
}

}  // namespace minidb
