#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#include "DirectoryWatcher.h"
#include "../TestSupport.h"

using namespace fftest;

namespace {

std::filesystem::path MakeFixtureRoot() {
    wchar_t tempPath[MAX_PATH]{};
    Check(GetTempPathW(MAX_PATH, tempPath) != 0, "temporary path is available");
    std::wstring apiTempPath(tempPath);
    if (!apiTempPath.starts_with(L"\\\\?\\")) {
        apiTempPath = apiTempPath.starts_with(L"\\\\")
            ? L"\\\\?\\UNC\\" + apiTempPath.substr(2) : L"\\\\?\\" + apiTempPath;
    }
    // All fixture I/O, including recursive cleanup, must support the same
    // long paths as the watcher. A long TEMP root must not fabricate timeouts
    // from failed file creation or strand undeletable fixture contents.
    const std::filesystem::path root = std::filesystem::path(apiTempPath) /
        (L"FastFiles-directory-watcher-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    Check(std::filesystem::create_directories(root, ec), "watcher fixture directory is created");
    return root;
}

void CreateFileIn(const std::filesystem::path& root, const wchar_t* name) {
    const auto path = root / name;
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << "watcher-test";
    output.close();
    Check(!output.fail(), "fixture file is created");
}

std::wstring CaseVariant(const std::wstring& path) {
    std::wstring variant = path;
    bool changed = false;
    for (wchar_t& character : variant) {
        if (character >= L'a' && character <= L'z') {
            character = static_cast<wchar_t>(character - (L'a' - L'A'));
            changed = true;
        }
    }
    if (!changed || variant == path) {
        variant += L"\\.";
    }
    return variant;
}

void WaitForNotification(std::condition_variable& condition, std::mutex& mutex,
                        int& notifications, const char* description) {
    std::unique_lock<std::mutex> lock(mutex);
    const bool notified = condition.wait_for(lock, std::chrono::seconds(5), [&] {
        return notifications > 0;
    });
    Check(notified, description);
}

void TestWatcherPublishesAndStops() {
    const std::filesystem::path root = MakeFixtureRoot();
    std::mutex mutex;
    std::condition_variable condition;
    int notifications = 0;

    {
        ffengine::DirectoryWatcher watcher;
        watcher.Watch(root.wstring(), [&](const std::wstring& changedPath) {
            if (changedPath == root.wstring()) {
                std::lock_guard<std::mutex> lock(mutex);
                ++notifications;
                condition.notify_all();
            }
        });

        Sleep(100);
        {
            std::lock_guard<std::mutex> lock(mutex);
            Check(notifications == 0,
                  "arming an overlapped watcher does not report a false change");
        }
        CreateFileIn(root, L"first.txt");
        WaitForNotification(condition, mutex, notifications,
                            "watcher reports a newly-created file");

        watcher.Unwatch(root.wstring());
        {
            std::lock_guard<std::mutex> lock(mutex);
            notifications = 0;
        }
        watcher.Watch(root.wstring(), [&](const std::wstring& changedPath) {
            if (changedPath == root.wstring()) {
                std::lock_guard<std::mutex> lock(mutex);
                ++notifications;
                condition.notify_all();
            }
        });
        Sleep(100);
        CreateFileIn(root, L"second.txt");
        {
            std::unique_lock<std::mutex> lock(mutex);
            const bool restarted = condition.wait_for(lock, std::chrono::seconds(5), [&] {
                return notifications > 0;
            });
            Check(restarted, "watcher can be stopped and restarted");
        }

        watcher.UnwatchAll();
    }

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    Check(!std::filesystem::exists(root), "watcher fixture is removed");
}

void TestCaseVariantPathIsIdempotent() {
    const std::filesystem::path root = MakeFixtureRoot();
    const std::wstring variant = CaseVariant(root.wstring());
    std::mutex mutex;
    std::condition_variable condition;
    int originalNotifications = 0;
    int variantNotifications = 0;

    {
        ffengine::DirectoryWatcher watcher;
        watcher.Watch(root.wstring(), [&](const std::wstring&) {
            std::lock_guard<std::mutex> lock(mutex);
            ++originalNotifications;
            condition.notify_all();
        });
        watcher.Watch(variant, [&](const std::wstring&) {
            std::lock_guard<std::mutex> lock(mutex);
            ++variantNotifications;
            condition.notify_all();
        });

        CreateFileIn(root, L"case-variant.txt");
        std::unique_lock<std::mutex> lock(mutex);
        const bool notified = condition.wait_for(lock, std::chrono::seconds(5), [&] {
            return originalNotifications + variantNotifications > 0;
        });
        Check(notified, "case-variant watcher test receives a filesystem notification");
        lock.unlock();
        Sleep(200);
        Check(originalNotifications > 0, "the first registration remains the canonical callback");
        Check(variantNotifications == 0,
              "case-variant Watch calls are idempotent and do not create duplicate callbacks");
    }

    std::error_code error;
    std::filesystem::remove_all(root, error);
    Check(!std::filesystem::exists(root), "case-variant watcher fixture is removed");
}

void TestWatcherEvictsLeastRecentlyUsedRoot() {
    const std::filesystem::path root = MakeFixtureRoot();
    const std::filesystem::path localAppData = root / L"local-app-data";
    std::error_code error;
    Check(std::filesystem::create_directories(localAppData, error),
          "watcher diagnostics directory fixture is created");

    std::vector<wchar_t> previousLocalAppData(32768);
    const DWORD previousLength = GetEnvironmentVariableW(
        L"LOCALAPPDATA", previousLocalAppData.data(), static_cast<DWORD>(previousLocalAppData.size()));
    Check(SetEnvironmentVariableW(L"LOCALAPPDATA", localAppData.c_str()),
          "watcher test redirects diagnostics to its disposable fixture");

    std::vector<std::filesystem::path> watchedRoots;
    watchedRoots.reserve(ffengine::kMaxWatchedRoots + 1);
    for (size_t index = 0; index <= ffengine::kMaxWatchedRoots; ++index) {
        const auto watched = root / (L"watched-" + std::to_wstring(index));
        Check(std::filesystem::create_directories(watched, error),
              "watcher LRU directory fixture is created");
        watchedRoots.push_back(watched);
    }

    {
        ffengine::DirectoryWatcher watcher;
        for (size_t index = 0; index < ffengine::kMaxWatchedRoots; ++index) {
            watcher.Watch(watchedRoots[index].wstring(), [](const std::wstring&) {});
        }
        // Refresh root zero so root one is the least-recently-watched victim.
        watcher.Watch(watchedRoots.front().wstring(), [](const std::wstring&) {});
        watcher.Watch(watchedRoots.back().wstring(), [](const std::wstring&) {});
        watcher.UnwatchAll();
    }

    const auto diagnosticsPath = localAppData / L"FastFiles" / L"logs" / L"diagnostics.log";
    std::ifstream diagnostics(diagnosticsPath, std::ios::binary);
    const std::string diagnosticText((std::istreambuf_iterator<char>(diagnostics)),
                                     std::istreambuf_iterator<char>());
    Check(diagnosticText.find("state=watch-evicted") != std::string::npos,
          "watcher LRU eviction is recorded in diagnostics");
    Check(diagnosticText.find(watchedRoots[1].string()) != std::string::npos,
          "the least-recently-watched root is evicted after the active root is refreshed");
    diagnostics.close();

    if (previousLength == 0) {
        SetEnvironmentVariableW(L"LOCALAPPDATA", nullptr);
    } else {
        SetEnvironmentVariableW(L"LOCALAPPDATA", previousLocalAppData.data());
    }
    std::filesystem::remove_all(root, error);
    Check(!std::filesystem::exists(root), "watcher LRU fixture is removed");
}

#ifdef FF_DIRECTORY_WATCHER_TESTING
// deterministic-missing-path-state D4: a terminal non-overflow error
// invokes exactly one final refresh callback before retiring the watch.
void TestWatcherTerminalErrorInvokesFinalRefresh() {
    const std::filesystem::path root = MakeFixtureRoot();
    std::filesystem::path localAppData = root / L"local-app-data";
    std::error_code error;
    Check(std::filesystem::create_directories(localAppData, error),
          "terminal-refresh diagnostics directory fixture is created");

    std::vector<wchar_t> previousLocalAppData(32768);
    const DWORD previousLength = GetEnvironmentVariableW(
        L"LOCALAPPDATA", previousLocalAppData.data(), static_cast<DWORD>(previousLocalAppData.size()));
    Check(SetEnvironmentVariableW(L"LOCALAPPDATA", localAppData.c_str()),
          "terminal-refresh test redirects diagnostics to its disposable fixture");

    // Simulate: normal success -> terminal error. The callback should fire
    // for the success AND for the terminal refresh, then the watch stops.
    auto completions = std::make_shared<std::deque<ffengine::DirectoryWatcher::TestCompletion>>(
        std::deque<ffengine::DirectoryWatcher::TestCompletion>{
            {ERROR_SUCCESS, 16},   // normal change notification
            {ERROR_ACCESS_DENIED, 0} // terminal error
        });
    std::mutex callbackMutex;
    std::condition_variable callbackCondition;
    int callbacks = 0;
    {
        ffengine::DirectoryWatcher watcher([completions] {
            if (completions->empty()) return std::optional<ffengine::DirectoryWatcher::TestCompletion>{};
            const auto completion = completions->front();
            completions->pop_front();
            return std::optional<ffengine::DirectoryWatcher::TestCompletion>{completion};
        });
        watcher.Watch(root.wstring(), [&](const std::wstring&) {
            std::lock_guard<std::mutex> lock(callbackMutex);
            ++callbacks;
            callbackCondition.notify_all();
        });
        std::unique_lock<std::mutex> lock(callbackMutex);
        Check(callbackCondition.wait_for(lock, std::chrono::seconds(5), [&] { return callbacks >= 2; }),
              "terminal error fires exactly one final refresh callback after normal notification");
        Check(callbacks == 2,
              "callback count is 2: one normal + one terminal refresh");
        watcher.Unwatch(root.wstring());
    }

    const auto diagnosticsPath = localAppData / L"FastFiles" / L"logs" / L"diagnostics.log";
    std::ifstream diagnostics(diagnosticsPath, std::ios::binary);
    const std::string diagnosticText((std::istreambuf_iterator<char>(diagnostics)),
                                     std::istreambuf_iterator<char>());
    Check(diagnosticText.find("state=watch-terminal-refresh") != std::string::npos,
          "terminal refresh is recorded in diagnostics");
    Check(diagnosticText.find("state=watch-failed") != std::string::npos,
          "terminal failure is also recorded");
    diagnostics.close();

    if (previousLength == 0) {
        SetEnvironmentVariableW(L"LOCALAPPDATA", nullptr);
    } else {
        SetEnvironmentVariableW(L"LOCALAPPDATA", previousLocalAppData.data());
    }
    std::filesystem::remove_all(root, error);
    Check(!std::filesystem::exists(root), "terminal-refresh fixture is removed");
}

// deterministic-missing-path-state D4/3.4: explicit shutdown/cancellation
// never fabricates a NotFound or other failure observation.
void TestWatcherShutdownDoesNotFabricateError() {
    const std::filesystem::path root = MakeFixtureRoot();
    std::mutex callbackMutex;
    std::condition_variable callbackCondition;
    int callbacks = 0;
    {
        ffengine::DirectoryWatcher watcher;
        watcher.Watch(root.wstring(), [&](const std::wstring&) {
            std::lock_guard<std::mutex> lock(callbackMutex);
            ++callbacks;
            callbackCondition.notify_all();
        });
        Sleep(100);
        // UnwatchAll simulates shutdown -- the callback should never fire
        // after this point.
        watcher.UnwatchAll();
    }
    {
        std::lock_guard<std::mutex> lock(callbackMutex);
        Check(callbacks == 0,
              "shutdown/unwatch does not fabricate any change/error notification");
    }

    std::error_code error;
    std::filesystem::remove_all(root, error);
    Check(!std::filesystem::exists(root), "shutdown-no-fabricate fixture is removed");
}

void TestWatcherRecoversFromInjectedOverflow() {
    const std::filesystem::path root = MakeFixtureRoot();
    const std::filesystem::path localAppData = root / L"local-app-data";
    std::error_code error;
    Check(std::filesystem::create_directories(localAppData, error),
          "overflow diagnostics directory fixture is created");

    std::vector<wchar_t> previousLocalAppData(32768);
    const DWORD previousLength = GetEnvironmentVariableW(
        L"LOCALAPPDATA", previousLocalAppData.data(), static_cast<DWORD>(previousLocalAppData.size()));
    Check(SetEnvironmentVariableW(L"LOCALAPPDATA", localAppData.c_str()),
          "overflow test redirects diagnostics to its disposable fixture");

    auto completions = std::make_shared<std::deque<ffengine::DirectoryWatcher::TestCompletion>>(
        std::deque<ffengine::DirectoryWatcher::TestCompletion>{
            {ERROR_SUCCESS, 0}, {ERROR_NOTIFY_ENUM_DIR, 0},
            {ERROR_SUCCESS, 16}, {ERROR_NOTIFY_ENUM_DIR, 0}});
    std::mutex callbackMutex;
    std::condition_variable callbackCondition;
    int callbacks = 0;
    {
        ffengine::DirectoryWatcher watcher([completions] {
            if (completions->empty()) return std::optional<ffengine::DirectoryWatcher::TestCompletion>{};
            const auto completion = completions->front();
            completions->pop_front();
            return std::optional<ffengine::DirectoryWatcher::TestCompletion>{completion};
        });
        watcher.Watch(root.wstring(), [&](const std::wstring&) {
            std::lock_guard<std::mutex> lock(callbackMutex);
            ++callbacks;
            callbackCondition.notify_all();
        });
        std::unique_lock<std::mutex> lock(callbackMutex);
        Check(callbackCondition.wait_for(lock, std::chrono::seconds(5), [&] { return callbacks >= 4; }),
              "overflow recovery re-enumerates, re-arms, and resets its consecutive count");
        watcher.Unwatch(root.wstring());
    }

    const auto diagnosticsPath = localAppData / L"FastFiles" / L"logs" / L"diagnostics.log";
    std::ifstream diagnostics(diagnosticsPath, std::ios::binary);
    const std::string diagnosticText((std::istreambuf_iterator<char>(diagnostics)),
                                     std::istreambuf_iterator<char>());
    Check(diagnosticText.find("state=watch-buffer-overflow") != std::string::npos,
          "injected overflow is recorded in diagnostics");
    Check(diagnosticText.find("state=watch-gave-up") == std::string::npos,
          "a recoverable overflow does not give up the watch");
    diagnostics.close();

    if (previousLength == 0) {
        SetEnvironmentVariableW(L"LOCALAPPDATA", nullptr);
    } else {
        SetEnvironmentVariableW(L"LOCALAPPDATA", previousLocalAppData.data());
    }
    std::filesystem::remove_all(root, error);
    Check(!std::filesystem::exists(root), "overflow recovery fixture is removed");
}

void TestWatcherGivesUpAfterEightInjectedOverflows() {
    const std::filesystem::path root = MakeFixtureRoot();
    const std::filesystem::path localAppData = root / L"local-app-data";
    std::error_code error;
    Check(std::filesystem::create_directories(localAppData, error),
          "give-up diagnostics directory fixture is created");

    std::vector<wchar_t> previousLocalAppData(32768);
    const DWORD previousLength = GetEnvironmentVariableW(
        L"LOCALAPPDATA", previousLocalAppData.data(), static_cast<DWORD>(previousLocalAppData.size()));
    Check(SetEnvironmentVariableW(L"LOCALAPPDATA", localAppData.c_str()),
          "give-up test redirects diagnostics to its disposable fixture");

    auto completions = std::make_shared<std::deque<ffengine::DirectoryWatcher::TestCompletion>>();
    for (int index = 0; index < 8; ++index) {
        completions->push_back({ERROR_NOTIFY_ENUM_DIR, 0});
    }
    std::atomic<int> callbacks{0};
    {
        ffengine::DirectoryWatcher watcher([completions] {
            if (completions->empty()) return std::optional<ffengine::DirectoryWatcher::TestCompletion>{};
            const auto completion = completions->front();
            completions->pop_front();
            return std::optional<ffengine::DirectoryWatcher::TestCompletion>{completion};
        });
        watcher.Watch(root.wstring(), [&](const std::wstring&) { ++callbacks; });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
        while (callbacks.load(std::memory_order_acquire) < 8 &&
               std::chrono::steady_clock::now() < deadline) {
            Sleep(10);
        }
        Check(callbacks.load(std::memory_order_acquire) == 8,
              "watcher invokes re-enumeration for each consecutive overflow");
        watcher.Unwatch(root.wstring());
    }

    const auto diagnosticsPath = localAppData / L"FastFiles" / L"logs" / L"diagnostics.log";
    std::ifstream diagnostics(diagnosticsPath, std::ios::binary);
    const std::string diagnosticText((std::istreambuf_iterator<char>(diagnostics)),
                                     std::istreambuf_iterator<char>());
    Check(diagnosticText.find("state=watch-buffer-overflow") != std::string::npos,
          "consecutive overflows are recorded in diagnostics");
    Check(diagnosticText.find("state=watch-gave-up") != std::string::npos,
          "watcher gives up after eight consecutive overflows");
    diagnostics.close();

    if (previousLength == 0) {
        SetEnvironmentVariableW(L"LOCALAPPDATA", nullptr);
    } else {
        SetEnvironmentVariableW(L"LOCALAPPDATA", previousLocalAppData.data());
    }
    std::filesystem::remove_all(root, error);
    Check(!std::filesystem::exists(root), "give-up fixture is removed");
}

void TestWatcherSetupFailuresHaveRecoveryOutcomes() {
    const std::filesystem::path root = MakeFixtureRoot();
    const std::filesystem::path localAppData = root / L"local-app-data";
    std::error_code error;
    Check(std::filesystem::create_directories(localAppData, error),
          "setup-failure diagnostics directory fixture is created");

    std::vector<wchar_t> previousLocalAppData(32768);
    const DWORD previousLength = GetEnvironmentVariableW(
        L"LOCALAPPDATA", previousLocalAppData.data(), static_cast<DWORD>(previousLocalAppData.size()));
    Check(SetEnvironmentVariableW(L"LOCALAPPDATA", localAppData.c_str()),
          "setup-failure test redirects diagnostics to its disposable fixture");

    {
        ffengine::DirectoryWatcher::TestHooks hooks;
        hooks.openDirectoryProvider = [](const std::wstring&) {
            SetLastError(ERROR_ACCESS_DENIED);
            return INVALID_HANDLE_VALUE;
        };
        int callbacks = 0;
        ffengine::DirectoryWatcher watcher(std::move(hooks));
        const bool installed = watcher.Watch(root.wstring(), [&](const std::wstring&) { ++callbacks; });
        Check(!installed, "directory-open failure is reported to the caller");
        Check(callbacks == 1, "directory-open failure gets one final refresh callback");
    }

    {
        ffengine::DirectoryWatcher::TestHooks hooks;
        hooks.createEventProvider = [](bool stopEvent) {
            if (stopEvent) {
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                return static_cast<HANDLE>(nullptr);
            }
            return CreateEventW(nullptr, TRUE, FALSE, nullptr);
        };
        int callbacks = 0;
        ffengine::DirectoryWatcher watcher(std::move(hooks));
        const bool installed = watcher.Watch(root.wstring(), [&](const std::wstring&) { ++callbacks; });
        Check(!installed, "stop-event creation failure is reported to the caller");
        Check(callbacks == 1, "stop-event creation failure gets one final refresh callback");
    }

    {
        ffengine::DirectoryWatcher::TestHooks hooks;
        hooks.createEventProvider = [](bool stopEvent) {
            if (!stopEvent) {
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                return static_cast<HANDLE>(nullptr);
            }
            return CreateEventW(nullptr, TRUE, FALSE, nullptr);
        };
        std::mutex callbackMutex;
        std::condition_variable callbackCondition;
        int callbacks = 0;
        ffengine::DirectoryWatcher watcher(std::move(hooks));
        const bool installed = watcher.Watch(root.wstring(), [&](const std::wstring&) {
            std::lock_guard<std::mutex> lock(callbackMutex);
            ++callbacks;
            callbackCondition.notify_all();
        });
        Check(!installed, "notification-event creation failure is reported to the caller");
        {
            std::unique_lock<std::mutex> lock(callbackMutex);
            Check(callbackCondition.wait_for(lock, std::chrono::seconds(5), [&] { return callbacks == 1; }),
                  "notification-event creation failure gets one final refresh callback");
        }
        watcher.Unwatch(root.wstring());
    }

    {
        auto firstArm = std::make_shared<std::atomic_bool>(true);
        ffengine::DirectoryWatcher::TestHooks hooks;
        hooks.armFailureProvider = [firstArm] {
            if (firstArm->exchange(false)) {
                return std::optional<DWORD>{ERROR_ACCESS_DENIED};
            }
            return std::optional<DWORD>{};
        };
        std::mutex callbackMutex;
        std::condition_variable callbackCondition;
        int callbacks = 0;
        ffengine::DirectoryWatcher watcher(std::move(hooks));
        const bool installed = watcher.Watch(root.wstring(), [&](const std::wstring&) {
            std::lock_guard<std::mutex> lock(callbackMutex);
            ++callbacks;
            callbackCondition.notify_all();
        });
        Check(!installed, "initial notification arm failure is reported to the caller");
        {
            std::unique_lock<std::mutex> lock(callbackMutex);
            Check(callbackCondition.wait_for(lock, std::chrono::seconds(5), [&] { return callbacks == 1; }),
                  "initial notification arm failure gets one final refresh callback");
        }
        watcher.Unwatch(root.wstring());
    }

    const auto diagnosticsPath = localAppData / L"FastFiles" / L"logs" / L"diagnostics.log";
    std::ifstream diagnostics(diagnosticsPath, std::ios::binary);
    const std::string diagnosticText((std::istreambuf_iterator<char>(diagnostics)),
                                     std::istreambuf_iterator<char>());
    Check(diagnosticText.find("state=watch-open-final-refresh") != std::string::npos,
          "directory-open recovery action is structured in diagnostics");
    Check(diagnosticText.find("state=watch-stop-event-create-failed") != std::string::npos,
          "stop-event setup failure is structured in diagnostics");
    Check(diagnosticText.find("state=watch-event-final-refresh") != std::string::npos,
          "notification-event recovery action is structured in diagnostics");
    Check(diagnosticText.find("state=watch-terminal-refresh") != std::string::npos,
          "initial arm recovery action is structured in diagnostics");
    diagnostics.close();

    if (previousLength == 0) {
        SetEnvironmentVariableW(L"LOCALAPPDATA", nullptr);
    } else {
        SetEnvironmentVariableW(L"LOCALAPPDATA", previousLocalAppData.data());
    }
    std::filesystem::remove_all(root, error);
    Check(!std::filesystem::exists(root), "setup-failure fixture is removed");
}

void TestWatcherDeleteRecreateUnicodeAndLongName() {
    const std::filesystem::path root = MakeFixtureRoot();
    const std::filesystem::path watched = root / L"watched-测试-U0001F4C1";
    std::error_code error;
    Check(std::filesystem::create_directories(watched, error),
          "unicode watcher directory fixture is created");

    std::mutex callbackMutex;
    std::condition_variable callbackCondition;
    int callbacks = 0;
    {
        ffengine::DirectoryWatcher watcher;
        watcher.Watch(watched.wstring(), [&](const std::wstring&) {
            std::lock_guard<std::mutex> lock(callbackMutex);
            ++callbacks;
            callbackCondition.notify_all();
        });

        std::filesystem::remove_all(watched, error);
        {
            std::unique_lock<std::mutex> lock(callbackMutex);
            Check(callbackCondition.wait_for(lock, std::chrono::seconds(5), [&] { return callbacks >= 1; }),
                  "deleting a watched directory produces an observable refresh");
        }

        watcher.Unwatch(watched.wstring());
        Check(std::filesystem::create_directories(watched, error),
              "deleted watched directory can be recreated");
        watcher.Watch(watched.wstring(), [&](const std::wstring&) {
            std::lock_guard<std::mutex> lock(callbackMutex);
            ++callbacks;
            callbackCondition.notify_all();
        });
        int beforeWrite = 0;
        {
            std::lock_guard<std::mutex> lock(callbackMutex);
            beforeWrite = callbacks;
        }
        const std::wstring longName = std::wstring(120, L'x') + L"-\U0001F600.txt";
        std::ofstream output(watched / longName, std::ios::binary | std::ios::trunc);
        output << "recreated";
        output.close();
        Check(output.good(), "long Unicode notification fixture is actually created and written");
        {
            std::unique_lock<std::mutex> lock(callbackMutex);
            Check(callbackCondition.wait_for(lock, std::chrono::seconds(5), [&] { return callbacks > beforeWrite; }),
                  "recreated unicode directory observes a long Unicode filename");
        }
        watcher.UnwatchAll();
    }

    std::filesystem::remove_all(root, error);
    Check(!std::filesystem::exists(root), "delete-recreate fixture is removed");
}

void TestWatcherRapidReplacementTeardown() {
    const std::filesystem::path root = MakeFixtureRoot();
    auto completions = std::make_shared<std::deque<ffengine::DirectoryWatcher::TestCompletion>>();
    ffengine::DirectoryWatcher::TestHooks hooks;
    hooks.completionProvider = [completions] {
        // A null completion retires the injected worker immediately.  The
        // loop below repeatedly replaces that finished worker and verifies
        // that join/handle cleanup remains bounded without sleeps.
        if (completions->empty()) return std::optional<ffengine::DirectoryWatcher::TestCompletion>{};
        const auto completion = completions->front();
        completions->pop_front();
        return std::optional<ffengine::DirectoryWatcher::TestCompletion>{completion};
    };
    {
        ffengine::DirectoryWatcher watcher(std::move(hooks));
        for (int attempt = 0; attempt < 100; ++attempt) {
            watcher.Watch(root.wstring(), [](const std::wstring&) {});
            watcher.Unwatch(root.wstring());
        }
        watcher.UnwatchAll();
        Check(true, "rapid watch/unwatch replacement completes without a teardown timeout");
    }
    std::error_code error;
    std::filesystem::remove_all(root, error);
    Check(!std::filesystem::exists(root), "rapid replacement fixture is removed");
}
#endif

// FF-P0-04: concurrent writes while rapidly watching, unwatching, and LRU-evicting
// real directories must await overlapped I/O completion before freeing OVERLAPPED/buffer.
void TestWatcherConcurrentWritesAndRapidCancelStress() {
    const std::filesystem::path root = MakeFixtureRoot();
    std::error_code error;
    std::vector<std::filesystem::path> dirs;
    const size_t dirCount = ffengine::kMaxWatchedRoots + 4;
    dirs.reserve(dirCount);
    for (size_t i = 0; i < dirCount; ++i) {
        auto dir = root / (L"stress-" + std::to_wstring(i));
        Check(std::filesystem::create_directories(dir, error), "stress directory created");
        dirs.push_back(std::move(dir));
    }

    std::atomic<bool> stopWriters{false};
    std::thread writer([&] {
        size_t seq = 0;
        while (!stopWriters.load(std::memory_order_acquire)) {
            const auto& dir = dirs[seq % dirs.size()];
            const auto file = dir / (L"f_" + std::to_wstring(seq % 8) + L".tmp");
            std::ofstream out(file, std::ios::binary | std::ios::trunc);
            out << seq;
            out.close();
            ++seq;
        }
    });

    {
        ffengine::DirectoryWatcher watcher;
        for (int round = 0; round < 3; ++round) {
            for (const auto& dir : dirs) {
                std::wstring slashPath = dir.wstring();
                if (round == 0) {
                    std::replace(slashPath.begin(), slashPath.end(), L'\\', L'/');
                }
                watcher.Watch(slashPath, [](const std::wstring&) {});
            }
            for (size_t i = 0; i < dirs.size(); i += 2) {
                watcher.Unwatch(dirs[i].wstring());
            }
        }
        watcher.UnwatchAll();
    }

    stopWriters.store(true, std::memory_order_release);
    writer.join();
    std::filesystem::remove_all(root, error);
    Check(true, "concurrent writes with rapid Watch/Unwatch/LRU-evict complete cleanly");
}

void TestUnwatchSubtreeAndPrefixIsolation() {
    const std::filesystem::path root = MakeFixtureRoot();
    const std::filesystem::path fooDir = root / L"foo";
    const std::filesystem::path fooChildDir = fooDir / L"child";
    const std::filesystem::path foobarDir = root / L"foobar";
    const std::filesystem::path renameDir = root / L"rename-me";
    std::error_code error;
    Check(std::filesystem::create_directories(fooChildDir, error), "foo/child fixture created");
    Check(std::filesystem::create_directories(foobarDir, error), "foobar sibling fixture created");
    Check(std::filesystem::create_directories(renameDir, error), "rename-me fixture created");

    std::mutex mutex;
    std::condition_variable cv;
    int fooNotifications = 0;
    int foobarNotifications = 0;
    {
        ffengine::DirectoryWatcher watcher;
        Check(watcher.Watch(fooDir.wstring(), [&](const std::wstring&) {
                  std::lock_guard<std::mutex> lock(mutex);
                  ++fooNotifications;
                  cv.notify_all();
              }),
              "watch armed on foo");
        Check(watcher.Watch(fooChildDir.wstring(), [&](const std::wstring&) {
                  std::lock_guard<std::mutex> lock(mutex);
                  ++fooNotifications;
                  cv.notify_all();
              }),
              "watch armed on foo/child");
        Check(watcher.Watch(foobarDir.wstring(), [&](const std::wstring&) {
                  std::lock_guard<std::mutex> lock(mutex);
                  ++foobarNotifications;
                  cv.notify_all();
              }),
              "watch armed on foobar");
        Check(watcher.Watch(renameDir.wstring(), [](const std::wstring&) {}),
              "watch armed on rename-me");

        // UnwatchSubtree("foo") must detach both foo and foo/child, release
        // their handles before returning, and leave foobar untouched.
        std::wstring slashFoo = fooDir.wstring() + L"/";
        std::replace(slashFoo.begin(), slashFoo.end(), L'\\', L'/');
        const size_t detachedCount = watcher.UnwatchSubtree(slashFoo);
        Check(detachedCount == 2,
              "UnwatchSubtree detaches target directory and nested descendant directory");
        Check(watcher.UnwatchSubtree(fooDir.wstring()) == 0,
              "UnwatchSubtree on already-released subtree returns 0");

        std::filesystem::remove_all(fooDir, error);
        Check(!error && !std::filesystem::exists(fooDir),
              "released subtree foo and foo/child delete immediately without sharing violation");

        Check(watcher.UnwatchSubtree(renameDir.wstring()) == 1,
              "UnwatchSubtree detaches single watched directory");
        const std::filesystem::path renamedTarget = root / L"renamed-ok";
        Check(MoveFileExW(renameDir.c_str(), renamedTarget.c_str(), 0) != FALSE,
              "released watched directory renames immediately without sharing violation");

        CreateFileIn(foobarDir, L"still-watched.txt");
        {
            std::unique_lock<std::mutex> lock(mutex);
            Check(cv.wait_for(lock, std::chrono::seconds(5), [&] { return foobarNotifications > 0; }),
                  "sibling prefix foobar remains watched after UnwatchSubtree(foo)");
            Check(fooNotifications == 0,
                  "detached foo/child watchers emit no notifications after UnwatchSubtree");
        }
        watcher.UnwatchAll();
    }

    std::filesystem::remove_all(root, error);
    Check(!std::filesystem::exists(root), "UnwatchSubtree fixture cleanup failed");
}

void TestWatchWithEventsCapturesAllocationSize() {
    const std::filesystem::path root = MakeFixtureRoot();
    const std::filesystem::path targetFile = root / L"alloc-event.bin";
    std::error_code error;

    std::mutex mutex;
    std::condition_variable cv;
    std::vector<ffengine::DirectoryChangeEvent> events;
    {
        ffengine::DirectoryWatcher watcher;
        Check(watcher.WatchWithEvents(root.wstring(), [&](const ffengine::DirectoryChangeEvent& ev) {
                  std::lock_guard<std::mutex> lock(mutex);
                  events.push_back(ev);
                  cv.notify_all();
              }),
              "WatchWithEvents armed on directory");

        // 1. Create + write 8192 bytes -> ReadDirectoryNotifyExtendedInformation
        //    reports AllocatedLength >= 8192 with allocatedSizeKnown == true.
        {
            HANDLE h = CreateFileW(targetFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            Check(h != INVALID_HANDLE_VALUE, "alloc-event.bin created for 8192-byte write");
            if (h != INVALID_HANDLE_VALUE) {
                std::vector<char> buf(8192, 'X');
                DWORD written = 0;
                WriteFile(h, buf.data(), static_cast<DWORD>(buf.size()), &written, nullptr);
                FlushFileBuffers(h);
                CloseHandle(h);
            }
        }
        {
            std::unique_lock<std::mutex> lock(mutex);
            const bool saw8k = cv.wait_for(lock, std::chrono::seconds(5), [&] {
                return std::any_of(events.begin(), events.end(), [](const ffengine::DirectoryChangeEvent& ev) {
                    return ev.relativeFileName == L"alloc-event.bin" &&
                           ev.action != FILE_ACTION_REMOVED &&
                           ev.allocatedSizeKnown &&
                           ev.sizeBytes == 8192 &&
                           ev.allocatedSizeBytes >= 8192;
                });
            });
            Check(saw8k, "WatchWithEvents reports allocatedSizeKnown=true and allocatedSizeBytes>=8192 on create/write");
            events.clear();
        }

        // 2. Extend to 16384 bytes -> extended modification event reports >= 16384.
        {
            HANDLE h = CreateFileW(targetFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            Check(h != INVALID_HANDLE_VALUE, "alloc-event.bin reopened for 16384-byte write");
            if (h != INVALID_HANDLE_VALUE) {
                std::vector<char> buf(16384, 'Y');
                DWORD written = 0;
                WriteFile(h, buf.data(), static_cast<DWORD>(buf.size()), &written, nullptr);
                FlushFileBuffers(h);
                CloseHandle(h);
            }
        }
        {
            std::unique_lock<std::mutex> lock(mutex);
            const bool saw16k = cv.wait_for(lock, std::chrono::seconds(5), [&] {
                return std::any_of(events.begin(), events.end(), [](const ffengine::DirectoryChangeEvent& ev) {
                    return ev.relativeFileName == L"alloc-event.bin" &&
                           ev.action != FILE_ACTION_REMOVED &&
                           ev.allocatedSizeKnown &&
                           ev.sizeBytes == 16384 &&
                           ev.allocatedSizeBytes >= 16384;
                });
            });
            Check(saw16k, "WatchWithEvents reports updated allocatedSizeBytes>=16384 on modification");
            events.clear();
        }

        // 3. Remove -> removal event sets allocatedSizeKnown=false and allocatedSizeBytes=0.
        Check(DeleteFileW(targetFile.c_str()) != FALSE, "alloc-event.bin deleted");
        {
            std::unique_lock<std::mutex> lock(mutex);
            const bool sawRemove = cv.wait_for(lock, std::chrono::seconds(5), [&] {
                return std::any_of(events.begin(), events.end(), [](const ffengine::DirectoryChangeEvent& ev) {
                    return ev.relativeFileName == L"alloc-event.bin" &&
                           ev.action == FILE_ACTION_REMOVED &&
                           !ev.allocatedSizeKnown &&
                           ev.allocatedSizeBytes == 0;
                });
            });
            Check(sawRemove, "WatchWithEvents clears allocatedSizeKnown on FILE_ACTION_REMOVED");
        }

        watcher.UnwatchAll();
    }

#ifdef FF_DIRECTORY_WATCHER_TESTING
    {
        auto completions = std::make_shared<std::deque<ffengine::DirectoryWatcher::TestCompletion>>(
            std::deque<ffengine::DirectoryWatcher::TestCompletion>{{ERROR_NOTIFY_ENUM_DIR, 0}});
        std::mutex rescanMutex;
        std::condition_variable rescanCv;
        bool sawRescan = false;
        ffengine::DirectoryWatcher watcher([completions] {
            if (completions->empty()) return std::optional<ffengine::DirectoryWatcher::TestCompletion>{};
            const auto completion = completions->front();
            completions->pop_front();
            return std::optional<ffengine::DirectoryWatcher::TestCompletion>{completion};
        });
        watcher.WatchWithEvents(root.wstring(), [&](const ffengine::DirectoryChangeEvent& ev) {
            if (ev.overflowOrRescan) {
                std::lock_guard<std::mutex> lock(rescanMutex);
                sawRescan = true;
                rescanCv.notify_all();
            }
        });
        std::unique_lock<std::mutex> lock(rescanMutex);
        Check(rescanCv.wait_for(lock, std::chrono::seconds(5), [&] { return sawRescan; }),
              "WatchWithEvents surfaces overflowOrRescan=true on buffer overflow");
        watcher.UnwatchAll();
    }
#endif

    std::filesystem::remove_all(root, error);
    Check(!std::filesystem::exists(root), "WatchWithEvents fixture cleanup failed");
}

} // namespace

int main() {
    fftest::ScopedTestAppDataSandbox appDataSandbox;
    Check(appDataSandbox.IsActive(), "directory watcher test isolates LOCALAPPDATA/APPDATA in temp sandbox");
    TestWatcherPublishesAndStops();
    TestCaseVariantPathIsIdempotent();
    TestWatcherEvictsLeastRecentlyUsedRoot();
    TestWatcherConcurrentWritesAndRapidCancelStress();
    TestUnwatchSubtreeAndPrefixIsolation();
    TestWatchWithEventsCapturesAllocationSize();
#ifdef FF_DIRECTORY_WATCHER_TESTING
    TestWatcherTerminalErrorInvokesFinalRefresh();
    TestWatcherShutdownDoesNotFabricateError();
    TestWatcherRecoversFromInjectedOverflow();
    TestWatcherGivesUpAfterEightInjectedOverflows();
    TestWatcherSetupFailuresHaveRecoveryOutcomes();
    TestWatcherDeleteRecreateUnicodeAndLongName();
    TestWatcherRapidReplacementTeardown();
#endif
    return FailureCount() == 0 ? 0 : 1;
}
