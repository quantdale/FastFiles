# Testing conventions

Tests are **plain C++20 executables registered with CTest — no gtest/catch**. All C++ tests share `tests/TestSupport.h`:

- **`fftest::Check(condition, description)`** uses C++20 `std::source_location::current()` to print automatic `FAIL: [file:line] <description>` diagnostics to stderr on failure and increment the atomic `fftest::FailureCounter()` / `fftest::PassCounter()`.
- **Compact output by default**: `std::atexit` prints a single summary (`PASS: <N> checks` or `SUMMARY: <P> passed, <F> failed`), suppressing per-check `ok:` lines unless `FASTFILES_TEST_VERBOSE=1` is set. `main()` returns `fftest::FailureCount() == 0 ? 0 : 1` (or `EXIT_FAILURE`).
- **Per-process temp & profile isolation**:
  - `fftest::ProcessTempDir()` creates a unique per-process directory under `%TEMP%` (cleaned up best-effort at exit).
  - `fftest::UniqueTempDir(label)` creates collision-free subdirectories inside `ProcessTempDir()`.
  - `fftest::FreshDbPath(name)` returns a clean SQLite path inside `ProcessTempDir()` and removes any stale `-wal`/`-shm` sidecars.
  - `fftest::ScopedTestAppDataSandbox` redirects `LOCALAPPDATA` and `APPDATA` to an isolated per-instance temp directory and restores them on destruction.

## Naming

- Test files: `test_<behavior>.cpp`; benchmarks: `bench_<behavior>.cpp`.
- Standard C++ test names equal their CMake target name (e.g., `ffprotocol_fuzz_tests`, `ffindexstore_store_tests`), so `.\dev.ps1 test-fast -Target <target>` and `ctest -R <substring>` match cleanly.

## Registration, `TIMEOUT`, and `RESOURCE_LOCK`

Each `tests/<component>/CMakeLists.txt` registers tests in one of three forms:

1. **Standard 1:1 C++ targets** (`add_executable` + `add_test` with identical names, buildable via `.\dev.ps1 test-fast -Target <target>`):

```cmake
add_executable(ffindexstore_store_tests test_store.cpp)
target_link_libraries(ffindexstore_store_tests PRIVATE ffindexstore)
add_test(NAME ffindexstore_store_tests COMMAND ffindexstore_store_tests)
set_tests_properties(ffindexstore_store_tests PROPERTIES TIMEOUT 120)
```

2. **Flag-invoked CTest entries** that share a compiled test binary via CLI flags — build the underlying executable target or run via `-Filter`:
   - `ffengine_storage_pressure_tests` invokes `ffengine_storage_pressure_tests --ordinary-only`.
   - `fffileoperations_execution_consent_tests`, `fftransfer_result_protection_tests`, and `ffshortcut_creation_tests` invoke `fffileoperations_e2e_tests` with `--post-preflight-consent`, `--replacement-overlap`, and `--shortcut-safety`.
3. **CTest-only PowerShell tests** (registered only when `ff_resolve_powershell` finds `pwsh`; no CMake build target):
   - Drift/truth/identity (`tests/drift/`): `ffdoc_drift_tests`, `ffdoc_truth_fixture_tests`, `ffsource_provenance_fixture_tests`, `ffbuild_identity_freshness_tests`, `ffbuild_identity_binding_tests`.
   - Status/provider/UIA/governance (`tests/status/`, `tests/providers/`, `tests/uia-driver/`, `tests/governance/`): `ffproject_status_ps_tests`, `ffprovider_contract_ps_tests`, `ffuia_driver_ps_tests`, `ffintake_gate_ps_tests`, `ffreadonly_mode_ps_tests`, `ffgit_mutation_guard_ps_tests`, `ffmission_precedence_ps_tests`, `ffreadonly_terminal_ps_tests`, `ffhook_guard_ps_tests`.
   - `.\dev.ps1 test-fast -Filter '^ffdoc_drift_tests$'` detects CTest-only PowerShell entries and skips C++ compilation automatically (or invoke scripts standalone via `pwsh -NoProfile -File ...`).

**Explicit `TIMEOUT` and `RESOURCE_LOCK` conventions**:

- CTest test properties are directory-scoped since CMake 3.29, so every component `tests/<component>/CMakeLists.txt` sets an explicit `TIMEOUT` on its own tests (typically `120` s; tighter `15`–`60` s for focused unit checks and up to `180`–`600` s for heavy soak/fixture/trust tests).
- Tests touching session-global resources declare CTest `RESOURCE_LOCK` so parallel CTest (`-j`) serializes only conflicting suites:
  - `fastfiles_ui_ctrl_pipe`: `ffengine_client_handshake_tests`, `ffengine_active_path_resilience_tests`
  - `fastfiles_svc_ctrl_pipe`: `ffengine_volume_session_manager_tests`
  - `fastfiles_desktop_clipboard`: `ffquick_actions_tests`
- **Multi-agent isolation**: `fftest::FreshDbPath` and `fftest::UniqueTempDir` isolate per-process temp files, and `RESOURCE_LOCK` serializes global pipe/clipboard tests inside a CTest run. Concurrent interactive UI/E2E runs still share the desktop session and UI pipe unless serialized.

Two C++ linking patterns:

- **Static libs** — most components link the shared static libraries directly: `ffprotocol`, `ffipc`, `ffindexstore`, `ffsearch`, `ffsetup`, `ffmftparser`, `ffusnparser`, `ffindexsvcprobes`, `ffntfsobserve`.
- **Direct sources** — engine/UI code has no standalone lib target, so compile the specific `.cpp` files from `src/` into the test executable and add the source dir to the include path:

```cmake
add_executable(ffengine_index_pipeline_tests
  test_index_pipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/IndexPipeline.cpp
)
target_include_directories(ffengine_index_pipeline_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
```

This keeps engine/UI code testable without building the exe targets. `tests/engine/test_volume_session_manager.cpp` additionally uses `#define private public` before including the header under test — an accepted (if fragile) seam.

## Security-descriptor, policy, and doc-drift guards

- `ffsetup_security_descriptor_tests` (`tests/setup/`) links `ffsetup` and asserts SDDL- and binary-DACL-level properties of both the service/broker and current-user pipe security-descriptor builders in `src/setup/src/SecurityDescriptors.cpp` using stable `WinBuiltinUsersSid`/`WinLocalServiceSid` fixtures (never skipping client-group assertions): no Everyone (`S-1-1-0`/`WD`) or Authenticated Users (`S-1-5-11`/`AU`) SID in any built descriptor; the client group gets read+write (never `FILE_CREATE_PIPE_INSTANCE`, `WRITE_DAC`, or `WRITE_OWNER`) on the broker pipe ACE, query-only rights on the service-object ACE, and read+execute only on the install directory; and the current-user pipe DACL allow-lists strictly `SYSTEM` and the current user (matched via SID-aware `ConvertStringSidToSidW`/`EqualSid` resolution, including SDDL aliases such as `LA`).
- `.\dev.ps1 check` runs the fast standalone policy and doc-drift gate (~2–3 s, no VS init): `verify/check_source_markers.ps1`, `verify/check_diagnostic_policy.ps1`, and `tests/drift/check_doc_drift.ps1`.
- `ffdoc_drift_tests` (`tests/drift/`, pwsh-gated) fails on superseded claims (`never LocalSystem`, `SeBackupPrivilege only`, `scan calls are stubbed`, `not yet implemented`) in `README.md`/`AGENTS.md`/`CODE_INDEX.md`, mixed CRLF/LF line endings in any `.cpp`/`.h` under `src/` or `tests/`, excluded vendor-specific VM terminology in tracked prose, and semantic truth-contract drift (`tests/drift/DocTruth.psm1`).
- Full drift/identity/status CTest group: `ffdoc_drift_tests`, `ffdoc_truth_fixture_tests`, `ffsource_provenance_fixture_tests`, `ffbuild_identity_freshness_tests`, `ffbuild_identity_binding_tests`, `ffproject_status_ps_tests`.

## Commands

In a plain PowerShell (`pwsh`) shell, `cmake`, `ctest`, `ninja`, and `cl` are **not** on `PATH`. Lead with `.\dev.ps1` (auto-discovers VS/MSVC/CMake/Ninja/CTest; `FASTFILES_NINJA_EXE` is honored by `verify/core/Toolchain.psm1` when set):

```powershell
.\dev.ps1 help                                    # quick command reference (no VS init)
.\dev.ps1 doctor                                  # verify toolchain, pwsh, git & core.hooksPath
.\dev.ps1 check                                   # fast standalone policy & doc-drift checks (~2-3s)
.\dev.ps1 test-fast -Target ffprotocol_fuzz_tests # build & run ONE focused C++ test (^<target>$, --no-tests=error)
.\dev.ps1 test-fast -Filter '^ffdoc_drift_tests$' # run CTest-only PowerShell tests without C++ rebuild
.\dev.ps1 test -Preset debug                      # build + parallel CTest (-j default up to 8; honors -SkipBuild, -Filter, -Parallel)
```

Inside a Visual Studio x64 developer PowerShell, direct preset commands also work:

```powershell
cmake --preset debug            # configure
cmake --build --preset debug    # build all app + test targets
ctest --preset debug            # full suite
ctest --test-dir build/debug -N # list registered tests
```

The optimized `release-test` preset is the unsigned CI/performance profile and can be tested with `.\dev.ps1 test -Preset release-test` (or `ctest --preset release-test`). The `release` preset remains the production-signed configuration and requires authorized signing pins before it can configure.

`debug-diagnostic` is an explicitly non-shipping Debug preset for disposable UIA/degraded-mode process validation. It enables only the existing diagnostic unsigned discovery seam; source policy rejects it for `release` and `release-test` builds.

There is **no CTest preset** for `analyze`, `asan`, or `debug-diagnostic` — pass `--test-dir build/<preset>` (or `-Preset <preset>` with `.\dev.ps1`). Compiler/linker flags are strict (`/W4 /WX`): test code must be warning-clean too.

## Environment notes

- Test totals are environment-derived and must not be hand-copied into this document. Run `pwsh ./verify/verify.ps1 status` after configuring a build to record the discovered CTest count; PowerShell-gated tests are registered only when `ff_resolve_powershell` locates `pwsh`. The current status generator also records the exact build configuration and last available CTest evidence.
- `ffindexstore_bench_projection_memory` is built but intentionally **not** registered with `add_test` — it is an informational benchmark, not a pass/fail test. It measures process working-set RSS delta and approximate bytes/entry on Windows using native `<psapi.h>` / `GetProcessMemoryInfo` (`WorkingSetSize`).

## Fuzz tests

`tests/protocol/test_fuzz.cpp` feeds malformed frames/records at the parsers with a fixed seed (`kSeed = 0xF457F17E`) for byte-for-byte reproducibility. It MUST be updated whenever protocol parsing changes — `src/protocol/src/Records.cpp`, `src/protocol/src/Frame.cpp`, `src/protocol/src/SnapshotFormat.cpp`.

## Coverage

New tests should cover success, malformed-input, recovery, and boundary cases where relevant.

## E2E classification

`tests/e2e/` is the discoverability pointer for the real black-box layer. The
implementation lives under `verify/e2e/` because it owns process control,
UIA-driver integration, evidence collection, and marker-safe cleanup rather
than compiling into a CTest executable. Run it with:

```powershell
.\dev.ps1 test-e2e
.\dev.ps1 test-e2e -Filter navigation
```

These tests are deliberately excluded from default CTest; see
[`docs/testing/e2e.md`](../docs/testing/e2e.md) for the scenario contract and
failure-artifact layout. Unit/integration tests may use seams, but E2E tests
must launch the real executable and verify visible UI plus real filesystem
outcomes.

## Dual-pane/UIA lifecycle coverage

`ffnavigation_tests` covers the production `NavigationWorkspace` transition
seams: enable/disable cycles, active-pane migration, typed Home/filesystem
state, tab restore, navigation isolation, and rapid toggles. `ffcolumnview_uia_tests`
covers the custom provider fragment-generation contract, pane-scoped RuntimeIds
and AutomationIds, geometry, pane-local SelectionItem routing, stale-provider
failure, fresh reacquisition, loading-column refresh/reconnect notifications,
no-action pane creation, and 50 deterministic replacement cycles.

`tests/uia-driver/` runs the recorded-tree PowerShell driver suite. Its
dual-pane fixture tests direct-child discovery, ambiguity reporting, provider
reacquisition, RuntimeId identity, and exact process-ownership filtering. These
recorded trees test driver mechanics only; live product evidence comes from
`windows-ui-automation-validation` and is never replaced by OCR or screenshots.
Its live scenarios also reacquire missing-path status rows, Search.Results
children, and Explorer top-level windows after provider/window reconstruction.
