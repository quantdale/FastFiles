## ADDED Requirements

### Requirement: FlatHashMap, FlatChildrenMap, and Projection preserve invariants under OOM and interleaved inserts

`FlatHashMap::grow` and `FlatChildrenMap::grow` MUST provide strong exception safety (no mismatched parallel vector sizes on `std::bad_alloc`). `FlatChildrenMap::insert` MUST NOT self-insert from its own `values_` iterators and MUST bound dead-slot memory to $O(M)$ under interleaved multi-directory insertions. `Projection::RebuildVolumeFromStore` MUST restore `enforcingMemoryLimit_` via RAII and fall back to clean cold residency on `std::bad_alloc`.

#### Scenario: Interleaved multi-directory insert and injected bad_alloc preserve exact invariants
- **WHEN** 20,000 entries are inserted interleaved across multiple directories or `std::bad_alloc` is injected during `grow`, `Upsert`, or `RebuildVolumeFromStore`
- **THEN** `FlatChildrenMap` memory stays $O(M)$ with zero ASan/UB violations, `enforcingMemoryLimit_` remains restored, and subsequent queries return exact durable results via cold fallback

### Requirement: Store and Projection folder aggregates terminate on parent cycles and avoid integer overflow

`Projection::GetFolderAggregate` and `Store::GetFolderAggregate` MUST detect parent-child cycles with a bounded depth/visited guard and MUST NOT silently truncate `uint64_t` byte sums past `INT64_MAX`. `Store::Open` MUST configure `sqlite3_busy_timeout`, `Store::DatabaseFileSize` MUST decode UTF-8 paths properly on non-ASCII profiles, and `CandidateIndexUpsert`/`CandidateIndexRemoveVolume` MUST avoid per-row exception-table churn and per-row statement re-preparation.

#### Scenario: Two-node parent cycle terminates cleanly and marks aggregate incomplete
- **WHEN** entries `A` and `B` reference each other as parents and `GetFolderAggregate` runs on either hot or cold path
- **THEN** the call terminates promptly with `complete = false` instead of hanging or exhausting memory
