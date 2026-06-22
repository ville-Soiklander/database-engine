# MiniDB Executor Module (Phase 2, Module 9)

## Purpose

The executor module is the fourth and final stage of the MiniDB
SQL-to-execution pipeline. It walks the optimized `PlanNode` tree
produced by the Planner + Optimizer (Module 8) with a Volcano-style
pull-based iterator model: each `PlanNode` maps to one `Executor`
subclass, and a caller drives the resulting executor tree row by row.
Executors read and write actual table data through `TableHeap` and
`Catalog` — this is the module where a SQL statement finally has an
observable effect on (or reads real data from) the database.

```
SQL string -> Tokenizer (Module 6) -> Parser (Module 7) -> AST (Stmt)
           -> Planner::plan()       -> unoptimized PlanNode tree
           -> Optimizer::optimize() -> optimized PlanNode tree
           -> ExecutorEngine        -> Executor tree -> result rows
```

## Status

| File | Status |
|---|---|
| `execution_error.hpp` | [x] header done |
| `execution_error.cpp` | [ ] todo |
| `executor.hpp` | [x] header done |
| `expr_evaluator.hpp` | [x] header done |
| `expr_evaluator.cpp` | [ ] todo |
| `seq_scan_executor.hpp` | [x] header done |
| `seq_scan_executor.cpp` | [ ] todo |
| `index_scan_executor.hpp` | [x] header done |
| `index_scan_executor.cpp` | [ ] todo |
| `filter_executor.hpp` | [x] header done |
| `filter_executor.cpp` | [ ] todo |
| `projection_executor.hpp` | [x] header done |
| `projection_executor.cpp` | [ ] todo |
| `sort_executor.hpp` | [x] header done |
| `sort_executor.cpp` | [ ] todo |
| `limit_executor.hpp` | [x] header done |
| `limit_executor.cpp` | [ ] todo |
| `insert_executor.hpp` | [x] header done |
| `insert_executor.cpp` | [ ] todo |
| `update_executor.hpp` | [x] header done |
| `update_executor.cpp` | [ ] todo |
| `delete_executor.hpp` | [x] header done |
| `delete_executor.cpp` | [ ] todo |
| `create_table_executor.hpp` | [x] header done |
| `create_table_executor.cpp` | [ ] todo |
| `create_index_executor.hpp` | [x] header done |
| `create_index_executor.cpp` | [ ] todo |
| `drop_table_executor.hpp` | [x] header done |
| `drop_table_executor.cpp` | [ ] todo |
| `executor_engine.hpp` | [x] header done |
| `executor_engine.cpp` | [ ] todo |
| `tests/executor/*_test.cpp` | [ ] todo |

## Executor Inventory

#### Row-producing executors

Each call to `next()` populates the out-parameter `Tuple*` and returns
`true` for each row, returning `false` once exhausted.

| Executor | Matching PlanNode | Children | Description |
|---|---|---|---|
| `SeqScanExecutor` | `SeqScanPlanNode` | none (leaf) | Sequential scan over every tuple of a table; applies a pushed-down predicate if present. |
| `IndexScanExecutor` | `IndexScanPlanNode` | none (leaf) | B+Tree index lookup satisfying an equality predicate. |
| `FilterExecutor` | `FilterPlanNode` | 1 | Filters child rows against a predicate. |
| `ProjectionExecutor` | `ProjectionPlanNode` | 1 | Projects a subset of the child's columns. |
| `SortExecutor` | `SortPlanNode` | 1 | Sorts child rows by ORDER BY keys (exhausts child in `init()`). |
| `LimitExecutor` | `LimitPlanNode` | 1 | Limits/offsets the child's rows. |

#### DML/DDL leaf executors

Each performs its statement's entire side effect on the first `next()`
call, never populates the `Tuple*` out-parameter, and always returns
`false` — there is no result row set to pull, matching the empty
`output_schema` of their PlanNode counterparts.

| Executor | Matching PlanNode | SQL form |
|---|---|---|
| `InsertExecutor` | `InsertPlanNode` | `INSERT INTO tbl [(cols)] VALUES (vals)` |
| `UpdateExecutor` | `UpdatePlanNode` | `UPDATE tbl SET col=val [, ...] [WHERE]` |
| `DeleteExecutor` | `DeletePlanNode` | `DELETE FROM tbl [WHERE]` |
| `CreateTableExecutor` | `CreateTablePlanNode` | `CREATE TABLE tbl (col_defs)` |
| `CreateIndexExecutor` | `CreateIndexPlanNode` | `CREATE INDEX name ON tbl (col)` |
| `DropTableExecutor` | `DropTablePlanNode` | `DROP TABLE tbl` |

## The init() / next() / output_schema() protocol

Every `Executor` is driven the same way: construct it (with an
`ExecutorContext*` and the matching `const ...PlanNode*`, plus a child
`unique_ptr<Executor>` for the non-leaf row-producing types), call
`init()` exactly once, then call `next(&tuple)` repeatedly until it
returns `false`. `output_schema()` describes the shape of any `Tuple`
populated by `next()` and may be called at any time.

The row-producing vs. DML/DDL-leaf split mirrors `plan_node.hpp`'s own
split: row-producing executors return `true` from `next()` once per
output row; DML/DDL leaf executors perform their statement's side
effect on the very first `next()` call and then return `false`
immediately and forever — there is no row set to stream back to the
caller, only a side effect that has already happened.

## Key Design Decisions

### WHY `ExecutorContext` bundles `Catalog*` + `BufferPoolManager*`

Nearly every concrete executor needs both a `Catalog*` (to resolve
table/index names into `TableInfo`/`IndexInfo`) and a
`BufferPoolManager*` (to construct `TableHeap` instances and fetch/unpin
pages). Threading two separate non-owning pointers through every
constructor in a 12-class executor hierarchy would be repetitive
boilerplate with no benefit — every executor needs exactly the same
pair, for the same lifetime (the whole query's execution). Bundling
them into one `ExecutorContext` struct means every constructor takes a
single `ExecutorContext*` parameter instead, and adding a third shared
dependency in the future (e.g. a transaction manager) only requires
widening the struct, not every constructor signature in the module.

### WHY `compare_values()` is a free function in `expr_evaluator.hpp`, not `Value::operator<`

`Value` (Module 5/Phase 2, already shipped and frozen) only defines
`operator==`/`operator!=`, not a full ordering. The Executor module
needs ordering comparisons for relational operators (`<`, `>`, `<=`,
`>=`) and for `SortExecutor`'s multi-key sort, but modifying `Value`'s
header to add `operator<` would touch a module outside the Executor's
scope and risk destabilizing code that already depends on `Value`'s
current shape. Defining `compare_values()` as a free function local to
`expr_evaluator.hpp` keeps the new comparison logic scoped to the one
module that actually needs it, without touching `value.hpp` at all.

### WHY `UpdateExecutor`/`DeleteExecutor` scan the table heap themselves rather than taking a child SeqScan executor

This mirrors `UpdatePlanNode`/`DeletePlanNode` being leaf nodes (no
children) in `plan_node.hpp`, by design: the Planner never wraps an
UPDATE/DELETE's target table in a separate `SeqScanPlanNode`, since
there is no use for the row data outside the UPDATE/DELETE statement
itself (no projection, no ORDER BY, nothing else consumes those rows).
Consequently `UpdateExecutor`/`DeleteExecutor` have no child executor to
pull rows from and must open their own `TableHeap::Iterator` over the
target table directly, applying the optional `WHERE` predicate
themselves to each row as they scan.

### WHY `IndexScanExecutor` only supports INTEGER/BIGINT-keyed equality lookups

The Phase 1 B+Tree's key type is hardcoded to `int64_t`
(`BPlusTree<int64_t, RID, std::less<int64_t>>`, see
`catalog.hpp`'s `IndexInfo::index`) — there is no template
parameterization over key type at the Catalog layer. Since every index
in this engine is therefore an `int64_t`-keyed tree no matter which
column it was built on, `IndexScanExecutor` can only perform a lookup
when the predicate's literal operand converts cleanly to `int64_t`;
looking up a non-integer-convertible literal (e.g. a VARCHAR or FLOAT
value) throws `ExecutionError` rather than silently misinterpreting the
bytes.

### WHY `TableHeap::Iterator::get_rid()` had to be added as a prerequisite

Before this module, `TableHeap::Iterator` exposed `operator*()` (a
read-only view of the current tuple's *data*) but had no way to expose
the current tuple's physical *location*. `UpdateExecutor` and
`DeleteExecutor` need that RID to call
`TableHeap::update_tuple(new_tuple, rid)` /
`TableHeap::mark_delete(rid)` on the exact row the iterator is
currently visiting — without it, there would be no way to mutate or
delete a row found via a heap scan at all. `get_rid()` is a small,
purely additive accessor (`return RID{cur_page_id_, cur_slot_num_};`)
added next to `operator*()`, since both expose read-only views of the
same current iterator position; it does not change any existing
behavior or signature, so it cannot break the existing
`tests/storage/table_heap_test.cpp` suite.

---

## Related Modules

- **Planner + Optimizer (Module 8)**: produces the optimized `PlanNode`
  tree that this module walks. See `src/planner/README.md` and
  `src/planner/plan_node.hpp`.
- **Catalog (Modules 3-4)**: provides `Schema`, `Column`, `TableInfo`,
  and `IndexInfo` lookups used by every executor to resolve table/index
  names and to create/drop tables and indexes. See
  `src/catalog/catalog.hpp`.
- **Table Heap (Module 5)**: provides `TableHeap`/`TableHeap::Iterator`,
  used by every executor that reads or writes row data. See
  `src/storage/table_heap.hpp`.
- **REPL/CLI (Module 11, future)**: will use `ExecutorEngine::execute()`
  as its single entry point for running a SQL string and getting back
  result rows. Not yet built.
