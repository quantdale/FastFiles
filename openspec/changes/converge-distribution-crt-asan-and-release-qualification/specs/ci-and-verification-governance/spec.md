## ADDED Requirements

### Requirement: Release qualification scripts fail closed on REQUIRED-BUT-UNAVAILABLE and CI runs expanded ASan and contract suites

`verify/release/privileged-release.ps1` MUST NOT roll up `REQUIRED-BUT-UNAVAILABLE` sub-checks to `PASS` / exit `0`, and `Wait-ForJournalEvidence` MUST evaluate actual journal-open diagnostics. CI `asan`, `Invoke-CiParity.ps1`, and `ReleaseReadinessCompose.psm1` MUST run the expanded security/parser/store/engine ASan suite with `sqlite3.c` instrumented (`CMAKE_C_FLAGS`). `verify/certification/external-frontier.json` MUST match `openspec/lifecycle.json` external overrides with zero mojibake.

#### Scenario: Missing journal evidence never produces a PASS exit code and expanded ASan passes
- **WHEN** `privileged-release.ps1` receives a `REQUIRED-BUT-UNAVAILABLE` sub-check or CI runs the `asan` job
- **THEN** `privileged-release.ps1` returns non-zero (`REQUIRED-BUT-UNAVAILABLE`) and CI executes all expanded C++ and C (`sqlite3.c`) ASan targets cleanly
