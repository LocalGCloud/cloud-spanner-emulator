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

#ifndef THIRD_PARTY_CLOUD_SPANNER_EMULATOR_COMMON_CONFIG_H_
#define THIRD_PARTY_CLOUD_SPANNER_EMULATOR_COMMON_CONFIG_H_

#include <string>

#include "absl/flags/declare.h"
#include "absl/time/time.h"

ABSL_DECLARE_FLAG(bool, disable_query_key_filter_pushdown);

namespace google {
namespace spanner {
namespace emulator {
namespace config {

// The address at which the emulator will serve gRPC requests.
std::string grpc_host_port();

// If true, gRPC requests and response messages are streamed to the INFO log.
bool should_log_requests();

// Returns true if fault injection is enabled.
bool fault_injection_enabled();

// If true, then queries that use NULL_FILTERED indexes will be answered.
//
// Note: The emulator cannot be used to validate the behavior of NULL_FILTERED
// indexes. Before disabling this check, please ensure that you have tested the
// queries that use null filtered indexes against production Cloud Spanner.
//
// Please consider using the query hint
// `@{spanner_emulator.disable_query_null_filtered_index_check=true}` to disable
// this check per query, instead of disabling this check for all the queries at
// once.
bool disable_query_null_filtered_index_check();

// If true, a query scan reads every row of a table and leaves all filtering to
// the query evaluator. By default, equality and IN filters on the leading
// primary key columns narrow the read to the keys that can match.
bool disable_query_key_filter_pushdown();

// If true, the SPANNER_SYS statistics tables also show the interval that is
// still in progress. Production Cloud Spanner shows only intervals that have
// ended, so statistics appear up to one interval after an operation.
bool spanner_sys_expose_open_interval();

void set_spanner_sys_expose_open_interval(bool expose);

// If true, read-write transactions enforce the production geo-partitioning
// (placement) DML limits: an INSERT or DELETE on a placement table must be the
// only statement in its transaction, and WHERE clauses may reference only the
// primary key columns of placement tables.
bool enforce_placement_dml_restrictions();

void set_enforce_placement_dml_restrictions(bool enforce);

// The probability that a transaction that requests a lock held by an older
// transaction tries to abort that transaction instead of waiting for it. The
// attempt succeeds only if the older transaction is not executing a request.
// A higher value gives higher priority to new transactions. A value of zero
// means that locks follow wound-wait: a younger transaction always waits for
// an older one. Requests that cannot wait, such as schema changes, abort the
// holder with this probability or abort themselves.
int abort_current_transaction_probability();

void set_abort_current_transaction_probability(int probability);

// How long a read-write transaction waits for a lock that an older transaction
// holds before it aborts. An older transaction never waits for a younger one:
// it aborts (wounds) the younger holder instead. Zero means that a transaction
// that requests a conflicting lock aborts at once instead of waiting.
absl::Duration lock_wait_timeout();

void set_lock_wait_timeout_ms(int milliseconds);

// Returns the directory path for persistent data storage.
// When empty (default), the emulator uses in-memory storage.
// When set, the emulator uses persistent storage selected by storage_backend().
std::string data_dir();

// Persistent storage backend when --data_dir is set:
//   "auto" (default): uses Apache Iceberg v3 + Parquet + WAL for new
//                     directories and auto-detects legacy LevelDB directories.
//   "iceberg":        always uses Apache Iceberg v3 + Parquet + WAL.
//   "leveldb":        always uses legacy LevelDB persistent storage.
std::string storage_backend();

void set_storage_backend(const std::string& backend);

// If true, fsync each WAL commit frame in the Iceberg storage backend.
bool wal_fsync();

// If true, a database that fails to restore from --data_dir at startup (for
// example due to a data-integrity violation discovered only at reload time)
// is quarantined: its on-disk storage directory is moved aside under
// --data_dir/.quarantine and its metadata.json entry is removed, so it no
// longer blocks subsequent startups. Every other instance/database is always
// restored normally regardless of this flag; this only controls whether a
// database that fails to restore is left in place (default, so an operator
// can inspect it) or cleaned up automatically.
bool repair_corrupted_databases();

// How often each database deletes the rows that its row deletion policies
// (TTL) have expired. A zero or negative interval disables the background
// deletion.
absl::Duration row_deletion_policy_sweep_interval();

void set_row_deletion_policy_sweep_interval_seconds(int seconds);

}  // namespace config
}  // namespace emulator
}  // namespace spanner
}  // namespace google

#endif  // THIRD_PARTY_CLOUD_SPANNER_EMULATOR_COMMON_FLAGS_H_
