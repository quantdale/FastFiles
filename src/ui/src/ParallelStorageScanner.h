#pragma once

#include "StorageTree.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace ffui {

// Multi-threaded, cloud-placeholder-safe directory scanner built on
// FileFullDirectoryInfo (with automatic FindFirstFileExW fallback on exotic
// filesystems). Scans entire drives without artificial file caps, never opens
// individual files, never hydrates OneDrive/cloud placeholders, and skips
// reparse-point subdirectories to prevent symlink/junction loops.
class ParallelStorageScanner {
public:
    struct ScanOptions {
        uint32_t workerThreads = 0;           // 0 = auto (clamp(hardware_concurrency, 4, 8))
        uint32_t progressIntervalMs = 150;    // cheap atomic counter tick cadence in milliseconds
        uint32_t snapshotIntervalMs = 750;    // full progressive StorageTree snapshot cadence in milliseconds
        bool useAllocatedForOrder = false;    // sort order for rollups & leaderboards
        bool emitProgressiveSnapshots = true; // publish progressive StorageTree snapshots while scanning
    };

    using ProgressCallback = std::function<void(
        uint64_t filesScanned,
        uint64_t foldersScanned,
        uint64_t totalBytes,
        std::shared_ptr<const StorageTree> progressiveSnapshot)>;

    ParallelStorageScanner();
    ~ParallelStorageScanner();

    ParallelStorageScanner(const ParallelStorageScanner&) = delete;
    ParallelStorageScanner& operator=(const ParallelStorageScanner&) = delete;

    // Starts an asynchronous parallel scan of rootPath. Cancels and joins any
    // previously active scan before starting. Returns false if rootPath is empty.
    bool StartScan(const std::wstring& rootPath,
                   ProgressCallback callback,
                   const ScanOptions& options = {});

    // Signals instant cooperative cancellation. Safe to call from any thread,
    // including inside ProgressCallback.
    void Cancel() noexcept;

    // Signals cancellation and joins the coordinator and all worker threads.
    void CancelAndWait();

    // Waits for the currently running scan to complete naturally.
    void Wait();

    // Synchronous convenience helper that runs a complete scan and returns the
    // finalized StorageTree.
    [[nodiscard]] static std::shared_ptr<const StorageTree> ScanSync(
        const std::wstring& rootPath,
        const ScanOptions& options = {});

    [[nodiscard]] bool IsScanning() const noexcept;
    [[nodiscard]] uint64_t FilesScanned() const noexcept;
    [[nodiscard]] uint64_t FoldersScanned() const noexcept;
    [[nodiscard]] uint64_t BytesScanned() const noexcept;

private:
    struct Session;

    void JoinCoordinator();

    mutable std::mutex lifecycleMutex_;
    std::shared_ptr<Session> activeSession_;
    std::thread coordinatorThread_;
};

} // namespace ffui
