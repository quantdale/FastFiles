## 1. GPU Device Loss, WARP Fallback, COM Ref Leaks & Idle CPU (FF-P1-04, FF-P1-22..24, FF-P1-26, FF-P1-33, FF-P2-22, FF-P2-26)

- [x] 1.1 Add `ColumnView::InvalidateDeviceResources()` called unconditionally from `WindowShell::MarkDeviceDirty()` and `SetDarkTheme()` on theme change; add `D3D_DRIVER_TYPE_WARP` fallback and null-context recovery guard in `Renderer::BeginFrame()`.
- [x] 1.2 Wrap `IconCache::Get()` bitmap in `ComPtr<ID2D1Bitmap1>` in `ColumnView.cpp` and cache `ComPtr<IImageList>` in `SearchPanel.cpp`; add refcount stability test across 1,000 repaints.
- [x] 1.3 Fix `ColumnView::HoverAnimating()` to return `hoverOpacity_.IsAnimating()`; add unit test asserting idle timer stops once settled.
- [x] 1.4 Move `RenderDetails` `GetFileAttributesExW` off `WM_PAINT` with attempt-tracked caching; add `EngineClient::HasPersistentCoverage()` to avoid snapshot re-parse in hidden `SearchPanel`; insert `IWICFormatConverter` (`GUID_WICPixelFormat32bppPBGRA`) in `IconCache::ConvertPendingIcon`.
- [x] 1.5 Call `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)` at top of `src/ui/src/Main.cpp` (`wWinMain`) and replace `LoadLibraryW(L"uxtheme.dll")` in `UiComponents.h` with `LoadLibraryExW(..., LOAD_LIBRARY_SEARCH_SYSTEM32)`.
- [x] 1.6 Diagnose and fix the live `release-test` CTest baseline failure in `ffowned_message_drain_tests` (`FF-P1-33`: `outer loop retains original quit and exit code` / `fixture leaves message queue empty`) and verify 20/20 PASS in Debug and `release-test`.

## 2. Sidebar/Home Navigation, Preview Cloud Safety & Dual-Pane Integrity (FF-P1-25, FF-P1-27, FF-P2-21, FF-P2-27)

- [x] 2.1 Route `NavigationSidebar` filesystem targets through `WindowShell::NavigateToLocation()` (exiting Home cleanly) and unconditionally call `ReleaseCapture()` in `NavigationSidebar` `WM_LBUTTONUP`; fix `SetDualPane(false)` Home promotion and `ShowUnavailableLocation()` active pane targeting.
- [x] 2.2 Guard `Preview.cpp` and `WindowShell::RefreshSelectionPresentation` against `FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN` (`PreviewState::CloudPlaceholder`); publish `PreviewState::TooLarge` for oversized files; always invoke `RequestFileType`; return `Ready` for 0-byte `.txt`; cap text read to 512 KiB and WIC-scale images before `CopyPixels`.
- [x] 2.3 Clip `DrawUiStatePanel` text via wrapped `IDWriteTextLayout`; gate `SearchPanel` and `WindowShell` progress animations on `SystemAnimationsEnabled()`; theme `inlineRename_` and commit/cancel on `WM_KILLFOCUS`/`WM_SIZE`/`WM_MOUSEWHEEL`.

## 3. Per-Monitor DPI & Search Edit Rendering (FF-P1-28, FF-P2-23)

- [x] 3.1 Introduce `UiDpiScaleForWindow(HWND)` using `GetDpiForWindow(hwnd)` across `UITheme.h`, `WindowShell`, `IconCache`, `NavigationChrome`, `NavigationSidebar`, `SearchPanel`, `StorageAnalysis`, `CommandPalette`, and `SettingsDialog`; rebuild GDI fonts on `WM_DPICHANGED`.
- [x] 3.2 Convert physical pixels to DIPs in `WindowShell::Render` (`crossFadeBitmap_`, `RenderGallery`) and `SearchPanel::PaintSearchEdit`; sync `EM_SETMARGINS` + `EM_GETSEL` selection rendering + High Contrast fallback + `D2DERR_RECREATE_TARGET` invalidation in `SearchPanel::PaintSearchEdit`.

## 4. Chrome, Sidebar, Settings, Treemap & Palette Accessibility/UIA (FF-P2-24..26, FF-P2-28)

- [x] 4.1 Fix `NavigationChrome` Forward glyph to `\uE72A`, add accessible names to Back/Forward/Up/Settings/New Tab buttons, reuse tab HWNDs in-place on `Refresh()`, and apply `bodyFont_` to `addressEdit_`.
- [x] 4.2 Add UIA provider, keyboard Tab stop, vertical scrolling, and collapse toggle to `NavigationSidebar` (also fixing simultaneous Drive + Known Folder highlight).
- [x] 4.3 Fix `SettingsDialog`: add `WS_TABSTOP` to all interactive page controls, add Enter/F2 inline edit triggers, fix overlapping geometry & `Scaled()` columns, honor `UiSystemHighContrast()`, propagate Search/Preview/Density settings on OK, guard `RequestVolumeStatus` with shared atomic lifetime token, and bind `Ctrl+,` to `app.settings`.
- [x] 4.4 Release `uiaMutex_` before `navigate_()` in `TreemapView::HandleLButtonDown`; use `FindSnapshotDirectory` in `StorageAnalysis` and `TreemapView`; add keyboard navigation and High Contrast colors to `TreemapView`; apply `SearchButtonUiaProvider` to `StorageAnalysis` `back_`/`up_`; fix `CommandPalette` font (`-Scaled(kFontSizeBody)`) and High Contrast category/shortcut rendering.

## 5. Qualification & Verification

- [x] 5.1 Run all `tests/{ui,navigation,preview}/` CTests, full Debug + `release-test` + `/analyze`, idle-CPU & 1,000-repaint COM-ref stability check, native E2E + UIA core matrix, and direct inspection of before/after 120-DPI Light/Dark screenshots (confirming Forward `→` glyph, Command Palette font, Sidebar-from-Home exit, and Settings keyboard Tab traversal). *(Verified in Phase 5 Closure (`2026-12-18T20:54:00Z`): 155/155 Debug & `release-test` CTests PASS, `/analyze` 0 warnings, `ffui_resource_stability_tests` & `ffowned_message_drain_tests` PASS, `Run-FastFilesE2E.ps1` 8/8 PASS in `release-test` & `debug-diagnostic`, 17/17 Visual Catalog + 23/23 Gate 3 Extended Visual Proof PNGs captured & inspected at 120 DPI Light/Dark. Physical multi-monitor hot-DPI plug remains unexercised on single-display host.)*
