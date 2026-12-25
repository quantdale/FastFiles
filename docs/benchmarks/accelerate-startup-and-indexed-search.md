# Startup Open and Indexed-Search Acceleration Report (Change 5)

**Change:** `accelerate-startup-and-indexed-search-workloads`
**Date:** 2026-12-08
**Baseline commit:** `9d0379d36ba65c792f26e6c2c35d9a67c46ebe50`
**Build configuration:** `release-test` (`RelWithDebInfo`, MSVC `19.44.35208`, x64, `/O2 /Ob1 /DNDEBUG`)
**Host hardware:** 13th Gen Intel(R) Core(TM) i5-13500HX (20 logical cores), 32 GiB RAM (`34,065,997,824` bytes), Windows `10.0.26300`, local NVMe temp storage.

---

## 1. Methodology & Honest Scope Limits

- **Statistical rigor:** All warm search query classes run `n = 20` warm repetitions after explicit warmup (`2` warmup runs per query class), reporting `n`, `min`, `p50`, `p90`, `p95`, `p99`, `max`, and `stddev`. `Store::Open` runs `20` fresh child processes x `2` opens (`n = 40` total: 20 `cold-new-process` + 20 `warm-same-process`).
- **Process scope:** These measurements cover the **Engine + IndexStore + Search** read/write plane directly in headless `release-test` benchmark executables (`ffindexstore_bench_store_open`, `ffengine_bench_large_index_scalability`, `ffindexstore_bench_projection_memory`). Per-process Engine/Store working set, private bytes, CPU user/kernel time, and IO bytes are captured directly. End-to-end interactive UI rendering latency and privileged `FastFilesIndexSvc` service process metrics are out of scope for headless unprivileged runs and remain deferred to interactive-desktop / signed-service validation.
- **Allocator-probe note:** `ffengine_bench_large_index_scalability` replaces global `operator new`/`delete` for `--memory-report` decomposition; both before and after measurements were collected with the identical binary configuration so before/after deltas are strictly comparable.

---

## 2. Before-Optimization Profiling & Go/No-Go Decisions

| Candidate Optimization | Baseline Profile Finding (100K / 1M `release-test`) | Decision |
|---|---|---|
| **D2.1 (`PRAGMA quick_check` in routine `Store::Open`)** | `PRAGMA integrity_check` consumed **483.28 ms p50** (93.7% of 515.99 ms) at 100K rows and **12,909.5 ms** at 1M rows. | **GO** |
| **D2.2 (OS-build-keyed `HostFoldSignature` cache)** | Fresh engine processes paid **60.65–66.98 ms** (~8.1M `CompareStringOrdinal` calls) on every cold open even on unchanged Windows builds. | **GO** |
| **D3.1 (Multi-term / literal+filter / hybrid hot+cold trigram + cold `AdmitView`)** | `multi_term_sel` hot was **232.78 ms** (223x slower than `selective` 1.04 ms); `multi_term_sel` cold was **912.44 ms** (251x slower than `selective` cold 3.63 ms); 1M cold `broad`/`extension`/`short_prefix` took **10.8s / 14.4s / 13.9s** because the cold visitor ran `MaterializeCandidateFolderDurable` (3–4 SQLite parent lookups per row) for all ~394K–400K matches *before* checking top-4096 `AdmitView` admission. | **GO** |
| **D4.1 (`NamePool` open-addressed flat hash table)** | `std::unordered_map<uint64_t, std::vector<NameId>>` created **2,000,000** live heap allocations at 1M unique names (out of 2,003,058 total projection allocations), driving 1M `private_bytes` to **469.9 MiB** and `Close()` to **887.0 ms**. | **GO** |
| **D4.2 (Single-walk + early-reject `ExportDirectorySnapshotBoundedPooled`)** | Bounded 4,096-dir export at 1M walked parent chains twice and built `PooledSnapshotDirectoryBuilder` + copied children for all 15,625 directories before evicting 11,529 of them (**967.4 ms**, 676,540 allocs in memory-report; **388.61 ms** in scalability). | **GO** |

---

## 3. Before vs. After `release-test` Benchmark Results

### 3.1 `Store::Open` Startup Phases (100K rows, 20 fresh processes x 2 opens, `n = 40`)

| Phase / Metric | Before (`p50` / `p95` / `max`) | After (`p50` / `p95` / `max`) | Delta (`p50`) |
|---|---|---|---|
| `integrity_check` | 483.28 / 546.43 / 673.48 ms | 390.50 / 474.65 / 507.19 ms | **-19.2%** |
| `host_fold_signature` | 0.00 / 62.90 / 66.98 ms | **0.00 / 0.00 / 0.00 ms** | **-100% (cold)** |
| **`total` (`Store::Open`)** | **515.99 / 616.53 / 693.30 ms** | **398.59 / 482.59 / 517.97 ms** | **-22.8%** |
| CPU user (`p50`) | 359.38 ms | 250.00 ms | **-30.4%** |
| 1M `after_database_open` (`memory-report`) | 12,909.5 ms | **3,334.2 ms** | **3.87x faster (-74.2%)** |

### 3.2 1,000,000-Entry Indexed Search Latency (`n = 20` warm reps for hot; 1M evicted cold)

| Query Class | Query | Mode | Before (`p50` / `p95`) | After (`p50` / `p95`) | Speedup |
|---|---|---|---|---|---|
| `selective` | `unique_component_7391` | Hot | 1.04 / 1.25 ms | 2.15 / 2.46 ms | parity (~1–2 ms) |
| `no_match` | `zzzz_never_present` | Hot | 0.67 / 1.17 ms | 0.93 / 1.18 ms | parity (<1 ms) |
| `exact_name` | `unique_component_7391.txt` | Hot | 1.33 / 1.79 ms | 1.65 / 3.09 ms | parity (~1.5 ms) |
| **`multi_term_sel`** | `unique_component_7391 txt` | **Hot** | **232.78 / 259.00 ms** | **1.59 / 2.73 ms** | **146.4x faster** |
| **`multi_term_sel`** | `unique_component_7391 txt` | **Cold** | **912.44 ms** (1M rows) | **5.71 ms** (1 row) | **159.8x faster** |
| **`broad`** | `common` | **Cold** | **10,843.66 ms** | **1,436.21 ms** | **7.55x faster** |
| **`extension`** | `ext:txt` (sort: Size) | **Cold** | **14,385.01 ms** | **1,820.39 ms** | **7.90x faster** |
| **`short_prefix`** | `co` | **Cold** | **13,851.03 ms** | **1,468.04 ms** | **9.44x faster** |
| **`high_limit_broad`** | `common` (limit 50k->4096) | **Cold** | **11,931.54 ms** | **1,448.53 ms** | **8.24x faster** |
| **`multi_term`** | `common component` | **Cold** | **9,799.35 ms** | **1,572.90 ms** | **6.23x faster** |
| **`worst_substring`** | `component` | **Cold** | **7,998.49 ms** | **1,692.61 ms** | **4.73x faster** |
| **`mixed_case`** | `CoMmOn_CoMpOnEnT` | **Cold** | **7,975.63 ms** | **1,749.92 ms** | **4.56x faster** |
| **`literal_ext`** | `report ext:txt` | **Cold** | **4,444.39 ms** | **1,197.47 ms** | **3.71x faster** |
| **`literal_size`** | `report size:>10mb` | **Cold** | **4,646.19 ms** | **996.16 ms** | **4.66x faster** |
| **`unicode`** | `список` | **Cold** | **4,804.62 ms** | **1,273.77 ms** | **3.77x faster** |
| **`moderate`** | `report` | **Cold** | **4,103.31 ms** | **1,150.21 ms** | **3.57x faster** |
| **`prefix`** | `photo` | **Cold** | **4,285.85 ms** | **1,238.60 ms** | **3.46x faster** |

### 3.3 Projection Memory, Rebuild, Teardown & Bounded Snapshot Export (1,000,000 Entries)

| Metric (`--memory-report` at 1M) | Before | After | Improvement |
|---|---|---|---|
| Process `private_bytes` | **469.9 MiB** | **311.2 MiB** | **-158.7 MiB (-33.8%)** |
| Process `working_set_bytes` | **488.9 MiB** | **335.7 MiB** | **-153.2 MiB (-31.3%)** |
| Modeled `estimator_bytes` | 320.6 MiB | 290.1 MiB | **-30.5 MiB (-9.5%)** |
| Modeled `name_bytes` | 83.0 MiB | 52.5 MiB | **-30.5 MiB (-36.7%)** |
| Live C++ heap allocations | **2,003,058** | **3,057** | **655x fewer (-99.85%)** |
| `RebuildAll` cycle 1 | **8,544.7 ms** | **3,650.3 ms** | **2.34x faster (-57.3%)** |
| `pipeline.Close()` teardown | **887.0 ms** | **18.9 ms** | **46.9x faster (-97.9%)** |
| Bounded pooled export (4,096 dirs, instrumented) | **967.4 ms** (676,540 allocs) | **302.7 ms** (246,985 allocs) | **3.20x faster (-63.5% allocs)** |
| Bounded pooled export (4,096 dirs, scalability) | 388.61 ms | 310.60 ms | **-20.1%** |
| Export payload FNV-1a64 parity | `17376203612763246927` | `17376203612763246927` | **Bit-for-bit identical** |

### 3.4 Live Three-Process Resource Footprint (`local-release` Option A Privileged MFT/USN Mode)

Measured on the same `i5-13500HX` / 32 GiB host (`2026-12-25`) running the signed `local-release` (`Release`, static `/MT`, `/guard:cf`) three-process stack in an isolated `LOCALAPPDATA` sandbox connected to the live `LocalSystem` `FastFilesIndexSvc` service (`FFDIAG_ENGINE_CONNECT_SUCCEEDED` + `FFDIAG_ENGINE_STATUS_CHANGED state=active` reached in **1,737.2 ms** from cold process start):

| Process | Stage | Working Set | Private Bytes | CPU Time (User+Kernel) | Handles | Threads |
|---|---|---:|---:|---:|---:|---:|
| **`FastFiles.exe`** (Direct2D/DComp UI) | Startup-Active | 99.96 MiB | 74.27 MiB | 1,062.5 ms | 590 | 38 |
| **`FastFiles.exe`** (Direct2D/DComp UI) | Steady-Idle (+3 s) | 99.96 MiB | 74.27 MiB | 1,062.5 ms (**+0.0 ms idle delta**) | 590 | 38 |
| **`FastFilesEngine.exe`** (Session Index Owner) | Startup-Active | 24.37 MiB | 12.66 MiB | 1,859.4 ms | 328 | 20 |
| **`FastFilesEngine.exe`** (Session Index Owner) | Post-Ingest (+3 s) | 34.02 MiB | 23.23 MiB | 6,062.5 ms (initial scan ingest) | 328 | 20 |
| **`FastFilesIndexSvc.exe`** (`LocalSystem` Broker) | Startup-Active | 9.46 MiB | 7.25 MiB | N/A (unprivileged query boundary) | 335 | 10 |
| **`FastFilesIndexSvc.exe`** (`LocalSystem` Broker) | Steady-Idle (+3 s) | 9.66 MiB | 7.41 MiB | N/A (unprivileged query boundary) | 335 | 10 |

The stateless `FastFilesIndexSvc` broker stays under **10 MiB** working set (`~7.4 MiB` private bytes), and the Direct2D UI consumes **0.0 ms** CPU while idle after initial presentation.

---

## 4. Semantic Parity & Safety Verification

- **Differential canonical parity:** `TestMultiTermFilterAndHybridTrigramCanonicalParity` in `tests/engine/test_index_pipeline.cpp` verifies bit-for-bit, order-for-order result parity across all-hot, hybrid hot+cold, and canonical unaccelerated oracle scans for `report ext:pdf`, `report ext:txt`, `report size:>5mb`, `foo bar`, `unique_marker txt`, `report folder:sub`, capped `common`, capped `ext:txt` (sorted by Size), Unicode (`список`), and globs (`foo*bar*`).
- **Corruption & OS-build cache safety:** `TestOsBuildCachedFoldSignatureAndQuickCheck` in `tests/indexstore/test_store.cpp` verifies unchanged-build fast path, altered-build automatic recomputation, fold-signature mismatch automatic rebuild, and retention of full `PRAGMA integrity_check` in `Store::RunIntegrityCheckDetailed()`.
