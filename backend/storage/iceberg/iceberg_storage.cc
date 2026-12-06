//
// Copyright 2026 Google LLC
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

#include "backend/storage/iceberg/iceberg_storage.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/cord.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "backend/common/ids.h"
#include "backend/datamodel/key.h"
#include "backend/datamodel/key_range.h"
#include "backend/schema/catalog/column.h"
#include "backend/schema/catalog/index.h"
#include "backend/schema/catalog/schema.h"
#include "backend/schema/catalog/table.h"
#include "backend/storage/iceberg/iceberg_table.h"
#include "backend/storage/iceberg/parquet_codec.h"
#include "backend/storage/iceberg/wal.h"
#include "backend/storage/iterator.h"
#include "backend/storage/value_codec.h"
#include "google/spanner/v1/type.pb.h"
#include "googlesql/base/status_macros.h"
#include "googlesql/public/json_value.h"
#include "googlesql/public/numeric_value.h"
#include "googlesql/public/simple_token_list.h"
#include "googlesql/public/types/type.h"
#include "googlesql/public/uuid_value.h"
#include "googlesql/public/value.h"
#include "nlohmann/json.hpp"
#include "third_party/spanner_pg/datatypes/extended/pg_jsonb_type.h"
#include "third_party/spanner_pg/datatypes/extended/pg_numeric_type.h"
#include "third_party/spanner_pg/datatypes/extended/spanner_extended_type.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {
namespace iceberg {

namespace {

using json = nlohmann::json;
using ::google::spanner::v1::TypeAnnotationCode;
using ::postgres_translator::spangres::datatypes::
    CreatePgJsonbValueFromNormalized;
using ::postgres_translator::spangres::datatypes::
    CreatePgNumericValueFromNormalized;
using ::postgres_translator::spangres::datatypes::GetPgJsonbNormalizedValue;
using ::postgres_translator::spangres::datatypes::GetPgNumericNormalizedValue;
using ::postgres_translator::spangres::datatypes::SpannerExtendedType;

constexpr char kFormatFileName[] = "format.json";
constexpr char kSourceFileName[] = "source.json";
constexpr char kFormatId[] = "iceberg-wal-v1";
constexpr uint64_t kAutoCheckpointCommits = 5000;
constexpr uint64_t kAutoCheckpointWalBytes = 16ULL * 1024 * 1024;

absl::Status WriteJsonAtomic(const std::filesystem::path& path,
                             const json& doc) {
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
      return absl::InternalError(
          absl::StrCat("Failed to create dir: ", ec.message()));
    }
  }
  std::filesystem::path tmp = path;
  tmp += ".tmp";
  {
    std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      return absl::InternalError(
          absl::StrCat("Failed to open temp file ", tmp.string()));
    }
    std::string body = doc.dump(2);
    ofs.write(body.data(), static_cast<std::streamsize>(body.size()));
    ofs.flush();
    if (!ofs.good()) {
      return absl::InternalError(
          absl::StrCat("Failed to write temp file ", tmp.string()));
    }
  }
  std::filesystem::rename(tmp, path, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    return absl::InternalError(
        absl::StrCat("Failed to rename ", tmp.string(), ": ", ec.message()));
  }
  return absl::OkStatus();
}

absl::StatusOr<json> ReadJsonFile(const std::filesystem::path& path) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return absl::NotFoundError(
        absl::StrCat("Cannot open JSON file: ", path.string()));
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  json parsed = json::parse(oss.str(), nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return absl::DataLossError(
        absl::StrCat("Corrupted JSON file: ", path.string()));
  }
  return parsed;
}

bool IsPgExtendedType(const googlesql::Type* type, TypeAnnotationCode code) {
  if (type == nullptr || !type->IsExtendedType()) return false;
  const auto* ext = dynamic_cast<const SpannerExtendedType*>(type);
  return ext != nullptr && ext->code() == code;
}

// Maps a scalar googlesql::Type to Parquet + Iceberg v3 column metadata.
void MapScalarType(const googlesql::Type* type, ParquetPhysicalType* ptype,
                   ParquetLogicalKind* lkind, std::string* iceberg_type,
                   std::string* spanner_type) {
  *spanner_type = "";
  if (IsPgExtendedType(type, TypeAnnotationCode::PG_NUMERIC)) {
    *ptype = ParquetPhysicalType::kByteArray;
    *lkind = ParquetLogicalKind::kString;
    *iceberg_type = "string";
    *spanner_type = "PG.NUMERIC";
    return;
  }
  if (IsPgExtendedType(type, TypeAnnotationCode::PG_JSONB)) {
    *ptype = ParquetPhysicalType::kByteArray;
    *lkind = ParquetLogicalKind::kJson;
    *iceberg_type = "string";
    *spanner_type = "PG.JSONB";
    return;
  }
  switch (type->kind()) {
    case googlesql::TYPE_BOOL:
      *ptype = ParquetPhysicalType::kBoolean;
      *lkind = ParquetLogicalKind::kNone;
      *iceberg_type = "boolean";
      return;
    case googlesql::TYPE_INT64:
      *ptype = ParquetPhysicalType::kInt64;
      *lkind = ParquetLogicalKind::kNone;
      *iceberg_type = "long";
      return;
    case googlesql::TYPE_FLOAT:
      *ptype = ParquetPhysicalType::kFloat;
      *lkind = ParquetLogicalKind::kNone;
      *iceberg_type = "float";
      return;
    case googlesql::TYPE_DOUBLE:
      *ptype = ParquetPhysicalType::kDouble;
      *lkind = ParquetLogicalKind::kNone;
      *iceberg_type = "double";
      return;
    case googlesql::TYPE_STRING:
      *ptype = ParquetPhysicalType::kByteArray;
      *lkind = ParquetLogicalKind::kString;
      *iceberg_type = "string";
      return;
    case googlesql::TYPE_BYTES:
      *ptype = ParquetPhysicalType::kByteArray;
      *lkind = ParquetLogicalKind::kNone;
      *iceberg_type = "binary";
      return;
    case googlesql::TYPE_DATE:
      *ptype = ParquetPhysicalType::kInt32;
      *lkind = ParquetLogicalKind::kDate;
      *iceberg_type = "date";
      return;
    case googlesql::TYPE_TIMESTAMP:
      *ptype = ParquetPhysicalType::kInt64;
      *lkind = ParquetLogicalKind::kTimestampNanos;
      *iceberg_type = "timestamptz_ns";
      return;
    case googlesql::TYPE_NUMERIC:
      *ptype = ParquetPhysicalType::kByteArray;
      *lkind = ParquetLogicalKind::kString;
      *iceberg_type = "string";
      *spanner_type = "NUMERIC";
      return;
    case googlesql::TYPE_JSON:
      *ptype = ParquetPhysicalType::kByteArray;
      *lkind = ParquetLogicalKind::kJson;
      *iceberg_type = "string";
      *spanner_type = "JSON";
      return;
    case googlesql::TYPE_PROTO:
      *ptype = ParquetPhysicalType::kByteArray;
      *lkind = ParquetLogicalKind::kNone;
      *iceberg_type = "binary";
      *spanner_type =
          absl::StrCat("PROTO:", type->AsProto()->descriptor()->full_name());
      return;
    case googlesql::TYPE_ENUM:
      *ptype = ParquetPhysicalType::kInt64;
      *lkind = ParquetLogicalKind::kNone;
      *iceberg_type = "long";
      *spanner_type =
          absl::StrCat("ENUM:", type->AsEnum()->enum_descriptor()->full_name());
      return;
    case googlesql::TYPE_TOKENLIST:
      *ptype = ParquetPhysicalType::kByteArray;
      *lkind = ParquetLogicalKind::kNone;
      *iceberg_type = "binary";
      *spanner_type = "TOKENLIST";
      return;
    case googlesql::TYPE_INTERVAL:
      *ptype = ParquetPhysicalType::kByteArray;
      *lkind = ParquetLogicalKind::kString;
      *iceberg_type = "string";
      *spanner_type = "INTERVAL";
      return;
    case googlesql::TYPE_UUID:
      *ptype = ParquetPhysicalType::kByteArray;
      *lkind = ParquetLogicalKind::kString;
      *iceberg_type = "string";
      *spanner_type = "UUID";
      return;
    default:
      *ptype = ParquetPhysicalType::kByteArray;
      *lkind = ParquetLogicalKind::kString;
      *iceberg_type = "string";
      *spanner_type = type->DebugString();
      return;
  }
}

ParquetCell ScalarValueToParquetCell(const googlesql::Value& val) {
  if (!val.is_valid() || val.is_null()) {
    return ParquetCell::Null();
  }
  const googlesql::Type* type = val.type();
  if (IsPgExtendedType(type, TypeAnnotationCode::PG_NUMERIC)) {
    auto norm = GetPgNumericNormalizedValue(val);
    return norm.ok() ? ParquetCell::Bytes(std::string(*norm))
                     : ParquetCell::Null();
  }
  if (IsPgExtendedType(type, TypeAnnotationCode::PG_JSONB)) {
    auto norm = GetPgJsonbNormalizedValue(val);
    return norm.ok() ? ParquetCell::Bytes(std::string(*norm))
                     : ParquetCell::Null();
  }
  switch (type->kind()) {
    case googlesql::TYPE_BOOL:
      return ParquetCell::Bool(val.bool_value());
    case googlesql::TYPE_INT64:
      return ParquetCell::Int64(val.int64_value());
    case googlesql::TYPE_FLOAT:
      return ParquetCell::Float(val.float_value());
    case googlesql::TYPE_DOUBLE:
      return ParquetCell::Double(val.double_value());
    case googlesql::TYPE_STRING:
      return ParquetCell::Bytes(val.string_value());
    case googlesql::TYPE_BYTES:
      return ParquetCell::Bytes(val.bytes_value());
    case googlesql::TYPE_DATE:
      return ParquetCell::Int32(val.date_value());
    case googlesql::TYPE_TIMESTAMP:
      return ParquetCell::Int64(absl::ToUnixNanos(val.ToTime()));
    case googlesql::TYPE_NUMERIC:
      return ParquetCell::Bytes(val.numeric_value().ToString());
    case googlesql::TYPE_JSON:
      return ParquetCell::Bytes(val.is_validated_json()
                                    ? val.json_value().ToString()
                                    : val.json_value_unparsed());
    case googlesql::TYPE_PROTO:
      return ParquetCell::Bytes(std::string(val.ToCord()));
    case googlesql::TYPE_ENUM:
      return ParquetCell::Int64(val.enum_value());
    case googlesql::TYPE_TOKENLIST:
      return ParquetCell::Bytes(
          std::string(val.tokenlist_value().GetBytes()));
    case googlesql::TYPE_INTERVAL:
      return ParquetCell::Bytes(val.interval_value().ToString());
    case googlesql::TYPE_UUID: {
      auto u = val.uuid_value();
      return u.ok() ? ParquetCell::Bytes(u->ToString()) : ParquetCell::Null();
    }
    default:
      return ParquetCell::Bytes(val.DebugString());
  }
}

ParquetCell ValueToParquetCell(const googlesql::Value& val) {
  if (!val.is_valid() || val.is_null()) {
    return ParquetCell::Null();
  }
  if (val.type()->IsArray()) {
    std::vector<ParquetCell> elems;
    elems.reserve(val.num_elements());
    for (int i = 0; i < val.num_elements(); ++i) {
      elems.push_back(ScalarValueToParquetCell(val.element(i)));
    }
    return ParquetCell::List(std::move(elems));
  }
  return ScalarValueToParquetCell(val);
}

absl::StatusOr<googlesql::Value> ParquetCellToScalarValue(
    const ParquetCell& cell, const ParquetColumnSpec& pq_spec,
    const googlesql::Type* target_type) {
  if (cell.is_null) {
    return googlesql::Value::Null(target_type);
  }
  if (IsPgExtendedType(target_type, TypeAnnotationCode::PG_NUMERIC)) {
    return CreatePgNumericValueFromNormalized(absl::Cord(cell.bytes_val));
  }
  if (IsPgExtendedType(target_type, TypeAnnotationCode::PG_JSONB)) {
    return CreatePgJsonbValueFromNormalized(absl::Cord(cell.bytes_val));
  }
  switch (target_type->kind()) {
    case googlesql::TYPE_BOOL:
      return googlesql::Value::Bool(cell.bool_val);
    case googlesql::TYPE_INT64:
      if (pq_spec.physical_type == ParquetPhysicalType::kInt32) {
        return googlesql::Value::Int64(cell.int32_val);
      }
      return googlesql::Value::Int64(cell.int64_val);
    case googlesql::TYPE_FLOAT:
      return googlesql::Value::Float(cell.float_val);
    case googlesql::TYPE_DOUBLE:
      if (pq_spec.physical_type == ParquetPhysicalType::kFloat) {
        return googlesql::Value::Double(cell.float_val);
      }
      return googlesql::Value::Double(cell.double_val);
    case googlesql::TYPE_STRING:
      return googlesql::Value::String(cell.bytes_val);
    case googlesql::TYPE_BYTES:
      return googlesql::Value::Bytes(cell.bytes_val);
    case googlesql::TYPE_DATE:
      return googlesql::Value::Date(cell.int32_val);
    case googlesql::TYPE_TIMESTAMP:
      if (pq_spec.logical_kind == ParquetLogicalKind::kTimestampMicros) {
        return googlesql::Value::Timestamp(absl::FromUnixMicros(cell.int64_val));
      }
      return googlesql::Value::Timestamp(absl::FromUnixNanos(cell.int64_val));
    case googlesql::TYPE_NUMERIC: {
      GOOGLESQL_ASSIGN_OR_RETURN(
          auto num, googlesql::NumericValue::FromString(cell.bytes_val));
      return googlesql::Value::Numeric(num);
    }
    case googlesql::TYPE_JSON: {
      GOOGLESQL_ASSIGN_OR_RETURN(
          auto jv, googlesql::JSONValue::ParseJSONString(cell.bytes_val));
      return googlesql::Value::Json(std::move(jv));
    }
    case googlesql::TYPE_PROTO:
      return googlesql::Value::Proto(target_type->AsProto(),
                                     absl::Cord(cell.bytes_val));
    case googlesql::TYPE_ENUM:
      return googlesql::Value::Enum(target_type->AsEnum(),
                                    static_cast<int32_t>(cell.int64_val));
    case googlesql::TYPE_UUID: {
      GOOGLESQL_ASSIGN_OR_RETURN(
          auto u, googlesql::UuidValue::FromString(cell.bytes_val));
      return googlesql::Value::Uuid(u);
    }
    default:
      return absl::UnimplementedError(
          absl::StrCat("Unsupported Parquet->Spanner seed type: ",
                       target_type->DebugString()));
  }
}

absl::StatusOr<googlesql::Value> ParquetCellToValue(
    const ParquetCell& cell, const ParquetColumnSpec& pq_spec,
    const googlesql::Type* target_type) {
  if (cell.is_null) {
    return googlesql::Value::Null(target_type);
  }
  if (target_type->IsArray()) {
    const googlesql::Type* elem_type = target_type->AsArray()->element_type();
    std::vector<googlesql::Value> elems;
    elems.reserve(cell.list_elements.size());
    for (const auto& ec : cell.list_elements) {
      GOOGLESQL_ASSIGN_OR_RETURN(
          auto ev, ParquetCellToScalarValue(ec, pq_spec, elem_type));
      elems.push_back(std::move(ev));
    }
    return googlesql::Value::MakeArray(target_type->AsArray(), std::move(elems));
  }
  return ParquetCellToScalarValue(cell, pq_spec, target_type);
}

bool IsUserTable(const Table* table) {
  return table != nullptr && table->owner_index() == nullptr &&
         table->owner_change_stream() == nullptr &&
         table->owner_queue() == nullptr;
}

IcebergTableSchema BuildIcebergTableSchema(const Table* table,
                                           const Schema* schema) {
  IcebergTableSchema out;
  out.table_name = table->Name();
  out.dialect =
      schema->dialect() == database_api::DatabaseDialect::POSTGRESQL
          ? "POSTGRESQL"
          : "GOOGLE_STANDARD_SQL";

  absl::flat_hash_set<std::string> pk_names;
  for (const KeyColumn* kc : table->primary_key()) {
    pk_names.insert(kc->column()->Name());
  }

  int32_t next_field_id = 1;
  int32_t next_elem_id = 10001;
  for (const Column* col : table->columns()) {
    IcebergColumnDef def;
    def.parquet.name = col->Name();
    def.parquet.field_id = next_field_id++;
    def.parquet.nullable = col->is_nullable();
    def.is_primary_key = pk_names.contains(col->Name());

    const googlesql::Type* type = col->GetType();
    if (type->IsArray()) {
      def.parquet.is_list = true;
      def.parquet.element_field_id = next_elem_id++;
      MapScalarType(type->AsArray()->element_type(), &def.parquet.physical_type,
                    &def.parquet.logical_kind, &def.iceberg_type,
                    &def.spanner_type);
    } else {
      def.parquet.is_list = false;
      MapScalarType(type, &def.parquet.physical_type, &def.parquet.logical_kind,
                    &def.iceberg_type, &def.spanner_type);
    }
    out.columns.push_back(std::move(def));
  }
  return out;
}

std::optional<std::filesystem::path> FindTableDir(
    const std::filesystem::path& base_dir, const std::string& table_name) {
  std::error_code ec;
  std::filesystem::path exact = base_dir / table_name;
  if (std::filesystem::exists(exact, ec) &&
      std::filesystem::is_directory(exact, ec)) {
    return exact;
  }
  std::string lower_target = absl::AsciiStrToLower(table_name);
  if (!std::filesystem::exists(base_dir, ec)) return std::nullopt;
  for (const auto& entry : std::filesystem::directory_iterator(base_dir, ec)) {
    if (entry.is_directory() &&
        absl::AsciiStrToLower(entry.path().filename().string()) ==
            lower_target) {
      return entry.path();
    }
  }
  return std::nullopt;
}

}  // namespace

bool IcebergStorage::IsIcebergDirectory(
    const std::filesystem::path& storage_dir) {
  std::error_code ec;
  return std::filesystem::exists(storage_dir / kFormatFileName, ec);
}

bool IcebergStorage::IsLevelDbDirectory(
    const std::filesystem::path& storage_dir) {
  std::error_code ec;
  return std::filesystem::exists(storage_dir / "CURRENT", ec);
}

absl::Status IcebergStorage::ValidateDirectory(
    const std::filesystem::path& storage_dir) {
  std::error_code ec;
  if (!std::filesystem::exists(storage_dir, ec) ||
      !std::filesystem::is_directory(storage_dir, ec)) {
    return absl::NotFoundError(
        absl::StrCat("Iceberg storage directory missing: ",
                     storage_dir.string()));
  }
  GOOGLESQL_ASSIGN_OR_RETURN(json fmt,
                             ReadJsonFile(storage_dir / kFormatFileName));
  if (!fmt.contains("format") || fmt["format"] != kFormatId) {
    return absl::DataLossError(
        absl::StrCat("Unsupported Iceberg storage format in ",
                     storage_dir.string()));
  }
  GOOGLESQL_RETURN_IF_ERROR(WalLog::ValidateDirectory(storage_dir / "wal"));
  std::filesystem::path iceberg_dir = storage_dir / "iceberg";
  if (std::filesystem::exists(iceberg_dir, ec)) {
    for (const auto& entry :
         std::filesystem::directory_iterator(iceberg_dir, ec)) {
      if (entry.is_directory()) {
        GOOGLESQL_RETURN_IF_ERROR(ValidateIcebergTableDir(entry.path()));
      }
    }
  }
  return absl::OkStatus();
}

absl::StatusOr<std::unique_ptr<IcebergStorage>> IcebergStorage::Create(
    const std::string& storage_dir, bool fsync_wal) {
  std::filesystem::path dir(storage_dir);
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) {
    return absl::InternalError(absl::StrCat(
        "Failed to create Iceberg storage directory ", storage_dir, ": ",
        ec.message()));
  }

  // Validate or create format.json.
  std::filesystem::path fmt_path = dir / kFormatFileName;
  if (std::filesystem::exists(fmt_path, ec)) {
    GOOGLESQL_ASSIGN_OR_RETURN(json fmt, ReadJsonFile(fmt_path));
    if (!fmt.contains("format") || fmt["format"] != kFormatId) {
      return absl::DataLossError(
          absl::StrCat("Unsupported Iceberg storage format in ", storage_dir));
    }
  } else {
    json fmt = {
        {"format", kFormatId},
        {"version", 1},
        {"iceberg_format_version", 3},
    };
    GOOGLESQL_RETURN_IF_ERROR(WriteJsonAtomic(fmt_path, fmt));
  }

  // Load optional source.json (for base-overlay / read-only / seed data).
  StorageSourceConfig source_config;
  std::filesystem::path source_path = dir / kSourceFileName;
  if (std::filesystem::exists(source_path, ec)) {
    GOOGLESQL_ASSIGN_OR_RETURN(json src, ReadJsonFile(source_path));
    if (src.contains("mode") && src["mode"].is_string()) {
      source_config.mode = src["mode"].get<std::string>();
    }
    if (src.contains("read_only") && src["read_only"].is_boolean()) {
      source_config.read_only = src["read_only"].get<bool>();
    }
    if (src.contains("base_iceberg_dir") &&
        src["base_iceberg_dir"].is_string()) {
      source_config.base_iceberg_dir =
          src["base_iceberg_dir"].get<std::string>();
    }
  } else if (std::filesystem::exists(dir / "base-iceberg", ec) &&
             std::filesystem::is_directory(dir / "base-iceberg", ec)) {
    source_config.mode = "overlay";
    source_config.base_iceberg_dir = (dir / "base-iceberg").string();
  }

  GOOGLESQL_ASSIGN_OR_RETURN(WalLog wal, WalLog::Open(dir / "wal", fsync_wal));

  return std::unique_ptr<IcebergStorage>(
      new IcebergStorage(std::move(dir), std::move(wal),
                         std::move(source_config)));
}

IcebergStorage::IcebergStorage(std::filesystem::path storage_dir, WalLog wal,
                               StorageSourceConfig source_config)
    : storage_dir_(std::move(storage_dir)),
      source_config_(std::move(source_config)),
      wal_(std::move(wal)) {}

IcebergStorage::~IcebergStorage() {
  absl::MutexLock lock(&mu_);
  if (dirty_since_checkpoint_ && schema_provider_ != nullptr) {
    const Schema* schema = schema_provider_();
    if (schema != nullptr && loaded_) {
      absl::Status st = MaterializeIcebergTablesLocked(
          storage_dir_ / "iceberg", schema, absl::InfiniteFuture());
      if (!st.ok()) {
        LOG(WARNING) << "Failed to flush Iceberg v3 checkpoint on close for "
                     << storage_dir_ << ": " << st;
      }
    }
  }
  wal_.Close();
}

void IcebergStorage::SetSchemaProvider(SchemaProvider provider) {
  absl::MutexLock lock(&mu_);
  schema_provider_ = std::move(provider);
  if (!source_config_.base_iceberg_dir.empty() &&
      schema_provider_ != nullptr) {
    const Schema* schema = schema_provider_();
    if (schema != nullptr) {
      absl::Status st = EnsureLoadedLocked();
      if (!st.ok()) {
        LOG(ERROR) << "Failed to load Iceberg base/WAL for " << storage_dir_
                   << ": " << st;
      }
    }
  }
}

void IcebergStorage::SetNamedTypeLookup(NamedTypeLookup lookup) {
  absl::MutexLock lock(&mu_);
  named_type_lookup_ = std::move(lookup);
}

absl::Status IcebergStorage::EnsureLoaded() const {
  absl::MutexLock lock(&mu_);
  return EnsureLoadedLocked();
}

absl::Status IcebergStorage::EnsureLoadedLocked() const {
  // Always check if any newly created user tables have base Iceberg seed data.
  if (!source_config_.base_iceberg_dir.empty() && schema_provider_ != nullptr) {
    const Schema* schema = schema_provider_();
    if (schema != nullptr) {
      GOOGLESQL_RETURN_IF_ERROR(LoadBaseIcebergLocked(schema));
    }
  }
  if (loaded_) {
    return absl::OkStatus();
  }

  // Replay all WAL batches in order on top of base seed data.
  GOOGLESQL_ASSIGN_OR_RETURN(auto batches, WalLog::ReadAll(storage_dir_ / "wal"));
  for (const auto& batch : batches) {
    GOOGLESQL_RETURN_IF_ERROR(ReplayBatchLocked(batch, named_type_lookup_));
  }
  loaded_ = true;
  return absl::OkStatus();
}

absl::Status IcebergStorage::LoadBaseIcebergLocked(const Schema* schema) const {
  if (source_config_.base_iceberg_dir.empty() || schema == nullptr) {
    return absl::OkStatus();
  }
  std::filesystem::path base_dir(source_config_.base_iceberg_dir);
  const absl::Time base_ts = absl::FromUnixMicros(1);

  for (const Table* table : schema->tables()) {
    if (!IsUserTable(table)) continue;
    if (std::find(loaded_base_tables_.begin(), loaded_base_tables_.end(),
                  table->id()) != loaded_base_tables_.end()) {
      continue;
    }
    loaded_base_tables_.push_back(table->id());
    auto table_dir = FindTableDir(base_dir, table->Name());
    if (!table_dir.has_value()) continue;

    GOOGLESQL_ASSIGN_OR_RETURN(auto pq_files,
                               ListIcebergTableDataFiles(*table_dir));
    for (const auto& pq_file : pq_files) {
      GOOGLESQL_ASSIGN_OR_RETURN(ParquetTableData data,
                                 ReadParquetFile(pq_file));
      // Build lowercase Parquet column name -> index map.
      std::unordered_map<std::string, size_t> pq_col_map;
      for (size_t i = 0; i < data.columns.size(); ++i) {
        pq_col_map[absl::AsciiStrToLower(data.columns[i].name)] = i;
      }

      // Map Spanner table columns.
      std::vector<ColumnID> col_ids;
      std::vector<const Column*> cols;
      std::vector<std::optional<size_t>> pq_indices;
      std::unordered_map<std::string, size_t> col_name_to_idx;
      for (const Column* col : table->columns()) {
        if (col->is_generated()) continue;
        size_t idx = cols.size();
        col_name_to_idx[col->Name()] = idx;
        cols.push_back(col);
        col_ids.push_back(col->id());
        auto it = pq_col_map.find(absl::AsciiStrToLower(col->Name()));
        pq_indices.push_back(it != pq_col_map.end()
                                 ? std::optional<size_t>(it->second)
                                 : std::nullopt);
      }

      for (const auto& row : data.rows) {
        std::vector<googlesql::Value> values;
        values.reserve(cols.size());
        for (size_t i = 0; i < cols.size(); ++i) {
          if (pq_indices[i].has_value() && *pq_indices[i] < row.size()) {
            GOOGLESQL_ASSIGN_OR_RETURN(
                auto v,
                ParquetCellToValue(row[*pq_indices[i]],
                                   data.columns[*pq_indices[i]],
                                   cols[i]->GetType()));
            values.push_back(std::move(v));
          } else {
            values.push_back(googlesql::Value::Null(cols[i]->GetType()));
          }
        }

        // Build primary key.
        Key pk;
        for (const KeyColumn* kc : table->primary_key()) {
          auto it = col_name_to_idx.find(kc->column()->Name());
          if (it == col_name_to_idx.end()) {
            return absl::DataLossError(absl::StrCat(
                "Missing primary key column ", kc->column()->Name(),
                " in Parquet seed for table ", table->Name()));
          }
          pk.AddColumn(values[it->second], kc->is_descending(),
                       kc->is_nulls_last());
        }
        GOOGLESQL_RETURN_IF_ERROR(
            mem_.Write(base_ts, table->id(), pk, col_ids, values));

        // Populate secondary indexes for this seeded row.
        for (const Index* index : table->indexes()) {
          const Table* idx_table = index->index_data_table();
          if (idx_table == nullptr) continue;
          Key idx_key;
          bool has_null_key = false;
          for (const KeyColumn* kc : idx_table->primary_key()) {
            auto it = col_name_to_idx.find(kc->column()->Name());
            if (it == col_name_to_idx.end()) {
              has_null_key = true;
              break;
            }
            const googlesql::Value& v = values[it->second];
            if (v.is_null()) has_null_key = true;
            idx_key.AddColumn(v, kc->is_descending(), kc->is_nulls_last());
          }
          if (index->is_null_filtered() && has_null_key) continue;
          std::vector<ColumnID> idx_col_ids;
          std::vector<googlesql::Value> idx_vals;
          for (const Column* ic : idx_table->columns()) {
            auto it = col_name_to_idx.find(ic->Name());
            if (it != col_name_to_idx.end()) {
              idx_col_ids.push_back(ic->id());
              idx_vals.push_back(values[it->second]);
            }
          }
          GOOGLESQL_RETURN_IF_ERROR(mem_.Write(
              base_ts, idx_table->id(), idx_key, idx_col_ids, idx_vals));
        }
      }
    }
  }

  return absl::OkStatus();
}

absl::Status IcebergStorage::ReplayBatchLocked(
    const EncodedWalBatch& batch, const NamedTypeLookup& lookup) const {
  for (const auto& op : batch.ops) {
    GOOGLESQL_ASSIGN_OR_RETURN(Key key, DecodeKeyFromWal(op.key, lookup));
    if (op.kind == WalOpKind::kWrite) {
      std::vector<ColumnID> col_ids;
      std::vector<googlesql::Value> vals;
      col_ids.reserve(op.columns.size());
      vals.reserve(op.columns.size());
      for (const auto& c : op.columns) {
        googlesql::Value v = DecodeValue(c.encoded_value, lookup);
        if (!v.is_valid()) {
          return absl::DataLossError(absl::StrCat(
              "Failed to decode column ", c.column_id, " from WAL"));
        }
        col_ids.push_back(c.column_id);
        vals.push_back(std::move(v));
      }
      GOOGLESQL_RETURN_IF_ERROR(
          mem_.Write(batch.timestamp, op.table_id, key, col_ids, vals));
    } else if (op.kind == WalOpKind::kDeletePoint) {
      GOOGLESQL_RETURN_IF_ERROR(
          mem_.Delete(batch.timestamp, op.table_id, KeyRange::Point(key)));
    } else if (op.kind == WalOpKind::kDeleteRange) {
      GOOGLESQL_ASSIGN_OR_RETURN(Key limit_key,
                                 DecodeKeyFromWal(op.limit_key, lookup));
      EndpointType st =
          op.start_type == 0 ? EndpointType::kClosed : EndpointType::kOpen;
      EndpointType lt =
          op.limit_type == 0 ? EndpointType::kClosed : EndpointType::kOpen;
      GOOGLESQL_RETURN_IF_ERROR(mem_.Delete(
          batch.timestamp, op.table_id, KeyRange(st, key, lt, limit_key)));
    }
  }
  return absl::OkStatus();
}

absl::Status IcebergStorage::Lookup(absl::Time timestamp,
                                    const TableID& table_id, const Key& key,
                                    const std::vector<ColumnID>& column_ids,
                                    std::vector<googlesql::Value>* values) const {
  GOOGLESQL_RETURN_IF_ERROR(EnsureLoaded());
  absl::MutexLock lock(&mu_);
  return mem_.Lookup(timestamp, table_id, key, column_ids, values);
}

absl::Status IcebergStorage::Read(absl::Time timestamp, const TableID& table_id,
                                  const KeyRange& key_range,
                                  const std::vector<ColumnID>& column_ids,
                                  std::unique_ptr<StorageIterator>* itr) const {
  GOOGLESQL_RETURN_IF_ERROR(EnsureLoaded());
  absl::MutexLock lock(&mu_);
  return mem_.Read(timestamp, table_id, key_range, column_ids, itr);
}

absl::Status IcebergStorage::Write(
    absl::Time timestamp, const TableID& table_id, const Key& key,
    const std::vector<ColumnID>& column_ids,
    const std::vector<googlesql::Value>& values) {
  if (source_config_.read_only) {
    return absl::FailedPreconditionError("Database storage is read-only");
  }
  StorageRowOp op;
  op.table_id = table_id;
  op.key = key;
  op.column_ids = column_ids;
  op.values = values;
  op.is_delete = false;
  return ApplyRowOps(timestamp, {std::move(op)});
}

absl::Status IcebergStorage::Delete(absl::Time timestamp,
                                    const TableID& table_id,
                                    const KeyRange& key_range) {
  if (source_config_.read_only) {
    return absl::FailedPreconditionError("Database storage is read-only");
  }
  if (!key_range.IsClosedOpen()) {
    return absl::InvalidArgumentError(
        "IcebergStorage::Delete requires ClosedOpen KeyRange");
  }
  GOOGLESQL_ASSIGN_OR_RETURN(EncodedKey start_k,
                             EncodeKeyToWal(key_range.start_key()));
  GOOGLESQL_ASSIGN_OR_RETURN(EncodedKey limit_k,
                             EncodeKeyToWal(key_range.limit_key()));
  EncodedWalBatch batch;
  batch.timestamp = timestamp;
  EncodedWalOp op;
  op.kind = WalOpKind::kDeleteRange;
  op.table_id = table_id;
  op.key = std::move(start_k);
  op.limit_key = std::move(limit_k);
  op.start_type = key_range.start_type() == EndpointType::kClosed ? 0 : 1;
  op.limit_type = key_range.limit_type() == EndpointType::kClosed ? 0 : 1;
  batch.ops.push_back(std::move(op));

  absl::MutexLock lock(&mu_);
  GOOGLESQL_RETURN_IF_ERROR(EnsureLoadedLocked());
  GOOGLESQL_RETURN_IF_ERROR(wal_.Append(batch));
  GOOGLESQL_RETURN_IF_ERROR(mem_.Delete(timestamp, table_id, key_range));
  dirty_since_checkpoint_ = true;
  ++commits_since_checkpoint_;
  return absl::OkStatus();
}

absl::Status IcebergStorage::ApplyRowOps(absl::Time timestamp,
                                         const std::vector<StorageRowOp>& ops) {
  if (source_config_.read_only) {
    return absl::FailedPreconditionError("Database storage is read-only");
  }
  if (ops.empty()) return absl::OkStatus();

  // Encode entire batch BEFORE touching WAL or in-memory state so unsupported
  // value types fail cleanly with zero partial writes.
  EncodedWalBatch batch;
  batch.timestamp = timestamp;
  batch.ops.reserve(ops.size());
  for (const auto& op : ops) {
    EncodedWalOp wop;
    wop.table_id = op.table_id;
    GOOGLESQL_ASSIGN_OR_RETURN(wop.key, EncodeKeyToWal(op.key));
    if (op.is_delete) {
      wop.kind = WalOpKind::kDeletePoint;
    } else {
      if (op.column_ids.size() != op.values.size()) {
        return absl::InvalidArgumentError(
            "Mismatched column_ids and values sizes in ApplyRowOps");
      }
      wop.kind = WalOpKind::kWrite;
      wop.columns.reserve(op.column_ids.size());
      for (size_t i = 0; i < op.column_ids.size(); ++i) {
        GOOGLESQL_ASSIGN_OR_RETURN(std::string enc, EncodeValue(op.values[i]));
        wop.columns.push_back(EncodedColumnValue{
            .column_id = op.column_ids[i], .encoded_value = std::move(enc)});
      }
    }
    batch.ops.push_back(std::move(wop));
  }

  absl::MutexLock lock(&mu_);
  GOOGLESQL_RETURN_IF_ERROR(EnsureLoadedLocked());
  GOOGLESQL_RETURN_IF_ERROR(wal_.Append(batch));
  for (const auto& op : ops) {
    if (op.is_delete) {
      GOOGLESQL_RETURN_IF_ERROR(
          mem_.Delete(timestamp, op.table_id, KeyRange::Point(op.key)));
    } else {
      GOOGLESQL_RETURN_IF_ERROR(
          mem_.Write(timestamp, op.table_id, op.key, op.column_ids, op.values));
    }
  }
  dirty_since_checkpoint_ = true;
  ++commits_since_checkpoint_;

  // Auto-checkpoint to Iceberg v3 + Parquet when WAL crosses threshold.
  if (schema_provider_ != nullptr &&
      (commits_since_checkpoint_ >= kAutoCheckpointCommits ||
       wal_.total_bytes() >= kAutoCheckpointWalBytes)) {
    const Schema* schema = schema_provider_();
    if (schema != nullptr) {
      absl::Status st = MaterializeIcebergTablesLocked(
          storage_dir_ / "iceberg", schema, absl::InfiniteFuture());
      if (st.ok()) {
        dirty_since_checkpoint_ = false;
        commits_since_checkpoint_ = 0;
      }
    }
  }
  return absl::OkStatus();
}

void IcebergStorage::SetVersionRetentionPeriod(
    absl::Duration version_retention_period) {
  absl::MutexLock lock(&mu_);
  mem_.SetVersionRetentionPeriod(version_retention_period);
}

void IcebergStorage::CleanUpDeletedTables(absl::Time timestamp) {
  absl::MutexLock lock(&mu_);
  mem_.CleanUpDeletedTables(timestamp);
}

void IcebergStorage::CleanUpDeletedColumns(absl::Time timestamp) {
  absl::MutexLock lock(&mu_);
  mem_.CleanUpDeletedColumns(timestamp);
}

void IcebergStorage::MarkDroppedTable(absl::Time timestamp,
                                      TableID dropped_table_id) {
  absl::MutexLock lock(&mu_);
  mem_.MarkDroppedTable(timestamp, std::move(dropped_table_id));
}

void IcebergStorage::MarkDroppedColumn(absl::Time timestamp,
                                       TableID dropped_table_id,
                                       ColumnID dropped_column_id) {
  absl::MutexLock lock(&mu_);
  mem_.MarkDroppedColumn(timestamp, std::move(dropped_table_id),
                         std::move(dropped_column_id));
}

absl::Status IcebergStorage::MaterializeIcebergTablesLocked(
    const std::filesystem::path& target_iceberg_dir, const Schema* schema,
    absl::Time read_time) const {
  if (schema == nullptr) return absl::OkStatus();
  for (const Table* table : schema->tables()) {
    if (!IsUserTable(table)) continue;
    IcebergTableSchema ib_schema = BuildIcebergTableSchema(table, schema);
    std::vector<ColumnID> col_ids;
    col_ids.reserve(table->columns().size());
    for (const Column* col : table->columns()) {
      col_ids.push_back(col->id());
    }
    std::unique_ptr<StorageIterator> itr;
    GOOGLESQL_RETURN_IF_ERROR(
        mem_.Read(read_time, table->id(), KeyRange::All(), col_ids, &itr));
    std::vector<std::vector<ParquetCell>> rows;
    while (itr->Next()) {
      std::vector<ParquetCell> row;
      row.reserve(col_ids.size());
      for (int i = 0; i < itr->NumColumns(); ++i) {
        row.push_back(ValueToParquetCell(itr->ColumnValue(i)));
      }
      rows.push_back(std::move(row));
    }
    GOOGLESQL_RETURN_IF_ERROR(itr->Status());
    GOOGLESQL_RETURN_IF_ERROR(
        WriteIcebergV3Snapshot(target_iceberg_dir / table->Name(), ib_schema,
                               rows)
            .status());
  }
  return absl::OkStatus();
}

absl::Status IcebergStorage::CheckpointToIceberg(const Schema* schema,
                                                 absl::Time read_time) {
  absl::MutexLock lock(&mu_);
  GOOGLESQL_RETURN_IF_ERROR(EnsureLoadedLocked());
  GOOGLESQL_RETURN_IF_ERROR(MaterializeIcebergTablesLocked(
      storage_dir_ / "iceberg", schema, read_time));
  dirty_since_checkpoint_ = false;
  commits_since_checkpoint_ = 0;
  return absl::OkStatus();
}

absl::Status IcebergStorage::CheckpointNow() {
  absl::MutexLock lock(&mu_);
  if (schema_provider_ == nullptr) return absl::OkStatus();
  const Schema* schema = schema_provider_();
  if (schema == nullptr) return absl::OkStatus();
  GOOGLESQL_RETURN_IF_ERROR(EnsureLoadedLocked());
  GOOGLESQL_RETURN_IF_ERROR(MaterializeIcebergTablesLocked(
      storage_dir_ / "iceberg", schema, absl::InfiniteFuture()));
  dirty_since_checkpoint_ = false;
  commits_since_checkpoint_ = 0;
  return absl::OkStatus();
}

IcebergSnapshot IcebergStorage::TakeSnapshot() const {
  absl::MutexLock lock(&mu_);
  return IcebergSnapshot{
      .wal_batch_count = wal_.batch_count(),
      .capture_time = absl::InfiniteFuture(),
  };
}

absl::StatusOr<int64_t> IcebergStorage::CreateCheckpoint(
    const std::string& output_dir, absl::Time version_time,
    absl::Time changed_since, const std::optional<IcebergSnapshot>& snapshot,
    const Schema* schema) const {
  std::filesystem::path out_path(output_dir);
  std::error_code ec;
  if (std::filesystem::exists(out_path, ec)) {
    return absl::AlreadyExistsError(
        absl::StrCat("Checkpoint output directory already exists: ",
                     output_dir));
  }
  std::filesystem::create_directories(out_path, ec);
  if (ec) {
    return absl::InternalError(
        absl::StrCat("Failed to create checkpoint dir: ", ec.message()));
  }

  // Read WAL batches up to the snapshot watermark and filter by version_time.
  std::vector<EncodedWalBatch> all_batches;
  uint64_t limit_count = UINT64_MAX;
  {
    absl::MutexLock lock(&mu_);
    GOOGLESQL_RETURN_IF_ERROR(EnsureLoadedLocked());
    limit_count = snapshot.has_value() ? snapshot->wal_batch_count
                                       : wal_.batch_count();
    GOOGLESQL_ASSIGN_OR_RETURN(all_batches,
                               WalLog::ReadAll(storage_dir_ / "wal"));
  }

  std::vector<EncodedWalBatch> filtered;
  int64_t changed_bytes = 0;
  uint64_t count = 0;
  for (auto& batch : all_batches) {
    if (count >= limit_count) break;
    ++count;
    if (batch.timestamp <= version_time) {
      if (batch.timestamp > changed_since) {
        changed_bytes +=
            static_cast<int64_t>(SerializeWalBatch(batch).size());
      }
      filtered.push_back(std::move(batch));
    }
  }

  // Write format.json & compacted WAL to output_dir.
  json fmt = {
      {"format", kFormatId},
      {"version", 1},
      {"iceberg_format_version", 3},
  };
  GOOGLESQL_RETURN_IF_ERROR(WriteJsonAtomic(out_path / kFormatFileName, fmt));
  GOOGLESQL_ASSIGN_OR_RETURN(WalLog out_wal,
                             WalLog::Open(out_path / "wal", /*fsync=*/true));
  GOOGLESQL_RETURN_IF_ERROR(out_wal.ReplaceWithCompacted(filtered));
  out_wal.Close();

  // Copy source.json if present so restored backups preserve base overlay ref.
  if (std::filesystem::exists(storage_dir_ / kSourceFileName, ec)) {
    std::filesystem::copy_file(storage_dir_ / kSourceFileName,
                               out_path / kSourceFileName, ec);
  }

  // Materialize Iceberg v3 + Parquet tables at version_time if schema provided.
  if (schema != nullptr) {
    absl::MutexLock lock(&mu_);
    GOOGLESQL_RETURN_IF_ERROR(MaterializeIcebergTablesLocked(
        out_path / "iceberg", schema, version_time));
  }

  return changed_bytes;
}

}  // namespace iceberg
}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
