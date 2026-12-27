#include "ffprotocol/Records.h"
#include <cstdint>
#include <cstring>

namespace ffprotocol {

bool IsFileNameLengthValid(uint16_t lengthChars) noexcept {
    return lengthChars >= 1 && lengthChars <= kMaxFileNameLengthChars;
}

bool IsBatchCountPlausible(uint32_t declaredCount, size_t payloadSize, size_t fixedRecordSize) noexcept {
    if (declaredCount > kMaxBatchRecordCount) {
        return false;
    }
    const uint64_t minPossibleSize =
        static_cast<uint64_t>(declaredCount) * (static_cast<uint64_t>(fixedRecordSize) + sizeof(char16_t));
    return minPossibleSize <= static_cast<uint64_t>(payloadSize);
}

namespace {

template <typename RecordT, typename FixedValidator>
std::optional<std::vector<RecordT>> ParseBatchDirect(
    const uint8_t* payload, size_t payloadSize, uint32_t declaredCount, FixedValidator&& validateFixed) {
    using FixedT = decltype(RecordT::fixed);
    if (payload == nullptr && payloadSize != 0) {
        return std::nullopt;
    }
    if (!IsBatchCountPlausible(declaredCount, payloadSize, sizeof(FixedT))) {
        return std::nullopt;
    }

    std::vector<RecordT> records;
    try {
        records.reserve(declaredCount);
    } catch (...) {
        return std::nullopt;
    }

    const uint8_t* cursor = payload;
    size_t remaining = payloadSize;
    for (uint32_t i = 0; i < declaredCount; ++i) {
        if (sizeof(FixedT) > remaining) {
            return std::nullopt;
        }
        FixedT fixed;
        std::memcpy(&fixed, cursor, sizeof(FixedT));
        cursor += sizeof(FixedT);
        remaining -= sizeof(FixedT);

        if (!IsFileNameLengthValid(fixed.fileNameLengthChars) || !validateFixed(fixed)) {
            return std::nullopt;
        }
        const size_t fileNameBytes = static_cast<size_t>(fixed.fileNameLengthChars) * sizeof(char16_t);
        if (fileNameBytes > remaining) {
            return std::nullopt;
        }

        if ((reinterpret_cast<uintptr_t>(cursor) % alignof(char16_t)) == 0) {
            records.push_back(RecordT{
                fixed,
                std::u16string(reinterpret_cast<const char16_t*>(cursor), fixed.fileNameLengthChars)});
        } else {
            std::u16string fileName(fixed.fileNameLengthChars, u'\0');
            std::memcpy(fileName.data(), cursor, fileNameBytes);
            records.push_back(RecordT{fixed, std::move(fileName)});
        }
        cursor += fileNameBytes;
        remaining -= fileNameBytes;
    }

    // Every declared record must exactly consume the payload -- trailing
    // bytes indicate a mismatch between declared count and actual data.
    if (remaining != 0) {
        return std::nullopt;
    }

    return records;
}

} // namespace

std::optional<std::vector<MftRecordV1>> ParseMftBatch(
    const uint8_t* payload, size_t payloadSize, uint32_t declaredCount) {
    return ParseBatchDirect<MftRecordV1>(payload, payloadSize, declaredCount, [](const MftRecordFixedV1&) noexcept {
        return true;
    });
}

std::optional<std::vector<MftRecordV2>> ParseMftBatchV2(
    const uint8_t* payload, size_t payloadSize, uint32_t declaredCount) {
    return ParseBatchDirect<MftRecordV2>(payload, payloadSize, declaredCount, [](const MftRecordFixedV2&) noexcept {
        return true;
    });
}

std::optional<std::vector<UsnDeltaV1>> ParseUsnDeltaBatch(
    const uint8_t* payload, size_t payloadSize, uint32_t declaredCount) {
    return ParseBatchDirect<UsnDeltaV1>(payload, payloadSize, declaredCount, [](const UsnDeltaFixedV1&) noexcept {
        return true;
    });
}

std::optional<std::vector<UsnDeltaV2>> ParseUsnDeltaV2Batch(
    const uint8_t* payload, size_t payloadSize, uint32_t declaredCount) {
    return ParseBatchDirect<UsnDeltaV2>(payload, payloadSize, declaredCount, [](const UsnDeltaFixedV2& fixed) noexcept {
        return (fixed.fieldMask & ~kUsnFieldMaskV2) == 0;
    });
}

std::optional<std::vector<UsnDeltaV3>> ParseUsnDeltaV3Batch(
    const uint8_t* payload, size_t payloadSize, uint32_t declaredCount) {
    return ParseBatchDirect<UsnDeltaV3>(payload, payloadSize, declaredCount, [](const UsnDeltaFixedV3& fixed) noexcept {
        return (fixed.fieldMask & ~kUsnFieldMaskAll) == 0;
    });
}

UsnDeltaV2 UpgradeUsnDeltaV1(const UsnDeltaV1& record) {
    UsnDeltaV2 result{};
    result.fixed.usn = record.fixed.usn;
    result.fixed.fileReferenceNumber = record.fixed.fileReferenceNumber;
    result.fixed.parentFileReferenceNumber = record.fixed.parentFileReferenceNumber;
    result.fixed.reason = record.fixed.reason;
    result.fixed.timestamp = record.fixed.timestamp;
    result.fixed.lastModifiedTime = record.fixed.timestamp;
    result.fixed.sizeBytes = record.fixed.sizeBytes;
    result.fixed.fileAttributes = record.fixed.fileAttributes;
    result.fixed.fieldMask = kUsnFieldParentId | kUsnFieldName | kUsnFieldSizeBytes |
                             kUsnFieldLastModifiedTime | kUsnFieldAttributes;
    result.fixed.fileNameLengthChars = record.fixed.fileNameLengthChars;
    result.fileName = record.fileName;
    return result;
}

UsnDeltaV1 DowngradeUsnDeltaV2(const UsnDeltaV2& record) {
    UsnDeltaV1 result{};
    result.fixed.usn = record.fixed.usn;
    result.fixed.fileReferenceNumber = record.fixed.fileReferenceNumber;
    result.fixed.parentFileReferenceNumber = record.fixed.parentFileReferenceNumber;
    result.fixed.reason = record.fixed.reason;
    result.fixed.timestamp = record.fixed.timestamp;
    result.fixed.sizeBytes = record.fixed.sizeBytes;
    result.fixed.fileAttributes = record.fixed.fileAttributes;
    result.fixed.fileNameLengthChars = record.fixed.fileNameLengthChars;
    result.fileName = record.fileName;
    return result;
}

UsnDeltaV3 UpgradeUsnDeltaV2(const UsnDeltaV2& record) {
    UsnDeltaV3 result{};
    result.fixed.usn = record.fixed.usn;
    result.fixed.fileReferenceNumber = record.fixed.fileReferenceNumber;
    result.fixed.parentFileReferenceNumber = record.fixed.parentFileReferenceNumber;
    result.fixed.reason = record.fixed.reason;
    result.fixed.timestamp = record.fixed.timestamp;
    result.fixed.creationTime = record.fixed.creationTime;
    result.fixed.lastModifiedTime = record.fixed.lastModifiedTime;
    result.fixed.lastAccessTime = record.fixed.lastAccessTime;
    result.fixed.sizeBytes = record.fixed.sizeBytes;
    result.fixed.fileAttributes = record.fixed.fileAttributes;
    result.fixed.fieldMask = record.fixed.fieldMask & kUsnFieldMaskV2; // allocated bit absent -- V2 cannot carry it
    result.fixed.fileNameLengthChars = record.fixed.fileNameLengthChars;
    result.fileName = record.fileName;
    return result;
}

bool IsRepresentableInUsnV2(const UsnDeltaV3& record) noexcept {
    if ((record.fixed.fieldMask & ~kUsnFieldMaskAll) != 0) {
        return false;
    }
    // A V2 peer has no way to carry authoritative allocated size. Omitting
    // the update (non-delete; recovered by reconciliation) is the only
    // safe representation -- zero-filling would fabricate data.
    return (record.fixed.fieldMask & kUsnFieldAllocatedSizeBytes) == 0;
}

UsnDeltaV2 DowngradeUsnDeltaV3(const UsnDeltaV3& record) {
    UsnDeltaV2 result{};
    result.fixed.usn = record.fixed.usn;
    result.fixed.fileReferenceNumber = record.fixed.fileReferenceNumber;
    result.fixed.parentFileReferenceNumber = record.fixed.parentFileReferenceNumber;
    result.fixed.reason = record.fixed.reason;
    result.fixed.timestamp = record.fixed.timestamp;
    result.fixed.creationTime = record.fixed.creationTime;
    result.fixed.lastModifiedTime = record.fixed.lastModifiedTime;
    result.fixed.lastAccessTime = record.fixed.lastAccessTime;
    result.fixed.sizeBytes = record.fixed.sizeBytes;
    result.fixed.fileAttributes = record.fixed.fileAttributes;
    result.fixed.fieldMask = record.fixed.fieldMask & kUsnFieldMaskV2; // strip V3-only allocated-size bit
    result.fixed.fileNameLengthChars = record.fixed.fileNameLengthChars;
    result.fileName = record.fileName;
    return result;
}

UsnDeltaV1 DowngradeUsnDeltaV3ToV1(const UsnDeltaV3& record) {
    UsnDeltaV1 result{};
    result.fixed.usn = record.fixed.usn;
    result.fixed.fileReferenceNumber = record.fixed.fileReferenceNumber;
    result.fixed.parentFileReferenceNumber = record.fixed.parentFileReferenceNumber;
    result.fixed.reason = record.fixed.reason;
    result.fixed.timestamp = record.fixed.timestamp;
    result.fixed.sizeBytes = record.fixed.sizeBytes;
    result.fixed.fileAttributes = record.fixed.fileAttributes;
    result.fixed.fileNameLengthChars = record.fixed.fileNameLengthChars;
    result.fileName = record.fileName;
    return result;
}

namespace {

template <typename RecordT>
std::vector<uint8_t> SerializeBatch(const std::vector<RecordT>& records, uint32_t* outSerializedCount) {
    size_t total = 0;
    uint32_t serializedCount = 0;
    for (const auto& record : records) {
        if (!IsFileNameLengthValid(record.fixed.fileNameLengthChars)
            || record.fixed.fileNameLengthChars != record.fileName.size()) {
            continue;
        }
        total += sizeof(record.fixed) + record.fileName.size() * sizeof(char16_t);
        ++serializedCount;
    }

    if (outSerializedCount != nullptr) {
        *outSerializedCount = serializedCount;
    }
    if (total == 0) {
        return {};
    }

    std::vector<uint8_t> out(total);
    uint8_t* dst = out.data();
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
            if (!IsFileNameLengthValid(record.fixed.fileNameLengthChars)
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
    return out;
}

} // namespace

std::vector<uint8_t> SerializeMftBatch(const std::vector<MftRecordV1>& records, uint32_t* outSerializedCount) {
    return SerializeBatch(records, outSerializedCount);
}

std::vector<uint8_t> SerializeMftBatchV2(const std::vector<MftRecordV2>& records, uint32_t* outSerializedCount) {
    return SerializeBatch(records, outSerializedCount);
}

std::vector<uint8_t> SerializeUsnDeltaBatch(const std::vector<UsnDeltaV1>& records, uint32_t* outSerializedCount) {
    return SerializeBatch(records, outSerializedCount);
}

std::vector<uint8_t> SerializeUsnDeltaV2Batch(const std::vector<UsnDeltaV2>& records, uint32_t* outSerializedCount) {
    return SerializeBatch(records, outSerializedCount);
}

std::vector<uint8_t> SerializeUsnDeltaV3Batch(const std::vector<UsnDeltaV3>& records, uint32_t* outSerializedCount) {
    return SerializeBatch(records, outSerializedCount);
}

} // namespace ffprotocol
