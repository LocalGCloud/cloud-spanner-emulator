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

#ifndef THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_DATABASE_DATABASE_H_
#define THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_DATABASE_DATABASE_H_

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "absl/types/variant.h"
#include "backend/actions/manager.h"
#include "backend/common/ids.h"
#include "backend/database/change_stream/change_stream_partition_churner.h"
#include "backend/database/pg_oid_assigner/pg_oid_assigner.h"
#include "backend/database/row_deletion_policy_sweeper.h"
#include "backend/database/table_size_sampler.h"
#include "backend/locking/manager.h"
#include "backend/query/query_engine.h"
#include "backend/schema/catalog/schema.h"
#include "backend/schema/catalog/versioned_catalog.h"
#include "backend/schema/updater/schema_updater.h"
#include "backend/stats/system_stats_collector.h"
#include "backend/storage/sequence_state_store.h"
#include "backend/storage/storage.h"
#include "backend/storage/user_split_point_store.h"
#include "backend/transaction/options.h"
#include "backend/transaction/read_only_transaction.h"
#include "backend/transaction/read_write_transaction.h"
#include "common/clock.h"
#include "google/spanner/admin/database/v1/common.pb.h"
#include "googlesql/public/type.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {

namespace database_api = ::google::spanner::admin::database::v1;

// Database represents a database in the emulator backend.
//
// Database largely ties together various subsystems - transactions, locking,
// schemas, queries, storage etc. and acts as a container for these subsystems.
class Database {
 public:
  // ID counter values for persistence. Used to seed generators on restore
  // so that IDs don't collide with data already written to LevelDB.
  struct IdCounterValues {
    int64_t table_id = 0;
    int64_t column_id = 0;
    int64_t change_stream_id = 0;
  };

  // Constructs a fully initialized database with schema created using
  // create_statements. Returns an error if create_statements are invalid, or if
  // failed to create the database.
  static absl::StatusOr<std::unique_ptr<Database>> Create(
      Clock* clock, std::string_view database_id,
      const SchemaChangeOperation& schema_change_operation);

  // Overload that seeds ID generators from persisted counter values.
  // Used during restore to ensure IDs don't collide with existing data.
  static absl::StatusOr<std::unique_ptr<Database>> Create(
      Clock* clock, std::string_view database_id,
      const SchemaChangeOperation& schema_change_operation,
      const IdCounterValues& id_counters);

  // Overload that uses storage_namespace as the persistent-storage identity.
  // Frontend callers pass the validated full database resource name; isolated
  // backend tests continue to use the database ID through the overload above.
  static absl::StatusOr<std::unique_ptr<Database>> Create(
      Clock* clock, std::string_view database_id,
      const SchemaChangeOperation& schema_change_operation,
      const IdCounterValues& id_counters,
      std::string_view storage_namespace);

  // Replays committed schema-change requests with their original descriptor
  // bundles before advancing ID generators to persisted high-water marks.
  static absl::StatusOr<std::unique_ptr<Database>> Create(
      Clock* clock, std::string_view database_id,
      const std::vector<SchemaChangeOperation>& schema_change_operations,
      const IdCounterValues& id_counters,
      std::string_view storage_namespace);

  // Returns a lexically safe storage directory below data_dir.
  static absl::StatusOr<std::string> PersistentStorageDirectory(
      std::string_view data_dir, std::string_view storage_namespace);

  // Deletes the resource-scoped persistent database root. Callers must release
  // every live Database handle before invoking this method.
  static absl::Status DeletePersistentStorageDirectory(
      std::string_view data_dir, std::string_view storage_namespace);

  // Returns the current ID counter values for persistence.
  IdCounterValues GetIdCounterValues() const;

  // A persistent-storage checkpoint written by CreateBackupCheckpoint.
  struct BackupCheckpoint {
    // The externally consistent time at which the checkpoint was taken.
    absl::Time capture_time;
    // The schema in effect at the checkpoint's version time.
    const Schema* schema = nullptr;
    // Key and value bytes of the checkpointed versions committed after the
    // requested changed_since time.
    int64_t changed_bytes = 0;
  };

  // Writes an immutable persistent-storage checkpoint serialized between
  // commits. The checkpoint keeps the versions committed at or before
  // version_time, which must not be later than now, so it holds the database
  // as of version_time.
  absl::StatusOr<BackupCheckpoint> CreateBackupCheckpoint(
      const std::string& output_dir,
      absl::Time version_time = absl::InfiniteFuture(),
      absl::Time changed_since = absl::InfiniteFuture()) const;

  ~Database();

  // Creates a read only transaction attached to this database.
  absl::StatusOr<std::unique_ptr<ReadOnlyTransaction>>
  CreateReadOnlyTransaction(const ReadOnlyOptions& options);

  // Creates a read write transaction attached to this database.
  absl::StatusOr<std::unique_ptr<ReadWriteTransaction>>
  CreateReadWriteTransaction(const ReadWriteOptions& options,
                             const RetryState& retry_state);

  // Updates the schema for this database.
  //
  // All schema changes are applied synchronously and transactionally.
  // If there are any transactions or other schema changes already in progress,
  // incoming schema change requests will be rejected with a FAILED_PRECONDITION
  // error.
  //
  // DDL statements in `schema_change_operation.statements` are applied
  // one-by-one until they either all succeed or the first failure is
  // encoutered.
  //
  // On return `num_successful_statements` will contain the number of
  // successfully applied DDL statements and `commit_timestamp` will contain the
  // timestamp at which they were applied.
  //
  // If all the statements in `schema_change_operation.statements` are applied
  // succesfully, both `backfill_status` and the returned status will be set to
  // absl::OkStatus().
  //
  // If all the statements are semantically valid then the return status will
  // be absl::OkStatus(). Otherwise, a non-ok absl::Status will be returned for
  // the first statement that is found to be invalid. In case of a non-ok
  // return status the output parameters (including the `backfill_status`)
  // may not be set.
  //
  // If all the statements are found to be semantically valid, but an error is
  // encountered while processing the backfill/verification actions for the
  // statements, then the first such error will be returned in
  // `backfill_status`.
  absl::Status UpdateSchema(
      const SchemaChangeOperation& schema_change_operation,
      int* num_succesful_statements, absl::Time* commit_timestamp,
      absl::Status* backfill_status);

  // Applies a schema change while holding the schema-change transaction lock.
  // It checkpoints storage, publishes the rollback intent, applies the
  // mutation, and calls `schema_change_applied` before releasing the lock.
  absl::Status UpdateSchemaWithRollbackCheckpoint(
      const SchemaChangeOperation& schema_change_operation,
      const std::string& rollback_directory,
      const std::function<absl::Status()>& rollback_checkpoint_ready,
      const std::function<absl::Status()>& schema_change_applied,
      int* num_succesful_statements, absl::Time* commit_timestamp,
      absl::Status* backfill_status);

  // Quarantines a live database whose durable control state may require
  // checkpoint restoration. New transactions fail until process restart.
  void MarkRestoreRequired();
  bool restore_required() const;

  // Retrives the current version of the schema.
  const Schema* GetLatestSchema() const;

  // Moving lower bound used by version retention checks.
  absl::Time VersionRetentionFloor() const;

  // Used to execute queries against the database.
  QueryEngine* query_engine() { return query_engine_.get(); }

  // Collects the statistics served by the SPANNER_SYS tables.
  SystemStatsCollector* stats_collector() { return stats_collector_.get(); }

  // Returns the database dialect.
  database_api::DatabaseDialect dialect() { return dialect_; }

  ChangeStreamPartitionChurner* get_change_stream_partition_churner() {
    return change_stream_partition_churner_.get();
  }

  PgOidAssigner* get_pg_oid_assigner() { return pg_oid_assigner_.get(); }

  RowDeletionPolicySweeper* get_row_deletion_policy_sweeper() {
    return row_deletion_policy_sweeper_.get();
  }

  TableSizeSampler* table_size_sampler() { return table_size_sampler_.get(); }

  // Adds split points requested with AddSplitPoints. They are kept in storage,
  // so they survive a restart with --data_dir, and SPANNER_SYS.USER_SPLIT_POINTS
  // shows them until they expire. The emulator does not split its storage.
  absl::Status AddSplitPoints(const std::vector<UserSplitPoint>& split_points);

  // Flushes any pending persistent storage checkpoints (e.g. Apache Iceberg v3
  // + Parquet snapshots) before graceful process termination.
  void FlushPersistentStorage();

 private:
  Database();
  // Delete copy and assignment operators since database shouldn't be copyable.
  Database(const Database&) = delete;
  Database& operator=(const Database&) = delete;

  SchemaChangeContext GetSchemaChangeContext();
  absl::Status UpdateSchemaInternal(
      const SchemaChangeOperation& schema_change_operation,
      const std::string* rollback_directory,
      const std::function<absl::Status()>* rollback_checkpoint_ready,
      const std::function<absl::Status()>* schema_change_applied,
      int* num_succesful_statements, absl::Time* commit_timestamp,
      absl::Status* backfill_status);

  // Clock to provide commit timestamps.
  Clock* clock_;

  // Holds the database id.
  std::string database_id_;
  std::atomic<bool> restore_required_{false};

  // Unique ID generator for TransactionID.
  TransactionIDGenerator transaction_id_generator_;

  // Unique ID generator for storage TableIDs.
  TableIDGenerator table_id_generator_;

  // Unique ID generator for storage ChangeStreamIDs.
  ChangeStreamIDGenerator change_stream_id_generator_;

  // Unique ID generator for storage QueueIDs.
  QueueIDGenerator queue_id_generator_;

  // Unique ID generator for storage ColumnIDs.
  ColumnIDGenerator column_id_generator_;

  // Underlying storage for the database.
  std::unique_ptr<Storage> storage_;

  // Sequence counters kept in storage_, so they survive restarts.
  std::unique_ptr<SequenceStateStore> sequence_state_store_;

  // User split points kept in storage_, so they survive restarts.
  std::unique_ptr<UserSplitPointStore> user_split_point_store_;

  // Statistics of user operations. Outlives the lock manager and the query
  // engine, which report to it.
  std::unique_ptr<SystemStatsCollector> stats_collector_;

  // Lock management.
  std::unique_ptr<LockManager> lock_manager_;

  // Type factory used for all GoogleSQL operations on this database.
  mutable absl::Mutex type_lookup_mu_;
  std::unique_ptr<googlesql::TypeFactory> type_factory_;

  // Versioned catalog of this database.
  std::unique_ptr<VersionedCatalog> versioned_catalog_;

  // Query engine of the database.
  std::unique_ptr<QueryEngine> query_engine_;

  // Maintains an action registry per schema.
  std::unique_ptr<ActionManager> action_manager_;

  // The database dialect.
  database_api::DatabaseDialect dialect_;

  std::unique_ptr<ChangeStreamPartitionChurner>
      change_stream_partition_churner_;

  // Assigns OIDs to database objects when dialect is POSTGRESQL.
  std::unique_ptr<PgOidAssigner> pg_oid_assigner_;

  // Samples table sizes for SPANNER_SYS. Declared after the members it uses
  // so that it is destroyed, stopping its thread, before them.
  std::unique_ptr<TableSizeSampler> table_size_sampler_;

  // Deletes rows expired by row deletion policies. Declared last so that it
  // is destroyed first, stopping its thread before the members it uses.
  std::unique_ptr<RowDeletionPolicySweeper> row_deletion_policy_sweeper_;
};

}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google

#endif  // THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_DATABASE_DATABASE_H_
