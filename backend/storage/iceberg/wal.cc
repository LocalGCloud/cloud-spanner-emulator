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

#include "backend/storage/iceberg/wal.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "backend/datamodel/key.h"
#include "backend/storage/value_codec.h"
#include "crc32c/crc32c.h"
#include "googlesql/base/status_macros.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {
namespace iceberg {

namespace {

constexpr uint8_t kRecordTypeCommitBatch = 1;
constexpr uint8_t kKeyFlagDescending = 0x01;
constexpr uint8_t kKeyFlagNullsLast = 0x02;

void AppendU8(std::string* out, uint8_t v) { out->push_back(static_cast<char>(v)); }

void AppendU32LE(std::string* out, uint32_t v) {
  char buf[4];
  buf[0] = static_cast<char>(v & 0xFF);
  buf[1] = static_cast<char>((v >> 8) & 0xFF);
  buf[2] = static_cast<char>((v >> 16) & 0xFF);
  buf[3] = static_cast<char>((v >> 24) & 0xFF);
  out->append(buf, 4);
}

void AppendI64LE(std::string* out, int64_t v) {
  uint64_t u = static_cast<uint64_t>(v);
  char buf[8];
  for (int i = 0; i < 8; ++i) {
    buf[i] = static_cast<char>((u >> (i * 8)) & 0xFF);
  }
  out->append(buf, 8);
}

void AppendBytes(std::string* out, absl::string_view s) {
  AppendU32LE(out, static_cast<uint32_t>(s.size()));
  out->append(s.data(), s.size());
}

void AppendEncodedKey(std::string* out, const EncodedKey& key) {
  AppendU8(out, key.kind);
  AppendU32LE(out, static_cast<uint32_t>(key.columns.size()));
  for (const auto& col : key.columns) {
    AppendU8(out, col.flags);
    AppendBytes(out, col.encoded_value);
  }
}

class ByteReader {
 public:
  explicit ByteReader(absl::string_view data) : data_(data) {}

  absl::Status ReadU8(uint8_t* out) {
    if (pos_ + 1 > data_.size()) {
      return absl::DataLossError("Truncated WAL record (u8)");
    }
    *out = static_cast<uint8_t>(data_[pos_++]);
    return absl::OkStatus();
  }

  absl::Status ReadU32LE(uint32_t* out) {
    if (pos_ + 4 > data_.size()) {
      return absl::DataLossError("Truncated WAL record (u32)");
    }
    const auto* p = reinterpret_cast<const uint8_t*>(data_.data() + pos_);
    *out = static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
    pos_ += 4;
    return absl::OkStatus();
  }

  absl::Status ReadI64LE(int64_t* out) {
    if (pos_ + 8 > data_.size()) {
      return absl::DataLossError("Truncated WAL record (i64)");
    }
    const auto* p = reinterpret_cast<const uint8_t*>(data_.data() + pos_);
    uint64_t u = 0;
    for (int i = 0; i < 8; ++i) {
      u |= static_cast<uint64_t>(p[i]) << (i * 8);
    }
    *out = static_cast<int64_t>(u);
    pos_ += 8;
    return absl::OkStatus();
  }

  absl::Status ReadBytes(std::string* out) {
    uint32_t len = 0;
    GOOGLESQL_RETURN_IF_ERROR(ReadU32LE(&len));
    if (pos_ + len > data_.size()) {
      return absl::DataLossError("Truncated WAL record (bytes)");
    }
    out->assign(data_.data() + pos_, len);
    pos_ += len;
    return absl::OkStatus();
  }

  absl::Status ReadEncodedKey(EncodedKey* out) {
    GOOGLESQL_RETURN_IF_ERROR(ReadU8(&out->kind));
    uint32_t num_cols = 0;
    GOOGLESQL_RETURN_IF_ERROR(ReadU32LE(&num_cols));
    out->columns.resize(num_cols);
    for (uint32_t i = 0; i < num_cols; ++i) {
      GOOGLESQL_RETURN_IF_ERROR(ReadU8(&out->columns[i].flags));
      GOOGLESQL_RETURN_IF_ERROR(ReadBytes(&out->columns[i].encoded_value));
    }
    return absl::OkStatus();
  }

  bool AtEnd() const { return pos_ == data_.size(); }

 private:
  absl::string_view data_;
  size_t pos_ = 0;
};

absl::Status WriteAll(int fd, const char* data, size_t len) {
  size_t written = 0;
  while (written < len) {
    ssize_t n = ::write(fd, data + written, len - written);
    if (n < 0) {
      if (errno == EINTR) continue;
      return absl::InternalError(
          absl::StrCat("WAL write failed: ", std::strerror(errno)));
    }
    written += static_cast<size_t>(n);
  }
  return absl::OkStatus();
}

absl::Status SyncFile(int fd) {
  if (::fsync(fd) != 0) {
    return absl::InternalError(
        absl::StrCat("WAL fsync failed: ", std::strerror(errno)));
  }
  return absl::OkStatus();
}

absl::Status SyncDirectory(const std::filesystem::path& dir) {
  int fd = ::open(dir.c_str(), O_RDONLY);
  if (fd < 0) {
    return absl::InternalError(absl::StrCat(
        "Failed to open WAL directory for sync: ", std::strerror(errno)));
  }
  int rc = ::fsync(fd);
  ::close(fd);
  if (rc != 0 && errno != EINVAL) {
    return absl::InternalError(
        absl::StrCat("WAL directory fsync failed: ", std::strerror(errno)));
  }
  return absl::OkStatus();
}

std::string SegmentFilename(uint64_t seq) {
  std::ostringstream oss;
  oss << std::setw(6) << std::setfill('0') << seq << ".wal";
  return oss.str();
}

bool ParseSegmentSeq(const std::string& filename, uint64_t* seq) {
  if (filename.size() < 5 ||
      filename.substr(filename.size() - 4) != ".wal") {
    return false;
  }
  std::string stem = filename.substr(0, filename.size() - 4);
  if (stem.empty()) return false;
  for (char c : stem) {
    if (c < '0' || c > '9') return false;
  }
  try {
    *seq = std::stoull(stem);
    return true;
  } catch (...) {
    return false;
  }
}

std::string FramePayload(absl::string_view payload) {
  std::string frame;
  frame.reserve(8 + payload.size());
  AppendU32LE(&frame, static_cast<uint32_t>(payload.size()));
  uint32_t crc = crc32c::Crc32c(payload.data(), payload.size());
  AppendU32LE(&frame, crc);
  frame.append(payload.data(), payload.size());
  return frame;
}

}  // namespace

absl::StatusOr<EncodedKey> EncodeKeyToWal(const Key& key) {
  EncodedKey out;
  if (key.Compare(Key::Infinity()) == 0) {
    out.kind = 1;
    return out;
  }
  out.kind = key.is_prefix_limit() ? 2 : 0;
  out.columns.reserve(key.NumColumns());
  for (int i = 0; i < key.NumColumns(); ++i) {
    GOOGLESQL_ASSIGN_OR_RETURN(std::string encoded_val,
                               EncodeValue(key.ColumnValue(i)));
    uint8_t flags = 0;
    if (key.IsColumnDescending(i)) flags |= kKeyFlagDescending;
    if (key.IsColumnNullsLast(i)) flags |= kKeyFlagNullsLast;
    out.columns.push_back(
        EncodedKeyColumn{.flags = flags, .encoded_value = std::move(encoded_val)});
  }
  return out;
}

absl::StatusOr<Key> DecodeKeyFromWal(const EncodedKey& encoded,
                                     const NamedTypeLookup& type_lookup) {
  if (encoded.kind == 1) {
    return Key::Infinity();
  }
  Key key;
  for (const auto& col : encoded.columns) {
    googlesql::Value val = DecodeValue(col.encoded_value, type_lookup);
    if (!val.is_valid()) {
      return absl::DataLossError("Failed to decode key column value from WAL");
    }
    key.AddColumn(std::move(val), (col.flags & kKeyFlagDescending) != 0,
                  (col.flags & kKeyFlagNullsLast) != 0);
  }
  if (encoded.kind == 2) {
    return key.ToPrefixLimit();
  }
  return key;
}

std::string SerializeWalBatch(const EncodedWalBatch& batch) {
  std::string out;
  AppendU8(&out, kRecordTypeCommitBatch);
  int64_t secs = 0;
  int32_t nanos = 0;
  if (batch.timestamp == absl::InfinitePast()) {
    secs = INT64_MIN;
    nanos = 0;
  } else if (batch.timestamp == absl::InfiniteFuture()) {
    secs = INT64_MAX;
    nanos = 0;
  } else {
    secs = absl::ToUnixSeconds(batch.timestamp);
    absl::Duration rem = batch.timestamp - absl::FromUnixSeconds(secs);
    nanos = static_cast<int32_t>(absl::ToInt64Nanoseconds(rem));
  }
  AppendI64LE(&out, secs);
  AppendU32LE(&out, static_cast<uint32_t>(nanos));
  AppendU32LE(&out, static_cast<uint32_t>(batch.ops.size()));
  for (const auto& op : batch.ops) {
    AppendU8(&out, static_cast<uint8_t>(op.kind));
    AppendBytes(&out, op.table_id);
    AppendEncodedKey(&out, op.key);
    if (op.kind == WalOpKind::kWrite) {
      AppendU32LE(&out, static_cast<uint32_t>(op.columns.size()));
      for (const auto& col : op.columns) {
        AppendBytes(&out, col.column_id);
        AppendBytes(&out, col.encoded_value);
      }
    } else if (op.kind == WalOpKind::kDeleteRange) {
      AppendU8(&out, op.start_type);
      AppendU8(&out, op.limit_type);
      AppendEncodedKey(&out, op.limit_key);
    }
  }
  return out;
}

absl::StatusOr<EncodedWalBatch> DeserializeWalBatch(absl::string_view payload) {
  ByteReader r(payload);
  uint8_t record_type = 0;
  GOOGLESQL_RETURN_IF_ERROR(r.ReadU8(&record_type));
  if (record_type != kRecordTypeCommitBatch) {
    return absl::DataLossError(
        absl::StrCat("Unknown WAL record type: ", static_cast<int>(record_type)));
  }
  int64_t secs = 0;
  uint32_t nanos_u = 0;
  GOOGLESQL_RETURN_IF_ERROR(r.ReadI64LE(&secs));
  GOOGLESQL_RETURN_IF_ERROR(r.ReadU32LE(&nanos_u));

  EncodedWalBatch batch;
  if (secs == INT64_MIN) {
    batch.timestamp = absl::InfinitePast();
  } else if (secs == INT64_MAX) {
    batch.timestamp = absl::InfiniteFuture();
  } else {
    batch.timestamp = absl::FromUnixSeconds(secs) +
                      absl::Nanoseconds(static_cast<int32_t>(nanos_u));
  }

  uint32_t num_ops = 0;
  GOOGLESQL_RETURN_IF_ERROR(r.ReadU32LE(&num_ops));
  batch.ops.resize(num_ops);
  for (uint32_t i = 0; i < num_ops; ++i) {
    uint8_t kind_u = 0;
    GOOGLESQL_RETURN_IF_ERROR(r.ReadU8(&kind_u));
    if (kind_u < 1 || kind_u > 3) {
      return absl::DataLossError("Invalid WAL op kind");
    }
    auto& op = batch.ops[i];
    op.kind = static_cast<WalOpKind>(kind_u);
    GOOGLESQL_RETURN_IF_ERROR(r.ReadBytes(&op.table_id));
    GOOGLESQL_RETURN_IF_ERROR(r.ReadEncodedKey(&op.key));
    if (op.kind == WalOpKind::kWrite) {
      uint32_t num_cols = 0;
      GOOGLESQL_RETURN_IF_ERROR(r.ReadU32LE(&num_cols));
      op.columns.resize(num_cols);
      for (uint32_t c = 0; c < num_cols; ++c) {
        GOOGLESQL_RETURN_IF_ERROR(r.ReadBytes(&op.columns[c].column_id));
        GOOGLESQL_RETURN_IF_ERROR(r.ReadBytes(&op.columns[c].encoded_value));
      }
    } else if (op.kind == WalOpKind::kDeleteRange) {
      GOOGLESQL_RETURN_IF_ERROR(r.ReadU8(&op.start_type));
      GOOGLESQL_RETURN_IF_ERROR(r.ReadU8(&op.limit_type));
      GOOGLESQL_RETURN_IF_ERROR(r.ReadEncodedKey(&op.limit_key));
    }
  }
  if (!r.AtEnd()) {
    return absl::DataLossError("Trailing bytes in WAL record");
  }
  return batch;
}

WalLog::WalLog(std::filesystem::path wal_dir, int fd, uint64_t current_seq,
               uint64_t total_bytes, uint64_t batch_count, bool fsync_on_write)
    : wal_dir_(std::move(wal_dir)),
      fd_(fd),
      current_seq_(current_seq),
      total_bytes_(total_bytes),
      batch_count_(batch_count),
      fsync_on_write_(fsync_on_write) {}

WalLog::~WalLog() { Close(); }

WalLog::WalLog(WalLog&& other) noexcept
    : wal_dir_(std::move(other.wal_dir_)),
      fd_(other.fd_),
      current_seq_(other.current_seq_),
      total_bytes_(other.total_bytes_),
      batch_count_(other.batch_count_),
      fsync_on_write_(other.fsync_on_write_) {
  other.fd_ = -1;
}

WalLog& WalLog::operator=(WalLog&& other) noexcept {
  if (this != &other) {
    Close();
    wal_dir_ = std::move(other.wal_dir_);
    fd_ = other.fd_;
    current_seq_ = other.current_seq_;
    total_bytes_ = other.total_bytes_;
    batch_count_ = other.batch_count_;
    fsync_on_write_ = other.fsync_on_write_;
    other.fd_ = -1;
  }
  return *this;
}

void WalLog::Close() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

absl::StatusOr<std::vector<std::filesystem::path>> WalLog::ListSegments(
    const std::filesystem::path& wal_dir) {
  std::vector<std::pair<uint64_t, std::filesystem::path>> numbered;
  std::error_code ec;
  if (!std::filesystem::exists(wal_dir, ec)) {
    return std::vector<std::filesystem::path>{};
  }
  for (const auto& entry : std::filesystem::directory_iterator(wal_dir, ec)) {
    if (ec) {
      return absl::InternalError(
          absl::StrCat("Failed to list WAL directory: ", ec.message()));
    }
    if (!entry.is_regular_file()) continue;
    uint64_t seq = 0;
    if (ParseSegmentSeq(entry.path().filename().string(), &seq)) {
      numbered.emplace_back(seq, entry.path());
    }
  }
  std::sort(numbered.begin(), numbered.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<std::filesystem::path> result;
  result.reserve(numbered.size());
  for (auto& p : numbered) {
    result.push_back(std::move(p.second));
  }
  return result;
}

absl::StatusOr<std::vector<EncodedWalBatch>> WalLog::ReadSegment(
    const std::filesystem::path& segment_path, uint64_t* file_bytes) {
  int fd = ::open(segment_path.c_str(), O_RDONLY);
  if (fd < 0) {
    return absl::InternalError(absl::StrCat(
        "Failed to open WAL segment ", segment_path.string(), ": ",
        std::strerror(errno)));
  }
  std::string content;
  char buf[65536];
  while (true) {
    ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n < 0) {
      if (errno == EINTR) continue;
      ::close(fd);
      return absl::InternalError(absl::StrCat(
          "Failed to read WAL segment ", segment_path.string(), ": ",
          std::strerror(errno)));
    }
    if (n == 0) break;
    content.append(buf, static_cast<size_t>(n));
  }
  ::close(fd);

  if (file_bytes != nullptr) {
    *file_bytes = content.size();
  }
  if (content.size() < sizeof(kMagic) ||
      std::memcmp(content.data(), kMagic, sizeof(kMagic)) != 0) {
    return absl::DataLossError(
        absl::StrCat("Invalid WAL magic header in ", segment_path.string()));
  }

  std::vector<EncodedWalBatch> batches;
  size_t pos = sizeof(kMagic);
  while (pos < content.size()) {
    if (pos + 8 > content.size()) {
      return absl::DataLossError(
          absl::StrCat("Truncated WAL frame header in ", segment_path.string()));
    }
    const auto* p = reinterpret_cast<const uint8_t*>(content.data() + pos);
    uint32_t payload_len = static_cast<uint32_t>(p[0]) |
                           (static_cast<uint32_t>(p[1]) << 8) |
                           (static_cast<uint32_t>(p[2]) << 16) |
                           (static_cast<uint32_t>(p[3]) << 24);
    uint32_t expected_crc = static_cast<uint32_t>(p[4]) |
                            (static_cast<uint32_t>(p[5]) << 8) |
                            (static_cast<uint32_t>(p[6]) << 16) |
                            (static_cast<uint32_t>(p[7]) << 24);
    pos += 8;
    if (pos + payload_len > content.size()) {
      return absl::DataLossError(
          absl::StrCat("Truncated WAL frame payload in ", segment_path.string()));
    }
    absl::string_view payload(content.data() + pos, payload_len);
    uint32_t actual_crc = crc32c::Crc32c(payload.data(), payload.size());
    if (actual_crc != expected_crc) {
      return absl::DataLossError(
          absl::StrCat("WAL CRC32C mismatch in ", segment_path.string()));
    }
    GOOGLESQL_ASSIGN_OR_RETURN(EncodedWalBatch batch,
                               DeserializeWalBatch(payload));
    batches.push_back(std::move(batch));
    pos += payload_len;
  }
  return batches;
}

absl::StatusOr<std::vector<EncodedWalBatch>> WalLog::ReadAll(
    const std::filesystem::path& wal_dir) {
  GOOGLESQL_ASSIGN_OR_RETURN(auto segments, ListSegments(wal_dir));
  std::vector<EncodedWalBatch> all;
  for (const auto& seg : segments) {
    GOOGLESQL_ASSIGN_OR_RETURN(auto batches, ReadSegment(seg, nullptr));
    for (auto& b : batches) {
      all.push_back(std::move(b));
    }
  }
  return all;
}

absl::Status WalLog::ValidateDirectory(const std::filesystem::path& wal_dir) {
  GOOGLESQL_ASSIGN_OR_RETURN(auto segments, ListSegments(wal_dir));
  for (const auto& seg : segments) {
    GOOGLESQL_RETURN_IF_ERROR(ReadSegment(seg, nullptr).status());
  }
  return absl::OkStatus();
}

absl::StatusOr<WalLog> WalLog::Open(const std::filesystem::path& wal_dir,
                                    bool fsync_on_write) {
  std::error_code ec;
  std::filesystem::create_directories(wal_dir, ec);
  if (ec) {
    return absl::InternalError(absl::StrCat(
        "Failed to create WAL directory ", wal_dir.string(), ": ", ec.message()));
  }
  GOOGLESQL_ASSIGN_OR_RETURN(auto segments, ListSegments(wal_dir));

  uint64_t total_bytes = 0;
  uint64_t batch_count = 0;
  uint64_t current_seq = 1;
  for (const auto& seg : segments) {
    uint64_t seg_bytes = 0;
    GOOGLESQL_ASSIGN_OR_RETURN(auto batches, ReadSegment(seg, &seg_bytes));
    total_bytes += seg_bytes;
    batch_count += batches.size();
    uint64_t seq = 1;
    if (ParseSegmentSeq(seg.filename().string(), &seq)) {
      current_seq = seq;
    }
  }

  std::filesystem::path active_path = wal_dir / SegmentFilename(current_seq);
  bool is_new = segments.empty();
  int fd = ::open(active_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
  if (fd < 0) {
    return absl::InternalError(absl::StrCat(
        "Failed to open active WAL segment ", active_path.string(), ": ",
        std::strerror(errno)));
  }
  if (is_new) {
    absl::Status st = WriteAll(fd, kMagic, sizeof(kMagic));
    if (!st.ok()) {
      ::close(fd);
      return st;
    }
    total_bytes = sizeof(kMagic);
    if (fsync_on_write) {
      st = SyncFile(fd);
      if (!st.ok()) {
        ::close(fd);
        return st;
      }
    }
  }
  return WalLog(wal_dir, fd, current_seq, total_bytes, batch_count,
                fsync_on_write);
}

absl::Status WalLog::Append(const EncodedWalBatch& batch) {
  if (fd_ < 0) {
    return absl::FailedPreconditionError("WAL is closed");
  }
  std::string payload = SerializeWalBatch(batch);
  std::string frame = FramePayload(payload);
  GOOGLESQL_RETURN_IF_ERROR(WriteAll(fd_, frame.data(), frame.size()));
  if (fsync_on_write_) {
    GOOGLESQL_RETURN_IF_ERROR(SyncFile(fd_));
  }
  total_bytes_ += frame.size();
  batch_count_ += 1;
  return absl::OkStatus();
}

absl::Status WalLog::ReplaceWithCompacted(
    const std::vector<EncodedWalBatch>& batches) {
  GOOGLESQL_ASSIGN_OR_RETURN(auto old_segments, ListSegments(wal_dir_));
  uint64_t next_seq = current_seq_ + 1;
  std::filesystem::path tmp_path =
      wal_dir_ / absl::StrCat(SegmentFilename(next_seq), ".tmp");
  std::filesystem::path final_path = wal_dir_ / SegmentFilename(next_seq);

  int new_fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (new_fd < 0) {
    return absl::InternalError(absl::StrCat(
        "Failed to create compacted WAL ", tmp_path.string(), ": ",
        std::strerror(errno)));
  }
  absl::Status st = WriteAll(new_fd, kMagic, sizeof(kMagic));
  uint64_t new_bytes = sizeof(kMagic);
  for (const auto& batch : batches) {
    if (!st.ok()) break;
    std::string payload = SerializeWalBatch(batch);
    std::string frame = FramePayload(payload);
    st = WriteAll(new_fd, frame.data(), frame.size());
    new_bytes += frame.size();
  }
  if (st.ok()) {
    st = SyncFile(new_fd);
  }
  ::close(new_fd);
  if (!st.ok()) {
    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);
    return st;
  }

  std::error_code ec;
  std::filesystem::rename(tmp_path, final_path, ec);
  if (ec) {
    std::filesystem::remove(tmp_path, ec);
    return absl::InternalError(
        absl::StrCat("Failed to rename compacted WAL: ", ec.message()));
  }
  GOOGLESQL_RETURN_IF_ERROR(SyncDirectory(wal_dir_));

  // Switch active fd to the new compacted segment.
  Close();
  int active_fd = ::open(final_path.c_str(), O_WRONLY | O_APPEND, 0644);
  if (active_fd < 0) {
    return absl::InternalError(absl::StrCat(
        "Failed to reopen compacted WAL ", final_path.string(), ": ",
        std::strerror(errno)));
  }
  fd_ = active_fd;
  current_seq_ = next_seq;
  total_bytes_ = new_bytes;
  batch_count_ = batches.size();

  // Remove superseded WAL segments.
  for (const auto& seg : old_segments) {
    if (seg != final_path) {
      std::filesystem::remove(seg, ec);
    }
  }
  return absl::OkStatus();
}

}  // namespace iceberg
}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
