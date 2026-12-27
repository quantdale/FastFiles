#include "UsnJournalReader.h"

#include <winioctl.h>

#include <chrono>
#include <cstring>
#include <thread>
#include <unordered_map>
#include <vector>

#include "ffipc/PipeFraming.h"
#include "ffprotocol/Diagnostics.h"
#include "ffprotocol/Frame.h"
#include "ffprotocol/Records.h"

#include "MftParser.h"
#include "PrivilegeVerification.h"
#include "UsnRecordParser.h"
#include "WriteDeadline.h"

namespace ffindexsvc {

namespace {

constexpr uint32_t kBatchSize = 512;
static_assert(kBatchSize <= ffprotocol::kMaxBatchRecordCount,
              "kBatchSize must not exceed protocol kMaxBatchRecordCount");
constexpr size_t kReadBufferSize = 64 * 1024;
constexpr uint32_t kMaxMftRecordSize = 64 * 1024;
constexpr size_t kMftSequenceNumberOffset = 16;
constexpr std::chrono::milliseconds kIdlePollInterval{250};
constexpr std::chrono::milliseconds kIdlePollSliceInterval{25};
constexpr uint64_t kMftSegmentNumberMask = 0x0000FFFFFFFFFFFFull;
constexpr uint32_t kUsnReasonFileDelete = 0x00000200;

struct PendingUsnEntry {
    DecodedUsnRecord decoded{};
    size_t recordOffset = 0;
    bool superseded = false;
};

size_t MaxJournalBatchRecordsBytes(ffprotocol::ProtocolVersion negotiatedVersion) noexcept {
    size_t headerSize = sizeof(ffprotocol::JournalRecordBatchV3Header);
    if (negotiatedVersion.major == 1) {
        headerSize = sizeof(ffprotocol::JournalRecordBatchHeader);
    } else if (!ffprotocol::ProtocolSupportsAllocatedSize(negotiatedVersion)) {
        headerSize = sizeof(ffprotocol::JournalRecordBatchV2Header);
    }
    return static_cast<size_t>(ffprotocol::kMaxFrameSize)
        - sizeof(ffprotocol::FrameHeader)
        - headerSize
        - 1u;
}

size_t UsnDeltaWireSizeBytes(const ffprotocol::UsnDeltaV3& delta,
                             ffprotocol::ProtocolVersion negotiatedVersion) noexcept {
    size_t fixedSize = sizeof(ffprotocol::UsnDeltaFixedV3);
    if (negotiatedVersion.major == 1) {
        fixedSize = sizeof(ffprotocol::UsnDeltaFixedV1);
    } else if (!ffprotocol::ProtocolSupportsAllocatedSize(negotiatedVersion)) {
        fixedSize = sizeof(ffprotocol::UsnDeltaFixedV2);
    }
    return fixedSize + delta.fileName.size() * sizeof(char16_t);
}

class ScopedVolumeHandle {
public:
    explicit ScopedVolumeHandle(HANDLE handle) noexcept : handle_(handle) {}
    ~ScopedVolumeHandle() {
        if (valid()) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
    }
    ScopedVolumeHandle(const ScopedVolumeHandle&) = delete;
    ScopedVolumeHandle& operator=(const ScopedVolumeHandle&) = delete;
    HANDLE get() const noexcept { return handle_; }
    bool valid() const noexcept { return handle_ != INVALID_HANDLE_VALUE && handle_ != nullptr; }
private:
    HANDLE handle_;
};

bool IsRepresentableInLegacyV1(const ffprotocol::UsnDeltaV3& record) noexcept {
    if ((record.fixed.fieldMask & ~ffprotocol::kUsnFieldMaskAll) != 0) {
        return false;
    }
    const auto required = (record.fixed.reason & kUsnReasonFileDelete) != 0
        ? ffprotocol::kUsnFieldParentId | ffprotocol::kUsnFieldName
        : ffprotocol::kUsnFieldMaskRequiredForV1;
    return (record.fixed.fieldMask & required) == required;
}

bool SendJournalOpened(HANDLE pipe, std::mutex& writeMutex, ffprotocol::VolumeId volumeId, uint64_t journalId,
                        uint64_t currentUsn, std::atomic<bool>* transportFailed) {
    ffprotocol::UsnJournalOpenedPayload payload{volumeId, journalId, currentUsn};
    std::lock_guard<std::mutex> lock(writeMutex);
    return WriteFrameWithDeadline(pipe, static_cast<uint16_t>(ffprotocol::MessageType::UsnJournalOpened),
                                  &payload, sizeof(payload), transportFailed);
}

bool SendJournalBatch(HANDLE pipe, std::mutex& writeMutex, ffprotocol::VolumeId volumeId,
                      const std::vector<ffprotocol::UsnDeltaV3>& records, uint64_t latestUsn,
                      ffprotocol::ProtocolVersion negotiatedVersion, std::atomic<bool>* transportFailed) {
    if (negotiatedVersion.major == 1) {
        // A major-1 peer does not know message 19 or the V2 presence mask.
        // Never encode an absent V2 field as a legacy zero: omit a partial
        // non-delete update (the full reconciliation path will recover it)
        // while still advancing the journal position with an empty V1 batch.
        std::vector<ffprotocol::UsnDeltaV1> legacyRecords;
        legacyRecords.reserve(records.size());
        for (const auto& record : records) {
            if (IsRepresentableInLegacyV1(record)) {
                legacyRecords.push_back(ffprotocol::DowngradeUsnDeltaV3ToV1(record));
            }
        }
        uint32_t serializedCount = 0;
        const std::vector<uint8_t> serializedRecords = ffprotocol::SerializeUsnDeltaBatch(legacyRecords, &serializedCount);
        ffprotocol::JournalRecordBatchHeader header{};
        header.volumeId = volumeId;
        header.recordCount = serializedCount;
        header.latestUsn = latestUsn;

        const uint64_t totalPayloadSize =
            static_cast<uint64_t>(sizeof(header)) + serializedRecords.size();
        if (static_cast<uint64_t>(sizeof(ffprotocol::FrameHeader)) + totalPayloadSize > ffprotocol::kMaxFrameSize) {
            return false;
        }

        std::vector<uint8_t> payload;
        payload.reserve(static_cast<size_t>(totalPayloadSize));
        const auto* headerBytes = reinterpret_cast<const uint8_t*>(&header);
        payload.insert(payload.end(), headerBytes, headerBytes + sizeof(header));
        payload.insert(payload.end(), serializedRecords.begin(), serializedRecords.end());

        std::lock_guard<std::mutex> lock(writeMutex);
        return WriteFrameWithDeadline(pipe, static_cast<uint16_t>(ffprotocol::MessageType::JournalRecordBatch),
                                      payload.data(), static_cast<uint32_t>(payload.size()), transportFailed);
    }

    if (!ffprotocol::ProtocolSupportsAllocatedSize(negotiatedVersion)) {
        // A {2,0} peer understands the V2 presence mask (bits 0..6) but not the
        // V3 allocated-size field. Strip bit 7 cleanly via DowngradeUsnDeltaV3
        // so live updates still reach {2,0} peers with allocated size absent
        // (never zero-fabricated).
        std::vector<ffprotocol::UsnDeltaV2> v2Records;
        v2Records.reserve(records.size());
        for (const auto& record : records) {
            if ((record.fixed.fieldMask & ~ffprotocol::kUsnFieldMaskV3) == 0) {
                v2Records.push_back(ffprotocol::DowngradeUsnDeltaV3(record));
            }
        }
        uint32_t serializedCount = 0;
        const std::vector<uint8_t> serializedRecords = ffprotocol::SerializeUsnDeltaV2Batch(v2Records, &serializedCount);
        ffprotocol::JournalRecordBatchV2Header header{};
        header.volumeId = volumeId;
        header.recordCount = serializedCount;
        header.latestUsn = latestUsn;
        header.recordFormatVersion = 2;

        const uint64_t totalPayloadSize =
            static_cast<uint64_t>(sizeof(header)) + serializedRecords.size();
        if (static_cast<uint64_t>(sizeof(ffprotocol::FrameHeader)) + totalPayloadSize > ffprotocol::kMaxFrameSize) {
            return false;
        }

        std::vector<uint8_t> payload;
        payload.reserve(static_cast<size_t>(totalPayloadSize));
        const auto* headerBytes = reinterpret_cast<const uint8_t*>(&header);
        payload.insert(payload.end(), headerBytes, headerBytes + sizeof(header));
        payload.insert(payload.end(), serializedRecords.begin(), serializedRecords.end());

        std::lock_guard<std::mutex> lock(writeMutex);
        return WriteFrameWithDeadline(pipe, static_cast<uint16_t>(ffprotocol::MessageType::JournalRecordBatchV2),
                                      payload.data(), static_cast<uint32_t>(payload.size()), transportFailed);
    }

    uint32_t serializedCount = 0;
    const std::vector<uint8_t> serializedRecords = ffprotocol::SerializeUsnDeltaV3Batch(records, &serializedCount);

    ffprotocol::JournalRecordBatchV3Header header{};
    header.volumeId = volumeId;
    header.recordCount = serializedCount;
    header.latestUsn = latestUsn;
    header.recordFormatVersion = 3;

    const uint64_t totalPayloadSize =
        static_cast<uint64_t>(sizeof(header)) + serializedRecords.size();
    if (static_cast<uint64_t>(sizeof(ffprotocol::FrameHeader)) + totalPayloadSize > ffprotocol::kMaxFrameSize) {
        return false;
    }

    std::vector<uint8_t> payload;
    payload.reserve(static_cast<size_t>(totalPayloadSize));
    const auto* headerBytes = reinterpret_cast<const uint8_t*>(&header);
    payload.insert(payload.end(), headerBytes, headerBytes + sizeof(header));
    payload.insert(payload.end(), serializedRecords.begin(), serializedRecords.end());

    std::lock_guard<std::mutex> lock(writeMutex);
    return WriteFrameWithDeadline(pipe, static_cast<uint16_t>(ffprotocol::MessageType::JournalRecordBatchV3),
                                  payload.data(), static_cast<uint32_t>(payload.size()), transportFailed);
}

// Re-reads a changed file's current allowlisted fields via the same
// mechanism VolumeScanner.cpp uses, rather than trusting USN_RECORD's own
// truncated fields (tasks.md 5.3). Returns std::nullopt if the record can
// no longer be read this way (most commonly because it was deleted).
std::optional<ParsedMftRecord> TryReenrichFromMft(
    HANDLE volumeHandle, uint64_t fileReferenceNumber, uint32_t recordSize, uint32_t bytesPerSector,
    std::vector<uint8_t>& outputBuffer, std::vector<uint8_t>& scratch) {
    NTFS_FILE_RECORD_INPUT_BUFFER input{};
    input.FileReferenceNumber.QuadPart = static_cast<LONGLONG>(fileReferenceNumber);

    DWORD bytesReturned = 0;
    if (!DeviceIoControl(volumeHandle, FSCTL_GET_NTFS_FILE_RECORD, &input, sizeof(input), outputBuffer.data(),
                          static_cast<DWORD>(outputBuffer.size()), &bytesReturned, nullptr)) {
        return std::nullopt;
    }
    constexpr size_t kOutputHeaderBytes = offsetof(NTFS_FILE_RECORD_OUTPUT_BUFFER, FileRecordBuffer);
    if (bytesReturned < kOutputHeaderBytes) {
        return std::nullopt;
    }
    const auto* output = reinterpret_cast<const NTFS_FILE_RECORD_OUTPUT_BUFFER*>(outputBuffer.data());
    if ((static_cast<uint64_t>(output->FileReferenceNumber.QuadPart) & kMftSegmentNumberMask)
        != (fileReferenceNumber & kMftSegmentNumberMask)) {
        return std::nullopt;
    }
    const uint32_t returnedRecordLength = output->FileRecordLength;
    if (returnedRecordLength == 0 || returnedRecordLength > recordSize ||
        returnedRecordLength > static_cast<uint32_t>(bytesReturned - kOutputHeaderBytes)) {
        return std::nullopt;
    }
    std::memcpy(scratch.data(), output->FileRecordBuffer, returnedRecordLength);
    if (ApplyFixupAndValidate(scratch.data(), returnedRecordLength, bytesPerSector) != FixupResult::Ok) {
        return std::nullopt;
    }
    const uint16_t expectedSequence = static_cast<uint16_t>(fileReferenceNumber >> 48);
    if (expectedSequence != 0 && returnedRecordLength >= kMftSequenceNumberOffset + sizeof(uint16_t)) {
        uint16_t actualSequence = 0;
        std::memcpy(&actualSequence, scratch.data() + kMftSequenceNumberOffset, sizeof(actualSequence));
        if (actualSequence != expectedSequence) {
            return std::nullopt;
        }
    }
    return ParseMftAttributes(scratch.data(), returnedRecordLength);
}

// Queries the volume's USN journal, creating one first if the volume
// doesn't have an active journal yet (ERROR_JOURNAL_NOT_ACTIVE) -- the
// first time this volume is indexed, a journal must be brought into
// existence so future changes are tracked at all (task 5.1's "real USN
// journal reads" presumes one exists). Returns false if no journal data
// could be obtained either way.
bool QueryOrCreateUsnJournal(HANDLE volumeHandle, USN_JOURNAL_DATA_V0& journalData) {
    DWORD bytesReturned = 0;
    BOOL ok = DeviceIoControl(volumeHandle, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &journalData, sizeof(journalData),
                               &bytesReturned, nullptr);

    if (!ok && GetLastError() == ERROR_JOURNAL_NOT_ACTIVE) {
        CREATE_USN_JOURNAL_DATA createData{};
        createData.MaximumSize = 32ull * 1024 * 1024;
        createData.AllocationDelta = 4ull * 1024 * 1024;
        if (DeviceIoControl(volumeHandle, FSCTL_CREATE_USN_JOURNAL, &createData, sizeof(createData), nullptr, 0,
                             &bytesReturned, nullptr)) {
            ok = DeviceIoControl(volumeHandle, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &journalData, sizeof(journalData),
                                  &bytesReturned, nullptr);
        }
    }
    return ok != FALSE;
}

} // namespace

JournalStreamOutcome RunUsnJournalStream(
    HANDLE pipe, std::mutex& writeMutex, ffprotocol::VolumeId volumeId, wchar_t driveLetter, uint64_t resumeUsn,
    ffprotocol::ProtocolVersion negotiatedVersion, const std::atomic<bool>& shouldStop,
    std::atomic<bool>* transportFailed) {
    const wchar_t volumePath[] = {L'\\', L'\\', L'.', L'\\', driveLetter, L':', L'\0'};

    // SeBackupPrivilege must be explicitly enabled (not just held) for
    // FILE_FLAG_BACKUP_SEMANTICS to bypass the normal ACL check on a raw
    // volume open -- idempotent and cheap, ensured at every open site
    // rather than relying on service-startup ordering.
    if (!EnsureBackupPrivilegeEnabled()) {
        return JournalStreamOutcome::Ended;
    }

    ScopedVolumeHandle volumeHandle(CreateFileW(
        volumePath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (!volumeHandle.valid()) {
        return JournalStreamOutcome::Ended;
    }

    USN_JOURNAL_DATA_V0 journalData{};
    if (!QueryOrCreateUsnJournal(volumeHandle.get(), journalData)) {
        return JournalStreamOutcome::Ended;
    }

    if (!SendJournalOpened(pipe, writeMutex, volumeId, static_cast<uint64_t>(journalData.UsnJournalID),
                            static_cast<uint64_t>(journalData.NextUsn), transportFailed)) {
        return JournalStreamOutcome::Ended;
    }

    // FF-P1-30: record metadata-only journal-open evidence (volume path +
    // privilege state, zero file content) so privileged release qualification
    // can distinguish authenticated USN journal acquisition from MFT scan open.
    {
        const TokenPrivilegeState tokenState = CaptureTokenPrivilegeState();
        ffprotocol::DiagnosticEvent event{};
        event.category = ffprotocol::DiagnosticCategory::VolumeStateTransition;
        event.code = ffprotocol::DiagnosticCode::FFDIAG_RAW_VOLUME_OPEN;
        event.path = volumePath;
        event.state = L"usn-journal-opened";
        event.outcome = L"succeeded";
        event.accountName = tokenState.accountName;
        event.accountSid = tokenState.accountSid;
        event.privilegeHeld = tokenState.backupPrivilegeHeld;
        event.privilegeEnabled = tokenState.backupPrivilegeEnabled;
        event.errorCode = ERROR_SUCCESS;
        ffprotocol::AppendDiagnostic(event);
    }

    NTFS_VOLUME_DATA_BUFFER volumeData{};
    DWORD bytesReturned = 0;
    if (!DeviceIoControl(volumeHandle.get(), FSCTL_GET_NTFS_VOLUME_DATA, nullptr, 0, &volumeData, sizeof(volumeData),
                          &bytesReturned, nullptr)) {
        return JournalStreamOutcome::Ended;
    }
    const uint32_t recordSize = static_cast<uint32_t>(volumeData.BytesPerFileRecordSegment);
    const uint32_t bytesPerSector = static_cast<uint32_t>(volumeData.BytesPerSector);
    if (recordSize == 0 || recordSize > kMaxMftRecordSize || bytesPerSector == 0) {
        return JournalStreamOutcome::Ended;
    }
    std::vector<uint8_t> mftOutputBuffer(sizeof(NTFS_FILE_RECORD_OUTPUT_BUFFER) - 1 + recordSize);
    std::vector<uint8_t> mftScratch(recordSize);

    USN startUsn = static_cast<USN>(resumeUsn);
    std::vector<uint8_t> readBuffer(kReadBufferSize);
    std::vector<ffprotocol::UsnDeltaV3> batch;
    batch.reserve(kBatchSize);
    std::vector<PendingUsnEntry> pendingEntries;
    std::unordered_map<uint64_t, size_t> frnToPendingIndex;
    const size_t maxBatchRecordsBytes = MaxJournalBatchRecordsBytes(negotiatedVersion);
    uint64_t latestUsnInBatch = resumeUsn;
    JournalStreamOutcome outcome = JournalStreamOutcome::Ended;

    while (!shouldStop.load()) {
        READ_USN_JOURNAL_DATA_V0 readRequest{};
        readRequest.StartUsn = startUsn;
        readRequest.ReasonMask = 0xFFFFFFFF;
        readRequest.ReturnOnlyOnClose = FALSE;
        readRequest.Timeout = 0;
        readRequest.BytesToWaitFor = 0;
        readRequest.UsnJournalID = journalData.UsnJournalID;

        DWORD readBytesReturned = 0;
        if (!DeviceIoControl(volumeHandle.get(), FSCTL_READ_USN_JOURNAL, &readRequest, sizeof(readRequest), readBuffer.data(),
                              static_cast<DWORD>(readBuffer.size()), &readBytesReturned, nullptr)) {
            const DWORD error = GetLastError();
            if (error == ERROR_JOURNAL_ENTRY_DELETED || error == ERROR_INVALID_PARAMETER) {
                // D6/task 7.6: startUsn is no longer within the journal's
                // retained range (wrap, or the journal was deleted and
                // recreated) -- distinct from ordinary teardown so the
                // caller can tell the engine to fall back to a
                // reconciliation sweep rather than silently resume.
                outcome = JournalStreamOutcome::ResumePositionInvalid;
                break;
            }
            // A recreated/invalidated journal (or any other read failure)
            // ends this stream -- the engine detects the discontinuity
            // via a subsequent OpenUsnJournal reporting a different
            // JournalId (design.md D6), not via an in-band error here.
            break;
        }
        if (readBytesReturned < sizeof(USN)) {
            break; // malformed reply -- nothing safe to do but stop
        }

        USN nextUsn = 0;
        std::memcpy(&nextUsn, readBuffer.data(), sizeof(USN));

        // Pass 1: parse all valid USN records in this 64 KiB buffer and
        // deduplicate repeated 64-bit FRNs before firing any MFT IOCTLs.
        // Superseding the older slot in place while appending the newer entry
        // keeps chronological USN ordering intact (so latestUsnInBatch stays
        // monotonically non-decreasing) and preserves accumulated reason bits
        // (e.g., RENAME_NEW_NAME, FILE_DELETE) via bitwise OR.
        pendingEntries.clear();
        frnToPendingIndex.clear();
        size_t offset = sizeof(USN);
        while (offset + sizeof(USN_RECORD_COMMON_HEADER) <= readBytesReturned && !shouldStop.load()) {
            USN_RECORD_COMMON_HEADER common{};
            std::memcpy(&common, readBuffer.data() + offset, sizeof(common));
            if (common.RecordLength == 0 || common.RecordLength > readBytesReturned - offset) {
                break; // malformed trailing record -- stop parsing this read, next iteration continues from nextUsn
            }

            const auto decoded = DecodeUsnRecord(readBuffer.data() + offset, common.RecordLength);
            if (decoded) {
                DecodedUsnRecord merged = *decoded;
                const auto existingIt = frnToPendingIndex.find(merged.fileReferenceNumber);
                if (existingIt != frnToPendingIndex.end()) {
                    PendingUsnEntry& previous = pendingEntries[existingIt->second];
                    merged.reason |= previous.decoded.reason;
                    previous.superseded = true;
                    existingIt->second = pendingEntries.size();
                } else {
                    frnToPendingIndex.emplace(merged.fileReferenceNumber, pendingEntries.size());
                }
                pendingEntries.push_back(PendingUsnEntry{merged, offset, false});
            }

            offset += common.RecordLength;
        }

        // Pass 2: re-enrich each unique active FRN at most once via MFT, then
        // stream batched deltas.
        bool writeFailed = false;
        size_t batchSerializedBytes = 0;
        for (const auto& entry : pendingEntries) {
            if (shouldStop.load() || writeFailed) {
                break;
            }
            if (entry.superseded) {
                continue;
            }

            const DecodedUsnRecord& decoded = entry.decoded;
            ffprotocol::UsnDeltaV3 delta{};
            delta.fixed.usn = decoded.usn;
            delta.fixed.fileReferenceNumber = decoded.fileReferenceNumber;
            delta.fixed.parentFileReferenceNumber = decoded.parentFileReferenceNumber;
            delta.fixed.reason = decoded.reason;
            delta.fixed.timestamp = decoded.timestamp;

            std::optional<ParsedMftRecord> enriched;
            if ((decoded.reason & kUsnReasonFileDelete) == 0) {
                enriched = TryReenrichFromMft(volumeHandle.get(), decoded.fileReferenceNumber, recordSize,
                                              bytesPerSector, mftOutputBuffer, mftScratch);
            }
            if (enriched) {
                delta.fixed.parentFileReferenceNumber = enriched->parentFileReferenceNumber;
                delta.fixed.creationTime = enriched->creationTime;
                delta.fixed.lastModifiedTime = enriched->lastModifiedTime;
                delta.fixed.lastAccessTime = enriched->lastAccessTime;
                delta.fixed.sizeBytes = enriched->sizeBytes;
                delta.fixed.allocatedSizeBytes = enriched->allocatedSizeBytes;
                delta.fixed.fileAttributes = enriched->fileAttributes;
                delta.fileName = std::move(enriched->fileName);
                delta.fixed.fieldMask = ffprotocol::kUsnFieldParentId | ffprotocol::kUsnFieldName |
                                        ffprotocol::kUsnFieldSizeBytes | ffprotocol::kUsnFieldCreationTime |
                                        ffprotocol::kUsnFieldLastModifiedTime | ffprotocol::kUsnFieldLastAccessTime |
                                        ffprotocol::kUsnFieldAttributes | ffprotocol::kUsnFieldAllocatedSizeBytes;
            } else {
                delta.fixed.sizeBytes = 0;
                delta.fixed.fileAttributes = decoded.fileAttributes;
                delta.fixed.lastModifiedTime = decoded.timestamp;
                delta.fixed.fieldMask = ffprotocol::kUsnFieldParentId | ffprotocol::kUsnFieldName |
                                        ffprotocol::kUsnFieldLastModifiedTime | ffprotocol::kUsnFieldAttributes;
                const size_t charCount = decoded.fileNameLength / sizeof(char16_t);
                delta.fileName.resize(charCount);
                if (charCount > 0) {
                    std::memcpy(delta.fileName.data(), readBuffer.data() + entry.recordOffset + decoded.fileNameOffset,
                                charCount * sizeof(char16_t));
                }
            }
            delta.fixed.fileNameLengthChars = static_cast<uint16_t>(delta.fileName.size());

            if (ffprotocol::IsFileNameLengthValid(delta.fixed.fileNameLengthChars)) {
                const size_t deltaWireBytes = UsnDeltaWireSizeBytes(delta, negotiatedVersion);
                if (!batch.empty() &&
                    (batch.size() >= kBatchSize ||
                     deltaWireBytes > maxBatchRecordsBytes - batchSerializedBytes)) {
                    if (!SendJournalBatch(pipe, writeMutex, volumeId, batch, latestUsnInBatch,
                                          negotiatedVersion, transportFailed)) {
                        writeFailed = true;
                        break;
                    }
                    batch.clear();
                    batchSerializedBytes = 0;
                }
                batchSerializedBytes += deltaWireBytes;
                batch.push_back(std::move(delta));
                latestUsnInBatch = decoded.usn;
                if (batch.size() >= kBatchSize) {
                    if (!SendJournalBatch(pipe, writeMutex, volumeId, batch, latestUsnInBatch,
                                          negotiatedVersion, transportFailed)) {
                        writeFailed = true;
                        break;
                    }
                    batch.clear();
                    batchSerializedBytes = 0;
                }
            }
        }
        if (writeFailed) {
            break;
        }

        startUsn = nextUsn;

        if (!batch.empty()) {
            if (!SendJournalBatch(pipe, writeMutex, volumeId, batch, latestUsnInBatch, negotiatedVersion, transportFailed)) {
                break;
            }
            batch.clear();
        } else if (pendingEntries.empty()) {
            // Caught up to the journal's current end -- task 5.5 requires
            // not blocking indefinitely, so this is a short, cancellable
            // sleep rather than a tight poll loop or a blocking read.
            // Sliced so StopVolumeScan/CloseUsnJournal/disconnect (which
            // wait for this thread to join) aren't stuck behind a full
            // uninterruptible sleep.
            for (auto waited = std::chrono::milliseconds::zero();
                 waited < kIdlePollInterval && !shouldStop.load(); waited += kIdlePollSliceInterval) {
                std::this_thread::sleep_for(kIdlePollSliceInterval);
            }
        }
    }

    return outcome;
}

} // namespace ffindexsvc
