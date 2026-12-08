## ADDED Requirements

### Requirement: Right-click preserves multi-selection and does not navigate or activate Home cards

`WM_RBUTTONDOWN` MUST use a dedicated `ColumnView::OnRightMouseDown` handler that preserves multi-selection when right-clicking a selected item, selects without opening a folder when right-clicking an unselected folder, and does not activate Home cards or act outside the column viewport.

#### Scenario: Right-click on selected item in multi-selection opens context menu for all selected items
- **WHEN** three files are selected and the user right-clicks one of them
- **THEN** all three remain selected and `WM_CONTEXTMENU` targets all three items without opening any child column

### Requirement: Clipboard paste honors clipboard sequence numbers and paste/new-item commands work with active selection

`file.paste` MUST NOT fall back to app-local `clipboardPaths_` after `GetClipboardSequenceNumber()` has changed externally, and Cut MUST clear the clipboard only after Move completes. `file.paste`, `file.new-folder`, and `file.new-file` MUST be enabled when items are selected in a valid browse folder, targeting `ActivePanePath()`.

#### Scenario: External text copy invalidates prior FastFiles Cut
- **WHEN** a user cuts a file in FastFiles, copies plain text in another app, and presses `Ctrl+V` in FastFiles
- **THEN** FastFiles performs no file move or paste
