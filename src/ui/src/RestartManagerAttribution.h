#pragma once

#include <cstddef>
#include <string>
#include <vector>
#include <windows.h>

namespace ffui {

inline constexpr size_t kMaxRestartManagerPaths = 16;

struct LockHolderProcess {
    DWORD pid = 0;
    std::wstring appName;
};

struct LockAttributionResult {
    bool queried = false;
    bool truncatedPathList = false;
    std::vector<LockHolderProcess> processes;
};

bool IsLockSharingErrorCode(HRESULT hrOrWin32) noexcept;
LockAttributionResult QueryLockingProcesses(const std::vector<std::wstring>& lockedPaths);
std::wstring FormatLockAttributionMessage(const LockAttributionResult& result);

} // namespace ffui
