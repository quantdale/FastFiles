# Code Index

A file-and-type-level map of the FastFiles source tree, derived from the
actual headers, CMakeLists, and entry points. For architecture rationale and
developer commands see `AGENTS.md`; for prose overview see `README.md`. This
file documents *what is where and how it wires together*.

Naming rule: each `src/<name>/` is one CMake target (or a small group). Public
headers live in `src/<name>/include/ff<name>/`; implementations in
`src/<name>/src/`. UI/engine headers that are internal to their own executable
live directly in `src/<name>/src/` — those are not public.

## Targets and dependencies

Static libraries (no `main`):

| Target | Dir | Links (PUBLIC) |
| --- | --- | --- |
| `ffprotocol` | `src/protocol` | — (depends on nothing) |
| `ffipc` | `src/ipc` | `ffprotocol` |
| `ffsetup` | `src/setup` | `advapi32 netapi32 ole32 oleaut32 wintrust crypt32 bcrypt version taskschd comsuppw` |
| `ffindexstore` | `src/indexstore` | `sqlite3` (vendored) |
| `ffsearch` | `src/search` | `ffprotocol` |
| `ffmftparser` | `src/indexsvc` (lib only) | — |
| `ffusnparser` | `src/indexsvc` (lib only) | — |
| `ffindexsvcprobes` | `src/indexsvc` (lib only) | `ffprotocol ffsetup` |
| `ffntfsobserve` | `src/fftest` (lib only) | `ffindexsvcprobes ffmftparser ffusnparser` |

Executables (have a `main` / `wmain` / `wWinMain`):

| Target | Dir | Type | Links (PRIVATE) | Entry |
| --- | --- | --- | --- | --- |
| `FastFilesIndexSvc` | `src/indexsvc` | console/service | `ffprotocol ffipc ffsetup ffmftparser ffusnparser ffindexsvcprobes` | `src/indexsvc/src/Main.cpp` |
| `FastFilesEngine` | `src/engine` | `WIN32` (`/ENTRY:wmainCRTStartup`) | `ffprotocol ffipc ffsetup ffindexstore ffsearch Advapi32 Rpcrt4 Shell32 Ole32` | `src/engine/src/Main.cpp` |
| `FastFiles` | `src/ui` | `WIN32` GUI | `ffprotocol ffipc ffsetup ffsearch` + `d3d11 dxgi d2d1 dwrite dcomp windowscodecs cldapi shell32 ole32 comctl32 comdlg32 rstrtmgr uiautomationcore` | `src/ui/src/Main.cpp` |
| `FastFilesSetup` | `src/installer` | console | `ffsetup ffprotocol wer ole32 shell32` | `src/installer/src/Main.cpp` |
| `fftest` | `src/fftest` | console (probe) | `ffprotocol ffipc ffsetup ffindexsvcprobes ffindexstore ffntfsobserve` | `src/fftest/src/Main.cpp` |

Dependency layering (arrows = "depends on"):
```
ffprotocol ◀── ffipc ◀── FastFilesIndexSvc, FastFilesEngine, FastFiles, fftest
           ◀── ffsetup ◀── ffindexsvcprobes ◀── FastFilesIndexSvc, ffntfsobserve, fftest
                       ◀── FastFilesSetup, fftest, FastFilesEngine, FastFiles
           ◀── ffsearch ◀── FastFilesEngine, FastFiles

ffindexstore (sqlite3) ◀── FastFilesEngine, fftest
ffmftparser ◀── FastFilesIndexSvc, ffntfsobserve
ffusnparser ◀── FastFilesIndexSvc, ffntfsobserve
ffntfsobserve ◀── fftest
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
- `WindowsPath.h` — `WindowsPathEqual`, `CaseInsensitivePathLess`,
  `NormalizeWindowsPathForPrefixMatch`, `IsSameOrDescendantWindowsPath`
  (locale-independent ordinal Windows path comparisons and `\\?\` / `\\?\UNC\`
  normalization).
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
- `Path.h` — `ParentPath`, `LeafName`, `SameVolume`, `VolumeId` (Windows
  drive/UNC/extended-length path helpers).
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
- `ServiceRegistration.h`, `ServiceStopPolicy.h` (bounded wait for
  `SERVICE_STOPPED` and `ERROR_SERVICE_MARKED_FOR_DELETE` retry constants),
  `GroupSetup.h`, `InstallDirAcl.h`, `HardenedDirectory.h` (`IsTrustedAdminSid`,
  `EnsureHardenedDirectory`, `OpenConfinedLogFile`, `DeleteDirectoryTreeSafe`
  — handle-based reparse-safe directory/log hardening), `SecurityDescriptors.h`
  (`OwnedSecurityDescriptor`), `ScheduledTaskRegistration.h`,
  `AuthenticodeVerification.h`, `PinnedSignatures.h`, `PeerImageMatch.h`
  (`IsExpectedInstalledBinary` — symmetric exact-directory + filename peer
  check), `PackageTrust.h` (schema-v2 authenticated package manifest & detached
  CMS signature verification), `SetupResult.h` — the privileged operations the
  installer/service/engine use to register, ACL, harden directories, and verify
  pinned signatures.

## `ffmftparser`, `ffusnparser`, & `ffindexsvcprobes` — service internals split out for testing

Internal headers live in `src/indexsvc/src/` (no public `include/`). The
service's CMakeLists deliberately splits the Win32-free parsers and probe
helpers into their own static libs so they can be unit-tested without the
Windows-only service exe.

- `ffmftparser` — `MftParser.cpp`/`.h`: raw MFT record byte-parsing with no
  DeviceIoControl dependency. Tested by `ffmftparser_tests`.
- `ffusnparser` — `UsnRecordParser.cpp`/`.h`: raw USN journal record
  byte-parsing with no DeviceIoControl dependency.
- `ffindexsvcprobes` — `PrivilegeVerification.cpp`, `VolumeEnumeration.cpp`,
  `ClientAuthentication.cpp`: the privilege/identity/auth probes. Tested by
  `ffprivilege_diagnostics_tests`.
- `FastFilesIndexSvc` (exe) — `Main.cpp` (SCM service entry, `SERVICE_STATUS`),
  `ServiceConnection` (per-connection handler, handshake + mutual-auth +
  closed-command dispatch), `CommandSurface.h`, `ConnectionRegistry`
  (connection-scoped handle tracking), `VolumeScanner`, `UsnJournalReader`,
  `ScanAttemptBarrier.h`, `ScanWorkerBoundary.h`, `ServiceWorkerLifecycle.h`,
  `WriteDeadline.h`, `StalenessMonitor` (self-directed binary-hash staleness
  check + SCM failure-action restart), `DllHardening`
  (`SetDefaultDllDirectories`), `DiagnosticsHardening`.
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
- `include/ffui/` — all **42** public, headless seam headers (pure geometry,
  layout policy, focus, snapshot, selection, storage, and UIA contracts
  compiled into tests without a renderer; new testable policy belongs here):
  - *Layout & shell geometry (11)*: `ChromeLayout.h`, `ColumnVisibility.h`,
    `DetailsLayout.h`, `DropFeedbackLayout.h`, `GuiShowCommand.h`,
    `HomeLayout.h`, `NativeOverlayLayout.h`, `ResponsiveLayout.h`,
    `SearchLayout.h`, `SearchRowLayout.h`, `ShellLayout.h`.
  - *Focus & keyboard traversal (5)*: `AddressBarFocus.h`,
    `ChromeTabTraversal.h`, `DialogFocusReturn.h`, `PaletteFocus.h`,
    `SearchTabOrder.h`.
  - *Async, snapshot & cache seams (7)*: `AsyncResultGate.h`,
    `AsyncWorkAdmission.h`, `IconLru.h`, `SearchSnapshotRefresh.h`,
    `SnapshotAggregate.h`, `SnapshotFreshness.h`, `SnapshotPathLookup.h`.
  - *Selection, search, settings & navigation (8)*: `DetailsAggregateState.h`,
    `DisplayPath.h`, `SearchFiltersDisclosure.h`, `SearchResultMetadata.h`,
    `SelectionDiagnostics.h`, `SelectionIdentity.h`, `SettingsPages.h`,
    `SidebarDestinations.h`.
  - *Storage & treemap (7)*: `StorageLayout.h`, `StoragePercentage.h`,
    `StorageRadioState.h`, `StorageRanking.h`, `StorageVisibility.h`,
    `TreemapLayout.h`, `TreemapSemantics.h`.
  - *UIA contracts (4)*: `UiaEvents.h`, `UiaIdentity.h`, `UiaLifetime.h`,
    `UiaSurface.h`.
- `UiStatePalette.h` — the shared visual-state resolver (hover/pressed/focused/
  selected/disabled/drop-target plus High-Contrast system fallbacks) consumed
  by browse rows, the sidebar, and the search list.
- `WindowShell` — HWND creation, message loop, top-level wiring; composes all
  the panels below (owns `EngineClient`, `ColumnView`, `NavigationWorkspace`,
  `Renderer`, `SearchPanel`, `CommandPalette`, `FileOperations`, `Preview`,
  `QuickLookWindow`, `StorageAnalysis`, `SettingsDialog`, `CategoryEngine`,
  `TreemapView`, `ThumbnailCache`). Supporting shell helpers in `src/ui/src/`:
  `EngineDiscovery` (deterministic engine binary lookup & launch),
  `EngineStatusPolicy.h`, `NativeChrome.h`, `NativeChromePaint.h`,
  `UiComponents.h`, `OwnedMessageDrain.h`, `ShutdownDiagnostics.h`,
  `ExtendedPath.h`.
- `EngineClient` — UI-side client to the engine control pipe. Subscribes to
  generation notifications, rejects stale/out-of-context generations, requests
  directory enumeration/watching, maps and reads the shared-memory snapshot
  directly (`ReadSnapshot`), and implements lazy start via `EngineDiscovery`.
  Reconnects replace the mapping context before announcing a new baseline.
- `AsyncResultGate` (`include/ffui/AsyncResultGate.h`) — pure request/source
  identity seam used by `SearchPanel` to invalidate close, snapshot, and
  engine-connection work without allowing late completions to become visible.
- `ColumnView` & `SelectionModel.h` — Finder-style multi-column model +
  Direct2D/DirectWrite rendering; keyboard/mouse navigation; dual-pane;
  per-pane state save/restore.
- Accessibility (UIA providers) — `UiaProviderBase`, `UiaHostQuery`,
  `ColumnViewUiaProvider` (fragment-generation token retires stale descendants
  on dual-pane changes while fresh panes keep pane-scoped AutomationIds and
  RuntimeIds), `SearchUiaProvider`, `SearchButtonUiaProvider`,
  `TreemapUiaProvider`, plus `UiaGeometry.h`, `UiaNotifications.h`,
  `UiaRuntimeIds.h`.
- Navigation & Home — `NavigationWorkspace` (tabs, dual-pane, back/forward
  history, breadcrumb/editable address bar, bookmarks, known-folder resolution;
  plain UI state sharing one `EngineClient` snapshot), `RecentFolders`,
  `NavigationChrome`, `NavigationSidebar`, `NavigationLocation.h`, `HomeData.h`.
- File operations & shell integration — `FileOperations` (dedicated STA
  `IFileOperation` worker + two-phase atomic Batch Rename), `NewFileWriter`,
  `FileOperationPolicy`, `ConflictDialog`, `OleDragDrop`, `QuickActions`,
  `ShellContextMenu`, `BatchRenameDialog` (modal dialog + `ComputeBatchRenamePlan`
  planner), `ArchiveOperations`, `RestartManagerAttribution` (file-lock owner
  diagnostics via `rstrtmgr`).
- Preview & Quick Look — `Preview` (`PreviewController` async provider pipeline
  with cloud-placeholder safety), `QuickLookWindow` (borderless Spacebar Quick
  Look popup backed by `PreviewController`).
- Search, storage, commands & presentation — `SearchPanel`, `CategoryEngine`,
  `StorageAnalysis` (drill view consuming `RequestFolderAggregate` via
  `EngineClient`), `TreemapFilter.h`, `TreemapView`, `CommandSystem`,
  `CommandPalette`, `SettingsDialog`, `Gallery` (Debug-only `--gallery`
  component gallery), `ThemeToggle.h`, `ThumbnailCache` (bounded off-thread
  cloud-safe thumbnail cache), `DriveInfo.h`, `Renderer`, `Util`.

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
  orchestration. The vendor-specific VM-provider adapter under `verify/providers/` is a real-provider adapter that stays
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

## `FastFilesSetup` (installer) & `fftest` / `ffntfsobserve` (probe)

- `src/installer/` — `include/ffinstaller/InstallLifecycle.h` (pure install/
  uninstall quiescence, rollback, and mutex state machines) plus `src/Main.cpp`,
  `InstallSteps.cpp` (drives `ffsetup`), `ScratchPath.cpp`. Links `ffsetup`,
  `ffprotocol`, `wer`, `ole32`, `shell32`.
- `src/fftest/` — `ffntfsobserve` static lib (`src/NtfsObserve.cpp`/`.h`,
  read-only MFT/USN certification observer reusing production ioctl sequences
  plus `ffmftparser`/`ffusnparser`) and `fftest` probe binary (`src/Main.cpp`),
  linking `ffprotocol`, `ffipc`, `ffsetup`, `ffindexsvcprobes`, `ffindexstore`,
  `ffntfsobserve`.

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

Plain C++20 executables registered with CTest using `tests/TestSupport.h`
(`fftest::Check` with automatic `file:line`, atomic counters, compact PASS
summary, per-process temp isolation — no gtest/catch). All **19** `tests/`
subdirectories mirror components and governance/verification harnesses:
`{commands, drift, e2e, engine, fileoperations, governance, indexstore,
indexsvc, ipc, navigation, preview, protocol, providers, search, setup, status,
ui, uia-driver, verification}`.
Files named `test_<behavior>.cpp`; benchmarks `bench_<behavior>.cpp`.
Campaign/lifecycle state authority: `openspec/lifecycle.json`.

The table below lists **key representative suites** (not exhaustive). Run
`.\dev.ps1 test-fast -Target <name>` (or `ctest --test-dir build/debug -N` in a
VS developer shell) to discover or run the full registered suite:

| Representative test target (`-R` matches this) | Source & coverage |
| --- | --- |
| `ffprotocol_tests`, `ffprotocol_diagnostics_tests`, `ffprotocol_fuzz_tests` | `tests/protocol/test_protocol.cpp`, `test_diagnostics.cpp`, `test_fuzz.cpp` |
| `ffipc_framing_tests` | `tests/ipc/test_pipe_framing.cpp` |
| `ffindexstore_store_tests`, `ffindexstore_projection_tests` | `tests/indexstore/test_store.cpp`, `test_projection.cpp` |
| `ffindexstore_bench_projection_memory` | `bench_projection_memory.cpp` (informational Windows `<psapi.h>` benchmark, **not** `add_test`-registered) |
| `ffmftparser_tests`, `ffprivilege_diagnostics_tests`, `ffcommand_surface_tests`, `ffconnection_registry_tests` | `tests/indexsvc/` |
| `ffengine_index_pipeline_tests`, `ffengine_volume_session_manager_tests`, `ffengine_authenticode_verification_tests`, `ffengine_degraded_special_files_tests`, `ffengine_directory_watcher_tests`, `ffengine_snapshot_publisher_tests`, `ffengine_ui_server_lifecycle_tests`, `ffengine_subtree_gating_tests` | `tests/engine/` |
| `ffengine_client_handshake_tests`, `ffengine_active_path_resilience_tests` | `tests/engine/test_engine_client_handshake.cpp`, `test_active_path_resilience.cpp` — real control-pipe/snapshot convergence, stale-generation suppression, marked-fixture churn, and bounded server/client replacement |
| `ffengine_seeded_indexed_mode_tests` | `tests/engine/test_seeded_indexed_mode.cpp` — deterministic seeded indexed-mode acceptance (population, restart, cold/evicted search, aggregates, mutations, reconciliation, cancellation, snapshot round-trip) |
| `ffsearch_tests`, `ffsearch_scan_tests` | `tests/search/test_query.cpp`, `test_search.cpp` |
| `ffnavigation_tests` | `tests/navigation/test_navigation_workspace.cpp` |
| `ffcommand_tests` | `tests/commands/test_command_system.cpp` |
| `fffileoperations_tests`, `fffileoperations_e2e_tests`, `ffselection_tests` | `tests/fileoperations/` — `fffileoperations_e2e_tests` also covers two-phase atomic Batch Rename execution, undo, and rollback |
| `ffpreview_tests` | `tests/preview/test_preview.cpp` — covers `PreviewController` (Quick Look's async backend) and cloud-placeholder safety |
| `ffoverhaul_features_tests` | `tests/ui/test_overhaul_features.cpp` — covers Batch Rename planner (`ComputeBatchRenamePlan`), archive operations, and key-chord routing |
| `fftreemap_layout_tests`, `ffui_style_tests`, `ffasync_result_gate_tests`, `ffui_icon_lru_tests`, `ffthumbnail_cloud_tests` | `tests/ui/` — headless layout/style/supersession/LRU/cloud-thumbnail seams and UIA provider suites (`ffcolumnview_uia_tests`, `ffsidebar_uia_tests`, `fftreemap_uia_tests`, etc.) |
| `ffdoc_drift_tests`, `ffdoc_truth_fixture_tests`, `ffsource_provenance_fixture_tests`, `ffbuild_identity_freshness_tests`, `ffbuild_identity_binding_tests` | PowerShell (`tests/drift/`) — doc drift, semantic truth contracts, provenance, and build-identity freshness/binding |
| `ffproject_status_ps_tests`, `ffprovider_contract_ps_tests`, `ffuia_driver_ps_tests`, `ffintake_gate_ps_tests` | PowerShell (`tests/status/`, `tests/providers/`, `tests/uia-driver/`) |
| `ffreadonly_mode_ps_tests`, `ffgit_mutation_guard_ps_tests`, `ffmission_precedence_ps_tests`, `ffreadonly_terminal_ps_tests`, `ffhook_guard_ps_tests` | PowerShell (`tests/governance/`) — read-only mode, git mutation guards, and hook guards |

The PowerShell tests are registered only when `ff_resolve_powershell` finds
`pwsh`, so the total test count varies by environment. Run `.\dev.ps1 check`
for fast standalone policy and doc-drift validation without VS toolchain init.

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
- `docs/` — maintained development, testing, release, product alignment,
  quality, and concise benchmark summary documents.
- `openspec/` — architecture and change contracts; `third_party/` — vendored
  dependencies.
