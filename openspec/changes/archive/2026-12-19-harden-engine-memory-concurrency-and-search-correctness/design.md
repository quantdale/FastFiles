## Context

`FastFilesEngine`, `ffindexstore`, and `ffsearch` form the unprivileged persistence, memory-bounded projection, and query core. The WAL non-blocking read plane (`StoreReadSession`) and host-bound FTS5 v3 candidate index are healthy foundations. This change closes the confirmed memory-safety, concurrency, OOM-recovery, and semantic correctness defects without altering those foundations.

## Decisions

### D1 — Overlapped cancel completion and startup/handshake concurrency safety
- **Why:** `DirectoryWatcher::WatchLoop` frees `OVERLAPPED` and `buffer` before the cancelled IRP completes; `Main.cpp` exposes `UiServer` before wiring callbacks; `UiServer` broadcasts to un-acked clients; and `PrivilegedConnection` invokes external callbacks while holding `pipeStateMutex_`.
- **Design:**
  - In `DirectoryWatcher::WatchLoop`, after `CancelIoEx(directoryHandle, &overlapped)` returns `TRUE` (or error != `ERROR_NOT_FOUND`), call `GetOverlappedResult(directoryHandle, &overlapped, &unused, TRUE)` before breaking and closing `ioEvent`.
  - In `src/engine/src/Main.cpp`, call `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_APPLICATION_DIR)` at top of `wmain`, construct and wire all `UiServer` callbacks before calling `uiServer.Start(sessionId)`, move best-effort `RegisterEngineScheduledTask` onto a background thread after wiring, and declare `idleManager` after `volumeSessions` for safe reverse-order teardown.
  - In `UiServer::HandleConnection`, write `SubscribeAck` (and initial `EngineStatus`) before inserting the client into `subscribedClients_` (catching up if generation advanced) and guard against duplicate `Subscribe`; invoke `onActivity()` on search/aggregate/status requests as well as `RequestDirectory`.
  - Release `pipeStateMutex_` before all 5 `SetState()` failure calls in `PrivilegedConnection::ConnectVerifyAndHandshake`. Separate `maintenanceInFlight_` from `droppedForIdle_` and re-check `running_` in `IdleManager::MonitorLoop`. Acquire `publishMutex_` in `SnapshotPublisher::Stop()` and `CurrentSectionName()`. Fail stranded volume/status callbacks on `EngineClient` disconnect.

### D2 — Strong exception safety (`std::bad_alloc`), `FlatChildrenMap` UB/leak fix, and structural epoch invalidation
- **Why:** In-place vector `.assign()` in `FlatHashMap::grow` / `FlatChildrenMap::grow` causes OOB reads on OOM; `FlatChildrenMap::insert` has self-range `vector::insert` UB and $O(M^2)$ dead-slot growth; `RebuildVolumeFromStore` and post-commit `Upsert` leave torn invariants on OOM; and `UnloadVolumeFromProjection`/`SetProjectionMemoryBudget` omit `AdvanceResidencyEpochsForStructuralChangeLocked()`.
- **Design:**
  - Rewrite `FlatHashMap::grow` and `FlatChildrenMap::grow` to build into local `next_*` vectors and commit via `noexcept` `swap`/`move`; reuse tombstones in `find_slot` and rehash at same capacity when tombstones dominate.
  - Eliminate self-range `values_.insert` in `FlatChildrenMap::insert` and bound dead-slot overhead (trigger compaction when `values_.size() > liveChildLinks_ * 2 + 1024`, or replace with intrusive per-entry `firstChild`/`nextSibling` links in `ProjectionEntry` if benchmarked cleaner).
  - RAII-guard `enforcingMemoryLimit_` in `Projection::RebuildVolumeFromStore`, wrap `Reserve`+stream+post-steps in `try/catch`, and on `std::bad_alloc` fall back cleanly to marking affected volume(s) cold (never leaving a partial hot volume). Wrap post-commit projection updates in `IndexPipeline::ApplyMftBatchChanges`/`ApplyUsnBatchChanges` in `try/catch (const std::bad_alloc&)`, advancing structural epochs and marking the volume cold so durable SQLite remains authoritative.
  - Call `AdvanceResidencyEpochsForStructuralChangeLocked()` in `UnloadVolumeFromProjection` (on eviction) and `SetProjectionMemoryBudget` (when `SetMaximumMemoryBytes` evicts/compacts). Add monotonic structural mutation counter to `ProjectionEntryCursor::Stale()` and bound `EnforceMemoryLimitTo` with `EvictVolume` fallback.

### D3 — Cycle-safe, overflow-safe, reparse-safe storage aggregation
- **Why:** Both hot and cold `GetFolderAggregate` loop infinitely on 2-node parent cycles; SQLite `SUM` silently truncates past `INT64_MAX`; `UiServer` drops `FolderAggregate::complete`; and degraded `SnapshotAggregate` double-counts junctions and recurses unbounded.
- **Design:**
  - Add `visited` set + depth cap in `Projection::GetFolderAggregate` (setting `complete = false` on cycle); replace unbounded `UNION ALL` in `Store::GetFolderAggregate` with cycle/depth-bounded traversal and C++ saturating `uint64_t` summation (avoiding `INT64_MAX` `REAL` loss).
  - Carry `complete`/overflow status across `FolderAggregateResultV2` (wire-compatible additive flag) so the UI never displays saturated `UINT64_MAX` as exact.
  - Convert `AggregateSnapshotDirectory` (`SnapshotAggregate.h`) to an explicit `std::vector` worklist and skip recursing into `FILE_ATTRIBUTE_REPARSE_POINT` directories.

### D4 — Search correctness, non-UTC dates, rule-excluded subtree pruning, and write-amplification removal
- **Why:** `LocalDayStart`/`ParseDay` compare local `FILETIME` to UTC `modifiedTime`; USN directory moves into excluded subtrees orphan descendants; `CandidateIndexUpsert` executes `INSERT`+`DELETE` on every normal row; hot view search drops volume-root entries; and `ffsearch` has `kind:`/`ext:`/`name:`/`ResultLess`/`SearchHistory` bugs.
- **Design:**
  - Convert local midnight (and next local midnight for DST safety) to UTC `FILETIME` via `TzSpecificLocalTimeToSystemTime` + `SystemTimeToFileTime` in `Query.cpp`; fold `d`/`D` case-insensitively and guard underflow.
  - When `ApplyUsnBatchChanges` prunes a directory FRN by rule exclusion, walk its subtree (cycle-safe) and prune all descendants; when a previously-excluded directory moves into an included path, trigger volume reconciliation.
  - Branch `if (exceptional) { markException } else { clearException }` in `CandidateIndexUpsert` (skipping `clearException` on brand-new inserts) and hoist `Statement clearTerm` outside the loop in `CandidateIndexRemoveVolume`.
  - Fix hot-vs-cold volume-root parity in `SearchIndexedReadPlane`, require `!c.isDirectory` for file `kind:`, use ordinal folding for `ext:`, populate `primaryTerm` for `name:`, restore `byName` tie-break in `ResultLess`, honor `persistentOnly` in `ExecuteSearchViews`, fix `Path::VolumeId` / `IsDrivePath` / `IsExtendedUnc`, and harden `SearchHistory::Save`/`Load` with `CREATE_NEW` atomic temp and size bounds.

### D5 — Engine & store lifecycle hygiene
- **Why:** `ExtendedApiPath` breaks `/` paths; `Store::DatabaseFileSize` uses Windows ACP; `Store::Open` lacks `busy_timeout`; `VolumeSessionManager` ignores rule changes, uppercases one side only, underflows clock skew, and persists `resumeUsn = 0` on first open; `ResolveDriveLetterForVolumeKey` runs 26-drive I/O under `IndexPipeline::mutex_`.
- **Design:** Normalize `/` → `\` and pass `FIND_FIRST_EX_LARGE_FETCH` in `DegradedModeEnumerator`/`DirectoryWatcher`; use UTF-8→UTF-16 path conversion in `Store::DatabaseFileSize` and `sqlite3_busy_timeout(db_, 250)` in `Store::Open`; trigger reconciliation on rule diff, uppercase both sides, guard `now >= lastReconciliationTime`, and initialize `resumeUsn = currentUsn` when `!meta->journalId.has_value()` in `VolumeSessionManager`; cache volume-key→drive-letter outside `IndexPipeline::mutex_` skipping `DRIVE_REMOTE`/`DRIVE_CDROM`; clear `projection_`/`reconciliationSeen_`/`volumeRules_` in `IndexPipeline::Close()`.

## Non-goals

No `PRAGMA quick_check` / `HostFoldSignature` caching or multi-term trigram redesign (owned by Change 5 after profiling), no hard-link multi-path schema redesign in this wave, and no edits to `src/indexsvc/` (owned by Change 1).
