#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "ffindexstore/Identity.h"
#include "ffprotocol/Settings.h"
#include "ffprotocol/SnapshotFormat.h"

#include "IndexPipeline.h"

namespace ffengine {

// Unprivileged background volume indexer for degraded mode (when
// FastFilesIndexSvc is not active). Walks enabled local fixed drives via
// GetFileInformationByHandleEx(FileIdFullDirectoryInfo) with
// FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_NO_RECALL (strictly
// cloud-placeholder safe, zero file hydration), prioritizing %USERPROFILE%
// and top-level drive entries via a two-tier priority BFS queue so user
// folders become searchable within seconds while progressively publishing
// snapshots into UiServer.
class BackgroundVolumeCrawler {
public:
    using ProgressPublishCallback =
        std::function<void(ffindexstore::VolumeRowId, ffprotocol::PooledSnapshotMap)>;

    explicit BackgroundVolumeCrawler(IndexPipeline& pipeline);
    ~BackgroundVolumeCrawler();

    BackgroundVolumeCrawler(const BackgroundVolumeCrawler&) = delete;
    BackgroundVolumeCrawler& operator=(const BackgroundVolumeCrawler&) = delete;

    // Must be set before Start(). Invoked outside internal locks whenever
    // progressive snapshot publication triggers (every ~1.5s, when priority
    // user folders finish, and on volume completion).
    void SetProgressPublishCallback(ProgressPublishCallback callback);

    void Start();
    void Stop();

    // Immediately yields crawling when FastFilesIndexSvc becomes active, and
    // resumes crawling if the privileged service disconnects.
    void PauseForPrivilegedService(bool privilegedActive);

    // Mirrors VolumeSessionManager's transient global/per-volume pause state
    // (scope == 0 for global, or uppercase drive letter).
    void SetIndexingPaused(uint8_t scope, bool paused);

    // Reloads volume enablement and include/exclude rules and triggers a
    // fresh crawl pass when not paused by the privileged service.
    void ReloadSettings();
    void ReloadSettings(std::vector<ffprotocol::VolumeSetting> volumes);

    bool IsRunning() const noexcept { return running_.load(std::memory_order_acquire); }
    bool IsPausedForPrivilegedService() const noexcept {
        return privilegedActive_.load(std::memory_order_acquire);
    }

private:
    enum class CrawlOutcome : uint8_t {
        Completed,
        Yielded,
        Failed,
    };

    void WorkerLoop();
    CrawlOutcome CrawlVolume(wchar_t driveLetter, const ffprotocol::VolumeSetting& volumeSetting,
                             uint64_t expectedConfigGeneration);
    bool ShouldYield(wchar_t driveLetter, uint64_t expectedConfigGeneration) const;
    bool IsVolumePausedLocked(wchar_t driveLetter) const;
    void PublishProgress(ffindexstore::VolumeRowId volumeId, wchar_t driveLetter);

    IndexPipeline& pipeline_;
    ProgressPublishCallback onProgressPublish_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<ffprotocol::VolumeSetting> configuredVolumes_;
    bool settingsLoaded_ = false;
    std::set<wchar_t> pausedVolumes_;
    uint64_t configGeneration_ = 1;
    bool crawlPending_ = true;

    std::atomic<bool> running_{false};
    std::atomic<bool> privilegedActive_{false};
    std::atomic<bool> globalPaused_{false};
    std::thread workerThread_;
};

} // namespace ffengine
