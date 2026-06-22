#include "concurrency/transaction_manager.hpp"

#include <vector>

/**
 * @file transaction_manager.cpp
 * @brief Implements TransactionManager's begin/commit/abort lifecycle.
 */

namespace minidb {

TransactionManager::TransactionManager(LogManager* log_manager, LockManager* lock_manager)
    : log_manager_(log_manager), lock_manager_(lock_manager) {}

LogManager* TransactionManager::get_log_manager() const {
    return log_manager_;
}

LockManager* TransactionManager::get_lock_manager() const {
    return lock_manager_;
}

Transaction* TransactionManager::begin() {
    std::lock_guard<std::mutex> lock(latch_);

    txn_id_t id = next_txn_id_.fetch_add(1);
    auto txn = std::make_unique<Transaction>(id);

    LogRecord begin_record;
    begin_record.txn_id = id;
    begin_record.type = LogRecordType::Begin;
    log_manager_->append_log(begin_record);

    // Hand the caller a raw, non-owning pointer while active_transactions_
    // retains the actual std::unique_ptr - ownership of every Transaction
    // stays exclusively here for its full lifetime, committed or aborted.
    Transaction* raw = txn.get();
    active_transactions_[id] = std::move(txn);
    return raw;
}

void TransactionManager::commit(Transaction* txn) {
    LogRecord commit_record;
    commit_record.txn_id = txn->get_txn_id();
    commit_record.type = LogRecordType::Commit;
    lsn_t commit_lsn = log_manager_->append_log(commit_record);

    // WAL durability rule: the Commit record must be forced to disk before
    // this transaction's effects (its now-unlocked rows) are allowed to be
    // observed/built upon by anyone else. If this flush were skipped or
    // moved after the unlocks below, a crash in between could leave other
    // transactions having acted on rows from a transaction recovery has no
    // durable record of having committed.
    log_manager_->flush(commit_lsn);

    // Copy each lock set before iterating: LockManager::unlock() calls
    // Transaction::remove_lock(), which erases from the very
    // unordered_set we would otherwise still be range-for'ing over,
    // invalidating the in-flight iterator (undefined behavior). Iterating
    // a separate snapshot vector instead sidesteps this entirely.
    std::vector<RID> shared_to_release(txn->get_shared_locks().begin(), txn->get_shared_locks().end());
    for (const RID& rid : shared_to_release) {
        lock_manager_->unlock(txn, rid);
    }
    std::vector<RID> exclusive_to_release(txn->get_exclusive_locks().begin(), txn->get_exclusive_locks().end());
    for (const RID& rid : exclusive_to_release) {
        lock_manager_->unlock(txn, rid);
    }

    txn->set_state(TxnState::Committed);
}

void TransactionManager::abort(Transaction* txn) {
    LogRecord abort_record;
    abort_record.txn_id = txn->get_txn_id();
    abort_record.type = LogRecordType::Abort;
    log_manager_->append_log(abort_record);

    // NOTE: this does NOT undo any of txn's writes against actual table
    // data - see WriteRecord's docs in transaction.hpp for why (this
    // module has no Catalog/TableHeap dependency in its current scope).

    // Same iterator-invalidation hazard as commit(): copy each lock set
    // before iterating, since unlock() mutates the live set via
    // Transaction::remove_lock() as a side effect.
    std::vector<RID> shared_to_release(txn->get_shared_locks().begin(), txn->get_shared_locks().end());
    for (const RID& rid : shared_to_release) {
        lock_manager_->unlock(txn, rid);
    }
    std::vector<RID> exclusive_to_release(txn->get_exclusive_locks().begin(), txn->get_exclusive_locks().end());
    for (const RID& rid : exclusive_to_release) {
        lock_manager_->unlock(txn, rid);
    }

    txn->set_state(TxnState::Aborted);
}

}  // namespace minidb
