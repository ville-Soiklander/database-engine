/**
 * @file value.cpp
 * @brief Implementation of the Value class — in-memory typed column value.
 *
 * See value.hpp for the full contract documentation.  This file implements
 * construction, typed accessors, serialization / deserialization and utility
 * helpers.
 */

#include "storage/value.hpp"

#include <cstring>
#include <sstream>
#include <stdexcept>

namespace minidb {

// ---------------------------------------------------------------------------
// Constructors
// ---------------------------------------------------------------------------

Value::Value()
    : type_id_(TypeId::INVALID), is_null_(true), data_(false) {}

Value::Value(bool val)
    : type_id_(TypeId::BOOLEAN), is_null_(false), data_(val) {}

Value::Value(int32_t val)
    : type_id_(TypeId::INTEGER), is_null_(false), data_(val) {}

Value::Value(int64_t val, TypeId tid)
    : type_id_(tid), is_null_(false), data_(val) {
    // WHY explicit check: BIGINT and TIMESTAMP share the 8-byte int64_t
    // on-disk representation but have different semantic meanings; any other
    // TypeId passed here is a programming error and must be rejected early.
    if (tid != TypeId::BIGINT && tid != TypeId::TIMESTAMP) {
        throw std::invalid_argument(
            "Value(int64_t): tid must be BIGINT or TIMESTAMP");
    }
}

Value::Value(float val)
    : type_id_(TypeId::FLOAT), is_null_(false), data_(val) {}

Value::Value(double val)
    : type_id_(TypeId::DOUBLE), is_null_(false), data_(val) {}

Value::Value(std::string val)
    : type_id_(TypeId::VARCHAR), is_null_(false), data_(std::move(val)) {}

// ---------------------------------------------------------------------------
// Type and null inspection
// ---------------------------------------------------------------------------

TypeId Value::get_type_id() const { return type_id_; }

bool Value::is_null() const { return is_null_; }

// ---------------------------------------------------------------------------
// Typed accessors — each throws std::logic_error on type/null mismatch
// ---------------------------------------------------------------------------

/** @brief Shared guard: throw if the value is null or the type does not match.
 *
 * WHY a helper macro: repeating the same two-condition check for every
 * accessor would obscure the actual retrieval logic and risk inconsistent
 * error messages.  A macro keeps the check inline (no call overhead) while
 * centralising the message format.
 */
#define MINIDB_VALUE_TYPECHECK(expected_tid)                                 \
    do {                                                                     \
        if (is_null_) {                                                      \
            throw std::logic_error("Value::get_*: value is NULL");           \
        }                                                                    \
        if (type_id_ != (expected_tid)) {                                    \
            throw std::logic_error("Value::get_*: type mismatch");           \
        }                                                                    \
    } while (false)

bool Value::get_boolean() const {
    MINIDB_VALUE_TYPECHECK(TypeId::BOOLEAN);
    return std::get<bool>(data_);
}

int32_t Value::get_integer() const {
    MINIDB_VALUE_TYPECHECK(TypeId::INTEGER);
    return std::get<int32_t>(data_);
}

int64_t Value::get_bigint() const {
    MINIDB_VALUE_TYPECHECK(TypeId::BIGINT);
    return std::get<int64_t>(data_);
}

float Value::get_float() const {
    MINIDB_VALUE_TYPECHECK(TypeId::FLOAT);
    return std::get<float>(data_);
}

double Value::get_double() const {
    MINIDB_VALUE_TYPECHECK(TypeId::DOUBLE);
    return std::get<double>(data_);
}

const std::string& Value::get_varchar() const {
    MINIDB_VALUE_TYPECHECK(TypeId::VARCHAR);
    return std::get<std::string>(data_);
}

int64_t Value::get_timestamp() const {
    MINIDB_VALUE_TYPECHECK(TypeId::TIMESTAMP);
    return std::get<int64_t>(data_);
}

#undef MINIDB_VALUE_TYPECHECK

// ---------------------------------------------------------------------------
// Serialization
// ---------------------------------------------------------------------------

void Value::serialize_to(char* storage, uint32_t col_length) const {
    // NULL values produce zero bytes — the caller is expected to have
    // zero-initialised the storage region beforehand.
    if (is_null_) {
        return;
    }

    switch (type_id_) {
        case TypeId::BOOLEAN: {
            // Serialize as a single byte (0 = false, 1 = true) so the
            // on-disk representation is unambiguous regardless of platform.
            const uint8_t raw = std::get<bool>(data_) ? 1u : 0u;
            std::memcpy(storage, &raw, sizeof(uint8_t));
            break;
        }
        case TypeId::INTEGER: {
            const int32_t val = std::get<int32_t>(data_);
            std::memcpy(storage, &val, sizeof(int32_t));
            break;
        }
        case TypeId::BIGINT:
        case TypeId::TIMESTAMP: {
            const int64_t val = std::get<int64_t>(data_);
            std::memcpy(storage, &val, sizeof(int64_t));
            break;
        }
        case TypeId::FLOAT: {
            const float val = std::get<float>(data_);
            std::memcpy(storage, &val, sizeof(float));
            break;
        }
        case TypeId::DOUBLE: {
            const double val = std::get<double>(data_);
            std::memcpy(storage, &val, sizeof(double));
            break;
        }
        case TypeId::VARCHAR: {
            const std::string& str = std::get<std::string>(data_);
            // WHY min/zero-pad: the column slot is always exactly col_length
            // bytes wide so that Schema::column_offset() works with fixed
            // arithmetic; we never write past the slot boundary.
            const uint32_t copy_len =
                static_cast<uint32_t>(str.size()) < col_length
                    ? static_cast<uint32_t>(str.size())
                    : col_length;
            // WHY NOLINT: `storage` is a fixed-width column slot, not a C
            // string. The bytes copied here are the raw VARCHAR payload and the
            // remainder of the slot is zero-padded on the next line, so a NUL
            // terminator is neither written nor expected. The length is carried
            // separately by the tuple layout, so this memcpy is correct.
            // NOLINTNEXTLINE(bugprone-not-null-terminated-result)
            std::memcpy(storage, str.data(), copy_len);
            // Zero-pad any remaining bytes in the slot.
            if (copy_len < col_length) {
                std::memset(storage + copy_len, 0, col_length - copy_len);
            }
            break;
        }
        case TypeId::INVALID:
        default:
            // Nothing to write for INVALID (should not reach here for a
            // well-formed Value, but we fail silently instead of throwing
            // because serialize_to is called in bulk from Tuple::Tuple()).
            break;
    }
}

/* static */
Value Value::deserialize_from(const char* storage, TypeId type_id,
                              uint32_t col_length) {
    switch (type_id) {
        case TypeId::BOOLEAN: {
            uint8_t raw = 0;
            std::memcpy(&raw, storage, sizeof(uint8_t));
            return Value(raw != 0);
        }
        case TypeId::INTEGER: {
            int32_t val = 0;
            std::memcpy(&val, storage, sizeof(int32_t));
            return Value(val);
        }
        case TypeId::BIGINT: {
            int64_t val = 0;
            std::memcpy(&val, storage, sizeof(int64_t));
            return Value(val, TypeId::BIGINT);
        }
        case TypeId::FLOAT: {
            float val = 0.0f;
            std::memcpy(&val, storage, sizeof(float));
            return Value(val);
        }
        case TypeId::DOUBLE: {
            double val = 0.0;
            std::memcpy(&val, storage, sizeof(double));
            return Value(val);
        }
        case TypeId::TIMESTAMP: {
            int64_t val = 0;
            std::memcpy(&val, storage, sizeof(int64_t));
            return Value(val, TypeId::TIMESTAMP);
        }
        case TypeId::VARCHAR: {
            // Read exactly col_length bytes, then trim trailing '\0' bytes so
            // the logical string length is not padded on deserialization.
            std::string str(storage, col_length);
            const auto first_null = str.find('\0');
            if (first_null != std::string::npos) {
                str.resize(first_null);
            }
            return Value(std::move(str));
        }
        case TypeId::INVALID:
        default:
            return Value();  // NULL
    }
}

// ---------------------------------------------------------------------------
// Utility
// ---------------------------------------------------------------------------

std::string Value::to_string() const {
    if (is_null_) {
        return "NULL";
    }

    switch (type_id_) {
        case TypeId::BOOLEAN:
            return std::get<bool>(data_) ? "true" : "false";

        case TypeId::INTEGER:
            return std::to_string(std::get<int32_t>(data_));

        case TypeId::BIGINT:
            return std::to_string(std::get<int64_t>(data_));

        case TypeId::FLOAT: {
            std::ostringstream oss;
            oss << std::get<float>(data_);
            return oss.str();
        }

        case TypeId::DOUBLE: {
            std::ostringstream oss;
            oss << std::get<double>(data_);
            return oss.str();
        }

        case TypeId::VARCHAR:
            return std::get<std::string>(data_);

        case TypeId::TIMESTAMP:
            return "TIMESTAMP(" + std::to_string(std::get<int64_t>(data_)) +
                   ")";

        case TypeId::INVALID:
        default:
            return "INVALID";
    }
}

bool Value::operator==(const Value& other) const {
    // Two NULLs are always equal, regardless of their type tags.
    if (is_null_ && other.is_null_) {
        return true;
    }
    // A NULL never equals a non-NULL.
    if (is_null_ != other.is_null_) {
        return false;
    }
    // Both non-NULL: type must match and data must match.
    if (type_id_ != other.type_id_) {
        return false;
    }
    return data_ == other.data_;
}

bool Value::operator!=(const Value& other) const {
    return !(*this == other);
}

}  // namespace minidb
