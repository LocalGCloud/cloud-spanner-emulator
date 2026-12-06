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

// gateway_main is a REST gateway for the emulator grpc server. The emulator grpc server needs
// to be implemented in C++ due to its heavy dependence on ZetaSQL. To make it easy to use, we
// run the grpc server C++ binary as a subprocess of the REST gateway.
package main

import (
	"flag"
	"fmt"
	"log"
	"os"

	"path"
	"path/filepath"
	"strconv"

	"cloud_spanner_emulator/gateway"
)

var (
	// Networking related flags.
	hostname = flag.String("hostname", "localhost", "Hostname for the emulator servers.")
	grpcPort = flag.Int("grpc_port", 9010, "Port on which to run the emulator grpc server.")
	httpPort = flag.Int("http_port", 9020, "Port on which to run the emulator http server.")

	// Subprocess related flags.
	grpcBinary = flag.String("grpc_binary", "emulator_main", "Location of the grpc binary.")

	// Logging related flags.
	copyEmulatorStdout = flag.Bool("copy_emulator_stdout", false,
		"If true, the gateway will copy the emulator's stdout to its stdout.")
	copyEmulatorStderr = flag.Bool("copy_emulator_stderr", true,
		"If true, the gateway will copy the emulator's stderr to its stderr.")
	logRequests = flag.Bool("log_requests", false,
		"If true, gRPC requests and responses will be logged to stdout.")

	// Emulator specific flags.
	enableFaultInjection = flag.Bool("enable_fault_injection", false,
		"If true, the emulator will inject faults at runtime (e.g. randomly abort commit "+
			"requests to allow testing application abort-retry behavior).")
	disableQueryNullFilteredIndexCheck = flag.Bool("disable_query_null_filtered_index_check", false,
		"If true, then queries that use NULL_FILTERED indexes will be answered.")
	spannerSysExposeOpenInterval = flag.Bool("spanner_sys_expose_open_interval", false,
		"If true, the SPANNER_SYS statistics tables also show the interval that is still in "+
			"progress. Production Cloud Spanner shows only intervals that have ended.")
	enforcePlacementDmlRestrictions = flag.Bool("enforce_placement_dml_restrictions", true,
		"If true, read-write transactions enforce the geo-partitioning (placement) DML limits of "+
			"production Cloud Spanner: an INSERT or DELETE on a placement table must be the only "+
			"statement in its transaction, and WHERE clauses may reference only the primary key "+
			"columns of placement tables.")
	overrideMaxDatabasesPerInstance = flag.Int("override_max_databases_per_instance", 100,
		"If set at a value greater than the default limit of Spanner, overrides the allowed "+
			"maximum number of databases per instance. If the "+
			"MAX_DATABASES_PER_INSTANCE environment variable is set, it overrides the "+
			"value set in this flag but it is only respected if it's greater than "+
			"the default limit of Spanner.")
	overrideChangeStreamPartitionTokenAliveSeconds = flag.Int("override_change_stream_partition_token_alive_seconds", -1,
		"If set to X seconds, and X is greater than 0, then override the default partition token alive"+
			"time from 20-40 seconds(default for Emulator only, not for production Spanner) to X-2X seconds.")
	rowDeletionPolicySweepIntervalSeconds = flag.Int("row_deletion_policy_sweep_interval_seconds", 60,
		"How often, in seconds, each database deletes the rows that its row deletion policies (TTL) "+
			"have expired. Production Cloud Spanner deletes expired rows within about 72 hours. Zero "+
			"or a negative value disables background row deletion.")
	lockWaitTimeoutMs = flag.Int("lock_wait_timeout_ms", 10000,
		"How long, in milliseconds, a read-write transaction waits for a lock that an older "+
			"transaction holds before it aborts. An older transaction never waits for a younger one: "+
			"it aborts (wounds) the younger holder instead. Zero means that a transaction that "+
			"requests a conflicting lock aborts at once instead of waiting.")
	printNotices = flag.Bool("notices", false,
		"If true, the emulator will print all third-party notices to stdout.")
	dataDir = flag.String("data_dir", "",
		"Directory for persistent storage. When set, data survives restarts.")
	storageBackend = flag.String("storage_backend", "auto",
		"Persistent storage backend when --data_dir is set: 'auto' (default: Iceberg v3 + Parquet + WAL for new dirs, auto-detects legacy LevelDB), 'iceberg', or 'leveldb'.")
	walFsync = flag.Bool("wal_fsync", false,
		"If true, fsync each WAL commit frame in the Iceberg storage backend.")
	repairCorruptedDatabases = flag.Bool("repair_corrupted_databases", false,
		"If true, a database that fails to restore from --data_dir at startup is "+
			"quarantined: its folder is moved under --data_dir/.quarantine and its "+
			"metadata.json entry is removed, so it no longer appears. Otherwise it "+
			"stays in place and is reported as unavailable. Other databases start "+
			"either way.")
	remoteFunctionsHostPort = flag.String("remote_functions_host_port", "",
		"Localhost host:port for remote model and function calls. Empty uses deterministic test responses.")
)

// resolveGRPCBinary figures out the full path to the grpc binary from the --grpc_binary flag.
func resolveGRPCBinary() string {
	retval := *grpcBinary

	// Early-exit if we were given the full path (else we assume we were only given the filename).
	if path.IsAbs(retval) {
		return retval
	}

	// Get the location of this executable's directory.
	gwPath, err := os.Executable()
	if err != nil {
		log.Fatal(err)
	}
	gwDir := filepath.Dir(gwPath)

	// Check if the grpc binary is in the same directory as the gateway binary (this happens in the
	// release package) else check if the grpc binary is in the parent directory of the gateway
	// binary (this happens when using bazel run).
	retval = filepath.Join(gwDir, *grpcBinary)
	_, err = os.Stat(retval)
	if os.IsNotExist(err) {
		retval = filepath.Join(filepath.Dir(gwDir), *grpcBinary)
	}
	_, err = os.Stat(retval)
	if os.IsNotExist(err) {
		log.Fatal(err)
	}

	return retval
}


func main() {
	flag.Parse()

	if *printNotices {
		// Get the location of this executable's directory.
		gwPath, err := os.Executable()
		if err != nil {
			log.Fatal(err)
		}
		gwDir := filepath.Dir(gwPath)

		// The notices file could be in the same dir as the binary (release package)
		// or in the parent dir ('bazel run').
		noticesFile := filepath.Join(gwDir, "THIRD_PARTY_NOTICES.txt")
		bytes, err := os.ReadFile(noticesFile)
		if err != nil {
			noticesFile = filepath.Join(filepath.Dir(gwDir), "THIRD_PARTY_NOTICES.txt")
			bytes, err = os.ReadFile(noticesFile)
		}

		if err != nil {
			log.Fatalf("Could not read notices file: %v", err)
		}
		fmt.Print(string(bytes))
		os.Exit(0)
	}

	log.SetFlags(log.Ldate | log.Ltime | log.Lshortfile)

	instanceDbs := *overrideMaxDatabasesPerInstance
	var err error
	// If the environment variable is set, it overrides the value specified
	// in the --override_max_databases_per_instance flag.
	if os.Getenv("MAX_DATABASES_PER_INSTANCE") != "" {
		instanceDbs, err = strconv.Atoi(os.Getenv("MAX_DATABASES_PER_INSTANCE"))
		if err != nil {
			log.Fatal(err)
		}
	}
	// If the environment variable is set, it overrides the value specified
	// in the --change_stream_partition_token_alive_seconds flag.
	overrideChangeStreamPartitionTokenAliveSeconds := *overrideChangeStreamPartitionTokenAliveSeconds
	if os.Getenv("CHANGE_STREAM_PARTITION_TOKEN_ALIVE_SECONDS") != "" {
		overrideChangeStreamPartitionTokenAliveSeconds, err = strconv.Atoi(os.Getenv("CHANGE_STREAM_PARTITION_TOKEN_ALIVE_SECONDS"))
		if err != nil {
			log.Fatal(err)
		}
	}


	// Start the gateway http server. This will run the emulator grpc server as a subprocess and
	// proxy http/json requests into grpc requests.
	gwopts := gateway.Options{
		GatewayAddress:                                 fmt.Sprintf("%s:%d", *hostname, *httpPort),
		FrontendBinary:                                 resolveGRPCBinary(),
		FrontendAddress:                                fmt.Sprintf("%s:%d", *hostname, *grpcPort),
		CopyEmulatorStdout:                             *copyEmulatorStdout,
		CopyEmulatorStderr:                             *copyEmulatorStderr,
		LogRequests:                                    *logRequests,
		EnableFaultInjection:                           *enableFaultInjection,
		DisableQueryNullFilteredIndexCheck:             *disableQueryNullFilteredIndexCheck,
		SpannerSysExposeOpenInterval:                   *spannerSysExposeOpenInterval,
		EnforcePlacementDmlRestrictions:                *enforcePlacementDmlRestrictions,
		RepairCorruptedDatabases:                       *repairCorruptedDatabases,
		OverrideMaxDatabasesPerInstance:                instanceDbs,
		OverrideChangeStreamPartitionTokenAliveSeconds: overrideChangeStreamPartitionTokenAliveSeconds,
		RowDeletionPolicySweepIntervalSeconds:          *rowDeletionPolicySweepIntervalSeconds,
		LockWaitTimeoutMs:                              *lockWaitTimeoutMs,
		DataDir:                                        *dataDir,
		StorageBackend:                                 *storageBackend,
		WalFsync:                                       *walFsync,
		RemoteFunctionsHostPort:                        *remoteFunctionsHostPort,
	}
	gw := gateway.New(gwopts)
	gw.Run()
}
