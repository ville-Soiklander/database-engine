/**
 * @file tuple.cpp
 * @brief Implementation of the Tuple class — a serialized table row.
 *
 * A Tuple stores a contiguous byte array whose layout is defined by a Schema.
 * This file implements construction from typed Values, per-column deserialization,
 * raw byte I/O and size/data accessors.
 *
 * WHY catalog/catalog.hpp is included here (not in tuple.hpp): tuple.hpp
 * only forward-declares Schema to avoid a storage→catalog circular dependency.
 * The full definition is needed only in this .cpp where Schema methods are
 * actually called.
 */

#include "storage/tuple.hpp"

#include <cstring>
#include <stdexcept>

#include "catalog/catalog.hpp"

namespace minidb {

// ---------------------------------------------------------------------------
// Constructors
// ---------------------------------------------------------------------------

Tuple::Tuple(std::vector<Value> values, const Schema* schema) {
    // Validate that the caller supplied exactly one Value per column so that
    // the fixed-offset serialization below produces a correctly sized tuple.
    if (values.size() != static_cast<size_t>(schema->get_column_count())) {
        throw std::invalid_argument(
            "Tuple::Tuple: values.size() does not match schema column count");
    }

    // Allocate the tuple buffer and zero-initialise it so that NULL values
    // (whose serialize_to() is a no-op) leave clean zero bytes in the slot.
    data_.resize(schema->tuple_size(), '\0');

    // Serialize each column value into its fixed-width slot.
    for (uint32_t i = 0; i < schema->get_column_count(); ++i) {
        const Column& col = schema->get_column(i);
        values[i].serialize_to(data_.data() + schema->column_offset(i),
                               col.fixed_length());
    }
}

// ---------------------------------------------------------------------------
// Column access
// ---------------------------------------------------------------------------

Value Tuple::get_value(const Schema* schema, uint32_t col_idx) const {
    // get_column() throws std::out_of_range when col_idx is out of bounds,
    // satisfying the documented contract without a separate check here.
    const Column& col = schema->get_column(col_idx);
    return Value::deserialize_from(
        data_.data() + schema->column_offset(col_idx),
        col.type,
        col.fixed_length());
}

// ---------------------------------------------------------------------------
// Serialization
// ---------------------------------------------------------------------------

void Tuple::serialize_to(char* storage) const {
    std::memcpy(storage, data_.data(), data_.size());
}

void Tuple::deserialize_from(const char* storage, const Schema* schema) {
    data_.resize(schema->tuple_size());
    std::memcpy(data_.data(), storage, data_.size());
}

void Tuple::from_raw(const char* storage, uint32_t size) {
    // WHY separate overload: the TablePage layer operates below the Catalog
    // and therefore does not have access to a Schema; it only knows the raw
    // byte count of the slot.  This overload lets TablePage copy the tuple
    // bytes without coupling itself to catalog/catalog.hpp.
    data_.resize(size);
    std::memcpy(data_.data(), storage, size);
}

// ---------------------------------------------------------------------------
// Size / data access
// ---------------------------------------------------------------------------

uint32_t Tuple::get_length() const {
    return static_cast<uint32_t>(data_.size());
}

const char* Tuple::get_data() const {
    return data_.empty() ? nullptr : data_.data();
}

}  // namespace minidb
