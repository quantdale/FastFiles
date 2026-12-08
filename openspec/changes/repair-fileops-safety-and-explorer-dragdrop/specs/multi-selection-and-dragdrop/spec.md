## ADDED Requirements

### Requirement: Single-pane drops route to the active pane across the full column viewport with aligned feedback

In single-pane mode, any drop point inside `columnViewportRect` MUST resolve to `columnView_.ActivePanePath()` regardless of left/right half. Drops over Sidebar, Chrome, Details, Search, or Storage overlays MUST resolve to empty (`DROPEFFECT_NONE`). `DetermineDropEffect` MUST return `DROPEFFECT_NONE` whenever `sourcePaths` or `destination` is empty even with Ctrl/Shift held. `DrawDropTargetFeedback` MUST render in shell DIP coordinates without double-translation and MUST NOT render when `effect == DROPEFFECT_NONE`.

#### Scenario: Explorer drag-in onto right half of single-pane terminal column succeeds
- **WHEN** files are dragged from Explorer onto the right half of the column viewport in single-pane mode
- **THEN** `DropDestinationProvider` resolves the active folder, `DetermineDropEffect` returns a valid drop effect, aligned feedback renders over the viewport, and `Drop()` transfers the files to disk

### Requirement: Multi-item drag-out preserves multi-selection across mouse-down

Pressing left mouse button on an already-selected item within a multi-selection MUST NOT collapse the selection before drag threshold; collapse occurs only on `WM_LBUTTONUP` if no drag began.

#### Scenario: User drags three selected files simultaneously
- **WHEN** three files are selected and the user presses and drags one of them past `SM_CXDRAG`/`SM_CYDRAG`
- **THEN** `BeginFileDrag` receives all three selected paths
