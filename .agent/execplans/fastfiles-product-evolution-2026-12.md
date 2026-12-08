# FastFiles Product Evolution & Hardening ExecPlan (2026-12)

- **Plan Revision:** `FastFiles Master Plan v2.0 (Gate A Qualified)`
- **Authoritative Baseline:** `c103dae0bce5d1658c46160247fabdd10b47c6fd` (`main` == `origin/main`)
- **Status:** **PHASE A COMPLETE — AWAITING GATE A OWNER APPROVAL (NO IMPLEMENTATION STARTED)**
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
