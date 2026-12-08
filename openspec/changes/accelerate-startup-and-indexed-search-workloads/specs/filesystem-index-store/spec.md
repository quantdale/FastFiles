## ADDED Requirements

### Requirement: Routine Store::Open avoids full FTS5 B-tree scans and redundant 8.1M ordinal sweeps on unchanged OS builds

Routine `Store::Open` MUST preserve corruption-vs-inconclusive fail-closed detection while avoiding full FTS5 shadow-table scans via `PRAGMA quick_check`, and MUST cache `HostFoldSignature()` keyed by exact Windows OS build (`major.minor.build.UBR`) so fresh engine launches on an unchanged OS skip the 8.1M `CompareStringOrdinal` sweep while recomputing immediately after any OS update.

#### Scenario: Fresh engine process on unchanged OS build opens rapidly while OS build change triggers recomputation
- **WHEN** `Store::Open` opens a valid v3 database in a fresh process on the same Windows build, and subsequently opens with an altered stored OS build version
- **THEN** the unchanged-build open skips the 8.1M sweep with identical fold-readiness guarantees, and the altered-build open recomputes and verifies `HostFoldSignature()` automatically
