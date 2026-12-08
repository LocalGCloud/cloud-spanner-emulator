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

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "frontend/common/uris.h"
#include "gmock/gmock.h"
#include "google/longrunning/operations.pb.h"
#include "google/protobuf/empty.pb.h"
#include "google/spanner/admin/database/v1/spanner_database_admin.pb.h"
#include "google/spanner/admin/instance/v1/spanner_instance_admin.pb.h"
#include "googlesql/base/status_macros.h"
#include "googlesql/base/testing/status_matchers.h"
#include "grpcpp/client_context.h"
#include "gtest/gtest.h"
#include "tests/common/proto_matchers.h"
#include "tests/common/test_env.h"

namespace google {
namespace spanner {
namespace emulator {
namespace frontend {

namespace {

namespace instance_api = ::google::spanner::admin::instance::v1;
namespace database_api = ::google::spanner::admin::database::v1;

using ::google::spanner::emulator::test::EqualsProto;
using ::google::spanner::emulator::test::proto::Partially;
using ::googlesql_base::testing::StatusIs;

class InstancePartitionsApiTest : public test::ServerTest {
 protected:
  const std::string kTestConfigId = "emulator-config";

  void SetUp() override {
    test::ServerTest::SetUp();
    GOOGLESQL_EXPECT_OK(CreateInstance(test_instance_name_));
  }

  absl::Status CreateInstance(const absl::string_view instance_id) {
    instance_api::CreateInstanceRequest request;
    request.set_parent(test_project_uri_);
    request.set_instance_id(instance_id);
    request.mutable_instance()->set_config(
        MakeInstanceConfigUri(test_project_name_, kTestConfigId));
    request.mutable_instance()->set_display_name(
        absl::StrCat(instance_id, "-display"));
    request.mutable_instance()->set_node_count(5);
    grpc::ClientContext context;
    longrunning::Operation operation;
    GOOGLESQL_RETURN_IF_ERROR(
        test_env()->instance_admin_client()->CreateInstance(&context, request,
                                                            &operation));
    return WaitForOperation(operation.name(), &operation);
  }

  absl::Status CreateInstancePartition(const absl::string_view partition_id,
                                       longrunning::Operation* operation,
                                       int32_t node_count = 1) {
    instance_api::CreateInstancePartitionRequest request;
    request.set_parent(test_instance_uri_);
    request.set_instance_partition_id(partition_id);
    request.mutable_instance_partition()->set_config(
        MakeInstanceConfigUri(test_project_name_, kTestConfigId));
    request.mutable_instance_partition()->set_display_name(
        absl::StrCat(partition_id, "-display"));
    if (node_count > 0) {
      request.mutable_instance_partition()->set_node_count(node_count);
    }
    grpc::ClientContext context;
    return test_env()->instance_admin_client()->CreateInstancePartition(
        &context, request, operation);
  }

  absl::Status CreateInstancePartition(const absl::string_view partition_id,
                                       int32_t node_count = 1) {
    longrunning::Operation operation;
    GOOGLESQL_RETURN_IF_ERROR(
        CreateInstancePartition(partition_id, &operation, node_count));
    return WaitForOperation(operation.name(), &operation);
  }

  absl::Status GetInstancePartition(
      absl::string_view partition_id,
      instance_api::InstancePartition* partition) {
    instance_api::GetInstancePartitionRequest request;
    request.set_name(
        MakeInstancePartitionUri(test_instance_uri_, partition_id));
    grpc::ClientContext context;
    return test_env()->instance_admin_client()->GetInstancePartition(
        &context, request, partition);
  }

  absl::Status ListInstancePartitions(
      int32_t page_size, const std::string& page_token,
      instance_api::ListInstancePartitionsResponse* response) {
    grpc::ClientContext context;
    instance_api::ListInstancePartitionsRequest request;
    request.set_parent(test_instance_uri_);
    request.set_page_size(page_size);
    request.set_page_token(page_token);
    return test_env()->instance_admin_client()->ListInstancePartitions(
        &context, request, response);
  }

  absl::Status ListInstancePartitionOperations(
      int32_t page_size, const std::string& page_token,
      instance_api::ListInstancePartitionOperationsResponse* response) {
    grpc::ClientContext context;
    instance_api::ListInstancePartitionOperationsRequest request;
    request.set_parent(test_instance_uri_);
    request.set_page_size(page_size);
    request.set_page_token(page_token);
    return test_env()->instance_admin_client()->ListInstancePartitionOperations(
        &context, request, response);
  }

  absl::Status DeleteInstancePartition(absl::string_view partition_id) {
    instance_api::DeleteInstancePartitionRequest request;
    request.set_name(
        MakeInstancePartitionUri(test_instance_uri_, partition_id));
    protobuf::Empty response;
    grpc::ClientContext context;
    return test_env()->instance_admin_client()->DeleteInstancePartition(
        &context, request, &response);
  }

  absl::Status CreateDatabase(
      absl::string_view database_name,
      const std::vector<std::string>& extra_statements = {}) {
    grpc::ClientContext context;
    database_api::CreateDatabaseRequest request;
    request.set_parent(test_instance_uri_);
    request.set_create_statement(
        absl::StrCat("CREATE DATABASE `", database_name, "`"));
    for (const auto& stmt : extra_statements) {
      request.add_extra_statements(stmt);
    }
    longrunning::Operation operation;
    GOOGLESQL_RETURN_IF_ERROR(
        test_env()->database_admin_client()->CreateDatabase(&context, request,
                                                            &operation));
    return WaitForOperation(operation.name(), &operation);
  }
};

TEST_F(InstancePartitionsApiTest, CreateInstancePartition) {
  longrunning::Operation operation;
  GOOGLESQL_EXPECT_OK(CreateInstancePartition("test-partition", &operation));
  GOOGLESQL_EXPECT_OK(WaitForOperation(operation.name(), &operation));
  EXPECT_THAT(
      operation, Partially(EqualsProto(R"pb(
        metadata {
          [type.googleapis.com/
           google.spanner.admin.instance.v1.CreateInstancePartitionMetadata] {
            instance_partition {
              name: "projects/test-project/instances/test-instance/"
                    "instancePartitions/test-partition"
              config: "projects/test-project/instanceConfigs/emulator-config"
              display_name: "test-partition-display"
              node_count: 1
              state: READY
            }
          }
        }
      )pb")));
}

TEST_F(InstancePartitionsApiTest, CreateInstancePartitionWithInvalidName) {
  longrunning::Operation operation;
  EXPECT_THAT(CreateInstancePartition("a", &operation),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(CreateInstancePartition("AAAA", &operation),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(CreateInstancePartition("aaaa_aaaa", &operation),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST_F(InstancePartitionsApiTest, CreateInstancePartitionAlreadyExists) {
  GOOGLESQL_EXPECT_OK(CreateInstancePartition("test-partition"));
  longrunning::Operation operation;
  EXPECT_THAT(CreateInstancePartition("test-partition", &operation),
              StatusIs(absl::StatusCode::kAlreadyExists));
}

TEST_F(InstancePartitionsApiTest, GetInstancePartition) {
  GOOGLESQL_EXPECT_OK(CreateInstancePartition("test-partition"));
  instance_api::InstancePartition partition;
  GOOGLESQL_EXPECT_OK(GetInstancePartition("test-partition", &partition));
  EXPECT_TRUE(partition.has_create_time());
  EXPECT_TRUE(partition.has_update_time());
  EXPECT_THAT(partition, Partially(EqualsProto(R"pb(
                name: 'projects/test-project/instances/test-instance/'
                      'instancePartitions/test-partition'
                config: 'projects/test-project/instanceConfigs/emulator-config'
                display_name: 'test-partition-display'
                node_count: 1
                state: READY
              )pb")));
  EXPECT_THAT(GetInstancePartition("nonexist-part", &partition),
              StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(InstancePartitionsApiTest, ListInstancePartitions) {
  GOOGLESQL_EXPECT_OK(CreateInstancePartition("test-partition-1"));
  GOOGLESQL_EXPECT_OK(CreateInstancePartition("test-partition-2"));
  instance_api::ListInstancePartitionsResponse response;
  GOOGLESQL_EXPECT_OK(ListInstancePartitions(0, "", &response));
  EXPECT_EQ(response.instance_partitions_size(), 2);
}

TEST_F(InstancePartitionsApiTest, DeleteInstancePartition) {
  GOOGLESQL_EXPECT_OK(CreateInstancePartition("test-partition"));
  GOOGLESQL_EXPECT_OK(DeleteInstancePartition("test-partition"));
  instance_api::InstancePartition partition;
  EXPECT_THAT(GetInstancePartition("test-partition", &partition),
              StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(InstancePartitionsApiTest, DeleteInstancePartitionReferencedByDatabase) {
  GOOGLESQL_EXPECT_OK(CreateInstancePartition("test-partition"));
  GOOGLESQL_EXPECT_OK(CreateDatabase(
      "test-db",
      {"CREATE PLACEMENT p OPTIONS (instance_partition = 'test-partition')"}));
  instance_api::InstancePartition partition;
  GOOGLESQL_EXPECT_OK(GetInstancePartition("test-partition", &partition));
  EXPECT_EQ(partition.referencing_databases_size(), 1);
  EXPECT_EQ(partition.referencing_databases(0),
            MakeDatabaseUri(test_instance_uri_, "test-db"));

  instance_api::ListInstancePartitionsResponse list_response;
  GOOGLESQL_EXPECT_OK(ListInstancePartitions(0, "", &list_response));
  ASSERT_EQ(list_response.instance_partitions_size(), 1);
  EXPECT_EQ(list_response.instance_partitions(0).referencing_databases_size(),
            1);
  EXPECT_EQ(list_response.instance_partitions(0).referencing_databases(0),
            MakeDatabaseUri(test_instance_uri_, "test-db"));

  EXPECT_THAT(DeleteInstancePartition("test-partition"),
              StatusIs(absl::StatusCode::kFailedPrecondition));
}

TEST_F(InstancePartitionsApiTest, CascadeDeleteWithInstance) {
  GOOGLESQL_EXPECT_OK(CreateInstancePartition("test-partition"));
  instance_api::DeleteInstanceRequest request;
  request.set_name(test_instance_uri_);
  protobuf::Empty response;
  grpc::ClientContext context;
  GOOGLESQL_EXPECT_OK(test_env()->instance_admin_client()->DeleteInstance(
      &context, request, &response));

  instance_api::InstancePartition partition;
  EXPECT_THAT(GetInstancePartition("test-partition", &partition),
              StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(InstancePartitionsApiTest, ListInstancePartitionOperations) {
  GOOGLESQL_EXPECT_OK(CreateInstancePartition("test-partition"));

  instance_api::ListInstancePartitionOperationsResponse response;
  GOOGLESQL_EXPECT_OK(ListInstancePartitionOperations(0, "", &response));
  EXPECT_EQ(response.operations_size(), 1);
  EXPECT_THAT(response.operations(0).name(),
              testing::StartsWith(MakeInstancePartitionUri(test_instance_uri_,
                                                           "test-partition") +
                                  "/operations/"));
}

TEST_F(InstancePartitionsApiTest, ListInstancePartitionOperationsPagination) {
  GOOGLESQL_ASSERT_OK(CreateInstancePartition("partition-1"));
  GOOGLESQL_ASSERT_OK(CreateInstancePartition("partition-2"));
  GOOGLESQL_ASSERT_OK(CreateInstancePartition("partition-3"));

  instance_api::ListInstancePartitionOperationsResponse first;
  GOOGLESQL_ASSERT_OK(ListInstancePartitionOperations(2, "", &first));
  ASSERT_EQ(first.operations_size(), 2);
  ASSERT_FALSE(first.next_page_token().empty());

  instance_api::ListInstancePartitionOperationsResponse second;
  GOOGLESQL_ASSERT_OK(
      ListInstancePartitionOperations(2, first.next_page_token(), &second));
  ASSERT_EQ(second.operations_size(), 1);
  EXPECT_TRUE(second.next_page_token().empty());
  EXPECT_LT(first.operations(0).name(), first.operations(1).name());
  EXPECT_LT(first.operations(1).name(), second.operations(0).name());
}

TEST_F(InstancePartitionsApiTest, ListInstancePartitionOperationsFilter) {
  GOOGLESQL_ASSERT_OK(CreateInstancePartition("partition-1"));
  GOOGLESQL_ASSERT_OK(CreateInstancePartition("partition-2", /*node_count=*/2));
  GOOGLESQL_ASSERT_OK(CreateInstancePartition("partition-3"));

  const auto list = [this](const std::string& filter, int32_t page_size,
                           const std::string& page_token,
                           instance_api::ListInstancePartitionOperationsResponse*
                               response) -> absl::Status {
    grpc::ClientContext context;
    instance_api::ListInstancePartitionOperationsRequest request;
    request.set_parent(test_instance_uri_);
    request.set_filter(filter);
    request.set_page_size(page_size);
    request.set_page_token(page_token);
    return test_env()->instance_admin_client()->ListInstancePartitionOperations(
        &context, request, response);
  };

  instance_api::ListInstancePartitionOperationsResponse response;
  GOOGLESQL_ASSERT_OK(
      list("metadata.instance_partition.name:PARTITION-2", 0, "", &response));
  ASSERT_EQ(response.operations_size(), 1);
  EXPECT_THAT(response.operations(0).name(),
              testing::StartsWith(MakeInstancePartitionUri(test_instance_uri_,
                                                           "partition-2")));

  response.Clear();
  GOOGLESQL_ASSERT_OK(list("response.node_count > 1", 0, "", &response));
  ASSERT_EQ(response.operations_size(), 1);

  // The documented example, with the start time moved past the operations.
  const std::string filter =
      "(metadata.@type=type.googleapis.com/"
      "google.spanner.admin.instance.v1.CreateInstancePartitionMetadata) AND "
      "(metadata.instance_partition.name:partition) AND "
      "(metadata.start_time > \"2021-03-28T14:50:00Z\") AND NOT (error:*)";
  instance_api::ListInstancePartitionOperationsResponse first;
  GOOGLESQL_ASSERT_OK(list(filter, 2, "", &first));
  ASSERT_EQ(first.operations_size(), 2);
  ASSERT_FALSE(first.next_page_token().empty());
  instance_api::ListInstancePartitionOperationsResponse second;
  GOOGLESQL_ASSERT_OK(list(filter, 2, first.next_page_token(), &second));
  ASSERT_EQ(second.operations_size(), 1);
  EXPECT_TRUE(second.next_page_token().empty());
  EXPECT_LT(first.operations(1).name(), second.operations(0).name());

  EXPECT_THAT(list("done:true", 2, first.next_page_token(), &second),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(list("unknown:field", 0, "", &second),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(list("error:* OR", 0, "", &second),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST_F(InstancePartitionsApiTest, DeleteInstancePartitionDeletesOperations) {
  GOOGLESQL_EXPECT_OK(CreateInstancePartition("test-partition"));
  GOOGLESQL_EXPECT_OK(CreateInstancePartition("other-partition"));

  GOOGLESQL_EXPECT_OK(DeleteInstancePartition("test-partition"));

  // Only the operation of the other partition remains.
  instance_api::ListInstancePartitionOperationsResponse response;
  GOOGLESQL_EXPECT_OK(ListInstancePartitionOperations(0, "", &response));
  ASSERT_EQ(response.operations_size(), 1);
  EXPECT_THAT(response.operations(0).name(),
              testing::StartsWith(MakeInstancePartitionUri(test_instance_uri_,
                                                           "other-partition") +
                                  "/operations/"));
}

TEST_F(InstancePartitionsApiTest, CreateInstancePartitionInvalidUnits) {
  instance_api::CreateInstancePartitionRequest request;
  request.set_parent(test_instance_uri_);
  request.set_instance_partition_id("test-partition");
  request.mutable_instance_partition()->set_processing_units(550);
  request.mutable_instance_partition()->set_config(
      "projects/test-project/instanceConfigs/emulator-config");

  grpc::ClientContext context;
  longrunning::Operation operation;
  EXPECT_THAT(
      test_env()->instance_admin_client()->CreateInstancePartition(
          &context, request, &operation),
      StatusIs(absl::StatusCode::kInvalidArgument,
               testing::HasSubstr("Processing units should be multiple of 100 "
                                  "for values below 1000")));
}

TEST_F(InstancePartitionsApiTest, CreateInstancePartitionRefusesAutoscaling) {
  instance_api::CreateInstancePartitionRequest request;
  request.set_parent(test_instance_uri_);
  request.set_instance_partition_id("autoscaled-partition");
  request.mutable_instance_partition()->set_config(
      MakeInstanceConfigUri(test_project_name_, kTestConfigId));
  request.mutable_instance_partition()->set_display_name("autoscaled");
  request.mutable_instance_partition()->set_node_count(1);
  request.mutable_instance_partition()->mutable_autoscaling_config();

  grpc::ClientContext context;
  longrunning::Operation operation;
  EXPECT_THAT(test_env()->instance_admin_client()->CreateInstancePartition(
                  &context, request, &operation),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       testing::HasSubstr("Unsupported instance partition "
                                          "create field: autoscaling_config")));

  // The refused request must not leave a partition behind, and the same
  // request without autoscaling_config is still accepted.
  instance_api::InstancePartition partition;
  EXPECT_THAT(GetInstancePartition("autoscaled-partition", &partition),
              StatusIs(absl::StatusCode::kNotFound));
  request.mutable_instance_partition()->clear_autoscaling_config();
  grpc::ClientContext retry_context;
  GOOGLESQL_EXPECT_OK(test_env()->instance_admin_client()->CreateInstancePartition(
      &retry_context, request, &operation));
}

TEST_F(InstancePartitionsApiTest, UpdatesInstancePartitionDisplayName) {
  GOOGLESQL_ASSERT_OK(CreateInstancePartition("test-partition"));
  instance_api::UpdateInstancePartitionRequest request;
  request.mutable_instance_partition()->set_name(
      MakeInstancePartitionUri(test_instance_uri_, "test-partition"));
  request.mutable_instance_partition()->set_display_name("Updated partition");
  request.mutable_field_mask()->add_paths("display_name");

  grpc::ClientContext update_context;
  longrunning::Operation operation;
  GOOGLESQL_EXPECT_OK(
      test_env()->instance_admin_client()->UpdateInstancePartition(
          &update_context, request, &operation));
  instance_api::UpdateInstancePartitionMetadata metadata;
  ASSERT_TRUE(operation.metadata().UnpackTo(&metadata));
  EXPECT_EQ(metadata.instance_partition().name(),
            request.instance_partition().name());
  EXPECT_EQ(metadata.instance_partition().display_name(), "Updated partition");
  EXPECT_TRUE(metadata.has_start_time());
  EXPECT_TRUE(metadata.has_end_time());

  instance_api::GetInstancePartitionRequest get_request;
  get_request.set_name(request.instance_partition().name());
  instance_api::InstancePartition partition;
  grpc::ClientContext get_context;
  GOOGLESQL_EXPECT_OK(test_env()->instance_admin_client()->GetInstancePartition(
      &get_context, get_request, &partition));
  EXPECT_EQ(partition.display_name(), "Updated partition");
}

TEST_F(InstancePartitionsApiTest, EtagGuardsUpdateAndDelete) {
  GOOGLESQL_ASSERT_OK(CreateInstancePartition("test-partition"));
  const std::string name =
      MakeInstancePartitionUri(test_instance_uri_, "test-partition");

  // The etag is returned and is stable across reads.
  instance_api::InstancePartition first;
  GOOGLESQL_ASSERT_OK(GetInstancePartition("test-partition", &first));
  ASSERT_FALSE(first.etag().empty());
  instance_api::InstancePartition second;
  GOOGLESQL_ASSERT_OK(GetInstancePartition("test-partition", &second));
  EXPECT_EQ(first.etag(), second.etag());
  instance_api::ListInstancePartitionsResponse listed;
  GOOGLESQL_ASSERT_OK(ListInstancePartitions(0, "", &listed));
  ASSERT_EQ(listed.instance_partitions_size(), 1);
  EXPECT_EQ(listed.instance_partitions(0).etag(), first.etag());

  const auto update = [&](const std::string& etag,
                          const std::string& display_name) {
    instance_api::UpdateInstancePartitionRequest request;
    request.mutable_instance_partition()->set_name(name);
    request.mutable_instance_partition()->set_display_name(display_name);
    request.mutable_instance_partition()->set_etag(etag);
    request.mutable_field_mask()->add_paths("display_name");
    grpc::ClientContext context;
    longrunning::Operation operation;
    return test_env()->instance_admin_client()->UpdateInstancePartition(
        &context, request, &operation);
  };

  // A mismatched etag is rejected and nothing changes.
  EXPECT_THAT(update("stale-etag", "rejected"),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       testing::HasSubstr("etag mismatch")));
  instance_api::InstancePartition unchanged;
  GOOGLESQL_ASSERT_OK(GetInstancePartition("test-partition", &unchanged));
  EXPECT_EQ(unchanged.display_name(), "test-partition-display");
  EXPECT_EQ(unchanged.etag(), first.etag());

  // The current etag is accepted, and the etag then changes.
  GOOGLESQL_ASSERT_OK(update(first.etag(), "accepted"));
  instance_api::InstancePartition updated;
  GOOGLESQL_ASSERT_OK(GetInstancePartition("test-partition", &updated));
  EXPECT_EQ(updated.display_name(), "accepted");
  EXPECT_NE(updated.etag(), first.etag());

  // The old etag is now stale; an empty etag overwrites blindly.
  EXPECT_THAT(update(first.etag(), "stale-again"),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  GOOGLESQL_ASSERT_OK(update("", "blind"));

  // Delete honours the etag the same way.
  instance_api::InstancePartition current;
  GOOGLESQL_ASSERT_OK(GetInstancePartition("test-partition", &current));
  instance_api::DeleteInstancePartitionRequest delete_request;
  delete_request.set_name(name);
  delete_request.set_etag(updated.etag());
  protobuf::Empty empty;
  grpc::ClientContext stale_delete_context;
  EXPECT_THAT(test_env()->instance_admin_client()->DeleteInstancePartition(
                  &stale_delete_context, delete_request, &empty),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       testing::HasSubstr("etag mismatch")));
  GOOGLESQL_EXPECT_OK(GetInstancePartition("test-partition", &current));
  delete_request.set_etag(current.etag());
  grpc::ClientContext delete_context;
  GOOGLESQL_EXPECT_OK(test_env()->instance_admin_client()->DeleteInstancePartition(
      &delete_context, delete_request, &empty));
  EXPECT_THAT(GetInstancePartition("test-partition", &current),
              StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(InstancePartitionsApiTest,
       UpdateValidatesEveryFieldBeforeMutation) {
  GOOGLESQL_ASSERT_OK(CreateInstancePartition("test-partition"));
  instance_api::UpdateInstancePartitionRequest request;
  request.mutable_instance_partition()->set_name(
      MakeInstancePartitionUri(test_instance_uri_, "test-partition"));
  request.mutable_instance_partition()->set_display_name("should-not-stick");
  request.mutable_field_mask()->add_paths("display_name");
  request.mutable_field_mask()->add_paths("unsupported");
  longrunning::Operation operation;
  grpc::ClientContext invalid_mask_context;
  EXPECT_THAT(
      test_env()->instance_admin_client()->UpdateInstancePartition(
          &invalid_mask_context, request, &operation),
      StatusIs(absl::StatusCode::kInvalidArgument));

  instance_api::InstancePartition partition;
  GOOGLESQL_EXPECT_OK(GetInstancePartition("test-partition", &partition));
  EXPECT_EQ(partition.display_name(), "test-partition-display");

  request.mutable_field_mask()->clear_paths();
  request.mutable_field_mask()->add_paths("processing_units");
  request.mutable_instance_partition()->set_processing_units(550);
  grpc::ClientContext invalid_capacity_context;
  EXPECT_THAT(
      test_env()->instance_admin_client()->UpdateInstancePartition(
          &invalid_capacity_context, request, &operation),
      StatusIs(absl::StatusCode::kInvalidArgument));

  request.mutable_field_mask()->clear_paths();
  request.mutable_field_mask()->add_paths("node_count");
  request.mutable_instance_partition()->set_node_count(
      std::numeric_limits<int32_t>::max());
  grpc::ClientContext overflow_capacity_context;
  EXPECT_THAT(
      test_env()->instance_admin_client()->UpdateInstancePartition(
          &overflow_capacity_context, request, &operation),
      StatusIs(absl::StatusCode::kInvalidArgument));

  GOOGLESQL_EXPECT_OK(GetInstancePartition("test-partition", &partition));
  EXPECT_EQ(partition.node_count(), 1);
}

TEST_F(InstancePartitionsApiTest, ListInstancePartitionsPagination) {
  GOOGLESQL_EXPECT_OK(CreateInstancePartition("partition-1"));
  GOOGLESQL_EXPECT_OK(CreateInstancePartition("partition-2"));
  GOOGLESQL_EXPECT_OK(CreateInstancePartition("partition-3"));

  instance_api::ListInstancePartitionsResponse response;
  // Page 1
  GOOGLESQL_EXPECT_OK(ListInstancePartitions(2, "", &response));
  EXPECT_EQ(response.instance_partitions_size(), 2);
  EXPECT_EQ(response.instance_partitions(0).name(),
            MakeInstancePartitionUri(test_instance_uri_, "partition-1"));
  EXPECT_EQ(response.instance_partitions(1).name(),
            MakeInstancePartitionUri(test_instance_uri_, "partition-2"));
  std::string next_page_token = response.next_page_token();
  EXPECT_FALSE(next_page_token.empty());

  // Page 2
  response.Clear();
  GOOGLESQL_EXPECT_OK(ListInstancePartitions(2, next_page_token, &response));
  EXPECT_EQ(response.instance_partitions_size(), 1);
  EXPECT_EQ(response.instance_partitions(0).name(),
            MakeInstancePartitionUri(test_instance_uri_, "partition-3"));
  EXPECT_TRUE(response.next_page_token().empty());
}

}  // namespace

}  // namespace frontend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
