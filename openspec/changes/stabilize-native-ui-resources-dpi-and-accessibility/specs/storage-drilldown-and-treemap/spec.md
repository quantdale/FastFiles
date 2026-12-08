## ADDED Requirements

### Requirement: TreemapView and StorageAnalysis enforce post-lock UIA events, case-insensitive lookup, and keyboard/button accessibility

`TreemapView::HandleLButtonDown` MUST release `uiaMutex_` before invoking `navigate_()`. `StorageAnalysis` and `TreemapView` MUST look up snapshot directories case-insensitively via `FindSnapshotDirectory`. `TreemapView` MUST support keyboard traversal and `StorageAnalysis` `back_`/`up_` buttons MUST expose the UIA Button control type.

#### Scenario: Clicking a Treemap tile with a UIA client attached and looking up mixed-case drive paths
- **WHEN** a user clicks a Treemap tile while an out-of-proc UIA client queries elements, or opens Storage on `d:\Work` when snapshot key is `D:\Work`
- **THEN** no lock-order deadlock occurs and `FindSnapshotDirectory` resolves the directory accurately
