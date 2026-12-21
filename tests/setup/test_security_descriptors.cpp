// SDDL- and binary-DACL-level assertions on the ffsetup security-descriptor
// builders (src/setup/src/SecurityDescriptors.cpp).
//
// Each builder returns a self-contained absolute security descriptor; the
// test converts it to SDDL, resolves every ACE SID through ConvertStringSidToSidW
// + EqualSid (handling canonical SDDL aliases such as BU, SY, WD, AU, and LA),
// and cross-checks binary DACL entries:
//   (a) no Everyone (S-1-1-0 / WD) or Authenticated Users (S-1-5-11 / AU) SID
//       appears in any built descriptor (both SDDL and binary DACL);
//   (b) the client group (FastFilesUsers) gets read+write on the Ctrl/Data
//       pipes but never FILE_CREATE_PIPE_INSTANCE, WRITE_DAC (WD), or WRITE_OWNER (WO);
//   (c) the client group gets query-only rights on the service object --
//       SERVICE_QUERY_CONFIG (CC)/SERVICE_QUERY_STATUS (LC), never start
//       (DT)/stop (WO)/change (DC)/user-defined-control (RP);
//   (d) the install dir grants the client group read+execute, never write;
//   (e) the admin-only dirs never contain the client group SID;
//   (f) the current-user pipe DACL allow-lists strictly SYSTEM and the current user.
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
#include <utility>
#include <vector>

#include "ffsetup/SecurityDescriptors.h"
#include "../TestSupport.h"

using namespace fftest;

namespace {

struct LocalSid {
    PSID sid = nullptr;

    LocalSid() = default;
    explicit LocalSid(PSID value) noexcept : sid(value) {}
    LocalSid(const LocalSid&) = delete;
    LocalSid& operator=(const LocalSid&) = delete;
    LocalSid(LocalSid&& other) noexcept : sid(std::exchange(other.sid, nullptr)) {}
    LocalSid& operator=(LocalSid&& other) noexcept {
        if (this != &other) {
            if (sid != nullptr) {
                LocalFree(sid);
            }
            sid = std::exchange(other.sid, nullptr);
        }
        return *this;
    }
    ~LocalSid() {
        if (sid != nullptr) {
            LocalFree(sid);
        }
    }
};

std::optional<LocalSid> ParseSddlSid(const std::wstring& sidToken) {
    if (sidToken.empty()) {
        return std::nullopt;
    }
    PSID rawSid = nullptr;
    if (!ConvertStringSidToSidW(sidToken.c_str(), &rawSid) || rawSid == nullptr) {
        return std::nullopt;
    }
    return LocalSid(rawSid);
}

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
// Any unclosed '(' appends an empty sentinel segment so downstream parsing
// fails closed.
std::vector<std::wstring> AceSegments(const std::wstring& sddl) {
    std::vector<std::wstring> segments;
    size_t start = sddl.find(L'(');
    while (start != std::wstring::npos) {
        const size_t end = sddl.find(L')', start);
        if (end == std::wstring::npos) {
            segments.emplace_back();
            break;
        }
        segments.push_back(sddl.substr(start + 1, end - start - 1));
        start = sddl.find(L'(', end + 1);
    }
    return segments;
}

struct ParsedSddlAce {
    std::wstring rights;
    LocalSid sid;
};

// Parses a standard 6-field SDDL ACE segment:
//   aceType;aceFlags;rights;objectGuid;inheritGuid;sid
// Resolves the final SID token (alias or S-1-...) through ConvertStringSidToSidW,
// rejecting malformed segments or unparseable SID tokens.
std::optional<ParsedSddlAce> ParseSddlAceSegment(const std::wstring& segment) {
    std::vector<std::wstring> fields;
    fields.reserve(6);
    size_t pos = 0;
    while (true) {
        const size_t next = segment.find(L';', pos);
        if (next == std::wstring::npos) {
            fields.push_back(segment.substr(pos));
            break;
        }
        fields.push_back(segment.substr(pos, next - pos));
        pos = next + 1;
    }
    if (fields.size() != 6 || fields[0].empty() || fields[2].empty() || fields[5].empty()) {
        return std::nullopt;
    }
    auto parsedSid = ParseSddlSid(fields[5]);
    if (!parsedSid.has_value()) {
        return std::nullopt;
    }
    ParsedSddlAce ace{};
    ace.rights = std::move(fields[2]);
    ace.sid = std::move(*parsedSid);
    return ace;
}

// Counts ACE segments matching expectedSid via EqualSid. Returns std::nullopt
// if expectedSid is null or any ACE segment fails SID parsing.
std::optional<size_t> CountAcesForSid(const std::vector<std::wstring>& segments, PSID expectedSid) {
    if (expectedSid == nullptr) {
        return std::nullopt;
    }
    size_t matchCount = 0;
    for (const auto& segment : segments) {
        const auto parsed = ParseSddlAceSegment(segment);
        if (!parsed.has_value()) {
            return std::nullopt;
        }
        if (EqualSid(parsed->sid.sid, expectedSid) != FALSE) {
            ++matchCount;
        }
    }
    return matchCount;
}

// Returns the rights field of the unique ACE whose parsed SID matches
// expectedSid via EqualSid. Rejects missing matches (matchCount == 0),
// duplicate ACEs (matchCount > 1), and any segment with an unparseable SID.
std::optional<std::wstring> RightsForSid(const std::vector<std::wstring>& segments,
                                         PSID expectedSid,
                                         size_t* outMatchCount = nullptr) {
    if (outMatchCount != nullptr) {
        *outMatchCount = 0;
    }
    if (expectedSid == nullptr) {
        return std::nullopt;
    }
    std::optional<std::wstring> matchedRights;
    size_t matchCount = 0;
    for (const auto& segment : segments) {
        const auto parsed = ParseSddlAceSegment(segment);
        if (!parsed.has_value()) {
            return std::nullopt;
        }
        if (EqualSid(parsed->sid.sid, expectedSid) != FALSE) {
            ++matchCount;
            matchedRights = parsed->rights;
        }
    }
    if (outMatchCount != nullptr) {
        *outMatchCount = matchCount;
    }
    if (matchCount != 1) {
        return std::nullopt;
    }
    return matchedRights;
}

struct ForbiddenPrincipalCheck {
    bool allSegmentsParsed = false;
    bool hasEveryone = false;
    bool hasAuthenticatedUsers = false;
};

ForbiddenPrincipalCheck CheckSddlForForbiddenPrincipals(const std::wstring& sddl) {
    ForbiddenPrincipalCheck result{};
    const auto worldSid = WellKnownSid(WinWorldSid);
    const auto authUsersSid = WellKnownSid(WinAuthenticatedUserSid);
    if (!worldSid.has_value() || !authUsersSid.has_value()) {
        return result;
    }
    const auto segments = AceSegments(sddl);
    if (segments.empty()) {
        return result;
    }
    for (const auto& segment : segments) {
        const auto parsed = ParseSddlAceSegment(segment);
        if (!parsed.has_value()) {
            return result;
        }
        if (EqualSid(parsed->sid.sid, worldSid->Get()) != FALSE) {
            result.hasEveryone = true;
        }
        if (EqualSid(parsed->sid.sid, authUsersSid->Get()) != FALSE) {
            result.hasAuthenticatedUsers = true;
        }
    }
    result.allSegmentsParsed = true;
    return result;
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

void AssertNoEveryoneOrAuthenticatedUsers(const ffsetup::OwnedSecurityDescriptor& sd,
                                          const std::wstring& sddl,
                                          const char* which) {
    char description[192];
    const auto sddlCheck = CheckSddlForForbiddenPrincipals(sddl);
    std::snprintf(description, sizeof(description),
                  "%s: every SDDL ACE SID parses cleanly via ConvertStringSidToSidW", which);
    Check(sddlCheck.allSegmentsParsed, description);
    std::snprintf(description, sizeof(description),
                  "%s: SDDL DACL contains no Everyone SID (S-1-1-0 / WD)", which);
    Check(sddlCheck.allSegmentsParsed && !sddlCheck.hasEveryone, description);
    std::snprintf(description, sizeof(description),
                  "%s: SDDL DACL contains no Authenticated Users SID (S-1-5-11 / AU)", which);
    Check(sddlCheck.allSegmentsParsed && !sddlCheck.hasAuthenticatedUsers, description);

    const auto worldSid = WellKnownSid(WinWorldSid);
    const auto authUsersSid = WellKnownSid(WinAuthenticatedUserSid);
    std::snprintf(description, sizeof(description),
                  "%s: well-known Everyone and Authenticated Users SIDs resolve", which);
    Check(worldSid.has_value() && authUsersSid.has_value(), description);
    if (!worldSid.has_value() || !authUsersSid.has_value()) {
        return;
    }

    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL acl = nullptr;
    const bool haveAcl = GetSecurityDescriptorDacl(
        sd.attributes.lpSecurityDescriptor, &present, &acl, &defaulted) && present && acl != nullptr;
    std::snprintf(description, sizeof(description),
                  "%s: binary security descriptor has an explicit DACL", which);
    Check(haveAcl, description);
    if (!haveAcl) {
        return;
    }
    ACL_SIZE_INFORMATION sizeInfo{};
    const bool haveSize = GetAclInformation(acl, &sizeInfo, sizeof(sizeInfo), AclSizeInformation) != FALSE;
    std::snprintf(description, sizeof(description),
                  "%s: binary DACL size information resolves", which);
    Check(haveSize, description);
    if (!haveSize) {
        return;
    }
    bool binaryHasEveryone = false;
    bool binaryHasAuthUsers = false;
    bool allBinaryAcesRecognized = true;
    for (DWORD i = 0; i < sizeInfo.AceCount; ++i) {
        void* rawAce = nullptr;
        if (!GetAce(acl, i, &rawAce) || rawAce == nullptr) {
            allBinaryAcesRecognized = false;
            continue;
        }
        const auto* header = static_cast<const ACE_HEADER*>(rawAce);
        PSID aceSid = nullptr;
        if (header->AceType == ACCESS_ALLOWED_ACE_TYPE) {
            const auto* allowAce = static_cast<const ACCESS_ALLOWED_ACE*>(rawAce);
            aceSid = reinterpret_cast<PSID>(const_cast<DWORD*>(&allowAce->SidStart));
        } else if (header->AceType == ACCESS_DENIED_ACE_TYPE) {
            const auto* denyAce = static_cast<const ACCESS_DENIED_ACE*>(rawAce);
            aceSid = reinterpret_cast<PSID>(const_cast<DWORD*>(&denyAce->SidStart));
        } else {
            allBinaryAcesRecognized = false;
            continue;
        }
        if (EqualSid(aceSid, worldSid->Get()) != FALSE) {
            binaryHasEveryone = true;
        }
        if (EqualSid(aceSid, authUsersSid->Get()) != FALSE) {
            binaryHasAuthUsers = true;
        }
    }
    std::snprintf(description, sizeof(description),
                  "%s: binary DACL ACEs all inspect cleanly", which);
    Check(allBinaryAcesRecognized, description);
    std::snprintf(description, sizeof(description),
                  "%s: binary DACL contains no Everyone SID (S-1-1-0)", which);
    Check(!binaryHasEveryone, description);
    std::snprintf(description, sizeof(description),
                  "%s: binary DACL contains no Authenticated Users SID (S-1-5-11)", which);
    Check(!binaryHasAuthUsers, description);
}

void TestPipeDescriptor(PSID clientGroupSid) {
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
    AssertNoEveryoneOrAuthenticatedUsers(*sd, *sddl, "pipe");

    const auto segments = AceSegments(*sddl);
    size_t matchCount = 0;
    const auto rights = RightsForSid(segments, clientGroupSid, &matchCount);
    Check(rights.has_value() && matchCount == 1, "pipe: client group has exactly one ACE");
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

void TestServiceObjectDescriptor(PSID clientGroupSid) {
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
    AssertNoEveryoneOrAuthenticatedUsers(*sd, *sddl, "service object");

    size_t matchCount = 0;
    const auto rights = RightsForSid(AceSegments(*sddl), clientGroupSid, &matchCount);
    Check(rights.has_value() && matchCount == 1, "service object: client group has exactly one ACE");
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

void TestInstallDirDescriptor(PSID clientGroupSid, PSID serviceSid) {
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
    AssertNoEveryoneOrAuthenticatedUsers(*sd, *sddl, "install dir");

    size_t matchCount = 0;
    const auto rights = RightsForSid(AceSegments(*sddl), clientGroupSid, &matchCount);
    Check(rights.has_value() && matchCount == 1, "install dir: client group has exactly one ACE");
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

void TestAdminOnlyDescriptor(PSID serviceSid, PSID clientGroupSid) {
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
    AssertNoEveryoneOrAuthenticatedUsers(*sd, *sddl, "admin-only");

    if (clientGroupSid != nullptr) {
        const auto clientAceCount = CountAcesForSid(AceSegments(*sddl), clientGroupSid);
        Check(clientAceCount.has_value() && *clientAceCount == 0,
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
    AssertNoEveryoneOrAuthenticatedUsers(*sd, *sddl, "current-user pipe");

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
    Check(systemSid.has_value(), "current-user pipe: LocalSystem SID resolves");
    if (!systemSid.has_value()) {
        return;
    }
    const bool userIsSystem = EqualSid(userSid, systemSid->Get()) != FALSE;

    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL acl = nullptr;
    const bool haveAcl = GetSecurityDescriptorDacl(sd->attributes.lpSecurityDescriptor, &present, &acl, &defaulted)
        && present && acl != nullptr;
    Check(haveAcl, "current-user pipe: descriptor has an explicit DACL");
    if (haveAcl) {
        ACL_SIZE_INFORMATION sizeInfo{};
        Check(GetAclInformation(acl, &sizeInfo, sizeof(sizeInfo), AclSizeInformation) != FALSE,
              "current-user pipe: DACL size information resolves");
        const DWORD expectedAceCount = userIsSystem ? 1u : 2u;
        Check(sizeInfo.AceCount == expectedAceCount,
              "current-user pipe: DACL ACE count matches exact allow-list (SYSTEM + current user only)");
        bool foundSystemAce = false;
        bool foundUserAce = false;
        bool allAccessAllowedType = true;
        bool allAllowedPrincipals = true;
        for (DWORD i = 0; i < sizeInfo.AceCount; ++i) {
            void* rawAce = nullptr;
            if (!GetAce(acl, i, &rawAce) || rawAce == nullptr) {
                allAccessAllowedType = false;
                allAllowedPrincipals = false;
                continue;
            }
            const auto* header = static_cast<const ACE_HEADER*>(rawAce);
            if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) {
                allAccessAllowedType = false;
                continue;
            }
            const auto* allowAce = static_cast<const ACCESS_ALLOWED_ACE*>(rawAce);
            const PSID aceSid = reinterpret_cast<PSID>(const_cast<DWORD*>(&allowAce->SidStart));
            const bool isSystem = EqualSid(aceSid, systemSid->Get()) != FALSE;
            const bool isUser = EqualSid(aceSid, userSid) != FALSE;
            if (!isSystem && !isUser) {
                allAllowedPrincipals = false;
            }
            if (isSystem) {
                foundSystemAce = true;
                Check((allowAce->Mask & FILE_ALL_ACCESS) == FILE_ALL_ACCESS,
                      "current-user pipe: SYSTEM ACE retains FILE_ALL_ACCESS");
            }
            if (isUser && !userIsSystem) {
                foundUserAce = true;
                Check((allowAce->Mask & (FILE_READ_DATA | FILE_WRITE_DATA)) == (FILE_READ_DATA | FILE_WRITE_DATA),
                      "current-user pipe: user ACE grants read-data and write-data");
                Check((allowAce->Mask & FILE_CREATE_PIPE_INSTANCE) != 0,
                      "current-user pipe: user ACE retains FILE_CREATE_PIPE_INSTANCE for same-user multi-instance PipeListener");
                Check((allowAce->Mask & (kWriteDac | kWriteOwner)) == 0,
                      "current-user pipe: user ACE grants no WRITE_DAC/WRITE_OWNER");
            }
        }
        Check(allAccessAllowedType,
              "current-user pipe: every DACL ACE is an ACCESS_ALLOWED_ACE");
        Check(allAllowedPrincipals,
              "current-user pipe: every DACL ACE principal is strictly SYSTEM or the current user");
        Check(foundSystemAce,
              "current-user pipe: DACL contains an explicit ACE for SYSTEM");
        if (!userIsSystem) {
            Check(foundUserAce, "current-user pipe: DACL contains an explicit ACE for the current user");
        }
    }

    if (!userIsSystem) {
        size_t matchCount = 0;
        const auto rights = RightsForSid(AceSegments(*sddl), userSid, &matchCount);
        Check(rights.has_value() && matchCount == 1,
              "current-user pipe: user SID has exactly one ACE in SDDL");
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

void TestSddlAliasAndNegativeControls() {
    // Regression (a): hosted CI runneradmin (RID -500) is canonicalized by
    // ConvertSecurityDescriptorToStringSecurityDescriptorW to SDDL alias "LA"
    // rather than "S-1-5-21-...-500". SID-aware parsing must match "LA"
    // against the machine local-admin SID with matchCount == 1 and reject
    // duplicate ACEs (matchCount == 2) as well as unparseable SID tokens.
    const auto localAdminSid = ParseSddlSid(L"LA");
    Check(localAdminSid.has_value(),
          "sddl-regression: ConvertStringSidToSidW resolves LA alias to local-admin SID");
    if (localAdminSid.has_value()) {
        const auto localAdminSidStr = SidToString(localAdminSid->sid);
        Check(localAdminSidStr.has_value() && localAdminSidStr->ends_with(L"-500"),
              "sddl-regression: LA resolves to a RID -500 administrator SID");

        const std::wstring laSddl = L"D:(A;;FA;;;SY)(A;;0x12019f;;;LA)";
        size_t matchCount = 0;
        const auto rights = RightsForSid(AceSegments(laSddl), localAdminSid->sid, &matchCount);
        Check(rights.has_value() && *rights == L"0x12019f" && matchCount == 1,
              "sddl-regression: RightsForSid resolves LA alias to 0x12019f with matchCount == 1");

        const std::wstring duplicateAliasSddl = L"D:(A;;FA;;;SY)(A;;0x12019f;;;LA)(A;;0x12019f;;;LA)";
        size_t dupAliasCount = 0;
        const auto dupAliasRights = RightsForSid(
            AceSegments(duplicateAliasSddl), localAdminSid->sid, &dupAliasCount);
        Check(!dupAliasRights.has_value() && dupAliasCount == 2,
              "sddl-regression: RightsForSid rejects duplicate LA ACEs (matchCount == 2)");

        if (localAdminSidStr.has_value()) {
            const std::wstring duplicateMixedSddl =
                L"D:(A;;FA;;;SY)(A;;0x12019f;;;LA)(A;;0x12019f;;;" + *localAdminSidStr + L")";
            size_t dupMixedCount = 0;
            const auto dupMixedRights = RightsForSid(
                AceSegments(duplicateMixedSddl), localAdminSid->sid, &dupMixedCount);
            Check(!dupMixedRights.has_value() && dupMixedCount == 2,
                  "sddl-regression: RightsForSid rejects duplicate LA + numeric SID ACEs (matchCount == 2)");
        }

        const std::wstring badSidSddl = L"D:(A;;FA;;;SY)(A;;0x12019f;;;NOT_A_VALID_SID)";
        Check(!RightsForSid(AceSegments(badSidSddl), localAdminSid->sid).has_value(),
              "sddl-regression: RightsForSid fails closed on unparseable SID tokens");
        const auto badSidCheck = CheckSddlForForbiddenPrincipals(badSidSddl);
        Check(!badSidCheck.allSegmentsParsed,
              "sddl-regression: forbidden-principal check fails closed on unparseable SID tokens");
    }

    // Regression (b): negative controls proving Everyone (WD / S-1-1-0) and
    // Authenticated Users (AU / S-1-5-11) are reliably detected in SDDL form.
    const auto wdCheck = CheckSddlForForbiddenPrincipals(L"D:(A;;FA;;;SY)(A;;GR;;;WD)");
    Check(wdCheck.allSegmentsParsed && wdCheck.hasEveryone && !wdCheck.hasAuthenticatedUsers,
          "sddl-regression: negative control catches SDDL containing Everyone alias (WD)");

    const auto auCheck = CheckSddlForForbiddenPrincipals(L"D:(A;;FA;;;SY)(A;;GR;;;AU)");
    Check(auCheck.allSegmentsParsed && !auCheck.hasEveryone && auCheck.hasAuthenticatedUsers,
          "sddl-regression: negative control catches SDDL containing Authenticated Users alias (AU)");

    const auto numericCheck = CheckSddlForForbiddenPrincipals(
        L"D:(A;;FA;;;SY)(A;;GR;;;S-1-1-0)(A;;GR;;;S-1-5-11)");
    Check(numericCheck.allSegmentsParsed && numericCheck.hasEveryone && numericCheck.hasAuthenticatedUsers,
          "sddl-regression: negative control catches numeric S-1-1-0 and S-1-5-11 SIDs");

    const auto cleanCheck = CheckSddlForForbiddenPrincipals(L"D:(A;;FA;;;SY)(A;;0x12019f;;;LA)");
    Check(cleanCheck.allSegmentsParsed && !cleanCheck.hasEveryone && !cleanCheck.hasAuthenticatedUsers,
          "sddl-regression: clean SY+LA SDDL passes forbidden-principal check");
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

    if (clientGroup != nullptr) {
        const auto sidString = SidToString(clientGroup);
        Check(sidString.has_value() && *sidString == L"S-1-5-32-545",
              "client group fixture is the expected well-known Users SID");
    }

    TestSddlAliasAndNegativeControls();
    if (serviceAccount != nullptr) {
        TestAdminOnlyDescriptor(serviceAccount, clientGroup);
    }
    TestCurrentUserPipeDescriptor();
    if (clientGroup != nullptr && serviceAccount != nullptr) {
        TestPipeDescriptor(clientGroup);
        TestServiceObjectDescriptor(clientGroup);
        TestInstallDirDescriptor(clientGroup, serviceAccount);
    }

    return fftest::FailureCount() == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
