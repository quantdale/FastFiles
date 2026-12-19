## Context

`FastFiles.exe` is a native Win32 + Direct2D/DirectWrite/DirectComposition desktop shell built around the locked `Native Precision Workspace` token system (`UITheme.h`) and 33+ headless layout/state seams (`src/ui/include/ffui/`). This change repairs all confirmed GPU/COM resource, idle-CPU, per-monitor DPI, preview-safety, and accessibility/UIA defects while preserving the existing token palette and Column-View-first architecture (Owner Decision #6).

## Decisions

### D1 — Unconditional D2D device-loss invalidation and WARP fallback
- **Why:** `ColumnView::SetDarkTheme(darkTheme_)` short-circuits when `darkTheme_` is unchanged, leaving dead GPU brushes after `D2DERR_RECREATE_TARGET`; `Renderer::BeginFrame` crashes if hardware device creation fails.
- **Design:** Add `ColumnView::InvalidateDeviceResources()` unconditionally resetting all D2D brushes/formats/state caches and `resourcesCreated_ = false`, invoked by both `WindowShell::MarkDeviceDirty()` and `SetDarkTheme()` on theme change. In `Renderer::CreateDeviceChain()`, fall back to `D3D_DRIVER_TYPE_WARP` if hardware creation fails; in `BeginFrame()`, attempt `RecreateDeviceChain()` if `!d2dContext_` and return `nullptr` cleanly on failure so `WindowShell::Render()` skips drawing safely.

### D2 — Zero COM/GDI ref leaks, zero idle repaint loop, and off-UI-thread details I/O
- **Why:** Raw `ID2D1Bitmap1*` (`ColumnView`) and `IImageList*` (`SearchPanel`) leak a COM ref every row every frame; `HoverAnimating()` keeps the 16 ms timer running permanently whenever hovered; `RenderDetails` runs `GetFileAttributesExW` inline in `WM_PAINT` and retries infinitely on failure.
- **Design:** Receive `IconCache::Get()` into `ComPtr<ID2D1Bitmap1>` and cache `ComPtr<IImageList>` per `SearchPanel`; change `ColumnView::HoverAnimating()` to return `hoverOpacity_.IsAnimating()`; track `attributesCacheAttemptedPath_` separately from validity and move attribute + `SHGetFileInfoW` resolution off the UI thread; expose lightweight `EngineClient::HasPersistentCoverage()` so hidden `SearchPanel` skips re-parsing snapshots; insert `IWICFormatConverter` (`GUID_WICPixelFormat32bppPBGRA`) in `IconCache::ConvertPendingIcon`.

### D3 — UI DLL hardening and navigation/sidebar state integrity
- **Why:** `FastFiles.exe` omits `SetDefaultDllDirectories` and calls bare `LoadLibraryW("uxtheme.dll")`; sidebar clicks from Home leave `homePane_[active]` set; `NavigationSidebar` leaks `SetCapture`; `SetDualPane(false)` wipes promoted Pane 1 when Pane 0 was Home.
- **Design:** Call `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)` first in `wWinMain` and `LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)` in `UiComponents.h`. Route sidebar filesystem targets through `WindowShell::NavigateToLocation()`, unconditionally call `ReleaseCapture()` in `NavigationSidebar` `WM_LBUTTONUP`, copy `homePane_[1]`/`homeFocus_[1]` when promoting Pane 1 in `SetDualPane(false)`, and target `ActiveColumns()` in `ShowUnavailableLocation()`.

### D4 — Cloud-placeholder-safe, bounded Preview
- **Why:** Auto-previewing cloud-only files triggers OneDrive/iCloud network downloads; oversized files leave `preview_ == nullptr` which paints `"Loading preview…"` permanently; 0-byte `.txt` fails `MultiByteToWideChar`; huge text/image files allocate up to 64 MiB unscaled.
- **Design:** Refuse automatic preview I/O when `(attributes & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN)) != 0` and display explicit `PreviewState::CloudPlaceholder` ("Cloud-only file — open to download"); publish `PreviewResult{PreviewKind::None, PreviewState::TooLarge}` when size exceeds `maxAutoPreviewBytes`; always call `RequestFileType`; return empty `Ready` for 0-byte `.txt`; cap inline text read to 512 KiB and scale WIC bitmaps via `IWICBitmapScaler` to preview bounds before `CopyPixels`.

### D5 — Per-monitor DPI consistency (`UiDpiScaleForWindow`) and DIP rendering
- **Why:** Mixing `GetDpiForSystem()` (`UITheme.h`) with `GetDpiForWindow()` (`Renderer`) breaks secondary monitors with different scale factors; `SearchPanel::PaintSearchEdit`, `crossFadeBitmap_`, and `RenderGallery` pass physical pixels into DIP D2D calls.
- **Design:** Add `UiDpiScaleForWindow(HWND)` using `GetDpiForWindow(hwnd)` with system fallback and thread window DPI through `WindowShell`, `IconCache`, `NavigationChrome`, `NavigationSidebar`, `SearchPanel`, `StorageAnalysis`, `CommandPalette`, and `SettingsDialog`; rebuild GDI fonts on `WM_DPICHANGED`; convert physical `client` rects to DIPs in `PaintSearchEdit`, `crossFadeBitmap_`, and `RenderGallery`.

### D6 — Complete keyboard, UIA, High Contrast, and reduced-motion polish
- **Why:** Visual and code audits confirmed Forward button renders `\uE72B` (left arrow), `NavigationSidebar` has zero UIA/Tab/scroll/collapse, `SettingsDialog` lacks `WS_TABSTOP` and has overlapping controls + async teardown UAF, `TreemapView` violates post-lock UIA notification and ignores High Contrast, and progress animations ignore `SystemAnimationsEnabled()`.
- **Design:** Change `kForwardId` glyph to `\uE72A`, set accessible names on `NavigationChrome` icon buttons, reuse tab HWNDs in-place, and set `bodyFont_` on `addressEdit_`; add UIA provider, Tab stop, vertical scrolling, and collapse toggle to `NavigationSidebar`; fix `SettingsDialog` `WS_TABSTOP`, Enter/F2 inline editors, vertical spacing & `Scaled()` columns, High Contrast `GetSysColor`, full `onChanged` propagation, shared-atomic lifetime guard for `RequestVolumeStatus`, and `Ctrl+,` binding; release `uiaMutex_` before `navigate_()` and use `FindSnapshotDirectory` + High Contrast + keyboard traversal in `TreemapView`; apply `SearchButtonUiaProvider` to `StorageAnalysis` `back_`/`up_`; fix `CommandPalette` font (`-Scaled(kFontSizeBody)`) and High Contrast category/shortcut rendering; clip `DrawUiStatePanel`, gate progress timers on `SystemAnimationsEnabled()`, and theme + `WM_KILLFOCUS`-dismiss `inlineRename_`.

## Non-goals

No List/Grid views (Owner Decision #6), no Quick Look / Shell `IPreviewHandler` (Wave 4 Change 7), and no redesign of `UITheme.h` color tokens.
