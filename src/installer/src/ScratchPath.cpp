#include "ScratchPath.h"

#include <windows.h>
#include <shlobj.h>

#include <cstdio>
#include <iterator>

#include "ffsetup/HardenedDirectory.h"
#include "ffsetup/SecurityDescriptors.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

namespace ffinstaller {

std::optional<std::wstring> CreateVerifiedScratchDirectory() {
    PWSTR programDataPath = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &programDataPath))) {
        return std::nullopt;
    }
    std::wstring baseDir(programDataPath);
    CoTaskMemFree(programDataPath);
    const std::wstring fastFilesDir = baseDir + L"\\FastFiles";
    baseDir = fastFilesDir + L"\\InstallScratch";

    // Enforce admin-owned, non-reparse, protected-DACL directories at every
    // level before creating the per-run scratch child so an unprivileged
    // pre-creator cannot plant an inheritable ACE or junction.
    if (!ffsetup::EnsureHardenedDirectory(fastFilesDir, /*enforceAdminOwner=*/true)) {
        return std::nullopt;
    }
    if (!ffsetup::EnsureHardenedDirectory(baseDir, /*enforceAdminOwner=*/true)) {
        return std::nullopt;
    }

    auto descriptor = ffsetup::BuildAdminOrSystemSecurityDescriptor();
    if (!descriptor) {
        return std::nullopt;
    }

    GUID guid{};
    if (FAILED(CoCreateGuid(&guid))) {
        return std::nullopt;
    }
    wchar_t guidText[64];
    swprintf(guidText, std::size(guidText),
             L"%08lX%04X%04X%02X%02X%02X%02X%02X%02X%02X%02X",
             guid.Data1, guid.Data2, guid.Data3,
             guid.Data4[0], guid.Data4[1], guid.Data4[2], guid.Data4[3],
             guid.Data4[4], guid.Data4[5], guid.Data4[6], guid.Data4[7]);

    const std::wstring scratchPath = baseDir + L"\\" + guidText;

    // A path that already exists here (predicted or pre-planted) is
    // rejected outright rather than reused -- CreateDirectory fails on an
    // existing name, which is exactly the check we want.
    if (!CreateDirectoryW(scratchPath.c_str(), &descriptor->attributes)) {
        return std::nullopt;
    }

    if (!ffsetup::EnsureHardenedDirectory(scratchPath, /*enforceAdminOwner=*/true)) {
        // Compromised or raced into a reparse point -- refuse to use it.
        return std::nullopt;
    }

    return scratchPath;
}

} // namespace ffinstaller
