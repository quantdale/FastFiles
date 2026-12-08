## 1. LocalSystem & Installer Privilege-Boundary Hardening (FF-P0-01, FF-P0-02, FF-P1-04)

- [x] 1.1 Add red-first restricted-token tests reproducing `%ProgramData%\FastFiles` junction/non-admin-ownership hijack in `DiagnosticsHardening.cpp` and `ScratchPath.cpp`/`DeleteKnownTree`.
- [x] 1.2 Harden `DiagnosticsHardening.cpp` (`ApplyAdminOnlyAcl`, `EnsureAdminOnlyLogDirectory`, `WriteServiceLifecycleLog`, `HardenCrashDumpHandling`) with handle-based `FILE_FLAG_OPEN_REPARSE_POINT`, admin-only `SECURITY_ATTRIBUTES`, `OWNER_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION`, and `GetFinalPathNameByHandleW` confinement; route LocalSystem diagnostics out of unverified `PROGRAMDATA`.
- [x] 1.3 Harden `ScratchPath.cpp` (`CreateVerifiedScratchDirectory`) and `InstallSteps.cpp` (`DeleteKnownTree`, `RemoveDiagnosticState`) to enforce admin ownership + protected DACL and handle-bound reparse-safe deletion.
- [x] 1.4 Call `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)` at top of `src/installer/src/Main.cpp` (`wmain`) and `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_APPLICATION_DIR)` at top of `src/indexsvc/src/Main.cpp` (`wmain`); replace `%ProgramFiles%` env lookup in `IsInstalledUninstaller` with `SHGetKnownFolderPath(FOLDERID_ProgramFiles)` and add policy assertions in `ffsetup_installer_source_policy_tests`.

## 2. Installer Upgrade, Rollback & Lifecycle Reliability (FF-P1-01, FF-P1-02, FF-P1-03, FF-P2-04)

- [x] 2.1 Add executable red-first tests in `tests/setup/` for `BackupServiceState -> RestoreServiceState` with `install-state.txt`, `VerifyServiceStartedFresh` cross-account log path, orphaned `Backup/` cleanup, `.old` self-upgrade cleanup, and `Global\FastFiles.Install.Mutex` admin ACL.
- [x] 2.2 Separate `Backup\payload\` from `Backup\install-state.txt` in `InstallSteps.cpp`; clean `Backup/` on pre-stage abort and post-rollback; apply POSIX/deferred deletion to `FastFilesSetup.exe.old`; switch install mutex to `Global\FastFiles.Install.Mutex` with admin-only SD.
- [x] 2.3 Route `FastFilesIndexSvc` startup-token diagnostics to the hardened machine-scope UTF-8 `service.log` and read it as UTF-8 bytes in `VerifyServiceStartedFresh()` (fail closed when absent).
- [x] 2.4 Replace hardcoded `L"Users"` with `L"S-1-5-32-545"` in `ScheduledTaskRegistration.cpp`; pin verified image-path process handles in `StopRunningClientProcesses`; wrap allocating/COM `noexcept` functions in `AuthenticodeVerification.cpp`, `ScheduledTaskRegistration.cpp`, `PackageTrust.cpp`, and `ClientAuthentication.cpp` in `try/catch (...)`.

## 3. IPC Framing, Admission & Periodic Revalidation (FF-P1-05, FF-P1-06, FF-P1-07)

- [x] 3.1 Add red-first tests in `tests/ipc/` and `tests/indexsvc/` for `PipeListener` connection-cap/throwing-callback isolation, `PipeFraming` timeout-vs-write race, and live named-pipe silent-stream 20s revalidation (including exit-code-259 process check).
- [x] 3.2 Add configurable max concurrent connection limit and `try/catch (...)` boundaries to `PipeListener::Start`; ensure `acceptedConnection` and cancellation handles never leak on failure.
- [x] 3.3 Fix `PipeFraming::CollectCancelledOperation` to inspect `GetOverlappedResult` after `CancelIoEx` and never return `FrameReadStatus::Timeout` when bytes were consumed or the IRP was quarantined.
- [x] 3.4 Wake `ServiceConnection::RunCtrlConnection` at `min(idleDeadline, lastRevalidated + kRevalidationInterval)` to run `RevalidateClient`; pass `shutdownEvent` into `PerformHandshake`; fail-fast on `RevertToSelf()` failure; use `SYNCHRONIZE` + `WaitForSingleObject(0)` in `ClientAuthentication`.

## 4. Production Service Surface, Raw NTFS/USN & Protocol/Diagnostic Hardening (Owner Decisions #3 & #5; FF-P2-01..03, FF-P3-01)

- [x] 4.1 Gate `--run-candidate-matrix` out of production `Release` `FastFilesIndexSvc` (`src/indexsvc/src/Main.cpp`) and exclude unsupported `ReFS` from `EnumerateFixedNtfsVolumes()` while re-verifying `DRIVE_FIXED` + `NTFS` in `ResolveVolumeIdToDriveLetter()`.
- [x] 4.2 Harden `VolumeScanner.cpp`, `UsnJournalReader.cpp`, and `NtfsObserve.cpp`: validate `recordBytesReturned`, cap `BytesPerFileRecordSegment` (`<= 64 KiB`), check 16-bit MFT `SequenceNumber`, wrap `UsnJournalReader` handle in `ScopedVolumeHandle`, poll `shouldStop` & flush at `kBatchSize` inside inner journal loop, call `CancelIoEx` on failed `JournalResumeInvalid` writes, and use `DecodeUsnRecord` in `VolumeScanner.cpp`.
- [x] 4.3 Define `kUsnFieldMaskV2` vs `kUsnFieldMaskV3`; reject bit 7 in `ParseUsnDeltaV2Batch`; strip bit 7 in `UpgradeUsnDeltaV2` and `DowngradeUsnDeltaV3`; tighten `ParseSnapshot`, `ParseIndexedSearchResponse{,V2}`, `SerializeBatch`, and aligned `std::memcpy` UTF-16 reads.
- [x] 4.4 Fix `Diagnostics.cpp` (`ParseLogLine`, `ExportDiagnosticBundle`) to redact full space-containing paths, export valid UTF-8, and bound log read size; add regression tests in `ffprotocol_diagnostics_tests`.
- [x] 4.5 Add ASan-ready fuzz/adversarial test coverage for `MftParser`, `UsnRecordParser`, `PackageTrust::ParseManifestBytes`, and `SettingsJsonReader`.

## 5. Qualification & Verification

- [x] 5.1 Run focused suites (`ffprotocol_*`, `ffipc_*`, `ffmftparser_tests`, `ffusnrecord_tests`, `ffvolumescanner_terminal_tests`, `ffcommand_surface_tests`, `ffsetup_*`) plus full Debug, `release-test`, `/analyze`, and ASan builds; verify zero regressions and zero host service/trust-store mutation.
