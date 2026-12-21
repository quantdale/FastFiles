---
trigger: glob
globs: tests/**, verify/**
---

# Testing, Verification & Profile-Isolation Rules

## CTest & C++ Test Conventions
- Tests are plain C++20 executables registered with CTest (no gtest/catch). Use `tests/TestSupport.h` (`fftest::Check` with automatic C++20 `std::source_location` `file:line`, `fftest::FailureCount`, compact PASS output by default unless `FASTFILES_TEST_VERBOSE=1`, and per-process temp helpers `fftest::FreshDbPath` / `fftest::UniqueTempDir`).
- Naming: `test_<behavior>.cpp` and `bench_<behavior>.cpp`; standard C++ test names equal CMake target names so `.\dev.ps1 test-fast -Target <target>` and `ctest -R <substring>` match cleanly.
- Every component `tests/<component>/CMakeLists.txt` sets explicit `TIMEOUT` properties (directory-scoped since CMake 3.29) and `RESOURCE_LOCK` where tests touch shared session resources (`fastfiles_ui_ctrl_pipe`, `fastfiles_svc_ctrl_pipe`, `fastfiles_desktop_clipboard`).
- Compiler/linker flags (`/W4 /WX /permissive- /sdl /guard:cf /Zc:__cplusplus`; link `/DYNAMICBASE /NXCOMPAT /guard:cf`) apply to tests too — new test code must be warning-clean. Avoid incidental edits to `third_party/sqlite/`.
- Engine and UI unit tests compile required `.cpp` sources directly from `src/` rather than linking full executable targets; preserve that pattern.
- Update `tests/protocol/test_fuzz.cpp` when protocol or snapshot parsing changes.

## Plain-`pwsh` Fast Iteration & Build Presets
- In a plain PowerShell (`pwsh`) shell, `cmake`, `ctest`, `ninja`, and `cl` are **not** on `PATH`. Prefer `.\dev.ps1` (auto-discovers VS/CMake/Ninja/CTest; `FASTFILES_NINJA_EXE` is honored by `verify/core/Toolchain.psm1` when set) or enter a VS x64 developer shell first:
  - `.\dev.ps1 help` — quick command reference (no VS init).
  - `.\dev.ps1 doctor` — verify toolchain, `pwsh`, `git`, and `core.hooksPath`.
  - `.\dev.ps1 check` — fast standalone policy + doc-drift checks (`check_source_markers.ps1`, `check_diagnostic_policy.ps1`, `check_doc_drift.ps1`; ~2-3s, no VS init).
  - `.\dev.ps1 test-fast -Target <target>` — build & run one focused C++ test target (anchored `^<target>$`, `--no-tests=error`).
  - `.\dev.ps1 test-fast -Filter '^ffdoc_drift_tests$'` — run CTest-only PowerShell tests without triggering a C++ rebuild (or invoke `pwsh -NoProfile -File tests/drift/check_doc_drift.ps1` standalone).
  - `.\dev.ps1 test -Preset debug` — build + full parallel CTest (`-j` default up to 8; honors `-SkipBuild`, `-Filter`, `-Parallel`, `--no-tests=error`).
- CTest presets exist only for `debug`, `release`, and `release-test`; for `analyze`, `asan`, or `debug-diagnostic`, pass `--test-dir build/<preset>` (or `-Preset <preset>` with `.\dev.ps1`).
- Static analysis: `.\dev.ps1 build -Preset analyze` (or `cmake --preset analyze && cmake --build --preset analyze` in a VS dev shell).
- ASan fuzz/parser runs: `.\dev.ps1 test-fast -Preset asan -Target ffprotocol_fuzz_tests`.

## Profile Isolation, Concurrency & Harness Boundaries
- Automated `ctest` tests, UIA E2E (`verify/e2e/`), and visual probes (`verify/visual/`) must isolate settings, index, workspace, and diagnostic logs in per-run temporary sandbox directories (`LOCALAPPDATA` / `APPDATA`, e.g. `fftest::ScopedTestAppDataSandbox`) and never mutate real `$env:LOCALAPPDATA\FastFiles`.
- Multi-agent safety: `fftest::FreshDbPath` and `fftest::UniqueTempDir` are per-process isolated, and global pipe/clipboard tests serialize via CTest `RESOURCE_LOCK`. Concurrent UI/E2E runs still share the interactive session desktop and UI pipe unless serialized.
- Never read or glob `verify/runs/`, `verify/baselines/`, or `verify/.signing/`.
- Run policy & drift gates after doc/CMake/marker edits:
  - Fastest standalone gate: `.\dev.ps1 check` (runs `verify/check_source_markers.ps1`, `verify/check_diagnostic_policy.ps1`, and `tests/drift/check_doc_drift.ps1`).
  - Full drift/identity/status CTest group: `.\dev.ps1 test-fast -Filter "^(ffdoc_drift_tests|ffdoc_truth_fixture_tests|ffsource_provenance_fixture_tests|ffbuild_identity_freshness_tests|ffbuild_identity_binding_tests|ffproject_status_ps_tests)$"`.

## Normal Development vs. Privileged Trust-Store Validation
- Default portable suite (`ffengine_authenticode_verification_tests`, `ffsetup_package_trust_tests`) runs without elevation, certs, or `CurrentUser\Root` mutation.
- Opt-in `privileged-trust` integration tests (`-DFASTFILES_ENABLE_PRIVILEGED_TRUST_TESTS=ON`, `pwsh ./verify/run_privileged_trust_tests.ps1`) are used only when explicitly validating trust-store behavior.
