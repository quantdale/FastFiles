#include "RestartManagerAttribution.h"

#include <RestartManager.h>
#include <sherrors.h>

#include <algorithm>
#include <cwchar>
#include <iterator>
#include <set>
#include <unordered_set>

#include "ffprotocol/WindowsPath.h"

namespace ffui {

bool IsLockSharingErrorCode(HRESULT hrOrWin32) noexcept {
    return hrOrWin32 == static_cast<HRESULT>(ERROR_SHARING_VIOLATION) ||
           hrOrWin32 == static_cast<HRESULT>(ERROR_LOCK_VIOLATION) ||
           hrOrWin32 == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION) ||
           hrOrWin32 == HRESULT_FROM_WIN32(ERROR_LOCK_VIOLATION) ||
           hrOrWin32 == STG_E_SHAREVIOLATION ||
           hrOrWin32 == STG_E_LOCKVIOLATION ||
           hrOrWin32 == COPYENGINE_E_SHARING_VIOLATION_SRC ||
           hrOrWin32 == COPYENGINE_E_SHARING_VIOLATION_DEST;
}

LockAttributionResult QueryLockingProcesses(const std::vector<std::wstring>& lockedPaths) {
    LockAttributionResult result;
    std::set<std::wstring, ffprotocol::CaseInsensitivePathLess> seenPaths;
    std::vector<std::wstring> uniquePaths;
    uniquePaths.reserve((std::min)(lockedPaths.size(), kMaxRestartManagerPaths));

    for (const auto& rawPath : lockedPaths) {
        if (rawPath.empty()) {
            continue;
        }
        std::wstring normalized = ffprotocol::NormalizeWindowsPathForPrefixMatch(rawPath);
        if (normalized.empty() || !seenPaths.insert(normalized).second) {
            continue;
        }
        if (uniquePaths.size() >= kMaxRestartManagerPaths) {
            result.truncatedPathList = true;
            break;
        }
        uniquePaths.push_back(std::move(normalized));
    }

    if (uniquePaths.empty()) {
        return result;
    }

    DWORD sessionHandle = 0;
    WCHAR sessionKey[CCH_RM_SESSION_KEY + 1]{};
    const DWORD startResult = RmStartSession(&sessionHandle, 0, sessionKey);
    result.queried = true;
    if (startResult != ERROR_SUCCESS) {
        return result;
    }

    struct SessionGuard {
        DWORD handle = 0;
        ~SessionGuard() { RmEndSession(handle); }
    } sessionGuard{sessionHandle};

    std::vector<LPCWSTR> resourcePtrs;
    resourcePtrs.reserve(uniquePaths.size());
    for (const auto& path : uniquePaths) {
        resourcePtrs.push_back(path.c_str());
    }

    const DWORD regResult = RmRegisterResources(
        sessionHandle,
        static_cast<UINT>(resourcePtrs.size()),
        resourcePtrs.data(),
        0, nullptr,
        0, nullptr);
    if (regResult != ERROR_SUCCESS) {
        return result;
    }

    UINT procInfoNeeded = 0;
    UINT procInfoCount = 0;
    DWORD rebootReasons = RmRebootReasonNone;
    std::vector<RM_PROCESS_INFO> procInfos;
    DWORD listResult = ERROR_SUCCESS;
    constexpr int kMaxMoreDataAttempts = 4;
    for (int attempt = 0; attempt < kMaxMoreDataAttempts; ++attempt) {
        procInfoCount = static_cast<UINT>(procInfos.size());
        listResult = RmGetList(
            sessionHandle,
            &procInfoNeeded,
            &procInfoCount,
            procInfos.empty() ? nullptr : procInfos.data(),
            &rebootReasons);
        if (listResult == ERROR_MORE_DATA) {
            if (procInfoNeeded == 0) {
                break;
            }
            const UINT cappedNeeded = (std::min)(procInfoNeeded, UINT{4096});
            procInfos.resize(cappedNeeded);
            continue;
        }
        break;
    }

    if (listResult != ERROR_SUCCESS || procInfoCount == 0) {
        return result;
    }

    const UINT validCount = (std::min)(procInfoCount, static_cast<UINT>(procInfos.size()));
    std::unordered_set<DWORD> seenPids;
    for (UINT i = 0; i < validCount; ++i) {
        const DWORD pid = procInfos[i].Process.dwProcessId;
        if (pid == 0 || !seenPids.insert(pid).second) {
            continue;
        }
        const size_t len = wcsnlen(procInfos[i].strAppName, std::size(procInfos[i].strAppName));
        std::wstring appName(procInfos[i].strAppName, len);
        if (appName.empty()) {
            appName = L"Unknown process";
        }
        result.processes.push_back({pid, std::move(appName)});
    }
    return result;
}

std::wstring FormatLockAttributionMessage(const LockAttributionResult& result) {
    if (result.processes.empty()) {
        return {};
    }
    std::wstring message = L"Locked by: ";
    for (size_t i = 0; i < result.processes.size(); ++i) {
        if (i > 0) {
            message += L", ";
        }
        message += result.processes[i].appName + L" (PID " +
                   std::to_wstring(result.processes[i].pid) + L")";
    }
    if (result.truncatedPathList) {
        message += L" (checked first " + std::to_wstring(kMaxRestartManagerPaths) + L" paths)";
    }
    return message;
}

} // namespace ffui
