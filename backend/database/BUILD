#
# Copyright 2020 Google LLC
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("@rules_cc//cc:cc_test.bzl", "cc_test")

package(
    default_visibility = ["//:__subpackages__"],
)

licenses(["notice"])

cc_library(
    name = "database",
    srcs = [
        "database.cc",
    ],
    hdrs = [
        "database.h",
    ],
    deps = [
        "//backend/actions:manager",
        "//backend/common:ids",
        ":row_deletion_policy_sweeper",
        ":table_size_sampler",
        "//backend/database/change_stream:change_stream_partition_churner",
        "//backend/database/pg_oid_assigner",
        "//backend/datamodel:key",
        "//backend/datamodel:key_range",
        "//backend/locking:manager",
        "//backend/query:query_engine",
        "//backend/schema/catalog:proto_bundle",
        "//backend/schema/catalog:schema",
        "//backend/schema/catalog:versioned_catalog",
        "//backend/schema/graph:schema_graph",
        "//backend/schema/updater:schema_updater",
        "//backend/schema/updater:scoped_schema_change_lock",
        "//backend/storage",
        "//backend/storage:in_memory_storage",
        "//backend/storage:persistent_storage",
        "//backend/storage/iceberg:iceberg_storage",
        "//backend/stats:system_stats",
        "//backend/storage:sequence_state_store",
        "//backend/storage:user_split_point_store",
        "//backend/transaction:read_only_transaction",
        "//backend/transaction:read_write_transaction",
        "//common:clock",
        "//common:config",
        "//common:errors",
        "@com_google_absl//absl/functional:bind_front",
        "@com_google_absl//absl/memory",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:statusor",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:variant",
        "@com_google_googleapis//google/spanner/admin/database/v1:database_cc_proto",
        "@com_google_googlesql//googlesql/base:status",
        "@com_google_googlesql//googlesql/public:type",
    ],
)

cc_library(
    name = "table_size_sampler",
    srcs = [
        "table_size_sampler.cc",
    ],
    hdrs = [
        "table_size_sampler.h",
    ],
    deps = [
        "//backend/access:read",
        "//backend/datamodel:key_set",
        "//backend/schema/catalog:schema",
        "//backend/stats:system_stats",
        "//backend/transaction:read_only_transaction",
        "//backend/transaction:read_write_transaction",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/container:flat_hash_map",
        "@com_google_absl//absl/log",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:statusor",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_googlesql//googlesql/base:status",
    ],
)

cc_library(
    name = "row_deletion_policy_sweeper",
    srcs = [
        "row_deletion_policy_sweeper.cc",
    ],
    hdrs = [
        "row_deletion_policy_sweeper.h",
    ],
    deps = [
        "//backend/access:read",
        "//backend/access:write",
        "//backend/datamodel:key",
        "//backend/datamodel:key_set",
        "//backend/schema/catalog:schema",
        "//backend/schema/ddl:operations_cc_proto",
        "//backend/stats:system_stats",
        "//backend/transaction:read_only_transaction",
        "//backend/transaction:read_write_transaction",
        "@com_google_absl//absl/algorithm:container",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/log",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:statusor",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
        "@com_google_googlesql//googlesql/base:status",
        "@com_google_googlesql//googlesql/public:value",
    ],
)

cc_test(
    name = "row_deletion_policy_sweeper_test",
    srcs = [
        "row_deletion_policy_sweeper_test.cc",
    ],
    deps = [
        ":database",
        ":row_deletion_policy_sweeper",
        "//backend/access:read",
        "//backend/access:write",
        "//backend/actions:change_stream",
        "//backend/database/change_stream:change_stream_partition_churner",
        "//backend/datamodel:key",
        "//backend/datamodel:key_set",
        "//backend/schema/updater:schema_updater",
        "//backend/stats:system_stats",
        "//backend/transaction:read_only_transaction",
        "//backend/transaction:read_write_transaction",
        "//common:clock",
        "//common:config",
        "@com_github_google_benchmark//:benchmark",
        "@com_github_grpc_grpc//:grpc++",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/flags:flag",
        "@com_google_absl//absl/functional:bind_front",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:statusor",
        "@com_google_absl//absl/time",
        "@com_google_googlesql//googlesql/base:status",
        "@com_google_googlesql//googlesql/base/testing:status_matchers",
        "@com_google_googlesql//googlesql/public:value",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "database_test",
    srcs = [
        "database_test.cc",
    ],
    deps = [
        ":database",
        "//backend/access:read",
        "//backend/datamodel:key",
        "//backend/datamodel:key_set",
        "//backend/query:query_context",
        "//backend/query:query_engine",
        "//backend/schema/catalog:schema",
        "//backend/schema/updater:schema_updater",
        "//backend/stats:system_stats",
        "//backend/transaction:read_only_transaction",
        "//backend/transaction:read_write_transaction",
        "//common:clock",
        "//common:config",
        "//common:errors",
        "//tests/common:proto_matchers",
        "//tests/common:test_cc_proto",
        "@com_github_google_benchmark//:benchmark",
        "@com_github_grpc_grpc//:grpc++",
        "@com_google_absl//absl/container:flat_hash_map",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/flags:flag",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/strings",
        "@com_google_googlesql//googlesql/public:uuid_value",
        "@com_google_googlesql//googlesql/public:value",
        "@com_google_googlesql//googlesql/base/testing:status_matchers",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "iceberg_database_test",
    srcs = [
        "iceberg_database_test.cc",
    ],
    deps = [
        ":database",
        "//backend/access:read",
        "//backend/access:write",
        "//backend/datamodel:key",
        "//backend/datamodel:key_range",
        "//backend/datamodel:key_set",
        "//backend/schema/updater:schema_updater",
        "//backend/storage/iceberg:iceberg_storage",
        "//backend/transaction:read_only_transaction",
        "//backend/transaction:read_write_transaction",
        "//common:clock",
        "//common:config",
        "@com_google_absl//absl/flags:flag",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
        "@com_google_googlesql//googlesql/base/testing:status_matchers",
        "@com_google_googlesql//googlesql/public:json_value",
        "@com_google_googlesql//googlesql/public:numeric_value",
        "@com_google_googlesql//googlesql/public:value",
        "@json//:json",
    ],
)
