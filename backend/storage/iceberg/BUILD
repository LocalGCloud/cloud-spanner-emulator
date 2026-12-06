#
# Copyright 2026 Google LLC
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
    name = "wal",
    srcs = ["wal.cc"],
    hdrs = ["wal.h"],
    deps = [
        "//backend/common:ids",
        "//backend/datamodel:key",
        "//backend/datamodel:key_range",
        "//backend/storage:value_codec",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:statusor",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:cord",
        "@com_google_absl//absl/time",
        "@com_google_crc32c//:crc32c",
        "@com_google_googlesql//googlesql/base:status",
        "@com_google_googlesql//googlesql/public:value",
    ],
)

cc_library(
    name = "parquet_codec",
    srcs = ["parquet_codec.cc"],
    hdrs = ["parquet_codec.h"],
    deps = [
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:statusor",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:cord",
        "@com_google_googlesql//googlesql/base:status",
        "@com_google_snappy//:snappy",
        "@net_zstd//:zstdlib",
        "@zlib",
    ],
)

cc_library(
    name = "iceberg_table",
    srcs = ["iceberg_table.cc"],
    hdrs = ["iceberg_table.h"],
    deps = [
        ":parquet_codec",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:statusor",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:cord",
        "@com_google_googlesql//googlesql/base:status",
        "@json//:json",
    ],
)

cc_library(
    name = "iceberg_storage",
    srcs = ["iceberg_storage.cc"],
    hdrs = ["iceberg_storage.h"],
    deps = [
        ":iceberg_table",
        ":parquet_codec",
        ":wal",
        "//backend/common:ids",
        "//backend/datamodel:key",
        "//backend/datamodel:key_range",
        "//backend/schema/catalog:schema",
        "//backend/storage:in_memory_storage",
        "//backend/storage:iterator",
        "//backend/storage:storage",
        "//backend/storage:value_codec",
        "//third_party/spanner_pg/datatypes/extended:pg_jsonb_type",
        "//third_party/spanner_pg/datatypes/extended:pg_numeric_type",
        "//third_party/spanner_pg/datatypes/extended:spanner_extended_type",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/log",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:statusor",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:cord",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_googleapis//google/spanner/v1:spanner_cc_proto",
        "@com_google_googlesql//googlesql/base:status",
        "@com_google_googlesql//googlesql/public:json_value",
        "@com_google_googlesql//googlesql/public:numeric_value",
        "@com_google_googlesql//googlesql/public:simple_token_list",
        "@com_google_googlesql//googlesql/public:uuid_value",
        "@com_google_googlesql//googlesql/public:value",
        "@com_google_googlesql//googlesql/public/types",
        "@json//:json",
    ],
)

cc_test(
    name = "iceberg_storage_test",
    srcs = ["iceberg_storage_test.cc"],
    deps = [
        ":iceberg_storage",
        ":iceberg_table",
        ":parquet_codec",
        ":wal",
        "//backend/datamodel:key",
        "//backend/datamodel:key_range",
        "//backend/schema/catalog:schema",
        "//backend/storage:iterator",
        "//tests/common:proto_matchers",
        "//third_party/spanner_pg/src/backend:backend_with_stub_shims",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
        "@com_google_googlesql//googlesql/base/testing:status_matchers",
        "@com_google_googlesql//googlesql/public:value",
        "@json//:json",
    ],
)
