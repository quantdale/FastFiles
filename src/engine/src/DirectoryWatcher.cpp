#include "DirectoryWatcher.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "ffprotocol/Diagnostics.h"

namespace ffengine {

namespace {
constexpr DWORD kNotifyFilter =
    FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
    FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE;
// recovery-degraded-browsing 5.2: after this many consecutive change-buffer
// overflows the watch stops (with a log entry) instead of re-arming forever
// against a directory that changes faster than the buffer can drain.
constexpr int kMaxConsecutiveWatchOverflows = 8;
constexpr size_t kWatchBufferBytes = 64 * 1024;
// Coalesce burst change notifications (e.g., builds or package installs) per
// watched directory so rapid file storms cannot trigger hundreds of full
// directory re-scans and snapshot publishes per second.
constexpr std::chrono::milliseconds kWatchCoalesceWindow{75};

using ReadDirectoryChangesExWFn = BOOL(WINAPI*)(
    HANDLE hDirectory,
    LPVOID lpBuffer,
    DWORD nBufferLength,
    BOOL bWatchSubtree,
    DWORD dwNotifyFilter,
    LPDWORD lpBytesReturned,
    LPOVERLAPPED lpOverlapped,
    LPOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine,
    READ_DIRECTORY_NOTIFY_INFORMATION_CLASS ReadDirectoryNotifyInformationClass);

ReadDirectoryChangesExWFn ResolveReadDirectoryChangesExW() noexcept {
    static const ReadDirectoryChangesExWFn fn = []() noexcept -> ReadDirectoryChangesExWFn {
        const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        if (kernel32 == nullptr) {
            return nullptr;
        }
        const FARPROC proc = GetProcAddress(kernel32, "ReadDirectoryChangesExW");
        ReadDirectoryChangesExWFn resolved = nullptr;
        if (proc != nullptr) {
            static_assert(sizeof(resolved) == sizeof(proc));
            std::memcpy(&resolved, &proc, sizeof(resolved));
        }
        return resolved;
    }();
    return fn;
}

bool IsUnsupportedExtendedWatchError(DWORD error) noexcept {
    return error == ERROR_INVALID_PARAMETER ||
           error == ERROR_NOT_SUPPORTED ||
           error == ERROR_INVALID_FUNCTION;
}

bool ParseExtendedNotifications(const uint8_t* data, size_t totalBytes,
                                const std::wstring& directoryPath,
                                std::vector<DirectoryChangeEvent>& outEvents) {
    outEvents.clear();
    if (data == nullptr || totalBytes == 0 || totalBytes > kWatchBufferBytes) {
        return false;
    }
    constexpr size_t kMinRecordBytes = offsetof(FILE_NOTIFY_EXTENDED_INFORMATION, FileName);
    size_t offset = 0;
    for (;;) {
        if (offset > totalBytes || totalBytes - offset < kMinRecordBytes) {
            outEvents.clear();
            return false;
        }
        const size_t remainingBytes = totalBytes - offset;
        FILE_NOTIFY_EXTENDED_INFORMATION info{};
        std::memcpy(&info, data + offset, kMinRecordBytes);

        size_t recordLimit = remainingBytes;
        if (info.NextEntryOffset != 0) {
            if (info.NextEntryOffset < kMinRecordBytes ||
                (info.NextEntryOffset % sizeof(DWORD)) != 0 ||
                info.NextEntryOffset > remainingBytes) {
                outEvents.clear();
                return false;
            }
            recordLimit = info.NextEntryOffset;
        }

        if (info.FileNameLength == 0 ||
            (info.FileNameLength % sizeof(WCHAR)) != 0 ||
            info.FileNameLength > recordLimit - kMinRecordBytes) {
            outEvents.clear();
            return false;
        }

        const size_t nameChars = info.FileNameLength / sizeof(WCHAR);
        std::wstring relativeName(nameChars, L'\0');
        std::memcpy(relativeName.data(), data + offset + kMinRecordBytes, info.FileNameLength);

        DirectoryChangeEvent ev;
        ev.directoryPath = directoryPath;
        ev.relativeFileName = std::move(relativeName);
        ev.action = info.Action;
        ev.fileAttributes = info.FileAttributes;
        const bool isDir = (info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const bool isRemoval =
            info.Action == FILE_ACTION_REMOVED || info.Action == FILE_ACTION_RENAMED_OLD_NAME;
        if (isDir || isRemoval) {
            ev.sizeBytes = 0;
            ev.allocatedSizeBytes = 0;
            ev.allocatedSizeKnown = false;
        } else {
            ev.sizeBytes = info.FileSize.QuadPart >= 0
                ? static_cast<uint64_t>(info.FileSize.QuadPart)
                : 0;
            ev.allocatedSizeKnown = info.AllocatedLength.QuadPart >= 0;
            ev.allocatedSizeBytes = ev.allocatedSizeKnown
                ? static_cast<uint64_t>(info.AllocatedLength.QuadPart)
                : 0;
        }
        outEvents.push_back(std::move(ev));

        if (info.NextEntryOffset == 0) {
            break;
        }
        offset += info.NextEntryOffset;
    }
    return !outEvents.empty();
}

bool ParseBasicNotifications(const uint8_t* data, size_t totalBytes,
                             const std::wstring& directoryPath,
                             std::vector<DirectoryChangeEvent>& outEvents) {
    outEvents.clear();
    if (data == nullptr || totalBytes == 0 || totalBytes > kWatchBufferBytes) {
        return false;
    }
    constexpr size_t kMinRecordBytes = offsetof(FILE_NOTIFY_INFORMATION, FileName);
    size_t offset = 0;
    for (;;) {
        if (offset > totalBytes || totalBytes - offset < kMinRecordBytes) {
            outEvents.clear();
            return false;
        }
        const size_t remainingBytes = totalBytes - offset;
        FILE_NOTIFY_INFORMATION info{};
        std::memcpy(&info, data + offset, kMinRecordBytes);

        size_t recordLimit = remainingBytes;
        if (info.NextEntryOffset != 0) {
            if (info.NextEntryOffset < kMinRecordBytes ||
                (info.NextEntryOffset % sizeof(DWORD)) != 0 ||
                info.NextEntryOffset > remainingBytes) {
                outEvents.clear();
                return false;
            }
            recordLimit = info.NextEntryOffset;
        }

        if (info.FileNameLength == 0 ||
            (info.FileNameLength % sizeof(WCHAR)) != 0 ||
            info.FileNameLength > recordLimit - kMinRecordBytes) {
            outEvents.clear();
            return false;
        }

        const size_t nameChars = info.FileNameLength / sizeof(WCHAR);
        std::wstring relativeName(nameChars, L'\0');
        std::memcpy(relativeName.data(), data + offset + kMinRecordBytes, info.FileNameLength);

        DirectoryChangeEvent ev;
        ev.directoryPath = directoryPath;
        ev.relativeFileName = std::move(relativeName);
        ev.action = info.Action;
        ev.fileAttributes = 0;
        ev.sizeBytes = 0;
        ev.allocatedSizeBytes = 0;
        ev.allocatedSizeKnown = false;
        outEvents.push_back(std::move(ev));

        if (info.NextEntryOffset == 0) {
            break;
        }
        offset += info.NextEntryOffset;
    }
    return !outEvents.empty();
}

std::wstring ExtendedApiPath(const std::wstring& path) {
    std::wstring normalized = path;
    std::replace(normalized.begin(), normalized.end(), L'/', L'\\');
    if (normalized.starts_with(L"\\\\?\\") || normalized.starts_with(L"\\\\.\\")) {
        return normalized;
    }
    if (normalized.starts_with(L"\\\\")) {
        return L"\\\\?\\UNC\\" + normalized.substr(2);
    }
    if (normalized.size() >= 2 && normalized[1] == L':') {
        if (normalized.size() == 2) {
            normalized.push_back(L'\\');
        }
        return L"\\\\?\\" + normalized;
    }
    return normalized;
}
} // namespace

DirectoryWatcher::~DirectoryWatcher() {
    UnwatchAll();
}

bool DirectoryWatcher::Watch(const std::wstring& path, ChangeCallback onChanged,
                             const bool invokeCallbackOnSetupFailure) {
    return WatchInternal(path, std::move(onChanged), {}, invokeCallbackOnSetupFailure);
}

bool DirectoryWatcher::Watch(const std::wstring& path, EventCallback onChanged,
                             const bool invokeCallbackOnSetupFailure) {
    return WatchInternal(path, {}, std::move(onChanged), invokeCallbackOnSetupFailure);
}

bool DirectoryWatcher::WatchWithEvents(const std::wstring& path, EventCallback onChanged,
                                       const bool invokeCallbackOnSetupFailure) {
    return WatchInternal(path, {}, std::move(onChanged), invokeCallbackOnSetupFailure);
}

bool DirectoryWatcher::WatchInternal(const std::wstring& path, ChangeCallback changeCallback,
                                     EventCallback eventCallback,
                                     const bool invokeCallbackOnSetupFailure) {
    std::vector<std::unique_ptr<WatchEntry>> toStop;
    std::shared_ptr<WatchStartupState> startupState;
    bool watchInstalled = false;
    bool finalRefreshRequired = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto existing = watches_.find(path);
        if (existing != watches_.end() && !existing->second->finished->load()) {
            // Refresh recency so an actively browsed path is never the
            // eviction victim (recovery-degraded-browsing 5.1).
            auto it = std::find_if(accessOrder_.begin(), accessOrder_.end(), [&](const std::wstring& watchedPath) {
                return ffprotocol::WindowsPathEqual(watchedPath, path);
            });
            if (it != accessOrder_.end()) {
                accessOrder_.erase(it);
                accessOrder_.push_back(existing->first);
            }
            return true;
        }
        if (existing != watches_.end()) {
            // A worker that gave up after an error remains joinable in the
            // map. Remove it before replacing the watch so a later browse can
            // actually restart monitoring that directory.
            toStop.push_back(std::move(existing->second));
            watches_.erase(existing);
            accessOrder_.erase(std::remove_if(accessOrder_.begin(), accessOrder_.end(), [&](const std::wstring& watchedPath) {
                return ffprotocol::WindowsPathEqual(watchedPath, path);
            }), accessOrder_.end());
        }

        const std::wstring apiPath = ExtendedApiPath(path);
        HANDLE directoryHandle = INVALID_HANDLE_VALUE;
#ifdef FF_DIRECTORY_WATCHER_TESTING
        if (testOpenDirectoryProvider_) {
            directoryHandle = testOpenDirectoryProvider_(apiPath);
        } else
#endif
        {
            directoryHandle = CreateFileW(
                apiPath.c_str(), FILE_LIST_DIRECTORY,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED | FILE_FLAG_OPEN_NO_RECALL, nullptr);
        }
        if (directoryHandle == INVALID_HANDLE_VALUE) {
            // e.g. permission-denied or path gone; the old dead entry (if
            // any) is still stopped below, but no replacement is installed.
            // Surface the failure through the same metadata-only diagnostic
            // channel as every other watcher error path -- otherwise the
            // directory renders once from enumeration and then silently goes
            // stale with no signal at all.
            const DWORD error = GetLastError();
            ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::IndexingError,
                                          ffprotocol::DiagnosticCode::FFDIAG_WATCH_FAILED,
                                          path, {}, L"watch-open-failed", error, 0});
            ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::IndexingError,
                                          ffprotocol::DiagnosticCode::FFDIAG_WATCH_TERMINAL_REFRESH,
                                          path, {}, L"watch-open-final-refresh", error, 0});
            finalRefreshRequired = true;
        } else {
            if (watches_.size() >= kMaxWatchedRoots) {
            // Evict the least-recently-watched root (recovery-degraded-
            // browsing 5.1). The UI re-requests a path when it is browsed
            // again, so the eviction is invisible to normal use.
                while (!accessOrder_.empty() && watches_.count(accessOrder_.front()) == 0) {
                    accessOrder_.pop_front(); // stale entries from evicted watches
                }
                if (!accessOrder_.empty()) {
                    const std::wstring victim = accessOrder_.front();
                    accessOrder_.pop_front();
                    auto victimIt = watches_.find(victim);
                    if (victimIt != watches_.end()) {
                        toStop.push_back(std::move(victimIt->second));
                        watches_.erase(victimIt);
                        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::IndexingError,
                                                      ffprotocol::DiagnosticCode::FFDIAG_WATCH_EVICTED,
                                                      victim, {}, L"watch-evicted", ERROR_TOO_MANY_OPEN_FILES, 0});
                    }
                }
            }

            HANDLE stopEvent = nullptr;
#ifdef FF_DIRECTORY_WATCHER_TESTING
            if (testCreateEventProvider_) {
                stopEvent = testCreateEventProvider_(true);
            } else
#endif
            {
                stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            }
            if (stopEvent == nullptr) {
                const DWORD error = GetLastError();
                CloseHandle(directoryHandle);
                ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::IndexingError,
                                              ffprotocol::DiagnosticCode::FFDIAG_WATCH_EVENT_CREATE_FAILED,
                                              path, {}, L"watch-stop-event-create-failed", error, 0});
                ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::IndexingError,
                                              ffprotocol::DiagnosticCode::FFDIAG_WATCH_TERMINAL_REFRESH,
                                              path, {}, L"watch-stop-event-final-refresh", error, 0});
                finalRefreshRequired = true;
            } else {
                auto entry = std::make_unique<WatchEntry>();
                entry->directoryHandle = directoryHandle;
                entry->stopEvent = stopEvent;
                startupState = entry->startupState;

                const auto stopRequested = entry->stopRequested;
                const auto finished = entry->finished;
#ifdef FF_DIRECTORY_WATCHER_TESTING
                const TestCompletionProvider testCompletionProvider = testCompletionProvider_;
                const TestCreateEventProvider testCreateEventProvider = testCreateEventProvider_;
                const TestArmFailureProvider testArmFailureProvider = testArmFailureProvider_;
                entry->thread = std::thread([directoryHandle, stopEvent, path,
                                             cb = changeCallback, ecb = eventCallback,
                                             stopRequested, finished, startupState,
                                             testCompletionProvider, testCreateEventProvider, testArmFailureProvider] {
                    WatchLoop(directoryHandle, stopEvent, path, cb, ecb, stopRequested, finished, startupState,
                              testCompletionProvider, testCreateEventProvider, testArmFailureProvider);
                });
#else
                entry->thread = std::thread([directoryHandle, stopEvent, path,
                                             cb = changeCallback, ecb = eventCallback,
                                             stopRequested, finished, startupState] {
                    WatchLoop(directoryHandle, stopEvent, path, cb, ecb, stopRequested, finished, startupState);
                });
#endif

                watches_.emplace(path, std::move(entry));
                accessOrder_.push_back(path);
                watchInstalled = true;
            }
        }
    }

    for (auto& entry : toStop) {
        StopEntry(*entry); // outside the lock: StopEntry joins the thread
    }

    if (startupState) {
        std::unique_lock<std::mutex> lock(startupState->mutex);
        startupState->condition.wait_for(lock, std::chrono::seconds(1), [&startupState] {
            return startupState->signaled;
        });
        watchInstalled = watchInstalled && startupState->signaled && startupState->ready;
    }
    if (finalRefreshRequired && invokeCallbackOnSetupFailure) {
        // This runs after the mutex and any retired worker have been released.
        // It is intentionally one-shot; the caller owns re-enumeration and
        // publication, and a later browse can attempt to install the watch
        // again.
        if (eventCallback) {
            DirectoryChangeEvent rescanEvent;
            rescanEvent.directoryPath = path;
            rescanEvent.overflowOrRescan = true;
            eventCallback(rescanEvent);
        } else if (changeCallback) {
            changeCallback(path);
        }
    }
    return watchInstalled;
}

void DirectoryWatcher::WatchLoop(HANDLE directoryHandle, HANDLE stopEvent, const std::wstring& path,
                                 const ChangeCallback& changeCallback,
                                 const EventCallback& eventCallback,
                                 const std::shared_ptr<std::atomic_bool>& stopRequested,
                                 const std::shared_ptr<std::atomic_bool>& finished,
                                 const std::shared_ptr<WatchStartupState>& startupState
#ifdef FF_DIRECTORY_WATCHER_TESTING
                                 , const TestCompletionProvider& testCompletionProvider
                                 , const TestCreateEventProvider& testCreateEventProvider
                                 , const TestArmFailureProvider& testArmFailureProvider
#endif
                                 ) {
    bool startupSignaled = false;
    const auto signalStartup = [&](bool ready = true) {
        if (startupSignaled) {
            return;
        }
        startupSignaled = true;
        {
            std::lock_guard<std::mutex> lock(startupState->mutex);
            startupState->signaled = true;
            startupState->ready = ready;
        }
        startupState->condition.notify_all();
    };

    const auto invokeRescan = [&]() {
        if (eventCallback) {
            DirectoryChangeEvent rescanEvent;
            rescanEvent.directoryPath = path;
            rescanEvent.overflowOrRescan = true;
            eventCallback(rescanEvent);
        } else if (changeCallback) {
            changeCallback(path);
        }
    };

    // 8-byte aligned heap buffer for ReadDirectoryChangesExW(ReadDirectoryNotifyExtendedInformation).
    static_assert(alignof(LARGE_INTEGER) >= 8, "ReadDirectoryChangesExW requires 8-byte buffer alignment");
    std::vector<LARGE_INTEGER> buffer(kWatchBufferBytes / sizeof(LARGE_INTEGER));
    std::vector<DirectoryChangeEvent> parsedEvents;
    int consecutiveOverflows = 0;
    const ReadDirectoryChangesExWFn readDirChangesEx = ResolveReadDirectoryChangesExW();
    bool useExtendedInfo = (readDirChangesEx != nullptr);

    HANDLE ioEvent = nullptr;
#ifdef FF_DIRECTORY_WATCHER_TESTING
    if (testCreateEventProvider) {
        ioEvent = testCreateEventProvider(false);
    } else
#endif
    {
        ioEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    if (ioEvent == nullptr) {
        const DWORD error = GetLastError();
        signalStartup(false);
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::IndexingError,
                                      ffprotocol::DiagnosticCode::FFDIAG_WATCH_EVENT_CREATE_FAILED,
                                      path, {}, L"watch-event-create-failed", error, 0});
        if (!stopRequested->load()) {
            ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::IndexingError,
                                          ffprotocol::DiagnosticCode::FFDIAG_WATCH_TERMINAL_REFRESH,
                                          path, {}, L"watch-event-final-refresh", error, 0});
            invokeRescan();
        }
        finished->store(true);
        return;
    }

#ifdef FF_DIRECTORY_WATCHER_TESTING
    if (testCompletionProvider) {
        // The injected provider does not issue a real overlapped read, so its
        // worker is ready as soon as the event object exists.
        signalStartup();
    }
#endif

    OVERLAPPED overlapped{};
    overlapped.hEvent = ioEvent;

    bool hasLastDispatch = false;
    std::chrono::steady_clock::time_point lastDispatchAt{};
    bool pendingNotify = false;
    std::optional<DirectoryChangeEvent> pendingEvent;

    const auto dispatchNotification = [&](const std::optional<DirectoryChangeEvent>& singleEvent) {
        if (stopRequested->load()) return;
        if (eventCallback) {
            if (singleEvent.has_value()) {
                eventCallback(*singleEvent);
            } else {
                DirectoryChangeEvent rescanEvent;
                rescanEvent.directoryPath = path;
                rescanEvent.overflowOrRescan = true;
                eventCallback(rescanEvent);
            }
        } else if (changeCallback) {
            changeCallback(path);
        }
        hasLastDispatch = true;
        lastDispatchAt = std::chrono::steady_clock::now();
    };

    const auto queueOrDispatchNotification = [&](std::optional<DirectoryChangeEvent> singleEvent,
                                                 const bool allowCoalesce) {
        if (!allowCoalesce) {
            pendingNotify = false;
            pendingEvent.reset();
            dispatchNotification(singleEvent);
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!pendingNotify && (!hasLastDispatch || (now - lastDispatchAt) >= kWatchCoalesceWindow)) {
            dispatchNotification(singleEvent);
            return;
        }
        if (!pendingNotify) {
            pendingNotify = true;
            pendingEvent = std::move(singleEvent);
        } else if (pendingEvent.has_value() && singleEvent.has_value() &&
                   !pendingEvent->overflowOrRescan && !singleEvent->overflowOrRescan &&
                   (singleEvent->action == FILE_ACTION_ADDED || singleEvent->action == FILE_ACTION_MODIFIED) &&
                   ffprotocol::WindowsPathEqual(pendingEvent->relativeFileName, singleEvent->relativeFileName)) {
            pendingEvent = std::move(singleEvent);
        } else {
            pendingEvent.reset();
        }
    };

    const auto processCompletion = [&](DWORD error, DWORD bytesReturned, bool usedExtended,
                                       bool allowCoalesce) {
        if (stopRequested->load() || error == ERROR_OPERATION_ABORTED) {
            return false;
        }
        if (error == ERROR_SUCCESS && bytesReturned != 0) {
            if (stopRequested->load()) return false;
            consecutiveOverflows = 0;
            if (eventCallback) {
                const auto* bytePtr = reinterpret_cast<const uint8_t*>(buffer.data());
                const bool parsed = usedExtended
                    ? ParseExtendedNotifications(bytePtr, bytesReturned, path, parsedEvents)
                    : ParseBasicNotifications(bytePtr, bytesReturned, path, parsedEvents);
                if (parsed && !parsedEvents.empty()) {
                    if (parsedEvents.size() == 1) {
                        queueOrDispatchNotification(std::move(parsedEvents[0]), allowCoalesce);
                    } else {
                        // Deduplicate/coalesce multi-record batches to at most
                        // one callback per buffer. Preserve single-file
                        // metadata patching when every record in the batch
                        // targets the exact same file; otherwise emit a single
                        // coalesced directory rescan.
                        const std::wstring& firstName = parsedEvents.front().relativeFileName;
                        const bool singleFileUpdate = !firstName.empty() && std::all_of(
                            parsedEvents.begin(), parsedEvents.end(),
                            [&firstName](const DirectoryChangeEvent& ev) {
                                return !ev.overflowOrRescan &&
                                       (ev.action == FILE_ACTION_ADDED || ev.action == FILE_ACTION_MODIFIED) &&
                                       ffprotocol::WindowsPathEqual(ev.relativeFileName, firstName);
                            });
                        if (singleFileUpdate) {
                            queueOrDispatchNotification(std::move(parsedEvents.back()), allowCoalesce);
                        } else {
                            queueOrDispatchNotification(std::nullopt, allowCoalesce);
                        }
                    }
                } else {
                    queueOrDispatchNotification(std::nullopt, allowCoalesce);
                }
            } else if (changeCallback) {
                // Coalesced notification: the exact set of notify records
                // isn't needed -- callers re-enumerate the whole directory
                // and republish a snapshot generation.
                queueOrDispatchNotification(std::nullopt, allowCoalesce);
            }
            return true;
        }

        // A zero-byte completion means the change buffer overflowed. Treat
        // that form exactly like ERROR_NOTIFY_ENUM_DIR so the directory is
        // re-enumerated instead of silently losing synchronization.
        if (error == ERROR_SUCCESS && bytesReturned == 0) {
            error = ERROR_NOTIFY_ENUM_DIR;
        }
        if (error == ERROR_NOTIFY_ENUM_DIR) {
            // recovery-degraded-browsing 5.2: the change buffer overflowed --
            // the notification stream is unreliable. Detect, log, re-enumerate
            // (the callback republishes a fresh generation), and re-arm the
            // watch; never silently abandon synchronization.
            ++consecutiveOverflows;
            ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::IndexingError,
                                          ffprotocol::DiagnosticCode::FFDIAG_WATCH_BUFFER_OVERFLOW,
                                          path, {}, L"watch-buffer-overflow", error, 0});
            queueOrDispatchNotification(std::nullopt, false);
            if (stopRequested->load()) return false;
            if (consecutiveOverflows >= kMaxConsecutiveWatchOverflows) {
                ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::IndexingError,
                                              ffprotocol::DiagnosticCode::FFDIAG_WATCH_GAVE_UP,
                                              path, {}, L"watch-gave-up", error, 0});
                return false;
            }
            return true;
        }
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::IndexingError,
                                      ffprotocol::DiagnosticCode::FFDIAG_WATCH_FAILED,
                                      path, {}, L"watch-failed", error, 0});
        // deterministic-missing-path-state D4: terminal non-overflow error --
        // invoke one final refresh callback so the path's current state is
        // published before the watch retires. stopRequested is already false
        // (checked at the top), so this is never a fabricated failure from
        // shutdown/cancellation (task 3.4).
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::IndexingError,
                                      ffprotocol::DiagnosticCode::FFDIAG_WATCH_TERMINAL_REFRESH,
                                      path, {}, L"watch-terminal-refresh", error, 0});
        queueOrDispatchNotification(std::nullopt, false);
        return false;
    };

    bool irpPending = false;
    bool armedWithExtended = useExtendedInfo;

    while (!stopRequested->load()) {
#ifdef FF_DIRECTORY_WATCHER_TESTING
        if (testArmFailureProvider) {
            const std::optional<DWORD> injectedError = testArmFailureProvider();
            if (injectedError.has_value()) {
                signalStartup(false);
                if (!processCompletion(*injectedError, 0, useExtendedInfo, false)) break;
                continue;
            }
        }
        if (testCompletionProvider) {
            const std::optional<TestCompletion> completion = testCompletionProvider();
            if (!completion.has_value()) break;
            if (!processCompletion(completion->error, completion->bytesReturned, useExtendedInfo, false)) break;
            continue;
        }
#endif
        DWORD bytesReturned = 0;
        BOOL started = FALSE;
        DWORD error = ERROR_SUCCESS;

        if (!irpPending) {
            ResetEvent(ioEvent);
            overlapped = {};
            overlapped.hEvent = ioEvent;
            armedWithExtended = useExtendedInfo;

            if (useExtendedInfo && readDirChangesEx != nullptr) {
                started = readDirChangesEx(
                    directoryHandle, buffer.data(), static_cast<DWORD>(kWatchBufferBytes), FALSE,
                    kNotifyFilter, &bytesReturned, &overlapped, nullptr,
                    ReadDirectoryNotifyExtendedInformation);
                if (!started) {
                    error = GetLastError();
                    if (IsUnsupportedExtendedWatchError(error)) {
                        // Fall back to standard ReadDirectoryChangesW BEFORE
                        // signaling startup readiness, and remain on basic mode
                        // for this watch entry.
                        useExtendedInfo = false;
                        armedWithExtended = false;
                        ResetEvent(ioEvent);
                        overlapped = {};
                        overlapped.hEvent = ioEvent;
                        bytesReturned = 0;
                        error = ERROR_SUCCESS;
                        started = ReadDirectoryChangesW(
                            directoryHandle, buffer.data(), static_cast<DWORD>(kWatchBufferBytes), FALSE,
                            kNotifyFilter, &bytesReturned, &overlapped, nullptr);
                        if (!started) {
                            error = GetLastError();
                        }
                    }
                }
            } else {
                started = ReadDirectoryChangesW(
                    directoryHandle, buffer.data(), static_cast<DWORD>(kWatchBufferBytes), FALSE,
                    kNotifyFilter, &bytesReturned, &overlapped, nullptr);
                if (!started) {
                    error = GetLastError();
                }
            }

            // Do not let callers race the first directory change with worker
            // startup. A successful or pending call has armed the real watcher;
            // an immediate failure has made the watch terminal and also releases
            // the caller from the bounded startup wait.
            signalStartup(started || error == ERROR_IO_PENDING);
            if (started || error == ERROR_IO_PENDING) {
                irpPending = true;
            }
        }

        if (irpPending) {
            DWORD waitTimeoutMs = INFINITE;
            if (pendingNotify) {
                const auto now = std::chrono::steady_clock::now();
                const auto target = lastDispatchAt + kWatchCoalesceWindow;
                if (now >= target) {
                    auto eventToDispatch = std::move(pendingEvent);
                    pendingNotify = false;
                    pendingEvent.reset();
                    dispatchNotification(eventToDispatch);
                    continue;
                }
                const auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    target - now).count();
                waitTimeoutMs = remainingMs > 0 ? static_cast<DWORD>(remainingMs) : DWORD{1};
            }

            const HANDLE waitHandles[] = {stopEvent, ioEvent};
            const DWORD waitResult = WaitForMultipleObjects(2, waitHandles, FALSE, waitTimeoutMs);
            if (waitResult == WAIT_OBJECT_0 || stopRequested->load()) {
                // FF-P0-04: wait for the cancelled overlapped IRP to complete
                // before breaking and destroying stack `overlapped` / heap `buffer`.
                if (CancelIoEx(directoryHandle, &overlapped) || GetLastError() != ERROR_NOT_FOUND) {
                    DWORD unused = 0;
                    GetOverlappedResult(directoryHandle, &overlapped, &unused, TRUE);
                }
                irpPending = false;
                break;
            }
            if (waitResult == WAIT_TIMEOUT) {
                if (pendingNotify) {
                    auto eventToDispatch = std::move(pendingEvent);
                    pendingNotify = false;
                    pendingEvent.reset();
                    dispatchNotification(eventToDispatch);
                }
                continue;
            }
            irpPending = false;
            if (waitResult != WAIT_OBJECT_0 + 1) {
                error = GetLastError();
            } else if (!GetOverlappedResult(directoryHandle, &overlapped, &bytesReturned, FALSE)) {
                error = GetLastError();
            } else {
                error = ERROR_SUCCESS;
            }
        }

        if (!stopRequested->load() && armedWithExtended && IsUnsupportedExtendedWatchError(error)) {
            useExtendedInfo = false;
            continue;
        }

        if (!processCompletion(error, bytesReturned, armedWithExtended, true)) break;
    }
    if (irpPending) {
        if (CancelIoEx(directoryHandle, &overlapped) || GetLastError() != ERROR_NOT_FOUND) {
            DWORD unused = 0;
            GetOverlappedResult(directoryHandle, &overlapped, &unused, TRUE);
        }
        irpPending = false;
    }
    CloseHandle(ioEvent);
    finished->store(true);
}

void DirectoryWatcher::StopEntry(WatchEntry& entry) {
    entry.stopRequested->store(true);
    if (entry.stopEvent != nullptr) {
        SetEvent(entry.stopEvent);
    }
    if (entry.thread.joinable()) {
        CancelIoEx(entry.directoryHandle, nullptr);
        entry.thread.join();
    }
    if (entry.directoryHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(entry.directoryHandle);
        entry.directoryHandle = INVALID_HANDLE_VALUE;
    }
    if (entry.stopEvent != nullptr) {
        CloseHandle(entry.stopEvent);
        entry.stopEvent = nullptr;
    }
}

void DirectoryWatcher::Unwatch(const std::wstring& path) {
    std::unique_ptr<WatchEntry> entry;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = watches_.find(path);
        if (it == watches_.end()) {
            return;
        }
        entry = std::move(it->second);
        watches_.erase(it);
        accessOrder_.erase(std::remove_if(accessOrder_.begin(), accessOrder_.end(), [&](const std::wstring& watchedPath) {
            return ffprotocol::WindowsPathEqual(watchedPath, path);
        }), accessOrder_.end());
    }
    StopEntry(*entry);
}

size_t DirectoryWatcher::UnwatchSubtree(const std::wstring& rootPath) {
    if (rootPath.empty()) {
        return 0;
    }
    std::vector<std::unique_ptr<WatchEntry>> toStop;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = watches_.begin(); it != watches_.end();) {
            if (ffprotocol::IsSameOrDescendantWindowsPath(it->first, rootPath)) {
                toStop.push_back(std::move(it->second));
                it = watches_.erase(it);
            } else {
                ++it;
            }
        }
        accessOrder_.erase(
            std::remove_if(accessOrder_.begin(), accessOrder_.end(),
                           [&](const std::wstring& watchedPath) {
                               return ffprotocol::IsSameOrDescendantWindowsPath(watchedPath, rootPath);
                           }),
            accessOrder_.end());
    }
    for (auto& entry : toStop) {
        StopEntry(*entry);
    }
    return toStop.size();
}

void DirectoryWatcher::UnwatchAll() {
    decltype(watches_) toStop;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        toStop = std::move(watches_);
        accessOrder_.clear();
    }
    for (auto& [path, entry] : toStop) {
        StopEntry(*entry);
    }
}

} // namespace ffengine
