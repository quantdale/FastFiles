## ADDED Requirements

### Requirement: Intra-app drag-move never enqueues a post-drag delete on source files

When `BeginFileDrag` completes an intra-app drop handled by FastFiles's own `IDropTarget`, `WindowShell` MUST NOT enqueue `FileOperationKind::Delete` on source paths. For external drag-out moves, `BeginFileDrag` MUST require `DoDragDrop == DRAGDROP_S_DROP` and honor explicit `CFSTR_PERFORMEDDROPEFFECT == DROPEFFECT_NONE`.

#### Scenario: Self-drop, conflict Skip, conflict Cancel, or failed intra-app drag-move preserves sources
- **WHEN** a user drags files within FastFiles and drops onto the same folder, skips/cancels a conflict, or the move fails
- **THEN** zero Recycle-Bin `Delete` operations are enqueued and all source files remain intact with identical bytes

#### Scenario: External target signals optimized move via DROPEFFECT_NONE
- **WHEN** an external drop target writes `CFSTR_PERFORMEDDROPEFFECT = DROPEFFECT_NONE`
- **THEN** `PerformedDropEffectFromDataObject` returns `std::optional<DWORD>(DROPEFFECT_NONE)` and FastFiles does not delete the source files

### Requirement: Recycle-Bin deletion never silently permanently destroys non-recyclable items

Recycle-Bin delete operations MUST include `FOF_WANTNUKEWARNING` (and `FOFX_RECYCLEONDELETE`) and MUST NOT report silent success when an item cannot be recycled.

#### Scenario: Delete requested on non-recyclable path
- **WHEN** a Recycle-Bin delete targets an item that cannot be moved to the Recycle Bin
- **THEN** the operation surfaces an explicit permanent-deletion warning or refusal rather than silently nuking the file and reporting ordinary completion

### Requirement: Same-folder Copy duplicates safely while same-folder Move is a safe no-op

Copying a file into its own parent folder MUST produce a collision-free duplicate (e.g., Keep-Both reserved name) without overwriting the source. Moving a file or folder into its own parent folder or moving/copying a folder into itself MUST be rejected as a safe no-op without deleting or modifying sources.

#### Scenario: Same-folder Copy creates collision-free duplicate and folder-into-self is rejected
- **WHEN** a user copies `note.txt` into its own folder
- **THEN** a distinct collision-free duplicate is created with identical content and `note.txt` is unchanged; and when `C:\foo` is targeted into `C:\foo`, `IsSelfTargetTransfer` returns `true` and refuses mutation

### Requirement: Case-only renames succeed through the UI

Inline rename and `file.rename` MUST allow case-only renames (`readme.txt` → `README.txt`) on case-insensitive NTFS volumes while continuing to block collisions with distinct sibling files.

#### Scenario: Inline rename changes only filename casing
- **WHEN** the user renames `readme.txt` to `README.txt` in the same folder
- **THEN** the UI does not falsely report an existing-item conflict and completes the atomic case-only rename
