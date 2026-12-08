#pragma once

#include <windows.h>

#include <string>

namespace ffsetup {

// Returns true iff `sid` is LocalSystem (S-1-5-18) or BUILTIN\Administrators (S-1-5-32-544).
bool IsTrustedAdminSid(PSID sid) noexcept;

// Creates (if absent) and hardens `path` as a non-reparse directory using
// handle-based security verification (FILE_FLAG_BACKUP_SEMANTICS |
// FILE_FLAG_OPEN_REPARSE_POINT).
//
// When `enforceAdminOwner` is true, creates with an admin-only DACL, verifies
// or resets the owner to BUILTIN\Administrators / LocalSystem with a protected
// admin-only DACL via handle-based SetSecurityInfo, and fails closed if the
// directory is a reparse point or cannot be secured.
//
// When `enforceAdminOwner` is false (portable non-elevated test fixtures),
// rejects reparse points and verifies the path is a real directory.
bool EnsureHardenedDirectory(const std::wstring& path, bool enforceAdminOwner) noexcept;

// Opens `dirPath\fileName` for atomic append (FILE_APPEND_DATA) with
// FILE_FLAG_OPEN_REPARSE_POINT after verifying `dirPath` via
// EnsureHardenedDirectory and confirming via GetFinalPathNameByHandleW that
// the opened file is not a reparse point and is strictly confined inside
// `dirPath`. Returns INVALID_HANDLE_VALUE on any violation.
HANDLE OpenConfinedLogFile(const std::wstring& dirPath,
                           const std::wstring& fileName,
                           bool enforceAdminOwner) noexcept;

// Deletes `rootPath` and its contents using handle-bound reparse-safe
// FileDispositionInfoEx deletion (never following child junctions/symlinks).
// When `requireAdminOwner` is true, refuses to delete unless `rootPath` is a
// non-reparse directory owned by LocalSystem or BUILTIN\Administrators.
bool DeleteDirectoryTreeSafe(const std::wstring& rootPath, bool requireAdminOwner) noexcept;

} // namespace ffsetup
