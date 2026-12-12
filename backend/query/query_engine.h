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

#ifndef THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_QUERY_QUERY_ENGINE_H_
#define THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_QUERY_QUERY_ENGINE_H_

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "google/protobuf/struct.pb.h"
#include "google/spanner/v1/query_plan.pb.h"
#include "google/spanner/v1/spanner.pb.h"
#include "googlesql/public/analyzer_options.h"
#include "googlesql/public/type.h"
#include "googlesql/public/value.h"
#include "googlesql/resolved_ast/resolved_ast.h"
#include "absl/container/flat_hash_map.h"
#include "absl/memory/memory.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"
#include "backend/query/catalog.h"
#include "backend/query/change_stream/change_stream_query_validator.h"
#include "backend/query/function_catalog.h"
#include "backend/query/query_context.h"
#include "backend/query/queue/queryable_queue_tvfs.h"
#include "backend/schema/catalog/schema.h"
#include "backend/stats/operation_stats.h"
#include "backend/stats/system_stats_collector.h"
#include "absl/status/status.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {

// Query specifies the input of a query request.
struct Query {
  // The SQL string to be executed.
  std::string sql;

  // The query parameters. Values in this map have already been deserialized as
  // their type was provided in the query.
  std::map<std::string, googlesql::Value> declared_params;

  // Parameters that did not have a type supplied. They will be deserialized in
  // the backend once the GoogleSQL analyzer provides types.
  std::map<std::string, google::protobuf::Value> undeclared_params;

  // Secure context parameters for Parameterized Secure Views.
  absl::flat_hash_map<std::string, google::protobuf::Value> secure_context;

  // If not empty,the current query is an internal query against a non public
  // partition or data table of this change stream
  std::optional<std::string> change_stream_internal_lookup;

  // Optional metadata for long-running RECEIVE_<queue> streaming queries.
  QueueReceiveMetadata* queue_receive_metadata = nullptr;
};

// Returns true if the given query is a DML statement.
bool IsDMLQuery(const std::string& query);

// Returns the returning clause of a DML statement.
const googlesql::ResolvedReturningClause* GetReturningClause(
    const googlesql::ResolvedStatement* resolved_statement);

// QueryResult specifies the output of a query request.
// The rows that an `EXPORT DATA OPTIONS (format = "CLOUD_SPANNER", ...)`
// statement writes back to the database, and how to write them.
struct SpannerExport {
  std::string table;
  // True for write_mode 'upsert_ignore_all', false for 'update_ignore_all'.
  bool upsert = false;
  std::vector<std::string> columns;
  std::vector<std::vector<googlesql::Value>> rows;
};

struct QueryResult {
  // A row cursor containing the query result rows. It's null for DML requests
  // with returning clause.
  std::unique_ptr<RowCursor> rows;

  // Map containing the types of all query parameters.
  googlesql::QueryParametersMap parameter_types;

  // The number of modified rows.
  int64_t modified_row_count = 0;

  // The number of rows in the returned row cursor.
  int64_t num_output_rows = 0;

  // Query execution elapsed time.
  absl::Duration elapsed_time;

  // CPU time spent on the statement, and the part of the elapsed time spent
  // analyzing and validating it.
  absl::Duration cpu_time;
  absl::Duration plan_creation_time;

  // The rows that the statement read from tables, and the logical size of the
  // rows it returned.
  int64_t rows_scanned = 0;
  int64_t bytes_returned = 0;

  // The tables and columns that the statement read and wrote.
  AccessFootprint footprint;

  // The query plan, in the PLAN, PROFILE and WITH_PLAN_AND_STATS modes. In
  // PROFILE mode, it includes execution statistics.
  std::optional<v1::QueryPlan> query_plan;

  // Set for EXPORT DATA statements that write their rows back to Spanner.
  // Like production, the write is not part of the statement's transaction, so
  // the caller performs it.
  std::optional<SpannerExport> spanner_export;

  // Set when placement DML restrictions apply and the statement inserted into
  // or deleted from this placement table. Such a statement must be the only
  // statement in its transaction.
  std::optional<std::string> placement_sole_statement_table;
};

// QueryEngine handles SQL-related requests.
class QueryEngine {
 public:
  explicit QueryEngine(googlesql::TypeFactory* type_factory,
                       const Schema* schema)
      : type_factory_(type_factory),
        function_catalog_(type_factory,
                          kCloudSpannerEmulatorFunctionCatalogName, schema) {}

  // Returns the name of the table that a given DML query modifies.
  absl::StatusOr<std::string> GetDmlTargetTable(const Query& query,
                                                const Schema* schema) const;

  // Executes a SQL query (SELECT query or DML).
  // Skip execution if validate_only is true.
  absl::StatusOr<QueryResult> ExecuteSql(const Query& query,
                                         const QueryContext& context) const;

  // Executes a SQL query (SELECT query or DML) using the given query mode.
  absl::StatusOr<QueryResult> ExecuteSql(
      const Query& query, const QueryContext& context,
      v1::ExecuteSqlRequest_QueryMode query_mode) const;

  absl::StatusOr<QueryResult> ExecuteInsertOnConflictDml(
      const Query& query,
      const googlesql::ResolvedStatement* resolved_statement,
      const std::map<std::string, googlesql::Value>& params,
      google::spanner::emulator::backend::Catalog& catalog,
      googlesql::AnalyzerOptions& analyzer_options,
      const QueryContext& context) const;

  // Returns OK if query is partitionable.
  absl::Status IsPartitionable(const Query& query,
                               const QueryContext& context) const;

  // Returns the name of the placement table that `query` inserts into or
  // deletes from, or nullopt if it is not an INSERT or DELETE on a placement
  // table. Such a statement must be the only statement in a read-write
  // transaction.
  absl::StatusOr<std::optional<std::string>> GetPlacementInsertOrDeleteTable(
      const Query& query, const Schema* schema) const;

  // Returns OK if the 'query' is a DML statement that can be executed through
  // partitioned DML.
  absl::Status IsValidPartitionedDML(const Query& query,
                                     const QueryContext& context) const;

  // Returns an empty change stream metadata if current query is a valid regular
  // query. Returns the complete change stream metadata if current query is a
  // valid change stream query. Returns corresponding error status if current
  // query is an invalid regular query, a non-change stream tvf query or an
  // invalid change stream tvf query.
  static absl::StatusOr<ChangeStreamQueryValidator::ChangeStreamMetadata>
  TryGetChangeStreamMetadata(const Query& query, const Schema* schema,
                             bool in_read_write_txn = false);

  googlesql::TypeFactory* type_factory() const { return type_factory_; }

  const FunctionCatalog* function_catalog() const { return &function_catalog_; }

  void SetLatestSchemaForFunctionCatalog(const Schema* schema) {
    function_catalog_.SetLatestSchema(schema);
  }

  void SetSequenceStateStoreForFunctionCatalog(SequenceStateStore* store) {
    function_catalog_.SetSequenceStateStore(store);
  }

  // Sets the collector that serves the SPANNER_SYS statistics tables.
  void SetSystemStatsCollector(const SystemStatsCollector* stats_collector) {
    stats_collector_ = stats_collector;
  }

  // Returns the queue message lease tracker shared by all queries and
  // transactions of this database.
  QueueQueryManager* queue_query_manager() const {
    return &queue_query_manager_;
  }

 private:
  static std::string GetTimeZone(const Schema* schema);

  googlesql::TypeFactory* type_factory_;
  FunctionCatalog function_catalog_;
  const SystemStatsCollector* stats_collector_ = nullptr;
  // Tracks message leases across RECEIVE_/RENEWLEASE_ TVF executions and
  // releases them when messages are acknowledged or deleted.
  mutable QueueQueryManager queue_query_manager_;
};

}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google

#endif  // THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_QUERY_QUERY_ENGINE_H_
