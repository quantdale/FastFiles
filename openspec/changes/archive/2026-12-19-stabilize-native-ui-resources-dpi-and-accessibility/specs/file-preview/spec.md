## ADDED Requirements

### Requirement: Preview never force-hydrates cloud placeholders, never stalls on oversized files, and bounds decode memory

Selecting a file bearing `FILE_ATTRIBUTE_OFFLINE`, `FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS`, or `FILE_ATTRIBUTE_RECALL_ON_OPEN` MUST NOT open or read file bytes automatically and MUST display a cloud-placeholder state. Files exceeding `maxAutoPreviewBytes` MUST display `PreviewState::TooLarge` (never `"Loading preview…"`), 0-byte `.txt` files MUST display `PreviewState::Ready` (empty), `RequestFileType` MUST run even when preview is skipped, and `RenderDetails` MUST NOT invoke blocking `GetFileAttributesExW` inside `WM_PAINT`.

#### Scenario: Cloud-only file and oversized file display truthful terminal states without hydration or WM_PAINT blocking
- **WHEN** the user selects a file with `FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS` or a file larger than `maxAutoPreviewBytes`
- **THEN** zero file-content bytes are read for the cloud file, the oversized file shows `"Preview too large"` (not `"Loading preview…"`), and `WM_PAINT` performs zero synchronous `GetFileAttributesExW` calls
