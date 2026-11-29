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
    name = "iterator",
    hdrs = [
        "iterator.h",
    ],
    deps = [
        "//backend/datamodel:key",
        "@com_google_absl//absl/status",
        "@com_google_googlesql//googlesql/public:value",
    ],
)

cc_library(
    name = "storage",
    hdrs = [
        "storage.h",
    ],
    deps = [
        ":iterator",
        ":value_codec",
        "//backend/common:ids",
        "//backend/datamodel:key",
        "//backend/datamodel:key_range",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/time",
        "@com_google_googlesql//googlesql/public:numeric_value",
        "@com_google_googlesql//googlesql/public:value",
    ],
)

cc_library(
    name = "in_memory_storage",
    srcs = ["in_memory_storage.cc"],
    hdrs = [
        "in_memory_storage.h",
    ],
    deps = [
        ":in_memory_iterator",
        ":iterator",
        ":storage",
        "//backend/common:ids",
        "//backend/datamodel:key",
        "//backend/datamodel:key_range",
        "//common:errors",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/time",
        "@com_google_googlesql//googlesql/public:value",
    ],
)

cc_library(
    name = "sequence_state_store",
    srcs = ["sequence_state_store.cc"],
    hdrs = ["sequence_state_store.h"],
    deps = [
        ":storage",
        "//backend/common:ids",
        "//backend/datamodel:key",
        "@com_google_absl//absl/base:no_destructor",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:statusor",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_googlesql//googlesql/public:value",
    ],
)

cc_library(
    name = "user_split_point_store",
    srcs = ["user_split_point_store.cc"],
    hdrs = ["user_split_point_store.h"],
    deps = [
        ":storage",
        "//backend/common:ids",
        "//backend/datamodel:key",
        "//backend/datamodel:key_range",
        "//backend/stats:system_stats",
        "@com_google_absl//absl/base:no_destructor",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:statusor",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_googlesql//googlesql/base:status",
        "@com_google_googlesql//googlesql/public:value",
    ],
)

cc_test(
    name = "user_split_point_store_test",
    srcs = ["user_split_point_store_test.cc"],
    deps = [
        ":in_memory_storage",
        ":user_split_point_store",
        "//backend/stats:system_stats",
        # The PG value types link the PostgreSQL backend, which needs its
        # catalog shims; these tests use no catalog, so the stubs do.
        "//third_party/spanner_pg/src/backend:backend_with_stub_shims",
        "@com_google_absl//absl/time",
        "@com_google_googlesql//googlesql/base/testing:status_matchers",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "sequence_state_store_test",
    srcs = ["sequence_state_store_test.cc"],
    deps = [
        ":in_memory_storage",
        ":sequence_state_store",
        # The PG value types link the PostgreSQL backend, which needs its
        # catalog shims; these tests use no catalog, so the stubs do.
        "//third_party/spanner_pg/src/backend:backend_with_stub_shims",
        "@com_google_absl//absl/status",
        "@com_google_googlesql//googlesql/base/testing:status_matchers",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "in_memory_storage_test",
    srcs = [
        "in_memory_storage_test.cc",
    ],
    deps = [
        ":in_memory_storage",
        ":iterator",
        "//backend/datamodel:key_range",
        # The PG value types link the PostgreSQL backend, which needs its
        # catalog shims; these tests use no catalog, so the stubs do.
        "//third_party/spanner_pg/src/backend:backend_with_stub_shims",
        "//tests/common:proto_matchers",
        "@com_github_google_benchmark//:benchmark",
        "@com_github_grpc_grpc//:grpc++",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/time",
        "@com_google_googlesql//googlesql/base/testing:status_matchers",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "in_memory_iterator",
    srcs = ["in_memory_iterator.cc"],
    hdrs = [
        "in_memory_iterator.h",
    ],
    deps = [
        ":iterator",
        "//backend/datamodel:key",
        "@com_google_absl//absl/status",
        "@com_google_googlesql//googlesql/public:value",
    ],
)

cc_library(
    name = "key_codec",
    srcs = ["key_codec.cc"],
    hdrs = ["key_codec.h"],
    deps = [
        "//backend/datamodel:key",
        "@com_google_absl//absl/time",
        "@com_google_googlesql//googlesql/public:uuid_value",
        "@com_google_googlesql//googlesql/public:value",
    ],
)

cc_library(
    name = "value_codec",
    srcs = ["value_codec.cc"],
    hdrs = ["value_codec.h"],
    deps = [
        "//third_party/spanner_pg/datatypes/extended:pg_jsonb_type",
        "//third_party/spanner_pg/datatypes/extended:pg_numeric_type",
        "//third_party/spanner_pg/datatypes/extended:spanner_extended_type",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:statusor",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:cord",
        "@com_google_absl//absl/time",
        "@com_google_googleapis//google/spanner/v1:spanner_cc_proto",
        "@com_google_googlesql//googlesql/base:status",
        "@com_google_googlesql//googlesql/public:json_value",
        "@com_google_googlesql//googlesql/public:numeric_value",
        "@com_google_googlesql//googlesql/public:simple_token_list",
        "@com_google_googlesql//googlesql/public:type",
        "@com_google_googlesql//googlesql/public:uuid_value",
        "@com_google_googlesql//googlesql/public:value",
    ],
)

cc_test(
    name = "value_codec_test",
    srcs = ["value_codec_test.cc"],
    deps = [
        ":value_codec",
        "//third_party/spanner_pg/datatypes/extended:pg_jsonb_type",
        "//third_party/spanner_pg/datatypes/extended:pg_numeric_type",
        "//third_party/spanner_pg/datatypes/extended:pg_oid_type",
        # The PG value types link the PostgreSQL backend, which needs its
        # catalog shims; these tests use no catalog, so the stubs do.
        "//third_party/spanner_pg/src/backend:backend_with_stub_shims",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:cord",
        "@com_google_googlesql//googlesql/base/testing:status_matchers",
        "@com_google_googlesql//googlesql/public:json_value",
        "@com_google_googlesql//googlesql/public:numeric_value",
        "@com_google_googlesql//googlesql/public:simple_token_list",
        "@com_google_googlesql//googlesql/public:type",
        "@com_google_googlesql//googlesql/public:type_cc_proto",
        "@com_google_googlesql//googlesql/public:value",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "persistent_storage",
    srcs = ["persistent_storage.cc"],
    hdrs = ["persistent_storage.h"],
    deps = [
        ":in_memory_iterator",
        ":iterator",
        ":key_codec",
        ":storage",
        ":value_codec",
        "//backend/common:ids",
        "//backend/datamodel:key",
        "//backend/datamodel:key_range",
        "//common:errors",
        "@com_google_absl//absl/functional:function_ref",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:statusor",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_googlesql//googlesql/base:status",
        "@com_google_leveldb//:leveldb",
        "@com_google_googlesql//googlesql/public:value",
    ],
)

cc_test(
    name = "persistent_storage_test",
    srcs = [
        "persistent_storage_test.cc",
    ],
    deps = [
        ":in_memory_storage",
        ":persistent_storage",
        ":iterator",
        ":key_codec",
        ":value_codec",
        "//backend/datamodel:key_range",
        "//tests/common:proto_matchers",
        "//third_party/spanner_pg/datatypes/extended:pg_jsonb_type",
        "//third_party/spanner_pg/datatypes/extended:pg_numeric_type",
        # As in value_codec_test: the PG value types need the backend's shims.
        "//third_party/spanner_pg/src/backend:backend_with_stub_shims",
        "@com_github_google_benchmark//:benchmark",
        "@com_github_grpc_grpc//:grpc++",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:statusor",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:cord",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
        "@com_google_googlesql//googlesql/base/testing:status_matchers",
        "@com_google_googlesql//googlesql/public:json_value",
        "@com_google_googlesql//googlesql/public:numeric_value",
        "@com_google_googlesql//googlesql/public:simple_token_list",
        "@com_google_googlesql//googlesql/public:type",
        "@com_google_googlesql//googlesql/public:uuid_value",
        "@com_google_googlesql//googlesql/public:value",
        "@com_google_leveldb//:leveldb",
    ],
)

cc_test(
    name = "in_memory_iterator_test",
    srcs = [
        "in_memory_iterator_test.cc",
    ],
    deps = [
        ":in_memory_iterator",
        "//backend/datamodel:key",
        "//tests/common:proto_matchers",
        "@com_github_google_benchmark//:benchmark",
        "@com_github_grpc_grpc//:grpc++",
        "@com_google_googlesql//googlesql/base/testing:status_matchers",
        "@com_google_googlesql//googlesql/public:value",
        "@com_google_googletest//:gtest_main",
    ],
)
