# Repository Guidelines

## What this is

FastFiles is a Windows-only C++20 native file manager built around a persistent NTFS index (`CMake` `FATAL_ERROR`s on non-Windows; Win32/COM/Direct2D/NTFS only). Its foundational decision is a **three-process privileged/unprivileged split** so raw MFT/USN `DeviceIoControl` access never forces the desktop shell or index owner to run as admin. Read `openspec/changes/establish-architecture-foundation/design.md` (decisions D1-D6 and Risks) before touching process boundaries, IPC, or the security model.

## Architecture & Scoped Rules

- **`FastFilesIndexSvc`** (`src/indexsvc/`) — privileged Windows service (`LocalSystem`, constrained broker). Intentionally stateless relay for raw MFT/USN bytes; no index, no query parsing.
- **`FastFilesEngine`** (`src/engine/`) — unprivileged per-logon-session process owning the SQLite index (`ffindexstore`) and privileged-connection lifecycle. Entry: `src/engine/src/Main.cpp`.
- **`FastFiles`** (`src/ui/`) — desktop shell (`WIN32` GUI, Direct2D/DirectComposition Column View & Home/Quick Access). Never links `ffindexstore`; reads immutable generation-named memory-mapped snapshots in-process (zero IPC per keystroke).
- **`FastFilesSetup`** (`src/installer/`) — setup driver over `ffsetup`.
- **Shared static libs**: `ffprotocol` (wire protocol, depended on by everything), `ffipc`, `ffindexstore`, `ffsearch`, `ffsetup`, `ffmftparser`, `ffusnparser`, `ffindexsvcprobes`, `ffntfsobserve` (plus `fftest` probe binary). See `CODE_INDEX.md` for the target/header map.
- **Two named-pipe seams only**: (1) `Engine <-> Service` (hardened elevation boundary), (2) `Engine <-> UI` (same-privilege control plane).
- **Scoped rules** under `.agents/rules/` load automatically by path:
  - `.agents/rules/ui-theme-and-uia.md` (`src/ui/**`) — Fluent design tokens (`UITheme.h`), headless `include/ffui/` seams, cloud-placeholder safety, and UIA provider conventions.
  - `.agents/rules/protocol-and-indexsvc-security.md` (`src/protocol/**`, `src/ipc/**`, `src/indexsvc/**`, `src/setup/**`) — closed protocol, frame bounds, mutual auth, DLL hardening.
  - `.agents/rules/testing-and-verification.md` (`tests/**`, `verify/**`) — CTest conventions, sandbox isolation, policy checks.

## Degraded Mode & Security Invariants

- **Degraded mode is a first-class, permanent path**: unprivileged enumeration + directory watching (`DegradedModeEnumerator`, `DirectoryWatcher`) keeps browsing and UI features working without `FastFilesIndexSvc`. Do not assume the privileged scan path is production-validated end-to-end.
- **Closed command protocol**: `src/protocol/include/ffprotocol/Commands.h` defines the fixed enum; never add a generic "open this path/handle" primitive. `VolumeId`/`JournalId` are opaque and connection-scoped.
- **Parser & content safety**: `kMaxFrameSize` (1 MiB in `Frame.h`) checked in `u64`/`size_t` arithmetic before allocation; reject malformed length-prefixed records (never clamp); treat raw NTFS bytes as untrusted; `MftParser` forwards only `$STANDARD_INFORMATION` and `$FILE_NAME` (never `$DATA`).
- **Auth, SCM & DLL hardening**: Verify peer image path + pinned Authenticode thumbprint symmetrically and periodically; grant `FastFilesUsers` query-only SCM rights; call `SetDefaultDllDirectories` before `LoadLibrary`.

## Build & Test Commands

In a plain PowerShell (`pwsh`) shell, `cmake`, `ctest`, `ninja`, and `cl` are **not** on `PATH`. Use `.\dev.ps1` (auto-discovers VS/MSVC/CMake/Ninja/CTest via `vswhere`; `FASTFILES_NINJA_EXE` is honored by `verify/core/Toolchain.psm1` when set) or enter a Visual Studio x64 developer PowerShell first (see `ONBOARDING.md`):

```powershell
.\dev.ps1 help                                    # command reference (no VS init)
.\dev.ps1 doctor                                  # verify toolchain, pwsh, git & core.hooksPath
.\dev.ps1 check                                   # fast standalone policy + doc-drift checks (~2-3s, no VS init)
.\dev.ps1 test-fast -Target ffprotocol_fuzz_tests # build & run one focused C++ test (^<target>$, --no-tests=error)
.\dev.ps1 test-fast -Filter '^ffdoc_drift_tests$' # run CTest-only PowerShell tests without C++ rebuild
.\dev.ps1 test -Preset debug                      # build + parallel CTest (-j up to 8; supports -SkipBuild, -Filter, -Parallel)
.\dev.ps1 build -Preset analyze                   # Debug + MSVC /analyze
```

Inside a loaded VS x64 developer shell, direct presets work too (`cmake --preset debug`, `cmake --build --preset debug`, `ctest --preset debug`).

<!-- ff-truth:configure-presets-all -->
Presets: `debug`, `debug-diagnostic` (Debug-only disposable UIA/degraded validation seam), `release`, `release-test` (RelWithDebInfo unsigned test artifact), `analyze` (Debug + `/analyze` via `FASTFILES_STATIC_ANALYSIS=ON`), `asan` (Debug + ASan via `/fsanitize=address`).
<!-- /ff-truth:configure-presets-all -->
<!-- ff-truth:test-presets-all -->
CTest presets exist for `debug`, `release`, and `release-test` only; no other configure preset defines a CTest preset.
<!-- /ff-truth:test-presets-all -->

Tests are on by default (`FASTFILES_BUILD_TESTS=ON`). Compiler/linker flags are strict (`/W4 /WX /permissive- /sdl /guard:cf /Zc:__cplusplus`; link `/DYNAMICBASE /NXCOMPAT /guard:cf`) — keep new code warning-clean and avoid incidental edits to `third_party/sqlite/`.

- Plain C++ tests use `tests/TestSupport.h` (`fftest::Check` with automatic `file:line`, compact PASS output unless `FASTFILES_TEST_VERBOSE=1`) and CTest (no gtest/catch); see `tests/README.md`. Update `tests/protocol/test_fuzz.cpp` when protocol parsing changes.
- **Multi-agent isolation**: `fftest::FreshDbPath` and `fftest::UniqueTempDir` isolate per-process temp state; global pipe/clipboard tests use CTest `RESOURCE_LOCK` (`fastfiles_ui_ctrl_pipe`, `fastfiles_svc_ctrl_pipe`, `fastfiles_desktop_clipboard`). Concurrent UI/E2E runs still share the session desktop and UI pipe unless serialized.
- Real black-box UI tests live in `verify/e2e/` (`.\dev.ps1 test-e2e`). After editing guidance docs or markers, run `.\dev.ps1 check` (or CTest: `.\dev.ps1 test-fast -Filter "^(ffdoc_drift_tests|ffdoc_truth_fixture_tests|ffsource_provenance_fixture_tests|ffbuild_identity_freshness_tests|ffbuild_identity_binding_tests|ffproject_status_ps_tests)$"`).

## Normal Development vs. Privileged Trust-Store Validation

Unless explicitly asked to work on production signing, privileged `FastFilesIndexSvc` release validation, clean-host testing, or certificate provisioning, **do not** mutate trusted-root stores (`CurrentUser\Root` or `LocalMachine`), require elevation, block ordinary work on signing gates, or bypass fail-closed release pin checks.

- **Portable suite** (default, mandatory): `ffengine_authenticode_verification_tests` and `ffsetup_package_trust_tests` run in `ctest` with no admin rights or certs.
- **Privileged trust-store suite** (opt-in only): `-DFASTFILES_ENABLE_PRIVILEGED_TRUST_TESTS=ON` via `pwsh ./verify/run_privileged_trust_tests.ps1`.
- **Workstation Option A local service** (gitignored `.local/workstation-pin.cmake`): `.\dev.ps1 install-local-service -Elevate` builds/signs `local-release` (`FastFilesIndexSvc`, `FastFilesEngine`, `FastFiles`), installs the service under `%ProgramFiles%\FastFiles\`, stages matching signed binaries to `%LOCALAPPDATA%\Programs\FastFiles\`, and verifies live MFT/USN mode via `.\dev.ps1 verify-live-service`.
- Production `release` configuration remains fail-closed without authorized signing pins (`FASTFILES_ENGINE_SIGNATURE_THUMBPRINT` / `FASTFILES_INDEX_SVC_SIGNATURE_THUMBPRINT`).

## Runtime Verification & Autonomous Loop

`verify/verify.ps1` is the runtime verification harness entry point:
<!-- ff-truth:verifier-verbs -->
Fixed non-interactive verbs: `build`, `install`, `run`, `diagnose`, `report`, `repair`, `gate`, `list`, `doctor`, `status`, `release-readiness`, and `release-candidate` (authoritative definition: the `$Verb` `ValidateSet` in that script).
<!-- /ff-truth:verifier-verbs -->
<!-- ff-truth:exit-codes -->
Exit codes: `0`=PASS, `1`=FAIL, `2`=SKIPPED, `3`=HARNESS ERROR, `10`=NOT-YET-IMPLEMENTED (authoritative values: the `$Exit*` constants in that script).
<!-- /ff-truth:exit-codes -->

Tier-1 verbs need `-Elevate`. `verify/intake.ps1` (`autonomous`, `status`, `archive-gate`) drives the resumable 15-phase autonomous loop (see `verify/autonomous/contract.json`). **Never read or glob `verify/runs/`, `verify/baselines/`, or `verify/.signing/`.**

## Workflow, Lifecycle & Style

- **OpenSpec & lifecycle authority**: Changes live under `openspec/changes/<name>/` (`tasks.md` holds raw checkboxes; completed changes are archived under `openspec/changes/archive/`, though historical directories may remain in `openspec/changes/`). Always filter change states and task dispositions via `openspec/lifecycle.json`; use the canonical `openspec-*` skills in `.agents/skills/`.
- **C++ style**: 4-space indent, opening brace on same line, `PascalCase` types/public methods, `camelCase` locals/params, `member_` trailing underscore, `kPascalCase` constants, `ff<component>` namespaces, self-contained headers.
- **Commits & UX/DX/AX**: Imperative, outcome-oriented commit subjects; check `git diff --check`. Cut taglines, helper text, and secondary labels; elevate UX, DX, and AX together without breaking invariants.
- **Product First, Engineering Second**: During exploratory product discovery, prioritize live product feel, responsiveness, and bold UX or subsystem craft over process ceremony without weakening hard security boundaries. When integrating to `main`, apply full `/W4 /WX`, CTest, UIA/E2E, and doc-drift hardening so shipped craft stays durable.
