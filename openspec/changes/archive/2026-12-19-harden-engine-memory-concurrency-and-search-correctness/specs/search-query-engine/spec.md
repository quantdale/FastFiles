## ADDED Requirements

### Requirement: Date filters convert local calendar days to UTC FILETIME and query/tie-break/history semantics are exact

`ParseDateFilter` (`LocalDayStart`, `ParseDay`) MUST convert local calendar boundaries to UTC `FILETIME` via `TzSpecificLocalTimeToSystemTime` + `SystemTimeToFileTime`, accept uppercase/lowercase `d`/`D`, and guard day-count underflow. File `kind:` filters MUST exclude directories, `ext:` MUST use ordinal case-folding, `name:` MUST populate `primaryTerm`, `ResultLess` MUST include ordinal name tie-breaking, `ExecuteSearchViews` MUST honor `persistentOnly`, `Path` helpers MUST normalize 2-char drive roots and `/`, and `SearchHistory::Save` MUST use exclusive `CREATE_NEW` temp replacement with bounded `Load`.

#### Scenario: Non-UTC timezone modified:today matches a file saved one second ago
- **WHEN** the host timezone is UTC+8 at 02:00 local time (or UTC-8 at 18:00 local time) and a file is saved now
- **THEN** `modified:today` and `modified:>1d` match the file's UTC `modifiedTime` accurately
