#include "executor/delete_executor.hpp"

#include <cstdint>
#include <vector>

#include "concurrency/log_record.hpp"
#include "concurrency/transaction.hpp"
#include "executor/execution_error.hpp"
#include "executor/expr_evaluator.hpp"
#include "storage/table_heap.hpp"

namespace minidb {

namespace {

/**
 * @brief Converts a Value into the int64_t key format used by Phase 1's
 *        B+Tree index implementation.
 *
 * WHY this exists: the Phase 1 BPlusTree (see catalog.hpp's IndexInfo) only
 * supports int64_t keys. Removing an index entry for a deleted row needs to
 * turn that row's indexed-column Value into that key type, and only
 * INTEGER/BIGINT columns can be losslessly converted.
 *
 * @param v The column Value to convert.
 *
 * @return The Value's data widened to int64_t.
 *
 * @throws ExecutionError if v's type is neither INTEGER nor BIGINT.
 */
int64_t value_to_index_key(const Value& v) {
    switch (v.get_type_id()) {
        case TypeId::INTEGER:
            return static_cast<int64_t>(v.get_integer());
        case TypeId::BIGINT:
            return v.get_bigint();
        default:
            throw ExecutionError("index keys must be an INTEGER or BIGINT column (Phase 1 B+Tree limitation)");
    }
}

}  // namespace

DeleteExecutor::DeleteExecutor(ExecutorContext* ctx, const DeletePlanNode* plan) : ctx_(ctx), plan_(plan) {}

void DeleteExecutor::init() {
    done_ = false;
}

bool DeleteExecutor::next(Tuple* /*tuple*/) {
    if (done_) {
        return false;
    }
    done_ = true;

    TableInfo* info = ctx_->catalog->get_table(plan_->table_name);
    if (info == nullptr) {
        throw ExecutionError("table '" + plan_->table_name + "' does not exist");
    }
    const Schema& schema = info->schema;
    std::vector<IndexInfo*> indexes = ctx_->catalog->get_table_indexes(plan_->table_name);
    TableHeap table_heap(ctx_->bpm, info->first_page_id);

    // DeletePlanNode has no child SeqScan node (see plan_node.hpp), so this
    // executor drives its own sequential scan, using Iterator::get_rid() to
    // recover each row's physical location for mark_delete() below.
    for (auto it = table_heap.begin(); !it.is_end(); ++it) {
        const Tuple& row = *it;
        RID rid = it.get_rid();

        if (plan_->where_clause != nullptr) {
            ExprEvaluator where_eval(&row, &schema);
            Value cond = where_eval.evaluate(*plan_->where_clause);
            // is_true() uniformly treats FALSE, UNKNOWN (a NULL boolean -
            // see its docs in expr_evaluator.hpp), and any non-boolean type
            // as "row does not match", so this row is skipped (not deleted)
            // rather than crashing inside get_boolean().
            if (!is_true(cond)) {
                continue;
            }
        }

        // Extract the row's values BEFORE deleting it, since each index's
        // key for this row must be computed from the still-readable data.
        std::vector<Value> old_values;
        old_values.reserve(schema.get_column_count());
        for (uint32_t i = 0; i < schema.get_column_count(); ++i) {
            old_values.push_back(row.get_value(&schema, i));
        }
        Tuple old_tuple_copy = row;

        // WHY locked here (after the WHERE match, before any mutation):
        // rows that don't match are never locked at all by this executor -
        // SeqScan/IndexScan are responsible for shared-locking rows they
        // merely read; this executor only needs an exclusive lock on rows
        // it is actually about to delete.
        if (ctx_->txn != nullptr) {
            ctx_->lock_manager->lock_exclusive(ctx_->txn, rid);
        }

        table_heap.mark_delete(rid);

        if (ctx_->txn != nullptr) {
            LogRecord record;
            record.txn_id = ctx_->txn->get_txn_id();
            record.type = LogRecordType::Delete;
            record.rid = rid;
            record.table_name = plan_->table_name;
            record.old_tuple = old_tuple_copy;
            ctx_->log_manager->append_log(record);

            ctx_->txn->add_write_record(WriteRecord{rid, LogRecordType::Delete, old_tuple_copy, plan_->table_name});
        }

        // Remove this row's entry from every index defined on the table.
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
            if (found) {
                int64_t key = value_to_index_key(old_values[col_idx]);
                idx->index->remove(key);
            }
        }
    }

    // DML leaf executors never produce result rows for the caller.
    return false;
}

const Schema& DeleteExecutor::output_schema() const {
    return empty_schema_;
}

}  // namespace minidb
