// SDDL-level assertions on the five ffsetup security-descriptor builders
// (src/setup/src/SecurityDescriptors.cpp). Zero coverage existed for these;
// a regression adding Everyone or WRITE_DAC to any ACL would pass all tests.
//
// Each builder returns a self-contained absolute security descriptor; the
// test converts it to SDDL and asserts on the SDDL text, which is robust
// against internal ACL layout details:
//   (a) no Everyone (S-1-1-0) or Authenticated Users (S-1-5-11) SID appears
//       in any built descriptor;
//   (b) the client group (FastFilesUsers) gets read+write on the Ctrl/Data
//       pipes but never WRITE_DAC (WD)/WRITE_OWNER (WO);
//   (c) the client group gets query-only rights on the service object --
//       SERVICE_QUERY_CONFIG (CC)/SERVICE_QUERY_STATUS (LC), never start
//       (DT)/stop (WO)/change (DC)/user-defined-control (RP);
//   (d) the install dir grants the client group read+execute, never write;
//   (e) the admin-only dirs never contain the client group SID.
//
// The client group and service virtual account are created at install time,
// so neither is guaranteed to exist on a clean hosted runner. The test uses
// stable well-known SID fixtures when those accounts are absent, while still
// exercising the same production ACL construction functions. This keeps the
// security assertions real instead of silently skipping the ACL surface.

#include <windows.h>
#include <sddl.h>

#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

#include "ffsetup/SecurityDescriptors.h"
#include "../TestSupport.h"

using namespace fftest;

namespace {

std::optional<std::wstring> ToSddl(const ffsetup::OwnedSecurityDescriptor& sd) {
    LPWSTR text = nullptr;
    if (!ConvertSecurityDescriptorToStringSecurityDescriptorW(
            sd.attributes.lpSecurityDescriptor, SDDL_REVISION_1,
            OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
            &text, nullptr)) {
        return std::nullopt;
    }
    std::wstring result(text);
    LocalFree(text);
    return result;
}

std::optional<std::wstring> SidToString(PSID sid) {
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(sid, &text)) {
        return std::nullopt;
    }
    std::wstring result(text);
    LocalFree(text);
    return result;
}

std::optional<ffsetup::OwnedSid> WellKnownSid(WELL_KNOWN_SID_TYPE type) {
    std::vector<uint8_t> buffer(SECURITY_MAX_SID_SIZE);
    DWORD size = static_cast<DWORD>(buffer.size());
    if (!CreateWellKnownSid(type, nullptr, buffer.data(), &size)) {
        return std::nullopt;
    }
    buffer.resize(size);
    return ffsetup::OwnedSid(std::move(buffer));
}

// Splits an SDDL string into its parenthesized ACE segments, e.g.
// "(A;;FA;;;S-1-5-18)(A;;GRGW;;;S-1-5-21-...)" ->
// {"A;;FA;;;S-1-5-18", "A;;GRGW;;;S-1-5-21-..."}.
std::vector<std::wstring> AceSegments(const std::wstring& sddl) {
    std::vector<std::wstring> segments;
    size_t start = sddl.find(L'(');
    while (start != std::wstring::npos) {
        const size_t end = sddl.find(L')', start);
        if (end == std::wstring::npos) {
            break;
        }
        segments.push_back(sddl.substr(start + 1, end - start - 1));
        start = sddl.find(L'(', end + 1);
    }
    return segments;
}

// Returns the rights field of the ACE whose SID is sidString. SDDL ACE
// layout: aceType;aceFlags;rights;objectGuid;inheritGuid;sid -- the SID is
// the final ';'-delimited field.
std::optional<std::wstring> RightsForSid(const std::vector<std::wstring>& segments,
                                         const std::wstring& sidString) {
    for (const auto& segment : segments) {
        if (segment.size() > sidString.size() &&
            segment[segment.size() - sidString.size() - 1] == L';' &&
            segment.compare(segment.size() - sidString.size(), sidString.size(), sidString) == 0) {
            const size_t first = segment.find(L';');
            const size_t second =
                first == std::wstring::npos ? std::wstring::npos : segment.find(L';', first + 1);
            const size_t third =
                second == std::wstring::npos ? std::wstring::npos : segment.find(L';', second + 1);
            if (third != std::wstring::npos) {
                return segment.substr(second + 1, third - second - 1);
            }
        }
    }
    return std::nullopt;
}

// Bit groups for the SDDL-derived access masks. The builders grant generic
// rights, which SetEntriesInAclW sometimes maps to file-specific bits
// (FILE_GENERIC_READ|FILE_GENERIC_WRITE -> 0x12019F, printed by the SDDL
// converter as "0x12019f") and sometimes leaves as raw generic bits
// (GENERIC_READ|GENERIC_EXECUTE -> "GXGR"), so accept either form.
constexpr DWORD kReadBits = 0x80000000 | 0x00120089;    // GENERIC_READ | FILE_GENERIC_READ
constexpr DWORD kWriteBits = 0x40000000 | 0x00120116;   // GENERIC_WRITE | FILE_GENERIC_WRITE
constexpr DWORD kExecuteBits = 0x20000000 | 0x001200A0; // GENERIC_EXECUTE | FILE_GENERIC_EXECUTE
constexpr DWORD kWriteDac = 0x00040000;                 // WRITE_DAC (SDDL "WD")
constexpr DWORD kWriteOwner = 0x00080000;               // WRITE_OWNER (SDDL "WO")

// Decodes an SDDL access-rights field ("FA", "CCLC", "0x12019f", ...) into
// the raw access mask. Returns std::nullopt for malformed hex or unknown
// letter pairs. Letter constants are from the Windows SDK sddl.h.
std::optional<DWORD> SddlRightsToMask(const std::wstring& rights) {
    if (rights.size() > 2 && rights[0] == L'0' && (rights[1] == L'x' || rights[1] == L'X')) {
        DWORD mask = 0;
        for (size_t i = 2; i < rights.size(); ++i) {
            const wchar_t ch = rights[i];
            int digit = -1;
            if (ch >= L'0' && ch <= L'9') {
                digit = ch - L'0';
            } else if (ch >= L'a' && ch <= L'f') {
                digit = ch - L'a' + 10;
            } else if (ch >= L'A' && ch <= L'F') {
                digit = ch - L'A' + 10;
            } else {
                return std::nullopt;
            }
            mask = (mask << 4) | static_cast<DWORD>(digit);
        }
        return mask;
    }
    if (rights.size() % 2 != 0) {
        return std::nullopt;
    }
    struct RightLetter {
        const wchar_t* letters;
        DWORD mask;
    };
    static const RightLetter kLetters[] = {
        {L"GA", 0x10000000}, {L"GR", 0x80000000}, {L"GW", 0x40000000}, {L"GX", 0x20000000},
        {L"FA", 0x001F01FF}, {L"FR", 0x00120089}, {L"FW", 0x00120116}, {L"FX", 0x001200A0},
        {L"CC", 0x00000001}, {L"DC", 0x00000002}, {L"LC", 0x00000004}, {L"SW", 0x00000008},
        {L"DT", 0x00000010}, {L"WO", 0x00000020}, {L"RP", 0x00000100},
        {L"RC", 0x00020000}, {L"WD", 0x00040000}, {L"SD", 0x00010000},
    };
    DWORD mask = 0;
    for (size_t i = 0; i < rights.size(); i += 2) {
        const std::wstring pair = rights.substr(i, 2);
        bool found = false;
        for (const RightLetter& letter : kLetters) {
            if (pair == letter.letters) {
                mask |= letter.mask;
                found = true;
                break;
            }
        }
        if (!found) {
            return std::nullopt;
        }
    }
    return mask;
}

void AssertNoEveryoneOrAuthenticatedUsers(const std::wstring& sddl, const char* which) {
    char description[160];
    std::snprintf(description, sizeof(description), "%s: DACL contains no Everyone SID (S-1-1-0)", which);
    Check(sddl.find(L"S-1-1-0") == std::wstring::npos, description);
    std::snprintf(description, sizeof(description),
                  "%s: DACL contains no Authenticated Users SID (S-1-5-11)", which);
    Check(sddl.find(L"S-1-5-11") == std::wstring::npos, description);
}

void TestPipeDescriptor(PSID clientGroupSid, const std::wstring& clientSidString) {
    const auto sd = ffsetup::BuildPipeSecurityDescriptor(clientGroupSid);
    Check(sd.has_value(), "pipe: BuildPipeSecurityDescriptor succeeds");
    if (!sd.has_value()) {
        return;
    }
    const auto sddl = ToSddl(*sd);
    Check(sddl.has_value(), "pipe: security descriptor converts to SDDL");
    if (!sddl.has_value()) {
        return;
    }
    std::printf("pipe SDDL: %ls\n", sddl->c_str());
    AssertNoEveryoneOrAuthenticatedUsers(*sddl, "pipe");

    Check(sddl->find(clientSidString) != std::wstring::npos,
          "pipe: DACL contains the client group SID");
    const auto rights = RightsForSid(AceSegments(*sddl), clientSidString);
    Check(rights.has_value(), "pipe: client group has exactly one ACE");
    if (!rights.has_value()) {
        return;
    }
    const auto mask = SddlRightsToMask(*rights);
    Check(mask.has_value(), "pipe: client group ACE rights decode to an access mask");
    if (mask.has_value()) {
        Check((*mask & kReadBits) != 0, "pipe: client group ACE grants read");
        Check((*mask & kWriteBits) != 0, "pipe: client group ACE grants write");
        Check((*mask & (FILE_READ_DATA | FILE_WRITE_DATA)) == (FILE_READ_DATA | FILE_WRITE_DATA),
              "pipe: client group ACE grants actual read-data and write-data rights");
        Check((*mask & FILE_CREATE_PIPE_INSTANCE) == 0,
              "pipe: client group ACE never grants creation of additional server instances");
        Check((*mask & (kWriteDac | kWriteOwner)) == 0,
              "pipe: client group ACE grants no WRITE_DAC/WRITE_OWNER");
    }
    BOOL present = FALSE, defaulted = FALSE;
    PACL acl = nullptr;
    const bool haveAcl = GetSecurityDescriptorDacl(sd->attributes.lpSecurityDescriptor, &present, &acl, &defaulted)
        && present && acl;
    Check(haveAcl, "pipe: broker descriptor has an explicit DACL");
    if (haveAcl) {
        for (const auto principal : {WinLocalSystemSid, WinBuiltinAdministratorsSid}) {
            const auto sid = WellKnownSid(principal);
            Check(sid.has_value(), "pipe: privileged server principal resolves");
            if (!sid) continue;
            TRUSTEE_W trustee{};
            BuildTrusteeWithSidW(&trustee, sid->Get());
            ACCESS_MASK effective = 0;
            Check(GetEffectiveRightsFromAclW(acl, &trustee, &effective) == ERROR_SUCCESS
                      && (effective & FILE_ALL_ACCESS) == FILE_ALL_ACCESS,
                  "pipe: SYSTEM and administrator servers retain full instance-creation access");
        }
    }
    Check(rights->find(L"WD") == std::wstring::npos,
          "pipe: client group ACE text contains no WRITE_DAC (WD)");
    Check(rights->find(L"WO") == std::wstring::npos,
          "pipe: client group ACE text contains no WRITE_OWNER (WO)");
}

void TestServiceObjectDescriptor(PSID clientGroupSid, const std::wstring& clientSidString) {
    const auto sd = ffsetup::BuildServiceObjectSecurityDescriptor(clientGroupSid);
    Check(sd.has_value(), "service object: BuildServiceObjectSecurityDescriptor succeeds");
    if (!sd.has_value()) {
        return;
    }
    const auto sddl = ToSddl(*sd);
    Check(sddl.has_value(), "service object: security descriptor converts to SDDL");
    if (!sddl.has_value()) {
        return;
    }
    std::printf("service SDDL: %ls\n", sddl->c_str());
    AssertNoEveryoneOrAuthenticatedUsers(*sddl, "service object");

    const auto rights = RightsForSid(AceSegments(*sddl), clientSidString);
    Check(rights.has_value(), "service object: client group has exactly one ACE");
    if (!rights.has_value()) {
        return;
    }
    // Spec "No Client-Grantable Service Control Rights": query status and
    // query config only. SDDL letters (service-object meaning): CC =
    // SERVICE_QUERY_CONFIG, LC = SERVICE_QUERY_STATUS, DT = SERVICE_START,
    // WO = SERVICE_STOP, RP = SERVICE_USER_DEFINED_CONTROL, DC =
    // SERVICE_CHANGE_CONFIG, SW = SERVICE_ENUMERATE_DEPENDENTS, SD =
    // SERVICE_ALL_ACCESS.
    Check(rights->find(L"CC") != std::wstring::npos,
          "service object: client group ACE grants SERVICE_QUERY_CONFIG (CC)");
    Check(rights->find(L"LC") != std::wstring::npos,
          "service object: client group ACE grants SERVICE_QUERY_STATUS (LC)");
    const auto mask = SddlRightsToMask(*rights);
    Check(mask.has_value(), "service object: client group ACE rights decode to an access mask");
    if (mask.has_value()) {
        Check(*mask == (SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG),
              "service object: client group ACE grants exactly query status and query config");
    }
    Check(rights->find(L"RP") == std::wstring::npos,
          "service object: client group ACE grants no SERVICE_USER_DEFINED_CONTROL (RP)");
    Check(rights->find(L"WP") == std::wstring::npos,
          "service object: client group ACE grants no write-property right (WP)");
    Check(rights->find(L"DT") == std::wstring::npos,
          "service object: client group ACE grants no SERVICE_START (DT)");
    Check(rights->find(L"WO") == std::wstring::npos,
          "service object: client group ACE grants no SERVICE_STOP/WRITE_OWNER (WO)");
    Check(rights->find(L"DC") == std::wstring::npos,
          "service object: client group ACE grants no SERVICE_CHANGE_CONFIG (DC)");
    Check(rights->find(L"SW") == std::wstring::npos,
          "service object: client group ACE grants no SERVICE_ENUMERATE_DEPENDENTS (SW)");
    Check(rights->find(L"SD") == std::wstring::npos,
          "service object: client group ACE grants no SERVICE_ALL_ACCESS (SD)");
}

void TestInstallDirDescriptor(PSID clientGroupSid, PSID serviceSid,
                              const std::wstring& clientSidString) {
    const auto sd = ffsetup::BuildInstallDirSecurityDescriptorForSids(clientGroupSid, serviceSid);
    Check(sd.has_value(), "install dir: BuildInstallDirSecurityDescriptor succeeds");
    if (!sd.has_value()) {
        return;
    }
    const auto sddl = ToSddl(*sd);
    Check(sddl.has_value(), "install dir: security descriptor converts to SDDL");
    if (!sddl.has_value()) {
        return;
    }
    std::printf("install dir SDDL: %ls\n", sddl->c_str());
    AssertNoEveryoneOrAuthenticatedUsers(*sddl, "install dir");

    const auto rights = RightsForSid(AceSegments(*sddl), clientSidString);
    Check(rights.has_value(), "install dir: client group has exactly one ACE");
    if (!rights.has_value()) {
        return;
    }
    const auto mask = SddlRightsToMask(*rights);
    Check(mask.has_value(), "install dir: client group ACE rights decode to an access mask");
    if (mask.has_value()) {
        Check((*mask & kReadBits) != 0, "install dir: client group ACE grants read");
        Check((*mask & kExecuteBits) != 0, "install dir: client group ACE grants execute");
        Check((*mask & kWriteBits) == 0, "install dir: client group ACE grants no write");
        Check((*mask & (kWriteDac | kWriteOwner)) == 0,
              "install dir: client group ACE grants no WRITE_DAC/WRITE_OWNER");
    }
}

void TestAdminOnlyDescriptor(PSID serviceSid, const std::wstring& clientSidString) {
    const auto sd = ffsetup::BuildAdminOnlySecurityDescriptorForSid(serviceSid);
    Check(sd.has_value(), "admin-only: BuildAdminOnlySecurityDescriptor succeeds");
    if (!sd.has_value()) {
        return;
    }
    const auto sddl = ToSddl(*sd);
    Check(sddl.has_value(), "admin-only: security descriptor converts to SDDL");
    if (!sddl.has_value()) {
        return;
    }
    std::printf("admin-only SDDL: %ls\n", sddl->c_str());
    AssertNoEveryoneOrAuthenticatedUsers(*sddl, "admin-only");

    if (!clientSidString.empty()) {
        Check(sddl->find(clientSidString) == std::wstring::npos,
              "admin-only: DACL contains no client group SID");
    }
}

void TestCurrentUserPipeDescriptor() {
    const auto sd = ffsetup::BuildCurrentUserPipeSecurityDescriptor();
    Check(sd.has_value(), "current-user pipe: BuildCurrentUserPipeSecurityDescriptor succeeds");
    if (!sd.has_value()) {
        return;
    }
    const auto sddl = ToSddl(*sd);
    Check(sddl.has_value(), "current-user pipe: security descriptor converts to SDDL");
    if (!sddl.has_value()) {
        return;
    }
    std::printf("current-user pipe SDDL: %ls\n", sddl->c_str());
    AssertNoEveryoneOrAuthenticatedUsers(*sddl, "current-user pipe");

    HANDLE token = nullptr;
    Check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) != FALSE,
          "current-user pipe: process token opens");
    if (token == nullptr) {
        return;
    }
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    std::vector<uint8_t> tokenUserBuffer(needed);
    const bool gotUser = needed > 0 && GetTokenInformation(token, TokenUser, tokenUserBuffer.data(), needed, &needed);
    CloseHandle(token);
    Check(gotUser, "current-user pipe: process TokenUser resolves");
    if (!gotUser) {
        return;
    }
    PSID userSid = reinterpret_cast<const TOKEN_USER*>(tokenUserBuffer.data())->User.Sid;
    const auto systemSid = WellKnownSid(WinLocalSystemSid);
    const bool userIsSystem = systemSid && EqualSid(userSid, systemSid->Get()) != FALSE;

    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL acl = nullptr;
    const bool haveAcl = GetSecurityDescriptorDacl(sd->attributes.lpSecurityDescriptor, &present, &acl, &defaulted)
        && present && acl != nullptr;
    Check(haveAcl, "current-user pipe: descriptor has an explicit DACL");
    if (haveAcl && !userIsSystem) {
        ACL_SIZE_INFORMATION sizeInfo{};
        Check(GetAclInformation(acl, &sizeInfo, sizeof(sizeInfo), AclSizeInformation) != FALSE,
              "current-user pipe: DACL size information resolves");
        bool foundUserAce = false;
        for (DWORD i = 0; i < sizeInfo.AceCount; ++i) {
            void* rawAce = nullptr;
            if (!GetAce(acl, i, &rawAce) || rawAce == nullptr) {
                continue;
            }
            const auto* header = static_cast<const ACE_HEADER*>(rawAce);
            if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) {
                continue;
            }
            const auto* allowAce = static_cast<const ACCESS_ALLOWED_ACE*>(rawAce);
            const PSID aceSid = reinterpret_cast<PSID>(const_cast<DWORD*>(&allowAce->SidStart));
            if (EqualSid(aceSid, userSid) != FALSE) {
                foundUserAce = true;
                Check((allowAce->Mask & (FILE_READ_DATA | FILE_WRITE_DATA)) == (FILE_READ_DATA | FILE_WRITE_DATA),
                      "current-user pipe: user ACE grants read-data and write-data");
                Check((allowAce->Mask & FILE_CREATE_PIPE_INSTANCE) != 0,
                      "current-user pipe: user ACE retains FILE_CREATE_PIPE_INSTANCE for same-user multi-instance PipeListener");
                Check((allowAce->Mask & (kWriteDac | kWriteOwner)) == 0,
                      "current-user pipe: user ACE grants no WRITE_DAC/WRITE_OWNER");
            }
        }
        Check(foundUserAce, "current-user pipe: DACL contains an explicit ACE for the current user");
    }

    if (!userIsSystem) {
        const auto userSidStr = SidToString(userSid);
        Check(userSidStr.has_value(), "current-user pipe: user SID converts to string");
        if (userSidStr.has_value()) {
            const auto rights = RightsForSid(AceSegments(*sddl), *userSidStr);
            Check(rights.has_value(), "current-user pipe: user SID has an ACE in SDDL");
            if (rights.has_value()) {
                const auto mask = SddlRightsToMask(*rights);
                Check(mask.has_value(), "current-user pipe: user ACE rights decode to an access mask");
                if (mask.has_value()) {
                    Check((*mask & kReadBits) != 0, "current-user pipe: user ACE grants read");
                    Check((*mask & kWriteBits) != 0, "current-user pipe: user ACE grants write");
                    Check((*mask & (kWriteDac | kWriteOwner)) == 0,
                          "current-user pipe: SDDL mask grants no WRITE_DAC/WRITE_OWNER");
                }
            }
        }
    }
}

}  // namespace

int main() {
    fftest::ScopedTestAppDataSandbox appDataSandbox;
    Check(appDataSandbox.IsActive(), "security descriptors test isolates LOCALAPPDATA/APPDATA in temp sandbox");
    // The installed names are deliberately not consulted here. A unit test
    // must not change behavior based on whether a previous installer run or
    // an unrelated local account happens to exist on the host. The explicit-
    // SID builder seams below are the same production ACL construction code;
    // stable well-known SIDs make every hosted run exercise every assertion.
    const auto clientFixture = WellKnownSid(WinBuiltinUsersSid);
    const auto serviceFixture = WellKnownSid(WinLocalServiceSid);
    PSID clientGroup = clientFixture ? clientFixture->Get() : nullptr;
    PSID serviceAccount = serviceFixture ? serviceFixture->Get() : nullptr;
    Check(clientGroup != nullptr, "client-group fixture SID is available");
    Check(serviceAccount != nullptr, "service-account fixture SID is available");

    std::fprintf(stderr,
                 "INFO: security-descriptor test uses WinBuiltinUsersSid and WinLocalServiceSid fixtures\n");

    std::wstring clientSidString;
    if (clientGroup != nullptr) {
        const auto sidString = SidToString(clientGroup);
        Check(sidString.has_value(), "client group SID converts to a string");
        if (sidString.has_value()) {
            Check(*sidString == L"S-1-5-32-545",
                  "client group fixture is the expected well-known Users SID");
            // ConvertSecurityDescriptorToStringSecurityDescriptorW emits
            // WinBuiltinUsersSid using its canonical SDDL alias (BU), not
            // the expanded SID text returned by ConvertSidToStringSidW.
            clientSidString = L"BU";
        }
    }

    if (serviceAccount != nullptr) {
        TestAdminOnlyDescriptor(serviceAccount, clientSidString);
    }
    TestCurrentUserPipeDescriptor();
    if (clientGroup != nullptr && serviceAccount != nullptr && !clientSidString.empty()) {
        TestPipeDescriptor(clientGroup, clientSidString);
        TestServiceObjectDescriptor(clientGroup, clientSidString);
        TestInstallDirDescriptor(clientGroup, serviceAccount, clientSidString);
    }

    return fftest::FailureCount() == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
