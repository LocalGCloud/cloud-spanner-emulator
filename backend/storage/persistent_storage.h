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

#ifndef THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_PERSISTENT_STORAGE_H_
#define THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_PERSISTENT_STORAGE_H_

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "backend/common/ids.h"
#include "backend/datamodel/key.h"
#include "backend/datamodel/key_range.h"
#include "backend/storage/iterator.h"
#include "backend/storage/storage.h"
#include "googlesql/public/value.h"
#include "leveldb/db.h"
#include "leveldb/write_batch.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {

// PersistentStorage implements a LevelDB-backed multi-version data store.
//
// LevelDB key format (length-prefixed, no separators):
//   {table_id_len:4BE}{table_id}{encoded_key_len:4BE}{encoded_key}
//   {column_id_len:4BE}{column_id}{timestamp:8}
//
// Each component except the fixed-size timestamp is preceded by a 4-byte
// big-endian length prefix, eliminating ambiguity from embedded \x00 bytes.
//
// The encoded_key is produced by key_codec.h and preserves the sort order
// defined by Key::Compare().
//
// Values are serialized using value_codec.h.
//
// NOTE: Timestamps are encoded at microsecond precision (via
// absl::ToUnixMicros). This matches Cloud Spanner's commit timestamp
// resolution but differs from InMemoryStorage which preserves full
// nanosecond precision. Two writes within the same microsecond will
// overwrite each other.
//
// This class is thread-safe.
class PersistentStorage : public Storage {
 public:
  // Creates a new PersistentStorage backed by a LevelDB database at the
  // given directory path.
  // `env`, when set, replaces LevelDB's default environment (tests inject
  // faults through it); it must outlive the storage.
  static absl::StatusOr<std::unique_ptr<PersistentStorage>> Create(
      const std::string& data_dir, leveldb::Env* env = nullptr);

  ~PersistentStorage() override;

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

  // Writes all the ops with one LevelDB write, so a crash leaves all or none
  // of them on disk. Falls back to applying them one by one if a row appears
  // twice.
  absl::Status ApplyRowOps(absl::Time timestamp,
                           const std::vector<StorageRowOp>& ops) override;

  // Creates an immutable, point-in-time LevelDB copy at output_dir. The
  // destination must not exist. The copy keeps only the versions committed at
  // or before version_time, so it reads like this storage at version_time.
  // Returns the key and value bytes of the copied versions committed after
  // changed_since.
  // When `snapshot` is set, the copy reads that snapshot (taken earlier with
  // TakeSnapshot()) instead of the current state.
  absl::StatusOr<int64_t> CreateCheckpoint(
      const std::string& output_dir,
      absl::Time version_time = absl::InfiniteFuture(),
      absl::Time changed_since = absl::InfiniteFuture(),
      const std::shared_ptr<const leveldb::Snapshot>& snapshot = nullptr) const;

  // A point-in-time view of the storage, released when the last copy of the
  // returned pointer is destroyed. Taking one is cheap, so a caller can take it
  // under a lock and copy it with CreateCheckpoint after releasing the lock.
  std::shared_ptr<const leveldb::Snapshot> TakeSnapshot() const;

  void SetVersionRetentionPeriod(
      absl::Duration version_retention_period) override;

  void CleanUpDeletedTables(absl::Time timestamp) override
      ABSL_LOCKS_EXCLUDED(mu_);

  void CleanUpDeletedColumns(absl::Time timestamp) override
      ABSL_LOCKS_EXCLUDED(mu_);

  void MarkDroppedTable(absl::Time timestamp, TableID dropped_table_id) override
      ABSL_LOCKS_EXCLUDED(mu_);

  void MarkDroppedColumn(absl::Time timestamp, TableID dropped_table_id,
                         ColumnID dropped_column_id) override
      ABSL_LOCKS_EXCLUDED(mu_);

  void SetNamedTypeLookup(NamedTypeLookup lookup) override
      ABSL_LOCKS_EXCLUDED(named_type_lookup_mu_);

  // Installs a callback that the write worker calls with the LevelDB keys of
  // each batch before writing it. A non-OK status is returned for that batch
  // instead of writing it. Intended only for tests.
  void SetWriteHookForTesting(
      std::function<absl::Status(const std::vector<std::string>& keys)> hook);

 private:
  // WriteQueue serializes all LevelDB writes through a single worker thread.
  // This eliminates interleaving of concurrent WriteBatch submissions.
  // Batches are written in submission order.
  class WriteQueue {
   public:
    explicit WriteQueue(leveldb::DB* db);
    ~WriteQueue();

    // Submits a batch to the worker thread and blocks until that batch has
    // been written. Returns the LevelDB Status of writing that batch.
    leveldb::Status Submit(leveldb::WriteBatch batch);

    // Stops accepting submissions, processes remaining batches, joins worker.
    void Shutdown();

    void SetWriteHook(
        std::function<absl::Status(const std::vector<std::string>&)> hook);

   private:
    // A submitted batch and its result. It lives on the submitting thread's
    // stack until the worker marks it done, so each caller gets the result
    // of its own batch.
    struct PendingWrite {
      leveldb::WriteBatch batch;
      leveldb::Status status;
      bool done = false;
    };

    void WorkerLoop();

    std::thread worker_;
    std::mutex mu_;
    // Wakes the worker when a batch is queued or on shutdown.
    std::condition_variable work_cv_;
    // Wakes submitters when a batch is done.
    std::condition_variable done_cv_;
    std::queue<PendingWrite*> queue_;
    leveldb::DB* db_;
    bool shutdown_ = false;
    std::function<absl::Status(const std::vector<std::string>&)> write_hook_;
  };

  explicit PersistentStorage(std::unique_ptr<leveldb::DB> db);

  // Builds a LevelDB key from the components.
  static std::string MakeLevelDBKey(const TableID& table_id,
                                    const std::string& encoded_key,
                                    const ColumnID& column_id,
                                    absl::Time timestamp);

  // Builds a LevelDB key prefix for scanning all columns of a row.
  static std::string MakeRowPrefix(const TableID& table_id,
                                   const std::string& encoded_key);

  // Builds a LevelDB key prefix for scanning a table.
  static std::string MakeTablePrefix(const TableID& table_id);

  // Encodes a timestamp as 8 big-endian bytes.
  static std::string EncodeTimestamp(absl::Time timestamp);

  // Returns true if the row identified by the given encoded key exists at the
  // specified timestamp by checking the _exists column.
  // A LevelDB read error is an Internal error, never "absent".
  absl::StatusOr<bool> Exists(const TableID& table_id,
                              const std::string& encoded_key,
                              absl::Time timestamp) const;

  // Finds the value for a specific cell at or before the given timestamp.
  // Uses LevelDB iterator seek to find the most recent version.
  // Returns the invalid Value when the cell has no version at or before the
  // timestamp, and an Internal error when LevelDB fails to read.
  absl::StatusOr<googlesql::Value> GetCellValueAtTimestamp(
      const TableID& table_id, const std::string& encoded_key,
      const ColumnID& column_id, absl::Time timestamp) const;

  // Collects all distinct encoded keys in a table within a key range.
  absl::StatusOr<std::vector<std::string>> CollectKeysInRange(
      const TableID& table_id, const std::string& start_encoded,
      const std::string& limit_encoded) const;

  // Appends a row write to batch, and the prefixes of the cells it touches
  // to gc_cell_prefixes. Reads LevelDB, so it doesn't see earlier puts in
  // the same batch. Returns an error, and the batch must then be dropped,
  // when a value has a type the value codec cannot store.
  absl::Status AppendWrite(absl::Time timestamp, const TableID& table_id,
                           const Key& key,
                           const std::vector<ColumnID>& column_ids,
                           const std::vector<googlesql::Value>& values,
                           leveldb::WriteBatch* batch,
                           std::vector<std::string>* gc_cell_prefixes) const;

  // Appends a range delete to batch, like AppendWrite.
  absl::Status AppendDelete(absl::Time timestamp, const TableID& table_id,
                            const KeyRange& key_range,
                            leveldb::WriteBatch* batch,
                            std::vector<std::string>* gc_cell_prefixes) const;

  // Removes expired versions of the given cells, best effort.
  void PruneExpiredVersions(absl::Time timestamp,
                            const std::vector<std::string>& cell_prefixes);

  // Removes old versions of a cell that are past the retention period.
  // Mirrors InMemoryStorage::RemoveExpiredVersions behavior: keeps the most
  // recent version within the retention window, deletes everything older.
  // Returns how many deletes were added to the batch.
  int RemoveExpiredVersions(const std::string& cell_prefix,
                            absl::Time timestamp, leveldb::WriteBatch* batch);

  mutable absl::Mutex mu_;
  std::unique_ptr<leveldb::DB> db_;
  WriteQueue write_queue_;

  // Tracks when tables were dropped.
  std::map<absl::Time, TableID> dropped_tables_ ABSL_GUARDED_BY(mu_);

  // Tracks when columns were dropped.
  std::map<absl::Time, std::pair<TableID, ColumnID>> dropped_columns_
      ABSL_GUARDED_BY(mu_);

  mutable absl::Mutex version_retention_period_mu_ ABSL_ACQUIRED_AFTER(mu_);
  absl::Duration version_retention_period_
      ABSL_GUARDED_BY(version_retention_period_mu_) = absl::Hours(1);

  mutable absl::Mutex named_type_lookup_mu_;
  NamedTypeLookup named_type_lookup_ ABSL_GUARDED_BY(named_type_lookup_mu_);

  googlesql::Value DecodeStoredValue(const std::string& encoded) const
      ABSL_LOCKS_EXCLUDED(named_type_lookup_mu_);
};

}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google

#endif  // THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_PERSISTENT_STORAGE_H_
