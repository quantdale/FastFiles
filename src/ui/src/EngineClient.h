#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>

#include "ffprotocol/SnapshotFormat.h"
#include "ffprotocol/StorageSnapshotFormat.h"
#include "ffprotocol/UiProtocol.h"

namespace ffui {

struct SnapshotReadResult {
    uint64_t generation = 0;
    std::map<std::wstring, ffprotocol::SnapshotDirectory> directories;
};

// recovery-degraded-browsing D2: the UI-side connection lifecycle states.
// Starting covers both the initial launch and reconnects after a drop;
// after a bounded number of attempts the state becomes Unavailable and the
// management thread parks until RetryConnect() (badge click) or Stop().
enum class EngineConnectionState : uint8_t {
    Starting,   // attempting to launch/connect (initial + bounded retries)
    Connected,  // control pipe connected and snapshot mapped
    Unavailable // gave up after the bounded attempt cycle
};

// Task 5.2: the UI's client connection to FastFilesEngine's same-privilege
// control pipe. Subscribes to snapshot-generation notifications, requests
// directory enumeration/watching, and reads the published snapshot
// directly out of shared memory (zero IPC round trip per read).
//
// Also implements the "lazy start" half of task 4.1: if the engine isn't
// reachable yet (the per-user Scheduled Task may not have fired this
// session, or this is the very first run before the next logon), the UI
// launches FastFilesEngine.exe directly rather than waiting. The engine is
// located deterministically (see EngineDiscovery.h) and connection attempts
// are bounded (design D2) -- the UI never silently retries forever.
class EngineClient {
public:
    ~EngineClient();

    using GenerationCallback = std::function<void(uint64_t generation)>;
    // `state` is the local connection lifecycle; `privilegedPathActive`
    // mirrors the engine's EngineStatus report (index service reachable).
    using StatusCallback = std::function<void(EngineConnectionState state, bool privilegedPathActive)>;
    using DirectoryErrorCallback = std::function<void(const std::wstring& path, ffprotocol::DirectoryErrorReason reason)>;
    using UnavailableVolumesCallback =
        std::function<void(std::vector<ffprotocol::UnavailableVolumeRecord>)>;
    using ForgetUnavailableVolumeCallback =
        std::function<void(ffprotocol::ForgetUnavailableVolumeResultPayload)>;
    using FolderAggregateCallback =
        std::function<void(uint64_t requestId, ffprotocol::FolderAggregateStatus status, uint64_t itemCount,
                           uint64_t totalSizeBytes, uint64_t totalAllocatedSizeBytes,
                           uint64_t allocatedBytesKnownCount, uint64_t allocatedBytesTotalCount)>;
    using VolumeStatusCallback = std::function<void(std::vector<ffprotocol::VolumeStatusRecord>)>;
    using IndexedSearchCallback = std::function<void(ffprotocol::IndexedSearchResponse)>;
    using StorageSnapshotCallback = std::function<void(
        uint64_t requestId,
        ffprotocol::StorageSnapshotStatus status,
        std::optional<ffprotocol::StorageSnapshotPayload> payload)>;

    void Start(GenerationCallback onNewGeneration, StatusCallback onStatus, DirectoryErrorCallback onDirectoryError,
               const std::wstring& pipeNameOverride = {});
    void Stop();

    // Asks the engine to enumerate and start watching `path`. The result
    // shows up either as a DirectoryErrorCallback invocation or as the
    // path appearing in the next snapshot generation (onNewGeneration).
    void RequestDirectory(const std::wstring& path);
    void ReloadIndexingConfig();
    void RequestUnavailableVolumes(UnavailableVolumesCallback callback);
    void ForgetUnavailableVolume(int64_t volumeRowId, ForgetUnavailableVolumeCallback callback);
    uint64_t RequestFolderAggregate(int64_t volumeRowId, uint64_t parentFrnLow, uint64_t parentFrnHigh, FolderAggregateCallback callback);
    // settings-and-appearance §7.3: requests the engine's current
    // per-volume index-health condition report for the settings UI's
    // Indexing page.
    void RequestVolumeStatus(VolumeStatusCallback callback);
    // settings-and-appearance §9.1: control-plane pause/resume, global
    // (scope == 0) or per-volume (uppercase drive letter). Fire-and-forget:
    // the resulting state is read back through RequestVolumeStatus.
    void SetIndexingPaused(uint8_t scope, bool paused);
    // Runs a bounded query against the durable engine projection. The
    // callback is invoked from the reader/connection thread; UI callers must
    // marshal back to their owner window.
    uint64_t RequestIndexedSearch(const std::wstring& query, uint8_t scope,
                                  const std::wstring& scopePath, uint8_t sortField,
                                  bool descending, uint32_t maxResults,
                                  IndexedSearchCallback callback);
    void CancelIndexedSearch(uint64_t requestId);
    uint64_t RequestStorageSnapshot(const std::wstring& scopePath, StorageSnapshotCallback callback);
    uint32_t ReleaseDirectoryWatches(const std::vector<std::wstring>& paths, uint32_t timeoutMs = 1000);
    uint64_t LastRequestId() const { return lastRequestId_.load(); }

    // Reads the most recently published snapshot directly out of the
    // mapped shared-memory section.
    std::optional<std::map<std::wstring, ffprotocol::SnapshotDirectory>> ReadSnapshot() const;
    // Same read with the committed generation, used by the browser freshness
    // model to reject an older/out-of-order mapping read.
    std::optional<SnapshotReadResult> ReadSnapshotWithGeneration() const;
    // Zero-copy generation-cached snapshot read: returns the immutable parsed
    // snapshot for the currently mapped generation, avoiding repeated parsing
    // of the shared-memory buffer at the same generation.
    std::shared_ptr<const SnapshotReadResult> ReadSnapshotCached() const;
    // Lightweight per-generation cached check for persistent volume coverage
    // (volumeRowId != 0), avoiding redundant full-snapshot re-parsing in hidden
    // surfaces on WM_APP_SNAPSHOT_UPDATED (FF-P2-22).
    bool HasPersistentCoverage() const;

    // Cloud-placeholder-safe local directory enumeration fallback
    // (FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_NO_RECALL +
    // FileFullDirectoryInfo) so the UI can browse any local directory
    // instantaneously even while FastFilesEngine is starting or offline.
    static std::optional<ffprotocol::SnapshotDirectory> EnumerateDirectoryLocalFallback(const std::wstring& path);

    // recovery-degraded-browsing 2.3: restarts the bounded connect cycle
    // from the Unavailable state (invoked by the status-chip retry
    // affordance). Safe to call from any thread at any time.
    void RetryConnect();

private:
    struct OwnedPipe {
        explicit OwnedPipe(HANDLE value) noexcept : handle(value) {}
        ~OwnedPipe();

        OwnedPipe(const OwnedPipe&) = delete;
        OwnedPipe& operator=(const OwnedPipe&) = delete;

        HANDLE handle = INVALID_HANDLE_VALUE;
    };
    using PipePtr = std::shared_ptr<OwnedPipe>;

    void ManagementLoop();
    bool ConnectAndSubscribe();
    void ReaderLoop();
    void InvalidationLoop();
    bool SendDirectoryRequest(const std::wstring& path);
    bool WriteCurrentFrame(uint16_t messageType, const void* payload = nullptr, uint32_t payloadSize = 0);
    // Closes the current control pipe while serializing against every writer.
    // The management thread owns connection replacement; keeping close and
    // WriteFrame under the same mutex prevents a disconnect from closing a
    // HANDLE that the invalidation worker is using.
    void ClosePipe();
    void FailIndexedSearchCallbacks();
    void FailStorageSnapshotCallbacks();
    // Fails every in-flight FolderAggregate callback with NotFound so a UI
    // folder-size cell never spins forever after the engine disconnects.
    void FailFolderAggregateCallbacks();
    // Fails any stranded volume/status callbacks when the control pipe drops.
    void FailVolumeAndStatusCallbacks();
    void FailReleaseWatchAcks();
    bool MapSnapshotGeneration(const std::wstring& sectionPrefix, uint64_t generation);
    void UnmapSnapshotSection();
    void LaunchEngineIfNotRunning(const std::wstring& pipeName);
    void SetConnectionState(EngineConnectionState state, bool privilegedPathActive);
    // Waits the reconnect cadence, interruptible by RetryConnect()/Stop().
    // Returns false when the client is stopping (caller should exit).
    bool WaitForRetryDelay();

    // Replays any pending config reload and pause overrides after reconnect.
    void ReplayPendingConfiguration();
    void CloseIsolatedJob();

    static constexpr size_t kMaxInvalidationQueueSize = 64;

    std::wstring enginePipeName_;
    bool isIsolatedPipe_ = false;
    HANDLE isolatedEngineJob_ = nullptr;
    std::mutex pipeStateMutex_;
    PipePtr pipe_;
    PipePtr connectingPipe_;
    // A failed writer cancels the reader before the management thread can
    // leave ReaderLoop. Retain that exact handle until ClosePipe() runs so a
    // failed write cannot leak the old connection.
    std::vector<PipePtr> retiredPipes_;

    mutable HANDLE mappingHandle_ = nullptr;
    mutable const uint8_t* mappedView_ = nullptr;
    mutable std::wstring snapshotSectionPrefix_;
    mutable uint64_t mappedGeneration_ = 0;
    mutable std::shared_ptr<const SnapshotReadResult> cachedSnapshot_;
    mutable uint64_t cachedCoverageGeneration_ = 0;
    mutable bool cachedPersistentCoverage_ = false;
    mutable std::mutex mappingMutex_;

    std::thread managementThread_;
    std::thread invalidationThread_;
    std::atomic<bool> running_{false};
    HANDLE shutdownEvent_{nullptr};
    // recovery-degraded-browsing D2: parked-wait state for the bounded
    // connect cycle (RetryConnect wakes it).
    std::atomic<bool> retryRequested_{false};
    std::mutex retryMutex_;
    std::condition_variable retryCv_;
    std::mutex writeMutex_;
    std::mutex invalidationMutex_;
    std::condition_variable invalidationCv_;
    std::deque<std::wstring> invalidationQueue_;
    std::atomic<uint64_t> lastRequestId_{0};
    std::atomic<uint64_t> announcedGeneration_{0};
    GenerationCallback onNewGeneration_;
    StatusCallback onStatus_;
    DirectoryErrorCallback onDirectoryError_;
    std::mutex volumeCallbackMutex_;
    struct PendingUnavailableVolumes {
        uint64_t token = 0;
        UnavailableVolumesCallback callback;
    };
    struct PendingForgetUnavailableVolume {
        uint64_t token = 0;
        int64_t volumeRowId = 0;
        ForgetUnavailableVolumeCallback callback;
    };
    std::deque<PendingUnavailableVolumes> unavailableVolumesCallbacks_;
    std::deque<PendingForgetUnavailableVolume> forgetUnavailableVolumeCallbacks_;
    uint64_t nextVolumeCallbackToken_ = 1;
    std::mutex aggregateCallbackMutex_;
    // Storage-analysis issues overlapping subtree requests concurrently; the
    // callback for each in-flight request is keyed by its request id so a
    // later request no longer overwrites an earlier one's callback.
    std::map<uint64_t, FolderAggregateCallback> aggregateCallbacks_;
    std::mutex volumeStatusCallbackMutex_;
    struct PendingVolumeStatus {
        uint64_t token = 0;
        VolumeStatusCallback callback;
    };
    std::deque<PendingVolumeStatus> volumeStatusCallbacks_;
    uint64_t nextVolumeStatusToken_ = 1;
    std::mutex replayConfigMutex_;
    bool pendingConfigReload_ = false;
    bool hasConfigReloaded_ = false;
    std::map<uint8_t, bool> desiredPausedStates_;
    std::mutex indexedSearchCallbackMutex_;
    std::map<uint64_t, IndexedSearchCallback> indexedSearchCallbacks_;
    std::mutex storageSnapshotCallbackMutex_;
    std::map<uint64_t, StorageSnapshotCallback> storageSnapshotCallbacks_;
    struct PendingReleaseAck {
        uint32_t releasedCount = 0;
        bool completed = false;
    };
    std::mutex releaseAckMutex_;
    std::condition_variable releaseAckCv_;
    std::map<uint64_t, std::shared_ptr<PendingReleaseAck>> releaseAckWaiters_;
};

} // namespace ffui
