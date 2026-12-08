## ADDED Requirements

### Requirement: Storage aggregates propagate overflow/incompleteness and ignore directory reparse points in snapshots

`FolderAggregateResultV2` MUST transmit the `complete`/overflow status from `Projection::FolderAggregate`/`Store::GetFolderAggregate` so the UI never treats a saturated `UINT64_MAX` sum as exact. `AggregateSnapshotDirectory` (`SnapshotAggregate.h`) MUST use iterative traversal and MUST NOT recurse into `FILE_ATTRIBUTE_REPARSE_POINT` directories.

#### Scenario: Degraded snapshot containing a directory junction does not double-count target files
- **WHEN** a directory snapshot contains a junction pointing to a sibling folder with 10 MB of files
- **THEN** `AggregateSnapshotDirectory` skips recursing into the junction and reports 10 MB total rather than 20 MB
