## ADDED Requirements

### Requirement: Service diagnostics and crash-dump directories resist pre-creation and reparse hijacks

`FastFilesIndexSvc` MUST create and verify `%ProgramData%\FastFiles`, `Logs`, and `CrashDumps` using handle-based reparse-point rejection, explicit admin-only `SECURITY_ATTRIBUTES`, and owner verification/reset (`OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION`) before writing logs or configuring WER `LocalDumps`. `service.log` MUST be opened with `FILE_FLAG_OPEN_REPARSE_POINT` and confined to the verified `Logs` handle.

#### Scenario: Pre-created junction under ProgramData is rejected fail-closed
- **WHEN** an unprivileged user pre-creates `%ProgramData%\FastFiles` or its `Logs`/`CrashDumps` child as an NTFS junction or with non-admin ownership
- **THEN** `EnsureAdminOnlyLogDirectory`, `WriteServiceLifecycleLog`, and `HardenCrashDumpHandling` MUST NOT follow the junction, MUST NOT apply DACLs to a redirected target, and MUST refuse to write under untrusted ownership

### Requirement: PipeListener bounds concurrent connections and isolates exceptions

`PipeListener` MUST enforce a configurable maximum concurrent connection limit before spawning handler threads and MUST catch exceptions from thread creation, tracking container growth, and `onConnect_` callbacks without invoking `std::terminate()`.

#### Scenario: Connection flood or throwing callback does not terminate LocalSystem service
- **WHEN** clients exceed the configured concurrency cap or `onConnect_` throws an exception
- **THEN** excess connections are closed cleanly without spawning threads, handle/cancellation resources are released, and `PipeListener` continues serving valid connections

### Requirement: PipeFraming never returns clean Timeout after consuming or quarantining bytes

`PipeFraming::CollectCancelledOperation` MUST inspect `GetOverlappedResult` after `CancelIoEx` completes; if any bytes were transferred from the pipe or the IRP was quarantined, the read MUST NOT return `FrameReadStatus::Timeout`.

#### Scenario: Peer writes concurrently with read deadline expiry
- **WHEN** a peer delivers frame bytes during the window between `WAIT_TIMEOUT` and `CancelIoEx`
- **THEN** the reader either returns the intact frame or reports `FrameReadStatus::Disconnected`, never silently discarding consumed bytes and shifting subsequent frame headers

### Requirement: Silent streaming connections still revalidate peers on the 20-second cadence

`ServiceConnection::RunCtrlConnection` MUST wake at `min(idleDeadline, lastRevalidated + kRevalidationInterval)` to execute `RevalidateClient` even when the client sends no inbound frames, and `PerformHandshake` MUST honor `shutdownEvent`.

#### Scenario: Revoked or terminated client streaming without inbound frames is disconnected promptly
- **WHEN** a connected client sends no inbound frames while receiving scan or journal batches and fails `RevalidateClient` (or process exits with code `259`)
- **THEN** the service disconnects within one `kRevalidationInterval` (20s) rather than waiting for the 300s idle timeout

### Requirement: Production Release service excludes diagnostic matrix mode and unsupported ReFS enumeration

Production `Release` builds of `FastFilesIndexSvc` MUST NOT expose `--run-candidate-matrix`. `EnumerateFixedNtfsVolumes()` MUST exclude unsupported `ReFS` volumes (allowing degraded browsing fallback), and `ResolveVolumeIdToDriveLetter()` MUST re-verify `DRIVE_FIXED` + `NTFS` before opening a raw volume handle.

#### Scenario: Production Release rejects candidate-matrix CLI flag and excludes ReFS
- **WHEN** a production `Release` `FastFilesIndexSvc` is invoked with `--run-candidate-matrix` or encounters a fixed ReFS volume
- **THEN** `--run-candidate-matrix` is rejected and ReFS volumes are excluded from privileged MFT/USN volume enumeration while remaining browsable in degraded mode

### Requirement: Raw NTFS/USN scanning validates output lengths, record sizes, MFT sequence numbers, and handle lifetimes

`VolumeScanner` and `UsnJournalReader` MUST verify `recordBytesReturned` before reading `NTFS_FILE_RECORD_OUTPUT_BUFFER`, cap `BytesPerFileRecordSegment` (`<= 64 KiB`), verify the 16-bit MFT `SequenceNumber` when `(frn >> 48) != 0`, own volume handles via RAII `ScopedVolumeHandle`, poll `shouldStop` inside the inner journal loop, and cancel pipe I/O on failed `JournalResumeInvalid` writes.

#### Scenario: MFT slot reuse with mismatched sequence number does not mis-enrich a USN record
- **WHEN** `TryReenrichFromMft` fetches an MFT record whose 16-bit sequence number differs from the USN FRN's upper 16 bits
- **THEN** the stale MFT metadata MUST be rejected and the USN record falls back to USN-provided fields without corrupting metadata
