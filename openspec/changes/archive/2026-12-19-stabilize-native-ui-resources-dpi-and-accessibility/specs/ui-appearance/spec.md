## ADDED Requirements

### Requirement: Per-monitor DPI scaling, High Contrast, and reduced-motion policies apply uniformly across all UI surfaces

All UI surfaces MUST scale geometry, hit-testing, fonts, and icons using per-window DPI (`UiDpiScaleForWindow(HWND)`), rebuilding GDI fonts on `WM_DPICHANGED` and passing DIP coordinates to D2D. `FastFiles.exe` MUST enforce `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)` and load `uxtheme.dll` from System32 only. `SettingsDialog`, `SearchPanel::PaintSearchEdit`, `TreemapView`, and `CommandPalette` MUST honor `UiSystemHighContrast()`, and progress animations MUST honor `SystemAnimationsEnabled()`.

#### Scenario: Window moved between 100% and 150% DPI monitors and High Contrast / reduced-motion toggles
- **WHEN** `FastFiles.exe` moves to a 150% DPI secondary monitor or High Contrast / animations-off is active
- **THEN** mouse hit-testing, `SearchPanel::PaintSearchEdit` borders/caret, `CommandPalette` body-scale font, and `SettingsDialog` controls align accurately without clipping, High Contrast uses system colors with visible labels, and progress timers do not animate when animations are disabled
