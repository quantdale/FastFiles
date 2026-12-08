## ADDED Requirements

### Requirement: Elevated installer scratch and recursive cleanup enforce admin ownership and reparse safety

`CreateVerifiedScratchDirectory` MUST create or verify its parent and per-run GUID directories with explicit admin-only `SECURITY_ATTRIBUTES` and verified admin/SYSTEM ownership (rejecting reparse points and untrusted inheritable ACEs). `DeleteKnownTree` MUST verify root ownership/ACL and delete without path-swap TOCTOU.

#### Scenario: Pre-created user-writable InstallScratch is rejected or locked before staging
- **WHEN** a non-admin pre-creates `%ProgramData%\FastFiles\InstallScratch` with inheritable user Full Control
- **THEN** `CreateVerifiedScratchDirectory` refuses to stage into a user-writable directory and `DeleteKnownTree` refuses to traverse junctions

### Requirement: Upgrade backup, fresh-start verification, and rollback operate atomically without wedging

`BackupServiceState` MUST place backed-up package files in `Backup\payload\` separate from `Backup\install-state.txt` so `RestoreServiceState` passes `HasExactPackageDirectoryInventory`. `VerifyServiceStartedFresh` MUST read the hardened machine-scope `LocalSystem` startup-token log as UTF-8 and fail closed if absent. Successful rollback and pre-stage aborts MUST remove `Backup/`, self-upgrade `.old` files MUST use POSIX/deferred deletion, and the install mutex MUST be `Global\FastFiles.Install.Mutex` with an admin-only DACL.

#### Scenario: Failed upgrade cleanly rolls back and allows subsequent upgrades
- **WHEN** an upgrade fails service fresh-start verification with `install-state.txt` present
- **THEN** `RestoreServiceState` validates `Backup\payload\`, restores the prior signed binaries, removes `Backup/`, and leaves the installation ready for future upgrades

### Requirement: Installer hardens DLL search order, process termination, and locale-independent task registration

`FastFilesSetup` MUST call `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)` at `wmain()` entry, resolve Program Files via `SHGetKnownFolderPath(FOLDERID_ProgramFiles)`, register the logon task using well-known SID `S-1-5-32-545`, and hold verified image-path process handles in `StopRunningClientProcesses`.

#### Scenario: Non-English Windows and Downloads-folder launch succeed safely
- **WHEN** `FastFilesSetup.exe` launches from a user-writable directory on a non-English Windows locale
- **THEN** System32-only DLL search order is active before WinTrust/COM calls and scheduled task registration succeeds via `S-1-5-32-545`
