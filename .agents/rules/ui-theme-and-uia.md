---
trigger: glob
globs: src/ui/**
---

# UI Theme, Layout Seams, Cloud-Placeholder Safety & UIA Rules

## Presentation Layer & Design Tokens
- Use the single Fluent-style token set in `src/ui/src/UITheme.h` (`GetUiTheme(bool dark)`, `UiMetrics`, `ToColorRef`, `ToD2DColor`, `gUiDarkTheme`, `UiSystemHighContrast()`) together with `UiStyle.h`, `UiAnimation.h` (`SystemAnimationsEnabled()`, `FloatAnimation`), `UiStatePalette.h`, `NativeChrome.h`, and `IconCache.h`.
- Never hardcode `RGB` or `GetSysColor` literals in new UI code except inside High-Contrast system fallbacks gated by `UiSystemHighContrast()`.
- Recover `D2DERR_RECREATE_TARGET` device loss in `Renderer` and fan out dirty-marking to consumers via the `ApplyTheme` pattern.

## Headless Layout Seams & Home / Quick Access
- Keep pure geometry, layout policy, settings page definitions, and UIA identity/event contracts in `src/ui/include/ffui/` (`ShellLayout.h`, `ResponsiveLayout.h`, `ChromeLayout.h`, `DetailsLayout.h`, `HomeLayout.h`, `StorageLayout.h`, `TreemapLayout.h`, `SearchLayout.h`, `SettingsPages.h`, `UiaSurface.h`, `UiaIdentity.h`, `UiaEvents.h`) so unit tests compile without a renderer.
- `NavigationLocation` (`src/ui/src/NavigationLocation.h`) distinguishes `FileSystem` vs. `Home`; a `Home` location's path is always empty and must never reach Win32 filesystem APIs. Home must remain fully functional in degraded mode.
- The UI reads the index exclusively via immutable generation-named memory-mapped snapshots (`EngineClient`) and the control pipe — never link `ffindexstore` into `FastFiles`.

## Cloud-Placeholder & Handle Safety
- Background, selection-driven, preview, thumbnail, and storage-analysis code (`Preview.cpp`, `QuickLookWindow.cpp`, `ThumbnailCache.cpp`, `StorageAnalysis.cpp`) must never trigger involuntary OneDrive/cloud placeholder hydration.
- `StorageAnalysis.cpp` enumerates metadata via `FindFirstFileExW` with `ExtendedLengthPath` and must not open file contents.
- Use `FILE_FLAG_OPEN_NO_RECALL` when opening files for preview/metadata and `SIIGBF_INCACHEONLY` for shell thumbnails of dehydrated placeholders; do not treat `FILE_ATTRIBUTE_UNPINNED` alone as online-only.

## UI Automation (UIA) Conventions
- Custom-rendered surfaces answer `WM_GETOBJECT` (`UiaRootObjectId`) via `UiaReturnRawElementProvider`. Never build accessibility-only state, pixel automation, or hidden test hooks.
- Providers depend only on the pure `ffui::UiaSurface` seam; actions route through real mutation paths and semantic events fire post-lock via `UiaEventRouter`.
- Runtime IDs (`src/ui/src/UiaRuntimeIds.h`) are namespace-scoped (pane, column path hash, item identity); stale elements self-verify identity on every access and return `UIA_E_ELEMENTNOTAVAILABLE` rather than retargeting another row.
- Flip the `UiaOwnerState` token dead before releasing providers (`WM_DESTROY` / surface destructor). Derive `BoundingRectangle` in physical screen pixels from live `UiaViewGeometry` (no 96-DPI assumptions).
