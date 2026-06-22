#pragma once
#include <string>
#include "common/types.hpp"
#include "storage/tuple.hpp"

/**
 * @file log_record.hpp
 * @brief Defines the in-memory representation of a single write-ahead log
 *        (WAL) entry.
 *
 * Every state change a Transaction makes (begin, commit, abort, or a row
 * mutation) is described by one LogRecord before — or as part of — that
 * change being considered durable. This is the fundamental WAL durability
 * rule: a log record describing a change must reach stable storage before
 * the change itself is allowed to be considered permanent. LogManager is
 * responsible for assigning LSNs to LogRecords and persisting them;
 * Transaction/TransactionManager are responsible for constructing them at
 * the right moments.
 *
 * This header only defines the LogRecord *shape*. Actually reading log
 * records back from disk to redo committed work or undo uncommitted work
 * after a crash is the job of a future RecoveryManager module, which does
 * not exist yet (explicitly out of scope for this round — see
 * src/concurrency/README.md).
 */

namespace minidb {

/**
 * @brief Discriminator for the kind of event a LogRecord describes.
 */
enum class LogRecordType {
    Begin,      ///< Transaction started.
    Commit,     ///< Transaction committed.
    Abort,      ///< Transaction aborted.
    Insert,     ///< A row was inserted (redo: new_tuple; no undo data needed - undo is "delete it").
    Delete,     ///< A row was deleted (undo: old_tuple; redo is "delete it again").
    Update,     ///< A row was updated (undo: old_tuple; redo: new_tuple).
    Checkpoint  ///< A checkpoint marker (reserved for the future RecoveryManager).
};

/**
 * @brief One write-ahead log entry.
 *
 * Every mutation a Transaction makes is recorded as a LogRecord before
 * (or as) it happens, so a future RecoveryManager could replay (redo)
 * committed work and undo uncommitted work after a crash. This module
 * only produces and persists LogRecords (via LogManager) - actually
 * reading them back to recover is out of scope until a future
 * RecoveryManager module exists.
 *
 * Which fields are meaningful depends on `type`:
 *  - Begin/Commit/Abort/Checkpoint: only lsn, txn_id, type, prev_lsn are
 *    meaningful; rid/old_tuple/new_tuple stay at their defaults.
 *  - Insert: rid + new_tuple are meaningful (old_tuple stays empty -
 *    undoing an insert just means deleting the row, no prior content to
 *    restore).
 *  - Delete: rid + old_tuple are meaningful (new_tuple stays empty -
 *    redoing a delete just means deleting the row again).
 *  - Update: rid + old_tuple + new_tuple are all meaningful.
 */
struct LogRecord {
    /** Monotonically increasing Log Sequence Number, assigned by LogManager::append_log(). */
    lsn_t lsn = INVALID_LSN;

    /** The transaction this record belongs to. */
    txn_id_t txn_id = INVALID_TXN_ID;

    /** What kind of event this record describes. */
    LogRecordType type = LogRecordType::Begin;

    /** The lsn of this same transaction's previous LogRecord, or INVALID_LSN if this is its first. */
    lsn_t prev_lsn = INVALID_LSN;

    /** The row affected, for Insert/Delete/Update records. Unused (default RID) for Begin/Commit/Abort/Checkpoint. */
    RID rid{};

    /**
     * @brief Name of the table @c rid belongs to, for Insert/Delete/Update
     *        records. Empty for Begin/Commit/Abort/Checkpoint.
     *
     * WHY this field exists: a live Transaction's WriteRecord (see
     * concurrency/transaction.hpp) carries the same information for
     * in-process undo (e.g. an explicit ROLLBACK). A LogRecord needs its
     * own copy because a future RecoveryManager reads LogRecords back from
     * disk after a crash, when no live Transaction/WriteRecord exists
     * anymore - without this field, recovery would have no way to find the
     * right Catalog/TableHeap for a given rid.
     */
    std::string table_name;

    /** The row's content before the change, for Delete/Update (used for undo). Default (empty) Tuple otherwise. */
    Tuple old_tuple;

    /** The row's content after the change, for Insert/Update (used for redo). Default (empty) Tuple otherwise. */
    Tuple new_tuple;
};

}  // namespace minidb
