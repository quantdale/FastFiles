#include "DegradedModeEnumerator.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <windows.h>

namespace ffengine {

namespace {

constexpr size_t kEnumBufferSize = 64 * 1024;

struct alignas(FILE_FULL_DIR_INFO) AlignedDirBuffer {
    uint8_t bytes[kEnumBufferSize];
};

AlignedDirBuffer& GetThreadEnumBuffer() {
    thread_local std::unique_ptr<AlignedDirBuffer> buffer;
    if (!buffer) {
        buffer.reset(new AlignedDirBuffer);
    }
    return *buffer;
}

bool IsFallbackEnumerationError(DWORD error) noexcept {
    return error == ERROR_INVALID_PARAMETER ||
           error == ERROR_NOT_SUPPORTED ||
           error == ERROR_INVALID_FUNCTION;
}

std::wstring ExtendedApiPath(const std::wstring& path) {
    const auto normalizeSlashes = [](std::wstring& s, size_t startOffset) {
        for (size_t i = startOffset; i < s.size(); ++i) {
            if (s[i] == L'/') {
                s[i] = L'\\';
            }
        }
    };

    if (path.size() >= 4 &&
        (path[0] == L'\\' || path[0] == L'/') &&
        (path[1] == L'\\' || path[1] == L'/') &&
        (path[2] == L'?' || path[2] == L'.') &&
        (path[3] == L'\\' || path[3] == L'/')) {
        std::wstring normalized = path;
        normalizeSlashes(normalized, 0);
        return normalized;
    }
    if (path.size() >= 2 &&
        (path[0] == L'\\' || path[0] == L'/') &&
        (path[1] == L'\\' || path[1] == L'/')) {
        std::wstring normalized;
        normalized.reserve(8 + path.size() - 2);
        normalized.append(L"\\\\?\\UNC\\", 8);
        normalized.append(path, 2, std::wstring::npos);
        normalizeSlashes(normalized, 8);
        return normalized;
    }
    if (path.size() >= 2 && path[1] == L':') {
        std::wstring normalized;
        normalized.reserve(4 + path.size() + (path.size() == 2 ? 1 : 0));
        normalized.append(L"\\\\?\\", 4);
        normalized.append(path);
        if (path.size() == 2) {
            normalized.push_back(L'\\');
        }
        normalizeSlashes(normalized, 4);
        return normalized;
    }
    std::wstring normalized = path;
    normalizeSlashes(normalized, 0);
    return normalized;
}

std::wstring BuildFallbackSearchPrefix(const std::wstring& dirApiPath) {
    std::wstring entryPrefix;
    const bool needsSlash = !dirApiPath.empty() && dirApiPath.back() != L'\\' && dirApiPath.back() != L'/';
    entryPrefix.reserve(dirApiPath.size() + (needsSlash ? 1 : 0));
    entryPrefix.append(dirApiPath);
    if (needsSlash) {
        entryPrefix.push_back(L'\\');
    }
    return entryPrefix;
}

EnumerationStatus ClassifyOpenError(DWORD error) {
    switch (error) {
        case ERROR_ACCESS_DENIED:
        case ERROR_PRIVILEGE_NOT_HELD:
            return EnumerationStatus::AccessDenied;
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_NAME:
        case ERROR_BAD_NETPATH:
        case ERROR_BAD_NET_NAME:
        case ERROR_DEVICE_NOT_CONNECTED:
            return EnumerationStatus::NotFound;
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
        case ERROR_CANT_ACCESS_FILE:
        default:
            return EnumerationStatus::IoError;
    }
}

EnumerationResult EnumerateWithFindFirst(const std::wstring& entryPrefix) {
    EnumerationResult result;
    std::wstring searchPath;
    searchPath.reserve(entryPrefix.size() + 1);
    searchPath.append(entryPrefix);
    searchPath.push_back(L'*');

    WIN32_FIND_DATAW findData{};
    HANDLE handle = FindFirstFileExW(
        searchPath.c_str(), FindExInfoBasic, &findData, FindExSearchNameMatch, nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (handle == INVALID_HANDLE_VALUE) {
        result.status = ClassifyOpenError(GetLastError());
        return result;
    }

    result.entries.reserve(64);
    do {
        const WCHAR* fileName = findData.cFileName;
        if (fileName[0] == L'.' &&
            (fileName[1] == L'\0' || (fileName[1] == L'.' && fileName[2] == L'\0'))) {
            continue;
        }

        DirectoryEntry& entry = result.entries.emplace_back();
        entry.name.assign(fileName);
        entry.isDirectory = (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        entry.accessible = true;
        entry.sizeBytes = entry.isDirectory
            ? 0
            : ((static_cast<uint64_t>(findData.nFileSizeHigh) << 32) | findData.nFileSizeLow);
        entry.allocatedSizeBytes = 0;
        entry.allocatedSizeKnown = false;
        ULARGE_INTEGER created{}, modified{};
        created.LowPart = findData.ftCreationTime.dwLowDateTime;
        created.HighPart = findData.ftCreationTime.dwHighDateTime;
        modified.LowPart = findData.ftLastWriteTime.dwLowDateTime;
        modified.HighPart = findData.ftLastWriteTime.dwHighDateTime;
        entry.creationTime = created.QuadPart;
        entry.lastModifiedTime = modified.QuadPart;
        entry.attributes = findData.dwFileAttributes;
    } while (FindNextFileW(handle, &findData));

    const DWORD finalError = GetLastError();
    FindClose(handle);
    result.status = finalError == ERROR_NO_MORE_FILES ? EnumerationStatus::Success : ClassifyOpenError(finalError);
    return result;
}

} // namespace

EnumerationResult EnumerateDirectoryDegraded(const std::wstring& directoryPath) {
    EnumerationResult result;

    const std::wstring dirApiPath = ExtendedApiPath(directoryPath);

    const HANDLE dirHandle = CreateFileW(
        dirApiPath.c_str(), FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_NO_RECALL, nullptr);
    if (dirHandle == INVALID_HANDLE_VALUE) {
        const DWORD openError = GetLastError();
        if (IsFallbackEnumerationError(openError)) {
            return EnumerateWithFindFirst(BuildFallbackSearchPrefix(dirApiPath));
        }
        result.status = ClassifyOpenError(openError);
        return result;
    }

    AlignedDirBuffer& buffer = GetThreadEnumBuffer();
    constexpr size_t kMinRecordBytes = offsetof(FILE_FULL_DIR_INFO, FileName);
    constexpr size_t kRecordAlign = alignof(FILE_FULL_DIR_INFO);
    bool reservedInitial = false;

    for (;;) {
        if (!GetFileInformationByHandleEx(dirHandle, FileFullDirectoryInfo, buffer.bytes,
                                          static_cast<DWORD>(kEnumBufferSize))) {
            const DWORD enumError = GetLastError();
            if (enumError == ERROR_NO_MORE_FILES) {
                result.status = EnumerationStatus::Success;
                break;
            }
            if (IsFallbackEnumerationError(enumError)) {
                CloseHandle(dirHandle);
                return EnumerateWithFindFirst(BuildFallbackSearchPrefix(dirApiPath));
            }
            result.entries.clear();
            result.status = ClassifyOpenError(enumError);
            break;
        }

        if (!reservedInitial) {
            result.entries.reserve(64);
            reservedInitial = true;
        }

        size_t offset = 0;
        for (;;) {
            if (offset > kEnumBufferSize || kEnumBufferSize - offset < kMinRecordBytes) {
                result.entries.clear();
                result.status = EnumerationStatus::IoError;
                CloseHandle(dirHandle);
                return result;
            }
            const auto* info = reinterpret_cast<const FILE_FULL_DIR_INFO*>(buffer.bytes + offset);
            const size_t remainingBytes = kEnumBufferSize - offset;
            size_t recordLimit = remainingBytes;
            if (info->NextEntryOffset != 0) {
                if (info->NextEntryOffset < kMinRecordBytes ||
                    (info->NextEntryOffset % kRecordAlign) != 0 ||
                    info->NextEntryOffset > remainingBytes) {
                    result.entries.clear();
                    result.status = EnumerationStatus::IoError;
                    CloseHandle(dirHandle);
                    return result;
                }
                recordLimit = info->NextEntryOffset;
            }

            if (info->FileNameLength == 0 ||
                (info->FileNameLength % sizeof(WCHAR)) != 0 ||
                info->FileNameLength > recordLimit - kMinRecordBytes) {
                result.entries.clear();
                result.status = EnumerationStatus::IoError;
                CloseHandle(dirHandle);
                return result;
            }

            const size_t nameChars = info->FileNameLength / sizeof(WCHAR);
            const WCHAR* namePtr = info->FileName;
            const bool isDotOrDotDot =
                (nameChars == 1 && namePtr[0] == L'.') ||
                (nameChars == 2 && namePtr[0] == L'.' && namePtr[1] == L'.');
            if (!isDotOrDotDot) {
                DirectoryEntry& entry = result.entries.emplace_back();
                entry.name.assign(namePtr, nameChars);
                entry.isDirectory = (info->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                entry.accessible = true;
                if (entry.isDirectory) {
                    entry.sizeBytes = 0;
                    entry.allocatedSizeBytes = 0;
                    entry.allocatedSizeKnown = false;
                } else {
                    entry.sizeBytes = info->EndOfFile.QuadPart >= 0
                        ? static_cast<uint64_t>(info->EndOfFile.QuadPart)
                        : 0;
                    entry.allocatedSizeKnown = info->AllocationSize.QuadPart >= 0;
                    entry.allocatedSizeBytes = entry.allocatedSizeKnown
                        ? static_cast<uint64_t>(info->AllocationSize.QuadPart)
                        : 0;
                }
                entry.creationTime = static_cast<uint64_t>(info->CreationTime.QuadPart);
                entry.lastModifiedTime = static_cast<uint64_t>(info->LastWriteTime.QuadPart);
                entry.attributes = info->FileAttributes;
            }

            if (info->NextEntryOffset == 0) {
                break;
            }
            offset += info->NextEntryOffset;
        }
    }

    CloseHandle(dirHandle);
    return result;
}

} // namespace ffengine
