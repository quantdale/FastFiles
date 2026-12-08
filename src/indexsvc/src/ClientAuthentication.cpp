#include "ClientAuthentication.h"

#include <windows.h>
#include <securitybaseapi.h>

#include <iterator>

#include "ffsetup/AuthenticodeVerification.h"
#include "ffsetup/GroupSetup.h"
#include "ffsetup/Identifiers.h"
#include "ffsetup/PeerImageMatch.h"
#include "ffsetup/PinnedSignatures.h"

namespace ffindexsvc {

namespace {

std::optional<std::wstring> GetProcessImagePath(HANDLE processHandle) {
    wchar_t buffer[MAX_PATH * 4];
    DWORD size = static_cast<DWORD>(std::size(buffer));
    if (!QueryFullProcessImageNameW(processHandle, 0, buffer, &size)) {
        return std::nullopt;
    }
    return std::wstring(buffer, size);
}

HANDLE OpenImpersonatedClientProcess(HANDLE pipeHandle, ULONG clientPid) noexcept {
    // Impersonate the pipe client so the client process is queried under
    // that client's own token: its own process DACL always permits
    // PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE. This keeps the query
    // scoped to what the client itself may open regardless of the service
    // identity, then immediately revert (fail-fast if RevertToSelf fails so
    // a service thread never continues under an impersonated client token).
    if (!ImpersonateNamedPipeClient(pipeHandle)) {
        return nullptr;
    }
    HANDLE processHandle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, clientPid);
    if (!RevertToSelf()) {
        __fastfail(FAST_FAIL_FATAL_APP_EXIT);
    }
    return processHandle;
}

struct ScopedHandle {
    HANDLE handle = nullptr;
    ~ScopedHandle() {
        if (handle != nullptr) {
            CloseHandle(handle);
        }
    }
    HANDLE Release() noexcept {
        HANDLE out = handle;
        handle = nullptr;
        return out;
    }
};

struct ImpersonationGuard {
    bool active = false;
    ~ImpersonationGuard() {
        if (active && !RevertToSelf()) {
            __fastfail(FAST_FAIL_FATAL_APP_EXIT);
        }
    }
};

// Case-insensitive peer image-path check (design.md D4 "Symmetric Mutual
// Authentication"): ffsetup::IsExpectedInstalledBinary (PeerImageMatch.h)
// is the single implementation both the service and the engine call.
std::optional<std::vector<uint8_t>> GetImpersonatedClientUserSid(HANDLE pipeHandle) {
    if (!ImpersonateNamedPipeClient(pipeHandle)) {
        return std::nullopt;
    }
    ImpersonationGuard impersonation{true};

    std::optional<std::vector<uint8_t>> result;
    ScopedHandle threadToken{};
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &threadToken.handle)) {
        DWORD needed = 0;
        GetTokenInformation(threadToken.handle, TokenUser, nullptr, 0, &needed);
        if (needed > 0) {
            std::vector<uint8_t> tokenUserBuffer(needed);
            if (GetTokenInformation(threadToken.handle, TokenUser, tokenUserBuffer.data(), needed, &needed)) {
                const TOKEN_USER* tokenUser = reinterpret_cast<const TOKEN_USER*>(tokenUserBuffer.data());
                const DWORD sidLength = GetLengthSid(tokenUser->User.Sid);
                std::vector<uint8_t> sidCopy(sidLength);
                if (CopySid(sidLength, sidCopy.data(), tokenUser->User.Sid)) {
                    result = std::move(sidCopy);
                }
            }
        }
    }

    return result;
}

} // namespace

void CloseClientIdentity(ClientIdentity& identity) noexcept {
    if (identity.processHandle != nullptr) {
        CloseHandle(identity.processHandle);
        identity.processHandle = nullptr;
    }
    identity.userSidBuffer.clear();
}

std::optional<ClientIdentity> VerifyClientAtHandshake(
    HANDLE pipeHandle, const std::wstring& installDir,
    ffprotocol::HandshakeRejectReason& outRejectReasonIfFailed) noexcept {
    try {
    ULONG clientPid = 0;
    if (!GetNamedPipeClientProcessId(pipeHandle, &clientPid)) {
        outRejectReasonIfFailed = ffprotocol::HandshakeRejectReason::UnverifiedImagePath;
        return std::nullopt;
    }

    ScopedHandle processHandle{OpenImpersonatedClientProcess(pipeHandle, clientPid)};
    if (processHandle.handle == nullptr) {
        outRejectReasonIfFailed = ffprotocol::HandshakeRejectReason::UnverifiedImagePath;
        return std::nullopt;
    }

    auto imagePath = GetProcessImagePath(processHandle.handle);
    if (!imagePath || !ffsetup::IsExpectedInstalledBinary(*imagePath, installDir, ffsetup::kEngineExeName)) {
        outRejectReasonIfFailed = ffprotocol::HandshakeRejectReason::UnverifiedImagePath;
        return std::nullopt;
    }

    if (!ffsetup::VerifyPinnedSignature(*imagePath, ffsetup::kExpectedEngineSignatureThumbprint)) {
        outRejectReasonIfFailed = ffprotocol::HandshakeRejectReason::UnverifiedSignature;
        return std::nullopt;
    }

    auto userSid = GetImpersonatedClientUserSid(pipeHandle);
    if (!userSid || !ffsetup::IsUserInAuthorizedClientGroup(
        const_cast<PSID>(static_cast<const void*>(userSid->data())))) {
        outRejectReasonIfFailed = ffprotocol::HandshakeRejectReason::NotAuthorizedGroup;
        return std::nullopt;
    }

    ClientIdentity identity;
    identity.processHandle = processHandle.Release();
    identity.userSidBuffer = std::move(*userSid);
    return identity;
    } catch (...) {
        outRejectReasonIfFailed = ffprotocol::HandshakeRejectReason::UnverifiedImagePath;
        return std::nullopt;
    }
}

bool RevalidateClient(const ClientIdentity& identity, const std::wstring& installDir) noexcept {
    try {
    if (identity.processHandle == nullptr) {
        return false;
    }

    // Use WaitForSingleObject(0) == WAIT_TIMEOUT instead of GetExitCodeProcess ==
    // STILL_ACTIVE (259), which false-positives if a process exited with code 259.
    if (WaitForSingleObject(identity.processHandle, 0) != WAIT_TIMEOUT) {
        return false; // process exited; its handle/PID could even be reused by an unrelated process
    }

    auto imagePath = GetProcessImagePath(identity.processHandle);
    if (!imagePath || !ffsetup::IsExpectedInstalledBinary(*imagePath, installDir, ffsetup::kEngineExeName)) {
        return false;
    }
    if (!ffsetup::VerifyPinnedSignature(*imagePath, ffsetup::kExpectedEngineSignatureThumbprint)) {
        return false;
    }
    if (!ffsetup::IsUserInAuthorizedClientGroup(identity.UserSid())) {
        return false; // spec "Revoked membership closes an active connection"
    }
    return true;
    } catch (...) {
        return false;
    }
}

} // namespace ffindexsvc
