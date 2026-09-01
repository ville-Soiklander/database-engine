#include "catalog/catalog.hpp"

#include <cstring>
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

namespace {

// ---------------------------------------------------------------------------
// On-disk table/index-metadata serialization helpers (anonymous namespace:
// these are implementation details private to this translation unit, shared
// between persist_catalog() and load_catalog() so the byte layout is defined
// in exactly one place and cannot drift between the write side and the read
// side).
//
// Every serialized entry (table or index) is prefixed with a single tag byte
// so that load_catalog()'s single sequential read pass over the page chain
// can tell the two kinds of blob apart without needing a separate count per
// kind in the page header - the packing loop in persist_catalog() does not
// care what is inside a blob, only its total byte size, so mixing both kinds
// into one flat "entries" list works unchanged.
//
//   tag             (uint8_t) - kTableEntryTag or kIndexEntryTag
//
// Byte layout of one serialized table entry, following the tag byte (see
// catalog.hpp's "Table metadata persistence" docs for the page-level
// chaining this is packed into):
//
//   oid             (uint32_t)
//   first_page_id   (int32_t / page_id_t)
//   name_len        (uint32_t) + name_len raw chars (no null terminator)
//   column_count    (uint32_t)
//   column_count * {
//     col_name_len  (uint32_t) + col_name_len raw chars
//     type          (uint8_t)  - raw TypeId enum value
//     length        (uint32_t) - Column::length (0 for non-VARCHAR)
//     nullable      (uint8_t)  - 0 or 1
//     primary_key   (uint8_t)  - 0 or 1
//   }
//
// Byte layout of one serialized index entry, following the tag byte (see
// catalog.hpp's "Index metadata persistence" docs):
//
//   oid                 (uint32_t)
//   name_len + name bytes        (length-prefixed string)
//   table_name_len + table_name bytes
//   column_name_len + column_name bytes (may be zero-length)
//   leaf_max_size       (int32_t)
//   internal_max_size   (int32_t)
//   root_page_id        (int32_t) - the tree's CURRENT root page_id at the
//                                   time persist_catalog() was called, read
//                                   fresh via BPlusTree::get_root_page_id()
//                                   (never cached, since it changes as the
//                                   tree grows)
// ---------------------------------------------------------------------------

/** @brief Tag byte identifying a serialized table entry (see layout above). */
constexpr char kTableEntryTag = 0x00;

/** @brief Tag byte identifying a serialized index entry (see layout above). */
constexpr char kIndexEntryTag = 0x01;

/**
 * @brief Appends a length-prefixed string to a byte buffer.
 *
 * WHY length-prefixed rather than null-terminated: table/column names are
 * arbitrary user-supplied strings and must round-trip exactly, including any
 * embedded byte values - a length prefix avoids ever having to worry about
 * an embedded '\0' truncating the stored name.
 *
 * @param buf The buffer to append to. Grown via repeated `push_back`.
 * @param str The string to serialize.
 */
void append_string(std::vector<char>& buf, const std::string& str) {
    const uint32_t len = static_cast<uint32_t>(str.size());
    const char* len_bytes = reinterpret_cast<const char*>(&len);
    buf.insert(buf.end(), len_bytes, len_bytes + sizeof(uint32_t));
    buf.insert(buf.end(), str.data(), str.data() + str.size());
}

/**
 * @brief Appends one serialized `Column` to a byte buffer.
 *
 * Layout: see the file-level comment above. `type` is written as its raw
 * `uint8_t` underlying value (TypeId is `enum class TypeId : uint8_t`).
 *
 * @param buf The buffer to append to.
 * @param column The column to serialize.
 */
void append_column(std::vector<char>& buf, const Column& column) {
    append_string(buf, column.name);

    const uint8_t type_byte = static_cast<uint8_t>(column.type);
    buf.push_back(static_cast<char>(type_byte));

    const uint32_t length = column.length;
    const char* length_bytes = reinterpret_cast<const char*>(&length);
    buf.insert(buf.end(), length_bytes, length_bytes + sizeof(uint32_t));

    buf.push_back(static_cast<char>(column.nullable ? 1 : 0));
    buf.push_back(static_cast<char>(column.primary_key ? 1 : 0));
}

/**
 * @brief Serializes one complete table entry (oid, first_page_id, name,
 *        schema) into a standalone byte blob.
 *
 * Returning a self-contained `std::vector<char>` per table (rather than
 * appending directly into one shared flat buffer) is what lets
 * `persist_catalog()` pack whole entries onto successive pages without ever
 * having to split a table's entry mid-way through by raw byte position -
 * each blob's size is known up front via `.size()`.
 *
 * @param info The table to serialize.
 * @return The table's serialized bytes, in the format documented above.
 */
std::vector<char> serialize_table_entry(const TableInfo& info) {
    std::vector<char> entry;

    // Tag byte first, so load_catalog() can branch on entry kind before
    // reading any further bytes - see the file-level layout comment above.
    entry.push_back(kTableEntryTag);

    const uint32_t oid = info.oid;
    const char* oid_bytes = reinterpret_cast<const char*>(&oid);
    entry.insert(entry.end(), oid_bytes, oid_bytes + sizeof(uint32_t));

    const int32_t first_page_id = info.first_page_id;
    const char* fpid_bytes = reinterpret_cast<const char*>(&first_page_id);
    entry.insert(entry.end(), fpid_bytes, fpid_bytes + sizeof(int32_t));

    append_string(entry, info.name);

    const uint32_t column_count = info.schema.get_column_count();
    const char* count_bytes = reinterpret_cast<const char*>(&column_count);
    entry.insert(entry.end(), count_bytes, count_bytes + sizeof(uint32_t));

    for (uint32_t i = 0; i < column_count; ++i) {
        append_column(entry, info.schema.get_column(i));
    }

    return entry;
}

/**
 * @brief Serializes one complete index entry (oid, name, table_name,
 *        column_name, leaf_max_size, internal_max_size, current root
 *        page_id) into a standalone byte blob.
 *
 * Mirrors serialize_table_entry()'s style: a self-contained blob whose size
 * is known up front via `.size()`, so persist_catalog()'s packing loop can
 * treat it identically to a table entry.
 *
 * WHY root_page_id is read fresh here (via `index->get_root_page_id()`)
 * rather than being cached anywhere on `IndexInfo`: it is the one field that
 * changes over the index's lifetime as the tree grows and splits, so the
 * only correct value to persist is whatever the live `BPlusTree` reports at
 * the moment of this particular `persist_catalog()` call.
 *
 * @param info The index to serialize.
 * @return The index's serialized bytes, in the format documented above.
 */
std::vector<char> serialize_index_entry(const IndexInfo& info) {
    std::vector<char> entry;

    // Tag byte first - see the file-level layout comment above.
    entry.push_back(kIndexEntryTag);

    const uint32_t oid = info.oid;
    const char* oid_bytes = reinterpret_cast<const char*>(&oid);
    entry.insert(entry.end(), oid_bytes, oid_bytes + sizeof(uint32_t));

    append_string(entry, info.name);
    append_string(entry, info.table_name);
    append_string(entry, info.column_name);

    const int32_t leaf_max_size = info.leaf_max_size;
    const char* leaf_bytes = reinterpret_cast<const char*>(&leaf_max_size);
    entry.insert(entry.end(), leaf_bytes, leaf_bytes + sizeof(int32_t));

    const int32_t internal_max_size = info.internal_max_size;
    const char* internal_bytes = reinterpret_cast<const char*>(&internal_max_size);
    entry.insert(entry.end(), internal_bytes, internal_bytes + sizeof(int32_t));

    // Read the tree's CURRENT root page_id at serialization time - this is
    // the one field whose correct value can only be known by asking the
    // live BPlusTree, not by reading any cached IndexInfo field.
    const int32_t root_page_id = info.index->get_root_page_id();
    const char* root_bytes = reinterpret_cast<const char*>(&root_page_id);
    entry.insert(entry.end(), root_bytes, root_bytes + sizeof(int32_t));

    return entry;
}

/**
 * @brief Reads a length-prefixed string out of a page's raw bytes.
 *
 * Mirror image of `append_string()`. Advances `offset` past the bytes it
 * consumed (the length prefix plus the string's own bytes), so callers can
 * chain multiple `read_string`/field reads in sequence.
 *
 * @param data Pointer to the page's raw byte buffer (`Page::data`).
 * @param offset In/out byte offset within `data` to read from; advanced past
 *        the consumed bytes on return.
 * @return The deserialized string.
 */
std::string read_string(const char* data, uint32_t* offset) {
    uint32_t len = 0;
    std::memcpy(&len, data + *offset, sizeof(uint32_t));
    *offset += sizeof(uint32_t);

    std::string result(data + *offset, len);
    *offset += len;
    return result;
}

}  // namespace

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
        // WHY NOLINT: DOUBLE and TIMESTAMP genuinely have the same on-disk
        // width (8 bytes) but are distinct types listed explicitly so this
        // size table stays a readable one-line-per-type mapping. Merging them
        // via fall-through would misleadingly imply they are the same type,
        // unlike the INT/INTEGER keyword synonyms in the parser.
        // NOLINTNEXTLINE(bugprone-branch-clone)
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

uint32_t Schema::null_bitmap_bytes() const {
    // One bit per column, rounded up to the nearest whole byte. Returns 0
    // for an empty columns vector (ceil(0/8) == 0), matching tuple_size()'s
    // existing 0-for-empty behavior.
    return (static_cast<uint32_t>(columns.size()) + 7) / 8;
}

uint32_t Schema::tuple_size() const {
    // Start with the leading NULL bitmap's byte size, then add every
    // column's fixed_length(). Returns 0 for an empty columns vector
    // (null_bitmap_bytes() is also 0 in that case).
    uint32_t total = null_bitmap_bytes();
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

    // Column data starts after the leading NULL bitmap; the offset of
    // column col_idx is the bitmap size plus the sum of fixed_length() over
    // all columns strictly before it.
    uint32_t offset = null_bitmap_bytes();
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

Catalog::Catalog(BufferPoolManager* bpm) : tables_(), table_oids_(), next_table_oid_(0), bpm_(bpm) {
    // WHY <= 1 means "brand-new file": page 0 is always the DiskManager meta
    // page. If that is the only page that exists yet, this constructor call
    // is the very first thing to allocate a page on this BufferPoolManager -
    // see the class-level "Table metadata persistence" docs for the
    // invariant this relies on (Catalog must be constructed, and therefore
    // must initialize page 1, before any table/index is created).
    if (bpm_->get_num_pages() <= 1) {
        initialize_empty_catalog();
    } else {
        load_catalog();
    }
}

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
    // Flush immediately so this page's header survives a crash before any
    // later flush - see RecoveryManager's docs on why table-row redo
    // depends on this.
    bpm_->flush_page(first_page_id);

    // Persist the new table-set to the on-disk system catalog (page 1+) so
    // that a future process restart (and RecoveryManager::recover(), which
    // depends on the Catalog already knowing about this table) sees it. Only
    // reached on the success path - none of the failure modes above change
    // tables_, so none of them should rewrite the on-disk catalog.
    persist_catalog();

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

    // Rewrite the on-disk system catalog now that tables_ no longer contains
    // this table - only reached when a table actually existed and was
    // removed (the early return above handles the no-op case).
    persist_catalog();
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
    info->name              = index_name;
    info->table_name        = table_name;
    info->column_name       = column_name;
    info->oid               = oid;
    info->leaf_max_size     = leaf_max_size;
    info->internal_max_size = internal_max_size;
    info->index             = std::move(tree);

    // WHY raw pointer is captured before the move: std::move transfers
    // ownership of info into indexes_, so info.get() would be null afterward.
    // Capturing the raw pointer first keeps a valid non-owning alias for
    // index_oids_ and for the return value.
    IndexInfo* raw = info.get();
    indexes_[index_name] = std::move(info);
    index_oids_[oid]     = raw;

    // Persist the new index-set (and the table-set, rewritten alongside it)
    // to the on-disk system catalog so that a future restart sees this
    // index - mirrors create_table()'s identical persist-on-success call.
    persist_catalog();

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

    // Rewrite the on-disk system catalog now that indexes_ no longer
    // contains this index - only reached when an index actually existed and
    // was removed (the early return above handles the no-op case), mirroring
    // drop_table()'s identical persist-on-success call.
    persist_catalog();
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

/**
 * @brief Loads every table's metadata from the on-disk system catalog. See
 *        catalog.hpp::Catalog::load_catalog for the full contract.
 */
void Catalog::load_catalog() {
    // Tracks the highest oid seen across every loaded table/index, so that
    // next_table_oid_/next_index_oid_ can each be set to one past their own
    // maximum after the full load - this guarantees the next
    // create_table()/create_index() call assigns a fresh oid that was never
    // used by any table/index that existed before this restart.
    bool any_table_loaded = false;
    table_oid_t max_table_oid = 0;
    bool any_index_loaded = false;
    index_oid_t max_index_oid = 0;

    page_id_t page_id = kCatalogPageId;

    while (true) {
        Page* page = bpm_->fetch_page(page_id);
        const char* data = page->data;
        uint32_t offset = 0;

        int32_t next_page_id = 0;
        std::memcpy(&next_page_id, data + offset, sizeof(int32_t));
        offset += sizeof(int32_t);

        // Renamed from "table_count_on_this_page" now that this field counts
        // BOTH table and index entries on this page - the tag byte at the
        // start of each entry (read below) is what distinguishes the two
        // kinds, not separate per-kind counters.
        uint32_t entry_count_on_this_page = 0;
        std::memcpy(&entry_count_on_this_page, data + offset, sizeof(uint32_t));
        offset += sizeof(uint32_t);

        for (uint32_t i = 0; i < entry_count_on_this_page; ++i) {
            // Read the tag byte first to determine which of the two entry
            // formats follows - see the file-level layout comment near
            // serialize_table_entry()/serialize_index_entry() above.
            uint8_t tag_byte = 0;
            std::memcpy(&tag_byte, data + offset, sizeof(uint8_t));
            offset += sizeof(uint8_t);

            if (tag_byte == static_cast<uint8_t>(kTableEntryTag)) {
                uint32_t oid = 0;
                std::memcpy(&oid, data + offset, sizeof(uint32_t));
                offset += sizeof(uint32_t);

                int32_t first_page_id = 0;
                std::memcpy(&first_page_id, data + offset, sizeof(int32_t));
                offset += sizeof(int32_t);

                const std::string name = read_string(data, &offset);

                uint32_t column_count = 0;
                std::memcpy(&column_count, data + offset, sizeof(uint32_t));
                offset += sizeof(uint32_t);

                std::vector<Column> columns;
                columns.reserve(column_count);
                for (uint32_t c = 0; c < column_count; ++c) {
                    const std::string col_name = read_string(data, &offset);

                    uint8_t type_byte = 0;
                    std::memcpy(&type_byte, data + offset, sizeof(uint8_t));
                    offset += sizeof(uint8_t);
                    const TypeId type = static_cast<TypeId>(type_byte);

                    uint32_t length = 0;
                    std::memcpy(&length, data + offset, sizeof(uint32_t));
                    offset += sizeof(uint32_t);

                    uint8_t nullable_byte = 0;
                    std::memcpy(&nullable_byte, data + offset, sizeof(uint8_t));
                    offset += sizeof(uint8_t);

                    uint8_t primary_key_byte = 0;
                    std::memcpy(&primary_key_byte, data + offset, sizeof(uint8_t));
                    offset += sizeof(uint8_t);

                    const bool nullable = (nullable_byte != 0);
                    const bool primary_key = (primary_key_byte != 0);

                    // WHY the explicit type-read drives constructor choice
                    // rather than re-deriving it: VARCHAR is the only TypeId
                    // whose Column constructor signature differs (it takes
                    // `length` instead of `type`), so the on-disk `type` byte
                    // must be branched on directly to reconstruct the Column
                    // exactly as it was serialized.
                    if (type == TypeId::VARCHAR) {
                        columns.emplace_back(col_name, length, nullable, primary_key);
                    } else {
                        columns.emplace_back(col_name, type, nullable, primary_key);
                    }
                }

                // TableInfo has no user-declared constructor (an aggregate),
                // so brace-initialization in declared field order
                // (name, schema, first_page_id, oid) constructs it directly.
                auto table_info = std::make_unique<TableInfo>(TableInfo{
                    name, Schema(std::move(columns)), first_page_id, oid});
                TableInfo* raw = table_info.get();

                tables_[name] = std::move(table_info);
                table_oids_[oid] = raw;

                if (!any_table_loaded || oid > max_table_oid) {
                    max_table_oid = oid;
                    any_table_loaded = true;
                }
            } else {
                // tag_byte == kIndexEntryTag. By the time any index entry is
                // read, every table has already been loaded above (see this
                // class's "table section first" persist_catalog() ordering
                // contract), so table_name lookups below are always safe.
                uint32_t oid = 0;
                std::memcpy(&oid, data + offset, sizeof(uint32_t));
                offset += sizeof(uint32_t);

                const std::string name = read_string(data, &offset);
                const std::string table_name = read_string(data, &offset);
                const std::string column_name = read_string(data, &offset);

                int32_t leaf_max_size = 0;
                std::memcpy(&leaf_max_size, data + offset, sizeof(int32_t));
                offset += sizeof(int32_t);

                int32_t internal_max_size = 0;
                std::memcpy(&internal_max_size, data + offset, sizeof(int32_t));
                offset += sizeof(int32_t);

                int32_t root_page_id = 0;
                std::memcpy(&root_page_id, data + offset, sizeof(int32_t));
                offset += sizeof(int32_t);

                // Reopen the tree handle against its already-durable pages:
                // passing the persisted root_page_id as the trailing
                // existing_root_page_id constructor argument means no new
                // leaf/internal page is allocated - the existing on-disk
                // pages are reused as-is.
                auto tree = std::make_unique<BPlusTree<int64_t, RID, std::less<int64_t>>>(
                    name, bpm_, std::less<int64_t>{}, leaf_max_size, internal_max_size,
                    root_page_id);

                auto index_info = std::make_unique<IndexInfo>();
                index_info->name              = name;
                index_info->table_name        = table_name;
                index_info->column_name       = column_name;
                index_info->oid               = oid;
                index_info->leaf_max_size     = leaf_max_size;
                index_info->internal_max_size = internal_max_size;
                index_info->index             = std::move(tree);

                IndexInfo* raw = index_info.get();
                indexes_[name] = std::move(index_info);
                index_oids_[oid] = raw;

                if (!any_index_loaded || oid > max_index_oid) {
                    max_index_oid = oid;
                    any_index_loaded = true;
                }
            }
        }

        // Load never modifies the page - unpin as clean.
        bpm_->unpin_page(page_id, /*is_dirty=*/false);

        if (next_page_id == INVALID_PAGE_ID) {
            break;
        }
        page_id = next_page_id;
    }

    // The next table/index created after a restart must receive an oid that
    // was never used by any table/index loaded above - one past the maximum
    // seen, or 0 if none of that kind was loaded at all (a freshly-emptied
    // or never-populated catalog).
    next_table_oid_ = any_table_loaded ? (max_table_oid + 1) : 0;
    next_index_oid_ = any_index_loaded ? (max_index_oid + 1) : 0;
}

/**
 * @brief Serializes every table in tables_ and rewrites the on-disk system
 *        catalog. See catalog.hpp::Catalog::persist_catalog for the full
 *        contract.
 */
void Catalog::persist_catalog() {
    // Step 1: serialize every table into its own self-contained byte blob,
    // followed by every index. Keeping each entry's bytes as a separate
    // vector (rather than one flat buffer) is what lets the packing loop
    // below place whole entries onto pages without ever splitting one
    // mid-way through by raw byte offset.
    //
    // WHY tables MUST be pushed before indexes: load_catalog() reads entries
    // in a single sequential pass over the page chain and reconstructs each
    // index's BPlusTree as soon as its entry is read - an index entry's
    // table_name must already be resolvable in tables_ by that point. Pushing
    // every table entry first guarantees this ordering invariant holds
    // regardless of how the packing loop below later distributes entries
    // across pages.
    std::vector<std::vector<char>> entries;
    entries.reserve(tables_.size() + indexes_.size());
    for (const auto& [name, info] : tables_) {
        entries.push_back(serialize_table_entry(*info));
    }
    for (const auto& [name, info] : indexes_) {
        entries.push_back(serialize_index_entry(*info));
    }

    // Bytes available for table entries on one page, after reserving space
    // for this catalog page's own header (next_page_id + table_count).
    constexpr uint32_t kPageHeaderSize = sizeof(int32_t) + sizeof(uint32_t);
    constexpr uint32_t kAvailablePerPage =
        static_cast<uint32_t>(PAGE_SIZE) - kPageHeaderSize;

    // Step 2: greedily pack whole entry blobs into successive pages. Each
    // element of page_entry_indices is the list of indices (into `entries`)
    // assigned to that page, in order.
    std::vector<std::vector<size_t>> page_entry_indices;
    page_entry_indices.emplace_back();
    uint32_t current_page_bytes = 0;

    for (size_t i = 0; i < entries.size(); ++i) {
        const uint32_t entry_size = static_cast<uint32_t>(entries[i].size());

        // If this entry does not fit in the current page's remaining space,
        // start a new page for it - a table entry is never split across two
        // pages. (An entry larger than an entire page's available space
        // cannot happen in practice given kMaxVarcharLength's bound on
        // column length relative to PAGE_SIZE, but even then this loop
        // simply gives that entry its own, overflowing page rather than
        // corrupting the format.)
        if (!page_entry_indices.back().empty() &&
            current_page_bytes + entry_size > kAvailablePerPage) {
            page_entry_indices.emplace_back();
            current_page_bytes = 0;
        }

        page_entry_indices.back().push_back(i);
        current_page_bytes += entry_size;
    }

    // Step 3: write each page in the chain. kCatalogPageId always already
    // exists (it is allocated once, either by initialize_empty_catalog() at
    // construction time or by an earlier persist_catalog() call), so it is
    // always fetched, never newly allocated. Any further pages needed this
    // call may either already exist (a previously-chained page from an
    // earlier, larger persist_catalog() call) or need fresh allocation.
    const size_t num_pages_needed = page_entry_indices.size();

    // WHY "is_freshly_allocated" must be tracked explicitly rather than
    // inferred by reading a page's existing next_page_id bytes: a page
    // obtained via bpm_->new_page() has its data zero-filled (see
    // BufferPoolManager::new_page()), so a freshly allocated page's first
    // 4 bytes read back as int32_t 0 - NOT INVALID_PAGE_ID (-1). Page_id 0
    // happens to be the disk meta page, so naively trusting those
    // zero-filled bytes as "this page already chains to page 0" would be
    // both wrong and dangerous (page 0 must never be touched here). Only a
    // page that was genuinely written by a *previous* persist_catalog()
    // call (i.e. kCatalogPageId itself, or a page reached by following a
    // chain read from such a previously-written page) has trustworthy
    // header bytes to read back.
    page_id_t current_page_id = kCatalogPageId;
    bool current_page_is_fresh = false;  // kCatalogPageId always pre-exists.

    for (size_t p = 0; p < num_pages_needed; ++p) {
        Page* page = bpm_->fetch_page(current_page_id);
        char* data = page->data;
        uint32_t offset = 0;

        const bool has_next_page = (p + 1 < num_pages_needed);
        page_id_t next_page_id_to_use = INVALID_PAGE_ID;
        bool next_page_is_fresh = false;

        if (has_next_page) {
            // Reuse the next already-chained page_id if the CURRENT page's
            // on-disk bytes are trustworthy (i.e. it is not itself a page
            // we just allocated this call, whose bytes are zero-filled
            // garbage, not a real header) and that chain actually points
            // somewhere. Otherwise allocate a brand-new page now so we know
            // its page_id to write into this page's next_page_id field.
            int32_t existing_next = INVALID_PAGE_ID;
            if (!current_page_is_fresh) {
                std::memcpy(&existing_next, data, sizeof(int32_t));
            }

            if (existing_next != INVALID_PAGE_ID) {
                next_page_id_to_use = existing_next;
            } else {
                Page* new_pg = bpm_->new_page();
                // WHY no null-check here: persist_catalog() is only called
                // after create_table()/drop_table() already successfully
                // mutated tables_ - by that point the caller has already
                // proven the buffer pool has spare capacity (create_table's
                // own new_page() call for the table's first heap page just
                // succeeded), and a catalog with N tables needs at most a
                // handful of pages, several orders of magnitude less than
                // the page churn a real workload would already be driving.
                next_page_id_to_use = new_pg->page_id;
                next_page_is_fresh = true;
                bpm_->unpin_page(next_page_id_to_use, /*is_dirty=*/false);
            }
        }

        const int32_t next_page_id_to_write =
            has_next_page ? next_page_id_to_use : INVALID_PAGE_ID;
        std::memcpy(data + offset, &next_page_id_to_write, sizeof(int32_t));
        offset += sizeof(int32_t);

        const uint32_t entry_count_on_this_page =
            static_cast<uint32_t>(page_entry_indices[p].size());
        std::memcpy(data + offset, &entry_count_on_this_page, sizeof(uint32_t));
        offset += sizeof(uint32_t);

        for (size_t idx : page_entry_indices[p]) {
            const std::vector<char>& entry = entries[idx];
            std::memcpy(data + offset, entry.data(), entry.size());
            offset += static_cast<uint32_t>(entry.size());
        }

        bpm_->unpin_page(current_page_id, /*is_dirty=*/true);

        if (has_next_page) {
            current_page_id = next_page_id_to_use;
            current_page_is_fresh = next_page_is_fresh;
        }
    }

    // NOTE: if this call needed fewer pages than a previous persist_catalog()
    // call chained, any now-orphaned trailing page is left untouched on
    // disk. The last page written above always has next_page_id ==
    // INVALID_PAGE_ID, so load_catalog() will never follow the chain that
    // far and will never read that stale page's leftover content - see the
    // class-level "Table metadata persistence" docs' shrinking edge case.
}

/** @brief Re-serializes every table's and index's current metadata to disk. See catalog.hpp::Catalog::persist_metadata for the full contract. */
void Catalog::persist_metadata() {
    persist_catalog();
}

/**
 * @brief Writes an empty (zero-table) system catalog. See
 *        catalog.hpp::Catalog::initialize_empty_catalog for the full
 *        contract.
 */
void Catalog::initialize_empty_catalog() {
    // tables_ and indexes_ are both still empty at construction time, so
    // persist_catalog()'s general packing logic naturally produces exactly
    // one page (zero entries to pack still yields one page_entry_indices
    // group, the initial empty one) with entry_count_on_this_page = 0 and
    // next_page_id = INVALID_PAGE_ID - i.e. fetch_page(kCatalogPageId) here
    // requires that page to already exist. Since page 1 has never been
    // allocated yet on a brand-new file, allocate it explicitly first.
    Page* page = bpm_->new_page();
    bpm_->unpin_page(page->page_id, /*is_dirty=*/false);

    persist_catalog();
}

}  // namespace minidb
