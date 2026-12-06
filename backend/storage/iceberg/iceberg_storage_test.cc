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

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/time/time.h"
#include "backend/datamodel/key.h"
#include "backend/datamodel/key_range.h"
#include "backend/storage/iceberg/iceberg_table.h"
#include "backend/storage/iceberg/parquet_codec.h"
#include "backend/storage/iceberg/wal.h"
#include "backend/storage/iterator.h"
#include "gmock/gmock.h"
#include "googlesql/base/testing/status_matchers.h"
#include "googlesql/public/value.h"
#include "gtest/gtest.h"
#include "nlohmann/json.hpp"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {
namespace iceberg {
namespace {

using ::googlesql::Value;
using ::googlesql_base::testing::StatusIs;
using ::nlohmann::json;

class ScopedTempDir {
 public:
  ScopedTempDir() {
    auto base = std::filesystem::temp_directory_path();
    path_ = base / ("iceberg_storage_test_" +
                    std::to_string(
                        std::chrono::steady_clock::now()
                            .time_since_epoch()
                            .count()));
    std::filesystem::create_directories(path_);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

TEST(ParquetCodecTest, RoundTripScalarAndListColumnsWithNanos) {
  ScopedTempDir dir;
  std::filesystem::path pq_path = dir.path() / "test.parquet";

  std::vector<ParquetColumnSpec> cols = {
      {.name = "id",
       .field_id = 1,
       .physical_type = ParquetPhysicalType::kInt64,
       .nullable = false},
      {.name = "flag",
       .field_id = 2,
       .physical_type = ParquetPhysicalType::kBoolean,
       .nullable = true},
      {.name = "name",
       .field_id = 3,
       .physical_type = ParquetPhysicalType::kByteArray,
       .logical_kind = ParquetLogicalKind::kString,
       .nullable = true},
      {.name = "created_at",
       .field_id = 4,
       .physical_type = ParquetPhysicalType::kInt64,
       .logical_kind = ParquetLogicalKind::kTimestampNanos,
       .nullable = true},
      {.name = "score",
       .field_id = 5,
       .physical_type = ParquetPhysicalType::kDouble,
       .nullable = true},
      {.name = "tags",
       .field_id = 6,
       .element_field_id = 10006,
       .physical_type = ParquetPhysicalType::kByteArray,
       .logical_kind = ParquetLogicalKind::kString,
       .nullable = true,
       .is_list = true},
  };

  const int64_t ts_ns_1 = 1765012345123456789LL;
  const int64_t ts_ns_2 = 1765012345987654321LL;
  std::vector<std::vector<ParquetCell>> rows = {
      {ParquetCell::Int64(1), ParquetCell::Bool(true),
       ParquetCell::Bytes("alice"), ParquetCell::Int64(ts_ns_1),
       ParquetCell::Double(98.5),
       ParquetCell::List(
           {ParquetCell::Bytes("a"), ParquetCell::Bytes("b")})},
      {ParquetCell::Int64(2), ParquetCell::Null(), ParquetCell::Null(),
       ParquetCell::Int64(ts_ns_2), ParquetCell::Null(),
       ParquetCell::List({})},
      {ParquetCell::Int64(3), ParquetCell::Bool(false),
       ParquetCell::Bytes("charlie"), ParquetCell::Null(),
       ParquetCell::Double(-12.25), ParquetCell::Null()},
  };

  GOOGLESQL_ASSERT_OK_AND_ASSIGN(auto write_res,
                                 WriteParquetFile(pq_path, cols, rows));
  EXPECT_EQ(write_res.num_rows, 3);
  EXPECT_GT(write_res.file_size_bytes, 0);

  GOOGLESQL_ASSERT_OK_AND_ASSIGN(auto read_res, ReadParquetFile(pq_path));
  ASSERT_EQ(read_res.columns.size(), 6);
  EXPECT_EQ(read_res.columns[3].logical_kind,
            ParquetLogicalKind::kTimestampNanos);
  ASSERT_EQ(read_res.rows.size(), 3);

  EXPECT_EQ(read_res.rows[0][0].int64_val, 1);
  EXPECT_FALSE(read_res.rows[0][1].is_null);
  EXPECT_TRUE(read_res.rows[0][1].bool_val);
  EXPECT_EQ(read_res.rows[0][2].bytes_val, "alice");
  EXPECT_EQ(read_res.rows[0][3].int64_val, ts_ns_1);
  EXPECT_DOUBLE_EQ(read_res.rows[0][4].double_val, 98.5);
  ASSERT_FALSE(read_res.rows[0][5].is_null);
  ASSERT_EQ(read_res.rows[0][5].list_elements.size(), 2);
  EXPECT_EQ(read_res.rows[0][5].list_elements[0].bytes_val, "a");
  EXPECT_EQ(read_res.rows[0][5].list_elements[1].bytes_val, "b");

  EXPECT_EQ(read_res.rows[1][0].int64_val, 2);
  EXPECT_TRUE(read_res.rows[1][1].is_null);
  EXPECT_TRUE(read_res.rows[1][2].is_null);
  EXPECT_EQ(read_res.rows[1][3].int64_val, ts_ns_2);
  EXPECT_FALSE(read_res.rows[1][5].is_null);
  EXPECT_TRUE(read_res.rows[1][5].list_elements.empty());

  EXPECT_EQ(read_res.rows[2][0].int64_val, 3);
  EXPECT_FALSE(read_res.rows[2][1].bool_val);
  EXPECT_EQ(read_res.rows[2][2].bytes_val, "charlie");
  EXPECT_TRUE(read_res.rows[2][3].is_null);
  EXPECT_TRUE(read_res.rows[2][5].is_null);
}

TEST(IcebergTableTest, WritesValidIcebergV3MetadataWithRowLineage) {
  ScopedTempDir dir;
  std::filesystem::path table_dir = dir.path() / "Orders";

  IcebergTableSchema schema;
  schema.table_name = "Orders";
  schema.dialect = "GOOGLE_STANDARD_SQL";
  schema.columns = {
      {.parquet = {.name = "OrderId",
                   .field_id = 1,
                   .physical_type = ParquetPhysicalType::kInt64,
                   .nullable = false},
       .iceberg_type = "long",
       .is_primary_key = true},
      {.parquet = {.name = "CreatedAt",
                   .field_id = 2,
                   .physical_type = ParquetPhysicalType::kInt64,
                   .logical_kind = ParquetLogicalKind::kTimestampNanos,
                   .nullable = true},
       .iceberg_type = "timestamptz_ns",
       .is_primary_key = false},
  };

  std::vector<std::vector<ParquetCell>> rows1 = {
      {ParquetCell::Int64(10), ParquetCell::Int64(1765012345000000123LL)},
      {ParquetCell::Int64(20), ParquetCell::Int64(1765012345000000456LL)},
  };
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      auto snap1, WriteIcebergV3Snapshot(table_dir, schema, rows1));
  EXPECT_EQ(snap1.version, 1);
  EXPECT_EQ(snap1.num_rows, 2);
  GOOGLESQL_EXPECT_OK(ValidateIcebergTableDir(table_dir));

  // Verify v1.metadata.json has Iceberg v3 fields.
  std::ifstream ifs(snap1.metadata_file);
  json meta1 = json::parse(ifs);
  EXPECT_EQ(meta1["format-version"], 3);
  EXPECT_EQ(meta1["next-row-id"], 2);
  EXPECT_EQ(meta1["snapshots"][0]["first-row-id"], 0);
  EXPECT_EQ(meta1["snapshots"][0]["added-rows"], 2);
  EXPECT_EQ(meta1["schemas"][0]["fields"][1]["type"], "timestamptz_ns");

  // Second snapshot advances row lineage & version-hint.text.
  std::vector<std::vector<ParquetCell>> rows2 = {
      {ParquetCell::Int64(10), ParquetCell::Int64(1765012345000000123LL)},
      {ParquetCell::Int64(20), ParquetCell::Int64(1765012345000000456LL)},
      {ParquetCell::Int64(30), ParquetCell::Int64(1765012345000000789LL)},
  };
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      auto snap2, WriteIcebergV3Snapshot(table_dir, schema, rows2));
  EXPECT_EQ(snap2.version, 2);
  std::ifstream ifs2(snap2.metadata_file);
  json meta2 = json::parse(ifs2);
  EXPECT_EQ(meta2["format-version"], 3);
  EXPECT_EQ(meta2["next-row-id"], 5);
  EXPECT_EQ(meta2["snapshots"][1]["first-row-id"], 2);
  EXPECT_EQ(meta2["snapshots"][1]["added-rows"], 3);

  GOOGLESQL_ASSERT_OK_AND_ASSIGN(auto files,
                                 ListIcebergTableDataFiles(table_dir));
  ASSERT_EQ(files.size(), 1);
  EXPECT_EQ(files[0], snap2.data_file);
}

TEST(IcebergStorageTest, PersistReloadMvccAndCheckpoint) {
  ScopedTempDir dir;
  std::string storage_dir = (dir.path() / "storage").string();
  const absl::Time t1 = absl::FromUnixSeconds(1000);
  const absl::Time t2 = absl::FromUnixSeconds(2000);

  {
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(auto st, IcebergStorage::Create(storage_dir));
    GOOGLESQL_ASSERT_OK(st->Write(t1, "t1", Key({Value::Int64(1)}), {"c1"},
                                  {Value::String("v1")}));
    GOOGLESQL_ASSERT_OK(st->Write(t2, "t1", Key({Value::Int64(1)}), {"c1"},
                                  {Value::String("v2")}));
    GOOGLESQL_ASSERT_OK(st->Write(t2, "t1", Key({Value::Int64(2)}), {"c1"},
                                  {Value::String("row2")}));
  }

  EXPECT_TRUE(IcebergStorage::IsIcebergDirectory(storage_dir));
  EXPECT_FALSE(IcebergStorage::IsLevelDbDirectory(storage_dir));
  GOOGLESQL_EXPECT_OK(IcebergStorage::ValidateDirectory(storage_dir));

  // Reopen and verify MVCC history survived restart.
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(auto st, IcebergStorage::Create(storage_dir));
  std::vector<Value> vals;
  GOOGLESQL_ASSERT_OK(
      st->Lookup(t1, "t1", Key({Value::Int64(1)}), {"c1"}, &vals));
  ASSERT_EQ(vals.size(), 1);
  EXPECT_EQ(vals[0].string_value(), "v1");

  GOOGLESQL_ASSERT_OK(
      st->Lookup(t2, "t1", Key({Value::Int64(1)}), {"c1"}, &vals));
  EXPECT_EQ(vals[0].string_value(), "v2");

  // Create point-in-time checkpoint at t1.
  std::string ckpt_dir = (dir.path() / "backup").string();
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(int64_t changed,
                                 st->CreateCheckpoint(ckpt_dir, t1, t1));
  EXPECT_EQ(changed, 0);

  GOOGLESQL_ASSERT_OK_AND_ASSIGN(auto ckpt, IcebergStorage::Create(ckpt_dir));
  GOOGLESQL_ASSERT_OK(
      ckpt->Lookup(t2, "t1", Key({Value::Int64(1)}), {"c1"}, &vals));
  EXPECT_EQ(vals[0].string_value(), "v1");
  EXPECT_THAT(ckpt->Lookup(t2, "t1", Key({Value::Int64(2)}), {"c1"}, &vals),
              StatusIs(absl::StatusCode::kNotFound));
}

TEST(IcebergStorageTest, DetectsCorruptedWal) {
  ScopedTempDir dir;
  std::string storage_dir = (dir.path() / "storage").string();
  {
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(auto st, IcebergStorage::Create(storage_dir));
    GOOGLESQL_ASSERT_OK(st->Write(absl::FromUnixSeconds(100), "t1",
                                  Key({Value::Int64(1)}), {"c1"},
                                  {Value::String("hello")}));
  }
  // Flip a byte in the WAL segment.
  std::filesystem::path wal_file =
      std::filesystem::path(storage_dir) / "wal" / "000001.wal";
  std::string bytes;
  {
    std::ifstream ifs(wal_file, std::ios::binary);
    bytes.assign(std::istreambuf_iterator<char>(ifs),
                 std::istreambuf_iterator<char>());
  }
  ASSERT_GT(bytes.size(), 16);
  bytes.back() ^= 0xFF;
  {
    std::ofstream ofs(wal_file, std::ios::binary | std::ios::trunc);
    ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  }

  EXPECT_THAT(IcebergStorage::Create(storage_dir),
              StatusIs(absl::StatusCode::kDataLoss));
  EXPECT_THAT(IcebergStorage::ValidateDirectory(storage_dir),
              StatusIs(absl::StatusCode::kDataLoss));
}

TEST(IcebergStorageTest, ReadOnlySourceRejectsWrites) {
  ScopedTempDir dir;
  std::filesystem::path storage_dir = dir.path() / "ro_storage";
  std::filesystem::create_directories(storage_dir);
  {
    std::ofstream ofs(storage_dir / "source.json");
    ofs << R"({"mode": "overlay", "read_only": true})";
  }

  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      auto st, IcebergStorage::Create(storage_dir.string()));
  EXPECT_TRUE(st->is_read_only());
  EXPECT_THAT(st->Write(absl::FromUnixSeconds(100), "t1",
                        Key({Value::Int64(1)}), {"c1"}, {Value::String("x")}),
              StatusIs(absl::StatusCode::kFailedPrecondition));
}

}  // namespace
}  // namespace iceberg
}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
