// Shared test-support helpers for the FastFiles test executables.
//
// Every test target is a single translation unit, so the failure counter
// lives in a function-local static inside an inline function: all Check()
// calls in one test executable share it, and main() reports it via
// fftest::FailureCount(). The Check() call signature -- Check(bool,
// const char*) -- is deliberately identical to the copy-pasted helpers it
// replaces, so existing call sites are untouched.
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
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace fftest {

inline int& FailureCounter() {
    static int failures = 0;
    return failures;
}

inline void Check(bool condition, const char* description) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", description);
        ++FailureCounter();
    } else {
        std::printf("ok: %s\n", description);
    }
}

inline int FailureCount() { return FailureCounter(); }

// Removes any stale SQLite database plus its -wal/-shm sidecars at the
// given temp path so each test opens a genuinely fresh database.
inline std::string FreshDbPath(const char* name) {
    auto path = std::filesystem::temp_directory_path() / name;
    std::filesystem::remove(path);
    std::filesystem::remove(path.string() + "-wal");
    std::filesystem::remove(path.string() + "-shm");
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
