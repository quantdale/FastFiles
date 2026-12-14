# Repository Guidelines

## Development Philosophy: Product First, Engineering Second

FastFiles exists to be an extraordinary native Windows file manager — instant, visually refined, and effortless to live in every day. Engineering rigor serves that product experience; it never replaces it.

1. **Vision over prescription** — Understand the user outcome deeply and exercise independent judgment instead of mechanically following checklists.
2. **Creative autonomy** — Think ambitiously, explore unconventional approaches, and make bold UX and architectural calls without waiting for approval on ordinary creative or implementation decisions.
3. **Exceptional design** — Reject generic, cookie-cutter, or default-Win32 aesthetics. Research strong real-world references, hold a coherent native-Windows visual direction, and craft original assets where valuable. Cut taglines, helper text, and secondary labels — if a screen needs them to make sense, fix the layout.
4. **Experience over metrics** — Judge success by how FastFiles actually feels to browse, search, and navigate — not by commit counts, test counts, OpenSpec checkboxes, or doc volume.
5. **Radical transformation** — Nothing in the current implementation is sacred. Freely rewrite, simplify, or replace inadequate UI or engine subsystems while preserving real user value and hard security boundaries.
6. **Product discovery before engineering hardening** — Build, launch (`debug-diagnostic`), experience, critique, and refine rapidly before writing exhaustive plans, regression suites, or campaign docs. Once an exceptional direction is proven, harden and qualify it without diluting its identity.
7. **Deep independent thinking** — Be relentlessly self-critical. Challenge your own layout, interaction, and architecture choices; never settle for technically passing but aesthetically mediocre results.
8. **Efficient autonomy** — Use available tools, references, skills, and subagents opportunistically; parallelize independent work and keep context lightweight and durable.
9. **Quality over quota conservation** — Never cut corners on meaningful product craft to save tokens or turns.

Always aim for decisions that elevate **UX, DX, and AX** together without breaking real invariants.

### Experimental Product Development vs. Production Hardening

- **Experimental / discovery work** (new surfaces, interaction redesigns, visual polish, rapid prototyping): iterate directly in an isolated worktree, launch `FastFiles.exe` to judge the live product with your own eyes, and skip heavy OpenSpec/campaign ceremony until the direction is proven.
- **Production integration / hardening** (merging to `main`, touching IPC/service/installer boundaries, release prep): enforce `/W4 /WX`, all security invariants below, focused + full CTest suites, UIA/E2E checks where relevant, and `ffdoc_drift_tests` after doc edits.

### Workspace Safety

- Follow `D:\Documents\tryPython\AGENT_WORKSPACE_RULES.md`. Use isolated git worktrees under `D:\Documents\tryPython\_AgentWorktrees\FastFiles\<slug>`.
- **Never rebuild or replace `D:\Documents\tryPython\FastFiles\build\debug`** — a Windows logon scheduled task runs it directly.

## What this is & Architecture

FastFiles is a Windows-only C++20 native file manager built around a persistent NTFS index (`CMakeLists.txt` `FATAL_ERROR`s on non-Windows; Win32/COM/Direct2D/NTFS only). Its core security decision is a **three-process privileged/unprivileged split** so raw MFT/USN access never forces the app to run elevated for normal use. Before touching process boundaries, IPC, or the security model, read `openspec/changes/establish-architecture-foundation/design.md` (decisions D1–D6 + Risks).

Each `src/<name>/` is a CMake target (public headers in `include/ff*`, implementation in `src/`; exception: `src/indexsvc/` hosts `ffmftparser`, `ffindexsvcprobes`, and `FastFilesIndexSvc` with internal headers in `src/indexsvc/src/`):

- **FastFilesIndexSvc** (`src/indexsvc/`) — **privileged** Windows service running under **LocalSystem** as a deliberately *constrained privileged broker* (see `openspec/changes/resolve-raw-volume-privilege-insufficiency/evidence/matrix-execution-and-selection.md`). Intentionally stateless: a thin relay for raw MFT/USN bytes with no index or query parsing, constrained by a closed command surface, symmetric signed-peer auth, query-only client SCM rights, and startup privilege-set verification.
- **FastFilesEngine** (`src/engine/`, entry `src/engine/src/Main.cpp`) — **unprivileged**, per-logon-session process owning the index and privileged-connection lifecycle.
- **FastFiles** (`src/ui/`) — desktop `WIN32` GUI using Direct2D/DirectComposition (`d3d11`, `dxgi`, `d2d1`, `dwrite`, `dcomp`).
- **FastFilesSetup** (`src/installer/`) — installer/setup entry point driving `ffsetup`.
- **Shared libs**: `ffprotocol` (wire protocol), `ffipc` (named-pipe framing/listener), `ffindexstore` (SQLite + in-memory projection), `ffsearch` (query parsing/history), `ffsetup` (install-time service/group/ACL/task/Authenticode ops), `fftest` (privilege-diagnostics probe).

Key runtime seams:

- **UI presentation layer** (`src/ui/src/`): Fluent-style design tokens in `UITheme.h` (`GetUiTheme(bool dark)`, `UiMetrics`, `gUiDarkTheme`, `UiSystemHighContrast()`), shared helpers `UiStyle.h`, `UiAnimation.h` (`SystemAnimationsEnabled()` + `FloatAnimation`), and off-thread DPI-aware `IconCache.h` (`WM_APP_ICON_READY`). Source colors/radii/spacing from tokens rather than hardcoded `RGB`/`GetSysColor` literals (except High-Contrast fallbacks). Recover `D2DERR_RECREATE_TARGET` via `Renderer`.
- **Home / Quick Access**: typed `NavigationLocation` (`FileSystem`/`Home` — Home's path is empty and must never reach Win32 filesystem APIs), rendered in `ColumnView` from `HomeData` with headless layout seam `src/ui/include/ffui/HomeLayout.h`. Zero service dependency — must work in degraded mode.
- **IPC**: two named-pipe seams only (`Engine↔Service` elevation boundary; `Engine↔UI` same-privilege control plane).
- **Zero-IPC keystroke search**: the engine publishes immutable, generation-named memory-mapped sections (`kSnapshotSectionNameFormat`), commits before notifying (`CommitGeneration`; generation 0 = none), and the UI reads/filters/sorts in-process (`SnapshotFormat.h`, `SnapshotPublisher.cpp`, `EngineClient::ReadSnapshotWithGeneration`).

## Current state: degraded mode is the active path

The privileged MFT/USN scan is implemented (`VolumeScanner.cpp`, `UsnJournalReader.cpp`, `MftParser.cpp`, `ServiceConnection.cpp`), but degraded mode remains the active path because mutual-auth signature pins are placeholders and live-service validation is pending. Degraded mode (`DegradedModeEnumerator`, `DirectoryWatcher`) is a first-class permanent path — all UI and engine work must work smoothly without the service.

## Security invariants — do not regress

- **Closed command protocol.** `src/protocol/include/ffprotocol/Commands.h` is the fixed enum (`Handshake / EnumerateVolumes / StartVolumeScan / OpenUsnJournal / StopVolumeScan / CloseUsnJournal / Heartbeat` + scan/journal batches). Never add a generic "open path/handle" primitive.
- **Connection-scoped opaque handles.** `VolumeId`/`JournalId` are opaque and scoped to the creating connection.
- **Frame/parser hardening.** Check `kMaxFrameSize` (1 MiB in `Frame.h`) before any allocation using `u64`/`size_t` arithmetic. Cross-validate batch counts against received bytes; reject out-of-range length-prefixed fields outright (never clamp). Treat raw on-disk NTFS attribute bytes as untrusted.
- **Symmetric mutual authentication.** Both directions verify peer image path (under ACL-locked install dir) and pinned Authenticode thumbprint, re-validated periodically. Production `release` fails closed without real pins (`FASTFILES_ENGINE_SIGNATURE_THUMBPRINT` / `FASTFILES_INDEX_SVC_SIGNATURE_THUMBPRINT`) — never weaken this.
- **No SCM control rights to clients.** `FastFilesUsers` gets `SERVICE_QUERY_STATUS/CONFIG` only.
- **Never forward file content.** MFT parser reads only `$STANDARD_INFORMATION` and `$FILE_NAME`, never `$DATA`.
- **DLL hardening.** `SetDefaultDllDirectories` before any `LoadLibrary`; fully-qualified paths or static linking.

## Build, run, and test

Run from a Visual Studio developer PowerShell on Windows (normal CMake/Ninja discovery; `FASTFILES_NINJA_EXE` is optional; the verification harness discovers VS via `vswhere`). `kilo.json` already allows bash commands.

```powershell
# Local app launch (no admin, no service, no cert):
cmake --preset debug-diagnostic && cmake --build --preset debug-diagnostic
.\build\debug-diagnostic\src\ui\FastFiles.exe

# Build & test:
cmake --preset debug && cmake --build --preset debug
ctest --preset debug
ctest --test-dir build/debug -R ffprotocol_fuzz_tests --output-on-failure
cmake --preset analyze && cmake --build --preset analyze   # + MSVC /analyze
```

<!-- ff-truth:configure-presets-all -->
Presets: `debug`, `debug-diagnostic` (Debug-only disposable UIA/degraded validation seam), `release`, `release-test` (RelWithDebInfo unsigned test artifact), `analyze` (Debug + `/analyze` via `FASTFILES_STATIC_ANALYSIS=ON`), `asan` (Debug + ASan via `/fsanitize:address`).
<!-- /ff-truth:configure-presets-all -->
<!-- ff-truth:test-presets-all -->
CTest presets exist for `debug`, `release`, and `release-test` only; no other configure preset defines a CTest preset.
<!-- /ff-truth:test-presets-all -->

Compiler/linker flags are strict and non-negotiable (`/W4 /WX /permissive- /sdl /guard:cf /Zc:__cplusplus`; link `/DYNAMICBASE /NXCOMPAT /guard:cf`). Keep `third_party/sqlite/` untouched.

### Testing conventions

- Plain C++ executables registered with CTest (no gtest/catch), using `tests/TestSupport.h` (`fftest::Check` / `fftest::FailureCount`). Naming: `test_<behavior>.cpp`, `bench_<behavior>.cpp`. Test name equals target name (`-R <substring>`).
- Keep `tests/protocol/test_fuzz.cpp` updated when protocol parsing changes; use `asan` preset for parser/fuzz checks.
- Run `ffdoc_drift_tests` (`pwsh -NoProfile -File tests/drift/check_doc_drift.ps1`) after editing root guidance docs.
- Black-box UI E2E tests live in `verify/e2e/`: run `.\dev.ps1 test-e2e` or `.\dev.ps1 test-e2e -Filter navigation` (launches `build\debug-diagnostic\src\ui\FastFiles.exe`).
- **Normal dev vs. privileged trust-store tests**: ordinary work uses the portable CTest suite (`ffengine_authenticode_verification_tests`, `ffsetup_package_trust_tests`) with no admin or cert. Never mutate `CurrentUser\Root` or reopen `.agent/execplans/fastfiles-production-validation.md` unless the user explicitly asks for privileged/signing validation (`pwsh ./verify/run_privileged_trust_tests.ps1`, opt-in `-DFASTFILES_ENABLE_PRIVILEGED_TRUST_TESTS=ON`).

### Verification & autonomous harness (hardening / release)

`verify/verify.ps1` is the verification harness entry point (`pwsh ./verify/verify.ps1 build` or `doctor`).
<!-- ff-truth:verifier-verbs -->
Fixed non-interactive verbs: `build`, `install`, `run`, `diagnose`, `report`, `repair`, `gate`, `list`, `doctor`, `status`, `release-readiness`, and `release-candidate` (authoritative definition: the `$Verb` `ValidateSet` in that script).
<!-- /ff-truth:verifier-verbs -->
<!-- ff-truth:exit-codes -->
Exit codes: `0`=PASS, `1`=FAIL, `2`=SKIPPED, `3`=HARNESS ERROR, `10`=NOT-YET-IMPLEMENTED (authoritative values: the `$Exit*` constants in that script).
<!-- /ff-truth:exit-codes -->
Tier-1 install/service verbs require `-Elevate`. For full automated verification/evidence runs, see `verify/intake.ps1` and `AUTONOMOUS.md`. **Never read or glob `verify/runs/`, `verify/baselines/`, or `verify/.signing/`.**

## UI Automation conventions

- Custom-rendered surfaces answer `WM_GETOBJECT` (`UiaRootObjectId`) via `UiaReturnRawElementProvider` through the `ffui::UiaSurface` seam (`src/ui/include/ffui/UiaSurface.h`). No accessibility-only shadow state, pixel hacks, or hidden test hooks.
- Namespace-scoped runtime IDs (`src/ui/src/UiaRuntimeIds.h`); stale elements fail with `UIA_E_ELEMENTNOTAVAILABLE`. Flip `UiaOwnerState` dead on `WM_DESTROY`/destructor; zero provider overhead when no client is attached. Physical screen pixels via `UiaViewGeometry` (no 96-DPI assumptions).

## Lightweight context & specs

- **Durable context**: for multi-session work, keep concise notes (decisions, file pointers, blockers, next step) in `docs/agent/WORKSTATE.md` rather than transcripts. Live branch, HEAD, and CI status are always derived from Git/GitHub — never create self-referential SHA loops or leave dirty worktrees.
- **OpenSpec**: existing specs live in `openspec/changes/<name>/` and `openspec/lifecycle.json` tracks their lifecycle. Consult `design.md`/`tasks.md` when working on an existing tracked change, and use OpenSpec for major hardening or multi-phase specs — do not force OpenSpec ceremony on rapid product exploration or small fixes.

## Coding style & commits

Four-space indent, opening brace on same line, `PascalCase` types/public methods, `camelCase` locals/params, trailing-underscore members (`store_`), `kPascalCase` constants, `ff<component>` namespaces. Self-contained headers; standard C++ types at boundaries.

Use concise, imperative commit subjects. For PRs, summarize user-facing behavior, link relevant issues/tasks, list validation commands, include screenshots for visible UI changes, and call out privilege/installer/schema impacts.
