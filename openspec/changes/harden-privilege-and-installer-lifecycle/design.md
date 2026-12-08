## Context

`FastFilesIndexSvc` runs as `LocalSystem` and `FastFilesSetup` runs elevated as Administrator. Both rely on `establish-architecture-foundation` decisions D1–D6 (closed command protocol, symmetric pinned Authenticode authentication, query-only SCM rights, `$DATA`-free MFT parsing, DLL search-order hardening). The 2026-12-08 audit confirmed that while the core protocol/ACL invariants are strong, surrounding filesystem hardening (`%ProgramData%\FastFiles`), installer upgrade/rollback orchestration, IPC timeout/admission boundaries, and raw-volume validation contain exploitable or release-blocking defects.

## Decisions

### D1 — Handle-based, owner-verified `%ProgramData%\FastFiles` and installer scratch hardening
- **Why:** Path-based `SetNamedSecurityInfoW` with `psidOwner = nullptr` follows junctions and preserves an unprivileged pre-creator's `OWNER RIGHTS` (`WRITE_DAC`), allowing DACL takeover and arbitrary file append/deletion by `LocalSystem` or elevated `FastFilesSetup`.
- **Design:**
  - Open/create `%ProgramData%\FastFiles`, `Logs`, `CrashDumps`, and `InstallScratch` with explicit admin-only `SECURITY_ATTRIBUTES` (`BuildAdminOnlySecurityDescriptor`), reopen with `FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT`, reject `FILE_ATTRIBUTE_REPARSE_POINT`, verify or reset Owner (`BUILTIN\Administrators` or `LocalSystem`) via handle-based `SetSecurityInfo(..., OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, ...)`, and fail closed (refuse logging/staging) if untrusted.
  - Open `service.log` with `FILE_FLAG_OPEN_REPARSE_POINT` and verify `GetFinalPathNameByHandleW` confinement under the verified `Logs` handle.
  - Harden `DeleteKnownTree` to verify admin ownership and protected DACL on the root before traversal and delete via handle-bound `FILE_FLAG_OPEN_REPARSE_POINT` / `FILE_DISPOSITION_INFO_EX` rather than raced path deletion.
- **Trade-offs:** If a hostile non-admin pre-created `%ProgramData%\FastFiles` with a junction, logging/staging fails closed rather than silently overwriting; diagnostics report the refusal clearly.

### D2 — Transactional upgrade backup/rollback and machine-scope startup verification
- **Why:** `BackupServiceState` currently writes `install-state.txt` into the exact directory validated by `HasExactPackageDirectoryInventory`, making `RestoreServiceState` abort 100% of the time; `VerifyServiceStartedFresh` reads per-user `%LOCALAPPDATA%` instead of the `LocalSystem` log; and orphaned `Backup/` or `.old` files permanently block subsequent upgrades.
- **Design:**
  - Store backed-up package files inside `<installDir>\Backup\payload\` (passing exact-inventory validation) and `install-state.txt` at `<installDir>\Backup\install-state.txt`.
  - Run `StopRunningClientProcesses()` (with handle-pinned image-path verification under `installDir` to eliminate PID reuse) and group setup before stopping the service / creating `Backup/`, or clean `Backup/` and restart the service on pre-stage abort; always call `RemoveBackupState(installDir)` after successful `RestoreServiceState()`.
  - Apply `FILE_DISPOSITION_FLAG_POSIX_SEMANTICS` (with `MOVEFILE_DELAY_UNTIL_REBOOT` fallback) to `FastFilesSetup.exe.old` during self-upgrade.
  - Move the install mutex to `Global\FastFiles.Install.Mutex` with an admin-only `SECURITY_ATTRIBUTES`.
  - Write `FastFilesIndexSvc` startup-token evidence to the hardened machine-scope `%ProgramData%\FastFiles\Logs\service.log` (UTF-8), read it as UTF-8 bytes in `VerifyServiceStartedFresh()`, and fail closed if absent/unreadable.
  - Replace `GetEnvironmentVariableW(L"ProgramFiles", ...)` in `IsInstalledUninstaller` with `SHGetKnownFolderPath(FOLDERID_ProgramFiles)` and replace hardcoded `L"Users"` in `ScheduledTaskRegistration` with locale-independent SID `L"S-1-5-32-545"`.

### D3 — DLL search-order hardening across `FastFilesSetup` and `FastFilesIndexSvc`
- **Why:** Elevated `FastFilesSetup.exe` often launches from user-writable `Downloads` without `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)`; `FastFilesIndexSvc` calls `HardenDllSearchPath` inside `ServiceMain` rather than at `wmain()` entry.
- **Design:** Call `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)` as the first statement of `FastFilesSetup`'s `wmain()` and `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_APPLICATION_DIR)` at top of `FastFilesIndexSvc`'s `wmain()`. (Engine and UI entrypoints are updated in Changes 3 and 4; global `/DEPENDENTLOADFLAG:0x800` is added in Change 6 to preserve Wave 1 file-ownership isolation.)

### D4 — Bounded `PipeListener`, stream-safe `PipeFraming`, and timely silent-stream revalidation
- **Why:** `PIPE_UNLIMITED_INSTANCES` + uncaught `std::thread`/callback throws allow a `FastFilesUsers` member to crash `LocalSystem`; `CollectCancelledOperation` throws away bytes consumed in the timeout-vs-`CancelIoEx` race; and `ServiceConnection` sleeps up to 300s without revalidating silent streaming peers.
- **Design:**
  - Add a configurable max concurrent connections cap to `PipeListener::Start` (default 32 for `FastFilesIndexSvc`), rejecting/closing excess connections before spawning threads; guard thread construction, vector updates, and `onConnect_` with `try/catch (...)` ensuring handle/cancellation cleanup.
  - In `PipeFraming::CollectCancelledOperation`, when `WaitForSingleObject(operation->event, grace) == WAIT_OBJECT_0`, call `GetOverlappedResult(pipeHandle, &operation->overlapped, &bytesTransferred, FALSE)`. If `bytesTransferred > 0` or the IRP was quarantined, NEVER return `FrameReadStatus::Timeout` (return `Disconnected` or deliver the read bytes cleanly so framing never desynchronizes).
  - In `ServiceConnection::RunCtrlConnection`, pass `nextWake = min(idleDeadline, lastRevalidated + kRevalidationInterval)` to `ReadFrameOverlappedDetailed`. On clean `Timeout` before `idleDeadline`, run `RevalidateClient` (disconnecting immediately on failure) and continue waiting. Pass `shutdownEvent` into `PerformHandshake`.
  - Check `RevertToSelf()` return value and fail-fast if reversion fails; replace `GetExitCodeProcess == STILL_ACTIVE` with `SYNCHRONIZE` + `WaitForSingleObject(handle, 0) == WAIT_TIMEOUT`; wrap allocating/COM `noexcept` boundaries in `try/catch (...)`.

### D5 — Production service surface cleanup (Owner Decisions #3 and #5)
- **Why:** `--run-candidate-matrix` is a diagnostic-only command that writes arbitrary output paths and should not ship in production Release; `EnumerateFixedNtfsVolumes()` advertises `ReFS` even though `VolumeScanner`/`UsnJournalReader` immediately fail on ReFS (`FSCTL_GET_NTFS_VOLUME_DATA`).
- **Design:**
  - Compile `--run-candidate-matrix` only when `FASTFILES_DIAGNOSTIC_ALLOW_UNSIGNED` or Debug is enabled; reject it in production Release `FastFilesIndexSvc`.
  - Exclude `ReFS` from `EnumerateFixedNtfsVolumes()` and re-validate `DRIVE_FIXED` + `NTFS` in `ResolveVolumeIdToDriveLetter()` so ReFS volumes truthfully fall back to degraded browsing.
  - Retain `external-evidence-only` for synchronous raw-volume `DeviceIoControl` finite kernel completion (`legacy-protocol-correctness-and-raw-volume-cancellation-closure` task `5.4`), while adding safe mitigations: wrap `UsnJournalReader`'s handle in `ScopedVolumeHandle`, poll `shouldStop` and flush at `kBatchSize` inside the inner USN record loop, call `CancelIoEx` on failed `JournalResumeInvalid` writes, verify `recordBytesReturned` before reading `NTFS_FILE_RECORD_OUTPUT_BUFFER`, cap `BytesPerFileRecordSegment` (`<= 64 KiB`), and verify the 16-bit MFT `SequenceNumber` when `(frn >> 48) != 0`.

### D6 — Protocol V2/V3 fidelity, diagnostic bundle privacy, and adversarial fuzzing
- **Why:** `ParseUsnDeltaV2Batch` currently accepts V3's `kUsnFieldAllocatedSizeBytes` bit (fabricating `0`) while `{2,0}` peers silently drop 100% of live enriched USN updates; `Diagnostics.cpp` splits `path=` at the first space, leaking literal paths with spaces into redacted support bundles and corrupting non-ASCII via `std::wofstream`.
- **Design:**
  - Split `kUsnFieldMaskV2` (bits 0..6) from `kUsnFieldMaskV3` (bits 0..7); reject bit 7 in `ParseUsnDeltaV2Batch`; strip bit 7 in `UpgradeUsnDeltaV2` and `DowngradeUsnDeltaV3` so `{2,0}` peers receive live updates with allocated size marked absent.
  - Parse `path=` up to the next field delimiter (` volume=`) or use escaped/JSON-lines records in `Diagnostics.cpp`, export bundles as explicit UTF-8 bytes with bounded read size.
  - Tighten `ParseSnapshot` (reject duplicate keys, non-0/1 booleans, unknown+nonzero allocated size), bound `ParseIndexedSearchResponse{,V2}` `reserve` against `payloadSize` and reject candidates on non-`Completed` status, return serialized count from `SerializeBatch`, and use `std::memcpy` for UTF-16 wire reads.
  - Add dedicated ASan-compatible fuzz/adversarial test targets for `MftParser`, `UsnRecordParser`, `PackageTrust::ParseManifestBytes`, and `SettingsJsonReader`.

## Non-goals

No change to `establish-architecture-foundation` D1–D6, no live host service mutation or certificate provisioning, no overlapped `DeviceIoControl` rewrite without an elevated live-volume test host, and no edits to `CMakeLists.txt` global linker flags (owned by Change 6).
