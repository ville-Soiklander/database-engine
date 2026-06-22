#include "concurrency/transaction.hpp"

/**
 * @file transaction.cpp
 * @brief Implementation of Transaction: passive per-transaction bookkeeping
 *        (lifecycle state, lock sets, write set). See transaction.hpp for
 *        the full contract and the strict 2PL state diagram.
 */

namespace minidb {

Transaction::Transaction(txn_id_t txn_id)
    : txn_id_(txn_id), state_(TxnState::Growing) {}

/** @brief See transaction.hpp. */
txn_id_t Transaction::get_txn_id() const {
    return txn_id_;
}

/** @brief See transaction.hpp. */
TxnState Transaction::get_state() const {
    return state_;
}

/** @brief See transaction.hpp. */
void Transaction::set_state(TxnState state) {
    state_ = state;
}

/** @brief See transaction.hpp. */
void Transaction::add_write_record(WriteRecord record) {
    write_set_.push_back(std::move(record));
}

/** @brief See transaction.hpp. */
const std::vector<WriteRecord>& Transaction::get_write_set() const {
    return write_set_;
}

/** @brief See transaction.hpp. */
void Transaction::add_shared_lock(const RID& rid) {
    shared_locks_.insert(rid);
}

/** @brief See transaction.hpp. */
void Transaction::add_exclusive_lock(const RID& rid) {
    exclusive_locks_.insert(rid);
}

/**
 * @brief Removes @p rid from both lock sets.
 *
 * WHY both sets are always cleared rather than picking one: a transaction
 * can only hold one kind of lock on a given RID at a time under this
 * module's locking model, so unconditionally erasing from both sets is
 * simpler than first checking which one actually contains @p rid, and
 * std::unordered_set::erase is a no-op (returns 0) when the key is absent.
 */
void Transaction::remove_lock(const RID& rid) {
    shared_locks_.erase(rid);
    exclusive_locks_.erase(rid);
}

/** @brief See transaction.hpp. */
const std::unordered_set<RID>& Transaction::get_shared_locks() const {
    return shared_locks_;
}

/** @brief See transaction.hpp. */
const std::unordered_set<RID>& Transaction::get_exclusive_locks() const {
    return exclusive_locks_;
}

}  // namespace minidb
