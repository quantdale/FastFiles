## ADDED Requirements

### Requirement: Redacted diagnostic bundle export preserves privacy for paths containing spaces and non-ASCII characters

`ExportDiagnosticBundle(dest, false)` MUST redact complete filesystem paths including spaces and non-ASCII characters, write valid UTF-8 output, and bound memory consumption when reading `diagnostics.log`.

#### Scenario: Path with spaces and Unicode characters is fully redacted in UTF-8 support bundle
- **WHEN** a diagnostic event records `path=C:\Program Files\My Secret\Ümlaut report.docx` and `ExportDiagnosticBundle(dest, false)` runs
- **THEN** zero literal path segments appear in the exported file and non-ASCII diagnostic metadata is preserved as valid UTF-8
