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

#ifndef THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_ICEBERG_ICEBERG_TABLE_H_
#define THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_ICEBERG_ICEBERG_TABLE_H_

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "backend/storage/iceberg/parquet_codec.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {
namespace iceberg {

// Column metadata for an Apache Iceberg v3 table schema.
struct IcebergColumnDef {
  ParquetColumnSpec parquet;
  // Iceberg v3 type string for scalar/element (e.g. "boolean", "long", "float",
  // "double", "string", "binary", "date", "timestamptz_ns").
  std::string iceberg_type;
  // Optional Spanner type annotation (e.g. "JSON", "PG.JSONB", "NUMERIC",
  // "PG.NUMERIC", "PROTO:<fqn>", "ENUM:<fqn>", "TOKENLIST", "INTERVAL", "UUID").
  std::string spanner_type;
  bool is_primary_key = false;
  // Optional Iceberg v3 column default value JSON string (for additive schema
  // evolution without rewriting existing Parquet files).
  std::optional<std::string> initial_default_json;
};

struct IcebergTableSchema {
  std::string table_name;
  std::string dialect;  // "GOOGLE_STANDARD_SQL" or "POSTGRESQL"
  std::vector<IcebergColumnDef> columns;
};

struct IcebergSnapshotResult {
  int64_t snapshot_id = 0;
  int64_t sequence_number = 0;
  int64_t version = 1;
  int64_t num_rows = 0;
  int64_t file_size_bytes = 0;
  std::filesystem::path metadata_file;
  std::filesystem::path data_file;
};

// Commits a new Apache Iceberg v3 snapshot (format-version = 3) for
// `table_schema` under `table_dir`:
//   - Writes Parquet data file under `table_dir/data/`
//   - Writes Avro OCF manifest file and manifest list under `table_dir/metadata/`
//   - Writes `v<N>.metadata.json` with Iceberg v3 row lineage (`next-row-id`,
//     `first-row-id`, `added-rows`), `timestamptz_ns`, and column defaults
//   - Atomically updates `table_dir/metadata/version-hint.text`
absl::StatusOr<IcebergSnapshotResult> WriteIcebergV3Snapshot(
    const std::filesystem::path& table_dir,
    const IcebergTableSchema& table_schema,
    const std::vector<std::vector<ParquetCell>>& rows);

// Discovers all active Parquet data files for an Iceberg table directory.
// Supports:
//   1. Standard Iceberg v2/v3 tables (via `metadata/version-hint.text` ->
//      `v<N>.metadata.json` -> current snapshot manifest/data files)
//   2. Fallback raw Parquet directories (`data/*.parquet` or `*.parquet`)
//      for lightweight local seed directories.
absl::StatusOr<std::vector<std::filesystem::path>> ListIcebergTableDataFiles(
    const std::filesystem::path& table_dir);

// Validates that an Iceberg table directory has readable metadata JSON and
// existing referenced Parquet data files.
absl::Status ValidateIcebergTableDir(const std::filesystem::path& table_dir);

}  // namespace iceberg
}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google

#endif  // THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_ICEBERG_ICEBERG_TABLE_H_
