# Repair file-operation data safety, undo fidelity, and Explorer drag-and-drop

## Why

The 2026-12-08 Phase A audit on baseline `c103dae0bce5d1658c46160247fabdd10b47c6fd` confirmed a deterministic P0 user data-loss defect in intra-app drag-move (`FF-P0-03`), identified the exact product-side root cause of the long-unqualified Explorer drag-in failure (`FF-P1-08` + `FF-P2-05`), and confirmed eight P1 and seven P2/P3 defects across Recycle-Bin protection, Move/Keep-Both Undo, right-click selection handling, clipboard sequence validation, same-folder copy/rename workflows, and multi-item Properties (`FF-P1-08..14`, `FF-P1-32`, `FF-P2-05..10`, `FF-P3-02`).

Specifically:
1. `WindowShell::dragDropHandledInWindow_` is set to `true` inside FastFiles's own `IDropTarget::Drop`, but is **never reset before `BeginFileDrag` and never read**. Immediately after `BeginFileDrag` returns `DROPEFFECT_MOVE`, `WindowShell.cpp:2938-2942` unconditionally enqueues Recycle-Bin `Delete` on still-existing sources—deleting user files on self-drop, conflict Skip/Cancel, or failed Move.
2. In default single-pane mode, `WindowShell.cpp:1243` calls `PanePath(PaneIndexForDropPoint(clientX, viewportWidth))` without checking `IsDualPane()`. `PanePath(1)` is always empty, so every drop on the right half of the column viewport resolves to `DROPEFFECT_NONE` and OLE never invokes `Drop()`, directly explaining the Explorer drag-in failure (`x ≈ 373 / 493 DIP`), compounded by double-translated `DrawDropTargetFeedback`.
3. Recycle-Bin delete omits `FOF_WANTNUKEWARNING`/`FOFX_RECYCLEONDELETE` while setting `FOF_NOCONFIRMATION | FOF_NOERRORUI`, silently permanently deleting non-recyclable items (network shares, removable drives, oversized files).

## What Changes

- **Owner Decision #4 incorporated:** Allow safe in-place same-folder `Copy` duplication using collision-free naming (`file (2).txt` / Keep-Both planner reservation) while keeping same-folder `Move` rejected as a safe no-op without source deletion or misleading results.
- Guard `BeginFileDrag` with `dragDropHandledInWindow_` reset/check; require `DoDragDrop == DRAGDROP_S_DROP` and return `std::optional<DWORD>` from `PerformedDropEffectFromDataObject` so explicit `DROPEFFECT_NONE` (Shell optimized move) suppresses source deletion.
- Fix single-pane right-half drop routing (`ActivePanePath()` when `!IsDualPane()`), reject drops over non-column regions or Search/Storage overlays, fix `DetermineDropEffect` empty-destination guard when modifiers are held, and fix double-translated `DrawDropTargetFeedback` + `DROPEFFECT_NONE` suppression.
- Add `FOF_WANTNUKEWARNING` / `FOFX_RECYCLEONDELETE` (and truthful user warning/refusal) for non-recyclable items on Recycle-Bin delete.
- Unify multi-item & Keep-Both Move Undo onto a batched multi-target plan preserving original filenames, request-scoped apply-to-all, and atomic preflight Cancel; retain `operationHistory_` entries when Undo is cancelled before mutation; complete `original-vision-journey-recovery` task `4.11` with real multi-item Recycle Bin Undo E2E and Restore ConflictDialog source metadata + timestamps.
- Add dedicated `ColumnView::OnRightMouseDown` (preserving multi-selection, never opening folders or activating Home cards); bind app-local clipboard fallback to `GetClipboardSequenceNumber()` and clear Cut on Move completion; allow `file.paste`, `file.new-folder`, `file.new-file` with active selection and defer multi-select collapse on `WM_LBUTTONDOWN` until `WM_LBUTTONUP`; enable case-only renames in UI; fix `IsSelfTargetTransfer(C:\foo, C:\foo)`, slash normalization in `ExtendedLengthPath`, `SHMultiFileProperties`, unsigned progress/ETA underflow, and error-menu hint.

## Impact

- **Affected capabilities:** `file-operations-core`, `conflict-resolution`, `multi-selection-and-dragdrop`, `context-menus-and-quick-actions`, `properties-and-details`.
- **Owned files (parallel-safe within Wave 1):** `src/ui/src/{FileOperations,FileOperationPolicy,NewFileWriter,ConflictDialog,OleDragDrop,QuickActions,SelectionModel,CommandSystem}.*`, drag-drop/clipboard/right-click/undo/rename/properties handlers in `WindowShell.cpp`, `ColumnView::OnRightMouseDown`, and `tests/{fileoperations,commands,ui}/` tests for those seams.
- **Dependencies:** None (Wave 1B). Change 4 builds on Change 2's `WindowShell`/`ColumnView` edits.
- **Non-goals:** Native `IContextMenu3` shell extension submenu, `IDropTargetHelper` drag ghost images, and opt-in folder shell verb registration are deferred to Wave 4 (Change 7). Existing two-phase `EvaluateReplacementSafety` and `NewFileWriter` `CREATE_NEW` invariants are preserved untouched.
