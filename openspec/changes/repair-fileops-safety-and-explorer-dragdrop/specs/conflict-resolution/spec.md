## ADDED Requirements

### Requirement: Batched Move Undo and Restore preserve original filenames, apply-to-all, history on Cancel, and conflict metadata

Multi-item Move Undo MUST execute as a single batched request honoring each item's `originalPath` filename (including Keep-Both moves), request-scoped `applyToAllRemaining`, and atomic preflight Cancel. Cancelling Undo before any mutation MUST retain the entry in `OperationHistory`. `ConflictDialog` MUST display modified timestamps, distinguish folders from unknown-size files, clamp to monitor work area, and display actual incoming metadata on Restore conflicts.

#### Scenario: Keep-Both Move Undo restores original filename and Cancel preserves Undo stack
- **WHEN** a file moved via Keep-Both (`a.txt` → `a (2).txt`) is undone and the user cancels a conflict dialog
- **THEN** zero files are mutated, `OperationHistory` retains the undo entry for retry, and confirming Undo restores the file to `a.txt`
