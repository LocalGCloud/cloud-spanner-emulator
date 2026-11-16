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
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "google/spanner/v1/type.pb.h"
#include "googlesql/public/json_value.h"
#include "googlesql/public/numeric_value.h"
#include "googlesql/public/simple_token_list.h"
#include "googlesql/public/types/type.h"
#include "googlesql/public/uuid_value.h"
#include "googlesql/public/value.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/cord.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "third_party/spanner_pg/datatypes/extended/pg_jsonb_type.h"
#include "third_party/spanner_pg/datatypes/extended/pg_numeric_type.h"
#include "third_party/spanner_pg/datatypes/extended/spanner_extended_type.h"
#include "googlesql/base/status_macros.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {

namespace {

using ::google::spanner::v1::TypeAnnotationCode;
using ::postgres_translator::spangres::datatypes::CreatePgJsonbValueFromNormalized;
using ::postgres_translator::spangres::datatypes::CreatePgNumericValueFromNormalized;
using ::postgres_translator::spangres::datatypes::GetPgJsonbArrayType;
using ::postgres_translator::spangres::datatypes::GetPgJsonbNormalizedValue;
using ::postgres_translator::spangres::datatypes::GetPgJsonbType;
using ::postgres_translator::spangres::datatypes::GetPgNumericArrayType;
using ::postgres_translator::spangres::datatypes::GetPgNumericNormalizedValue;
using ::postgres_translator::spangres::datatypes::GetPgNumericType;
using ::postgres_translator::spangres::datatypes::SpannerExtendedType;

// Type tags for value encoding.
constexpr uint8_t kTagInvalid = 0x00;
constexpr uint8_t kTagNull = 0x01;
constexpr uint8_t kTagBool = 0x02;
constexpr uint8_t kTagInt64 = 0x03;
constexpr uint8_t kTagDouble = 0x04;
constexpr uint8_t kTagString = 0x05;
constexpr uint8_t kTagBytes = 0x06;
constexpr uint8_t kTagTimestamp = 0x07;
constexpr uint8_t kTagDate = 0x08;
constexpr uint8_t kTagNumeric = 0x09;
constexpr uint8_t kTagJson = 0x0A;
constexpr uint8_t kTagArray = 0x0B;
constexpr uint8_t kTagFloat = 0x0C;
constexpr uint8_t kTagUuid = 0x0D;
constexpr uint8_t kTagTokenList = 0x0E;
constexpr uint8_t kTagPgNumeric = 0x0F;
constexpr uint8_t kTagPgJsonb = 0x10;
// An array of PG.NUMERIC or PG.JSONB. It has its own tag because kTagArray is
// followed by a type kind alone, and builds without the PG types could write
// that form for an array with only NULL elements.
constexpr uint8_t kTagPgArray = 0x11;
constexpr uint8_t kTagProto = 0x12;
constexpr uint8_t kTagEnum = 0x13;
constexpr uint8_t kTagNamedArray = 0x14;

// Little-endian encoding helpers for cross-architecture portability.
void AppendInt64LE(std::string* out, int64_t val) {
  uint64_t u;
  std::memcpy(&u, &val, sizeof(u));
  char buf[8];
  buf[0] = static_cast<char>(u & 0xFF);
  buf[1] = static_cast<char>((u >> 8) & 0xFF);
  buf[2] = static_cast<char>((u >> 16) & 0xFF);
  buf[3] = static_cast<char>((u >> 24) & 0xFF);
  buf[4] = static_cast<char>((u >> 32) & 0xFF);
  buf[5] = static_cast<char>((u >> 40) & 0xFF);
  buf[6] = static_cast<char>((u >> 48) & 0xFF);
  buf[7] = static_cast<char>((u >> 56) & 0xFF);
  out->append(buf, 8);
}

void AppendDoubleLE(std::string* out, double val) {
  uint64_t u;
  std::memcpy(&u, &val, sizeof(u));
  char buf[8];
  buf[0] = static_cast<char>(u & 0xFF);
  buf[1] = static_cast<char>((u >> 8) & 0xFF);
  buf[2] = static_cast<char>((u >> 16) & 0xFF);
  buf[3] = static_cast<char>((u >> 24) & 0xFF);
  buf[4] = static_cast<char>((u >> 32) & 0xFF);
  buf[5] = static_cast<char>((u >> 40) & 0xFF);
  buf[6] = static_cast<char>((u >> 48) & 0xFF);
  buf[7] = static_cast<char>((u >> 56) & 0xFF);
  out->append(buf, 8);
}

void AppendInt32LE(std::string* out, int32_t val) {
  uint32_t u;
  std::memcpy(&u, &val, sizeof(u));
  char buf[4];
  buf[0] = static_cast<char>(u & 0xFF);
  buf[1] = static_cast<char>((u >> 8) & 0xFF);
  buf[2] = static_cast<char>((u >> 16) & 0xFF);
  buf[3] = static_cast<char>((u >> 24) & 0xFF);
  out->append(buf, 4);
}

void AppendLengthPrefixedString(std::string* out, absl::string_view s) {
  int32_t len = static_cast<int32_t>(s.size());
  AppendInt32LE(out, len);
  out->append(s.data(), s.size());
}

int64_t ReadInt64LE(const char* data) {
  const auto* p = reinterpret_cast<const unsigned char*>(data);
  uint64_t u = static_cast<uint64_t>(p[0]) |
               (static_cast<uint64_t>(p[1]) << 8) |
               (static_cast<uint64_t>(p[2]) << 16) |
               (static_cast<uint64_t>(p[3]) << 24) |
               (static_cast<uint64_t>(p[4]) << 32) |
               (static_cast<uint64_t>(p[5]) << 40) |
               (static_cast<uint64_t>(p[6]) << 48) |
               (static_cast<uint64_t>(p[7]) << 56);
  int64_t val;
  std::memcpy(&val, &u, sizeof(val));
  return val;
}

double ReadDoubleLE(const char* data) {
  const auto* p = reinterpret_cast<const unsigned char*>(data);
  uint64_t u = static_cast<uint64_t>(p[0]) |
               (static_cast<uint64_t>(p[1]) << 8) |
               (static_cast<uint64_t>(p[2]) << 16) |
               (static_cast<uint64_t>(p[3]) << 24) |
               (static_cast<uint64_t>(p[4]) << 32) |
               (static_cast<uint64_t>(p[5]) << 40) |
               (static_cast<uint64_t>(p[6]) << 48) |
               (static_cast<uint64_t>(p[7]) << 56);
  double val;
  std::memcpy(&val, &u, sizeof(val));
  return val;
}

int32_t ReadInt32LE(const char* data) {
  const auto* p = reinterpret_cast<const unsigned char*>(data);
  uint32_t u = static_cast<uint32_t>(p[0]) |
               (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) |
               (static_cast<uint32_t>(p[3]) << 24);
  int32_t val;
  std::memcpy(&val, &u, sizeof(val));
  return val;
}

const googlesql::Type* TypeForKind(googlesql::TypeKind type_kind) {
  switch (type_kind) {
    case googlesql::TYPE_BOOL:
      return googlesql::types::BoolType();
    case googlesql::TYPE_INT64:
      return googlesql::types::Int64Type();
    case googlesql::TYPE_FLOAT:
      return googlesql::types::FloatType();
    case googlesql::TYPE_DOUBLE:
      return googlesql::types::DoubleType();
    case googlesql::TYPE_STRING:
      return googlesql::types::StringType();
    case googlesql::TYPE_BYTES:
      return googlesql::types::BytesType();
    case googlesql::TYPE_TIMESTAMP:
      return googlesql::types::TimestampType();
    case googlesql::TYPE_DATE:
      return googlesql::types::DateType();
    case googlesql::TYPE_NUMERIC:
      return googlesql::types::NumericType();
    case googlesql::TYPE_JSON:
      return googlesql::types::JsonType();
    case googlesql::TYPE_UUID:
      return googlesql::types::UuidType();
    case googlesql::TYPE_TOKENLIST:
      return googlesql::types::TokenListType();
    default:
      return nullptr;
  }
}

const googlesql::ArrayType* ArrayTypeForElementKind(
    googlesql::TypeKind element_kind) {
  switch (element_kind) {
    case googlesql::TYPE_BOOL:
      return googlesql::types::BoolArrayType();
    case googlesql::TYPE_INT64:
      return googlesql::types::Int64ArrayType();
    case googlesql::TYPE_FLOAT:
      return googlesql::types::FloatArrayType();
    case googlesql::TYPE_DOUBLE:
      return googlesql::types::DoubleArrayType();
    case googlesql::TYPE_STRING:
      return googlesql::types::StringArrayType();
    case googlesql::TYPE_BYTES:
      return googlesql::types::BytesArrayType();
    case googlesql::TYPE_TIMESTAMP:
      return googlesql::types::TimestampArrayType();
    case googlesql::TYPE_DATE:
      return googlesql::types::DateArrayType();
    case googlesql::TYPE_NUMERIC:
      return googlesql::types::NumericArrayType();
    case googlesql::TYPE_JSON:
      return googlesql::types::JsonArrayType();
    case googlesql::TYPE_UUID:
      return googlesql::types::UuidArrayType();
    case googlesql::TYPE_TOKENLIST:
      return googlesql::types::TokenListArrayType();
    default:
      return nullptr;
  }
}

// Returns PG_NUMERIC or PG_JSONB when `type` is that type, and
// TYPE_ANNOTATION_CODE_UNSPECIFIED for every other type.
TypeAnnotationCode StoredExtendedTypeCode(const googlesql::Type* type) {
  if (!type->IsExtendedType()) {
    return TypeAnnotationCode::TYPE_ANNOTATION_CODE_UNSPECIFIED;
  }
  const TypeAnnotationCode code =
      static_cast<const SpannerExtendedType*>(type)->code();
  if (code == TypeAnnotationCode::PG_NUMERIC ||
      code == TypeAnnotationCode::PG_JSONB) {
    return code;
  }
  return TypeAnnotationCode::TYPE_ANNOTATION_CODE_UNSPECIFIED;
}

// Returns the array type with elements of `element_type`, or nullptr when the
// codec does not store such arrays.
const googlesql::ArrayType* ArrayTypeForElementType(
    const googlesql::Type* element_type) {
  switch (StoredExtendedTypeCode(element_type)) {
    case TypeAnnotationCode::PG_NUMERIC:
      return GetPgNumericArrayType();
    case TypeAnnotationCode::PG_JSONB:
      return GetPgJsonbArrayType();
    default:
      return ArrayTypeForElementKind(element_type->kind());
  }
}

// Returns the type StoredExtendedTypeCode returns `code` for, or nullptr.
const googlesql::Type* TypeForStoredExtendedCode(int32_t code) {
  switch (code) {
    case TypeAnnotationCode::PG_NUMERIC:
      return GetPgNumericType();
    case TypeAnnotationCode::PG_JSONB:
      return GetPgJsonbType();
    default:
      return nullptr;
  }
}

// Writes the type of a NULL: the type kind, followed for PG.NUMERIC and
// PG.JSONB by the annotation code. Builds without those two types wrote the
// kind alone; ReadScalarType returns nullptr for that form, as those builds'
// decoder did.
void AppendScalarType(const googlesql::Type* type, std::string* out) {
  AppendInt32LE(out, static_cast<int32_t>(type->kind()));
  if (type->IsProto()) {
    AppendLengthPrefixedString(out, type->AsProto()->descriptor()->full_name());
    return;
  }
  if (type->IsEnum()) {
    AppendLengthPrefixedString(
        out, type->AsEnum()->enum_descriptor()->full_name());
    return;
  }
  const TypeAnnotationCode code = StoredExtendedTypeCode(type);
  if (code != TypeAnnotationCode::TYPE_ANNOTATION_CODE_UNSPECIFIED) {
    AppendInt32LE(out, static_cast<int32_t>(code));
  }
}

bool ConsumeLengthPrefixed(const char** data, size_t* bytes_left,
                           absl::string_view* out) {
  if (*bytes_left < sizeof(int32_t)) return false;
  const int32_t len = ReadInt32LE(*data);
  if (len < 0 || *bytes_left - sizeof(int32_t) < static_cast<size_t>(len)) {
    return false;
  }
  *out = absl::string_view(*data + sizeof(int32_t), len);
  *data += sizeof(int32_t) + static_cast<size_t>(len);
  *bytes_left -= sizeof(int32_t) + static_cast<size_t>(len);
  return true;
}

// Reads a type written by AppendScalarType and moves `data` past it. Returns
// nullptr for a type the codec cannot name.
const googlesql::Type* ReadScalarType(const char** data, size_t* bytes_left,
                                      const NamedTypeLookup& type_lookup) {
  if (*bytes_left < sizeof(int32_t)) return nullptr;
  const googlesql::TypeKind kind =
      static_cast<googlesql::TypeKind>(ReadInt32LE(*data));
  *data += sizeof(int32_t);
  *bytes_left -= sizeof(int32_t);
  if (kind == googlesql::TYPE_PROTO || kind == googlesql::TYPE_ENUM) {
    absl::string_view full_name;
    if (!ConsumeLengthPrefixed(data, bytes_left, &full_name) || !type_lookup) {
      return nullptr;
    }
    return type_lookup(full_name, kind, /*is_array=*/false);
  }
  if (kind != googlesql::TYPE_EXTENDED) {
    return TypeForKind(kind);
  }
  if (*bytes_left < sizeof(int32_t)) return nullptr;
  const int32_t code = ReadInt32LE(*data);
  *data += sizeof(int32_t);
  *bytes_left -= sizeof(int32_t);
  return TypeForStoredExtendedCode(code);
}

// Reads a 4-byte length and that many bytes. Returns false when `data` is
// shorter than the length says.
bool ReadLengthPrefixed(const char* data, size_t bytes_left,
                        absl::string_view* out) {
  return ConsumeLengthPrefixed(&data, &bytes_left, out);
}

absl::Status UnsupportedTypeError(const googlesql::Value& value) {
  return absl::UnimplementedError(absl::StrCat(
      "A value of type ", value.type()->DebugString(),
      " cannot be stored when the emulator runs with a data directory"));
}

// Appends the encoding of `value` to `result`. On an error `result` holds a
// partial encoding and must be discarded.
absl::Status AppendEncodedValue(const googlesql::Value& value,
                                std::string* result_ptr) {
  std::string& result = *result_ptr;

  if (!value.is_valid()) {
    result.push_back(static_cast<char>(kTagInvalid));
    return absl::OkStatus();
  }

  if (value.is_null()) {
    result.push_back(static_cast<char>(kTagNull));
    // Also store the type so we can reconstruct the typed null. A NULL of a
    // type the codec cannot name (PROTO, ENUM) decodes as the invalid value,
    // which is what a column that was never written reads as.
    if (value.type_kind() == googlesql::TYPE_ARRAY) {
      AppendInt32LE(&result, static_cast<int32_t>(googlesql::TYPE_ARRAY));
      AppendScalarType(value.type()->AsArray()->element_type(), &result);
    } else {
      AppendScalarType(value.type(), &result);
    }
    return absl::OkStatus();
  }

  switch (value.type_kind()) {
    case googlesql::TYPE_BOOL: {
      result.push_back(static_cast<char>(kTagBool));
      result.push_back(value.bool_value() ? 1 : 0);
      break;
    }
    case googlesql::TYPE_INT64: {
      result.push_back(static_cast<char>(kTagInt64));
      AppendInt64LE(&result, value.int64_value());
      break;
    }
    case googlesql::TYPE_FLOAT: {
      result.push_back(static_cast<char>(kTagFloat));
      AppendDoubleLE(&result, static_cast<double>(value.float_value()));
      break;
    }
    case googlesql::TYPE_DOUBLE: {
      result.push_back(static_cast<char>(kTagDouble));
      AppendDoubleLE(&result, value.double_value());
      break;
    }
    case googlesql::TYPE_STRING: {
      result.push_back(static_cast<char>(kTagString));
      AppendLengthPrefixedString(&result, value.string_value());
      break;
    }
    case googlesql::TYPE_BYTES: {
      result.push_back(static_cast<char>(kTagBytes));
      AppendLengthPrefixedString(&result, value.bytes_value());
      break;
    }
    case googlesql::TYPE_TIMESTAMP: {
      result.push_back(static_cast<char>(kTagTimestamp));
      absl::Time t = value.ToTime();
      int64_t seconds = absl::ToUnixSeconds(t);
      int32_t nanos = static_cast<int32_t>(
          absl::ToInt64Nanoseconds(t - absl::FromUnixSeconds(seconds)));
      AppendInt64LE(&result, seconds);
      AppendInt32LE(&result, nanos);
      break;
    }
    case googlesql::TYPE_DATE: {
      result.push_back(static_cast<char>(kTagDate));
      AppendInt32LE(&result, value.date_value());
      break;
    }
    case googlesql::TYPE_NUMERIC: {
      result.push_back(static_cast<char>(kTagNumeric));
      std::string serialized = value.numeric_value().SerializeAsProtoBytes();
      AppendLengthPrefixedString(&result, serialized);
      break;
    }
    case googlesql::TYPE_JSON: {
      result.push_back(static_cast<char>(kTagJson));
      std::string json_str = value.json_string();
      AppendLengthPrefixedString(&result, json_str);
      break;
    }
    case googlesql::TYPE_UUID: {
      result.push_back(static_cast<char>(kTagUuid));
      value.uuid_value().value().SerializeAndAppendToBytes(&result);
      break;
    }
    case googlesql::TYPE_TOKENLIST: {
      result.push_back(static_cast<char>(kTagTokenList));
      AppendLengthPrefixedString(&result, value.tokenlist_value().GetBytes());
      break;
    }
    case googlesql::TYPE_EXTENDED: {
      // Both PG types are stored as their normalized text.
      switch (StoredExtendedTypeCode(value.type())) {
        case TypeAnnotationCode::PG_NUMERIC: {
          GOOGLESQL_ASSIGN_OR_RETURN(const absl::Cord normalized,
                                     GetPgNumericNormalizedValue(value));
          result.push_back(static_cast<char>(kTagPgNumeric));
          AppendLengthPrefixedString(&result, std::string(normalized));
          break;
        }
        case TypeAnnotationCode::PG_JSONB: {
          GOOGLESQL_ASSIGN_OR_RETURN(const absl::Cord normalized,
                                     GetPgJsonbNormalizedValue(value));
          result.push_back(static_cast<char>(kTagPgJsonb));
          AppendLengthPrefixedString(&result, std::string(normalized));
          break;
        }
        default:
          return UnsupportedTypeError(value);
      }
      break;
    }
    case googlesql::TYPE_PROTO: {
      result.push_back(static_cast<char>(kTagProto));
      AppendLengthPrefixedString(
          &result, value.type()->AsProto()->descriptor()->full_name());
      AppendLengthPrefixedString(&result, std::string(value.ToCord()));
      break;
    }
    case googlesql::TYPE_ENUM: {
      result.push_back(static_cast<char>(kTagEnum));
      AppendLengthPrefixedString(
          &result, value.type()->AsEnum()->enum_descriptor()->full_name());
      AppendInt32LE(&result, value.enum_value());
      break;
    }
    case googlesql::TYPE_ARRAY: {
      const googlesql::Type* element_type =
          value.type()->AsArray()->element_type();
      if (element_type->IsProto() || element_type->IsEnum()) {
        result.push_back(static_cast<char>(kTagNamedArray));
        AppendInt32LE(&result, static_cast<int32_t>(element_type->kind()));
        std::string full_name(
            element_type->IsProto()
                ? element_type->AsProto()->descriptor()->full_name()
                : element_type->AsEnum()->enum_descriptor()->full_name());
        AppendLengthPrefixedString(&result, full_name);
      } else {
        if (ArrayTypeForElementType(element_type) == nullptr) {
          return UnsupportedTypeError(value);
        }
        const TypeAnnotationCode pg_code = StoredExtendedTypeCode(element_type);
        if (pg_code != TypeAnnotationCode::TYPE_ANNOTATION_CODE_UNSPECIFIED) {
          result.push_back(static_cast<char>(kTagPgArray));
          AppendInt32LE(&result, static_cast<int32_t>(pg_code));
        } else {
          result.push_back(static_cast<char>(kTagArray));
          AppendInt32LE(&result, static_cast<int32_t>(element_type->kind()));
        }
      }
      AppendInt32LE(&result, value.num_elements());
      for (int i = 0; i < value.num_elements(); ++i) {
        std::string element;
        GOOGLESQL_RETURN_IF_ERROR(
            AppendEncodedValue(value.element(i), &element));
        AppendLengthPrefixedString(&result, element);
      }
      break;
    }
    default: {
      return UnsupportedTypeError(value);
    }
  }

  return absl::OkStatus();
}

}  // namespace

absl::StatusOr<std::string> EncodeValue(const googlesql::Value& value) {
  std::string result;
  GOOGLESQL_RETURN_IF_ERROR(AppendEncodedValue(value, &result));
  return result;
}

googlesql::Value DecodeValue(const std::string& encoded) {
  return DecodeValue(encoded, nullptr);
}

googlesql::Value DecodeValue(const std::string& encoded,
                             const NamedTypeLookup& type_lookup) {
  if (encoded.empty()) {
    return googlesql::Value();
  }

  const char* data = encoded.data();
  const size_t size = encoded.size();
  uint8_t tag = static_cast<uint8_t>(data[0]);
  data++;
  const size_t remaining = size - 1;

  switch (tag) {
    case kTagInvalid:
      return googlesql::Value();

    case kTagNull: {
      if (remaining < 4) return googlesql::Value();
      if (static_cast<googlesql::TypeKind>(ReadInt32LE(data)) ==
          googlesql::TYPE_ARRAY) {
        const char* cursor = data + sizeof(int32_t);
        size_t bytes_left = remaining - sizeof(int32_t);
        const googlesql::Type* element_type =
            ReadScalarType(&cursor, &bytes_left, type_lookup);
        if (element_type == nullptr) return googlesql::Value();
        const googlesql::ArrayType* array_type = nullptr;
        if (element_type->IsProto() || element_type->IsEnum()) {
          if (!type_lookup) return googlesql::Value();
          std::string full_name(
              element_type->IsProto()
                  ? element_type->AsProto()->descriptor()->full_name()
                  : element_type->AsEnum()->enum_descriptor()->full_name());
          const googlesql::Type* resolved =
              type_lookup(full_name, element_type->kind(), /*is_array=*/true);
          array_type = resolved ? resolved->AsArray() : nullptr;
        } else {
          array_type = ArrayTypeForElementType(element_type);
        }
        if (array_type == nullptr) return googlesql::Value();
        return googlesql::values::Null(array_type);
      }
      const char* cursor = data;
      size_t bytes_left = remaining;
      const googlesql::Type* type =
          ReadScalarType(&cursor, &bytes_left, type_lookup);
      if (type == nullptr) return googlesql::Value();
      return googlesql::values::Null(type);
    }

    case kTagBool:
      if (remaining < 1) return googlesql::Value();
      return googlesql::values::Bool(data[0] != 0);

    case kTagInt64:
      if (remaining < 8) return googlesql::Value();
      return googlesql::values::Int64(ReadInt64LE(data));

    case kTagFloat:
      if (remaining < 8) return googlesql::Value();
      return googlesql::values::Float(static_cast<float>(ReadDoubleLE(data)));

    case kTagDouble:
      if (remaining < 8) return googlesql::Value();
      return googlesql::values::Double(ReadDoubleLE(data));

    case kTagString: {
      if (remaining < 4) return googlesql::Value();
      int32_t len = ReadInt32LE(data);
      if (len < 0) return googlesql::Value();
      data += sizeof(int32_t);
      if (remaining < 4 + static_cast<size_t>(len)) return googlesql::Value();
      return googlesql::values::String(std::string(data, len));
    }

    case kTagBytes: {
      if (remaining < 4) return googlesql::Value();
      int32_t len = ReadInt32LE(data);
      if (len < 0) return googlesql::Value();
      data += sizeof(int32_t);
      if (remaining < 4 + static_cast<size_t>(len)) return googlesql::Value();
      return googlesql::values::Bytes(std::string(data, len));
    }

    case kTagTimestamp: {
      if (remaining < 12) return googlesql::Value();
      int64_t seconds = ReadInt64LE(data);
      data += sizeof(int64_t);
      int32_t nanos = ReadInt32LE(data);
      absl::Time t =
          absl::FromUnixSeconds(seconds) + absl::Nanoseconds(nanos);
      return googlesql::values::Timestamp(t);
    }

    case kTagDate:
      if (remaining < 4) return googlesql::Value();
      return googlesql::values::Date(ReadInt32LE(data));

    case kTagNumeric: {
      if (remaining < 4) return googlesql::Value();
      int32_t len = ReadInt32LE(data);
      if (len < 0) return googlesql::Value();
      data += sizeof(int32_t);
      if (remaining < 4 + static_cast<size_t>(len)) return googlesql::Value();
      auto status_or =
          googlesql::NumericValue::DeserializeFromProtoBytes(
              absl::string_view(data, len));
      if (status_or.ok()) {
        return googlesql::values::Numeric(status_or.value());
      }
      return googlesql::Value();
    }

    case kTagJson: {
      if (remaining < 4) return googlesql::Value();
      int32_t len = ReadInt32LE(data);
      if (len < 0) return googlesql::Value();
      data += sizeof(int32_t);
      if (remaining < 4 + static_cast<size_t>(len)) return googlesql::Value();
      auto json_value = googlesql::JSONValue::ParseJSONString(
          std::string(data, len));
      if (!json_value.ok()) return googlesql::Value();
      return googlesql::values::Json(std::move(json_value).value());
    }

    case kTagUuid: {
      if (remaining != 16) return googlesql::Value();
      auto uuid = googlesql::UuidValue::DeserializeFromBytes(
          absl::string_view(data, remaining));
      if (!uuid.ok()) return googlesql::Value();
      return googlesql::Value::Uuid(*uuid);
    }

    case kTagTokenList: {
      absl::string_view bytes;
      if (!ReadLengthPrefixed(data, remaining, &bytes)) {
        return googlesql::Value();
      }
      return googlesql::Value::TokenList(
          googlesql::tokens::TokenList::FromBytesUnvalidated(
              std::string(bytes)));
    }

    case kTagPgNumeric: {
      absl::string_view normalized;
      if (!ReadLengthPrefixed(data, remaining, &normalized)) {
        return googlesql::Value();
      }
      return CreatePgNumericValueFromNormalized(absl::Cord(normalized));
    }

    case kTagPgJsonb: {
      absl::string_view normalized;
      if (!ReadLengthPrefixed(data, remaining, &normalized)) {
        return googlesql::Value();
      }
      return CreatePgJsonbValueFromNormalized(absl::Cord(normalized));
    }

    case kTagProto: {
      const char* cursor = data;
      size_t bytes_left = remaining;
      absl::string_view full_name;
      absl::string_view proto_bytes;
      if (!ConsumeLengthPrefixed(&cursor, &bytes_left, &full_name) ||
          !ConsumeLengthPrefixed(&cursor, &bytes_left, &proto_bytes) ||
          !type_lookup) {
        return googlesql::Value();
      }
      const googlesql::Type* type =
          type_lookup(full_name, googlesql::TYPE_PROTO, /*is_array=*/false);
      if (type == nullptr || !type->IsProto()) return googlesql::Value();
      return googlesql::values::Proto(type->AsProto(), absl::Cord(proto_bytes));
    }

    case kTagEnum: {
      const char* cursor = data;
      size_t bytes_left = remaining;
      absl::string_view full_name;
      if (!ConsumeLengthPrefixed(&cursor, &bytes_left, &full_name) ||
          bytes_left < sizeof(int32_t) || !type_lookup) {
        return googlesql::Value();
      }
      int32_t enum_val = ReadInt32LE(cursor);
      const googlesql::Type* type =
          type_lookup(full_name, googlesql::TYPE_ENUM, /*is_array=*/false);
      if (type == nullptr || !type->IsEnum()) return googlesql::Value();
      return googlesql::values::Enum(type->AsEnum(), enum_val);
    }

    case kTagArray:
    case kTagPgArray:
    case kTagNamedArray: {
      const googlesql::Type* element_type = nullptr;
      const googlesql::ArrayType* array_type = nullptr;
      const char* cursor = data;
      size_t bytes_left = remaining;
      if (tag == kTagNamedArray) {
        if (bytes_left < sizeof(int32_t)) return googlesql::Value();
        const googlesql::TypeKind elem_kind =
            static_cast<googlesql::TypeKind>(ReadInt32LE(cursor));
        cursor += sizeof(int32_t);
        bytes_left -= sizeof(int32_t);
        absl::string_view full_name;
        if (!ConsumeLengthPrefixed(&cursor, &bytes_left, &full_name) ||
            !type_lookup) {
          return googlesql::Value();
        }
        element_type = type_lookup(full_name, elem_kind, /*is_array=*/false);
        const googlesql::Type* arr =
            type_lookup(full_name, elem_kind, /*is_array=*/true);
        if (element_type == nullptr || arr == nullptr || !arr->IsArray()) {
          return googlesql::Value();
        }
        array_type = arr->AsArray();
      } else {
        if (bytes_left < sizeof(int32_t)) return googlesql::Value();
        const int32_t element_code = ReadInt32LE(cursor);
        cursor += sizeof(int32_t);
        bytes_left -= sizeof(int32_t);
        element_type =
            tag == kTagPgArray
                ? TypeForStoredExtendedCode(element_code)
                : TypeForKind(static_cast<googlesql::TypeKind>(element_code));
        if (element_type == nullptr) return googlesql::Value();
        array_type = ArrayTypeForElementType(element_type);
        if (array_type == nullptr) return googlesql::Value();
      }

      if (bytes_left < sizeof(int32_t)) return googlesql::Value();
      int32_t num_elements = ReadInt32LE(cursor);
      if (num_elements < 0) return googlesql::Value();
      cursor += sizeof(int32_t);
      bytes_left -= sizeof(int32_t);
      // Every element takes at least its 4-byte length.
      if (static_cast<size_t>(num_elements) > bytes_left / sizeof(int32_t)) {
        return googlesql::Value();
      }

      std::vector<googlesql::Value> elements;
      elements.reserve(num_elements);
      for (int i = 0; i < num_elements; ++i) {
        if (bytes_left < 4) return googlesql::Value();
        int32_t len = ReadInt32LE(cursor);
        if (len < 0) return googlesql::Value();
        cursor += sizeof(int32_t);
        bytes_left -= sizeof(int32_t);
        if (bytes_left < static_cast<size_t>(len)) return googlesql::Value();

        googlesql::Value element =
            DecodeValue(std::string(cursor, len), type_lookup);
        if (!element.is_valid()) return googlesql::Value();
        if (!element.is_null() && !element.type()->Equals(element_type)) {
          return googlesql::Value();
        }
        elements.push_back(std::move(element));
        cursor += len;
        bytes_left -= len;
      }

      auto array_or = googlesql::Value::MakeArray(array_type, elements);
      if (!array_or.ok()) return googlesql::Value();
      return std::move(array_or).value();
    }

    default:
      return googlesql::Value();
  }
}

}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
