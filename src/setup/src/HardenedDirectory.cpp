#include "ffsetup/HardenedDirectory.h"

#include <aclapi.h>

#include <vector>

#include "ffsetup/SecurityDescriptors.h"

namespace ffsetup {

namespace {

bool GetFinalPath(HANDLE handle, std::wstring& outPath) noexcept {
    try {
        const DWORD needed = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (needed == 0) {
            return false;
        }
        std::wstring buffer(needed, L'\0');
        const DWORD written = GetFinalPathNameByHandleW(
            handle, buffer.data(), needed, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (written == 0 || written >= needed) {
            return false;
        }
        buffer.resize(written);
        outPath = std::move(buffer);
        return true;
    } catch (...) {
        return false;
    }
}

bool IsDirectChildPath(const std::wstring& canonicalDir, const std::wstring& canonicalFile) noexcept {
    if (canonicalDir.empty() || canonicalFile.size() <= canonicalDir.size() + 1) {
        return false;
    }
    const size_t dirLen = canonicalDir.back() == L'\\' ? canonicalDir.size() - 1 : canonicalDir.size();
    if (canonicalFile.size() <= dirLen + 1 || canonicalFile[dirLen] != L'\\') {
        return false;
    }
    if (_wcsnicmp(canonicalFile.c_str(), canonicalDir.c_str(), dirLen) != 0) {
        return false;
    }
    // Ensure there are no extra path separators (must be a direct child).
    return canonicalFile.find(L'\\', dirLen + 1) == std::wstring::npos;
}

bool CheckHandleOwnerTrusted(HANDLE handle) noexcept {
    PSID ownerSid = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetSecurityInfo(handle, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
                        &ownerSid, nullptr, nullptr, nullptr, &sd) != ERROR_SUCCESS) {
        return false;
    }
    const bool trusted = ownerSid != nullptr && IsTrustedAdminSid(ownerSid);
    if (sd != nullptr) {
        LocalFree(sd);
    }
    return trusted;
}

bool DeleteByHandle(HANDLE handle) noexcept {
    FILE_DISPOSITION_INFO_EX disposition{};
    disposition.Flags = FILE_DISPOSITION_FLAG_DELETE
        | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS
        | FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE;
    if (SetFileInformationByHandle(handle, FileDispositionInfoEx, &disposition, sizeof(disposition))) {
        return true;
    }
    FILE_DISPOSITION_INFO legacy{};
    legacy.DeleteFile = TRUE;
    return SetFileInformationByHandle(handle, FileDispositionInfo, &legacy, sizeof(legacy)) != FALSE;
}

struct ScopedFindHandle {
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~ScopedFindHandle() {
        if (handle != INVALID_HANDLE_VALUE) {
            FindClose(handle);
        }
    }
};

bool DeleteOpenDirectoryTree(HANDLE dirHandle, const std::wstring& path) noexcept {
    bool allRemoved = true;
    try {
        const std::wstring pattern = path + L"\\*";
        WIN32_FIND_DATAW findData{};
        ScopedFindHandle findGuard{FindFirstFileExW(
            pattern.c_str(), FindExInfoBasic, &findData, FindExSearchNameMatch, nullptr, 0)};
        if (findGuard.handle != INVALID_HANDLE_VALUE) {
            do {
                if (wcscmp(findData.cFileName, L".") == 0 || wcscmp(findData.cFileName, L"..") == 0) {
                    continue;
                }
                const std::wstring child = path + L"\\" + findData.cFileName;
                if ((findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                    HANDLE childDir = CreateFileW(
                        child.c_str(),
                        FILE_READ_ATTRIBUTES | DELETE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr,
                        OPEN_EXISTING,
                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                        nullptr);
                    if (childDir == INVALID_HANDLE_VALUE) {
                        const DWORD err = GetLastError();
                        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
                            allRemoved = false;
                        }
                        continue;
                    }
                    BY_HANDLE_FILE_INFORMATION childInfo{};
                    if (!GetFileInformationByHandle(childDir, &childInfo) ||
                        (childInfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                        CloseHandle(childDir);
                        allRemoved = false;
                        continue;
                    }
                    if ((childInfo.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                        // Delete the reparse point itself, NEVER traverse into its target.
                        if (!DeleteByHandle(childDir)) {
                            allRemoved = false;
                        }
                        CloseHandle(childDir);
                        continue;
                    }
                    if (!DeleteOpenDirectoryTree(childDir, child)) {
                        allRemoved = false;
                    }
                    CloseHandle(childDir);
                } else {
                    HANDLE fileHandle = CreateFileW(
                        child.c_str(),
                        FILE_READ_ATTRIBUTES | DELETE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        nullptr,
                        OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                        nullptr);
                    if (fileHandle != INVALID_HANDLE_VALUE) {
                        if (!DeleteByHandle(fileHandle)) {
                            allRemoved = false;
                        }
                        CloseHandle(fileHandle);
                    } else {
                        const DWORD err = GetLastError();
                        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
                            allRemoved = false;
                        }
                    }
                }
            } while (FindNextFileW(findGuard.handle, &findData));
        }
    } catch (...) {
        allRemoved = false;
    }

    const bool dirDeleted = DeleteByHandle(dirHandle);
    return allRemoved && dirDeleted;
}

} // namespace

bool IsTrustedAdminSid(PSID sid) noexcept {
    if (sid == nullptr || !IsValidSid(sid)) {
        return false;
    }
    const auto systemSid = GetLocalSystemSid();
    if (systemSid && EqualSid(sid, systemSid->Get())) {
        return true;
    }
    const auto adminSid = GetBuiltinAdministratorsSid();
    if (adminSid && EqualSid(sid, adminSid->Get())) {
        return true;
    }
    return false;
}

bool EnsureHardenedDirectory(const std::wstring& path, bool enforceAdminOwner) noexcept {
    if (path.empty()) {
        return false;
    }

    std::optional<OwnedSecurityDescriptor> descriptor;
    if (enforceAdminOwner) {
        descriptor = BuildAdminOrSystemSecurityDescriptor();
        if (!descriptor) {
            return false;
        }
    }

    SECURITY_ATTRIBUTES* sa = descriptor ? &descriptor->attributes : nullptr;
    if (!CreateDirectoryW(path.c_str(), sa) && GetLastError() != ERROR_ALREADY_EXISTS) {
        return false;
    }

    const DWORD desiredAccess = enforceAdminOwner
        ? (FILE_READ_ATTRIBUTES | READ_CONTROL | WRITE_DAC | WRITE_OWNER)
        : (FILE_READ_ATTRIBUTES | READ_CONTROL);
    HANDLE handle = CreateFileW(
        path.c_str(),
        desiredAccess,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }

    BY_HANDLE_FILE_INFORMATION info{};
    const bool isSafeDir = GetFileInformationByHandle(handle, &info) != FALSE
        && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0
        && (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
    if (!isSafeDir) {
        CloseHandle(handle);
        return false;
    }

    if (!enforceAdminOwner) {
        CloseHandle(handle);
        return true;
    }

    PACL dacl = nullptr;
    BOOL daclPresent = FALSE;
    BOOL daclDefaulted = FALSE;
    if (!GetSecurityDescriptorDacl(descriptor->attributes.lpSecurityDescriptor, &daclPresent, &dacl, &daclDefaulted)
        || !daclPresent || dacl == nullptr) {
        CloseHandle(handle);
        return false;
    }

    const auto adminSid = GetBuiltinAdministratorsSid();
    if (!adminSid) {
        CloseHandle(handle);
        return false;
    }

    SECURITY_INFORMATION secInfo = DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION;
    PSID newOwner = nullptr;
    if (!CheckHandleOwnerTrusted(handle)) {
        secInfo |= OWNER_SECURITY_INFORMATION;
        newOwner = adminSid->Get();
    }

    const DWORD setResult = SetSecurityInfo(
        handle, SE_FILE_OBJECT, secInfo, newOwner, nullptr, dacl, nullptr);
    const bool ok = (setResult == ERROR_SUCCESS) && CheckHandleOwnerTrusted(handle);
    CloseHandle(handle);
    return ok;
}

HANDLE OpenConfinedLogFile(const std::wstring& dirPath,
                           const std::wstring& fileName,
                           bool enforceAdminOwner) noexcept {
    if (dirPath.empty() || fileName.empty() ||
        fileName.find_first_of(L"\\/:") != std::wstring::npos) {
        return INVALID_HANDLE_VALUE;
    }
    if (!EnsureHardenedDirectory(dirPath, enforceAdminOwner)) {
        return INVALID_HANDLE_VALUE;
    }

    HANDLE dirHandle = CreateFileW(
        dirPath.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (dirHandle == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
    }
    BY_HANDLE_FILE_INFORMATION dirInfo{};
    std::wstring canonicalDir;
    const bool dirValid = GetFileInformationByHandle(dirHandle, &dirInfo) != FALSE
        && (dirInfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0
        && (dirInfo.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0
        && GetFinalPath(dirHandle, canonicalDir);
    CloseHandle(dirHandle);
    if (!dirValid) {
        return INVALID_HANDLE_VALUE;
    }

    std::wstring fullPath;
    try {
        fullPath = dirPath + L"\\" + fileName;
    } catch (...) {
        return INVALID_HANDLE_VALUE;
    }

    std::optional<OwnedSecurityDescriptor> descriptor;
    if (enforceAdminOwner) {
        descriptor = BuildAdminOrSystemSecurityDescriptor();
        if (!descriptor) {
            return INVALID_HANDLE_VALUE;
        }
    }

    const DWORD desiredAccess = enforceAdminOwner
        ? (FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | READ_CONTROL | WRITE_DAC | WRITE_OWNER)
        : (FILE_APPEND_DATA | FILE_READ_ATTRIBUTES);
    HANDLE file = CreateFileW(
        fullPath.c_str(),
        desiredAccess,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        descriptor ? &descriptor->attributes : nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
    }

    BY_HANDLE_FILE_INFORMATION fileInfo{};
    std::wstring canonicalFile;
    const bool fileSafe = GetFileInformationByHandle(file, &fileInfo) != FALSE
        && (fileInfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0
        && (fileInfo.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0
        && GetFinalPath(file, canonicalFile)
        && IsDirectChildPath(canonicalDir, canonicalFile);
    if (!fileSafe) {
        CloseHandle(file);
        return INVALID_HANDLE_VALUE;
    }

    if (enforceAdminOwner) {
        PACL dacl = nullptr;
        BOOL daclPresent = FALSE;
        BOOL daclDefaulted = FALSE;
        const auto adminSid = GetBuiltinAdministratorsSid();
        if (!adminSid
            || !GetSecurityDescriptorDacl(descriptor->attributes.lpSecurityDescriptor, &daclPresent, &dacl, &daclDefaulted)
            || !daclPresent || dacl == nullptr) {
            CloseHandle(file);
            return INVALID_HANDLE_VALUE;
        }
        SECURITY_INFORMATION secInfo = DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION;
        PSID newOwner = nullptr;
        if (!CheckHandleOwnerTrusted(file)) {
            secInfo |= OWNER_SECURITY_INFORMATION;
            newOwner = adminSid->Get();
        }
        const DWORD setResult = SetSecurityInfo(
            file, SE_FILE_OBJECT, secInfo, newOwner, nullptr, dacl, nullptr);
        if (setResult != ERROR_SUCCESS || !CheckHandleOwnerTrusted(file)) {
            CloseHandle(file);
            return INVALID_HANDLE_VALUE;
        }
    }
    return file;
}

bool DeleteDirectoryTreeSafe(const std::wstring& rootPath, bool requireAdminOwner) noexcept {
    if (rootPath.empty()) {
        return false;
    }
    HANDLE rootHandle = CreateFileW(
        rootPath.c_str(),
        FILE_READ_ATTRIBUTES | READ_CONTROL | DELETE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (rootHandle == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const bool validRoot = GetFileInformationByHandle(rootHandle, &info) != FALSE
        && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0
        && (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0
        && (!requireAdminOwner || CheckHandleOwnerTrusted(rootHandle));
    if (!validRoot) {
        CloseHandle(rootHandle);
        return false;
    }
    const bool deleted = DeleteOpenDirectoryTree(rootHandle, rootPath);
    CloseHandle(rootHandle);
    return deleted;
}

} // namespace ffsetup
