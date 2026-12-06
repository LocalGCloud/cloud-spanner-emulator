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

#ifndef THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_ICEBERG_ICEBERG_STORAGE_H_
#define THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_ICEBERG_ICEBERG_STORAGE_H_

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "backend/common/ids.h"
#include "backend/datamodel/key.h"
#include "backend/datamodel/key_range.h"
#include "backend/schema/catalog/schema.h"
#include "backend/storage/iceberg/wal.h"
#include "backend/storage/in_memory_storage.h"
#include "backend/storage/iterator.h"
#include "backend/storage/storage.h"
#include "backend/storage/value_codec.h"
#include "googlesql/public/value.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {
namespace iceberg {

// Optional external base/overlay configuration stored in `<storage_dir>/source.json`.
// Keeps cloud-spanner-emulator completely LDC-agnostic: localcloud-go (or any
// operator) stages local Iceberg/Parquet files in `base_iceberg_dir` and sets
// `read_only` / `mode` here.
struct StorageSourceConfig {
  std::string mode = "local";  // "local" or "overlay"
  bool read_only = false;
  std::string base_iceberg_dir;  // Optional path to read-only Iceberg/Parquet base
};

// Lightweight point-in-time snapshot token for non-blocking backup checkpoints.
struct IcebergSnapshot {
  uint64_t wal_batch_count = 0;
  absl::Time capture_time = absl::InfiniteFuture();
};

// IcebergStorage implements the Spanner emulator `Storage` interface using:
//   - InMemoryStorage for fast OLTP MVCC reads, secondary indexes, and queries
//   - Per-database append-only CRC32C-framed WAL (`wal/`) for microsecond commits
//   - Schema-aware Apache Iceberg v3 + Parquet materialization (`iceberg/<table>/`)
//     with native `timestamptz_ns`, row lineage, and column defaults
//   - Optional read-only / base-overlay seeding (`source.json` / `base-iceberg/`)
//
// Thread-safe.
class IcebergStorage : public Storage {
 public:
  using SchemaProvider = std::function<const Schema*()>;

  // Opens or creates an IcebergStorage at `storage_dir`.
  // Validates `format.json`, `source.json`, and existing WAL checksums
  // immediately so corrupted directories fail fast at startup.
  static absl::StatusOr<std::unique_ptr<IcebergStorage>> Create(
      const std::string& storage_dir, bool fsync_wal = false);

  ~IcebergStorage() override;

  // Directory format detection & validation helpers.
  static bool IsIcebergDirectory(const std::filesystem::path& storage_dir);
  static bool IsLevelDbDirectory(const std::filesystem::path& storage_dir);
  static absl::Status ValidateDirectory(
      const std::filesystem::path& storage_dir);

  // Installs a schema provider so checkpoints can export SQL table/column
  // names and types to standard Iceberg v3 + Parquet, and so base-iceberg
  // seed data can be mapped into Spanner tables and secondary indexes.
  void SetSchemaProvider(SchemaProvider provider);

  // Storage interface overrides:
  absl::Status Lookup(absl::Time timestamp, const TableID& table_id,
                      const Key& key, const std::vector<ColumnID>& column_ids,
                      std::vector<googlesql::Value>* values) const override;

  absl::Status Read(absl::Time timestamp, const TableID& table_id,
                    const KeyRange& key_range,
                    const std::vector<ColumnID>& column_ids,
                    std::unique_ptr<StorageIterator>* itr) const override;

  absl::Status Write(absl::Time timestamp, const TableID& table_id,
                     const Key& key, const std::vector<ColumnID>& column_ids,
                     const std::vector<googlesql::Value>& values) override;

  absl::Status Delete(absl::Time timestamp, const TableID& table_id,
                      const KeyRange& key_range) override;

  absl::Status ApplyRowOps(absl::Time timestamp,
                           const std::vector<StorageRowOp>& ops) override;

  void SetVersionRetentionPeriod(
      absl::Duration version_retention_period) override;

  void CleanUpDeletedTables(absl::Time timestamp) override;
  void CleanUpDeletedColumns(absl::Time timestamp) override;

  void MarkDroppedTable(absl::Time timestamp,
                        TableID dropped_table_id) override;
  void MarkDroppedColumn(absl::Time timestamp, TableID dropped_table_id,
                         ColumnID dropped_column_id) override;

  void SetNamedTypeLookup(NamedTypeLookup lookup) override;

  // Materializes all current user tables from `schema` to Apache Iceberg v3 +
  // Parquet under `<storage_dir>/iceberg/<table_name>/`.
  absl::Status CheckpointToIceberg(const Schema* schema,
                                   absl::Time read_time = absl::InfiniteFuture());

  // Convenience overload using the installed SchemaProvider.
  absl::Status CheckpointNow();

  // Takes a cheap point-in-time snapshot token for CreateBackupCheckpoint.
  IcebergSnapshot TakeSnapshot() const;

  // Creates an immutable, point-in-time backup copy at `output_dir` keeping
  // only WAL commits at or before `version_time` (and up to `snapshot` if set).
  // Also writes Iceberg v3 + Parquet snapshots for all user tables in `schema`
  // at `version_time`. Returns bytes of commits strictly after `changed_since`.
  absl::StatusOr<int64_t> CreateCheckpoint(
      const std::string& output_dir,
      absl::Time version_time = absl::InfiniteFuture(),
      absl::Time changed_since = absl::InfiniteFuture(),
      const std::optional<IcebergSnapshot>& snapshot = std::nullopt,
      const Schema* schema = nullptr) const;

  bool is_read_only() const { return source_config_.read_only; }
  const StorageSourceConfig& source_config() const { return source_config_; }
  const std::filesystem::path& storage_dir() const { return storage_dir_; }

 private:
  IcebergStorage(std::filesystem::path storage_dir, WalLog wal,
                 StorageSourceConfig source_config);

  // Ensures base-iceberg seed data + WAL batches have been replayed into `mem_`.
  absl::Status EnsureLoaded() const ABSL_LOCKS_EXCLUDED(mu_);
  absl::Status EnsureLoadedLocked() const ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  // Loads Parquet files from `base_iceberg_dir` into `mem_` using `schema`.
  absl::Status LoadBaseIcebergLocked(const Schema* schema) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  // Replays a single WAL batch into `mem_`.
  absl::Status ReplayBatchLocked(const EncodedWalBatch& batch,
                                 const NamedTypeLookup& lookup) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  // Writes Iceberg v3 snapshots for all user tables in `schema` to `target_dir`.
  absl::Status MaterializeIcebergTablesLocked(
      const std::filesystem::path& target_iceberg_dir, const Schema* schema,
      absl::Time read_time) const ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  std::filesystem::path storage_dir_;
  StorageSourceConfig source_config_;

  mutable absl::Mutex mu_;
  mutable InMemoryStorage mem_;
  WalLog wal_ ABSL_GUARDED_BY(mu_);
  mutable bool loaded_ ABSL_GUARDED_BY(mu_) = false;
  mutable std::vector<TableID> loaded_base_tables_ ABSL_GUARDED_BY(mu_);
  bool dirty_since_checkpoint_ ABSL_GUARDED_BY(mu_) = false;
  uint64_t commits_since_checkpoint_ ABSL_GUARDED_BY(mu_) = 0;

  NamedTypeLookup named_type_lookup_ ABSL_GUARDED_BY(mu_);
  SchemaProvider schema_provider_ ABSL_GUARDED_BY(mu_);
};

}  // namespace iceberg
}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google

#endif  // THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_ICEBERG_ICEBERG_STORAGE_H_
