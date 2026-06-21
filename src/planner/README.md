# MiniDB Planner Module (Phase 2, Module 8)

## Purpose

The planner module is the third stage of the MiniDB SQL-to-execution
pipeline. It converts the Abstract Syntax Tree (AST) produced by the
Parser (Module 7) into a tree of physical plan nodes (`PlanNode`), then
applies simple rule-based rewrites to that tree. The resulting optimized
plan tree is the input to the future Executor (Module 9, not yet built),
which will walk it with a Volcano-style pull-based iterator model.

```
SQL string -> Tokenizer (Module 6) -> Parser (Module 7) -> AST (Stmt)
           -> Planner::plan()       -> unoptimized PlanNode tree
           -> Optimizer::optimize() -> optimized PlanNode tree
           -> [future] Executor (Module 9) -> result rows
```

## Status

| File | Status |
|---|---|
| `plan_error.hpp` | [x] header done |
| `plan_node.hpp` | [x] header done |
| `planner.hpp` | [x] header done |
| `planner.cpp` | [ ] todo |
| `optimizer.hpp` | [x] header done |
| `optimizer.cpp` | [ ] todo |
| `tests/planner/planner_test.cpp` | [ ] todo |
| `tests/planner/optimizer_test.cpp` | [ ] todo |

## PlanNodeType Inventory

#### Row-producing nodes

These nodes have a meaningful `output_schema` describing the shape of the
rows they produce.

| PlanNodeType | Concrete struct | Children | Description |
|---|---|---|---|
| `SeqScan` | `SeqScanPlanNode` | none (leaf) | Sequential scan over every tuple of a table; optionally carries a pushed-down predicate. |
| `IndexScan` | `IndexScanPlanNode` | none (leaf) | B+Tree index scan satisfying a `column = literal` equality predicate. |
| `Filter` | `FilterPlanNode` | 1 | Filters child rows against a predicate. |
| `Projection` | `ProjectionPlanNode` | 1 | Projects a subset of the child's columns. |
| `Sort` | `SortPlanNode` | 1 | Sorts child rows by ORDER BY keys. |
| `Limit` | `LimitPlanNode` | 1 | Limits/offsets the child's rows. |

#### DML/DDL leaf nodes

These nodes do not produce a row set for the caller; `output_schema` is
always an empty `Schema({})` and `children` is always empty.

| PlanNodeType | Concrete struct | SQL form |
|---|---|---|
| `Insert` | `InsertPlanNode` | `INSERT INTO tbl [(cols)] VALUES (vals)` |
| `Update` | `UpdatePlanNode` | `UPDATE tbl SET col=val [, ...] [WHERE]` |
| `Delete` | `DeletePlanNode` | `DELETE FROM tbl [WHERE]` |
| `CreateTable` | `CreateTablePlanNode` | `CREATE TABLE tbl (col_defs)` |
| `CreateIndex` | `CreateIndexPlanNode` | `CREATE INDEX name ON tbl (col)` |
| `DropTable` | `DropTablePlanNode` | `DROP TABLE tbl` |

## Key Design Decisions

### WHY no join/aggregate plan types yet

The current SQL grammar (Module 7) has no `JOIN` and no `GROUP BY`/
aggregate function syntax — `ast.hpp`'s `SelectStatement` reads from a
single table and has no aggregate expression type. Adding
`HashJoinPlanNode`/`NestedLoopJoinPlanNode`/`AggregatePlanNode` now would
mean designing and testing node types the Planner could never actually
construct, since there is no AST shape that would produce them. These
node types (and the corresponding `Optimizer` join-reordering rule) will
be added once the grammar grows to support `JOIN` and `GROUP BY`.

### WHY Planner never optimizes

Planner and Optimizer have a strict single-responsibility split: Planner
only resolves names against the Catalog and builds the literal,
unoptimized translation of the AST's clauses into plan nodes (a WHERE
clause always becomes a separate `FilterPlanNode`, never a predicate
embedded in a scan node). All rewrites — predicate pushdown, index
selection — live exclusively in `Optimizer`. This split means each class
can be unit-tested independently: `planner_test.cpp` can assert "a SELECT
with a WHERE clause produces a `SeqScanPlanNode` with `predicate ==
nullptr` wrapped in a `FilterPlanNode`" without needing to know anything
about indexes, and `optimizer_test.cpp` can feed hand-built plan trees
(bypassing `Planner` entirely) directly into `Optimizer::optimize()` to
test each rewrite rule in isolation.

### WHY Filter is separate from SeqScan in Planner's output, merged by Optimizer

Keeping `Planner`'s output uniform (every WHERE clause becomes a
`FilterPlanNode`, full stop) keeps the Planner's `plan_select` logic
simple — it never needs to ask "is this predicate simple enough to push
into the scan?" `Optimizer::push_down_predicates` (and, after it,
`choose_index_scan`) reduces the scan-Filter-... chain to a single
`SeqScanPlanNode` (or `IndexScanPlanNode`) with an embedded predicate
when possible, eliminating an iterator hop at execution time. Splitting
"build a correct plan" from "make the plan fast" this way matches how
production query planners (e.g. PostgreSQL's planner/optimizer split) are
commonly structured, and keeps each concern's logic small enough to
reason about independently.

### WHY the Catalog needed a small extension before this module

`Optimizer::choose_index_scan` needs to answer "does an index exist on
table T's column C?" — but before this module, `IndexInfo` had no
`column_name` field (some Phase 1 callers created indexes via a
2-argument `create_index(name, table)` overload that predates
column-aware indexing), and `Catalog` had no way to list all indexes for
a given table. Two small, backward-compatible additions to
`catalog.hpp` made real index selection possible: `IndexInfo::column_name`
(empty string for pre-existing indexes that did not specify one) and
`Catalog::get_table_indexes(table_name)`, which returns every `IndexInfo*`
whose `table_name` matches. Without these, `choose_index_scan` would have
had no way to discover which column an index actually covers.

### WHY physical operator order is Scan -> Filter -> Sort -> Projection -> Limit

- **Scan** is always innermost: every other stage needs a stream of rows
  to operate on, and the scan (sequential or, after optimization, index)
  is what produces that initial stream.
- **Filter before Sort**: discarding non-matching rows before sorting
  means the sort step only ever processes rows that will actually be
  returned, which is strictly less work than sorting first and filtering
  after.
- **Sort before Projection**: `ORDER BY` may reference a column that is
  not present in the `SELECT` list at all (e.g.
  `SELECT name FROM t ORDER BY age`). If Projection ran before Sort, the
  column needed for ordering could already have been dropped from each
  row, making the sort impossible. Sorting on the full row and only then
  projecting down to the requested columns guarantees every `ORDER BY`
  key is still available no matter what the `SELECT` list contains.
- **Limit is outermost**: `LIMIT`/`OFFSET` must apply to the final,
  fully filtered, sorted, and projected result set. Applying it at any
  earlier stage would slice the wrong rows whenever a later stage (a
  `WHERE` not yet applied, a sort not yet performed, columns not yet
  projected) still has work left to do above it.

---

## Related Modules

- **Parser (Module 7)**: produces the `Stmt`/`Expr` AST that `Planner`
  consumes. See `src/parser/README.md` and `src/parser/ast.hpp`.
- **Catalog (Modules 3-4)**: provides `Schema`, `Column`, `TableInfo`, and
  `IndexInfo` lookups used by both `Planner` (name resolution) and
  `Optimizer` (index selection). See `src/catalog/catalog.hpp`.
- **Executor (Module 9, future)**: will walk the optimized `PlanNode`
  tree produced by this module with a Volcano-style iterator model. Not
  yet built.
