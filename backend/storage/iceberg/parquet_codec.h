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

#ifndef THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_ICEBERG_PARQUET_CODEC_H_
#define THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_ICEBERG_PARQUET_CODEC_H_

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {
namespace iceberg {

// Parquet physical types (matches parquet.thrift Type enum).
enum class ParquetPhysicalType : int32_t {
  kBoolean = 0,
  kInt32 = 1,
  kInt64 = 2,
  kFloat = 4,
  kDouble = 5,
  kByteArray = 6,
};

// Parquet logical annotation for a column.
enum class ParquetLogicalKind {
  kNone,
  kString,
  kDate,             // INT32 days since 1970-01-01
  kTimestampMicros,  // INT64 microseconds since epoch (UTC)
  kTimestampNanos,   // INT64 nanoseconds since epoch (UTC, Iceberg v3)
  kJson,             // BYTE_ARRAY UTF-8 JSON
};

// Schema description of a single column in a Parquet table.
struct ParquetColumnSpec {
  std::string name;
  int32_t field_id = 1;           // Iceberg column field ID
  int32_t element_field_id = 0;   // Iceberg element field ID (for is_list=true)
  ParquetPhysicalType physical_type = ParquetPhysicalType::kByteArray;
  ParquetLogicalKind logical_kind = ParquetLogicalKind::kNone;
  bool nullable = true;
  bool is_list = false;           // 3-level Parquet LIST<element>
};

// A single typed scalar cell value (or null).
struct ParquetCell {
  bool is_null = true;
  bool bool_val = false;
  int32_t int32_val = 0;
  int64_t int64_val = 0;
  float float_val = 0.0f;
  double double_val = 0.0;
  std::string bytes_val;

  // For list columns: if is_null == false, elements holds the list items.
  bool is_list = false;
  std::vector<ParquetCell> list_elements;

  static ParquetCell Null() { return ParquetCell{}; }
  static ParquetCell Bool(bool v) {
    ParquetCell c;
    c.is_null = false;
    c.bool_val = v;
    return c;
  }
  static ParquetCell Int32(int32_t v) {
    ParquetCell c;
    c.is_null = false;
    c.int32_val = v;
    return c;
  }
  static ParquetCell Int64(int64_t v) {
    ParquetCell c;
    c.is_null = false;
    c.int64_val = v;
    return c;
  }
  static ParquetCell Float(float v) {
    ParquetCell c;
    c.is_null = false;
    c.float_val = v;
    return c;
  }
  static ParquetCell Double(double v) {
    ParquetCell c;
    c.is_null = false;
    c.double_val = v;
    return c;
  }
  static ParquetCell Bytes(std::string v) {
    ParquetCell c;
    c.is_null = false;
    c.bytes_val = std::move(v);
    return c;
  }
  static ParquetCell List(std::vector<ParquetCell> elems) {
    ParquetCell c;
    c.is_null = false;
    c.is_list = true;
    c.list_elements = std::move(elems);
    return c;
  }
};

// Per-column summary returned by WriteParquetFile for Iceberg manifest stats.
struct ParquetColumnStats {
  int32_t field_id = 0;
  int64_t value_count = 0;
  int64_t null_count = 0;
  int64_t compressed_size = 0;
};

struct ParquetWriteResult {
  int64_t num_rows = 0;
  int64_t file_size_bytes = 0;
  std::vector<ParquetColumnStats> column_stats;
};

struct ParquetTableData {
  std::vector<ParquetColumnSpec> columns;
  // rows[row_idx][col_idx]
  std::vector<std::vector<ParquetCell>> rows;
};

// Writes a standard Apache Parquet file (format v1, Snappy-compressed PLAIN
// data pages, RLE def/rep levels, Iceberg field_ids, column statistics).
absl::StatusOr<ParquetWriteResult> WriteParquetFile(
    const std::filesystem::path& path,
    const std::vector<ParquetColumnSpec>& columns,
    const std::vector<std::vector<ParquetCell>>& rows,
    const std::vector<std::pair<std::string, std::string>>& kv_metadata = {});

// Reads a standard Apache Parquet file (supports UNCOMPRESSED, SNAPPY, GZIP,
// ZSTD; PLAIN and RLE_DICTIONARY/PLAIN_DICTIONARY encodings; optional scalar
// and 3-level LIST columns).
absl::StatusOr<ParquetTableData> ReadParquetFile(
    const std::filesystem::path& path);

}  // namespace iceberg
}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google

#endif  // THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_ICEBERG_PARQUET_CODEC_H_
