## ADDED Requirements

### Requirement: Trigram acceleration applies to multi-term, literal-plus-filter, and hybrid hot-plus-cold queries with exact canonical parity

When a query contains at least one eligible >=3-char ASCII literal term alongside additional terms or metadata/extension filters, or when some volumes are resident and others are cold, `IndexPipeline::SearchIndexedReadPlane` MUST accelerate resident volumes via trigram candidate generation while verifying every survivor through the canonical matcher and streaming cold volumes durably.

#### Scenario: Literal-plus-extension and mixed hot/cold searches match canonical linear scan identically
- **WHEN** `SearchIndexed` runs `report ext:pdf` or `foo bar` across one resident volume and one evicted volume
- **THEN** the resident volume uses trigram candidate generation, the cold volume streams from SQLite, and the combined result set and ordering are 100% identical to the canonical unaccelerated scan
