#include "concurrency/lock_manager.hpp"

/**
 * @file lock_manager.cpp
 * @brief Implements LockManager's strict 2PL shared/exclusive locking over RIDs.
 */

namespace minidb {

bool LockManager::lock_shared(Transaction* txn, const RID& rid) {
    std::unique_lock<std::mutex> lock(latch_);

    // Idempotent re-entry: if this transaction already holds a shared OR
    // exclusive lock on rid, it is already as compatible with this request
    // as it can possibly be (an exclusive lock is strictly stronger than a
    // shared one), so there is nothing left to wait for or record again.
    if (txn->get_shared_locks().count(rid) > 0 || txn->get_exclusive_locks().count(rid) > 0) {
        return true;
    }

    std::list<LockRequest>& requests = lock_table_[rid];

    // Per the Shared/Exclusive compatibility table in the header: a shared
    // request is only blocked by a granted EXCLUSIVE lock held by some
    // OTHER transaction. Other transactions' granted shared locks are
    // compatible (many readers may coexist), and the calling transaction's
    // own existing requests can never conflict with itself, so both are
    // excluded from the predicate via the `r.txn_id != txn->get_txn_id()`
    // check. The predicate is re-evaluated every time cv_ is notified
    // (i.e. every time some lock on this RID is released), so the wait
    // ends as soon as the conflicting exclusive lock(s) disappear.
    cv_.wait(lock, [&]() {
        for (const LockRequest& r : requests) {
            if (r.granted && r.mode == LockRequest::Mode::Exclusive && r.txn_id != txn->get_txn_id()) {
                return false;
            }
        }
        return true;
    });

    requests.push_back(LockRequest{txn->get_txn_id(), LockRequest::Mode::Shared, true});
    lock.unlock();
    txn->add_shared_lock(rid);
    return true;
}

bool LockManager::lock_exclusive(Transaction* txn, const RID& rid) {
    std::unique_lock<std::mutex> lock(latch_);

    // Idempotent re-entry: if this transaction already holds an exclusive
    // lock on rid, there is nothing stronger left to acquire.
    // (Note: this does NOT early-return for an existing shared lock - that
    // case must fall through to the upgrade-in-place logic below.)
    if (txn->get_exclusive_locks().count(rid) > 0) {
        return true;
    }

    std::list<LockRequest>& requests = lock_table_[rid];

    // Per the compatibility table, an exclusive request is blocked by ANY
    // granted lock - shared or exclusive - held by some OTHER transaction
    // (exclusive is incompatible with everything). The calling
    // transaction's own existing request (e.g. a shared lock it is about
    // to upgrade) is deliberately excluded via the txn_id check: a
    // transaction upgrading its own shared lock to exclusive must not be
    // made to wait on itself, or it would deadlock against its own
    // request every time.
    cv_.wait(lock, [&]() {
        for (const LockRequest& r : requests) {
            if (r.granted && r.txn_id != txn->get_txn_id()) {
                return false;
            }
        }
        return true;
    });

    // Upgrade-in-place: this transaction may already have a request
    // recorded here (most commonly a previously granted shared lock).
    // Drop that old entry before inserting the new exclusive one so the
    // list never holds two simultaneous requests for the same (rid, txn).
    requests.remove_if([&](const LockRequest& r) { return r.txn_id == txn->get_txn_id(); });
    requests.push_back(LockRequest{txn->get_txn_id(), LockRequest::Mode::Exclusive, true});
    lock.unlock();
    // Clear any stale shared-lock bookkeeping on the Transaction object
    // (set by a prior lock_shared() call) before recording the exclusive
    // lock, so get_shared_locks()/get_exclusive_locks() cannot both
    // report this rid at once.
    txn->remove_lock(rid);
    txn->add_exclusive_lock(rid);
    return true;
}

bool LockManager::unlock(Transaction* txn, const RID& rid) {
    std::lock_guard<std::mutex> lock(latch_);
    auto it = lock_table_.find(rid);
    if (it == lock_table_.end()) {
        // No requests have ever been recorded for this RID at all, so txn
        // cannot hold a lock on it.
        return false;
    }

    std::size_t before = it->second.size();
    it->second.remove_if([&](const LockRequest& r) { return r.txn_id == txn->get_txn_id(); });
    bool removed = it->second.size() < before;

    if (removed) {
        txn->remove_lock(rid);
        // Wake every thread blocked on this RID (and, harmlessly, threads
        // blocked on other RIDs sharing this cv_) so they can re-check
        // their wait predicate now that this lock has been released.
        cv_.notify_all();
    }
    return removed;
}

}  // namespace minidb
