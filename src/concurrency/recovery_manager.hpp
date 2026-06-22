#pragma once
#include <unordered_map>
#include <unordered_set>
#include "catalog/catalog.hpp"
#include "concurrency/log_manager.hpp"

namespace minidb {

/**
 * @brief ARIES-style crash recovery: analysis + undo passes over the WAL.
 *
 * Intended to run exactly once, at startup, after LogManager/Catalog/
 * BufferPoolManager have been constructed against an existing database's
 * files but BEFORE the engine accepts any new statement - recovering a
 * database that is concurrently being written to is out of scope and would
 * race with this class's own table mutations.
 *
 * ## Scope: undo-only, no redo pass
 *
 * A full ARIES recovery has three passes: analysis (figure out which
 * transactions were active at crash time), redo (replay every operation -
 * committed or not - so every page reflects the WAL exactly, "repeating
 * history"), and undo (roll back the transactions that never committed).
 * This class implements only analysis and undo. Redo is deliberately out of
 * scope this round:
 *
 *  - `BufferPoolManager`'s destructor already calls `flush_all_pages()` on
 *    an ordinary (non-crash) shutdown, so every committed (and, for that
 *    matter, every uncommitted) change already on a page is durable by the
 *    time a clean process exit completes.
 *  - The only scenario redo would actually help with is: a transaction
 *    committed (its LogRecords are durably flushed - see
 *    `TransactionManager::commit()`), but the process was killed before
 *    `BufferPoolManager` flushed the data page(s) that commit's executor
 *    had dirtied. Reconstructing that page from the WAL would require a new
 *    low-level `TablePage` capability to write a tuple at an exact,
 *    possibly not-yet-allocated slot/page - a meaningfully larger change to
 *    the Phase 1/2 storage layer. **This is therefore a known, accepted
 *    limitation: a crash between a transaction's commit and its dirtied
 *    pages' next flush can lose that transaction's effect.**
 *  - Undo, by contrast, only ever needs to fix up data that is already
 *    physically present on a page (a row that should not have been there,
 *    or should still hold its old value) - it never needs to materialize a
 *    row that never reached disk at all. If an uncommitted write never made
 *    it to disk before the crash, undoing it against the current on-disk
 *    state is naturally a safe no-op (the row to "remove" or "restore" is
 *    already absent/unchanged) - undo needs no new storage-layer
 *    capability, just the same TableHeap-level operations
 *    `ExecutorEngine::undo_write_record()` already performs for an explicit
 *    ROLLBACK.
 *
 * ## What counts as a "loser" transaction
 *
 * Analysis classifies every `txn_id` that appears in the WAL as either a
 * winner (has a `Commit` LogRecord - its effects, to the extent they
 * reached disk, are correct and untouched) or a loser (no `Commit` record -
 * either no terminal record at all, because the transaction was still
 * `Growing`/`Shrinking` when the crash happened, or an `Abort` record,
 * because `TransactionManager::abort()` itself never undoes writes -
 * undoing is `ExecutorEngine`'s job, and an in-process abort that already
 * called `ExecutorEngine::undo_transaction_writes()` left nothing further
 * to undo, while a process that crashed before reaching that point did
 * not). Every loser transaction's writes are undone, regardless of which
 * of these two reasons made it a loser - the undo step is idempotent
 * against a write that was already undone in-process (see the same
 * safe-no-op reasoning above).
 *
 * ## What this class does NOT do
 *
 * - **No checkpoint support.** Every `recover()` call re-scans the WAL file
 *   from its very beginning. `LogRecordType::Checkpoint` remains an unused
 *   placeholder. Acceptable at this project's scale; would need revisiting
 *   for a WAL expected to grow unbounded across a long-lived database.
 * - **Not idempotent against a second, interrupted recovery run.** This
 *   class does not write its own compensating LogRecords while undoing -
 *   if `recover()` itself crashes partway through its undo pass, a second
 *   `recover()` call re-undoes the same loser transactions' writes from
 *   scratch. This is safe here only because undo (per the reasoning above)
 *   is itself idempotent against rows that were already restored - a true
 *   ARIES implementation would use Compensation Log Records to make this
 *   guarantee explicit rather than incidental.
 */
class RecoveryManager {
public:
    /**
     * @brief Constructs a RecoveryManager bound to one database's modules.
     *
     * @param log_manager Supplies the WAL records to analyze and undo from,
     *        via `read_all_records()`. Not owned.
     * @param catalog     Used to resolve a `LogRecord::table_name` to the
     *        `TableInfo`/indexes a row's undo must update. Not owned.
     * @param bpm         Used to read/write the table pages a row's undo
     *        touches. Not owned.
     */
    explicit RecoveryManager(LogManager* log_manager, Catalog* catalog, BufferPoolManager* bpm);

    /**
     * @brief Runs analysis then undo over the entire WAL file.
     *
     * Call once, at startup, before any new statement is executed against
     * this database. Safe to call on a WAL with no loser transactions at
     * all (e.g. a database that was always shut down cleanly) - both passes
     * simply do nothing in that case.
     */
    void recover();

private:
    /**
     * @brief Reads the WAL and determines which transactions are losers.
     *
     * Reads every record via `log_manager_->read_all_records()`, in LSN
     * (chronological) order, and, per `txn_id`: records every Insert/
     * Delete/Update record it sees (in order) into `loser_writes_`, and
     * removes a `txn_id` from consideration entirely the moment a `Commit`
     * record for it is seen (a winner's writes are never undone, so there
     * is no need to keep them buffered). An `Abort` record does NOT remove
     * a `txn_id` from `loser_writes_` - see this class's docs on why an
     * aborted transaction is still a loser for this pass's purposes.
     *
     * Populates `loser_writes_` for undo_pass() to consume. Leaves
     * `loser_writes_` empty (and undo_pass() a no-op) if every transaction
     * in the WAL committed.
     */
    void analysis_pass();

    /**
     * @brief Undoes every loser transaction's writes, reverse-LSN order.
     *
     * For each loser transaction (a key of `loser_writes_`, in no
     * particular order across different transactions - they touch
     * independent write sets), replays that transaction's own records in
     * REVERSE order via `undo_write_record()`, using a fresh `rid_remap`
     * per transaction (mirroring `ExecutorEngine::undo_transaction_writes()`
     * exactly, since a loser transaction's writes can cross the same
     * delete-then-reinsert RID-relocation boundary a live ROLLBACK's can -
     * see that method's docs for the full explanation).
     *
     * Must run after analysis_pass() has populated `loser_writes_`.
     */
    void undo_pass();

    /**
     * @brief Reverses a single LogRecord's effect on the real table data.
     *
     * Semantically identical to `ExecutorEngine::undo_write_record()`
     * (Insert undo: delete the row; Delete undo: re-insert old_tuple;
     * Update undo: overwrite the row with old_tuple), duplicated here
     * rather than shared via a header, per this project's established
     * convention for this size of helper (see e.g. `value_to_index_key()`,
     * independently duplicated in every executor `.cpp` that needs it).
     * Operates on a `LogRecord` (the on-disk WAL shape) instead of a
     * `WriteRecord` (the in-memory shape `ExecutorEngine` undoes from) -
     * the two carry the same rid/table_name/old_tuple information needed
     * for undo, just packaged differently.
     *
     * @param record    One Insert/Delete/Update record belonging to a
     *        loser transaction.
     * @param rid_remap Tracks "this record's original RID now lives at
     *        this RID instead" - see `ExecutorEngine::undo_write_record()`
     *        for why this is necessary whenever a loser transaction's
     *        write set contains more than one write to the same logical
     *        row across a delete boundary.
     */
    void undo_write_record(const LogRecord& record, std::unordered_map<RID, RID>& rid_remap);

    LogManager* log_manager_;
    Catalog* catalog_;
    BufferPoolManager* bpm_;

    /**
     * @brief Each loser transaction's Insert/Delete/Update records, in the
     *        chronological (LSN) order analysis_pass() saw them in.
     *
     * Populated by analysis_pass(), consumed (and replayed in reverse) by
     * undo_pass(). A `txn_id` present here with an empty vector is
     * possible (e.g. a transaction that only ever ran a SELECT before
     * crashing) and is simply a no-op for undo_pass() to skip over.
     */
    std::unordered_map<txn_id_t, std::vector<LogRecord>> loser_writes_;
};

}  // namespace minidb
