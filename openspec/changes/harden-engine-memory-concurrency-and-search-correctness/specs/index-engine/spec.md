## ADDED Requirements

### Requirement: DirectoryWatcher awaits overlapped I/O cancellation before freeing buffers

`DirectoryWatcher::WatchLoop` MUST call `GetOverlappedResult(directoryHandle, &overlapped, &unused, TRUE)` after `CancelIoEx` succeeds (or returns an error other than `ERROR_NOT_FOUND`) before destroying `OVERLAPPED`, `buffer`, or closing `ioEvent`.

#### Scenario: Rapid Watch/Unwatch/Evict under concurrent writes completes cleanly under ASan
- **WHEN** directories are watched, written to concurrently, and rapidly unwatched or LRU-evicted
- **THEN** zero kernel-UAF or ASan errors occur and all watcher threads join cleanly

### Requirement: Engine startup, handshake, and PrivilegedConnection callbacks are race- and deadlock-free

`FastFilesEngine` MUST call `SetDefaultDllDirectories`, wire all `UiServer` callbacks before `UiServer::Start()`, send `SubscribeAck` before adding clients to `subscribedClients_`, release `pipeStateMutex_` before calling `SetState()` in `PrivilegedConnection`, guard `IdleManager` shutdown/maintenance transitions, and lock `SnapshotPublisher::Stop()`/`CurrentSectionName()`.

#### Scenario: Immediate UI connection storm during engine startup and handshake failure never races or deadlocks
- **WHEN** UI clients connect immediately after `UiServer::Start()` while `UiServer` broadcasts status/generations, or `onStateChange` calls `SendRequest()` on handshake failure
- **THEN** zero data races, unexpected-reply handshake failures, or AB-BA deadlocks occur

### Requirement: VolumeSessionManager handles rule reloads, clock skew, and first-open USN checkpoints accurately

`VolumeSessionManager` MUST trigger reconciliation when active volume rules change, compare drive letters case-insensitively on both sides, guard backward wall-clock adjustments, and initialize `resumeUsn = currentUsn` on first journal open (`!journalId.has_value()`). USN moves of a directory into an excluded subtree MUST prune all descendants so searches never poison with `Unavailable`.

#### Scenario: Moving a populated folder into an excluded subtree prunes all descendants cleanly
- **WHEN** an indexed folder containing 500 files is moved via USN into a rule-excluded subtree
- **THEN** all 500 descendants are pruned from Store and Projection and searching for them returns `Completed` with 0 results rather than `Unavailable`
