#include "executor/update_executor.hpp"

#include <cstdint>
#include <string>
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
 * supports int64_t keys. Refreshing an index entry after an UPDATE needs to
 * turn the old and new column Values into that key type, and only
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

UpdateExecutor::UpdateExecutor(ExecutorContext* ctx, const UpdatePlanNode* plan) : ctx_(ctx), plan_(plan) {}

void UpdateExecutor::init() {
    done_ = false;
}

bool UpdateExecutor::next(Tuple* /*tuple*/) {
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

    // UpdatePlanNode has no child SeqScan node (see plan_node.hpp), so this
    // executor drives its own sequential scan, using Iterator::get_rid() to
    // recover each row's physical location for the in-place rewrite below.
    for (auto it = table_heap.begin(); !it.is_end(); ++it) {
        const Tuple& row = *it;
        RID rid = it.get_rid();

        if (plan_->where_clause != nullptr) {
            ExprEvaluator where_eval(&row, &schema);
            Value cond = where_eval.evaluate(*plan_->where_clause);
            // is_true() uniformly treats FALSE, UNKNOWN (a NULL boolean -
            // see its docs in expr_evaluator.hpp), and any non-boolean type
            // as "row does not match", so this row is skipped (not updated)
            // rather than crashing inside get_boolean().
            if (!is_true(cond)) {
                continue;
            }
        }

        // WHY locked here (after the WHERE match, before any mutation):
        // rows that don't match are never locked at all by this executor -
        // SeqScan/IndexScan are responsible for shared-locking rows they
        // merely read; this executor only needs an exclusive lock on rows
        // it is actually about to overwrite.
        if (ctx_->txn != nullptr) {
            ctx_->lock_manager->lock_exclusive(ctx_->txn, rid);
        }

        Tuple old_tuple_copy = row;

        // Start from the row's current values, then apply each assignment
        // on top — this lets assignments reference the row's pre-update
        // values (e.g. SET balance = balance + 1) via the same row context.
        std::vector<Value> old_values;
        old_values.reserve(schema.get_column_count());
        for (uint32_t i = 0; i < schema.get_column_count(); ++i) {
            old_values.push_back(row.get_value(&schema, i));
        }
        std::vector<Value> new_values = old_values;

        ExprEvaluator assign_eval(&row, &schema);
        for (const Assignment& a : plan_->assignments) {
            uint32_t idx = 0;
            bool found = false;
            for (uint32_t c = 0; c < schema.get_column_count(); ++c) {
                if (schema.get_column(c).name == a.column) {
                    idx = c;
                    found = true;
                    break;
                }
            }
            if (!found) {
                throw ExecutionError("column '" + a.column + "' not found in table '" + plan_->table_name + "'");
            }
            new_values[idx] = assign_eval.evaluate(*a.value);
        }

        Tuple new_tuple(new_values, &schema);
        // WHY it is safe to update in place while iterating: update_tuple()
        // only succeeds for a same-size replacement (its own documented
        // contract), so it never relocates this row or shifts any other
        // row's slot — the iterator's traversal order and remaining
        // positions are unaffected by this call.
        if (!table_heap.update_tuple(new_tuple, rid)) {
            throw ExecutionError("failed to update row (in-place update requires unchanged row size)");
        }

        if (ctx_->txn != nullptr) {
            LogRecord record;
            record.txn_id = ctx_->txn->get_txn_id();
            record.type = LogRecordType::Update;
            record.rid = rid;
            record.table_name = plan_->table_name;
            record.old_tuple = old_tuple_copy;
            record.new_tuple = new_tuple;
            ctx_->log_manager->append_log(record);

            ctx_->txn->add_write_record(WriteRecord{rid, LogRecordType::Update, old_tuple_copy, plan_->table_name});
        }

        // Refresh every index on this table: remove the old key and insert
        // the new key, but only when the indexed column's value actually
        // changed (avoids needless B+Tree churn for unaffected indexes).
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
                int64_t old_key = value_to_index_key(old_values[col_idx]);
                int64_t new_key = value_to_index_key(new_values[col_idx]);
                if (old_key != new_key) {
                    idx->index->remove(old_key);
                    idx->index->insert(new_key, rid);
                }
            }
        }
    }

    // DML leaf executors never produce result rows for the caller.
    return false;
}

const Schema& UpdateExecutor::output_schema() const {
    return empty_schema_;
}

}  // namespace minidb
