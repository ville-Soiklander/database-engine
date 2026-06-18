#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <variant>

#include "common/type_id.hpp"

/**
 * @file value.hpp
 * @brief In-memory representation of a single column value of any MiniDB type.
 *
 * A Value wraps one column value together with its runtime type tag and a
 * null flag, so the rest of the system never has to carry raw bytes with a
 * separate type descriptor.  Value objects are created by the SQL layer or
 * deserialized from a Tuple; they are serialized back to raw bytes when a
 * Tuple is written to a TablePage.
 */

namespace minidb {

/**
 * @brief In-memory representation of a single typed column value.
 *
 * A Value owns its data and can represent any MiniDB type (BOOLEAN, INTEGER,
 * BIGINT, FLOAT, DOUBLE, VARCHAR, TIMESTAMP) as well as a SQL NULL (type
 * INVALID, is_null == true).
 *
 * WHY std::variant: using a discriminated union avoids the overhead of a
 * virtual dispatch hierarchy while still keeping strong type safety.  The
 * type tag (type_id_) and the null flag (is_null_) are stored separately so
 * that a NULL value of a known type can be represented correctly
 * (type != INVALID, is_null == true), which is required by the SQL NULL
 * semantics (SELECT col FROM t WHERE col IS NULL must know the column type).
 */
class Value {
public:
    // -----------------------------------------------------------------------
    // Constructors
    // -----------------------------------------------------------------------

    /**
     * @brief Constructs a NULL value with type INVALID.
     *
     * @return A Value where is_null() == true and get_type_id() == TypeId::INVALID.
     */
    Value();

    /**
     * @brief Constructs a BOOLEAN value.
     *
     * @param val The boolean data (true or false).
     */
    explicit Value(bool val);

    /**
     * @brief Constructs an INTEGER value (32-bit signed integer).
     *
     * @param val The integer data.
     */
    explicit Value(int32_t val);

    /**
     * @brief Constructs a BIGINT or TIMESTAMP value (64-bit signed integer).
     *
     * BIGINT and TIMESTAMP share the same 8-byte on-disk representation; the
     * caller supplies @p tid to disambiguate which semantic type is intended.
     *
     * @param val The 64-bit integer data.
     * @param tid Must be TypeId::BIGINT or TypeId::TIMESTAMP.
     *
     * @throws std::invalid_argument if @p tid is neither TypeId::BIGINT nor
     *         TypeId::TIMESTAMP.
     */
    explicit Value(int64_t val, TypeId tid = TypeId::BIGINT);

    /**
     * @brief Constructs a FLOAT value (32-bit IEEE-754).
     *
     * @param val The single-precision floating-point data.
     */
    explicit Value(float val);

    /**
     * @brief Constructs a DOUBLE value (64-bit IEEE-754).
     *
     * @param val The double-precision floating-point data.
     */
    explicit Value(double val);

    /**
     * @brief Constructs a VARCHAR value.
     *
     * The string is stored as-is in memory; it is zero-padded or truncated
     * only when serialized to disk via serialize_to().
     *
     * @param val The string data.
     */
    explicit Value(std::string val);

    // -----------------------------------------------------------------------
    // Type and null inspection
    // -----------------------------------------------------------------------

    /**
     * @brief Returns the TypeId of this value.
     *
     * @return TypeId::INVALID for a default-constructed NULL Value, or the
     *         type supplied to the constructor for any other Value.
     */
    TypeId get_type_id() const;

    /**
     * @brief Returns whether this value is SQL NULL.
     *
     * @return true if the value is NULL (constructed via Value()), false
     *         otherwise.
     */
    bool is_null() const;

    // -----------------------------------------------------------------------
    // Typed accessors
    // -----------------------------------------------------------------------

    /**
     * @brief Returns the BOOLEAN data.
     *
     * @return The stored bool value.
     *
     * @throws std::logic_error if is_null() or get_type_id() != TypeId::BOOLEAN.
     */
    bool get_boolean() const;

    /**
     * @brief Returns the INTEGER data.
     *
     * @return The stored int32_t value.
     *
     * @throws std::logic_error if is_null() or get_type_id() != TypeId::INTEGER.
     */
    int32_t get_integer() const;

    /**
     * @brief Returns the BIGINT data.
     *
     * @return The stored int64_t value.
     *
     * @throws std::logic_error if is_null() or get_type_id() != TypeId::BIGINT.
     */
    int64_t get_bigint() const;

    /**
     * @brief Returns the FLOAT data.
     *
     * @return The stored float value.
     *
     * @throws std::logic_error if is_null() or get_type_id() != TypeId::FLOAT.
     */
    float get_float() const;

    /**
     * @brief Returns the DOUBLE data.
     *
     * @return The stored double value.
     *
     * @throws std::logic_error if is_null() or get_type_id() != TypeId::DOUBLE.
     */
    double get_double() const;

    /**
     * @brief Returns a reference to the VARCHAR data.
     *
     * The reference is valid for the lifetime of this Value object.
     *
     * @return Const reference to the stored std::string.
     *
     * @throws std::logic_error if is_null() or get_type_id() != TypeId::VARCHAR.
     */
    const std::string& get_varchar() const;

    /**
     * @brief Returns the TIMESTAMP data (64-bit integer).
     *
     * @return The stored int64_t timestamp value.
     *
     * @throws std::logic_error if is_null() or get_type_id() != TypeId::TIMESTAMP.
     */
    int64_t get_timestamp() const;

    // -----------------------------------------------------------------------
    // Serialization
    // -----------------------------------------------------------------------

    /**
     * @brief Serializes this value into a raw byte buffer.
     *
     * For VARCHAR: writes exactly @p col_length bytes into @p storage,
     * zero-padding at the end if the string is shorter than @p col_length,
     * or truncating if it is longer.
     *
     * For all other types: copies the native binary representation
     * (sizeof the underlying C++ type bytes via memcpy) into @p storage;
     * @p col_length is ignored.
     *
     * For NULL values: writes zero bytes (no-op on @p storage, regardless
     * of type).
     *
     * WHY fixed-width VARCHAR slots: keeping the slot layout uniform across
     * all types means the Tuple's per-column byte offsets can be computed
     * purely from the Schema at deserialization time, without storing any
     * length prefix on disk.
     *
     * @param storage    Pointer to the destination byte buffer.  Must point
     *                   to at least the correct number of bytes for this
     *                   type (sizeof(T) for fixed types; @p col_length for
     *                   VARCHAR).
     * @param col_length Number of bytes to write for VARCHAR columns.
     *                   Ignored for all other types.
     */
    void serialize_to(char* storage, uint32_t col_length = 0) const;

    /**
     * @brief Deserializes a Value from a raw byte buffer.
     *
     * For VARCHAR: reads @p col_length bytes from @p storage and trims
     * trailing null bytes ('\0') to produce the logical string value.
     *
     * For TIMESTAMP: @p type_id must be TypeId::TIMESTAMP so that the
     * returned Value carries the correct type tag; the data is read as
     * int64_t.
     *
     * For all other fixed-size types: reads sizeof(underlying C++ type)
     * bytes from @p storage via memcpy.
     *
     * @param storage    Pointer to the source byte buffer.
     * @param type_id    The TypeId of the column being read.
     * @param col_length Number of bytes to read for VARCHAR columns.
     *                   Ignored for fixed-size types.
     *
     * @return A fully initialized Value with the given type and data.
     */
    static Value deserialize_from(const char* storage, TypeId type_id,
                                  uint32_t col_length = 0);

    // -----------------------------------------------------------------------
    // Utility
    // -----------------------------------------------------------------------

    /**
     * @brief Returns a human-readable string representation of this value.
     *
     * NULL values are represented as "NULL". Other values use the natural
     * string form of the underlying C++ type (e.g. "42", "3.14", "hello").
     *
     * @return A std::string describing this value.
     */
    std::string to_string() const;

    /**
     * @brief Equality comparison.
     *
     * Two NULL values compare equal regardless of type.  A NULL and a
     * non-NULL value are never equal.  Two non-NULL values compare equal
     * if and only if their type_id and data are both equal.
     *
     * @param other The Value to compare against.
     * @return true if both values are logically equal.
     */
    bool operator==(const Value& other) const;

    /**
     * @brief Inequality comparison.
     *
     * @param other The Value to compare against.
     * @return true if the values are not logically equal.
     */
    bool operator!=(const Value& other) const;

private:
    /** Runtime type tag for this value. INVALID for default-constructed NULLs. */
    TypeId type_id_{TypeId::INVALID};

    /** True if this value is SQL NULL. */
    bool is_null_{true};

    /**
     * Underlying storage for the value's data.
     *
     * Active member per TypeId:
     *   bool       — BOOLEAN
     *   int32_t    — INTEGER
     *   int64_t    — BIGINT, TIMESTAMP
     *   float      — FLOAT
     *   double     — DOUBLE
     *   std::string — VARCHAR
     *
     * WHY variant with bool as default alternative: std::variant requires a
     * default-constructible first alternative; bool satisfies that and is
     * a natural placeholder for NULL values where the actual data is
     * meaningless.
     */
    std::variant<bool, int32_t, int64_t, float, double, std::string> data_{false};
};

}  // namespace minidb
