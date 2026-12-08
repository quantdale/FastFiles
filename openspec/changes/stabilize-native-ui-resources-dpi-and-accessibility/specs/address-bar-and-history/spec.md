## ADDED Requirements

### Requirement: NavigationChrome displays distinct Back/Forward glyphs, accessible button names, and stable tab HWNDs

`NavigationChrome` MUST render Forward with Segoe MDL2 `\uE72A` (right arrow), assign accessible names to Back/Forward/Up/Settings/New Tab buttons, reuse tab HWNDs in-place on `Refresh()`, and apply `bodyFont_` to `addressEdit_`.

#### Scenario: Forward button renders right arrow and Refresh preserves tab focus
- **WHEN** `NavigationChrome` paints the Forward button and `Refresh()` updates tab labels
- **THEN** Forward renders `\uE72A` (distinct from Back `\uE72B`), all icon buttons have non-empty accessible names, and existing tab HWNDs remain valid without dropping focus
