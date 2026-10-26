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

#ifndef THIRD_PARTY_CLOUD_SPANNER_EMULATOR_TESTS_CONFORMANCE_CASES_INSTANCE_PARTITIONS_H_
#define THIRD_PARTY_CLOUD_SPANNER_EMULATOR_TESTS_CONFORMANCE_CASES_INSTANCE_PARTITIONS_H_

#include <string>

#include "absl/status/status.h"

namespace google {
namespace spanner {
namespace emulator {
namespace test {

// Creates `partition_id` in the test instance unless it already exists.
// Placements must reference an instance partition of the database's instance.
absl::Status CreateInstancePartition(const std::string& partition_id);

}  // namespace test
}  // namespace emulator
}  // namespace spanner
}  // namespace google

#endif  // THIRD_PARTY_CLOUD_SPANNER_EMULATOR_TESTS_CONFORMANCE_CASES_INSTANCE_PARTITIONS_H_
