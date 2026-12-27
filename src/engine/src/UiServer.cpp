#include "UiServer.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <iterator>
#include <limits>
#include <objbase.h>
#include <thread>
#include <unordered_set>
#include <utility>

#include "ffipc/PipeFraming.h"
#include "ffprotocol/Diagnostics.h"
#include "ffprotocol/UiProtocol.h"
#include "ffsetup/Identifiers.h"

#include "DegradedModeEnumerator.h"

namespace ffengine {

namespace {

using ffprotocol::UiMessageType;

bool DefaultFrameWriter(HANDLE pipe, uint16_t messageType, const void* payload, uint32_t payloadSize) {
    return ffipc::WriteFrameOverlapped(
        pipe, messageType, payload, payloadSize,
        std::chrono::steady_clock::now() + std::chrono::seconds(5));
}

void DefaultPipeCanceller(HANDLE pipe) {
    if (pipe != INVALID_HANDLE_VALUE) {
        CancelIoEx(pipe, nullptr);
    }
}


ffprotocol::PooledSnapshotDirectory ToPooledSnapshotDirectory(const EnumerationResult& result) {
    // performance-closure-and-multisurface-acceleration 6.1: degraded and
    // watcher listings build the pooled model directly (names land in the
    // directory's own pool; no per-entry owning strings).
    ffprotocol::PooledSnapshotDirectoryBuilder builder;
    builder.SetStatus(static_cast<ffprotocol::DirectoryEnumerationStatus>(result.status));
    for (const auto& entry : result.entries) {
        // Unprivileged FileFullDirectoryInfo captures real on-disk
        // AllocationSize when supported; FindFirstFileEx fallback reports
        // allocatedSizeKnown = false so unknown is never rendered as 0 B.
        builder.AddEntry(entry.name, entry.isDirectory, entry.sizeBytes,
                         entry.allocatedSizeBytes, entry.allocatedSizeKnown,
                         entry.attributes, entry.creationTime,
                         entry.lastModifiedTime, 0, 0, 0, 0, 0);
    }
    return std::move(builder).Build();
}

} // namespace

UiServer::SearchCoordinator::Permit::Permit(std::shared_ptr<SearchCoordinator> owner)
    : owner_(std::move(owner)) {}

UiServer::SearchCoordinator::Permit::~Permit() {
    if (owner_ != nullptr) owner_->Release();
}

UiServer::SearchCoordinator::Permit::Permit(Permit&& other) noexcept
    : owner_(std::move(other.owner_)) {}

UiServer::SearchCoordinator::Permit& UiServer::SearchCoordinator::Permit::operator=(Permit&& other) noexcept {
    if (this == &other) return *this;
    if (owner_ != nullptr) owner_->Release();
    owner_ = std::move(other.owner_);
    return *this;
}

std::optional<UiServer::SearchCoordinator::Permit> UiServer::SearchCoordinator::Acquire(
    const std::function<bool()>& cancelled) {
    const auto isCancelled = [&cancelled] { return cancelled && cancelled(); };
    std::unique_lock<std::mutex> lock(mutex_);
    if (stopping_ || isCancelled()) return std::nullopt;
    if (active_ < maxActive_ && waiters_.empty()) {
        ++active_;
        peakActive_ = (std::max)(peakActive_, active_);
        return std::optional<Permit>(Permit(shared_from_this()));
    }
    if (waiters_.size() >= maxQueued_) {
        ++rejected_;
        return std::nullopt;
    }

    const auto waiter = std::make_shared<Waiter>();
    waiters_.push_back(waiter);
    for (;;) {
        condition_.wait(lock, [&] {
            return stopping_ || isCancelled() ||
                   (!waiters_.empty() && waiters_.front() == waiter && active_ < maxActive_);
        });
        if (stopping_ || isCancelled()) {
            const auto it = std::find(waiters_.begin(), waiters_.end(), waiter);
            if (it != waiters_.end()) waiters_.erase(it);
            const double waitMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - waiter->enqueuedAt).count();
            totalQueueWaitMs_ += waitMs;
            maxQueueWaitMs_ = (std::max)(maxQueueWaitMs_, waitMs);
            if (!stopping_) ++queuedCancellations_;
            condition_.notify_all();
            return std::nullopt;
        }
        if (!waiters_.empty() && waiters_.front() == waiter && active_ < maxActive_) {
            waiters_.pop_front();
            const double waitMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - waiter->enqueuedAt).count();
            totalQueueWaitMs_ += waitMs;
            maxQueueWaitMs_ = (std::max)(maxQueueWaitMs_, waitMs);
            ++active_;
            peakActive_ = (std::max)(peakActive_, active_);
            return std::optional<Permit>(Permit(shared_from_this()));
        }
    }
}

void UiServer::SearchCoordinator::Notify() {
    condition_.notify_all();
}

void UiServer::SearchCoordinator::Stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    condition_.notify_all();
}

void UiServer::SearchCoordinator::SetLimitsForTesting(const size_t maxActive,
                                                       const size_t maxQueued) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        maxActive_ = maxActive == 0 ? kMaxActive : maxActive;
        maxQueued_ = maxQueued == 0 ? kMaxQueued : maxQueued;
    }
    condition_.notify_all();
}

void UiServer::SearchCoordinator::Release() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_ != 0) --active_;
        ++completed_;
    }
    condition_.notify_all();
}

UiServer::SearchCoordinator::Stats UiServer::SearchCoordinator::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    Stats stats;
    stats.active = active_;
    stats.queued = waiters_.size();
    stats.peakActive = peakActive_;
    stats.completed = completed_;
    stats.queuedCancellations = queuedCancellations_;
    stats.rejected = rejected_;
    stats.totalQueueWaitMs = totalQueueWaitMs_;
    stats.maxQueueWaitMs = maxQueueWaitMs_;
    return stats;
}

UiServer::ClientConnection::ClientConnection(HANDLE pipe, FrameWriter frameWriter,
                                             PipeCanceller pipeCanceller,
                                             std::shared_ptr<SearchCoordinator> searchCoordinator)
    : pipe_(std::make_shared<OwnedPipe>(pipe)), frameWriter_(std::move(frameWriter)),
      pipeCanceller_(std::move(pipeCanceller)), searchCoordinator_(std::move(searchCoordinator)) {
    indexedSearchThread_ = std::thread(&ClientConnection::IndexedSearchWorker, this);
}

UiServer::ClientConnection::OwnedPipe::~OwnedPipe() {
    if (handle != INVALID_HANDLE_VALUE && handle != nullptr) {
        CloseHandle(handle);
    }
}

UiServer::ClientConnection::~ClientConnection() {
    Close();
}

bool UiServer::ClientConnection::Write(uint16_t messageType, const void* payload, uint32_t payloadSize) {
    // Serialize complete frames for this connection, but do not hold the
    // connection state lock while the external pipe write can block.
    std::lock_guard<std::mutex> writeLock(writeMutex_);
    PipePtr pipe;
    {
        std::lock_guard<std::mutex> stateLock(stateMutex_);
        if (closing_) {
            return false;
        }
        pipe = pipe_;
    }
    return pipe != nullptr && frameWriter_(pipe->handle, messageType, payload, payloadSize);
}

bool UiServer::ClientConnection::IsClosing() const noexcept {
    std::lock_guard<std::mutex> stateLock(stateMutex_);
    return closing_;
}

void UiServer::ClientConnection::StartBroadcastWorker(
    std::function<void(const std::shared_ptr<ClientConnection>&)> onDisconnect) {
    std::lock_guard<std::mutex> lock(broadcastMutex_);
    if (broadcastStopping_ || broadcastThread_.joinable()) {
        return;
    }
    onBroadcastDisconnect_ = std::move(onDisconnect);
    broadcastThread_ = std::thread(&ClientConnection::BroadcastWorker, this);
}

void UiServer::ClientConnection::EnqueueGenerationBroadcast(
    const uint64_t generationId, const std::shared_ptr<ClientConnection>& self) {
    {
        std::lock_guard<std::mutex> lock(broadcastMutex_);
        if (broadcastStopping_) return;
        selfWeak_ = self;
        hasPendingGeneration_ = true;
        pendingGenerationId_ = generationId;
    }
    broadcastCondition_.notify_one();
}

void UiServer::ClientConnection::EnqueueEngineStatusBroadcast(
    const ffprotocol::PrivilegedPathStatus status, const std::shared_ptr<ClientConnection>& self) {
    {
        std::lock_guard<std::mutex> lock(broadcastMutex_);
        if (broadcastStopping_) return;
        selfWeak_ = self;
        hasPendingEngineStatus_ = true;
        pendingEngineStatus_ = status;
    }
    broadcastCondition_.notify_one();
}

void UiServer::ClientConnection::EnqueueDirectoryErrorBroadcast(
    std::vector<uint8_t> payload, const std::shared_ptr<ClientConnection>& self) {
    {
        std::lock_guard<std::mutex> lock(broadcastMutex_);
        if (broadcastStopping_) return;
        selfWeak_ = self;
        if (pendingDirectoryErrors_.size() >= kMaxPendingDirectoryErrorBroadcasts) {
            pendingDirectoryErrors_.pop_front();
        }
        pendingDirectoryErrors_.push_back(std::move(payload));
    }
    broadcastCondition_.notify_one();
}

void UiServer::ClientConnection::BroadcastWorker() {
    for (;;) {
        bool sendStatus = false;
        ffprotocol::PrivilegedPathStatus engineStatus = ffprotocol::PrivilegedPathStatus::Unavailable;
        bool sendGeneration = false;
        uint64_t generationId = 0;
        std::vector<uint8_t> directoryErrorPayload;
        bool sendDirectoryError = false;
        {
            std::unique_lock<std::mutex> lock(broadcastMutex_);
            broadcastCondition_.wait(lock, [this] {
                return broadcastStopping_ || hasPendingEngineStatus_ || hasPendingGeneration_
                    || !pendingDirectoryErrors_.empty();
            });
            if (broadcastStopping_) {
                return;
            }
            if (hasPendingEngineStatus_) {
                sendStatus = true;
                engineStatus = pendingEngineStatus_;
                hasPendingEngineStatus_ = false;
            } else if (hasPendingGeneration_) {
                sendGeneration = true;
                generationId = pendingGenerationId_;
                hasPendingGeneration_ = false;
            } else if (!pendingDirectoryErrors_.empty()) {
                sendDirectoryError = true;
                directoryErrorPayload = std::move(pendingDirectoryErrors_.front());
                pendingDirectoryErrors_.pop_front();
            }
        }

        bool ok = true;
        if (sendStatus) {
            const ffprotocol::EngineStatusPayload payload{engineStatus};
            ok = Write(static_cast<uint16_t>(UiMessageType::EngineStatus), &payload, sizeof(payload));
        } else if (sendGeneration) {
            const ffprotocol::NewGenerationPayload payload{generationId};
            ok = Write(static_cast<uint16_t>(UiMessageType::NewGeneration), &payload, sizeof(payload));
        } else if (sendDirectoryError) {
            ok = Write(static_cast<uint16_t>(UiMessageType::DirectoryError),
                       directoryErrorPayload.data(),
                       static_cast<uint32_t>(directoryErrorPayload.size()));
        }

        if (!ok) {
            std::function<void(const std::shared_ptr<ClientConnection>&)> onDisconnect;
            std::shared_ptr<ClientConnection> self;
            {
                std::lock_guard<std::mutex> lock(broadcastMutex_);
                onDisconnect = onBroadcastDisconnect_;
                self = selfWeak_.lock();
                broadcastStopping_ = true;
            }
            if (onDisconnect && self != nullptr) {
                onDisconnect(self);
            }
            Cancel();
            return;
        }
    }
}

void UiServer::ClientConnection::Cancel() {
    CancelIndexedSearches();
    PipePtr pipe;
    {
        std::lock_guard<std::mutex> stateLock(stateMutex_);
        if (!closing_) {
            pipe = pipe_;
        }
    }
    if (pipe != nullptr) {
        // CancelIoEx is safe to issue from the server's stop thread and
        // unwinds either an overlapped read owned by HandleConnection or an
        // overlapped write owned by a notification/callback thread.
        pipeCanceller_(pipe->handle);
    }
}

void UiServer::ClientConnection::StartIndexedSearch(
    const ffprotocol::IndexedSearchRequest& request, const OnRequestIndexedSearch& handler) {
    // audit-remediation FF-AUDIT-06: keep the pipe reader free to consume a
    // cancel/superseding request while the projection search runs.
    const auto cancellation = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> lock(indexedSearchMutex_);
        if (indexedSearchStopping_) return;
        if (activeIndexedSearchCancellation_ != nullptr) {
            activeIndexedSearchCancellation_->store(true, std::memory_order_release);
        }
        if (pendingIndexedSearch_.has_value()) {
            pendingIndexedSearch_->cancellation->store(true, std::memory_order_release);
        }
        pendingIndexedSearch_ = IndexedSearchTask{request, handler, cancellation};
    }
    indexedSearchCondition_.notify_one();
    if (searchCoordinator_ != nullptr) searchCoordinator_->Notify();
}

bool UiServer::ClientConnection::CancelIndexedSearch(uint64_t requestId) {
    if (requestId == 0) return false;
    bool cancelled = false;
    {
        std::lock_guard<std::mutex> lock(indexedSearchMutex_);
        if (pendingIndexedSearch_.has_value() && pendingIndexedSearch_->request.requestId == requestId) {
            pendingIndexedSearch_->cancellation->store(true, std::memory_order_release);
            pendingIndexedSearch_.reset();
            cancelled = true;
        }
        if (activeIndexedSearchRequestId_ == requestId && activeIndexedSearchCancellation_ != nullptr) {
            activeIndexedSearchCancellation_->store(true, std::memory_order_release);
            cancelled = true;
        }
    }
    indexedSearchCondition_.notify_one();
    if (searchCoordinator_ != nullptr) searchCoordinator_->Notify();
    return cancelled;
}

void UiServer::ClientConnection::CancelIndexedSearches() {
    {
        std::lock_guard<std::mutex> lock(indexedSearchMutex_);
        if (activeIndexedSearchCancellation_ != nullptr) {
            activeIndexedSearchCancellation_->store(true, std::memory_order_release);
        }
        if (pendingIndexedSearch_.has_value()) {
            pendingIndexedSearch_->cancellation->store(true, std::memory_order_release);
            pendingIndexedSearch_.reset();
        }
    }
    indexedSearchCondition_.notify_one();
    if (searchCoordinator_ != nullptr) searchCoordinator_->Notify();
}

void UiServer::ClientConnection::IndexedSearchWorker() {
    for (;;) {
        IndexedSearchTask task;
        {
            std::unique_lock<std::mutex> lock(indexedSearchMutex_);
            indexedSearchCondition_.wait(lock, [this] {
                return indexedSearchStopping_ || pendingIndexedSearch_.has_value();
            });
            if (indexedSearchStopping_) return;
            task = std::move(*pendingIndexedSearch_);
            pendingIndexedSearch_.reset();
            activeIndexedSearchCancellation_ = task.cancellation;
            activeIndexedSearchRequestId_ = task.request.requestId;
        }

        ffprotocol::IndexedSearchResponse response;
        response.requestId = task.request.requestId;
        const SearchCancellation cancellation = [token = task.cancellation] {
            return token->load(std::memory_order_acquire);
        };
        std::optional<SearchCoordinator::Permit> permit;
        if (searchCoordinator_ != nullptr) {
            permit = searchCoordinator_->Acquire(cancellation);
        }
        if (task.cancellation->load(std::memory_order_acquire)) {
            response.status = ffprotocol::IndexedSearchStatus::Cancelled;
        } else if (!permit.has_value()) {
            response.status = ffprotocol::IndexedSearchStatus::Unavailable;
        } else if (task.handler) {
            response = task.handler(task.request, cancellation);
            response.requestId = task.request.requestId;
        } else {
            response.status = ffprotocol::IndexedSearchStatus::Unavailable;
        }

        bool stopping = false;
        {
            std::lock_guard<std::mutex> lock(indexedSearchMutex_);
            if (activeIndexedSearchCancellation_ == task.cancellation) {
                activeIndexedSearchCancellation_.reset();
                activeIndexedSearchRequestId_ = 0;
            }
            stopping = indexedSearchStopping_;
        }
        if (!stopping && !task.cancellation->load(std::memory_order_acquire)
            && response.status != ffprotocol::IndexedSearchStatus::Cancelled) {
            // indexed-search-allocated-size D5: emit the additive V2 response so
            // the UI receives on-disk size + knownness; legacy message 18 is
            // preserved byte-for-byte and still decoded as allocated-unknown.
            bool wireTruncated = false;
            auto payload = ffprotocol::SerializeIndexedSearchResponseV2(response, &wireTruncated);
            bool zeroFit = false;
            if (!payload.empty()) {
                if (payload.size() < sizeof(ffprotocol::IndexedSearchResultHeader)) {
                    payload.clear();
                } else {
                    ffprotocol::IndexedSearchResultHeader wireHeader{};
                    std::memcpy(&wireHeader, payload.data(), sizeof(wireHeader));
                    zeroFit = (wireHeader.count == 0 && !response.candidates.empty());
                    // When the 1 MiB frame cap truncates a ranked result set
                    // with wireHeader.count > 0, keep those packed top-ranked
                    // candidates and send Completed with truncated = true.
                    if (wireTruncated && !zeroFit && wireHeader.truncated == 0) {
                        wireHeader.truncated = 1;
                        std::memcpy(payload.data(), &wireHeader, sizeof(wireHeader));
                    }
                }
            }
            if ((payload.empty() || zeroFit) &&
                response.status != ffprotocol::IndexedSearchStatus::Cancelled) {
                // Fail-closed only when serialization failed (e.g. invalid
                // candidate data) or zero candidates fit inside the 1 MiB frame.
                response.status = ffprotocol::IndexedSearchStatus::Unavailable;
                response.truncated = false;
                response.candidates.clear();
                payload = ffprotocol::SerializeIndexedSearchResponseV2(response);
            }
            if (!task.cancellation->load(std::memory_order_acquire) && !payload.empty()) {
                Write(static_cast<uint16_t>(UiMessageType::IndexedSearchResultV2),
                      payload.data(), static_cast<uint32_t>(payload.size()));
            }
        }
    }
}

void UiServer::ClientConnection::Close() {
    {
        std::lock_guard<std::mutex> lock(indexedSearchMutex_);
        indexedSearchStopping_ = true;
        if (activeIndexedSearchCancellation_ != nullptr) {
            activeIndexedSearchCancellation_->store(true, std::memory_order_release);
        }
        if (pendingIndexedSearch_.has_value()) {
            pendingIndexedSearch_->cancellation->store(true, std::memory_order_release);
            pendingIndexedSearch_.reset();
        }
    }
    indexedSearchCondition_.notify_one();
    if (searchCoordinator_ != nullptr) searchCoordinator_->Notify();

    {
        std::lock_guard<std::mutex> lock(broadcastMutex_);
        broadcastStopping_ = true;
        hasPendingGeneration_ = false;
        hasPendingEngineStatus_ = false;
        pendingDirectoryErrors_.clear();
    }
    broadcastCondition_.notify_all();

    PipePtr pipe;
    {
        std::lock_guard<std::mutex> stateLock(stateMutex_);
        if (closing_) {
            return;
        }
        closing_ = true;
        pipe = pipe_;
    }

    // Cancel before waiting for a concurrent writer. A writer that already
    // owns writeMutex_ is now guaranteed to unwind; a later writer observes
    // closing_ before it can issue I/O.
    if (pipe != nullptr) pipeCanceller_(pipe->handle);
    { // Drain, then release writeMutex_: wait for any writer already past the
        // closing_ check to finish its frame before the handle below can be
        // closed by the last PipePtr release.
        std::lock_guard<std::mutex> writeLock(writeMutex_);
    }
    {
        std::lock_guard<std::mutex> stateLock(stateMutex_);
        pipe = pipe_;
        pipe_.reset();
    }
    // Join WITHOUT holding writeMutex_. Ordering proof: closing_ was set
    // above, so every Write() that acquires writeMutex_ from now on observes
    // closing_ and returns false without I/O; the drain above guarantees no
    // writer that passed the check still holds the mutex or the handle. The
    // search and broadcast workers themselves call Write(), so joining under
    // writeMutex_ would deadlock against their own acquisition.
    if (indexedSearchThread_.joinable()) {
        indexedSearchThread_.join();
    }
    if (broadcastThread_.joinable()) {
        broadcastThread_.join();
    }
}

UiServer::ClientConnection::PipePtr UiServer::ClientConnection::Pipe() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return pipe_;
}

UiServer::UiServer(FrameWriter frameWriter, PipeCanceller pipeCanceller)
    : frameWriter_(std::move(frameWriter)), pipeCanceller_(std::move(pipeCanceller)) {
    if (!frameWriter_) {
        frameWriter_ = DefaultFrameWriter;
    }
    if (!pipeCanceller_) {
        pipeCanceller_ = DefaultPipeCanceller;
    }
}

UiServer::~UiServer() {
    Stop();
}

bool UiServer::Start(DWORD sessionId) {
    return Start(sessionId, StartOptions{});
}

bool UiServer::Start(DWORD sessionId, const StartOptions& options) {
    connectionGate_ = std::make_shared<ConnectionGate>();
    connectionGate_->shutdownEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (connectionGate_->shutdownEvent == nullptr) {
        connectionGate_.reset();
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(searchCoordinatorMutex_);
        searchCoordinator_ = std::make_shared<SearchCoordinator>();
    }
    if (!snapshot_.Start(sessionId, options.snapshotPrefixOverride)) {
        connectionGate_.reset();
        std::lock_guard<std::mutex> lock(searchCoordinatorMutex_);
        searchCoordinator_.reset();
        return false;
    }

    sessionId_ = sessionId;
    GUID instanceGuid{};
    wchar_t instanceBuffer[64]{};
    if (SUCCEEDED(CoCreateGuid(&instanceGuid)) &&
        StringFromGUID2(instanceGuid, instanceBuffer, static_cast<int>(std::size(instanceBuffer))) > 0) {
        storageSnapshotInstanceId_ = instanceBuffer;
    } else {
        storageSnapshotInstanceId_ = std::to_wstring(GetCurrentProcessId());
    }
    nextStorageSnapshotSeq_.store(1, std::memory_order_relaxed);

    auto descriptor = ffsetup::BuildCurrentUserPipeSecurityDescriptor();
    if (!descriptor) {
        snapshot_.Stop();
        connectionGate_.reset();
        std::lock_guard<std::mutex> lock(searchCoordinatorMutex_);
        searchCoordinator_.reset();
        return false;
    }
    securityDescriptor_ = std::move(*descriptor);

    std::wstring pipeName = options.pipeNameOverride;
    if (pipeName.empty()) {
        wchar_t formattedPipeName[128];
        swprintf(formattedPipeName, std::size(formattedPipeName), ffsetup::kUiCtrlPipeNameFormat, sessionId);
        pipeName = formattedPipeName;
    }

    running_ = true;
    const auto connectionGate = connectionGate_;
    if (!listener_.Start(pipeName, &securityDescriptor_.attributes,
                         [this, connectionGate](HANDLE pipe) {
                             {
                                 std::lock_guard<std::mutex> lock(connectionGate->mutex);
                                 if (connectionGate->stopping.load(std::memory_order_acquire)) {
                                     CloseHandle(pipe);
                                     return;
                                 }
                                 ++connectionGate->active;
                             }
                             ConnectionRegistration registration{connectionGate};
                             HandleConnection(pipe, connectionGate);
                         })) {
        running_ = false;
        snapshot_.Stop();
        securityDescriptor_ = {};
        connectionGate_.reset();
        std::lock_guard<std::mutex> lock(searchCoordinatorMutex_);
        searchCoordinator_.reset();
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(workMutex_);
        workStopping_ = false;
        reloadConfigQueued_ = false;
        pendingAggregateTasks_ = 0;
        pendingStorageSnapshotTasks_ = 0;
        releasedSubtrees_.clear();
        workQueue_.clear();
        workerThreads_.reserve(kWorkerThreadCount);
        for (size_t i = 0; i < kWorkerThreadCount; ++i) {
            workerThreads_.emplace_back(&UiServer::WorkerLoop, this);
        }
    }
    return true;
}

void UiServer::WorkerLoop() {
    for (;;) {
        WorkerTask task;
        std::wstring directoryPath;
        uint64_t directoryEpoch = 0;
        {
            std::unique_lock<std::mutex> lock(workMutex_);
            workCondition_.wait(lock, [this] { return workStopping_ || !workQueue_.empty(); });
            if (workStopping_) {
                return;
            }
            task = std::move(workQueue_.front());
            workQueue_.pop_front();
            if (task.kind == WorkerTask::Kind::Directory && task.client != nullptr) {
                if (!task.client->pendingDirectoryPaths_.empty()) {
                    directoryPath = std::move(task.client->pendingDirectoryPaths_.front().path);
                    directoryEpoch = task.client->pendingDirectoryPaths_.front().epoch;
                    task.client->pendingDirectoryPaths_.pop_front();
                }
                if (!task.client->pendingDirectoryPaths_.empty()) {
                    workQueue_.push_back(WorkerTask{WorkerTask::Kind::Directory, task.client, {}});
                    workCondition_.notify_one();
                } else {
                    task.client->directoryTaskQueued_ = false;
                }
            } else if (task.kind == WorkerTask::Kind::ReloadConfig) {
                reloadConfigQueued_ = false;
            } else if (task.kind == WorkerTask::Kind::FolderAggregate && pendingAggregateTasks_ > 0) {
                --pendingAggregateTasks_;
            } else if (task.kind == WorkerTask::Kind::StorageSnapshot && pendingStorageSnapshotTasks_ > 0) {
                --pendingStorageSnapshotTasks_;
            }
        }

        if (!running_.load(std::memory_order_acquire)) {
            continue;
        }
        switch (task.kind) {
            case WorkerTask::Kind::Directory:
                if (task.client != nullptr && !task.client->IsClosing() && !directoryPath.empty()) {
                    HandleRequestDirectory(task.client, directoryPath, directoryEpoch);
                }
                break;
            case WorkerTask::Kind::ReloadConfig:
                if (onReloadIndexingConfig) {
                    onReloadIndexingConfig();
                }
                break;
            case WorkerTask::Kind::FolderAggregate:
                if (task.client != nullptr && !task.client->IsClosing()) {
                    HandleRequestFolderAggregate(task.client, task.payload);
                }
                break;
            case WorkerTask::Kind::StorageSnapshot:
                if (task.client != nullptr && !task.client->IsClosing()) {
                    HandleRequestStorageSnapshot(task.client, task.payload);
                }
                break;
        }
    }
}

void UiServer::StopWorkers() {
    std::vector<std::thread> toJoin;
    {
        std::lock_guard<std::mutex> lock(workMutex_);
        workStopping_ = true;
        workQueue_.clear();
        reloadConfigQueued_ = false;
        pendingAggregateTasks_ = 0;
        pendingStorageSnapshotTasks_ = 0;
        toJoin = std::move(workerThreads_);
    }
    workCondition_.notify_all();
    for (auto& thread : toJoin) {
        if (thread.joinable()) {
            thread.join();
        }
    }
}

size_t UiServer::ActiveClientCount() const {
    std::lock_guard<std::mutex> lock(clientsMutex_);
    return subscribedClients_.size();
}

void UiServer::RemoveSubscribedClient(const ClientConnectionPtr& client) {
    if (client == nullptr) {
        return;
    }
    size_t remaining = 0;
    bool removed = false;
    {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        const size_t before = subscribedClients_.size();
        subscribedClients_.erase(
            std::remove(subscribedClients_.begin(), subscribedClients_.end(), client), subscribedClients_.end());
        removed = subscribedClients_.size() != before;
        remaining = subscribedClients_.size();
    }
    if (removed && running_.load(std::memory_order_acquire) && onClientCountChanged) {
        onClientCountChanged(remaining);
    }
}

void UiServer::Stop() {
    running_ = false;
    std::shared_ptr<SearchCoordinator> searchCoordinator;
    {
        std::lock_guard<std::mutex> lock(searchCoordinatorMutex_);
        searchCoordinator = searchCoordinator_;
    }
    if (searchCoordinator != nullptr) searchCoordinator->Stop();
    {
        std::lock_guard<std::mutex> lock(workMutex_);
        workStopping_ = true;
        workQueue_.clear();
        reloadConfigQueued_ = false;
        pendingAggregateTasks_ = 0;
        pendingStorageSnapshotTasks_ = 0;
    }
    workCondition_.notify_all();

    const auto connectionGate = connectionGate_;
    if (connectionGate != nullptr) {
        {
            std::lock_guard<std::mutex> lock(connectionGate->mutex);
            connectionGate->stopping.store(true, std::memory_order_release);
        }
        if (connectionGate->shutdownEvent != nullptr) {
            SetEvent(connectionGate->shutdownEvent);
        }
    }

    // Cancel before joining watcher callbacks. A callback may already be in
    // ClientConnection::Write, and CancelIoEx must run before that callback's
    // owning watcher thread is joined. The client list is copied under its
    // short state lock; no client-list lock is held across pipe I/O.
    std::vector<ClientConnectionPtr> clients;
    {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        clients = subscribedClients_;
    }
    for (const auto& client : clients) {
        client->Cancel();
    }

    listener_.Stop();

    // PipeListener invokes connections on retained joinable threads. Wait
    // bounded (<= 2 s) for active callbacks to unwind before forcing handle
    // closure on any remaining clients so teardown stays deterministic.
    if (connectionGate != nullptr) {
        std::unique_lock<std::mutex> lock(connectionGate->mutex);
        if (!connectionGate->condition.wait_for(lock, std::chrono::seconds(2), [&connectionGate] {
                return connectionGate->active == 0;
            })) {
            lock.unlock();
            std::vector<ClientConnectionPtr> leftover;
            {
                std::lock_guard<std::mutex> clientLock(clientsMutex_);
                leftover = subscribedClients_;
            }
            for (const auto& client : leftover) {
                client->Cancel();
            }
            lock.lock();
            connectionGate->condition.wait_for(lock, std::chrono::milliseconds(500), [&connectionGate] {
                return connectionGate->active == 0;
            });
        }
    }

    StopWorkers();
    {
        std::lock_guard<std::mutex> lock(storageSnapshotMappingsMutex_);
        for (HANDLE mapping : storageSnapshotMappings_) {
            if (mapping != nullptr) {
                CloseHandle(mapping);
            }
        }
        storageSnapshotMappings_.clear();
    }
    watcher_.UnwatchAll();
    snapshot_.Stop();
    {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        subscribedClients_.clear();
    }
    {
        std::lock_guard<std::mutex> lock(searchCoordinatorMutex_);
        searchCoordinator_.reset();
    }
}

void UiServer::OnDirectoryChanged(const std::wstring& path) {
    auto result = EnumerateDirectoryDegraded(path);
    {
        std::lock_guard<std::mutex> lock(directoriesMutex_);
        directories_[path] = ToPooledSnapshotDirectory(result);
        // deterministic-missing-path-state D2: record watcher observation
        // for merge precedence ordering (task 2.1).
        const auto snapStatus = static_cast<ffprotocol::DirectoryEnumerationStatus>(result.status);
        pathObservations_[path] = PathObservation{
            ObservationSource::WatchRefresh, snapStatus, nextObservationEpoch_++};
        EnforceIndexedWorkingSetCapLocked();
    }
    if (!RepublishAndBroadcastGeneration()) {
        // A watcher refresh has no single requesting client.  Surface the
        // same publish failure to every subscribed UI so a retained
        // same-context listing is visibly stale instead of silently current.
        BroadcastDirectoryError(path, ffprotocol::DirectoryErrorReason::PublishFailed);
    }
}

bool UiServer::RepublishAndBroadcastGeneration() {
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(directoriesMutex_);
        generation = snapshot_.Publish(directories_);
    }
    if (generation == 0) {
        ffprotocol::AppendDiagnostic(ffprotocol::MakeDiagnosticEvent(ffprotocol::DiagnosticCategory::IndexingError,
                                      ffprotocol::DiagnosticCode::FFDIAG_SNAPSHOT_PUBLISH_FAILED,
                                      {}, {}, L"snapshot-publish-failed", ERROR_WRITE_FAULT, 0));
        return false; // publish failed; nothing to announce
    }

    std::vector<ClientConnectionPtr> clients;
    {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        clients = subscribedClients_;
    }
    for (const auto& client : clients) {
        client->EnqueueGenerationBroadcast(generation, client);
    }
    return true;
}

void UiServer::BroadcastEngineStatus(const ClientConnectionPtr& toSingleClient) {
    const auto status =
        engineActive_ ? ffprotocol::PrivilegedPathStatus::Active : ffprotocol::PrivilegedPathStatus::Unavailable;
    if (toSingleClient != nullptr) {
        const ffprotocol::EngineStatusPayload payload{status};
        toSingleClient->Write(static_cast<uint16_t>(UiMessageType::EngineStatus), &payload, sizeof(payload));
        return;
    }

    std::vector<ClientConnectionPtr> clients;
    {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        clients = subscribedClients_;
    }
    for (const auto& client : clients) {
        client->EnqueueEngineStatusBroadcast(status, client);
    }
}

void UiServer::MergeIndexDirectories(ffprotocol::PooledSnapshotMap indexDirectories) {
    std::vector<int64_t> incomingVolumes;
    for (const auto& [path, directory] : indexDirectories) {
        (void)path;
        if (directory.volumeRowId != 0 &&
            std::find(incomingVolumes.begin(), incomingVolumes.end(), directory.volumeRowId) == incomingVolumes.end()) {
            incomingVolumes.push_back(directory.volumeRowId);
        }
    }
    {
        std::lock_guard<std::mutex> lock(directoriesMutex_);
        // ExportDirectorySnapshot is a complete export for each volume. Drop
        // the previous generation for those volume IDs before inserting the
        // new one; otherwise deleted/renamed directories remain searchable
        // forever as stale map keys. Degraded entries have volumeRowId == 0
        // and are intentionally retained until the indexed export covers
        // the same path.
        if (!incomingVolumes.empty()) {
            for (auto it = directories_.begin(); it != directories_.end();) {
                if (std::find(incomingVolumes.begin(), incomingVolumes.end(), it->second.volumeRowId) !=
                    incomingVolumes.end()) {
                    it = directories_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (auto& [path, directory] : indexDirectories) {
            // IndexPipeline historically accepts a caller prefix such as
            // "C:" while the UI requests the Win32 root as "C:\\". Keep
            // one canonical key in the shared snapshot without changing the
            // index pipeline's public export contract.
            std::wstring normalizedPath = path;
            if (normalizedPath.size() == 2 && normalizedPath[1] == L':') {
                normalizedPath.push_back(L'\\');
            }
            // deterministic-missing-path-state D2/D3 & PA-020: a stale indexed
            // merge must not overwrite either (1) a newer explicit failure
            // observation or (2) a fresher Degraded/WatchRefresh Success
            // observation for the same canonical path.
            const auto obsIt = pathObservations_.find(normalizedPath);
            const bool hasNonIndexedObservation =
                obsIt != pathObservations_.end() && obsIt->second.source != ObservationSource::IndexedMerge;
            const bool hasExplicitFailure = hasNonIndexedObservation &&
                obsIt->second.status != ffprotocol::DirectoryEnumerationStatus::Success;
            const bool hasFresherDegradedSuccess = hasNonIndexedObservation &&
                obsIt->second.status == ffprotocol::DirectoryEnumerationStatus::Success &&
                (obsIt->second.source == ObservationSource::WatchRefresh ||
                 (lastIndexedMergeEpoch_ > 0 && obsIt->second.epoch > lastIndexedMergeEpoch_));
            if (hasExplicitFailure || hasFresherDegradedSuccess) {
                ffprotocol::AppendDiagnostic(ffprotocol::MakeDiagnosticEvent(ffprotocol::DiagnosticCategory::IndexingError,
                                              ffprotocol::DiagnosticCode::FFDIAG_INDEXED_MERGE_SUPPRESSED,
                                              normalizedPath, {}, L"indexed-merge-suppressed",
                                              0, 0));
                continue;
            }
            directories_.insert_or_assign(normalizedPath, std::move(directory));
            // Record the indexed merge as an observation so future
            // watcher/request observations can be compared (task 2.3).
            const PathObservation observation{
                ObservationSource::IndexedMerge,
                ffprotocol::DirectoryEnumerationStatus::Success,
                nextObservationEpoch_++};
            if (obsIt != pathObservations_.end()) {
                obsIt->second = observation;
            } else {
                pathObservations_.emplace(std::move(normalizedPath), observation);
            }
        }
        lastIndexedMergeEpoch_ = nextObservationEpoch_++;
        // memory-bounded-indexed-scale 5.2: retained indexed directories are
        // capped by the recency-ordered working set. Stale-key cleanup above
        // already dropped the previous generation for the incoming volumes;
        // this bound additionally keeps total retention proportional to the
        // active browse working set instead of the whole indexed tree.
        EnforceIndexedWorkingSetCapLocked();
    }
    RepublishAndBroadcastGeneration();
}

void UiServer::MergeIndexDirectories(std::map<std::wstring, ffprotocol::SnapshotDirectory> indexDirectories) {
    // performance-closure-and-multisurface-acceleration 6.1 compatibility
    // overload: convert the owning map into the pooled model and delegate.
    // Production call sites pass the pooled export directly so the
    // eliminated per-entry allocations never reappear at this boundary.
    ffprotocol::PooledSnapshotMap pooled;
    for (auto& [path, directory] : indexDirectories) {
        ffprotocol::PooledSnapshotDirectoryBuilder builder;
        builder.SetStatus(directory.status);
        builder.SetIdentity(directory.volumeRowId, directory.directoryIdLow, directory.directoryIdHigh,
                            directory.parentIdLow, directory.parentIdHigh);
        for (auto& entry : directory.entries) {
            builder.AddEntry(entry.name, entry.isDirectory, entry.sizeBytes,
                             entry.allocatedSizeBytes, entry.allocatedSizeKnown, entry.attributes,
                             entry.creationTime, entry.lastModifiedTime, entry.volumeRowId,
                             entry.fileIdLow, entry.fileIdHigh, entry.parentIdLow, entry.parentIdHigh);
        }
        pooled.emplace(path, std::move(builder).Build());
    }
    MergeIndexDirectories(std::move(pooled));
}

void UiServer::EnforceIndexedWorkingSetCapLocked() {
    // O(1) short-circuit when total retained directories cannot exceed either
    // cap (avoiding per-browse allocations and map scans under normal load).
    const bool indexedCouldExceed = indexedWorkingSetCap_ > 0 && directories_.size() > indexedWorkingSetCap_;
    const bool degradedCouldExceed = directories_.size() > kDefaultMaxRetainedDegradedDirectories;
    if (!indexedCouldExceed && !degradedCouldExceed) {
        return;
    }

    size_t indexedCount = 0;
    size_t degradedCount = 0;
    for (const auto& [path, directory] : directories_) {
        (void)path;
        if (directory.volumeRowId == 0) {
            ++degradedCount;
        } else {
            ++indexedCount;
        }
    }

    const bool evictIndexed = indexedWorkingSetCap_ > 0 && indexedCount > indexedWorkingSetCap_;
    const bool evictDegraded = degradedCount > kDefaultMaxRetainedDegradedDirectories;
    if (!evictIndexed && !evictDegraded) {
        return;
    }

    // Separate LRU caps for indexed entries (configurable, default 16,384)
    // and degraded entries (volumeRowId == 0, fixed 1,024): degraded entries stay
    // immune to indexed working-set eviction while still bounded away from
    // exhausting the 256 MiB snapshot cap.
    std::vector<std::pair<uint64_t, const std::wstring*>> indexedEntries;
    std::vector<std::pair<uint64_t, const std::wstring*>> degradedEntries;
    if (evictIndexed) indexedEntries.reserve(indexedCount);
    if (evictDegraded) degradedEntries.reserve(degradedCount);
    for (const auto& [path, directory] : directories_) {
        const bool isDegraded = (directory.volumeRowId == 0);
        if ((isDegraded && !evictDegraded) || (!isDegraded && !evictIndexed)) {
            continue;
        }
        const auto obsIt = pathObservations_.find(path);
        const uint64_t epoch = obsIt != pathObservations_.end() ? obsIt->second.epoch : 0;
        if (isDegraded) {
            degradedEntries.emplace_back(epoch, &path);
        } else {
            indexedEntries.emplace_back(epoch, &path);
        }
    }

    if (evictIndexed) {
        const size_t toEvict = indexedEntries.size() - indexedWorkingSetCap_;
        std::nth_element(indexedEntries.begin(),
                         indexedEntries.begin() + static_cast<std::ptrdiff_t>(toEvict),
                         indexedEntries.end(),
                         [](const auto& left, const auto& right) { return left.first < right.first; });
        for (size_t index = 0; index < toEvict; ++index) {
            // review-B finding F1: copy key string before erasing from directories_.
            const std::wstring victimPath = *indexedEntries[index].second;
            directories_.erase(victimPath);
            pathObservations_.erase(victimPath);
            ++workingSetEvictions_;
        }
    }

    if (evictDegraded) {
        const size_t toEvict = degradedEntries.size() - kDefaultMaxRetainedDegradedDirectories;
        std::nth_element(degradedEntries.begin(),
                         degradedEntries.begin() + static_cast<std::ptrdiff_t>(toEvict),
                         degradedEntries.end(),
                         [](const auto& left, const auto& right) { return left.first < right.first; });
        for (size_t index = 0; index < toEvict; ++index) {
            const std::wstring victimPath = *degradedEntries[index].second;
            directories_.erase(victimPath);
            pathObservations_.erase(victimPath);
        }
    }
}

UiServer::SnapshotWorkingSetStats UiServer::GetSnapshotWorkingSetStats() const {
    std::lock_guard<std::mutex> lock(directoriesMutex_);
    SnapshotWorkingSetStats stats;
    stats.totalDirectories = directories_.size();
    stats.retainedCap = indexedWorkingSetCap_;
    stats.workingSetEvictions = workingSetEvictions_;
    for (const auto& [path, directory] : directories_) {
        (void)path;
        if (directory.volumeRowId != 0) ++stats.indexedDirectories;
    }
    return stats;
}

void UiServer::SetIndexedWorkingSetCap(const size_t maxIndexedDirectories) {
    std::lock_guard<std::mutex> lock(directoriesMutex_);
    indexedWorkingSetCap_ = maxIndexedDirectories == 0 ? kDefaultMaxRetainedIndexedDirectories
                                                       : maxIndexedDirectories;
}

UiServer::IndexedSearchStats UiServer::GetIndexedSearchStats() const {
    std::shared_ptr<SearchCoordinator> coordinator;
    {
        std::lock_guard<std::mutex> lock(searchCoordinatorMutex_);
        coordinator = searchCoordinator_;
    }
    if (coordinator == nullptr) return {};
    const auto stats = coordinator->GetStats();
    return {stats.active, stats.queued, stats.peakActive, stats.completed,
            stats.queuedCancellations, stats.rejected, stats.totalQueueWaitMs,
            stats.maxQueueWaitMs};
}

void UiServer::SetIndexedSearchLimitsForTesting(const size_t maxActive, const size_t maxQueued) {
    std::shared_ptr<SearchCoordinator> coordinator;
    {
        std::lock_guard<std::mutex> lock(searchCoordinatorMutex_);
        coordinator = searchCoordinator_;
    }
    if (coordinator != nullptr) coordinator->SetLimitsForTesting(maxActive, maxQueued);
}

void UiServer::SetClientSessionLookupForTesting(ClientSessionLookup lookup) {
    std::lock_guard<std::mutex> lock(clientSessionLookupMutex_);
    clientSessionLookupForTesting_ = std::move(lookup);
}

bool UiServer::VerifyPeerSession(HANDLE pipe) const {
    DWORD serverSessionId = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &serverSessionId)) {
        const DWORD err = GetLastError();
        ffprotocol::AppendDiagnostic(ffprotocol::MakeDiagnosticEvent(
            ffprotocol::DiagnosticCategory::VolumeStateTransition,
            ffprotocol::DiagnosticCode::FFDIAG_ENGINE_DISCONNECTED,
            {}, {}, L"ui-pipe-server-session-lookup-failed", err, 0));
        return false;
    }

    ULONG clientPid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &clientPid) || clientPid == 0) {
        const DWORD err = GetLastError();
        ffprotocol::AppendDiagnostic(ffprotocol::MakeDiagnosticEvent(
            ffprotocol::DiagnosticCategory::VolumeStateTransition,
            ffprotocol::DiagnosticCode::FFDIAG_ENGINE_DISCONNECTED,
            {}, {}, L"ui-pipe-client-pid-lookup-failed",
            err != 0 ? err : ERROR_ACCESS_DENIED, 0));
        return false;
    }

    ClientSessionLookup lookup;
    {
        std::lock_guard<std::mutex> lock(clientSessionLookupMutex_);
        lookup = clientSessionLookupForTesting_;
    }

    DWORD clientSessionId = 0;
    const bool gotClientSession = lookup
        ? lookup(static_cast<DWORD>(clientPid), &clientSessionId)
        : (ProcessIdToSessionId(static_cast<DWORD>(clientPid), &clientSessionId) != FALSE);
    if (!gotClientSession) {
        const DWORD err = GetLastError();
        ffprotocol::AppendDiagnostic(ffprotocol::MakeDiagnosticEvent(
            ffprotocol::DiagnosticCategory::VolumeStateTransition,
            ffprotocol::DiagnosticCode::FFDIAG_ENGINE_DISCONNECTED,
            {}, {}, L"ui-pipe-client-session-lookup-failed",
            err != 0 ? err : ERROR_ACCESS_DENIED, clientPid));
        return false;
    }

    if (clientSessionId != serverSessionId) {
        auto diag = ffprotocol::MakeDiagnosticEvent(
            ffprotocol::DiagnosticCategory::VolumeStateTransition,
            ffprotocol::DiagnosticCode::FFDIAG_ENGINE_DISCONNECTED,
            {}, {}, L"ui-pipe-peer-session-mismatch",
            ERROR_ACCESS_DENIED, clientSessionId);
        diag.outcome = L"clientPid=" + std::to_wstring(clientPid) +
            L",serverSession=" + std::to_wstring(serverSessionId);
        ffprotocol::AppendDiagnostic(diag);
        return false;
    }
    return true;
}

void UiServer::RemoveVolumeDirectories(wchar_t driveLetter) {
    if (driveLetter == L'\0') {
        return;
    }
    std::wstring root;
    root.push_back(static_cast<wchar_t>(towupper(driveLetter)));
    root.push_back(L':');
    const std::wstring descendantPrefix = root + L"\\";
    {
        std::lock_guard<std::mutex> lock(directoriesMutex_);
        for (auto it = directories_.begin(); it != directories_.end();) {
            if (it->second.volumeRowId == 0) {
                ++it;
                continue;
            }
            std::wstring normalized = it->first;
            if (!normalized.empty()) {
                normalized[0] = static_cast<wchar_t>(towupper(normalized[0]));
            }
            if (normalized == root || normalized.starts_with(descendantPrefix)) {
                pathObservations_.erase(it->first);
                it = directories_.erase(it);
            } else {
                ++it;
            }
        }
        // Clean up any orphaned pathObservations_ on this drive that have no
        // surviving degraded directory entry.
        for (auto it = pathObservations_.begin(); it != pathObservations_.end();) {
            if (directories_.find(it->first) != directories_.end()) {
                ++it;
                continue;
            }
            std::wstring normalized = it->first;
            if (!normalized.empty()) {
                normalized[0] = static_cast<wchar_t>(towupper(normalized[0]));
            }
            if (normalized == root || normalized.starts_with(descendantPrefix)) {
                it = pathObservations_.erase(it);
            } else {
                ++it;
            }
        }
    }
    RepublishAndBroadcastGeneration();
}

bool UiServer::SendUnavailableVolumes(const ClientConnectionPtr& client) {
    const auto records = onRequestUnavailableVolumes ? onRequestUnavailableVolumes()
                                                     : std::vector<ffprotocol::UnavailableVolumeRecord>{};
    if (records.size() > (ffprotocol::kMaxFrameSize - sizeof(ffprotocol::FrameHeader)
                          - sizeof(ffprotocol::UnavailableVolumesHeader))
            / sizeof(ffprotocol::UnavailableVolumeRecord)) {
        return false;
    }
    std::vector<uint8_t> payload(sizeof(ffprotocol::UnavailableVolumesHeader)
                                 + records.size() * sizeof(ffprotocol::UnavailableVolumeRecord));
    const ffprotocol::UnavailableVolumesHeader header{static_cast<uint32_t>(records.size())};
    std::memcpy(payload.data(), &header, sizeof(header));
    if (!records.empty()) {
        std::memcpy(payload.data() + sizeof(header), records.data(),
                    records.size() * sizeof(ffprotocol::UnavailableVolumeRecord));
    }
    return client->Write(static_cast<uint16_t>(UiMessageType::UnavailableVolumes), payload.data(),
                         static_cast<uint32_t>(payload.size()));
}

bool UiServer::SendForgetUnavailableVolumeResult(const ClientConnectionPtr& client, int64_t volumeRowId) {
    const auto status = onForgetUnavailableVolume
        ? onForgetUnavailableVolume(volumeRowId)
        : ffprotocol::ForgetUnavailableVolumeStatus::Failed;
    const ffprotocol::ForgetUnavailableVolumeResultPayload payload{volumeRowId, status};
    if (status == ffprotocol::ForgetUnavailableVolumeStatus::Failed) {
        ffprotocol::AppendDiagnostic(ffprotocol::MakeDiagnosticEvent(ffprotocol::DiagnosticCategory::DatabaseError,
                                      ffprotocol::DiagnosticCode::FFDIAG_FORGET_VOLUME_FAILED,
                                      {}, std::to_wstring(volumeRowId), L"forget-volume-failed", ERROR_WRITE_FAULT, 0));
    }
    return client->Write(static_cast<uint16_t>(ffprotocol::UiMessageType::ForgetUnavailableVolumeResult),
                         &payload, sizeof(payload));
}

bool UiServer::SendFolderAggregateResult(const ClientConnectionPtr& client, uint64_t requestId,
                                         ffprotocol::FolderAggregateStatus status, uint64_t itemCount,
                                         uint64_t totalSizeBytes, uint64_t totalAllocatedSizeBytes,
                                         uint64_t allocatedBytesKnownCount, uint64_t allocatedBytesTotalCount) {
    // allocated-size-storage-accuracy D6: the engine always emits the
    // additive FolderAggregateResultV2 (message 20); a legacy UI that only
    // knows message 13 simply sees no reply for this request type and shows
    // its pending state -- it never mis-parses the extended payload.
    const ffprotocol::FolderAggregateResultV2Payload payload{
        requestId, status, itemCount, totalSizeBytes, totalAllocatedSizeBytes,
        allocatedBytesKnownCount, allocatedBytesTotalCount};
    return client->Write(static_cast<uint16_t>(ffprotocol::UiMessageType::FolderAggregateResultV2),
                         &payload, sizeof(payload));
}

bool UiServer::SendIndexedSearchResult(const ClientConnectionPtr& client,
                                       const ffprotocol::IndexedSearchResponse& response) {
    auto payload = ffprotocol::SerializeIndexedSearchResponse(response);
    if (payload.empty()) {
        return false;
    }
    return client->Write(static_cast<uint16_t>(UiMessageType::IndexedSearchResult), payload.data(),
                         static_cast<uint32_t>(payload.size()));
}

bool UiServer::SendStorageSnapshotReady(const ClientConnectionPtr& client,
                                        const ffprotocol::StorageSnapshotReady& response) {
    const auto payload = ffprotocol::SerializeStorageSnapshotReady(response);
    if (payload.empty()) {
        return false;
    }
    return client->Write(static_cast<uint16_t>(UiMessageType::StorageSnapshotReady), payload.data(),
                         static_cast<uint32_t>(payload.size()));
}

bool UiServer::SendVolumeStatus(const ClientConnectionPtr& client) {
    const auto records = onRequestVolumeStatus
        ? onRequestVolumeStatus()
        : std::vector<ffprotocol::VolumeStatusRecord>{};
    if (records.size() > (ffprotocol::kMaxFrameSize - sizeof(ffprotocol::FrameHeader)
                          - sizeof(ffprotocol::VolumeStatusHeader))
            / sizeof(ffprotocol::VolumeStatusRecord)) {
        return false;
    }
    std::vector<uint8_t> payload(sizeof(ffprotocol::VolumeStatusHeader)
                                 + records.size() * sizeof(ffprotocol::VolumeStatusRecord));
    const ffprotocol::VolumeStatusHeader header{static_cast<uint32_t>(records.size())};
    std::memcpy(payload.data(), &header, sizeof(header));
    if (!records.empty()) {
        std::memcpy(payload.data() + sizeof(header), records.data(),
                    records.size() * sizeof(ffprotocol::VolumeStatusRecord));
    }
    return client->Write(static_cast<uint16_t>(UiMessageType::VolumeStatus), payload.data(),
                         static_cast<uint32_t>(payload.size()));
}

void UiServer::SetEngineStatus(bool privilegedPathActive) {
    const bool changed = engineActive_.exchange(privilegedPathActive) != privilegedPathActive;
    if (changed) {
        ffprotocol::AppendDiagnostic(ffprotocol::MakeDiagnosticEvent(ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                      ffprotocol::DiagnosticCode::FFDIAG_ENGINE_STATUS_CHANGED,
                                      {}, {}, privilegedPathActive ? L"active" : L"unavailable", 0, 0));
        BroadcastEngineStatus();
    }
}

bool UiServer::SendDirectoryError(const ClientConnectionPtr& client, const std::wstring& path,
                                   ffprotocol::DirectoryErrorReason reason) {
    if (path.size() > ffprotocol::kMaxPathLengthChars ||
        !ffprotocol::IsUiPathLengthValid(static_cast<uint16_t>(path.size()))) {
        return false;
    }
    std::vector<uint8_t> payload(sizeof(ffprotocol::DirectoryErrorPayload) + path.size() * sizeof(wchar_t));
    ffprotocol::DirectoryErrorPayload header{reason, static_cast<uint16_t>(path.size())};
    std::memcpy(payload.data(), &header, sizeof(header));
    if (!path.empty()) {
        std::memcpy(payload.data() + sizeof(header), path.data(), path.size() * sizeof(wchar_t));
    }
    return client->Write(static_cast<uint16_t>(UiMessageType::DirectoryError), payload.data(),
                         static_cast<uint32_t>(payload.size()));
}

void UiServer::BroadcastDirectoryError(const std::wstring& path, ffprotocol::DirectoryErrorReason reason) {
    if (path.size() > ffprotocol::kMaxPathLengthChars ||
        !ffprotocol::IsUiPathLengthValid(static_cast<uint16_t>(path.size()))) {
        return;
    }
    std::vector<uint8_t> payload(sizeof(ffprotocol::DirectoryErrorPayload) + path.size() * sizeof(wchar_t));
    ffprotocol::DirectoryErrorPayload header{reason, static_cast<uint16_t>(path.size())};
    std::memcpy(payload.data(), &header, sizeof(header));
    if (!path.empty()) {
        std::memcpy(payload.data() + sizeof(header), path.data(), path.size() * sizeof(wchar_t));
    }
    std::vector<ClientConnectionPtr> clients;
    {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        clients = subscribedClients_;
    }
    for (const auto& client : clients) {
        client->EnqueueDirectoryErrorBroadcast(payload, client);
    }
}

void UiServer::HandleRequestDirectory(const ClientConnectionPtr& client, const std::wstring& path, uint64_t dirEpoch) {
    if (onActivity) {
        onActivity();
    }

    {
        std::lock_guard<std::mutex> watchLock(watchSyncMutex_);
        bool suppressedByRelease = false;
        if (dirEpoch != 0) {
            std::lock_guard<std::mutex> workLock(workMutex_);
            for (const auto& record : releasedSubtrees_) {
                if (record.releasedAtEpoch >= dirEpoch &&
                    ffprotocol::IsSameOrDescendantWindowsPath(path, record.path)) {
                    suppressedByRelease = true;
                    break;
                }
            }
        }
        if (!suppressedByRelease) {
            watcher_.Watch(
                path,
                [this](const DirectoryChangeEvent& event) {
                    const bool canPatchInPlace =
                        !event.overflowOrRescan &&
                        (event.action == FILE_ACTION_ADDED || event.action == FILE_ACTION_MODIFIED) &&
                        event.allocatedSizeKnown &&
                        !event.relativeFileName.empty() &&
                        event.relativeFileName.find_first_of(L"\\/") == std::wstring::npos &&
                        (event.fileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0;
                    if (canPatchInPlace) {
                        bool patched = false;
                        {
                            std::lock_guard<std::mutex> lock(directoriesMutex_);
                            auto dirIt = directories_.find(event.directoryPath);
                            if (dirIt != directories_.end() &&
                                dirIt->second.volumeRowId == 0 &&
                                dirIt->second.status == ffprotocol::DirectoryEnumerationStatus::Success) {
                                for (auto& entry : dirIt->second.entries) {
                                    if (!entry.isDirectory &&
                                        ffprotocol::WindowsPathEqual(entry.name, event.relativeFileName) &&
                                        (entry.attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
                                        entry.sizeBytes = event.sizeBytes;
                                        entry.allocatedSizeBytes = event.allocatedSizeBytes;
                                        entry.allocatedSizeKnown = event.allocatedSizeKnown;
                                        if (event.fileAttributes != 0) {
                                            entry.attributes = event.fileAttributes;
                                        }
                                        pathObservations_[event.directoryPath] = PathObservation{
                                            ObservationSource::WatchRefresh,
                                            ffprotocol::DirectoryEnumerationStatus::Success,
                                            nextObservationEpoch_++};
                                        EnforceIndexedWorkingSetCapLocked();
                                        patched = true;
                                        break;
                                    }
                                }
                            }
                        }
                        if (patched) {
                            if (!RepublishAndBroadcastGeneration()) {
                                BroadcastDirectoryError(event.directoryPath,
                                                        ffprotocol::DirectoryErrorReason::PublishFailed);
                            }
                            return;
                        }
                    }
                    OnDirectoryChanged(event.directoryPath);
                },
                /*invokeCallbackOnSetupFailure=*/false);
        }
    }

    auto result = EnumerateDirectoryDegraded(path);
    auto snapshotDir = ToPooledSnapshotDirectory(result);
    {
        std::lock_guard<std::mutex> lock(directoriesMutex_);
        directories_[path] = std::move(snapshotDir);
        // deterministic-missing-path-state D2: record the explicit
        // filesystem observation so a later stale indexed merge cannot
        // resurrect a deleted path (task 2.1).
        const auto snapStatus = static_cast<ffprotocol::DirectoryEnumerationStatus>(result.status);
        pathObservations_[path] = PathObservation{
            ObservationSource::Request, snapStatus, nextObservationEpoch_++};
        EnforceIndexedWorkingSetCapLocked();
    }

    if (result.status == EnumerationStatus::AccessDenied) {
        ffprotocol::AppendDiagnostic(ffprotocol::MakeDiagnosticEvent(ffprotocol::DiagnosticCategory::InaccessibleDirectory,
                                      ffprotocol::DiagnosticCode::FFDIAG_DIRECTORY_ACCESS_DENIED,
                                      path, {}, L"access-denied", ERROR_ACCESS_DENIED, 0));
        SendDirectoryError(client, path, ffprotocol::DirectoryErrorReason::AccessDenied);
        // deterministic-missing-path-state D1: publish the failure status
        // into the snapshot so every subscribed client sees the terminal
        // state, not just the requesting one (task 4.1).
        RepublishAndBroadcastGeneration();
        return;
    }
    if (result.status == EnumerationStatus::NotFound) {
        ffprotocol::AppendDiagnostic(ffprotocol::MakeDiagnosticEvent(ffprotocol::DiagnosticCategory::InaccessibleDirectory,
                                      ffprotocol::DiagnosticCode::FFDIAG_DIRECTORY_NOT_FOUND,
                                      path, {}, L"not-found", ERROR_PATH_NOT_FOUND, 0));
        SendDirectoryError(client, path, ffprotocol::DirectoryErrorReason::NoLongerAvailable);
        RepublishAndBroadcastGeneration();
        return;
    }
    if (result.status == EnumerationStatus::IoError) {
        ffprotocol::AppendDiagnostic(ffprotocol::MakeDiagnosticEvent(ffprotocol::DiagnosticCategory::InaccessibleDirectory,
                                      ffprotocol::DiagnosticCode::FFDIAG_DIRECTORY_ENUMERATION_FAILED,
                                      path, {}, L"enumeration-failed", ERROR_READ_FAULT, 0));
        SendDirectoryError(client, path, ffprotocol::DirectoryErrorReason::EnumerationFailed);
        RepublishAndBroadcastGeneration();
        return;
    }

    // Success: publish + broadcast so this (and every other subscribed)
    // client can read the freshly enumerated directory straight out of
    // the shared-memory snapshot, zero further IPC round trip.
    if (!RepublishAndBroadcastGeneration()) {
        // recovery-degraded-browsing 4.2: enumeration succeeded but the
        // publish failed -- tell this client explicitly rather than leaving
        // it with stale data and no explanation.
        SendDirectoryError(client, path, ffprotocol::DirectoryErrorReason::PublishFailed);
    }
}

uint32_t UiServer::HandleReleaseDirectoryWatches(const std::vector<std::wstring>& targetPaths) {
    if (targetPaths.empty()) {
        return 0;
    }
    std::lock_guard<std::mutex> watchLock(watchSyncMutex_);
    {
        std::lock_guard<std::mutex> workLock(workMutex_);
        for (auto& task : workQueue_) {
            if (task.kind == WorkerTask::Kind::Directory && task.client != nullptr) {
                auto& pendingQueue = task.client->pendingDirectoryPaths_;
                pendingQueue.erase(
                    std::remove_if(
                        pendingQueue.begin(), pendingQueue.end(),
                        [&targetPaths](const ClientConnection::PendingDirectoryRequest& entry) {
                            return std::any_of(
                                targetPaths.begin(), targetPaths.end(),
                                [&entry](const std::wstring& target) {
                                    return ffprotocol::IsSameOrDescendantWindowsPath(entry.path, target);
                                });
                        }),
                    pendingQueue.end());
            }
        }
        const uint64_t epoch = dirRequestEpoch_;
        for (const auto& target : targetPaths) {
            if (!target.empty()) {
                if (releasedSubtrees_.size() >= 64) {
                    releasedSubtrees_.pop_front();
                }
                releasedSubtrees_.push_back({target, epoch});
            }
        }
    }
    uint32_t released = 0;
    for (const auto& target : targetPaths) {
        if (!target.empty()) {
            released += static_cast<uint32_t>(watcher_.UnwatchSubtree(target));
        }
    }
    return released;
}

void UiServer::HandleRequestFolderAggregate(const ClientConnectionPtr& client,
                                            const std::vector<uint8_t>& framePayload) {
    if (onActivity) {
        onActivity();
    }
    if (framePayload.size() != sizeof(ffprotocol::RequestFolderAggregatePayload)) {
        return;
    }
    ffprotocol::RequestFolderAggregatePayload request{};
    std::memcpy(&request, framePayload.data(), sizeof(request));

    if (!onRequestFolderAggregate) {
        SendFolderAggregateResult(client, request.requestId, ffprotocol::FolderAggregateStatus::NotFound, 0, 0, 0, 0, 0);
        return;
    }

    const ffindexstore::FileId parentFrn{request.parentFrnLow, request.parentFrnHigh};
    const auto aggregateOpt = onRequestFolderAggregate(static_cast<ffindexstore::VolumeRowId>(request.volumeRowId), parentFrn);

    if (!aggregateOpt) {
        SendFolderAggregateResult(client, request.requestId, ffprotocol::FolderAggregateStatus::NotFound, 0, 0, 0, 0, 0);
    } else {
        const auto& aggregate = *aggregateOpt;
        const auto status = aggregate.truncatedOrOverflowed
            ? ffprotocol::FolderAggregateStatus::Incomplete
            : ffprotocol::FolderAggregateStatus::Resolved;
        SendFolderAggregateResult(client, request.requestId, status,
                                  aggregate.itemCount, aggregate.totalSizeBytes,
                                  aggregate.totalAllocatedSizeBytes, aggregate.allocatedBytesKnownCount,
                                  aggregate.allocatedBytesTotalCount);
    }
}

void UiServer::HandleRequestStorageSnapshot(const ClientConnectionPtr& client,
                                            const std::vector<uint8_t>& framePayload) {
    if (onActivity) {
        onActivity();
    }
    const auto request = ffprotocol::ParseRequestStorageSnapshot(framePayload.data(), framePayload.size());
    if (!request) {
        return;
    }
    if (!onRequestStorageSnapshot) {
        SendStorageSnapshotReady(client, {request->requestId, ffprotocol::StorageSnapshotStatus::NotIndexed, 0, {}});
        return;
    }

    const auto payloadOpt = onRequestStorageSnapshot(request->scopePath);
    if (!payloadOpt.has_value()) {
        SendStorageSnapshotReady(client, {request->requestId, ffprotocol::StorageSnapshotStatus::NotIndexed, 0, {}});
        return;
    }

    const uint64_t payloadBytes = ffprotocol::ComputeStorageSnapshotByteSize(
        payloadOpt->rootPath.size(), payloadOpt->nodes.size(), payloadOpt->namePool.size());
    if (payloadBytes == UINT64_MAX || payloadBytes == 0 ||
        payloadBytes > ffprotocol::kStorageSnapshotMaxBytes ||
        payloadBytes > static_cast<uint64_t>((std::numeric_limits<size_t>::max)())) {
        SendStorageSnapshotReady(client, {request->requestId, ffprotocol::StorageSnapshotStatus::Failed, 0, {}});
        return;
    }

    const uint64_t seq = nextStorageSnapshotSeq_.fetch_add(1, std::memory_order_relaxed);
    const std::wstring sectionName =
        L"Local\\FastFiles.StorageSnapshot." + std::to_wstring(sessionId_) +
        L"." + storageSnapshotInstanceId_ + L"." + std::to_wstring(seq);
    if (sectionName.size() > ffprotocol::kMaxPathLengthChars) {
        SendStorageSnapshotReady(client, {request->requestId, ffprotocol::StorageSnapshotStatus::Failed, 0, {}});
        return;
    }

    SetLastError(ERROR_SUCCESS);
    HANDLE mapping = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        static_cast<DWORD>(payloadBytes >> 32),
        static_cast<DWORD>(payloadBytes & 0xFFFFFFFFu),
        sectionName.c_str());
    if (mapping == nullptr) {
        SendStorageSnapshotReady(client, {request->requestId, ffprotocol::StorageSnapshotStatus::Failed, 0, {}});
        return;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mapping);
        SendStorageSnapshotReady(client, {request->requestId, ffprotocol::StorageSnapshotStatus::Failed, 0, {}});
        return;
    }

    uint8_t* view = static_cast<uint8_t*>(MapViewOfFile(
        mapping, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(payloadBytes)));
    if (view == nullptr) {
        CloseHandle(mapping);
        SendStorageSnapshotReady(client, {request->requestId, ffprotocol::StorageSnapshotStatus::Failed, 0, {}});
        return;
    }

    const bool serialized = ffprotocol::SerializeStorageSnapshotInto(
        *payloadOpt, view, static_cast<size_t>(payloadBytes));
    UnmapViewOfFile(view);
    if (!serialized) {
        CloseHandle(mapping);
        SendStorageSnapshotReady(client, {request->requestId, ffprotocol::StorageSnapshotStatus::Failed, 0, {}});
        return;
    }

    {
        std::lock_guard<std::mutex> lock(storageSnapshotMappingsMutex_);
        if (!running_.load(std::memory_order_acquire)) {
            CloseHandle(mapping);
            return;
        }
        storageSnapshotMappings_.push_back(mapping);
        while (storageSnapshotMappings_.size() > kMaxRetainedStorageSnapshotMappings) {
            HANDLE expired = storageSnapshotMappings_.front();
            storageSnapshotMappings_.pop_front();
            if (expired != nullptr) {
                CloseHandle(expired);
            }
        }
    }

    SendStorageSnapshotReady(client, {
        request->requestId,
        ffprotocol::StorageSnapshotStatus::Ready,
        payloadBytes,
        sectionName});
}

bool UiServer::HandleRequestIndexedSearch(const ClientConnectionPtr& client,
                                          const std::vector<uint8_t>& framePayload) {
    if (onActivity) {
        onActivity();
    }
    const auto request = ffprotocol::ParseIndexedSearchRequest(framePayload.data(), framePayload.size());
    if (!request) {
        return false;
    }
    client->StartIndexedSearch(*request, onRequestIndexedSearch);
    return true;
}

void UiServer::HandleConnection(HANDLE pipe, const std::shared_ptr<ConnectionGate>& connectionGate) {
    if (!VerifyPeerSession(pipe)) {
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
        return;
    }
    std::shared_ptr<SearchCoordinator> searchCoordinator;
    {
        std::lock_guard<std::mutex> lock(searchCoordinatorMutex_);
        searchCoordinator = searchCoordinator_;
    }
    const ClientConnectionPtr client = std::make_shared<ClientConnection>(
        pipe, frameWriter_, pipeCanceller_, std::move(searchCoordinator));
    bool subscribed = false;

    for (;;) {
        if (connectionGate->stopping.load(std::memory_order_acquire)) {
            break;
        }
        const auto readPipe = client->Pipe();
        if (!readPipe) break;
        // Shutdown-aware blocking: no polling slice. The reader blocks on
        // INFINITE and is woken only by real I/O or the gate's shutdownEvent.
        // This preserves framing across any deadline expiry because no
        // partial-frame re-arm occurs.
        ffipc::ReceivedFrame frameStorage;
        const ffipc::FrameReadStatus readStatus = ffipc::ReadFrameOverlappedDetailed(
            readPipe->handle, connectionGate->shutdownEvent,
            std::chrono::steady_clock::time_point::max(), &frameStorage);
        if (readStatus != ffipc::FrameReadStatus::Success) {
            if (readStatus == ffipc::FrameReadStatus::Cancelled
                || connectionGate->stopping.load(std::memory_order_acquire)) {
                break;
            }
            break;
        }
        auto frame = std::optional<ffipc::ReceivedFrame>(std::move(frameStorage));
        if (!frame) break;
        auto messageType = ffprotocol::ToUiMessageType(frame->header.messageType);
        if (!messageType) {
            break; // unrecognized message type: protocol violation
        }

        switch (*messageType) {
            case UiMessageType::Subscribe: {
                if (subscribed) {
                    goto disconnected; // duplicate Subscribe on same connection
                }
                // fix-initial-snapshot-handshake: never acknowledge a
                // subscription with an unusable snapshot.
                const uint64_t ackGeneration = snapshot_.CurrentGeneration();
                const std::wstring sectionName = snapshot_.SectionName();
                if (sectionName.empty() || ackGeneration == 0) {
                    ffprotocol::AppendDiagnostic(ffprotocol::MakeDiagnosticEvent(ffprotocol::DiagnosticCategory::IndexingError,
                                                  ffprotocol::DiagnosticCode::FFDIAG_SNAPSHOT_SUBSCRIBE_INVALID,
                                                  {}, {}, L"subscribe-without-valid-snapshot",
                                                  ERROR_INVALID_STATE, 0));
                    goto disconnected;
                }

                // FF-P1-18: write SubscribeAck + initial EngineStatus BEFORE
                // registering in subscribedClients_ so BroadcastGeneration can
                // never interleave a NewGeneration frame ahead of SubscribeAck.
                std::vector<uint8_t> payload(sizeof(ffprotocol::SubscribeAckPayload) + sectionName.size() * sizeof(wchar_t));
                ffprotocol::SubscribeAckPayload header{ackGeneration, static_cast<uint16_t>(sectionName.size())};
                std::memcpy(payload.data(), &header, sizeof(header));
                std::memcpy(payload.data() + sizeof(header), sectionName.data(), sectionName.size() * sizeof(wchar_t));

                if (!client->Write(static_cast<uint16_t>(UiMessageType::SubscribeAck), payload.data(),
                                   static_cast<uint32_t>(payload.size()))) {
                    goto disconnected;
                }
                BroadcastEngineStatus(client);
                client->StartBroadcastWorker([this](const ClientConnectionPtr& failedClient) {
                    RemoveSubscribedClient(failedClient);
                });
                size_t activeCount = 0;
                {
                    std::lock_guard<std::mutex> lock(clientsMutex_);
                    subscribedClients_.push_back(client);
                    activeCount = subscribedClients_.size();
                }
                subscribed = true;
                if (running_.load(std::memory_order_acquire) && onClientCountChanged) {
                    onClientCountChanged(activeCount);
                }
                const uint64_t latestGeneration = snapshot_.CurrentGeneration();
                if (latestGeneration > ackGeneration) {
                    const ffprotocol::NewGenerationPayload catchUp{latestGeneration};
                    if (!client->Write(static_cast<uint16_t>(UiMessageType::NewGeneration), &catchUp, sizeof(catchUp))) {
                        goto disconnected;
                    }
                }
                break;
            }

            case UiMessageType::RequestDirectory: {
                if (frame->payload.size() < sizeof(ffprotocol::RequestDirectoryHeader)) {
                    goto disconnected;
                }
                ffprotocol::RequestDirectoryHeader header{};
                std::memcpy(&header, frame->payload.data(), sizeof(header));
                if (!ffprotocol::IsUiPathLengthValid(header.pathLengthChars)) {
                    goto disconnected;
                }
                const size_t expectedSize = sizeof(header) + static_cast<size_t>(header.pathLengthChars) * sizeof(wchar_t);
                if (frame->payload.size() != expectedSize) {
                    goto disconnected;
                }
                std::wstring path(
                    reinterpret_cast<const wchar_t*>(frame->payload.data() + sizeof(header)), header.pathLengthChars);
                ffprotocol::AppendDiagnostic(ffprotocol::MakeDiagnosticEvent(ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                              ffprotocol::DiagnosticCode::FFDIAG_ENGINE_DIRECTORY_REQUEST_RECEIVED,
                                              path, {}, L"engine-directory-request-received", 0, 0));
                {
                    std::lock_guard<std::mutex> lock(workMutex_);
                    if (!workStopping_) {
                        const uint64_t reqEpoch = ++dirRequestEpoch_;
                        auto existing = std::find_if(
                            client->pendingDirectoryPaths_.begin(),
                            client->pendingDirectoryPaths_.end(),
                            [&path](const ClientConnection::PendingDirectoryRequest& entry) {
                                return ffprotocol::WindowsPathEqual(entry.path, path);
                            });
                        if (existing != client->pendingDirectoryPaths_.end()) {
                            existing->epoch = reqEpoch;
                        } else {
                            if (client->pendingDirectoryPaths_.size() >=
                                ClientConnection::kMaxPendingDirectoryPaths) {
                                client->pendingDirectoryPaths_.pop_front();
                            }
                            client->pendingDirectoryPaths_.push_back({std::move(path), reqEpoch});
                        }
                        if (!client->directoryTaskQueued_) {
                            client->directoryTaskQueued_ = true;
                            workQueue_.push_back(WorkerTask{WorkerTask::Kind::Directory, client, {}});
                            workCondition_.notify_one();
                        }
                    }
                }
                break;
            }

            case UiMessageType::ReloadIndexingConfig:
                if (!frame->payload.empty()) goto disconnected;
                {
                    std::lock_guard<std::mutex> lock(workMutex_);
                    if (!workStopping_ && !reloadConfigQueued_) {
                        reloadConfigQueued_ = true;
                        workQueue_.push_back(WorkerTask{WorkerTask::Kind::ReloadConfig, nullptr, {}});
                        workCondition_.notify_one();
                    }
                }
                break;

            case UiMessageType::RequestUnavailableVolumes:
                if (!frame->payload.empty() || !SendUnavailableVolumes(client)) goto disconnected;
                break;

    case UiMessageType::ForgetUnavailableVolume: {
        if (frame->payload.size() != sizeof(ffprotocol::ForgetUnavailableVolumePayload)) goto disconnected;
        ffprotocol::ForgetUnavailableVolumePayload payload{};
        std::memcpy(&payload, frame->payload.data(), sizeof(payload));
        if (payload.volumeRowId <= 0 || !SendForgetUnavailableVolumeResult(client, payload.volumeRowId)) {
            goto disconnected;
        }
        break;
    }

    case UiMessageType::RequestFolderAggregate: {
        if (frame->payload.size() != sizeof(ffprotocol::RequestFolderAggregatePayload)) goto disconnected;
        bool queued = false;
        {
            std::lock_guard<std::mutex> lock(workMutex_);
            if (!workStopping_ && pendingAggregateTasks_ < kMaxPendingFolderAggregates) {
                ++pendingAggregateTasks_;
                workQueue_.push_back(WorkerTask{
                    WorkerTask::Kind::FolderAggregate, client, std::move(frame->payload)});
                workCondition_.notify_one();
                queued = true;
            }
        }
        if (!queued && running_.load(std::memory_order_acquire)) {
            ffprotocol::RequestFolderAggregatePayload request{};
            std::memcpy(&request, frame->payload.data(), sizeof(request));
            SendFolderAggregateResult(client, request.requestId,
                                      ffprotocol::FolderAggregateStatus::Incomplete, 0, 0, 0, 0, 0);
        }
        break;
    }

    case UiMessageType::RequestIndexedSearch:
        if (!HandleRequestIndexedSearch(client, frame->payload)) goto disconnected;
        break;

    case UiMessageType::CancelIndexedSearch: {
        if (frame->payload.size() != sizeof(ffprotocol::CancelIndexedSearchPayload)) goto disconnected;
        ffprotocol::CancelIndexedSearchPayload payload{};
        std::memcpy(&payload, frame->payload.data(), sizeof(payload));
        client->CancelIndexedSearch(payload.requestId);
        break;
    }

    case UiMessageType::RequestVolumeStatus:
        if (onActivity) onActivity();
        if (!frame->payload.empty() || !SendVolumeStatus(client)) goto disconnected;
        break;

    case UiMessageType::SetIndexingPaused: {
        if (frame->payload.size() != sizeof(ffprotocol::SetIndexingPausedPayload)) goto disconnected;
        ffprotocol::SetIndexingPausedPayload payload{};
        std::memcpy(&payload, frame->payload.data(), sizeof(payload));
        const wchar_t letter = static_cast<wchar_t>(towupper(static_cast<wchar_t>(payload.scope)));
        if (payload.scope != 0 && (letter < L'A' || letter > L'Z')) goto disconnected;
        if (payload.paused > 1) goto disconnected;
        if (onSetIndexingPaused) onSetIndexingPaused(payload.scope, payload.paused != 0);
        break;
    }

    case UiMessageType::ReleaseDirectoryWatches: {
        if (onActivity) onActivity();
        const auto request = ffprotocol::ParseReleaseDirectoryWatchesRequest(
            frame->payload.data(), frame->payload.size());
        if (!request) goto disconnected;
        const uint32_t releasedCount = HandleReleaseDirectoryWatches(request->paths);
        const ffprotocol::ReleaseDirectoryWatchesAckPayload ack{request->requestId, releasedCount};
        if (!client->Write(static_cast<uint16_t>(UiMessageType::ReleaseDirectoryWatchesAck),
                           &ack, sizeof(ack))) {
            goto disconnected;
        }
        break;
    }

    case UiMessageType::RequestStorageSnapshot: {
        const auto request = ffprotocol::ParseRequestStorageSnapshot(
            frame->payload.data(), frame->payload.size());
        if (!request) goto disconnected;
        bool queued = false;
        {
            std::lock_guard<std::mutex> lock(workMutex_);
            if (!workStopping_ && pendingStorageSnapshotTasks_ < kMaxPendingStorageSnapshots) {
                ++pendingStorageSnapshotTasks_;
                workQueue_.push_back(WorkerTask{
                    WorkerTask::Kind::StorageSnapshot, client, std::move(frame->payload)});
                workCondition_.notify_one();
                queued = true;
            }
        }
        if (!queued && running_.load(std::memory_order_acquire)) {
            SendStorageSnapshotReady(client, {
                request->requestId, ffprotocol::StorageSnapshotStatus::Failed, 0, {}});
        }
        break;
    }

    default:
        goto disconnected; // reply-only types are illegal from a client
        }
    }

disconnected:
    {
        std::lock_guard<std::mutex> lock(workMutex_);
        client->pendingDirectoryPaths_.clear();
    }
    if (subscribed) {
        RemoveSubscribedClient(client);
    }
    client->Close();
}

} // namespace ffengine
