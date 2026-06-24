#include "executor/group_aggregate_executor.hpp"

#include <utility>
#include <vector>

#include "executor/execution_error.hpp"
#include "executor/expr_evaluator.hpp"

namespace minidb {

namespace {

/**
 * @brief One group's running state during GroupAggregateExecutor::init()'s
 *        accumulation loop.
 *
 * Kept as a single local struct (rather than several parallel vectors) so
 * a group's key, representative row, and per-aggregate accumulators all
 * travel together as groups are looked up/created/fed.
 */
struct Group {
    /** @brief This group's group_by_columns values, in plan_->group_by_columns order. */
    std::vector<Value> key;

    /**
     * @brief The first child row encountered for this group.
     *
     * Used to read out every is_aggregate == false GroupSelectItem's value
     * - well-defined because every row in the group agrees on that value
     * by construction (see GroupAggregatePlanNode's docs).
     */
    Tuple representative_row;

    /**
     * @brief One AggregateAccumulator per is_aggregate == true
     *        GroupSelectItem, in plan_->select_items order (entries for a
     *        plain-column item are simply never created - this vector's
     *        size matches the COUNT of aggregate items, not select_items
     *        as a whole).
     *
     * unique_ptr per slot since AggregateAccumulator has no default
     * constructor (it always binds to a specific AggregateSpec/output
     * type at construction time), so a plain vector<AggregateAccumulator>
     * cannot be resized/default-inserted into.
     */
    std::vector<std::unique_ptr<AggregateAccumulator>> accumulators;
};

}  // namespace

GroupAggregateExecutor::GroupAggregateExecutor(ExecutorContext* ctx, const GroupAggregatePlanNode* plan,
                                                std::unique_ptr<Executor> child)
    : ctx_(ctx), plan_(plan), child_(std::move(child)) {}

void GroupAggregateExecutor::init() {
    child_->init();
    result_rows_.clear();

    const Schema& child_schema = child_->output_schema();

    // Resolve each group_by_columns name to a child-schema index ONCE,
    // before the scan loop, mirroring SortExecutor::init()'s own
    // resolve-once-then-loop pattern for ORDER BY keys.
    std::vector<uint32_t> group_col_indices;
    group_col_indices.reserve(plan_->group_by_columns.size());
    for (const std::string& col_name : plan_->group_by_columns) {
        uint32_t idx = 0;
        bool found = false;
        for (uint32_t i = 0; i < child_schema.get_column_count(); ++i) {
            if (child_schema.get_column(i).name == col_name) {
                idx = i;
                found = true;
                break;
            }
        }
        if (!found) {
            throw ExecutionError("GROUP BY column '" + col_name + "' not found");
        }
        group_col_indices.push_back(idx);
    }

    // groups_ is an ordered list (not a hash map) because Value has no hash
    // function in this engine - the same linear-scan-for-lookup tradeoff
    // AggregateAccumulator's own DISTINCT dedup already accepts. Groups
    // are emitted in encounter order: the order their first row was seen,
    // not sorted by key.
    std::vector<Group> groups;

    Tuple row;
    while (child_->next(&row)) {
        // Compute this row's group key by reading group_col_indices' values
        // out of it.
        std::vector<Value> key;
        key.reserve(group_col_indices.size());
        for (uint32_t idx : group_col_indices) {
            key.push_back(row.get_value(&child_schema, idx));
        }

        // Linear-scan existing groups for a matching key - same length by
        // construction (every key is built from the same group_col_indices
        // list), so component-wise compare_values() == 0 is sufficient.
        Group* match = nullptr;
        for (Group& g : groups) {
            bool all_equal = true;
            for (size_t i = 0; i < key.size(); ++i) {
                if (compare_values(key[i], g.key[i]) != 0) {
                    all_equal = false;
                    break;
                }
            }
            if (all_equal) {
                match = &g;
                break;
            }
        }

        if (match == nullptr) {
            // First row seen for this key: create a new group, in
            // encounter order, with one fresh AggregateAccumulator per
            // is_aggregate == true select_items entry.
            groups.emplace_back();
            Group& new_group = groups.back();
            new_group.key = key;
            new_group.representative_row = row;

            new_group.accumulators.reserve(plan_->select_items.size());
            for (size_t i = 0; i < plan_->select_items.size(); ++i) {
                const GroupSelectItem& item = plan_->select_items[i];
                if (item.is_aggregate) {
                    const TypeId output_type = plan_->output_schema.get_column(static_cast<uint32_t>(i)).type;
                    new_group.accumulators.push_back(
                        std::make_unique<AggregateAccumulator>(&item.aggregate, output_type));
                }
            }

            match = &new_group;
        }

        // Feed this row into every accumulator of the matching (or
        // just-created) group - the group's first row must also be
        // accumulated, not skipped, so this runs unconditionally for both
        // the "found" and "newly created" cases above.
        for (auto& acc : match->accumulators) {
            acc->consume(row, child_schema);
        }
    }

    // Build one result Tuple per group, in encounter order.
    result_rows_.reserve(groups.size());
    for (Group& g : groups) {
        std::vector<Value> values;
        values.reserve(plan_->select_items.size());

        // accumulator_idx walks g.accumulators in lockstep with the
        // is_aggregate == true entries of plan_->select_items, since
        // g.accumulators only has slots for aggregate items.
        size_t accumulator_idx = 0;
        for (const GroupSelectItem& item : plan_->select_items) {
            if (item.is_aggregate) {
                values.push_back(g.accumulators[accumulator_idx]->finalize());
                ++accumulator_idx;
            } else {
                // Well-defined per GroupAggregatePlanNode's docs: every row
                // in this group agrees on column_name's value, since
                // Planner::plan_select_group_by() only ever allows a plain
                // column item whose name is itself a grouping key.
                uint32_t idx = 0;
                bool found = false;
                for (uint32_t i = 0; i < child_schema.get_column_count(); ++i) {
                    if (child_schema.get_column(i).name == item.column_name) {
                        idx = i;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    throw ExecutionError("column '" + item.column_name + "' not found");
                }
                values.push_back(g.representative_row.get_value(&child_schema, idx));
            }
        }

        result_rows_.emplace_back(values, &plan_->output_schema);
    }

    cursor_ = 0;
}

bool GroupAggregateExecutor::next(Tuple* tuple) {
    if (cursor_ >= result_rows_.size()) {
        return false;
    }
    *tuple = result_rows_[cursor_++];
    return true;
}

const Schema& GroupAggregateExecutor::output_schema() const {
    return plan_->output_schema;
}

}  // namespace minidb
