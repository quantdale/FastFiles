# Code Index

A file-and-type-level map of the FastFiles source tree, derived from the
actual headers, CMakeLists, and entry points. For architecture rationale and
developer commands see `AGENTS.md`; for prose overview see `README.md`. This
file documents *what is where and how it wires together*.

Naming rule: each `src/<name>/` is one CMake target (or a small group). Public
headers live in `src/<name>/include/ff<name>/`; implementations in
`src/<name>/src/`. UI/engine headers that are internal to their own executable
live directly in `src/<name>/src/` (no `include/` dir) — those are not public.

## Targets and dependencies

Static libraries (no `main`):

| Target | Dir | Links (PUBLIC) |
| --- | --- | --- |
| `ffprotocol` | `src/protocol` | — (depends on nothing) |
| `ffipc` | `src/ipc` | `ffprotocol` |
| `ffsetup` | `src/setup` | advapi32 netapi32 ole32 oleaut32 wintrust crypt32 taskschd comsuppw |
| `ffindexstore` | `src/indexstore` | `sqlite3` (vendored) |
| `ffsearch` | `src/search` | `ffprotocol` |
| `ffmftparser` | `src/indexsvc` (lib only) | — |
| `ffindexsvcprobes` | `src/indexsvc` (lib only) | `ffprotocol` `ffsetup` |

Executables (have a `main`):

| Target | Dir | Type | Links (PRIVATE) | Entry |
| --- | --- | --- | --- | --- |
| `FastFilesIndexSvc` | `src/indexsvc` | console/service | `ffprotocol ffipc ffsetup ffmftparser ffindexsvcprobes` | `src/Main.cpp` |
| `FastFilesEngine` | `src/engine` | console | `ffprotocol ffipc ffsetup ffindexstore Rpcrt4 Shell32 Ole32` | `src/Main.cpp` |
| `FastFiles` | `src/ui` | `WIN32` GUI | `ffprotocol ffipc ffsetup ffsearch` + d3d11 dxgi d2d1 dwrite dcomp windowscodecs shell32 ole32 comctl32 | `src/Main.cpp` |
| `FastFilesSetup` | `src/installer` | console | `ffsetup wer` | `src/Main.cpp` |
| `fftest` | `src/fftest` | console (probe) | `ffprotocol ffipc ffsetup ffindexsvcprobes` | `src/Main.cpp` |

Dependency layering (arrows = "depends on"):
```
ffprotocol ◀── ffipc ◀── FastFilesIndexSvc
              ◀── ffsetup ◀── ffindexsvcprobes ◀── FastFilesIndexSvc
                            ◀── FastFilesSetup, fftest, FastFilesEngine, FastFiles

ffindexstore (sqlite3) ◀── FastFilesEngine
ffsearch (ffprotocol) ◀── FastFiles
ffmftparser ◀── FastFilesIndexSvc
```

`ffprotocol` is the leaf everything depends on; `ffindexstore` is intentionally
*not* depended on by the UI (the UI reads the index only via the shared-memory
snapshot — see Data flow).

## `ffprotocol` — wire protocol (elevation seam + UI control seam + snapshot)

Public headers in `src/protocol/include/ffprotocol/`. Namespace `ffprotocol`.

- `Frame.h` — `FrameHeader` (8 bytes: totalLength/structVersion/messageType),
  `kMaxFrameSize` (1 MiB), `IsFrameLengthValid()`. The one protocol-wide size
  bound, checked before any allocation in `u64`/`size_t` arithmetic.
- `Commands.h` — the closed engine↔service `MessageType` enum (Handshake …
  Heartbeat plus the index-storage-and-scanning additions: ScanRecordBatch,
  ScanComplete, UsnJournalOpened, JournalRecordBatch, JournalResumeInvalid);
  opaque connection-scoped `VolumeId`/`JournalId`; packed request/payload
  structs. **No message accepts an arbitrary client path/handle.**
- `Records.h` — `MftRecordFixedV1`/`UsnDeltaFixedV1` (only
  $STANDARD_INFORMATION + $FILE_NAME — never $DATA), `ParseMftBatch`/
  `ParseUsnDeltaBatch`/`Serialize*` with reject-the-whole-batch semantics,
  `IsFileNameLengthValid`, `IsBatchCountPlausible`, `kMaxBatchRecordCount`.
- `Dispatch.h` — `kCurrentStructVersion`, `ValidateFrame()` (bounds-checked
  message-type lookup; no raw jump table).
- `UiProtocol.h` — the closed engine↔UI `UiMessageType` enum (Subscribe,
  RequestDirectory, NewGeneration, EngineStatus, ReloadIndexingConfig,
  Request/Unavailable/Forget/ForgetResult volumes, Request/FolderAggregate),
  `ValidateUiFrame()`, path-length and status validators.
- `SnapshotFormat.h` — layout of the immutable, generation-named memory-
  mapped snapshot: `SnapshotSharedHeader` (formatVersion/reserved/generation/
  payloadSizeBytes) followed by one serialized payload bounded by
  `kSnapshotMaximumPayloadBytes` (256 MiB, fail-closed); `SnapshotDirectory`/
  `SnapshotDirectoryEntry` (v3 adds per-entry allocated size + known flag);
  `SerializeSnapshot`/`ParseSnapshot`. Same-tree private format, not a
  versioned wire protocol. The obsolete fixed two-slot design is historical.
- `Version.h` — `ProtocolVersion` (major/minor) + negotiation.
- `IndexHealth.h`, `Settings.h`, `Diagnostics.h` — index-health reporting,
  settings (settings.json schema, `VolumeSetting`), and diagnostics payloads.

## `ffipc` — named-pipe framing/listener

Public headers in `src/ipc/include/ffipc/`. Namespace `ffipc`.

- `PipeFraming.h` — `ReceivedFrame{header, payload}`, `ReadFrame()` /
  `WriteFrame()` over synchronous pipe handles. Rejects oversized/wrong-version
  headers *before allocating a payload buffer*.
- `PipeListener.h` — `PipeListener`: one pipe's accept loop, a fresh instance
  per connection (`FILE_FLAG_FIRST_PIPE_INSTANCE` on the first only, so a
  squatted name fails loudly), caller-supplied `SECURITY_ATTRIBUTES` (each
  caller owns its own ACL — service uses the client group, engine uses the
  current user). Reused by both the service and the engine.

## `ffindexstore` — durable SQLite store + in-memory projection

Public headers in `src/indexstore/include/ffindexstore/`. Namespace
`ffindexstore`. Links `sqlite3`.

- `Identity.h` — `FileId` (128-bit: low/high, NTFS uses high==0), `VolumeKey`
  (GUID + serial, the *durable* cross-restart identity, distinct from the
  wire's ephemeral `ffprotocol::VolumeId`), `VolumeRowId` (dense SQLite row id),
  `EntryKey` (volume + FRN — the only entry identity, never a path).
- `EntryRecord.h` — `EntryRecord` (one entry's persisted fields), `EntryChange`
  (Upsert/Remove batch unit).
- `Store.h` — `class Store`: single-file SQLite DB in WAL mode. `Open`
  (integrity-checks first, sets `outIntegrityFailed` so the caller can fall
  back to a fresh scan), `ApplyBatch` (one explicit transaction, atomic),
  `ForEachEntry` (streaming) and `ForEachEntryUntil` (cancellable streaming),
  `FindEntry` (durable point lookup by volume+FRN), volume-metadata CRUD
  (`GetOrCreateVolume`, `SetJournalPosition`, `SetScanCursor`,
  `ForgetVolume` …), `Checkpoint*` (passive + size-triggered forced),
  `GetFolderAggregate` (recursive CTE subtree size/count). `StoreReadSession`
  is a move-only, query-only independent SQLite/WAL snapshot for cold search,
  path reconstruction, and aggregates; it never migrates, writes,
  checkpoints, or vacuums. **The writer `Store` is not internally
  synchronized beyond SQLite WAL.**
- `Projection.h` — `class Projection` + `ProjectionEntry`: the RAM-resident,
  memory-bounded view rebuilt from `Store` at startup and kept incrementally
  in sync (LRU subtree eviction under `SetMaximumMemoryBytes`; monotonic
  `GetMemoryDiagnostics`: configured max, estimated bytes, last-eviction byte
  delta, subtree-eviction/cold-reload counters; `EvictVolume` whole-volume
  policy unload). Parent keyed by FRN (not path); name by interned `NameId`.
  `Upsert`/`Remove`/`RemoveVolume`, `Find`, `ChildIndices` (returns
  `std::span`), `ReconstructPath` (walks parent refs + defensive cycle
  detection), `RebuildVolumeFromStore`, `ReloadEvictedVolume`,
  `GetFolderAggregate` (in-memory subtree walk), `ForEachEntry`. **Not
  internally synchronized** — the engine's single ingestion thread (or a
  startup-rebuild lock) serializes mutation.
- `FlatHashMap.h` — `FlatHashMap<Key,Value,Hash>` (open-addressing, pow-2
  sizing, linear probing, tombstones) and `FlatChildrenMap` (EntryKey →
  contiguous child-index slices, no per-key heap allocation). Used by
  `Projection` for `idToIndex_` and `parentToChildren_`.
- `NamePool.h` — `class NamePool`: deduplicated interned UTF-16 arena +
  offset/length table; identical names anywhere in the tree share one entry.

## `ffsearch` — query parsing + search + history

Public headers in `src/search/include/ffsearch/`. Namespace `ffsearch`. Links
`ffprotocol`.

- `Query.h` — `Candidate` (name/folder/size/times/isDirectory/volumeId/id/
  parentId), `FilterRegistry`/`FilterDefinition` (extensible size/date
  filters), `Query` (`predicates`, `Matches`), `ParseQuery`,
  `OrdinalContains`, `GlobMatches`.
- `Search.h` — `SearchScope`, `MatchTier` (Exact/Prefix/Substring/PathOnly),
  `SortField`, `SearchRequest`/`SearchResponse`, `ExecuteSearch` (chunked,
  cancellable), `SortResults`, `ClassifyMatch`, `ReconstructPath`.
- `History.h` — `class SearchHistory`: load/save/clear/record to disk.

## `ffsetup` — privileged install-time operations

Public headers in `src/setup/include/ffsetup/`. Namespace `ffsetup`.

- `Identifiers.h` — the single source of truth for names shared across all
  three processes + installer: service name (`FastFilesIndexSvc`), virtual
  account name (`NT SERVICE\FastFilesIndexSvc`) kept for the non-production
  registration path (the production model runs the service under LocalSystem
  — see `src/installer/src/InstallSteps.cpp`), client group (`FastFilesUsers`),
  pipe names (`kCtrlPipeName` machine-wide;
  `kUiCtrlPipeNameFormat` per-session `%u`), snapshot section name
  (`Local\FastFiles.IndexSnapshot.%u`), scheduled-task name, exe names used
  for image-path verification.
- `ServiceRegistration.h`, `GroupSetup.h`, `InstallDirAcl.h`,
  `SecurityDescriptors.h` (`OwnedSecurityDescriptor`), `ScheduledTaskRegistration.h`,
  `AuthenticodeVerification.h` (`PinnedSignatures`), `SetupResult.h` — the
  privileged operations the installer/service use to register, ACL, and
  pin signatures.

## `ffindexsvcprobes` & `ffmftparser` — service internals split out for testing

Internal headers live in `src/indexsvc/src/` (no public `include/`). The
service's CMakeLists deliberately splits the Win32-free parts into their own
static libs so they can be unit-tested without the Windows-only service exe.

- `ffmftparser` — `MftParser.cpp` only: raw MFT record byte-parsing with no
  DeviceIoControl dependency. Tested by `ffmftparser_tests`.
- `ffindexsvcprobes` — `PrivilegeVerification.cpp`, `VolumeEnumeration.cpp`,
  `ClientAuthentication.cpp`: the privilege/identity/auth probes. Tested by
  `ffprivilege_diagnostics_tests`.
- `FastFilesIndexSvc` (exe) — `Main.cpp` (SCM service entry, `SERVICE_STATUS`),
  `ServiceConnection` (per-connection handler, the handshake + mutual-auth +
  closed-command dispatch), `ConnectionRegistry` (connection-scoped handle
  tracking), `VolumeScanner`, `UsnJournalReader`, `StalenessMonitor`
  (self-directed binary-hash staleness check + SCM failure-action restart),
  `DllHardening` (`SetDefaultDllDirectories`), `DiagnosticsHardening`.
  `ServiceConnection` dispatches StartVolumeScan/OpenUsnJournal to real
  `VolumeScanner`/`UsnJournalReader` worker threads; the privileged path is
  inert in practice only because the Authenticode pins in
  `src/setup/include/ffsetup/PinnedSignatures.h` are all-zero placeholders —
  mutual auth fails closed, so degraded mode remains the active path.

## `FastFilesEngine` — unprivileged per-session index owner

Internal headers in `src/engine/src/`. Namespace `ffengine`. Entry
`src/engine/src/Main.cpp`.

- `IndexPipeline` — owns `Store` + `Projection` and is the *single* point that
  enforces "commit to durable store BEFORE applying to projection" (design
  D4). Mutation and lifecycle state remain serialized by one short-lived
  mutex; `SearchIndexed` uses bounded hot chunks and generation validation
  rather than holding that mutex through the query. `ApplyMftBatch`/`ApplyUsnBatch`,
  `RebuildAll`, reconciliation pass (`Begin`/`Finish`/`IsActive` — removes
  entries a full scan never observed), `ExportDirectorySnapshot` (complete)
  and `ExportDirectorySnapshotBounded` (top-of-tree working-set bound used at
  startup rebuild / scan-complete publication), `GetFolderAggregate`
  (projection walk when resident; independent durable read-session recursive
  CTE when evicted),
  `RunStoreMaintenance` (WAL checkpointing), memory seams
  (`SetProjectionMemoryBudget`, `GetProjectionMemoryDiagnostics`,
  `IsVolumeEvicted`, `UnloadVolumeFromProjection`). `SearchIndexed` serves a
  per-volume hot/cold partition: resident volumes are copied in bounded
  chunks, evicted volumes stream through a move-only query-only
  `StoreReadSession` on an independent WAL connection, and matching/top-N
  work runs outside the pipeline mutex. Explicit query-visible
  data/configuration epochs and scope-aware dependency sets invalidate only
  relevant captured state; scan/journal/reconciliation bookkeeping is counted
  without restarting a query. After the fixed hybrid restart budget, a
  durable-snapshot-only pass streams selected volumes through the same bounded
  accumulator, never reloads evicted projection state, and fails closed on
  reader/path/serialization errors. The filename-trigram accelerator is used
  only for all-hot searchable sets. `ReadPlaneDiagnostics` exposes bounded
  active/peak searches/readers, cancellations, failures, query epochs, avoided
  metadata invalidations, fallback attempts/successes, streamed rows, and
  restart counts.
- `VolumeSessionManager` — the orchestrator: turns "connection Active" into
  real scan/journal/reconcile. Maps ephemeral `ffprotocol::VolumeId` → durable
  `VolumeRowId`, decides Start-vs-Resume-vs-Reconcile per volume (design D6),
  runs the periodic reconciliation scheduler (available volumes only — never
  while degraded). Wires itself as `PrivilegedConnection`'s scan/journal
  callback target.
- `PrivilegedConnection` — the engine↔service connection as a state machine
  (`Disconnected/Connecting/Handshaking/Active`, `UnavailableReason`).
  Background lifecycle thread with heartbeat + backoff; reader thread
  dispatches scan/journal frames to callbacks. `SendRequest` (thread-safe vs.
  heartbeat), `DropForIdle`/`RequestReconnect` (idle lifecycle).
- `SnapshotPublisher` — publishes immutable, generation-named memory-mapped
  sections (`<session-prefix>.<instance>.<generation>`): each candidate mapping
  is written fully and committed (`CommitGeneration`) before the publisher swaps
  its current mapping/generation, a canonical first generation is published
  during `Start` (generation 0 = no-committed-generation sentinel), and the
  control pipe carries only the exact new section name.
- `UiServer` — same-privilege control-plane server for the UI. Handles
  Subscribe/RequestDirectory, republishes on watched-directory changes, pushes
  NewGeneration/EngineStatus, services unavailable-volume + folder-aggregate
  requests. Indexed search workers use a bounded FIFO engine-global
  coordinator (two active searches and eight queued by default), with
  connection-scoped cancellation/supersession and shutdown draining. Retains
  indexed directories as a bounded recency-ordered working
  set (`kDefaultMaxRetainedIndexedDirectories`, observation-epoch eviction,
  degraded entries immune; `GetSnapshotWorkingSetStats`). Owns a
  `DirectoryWatcher` + `SnapshotPublisher`.
- `DegradedModeEnumerator` — unprivileged `FindFirstFileEx` enumeration
  (the permanent fallback path); inaccessible subfolders returned with
  `accessible=false` rather than aborting.
- `DirectoryWatcher` — one `ReadDirectoryChangesW` watch per browsed/pinned
  path (degraded mode); `onChanged` triggers re-enumerate + republish.
- `IdleManager` — drops the privileged connection after idle; reconnects on
  UI launch / activity burst.
- `VolumeIdentity` — drive-letter ↔ durable `VolumeKey` resolution.

## `FastFiles` (UI) — Direct2D/DirectComposition Column View shell

Internal headers in `src/ui/src/`. Namespace `ffui`. `WIN32` GUI target. Entry
`src/ui/src/Main.cpp`. Reads the index only through the mapped snapshot (zero
IPC per keystroke) + the control pipe — does **not** link `ffindexstore`.

- `UITheme.h`, `UiStyle.h`, `UiAnimation.h`, `IconCache.h` — the design-token
  system every UI surface must use: `UITheme.h` (`GetUiTheme(bool dark)` +
  `UiMetrics`, `ToColorRef`/`ToD2DColor` for GDI chrome, `gUiDarkTheme`,
  `UiSystemHighContrast()` gating overlays) is the single token set;
  `UiStyle.h` provides rounded-rect fill/stroke and solid-brush helpers;
  `UiAnimation.h` serves `SystemAnimationsEnabled()` + `FloatAnimation`
  ease-out lerp (snap-instant when animations are off); `IconCache.h` is the
  bounded, DPI-aware, off-thread icon cache and `ffui::IconLru` is its pure
  recency/eviction seam. No hardcoded `RGB`/`GetSysColor` literals except
  High-Contrast fallbacks.
- `include/ffui/` — public, headless seam headers: pure geometry, layout
  policy, and identity contracts compiled into tests without a renderer.
  Workspace allocation (`ShellLayout.h`, `ResponsiveLayout.h`), layout policies
  (`ChromeLayout.h` — the Narrow/Normal/Wide chrome policy consumed by
  `NavigationChrome`; `DetailsLayout.h`, `HomeLayout.h`, `StorageLayout.h`,
  `TreemapLayout.h`, `SearchLayout.h`), settings/UIA contracts
  (`SettingsPages.h`, `UiaSurface.h`, `UiaIdentity.h`, `UiaEvents.h`), and the
  focus/selection/drop seams. New testable policy belongs here.
- `UiStatePalette.h` — the shared visual-state resolver (hover/pressed/focused/
  selected/disabled/drop-target plus High-Contrast system fallbacks) consumed
  by browse rows, the sidebar, and the search list.
- `WindowShell` — HWND creation, message loop, top-level wiring; composes all
   the panels below. Owns `EngineClient`, `ColumnView`, `NavigationWorkspace`,
   `Renderer`, `SearchPanel`, `CommandPalette`, `FileOperations`, `Preview`,
   `StorageAnalysis`, `SettingsDialog`, `CategoryEngine`, `TreemapView`.
- `EngineClient` — UI-side client to the engine control pipe. Subscribes to
   generation notifications, rejects stale/out-of-context generations, requests
   directory enumeration/watching, maps and reads the shared-memory snapshot
   directly (`ReadSnapshot`), and implements the "lazy start" (launches
   `FastFilesEngine.exe` directly if unreachable). Reconnects replace the
   mapping context before announcing a new baseline.
- `AsyncResultGate` — pure request/source identity seam used by `SearchPanel`
   to invalidate close, snapshot, and engine-connection work without allowing
   late completions to become visible.
- `ColumnView` — Finder-style multi-column model + Direct2D/DirectWrite
   rendering; keyboard/mouse navigation; dual-pane; per-pane state save/restore.
- `ColumnViewUiaProvider` — custom UIA fragment root and pane/column/item
   providers. A separate fragment-generation token retires descendants when
   dual-pane structure changes; stale providers fail safely, while fresh panes
   retain pane-scoped AutomationIds and RuntimeIds.
- `NavigationWorkspace` — tabs, dual-pane, back/forward history, address bar
   (breadcrumb/editable), bookmarks, known-folder enumeration/re-resolution.
   Plain UI state (no engine handles) — all contexts share the one
   `EngineClient` snapshot.
- `NavigationChrome`, `NavigationSidebar`, `SearchPanel`, `CommandSystem`,
   `CommandPalette`, `QuickActions`, `Preview`, `Renderer`, `OleDragDrop`,
   `FileOperations`, `FileOperationPolicy`, `ConflictDialog`, `SelectionModel`,
   `StorageAnalysis`, `SettingsDialog`, `CategoryEngine`, `TreemapView`, `Util`
   — the rest of the shell surface (storage-analysis drill
   view consumes `RequestFolderAggregate` via `EngineClient`).
- `SettingsDialog` — settings/appearance configuration dialog.
- `CategoryEngine` — drives the category/treemap view mode.
- `TreemapView` — treemap visualization rendering.
- `Util` — shared UI utility functions.

## Verification and release-readiness infrastructure

- `verify/core/ProjectStatus.psm1` — derives sanitized Git, CTest, capability,
  lifecycle-aware OpenSpec, release, and frontier evidence; schema-v2
  `openspec/lifecycle.json` is the typed, offline-resolved change/task lifecycle
  source and `verify/status/Get-ProjectStatus.ps1` writes the JSON source and
  Markdown projection used by `verify.ps1 status`. Raw unchecked tasks remain
  visible, structural/evidence/semantic errors fail closed, and only valid
  active lifecycle tasks can enter `frontier.localOpen`.
- `verify/core/Providers.psm1` — versioned provider descriptor validation,
  reason-coded preflight, lifecycle dispatch, and cleanup-guaranteed contract
  orchestration. the vendor-specific VM-provider adapter under `verify/providers/` is a real-provider adapter that stays
  unavailable until a lawful Windows image and host capability are supplied.
- `verify/providers/tests/Test-ProviderContract.ps1` — fake-provider lifecycle
  contract tests; it proves orchestration semantics only and is not guest evidence.
- `verify/capabilities/windows-active-path-resilience-validation/` — marked-fixture
  degraded-path churn capability. The C++ harness performs headless watcher,
  snapshot, reconnect, and search convergence; the PowerShell module adds
  bounded external resource sampling and exact owned-process cleanup.
- `verify/capabilities/windows-ui-automation-validation/` — semantic interactive
  UIA scenarios. Dual-pane setup uses direct live-child provider reacquisition,
  semantic command-palette dispatch/postconditions, RuntimeId/AutomationId and
  geometry checks, exact repository-build process ownership, and bounded named-
  pipe cleanup; a foreign foreground window is classified as an external skip.
- `verify/uia-driver/` — managed/recorded-tree UIA driver. `Find-UiaDirectChild`
  and `Wait-UiaDirectChild` cover dynamic fragment reconstruction without
  whole-tree DFS assumptions; recorded trees cover ambiguity, identity, stale
  reacquisition, and process-ownership mechanics.
- `verify/e2e/` — real executable black-box harness. It launches the diagnostic
  UI, drives UIA plus real pointer/keyboard input, verifies marker-bound
  filesystem outcomes, checks terminal UI state and DPI-aware geometry, and
  writes bounded failure evidence under ignored `build/e2e-artifacts/`.

## `FastFilesSetup` (installer) & `fftest` (probe)

- `src/installer/src/` — `Main.cpp`, `InstallSteps.cpp` (drives `ffsetup`),
  `ScratchPath.cpp`. Links `wer` (Windows Error Reporting).
- `src/fftest/src/Main.cpp` — privilege-diagnostics probe binary against the
  running service; links `ffindexsvcprobes`.

## Data flow (the two seams + the shared-memory shortcut)

1. **Engine↔Service (elevation boundary).** `VolumeSessionManager` issues
   scan/journal requests on `PrivilegedConnection`; the service streams
   `ScanRecordBatch`/`JournalRecordBatch` frames back on the same Ctrl pipe.
   `IndexPipeline` commits each batch to `Store` then applies to `Projection`.
   The scan/journal are implemented — dispatched to real
   `VolumeScanner`/`UsnJournalReader` worker threads — but inert in practice:
   placeholder signature pins (`PinnedSignatures.h`) make mutual auth fail
   closed, so the index is not populated from MFT/USN yet and degraded mode
   remains the active path.
2. **Engine→UI snapshot (zero IPC per read).** `IndexPipeline.ExportDirectorySnapshot`
   → `UiServer.MergeIndexDirectories` → `SnapshotPublisher.Publish`, which writes
   and commits a new immutable generation mapping and then notifies with the
   exact section name. `EngineClient.ReadSnapshotWithGeneration` maps that named
   current-generation section and parses it in-process; the control pipe only
   carries the "new generation ready" notification.
3. **Degraded path (active today).** `UiServer` calls `DegradedModeEnumerator`
   on `RequestDirectory`, `DirectoryWatcher` watches each browsed root, and
   each change re-enumerates + republishes a new generation — no service.

## Tests

Plain C++ executables registered with CTest (`Check(condition, description)`
helper, non-zero exit on failure — no gtest/catch). Test dirs mirror
components under `tests/`: `{commands, drift, engine, fileoperations,
indexstore, indexsvc, ipc, navigation, preview, protocol, providers, search,
setup, status, ui, uia-driver, verification}`.
Files named `test_<behavior>.cpp`; benchmarks `bench_<behavior>.cpp`.
Campaign/lifecycle state authority: `openspec/lifecycle.json`.

| Test target (`-R` matches this) | Source |
| --- | --- |
| `ffprotocol_tests`, `ffprotocol_diagnostics_tests`, `ffprotocol_fuzz_tests` | `tests/protocol/test_protocol.cpp`, `test_diagnostics.cpp`, `test_fuzz.cpp` |
| `ffipc_framing_tests` | `tests/ipc/test_pipe_framing.cpp` |
| `ffindexstore_store_tests`, `ffindexstore_projection_tests` | `tests/indexstore/test_store.cpp`, `test_projection.cpp` |
| `ffindexstore_bench_projection_memory` | `bench_projection_memory.cpp` (informational only, **not** `add_test`-registered) |
| `ffmftparser_tests`, `ffprivilege_diagnostics_tests`, `ffcommand_surface_tests`, `ffconnection_registry_tests` | `tests/indexsvc/test_mft_parser.cpp`, `test_privilege_diagnostics.cpp`, `test_command_surface.cpp`, `test_connection_registry.cpp` |
| `ffengine_index_pipeline_tests`, `ffengine_volume_session_manager_tests`, `ffengine_authenticode_verification_tests`, `ffengine_degraded_special_files_tests`, `ffengine_directory_watcher_tests`, `ffengine_snapshot_publisher_tests`, `ffengine_ui_server_lifecycle_tests`, `ffengine_subtree_gating_tests` | `tests/engine/` |
| `ffengine_client_handshake_tests`, `ffengine_active_path_resilience_tests` | `tests/engine/test_engine_client_handshake.cpp`, `test_active_path_resilience.cpp` — real control-pipe/snapshot convergence, stale-generation suppression, marked-fixture churn, and bounded server/client replacement |
| `ffengine_seeded_indexed_mode_tests` | `tests/engine/test_seeded_indexed_mode.cpp` — deterministic seeded indexed-mode acceptance (population, restart, cold/evicted search, aggregates, mutations, reconciliation, cancellation, snapshot round-trip) |
| `ffsearch_tests`, `ffsearch_scan_tests` | `tests/search/test_query.cpp`, `test_search.cpp` |
| `ffnavigation_tests` | `tests/navigation/test_navigation_workspace.cpp` |
| `ffcommand_tests` | `tests/commands/test_command_system.cpp` |
| `fffileoperations_tests`, `fffileoperations_e2e_tests`, `ffselection_tests` | `tests/fileoperations/` |
| `ffpreview_tests` | `tests/preview/test_preview.cpp` |
| `fftreemap_layout_tests`, `ffui_style_tests` | `tests/ui/test_treemap_layout.cpp`, `test_ui_style.cpp` |
| `ffasync_result_gate_tests`, `ffui_icon_lru_tests` | `tests/ui/test_async_result_gate.cpp`, `test_icon_lru.cpp` — deterministic query/source supersession and bounded icon-cache recency/eviction |
| `ffuia_driver_ps_tests`, `ffintake_gate_ps_tests` | PowerShell; registered in `tests/uia-driver/CMakeLists.txt` → `verify/uia-driver/tests/*.ps1` |
| `ffproject_status_ps_tests` | PowerShell; `verify/status/tests/Test-ProjectStatus.ps1` |
| `ffprovider_contract_ps_tests` | PowerShell fake-provider lifecycle contract; `verify/providers/tests/Test-ProviderContract.ps1` |

The PowerShell tests are registered only when `find_program(pwsh)` finds
`pwsh`, so the total test count varies by environment.

Notable test pattern: `ffengine_*`, `fffileoperations_*`, `ffnavigation_tests`,
`ffcommand_tests`, and `ffpreview_tests` compile
specific `.cpp` files directly from `src/` (e.g. `IndexPipeline.cpp`,
`FileOperations.cpp`) rather than linking the executable target — so the
engine/UI stay testable without pulling in the whole GUI/service. Keep that
pattern when adding engine/UI unit tests. `test_fuzz.cpp` feeds malformed
frames/records at the parsers — update it when protocol parsing changes.

## Vendored & generated

- `third_party/sqlite/` — SQLite amalgamation, compiled as C for the `sqlite3`
  target only, keeps its own warning config; avoid incidental edits.
- Generated/untracked (do not commit): `build/`, `out/`, `.vs/`,
  `CMakeUserPresets.json`, `verify/runs/`, `verify/baselines/`.

## Repository layout

- `src/` — product targets: UI shell, unprivileged engine, privileged service,
  installer, and shared protocol/IPC/setup/index/search libraries.
- `tests/` — CTest unit/integration tests grouped by component; `tests/e2e/`
  points to the interactive black-box layer.
- `verify/` — capability runners, UIA driver, release gates, and `verify/e2e/`.
- `tools/development/` — legacy compatibility helpers that are not part of the
  product build.
- `docs/` — maintained development, testing, release, and audit
  documents; archived point-in-time campaign reports and historical workstates
  live under `archive/workstates/`.
- `openspec/` — architecture and change contracts; `third_party/` — vendored
  dependencies.
