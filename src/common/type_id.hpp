#pragma once

#include <cstdint>

/**
 * @file type_id.hpp
 * @brief Enumeration of all MiniDB column data types.
 *
 * This header is intentionally kept free of any catalog or schema
 * dependencies so that the storage layer (Value, Tuple, TablePage) can
 * include it without pulling in the full Catalog header and causing a
 * circular dependency.
 *
 * Serialized sizes (bytes on disk per column value):
 *
 * | TypeId    | Size (bytes)                                         |
 * |-----------|------------------------------------------------------|
 * | BOOLEAN   | 1                                                    |
 * | INTEGER   | 4                                                    |
 * | BIGINT    | 8                                                    |
 * | FLOAT     | 4                                                    |
 * | DOUBLE    | 8                                                    |
 * | VARCHAR   | Column::length (fixed-width, zero-padded)            |
 * | TIMESTAMP | 8                                                    |
 * | INVALID   | n/a (sentinel only — never stored on disk)           |
 */

namespace minidb {

/**
 * @brief Identifies the data type of a single column value.
 *
 * Used by Column (catalog layer), Value, and Tuple (storage layer) to
 * determine the on-disk layout and in-memory representation of each
 * column's data. The underlying type is @c uint8_t so that the enum
 * fits in a single byte when stored persistently.
 *
 * WHY: extracting TypeId from catalog.hpp into this standalone header
 * allows storage/value.hpp to depend only on type_id.hpp rather than
 * the full catalog.hpp, which would create a storage → catalog circular
 * dependency (catalog.hpp already depends on storage headers via
 * IndexInfo and BPlusTree).
 */
enum class TypeId : uint8_t {
    /**
     * A single true/false value.
     *
     * Serialized size: 1 byte (non-zero = true, zero = false).
     */
    BOOLEAN,

    /**
     * A 32-bit signed two's-complement integer.
     *
     * Serialized size: 4 bytes, native byte order (little-endian on x86).
     */
    INTEGER,

    /**
     * A 64-bit signed two's-complement integer.
     *
     * Serialized size: 8 bytes, native byte order.
     */
    BIGINT,

    /**
     * A 32-bit IEEE-754 single-precision floating-point value.
     *
     * Serialized size: 4 bytes, IEEE-754 binary32 format.
     */
    FLOAT,

    /**
     * A 64-bit IEEE-754 double-precision floating-point value.
     *
     * Serialized size: 8 bytes, IEEE-754 binary64 format.
     */
    DOUBLE,

    /**
     * A variable-length string, stored in a fixed-width column slot.
     *
     * Serialized size: exactly @c Column::length bytes (zero-padded if
     * the string value is shorter; trailing null bytes are trimmed on
     * read). No length prefix is stored in the slot, keeping the slot
     * layout uniform across all types.
     */
    VARCHAR,

    /**
     * A point-in-time value stored as a 64-bit integer.
     *
     * The exact encoding (e.g. microseconds since the Unix epoch) is
     * decided by the application layer. The Catalog and Table Heap treat
     * TIMESTAMP identically to BIGINT for layout purposes.
     *
     * Serialized size: 8 bytes, native byte order.
     */
    TIMESTAMP,

    /**
     * Sentinel for a default-constructed or uninitialized column/value.
     *
     * A TypeId::INVALID column must never appear in a Schema that is
     * stored in a TableInfo, and a TypeId::INVALID Value must never be
     * serialized to disk. It exists solely so that Column and Value
     * objects can have a well-defined default-constructed state.
     *
     * Serialized size: n/a (not stored on disk).
     */
    INVALID
};

}  // namespace minidb
