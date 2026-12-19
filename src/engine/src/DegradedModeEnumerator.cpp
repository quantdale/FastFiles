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

bool IsFallbackEnumerationError(DWORD error) noexcept {
    return error == ERROR_INVALID_PARAMETER ||
           error == ERROR_NOT_SUPPORTED ||
           error == ERROR_INVALID_FUNCTION;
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

bool IsInaccessibleOpenError(DWORD error) noexcept {
    switch (error) {
        case ERROR_ACCESS_DENIED:
        case ERROR_PRIVILEGE_NOT_HELD:
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
        case ERROR_CANT_ACCESS_FILE:
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
            return true;
        default:
            return false;
    }
}

bool IsEntryAccessible(const std::wstring& entryPath, DWORD attributes) noexcept {
    const bool isDirectory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const bool isReparsePoint = (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    if (!isDirectory && !isReparsePoint) {
        return true;
    }
    const DWORD desiredAccess = isDirectory ? FILE_LIST_DIRECTORY : FILE_READ_ATTRIBUTES;
    const HANDLE handle = CreateFileW(
        entryPath.c_str(), desiredAccess, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_NO_RECALL, nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
        CloseHandle(handle);
        return true;
    }
    return !IsInaccessibleOpenError(GetLastError());
}

EnumerationResult EnumerateWithFindFirst(const std::wstring& entryPrefix) {
    EnumerationResult result;
    std::wstring searchPath = entryPrefix;
    searchPath += L'*';

    WIN32_FIND_DATAW findData{};
    HANDLE handle = FindFirstFileExW(
        searchPath.c_str(), FindExInfoBasic, &findData, FindExSearchNameMatch, nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (handle == INVALID_HANDLE_VALUE) {
        result.status = ClassifyOpenError(GetLastError());
        return result;
    }

    std::wstring entryPath = entryPrefix;
    const size_t prefixLength = entryPrefix.size();
    do {
        const std::wstring name(findData.cFileName);
        if (name == L"." || name == L"..") {
            continue;
        }
        entryPath.resize(prefixLength);
        entryPath.append(name);

        DirectoryEntry entry;
        entry.name = name;
        entry.isDirectory = (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        entry.accessible = IsEntryAccessible(entryPath, findData.dwFileAttributes);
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
        result.entries.push_back(std::move(entry));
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
    std::wstring entryPrefix = dirApiPath;
    if (!entryPrefix.empty() && entryPrefix.back() != L'\\' && entryPrefix.back() != L'/') {
        entryPrefix += L'\\';
    }

    const HANDLE dirHandle = CreateFileW(
        dirApiPath.c_str(), FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_NO_RECALL, nullptr);
    if (dirHandle == INVALID_HANDLE_VALUE) {
        const DWORD openError = GetLastError();
        if (IsFallbackEnumerationError(openError)) {
            return EnumerateWithFindFirst(entryPrefix);
        }
        result.status = ClassifyOpenError(openError);
        return result;
    }

    auto buffer = std::make_unique<AlignedDirBuffer>();
    std::wstring entryPath = entryPrefix;
    const size_t prefixLength = entryPrefix.size();
    constexpr size_t kMinRecordBytes = offsetof(FILE_FULL_DIR_INFO, FileName);
    constexpr size_t kRecordAlign = alignof(FILE_FULL_DIR_INFO);

    for (;;) {
        if (!GetFileInformationByHandleEx(dirHandle, FileFullDirectoryInfo, buffer->bytes,
                                          static_cast<DWORD>(kEnumBufferSize))) {
            const DWORD enumError = GetLastError();
            if (enumError == ERROR_NO_MORE_FILES) {
                result.status = EnumerationStatus::Success;
                break;
            }
            if (IsFallbackEnumerationError(enumError)) {
                CloseHandle(dirHandle);
                return EnumerateWithFindFirst(entryPrefix);
            }
            result.entries.clear();
            result.status = ClassifyOpenError(enumError);
            break;
        }

        size_t offset = 0;
        for (;;) {
            if (offset > kEnumBufferSize || kEnumBufferSize - offset < kMinRecordBytes) {
                result.entries.clear();
                result.status = EnumerationStatus::IoError;
                CloseHandle(dirHandle);
                return result;
            }
            const auto* info = reinterpret_cast<const FILE_FULL_DIR_INFO*>(buffer->bytes + offset);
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
            std::wstring name(info->FileName, nameChars);
            if (name != L"." && name != L"..") {
                entryPath.resize(prefixLength);
                entryPath.append(name);

                DirectoryEntry entry;
                entry.name = std::move(name);
                entry.isDirectory = (info->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                entry.accessible = IsEntryAccessible(entryPath, info->FileAttributes);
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
                result.entries.push_back(std::move(entry));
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
