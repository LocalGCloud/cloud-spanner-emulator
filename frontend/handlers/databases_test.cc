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

#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "google/longrunning/operations.pb.h"
#include "google/protobuf/any.pb.h"
#include "google/spanner/admin/database/v1/spanner_database_admin.pb.h"
#include "google/spanner/v1/commit_response.pb.h"
#include "google/protobuf/descriptor.pb.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "googlesql/base/testing/status_matchers.h"
#include "tests/common/proto_matchers.h"
#include "absl/flags/declare.h"
#include "absl/flags/flag.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "backend/database/database.h"
#include "backend/schema/catalog/change_stream.h"
#include "backend/schema/catalog/sequence.h"
#include "backend/schema/printer/print_ddl.h"
#include "common/clock.h"
#include "common/constants.h"
#include "common/limits.h"
#include "frontend/collections/database_manager.h"
#include "frontend/common/uris.h"
#include "frontend/persistence/backup_catalog.h"
#include "frontend/persistence/metadata_store.h"
#include "gmock/gmock.h"
#include "google/protobuf/any.pb.h"
#include "google/protobuf/descriptor.pb.h"
#include "google/spanner/admin/database/v1/spanner_database_admin.pb.h"
#include "google/spanner/v1/commit_response.pb.h"
#include "googlesql/base/testing/status_matchers.h"
#include "gtest/gtest.h"
#include "tests/common/proto_matchers.h"
#include "tests/common/scoped_feature_flags_setter.h"
#include "tests/common/test_env.h"

ABSL_DECLARE_FLAG(std::string, data_dir);

namespace google {
namespace spanner {
namespace emulator {
namespace frontend {

namespace {

using google::spanner::emulator::backend::Sequence;
using googlesql_base::testing::IsOkAndHolds;
using googlesql_base::testing::StatusIs;

namespace database_api = ::google::spanner::admin::database::v1;
namespace instance_api = ::google::spanner::admin::instance::v1;
namespace operations_api = ::google::longrunning;
namespace protobuf_api = ::google::protobuf;
namespace spanner_api = ::google::spanner::v1;

class PersistentDatabaseDataDirectory {
 public:
  PersistentDatabaseDataDirectory()
      : previous_(absl::GetFlag(FLAGS_data_dir)),
        path_((std::filesystem::temp_directory_path() /
               absl::StrCat(
                   "spanner-database-handler-",
                   std::chrono::steady_clock::now().time_since_epoch().count()))
                  .string()) {
    std::filesystem::create_directories(path_);
    absl::SetFlag(&FLAGS_data_dir, path_);
  }

  ~PersistentDatabaseDataDirectory() {
    absl::SetFlag(&FLAGS_data_dir, previous_);
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }

  const std::string& path() const { return path_; }

 private:
  std::string previous_;
  std::string path_;
};

class DatabaseApiTest : public test::ServerTest {
 protected:
  void SetUp() override { GOOGLESQL_EXPECT_OK(CreateTestInstance()); }
  void TearDown() override { GOOGLESQL_EXPECT_OK(CleanupTestInstance()); }

  // Generate proto descriptor bytes as string
  std::string GenerateProtoDescriptorBytesAsString() {
    const google::protobuf::FileDescriptorProto file_descriptor =
        PARSE_TEXT_PROTO(R"pb(
          syntax: "proto2"
          name: "0"
          package: "customer.app"
          message_type { name: "User" }
          enum_type {
            name: "State"
            value { name: "UNSPECIFIED" number: 0 }
          }
        )pb");
    google::protobuf::FileDescriptorSet file_descriptor_set;
    *file_descriptor_set.add_file() = file_descriptor;
    return file_descriptor_set.SerializeAsString();
  }

  absl::Status ListDatabases(const std::string& instance_uri, int32_t page_size,
                             const std::string& page_token,
                             database_api::ListDatabasesResponse* response) {
    grpc::ClientContext context;
    database_api::ListDatabasesRequest request;
    request.set_parent(instance_uri);
    request.set_page_size(page_size);
    request.set_page_token(page_token);
    return test_env()->database_admin_client()->ListDatabases(&context, request,
                                                              response);
  }

  absl::Status CreateDatabase(
      const std::string& instance_uri, const std::string& database_name,
      const std::vector<std::string>& extra_statements = {},
      const database_api::DatabaseDialect& dialect =
          // DATABASE_DIALECT_UNSPECIFIED defaults to creating a
          // database with the GOOGLE_STANDARD_SQL dialect.
      database_api::DatabaseDialect::DATABASE_DIALECT_UNSPECIFIED) {
    grpc::ClientContext context;
    database_api::CreateDatabaseRequest request;
    request.set_parent(instance_uri);
    std::string quote =
        (dialect == database_api::POSTGRESQL) ? kPGQuote : kGSQLQuote;
    request.set_create_statement(
        absl::StrCat("CREATE DATABASE ", quote, database_name, quote));
    for (auto extra_statement : extra_statements) {
      request.add_extra_statements(extra_statement);
    }
    request.set_proto_descriptors(GenerateProtoDescriptorBytesAsString());
    request.set_database_dialect(dialect);
    operations_api::Operation operation;
    GOOGLESQL_RETURN_IF_ERROR(
        test_env()->database_admin_client()->CreateDatabase(&context, request,
                                                            &operation));
    GOOGLESQL_RETURN_IF_ERROR(WaitForOperation(operation.name(), &operation));
    database_api::CreateDatabaseMetadata metadata;
    GOOGLESQL_RET_CHECK(operation.metadata().UnpackTo(&metadata));
    GOOGLESQL_RET_CHECK_EQ(metadata.database(),
                           MakeDatabaseUri(instance_uri, database_name));
    return absl::OkStatus();
  }

  absl::Status GetDatabase(const std::string& database_uri,
                           database_api::Database* database) {
    grpc::ClientContext context;
    database_api::GetDatabaseRequest request;
    request.set_name(database_uri);
    return test_env()->database_admin_client()->GetDatabase(&context, request,
                                                            database);
  }

  absl::Status GetDatabaseDdl(const std::string& database_uri,
                              database_api::GetDatabaseDdlResponse* response) {
    grpc::ClientContext context;
    database_api::GetDatabaseDdlRequest request;
    request.set_database(database_uri);
    GOOGLESQL_RETURN_IF_ERROR(
        test_env()->database_admin_client()->GetDatabaseDdl(&context, request,
                                                            response));
    return absl::OkStatus();
  }

  absl::Status DropDatabase(const std::string& database_uri) {
    grpc::ClientContext context;
    database_api::DropDatabaseRequest request;
    request.set_database(database_uri);
    protobuf_api::Empty response;
    return test_env()->database_admin_client()->DropDatabase(&context, request,
                                                             &response);
  }

  // Returns the names of the long-running operations registered under the
  // resource with the given URI.
  absl::StatusOr<std::vector<std::string>> ListOperationNames(
      const std::string& resource_uri) {
    grpc::ClientContext context;
    operations_api::ListOperationsRequest request;
    request.set_name(absl::StrCat(resource_uri, "/operations"));
    operations_api::ListOperationsResponse response;
    GOOGLESQL_RETURN_IF_ERROR(test_env()->operations_client()->ListOperations(
        &context, request, &response));
    std::vector<std::string> operation_names;
    for (const auto& operation : response.operations()) {
      operation_names.push_back(operation.name());
    }
    return operation_names;
  }

 private:
  absl::Status CleanupTestInstance() {
    database_api::ListDatabasesResponse response;
    GOOGLESQL_RETURN_IF_ERROR(ListDatabases(test_instance_uri_, 0 /*page_size*/,
                                            "" /*page_token*/, &response));
    while (!response.databases().empty()) {
      for (const auto& database : response.databases()) {
        GOOGLESQL_RETURN_IF_ERROR(DropDatabase(database.name()));
      }
      response.clear_databases();
      if (!response.next_page_token().empty()) {
        std::string next_page_token = response.next_page_token();
        response.clear_next_page_token();
        GOOGLESQL_RETURN_IF_ERROR(ListDatabases(
            test_instance_uri_, 0 /*page_size*/, next_page_token, &response));
      }
    }
    return absl::OkStatus();
  }
};

class PersistentDatabaseDdlTest : public ::testing::Test {
 protected:
  void SetUp() override {
    instance_api::CreateInstanceRequest instance_request;
    instance_request.set_parent(project_name_);
    instance_request.set_instance_id("instance");
    instance_request.mutable_instance()->set_config("emulator-config");
    instance_request.mutable_instance()->set_node_count(1);
    operations_api::Operation instance_operation;
    grpc::ClientContext instance_context;
    ASSERT_TRUE(env_.instance_admin_client()
                    ->CreateInstance(&instance_context, instance_request,
                                     &instance_operation)
                    .ok());
    ASSERT_TRUE(instance_operation.done());

    database_api::CreateDatabaseRequest database_request;
    database_request.set_parent(instance_name_);
    database_request.set_create_statement("CREATE DATABASE `database`");
    database_request.add_extra_statements(
        "CREATE TABLE T (K INT64) PRIMARY KEY (K)");
    operations_api::Operation database_operation;
    grpc::ClientContext database_context;
    ASSERT_TRUE(env_.database_admin_client()
                    ->CreateDatabase(&database_context, database_request,
                                     &database_operation)
                    .ok());
    ASSERT_TRUE(database_operation.done());
  }

  // Unloads the database and marks it unavailable, as a failed restore at
  // startup does. Its folder and metadata entry stay.
  void MakeDatabaseUnavailable() {
    DatabaseManager* manager = env_.server()->env()->database_manager();
    GOOGLESQL_ASSERT_OK(manager->DeleteDatabase(database_name_));
    manager->MarkDatabaseUnavailable(database_name_,
                                     "injected restore failure");
  }

  std::vector<std::string> ListDatabaseNames() {
    database_api::ListDatabasesRequest request;
    request.set_parent(instance_name_);
    database_api::ListDatabasesResponse response;
    grpc::ClientContext context;
    EXPECT_TRUE(env_.database_admin_client()
                    ->ListDatabases(&context, request, &response)
                    .ok());
    std::vector<std::string> names;
    for (const auto& database : response.databases()) {
      names.push_back(database.name());
    }
    return names;
  }

  grpc::Status DropDatabase() {
    database_api::DropDatabaseRequest request;
    request.set_database(database_name_);
    protobuf_api::Empty response;
    grpc::ClientContext context;
    return env_.database_admin_client()->DropDatabase(&context, request,
                                                      &response);
  }

  std::filesystem::path DatabaseRoot() const {
    return std::filesystem::path(data_dir_.path()) / database_name_;
  }

  database_api::GetDatabaseDdlResponse GetDdl() {
    database_api::GetDatabaseDdlRequest request;
    request.set_database(database_name_);
    database_api::GetDatabaseDdlResponse response;
    grpc::ClientContext context;
    EXPECT_TRUE(
        env_.database_admin_client()->GetDatabaseDdl(&context, request, &response)
            .ok());
    return response;
  }

  // Names of the operations persisted under `resource_uri`, as a restart
  // would restore them.
  std::vector<std::string> PersistedOperationNames(
      const std::string& resource_uri) {
    std::vector<std::string> names;
    BackupCatalog catalog(data_dir_.path());
    EXPECT_TRUE(catalog.Load().ok());
    for (const auto& operation : catalog.AllOperations()) {
      if (absl::StartsWith(operation.name(), resource_uri + "/")) {
        names.push_back(operation.name());
      }
    }
    MetadataStore metadata(data_dir_.path());
    EXPECT_TRUE(metadata.Load().ok());
    for (const auto& [name, operation] : metadata.AllPendingOperations()) {
      if (absl::StartsWith(name, resource_uri + "/")) names.push_back(name);
    }
    return names;
  }

  // Journals a terminal operation of `resource_uri` that has not been
  // promoted to the backup catalog yet, as a crash between the two saves
  // leaves it.
  void JournalPendingOperation(const std::string& resource_uri) {
    MetadataStore* metadata = env_.server()->env()->metadata_store();
    ASSERT_NE(metadata, nullptr);
    operations_api::Operation operation;
    operation.set_name(MakeOperationUri(resource_uri, "_auto_pending"));
    operation.set_done(true);
    metadata->SetPendingOperation(operation);
    GOOGLESQL_ASSERT_OK(metadata->Save());
  }

  PersistentDatabaseDataDirectory data_dir_;
  test::TestEnv env_;
  const std::string project_name_ = "projects/ddl-persistence";
  const std::string instance_name_ = project_name_ + "/instances/instance";
  const std::string database_name_ =
      instance_name_ + "/databases/database";
};

TEST_F(PersistentDatabaseDdlTest,
       IntentSaveFailureLeavesSchemaUnchangedAndAllowsRetry) {
  database_api::UpdateDatabaseDdlRequest request;
  request.set_database(database_name_);
  request.set_operation_id("ddljournal");
  request.add_statements(
      "ALTER TABLE T ADD COLUMN ProtoValue STRING(MAX)");

  const std::filesystem::path blocked_temporary_metadata =
      std::filesystem::path(data_dir_.path()) / "metadata.json.tmp";
  ASSERT_TRUE(
      std::filesystem::create_directory(blocked_temporary_metadata));

  operations_api::Operation rejected_operation;
  grpc::ClientContext rejected_context;
  grpc::Status status = env_.database_admin_client()->UpdateDatabaseDdl(
      &rejected_context, request, &rejected_operation);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::FAILED_PRECONDITION);

  database_api::GetDatabaseDdlResponse unchanged = GetDdl();
  ASSERT_EQ(unchanged.statements_size(), 1);
  EXPECT_THAT(unchanged.statements(0), testing::Not(testing::HasSubstr(
                                           "ProtoValue")));

  ASSERT_TRUE(std::filesystem::remove(blocked_temporary_metadata));
  operations_api::Operation retried_operation;
  grpc::ClientContext retry_context;
  status = env_.database_admin_client()->UpdateDatabaseDdl(
      &retry_context, request, &retried_operation);
  ASSERT_TRUE(status.ok()) << status.error_message();
  EXPECT_TRUE(retried_operation.done());

  database_api::GetDatabaseDdlResponse updated = GetDdl();
  ASSERT_EQ(updated.statements_size(), 1);
  EXPECT_THAT(updated.statements(0), testing::HasSubstr("ProtoValue"));
}

TEST_F(PersistentDatabaseDdlTest,
       PromotionSaveFailureQuarantinesCommittedSchemaUntilRestart) {
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      std::shared_ptr<Database> database,
      env_.server()->env()->database_manager()->GetDatabase(database_name_));
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      std::unique_ptr<backend::ReadWriteTransaction> preexisting_transaction,
      database->backend()->CreateReadWriteTransaction(
          backend::ReadWriteOptions(), backend::RetryState()));

  int save_calls = 0;
  env_.server()->env()->metadata_store()->SetSaveHookForTesting([&] {
    ++save_calls;
    return save_calls == 2
               ? absl::InternalError("injected promotion save failure")
               : absl::OkStatus();
  });

  database_api::UpdateDatabaseDdlRequest request;
  request.set_database(database_name_);
  request.set_operation_id("quarantinedddl");
  request.add_statements(
      "ALTER TABLE T ADD COLUMN QuarantinedValue STRING(MAX)");
  operations_api::Operation operation;
  grpc::ClientContext context;
  grpc::Status status = env_.database_admin_client()->UpdateDatabaseDdl(
      &context, request, &operation);

  ASSERT_TRUE(status.ok()) << status.error_message();
  EXPECT_TRUE(operation.done());
  EXPECT_EQ(save_calls, 2);
  EXPECT_TRUE(database->backend()->restore_required());
  EXPECT_THAT(env_.server()->env()->database_manager()->GetDatabase(
                  database_name_),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  backend::Mutation mutation;
  mutation.AddWriteOp(backend::MutationOpType::kInsert, "T", {"K"},
                      {{googlesql::values::Int64(1)}});
  EXPECT_THAT(preexisting_transaction->Write(mutation),
              StatusIs(absl::StatusCode::kFailedPrecondition));

  database->set_enable_drop_protection(true);
  database_api::DropDatabaseRequest drop_request;
  drop_request.set_database(database_name_);
  protobuf_api::Empty drop_response;
  grpc::ClientContext drop_context;
  EXPECT_EQ(env_.database_admin_client()
                ->DropDatabase(&drop_context, drop_request, &drop_response)
                .error_code(),
            grpc::StatusCode::FAILED_PRECONDITION);

  env_.server()->env()->metadata_store()->SetSaveHookForTesting({});
  MetadataStore disk_state(data_dir_.path());
  GOOGLESQL_ASSERT_OK(disk_state.Load());
  EXPECT_TRUE(disk_state.AllPendingDdlOperations().contains(database_name_));
}

TEST_F(PersistentDatabaseDdlTest,
       DropUnavailableDatabaseQuarantinesItAndFreesTheName) {
  MakeDatabaseUnavailable();
  ASSERT_THAT(ListDatabaseNames(), testing::Contains(database_name_));
  ASSERT_TRUE(std::filesystem::exists(DatabaseRoot() / "storage"));

  grpc::Status status = DropDatabase();
  ASSERT_TRUE(status.ok()) << status.error_message();

  // Gone from the API and from metadata.json.
  EXPECT_THAT(ListDatabaseNames(), testing::Not(testing::Contains(
                                       database_name_)));
  database_api::GetDatabaseRequest get_request;
  get_request.set_name(database_name_);
  database_api::Database get_response;
  grpc::ClientContext get_context;
  EXPECT_EQ(env_.database_admin_client()
                ->GetDatabase(&get_context, get_request, &get_response)
                .error_code(),
            grpc::StatusCode::NOT_FOUND);
  MetadataStore disk_state(data_dir_.path());
  GOOGLESQL_ASSERT_OK(disk_state.Load());
  EXPECT_FALSE(disk_state.instances().at(instance_name_).databases.contains(
      "database"));

  // Its folder was moved into .quarantine/, not deleted.
  EXPECT_FALSE(std::filesystem::exists(DatabaseRoot()));
  std::vector<std::filesystem::path> quarantined;
  for (const auto& entry : std::filesystem::directory_iterator(
           std::filesystem::path(data_dir_.path()) / ".quarantine")) {
    quarantined.push_back(entry.path());
  }
  ASSERT_EQ(quarantined.size(), 1);
  EXPECT_THAT(quarantined[0].filename().string(),
              testing::StartsWith(
                  "projects_ddl-persistence_instances_instance_databases_"
                  "database-"));
  EXPECT_TRUE(std::filesystem::exists(quarantined[0] / "storage"));

  // The name can be used again in the same run.
  database_api::CreateDatabaseRequest create_request;
  create_request.set_parent(instance_name_);
  create_request.set_create_statement("CREATE DATABASE `database`");
  create_request.add_extra_statements(
      "CREATE TABLE U (K INT64) PRIMARY KEY (K)");
  operations_api::Operation create_operation;
  grpc::ClientContext create_context;
  status = env_.database_admin_client()->CreateDatabase(
      &create_context, create_request, &create_operation);
  ASSERT_TRUE(status.ok()) << status.error_message();
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      std::shared_ptr<Database> recreated,
      env_.server()->env()->database_manager()->GetDatabase(database_name_));
  EXPECT_NE(recreated->backend()->GetLatestSchema()->FindTable("U"), nullptr);
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      std::unique_ptr<backend::ReadWriteTransaction> transaction,
      recreated->backend()->CreateReadWriteTransaction(
          backend::ReadWriteOptions(), backend::RetryState()));
  backend::Mutation mutation;
  mutation.AddWriteOp(backend::MutationOpType::kInsert, "U", {"K"},
                      {{googlesql::values::Int64(1)}});
  GOOGLESQL_EXPECT_OK(transaction->Write(mutation));
  GOOGLESQL_EXPECT_OK(transaction->Commit());
}

TEST_F(PersistentDatabaseDdlTest, DropDatabaseDeletesPersistedOperations) {
  JournalPendingOperation(database_name_);
  ASSERT_EQ(PersistedOperationNames(database_name_).size(), 2);
  const std::vector<std::string> instance_operations =
      PersistedOperationNames(instance_name_ + "/operations");

  ASSERT_TRUE(DropDatabase().ok());

  EXPECT_THAT(PersistedOperationNames(database_name_), testing::IsEmpty());
  EXPECT_THAT(PersistedOperationNames(instance_name_ + "/operations"),
              testing::ElementsAreArray(instance_operations));
}

TEST_F(PersistentDatabaseDdlTest,
       DropUnavailableDatabaseDeletesPersistedOperations) {
  ASSERT_THAT(PersistedOperationNames(database_name_), testing::SizeIs(1));
  MakeDatabaseUnavailable();

  ASSERT_TRUE(DropDatabase().ok());

  EXPECT_THAT(PersistedOperationNames(database_name_), testing::IsEmpty());
}

TEST_F(PersistentDatabaseDdlTest, DeleteInstanceDeletesPersistedOperations) {
  JournalPendingOperation(instance_name_);
  ASSERT_THAT(PersistedOperationNames(instance_name_), testing::SizeIs(3));

  instance_api::DeleteInstanceRequest request;
  request.set_name(instance_name_);
  protobuf_api::Empty response;
  grpc::ClientContext context;
  grpc::Status status = env_.instance_admin_client()->DeleteInstance(
      &context, request, &response);
  ASSERT_TRUE(status.ok()) << status.error_message();

  EXPECT_THAT(PersistedOperationNames(instance_name_), testing::IsEmpty());
}

TEST_F(PersistentDatabaseDdlTest, DropUnavailableDatabaseKeepsDropProtection) {
  database_api::UpdateDatabaseRequest update_request;
  update_request.mutable_database()->set_name(database_name_);
  update_request.mutable_database()->set_enable_drop_protection(true);
  update_request.mutable_update_mask()->add_paths("enable_drop_protection");
  operations_api::Operation update_operation;
  grpc::ClientContext update_context;
  grpc::Status status = env_.database_admin_client()->UpdateDatabase(
      &update_context, update_request, &update_operation);
  ASSERT_TRUE(status.ok()) << status.error_message();
  MakeDatabaseUnavailable();

  instance_api::DeleteInstanceRequest delete_request;
  delete_request.set_name(instance_name_);
  protobuf_api::Empty delete_response;
  grpc::ClientContext delete_context;
  EXPECT_EQ(env_.instance_admin_client()
                ->DeleteInstance(&delete_context, delete_request,
                                 &delete_response)
                .error_code(),
            grpc::StatusCode::FAILED_PRECONDITION);

  EXPECT_EQ(DropDatabase().error_code(),
            grpc::StatusCode::FAILED_PRECONDITION);
  EXPECT_THAT(ListDatabaseNames(), testing::Contains(database_name_));
  EXPECT_TRUE(std::filesystem::exists(DatabaseRoot() / "storage"));
}

TEST_F(PersistentDatabaseDdlTest,
       CreateTimeIsReportedPersistedAndReplayedForInitialStatements) {
  const std::string database_name = instance_name_ + "/databases/csdb";
  database_api::CreateDatabaseRequest create_request;
  create_request.set_parent(instance_name_);
  create_request.set_create_statement("CREATE DATABASE `csdb`");
  create_request.add_extra_statements(
      "CREATE TABLE T (K INT64) PRIMARY KEY (K)");
  create_request.add_extra_statements("CREATE CHANGE STREAM CS FOR T");
  create_request.add_extra_statements(
      "ALTER DATABASE csdb SET OPTIONS "
      "(default_leader = 'us-east1', version_retention_period = '2h')");
  operations_api::Operation create_operation;
  grpc::ClientContext create_context;
  grpc::Status status = env_.database_admin_client()->CreateDatabase(
      &create_context, create_request, &create_operation);
  ASSERT_TRUE(status.ok()) << status.error_message();

  // The change stream's creation time is the database's creation time.
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      std::shared_ptr<Database> database,
      env_.server()->env()->database_manager()->GetDatabase(database_name));
  const absl::Time live_creation_time = database->backend()
                                            ->GetLatestSchema()
                                            ->FindChangeStream("CS")
                                            ->creation_time();
  ASSERT_GT(live_creation_time, absl::UnixEpoch());

  database_api::GetDatabaseRequest get_request;
  get_request.set_name(database_name);
  database_api::Database get_response;
  grpc::ClientContext get_context;
  status = env_.database_admin_client()->GetDatabase(&get_context, get_request,
                                                     &get_response);
  ASSERT_TRUE(status.ok()) << status.error_message();
  ASSERT_TRUE(get_response.has_create_time());
  EXPECT_EQ(absl::FromUnixSeconds(get_response.create_time().seconds()) +
                absl::Nanoseconds(get_response.create_time().nanos()),
            live_creation_time);
  EXPECT_EQ(get_response.version_retention_period(), "2h");
  EXPECT_EQ(get_response.default_leader(), "us-east1");
  ASSERT_TRUE(get_response.has_earliest_version_time());
  EXPECT_EQ(get_response.earliest_version_time().SerializeAsString(),
            get_response.create_time().SerializeAsString());

  // metadata.json records the same time for the database and for its first
  // schema-change batch, which startup replays.
  MetadataStore disk_state(data_dir_.path());
  GOOGLESQL_ASSERT_OK(disk_state.Load());
  const std::map<std::string, MetadataStore::InstanceInfo> instances =
      disk_state.instances();
  const MetadataStore::DatabaseInfo& persisted =
      instances.at(instance_name_).databases.at("csdb");
  absl::Time persisted_create_time;
  std::string parse_error;
  ASSERT_TRUE(absl::ParseTime(absl::RFC3339_full, persisted.create_time,
                              &persisted_create_time, &parse_error))
      << parse_error;
  EXPECT_EQ(persisted_create_time, live_creation_time);
  ASSERT_FALSE(persisted.schema_change_batches.empty());
  absl::Time persisted_batch_time;
  ASSERT_TRUE(absl::ParseTime(
      absl::RFC3339_full,
      persisted.schema_change_batches.front().schema_change_timestamp,
      &persisted_batch_time, &parse_error))
      << parse_error;
  EXPECT_EQ(persisted_batch_time, live_creation_time);

  // Replay the persisted batch the way startup does. Use in-memory storage,
  // since the live database still holds the on-disk files.
  absl::SetFlag(&FLAGS_data_dir, "");
  DatabaseManager restarted_manager(env_.server()->env()->clock());
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      std::unique_ptr<DatabaseManager::Creation> creation,
      restarted_manager.ReserveDatabase(database_name));
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      std::shared_ptr<Database> replayed,
      creation->Build(
          {backend::SchemaChangeOperation{
              .statements = persisted.schema_change_batches.front().statements,
              .schema_change_timestamp = persisted_batch_time,
              .replaying_committed_ddl = true}},
          backend::Database::IdCounterValues{}, persisted_create_time));
  absl::SetFlag(&FLAGS_data_dir, data_dir_.path());
  EXPECT_EQ(
      replayed->backend()->GetLatestSchema()->FindChangeStream("CS")
          ->creation_time(),
      live_creation_time);
  database_api::Database replayed_response;
  GOOGLESQL_ASSERT_OK(replayed->ToProto(&replayed_response));
  EXPECT_EQ(replayed_response.version_retention_period(), "2h");
  EXPECT_EQ(replayed_response.default_leader(), "us-east1");
  ASSERT_TRUE(replayed_response.has_earliest_version_time());
  EXPECT_EQ(replayed_response.earliest_version_time().SerializeAsString(),
            replayed_response.create_time().SerializeAsString());
}

TEST(DatabaseRolePersistenceTest, RolesReplayFromDurableMetadata) {
  PersistentDatabaseDataDirectory data_dir;
  const std::string instance = "projects/role-persistence/instances/instance";
  const std::string database = instance + "/databases/roledb";
  auto env = std::make_unique<test::TestEnv>();

  instance_api::CreateInstanceRequest instance_request;
  instance_request.set_parent("projects/role-persistence");
  instance_request.set_instance_id("instance");
  instance_request.mutable_instance()->set_config("emulator-config");
  instance_request.mutable_instance()->set_node_count(1);
  operations_api::Operation operation;
  grpc::ClientContext instance_context;
  ASSERT_TRUE(env->instance_admin_client()
                  ->CreateInstance(&instance_context, instance_request,
                                   &operation)
                  .ok());
  ASSERT_TRUE(operation.done());

  database_api::CreateDatabaseRequest create_request;
  create_request.set_parent(instance);
  create_request.set_create_statement("CREATE DATABASE `roledb`");
  grpc::ClientContext create_context;
  ASSERT_TRUE(env->database_admin_client()
                  ->CreateDatabase(&create_context, create_request, &operation)
                  .ok());
  ASSERT_TRUE(operation.done());

  database_api::UpdateDatabaseDdlRequest update_request;
  update_request.set_database(database);
  const std::vector<std::string> role_statements = {
      "CREATE ROLE viewer", "CREATE ROLE reader",
      "CREATE TABLE T (K INT64) PRIMARY KEY (K)",
      "GRANT SELECT ON TABLE T TO ROLE reader",
      "GRANT ROLE reader TO ROLE viewer"};
  for (const std::string& statement : role_statements) {
    update_request.add_statements(statement);
  }
  grpc::ClientContext update_context;
  ASSERT_TRUE(env->database_admin_client()
                  ->UpdateDatabaseDdl(&update_context, update_request,
                                      &operation)
                  .ok());
  ASSERT_TRUE(operation.done());
  ASSERT_EQ(operation.error().code(), 0) << operation.error().message();

  env.reset();
  MetadataStore saved_metadata(data_dir.path());
  GOOGLESQL_ASSERT_OK(saved_metadata.Load());
  const MetadataStore::DatabaseInfo saved =
      saved_metadata.instances().at(instance).databases.at("roledb");
  ASSERT_EQ(saved.schema_change_batches.size(), 2);
  EXPECT_EQ(saved.schema_change_batches.back().statements, role_statements);

  // Replay the committed batches through the same DatabaseManager::Creation
  // path as emulator_main, with the original persistent storage directory.
  std::vector<std::vector<std::string>> statements;
  std::vector<backend::SchemaChangeOperation> batches;
  statements.reserve(saved.schema_change_batches.size());
  batches.reserve(saved.schema_change_batches.size());
  for (const auto& batch : saved.schema_change_batches) {
    statements.emplace_back();
    for (const std::string& statement : batch.statements) {
      if (!absl::StartsWithIgnoreCase(statement, "CREATE DATABASE")) {
        statements.back().push_back(statement);
      }
    }
    absl::Time batch_time = absl::InfinitePast();
    std::string parse_error;
    ASSERT_TRUE(absl::ParseTime(absl::RFC3339_full,
                                batch.schema_change_timestamp, &batch_time,
                                &parse_error))
        << parse_error;
    batches.push_back({.statements = statements.back(),
                       .proto_descriptor_bytes = batch.proto_descriptor_bytes,
                       .database_dialect = database_api::GOOGLE_STANDARD_SQL,
                       .schema_change_timestamp = batch_time,
                       .replaying_committed_ddl = true});
  }
  absl::Time create_time;
  std::string parse_error;
  ASSERT_TRUE(absl::ParseTime(absl::RFC3339_full, saved.create_time,
                              &create_time, &parse_error))
      << parse_error;
  Clock clock;
  DatabaseManager restarted_manager(&clock, data_dir.path());
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(auto creation,
                                 restarted_manager.ReserveDatabase(database));
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      auto replayed,
      creation->Build(
          batches,
          {.table_id = saved.id_counters.table_id,
           .column_id = saved.id_counters.column_id,
           .change_stream_id = saved.id_counters.change_stream_id},
          create_time));
  GOOGLESQL_ASSERT_OK(creation->Publish());
  const backend::Schema* schema = replayed->backend()->GetLatestSchema();
  ASSERT_NE(schema->FindRole("viewer"), nullptr);
  ASSERT_NE(schema->grants(), nullptr);
  EXPECT_EQ(schema->grants()->privileges().size(), 1);
  EXPECT_EQ(schema->grants()->memberships().size(), 1);
}

// Tests for CreateDatabase.

TEST_F(DatabaseApiTest, CreateDatabaseWithInvalidDatabaseName) {
  // Name less than 2 characters.
  EXPECT_THAT(CreateDatabase(test_instance_uri_, "a"),
              StatusIs(absl::StatusCode::kInvalidArgument));

  // Name greater than 30 characters.
  EXPECT_THAT(CreateDatabase(test_instance_uri_,
                             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"),
              StatusIs(absl::StatusCode::kInvalidArgument));

  // Only lowercase allowed.
  EXPECT_THAT(CreateDatabase(test_instance_uri_, "AAAAA"),
              StatusIs(absl::StatusCode::kInvalidArgument));

  // Non-alphanumeric characters are not allowed.
  EXPECT_THAT(CreateDatabase(test_instance_uri_, "aaaa!@#$aaa"),
              StatusIs(absl::StatusCode::kInvalidArgument));

  // Cannot end with hypen.
  EXPECT_THAT(CreateDatabase(test_instance_uri_, "aaaa-aaaa-"),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST_F(DatabaseApiTest, LimitDatabasePerInstance) {
  for (int i = 0; i < limits::kMaxDatabasesPerInstance; ++i) {
    GOOGLESQL_EXPECT_OK(CreateDatabase(test_instance_uri_,
                                       absl::StrCat(test_database_name_, i)));
  }
  // Creating the next database fails.
  EXPECT_THAT(CreateDatabase(test_instance_uri_, test_database_name_),
              StatusIs(absl::StatusCode::kResourceExhausted));
}

TEST_F(DatabaseApiTest, OverrideMaxDatabasePerInstanceLimit) {
  int custom_max_dbs_per_instance = 150;
  absl::SetFlag(&FLAGS_override_max_databases_per_instance,
                custom_max_dbs_per_instance);
  for (int i = 0; i < custom_max_dbs_per_instance; ++i) {
    GOOGLESQL_EXPECT_OK(CreateDatabase(test_instance_uri_,
                                       absl::StrCat(test_database_name_, i)));
  }
  // Creating the next database fails.
  EXPECT_THAT(CreateDatabase(test_instance_uri_, test_database_name_),
              StatusIs(absl::StatusCode::kResourceExhausted));
}

TEST_F(DatabaseApiTest, CreateDatabaseEmptyInitialSchema) {
  GOOGLESQL_EXPECT_OK(CreateDatabase(test_instance_uri_, test_database_name_));
}

TEST_F(DatabaseApiTest, CreateDatabaseWithInitialSchema) {
  GOOGLESQL_EXPECT_OK(CreateDatabase(test_instance_uri_, test_database_name_,
                                     {
                                         R"(
                                 CREATE TABLE test_table (
                                   int64_col INT64 NOT NULL,
                                   string_col STRING(MAX)
                                 ) PRIMARY KEY(int64_col)
                               )",
                                     }));
}

TEST_F(DatabaseApiTest, CreateDatabaseWithInvalidInitialSchema) {
  EXPECT_THAT(
      CreateDatabase(test_instance_uri_, test_database_name_, {"INVALID DDL"}),
      StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST_F(DatabaseApiTest, CreateDatabaseRefusesCustomerManagedEncryption) {
  const auto create = [&](const std::string& name,
                          const std::function<void(
                              database_api::EncryptionConfig*)>& mutate) {
    grpc::ClientContext context;
    database_api::CreateDatabaseRequest request;
    request.set_parent(test_instance_uri_);
    request.set_create_statement(
        absl::StrCat("CREATE DATABASE `", name, "`"));
    mutate(request.mutable_encryption_config());
    operations_api::Operation operation;
    return test_env()->database_admin_client()->CreateDatabase(
        &context, request, &operation);
  };
  const std::string key =
      "projects/p/locations/l/keyRings/r/cryptoKeys/k";

  // A customer-managed key is refused as it is for backups, and nothing is
  // created.
  EXPECT_THAT(create("cmek-single",
                     [&](database_api::EncryptionConfig* config) {
                       config->set_kms_key_name(key);
                     }),
              StatusIs(absl::StatusCode::kUnimplemented,
                       testing::HasSubstr("CUSTOMER_MANAGED_ENCRYPTION")));
  EXPECT_THAT(create("cmek-multi",
                     [&](database_api::EncryptionConfig* config) {
                       config->add_kms_key_names(key);
                     }),
              StatusIs(absl::StatusCode::kUnimplemented));
  database_api::Database database;
  EXPECT_THAT(
      GetDatabase(MakeDatabaseUri(test_instance_uri_, "cmek-single"),
                  &database),
      StatusIs(absl::StatusCode::kNotFound));

  // An empty encryption_config means Google default encryption and is still
  // accepted, as is no encryption_config at all.
  GOOGLESQL_EXPECT_OK(
      create("default-enc", [](database_api::EncryptionConfig*) {}));
  GOOGLESQL_EXPECT_OK(
      GetDatabase(MakeDatabaseUri(test_instance_uri_, "default-enc"),
                  &database));
  EXPECT_FALSE(database.has_encryption_config());
  EXPECT_EQ(database.encryption_info_size(), 0);
}

TEST_F(DatabaseApiTest, CreateDuplicateDatabaseReturnsAlreadyExists) {
  GOOGLESQL_EXPECT_OK(CreateDatabase(test_instance_uri_, test_database_name_));

  // Request to create same database.
  EXPECT_THAT(CreateDatabase(test_instance_uri_, test_database_name_),
              StatusIs(absl::StatusCode::kAlreadyExists));
}

TEST_F(DatabaseApiTest, CreateDatabaseWithoutInstanceReturnsNotFound) {
  EXPECT_THAT(CreateDatabase(
                  MakeInstanceUri(test_project_name_, "non-existent-instance"),
                  test_database_name_),
              StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(DatabaseApiTest, CreateDatabaseWithGSQLDialect) {
  GOOGLESQL_EXPECT_OK(CreateDatabase(
      test_instance_uri_, absl::StrCat(test_database_name_, "_gsql"),
      /* extra_statements = */ {},
      database_api::DatabaseDialect::GOOGLE_STANDARD_SQL));
}

TEST_F(DatabaseApiTest, CreateDatabaseWithPostgresDialectDisabledByDefault) {
  GOOGLESQL_EXPECT_OK(CreateDatabase(
      test_instance_uri_, absl::StrCat(test_database_name_, "_pg_1"),
      /* extra_statements = */ {}, database_api::DatabaseDialect::POSTGRESQL));
}

TEST_F(DatabaseApiTest, CreateDatabaseWithPostgresDialect) {
  test::ScopedEmulatorFeatureFlagsSetter enabled_flags(
      {.enable_postgresql_interface = true});
  GOOGLESQL_EXPECT_OK(CreateDatabase(
      test_instance_uri_, absl::StrCat(test_database_name_, "_pg_1"),
      /* extra_statements = */ {}, database_api::DatabaseDialect::POSTGRESQL));

  GOOGLESQL_EXPECT_OK(CreateDatabase(
      test_instance_uri_, absl::StrCat(test_database_name_, "_pg_2"),
      {
          R"(
                                   CREATE TABLE test_table (
                                     int64_col bigint not null primary key,
                                     string_col varchar(1024)
                                   )
                                 )",
      },
      database_api::DatabaseDialect::POSTGRESQL));
}

// Tests for ListDatabases.
TEST_F(DatabaseApiTest, DoesNotListDatabasesForUnknownInstance) {
  database_api::ListDatabasesResponse response;
  EXPECT_THAT(ListDatabases(
                  MakeInstanceUri(test_project_name_, "non-existent-instance"),
                  0 /*page_size*/, "" /*page_token*/, &response),
              StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(DatabaseApiTest, ListsEmptyDatabasesForNewInstance) {
  database_api::ListDatabasesResponse response;
  GOOGLESQL_EXPECT_OK(ListDatabases(test_instance_uri_, 0 /*page_size*/,
                                    "" /*page_token*/, &response));
  EXPECT_EQ(response.databases_size(), 0);
}

TEST_F(DatabaseApiTest, ListsCustomPageSizeDatabases) {
  // Create 5+3 = 8 databases test-database0, test-database1,...,
  // test-database7 in test-instance.
  int32_t page_size = 5;
  int32_t last_page_size = 3;
  for (int i = 0; i < page_size + last_page_size; i++) {
    GOOGLESQL_EXPECT_OK(CreateDatabase(test_instance_uri_,
                                       absl::StrCat(test_database_name_, i)));
  }

  // List databases from test-instance with page_size being 5, i.e., only 5
  // databases test-database0, test-database1,..., test-database4 should be
  // returned with next_page_token pointing to test-database5.
  database_api::ListDatabasesResponse response;
  GOOGLESQL_EXPECT_OK(ListDatabases(test_instance_uri_, page_size,
                                    "" /*page_token*/, &response));
  EXPECT_EQ(response.databases_size(), page_size);
  for (int i = 0; i < page_size; i++) {
    EXPECT_EQ(response.databases(i).name(),
              absl::StrCat(test_database_uri_, i));
  }
  EXPECT_EQ(response.next_page_token(),
            absl::StrCat(test_database_uri_, page_size));

  // Using the next_page_token pointing to test-database5, list next at most 5
  // databases test-database5, test-database6 and test-database7.
  database_api::ListDatabasesResponse response2;
  GOOGLESQL_EXPECT_OK(ListDatabases(test_instance_uri_, page_size,
                                    response.next_page_token(), &response2));
  EXPECT_EQ(response2.databases_size(), last_page_size);
  for (int i = 0; i < last_page_size; i++) {
    EXPECT_EQ(response2.databases(i).name(),
              absl::StrCat(test_database_uri_, i + page_size));
  }
  // No more databases left to be returned and thus next_page_token is not set.
  EXPECT_EQ(response2.next_page_token(), "");
}

// Tests for UpdateDatabaseDdl.

TEST_F(DatabaseApiTest, UpdateDatabaseDdlInvalidDatabaseUri) {
  GOOGLESQL_EXPECT_OK(CreateDatabase(test_instance_uri_, test_database_name_));

  // Invalid project name should return an error.
  auto instance_uri =
      MakeInstanceUri("non-existent-project", test_instance_name_);
  EXPECT_THAT(
      UpdateDatabaseDdl(MakeDatabaseUri(instance_uri, test_database_name_), {}),
      StatusIs(absl::StatusCode::kNotFound));

  // Invalid instance name should return an error.
  instance_uri = MakeInstanceUri(test_project_name_, "non-existent-instance");
  EXPECT_THAT(
      UpdateDatabaseDdl(MakeDatabaseUri(instance_uri, test_database_name_), {}),
      StatusIs(absl::StatusCode::kNotFound));

  // Invalid database name should return an error.
  EXPECT_THAT(
      UpdateDatabaseDdl(
          MakeDatabaseUri(test_instance_uri_, "non-existent-database"), {}),
      StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(DatabaseApiTest, UpdateDatabaseDdlPartialSuccess) {
  GOOGLESQL_EXPECT_OK(CreateTestDatabase());
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(const std::string session,
                                 CreateTestSession(/*multiplexed=*/false));

  spanner_api::CommitRequest commit_request = PARSE_TEXT_PROTO(R"pb(
    single_use_transaction { read_write {} }
    mutations {
      insert {
        table: "test_table"
        columns: "int64_col"
        columns: "string_col"
        values {
          values { string_value: "1" }
          values { string_value: "a" }
        }
        values {
          values { string_value: "2" }
          values { string_value: "a" }
        }
      }
    }
  )pb");
  *commit_request.mutable_session() = session;
  spanner_api::CommitResponse commit_response;
  GOOGLESQL_ASSERT_OK(Commit(commit_request, &commit_response));

  database_api::UpdateDatabaseDdlMetadata metadata;
  std::vector<std::string> statements = {R"(
     CREATE TABLE another_table (
       int64_col INT64 NOT NULL,
     ) PRIMARY KEY (int64_col)
  )",
                                         R"(
     CREATE UNIQUE INDEX test_index ON test_table(string_col)
  )"};

  EXPECT_THAT(UpdateDatabaseDdl(test_database_uri_, statements, &metadata),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       testing::HasSubstr(
                           "Found uniqueness violation on index test_index")));

  EXPECT_EQ(metadata.commit_timestamps_size(), 1);
  EXPECT_EQ(metadata.statements_size(), 2);
  for (int i = 0; i < metadata.statements_size(); ++i) {
    EXPECT_EQ(metadata.statements(i), statements[i]);
  }
}

TEST_F(DatabaseApiTest, GetDatabaseNonExistentDatabase) {
  database_api::Database database;
  EXPECT_THAT(GetDatabase(test_database_uri_, &database),
              StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(DatabaseApiTest, GetDatabase) {
  GOOGLESQL_EXPECT_OK(CreateDatabase(test_instance_uri_, test_database_name_));

  database_api::Database database;
  GOOGLESQL_EXPECT_OK(GetDatabase(test_database_uri_, &database));
  EXPECT_EQ(database.name(), test_database_uri_);
  EXPECT_EQ(database.database_dialect(),
            database_api::DatabaseDialect::GOOGLE_STANDARD_SQL);
}

TEST_F(DatabaseApiTest, GetDatabaseReportsDatabaseOptions) {
  GOOGLESQL_EXPECT_OK(CreateDatabase(test_instance_uri_, test_database_name_));

  database_api::Database database;
  GOOGLESQL_EXPECT_OK(GetDatabase(test_database_uri_, &database));
  EXPECT_EQ(database.version_retention_period(), "1h");
  EXPECT_TRUE(database.default_leader().empty());
  ASSERT_TRUE(database.has_earliest_version_time());
  EXPECT_EQ(database.earliest_version_time().SerializeAsString(),
            database.create_time().SerializeAsString());

  GOOGLESQL_EXPECT_OK(UpdateDatabaseDdl(
      test_database_uri_,
      {"ALTER DATABASE `test-database` SET OPTIONS "
       "(default_leader = 'us-east1')"}));
  GOOGLESQL_EXPECT_OK(UpdateDatabaseDdl(
      test_database_uri_,
      {"ALTER DATABASE `test-database` SET OPTIONS "
       "(version_retention_period = '2h')"}));

  GOOGLESQL_EXPECT_OK(GetDatabase(test_database_uri_, &database));
  EXPECT_EQ(database.version_retention_period(), "2h");
  EXPECT_EQ(database.default_leader(), "us-east1");

  GOOGLESQL_EXPECT_OK(UpdateDatabaseDdl(
      test_database_uri_,
      {"ALTER DATABASE `test-database` SET OPTIONS "
       "(version_retention_period = NULL)"}));
  GOOGLESQL_EXPECT_OK(GetDatabase(test_database_uri_, &database));
  EXPECT_EQ(database.version_retention_period(), "1h");
  EXPECT_EQ(database.default_leader(), "us-east1");
}

TEST_F(DatabaseApiTest, GetDatabaseWithGSQLDialect) {
  GOOGLESQL_EXPECT_OK(
      CreateDatabase(test_instance_uri_, test_database_name_, {},
                     database_api::DatabaseDialect::GOOGLE_STANDARD_SQL));

  database_api::Database database;
  GOOGLESQL_EXPECT_OK(GetDatabase(test_database_uri_, &database));
  EXPECT_EQ(database.name(), test_database_uri_);
  EXPECT_EQ(database.database_dialect(),
            database_api::DatabaseDialect::GOOGLE_STANDARD_SQL);
}

TEST_F(DatabaseApiTest, GetDatabaseWithPostgresDialect) {
  GOOGLESQL_EXPECT_OK(
      CreateDatabase(test_instance_uri_, test_database_name_, {},
                     database_api::DatabaseDialect::POSTGRESQL));

  database_api::Database database;
  GOOGLESQL_EXPECT_OK(GetDatabase(test_database_uri_, &database));
  EXPECT_EQ(database.name(), test_database_uri_);
  EXPECT_EQ(database.database_dialect(),
            database_api::DatabaseDialect::POSTGRESQL);
}

TEST_F(DatabaseApiTest, DropDatabaseInvalidInstance) {
  auto instance_uri =
      MakeInstanceUri(test_project_name_, "invalid-instance-name");
  EXPECT_THAT(DropDatabase(MakeDatabaseUri(instance_uri, test_database_name_)),
              StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(DatabaseApiTest, DropDatabase) {
  GOOGLESQL_EXPECT_OK(CreateDatabase(test_instance_uri_, test_database_name_));

  database_api::Database database;
  GOOGLESQL_EXPECT_OK(GetDatabase(test_database_uri_, &database));

  GOOGLESQL_EXPECT_OK(DropDatabase(test_database_uri_));

  EXPECT_THAT(GetDatabase(test_database_uri_, &database),
              StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(DatabaseApiTest, DropProtectionIsUpdatedAndEnforced) {
  GOOGLESQL_EXPECT_OK(CreateDatabase(test_instance_uri_, test_database_name_));

  database_api::UpdateDatabaseRequest enable;
  enable.mutable_database()->set_name(test_database_uri_);
  enable.mutable_database()->set_enable_drop_protection(true);
  enable.mutable_update_mask()->add_paths("enable_drop_protection");
  operations_api::Operation operation;
  grpc::ClientContext enable_context;
  GOOGLESQL_EXPECT_OK(test_env()->database_admin_client()->UpdateDatabase(
      &enable_context, enable, &operation));
  database_api::UpdateDatabaseMetadata operation_metadata;
  ASSERT_TRUE(operation.metadata().UnpackTo(&operation_metadata));
  EXPECT_EQ(operation_metadata.request().database().name(), test_database_uri_);
  EXPECT_EQ(operation_metadata.progress().progress_percent(), 100);
  EXPECT_TRUE(operation_metadata.progress().has_start_time());
  EXPECT_TRUE(operation_metadata.progress().has_end_time());

  database_api::Database database;
  GOOGLESQL_EXPECT_OK(GetDatabase(test_database_uri_, &database));
  EXPECT_TRUE(database.enable_drop_protection());
  EXPECT_THAT(DropDatabase(test_database_uri_),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  instance_api::DeleteInstanceRequest delete_request;
  delete_request.set_name(test_instance_uri_);
  protobuf_api::Empty delete_response;
  grpc::ClientContext delete_context;
  EXPECT_EQ(test_env()
                ->instance_admin_client()
                ->DeleteInstance(&delete_context, delete_request,
                                 &delete_response)
                .error_code(),
            grpc::StatusCode::FAILED_PRECONDITION);
  GOOGLESQL_EXPECT_OK(GetDatabase(test_database_uri_, &database));

  database_api::UpdateDatabaseRequest disable;
  disable.mutable_database()->set_name(test_database_uri_);
  disable.mutable_database()->set_enable_drop_protection(false);
  disable.mutable_update_mask()->add_paths("enable_drop_protection");
  grpc::ClientContext disable_context;
  GOOGLESQL_EXPECT_OK(test_env()->database_admin_client()->UpdateDatabase(
      &disable_context, disable, &operation));
  GOOGLESQL_EXPECT_OK(DropDatabase(test_database_uri_));
}

TEST_F(DatabaseApiTest, DropDatabaseIdempotent) {
  database_api::Database database;
  EXPECT_THAT(GetDatabase(test_database_uri_, &database),
              StatusIs(absl::StatusCode::kNotFound));

  GOOGLESQL_EXPECT_OK(DropDatabase(test_database_uri_));
}

TEST_F(DatabaseApiTest, DropDatabaseDeletesOperations) {
  // Create two databases and update the schema of the first one, which
  // registers a long-running operation per database and per schema update.
  GOOGLESQL_EXPECT_OK(CreateDatabase(test_instance_uri_, test_database_name_));
  GOOGLESQL_EXPECT_OK(UpdateDatabaseDdl(
      test_database_uri_,
      {"CREATE TABLE test_table (int64_col INT64) PRIMARY KEY(int64_col)"}));
  const std::string other_database_uri =
      MakeDatabaseUri(test_instance_uri_, "other-database");
  GOOGLESQL_EXPECT_OK(CreateDatabase(test_instance_uri_, "other-database"));

  GOOGLESQL_ASSERT_OK_AND_ASSIGN(std::vector<std::string> operation_names,
                       ListOperationNames(test_database_uri_));
  ASSERT_EQ(operation_names.size(), 2);
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(std::vector<std::string> other_operation_names,
                       ListOperationNames(other_database_uri));
  ASSERT_EQ(other_operation_names.size(), 1);

  GOOGLESQL_EXPECT_OK(DropDatabase(test_database_uri_));

  // The operations of the dropped database are gone, the operations of the
  // other database are not affected.
  for (const std::string& operation_name : operation_names) {
    operations_api::Operation operation;
    EXPECT_THAT(GetOperation(operation_name, &operation),
                StatusIs(absl::StatusCode::kNotFound));
  }
  EXPECT_THAT(ListOperationNames(test_database_uri_),
              IsOkAndHolds(testing::IsEmpty()));
  EXPECT_THAT(ListOperationNames(other_database_uri),
              IsOkAndHolds(other_operation_names));
}

TEST_F(DatabaseApiTest, UpdateAndGetDatabaseDDL) {
  std::vector<std::vector<std::string>> test_schemas = {
      {
          R"(CREATE TABLE test_table (
  int64_col INT64 NOT NULL,
  string_col STRING(MAX),
  ts TIMESTAMP OPTIONS (
    allow_commit_timestamp = true
  ),
) PRIMARY KEY(int64_col))"},
      {
          R"(CREATE TABLE test_table (
  int64_col INT64 NOT NULL,
  string_col STRING(MAX),
) PRIMARY KEY(int64_col))",
          R"(CREATE UNIQUE NULL_FILTERED INDEX test_index ON test_table(string_col))",
      },
      {
          R"(CREATE TABLE test_table (
  int64_col INT64 NOT NULL,
  string_col STRING(MAX),
) PRIMARY KEY(int64_col))"},
      {
          R"(CREATE TABLE test_table (
) PRIMARY KEY())"},
      {
          R"sql(CREATE PROTO BUNDLE (
  customer.app.State,
  customer.app.User,
))sql",
          R"sql(CREATE TABLE test_table (
  int64_col INT64 NOT NULL,
  string_col STRING(MAX),
  user_col `customer.app.User`,
  state_col `customer.app.State`,
) PRIMARY KEY(int64_col))sql"},
  };

  for (int i = 0; i < test_schemas.size(); ++i) {
    auto schema = test_schemas[i];
    GOOGLESQL_EXPECT_OK(
        CreateDatabase(test_instance_uri_, test_database_name_, schema));

    database_api::GetDatabaseDdlResponse response;
    GOOGLESQL_EXPECT_OK(GetDatabaseDdl(test_database_uri_, &response));

    for (int j = 0; j < schema.size(); ++j) {
      EXPECT_THAT(response.statements(j), schema[j]);
    }
    EXPECT_EQ(response.proto_descriptors(),
              i == test_schemas.size() - 1
                  ? GenerateProtoDescriptorBytesAsString()
                  : "");

    GOOGLESQL_EXPECT_OK(
        DropDatabase(MakeDatabaseUri(test_instance_uri_, test_database_name_)));
  }
}

TEST_F(DatabaseApiTest, GetDatabaseDdlIncludesIndexAddedByUpdateDdl) {
  std::vector<std::string> schema = {
      R"(CREATE TABLE test_table (
  int64_col INT64 NOT NULL,
  string_col STRING(MAX),
) PRIMARY KEY(int64_col))"};
  GOOGLESQL_EXPECT_OK(
      CreateDatabase(test_instance_uri_, test_database_name_, schema));

  GOOGLESQL_EXPECT_OK(UpdateDatabaseDdl(
      test_database_uri_,
      {R"(CREATE INDEX test_index ON test_table(string_col))"}));

  database_api::GetDatabaseDdlResponse response;
  GOOGLESQL_EXPECT_OK(GetDatabaseDdl(test_database_uri_, &response));

  ASSERT_EQ(response.statements_size(), 2);
  EXPECT_EQ(response.statements(0), schema[0]);
  EXPECT_EQ(response.statements(1),
            R"(CREATE INDEX test_index ON test_table(string_col))");
}

spanner_api::CommitRequest GenerateSequenceTableInsert(
    const std::string& session) {
  spanner_api::CommitRequest commit_request = PARSE_TEXT_PROTO(R"pb(
    single_use_transaction { read_write {} }
    mutations {
      insert {
        table: "test_table"
        columns: "col"
        values { values { string_value: "1" } }
        values { values { string_value: "2" } }
      }
    }
  )pb");
  *commit_request.mutable_session() = session;
  return commit_request;
}

TEST_F(DatabaseApiTest, CreateSameNameSequencesInTwoDatabases) {
  std::vector<std::string> schema = {
      R"(CREATE SEQUENCE test_sequence OPTIONS (
  sequence_kind = 'bit_reversed_positive'))",
      R"(CREATE TABLE test_table (
  id INT64 DEFAULT (GET_NEXT_SEQUENCE_VALUE(SEQUENCE test_sequence)),
  col INT64,
) PRIMARY KEY(id))"};
  GOOGLESQL_EXPECT_OK(CreateDatabase(test_instance_uri_, "test_db_1", schema));
  std::string database_uri_1 = MakeDatabaseUri(test_instance_uri_, "test_db_1");

  database_api::GetDatabaseDdlResponse response;
  GOOGLESQL_EXPECT_OK(GetDatabaseDdl(database_uri_1, &response));

  for (int i = 0; i < schema.size(); ++i) {
    EXPECT_THAT(response.statements(i), schema[i]);
  }

  GOOGLESQL_EXPECT_OK(CreateDatabase(test_instance_uri_, "test_db_2", schema));
  std::string database_uri_2 = MakeDatabaseUri(test_instance_uri_, "test_db_2");
  GOOGLESQL_EXPECT_OK(GetDatabaseDdl(database_uri_2, &response));

  for (int i = 0; i < schema.size(); ++i) {
    EXPECT_THAT(response.statements(i), schema[i]);
  }

  spanner_api::CommitResponse commit_response;
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      const std::string session_1,
      CreateTestSession(/*multiplexed=*/false, database_uri_1));
  GOOGLESQL_ASSERT_OK(
      Commit(GenerateSequenceTableInsert(session_1), &commit_response));

  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      const std::string session_2,
      CreateTestSession(/*multiplexed=*/false, database_uri_2));
  GOOGLESQL_ASSERT_OK(
      Commit(GenerateSequenceTableInsert(session_2), &commit_response));

  {
    absl::MutexLock lock(Sequence::SequenceMutex);
    ASSERT_EQ(Sequence::SequenceLastValues.size(), 2);
  }
}

}  // namespace

}  // namespace frontend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
