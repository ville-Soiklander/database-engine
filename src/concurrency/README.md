# MiniDB Concurrency Module (Phase 3, Module 10)

## Purpose

The concurrency module provides ACID transaction bookkeeping (begin/
commit/abort), strict two-phase locking (2PL) for row-level concurrency
control, and a write-ahead log (WAL) for durability. It answers three
questions for the rest of the engine:

- "Has transaction T started/committed/aborted, and what state is it in?"
  (`Transaction`, `TransactionManager`)
- "May transaction T read/write row R right now, given what other
  transactions are doing?" (`LockManager`)
- "What changes has the database made, in what order, durably enough to
  survive a crash?" (`LogRecord`, `LogManager`)

```
TransactionManager::begin()  -> new Transaction (Growing) + Begin LogRecord
   |
   | (application code calls LockManager::lock_shared/lock_exclusive
   |  and Transaction::add_write_record as it reads/writes rows)
   v
TransactionManager::commit()/abort()
   -> append Commit/Abort LogRecord
   -> [commit only] LogManager::flush() up to that LSN
   -> LockManager::unlock() every lock the transaction held
   -> Transaction state -> Committed/Aborted
```

## Status

| File | Status |
|---|---|
| `log_record.hpp` | [x] header done |
| `log_manager.hpp` | [x] header done |
| `log_manager.cpp` | [ ] todo |
| `transaction.hpp` | [x] header done |
| `transaction.cpp` | [ ] todo |
| `lock_manager.hpp` | [x] header done |
| `lock_manager.cpp` | [ ] todo |
| `transaction_manager.hpp` | [x] header done |
| `transaction_manager.cpp` | [ ] todo |
| `tests/concurrency/*` | [ ] todo |

## Scope Boundary

**In this round:** `LogRecord`, `LogManager`, `Transaction`,
`LockManager`, `TransactionManager` - i.e. everything needed to begin,
commit, and abort a transaction with WAL durability and row-level strict
2PL locking, as a self-contained module with no dependency on
Catalog/TableHeap/Executor/Planner/Parser.

**Explicitly out of scope this round** (not oversights - deliberate
deferrals, to be picked up in future rounds once there is a real
caller/workload to design against):

- **RecoveryManager** (ARIES-style crash recovery: analysis, redo, and
  undo passes over the WAL). This module produces and persists
  `LogRecord`s; nothing in this round reads them back. `Checkpoint` exists
  in `LogRecordType` only as a placeholder for this future module.
- **Executor integration (Module 9)**. `TransactionManager::abort()` itself
  can only release locks and append an Abort `LogRecord` - it cannot undo
  any table mutation, because that would require calling back into
  Catalog/TableHeap, which this module deliberately does not depend on
  (see the WHY below). `Transaction::write_set_` is bookkeeping that a
  higher layer replays in reverse. As of the explicit-transaction round,
  `ExecutorEngine` (Module 9) is that higher layer: it always replays
  `write_set_` in reverse (via `undo_transaction_writes()`/
  `undo_write_record()`) before calling `TransactionManager::abort()`,
  for both an explicit ROLLBACK and a statement that throws inside its
  own implicit per-statement transaction. `TransactionManager::abort()`
  itself is unchanged - the undo now always happens one layer up, in the
  caller, before `abort()` is ever invoked.
- **Deadlock detection/prevention**. `LockManager::lock_shared()`/
  `lock_exclusive()` block indefinitely; a circular wait between
  transactions will hang forever. See the WHY below.

## Key Design Decisions

### WHY LogManager owns its own file instead of going through DiskManager

The original plan sketch gave `LogManager` a `DiskManager*`. The actual
`DiskManager` API (`src/storage/disk_manager.hpp`) is page-block oriented:
`read_page`/`write_page` move fixed `PAGE_SIZE`-byte blocks of the *main*
database file, addressed by `page_id_t`. WAL records are variable-length
(a serialized `Tuple`'s size depends on its row's column count/types) and
strictly append-only - there is no page_id to address an append at, and
padding every record up to `PAGE_SIZE` to force-fit the page API would
waste significant space for no benefit. `LogManager` therefore opens and
owns its own `std::fstream` directly against the WAL file path it is
constructed with, independent of any `DiskManager` instance. (DiskManager
does separately expose raw `write_log`/`read_log` byte-stream methods
against a `.wal` file it manages, but routing `LogManager` through a
shared `DiskManager` would couple this module's lifecycle to the Buffer
Pool's for no benefit - LogManager's own file ownership is simpler and
keeps Module 10 dependency-free of Module 2.)

### WHY TransactionManager::abort() itself still cannot undo table writes

Undoing a write means calling back into the table layer: re-inserting
`old_tuple` for an undone Delete/Update, or deleting the row at `rid` for
an undone Insert. That requires a `TableHeap` (and, to find the right
one, a `Catalog`) - but Module 10's own stated dependency list is "Disk
Manager, Log Manager, Buffer Pool", which notably does **not** include
Catalog. This is by design: it lets the transaction/locking/logging
foundation be built and tested in complete isolation from the
Catalog/Executor work happening in parallel. `Transaction::write_set_`
(a `std::vector<WriteRecord>`) was deliberately designed so that *when*
Catalog/Executor integration was added later, the integration would have
everything it needs (RID, table name, pre-image tuple, in chronological
order to reverse) to actually perform the undo - that integration is now
`ExecutorEngine::undo_transaction_writes()`/`undo_write_record()` (see
above), which calls `TransactionManager::abort()` only after the undo is
complete. `TransactionManager::abort()` itself remains exactly as
dependency-free as before - it still only releases locks and logs an
Abort record - the undo step was added one layer up, not here.

### WHY there is no deadlock detection in this round

Deadlock detection (e.g. a wait-for graph with cycle detection, or a
wound-wait/wait-die prevention scheme) needs a realistic multi-row,
multi-statement workload to design and test against meaningfully - which
does not exist until the Executor can actually run transactions that
touch multiple rows in varying orders. Building detection now, against
only this round's foundation, risks designing it around assumptions that
do not hold once real workloads arrive. The explicit, documented
consequence is that a circular wait between two or more transactions will
block every thread involved forever in this round; callers must avoid
lock-acquisition cycles themselves (e.g. by locking rows in a consistent
order) until detection/prevention is added alongside the future
RecoveryManager/Executor-integration work.

### WHY strict 2PL (release all locks together) rather than releasing incrementally

Plain two-phase locking only requires that no transaction acquire a new
lock after it has released any lock (a single growing phase followed by a
single shrinking phase) - it otherwise permits releasing individual locks
as soon as they are no longer needed, before the transaction ends.
Strict 2PL is the stronger, simpler-to-reason-about variant this module
implements: every lock a transaction holds is released in one step, at
commit or abort, never before. The reason to prefer strict 2PL here:

- **It guarantees recoverability.** If a transaction released a lock on a
  row early and a second transaction then read or wrote that row, the
  second transaction would have read a value that depends on whether the
  first transaction eventually commits or aborts. If the first aborts,
  the second transaction (already possibly committed) would be committed
  based on data that needs to be undone - this is exactly the kind of
  cascading/unrecoverable scenario strict 2PL rules out by construction.
- **It matches this round's commit/abort design exactly.** Both
  `TransactionManager::commit()` and `TransactionManager::abort()` already
  need a single "release every lock this transaction holds" step (so that
  `LockManager` and `Transaction`'s lock sets stay consistent without
  per-row bookkeeping of "is this lock still needed?"). Releasing
  incrementally would require tracking, for every lock, whether the
  transaction is done with that specific row - additional bookkeeping
  this round's scope does not need.
- **It is the conventional choice for this class of system.** Strict 2PL
  (or the even stronger rigorous 2PL) is the standard locking discipline
  in textbook and production transactional storage engines precisely
  because the recoverability guarantee above is usually worth the
  (typically small) extra time locks are held compared to releasing them
  the moment they become unnecessary.

---

## Related Modules

- **Storage (Phase 1)**: `Tuple` (`src/storage/tuple.hpp`) is embedded in
  `LogRecord`/`WriteRecord` for redo/undo data; `DiskManager`
  (`src/storage/disk_manager.hpp`) is read for context only - this module
  does not depend on it (see the WHY above).
- **Common (Phase 1)**: `src/common/types.hpp` supplies `txn_id_t`,
  `lsn_t`, `RID` (with its `std::hash` specialization, used as the key
  type for `LockManager::lock_table_` and `Transaction`'s lock sets), and
  the `INVALID_TXN_ID`/`INVALID_LSN` sentinels.
- **Catalog/Executor (future integration)**: will supply the
  `TableHeap`/`Catalog` lookups a future `abort()` undo pass and a future
  `RecoveryManager` redo/undo pass will need. Not yet wired up - see the
  Scope Boundary section above.
