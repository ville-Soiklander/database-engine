#pragma once
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "buffer/buffer_pool_manager.hpp"
#include "catalog/catalog.hpp"
#include "concurrency/transaction_manager.hpp"
#include "executor/executor.hpp"
#include "planner/plan_node.hpp"

namespace minidb {

/**
 * @brief Factory + convenience entry point tying the whole SQL pipeline together.
 *
 * ExecutorEngine is the single class application code (the REPL/CLI,
 * Module 11) needs to interact with: give it a SQL string, get back the
 * resulting rows. Internally it chains every module built so far:
 * Tokenizer (6) -> Parser (7) -> Planner + Optimizer (8) -> Executor (9),
 * optionally wrapped in a Transaction Manager (10) -driven transaction.
 *
 * ## Implicit vs. explicit transactions
 *
 * This SQL grammar has no separate "autocommit" setting - whether a
 * statement runs inside an implicit, single-statement transaction or an
 * explicit, user-controlled, multi-statement one is determined purely by
 * whether a BEGIN is currently open on this ExecutorEngine instance:
 *
 *  - **No explicit transaction open** (the default, and the only mode
 *    possible when this engine was constructed without a
 *    TransactionManager): every execute()/execute_with_schema() call wraps
 *    its single statement in its own begin()/commit() (or begin()/abort()
 *    on exception) - exactly the behavior introduced in the previous round.
 *  - **An explicit transaction is open** (the caller previously ran BEGIN,
 *    and has not yet run COMMIT or ROLLBACK): every following statement -
 *    other than another BEGIN, which is an error - runs against that SAME
 *    Transaction instead of getting one of its own. Locks accumulate across
 *    statements and are only released when the caller runs COMMIT
 *    (durably) or ROLLBACK (after undoing every write the transaction
 *    made - see run()'s implementation notes on why that undo logic lives
 *    here rather than in TransactionManager::abort()).
 *
 * BEGIN/COMMIT/ROLLBACK (see ast.hpp's BeginStatement/CommitStatement/
 * RollbackStatement) are recognized by run() immediately after parsing and
 * handled directly - they never reach the Planner/Optimizer/Executor
 * pipeline, since a transaction-control statement does not reference any
 * table and so has nothing to plan.
 *
 * WHY no nested/concurrent explicit transactions: a second BEGIN while one
 * is already open is rejected with ExecutionError rather than silently
 * starting a second, independent Transaction - this project's Transaction
 * model has no notion of savepoints or nested transactions, and silently
 * discarding the first transaction's identity would be far more confusing
 * than an explicit error.
 */
class ExecutorEngine {
public:
    /**
     * @brief Constructs an ExecutorEngine bound to a Catalog and BufferPoolManager.
     *
     * @param catalog     Used to resolve table/index names. Not owned.
     * @param bpm         Used to read/write table pages. Not owned.
     * @param txn_manager Optional. If non-null, statements run inside a
     *        Transaction (implicit, one per statement, or explicit, opened
     *        by BEGIN and spanning multiple statements - see this class's
     *        docs), giving every executor in the tree access to a live
     *        Transaction via ExecutorContext::txn so it can take row locks
     *        and append WAL records. If null (the default), statements run
     *        exactly as they did before integration: no locking, no
     *        logging, and BEGIN/COMMIT/ROLLBACK all throw ExecutionError
     *        (there is no TransactionManager to start a Transaction with) -
     *        this is what every pre-existing test in this project that
     *        predates explicit transactions still does. Not owned.
     */
    explicit ExecutorEngine(Catalog* catalog, BufferPoolManager* bpm, TransactionManager* txn_manager = nullptr);

    /**
     * @brief Recursively builds an Executor tree matching @p plan.
     *
     * Dispatches on `plan->type()`, `static_cast`s to the concrete
     * PlanNode subtype, recursively builds an Executor for each of
     * `plan->children` first (for the row-producing non-leaf node types:
     * Filter, Projection, Sort, Limit), then constructs the matching
     * concrete Executor.
     *
     * @param plan The plan node to build an executor for. Must not be
     *        nullptr.
     *
     * @return A heap-allocated Executor matching @p plan's node type.
     */
    std::unique_ptr<Executor> create_executor(const PlanNode* plan);

    /**
     * @brief Runs a SQL string end-to-end and returns its result rows.
     *
     * Tokenizes and parses @p sql first. If the parsed statement is BEGIN/
     * COMMIT/ROLLBACK, handles it directly (see this class's docs) without
     * touching the Planner/Optimizer/Executor pipeline. Otherwise plans,
     * optimizes, and executes it, then collects every row produced by
     * `next()` into a vector. For statements that produce no rows (DML/
     * DDL), returns an empty vector after the statement's side effect has
     * already taken place. If this engine was constructed with a
     * TransactionManager, the statement runs inside either a fresh
     * implicit transaction or the currently-open explicit one - see this
     * class's docs.
     *
     * @param sql A single SQL statement (a trailing ';' is optional, per
     *        Parser's contract).
     *
     * @return The result rows, in the order produced by the executor
     *         tree. Empty for DML/DDL/BEGIN/COMMIT/ROLLBACK statements or
     *         a SELECT with no matching rows.
     *
     * @throws ParseError, PlanError, or ExecutionError, matching whichever
     *         stage of the pipeline first detects a problem with @p sql.
     *         BEGIN with one already open, or COMMIT/ROLLBACK with none
     *         open, both throw ExecutionError.
     */
    std::vector<Tuple> execute(const std::string& sql);

    /**
     * @brief Same as execute(), but also returns the result rows' Schema.
     *
     * Added for the REPL/CLI (Module 11), which needs column names to
     * print a result table header - information execute() alone doesn't
     * expose. Returns an empty Schema alongside an empty row vector for
     * DML/DDL/BEGIN/COMMIT/ROLLBACK statements, matching the corresponding
     * PlanNode's own empty output_schema where one exists (see
     * plan_node.hpp).
     *
     * @param sql A single SQL statement, same contract as execute().
     *
     * @return A pair of (result rows, their Schema).
     *
     * @throws ParseError, PlanError, or ExecutionError, same as execute().
     */
    std::pair<std::vector<Tuple>, Schema> execute_with_schema(const std::string& sql);

private:
    /**
     * @brief Shared implementation behind execute() and execute_with_schema().
     *
     * Pipeline, transaction-control dispatch (BEGIN/COMMIT/ROLLBACK), and
     * the implicit-transaction wrapping all live here once so both public
     * methods stay in lock-step rather than duplicating the pipeline.
     */
    std::pair<std::vector<Tuple>, Schema> run(const std::string& sql);

    /**
     * @brief Handles a BEGIN statement.
     *
     * @throws ExecutionError if an explicit transaction is already open
     *         (active_txn_ != nullptr), or if this engine has no
     *         TransactionManager (txn_manager_ == nullptr).
     * @return An empty (rows, Schema) pair - BEGIN never produces rows.
     */
    std::pair<std::vector<Tuple>, Schema> handle_begin();

    /**
     * @brief Handles a COMMIT statement: commits active_txn_ and clears it.
     *
     * @throws ExecutionError if no explicit transaction is open.
     * @return An empty (rows, Schema) pair.
     */
    std::pair<std::vector<Tuple>, Schema> handle_commit();

    /**
     * @brief Handles a ROLLBACK statement: undoes active_txn_'s writes,
     *        aborts it, and clears it.
     *
     * Replays active_txn_->get_write_set() in REVERSE order (the most
     * recent write must be undone first, in case an earlier write touched
     * the same row), restoring each row's prior state via undo_write_record()
     * before calling txn_manager_->abort() to release locks and log the
     * abort - so the undo happens while this transaction's exclusive locks
     * are still held, preventing any other transaction from observing a
     * half-undone state.
     *
     * @throws ExecutionError if no explicit transaction is open.
     * @return An empty (rows, Schema) pair.
     */
    std::pair<std::vector<Tuple>, Schema> handle_rollback();

    /**
     * @brief Undoes every write @p txn has made so far, in reverse order.
     *
     * Shared by handle_rollback() (an explicit ROLLBACK) and run()'s
     * implicit-transaction catch block (a statement that throws while
     * running inside its own auto-begin/commit/abort transaction) - both
     * need the exact same "replay this transaction's write set backwards,
     * tracking RID relocation as we go" logic before the transaction is
     * actually aborted. Does not itself call TransactionManager::abort() -
     * callers do that afterward, once the undo is complete.
     *
     * @param txn The transaction whose writes to undo. Must not be nullptr.
     */
    void undo_transaction_writes(Transaction* txn);

    /**
     * @brief Reverses a single WriteRecord's effect on the real table data.
     *
     * WHY this lives here rather than in TransactionManager::abort()
     * (Module 10): undoing a write requires a Catalog lookup (to find the
     * table's Schema and first_page_id) and a TableHeap/index mutation -
     * dependencies TransactionManager deliberately does not have (see
     * concurrency/README.md). ExecutorEngine already depends on both, so
     * it is the natural home for this logic - and the same per-record
     * replay this method performs is exactly what a future RecoveryManager
     * will need for its own undo pass over a crashed transaction's write
     * set, just driven from the WAL instead of from an explicit ROLLBACK.
     *
     * @param record One entry from a Transaction's write set, describing
     *        either an Insert (undo: delete the row), a Delete (undo:
     *        re-insert old_tuple), or an Update (undo: overwrite the row
     *        with old_tuple) - see WriteRecord's own docs in
     *        concurrency/transaction.hpp.
     * @param rid_remap Tracks "this write's original RID now lives at this
     *        RID instead", populated by Delete-undo (re-insertion never
     *        reuses the original slot - see TablePage::insert_tuple) and
     *        consulted by every case so a write_set entry whose row was
     *        already relocated by a later (chronologically) - i.e.
     *        processed earlier in handle_rollback()'s reverse loop - undo
     *        step still finds the row's current physical location instead
     *        of silently no-op'ing against a now-deleted slot.
     */
    void undo_write_record(const WriteRecord& record, std::unordered_map<RID, RID>& rid_remap);

    ExecutorContext ctx_;
    TransactionManager* txn_manager_;

    /**
     * @brief The currently-open explicit transaction, or nullptr if none.
     *
     * Set by handle_begin(), cleared by handle_commit()/handle_rollback().
     * When non-null, run() uses this Transaction directly for every
     * non-transaction-control statement instead of beginning a fresh one -
     * see this class's docs for the full implicit-vs-explicit distinction.
     */
    Transaction* active_txn_ = nullptr;
};

}  // namespace minidb
