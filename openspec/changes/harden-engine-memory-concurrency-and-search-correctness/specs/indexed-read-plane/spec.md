## ADDED Requirements

### Requirement: Volume eviction and memory-budget compaction retire all scoped search captures

`IndexPipeline::UnloadVolumeFromProjection` and `IndexPipeline::SetProjectionMemoryBudget` MUST call `AdvanceResidencyEpochsForStructuralChangeLocked()` whenever `CompactStorage()` repacks projection slots, and `ProjectionEntryCursor::Stale()` MUST detect tombstoned slots via a structural mutation counter. `ResolveDriveLetterForVolumeKey` MUST NOT perform blocking 26-drive I/O under `IndexPipeline::mutex_`.

#### Scenario: Scoped search on Volume B survives concurrent eviction of Volume A
- **WHEN** a scoped trigram search on Volume B pauses at `SearchPhase::Matching` and `UnloadVolumeFromProjection(VolumeA)` compacts `entries_`
- **THEN** Volume B's search detects structural invalidation, restarts or falls back to durable read, and returns exact canonical results with zero out-of-bounds reads

### Requirement: Hot view search matches cold search on volume-root entries

`SearchIndexedReadPlane` MUST evaluate volume-root entries (`parentFrn == frn`) using their canonical root name (`C:\`) on the hot view path so hot and cold searches return identical results for queries such as `C:` and `*`.

#### Scenario: Hot and cold searches for "C:" agree
- **WHEN** `SearchIndexed` runs `"C:"` on a resident volume vs an evicted volume
- **THEN** both paths return identical volume-root matches
