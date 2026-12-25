## 1. Static CRT (`/MT`), Linker Hardening & SQLite Compile Hardening (Owner Decision #2; FF-P1-04, FF-P1-29, FF-P2-31)

- [x] 1.1 Configure `CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:DebugDLL>"` and `/DEPENDENTLOADFLAG:0x800` in `CMakeLists.txt`; add `/guard:cf`, `SQLITE_DQS=0`, and `SQLITE_TRUSTED_SCHEMA=0` to `third_party/sqlite/CMakeLists.txt`.
- [x] 1.2 Build `release-test` and verify via `dumpbin /DEPENDENTS` that all 4 executables have zero `MSVCP140`/`VCRUNTIME140` imports, `sqlite3.c.obj` compiles with `/guard:cf`, and all 147+ CTest targets pass (document fallback to `/MD` + VC++ Redistributable if any incompatibility is found).

## 2. Desktop Packaging Polish (`WIN32` Engine, Icon, Shortcuts & Manifests) (FF-P2-29, FF-P2-30, FF-P3-04)

- [x] 2.1 Switch `FastFilesEngine` to `WIN32` subsystem in `src/engine/CMakeLists.txt` and pass `CREATE_NO_WINDOW` in `src/ui/src/EngineClient.cpp`; verify via `dumpbin /HEADERS` (`Windows GUI`).
- [x] 2.2 Add multi-resolution `src/ui/src/FastFiles.ico`, embed in `FastFiles.rc` and `FastFilesSetup`, bind `hIcon`/`hIconSm` in `WindowShell::Initialize`, create/remove Start Menu `.lnk` and populate `DisplayIcon`/`NoModify`/`NoRepair`/`EstimatedSize` in `InstallSteps.cpp`.
- [x] 2.3 Add `<compatibility>` (Win10/11 GUID) and `<trustInfo>` (`asInvoker`) to `FastFiles.manifest`, embed shared `<compatibility>` + `asInvoker` + `<longPathAware>true</longPathAware>` manifests in `FastFilesEngine`, `FastFilesIndexSvc`, and `FastFilesSetup`, and fix `VS_FF_SPECIALBUILD`/`VS_FF_DEBUG`/`LegalCopyright` in `cmake/FastFilesVersion.rc.in`.

## 3. Fail-Closed Release Tooling & Expanded CI ASan / Contract Coverage (FF-P1-30, FF-P1-31, FF-P1-34, FF-P2-31, FF-P3-05)

- [x] 3.1 Fix `verify/release/privileged-release.ps1` rollup so `REQUIRED-BUT-UNAVAILABLE` never returns `PASS`/exit `0`, implement real journal-open evidence checking in `Wait-ForJournalEvidence`, and add unit tests in `Test-ReleaseTooling.ps1`.
- [x] 3.2 Expand the shared ASan target list across `.github/workflows/ci.yml`, `verify/Invoke-CiParity.ps1`, and `verify/release/ReleaseReadinessCompose.psm1` (including `ffmftparser_tests`, `ffusnrecord_tests`, `ffprotocol_tests`, `ffsetup_package_trust_tests`, `ffsetup_pipe_access_tests`, `ffindexstore_store_projection_model_tests`, `ffengine_snapshot_publisher_tests`, `ffengine_index_pipeline_tests`, and Change 1 fuzzers), and add `/fsanitize=address` to `CMAKE_C_FLAGS` in `CMakePresets.json`.
- [x] 3.3 Register non-mutating `verify/certification/tests/*` and `verify/release/tests/Test-ReleaseTooling.ps1` in CI/CTest.
- [x] 3.4 Diagnose and fix the live `release-test` CTest baseline failure in `ffverify_process_reaper_ps_tests` (`FF-P1-34`: `identity recorded from a normalized extended-length path verifies against the live process`) without weakening identity predicates, and verify 30/30 PASS in isolated worktrees.

## 4. Frontier Sync, Helper Script Cleanup & OpenSpec Lifecycle Convergence (FF-P2-31, FF-P3-06, FF-P3-07)

- [x] 4.1 Synchronize `verify/certification/external-frontier.json` with `openspec/lifecycle.json` (removing mojibake, completed-change entries, and owner-excluded VM tasks) and update `Test-ExternalFrontierInventory.ps1` to validate lifecycle parity.
- [x] 4.2 Fix `tools/development/build_and_deploy.ps1` (abort on CTest failure, remove `git add -A`), delete dead `verify/phase8env.ps1`, wire `-Include*` switches in `Invoke-ExternalCertification.ps1`, fix `[version]` sort in `Toolchain.psm1`, and fix comment typo in `check_diagnostic_policy.ps1`.
- [x] 4.3 Reconcile `openspec/lifecycle.json` (account for and close all 4 remaining unchecked tasks `4.11`, `4.1`, `4.2`, `4.3` in `original-vision-journey-recovery/tasks.md` once Change 2/4/6 acceptance receipts pass; transition `legacy-protocol-correctness-and-raw-volume-cancellation-closure` to `external-evidence-only` retaining task `5.4` per Owner Decision #5) and compact `docs/agent/WORKSTATE.md`. — *Verified (`2026-12-25`): `original-vision-journey-recovery` tasks `4.11`/`4.1`/`4.2`/`4.3` closed after native E2E receipts (`apply-all` 7/7, `multi-recycle-undo` 2/2, `drag-in-from-explorer` PASS), `legacy-protocol-correctness-and-raw-volume-cancellation-closure` in `external-evidence-only` retaining `5.4`, and active campaign changes transitioned to `completed` in `openspec/lifecycle.json`.*

## 5. Qualification & Verification

- [x] 5.1 Run full Debug + `release-test` + `/analyze` + expanded `asan` + `unsigned-release-candidate-qualification` + `Test-ProjectStatus.ps1` + `check_doc_drift.ps1` + `openspec validate --all --strict`. — *Verified (`2026-12-25`): Debug (156/156), `release-test` (156/156), `/analyze` (0 warnings), expanded `asan` (14/14), `Test-ReleaseCandidate.ps1` (`unsigned-release-candidate-qualification`), `Test-ProjectStatus.ps1`, `check_doc_drift.ps1`, and `openspec validate --all --strict` (74/74) all PASS.*
