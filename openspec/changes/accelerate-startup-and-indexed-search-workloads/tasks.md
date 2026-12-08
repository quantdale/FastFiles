## 1. Benchmark Statistical Upgrade & Profiling Baseline

- [ ] 1.1 Extend `ffengine_bench_large_index_scalability`, `ffengine_bench_secondary_filename_index`, and `ffindexstore_bench_store_open` to support configurable warm repetitions (`>= 20`) and emit `n`, `min`, `p50`, `p95`, `p99`, `max`, and `stddev` plus per-process resource snapshots.
- [ ] 1.2 Capture clean before-optimization `release-test` profiles on the `i5-13500HX` host for `Store::Open`, 10K/100K/1M indexed search (selective, multi-term, literal+ext, broad, hybrid hot+cold), `Projection` memory decomposition, and bounded snapshot export; record Go/No-Go justification for each optimization slice below.

## 2. Startup Open Acceleration (Gated by 1.2 Profile)

- [ ] 2.1 Switch routine `Store::Open` integrity check to `PRAGMA quick_check` (retaining full `PRAGMA integrity_check` for explicit diagnostics/repair and keeping corrupt-vs-inconclusive tests green).
- [ ] 2.2 Cache `HostFoldSignature()` in `entry_name_index_meta` keyed by Windows OS build (`major.minor.build.UBR`); add unit tests proving unchanged-build fast path and altered-build automatic recomputation.

## 3. Multi-Term / Filter / Hybrid Trigram Acceleration & Memory Efficiency (Gated by 1.2 Profile)

- [ ] 3.1 Extend trigram candidate generation in `Query.cpp`/`IndexPipeline.cpp` to multi-term queries, literal+filter queries (`report ext:pdf`, `report size:>10mb`), and per-resident-volume acceleration when other volumes are cold; add differential canonical-parity tests across all query classes.
- [ ] 3.2 Replace `NamePool`'s `std::unordered_map<uint64_t, std::vector<NameId>>` with an open-addressed table (updating `EstimatedMemoryBytes()`) if 1.2 confirms material overhead; remove duplicate parent-chain walks in `ExportDirectorySnapshotBoundedPooled`.

## 4. Before/After Qualification

- [ ] 4.1 Run comparable after-optimization `release-test` benchmarks (`>= 20` warm repetitions) + per-process UI/Engine/Service resource measurements; publish updated `docs/benchmarks/` report verifying all `MASTER_PLAN.md` §6.2 budgets with zero semantic regressions across `ffindexstore_*`, `ffsearch_*`, and `ffengine_*`.
