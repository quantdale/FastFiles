## ADDED Requirements

### Requirement: Performance benchmarks report statistically valid p50, p95, and p99 percentiles across adequate repetitions

Benchmark harnesses MUST execute at least 20 warm repetitions per measured query class (after explicit warmup) and emit `n`, `min`, `p50`, `p95`, `p99`, `max`, and `stddev` alongside hardware, OS build, build configuration, and per-process resource snapshots.

#### Scenario: Scalability benchmark produces valid tail-latency statistics
- **WHEN** `ffengine_bench_large_index_scalability` runs on synthetic 10K, 100K, and 1M datasets
- **THEN** the output JSON records `n >= 20`, `min <= p50 <= p95 <= p99 <= max`, and exact build/hardware metadata
