## ADDED Requirements

### Requirement: Sidebar navigation exits Home cleanly, releases mouse capture, and exposes UIA/keyboard/scroll/collapse

Clicking any Drive, Known Folder, or Bookmark in `NavigationSidebar` while on Home MUST route through `WindowShell::NavigateToLocation()` and clear Home mode. `NavigationSidebar` `WM_LBUTTONUP` MUST unconditionally call `ReleaseCapture()` when holding capture, and `NavigationSidebar` MUST provide a UIA provider, keyboard Tab stop, vertical scrolling, and a collapse toggle.

#### Scenario: Clicking a drive in NavigationSidebar from Home switches to Column View and releases capture
- **WHEN** the active tab is on Home and the user clicks `C:\` in `NavigationSidebar`
- **THEN** Home exits, Column View displays `C:\` with synchronized breadcrumbs, and `GetCapture()` is `nullptr` after mouse-up
