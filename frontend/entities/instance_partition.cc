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

#include "frontend/entities/instance_partition.h"

#include <cstdint>
#include <string>

#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock_interface.h"
#include "absl/time/time.h"
#include "frontend/converters/time.h"
#include "google/spanner/admin/instance/v1/spanner_instance_admin.pb.h"

namespace google {
namespace spanner {
namespace emulator {
namespace frontend {

namespace instance_api = ::google::spanner::admin::instance::v1;

InstancePartition::InstancePartition(const std::string& name,
                                     const std::string& config,
                                     const std::string& display_name,
                                     int32_t node_count,
                                     int32_t processing_units,
                                     absl::Clock* clock)
    : name_(name),
      config_(config),
      display_name_(display_name),
      node_count_(node_count),
      processing_units_(processing_units) {
  auto current_time = clock->TimeNow();
  create_time_ = current_time;
  update_time_ = current_time;
}

InstancePartition::InstancePartition(const std::string& name,
                                     const std::string& config,
                                     const std::string& display_name,
                                     int32_t node_count,
                                     int32_t processing_units,
                                     absl::Time create_time,
                                     absl::Time update_time)
    : name_(name),
      config_(config),
      display_name_(display_name),
      node_count_(node_count),
      processing_units_(processing_units),
      create_time_(create_time),
      update_time_(update_time) {}

namespace {

// FNV-1a over the length-prefixed fields. The digest has to be identical
// across processes (absl::Hash is seeded per process), so that an etag read
// before a restart still matches after it.
uint64_t FnvAppend(uint64_t hash, absl::string_view field) {
  const std::string prefixed = absl::StrCat(field.size(), ":", field);
  for (const unsigned char c : prefixed) {
    hash ^= c;
    hash *= 1099511628211ULL;
  }
  return hash;
}

}  // namespace

std::string InstancePartition::EtagLocked() const {
  uint64_t hash = 14695981039346656037ULL;
  hash = FnvAppend(hash, name_);
  hash = FnvAppend(hash, config_);
  hash = FnvAppend(hash, display_name_);
  hash = FnvAppend(hash, absl::StrCat(node_count_));
  hash = FnvAppend(hash, absl::StrCat(processing_units_));
  hash = FnvAppend(hash, absl::StrCat(absl::ToUnixNanos(create_time_)));
  hash = FnvAppend(hash, absl::StrCat(absl::ToUnixNanos(update_time_)));
  return absl::StrCat(absl::Hex(hash, absl::kZeroPad16));
}

std::string InstancePartition::Etag() const {
  absl::ReaderMutexLock lock(mu_);
  return EtagLocked();
}

void InstancePartition::ToProto(
    instance_api::InstancePartition* partition) const {
  absl::ReaderMutexLock lock(mu_);
  partition->Clear();
  partition->set_name(name_);
  partition->set_config(config_);
  partition->set_display_name(display_name_);
  if (node_count_ > 0) {
    partition->set_node_count(node_count_);
  } else {
    partition->set_processing_units(processing_units_);
  }
  partition->set_state(instance_api::InstancePartition::READY);
  partition->set_etag(EtagLocked());
  if (auto create_time = TimestampToProto(create_time_); create_time.ok()) {
    *partition->mutable_create_time() = *create_time;
  }
  if (auto update_time = TimestampToProto(update_time_); update_time.ok()) {
    *partition->mutable_update_time() = *update_time;
  }
}

void InstancePartition::UpdateDisplayName(const std::string& display_name,
                                          absl::Time update_time) {
  absl::MutexLock lock(mu_);
  display_name_ = display_name;
  update_time_ = update_time;
}

void InstancePartition::UpdateNodeCount(int32_t node_count,
                                        absl::Time update_time) {
  absl::MutexLock lock(mu_);
  node_count_ = node_count;
  processing_units_ = 0;
  update_time_ = update_time;
}

void InstancePartition::UpdateProcessingUnits(int32_t processing_units,
                                              absl::Time update_time) {
  absl::MutexLock lock(mu_);
  processing_units_ = processing_units;
  node_count_ = 0;
  update_time_ = update_time;
}

}  // namespace frontend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
