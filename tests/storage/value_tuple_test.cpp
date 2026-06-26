/**
 * @file value_tuple_test.cpp
 * @brief GoogleTest suite for Value and Tuple (storage layer).
 *
 * Covers: null values, all scalar types, VARCHAR edge cases, equality
 * operators, serialize/deserialize round-trips, Tuple construction,
 * multi-column layouts, and error conditions.
 */

#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "catalog/catalog.hpp"
#include "storage/tuple.hpp"
#include "storage/value.hpp"

namespace minidb {

// ===========================================================================
// ValueNull
// ===========================================================================

TEST(ValueNull, DefaultConstructedIsNull) {
    Value v;
    EXPECT_TRUE(v.is_null());
    EXPECT_EQ(v.get_type_id(), TypeId::INVALID);
}

TEST(ValueNull, NullToString) {
    EXPECT_EQ(Value().to_string(), "NULL");
}

// ===========================================================================
// ValueBoolean
// ===========================================================================

TEST(ValueBoolean, TrueValue) {
    Value v(true);
    EXPECT_FALSE(v.is_null());
    EXPECT_EQ(v.get_type_id(), TypeId::BOOLEAN);
    EXPECT_EQ(v.get_boolean(), true);
}

TEST(ValueBoolean, FalseValue) {
    Value v(false);
    EXPECT_FALSE(v.is_null());
    EXPECT_EQ(v.get_type_id(), TypeId::BOOLEAN);
    EXPECT_EQ(v.get_boolean(), false);
}

TEST(ValueBoolean, BooleanTypeMismatch) {
    // Requesting get_integer() on a BOOLEAN value must throw.
    EXPECT_THROW(Value(true).get_integer(), std::logic_error);
}

TEST(ValueBoolean, BooleanSerializeDeserialize) {
    char buf[1] = {0};
    Value orig(true);
    orig.serialize_to(buf, 0);
    Value result = Value::deserialize_from(buf, TypeId::BOOLEAN);
    EXPECT_FALSE(result.is_null());
    EXPECT_EQ(result.get_boolean(), true);

    // Also round-trip false.
    Value orig2(false);
    orig2.serialize_to(buf, 0);
    Value result2 = Value::deserialize_from(buf, TypeId::BOOLEAN);
    EXPECT_EQ(result2.get_boolean(), false);
}

// ===========================================================================
// ValueInteger
// ===========================================================================

TEST(ValueInteger, BasicValue) {
    Value v(int32_t{-12345});
    EXPECT_FALSE(v.is_null());
    EXPECT_EQ(v.get_type_id(), TypeId::INTEGER);
    EXPECT_EQ(v.get_integer(), -12345);
}

TEST(ValueInteger, TypeMismatch) {
    // Requesting get_bigint() on an INTEGER value must throw.
    EXPECT_THROW(Value(int32_t{42}).get_bigint(), std::logic_error);
}

TEST(ValueInteger, SerializeDeserializeRoundtrip) {
    char buf[4] = {};
    const int32_t expected = 1'000'000;
    Value(expected).serialize_to(buf, 0);
    Value result = Value::deserialize_from(buf, TypeId::INTEGER);
    EXPECT_EQ(result.get_integer(), expected);
}

// ===========================================================================
// ValueBigInt
// ===========================================================================

TEST(ValueBigInt, BasicValue) {
    const int64_t large = 9'000'000'000LL;
    Value v(large);  // default tid = BIGINT
    EXPECT_FALSE(v.is_null());
    EXPECT_EQ(v.get_type_id(), TypeId::BIGINT);
    EXPECT_EQ(v.get_bigint(), large);
}

TEST(ValueBigInt, ExplicitBigIntTid) {
    Value v(int64_t{42}, TypeId::BIGINT);
    EXPECT_EQ(v.get_type_id(), TypeId::BIGINT);
    EXPECT_EQ(v.get_bigint(), 42LL);
}

TEST(ValueBigInt, SerializeDeserializeRoundtrip) {
    char buf[8] = {};
    const int64_t expected = -1'234'567'890'123LL;
    Value(expected, TypeId::BIGINT).serialize_to(buf, 0);
    Value result = Value::deserialize_from(buf, TypeId::BIGINT);
    EXPECT_EQ(result.get_bigint(), expected);
}

TEST(ValueBigInt, InvalidTid) {
    // Passing TypeId::INTEGER for the int64_t constructor must throw.
    EXPECT_THROW(Value(int64_t{0}, TypeId::INTEGER), std::invalid_argument);
}

// ===========================================================================
// ValueFloat
// ===========================================================================

TEST(ValueFloat, BasicValue) {
    Value v(3.14f);
    EXPECT_FALSE(v.is_null());
    EXPECT_EQ(v.get_type_id(), TypeId::FLOAT);
    EXPECT_FLOAT_EQ(v.get_float(), 3.14f);
}

TEST(ValueFloat, SerializeDeserializeRoundtrip) {
    char buf[4] = {};
    const float expected = -2.718f;
    Value(expected).serialize_to(buf, 0);
    Value result = Value::deserialize_from(buf, TypeId::FLOAT);
    EXPECT_FLOAT_EQ(result.get_float(), expected);
}

// ===========================================================================
// ValueDouble
// ===========================================================================

TEST(ValueDouble, BasicValue) {
    Value v(2.718281828);
    EXPECT_FALSE(v.is_null());
    EXPECT_EQ(v.get_type_id(), TypeId::DOUBLE);
    EXPECT_DOUBLE_EQ(v.get_double(), 2.718281828);
}

TEST(ValueDouble, SerializeDeserializeRoundtrip) {
    char buf[8] = {};
    const double expected = 3.141592653589793;
    Value(expected).serialize_to(buf, 0);
    Value result = Value::deserialize_from(buf, TypeId::DOUBLE);
    EXPECT_DOUBLE_EQ(result.get_double(), expected);
}

// ===========================================================================
// ValueTimestamp
// ===========================================================================

TEST(ValueTimestamp, BasicValue) {
    Value v(int64_t{1000}, TypeId::TIMESTAMP);
    EXPECT_FALSE(v.is_null());
    EXPECT_EQ(v.get_type_id(), TypeId::TIMESTAMP);
    EXPECT_EQ(v.get_timestamp(), 1000LL);
}

TEST(ValueTimestamp, SerializeDeserializeRoundtrip) {
    char buf[8] = {};
    const int64_t ts = 1'700'000'000LL;
    Value(ts, TypeId::TIMESTAMP).serialize_to(buf, 0);
    Value result = Value::deserialize_from(buf, TypeId::TIMESTAMP);
    EXPECT_EQ(result.get_type_id(), TypeId::TIMESTAMP);
    EXPECT_EQ(result.get_timestamp(), ts);
}

// ===========================================================================
// ValueVarchar
// ===========================================================================

TEST(ValueVarchar, BasicValue) {
    Value v(std::string{"hello"});
    EXPECT_FALSE(v.is_null());
    EXPECT_EQ(v.get_type_id(), TypeId::VARCHAR);
    EXPECT_EQ(v.get_varchar(), "hello");
}

TEST(ValueVarchar, ExactLength) {
    // String length == col_length: no truncation, no zero-padding needed.
    const uint32_t col_len = 5;
    char buf[5] = {};
    Value v(std::string{"hello"});
    v.serialize_to(buf, col_len);
    Value result = Value::deserialize_from(buf, TypeId::VARCHAR, col_len);
    EXPECT_EQ(result.get_varchar(), "hello");
}

TEST(ValueVarchar, ShorterThanColLength) {
    // String "hi" (2 bytes) in a 10-byte slot: trailing zeros must be trimmed.
    const uint32_t col_len = 10;
    char buf[10] = {};
    Value v(std::string{"hi"});
    v.serialize_to(buf, col_len);
    Value result = Value::deserialize_from(buf, TypeId::VARCHAR, col_len);
    EXPECT_EQ(result.get_varchar(), "hi");
}

TEST(ValueVarchar, LongerThanColLength) {
    // String "hello world" (11 bytes) in a 5-byte slot: must be truncated.
    const uint32_t col_len = 5;
    char buf[5] = {};
    Value v(std::string{"hello world"});
    v.serialize_to(buf, col_len);
    Value result = Value::deserialize_from(buf, TypeId::VARCHAR, col_len);
    EXPECT_EQ(result.get_varchar(), "hello");
}

TEST(ValueVarchar, EmptyString) {
    // An empty string in a 10-byte slot must deserialize back to "".
    const uint32_t col_len = 10;
    char buf[10] = {};
    Value v(std::string{""});
    v.serialize_to(buf, col_len);
    Value result = Value::deserialize_from(buf, TypeId::VARCHAR, col_len);
    EXPECT_EQ(result.get_varchar(), "");
}

TEST(ValueVarchar, ToStringVarchar) {
    Value v(std::string{"test string"});
    EXPECT_EQ(v.to_string(), "test string");
}

// ===========================================================================
// ValueEquality
// ===========================================================================

TEST(ValueEquality, EqualValues) {
    EXPECT_EQ(Value(int32_t{42}), Value(int32_t{42}));
}

TEST(ValueEquality, UnequalValues) {
    EXPECT_NE(Value(int32_t{42}), Value(int32_t{43}));
}

TEST(ValueEquality, NullEquality) {
    // Two default-constructed NULLs must compare equal.
    EXPECT_EQ(Value(), Value());
}

// ===========================================================================
// TupleBasic
// ===========================================================================

TEST(TupleBasic, DefaultConstructed) {
    Tuple t;
    EXPECT_EQ(t.get_length(), 0u);
    EXPECT_EQ(t.get_data(), nullptr);
}

TEST(TupleBasic, SingleBoolColumn) {
    Schema schema({Column("flag", TypeId::BOOLEAN, /*nullable=*/false,
                           /*primary_key=*/false)});
    Tuple t({Value(true)}, &schema);
    // 1-byte leading NULL bitmap (ceil(1/8) = 1) + 1-byte BOOLEAN = 2.
    EXPECT_EQ(t.get_length(), 2u);
    Value v = t.get_value(&schema, 0);
    EXPECT_FALSE(v.is_null());
    EXPECT_EQ(v.get_boolean(), true);
}

TEST(TupleBasic, SingleIntColumn) {
    Schema schema({Column("id", TypeId::INTEGER, false, true)});
    Tuple t({Value(int32_t{42})}, &schema);
    // 1-byte leading NULL bitmap (ceil(1/8) = 1) + 4-byte INTEGER = 5.
    EXPECT_EQ(t.get_length(), 5u);
    Value v = t.get_value(&schema, 0);
    EXPECT_EQ(v.get_integer(), 42);
}

TEST(TupleBasic, MismatchedValuesCount) {
    // Two-column schema but only one value supplied: must throw.
    Schema schema({Column("a", TypeId::INTEGER, false, false),
                   Column("b", TypeId::INTEGER, false, false)});
    EXPECT_THROW(Tuple({Value(int32_t{1})}, &schema), std::invalid_argument);
}

// ===========================================================================
// TupleSerialization
// ===========================================================================

TEST(TupleSerialization, SerializeDeserializeRoundtrip) {
    // Schema: INT (4) + VARCHAR(10) + DOUBLE (8) = 22 bytes total.
    Schema schema({Column("num", TypeId::INTEGER, false, false),
                   Column("name", 10u, false, false),
                   Column("score", TypeId::DOUBLE, false, false)});

    std::vector<Value> vals;
    vals.emplace_back(int32_t{99});
    vals.emplace_back(std::string{"alice"});
    vals.emplace_back(1.23);

    Tuple t1(std::move(vals), &schema);

    // Serialize into a local buffer, then deserialize into a new Tuple.
    char buf[64] = {};
    t1.serialize_to(buf);
    Tuple t2;
    t2.deserialize_from(buf, &schema);

    EXPECT_EQ(t2.get_value(&schema, 0).get_integer(), 99);
    EXPECT_EQ(t2.get_value(&schema, 1).get_varchar(), "alice");
    EXPECT_DOUBLE_EQ(t2.get_value(&schema, 2).get_double(), 1.23);
}

TEST(TupleSerialization, FromRawRoundtrip) {
    Schema schema({Column("x", TypeId::INTEGER, false, false),
                   Column("y", TypeId::INTEGER, false, false)});

    Tuple t1({Value(int32_t{7}), Value(int32_t{8})}, &schema);

    char buf[4096] = {};
    t1.serialize_to(buf);

    Tuple t2;
    t2.from_raw(buf, t1.get_length());

    // from_raw preserves byte length without needing a Schema.
    EXPECT_EQ(t2.get_length(), t1.get_length());
    EXPECT_EQ(std::memcmp(t1.get_data(), t2.get_data(), t1.get_length()), 0);
}

TEST(TupleSerialization, MultiColumnGetValue) {
    // Schema: BOOLEAN + INTEGER + BIGINT + FLOAT + DOUBLE + VARCHAR(20).
    Schema schema({Column("b",   TypeId::BOOLEAN,   false, false),
                   Column("i",   TypeId::INTEGER,   false, false),
                   Column("bi",  TypeId::BIGINT,    false, false),
                   Column("f",   TypeId::FLOAT,     false, false),
                   Column("d",   TypeId::DOUBLE,    false, false),
                   Column("s",   20u,               false, false)});

    Tuple t({Value(true),
             Value(int32_t{-1}),
             Value(int64_t{1234567890123LL}, TypeId::BIGINT),
             Value(1.5f),
             Value(2.5),
             Value(std::string{"world"})},
            &schema);

    EXPECT_EQ(t.get_value(&schema, 0).get_boolean(), true);
    EXPECT_EQ(t.get_value(&schema, 1).get_integer(), -1);
    EXPECT_EQ(t.get_value(&schema, 2).get_bigint(), 1234567890123LL);
    EXPECT_FLOAT_EQ(t.get_value(&schema, 3).get_float(), 1.5f);
    EXPECT_DOUBLE_EQ(t.get_value(&schema, 4).get_double(), 2.5);
    EXPECT_EQ(t.get_value(&schema, 5).get_varchar(), "world");
}

// ===========================================================================
// TupleMixed
// ===========================================================================

TEST(TupleMixed, NullValueInTuple) {
    // The leading per-column NULL bitmap (see Schema::null_bitmap_bytes()
    // and Tuple::Tuple(vector<Value>, Schema*)) correctly preserves NULL
    // across a Tuple round-trip: get_value() checks the bitmap bit before
    // ever attempting to deserialize the (in this case meaningless, never
    // written) data bytes, so a NULL Value comes back out as NULL.
    Schema schema({Column("val", TypeId::INTEGER, true, false)});

    // NULL Value: is_null() == true, serialize_to is a no-op, but the
    // constructor sets this column's bit in the leading bitmap.
    Tuple t({Value()}, &schema);

    Value v = t.get_value(&schema, 0);
    EXPECT_TRUE(v.is_null());
}

TEST(TupleMixed, VarcharPaddingInTuple) {
    // A VARCHAR column wider than the string must store and retrieve the
    // logical string, discarding the trailing zero-padding on read.
    Schema schema({Column("tag", 20u, false, false)});

    Tuple t({Value(std::string{"hello"})}, &schema);

    // get_length() should equal schema tuple_size: 1-byte leading NULL
    // bitmap (ceil(1/8) = 1) + 20 bytes for VARCHAR(20) = 21.
    EXPECT_EQ(t.get_length(), 21u);

    Value v = t.get_value(&schema, 0);
    EXPECT_EQ(v.get_varchar(), "hello");
}

}  // namespace minidb
