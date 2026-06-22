#include "catalog/catalog.hpp"

#include <stdexcept>
#include <utility>

#include "common/logger.hpp"
#include "storage/table_page.hpp"

/**
 * @file catalog.cpp
 * @brief Implements the Catalog / Schema Manager contract documented in
 *        catalog.hpp.
 *
 * The detailed contract (validation rules for Column/Schema, the
 * oid-assignment scheme, and create_table's nullptr-on-failure policy) is
 * documented in the header in the form of class-level and per-method
 * Doxygen comments - this file implements it as-is and adds WHY comments
 * only at points where the implementation order or rationale is not
 * directly inferable from the header alone.
 */

namespace minidb {

Column::Column(std::string name, TypeId type, bool nullable, bool primary_key)
    : name(std::move(name)), type(type), length(0), nullable(nullable), primary_key(primary_key) {
    // WHY: an unnamed column could never be referenced from a future SQL
    // statement (SELECT/WHERE/INSERT), so an empty name can never describe
    // a real-world column - reject it eagerly rather than storing it.
    if (this->name.empty()) {
        throw std::invalid_argument("Column: name cannot be empty");
    }

    // WHY: TypeId::INVALID is a sentinel for a default-constructed Column
    // and must never be used for a column that is actually part of a
    // Schema - see the TypeId documentation in catalog.hpp.
    if (type == TypeId::INVALID) {
        throw std::invalid_argument("Column: type cannot be TypeId::INVALID");
    }

    // WHY: VARCHAR columns need an explicit maximum length, which this
    // (fixed-size) constructor does not take as a parameter. Using this
    // constructor for VARCHAR would silently leave length == 0, which is
    // itself an invalid VARCHAR length (see the VARCHAR constructor) - so
    // reject it here instead of producing a Column that the VARCHAR
    // constructor would refuse to build.
    if (type == TypeId::VARCHAR) {
        throw std::invalid_argument("Column: use the VARCHAR constructor for TypeId::VARCHAR columns");
    }
}

Column::Column(std::string name, uint32_t length, bool nullable, bool primary_key)
    : name(std::move(name)), type(TypeId::VARCHAR), length(length), nullable(nullable), primary_key(primary_key) {
    // Same "could this ever be referenced from SQL" rationale as the
    // fixed-size constructor.
    if (this->name.empty()) {
        throw std::invalid_argument("Column: name cannot be empty");
    }

    // WHY: a zero-length VARCHAR could never hold any string value - even
    // an empty string needs at least a length prefix in the future Table
    // Heap encoding - so length == 0 is not a meaningful column definition.
    if (length == 0) {
        throw std::invalid_argument("Column: VARCHAR length cannot be 0");
    }

    // WHY: a tuple is never split across pages, so a single VARCHAR
    // column's maximum length must leave room on the page for the
    // slotted-page header/slot array and the row's other columns - see
    // kMaxVarcharLength's documentation in catalog.hpp for the full
    // rationale behind this specific bound.
    if (length > kMaxVarcharLength) {
        throw std::invalid_argument("Column: VARCHAR length exceeds kMaxVarcharLength");
    }
}

uint32_t Column::fixed_length() const {
    // Mapping from TypeId to byte size, as documented in catalog.hpp and
    // src/catalog/README.md.
    switch (type) {
        case TypeId::BOOLEAN:
            return 1;
        case TypeId::INTEGER:
            return 4;
        case TypeId::BIGINT:
            return 8;
        case TypeId::FLOAT:
            return 4;
        case TypeId::DOUBLE:
            return 8;
        case TypeId::TIMESTAMP:
            return 8;
        case TypeId::VARCHAR:
            return length;
        case TypeId::INVALID:
        default:
            // WHY: TypeId::INVALID has no on-disk representation - it is a
            // sentinel for a default-constructed/uninitialized Column and
            // should be unreachable for any Column built via its public
            // constructors (both reject TypeId::INVALID). Reaching this
            // point indicates a corrupted/default-constructed Column being
            // used where a real column was expected.
            throw std::logic_error("Column::fixed_length: type is TypeId::INVALID");
    }
}

Schema::Schema(std::vector<Column> columns) : columns(std::move(columns)) {
    // No validation here by design - see the "WHY no validation of
    // columns" note on Schema in catalog.hpp. Whether an empty Schema or
    // duplicate column names are rejected is part of
    // Catalog::create_table's validation contract, applied before a Schema
    // is stored in a TableInfo.
}

uint32_t Schema::tuple_size() const {
    // Sum of every column's fixed_length(). Returns 0 for an empty
    // columns vector, which is the natural result of summing over zero
    // elements.
    uint32_t total = 0;
    for (const Column& column : columns) {
        total += column.fixed_length();
    }
    return total;
}

uint32_t Schema::column_offset(uint32_t col_idx) const {
    // WHY: bounds-check up front (rather than relying on the loop below to
    // "naturally" stop) so that an out-of-range col_idx is reported via
    // std::out_of_range as documented, instead of silently returning the
    // sum over all columns (which would be the wrong answer, not an error).
    if (col_idx >= columns.size()) {
        throw std::out_of_range("Schema::column_offset: col_idx out of range");
    }

    // The offset of column col_idx is the sum of fixed_length() over all
    // columns strictly before it - columns[0] starts at offset 0.
    uint32_t offset = 0;
    for (uint32_t i = 0; i < col_idx; ++i) {
        offset += columns[i].fixed_length();
    }
    return offset;
}

uint32_t Schema::get_column_count() const {
    return static_cast<uint32_t>(columns.size());
}

const Column& Schema::get_column(uint32_t col_idx) const {
    // std::vector::at performs the bounds check and throws
    // std::out_of_range itself, matching the documented contract.
    return columns.at(col_idx);
}

Catalog::Catalog(BufferPoolManager* bpm) : tables_(), table_oids_(), next_table_oid_(0), bpm_(bpm) {}

TableInfo* Catalog::create_table(const std::string& name, const Schema& schema) {
    // Failure mode 1: an empty name could never be referenced by a future
    // SQL statement (CREATE TABLE/SELECT/...), so it can never describe a
    // real-world table - reject without changing any state.
    if (name.empty()) {
        return nullptr;
    }

    // Failure mode 2: a table with this name already exists. Per the
    // class-level error-handling policy, this is reported the same way as
    // "out of buffer pool space" (nullptr, no state change) rather than by
    // throwing - this keeps create_table's failure idiom uniform for
    // callers.
    if (tables_.count(name) > 0) {
        return nullptr;
    }

    // Failure mode 3: the buffer pool is full and cannot provide a frame
    // for the table's first heap page. new_page() itself performs no
    // state-changing side effects when it returns nullptr (see
    // buffer_pool_manager.hpp), so nothing needs to be undone here.
    Page* page = bpm_->new_page();
    if (page == nullptr) {
        MINIDB_WARN("Catalog::create_table: buffer pool exhausted, cannot allocate first page for table '{}'", name);
        return nullptr;
    }

    const page_id_t first_page_id = page->page_id;

    // Initialize the page's header as a fresh, empty TablePage before any
    // row is ever inserted into this table. Without this, the page's raw
    // (effectively zero) bytes are not a valid TablePage - the very first
    // TableHeap::insert_tuple() call against this table would underflow
    // free_space_ptr and write out of bounds. There is no predecessor page
    // in a brand-new table's chain, so prev_page_id is INVALID_PAGE_ID,
    // matching TableHeap::create()'s identical initialization of a table's
    // first page.
    TablePage* table_page = reinterpret_cast<TablePage*>(page->data);
    table_page->init(first_page_id, INVALID_PAGE_ID);

    // WHY next_table_oid_ is only incremented here (success path): oids
    // are assigned only to tables that actually get created, so a failed
    // create_table call never "burns" an oid value - see
    // next_table_oid_'s documentation in catalog.hpp.
    const table_oid_t oid = next_table_oid_;
    ++next_table_oid_;

    // Construct the TableInfo and transfer ownership into tables_. schema
    // is copied by value, as documented (the caller's Schema object is not
    // referenced afterward).
    auto table_info = std::make_unique<TableInfo>(TableInfo{name, schema, first_page_id, oid});
    TableInfo* result = table_info.get();

    // WHY both maps are updated together: table_oids_ is a non-owning
    // secondary index into the TableInfo objects owned by tables_ (see
    // table_oids_'s documentation in catalog.hpp). Inserting into tables_
    // first guarantees the TableInfo's final address (the unique_ptr's
    // pointee) before table_oids_ stores a pointer to it.
    tables_[name] = std::move(table_info);
    table_oids_[oid] = result;

    // The newly allocated page is marked dirty because its header was just
    // written by TablePage::init() above - the in-memory frame now differs
    // from whatever (stale/garbage) bytes are on disk for this page_id, so
    // it must eventually be flushed for the allocation and its valid empty
    // TablePage header to be durable, as documented on create_table.
    bpm_->unpin_page(first_page_id, /*is_dirty=*/true);

    return result;
}

TableInfo* Catalog::get_table(const std::string& name) const {
    auto it = tables_.find(name);
    if (it == tables_.end()) {
        return nullptr;
    }
    return it->second.get();
}

TableInfo* Catalog::get_table(table_oid_t oid) const {
    auto it = table_oids_.find(oid);
    if (it == table_oids_.end()) {
        return nullptr;
    }
    return it->second;
}

void Catalog::drop_table(const std::string& name) {
    auto it = tables_.find(name);
    if (it == tables_.end()) {
        // WHY: dropping a table that does not exist leaves the Catalog in
        // the same observable state either way - silent no-op makes
        // drop_table idempotent, as documented in catalog.hpp.
        return;
    }

    // WHY: the oid must be read from the TableInfo BEFORE erasing it from
    // tables_ - erasing from tables_ destroys the TableInfo (via its
    // unique_ptr), and table_oids_ is keyed by table_oid_t, not by name, so
    // this is the only place that oid value is available.
    const table_oid_t oid = it->second->oid;

    table_oids_.erase(oid);
    tables_.erase(it);
}

/** @brief Creates a new B+Tree index. See catalog.hpp::Catalog::create_index for the full contract. */
IndexInfo* Catalog::create_index(
    const std::string& index_name,
    const std::string& table_name,
    const std::string& column_name,
    int leaf_max_size,
    int internal_max_size)
{
    // Failure mode 1: an empty index name can never be referenced from SQL or
    // by a future query executor - reject without changing any state.
    if (index_name.empty()) {
        MINIDB_WARN("Catalog::create_index: index_name is empty");
        return nullptr;
    }

    // Failure mode 2: the referenced table must already exist; an index on
    // a non-existent table would be orphaned and could never be used. Keep
    // the TableInfo* around (instead of discarding it) so the column-name
    // check below can inspect its schema without a second lookup.
    TableInfo* table_info = get_table(table_name);
    if (table_info == nullptr) {
        MINIDB_WARN("Catalog::create_index: table '{}' does not exist", table_name);
        return nullptr;
    }

    // Failure mode 3: index names must be unique across the whole Catalog,
    // analogous to the duplicate-table-name check in create_table.
    if (indexes_.count(index_name) > 0) {
        MINIDB_WARN("Catalog::create_index: index '{}' already exists", index_name);
        return nullptr;
    }

    // Failure mode 4: if a column_name was supplied, it must actually name a
    // column in the table's schema - otherwise the future Query Planner could
    // never match WHERE-clause predicates against this index correctly. An
    // empty column_name skips this check entirely (see column_name's
    // documentation in catalog.hpp for the backward-compatibility rationale).
    if (!column_name.empty()) {
        bool found = false;
        for (const Column& column : table_info->schema.columns) {
            if (column.name == column_name) {
                found = true;
                break;
            }
        }
        if (!found) {
            MINIDB_WARN("Catalog::create_index: table '{}' has no column named '{}'", table_name, column_name);
            return nullptr;
        }
    }

    // Construct the B+Tree that backs this index. The tree name matches the
    // index name so that any page-level diagnostics from the tree identify
    // the owning index clearly.
    auto tree = std::make_unique<BPlusTree<int64_t, RID, std::less<int64_t>>>(
        index_name, bpm_, std::less<int64_t>{}, leaf_max_size, internal_max_size);

    // WHY next_index_oid_ is only incremented here (success path): same
    // rationale as next_table_oid_ in create_table - failed calls must never
    // consume an oid value.
    const index_oid_t oid = next_index_oid_++;

    // Package all index metadata into an IndexInfo; the unique_ptr to the
    // BPlusTree is moved in so IndexInfo owns the tree's lifetime.
    auto info = std::make_unique<IndexInfo>();
    info->name        = index_name;
    info->table_name  = table_name;
    info->column_name = column_name;
    info->oid         = oid;
    info->index       = std::move(tree);

    // WHY raw pointer is captured before the move: std::move transfers
    // ownership of info into indexes_, so info.get() would be null afterward.
    // Capturing the raw pointer first keeps a valid non-owning alias for
    // index_oids_ and for the return value.
    IndexInfo* raw = info.get();
    indexes_[index_name] = std::move(info);
    index_oids_[oid]     = raw;

    return raw;
}

/** @brief Looks up an index by name. See catalog.hpp::Catalog::get_index for the full contract. */
IndexInfo* Catalog::get_index(const std::string& name) const {
    auto it = indexes_.find(name);
    if (it == indexes_.end()) {
        return nullptr;
    }
    return it->second.get();
}

/** @brief Looks up an index by object identifier. See catalog.hpp::Catalog::get_index for the full contract. */
IndexInfo* Catalog::get_index(index_oid_t oid) const {
    auto it = index_oids_.find(oid);
    if (it == index_oids_.end()) {
        return nullptr;
    }
    return it->second;
}

/** @brief Removes an index from the Catalog and destroys its BPlusTree. See catalog.hpp::Catalog::drop_index for the full contract. */
void Catalog::drop_index(const std::string& name) {
    auto it = indexes_.find(name);
    if (it == indexes_.end()) {
        // WHY: dropping an index that does not exist leaves the Catalog in
        // the same observable state either way - silent no-op makes
        // drop_index idempotent, mirroring the rationale for drop_table.
        return;
    }

    // WHY: the oid must be read from the IndexInfo BEFORE erasing it from
    // indexes_ - erasing destroys the IndexInfo (and its owned BPlusTree)
    // via the unique_ptr, after which the oid value is no longer accessible.
    const index_oid_t oid = it->second->oid;

    index_oids_.erase(oid);
    indexes_.erase(it);
}

/** @brief Returns all indexes built on the given table. See catalog.hpp::Catalog::get_table_indexes for the full contract. */
std::vector<IndexInfo*> Catalog::get_table_indexes(const std::string& table_name) const {
    // WHY a linear scan over indexes_ instead of a secondary table->indexes
    // map: index counts per table are expected to stay small (a handful at
    // most), and this method is for planning-time lookups rather than a
    // per-row hot path, so the simplicity of not maintaining a third map in
    // sync with create_index/drop_index outweighs the O(n) cost here.
    std::vector<IndexInfo*> result;
    for (const auto& [name, info] : indexes_) {
        if (info->table_name == table_name) {
            result.push_back(info.get());
        }
    }
    return result;
}

/** @brief Returns the names of every table currently in this Catalog. See catalog.hpp::Catalog::get_table_names for the full contract. */
std::vector<std::string> Catalog::get_table_names() const {
    std::vector<std::string> result;
    result.reserve(tables_.size());
    for (const auto& [name, info] : tables_) {
        result.push_back(name);
    }
    return result;
}

}  // namespace minidb
