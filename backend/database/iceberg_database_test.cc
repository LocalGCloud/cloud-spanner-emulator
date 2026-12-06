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

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "absl/flags/flag.h"
#include "absl/status/status.h"
#include "absl/time/time.h"
#include "backend/access/read.h"
#include "backend/access/write.h"
#include "backend/database/database.h"
#include "backend/datamodel/key.h"
#include "backend/datamodel/key_range.h"
#include "backend/datamodel/key_set.h"
#include "backend/schema/updater/schema_updater.h"
#include "backend/storage/iceberg/iceberg_storage.h"
#include "backend/transaction/options.h"
#include "backend/transaction/read_only_transaction.h"
#include "backend/transaction/read_write_transaction.h"
#include "common/clock.h"
#include "common/config.h"
#include "gmock/gmock.h"
#include "googlesql/base/testing/status_matchers.h"
#include "googlesql/public/json_value.h"
#include "googlesql/public/numeric_value.h"
#include "googlesql/public/value.h"
#include "gtest/gtest.h"
#include "nlohmann/json.hpp"

ABSL_DECLARE_FLAG(std::string, data_dir);
ABSL_DECLARE_FLAG(std::string, storage_backend);

namespace google {
namespace spanner {
namespace emulator {
namespace backend {
namespace {

using ::googlesql::Value;
using ::nlohmann::json;

class ScopedStorageFlags {
 public:
  explicit ScopedStorageFlags(std::string backend = "auto")
      : prev_dir_(absl::GetFlag(FLAGS_data_dir)),
        prev_backend_(absl::GetFlag(FLAGS_storage_backend)) {
    auto base = std::filesystem::temp_directory_path();
    path_ = base / ("iceberg_db_test_" +
                    std::to_string(
                        std::chrono::steady_clock::now()
                            .time_since_epoch()
                            .count()));
    std::filesystem::create_directories(path_);
    absl::SetFlag(&FLAGS_data_dir, path_.string());
    absl::SetFlag(&FLAGS_storage_backend, backend);
  }
  ~ScopedStorageFlags() {
    absl::SetFlag(&FLAGS_data_dir, prev_dir_);
    absl::SetFlag(&FLAGS_storage_backend, prev_backend_);
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }
  const std::filesystem::path& path() const { return path_; }

 private:
  std::string prev_dir_;
  std::string prev_backend_;
  std::filesystem::path path_;
};

TEST(IcebergDatabaseTest, ExportsIcebergV3AndSeedsOverlayDatabaseWithIndex) {
  ScopedStorageFlags env("auto");
  Clock clock;

  const std::vector<std::string> ddl = {
      R"(
        CREATE TABLE Orders (
          OrderId INT64 NOT NULL,
          Customer STRING(MAX),
          Amount NUMERIC,
          CreatedAt TIMESTAMP,
          Tags ARRAY<STRING(MAX)>,
          Meta JSON,
        ) PRIMARY KEY (OrderId)
      )",
      "CREATE INDEX OrdersByCustomer ON Orders(Customer)",
  };

  // 1) Create source database, insert rows, close -> exports Iceberg v3 + Parquet.
  {
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(
        auto db,
        Database::Create(&clock, "source-db",
                         SchemaChangeOperation{.statements = ddl}));
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(
        auto txn, db->CreateReadWriteTransaction(ReadWriteOptions(),
                                                 RetryState{}));
    Mutation m;
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(auto num1,
                                   googlesql::NumericValue::FromString("42.75"));
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(
        auto json1, googlesql::JSONValue::ParseJSONString(R"({"vip":true})"));
    m.AddWriteOp(
        MutationOpType::kInsert, "Orders",
        {"OrderId", "Customer", "Amount", "CreatedAt", "Tags", "Meta"},
        {{Value::Int64(1), Value::String("alice"), Value::Numeric(num1),
          Value::Timestamp(absl::FromUnixNanos(1765012345123456789LL)),
          googlesql::values::StringArray({"fast", "web"}),
          Value::Json(std::move(json1))}});
    GOOGLESQL_ASSERT_OK(txn->Write(m));
    GOOGLESQL_ASSERT_OK(txn->Commit());
  }

  // Verify Iceberg v3 metadata & Parquet were written cleanly on close.
  std::filesystem::path src_storage = env.path() / "source-db" / "storage";
  std::filesystem::path src_iceberg = src_storage / "iceberg";
  std::filesystem::path orders_meta =
      src_iceberg / "Orders" / "metadata" / "v1.metadata.json";
  ASSERT_TRUE(std::filesystem::exists(orders_meta));
  {
    std::ifstream ifs(orders_meta);
    json meta = json::parse(ifs);
    EXPECT_EQ(meta["format-version"], 3);
    EXPECT_EQ(meta["next-row-id"], 1);
    EXPECT_EQ(meta["snapshots"][0]["first-row-id"], 0);
    EXPECT_EQ(meta["snapshots"][0]["added-rows"], 1);
    EXPECT_EQ(meta["schemas"][0]["fields"][3]["type"], "timestamptz_ns");
  }
  // Secondary index must NOT be exported as a user Iceberg table.
  EXPECT_FALSE(std::filesystem::exists(src_iceberg / "OrdersByCustomer"));

  // 2) Provision a second database seeded via source.json pointing at src_iceberg.
  std::filesystem::path seed_storage = env.path() / "seeded-db" / "storage";
  std::filesystem::create_directories(seed_storage);
  {
    json src_cfg = {
        {"mode", "overlay"},
        {"read_only", false},
        {"base_iceberg_dir", src_iceberg.string()},
    };
    std::ofstream ofs(seed_storage / "source.json");
    ofs << src_cfg.dump(2);
  }

  {
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(
        auto seeded_db,
        Database::Create(&clock, "seeded-db",
                         SchemaChangeOperation{.statements = ddl}));

    // Read seeded row by primary key.
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(
        auto ro, seeded_db->CreateReadOnlyTransaction(ReadOnlyOptions()));
    ReadArg read_arg;
    read_arg.table = "Orders";
    read_arg.columns = {"OrderId", "Customer", "CreatedAt"};
    read_arg.key_set = KeySet::All();
    std::unique_ptr<RowCursor> cursor;
    GOOGLESQL_ASSERT_OK(ro->Read(read_arg, &cursor));
    ASSERT_TRUE(cursor->Next());
    EXPECT_EQ(cursor->ColumnValue(0).int64_value(), 1);
    EXPECT_EQ(cursor->ColumnValue(1).string_value(), "alice");
    EXPECT_EQ(absl::ToUnixNanos(cursor->ColumnValue(2).ToTime()),
              1765012345123456789LL);
    EXPECT_FALSE(cursor->Next());

    // Read seeded row via secondary index!
    ReadArg idx_arg;
    idx_arg.table = "Orders";
    idx_arg.index = "OrdersByCustomer";
    idx_arg.columns = {"OrderId", "Customer"};
    idx_arg.key_set = KeySet(Key({Value::String("alice")}));
    std::unique_ptr<RowCursor> idx_cursor;
    GOOGLESQL_ASSERT_OK(ro->Read(idx_arg, &idx_cursor));
    ASSERT_TRUE(idx_cursor->Next());
    EXPECT_EQ(idx_cursor->ColumnValue(0).int64_value(), 1);
    EXPECT_FALSE(idx_cursor->Next());

    // Write local overlay mutation.
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(
        auto rw, seeded_db->CreateReadWriteTransaction(ReadWriteOptions(),
                                                       RetryState{}));
    Mutation m;
    m.AddWriteOp(MutationOpType::kInsert, "Orders", {"OrderId", "Customer"},
                 {{Value::Int64(2), Value::String("bob")}});
    GOOGLESQL_ASSERT_OK(rw->Write(m));
    GOOGLESQL_ASSERT_OK(rw->Commit());
  }

  // 3) Simulate instant reset: wipe wal/ and iceberg/ in seeded-db, keep source.json.
  std::filesystem::remove_all(seed_storage / "wal");
  std::filesystem::remove_all(seed_storage / "iceberg");
  {
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(
        auto reset_db,
        Database::Create(&clock, "seeded-db",
                         SchemaChangeOperation{.statements = ddl}));
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(
        auto ro, reset_db->CreateReadOnlyTransaction(ReadOnlyOptions()));
    ReadArg read_arg;
    read_arg.table = "Orders";
    read_arg.columns = {"OrderId", "Customer"};
    read_arg.key_set = KeySet::All();
    std::unique_ptr<RowCursor> cursor;
    GOOGLESQL_ASSERT_OK(ro->Read(read_arg, &cursor));
    ASSERT_TRUE(cursor->Next());
    EXPECT_EQ(cursor->ColumnValue(0).int64_value(), 1);
    EXPECT_EQ(cursor->ColumnValue(1).string_value(), "alice");
    EXPECT_FALSE(cursor->Next());  // Overlay row 2 is gone after reset!
  }
}

TEST(IcebergDatabaseTest, LevelDbBackendRemainsSelectableAndNonInterfering) {
  ScopedStorageFlags env("leveldb");
  Clock clock;
  {
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(
        auto db, Database::Create(
                     &clock, "legacy-db",
                     SchemaChangeOperation{
                         .statements = {"CREATE TABLE T (Id INT64) PRIMARY KEY (Id)"}}));
  }
  std::filesystem::path storage = env.path() / "legacy-db" / "storage";
  EXPECT_TRUE(iceberg::IcebergStorage::IsLevelDbDirectory(storage));
  EXPECT_FALSE(iceberg::IcebergStorage::IsIcebergDirectory(storage));
}

}  // namespace
}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
