## ADDED Requirements

### Requirement: Post-commit projection allocation failure degrades cleanly to durable read sessions

If `std::bad_alloc` occurs while updating `Projection` after `Store::ApplyBatch` has committed in `ApplyMftBatchChanges` or `ApplyUsnBatchChanges`, `IndexPipeline` MUST advance structural read epochs and mark the affected volume cold so independent `StoreReadSession` readers continue serving exact committed data.

#### Scenario: Injected OOM during post-commit projection update preserves durable query accuracy
- **WHEN** `std::bad_alloc` throws in `Projection::Upsert` after SQLite commits an MFT/USN batch
- **THEN** the affected volume is marked cold, active searches restart onto durable `StoreReadSession`, and committed rows are returned accurately
