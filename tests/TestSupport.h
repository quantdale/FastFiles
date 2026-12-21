// Shared test-support helpers for the FastFiles test executables.
//
// Every test target is a single translation unit, so the atomic pass/failure
// counters live in function-local statics inside inline functions: all Check()
// calls in one test executable share them, and main() reports failures via
// fftest::FailureCount(). Check(bool, const char*, std::source_location = ...)
// remains source-compatible with existing 2-argument call sites while printing
// file:line locations on failure and suppressing noisy per-check "ok:" lines
// unless FASTFILES_TEST_VERBOSE=1 is set.
//
// This header is for tests only; product code must not include it.

#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <source_location>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace fftest {

namespace detail {

inline bool IsVerboseOutputEnabled() {
    static const bool enabled = []() {
        constexpr DWORD kBufLen = 8;
        wchar_t value[kBufLen]{};
        const DWORD length = GetEnvironmentVariableW(L"FASTFILES_TEST_VERBOSE", value, kBufLen);
        return length == 1 && value[0] == L'1';
    }();
    return enabled;
}

inline const char* ShortSourceFile(const char* filePath) noexcept {
    if (filePath == nullptr || filePath[0] == '\0') {
        return "<unknown>";
    }
    const std::string_view view(filePath);
    if (view.starts_with("tests\\") || view.starts_with("tests/")) {
        return filePath;
    }
    if (const size_t pos = view.rfind("\\tests\\"); pos != std::string_view::npos) {
        return filePath + pos + 1;
    }
    if (const size_t pos = view.rfind("/tests/"); pos != std::string_view::npos) {
        return filePath + pos + 1;
    }
    const size_t sep = view.find_last_of("\\/");
    if (sep != std::string_view::npos && sep + 1 < view.size()) {
        return filePath + sep + 1;
    }
    return filePath;
}

struct ProcessTempDirHolder {
    std::filesystem::path path;

    ProcessTempDirHolder() {
        const DWORD pid = GetCurrentProcessId();
        const auto tick = static_cast<unsigned long long>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        std::error_code ec;
        std::filesystem::path base = std::filesystem::temp_directory_path(ec);
        if (ec || base.empty()) {
            ec.clear();
            base = std::filesystem::current_path(ec);
        }
        path = base / (L"fastfiles-test-" + std::to_wstring(pid) + L"-" + std::to_wstring(tick));
        std::filesystem::create_directories(path, ec);
    }

    ~ProcessTempDirHolder() noexcept {
        try {
            if (!path.empty()) {
                std::error_code ec;
                std::filesystem::remove_all(path, ec);
            }
        } catch (...) {
        }
    }

    ProcessTempDirHolder(const ProcessTempDirHolder&) = delete;
    ProcessTempDirHolder& operator=(const ProcessTempDirHolder&) = delete;
    ProcessTempDirHolder(ProcessTempDirHolder&&) = delete;
    ProcessTempDirHolder& operator=(ProcessTempDirHolder&&) = delete;
};

}  // namespace detail

inline std::atomic<int>& FailureCounter() {
    static std::atomic<int> failures{0};
    return failures;
}

inline std::atomic<int>& PassCounter() {
    static std::atomic<int> passes{0};
    return passes;
}

namespace detail {

inline void RegisterExitSummary() {
    static const bool registered = []() {
        const int rc = std::atexit([]() {
            const int passed = PassCounter().load(std::memory_order_relaxed);
            const int failed = FailureCounter().load(std::memory_order_relaxed);
            if (passed == 0 && failed == 0) {
                return;
            }
            if (failed > 0) {
                std::fflush(stdout);
                std::fprintf(stderr, "SUMMARY: %d passed, %d failed\n", passed, failed);
                std::fflush(stderr);
            } else {
                std::printf("PASS: %d checks\n", passed);
                std::fflush(stdout);
            }
        });
        return rc == 0;
    }();
    (void)registered;
}

}  // namespace detail

inline void Check(bool condition, const char* description,
                  std::source_location location = std::source_location::current()) {
    detail::RegisterExitSummary();
    if (!condition) {
        std::fflush(stdout);
        std::fprintf(stderr, "FAIL: [%s:%u] %s\n",
                     detail::ShortSourceFile(location.file_name()),
                     static_cast<unsigned int>(location.line()),
                     description != nullptr ? description : "<null>");
        std::fflush(stderr);
        FailureCounter().fetch_add(1, std::memory_order_relaxed);
    } else {
        PassCounter().fetch_add(1, std::memory_order_relaxed);
        if (detail::IsVerboseOutputEnabled()) {
            std::printf("ok: %s\n", description != nullptr ? description : "<null>");
        }
    }
}

inline int FailureCount() { return FailureCounter().load(std::memory_order_relaxed); }

inline int PassCount() { return PassCounter().load(std::memory_order_relaxed); }

// Returns a per-process unique temporary directory under TEMP, created once on
// first use and removed best-effort at process exit.
inline const std::filesystem::path& ProcessTempDir() {
    static const detail::ProcessTempDirHolder holder;
    return holder.path;
}

// Creates and returns a unique subdirectory inside ProcessTempDir() so tests
// running concurrently across processes or multiple phases in one process never
// collide on hardcoded %TEMP% paths.
inline std::filesystem::path UniqueTempDir(const wchar_t* label) {
    static std::atomic<unsigned long long> counter{0};
    const auto seq = counter.fetch_add(1, std::memory_order_relaxed);
    const std::wstring prefix = (label != nullptr && label[0] != L'\0')
        ? (std::wstring(label) + L"-")
        : std::wstring(L"sub-");
    const auto dir = ProcessTempDir() / (prefix + std::to_wstring(seq));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

// Removes any stale SQLite database plus its -wal/-shm sidecars inside the
// per-process unique temp directory so each test opens a genuinely fresh
// database without colliding with concurrent test processes or worktrees.
inline std::string FreshDbPath(const char* name) {
    const char* effectiveName = (name != nullptr && name[0] != '\0') ? name : "db.sqlite";
    const auto path = ProcessTempDir() / effectiveName;
    std::error_code ec;
    std::filesystem::remove(path, ec);
    auto walPath = path;
    walPath += L"-wal";
    std::filesystem::remove(walPath, ec);
    auto shmPath = path;
    shmPath += L"-shm";
    std::filesystem::remove(shmPath, ec);
    return path.string();
}

// Redirects LOCALAPPDATA and APPDATA for the current process (and any child
// processes inheriting its environment) to an isolated per-instance directory
// under TEMP, restoring prior values and cleaning up on destruction.
class ScopedTestAppDataSandbox {
public:
    ScopedTestAppDataSandbox() {
        static std::atomic<unsigned long long> counter{0};
        const auto seq = counter.fetch_add(1, std::memory_order_relaxed);
        const DWORD pid = GetCurrentProcessId();

        wchar_t tempDir[MAX_PATH]{};
        const DWORD tempLen = GetTempPathW(MAX_PATH, tempDir);
        if (tempLen == 0 || tempLen >= MAX_PATH) {
            return;
        }

        root_ = std::filesystem::path(tempDir) /
                (L"FastFiles-test-appdata-" + std::to_wstring(pid) + L"-" + std::to_wstring(seq));
        local_ = root_ / L"Local";
        roaming_ = root_ / L"Roaming";

        std::error_code ec;
        std::filesystem::create_directories(local_, ec);
        if (ec) {
            root_.clear();
            local_.clear();
            roaming_.clear();
            return;
        }
        std::filesystem::create_directories(roaming_, ec);
        if (ec) {
            std::filesystem::remove_all(root_, ec);
            root_.clear();
            local_.clear();
            roaming_.clear();
            return;
        }

        CaptureEnv(L"LOCALAPPDATA", hadPriorLocal_, priorLocal_);
        CaptureEnv(L"APPDATA", hadPriorRoaming_, priorRoaming_);
        SetEnvironmentVariableW(L"LOCALAPPDATA", local_.c_str());
        SetEnvironmentVariableW(L"APPDATA", roaming_.c_str());
        active_ = true;
    }

    ~ScopedTestAppDataSandbox() {
        if (active_) {
            SetEnvironmentVariableW(L"LOCALAPPDATA", hadPriorLocal_ ? priorLocal_.c_str() : nullptr);
            SetEnvironmentVariableW(L"APPDATA", hadPriorRoaming_ ? priorRoaming_.c_str() : nullptr);
        }
        if (!root_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(root_, ec);
        }
    }

    ScopedTestAppDataSandbox(const ScopedTestAppDataSandbox&) = delete;
    ScopedTestAppDataSandbox& operator=(const ScopedTestAppDataSandbox&) = delete;
    ScopedTestAppDataSandbox(ScopedTestAppDataSandbox&&) = delete;
    ScopedTestAppDataSandbox& operator=(ScopedTestAppDataSandbox&&) = delete;

    bool IsActive() const noexcept { return active_; }
    const std::filesystem::path& LocalAppData() const noexcept { return local_; }
    const std::filesystem::path& AppData() const noexcept { return roaming_; }

private:
    static void CaptureEnv(const wchar_t* name, bool& hadValue, std::wstring& outValue) {
        hadValue = false;
        outValue.clear();
        const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
        if (needed == 0) {
            return;
        }
        std::vector<wchar_t> buffer(needed);
        const DWORD written = GetEnvironmentVariableW(name, buffer.data(), needed);
        if (written > 0 && written < needed) {
            hadValue = true;
            outValue.assign(buffer.data(), written);
        }
    }

    std::filesystem::path root_;
    std::filesystem::path local_;
    std::filesystem::path roaming_;
    bool hadPriorLocal_{false};
    bool hadPriorRoaming_{false};
    std::wstring priorLocal_;
    std::wstring priorRoaming_;
    bool active_{false};
};

}  // namespace fftest
