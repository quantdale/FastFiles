## Context

FastFiles's read plane already achieves sub-millisecond warm selective search for single >=3-char ASCII literals on 1M resident entries when all volumes are hot, but real-world startup (`Store::Open`) and real-world queries (`report ext:pdf`, `foo bar`, mixed hot+cold volumes) pay avoidable linear/startup costs.

## Decisions

### D1 — Profile-before-optimize discipline and statistical methodology
- **Why:** Optimization without comparable before/after profiling risks adding complexity without user-visible benefit, and 5 warm runs cannot produce defensible `p95`/`p99` tail metrics.
- **Design:**
  - Collect fresh `release-test` (`RelWithDebInfo`) baselines on the verified `i5-13500HX` NVMe host with `>= 20` warm repetitions after explicit warmup, reporting `n`, `min`, `p50`, `p95`, `p99`, `max`, `stddev`, and per-process UI/Engine/Service CPU & memory separately.
  - Distinguish (a) engine query execution time, (b) first-visible result delivery, and (c) full end-to-end UI rendering/interaction latency.
  - Retain each candidate optimization (D2–D4) ONLY if measured profiling confirms a material bottleneck and before/after benchmarks demonstrate improvement without correctness, memory, or complexity regressions.

### D2 — Startup open acceleration (`PRAGMA quick_check` + OS-build-keyed `HostFoldSignature` cache)
- **Why:** Full `PRAGMA integrity_check` scans every FTS5 shadow B-tree on every open, and `HostFoldSignature()` executes ~8.1M `CompareStringOrdinal` calls per fresh engine process even when the Windows OS build has not changed.
- **Design:**
  - Use `PRAGMA quick_check` during routine `Store::Open` (preserving full `PRAGMA integrity_check` for explicit diagnostics/repair and preserving `SQLITE_CORRUPT`/`SQLITE_NOTADB` vs inconclusive distinction).
  - Store the OS build fingerprint (`RtlGetVersion` major.minor.build.UBR) alongside the verified `HostFoldSignature` in `entry_name_index_meta`; skip recomputing the 8.1M ordinal sweep when the OS build fingerprint matches, and recompute automatically whenever the OS build changes or metadata is absent.

### D3 — Expanded trigram candidate generation with canonical parity authority
- **Why:** Any multi-term query, literal+filter query, or single evicted volume currently disables trigram acceleration across all hot volumes.
- **Design:**
  - Extract eligible >=3-char ASCII literal terms from multi-term and literal+filter queries to generate a bounded candidate set (intersecting term posting lists), then verify every candidate through the unchanged canonical `ffsearch::Query::MatchesView` matcher.
  - Apply trigram lookup per resident volume independently even when another volume is cold (streaming only the cold volume(s) from SQLite).
  - Preserve exact canonical ordering, 4,096 top-N cap, cancellation checkpoints, and fallback whenever candidate count exceeds threshold or the accelerator is invalid.

### D4 — `NamePool` open-addressed hash table & single-walk bounded snapshot export
- **Why:** `std::unordered_map<uint64_t, std::vector<NameId>>` adds ~64–96 B/unique name of allocator/node overhead, and `ExportDirectorySnapshotBoundedPooled` walks parent chains twice per directory.
- **Design:**
  - If `ffindexstore_bench_projection_memory` profiling confirms material `NamePool` overhead, replace the map-of-vectors with an open-addressed `NameId` table and account for its exact capacity in `EstimatedMemoryBytes()`.
  - In `ExportDirectorySnapshotBoundedPooled`, construct relative directory paths in a single parent walk and bound work to `maxDirectories` + actively observed directories.

## Non-goals

No SQLite schema redesign that breaks backward migration, no multi-threaded query fan-out unless profiling proves single-thread scan remains above budget after D3, and no relaxation of exact canonical parity.
