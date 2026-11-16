//
// Copyright 2020 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//

#include "backend/storage/value_codec.h"

#include <cstdint>
#include <string>
#include <vector>

#include "googlesql/public/json_value.h"
#include "googlesql/public/numeric_value.h"
#include "googlesql/public/simple_token_list.h"
#include "googlesql/public/type.h"
#include "googlesql/public/type.pb.h"
#include "googlesql/public/value.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "googlesql/base/testing/status_matchers.h"
#include "absl/status/status.h"
#include "absl/strings/cord.h"
#include "absl/strings/match.h"
#include "third_party/spanner_pg/datatypes/extended/pg_jsonb_type.h"
#include "third_party/spanner_pg/datatypes/extended/pg_numeric_type.h"
#include "third_party/spanner_pg/datatypes/extended/pg_oid_type.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {
namespace {

using ::googlesql::tokens::TextToken;
using ::googlesql::tokens::TokenList;
using ::googlesql::tokens::TokenListBuilder;
using ::postgres_translator::spangres::datatypes::CreatePgJsonbValueFromNormalized;
using ::postgres_translator::spangres::datatypes::CreatePgNumericValueFromNormalized;
using ::postgres_translator::spangres::datatypes::CreatePgOidValue;
using ::postgres_translator::spangres::datatypes::GetPgJsonbArrayType;
using ::postgres_translator::spangres::datatypes::GetPgJsonbNormalizedValue;
using ::postgres_translator::spangres::datatypes::GetPgJsonbType;
using ::postgres_translator::spangres::datatypes::GetPgNumericArrayType;
using ::postgres_translator::spangres::datatypes::GetPgNumericNormalizedValue;
using ::postgres_translator::spangres::datatypes::GetPgNumericType;
using ::postgres_translator::spangres::datatypes::NullPgOid;

googlesql::Value RoundTrip(const googlesql::Value& value) {
  absl::StatusOr<std::string> encoded = EncodeValue(value);
  EXPECT_TRUE(encoded.ok()) << encoded.status();
  return encoded.ok() ? DecodeValue(*encoded) : googlesql::Value();
}

googlesql::Value PgNumeric(absl::string_view normalized) {
  return CreatePgNumericValueFromNormalized(absl::Cord(normalized));
}

googlesql::Value PgJsonb(absl::string_view normalized) {
  return CreatePgJsonbValueFromNormalized(absl::Cord(normalized));
}

// PG.NUMERIC values compare through PostgreSQL code, which needs a memory
// context these tests do not set up, so compare the stored text instead.
std::string PgNumericText(const googlesql::Value& value) {
  absl::StatusOr<absl::Cord> normalized = GetPgNumericNormalizedValue(value);
  EXPECT_TRUE(normalized.ok()) << normalized.status();
  return normalized.ok() ? std::string(*normalized) : "";
}

std::string PgJsonbText(const googlesql::Value& value) {
  absl::StatusOr<absl::Cord> normalized = GetPgJsonbNormalizedValue(value);
  EXPECT_TRUE(normalized.ok()) << normalized.status();
  return normalized.ok() ? std::string(*normalized) : "";
}

// A 4-byte little-endian integer, as the codec writes type kinds and lengths.
std::string Int32LE(int32_t value) {
  std::string bytes(4, '\0');
  for (int i = 0; i < 4; ++i) {
    bytes[i] = static_cast<char>((static_cast<uint32_t>(value) >> (8 * i)) &
                                 0xFF);
  }
  return bytes;
}

googlesql::Value TokenListOf(const std::vector<std::string>& words) {
  TokenListBuilder builder;
  for (const std::string& word : words) {
    builder.Add(TextToken::Make(word));
  }
  return googlesql::Value::TokenList(builder.Build());
}

TEST(ValueCodecTest, TokenListRoundTrips) {
  const googlesql::Value tokens = TokenListOf({"hello", "world"});

  const googlesql::Value decoded = RoundTrip(tokens);

  ASSERT_TRUE(decoded.is_valid());
  ASSERT_TRUE(decoded.type()->IsTokenList());
  ASSERT_FALSE(decoded.is_null());
  EXPECT_EQ(decoded.tokenlist_value().GetBytes(),
            tokens.tokenlist_value().GetBytes());
}

TEST(ValueCodecTest, TokenListKeepsBytesThatAreNotText) {
  const std::string bytes("\x00\xff\x01 tail", 8);
  const googlesql::Value tokens =
      googlesql::Value::TokenList(TokenList::FromBytesUnvalidated(bytes));

  const googlesql::Value decoded = RoundTrip(tokens);

  ASSERT_TRUE(decoded.is_valid());
  ASSERT_TRUE(decoded.type()->IsTokenList());
  EXPECT_EQ(decoded.tokenlist_value().GetBytes(), bytes);
}

TEST(ValueCodecTest, EmptyAndNullTokenListsStayDistinct) {
  const googlesql::Value empty = RoundTrip(TokenListOf({}));
  ASSERT_TRUE(empty.is_valid());
  ASSERT_TRUE(empty.type()->IsTokenList());
  EXPECT_FALSE(empty.is_null());
  EXPECT_EQ(empty.tokenlist_value().GetBytes(), "");

  const googlesql::Value null = RoundTrip(googlesql::Value::NullTokenList());
  ASSERT_TRUE(null.is_valid());
  EXPECT_TRUE(null.type()->IsTokenList());
  EXPECT_TRUE(null.is_null());
}

TEST(ValueCodecTest, PgNumericRoundTrips) {
  for (const std::string text :
       {"12.50", "-0.000001", "0", "NaN",
        "123456789012345678901234567890.123456789"}) {
    const googlesql::Value decoded = RoundTrip(PgNumeric(text));
    ASSERT_TRUE(decoded.is_valid()) << text;
    ASSERT_EQ(decoded.type(), GetPgNumericType()) << text;
    ASSERT_FALSE(decoded.is_null()) << text;
    EXPECT_EQ(PgNumericText(decoded), text);
  }
}

TEST(ValueCodecTest, PgJsonbRoundTrips) {
  for (const std::string text :
       {R"({"a": 1, "b": [true, null, "x"]})", "[]", "null", R"("text")"}) {
    const googlesql::Value decoded = RoundTrip(PgJsonb(text));
    ASSERT_TRUE(decoded.is_valid()) << text;
    ASSERT_EQ(decoded.type(), GetPgJsonbType()) << text;
    ASSERT_FALSE(decoded.is_null()) << text;
    EXPECT_EQ(PgJsonbText(decoded), text);
  }
}

TEST(ValueCodecTest, PgNullsKeepTheirType) {
  const googlesql::Value numeric =
      RoundTrip(googlesql::values::Null(GetPgNumericType()));
  ASSERT_TRUE(numeric.is_valid());
  EXPECT_EQ(numeric.type(), GetPgNumericType());
  EXPECT_TRUE(numeric.is_null());

  const googlesql::Value jsonb =
      RoundTrip(googlesql::values::Null(GetPgJsonbType()));
  ASSERT_TRUE(jsonb.is_valid());
  EXPECT_EQ(jsonb.type(), GetPgJsonbType());
  EXPECT_TRUE(jsonb.is_null());
}

TEST(ValueCodecTest, PgArraysRoundTripWithNullElements) {
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      const googlesql::Value numeric_array,
      googlesql::Value::MakeArray(
          GetPgNumericArrayType(),
          {PgNumeric("1.5"), googlesql::values::Null(GetPgNumericType()),
           PgNumeric("-2")}));
  const googlesql::Value numerics = RoundTrip(numeric_array);
  ASSERT_TRUE(numerics.is_valid());
  ASSERT_EQ(numerics.type(), GetPgNumericArrayType());
  ASSERT_EQ(numerics.num_elements(), 3);
  EXPECT_EQ(PgNumericText(numerics.element(0)), "1.5");
  EXPECT_TRUE(numerics.element(1).is_null());
  EXPECT_EQ(numerics.element(1).type(), GetPgNumericType());
  EXPECT_EQ(PgNumericText(numerics.element(2)), "-2");

  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      const googlesql::Value jsonb_array,
      googlesql::Value::MakeArray(
          GetPgJsonbArrayType(),
          {PgJsonb(R"({"a": 1})"), googlesql::values::Null(GetPgJsonbType())}));
  const googlesql::Value jsonbs = RoundTrip(jsonb_array);
  ASSERT_TRUE(jsonbs.is_valid());
  ASSERT_EQ(jsonbs.type(), GetPgJsonbArrayType());
  ASSERT_EQ(jsonbs.num_elements(), 2);
  EXPECT_EQ(PgJsonbText(jsonbs.element(0)), R"({"a": 1})");
  EXPECT_TRUE(jsonbs.element(1).is_null());
}

TEST(ValueCodecTest, EmptyAndNullPgArraysStayDistinct) {
  const googlesql::Value empty =
      RoundTrip(googlesql::Value::EmptyArray(GetPgNumericArrayType()));
  ASSERT_TRUE(empty.is_valid());
  EXPECT_EQ(empty.type(), GetPgNumericArrayType());
  EXPECT_FALSE(empty.is_null());
  EXPECT_EQ(empty.num_elements(), 0);

  const googlesql::Value null =
      RoundTrip(googlesql::values::Null(GetPgJsonbArrayType()));
  ASSERT_TRUE(null.is_valid());
  EXPECT_EQ(null.type(), GetPgJsonbArrayType());
  EXPECT_TRUE(null.is_null());
}

// Types that had an encoding before: adding the new ones must not change
// what these decode to.
TEST(ValueCodecTest, EarlierTypesStillRoundTrip) {
  const std::vector<googlesql::Value> values = {
      googlesql::values::Bool(true),
      googlesql::values::Int64(-7),
      googlesql::values::Float(1.5f),
      googlesql::values::Double(2.25),
      googlesql::values::String("text"),
      googlesql::values::Bytes(std::string("\x00\x01", 2)),
      googlesql::values::Date(19000),
      googlesql::values::Numeric(
          googlesql::NumericValue::FromStringStrict("123.456").value()),
      googlesql::values::Json(
          googlesql::JSONValue::ParseJSONString(R"({"a":1})").value()),
      googlesql::values::NullInt64(),
      googlesql::values::NullString(),
      googlesql::values::NullJson(),
      googlesql::values::Null(googlesql::types::StringArrayType()),
      googlesql::Value::EmptyArray(googlesql::types::Int64ArrayType()),
      googlesql::values::Array(
          googlesql::types::Int64ArrayType(),
          {googlesql::values::Int64(1), googlesql::values::NullInt64()}),
  };
  for (const googlesql::Value& value : values) {
    EXPECT_EQ(RoundTrip(value), value) << value.DebugString();
  }
  EXPECT_FALSE(RoundTrip(googlesql::Value()).is_valid());
}

// What builds without the PG types wrote for a NULL PG value: the type kind
// alone. It still decodes as it did then, to the invalid value.
TEST(ValueCodecTest, EarlierNullPgEncodingsStillDecodeAsInvalid) {
  const std::string null_tag("\x01", 1);
  const std::string extended_kind = Int32LE(googlesql::TYPE_EXTENDED);
  const std::string array_kind = Int32LE(googlesql::TYPE_ARRAY);

  EXPECT_FALSE(DecodeValue(null_tag + extended_kind).is_valid());
  EXPECT_FALSE(DecodeValue(null_tag + array_kind + extended_kind).is_valid());

  // An array of two NULL PG elements as those builds wrote it: the array tag,
  // the element kind, the count, then each element with its length.
  const std::string array_tag("\x0b", 1);
  const std::string element = Int32LE(5) + null_tag + extended_kind;
  EXPECT_FALSE(
      DecodeValue(array_tag + extended_kind + Int32LE(2) + element + element)
          .is_valid());
}

TEST(ValueCodecTest, TypesWithoutAnEncodingAreErrorsNotCrashes) {
  googlesql::TypeFactory type_factory;
  const googlesql::EnumType* enum_type = nullptr;
  GOOGLESQL_ASSERT_OK(
      type_factory.MakeEnumType(googlesql::TypeKind_descriptor(), &enum_type));
  const googlesql::ArrayType* enum_array_type = nullptr;
  GOOGLESQL_ASSERT_OK(type_factory.MakeArrayType(enum_type, &enum_array_type));
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(const googlesql::Value oid,
                                 CreatePgOidValue(42));

  const std::vector<googlesql::Value> values = {
      googlesql::values::Int32(7),
      oid,
  };
  for (const googlesql::Value& value : values) {
    const absl::StatusOr<std::string> encoded = EncodeValue(value);
    EXPECT_EQ(encoded.status().code(), absl::StatusCode::kUnimplemented)
        << value.DebugString() << ": " << encoded.status();
    EXPECT_TRUE(absl::StrContains(encoded.status().message(),
                                  value.type()->DebugString()))
        << encoded.status();
  }
}

TEST(ValueCodecTest, ProtoAndEnumRoundTripWithLookupAndDecodeInvalidWithout) {
  googlesql::TypeFactory type_factory;
  const googlesql::EnumType* enum_type = nullptr;
  GOOGLESQL_ASSERT_OK(
      type_factory.MakeEnumType(googlesql::TypeKind_descriptor(), &enum_type));
  const googlesql::ArrayType* enum_array_type = nullptr;
  GOOGLESQL_ASSERT_OK(type_factory.MakeArrayType(enum_type, &enum_array_type));
  const googlesql::ProtoType* proto_type = nullptr;
  GOOGLESQL_ASSERT_OK(type_factory.MakeProtoType(
      google::spanner::v1::Type::descriptor(), &proto_type));
  const googlesql::ArrayType* proto_array_type = nullptr;
  GOOGLESQL_ASSERT_OK(
      type_factory.MakeArrayType(proto_type, &proto_array_type));

  google::spanner::v1::Type msg;
  msg.set_code(google::spanner::v1::STRING);
  const googlesql::Value proto_val =
      googlesql::values::Proto(proto_type, absl::Cord(msg.SerializeAsString()));
  const googlesql::Value enum_val =
      googlesql::values::Enum(enum_type, googlesql::TYPE_INT64);
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      const googlesql::Value enum_arr,
      googlesql::Value::MakeArray(
          enum_array_type,
          {enum_val, googlesql::values::Null(enum_type)}));
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      const googlesql::Value proto_arr,
      googlesql::Value::MakeArray(
          proto_array_type,
          {proto_val, googlesql::values::Null(proto_type)}));

  NamedTypeLookup lookup = [&](absl::string_view full_name,
                               googlesql::TypeKind kind,
                               bool is_array) -> const googlesql::Type* {
    if (kind == googlesql::TYPE_ENUM &&
        full_name == enum_type->enum_descriptor()->full_name()) {
      return is_array ? static_cast<const googlesql::Type*>(enum_array_type)
                      : enum_type;
    }
    if (kind == googlesql::TYPE_PROTO &&
        full_name == proto_type->descriptor()->full_name()) {
      return is_array ? static_cast<const googlesql::Type*>(proto_array_type)
                      : proto_type;
    }
    return nullptr;
  };

  for (const googlesql::Value& value :
       {enum_val, proto_val, enum_arr, proto_arr,
        googlesql::Value::EmptyArray(enum_array_type),
        googlesql::values::Null(enum_type),
        googlesql::values::Null(enum_array_type),
        googlesql::values::Null(proto_type),
        googlesql::values::Null(proto_array_type)}) {
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(const std::string encoded,
                                   EncodeValue(value));
    EXPECT_EQ(DecodeValue(encoded, lookup), value) << value.DebugString();
    EXPECT_FALSE(DecodeValue(encoded).is_valid()) << value.DebugString();
  }
}

// A NULL needs no value bytes, so it is stored for every type. Where the codec
// cannot name the type it reads back as the invalid value, like a column that
// was never written.
TEST(ValueCodecTest, NullsOfTypesWithoutAnEncodingAreStored) {
  for (const googlesql::Value& value : {NullPgOid()}) {
    const absl::StatusOr<std::string> encoded = EncodeValue(value);
    ASSERT_TRUE(encoded.ok()) << encoded.status();
    EXPECT_FALSE(DecodeValue(*encoded).is_valid()) << value.DebugString();
  }
}

TEST(ValueCodecTest, TruncatedNewEncodingsDecodeAsInvalid) {
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      const googlesql::Value numeric_array,
      googlesql::Value::MakeArray(GetPgNumericArrayType(),
                                  {PgNumeric("1.5"), PgNumeric("2.5")}));
  for (const googlesql::Value& value :
       {TokenListOf({"hello"}), PgNumeric("12.50"), PgJsonb("[1, 2]"),
        numeric_array}) {
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(const std::string encoded,
                                   EncodeValue(value));
    for (size_t size = 1; size < encoded.size(); ++size) {
      EXPECT_FALSE(DecodeValue(encoded.substr(0, size)).is_valid())
          << value.DebugString() << " cut to " << size << " bytes";
    }
  }
}

}  // namespace
}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
