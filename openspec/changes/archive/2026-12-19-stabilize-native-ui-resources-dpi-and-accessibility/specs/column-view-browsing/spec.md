## ADDED Requirements

### Requirement: ColumnView recovers cleanly from D2D device loss and stops idle repaints with zero COM ref leaks

`ColumnView::InvalidateDeviceResources()` MUST reset all D2D brushes and formats unconditionally on `D2DERR_RECREATE_TARGET` regardless of whether `darkTheme_` changed. `Renderer::BeginFrame()` MUST fall back to `D3D_DRIVER_TYPE_WARP` if hardware creation fails and return `nullptr` safely on recovery failure. `ColumnView` and `SearchPanel` MUST release `ID2D1Bitmap1` and `IImageList` COM references every frame. `ColumnView::HoverAnimating()` MUST return `false` once `hoverOpacity_` settles.

#### Scenario: Device loss with unchanged theme and idle hover produce clean rendering and zero idle repaints
- **WHEN** `WindowShell::MarkDeviceDirty()` runs with unchanged `darkTheme_`, or the mouse cursor rests stationary over Column View past `kUiAnimationDefaultMs`
- **THEN** all D2D resources recreate cleanly on the next frame, COM refcounts do not grow across 1,000 repaints, and `HoverAnimating()` returns `false` stopping the 60 FPS timer

### Requirement: Dual-pane Home promotion and unavailable-location display target the active pane

Disabling Dual Pane when Pane 0 is Home and Pane 1 is an active folder MUST preserve Pane 1's folder columns and clear `homePane_[0]`. `ShowUnavailableLocation()` MUST write into `ActiveColumns()` rather than hardcoding Pane 0.

#### Scenario: Toggling dual pane off while Pane 1 holds a folder preserves the folder view
- **WHEN** Pane 0 is Home, Pane 1 is `C:\Work` (active), and the user disables Dual Pane
- **THEN** the single remaining pane displays `C:\Work` rather than clearing to empty
