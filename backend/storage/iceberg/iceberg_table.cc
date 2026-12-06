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

#include "backend/storage/iceberg/iceberg_table.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <random>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "backend/storage/iceberg/parquet_codec.h"
#include "googlesql/base/status_macros.h"
#include "nlohmann/json.hpp"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {
namespace iceberg {

namespace {

using json = nlohmann::json;

int64_t CurrentTimeMillis() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string GenerateUuidV4() {
  static thread_local std::mt19937_64 rng(std::random_device{}());
  uint64_t a = rng();
  uint64_t b = rng();
  a = (a & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
  b = (b & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;
  std::ostringstream oss;
  oss << std::hex << std::setfill('0') << std::setw(8) << (a >> 32) << '-'
      << std::setw(4) << ((a >> 16) & 0xFFFF) << '-' << std::setw(4)
      << (a & 0xFFFF) << '-' << std::setw(4) << (b >> 48) << '-'
      << std::setw(12) << (b & 0xFFFFFFFFFFFFULL);
  return oss.str();
}

int64_t GenerateSnapshotId() {
  static thread_local std::mt19937_64 rng(std::random_device{}());
  // Positive 63-bit integer matching Iceberg convention.
  return static_cast<int64_t>((rng() & 0x7FFFFFFFFFFFFFFFULL) | 1ULL);
}

absl::Status WriteFileAtomic(const std::filesystem::path& path,
                             absl::string_view content) {
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
      return absl::InternalError(
          absl::StrCat("Failed to create dir for ", path.string(), ": ",
                       ec.message()));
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
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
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
        absl::StrCat("Failed to rename ", tmp.string(), " -> ", path.string(),
                     ": ", ec.message()));
  }
  return absl::OkStatus();
}

absl::StatusOr<std::string> ReadFileString(const std::filesystem::path& path) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return absl::NotFoundError(
        absl::StrCat("Cannot open file: ", path.string()));
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

// ============================================================================
// Minimal Avro Object Container File (OCF) Binary Encoder
// ============================================================================

void AvroWriteLong(std::string* out, int64_t v) {
  uint64_t u = (static_cast<uint64_t>(v) << 1) ^ static_cast<uint64_t>(v >> 63);
  while (u >= 0x80) {
    out->push_back(static_cast<char>((u & 0x7F) | 0x80));
    u >>= 7;
  }
  out->push_back(static_cast<char>(u));
}

void AvroWriteInt(std::string* out, int32_t v) { AvroWriteLong(out, v); }

void AvroWriteString(std::string* out, absl::string_view s) {
  AvroWriteLong(out, static_cast<int64_t>(s.size()));
  out->append(s.data(), s.size());
}

// Writes an Avro Object Container File with `schema_json` and a single block
// holding `record_count` binary-encoded records in `records_buf`.
absl::StatusOr<int64_t> WriteAvroOcf(
    const std::filesystem::path& path, const std::string& schema_json,
    const std::vector<std::pair<std::string, std::string>>& extra_meta,
    int64_t record_count, const std::string& records_buf) {
  std::string ocf;
  // Magic: "Obj\x01"
  ocf.push_back('O');
  ocf.push_back('b');
  ocf.push_back('j');
  ocf.push_back('\x01');

  // Header metadata map: avro.schema, avro.codec, plus extra_meta
  int64_t meta_count = 2 + static_cast<int64_t>(extra_meta.size());
  AvroWriteLong(&ocf, meta_count);
  AvroWriteString(&ocf, "avro.schema");
  AvroWriteString(&ocf, schema_json);
  AvroWriteString(&ocf, "avro.codec");
  AvroWriteString(&ocf, "null");
  for (const auto& kv : extra_meta) {
    AvroWriteString(&ocf, kv.first);
    AvroWriteString(&ocf, kv.second);
  }
  AvroWriteLong(&ocf, 0);  // end of map

  // 16-byte sync marker
  static thread_local std::mt19937_64 rng(std::random_device{}());
  uint64_t s1 = rng();
  uint64_t s2 = rng();
  char sync[16];
  std::memcpy(sync, &s1, 8);
  std::memcpy(sync + 8, &s2, 8);
  ocf.append(sync, 16);

  if (record_count > 0) {
    AvroWriteLong(&ocf, record_count);
    AvroWriteLong(&ocf, static_cast<int64_t>(records_buf.size()));
    ocf.append(records_buf);
    ocf.append(sync, 16);
  }

  GOOGLESQL_RETURN_IF_ERROR(WriteFileAtomic(path, ocf));
  return static_cast<int64_t>(ocf.size());
}

// Writes an Iceberg v3 Avro Manifest File containing a single ADDED data file.
absl::StatusOr<int64_t> WriteIcebergV3ManifestFile(
    const std::filesystem::path& manifest_path, int64_t snapshot_id,
    int64_t sequence_number, int64_t first_row_id,
    const std::string& data_file_path, const ParquetWriteResult& pq_res,
    const json& iceberg_schema_json, const std::string& format_version_str) {
  // Standard Iceberg v3 manifest_entry Avro schema (minimal required fields +
  // Iceberg v3 row lineage first_row_id).
  auto make_kv_int_long = [](const char* name, int k_id, int v_id) -> json {
    return {
        {"type", "array"},
        {"logicalType", "map"},
        {"items",
         {{"type", "record"},
          {"name", name},
          {"fields",
           json::array(
               {{{"name", "key"}, {"type", "int"}, {"field-id", k_id}},
                {{"name", "value"}, {"type", "long"}, {"field-id", v_id}}})}}},
    };
  };
  json data_file_schema = {
      {"type", "record"},
      {"name", "r2"},
      {"fields",
       json::array({
           {{"name", "content"}, {"type", "int"}, {"field-id", 134}},
           {{"name", "file_path"}, {"type", "string"}, {"field-id", 100}},
           {{"name", "file_format"}, {"type", "string"}, {"field-id", 101}},
           {{"name", "partition"},
            {"type",
             {{"type", "record"}, {"name", "r102"}, {"fields", json::array()}}},
            {"field-id", 102}},
           {{"name", "record_count"}, {"type", "long"}, {"field-id", 103}},
           {{"name", "file_size_in_bytes"}, {"type", "long"}, {"field-id", 104}},
           {{"name", "column_sizes"},
            {"type", json::array({"null", make_kv_int_long("k117_v118", 117, 118)})},
            {"default", nullptr},
            {"field-id", 108}},
           {{"name", "value_counts"},
            {"type", json::array({"null", make_kv_int_long("k119_v120", 119, 120)})},
            {"default", nullptr},
            {"field-id", 109}},
           {{"name", "null_value_counts"},
            {"type", json::array({"null", make_kv_int_long("k121_v122", 121, 122)})},
            {"default", nullptr},
            {"field-id", 110}},
           {{"name", "first_row_id"},
            {"type", json::array({"null", "long"})},
            {"default", nullptr},
            {"field-id", 142}},
       })},
  };
  json manifest_entry_schema = {
      {"type", "record"},
      {"name", "manifest_entry"},
      {"fields",
       json::array({
           {{"name", "status"}, {"type", "int"}, {"field-id", 0}},
           {{"name", "snapshot_id"},
            {"type", json::array({"null", "long"})},
            {"default", nullptr},
            {"field-id", 1}},
           {{"name", "sequence_number"},
            {"type", json::array({"null", "long"})},
            {"default", nullptr},
            {"field-id", 3}},
           {{"name", "file_sequence_number"},
            {"type", json::array({"null", "long"})},
            {"default", nullptr},
            {"field-id", 4}},
           {{"name", "data_file"}, {"type", data_file_schema}, {"field-id", 2}},
       })},
  };

  std::string rec;
  AvroWriteInt(&rec, 1);              // status = 1 (ADDED)
  AvroWriteLong(&rec, 1);             // union index 1 (long)
  AvroWriteLong(&rec, snapshot_id);
  AvroWriteLong(&rec, 1);             // union index 1 (long)
  AvroWriteLong(&rec, sequence_number);
  AvroWriteLong(&rec, 1);             // union index 1 (long)
  AvroWriteLong(&rec, sequence_number);

  // data_file struct
  AvroWriteInt(&rec, 0);              // content = 0 (DATA)
  AvroWriteString(&rec, data_file_path);
  AvroWriteString(&rec, "PARQUET");
  // partition: empty record (0 bytes)
  AvroWriteLong(&rec, pq_res.num_rows);
  AvroWriteLong(&rec, pq_res.file_size_bytes);

  auto write_stat_map = [&](auto getter) {
    if (pq_res.column_stats.empty()) {
      AvroWriteLong(&rec, 0);  // union null
      return;
    }
    AvroWriteLong(&rec, 1);  // union array
    AvroWriteLong(&rec, static_cast<int64_t>(pq_res.column_stats.size()));
    for (const auto& st : pq_res.column_stats) {
      AvroWriteInt(&rec, st.field_id);
      AvroWriteLong(&rec, getter(st));
    }
    AvroWriteLong(&rec, 0);  // end of array
  };
  write_stat_map([](const ParquetColumnStats& s) { return s.compressed_size; });
  write_stat_map([](const ParquetColumnStats& s) { return s.value_count; });
  write_stat_map([](const ParquetColumnStats& s) { return s.null_count; });

  // first_row_id (Iceberg v3 row lineage)
  AvroWriteLong(&rec, 1);  // union index 1 (long)
  AvroWriteLong(&rec, first_row_id);

  std::vector<std::pair<std::string, std::string>> meta = {
      {"schema", iceberg_schema_json.dump()},
      {"partition-spec", "[]"},
      {"partition-spec-id", "0"},
      {"format-version", format_version_str},
      {"content", "data"},
  };
  return WriteAvroOcf(manifest_path, manifest_entry_schema.dump(), meta, 1, rec);
}

// Writes an Iceberg v3 Avro Manifest List referencing one manifest file.
absl::StatusOr<int64_t> WriteIcebergV3ManifestList(
    const std::filesystem::path& manifest_list_path,
    const std::string& manifest_file_path, int64_t manifest_length,
    int64_t snapshot_id, int64_t sequence_number, int64_t added_rows,
    int64_t first_row_id, const std::string& format_version_str) {
  json manifest_list_schema = {
      {"type", "record"},
      {"name", "manifest_file"},
      {"fields",
       json::array({
           {{"name", "manifest_path"}, {"type", "string"}, {"field-id", 500}},
           {{"name", "manifest_length"}, {"type", "long"}, {"field-id", 501}},
           {{"name", "partition_spec_id"}, {"type", "int"}, {"field-id", 502}},
           {{"name", "content"}, {"type", "int"}, {"field-id", 517}},
           {{"name", "sequence_number"}, {"type", "long"}, {"field-id", 515}},
           {{"name", "min_sequence_number"}, {"type", "long"}, {"field-id", 516}},
           {{"name", "added_snapshot_id"}, {"type", "long"}, {"field-id", 503}},
           {{"name", "added_files_count"}, {"type", "int"}, {"field-id", 504}},
           {{"name", "existing_files_count"}, {"type", "int"}, {"field-id", 505}},
           {{"name", "deleted_files_count"}, {"type", "int"}, {"field-id", 506}},
           {{"name", "added_rows_count"}, {"type", "long"}, {"field-id", 512}},
           {{"name", "existing_rows_count"}, {"type", "long"}, {"field-id", 513}},
           {{"name", "deleted_rows_count"}, {"type", "long"}, {"field-id", 514}},
           {{"name", "first_row_id"},
            {"type", json::array({"null", "long"})},
            {"default", nullptr},
            {"field-id", 519}},
       })},
  };

  std::string rec;
  AvroWriteString(&rec, manifest_file_path);
  AvroWriteLong(&rec, manifest_length);
  AvroWriteInt(&rec, 0);               // partition_spec_id = 0
  AvroWriteInt(&rec, 0);               // content = 0 (DATA)
  AvroWriteLong(&rec, sequence_number);
  AvroWriteLong(&rec, sequence_number);
  AvroWriteLong(&rec, snapshot_id);
  AvroWriteInt(&rec, 1);               // added_files_count = 1
  AvroWriteInt(&rec, 0);               // existing_files_count = 0
  AvroWriteInt(&rec, 0);               // deleted_files_count = 0
  AvroWriteLong(&rec, added_rows);
  AvroWriteLong(&rec, 0);
  AvroWriteLong(&rec, 0);
  AvroWriteLong(&rec, 1);              // union index 1 (long)
  AvroWriteLong(&rec, first_row_id);

  std::vector<std::pair<std::string, std::string>> meta = {
      {"snapshot-id", absl::StrCat(snapshot_id)},
      {"sequence-number", absl::StrCat(sequence_number)},
      {"format-version", format_version_str},
  };
  return WriteAvroOcf(manifest_list_path, manifest_list_schema.dump(), meta, 1,
                      rec);
}

json BuildIcebergSchemaJson(const IcebergTableSchema& schema, int schema_id,
                            int32_t* last_column_id) {
  json fields = json::array();
  json pk_ids = json::array();
  int32_t max_id = 0;

  for (const auto& col : schema.columns) {
    max_id = std::max(max_id, col.parquet.field_id);
    if (col.is_primary_key) {
      pk_ids.push_back(col.parquet.field_id);
    }
    json field = {
        {"id", col.parquet.field_id},
        {"name", col.parquet.name},
        {"required", !col.parquet.nullable},
    };
    if (!col.parquet.is_list) {
      field["type"] = col.iceberg_type;
    } else {
      int32_t elem_id = col.parquet.element_field_id > 0
                            ? col.parquet.element_field_id
                            : (col.parquet.field_id + 10000);
      max_id = std::max(max_id, elem_id);
      field["type"] = {
          {"type", "list"},
          {"element-id", elem_id},
          {"element", col.iceberg_type},
          {"element-required", false},
      };
    }
    if (!col.spanner_type.empty()) {
      field["doc"] = absl::StrCat("spanner.type=", col.spanner_type);
    }
    if (col.initial_default_json.has_value()) {
      auto parsed = json::parse(*col.initial_default_json, nullptr, false);
      if (!parsed.is_discarded()) {
        field["initial-default"] = parsed;
        field["write-default"] = parsed;
      }
    }
    fields.push_back(std::move(field));
  }

  *last_column_id = max_id;
  json obj = {
      {"type", "struct"},
      {"schema-id", schema_id},
      {"fields", std::move(fields)},
  };
  if (!pk_ids.empty()) {
    obj["identifier-field-ids"] = std::move(pk_ids);
  }
  return obj;
}

}  // namespace

absl::StatusOr<IcebergSnapshotResult> WriteIcebergV3Snapshot(
    const std::filesystem::path& table_dir,
    const IcebergTableSchema& table_schema,
    const std::vector<std::vector<ParquetCell>>& rows) {
  std::filesystem::path metadata_dir = table_dir / "metadata";
  std::filesystem::path data_dir = table_dir / "data";
  std::error_code ec;
  std::filesystem::create_directories(metadata_dir, ec);
  if (ec) {
    return absl::InternalError(
        absl::StrCat("Failed to create Iceberg metadata dir: ", ec.message()));
  }
  std::filesystem::create_directories(data_dir, ec);
  if (ec) {
    return absl::InternalError(
        absl::StrCat("Failed to create Iceberg data dir: ", ec.message()));
  }

  // Load previous metadata if present to advance version, sequence, & row IDs.
  int64_t next_version = 1;
  int64_t next_seq = 1;
  int64_t next_row_id = 0;
  std::string table_uuid = GenerateUuidV4();
  json snapshots = json::array();
  json snapshot_log = json::array();
  json metadata_log = json::array();

  std::filesystem::path hint_path = metadata_dir / "version-hint.text";
  if (std::filesystem::exists(hint_path, ec)) {
    auto hint_str = ReadFileString(hint_path);
    if (hint_str.ok()) {
      try {
        int64_t prev_ver = std::stoll(*hint_str);
        std::filesystem::path prev_meta_path =
            metadata_dir / absl::StrCat("v", prev_ver, ".metadata.json");
        auto prev_json_str = ReadFileString(prev_meta_path);
        if (prev_json_str.ok()) {
          json prev = json::parse(*prev_json_str, nullptr, false);
          if (!prev.is_discarded() && prev.is_object()) {
            next_version = prev_ver + 1;
            if (prev.contains("last-sequence-number")) {
              next_seq = prev["last-sequence-number"].get<int64_t>() + 1;
            }
            if (prev.contains("next-row-id")) {
              next_row_id = prev["next-row-id"].get<int64_t>();
            }
            if (prev.contains("table-uuid") && prev["table-uuid"].is_string()) {
              table_uuid = prev["table-uuid"].get<std::string>();
            }
            if (prev.contains("snapshots") && prev["snapshots"].is_array()) {
              snapshots = prev["snapshots"];
            }
            if (prev.contains("snapshot-log") &&
                prev["snapshot-log"].is_array()) {
              snapshot_log = prev["snapshot-log"];
            }
            if (prev.contains("metadata-log") &&
                prev["metadata-log"].is_array()) {
              metadata_log = prev["metadata-log"];
            }
            if (prev.contains("last-updated-ms")) {
              metadata_log.push_back({
                  {"timestamp-ms", prev["last-updated-ms"]},
                  {"metadata-file", prev_meta_path.string()},
              });
            }
          }
        }
      } catch (...) {
        // Fall back to fresh v1 if hint is unparseable.
      }
    }
  }

  // Write Parquet data file.
  int64_t snapshot_id = GenerateSnapshotId();
  int64_t now_ms = CurrentTimeMillis();
  std::string uuid = GenerateUuidV4();

  std::vector<ParquetColumnSpec> pq_cols;
  pq_cols.reserve(table_schema.columns.size());
  for (const auto& c : table_schema.columns) {
    pq_cols.push_back(c.parquet);
  }
  std::filesystem::path data_file =
      data_dir / absl::StrCat("part-", snapshot_id, "-00000.parquet");
  std::vector<std::pair<std::string, std::string>> kv_meta = {
      {"spanner.table_name", table_schema.table_name},
      {"spanner.dialect", table_schema.dialect},
      {"iceberg.format-version", "3"},
  };
  GOOGLESQL_ASSIGN_OR_RETURN(
      ParquetWriteResult pq_res,
      WriteParquetFile(data_file, pq_cols, rows, kv_meta));

  // Build Iceberg v3 schema JSON.
  int32_t last_column_id = 0;
  json iceberg_schema =
      BuildIcebergSchemaJson(table_schema, /*schema_id=*/0, &last_column_id);

  // Row Lineage: first-row-id is current next_row_id, advance by num_rows.
  int64_t first_row_id = next_row_id;
  int64_t added_rows = pq_res.num_rows;
  int64_t updated_next_row_id = next_row_id + added_rows;

  // Write Avro Manifest File & Manifest List.
  std::filesystem::path manifest_path =
      metadata_dir / absl::StrCat(uuid, "-m0.avro");
  GOOGLESQL_ASSIGN_OR_RETURN(
      int64_t manifest_len,
      WriteIcebergV3ManifestFile(manifest_path, snapshot_id, next_seq,
                                 first_row_id, data_file.string(), pq_res,
                                 iceberg_schema, "3"));

  std::filesystem::path manifest_list_path =
      metadata_dir /
      absl::StrCat("snap-", snapshot_id, "-1-", uuid, ".avro");
  GOOGLESQL_RETURN_IF_ERROR(
      WriteIcebergV3ManifestList(manifest_list_path, manifest_path.string(),
                                 manifest_len, snapshot_id, next_seq,
                                 added_rows, first_row_id, "3")
          .status());

  // Append snapshot record (Iceberg v3 includes first-row-id & added-rows).
  json snap_obj = {
      {"snapshot-id", snapshot_id},
      {"sequence-number", next_seq},
      {"timestamp-ms", now_ms},
      {"manifest-list", manifest_list_path.string()},
      {"schema-id", 0},
      {"first-row-id", first_row_id},
      {"added-rows", added_rows},
      {"summary",
       {{"operation", snapshots.empty() ? "append" : "overwrite"},
        {"added-data-files", "1"},
        {"added-records", absl::StrCat(added_rows)},
        {"total-records", absl::StrCat(added_rows)},
        {"total-data-files", "1"},
        {"total-files-size", absl::StrCat(pq_res.file_size_bytes)},
        {"spanner.data-file", data_file.filename().string()}}},
  };
  snapshots.push_back(std::move(snap_obj));
  snapshot_log.push_back(
      {{"timestamp-ms", now_ms}, {"snapshot-id", snapshot_id}});

  // Build v<N>.metadata.json (Iceberg format-version 3).
  json meta_doc = {
      {"format-version", 3},
      {"table-uuid", table_uuid},
      {"location", table_dir.string()},
      {"last-sequence-number", next_seq},
      {"last-updated-ms", now_ms},
      {"last-column-id", last_column_id},
      {"current-schema-id", 0},
      {"schemas", json::array({iceberg_schema})},
      {"default-spec-id", 0},
      {"partition-specs", json::array({{{"spec-id", 0}, {"fields", json::array()}}})},
      {"last-partition-id", 999},
      {"default-sort-order-id", 0},
      {"sort-orders", json::array({{{"order-id", 0}, {"fields", json::array()}}})},
      {"properties",
       {{"write.format.default", "parquet"},
        {"write.parquet.compression-codec", "snappy"},
        {"spanner.table_name", table_schema.table_name},
        {"spanner.dialect", table_schema.dialect}}},
      {"next-row-id", updated_next_row_id},
      {"current-snapshot-id", snapshot_id},
      {"refs",
       {{"main", {{"snapshot-id", snapshot_id}, {"type", "branch"}}}}},
      {"snapshots", snapshots},
      {"snapshot-log", snapshot_log},
      {"metadata-log", metadata_log},
      {"statistics", json::array()},
      {"partition-statistics", json::array()},
  };

  std::filesystem::path meta_path =
      metadata_dir / absl::StrCat("v", next_version, ".metadata.json");
  GOOGLESQL_RETURN_IF_ERROR(WriteFileAtomic(meta_path, meta_doc.dump(2)));
  GOOGLESQL_RETURN_IF_ERROR(
      WriteFileAtomic(hint_path, absl::StrCat(next_version)));

  return IcebergSnapshotResult{
      .snapshot_id = snapshot_id,
      .sequence_number = next_seq,
      .version = next_version,
      .num_rows = pq_res.num_rows,
      .file_size_bytes = pq_res.file_size_bytes,
      .metadata_file = meta_path,
      .data_file = data_file,
  };
}

absl::StatusOr<std::vector<std::filesystem::path>> ListIcebergTableDataFiles(
    const std::filesystem::path& table_dir) {
  std::error_code ec;
  if (!std::filesystem::exists(table_dir, ec)) {
    return std::vector<std::filesystem::path>{};
  }

  // 1) Check Iceberg metadata/version-hint.text -> v<N>.metadata.json
  std::filesystem::path metadata_dir = table_dir / "metadata";
  std::filesystem::path hint_path = metadata_dir / "version-hint.text";
  if (std::filesystem::exists(hint_path, ec)) {
    GOOGLESQL_ASSIGN_OR_RETURN(std::string hint_str, ReadFileString(hint_path));
    int64_t ver = 0;
    try {
      ver = std::stoll(hint_str);
    } catch (...) {
      return absl::DataLossError(
          absl::StrCat("Invalid Iceberg version-hint.text in ",
                       table_dir.string()));
    }
    std::filesystem::path meta_path =
        metadata_dir / absl::StrCat("v", ver, ".metadata.json");
    GOOGLESQL_ASSIGN_OR_RETURN(std::string meta_str, ReadFileString(meta_path));
    json meta = json::parse(meta_str, nullptr, false);
    if (meta.is_discarded() || !meta.is_object()) {
      return absl::DataLossError(
          absl::StrCat("Corrupted Iceberg metadata JSON: ", meta_path.string()));
    }
    if (meta.contains("current-snapshot-id") &&
        meta["current-snapshot-id"].is_number_integer() &&
        meta.contains("snapshots") && meta["snapshots"].is_array()) {
      int64_t cur_snap = meta["current-snapshot-id"].get<int64_t>();
      for (const auto& s : meta["snapshots"]) {
        if (s.contains("snapshot-id") &&
            s["snapshot-id"].get<int64_t>() == cur_snap) {
          if (s.contains("summary") && s["summary"].is_object() &&
              s["summary"].contains("spanner.data-file") &&
              s["summary"]["spanner.data-file"].is_string()) {
            std::filesystem::path df =
                table_dir / "data" /
                s["summary"]["spanner.data-file"].get<std::string>();
            if (std::filesystem::exists(df, ec)) {
              return std::vector<std::filesystem::path>{df};
            }
          }
        }
      }
    }
  }

  // 2) Fallback: scan data/*.parquet or *.parquet in sorted order (works for
  // external Iceberg tables and lightweight Parquet seed directories).
  std::vector<std::filesystem::path> files;
  std::filesystem::path scan_dir =
      std::filesystem::exists(table_dir / "data", ec) ? (table_dir / "data")
                                                      : table_dir;
  for (const auto& entry : std::filesystem::directory_iterator(scan_dir, ec)) {
    if (ec) {
      return absl::InternalError(
          absl::StrCat("Failed to list Iceberg data dir: ", ec.message()));
    }
    if (entry.is_regular_file() && entry.path().extension() == ".parquet") {
      files.push_back(entry.path());
    }
  }
  std::sort(files.begin(), files.end());
  return files;
}

absl::Status ValidateIcebergTableDir(const std::filesystem::path& table_dir) {
  std::error_code ec;
  std::filesystem::path hint_path = table_dir / "metadata" / "version-hint.text";
  if (std::filesystem::exists(hint_path, ec)) {
    GOOGLESQL_ASSIGN_OR_RETURN(std::string hint_str, ReadFileString(hint_path));
    int64_t ver = 0;
    try {
      ver = std::stoll(hint_str);
    } catch (...) {
      return absl::DataLossError("Invalid Iceberg version-hint.text");
    }
    std::filesystem::path meta_path =
        table_dir / "metadata" / absl::StrCat("v", ver, ".metadata.json");
    GOOGLESQL_ASSIGN_OR_RETURN(std::string meta_str, ReadFileString(meta_path));
    json meta = json::parse(meta_str, nullptr, false);
    if (meta.is_discarded() || !meta.is_object() ||
        !meta.contains("format-version")) {
      return absl::DataLossError("Corrupted Iceberg metadata JSON");
    }
  }
  GOOGLESQL_ASSIGN_OR_RETURN(auto files, ListIcebergTableDataFiles(table_dir));
  for (const auto& f : files) {
    if (!std::filesystem::exists(f, ec)) {
      return absl::DataLossError(
          absl::StrCat("Missing Iceberg Parquet data file: ", f.string()));
    }
  }
  return absl::OkStatus();
}

}  // namespace iceberg
}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
