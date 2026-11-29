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

#include "backend/storage/persistent_storage.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "backend/datamodel/key_range.h"
#include "backend/storage/in_memory_storage.h"
#include "backend/storage/iterator.h"
#include "backend/storage/key_codec.h"
#include "backend/storage/value_codec.h"
#include "gmock/gmock.h"
#include "googlesql/base/testing/status_matchers.h"
#include "googlesql/public/json_value.h"
#include "googlesql/public/numeric_value.h"
#include "googlesql/public/simple_token_list.h"
#include "googlesql/public/types/type.h"
#include "googlesql/public/uuid_value.h"
#include "gtest/gtest.h"
#include "absl/strings/cord.h"
#include "leveldb/env.h"
#include "tests/common/proto_matchers.h"
#include "third_party/spanner_pg/datatypes/extended/pg_jsonb_type.h"
#include "third_party/spanner_pg/datatypes/extended/pg_numeric_type.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {
namespace {

using googlesql::values::Bool;
using googlesql::values::Double;
using googlesql::values::Int64;
using googlesql::values::Null;
using googlesql::values::Numeric;
using googlesql::values::String;

// Returns a unique temp directory path under TEST_TMPDIR (or /tmp).
std::string MakeTempDir(const std::string& suffix) {
  const char* test_tmpdir = std::getenv("TEST_TMPDIR");
  std::string base = test_tmpdir ? test_tmpdir : "/tmp";
  std::string path = base + "/persistent_storage_test_" + suffix + "_" +
                     std::to_string(getpid());
  std::filesystem::remove_all(path);
  return path;
}

class PersistentStorageTest : public testing::Test {
 protected:
  void SetUp() override {
    data_dir_ = MakeTempDir("basic");
    // Create the directory so Create() succeeds for basic tests.
    std::filesystem::create_directories(data_dir_);
    auto storage_or = PersistentStorage::Create(data_dir_);
    ASSERT_TRUE(storage_or.ok()) << storage_or.status();
    storage_ = std::move(*storage_or);
  }

  void TearDown() override {
    itr_.reset();
    storage_.reset();
    std::filesystem::remove_all(data_dir_);
  }

  const TableID kTableId0 = "test_table:0";
  const TableID kTableId1 = "test_table:1";
  const ColumnID kColumnID = "test_column:0";
  const KeyRange kKeyRange0To5 =
      KeyRange::ClosedOpen(Key({Int64(0)}), Key({Int64(5)}));

  std::string data_dir_;
  std::unique_ptr<PersistentStorage> storage_;
  std::unique_ptr<StorageIterator> itr_;
};

// ---------------------------------------------------------------------------
// Directory creation tests — these catch the mkdir bug.
// ---------------------------------------------------------------------------

// This is the exact scenario that triggered the bug: the storage path includes
// nested directories that don't exist yet (e.g., {data_dir}/{db_id}/storage/).
TEST(PersistentStorageCreateTest, CreatesNestedParentDirectories) {
  std::string base = MakeTempDir("mkdir");
  // Simulate the path database.cc builds: {data_dir}/{database_id}/storage
  std::string nested_path = base + "/my-database-1234/storage";

  // The parent directories should NOT exist yet.
  ASSERT_FALSE(std::filesystem::exists(base));

  auto storage_or = PersistentStorage::Create(nested_path);
  ASSERT_TRUE(storage_or.ok()) << storage_or.status();

  // Verify the directories were created.
  EXPECT_TRUE(std::filesystem::exists(nested_path));
  EXPECT_TRUE(std::filesystem::is_directory(nested_path));

  // Verify LevelDB files exist in the directory.
  bool has_files = false;
  for (const auto& entry : std::filesystem::directory_iterator(nested_path)) {
    has_files = true;
    break;
  }
  EXPECT_TRUE(has_files) << "LevelDB should have created files in "
                         << nested_path;

  // Clean up.
  storage_or->reset();
  std::filesystem::remove_all(base);
}

TEST(PersistentStorageCreateTest, CreatesDeeplyNestedDirectories) {
  std::string base = MakeTempDir("deep");
  std::string deep_path = base + "/a/b/c/d/e/storage";

  ASSERT_FALSE(std::filesystem::exists(base));

  auto storage_or = PersistentStorage::Create(deep_path);
  ASSERT_TRUE(storage_or.ok()) << storage_or.status();
  EXPECT_TRUE(std::filesystem::exists(deep_path));

  storage_or->reset();
  std::filesystem::remove_all(base);
}

TEST(PersistentStorageCreateTest, SucceedsWhenDirectoryAlreadyExists) {
  std::string base = MakeTempDir("existing");
  std::filesystem::create_directories(base);

  auto storage_or = PersistentStorage::Create(base);
  ASSERT_TRUE(storage_or.ok()) << storage_or.status();

  storage_or->reset();
  std::filesystem::remove_all(base);
}

// ---------------------------------------------------------------------------
// Open, close, and reopen — data persistence across restarts.
// ---------------------------------------------------------------------------

TEST(PersistentStorageCreateTest, DataPersistsAcrossCloseAndReopen) {
  std::string base = MakeTempDir("persist");
  std::string path = base + "/db/storage";
  const TableID table_id = "persist_table:0";
  const ColumnID col_id = "col:0";
  absl::Time t0 = absl::Now();

  // Open, write, close.
  {
    auto storage_or = PersistentStorage::Create(path);
    ASSERT_TRUE(storage_or.ok()) << storage_or.status();
    GOOGLESQL_ASSERT_OK((*storage_or)
                            ->Write(t0, table_id, Key({Int64(42)}), {col_id},
                                    {String("hello")}));
  }  // storage destroyed here, LevelDB closed.

  // Reopen and verify data survived.
  {
    auto storage_or = PersistentStorage::Create(path);
    ASSERT_TRUE(storage_or.ok()) << storage_or.status();
    std::vector<googlesql::Value> values;
    GOOGLESQL_ASSERT_OK(
        (*storage_or)
            ->Lookup(t0, table_id, Key({Int64(42)}), {col_id}, &values));
    EXPECT_THAT(values, testing::ElementsAre(String("hello")));
  }

  std::filesystem::remove_all(base);
}

TEST(PersistentStorageCodecTest, UuidValueAndKeyRoundTrip) {
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      googlesql::UuidValue first_uuid,
      googlesql::UuidValue::FromString(
          "00000000-0000-0000-0000-000000000001"));
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      googlesql::UuidValue second_uuid,
      googlesql::UuidValue::FromString(
          "00000000-0000-0000-0000-000000000002"));
  const googlesql::Value first = googlesql::Value::Uuid(first_uuid);
  const googlesql::Value second = googlesql::Value::Uuid(second_uuid);
  const googlesql::Value null_uuid = googlesql::values::NullUuid();
  const googlesql::Value uuid_array = googlesql::values::Array(
      googlesql::types::UuidArrayType(), {first, null_uuid, second});
  for (const googlesql::Value& value :
       {first, second, null_uuid, uuid_array}) {
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(const std::string encoded,
                                   EncodeValue(value));
    EXPECT_EQ(DecodeValue(encoded), value);
  }

  Key first_key({first});
  Key second_key({second});
  EXPECT_LT(EncodeKey(first_key), EncodeKey(second_key));
  EXPECT_NE(EncodeKey(first_key),
            EncodeKey(Key({String(first_uuid.ToString())})));
  first_key.SetColumnDescending(0, true);
  second_key.SetColumnDescending(0, true);
  EXPECT_GT(EncodeKey(first_key), EncodeKey(second_key));
}

// EncodeKey must order keys exactly as Key::Compare does, since range reads
// scan the encoded form.
int Sign(int value) { return (value > 0) - (value < 0); }

int EncodedCompare(const Key& a, const Key& b) {
  return Sign(EncodeKey(a).compare(EncodeKey(b)));
}

TEST(PersistentStorageCodecTest, NullKeysOrderLikeKeyCompare) {
  for (bool descending : {false, true}) {
    for (bool nulls_last : {false, true}) {
      // Bool tags are the extreme non-NULL tag bytes (0x01 ascending,
      // 0xFE once inverted), so they sit right next to the NULL markers.
      std::vector<Key> keys = {Key({googlesql::values::NullBool()}),
                               Key({Bool(false)}), Key({Bool(true)})};
      std::vector<Key> int_keys = {Key({googlesql::values::NullInt64()}),
                                   Key({Int64(-5)}), Key({Int64(7)})};
      keys.insert(keys.end(), int_keys.begin(), int_keys.end());
      for (Key& key : keys) {
        key.SetColumnDescending(0, descending);
        key.SetColumnNullsLast(0, nulls_last);
      }
      for (size_t i = 0; i < keys.size(); ++i) {
        for (size_t j = 0; j < keys.size(); ++j) {
          if (keys[i].ColumnValue(0).type() !=
              keys[j].ColumnValue(0).type()) {
            continue;
          }
          EXPECT_EQ(EncodedCompare(keys[i], keys[j]),
                    Sign(keys[i].Compare(keys[j])))
              << keys[i].DebugString() << " vs " << keys[j].DebugString()
              << " descending=" << descending
              << " nulls_last=" << nulls_last;
        }
      }
    }
  }
}

TEST(PersistentStorageCodecTest, DoubleKeysOrderLikeKeyCompare) {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  const std::vector<double> doubles = {-nan, nan, -inf,  -1.5, -0.0, 0.0,
                                       2.5,  inf, std::numeric_limits<double>::max(),
                                       std::numeric_limits<double>::lowest()};
  for (bool descending : {false, true}) {
    std::vector<Key> keys;
    for (double d : doubles) {
      keys.push_back(Key({Double(d)}));
      keys.back().SetColumnDescending(0, descending);
    }
    for (const Key& a : keys) {
      for (const Key& b : keys) {
        EXPECT_EQ(EncodedCompare(a, b), Sign(a.Compare(b)))
            << a.DebugString() << " vs " << b.DebugString()
            << " descending=" << descending;
      }
    }
  }
  // One row per logical key: -0.0 and 0.0, and every NaN, encode alike.
  EXPECT_EQ(EncodeKey(Key({Double(-0.0)})), EncodeKey(Key({Double(0.0)})));
  EXPECT_EQ(EncodeKey(Key({Double(nan)})), EncodeKey(Key({Double(-nan)})));
  EXPECT_EQ(EncodeKey(Key({Double(nan)})),
            EncodeKey(Key({Double(std::numeric_limits<double>::signaling_NaN())})));
}

TEST(PersistentStorageCreateTest, CheckpointIsFrozenPointInTimeCopy) {
  std::string base = MakeTempDir("checkpoint");
  std::string source_path = base + "/db/storage";
  std::string checkpoint_path = base + "/backup/storage";
  const TableID table_id = "checkpoint_table:0";
  const ColumnID column_id = "payload:0";
  const absl::Time first_timestamp = absl::Now();
  const absl::Time second_timestamp = first_timestamp + absl::Seconds(1);

  auto source = PersistentStorage::Create(source_path);
  ASSERT_TRUE(source.ok()) << source.status();
  GOOGLESQL_ASSERT_OK((*source)->Write(first_timestamp, table_id,
                                       Key({Int64(1)}), {column_id},
                                       {String("before-checkpoint")}));
  GOOGLESQL_ASSERT_OK((*source)->CreateCheckpoint(checkpoint_path));
  GOOGLESQL_ASSERT_OK((*source)->Write(second_timestamp, table_id,
                                       Key({Int64(1)}), {column_id},
                                       {String("after-checkpoint")}));

  auto checkpoint = PersistentStorage::Create(checkpoint_path);
  ASSERT_TRUE(checkpoint.ok()) << checkpoint.status();
  std::vector<googlesql::Value> values;
  GOOGLESQL_ASSERT_OK((*checkpoint)
                          ->Lookup(second_timestamp, table_id, Key({Int64(1)}),
                                   {column_id}, &values));
  EXPECT_THAT(values, testing::ElementsAre(String("before-checkpoint")));

  checkpoint->reset();
  source->reset();
  std::filesystem::remove_all(base);
}

TEST(PersistentStorageCreateTest, CheckpointCopiesAnEarlierSnapshot) {
  const std::string base = MakeTempDir("checkpoint_snapshot");
  const TableID table_id = "checkpoint_table:0";
  const ColumnID column_id = "payload:0";
  const absl::Time first = absl::Now();
  const absl::Time second = first + absl::Seconds(1);
  auto source = PersistentStorage::Create(base + "/db/storage");
  ASSERT_TRUE(source.ok()) << source.status();
  GOOGLESQL_ASSERT_OK((*source)->Write(first, table_id, Key({Int64(1)}),
                                       {column_id}, {String("captured")}));
  std::shared_ptr<const leveldb::Snapshot> snapshot =
      (*source)->TakeSnapshot();
  // A commit after the snapshot, while the checkpoint has not been copied yet.
  GOOGLESQL_ASSERT_OK((*source)->Write(second, table_id, Key({Int64(1)}),
                                       {column_id}, {String("later")}));
  GOOGLESQL_ASSERT_OK((*source)->Write(second, table_id, Key({Int64(2)}),
                                       {column_id}, {String("later")}));
  GOOGLESQL_ASSERT_OK((*source)->CreateCheckpoint(
      base + "/backup/storage", absl::InfiniteFuture(), absl::InfiniteFuture(),
      snapshot));
  snapshot.reset();

  auto checkpoint = PersistentStorage::Create(base + "/backup/storage");
  ASSERT_TRUE(checkpoint.ok()) << checkpoint.status();
  std::vector<googlesql::Value> values;
  GOOGLESQL_ASSERT_OK((*checkpoint)->Lookup(second, table_id, Key({Int64(1)}),
                                            {column_id}, &values));
  EXPECT_THAT(values, testing::ElementsAre(String("captured")));
  values.clear();
  EXPECT_FALSE((*checkpoint)
                   ->Lookup(second, table_id, Key({Int64(2)}), {column_id},
                            &values)
                   .ok());

  checkpoint->reset();
  source->reset();
  std::filesystem::remove_all(base);
}

TEST(PersistentStorageCreateTest, CheckpointKeepsVersionsUpToVersionTime) {
  const std::string base = MakeTempDir("checkpoint_version_time");
  const TableID table_id = "checkpoint_table:0";
  const ColumnID column_id = "payload:0";
  const absl::Time first = absl::Now();
  const absl::Time second = first + absl::Seconds(1);
  const absl::Time third = first + absl::Seconds(2);

  auto source = PersistentStorage::Create(base + "/db/storage");
  ASSERT_TRUE(source.ok()) << source.status();
  GOOGLESQL_ASSERT_OK((*source)->Write(first, table_id, Key({Int64(1)}),
                                       {column_id}, {String("first")}));
  GOOGLESQL_ASSERT_OK((*source)->Write(first, table_id, Key({Int64(3)}),
                                       {column_id}, {String("deleted-later")}));
  GOOGLESQL_ASSERT_OK((*source)->Write(second, table_id, Key({Int64(1)}),
                                       {column_id}, {String("second")}));
  GOOGLESQL_ASSERT_OK((*source)->Write(third, table_id, Key({Int64(1)}),
                                       {column_id}, {String("third")}));
  GOOGLESQL_ASSERT_OK((*source)->Write(third, table_id, Key({Int64(2)}),
                                       {column_id},
                                       {String("inserted-later")}));
  GOOGLESQL_ASSERT_OK(
      (*source)->Delete(third, table_id, KeyRange::Point(Key({Int64(3)}))));

  absl::StatusOr<int64_t> historical_changed =
      (*source)->CreateCheckpoint(base + "/historical/storage", second, first);
  ASSERT_TRUE(historical_changed.ok()) << historical_changed.status();
  absl::StatusOr<int64_t> latest_changed = (*source)->CreateCheckpoint(
      base + "/latest/storage", absl::InfiniteFuture(), first);
  ASSERT_TRUE(latest_changed.ok()) << latest_changed.status();
  absl::StatusOr<int64_t> unchanged =
      (*source)->CreateCheckpoint(base + "/unchanged/storage", first, second);
  ASSERT_TRUE(unchanged.ok()) << unchanged.status();
  EXPECT_GT(*historical_changed, 0);
  EXPECT_GT(*latest_changed, *historical_changed);
  EXPECT_EQ(*unchanged, 0);

  auto historical = PersistentStorage::Create(base + "/historical/storage");
  ASSERT_TRUE(historical.ok()) << historical.status();
  std::unique_ptr<StorageIterator> iterator;
  GOOGLESQL_ASSERT_OK((*historical)->Read(absl::InfiniteFuture(), table_id,
                                          KeyRange::All(), {column_id},
                                          &iterator));
  std::vector<std::pair<int64_t, std::string>> rows;
  while (iterator->Next()) {
    rows.emplace_back(iterator->Key().ColumnValue(0).int64_value(),
                      iterator->ColumnValue(0).string_value());
  }
  GOOGLESQL_EXPECT_OK(iterator->Status());
  EXPECT_THAT(rows, testing::ElementsAre(testing::Pair(1, "second"),
                                         testing::Pair(3, "deleted-later")));

  iterator.reset();
  historical->reset();
  source->reset();
  std::filesystem::remove_all(base);
}

TEST(PersistentStorageCreateTest,
     CheckpointWhileWritingRestoresOneCompletePointInTime) {
  std::string base = MakeTempDir("checkpoint_while_writing");
  std::string source_path = base + "/db/storage";
  std::string checkpoint_path = base + "/backup/storage";
  const TableID table_id = "checkpoint_table:0";
  const ColumnID sequence_column = "sequence:0";
  const ColumnID payload_column = "payload:0";
  const absl::Time base_timestamp = absl::Now();

  auto source = PersistentStorage::Create(source_path);
  ASSERT_TRUE(source.ok()) << source.status();
  for (int i = 0; i < 100; ++i) {
    GOOGLESQL_ASSERT_OK((*source)->Write(
        base_timestamp + absl::Microseconds(i), table_id, Key({Int64(i)}),
        {sequence_column, payload_column},
        {Int64(i), String(absl::StrCat("value-", i))}));
  }

  std::atomic<bool> stop{false};
  std::atomic<int> completed{100};
  std::atomic<int> errors{0};
  std::thread writer([&]() {
    int sequence = 100;
    while (!stop.load()) {
      absl::Status status = (*source)->Write(
          base_timestamp + absl::Microseconds(sequence), table_id,
          Key({Int64(sequence)}), {sequence_column, payload_column},
          {Int64(sequence), String(absl::StrCat("value-", sequence))});
      if (!status.ok()) {
        ++errors;
        break;
      }
      completed.store(++sequence);
      absl::SleepFor(absl::Milliseconds(1));
    }
  });
  while (completed.load() == 100 && errors.load() == 0) {
    std::this_thread::yield();
  }

  absl::Status checkpoint_status =
      (*source)->CreateCheckpoint(checkpoint_path).status();
  stop.store(true);
  writer.join();
  GOOGLESQL_ASSERT_OK(checkpoint_status);
  ASSERT_EQ(errors.load(), 0);

  auto checkpoint = PersistentStorage::Create(checkpoint_path);
  ASSERT_TRUE(checkpoint.ok()) << checkpoint.status();
  std::unique_ptr<StorageIterator> iterator;
  GOOGLESQL_ASSERT_OK((*checkpoint)->Read(
      absl::InfiniteFuture(), table_id, KeyRange::All(),
      {sequence_column, payload_column}, &iterator));
  int restored_rows = 0;
  while (iterator->Next()) {
    ASSERT_EQ(iterator->NumColumns(), 2);
    const int64_t sequence = iterator->ColumnValue(0).int64_value();
    EXPECT_EQ(iterator->ColumnValue(1).string_value(),
              absl::StrCat("value-", sequence));
    ++restored_rows;
  }
  GOOGLESQL_EXPECT_OK(iterator->Status());
  EXPECT_GE(restored_rows, 100);
  EXPECT_LE(restored_rows, completed.load());

  iterator.reset();
  checkpoint->reset();
  source->reset();
  std::filesystem::remove_all(base);
}

TEST(PersistentStorageCreateTest, ArrayValuesPersistAcrossCloseAndReopen) {
  std::string base = MakeTempDir("array_persist");
  std::string path = base + "/db/storage";
  const TableID table_id = "array_table:0";
  const ColumnID int_array_col = "int_array:0";
  const ColumnID string_array_col = "string_array:0";
  const ColumnID double_array_col = "double_array:0";
  const ColumnID bool_array_col = "bool_array:0";
  const ColumnID numeric_array_col = "numeric_array:0";
  const ColumnID json_array_col = "json_array:0";
  const ColumnID empty_array_col = "empty_array:0";
  const ColumnID null_array_col = "null_array:0";
  absl::Time t0 = absl::Now();

  auto numeric = [](absl::string_view value) {
    return Numeric(googlesql::NumericValue::FromStringStrict(value).value());
  };
  auto json = [](absl::string_view value) {
    return googlesql::values::Json(
        googlesql::JSONValue::ParseJSONString(value).value());
  };

  googlesql::Value int_array = googlesql::values::Array(
      googlesql::types::Int64ArrayType(),
      {Int64(1), Null(googlesql::types::Int64Type()), Int64(3)});
  googlesql::Value string_array = googlesql::values::Array(
      googlesql::types::StringArrayType(), {String("tag1"), String("tag2")});
  googlesql::Value double_array = googlesql::values::Array(
      googlesql::types::DoubleArrayType(), {Double(1.25), Double(2.5)});
  googlesql::Value bool_array = googlesql::values::Array(
      googlesql::types::BoolArrayType(), {Bool(true), Bool(false)});
  googlesql::Value numeric_array =
      googlesql::values::Array(googlesql::types::NumericArrayType(),
                               {numeric("123.456"), numeric("-0.000001")});
  googlesql::Value json_array =
      googlesql::values::Array(googlesql::types::JsonArrayType(),
                               {json(R"({"a":1})"), json(R"(["b",2])")});
  googlesql::Value empty_array =
      googlesql::Value::EmptyArray(googlesql::types::StringArrayType());
  googlesql::Value null_array =
      googlesql::values::Null(googlesql::types::StringArrayType());

  {
    auto storage_or = PersistentStorage::Create(path);
    ASSERT_TRUE(storage_or.ok()) << storage_or.status();
    GOOGLESQL_ASSERT_OK(
        (*storage_or)
            ->Write(t0, table_id, Key({Int64(42)}),
                    {int_array_col, string_array_col, double_array_col,
                     bool_array_col, numeric_array_col, json_array_col,
                     empty_array_col, null_array_col},
                    {int_array, string_array, double_array, bool_array,
                     numeric_array, json_array, empty_array, null_array}));
  }

  {
    auto storage_or = PersistentStorage::Create(path);
    ASSERT_TRUE(storage_or.ok()) << storage_or.status();
    std::vector<googlesql::Value> values;
    GOOGLESQL_ASSERT_OK(
        (*storage_or)
            ->Lookup(t0, table_id, Key({Int64(42)}),
                     {int_array_col, string_array_col, double_array_col,
                      bool_array_col, numeric_array_col, json_array_col,
                      empty_array_col, null_array_col},
                     &values));
    EXPECT_THAT(values,
                testing::ElementsAre(int_array, string_array, double_array,
                                     bool_array, numeric_array, json_array,
                                     empty_array, null_array));
  }

  std::filesystem::remove_all(base);
}

// A table with full-text search columns or PostgreSQL NUMERIC and JSONB
// columns: the first write of such a row used to end the emulator process.
TEST(PersistentStorageCreateTest,
     TokenListAndPgValuesPersistAcrossCloseAndReopen) {
  using postgres_translator::spangres::datatypes::CreatePgJsonbValueFromNormalized;
  using postgres_translator::spangres::datatypes::CreatePgNumericValueFromNormalized;
  using postgres_translator::spangres::datatypes::GetPgJsonbNormalizedValue;
  using postgres_translator::spangres::datatypes::GetPgJsonbType;
  using postgres_translator::spangres::datatypes::GetPgNumericArrayType;
  using postgres_translator::spangres::datatypes::GetPgNumericNormalizedValue;
  using postgres_translator::spangres::datatypes::GetPgNumericType;

  std::string base = MakeTempDir("tokenlist_pg_persist");
  std::string path = base + "/db/storage";
  const TableID table_id = "search_table:0";
  const ColumnID tokens_col = "tokens:0";
  const ColumnID null_tokens_col = "null_tokens:0";
  const ColumnID numeric_col = "pg_numeric:0";
  const ColumnID jsonb_col = "pg_jsonb:0";
  const ColumnID numeric_array_col = "pg_numeric_array:0";
  const ColumnID null_numeric_col = "null_pg_numeric:0";
  absl::Time t0 = absl::Now();

  googlesql::tokens::TokenListBuilder builder;
  builder.Add(googlesql::tokens::TextToken::Make("hello"));
  builder.Add(googlesql::tokens::TextToken::Make("world"));
  const googlesql::Value tokens = googlesql::Value::TokenList(builder.Build());
  const googlesql::Value numeric =
      CreatePgNumericValueFromNormalized(absl::Cord("12.50"));
  const googlesql::Value jsonb =
      CreatePgJsonbValueFromNormalized(absl::Cord(R"({"a": 1})"));
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      const googlesql::Value numeric_array,
      googlesql::Value::MakeArray(
          GetPgNumericArrayType(),
          {CreatePgNumericValueFromNormalized(absl::Cord("1.5")),
           googlesql::values::Null(GetPgNumericType())}));
  const std::vector<ColumnID> columns = {tokens_col,        null_tokens_col,
                                         numeric_col,       jsonb_col,
                                         numeric_array_col, null_numeric_col};

  {
    auto storage_or = PersistentStorage::Create(path);
    ASSERT_TRUE(storage_or.ok()) << storage_or.status();
    GOOGLESQL_ASSERT_OK((*storage_or)
                            ->Write(t0, table_id, Key({Int64(1)}), columns,
                                    {tokens, googlesql::Value::NullTokenList(),
                                     numeric, jsonb, numeric_array,
                                     googlesql::values::Null(
                                         GetPgNumericType())}));
  }

  {
    auto storage_or = PersistentStorage::Create(path);
    ASSERT_TRUE(storage_or.ok()) << storage_or.status();
    std::vector<googlesql::Value> values;
    GOOGLESQL_ASSERT_OK(
        (*storage_or)->Lookup(t0, table_id, Key({Int64(1)}), columns, &values));
    ASSERT_EQ(values.size(), 6u);

    ASSERT_TRUE(values[0].is_valid());
    ASSERT_TRUE(values[0].type()->IsTokenList());
    ASSERT_FALSE(values[0].is_null());
    EXPECT_EQ(values[0].tokenlist_value().GetBytes(),
              tokens.tokenlist_value().GetBytes());

    ASSERT_TRUE(values[1].is_valid());
    EXPECT_TRUE(values[1].type()->IsTokenList());
    EXPECT_TRUE(values[1].is_null());

    // PG.NUMERIC values compare through PostgreSQL code, which needs a memory
    // context this test does not set up, so compare the stored text.
    ASSERT_TRUE(values[2].is_valid());
    ASSERT_EQ(values[2].type(), GetPgNumericType());
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(const absl::Cord numeric_text,
                                   GetPgNumericNormalizedValue(values[2]));
    EXPECT_EQ(numeric_text, "12.50");

    ASSERT_TRUE(values[3].is_valid());
    ASSERT_EQ(values[3].type(), GetPgJsonbType());
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(const absl::Cord jsonb_text,
                                   GetPgJsonbNormalizedValue(values[3]));
    EXPECT_EQ(jsonb_text, R"({"a": 1})");

    ASSERT_TRUE(values[4].is_valid());
    ASSERT_EQ(values[4].type(), GetPgNumericArrayType());
    ASSERT_EQ(values[4].num_elements(), 2);
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(
        const absl::Cord element_text,
        GetPgNumericNormalizedValue(values[4].element(0)));
    EXPECT_EQ(element_text, "1.5");
    EXPECT_TRUE(values[4].element(1).is_null());

    ASSERT_TRUE(values[5].is_valid());
    EXPECT_EQ(values[5].type(), GetPgNumericType());
    EXPECT_TRUE(values[5].is_null());
  }

  std::filesystem::remove_all(base);
}

// ---------------------------------------------------------------------------
// Basic CRUD — mirrors a subset of in_memory_storage_test.cc to ensure
// PersistentStorage behaves identically.
// ---------------------------------------------------------------------------

TEST_F(PersistentStorageTest, LookupByTable) {
  absl::Time t0 = absl::Now();

  GOOGLESQL_EXPECT_OK(storage_->Write(t0, kTableId0, Key({Int64(1)}),
                                      {kColumnID}, {String("value-1")}));
  GOOGLESQL_EXPECT_OK(storage_->Write(t0, kTableId1, Key({Int64(10)}),
                                      {kColumnID}, {String("value-10")}));

  std::vector<googlesql::Value> values;
  GOOGLESQL_EXPECT_OK(
      storage_->Lookup(t0, kTableId0, Key({Int64(1)}), {kColumnID}, &values));
  EXPECT_THAT(values, testing::ElementsAre(String("value-1")));
  GOOGLESQL_EXPECT_OK(
      storage_->Lookup(t0, kTableId1, Key({Int64(10)}), {kColumnID}, &values));
  EXPECT_THAT(values, testing::ElementsAre(String("value-10")));
}

TEST_F(PersistentStorageTest, ReadRangeFromSingleTable) {
  absl::Time t0 = absl::Now();

  for (int i = 0; i < 5; ++i) {
    GOOGLESQL_EXPECT_OK(storage_->Write(t0, kTableId0, Key({Int64(i)}),
                                        {kColumnID},
                                        {String(absl::StrCat("value-", i))}));
  }

  GOOGLESQL_EXPECT_OK(
      storage_->Read(t0, kTableId0, kKeyRange0To5, {kColumnID}, &itr_));
  for (int i = 0; i < 5; ++i) {
    EXPECT_TRUE(itr_->Next());
    EXPECT_EQ(itr_->NumColumns(), 1);
    EXPECT_EQ(itr_->ColumnValue(0), String(absl::StrCat("value-", i)));
  }
  EXPECT_FALSE(itr_->Next());
}

// LevelDB orders the rows of a table by the length of their encoded key before
// the key itself. Range reads and deletes must still find every row in the
// range when the keys have different lengths, as in a unique index lookup of
// one value of a STRING column.
TEST_F(PersistentStorageTest, RangesCoverKeysOfDifferentLengths) {
  absl::Time t0 = absl::Now();
  const std::vector<Key> keys = {
      Key({String("user14@example.com"), Int64(3)}),
      Key({String("user14@example.com"), Int64(1234567)}),
      Key({String("user5@example.com"), Int64(7)}),
      Key({String("user100@example.com"), Int64(8)}),
      Key({String("a"), Int64(9)}),
      Key({String("zz"), Int64(10)}),
  };
  for (const Key& key : keys) {
    GOOGLESQL_ASSERT_OK(
        storage_->Write(t0, kTableId0, key, {kColumnID}, {String("v")}));
  }
  auto read_keys = [&](const KeyRange& range) {
    std::vector<Key> found;
    EXPECT_TRUE(
        storage_->Read(t0, kTableId0, range, {kColumnID}, &itr_).ok());
    while (itr_->Next()) {
      found.push_back(itr_->Key());
    }
    return found;
  };

  EXPECT_THAT(
      read_keys(KeyRange::Prefix(Key({String("user14@example.com")}))
                    .ToClosedOpen()),
      testing::ElementsAre(keys[0], keys[1]));
  EXPECT_THAT(read_keys(KeyRange::ClosedOpen(Key({String("user")}),
                                             Key({String("user5")}))),
              testing::ElementsAre(keys[3], keys[0], keys[1]));
  EXPECT_THAT(read_keys(KeyRange::All()),
              testing::ElementsAre(keys[4], keys[3], keys[0], keys[1], keys[2],
                          keys[5]));

  // Deleting a prefix removes every row with the prefix.
  GOOGLESQL_ASSERT_OK(storage_->Delete(
      t0 + absl::Seconds(1), kTableId0,
      KeyRange::Prefix(Key({String("user14@example.com")})).ToClosedOpen()));
  itr_.reset();
  std::vector<Key> remaining;
  GOOGLESQL_ASSERT_OK(storage_->Read(t0 + absl::Seconds(1), kTableId0,
                                     KeyRange::All(), {kColumnID}, &itr_));
  while (itr_->Next()) {
    remaining.push_back(itr_->Key());
  }
  EXPECT_THAT(remaining, testing::ElementsAre(keys[4], keys[3], keys[2], keys[5]));
}

// Every range shape, over composite keys, agrees with InMemoryStorage: an
// inclusive limit includes the rows the endpoint prefixes, an exclusive start
// excludes them.
TEST_F(PersistentStorageTest, RangeEndpointsOverCompositeKeysMatchInMemory) {
  absl::Time t0 = absl::Now();
  InMemoryStorage in_memory;
  std::vector<Key> keys;
  for (int64_t a = 1; a <= 4; ++a) {
    keys.push_back(Key({Int64(a)}));
    for (int64_t b = 1; b <= 3; ++b) {
      keys.push_back(Key({Int64(a), Int64(b)}));
    }
  }
  for (const Key& key : keys) {
    GOOGLESQL_ASSERT_OK(
        storage_->Write(t0, kTableId0, key, {kColumnID}, {String("v")}));
    GOOGLESQL_ASSERT_OK(
        in_memory.Write(t0, kTableId0, key, {kColumnID}, {String("v")}));
  }
  auto read_keys = [&](Storage* storage, absl::Time ts, const KeyRange& range) {
    std::vector<Key> found;
    std::unique_ptr<StorageIterator> itr;
    EXPECT_TRUE(storage->Read(ts, kTableId0, range.ToClosedOpen(), {kColumnID},
                              &itr)
                    .ok());
    while (itr->Next()) found.push_back(itr->Key());
    return found;
  };
  const Key two({Int64(2)});
  const Key three({Int64(3)});
  const Key two_two({Int64(2), Int64(2)});
  const std::vector<KeyRange> ranges = {
      KeyRange::ClosedClosed(two, three),   KeyRange::OpenClosed(two, three),
      KeyRange::OpenOpen(two, three),       KeyRange::ClosedOpen(two, three),
      KeyRange::ClosedClosed(two_two, three), KeyRange::OpenOpen(two_two, three),
      KeyRange::Point(two),                 KeyRange::Prefix(two),
      KeyRange::ClosedClosed(Key::Empty(), two), KeyRange::All(),
  };
  for (const KeyRange& range : ranges) {
    EXPECT_THAT(read_keys(storage_.get(), t0, range),
                testing::ElementsAreArray(read_keys(&in_memory, t0, range)))
        << range.DebugString();
  }
  EXPECT_THAT(read_keys(storage_.get(), t0, KeyRange::ClosedClosed(two, three)),
              testing::Contains(Key({Int64(3), Int64(1)})));
  EXPECT_THAT(read_keys(storage_.get(), t0, KeyRange::OpenOpen(two, three)),
              testing::Not(testing::Contains(Key({Int64(2), Int64(1)}))));

  // A delete over an inclusive range removes the rows its limit prefixes.
  const absl::Time t1 = t0 + absl::Seconds(1);
  const KeyRange deleted = KeyRange::OpenClosed(two, three);
  GOOGLESQL_ASSERT_OK(storage_->Delete(t1, kTableId0, deleted.ToClosedOpen()));
  GOOGLESQL_ASSERT_OK(in_memory.Delete(t1, kTableId0, deleted.ToClosedOpen()));
  EXPECT_THAT(read_keys(storage_.get(), t1, KeyRange::All()),
              testing::ElementsAreArray(
                  read_keys(&in_memory, t1, KeyRange::All())));
  EXPECT_THAT(read_keys(storage_.get(), t1, KeyRange::Prefix(three)),
              testing::IsEmpty());
  EXPECT_THAT(read_keys(storage_.get(), t1, KeyRange::Prefix(two)),
              testing::SizeIs(4));
}

TEST_F(PersistentStorageTest, LookupByTimestamp) {
  absl::Time write_ts = absl::Now();

  GOOGLESQL_EXPECT_OK(storage_->Write(write_ts, kTableId0, Key({Int64(1)}),
                                      {kColumnID}, {String("value-1")}));

  std::vector<googlesql::Value> values;
  GOOGLESQL_EXPECT_OK(storage_->Lookup(write_ts, kTableId0, Key({Int64(1)}),
                                       {kColumnID}, &values));
  EXPECT_THAT(values, testing::ElementsAre(String("value-1")));

  // Future timestamp should still find the value.
  absl::Time future_ts = write_ts + absl::Nanoseconds(24);
  GOOGLESQL_EXPECT_OK(storage_->Lookup(future_ts, kTableId0, Key({Int64(1)}),
                                       {kColumnID}, &values));
  EXPECT_THAT(values, testing::ElementsAre(String("value-1")));

  // Before write timestamp should not find the value.
  // Use microsecond delta since PersistentStorage encodes timestamps in
  // microsecond precision (absl::ToUnixMicros).
  absl::Time before_ts = write_ts - absl::Microseconds(1);
  EXPECT_THAT(storage_->Lookup(before_ts, kTableId0, Key({Int64(1)}),
                               {kColumnID}, &values),
              googlesql_base::testing::StatusIs(absl::StatusCode::kNotFound));
}

// A LevelDB environment whose table reads fail once `fail` is set.
class FailingReadEnv : public leveldb::EnvWrapper {
 public:
  FailingReadEnv() : leveldb::EnvWrapper(leveldb::Env::Default()) {}

  leveldb::Status NewRandomAccessFile(
      const std::string& name, leveldb::RandomAccessFile** result) override {
    leveldb::RandomAccessFile* file = nullptr;
    leveldb::Status status = target()->NewRandomAccessFile(name, &file);
    if (status.ok()) *result = new FailingFile(file, &fail);
    return status;
  }

  std::atomic<bool> fail = false;

 private:
  class FailingFile : public leveldb::RandomAccessFile {
   public:
    FailingFile(leveldb::RandomAccessFile* file, std::atomic<bool>* fail)
        : file_(file), fail_(fail) {}
    leveldb::Status Read(uint64_t offset, size_t n, leveldb::Slice* result,
                         char* scratch) const override {
      if (fail_->load()) return leveldb::Status::IOError("injected");
      return file_->Read(offset, n, result, scratch);
    }

   private:
    std::unique_ptr<leveldb::RandomAccessFile> file_;
    std::atomic<bool>* fail_;
  };
};

TEST(PersistentStorageCreateTest, ReadErrorIsInternalNotNotFound) {
  const std::string base = MakeTempDir("read_error");
  const TableID table_id = "read_error_table:0";
  const ColumnID column_id = "payload:0";
  const absl::Time t0 = absl::Now();
  {
    auto storage = PersistentStorage::Create(base);
    ASSERT_TRUE(storage.ok()) << storage.status();
    GOOGLESQL_ASSERT_OK((*storage)->Write(t0, table_id, Key({Int64(1)}),
                                          {column_id}, {String("v")}));
  }
  // Reopening flushes the recovered log to a table file, which reads then hit.
  FailingReadEnv env;
  auto storage = PersistentStorage::Create(base, &env);
  ASSERT_TRUE(storage.ok()) << storage.status();
  env.fail = true;
  std::vector<googlesql::Value> values;
  EXPECT_THAT((*storage)->Lookup(t0, table_id, Key({Int64(1)}), {column_id},
                                 &values),
              googlesql_base::testing::StatusIs(absl::StatusCode::kInternal));
  env.fail = false;
  GOOGLESQL_EXPECT_OK((*storage)->Lookup(t0, table_id, Key({Int64(1)}),
                                         {column_id}, &values));
  storage->reset();
  std::filesystem::remove_all(base);
}

TEST_F(PersistentStorageTest, LookupMissingKeyReturnsNotFound) {
  absl::Time t0 = absl::Now();

  GOOGLESQL_EXPECT_OK(storage_->Write(t0, kTableId0, Key({Int64(1)}),
                                      {kColumnID}, {String("value-1")}));

  std::vector<googlesql::Value> values;
  EXPECT_THAT(
      storage_->Lookup(t0, kTableId0, Key({Int64(100)}), {kColumnID}, &values),
      googlesql_base::testing::StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(PersistentStorageTest, DeleteAndLookup) {
  absl::Time write_ts = absl::Now();
  absl::Time delete_ts = write_ts + absl::Seconds(1);
  absl::Time after_delete_ts = delete_ts + absl::Seconds(1);
  Key key({Int64(1)});

  GOOGLESQL_EXPECT_OK(storage_->Write(write_ts, kTableId0, key, {kColumnID},
                                      {String("value-1")}));
  GOOGLESQL_EXPECT_OK(
      storage_->Delete(delete_ts, kTableId0, KeyRange::Point(key)));

  // Before delete: still visible.
  std::vector<googlesql::Value> values;
  GOOGLESQL_EXPECT_OK(
      storage_->Lookup(write_ts, kTableId0, key, {kColumnID}, &values));
  EXPECT_THAT(values, testing::ElementsAre(String("value-1")));

  // After delete: not found.
  EXPECT_THAT(
      storage_->Lookup(after_delete_ts, kTableId0, key, {kColumnID}, &values),
      googlesql_base::testing::StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(PersistentStorageTest, PointDeleteDoesNotDeleteOtherRows) {
  absl::Time write_ts = absl::Now();
  absl::Time delete_ts = write_ts + absl::Seconds(1);
  absl::Time after_delete_ts = delete_ts + absl::Seconds(1);

  // Write three rows.
  Key key1({Int64(1)});
  Key key2({Int64(2)});
  Key key3({Int64(3)});
  GOOGLESQL_EXPECT_OK(storage_->Write(write_ts, kTableId0, key1, {kColumnID},
                                      {String("val-1")}));
  GOOGLESQL_EXPECT_OK(storage_->Write(write_ts, kTableId0, key2, {kColumnID},
                                      {String("val-2")}));
  GOOGLESQL_EXPECT_OK(storage_->Write(write_ts, kTableId0, key3, {kColumnID},
                                      {String("val-3")}));

  // Delete only row 1.
  GOOGLESQL_EXPECT_OK(
      storage_->Delete(delete_ts, kTableId0, KeyRange::Point(key1)));

  // Row 1 should be gone.
  std::vector<googlesql::Value> values;
  EXPECT_THAT(
      storage_->Lookup(after_delete_ts, kTableId0, key1, {kColumnID}, &values),
      googlesql_base::testing::StatusIs(absl::StatusCode::kNotFound));

  // Rows 2 and 3 must still exist.
  GOOGLESQL_EXPECT_OK(
      storage_->Lookup(after_delete_ts, kTableId0, key2, {kColumnID}, &values));
  EXPECT_THAT(values, testing::ElementsAre(String("val-2")));
  GOOGLESQL_EXPECT_OK(
      storage_->Lookup(after_delete_ts, kTableId0, key3, {kColumnID}, &values));
  EXPECT_THAT(values, testing::ElementsAre(String("val-3")));

  // Full scan should return exactly 2 rows.
  GOOGLESQL_EXPECT_OK(storage_->Read(after_delete_ts, kTableId0, kKeyRange0To5,
                                     {kColumnID}, &itr_));
  int row_count = 0;
  while (itr_->Next()) row_count++;
  EXPECT_EQ(row_count, 2);
}

TEST_F(PersistentStorageTest, SnapshotRead) {
  absl::Time write_ts = absl::Now();
  absl::Time snapshot_ts = write_ts + absl::Seconds(1);
  absl::Time second_write_ts = snapshot_ts + absl::Seconds(1);
  Key key({Int64(1)});

  GOOGLESQL_EXPECT_OK(storage_->Write(write_ts, kTableId0, key, {kColumnID},
                                      {String("value-old")}));
  GOOGLESQL_EXPECT_OK(storage_->Write(second_write_ts, kTableId0, key,
                                      {kColumnID}, {String("value-new")}));

  // Snapshot read at the point between writes should return old value.
  GOOGLESQL_EXPECT_OK(storage_->Read(snapshot_ts, kTableId0, kKeyRange0To5,
                                     {kColumnID}, &itr_));
  EXPECT_TRUE(itr_->Next());
  EXPECT_EQ(itr_->ColumnValue(0), String("value-old"));
}

TEST_F(PersistentStorageTest, LookupInvalidTableReturnsNotFound) {
  absl::Time t0 = absl::Now();

  std::vector<googlesql::Value> values;
  EXPECT_THAT(
      storage_->Lookup(t0, kTableId0, Key({Int64(1)}), {kColumnID}, &values),
      googlesql_base::testing::StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(PersistentStorageTest, ReadEmptyKeyRangeReturnsEmptyItr) {
  absl::Time t0 = absl::Now();

  GOOGLESQL_EXPECT_OK(storage_->Write(t0, kTableId0, Key({Int64(1)}),
                                      {kColumnID}, {String("value-1")}));
  GOOGLESQL_EXPECT_OK(
      storage_->Read(t0, kTableId0, KeyRange::Empty(), {kColumnID}, &itr_));
  EXPECT_FALSE(itr_->Next());
}

TEST_F(PersistentStorageTest, DroppedTablesAreRemovedAfterRetentionPeriod) {
  absl::Time t0 = absl::Now();

  GOOGLESQL_EXPECT_OK(storage_->Write(t0, kTableId0, Key({Int64(1)}),
                                      {kColumnID}, {String("value-1")}));
  GOOGLESQL_EXPECT_OK(storage_->Write(t0, kTableId1, Key({Int64(10)}),
                                      {kColumnID}, {String("value-10")}));

  storage_->MarkDroppedTable(t0, kTableId0);
  storage_->CleanUpDeletedTables(t0 + absl::Hours(1) + absl::Seconds(1));

  std::vector<googlesql::Value> values;
  EXPECT_THAT(
      storage_->Lookup(t0, kTableId0, Key({Int64(1)}), {kColumnID}, &values),
      googlesql_base::testing::StatusIs(absl::StatusCode::kNotFound));
  GOOGLESQL_EXPECT_OK(
      storage_->Lookup(t0, kTableId1, Key({Int64(10)}), {kColumnID}, &values));
}

// ---------------------------------------------------------------------------
// Multiple databases — simulates what database.cc does for each db.
// ---------------------------------------------------------------------------

TEST(PersistentStorageCreateTest, MultipleDbsUnderSameDataDir) {
  std::string base = MakeTempDir("multidb");
  std::string path1 = base + "/db-aaa/storage";
  std::string path2 = base + "/db-bbb/storage";
  const TableID table = "t:0";
  const ColumnID col = "c:0";
  absl::Time t0 = absl::Now();

  ASSERT_FALSE(std::filesystem::exists(base));

  auto s1 = PersistentStorage::Create(path1);
  ASSERT_TRUE(s1.ok()) << s1.status();
  auto s2 = PersistentStorage::Create(path2);
  ASSERT_TRUE(s2.ok()) << s2.status();

  GOOGLESQL_ASSERT_OK(
      (*s1)->Write(t0, table, Key({Int64(1)}), {col}, {String("from-db1")}));
  GOOGLESQL_ASSERT_OK(
      (*s2)->Write(t0, table, Key({Int64(1)}), {col}, {String("from-db2")}));

  std::vector<googlesql::Value> vals;
  GOOGLESQL_ASSERT_OK((*s1)->Lookup(t0, table, Key({Int64(1)}), {col}, &vals));
  EXPECT_THAT(vals, testing::ElementsAre(String("from-db1")));
  GOOGLESQL_ASSERT_OK((*s2)->Lookup(t0, table, Key({Int64(1)}), {col}, &vals));
  EXPECT_THAT(vals, testing::ElementsAre(String("from-db2")));

  s1->reset();
  s2->reset();
  std::filesystem::remove_all(base);
}

// ---------------------------------------------------------------------------
// WriteQueue tests (tasks 4.1–4.3)
// ---------------------------------------------------------------------------

TEST_F(PersistentStorageTest, WriteQueue_SequentialSubmit) {
  absl::Time t0 = absl::Now();

  // Submit 3 batches sequentially.
  GOOGLESQL_ASSERT_OK(storage_->Write(t0, kTableId0, Key({Int64(1)}),
                                      {kColumnID}, {String("batch-1")}));
  GOOGLESQL_ASSERT_OK(storage_->Write(t0, kTableId0, Key({Int64(2)}),
                                      {kColumnID}, {String("batch-2")}));
  GOOGLESQL_ASSERT_OK(storage_->Write(t0, kTableId0, Key({Int64(3)}),
                                      {kColumnID}, {String("batch-3")}));

  // Verify all data is readable.
  GOOGLESQL_ASSERT_OK(
      storage_->Read(t0, kTableId0, kKeyRange0To5, {kColumnID}, &itr_));
  int count = 0;
  while (itr_->Next()) count++;
  EXPECT_EQ(count, 3);
}

TEST_F(PersistentStorageTest, WriteQueue_ConcurrentSubmit) {
  absl::Time t0 = absl::Now();
  std::vector<std::thread> threads;
  std::atomic<int> errors{0};

  for (int i = 0; i < 4; ++i) {
    threads.emplace_back([this, t0, i, &errors]() {
      auto status = storage_->Write(t0, kTableId0, Key({Int64(i)}), {kColumnID},
                                    {String(absl::StrCat("val-", i))});
      if (!status.ok()) {
        errors++;
      }
    });
  }

  for (auto& t : threads) t.join();

  EXPECT_EQ(errors.load(), 0);

  // Verify all 4 rows are readable with no interleaving.
  GOOGLESQL_ASSERT_OK(
      storage_->Read(t0, kTableId0, kKeyRange0To5, {kColumnID}, &itr_));
  int count = 0;
  while (itr_->Next()) {
    count++;
    // Each row should have exactly 1 column with the expected value.
    EXPECT_EQ(itr_->NumColumns(), 1);
    EXPECT_TRUE(itr_->ColumnValue(0).is_valid());
  }
  EXPECT_EQ(count, 4);
}

TEST_F(PersistentStorageTest, WriteQueue_EachWriterGetsItsOwnResult) {
  // Fail every batch that writes kFailingTable, and slow the others down so
  // several batches wait in the queue at once.
  const TableID kFailingTable = "failing_table:0";
  storage_->SetWriteHookForTesting(
      [&](const std::vector<std::string>& keys) -> absl::Status {
        for (const std::string& key : keys) {
          if (absl::StrContains(key, kFailingTable)) {
            return absl::UnavailableError("injected write failure");
          }
        }
        absl::SleepFor(absl::Microseconds(200));
        return absl::OkStatus();
      });

  const absl::Time t0 = absl::Now();
  constexpr int kThreads = 8;
  constexpr int kWritesPerThread = 40;
  std::atomic<int> failures_reported_to_wrong_writer{0};
  std::atomic<int> failures_not_reported{0};
  std::atomic<int> writes_not_visible_on_return{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t]() {
      for (int i = 0; i < kWritesPerThread; ++i) {
        const int64_t key = t * 1000 + i;
        const bool should_fail = i % 5 == 0;
        const TableID& table = should_fail ? kFailingTable : kTableId0;
        absl::Status status = storage_->Write(t0, table, Key({Int64(key)}),
                                              {kColumnID}, {Int64(key)});
        if (should_fail) {
          if (status.ok()) ++failures_not_reported;
          continue;
        }
        if (!status.ok()) {
          ++failures_reported_to_wrong_writer;
          continue;
        }
        // The batch must be written by the time Write returns.
        std::vector<googlesql::Value> values;
        if (!storage_->Lookup(t0, kTableId0, Key({Int64(key)}), {kColumnID},
                              &values)
                 .ok() ||
            values.size() != 1 || values[0] != Int64(key)) {
          ++writes_not_visible_on_return;
        }
      }
    });
  }
  for (auto& thread : threads) thread.join();

  EXPECT_EQ(failures_reported_to_wrong_writer.load(), 0);
  EXPECT_EQ(failures_not_reported.load(), 0);
  EXPECT_EQ(writes_not_visible_on_return.load(), 0);
}

TEST_F(PersistentStorageTest, ApplyRowOps_WritesAndDeletesTogether) {
  const absl::Time t0 = absl::Now();
  GOOGLESQL_ASSERT_OK(storage_->Write(t0, kTableId0, Key({Int64(1)}),
                                      {kColumnID}, {String("old")}));

  const absl::Time t1 = t0 + absl::Seconds(1);
  GOOGLESQL_ASSERT_OK(storage_->ApplyRowOps(
      t1, {StorageRowOp{.table_id = kTableId0, .key = Key({Int64(1)}),
                        .is_delete = true},
           StorageRowOp{.table_id = kTableId0,
                        .key = Key({Int64(2)}),
                        .column_ids = {kColumnID},
                        .values = {String("two")}},
           StorageRowOp{.table_id = kTableId1,
                        .key = Key({Int64(3)}),
                        .column_ids = {kColumnID},
                        .values = {String("three")}}}));

  std::vector<googlesql::Value> values;
  EXPECT_THAT(storage_->Lookup(t1, kTableId0, Key({Int64(1)}), {kColumnID},
                               &values),
              googlesql_base::testing::StatusIs(absl::StatusCode::kNotFound));
  GOOGLESQL_ASSERT_OK(
      storage_->Lookup(t1, kTableId0, Key({Int64(2)}), {kColumnID}, &values));
  EXPECT_THAT(values, testing::ElementsAre(String("two")));
  GOOGLESQL_ASSERT_OK(
      storage_->Lookup(t1, kTableId1, Key({Int64(3)}), {kColumnID}, &values));
  EXPECT_THAT(values, testing::ElementsAre(String("three")));
  // Earlier versions are still readable.
  GOOGLESQL_ASSERT_OK(
      storage_->Lookup(t0, kTableId0, Key({Int64(1)}), {kColumnID}, &values));
  EXPECT_THAT(values, testing::ElementsAre(String("old")));
}

TEST_F(PersistentStorageTest, ApplyRowOps_FailedWriteLeavesNothing) {
  storage_->SetWriteHookForTesting(
      [&](const std::vector<std::string>& keys) -> absl::Status {
        for (const std::string& key : keys) {
          if (absl::StrContains(key, kTableId1)) {
            return absl::UnavailableError("injected write failure");
          }
        }
        return absl::OkStatus();
      });
  const absl::Time t0 = absl::Now();
  EXPECT_FALSE(storage_
                   ->ApplyRowOps(t0, {StorageRowOp{.table_id = kTableId0,
                                                   .key = Key({Int64(1)}),
                                                   .column_ids = {kColumnID},
                                                   .values = {String("a")}},
                                      StorageRowOp{.table_id = kTableId1,
                                                   .key = Key({Int64(2)}),
                                                   .column_ids = {kColumnID},
                                                   .values = {String("b")}}})
                   .ok());
  std::vector<googlesql::Value> values;
  EXPECT_THAT(storage_->Lookup(t0, kTableId0, Key({Int64(1)}), {kColumnID},
                               &values),
              googlesql_base::testing::StatusIs(absl::StatusCode::kNotFound));
}

// INT32 stands in for a type no encoding exists for, as PROTO and ENUM
// columns have: the write is refused, and storage keeps working.
TEST_F(PersistentStorageTest, Write_ValueWithoutAnEncodingIsAnError) {
  const absl::Time t0 = absl::Now();
  EXPECT_THAT(storage_->Write(t0, kTableId0, Key({Int64(1)}), {kColumnID},
                              {googlesql::values::Int32(7)}),
              googlesql_base::testing::StatusIs(
                  absl::StatusCode::kUnimplemented));

  std::vector<googlesql::Value> values;
  EXPECT_THAT(storage_->Lookup(t0, kTableId0, Key({Int64(1)}), {kColumnID},
                               &values),
              googlesql_base::testing::StatusIs(absl::StatusCode::kNotFound));
  GOOGLESQL_ASSERT_OK(storage_->Write(t0, kTableId0, Key({Int64(2)}),
                                      {kColumnID}, {String("still works")}));
  GOOGLESQL_ASSERT_OK(
      storage_->Lookup(t0, kTableId0, Key({Int64(2)}), {kColumnID}, &values));
  EXPECT_THAT(values, testing::ElementsAre(String("still works")));
}

TEST_F(PersistentStorageTest,
       ApplyRowOps_ValueWithoutAnEncodingLeavesNothing) {
  const absl::Time t0 = absl::Now();
  GOOGLESQL_ASSERT_OK(storage_->Write(t0, kTableId0, Key({Int64(3)}),
                                      {kColumnID}, {String("kept")}));

  const absl::Time t1 = t0 + absl::Seconds(1);
  EXPECT_THAT(
      storage_->ApplyRowOps(
          t1, {StorageRowOp{.table_id = kTableId0,
                            .key = Key({Int64(1)}),
                            .column_ids = {kColumnID},
                            .values = {String("a")}},
               StorageRowOp{.table_id = kTableId0, .key = Key({Int64(3)}),
                            .is_delete = true},
               StorageRowOp{.table_id = kTableId1,
                            .key = Key({Int64(2)}),
                            .column_ids = {kColumnID},
                            .values = {googlesql::values::Int32(7)}}}),
      googlesql_base::testing::StatusIs(absl::StatusCode::kUnimplemented));

  // Neither the write nor the delete that came before the refused value
  // reached disk.
  std::vector<googlesql::Value> values;
  EXPECT_THAT(storage_->Lookup(t1, kTableId0, Key({Int64(1)}), {kColumnID},
                               &values),
              googlesql_base::testing::StatusIs(absl::StatusCode::kNotFound));
  GOOGLESQL_ASSERT_OK(
      storage_->Lookup(t1, kTableId0, Key({Int64(3)}), {kColumnID}, &values));
  EXPECT_THAT(values, testing::ElementsAre(String("kept")));
}

TEST_F(PersistentStorageTest, ApplyRowOps_RepeatedRowIsRejected) {
  // A later op on the same row could not see the earlier one inside a single
  // batch, so the group is refused outright instead of applied non-atomically.
  const absl::Time t0 = absl::Now();
  EXPECT_THAT(storage_->ApplyRowOps(
                  t0, {StorageRowOp{.table_id = kTableId0,
                                    .key = Key({Int64(1)}),
                                    .column_ids = {kColumnID},
                                    .values = {String("gone")}},
                       StorageRowOp{.table_id = kTableId0,
                                    .key = Key({Int64(1)}),
                                    .is_delete = true}}),
              googlesql_base::testing::StatusIs(absl::StatusCode::kInternal));
  std::vector<googlesql::Value> values;
  EXPECT_THAT(storage_->Lookup(t0, kTableId0, Key({Int64(1)}), {kColumnID},
                               &values),
              googlesql_base::testing::StatusIs(absl::StatusCode::kNotFound));
  // The same row in two tables is distinct and still applies as a unit.
  GOOGLESQL_ASSERT_OK(storage_->ApplyRowOps(
      t0, {StorageRowOp{.table_id = kTableId0,
                        .key = Key({Int64(1)}),
                        .column_ids = {kColumnID},
                        .values = {String("zero")}},
           StorageRowOp{.table_id = kTableId1,
                        .key = Key({Int64(1)}),
                        .column_ids = {kColumnID},
                        .values = {String("one")}}}));
  GOOGLESQL_ASSERT_OK(
      storage_->Lookup(t0, kTableId1, Key({Int64(1)}), {kColumnID}, &values));
  EXPECT_THAT(values, testing::ElementsAre(String("one")));
}

TEST_F(PersistentStorageTest, WriteQueue_Shutdown) {
  absl::Time t0 = absl::Now();

  // Submit a batch.
  GOOGLESQL_ASSERT_OK(storage_->Write(t0, kTableId0, Key({Int64(1)}),
                                      {kColumnID}, {String("shutdown-test")}));

  // Shutdown by destroying storage (TearDown will handle cleanup).
  // The destructor calls write_queue_.Shutdown() which processes remaining
  // batches and joins the worker thread.
  storage_.reset();

  // Reopen and verify data persisted (batch was committed before shutdown).
  auto storage_or = PersistentStorage::Create(data_dir_);
  ASSERT_TRUE(storage_or.ok()) << storage_or.status();
  storage_ = std::move(*storage_or);  // Let TearDown clean up.

  std::vector<googlesql::Value> values;
  GOOGLESQL_ASSERT_OK(
      storage_->Lookup(t0, kTableId0, Key({Int64(1)}), {kColumnID}, &values));
  EXPECT_THAT(values, testing::ElementsAre(String("shutdown-test")));
}

// ---------------------------------------------------------------------------
// Snapshot read tests (tasks 4.4–4.6)
// ---------------------------------------------------------------------------

TEST_F(PersistentStorageTest, Snapshot_ReadDuringWrite) {
  absl::Time t0 = absl::Now();
  std::atomic<int> read_count{0};

  // Write concurrently with a read.
  std::thread writer([this, t0]() {
    GOOGLESQL_ASSERT_OK(storage_->Write(t0, kTableId0, Key({Int64(1)}),
                                        {kColumnID},
                                        {String("snapshot-test")}));
  });

  std::thread reader([this, t0, &read_count]() {
    auto local_itr = std::unique_ptr<StorageIterator>();
    GOOGLESQL_ASSERT_OK(
        storage_->Read(t0, kTableId0, kKeyRange0To5, {kColumnID}, &local_itr));
    while (local_itr->Next()) read_count++;
  });

  writer.join();
  reader.join();

  // read_count should be either 0 or 1 — either sees nothing or sees the
  // full committed row, never a partial row.
  EXPECT_THAT(read_count.load(), testing::AnyOf(0, 1));
}

TEST_F(PersistentStorageTest, Snapshot_MultipleConcurrentReads) {
  absl::Time t0 = absl::Now();

  // Pre-populate one row so reads have something to return.
  GOOGLESQL_ASSERT_OK(storage_->Write(t0, kTableId0, Key({Int64(1)}),
                                      {kColumnID}, {String("existing")}));

  const int kNumReaders = 10;
  std::atomic<int> reads_ok{0};
  std::atomic<int> writes_ok{0};
  std::atomic<int> total_rows{0};

  // One writer thread writes repeatedly.
  std::thread writer([this, t0, &writes_ok]() {
    for (int i = 0; i < 5; ++i) {
      auto s = storage_->Write(t0, kTableId0, Key({Int64(2)}), {kColumnID},
                               {String(absl::StrCat("w", i))});
      if (s.ok()) writes_ok++;
    }
  });

  // Multiple reader threads read concurrently.
  std::vector<std::thread> readers;
  for (int i = 0; i < kNumReaders; ++i) {
    readers.emplace_back([this, t0, &reads_ok, &total_rows]() {
      auto local_itr = std::unique_ptr<StorageIterator>();
      auto s =
          storage_->Read(t0, kTableId0, kKeyRange0To5, {kColumnID}, &local_itr);
      if (s.ok()) {
        reads_ok++;
        int rows = 0;
        while (local_itr->Next()) rows++;
        total_rows += rows;
      }
    });
  }

  writer.join();
  for (auto& t : readers) t.join();

  EXPECT_EQ(writes_ok.load(), 5);
  EXPECT_EQ(reads_ok.load(), kNumReaders);
  // All reads should return consistent results — no crashes.
  EXPECT_GE(total_rows.load(),
            kNumReaders);  // At least 10 rows (1 existing × 10 reads).
}

TEST(PersistentStorageCreateTest, Snapshot_IteratorReleasesSnapshot) {
  std::string path = MakeTempDir("snapshot_release");
  const TableID table_id = "t:0";
  const ColumnID col_id = "c:0";
  absl::Time t0 = absl::Now();

  // Create storage, write data, read to create iterator with snapshot.
  {
    auto storage_or = PersistentStorage::Create(path);
    ASSERT_TRUE(storage_or.ok()) << storage_or.status();

    GOOGLESQL_ASSERT_OK(
        (*storage_or)
            ->Write(t0, table_id, Key({Int64(1)}), {col_id}, {String("val")}));

    {
      auto local_itr = std::unique_ptr<StorageIterator>();
      GOOGLESQL_ASSERT_OK(
          (*storage_or)
              ->Read(t0, table_id,
                     KeyRange::ClosedOpen(Key({Int64(0)}), Key({Int64(5)})),
                     {col_id}, &local_itr));
      // Iterator holds snapshot. Verify we can iterate.
      EXPECT_TRUE(local_itr->Next());
      EXPECT_EQ(local_itr->ColumnValue(0), String("val"));
    }
    // local_itr destroyed here — SnapshotOwningIterator releases the snapshot.
    // storage destroyed here — LevelDB handle closed without assertion failure.
  }

  // Reopen — LevelDB should open cleanly (no stale snapshot preventing
  // compaction/recovery).
  auto storage_or2 = PersistentStorage::Create(path);
  EXPECT_TRUE(storage_or2.ok()) << storage_or2.status();

  std::filesystem::remove_all(path);
}

}  // namespace
}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
