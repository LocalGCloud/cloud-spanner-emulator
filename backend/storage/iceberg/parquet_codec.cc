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

#include "backend/storage/iceberg/parquet_codec.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "googlesql/base/status_macros.h"
#include "snappy.h"
#include "zlib.h"
#include "zstd.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {
namespace iceberg {

namespace {

constexpr char kParquetMagic[4] = {'P', 'A', 'R', '1'};

// Parquet Thrift enum constants.
constexpr int32_t kRepetitionRequired = 0;
constexpr int32_t kRepetitionOptional = 1;
constexpr int32_t kRepetitionRepeated = 2;

constexpr int32_t kConvertedUtf8 = 0;
constexpr int32_t kConvertedList = 3;
constexpr int32_t kConvertedDate = 6;
constexpr int32_t kConvertedTimestampMicros = 10;
constexpr int32_t kConvertedJson = 22;

constexpr int32_t kCodecUncompressed = 0;
constexpr int32_t kCodecSnappy = 1;
constexpr int32_t kCodecGzip = 2;
constexpr int32_t kCodecZstd = 6;

constexpr int32_t kEncodingPlain = 0;
constexpr int32_t kEncodingPlainDictionary = 2;
constexpr int32_t kEncodingRle = 3;
constexpr int32_t kEncodingRleDictionary = 8;

constexpr int32_t kPageTypeDataPage = 0;
constexpr int32_t kPageTypeDictionaryPage = 2;
constexpr int32_t kPageTypeDataPageV2 = 3;

// ============================================================================
// Thrift Compact Protocol Writer
// ============================================================================

constexpr uint8_t kCTBoolTrue = 1;
constexpr uint8_t kCTBoolFalse = 2;
constexpr uint8_t kCTByte = 3;
constexpr uint8_t kCTI16 = 4;
constexpr uint8_t kCTI32 = 5;
constexpr uint8_t kCTI64 = 6;
constexpr uint8_t kCTDouble = 7;
constexpr uint8_t kCTBinary = 8;
constexpr uint8_t kCTList = 9;
constexpr uint8_t kCTSet = 10;
constexpr uint8_t kCTMap = 11;
constexpr uint8_t kCTStruct = 12;

void WriteUVarint(std::string* out, uint64_t v) {
  while (v >= 0x80) {
    out->push_back(static_cast<char>((v & 0x7F) | 0x80));
    v >>= 7;
  }
  out->push_back(static_cast<char>(v));
}

uint64_t ZigZagEncode(int64_t v) {
  return (static_cast<uint64_t>(v) << 1) ^ static_cast<uint64_t>(v >> 63);
}

int64_t ZigZagDecode(uint64_t u) {
  return static_cast<int64_t>((u >> 1) ^ (~(u & 1) + 1));
}

class CompactWriter {
 public:
  void BeginStruct() { last_field_stack_.push_back(0); }

  void EndStruct() {
    buf_.push_back(0);  // STOP field
    last_field_stack_.pop_back();
  }

  void WriteFieldHeader(int16_t field_id, uint8_t type_id) {
    int16_t& last = last_field_stack_.back();
    int16_t delta = field_id - last;
    if (delta > 0 && delta <= 15) {
      buf_.push_back(static_cast<char>((delta << 4) | (type_id & 0x0F)));
    } else {
      buf_.push_back(static_cast<char>(type_id & 0x0F));
      WriteUVarint(&buf_, ZigZagEncode(field_id));
    }
    last = field_id;
  }

  void WriteBoolField(int16_t field_id, bool value) {
    WriteFieldHeader(field_id, value ? kCTBoolTrue : kCTBoolFalse);
  }

  void WriteI32Field(int16_t field_id, int32_t value) {
    WriteFieldHeader(field_id, kCTI32);
    WriteUVarint(&buf_, ZigZagEncode(value));
  }

  void WriteI64Field(int16_t field_id, int64_t value) {
    WriteFieldHeader(field_id, kCTI64);
    WriteUVarint(&buf_, ZigZagEncode(value));
  }

  void WriteBinaryField(int16_t field_id, absl::string_view value) {
    WriteFieldHeader(field_id, kCTBinary);
    WriteUVarint(&buf_, value.size());
    buf_.append(value.data(), value.size());
  }

  void WriteListBegin(int16_t field_id, uint8_t elem_type, uint32_t size) {
    WriteFieldHeader(field_id, kCTList);
    if (size < 15) {
      buf_.push_back(static_cast<char>((size << 4) | (elem_type & 0x0F)));
    } else {
      buf_.push_back(static_cast<char>(0xF0 | (elem_type & 0x0F)));
      WriteUVarint(&buf_, size);
    }
  }

  void WriteRawI32(int32_t value) { WriteUVarint(&buf_, ZigZagEncode(value)); }

  void WriteRawBinary(absl::string_view value) {
    WriteUVarint(&buf_, value.size());
    buf_.append(value.data(), value.size());
  }

  void WriteStructFieldBegin(int16_t field_id) {
    WriteFieldHeader(field_id, kCTStruct);
    BeginStruct();
  }

  const std::string& data() const { return buf_; }

 private:
  std::string buf_;
  std::vector<int16_t> last_field_stack_;
};

// ============================================================================
// Thrift Compact Protocol Reader
// ============================================================================

class CompactReader {
 public:
  CompactReader(const char* data, size_t size) : data_(data), size_(size) {}

  size_t pos() const { return pos_; }

  absl::Status ReadByte(uint8_t* out) {
    if (pos_ >= size_) return absl::DataLossError("Truncated Thrift data");
    *out = static_cast<uint8_t>(data_[pos_++]);
    return absl::OkStatus();
  }

  absl::Status ReadUVarint(uint64_t* out) {
    uint64_t res = 0;
    int shift = 0;
    while (true) {
      uint8_t b = 0;
      GOOGLESQL_RETURN_IF_ERROR(ReadByte(&b));
      res |= static_cast<uint64_t>(b & 0x7F) << shift;
      if ((b & 0x80) == 0) break;
      shift += 7;
      if (shift >= 64) return absl::DataLossError("Thrift varint overflow");
    }
    *out = res;
    return absl::OkStatus();
  }

  absl::Status ReadI32(int32_t* out) {
    uint64_t u = 0;
    GOOGLESQL_RETURN_IF_ERROR(ReadUVarint(&u));
    *out = static_cast<int32_t>(ZigZagDecode(u));
    return absl::OkStatus();
  }

  absl::Status ReadI64(int64_t* out) {
    uint64_t u = 0;
    GOOGLESQL_RETURN_IF_ERROR(ReadUVarint(&u));
    *out = ZigZagDecode(u);
    return absl::OkStatus();
  }

  absl::Status ReadBinary(std::string* out) {
    uint64_t len = 0;
    GOOGLESQL_RETURN_IF_ERROR(ReadUVarint(&len));
    if (pos_ + len > size_) {
      return absl::DataLossError("Truncated Thrift binary");
    }
    out->assign(data_ + pos_, static_cast<size_t>(len));
    pos_ += static_cast<size_t>(len);
    return absl::OkStatus();
  }

  // Reads next field header inside a struct. Returns false on STOP (0x00).
  absl::StatusOr<bool> ReadFieldHeader(int16_t* last_field_id,
                                       int16_t* field_id, uint8_t* type_id) {
    uint8_t b = 0;
    GOOGLESQL_RETURN_IF_ERROR(ReadByte(&b));
    if (b == 0) return false;
    uint8_t delta = (b >> 4) & 0x0F;
    *type_id = b & 0x0F;
    if (delta == 0) {
      int32_t fid = 0;
      GOOGLESQL_RETURN_IF_ERROR(ReadI32(&fid));
      *field_id = static_cast<int16_t>(fid);
    } else {
      *field_id = static_cast<int16_t>(*last_field_id + delta);
    }
    *last_field_id = *field_id;
    return true;
  }

  absl::Status ReadListHeader(uint8_t* elem_type, uint32_t* size) {
    uint8_t b = 0;
    GOOGLESQL_RETURN_IF_ERROR(ReadByte(&b));
    *elem_type = b & 0x0F;
    uint8_t sz = (b >> 4) & 0x0F;
    if (sz == 15) {
      uint64_t u = 0;
      GOOGLESQL_RETURN_IF_ERROR(ReadUVarint(&u));
      *size = static_cast<uint32_t>(u);
    } else {
      *size = sz;
    }
    return absl::OkStatus();
  }

  absl::Status SkipValue(uint8_t type_id) {
    switch (type_id) {
      case kCTBoolTrue:
      case kCTBoolFalse:
        return absl::OkStatus();
      case kCTByte: {
        uint8_t dummy;
        return ReadByte(&dummy);
      }
      case kCTI16:
      case kCTI32:
      case kCTI64: {
        uint64_t dummy;
        return ReadUVarint(&dummy);
      }
      case kCTDouble: {
        if (pos_ + 8 > size_) return absl::DataLossError("Truncated double");
        pos_ += 8;
        return absl::OkStatus();
      }
      case kCTBinary: {
        std::string dummy;
        return ReadBinary(&dummy);
      }
      case kCTList:
      case kCTSet: {
        uint8_t elem_type = 0;
        uint32_t sz = 0;
        GOOGLESQL_RETURN_IF_ERROR(ReadListHeader(&elem_type, &sz));
        for (uint32_t i = 0; i < sz; ++i) {
          if (elem_type == kCTBoolTrue || elem_type == kCTBoolFalse) {
            uint8_t b;
            GOOGLESQL_RETURN_IF_ERROR(ReadByte(&b));
          } else {
            GOOGLESQL_RETURN_IF_ERROR(SkipValue(elem_type));
          }
        }
        return absl::OkStatus();
      }
      case kCTMap: {
        uint64_t sz = 0;
        GOOGLESQL_RETURN_IF_ERROR(ReadUVarint(&sz));
        if (sz == 0) return absl::OkStatus();
        uint8_t kv = 0;
        GOOGLESQL_RETURN_IF_ERROR(ReadByte(&kv));
        uint8_t ktype = (kv >> 4) & 0x0F;
        uint8_t vtype = kv & 0x0F;
        for (uint64_t i = 0; i < sz; ++i) {
          GOOGLESQL_RETURN_IF_ERROR(SkipValue(ktype));
          GOOGLESQL_RETURN_IF_ERROR(SkipValue(vtype));
        }
        return absl::OkStatus();
      }
      case kCTStruct: {
        int16_t last = 0;
        while (true) {
          int16_t fid = 0;
          uint8_t ftype = 0;
          GOOGLESQL_ASSIGN_OR_RETURN(bool has,
                                     ReadFieldHeader(&last, &fid, &ftype));
          if (!has) break;
          GOOGLESQL_RETURN_IF_ERROR(SkipValue(ftype));
        }
        return absl::OkStatus();
      }
      default:
        return absl::DataLossError(
            absl::StrCat("Unknown Thrift type id: ", static_cast<int>(type_id)));
    }
  }

 private:
  const char* data_;
  size_t size_;
  size_t pos_ = 0;
};

// ============================================================================
// Little-Endian & RLE Helpers
// ============================================================================

void AppendU32LE(std::string* out, uint32_t v) {
  char b[4] = {static_cast<char>(v & 0xFF), static_cast<char>((v >> 8) & 0xFF),
               static_cast<char>((v >> 16) & 0xFF),
               static_cast<char>((v >> 24) & 0xFF)};
  out->append(b, 4);
}

void AppendI32LE(std::string* out, int32_t v) {
  AppendU32LE(out, static_cast<uint32_t>(v));
}

void AppendI64LE(std::string* out, int64_t v) {
  uint64_t u = static_cast<uint64_t>(v);
  char b[8];
  for (int i = 0; i < 8; ++i) b[i] = static_cast<char>((u >> (i * 8)) & 0xFF);
  out->append(b, 8);
}

uint32_t ReadU32LE(const char* p) {
  const auto* u = reinterpret_cast<const uint8_t*>(p);
  return static_cast<uint32_t>(u[0]) | (static_cast<uint32_t>(u[1]) << 8) |
         (static_cast<uint32_t>(u[2]) << 16) |
         (static_cast<uint32_t>(u[3]) << 24);
}

int64_t ReadI64LE(const char* p) {
  const auto* u = reinterpret_cast<const uint8_t*>(p);
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(u[i]) << (i * 8);
  return static_cast<int64_t>(v);
}

int BitWidth(uint32_t max_val) {
  int bits = 0;
  while (max_val > 0) {
    max_val >>= 1;
    ++bits;
  }
  return bits;
}

// Encodes levels (1..8 bit width) using Parquet RLE runs with 4-byte length
// prefix (as required by DataPageV1).
std::string EncodeRleLevels(const std::vector<uint8_t>& levels, int bit_width) {
  if (bit_width == 0) return {};
  std::string body;
  size_t i = 0;
  while (i < levels.size()) {
    uint8_t val = levels[i];
    size_t j = i + 1;
    while (j < levels.size() && levels[j] == val) ++j;
    uint64_t run_len = j - i;
    WriteUVarint(&body, run_len << 1);  // LSB = 0 => RLE run
    body.push_back(static_cast<char>(val));  // bit_width <= 8 => 1 byte
    i = j;
  }
  std::string out;
  AppendU32LE(&out, static_cast<uint32_t>(body.size()));
  out.append(body);
  return out;
}

// Decodes Parquet RLE/bit-packed hybrid stream into `num_values` uint32s.
absl::Status DecodeRleHybrid(const char* data, size_t size, int bit_width,
                             size_t num_values, std::vector<uint32_t>* out) {
  out->clear();
  out->reserve(num_values);
  if (bit_width == 0) {
    out->assign(num_values, 0);
    return absl::OkStatus();
  }
  size_t pos = 0;
  const uint32_t mask = (bit_width == 32) ? 0xFFFFFFFFu : ((1u << bit_width) - 1u);
  const int byte_width = (bit_width + 7) / 8;

  while (out->size() < num_values) {
    if (pos >= size) {
      return absl::DataLossError("Truncated Parquet RLE stream");
    }
    uint64_t header = 0;
    int shift = 0;
    while (true) {
      if (pos >= size) return absl::DataLossError("Truncated RLE varint");
      uint8_t b = static_cast<uint8_t>(data[pos++]);
      header |= static_cast<uint64_t>(b & 0x7F) << shift;
      if ((b & 0x80) == 0) break;
      shift += 7;
    }
    if ((header & 1) == 0) {
      // RLE run
      uint64_t count = header >> 1;
      if (pos + byte_width > size) {
        return absl::DataLossError("Truncated RLE value");
      }
      uint32_t val = 0;
      for (int k = 0; k < byte_width; ++k) {
        val |= static_cast<uint32_t>(static_cast<uint8_t>(data[pos++])) << (k * 8);
      }
      val &= mask;
      size_t take = std::min<size_t>(count, num_values - out->size());
      out->insert(out->end(), take, val);
    } else {
      // Bit-packed run: (header >> 1) * 8 values
      uint64_t num_groups = header >> 1;
      uint64_t total_bits = num_groups * 8 * bit_width;
      size_t total_bytes = static_cast<size_t>((total_bits + 7) / 8);
      if (pos + total_bytes > size) {
        return absl::DataLossError("Truncated bit-packed RLE run");
      }
      uint64_t bit_offset = 0;
      uint64_t count = num_groups * 8;
      for (uint64_t i = 0; i < count && out->size() < num_values; ++i) {
        uint32_t val = 0;
        for (int b = 0; b < bit_width; ++b) {
          uint64_t bo = bit_offset + b;
          uint8_t byte = static_cast<uint8_t>(data[pos + (bo >> 3)]);
          if ((byte >> (bo & 7)) & 1) {
            val |= (1u << b);
          }
        }
        out->push_back(val);
        bit_offset += bit_width;
      }
      pos += total_bytes;
    }
  }
  return absl::OkStatus();
}

// Encodes non-null scalar values in Parquet PLAIN encoding.
void EncodePlainValues(ParquetPhysicalType ptype,
                       const std::vector<const ParquetCell*>& non_nulls,
                       std::string* out) {
  switch (ptype) {
    case ParquetPhysicalType::kBoolean: {
      uint8_t cur = 0;
      int bit = 0;
      for (const ParquetCell* c : non_nulls) {
        if (c->bool_val) cur |= (1u << bit);
        if (++bit == 8) {
          out->push_back(static_cast<char>(cur));
          cur = 0;
          bit = 0;
        }
      }
      if (bit > 0) out->push_back(static_cast<char>(cur));
      break;
    }
    case ParquetPhysicalType::kInt32: {
      for (const ParquetCell* c : non_nulls) AppendI32LE(out, c->int32_val);
      break;
    }
    case ParquetPhysicalType::kInt64: {
      for (const ParquetCell* c : non_nulls) AppendI64LE(out, c->int64_val);
      break;
    }
    case ParquetPhysicalType::kFloat: {
      for (const ParquetCell* c : non_nulls) {
        uint32_t u = 0;
        std::memcpy(&u, &c->float_val, 4);
        AppendU32LE(out, u);
      }
      break;
    }
    case ParquetPhysicalType::kDouble: {
      for (const ParquetCell* c : non_nulls) {
        uint64_t u = 0;
        std::memcpy(&u, &c->double_val, 8);
        AppendI64LE(out, static_cast<int64_t>(u));
      }
      break;
    }
    case ParquetPhysicalType::kByteArray: {
      for (const ParquetCell* c : non_nulls) {
        AppendU32LE(out, static_cast<uint32_t>(c->bytes_val.size()));
        out->append(c->bytes_val);
      }
      break;
    }
  }
}

absl::Status DecodePlainValues(ParquetPhysicalType ptype, const char* data,
                               size_t size, size_t count,
                               std::vector<ParquetCell>* out) {
  out->clear();
  out->reserve(count);
  size_t pos = 0;
  switch (ptype) {
    case ParquetPhysicalType::kBoolean: {
      size_t needed = (count + 7) / 8;
      if (needed > size) return absl::DataLossError("Truncated BOOL values");
      for (size_t i = 0; i < count; ++i) {
        bool v = ((static_cast<uint8_t>(data[i >> 3]) >> (i & 7)) & 1) != 0;
        out->push_back(ParquetCell::Bool(v));
      }
      return absl::OkStatus();
    }
    case ParquetPhysicalType::kInt32: {
      if (count * 4 > size) return absl::DataLossError("Truncated INT32 values");
      for (size_t i = 0; i < count; ++i) {
        out->push_back(
            ParquetCell::Int32(static_cast<int32_t>(ReadU32LE(data + i * 4))));
      }
      return absl::OkStatus();
    }
    case ParquetPhysicalType::kInt64: {
      if (count * 8 > size) return absl::DataLossError("Truncated INT64 values");
      for (size_t i = 0; i < count; ++i) {
        out->push_back(ParquetCell::Int64(ReadI64LE(data + i * 8)));
      }
      return absl::OkStatus();
    }
    case ParquetPhysicalType::kFloat: {
      if (count * 4 > size) return absl::DataLossError("Truncated FLOAT values");
      for (size_t i = 0; i < count; ++i) {
        uint32_t u = ReadU32LE(data + i * 4);
        float f = 0.0f;
        std::memcpy(&f, &u, 4);
        out->push_back(ParquetCell::Float(f));
      }
      return absl::OkStatus();
    }
    case ParquetPhysicalType::kDouble: {
      if (count * 8 > size) return absl::DataLossError("Truncated DOUBLE values");
      for (size_t i = 0; i < count; ++i) {
        int64_t u = ReadI64LE(data + i * 8);
        double d = 0.0;
        std::memcpy(&d, &u, 8);
        out->push_back(ParquetCell::Double(d));
      }
      return absl::OkStatus();
    }
    case ParquetPhysicalType::kByteArray: {
      for (size_t i = 0; i < count; ++i) {
        if (pos + 4 > size) {
          return absl::DataLossError("Truncated BYTE_ARRAY length");
        }
        uint32_t len = ReadU32LE(data + pos);
        pos += 4;
        if (pos + len > size) {
          return absl::DataLossError("Truncated BYTE_ARRAY payload");
        }
        out->push_back(ParquetCell::Bytes(std::string(data + pos, len)));
        pos += len;
      }
      return absl::OkStatus();
    }
  }
  return absl::UnimplementedError("Unsupported Parquet physical type");
}

absl::Status DecompressPage(int32_t codec, const char* data,
                            size_t compressed_size, size_t uncompressed_size,
                            std::string* out) {
  if (codec == kCodecUncompressed) {
    out->assign(data, compressed_size);
    return absl::OkStatus();
  }
  if (codec == kCodecSnappy) {
    if (!snappy::Uncompress(data, compressed_size, out)) {
      return absl::DataLossError("Snappy decompression failed");
    }
    return absl::OkStatus();
  }
  if (codec == kCodecZstd) {
    out->resize(uncompressed_size);
    size_t rc = ZSTD_decompress(out->data(), out->size(), data, compressed_size);
    if (ZSTD_isError(rc)) {
      return absl::DataLossError(
          absl::StrCat("Zstd decompression failed: ", ZSTD_getErrorName(rc)));
    }
    out->resize(rc);
    return absl::OkStatus();
  }
  if (codec == kCodecGzip) {
    z_stream strm{};
    if (inflateInit2(&strm, 16 + MAX_WBITS) != Z_OK) {
      return absl::InternalError("zlib inflateInit2 failed");
    }
    out->resize(uncompressed_size);
    strm.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data));
    strm.avail_in = static_cast<uInt>(compressed_size);
    strm.next_out = reinterpret_cast<Bytef*>(out->data());
    strm.avail_out = static_cast<uInt>(out->size());
    int ret = inflate(&strm, Z_FINISH);
    size_t produced = strm.total_out;
    inflateEnd(&strm);
    if (ret != Z_STREAM_END && ret != Z_OK) {
      return absl::DataLossError("Gzip decompression failed");
    }
    out->resize(produced);
    return absl::OkStatus();
  }
  return absl::UnimplementedError(
      absl::StrCat("Unsupported Parquet compression codec: ", codec));
}

void WriteLogicalType(CompactWriter* w, ParquetLogicalKind kind) {
  switch (kind) {
    case ParquetLogicalKind::kNone:
      return;
    case ParquetLogicalKind::kString:
      w->WriteStructFieldBegin(10);  // logicalType
      w->WriteStructFieldBegin(1);   // STRING
      w->EndStruct();
      w->EndStruct();
      return;
    case ParquetLogicalKind::kDate:
      w->WriteStructFieldBegin(10);
      w->WriteStructFieldBegin(6);   // DATE
      w->EndStruct();
      w->EndStruct();
      return;
    case ParquetLogicalKind::kTimestampMicros:
      w->WriteStructFieldBegin(10);
      w->WriteStructFieldBegin(8);   // TIMESTAMP
      w->WriteBoolField(1, true);    // isAdjustedToUTC
      w->WriteStructFieldBegin(2);   // unit
      w->WriteStructFieldBegin(2);   // MICROS
      w->EndStruct();
      w->EndStruct();
      w->EndStruct();
      w->EndStruct();
      return;
    case ParquetLogicalKind::kTimestampNanos:
      w->WriteStructFieldBegin(10);
      w->WriteStructFieldBegin(8);   // TIMESTAMP
      w->WriteBoolField(1, true);    // isAdjustedToUTC
      w->WriteStructFieldBegin(2);   // unit
      w->WriteStructFieldBegin(3);   // NANOS
      w->EndStruct();
      w->EndStruct();
      w->EndStruct();
      w->EndStruct();
      return;
    case ParquetLogicalKind::kJson:
      w->WriteStructFieldBegin(10);
      w->WriteStructFieldBegin(11);  // JSON
      w->EndStruct();
      w->EndStruct();
      return;
  }
}

void WriteConvertedType(CompactWriter* w, ParquetLogicalKind kind) {
  switch (kind) {
    case ParquetLogicalKind::kNone:
      return;
    case ParquetLogicalKind::kString:
      w->WriteI32Field(6, kConvertedUtf8);
      return;
    case ParquetLogicalKind::kDate:
      w->WriteI32Field(6, kConvertedDate);
      return;
    case ParquetLogicalKind::kTimestampMicros:
      w->WriteI32Field(6, kConvertedTimestampMicros);
      return;
    case ParquetLogicalKind::kTimestampNanos:
      // No legacy ConvertedType exists for NANOS; LogicalType carries it.
      return;
    case ParquetLogicalKind::kJson:
      w->WriteI32Field(6, kConvertedJson);
      return;
  }
}

}  // namespace

absl::StatusOr<ParquetWriteResult> WriteParquetFile(
    const std::filesystem::path& path,
    const std::vector<ParquetColumnSpec>& columns,
    const std::vector<std::vector<ParquetCell>>& rows,
    const std::vector<std::pair<std::string, std::string>>& kv_metadata) {
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
      return absl::InternalError(
          absl::StrCat("Failed to create Parquet parent dir: ", ec.message()));
    }
  }

  std::string file_buf;
  file_buf.append(kParquetMagic, 4);

  struct WrittenChunk {
    std::vector<std::string> path_in_schema;
    ParquetPhysicalType ptype;
    int32_t codec;
    int64_t num_values;
    int64_t null_count;
    int64_t data_page_offset;
    int64_t total_uncompressed_size;
    int64_t total_compressed_size;
  };

  std::vector<WrittenChunk> chunks;
  chunks.reserve(columns.size());
  ParquetWriteResult result;
  result.num_rows = static_cast<int64_t>(rows.size());

  int64_t row_group_uncompressed_bytes = 0;

  for (size_t col_idx = 0; col_idx < columns.size(); ++col_idx) {
    const auto& spec = columns[col_idx];
    std::vector<uint8_t> rep_levels;
    std::vector<uint8_t> def_levels;
    std::vector<const ParquetCell*> non_nulls;
    int64_t null_count = 0;
    int64_t total_values = 0;

    static const ParquetCell kNullCell = ParquetCell::Null();
    if (!spec.is_list) {
      // Optional scalar column (max_def = 1, max_rep = 0).
      for (const auto& row : rows) {
        const ParquetCell& cell =
            col_idx < row.size() ? row[col_idx] : kNullCell;
        ++total_values;
        if (spec.nullable) {
          if (cell.is_null) {
            def_levels.push_back(0);
            ++null_count;
          } else {
            def_levels.push_back(1);
            non_nulls.push_back(&cell);
          }
        } else {
          non_nulls.push_back(&cell);
        }
      }
    } else {
      // 3-level Parquet LIST: optional list -> repeated group "list" ->
      // optional leaf "element". max_rep = 1, max_def = 3.
      // def=0: list is NULL; def=1: list is empty; def=2: element is NULL;
      // def=3: element is non-NULL.
      for (const auto& row : rows) {
        const ParquetCell& cell =
            col_idx < row.size() ? row[col_idx] : kNullCell;
        if (cell.is_null) {
          rep_levels.push_back(0);
          def_levels.push_back(0);
          ++total_values;
          ++null_count;
        } else if (cell.list_elements.empty()) {
          rep_levels.push_back(0);
          def_levels.push_back(1);
          ++total_values;
        } else {
          for (size_t ei = 0; ei < cell.list_elements.size(); ++ei) {
            rep_levels.push_back(ei == 0 ? 0 : 1);
            const ParquetCell& elem = cell.list_elements[ei];
            if (elem.is_null) {
              def_levels.push_back(2);
              ++null_count;
            } else {
              def_levels.push_back(3);
              non_nulls.push_back(&elem);
            }
            ++total_values;
          }
        }
      }
    }

    std::string page_uncompressed;
    if (spec.is_list) {
      page_uncompressed.append(EncodeRleLevels(rep_levels, 1));
      page_uncompressed.append(EncodeRleLevels(def_levels, 2));
    } else if (spec.nullable) {
      page_uncompressed.append(EncodeRleLevels(def_levels, 1));
    }
    EncodePlainValues(spec.physical_type, non_nulls, &page_uncompressed);

    int32_t codec = kCodecUncompressed;
    std::string page_compressed;
    if (!page_uncompressed.empty()) {
      snappy::Compress(page_uncompressed.data(), page_uncompressed.size(),
                       &page_compressed);
      if (page_compressed.size() < page_uncompressed.size()) {
        codec = kCodecSnappy;
      } else {
        page_compressed = page_uncompressed;
        codec = kCodecUncompressed;
      }
    }

    // Write PageHeader
    CompactWriter ph;
    ph.BeginStruct();
    ph.WriteI32Field(1, kPageTypeDataPage);
    ph.WriteI32Field(2, static_cast<int32_t>(page_uncompressed.size()));
    ph.WriteI32Field(3, static_cast<int32_t>(page_compressed.size()));
    ph.WriteStructFieldBegin(5);  // data_page_header
    ph.WriteI32Field(1, static_cast<int32_t>(total_values));
    ph.WriteI32Field(2, kEncodingPlain);
    ph.WriteI32Field(3, kEncodingRle);
    ph.WriteI32Field(4, kEncodingRle);
    ph.EndStruct();
    ph.EndStruct();

    int64_t data_page_offset = static_cast<int64_t>(file_buf.size());
    file_buf.append(ph.data());
    file_buf.append(page_compressed);

    int64_t total_uncompressed =
        static_cast<int64_t>(ph.data().size() + page_uncompressed.size());
    int64_t total_compressed =
        static_cast<int64_t>(ph.data().size() + page_compressed.size());
    row_group_uncompressed_bytes += total_uncompressed;

    WrittenChunk chunk;
    if (spec.is_list) {
      chunk.path_in_schema = {spec.name, "list", "element"};
    } else {
      chunk.path_in_schema = {spec.name};
    }
    chunk.ptype = spec.physical_type;
    chunk.codec = codec;
    chunk.num_values = total_values;
    chunk.null_count = null_count;
    chunk.data_page_offset = data_page_offset;
    chunk.total_uncompressed_size = total_uncompressed;
    chunk.total_compressed_size = total_compressed;
    chunks.push_back(std::move(chunk));

    result.column_stats.push_back(ParquetColumnStats{
        .field_id = spec.field_id,
        .value_count = total_values,
        .null_count = null_count,
        .compressed_size = total_compressed,
    });
  }

  // Build FileMetaData footer
  CompactWriter fm;
  fm.BeginStruct();
  fm.WriteI32Field(1, 1);  // version = 1

  // Count total SchemaElements: 1 root + (1 per scalar, 3 per list)
  uint32_t schema_elem_count = 1;
  for (const auto& spec : columns) {
    schema_elem_count += spec.is_list ? 3 : 1;
  }
  fm.WriteListBegin(2, kCTStruct, schema_elem_count);
  // Root SchemaElement
  fm.BeginStruct();
  fm.WriteBinaryField(4, "schema");
  fm.WriteI32Field(5, static_cast<int32_t>(columns.size()));
  fm.EndStruct();

  for (const auto& spec : columns) {
    if (!spec.is_list) {
      fm.BeginStruct();
      fm.WriteI32Field(1, static_cast<int32_t>(spec.physical_type));
      fm.WriteI32Field(3,
                       spec.nullable ? kRepetitionOptional : kRepetitionRequired);
      fm.WriteBinaryField(4, spec.name);
      WriteConvertedType(&fm, spec.logical_kind);
      fm.WriteI32Field(9, spec.field_id);
      WriteLogicalType(&fm, spec.logical_kind);
      fm.EndStruct();
    } else {
      // 1) Outer optional LIST group
      fm.BeginStruct();
      fm.WriteI32Field(3,
                       spec.nullable ? kRepetitionOptional : kRepetitionRequired);
      fm.WriteBinaryField(4, spec.name);
      fm.WriteI32Field(5, 1);  // num_children = 1 ("list")
      fm.WriteI32Field(6, kConvertedList);
      fm.WriteI32Field(9, spec.field_id);
      fm.WriteStructFieldBegin(10);  // logicalType = LIST
      fm.WriteStructFieldBegin(3);
      fm.EndStruct();
      fm.EndStruct();
      fm.EndStruct();
      // 2) Repeated "list" group
      fm.BeginStruct();
      fm.WriteI32Field(3, kRepetitionRepeated);
      fm.WriteBinaryField(4, "list");
      fm.WriteI32Field(5, 1);  // num_children = 1 ("element")
      fm.EndStruct();
      // 3) Optional "element" leaf
      fm.BeginStruct();
      fm.WriteI32Field(1, static_cast<int32_t>(spec.physical_type));
      fm.WriteI32Field(3, kRepetitionOptional);
      fm.WriteBinaryField(4, "element");
      WriteConvertedType(&fm, spec.logical_kind);
      if (spec.element_field_id > 0) {
        fm.WriteI32Field(9, spec.element_field_id);
      }
      WriteLogicalType(&fm, spec.logical_kind);
      fm.EndStruct();
    }
  }

  fm.WriteI64Field(3, result.num_rows);

  // RowGroups (1 row group)
  fm.WriteListBegin(4, kCTStruct, 1);
  fm.BeginStruct();
  fm.WriteListBegin(1, kCTStruct, static_cast<uint32_t>(chunks.size()));
  for (const auto& c : chunks) {
    fm.BeginStruct();
    fm.WriteI64Field(2, c.data_page_offset);  // file_offset
    fm.WriteStructFieldBegin(3);              // meta_data
    fm.WriteI32Field(1, static_cast<int32_t>(c.ptype));
    fm.WriteListBegin(2, kCTI32, 2);
    fm.WriteRawI32(kEncodingPlain);
    fm.WriteRawI32(kEncodingRle);
    fm.WriteListBegin(3, kCTBinary,
                      static_cast<uint32_t>(c.path_in_schema.size()));
    for (const auto& p : c.path_in_schema) fm.WriteRawBinary(p);
    fm.WriteI32Field(4, c.codec);
    fm.WriteI64Field(5, c.num_values);
    fm.WriteI64Field(6, c.total_uncompressed_size);
    fm.WriteI64Field(7, c.total_compressed_size);
    fm.WriteI64Field(9, c.data_page_offset);
    fm.WriteStructFieldBegin(12);  // statistics
    fm.WriteI64Field(3, c.null_count);
    fm.EndStruct();
    fm.EndStruct();
    fm.EndStruct();
  }
  fm.WriteI64Field(2, row_group_uncompressed_bytes);
  fm.WriteI64Field(3, result.num_rows);
  fm.EndStruct();

  if (!kv_metadata.empty()) {
    fm.WriteListBegin(5, kCTStruct, static_cast<uint32_t>(kv_metadata.size()));
    for (const auto& kv : kv_metadata) {
      fm.BeginStruct();
      fm.WriteBinaryField(1, kv.first);
      fm.WriteBinaryField(2, kv.second);
      fm.EndStruct();
    }
  }
  fm.WriteBinaryField(6, "localcloud-spanner-emulator");
  fm.EndStruct();

  file_buf.append(fm.data());
  AppendU32LE(&file_buf, static_cast<uint32_t>(fm.data().size()));
  file_buf.append(kParquetMagic, 4);

  // Atomic write via .tmp + rename
  std::filesystem::path tmp_path = path;
  tmp_path += ".tmp";
  {
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      return absl::InternalError(
          absl::StrCat("Failed to open Parquet temp file ", tmp_path.string()));
    }
    ofs.write(file_buf.data(), static_cast<std::streamsize>(file_buf.size()));
    ofs.flush();
    if (!ofs.good()) {
      return absl::InternalError(
          absl::StrCat("Failed to write Parquet file ", tmp_path.string()));
    }
  }
  std::filesystem::rename(tmp_path, path, ec);
  if (ec) {
    std::filesystem::remove(tmp_path, ec);
    return absl::InternalError(
        absl::StrCat("Failed to rename Parquet file: ", ec.message()));
  }

  result.file_size_bytes = static_cast<int64_t>(file_buf.size());
  return result;
}

// ============================================================================
// Parquet Reader
// ============================================================================

namespace {

struct ParsedSchemaElem {
  std::optional<int32_t> type;
  int32_t repetition_type = kRepetitionOptional;
  std::string name;
  int32_t num_children = 0;
  std::optional<int32_t> converted_type;
  int32_t field_id = 0;
  ParquetLogicalKind logical_kind = ParquetLogicalKind::kNone;
  bool is_logical_list = false;
};

struct ParsedColumnChunk {
  int32_t type = 0;
  int32_t codec = kCodecUncompressed;
  int64_t num_values = 0;
  int64_t total_compressed_size = 0;
  int64_t data_page_offset = 0;
  std::optional<int64_t> dictionary_page_offset;
  std::vector<std::string> path_in_schema;
};

struct ParsedRowGroup {
  std::vector<ParsedColumnChunk> columns;
  int64_t num_rows = 0;
};

struct ParsedFileMeta {
  std::vector<ParsedSchemaElem> schema;
  int64_t num_rows = 0;
  std::vector<ParsedRowGroup> row_groups;
};

absl::Status ParseLogicalType(CompactReader* r, ParsedSchemaElem* elem) {
  int16_t last = 0;
  while (true) {
    int16_t fid = 0;
    uint8_t ftype = 0;
    GOOGLESQL_ASSIGN_OR_RETURN(bool has, r->ReadFieldHeader(&last, &fid, &ftype));
    if (!has) break;
    if (fid == 1) {
      elem->logical_kind = ParquetLogicalKind::kString;
      GOOGLESQL_RETURN_IF_ERROR(r->SkipValue(ftype));
    } else if (fid == 3) {
      elem->is_logical_list = true;
      GOOGLESQL_RETURN_IF_ERROR(r->SkipValue(ftype));
    } else if (fid == 6) {
      elem->logical_kind = ParquetLogicalKind::kDate;
      GOOGLESQL_RETURN_IF_ERROR(r->SkipValue(ftype));
    } else if (fid == 8 && ftype == kCTStruct) {
      // TIMESTAMP struct: field 2 is TimeUnit union (1=MILLIS, 2=MICROS, 3=NANOS)
      elem->logical_kind = ParquetLogicalKind::kTimestampMicros;
      int16_t tlast = 0;
      while (true) {
        int16_t tfid = 0;
        uint8_t tftype = 0;
        GOOGLESQL_ASSIGN_OR_RETURN(bool thas,
                                   r->ReadFieldHeader(&tlast, &tfid, &tftype));
        if (!thas) break;
        if (tfid == 2 && tftype == kCTStruct) {
          int16_t ulast = 0;
          while (true) {
            int16_t ufid = 0;
            uint8_t uftype = 0;
            GOOGLESQL_ASSIGN_OR_RETURN(
                bool uhas, r->ReadFieldHeader(&ulast, &ufid, &uftype));
            if (!uhas) break;
            if (ufid == 3) {
              elem->logical_kind = ParquetLogicalKind::kTimestampNanos;
            }
            GOOGLESQL_RETURN_IF_ERROR(r->SkipValue(uftype));
          }
        } else {
          GOOGLESQL_RETURN_IF_ERROR(r->SkipValue(tftype));
        }
      }
    } else if (fid == 11) {
      elem->logical_kind = ParquetLogicalKind::kJson;
      GOOGLESQL_RETURN_IF_ERROR(r->SkipValue(ftype));
    } else {
      GOOGLESQL_RETURN_IF_ERROR(r->SkipValue(ftype));
    }
  }
  return absl::OkStatus();
}

absl::Status ParseSchemaElement(CompactReader* r, ParsedSchemaElem* elem) {
  int16_t last = 0;
  while (true) {
    int16_t fid = 0;
    uint8_t ftype = 0;
    GOOGLESQL_ASSIGN_OR_RETURN(bool has, r->ReadFieldHeader(&last, &fid, &ftype));
    if (!has) break;
    if (fid == 1 && ftype == kCTI32) {
      int32_t v = 0;
      GOOGLESQL_RETURN_IF_ERROR(r->ReadI32(&v));
      elem->type = v;
    } else if (fid == 3 && ftype == kCTI32) {
      GOOGLESQL_RETURN_IF_ERROR(r->ReadI32(&elem->repetition_type));
    } else if (fid == 4 && ftype == kCTBinary) {
      GOOGLESQL_RETURN_IF_ERROR(r->ReadBinary(&elem->name));
    } else if (fid == 5 && ftype == kCTI32) {
      GOOGLESQL_RETURN_IF_ERROR(r->ReadI32(&elem->num_children));
    } else if (fid == 6 && ftype == kCTI32) {
      int32_t v = 0;
      GOOGLESQL_RETURN_IF_ERROR(r->ReadI32(&v));
      elem->converted_type = v;
    } else if (fid == 9 && ftype == kCTI32) {
      GOOGLESQL_RETURN_IF_ERROR(r->ReadI32(&elem->field_id));
    } else if (fid == 10 && ftype == kCTStruct) {
      GOOGLESQL_RETURN_IF_ERROR(ParseLogicalType(r, elem));
    } else {
      GOOGLESQL_RETURN_IF_ERROR(r->SkipValue(ftype));
    }
  }
  if (elem->logical_kind == ParquetLogicalKind::kNone &&
      elem->converted_type.has_value()) {
    switch (*elem->converted_type) {
      case kConvertedUtf8:
        elem->logical_kind = ParquetLogicalKind::kString;
        break;
      case kConvertedDate:
        elem->logical_kind = ParquetLogicalKind::kDate;
        break;
      case kConvertedTimestampMicros:
        elem->logical_kind = ParquetLogicalKind::kTimestampMicros;
        break;
      case kConvertedJson:
        elem->logical_kind = ParquetLogicalKind::kJson;
        break;
      case kConvertedList:
        elem->is_logical_list = true;
        break;
      default:
        break;
    }
  }
  return absl::OkStatus();
}

absl::Status ParseColumnMetaData(CompactReader* r, ParsedColumnChunk* c) {
  int16_t last = 0;
  while (true) {
    int16_t fid = 0;
    uint8_t ftype = 0;
    GOOGLESQL_ASSIGN_OR_RETURN(bool has, r->ReadFieldHeader(&last, &fid, &ftype));
    if (!has) break;
    if (fid == 1 && ftype == kCTI32) {
      GOOGLESQL_RETURN_IF_ERROR(r->ReadI32(&c->type));
    } else if (fid == 3 && ftype == kCTList) {
      uint8_t et = 0;
      uint32_t sz = 0;
      GOOGLESQL_RETURN_IF_ERROR(r->ReadListHeader(&et, &sz));
      c->path_in_schema.resize(sz);
      for (uint32_t i = 0; i < sz; ++i) {
        GOOGLESQL_RETURN_IF_ERROR(r->ReadBinary(&c->path_in_schema[i]));
      }
    } else if (fid == 4 && ftype == kCTI32) {
      GOOGLESQL_RETURN_IF_ERROR(r->ReadI32(&c->codec));
    } else if (fid == 5 && ftype == kCTI64) {
      GOOGLESQL_RETURN_IF_ERROR(r->ReadI64(&c->num_values));
    } else if (fid == 7 && ftype == kCTI64) {
      GOOGLESQL_RETURN_IF_ERROR(r->ReadI64(&c->total_compressed_size));
    } else if (fid == 9 && ftype == kCTI64) {
      GOOGLESQL_RETURN_IF_ERROR(r->ReadI64(&c->data_page_offset));
    } else if (fid == 11 && ftype == kCTI64) {
      int64_t off = 0;
      GOOGLESQL_RETURN_IF_ERROR(r->ReadI64(&off));
      c->dictionary_page_offset = off;
    } else {
      GOOGLESQL_RETURN_IF_ERROR(r->SkipValue(ftype));
    }
  }
  return absl::OkStatus();
}

absl::Status ParseColumnChunk(CompactReader* r, ParsedColumnChunk* c) {
  int16_t last = 0;
  while (true) {
    int16_t fid = 0;
    uint8_t ftype = 0;
    GOOGLESQL_ASSIGN_OR_RETURN(bool has, r->ReadFieldHeader(&last, &fid, &ftype));
    if (!has) break;
    if (fid == 3 && ftype == kCTStruct) {
      GOOGLESQL_RETURN_IF_ERROR(ParseColumnMetaData(r, c));
    } else {
      GOOGLESQL_RETURN_IF_ERROR(r->SkipValue(ftype));
    }
  }
  return absl::OkStatus();
}

absl::Status ParseRowGroup(CompactReader* r, ParsedRowGroup* rg) {
  int16_t last = 0;
  while (true) {
    int16_t fid = 0;
    uint8_t ftype = 0;
    GOOGLESQL_ASSIGN_OR_RETURN(bool has, r->ReadFieldHeader(&last, &fid, &ftype));
    if (!has) break;
    if (fid == 1 && ftype == kCTList) {
      uint8_t et = 0;
      uint32_t sz = 0;
      GOOGLESQL_RETURN_IF_ERROR(r->ReadListHeader(&et, &sz));
      rg->columns.resize(sz);
      for (uint32_t i = 0; i < sz; ++i) {
        GOOGLESQL_RETURN_IF_ERROR(ParseColumnChunk(r, &rg->columns[i]));
      }
    } else if (fid == 3 && ftype == kCTI64) {
      GOOGLESQL_RETURN_IF_ERROR(r->ReadI64(&rg->num_rows));
    } else {
      GOOGLESQL_RETURN_IF_ERROR(r->SkipValue(ftype));
    }
  }
  return absl::OkStatus();
}

absl::Status ParseFileMetaData(CompactReader* r, ParsedFileMeta* meta) {
  int16_t last = 0;
  while (true) {
    int16_t fid = 0;
    uint8_t ftype = 0;
    GOOGLESQL_ASSIGN_OR_RETURN(bool has, r->ReadFieldHeader(&last, &fid, &ftype));
    if (!has) break;
    if (fid == 2 && ftype == kCTList) {
      uint8_t et = 0;
      uint32_t sz = 0;
      GOOGLESQL_RETURN_IF_ERROR(r->ReadListHeader(&et, &sz));
      meta->schema.resize(sz);
      for (uint32_t i = 0; i < sz; ++i) {
        GOOGLESQL_RETURN_IF_ERROR(ParseSchemaElement(r, &meta->schema[i]));
      }
    } else if (fid == 3 && ftype == kCTI64) {
      GOOGLESQL_RETURN_IF_ERROR(r->ReadI64(&meta->num_rows));
    } else if (fid == 4 && ftype == kCTList) {
      uint8_t et = 0;
      uint32_t sz = 0;
      GOOGLESQL_RETURN_IF_ERROR(r->ReadListHeader(&et, &sz));
      meta->row_groups.resize(sz);
      for (uint32_t i = 0; i < sz; ++i) {
        GOOGLESQL_RETURN_IF_ERROR(ParseRowGroup(r, &meta->row_groups[i]));
      }
    } else {
      GOOGLESQL_RETURN_IF_ERROR(r->SkipValue(ftype));
    }
  }
  return absl::OkStatus();
}

struct ParsedPageHeader {
  int32_t type = 0;
  int32_t uncompressed_size = 0;
  int32_t compressed_size = 0;
  int32_t num_values = 0;
  int32_t encoding = 0;
  int32_t def_levels_byte_len = 0;
  int32_t rep_levels_byte_len = 0;
  bool v2_is_compressed = true;
};

absl::Status ParsePageHeader(CompactReader* r, ParsedPageHeader* ph) {
  int16_t last = 0;
  while (true) {
    int16_t fid = 0;
    uint8_t ftype = 0;
    GOOGLESQL_ASSIGN_OR_RETURN(bool has, r->ReadFieldHeader(&last, &fid, &ftype));
    if (!has) break;
    if (fid == 1 && ftype == kCTI32) {
      GOOGLESQL_RETURN_IF_ERROR(r->ReadI32(&ph->type));
    } else if (fid == 2 && ftype == kCTI32) {
      GOOGLESQL_RETURN_IF_ERROR(r->ReadI32(&ph->uncompressed_size));
    } else if (fid == 3 && ftype == kCTI32) {
      GOOGLESQL_RETURN_IF_ERROR(r->ReadI32(&ph->compressed_size));
    } else if ((fid == 5 || fid == 7) && ftype == kCTStruct) {
      // DataPageHeader (5) or DictionaryPageHeader (7)
      int16_t slast = 0;
      while (true) {
        int16_t sfid = 0;
        uint8_t sftype = 0;
        GOOGLESQL_ASSIGN_OR_RETURN(bool shas,
                                   r->ReadFieldHeader(&slast, &sfid, &sftype));
        if (!shas) break;
        if (sfid == 1 && sftype == kCTI32) {
          GOOGLESQL_RETURN_IF_ERROR(r->ReadI32(&ph->num_values));
        } else if (sfid == 2 && sftype == kCTI32) {
          GOOGLESQL_RETURN_IF_ERROR(r->ReadI32(&ph->encoding));
        } else {
          GOOGLESQL_RETURN_IF_ERROR(r->SkipValue(sftype));
        }
      }
    } else if (fid == 8 && ftype == kCTStruct) {
      // DataPageHeaderV2
      int16_t slast = 0;
      while (true) {
        int16_t sfid = 0;
        uint8_t sftype = 0;
        GOOGLESQL_ASSIGN_OR_RETURN(bool shas,
                                   r->ReadFieldHeader(&slast, &sfid, &sftype));
        if (!shas) break;
        if (sfid == 1 && sftype == kCTI32) {
          GOOGLESQL_RETURN_IF_ERROR(r->ReadI32(&ph->num_values));
        } else if (sfid == 4 && sftype == kCTI32) {
          GOOGLESQL_RETURN_IF_ERROR(r->ReadI32(&ph->encoding));
        } else if (sfid == 5 && sftype == kCTI32) {
          GOOGLESQL_RETURN_IF_ERROR(r->ReadI32(&ph->def_levels_byte_len));
        } else if (sfid == 6 && sftype == kCTI32) {
          GOOGLESQL_RETURN_IF_ERROR(r->ReadI32(&ph->rep_levels_byte_len));
        } else if (sfid == 7 &&
                   (sftype == kCTBoolTrue || sftype == kCTBoolFalse)) {
          ph->v2_is_compressed = (sftype == kCTBoolTrue);
        } else {
          GOOGLESQL_RETURN_IF_ERROR(r->SkipValue(sftype));
        }
      }
    } else {
      GOOGLESQL_RETURN_IF_ERROR(r->SkipValue(ftype));
    }
  }
  return absl::OkStatus();
}

}  // namespace

absl::StatusOr<ParquetTableData> ReadParquetFile(
    const std::filesystem::path& path) {
  std::ifstream ifs(path, std::ios::binary | std::ios::ate);
  if (!ifs.is_open()) {
    return absl::NotFoundError(
        absl::StrCat("Cannot open Parquet file: ", path.string()));
  }
  std::streamsize fsize = ifs.tellg();
  if (fsize < 12) {
    return absl::DataLossError("Parquet file too small");
  }
  std::string file_data(static_cast<size_t>(fsize), '\0');
  ifs.seekg(0);
  ifs.read(file_data.data(), fsize);
  if (!ifs.good()) {
    return absl::InternalError("Failed to read Parquet file");
  }
  if (std::memcmp(file_data.data(), kParquetMagic, 4) != 0 ||
      std::memcmp(file_data.data() + fsize - 4, kParquetMagic, 4) != 0) {
    return absl::DataLossError("Invalid Parquet magic header/footer");
  }
  uint32_t footer_len = ReadU32LE(file_data.data() + fsize - 8);
  if (footer_len + 12 > static_cast<size_t>(fsize)) {
    return absl::DataLossError("Invalid Parquet footer length");
  }

  CompactReader fm_reader(file_data.data() + fsize - 8 - footer_len, footer_len);
  ParsedFileMeta meta;
  GOOGLESQL_RETURN_IF_ERROR(ParseFileMetaData(&fm_reader, &meta));
  if (meta.schema.empty()) {
    return absl::DataLossError("Parquet schema is empty");
  }

  // Reconstruct top-level ParquetColumnSpecs (scalar or 3-level LIST).
  ParquetTableData result;
  size_t idx = 1;  // skip root
  while (idx < meta.schema.size()) {
    const auto& elem = meta.schema[idx];
    if (elem.type.has_value()) {
      ParquetColumnSpec spec;
      spec.name = elem.name;
      spec.field_id = elem.field_id;
      spec.physical_type = static_cast<ParquetPhysicalType>(*elem.type);
      spec.logical_kind = elem.logical_kind;
      spec.nullable = (elem.repetition_type != kRepetitionRequired);
      spec.is_list = false;
      result.columns.push_back(std::move(spec));
      ++idx;
    } else if (elem.is_logical_list && idx + 2 < meta.schema.size() &&
               meta.schema[idx + 2].type.has_value()) {
      const auto& leaf = meta.schema[idx + 2];
      ParquetColumnSpec spec;
      spec.name = elem.name;
      spec.field_id = elem.field_id;
      spec.element_field_id = leaf.field_id;
      spec.physical_type = static_cast<ParquetPhysicalType>(*leaf.type);
      spec.logical_kind = leaf.logical_kind;
      spec.nullable = (elem.repetition_type != kRepetitionRequired);
      spec.is_list = true;
      result.columns.push_back(std::move(spec));
      idx += 3;
    } else {
      return absl::UnimplementedError(
          absl::StrCat("Unsupported nested Parquet group column: ", elem.name));
    }
  }

  result.rows.reserve(static_cast<size_t>(meta.num_rows));
  for (const auto& rg : meta.row_groups) {
    if (rg.columns.size() != result.columns.size()) {
      return absl::DataLossError(
          "Parquet row group column count mismatch with schema");
    }
    size_t base_row = result.rows.size();
    result.rows.resize(base_row + static_cast<size_t>(rg.num_rows),
                       std::vector<ParquetCell>(result.columns.size()));

    for (size_t col_idx = 0; col_idx < result.columns.size(); ++col_idx) {
      const auto& spec = result.columns[col_idx];
      const auto& chunk = rg.columns[col_idx];
      int64_t start_off = chunk.dictionary_page_offset.has_value()
                              ? std::min(*chunk.dictionary_page_offset,
                                         chunk.data_page_offset)
                              : chunk.data_page_offset;
      int64_t end_off = start_off + chunk.total_compressed_size;
      if (start_off < 4 || end_off > fsize - 8) {
        return absl::DataLossError("Parquet column chunk out of bounds");
      }

      std::vector<ParquetCell> dictionary;
      std::vector<uint32_t> all_reps;
      std::vector<uint32_t> all_defs;
      std::vector<ParquetCell> all_non_nulls;

      size_t pos = static_cast<size_t>(start_off);
      int64_t values_read = 0;
      while (pos < static_cast<size_t>(end_off) &&
             values_read < chunk.num_values) {
        CompactReader pr(file_data.data() + pos,
                         static_cast<size_t>(end_off) - pos);
        ParsedPageHeader ph;
        GOOGLESQL_RETURN_IF_ERROR(ParsePageHeader(&pr, &ph));
        pos += pr.pos();
        if (pos + static_cast<size_t>(ph.compressed_size) >
            static_cast<size_t>(end_off)) {
          return absl::DataLossError("Parquet page exceeds column chunk");
        }
        const char* page_ptr = file_data.data() + pos;
        pos += static_cast<size_t>(ph.compressed_size);

        if (ph.type == kPageTypeDictionaryPage) {
          std::string uncomp;
          GOOGLESQL_RETURN_IF_ERROR(
              DecompressPage(chunk.codec, page_ptr, ph.compressed_size,
                             ph.uncompressed_size, &uncomp));
          GOOGLESQL_RETURN_IF_ERROR(DecodePlainValues(
              spec.physical_type, uncomp.data(), uncomp.size(), ph.num_values,
              &dictionary));
          continue;
        }

        if (ph.type != kPageTypeDataPage && ph.type != kPageTypeDataPageV2) {
          continue;
        }

        std::string page_buf;
        size_t data_offset = 0;
        std::vector<uint32_t> reps;
        std::vector<uint32_t> defs;
        const int max_rep = spec.is_list ? 1 : 0;
        const int max_def = spec.is_list ? 3 : (spec.nullable ? 1 : 0);

        if (ph.type == kPageTypeDataPage) {
          GOOGLESQL_RETURN_IF_ERROR(
              DecompressPage(chunk.codec, page_ptr, ph.compressed_size,
                             ph.uncompressed_size, &page_buf));
          if (max_rep > 0) {
            if (data_offset + 4 > page_buf.size()) {
              return absl::DataLossError("Truncated rep level length");
            }
            uint32_t rlen = ReadU32LE(page_buf.data() + data_offset);
            data_offset += 4;
            if (data_offset + rlen > page_buf.size()) {
              return absl::DataLossError("Truncated rep levels");
            }
            GOOGLESQL_RETURN_IF_ERROR(DecodeRleHybrid(
                page_buf.data() + data_offset, rlen, BitWidth(max_rep),
                ph.num_values, &reps));
            data_offset += rlen;
          }
          if (max_def > 0) {
            if (data_offset + 4 > page_buf.size()) {
              return absl::DataLossError("Truncated def level length");
            }
            uint32_t dlen = ReadU32LE(page_buf.data() + data_offset);
            data_offset += 4;
            if (data_offset + dlen > page_buf.size()) {
              return absl::DataLossError("Truncated def levels");
            }
            GOOGLESQL_RETURN_IF_ERROR(DecodeRleHybrid(
                page_buf.data() + data_offset, dlen, BitWidth(max_def),
                ph.num_values, &defs));
            data_offset += dlen;
          }
        } else {
          // DataPageV2: levels are uncompressed at start of page_ptr
          size_t level_off = 0;
          if (ph.rep_levels_byte_len > 0) {
            GOOGLESQL_RETURN_IF_ERROR(DecodeRleHybrid(
                page_ptr + level_off, ph.rep_levels_byte_len, BitWidth(max_rep),
                ph.num_values, &reps));
            level_off += ph.rep_levels_byte_len;
          }
          if (ph.def_levels_byte_len > 0) {
            GOOGLESQL_RETURN_IF_ERROR(DecodeRleHybrid(
                page_ptr + level_off, ph.def_levels_byte_len, BitWidth(max_def),
                ph.num_values, &defs));
            level_off += ph.def_levels_byte_len;
          }
          int32_t eff_codec = ph.v2_is_compressed ? chunk.codec : kCodecUncompressed;
          GOOGLESQL_RETURN_IF_ERROR(DecompressPage(
              eff_codec, page_ptr + level_off, ph.compressed_size - level_off,
              ph.uncompressed_size - level_off, &page_buf));
          data_offset = 0;
        }

        size_t non_null_count = 0;
        if (max_def == 0) {
          non_null_count = static_cast<size_t>(ph.num_values);
        } else {
          for (uint32_t d : defs) {
            if (static_cast<int>(d) == max_def) ++non_null_count;
          }
        }

        std::vector<ParquetCell> page_vals;
        if (ph.encoding == kEncodingPlain) {
          GOOGLESQL_RETURN_IF_ERROR(DecodePlainValues(
              spec.physical_type, page_buf.data() + data_offset,
              page_buf.size() - data_offset, non_null_count, &page_vals));
        } else if (ph.encoding == kEncodingRleDictionary ||
                   ph.encoding == kEncodingPlainDictionary) {
          if (non_null_count > 0) {
            if (data_offset >= page_buf.size()) {
              return absl::DataLossError("Truncated dictionary bit width");
            }
            int bw = static_cast<uint8_t>(page_buf[data_offset++]);
            std::vector<uint32_t> indices;
            GOOGLESQL_RETURN_IF_ERROR(DecodeRleHybrid(
                page_buf.data() + data_offset, page_buf.size() - data_offset,
                bw, non_null_count, &indices));
            page_vals.reserve(non_null_count);
            for (uint32_t dict_idx : indices) {
              if (dict_idx >= dictionary.size()) {
                return absl::DataLossError("Dictionary index out of range");
              }
              page_vals.push_back(dictionary[dict_idx]);
            }
          }
        } else {
          return absl::UnimplementedError(
              absl::StrCat("Unsupported Parquet encoding: ", ph.encoding));
        }

        all_reps.insert(all_reps.end(), reps.begin(), reps.end());
        all_defs.insert(all_defs.end(), defs.begin(), defs.end());
        for (auto& v : page_vals) all_non_nulls.push_back(std::move(v));
        values_read += ph.num_values;
      }

      // Assemble column cells into result.rows
      size_t val_i = 0;
      if (!spec.is_list) {
        for (int64_t r = 0; r < rg.num_rows; ++r) {
          if (!spec.nullable) {
            if (val_i >= all_non_nulls.size()) {
              return absl::DataLossError("Missing non-null Parquet value");
            }
            result.rows[base_row + r][col_idx] = std::move(all_non_nulls[val_i++]);
          } else {
            if (static_cast<size_t>(r) >= all_defs.size()) {
              return absl::DataLossError("Missing Parquet def level");
            }
            if (all_defs[r] == 0) {
              result.rows[base_row + r][col_idx] = ParquetCell::Null();
            } else {
              if (val_i >= all_non_nulls.size()) {
                return absl::DataLossError("Missing Parquet value");
              }
              result.rows[base_row + r][col_idx] =
                  std::move(all_non_nulls[val_i++]);
            }
          }
        }
      } else {
        // Reassemble 3-level LIST column using rep/def levels.
        int64_t cur_row = -1;
        for (size_t i = 0; i < all_defs.size(); ++i) {
          uint32_t rep = all_reps[i];
          uint32_t def = all_defs[i];
          if (rep == 0) {
            ++cur_row;
            if (cur_row >= rg.num_rows) break;
            if (def == 0) {
              result.rows[base_row + cur_row][col_idx] = ParquetCell::Null();
            } else {
              result.rows[base_row + cur_row][col_idx] = ParquetCell::List({});
            }
          }
          if (cur_row < 0 || cur_row >= rg.num_rows) break;
          if (def == 2) {
            result.rows[base_row + cur_row][col_idx].list_elements.push_back(
                ParquetCell::Null());
          } else if (def == 3) {
            if (val_i >= all_non_nulls.size()) {
              return absl::DataLossError("Missing Parquet list element");
            }
            result.rows[base_row + cur_row][col_idx].list_elements.push_back(
                std::move(all_non_nulls[val_i++]));
          }
        }
      }
    }
  }

  return result;
}

}  // namespace iceberg
}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
