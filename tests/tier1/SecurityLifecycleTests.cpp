#include "TestHarness.h"

#include <cstdint>
#include <string>
#include <vector>

#include "ConnectionRegistry.h"
#include "ScanAttemptBarrier.h"
#include "ffinstaller/InstallLifecycle.h"
#include "ffprotocol/Commands.h"
#include "ffsetup/PackageTrust.h"
#include "ffsetup/PeerImageMatch.h"
#include "ffsetup/SecurityDescriptors.h"

namespace {

// ---------------------------------------------------------------------------
// Symmetric peer image-path security boundary (ffsetup::PeerImageMatch)
// ---------------------------------------------------------------------------

FF_TEST(SecurityPeerImageMatch, ExactDirectoryMatchAndBypassRejections) {
    const std::wstring installDir = L"C:\\Program Files\\FastFiles";
    const std::wstring expectedExe = L"FastFilesEngine.exe";

    // Valid spellings: case-insensitive, trailing slash on dir, extended-length \\?\C:\ prefix.
    FF_EXPECT_TRUE(ffsetup::IsExpectedInstalledBinary(
        L"c:\\program files\\fastfiles\\fastfilesengine.exe", installDir, expectedExe));
    FF_EXPECT_TRUE(ffsetup::IsExpectedInstalledBinary(
        L"C:\\Program Files\\FastFiles\\FastFilesEngine.exe", installDir + L"\\", expectedExe));
    FF_EXPECT_TRUE(ffsetup::IsExpectedInstalledBinary(
        L"\\\\?\\C:\\Program Files\\FastFiles\\FastFilesEngine.exe", installDir, expectedExe));

    // Prefix-confusion bypass MUST fail (C:\Program Files\FastFilesEvil\...).
    FF_EXPECT_FALSE(ffsetup::IsExpectedInstalledBinary(
        L"C:\\Program Files\\FastFilesEvil\\FastFilesEngine.exe", installDir, expectedExe));
    // Subdirectory inside install dir MUST fail.
    FF_EXPECT_FALSE(ffsetup::IsExpectedInstalledBinary(
        L"C:\\Program Files\\FastFiles\\sub\\FastFilesEngine.exe", installDir, expectedExe));
    // Parent traversal escaping install dir MUST fail.
    FF_EXPECT_FALSE(ffsetup::IsExpectedInstalledBinary(
        L"C:\\Program Files\\FastFiles\\..\\Other\\FastFilesEngine.exe", installDir, expectedExe));
    // Wrong binary name or empty inputs MUST fail.
    FF_EXPECT_FALSE(ffsetup::IsExpectedInstalledBinary(
        L"C:\\Program Files\\FastFiles\\FastFiles.exe", installDir, expectedExe));
    FF_EXPECT_FALSE(ffsetup::IsExpectedInstalledBinary(L"", installDir, expectedExe));
    FF_EXPECT_FALSE(ffsetup::IsExpectedInstalledBinary(
        L"C:\\Program Files\\FastFiles\\FastFilesEngine.exe", L"", expectedExe));
}

// ---------------------------------------------------------------------------
// PackageTrust pure validation & fail-closed signer pin checks
// ---------------------------------------------------------------------------

FF_TEST(SecurityPackageTrust, RolesVersionComparisonAndManifestMetadata) {
    // Known roles map deterministically; unknown filenames fail closed.
    FF_EXPECT_TRUE(ffsetup::PackageComponentRoleForFileName(L"FastFiles.exe").has_value());
    FF_EXPECT_TRUE(ffsetup::PackageComponentRoleForFileName(L"FastFilesEngine.exe").has_value());
    FF_EXPECT_TRUE(ffsetup::PackageComponentRoleForFileName(L"FastFilesIndexSvc.exe").has_value());
    FF_EXPECT_FALSE(ffsetup::PackageComponentRoleForFileName(L"evil.exe").has_value());
    FF_EXPECT_FALSE(ffsetup::PackageComponentRoleForFileName(L"").has_value());

    // Strict MAJOR.MINOR.PATCH comparisons.
    const auto lt = ffsetup::CompareProductVersions(L"1.2.3", L"1.2.4");
    FF_REQUIRE_TRUE(lt.has_value());
    FF_EXPECT_TRUE(*lt < 0);
    const auto eq = ffsetup::CompareProductVersions(L"2.0.10", L"2.0.10");
    FF_REQUIRE_TRUE(eq.has_value());
    FF_EXPECT_EQ(*eq, 0);
    const auto gt = ffsetup::CompareProductVersions(L"2.0.0", L"1.99.99");
    FF_REQUIRE_TRUE(gt.has_value());
    FF_EXPECT_TRUE(*gt > 0);

    // Malformed version strings fail closed (leading zero, missing component, overflow, suffix).
    FF_EXPECT_FALSE(ffsetup::CompareProductVersions(L"01.2.3", L"1.2.3").has_value());
    FF_EXPECT_FALSE(ffsetup::CompareProductVersions(L"1.2", L"1.2.0").has_value());
    FF_EXPECT_FALSE(ffsetup::CompareProductVersions(L"1.2.3.4", L"1.2.3").has_value());
    FF_EXPECT_FALSE(ffsetup::CompareProductVersions(L"65536.0.0", L"1.0.0").has_value());
    FF_EXPECT_FALSE(ffsetup::CompareProductVersions(L"1.2.3-rc1", L"1.2.3").has_value());

    // Manifest V2 serialization rejects schema V1, succeeds for V2, and checks exact file set.
    ffsetup::PackageManifest manifest{};
    manifest.schemaVersion = ffsetup::kPackageManifestSchemaV2;
    manifest.release = {L"FastFiles", L"1.0.0", L"0123456789abcdef0123456789abcdef01234567", L"x64"};
    ffsetup::PackageManifestEntry entry{};
    entry.fileName = L"FastFilesEngine.exe";
    entry.componentRole = *ffsetup::PackageComponentRoleForFileName(entry.fileName);
    entry.originalFileName = entry.fileName;
    entry.internalName = L"FastFilesEngine";
    entry.productName = manifest.release.productName;
    entry.productVersion = manifest.release.productVersion;
    entry.buildIdentity = manifest.release.buildIdentity;
    entry.architecture = manifest.release.architecture;
    entry.sizeBytes = 4096;
    entry.sha256.fill(0xAB);
    manifest.files.push_back(entry);

    FF_EXPECT_TRUE(ffsetup::SerializePackageManifest(manifest).has_value());
    FF_EXPECT_TRUE(ffsetup::HasExactPackageFileSet(manifest, {L"FastFilesEngine.exe"}));
    FF_EXPECT_FALSE(ffsetup::HasExactPackageFileSet(manifest, {L"FastFilesEngine.exe", L"FastFiles.exe"}));
    FF_EXPECT_TRUE(ffsetup::PackageFileMetadataMatches(manifest, entry, entry));

    // Anti-mix metadata checks reject mismatched role, version, buildIdentity, or architecture.
    ffsetup::PackageManifestEntry wrongRole = entry;
    wrongRole.componentRole = L"ui";
    FF_EXPECT_FALSE(ffsetup::PackageFileMetadataMatches(manifest, entry, wrongRole));

    ffsetup::PackageManifestEntry wrongVersion = entry;
    wrongVersion.productVersion = L"2.0.0";
    FF_EXPECT_FALSE(ffsetup::PackageFileMetadataMatches(manifest, entry, wrongVersion));

    ffsetup::PackageManifestEntry wrongArch = entry;
    wrongArch.architecture = L"arm64";
    FF_EXPECT_FALSE(ffsetup::PackageFileMetadataMatches(manifest, entry, wrongArch));

    manifest.schemaVersion = 1;
    FF_EXPECT_FALSE(ffsetup::SerializePackageManifest(manifest).has_value());
}

// ---------------------------------------------------------------------------
// ConnectionRegistry: opaque connection-scoped VolumeId isolation
// ---------------------------------------------------------------------------

FF_TEST(ServiceConnectionRegistry, EnforcesConnectionScopedOwnershipAndTeardown) {
    ffindexsvc::ConnectionRegistry registry;
    constexpr ffprotocol::VolumeId kVol1{1};
    constexpr ffprotocol::VolumeId kVol2{2};

    // Connection 1 acquires scan and journal on Vol 1.
    FF_EXPECT_TRUE(registry.TryMarkVolumeScanStarted(101, kVol1));
    FF_EXPECT_TRUE(registry.TryMarkUsnJournalOpened(101, kVol1));

    // Connection 1 may supersede/restart its own scan or journal.
    FF_EXPECT_TRUE(registry.TryMarkVolumeScanStarted(101, kVol1));
    FF_EXPECT_TRUE(registry.TryMarkUsnJournalOpened(101, kVol1));

    // Connection 2 MUST NOT hijack or stop Connection 1's scan or journal.
    FF_EXPECT_FALSE(registry.TryMarkVolumeScanStarted(202, kVol1));
    FF_EXPECT_FALSE(registry.TryStopVolumeScan(202, kVol1));
    FF_EXPECT_FALSE(registry.TryMarkUsnJournalOpened(202, kVol1));
    FF_EXPECT_FALSE(registry.TryCloseUsnJournal(202, kVol1));

    // Connection 2 can still own Vol 2 independently.
    FF_EXPECT_TRUE(registry.TryMarkVolumeScanStarted(202, kVol2));

    // Disconnect teardown of Connection 1 frees Vol 1 without affecting Connection 2's Vol 2.
    registry.TeardownConnection(101);
    FF_EXPECT_TRUE(registry.TryMarkVolumeScanStarted(202, kVol1));
    FF_EXPECT_TRUE(registry.TryMarkUsnJournalOpened(202, kVol1));
    FF_EXPECT_TRUE(registry.TryStopVolumeScan(202, kVol2));
    FF_EXPECT_FALSE(registry.TryStopVolumeScan(202, kVol2)); // already stopped
}

// ---------------------------------------------------------------------------
// ScanAttemptBarrier & InstallLifecycle state machines
// ---------------------------------------------------------------------------

FF_TEST(ServiceAndInstallerLifecycle, BarrierDecisionRollbackAndStartupTokenVerdict) {
    // Pre-{2,3} peer skips barrier write completely and proceeds.
    bool called = false;
    const auto legacy = ffindexsvc::ApplyScanAttemptBarrier(false, [&]() {
        called = true;
        return false;
    });
    FF_EXPECT_FALSE(called);
    FF_EXPECT_EQ(legacy, ffindexsvc::ScanAttemptBarrierDecision::Proceed);

    // {2,3}+ peer proceeds only on write success; tears down on write failure.
    FF_EXPECT_EQ(ffindexsvc::ApplyScanAttemptBarrier(true, []() { return true; }),
                 ffindexsvc::ScanAttemptBarrierDecision::Proceed);
    FF_EXPECT_EQ(ffindexsvc::ApplyScanAttemptBarrier(true, []() { return false; }),
                 ffindexsvc::ScanAttemptBarrierDecision::TearDown);

    // Fresh install rollback only deletes group/dir if created during this run.
    const auto keepExisting = ffinstaller::DecideFreshInstallRollback({false, false});
    FF_EXPECT_TRUE(keepExisting.unregisterService);
    FF_EXPECT_TRUE(keepExisting.deleteBinaries);
    FF_EXPECT_FALSE(keepExisting.deleteGroup);
    FF_EXPECT_FALSE(keepExisting.removeInstallDir);

    const auto deleteCreated = ffinstaller::DecideFreshInstallRollback({true, true});
    FF_EXPECT_TRUE(deleteCreated.deleteGroup);
    FF_EXPECT_TRUE(deleteCreated.removeInstallDir);

    // Startup token log evaluation fails closed when privilege is missing or line is absent.
    FF_EXPECT_EQ(ffinstaller::EvaluateStartupTokenLines({L"booting...", L"state=startup-token privilegeEnabled=1"}),
                 ffinstaller::StartupTokenVerdict::Passed);
    FF_EXPECT_EQ(ffinstaller::EvaluateStartupTokenLines({L"state=startup-token privilegeEnabled=0"}),
                 ffinstaller::StartupTokenVerdict::PrivilegeMissing);
    FF_EXPECT_EQ(ffinstaller::EvaluateStartupTokenLines({L"service started ok"}),
                 ffinstaller::StartupTokenVerdict::DiagnosticAbsent);
    FF_EXPECT_EQ(ffinstaller::EvaluateStartupTokenLines({}),
                 ffinstaller::StartupTokenVerdict::DiagnosticAbsent);

    FF_EXPECT_TRUE(ffinstaller::SameFileLocation(L"C:\\Program Files\\FastFiles\\FastFilesSetup.exe",
                                                 L"c:\\program files\\fastfiles\\fastfilessetup.exe"));
}

// ---------------------------------------------------------------------------
// SecurityDescriptors: D4 ACL invariants (query-only SCM, no client pipe-create)
// ---------------------------------------------------------------------------

FF_TEST(SecurityDescriptors, ClientGroupHasQueryOnlyScmAndNoPipeInstanceCreate) {
    // Use a well-known non-admin SID (BUILTIN\Users) as a deterministic stand-in for FastFilesUsers.
    BYTE usersSidBuf[SECURITY_MAX_SID_SIZE]{};
    DWORD sidSize = sizeof(usersSidBuf);
    FF_REQUIRE_TRUE(CreateWellKnownSid(WinBuiltinUsersSid, nullptr, usersSidBuf, &sidSize) != FALSE);
    PSID clientSid = reinterpret_cast<PSID>(usersSidBuf);

    const auto findAccessMask = [](const SECURITY_ATTRIBUTES& sa, PSID targetSid, ACCESS_MASK& outMask) -> bool {
        BOOL daclPresent = FALSE;
        BOOL daclDefaulted = FALSE;
        PACL dacl = nullptr;
        if (!GetSecurityDescriptorDacl(sa.lpSecurityDescriptor, &daclPresent, &dacl, &daclDefaulted) ||
            !daclPresent || dacl == nullptr) {
            return false;
        }
        ACL_SIZE_INFORMATION info{};
        if (!GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation)) {
            return false;
        }
        for (DWORD i = 0; i < info.AceCount; ++i) {
            LPVOID acePtr = nullptr;
            if (!GetAce(dacl, i, &acePtr)) continue;
            const auto* header = static_cast<const ACE_HEADER*>(acePtr);
            if (header->AceType == ACCESS_ALLOWED_ACE_TYPE) {
                const auto* allowed = static_cast<const ACCESS_ALLOWED_ACE*>(acePtr);
                PSID aceSid = reinterpret_cast<PSID>(const_cast<DWORD*>(&allowed->SidStart));
                if (EqualSid(aceSid, targetSid)) {
                    outMask = allowed->Mask;
                    return true;
                }
            }
        }
        return false;
    };

    // 1) SCM service descriptor: client gets query-only (SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG),
    //    NEVER SERVICE_START, SERVICE_STOP, SERVICE_CHANGE_CONFIG, WRITE_DAC, WRITE_OWNER.
    const auto scmSd = ffsetup::BuildServiceObjectSecurityDescriptor(clientSid);
    FF_REQUIRE_TRUE(scmSd.has_value());
    ACCESS_MASK scmMask = 0;
    FF_REQUIRE_TRUE(findAccessMask(scmSd->attributes, clientSid, scmMask));
    FF_EXPECT_EQ(scmMask & (SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG),
                 ACCESS_MASK{SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG});
    FF_EXPECT_EQ(scmMask & (SERVICE_START | SERVICE_STOP | SERVICE_CHANGE_CONFIG | WRITE_DAC | WRITE_OWNER),
                 ACCESS_MASK{0});

    // 2) Privileged pipe descriptor: client MUST NOT receive FILE_CREATE_PIPE_INSTANCE (FILE_APPEND_DATA).
    const auto pipeSd = ffsetup::BuildPipeSecurityDescriptor(clientSid);
    FF_REQUIRE_TRUE(pipeSd.has_value());
    ACCESS_MASK pipeMask = 0;
    FF_REQUIRE_TRUE(findAccessMask(pipeSd->attributes, clientSid, pipeMask));
    FF_EXPECT_EQ(pipeMask & FILE_CREATE_PIPE_INSTANCE, ACCESS_MASK{0});
    FF_EXPECT_EQ(pipeMask & (WRITE_DAC | WRITE_OWNER), ACCESS_MASK{0});
}

} // namespace

FF_TEST_MAIN("tier1:security-lifecycle")
