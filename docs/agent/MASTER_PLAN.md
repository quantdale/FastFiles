# FastFiles Canonical Master Engineering Roadmap

- **Plan Revision:** `FastFiles Master Plan v2.0 (Phase B Waves 1–3 Implemented, Remotely Integrated & Locally Qualified at 10cf6c24)`
- **Date:** 2026-12-08
- **Repository:** `quantdale/FastFiles` (Phase A baseline `c103dae0bce5d1658c46160247fabdd10b47c6fd` → integrated Phase B implementation baseline **`10cf6c2440eafdb216d80f2d94ad9d8cbea68035`**; derive live branch/HEAD/`origin/main` externally at resume)
- **Hosted CI Baselines:** Phase A `c103dae` run `44352708488` (6/6 SUCCESS); Phase B PRs #39–#47 all merged to `main` with green required CI (`6/6` on #39; `12/12` on #40–#47)
- **Lifecycle Status:** **PHASE B COMPLETE (WAVES 1–3 IMPLEMENTED, REMOTELY INTEGRATED & LOCALLY QUALIFIED AT `10cf6c24`; INTERACTIVE DESKTOP / PRIVILEGED / RELEASE GATES HONESTLY DEFERRED; WAVE 4 DEFERRED)**
- **Authoritative Companion Artifacts:**
  - Complete 79-Finding Register: `docs/agent/FINDINGS_REGISTER_2026-12-08.md`
  - Repository-Native ExecPlan: `.agent/execplans/fastfiles-product-evolution-2026-12.md`
  - OpenSpec Lifecycle Manifest: `openspec/lifecycle.json`
  - Durable Workstate: `docs/agent/WORKSTATE.md`
  - Isolated Phase A Baseline Evidence Root (out-of-repo): `D:\Documents\tryPython\_AgentArtifacts\FastFiles\sessions\20261208-phase-a-baseline\`

---

## 1. Executive Summary & Mission

FastFiles is a Windows-only C++20 native file manager built around a persistent NTFS index and a **three-process privileged/unprivileged split** (`FastFilesIndexSvc` LocalSystem constrained broker ↔ `FastFilesEngine` unprivileged per-session index/search engine ↔ `FastFiles` Direct2D/DirectComposition Column-View shell).

Phase A combined a 5-stream read-only codebase audit, direct line-by-line source verification of critical defects, direct visual inspection of 4 committed 120-DPI rendered screenshots, live Refero UX benchmarking, and isolated native Windows baseline builds/CTests/benchmarks/resource probes on exact `c103dae`. This produced **79 verified findings** (**7 P0**, **34 P1**, **31 P2**, **7 P3**), including **2 live `release-test` CTest failures** reproduced on `c103dae` (`FF-P1-33`, `FF-P1-34`).

The approved engineering strategy is **foundation-first across Waves 1–3 (Changes 1–6)**:
1. Eliminate all P0/P1 privilege-boundary, installer-rollback, drag-drop data-loss, kernel-UAF, concurrency, and OOM/UB defects first.
2. Stabilize native Direct2D/WIC resource ownership, per-monitor DPI scaling, preview cloud-placeholder safety, and UIA/keyboard/High-Contrast accessibility.
3. Accelerate startup open (`Store::Open`) and indexed search workloads under strict profile-first (`>= 20` warm repetitions) gating.
4. Converge Release distribution (static `/MT` CRT, `WIN32` engine subsystem, icons/manifests/shortcuts), expanded ASan/CI coverage, and truthful release-qualification tooling.
5. Defer **Wave 4 (Changes 7–8)** competitive feature expansion to a separate future approval while preserving the unified next-generation Windows file manager vision.

### Host Safety Constraints (Mandatory Across All Phases)
- **Live `FastFilesIndexSvc`** (PID `32332`, `Running` / `Automatic` at baseline): **DO NOT** stop, restart, reconfigure, or reinstall.
- **Root `build/debug/`** (referenced by live Windows Scheduled Task `FastFilesEngine`): **DO NOT** clean, reconfigure, or overwrite.
- **Live user state (`%LOCALAPPDATA%\FastFiles`), certificate stores, registry, and host display/theme settings:** **DO NOT** mutate.
- All local builds, CTests, benchmarks, and UI tests execute in isolated out-of-tree build directories or temporary detached git worktrees with marker-guarded disposable fixtures and private `LOCALAPPDATA`.

---

## 2. Resolved Owner Decisions (Locked into Planning Artifacts)

| ID | Topic | Resolved Owner Decision | Authoritative Encoding |
|---|---|---|---|
| **OD-1** | Approved Planning Scope | **Waves 1–3, Changes 1–6** approved for planning. Defer **Wave 4 (Changes 7–8)** to a separate future approval while preserving the broader unified next-generation file manager vision. | `MASTER_PLAN.md` §4 & §7, `openspec/lifecycle.json`, ExecPlan |
| **OD-2** | Release CRT Strategy | Prefer **static MSVC CRT (`/MT`)** for `release` and `release-test` (keeping `debug`, `debug-diagnostic`, `analyze`, `asan` on `/MDd`), subject to dependency inventory, ABI compatibility, cross-module resource ownership, packaging, servicing/security, and representative compatibility verification. Document fallback to `/MD` + VC++ Redistributable if contradicted. | Change 6 `design.md` D1 & `tasks.md` 1.1–1.2 |
| **OD-3** | Production Service Surface | Exclude test-only `--run-candidate-matrix` from production `Release` `FastFilesIndexSvc` builds and exclude unsupported `ReFS` from `EnumerateFixedNtfsVolumes()`, preserving truthful degraded fallback behavior. | Change 1 `design.md` D5 & `tasks.md` 4.1 |
| **OD-4** | Same-Folder Copy & Move | Allow safe in-place **Copy** duplication with collision-free naming (`file (2).txt` / Keep-Both planner reservation). Keep same-folder **Move** as a safe no-op without source deletion or misleading results. | Change 2 `design.md` D3 & `tasks.md` 2.2 |
| **OD-5** | Raw-Volume `DeviceIoControl` Cancellation | Retain `external-evidence-only` disposition for architectural replacement (`legacy-protocol-correctness-and-raw-volume-cancellation-closure` task `5.4`) until an elevated live-volume test host is available. Document residual risk and apply safe in-loop mitigations without concealing the limit. | Change 1 `design.md` D5, Change 6 `design.md` D4, `MASTER_PLAN.md` §9 |
| **OD-6** | List / Grid Browse Views | Retain **Column-View-first** development and defer new List/Grid browse view development until foundations are qualified. Do not remove any existing working functionality. | Change 4 `proposal.md`, `MASTER_PLAN.md` §4 |

### OD-2 Static CRT (`/MT`) Feasibility Summary
- **Dependency Inventory:** `dumpbin /DEPENDENTS` on all 4 `release-test` executables confirms **100% static internal libraries** (`ffprotocol`, `ffipc`, `ffindexstore`, `ffsearch`, `ffsetup`, `ffmftparser`, `sqlite3`) and **zero third-party DLLs**; the only non-OS runtime imports are `MSVCP140.dll`, `VCRUNTIME140.dll`, and `VCRUNTIME140_1.dll`.
- **ABI & Cross-Module Ownership:** No C++ heap allocations, STL objects, `FILE*`, or `errno` cross any DLL boundary. All external calls cross stable Win32/COM/Direct2D/DirectWrite/WIC/Shell C-ABI boundaries (`CoTaskMemFree`, `LocalFree`, `IUnknown::Release`, `CloseHandle`).
- **Packaging & Servicing Trade-off:** `/MT` eliminates `STATUS_DLL_NOT_FOUND` on clean Windows hosts without bundling a ~25 MB VC++ Redistributable installer. Trade-off: CRT security updates require rebuilding and shipping updated FastFiles binaries rather than relying on Windows Update / VCRedist servicing, which is standard for self-contained native Windows tools and explicitly tracked in Change 6.
- **Fallback Trigger:** If any static-CRT compatibility test in Change 6 (`1.2`) uncovers a material COM/Shell/WinRT or CRT-state regression, revert to `/MD` + bundled VC++ Redistributable preflight and return to the owner for decision.

---

## 3. Architecture, Privilege Boundaries & Locked Invariants

```mermaid
flowchart LR
  subgraph Svc["FastFilesIndexSvc (LocalSystem — Constrained Broker)"]
    MFT["VolumeScanner / MftParser\n($STANDARD_INFORMATION + $FILE_NAME only;\nNEVER $DATA)"]
    USN["UsnJournalReader\n(NTFS Fixed Volumes Only)"]
    SVCPIPE["Named Pipe Server\n(Closed 6-cmd Protocol +\nMutual Pinned Authenticode)"]
  end

  subgraph Eng["FastFilesEngine (Unprivileged Per-Session)"]
    CONN["PrivilegedConnection /\nVolumeSessionManager"]
    DEG["DegradedModeEnumerator +\nDirectoryWatcher\n(Permanent First-Class Path)"]
    STORE["SQLite Store + Projection +\nTrigram/Literal Search"]
    MMAP["Immutable Generation-Named\nMemory-Mapped Snapshots"]
    UIPIPE["Same-Privilege Control Pipe\n(UiServer)"]
  end

  subgraph UI["FastFiles (Unprivileged WIN32 / D2D / DComp Shell)"]
    CLIENT["EngineClient\n(Zero-IPC-Roundtrip Search)"]
    SHELL["WindowShell / ColumnView /\nSearchPanel / Preview / Storage"]
    FILEOPS["FileOperations / OleDragDrop /\nUIA Providers"]
  end

  MFT --> SVCPIPE
  USN --> SVCPIPE
  SVCPIPE <-->|"Hardened Elevation Boundary\n(Named Pipe Only)"| CONN
  CONN --> STORE
  DEG --> STORE
  STORE --> MMAP
  STORE --> UIPIPE
  MMAP -->|"In-Process Read"| CLIENT
  UIPIPE <-->|"Control Plane Only"| CLIENT
  CLIENT --> SHELL
  SHELL --> FILEOPS
```

### Locked Healthy Invariants (Must Not Regress)
1. **Foundation Decisions D1–D6** (`openspec/changes/establish-architecture-foundation/design.md`): three-process split, stateless LocalSystem constrained broker, closed 6-command service protocol, connection-scoped opaque `VolumeId`/`JournalId`, symmetric mutual pinned Authenticode authentication, query-only SCM rights for `FastFilesUsers`, `$DATA`-free MFT parser, and strict `SetDefaultDllDirectories` DLL hardening.
2. **Fail-Closed Production Release Pins:** Production `Release` builds MUST fail closed without authorized `FASTFILES_ENGINE_SIGNATURE_THUMBPRINT` and `FASTFILES_INDEX_SVC_SIGNATURE_THUMBPRINT`.
3. **Degraded Mode as First-Class Path:** Every UI, search, browse, preview, and file-operation workflow must remain fully operational without `FastFilesIndexSvc`.
4. **Zero-IPC-Roundtrip Snapshot Search:** Generation-named immutable memory-mapped sections committed before handoff.
5. **UI Presentation & Semantic UIA:** Single Fluent-style token system in `UITheme.h`, High-Contrast respect, `SystemAnimationsEnabled()` gating, and `ffui::UiaSurface`-backed UIA providers with namespace-scoped stale-safe runtime IDs.
6. **Strict Toolchain Hygiene:** `/W4 /WX /permissive- /sdl /guard:cf /Zc:__cplusplus`, `/DYNAMICBASE /NXCOMPAT /guard:cf`, plain CTest executables (`fftest::Check`), zero warnings.

---

## 4. Capability Matrix & Product Vision Disposition

FastFiles's long-term vision remains a **unified, instantaneous, trustworthy next-generation native Windows file manager** combining Miller-column spatial navigation, instant zero-IPC indexed search, safe Explorer-grade file operations, visual storage analysis, and native Windows ergonomics.

| Capability Domain | Current Baseline (`c103dae`) | Approved Scope (Waves 1–3, Changes 1–6) | Deferred (Wave 4 / Future Approval) | Explicitly Out of Scope |
|---|---|---|---|---|
| **Privilege Broker & Installer** | Hardened core; P0 `ProgramData`/scratch TOCTOU & P1 rollback/freshness/DoS bugs | **C1:** Eliminate all LPE/TOCTOU/rollback/DoS/ReFS/matrix-in-Release defects | Elevated clean-host & live MFT/USN release validation (external gate) | Generic "open path/handle" broker primitive; `$DATA` content forwarding |
| **File Operations & Drag-Drop** | Async worker + Undo + ConflictDialog; P0 intra-app drag-move delete & P1 single-pane right-half drop failure | **C2:** Zero data-loss drag-move, single-pane Explorer drop-in, same-folder Copy, safe Move, Recycle-Bin safety, batched Keep-Both Undo, right-click & clipboard hygiene, multi-item Properties | **W4-C7:** `IContextMenu3` Shell menu, `IDropTargetHelper` drag ghost, opt-in reversible folder shell verb | Unreversible registry takeover / full Windows Shell replacement |
| **Engine, Index Store & Search** | SQLite + in-memory projection + trigram; P0 watcher UAF, startup race, OOB & `FlatChildrenMap` UB | **C3:** Fix watcher UAF, startup race, OOB, `FlatChildrenMap` UB/$O(M^2)$, OOM safety, cycle guards, UTC date filters, rule-excluded subtree prune | **W4-C8:** `OR` / `-negation` query operators, saved searches, Search multi-select | Full-text file content indexing |
| **Native UI, DPI, Preview & A11y** | Direct2D/DComp Column View + Home + Search + Storage + Preview; COM leaks, 60 FPS hover loop, DPI/UIA/glyph defects | **C4:** Fix D2D recovery/WARP, COM leaks, 60 FPS hover loop, cloud-placeholder hydration, per-monitor DPI, Forward glyph (`\uE72A`), Settings/Sidebar/Chrome/Palette UIA & High Contrast, `FF-P1-33` | **W4-C7:** Quick Look spacebar modal, `IShellItemImageFactory` thumbnails, out-of-process `IPreviewHandler`; **W4-C8:** per-column scroll, configurable sort, resizable columns, tab drag-reorder, nested Treemap, Batch Rename, Duplicate Finder; **OD-6:** List/Grid views | Cross-platform UI port; plugin ecosystem; cloud/AI file org |
| **Startup & Search Performance** | 100K `Store::Open` 554 ms (`integrity_check` 88.1%); 1M broad/ext search 15–17 s | **C5:** Profile-gated (`>= 20` warm reps) `quick_check`, cached `HostFoldSignature`, multi-term/filter/hybrid trigram acceleration, `NamePool` & snapshot export optimization | Further index compression or SIMD tuning if needed post-C5 | Speculative optimizations without before/after profiling |
| **Distribution, CRT, ASan & QA** | Dynamic `/MD` CRT, CUI `FastFilesEngine.exe`, generic icon, 4-target ASan, `FF-P1-34` | **C6:** Static `/MT` CRT (OD-2), `WIN32` engine, `FastFiles.ico`, manifests/Start Menu/Uninstall, expanded ASan (incl. SQLite/MFT/USN), truthful release gates, `FF-P1-34`, lifecycle/workstate cleanup | Production EV/OV signing, RFC3161 TSA, clean-host install/rollback matrix (external gate) | Weakening Release signing pins for convenience |

---

## 5. Fresh Phase A Baseline Evidence (`c103dae` on `i5-13500HX`)

All Phase A measurements were executed in an isolated temporary detached worktree on exact `c103dae0bce5d1658c46160247fabdd10b47c6fd` (subsequently removed cleanly; live `FastFilesIndexSvc` PID `32332` and root `build/debug/` verified untouched).

### 5.1 Environment & Toolchain
- **Host:** Windows 11 Pro Build `26300` (x64), **13th Gen Intel Core i5-13500HX** (14 cores / 20 logical CPUs), **31.7 GB RAM**, local NTFS `C:`/`D:`.
- **Compiler / Tools:** Visual Studio 18 Build Tools (MSVC `19.50.35725.0`), CMake, Ninja, CTest, PowerShell 7, `openspec 1.9.0`.

### 5.2 Isolated Build, CTest & Binary Inspection
- **`release-test` Build:** **511/511 targets PASS** (0 warnings).
- **`debug-diagnostic` Build:** **112/112 targets PASS** (0 warnings).
- **`release-test` CTest (`585.82 s`):** **144/147 PASS, 3 FAIL**:
  1. `#128 ffproject_status_ps_tests` — failed **only** because detached worktree HEAD has empty branch name (verified **76/76 PASS** on `main` in primary worktree).
  2. `#111 ffowned_message_drain_tests` — **LIVE RUNTIME FAILURE** (`FAIL: outer loop retains original quit and exit code`, `FAIL: fixture leaves message queue empty`) → tracked as **`FF-P1-33`** (Change 4 `1.6`).
  3. `#132 ffverify_process_reaper_ps_tests` — **LIVE RUNTIME FAILURE** (`FAIL: identity recorded from a normalized extended-length path verifies against the live process`) → tracked as **`FF-P1-34`** (Change 6 `3.4`).
- **`dumpbin` Runtime Verification:**
  - `dumpbin /DEPENDENTS`: all 4 `release-test` binaries (`FastFiles.exe`, `FastFilesEngine.exe`, `FastFilesIndexSvc.exe`, `FastFilesSetup.exe`) dynamically import `MSVCP140.dll`, `VCRUNTIME140.dll`, `VCRUNTIME140_1.dll` (zero third-party DLLs) → confirms **`FF-P1-29`** and validates OD-2 `/MT` feasibility.
  - `dumpbin /HEADERS`: `FastFilesEngine.exe` reports `3 subsystem (Windows CUI)` → confirms **`FF-P2-29`**.

### 5.3 Fresh Release Benchmarks (`release-test`, `i5-13500HX`)

#### A. `Store::Open` Cold-Process Phase Decomposition (`ffindexstore_bench_store_open`, 100K rows, `valid-reopen`, **n = 20 fresh processes**)
| Phase | p50 (ms) | p90 (ms) | Max (ms) | Share of Total |
|---|---:|---:|---:|---:|
| **`total`** | **554.05** | **577.76** | **584.71** | **100.0%** |
| `integrity_check` (`PRAGMA integrity_check`) | **488.11** | — | — | **88.1%** |
| `host_fold_signature` | **52.90** | — | — | **9.5%** |
| `consistency_check` | 5.37 | — | — | 1.0% |
| `connection_open` | 1.21 | — | — | 0.2% |

*Engineering takeaway:* `integrity_check` + `host_fold_signature` account for **97.6%** of `Store::Open` latency — directly motivating Change 5 `2.1` and `2.2`.

#### B. Indexed Engine Search Latency (`ffengine_bench_large_index_scalability`, 3 runs → **n = 30 strictly warm** samples per query class, plus `n = 3` cold)
| Dataset | Query Class | Warm p50 (ms) | Warm p95 (ms) | Warm p99 (ms) | Warm SD (ms) | Cold p50 (ms, n=3) |
|---|---|---:|---:|---:|---:|---:|
| **10K** (DB 1.8 MB, rebuild 25–34 ms, priv ~11.4 MiB) | `selective` | 1.74 | 2.53 | 2.75 | 0.47 | — |
| 10K | `no_match` | 1.45 | 2.45 | 3.29 | — | — |
| 10K | `exact_name` | 1.15 | 2.53 | 2.83 | — | — |
| 10K | `prefix` | 4.09 | 7.25 | 7.57 | — | — |
| 10K | `moderate` | 5.47 | 8.03 | 10.06 | — | — |
| 10K | `broad` | 12.58 | 17.51 | 18.78 | — | — |
| 10K | `extension` | 13.17 | 22.08 | 26.33 | — | — |
| **100K** (DB 20.0 MB, rebuild 296–375 ms, priv 68–75 MiB, proj 45.0 MiB) | `selective` | **2.35** | **3.07** | **3.79** | 0.64 | 6.19 |
| 100K | `no_match` | **2.09** | **2.98** | **3.25** | 0.57 | 3.36 |
| 100K | `exact_name` | **2.13** | **6.65** | **9.86** | — | — |
| 100K | `prefix` | 39.63 | 55.07 | 58.03 | — | — |
| 100K | `moderate` | 43.73 | 54.34 | 59.16 | — | 450.00 |
| 100K | `worst_substring` | 85.74 | 106.33 | 116.25 | — | — |
| 100K | `extension` | 85.61 | 113.15 | 116.94 | — | 1,947.66 |
| 100K | `broad` | 93.94 | 119.59 | 122.55 | — | 1,334.06 |
| 100K | `mixed_case` | 130.07 | 157.78 | 165.07 | — | — |
| **1M (partial single-run profile)** | `selective` / `no_match` | 7.97 / 2.24 | *(n=1 run)* | *(n=1 run)* | — | — |
| **1M (partial single-run profile)** | `moderate` / `prefix` | 5,483 / 6,178 | *(n=1 run)* | *(n=1 run)* | — | — |
| **1M (partial single-run profile)** | `broad` / `extension` | **15,015 / 17,039** | *(n=1 run)* | *(n=1 run)* | — | — |

*Engineering takeaway:* Selective trigram queries are already sub-10 ms even at 1M rows, while non-selective/filter/multi-term queries fall back to linear scans (85–130 ms at 100K; **15–17 seconds** at 1M) — directly motivating Change 5 `3.1`.

#### C. Projection Memory & Literal Matcher
- `ffindexstore_bench_projection_memory` (5M entries): RSS delta **1,174.2 MB** (**246.2 bytes/entry**).
- `ffsearch_bench_literal_matcher`: PASS (`mixed_case_miss` 1M names `current_api` median **26.39 ms** vs BMH 146.05 ms; `unicode` 42.81 ms; `unicode_mixed` 27.90 ms).

### 5.4 Per-Process Idle Resource Probe & Native E2E Blocker
- **Per-Process Settled Idle Measurement** (`10.02 s` window, 20 logical CPUs, isolated `debug-diagnostic` UI + Engine with private `LOCALAPPDATA`, cursor outside window; read-only live `FastFilesIndexSvc` PID `32332`):
  - `FastFiles.exe` (UI, `debug-diagnostic`): **0.008% CPU**, **103.86 MB Working Set**, **74.48 MB Private Bytes**.
  - `FastFilesEngine.exe` (Engine, `debug-diagnostic`): **0.008% CPU**, **16.65 MB Working Set**, **3.05 MB Private Bytes**.
  - `FastFilesIndexSvc.exe` (Service, read-only): **2.42 MB Working Set**, **2.04 MB Private Bytes**.
  - **Combined (`debug-diagnostic` UI + Engine + Service):** **122.93 MB Working Set**, **79.57 MB Private Bytes**, **0.016% CPU**. *(Release idle WS and cursor-hovered CPU under `FF-P1-26` remain to be measured in an interactive Release session after Gate A.)*
- **Native Black-Box E2E Blocker (`Run-FastFilesE2E.ps1 -Filter all`):** `0/3 PASS` (`common-lifecycle`, `cold-restore`, `process-lifecycle` all failed at `UIA_INPUT_FAILED:mouse-move-...`) because Win32 `SendInput` mouse injection is blocked in this non-interactive/UIPI-restricted desktop session. **Implication:** Native UI E2E tests cannot be qualified from a non-interactive harness session and require an interactive foreground Windows desktop session in Phase B/C.

### 5.5 Direct Visual Inspection & Refero UX Benchmarking
- **4 Committed 120-DPI Screenshots Inspected Directly:**
  - `focus-normal-a3e20ab.png`: confirmed Forward button rendering left-pointing Back arrow (`← ←`, `\uE72B` instead of `\uE72A`, `FF-P2-28`), generic Windows app icon (`FF-P2-30`), and dual sidebar highlight (`FF-P2-25`).
  - `Dark-Comfortable-1600-single.png`: confirmed ~33% oversized Command Palette font (`FF-P2-25`).
  - `after-dark.png`: confirmed `ConflictDialog` missing file modified timestamps (`FF-P2-09`).
  - `hierarchical-treemap.png`: confirmed flat depth-1 treemap layout (deferred nested upgrade to `W4-C8`).
- **Refero Live MCP References:** Inspected Linear (`84407ff1`), Excalidraw (`90a2b441`), OpenAI (`83f7187d`), and W&B (`efd8125a`) for precision command-palette hierarchy, density, and visual focus restraint. *Gap:* Refero indexes web/iOS screens only (no native Win32 desktop file managers), so Win32 chrome, DPI, and High-Contrast norms are anchored in Windows 11 Fluent + `UITheme.h`.

---

## 6. Evidence-Grounded Performance Budgets & Measurement Methodology

### 6.1 Measurement Methodology (Mandatory for Change 5 & Phase C)
- **Build Type:** `release-test` (and `release` when signed), MSVC x64, `/O2`.
- **Hardware & Cache State:** Document CPU model, core count, RAM, NVMe/NTFS volume, OS build, and explicitly tag every metric as **Cold Process** (fresh process, cleared app cache) or **Warm Process** (post-warmup steady state).
- **Statistical Rigor:** Minimum **`n >= 20` warm repetitions** per query class (and `n >= 20` fresh processes for `Store::Open`), reporting **`n`, `min`, `p50`, `p95`, `p99`, `max`, `stddev`**. Five warm runs alone are explicitly rejected.
- **Measurement Boundaries (Three Distinct Timers):**
  1. **Engine Query Execution Time:** `IndexPipeline` search entry → result vector ready (isolated from IPC/UI).
  2. **First-Visible Result Latency:** Keystroke/query submission in `SearchPanel` → first non-empty painted frame containing matching rows.
  3. **Full End-to-End User-Perceived Latency:** Keystroke/navigation input → final settled paint + status/aggregate completion.
- **Profile-Before-Optimize Gate (Change 5):** Task `1.2` must capture before-optimization profiles and record an explicit Go/No-Go justification for each proposed optimization (`2.1`, `2.2`, `3.1`, `3.2`). Optimizations whose measured gain does not justify complexity or regression risk are dropped rather than forced.

### 6.2 Provisional & Baseline-Anchored Budgets (Release, `i5-13500HX` Reference Class)
*(Budgets marked `PROVISIONAL` lack interactive Release UI end-to-end baseline measurements due to the non-interactive desktop session blocker and must be calibrated on the first interactive Release run.)*

| Workload / Metric | Boundary | Measured Baseline (`c103dae`) | Target Budget (Release) | Status |
|---|---|---:|---:|---|
| `Store::Open` (100K rows, `valid-reopen`, `n>=20`) | Cold process | 554.05 ms p50 (584.71 max) | **<= 60 ms p50 / <= 100 ms p95** | Anchored (C5 `2.1`–`2.2`) |
| Indexed Search — 100K `selective` / `exact_name` (`n>=20`) | Engine query (warm) | 2.35 / 2.13 ms p50 (3.79 / 9.86 p99) | **<= 5 ms p50 / <= 15 ms p99** | Anchored |
| Indexed Search — 100K `moderate` / `prefix` (`n>=20`) | Engine query (warm) | 43.73 / 39.63 ms p50 (59.16 / 58.03 p99) | **<= 15 ms p50 / <= 30 ms p99** | Anchored (C5 `3.1`) |
| Indexed Search — 100K `broad` / `extension` (`n>=20`) | Engine query (warm) | 93.94 / 85.61 ms p50 (122.55 / 116.94 p99) | **<= 35 ms p50 / <= 60 ms p99** | Anchored (C5 `3.1`) |
| Indexed Search — 1M `selective` (`n>=20`) | Engine query (warm) | 7.97 ms *(n=1)* | **<= 15 ms p50 / <= 35 ms p99** | Provisional (`n=1` baseline) |
| Indexed Search — 1M `moderate` / `extension` (`n>=20`) | Engine query (warm) | 5,483 / 17,039 ms *(n=1)* | **<= 150 ms p50 / <= 300 ms p99** *(for literal+filter/trigram-eligible)* | Provisional (C5 `1.2` + `3.1`) |
| Search First-Visible Result (100K) | UI first paint | *Not yet measured (interactive desktop needed)* | **<= 50 ms p95** | `PROVISIONAL` |
| Search End-to-End Settled Latency (100K) | UI settled paint | *Not yet measured (interactive desktop needed)* | **<= 100 ms p95** | `PROVISIONAL` |
| Projection Memory Footprint | Engine RSS delta | 246.2 B/entry (1,174.2 MB @ 5M) | **<= 220 B/entry** (no regression > 250 B/entry) | Anchored (C5 `3.2`) |
| Idle CPU (UI, cursor stationary inside window) | Per-process | *Hover loop active (`FF-P1-26`); 0.008% outside* | **<= 0.1% CPU (0 repaints/s)** | Anchored (C4 `1.3`) |
| Idle Memory — `FastFiles.exe` (Release, cold Home) | Per-process WS / Priv | 103.86 / 74.48 MB *(debug-diagnostic)* | **<= 95 MB WS / <= 70 MB Priv** | `PROVISIONAL` (Release check) |
| Idle Memory — `FastFilesEngine.exe` (0–10K entries) | Per-process WS / Priv | 16.65 / 3.05 MB *(debug-diagnostic)* | **<= 25 MB WS / <= 15 MB Priv** | Anchored |
| Idle Memory — `FastFilesIndexSvc.exe` | Per-process WS / Priv | 2.42 / 2.04 MB *(live)* | **<= 10 MB WS / <= 8 MB Priv** | Anchored |
| Combined 3-Process Idle Memory (cold Home) | Sum WS / Priv | 122.93 / 79.57 MB *(debug-diagnostic)* | **<= 130 MB WS / <= 93 MB Priv** | `PROVISIONAL` (Release check) |

---

## 7. Master Plan: Waves, Dependencies, Parallel-Safe Ownership & 79-Finding Traceability

```mermaid
flowchart TD
  W1A["Wave 1A — Change 1\nharden-privilege-and-installer-lifecycle\n(2 P0, 7 P1, 4 P2, 1 P3)"]
  W1B["Wave 1B — Change 2\nrepair-fileops-safety-and-explorer-dragdrop\n(1 P0, 8 P1, 6 P2, 1 P3)"]
  W1C["Wave 1C — Change 3\nharden-engine-memory-concurrency-and-search-correctness\n(4 P0, 7 P1, 10 P2, 1 P3)"]
  W2["Wave 2 — Change 4\nstabilize-native-ui-resources-dpi-and-accessibility\n(8 P1, 8 P2)"]
  W3A["Wave 3A — Change 5\naccelerate-startup-and-indexed-search-workloads\n(Profile-Gated Perf)"]
  W3B["Wave 3B — Change 6\nconverge-distribution-crt-asan-and-release-qualification\n(4 P1, 3 P2, 4 P3)"]
  W4["Deferred Wave 4 — Changes 7 & 8\n(Separate Future Approval)"]

  W1B --> W2
  W1C --> W2
  W1C --> W3A
  W1A --> W3B
  W2 --> W3B
  W3A -.-> W4
  W3B -.-> W4
```

### 7.1 Complete 79-Finding ↔ OpenSpec Change ↔ ExecPlan Traceability Matrix

| Wave / Slice | OpenSpec Change ID | Findings Covered (79/79 Accounted) | Key Verification Method |
|---|---|---|---|
| **Wave 1A** (Parallel-Safe) | `harden-privilege-and-installer-lifecycle` (**C1**) | `FF-P0-01`, `FF-P0-02`, `FF-P1-01`, `FF-P1-02`, `FF-P1-03`, `FF-P1-04` *(svc/setup)*, `FF-P1-05`, `FF-P1-06`, `FF-P1-07`, `FF-P2-01`, `FF-P2-02`, `FF-P2-03`, `FF-P2-04`, `FF-P3-01` | Restricted-token junction/ACL tests, rollback layout & freshness tests, pipe flood/timeout/revalidation tests, MFT/USN/manifest/settings ASan fuzzers |
| **Wave 1B** (Parallel-Safe) | `repair-fileops-safety-and-explorer-dragdrop` (**C2**) | `FF-P0-03`, `FF-P1-08`, `FF-P1-09`, `FF-P1-10`, `FF-P1-11`, `FF-P1-12`, `FF-P1-13`, `FF-P1-14`, `FF-P1-32` *(multi-item Properties)*, `FF-P2-05`, `FF-P2-06`, `FF-P2-07`, `FF-P2-08`, `FF-P2-09`, `FF-P2-10`, `FF-P3-02` | Intra-app drag-move zero-Delete tests, `test_drop_destination`, live single-pane `drag-in-from-explorer`, same-folder Copy/Move tests, batched Undo & `apply-all` E2E |
| **Wave 1C** (Parallel-Safe) | `harden-engine-memory-concurrency-and-search-correctness` (**C3**) | `FF-P0-04`, `FF-P0-05`, `FF-P0-06`, `FF-P0-07`, `FF-P1-04` *(engine)*, `FF-P1-15`, `FF-P1-16`, `FF-P1-17`, `FF-P1-18`, `FF-P1-19`, `FF-P1-20`, `FF-P1-21`, `FF-P2-11`, `FF-P2-12`, `FF-P2-13`, `FF-P2-14`, `FF-P2-15`, `FF-P2-16`, `FF-P2-17`, `FF-P2-18`, `FF-P2-19`, `FF-P2-20`, `FF-P3-03` | `DirectoryWatcher` ASan stress, `UiServer` connect-storm, scoped-search eviction race, `FlatChildrenMap` ASan/IDL=2, failing-allocator OOM tests, cycle/UTC-date/subtree-prune tests |
| **Wave 2** (After C2 + C3) | `stabilize-native-ui-resources-dpi-and-accessibility` (**C4**) | `FF-P1-04` *(UI)*, `FF-P1-22`, `FF-P1-23`, `FF-P1-24`, `FF-P1-25`, `FF-P1-26`, `FF-P1-27`, `FF-P1-28`, `FF-P1-33`, `FF-P2-21`, `FF-P2-22`, `FF-P2-23`, `FF-P2-24`, `FF-P2-25`, `FF-P2-26`, `FF-P2-27`, `FF-P2-28` | Device-dirty/WARP tests, 1,000-repaint COM refcount check, stationary-cursor idle-CPU probe, cloud-placeholder preview test, multi-DPI & UIA/High-Contrast tests, `ffowned_message_drain_tests` 20/20 |
| **Wave 3A** (After C3) | `accelerate-startup-and-indexed-search-workloads` (**C5**) | Performance optimization slice anchored in §5.3 baseline (`Store::Open`, multi-term/filter/hybrid trigram, `NamePool`, bounded snapshot export) | `>= 20`-rep before/after `release-test` benchmarks (`p50`/`p95`/`p99`) + differential canonical-parity tests |
| **Wave 3B** (After C1 + C4) | `converge-distribution-crt-asan-and-release-qualification` (**C6**) | `FF-P1-04` *(`/DEPENDENTLOADFLAG`)*, `FF-P1-29`, `FF-P1-30`, `FF-P1-31`, `FF-P1-34`, `FF-P2-29`, `FF-P2-30`, `FF-P2-31`, `FF-P3-04`, `FF-P3-05`, `FF-P3-06`, `FF-P3-07` | `dumpbin /DEPENDENTS` & `/HEADERS`, `mt.exe` manifest check, expanded `asan` suite (incl. `sqlite3.c`), `Test-ReleaseTooling.ps1`, `ffverify_process_reaper_ps_tests` 30/30, lifecycle reconciliation |

*Note:* `FF-P1-04` (DLL search-order hardening) spans 4 disjoint entrypoints/build files and is cleanly partitioned across C1 (`FastFilesIndexSvc`/`FastFilesSetup`), C3 (`FastFilesEngine`), C4 (`FastFiles` + `UiComponents.h`), and C6 (`/DEPENDENTLOADFLAG:0x800` in `CMakeLists.txt`) with zero file overlap.

### 7.2 Verified Parallel-Safe File Ownership Matrix
- **Wave 1A (C1):** `src/protocol/{include,src}/{Records,Diagnostics,SnapshotFormat}` plus `ParseIndexedSearchResponse{,V2}` in `UiProtocol.{h,cpp}` *(coordinated rebase seam with Wave 1C)*, `src/ipc/`, `src/indexsvc/`, `src/setup/`, `src/installer/`.
- **Wave 1B (C2):** `src/ui/src/{FileOperations,FileOperationPolicy,NewFileWriter,ConflictDialog,OleDragDrop,QuickActions,SelectionModel,CommandSystem}.*`, FileOps/DragDrop/Clipboard/Right-Click/Undo/Rename/Properties handlers in `WindowShell.cpp`, `ColumnView::OnRightMouseDown`.
- **Wave 1C (C3):** `src/engine/`, `src/indexstore/`, `src/search/`, `src/ui/include/ffui/SnapshotAggregate.h`, `src/ui/src/EngineClient.*`, `FolderAggregateResultV2` overflow flag in `src/protocol/{include/ffprotocol,src}/UiProtocol.{h,cpp}` *(coordinated rebase seam with Wave 1A)*.
- **Wave 2 (C4, sequential after C2 & C3):** `src/ui/src/{Main,Renderer,UITheme,UiComponents,IconCache,ColumnView,NavigationChrome,NavigationSidebar,SearchPanel,StorageAnalysis,TreemapView,Preview,CommandPalette,SettingsDialog,EngineClient,OwnedMessageDrain,WindowShell}.*`.
- **Wave 3A (C5, after C3):** `src/indexstore/{Store,NamePool,Projection}.*`, `src/engine/src/IndexPipeline.cpp`, `src/search/`, `tests/*/bench_*.cpp`, `docs/benchmarks/`.
- **Wave 3B (C6, after C1 & C4):** `CMakeLists.txt`, `CMakePresets.json`, `cmake/`, `third_party/sqlite/CMakeLists.txt`, `src/engine/CMakeLists.txt`, `src/ui/src/{FastFiles.rc,FastFiles.manifest,FastFiles.ico,EngineClient.cpp,WindowShell.cpp}`, `src/installer/src/InstallSteps.cpp` *(Start Menu / Uninstall)*, `.github/workflows/ci.yml`, `verify/`, `tools/`, `openspec/lifecycle.json`, `docs/agent/WORKSTATE.md`.

**Conflict Prevention Rule:** Even within parallel-safe Wave 1, each change lands on its own dedicated branch and PR with `@codex review` and green 6/6 CI. Wave 1B has zero file overlap with Waves 1A/1C; Waves 1A and 1C share only the documented `UiProtocol.{h,cpp}` (+ `tests/protocol/`) rebase seam; `WindowShell.cpp` is owned sequentially (Wave 1B → Wave 2 → Wave 3B); and `EngineClient.*` is owned sequentially (Wave 1C → Wave 2 → Wave 3B).

---

## 8. Reconciliation of Existing Active OpenSpec Changes

`openspec/lifecycle.json` currently tracks 2 prior `active` changes alongside the 6 newly proposed changes (8 total `active` entries, 108 existing + 6 new = **114** strict-validated specs/changes):

1. **`original-vision-journey-recovery`** (active, 4 remaining unchecked tasks in `tasks.md`: `4.11` real multi-item Recycle Bin Undo E2E + `apply-all` conflict E2E, plus `4.1`, `4.2`, `4.3` native acceptance/closure tasks):
   - **Reconciliation:** Task `4.11` is folded into **Change 2 (`tasks.md` `3.4`)** as an explicit deliverable (`FF-P2-10`), and **Change 6 (`4.3`)** accounts for and reconciles all 4 remaining unchecked tasks (`4.11`, `4.1`, `4.2`, `4.3`) via completion evidence from Waves 1B/2/3B before closing `original-vision-journey-recovery` in `openspec/lifecycle.json`. No duplicate or conflicting spec created.
2. **`legacy-protocol-correctness-and-raw-volume-cancellation-closure`** (active, 1 remaining task: `5.4` — finite kernel completion proof for synchronous raw-volume `DeviceIoControl`):
   - **Reconciliation (Owner Decision #5):** Retains `external-evidence-only` disposition until an elevated live-volume test host is available. **Change 1 (`4.2`)** applies safe in-loop cancellation/handle mitigations without concealing the unresolved kernel-blocking limit, and **Change 6 (`4.1`, `4.3`)** synchronizes `verify/certification/external-frontier.json` and `openspec/lifecycle.json` so the external blocker remains explicitly visible.

---

## 9. Refined 4-Tier Product Maturity & 10-Domain Release Qualification Model

Per Gate A Amendment §7, FastFiles explicitly separates **local/unprivileged qualification** from **privileged, comprehensive product, and release qualification**. A successful local campaign or merged PR is **never** presented as Level 3 or Level 4 completion while external gates remain unverified.

| Maturity Tier | Scope & Required Evidence | Target After Waves 1–3 | Current / Residual Status |
|---|---|---|---|
| **Tier 1: Local / Unprivileged Functional Qualification** | Full isolated `debug`/`release-test`/`analyze`/expanded-`asan` builds & CTests; degraded + seeded indexed search; native interactive 120-DPI E2E, `apply-all`, single-pane `drag-in-from-explorer`, idle-CPU/COM-ref check, direct visual inspection, `>= 20`-rep `p50`/`p95`/`p99` Release benchmarks | **ACHIEVABLE** (requires interactive foreground desktop session for E2E/visual) | **HEADLESS COMPLETE AT `10cf6c24`** (`153/153` Debug & `release-test`, `14/14` ASan, `531/531` `/analyze`, `/MT` PE proof, `>= 20`-rep C5 benchmarks); **interactive `SendInput` E2E & visual captures deferred** (non-interactive desktop session) |
| **Tier 2: Privileged Functionality Qualification** | Signed `LocalSystem` `FastFilesIndexSvc` runtime, live NTFS MFT + USN journal parity against filesystem ground truth, elevated service install/upgrade/rollback/uninstall, synchronous raw-volume `DeviceIoControl` cancellation evidence (`5.4`) | **`BLOCKED_EXTERNAL`** | **`BLOCKED_EXTERNAL`** — requires elevated test host + authorized signing |
| **Tier 3: Comprehensive Product Qualification (Full Level 3)** | **Both Tier 1 AND Tier 2** + physical 100%/150%/200% multi-monitor DPI, live Windows High Contrast, live reduced-motion, and real cloud-placeholder (OneDrive) non-hydration verification | **`PARTIAL / BLOCKED_EXTERNAL`** | **`PARTIAL / BLOCKED_EXTERNAL`** — blocked on Tier 2 + interactive/physical display & accessibility matrix |
| **Tier 4: Release Qualification (Level 4 — Ultimate Target)** | **Full Level 3** + production EV/OV Authenticode signing + RFC3161 TSA + pinned leaf thumbprints + clean-host Windows 11 install/upgrade/rollback/uninstall matrix + zero open P0/P1 + `@codex review` + 6/6 required CI | **`BLOCKED_EXTERNAL`** | **`BLOCKED_EXTERNAL`** — ultimate release objective; preserved fail-closed |

### 10-Domain Release Qualification Matrix
1. **Security & Privilege Boundary** (C1 + Tier 2 signed service)
2. **File Operations & Data Safety** (C2 + interactive E2E)
3. **Engine, Index Store & Search Correctness** (C3 + Tier 2 live MFT/USN)
4. **Native UI, Resource Integrity & DPI** (C4 + Tier 3 multi-monitor)
5. **Accessibility & Keyboard/High-Contrast** (C4 + Tier 3 live High Contrast)
6. **Startup & Search Performance** (C5 `>= 20`-rep `p50`/`p95`/`p99`)
7. **Packaging, CRT & Manifests** (C6 `/MT` + `dumpbin` + `mt.exe` + Tier 4 clean host)
8. **Static Analysis, ASan & Fuzzing** (C1/C6 `/analyze` + expanded `asan` incl. `sqlite3.c`)
9. **Release Tooling & Lifecycle Governance** (C6 fail-closed `privileged-release.ps1` + `lifecycle.json`)
10. **Production Signing & Clean-Host Deployment** (Tier 4 `BLOCKED_EXTERNAL`)

### External Blockers Inventory (Truthful, Never Fabricated)
1. **Interactive Foreground Windows Desktop Session:** Needed for `SendInput`-based native E2E (`Run-FastFilesE2E.ps1`, `Test-FileConflictActions.ps1`, live `drag-in-from-explorer`, cursor-hovered Release idle-CPU probe).
2. **Production EV/OV Code Signing Certificate, RFC3161 TSA & Authorized Thumbprint Pins:** Required for signed `Release` builds and mutual-auth service startup.
3. **Elevated Clean-Host Windows 11 Test Environment:** Required for real `FastFilesIndexSvc` live NTFS MFT/USN parity, elevated install/upgrade/rollback/uninstall, and `legacy-protocol-correctness-and-raw-volume-cancellation-closure` task `5.4`.
4. **Physical Multi-Monitor / Multi-DPI (100%/150%/200%), Live High-Contrast, Reduced-Motion & OneDrive Cloud-Placeholder Test Matrix:** Required for Tier 3 comprehensive visual/accessibility sign-off.

---

## 10. Risks & Mitigations

| Risk | Likelihood | Impact | Mitigation |
|---|---|---|---|
| Static `/MT` CRT uncovers subtle COM/Shell/WinRT compatibility issue in Change 6 | Low | Medium | Early `release-test` CTest + native E2E + Shell/COM smoke in Change 6 `1.2`; documented fallback to `/MD` + VC++ Redistributable (OD-2). |
| `WindowShell.cpp` merge contention between Wave 1B and Wave 2 | Medium | Medium | Strict sequential dependency (`Wave 2` starts only after `Wave 1B` merges). |
| Non-interactive desktop session continues blocking `SendInput` E2E | High (in headless session) | High | Explicitly require interactive foreground desktop session for Phase B/C E2E; never fake or weaken UIA assertions. |
| `PRAGMA quick_check` vs `integrity_check` misses rare index corruption | Low | Medium | Retain full `PRAGMA integrity_check` for explicit diagnostics/repair and corrupt-vs-inconclusive tests (Change 5 `2.1`). |
| Multi-term/filter trigram expansion introduces canonical-parity mismatch | Medium | High | Differential canonical-parity test suite comparing accelerated vs brute-force canonical evaluation across all query classes (Change 5 `3.1`). |

---

## 11. Phase B Execution & Final Integrated Qualification Outcome (`10cf6c24`)

All six approved OpenSpec changes (Waves 1–3, Changes C1–C6) plus both post-merge Codex remediation PRs landed cleanly on `main` through ordinary non-force merges, culminating in immutable integrated implementation baseline **`10cf6c2440eafdb216d80f2d94ad9d8cbea68035`** (`10cf6c24`). Live `FastFilesIndexSvc`, root `build/debug/`, `%LOCALAPPDATA%\FastFiles`, and Windows certificate stores remained untouched throughout.

### 11.1 Merged Pull Request Ledger (PRs #39–#47)

| PR | Merge SHA | Scope / OpenSpec Change | Hosted CI & Review | Lifecycle State (`openspec/lifecycle.json`) |
|---|---|---|---|---|
| **#39** | `34a67c8` | Master Plan v2.0 Gate A planning + detached-HEAD `ProjectStatus.psm1` fix | 6/6 CI PASS | N/A (planning + status harness) |
| **#40** | `a507757` | **C1** `harden-privilege-and-installer-lifecycle` | 12/12 CI PASS | **`completed`** (18/18 tasks) |
| **#41** | `0e8d2ca` | **C2** `repair-fileops-safety-and-explorer-dragdrop` | 12/12 CI PASS | **`active`** (13/15; interactive `SendInput` E2E `3.4`/`5.1` deferred) |
| **#42** | `957ccd0` | **C3** `harden-engine-memory-concurrency-and-search-correctness` | 12/12 CI PASS | **`completed`** (15/15 tasks) |
| **#43** | `7d1ddf4` | **C4** `stabilize-native-ui-resources-dpi-and-accessibility` | 12/12 CI PASS | **`active`** (15/16; interactive desktop/multi-monitor `5.1` deferred) |
| **#44** | `fd2bd4a` | **C5** `accelerate-startup-and-indexed-search-workloads` | 12/12 CI PASS, Codex `+1` | **`active`** (6/7; interactive UI / elevated service `4.1` deferred) |
| **#46** | `50069f0` | PR #42 Codex P1 remediation (`#discussion_r4839918654`: reconciliation OOM cold-fallback coverage) | 12/12 CI PASS, Codex `+1`, thread resolved | Covered under C3 (`completed`) |
| **#47** | `6b5b7b7` | PR #43 Codex P1/P2 remediation (`#discussion_r4840463639` sidebar UIA fragment root, `#discussion_r4840463653` Settings DPI relayout, `#discussion_r4840463664` WindowShell versioned async file-attribute cache) | 12/12 CI PASS, all 3 threads resolved | Covered under C4 (`active`) |
| **#45** | `10cf6c2` | **C6** `converge-distribution-crt-asan-and-release-qualification` (incl. `7dabe72e` clean Codex review + `b941d1c` `Invoke-CleanHostCertification.ps1` `executionProof` fix, thread `4841451168` resolved) | 12/12 CI PASS, thread resolved | **`active`** (11/13; external/interactive `4.3`/`5.1` deferred) |

*Prior active changes reconciled:* `legacy-protocol-correctness-and-raw-volume-cancellation-closure` transitioned to **`external-evidence-only`** (37/38 tasks; `5.4` retained per OD-5); `original-vision-journey-recovery` remains **`active`** (24/28 tasks; `4.1`/`4.2`/`4.3`/`4.11` deferred to interactive foreground desktop E2E).

### 11.2 Change 5 Benchmark Highlights & Change 6 Static `/MT` Proof
- **Change 5 (`docs/benchmarks/accelerate-startup-and-indexed-search.md`, `release-test`, `i5-13500HX`, `n = 20` warm / `n = 40` open):**
  - `Store::Open` (100K): `515.99 → 398.59 ms` p50 (**-22.8%**), cold `host_fold_signature` `62.90/66.98 → 0.00 ms` (**-100%**), 1M `after_database_open` `12,909.5 → 3,334.2 ms` (**3.87x faster**).
  - 1M indexed search: `multi_term_sel` hot `232.78 → 1.59 ms` (**146.4x faster**), cold `912.44 → 5.71 ms` (**159.8x faster**); cold `broad` **7.55x**, `extension` **7.90x**, `short_prefix` **9.44x**, `high_limit_broad` **8.24x**, `multi_term` **6.23x**, `literal_size` **4.66x**, `unicode` **3.77x** faster — with bit-for-bit differential canonical parity verified.
  - 1M projection memory & teardown: `private_bytes` `469.9 → 311.2 MiB` (**-33.8%**), live C++ heap allocations `2,003,058 → 3,057` (**655x fewer**), `RebuildAll` `8,544.7 → 3,650.3 ms` (**2.34x faster**), `Close()` `887.0 → 18.9 ms` (**46.9x faster**), bounded 4,096-dir export `967.4 → 302.7 ms` (**3.20x faster**, identical FNV-1a64 payload digest).
- **Change 6 OD-2 Static MSVC CRT (`/MT`) PE Proof (verified on `10cf6c24` via `dumpbin /DEPENDENTS`):**
  - `FastFiles.exe` (16 OS DLLs), `FastFilesEngine.exe` (8 OS DLLs), `FastFilesIndexSvc.exe` (9 OS DLLs), and `FastFilesSetup.exe` (13 OS DLLs) import **zero dynamic MSVC CRT DLLs** (`VCRUNTIME140*`, `MSVCP140*`, `CONCRT140*`, `UCRTBASE*`).

### 11.3 Full Integrated Verification Results on Exact `10cf6c24` (Isolated Out-of-Tree Worktree)

| Verification Gate | Result | Exact Metrics |
|---|---|---|
| **Debug** (`cmake --preset debug` + build + `ctest --preset debug`) | **PASS** | `531/531` targets (0 warnings); **`153/153` CTests PASS** (`710.25 s` real) |
| **`release-test`** (`cmake --preset release-test` + build + `ctest --preset release-test`) | **PASS** | `531/531` targets (0 warnings, `313.01 s`); **`153/153` CTests PASS** (`754.14 s` real) |
| **PE / Static CRT (`/MT`)** (`dumpbin /DEPENDENTS` on all 4 `release-test` EXEs) | **PASS** | **0 dynamic MSVC CRT DLLs** across all 4 executables |
| **Expanded ASan** (`cmake --preset asan` + 14 CI targets incl. `sqlite3.c`) | **PASS** | `79/79` targets (`29.53 s`); **`14/14` CTests PASS** (`189.29 s`, 0 ASan errors) |
| **MSVC `/analyze`** (`cmake --preset analyze` + full build) | **PASS** | **`531/531` targets PASS** (`437.35 s`, 0 warnings, 0 errors) |
| **OpenSpec Strict & Lifecycle** (`openspec validate` + `verify.ps1 status`) | **PASS** | 6/6 approved changes valid; **`114/114` `--all --strict` PASS**; `OpenSpec lifecycle model: PASS` |
| **Doc-Drift & Hygiene** (`ffdoc_drift_tests` + `git diff --check`) | **PASS** | Post-edit `ffdoc_drift_tests` PASS, `verify.ps1 status` PASS, `git diff --check` 0 issues |

### 11.4 Explicit 6-Tier Final Qualification Verdict (Baseline `10cf6c24`)

| Qualification Tier | Verdict | Honest Basis & Residual Boundary |
|---|---|---|
| **1. Implementation complete** | **YES (Waves 1–3, C1–C6 + Codex #46–#47)** | All 79 Phase A findings + 5 PR Codex findings + `executionProof` defect addressed in merged PRs #39–#47 (Wave 4 deferred per OD-1; OD-5 `5.4` retained as external-evidence-only). |
| **2. Remotely integrated** | **YES** | PRs #39–#47 merged cleanly to `main` (`10cf6c24`) with green hosted CI (`6/6` on #39; `12/12` on #40–#47) and resolved Codex review threads. |
| **3. Locally qualified** | **PARTIAL (Headless COMPLETE; Interactive Desktop Deferred)** | Complete headless qualification on `10cf6c24` (`153/153` Debug & `release-test`, `14/14` ASan, `531/531` `/analyze`, `/MT` PE proof, `114/114` OpenSpec, `>= 20`-rep C5 benchmarks). Interactive foreground desktop `SendInput` E2E (`Run-FastFilesE2E.ps1`, `Test-FileConflictActions.ps1 -Filter apply-all`, live `drag-in-from-explorer`, cursor-hovered Release idle-CPU & 120-DPI screenshot captures) remains deferred to an interactive desktop session. |
| **4. Privileged functionality qualified** | **NO (`BLOCKED_EXTERNAL`)** | Requires elevated Windows test host + authorized signing for live `LocalSystem` `FastFilesIndexSvc`, NTFS MFT/USN ground-truth parity, elevated install/upgrade/rollback/uninstall, and OD-5 task `5.4`. |
| **5. Comprehensively product qualified (Level 3)** | **NO (`PARTIAL / BLOCKED_EXTERNAL`)** | Requires both full Tier 3 (interactive desktop + physical 100%/150%/200% multi-monitor DPI, live High Contrast, reduced-motion, real OneDrive cloud placeholder) and Tier 4 privileged qualification. |
| **6. Release qualified (Level 4)** | **NO (`BLOCKED_EXTERNAL`)** | Requires full Level 3 + production EV/OV Authenticode signing, RFC3161 TSA, authorized leaf thumbprint pins, and clean-host Windows 11 install/upgrade/rollback/uninstall matrix (preserved fail-closed). |

### 11.5 Deferred Wave 4 & External Boundaries
- **Wave 4 (Changes 7–8, deferred per OD-1):** Quick Look spacebar modal, `IShellItemImageFactory` thumbnails, out-of-process `IPreviewHandler`, `IContextMenu3`, `IDropTargetHelper`, opt-in folder shell verb (`W4-C7`); per-column scroll, configurable sort, resizable columns, tab drag-reorder, `OR`/`-negation`/saved searches/Search multi-select, nested Treemap, Batch Rename, Duplicate Finder (`W4-C8`); List/Grid views (OD-6).
- **External Gates:** Interactive foreground Windows desktop session; production EV/OV signing + RFC3161 TSA + pins; elevated clean-host Windows 11 environment for live MFT/USN & install matrix; physical multi-monitor/multi-DPI/High-Contrast/OneDrive test matrix.
