#pragma once
#include <condition_variable>
#include <list>
#include <mutex>
#include <unordered_map>
#include "common/types.hpp"
#include "concurrency/transaction.hpp"

/**
 * @file lock_manager.hpp
 * @brief Row-level lock manager implementing strict two-phase locking (2PL).
 */

namespace minidb {

/**
 * @brief Strict two-phase locking (2PL) lock manager over individual rows (RIDs).
 *
 * ## Compatibility rules
 *
 * Each RID has zero or more lock holders, in one of two modes:
 *  - **Shared (S)**: compatible with other Shared locks on the same RID
 *    (any number of transactions may read the same row concurrently).
 *  - **Exclusive (X)**: incompatible with every other lock on the same
 *    RID, Shared or Exclusive (only one transaction may write - or hold
 *    any lock at all alongside it - on a given row at a time).
 *
 * | Held \ Requested | Shared | Exclusive |
 * |---|---|---|
 * | (none)   | grant | grant |
 * | Shared   | grant | block |
 * | Exclusive| block | block |
 *
 * ## Blocking behavior
 *
 * `lock_shared()`/`lock_exclusive()` block the calling thread (via
 * `cv_.wait()`) until the requested lock can be granted according to the
 * table above. This means a transaction's worker thread is parked, not
 * spin-waiting, while it waits - `unlock()` notifies `cv_` so waiters can
 * re-check whether their request is now grantable.
 *
 * ## WHY there is no deadlock detection in this round
 *
 * This is a deliberate, explicit scope boundary for this round, not an
 * oversight: a circular wait between two or more transactions (e.g. T1
 * holds an X-lock T2 wants while T2 holds an X-lock T1 wants) will block
 * every thread involved forever, with nothing in this class to detect or
 * break the cycle (no wait-for graph, no timeout, no wound-wait/wait-die
 * scheme). Deadlock detection/prevention is left to be addressed
 * alongside the future RecoveryManager/Executor-integration work, once
 * there is a real workload (multi-statement transactions touching
 * multiple rows through the Executor) to design and test it against.
 * Callers in this round are responsible for avoiding lock-acquisition
 * cycles themselves (e.g. always locking rows in a consistent order).
 */
class LockManager {
public:
    LockManager() = default;

    /**
     * @brief The copy constructor is disabled.
     *
     * WHY: LockManager exclusively owns a mutex and condition_variable
     * that guard a shared lock_table_. Two instances could not coordinate
     * who actually holds which lock, defeating the entire purpose of
     * mutual exclusion.
     */
    LockManager(const LockManager&) = delete;

    /** @brief The assignment operator is disabled. Same justification as the copy constructor. */
    LockManager& operator=(const LockManager&) = delete;

    /**
     * @brief Acquires a shared lock on @p rid for @p txn, blocking if necessary.
     *
     * Blocks the calling thread while any OTHER transaction holds an
     * exclusive lock on @p rid. No-op (returns true immediately) if
     * @p txn already holds a shared or exclusive lock on @p rid.
     *
     * @param txn The requesting transaction. Must be in TxnState::Growing.
     * @param rid The row to lock.
     *
     * @return true once the lock is granted. (Reserved false return for a
     *         future deadlock-detection extension - always true in this
     *         scope.)
     */
    bool lock_shared(Transaction* txn, const RID& rid);

    /**
     * @brief Acquires an exclusive lock on @p rid for @p txn, blocking if necessary.
     *
     * Blocks the calling thread while any OTHER transaction holds a
     * shared or exclusive lock on @p rid.
     *
     * @param txn The requesting transaction. Must be in TxnState::Growing.
     * @param rid The row to lock.
     *
     * @return true once the lock is granted.
     */
    bool lock_exclusive(Transaction* txn, const RID& rid);

    /**
     * @brief Releases whatever lock @p txn holds on @p rid, if any.
     *
     * Wakes up any other transactions waiting on @p rid. Under strict
     * 2PL this is normally only called by TransactionManager::commit()/
     * abort() (releasing every lock the transaction holds at once), not
     * by application code mid-transaction.
     *
     * @param txn The transaction releasing the lock.
     * @param rid The row to unlock.
     *
     * @return true if a lock was released; false if @p txn held no lock
     *         on @p rid.
     */
    bool unlock(Transaction* txn, const RID& rid);

private:
    /** @brief One pending or granted lock request for a single RID. */
    struct LockRequest {
        /// The transaction that issued this request.
        txn_id_t txn_id{};

        /// Whether this is a Shared or Exclusive request.
        enum class Mode { Shared, Exclusive } mode = Mode::Shared;

        /// Whether the lock manager has actually granted this request yet
        /// (false while the requesting thread is still blocked waiting).
        bool granted = false;
    };

    /// Per-RID list of lock requests (granted and pending), in arrival order.
    std::unordered_map<RID, std::list<LockRequest>> lock_table_;

    /// Guards lock_table_ against concurrent access from multiple
    /// transactions' threads.
    std::mutex latch_;

    /// Signaled whenever a lock is released (unlock()), so blocked
    /// lock_shared()/lock_exclusive() callers can re-check grantability.
    std::condition_variable cv_;
};

}  // namespace minidb
