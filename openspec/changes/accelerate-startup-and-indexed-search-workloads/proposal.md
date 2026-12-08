# Accelerate startup open and indexed-search workloads with evidence-backed profiling

## Why

The 2026-12-08 Phase A audit on baseline `c103dae0bce5d1658c46160247fabdd10b47c6fd` identified four concrete, code-level performance bottlenecks in `ffindexstore`, `ffsearch`, and `FastFilesEngine`, alongside a stale benchmark record (`docs/benchmarks/` dates to 2026-08-24 on an AMD Ryzen 5 7535HS with `min`/`p50`/`p90`/`max` only—no `p95`/`p99` and no fresh `i5-13500HX` measurements):
1. `Store::Open` runs full `PRAGMA integrity_check` over every B-tree and FTS5 shadow table on every startup, and `HostFoldSignature()` executes ~8.1M `CompareStringOrdinal` calls synchronously on the first `Store::Open` of every fresh engine process.
2. UTF-16 trigram acceleration (`Query.cpp:748-759`, `IndexPipeline.cpp:1603-1604`) is bypassed for all multi-term queries (`foo bar`), literal+filter queries (`report ext:pdf`, `report size:>10mb`), globs, and whenever *any single* volume is cold—forcing full $O(N)$ linear scans across all resident volumes.
3. `NamePool` stores `std::unordered_map<uint64_t, std::vector<NameId>>`, incurring per-unique-name heap node + vector overhead (~64–96 B/name, largely unmodeled in `EstimatedMemoryBytes()`).
4. `ExportDirectorySnapshotBoundedPooled` (`IndexPipeline.cpp:1213-1259`) scans all entries and walks parent chains twice per directory (`ReconstructPath` + `StripVolumeRootName`) even when `maxDirectories = 4096`.

Per Section 5 of the Gate A Amendment, every optimization in this change is gated on **profiling first**: fresh `i5-13500HX` baseline measurements (with `>= 20` warm repetitions for `p50`/`p95`/`p99`, per-process UI/Engine/Service resource separation, and separation of engine query time vs first-visible vs end-to-end latency) determine which candidate optimizations justify their complexity and regression risk.

## What Changes

- Upgrade benchmark harnesses to emit statistically valid `n`, `min`, `p50`, `p95`, `p99`, `max`, and `stddev` across `>= 20` warm repetitions, recording exact build type, hardware, OS, cache state, warmup, and per-process UI/Engine/Service CPU & memory.
- Profile `Store::Open` via `ffindexstore_bench_store_open` and, where justified by measured startup share, switch routine startup integrity checks from full `PRAGMA integrity_check` to `PRAGMA quick_check` (retaining full `integrity_check` for explicit diagnostics/recovery) and cache `HostFoldSignature()` per Windows OS build version in `entry_name_index_meta` (recomputing automatically on OS version change).
- Profile indexed search query classes (`selective`, `multi-term`, `literal+ext`, `literal+size`, `hybrid hot+cold`) and, where justified, extend UTF-16 trigram candidate generation to multi-term / literal+filter queries and per-resident-volume acceleration (always verified through the canonical matcher for exact semantic parity).
- Profile `NamePool` memory and `ExportDirectorySnapshotBoundedPooled` latency; replace `NamePool`'s `unordered_map<uint64_t, vector<NameId>>` with an open-addressed table and eliminate duplicate parent-chain walks if measured benefit justifies complexity.

## Impact

- **Affected capabilities:** `filesystem-index-store`, `indexed-read-plane`, `search-query-engine`.
- **Owned files (Wave 3A):** `src/indexstore/{Store,NamePool,Projection}.*`, `src/engine/src/IndexPipeline.cpp`, `src/search/`, `tests/*/bench_*.cpp`, and `docs/benchmarks/`.
- **Dependencies:** Depends on Change 3 (`harden-engine-memory-concurrency-and-search-correctness`).
- **Non-goals:** Zero weakening of canonical search parity, zero weakening of corruption detection (`SQLITE_CORRUPT`/`SQLITE_NOTADB` fail-closed contract), zero speculative micro-optimizations unsupported by profiling data, and no wall-clock latency assertions added to CTest.
