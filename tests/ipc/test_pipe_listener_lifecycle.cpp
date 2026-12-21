#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "ffipc/PipeListener.h"
#include "ffipc/PipeFraming.h"
#include "../TestSupport.h"

using namespace fftest;

namespace {

std::wstring TestPipeName(uint32_t iteration) {
    return L"\\\\.\\pipe\\FastFiles.ListenerLifecycle." + std::to_wstring(GetCurrentProcessId()) + L"." +
           std::to_wstring(iteration);
}

std::wstring PendingStopPipeName(uint32_t iteration) {
    return L"\\\\.\\pipe\\FastFiles.ListenerPendingStop." + std::to_wstring(GetCurrentProcessId()) + L"." +
           std::to_wstring(iteration);
}

HANDLE ConnectPipeWithDeadline(const std::wstring& pipeName, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        HANDLE client = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                    OPEN_EXISTING, 0, nullptr);
        if (client != INVALID_HANDLE_VALUE) {
            return client;
        }
        Sleep(2);
    }
    return INVALID_HANDLE_VALUE;
}

template <typename Predicate>
bool WaitUntil(std::chrono::milliseconds timeout, Predicate&& predicate) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        Sleep(2);
    }
    return predicate();
}

void ConnectAndDisconnect(const std::wstring& pipeName, uint32_t delayMilliseconds) {
    // Several clients race the listener's accept instance. A failed open is
    // expected when Stop wins the race; the test is checking that the
    // listener remains tear-down safe under exactly that churn.
    for (int attempt = 0; attempt < 4; ++attempt) {
        HANDLE client = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_OVERLAPPED, nullptr);
        if (client != INVALID_HANDLE_VALUE) {
            if (delayMilliseconds != 0) Sleep(delayMilliseconds);
            CloseHandle(client);
            return;
        }
        Sleep(1);
    }
}

void TestConcurrentListenerLifecycle() {
    constexpr uint32_t kIterations = 64;
    constexpr size_t kClientsPerIteration = 12;
    std::atomic<uint32_t> callbackCount{0};

    for (uint32_t iteration = 0; iteration < kIterations; ++iteration) {
        ffipc::PipeListener listener;
        const std::wstring pipeName = TestPipeName(iteration);
        const bool started = listener.Start(pipeName, nullptr, [&callbackCount](HANDLE pipe) {
            callbackCount.fetch_add(1, std::memory_order_relaxed);
            // Keep the callback live while Stop() cancels the duplicated
            // control handle and waits at its join barrier.
            Sleep(1);
            if (pipe != INVALID_HANDLE_VALUE && pipe != nullptr) CloseHandle(pipe);
        });
        Check(started, "listener starts a unique overlapped pipe instance");
        if (!started) continue;
        Check((listener.LastCreateModeForTesting() & PIPE_REJECT_REMOTE_CLIENTS) != 0,
              "every listener instance is created with PIPE_REJECT_REMOTE_CLIENTS");

        std::vector<std::thread> clients;
        clients.reserve(kClientsPerIteration);
        for (size_t index = 0; index < kClientsPerIteration; ++index) {
            clients.emplace_back(ConnectAndDisconnect, pipeName,
                                 static_cast<uint32_t>((index + iteration) % 3));
        }

        // Stop is deliberately concurrent with connection callbacks and
        // pending ConnectNamedPipe operations. The implementation's shared
        // owners prove the cancellation registry cannot retain a raw HANDLE
        // after the callback has logically retired it (FF-POST-05).
        std::thread stopper([&listener, iteration] {
            Sleep((iteration % 4 == 0) ? 0 : 1);
            listener.Stop();
        });

        for (auto& client : clients) client.join();
        stopper.join();
        listener.Stop(); // idempotent second teardown exercises the barrier.
    }

    Check(callbackCount.load(std::memory_order_relaxed) > 0,
          "lifecycle stress accepted at least one connection callback");
}

void TestImmediateStopDuringPendingAccept() {
    constexpr uint32_t kIterations = 128;
    for (uint32_t iteration = 0; iteration < kIterations; ++iteration) {
        ffipc::PipeListener listener;
        const bool started = listener.Start(PendingStopPipeName(iteration), nullptr, [](HANDLE pipe) {
            if (pipe != INVALID_HANDLE_VALUE && pipe != nullptr) CloseHandle(pipe);
        });
        Check(started, "listener starts before immediate pending-accept stop");
        if (started) {
            // There is intentionally no client. Stop races the accept thread's
            // pending registration and ConnectNamedPipe initiation. The
            // listener's handshake must make this joinable without an
            // uncancelled overlapped wait (FF-POST-11).
            listener.Stop();
        }
    }
}

// Audit regression (engine.md P3): finished per-connection threads must be
// reaped by the accept loop instead of accumulating until Stop(). Sequential
// connect/disconnect churn must keep the retained-thread registry bounded.
void TestFinishedConnectionThreadsAreReaped() {
    constexpr uint32_t kIterations = 24;
    const std::wstring pipeName = L"\\\\.\\pipe\\FastFiles.ListenerReap." + std::to_wstring(GetCurrentProcessId());
    std::atomic<uint32_t> completedCallbacks{0};
    ffipc::PipeListener listener;
    const bool started = listener.Start(pipeName, nullptr, [&completedCallbacks](HANDLE pipe) {
        if (pipe != INVALID_HANDLE_VALUE && pipe != nullptr) CloseHandle(pipe);
        completedCallbacks.fetch_add(1, std::memory_order_release);
    });
    Check(started, "reap listener starts");
    if (!started) return;

    size_t maxObserved = 0;
    for (uint32_t iteration = 0; iteration < kIterations; ++iteration) {
        HANDLE client = ConnectPipeWithDeadline(pipeName, std::chrono::milliseconds(3000));
        const bool connected = client != INVALID_HANDLE_VALUE;
        Check(connected, "reap iteration connects a client");
        if (!connected) break;
        // Keep the client handle open until the server callback actually runs
        // and finishes; closing before ConnectNamedPipe completes can surface
        // ERROR_NO_DATA and skip callback creation altogether. The next
        // iteration's accept triggers lazy reaping of the finished thread.
        const uint32_t expectedCompleted = iteration + 1;
        const bool callbackCompleted = WaitUntil(std::chrono::seconds(5), [&] {
            return completedCallbacks.load(std::memory_order_acquire) >= expectedCompleted;
        });
        CloseHandle(client);
        Check(callbackCompleted, "reap iteration callback executes to completion");
        if (!callbackCompleted) break;
        maxObserved = std::max(maxObserved, listener.ConnectionThreadCountForTesting());
    }
    Check(completedCallbacks.load(std::memory_order_acquire) == kIterations,
          "all sequential churn callbacks executed");
    Check(maxObserved <= 2,
          "retained connection threads stay bounded under sequential churn");
    listener.Stop();
}

// Shutdown-termination regression: PipeListener::Stop() must return promptly
// when a connection callback's reader is BETWEEN frames rather than blocked in
// a read.
//
// CancelIoEx only cancels *pending* I/O. A reader that is busy in a dispatch
// step -- the service control loop runs durable scan/journal work here -- has
// no overlapped read outstanding, so the cancel is a no-op. Without a
// listener-owned shutdown event the reader then re-arms a fresh deadline read
// and Stop() blocks at its join barrier for that entire deadline (300 s for
// the service's kInboundIdleTimeout). Mirrors the EngineClient/UiServer
// shutdown-termination regressions.
void TestStopReleasesReaderParkedBetweenFrames() {
    static constexpr auto kReadDeadline = std::chrono::seconds(15);
    static constexpr auto kMaxStopDuration = std::chrono::seconds(8);
    static constexpr auto kBusyDispatchSlice = std::chrono::milliseconds(500);

    ffipc::PipeListener listener;
    const std::wstring pipeName =
        L"\\\\.\\pipe\\FastFiles.ListenerShutdownWake." + std::to_wstring(GetCurrentProcessId());
    std::atomic<bool> dispatchStarted{false};
    std::atomic<bool> readerObservedCancelled{false};

    const bool started = listener.Start(
        pipeName, nullptr,
        [&listener, &dispatchStarted, &readerObservedCancelled](HANDLE pipe) {
            dispatchStarted.store(true, std::memory_order_release);
            // Stand-in for the control loop's durable dispatch step: the reader
            // is busy and holds NO overlapped read, which is precisely the
            // window CancelIoEx cannot cover. Stop() runs during this slice.
            std::this_thread::sleep_for(kBusyDispatchSlice);
            ffipc::ReceivedFrame frame{};
            const ffipc::FrameReadStatus status = ffipc::ReadFrameOverlappedDetailed(
                pipe, listener.ShutdownEvent(), std::chrono::steady_clock::now() + kReadDeadline, &frame);
            readerObservedCancelled.store(status == ffipc::FrameReadStatus::Cancelled,
                                          std::memory_order_release);
            if (pipe != INVALID_HANDLE_VALUE && pipe != nullptr) {
                CloseHandle(pipe);
            }
        });
    Check(started, "shutdown-wake listener starts");
    if (!started) return;

    // Hold the client open and send nothing, so the peer is idle but connected.
    HANDLE client = ConnectPipeWithDeadline(pipeName, std::chrono::milliseconds(3000));
    Check(client != INVALID_HANDLE_VALUE, "shutdown-wake client connects");

    // Enter Stop() while the reader is mid-dispatch, with no I/O pending.
    const bool enteredDispatch = WaitUntil(std::chrono::seconds(5), [&] {
        return dispatchStarted.load(std::memory_order_acquire);
    });
    Check(enteredDispatch, "shutdown-wake dispatch step entered");

    const auto stopStart = std::chrono::steady_clock::now();
    listener.Stop();
    const auto stopElapsed = std::chrono::steady_clock::now() - stopStart;

    Check(stopElapsed < kMaxStopDuration,
          "listener Stop() releases a reader parked between frames promptly");
    Check(readerObservedCancelled.load(std::memory_order_acquire),
          "reader re-armed after dispatch observes Cancelled on listener shutdown");

    if (client != INVALID_HANDLE_VALUE) CloseHandle(client);
}

void TestConnectionCapAndThrowingCallbackIsolation() {
    const std::wstring pipeName =
        L"\\\\.\\pipe\\FastFiles.TestCap." + std::to_wstring(GetCurrentProcessId());
    ffipc::PipeListener listener;
    std::atomic<int> activeCount{0};
    std::atomic<int> maxObserved{0};
    std::atomic<bool> release{false};
    std::atomic<int> callIndex{0};
    std::atomic<bool> throwCallbackExited{false};

    const bool started = listener.Start(
        pipeName, nullptr,
        [&](HANDLE pipe) {
            const int idx = callIndex.fetch_add(1, std::memory_order_relaxed);
            if (idx == 0) {
                struct ExitSignal {
                    std::atomic<bool>& flag;
                    ~ExitSignal() { flag.store(true, std::memory_order_release); }
                } signal{throwCallbackExited};
                CloseHandle(pipe);
                throw std::runtime_error("simulated callback fault");
            }
            const int cur = activeCount.fetch_add(1, std::memory_order_acq_rel) + 1;
            int prev = maxObserved.load(std::memory_order_relaxed);
            while (cur > prev && !maxObserved.compare_exchange_weak(prev, cur)) {}
            while (!release.load(std::memory_order_acquire)) {
                Sleep(5);
            }
            activeCount.fetch_sub(1, std::memory_order_acq_rel);
            CloseHandle(pipe);
        },
        /*maxConcurrentConnections=*/2);
    Check(started, "capped listener starts cleanly");
    if (!started) return;

    auto isPeerDisconnected = [](HANDLE client) -> bool {
        DWORD avail = 0;
        return PeekNamedPipe(client, nullptr, 0, nullptr, &avail, nullptr) == FALSE;
    };

    // First client triggers a throwing callback -- listener must survive and keep accepting.
    // Keep c0 open until the callback unwinds so ConnectNamedPipe does not see
    // an already-closed peer (ERROR_NO_DATA) and skip invoking onConnect_.
    HANDLE c0 = ConnectPipeWithDeadline(pipeName, std::chrono::milliseconds(3000));
    Check(c0 != INVALID_HANDLE_VALUE, "client 0 connects before throwing callback");
    Check(WaitUntil(std::chrono::seconds(3), [&] {
              return throwCallbackExited.load(std::memory_order_acquire);
          }),
          "throwing callback executes and unwinds");
    if (c0 != INVALID_HANDLE_VALUE) CloseHandle(c0);

    // Fill the connection cap (2 active callbacks) deterministically so this
    // check cannot pass vacuously with maxObserved == 0 under ASan or CI load.
    HANDLE activeClients[2] = {INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE};
    const auto fillDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (int slot = 0; slot < 2; ++slot) {
        const int targetActive = slot + 1;
        while (std::chrono::steady_clock::now() < fillDeadline) {
            HANDLE h = ConnectPipeWithDeadline(pipeName, std::chrono::milliseconds(1000));
            if (h == INVALID_HANDLE_VALUE) {
                break;
            }
            const bool becameActive = WaitUntil(std::chrono::milliseconds(500), [&] {
                return activeCount.load(std::memory_order_acquire) >= targetActive || isPeerDisconnected(h);
            });
            if (becameActive && activeCount.load(std::memory_order_acquire) >= targetActive) {
                activeClients[slot] = h;
                break;
            }
            // Rare scheduling case: client 0's catch block had not yet erased
            // its connection handle before slot 1 connected. Retry once clear.
            CloseHandle(h);
            Sleep(5);
        }
    }
    Check(activeClients[0] != INVALID_HANDLE_VALUE && activeClients[1] != INVALID_HANDLE_VALUE &&
              activeCount.load(std::memory_order_acquire) == 2,
          "two concurrent clients fill the maxConcurrentConnections cap");

    // Connect 2 excess clients while the cap is full; both must be rejected by
    // the listener without ever entering the connection callback.
    HANDLE excessClients[2] = {INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE};
    for (int i = 0; i < 2; ++i) {
        excessClients[i] = ConnectPipeWithDeadline(pipeName, std::chrono::milliseconds(3000));
        Check(excessClients[i] != INVALID_HANDLE_VALUE, "excess client reaches listener transport");
    }
    for (int i = 0; i < 2; ++i) {
        if (excessClients[i] != INVALID_HANDLE_VALUE) {
            Check(WaitUntil(std::chrono::seconds(3), [&] { return isPeerDisconnected(excessClients[i]); }),
                  "excess client beyond maxConcurrentConnections is disconnected by listener");
        }
    }
    Check(maxObserved.load(std::memory_order_acquire) == 2,
          "PipeListener enforces maxConcurrentConnections cap at exactly 2");

    release.store(true, std::memory_order_release);
    for (HANDLE h : activeClients) {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    for (HANDLE h : excessClients) {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    listener.Stop();
}

} // namespace

int main() {
    fftest::ScopedTestAppDataSandbox appDataSandbox;
    Check(appDataSandbox.IsActive(), "pipe listener lifecycle test isolates LOCALAPPDATA/APPDATA in temp sandbox");
    TestImmediateStopDuringPendingAccept();
    TestConcurrentListenerLifecycle();
    TestFinishedConnectionThreadsAreReaped();
    TestStopReleasesReaderParkedBetweenFrames();
    TestConnectionCapAndThrowingCallbackIsolation();
    return FailureCount() == 0 ? 0 : 1;
}
