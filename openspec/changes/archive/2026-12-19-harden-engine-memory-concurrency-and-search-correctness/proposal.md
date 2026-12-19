# Harden engine memory safety, concurrency, search, and storage aggregation correctness

## Why

The 2026-12-08 Phase A audit on baseline `c103dae0bce5d1658c46160247fabdd10b47c6fd` confirmed four P0 memory-corruption/concurrency/UB defects (`FF-P0-04..07`), seven P1 correctness/OOM/performance/locking defects (`FF-P1-15..21`), and eleven P2/P3 defects across `src/engine/`, `src/indexstore/`, `src/search/`, `SnapshotAggregate.h`, and `EngineClient` (`FF-P2-11..20`, `FF-P3-03`).

Specifically:
1. `DirectoryWatcher::WatchLoop` calls `CancelIoEx` and immediately breaks, closing `ioEvent` and destroying stack-local `OVERLAPPED` and heap `buffer` before kernel I/O completion (`FF-P0-04`, kernel UAF).
2. `src/engine/src/Main.cpp` calls `uiServer.Start()` before `RegisterEngineScheduledTask` and `IndexPipeline::Open` retries, then writes 8 public `std::function` callbacks on `uiServer` concurrently with accepted UI client threads (`FF-P0-05`, C++ data race/UB).
3. `UnloadVolumeFromProjection` and `SetProjectionMemoryBudget` repack all volumes' slots via `CompactStorage()` without calling `AdvanceResidencyEpochsForStructuralChangeLocked()`, causing concurrent scoped searches to read out-of-bounds or wrong rows (`FF-P0-06`).
4. `FlatChildrenMap::insert` executes self-range `values_.insert(values_.end(), values_.begin()+off, ...)` (C++ `[sequence.reqmts]` UB on reallocation) and leaks $O(M^2)$ dead slots on interleaved multi-directory inserts (`FF-P0-07`).
5. `std::bad_alloc` inside `FlatHashMap::grow`, `FlatChildrenMap::grow`, `Projection::Upsert`, `Projection::RebuildVolumeFromStore`, or post-commit `IndexPipeline` projection updates leaves mismatched parallel vectors, permanently disables `enforcingMemoryLimit_`, or exposes torn hot state (`FF-P1-15`, closing the open allocation-failure frontier in `WORKSTATE.md`).
6. Hot and cold `GetFolderAggregate` hang infinitely on 2-node parent cycles; `ffsearch` `modified:` date filters compare local-shifted `FILETIME` against UTC `modifiedTime` (broken in every non-UTC timezone); `UiServer` registers clients in `subscribedClients_` before writing `SubscribeAck`; moving a folder into a rule-excluded subtree orphans descendants and poisons future searches with `Unavailable`; `CandidateIndexUpsert` executes redundant `INSERT`+`DELETE` on `entry_name_exceptions` per normal row; and `PrivilegedConnection` holds `pipeStateMutex_` across 5 external `SetState()` callbacks.

## What Changes

- Fix `DirectoryWatcher::WatchLoop` cancel-before-free UAF (`GetOverlappedResult(..., TRUE)` after `CancelIoEx`).
- Wire all `UiServer` callbacks before `UiServer::Start()`, send `SubscribeAck` before inserting into `subscribedClients_`, release `pipeStateMutex_` before `SetState()` in `PrivilegedConnection`, fix `IdleManager` shutdown/maintenance races & `Main.cpp` teardown order, add `SetDefaultDllDirectories` in `src/engine/src/Main.cpp`, and lock `SnapshotPublisher::Stop()`/`CurrentSectionName()`.
- Make `FlatHashMap::grow` and `FlatChildrenMap::grow` strong-exception-safe (build-into-locals-then-`noexcept`-swap); fix `FlatChildrenMap::insert` self-range UB and eliminate $O(M^2)$ dead-slot blowup; RAII-guard `enforcingMemoryLimit_` and guarantee clean cold-fallback recovery on `std::bad_alloc` in `Projection` and `IndexPipeline`; advance structural epochs in `UnloadVolumeFromProjection` and `SetProjectionMemoryBudget`.
- Add cycle/depth guards to hot and cold `GetFolderAggregate`; propagate `complete`/overflow status on `FolderAggregateResultV2` and eliminate SQLite signed `int64_t` `SUM` overflow; fix `SnapshotAggregate` reparse-point double-counting and unbounded recursion.
- Fix non-UTC `modified:` date filters via `TzSpecificLocalTimeToSystemTime`; prune descendants when USN moves a directory into a rule-excluded subtree; fix `CandidateIndexUpsert` write amplification and `CandidateIndexRemoveVolume` prepare-in-loop; fix hot-vs-cold volume-root parity, `ffsearch` `kind:`/`ext:`/`name:`/`ResultLess`/`SearchHistory` atomic save, `ExtendedApiPath`, `Store::DatabaseFileSize` UTF-8 + `busy_timeout`, `VolumeSessionManager` lifecycle bugs, `ProjectionEntryCursor::Stale()`, `EnforceMemoryLimitTo`, `FlatHashMap` tombstone reuse, and `ResolveDriveLetterForVolumeKey` off mutex.

## Impact

- **Affected capabilities:** `filesystem-index-store`, `index-engine`, `indexed-read-plane`, `independent-index-read-sessions`, `search-query-engine`, `storage-overview`.
- **Owned files (parallel-safe within Wave 1):** `src/engine/`, `src/indexstore/`, `src/search/`, `src/ui/include/ffui/SnapshotAggregate.h`, `src/ui/src/EngineClient.*`, `FolderAggregateResultV2` overflow flag in `src/protocol/`, and `tests/{engine,indexstore,search}/`.
- **Dependencies:** None (Wave 1C). Changes 4 and 5 build on Change 3. (MFT 16-bit `SequenceNumber` in `src/indexsvc/src/UsnJournalReader.cpp` is owned by Change 1.)
- **Non-goals:** Startup `PRAGMA quick_check` / `HostFoldSignature` caching, multi-term trigram expansion, and open-addressed `NamePool` are separate measured-performance work in Change 5. WAL read-plane and host-bound FTS5 v3 invariants are preserved.
