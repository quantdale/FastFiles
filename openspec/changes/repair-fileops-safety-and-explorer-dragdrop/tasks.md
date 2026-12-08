## 1. Drag-Drop Data Safety & Explorer Drag-In Root Cause (FF-P0-03, FF-P1-08, FF-P1-09, FF-P2-05, FF-P2-08)

- [ ] 1.1 Add red-first regressions reproducing intra-app drag-move post-drag Recycle-Bin deletion (`dragDropHandledInWindow_`), single-pane right-half drop rejection (`PanePath(1)`), `CFSTR_PERFORMEDDROPEFFECT == DROPEFFECT_NONE` mishandling, and `DetermineDropEffect` modifier-over-empty-destination.
- [ ] 1.2 Reset `dragDropHandledInWindow_ = false` before `BeginFileDrag` and skip `SourcePathsToDeleteAfterDrag` / delete enqueue when `true`; require `DoDragDrop == DRAGDROP_S_DROP` and return `std::optional<DWORD>` from `PerformedDropEffectFromDataObject` (checking `GlobalSize >= sizeof(DWORD)` and `CFSTR_LOGICALPERFORMEDDROPEFFECT`).
- [ ] 1.3 Fix `WindowShell::Initialize` `DropDestinationProvider` to return `ActivePanePath()` in single-pane mode and `L""` when outside `columnViewportRect` or when Search/Storage overlays are visible; fix `DetermineDropEffect` empty-dest guard.
- [ ] 1.4 Fix `DrawDropTargetFeedback` transform-space double-translation in `WindowShell::Render` (invoke after `SetTransform(Identity)`) and suppress feedback when `effect == DROPEFFECT_NONE`.

## 2. Recycle-Bin Safety, Same-Folder Copy & Path Normalization (Owner Decision #4; FF-P1-10, FF-P2-06, FF-P2-07)

- [ ] 2.1 Add `FOF_WANTNUKEWARNING` and `FOFX_RECYCLEONDELETE` to Recycle-Bin deletes in `FileOperations.cpp`; surface explicit user warning/refusal when items cannot be recycled instead of silently dropping `recycled == nullptr` outcomes.
- [ ] 2.2 Implement safe same-folder `Copy` in-place duplication (collision-free Keep-Both reservation) while keeping same-folder `Move` as a safe no-op; fix `IsSelfTargetTransfer` for `source == destinationFolder` (`C:\foo -> C:\foo`).
- [ ] 2.3 Fix UI case-only rename check (`_wcsicmp(newName, oldName) == 0`) in `WindowShell.cpp` (`file.rename` and `FinishInlineRename`); unify slash-normalizing `ExtendedLengthPath` across `FileOperations`, `NewFileWriter`, and `WindowShell`.

## 3. Batched Move Undo, Restore Metadata & Task 4.11 Closure (FF-P1-11, FF-P2-09, FF-P2-10)

- [ ] 3.1 Replace per-item Move Undo loop in `WindowShell.cpp` with a single batched multi-destination undo plan preserving Keep-Both `originalPath` names, request-scoped `applyToAllRemaining`, and atomic preflight Cancel; retain `OperationHistory` entries when Undo is cancelled before mutation.
- [ ] 3.2 Update `ConflictDialog` to show modified timestamps, folder labels (instead of `"Size unknown"`), monitor work-area clamping, and actual incoming recycled-item metadata on Restore conflicts; fix Restore phase-error root path tracking.
- [ ] 3.3 Guard unsigned `soFar >= samples_.front().second` in progress/ETA, keep `fileOpOutstanding_ = fileOperations_.HasOutstandingWork()`, and align error-menu hint with `ShowContextMenu`.
- [ ] 3.4 Qualify controlled multi-collision Restore/Undo and real multi-item Recycle Bin Undo E2E (satisfying `original-vision-journey-recovery` task `4.11`).

## 4. Right-Click Selection, Clipboard Sequence, Paste/New Applicability & Properties (FF-P1-12..14, FF-P1-32, FF-P3-02)

- [ ] 4.1 Implement `ColumnView::OnRightMouseDown` and route `WM_RBUTTONDOWN` through it (preserving multi-selection, not opening folders, guarding Home/overlays/bounds); defer multi-selection collapse on `WM_LBUTTONDOWN` until `WM_LBUTTONUP` if no drag started.
- [ ] 4.2 Bind app-local clipboard fallback in `file.paste` to `GetClipboardSequenceNumber() == clipboardSequenceNumber_`, invalidate `clipboardPaths_` on sequence change, and clear system clipboard on Move completion using `TryOpenClipboard`.
- [ ] 4.3 Update `file.paste`, `file.new-folder`, and `file.new-file` applicability in `CommandSystem.cpp` to `kAnySelection` (updating coordinated command tests); wire `SHMultiFileProperties` for multi-selection `item.properties`; fix `Ctrl+Shift+Click` additive selection and static brush cleanup in `QuickActions.cpp`.

## 5. Qualification & Verification

- [ ] 5.1 Run `fffileoperations_*`, `ffcommand_tests`, `ffselection_tests`, `ffdrop_*`, `ffquick_actions_tests`, full Debug + `release-test` + `/analyze`, native `Run-FastFilesE2E.ps1`, `Test-FileConflictActions.ps1 -Filter apply-all`, and live single-pane right-half `drag-in-from-explorer` qualification with marker-bound filesystem manifest verification.
