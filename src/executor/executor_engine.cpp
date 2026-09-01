#include "executor/executor_engine.hpp"

#include <cstdint>
#include <exception>
#include <unordered_map>

#include "common/logger.hpp"
#include "concurrency/transaction.hpp"
#include "executor/aggregate_executor.hpp"
#include "executor/create_index_executor.hpp"
#include "executor/create_table_executor.hpp"
#include "executor/delete_executor.hpp"
#include "executor/drop_index_executor.hpp"
#include "executor/drop_table_executor.hpp"
#include "executor/execution_error.hpp"
#include "executor/filter_executor.hpp"
#include "executor/group_aggregate_executor.hpp"
#include "executor/index_scan_executor.hpp"
#include "executor/insert_executor.hpp"
#include "executor/join_executor.hpp"
#include "executor/limit_executor.hpp"
#include "executor/projection_executor.hpp"
#include "executor/seq_scan_executor.hpp"
#include "executor/sort_executor.hpp"
#include "executor/update_executor.hpp"
#include "parser/parser.hpp"
#include "parser/tokenizer.hpp"
#include "planner/optimizer.hpp"
#include "planner/planner.hpp"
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
 * helper in insert_executor.cpp/update_executor.cpp/delete_executor.cpp
 * (this project's established convention is to keep this small helper local
 * to each translation unit that needs it, rather than sharing it via a
 * header).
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

ExecutorEngine::ExecutorEngine(Catalog* catalog, BufferPoolManager* bpm, TransactionManager* txn_manager)
    : ctx_{catalog, bpm}, txn_manager_(txn_manager) {}

std::unique_ptr<Executor> ExecutorEngine::create_executor(const PlanNode* plan) {
    switch (plan->type()) {
        case PlanNodeType::SeqScan:
            return std::make_unique<SeqScanExecutor>(&ctx_, static_cast<const SeqScanPlanNode*>(plan));
        case PlanNodeType::IndexScan:
            return std::make_unique<IndexScanExecutor>(&ctx_, static_cast<const IndexScanPlanNode*>(plan));
        case PlanNodeType::Join:
            // Recurse into both children first - children[0] is the
            // left/outer side, children[1] is the right/inner side (see
            // JoinPlanNode's docs) - so JoinExecutor can take ownership of
            // both already-built child executors.
            return std::make_unique<JoinExecutor>(&ctx_, static_cast<const JoinPlanNode*>(plan),
                                                    create_executor(plan->children[0].get()),
                                                    create_executor(plan->children[1].get()));
        case PlanNodeType::Filter:
            // Recurse into the single child first so the FilterExecutor can
            // take ownership of an already-built child executor.
            return std::make_unique<FilterExecutor>(&ctx_, static_cast<const FilterPlanNode*>(plan),
                                                      create_executor(plan->children[0].get()));
        case PlanNodeType::Aggregate:
            return std::make_unique<AggregateExecutor>(&ctx_, static_cast<const AggregatePlanNode*>(plan),
                                                          create_executor(plan->children[0].get()));
        case PlanNodeType::GroupAggregate:
            return std::make_unique<GroupAggregateExecutor>(&ctx_, static_cast<const GroupAggregatePlanNode*>(plan),
                                                              create_executor(plan->children[0].get()));
        case PlanNodeType::Projection:
            return std::make_unique<ProjectionExecutor>(&ctx_, static_cast<const ProjectionPlanNode*>(plan),
                                                          create_executor(plan->children[0].get()));
        case PlanNodeType::Sort:
            return std::make_unique<SortExecutor>(&ctx_, static_cast<const SortPlanNode*>(plan),
                                                     create_executor(plan->children[0].get()));
        case PlanNodeType::Limit:
            return std::make_unique<LimitExecutor>(&ctx_, static_cast<const LimitPlanNode*>(plan),
                                                      create_executor(plan->children[0].get()));
        case PlanNodeType::Insert:
            return std::make_unique<InsertExecutor>(&ctx_, static_cast<const InsertPlanNode*>(plan));
        case PlanNodeType::Update:
            return std::make_unique<UpdateExecutor>(&ctx_, static_cast<const UpdatePlanNode*>(plan));
        case PlanNodeType::Delete:
            return std::make_unique<DeleteExecutor>(&ctx_, static_cast<const DeletePlanNode*>(plan));
        case PlanNodeType::CreateTable:
            return std::make_unique<CreateTableExecutor>(&ctx_, static_cast<const CreateTablePlanNode*>(plan));
        case PlanNodeType::CreateIndex:
            return std::make_unique<CreateIndexExecutor>(&ctx_, static_cast<const CreateIndexPlanNode*>(plan));
        case PlanNodeType::DropTable:
            return std::make_unique<DropTableExecutor>(&ctx_, static_cast<const DropTablePlanNode*>(plan));
        case PlanNodeType::DropIndex:
            return std::make_unique<DropIndexExecutor>(&ctx_, static_cast<const DropIndexPlanNode*>(plan));
    }
    // Unreachable if the switch above stays exhaustive against PlanNodeType;
    // kept as a defensive fallback rather than relying solely on compiler
    // warnings for an enum mismatch.
    throw ExecutionError("internal error: unknown PlanNodeType");
}

std::pair<std::vector<Tuple>, Schema> ExecutorEngine::run(const std::string& sql) {
    Tokenizer tokenizer;
    std::vector<Token> tokens = tokenizer.tokenize(sql);
    Parser parser;
    std::unique_ptr<Stmt> stmt = parser.parse(tokens);
    if (stmt == nullptr) {
        return {std::vector<Tuple>{}, Schema(std::vector<Column>{})};
    }

    // Transaction-control statements never reach the Planner - they do not
    // reference any table, so there is nothing to plan. Handled directly
    // and returned immediately.
    if (stmt->kind() == StmtKind::Begin) {
        return handle_begin();
    }
    if (stmt->kind() == StmtKind::Commit) {
        return handle_commit();
    }
    if (stmt->kind() == StmtKind::Rollback) {
        return handle_rollback();
    }
    if (stmt->kind() == StmtKind::Savepoint) {
        return handle_savepoint(static_cast<const SavepointStatement&>(*stmt).name);
    }
    if (stmt->kind() == StmtKind::ReleaseSavepoint) {
        return handle_release_savepoint(static_cast<const ReleaseSavepointStatement&>(*stmt).name);
    }
    if (stmt->kind() == StmtKind::RollbackToSavepoint) {
        return handle_rollback_to_savepoint(static_cast<const RollbackToSavepointStatement&>(*stmt).name);
    }

    Planner planner(ctx_.catalog);
    std::unique_ptr<PlanNode> plan = planner.plan(*stmt);
    Optimizer optimizer(ctx_.catalog);
    plan = optimizer.optimize(std::move(plan));
    Schema result_schema = plan->output_schema;

    // WHY the transaction wraps only executor construction/iteration (not
    // tokenizing/parsing/planning above): a malformed statement should
    // never even reach begin() - there is nothing to commit or abort for
    // a statement that was rejected before producing a plan.
    //
    // WHY the branch on active_txn_: if the caller previously ran BEGIN,
    // this statement must run against that SAME Transaction (locks/writes
    // accumulate across statements, released only by a later explicit
    // COMMIT/ROLLBACK) instead of getting a fresh implicit one - see this
    // class's docs for the full implicit-vs-explicit distinction. Only the
    // implicit-transaction path below begins/commits/aborts a Transaction
    // of its own; the explicit path neither begins nor ends one here.
    Transaction* txn = nullptr;
    bool is_implicit_txn = false;
    if (active_txn_ != nullptr) {
        txn = active_txn_;
        ctx_.txn = txn;
        ctx_.lock_manager = txn_manager_->get_lock_manager();
        ctx_.log_manager = txn_manager_->get_log_manager();
    } else if (txn_manager_ != nullptr) {
        txn = txn_manager_->begin();
        is_implicit_txn = true;
        ctx_.txn = txn;
        // WHY pulled from txn_manager_ rather than stored separately on
        // this class: guarantees every executor locks/logs through the
        // exact same LockManager/LogManager instance that
        // txn_manager_->commit()/abort() will later release locks through
        // and flush - there is no way for these to drift out of sync with
        // a second, independently-passed-in pointer.
        ctx_.lock_manager = txn_manager_->get_lock_manager();
        ctx_.log_manager = txn_manager_->get_log_manager();
    }

    std::vector<Tuple> results;
    try {
        std::unique_ptr<Executor> exec = create_executor(plan.get());
        exec->init();
        Tuple t;
        while (exec->next(&t)) {
            results.push_back(t);
        }
    } catch (...) {
        // WHY only the implicit transaction is undone+aborted here: a
        // statement that throws while an explicit transaction is open
        // leaves that transaction open, in a "failed" state - this project
        // does not track a separate failed sub-state, so the caller must
        // explicitly COMMIT or ROLLBACK it (ROLLBACK will undo every write
        // the transaction made so far, including this statement's).
        // Undoing/aborting active_txn_ here out from under the caller
        // would silently release its locks and contradict the "only an
        // explicit COMMIT/ROLLBACK closes it" contract documented on this
        // class.
        if (is_implicit_txn) {
            // WHY undo is wrapped in its own try/catch: undo_transaction_writes_from()
            // must never be allowed to prevent abort() from running below.
            // abort() is what releases txn's locks - if undo throws (e.g.
            // an unexpected secondary failure) and that exception were left
            // to propagate past this point uncaught, txn would never be
            // aborted, its locks would never be released, and any later
            // statement touching the same row would block forever. The
            // original statement's exception (caught by this catch(...))
            // is always the one rethrown - a secondary undo failure is
            // deliberately discarded rather than replacing it, since the
            // caller asked about the ORIGINAL failure, not a best-effort
            // cleanup step's own trouble.
            //
            // boundary_index is always 0 here: an implicit transaction
            // (one auto-begun for a single statement) never has any
            // savepoints, so the whole write set must be undone.
            //
            // The discarded secondary failure is logged at warn level so it
            // leaves a trace an operator can investigate; it is still never
            // rethrown and never replaces the original exception.
            try {
                undo_transaction_writes_from(txn, 0);
            } catch (const std::exception& e) {
                // Separate branch from catch(...) purely to capture e.what() -
                // control flow is identical: swallowed, abort() runs next.
                MINIDB_WARN(
                    "ExecutorEngine::execute: undo of implicit transaction's writes failed "
                    "(txn_id={}): {} - discarded, aborting transaction and rethrowing the "
                    "original statement error",
                    txn->get_txn_id(), e.what());
            } catch (...) {
                // Intentionally swallowed - see the WHY above. abort() must
                // still run unconditionally next.
                MINIDB_WARN(
                    "ExecutorEngine::execute: undo of implicit transaction's writes failed with "
                    "a non-std exception (txn_id={}) - discarded, aborting transaction and "
                    "rethrowing the original statement error",
                    txn->get_txn_id());
            }
            txn_manager_->abort(txn);
            ctx_.txn = nullptr;
            ctx_.lock_manager = nullptr;
            ctx_.log_manager = nullptr;
        }
        throw;
    }

    if (is_implicit_txn) {
        txn_manager_->commit(txn);
        ctx_.txn = nullptr;
        ctx_.lock_manager = nullptr;
        ctx_.log_manager = nullptr;
    }
    return {std::move(results), std::move(result_schema)};
}

std::pair<std::vector<Tuple>, Schema> ExecutorEngine::handle_begin() {
    if (txn_manager_ == nullptr) {
        throw ExecutionError("BEGIN requires a TransactionManager, but this ExecutorEngine has none");
    }
    if (active_txn_ != nullptr) {
        // A nested BEGIN does not start a second, independent Transaction -
        // it pushes an unnamed (implicit) savepoint onto the one already
        // open, so the next bare COMMIT/ROLLBACK closes just this nested
        // level instead of erroring - see this class's "Nested BEGIN and
        // savepoints" docs.
        active_txn_->push_savepoint("", /*is_implicit=*/true);
        return {std::vector<Tuple>{}, Schema(std::vector<Column>{})};
    }
    active_txn_ = txn_manager_->begin();
    return {std::vector<Tuple>{}, Schema(std::vector<Column>{})};
}

std::pair<std::vector<Tuple>, Schema> ExecutorEngine::handle_commit() {
    if (active_txn_ == nullptr) {
        throw ExecutionError("no transaction is in progress; nothing to COMMIT");
    }
    const std::vector<Savepoint>& savepoints = active_txn_->get_savepoints();
    if (!savepoints.empty() && savepoints.back().is_implicit) {
        // The most recently pushed savepoint is an implicit one (a nested
        // BEGIN) - this bare COMMIT only closes that nested level, popping
        // the savepoint marker. The real Transaction stays open; a named
        // savepoint underneath (if any) is untouched.
        active_txn_->erase_savepoints_from(savepoints.size() - 1);
        return {std::vector<Tuple>{}, Schema(std::vector<Column>{})};
    }
    txn_manager_->commit(active_txn_);
    active_txn_ = nullptr;
    return {std::vector<Tuple>{}, Schema(std::vector<Column>{})};
}

std::pair<std::vector<Tuple>, Schema> ExecutorEngine::handle_rollback() {
    if (active_txn_ == nullptr) {
        throw ExecutionError("no transaction is in progress; nothing to ROLLBACK");
    }
    const std::vector<Savepoint>& savepoints_before = active_txn_->get_savepoints();
    if (!savepoints_before.empty() && savepoints_before.back().is_implicit) {
        // Mirrors handle_commit()'s nested-vs-outermost decision rule: the
        // most recently pushed savepoint is implicit (a nested BEGIN), so
        // this bare ROLLBACK only undoes writes back to that savepoint and
        // pops it - active_txn_ stays open, no abort().
        const size_t boundary = savepoints_before.back().write_set_index;
        undo_transaction_writes_from(active_txn_, boundary);
        active_txn_->erase_savepoints_from(active_txn_->get_savepoints().size() - 1);
        return {std::vector<Tuple>{}, Schema(std::vector<Column>{})};
    }
    // Undo every write before aborting, while this transaction's exclusive
    // locks are still held - see this method's docs in executor_engine.hpp
    // for why the undo happens before abort().
    //
    // WHY abort() always runs, even if undo throws: abort() is what
    // releases active_txn_'s locks - skipping it here would leak those
    // locks forever (any later statement touching the same rows would
    // block indefinitely). Unlike run()'s catch block (which discards a
    // secondary undo failure to preserve the ORIGINAL statement's
    // exception), ROLLBACK has no "original" exception to protect - undo
    // failing IS the noteworthy event here, so it is rethrown after the
    // locks are safely released.
    try {
        undo_transaction_writes_from(active_txn_, 0);
    } catch (...) {
        txn_manager_->abort(active_txn_);
        active_txn_ = nullptr;
        throw;
    }
    txn_manager_->abort(active_txn_);
    active_txn_ = nullptr;
    return {std::vector<Tuple>{}, Schema(std::vector<Column>{})};
}

std::pair<std::vector<Tuple>, Schema> ExecutorEngine::handle_savepoint(const std::string& name) {
    if (active_txn_ == nullptr) {
        throw ExecutionError("SAVEPOINT requires an active transaction; use BEGIN first");
    }
    active_txn_->push_savepoint(name, /*is_implicit=*/false);
    return {std::vector<Tuple>{}, Schema(std::vector<Column>{})};
}

std::pair<std::vector<Tuple>, Schema> ExecutorEngine::handle_release_savepoint(const std::string& name) {
    if (active_txn_ == nullptr) {
        throw ExecutionError("RELEASE SAVEPOINT requires an active transaction; use BEGIN first");
    }
    const size_t found = active_txn_->find_savepoint(name);
    if (found == active_txn_->get_savepoints().size()) {
        throw ExecutionError("no savepoint named '" + name + "' exists in the current transaction");
    }
    // Discards the named savepoint AND everything pushed after it, without
    // undoing any data - the writes made since that savepoint remain part
    // of the enclosing transaction (see ReleaseSavepointStatement's docs).
    active_txn_->erase_savepoints_from(found);
    return {std::vector<Tuple>{}, Schema(std::vector<Column>{})};
}

std::pair<std::vector<Tuple>, Schema> ExecutorEngine::handle_rollback_to_savepoint(const std::string& name) {
    if (active_txn_ == nullptr) {
        throw ExecutionError("ROLLBACK TO SAVEPOINT requires an active transaction; use BEGIN first");
    }
    const size_t found = active_txn_->find_savepoint(name);
    if (found == active_txn_->get_savepoints().size()) {
        throw ExecutionError("no savepoint named '" + name + "' exists in the current transaction");
    }
    // Read the boundary BEFORE erasing anything - erase_savepoints_from()
    // below removes the Savepoint entries (including any pushed after
    // `found`), so the write_set_index must be captured first.
    const size_t boundary = active_txn_->get_savepoints()[found].write_set_index;
    undo_transaction_writes_from(active_txn_, boundary);
    // Discard every savepoint pushed AFTER the named one (index found + 1
    // onward), but keep the named one itself so it can be rolled back to
    // again later.
    active_txn_->erase_savepoints_from(found + 1);
    return {std::vector<Tuple>{}, Schema(std::vector<Column>{})};
}

void ExecutorEngine::undo_transaction_writes_from(Transaction* txn, size_t boundary_index) {
    // Undo write_set()[boundary_index..end) in REVERSE order (the most
    // recent write must be undone first, in case an earlier write touched
    // the same row), then truncate the write set so a later undo never
    // replays these same records again.
    //
    // WHY rid_remap: this storage engine never reuses a deleted slot's
    // index (TablePage::insert_tuple always appends a new slot), so
    // undoing a Delete by re-inserting old_tuple gets a NEW RID, different
    // from the row's RID at delete time. If an EARLIER (chronologically) -
    // i.e. processed LATER in this reverse loop - WriteRecord for the same
    // logical row still carries that now-stale RID (e.g. an UPDATE
    // followed by a DELETE on the same row within one transaction),
    // undoing it against the original RID would silently no-op (the slot
    // is gone) rather than restore the row. rid_remap tracks "this
    // original RID's row now lives at this RID instead" so every
    // subsequent undo step in the loop redirects to the row's current
    // physical location. Starting rid_remap empty on every call is still
    // correct when boundary_index > 0: a savepoint-bounded undo only ever
    // walks records AT OR AFTER boundary_index, so it never needs to "see"
    // (or remap) a WriteRecord from before the boundary - those rows are
    // untouched by this undo pass.
    std::unordered_map<RID, RID> rid_remap;
    const std::vector<WriteRecord>& write_set = txn->get_write_set();
    for (size_t i = write_set.size(); i > boundary_index; --i) {
        undo_write_record(write_set[i - 1], rid_remap);
    }
    txn->truncate_write_set(boundary_index);
}

void ExecutorEngine::undo_write_record(const WriteRecord& record, std::unordered_map<RID, RID>& rid_remap) {
    TableInfo* info = ctx_.catalog->get_table(record.table_name);
    if (info == nullptr) {
        // The table was dropped after this write was made (e.g. by a later
        // statement in the same explicit transaction). There is nothing
        // left to undo the row mutation against - silently skip, matching
        // this project's general "the end state is what matters" tolerance
        // for already-gone targets (see Catalog::drop_table's docs for the
        // same philosophy applied to a missing table).
        return;
    }
    const Schema& schema = info->schema;
    std::vector<IndexInfo*> indexes = ctx_.catalog->get_table_indexes(record.table_name);
    TableHeap table_heap(ctx_.bpm, info->first_page_id);

    // WHY look up via rid_remap: record.rid is this row's physical
    // location AT THE TIME this write was originally made. If a LATER
    // (chronologically) write on the same logical row has already been
    // undone earlier in this reverse-order loop and that undo relocated
    // the row (only a Delete-undo's re-insert does this - see below), the
    // row's CURRENT location is whatever rid_remap maps record.rid to, not
    // record.rid itself.
    RID effective_rid = record.rid;
    if (auto found = rid_remap.find(record.rid); found != rid_remap.end()) {
        effective_rid = found->second;
    }

    switch (record.type) {
        case LogRecordType::Insert: {
            // Undoing an INSERT means deleting the row it created. Read the
            // row's current values FIRST (before mark_delete()) so each
            // index's key for this row can still be computed from
            // still-readable data, mirroring DeleteExecutor::next()'s own
            // ordering.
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
                    // original INSERT's own index-maintenance loop already
                    // threw partway through (e.g. an index exists on a
                    // VARCHAR column, which value_to_index_key() rejects -
                    // Phase 1's B+Tree only supports INTEGER/BIGINT keys),
                    // that index never received an entry for this row in
                    // the first place. Undo must not call
                    // value_to_index_key() on it either - doing so would
                    // throw a SECOND time, this time from inside undo
                    // itself, which would abort undo_transaction_writes_from()
                    // partway through and skip the abort()/lock-release
                    // step that must always run (see run()'s catch block).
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
            RID new_rid{};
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
                    // See the matching comment in the Insert case above for
                    // why the type check is required here too.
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
            // Undoing an UPDATE means overwriting the row with old_tuple at
            // its current rid (Update never relocates a row - see
            // UpdateExecutor::next()'s own in-place-update note - but a
            // LATER Delete-undo on this same row, processed earlier in
            // this reverse loop, may have already moved it to a new RID,
            // hence effective_rid rather than record.rid). Read the row's
            // current (post-update, pre-undo) values FIRST so the index
            // refresh below can compute both the key to remove (from the
            // current value, about to be overwritten) and the key to
            // insert (from old_tuple, the value being restored) - mirroring
            // UpdateExecutor::next()'s own index-refresh loop.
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
                    // See the matching comment in the Insert case above for
                    // why the type check is required here too.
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
            // WriteRecord::type is documented as never being Begin/Commit/
            // Abort/Checkpoint (see transaction.hpp) - kept as a defensive
            // fallback rather than relying solely on compiler warnings for
            // an enum mismatch, matching create_executor()'s own
            // unreachable fallback.
            throw ExecutionError("internal error: unexpected LogRecordType in write set");
    }
}

std::vector<Tuple> ExecutorEngine::execute(const std::string& sql) {
    return run(sql).first;
}

std::pair<std::vector<Tuple>, Schema> ExecutorEngine::execute_with_schema(const std::string& sql) {
    return run(sql);
}

}  // namespace minidb
