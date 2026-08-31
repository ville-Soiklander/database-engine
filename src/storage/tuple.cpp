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
    // tuple_size() already includes the leading null_bitmap_bytes() prefix,
    // so this allocation has room for both the bitmap and every column's data.
    data_.resize(schema->tuple_size(), '\0');

    // Mark every NULL column's bit in the leading bitmap BEFORE serializing
    // any column data. WHY a separate pass rather than folding this into the
    // loop below: it keeps the "is this column NULL" decision and the
    // "write this column's bytes" decision independent, mirroring how
    // get_value() later checks the bitmap bit first, without ever looking at
    // the (possibly meaningless, for a NULL column) data bytes. data_ is
    // already zero-initialized above, so "not null" is simply the default
    // (bit left at 0) - only NULL columns need an explicit bit set here.
    for (uint32_t i = 0; i < schema->get_column_count(); ++i) {
        if (values[i].is_null()) {
            // WHY the unsigned round-trip: data_ holds plain `char`, which is
            // signed on the target platforms. Bit 7 of the mask (i % 8 == 7)
            // is value 128, which does not fit a signed char, so a direct
            // static_cast<char> is an implementation-defined conversion. This
            // bitmap is part of the on-disk tuple format, so the bit pattern
            // must be well defined, not merely "works in practice". Aliasing
            // the byte through unsigned char& is explicitly permitted by the
            // standard and refers to the exact same storage, so the OR happens
            // in a type where every bit pattern is defined and no conversion
            // occurs at all. The stored byte is bit-for-bit unchanged.
            auto& byte = reinterpret_cast<unsigned char&>(data_[i / 8]);
            byte |= static_cast<unsigned char>(1u << (i % 8));
        }
    }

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

    // Check the leading NULL bitmap FIRST. If this column's bit is set, its
    // data bytes were never written by a meaningful serialize_to() call (a
    // NULL Value's serialize_to() is a no-op) - so we must not attempt to
    // deserialize them, and instead return a fresh NULL Value directly.
    //
    // WHY the unsigned read: data_ holds signed `char`, so bit 7 of a bitmap
    // byte makes the value negative and the mask static_cast<char>(128) is an
    // implementation-defined conversion. Reading the byte as unsigned char
    // keeps every bit pattern well defined and matches exactly how the bit was
    // written in the constructor. This is a pure read - no stored byte changes.
    const auto bitmap_byte = static_cast<unsigned char>(data_[col_idx / 8]);
    if ((bitmap_byte & static_cast<unsigned char>(1u << (col_idx % 8))) != 0) {
        return Value();
    }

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

// from_raw(), get_length(), and get_data() are defined inline in tuple.hpp -
// see the WHY comment there for the library-dependency reason.

}  // namespace minidb
