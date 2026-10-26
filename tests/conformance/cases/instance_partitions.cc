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

#include "tests/conformance/cases/instance_partitions.h"

#include <memory>
#include <string>

#include "google/longrunning/operations.pb.h"
#include "google/spanner/admin/instance/v1/spanner_instance_admin.grpc.pb.h"
#include "google/spanner/admin/instance/v1/spanner_instance_admin.pb.h"
#include "google/cloud/common_options.h"
#include "google/cloud/grpc_options.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "grpcpp/client_context.h"
#include "grpcpp/create_channel.h"
#include "tests/conformance/common/environment.h"

namespace google {
namespace spanner {
namespace emulator {
namespace test {

namespace instance_api = ::google::spanner::admin::instance::v1;

// Creates `partition_id` in the test instance unless it already exists.
absl::Status CreateInstancePartition(const std::string& partition_id) {
  const ConformanceTestGlobals& globals = GetConformanceTestGlobals();
  std::shared_ptr<grpc::Channel> channel = grpc::CreateChannel(
      globals.connection_options->get<google::cloud::EndpointOption>(),
      globals.connection_options->get<google::cloud::GrpcCredentialOption>());
  std::unique_ptr<instance_api::InstanceAdmin::Stub> stub =
      instance_api::InstanceAdmin::NewStub(channel);

  instance_api::CreateInstancePartitionRequest request;
  request.set_parent(absl::StrCat("projects/", globals.project_id,
                                  "/instances/", globals.instance_id));
  request.set_instance_partition_id(partition_id);
  instance_api::InstancePartition* partition =
      request.mutable_instance_partition();
  partition->set_config(absl::StrCat("projects/", globals.project_id,
                                     "/instanceConfigs/emulator-config"));
  partition->set_display_name(partition_id);
  partition->set_node_count(1);

  grpc::ClientContext context;
  longrunning::Operation operation;
  grpc::Status status =
      stub->CreateInstancePartition(&context, request, &operation);
  if (status.error_code() == grpc::StatusCode::ALREADY_EXISTS) {
    return absl::OkStatus();
  }
  return absl::Status(static_cast<absl::StatusCode>(status.error_code()),
                      status.error_message());
}

}  // namespace test
}  // namespace emulator
}  // namespace spanner
}  // namespace google
