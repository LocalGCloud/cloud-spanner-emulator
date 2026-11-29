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
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>  // C++17
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/time/time.h"
#include "backend/storage/in_memory_iterator.h"
#include "backend/storage/key_codec.h"
#include "backend/storage/value_codec.h"
#include "common/errors.h"
#include "googlesql/base/status_macros.h"
#include "googlesql/public/value.h"
#include "leveldb/db.h"
#include "leveldb/iterator.h"
#include "leveldb/options.h"
#include "leveldb/status.h"
#include "leveldb/write_batch.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {

namespace {

static constexpr char kExistsColumn[] = "_exists";

absl::Status LevelDBStatusToAbsl(const leveldb::Status& status) {
  if (status.ok()) return absl::OkStatus();
  if (status.IsNotFound()) return absl::NotFoundError(status.ToString());
  if (status.IsCorruption()) return absl::DataLossError(status.ToString());
  if (status.IsIOError()) return absl::UnavailableError(status.ToString());
  if (status.IsNotSupportedError())
    return absl::UnimplementedError(status.ToString());
  if (status.IsInvalidArgument())
    return absl::InvalidArgumentError(status.ToString());
  return absl::InternalError(status.ToString());
}

// Encodes one of storage's own cells: a BOOL, a BYTES or the invalid value,
// which the value codec always stores.
std::string EncodeStorageValue(const googlesql::Value& value) {
  return EncodeValue(value).value();
}

// Appends `value` as 4 big-endian bytes.
void AppendBigEndian32(std::string* out, uint32_t value) {
  char buf[4];
  buf[0] = static_cast<char>((value >> 24) & 0xFF);
  buf[1] = static_cast<char>((value >> 16) & 0xFF);
  buf[2] = static_cast<char>((value >> 8) & 0xFF);
  buf[3] = static_cast<char>(value & 0xFF);
  out->append(buf, 4);
}

// Appends a 4-byte big-endian length prefix followed by the data.
void AppendLengthPrefixed(std::string* out, const std::string& data) {
  AppendBigEndian32(out, static_cast<uint32_t>(data.size()));
  out->append(data);
}

// Reads a 4-byte big-endian length at the given offset and returns the
// length. Returns false if there isn't enough data.
bool ReadLengthPrefix(const char* data, size_t data_size, size_t offset,
                      uint32_t* len) {
  if (offset + 4 > data_size) return false;
  const auto* p = reinterpret_cast<const unsigned char*>(data + offset);
  *len = (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
  return true;
}

// Encodes the start key of a ClosedOpen range. A prefix-limit start key (the
// exclusive start of an OpenOpen/OpenClosed range) sorts after every key it
// prefixes, so it uses the prefix-limit encoding.
std::string EncodeRangeStart(const Key& key) {
  return key.is_prefix_limit() ? EncodeKeyForPrefixLimit(key)
                               : EncodeKey(key);
}

// Encodes the limit key of a ClosedOpen range. A prefix-limit limit key (from
// KeyRange::Point/Prefix or an inclusive ClosedClosed/OpenClosed limit) sorts
// after every key it prefixes. A key without columns (Key::Infinity, or the
// prefix limit of Key::Empty) encodes as the empty string: no upper bound.
std::string EncodeRangeLimit(const Key& key) {
  return key.is_prefix_limit() && key.NumColumns() > 0
             ? EncodeKeyForPrefixLimit(key)
             : EncodeKey(key);
}

// Visits, through `it`, the LevelDB entries of the table whose keys start with
// `table_prefix` and whose encoded row keys are in
// [start_encoded, limit_encoded); an empty `limit_encoded` has no upper bound.
// `visit` receives the encoded row key of the entry that `it` is positioned at.
//
// LevelDB orders the entries of a table by the 4-byte length prefix of their
// encoded row key before the key's bytes, so a range of keys is contiguous only
// among keys of the same length. Each key length is therefore scanned
// separately, from `start_encoded` up to `limit_encoded`.
void ForEachEntryInRange(
    leveldb::Iterator* it, const std::string& table_prefix,
    const std::string& start_encoded, const std::string& limit_encoded,
    absl::FunctionRef<void(const std::string& encoded_key)> visit) {
  it->Seek(table_prefix);
  while (it->Valid() && it->key().starts_with(table_prefix)) {
    uint32_t key_length;
    if (!ReadLengthPrefix(it->key().data(), it->key().size(),
                          table_prefix.size(), &key_length)) {
      return;
    }
    // The prefix of the entries whose row keys have `key_length` bytes.
    std::string length_prefix = table_prefix;
    AppendBigEndian32(&length_prefix, key_length);
    for (it->Seek(length_prefix + start_encoded);
         it->Valid() && it->key().starts_with(length_prefix); it->Next()) {
      const leveldb::Slice key = it->key();
      if (key.size() < length_prefix.size() + key_length) continue;
      const std::string encoded_key(key.data() + length_prefix.size(),
                                    key_length);
      if (!limit_encoded.empty() && encoded_key >= limit_encoded) break;
      visit(encoded_key);
    }
    if (key_length == std::numeric_limits<uint32_t>::max()) return;
    // Continue with the next longer row keys.
    std::string next_length_prefix = table_prefix;
    AppendBigEndian32(&next_length_prefix, key_length + 1);
    it->Seek(next_length_prefix);
  }
}

// Extracts the column_id portion from a length-prefixed LevelDB key.
// Format: {table_id_len:4BE}{table_id}{encoded_key_len:4BE}{encoded_key}
//         {column_id_len:4BE}{column_id}{timestamp:8}
std::string ExtractColumnIdFromLevelDBKey(const leveldb::Slice& ldb_key) {
  const char* data = ldb_key.data();
  size_t size = ldb_key.size();
  size_t offset = 0;

  // Skip table_id.
  uint32_t table_id_len;
  if (!ReadLengthPrefix(data, size, offset, &table_id_len)) return "";
  offset += 4 + table_id_len;

  // Skip encoded_key.
  uint32_t encoded_key_len;
  if (!ReadLengthPrefix(data, size, offset, &encoded_key_len)) return "";
  offset += 4 + encoded_key_len;

  // Read column_id.
  uint32_t column_id_len;
  if (!ReadLengthPrefix(data, size, offset, &column_id_len)) return "";
  offset += 4;
  if (offset + column_id_len > size) return "";
  return std::string(data + offset, column_id_len);
}

// The error of a point read whose iterator failed. Always Internal, so that a
// failed read is never mistaken for a missing row (NotFound).
absl::Status PointReadError(const leveldb::Status& status) {
  return absl::InternalError(
      absl::StrCat("Persistent storage read failed: ", status.ToString()));
}

// Checks the iterator status after a scan loop. Returns an error if the
// iterator encountered an I/O or corruption error during iteration.
absl::Status CheckIteratorStatus(const leveldb::Iterator& it) {
  if (!it.status().ok()) {
    return LevelDBStatusToAbsl(it.status());
  }
  return absl::OkStatus();
}

class SnapshotGuard {
 public:
  explicit SnapshotGuard(leveldb::DB* db)
      : db_(db), snapshot_(db == nullptr ? nullptr : db->GetSnapshot()) {}

  SnapshotGuard(const SnapshotGuard&) = delete;
  SnapshotGuard& operator=(const SnapshotGuard&) = delete;

  ~SnapshotGuard() {
    if (db_ != nullptr && snapshot_ != nullptr) {
      db_->ReleaseSnapshot(snapshot_);
    }
  }

  const leveldb::Snapshot* get() const { return snapshot_; }

  const leveldb::Snapshot* Release() {
    return std::exchange(snapshot_, nullptr);
  }

 private:
  leveldb::DB* db_;
  const leveldb::Snapshot* snapshot_;
};

class DirectoryCleanupGuard {
 public:
  explicit DirectoryCleanupGuard(std::filesystem::path path)
      : path_(std::move(path)) {}

  DirectoryCleanupGuard(const DirectoryCleanupGuard&) = delete;
  DirectoryCleanupGuard& operator=(const DirectoryCleanupGuard&) = delete;

  ~DirectoryCleanupGuard() {
    if (armed_) {
      std::error_code ignored;
      std::filesystem::remove_all(path_, ignored);
    }
  }

  void Disarm() { armed_ = false; }

 private:
  std::filesystem::path path_;
  bool armed_ = true;
};

}  // namespace

// A StorageIterator wrapper that releases a LevelDB snapshot on destruction.
// Used by PersistentStorage::Read() to ensure the snapshot lives until the
// caller is done iterating through the results.
class SnapshotOwningIterator : public StorageIterator {
 public:
  SnapshotOwningIterator(std::vector<FixedRowStorageIterator::Row> rows,
                         leveldb::DB* db, const leveldb::Snapshot* snapshot)
      : inner_(std::move(rows)), db_(db), snapshot_(snapshot) {}

  ~SnapshotOwningIterator() override {
    if (db_ && snapshot_) {
      db_->ReleaseSnapshot(snapshot_);
    }
  }

  bool Next() override { return inner_.Next(); }
  absl::Status Status() const override { return inner_.Status(); }
  const class Key& Key() const override { return inner_.Key(); }
  int NumColumns() const override { return inner_.NumColumns(); }
  const googlesql::Value& ColumnValue(int i) const override {
    return inner_.ColumnValue(i);
  }

 private:
  FixedRowStorageIterator inner_;
  leveldb::DB* db_;
  const leveldb::Snapshot* snapshot_;
};

PersistentStorage::PersistentStorage(std::unique_ptr<leveldb::DB> db)
    : db_(std::move(db)), write_queue_(db_.get()) {}

PersistentStorage::~PersistentStorage() { write_queue_.Shutdown(); }

absl::StatusOr<std::unique_ptr<PersistentStorage>> PersistentStorage::Create(
    const std::string& data_dir, leveldb::Env* env) {
  leveldb::Options options;
  options.create_if_missing = true;
  if (env != nullptr) options.env = env;
  // Use a larger write buffer for better performance.
  options.write_buffer_size = 64 * 1024 * 1024;  // 64MB
  options.max_open_files = 1000;

  // Create all intermediate directories (mkdir -p equivalent).
  // leveldb::DB::Open() with create_if_missing only creates the leaf directory,
  // not parent directories. Without this, new databases fail with LOCK errors.
  std::error_code ec;
  std::filesystem::create_directories(data_dir, ec);
  if (ec) {
    return absl::InternalError(absl::StrCat("Failed to create directory ",
                                            data_dir, ": ", ec.message()));
  }

  leveldb::DB* raw_db = nullptr;
  leveldb::Status status = leveldb::DB::Open(options, data_dir, &raw_db);
  if (!status.ok()) {
    return absl::InternalError(absl::StrCat("Failed to open LevelDB at ",
                                            data_dir, ": ", status.ToString()));
  }

  return absl::WrapUnique(
      new PersistentStorage(std::unique_ptr<leveldb::DB>(raw_db)));
}

void PersistentStorage::SetNamedTypeLookup(NamedTypeLookup lookup) {
  absl::MutexLock lock(&named_type_lookup_mu_);
  named_type_lookup_ = std::move(lookup);
}

googlesql::Value PersistentStorage::DecodeStoredValue(
    const std::string& encoded) const {
  NamedTypeLookup lookup;
  {
    absl::MutexLock lock(&named_type_lookup_mu_);
    lookup = named_type_lookup_;
  }
  return DecodeValue(encoded, lookup);
}

std::shared_ptr<const leveldb::Snapshot> PersistentStorage::TakeSnapshot()
    const {
  leveldb::DB* db = db_.get();
  return std::shared_ptr<const leveldb::Snapshot>(
      db->GetSnapshot(),
      [db](const leveldb::Snapshot* snapshot) { db->ReleaseSnapshot(snapshot); });
}

absl::StatusOr<int64_t> PersistentStorage::CreateCheckpoint(
    const std::string& output_dir, absl::Time version_time,
    absl::Time changed_since,
    const std::shared_ptr<const leveldb::Snapshot>& snapshot) const {
  if (output_dir.empty()) {
    return absl::InvalidArgumentError(
        "Backup checkpoint directory must not be empty");
  }
  std::error_code filesystem_error;
  const bool output_exists =
      std::filesystem::exists(output_dir, filesystem_error);
  if (filesystem_error) {
    return absl::InternalError(absl::StrCat(
        "Failed to inspect backup checkpoint destination: ",
        filesystem_error.message()));
  }
  if (output_exists) {
    return absl::AlreadyExistsError(
        absl::StrCat("Backup checkpoint already exists: ", output_dir));
  }

  const std::filesystem::path output_parent =
      std::filesystem::path(output_dir).parent_path();
  if (!output_parent.empty()) {
    std::filesystem::create_directories(output_parent, filesystem_error);
  }
  if (filesystem_error) {
    return absl::InternalError(
        absl::StrCat("Failed to create backup checkpoint parent: ",
                     filesystem_error.message()));
  }
  static std::atomic<uint64_t> temporary_sequence{0};
  const std::filesystem::path temporary_directory = absl::StrCat(
      output_dir, ".tmp-",
      std::chrono::steady_clock::now().time_since_epoch().count(), "-",
      temporary_sequence.fetch_add(1));
  DirectoryCleanupGuard cleanup(temporary_directory);

  leveldb::Options options;
  options.create_if_missing = true;
  leveldb::DB* destination_raw = nullptr;
  leveldb::Status open_status =
      leveldb::DB::Open(options, temporary_directory.string(),
                        &destination_raw);
  if (!open_status.ok()) {
    return LevelDBStatusToAbsl(open_status);
  }
  std::unique_ptr<leveldb::DB> destination(destination_raw);

  std::shared_ptr<const leveldb::Snapshot> source =
      snapshot != nullptr ? snapshot : TakeSnapshot();
  leveldb::ReadOptions read_options;
  read_options.snapshot = source.get();
  std::unique_ptr<leveldb::Iterator> iterator(db_->NewIterator(read_options));
  leveldb::WriteOptions write_options;
  write_options.sync = true;
  leveldb::WriteBatch batch;
  size_t batch_bytes = 0;
  constexpr size_t kMaximumBatchBytes = 4 * 1024 * 1024;
  // Every key ends with its big-endian commit timestamp, so comparing the
  // encoded suffixes compares commit times.
  constexpr size_t kTimestampBytes = 8;
  const std::string encoded_version_time = EncodeTimestamp(version_time);
  const std::string encoded_changed_since = EncodeTimestamp(changed_since);
  int64_t changed_bytes = 0;

  absl::Status result = absl::OkStatus();
  for (iterator->SeekToFirst(); iterator->Valid(); iterator->Next()) {
    const leveldb::Slice key = iterator->key();
    if (key.size() < kTimestampBytes) {
      result = absl::DataLossError(
          "Persistent storage key is missing its commit timestamp");
      break;
    }
    const leveldb::Slice commit_time(
        key.data() + key.size() - kTimestampBytes, kTimestampBytes);
    if (commit_time.compare(encoded_version_time) > 0) continue;
    if (commit_time.compare(encoded_changed_since) > 0) {
      changed_bytes += key.size() + iterator->value().size();
    }
    batch.Put(key, iterator->value());
    batch_bytes += key.size() + iterator->value().size();
    if (batch_bytes >= kMaximumBatchBytes) {
      leveldb::Status write_status = destination->Write(write_options, &batch);
      if (!write_status.ok()) {
        result = LevelDBStatusToAbsl(write_status);
        break;
      }
      batch.Clear();
      batch_bytes = 0;
    }
  }
  if (result.ok()) {
    result = CheckIteratorStatus(*iterator);
  }
  if (result.ok() && batch_bytes > 0) {
    result = LevelDBStatusToAbsl(destination->Write(write_options, &batch));
  }
  destination.reset();
  if (result.ok()) {
    std::filesystem::rename(temporary_directory, output_dir, filesystem_error);
    if (filesystem_error) {
      result = absl::InternalError(absl::StrCat(
          "Failed to publish backup checkpoint: ",
          filesystem_error.message()));
    }
  }
  if (!result.ok()) return result;
  cleanup.Disarm();
  return changed_bytes;
}

// ---------------------------------------------------------------------------
// WriteQueue — serializes all LevelDB writes through a single worker thread.
// ---------------------------------------------------------------------------

namespace {

// Collects the keys a WriteBatch puts or deletes.
class BatchKeyCollector : public leveldb::WriteBatch::Handler {
 public:
  void Put(const leveldb::Slice& key, const leveldb::Slice& value) override {
    keys.push_back(key.ToString());
  }
  void Delete(const leveldb::Slice& key) override {
    keys.push_back(key.ToString());
  }
  std::vector<std::string> keys;
};

// Writes a batch, first giving the test hook, if any, a chance to fail it.
leveldb::Status WriteBatchWithHook(
    leveldb::DB* db, leveldb::WriteBatch* batch,
    const std::function<absl::Status(const std::vector<std::string>&)>& hook) {
  if (hook) {
    BatchKeyCollector collector;
    batch->Iterate(&collector);
    if (absl::Status status = hook(collector.keys); !status.ok()) {
      return leveldb::Status::IOError(std::string(status.message()));
    }
  }
  return db->Write(leveldb::WriteOptions(), batch);
}

}  // namespace

void PersistentStorage::SetWriteHookForTesting(
    std::function<absl::Status(const std::vector<std::string>& keys)> hook) {
  write_queue_.SetWriteHook(std::move(hook));
}

void PersistentStorage::WriteQueue::SetWriteHook(
    std::function<absl::Status(const std::vector<std::string>&)> hook) {
  std::unique_lock<std::mutex> lock(mu_);
  write_hook_ = std::move(hook);
}

PersistentStorage::WriteQueue::WriteQueue(leveldb::DB* db) : db_(db) {
  worker_ = std::thread(&WriteQueue::WorkerLoop, this);
}

PersistentStorage::WriteQueue::~WriteQueue() {
  if (!shutdown_) {
    Shutdown();
  }
}

leveldb::Status PersistentStorage::WriteQueue::Submit(
    leveldb::WriteBatch batch) {
  PendingWrite pending{.batch = std::move(batch)};
  std::unique_lock<std::mutex> lock(mu_);
  if (shutdown_) {
    return leveldb::Status::IOError("WriteQueue is shutting down");
  }
  queue_.push(&pending);
  work_cv_.notify_one();
  // The worker drains the queue before it exits, so every queued batch is
  // eventually marked done, even during shutdown.
  done_cv_.wait(lock, [&pending] { return pending.done; });
  return pending.status;
}

void PersistentStorage::WriteQueue::Shutdown() {
  {
    std::unique_lock<std::mutex> lock(mu_);
    shutdown_ = true;
    work_cv_.notify_one();
  }
  if (worker_.joinable()) {
    worker_.join();
  }
}

void PersistentStorage::WriteQueue::WorkerLoop() {
  std::unique_lock<std::mutex> lock(mu_);
  while (true) {
    work_cv_.wait(lock, [this] { return !queue_.empty() || shutdown_; });
    if (queue_.empty()) break;  // Shutting down, and nothing left to write.
    PendingWrite* pending = queue_.front();
    queue_.pop();
    auto hook = write_hook_;
    lock.unlock();
    leveldb::Status status = WriteBatchWithHook(db_, &pending->batch, hook);
    lock.lock();
    pending->status = std::move(status);
    pending->done = true;
    done_cv_.notify_all();
  }
}

std::string PersistentStorage::EncodeTimestamp(absl::Time timestamp) {
  // Encode as big-endian int64 microseconds for proper ordering.
  int64_t micros = absl::ToUnixMicros(timestamp);
  // Flip sign bit for unsigned comparison ordering.
  uint64_t encoded = static_cast<uint64_t>(micros) ^ (1ULL << 63);
  char buf[8];
  buf[0] = static_cast<char>((encoded >> 56) & 0xFF);
  buf[1] = static_cast<char>((encoded >> 48) & 0xFF);
  buf[2] = static_cast<char>((encoded >> 40) & 0xFF);
  buf[3] = static_cast<char>((encoded >> 32) & 0xFF);
  buf[4] = static_cast<char>((encoded >> 24) & 0xFF);
  buf[5] = static_cast<char>((encoded >> 16) & 0xFF);
  buf[6] = static_cast<char>((encoded >> 8) & 0xFF);
  buf[7] = static_cast<char>(encoded & 0xFF);
  return std::string(buf, 8);
}

std::string PersistentStorage::MakeLevelDBKey(const TableID& table_id,
                                              const std::string& encoded_key,
                                              const ColumnID& column_id,
                                              absl::Time timestamp) {
  std::string result;
  result.reserve(4 + table_id.size() + 4 + encoded_key.size() + 4 +
                 column_id.size() + 8);
  AppendLengthPrefixed(&result, table_id);
  AppendLengthPrefixed(&result, encoded_key);
  AppendLengthPrefixed(&result, column_id);
  result.append(EncodeTimestamp(timestamp));
  return result;
}

std::string PersistentStorage::MakeRowPrefix(const TableID& table_id,
                                             const std::string& encoded_key) {
  std::string result;
  result.reserve(4 + table_id.size() + 4 + encoded_key.size());
  AppendLengthPrefixed(&result, table_id);
  AppendLengthPrefixed(&result, encoded_key);
  return result;
}

std::string PersistentStorage::MakeTablePrefix(const TableID& table_id) {
  std::string result;
  result.reserve(4 + table_id.size());
  AppendLengthPrefixed(&result, table_id);
  return result;
}

absl::StatusOr<googlesql::Value> PersistentStorage::GetCellValueAtTimestamp(
    const TableID& table_id, const std::string& encoded_key,
    const ColumnID& column_id, absl::Time timestamp) const {
  // Build a seek key just past the target timestamp (upper bound).
  // Since timestamps are encoded in ascending order, we seek to the key
  // with the target timestamp and then look for the entry at or before it.
  std::string seek_key =
      MakeLevelDBKey(table_id, encoded_key, column_id, timestamp);

  // Build the prefix for this specific cell (table+key+column).
  std::string cell_prefix;
  AppendLengthPrefixed(&cell_prefix, table_id);
  AppendLengthPrefixed(&cell_prefix, encoded_key);
  AppendLengthPrefixed(&cell_prefix, column_id);

  std::unique_ptr<leveldb::Iterator> it(
      db_->NewIterator(leveldb::ReadOptions()));

  // Seek to the position just past the target timestamp.
  // We want the largest timestamp <= target, so we seek to target+1 and
  // go back, or seek to target and check.
  it->Seek(seek_key);
  if (!it->status().ok()) return PointReadError(it->status());

  // Check if we landed exactly on the target or need to go to previous.
  if (it->Valid()) {
    leveldb::Slice found_key = it->key();
    // Check if this key has the right cell prefix.
    if (found_key.starts_with(cell_prefix)) {
      // The key at this position has timestamp >= target.
      // If it's exactly the target, use it.
      if (found_key.compare(seek_key) == 0) {
        return DecodeStoredValue(it->value().ToString());
      }
      // Otherwise the timestamp is > target, need to go to previous entry.
      it->Prev();
    } else {
      // We overshot past this cell entirely, go back.
      it->Prev();
    }
  } else {
    // Past the end of the database, go to the last entry.
    it->SeekToLast();
  }
  if (!it->status().ok()) return PointReadError(it->status());

  // Now check if the current position is within the right cell prefix.
  if (it->Valid()) {
    leveldb::Slice found_key = it->key();
    if (found_key.starts_with(cell_prefix)) {
      return DecodeStoredValue(it->value().ToString());
    }
  }

  return googlesql::Value();
}

absl::StatusOr<bool> PersistentStorage::Exists(const TableID& table_id,
                                               const std::string& encoded_key,
                                               absl::Time timestamp) const {
  GOOGLESQL_ASSIGN_OR_RETURN(
      googlesql::Value value,
      GetCellValueAtTimestamp(table_id, encoded_key, kExistsColumn, timestamp));
  return value.is_valid() && !value.is_null() && value.bool_value();
}

absl::StatusOr<std::vector<std::string>> PersistentStorage::CollectKeysInRange(
    const TableID& table_id, const std::string& start_encoded,
    const std::string& limit_encoded) const {
  std::set<std::string> unique_keys;
  std::unique_ptr<leveldb::Iterator> it(
      db_->NewIterator(leveldb::ReadOptions()));
  ForEachEntryInRange(it.get(), MakeTablePrefix(table_id), start_encoded,
                      limit_encoded, [&](const std::string& encoded_key) {
                        unique_keys.insert(encoded_key);
                      });
  GOOGLESQL_RETURN_IF_ERROR(CheckIteratorStatus(*it));

  return std::vector<std::string>(unique_keys.begin(), unique_keys.end());
}

absl::Status PersistentStorage::Lookup(
    absl::Time timestamp, const TableID& table_id, const Key& key,
    const std::vector<ColumnID>& column_ids,
    std::vector<googlesql::Value>* values) const {
  if (!column_ids.empty() && values == nullptr) {
    return error::Internal(
        "PersistentStorage::Lookup was passed a nullptr for "
        "values, but had non-empty column_ids.");
  }
  if (values != nullptr) {
    values->clear();
  }

  std::string encoded_key = EncodeKey(key);

  // Check if the row exists.
  GOOGLESQL_ASSIGN_OR_RETURN(bool exists,
                             Exists(table_id, encoded_key, timestamp));
  if (!exists) {
    return absl::Status(
        absl::StatusCode::kNotFound,
        absl::StrCat("Key: ", key.DebugString(), " not found for table: ",
                     table_id, " at timestamp: ", absl::FormatTime(timestamp)));
  }

  if (column_ids.empty()) {
    return absl::OkStatus();
  }

  for (const ColumnID& column_id : column_ids) {
    GOOGLESQL_ASSIGN_OR_RETURN(
        googlesql::Value value,
        GetCellValueAtTimestamp(table_id, encoded_key, column_id, timestamp));
    values->emplace_back(std::move(value));
  }

  return absl::OkStatus();
}

// Decodes a Key from the serialized __key_data__ bytes.
static Key DecodeKeyData(const googlesql::Value& key_data,
                         const NamedTypeLookup& lookup) {
  Key reconstructed_key;
  if (!key_data.is_valid() || key_data.is_null()) return reconstructed_key;

  std::string data = key_data.bytes_value();
  const char* ptr = data.data();
  const char* end = ptr + data.size();
  if (end - ptr < 4) return reconstructed_key;

  const auto* up = reinterpret_cast<const unsigned char*>(ptr);
  int32_t num_cols =
      static_cast<int32_t>(up[0]) | (static_cast<int32_t>(up[1]) << 8) |
      (static_cast<int32_t>(up[2]) << 16) | (static_cast<int32_t>(up[3]) << 24);
  ptr += 4;
  for (int i = 0; i < num_cols && ptr < end; ++i) {
    if (end - ptr < 2) break;  // Need at least 2 bytes for desc + nulls_last.
    bool desc = (*ptr++ != 0);
    bool nulls_last = (*ptr++ != 0);
    if (end - ptr < 4) break;
    const auto* vp = reinterpret_cast<const unsigned char*>(ptr);
    int32_t val_len = static_cast<int32_t>(vp[0]) |
                      (static_cast<int32_t>(vp[1]) << 8) |
                      (static_cast<int32_t>(vp[2]) << 16) |
                      (static_cast<int32_t>(vp[3]) << 24);
    ptr += 4;
    if (val_len < 0 || end - ptr < val_len) break;
    std::string encoded_val(ptr, val_len);
    ptr += val_len;
    googlesql::Value col_val = DecodeValue(encoded_val, lookup);
    reconstructed_key.AddColumn(col_val, desc, nulls_last);
  }
  return reconstructed_key;
}

absl::Status PersistentStorage::Read(
    absl::Time timestamp, const TableID& table_id, const KeyRange& key_range,
    const std::vector<ColumnID>& column_ids,
    std::unique_ptr<StorageIterator>* itr) const {
  if (!key_range.IsClosedOpen()) {
    return error::Internal(
        absl::StrCat("PersistentStorage::Read should be called "
                     "with ClosedOpen key range, found: ",
                     key_range.DebugString()));
  }

  std::vector<FixedRowStorageIterator::Row> rows;

  if (key_range.start_key() >= key_range.limit_key()) {
    *itr = std::make_unique<FixedRowStorageIterator>();
    return absl::OkStatus();
  }

  std::string start_encoded = EncodeRangeStart(key_range.start_key());
  std::string limit_encoded = EncodeRangeLimit(key_range.limit_key());
  std::string table_prefix = MakeTablePrefix(table_id);
  std::string ts_encoded = EncodeTimestamp(timestamp);

  // Build the set of columns we need to collect (requested + _exists +
  // __key_data__).
  std::set<std::string> needed_columns;
  needed_columns.insert(kExistsColumn);
  needed_columns.insert("__key_data__");
  for (const auto& col : column_ids) {
    needed_columns.insert(col);
  }

  // Single-pass scan: iterate through the range and collect the best
  // (latest <= timestamp) value for each (encoded_key, column) pair.
  struct CellData {
    std::string best_value;      // encoded value from LevelDB
    std::string best_timestamp;  // 8-byte encoded timestamp of best match
  };
  // Map: encoded_key -> (column_id -> best cell data)
  std::map<std::string, std::map<std::string, CellData>> rows_data;

  // Acquire a LevelDB snapshot for point-in-time read consistency. The guard
  // transfers ownership only after the result iterator is fully constructed.
  SnapshotGuard snapshot(db_.get());
  leveldb::ReadOptions read_options;
  read_options.snapshot = snapshot.get();

  std::unique_ptr<leveldb::Iterator> it(db_->NewIterator(read_options));
  ForEachEntryInRange(
      it.get(), table_prefix, start_encoded, limit_encoded,
      [&](const std::string& encoded_key) {
        // Parse the column ID and timestamp that follow the row key.
        leveldb::Slice ldb_key = it->key();
        const char* kdata = ldb_key.data();
        size_t ksize = ldb_key.size();
        size_t offset = table_prefix.size() + 4 + encoded_key.size();

        // Read column_id.
        uint32_t col_len;
        if (!ReadLengthPrefix(kdata, ksize, offset, &col_len)) return;
        size_t col_start = offset + 4;
        offset += 4 + col_len;
        if (offset > ksize) return;
        std::string col_id(kdata + col_start, col_len);

        // Read timestamp (last 8 bytes).
        if (offset + 8 > ksize) return;
        std::string entry_ts(kdata + offset, 8);

        // Only consider columns we need.
        if (needed_columns.find(col_id) == needed_columns.end()) return;

        // Only consider entries at or before the target timestamp.
        // Timestamps are encoded ascending, so entry_ts <= ts_encoded means
        // the entry is at or before our target.
        if (entry_ts > ts_encoded) return;

        // Keep the latest version at or before timestamp.
        auto& cell = rows_data[encoded_key][col_id];
        if (cell.best_timestamp.empty() || entry_ts > cell.best_timestamp) {
          cell.best_value = it->value().ToString();
          cell.best_timestamp = entry_ts;
        }
      });
  GOOGLESQL_RETURN_IF_ERROR(CheckIteratorStatus(*it));

  // Build result rows from collected data.
  for (auto& [encoded_key, columns] : rows_data) {
    // Check _exists.
    auto exists_it = columns.find(std::string(kExistsColumn));
    if (exists_it == columns.end()) continue;
    googlesql::Value exists_val = DecodeValue(exists_it->second.best_value);
    // Match Exists() logic: valid AND not-null AND true.
    if (!exists_val.is_valid() || exists_val.is_null() ||
        !exists_val.bool_value()) {
      continue;
    }

    // Collect column values in order.
    std::vector<googlesql::Value> values;
    values.reserve(column_ids.size());
    for (const ColumnID& column_id : column_ids) {
      auto col_it = columns.find(column_id);
      if (col_it != columns.end()) {
        values.emplace_back(DecodeStoredValue(col_it->second.best_value));
      } else {
        values.emplace_back(googlesql::Value());
      }
    }

    // Reconstruct key from __key_data__.
    Key reconstructed_key;
    auto kd_it = columns.find("__key_data__");
    if (kd_it != columns.end()) {
      googlesql::Value key_data = DecodeValue(kd_it->second.best_value);
      NamedTypeLookup lookup;
      {
        absl::MutexLock lock(&named_type_lookup_mu_);
        lookup = named_type_lookup_;
      }
      reconstructed_key = DecodeKeyData(key_data, lookup);
    }

    rows.emplace_back(std::make_pair(reconstructed_key, std::move(values)));
  }

  *itr = std::make_unique<SnapshotOwningIterator>(
      std::move(rows), db_.get(), snapshot.Release());
  return absl::OkStatus();
}

absl::Status PersistentStorage::AppendWrite(
    absl::Time timestamp, const TableID& table_id, const Key& key,
    const std::vector<ColumnID>& column_ids,
    const std::vector<googlesql::Value>& values, leveldb::WriteBatch* batch,
    std::vector<std::string>* gc_cell_prefixes) const {
  std::string encoded_key = EncodeKey(key);

  // Write _exists column if the row doesn't exist yet.
  GOOGLESQL_ASSIGN_OR_RETURN(bool exists,
                             Exists(table_id, encoded_key, timestamp));
  if (!exists) {
    std::string exists_ldb_key =
        MakeLevelDBKey(table_id, encoded_key, kExistsColumn, timestamp);
    std::string exists_value =
        EncodeStorageValue(googlesql::values::Bool(true));
    batch->Put(exists_ldb_key, exists_value);
  }

  // Write the key metadata for reconstruction during Read().
  // Format: num_columns(4 bytes LE), then per column:
  //   is_descending(1 byte), is_nulls_last(1 byte),
  //   value_len(4 bytes LE), encoded_value
  {
    std::string key_data;
    int32_t num_cols = key.NumColumns();
    // Encode num_cols as explicit little-endian.
    char nc_buf[4];
    nc_buf[0] = static_cast<char>(num_cols & 0xFF);
    nc_buf[1] = static_cast<char>((num_cols >> 8) & 0xFF);
    nc_buf[2] = static_cast<char>((num_cols >> 16) & 0xFF);
    nc_buf[3] = static_cast<char>((num_cols >> 24) & 0xFF);
    key_data.append(nc_buf, 4);
    for (int i = 0; i < num_cols; ++i) {
      key_data.push_back(key.IsColumnDescending(i) ? 1 : 0);
      key_data.push_back(key.IsColumnNullsLast(i) ? 1 : 0);
      GOOGLESQL_ASSIGN_OR_RETURN(const std::string encoded_val,
                                 EncodeValue(key.ColumnValue(i)));
      int32_t val_len = static_cast<int32_t>(encoded_val.size());
      // Encode val_len as explicit little-endian.
      char vl_buf[4];
      vl_buf[0] = static_cast<char>(val_len & 0xFF);
      vl_buf[1] = static_cast<char>((val_len >> 8) & 0xFF);
      vl_buf[2] = static_cast<char>((val_len >> 16) & 0xFF);
      vl_buf[3] = static_cast<char>((val_len >> 24) & 0xFF);
      key_data.append(vl_buf, 4);
      key_data.append(encoded_val);
    }
    std::string key_meta_ldb_key =
        MakeLevelDBKey(table_id, encoded_key, "__key_data__", timestamp);
    std::string key_meta_value =
        EncodeStorageValue(googlesql::values::Bytes(key_data));
    batch->Put(key_meta_ldb_key, key_meta_value);
  }

  // Write the column values.
  for (size_t i = 0; i < column_ids.size(); ++i) {
    std::string ldb_key =
        MakeLevelDBKey(table_id, encoded_key, column_ids[i], timestamp);
    GOOGLESQL_ASSIGN_OR_RETURN(const std::string encoded_value,
                               EncodeValue(values[i]));
    batch->Put(ldb_key, encoded_value);
  }

  // Remove expired versions for each cell that was written.
  const std::string row_prefix = MakeRowPrefix(table_id, encoded_key);

  std::string exists_prefix = row_prefix;
  AppendLengthPrefixed(&exists_prefix, std::string(kExistsColumn));
  gc_cell_prefixes->push_back(std::move(exists_prefix));

  std::string key_data_prefix = row_prefix;
  AppendLengthPrefixed(&key_data_prefix, std::string("__key_data__"));
  gc_cell_prefixes->push_back(std::move(key_data_prefix));

  for (const ColumnID& column_id : column_ids) {
    std::string cell_prefix = row_prefix;
    AppendLengthPrefixed(&cell_prefix, column_id);
    gc_cell_prefixes->push_back(std::move(cell_prefix));
  }
  return absl::OkStatus();
}

absl::Status PersistentStorage::Write(
    absl::Time timestamp, const TableID& table_id, const Key& key,
    const std::vector<ColumnID>& column_ids,
    const std::vector<googlesql::Value>& values) {
  leveldb::WriteBatch batch;
  std::vector<std::string> gc_cell_prefixes;
  GOOGLESQL_RETURN_IF_ERROR(AppendWrite(timestamp, table_id, key, column_ids,
                                        values, &batch, &gc_cell_prefixes));
  leveldb::Status status = write_queue_.Submit(std::move(batch));
  if (!status.ok()) {
    return LevelDBStatusToAbsl(status);
  }
  PruneExpiredVersions(timestamp, gc_cell_prefixes);
  return absl::OkStatus();
}

absl::Status PersistentStorage::AppendDelete(
    absl::Time timestamp, const TableID& table_id, const KeyRange& key_range,
    leveldb::WriteBatch* batch,
    std::vector<std::string>* gc_cell_prefixes) const {
  if (!key_range.IsClosedOpen()) {
    return error::Internal(
        absl::StrCat("PersistentStorage::Delete should be called "
                     "with ClosedOpen key range, found: ",
                     key_range.DebugString()));
  }
  if (key_range.start_key() >= key_range.limit_key()) {
    return absl::OkStatus();
  }

  std::string start_encoded = EncodeRangeStart(key_range.start_key());
  std::string limit_encoded = EncodeRangeLimit(key_range.limit_key());

  GOOGLESQL_ASSIGN_OR_RETURN(
      std::vector<std::string> encoded_keys,
      CollectKeysInRange(table_id, start_encoded, limit_encoded));

  // Track seen columns per key for GC pass.
  std::map<std::string, std::set<std::string>> per_key_columns;

  for (const std::string& encoded_key : encoded_keys) {
    GOOGLESQL_ASSIGN_OR_RETURN(bool exists,
                               Exists(table_id, encoded_key, timestamp));
    if (!exists) {
      continue;
    }

    // Mark _exists as false.
    std::string exists_ldb_key =
        MakeLevelDBKey(table_id, encoded_key, kExistsColumn, timestamp);
    std::string exists_value =
        EncodeStorageValue(googlesql::values::Bool(false));
    batch->Put(exists_ldb_key, exists_value);

    // Scan all columns for this row and mark them as invalid.
    std::string row_prefix = MakeRowPrefix(table_id, encoded_key);
    std::unique_ptr<leveldb::Iterator> it(
        db_->NewIterator(leveldb::ReadOptions()));

    std::set<std::string>& seen_columns = per_key_columns[encoded_key];
    for (it->Seek(row_prefix); it->Valid(); it->Next()) {
      leveldb::Slice ldb_key = it->key();
      if (!ldb_key.starts_with(row_prefix)) break;

      // Extract column_id from the length-prefixed LevelDB key.
      std::string col_id = ExtractColumnIdFromLevelDBKey(ldb_key);
      if (col_id.empty()) continue;
      if (col_id == kExistsColumn || col_id == "__key_data__") continue;

      if (seen_columns.insert(col_id).second) {
        // Write an invalid value for this column at the delete timestamp.
        std::string del_ldb_key =
            MakeLevelDBKey(table_id, encoded_key, col_id, timestamp);
        std::string invalid_value = EncodeStorageValue(googlesql::Value());
        batch->Put(del_ldb_key, invalid_value);
      }
    }
    GOOGLESQL_RETURN_IF_ERROR(CheckIteratorStatus(*it));
  }

  // Remove expired versions for all cells in deleted rows.
  for (const auto& [encoded_key, columns] : per_key_columns) {
    std::string row_prefix = MakeRowPrefix(table_id, encoded_key);

    std::string exists_prefix = row_prefix;
    AppendLengthPrefixed(&exists_prefix, std::string(kExistsColumn));
    gc_cell_prefixes->push_back(std::move(exists_prefix));

    std::string key_data_prefix = row_prefix;
    AppendLengthPrefixed(&key_data_prefix, std::string("__key_data__"));
    gc_cell_prefixes->push_back(std::move(key_data_prefix));

    for (const std::string& col_id : columns) {
      std::string cell_prefix = row_prefix;
      AppendLengthPrefixed(&cell_prefix, col_id);
      gc_cell_prefixes->push_back(std::move(cell_prefix));
    }
  }
  return absl::OkStatus();
}

absl::Status PersistentStorage::Delete(absl::Time timestamp,
                                       const TableID& table_id,
                                       const KeyRange& key_range) {
  leveldb::WriteBatch batch;
  std::vector<std::string> gc_cell_prefixes;
  GOOGLESQL_RETURN_IF_ERROR(
      AppendDelete(timestamp, table_id, key_range, &batch, &gc_cell_prefixes));
  leveldb::Status status = write_queue_.Submit(std::move(batch));
  if (!status.ok()) {
    return LevelDBStatusToAbsl(status);
  }
  PruneExpiredVersions(timestamp, gc_cell_prefixes);
  return absl::OkStatus();
}

absl::Status PersistentStorage::ApplyRowOps(
    absl::Time timestamp, const std::vector<StorageRowOp>& ops) {
  // Each op decides what to put by reading LevelDB, so it can't see earlier
  // ops in the same batch; a repeated row would silently lose the atomicity
  // this method promises. Commits never repeat a row (TransactionStore keeps
  // one buffered op per row), so refuse rather than apply one by one.
  std::set<std::pair<TableID, std::string>> rows;
  for (const StorageRowOp& op : ops) {
    if (!rows.emplace(op.table_id, EncodeKey(op.key)).second) {
      return absl::InternalError("ApplyRowOps requires distinct rows");
    }
  }

  leveldb::WriteBatch batch;
  std::vector<std::string> gc_cell_prefixes;
  for (const StorageRowOp& op : ops) {
    if (op.is_delete) {
      GOOGLESQL_RETURN_IF_ERROR(AppendDelete(timestamp, op.table_id,
                                             KeyRange::Point(op.key), &batch,
                                             &gc_cell_prefixes));
    } else {
      GOOGLESQL_RETURN_IF_ERROR(AppendWrite(timestamp, op.table_id, op.key,
                                            op.column_ids, op.values, &batch,
                                            &gc_cell_prefixes));
    }
  }
  // One LevelDB write: all of the ops reach disk, or none do.
  leveldb::Status status = write_queue_.Submit(std::move(batch));
  if (!status.ok()) {
    return LevelDBStatusToAbsl(status);
  }
  PruneExpiredVersions(timestamp, gc_cell_prefixes);
  return absl::OkStatus();
}

void PersistentStorage::PruneExpiredVersions(
    absl::Time timestamp, const std::vector<std::string>& cell_prefixes) {
  leveldb::WriteBatch gc_batch;
  int deletes = 0;
  for (const std::string& cell_prefix : cell_prefixes) {
    deletes += RemoveExpiredVersions(cell_prefix, timestamp, &gc_batch);
  }
  if (deletes == 0) {
    return;  // Nothing expired: skip the synchronous write round-trip.
  }
  write_queue_.Submit(std::move(gc_batch));  // Best-effort GC.
}

int PersistentStorage::RemoveExpiredVersions(const std::string& cell_prefix,
                                             absl::Time timestamp,
                                             leveldb::WriteBatch* batch) {
  absl::MutexLock lock(&version_retention_period_mu_);
  absl::Time cutoff = timestamp - version_retention_period_;
  std::string cutoff_ts = EncodeTimestamp(cutoff);
  std::string cutoff_key = cell_prefix + cutoff_ts;

  // Scan all versions of this cell up to the cutoff timestamp.
  // Keep the most recent version at or before cutoff (needed for reads in the
  // retention window), delete everything older.
  std::unique_ptr<leveldb::Iterator> it(
      db_->NewIterator(leveldb::ReadOptions()));
  it->Seek(cell_prefix);

  std::vector<std::string> keys_to_delete;
  std::string last_key_before_cutoff;

  for (; it->Valid(); it->Next()) {
    leveldb::Slice key = it->key();
    if (!key.starts_with(cell_prefix)) break;

    std::string key_str = key.ToString();
    if (key_str <= cutoff_key) {
      if (!last_key_before_cutoff.empty()) {
        keys_to_delete.push_back(last_key_before_cutoff);
      }
      last_key_before_cutoff = key_str;
    } else {
      break;  // Past the cutoff, remaining versions are within retention.
    }
  }
  if (!it->status().ok()) return 0;  // Skip GC on I/O error.

  // Delete all versions except the most recent one before cutoff.
  for (const auto& key : keys_to_delete) {
    batch->Delete(key);
  }
  return static_cast<int>(keys_to_delete.size());
}

void PersistentStorage::SetVersionRetentionPeriod(
    absl::Duration version_retention_period) {
  absl::MutexLock lock(&version_retention_period_mu_);
  version_retention_period_ = version_retention_period;
}

void PersistentStorage::CleanUpDeletedTables(absl::Time timestamp) {
  absl::MutexLock lock(&mu_);
  absl::MutexLock version_retention_period_lock(&version_retention_period_mu_);
  absl::Time expiration_time = timestamp - version_retention_period_;

  for (auto it = dropped_tables_.begin();
       it != dropped_tables_.upper_bound(expiration_time);) {
    // Delete all entries with the table prefix.
    std::string table_prefix = MakeTablePrefix(it->second);
    leveldb::WriteBatch batch;

    std::unique_ptr<leveldb::Iterator> db_it(
        db_->NewIterator(leveldb::ReadOptions()));
    for (db_it->Seek(table_prefix); db_it->Valid(); db_it->Next()) {
      if (!db_it->key().starts_with(table_prefix)) break;
      batch.Delete(db_it->key());
    }
    if (!db_it->status().ok()) break;  // Stop cleanup on I/O error.
    write_queue_.Submit(std::move(batch));

    it = dropped_tables_.erase(it);
  }
}

void PersistentStorage::CleanUpDeletedColumns(absl::Time timestamp) {
  absl::MutexLock lock(&mu_);
  absl::MutexLock version_retention_period_lock(&version_retention_period_mu_);
  absl::Time expiration_time = timestamp - version_retention_period_;

  for (auto it = dropped_columns_.begin();
       it != dropped_columns_.upper_bound(expiration_time);) {
    auto [table_id, column_id] = it->second;

    // Scan all rows of the table and delete entries for this column.
    std::string table_prefix = MakeTablePrefix(table_id);
    leveldb::WriteBatch batch;

    std::unique_ptr<leveldb::Iterator> db_it(
        db_->NewIterator(leveldb::ReadOptions()));
    for (db_it->Seek(table_prefix); db_it->Valid(); db_it->Next()) {
      leveldb::Slice ldb_key = db_it->key();
      if (!ldb_key.starts_with(table_prefix)) break;

      // Check if this entry belongs to the dropped column.
      std::string found_col = ExtractColumnIdFromLevelDBKey(ldb_key);
      if (found_col == column_id) {
        batch.Delete(ldb_key);
      }
    }
    if (!db_it->status().ok()) break;  // Stop cleanup on I/O error.
    write_queue_.Submit(std::move(batch));

    it = dropped_columns_.erase(it);
  }
}

void PersistentStorage::MarkDroppedTable(absl::Time timestamp,
                                         TableID dropped_table_id) {
  absl::MutexLock lock(&mu_);
  dropped_tables_[timestamp] = dropped_table_id;
}

void PersistentStorage::MarkDroppedColumn(absl::Time timestamp,
                                          TableID dropped_table_id,
                                          ColumnID dropped_column_id) {
  absl::MutexLock lock(&mu_);
  dropped_columns_[timestamp] =
      std::make_pair(dropped_table_id, dropped_column_id);
}

}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
