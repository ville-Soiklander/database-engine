#pragma once
#include <unordered_map>
#include <unordered_set>
#include "catalog/catalog.hpp"
#include "concurrency/log_manager.hpp"

namespace minidb {

/**
 * @brief ARIES-style crash recovery: analysis + redo + undo passes over the
 *        WAL, for both table rows and their indexes.
 *
 * Intended to run exactly once, at startup, after LogManager/Catalog/
 * BufferPoolManager have been constructed against an existing database's
 * files but BEFORE the engine accepts any new statement - recovering a
 * database that is concurrently being written to is out of scope and would
 * race with this class's own table mutations.
 *
 * ## Scope: table-row redo + undo, plus index (B+Tree) redo via logical replay
 *
 * A full ARIES recovery has three passes: analysis (figure out which
 * transactions were active at crash time), redo (replay every operation -
 * committed or not - so every page reflects the WAL exactly, "repeating
 * history"), and undo (roll back the transactions that never committed).
 * This class implements all three for table-row data (`Insert`/`Update`/
 * `Delete` `LogRecord`s, replayed against `TablePage`s via `Catalog`-resolved
 * `TableInfo`s).
 *
 * ## How index redo works without any B+Tree-level WAL logging
 *
 * `BPlusTree` does not write any WAL records of its own, and never needs
 * to: every index mutation a caller ever performs (`create_index()`'s
 * backfill, `InsertExecutor`/`UpdateExecutor`/`DeleteExecutor`'s index
 * maintenance) is *driven by* a table-row write that is already fully
 * captured in that row's own `LogRecord` (`new_tuple` carries the value an
 * Insert/Update indexes; `old_tuple` carries the value a Delete/Update
 * removes from an index). `redo_write_record()` therefore recomputes each
 * affected index's key directly from the SAME `LogRecord` it is already
 * redoing the table-row effect from - mirroring `undo_write_record()`'s
 * existing index-maintenance code almost exactly, just with insert/remove
 * swapped to match redo instead of undo.
 *
 * This is correct - not merely "good enough" - because `BPlusTree::insert()`/
 * `remove()` are deterministic functions of (current persistent tree state,
 * key/value): replaying every index mutation implied by `all_writes_`, in
 * original chronological order, against whatever subset of pages happened
 * to survive the crash, converges to the EXACT same final tree structure
 * (including every split/coalesce/redistribute the original execution
 * triggered) by the same induction that makes table-row redo correct - each
 * operation runs against a tree state that, by the time redo reaches it, has
 * already been brought up to exactly where it was immediately before that
 * operation originally ran, regardless of which pages were actually flushed
 * before the crash. `insert()` rejects an already-present key as a safe,
 * side-effect-free no-op; `remove()` rejects an already-absent key the same
 * way - both exactly the idempotency redo needs.
 *
 * ## Why table-row redo needed a new low-level TablePage capability
 *
 * `DiskManager::allocate_page()` is synchronous - the page's bytes (zero-
 * filled) are durably on disk the moment a `page_id` is handed out, before
 * `BufferPoolManager::new_page()` even returns. But `TablePage::init()`
 * (which writes that page's header - `prev_page_id`/`next_page_id`/
 * `free_space_ptr`/`tuple_count`) and every later `insert_tuple()`/
 * `update_tuple()`/`mark_delete()` call all go through the ordinary buffered
 * path (modify the in-memory frame, mark it dirty, flush only later/lazily)
 * - so a real crash (not a clean shutdown) can leave a page on disk as
 * literal zero bytes even though it was already `init()`'d and had rows
 * inserted into it in memory.
 *
 * To make table-row redo well-defined without having to distinguish "this
 * page was never `init()`'d" from "this page's `init()` header was lost in
 * a crash" (the same zero-fill ambiguity `Catalog`'s own page 1 handling
 * already had to solve), `TableHeap::create()`, `TableHeap::insert_tuple()`'s
 * page-chaining branch, and `Catalog::create_table()` now each call
 * `BufferPoolManager::flush_page()` immediately after `TablePage::init()` -
 * making page *structure* formation synchronously durable, the same way
 * page *allocation* already was. Every page a transaction could possibly
 * write a row into is therefore always already validly `init()`'d on disk
 * by the time any row data is written to it, regardless of crash timing -
 * so redo only ever needs to replay row-level operations
 * (`TablePage::redo_insert_tuple()`/`update_tuple()`/`mark_delete()`), never
 * page-structural ones.
 *
 * ## Redo pass: replays the *entire* WAL, winners and losers alike
 *
 * `redo_pass()` runs before `undo_pass()` and replays every `Insert`/
 * `Update`/`Delete` record in the WAL, in original chronological (LSN)
 * order, regardless of whether the record's transaction ultimately
 * committed - this is the classic ARIES "repeat history" principle. A
 * loser transaction's writes are redone here and then immediately undone
 * again by `undo_pass()` afterward; the net effect is correct (as if the
 * loser's writes never reached disk at all) and avoids `redo_pass()` having
 * to reason about which records belong to a winner versus a loser - that
 * classification is `undo_pass()`'s concern alone. Each individual redo
 * operation is idempotent (see `TablePage::redo_insert_tuple()`'s
 * contract), so replaying a record whose effect already reached disk before
 * the crash (e.g. via an unrelated buffer-pool eviction) is always a safe
 * no-op.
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
     * @brief Runs analysis, then redo, then undo over the entire WAL file.
     *
     * Call once, at startup, before any new statement is executed against
     * this database. Safe to call on a WAL with no records at all (e.g. a
     * database that was always shut down cleanly) - all three passes simply
     * do nothing in that case.
     */
    void recover();

private:
    /**
     * @brief Reads the WAL once and populates both `all_writes_` (every
     *        Insert/Delete/Update record, for redo_pass()) and
     *        `loser_writes_` (only loser transactions' records, for
     *        undo_pass()).
     *
     * Reads every record via `log_manager_->read_all_records()`, in LSN
     * (chronological) order. Appends every Insert/Delete/Update record to
     * `all_writes_` unconditionally (regardless of which transaction it
     * belongs to or whether that transaction ultimately committed) - see
     * redo_pass()'s docs for why winners and losers are treated identically
     * there. Separately, per `txn_id`: also records the same record into
     * `loser_writes_`, and removes a `txn_id` from `loser_writes_` entirely
     * the moment a `Commit` record for it is seen (a winner's writes are
     * never undone, so there is no need to keep them buffered there). An
     * `Abort` record does NOT remove a `txn_id` from `loser_writes_` - see
     * this class's docs on why an aborted transaction is still a loser for
     * this pass's purposes.
     *
     * Populates `all_writes_` for redo_pass() and `loser_writes_` for
     * undo_pass() to consume. Leaves both empty (and both later passes a
     * no-op) if the WAL contains no write records at all.
     */
    void analysis_pass();

    /**
     * @brief Replays every record in `all_writes_`, in original
     *        chronological (LSN) order, against the real table data.
     *
     * Implements the classic ARIES "repeat history" principle: every
     * Insert/Update/Delete in the WAL is redone exactly once, in the order
     * it originally happened, regardless of whether its transaction
     * committed - see this class's "Redo pass" docs for why this is correct
     * even for loser transactions (undo_pass() removes their effects again
     * immediately afterward). Each record is replayed via
     * `redo_write_record()`. Unlike undo_pass()'s per-transaction
     * `rid_remap`, no remapping is needed here: redo always lands a row
     * back at the exact RID its own WAL record carries
     * (`TablePage::redo_insert_tuple()` is keyed directly on slot index),
     * so there is no equivalent of undo's delete-then-reinsert RID
     * relocation problem.
     *
     * Must run after analysis_pass() has populated `all_writes_`, and
     * before undo_pass() (so a loser's redone-then-undone writes net out
     * correctly, and so undo_pass() never has to undo a write that redo
     * hasn't applied yet).
     */
    void redo_pass();

    /**
     * @brief Replays a single LogRecord's effect onto the real table data
     *        AND every index built on the affected column, for redo_pass().
     *
     * Resolves `record.table_name` via `catalog_` to find the `TableInfo`
     * (and thus the `BufferPoolManager` page) the record's `rid` refers to,
     * exactly as `undo_write_record()` does, and likewise calls
     * `catalog_->get_table_indexes()` to find every index that might need
     * updating. Table-row effect and index effect for each case:
     *
     * - Insert: `TableHeap::redo_insert_tuple(record.new_tuple, record.rid)`
     *   for the row. For each INTEGER/BIGINT-keyed index on the indexed
     *   column (same type-eligibility gate `undo_write_record()` uses),
     *   computes the key from `record.new_tuple` and calls
     *   `idx->index->insert(key, record.rid)` - a safe no-op if that key is
     *   already present (e.g. from an earlier, already-flushed redo of this
     *   same record).
     * - Update: for each eligible index, computes `old_key` from
     *   `record.old_tuple` and `new_key` from `record.new_tuple` - both
     *   already captured in this record, so no page read is needed before
     *   applying the update (unlike `undo_write_record()`, which must read
     *   the row's pre-undo value because undo's LogRecord alone does not
     *   carry it). If `old_key != new_key`, calls `idx->index->remove(old_key)`
     *   then `idx->index->insert(new_key, record.rid)` (both idempotent no-ops
     *   if already applied). Then applies `TableHeap::update_tuple(
     *   record.new_tuple, record.rid)` for the row.
     * - Delete: for each eligible index, computes the key from
     *   `record.old_tuple` (the value being removed - again already
     *   captured in the record, no page read needed) and calls
     *   `idx->index->remove(key)` (idempotent no-op if already removed).
     *   Then applies `TableHeap::mark_delete(record.rid)` for the row.
     *
     * See this class's "How index redo works without any B+Tree-level WAL
     * logging" docs for why replaying these exact key-level operations,
     * via the ordinary `BPlusTree::insert()`/`remove()` API, in original
     * chronological order, correctly reconstructs the exact same tree
     * structure (splits and all) regardless of which index pages had
     * already been flushed before the crash.
     *
     * @param record One Insert/Delete/Update record from `all_writes_`.
     */
    void redo_write_record(const LogRecord& record);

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
     * Must run after analysis_pass() has populated `loser_writes_`, and
     * after redo_pass() has finished replaying `all_writes_` (see
     * redo_pass()'s docs for why this ordering matters).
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
     * @brief Every Insert/Delete/Update record in the WAL, in original
     *        chronological (LSN) order, regardless of transaction outcome.
     *
     * Populated by analysis_pass(), consumed (and replayed forward, exactly
     * once each) by redo_pass(). Includes both winners' and losers'
     * records - see redo_pass()'s docs for why this is correct.
     */
    std::vector<LogRecord> all_writes_;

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
