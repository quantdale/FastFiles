#include "VolumeScanner.h"

#include <winioctl.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <vector>

#include "ffprotocol/Diagnostics.h"
#include "ffprotocol/Frame.h"
#include "ffprotocol/Records.h"

#include "MftParser.h"
#include "PrivilegeVerification.h"
#include "UsnRecordParser.h"
#include "WriteDeadline.h"

namespace ffindexsvc {

namespace {

constexpr uint32_t kBatchSize = 1024;
static_assert(kBatchSize <= ffprotocol::kMaxBatchRecordCount,
              "kBatchSize must not exceed protocol kMaxBatchRecordCount");
constexpr size_t kEnumBufferSize = 64 * 1024;
constexpr size_t kSequentialReadBufferBytes = 4u * 1024u * 1024u;
constexpr uint32_t kMaxMftRecordSize = 64 * 1024;
constexpr uint64_t kMftSegmentNumberMask = 0x0000FFFFFFFFFFFFull;
constexpr uint64_t kNtfsRootSegmentNumber = 5ull;
constexpr uint64_t kNtfsFirstUserSegmentNumber = 16ull;
constexpr uint64_t kNtfsDefaultRootFrn = (5ull << 48) | kNtfsRootSegmentNumber;
constexpr size_t kMftSequenceNumberOffset = 16;

ffprotocol::MftRecordV2 BuildFallbackRootRecord() {
    ffprotocol::MftRecordV2 fallback{};
    fallback.fixed.fileReferenceNumber = kNtfsDefaultRootFrn;
    fallback.fixed.parentFileReferenceNumber = kNtfsDefaultRootFrn;
    fallback.fixed.creationTime = 0;
    fallback.fixed.lastModifiedTime = 0;
    fallback.fixed.lastAccessTime = 0;
    fallback.fixed.sizeBytes = 0;
    fallback.fixed.allocatedSizeBytes = 0;
    fallback.fixed.fileAttributes = FILE_ATTRIBUTE_DIRECTORY;
    fallback.fileName = u".";
    fallback.fixed.fileNameLengthChars = static_cast<uint16_t>(fallback.fileName.size());
    return fallback;
}

size_t MaxScanBatchRecordsBytes(ffprotocol::ProtocolVersion negotiatedVersion) noexcept {
    const size_t batchHeaderSize = ffprotocol::ProtocolSupportsAllocatedSize(negotiatedVersion)
        ? sizeof(ffprotocol::ScanRecordBatchV2Header)
        : sizeof(ffprotocol::ScanRecordBatchHeader);
    // Keep total frame size (FrameHeader + batch header + 8-byte cursor + records)
    // strictly below ffprotocol::kMaxFrameSize (1 MiB).
    return static_cast<size_t>(ffprotocol::kMaxFrameSize)
        - sizeof(ffprotocol::FrameHeader)
        - batchHeaderSize
        - sizeof(uint64_t)
        - 1u;
}

size_t RecordWireSizeBytes(const ffprotocol::MftRecordV2& record,
                           ffprotocol::ProtocolVersion negotiatedVersion) noexcept {
    const size_t fixedSize = ffprotocol::ProtocolSupportsAllocatedSize(negotiatedVersion)
        ? sizeof(ffprotocol::MftRecordFixedV2)
        : sizeof(ffprotocol::MftRecordFixedV1);
    return fixedSize + record.fileName.size() * sizeof(char16_t);
}

// Explicitly fetch NTFS volume root directory (MFT record #5) via
// FSCTL_GET_NTFS_FILE_RECORD so top-level entries always have a valid
// self-parented root entry even when FSCTL_ENUM_USN_DATA omits record #5.
// Falls back to synthesizing a valid root record (0x0005000000000005, ".")
// if record #5 cannot be read or parsed.
ffprotocol::MftRecordV2 FetchVolumeRootRecord(
    HANDLE volumeHandle, uint32_t recordSize, uint32_t bytesPerSector,
    std::vector<uint8_t>& outputBuffer, std::vector<uint8_t>& recordScratch) {
    NTFS_FILE_RECORD_INPUT_BUFFER input{};
    input.FileReferenceNumber.QuadPart = static_cast<LONGLONG>(kNtfsRootSegmentNumber);

    DWORD recordBytesReturned = 0;
    const BOOL ok = DeviceIoControl(
        volumeHandle, FSCTL_GET_NTFS_FILE_RECORD, &input, sizeof(input),
        outputBuffer.data(), static_cast<DWORD>(outputBuffer.size()),
        &recordBytesReturned, nullptr);
    constexpr size_t kOutputHeaderBytes = offsetof(NTFS_FILE_RECORD_OUTPUT_BUFFER, FileRecordBuffer);
    if (ok && recordBytesReturned >= kOutputHeaderBytes) {
        const auto* output = reinterpret_cast<const NTFS_FILE_RECORD_OUTPUT_BUFFER*>(outputBuffer.data());
        const uint32_t returnedRecordLength = output->FileRecordLength;
        if ((static_cast<uint64_t>(output->FileReferenceNumber.QuadPart) & kMftSegmentNumberMask)
                == kNtfsRootSegmentNumber &&
            returnedRecordLength > 0 && returnedRecordLength <= recordSize &&
            returnedRecordLength <= static_cast<uint32_t>(recordBytesReturned - kOutputHeaderBytes)) {
            std::memcpy(recordScratch.data(), output->FileRecordBuffer, returnedRecordLength);
            if (ApplyFixupAndValidate(recordScratch.data(), returnedRecordLength, bytesPerSector) == FixupResult::Ok) {
                uint16_t actualSequence = 0;
                if (returnedRecordLength >= kMftSequenceNumberOffset + sizeof(uint16_t)) {
                    std::memcpy(&actualSequence, recordScratch.data() + kMftSequenceNumberOffset,
                                sizeof(actualSequence));
                }
                if (auto parsed = ParseMftAttributes(recordScratch.data(), returnedRecordLength)) {
                    uint64_t rootFrn = kNtfsDefaultRootFrn;
                    if (actualSequence != 0) {
                        rootFrn = (static_cast<uint64_t>(actualSequence) << 48) | kNtfsRootSegmentNumber;
                    } else if ((parsed->parentFileReferenceNumber & kMftSegmentNumberMask)
                               == kNtfsRootSegmentNumber) {
                        rootFrn = parsed->parentFileReferenceNumber;
                    }

                    ffprotocol::MftRecordV2 root{};
                    root.fixed.fileReferenceNumber = rootFrn;
                    root.fixed.parentFileReferenceNumber = rootFrn;
                    root.fixed.creationTime = parsed->creationTime;
                    root.fixed.lastModifiedTime = parsed->lastModifiedTime;
                    root.fixed.lastAccessTime = parsed->lastAccessTime;
                    root.fixed.sizeBytes = 0;
                    root.fixed.allocatedSizeBytes = 0;
                    root.fixed.fileAttributes = parsed->fileAttributes | FILE_ATTRIBUTE_DIRECTORY;
                    root.fileName = parsed->fileName.empty() ? std::u16string(u".") : std::move(parsed->fileName);
                    root.fixed.fileNameLengthChars = static_cast<uint16_t>(root.fileName.size());
                    return root;
                }
            }
        }
    }

    return BuildFallbackRootRecord();
}

uint64_t DecodeCursor(const std::vector<uint8_t>& cursor) {
    if (cursor.size() != sizeof(uint64_t)) {
        return 0;
    }
    uint64_t value = 0;
    std::memcpy(&value, cursor.data(), sizeof(value));
    return value;
}

// allocated-size-storage-accuracy D3/2.4: V2 -> V1 MFT record downgrade for
// legacy peers. V1 cannot carry allocated size; dropping the field here is
// lossless for the peer's purposes (the field simply does not exist in its
// layout) -- unlike the USN presence-mask case there is no partial-update
// hazard because full scan records always carry both values.
ffprotocol::MftRecordFixedV1 DowngradeMftFixedV2(const ffprotocol::MftRecordFixedV2& fixed) noexcept {
    ffprotocol::MftRecordFixedV1 result{};
    result.fileReferenceNumber = fixed.fileReferenceNumber;
    result.parentFileReferenceNumber = fixed.parentFileReferenceNumber;
    result.creationTime = fixed.creationTime;
    result.lastModifiedTime = fixed.lastModifiedTime;
    result.lastAccessTime = fixed.lastAccessTime;
    result.sizeBytes = fixed.sizeBytes;
    result.fileAttributes = fixed.fileAttributes;
    result.fileNameLengthChars = fixed.fileNameLengthChars;
    return result;
}

bool SendScanBatchV1Direct(HANDLE pipe, std::mutex& writeMutex, ffprotocol::VolumeId volumeId,
                           const std::vector<ffprotocol::MftRecordV2>& records, uint64_t nextFileReference,
                           std::vector<uint8_t>& payloadBuffer, std::atomic<bool>* transportFailed) {
    size_t recordsBytes = 0;
    uint32_t serializedCount = 0;
    for (const auto& record : records) {
        if (!ffprotocol::IsFileNameLengthValid(record.fixed.fileNameLengthChars)
            || record.fixed.fileNameLengthChars != record.fileName.size()) {
            continue;
        }
        recordsBytes += sizeof(ffprotocol::MftRecordFixedV1) + record.fileName.size() * sizeof(char16_t);
        ++serializedCount;
    }
    if (serializedCount == 0 && !records.empty()) {
        return true;
    }

    ffprotocol::ScanRecordBatchHeader header{};
    header.volumeId = volumeId;
    header.recordCount = serializedCount;
    header.resumeCursorLengthBytes = static_cast<uint16_t>(sizeof(nextFileReference));

    const uint64_t totalPayloadSize =
        static_cast<uint64_t>(sizeof(header)) + sizeof(nextFileReference) + recordsBytes;
    if (static_cast<uint64_t>(sizeof(ffprotocol::FrameHeader)) + totalPayloadSize > ffprotocol::kMaxFrameSize) {
        return false;
    }

    payloadBuffer.resize(static_cast<size_t>(totalPayloadSize));
    uint8_t* dst = payloadBuffer.data();
    std::memcpy(dst, &header, sizeof(header));
    dst += sizeof(header);
    std::memcpy(dst, &nextFileReference, sizeof(nextFileReference));
    dst += sizeof(nextFileReference);

    for (const auto& record : records) {
        if (!ffprotocol::IsFileNameLengthValid(record.fixed.fileNameLengthChars)
            || record.fixed.fileNameLengthChars != record.fileName.size()) {
            continue;
        }
        const ffprotocol::MftRecordFixedV1 legacyFixed = DowngradeMftFixedV2(record.fixed);
        std::memcpy(dst, &legacyFixed, sizeof(legacyFixed));
        dst += sizeof(legacyFixed);
        const size_t nameBytes = record.fileName.size() * sizeof(char16_t);
        std::memcpy(dst, record.fileName.data(), nameBytes);
        dst += nameBytes;
    }

    std::lock_guard<std::mutex> lock(writeMutex);
    return WriteFrameWithDeadline(pipe, static_cast<uint16_t>(ffprotocol::MessageType::ScanRecordBatch),
                                  payloadBuffer.data(), static_cast<uint32_t>(payloadBuffer.size()), transportFailed);
}

// allocated-size-storage-accuracy D3/2.4: ScanRecordBatchV2 with
// MftRecordFixedV2 records (fixed layout + allocatedSizeBytes) for peers
// that negotiated protocol {2,1}+. Distinct message type + explicit
// recordFormatVersion so a legacy parser can never reinterpret the larger
// fixed records as the V1 layout.
bool SendScanBatchV2Direct(HANDLE pipe, std::mutex& writeMutex, ffprotocol::VolumeId volumeId,
                           const std::vector<ffprotocol::MftRecordV2>& records, uint64_t nextFileReference,
                           std::vector<uint8_t>& payloadBuffer, std::atomic<bool>* transportFailed) {
    size_t recordsBytes = 0;
    uint32_t serializedCount = 0;
    for (const auto& record : records) {
        if (!ffprotocol::IsFileNameLengthValid(record.fixed.fileNameLengthChars)
            || record.fixed.fileNameLengthChars != record.fileName.size()) {
            continue;
        }
        recordsBytes += sizeof(ffprotocol::MftRecordFixedV2) + record.fileName.size() * sizeof(char16_t);
        ++serializedCount;
    }
    if (serializedCount == 0 && !records.empty()) {
        return true;
    }

    ffprotocol::ScanRecordBatchV2Header header{};
    header.volumeId = volumeId;
    header.recordCount = serializedCount;
    header.resumeCursorLengthBytes = static_cast<uint16_t>(sizeof(nextFileReference));
    header.recordFormatVersion = 2;

    const uint64_t totalPayloadSize =
        static_cast<uint64_t>(sizeof(header)) + sizeof(nextFileReference) + recordsBytes;
    if (static_cast<uint64_t>(sizeof(ffprotocol::FrameHeader)) + totalPayloadSize > ffprotocol::kMaxFrameSize) {
        return false;
    }

    payloadBuffer.resize(static_cast<size_t>(totalPayloadSize));
    uint8_t* dst = payloadBuffer.data();
    std::memcpy(dst, &header, sizeof(header));
    dst += sizeof(header);
    std::memcpy(dst, &nextFileReference, sizeof(nextFileReference));
    dst += sizeof(nextFileReference);

    if (serializedCount == records.size()) {
        for (const auto& record : records) {
            std::memcpy(dst, &record.fixed, sizeof(record.fixed));
            dst += sizeof(record.fixed);
            const size_t nameBytes = record.fileName.size() * sizeof(char16_t);
            std::memcpy(dst, record.fileName.data(), nameBytes);
            dst += nameBytes;
        }
    } else {
        for (const auto& record : records) {
            if (!ffprotocol::IsFileNameLengthValid(record.fixed.fileNameLengthChars)
                || record.fixed.fileNameLengthChars != record.fileName.size()) {
                continue;
            }
            std::memcpy(dst, &record.fixed, sizeof(record.fixed));
            dst += sizeof(record.fixed);
            const size_t nameBytes = record.fileName.size() * sizeof(char16_t);
            std::memcpy(dst, record.fileName.data(), nameBytes);
            dst += nameBytes;
        }
    }

    std::lock_guard<std::mutex> lock(writeMutex);
    return WriteFrameWithDeadline(pipe, static_cast<uint16_t>(ffprotocol::MessageType::ScanRecordBatchV2),
                                  payloadBuffer.data(), static_cast<uint32_t>(payloadBuffer.size()), transportFailed);
}

bool SendScanComplete(HANDLE pipe, std::mutex& writeMutex, ffprotocol::VolumeId volumeId,
                      std::atomic<bool>* transportFailed) {
    ffprotocol::ScanCompletePayload payload{volumeId};
    std::lock_guard<std::mutex> lock(writeMutex);
    return WriteFrameWithDeadline(pipe, static_cast<uint16_t>(ffprotocol::MessageType::ScanComplete),
                                  &payload, sizeof(payload), transportFailed);
}

// legacy-protocol-correctness-and-raw-volume-cancellation-closure D3: every
// pre-enumeration failure path routes through the single terminal decision and
// maps its outcome onto the scan result. A peer that cannot parse ScanFailed
// receives no terminal -- FailureAbortedConnection tells the worker boundary
// to end the connection instead of emitting a false success. A stop that
// landed while the failing call was in progress wins: cancellation stays
// terminal-free, exactly as ScanOutput::Finish already treats it.
#if defined(FF_INDEXSVC_TESTING)
thread_local BeforeFailedScanTerminalForTesting gBeforeFailedScanTerminalForTesting;
#endif

ScanRunResult DeliverFailedScanTerminal(HANDLE pipe, std::mutex& writeMutex,
                                        ffprotocol::VolumeId volumeId,
                                        ffprotocol::ProtocolVersion negotiatedVersion,
                                        const std::atomic<bool>& shouldStop,
                                        std::atomic<bool>* transportFailed) {
#if defined(FF_INDEXSVC_TESTING)
    if (gBeforeFailedScanTerminalForTesting) {
        gBeforeFailedScanTerminalForTesting();
    }
#endif
    if (shouldStop.load()) {
        return ScanRunResult::Cancelled;
    }
    const ScanTerminalOutcome terminal =
        SendScanTerminal(pipe, writeMutex, volumeId, negotiatedVersion, false, transportFailed);
    if (terminal == ScanTerminalOutcome::TransportFailed) {
        return ScanRunResult::TransportFailed;
    }
    if (terminal == ScanTerminalOutcome::FailureNotRepresentable) {
        return ScanRunResult::FailureAbortedConnection;
    }
    return ScanRunResult::FailedTerminalDelivered;
}

class ScanOutput {
public:
    ScanOutput(HANDLE pipe, std::mutex& writeMutex, ffprotocol::VolumeId volumeId,
               ffprotocol::ProtocolVersion negotiatedVersion, const std::atomic<bool>& shouldStop,
               std::atomic<bool>* transportFailed)
        : pipe_(pipe), writeMutex_(writeMutex), volumeId_(volumeId), negotiatedVersion_(negotiatedVersion),
          shouldStop_(shouldStop), transportFailed_(transportFailed) {}

    bool SendBatch(const std::vector<ffprotocol::MftRecordV2>& records, uint64_t nextFileReference,
                   size_t knownWireBytes = 0) {
        if (records.empty()) {
            return SendSingleFrame(records, nextFileReference);
        }

        const size_t maxRecordsBytes = MaxScanBatchRecordsBytes(negotiatedVersion_);
        if (knownWireBytes > 0 &&
            records.size() <= ffprotocol::kMaxBatchRecordCount &&
            knownWireBytes <= maxRecordsBytes) {
            return SendSingleFrame(records, nextFileReference);
        }

        size_t totalWireBytes = 0;
        bool needsSplit = records.size() > ffprotocol::kMaxBatchRecordCount;
        if (!needsSplit) {
            for (const auto& record : records) {
                const size_t recordBytes = RecordWireSizeBytes(record, negotiatedVersion_);
                if (recordBytes > maxRecordsBytes - totalWireBytes) {
                    needsSplit = true;
                    break;
                }
                totalWireBytes += recordBytes;
            }
        }
        if (!needsSplit) {
            return SendSingleFrame(records, nextFileReference);
        }

        std::vector<ffprotocol::MftRecordV2> chunk;
        chunk.reserve(kBatchSize);
        size_t chunkBytes = 0;
        for (const auto& record : records) {
            const size_t recordBytes = RecordWireSizeBytes(record, negotiatedVersion_);
            if (!chunk.empty() &&
                (chunk.size() >= ffprotocol::kMaxBatchRecordCount ||
                 recordBytes > maxRecordsBytes - chunkBytes)) {
                if (!SendSingleFrame(chunk, nextFileReference)) {
                    return false;
                }
                chunk.clear();
                chunkBytes = 0;
            }
            chunk.push_back(record);
            chunkBytes += recordBytes;
        }
        if (!chunk.empty()) {
            return SendSingleFrame(chunk, nextFileReference);
        }
        return true;
    }

    bool Failed() const noexcept { return writeFailed_; }

    ScanRunResult Finish(bool enumerationFailed) {
        if (writeFailed_) {
            if (!shouldStop_.load()) {
                RecordFailureDiagnostic(L"scan-batch-write-failed", writeError_);
            }
            return ScanRunResult::TransportFailed;
        }
        if (shouldStop_.load()) {
            return ScanRunResult::Cancelled;
        }

        // PA-001: only a complete enumeration receives ScanComplete (or the
        // capability-gated ScanFailed); a terminal write error is fatal to
        // this stream and never gets retried on the same connection.
        const ScanTerminalOutcome terminal = SendScanTerminal(
            pipe_, writeMutex_, volumeId_, negotiatedVersion_, !enumerationFailed, transportFailed_);
        if (terminal == ScanTerminalOutcome::TransportFailed) {
            RecordFailureDiagnostic(L"scan-terminal-write-failed", GetLastError());
            return ScanRunResult::TransportFailed;
        }
        if (terminal == ScanTerminalOutcome::FailureNotRepresentable) {
            // legacy-protocol-correctness-and-raw-volume-cancellation-closure
            // D3: the negotiated peer cannot parse ScanFailed, so the honest
            // outcome is no terminal at all plus connection teardown.
            RecordFailureDiagnostic(L"scan-failure-not-representable-to-peer", ERROR_SUCCESS);
            return ScanRunResult::FailureAbortedConnection;
        }
        return enumerationFailed ? ScanRunResult::FailedTerminalDelivered : ScanRunResult::Completed;
    }

private:
    bool SendSingleFrame(const std::vector<ffprotocol::MftRecordV2>& records, uint64_t nextFileReference) {
        const bool sent = ffprotocol::ProtocolSupportsAllocatedSize(negotiatedVersion_)
            ? SendScanBatchV2Direct(pipe_, writeMutex_, volumeId_, records, nextFileReference,
                                    payloadBuffer_, transportFailed_)
            : SendScanBatchV1Direct(pipe_, writeMutex_, volumeId_, records, nextFileReference,
                                    payloadBuffer_, transportFailed_);
        if (!sent) {
            writeFailed_ = true;
            writeError_ = GetLastError();
        }
        return sent;
    }
    void RecordFailureDiagnostic(const wchar_t* state, DWORD error) const noexcept {
        try {
            ffprotocol::DiagnosticEvent event{};
            event.category = ffprotocol::DiagnosticCategory::IndexingError;
            event.code = ffprotocol::DiagnosticCode::FFDIAG_SCAN_FAILED;
            event.volumeId = std::to_wstring(volumeId_.value);
            event.state = state;
            event.errorCode = error;
            ffprotocol::AppendDiagnostic(event);
        } catch (...) { }
    }

    HANDLE pipe_;
    std::mutex& writeMutex_;
    ffprotocol::VolumeId volumeId_;
    ffprotocol::ProtocolVersion negotiatedVersion_;
    const std::atomic<bool>& shouldStop_;
    std::atomic<bool>* transportFailed_;
    std::vector<uint8_t> payloadBuffer_;
    bool writeFailed_ = false;
    DWORD writeError_ = ERROR_SUCCESS;
};

class ScopedVolumeHandle {
public:
    explicit ScopedVolumeHandle(HANDLE handle) noexcept : handle_(handle) {}
    ~ScopedVolumeHandle() { reset(); }

    ScopedVolumeHandle(const ScopedVolumeHandle&) = delete;
    ScopedVolumeHandle& operator=(const ScopedVolumeHandle&) = delete;

    HANDLE get() const noexcept { return handle_; }
    bool valid() const noexcept { return handle_ != INVALID_HANDLE_VALUE && handle_ != nullptr; }

    void reset() noexcept {
        if (valid()) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
    }

private:
    HANDLE handle_;
};

class BackgroundMode {
public:
    explicit BackgroundMode(bool enabled) : enabled_(enabled && SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN)) {}
    ~BackgroundMode() {
        if (enabled_) {
            SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
        }
    }

private:
    bool enabled_ = false;
};

// Fast sequential $MFT extent scanner for fresh full-volume scans
// (nextFileReference == 0): decodes MFT record #0's non-resident $DATA
// runlist via 1 FSCTL_GET_NTFS_FILE_RECORD and streams the $MFT extents in
// 4 MiB aligned ReadFile chunks instead of issuing one IOCTL per file.
// Returns std::nullopt if sequential scanning cannot start (or fails before
// any batch has been sent on the wire) so RunVolumeScan transparently falls
// back to FSCTL_ENUM_USN_DATA. Once at least one batch is sent, all terminal
// outcomes (completion, cancellation, transport error, or mid-stream I/O error)
// are returned directly.
std::optional<ScanRunResult> TryRunSequentialMftScan(
    ScopedVolumeHandle& volumeHandle,
    const NTFS_VOLUME_DATA_BUFFER& volumeData,
    uint32_t recordSize,
    uint32_t bytesPerSector,
    bool lowPriority,
    ffprotocol::ProtocolVersion negotiatedVersion,
    const std::atomic<bool>& shouldStop,
    std::vector<uint8_t>& outputBuffer,
    std::vector<uint8_t>& recordScratch,
    ScanOutput& scanOutput) {
    const uint32_t bytesPerCluster = static_cast<uint32_t>(volumeData.BytesPerCluster);
    const int64_t totalClustersSigned = volumeData.TotalClusters.QuadPart;
    const int64_t mftValidDataLengthSigned = volumeData.MftValidDataLength.QuadPart;
    if (bytesPerCluster == 0 || totalClustersSigned <= 0 || mftValidDataLengthSigned < 0) {
        return std::nullopt;
    }
    if ((bytesPerCluster % recordSize) != 0 && (recordSize % bytesPerCluster) != 0) {
        return std::nullopt;
    }
    if ((bytesPerCluster % bytesPerSector) != 0) {
        return std::nullopt;
    }

    const size_t alignUnit = (std::max)(static_cast<size_t>(bytesPerCluster), static_cast<size_t>(recordSize));
    if (alignUnit == 0 || alignUnit > kSequentialReadBufferBytes) {
        return std::nullopt;
    }
    const size_t readBufferBytes = (kSequentialReadBufferBytes / alignUnit) * alignUnit;
    if (readBufferBytes == 0) {
        return std::nullopt;
    }

    // Fetch MFT record #0 ($MFT) via a single FSCTL_GET_NTFS_FILE_RECORD.
    NTFS_FILE_RECORD_INPUT_BUFFER input{};
    input.FileReferenceNumber.QuadPart = 0;
    DWORD recordBytesReturned = 0;
    const BOOL gotMft0 = DeviceIoControl(
        volumeHandle.get(), FSCTL_GET_NTFS_FILE_RECORD, &input, sizeof(input),
        outputBuffer.data(), static_cast<DWORD>(outputBuffer.size()),
        &recordBytesReturned, nullptr);
    constexpr size_t kOutputHeaderBytes = offsetof(NTFS_FILE_RECORD_OUTPUT_BUFFER, FileRecordBuffer);
    if (!gotMft0 || recordBytesReturned < kOutputHeaderBytes) {
        return std::nullopt;
    }
    const auto* output = reinterpret_cast<const NTFS_FILE_RECORD_OUTPUT_BUFFER*>(outputBuffer.data());
    const uint32_t returnedRecordLength = output->FileRecordLength;
    if ((static_cast<uint64_t>(output->FileReferenceNumber.QuadPart) & kMftSegmentNumberMask) != 0 ||
        returnedRecordLength != recordSize ||
        returnedRecordLength > static_cast<uint32_t>(recordBytesReturned - kOutputHeaderBytes)) {
        return std::nullopt;
    }

    std::memcpy(recordScratch.data(), output->FileRecordBuffer, returnedRecordLength);
    if (ApplyFixupAndValidate(recordScratch.data(), returnedRecordLength, bytesPerSector) != FixupResult::Ok) {
        return std::nullopt;
    }

    const uint64_t totalClusters = static_cast<uint64_t>(totalClustersSigned);
    uint64_t mftDataSize = 0;
    const auto extentsOpt = ParseMftDataRuns(recordScratch.data(), returnedRecordLength, totalClusters, &mftDataSize);
    if (!extentsOpt || extentsOpt->empty()) {
        return std::nullopt;
    }

    const uint64_t maxBytesToScan = (mftValidDataLengthSigned > 0)
        ? (std::min)(mftDataSize, static_cast<uint64_t>(mftValidDataLengthSigned))
        : mftDataSize;
    const uint64_t alignedMaxBytesToScan = (maxBytesToScan / recordSize) * recordSize;
    if (alignedMaxBytesToScan < kNtfsFirstUserSegmentNumber * static_cast<uint64_t>(recordSize)) {
        return std::nullopt;
    }

    // Pre-validate every extent's byte offset/length against 64-bit signed
    // SetFilePointerEx limits, recordSize divisibility, and total coverage
    // before issuing any disk reads or sending any frames.
    uint64_t totalExtentBytes = 0;
    for (const MftExtent& extent : *extentsOpt) {
        if (extent.clusterCount == 0 ||
            extent.lcn > (std::numeric_limits<uint64_t>::max)() / bytesPerCluster ||
            extent.clusterCount > (std::numeric_limits<uint64_t>::max)() / bytesPerCluster) {
            return std::nullopt;
        }
        const uint64_t extentOffsetBytes = extent.lcn * bytesPerCluster;
        const uint64_t extentLengthBytes = extent.clusterCount * bytesPerCluster;
        if (extentOffsetBytes > static_cast<uint64_t>((std::numeric_limits<LONGLONG>::max)()) ||
            extentLengthBytes > static_cast<uint64_t>((std::numeric_limits<LONGLONG>::max)()) - extentOffsetBytes ||
            (extentLengthBytes % recordSize) != 0) {
            return std::nullopt;
        }
        if (extentLengthBytes > (std::numeric_limits<uint64_t>::max)() - totalExtentBytes) {
            return std::nullopt;
        }
        totalExtentBytes += extentLengthBytes;
    }
    if (totalExtentBytes < alignedMaxBytesToScan) {
        return std::nullopt;
    }

    if (shouldStop.load()) {
        volumeHandle.reset();
        return scanOutput.Finish(false);
    }

    std::vector<uint8_t> readBuffer(readBufferBytes);
    std::vector<ffprotocol::MftRecordV2> batch;
    batch.reserve(kBatchSize);
    const size_t maxBatchRecordsBytes = MaxScanBatchRecordsBytes(negotiatedVersion);
    size_t batchSerializedBytes = 0;

    bool anyBatchSent = false;
    bool writeFailed = false;
    bool readFailed = false;
    uint64_t recordIndex = 0;
    uint64_t bytesConsumed = 0;

    auto pushRecord = [&](ffprotocol::MftRecordV2&& record, uint64_t currentRecIdx, uint64_t nextRecIdx) -> bool {
        const size_t recordWireBytes = RecordWireSizeBytes(record, negotiatedVersion);
        if (!batch.empty() &&
            (batch.size() >= kBatchSize ||
             recordWireBytes > maxBatchRecordsBytes - batchSerializedBytes)) {
            anyBatchSent = true;
            if (!scanOutput.SendBatch(batch, currentRecIdx, batchSerializedBytes)) {
                writeFailed = true;
                return false;
            }
            batch.clear();
            batchSerializedBytes = 0;
        }
        batchSerializedBytes += recordWireBytes;
        batch.push_back(std::move(record));
        if (batch.size() >= kBatchSize) {
            anyBatchSent = true;
            if (!scanOutput.SendBatch(batch, nextRecIdx, batchSerializedBytes)) {
                writeFailed = true;
                return false;
            }
            batch.clear();
            batchSerializedBytes = 0;
        }
        return true;
    };

    for (const MftExtent& extent : *extentsOpt) {
        if (bytesConsumed >= alignedMaxBytesToScan || shouldStop.load() || writeFailed || readFailed) {
            break;
        }

        const uint64_t extentOffsetBytes = extent.lcn * bytesPerCluster;
        const uint64_t extentLengthBytes = extent.clusterCount * bytesPerCluster;

        LARGE_INTEGER seekPos{};
        seekPos.QuadPart = static_cast<LONGLONG>(extentOffsetBytes);
        if (!SetFilePointerEx(volumeHandle.get(), seekPos, nullptr, FILE_BEGIN)) {
            if (shouldStop.load()) {
                break;
            }
            if (!anyBatchSent) {
                return std::nullopt;
            }
            readFailed = true;
            break;
        }

        uint64_t extentBytesConsumed = 0;
        while (extentBytesConsumed < extentLengthBytes &&
               bytesConsumed < alignedMaxBytesToScan &&
               !shouldStop.load() && !writeFailed && !readFailed) {
            const uint64_t extentBytesRemaining = extentLengthBytes - extentBytesConsumed;
            const uint64_t remainingScanBytes = alignedMaxBytesToScan - bytesConsumed;
            const uint64_t bytesWanted = (std::min)(
                extentBytesRemaining,
                (std::min)(remainingScanBytes, static_cast<uint64_t>(readBufferBytes)));
            // Raw volume ReadFile requires sector-aligned read lengths; round
            // up to bytesPerSector (bounded by extentBytesRemaining and
            // readBufferBytes, both of which are cluster/sector aligned).
            const uint64_t sectorRem = bytesWanted % bytesPerSector;
            uint64_t readRequestBytes = (sectorRem == 0)
                ? bytesWanted
                : (bytesWanted + (static_cast<uint64_t>(bytesPerSector) - sectorRem));
            readRequestBytes = (std::min)(readRequestBytes, extentBytesRemaining);
            readRequestBytes = (std::min)(readRequestBytes, static_cast<uint64_t>(readBufferBytes));

            DWORD bytesRead = 0;
            const BOOL readOk = ReadFile(
                volumeHandle.get(), readBuffer.data(), static_cast<DWORD>(readRequestBytes),
                &bytesRead, nullptr);
            if (!readOk || bytesRead == 0 ||
                (bytesRead % bytesPerSector) != 0 ||
                (bytesRead % recordSize) != 0) {
                if (shouldStop.load()) {
                    break;
                }
                if (!anyBatchSent) {
                    return std::nullopt;
                }
                readFailed = true;
                break;
            }

            const size_t bytesToProcess = static_cast<size_t>(
                (std::min)(static_cast<uint64_t>(bytesRead), remainingScanBytes));
            for (size_t sliceOffset = 0; sliceOffset < bytesToProcess; sliceOffset += recordSize) {
                if (shouldStop.load() || writeFailed) {
                    break;
                }
                const uint64_t currentRecordIndex = recordIndex++;
                if (currentRecordIndex < kNtfsFirstUserSegmentNumber &&
                    currentRecordIndex != kNtfsRootSegmentNumber) {
                    continue;
                }

                uint8_t* slice = readBuffer.data() + sliceOffset;
                if (currentRecordIndex == kNtfsRootSegmentNumber) {
                    ffprotocol::MftRecordV2 rootRecord{};
                    bool parsedRoot = false;
                    if (ApplyFixupAndValidate(slice, recordSize, bytesPerSector) == FixupResult::Ok) {
                        uint16_t seqNum = 0;
                        std::memcpy(&seqNum, slice + kMftSequenceNumberOffset, sizeof(seqNum));
                        if (auto parsed = ParseMftAttributes(slice, recordSize)) {
                            uint64_t rootFrn = kNtfsDefaultRootFrn;
                            if (seqNum != 0) {
                                rootFrn = (static_cast<uint64_t>(seqNum) << 48) | kNtfsRootSegmentNumber;
                            } else if ((parsed->parentFileReferenceNumber & kMftSegmentNumberMask)
                                       == kNtfsRootSegmentNumber) {
                                rootFrn = parsed->parentFileReferenceNumber;
                            }
                            rootRecord.fixed.fileReferenceNumber = rootFrn;
                            rootRecord.fixed.parentFileReferenceNumber = rootFrn;
                            rootRecord.fixed.creationTime = parsed->creationTime;
                            rootRecord.fixed.lastModifiedTime = parsed->lastModifiedTime;
                            rootRecord.fixed.lastAccessTime = parsed->lastAccessTime;
                            rootRecord.fixed.sizeBytes = 0;
                            rootRecord.fixed.allocatedSizeBytes = 0;
                            rootRecord.fixed.fileAttributes = parsed->fileAttributes | FILE_ATTRIBUTE_DIRECTORY;
                            rootRecord.fileName = parsed->fileName.empty()
                                ? std::u16string(u".")
                                : std::move(parsed->fileName);
                            rootRecord.fixed.fileNameLengthChars = static_cast<uint16_t>(rootRecord.fileName.size());
                            parsedRoot = true;
                        }
                    }
                    if (!parsedRoot) {
                        rootRecord = BuildFallbackRootRecord();
                    }
                    if (!pushRecord(std::move(rootRecord), currentRecordIndex, recordIndex)) {
                        break;
                    }
                    continue;
                }

                if (ApplyFixupAndValidate(slice, recordSize, bytesPerSector) != FixupResult::Ok) {
                    continue;
                }

                uint16_t seqNum = 0;
                std::memcpy(&seqNum, slice + kMftSequenceNumberOffset, sizeof(seqNum));
                const uint64_t fullFrn = (static_cast<uint64_t>(seqNum) << 48) |
                                         (currentRecordIndex & kMftSegmentNumberMask);

                auto parsed = ParseMftAttributes(slice, recordSize);
                if (!parsed) {
                    continue;
                }

                ffprotocol::MftRecordV2 record{};
                record.fixed.fileReferenceNumber = fullFrn;
                record.fixed.parentFileReferenceNumber = parsed->parentFileReferenceNumber;
                record.fixed.creationTime = parsed->creationTime;
                record.fixed.lastModifiedTime = parsed->lastModifiedTime;
                record.fixed.lastAccessTime = parsed->lastAccessTime;
                record.fixed.sizeBytes = parsed->sizeBytes;
                record.fixed.allocatedSizeBytes = parsed->allocatedSizeBytes;
                record.fixed.fileAttributes = parsed->fileAttributes;
                record.fixed.fileNameLengthChars = static_cast<uint16_t>(parsed->fileName.size());
                record.fileName = std::move(parsed->fileName);

                if (!pushRecord(std::move(record), currentRecordIndex, recordIndex)) {
                    break;
                }
            }

            extentBytesConsumed += bytesRead;
            bytesConsumed += bytesToProcess;

            if (lowPriority && !shouldStop.load() && !writeFailed && !readFailed) {
                Sleep(1);
            }
        }
    }

    if (!batch.empty() && !writeFailed && !readFailed && !shouldStop.load()) {
        (void)scanOutput.SendBatch(batch, recordIndex, batchSerializedBytes);
    }

    volumeHandle.reset();
    return scanOutput.Finish(readFailed);
}

} // namespace

// legacy-protocol-correctness-and-raw-volume-cancellation-closure D3: the
// single terminal sender. A failed scan must never masquerade as a
// completion -- the engine treats ScanComplete as the authority to mark the
// volume indexed and to finalize reconciliation passes, which would delete
// rows a failed scan simply never reached. A peer older than {2,2} cannot
// parse ScanFailed, so a failed scan has no representable terminal for it:
// the caller writes nothing and ends the connection, and the engine's
// existing disconnect path refuses authority and recovers on a fresh
// connection (same shape as the silent-cancellation path).
// hardening-campaign Phase 7 H2 / legacy-protocol-correctness-and-raw-volume-
// cancellation-closure D3: declared in VolumeScanner.h so the worker boundary
// and the focused fixtures share one terminal decision; the ServiceConnection
// worker exception boundary deliberately appends no terminal (a possibly
// partial stream is connection-fatal).
ScanTerminalOutcome SendScanTerminal(HANDLE pipe, std::mutex& writeMutex, ffprotocol::VolumeId volumeId,
                                     ffprotocol::ProtocolVersion negotiatedVersion, bool success,
                                     std::atomic<bool>* transportFailed) {
    if (!success) {
        if (!ffprotocol::ProtocolSupportsScanFailure(negotiatedVersion)) {
            return ScanTerminalOutcome::FailureNotRepresentable;
        }
        ffprotocol::ScanFailedPayload payload{volumeId};
        std::lock_guard<std::mutex> lock(writeMutex);
        if (!WriteFrameWithDeadline(pipe, static_cast<uint16_t>(ffprotocol::MessageType::ScanFailed),
                                    &payload, sizeof(payload), transportFailed)) {
            return ScanTerminalOutcome::TransportFailed;
        }
        return ScanTerminalOutcome::FailureTerminalDelivered;
    }
    if (!SendScanComplete(pipe, writeMutex, volumeId, transportFailed)) {
        return ScanTerminalOutcome::TransportFailed;
    }
    return ScanTerminalOutcome::SuccessTerminalDelivered;
}

#if defined(FF_INDEXSVC_TESTING)
ScanRunResult RunSyntheticVolumeScanForTesting(
    HANDLE pipe, std::mutex& writeMutex, ffprotocol::VolumeId volumeId,
    ffprotocol::ProtocolVersion negotiatedVersion, const SyntheticScanSourceForTesting& source,
    const std::atomic<bool>& shouldStop, bool enumerationFailed,
    const BeforeScanTerminalForTesting& beforeTerminal, std::atomic<bool>* transportFailed) {
    ScanOutput output(pipe, writeMutex, volumeId, negotiatedVersion, shouldStop, transportFailed);
    if (!shouldStop.load()) {
        std::vector<ffprotocol::MftRecordV2> records;
        if (source(records) && !shouldStop.load()) {
            output.SendBatch(records, 0);
        }
    }
    if (!output.Failed() && !shouldStop.load() && beforeTerminal) {
        beforeTerminal();
    }
    return output.Finish(enumerationFailed);
}

void ThrowAfterVolumeHandleAcquiredForTesting(HANDLE handle) {
    ScopedVolumeHandle volumeHandle(handle);
    throw std::bad_alloc{};
}
#endif

ScanRunResult RunVolumeScan(
    HANDLE pipe, std::mutex& writeMutex, ffprotocol::VolumeId volumeId, wchar_t driveLetter,
    const std::vector<uint8_t>& resumeCursor, bool lowPriority,
    ffprotocol::ProtocolVersion negotiatedVersion, const std::atomic<bool>& shouldStop,
    std::atomic<bool>* transportFailed) {
    if (shouldStop.load()) {
        return ScanRunResult::Cancelled;
    }
    // THREAD_MODE_BACKGROUND lowers both CPU and I/O scheduling priority
    // for the lifetime of a reconciliation worker. It is thread-local, so
    // normal scans and journal readers remain responsive.
    BackgroundMode backgroundMode(lowPriority);
    const wchar_t volumePath[] = {L'\\', L'\\', L'.', L'\\', driveLetter, L':', L'\0'};

    // FILE_FLAG_BACKUP_SEMANTICS + an enabled SeBackupPrivilege is what
    // lets this open succeed without administrative rights (design.md D1
    // "SeBackupPrivilege only"). Holding the privilege is not enough --
    // it must be explicitly enabled, so ensure it (idempotent, cheap) at
    // every open site rather than relying on service-startup ordering.
    if (!EnsureBackupPrivilegeEnabled()) {
        const DWORD privilegeEnableError = GetLastError();
        const TokenPrivilegeState tokenState = CaptureTokenPrivilegeState();
        // Preserve the existing fail-closed behavior, but retain enough
        // evidence to distinguish a missing/disabled privilege from a raw
        // volume denial when the enable step itself prevented the open.
        LogRawVolumeOpenDiagnostic(
            volumePath, tokenState,
            ClassifyRawVolumeOpen(tokenState, false, privilegeEnableError), privilegeEnableError);
        return DeliverFailedScanTerminal(pipe, writeMutex, volumeId, negotiatedVersion, shouldStop,
                                         transportFailed);
    }
    // Capture the actual service token immediately before the raw-volume
    // open. The capture is observational and must not alter the call path.
    const TokenPrivilegeState tokenState = CaptureTokenPrivilegeState();
    ScopedVolumeHandle volumeHandle(CreateFileW(
        volumePath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    const bool volumeOpened = volumeHandle.valid();
    const DWORD volumeOpenError = volumeOpened ? ERROR_SUCCESS : GetLastError();
    LogRawVolumeOpenDiagnostic(volumePath, tokenState,
                               ClassifyRawVolumeOpen(tokenState, volumeOpened, volumeOpenError), volumeOpenError);
    if (!volumeOpened) {
        return DeliverFailedScanTerminal(pipe, writeMutex, volumeId, negotiatedVersion, shouldStop,
                                         transportFailed);
    }

    // Authoritative record/sector geometry comes from the volume itself,
    // never a hardcoded constant.
    NTFS_VOLUME_DATA_BUFFER volumeData{};
    DWORD bytesReturned = 0;
    if (!DeviceIoControl(volumeHandle.get(), FSCTL_GET_NTFS_VOLUME_DATA, nullptr, 0, &volumeData, sizeof(volumeData),
                           &bytesReturned, nullptr)) {
        volumeHandle.reset();
        return DeliverFailedScanTerminal(pipe, writeMutex, volumeId, negotiatedVersion, shouldStop,
                                         transportFailed);
    }

    const uint32_t recordSize = static_cast<uint32_t>(volumeData.BytesPerFileRecordSegment);
    const uint32_t bytesPerSector = static_cast<uint32_t>(volumeData.BytesPerSector);
    if (recordSize == 0 || recordSize > kMaxMftRecordSize || bytesPerSector == 0) {
        volumeHandle.reset();
        return DeliverFailedScanTerminal(pipe, writeMutex, volumeId, negotiatedVersion, shouldStop,
                                         transportFailed);
    }

    const size_t outputBufferSize = sizeof(NTFS_FILE_RECORD_OUTPUT_BUFFER) - 1 + recordSize;
    std::vector<uint8_t> outputBuffer(outputBufferSize);
    std::vector<uint8_t> recordScratch(recordSize);

    // allocated-size-storage-accuracy D3/2.4: one shared output path selects
    // the V2 record format for {2,1}+ peers and downgrades older peers to the
    // byte-compatible V1 format. The same output state also owns the
    // transport-fatal decision exercised by the portable synthetic fixture.
    ScanOutput scanOutput(pipe, writeMutex, volumeId, negotiatedVersion, shouldStop, transportFailed);

    // FSCTL_ENUM_USN_DATA returns the exact opaque file-reference value
    // required by its next call as the first 8 bytes of each output
    // buffer. Preserve it verbatim in the resume cursor.
    uint64_t nextFileReference = DecodeCursor(resumeCursor);
    if (nextFileReference == 0 && !shouldStop.load()) {
        if (const auto sequentialResult = TryRunSequentialMftScan(
                volumeHandle, volumeData, recordSize, bytesPerSector, lowPriority,
                negotiatedVersion, shouldStop, outputBuffer, recordScratch, scanOutput)) {
            return *sequentialResult;
        }
    }

    std::vector<uint8_t> enumBuffer(kEnumBufferSize);
    std::vector<ffprotocol::MftRecordV2> batch;
    batch.reserve(kBatchSize);
    const size_t maxBatchRecordsBytes = MaxScanBatchRecordsBytes(negotiatedVersion);
    size_t batchSerializedBytes = 0;

    bool rootEmitted = false;
    if (nextFileReference == 0 && !shouldStop.load()) {
        // Explicitly emit the NTFS volume root directory (MFT record #5) at
        // the start of a full scan because FSCTL_ENUM_USN_DATA commonly omits
        // system record #5, which would otherwise orphan top-level children.
        ffprotocol::MftRecordV2 rootRecord = FetchVolumeRootRecord(
            volumeHandle.get(), recordSize, bytesPerSector, outputBuffer, recordScratch);
        batchSerializedBytes += RecordWireSizeBytes(rootRecord, negotiatedVersion);
        batch.push_back(std::move(rootRecord));
        rootEmitted = true;
    }

    size_t recordsSinceYield = 0;
    bool writeFailed = false;
    bool enumerationEnded = false;
    bool enumerationFailed = false;

    while (!enumerationEnded && !shouldStop.load() && !writeFailed) {
        MFT_ENUM_DATA_V0 enumData{};
        const uint64_t bufferStartFileReference = nextFileReference;
        enumData.StartFileReferenceNumber = nextFileReference;
        enumData.LowUsn = 0;
        enumData.HighUsn = MAXLONGLONG;

        DWORD enumBytesReturned = 0;
        if (!DeviceIoControl(volumeHandle.get(), FSCTL_ENUM_USN_DATA, &enumData, sizeof(enumData), enumBuffer.data(),
                              static_cast<DWORD>(enumBuffer.size()), &enumBytesReturned, nullptr)) {
            // index-durability-false-success-closure 2.2: ERROR_HANDLE_EOF
            // is the expected terminal condition (the enumeration reached
            // the end of the MFT). Any other failure -- I/O error, journal
            // gone, disk pulled -- is an incomplete scan, not a
            // completion: it stops the same way (never retried forever)
            // but the terminal message distinguishes the two.
            enumerationEnded = true;
            enumerationFailed = GetLastError() != ERROR_HANDLE_EOF;
            break;
        }
        if (enumBytesReturned < sizeof(uint64_t)) {
            // Degenerate reply with no cursor: cannot resume and cannot be
            // trusted as a full enumeration -- treat as a failure, not an
            // silent completion.
            enumerationEnded = true;
            enumerationFailed = true;
            break;
        }

        uint64_t bufferNextFileReference = 0;
        std::memcpy(&bufferNextFileReference, enumBuffer.data(), sizeof(bufferNextFileReference));

        bool bufferHadRecords = false;
        size_t offset = sizeof(uint64_t);
        while (offset + sizeof(USN_RECORD_COMMON_HEADER) <= enumBytesReturned && !shouldStop.load() && !writeFailed) {
            USN_RECORD_COMMON_HEADER common{};
            std::memcpy(&common, enumBuffer.data() + offset, sizeof(common));
            if (common.RecordLength == 0 || offset + common.RecordLength > enumBytesReturned) {
                break; // malformed trailing record -- stop consuming this buffer
            }
            const auto decodedUsn = DecodeUsnRecord(enumBuffer.data() + offset, common.RecordLength);
            bufferHadRecords = true;
            offset += common.RecordLength;
            if (!decodedUsn) {
                continue;
            }
            if (lowPriority && ++recordsSinceYield >= 128) {
                Sleep(1); // pace every enumerated record, including entries that vanish or fail validation
                recordsSinceYield = 0;
            }

            const uint64_t frn = decodedUsn->fileReferenceNumber;
            if (rootEmitted && (frn & kMftSegmentNumberMask) == kNtfsRootSegmentNumber) {
                continue; // volume root record #5 was already emitted at scan start
            }
            NTFS_FILE_RECORD_INPUT_BUFFER input{};
            input.FileReferenceNumber.QuadPart = static_cast<LONGLONG>(frn);

            DWORD recordBytesReturned = 0;
            const BOOL ok = DeviceIoControl(
                volumeHandle.get(), FSCTL_GET_NTFS_FILE_RECORD, &input, sizeof(input), outputBuffer.data(),
                static_cast<DWORD>(outputBuffer.size()), &recordBytesReturned, nullptr);
            if (!ok) {
                // tasks.md 4.3: a single unreadable/vanished record
                // (deleted between the enumeration and this fetch) is
                // skipped, not treated as fatal to the whole scan.
                continue;
            }
            constexpr size_t kOutputHeaderBytes = offsetof(NTFS_FILE_RECORD_OUTPUT_BUFFER, FileRecordBuffer);
            if (recordBytesReturned < kOutputHeaderBytes) {
                continue;
            }

            const auto* output = reinterpret_cast<const NTFS_FILE_RECORD_OUTPUT_BUFFER*>(outputBuffer.data());
            if ((static_cast<uint64_t>(output->FileReferenceNumber.QuadPart) & kMftSegmentNumberMask)
                != (frn & kMftSegmentNumberMask)) {
                continue;
            }
            const uint32_t returnedRecordLength = output->FileRecordLength;
            if (returnedRecordLength == 0 || returnedRecordLength > recordSize ||
                returnedRecordLength > static_cast<uint32_t>(recordBytesReturned - kOutputHeaderBytes)) {
                continue;
            }

            // Fixup mutates in place -- copy into scratch so a bad record
            // never corrupts our own read buffer's next iteration.
            std::memcpy(recordScratch.data(), output->FileRecordBuffer, returnedRecordLength);
            const FixupResult fixupResult = ApplyFixupAndValidate(recordScratch.data(), returnedRecordLength, bytesPerSector);
            if (fixupResult != FixupResult::Ok) {
                continue;
            }
            // Verify 16-bit MFT SequenceNumber when the FRN carries one so a
            // reused MFT slot cannot alias a vanished file's FRN.
            const uint16_t expectedSequence = static_cast<uint16_t>(frn >> 48);
            if (expectedSequence != 0 && returnedRecordLength >= kMftSequenceNumberOffset + sizeof(uint16_t)) {
                uint16_t actualSequence = 0;
                std::memcpy(&actualSequence, recordScratch.data() + kMftSequenceNumberOffset, sizeof(actualSequence));
                if (actualSequence != expectedSequence) {
                    continue;
                }
            }
            auto parsed = ParseMftAttributes(recordScratch.data(), returnedRecordLength);
            if (!parsed) {
                continue;
            }

            ffprotocol::MftRecordV2 record{};
            record.fixed.fileReferenceNumber = frn;
            record.fixed.parentFileReferenceNumber = parsed->parentFileReferenceNumber;
            record.fixed.creationTime = parsed->creationTime;
            record.fixed.lastModifiedTime = parsed->lastModifiedTime;
            record.fixed.lastAccessTime = parsed->lastAccessTime;
            record.fixed.sizeBytes = parsed->sizeBytes;
            record.fixed.allocatedSizeBytes = parsed->allocatedSizeBytes;
            record.fixed.fileAttributes = parsed->fileAttributes;
            record.fixed.fileNameLengthChars = static_cast<uint16_t>(parsed->fileName.size());
            record.fileName = std::move(parsed->fileName);

            const size_t recordWireBytes = RecordWireSizeBytes(record, negotiatedVersion);
            if (!batch.empty() &&
                (batch.size() >= kBatchSize ||
                 recordWireBytes > maxBatchRecordsBytes - batchSerializedBytes)) {
                // A mid-buffer cursor stays at the buffer start. A crash
                // can replay a bounded prefix, which ingestion safely
                // upserts; advancing to the buffer's next cursor here
                // could skip records not processed yet.
                writeFailed = !scanOutput.SendBatch(batch, bufferStartFileReference, batchSerializedBytes);
                batch.clear();
                batchSerializedBytes = 0;
                if (writeFailed) {
                    break;
                }
            }
            batchSerializedBytes += recordWireBytes;
            batch.push_back(std::move(record));
            if (batch.size() >= kBatchSize) {
                writeFailed = !scanOutput.SendBatch(batch, bufferStartFileReference, batchSerializedBytes);
                batch.clear();
                batchSerializedBytes = 0;
            }
        }
        // The buffer is consumed (or abandoned on cancellation); advance
        // the cursor past it entirely -- including buffers whose records
        // were ALL skipped (an empty batch is still sent then, purely to
        // move the resume cursor), so a resumed scan never re-fetches the
        // same already-visited, already-rejected records forever. On a
        // mid-buffer stop the cursor only advances past the entries
        // actually processed.
        const bool bufferAbandoned = shouldStop.load() || writeFailed;
        if (!bufferAbandoned && !bufferHadRecords && bufferNextFileReference <= nextFileReference) {
            // No records and no forward progress -- treat as end of the
            // enumeration rather than spinning on the same position.
            enumerationEnded = true;
            break;
        }
        if (!bufferAbandoned) {
            nextFileReference = bufferNextFileReference;
        }

        if (!bufferAbandoned && bufferHadRecords) {
            if (batch.empty() || batch.size() >= kBatchSize) {
                writeFailed = !scanOutput.SendBatch(batch, nextFileReference);
                batch.clear();
                batchSerializedBytes = 0;
            }
        }
    }

    if (!batch.empty() && !writeFailed && !shouldStop.load() && !enumerationFailed) {
        writeFailed = !scanOutput.SendBatch(batch, nextFileReference, batchSerializedBytes);
    }

    volumeHandle.reset();

    // A failed batch may have left a partial frame on the byte stream. The
    // output state therefore returns TransportFailed without appending a
    // terminal; ServiceConnection closes this connection before reconnect.
    return scanOutput.Finish(enumerationFailed);
}

#if defined(FF_INDEXSVC_TESTING)
ScanRunResult RunVolumeScanWithFailureHookForTesting(
    HANDLE pipe, std::mutex& writeMutex, ffprotocol::VolumeId volumeId, wchar_t driveLetter,
    const std::vector<uint8_t>& resumeCursor, bool lowPriority,
    ffprotocol::ProtocolVersion negotiatedVersion, const std::atomic<bool>& shouldStop,
    const BeforeFailedScanTerminalForTesting& beforeFailure, std::atomic<bool>* transportFailed) {
    gBeforeFailedScanTerminalForTesting = beforeFailure;
    const ScanRunResult result = RunVolumeScan(pipe, writeMutex, volumeId, driveLetter, resumeCursor, lowPriority,
                                               negotiatedVersion, shouldStop, transportFailed);
    gBeforeFailedScanTerminalForTesting = nullptr;
    return result;
}
#endif

} // namespace ffindexsvc
