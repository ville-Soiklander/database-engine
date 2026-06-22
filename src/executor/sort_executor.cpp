#include "executor/sort_executor.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

#include "executor/execution_error.hpp"
#include "executor/expr_evaluator.hpp"

namespace minidb {

SortExecutor::SortExecutor(ExecutorContext* ctx, const SortPlanNode* plan, std::unique_ptr<Executor> child)
    : ctx_(ctx), plan_(plan), child_(std::move(child)) {}

void SortExecutor::init() {
    child_->init();
    sorted_rows_.clear();

    Tuple t;
    while (child_->next(&t)) {
        sorted_rows_.push_back(t);
    }

    const Schema& schema = child_->output_schema();

    // Resolve each OrderByClause's column name to an index ONCE, before
    // sorting, rather than re-doing the linear scan inside the comparator
    // on every pairwise compare (which would be O(n log n) scans instead
    // of one).
    std::vector<uint32_t> key_indices;
    key_indices.reserve(plan_->order_by.size());
    for (const OrderByClause& key : plan_->order_by) {
        uint32_t idx = 0;
        bool found = false;
        for (uint32_t i = 0; i < schema.get_column_count(); ++i) {
            if (schema.get_column(i).name == key.column) {
                idx = i;
                found = true;
                break;
            }
        }
        if (!found) {
            throw ExecutionError("ORDER BY column '" + key.column + "' not found");
        }
        key_indices.push_back(idx);
    }

    // Stable sort so ties on earlier ORDER BY keys are broken by later
    // keys (or left in original relative order if all keys tie) rather
    // than being reordered arbitrarily.
    std::stable_sort(sorted_rows_.begin(), sorted_rows_.end(),
                      [&](const Tuple& a, const Tuple& b) {
                          for (std::size_t k = 0; k < key_indices.size(); ++k) {
                              Value va = a.get_value(&schema, key_indices[k]);
                              Value vb = b.get_value(&schema, key_indices[k]);
                              int cmp = compare_values(va, vb);
                              if (cmp != 0) {
                                  return plan_->order_by[k].ascending ? (cmp < 0) : (cmp > 0);
                              }
                          }
                          return false;  // fully equal on all keys
                      });

    cursor_ = 0;
}

bool SortExecutor::next(Tuple* tuple) {
    if (cursor_ >= sorted_rows_.size()) {
        return false;
    }
    *tuple = sorted_rows_[cursor_++];
    return true;
}

const Schema& SortExecutor::output_schema() const {
    return plan_->output_schema;
}

}  // namespace minidb
