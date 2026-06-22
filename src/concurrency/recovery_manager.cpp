#include "concurrency/recovery_manager.hpp"

#include <stdexcept>

#include "storage/table_heap.hpp"

namespace minidb {

namespace {

/**
 * @brief Converts a Value into the int64_t key format used by Phase 1's
 *        B+Tree index implementation.
 *
 * WHY this exists: the Phase 1 BPlusTree (see catalog.hpp's IndexInfo) only
 * supports int64_t keys. Undoing a write's effect on an index (insert,
 * remove, or refresh a key) needs to turn an indexed column's Value into
 * that key type, and only INTEGER/BIGINT columns can be losslessly
 * converted - this mirrors the identically-named, deliberately duplicated
 * helper in insert_executor.cpp/update_executor.cpp/delete_executor.cpp/
 * executor_engine.cpp (this project's established convention is to keep
 * this small helper local to each translation unit that needs it, rather
 * than sharing it via a header).
 *
 * @param v The column Value to convert.
 *
 * @return The Value's data widened to int64_t.
 *
 * @throws std::logic_error if v's type is neither INTEGER nor BIGINT.
 */
int64_t value_to_index_key(const Value& v) {
    switch (v.get_type_id()) {
        case TypeId::INTEGER:
            return static_cast<int64_t>(v.get_integer());
        case TypeId::BIGINT:
            return v.get_bigint();
        default:
            // WHY std::logic_error rather than ExecutionError: RecoveryManager
            // lives in the concurrency module and runs at startup, before any
            // SQL statement is executed - it has no dependency on (and must
            // not introduce one on) the executor module's exception type.
            throw std::logic_error("RecoveryManager: index keys must be an INTEGER or BIGINT column "
                                    "(Phase 1 B+Tree limitation)");
    }
}

}  // namespace

RecoveryManager::RecoveryManager(LogManager* log_manager, Catalog* catalog, BufferPoolManager* bpm)
    : log_manager_(log_manager), catalog_(catalog), bpm_(bpm) {}

void RecoveryManager::recover() {
    // Analysis must finish populating loser_writes_ before undo consumes it
    // - see this class's docs for why these two passes run in this fixed
    // order (undo_pass() has nothing to do until analysis_pass() has
    // classified every transaction in the WAL as a winner or a loser).
    analysis_pass();
    undo_pass();
}

void RecoveryManager::analysis_pass() {
    std::vector<LogRecord> records = log_manager_->read_all_records();

    // Walk every record in LSN (chronological) order, classifying each
    // txn_id as a winner (has a Commit record) or a loser (everything
    // else - see this class's docs on why an Abort record does NOT make a
    // transaction a winner).
    for (const LogRecord& record : records) {
        switch (record.type) {
            case LogRecordType::Begin:
                // Ensure an entry exists for this txn_id, even if it never
                // performs a single write before the crash (e.g. a
                // transaction that only ran SELECTs). operator[] default-
                // constructs an empty vector if absent, and is a safe no-op
                // if a write record for this txn_id was somehow already
                // seen (should never happen given LSN order, but handled
                // safely either way).
                loser_writes_[record.txn_id];
                break;
            case LogRecordType::Insert:
            case LogRecordType::Delete:
            case LogRecordType::Update:
                // Append this write to the transaction's buffered write
                // list, creating the entry if it is somehow missing (same
                // operator[] safety as above).
                loser_writes_[record.txn_id].push_back(record);
                break;
            case LogRecordType::Commit:
                // This transaction is a winner - its writes (to the extent
                // they reached disk) are correct and must never be undone.
                // Erasing a key that is not present is a safe no-op (e.g. a
                // read-only transaction with no Begin/write entry at all).
                loser_writes_.erase(record.txn_id);
                break;
            case LogRecordType::Abort:
                // Deliberately NOT erased - per this class's documented
                // reasoning, TransactionManager::abort() itself never
                // undoes writes, so an aborted transaction is still a
                // loser whose writes undo_pass() must fix up. Leave its
                // entry (if any) untouched.
                break;
            case LogRecordType::Checkpoint:
                // Unused placeholder - no special handling in this phase
                // (see this class's "No checkpoint support" doc).
                break;
        }
    }
}

void RecoveryManager::undo_pass() {
    // Order across different transactions does not matter - their write
    // sets are independent (no two transactions ever share a WriteRecord).
    for (auto& [txn_id, records] : loser_writes_) {
        // A fresh rid_remap per transaction: mirrors
        // ExecutorEngine::undo_transaction_writes()'s own per-transaction
        // remap, since a delete-then-reinsert RID relocation within one
        // transaction's write set must not leak into another transaction's
        // undo replay.
        std::unordered_map<RID, RID> rid_remap;
        // Replay this transaction's own records in REVERSE order - the
        // most recent write must be undone first, in case an earlier write
        // touched the same row.
        //
        // WHY each record's undo is wrapped in its own try/catch: one
        // unexpected failure undoing a single record must not prevent
        // recovery from continuing to undo this transaction's remaining
        // records, nor the next loser transaction's entirely independent
        // write set - recover() is meant to bring the database back online
        // as completely as possible, not to halt entirely on the first
        // problem it meets.
        for (auto it = records.rbegin(); it != records.rend(); ++it) {
            try {
                undo_write_record(*it, rid_remap);
            } catch (...) {
                // Intentionally swallowed - see the WHY above.
            }
        }
    }
}

void RecoveryManager::undo_write_record(const LogRecord& record, std::unordered_map<RID, RID>& rid_remap) {
    TableInfo* info = catalog_->get_table(record.table_name);
    if (info == nullptr) {
        // The table no longer exists (e.g. dropped by some later,
        // already-committed statement). There is nothing left to undo the
        // row mutation against - silently skip, matching
        // ExecutorEngine::undo_write_record()'s identical tolerance for an
        // already-gone target table.
        return;
    }
    const Schema& schema = info->schema;
    std::vector<IndexInfo*> indexes = catalog_->get_table_indexes(record.table_name);
    TableHeap table_heap(bpm_, info->first_page_id);

    // record.rid is this row's physical location AT THE TIME this write
    // was originally made. If a LATER (chronologically) write on the same
    // logical row has already been undone earlier in this reverse-order
    // loop and that undo relocated the row (only a Delete-undo's
    // re-insert does this - see below), the row's CURRENT location is
    // whatever rid_remap maps record.rid to, not record.rid itself.
    RID effective_rid = record.rid;
    if (auto found = rid_remap.find(record.rid); found != rid_remap.end()) {
        effective_rid = found->second;
    }

    switch (record.type) {
        case LogRecordType::Insert: {
            // Undoing an INSERT means deleting the row it created. Read
            // the row's current values FIRST (before mark_delete()) so
            // each index's key for this row can still be computed from
            // still-readable data.
            Tuple current_tuple;
            if (table_heap.get_tuple(effective_rid, &current_tuple)) {
                for (IndexInfo* idx : indexes) {
                    uint32_t col_idx = 0;
                    bool found = false;
                    for (uint32_t c = 0; c < schema.get_column_count(); ++c) {
                        if (schema.get_column(c).name == idx->column_name) {
                            col_idx = c;
                            found = true;
                            break;
                        }
                    }
                    // WHY also gate on the column's type here: if the
                    // original write's own index-maintenance loop already
                    // threw partway through (e.g. an index exists on a
                    // VARCHAR column - Phase 1's B+Tree only supports
                    // INTEGER/BIGINT keys), that index never received an
                    // entry for this row. Calling value_to_index_key() on
                    // it during undo would throw a second time, here from
                    // inside recovery itself - skip ineligible columns
                    // instead, mirroring ExecutorEngine::undo_write_record()'s
                    // identical guard.
                    if (found && (schema.get_column(col_idx).type == TypeId::INTEGER ||
                                  schema.get_column(col_idx).type == TypeId::BIGINT)) {
                        int64_t key = value_to_index_key(current_tuple.get_value(&schema, col_idx));
                        idx->index->remove(key);
                    }
                }
            }
            table_heap.mark_delete(effective_rid);
            break;
        }
        case LogRecordType::Delete: {
            // Undoing a DELETE means re-inserting the row's prior content.
            // The row no longer exists at effective_rid, so a fresh RID is
            // obtained from insert_tuple() - the row's data is restored,
            // just possibly at a new physical location. Record that
            // remapping so any earlier write on this same logical row
            // (processed later in this reverse loop) redirects to it too.
            RID new_rid;
            if (table_heap.insert_tuple(record.old_tuple, &new_rid)) {
                rid_remap[record.rid] = new_rid;
                for (IndexInfo* idx : indexes) {
                    uint32_t col_idx = 0;
                    bool found = false;
                    for (uint32_t c = 0; c < schema.get_column_count(); ++c) {
                        if (schema.get_column(c).name == idx->column_name) {
                            col_idx = c;
                            found = true;
                            break;
                        }
                    }
                    // See the matching comment in the Insert case above.
                    if (found && (schema.get_column(col_idx).type == TypeId::INTEGER ||
                                  schema.get_column(col_idx).type == TypeId::BIGINT)) {
                        int64_t key = value_to_index_key(record.old_tuple.get_value(&schema, col_idx));
                        idx->index->insert(key, new_rid);
                    }
                }
            }
            break;
        }
        case LogRecordType::Update: {
            // Undoing an UPDATE means overwriting the row with old_tuple
            // at its current rid (Update never relocates a row, but a
            // LATER Delete-undo on this same row, processed earlier in
            // this reverse loop, may have already moved it to a new RID,
            // hence effective_rid rather than record.rid). Read the row's
            // current (post-update, pre-undo) values FIRST so the index
            // refresh below can compute both the key to remove (from the
            // current value, about to be overwritten) and the key to
            // insert (from old_tuple, the value being restored).
            Tuple current_tuple;
            bool have_current = table_heap.get_tuple(effective_rid, &current_tuple);
            table_heap.update_tuple(record.old_tuple, effective_rid);
            if (have_current) {
                for (IndexInfo* idx : indexes) {
                    uint32_t col_idx = 0;
                    bool found = false;
                    for (uint32_t c = 0; c < schema.get_column_count(); ++c) {
                        if (schema.get_column(c).name == idx->column_name) {
                            col_idx = c;
                            found = true;
                            break;
                        }
                    }
                    // See the matching comment in the Insert case above.
                    if (found && (schema.get_column(col_idx).type == TypeId::INTEGER ||
                                  schema.get_column(col_idx).type == TypeId::BIGINT)) {
                        int64_t current_key = value_to_index_key(current_tuple.get_value(&schema, col_idx));
                        int64_t restored_key = value_to_index_key(record.old_tuple.get_value(&schema, col_idx));
                        if (current_key != restored_key) {
                            idx->index->remove(current_key);
                            idx->index->insert(restored_key, effective_rid);
                        }
                    }
                }
            }
            break;
        }
        default:
            // analysis_pass() only ever appends Insert/Delete/Update
            // records into loser_writes_'s vectors (Begin/Commit/Abort/
            // Checkpoint records are handled separately, never stored) -
            // this case should be unreachable. Kept as a defensive
            // fallback rather than relying solely on compiler warnings for
            // an enum mismatch, matching
            // ExecutorEngine::undo_write_record()'s own unreachable
            // fallback (which throws ExecutionError - unavailable here
            // since RecoveryManager has no dependency on the executor
            // module, so std::logic_error is used instead).
            throw std::logic_error("RecoveryManager: unexpected LogRecordType in loser_writes_ write set");
    }
}

}  // namespace minidb
