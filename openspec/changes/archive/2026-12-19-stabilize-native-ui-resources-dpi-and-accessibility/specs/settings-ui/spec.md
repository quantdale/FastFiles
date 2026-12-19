## ADDED Requirements

### Requirement: SettingsDialog supports complete keyboard navigation, non-overlapping layout, full save propagation, and safe teardown

All interactive controls on all six `SettingsDialog` pages MUST have `WS_TABSTOP`, inline editors MUST activate via Enter/F2 as well as double-click, no controls may overlap at 96–192 DPI, OK MUST propagate Search/Preview/Density settings immediately, `app.settings` MUST bind `Ctrl+,`, and `RequestVolumeStatus` callbacks MUST be guarded against dialog destruction.

#### Scenario: Keyboard-only Tab traversal and closing Settings while RequestVolumeStatus is in flight
- **WHEN** a user tabs through all controls on each Settings page or closes Settings before an async `RequestVolumeStatus` reply arrives
- **THEN** every interactive control is reachable via keyboard and the late callback observes the dead lifetime token without use-after-free
