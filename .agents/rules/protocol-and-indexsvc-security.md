---
trigger: glob
globs: src/protocol/**, src/ipc/**, src/indexsvc/**, src/setup/**
---

# Protocol, IPC, Setup & Service Security Invariants

Reference: `openspec/changes/establish-architecture-foundation/design.md` (D1-D6 and Risks).

## Process & IPC Boundaries
- **Two named-pipe seams only** (no other kernel-object types):
  1. `Engine <-> Service` (`FastFilesEngine` <-> `FastFilesIndexSvc` under `LocalSystem`): hardened elevation boundary.
  2. `Engine <-> UI`: same-privilege control plane only.
- `PipeListener` (`src/ipc/`) uses `FILE_FLAG_FIRST_PIPE_INSTANCE` on the first pipe instance and caller-supplied `SECURITY_ATTRIBUTES`.
- `FastFilesIndexSvc` (`src/indexsvc/`) is an intentionally stateless constrained broker: thin relay for raw MFT/USN bytes with no index and no query parsing.

## Closed Command Protocol & Handle Scoping
- `src/protocol/include/ffprotocol/Commands.h` is the source of truth for the closed `MessageType` enum (`Handshake`, `EnumerateVolumes`, `StartVolumeScan`, `OpenUsnJournal`, `StopVolumeScan`, `CloseUsnJournal`, `Heartbeat`, plus streaming scan/journal responses). Never add a generic "open this path/handle" primitive.
- `VolumeId` and `JournalId` are service-assigned, opaque, and scoped to the creating connection (`ConnectionRegistry`); `Stop`/`Close` from another connection must be rejected.

## Frame & Parser Hardening
- Enforce the single protocol-wide `kMaxFrameSize` (1 MiB in `src/protocol/include/ffprotocol/Frame.h`) **before any allocation** using `uint64_t`/`size_t` arithmetic (never `uint32_t` arithmetic).
- Cross-validate batch record counts against bytes received before parsing any record; out-of-range length-prefixed fields reject the whole record/batch (never silently clamp).
- Treat raw on-disk NTFS attribute bytes as fully untrusted.
- Never forward file content: `MftParser` forwards only `$STANDARD_INFORMATION` and `$FILE_NAME`, never `$DATA`.
- Keep `tests/protocol/test_fuzz.cpp` updated whenever protocol or snapshot parsing changes.

## Authentication, SCM & DLL Hardening
- **Symmetric mutual authentication:** Both peers verify the peer image path (under the ACL-locked install directory) AND the pinned Authenticode signature thumbprint (`src/setup/`), re-validated periodically on long-lived connections. Production Release builds remain fail-closed without authorized pins (`FASTFILES_ENGINE_SIGNATURE_THUMBPRINT`, `FASTFILES_INDEX_SVC_SIGNATURE_THUMBPRINT`).
- **No SCM control rights to clients:** `FastFilesUsers` receives `SERVICE_QUERY_STATUS`/`SERVICE_QUERY_CONFIG` only, never start/stop; the service self-heals via binary-hash staleness detection + SCM failure actions.
- **DLL hardening:** Call `SetDefaultDllDirectories` before any `LoadLibrary`, and use `LOAD_LIBRARY_SEARCH_SYSTEM32`, fully-qualified paths, or static linking.
