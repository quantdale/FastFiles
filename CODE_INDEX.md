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

## `ffmftparser`, `ffusnparser`, & `ffindexsvcprobes` — service internals

Internal headers live in `src/indexsvc/src/` (no public `include/`). The
service's CMakeLists splits the Win32-free parsers and probe helpers into their
own static libs.

- `ffmftparser` — `MftParser.cpp`/`.h`: raw MFT record byte-parsing with no
  DeviceIoControl dependency.
- `ffusnparser` — `UsnRecordParser.cpp`/`.h`: raw USN journal record
  byte-parsing with no DeviceIoControl dependency.
- `ffindexsvcprobes` — `PrivilegeVerification.cpp`, `VolumeEnumeration.cpp`,
  `ClientAuthentication.cpp`: the privilege/identity/auth probes.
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
- `BackgroundVolumeCrawler` — first-class unprivileged background volume indexer
  (`FileIdBothDirectoryInfo` + `FILE_FLAG_OPEN_NO_RECALL`) that priority-BFS
  crawls `%USERPROFILE%` and fixed drives into `IndexPipeline` whenever
  `FastFilesIndexSvc` is not active, seamlessly pausing/yielding when the
  privileged service connects.
- `DegradedModeEnumerator` — unprivileged `FileFullDirectoryInfo` /
  `FindFirstFileEx` enumeration (the permanent fallback path) with
  `FILE_FLAG_OPEN_NO_RECALL`.
- `DirectoryWatcher` — coalesced `ReadDirectoryChangesW` watch per browsed/pinned
  path with `FILE_FLAG_OPEN_NO_RECALL`; `onChanged` triggers re-enumerate +
  republish without watch storms.
- `IdleManager` — drops the privileged connection after idle (only when no UI
  clients are connected); reconnects on UI launch / activity burst.
- `VolumeIdentity` — drive-letter ↔ durable `VolumeKey` resolution.

## `FastFiles` (UI) — Direct2D/DirectComposition Windows 11 Explorer shell

Internal headers in `src/ui/src/`. Namespace `ffui`. `WIN32` GUI target. Entry
`src/ui/src/Main.cpp`. Reads the index only through the mapped snapshot (zero
IPC per keystroke) + the control pipe — does **not** link `ffindexstore`.

- `UITheme.h`, `UiStyle.h`, `UiAnimation.h`, `IconCache.h`, `Renderer` — Windows
  11 23H2/24H2 Fluent 2 + Mica Alt (`DWMSBT_TABBEDWINDOW`) design tokens,
  reusable zero-allocation solid brush + cached `Segoe UI Variable` /
  `Segoe Fluent Icons` DirectWrite text formats (grayscale `NATURAL_SYMMETRIC`),
  DPI-aware off-thread `IconCache`, and `D2DERR_RECREATE_TARGET` recovery.
- `ExplorerTypes.h` — shared shell layout rectangles (`ComputeExplorerShellRects`),
  view kinds (`Home`, `Gallery`, `ThisPc`, `Folder`, `Search`, `DiskMap`,
  `StorageAnalysis`), display modes, and normalized `ExplorerFileItem`.
- `WindowShell` — custom-frame Windows 11 Mica Alt shell (`WM_NCCALCSIZE`,
  `WM_NCHITTEST` with native `HTMAXBUTTON` Snap Layouts), multi-tab + optional
  split-pane (`Ctrl+Shift+2`) orchestrator, integrated character-1 live search
  (engine indexed + cloud-safe local fallback), WizTree Disk Map & Storage
  Analysis coordinator, and Win32/COM shell integration host. Supporting helpers:
  `EngineDiscovery`, `EngineStatusPolicy.h`, `OwnedMessageDrain.h`,
  `ShutdownDiagnostics.h`, `ExtendedPath.h`.
- `ExplorerChrome` — custom Direct2D titlebar tab strip, Back/Forward/Up/Refresh
  + interactive Breadcrumb Address Bar (`>` dropdowns + click-to-edit `EDIT`) +
  real inline live Search `EDIT` box, Explorer Command Bar (`+ New`,
  Cut/Copy/Paste/Rename/Share/Delete, Sort, View, Split, More, Details),
  contextual Search Scope & Filter Chip strip, and bottom Status Bar.
- `ExplorerSidebar` — translucent Mica Alt resizable left navigation tree
  (`Home`, `Gallery`, Pinned Quick Access, `FASTFILES` Tools [`Disk Map`,
  `Storage Analysis`], expandable `This PC` + Drives + lazy subfolders,
  `Network`, `Recycle Bin`) with draggable scrollbar and OLE drop targeting.
- `FileListView` — virtualized 60–120 FPS Direct2D Explorer file surface
  (`Details` default with resizable/sortable headers & instant folder sizes,
  `ExtraLarge`/`Large`/`Medium`/`Small` Icons, `List`, `Tiles`), inline
  multi-term search highlighting, draggable scrollbar, rubber-band marquee,
  inline `F2` rename, and Unicode type-ahead.
- `ExplorerSpecialViews` — authentic Windows 11 `HomeView` (Quick Access,
  Favorites, Recent), `ThisPcView` (Devices & Drives cards with usage bars &
  `Disk Map` launchers), and cloud-placeholder-safe `GalleryView`.
- `ExplorerInspectorPane` — right-hand Windows 11 `Details` & `Preview` pane
  with hero thumbnail, copyable metadata, live folder rollups, and inline
  image/text preview.
- `StorageTree`, `ParallelStorageScanner`, `CushionTreemap`, `DiskMapView`,
  `StorageAnalysisView` — flat-arena `StorageTree`, cloud-safe work-stealing
  `FileFullDirectoryInfo` scanner, nested pixel-space Bruls squarified + van
  Wijk parabolic cushion treemap (cached `ID2D1Bitmap1` + 120 FPS vector
  overlay), WizTree-style synchronized Folder Tree + File Types Legend, and
  Fluent 2 Storage Analysis dashboard.
- `EngineClient` — UI-side control-pipe client with generation-keyed cached
  snapshot parsing (`ReadSnapshotCached`), immediate initial generation
  announcement, and cloud-safe `EnumerateDirectoryLocalFallback`.
- `include/ffui/` — public, renderer-free headless seam headers tested by
  `tests/tier1/UiSeamsTests.cpp`.
- File operations & shell integration — `FileOperations` (STA `IFileOperation`
  + Undo/Redo + two-phase atomic Batch Rename), `NewFileWriter`,
  `FileOperationPolicy`, `ConflictDialog`, `OleDragDrop`, `QuickActions`,
  `ShellContextMenu` (`IContextMenu3`), `BatchRenameDialog`,
  `ArchiveOperations`, `RestartManagerAttribution`.
- Preview, commands & presentation — `Preview` (`PreviewController`),
  `QuickLookWindow` (Spacebar Fluent 2 Quick Look with cached brush),
  `CommandSystem`, `CommandPalette` (Fluent 2 overlay), `SettingsDialog`,
  `CategoryEngine`, `NavigationWorkspace`, `RecentFolders`, `ThumbnailCache`,
  `DriveInfo.h`, `Util`.

## Verification and release-readiness infrastructure

- `verify/core/ProjectStatus.psm1` — derives sanitized Git, capability,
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
- `verify/check_source_markers.ps1`, `verify/check_diagnostic_policy.ps1`, and
  `verify/check_doc_drift.ps1` (`verify/core/DocTruth.psm1`) — standalone static
  policy, documentation-truth, line-ending, and architectural boundary checks
  run via `.\dev.ps1 check`.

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

## Vendored & generated

- `third_party/sqlite/` — SQLite amalgamation, compiled as C for the `sqlite3`
  target only, keeps its own warning config; avoid incidental edits.
- Generated/untracked (do not commit): `build/`, `out/`, `.vs/`,
  `CMakeUserPresets.json`, `verify/runs/`, `verify/baselines/`.

## Repository layout

- `src/` — product targets: UI shell, unprivileged engine, privileged service,
  installer, and shared protocol/IPC/setup/index/search libraries.
- `verify/` — capability runners, policy checks, and release gates.
- `tools/development/` — legacy compatibility helpers that are not part of the
  product build.
- `docs/` — maintained release, product alignment, and quality documents.
- `openspec/` — architecture and change contracts; `third_party/` — vendored
  dependencies.
