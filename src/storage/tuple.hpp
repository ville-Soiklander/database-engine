#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

#include "common/types.hpp"
#include "storage/value.hpp"

/**
 * @file tuple.hpp
 * @brief One serialized table row (tuple), stored as a contiguous byte array.
 *
 * A Tuple holds the raw bytes that represent one row on disk.  The Tuple
 * itself is schema-agnostic: it stores only the bytes; a Schema pointer must
 * be supplied whenever a typed Value is to be extracted or when constructing
 * a Tuple from a list of Values.
 *
 * WHY Schema is forward-declared rather than included: including
 * catalog/catalog.hpp here would create a storage→catalog circular dependency
 * (catalog.hpp already includes buffer/buffer_pool_manager.hpp and
 * index/b_plus_tree.hpp which may themselves reference storage types).
 * Forward-declaring Schema breaks the cycle; the .cpp implementations that
 * need the full Schema definition include catalog/catalog.hpp directly.
 */

namespace minidb {

/** Forward declaration — full definition is in catalog/catalog.hpp. */
struct Schema;

/**
 * @brief A single serialized table row.
 *
 * Internally, a Tuple is a std::vector<char> whose layout is determined by
 * the Schema: column @c i starts at byte @c schema->column_offset(i) and
 * occupies @c schema->get_column(i).fixed_length() bytes, matching the
 * format produced by Value::serialize_to().
 *
 * After a successful TableHeap::insert_tuple() call the @c rid member is
 * populated with the row's physical location so callers can build index
 * entries without a second lookup.
 */
class Tuple {
public:
    // -----------------------------------------------------------------------
    // Constructors
    // -----------------------------------------------------------------------

    /**
     * @brief Default constructor — produces an empty (zero-length) Tuple.
     *
     * An empty Tuple has get_length() == 0 and get_data() == nullptr.  It
     * is only useful as a placeholder to be populated by deserialize_from().
     */
    Tuple() = default;

    /**
     * @brief Constructs a Tuple by serializing a list of Values according to
     *        the given Schema.
     *
     * Allocates a zero-initialized buffer of schema->tuple_size() bytes
     * (which already includes schema->null_bitmap_bytes() leading bytes -
     * see its docs), then for every column whose Value::is_null() is true,
     * sets that column's bit in the leading bitmap; then iterates over
     * @p values in declaration order and calls Value::serialize_to() for
     * each column, writing into its slot at schema->column_offset(i)
     * (which already accounts for the bitmap prefix). A NULL value's
     * serialize_to() is a no-op (leaves its slot's already-zeroed bytes
     * untouched) - this is fine, since get_value() checks the bitmap
     * FIRST and never reads a NULL column's data bytes at all.
     *
     * @param values  One Value per column, in column declaration order.
     *                values.size() must equal schema->get_column_count().
     * @param schema  The Schema that describes the column layout for this
     *                row.  Must not be nullptr.  The Schema object must
     *                remain alive for the duration of the constructor call
     *                (it is not stored by the Tuple).
     *
     * @throws std::invalid_argument if values.size() !=
     *         schema->get_column_count().
     */
    Tuple(std::vector<Value> values, const Schema* schema);

    // -----------------------------------------------------------------------
    // Column access
    // -----------------------------------------------------------------------

    /**
     * @brief Deserializes and returns the value of column @p col_idx.
     *
     * First checks column @p col_idx's bit in the leading NULL bitmap
     * (byte `col_idx / 8`, bit `col_idx % 8`, within the first
     * schema->null_bitmap_bytes() bytes of data_ - see its docs). If set,
     * returns a default-constructed Value() (is_null() == true) WITHOUT
     * reading or interpreting data_[schema->column_offset(col_idx)] at
     * all - those bytes are not meaningful for a NULL column (a NULL
     * value's serialize_to() never wrote anything there). Otherwise reads
     * bytes from data_[schema->column_offset(col_idx)] using
     * Value::deserialize_from() with the column's TypeId and length, same
     * as before this bitmap existed.
     *
     * @param schema   The Schema used to compute column offset and type.
     *                 Must not be nullptr and must describe the same layout
     *                 that was used when this Tuple was serialized.
     * @param col_idx  Zero-based column index.  Must be less than
     *                 schema->get_column_count().
     *
     * @return A Value containing the deserialized column data, or a NULL
     *         Value (is_null() == true) if that column's bitmap bit is set.
     *
     * @throws std::out_of_range if col_idx >= schema->get_column_count().
     */
    Value get_value(const Schema* schema, uint32_t col_idx) const;

    // -----------------------------------------------------------------------
    // Serialization
    // -----------------------------------------------------------------------

    /**
     * @brief Copies this Tuple's raw bytes to an external byte buffer.
     *
     * Used by TablePage::insert_tuple() to write the Tuple into a page
     * frame without copying through an intermediate vector.
     *
     * @param storage  Destination byte buffer.  Must point to at least
     *                 get_length() bytes of writable memory.
     */
    void serialize_to(char* storage) const;

    /**
     * @brief Populates this Tuple's internal buffer from an external byte
     *        buffer.
     *
     * Resizes data_ to schema->tuple_size() and copies that many bytes from
     * @p storage.  Any previous content of data_ is discarded.
     *
     * @param storage  Source byte buffer produced by a prior serialize_to()
     *                 call (or by TablePage when reading a row from a page
     *                 frame).  Must point to at least schema->tuple_size()
     *                 readable bytes.
     * @param schema   The Schema that describes the row layout.  Used only
     *                 to determine how many bytes to read
     *                 (schema->tuple_size()).  Must not be nullptr.
     */
    void deserialize_from(const char* storage, const Schema* schema);

    /**
     * @brief Populates this Tuple's internal buffer from raw bytes of known size.
     *
     * Used by TablePage::get_tuple() where the Schema is not available at the
     * page layer.  Resizes data_ to @p size and copies that many bytes from
     * @p storage.  Any previous content of data_ is discarded.
     *
     * WHY a separate overload: TablePage operates below the Schema/Catalog
     * layer; it knows only the slot_size stored in the slot array.  Passing
     * a raw size avoids coupling TablePage to catalog/catalog.hpp.
     *
     * @param storage  Source byte buffer.  Must point to at least @p size
     *                 readable bytes.
     * @param size     Number of bytes to copy into data_.
     *
     * WHY defined inline here (not in tuple.cpp): TablePage calls this
     * method, get_length(), and get_data() to copy tuple bytes without any
     * Schema knowledge. Keeping these three Schema-free methods inline means
     * table_page.cpp's translation unit never references tuple.cpp's
     * compiled symbols (which themselves require linking catalog.cpp for
     * the Schema-dependent methods below) - this is what lets minidb_catalog
     * depend on TablePage (for Catalog::create_table's page initialization,
     * see catalog.cpp) without a circular library dependency between
     * minidb_catalog and minidb_table.
     */
    void from_raw(const char* storage, uint32_t size) {
        data_.resize(size);
        std::memcpy(data_.data(), storage, size);
    }

    // -----------------------------------------------------------------------
    // Size / data access
    // -----------------------------------------------------------------------

    /**
     * @brief Returns the byte length of this Tuple's serialized data.
     *
     * @return data_.size() cast to uint32_t.  Zero for a default-constructed
     *         Tuple.
     */
    uint32_t get_length() const {
        return static_cast<uint32_t>(data_.size());
    }

    /**
     * @brief Returns a pointer to the first byte of this Tuple's raw data.
     *
     * The pointer is valid for as long as this Tuple object is alive and
     * data_ is not modified.  Returns nullptr for a default-constructed
     * (empty) Tuple.
     *
     * @return Pointer to the internal byte array.
     */
    const char* get_data() const {
        return data_.empty() ? nullptr : data_.data();
    }

    // -----------------------------------------------------------------------
    // Physical location
    // -----------------------------------------------------------------------

    /**
     * @brief The row's physical location in the heap file.
     *
     * Set by TableHeap::insert_tuple() after a successful insert.
     * Default-initialized to {INVALID_PAGE_ID, 0}; callers must not
     * use this field before a successful insert_tuple() call populates it.
     */
    RID rid{INVALID_PAGE_ID, 0};

private:
    /**
     * Raw serialized bytes of this row.
     *
     * Layout is determined by the Schema: byte range
     * [column_offset(i), column_offset(i) + column.fixed_length()) holds
     * column i's data in the format produced by Value::serialize_to().
     */
    std::vector<char> data_;
};

}  // namespace minidb
