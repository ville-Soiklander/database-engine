#pragma once
#include <string>
#include <unordered_set>
#include <vector>
#include "common/types.hpp"
#include "concurrency/log_record.hpp"
#include "storage/tuple.hpp"

/**
 * @file transaction.hpp
 * @brief Per-transaction state: lifecycle, lock sets, and write set.
 */

namespace minidb {

/**
 * @brief A transaction's lifecycle state, per strict two-phase locking (2PL).
 */
enum class TxnState {
    Growing,    ///< Actively acquiring locks; no locks released yet.
    Shrinking,  ///< Releasing locks (under strict 2PL, this happens all at once at commit/abort, so this state is transient).
    Committed,  ///< Transaction committed; all locks released.
    Aborted     ///< Transaction aborted; all locks released.
};

/**
 * @brief One undo-relevant record of a single write this transaction made.
 *
 * Stored in Transaction::write_set_ so a future RecoveryManager (or, once
 * Executor integration exists, abort() itself) can undo this transaction's
 * writes in reverse order if it aborts.
 *
 * WHY this module cannot perform the undo itself yet: undoing a write
 * means calling back into TableHeap (re-insert old_tuple, or delete the
 * row at rid) - but this module has no dependency on Catalog/TableHeap
 * by design (see Module 10's own dependency list: "Disk Manager, Log
 * Manager, Buffer Pool", notably NOT Catalog). Until that integration is
 * built (a future round, alongside the Executor module), write_set_ is
 * bookkeeping only - TransactionManager::abort() can release locks and
 * log an Abort record, but it cannot actually call back into a TableHeap
 * to reverse an Insert/Delete/Update.
 */
struct WriteRecord {
    /** The row affected. */
    RID rid{};

    /** What kind of write this was (Insert, Delete, or Update - never Begin/Commit/Abort/Checkpoint). */
    LogRecordType type = LogRecordType::Insert;

    /** The row's content before the change (for Delete/Update undo). Default/empty for Insert. */
    Tuple old_tuple;

    /** Name of the table the row belongs to (needed to locate the right TableHeap during a future undo). */
    std::string table_name;
};

/**
 * @brief One entry in a Transaction's savepoint stack.
 *
 * Pushed by either an explicit SAVEPOINT statement (`name` is whatever the
 * user wrote, `is_implicit` is false) or a nested BEGIN - a BEGIN issued
 * while a Transaction is already open (`name` is empty, `is_implicit` is
 * true). `write_set_index` records how many WriteRecords existed at the
 * moment this savepoint was created, so a later ROLLBACK TO SAVEPOINT (or
 * a bare ROLLBACK closing a nested BEGIN) knows exactly which suffix of
 * `Transaction::write_set_` to undo.
 *
 * WHY `is_implicit` exists at all: a bare COMMIT/ROLLBACK must behave
 * differently depending on what is on top of the savepoint stack - if it's
 * an implicit savepoint (a nested BEGIN), bare COMMIT/ROLLBACK closes just
 * that nested level; if it's a named savepoint (an explicit SAVEPOINT
 * statement) or the stack is empty, bare COMMIT/ROLLBACK always ends the
 * whole transaction, matching standard SQL where SAVEPOINT never changes
 * COMMIT/ROLLBACK's scope. See ExecutorEngine::handle_commit()/
 * handle_rollback() for where this distinction is actually used.
 */
struct Savepoint {
    /** User-supplied name, or empty for an implicit savepoint pushed by a nested BEGIN. */
    std::string name;

    /** True if this savepoint was pushed by a nested BEGIN rather than an explicit SAVEPOINT statement. */
    bool is_implicit = false;

    /** Transaction::write_set_.size() at the moment this savepoint was created. */
    size_t write_set_index = 0;
};

/**
 * @brief Tracks one in-flight (or finished) transaction's state, locks, and writes.
 *
 * Under strict two-phase locking (2PL), a transaction's lifecycle is:
 *
 * ```
 * Growing -----------> Shrinking -----------> Committed
 *    |  (acquire locks)   (release locks)         ^
 *    |                                             |
 *    +------------------ (release locks) ----> Aborted
 * ```
 *
 * All locks a transaction will ever hold are acquired one at a time while
 * it is in `Growing` - `LockManager::lock_shared()`/`lock_exclusive()`
 * only succeed (for a given transaction) while it is `Growing`. No lock
 * is ever released individually mid-transaction. Instead, at commit or
 * abort time, `TransactionManager` releases *every* lock the transaction
 * holds in one step - which is why `Shrinking` is only a transient,
 * conceptual midpoint here rather than a state with its own observable
 * duration: by the time external code can observe the transaction again,
 * it is already `Committed` or `Aborted`. This "release everything at
 * once, right at the end" policy is what makes the locking strict 2PL
 * (as opposed to plain 2PL, which only requires that no new lock be
 * acquired after the first lock is released, but otherwise allows
 * releasing locks incrementally before commit) - see
 * src/concurrency/README.md for the WHY behind choosing strict over
 * plain 2PL.
 *
 * A Transaction object does not itself acquire/release locks or write
 * log records - it is a passive bookkeeping object that LockManager,
 * LogManager, and TransactionManager all read from and write to.
 */
class Transaction {
public:
    /**
     * @brief Constructs a new Transaction in the GROWING state.
     *
     * @param txn_id The unique id assigned by TransactionManager::begin().
     */
    explicit Transaction(txn_id_t txn_id);

    /** @return This transaction's unique id. */
    txn_id_t get_txn_id() const;

    /** @return This transaction's current lifecycle state. */
    TxnState get_state() const;

    /** @brief Updates this transaction's lifecycle state. */
    void set_state(TxnState state);

    /** @brief Appends a record of a write this transaction made, for future undo. */
    void add_write_record(WriteRecord record);

    /** @return All write records this transaction has made so far, in order. */
    const std::vector<WriteRecord>& get_write_set() const;

    /**
     * @brief Discards every WriteRecord at index @p new_size or beyond.
     *
     * Called after a ROLLBACK TO SAVEPOINT (or a bare ROLLBACK closing a
     * nested BEGIN) has undone that suffix of write_set_ - those
     * WriteRecords no longer describe live data, so a LATER rollback
     * (whole-transaction or to an earlier savepoint) must not attempt to
     * undo them a second time.
     *
     * @param new_size New size of write_set_; must be <= its current size.
     */
    void truncate_write_set(size_t new_size);

    /**
     * @brief Pushes a new savepoint onto this transaction's savepoint stack.
     *
     * Records `write_set_.size()` as the savepoint's boundary. Always
     * pushes a new entry even if @p name duplicates an existing savepoint's
     * name (it shadows the older one for find_savepoint() purposes, until
     * released or rolled back past) - matching SQLite's behavior for
     * repeated SAVEPOINT names.
     *
     * @param name Savepoint name (from an explicit SAVEPOINT statement), or
     *             empty for an implicit savepoint pushed by a nested BEGIN.
     * @param is_implicit True if this savepoint represents a nested BEGIN
     *                     rather than an explicit SAVEPOINT statement.
     */
    void push_savepoint(const std::string& name, bool is_implicit);

    /** @return This transaction's savepoint stack, in the order they were pushed. */
    const std::vector<Savepoint>& get_savepoints() const;

    /**
     * @brief Finds the most recently pushed savepoint named @p name.
     *
     * Searches get_savepoints() from the end (most recent first), since a
     * shadowed (duplicate-named) savepoint must resolve to the newest one -
     * see push_savepoint()'s docs.
     *
     * @param name Savepoint name to search for. Never matches an implicit
     *             savepoint (whose name is always empty, and @p name is
     *             never empty for a real SAVEPOINT/RELEASE/ROLLBACK TO
     *             SAVEPOINT statement - the parser requires an identifier).
     *
     * @return The index into get_savepoints() of the most recent match, or
     *         get_savepoints().size() if no savepoint named @p name exists.
     */
    size_t find_savepoint(const std::string& name) const;

    /**
     * @brief Discards every savepoint at index @p index or beyond.
     *
     * Used by: RELEASE SAVEPOINT (discards the named savepoint and
     * everything pushed after it); ROLLBACK TO SAVEPOINT (discards
     * everything pushed AFTER the named savepoint, calling this with
     * `index + 1` so the named savepoint itself survives); and a bare
     * COMMIT/ROLLBACK closing a nested BEGIN (discards just that one
     * implicit savepoint, calling this with `get_savepoints().size() - 1`).
     *
     * @param index First savepoint index to discard; must be <=
     *              get_savepoints().size().
     */
    void erase_savepoints_from(size_t index);

    /** @brief Records that this transaction holds a shared lock on @p rid. */
    void add_shared_lock(const RID& rid);

    /** @brief Records that this transaction holds an exclusive lock on @p rid. */
    void add_exclusive_lock(const RID& rid);

    /** @brief Removes @p rid from both lock sets (called when a lock is released). */
    void remove_lock(const RID& rid);

    /** @return The set of RIDs this transaction currently holds a shared lock on. */
    const std::unordered_set<RID>& get_shared_locks() const;

    /** @return The set of RIDs this transaction currently holds an exclusive lock on. */
    const std::unordered_set<RID>& get_exclusive_locks() const;

private:
    /// This transaction's unique id, assigned by TransactionManager::begin().
    txn_id_t txn_id_;

    /// Current lifecycle state (see the class docblock's state diagram).
    TxnState state_;

    /// Every write this transaction has made so far, in chronological
    /// order, for a future undo pass to walk in reverse.
    std::vector<WriteRecord> write_set_;

    /// Stack of savepoints (named, from SAVEPOINT statements, and implicit,
    /// from nested BEGINs), in the order they were pushed.
    std::vector<Savepoint> savepoints_;

    /// RIDs this transaction currently holds a shared (read) lock on.
    std::unordered_set<RID> shared_locks_;

    /// RIDs this transaction currently holds an exclusive (write) lock on.
    std::unordered_set<RID> exclusive_locks_;
};

}  // namespace minidb
