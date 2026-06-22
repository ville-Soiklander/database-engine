#pragma once
#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>
#include "common/types.hpp"
#include "concurrency/lock_manager.hpp"
#include "concurrency/log_manager.hpp"
#include "concurrency/transaction.hpp"

/**
 * @file transaction_manager.hpp
 * @brief Owns the begin/commit/abort lifecycle of every Transaction.
 */

namespace minidb {

/**
 * @brief Owns transaction lifecycle: begin, commit, abort.
 *
 * TransactionManager is the single entry point that creates Transaction
 * objects (via begin()) and owns them for their entire lifetime,
 * regardless of whether they go on to commit or abort - callers receive
 * only a non-owning `Transaction*`, valid for as long as this
 * TransactionManager instance is alive. This keeps ownership unambiguous:
 * exactly one place (`active_transactions_`) is responsible for
 * destroying Transaction objects, so nothing else needs to reason about
 * their lifetime.
 *
 * ## The commit-must-flush-before-returning durability rule
 *
 * commit() appends a Commit LogRecord and then calls
 * `LogManager::flush()` up to that record's LSN *before* releasing any
 * of the transaction's locks or marking it Committed. This ordering is
 * exactly the WAL durability rule applied to commit: a transaction's
 * effects must not be treated as final (locks released, allowing other
 * transactions to see/build on them) until the fact that it committed is
 * itself durable on disk. If commit() released locks first and the
 * process crashed before the flush happened, a future RecoveryManager
 * would have no record that this transaction ever committed, even though
 * other transactions may already have observed and acted on its
 * now-unlocked rows.
 *
 * ## abort()'s documented limitation
 *
 * abort() appends an Abort LogRecord and releases the transaction's
 * locks, but it does NOT undo any table mutations the transaction made.
 * This is not an oversight: undoing a write means calling back into a
 * TableHeap (re-insert the old tuple, or delete the newly-inserted row),
 * and this module deliberately has no dependency on Catalog/TableHeap
 * (see Module 10's own dependency list, and WriteRecord's docs in
 * transaction.hpp for the full rationale). Real undo-on-abort will be
 * implemented once Executor/Catalog integration is built, in a later
 * round.
 */
class TransactionManager {
public:
    /**
     * @brief Constructs a TransactionManager bound to a LogManager and LockManager.
     *
     * @param log_manager  Used to append Begin/Commit/Abort records. Not owned.
     * @param lock_manager Used to release every lock a transaction holds
     *        at commit/abort time. Not owned.
     */
    TransactionManager(LogManager* log_manager, LockManager* lock_manager);

    /**
     * @brief Returns the LogManager this TransactionManager appends to.
     *
     * Added so that a caller holding only a TransactionManager* (e.g.
     * ExecutorEngine, see executor_engine.cpp's run()) can still reach the
     * same LogManager every Transaction's WAL records must be appended to,
     * without needing its own separately-passed-in LogManager* that could
     * accidentally point at a different instance.
     *
     * @return The non-owning LogManager* passed to the constructor.
     */
    LogManager* get_log_manager() const;

    /**
     * @brief Returns the LockManager this TransactionManager releases locks through.
     *
     * Same rationale as get_log_manager(): lets ExecutorEngine wire up
     * ExecutorContext::lock_manager from the one TransactionManager* it is
     * already given, guaranteeing it is the same LockManager instance that
     * commit()/abort() will later release locks through.
     *
     * @return The non-owning LockManager* passed to the constructor.
     */
    LockManager* get_lock_manager() const;

    /**
     * @brief Starts a new transaction.
     *
     * Assigns a fresh txn_id, creates a Transaction in TxnState::Growing,
     * appends a Begin LogRecord, and stores the Transaction (owned) for
     * the duration of its lifecycle.
     *
     * @return A non-owning pointer to the new Transaction, valid until
     *         this TransactionManager is destroyed.
     */
    Transaction* begin();

    /**
     * @brief Commits @p txn: durably logs the commit, then releases its locks.
     *
     * Appends a Commit LogRecord and calls LogManager::flush() up to that
     * record's LSN BEFORE releasing any lock (the WAL durability rule:
     * the commit must be durable before its effects are considered
     * final), then releases every lock @p txn holds via LockManager, then
     * sets @p txn's state to TxnState::Committed.
     *
     * @param txn The transaction to commit. Must be in TxnState::Growing.
     */
    void commit(Transaction* txn);

    /**
     * @brief Aborts @p txn: logs the abort and releases its locks.
     *
     * Appends an Abort LogRecord, releases every lock @p txn holds via
     * LockManager, and sets @p txn's state to TxnState::Aborted. Does
     * NOT undo any of @p txn's writes against the actual table data -
     * see Transaction::WriteRecord's docs for why that is out of scope
     * for this module in its current form.
     *
     * @param txn The transaction to abort.
     */
    void abort(Transaction* txn);

private:
    /// Used to append Begin/Commit/Abort log records. Not owned by this class.
    LogManager* log_manager_;

    /// Used to release every lock a transaction holds at commit/abort
    /// time. Not owned by this class.
    LockManager* lock_manager_;

    /// Next txn_id to assign; incremented atomically by begin().
    std::atomic<txn_id_t> next_txn_id_{0};

    /// Every Transaction this manager has created, keyed by txn_id and
    /// owned for its entire lifetime (committed or aborted transactions
    /// remain here, not erased, so get_txn_id()-keyed lookups stay valid).
    std::unordered_map<txn_id_t, std::unique_ptr<Transaction>> active_transactions_;

    /// Guards active_transactions_ and next_txn_id_ against concurrent
    /// begin()/commit()/abort() calls from multiple threads.
    std::mutex latch_;
};

}  // namespace minidb
