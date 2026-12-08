## Context

FastFiles's file-operation core (`FileOperations.cpp`, `FileOperationPolicy.cpp`, `NewFileWriter.cpp`) already maintains strong low-level safety invariants (`CREATE_NEW` + handle-bound cleanup, atomic non-replacing `RenameWithoutReplacement`, two-phase `FOF_RENAMEONCOLLISION` + `EvaluateReplacementSafety`). The confirmed defects live at the shell/OLE/UI integration boundaries (`WindowShell.cpp`, `OleDragDrop.cpp`, `CommandSystem.cpp`, `ConflictDialog.cpp`) and in Move Undo / Recycle-Bin non-recyclable flags.

## Decisions

### D1 — Eliminate intra-app drag-move deletion and honor OLE optimized-move protocol
- **Why:** Unchecked `dragDropHandledInWindow_` queues a Recycle-Bin `Delete` behind every asynchronous intra-app `Move`, causing data loss on self-drop, Skip, Cancel, or failed Move; returning `DWORD` from `PerformedDropEffectFromDataObject` conflates absent with explicit `DROPEFFECT_NONE`.
- **Design:**
  - Set `dragDropHandledInWindow_ = false` immediately before `BeginFileDrag(...)`; if `dragDropHandledInWindow_` is `true` on return, skip `SourcePathsToDeleteAfterDrag` and never enqueue `Delete`.
  - Require `DoDragDrop(...) == DRAGDROP_S_DROP` in `BeginFileDrag`; return `std::optional<DWORD>` from `PerformedDropEffectFromDataObject` (also inspecting `CFSTR_LOGICALPERFORMEDDROPEFFECT`) so explicit `DROPEFFECT_NONE` overrides `DROPEFFECT_MOVE`.
  - Check `GlobalSize(handle) >= sizeof(DWORD)` before dereferencing clipboard/OLE `DWORD` payloads.

### D2 — Single-pane drop routing, overlay guards, and shell-space drop feedback
- **Why:** `WindowShell.cpp:1243` ignores `columnView_.IsDualPane()`, returning empty `PanePath(1)` for the entire right half of single-pane viewports (`DROPEFFECT_NONE`), and `DrawDropTargetFeedback` renders while content-rect translation is active, double-shifting feedback off-screen.
- **Design:**
  - In `DropDestinationProvider`, return `L""` when `storageAnalysis_.Visible() || searchPanel_.Visible()` or when `(clientX, clientY)` falls outside `columnViewportRect`; when inside `columnViewportRect`, return `columnView_.ActivePanePath()` if `!columnView_.IsDualPane()`, else `columnView_.PanePath(PaneIndexForDropPoint(...))`.
  - In `DetermineDropEffect`, return `DROPEFFECT_NONE` immediately if `sourcePaths.empty() || destination.empty()` before inspecting `MK_CONTROL`/`MK_SHIFT`.
  - Invoke `DrawDropTargetFeedback` after `SetTransform(Identity)` in `WindowShell::Render` and suppress feedback whenever `effect == DROPEFFECT_NONE`.

### D3 — Non-recyclable safety and same-folder Copy vs Move (Owner Decision #4)
- **Why:** Recycle-Bin delete without `FOF_WANTNUKEWARNING` silently destroys files on non-recyclable locations; `IsSelfTargetTransfer` rejects same-folder `Copy` (`Ctrl+C` → `Ctrl+V` in place) while missing `source == destinationFolder` (`C:\foo -> C:\foo`).
- **Design:**
  - Add `FOF_WANTNUKEWARNING` (and `FOFX_RECYCLEONDELETE`) when `recycle == true`; never silently discard `recycled == nullptr` items from user-facing outcome reporting.
  - Fix `IsSelfTargetTransfer` to detect `OrdinalEquals(NormalizedDirectory(source), destination)` (blocking copying/moving a folder into itself) and normalize `/` to `\` in a shared `ExtendedLengthPath` helper used by `FileOperations`, `NewFileWriter`, and `WindowShell`.
  - For `FileOperationKind::Copy` where a file's parent directory equals `destination`, allow safe in-place duplication by generating a collision-free sibling name (`BuildTransferPlan` Keep-Both reservation); keep `FileOperationKind::Move` into the same folder rejected as a safe no-op with zero deletion and no misleading error.

### D4 — Batched Move Undo, Undo-Cancel retention, and Task 4.11 completion
- **Why:** `WindowShell.cpp:525-533` splits multi-item Move Undo into N single-item requests (breaking apply-to-all/Cancel) and `FileOperations.cpp:474-486` overwrites `transferPlan` (discarding Keep-Both original names); `operationHistory_.Pop()` discards history before Cancel can run.
- **Design:**
  - Execute Move Undo as a single batched multi-destination plan honoring each entry's `originalPath` basename with request-scoped `applyToAllRemaining` and atomic preflight Cancel.
  - Peek/retain the `ReversibleOperation` entry until Undo performs at least one mutation (or re-push un-restored items on Cancel).
  - Pass actual recycled item path/size to `ConflictDialog` for Restore conflicts, display modified timestamps and folder labels (not `"Size unknown"`), clamp dialog placement to monitor work area, and qualify real multi-item Recycle Bin Undo E2E (closing `original-vision-journey-recovery` task `4.11`).

### D5 — Context-menu selection preservation, clipboard sequence binding, case-only rename, and multi-item Properties
- **Why:** `WM_RBUTTONDOWN` calls left-click `OnMouseDown`; `file.paste` ignores `GetClipboardSequenceNumber()`; `file.paste`/`new-folder`/`new-file` reject active selections; UI blocks case-only renames; multi-item `item.properties` is a silent no-op.
- **Design:**
  - Add `ColumnView::OnRightMouseDown` preserving existing multi-selection when right-clicking a selected item, selecting without opening/navigating when unselected, and ignoring Home/overlay/out-of-bounds clicks.
  - Gate app-local clipboard fallback on `GetClipboardSequenceNumber() == clipboardSequenceNumber_` (clearing `clipboardPaths_` when sequence advances) and clear system clipboard on Move completion using `TryOpenClipboard`.
  - Update `file.paste`, `file.new-folder`, `file.new-file` applicability to `kAnySelection` (targeting `ActivePanePath()`); defer collapsing an already-selected multi-select item in `WM_LBUTTONDOWN` until `WM_LBUTTONUP` if no drag began; allow case-only renames (`_wcsicmp == 0`) in UI pre-check; wire `SHMultiFileProperties` for multi-selection `item.properties`; guard `soFar >= samples_.front().second` in progress/ETA and keep `fileOpOutstanding_ = HasOutstandingWork()`; align error-menu hint with `ShowContextMenu`.

## Non-goals

No `IContextMenu3` third-party shell menu, no `IDropTargetHelper` drag ghost visuals, no default file manager registry integration (all deferred to Wave 4 Change 7), and no weakening of `EvaluateReplacementSafety` or `NewFileWriter`.
