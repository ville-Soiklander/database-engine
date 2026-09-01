#include "executor/insert_executor.hpp"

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
 * supports int64_t keys. Index maintenance (insert/update/delete) needs to
 * turn an indexed column's Value into that key type before calling into the
 * tree, and only INTEGER/BIGINT columns can be losslessly converted.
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

/**
 * @brief Builds a zero-value placeholder for a column that INSERT did not
 *        receive an explicit value for.
 *
 * WHY a zero value rather than a true SQL NULL: Phase 2's Tuple/Value
 * on-disk format (see tuple.hpp / value.hpp) is a fixed-layout encoding
 * with no per-column NULL bitmap, so there is no byte-level way to mark
 * "this column is NULL". Using a zero-value of the column's *own* declared
 * type guarantees the bytes serialize and deserialize correctly under that
 * fixed layout, even though it does not yet model true SQL NULL semantics.
 *
 * @param col The column to build a default value for.
 *
 * @return A zero/empty Value matching col's TypeId.
 *
 * @throws ExecutionError if col.type has no recognized mapping.
 */
Value default_value_for_column(const Column& col) {
    switch (col.type) {
        case TypeId::BOOLEAN:
            return Value(false);
        case TypeId::INTEGER:
            return Value(static_cast<int32_t>(0));
        case TypeId::BIGINT:
            return Value(static_cast<int64_t>(0), TypeId::BIGINT);
        case TypeId::FLOAT:
            return Value(0.0f);
        case TypeId::DOUBLE:
            return Value(0.0);
        case TypeId::VARCHAR:
            return Value(std::string());
        case TypeId::TIMESTAMP:
            return Value(static_cast<int64_t>(0), TypeId::TIMESTAMP);
        default:
            throw ExecutionError("column has no valid type");
    }
}

}  // namespace

InsertExecutor::InsertExecutor(ExecutorContext* ctx, const InsertPlanNode* plan) : ctx_(ctx), plan_(plan) {}

void InsertExecutor::init() {
    done_ = false;
}

bool InsertExecutor::next(Tuple* /*tuple*/) {
    if (done_) {
        return false;
    }
    done_ = true;

    TableInfo* info = ctx_->catalog->get_table(plan_->table_name);
    if (info == nullptr) {
        throw ExecutionError("table '" + plan_->table_name + "' does not exist");
    }
    const Schema& schema = info->schema;

    // Start every column at its type's zero value, then overwrite the
    // columns that plan_->column_names actually names. This way any column
    // omitted from an explicit INSERT column list ends up with a
    // well-defined, schema-consistent placeholder instead of an undefined
    // or mismatched value.
    std::vector<Value> values;
    values.reserve(schema.get_column_count());
    for (uint32_t i = 0; i < schema.get_column_count(); ++i) {
        values.push_back(default_value_for_column(schema.get_column(i)));
    }

    // INSERT's VALUES list consists of constant expressions — there is no
    // current row to resolve a ColumnRefExpr against, so the evaluator is
    // bound with no row context (nullptr, nullptr).
    ExprEvaluator eval(nullptr, nullptr);
    for (std::size_t i = 0; i < plan_->column_names.size(); ++i) {
        uint32_t schema_idx = 0;
        bool found = false;
        for (uint32_t c = 0; c < schema.get_column_count(); ++c) {
            if (schema.get_column(c).name == plan_->column_names[i]) {
                schema_idx = c;
                found = true;
                break;
            }
        }
        if (!found) {
            throw ExecutionError("column '" + plan_->column_names[i] + "' not found in table '" + plan_->table_name +
                                  "'");
        }
        values[schema_idx] = eval.evaluate(*plan_->values[i]);
    }

    Tuple new_tuple(values, &schema);
    TableHeap table_heap(ctx_->bpm, info->first_page_id);
    RID rid{};
    if (!table_heap.insert_tuple(new_tuple, &rid)) {
        throw ExecutionError("failed to insert row into table '" + plan_->table_name +
                              "' (out of buffer pool space, or row too large for one page)");
    }

    // WHY locked here (right after insert_tuple succeeds): the row did not
    // exist before this call, so there is nothing to lock beforehand - this
    // claims the brand-new rid exclusively so no other transaction can read
    // or write it before this transaction commits.
    if (ctx_->txn != nullptr) {
        ctx_->lock_manager->lock_exclusive(ctx_->txn, rid);

        LogRecord record;
        record.txn_id = ctx_->txn->get_txn_id();
        record.type = LogRecordType::Insert;
        record.rid = rid;
        record.table_name = plan_->table_name;
        record.new_tuple = new_tuple;
        ctx_->log_manager->append_log(record);

        ctx_->txn->add_write_record(WriteRecord{rid, LogRecordType::Insert, Tuple{}, plan_->table_name});
    }

    // Maintain every index defined on this table: for each one, resolve its
    // indexed column to a position in `values` and insert the new key/RID
    // pair so future index scans see this row.
    for (IndexInfo* idx : ctx_->catalog->get_table_indexes(plan_->table_name)) {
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
            int64_t key = value_to_index_key(values[col_idx]);
            idx->index->insert(key, rid);
        }
    }

    // DML leaf executors never produce result rows for the caller.
    return false;
}

const Schema& InsertExecutor::output_schema() const {
    return empty_schema_;
}

}  // namespace minidb
