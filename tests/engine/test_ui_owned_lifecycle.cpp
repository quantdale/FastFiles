#include <windows.h>
#include <objbase.h>

#include <chrono>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <string>
#include <vector>

#include "ffipc/PipeFraming.h"
#include "ffprotocol/UiProtocol.h"
#include "ffsetup/Identifiers.h"
#include "../TestSupport.h"

using namespace fftest;

namespace {

#ifndef FF_ENGINE_EXE_PATH
#error "FF_ENGINE_EXE_PATH must be defined"
#endif

constexpr std::chrono::milliseconds kTimeout{15000};

std::wstring ToWide(const char* utf8) {
    if (utf8 == nullptr || utf8[0] == '\0') return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    const int written = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, out.data(), needed);
    if (written <= 0) return {};
    out.resize(static_cast<size_t>(written - 1));
    return out;
}

std::wstring UniquePipeName(const wchar_t* tag) {
    return L"\\\\.\\pipe\\FastFiles.UiOwnedTest." + std::to_wstring(GetCurrentProcessId()) + L"." + tag;
}

std::wstring UniqueSnapshotPrefix(const wchar_t* tag) {
    return L"Local\\FastFilesSnapshotUiOwnedTest_" + std::to_wstring(GetCurrentProcessId()) + L"_" + tag;
}

bool WaitForPipeAvailable(const std::wstring& pipeName, std::chrono::milliseconds timeout,
                          HANDLE engineProcess = nullptr) {
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeout.count());
    while (GetTickCount64() < deadline) {
        if (engineProcess != nullptr && WaitForSingleObject(engineProcess, 0) == WAIT_OBJECT_0) {
            return false;
        }
        if (WaitNamedPipeW(pipeName.c_str(), 100)) return true;
        Sleep(25);
    }
    return false;
}

HANDLE ConnectToPipe(const std::wstring& pipeName, std::chrono::milliseconds timeout,
                     HANDLE engineProcess = nullptr) {
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeout.count());
    while (GetTickCount64() < deadline) {
        if (engineProcess != nullptr && WaitForSingleObject(engineProcess, 0) == WAIT_OBJECT_0) {
            return INVALID_HANDLE_VALUE;
        }
        if (WaitNamedPipeW(pipeName.c_str(), 100)) {
            HANDLE pipe = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                      OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
            if (pipe != INVALID_HANDLE_VALUE) {
                DWORD mode = PIPE_READMODE_BYTE;
                if (SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr)) return pipe;
                CloseHandle(pipe);
            }
        }
        Sleep(25);
    }
    return INVALID_HANDLE_VALUE;
}

bool ReadSubscribeAck(HANDLE pipe, HANDLE engineProcess = nullptr,
                      std::chrono::milliseconds timeout = kTimeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        ffipc::ReceivedFrame frame{};
        const auto status = ffipc::ReadFrameOverlappedDetailed(pipe, engineProcess, deadline, &frame);
        if (status != ffipc::FrameReadStatus::Success) {
            return false;
        }
        if (frame.header.messageType == static_cast<uint16_t>(ffprotocol::UiMessageType::SubscribeAck)) {
            return frame.payload.size() >= sizeof(ffprotocol::SubscribeAckPayload);
        }
    }
    return false;
}

void TestMultiWindowUiOwnedExitAndWalFlush(const std::wstring& engineExe) {
    const auto tempRoot = std::filesystem::temp_directory_path() /
        (L"FastFiles-ui-owned-multi-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    std::filesystem::create_directories(tempRoot, ec);

    const std::wstring pipeName = UniquePipeName(L"multi");
    const std::wstring snapshotPrefix = UniqueSnapshotPrefix(L"multi");
    std::wstring cmd = L"\"" + engineExe + L"\" --ui-owned " + std::to_wstring(GetCurrentProcessId()) +
        L" --data-dir \"" + tempRoot.wstring() +
        L"\" --ui-pipe \"" + pipeName +
        L"\" --snapshot-prefix \"" + snapshotPrefix + L"\"";
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const BOOL launched = CreateProcessW(engineExe.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
                                         CREATE_NO_WINDOW, nullptr,
                                         nullptr, &si, &pi);
    Check(launched != FALSE, "--ui-owned FastFilesEngine.exe launches cleanly");
    if (!launched) {
        std::filesystem::remove_all(tempRoot, ec);
        return;
    }
    struct ProcessGuard {
        HANDLE process = nullptr;
        HANDLE thread = nullptr;
        ~ProcessGuard() {
            if (process != nullptr) {
                if (WaitForSingleObject(process, 0) != WAIT_OBJECT_0) {
                    TerminateProcess(process, 1);
                    WaitForSingleObject(process, 3000);
                }
                CloseHandle(process);
            }
            if (thread != nullptr) CloseHandle(thread);
        }
    } engineGuard{pi.hProcess, pi.hThread};

    HANDLE client1 = ConnectToPipe(pipeName, kTimeout, engineGuard.process);
    HANDLE client2 = ConnectToPipe(pipeName, kTimeout, engineGuard.process);
    Check(client1 != INVALID_HANDLE_VALUE && client2 != INVALID_HANDLE_VALUE,
          "two UI clients connect to --ui-owned engine");
    if (client1 != INVALID_HANDLE_VALUE && client2 != INVALID_HANDLE_VALUE) {
        Check(ffipc::WriteFrameOverlapped(
                  client1, static_cast<uint16_t>(ffprotocol::UiMessageType::Subscribe),
                  engineGuard.process, std::chrono::steady_clock::now() + kTimeout) &&
                  ReadSubscribeAck(client1, engineGuard.process, kTimeout),
              "client 1 subscribes and receives SubscribeAck");
        Check(ffipc::WriteFrameOverlapped(
                  client2, static_cast<uint16_t>(ffprotocol::UiMessageType::Subscribe),
                  engineGuard.process, std::chrono::steady_clock::now() + kTimeout) &&
                  ReadSubscribeAck(client2, engineGuard.process, kTimeout),
              "client 2 subscribes and receives SubscribeAck");

        // Close window #1: engine must remain alive well past the 2s zero-client grace
        // because window #2 is still connected.
        CloseHandle(client1);
        client1 = INVALID_HANDLE_VALUE;
        Sleep(2400);
        Check(WaitForSingleObject(engineGuard.process, 0) == WAIT_TIMEOUT,
              "closing window #1 does not exit --ui-owned engine while window #2 remains connected");

        // Verify client #2 still gets a responsive directory round-trip.
        const std::wstring reqPath = tempRoot.wstring();
        ffprotocol::RequestDirectoryHeader reqHdr{static_cast<uint16_t>(reqPath.size())};
        std::vector<uint8_t> reqPayload(sizeof(reqHdr) + reqPath.size() * sizeof(wchar_t));
        std::memcpy(reqPayload.data(), &reqHdr, sizeof(reqHdr));
        std::memcpy(reqPayload.data() + sizeof(reqHdr), reqPath.data(), reqPath.size() * sizeof(wchar_t));
        Check(ffipc::WriteFrameOverlapped(
                  client2, static_cast<uint16_t>(ffprotocol::UiMessageType::RequestDirectory),
                  reqPayload.data(), static_cast<uint32_t>(reqPayload.size()),
                  engineGuard.process, std::chrono::steady_clock::now() + kTimeout),
              "client 2 remains functional after window #1 disconnects");

        // Close window #2: after the ~2s grace window, engine must exit cleanly with code 0.
        CloseHandle(client2);
        client2 = INVALID_HANDLE_VALUE;
        const DWORD exitWait = WaitForSingleObject(engineGuard.process, 15000);
        DWORD exitCode = 1;
        Check(exitWait == WAIT_OBJECT_0 && GetExitCodeProcess(engineGuard.process, &exitCode) && exitCode == 0,
              "--ui-owned engine exits cleanly (code 0) after last UI client disconnects");
    }
    if (client1 != INVALID_HANDLE_VALUE) CloseHandle(client1);
    if (client2 != INVALID_HANDLE_VALUE) CloseHandle(client2);

    const auto dbPath = tempRoot / L"index.db";
    const auto walPath = tempRoot / L"index.db-wal";
    Check(std::filesystem::exists(dbPath, ec), "--ui-owned engine opened isolated index.db in --data-dir");
    const bool walClean = !std::filesystem::exists(walPath, ec) || std::filesystem::file_size(walPath, ec) == 0;
    Check(walClean, "--ui-owned engine clean shutdown flushes/truncates WAL");

    std::filesystem::remove_all(tempRoot, ec);
}

void TestParentExitBeforeConnectShutsDownEngine(const std::wstring& selfExe,
                                                const std::wstring& engineExe) {
    const auto tempRoot = std::filesystem::temp_directory_path() /
        (L"FastFiles-ui-owned-parentexit-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    std::filesystem::create_directories(tempRoot, ec);

    struct LocalProcessGuard {
        HANDLE process = nullptr;
        HANDLE thread = nullptr;
        ~LocalProcessGuard() {
            if (process != nullptr) {
                if (WaitForSingleObject(process, 0) != WAIT_OBJECT_0) {
                    TerminateProcess(process, 1);
                    WaitForSingleObject(process, 3000);
                }
                CloseHandle(process);
            }
            if (thread != nullptr) CloseHandle(thread);
        }
    };

    const std::wstring eventName = L"Local\\FastFilesParentHold_" + std::to_wstring(GetCurrentProcessId());
    HANDLE holdEvent = CreateEventW(nullptr, TRUE, FALSE, eventName.c_str());
    Check(holdEvent != nullptr, "parent-hold synchronization event created");
    if (holdEvent == nullptr) {
        std::filesystem::remove_all(tempRoot, ec);
        return;
    }

    std::wstring parentCmd = L"\"" + selfExe + L"\" --hold-parent " + eventName;
    std::vector<wchar_t> parentCmdBuf(parentCmd.begin(), parentCmd.end());
    parentCmdBuf.push_back(L'\0');
    STARTUPINFOW psi{};
    psi.cb = sizeof(psi);
    PROCESS_INFORMATION ppi{};
    const BOOL parentOk = CreateProcessW(selfExe.c_str(), parentCmdBuf.data(), nullptr, nullptr, FALSE,
                                         CREATE_NO_WINDOW, nullptr, nullptr, &psi, &ppi);
    Check(parentOk != FALSE, "dummy parent process launches");
    if (!parentOk) {
        CloseHandle(holdEvent);
        std::filesystem::remove_all(tempRoot, ec);
        return;
    }
    LocalProcessGuard parentGuard{ppi.hProcess, ppi.hThread};

    const std::wstring pipeName = UniquePipeName(L"parentexit");
    const std::wstring snapshotPrefix = UniqueSnapshotPrefix(L"parentexit");
    std::wstring engineCmd = L"\"" + engineExe + L"\" --ui-owned " + std::to_wstring(ppi.dwProcessId) +
        L" --data-dir \"" + tempRoot.wstring() +
        L"\" --ui-pipe \"" + pipeName +
        L"\" --snapshot-prefix \"" + snapshotPrefix + L"\"";
    std::vector<wchar_t> engineCmdBuf(engineCmd.begin(), engineCmd.end());
    engineCmdBuf.push_back(L'\0');
    STARTUPINFOW esi{};
    esi.cb = sizeof(esi);
    PROCESS_INFORMATION epi{};
    const BOOL engineOk = CreateProcessW(engineExe.c_str(), engineCmdBuf.data(), nullptr, nullptr, FALSE,
                                         CREATE_NO_WINDOW, nullptr,
                                         nullptr, &esi, &epi);
    Check(engineOk != FALSE, "parent-exit --ui-owned engine launches");
    if (engineOk) {
        LocalProcessGuard engineGuard{epi.hProcess, epi.hThread};
        Check(WaitForPipeAvailable(pipeName, kTimeout, engineGuard.process),
              "engine starts listening before parent exits");

        // Let the dummy parent exit without any UI client ever connecting.
        SetEvent(holdEvent);
        Check(WaitForSingleObject(parentGuard.process, 10000) == WAIT_OBJECT_0,
              "dummy parent process exits cleanly");

        const DWORD engineWait = WaitForSingleObject(engineGuard.process, 10000);
        DWORD exitCode = 1;
        Check(engineWait == WAIT_OBJECT_0 && GetExitCodeProcess(engineGuard.process, &exitCode) && exitCode == 0,
              "--ui-owned engine exits cleanly with code 0 when parent exits before any UI connects");
    } else {
        SetEvent(holdEvent);
    }

    CloseHandle(holdEvent);
    std::filesystem::remove_all(tempRoot, ec);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc >= 3 && std::wcscmp(argv[1], L"--hold-parent") == 0) {
        HANDLE ev = OpenEventW(SYNCHRONIZE, FALSE, argv[2]);
        if (ev != nullptr) {
            WaitForSingleObject(ev, 30000);
            CloseHandle(ev);
        }
        return 0;
    }

    fftest::ScopedTestAppDataSandbox appDataSandbox;
    Check(appDataSandbox.IsActive(), "ui-owned lifecycle test isolates LOCALAPPDATA/APPDATA in temp sandbox");

    const std::wstring engineExe = ToWide(FF_ENGINE_EXE_PATH);
    wchar_t selfBuf[MAX_PATH * 4]{};
    const DWORD selfLen = GetModuleFileNameW(nullptr, selfBuf, static_cast<DWORD>(std::size(selfBuf)));
    const std::wstring selfExe(selfBuf, selfLen);

    TestMultiWindowUiOwnedExitAndWalFlush(engineExe);
    TestParentExitBeforeConnectShutsDownEngine(selfExe, engineExe);

    return FailureCount() == 0 ? 0 : 1;
}
