## ADDED Requirements

### Requirement: USN V2 wire framing rejects V3-only mask bits and downgrades live enriched batches cleanly

`ParseUsnDeltaV2Batch` MUST reject `kUsnFieldAllocatedSizeBytes` (bit 7), `UpgradeUsnDeltaV2` MUST preserve bit 7 as absent, and `DowngradeUsnDeltaV3` MUST strip bit 7 so `{2,0}` peers receive live enriched updates without silent batch drops.

#### Scenario: Malformed USN V2 frame with allocated-size bit is rejected and valid V3 batch downgrades to V2
- **WHEN** a V2 frame sets bit 7 (`kUsnFieldAllocatedSizeBytes`)
- **THEN** `ParseUsnDeltaV2Batch` rejects the frame; and when the service sends an MFT-enriched V3 batch to a negotiated `{2,0}` peer, `DowngradeUsnDeltaV3` strips bit 7 and delivers the updated entry rather than dropping the record

### Requirement: Protocol and snapshot parsers enforce strict boolean, key-uniqueness, and allocation bounds

`ParseSnapshot` MUST reject duplicate directory keys, non-0/1 boolean bytes, and `allocatedSizeKnown == false && allocatedSizeBytes != 0`; `ParseIndexedSearchResponse{,V2}` MUST bound `candidates.reserve` against remaining payload bytes and reject non-empty candidates when status is not `Completed`.

#### Scenario: Malformed snapshot or non-Completed search response with candidates is rejected
- **WHEN** a snapshot contains duplicate directory keys or an `IndexedSearchResponse` with status `Unavailable` carries candidate records
- **THEN** parsing fails closed and returns an error without over-allocating memory
