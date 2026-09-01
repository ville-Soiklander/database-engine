#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "buffer/buffer_pool_manager.hpp"
#include "common/config.hpp"
#include "common/type_id.hpp"
#include "common/types.hpp"
#include "index/b_plus_tree.hpp"

/**
 * @file catalog.hpp
 * @brief Public interface for the Catalog / Schema Manager module.
 *
 * The Catalog is MiniDB's metadata store: it keeps track of which tables
 * exist, what columns (and types) each table's rows consist of, and where
 * each table's data begins on disk (the table's first heap page). Other
 * modules (the future Table Heap, query executor, SQL layer) use the
 * Catalog to translate a table *name* into a concrete `TableInfo` -
 * containing the `Schema` (tuple layout) and `first_page_id` needed to
 * actually read/write rows via the BufferPoolManager.
 *
 * ## Scope of this module
 *
 * This header covers table/column/schema metadata ("CORE catalog") as well
 * as index metadata. Index metadata (`IndexInfo`, `create_index`,
 * `get_index`, `drop_index`) is now included in this header; `BPlusTree`
 * is stable and complete.
 *
 * ## Relationship to other modules
 *
 * - `BufferPoolManager`: the Catalog holds a non-owning
 *   `BufferPoolManager*` and calls `new_page()` once per `create_table`
 *   call, to allocate the new table's first heap page. The Catalog does
 *   not itself read or write tuple data - that is the responsibility of
 *   the future Table Heap module, which uses `TableInfo::first_page_id`
 *   and `TableInfo::schema` as its starting point.
 * - `common/types.hpp`: `page_id_t`, `table_oid_t`, `INVALID_PAGE_ID`.
 */

namespace minidb {

/**
 * @brief Describes a single column of a table: its name, type, and
 *        storage/validation constraints.
 *
 * `Column` is a plain metadata value type - it carries no behavior beyond
 * computing its own on-disk size (`fixed_length()`). Instances are
 * normally constructed once (e.g. by the SQL layer when processing a
 * `CREATE TABLE` statement) and then stored read-only inside a `Schema`.
 *
 * ## Real-world validation contract (CLAUDE.md)
 *
 * The constructors describe the validation that the Step 2 `.cpp`
 * implementation must perform. Both constructors throw
 * `std::invalid_argument` (matching the validation style already used by
 * `LRUReplacer`'s and `BufferPoolManager`'s constructors) if:
 *
 * - `name` is empty. A column with no name could never be referred to by
 *   a `SELECT`/`WHERE`/`INSERT` clause in the future SQL layer, so an
 *   empty name can never be a legitimate "real-world" column name.
 * - `type == TypeId::INVALID`. This sentinel exists only to give
 *   `Column` a well-defined default-constructed state and must never be
 *   used for a column that is actually part of a `Schema`.
 *
 * The `VARCHAR` constructor additionally throws `std::invalid_argument`
 * if:
 *
 * - `length == 0`. A zero-length `VARCHAR` could never store any string
 *   value (not even an empty one, since even an empty string needs at
 *   least a length prefix in the future Table Heap encoding), so it is
 *   not a meaningful column definition.
 * - `length > kMaxVarcharLength`. See `kMaxVarcharLength` for the
 *   rationale behind this specific bound.
 */
struct Column {
    /**
     * @brief Maximum allowed `VARCHAR` length in bytes.
     *
     * WHY this bound: a `VARCHAR` value is stored entirely within a
     * single tuple, and a tuple is stored entirely within a single
     * `PAGE_SIZE`-byte page (the future Table Heap module does not split
     * a tuple across pages). A `VARCHAR` column whose maximum length
     * alone could exceed (a large fraction of) `PAGE_SIZE` would make it
     * impossible to ever store a row containing that column, regardless
     * of any other columns. `PAGE_SIZE / 4` (1024 bytes for the default
     * 4 KB page) is chosen as a conservative cap: it leaves room on the
     * page for the slotted-page header/slot array, the row's other
     * columns, and - in practice - more than one row per page, while
     * still allowing reasonably long text fields (e.g. names, short
     * descriptions, URLs).
     */
    static constexpr uint32_t kMaxVarcharLength =
        static_cast<uint32_t>(PAGE_SIZE / 4);

    /**
     * @brief The column's name (e.g. `"id"`, `"email"`).
     *
     * Used to look up the column's index within a `Schema` (in a later
     * phase) and to refer to the column from SQL. Must be non-empty -
     * see the class-level validation contract.
     */
    std::string name;

    /**
     * @brief The column's data type.
     *
     * Determines the on-disk size returned by `fixed_length()`. Must not
     * be `TypeId::INVALID` for any column stored in a `Schema` - see the
     * class-level validation contract.
     */
    TypeId type;

    /**
     * @brief The maximum length in bytes for `VARCHAR` columns.
     *
     * For all other types this field is set to `0` by the fixed-size
     * constructor and is not used by `fixed_length()` (which returns a
     * type-dependent constant for those types instead). For
     * `TypeId::VARCHAR`, this is the maximum number of bytes the column's
     * value may occupy, and must satisfy
     * `0 < length <= kMaxVarcharLength`.
     */
    uint32_t length;

    /**
     * @brief Whether this column may hold a SQL `NULL` value.
     *
     * Purely descriptive metadata at this stage - enforcement of
     * `NOT NULL` constraints (i.e. `nullable == false`) is the
     * responsibility of a later phase (the executor / Table Heap, when
     * inserting/updating rows). The Catalog only stores this flag.
     */
    bool nullable;

    /**
     * @brief Whether this column is (part of) the table's primary key.
     *
     * Purely descriptive metadata at this stage - enforcement of primary
     * key uniqueness is the responsibility of a later phase (once the
     * B+Tree index module is integrated). The Catalog only stores this
     * flag so that future modules can discover which column(s) form the
     * primary key.
     */
    bool primary_key;

    /**
     * @brief Constructs a column of a fixed-size type (every `TypeId`
     *        except `VARCHAR`).
     *
     * `length` is set to `0` and is not used by `fixed_length()` for
     * these types - the byte size is determined entirely by `type` (see
     * `fixed_length()`).
     *
     * @param name The column's name. Must be non-empty.
     * @param type The column's type. Must not be `TypeId::VARCHAR` (use
     *        the other constructor for `VARCHAR` columns) and must not be
     *        `TypeId::INVALID`.
     * @param nullable Whether the column may hold `NULL`.
     * @param primary_key Whether the column is (part of) the primary key.
     *
     * @throws std::invalid_argument if `name` is empty, if
     *         `type == TypeId::INVALID`, or if `type == TypeId::VARCHAR`
     *         (use the `VARCHAR` constructor instead, which requires an
     *         explicit `length`).
     */
    Column(std::string name, TypeId type, bool nullable, bool primary_key);

    /**
     * @brief Constructs a `VARCHAR` column with an explicit maximum
     *        length.
     *
     * Sets `type = TypeId::VARCHAR` and `length` to the given value.
     *
     * @param name The column's name. Must be non-empty.
     * @param length The maximum number of bytes the column's value may
     *        occupy. Must satisfy `0 < length <= kMaxVarcharLength`.
     * @param nullable Whether the column may hold `NULL`.
     * @param primary_key Whether the column is (part of) the primary key.
     *
     * @throws std::invalid_argument if `name` is empty, if `length == 0`,
     *         or if `length > kMaxVarcharLength`.
     */
    Column(std::string name, uint32_t length, bool nullable,
           bool primary_key);

    /**
     * @brief Returns this column's fixed on-disk size in bytes.
     *
     * Used by `Schema::tuple_size()` and `Schema::column_offset()` to
     * compute a row's total size and each column's byte offset within a
     * row, for the future Table Heap module's fixed-layout tuple format.
     *
     * Mapping from `type` to byte size:
     *
     * | TypeId    | Size (bytes)        |
     * |-----------|---------------------|
     * | BOOLEAN   | 1                   |
     * | INTEGER   | 4                   |
     * | BIGINT    | 8                   |
     * | FLOAT     | 4                   |
     * | DOUBLE    | 8                   |
     * | TIMESTAMP | 8                   |
     * | VARCHAR   | `length`            |
     *
     * @return The number of bytes this column occupies within a tuple.
     *
     * @throws std::logic_error if `type == TypeId::INVALID`. This should
     *         never happen for a `Column` that was constructed through
     *         one of the constructors above (both of which reject
     *         `TypeId::INVALID`), so this indicates a default-constructed
     *         or otherwise corrupted `Column` value being used where a
     *         real column was expected.
     */
    uint32_t fixed_length() const;
};

/**
 * @brief Describes the layout of a table's rows: an ordered list of
 *        columns and the derived tuple size / per-column byte offsets.
 *
 * `Schema` is an immutable value type once constructed: `columns` is
 * exposed directly (read-only access via `get_column`/`get_column_count`,
 * and directly for iteration), but there is no API to add/remove/reorder
 * columns after construction. This matches how schemas are used in
 * practice - a table's column layout is fixed for the lifetime of the
 * table (changing it would require a schema-migration feature, which is
 * out of scope for this module).
 *
 * The future Table Heap module uses `tuple_size()` to know how many bytes
 * to reserve for one row, and `column_offset(i)` to know where column `i`
 * begins within that row, when reading/writing a fixed-layout tuple.
 *
 * WHY no validation of `columns` itself (e.g. duplicate names, empty
 * vector) is documented here: this header only locks the *shape* of the
 * type. Whether an empty `Schema` or duplicate column names are rejected
 * is part of `Catalog::create_table`'s validation contract (applied
 * before a `Schema` is stored in a `TableInfo`), not `Schema`'s own
 * constructor - a `Schema` value may legitimately be constructed and
 * inspected (e.g. in tests) before such higher-level checks apply.
 */
struct Schema {
    /**
     * @brief The table's columns, in declaration order.
     *
     * `columns[0]` is the first column of every tuple, `columns[1]` the
     * second, and so on. `column_offset(i)` and `tuple_size()` are both
     * derived from this vector and from each column's `fixed_length()`.
     */
    std::vector<Column> columns;

    /**
     * @brief Constructs a `Schema` from an explicit list of columns.
     *
     * @param columns The table's columns, in declaration order. Takes
     *        ownership of the vector (moved into `this->columns`).
     */
    explicit Schema(std::vector<Column> columns);

    /**
     * @brief Returns the number of bytes reserved at the very start of
     *        every tuple of this schema for a per-column NULL bitmap.
     *
     * One bit per column, in declaration order (bit `i % 8` of byte
     * `i / 8` corresponds to `columns[i]`) - set iff that column's
     * `Value::is_null()` was true when the `Tuple` was constructed (see
     * `Tuple::Tuple(std::vector<Value>, const Schema*)`'s docs). Both
     * `tuple_size()` and `column_offset()` already include this many
     * bytes as a fixed prefix before any column's own data - this method
     * exists separately so `Tuple`'s implementation can locate the
     * bitmap itself (always at byte offset `0`, `null_bitmap_bytes()`
     * bytes long) without duplicating the `(column_count + 7) / 8`
     * arithmetic.
     *
     * WHY a separate bitmap rather than a sentinel value within each
     * column's own fixed-width slot: every type's value space is fully
     * used already (e.g. every 32-bit pattern is a meaningful INTEGER
     * value) - there is no spare bit pattern to repurpose as "this is
     * NULL" without ambiguity for at least one type. A bitmap is the
     * standard, type-agnostic solution, and the only one that does not
     * require auditing every `TypeId`'s value space individually.
     *
     * WHY this lives on `Schema` (computed from `columns.size()` alone)
     * rather than being a fixed per-`Tuple` constant: the bitmap's size
     * depends only on the column COUNT, identically for every `Tuple`
     * built from a given `Schema` - exactly like `tuple_size()` and
     * `column_offset()` themselves.
     *
     * @return `(columns.size() + 7) / 8` - `0` for an empty `columns`
     *         vector (matching `tuple_size()`'s existing `0`-for-empty
     *         behavior).
     */
    uint32_t null_bitmap_bytes() const;

    /**
     * @brief Returns the total size in bytes of one tuple (row) under
     *        this schema, including the leading NULL bitmap.
     *
     * Computed as `null_bitmap_bytes()` plus the sum of `fixed_length()`
     * over all columns in `columns`. The Table Heap module uses this
     * value to determine how many bytes to reserve for one row on a page.
     *
     * @return `null_bitmap_bytes()` plus the sum of all columns'
     *         `fixed_length()` values. `0` if `columns` is empty (an
     *         empty schema needs a zero-byte bitmap too).
     */
    uint32_t tuple_size() const;

    /**
     * @brief Returns the byte offset of column `col_idx`'s OWN DATA
     *        within a tuple (i.e. after the leading NULL bitmap - see
     *        `null_bitmap_bytes()`).
     *
     * The offset is `null_bitmap_bytes()` plus the sum of `fixed_length()`
     * over all columns *before* `col_idx` (i.e. `columns[0]` through
     * `columns[col_idx - 1]`), so `column_offset(0) == null_bitmap_bytes()`
     * and, for the last column, `column_offset(columns.size() - 1) +
     * get_column(columns.size() - 1).fixed_length() == tuple_size()`.
     *
     * Used by the Table Heap module to locate column `col_idx`'s data
     * bytes within a serialized tuple, given the tuple's start address -
     * whether those bytes are MEANINGFUL for a given tuple (as opposed to
     * stale/zeroed, because that column was NULL) is determined
     * separately, via the bitmap at byte offset `0` - see
     * `null_bitmap_bytes()`'s docs and `Tuple::get_value()`'s.
     *
     * @param col_idx Zero-based index of the column, in
     *        `[0, columns.size())`.
     *
     * @return The byte offset of column `col_idx`'s data from the start
     *         of a tuple (already accounting for the leading bitmap).
     *
     * @throws std::out_of_range if `col_idx >= columns.size()`.
     */
    uint32_t column_offset(uint32_t col_idx) const;

    /**
     * @brief Returns the number of columns in this schema.
     *
     * @return `columns.size()`, as a `uint32_t`.
     */
    uint32_t get_column_count() const;

    /**
     * @brief Returns a reference to column `col_idx`.
     *
     * @param col_idx Zero-based index of the column, in
     *        `[0, columns.size())`.
     *
     * @return A const reference to `columns[col_idx]`. The reference
     *         remains valid for as long as this `Schema` object is alive
     *         and not modified.
     *
     * @throws std::out_of_range if `col_idx >= columns.size()`.
     */
    const Column& get_column(uint32_t col_idx) const;
};

/**
 * @brief Metadata the Catalog stores about a single table.
 *
 * A `TableInfo` is created once by `Catalog::create_table` and then
 * remains stable for the lifetime of the table (the Catalog hands out
 * stable `TableInfo*` pointers - see `Catalog::create_table`'s
 * documentation for the ownership/lifetime contract). The future Table
 * Heap module uses `schema` (tuple layout) and `first_page_id` (where to
 * start reading/writing pages via the `BufferPoolManager`) to implement
 * row storage for this table.
 */
struct TableInfo {
    /**
     * @brief The table's name, as given to `Catalog::create_table`.
     *
     * Used as the lookup key for `Catalog::get_table(const std::string&)`
     * and `Catalog::drop_table`.
     */
    std::string name;

    /**
     * @brief The layout (columns, tuple size, column offsets) of this
     *        table's rows.
     */
    Schema schema;

    /**
     * @brief The `page_id_t` of this table's first heap page.
     *
     * Allocated once via `BufferPoolManager::new_page()` when the table
     * is created (see `Catalog::create_table`). The future Table Heap
     * module starts traversing the table's pages from here (e.g. via a
     * linked list of pages stored in each page's header).
     */
    page_id_t first_page_id;

    /**
     * @brief This table's unique object identifier.
     *
     * Assigned by the Catalog when the table is created (see
     * `Catalog::create_table` for the assignment scheme) and used as the
     * lookup key for `Catalog::get_table(table_oid_t)`.
     */
    table_oid_t oid;
};

/**
 * @brief Metadata the Catalog stores about a single B+Tree index.
 *
 * An `IndexInfo` is created once by `Catalog::create_index` and then
 * remains stable for the lifetime of the index. The `index` field owns
 * the in-memory `BPlusTree` object; its root page lives in the buffer pool
 * backed by the same `BufferPoolManager` as the rest of the database.
 *
 * For Phase 1, all indexes map `int64_t` keys to `RID` values using
 * `std::less<int64_t>` as the comparator. Variable-key-type indexes are
 * out of scope for this module.
 */
struct IndexInfo {
    /**
     * @brief The index's user-given name (e.g. `"idx_users_email"`).
     *
     * Used as the lookup key for `Catalog::get_index(const std::string&)`
     * and `Catalog::drop_index`. Must be non-empty and unique across all
     * indexes in the Catalog.
     */
    std::string name;

    /**
     * @brief The name of the table this index is built on.
     *
     * Stored here so callers can identify which table an `IndexInfo`
     * belongs to without having to do a reverse lookup through the Catalog.
     * The referenced table must exist in the Catalog at the time
     * `create_index` is called (see `Catalog::create_index`).
     */
    std::string table_name;

    /**
     * @brief The name of the column this index is built on.
     *
     * Empty string means "not specified" — preserved for indexes created
     * via the 2-argument create_index(name, table) overload used by
     * existing Phase 1 tests, which predate column-aware indexing. New
     * callers (the future Query Planner) should always pass a non-empty
     * column_name so the Optimizer can match WHERE-clause predicates
     * against this index.
     */
    std::string column_name;

    /**
     * @brief This index's unique object identifier.
     *
     * Assigned by the Catalog when the index is created (see
     * `Catalog::create_index`) and used as the lookup key for
     * `Catalog::get_index(index_oid_t)`. Monotonically increasing,
     * never reused.
     */
    index_oid_t oid{};

    /**
     * @brief The `leaf_max_size` this index's `BPlusTree` was constructed
     *        with.
     *
     * Stored here (rather than only living inside the `BPlusTree` object)
     * so `Catalog::persist_catalog()` can serialize it - reopening the
     * tree after a restart via the `existing_root_page_id` constructor
     * parameter (see `b_plus_tree.hpp`) must pass the exact same
     * `leaf_max_size` the tree was originally built with, since this
     * value is only used by the in-memory `BPlusTree` object when
     * deciding to split a NEW leaf page; it is not itself re-derived
     * from any already-written page's header.
     */
    int leaf_max_size{};

    /**
     * @brief The `internal_max_size` this index's `BPlusTree` was
     *        constructed with. Same persistence rationale as
     *        `leaf_max_size`.
     */
    int internal_max_size{};

    /**
     * @brief The in-memory B+Tree that implements the index.
     *
     * Owned by this `IndexInfo` (via `unique_ptr`). Maps `int64_t` keys
     * to `RID` values. Created by `Catalog::create_index` using the
     * Catalog's `BufferPoolManager` and the caller-supplied max-size
     * parameters.
     *
     * WHY `unique_ptr`: `IndexInfo` objects are stored via
     * `unique_ptr<IndexInfo>` in `Catalog::indexes_`, so move semantics
     * handle ownership transfer correctly; owning the tree here avoids a
     * separate tree registry and keeps `create_index` self-contained.
     */
    std::unique_ptr<BPlusTree<int64_t, RID, std::less<int64_t>>> index;
};

/**
 * @brief The Catalog: MiniDB's table/column/schema metadata store.
 *
 * The Catalog owns all `TableInfo` instances for the lifetime of the
 * database (via `std::unique_ptr`, see `tables_` below) and provides
 * name-based and oid-based lookup. It is the single source of truth for
 * "which tables exist and what do their rows look like" - the future
 * Table Heap, executor, and SQL layers all go through the Catalog to
 * resolve a table name into a `TableInfo` before reading/writing rows.
 *
 * ## Error-handling policy (CLAUDE.md real-world validation)
 *
 * This Catalog uses a single, consistent policy for *all* of
 * `create_table`'s documented failure modes (empty name, duplicate name,
 * and buffer-pool-full): **return `nullptr`, do not throw**.
 *
 * WHY `nullptr` and not a `CatalogException`: `create_table`'s only
 * external dependency is `BufferPoolManager::new_page()`, which itself
 * returns `nullptr` (not an exception) when the buffer pool is full -
 * this is a routine, expected-at-runtime condition rather than a
 * programming error. Making `create_table` consistent with that
 * convention means callers (the future SQL layer, executing e.g. `CREATE
 * TABLE`) check a single pattern (`if (info == nullptr) { ... }`) for
 * *all* of "name already exists", "name is empty", and "out of buffer
 * pool space", instead of having to distinguish "this failure throws" vs
 * "that failure returns nullptr". This mirrors `get_table`'s existing
 * `nullptr`-for-not-found contract, so the whole `Catalog` public API
 * has one failure idiom. No new exception type is introduced by this
 * module.
 *
 * ## Thread safety
 *
 * Not specified/guaranteed by this header - the Catalog is expected to be
 * used from a single thread (or externally synchronized) until a later
 * concurrency-control phase, consistent with the project's current
 * single-threaded SQL execution model. (Contrast with
 * `BufferPoolManager`, which is internally thread-safe because multiple
 * pages may be fetched concurrently by independent operations.)
 *
 * ## Table metadata persistence (page 1 convention)
 *
 * Every table's `name`/`schema`/`first_page_id`/`oid` is durably written to
 * page **1** of the database file (and, if it does not fit on one page,
 * chained additional pages via a `next_page_id` header field, mirroring
 * `TablePage`'s own chaining convention) - this is what lets a Catalog
 * constructed against a *reopened* database file (e.g. after
 * `RecoveryManager::recover()` runs at startup) know which tables exist at
 * all, instead of starting from a permanently empty, amnesiac state. The
 * constructor decides whether to load this existing metadata or initialize
 * an empty catalog by checking `bpm->get_num_pages()`:
 *
 *  - `<= 1` (only the meta page exists - a brand-new database file): this
 *    is the FIRST page-allocating action the constructor takes, which
 *    deterministically allocates page_id 1 (page 0 is the DiskManager meta
 *    page; nothing else has called `bpm->new_page()` yet). An empty
 *    catalog is written to it.
 *  - `> 1` (an existing database file): page 1 is read and every table's
 *    metadata is deserialized back into `tables_`/`table_oids_`/
 *    `next_table_oid_`.
 *
 * **Invariant this relies on**: a `Catalog` must be the first thing to call
 * `bpm->new_page()` against a given `BufferPoolManager` - constructing a
 * `Catalog` after something else has already allocated pages on a brand
 * new file would not get page_id 1 for its catalog page, breaking this
 * convention. Every constructor in this codebase already satisfies this
 * (Catalog is always constructed immediately after BufferPoolManager,
 * before any table/index is created).
 *
 * `create_table()` and `drop_table()` each rewrite the *entire* serialized
 * catalog (all tables, not just the one that changed) back to page 1 (and
 * its chained continuation pages) after updating `tables_`. This is
 * deliberately simple rather than incremental: catalogs are small (a
 * handful to a few dozen tables, not millions of rows), so a full rewrite
 * per DDL statement is cheap and avoids ever having to reason about
 * partial/incremental on-disk updates.
 *
 * ## Index metadata persistence
 *
 * Every index's `name`/`table_name`/`column_name`/`oid`/`leaf_max_size`/
 * `internal_max_size`/current root `page_id` is written to the same
 * `kCatalogPageId` page chain, immediately after the table section.
 * `BPlusTree`'s own pages (leaf/internal nodes) are ordinary pages in the
 * same buffer pool/file as everything else, so they are already durable
 * without any extra work here - only the in-memory `IndexInfo`/`BPlusTree`
 * *handle* needs to be recreated on load, by passing the persisted root
 * `page_id` to `BPlusTree`'s `existing_root_page_id` constructor parameter
 * (see `b_plus_tree.hpp`). `create_index()` and `drop_index()` both call
 * `persist_catalog()` (the same full-rewrite method tables use - the index
 * section is serialized right alongside the table section in one rewrite,
 * not as a separate file/page region).
 */
class Catalog {
public:
    /**
     * @brief Creates a Catalog backed by the given buffer pool, loading
     *        existing table metadata if any exists.
     *
     * See this class's "Table metadata persistence" docs above for the
     * full load-vs-initialize decision this constructor makes based on
     * `bpm->get_num_pages()`.
     *
     * @param bpm Pointer to the `BufferPoolManager` used by
     *        `create_table` to allocate each new table's first heap page
     *        (via `bpm_->new_page()`), and by this constructor itself to
     *        read or initialize the system catalog page. Not owned - the
     *        caller is responsible for the `BufferPoolManager`'s
     *        lifecycle, and it must remain alive for the entire lifetime
     *        of this `Catalog`.
     */
    explicit Catalog(BufferPoolManager* bpm);

    /**
     * @brief Creates a new table with the given name and schema.
     *
     * On success:
     *  1. Allocates the table's first heap page via `bpm_->new_page()`.
     *  2. Assigns a fresh `table_oid_t` (see `next_table_oid_`).
     *  3. Constructs a `TableInfo{name, schema, first_page_id, oid}`,
     *     stores it (owned) in `tables_`, and indexes it by oid in
     *     `table_oids_` for `get_table(table_oid_t)`.
     *  4. Returns a non-owning pointer to the stored `TableInfo`. This
     *     pointer remains valid for the lifetime of the `Catalog` (or
     *     until `drop_table` is called for this table - see
     *     `drop_table`'s documentation for the resulting pointer
     *     invalidation).
     *
     * Before being unpinned, the freshly allocated page is itself
     * initialized as a valid, empty `TablePage` (via `TablePage::init()`,
     * with `prev_page_id = INVALID_PAGE_ID` since it is the first page in
     * the table's chain) - so the table is immediately ready for
     * `TableHeap` row operations (e.g. `insert_tuple`) with no separate
     * initialization step required from the caller. Then
     * `bpm_->unpin_page(first_page_id, true)` is called so the page does
     * not remain pinned forever - it is marked dirty because the header
     * bytes just written by `TablePage::init()` differ from whatever is
     * currently on disk for this page_id, so the page must still be
     * flushed for the allocation (and its valid header) to be durable.
     *
     * @param name The new table's name. Must be non-empty and must not
     *        already name an existing table in this Catalog (see the
     *        class-level error-handling policy).
     * @param schema The new table's column layout. Stored by value
     *        (copied) into the resulting `TableInfo`.
     *
     * @return A non-owning pointer to the newly created `TableInfo`, or
     *         `nullptr` if:
     *         - `name` is empty;
     *         - a table named `name` already exists in this Catalog; or
     *         - `bpm_->new_page()` returned `nullptr` (the buffer pool is
     *           full and no page could be allocated).
     *         In all `nullptr` cases, the Catalog's state is unchanged -
     *         no `TableInfo` is created, no oid is consumed, and (in the
     *         third case) no page remains allocated-but-unreferenced.
     */
    TableInfo* create_table(const std::string& name, const Schema& schema);

    /**
     * @brief Looks up a table by name.
     *
     * @param name The table's name, as given to `create_table`.
     *
     * @return A non-owning pointer to the table's `TableInfo`, or
     *         `nullptr` if no table named `name` exists in this Catalog.
     */
    TableInfo* get_table(const std::string& name) const;

    /**
     * @brief Looks up a table by object identifier.
     *
     * @param oid The table's `table_oid_t`, as assigned by
     *        `create_table` and stored in `TableInfo::oid`.
     *
     * @return A non-owning pointer to the table's `TableInfo`, or
     *         `nullptr` if no table with object identifier `oid` exists
     *         in this Catalog.
     */
    TableInfo* get_table(table_oid_t oid) const;

    /**
     * @brief Removes a table's metadata from the Catalog.
     *
     * WHY silent no-op for a missing table: dropping a table that does
     * not exist has no observable effect on the Catalog's state either
     * way (the end state - "no table named `name` exists" - is identical
     * whether or not the table existed beforehand). Treating this as an
     * error would force every caller to first call `get_table` to check
     * existence before calling `drop_table`, for no benefit; a silent
     * no-op makes `drop_table` idempotent, which is convenient for
     * higher-level "drop if exists" semantics in the future SQL layer.
     * This mirrors `BufferPoolManager::unpin_page`'s "no matching entry ->
     * harmless to report nothing changed" spirit, adapted to a `void`
     * return type.
     *
     * If a table named `name` does exist, its `TableInfo` is destroyed:
     * it is erased from `tables_` (releasing the `std::unique_ptr`) and
     * its entry is removed from the oid index (`table_oids_`). Any
     * `TableInfo*` previously returned by `create_table`/`get_table` for
     * this table becomes a dangling pointer and must not be dereferenced
     * after this call.
     *
     * NOTE: this method does not free or reuse the table's on-disk pages
     * (`first_page_id` and any subsequent heap pages) - page-level
     * deallocation is out of scope for the Catalog and is left to a
     * future phase (e.g. via `DiskManager::deallocate_page`, driven by
     * the Table Heap module).
     *
     * @param name The name of the table to drop.
     */
    void drop_table(const std::string& name);

    /**
     * @brief Creates a new B+Tree index named `index_name` on table
     *        `table_name`.
     *
     * On success:
     *  1. Verifies that `index_name` is non-empty, that `table_name`
     *     refers to an existing table, and that no index named `index_name`
     *     already exists in this Catalog.
     *  2. Assigns a fresh `index_oid_t` (see `next_index_oid_`).
     *  3. Constructs a `BPlusTree<int64_t, RID, std::less<int64_t>>`
     *     using the Catalog's `bpm_`, `index_name` as the tree's internal
     *     name, and the caller-supplied `leaf_max_size` /
     *     `internal_max_size`.
     *  4. Wraps everything in an `IndexInfo`, stores it (owned) in
     *     `indexes_` and `index_oids_`, and returns a non-owning pointer.
     *  5. Calls `persist_catalog()` so the new index's metadata (and
     *     current, still-empty root `page_id`) survives a restart - see
     *     this class's "Index metadata persistence" docs.
     *
     * @param index_name   The new index's name. Must be non-empty and
     *        unique across all indexes in this Catalog.
     * @param table_name   The name of the table to index. Must refer to a
     *        table that already exists in this Catalog.
     * @param column_name  Optional name of the column this index is built on.
     *        If non-empty, must refer to a column that exists in the table's
     *        schema. If empty (the default), the index is created without
     *        column tracking — this is only intended for callers that do not
     *        need the future Query Planner's index-selection optimization.
     * @param leaf_max_size      Maximum number of entries per B+Tree leaf
     *        page before a split. Passed directly to the `BPlusTree`
     *        constructor. Defaults to 128.
     * @param internal_max_size  Maximum number of entries per B+Tree
     *        internal page before a split. Defaults to 128.
     *
     * @return A non-owning pointer to the newly created `IndexInfo`, or
     *         `nullptr` if:
     *         - `index_name` is empty;
     *         - no table named `table_name` exists in this Catalog;
     *         - an index named `index_name` already exists; or
     *         - `column_name` is non-empty but does not name an existing
     *           column in the table's schema.
     *         In all `nullptr` cases, the Catalog's state is unchanged and
     *         no oid is consumed.
     */
    IndexInfo* create_index(const std::string& index_name,
                            const std::string& table_name,
                            const std::string& column_name = "",
                            int leaf_max_size    = 128,
                            int internal_max_size = 128);

    /**
     * @brief Looks up an index by name.
     *
     * @param name The index's name, as given to `create_index`.
     * @return A non-owning pointer to the `IndexInfo`, or `nullptr` if no
     *         index named `name` exists in this Catalog.
     */
    IndexInfo* get_index(const std::string& name) const;

    /**
     * @brief Returns all indexes built on the given table.
     *
     * Used by the future Query Planner/Optimizer to discover candidate
     * indexes for a table when deciding whether a WHERE-clause predicate
     * can be satisfied by an index scan instead of a sequential scan.
     *
     * @param table_name The table to look up indexes for.
     *
     * @return A vector of non-owning pointers to every `IndexInfo` whose
     *         `table_name` field equals @p table_name. Empty if the table
     *         has no indexes (or does not exist). The relative order of
     *         the returned pointers is unspecified.
     */
    std::vector<IndexInfo*> get_table_indexes(const std::string& table_name) const;

    /**
     * @brief Returns the names of every table currently in this Catalog.
     *
     * Added for the REPL/CLI's `.tables` meta-command (Module 11), which
     * needs to list every table without already knowing their names.
     *
     * @return Every key of `tables_`. Empty if no table has been created
     *         yet. The relative order is unspecified (iteration order of
     *         an `unordered_map`).
     */
    std::vector<std::string> get_table_names() const;

    /**
     * @brief Looks up an index by object identifier.
     *
     * @param oid The index's `index_oid_t`, as assigned by `create_index`
     *        and stored in `IndexInfo::oid`.
     * @return A non-owning pointer to the `IndexInfo`, or `nullptr` if no
     *         index with this oid exists.
     */
    IndexInfo* get_index(index_oid_t oid) const;

    /**
     * @brief Removes an index's metadata from the Catalog and destroys the
     *        in-memory `BPlusTree`.
     *
     * Silent no-op if no index named `name` exists (same rationale as
     * `drop_table`). Any `IndexInfo*` previously returned for this index
     * becomes dangling after this call. If an index was actually removed,
     * calls `persist_catalog()` so the on-disk catalog no longer lists it.
     *
     * NOTE: does not flush or deallocate the index's B+Tree pages on disk
     * — page-level cleanup is deferred, consistent with `drop_table`.
     *
     * @param name The name of the index to drop.
     */
    void drop_index(const std::string& name);

    /**
     * @brief Re-serializes every table's and index's current metadata to
     *        the on-disk system catalog.
     *
     * Equivalent to whatever `create_table()`/`create_index()` already do
     * internally on success - exposed publicly so a caller that grows an
     * existing index's `BPlusTree` directly (bypassing `create_index()`,
     * e.g. backfilling a newly created index over a table's pre-existing
     * rows) can force a fresh on-disk snapshot afterward. Without this,
     * the index's root `page_id` captured at `create_index()` time (still
     * `INVALID_PAGE_ID` for a brand-new, not-yet-backfilled index) would
     * remain stale on disk, and a later restart would reopen the index as
     * permanently empty even though its in-memory tree was fully usable
     * for the rest of that process's lifetime.
     *
     * Safe to call at any time, including when nothing has actually
     * changed since the last call (it always rewrites everything - see
     * this class's "Table metadata persistence" docs for why a full
     * rewrite is an acceptable, deliberately simple choice here).
     */
    void persist_metadata();

private:
    /**
     * @brief Reserved page_id of the system catalog page (see this class's
     *        "Table metadata persistence" docs).
     */
    static constexpr page_id_t kCatalogPageId = 1;

    /**
     * @brief Loads every table's and every index's metadata from the
     *        on-disk system catalog (starting at `kCatalogPageId`) into
     *        `tables_`/`table_oids_`/`next_table_oid_` and
     *        `indexes_`/`index_oids_`/`next_index_oid_`.
     *
     * Called once, from the constructor, when `bpm_->get_num_pages() > 1`
     * (an existing database file). Follows the catalog page's
     * `next_page_id` chain (mirroring `TablePage`) if the metadata spans
     * more than one page. Reads the table section first, then the index
     * section (see this class's "Index metadata persistence" docs) -
     * every index's `table_name` must already be loadable by the time the
     * index section is read, which the table-section-first layout
     * guarantees. Each persisted index is recreated via the `BPlusTree`
     * constructor's `existing_root_page_id` parameter, so its on-disk
     * leaf/internal pages (already durable, like any other page) are
     * reused as-is rather than rebuilt.
     */
    void load_catalog();

    /**
     * @brief Serializes every table in `tables_` and every index in
     *        `indexes_`, and rewrites the on-disk system catalog (starting
     *        at `kCatalogPageId`).
     *
     * Called by `create_table()`/`drop_table()`/`create_index()`/
     * `drop_index()` after each updates its respective in-memory map, so
     * the on-disk catalog never reflects a state older than the in-memory
     * one. Always rewrites everything - both the table section and the
     * index section - in one pass (see this class's "Table metadata
     * persistence" docs for why this full-rewrite choice is acceptable at
     * this project's scale) - allocates additional chained pages via
     * `bpm_->new_page()` if the current set of tables and indexes no
     * longer fits on the pages already chained from `kCatalogPageId`.
     */
    void persist_catalog();

    /**
     * @brief Writes an empty (zero-table) system catalog to `kCatalogPageId`.
     *
     * Called once, from the constructor, when `bpm_->get_num_pages() <= 1`
     * (a brand-new database file) - equivalent to calling
     * `persist_catalog()` immediately after construction with `tables_`
     * still empty, but kept as a separate, explicitly-named step so the
     * constructor's load-vs-initialize branch reads clearly.
     */
    void initialize_empty_catalog();

    /**
     * @brief Owning storage for all tables, keyed by table name.
     *
     * `std::unique_ptr<TableInfo>` so that the pointers returned by
     * `create_table`/`get_table` remain valid even if `tables_` itself is
     * rehashed (inserting into an `unordered_map` does not invalidate
     * pointers/references to the mapped values, only iterators - and a
     * `unique_ptr`'s pointee address never changes when the `unique_ptr`
     * itself is moved during rehashing). `drop_table` erases the entry,
     * which destroys the `TableInfo` via the `unique_ptr`.
     */
    std::unordered_map<std::string, std::unique_ptr<TableInfo>> tables_;

    /**
     * @brief Secondary index for oid-based lookup: table_oid_t ->
     *        non-owning `TableInfo*`.
     *
     * Points into the `TableInfo` objects owned by `tables_`. Kept in
     * sync with `tables_`: `create_table` inserts into both maps,
     * `drop_table` erases from both maps. `get_table(table_oid_t)` is a
     * simple lookup in this map.
     */
    std::unordered_map<table_oid_t, TableInfo*> table_oids_;

    /**
     * @brief Next `table_oid_t` value to assign to a new table.
     *
     * WHY a simple monotonically-increasing counter: table identifiers
     * only need to be unique for the lifetime of this `Catalog` instance
     * and never need to be reused, even after `drop_table` - reusing an
     * oid after a drop could let a stale `table_oid_t` captured by some
     * other in-memory structure (e.g. a future query plan) suddenly refer
     * to an unrelated table. Starts at `0` (the first table created gets
     * oid `0`) and is incremented by `create_table` on every *successful*
     * call (failed calls, per the class-level error-handling policy, do
     * not consume an oid).
     */
    table_oid_t next_table_oid_;

    /**
     * @brief Pointer to the buffer pool used to allocate each new table's
     *        first heap page.
     *
     * Not owned - see the constructor's documentation. Never `nullptr`
     * for a `Catalog` constructed via the public constructor.
     */
    BufferPoolManager* bpm_;

    /**
     * @brief Owning storage for all indexes, keyed by index name.
     *
     * Parallel structure to `tables_`: `unique_ptr<IndexInfo>` ownership
     * keeps the non-owning pointers in `index_oids_` and those returned
     * by `get_index` valid until `drop_index` is called.
     */
    std::unordered_map<std::string, std::unique_ptr<IndexInfo>> indexes_;

    /**
     * @brief Secondary index for oid-based lookup: index_oid_t ->
     *        non-owning `IndexInfo*`.
     *
     * Kept in sync with `indexes_` on every `create_index` /
     * `drop_index` call.
     */
    std::unordered_map<index_oid_t, IndexInfo*> index_oids_;

    /**
     * @brief Next `index_oid_t` value to assign.
     *
     * Same scheme as `next_table_oid_`: monotonically increasing from 0,
     * only incremented on successful `create_index` calls, never reused.
     */
    index_oid_t next_index_oid_ = 0;
};

}  // namespace minidb
