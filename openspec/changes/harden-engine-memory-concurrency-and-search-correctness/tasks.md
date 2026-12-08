## 1. Engine Memory Safety, Overlapped Cancel & Startup Concurrency (FF-P0-04, FF-P0-05, FF-P1-04, FF-P1-18, FF-P1-21, FF-P2-16, FF-P3-03)

- [x] 1.1 Fix `DirectoryWatcher::WatchLoop` cancel-before-free UAF (`GetOverlappedResult(..., TRUE)` after `CancelIoEx`) and add concurrent write + rapid `Watch`/`Unwatch`/LRU-evict ASan stress test in `tests/engine/test_directory_watcher.cpp`.
- [x] 1.2 Wire all `UiServer` callbacks before `uiServer.Start(sessionId)` in `src/engine/src/Main.cpp`, add `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_APPLICATION_DIR)`, move best-effort `RegisterEngineScheduledTask` off the pre-wire path, and declare `idleManager` after `volumeSessions`.
- [x] 1.3 Send `SubscribeAck` (and initial `EngineStatus`) before inserting into `subscribedClients_` in `UiServer::HandleConnection` (with duplicate-subscribe guard, activity tracking on search/aggregate/status, and `SendDirectoryError` length check); add concurrent connect-storm regression in `tests/engine/test_engine_client_handshake.cpp`.
- [x] 1.4 Release `pipeStateMutex_` before all 5 `SetState()` failure calls in `PrivilegedConnection::ConnectVerifyAndHandshake`; separate `maintenanceInFlight_` from `droppedForIdle_` and re-check `running_` in `IdleManager::MonitorLoop`; lock `SnapshotPublisher::Stop()`/`CurrentSectionName()`; fail stranded `EngineClient` callbacks on disconnect.

## 2. Projection Exception Safety, `FlatChildrenMap` UB/Leak & Structural Epoch Invalidation (FF-P0-06, FF-P0-07, FF-P1-15, FF-P2-17)

- [x] 2.1 Rewrite `FlatHashMap::grow` and `FlatChildrenMap::grow` with build-into-locals-then-`noexcept`-swap; add tombstone reuse in `find_slot`; fix `FlatChildrenMap::insert` self-range UB and bound dead-slot memory to $O(M)$ (with interleaved 20k-row test in `test_flat_hash_map.cpp`).
- [x] 2.2 RAII-guard `enforcingMemoryLimit_` and wrap `Reserve`+stream+post-steps in `Projection::RebuildVolumeFromStore` with clean cold-fallback on `std::bad_alloc`; wrap post-commit projection updates in `IndexPipeline::ApplyMftBatchChanges`/`ApplyUsnBatchChanges` with `std::bad_alloc` cold-fallback + structural invalidation; add deterministic OOM-injection tests.
- [x] 2.3 Call `AdvanceResidencyEpochsForStructuralChangeLocked()` in `IndexPipeline::UnloadVolumeFromProjection` and `SetProjectionMemoryBudget`; add two-volume eviction-during-scoped-search ASan regression in `test_index_pipeline_concurrency.cpp`; add structural mutation counter to `ProjectionEntryCursor::Stale()` and bound `EnforceMemoryLimitTo`.

## 3. Storage Aggregation Safety, Non-UTC Dates, Subtree Pruning & Write-Amplification Fix (FF-P1-16, FF-P1-17, FF-P1-19, FF-P1-20, FF-P2-11, FF-P2-12, FF-P2-20)

- [x] 3.1 Add `visited`/depth cycle guards to `Projection::GetFolderAggregate` and `Store::GetFolderAggregate`; replace lossy SQLite `SUM` with saturating `uint64_t` summation; propagate `complete`/overflow flag on `FolderAggregateResultV2`; convert `AggregateSnapshotDirectory` (`SnapshotAggregate.h`) to iterative worklist skipping `FILE_ATTRIBUTE_REPARSE_POINT`.
- [x] 3.2 Fix `Query.cpp` (`LocalDayStart`, `ParseDay`, `ParseDateFilter`) using `TzSpecificLocalTimeToSystemTime` + `SystemTimeToFileTime` (plus case-insensitive `d`/`D` and underflow guard); add non-UTC unit tests in `tests/search/`.
- [x] 3.3 Prune all descendants in `IndexPipeline::ApplyUsnBatchChanges` when a directory is moved into a rule-excluded subtree (and trigger reconciliation when moved out); add regression in `tests/engine/test_subtree_gating.cpp`.
- [x] 3.4 Branch `if (exceptional)` in `Store::CandidateIndexUpsert` and hoist `Statement clearTerm` outside the loop in `CandidateIndexRemoveVolume`; fix hot-vs-cold volume-root parity in `SearchIndexedReadPlane`.

## 4. `ffsearch`, `Store`, `DegradedModeEnumerator`, and `VolumeSessionManager` Hardening (FF-P2-13..15, FF-P2-18, FF-P2-19)

- [x] 4.1 Fix `ffsearch` defects: `!c.isDirectory` on file `kind:`, ordinal `ext:`, `primaryTerm` for `name:`, `byName` tie-break in `ResultLess`, `persistentOnly` in `ExecuteSearchViews`, `Path::VolumeId`/`IsDrivePath`/`IsExtendedUnc`, and `CREATE_NEW` atomic save + bounded load in `SearchHistory`.
- [x] 4.2 Fix `ExtendedApiPath` slash normalization + `FIND_FIRST_EX_LARGE_FETCH` in `DegradedModeEnumerator`/`DirectoryWatcher`; fix `Store::DatabaseFileSize` UTF-8 conversion and add `sqlite3_busy_timeout(db_, 250)` in `Store::Open`.
- [x] 4.3 Fix `VolumeSessionManager` rule-reload reconciliation, `towupper` on both sides in `StartOrResumeVolume`, clock-skew underflow guard, and first-open `resumeUsn = currentUsn`; cache `ResolveDriveLetterForVolumeKey` outside `IndexPipeline::mutex_` skipping `DRIVE_REMOTE`/`DRIVE_CDROM`; clear residual maps in `IndexPipeline::Close()`.

## 5. Qualification & Verification

- [x] 5.1 Run `ffindexstore_*` (including `ffindexstore_store_projection_model_tests`), `ffsearch_*`, `ffengine_*`, full Debug + `release-test` + `/analyze` + ASan on engine/store/watcher/concurrency suites; confirm zero regressions.
