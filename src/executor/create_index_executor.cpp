#include "executor/create_index_executor.hpp"

#include "executor/execution_error.hpp"
#include "storage/table_heap.hpp"

namespace minidb {

CreateIndexExecutor::CreateIndexExecutor(ExecutorContext* ctx, const CreateIndexPlanNode* plan)
    : ctx_(ctx), plan_(plan) {}

void CreateIndexExecutor::init() {
    done_ = false;
}

bool CreateIndexExecutor::next(Tuple* /*tuple*/) {
    if (done_) {
        return false;
    }
    done_ = true;

    IndexInfo* idx = ctx_->catalog->create_index(plan_->index_name, plan_->table_name, plan_->column_name);
    if (idx == nullptr) {
        throw ExecutionError("failed to create index '" + plan_->index_name + "' on '" + plan_->table_name +
                              "(" + plan_->column_name + ")'");
    }

    // Backfill: index every row that already exists in the table, so that
    // CREATE INDEX on a non-empty table is immediately useful rather than
    // only covering rows inserted after this point.
    TableInfo* info = ctx_->catalog->get_table(plan_->table_name);
    const Schema& schema = info->schema;
    uint32_t col_idx = 0;
    bool found = false;
    for (uint32_t c = 0; c < schema.get_column_count(); ++c) {
        if (schema.get_column(c).name == plan_->column_name) {
            col_idx = c;
            found = true;
            break;
        }
    }
    if (found) {
        TableHeap table_heap(ctx_->bpm, info->first_page_id);
        for (auto it = table_heap.begin(); !it.is_end(); ++it) {
            const Tuple& row = *it;
            Value key_value = row.get_value(&schema, col_idx);
            int64_t key = 0;
            switch (key_value.get_type_id()) {
                case TypeId::INTEGER:
                    key = static_cast<int64_t>(key_value.get_integer());
                    break;
                case TypeId::BIGINT:
                    key = key_value.get_bigint();
                    break;
                default:
                    continue;  // non-integer column: skip backfilling this row rather than throw mid-scan
            }
            idx->index->insert(key, it.get_rid());
        }
    }

    // Re-persist the catalog now that the backfill above may have grown the
    // tree from its initial empty state (root_page_id == INVALID_PAGE_ID, as
    // captured by create_index()'s own persist_catalog() call) to a tree with
    // an actual root page. Without this, the on-disk catalog would keep
    // pointing at an empty tree forever, even though the in-memory tree is
    // fully populated - a later restart would reload the index as
    // permanently empty. Called unconditionally (even if `found` was false or
    // the table was empty, in which case this is a cheap no-op rewrite) so
    // this call site can never silently regress if the backfill logic above
    // changes in the future.
    ctx_->catalog->persist_metadata();

    return false;
}

const Schema& CreateIndexExecutor::output_schema() const {
    return empty_schema_;
}

}  // namespace minidb
