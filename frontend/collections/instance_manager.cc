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

#include "frontend/collections/instance_manager.h"

#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "google/spanner/admin/instance/v1/spanner_instance_admin.pb.h"
#include "absl/memory/memory.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock_interface.h"
#include "common/errors.h"
#include "frontend/common/labels.h"
#include "googlesql/base/status_macros.h"

namespace google {
namespace spanner {
namespace emulator {
namespace frontend {

namespace instance_api = ::google::spanner::admin::instance::v1;

absl::StatusOr<std::vector<std::shared_ptr<Instance>>>
InstanceManager::ListInstances(const std::string& project_uri) const {
  absl::ReaderMutexLock lock(mu_);
  std::vector<std::shared_ptr<Instance>> instances;
  // Find all instance that belongs to the project.
  auto itr = instances_.lower_bound(absl::StrCat(project_uri, "/"));
  while (itr != instances_.end()) {
    if (!absl::StartsWith(itr->first, project_uri)) {
      break;
    }

    instances.push_back(itr->second);
    ++itr;
  }
  return instances;
}

absl::StatusOr<std::shared_ptr<Instance>> InstanceManager::GetInstance(
    const std::string& instance_uri) const {
  absl::ReaderMutexLock lock(mu_);
  auto itr = instances_.find(instance_uri);
  if (itr == instances_.end()) {
    return error::InstanceNotFound(instance_uri);
  }
  return itr->second;
}

absl::StatusOr<std::shared_ptr<Instance>> InstanceManager::CreateInstance(
    const std::string& instance_uri,
    const instance_api::Instance& instance_proto) {
  const absl::Time now = absl::Clock::GetRealClock().TimeNow();
  return CreateInstance(instance_uri, instance_proto, now, now);
}

absl::StatusOr<std::shared_ptr<Instance>> InstanceManager::CreateInstance(
    const std::string& instance_uri,
    const instance_api::Instance& instance_proto, absl::Time create_time,
    absl::Time update_time) {
  absl::MutexLock lock(mu_);
  if (instance_proto.node_count() > 0 &&
      instance_proto.processing_units() > 0) {
    return error::InvalidCreateInstanceRequestUnitsNotBoth();
  }
  if (instance_proto.node_count() < 0 ||
      instance_proto.node_count() >
          std::numeric_limits<int32_t>::max() / 1000 ||
      instance_proto.processing_units() < 0) {
    return absl::InvalidArgumentError(
        "Node count or processing units is outside the valid range");
  }
  if (instance_proto.processing_units() > 0 &&
      instance_proto.processing_units() < 1000 &&
      instance_proto.processing_units() % 100 != 0) {
    return error::InvalidCreateInstanceRequestUnitsMultiple();
  }
  if (instance_proto.processing_units() > 1000 &&
      instance_proto.processing_units() % 1000 != 0) {
    return error::InvalidCreateInstanceRequestUnitsMultiple();
  }
  int32_t processing_units;
  if (instance_proto.node_count() > 0) {
    processing_units = instance_proto.node_count() * 1000;
  } else {
    processing_units = instance_proto.processing_units();
  }
  Labels labels(instance_proto.labels().begin(), instance_proto.labels().end());
  auto inserted = instances_.insert(
      {instance_uri,
       std::make_shared<Instance>(
           instance_uri, instance_proto.config(), instance_proto.display_name(),
           processing_units, labels, create_time, update_time)});
  if (!inserted.second) {
    return error::InstanceAlreadyExists(instance_uri);
  }
  return inserted.first->second;
}

void InstanceManager::DeleteInstance(const std::string& instance_uri) {
  absl::MutexLock lock(mu_);
  instances_.erase(instance_uri);
}

}  // namespace frontend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
