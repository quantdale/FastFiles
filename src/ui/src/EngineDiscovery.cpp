#include "EngineDiscovery.h"

#include <cwchar>
#include <iterator>
#include <utility>
#include <vector>
#include <windows.h>

#include "ffsetup/AuthenticodeVerification.h"
#include "ffsetup/Identifiers.h"

namespace ffui {

namespace {

std::wstring UiDirectory(const std::wstring& uiExecutablePath) {
    const size_t lastSlash = uiExecutablePath.find_last_of(L"\\/");
    if (lastSlash == std::wstring::npos) {
        return {};
    }
    return uiExecutablePath.substr(0, lastSlash);
}

bool ContainsCandidate(const std::vector<std::wstring>& candidates, const std::wstring& candidate) {
    for (const auto& existing : candidates) {
        if (_wcsicmp(existing.c_str(), candidate.c_str()) == 0) {
            return true;
        }
    }
    return false;
}

void AppendCandidate(std::vector<std::wstring>& candidates, std::wstring candidate) {
    if (!candidate.empty() && !ContainsCandidate(candidates, candidate)) {
        candidates.push_back(std::move(candidate));
    }
}

std::wstring ReadEnvironmentVariable(const wchar_t* name) {
    wchar_t stackBuf[MAX_PATH];
    DWORD length = GetEnvironmentVariableW(name, stackBuf, static_cast<DWORD>(std::size(stackBuf)));
    if (length == 0) {
        return {};
    }
    if (length < static_cast<DWORD>(std::size(stackBuf))) {
        return std::wstring(stackBuf, length);
    }
    std::vector<wchar_t> heapBuf(static_cast<size_t>(length));
    length = GetEnvironmentVariableW(name, heapBuf.data(), static_cast<DWORD>(heapBuf.size()));
    if (length == 0 || length >= static_cast<DWORD>(heapBuf.size())) {
        return {};
    }
    return std::wstring(heapBuf.data(), length);
}

std::wstring NormalizePathForComparison(const std::wstring& path) {
    std::wstring normalized = path;
    if (normalized.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        normalized = L"\\\\" + normalized.substr(8);
    } else if (normalized.rfind(L"\\\\?\\", 0) == 0) {
        normalized.erase(0, 4);
    }
    while (normalized.size() > 3 && (normalized.back() == L'\\' || normalized.back() == L'/')) {
        normalized.pop_back();
    }
    return normalized;
}

std::optional<std::wstring> FullPath(const std::wstring& path) {
    std::vector<wchar_t> buffer(32768);
    DWORD length = GetFullPathNameW(path.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
    if (length == 0) {
        return std::nullopt;
    }
    if (length >= buffer.size()) {
        buffer.resize(static_cast<size_t>(length) + 1);
        length = GetFullPathNameW(path.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
        if (length == 0 || length >= buffer.size()) {
            return std::nullopt;
        }
    }
    return std::wstring(buffer.data(), length);
}

std::wstring LongPathOrOriginal(const std::wstring& path) {
    std::vector<wchar_t> buffer(32768);
    DWORD length = GetLongPathNameW(path.c_str(), buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0) {
        return path;
    }
    if (length >= buffer.size()) {
        buffer.resize(static_cast<size_t>(length) + 1);
        length = GetLongPathNameW(path.c_str(), buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0 || length >= buffer.size()) {
            return path;
        }
    }
    return std::wstring(buffer.data(), length);
}

std::optional<std::wstring> CanonicalPathIfUnchanged(const std::wstring& path, HANDLE* outLockedHandle) {
    if (outLockedHandle != nullptr) {
        *outLockedHandle = INVALID_HANDLE_VALUE;
    }
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        return std::nullopt;
    }

    const DWORD access = outLockedHandle != nullptr
        ? (GENERIC_READ | FILE_READ_ATTRIBUTES)
        : FILE_READ_ATTRIBUTES;
    const DWORD shareMode = outLockedHandle != nullptr
        ? FILE_SHARE_READ
        : (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
    const DWORD flags = outLockedHandle != nullptr
        ? (FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT)
        : FILE_ATTRIBUTE_NORMAL;

    HANDLE file = CreateFileW(path.c_str(), access, shareMode, nullptr, OPEN_EXISTING, flags, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }

    BY_HANDLE_FILE_INFORMATION fileInfo{};
    if (!GetFileInformationByHandle(file, &fileInfo) ||
        (fileInfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        (fileInfo.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        CloseHandle(file);
        return std::nullopt;
    }

    std::vector<wchar_t> buffer(32768);
    DWORD length = GetFinalPathNameByHandleW(file, buffer.data(), static_cast<DWORD>(buffer.size()),
                                             FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (length >= buffer.size() && length != 0) {
        buffer.resize(static_cast<size_t>(length) + 1);
        length = GetFinalPathNameByHandleW(file, buffer.data(), static_cast<DWORD>(buffer.size()),
                                           FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    }
    if (length == 0 || length >= buffer.size()) {
        CloseHandle(file);
        return std::nullopt;
    }

    const auto fullPath = FullPath(path);
    if (!fullPath.has_value() || _wcsicmp(NormalizePathForComparison(LongPathOrOriginal(*fullPath)).c_str(),
                                          NormalizePathForComparison(std::wstring(buffer.data(), length)).c_str()) != 0) {
        CloseHandle(file);
        return std::nullopt;
    }
    if (outLockedHandle != nullptr) {
        *outLockedHandle = file;
    } else {
        CloseHandle(file);
    }
    return std::wstring(buffer.data(), length);
}

} // namespace

std::vector<std::wstring> EngineDiscoveryCandidates(const std::wstring& uiExecutablePath) {
    std::vector<std::wstring> candidates;

    const std::wstring uiDir = UiDirectory(uiExecutablePath);
    if (!uiDir.empty()) {
        // 1. Installed layout: all executables staged in one directory.
        AppendCandidate(candidates, uiDir + L"\\" + ffsetup::kEngineExeName);

        // 2. Development layout: the engine lives in the sibling "engine"
        //    directory of the UI's parent (single-config build/<config>/src/ui
        //    -> build/<config>/src/engine, or Visual Studio multi-config
        //    build/src/ui/<Config> -> build/src/engine/<Config>).
        //    GetFullPathNameW normalizes ".." lexically so the result stays
        //    inside the derived build tree.
        const std::wstring sibling = uiDir + L"\\..\\engine\\" + ffsetup::kEngineExeName;
        wchar_t normalized[MAX_PATH * 4];
        if (GetFullPathNameW(sibling.c_str(), static_cast<DWORD>(std::size(normalized)), normalized, nullptr) != 0) {
            AppendCandidate(candidates, normalized);
        }

        const size_t configSlash = uiDir.find_last_of(L"\\/");
        if (configSlash != std::wstring::npos && configSlash + 1 < uiDir.size()) {
            const std::wstring configName = uiDir.substr(configSlash + 1);
            if (configName != L"." && configName != L"..") {
                const std::wstring multiConfigSibling =
                    uiDir + L"\\..\\..\\engine\\" + configName + L"\\" + ffsetup::kEngineExeName;
                if (GetFullPathNameW(multiConfigSibling.c_str(), static_cast<DWORD>(std::size(normalized)),
                                     normalized, nullptr) != 0) {
                    AppendCandidate(candidates, normalized);
                }
            }
        }
    }

    // 3. Installer layout: %ProgramFiles%\FastFiles.
    std::wstring programFiles = ReadEnvironmentVariable(L"ProgramFiles");
    while (programFiles.size() > 3 && (programFiles.back() == L'\\' || programFiles.back() == L'/')) {
        programFiles.pop_back();
    }
    if (!programFiles.empty()) {
        AppendCandidate(candidates, programFiles + L"\\FastFiles\\" + ffsetup::kEngineExeName);
    }

    // 4. Local user-staged layout: %LOCALAPPDATA%\Programs\FastFiles.
    std::wstring localAppData = ReadEnvironmentVariable(L"LOCALAPPDATA");
    while (localAppData.size() > 3 && (localAppData.back() == L'\\' || localAppData.back() == L'/')) {
        localAppData.pop_back();
    }
    if (!localAppData.empty()) {
        AppendCandidate(candidates, localAppData + L"\\Programs\\FastFiles\\" + ffsetup::kEngineExeName);
    }

    return candidates;
}

bool IsValidEngineExecutable(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

EngineExecutableValidation ValidateEngineExecutable(const std::wstring& path) {
    EngineExecutableValidation result;
    if (!IsValidEngineExecutable(path)) {
        return result;
    }

    const auto canonicalPath = CanonicalPathIfUnchanged(path, nullptr);
    if (!canonicalPath.has_value()) {
        result.status = EngineExecutableValidationStatus::CanonicalPathRejected;
        return result;
    }
    result.canonicalPath = *canonicalPath;

    result.signerThumbprint = ffsetup::VerifyAuthenticodeAndGetThumbprintAtPath(path);
    if (ffsetup::VerifyPinnedSignature(path, ffsetup::kExpectedEngineSignatureThumbprint)) {
        result.status = EngineExecutableValidationStatus::Accepted;
    } else if (!result.signerThumbprint.has_value()) {
        result.status = EngineExecutableValidationStatus::Unsigned;
    } else if (ffsetup::IsPlaceholderThumbprint(ffsetup::kExpectedEngineSignatureThumbprint)) {
        result.status = EngineExecutableValidationStatus::PinsUnconfigured;
    } else {
        result.status = EngineExecutableValidationStatus::SignatureMismatch;
    }
    return result;
}

EngineExecutableValidation ValidateAndLockEngineExecutable(const std::wstring& path, void** outLockedHandle) {
    if (outLockedHandle != nullptr) {
        *outLockedHandle = INVALID_HANDLE_VALUE;
    }
    EngineExecutableValidation result;
    if (!IsValidEngineExecutable(path)) {
        return result;
    }

    HANDLE lockedHandle = INVALID_HANDLE_VALUE;
    const auto canonicalPath = CanonicalPathIfUnchanged(path, &lockedHandle);
    if (!canonicalPath.has_value()) {
        result.status = EngineExecutableValidationStatus::CanonicalPathRejected;
        return result;
    }
    result.canonicalPath = *canonicalPath;
    result.signerThumbprint = ffsetup::VerifyAuthenticodeAndGetThumbprint(lockedHandle, *canonicalPath);
    if (ffsetup::VerifyPinnedSignature(lockedHandle, *canonicalPath, ffsetup::kExpectedEngineSignatureThumbprint)) {
        result.status = EngineExecutableValidationStatus::Accepted;
    } else if (!result.signerThumbprint.has_value()) {
        result.status = EngineExecutableValidationStatus::Unsigned;
    } else if (ffsetup::IsPlaceholderThumbprint(ffsetup::kExpectedEngineSignatureThumbprint)) {
        result.status = EngineExecutableValidationStatus::PinsUnconfigured;
    } else {
        result.status = EngineExecutableValidationStatus::SignatureMismatch;
    }
    if (outLockedHandle != nullptr) {
        *outLockedHandle = lockedHandle;
    } else if (lockedHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(lockedHandle);
    }
    return result;
}

const wchar_t* EngineExecutableValidationStatusName(EngineExecutableValidationStatus status) noexcept {
    switch (status) {
        case EngineExecutableValidationStatus::Accepted: return L"accepted";
        case EngineExecutableValidationStatus::NotRegularFile: return L"not-regular-file";
        case EngineExecutableValidationStatus::CanonicalPathRejected: return L"canonical-path-rejected";
        case EngineExecutableValidationStatus::Unsigned: return L"unsigned";
        case EngineExecutableValidationStatus::SignatureMismatch: return L"signature-mismatch";
        case EngineExecutableValidationStatus::PinsUnconfigured: return L"pins-unconfigured";
    }
    return L"unknown";
}

} // namespace ffui
