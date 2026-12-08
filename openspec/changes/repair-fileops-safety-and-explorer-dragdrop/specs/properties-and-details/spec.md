## ADDED Requirements

### Requirement: Multi-item Properties opens Windows multi-file properties dialog

Invoking `item.properties` when multiple items are selected MUST invoke `SHMultiFileProperties` (creating an `IDataObject` for the selected items) rather than silently doing nothing.

#### Scenario: User invokes Properties on three selected files
- **WHEN** three files are selected and `item.properties` is executed
- **THEN** Windows multi-file Properties is invoked for the full selection rather than returning silently
