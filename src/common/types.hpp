#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

/**
 * @file types.hpp
 * @brief Fundamental type aliases, identifiers and sentinel constants.
 *
 * This header contains the types shared across the whole MiniDB project.
 * All modules (storage, buffer pool, index, catalog, executor, concurrency)
 * use these same alias types so that, for example, page numbers and
 * transaction IDs are never confused with raw int/long values in any
 * interface.
 */

namespace minidb {

/**
 * @brief Disk page identifier (page id).
 *
 * Identifies a single PAGE_SIZE-sized page in the database file. The value
 * 0 is reserved for the meta page (see disk_manager.hpp), so valid
 * data/index pages start from 1.
 */
using page_id_t = int32_t;

/**
 * @brief Buffer pool frame identifier.
 *
 * Identifies a single in-memory page slot in the buffer pool's page table.
 * This is a different value space than page_id_t, because the same
 * frame_id can hold a page with a different page_id at different points
 * in time.
 */
using frame_id_t = int32_t;

/**
 * @brief Transaction identifier (transaction id).
 *
 * 64-bit, so that identifiers do not run out in a long-lived database even
 * if a large number of transactions are created.
 */
using txn_id_t = int64_t;

/**
 * @brief Log record sequence number (Log Sequence Number).
 *
 * Identifies a write-ahead log (WAL) record with an increasing, monotonic
 * number. Used e.g. during recovery (analysis/redo/undo passes) and to
 * determine the flush boundary.
 */
using lsn_t = int64_t;

/**
 * @brief Table identifier (table object id) in the Catalog module.
 *
 * Unsigned, because negative table identifiers do not exist and there is
 * no need for a sentinel value for them (a missing table is expressed e.g.
 * with std::optional or a nullptr TableInfo* pointer).
 */
using table_oid_t = uint32_t;

/**
 * @brief Index identifier (index object id) in the Catalog module.
 *
 * Same rationale as table_oid_t - index identifiers are always
 * non-negative.
 */
using index_oid_t = uint32_t;

/**
 * @brief Sentinel value describing "no page" / an invalid page_id.
 *
 * Used e.g. to indicate that a page has not yet been allocated, or that a
 * lookup did not find a page. Since 0 is a valid page_id (the meta page)
 * and all non-negative values can be valid data pages, the sentinel must
 * be negative.
 */
constexpr page_id_t INVALID_PAGE_ID = -1;

/**
 * @brief Sentinel value describing an invalid/non-existent transaction.
 *
 * Same rationale as INVALID_PAGE_ID: all real transaction identifiers are
 * non-negative, so -1 is a safe "no transaction" marker.
 */
constexpr txn_id_t INVALID_TXN_ID = -1;

/**
 * @brief Sentinel value describing an invalid/non-existent LSN.
 *
 * Used e.g. as the initial value of a transaction's prev_lsn field before
 * the first log record.
 */
constexpr lsn_t INVALID_LSN = -1;

/**
 * @brief Record Identifier (RID) - identifies a single row (tuple) in the
 *        database.
 *
 * An RID consists of the page on which the row is located and the slot
 * number within that page's slotted page structure. RID acts e.g. as the
 * value type for B+Tree indexes (key -> RID) and as the identifier of
 * lockable resources in the Lock Manager.
 */
struct RID {
    /** The page on which the row is located. */
    page_id_t page_id;
    /** The row's slot index in the page's slot table. */
    uint32_t slot_num;

    /**
     * @brief Compares two RIDs for equality.
     *
     * @param other The RID to compare against.
     * @return true if both page_id and slot_num match, false otherwise.
     */
    bool operator==(const RID& other) const noexcept {
        return page_id == other.page_id && slot_num == other.slot_num;
    }

    /**
     * @brief Compares two RIDs for inequality.
     *
     * @param other The RID to compare against.
     * @return true if page_id or slot_num differs, false otherwise.
     */
    bool operator!=(const RID& other) const noexcept {
        return !(*this == other);
    }
};

}  // namespace minidb

namespace std {

/**
 * @brief std::hash specialization for the RID type.
 *
 * WHY: RID is used as a key in std::unordered_map and std::unordered_set
 * containers (e.g. LockManager::lock_table_ of type
 * unordered_map<RID, ...> and Transaction::shared_locks_/exclusive_locks_
 * of type unordered_set<RID>). Without this specialization the compiler
 * would not know how to compute a hash from an RID value, and the code
 * would not compile.
 *
 * The hash combines page_id and slot_num using bit operations so that the
 * hashes of the two fields do not simply add together (which would
 * increase the probability of collisions, e.g. when page_id == slot_num).
 */
template <>
struct hash<minidb::RID> {
    /**
     * @brief Computes the hash value for an RID.
     *
     * @param rid The RID to hash.
     * @return A size_t hash value that depends on both page_id and
     *         slot_num.
     */
    size_t operator()(const minidb::RID& rid) const noexcept {
        const size_t h1 = std::hash<minidb::page_id_t>{}(rid.page_id);
        const size_t h2 = std::hash<uint32_t>{}(rid.slot_num);
        // Combine the hashes by rotating the first bit, so that
        // (page_id, slot_num) and (slot_num, page_id) value pairs do not
        // produce the same hash.
        return h1 ^ (h2 + 0x9e3779b9U + (h1 << 6) + (h1 >> 2));
    }
};

}  // namespace std
