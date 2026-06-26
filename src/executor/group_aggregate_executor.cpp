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

    /**
     * @brief One AggregateAccumulator per plan_->having_aggregates entry,
     *        fed only this group's rows - mirrors `accumulators` above but
     *        for the HAVING clause's own aggregate references, which are
     *        independent of (and not deduplicated against) this group's
     *        regular select_items accumulators (see GroupAggregatePlanNode's
     *        "HAVING" docs). Empty iff plan_->having_predicate is nullptr.
     */
    std::vector<std::unique_ptr<AggregateAccumulator>> having_accumulators;
};

/**
 * @brief Derives the output TypeId for one having_aggregates entry, since -
 *        unlike a regular AggregateSpec in plan_->select_items - it has no
 *        corresponding column in plan_->output_schema to read the type back
 *        from.
 *
 * Duplicated from the equivalent free function in aggregate_executor.cpp
 * (rather than shared) because both live in anonymous namespaces in
 * separate translation units, and aggregate_executor.hpp/
 * group_aggregate_executor.hpp are both frozen with no reserved slot for a
 * new shared declaration - mirrors the project's existing precedent for this
 * exact situation (see check_column_exists_or_throw's WHY comment in
 * planner.cpp, which duplicates Planner::check_column_exists() for the same
 * "free function can't call a private member elsewhere" reason).
 *
 * Replicates EXACTLY the same per-function rule Planner's build_aggregate_spec()
 * (planner.cpp) used when it first decided this type for the regular
 * aggregates: Count always produces BIGINT; Sum produces BIGINT if its
 * argument is a bare ColumnRefExpr resolving to an INTEGER/BIGINT column,
 * DOUBLE otherwise; Avg always produces DOUBLE; Min/Max preserve the
 * argument's own resolved column type (DOUBLE as a harmless fallback if the
 * argument is not a bare ColumnRefExpr).
 *
 * @param spec The having-clause aggregate spec to derive an output type for.
 * @param child_schema The schema of the rows fed into this spec's
 *        accumulator, for resolving spec.argument's column type if it is a
 *        bare ColumnRefExpr.
 *
 * @return The TypeId this spec's AggregateAccumulator must finalize() to.
 */
TypeId resolve_having_output_type(const AggregateSpec& spec, const Schema& child_schema) {
    const Column* resolved_column = nullptr;
    if (!spec.is_count_star && spec.argument->kind() == ExprKind::ColumnRef) {
        const auto& col_ref = static_cast<const ColumnRefExpr&>(*spec.argument);
        for (uint32_t i = 0; i < child_schema.get_column_count(); ++i) {
            if (child_schema.get_column(i).name == col_ref.column_name) {
                resolved_column = &child_schema.get_column(i);
                break;
            }
        }
    }

    switch (spec.func) {
        case AggregateFunc::Count:
            return TypeId::BIGINT;
        case AggregateFunc::Sum: {
            const bool is_integral = resolved_column != nullptr &&
                                      (resolved_column->type == TypeId::INTEGER ||
                                       resolved_column->type == TypeId::BIGINT);
            return is_integral ? TypeId::BIGINT : TypeId::DOUBLE;
        }
        case AggregateFunc::Avg:
            return TypeId::DOUBLE;
        case AggregateFunc::Min:
        case AggregateFunc::Max:
            return resolved_column != nullptr ? resolved_column->type : TypeId::DOUBLE;
    }
    // Unreachable as long as AggregateFunc's enumerator list (ast.hpp) stays
    // in sync with the cases above; kept to silence -Wreturn-type.
    throw ExecutionError("internal error: unknown AggregateFunc in resolve_having_output_type");
}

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

            // HAVING's own accumulators for this group, one per
            // plan_->having_aggregates entry - built alongside the regular
            // ones above so both sets are fed from the same per-row loop
            // below, without a second pass over the child. Each one's
            // output type has no output_schema column to read back, so it
            // is re-derived via resolve_having_output_type().
            new_group.having_accumulators.reserve(plan_->having_aggregates.size());
            for (const AggregateSpec& having_spec : plan_->having_aggregates) {
                const TypeId output_type = resolve_having_output_type(having_spec, child_schema);
                new_group.having_accumulators.push_back(
                    std::make_unique<AggregateAccumulator>(&having_spec, output_type));
            }

            match = &new_group;
        }

        // Feed this row into every accumulator of the matching (or
        // just-created) group - the group's first row must also be
        // accumulated, not skipped, so this runs unconditionally for both
        // the "found" and "newly created" cases above. HAVING's
        // accumulators are fed in the SAME loop, from the same rows, right
        // alongside the regular select_items accumulators.
        for (auto& acc : match->accumulators) {
            acc->consume(row, child_schema);
        }
        for (auto& acc : match->having_accumulators) {
            acc->consume(row, child_schema);
        }
    }

    // Build one result Tuple per group, in encounter order - skipping (not
    // appending) any group whose having_predicate evaluates to false.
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

        Tuple result_row(values, &plan_->output_schema);

        // HAVING: finalize this group's having_accumulators, pair each with
        // the matching AggregateExpr node pointer, and evaluate
        // plan_->having_predicate against the group's REPRESENTATIVE row
        // (not the projected result_row) - per GroupAggregatePlanNode's
        // docs, a plain ColumnRefExpr inside HAVING is NOT required to be a
        // grouping key, so it must be resolved against the full original
        // row (still available via g.representative_row/child_schema),
        // exactly like a WHERE clause would, rather than the narrower,
        // already-projected output_schema. A false result means this group
        // contributes NO row to result_rows_ at all - it is simply skipped,
        // not appended.
        if (plan_->having_predicate != nullptr) {
            std::vector<std::pair<const AggregateExpr*, Value>> aggregate_values;
            aggregate_values.reserve(g.having_accumulators.size());
            for (size_t i = 0; i < g.having_accumulators.size(); ++i) {
                aggregate_values.emplace_back(plan_->having_aggregate_nodes[i], g.having_accumulators[i]->finalize());
            }

            ExprEvaluator having_eval(&g.representative_row, &child_schema, &aggregate_values);
            Value having_result = having_eval.evaluate(*plan_->having_predicate);
            // is_true() treats both FALSE and UNKNOWN (a NULL boolean) as
            // "exclude" uniformly - see its docs in expr_evaluator.hpp.
            if (!is_true(having_result)) {
                continue;
            }
        }

        result_rows_.push_back(std::move(result_row));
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
