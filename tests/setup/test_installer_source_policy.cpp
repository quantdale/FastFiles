#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "../TestSupport.h"

namespace {

std::filesystem::path FindRepositoryRoot() {
    std::filesystem::path current = std::filesystem::current_path();
    for (int depth = 0; depth < 8; ++depth) {
        if (std::filesystem::exists(current / "src" / "installer" / "src" / "Main.cpp")) return current;
        if (current == current.root_path()) break;
        current = current.parent_path();
    }
    return {};
}

std::string ReadText(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

void TestNoUserWritableUninstallRelay() {
    const auto root = FindRepositoryRoot();
    fftest::Check(!root.empty(), "installer source-policy test resolves the repository root");
    if (root.empty()) return;
    const std::string mainSource = ReadText(root / "src" / "installer" / "src" / "Main.cpp");
    fftest::Check(mainSource.find("GetTempPathW") == std::string::npos,
                  "uninstall does not derive an elevated relay path from %TEMP%");
    fftest::Check(mainSource.find("FastFilesSetup-Uninstall-") == std::string::npos,
                  "uninstall has no predictable temporary relay filename");
    fftest::Check(mainSource.find("RelayInstalledUninstall") == std::string::npos &&
                      mainSource.find("CreateProcessW") == std::string::npos,
                  "uninstall does not spawn a copied helper executable");
    fftest::Check(mainSource.find("ScheduleSelfDeletion") != std::string::npos &&
                      mainSource.find("MOVEFILE_DELAY_UNTIL_REBOOT") != std::string::npos,
                  "self-removal uses a trusted installed image and system-managed deferred deletion");
    fftest::Check(mainSource.find("SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)") != std::string::npos,
                  "FastFilesSetup hardens DLL search directories at wmain entry");
    fftest::Check(mainSource.find("SHGetKnownFolderPath(FOLDERID_ProgramFiles") != std::string::npos &&
                      mainSource.find("GetEnvironmentVariableW(L\"ProgramFiles\"") == std::string::npos,
                  "IsInstalledUninstaller uses SHGetKnownFolderPath rather than spoofable %ProgramFiles%");

    const std::string svcMain = ReadText(root / "src" / "indexsvc" / "src" / "Main.cpp");
    fftest::Check(svcMain.find("ffindexsvc::HardenDllSearchPath();") != std::string::npos,
                  "FastFilesIndexSvc hardens DLL search directories at wmain entry");
    fftest::Check(svcMain.find("#if !defined(NDEBUG)") != std::string::npos,
                  "FastFilesIndexSvc excludes --run-candidate-matrix from Release builds");

    const std::string volEnum = ReadText(root / "src" / "indexsvc" / "src" / "VolumeEnumeration.cpp");
    fftest::Check(volEnum.find("L\"ReFS\"") == std::string::npos,
                  "EnumerateFixedNtfsVolumes excludes unsupported ReFS");

    const std::string lifecycleHdr =
        ReadText(root / "src" / "installer" / "include" / "ffinstaller" / "InstallLifecycle.h");
    fftest::Check(lifecycleHdr.find("L\"Global\\\\FastFiles.Install.Mutex\"") != std::string::npos,
                  "install mutex uses machine-wide Global namespace");
}

} // namespace

int wmain() {
    TestNoUserWritableUninstallRelay();
    if (fftest::FailureCount() > 0) {
        std::fprintf(stderr, "%d test(s) failed\n", fftest::FailureCount());
        return 1;
    }
    std::printf("All installer source-policy tests passed.\n");
    return 0;
}
