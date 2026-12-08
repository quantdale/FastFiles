#include "DiagnosticsHardening.h"

#include <windows.h>
#include <shlobj.h>
#include <werapi.h>

#include <iterator>
#include <string>

#include "ffsetup/HardenedDirectory.h"
#include "ffsetup/Identifiers.h"

#pragma comment(lib, "wer.lib")
#pragma comment(lib, "shell32.lib")

namespace ffindexsvc {

namespace {

std::wstring GetProgramDataFastFilesDir() {
    PWSTR programDataPath = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &programDataPath))) {
        return L"";
    }
    std::wstring result(programDataPath);
    CoTaskMemFree(programDataPath);
    result += L"\\FastFiles";
    return result;
}

std::string EncodeUtf8(const std::wstring& value) {
    if (value.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string utf8(static_cast<size_t>(needed), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                            utf8.data(), needed, nullptr, nullptr) != needed) {
        return {};
    }
    return utf8;
}

} // namespace

std::wstring EnsureAdminOnlyLogDirectory() {
    const std::wstring baseDir = GetProgramDataFastFilesDir();
    if (baseDir.empty() || !ffsetup::EnsureHardenedDirectory(baseDir, /*enforceAdminOwner=*/true)) {
        return L"";
    }
    const std::wstring logDir = baseDir + L"\\Logs";
    if (!ffsetup::EnsureHardenedDirectory(logDir, /*enforceAdminOwner=*/true)) {
        return L"";
    }
    return logDir;
}

void WriteServiceLifecycleLog(const wchar_t* message) {
    if (message == nullptr) {
        return;
    }
    const std::wstring logDir = EnsureAdminOnlyLogDirectory();
    if (logDir.empty()) {
        return;
    }
    HANDLE file = ffsetup::OpenConfinedLogFile(logDir, L"service.log", /*enforceAdminOwner=*/true);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    SYSTEMTIME now{};
    GetSystemTime(&now);
    wchar_t line[1024];
    const int length = swprintf_s(
        line, std::size(line), L"%04u-%02u-%02uT%02u:%02u:%02u.%03uZ %ls\r\n",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute,
        now.wSecond, now.wMilliseconds, message);
    if (length > 0) {
        const std::string utf8 = EncodeUtf8(std::wstring(line, static_cast<size_t>(length)));
        if (!utf8.empty()) {
            DWORD written = 0;
            WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
        }
    }
    CloseHandle(file);
}

void HardenCrashDumpHandling() {
    // Primary mitigation: exclude this binary from Windows Error Reporting
    // entirely, so no crash dump is ever written to the default
    // user-readable location (%LOCALAPPDATA%\CrashDumps).
    WerAddExcludedApplication(ffsetup::kIndexSvcExeName, FALSE);

    // Defense in depth: if WER exclusion is later reverted (e.g. by an
    // admin troubleshooting a crash), redirect any LocalDumps collection
    // for this binary to a verified admin-only directory. Fail closed if
    // the base or CrashDumps directory cannot be secured.
    const std::wstring baseDir = GetProgramDataFastFilesDir();
    if (baseDir.empty() || !ffsetup::EnsureHardenedDirectory(baseDir, /*enforceAdminOwner=*/true)) {
        return;
    }
    const std::wstring dumpDir = baseDir + L"\\CrashDumps";
    if (!ffsetup::EnsureHardenedDirectory(dumpDir, /*enforceAdminOwner=*/true)) {
        return;
    }

    const std::wstring keyPath =
        L"SOFTWARE\\Microsoft\\Windows\\Windows Error Reporting\\LocalDumps\\" +
        std::wstring(ffsetup::kIndexSvcExeName);

    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, keyPath.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr)
        == ERROR_SUCCESS) {
        RegSetValueExW(key, L"DumpFolder", 0, REG_SZ,
                        reinterpret_cast<const BYTE*>(dumpDir.c_str()),
                        static_cast<DWORD>((dumpDir.size() + 1) * sizeof(wchar_t)));
        DWORD dumpCount = 5;
        RegSetValueExW(key, L"DumpCount", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&dumpCount), sizeof(dumpCount));
        DWORD dumpType = 1; // mini-dump: enough to debug, minimizes sensitive memory captured
        RegSetValueExW(key, L"DumpType", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&dumpType), sizeof(dumpType));
        RegCloseKey(key);
    }
}

} // namespace ffindexsvc
