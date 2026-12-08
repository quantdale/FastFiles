# FastFiles Product Evolution & Hardening ExecPlan (2026-12)

- **Plan Revision:** `FastFiles Master Plan v2.0 (Phase B Waves 1–3 Complete & Locally Qualified at 10cf6c24)`
- **Authoritative Baselines:** Phase A `c103dae0bce5d1658c46160247fabdd10b47c6fd` → Integrated Phase B Implementation **`10cf6c2440eafdb216d80f2d94ad9d8cbea68035`** (derive live branch/HEAD/`origin/main` externally)
- **Status:** **PHASE B COMPLETE (WAVES 1–3 IMPLEMENTED, REMOTELY INTEGRATED & HEADLESS-QUALIFIED AT `10cf6c24`; INTERACTIVE / PRIVILEGED / RELEASE GATES DEFERRED; WAVE 4 DEFERRED)**
- **Canonical Cross-Links:**
  - Master Roadmap: `docs/agent/MASTER_PLAN.md`
  - Complete Findings Register: `docs/agent/FINDINGS_REGISTER_2026-12-08.md`
  - OpenSpec Lifecycle Manifest: `openspec/lifecycle.json`
  - Repository Workstate: `docs/agent/WORKSTATE.md`

## Objective

Execute the owner-approved Waves 1–3 stabilization, security hardening, file-operation data-safety repair, engine/store concurrency & OOM hardening, native UI resource/DPI/accessibility stabilization, profile-gated startup/search optimization, and distribution/CRT/CI-ASan convergence across six native OpenSpec changes (`Changes 1–6`), advancing FastFiles to verified Local/Unprivileged Product Qualification while keeping privileged/external Level 4 gates honestly separated.

## Guardrails

1. **Gate A Mandatory:** Zero edits to `src/`, `tests/`, `third_party/`, `cmake/`, `CMakeLists.txt`, `CMakePresets.json`, `.github/`, or `verify/` prior to explicit owner approval.
2. **Preserve Architectural & Security Invariants:** Preserve `establish-architecture-foundation` D1–D6 (three-process split, LocalSystem constrained broker, closed 6-command protocol, symmetric pinned Authenticode auth, query-only SCM rights, `$DATA`-free MFT parser), fail-closed production Release pins, degraded-mode first-class operation, `UITheme.h` `Native Precision Workspace` tokens, and Column-View-first browsing.
3. **Host & Fixture Safety:** Never stop, restart, or modify live `FastFilesIndexSvc`; never rebuild or overwrite root `build/debug` (live `FastFilesEngine` Scheduled Task); never mutate `%LOCALAPPDATA%\FastFiles` or certificate stores; run all builds/E2E/benchmarks in isolated out-of-tree dirs or temporary detached worktrees with marker-guarded disposable fixtures.
4. **Honest Qualification:** Never weaken assertions, hide regressions, or claim Level 3/4 qualification while privileged MFT/USN, production signing, clean-host install, or physical multi-monitor/DPI/High-Contrast matrices remain externally blocked.

## Decision & Deviation Ledger (Owner Decisions Incorporated)

| # | Decision | Status | Encoding |
|---|---|---|---|
| OD-1 | Waves 1–3 (Changes 1–6) in scope; Wave 4 (Changes 7–8) deferred to separate future approval while preserving unified next-gen file manager vision | Locked | `MASTER_PLAN.md`, `openspec/lifecycle.json` |
| OD-2 | Prefer static MSVC CRT (`/MT`) for Release & `release-test` (Debug/ASan stay `/MDd`), justified by 100% static internal/SQLite libs and Win32/COM boundaries; document fallback to `/MD` + VC++ Redistributable if contradicted | Locked | Change 6 `design.md` D1 |
| OD-3 | Exclude `--run-candidate-matrix` from production Release `FastFilesIndexSvc` and exclude unsupported `ReFS` from `EnumerateFixedNtfsVolumes()` (truthful degraded fallback) | Locked | Change 1 `design.md` D5 |
| OD-4 | Allow safe collision-free same-folder `Copy` duplication; keep same-folder `Move` as safe no-op without source deletion | Locked | Change 2 `design.md` D3 |
| OD-5 | Retain `external-evidence-only` for raw-volume `DeviceIoControl` finite kernel completion (`task 5.4`); apply safe in-loop mitigations and document residual limit | Locked | Change 1 `design.md` D5, Change 6 `design.md` D4 |
| OD-6 | Retain Column-View-first development; defer List/Grid browse views until foundations are qualified | Locked | Change 4 `proposal.md`, `MASTER_PLAN.md` |

## Ordered Execution Slices & Parallel-Safe Ownership (Post-Gate A Only)

### Wave 1 — P0/P1 Security, Data Safety & Core Concurrency (Parallel-Safe with Strict File Ownership)
- **Slice 1A — `harden-privilege-and-installer-lifecycle`:**
  - *Exclusive files:* `src/protocol/{include,src}/{Records,Diagnostics,SnapshotFormat,UiProtocol}` (excl. `FolderAggregateResultV2` overflow flag), `src/ipc/`, `src/indexsvc/`, `src/setup/`, `src/installer/`.
  - *Closes:* `FF-P0-01`, `FF-P0-02`, `FF-P1-01..07`, `FF-P2-01..04`, `FF-P3-01` + MFT/USN/manifest/settings ASan fuzzers.
- **Slice 1B — `repair-fileops-safety-and-explorer-dragdrop`:**
  - *Exclusive files:* `src/ui/src/{FileOperations,FileOperationPolicy,NewFileWriter,ConflictDialog,OleDragDrop,QuickActions,SelectionModel,CommandSystem}.*`, FileOps/DragDrop/Clipboard/Right-Click/Undo/Rename/Properties handlers in `WindowShell.cpp`, `ColumnView::OnRightMouseDown`.
  - *Closes:* `FF-P0-03`, `FF-P1-08..14`, `FF-P1-32`, `FF-P2-05..10`, `FF-P3-02`, plus `original-vision-journey-recovery` task `4.11`.
- **Slice 1C — `harden-engine-memory-concurrency-and-search-correctness`:**
  - *Exclusive files:* `src/engine/`, `src/indexstore/`, `src/search/`, `src/ui/include/ffui/SnapshotAggregate.h`, `src/ui/src/EngineClient.*`, `FolderAggregateResultV2` overflow flag in `src/protocol/`.
  - *Closes:* `FF-P0-04..07`, `FF-P1-04` *(engine)*, `FF-P1-15..21`, `FF-P2-11..20`, `FF-P3-03`.
- *Parallel Safety Note:* Wave 1B has zero file overlap with Waves 1A and 1C. Waves 1A and 1C share only one coordinated rebase seam (`src/protocol/{include/ffprotocol,src}/UiProtocol.{h,cpp}` + `tests/protocol/` — `ParseIndexedSearchResponse{,V2}` in 1A vs `FolderAggregateResultV2` overflow flag in 1C). Each slice lands via its own focused branch + PR + `@codex review` + green 6/6 CI, with whichever of 1A/1C merges second rebasing that seam cleanly.

### Wave 2 — Native UI Resources, DPI, Preview Safety & Accessibility (Depends on Slices 1B & 1C)
- **Slice 2 — `stabilize-native-ui-resources-dpi-and-accessibility`:**
  - *Exclusive files:* `src/ui/src/{Main,Renderer,UITheme,UiComponents,IconCache,ColumnView,NavigationChrome,NavigationSidebar,SearchPanel,StorageAnalysis,TreemapView,Preview,CommandPalette,SettingsDialog,EngineClient,OwnedMessageDrain,WindowShell}.*`.
  - *Closes:* `FF-P1-04` *(UI)*, `FF-P1-22..28`, `FF-P1-33`, `FF-P2-21..28`.

### Wave 3 — Profile-Gated Performance & Distribution/CI Convergence (Parallel-Safe After Dependencies)
- **Slice 3A — `accelerate-startup-and-indexed-search-workloads` (Depends on Slice 1C):**
  - *Exclusive files:* `src/indexstore/{Store,NamePool,Projection}.*`, `src/engine/src/IndexPipeline.cpp`, `src/search/`, `tests/*/bench_*.cpp`, `docs/benchmarks/`.
  - *Rule:* Profile first (`>= 20` warm reps, `p50`/`p95`/`p99`); retain each optimization only when profiling confirms material net gain without regression.
- **Slice 3B — `converge-distribution-crt-asan-and-release-qualification` (Depends on Slices 1A & 2):**
  - *Exclusive files:* `CMakeLists.txt`, `CMakePresets.json`, `cmake/`, `third_party/sqlite/CMakeLists.txt`, `src/engine/CMakeLists.txt`, `src/ui/src/{FastFiles.rc,FastFiles.manifest,FastFiles.ico,EngineClient.cpp,WindowShell.cpp}`, `src/installer/src/InstallSteps.cpp` (shortcut/Uninstall), `.github/workflows/ci.yml`, `verify/`, `tools/`, `openspec/lifecycle.json`, `docs/agent/WORKSTATE.md`.
  - *Closes:* `FF-P1-04` *(`/DEPENDENTLOADFLAG`)*, `FF-P1-29..31`, `FF-P1-34`, `FF-P2-29..31`, `FF-P3-04..07` + reconciles `original-vision-journey-recovery` and `legacy-protocol-correctness-and-raw-volume-cancellation-closure`.

## Validation Ladder (Per Slice & Final Phase C Qualification)

1. Red-first reproducer proving each defect before fix, then green after fix.
2. Focused component CTests + full isolated `debug` and `release-test` CTests (`147+` tests).
3. Full `/analyze` warning-clean build + expanded `asan` suite (including `sqlite3.c`).
4. Policy & governance gates: `verify/check_source_markers.ps1`, `verify/check_diagnostic_policy.ps1`, `tests/drift/check_doc_drift.ps1`, `verify/status/tests/Test-ProjectStatus.ps1`, `verify/providers/tests/Test-ProviderContract.ps1`, `openspec validate --all --strict`, `git diff --check`.
5. Native runtime qualification in isolated worktree: `Run-FastFilesE2E.ps1 -Filter all`, `Test-FileConflictActions.ps1 -Filter apply-all`, live single-pane `drag-in-from-explorer`, idle-CPU/memory & 1,000-repaint COM-ref check, direct pixel inspection of 120-DPI Light/Dark screenshots, and `>= 20`-rep `p50`/`p95`/`p99` Release benchmarks.
6. GitHub PR per slice with mandatory `@codex review`, remediation of all valid findings, verified 6/6 hosted CI on final PR head, ordinary non-force merge, and post-merge remote SHA verification.

## Exit Criteria

- All 6 approved OpenSpec changes (`Changes 1–6`) implemented, strictly validated, synced, and reconciled in `openspec/lifecycle.json`.
- All 7 P0s, 34 P1s, 31 P2s, and 7 P3s (79 findings total) resolved with regression tests (or explicitly documented with owner-approved fallback).
- Local/Unprivileged Product Qualification achieved on exact integrated `main` SHA; Privileged and Level 4 Release Qualification gates remain transparently documented as `BLOCKED_EXTERNAL` until authorized external environments/signing are supplied.

## Progress, Integrated Validation & Outcomes (`10cf6c24`)

- **Merged PRs #39–#47 (all green hosted CI, non-force merges to `main`):**
  - PR #39 (`34a67c8`): Gate A Master Plan v2.0 + detached-HEAD `ProjectStatus.psm1` fix (6/6 CI PASS).
  - PR #40 (`a507757`): Slice 1A / **C1** `harden-privilege-and-installer-lifecycle` (12/12 CI PASS; `completed`, 18/18 tasks).
  - PR #41 (`0e8d2ca`): Slice 1B / **C2** `repair-fileops-safety-and-explorer-dragdrop` (12/12 CI PASS; `active`, 13/15 — interactive `SendInput` E2E `3.4`/`5.1` deferred).
  - PR #42 (`957ccd0`): Slice 1C / **C3** `harden-engine-memory-concurrency-and-search-correctness` (12/12 CI PASS; `completed`, 15/15 tasks).
  - PR #43 (`7d1ddf4`): Slice 2 / **C4** `stabilize-native-ui-resources-dpi-and-accessibility` (12/12 CI PASS; `active`, 15/16 — interactive desktop/multi-monitor `5.1` deferred).
  - PR #44 (`fd2bd4a`): Slice 3A / **C5** `accelerate-startup-and-indexed-search-workloads` (12/12 CI PASS, Codex `+1`; `active`, 6/7 — interactive UI / elevated service `4.1` deferred; full `>= 20`-rep report in `docs/benchmarks/accelerate-startup-and-indexed-search.md`).
  - PR #46 (`50069f0`): PR #42 Codex P1 remediation (`#discussion_r4839918654` reconciliation OOM cold-fallback coverage, 12/12 CI PASS, Codex `+1`, thread resolved).
  - PR #47 (`6b5b7b7`): PR #43 Codex P1/P2 remediation (`#discussion_r4840463639` sidebar UIA fragment root, `#discussion_r4840463653` Settings DPI relayout, `#discussion_r4840463664` WindowShell versioned async file-attribute cache, 12/12 CI PASS, all 3 threads resolved).
  - PR #45 (`10cf6c2`): Slice 3B / **C6** `converge-distribution-crt-asan-and-release-qualification` (12/12 CI PASS, Codex clean review on `7dabe72e` + `b941d1c` `Invoke-CleanHostCertification.ps1` `executionProof` fix, thread `4841451168` resolved; `active`, 11/13 — external/interactive `4.3`/`5.1` deferred).
- **Integrated Verification on Exact `10cf6c24` (isolated out-of-tree worktree):**
  - Debug: `531/531` targets (0 warnings), **`153/153` CTests PASS** (`710.25 s`).
  - `release-test`: `531/531` targets (0 warnings), **`153/153` CTests PASS** (`754.14 s`).
  - PE / Static CRT (`/MT`): `dumpbin /DEPENDENTS` confirmed **0 dynamic MSVC CRT DLLs** on `FastFiles.exe`, `FastFilesEngine.exe`, `FastFilesIndexSvc.exe`, and `FastFilesSetup.exe`.
  - Expanded ASan (14 CI targets incl. `sqlite3.c`): `79/79` targets, **`14/14` CTests PASS** (`189.29 s`, 0 ASan errors).
  - MSVC `/analyze`: **`531/531` targets PASS** (`437.35 s`, 0 warnings, 0 errors).
  - OpenSpec & Lifecycle: 6/6 approved changes valid, **`114/114` `--all --strict` PASS**, `pwsh ./verify/verify.ps1 status` (`OpenSpec lifecycle model: PASS`), post-edit `ffdoc_drift_tests` PASS, `git diff --check` 0 issues.
- **Honest Residual Deferrals & Wave 4:**
  - Interactive foreground desktop `SendInput` E2E (`C2 3.4/5.1`, `C4 5.1`, `C5 4.1`, `C6 4.3/5.1`, `original-vision-journey-recovery 4.1/4.2/4.3/4.11`) remains honestly unchecked until an interactive desktop session is available.
  - Privileged (`FastFilesIndexSvc` live MFT/USN, elevated install/rollback, OD-5 `legacy-protocol-correctness-and-raw-volume-cancellation-closure` task `5.4`), physical multi-monitor/DPI/High-Contrast/OneDrive matrix, and Level 4 signed Release gates remain `BLOCKED_EXTERNAL`.
  - **Wave 4 (Changes 7–8)** remains deferred to separate future owner approval per OD-1.
