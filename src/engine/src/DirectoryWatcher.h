#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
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

#include "ffprotocol/WindowsPath.h"

namespace ffengine {

// recovery-degraded-browsing D5: at most this many concurrently watched
// roots. When the bound is reached the least-recently-watched root is
// evicted (a Watch of an already-watched path refreshes its recency, so
// actively browsed paths are never the victim).
constexpr size_t kMaxWatchedRoots = 32;

struct DirectoryChangeEvent {
    std::wstring directoryPath;
    std::wstring relativeFileName;
    DWORD action = 0;
    DWORD fileAttributes = 0;
    uint64_t sizeBytes = 0;
    uint64_t allocatedSizeBytes = 0;
    bool allocatedSizeKnown = false;
    bool overflowOrRescan = false;
};

// Task 4.6: one ReadDirectoryChangesExW/ReadDirectoryChangesW watch per
// directory the user has browsed or explicitly pinned, while in degraded mode.
// onChanged is invoked whenever the OS reports a change -- callers either
// apply incremental metadata updates or re-enumerate that path and republish a
// new snapshot generation (spec "A newly created file appears without manual
// refresh").
class DirectoryWatcher {
public:
    DirectoryWatcher() = default;

#ifdef FF_DIRECTORY_WATCHER_TESTING
    // Test-only completion injection keeps the production watcher on the real
    // ReadDirectoryChangesW path while making overflow recovery deterministic.
    struct TestCompletion {
        DWORD error = ERROR_SUCCESS;
        DWORD bytesReturned = 0;
    };
    using TestCompletionProvider = std::function<std::optional<TestCompletion>()>;

    // These hooks reach setup failures that cannot be made deterministic by
    // changing a directory on disk.  They are deliberately narrow and are
    // compiled into test targets only; production always calls the Win32 APIs
    // directly.
    using TestOpenDirectoryProvider = std::function<HANDLE(const std::wstring& apiPath)>;
    using TestCreateEventProvider = std::function<HANDLE(bool stopEvent)>;
    using TestArmFailureProvider = std::function<std::optional<DWORD>()>;
    struct TestHooks {
        TestCompletionProvider completionProvider;
        TestOpenDirectoryProvider openDirectoryProvider;
        TestCreateEventProvider createEventProvider;
        TestArmFailureProvider armFailureProvider;
    };

    explicit DirectoryWatcher(TestCompletionProvider testCompletionProvider)
        : testCompletionProvider_(std::move(testCompletionProvider)) {}
    explicit DirectoryWatcher(TestHooks testHooks)
        : testCompletionProvider_(std::move(testHooks.completionProvider)),
          testOpenDirectoryProvider_(std::move(testHooks.openDirectoryProvider)),
          testCreateEventProvider_(std::move(testHooks.createEventProvider)),
          testArmFailureProvider_(std::move(testHooks.armFailureProvider)) {}
#endif

    ~DirectoryWatcher();

    using ChangeCallback = std::function<void(const std::wstring& path)>;
    using EventCallback = std::function<void(const DirectoryChangeEvent& event)>;

    // Idempotent: watching an already-watched path is a no-op (and refreshes
    // its recency). Bounded by kMaxWatchedRoots with LRU eviction.
    // Returns false when setup failed.  By default, a failed setup still invokes
    // the callback once after the old entry is stopped, giving callers a final
    // enumeration/publication opportunity instead of leaving a successful
    // initial listing silently stale; callers that immediately enumerate on
    // return can pass invokeCallbackOnSetupFailure = false.
    bool Watch(const std::wstring& path, ChangeCallback onChanged,
               bool invokeCallbackOnSetupFailure = true);
    bool Watch(const std::wstring& path, EventCallback onChanged,
               bool invokeCallbackOnSetupFailure = true);
    bool WatchWithEvents(const std::wstring& path, EventCallback onChanged,
                         bool invokeCallbackOnSetupFailure = true);
    void Unwatch(const std::wstring& path);
    size_t UnwatchSubtree(const std::wstring& rootPath);
    void UnwatchAll();

private:
    struct WatchStartupState {
        std::mutex mutex;
        std::condition_variable condition;
        bool signaled = false;
        bool ready = false;
    };

    struct WatchEntry {
        HANDLE directoryHandle = INVALID_HANDLE_VALUE;
        HANDLE stopEvent = nullptr;
        std::thread thread;
        std::shared_ptr<std::atomic_bool> stopRequested = std::make_shared<std::atomic_bool>(false);
        std::shared_ptr<std::atomic_bool> finished = std::make_shared<std::atomic_bool>(false);
        std::shared_ptr<WatchStartupState> startupState = std::make_shared<WatchStartupState>();
    };

    bool WatchInternal(const std::wstring& path, ChangeCallback changeCallback,
                       EventCallback eventCallback, bool invokeCallbackOnSetupFailure);
    void StopEntry(WatchEntry& entry);
    static void WatchLoop(HANDLE directoryHandle, HANDLE stopEvent, const std::wstring& path,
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
                          );

    std::mutex mutex_;
    std::map<std::wstring, std::unique_ptr<WatchEntry>, ffprotocol::CaseInsensitivePathLess> watches_;
    std::deque<std::wstring> accessOrder_; // least-recently-watched first
#ifdef FF_DIRECTORY_WATCHER_TESTING
    TestCompletionProvider testCompletionProvider_;
    TestOpenDirectoryProvider testOpenDirectoryProvider_;
    TestCreateEventProvider testCreateEventProvider_;
    TestArmFailureProvider testArmFailureProvider_;
#endif
};

} // namespace ffengine
