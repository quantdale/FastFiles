#pragma once

#include <windows.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ffui {

struct ArchiveOperationResult {
    bool succeeded = false;
    std::wstring summary;
    std::wstring outputPath;
};

// Returns true if the filename extension is a supported extractable archive
// (.zip/.tar/.gz/.tgz/.jar/.nupkg/.whl).
bool IsSupportedArchivePath(const std::wstring& path);

// Owns background archive worker threads and active tar.exe child processes so
// all workers are cleanly cancelled and joined on teardown (zero detached threads).
class ArchiveWorker {
public:
    ArchiveWorker() = default;
    ~ArchiveWorker();

    ArchiveWorker(const ArchiveWorker&) = delete;
    ArchiveWorker& operator=(const ArchiveWorker&) = delete;

    void CompressToZipAsync(const std::vector<std::wstring>& sourcePaths,
                            const std::wstring& destinationDirectory,
                            std::function<void(ArchiveOperationResult)> onComplete);

    void ExtractArchiveAsync(const std::wstring& archivePath,
                             const std::wstring& destinationDirectory,
                             std::function<void(ArchiveOperationResult)> onComplete);

    // Signals cancellation, terminates any active child tar.exe processes, and
    // joins all tracked worker threads. Safe to call during WM_DESTROY.
    void CancelAndJoin();

private:
    struct TrackedWorker {
        std::jthread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };

    void LaunchTask(std::function<void(const std::atomic<bool>&)> task);

    std::mutex mutex_;
    std::atomic<bool> cancelled_{false};
    bool destroying_ = false;
    std::vector<TrackedWorker> workers_;
    std::vector<HANDLE> activeProcesses_;
};

// Runs ZIP compression in a tracked background worker using the Windows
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

// Cancels and joins all workers launched via the free CompressToZipAsync /
// ExtractArchiveAsync helpers.
void CancelAndJoinArchiveOperations();

} // namespace ffui
