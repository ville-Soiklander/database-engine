# src/catalog — Catalog / Schema Manager

This module is MiniDB's metadata store: it keeps track of which tables
exist, what columns (and types) each table's rows consist of, the derived
tuple layout (size + per-column byte offsets), and where each table's data
begins on disk (`first_page_id`). This README documents the contract of
the `catalog.hpp` interface for the following agents (`.cpp`
implementation and tests).

## Status

- [x] `catalog.hpp` — public interface (this phase, **locked**, CORE only)
- [x] `catalog.cpp` — implementation (done)
- [x] `tests/catalog/catalog_test.cpp` — tests (done)
- [x] `IndexInfo` + `create_index` / `get_index` / `drop_index` — interface added to `catalog.hpp` (Step 2)
- [ ] `catalog.cpp` — implementation of index methods (Step 2)
- [ ] `tests/catalog/catalog_index_test.cpp` — index tests (Step 2)

## Dependencies

- `src/common/types.hpp` (`page_id_t`, `table_oid_t`)
- `src/common/config.hpp` (`PAGE_SIZE` — used for `Column::kMaxVarcharLength`)
- `src/buffer/buffer_pool_manager.hpp` (`BufferPoolManager`) — the
  Catalog's only external dependency; `create_table` calls
  `bpm_->new_page()` to allocate a table's first heap page.
- Does **not** depend on any B+Tree / index module (see "Next step"
  below).

## Public interface

```cpp
enum class TypeId : uint8_t {
    BOOLEAN, INTEGER, BIGINT, FLOAT, DOUBLE, VARCHAR, TIMESTAMP, INVALID
};

struct Column {
    static constexpr uint32_t kMaxVarcharLength = PAGE_SIZE / 4;  // 1024 bytes

    std::string name;
    TypeId type;
    uint32_t length;     // 0 for fixed-size types, > 0 for VARCHAR
    bool nullable;
    bool primary_key;

    Column(std::string name, TypeId type, bool nullable, bool primary_key);
    Column(std::string name, uint32_t length, bool nullable, bool primary_key); // VARCHAR
    uint32_t fixed_length() const;
};

struct Schema {
    std::vector<Column> columns;

    explicit Schema(std::vector<Column> columns);
    uint32_t tuple_size() const;
    uint32_t column_offset(uint32_t col_idx) const;
    uint32_t get_column_count() const;
    const Column& get_column(uint32_t col_idx) const;
};

struct TableInfo {
    std::string name;
    Schema schema;
    page_id_t first_page_id;
    table_oid_t oid;
};

class Catalog {
public:
    explicit Catalog(BufferPoolManager* bpm);

    TableInfo* create_table(const std::string& name, const Schema& schema);
    TableInfo* get_table(const std::string& name) const;
    TableInfo* get_table(table_oid_t oid) const;
    void drop_table(const std::string& name);
};
```

Full Doxygen documentation for every member is in `catalog.hpp`. This
header is a **contract** — the `.cpp` implementation must not change the
public interface without coordinating with the other agents.

## `TypeId` -> byte size mapping

`Column::fixed_length()` maps each `TypeId` to a fixed number of bytes,
used by `Schema::tuple_size()` / `Schema::column_offset()` to compute a
row's total size and each column's offset within it:

| `TypeId`    | Size (bytes)   |
|-------------|----------------|
| `BOOLEAN`   | 1              |
| `INTEGER`   | 4              |
| `BIGINT`    | 8              |
| `FLOAT`     | 4              |
| `DOUBLE`    | 8              |
| `TIMESTAMP` | 8              |
| `VARCHAR`   | `Column::length` (1 ≤ length ≤ `kMaxVarcharLength`) |
| `INVALID`   | n/a — `fixed_length()` throws `std::logic_error` |

`kMaxVarcharLength` is `PAGE_SIZE / 4` (1024 bytes for the default 4 KB
page). WHY: a tuple is never split across pages, so a single `VARCHAR`
column's maximum length must leave room on the page for the slotted-page
header/slot array and the row's other columns — capping any single
`VARCHAR` at a quarter of the page keeps that always possible while still
allowing reasonably long text fields.

## oid-assignment scheme

`Catalog::next_table_oid_` is a simple monotonically-increasing
`table_oid_t` counter, starting at `0`. Every **successful**
`create_table` call assigns the current counter value to the new table's
`TableInfo::oid` and then increments the counter. Failed `create_table`
calls (see below) do not consume an oid. oids are never reused, even after
`drop_table` — this avoids a stale `table_oid_t` held by some other
in-memory structure (e.g. a future query plan) suddenly referring to an
unrelated table after a drop+recreate.

`table_oids_` (`unordered_map<table_oid_t, TableInfo*>`) is a secondary,
non-owning index into `tables_` (`unordered_map<std::string,
unique_ptr<TableInfo>>`), kept in sync on every `create_table` /
`drop_table` call, so `get_table(table_oid_t)` is an O(1) lookup.

## Error-handling policy: duplicate table names & other `create_table` failures

**Decision:** `create_table` returns `nullptr` (does not throw) for *all*
of its documented failure modes:

- `name` is empty,
- a table named `name` already exists,
- `bpm_->new_page()` returned `nullptr` (buffer pool full).

**Why:** `create_table`'s only external dependency,
`BufferPoolManager::new_page()`, already returns `nullptr` (not an
exception) for its own "I couldn't do this" case (pool full) — that is a
routine, expected-at-runtime condition, not a programming error. Making
`create_table` consistent with that means callers check a single pattern
(`if (info == nullptr) { ... }`) for *every* failure mode, instead of
having to know which failures throw and which don't. This also matches
`get_table`'s existing `nullptr`-for-not-found contract, giving the whole
`Catalog` public API one failure idiom. **No new exception type
(`CatalogException`) was introduced** — `exception.hpp` is unchanged by
this step.

In all `nullptr` cases, `create_table` leaves the Catalog's state
unchanged: no `TableInfo` is created, no oid is consumed, and no page is
left allocated-but-unreferenced.

## `drop_table` on a non-existent table

**Decision:** silent no-op. Dropping a table that doesn't exist leaves the
Catalog in the same observable state either way ("no table named `name`
exists"), so treating it as an error would force every caller to
`get_table` first for no benefit. This makes `drop_table` idempotent,
which is convenient for future "DROP TABLE IF EXISTS" semantics.

If the table *does* exist, its `TableInfo` is erased from both `tables_`
and `table_oids_`; any previously returned `TableInfo*` for that table
becomes dangling. Note that `drop_table` does **not** deallocate the
table's on-disk pages (`first_page_id` et al.) — that is left to a future
phase via `DiskManager::deallocate_page`, driven by the Table Heap module.

## `Column`/`Schema` validation contract (for `.cpp` implementer)

- `Column` constructors throw `std::invalid_argument` for: empty `name`,
  `type == TypeId::INVALID`, using the fixed-size constructor with
  `TypeId::VARCHAR`, or (VARCHAR constructor) `length == 0` /
  `length > kMaxVarcharLength`.
- `Schema::get_column(col_idx)` / `Schema::column_offset(col_idx)` throw
  `std::out_of_range` for `col_idx >= columns.size()`.
- `Column::fixed_length()` throws `std::logic_error` if
  `type == TypeId::INVALID` (should be unreachable for any `Column`
  constructed via its public constructors).

## Index interface (Step 2)

`IndexInfo`, `Catalog::create_index`, `Catalog::get_index`, and
`Catalog::drop_index` have been added to `catalog.hpp`. The B+Tree module
(`src/index/b_plus_tree.hpp`) is now a dependency of `catalog.hpp`.

`create_index` failure policy (same nullptr contract as `create_table`):
- empty `index_name` → nullptr
- `table_name` not found in Catalog → nullptr
- `index_name` already exists → nullptr

`drop_index` is a silent no-op for missing index names (same as `drop_table`).
`next_index_oid_` follows the same monotonically-increasing, never-reused
scheme as `next_table_oid_`.
