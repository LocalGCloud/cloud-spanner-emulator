<!-- gortex:communities:start -->
<!-- gortex:skills:start -->
## Community Skills

| Area | Description | Skill |
|------|-------------|-------|
| Parser | 391 symbols | `/gortex-parser` |
| Alter | 384 symbols | `/gortex-alter` |
| Gin | 314 symbols | `/gortex-gin` |
| Set | 287 symbols | `/gortex-set` |
| Replication | 286 symbols | `/gortex-replication` |
| Equal | 265 symbols | `/gortex-equal` |
| Exec | 252 symbols | `/gortex-exec` |
| Verify | 248 symbols | `/gortex-verify` |
| Visit | 241 symbols | `/gortex-visit` |
| Init | 240 symbols | `/gortex-init` |
| Libpq | 233 symbols | `/gortex-libpq` |
| Remove | 203 symbols | `/gortex-remove` |
| Nodes | 193 symbols | `/gortex-nodes` |
| Validate | 170 symbols | `/gortex-validate` |
| Spg | 161 symbols | `/gortex-spg` |
| Get | 158 symbols | `/gortex-get` |
| Cases | 152 symbols | `/gortex-cases` |
| List | 149 symbols | `/gortex-list` |
<!-- gortex:skills:end -->

<!-- gortex:communities:end -->

## Git commit rules

- Don't add `Co-Authored-By` trailers to commits.

## Building the Spanner Emulator Docker Image

Always use `./build.sh` as the canonical entry point to build the Spanner emulator Docker image (`localcloud-spanner-emulator:local`) and extract native Linux binaries to `artifacts/`.

### Cache Architecture & How It Works
C++ compilation of GoogleSQL, gRPC, Protobuf, ICU, and PostgreSQL is the primary bottleneck (~4.5 hours cold vs <2 minutes warm). `build.sh` automates a multi-tier cache hierarchy:
1. **Local BuildKit Cache Mounts**: Creates and reuses a dedicated buildx builder (`spanner-emulator-local`) with persistent cache mounts:
   - `/root/.cache/bazel-disk` (Bazel action cache / compiled objects)
   - `/root/.cache/bazel-repo` (Fetched external dependencies)
   - `/root/.cache/bazel` (Incremental build state / output base)
2. **Pre-built Base Image (`agentcloud/spanner-emulator-base:<arch>`)**: Pulled from Docker Hub by default to skip Ubuntu packages and GCC 13 setup.
3. **Docker Hub BuildKit Cache Fallback (`agentcloud/localcloud-spanner-emulator:buildcache-<arch>`)**: Automatically queried as fallback when local builder cache mounts are cold or missing.
4. **Host Dependency Cache (`bazel-distdir/`)**: Populated once, automatically re-used unless `--online` is explicitly passed.

### Standard Build Commands for Agents

- **Fast iteration / packaging (skips in-container database_manager_test):**
  ```bash
  ./build.sh --skip-tests
  ```
- **Controlled concurrency (prevents Docker/host OOM on constrained machines):**
  ```bash
  ./build.sh --skip-tests --jobs=4
  ```
- **Target architecture:**
  ```bash
  ./build.sh --platform=arm64   # Apple Silicon (default)
  ./build.sh --platform=amd64   # x86_64
  ```
- **Full verification build (runs database_manager_test inside container):**
  ```bash
  ./build.sh --run-tests
  ```
- **Persistent host-directory BuildKit cache:**
  ```bash
  ./build.sh --local-cache-dir=$HOME/.cache/spanner-buildkit
  ```
- **Export / update Docker Hub cache (CI / release):**
  ```bash
  ./build.sh --push-cache
  ```

### Native macOS Bazel Testing (Without Docker)
For fast iteration running individual C++ unit tests natively on macOS:
```bash
bazel test --macos_sdk_version=$(xcrun --sdk macosx --show-sdk-version) \
  --macos_minimum_os=12.0 --host_macos_minimum_os=12.0 \
  //frontend/handlers:change_streams_test
```

<!-- trail:start -->
## Trail — repo context graph

This repo is indexed in `.trail/cache/`: small linked markdown nodes that explain each
system and carry exact file:line spans, kept in sync with the code through git.

For ANY task here — understanding how something works, finding where code lives,
or scoping a change — get context from the graph before grepping or opening
source files. Re-ask freely (it's cheap) and reuse literal identifiers you
already have (symbol, error string, file name) as the query. New to this repo?
Run `trail map` first — a token-budgeted orientation (dir clusters, hubs,
hotspots), no LLM, no key.

- Run `trail ask "<your question>" --source` → ranked nodes with the relevant
  code spans inlined (each hit's ≤8-line crux by default; `--full` for whole
  definitions when the crux isn't enough). Match the tool to the task shape:
  for understanding or editing, the top node IS the answer — cite its
  `covers:` file:line spans and edit straight from `--source`. For
  exhaustive tasks ("every occurrence / every caller of this pattern"), ranked
  results are top-N, not complete — run `trail grep "<literal>"` instead
  (exhaustive over indexed files, grouped by enclosing symbol), falling back
  to raw `grep -rn` only for unindexed files.
- `trail skeleton <file>` → every definition's signature + span, ~10× cheaper
  than reading the file; use it to skim an API surface.
- `trail callers <symbol>` gives precomputed, exact edges — who calls this.
  Add `--direction out` for what it calls, or `--depth N` to walk
  transitively for the full blast radius. For structural questions, skip
  ranking and use this directly.
- Or browse: `.trail/cache/INDEX.md` lists every node; follow the links.
- Monorepos and folders of multiple repos rank fairly across sub-projects —
  hits carry `[scope/]` labels naming which one they're from. Narrow with
  `trail ask "<task>" --in <scope>/` once you know where you're working.

If a returned span is truncated ("+N more lines"), open the file at that exact
range before finalizing. Only open source files when a node genuinely lacks a
needed detail, and then at the exact file:line the node points to — never
re-read whole files.

After big code changes, refresh the graph with `trail build` (deterministic,
no API key, $0).
<!-- trail:end -->
