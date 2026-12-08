## Context

FastFiles ships four x64 native executables (`FastFiles.exe`, `FastFilesEngine.exe`, `FastFilesIndexSvc.exe`, `FastFilesSetup.exe`) in a deterministic ZIP archive and self-installing native EXE. Phase A verified that all four binaries dynamically link the MSVC CRT (`/MD`), `privileged-release.ps1` can falsely report `PASS`, CI ASan skips the untrusted NTFS parsers, and desktop packaging polish (`.ico`, Start Menu shortcut, `WIN32` engine subsystem, complete manifests) is incomplete.

## Decisions

### D1 — Static MSVC CRT (`/MT`) for Release and `release-test` (Owner Decision #2)
- **Why:** On a clean Windows 10/11 host without the VC++ 2015–2022 Redistributable, dynamic `/MD` causes `FastFilesSetup.exe` and `FastFiles.exe` to fail immediately with `STATUS_DLL_NOT_FOUND`. Static `/MT` also eliminates non-system CRT DLL search-order exposure for elevated `FastFilesSetup.exe` and `LocalSystem` `FastFilesIndexSvc.exe`.
- **Feasibility & ABI/Ownership Analysis:**
  - **Dependency inventory:** Verified via `CMakeLists.txt` that 100% of first-party libraries (`ffprotocol`, `ffipc`, `ffindexstore`, `ffsearch`, `ffsetup`, `ffmftparser`, `ffusnparser`, `ffindexsvcprobes`, `ffntfsobserve`) and vendored `sqlite3` are `STATIC` libraries—zero custom DLLs exist.
  - **Cross-module resource ownership:** Every boundary with Windows OS DLLs (`ole32`, `shell32`, `d2d1`, `dwrite`, `wintrust`, `advapi32`, `taskschd`) uses explicit Win32/COM allocators (`CoTaskMemFree`, `LocalFree`, `HeapFree`, `IUnknown::Release`), never freeing CRT `malloc`/`new` pointers across DLL boundaries.
  - **ASan compatibility:** MSVC AddressSanitizer in `asan` preset requires `/MDd` (Debug dynamic CRT); therefore `CMAKE_MSVC_RUNTIME_LIBRARY` MUST be `"MultiThreaded$<$<CONFIG:Debug>:DebugDLL>"` so Release/`RelWithDebInfo`/`MinSizeRel` link `/MT` while Debug and `asan` remain `/MDd`.
  - **Servicing & security trade-off:** Static `/MT` shifts CRT security updates from Windows Update / VC++ Redistributable to FastFiles binary updates and adds ~150–300 KB per executable; this is standard and preferable for a self-contained native Windows utility and installer.
  - **Fallback gate:** If any Windows SDK/MSVC library conflict or unexpected incompatibility emerges during Change 6 qualification, revert to `/MD`, add explicit VC++ Redistributable to `dependency-inventory.json`, `CleanHostKit.README.md`, and `RELEASE_NOTES_TEMPLATE.md`, and add a preflight check + redistributable chaining in `FastFilesSetup.exe` after returning to the owner for decision.

### D2 — Fail-closed `privileged-release.ps1`, expanded ASan, and SQLite compile hardening
- **Why:** `privileged-release.ps1:227` rolls up `REQUIRED-BUT-UNAVAILABLE` to `PASS` (exit 0) and `Wait-ForJournalEvidence` never passes; CI ASan covers only 4 targets and omits `sqlite3.c`; `third_party/sqlite` compiles before root `/guard:cf`.
- **Design:**
  - Update `privileged-release.ps1` to fail closed on `REQUIRED-BUT-UNAVAILABLE` (exit 2) and inspect real `FastFilesIndexSvc` journal-open diagnostics in `Wait-ForJournalEvidence`.
  - Expand the shared ASan target list across `ci.yml`, `Invoke-CiParity.ps1`, and `ReleaseReadinessCompose.psm1` to include `ffmftparser_tests`, `ffusnrecord_tests`, `ffprotocol_tests`, `ffsetup_package_trust_tests`, `ffsetup_pipe_access_tests`, `ffindexstore_projection_tests`, `ffindexstore_flat_hash_map_tests`, `ffindexstore_store_projection_model_tests`, `ffengine_snapshot_publisher_tests`, and `ffengine_index_pipeline_tests` (plus new Change 1 fuzzers), and add `/fsanitize=address` to `CMAKE_C_FLAGS` in `CMakePresets.json`.
  - Add `/guard:cf`, `SQLITE_DQS=0`, and `SQLITE_TRUSTED_SCHEMA=0` to `third_party/sqlite/CMakeLists.txt`, and `/DEPENDENTLOADFLAG:0x800` to root `CMakeLists.txt`.

### D3 — Desktop packaging polish (`WIN32` engine, `.ico`, Start Menu, manifests)
- **Why:** `FastFilesEngine.exe` (`Windows CUI`) spawned without `CREATE_NO_WINDOW` flashes console windows; missing `.ico`, Start Menu shortcut, Uninstall fields, and `<compatibility>`/`longPathAware` manifests degrade user trust and long-path support.
- **Design:**
  - Build `FastFilesEngine` with `WIN32` subsystem (`/ENTRY:wmainCRTStartup /SUBSYSTEM:WINDOWS`) and pass `CREATE_NO_WINDOW` in `EngineClient.cpp`.
  - Add multi-resolution `src/ui/src/FastFiles.ico` (`16/24/32/48/64/256px`), embed in `FastFiles.rc` and `FastFilesSetup`, bind `hIcon`/`hIconSm` in `WindowShell::Initialize`, create/remove Start Menu `.lnk` in `InstallSteps.cpp`, and populate `DisplayIcon`, `NoModify=1`, `NoRepair=1`, and `EstimatedSize` in `RegisterUninstallMetadata`.
  - Add `<compatibility>` (Win10/11 GUID) and `<trustInfo>` (`asInvoker`) to `FastFiles.manifest`, and embed a shared `<compatibility>` + `asInvoker` + `<longPathAware>true</longPathAware>` manifest in `FastFilesEngine`, `FastFilesIndexSvc`, and `FastFilesSetup`.
  - Fix `cmake/FastFilesVersion.rc.in` (`VS_FF_SPECIALBUILD`, `VS_FF_DEBUG`, `LegalCopyright`).

### D4 — Verification suite registration, frontier synchronization, and lifecycle convergence
- **Why:** `verify/certification/tests/*` and `Test-ReleaseTooling.ps1` are unregistered; `external-frontier.json` is stale (2026-09-04) with mojibake and owner-excluded VM tasks; helper scripts (`build_and_deploy.ps1`, `phase8env.ps1`, `Invoke-ExternalCertification.ps1`) contain safety bugs or dead code.
- **Design:**
  - Register non-mutating `verify/certification/tests/*` and `Test-ReleaseTooling.ps1` in CI/CTest.
  - Synchronize `verify/certification/external-frontier.json` mechanically with `openspec/lifecycle.json` (eliminating mojibake, completed-change ghost entries, and owner-excluded VM-provider entries) and update `Test-ExternalFrontierInventory.ps1` to validate parity rather than a magic count of `25`.
  - Fix `build_and_deploy.ps1` (abort on CTest failure, remove `git add -A`) or retire it; delete dead `verify/phase8env.ps1`; wire `-Include*` switches in `Invoke-ExternalCertification.ps1`; fix `[version]` sort in `Toolchain.psm1` and comment typo in `check_diagnostic_policy.ps1`.
  - Close `original-vision-journey-recovery` once Change 2 task `4.11` & native acceptance pass; transition `legacy-protocol-correctness-and-raw-volume-cancellation-closure` to `external-evidence-only` (preserving task `5.4` unchecked per Owner Decision #5); compact `docs/agent/WORKSTATE.md`.

## Non-goals

No production signing, no elevated clean-host execution without separate owner authorization, no ARM64 port, and no MSI/MSIX rewrite in this wave.
