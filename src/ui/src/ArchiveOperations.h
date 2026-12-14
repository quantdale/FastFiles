#pragma once

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

namespace ffui {

struct ArchiveOperationResult {
    bool succeeded = false;
    std::wstring summary;
    std::wstring outputPath;
};

// Returns true if the filename extension is a supported extractable archive (.zip/.tar/.gz/.tgz).
bool IsSupportedArchivePath(const std::wstring& path);

// Runs ZIP compression in a detached background worker using the Windows
// system tar.exe (`%SystemRoot%\System32\tar.exe -a -cf`). Invokes `onComplete`
// on the worker thread (caller should PostMessage to UI thread).
void CompressToZipAsync(const std::vector<std::wstring>& sourcePaths,
                        const std::wstring& destinationDirectory,
                        std::function<void(ArchiveOperationResult)> onComplete);

// Extracts an archive into a subfolder in `destinationDirectory` after verifying
// no Zip Slip traversal entries exist.
void ExtractArchiveAsync(const std::wstring& archivePath,
                         const std::wstring& destinationDirectory,
                         std::function<void(ArchiveOperationResult)> onComplete);

} // namespace ffui
