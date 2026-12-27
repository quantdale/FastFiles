#include "ffipc/PipeFraming.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <utility>

namespace ffipc {

namespace {

constexpr std::chrono::milliseconds kCancellationCollectionGrace{250};
constexpr size_t kMaximumQuarantinedOperations = 32;
constexpr size_t kInitialSlotBufferCapacity = 4096;

#if defined(FF_IPC_TESTING)
thread_local std::optional<uint32_t> gWriteFailureAfterBytesForTesting;
#endif

struct OverlappedOperation {
    OVERLAPPED overlapped{};
    HANDLE event = nullptr;
    std::unique_ptr<uint8_t[]> buffer;
    size_t bufferCapacity = 0;

    bool EnsureCapacity(size_t required) noexcept {
        if (required <= bufferCapacity) {
            return true;
        }
        size_t nextCapacity = bufferCapacity == 0 ? kInitialSlotBufferCapacity : bufferCapacity;
        while (nextCapacity < required) {
            if (nextCapacity >= ffprotocol::kMaxFrameSize) {
                nextCapacity = required;
                break;
            }
            nextCapacity = (std::min)(nextCapacity * 2, static_cast<size_t>(ffprotocol::kMaxFrameSize));
            if (nextCapacity < required && nextCapacity == ffprotocol::kMaxFrameSize) {
                nextCapacity = required;
                break;
            }
        }
        std::unique_ptr<uint8_t[]> next(new (std::nothrow) uint8_t[nextCapacity]);
        if (!next) {
            return false;
        }
        buffer = std::move(next);
        bufferCapacity = nextCapacity;
        return true;
    }

    ~OverlappedOperation() {
        if (event != nullptr) {
            CloseHandle(event);
        }
    }
};

void CloseOperationEvent(OverlappedOperation& operation) noexcept {
    if (operation.event != nullptr) {
        CloseHandle(operation.event);
        operation.event = nullptr;
    }
}

// A provider that ignores CancelIoEx must not be allowed to retain a stack
// OVERLAPPED, caller buffer, or event after this function returns. Normally
// cancellation completes within the bounded grace period and this collection
// stays empty. The intentionally process-lifetime-owned quarantine is bounded;
// reaching its cap fails closed rather than allowing unbounded memory/handle
// growth under repeated hostile pipe stalls.
std::mutex& QuarantineMutex() {
    static auto* mutex = new std::mutex();
    return *mutex;
}

std::vector<std::unique_ptr<OverlappedOperation>>& Quarantine() {
    static auto* operations = new std::vector<std::unique_ptr<OverlappedOperation>>();
    return *operations;
}

std::atomic<size_t>& QuarantinedCount() noexcept {
    static std::atomic<size_t> count{0};
    return count;
}

void ReapQuarantinedOperationsLocked(std::vector<std::unique_ptr<OverlappedOperation>>& operations) noexcept {
    for (auto it = operations.begin(); it != operations.end();) {
        if (WaitForSingleObject((*it)->event, 0) == WAIT_OBJECT_0) {
            CloseOperationEvent(*(*it));
            it = operations.erase(it);
        } else {
            ++it;
        }
    }
    QuarantinedCount().store(operations.size(), std::memory_order_release);
}

void ReapQuarantinedOperations() noexcept {
    if (QuarantinedCount().load(std::memory_order_acquire) == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(QuarantineMutex());
    ReapQuarantinedOperationsLocked(Quarantine());
}

// Returns false only when the bounded quarantine is full. In that case the
// operation is intentionally leaked for process lifetime below: freeing its
// buffer or event would be a use-after-free if the provider completes later.
bool QuarantineOperation(std::unique_ptr<OverlappedOperation>& operation) noexcept {
    std::lock_guard<std::mutex> lock(QuarantineMutex());
    auto& operations = Quarantine();
    ReapQuarantinedOperationsLocked(operations);
    if (operations.size() >= kMaximumQuarantinedOperations) {
        return false;
    }
    try {
        operations.push_back(std::move(operation));
        QuarantinedCount().store(operations.size(), std::memory_order_release);
        return true;
    } catch (...) {
        return false;
    }
}

// Reusable per-thread overlapped I/O slot (persistent manual-reset event +
// reusable scratch buffer). Detached and moved into global quarantine ONLY if
// an in-flight overlapped IRP fails to complete/cancel within the bounded
// grace period.
struct ThreadLocalOverlappedSlot {
    std::unique_ptr<OverlappedOperation> op;

    OverlappedOperation* Acquire(size_t requiredBytes) noexcept {
        if (!op) {
            std::unique_ptr<OverlappedOperation> created(new (std::nothrow) OverlappedOperation());
            if (!created) {
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                return nullptr;
            }
            created->event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (created->event == nullptr) {
                return nullptr;
            }
            op = std::move(created);
        }
        if (!op->EnsureCapacity(requiredBytes)) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
        return op.get();
    }
};

ThreadLocalOverlappedSlot& GetThreadOverlappedSlot() noexcept {
    thread_local ThreadLocalOverlappedSlot slot;
    return slot;
}

DWORD WaitMilliseconds(const std::chrono::steady_clock::time_point deadline) noexcept {
    if (deadline == std::chrono::steady_clock::time_point::max()) {
        return INFINITE;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
        return 0;
    }
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    return static_cast<DWORD>((std::min)(remaining, static_cast<long long>(INFINITE - 1)));
}

DWORD WaitForOperation(HANDLE operationEvent, HANDLE shutdownEvent, DWORD timeoutMs) noexcept {
    if (shutdownEvent == nullptr || shutdownEvent == INVALID_HANDLE_VALUE) {
        return WaitForSingleObject(operationEvent, timeoutMs);
    }
    HANDLE handles[2] = {operationEvent, shutdownEvent};
    return WaitForMultipleObjects(2, handles, FALSE, timeoutMs);
}

enum class CancelOutcome {
    CleanCancel,
    ConsumedBytes,
    Quarantined,
};

CancelOutcome CollectCancelledOperation(HANDLE pipeHandle,
                                        std::unique_ptr<OverlappedOperation>& operation) noexcept {
    CancelIoEx(pipeHandle, &operation->overlapped);
    const DWORD waitResult = WaitForSingleObject(
        operation->event, static_cast<DWORD>(kCancellationCollectionGrace.count()));
    if (waitResult == WAIT_OBJECT_0) {
        DWORD bytesTransferred = 0;
        const BOOL completedOk = GetOverlappedResult(pipeHandle, &operation->overlapped, &bytesTransferred, FALSE);
        ResetEvent(operation->event);
        if (completedOk && bytesTransferred > 0) {
            return CancelOutcome::ConsumedBytes;
        }
        return CancelOutcome::CleanCancel;
    }
    if (QuarantineOperation(operation)) {
        return CancelOutcome::Quarantined;
    }
    // Do not free state that the kernel may still reference. The caller must
    // abandon this pipe after the cap is reached; process teardown reclaims
    // the intentionally leaked event/buffer if the provider never completes.
    operation.release();
    return CancelOutcome::Quarantined;
}

// Named pipes in byte-stream mode can deliver a ReadFile completion short of
// the requested length; every read here must loop until exactly `size` bytes
// are collected or the pipe errors/disconnects.
bool ReadExact(HANDLE pipeHandle, void* buffer, uint32_t size) noexcept {
    uint8_t* cursor = static_cast<uint8_t*>(buffer);
    uint32_t remaining = size;
    while (remaining > 0) {
        DWORD bytesRead = 0;
        if (!ReadFile(pipeHandle, cursor, remaining, &bytesRead, nullptr) || bytesRead == 0) {
            return false;
        }
        cursor += bytesRead;
        remaining -= bytesRead;
    }
    return true;
}

bool ReadExactOverlappedToSlot(
    HANDLE pipeHandle, uint32_t size, HANDLE shutdownEvent,
    const std::chrono::steady_clock::time_point deadline, FrameReadStatus* outStatus,
    ThreadLocalOverlappedSlot& slot) noexcept {
    ReapQuarantinedOperations();
    OverlappedOperation* op = slot.Acquire(size);
    if (op == nullptr) {
        if (outStatus) *outStatus = FrameReadStatus::ResourceFailure;
        return false;
    }

    uint32_t totalRead = 0;
    while (totalRead < size) {
        op->overlapped = {};
        op->overlapped.hEvent = op->event;

        const uint32_t remaining = size - totalRead;
        DWORD bytesRead = 0;
        const BOOL completed = ReadFile(pipeHandle, op->buffer.get() + totalRead, remaining, &bytesRead,
                                        &op->overlapped);
        if (!completed) {
            const DWORD error = GetLastError();
            if (error != ERROR_IO_PENDING) {
                if (outStatus) {
                    *outStatus = (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED)
                        ? FrameReadStatus::Disconnected
                        : FrameReadStatus::IoError;
                }
                return false;
            }

            const DWORD waitResult = WaitForOperation(op->event, shutdownEvent, WaitMilliseconds(deadline));
            if (waitResult == WAIT_OBJECT_0) {
                if (!GetOverlappedResult(pipeHandle, &op->overlapped, &bytesRead, FALSE)) {
                    const DWORD resultError = GetLastError();
                    if (outStatus) {
                        if (resultError == ERROR_OPERATION_ABORTED) *outStatus = FrameReadStatus::Cancelled;
                        else if (resultError == ERROR_BROKEN_PIPE) *outStatus = FrameReadStatus::Disconnected;
                        else *outStatus = FrameReadStatus::IoError;
                    }
                    return false;
                }
            } else if (waitResult == WAIT_OBJECT_0 + 1) {
                CollectCancelledOperation(pipeHandle, slot.op);
                if (outStatus) *outStatus = FrameReadStatus::Cancelled;
                SetLastError(ERROR_OPERATION_ABORTED);
                return false;
            } else if (waitResult == WAIT_TIMEOUT) {
                const CancelOutcome cancelOutcome = CollectCancelledOperation(pipeHandle, slot.op);
                // Partial consumption before timeout, bytes transferred in the
                // timeout-vs-CancelIoEx race, or a quarantined IRP all mean
                // the byte-stream boundary is no longer trustworthy. Treat as
                // Disconnected rather than a retriable clean Timeout.
                const bool streamCompromised =
                    (totalRead != 0) || (cancelOutcome != CancelOutcome::CleanCancel);
                if (outStatus) {
                    *outStatus = streamCompromised ? FrameReadStatus::Disconnected : FrameReadStatus::Timeout;
                }
                SetLastError(streamCompromised ? ERROR_OPERATION_ABORTED : ERROR_TIMEOUT);
                return false;
            } else {
                CollectCancelledOperation(pipeHandle, slot.op);
                if (outStatus) *outStatus = FrameReadStatus::IoError;
                SetLastError(ERROR_IO_DEVICE);
                return false;
            }
        }
        if (bytesRead == 0) {
            if (outStatus) *outStatus = FrameReadStatus::Disconnected;
            SetLastError(ERROR_BROKEN_PIPE);
            return false;
        }
        totalRead += bytesRead;
    }
    if (outStatus) *outStatus = FrameReadStatus::Success;
    return true;
}

bool WriteExact(HANDLE pipeHandle, const void* buffer, uint32_t size) noexcept {
    const uint8_t* cursor = static_cast<const uint8_t*>(buffer);
    uint32_t remaining = size;
    while (remaining > 0) {
        DWORD bytesWritten = 0;
        if (!WriteFile(pipeHandle, cursor, remaining, &bytesWritten, nullptr) || bytesWritten == 0) {
            return false;
        }
        cursor += bytesWritten;
        remaining -= bytesWritten;
    }
    return true;
}

bool WriteExactOverlappedFromSlot(HANDLE pipeHandle, uint32_t size, HANDLE shutdownEvent,
                                  const std::chrono::steady_clock::time_point deadline,
                                  ThreadLocalOverlappedSlot& slot) noexcept {
    OverlappedOperation* op = slot.op.get();
    uint32_t offset = 0;
#if defined(FF_IPC_TESTING)
    const auto failureAfterBytes = gWriteFailureAfterBytesForTesting;
    gWriteFailureAfterBytesForTesting.reset();
#endif
    while (offset < size) {
        const uint32_t remaining = size - offset;
#if defined(FF_IPC_TESTING)
        uint32_t operationSize = remaining;
        if (failureAfterBytes) {
            if (offset >= *failureAfterBytes) {
                SetLastError(ERROR_WRITE_FAULT);
                return false;
            }
            operationSize = (std::min)(operationSize, *failureAfterBytes - offset);
        }
#else
        const uint32_t operationSize = remaining;
#endif
        op->overlapped = {};
        op->overlapped.hEvent = op->event;

        DWORD bytesWritten = 0;
        const BOOL completed = WriteFile(pipeHandle, op->buffer.get() + offset, operationSize, &bytesWritten,
                                         &op->overlapped);
        if (!completed) {
            const DWORD error = GetLastError();
            if (error != ERROR_IO_PENDING) {
                return false;
            }
            const DWORD waitResult = WaitForOperation(op->event, shutdownEvent, WaitMilliseconds(deadline));
            if (waitResult != WAIT_OBJECT_0) {
                const bool cancelledByShutdown = (waitResult == WAIT_OBJECT_0 + 1);
                const bool timedOut = (waitResult == WAIT_TIMEOUT);
                CollectCancelledOperation(pipeHandle, slot.op);
                if (cancelledByShutdown) {
                    SetLastError(ERROR_OPERATION_ABORTED);
                } else if (timedOut) {
                    // Mirror the read path: a write deadline expiry is a
                    // bounded-operation timeout, not a generic I/O error.
                    SetLastError(ERROR_TIMEOUT);
                }
                return false;
            }
            if (!GetOverlappedResult(pipeHandle, &op->overlapped, &bytesWritten, FALSE)) {
                return false;
            }
        }
        if (bytesWritten == 0) {
            return false;
        }
        offset += bytesWritten;
    }
    return true;
}

ffprotocol::FrameHeader MakeHeader(uint16_t messageType, uint32_t payloadSize) noexcept {
    ffprotocol::FrameHeader header{};
    header.totalLength = static_cast<uint32_t>(sizeof(ffprotocol::FrameHeader) + payloadSize);
    header.structVersion = ffprotocol::kCurrentStructVersion;
    header.messageType = messageType;
    return header;
}

} // namespace

std::optional<ReceivedFrame> ReadFrame(HANDLE pipeHandle) noexcept {
    ffprotocol::FrameHeader header{};
    if (!ReadExact(pipeHandle, &header, sizeof(header))) {
        return std::nullopt;
    }

    // Must be checked -- including in u64 arithmetic -- before any payload
    // buffer is sized from header data (spec "Oversized frame is
    // rejected"). structVersion is checked here too since it's the same
    // constant across both IPC seams; messageType validity is seam-specific
    // and left to the caller.
    if (!ffprotocol::IsFrameLengthValid(header.totalLength) || header.structVersion != ffprotocol::kCurrentStructVersion) {
        return std::nullopt;
    }

    ReceivedFrame frame;
    frame.header = header;
    const uint32_t payloadSize = header.totalLength - static_cast<uint32_t>(sizeof(header));
    try {
        frame.payload.resize(payloadSize);
    } catch (...) {
        return std::nullopt;
    }
    if (payloadSize > 0 && !ReadExact(pipeHandle, frame.payload.data(), payloadSize)) {
        return std::nullopt;
    }

    return frame;
}

FrameReadStatus ReadFrameOverlappedDetailed(
    HANDLE pipeHandle, HANDLE shutdownEvent,
    const std::chrono::steady_clock::time_point deadline, ReceivedFrame* outFrame) noexcept {
    if (outFrame == nullptr) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FrameReadStatus::ResourceFailure;
    }
    ThreadLocalOverlappedSlot& slot = GetThreadOverlappedSlot();
    FrameReadStatus headerStatus = FrameReadStatus::Success;
    if (!ReadExactOverlappedToSlot(pipeHandle, static_cast<uint32_t>(sizeof(ffprotocol::FrameHeader)),
                                   shutdownEvent, deadline, &headerStatus, slot)) {
        if (headerStatus == FrameReadStatus::Timeout) SetLastError(ERROR_TIMEOUT);
        else if (headerStatus == FrameReadStatus::Cancelled) SetLastError(ERROR_OPERATION_ABORTED);
        else if (headerStatus == FrameReadStatus::Disconnected) {
            const DWORD last = GetLastError();
            if (last == ERROR_TIMEOUT) SetLastError(ERROR_OPERATION_ABORTED);
            if (GetLastError() == 0 || GetLastError() == ERROR_SUCCESS) SetLastError(ERROR_BROKEN_PIPE);
        }
        return headerStatus;
    }
    ffprotocol::FrameHeader header{};
    std::memcpy(&header, slot.op->buffer.get(), sizeof(header));
    if (!ffprotocol::IsFrameLengthValid(header.totalLength) || header.structVersion != ffprotocol::kCurrentStructVersion) {
        SetLastError(ERROR_INVALID_DATA);
        return FrameReadStatus::InvalidFrame;
    }

    const uint32_t payloadSize = header.totalLength - static_cast<uint32_t>(sizeof(header));
    if (payloadSize > 0) {
        FrameReadStatus payloadStatus = FrameReadStatus::Success;
        if (!ReadExactOverlappedToSlot(pipeHandle, payloadSize, shutdownEvent, deadline, &payloadStatus, slot)) {
            if (payloadStatus == FrameReadStatus::Timeout) {
                // Payload timeout after header already consumed => framing
                // is lost. Treat as disconnect so caller cannot retry as if
                // at a fresh frame boundary.
                SetLastError(ERROR_OPERATION_ABORTED);
                return FrameReadStatus::Disconnected;
            }
            if (payloadStatus == FrameReadStatus::Cancelled) SetLastError(ERROR_OPERATION_ABORTED);
            return payloadStatus;
        }
        try {
            outFrame->payload.assign(slot.op->buffer.get(), slot.op->buffer.get() + payloadSize);
        } catch (...) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return FrameReadStatus::ResourceFailure;
        }
    } else {
        outFrame->payload.clear();
    }
    outFrame->header = header;
    SetLastError(ERROR_SUCCESS);
    return FrameReadStatus::Success;
}

std::optional<ReceivedFrame> ReadFrameOverlapped(
    HANDLE pipeHandle, HANDLE shutdownEvent,
    const std::chrono::steady_clock::time_point deadline) noexcept {
    ReceivedFrame frame;
    const FrameReadStatus status = ReadFrameOverlappedDetailed(pipeHandle, shutdownEvent, deadline, &frame);
    if (status == FrameReadStatus::Success) return frame;
    return std::nullopt;
}

std::optional<ReceivedFrame> ReadFrameOverlapped(
    HANDLE pipeHandle, const std::chrono::steady_clock::time_point deadline) noexcept {
    return ReadFrameOverlapped(pipeHandle, nullptr, deadline);
}

bool WriteFrame(HANDLE pipeHandle, uint16_t messageType, const void* payload, uint32_t payloadSize) noexcept {
    if (payloadSize > 0 && payload == nullptr) {
        return false;
    }
    const uint64_t totalLength64 = sizeof(ffprotocol::FrameHeader) + static_cast<uint64_t>(payloadSize);
    if (totalLength64 > ffprotocol::kMaxFrameSize) {
        return false;
    }

    const ffprotocol::FrameHeader header = MakeHeader(messageType, payloadSize);

    if (!WriteExact(pipeHandle, &header, sizeof(header))) {
        return false;
    }
    if (payloadSize > 0 && !WriteExact(pipeHandle, payload, payloadSize)) {
        return false;
    }
    return true;
}

bool WriteFrame(HANDLE pipeHandle, uint16_t messageType) noexcept {
    return WriteFrame(pipeHandle, messageType, nullptr, 0);
}

bool WriteFrameOverlapped(HANDLE pipeHandle, uint16_t messageType, const void* payload, uint32_t payloadSize,
                          HANDLE shutdownEvent,
                          const std::chrono::steady_clock::time_point deadline) noexcept {
    const uint64_t totalLength64 = sizeof(ffprotocol::FrameHeader) + static_cast<uint64_t>(payloadSize);
    if (totalLength64 > ffprotocol::kMaxFrameSize) {
        return false;
    }
    if (payloadSize > 0 && payload == nullptr) {
        return false;
    }

    ReapQuarantinedOperations();
    ThreadLocalOverlappedSlot& slot = GetThreadOverlappedSlot();
    const uint32_t totalLength = static_cast<uint32_t>(totalLength64);
    OverlappedOperation* op = slot.Acquire(totalLength);
    if (op == nullptr) {
        return false;
    }

    const ffprotocol::FrameHeader header = MakeHeader(messageType, payloadSize);
    std::memcpy(op->buffer.get(), &header, sizeof(header));
    if (payloadSize > 0) {
        std::memcpy(op->buffer.get() + sizeof(header), payload, payloadSize);
    }
    return WriteExactOverlappedFromSlot(pipeHandle, totalLength, shutdownEvent, deadline, slot);
}

bool WriteFrameOverlapped(HANDLE pipeHandle, uint16_t messageType, const void* payload, uint32_t payloadSize,
                          const std::chrono::steady_clock::time_point deadline) noexcept {
    return WriteFrameOverlapped(pipeHandle, messageType, payload, payloadSize, nullptr, deadline);
}

bool WriteFrameOverlapped(HANDLE pipeHandle, uint16_t messageType, const void* payload, uint32_t payloadSize) noexcept {
    return WriteFrameOverlapped(pipeHandle, messageType, payload, payloadSize, nullptr,
                                std::chrono::steady_clock::time_point::max());
}

bool WriteFrameOverlapped(HANDLE pipeHandle, uint16_t messageType, HANDLE shutdownEvent,
                          const std::chrono::steady_clock::time_point deadline) noexcept {
    return WriteFrameOverlapped(pipeHandle, messageType, nullptr, 0, shutdownEvent, deadline);
}

bool WriteFrameOverlapped(HANDLE pipeHandle, uint16_t messageType) noexcept {
    return WriteFrameOverlapped(pipeHandle, messageType, nullptr, 0);
}

#if defined(FF_IPC_TESTING)
namespace testing {
void FailNextOverlappedFrameWriteAfterBytes(const uint32_t byteCount) noexcept {
    gWriteFailureAfterBytesForTesting = byteCount;
}
} // namespace testing
#endif

} // namespace ffipc
