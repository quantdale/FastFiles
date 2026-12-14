#pragma once

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <string>
#include <vector>

namespace ffui {

struct DriveMetadata {
    std::wstring rootPath;     // e.g. "C:\\"
    std::wstring volumeLabel;  // e.g. "Windows" or "Local Disk"
    std::wstring fileSystem;   // e.g. "NTFS"
    UINT driveType = DRIVE_UNKNOWN;
    uint64_t totalBytes = 0;
    uint64_t freeBytes = 0;
    uint64_t usedBytes = 0;
    bool spaceKnown = false;

    double UsedRatio() const noexcept {
        if (!spaceKnown || totalBytes == 0) return 0.0;
        const double ratio = static_cast<double>(usedBytes) / static_cast<double>(totalBytes);
        return std::clamp(ratio, 0.0, 1.0);
    }

    std::wstring DisplayName() const {
        std::wstring letter = rootPath;
        if (letter.size() >= 2 && letter[1] == L':') {
            letter = letter.substr(0, 2);
        }
        if (!volumeLabel.empty()) {
            return volumeLabel + L" (" + letter + L")";
        }
        switch (driveType) {
            case DRIVE_REMOVABLE: return L"Removable Disk (" + letter + L")";
            case DRIVE_REMOTE:    return L"Network Drive (" + letter + L")";
            case DRIVE_CDROM:     return L"Optical Drive (" + letter + L")";
            default:              return L"Local Disk (" + letter + L")";
        }
    }
};

// Queries local drive labels and capacity safely without touching unreachable
// network/unmounted media in a way that shows OS error dialogs.
inline std::vector<DriveMetadata> QueryAllDriveMetadata() {
    std::vector<DriveMetadata> drives;
    const DWORD mask = GetLogicalDrives();
    DWORD prevErrorMode = 0;
    const BOOL modeChanged = SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &prevErrorMode);
    for (wchar_t letter = L'A'; letter <= L'Z'; ++letter) {
        if ((mask & (1u << (letter - L'A'))) == 0) continue;
        std::wstring root{letter, L':', L'\\'};
        const UINT type = GetDriveTypeW(root.c_str());
        if (type == DRIVE_UNKNOWN || type == DRIVE_NO_ROOT_DIR) continue;

        DriveMetadata info;
        info.rootPath = root;
        info.driveType = type;

        // Avoid blocking on potentially offline network drives during quick UI scans.
        if (type != DRIVE_REMOTE) {
            wchar_t labelBuf[MAX_PATH + 1]{};
            wchar_t fsBuf[64]{};
            if (GetVolumeInformationW(root.c_str(), labelBuf, static_cast<DWORD>(std::size(labelBuf)),
                                      nullptr, nullptr, nullptr, fsBuf, static_cast<DWORD>(std::size(fsBuf)))) {
                info.volumeLabel = labelBuf;
                info.fileSystem = fsBuf;
            }
            ULARGE_INTEGER avail{}, total{}, freeBytes{};
            if (GetDiskFreeSpaceExW(root.c_str(), &avail, &total, &freeBytes) && total.QuadPart > 0) {
                info.totalBytes = total.QuadPart;
                info.freeBytes = freeBytes.QuadPart;
                info.usedBytes = total.QuadPart >= freeBytes.QuadPart ? total.QuadPart - freeBytes.QuadPart : 0;
                info.spaceKnown = true;
            }
        }
        drives.push_back(std::move(info));
    }
    if (modeChanged) {
        SetThreadErrorMode(prevErrorMode, nullptr);
    }
    return drives;
}

inline const DriveMetadata* FindDriveMetadataForPath(const std::vector<DriveMetadata>& drives,
                                                     const std::wstring& path) {
    if (path.size() < 2 || path[1] != L':') return nullptr;
    const wchar_t target = static_cast<wchar_t>(std::towupper(path[0]));
    for (const auto& d : drives) {
        if (d.rootPath.size() >= 2 && static_cast<wchar_t>(std::towupper(d.rootPath[0])) == target) {
            return &d;
        }
    }
    return nullptr;
}

}  // namespace ffui
