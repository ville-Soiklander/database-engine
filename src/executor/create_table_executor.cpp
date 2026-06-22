#include "executor/create_table_executor.hpp"

#include "executor/execution_error.hpp"

namespace minidb {

CreateTableExecutor::CreateTableExecutor(ExecutorContext* ctx, const CreateTablePlanNode* plan)
    : ctx_(ctx), plan_(plan) {}

void CreateTableExecutor::init() {
    done_ = false;
}

bool CreateTableExecutor::next(Tuple* /*tuple*/) {
    if (done_) {
        return false;
    }
    done_ = true;

    // Translate each parser-level ColumnDef into a Catalog Column, picking
    // the VARCHAR-length constructor only for VARCHAR columns (the fixed-size
    // constructor rejects TypeId::VARCHAR, see catalog.hpp).
    std::vector<Column> columns;
    columns.reserve(plan_->columns.size());
    for (const ColumnDef& def : plan_->columns) {
        if (def.type == TypeId::VARCHAR) {
            columns.emplace_back(def.name, def.length, def.nullable, def.primary_key);
        } else {
            columns.emplace_back(def.name, def.type, def.nullable, def.primary_key);
        }
    }
    Schema schema(std::move(columns));
    if (ctx_->catalog->create_table(plan_->table_name, schema) == nullptr) {
        throw ExecutionError("failed to create table '" + plan_->table_name +
                              "' (name already exists, is empty, or the buffer pool is full)");
    }
    return false;
}

const Schema& CreateTableExecutor::output_schema() const {
    return empty_schema_;
}

}  // namespace minidb
