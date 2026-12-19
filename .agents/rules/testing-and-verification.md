---
trigger: glob
globs: tests/**, verify/**
---

# Testing, Verification & Profile-Isolation Rules

## CTest & C++ Test Conventions
- Tests are plain C++20 executables registered with CTest (no gtest/catch). Use `tests/TestSupport.h` (`fftest::Check` / `fftest::FailureCount`).
- Naming: `test_<behavior>.cpp` and `bench_<behavior>.cpp`; test names equal CMake target names so `ctest --test-dir build/debug -R <substring> --output-on-failure` matches cleanly.
- Compiler/linker flags (`/W4 /WX /permissive- /sdl /guard:cf /Zc:__cplusplus`; link `/DYNAMICBASE /NXCOMPAT /guard:cf`) apply to tests too — new test code must be warning-clean. Avoid incidental edits to `third_party/sqlite/`.
- Engine and UI unit tests compile required `.cpp` sources directly from `src/` rather than linking full executable targets; preserve that pattern.
- Update `tests/protocol/test_fuzz.cpp` when protocol or snapshot parsing changes.

## Build Presets & Fast Iteration
- Single-target loop: `cmake --build --preset debug --target <target>` then `ctest --test-dir build/debug -R <name> --output-on-failure`.
- CTest presets exist only for `debug`, `release`, and `release-test`; for `analyze`, `asan`, or `debug-diagnostic`, pass `--test-dir build/<preset>`.
- Static analysis: `cmake --preset analyze && cmake --build --preset analyze`.
- ASan fuzz/parser runs: `cmake --preset asan && cmake --build --preset asan --target ffprotocol_fuzz_tests`.

## Profile Isolation & Harness Boundaries
- Automated `ctest` tests, UIA E2E (`verify/e2e/`), and visual probes (`verify/visual/`) must isolate settings, index, workspace, and diagnostic logs in per-run temporary sandbox directories (`LOCALAPPDATA` / `APPDATA`) and never mutate real `$env:LOCALAPPDATA\FastFiles`.
- Never read or glob `verify/runs/`, `verify/baselines/`, or `verify/.signing/`.
- Run policy & drift gates after doc/CMake/marker edits:
  - `pwsh ./verify/check_source_markers.ps1`
  - `pwsh ./verify/check_diagnostic_policy.ps1`
  - `ctest --test-dir build/debug -R "ffdoc_drift_tests|ffdoc_truth_fixture_tests|ffproject_status_ps_tests" --output-on-failure`

## Normal Development vs. Privileged Trust-Store Validation
- Default portable suite (`ffengine_authenticode_verification_tests`, `ffsetup_package_trust_tests`) runs without elevation, certs, or `CurrentUser\Root` mutation.
- Opt-in `privileged-trust` integration tests (`-DFASTFILES_ENABLE_PRIVILEGED_TRUST_TESTS=ON`, `pwsh ./verify/run_privileged_trust_tests.ps1`) are used only when explicitly validating trust-store behavior.
