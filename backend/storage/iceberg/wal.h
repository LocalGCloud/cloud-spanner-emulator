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

#ifndef THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_ICEBERG_WAL_H_
#define THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_ICEBERG_WAL_H_

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"
#include "backend/common/ids.h"
#include "backend/datamodel/key.h"
#include "backend/datamodel/key_range.h"
#include "backend/storage/value_codec.h"
#include "googlesql/public/value.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {
namespace iceberg {

// Operation kind inside a WAL commit batch.
enum class WalOpKind : uint8_t {
  kWrite = 1,
  kDeletePoint = 2,
  kDeleteRange = 3,
};

// Raw serialized representation of a Key column for deferred decoding
// (needed when PROTO/ENUM values are read before NamedTypeLookup is installed).
struct EncodedKeyColumn {
  uint8_t flags = 0;  // bit 0: descending, bit 1: nulls_last
  std::string encoded_value;
};

struct EncodedKey {
  // 0 = normal, 1 = infinity, 2 = prefix_limit
  uint8_t kind = 0;
  std::vector<EncodedKeyColumn> columns;
};

struct EncodedColumnValue {
  ColumnID column_id;
  std::string encoded_value;
};

struct EncodedWalOp {
  WalOpKind kind = WalOpKind::kWrite;
  TableID table_id;
  EncodedKey key;        // Used for kWrite, kDeletePoint, and kDeleteRange start
  EncodedKey limit_key;  // Used for kDeleteRange limit
  uint8_t start_type = 0;  // 0 = Closed, 1 = Open
  uint8_t limit_type = 1;  // 0 = Closed, 1 = Open
  std::vector<EncodedColumnValue> columns;  // Used for kWrite
};

struct EncodedWalBatch {
  absl::Time timestamp;
  std::vector<EncodedWalOp> ops;
};

// Encodes/decodes Keys losslessly using EncodeValue/DecodeValue.
absl::StatusOr<EncodedKey> EncodeKeyToWal(const Key& key);
absl::StatusOr<Key> DecodeKeyFromWal(const EncodedKey& encoded,
                                     const NamedTypeLookup& type_lookup);

// Serializes/deserializes a single WAL batch payload (without frame header).
std::string SerializeWalBatch(const EncodedWalBatch& batch);
absl::StatusOr<EncodedWalBatch> DeserializeWalBatch(absl::string_view payload);

// CRC32C-framed append-only WAL manager for a single database's `wal/` dir.
// Not internally synchronized; callers must hold their own lock.
class WalLog {
 public:
  static constexpr char kMagic[8] = {'L', 'C', 'W', 'A', 'L', '0', '0', '1'};

  // Opens (or creates) a WAL directory. Validates existing segment headers and
  // CRC32C checksums on open.
  static absl::StatusOr<WalLog> Open(const std::filesystem::path& wal_dir,
                                     bool fsync_on_write = false);

  ~WalLog();

  WalLog(WalLog&& other) noexcept;
  WalLog& operator=(WalLog&& other) noexcept;
  WalLog(const WalLog&) = delete;
  WalLog& operator=(const WalLog&) = delete;

  // Appends a single atomic commit batch to the active WAL segment.
  absl::Status Append(const EncodedWalBatch& batch);

  // Reads and validates all batches across all segments in order.
  static absl::StatusOr<std::vector<EncodedWalBatch>> ReadAll(
      const std::filesystem::path& wal_dir);

  // Validates all segments in wal_dir without decoding values.
  static absl::Status ValidateDirectory(const std::filesystem::path& wal_dir);

  // Atomically replaces all WAL segments with a single compacted segment
  // containing `batches`.
  absl::Status ReplaceWithCompacted(
      const std::vector<EncodedWalBatch>& batches);

  // Returns total bytes written across the current active segment(s).
  uint64_t total_bytes() const { return total_bytes_; }
  uint64_t batch_count() const { return batch_count_; }
  const std::filesystem::path& dir() const { return wal_dir_; }

  // Flushes and closes the underlying file descriptor.
  void Close();

 private:
  WalLog(std::filesystem::path wal_dir, int fd, uint64_t current_seq,
         uint64_t total_bytes, uint64_t batch_count, bool fsync_on_write);

  static absl::StatusOr<std::vector<std::filesystem::path>> ListSegments(
      const std::filesystem::path& wal_dir);
  static absl::StatusOr<std::vector<EncodedWalBatch>> ReadSegment(
      const std::filesystem::path& segment_path, uint64_t* file_bytes);

  std::filesystem::path wal_dir_;
  int fd_ = -1;
  uint64_t current_seq_ = 1;
  uint64_t total_bytes_ = 0;
  uint64_t batch_count_ = 0;
  bool fsync_on_write_ = false;
};

}  // namespace iceberg
}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google

#endif  // THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_STORAGE_ICEBERG_WAL_H_
