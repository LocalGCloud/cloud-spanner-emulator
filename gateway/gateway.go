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

// Package gateway implements a REST gateway for the emulator GRPC service.
package gateway

import (
	"context"
	"encoding/json"
	"fmt"
	"log"

	"net/http"
	"net/url"
	"os"
	"os/exec"
	"os/signal"
	"strings"
	"syscall"
	"time"

	// We need this to make sure that the gateway can serialize the google.rpc.ErrorInfo proto.
	_ "google.golang.org/genproto/googleapis/rpc/errdetails"

	"github.com/grpc-ecosystem/grpc-gateway/v2/runtime"
	"github.com/grpc-ecosystem/grpc-gateway/v2/utilities"
	"google.golang.org/genproto/googleapis/rpc/code"
	"google.golang.org/grpc"
	"google.golang.org/grpc/status"
	"google.golang.org/protobuf/proto"
	"google.golang.org/protobuf/reflect/protoreflect"

	instancepb "cloud.google.com/go/spanner/admin/instance/apiv1/instancepb"
	lrgw "cloud_spanner_emulator/gateway/longrunning_operations_gateway"
	dagw "cloud_spanner_emulator/gateway/spanner_admin_database_gateway"
	iagw "cloud_spanner_emulator/gateway/spanner_admin_instance_gateway"
	spgw "cloud_spanner_emulator/gateway/spanner_gateway"
)

// Options encapsulates options for the emulator gateway.
type Options struct {
	GatewayAddress                                 string
	FrontendBinary                                 string
	FrontendAddress                                string
	CopyEmulatorStdout                             bool
	CopyEmulatorStderr                             bool
	LogRequests                                    bool
	EnableFaultInjection                           bool
	DisableQueryNullFilteredIndexCheck             bool
	SpannerSysExposeOpenInterval                   bool
	EnforcePlacementDmlRestrictions                bool
	RepairCorruptedDatabases                       bool
	OverrideMaxDatabasesPerInstance                int
	OverrideChangeStreamPartitionTokenAliveSeconds int
	RowDeletionPolicySweepIntervalSeconds          int
	LockWaitTimeoutMs                              int
	DataDir                                        string
	StorageBackend                                 string
	WalFsync                                       bool
	RemoteFunctionsHostPort                        string
}

// Gateway implements the emulator gateway server.
type Gateway struct {
	opts Options
}

// New returns a new gateway.
func New(opts Options) *Gateway {
	return &Gateway{opts}
}

// emulatorArgs returns the flags that the gateway passes to the emulator grpc
// server.
func emulatorArgs(opts Options) []string {
	args := []string{
		"--host_port", opts.FrontendAddress,
	}
	if opts.DataDir != "" {
		args = append(args, "--data_dir", opts.DataDir)
	}
	if opts.StorageBackend != "" {
		args = append(args, "--storage_backend", opts.StorageBackend)
	}
	if opts.WalFsync {
		args = append(args, "--wal_fsync")
	}
	if opts.RemoteFunctionsHostPort != "" {
		args = append(args, "--remote_functions_host_port", opts.RemoteFunctionsHostPort)
	}
	if opts.RepairCorruptedDatabases {
		args = append(args, "--repair_corrupted_databases")
	}
	if opts.LogRequests {
		args = append(args, "--log_requests")
	}
	if opts.EnableFaultInjection {
		args = append(args, "--enable_fault_injection")
	}
	if opts.DisableQueryNullFilteredIndexCheck {
		args = append(args, "--disable_query_null_filtered_index_check")
	}
	if opts.SpannerSysExposeOpenInterval {
		args = append(args, "--spanner_sys_expose_open_interval")
	}
	args = append(args,
		fmt.Sprintf("--enforce_placement_dml_restrictions=%t",
			opts.EnforcePlacementDmlRestrictions))
	args = append(args,
		fmt.Sprintf("--override_max_databases_per_instance=%d",
			opts.OverrideMaxDatabasesPerInstance))
	args = append(args,
		fmt.Sprintf("--override_change_stream_partition_token_alive_seconds=%d",
			opts.OverrideChangeStreamPartitionTokenAliveSeconds))
	args = append(args,
		fmt.Sprintf("--row_deletion_policy_sweep_interval_seconds=%d",
			opts.RowDeletionPolicySweepIntervalSeconds))
	args = append(args,
		fmt.Sprintf("--lock_wait_timeout_ms=%d", opts.LockWaitTimeoutMs))
	return args
}

// newQueryParser returns the parser that fills requests from URL query
// parameters.
func newQueryParser() runtime.QueryParameterParser {
	return &fieldMaskQueryParser{}
}

// fieldMaskQueryParser fills requests from URL query parameters like
// runtime.DefaultQueryParser, then converts the paths of the request's field
// masks from their JSON form (lowerCamelCase, as in
// ?updateMask=enableDropProtection) to proto field names
// (enable_drop_protection), which the emulator's handlers compare against.
// Cloud Spanner's REST API accepts both forms. A field mask in a JSON request
// body is already converted by protojson, and converting a proto field name
// leaves it unchanged.
type fieldMaskQueryParser struct {
	runtime.DefaultQueryParser
}

func (p *fieldMaskQueryParser) Parse(msg proto.Message, values url.Values, filter *utilities.DoubleArray) error {
	if err := p.DefaultQueryParser.Parse(msg, values, filter); err != nil {
		return err
	}
	request := msg.ProtoReflect()
	fields := request.Descriptor().Fields()
	for i := 0; i < fields.Len(); i++ {
		field := fields.Get(i)
		if field.IsList() || field.Message() == nil ||
			field.Message().FullName() != "google.protobuf.FieldMask" || !request.Has(field) {
			continue
		}
		mask := request.Mutable(field).Message()
		paths := mask.Mutable(mask.Descriptor().Fields().ByName("paths")).List()
		for j := 0; j < paths.Len(); j++ {
			paths.Set(j, protoreflect.ValueOfString(protoFieldPath(paths.Get(j).String())))
		}
	}
	return nil
}

// protoFieldPath converts a field mask path from its JSON form to proto field
// names, for example encryptionConfig.kmsKeyName to
// encryption_config.kms_key_name.
func protoFieldPath(path string) string {
	var b strings.Builder
	for _, r := range path {
		if 'A' <= r && r <= 'Z' {
			b.WriteByte('_')
			b.WriteRune(r + ('a' - 'A'))
		} else {
			b.WriteRune(r)
		}
	}
	return b.String()
}

// emulatorStopTimeout is how long the gateway waits for the emulator grpc
// server to exit after SIGTERM before killing it. It's shorter than the 10
// seconds `docker stop` waits before killing the container.
const emulatorStopTimeout = 5 * time.Second

// stopEmulator stops the emulator grpc server process: it sends SIGTERM,
// waits up to timeout for the process to exit, then kills it. exited must be
// closed once the process has exited and been waited for.
func stopEmulator(p *os.Process, exited <-chan struct{}, timeout time.Duration) {
	if err := p.Signal(syscall.SIGTERM); err == nil {
		select {
		case <-exited:
			return
		case <-time.After(timeout):
			log.Printf("Emulator grpc server did not exit within %v; killing it.", timeout)
		}
	}
	p.Kill()
	select {
	case <-exited:
	case <-time.After(timeout):
		log.Println("Emulator grpc server is still running after being killed.")
	}
}

// emulatorReadyTimeout is how long the gateway waits for the emulator grpc
// server to answer after starting it.
var emulatorReadyTimeout = 30 * time.Second

// gatewayReadHeaderTimeout bounds how long a client may take to send the
// request headers to the REST gateway.
const gatewayReadHeaderTimeout = 10 * time.Second

// Run starts the emulator gateway server.
func (gw *Gateway) Run() {
	if err := gw.run(); err != nil {
		log.Fatal(err)
	}
}

// run starts the emulator grpc server and serves the REST gateway in front of
// it. It returns an error, after stopping the grpc server, when the grpc
// server does not become ready or the gateway cannot serve.
func (gw *Gateway) run() error {
	// Start the emulator grpc server and redirect its output.
	cmd := exec.Command(gw.opts.FrontendBinary, emulatorArgs(gw.opts)...)

	// Proxy emulator log to gateway log.
	if gw.opts.CopyEmulatorStdout {
		cmd.Stdout = os.Stdout
	}
	if gw.opts.CopyEmulatorStderr {
		cmd.Stderr = os.Stderr
	}

	// Start the grpc server but won't block for the grpc server to be up.
	err := cmd.Start()
	if err != nil {
		return err
	}

	// Stop the grpc server before exiting when the gateway is asked to stop
	// (Ctrl-C, `docker stop`, process managers), so it doesn't keep running
	// with its databases open. Exit the gateway if the grpc server exits.
	// One goroutine handles both, so only one of them calls os.Exit.
	exited := make(chan struct{})
	go func() {
		cmd.Wait()
		close(exited)
	}()
	stop := make(chan os.Signal, 1)
	signal.Notify(stop, os.Interrupt, syscall.SIGTERM)
	// Closed when run stops the grpc server itself before returning an error.
	abandoned := make(chan struct{})
	go func() {
		select {
		case sig := <-stop:
			log.Printf("Received %v; stopping the emulator grpc server.", sig)
			stopEmulator(cmd.Process, exited, emulatorStopTimeout)
			os.Exit(0)
		case <-exited:
			log.Println("Shutting down gateway server since grpc server is terminated.")
			os.Exit(cmd.ProcessState.ExitCode())
		case <-abandoned:
			signal.Stop(stop)
		}
	}()
	fail := func(err error) error {
		close(abandoned)
		stopEmulator(cmd.Process, exited, emulatorStopTimeout)
		return err
	}


	// Wait for the grpc server to be up.
	ctx := context.Background()
	addr := gw.opts.FrontendAddress
	if err = waitForReady(ctx, addr); err != nil {
		return fail(fmt.Errorf("Error waiting for emulator to start: %v", err))
	}

	// Setup the gateway services.
	mux, err := newServeMux(ctx, addr)
	if err != nil {
		return fail(err)
	}

	// Start the gateway http server.
	log.Println("Cloud Spanner emulator running.")
	log.Println("REST server listening at", gw.opts.GatewayAddress)
	log.Println("gRPC server listening at", gw.opts.FrontendAddress)
	server := &http.Server{
		Addr:              gw.opts.GatewayAddress,
		Handler:           mux,
		ReadHeaderTimeout: gatewayReadHeaderTimeout,
	}
	return fail(server.ListenAndServe())
}

// restError is the JSON error body Google REST APIs return, for example
// {"error": {"code": 400, "message": "...", "status": "INVALID_ARGUMENT"}}.
type restError struct {
	Error restErrorBody `json:"error"`
}

type restErrorBody struct {
	Code    int             `json:"code"`
	Message string          `json:"message"`
	Status  string          `json:"status"`
	Details json.RawMessage `json:"details,omitempty"`
}

// writeRESTError replaces grpc-gateway's default body, which is the bare
// google.rpc.Status with a gRPC code, with the envelope Google REST clients
// parse. The HTTP status and the standard google.rpc details are unchanged.
func writeRESTError(ctx context.Context, mux *runtime.ServeMux, marshaler runtime.Marshaler, w http.ResponseWriter, r *http.Request, err error) {
	st := status.Convert(err)
	httpStatus := runtime.HTTPStatusFromCode(st.Code())
	body := restErrorBody{
		Code:    httpStatus,
		Message: st.Message(),
		Status:  code.Code(st.Code()).String(),
	}
	if len(st.Proto().GetDetails()) > 0 {
		// Marshal details with the gateway marshaler so each Any keeps its
		// "@type" and uses proto JSON field names.
		encoded, marshalErr := marshaler.Marshal(st.Proto())
		var fields struct {
			Details json.RawMessage `json:"details"`
		}
		if marshalErr == nil && json.Unmarshal(encoded, &fields) == nil {
			body.Details = fields.Details
		}
	}
	w.Header().Del("Trailer")
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(httpStatus)
	if encodeErr := json.NewEncoder(w).Encode(restError{Error: body}); encodeErr != nil {
		log.Printf("writing REST error response: %v", encodeErr)
	}
}

func newServeMux(ctx context.Context, addr string) (*runtime.ServeMux, error) {
	mux := runtime.NewServeMux(
		runtime.WithMarshalerOption(runtime.MIMEWildcard, &runtime.JSONPb{}),
		runtime.WithErrorHandler(writeRESTError),
		runtime.SetQueryParameterParser(newQueryParser()))
	opts := []grpc.DialOption{grpc.WithInsecure()}
	if err := spgw.RegisterSpannerHandlerFromEndpoint(ctx, mux, addr, opts); err != nil {
		return nil, err
	}
	if err := iagw.RegisterInstanceAdminHandlerFromEndpoint(ctx, mux, addr, opts); err != nil {
		return nil, err
	}
	if err := dagw.RegisterDatabaseAdminHandlerFromEndpoint(ctx, mux, addr, opts); err != nil {
		return nil, err
	}
	if err := lrgw.RegisterOperationsHandlerFromEndpoint(ctx, mux, addr, opts); err != nil {
		return nil, err
	}
	return mux, nil
}

func waitForReady(ctx context.Context, endpoint string) error {
	timeout := emulatorReadyTimeout
	ctx, cancel := context.WithTimeout(ctx, timeout)
	defer cancel()

	conn, err := grpc.DialContext(ctx, endpoint, grpc.WithInsecure(), grpc.WithBlock())
	if err != nil {
		return err
	}
	defer conn.Close()

	// To test whether the server is up, wait for ListInstanceConfigs to respond
	// for a dummy project.
	instanceAdminClient := instancepb.NewInstanceAdminClient(conn)
	if _, err = instanceAdminClient.ListInstanceConfigs(ctx,
		&instancepb.ListInstanceConfigsRequest{
			Parent: "projects/test-project",
		}); err != nil {
		return fmt.Errorf("emulator failed to come up at %v within %v deadline: %v",
			endpoint, timeout.String(), err)
	}
	return nil
}
