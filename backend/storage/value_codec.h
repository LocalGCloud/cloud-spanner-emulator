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

#ifndef THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_VALUE_CODEC_H_
#define THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_VALUE_CODEC_H_

#include <functional>
#include <string>

#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "googlesql/public/types/type.h"
#include "googlesql/public/value.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {

// Resolves a named PROTO or ENUM type (or its ARRAY type when is_array is true)
// from the database's ProtoBundle during decode. Returns nullptr if unknown.
using NamedTypeLookup = std::function<const googlesql::Type*(
    absl::string_view full_name, googlesql::TypeKind kind, bool is_array)>;

// Serializes a googlesql::Value to a byte string for storage in LevelDB.
// The encoding uses a type prefix byte followed by the value bytes.
// An invalid (unset) value is encoded as a single 0x00 byte.
// A NULL value is encoded as 0x01 followed by its type, so that the correct
// typed null can be reconstructed on decode.
//
// PROTO and ENUM values store their fully-qualified descriptor name alongside
// their serialized payload or enum number so a matching NamedTypeLookup can
// reconstruct them on decode. A non-NULL value of a type without an encoding
// returns UNIMPLEMENTED: the caller fails that write and the emulator keeps
// running.
absl::StatusOr<std::string> EncodeValue(const googlesql::Value& value);

// Deserializes a googlesql::Value from a byte string. Returns the invalid
// value for bytes EncodeValue did not write, or when a named PROTO/ENUM type
// cannot be resolved by `type_lookup`.
googlesql::Value DecodeValue(const std::string& encoded);
googlesql::Value DecodeValue(const std::string& encoded,
                             const NamedTypeLookup& type_lookup);

}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google

#endif  // THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_VALUE_CODEC_H_
