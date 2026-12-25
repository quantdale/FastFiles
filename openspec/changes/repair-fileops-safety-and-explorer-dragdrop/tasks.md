## 1. Drag-Drop Data Safety & Explorer Drag-In Root Cause (FF-P0-03, FF-P1-08, FF-P1-09, FF-P2-05, FF-P2-08)

- [x] 1.1 Add red-first regressions reproducing intra-app drag-move post-drag Recycle-Bin deletion (`dragDropHandledInWindow_`), single-pane right-half drop rejection (`PanePath(1)`), `CFSTR_PERFORMEDDROPEFFECT == DROPEFFECT_NONE` mishandling, and `DetermineDropEffect` modifier-over-empty-destination.
- [x] 1.2 Reset `dragDropHandledInWindow_ = false` before `BeginFileDrag` and skip `SourcePathsToDeleteAfterDrag` / delete enqueue when `true`; require `DoDragDrop == DRAGDROP_S_DROP` and return `std::optional<DWORD>` from `PerformedDropEffectFromDataObject` (checking `GlobalSize >= sizeof(DWORD)` and `CFSTR_LOGICALPERFORMEDDROPEFFECT`).
- [x] 1.3 Fix `WindowShell::Initialize` `DropDestinationProvider` to return `ActivePanePath()` in single-pane mode and `L""` when outside `columnViewportRect` or when Search/Storage overlays are visible; fix `DetermineDropEffect` empty-dest guard.
- [x] 1.4 Fix `DrawDropTargetFeedback` transform-space double-translation in `WindowShell::Render` (invoke after `SetTransform(Identity)`) and suppress feedback when `effect == DROPEFFECT_NONE`.

## 2. Recycle-Bin Safety, Same-Folder Copy & Path Normalization (Owner Decision #4; FF-P1-10, FF-P2-06, FF-P2-07)

- [x] 2.1 Add `FOF_WANTNUKEWARNING` and `FOFX_RECYCLEONDELETE` to Recycle-Bin deletes in `FileOperations.cpp`; surface explicit user warning/refusal when items cannot be recycled instead of silently dropping `recycled == nullptr` outcomes.
- [x] 2.2 Implement safe same-folder `Copy` in-place duplication (collision-free Keep-Both reservation) while keeping same-folder `Move` as a safe no-op; fix `IsSelfTargetTransfer` for `source == destinationFolder` (`C:\foo -> C:\foo`).
- [x] 2.3 Fix UI case-only rename check (`_wcsicmp(newName, oldName) == 0`) in `WindowShell.cpp` (`file.rename` and `FinishInlineRename`); unify slash-normalizing `ExtendedLengthPath` across `FileOperations`, `NewFileWriter`, and `WindowShell`.

## 3. Batched Move Undo, Restore Metadata & Task 4.11 Closure (FF-P1-11, FF-P2-09, FF-P2-10)

- [x] 3.1 Replace per-item Move Undo loop in `WindowShell.cpp` with a single batched multi-destination undo plan preserving Keep-Both `originalPath` names, request-scoped `applyToAllRemaining`, and atomic preflight Cancel; retain `OperationHistory` entries when Undo is cancelled before mutation.
- [x] 3.2 Update `ConflictDialog` to show modified timestamps, folder labels (instead of `"Size unknown"`), monitor work-area clamping, and actual incoming recycled-item metadata on Restore conflicts; fix Restore phase-error root path tracking.
- [x] 3.3 Guard unsigned `soFar >= samples_.front().second` in progress/ETA, keep `fileOpOutstanding_ = fileOperations_.HasOutstandingWork()`, and align error-menu hint with `ShowContextMenu`.
- [x] 3.4 Qualify controlled multi-collision Restore/Undo and real multi-item Recycle Bin Undo E2E (satisfying `original-vision-journey-recovery` task `4.11`). *(Verified: `fffileoperations_tests`, `fffileoperations_e2e_tests` real multi-item Recycle Bin Delete/Restore + single-prompt `apply-to-all` KeepBoth, `Test-FileConflictActions.ps1 -Filter apply-all` 7/7 PASS, and `Test-OwnedFileOperations.ps1 -Filter multi-recycle-undo` 2/2 PASS with screenshot verification confirming dark-mode checkmarks and restored filenames without `$R...` mangled names.)*

## 4. Right-Click Selection, Clipboard Sequence, Paste/New Applicability & Properties (FF-P1-12..14, FF-P1-32, FF-P3-02)

- [x] 4.1 Implement `ColumnView::OnRightMouseDown` and route `WM_RBUTTONDOWN` through it (preserving multi-selection, not opening folders, guarding Home/overlays/bounds); defer multi-selection collapse on `WM_LBUTTONDOWN` until `WM_LBUTTONUP` if no drag started.
- [x] 4.2 Bind app-local clipboard fallback in `file.paste` to `GetClipboardSequenceNumber() == clipboardSequenceNumber_`, invalidate `clipboardPaths_` on sequence change, and clear system clipboard on Move completion using `TryOpenClipboard`.
- [x] 4.3 Update `file.paste`, `file.new-folder`, and `file.new-file` applicability in `CommandSystem.cpp` to `kAnySelection` (updating coordinated command tests); wire `SHMultiFileProperties` for multi-selection `item.properties`; fix `Ctrl+Shift+Click` additive selection and static brush cleanup in `QuickActions.cpp`.

## 5. Qualification & Verification

- [x] 5.1 Run `fffileoperations_*`, `ffcommand_tests`, `ffselection_tests`, `ffdrop_*`, `ffquick_actions_tests`, full Debug + `release-test` + `/analyze`, native `Run-FastFilesE2E.ps1`, `Test-FileConflictActions.ps1 -Filter apply-all`, and live single-pane right-half `drag-in-from-explorer` qualification with marker-bound filesystem manifest verification. *(Verified: 156/156 Debug + `release-test` CTests PASS, `/analyze` 0 warnings, `Run-FastFilesE2E.ps1` 8/8 PASS, `Test-FileConflictActions.ps1 -Filter apply-all` 7/7 PASS, `Test-OwnedFileOperations.ps1 -Filter multi-recycle-undo` 2/2 PASS, and live `drag-in-from-explorer` PASS (`0 skipped, 0 failed`).)*
