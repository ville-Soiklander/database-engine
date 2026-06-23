#pragma once

#include <cstdint>
#include <cstring>

#include "common/config.hpp"
#include "common/types.hpp"
#include "storage/tuple.hpp"

/**
 * @file table_page.hpp
 * @brief Slotted-page overlay for a single PAGE_SIZE buffer frame.
 *
 * A TablePage is never heap-allocated or stack-allocated directly.  It is
 * always obtained by reinterpret_cast-ing the raw data returned by
 * BufferPoolManager::fetch_page() / new_page():
 *
 * @code
 *   Page* page = bpm->fetch_page(page_id);
 *   TablePage* tp = reinterpret_cast<TablePage*>(page->GetData());
 * @endcode
 *
 * WHY reinterpret_cast: the same zero-copy overlay pattern as BPlusTreePage.
 * The page frame in the buffer pool IS the storage; casting a pointer to it
 * avoids any extra copy and keeps the in-memory and on-disk representations
 * identical.
 *
 * ## Header layout (first HEADER_SIZE = 20 bytes)
 *
 * @code
 * Bytes  0– 3: page_id        (int32_t)
 * Bytes  4– 7: prev_page_id   (int32_t)  — INVALID_PAGE_ID if first page
 * Bytes  8–11: next_page_id   (int32_t)  — INVALID_PAGE_ID if last page
 * Bytes 12–15: free_space_ptr (uint32_t) — offset of the start of the
 *                                           last-inserted tuple (initially
 *                                           PAGE_SIZE; tuples grow inward
 *                                           from the end of the page)
 * Bytes 16–19: tuple_count    (uint32_t) — total slots allocated including
 *                                           deleted slots
 * @endcode
 *
 * ## Slot array (starts immediately after the header at byte 20)
 *
 * Each slot occupies SLOT_SIZE = 8 bytes:
 *
 * @code
 * Slot i at byte offset (HEADER_SIZE + i * SLOT_SIZE):
 *   bytes 0–3: slot_offset (uint32_t) — byte offset from page start of
 *                                        tuple data
 *   bytes 4–7: slot_size   (uint32_t) — byte length of tuple; 0 means DELETED
 * @endcode
 *
 * ## Free-space formula
 *
 * @code
 *   free_space_remaining =
 *       free_space_ptr - (HEADER_SIZE + tuple_count * SLOT_SIZE)
 * @endcode
 *
 * ## Insert algorithm
 *
 * 1. If free_space_remaining < tuple.get_length() + SLOT_SIZE → return false.
 * 2. free_space_ptr -= tuple.get_length().
 * 3. memcpy tuple data to data_[free_space_ptr].
 * 4. Write new slot: {offset = free_space_ptr, size = tuple.get_length()}.
 * 5. *slot_num = tuple_count; tuple_count++; return true.
 */

namespace minidb {

/**
 * @brief Slotted-page overlay for one PAGE_SIZE-byte buffer frame.
 *
 * Provides structured read/write access to the header fields and tuple
 * data packed inside a raw page buffer.  All field accesses use unaligned
 * memcpy (via read_field / write_field) so the layout is portable across
 * architectures regardless of natural alignment requirements.
 *
 * An instance of this class must always cover exactly PAGE_SIZE bytes of
 * storage.  Obtain one exclusively via reinterpret_cast on a frame returned
 * by the BufferPoolManager — never construct one on the stack or heap.
 */
class TablePage {
public:
    // -----------------------------------------------------------------------
    // Layout constants
    // -----------------------------------------------------------------------

    /** @brief Size of the fixed page header in bytes. */
    static constexpr uint32_t HEADER_SIZE = 20;

    /** @brief Size of a single slot-array entry in bytes. */
    static constexpr uint32_t SLOT_SIZE = 8;

    // -----------------------------------------------------------------------
    // Initialization
    // -----------------------------------------------------------------------

    /**
     * @brief Initializes a freshly allocated page's header fields.
     *
     * Sets page_id, prev_page_id, next_page_id = INVALID_PAGE_ID,
     * free_space_ptr = PAGE_SIZE, and tuple_count = 0.  Must be called
     * exactly once on a newly allocated page before any other method.
     *
     * @param page_id       The page's identifier, as returned by
     *                      BufferPoolManager::new_page().
     * @param prev_page_id  The previous page in the heap chain, or
     *                      INVALID_PAGE_ID if this is the first page.
     */
    void init(page_id_t page_id, page_id_t prev_page_id);

    // -----------------------------------------------------------------------
    // Tuple mutation
    // -----------------------------------------------------------------------

    /**
     * @brief Inserts a tuple into this page.
     *
     * Allocates a new slot and writes the tuple bytes at the current
     * free-space pointer (growing from the end of the page inward).
     * Returns false without modifying the page if there is insufficient
     * free space to hold both the tuple data and a new slot entry.
     *
     * On success *slot_num receives the zero-based index of the newly
     * allocated slot.
     *
     * @param tuple     The tuple to insert.  tuple.get_length() must be > 0.
     * @param slot_num  Out-parameter: receives the slot index of the
     *                  inserted tuple on success.  Must not be nullptr.
     *
     * @return true on success, false if there is not enough free space.
     */
    bool insert_tuple(const Tuple& tuple, uint32_t* slot_num);

    /**
     * @brief Re-inserts a tuple at a specific, previously-recorded slot
     *        index, for crash recovery's redo pass.
     *
     * Unlike insert_tuple() (which always appends at the next sequential
     * slot, get_tuple_count(), and reports that index back to the
     * caller), this method takes the target slot index as an input,
     * because the WAL record being redone already carries the exact RID
     * (page_id + slot_num) the original insert produced - redo must land
     * the row back at that same slot, not wherever this page's current
     * (possibly behind-the-WAL) state would otherwise assign next.
     *
     * Idempotent by design, since a redo pass may need to replay a write
     * whose effects already reached disk before the crash (e.g. via an
     * earlier, unrelated buffer-pool eviction): if `slot_num` already
     * exists (`slot_num < get_tuple_count()`), this call is a no-op and
     * returns true without touching the page - by the invariant that
     * redo always replays the whole WAL in original chronological order,
     * an existing slot at this index is assumed to already hold the
     * correct, identical bytes. Only `slot_num == get_tuple_count()`
     * (the next slot this page would assign on its own) actually
     * allocates and writes a new slot, using the same free-space-pointer
     * mechanics as insert_tuple().
     *
     * @param slot_num  The exact slot index to (re-)insert at, taken from
     *        the WAL record's RID. Must be <= get_tuple_count() - a value
     *        greater than that would mean an earlier slot on this same
     *        page was never redone, which violates the forward-replay-
     *        in-order invariant this method relies on.
     * @param tuple     The tuple bytes to write, taken from the WAL
     *        record's `new_tuple` field. tuple.get_length() must be > 0.
     *
     * @return true if the slot already existed (no-op) or was freshly
     *         written; false if `slot_num == get_tuple_count()` but there
     *         is not enough free space remaining to hold both the tuple
     *         data and a new slot entry (mirrors insert_tuple()'s same
     *         failure mode - should never happen in practice during redo,
     *         since the page held this exact tuple at this exact point in
     *         its history the first time around).
     *
     * @throws std::invalid_argument if `slot_num > get_tuple_count()`.
     */
    bool redo_insert_tuple(uint32_t slot_num, const Tuple& tuple);

    /**
     * @brief Reads a tuple from a slot into @p tuple.
     *
     * Copies slot_size bytes from the page frame into tuple's internal
     * buffer using Tuple::deserialize_from().  The caller must supply a
     * Schema in a higher-level wrapper (TableHeap); this method works
     * directly on raw bytes.
     *
     * WHY the Schema is not a parameter here: TablePage operates at the
     * raw-byte level.  Schema-aware deserialization is the responsibility
     * of TableHeap::get_tuple(), which calls this method and then passes
     * the Schema to Tuple::get_value().  Passing Schema here would couple
     * TablePage to the Catalog layer.
     *
     * @param slot_num  Zero-based slot index.  Must be < get_tuple_count()
     *                  and must not refer to a deleted slot.
     * @param tuple     Out-parameter: populated with the raw bytes of the
     *                  stored tuple on success.  Must not be nullptr.
     *
     * @return true on success, false if slot_num is out of range or the
     *         slot is deleted.
     */
    bool get_tuple(uint32_t slot_num, Tuple* tuple) const;

    /**
     * @brief Logically marks a tuple slot as deleted by setting its size to 0.
     *
     * The bytes on the page are not zeroed; only the slot metadata changes.
     * Phase 2 does not compact the page — the freed space is not reclaimed
     * until a future compaction phase.
     *
     * WHY mark_delete ≡ apply_delete in Phase 2: compaction and space
     * reclamation are Phase 4+ concerns.  Keeping deletion simple (one
     * path, one flag) reduces the bug surface during initial integration.
     *
     * @param slot_num  Zero-based slot index to mark deleted.
     *
     * @return true on success, false if slot_num is out of range or the
     *         slot is already deleted.
     */
    bool mark_delete(uint32_t slot_num);

    /**
     * @brief Updates the tuple data in an existing slot.
     *
     * Only succeeds if the new tuple's byte length exactly matches the
     * existing slot's stored size.  In-place updates are the only kind
     * supported in Phase 2; size-changing updates must be performed as
     * delete + reinsert by the caller.
     *
     * WHY in-place updates only: avoiding page compaction and page-chain
     * restructuring keeps Phase 2 simple and correct.
     *
     * @param new_tuple  The replacement tuple data.
     * @param slot_num   Zero-based index of the slot to update.
     *
     * @return true on success, false if slot_num is out of range, the slot
     *         is deleted, or the sizes do not match.
     */
    bool update_tuple(const Tuple& new_tuple, uint32_t slot_num);

    /**
     * @brief Phase 2 alias for mark_delete() — sets slot_size to 0.
     *
     * Provided for API symmetry with a future Phase 4 implementation where
     * apply_delete() may trigger page compaction.  In Phase 2 the two
     * methods are functionally identical.
     *
     * @param slot_num  Zero-based slot index to mark deleted.
     */
    void apply_delete(uint32_t slot_num);

    // -----------------------------------------------------------------------
    // Page-chain accessors
    // -----------------------------------------------------------------------

    /**
     * @brief Returns this page's page_id.
     *
     * @return The page_id stored in header bytes 0–3.
     */
    page_id_t get_page_id() const;

    /**
     * @brief Returns the previous page's page_id in the heap chain.
     *
     * @return INVALID_PAGE_ID if this is the first page in the chain.
     */
    page_id_t get_prev_page_id() const;

    /**
     * @brief Returns the next page's page_id in the heap chain.
     *
     * @return INVALID_PAGE_ID if this is the last page in the chain.
     */
    page_id_t get_next_page_id() const;

    /**
     * @brief Sets the next page's page_id in the heap chain.
     *
     * Called by TableHeap when a new page is appended to the chain.
     *
     * @param next_page_id  The new successor page's id, or INVALID_PAGE_ID
     *                      to mark this page as the last in the chain.
     */
    void set_next_page_id(page_id_t next_page_id);

    /**
     * @brief Sets the previous page's page_id in the heap chain.
     *
     * @param prev_page_id  The predecessor page's id, or INVALID_PAGE_ID
     *                      to mark this page as the first in the chain.
     */
    void set_prev_page_id(page_id_t prev_page_id);

    // -----------------------------------------------------------------------
    // Space / slot accounting
    // -----------------------------------------------------------------------

    /**
     * @brief Returns the number of free bytes available for new tuple data
     *        and slot entries combined.
     *
     * Computed as:
     * @code
     *   free_space_ptr - (HEADER_SIZE + tuple_count * SLOT_SIZE)
     * @endcode
     *
     * @return Number of free bytes remaining on this page.
     */
    uint32_t get_free_space_remaining() const;

    /**
     * @brief Returns the total number of slots allocated on this page,
     *        including deleted slots.
     *
     * @return The value of the tuple_count header field.
     */
    uint32_t get_tuple_count() const;

    /**
     * @brief Returns whether a given slot is deleted or out of range.
     *
     * A slot is considered deleted if its stored size field equals 0.
     *
     * @param slot_num  Zero-based slot index.
     *
     * @return true if slot_num >= get_tuple_count() or the slot's
     *         stored size == 0.
     */
    bool is_deleted(uint32_t slot_num) const;

    // -----------------------------------------------------------------------
    // Iteration helpers
    // -----------------------------------------------------------------------

    /**
     * @brief Returns the index of the first valid (non-deleted) slot.
     *
     * Used by TableHeap::Iterator to start a full-table scan.
     *
     * @return The zero-based index of the first valid slot, or UINT32_MAX
     *         if no valid slot exists on this page.
     */
    uint32_t get_first_valid_tuple_index() const;

    /**
     * @brief Returns the index of the next valid (non-deleted) slot after
     *        @p cur.
     *
     * Used by TableHeap::Iterator to advance through a page during a
     * full-table scan.
     *
     * @param cur  The current slot index (exclusive lower bound).
     *
     * @return The zero-based index of the next valid slot after @p cur, or
     *         UINT32_MAX if no further valid slot exists on this page.
     */
    uint32_t get_next_valid_tuple_index(uint32_t cur) const;

private:
    // -----------------------------------------------------------------------
    // Low-level field I/O (inlined; defined here so the compiler can always
    // inline them without a separate translation unit)
    // -----------------------------------------------------------------------

    /**
     * @brief Reads a value of type T from byte offset @p offset in data_.
     *
     * Uses memcpy to avoid alignment faults on architectures that require
     * natural alignment for typed loads.
     *
     * @tparam T    The arithmetic or trivially-copyable type to read.
     * @param offset  Byte offset from the start of data_.
     * @return The value at that offset, as type T.
     */
    template <typename T>
    T read_field(uint32_t offset) const {
        T val;
        std::memcpy(&val, data_ + offset, sizeof(T));
        return val;
    }

    /**
     * @brief Writes a value of type T to byte offset @p offset in data_.
     *
     * Uses memcpy for the same alignment-safety reason as read_field().
     *
     * @tparam T    The arithmetic or trivially-copyable type to write.
     * @param offset  Byte offset from the start of data_.
     * @param val     The value to write.
     */
    template <typename T>
    void write_field(uint32_t offset, T val) {
        std::memcpy(data_ + offset, &val, sizeof(T));
    }

    // -----------------------------------------------------------------------
    // Slot-array accessors (inlined via read_field / write_field)
    // -----------------------------------------------------------------------

    /**
     * @brief Returns the tuple byte-offset stored in slot @p slot_num.
     *
     * @param slot_num  Zero-based slot index.
     * @return The byte offset from the start of data_ where the tuple data
     *         begins.
     */
    uint32_t get_slot_offset(uint32_t slot_num) const {
        return read_field<uint32_t>(HEADER_SIZE + slot_num * SLOT_SIZE);
    }

    /**
     * @brief Returns the tuple byte-length stored in slot @p slot_num.
     *
     * A return value of 0 indicates the slot is deleted.
     *
     * @param slot_num  Zero-based slot index.
     * @return The number of bytes of tuple data in this slot.
     */
    uint32_t get_slot_size(uint32_t slot_num) const {
        return read_field<uint32_t>(HEADER_SIZE + slot_num * SLOT_SIZE + sizeof(uint32_t));
    }

    /**
     * @brief Writes both offset and size fields for slot @p slot_num.
     *
     * @param slot_num  Zero-based slot index.
     * @param offset    Byte offset from page start of the tuple data.
     * @param size      Byte length of the tuple data; 0 marks the slot as
     *                  deleted.
     */
    void set_slot(uint32_t slot_num, uint32_t offset, uint32_t size) {
        write_field<uint32_t>(HEADER_SIZE + slot_num * SLOT_SIZE, offset);
        write_field<uint32_t>(HEADER_SIZE + slot_num * SLOT_SIZE + sizeof(uint32_t), size);
    }

    // -----------------------------------------------------------------------
    // Header field accessors (inlined via read_field / write_field)
    // -----------------------------------------------------------------------

    /**
     * @brief Returns the free_space_ptr header field.
     *
     * free_space_ptr is the byte offset from the page start of the
     * beginning of the most-recently-inserted tuple.  Initially PAGE_SIZE;
     * decreases with each insertion.
     *
     * @return Current value of the free_space_ptr header field.
     */
    uint32_t get_free_space_ptr() const {
        return read_field<uint32_t>(12);
    }

    /**
     * @brief Updates the free_space_ptr header field.
     *
     * @param ptr  New value of the free_space_ptr.
     */
    void set_free_space_ptr(uint32_t ptr) {
        write_field<uint32_t>(12, ptr);
    }

    /**
     * @brief Updates the tuple_count header field.
     *
     * @param count  New total number of allocated slots (including deleted).
     */
    void set_tuple_count(uint32_t count) {
        write_field<uint32_t>(16, count);
    }

    // -----------------------------------------------------------------------
    // Raw page storage — must be exactly PAGE_SIZE bytes
    // -----------------------------------------------------------------------

    /**
     * The raw page bytes.
     *
     * WHY a plain char array of PAGE_SIZE: a TablePage object is always
     * overlaid on a buffer-pool frame via reinterpret_cast.  The frame is
     * PAGE_SIZE bytes; having data_ be exactly PAGE_SIZE bytes means
     * sizeof(TablePage) == PAGE_SIZE, making the cast safe (no out-of-bounds
     * access, no padding).
     */
    char data_[PAGE_SIZE];
};

}  // namespace minidb
