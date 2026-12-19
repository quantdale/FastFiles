#include <windows.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <functional>

#include "EngineClient.h"
#include "UiServer.h"
#include "ffipc/PipeFraming.h"
#include "ffprotocol/SnapshotFormat.h"
#include "ffsetup/Identifiers.h"
#include "../TestSupport.h"

using namespace fftest;

namespace {

constexpr std::chrono::milliseconds kWaitDeadline{10000};

// fix-initial-snapshot-handshake (tasks.md 3.x): true EngineClient <-> UiServer
// handshake over the real control pipe and real shared-memory snapshots.
// Fresh server + fresh client, no directory requested or published first:
//
//     server.Start(session)
//         -> EngineClient::Start (spawns its management loop)
//         -> ConnectAndSubscribe (real Subscribe/SubscribeAck exchange)
//         -> Connected
//         -> ReadSnapshotWithGeneration() == empty map
//     RequestDirectory(fixture)
//         -> NewGeneration
//         -> ReadSnapshotWithGeneration() contains the fixture directory
//
// Requires no Administrator, no FastFilesIndexSvc, no signing, no persistent
// user index, and no interactive UI. The test server binds the real per-session
// control pipe name; this process must not be concurrently sharing that name
// with a running FastFilesEngine (the CTest default sequential run guarantees
// it).
void TestEngineClientUiServerHandshake() {
    wchar_t tempPath[MAX_PATH]{};
    Check(GetTempPathW(MAX_PATH, tempPath) != 0, "handshake temporary path is available");
    const auto root = std::filesystem::path(tempPath) /
        (L"FastFiles-engine-client-handshake-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code error;
    std::filesystem::remove_all(root, error);
    Check(std::filesystem::create_directories(root, error), "handshake fixture directory is created");
    {
        std::ofstream output(root / L"handshake.txt", std::ios::binary | std::ios::trunc);
        output << "handshake-test";
    }
    Check(std::filesystem::exists(root / L"handshake.txt"), "handshake fixture file is created");

    DWORD sessionId = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sessionId);

    ffengine::UiServer server;
    const bool serverStarted = server.Start(sessionId);
    Check(serverStarted, "handshake UI server starts");
    if (!serverStarted) {
        std::filesystem::remove_all(root, error);
        return;
    }

    struct ClientState {
        std::mutex mutex;
        std::condition_variable condition;
        bool connected = false;
        uint64_t lastGeneration = 0;
        bool directoryError = false;
    } state;

    ffui::EngineClient client;
    client.Start(
        [&state](uint64_t generation) {
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                state.lastGeneration = generation;
            }
            state.condition.notify_all();
        },
        [&state](ffui::EngineConnectionState connectionState, bool privilegedPathActive) {
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                if (connectionState == ffui::EngineConnectionState::Connected) {
                    state.connected = true;
                }
            }
            state.condition.notify_all();
            (void)privilegedPathActive;
        },
        [&state](const std::wstring&, ffprotocol::DirectoryErrorReason) {
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                state.directoryError = true;
            }
            state.condition.notify_all();
        });

    {
        std::unique_lock<std::mutex> lock(state.mutex);
        const bool connected = state.condition.wait_for(lock, kWaitDeadline, [&state] {
            return state.connected;
        });
        Check(connected, "fresh EngineClient connects to a fresh UiServer");
        Check(!state.directoryError, "handshake reports no directory error");
        Check(state.lastGeneration == 0,
              "no NewGeneration is expected before the first directory request");
    }

    auto initial = client.ReadSnapshotWithGeneration();
    Check(initial.has_value(), "ReadSnapshotWithGeneration succeeds on the startup generation");
    Check(initial.has_value() && initial->generation != 0,
          "startup generation is nonzero");
    Check(initial.has_value() && initial->directories.empty(),
          "startup snapshot is an empty directory map");

    client.RequestDirectory(root.wstring());
    {
        std::unique_lock<std::mutex> lock(state.mutex);
        const bool advanced = state.condition.wait_for(lock, kWaitDeadline, [&state] {
            return state.lastGeneration != 0;
        });
        Check(advanced, "the first directory request produces a NewGeneration");
        Check(!state.directoryError, "the requested directory publishes without error");
    }

    auto populated = client.ReadSnapshotWithGeneration();
    Check(populated.has_value(), "later generation is readable after the directory request");
    Check(populated.has_value() && populated->generation == state.lastGeneration,
          "read generation matches the announced generation");
    Check(populated.has_value() && populated->generation == initial->generation + 1,
          "the first directory request advances the generation by exactly one");
    Check(populated.has_value() && populated->directories.contains(root.wstring()),
          "the later generation contains the requested directory");
    if (populated.has_value() && populated->directories.contains(root.wstring())) {
        const auto& directory = populated->directories.at(root.wstring());
        Check(directory.status == ffprotocol::DirectoryEnumerationStatus::Success,
              "the requested directory is present with a successful status");
        bool foundFile = false;
        for (const auto& entry : directory.entries) {
            if (entry.name == L"handshake.txt") {
                foundFile = true;
                break;
            }
        }
        Check(foundFile, "the fixture file appears in the published directory");
    }

    client.Stop();
    server.Stop();

    std::filesystem::remove_all(root, error);
    Check(!std::filesystem::exists(root), "handshake fixture is removed");
}

// active-path-runtime-resilience 4.3: connect external filesystem mutation to
// the real degraded watcher, UiServer publication, and EngineClient mapping.
// The existing file-operation suite owns operation semantics; this battery
// owns the observation/convergence seam and compares the final snapshot with
// an independent directory enumeration.
void TestFilesystemMutationConvergesThroughPublishedSnapshot() {
    wchar_t tempPath[MAX_PATH]{};
    Check(GetTempPathW(MAX_PATH, tempPath) != 0, "convergence temporary path is available");
    const auto root = std::filesystem::path(tempPath) /
        (L"FastFiles-active-path-convergence-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code error;
    std::filesystem::remove_all(root, error);
    Check(std::filesystem::create_directories(root, error), "convergence fixture directory is created");
    const auto initialPath = root / L"initial.txt";
    {
        std::ofstream output(initialPath, std::ios::binary | std::ios::trunc);
        output << "initial";
    }
    Check(std::filesystem::exists(initialPath), "convergence initial file is created");

    DWORD sessionId = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sessionId);
    ffengine::UiServer server;
    const bool serverStarted = server.Start(sessionId);
    Check(serverStarted, "convergence UI server starts");
    if (!serverStarted) {
        std::filesystem::remove_all(root, error);
        return;
    }

    struct State {
        std::mutex mutex;
        std::condition_variable condition;
        bool connected = false;
        bool directoryError = false;
        uint64_t lastGeneration = 0;
    } state;

    ffui::EngineClient client;
    client.Start(
        [&state](uint64_t generation) {
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                state.lastGeneration = (std::max)(state.lastGeneration, generation);
            }
            state.condition.notify_all();
        },
        [&state](ffui::EngineConnectionState connectionState, bool) {
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                if (connectionState == ffui::EngineConnectionState::Connected) {
                    state.connected = true;
                }
            }
            state.condition.notify_all();
        },
        [&state](const std::wstring&, ffprotocol::DirectoryErrorReason) {
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                state.directoryError = true;
            }
            state.condition.notify_all();
        });

    {
        std::unique_lock<std::mutex> lock(state.mutex);
        Check(state.condition.wait_for(lock, kWaitDeadline, [&state] { return state.connected; }),
              "convergence client connects to the engine");
    }
    client.RequestDirectory(root.wstring());
    auto initial = client.ReadSnapshotWithGeneration();
    {
        std::unique_lock<std::mutex> lock(state.mutex);
        Check(state.condition.wait_for(lock, kWaitDeadline, [&state] { return state.lastGeneration != 0; }),
              "convergence initial directory request publishes a generation");
    }
    initial = client.ReadSnapshotWithGeneration();
    Check(initial.has_value() && initial->directories.contains(root.wstring()),
          "convergence initial snapshot contains the browsed root");

    auto waitForSnapshot = [&](uint64_t previousGeneration, const std::wstring& observedPath,
                               const std::function<bool(const ffprotocol::SnapshotDirectory&)>& predicate,
                               const char* description) {
        const auto deadline = std::chrono::steady_clock::now() + kWaitDeadline;
        uint64_t observedGeneration = previousGeneration;
        while (std::chrono::steady_clock::now() < deadline) {
            {
                std::unique_lock<std::mutex> lock(state.mutex);
                state.condition.wait_until(lock, deadline, [&] {
                    return state.directoryError || state.lastGeneration > observedGeneration;
                });
                if (state.directoryError) break;
            }
            const auto snapshot = client.ReadSnapshotWithGeneration();
            if (snapshot.has_value()) {
                observedGeneration = (std::max)(observedGeneration, snapshot->generation);
                const auto directory = snapshot->directories.find(observedPath);
                if (directory != snapshot->directories.end() &&
                    snapshot->generation > previousGeneration && predicate(directory->second)) {
                    Check(true, description);
                    return snapshot->generation;
                }
            }
            std::unique_lock<std::mutex> lock(state.mutex);
            state.condition.wait_for(lock, std::chrono::milliseconds(25));
        }
        Check(false, description);
        return observedGeneration;
    };

    uint64_t generation = initial.has_value() ? initial->generation : 0;
    const auto created = root / L"created-U0001F4C1.txt";
    {
        std::ofstream output(created, std::ios::binary | std::ios::trunc);
        output << "created";
    }
    generation = waitForSnapshot(generation, root.wstring(), [&](const auto& directory) {
        return std::any_of(directory.entries.begin(), directory.entries.end(), [&](const auto& entry) {
            return entry.name == created.filename().wstring();
        });
    }, "created file converges into the published snapshot");

    const auto renamed = root / L"renamed.txt";
    error.clear();
    std::filesystem::rename(initialPath, renamed, error);
    Check(!error, "rename mutation succeeds");
    generation = waitForSnapshot(generation, root.wstring(), [&](const auto& directory) {
        bool oldPresent = false;
        bool newPresent = false;
        for (const auto& entry : directory.entries) {
            oldPresent = oldPresent || entry.name == initialPath.filename().wstring();
            newPresent = newPresent || entry.name == renamed.filename().wstring();
        }
        return !oldPresent && newPresent;
    }, "rename removes the old identity and publishes the new identity");

    const auto destination = root / L"moved";
    Check(std::filesystem::create_directories(destination, error), "move destination is created");
    const auto moved = destination / renamed.filename();
    error.clear();
    std::filesystem::rename(renamed, moved, error);
    Check(!error, "move mutation succeeds");
    generation = waitForSnapshot(generation, root.wstring(), [&](const auto& directory) {
        return std::none_of(directory.entries.begin(), directory.entries.end(), [&](const auto& entry) {
            return entry.name == renamed.filename().wstring();
        });
    }, "move removes the source identity from the active directory");

    client.RequestDirectory(destination.wstring());
    generation = waitForSnapshot(generation, destination.wstring(), [&](const auto& directory) {
        return directory.entries.size() == 1 && directory.entries.front().name == moved.filename().wstring();
    }, "browsing the move destination publishes exactly one moved file");

    const auto copied = root / L"copied.txt";
    Check(CopyFileW(moved.c_str(), copied.c_str(), TRUE), "copy mutation succeeds");
    generation = waitForSnapshot(generation, root.wstring(), [&](const auto& directory) {
        return std::any_of(directory.entries.begin(), directory.entries.end(), [&](const auto& entry) {
            return entry.name == copied.filename().wstring();
        });
    }, "copy mutation converges into the active directory snapshot");

    Check(DeleteFileW(copied.c_str()), "delete mutation succeeds");
    generation = waitForSnapshot(generation, root.wstring(), [&](const auto& directory) {
        return std::none_of(directory.entries.begin(), directory.entries.end(), [&](const auto& entry) {
            return entry.name == copied.filename().wstring();
        });
    }, "delete mutation removes the stale copied identity");

    const auto expectedNames = [&] {
        std::set<std::wstring> names;
        for (const auto& entry : std::filesystem::directory_iterator(root)) {
            names.insert(entry.path().filename().wstring());
        }
        return names;
    }();
    const auto finalSnapshot = client.ReadSnapshotWithGeneration();
    Check(finalSnapshot.has_value() && finalSnapshot->directories.contains(root.wstring()),
          "final convergence snapshot contains the active root");
    if (finalSnapshot.has_value() && finalSnapshot->directories.contains(root.wstring())) {
        std::set<std::wstring> actualNames;
        for (const auto& entry : finalSnapshot->directories.at(root.wstring()).entries) {
            actualNames.insert(entry.name);
        }
        Check(actualNames == expectedNames,
              "final published root rows exactly match independent filesystem enumeration");
    }
    Check(!state.directoryError, "filesystem churn does not publish a directory error");

    client.Stop();
    server.Stop();
    std::filesystem::remove_all(root, error);
    Check(!std::filesystem::exists(root), "convergence fixture is removed");
}

// Audit regression (engine.md P2): a FolderAggregate request left in flight
// when the engine disconnects must fail its UI callback with NotFound instead
// of leaving the folder-size cell in perpetual "Calculating...". Uses a
// hand-rolled fake engine pipe that answers Subscribe and then drops the
// connection before replying to the aggregate request.
void TestFolderAggregateCallbacksFailOnDisconnect() {
    DWORD sessionId = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sessionId);
    wchar_t pipeNameBuffer[128]{};
    swprintf(pipeNameBuffer, std::size(pipeNameBuffer), ffsetup::kUiCtrlPipeNameFormat, sessionId);
    const std::wstring pipeName = pipeNameBuffer;

    // Unique per-run section name; the client maps "<prefix>.<generation>".
    const std::wstring sectionPrefix =
        L"FastFiles.Test.AggregateDisconnect." + std::to_wstring(GetCurrentProcessId());
    constexpr uint64_t kGeneration = 1;
    const std::wstring sectionName = sectionPrefix + L"." + std::to_wstring(kGeneration);
    const auto payload = ffprotocol::SerializeSnapshot(std::map<std::wstring, ffprotocol::SnapshotDirectory>{});
    const size_t sectionBytes = sizeof(ffprotocol::SnapshotSharedHeader) + payload.size();
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        static_cast<DWORD>(sectionBytes), sectionName.c_str());
    Check(mapping != nullptr, "fake-engine snapshot mapping is created");
    auto* view = static_cast<uint8_t*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, 0));
    Check(view != nullptr, "fake-engine snapshot view is mapped");
    if (view != nullptr) {
        ffprotocol::SnapshotSharedHeader header{};
        header.formatVersion = ffprotocol::kSnapshotFormatVersion;
        header.generation = kGeneration;
        header.payloadSizeBytes = payload.size();
        std::memcpy(view, &header, sizeof(header));
        if (!payload.empty()) {
            std::memcpy(view + sizeof(header), payload.data(), payload.size());
        }
    }

    HANDLE serverPipe = CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                         PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                         1, 4096, 4096, 0, nullptr);
    Check(serverPipe != INVALID_HANDLE_VALUE, "fake-engine pipe instance is created");

    OVERLAPPED connectOverlapped{};
    connectOverlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Check(connectOverlapped.hEvent != nullptr, "fake-engine connect event is created");
    if (connectOverlapped.hEvent == nullptr) {
        // Check() already recorded the failure; /analyze cannot prove the
        // handle non-null below without this explicit guard.
        return;
    }
    const BOOL connected = ConnectNamedPipe(serverPipe, &connectOverlapped);
    const bool pending = !connected && GetLastError() == ERROR_IO_PENDING;

    struct ClientState {
        std::mutex mutex;
        std::condition_variable condition;
        bool connected = false;
        bool aggregateFailed = false;
        uint64_t failedRequestId = 0;
        uint64_t generationCallbacks = 0;
        uint64_t lastGeneration = 0;
    } state;

    ffui::EngineClient client;
    client.Start(
        [&state](uint64_t generation) {
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                ++state.generationCallbacks;
                state.lastGeneration = generation;
            }
            state.condition.notify_all();
        },
        [&state](ffui::EngineConnectionState connectionState, bool) {
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                if (connectionState == ffui::EngineConnectionState::Connected) {
                    state.connected = true;
                }
            }
            state.condition.notify_all();
        },
        [&state](const std::wstring&, ffprotocol::DirectoryErrorReason) {});

    // Wait for the client to reach the fake pipe, then complete the
    // Subscribe/SubscribeAck handshake by hand.
    HANDLE newerMapping = nullptr;
    HANDLE newestMapping = nullptr;
    uint8_t* newerView = nullptr;
    uint8_t* newestView = nullptr;
    const bool clientArrived = pending
        ? WaitForSingleObject(connectOverlapped.hEvent, 10000) == WAIT_OBJECT_0
        : connected == TRUE;
    Check(clientArrived, "EngineClient connects to the fake engine pipe");
    if (clientArrived) {
        const auto subscribe = ffipc::ReadFrameOverlapped(
            serverPipe, std::chrono::steady_clock::now() + kWaitDeadline);
        Check(subscribe.has_value()
                  && ffprotocol::ToUiMessageType(subscribe->header.messageType)
                      == ffprotocol::UiMessageType::Subscribe,
              "fake engine receives the Subscribe frame");
        std::vector<uint8_t> ackPayload(sizeof(ffprotocol::SubscribeAckPayload)
                                        + sectionPrefix.size() * sizeof(wchar_t));
        ffprotocol::SubscribeAckPayload ackHeader{kGeneration,
                                                  static_cast<uint16_t>(sectionPrefix.size())};
        std::memcpy(ackPayload.data(), &ackHeader, sizeof(ackHeader));
        std::memcpy(ackPayload.data() + sizeof(ackHeader), sectionPrefix.data(),
                    sectionPrefix.size() * sizeof(wchar_t));
        Check(ffipc::WriteFrameOverlapped(serverPipe,
                                          static_cast<uint16_t>(ffprotocol::UiMessageType::SubscribeAck),
                                          ackPayload.data(), static_cast<uint32_t>(ackPayload.size()),
                                          std::chrono::steady_clock::now() + kWaitDeadline),
              "fake engine writes the SubscribeAck");
        {
            std::unique_lock<std::mutex> lock(state.mutex);
            const bool ok = state.condition.wait_for(lock, kWaitDeadline, [&state] { return state.connected; });
            Check(ok, "EngineClient reports Connected against the fake engine");
        }

        // active-path-runtime-resilience 3.2: notifications are ordered by
        // the accepted snapshot context, not by a late writer's arrival. Keep
        // two committed mappings so a valid newer notification can bracket
        // stale/duplicate notifications deterministically.
        const auto createGenerationMapping = [&](uint64_t generation, HANDLE& newMapping, uint8_t*& newView) {
            const std::wstring name = sectionPrefix + L"." + std::to_wstring(generation);
            newMapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            static_cast<DWORD>(sectionBytes), name.c_str());
            if (newMapping == nullptr) return false;
            newView = static_cast<uint8_t*>(MapViewOfFile(newMapping, FILE_MAP_WRITE, 0, 0, 0));
            if (newView == nullptr) return false;
            ffprotocol::SnapshotSharedHeader newerHeader{};
            newerHeader.formatVersion = ffprotocol::kSnapshotFormatVersion;
            newerHeader.generation = generation;
            newerHeader.payloadSizeBytes = payload.size();
            std::memcpy(newView, &newerHeader, sizeof(newerHeader));
            if (!payload.empty()) {
                std::memcpy(newView + sizeof(newerHeader), payload.data(), payload.size());
            }
            return true;
        };
        const bool mappingsReady = createGenerationMapping(2, newerMapping, newerView)
            && createGenerationMapping(3, newestMapping, newestView);
        Check(mappingsReady, "fake engine creates newer committed generation mappings");
        if (mappingsReady) {
            const ffprotocol::NewGenerationPayload generationTwo{2};
            Check(ffipc::WriteFrameOverlapped(serverPipe,
                                              static_cast<uint16_t>(ffprotocol::UiMessageType::NewGeneration),
                                              &generationTwo, sizeof(generationTwo),
                                              std::chrono::steady_clock::now() + kWaitDeadline),
                  "fake engine announces the next generation");
            {
                std::unique_lock<std::mutex> lock(state.mutex);
                const bool accepted = state.condition.wait_for(lock, kWaitDeadline, [&state] {
                    return state.generationCallbacks >= 1;
                });
                Check(accepted && state.lastGeneration == 2,
                      "EngineClient accepts the newer generation notification");
            }

            const ffprotocol::NewGenerationPayload staleGeneration{1};
            const ffprotocol::NewGenerationPayload generationThree{3};
            Check(ffipc::WriteFrameOverlapped(serverPipe,
                                              static_cast<uint16_t>(ffprotocol::UiMessageType::NewGeneration),
                                              &staleGeneration, sizeof(staleGeneration),
                                              std::chrono::steady_clock::now() + kWaitDeadline),
                  "fake engine writes a stale generation notification");
            Check(ffipc::WriteFrameOverlapped(serverPipe,
                                              static_cast<uint16_t>(ffprotocol::UiMessageType::NewGeneration),
                                              &generationThree, sizeof(generationThree),
                                              std::chrono::steady_clock::now() + kWaitDeadline),
                  "fake engine writes a later generation after the stale notification");
            {
                std::unique_lock<std::mutex> lock(state.mutex);
                const bool accepted = state.condition.wait_for(lock, kWaitDeadline, [&state] {
                    return state.generationCallbacks >= 2;
                });
                Check(accepted && state.generationCallbacks == 2 && state.lastGeneration == 3,
                      "a late stale generation cannot replace the newer accepted generation");
            }
        }

        // Register an aggregate request that the fake engine never answers.
        const uint64_t requestId = client.RequestFolderAggregate(
            /*volumeRowId=*/1, /*parentFrnLow=*/2, /*parentFrnHigh=*/0,
            [&state](uint64_t id, ffprotocol::FolderAggregateStatus status, uint64_t, uint64_t, uint64_t,
                     uint64_t, uint64_t) {
                {
                    std::lock_guard<std::mutex> lock(state.mutex);
                    if (status == ffprotocol::FolderAggregateStatus::NotFound) {
                        state.aggregateFailed = true;
                        state.failedRequestId = id;
                    }
                }
                state.condition.notify_all();
            });
        Check(requestId != 0, "aggregate request is registered");

        // Drop the connection server-side without ever answering: the client's
        // reader loop must unwind and fail every pending aggregate callback.
        CancelIoEx(serverPipe, nullptr);
        DisconnectNamedPipe(serverPipe);

        {
            std::unique_lock<std::mutex> lock(state.mutex);
            const bool failed = state.condition.wait_for(lock, kWaitDeadline,
                                                         [&state] { return state.aggregateFailed; });
            Check(failed, "the in-flight aggregate callback fires on engine disconnect");
            Check(state.failedRequestId == requestId,
                  "the disconnect failure carries the original request id");
        }
        // Stop the client immediately so its management loop cannot wander
        // into engine-launch territory while the fake pipe is broken.
        client.Stop();
    }

    client.Stop();
    if (view != nullptr) UnmapViewOfFile(view);
    if (mapping != nullptr) CloseHandle(mapping);
    if (newerView != nullptr) UnmapViewOfFile(newerView);
    if (newerMapping != nullptr) CloseHandle(newerMapping);
    if (newestView != nullptr) UnmapViewOfFile(newestView);
    if (newestMapping != nullptr) CloseHandle(newestMapping);
    if (serverPipe != INVALID_HANDLE_VALUE) CloseHandle(serverPipe);
    if (connectOverlapped.hEvent != nullptr) CloseHandle(connectOverlapped.hEvent);
}

// Shutdown-termination regression: EngineClient::Stop() must return even when
// the reader re-arms its overlapped read after Stop()'s cancellations have
// already run. The reader is forced into exactly that window by blocking
// inside the NewGeneration callback: Stop() runs while the reader is between
// frames (every cancellation is a no-op), then the callback is released and
// the reader would re-issue an unbounded read on a still-open pipe whose peer
// never closes -- deadlocking the management-thread join. The bounded re-arm
// plus the running_ gate makes Stop() return promptly.
void TestClientStopTerminatesWhenReaderReArmsDuringShutdown() {
    wchar_t tempPath[MAX_PATH]{};
    Check(GetTempPathW(MAX_PATH, tempPath) != 0, "stop-termination temporary path is available");
    const auto root = std::filesystem::path(tempPath) /
        (L"FastFiles-stop-termination-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code error;
    std::filesystem::remove_all(root, error);
    Check(std::filesystem::create_directories(root, error), "stop-termination fixture directory is created");

    DWORD sessionId = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sessionId);

    ffengine::UiServer server;
    const bool serverStarted = server.Start(sessionId);
    Check(serverStarted, "stop-termination UI server starts");
    if (!serverStarted) {
        std::filesystem::remove_all(root, error);
        return;
    }

    struct State {
        std::mutex mutex;
        std::condition_variable condition;
        bool connected = false;
        bool callbackEntered = false;
    } state;
    struct Gate {
        std::mutex mutex;
        std::condition_variable condition;
        bool release = false;
    } gate;

    ffui::EngineClient client;
    client.Start(
        [&state, &gate](uint64_t) {
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                state.callbackEntered = true;
            }
            state.condition.notify_all();
            std::unique_lock<std::mutex> lock(gate.mutex);
            gate.condition.wait(lock, [&gate] { return gate.release; });
        },
        [&state](ffui::EngineConnectionState connectionState, bool) {
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                if (connectionState == ffui::EngineConnectionState::Connected) {
                    state.connected = true;
                }
            }
            state.condition.notify_all();
        },
        [&state](const std::wstring&, ffprotocol::DirectoryErrorReason) {});

    {
        std::unique_lock<std::mutex> lock(state.mutex);
        Check(state.condition.wait_for(lock, kWaitDeadline, [&state] { return state.connected; }),
              "stop-termination client connects");
    }
    client.RequestDirectory(root.wstring());
    {
        std::unique_lock<std::mutex> lock(state.mutex);
        Check(state.condition.wait_for(lock, kWaitDeadline, [&state] { return state.callbackEntered; }),
              "stop-termination reader enters the generation callback");
    }

    std::thread stoper([&client] { client.Stop(); });
    Sleep(200);
    {
        std::lock_guard<std::mutex> lock(gate.mutex);
        gate.release = true;
    }
    gate.condition.notify_all();

    const bool stopCompleted = WaitForSingleObject(stoper.native_handle(), 15000) == WAIT_OBJECT_0;
    if (stopCompleted) {
        stoper.join();
        Check(true, "EngineClient::Stop() terminates with the reader between frames");
    } else {
        Check(false, "EngineClient::Stop() terminates with the reader between frames");
        std::_Exit(EXIT_FAILURE);
    }

    server.Stop();
    std::filesystem::remove_all(root, error);
    Check(!std::filesystem::exists(root), "stop-termination fixture is removed");
}

// Shutdown-termination regression on the server side: UiServer::Stop() must
// return even when the connection thread re-arms its overlapped read after
// Stop()'s cancellations have already run. The connection thread is forced
// into that window by blocking inside the request handler (onActivity); the
// client stays connected, so a re-armed unbounded read would never complete
// on its own. The bounded re-arm plus the connection-gate stop mark makes
// Stop() return promptly.
void TestServerStopTerminatesWhenConnectionThreadReArmsDuringShutdown() {
    wchar_t tempPath[MAX_PATH]{};
    Check(GetTempPathW(MAX_PATH, tempPath) != 0, "server-stop-termination temporary path is available");
    const auto root = std::filesystem::path(tempPath) /
        (L"FastFiles-server-stop-termination-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code error;
    std::filesystem::remove_all(root, error);
    Check(std::filesystem::create_directories(root, error), "server-stop-termination fixture directory is created");

    DWORD sessionId = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sessionId);

    struct Gate {
        std::mutex mutex;
        std::condition_variable condition;
        bool activityEntered = false;
        bool release = false;
    } gate;

    ffengine::UiServer server;
    server.onActivity = [&gate] {
        {
            std::lock_guard<std::mutex> lock(gate.mutex);
            gate.activityEntered = true;
        }
        gate.condition.notify_all();
        std::unique_lock<std::mutex> lock(gate.mutex);
        gate.condition.wait(lock, [&gate] { return gate.release; });
    };
    const bool serverStarted = server.Start(sessionId);
    Check(serverStarted, "server-stop-termination UI server starts");
    if (!serverStarted) {
        std::filesystem::remove_all(root, error);
        return;
    }

    struct State {
        std::mutex mutex;
        std::condition_variable condition;
        bool connected = false;
    } state;
    ffui::EngineClient client;
    client.Start(
        [&state](uint64_t) {},
        [&state](ffui::EngineConnectionState connectionState, bool) {
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                if (connectionState == ffui::EngineConnectionState::Connected) {
                    state.connected = true;
                }
            }
            state.condition.notify_all();
        },
        [&state](const std::wstring&, ffprotocol::DirectoryErrorReason) {});
    {
        std::unique_lock<std::mutex> lock(state.mutex);
        Check(state.condition.wait_for(lock, kWaitDeadline, [&state] { return state.connected; }),
              "server-stop-termination client connects");
    }
    client.RequestDirectory(root.wstring());
    {
        std::unique_lock<std::mutex> lock(gate.mutex);
        Check(gate.condition.wait_for(lock, kWaitDeadline, [&gate] { return gate.activityEntered; }),
              "server-stop-termination connection thread enters the request handler");
    }

    std::thread stoper([&server, &client] {
        server.Stop();
        client.Stop();
    });
    Sleep(200);
    {
        std::lock_guard<std::mutex> lock(gate.mutex);
        gate.release = true;
    }
    gate.condition.notify_all();

    const bool stopCompleted = WaitForSingleObject(stoper.native_handle(), 15000) == WAIT_OBJECT_0;
    if (stopCompleted) {
        stoper.join();
        Check(true, "UiServer::Stop() terminates with the connection thread between frames");
    } else {
        Check(false, "UiServer::Stop() terminates with the connection thread between frames");
        std::_Exit(EXIT_FAILURE);
    }

    std::filesystem::remove_all(root, error);
    Check(!std::filesystem::exists(root), "server-stop-termination fixture is removed");
}

// FF-P1-18: concurrent client connect storm while UiServer broadcasts generations
// and status must never deliver a broadcast before SubscribeAck.
void TestConcurrentConnectStormReceivesSubscribeAckFirst() {
    DWORD sessionId = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sessionId);

    ffengine::UiServer server;
    Check(server.Start(sessionId), "connect-storm UI server starts");

    std::atomic<bool> stopBroadcast{false};
    std::thread broadcaster([&] {
        bool active = false;
        while (!stopBroadcast.load(std::memory_order_acquire)) {
            server.MergeIndexDirectories(std::map<std::wstring, ffprotocol::SnapshotDirectory>{});
            active = !active;
            server.SetEngineStatus(active);
        }
    });

    constexpr int kClientCount = 4;
    std::atomic<int> connectedClients{0};
    std::vector<std::thread> clients;
    for (int i = 0; i < kClientCount; ++i) {
        clients.emplace_back([&] {
            ffui::EngineClient client;
            std::mutex mtx;
            std::condition_variable cv;
            bool connected = false;
            client.Start(
                [](uint64_t) {},
                [&](ffui::EngineConnectionState state, bool) {
                    if (state == ffui::EngineConnectionState::Connected) {
                        {
                            std::lock_guard<std::mutex> lock(mtx);
                            connected = true;
                        }
                        cv.notify_all();
                    }
                },
                [](const std::wstring&, ffprotocol::DirectoryErrorReason) {});
            {
                std::unique_lock<std::mutex> lock(mtx);
                if (cv.wait_for(lock, kWaitDeadline, [&] { return connected; })) {
                    connectedClients.fetch_add(1, std::memory_order_relaxed);
                }
            }
            client.Stop();
        });
    }
    for (auto& t : clients) t.join();
    stopBroadcast.store(true, std::memory_order_release);
    broadcaster.join();
    server.Stop();
    Check(connectedClients.load() == kClientCount,
          "all concurrent clients complete SubscribeAck handshake during active broadcasts");
}

// Task 1.4: stranded volume/status callbacks fail cleanly when EngineClient stops or disconnects.
void TestStrandedVolumeAndStatusCallbacksFailOnStop() {
    ffui::EngineClient client;
    std::atomic<bool> unavailableFired{false};
    std::atomic<bool> forgetFired{false};
    std::atomic<bool> volumeStatusFired{false};
    client.RequestUnavailableVolumes([&](std::vector<ffprotocol::UnavailableVolumeRecord>) {
        unavailableFired.store(true, std::memory_order_release);
    });
    client.ForgetUnavailableVolume(42, [&](ffprotocol::ForgetUnavailableVolumeResultPayload payload) {
        if (payload.volumeRowId == 42 && payload.status == ffprotocol::ForgetUnavailableVolumeStatus::Failed) {
            forgetFired.store(true, std::memory_order_release);
        }
    });
    client.RequestVolumeStatus([&](std::vector<ffprotocol::VolumeStatusRecord>) {
        volumeStatusFired.store(true, std::memory_order_release);
    });
    Check(unavailableFired.load() && forgetFired.load() && volumeStatusFired.load(),
          "unconnected EngineClient fails volume/status callbacks instead of stranding them");
}

} // namespace

int main() {
    fftest::ScopedTestAppDataSandbox appDataSandbox;
    Check(appDataSandbox.IsActive(), "handshake test isolates LOCALAPPDATA/APPDATA in temp sandbox");
    TestEngineClientUiServerHandshake();
    TestFilesystemMutationConvergesThroughPublishedSnapshot();
    TestFolderAggregateCallbacksFailOnDisconnect();
    TestClientStopTerminatesWhenReaderReArmsDuringShutdown();
    TestServerStopTerminatesWhenConnectionThreadReArmsDuringShutdown();
    TestConcurrentConnectStormReceivesSubscribeAckFirst();
    TestStrandedVolumeAndStatusCallbacksFailOnStop();
    return FailureCount() == 0 ? 0 : 1;
}
