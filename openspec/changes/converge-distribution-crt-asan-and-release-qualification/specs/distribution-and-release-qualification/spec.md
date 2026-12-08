## ADDED Requirements

### Requirement: Shipped Release and release-test executables have zero external MSVC CRT DLL dependencies and complete desktop metadata

All four shipped executables (`FastFiles.exe`, `FastFilesEngine.exe`, `FastFilesIndexSvc.exe`, `FastFilesSetup.exe`) in `Release` and `release-test` configurations MUST link statically against the MSVC CRT (`/MT`, verified by `dumpbin /DEPENDENTS` showing zero `MSVCP140`/`VCRUNTIME140` imports), link with `/DEPENDENTLOADFLAG:0x800`, embed `<compatibility>` (Windows 10/11), `asInvoker`, and `<longPathAware>true</longPathAware>` manifests, and compile vendored `sqlite3` with `/guard:cf`, `SQLITE_DQS=0`, and `SQLITE_TRUSTED_SCHEMA=0`. `FastFilesEngine.exe` MUST use the `Windows GUI` subsystem (`WIN32`) and `EngineClient` MUST pass `CREATE_NO_WINDOW`. `FastFiles.exe` and `FastFilesSetup.exe` MUST embed a multi-resolution `.ico` and `FastFilesSetup.exe` MUST manage a Start Menu shortcut and complete Uninstall registry metadata.

#### Scenario: Release-test binaries pass PE dependency, subsystem, manifest, and icon verification
- **WHEN** `release-test` builds all four executables and `dumpbin` / `mt.exe` inspect them
- **THEN** zero `MSVCP140`/`VCRUNTIME140` imports exist, `FastFilesEngine.exe` reports `Windows GUI` subsystem, all four embed `longPathAware` and Win10/11 `<compatibility>`, and `FastFiles.exe` embeds a valid icon group
