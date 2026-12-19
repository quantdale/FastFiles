// install-lifecycle decision-logic coverage (audit campaign, installer area):
// pure seams from ffinstaller/InstallLifecycle.h and ffsetup/ServiceStopPolicy.h.
// No elevation, no SCM writes, no process termination -- only the state
// machines behind the installer's stop/await/rename/rollback decisions.
#include "ffinstaller/InstallLifecycle.h"
#include "ffsetup/HardenedDirectory.h"
#include "ffsetup/SecurityDescriptors.h"
#include "ffsetup/ServiceStopPolicy.h"

#include "../TestSupport.h"

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

using ffinstaller::EvaluateStartupTokenLines;
using ffinstaller::StartupTokenVerdict;

void TestStartupTokenVerdicts() {
    fftest::Check(EvaluateStartupTokenLines({L"state=startup-token privilegeEnabled=1"}) ==
                      StartupTokenVerdict::Passed,
                  "startup-token line with privilegeEnabled=1 passes");
    fftest::Check(EvaluateStartupTokenLines({L"ts=1 state=startup-token privilegeEnabled=0"}) ==
                      StartupTokenVerdict::PrivilegeMissing,
                  "startup-token line with privilegeEnabled=0 fails");
    fftest::Check(EvaluateStartupTokenLines({L"other=1", L"noise"}) == StartupTokenVerdict::DiagnosticAbsent,
                  "readable log without a startup-token line reports DiagnosticAbsent");
    fftest::Check(EvaluateStartupTokenLines({}) == StartupTokenVerdict::DiagnosticAbsent,
                  "empty log reports DiagnosticAbsent");
    // The failing line must win even when it appears after unrelated lines.
    fftest::Check(EvaluateStartupTokenLines({L"a", L"state=startup-token privilegeEnabled=0", L"b"}) ==
                      StartupTokenVerdict::PrivilegeMissing,
                  "startup-token verdict scans all lines");
}

void TestSameFileLocation() {
    using ffinstaller::SameFileLocation;
    fftest::Check(SameFileLocation(L"C:\\Program Files\\FastFiles\\FastFilesSetup.exe",
                                   L"c:\\PROGRAM FILES\\fastfiles\\FASTFILESSETUP.EXE"),
                  "SameFileLocation is case-insensitive");
    fftest::Check(!SameFileLocation(L"C:\\src\\FastFilesSetup.exe", L"C:\\dest\\FastFilesSetup.exe"),
                  "SameFileLocation distinguishes different directories");
    fftest::Check(!SameFileLocation(L"C:\\a\\FastFiles.exe", L"C:\\a\\FastFilesEngine.exe"),
                  "SameFileLocation distinguishes different file names");
}

void TestFreshInstallRollbackPlan() {
    ffinstaller::FreshInstallRollbackPlan plan =
        ffinstaller::DecideFreshInstallRollback({true, true});
    fftest::Check(plan.unregisterService && plan.unregisterTask && plan.unregisterMetadata &&
                      plan.resetAcl && plan.deleteBinaries,
                  "fresh rollback always undoes service/task/metadata/ACL/binaries");
    fftest::Check(plan.deleteGroup && plan.removeInstallDir,
                  "artifacts created this run are compensated");

    plan = ffinstaller::DecideFreshInstallRollback({false, false});
    fftest::Check(!plan.deleteGroup && !plan.removeInstallDir,
                  "pre-existing group/directory survive a fresh-install rollback");
}

void TestServiceStopPolicy() {
    using namespace ffsetup;
    constexpr ULONGLONG kElapsed = kServiceStopTimeoutMs / 2;
    fftest::Check(ShouldKeepWaitingForServiceStop(SERVICE_STOP_PENDING, kElapsed),
                  "stop-pending within budget keeps waiting");
    fftest::Check(ShouldKeepWaitingForServiceStop(SERVICE_RUNNING, kElapsed),
                  "still-running within budget keeps waiting");
    fftest::Check(!ShouldKeepWaitingForServiceStop(SERVICE_STOPPED, kElapsed),
                  "reaching STOPPED ends the wait");
    fftest::Check(!ShouldKeepWaitingForServiceStop(SERVICE_STOP_PENDING, kServiceStopTimeoutMs + 1),
                  "wait is bounded by the timeout");
    fftest::Check(IsRetryableCreateError(ERROR_SERVICE_MARKED_FOR_DELETE),
                  "ERROR_SERVICE_MARKED_FOR_DELETE is retryable at CreateServiceW");
    fftest::Check(!IsRetryableCreateError(ERROR_ACCESS_DENIED),
                  "unrelated create errors are not retried");
}

void TestClientProcessPlan() {
    const auto names = ffinstaller::ClientProcessImageNames();
    bool hasEngine = false;
    bool hasUi = false;
    for (const auto& name : names) {
        if (_wcsicmp(name.c_str(), ffsetup::kEngineExeName) == 0) hasEngine = true;
        if (_wcsicmp(name.c_str(), L"FastFiles.exe") == 0) hasUi = true;
    }
    fftest::Check(hasEngine && hasUi, "quiescence plan covers both engine and UI images");
}

void TestMutexGuardSerialization() {
    // A second guard on the same Local\ name must detect the first holder --
    // this is exactly the concurrent-installer race the guard exists for.
    // The name is process-unique so concurrent ctest runs cannot collide.
    const std::wstring mutexName =
        L"Local\\FastFiles.Install.Mutex.test." + std::to_wstring(GetCurrentProcessId());
    {
        ffinstaller::InstallMutexGuard first(mutexName.c_str());
        fftest::Check(!first.AlreadyRunning(), "first install-mutex holder acquires cleanly");
        {
            ffinstaller::InstallMutexGuard second(mutexName.c_str());
            fftest::Check(second.AlreadyRunning(), "second install-mutex holder detects the first");
        }
        // The first holder still owns the mutex, so it stays held.
        ffinstaller::InstallMutexGuard third(mutexName.c_str());
        fftest::Check(third.AlreadyRunning(), "mutex stays held while any holder lives");
    }
    // All handles closed: the name is free again.
    ffinstaller::InstallMutexGuard fourth(mutexName.c_str());
    fftest::Check(!fourth.AlreadyRunning(), "mutex is reacquirable after all holders exit");
}

void TestBackupLayoutAndUtf8LogReader() {
    fftest::Check(ffinstaller::BackupPayloadDirectory(L"C:\\Program Files\\FastFiles") ==
                      L"C:\\Program Files\\FastFiles\\Backup\\payload",
                  "backup payload directory is isolated under Backup\\payload");
    fftest::Check(ffinstaller::BackupStateFilePath(L"C:\\Program Files\\FastFiles") ==
                      L"C:\\Program Files\\FastFiles\\Backup\\install-state.txt",
                  "install-state.txt sits alongside Backup\\payload without polluting inventory");

    wchar_t temp[MAX_PATH]{};
    fftest::Check(GetTempPathW(MAX_PATH, temp) != 0, "temp path available");
    const std::filesystem::path root = std::filesystem::path(temp) /
        (L"ff-install-lifecycle-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    const std::filesystem::path logFile = root / L"service.log";
    {
        std::ofstream out(logFile, std::ios::binary | std::ios::trunc);
        out << "prior-line-before-start\r\n";
    }
    const ULONGLONG offsetBefore = static_cast<ULONGLONG>(std::filesystem::file_size(logFile, ec));
    {
        std::ofstream out(logFile, std::ios::binary | std::ios::app);
        out << "2026-12-08T00:00:00Z state=startup-token privilegeEnabled=1 account=NT AUTHORITY\\SYSTEM\r\n";
    }
    const auto lines = ffinstaller::ReadUtf8LinesFromOffset(logFile.wstring(), offsetBefore);
    fftest::Check(lines.has_value() && ffinstaller::EvaluateStartupTokenLines(*lines) == StartupTokenVerdict::Passed,
                  "ReadUtf8LinesFromOffset decodes UTF-8 startup-token lines from exact byte offset");
    fftest::Check(!ffinstaller::ReadUtf8LinesFromOffset((root / L"missing.log").wstring(), 0).has_value(),
                  "ReadUtf8LinesFromOffset fails closed when machine service log is absent");

    // Verify HardenedDirectory / OpenConfinedLogFile / DeleteDirectoryTreeSafe
    // against normal directory and child-tree cleanup (non-elevated fixture).
    const std::filesystem::path workDir = root / L"hardened";
    fftest::Check(ffsetup::EnsureHardenedDirectory(workDir.wstring(), /*enforceAdminOwner=*/false),
                  "EnsureHardenedDirectory creates and validates a non-reparse directory");
    HANDLE confined = ffsetup::OpenConfinedLogFile(workDir.wstring(), L"service.log", /*enforceAdminOwner=*/false);
    fftest::Check(confined != INVALID_HANDLE_VALUE, "OpenConfinedLogFile opens a direct child log file");
    if (confined != INVALID_HANDLE_VALUE) {
        CloseHandle(confined);
    }
    fftest::Check(ffsetup::OpenConfinedLogFile(workDir.wstring(), L"..\\escape.log", /*enforceAdminOwner=*/false) ==
                      INVALID_HANDLE_VALUE,
                  "OpenConfinedLogFile rejects path traversal filenames");
    fftest::Check(ffsetup::DeleteDirectoryTreeSafe(workDir.wstring(), /*requireAdminOwner=*/false),
                  "DeleteDirectoryTreeSafe removes directory tree via handle-bound disposition");
    fftest::Check(!std::filesystem::exists(workDir, ec), "deleted directory tree is gone");

    // Verify real NTFS directory junction handling (no elevation required on Windows):
    // EnsureHardenedDirectory and OpenConfinedLogFile must reject junctions, and
    // DeleteDirectoryTreeSafe must unlink a child junction without touching the target.
    const std::filesystem::path targetDir = root / L"junction-target";
    const std::filesystem::path targetSentinel = targetDir / L"preserve.txt";
    std::filesystem::create_directories(targetDir, ec);
    {
        std::ofstream out(targetSentinel, std::ios::binary | std::ios::trunc);
        out << "keep-me";
    }
    const std::filesystem::path treeRoot = root / L"tree-with-junction";
    std::filesystem::create_directories(treeRoot, ec);
    const std::filesystem::path childJunction = treeRoot / L"escape-link";
    const std::wstring mklinkCmd =
        L"cmd.exe /c mklink /J \"" + childJunction.wstring() + L"\" \"" + targetDir.wstring() + L"\" >nul 2>&1";
    const int mklinkRc = _wsystem(mklinkCmd.c_str());
    if (mklinkRc == 0) {
        fftest::Check(!ffsetup::EnsureHardenedDirectory(childJunction.wstring(), /*enforceAdminOwner=*/false),
                      "EnsureHardenedDirectory rejects an NTFS directory junction");
        fftest::Check(ffsetup::OpenConfinedLogFile(childJunction.wstring(), L"service.log", /*enforceAdminOwner=*/false) ==
                          INVALID_HANDLE_VALUE,
                      "OpenConfinedLogFile rejects opening a log inside a junction");
        fftest::Check(ffsetup::DeleteDirectoryTreeSafe(treeRoot.wstring(), /*requireAdminOwner=*/false),
                      "DeleteDirectoryTreeSafe removes a tree containing a child junction");
        fftest::Check(!std::filesystem::exists(treeRoot, ec),
                      "tree containing child junction is removed");
        fftest::Check(std::filesystem::exists(targetSentinel, ec),
                      "DeleteDirectoryTreeSafe never deletes files inside a child junction target");
    }

    // Verify BuildAdminOrSystemSecurityDescriptor always produces a valid SD.
    auto adminSd = ffsetup::BuildAdminOrSystemSecurityDescriptor();
    fftest::Check(adminSd.has_value() && adminSd->attributes.lpSecurityDescriptor != nullptr,
                  "BuildAdminOrSystemSecurityDescriptor produces a non-null admin-only SD");

    std::filesystem::remove_all(root, ec);
}

} // namespace

int main() {
    fftest::ScopedTestAppDataSandbox appDataSandbox;
    fftest::Check(appDataSandbox.IsActive(), "install lifecycle test isolates LOCALAPPDATA/APPDATA in temp sandbox");
    TestStartupTokenVerdicts();
    TestSameFileLocation();
    TestFreshInstallRollbackPlan();
    TestServiceStopPolicy();
    TestClientProcessPlan();
    TestMutexGuardSerialization();
    TestBackupLayoutAndUtf8LogReader();
    return fftest::FailureCount() == 0 ? 0 : 1;
}
