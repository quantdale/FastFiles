#include "MftParser.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace ffindexsvc {

namespace {

uint16_t ReadU16(const uint8_t* p) {
    uint16_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
uint32_t ReadU32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
uint64_t ReadU64(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

constexpr uint16_t kFileRecordInUseFlag = 0x0001;
constexpr uint16_t kFileRecordDirectoryFlag = 0x0002;
constexpr uint32_t kFileAttributeDirectory = 0x00000010;

// FILE_RECORD_SEGMENT_HEADER field byte offsets (stable since NTFS's
// original NT4 on-disk format; the version-dependent trailing fields
// this parser doesn't need are ignored).
constexpr size_t kOffsetSignature = 0;
constexpr size_t kOffsetUpdateSeqArrayOffset = 4;
constexpr size_t kOffsetUpdateSeqArraySize = 6;
constexpr size_t kOffsetFirstAttributeOffset = 20;
constexpr size_t kOffsetFlags = 22;
constexpr size_t kOffsetBytesInUse = 24;
constexpr size_t kOffsetBaseFileRecordSegment = 32;
constexpr size_t kMinimumMftRecordHeaderSize = 48;

constexpr uint64_t kMftSegmentNumberMask = 0x0000FFFFFFFFFFFFull;

constexpr uint32_t kAttributeTypeStandardInformation = 0x10;
constexpr uint32_t kAttributeTypeAttributeList = 0x20;
constexpr uint32_t kAttributeTypeFileName = 0x30;
constexpr uint32_t kAttributeTypeData = 0x80;
constexpr uint32_t kAttributeTypeEnd = 0xFFFFFFFFu;

constexpr size_t kMaxMftDataRunExtents = 65536;

constexpr uint16_t kAttributeFlagCompressed = 0x0001;
constexpr uint16_t kAttributeFlagSparse = 0x8000;

constexpr uint8_t kFileNameNamespaceDos = 2;

} // namespace

FixupResult ApplyFixupAndValidate(uint8_t* record, size_t recordSize, uint32_t bytesPerSector) {
    // NTFS's protection stride is fixed at 512 bytes, including on 4Kn
    // volumes. Volume geometry must not change which tails are validated.
    constexpr size_t kUpdateSequenceStride = 512;
    constexpr size_t kMinimumHeaderSize = kOffsetBytesInUse + sizeof(uint32_t);
    if (record == nullptr || bytesPerSector == 0 || recordSize < kUpdateSequenceStride
        || recordSize % kUpdateSequenceStride != 0) {
        return FixupResult::Malformed;
    }
    if (std::memcmp(record + kOffsetSignature, "FILE", 4) != 0) {
        return FixupResult::NotAFileRecord;
    }

    const uint16_t flags = ReadU16(record + kOffsetFlags);
    if ((flags & kFileRecordInUseFlag) == 0) {
        return FixupResult::NotInUse;
    }

    const uint16_t usaOffset = ReadU16(record + kOffsetUpdateSeqArrayOffset);
    const uint16_t usaSize = ReadU16(record + kOffsetUpdateSeqArraySize); // includes the USN entry itself
    const size_t usaEnd = static_cast<size_t>(usaOffset) + static_cast<size_t>(usaSize) * sizeof(uint16_t);
    if (usaOffset < kMinimumHeaderSize || usaOffset % sizeof(uint16_t) != 0
        || usaSize < 2 || usaEnd > kUpdateSequenceStride - sizeof(uint16_t)) {
        return FixupResult::Malformed;
    }

    const size_t sectorCount = recordSize / kUpdateSequenceStride;
    if (sectorCount + 1 != usaSize) {
        return FixupResult::Malformed;
    }

    const uint8_t* usa = record + usaOffset;
    const uint16_t usn = ReadU16(usa);

    bool protectedOnDisk = true;
    bool alreadyRestored = true;
    for (size_t sector = 0; sector < sectorCount; ++sector) {
        const size_t lastTwoBytesOffset = (sector + 1) * kUpdateSequenceStride - sizeof(uint16_t);
        if (lastTwoBytesOffset + sizeof(uint16_t) > recordSize) {
            return FixupResult::Malformed;
        }
        uint8_t* sectorTail = record + lastTwoBytesOffset;
        const uint8_t* trueValue = usa + (sector + 1) * sizeof(uint16_t);
        protectedOnDisk = protectedOnDisk && ReadU16(sectorTail) == usn;
        alreadyRestored = alreadyRestored && ReadU16(sectorTail) == ReadU16(trueValue);
    }

    if (!protectedOnDisk && !alreadyRestored) {
        // Neither a consistently protected on-disk record nor a
        // consistently restored record returned by the NTFS driver: a
        // mixed/mismatched sector tail is treated as torn or corrupt.
        return FixupResult::Malformed;
    }
    if (protectedOnDisk) {
        for (size_t sector = 0; sector < sectorCount; ++sector) {
            const size_t lastTwoBytesOffset = (sector + 1) * kUpdateSequenceStride - sizeof(uint16_t);
            uint8_t* sectorTail = record + lastTwoBytesOffset;
            const uint8_t* trueValue = usa + (sector + 1) * sizeof(uint16_t);
            std::memcpy(sectorTail, trueValue, sizeof(uint16_t));
        }
    }

    return FixupResult::Ok;
}

std::optional<ParsedMftRecord> ParseMftAttributes(const uint8_t* record, size_t recordSize) {
    if (record == nullptr || recordSize < kMinimumMftRecordHeaderSize) {
        return std::nullopt;
    }

    // Reject MFT extension records: BaseFileRecordSegment (offset 32..39) has
    // a non-zero 48-bit segment number when this record belongs to another
    // base record and must not be emitted as a standalone entry.
    const uint64_t baseFileRecordSegment = ReadU64(record + kOffsetBaseFileRecordSegment);
    if ((baseFileRecordSegment & kMftSegmentNumberMask) != 0) {
        return std::nullopt;
    }

    const uint16_t firstAttributeOffset = ReadU16(record + kOffsetFirstAttributeOffset);
    const uint32_t bytesInUse = ReadU32(record + kOffsetBytesInUse);
    const uint16_t headerFlags = ReadU16(record + kOffsetFlags);
    if (bytesInUse > recordSize || firstAttributeOffset < kOffsetBaseFileRecordSegment + sizeof(uint64_t)) {
        return std::nullopt;
    }
    const size_t recordExtent = bytesInUse;
    if (firstAttributeOffset >= recordExtent) {
        return std::nullopt;
    }

    bool haveStandardInformation = false;
    uint64_t creationTime = 0, lastModifiedTime = 0, lastAccessTime = 0;
    uint32_t standardInfoAttributes = 0;

    bool haveName = false;
    uint64_t parentRef = 0;
    uint64_t realSize = 0;
    uint64_t allocatedSize = 0;
    uint8_t bestNamespace = 0xFF;
    std::u16string bestName;

    bool haveDataSize = false;
    uint64_t dataLogicalSize = 0;
    uint64_t dataAllocatedSize = 0;

    size_t offset = firstAttributeOffset;
    bool haveEndMarker = false;
    while (recordExtent - offset >= sizeof(uint32_t)) {
        const uint32_t typeCode = ReadU32(record + offset);
        if (typeCode == kAttributeTypeEnd) {
            haveEndMarker = true;
            break;
        }
        if (recordExtent - offset < 24) {
            return std::nullopt; // truncated attribute header -- malformed
        }
        const uint32_t recordLength = ReadU32(record + offset + 4);
        if (recordLength < 24 || recordLength > recordExtent - offset) {
            return std::nullopt;
        }
        const uint8_t formCode = record[offset + 8];
        const uint8_t attrNameLength = record[offset + 9];

        if (formCode == 0 /* resident */ && (typeCode == kAttributeTypeStandardInformation || typeCode == kAttributeTypeFileName)) {
            const uint32_t valueLength = ReadU32(record + offset + 16);
            const uint16_t valueOffset = ReadU16(record + offset + 20);
            if (valueOffset < 24 || static_cast<uint64_t>(valueOffset) + valueLength > recordLength) {
                return std::nullopt;
            }
            const uint8_t* value = record + offset + valueOffset;

            if (typeCode == kAttributeTypeStandardInformation) {
                // A malformed $STANDARD_INFORMATION isolates the whole
                // record rather than being silently skipped -- every real
                // record has exactly one, so a broken one means the
                // record itself is inconsistent.
                if (valueLength < 36) {
                    return std::nullopt;
                }
                creationTime = ReadU64(value + 0);
                lastModifiedTime = ReadU64(value + 8);
                lastAccessTime = ReadU64(value + 24);
                standardInfoAttributes = ReadU32(value + 32);
                haveStandardInformation = true;
            } else if (typeCode == kAttributeTypeFileName && valueLength >= 66) {
                // Unlike $STANDARD_INFORMATION, an individual malformed
                // $FILE_NAME does not reject the record on its own -- a
                // record with one bad name attribute alongside a good one
                // should still surface the good one; if none ever parses,
                // haveName stays false and the record is skipped below.
                const uint8_t nameLengthChars = value[64];
                const uint8_t nsType = value[65];
                const size_t nameBytes = static_cast<size_t>(nameLengthChars) * sizeof(char16_t);
                if (nameLengthChars > 0 && 66u + nameBytes <= valueLength) {
                    // Prefer a Win32-usable name over a DOS-only 8.3 alias
                    // if this record happens to have both -- first
                    // Win32/Win32AndDos name wins, otherwise fall back to
                    // whatever name was seen first.
                    if (!haveName || (bestNamespace == kFileNameNamespaceDos && nsType != kFileNameNamespaceDos)) {
                        parentRef = ReadU64(value + 0);
                        // allocated-size-storage-accuracy D2: the documented
                        // $FILE_NAME layout carries AllocatedSize at byte
                        // offset 40 and RealSize at byte offset 48 --
                        // both inside the valueLength >= 66 bound already
                        // required for the name fields below, so no
                        // additional bounds condition is needed.
                        realSize = ReadU64(value + 48);
                        allocatedSize = ReadU64(value + 40);
                        bestNamespace = nsType;
                        bestName.resize(nameLengthChars);
                        std::memcpy(bestName.data(), value + 66, nameBytes);
                        haveName = true;
                    }
                }
            }
        } else if (typeCode == kAttributeTypeData && attrNameLength == 0) {
            // Unnamed primary $DATA stream only (named alternate data streams
            // have attrNameLength != 0 and are skipped).
            // SECURITY INVARIANT: ONLY the fixed attribute header size fields
            // are read here; resident payload bytes and non-resident data runs
            // are NEVER dereferenced, copied, or forwarded.
            if (formCode == 0 /* resident */) {
                const uint32_t valueLength = ReadU32(record + offset + 16);
                const uint16_t valueOffset = ReadU16(record + offset + 20);
                if (valueOffset < 24 || static_cast<uint64_t>(valueOffset) + valueLength > recordLength) {
                    return std::nullopt;
                }
                if (!haveDataSize) {
                    dataLogicalSize = valueLength;
                    // Align with NTFS FileFullDirectoryInfo AllocationSize for
                    // resident attributes (8-byte aligned; 0 for 0-byte files).
                    dataAllocatedSize = (static_cast<uint64_t>(valueLength) + 7ull) & ~7ull;
                    haveDataSize = true;
                }
            } else if (formCode == 1 /* non-resident */) {
                if (recordLength < 64) {
                    return std::nullopt;
                }
                const uint64_t lowestVcn = ReadU64(record + offset + 16);
                if (lowestVcn == 0 && !haveDataSize) {
                    const uint16_t attrFlags = ReadU16(record + offset + 12);
                    const uint8_t compressionUnit = record[offset + 34];
                    uint64_t allocSize = ReadU64(record + offset + 40);
                    const uint64_t dataSize = ReadU64(record + offset + 48);
                    if (compressionUnit != 0 &&
                        (attrFlags & (kAttributeFlagCompressed | kAttributeFlagSparse)) != 0) {
                        if (recordLength < 72) {
                            return std::nullopt;
                        }
                        allocSize = ReadU64(record + offset + 64);
                    }
                    dataLogicalSize = dataSize;
                    dataAllocatedSize = allocSize;
                    haveDataSize = true;
                }
            } else {
                return std::nullopt;
            }
        }

        offset += recordLength;
    }

    if (!haveEndMarker || !haveStandardInformation || !haveName) {
        return std::nullopt;
    }

    // $STANDARD_INFORMATION's FileAttributes never carries
    // FILE_ATTRIBUTE_DIRECTORY for a directory record (a well-known NTFS
    // on-disk quirk) -- the record header's own directory flag is the
    // authoritative source, so it's merged in here rather than trusting
    // the attribute value alone.
    const uint32_t mergedAttributes =
        standardInfoAttributes | ((headerFlags & kFileRecordDirectoryFlag) != 0 ? kFileAttributeDirectory : 0);
    const bool isDirectory = (mergedAttributes & kFileAttributeDirectory) != 0;

    ParsedMftRecord result;
    result.parentFileReferenceNumber = parentRef;
    result.creationTime = creationTime;
    result.lastModifiedTime = lastModifiedTime;
    result.lastAccessTime = lastAccessTime;
    if (!isDirectory && haveDataSize) {
        result.sizeBytes = dataLogicalSize;
        result.allocatedSizeBytes = dataAllocatedSize;
    } else {
        result.sizeBytes = realSize;
        result.allocatedSizeBytes = allocatedSize;
    }
    result.fileAttributes = mergedAttributes;
    result.fileName = std::move(bestName);
    return result;
}

std::optional<std::vector<MftExtent>> ParseMftDataRuns(const uint8_t* record,
                                                       size_t recordSize,
                                                       uint64_t totalVolumeClusters,
                                                       uint64_t* outValidDataSize) {
    if (record == nullptr || recordSize < kMinimumMftRecordHeaderSize || totalVolumeClusters == 0) {
        return std::nullopt;
    }

    const uint64_t baseFileRecordSegment = ReadU64(record + kOffsetBaseFileRecordSegment);
    if ((baseFileRecordSegment & kMftSegmentNumberMask) != 0) {
        return std::nullopt;
    }

    const uint16_t firstAttributeOffset = ReadU16(record + kOffsetFirstAttributeOffset);
    const uint32_t bytesInUse = ReadU32(record + kOffsetBytesInUse);
    if (bytesInUse > recordSize || firstAttributeOffset < kOffsetBaseFileRecordSegment + sizeof(uint64_t)) {
        return std::nullopt;
    }
    const size_t recordExtent = bytesInUse;
    if (firstAttributeOffset >= recordExtent) {
        return std::nullopt;
    }

    bool foundDataAttr = false;
    size_t dataAttrOffset = 0;
    size_t dataAttrLength = 0;

    size_t offset = firstAttributeOffset;
    bool haveEndMarker = false;
    while (recordExtent - offset >= sizeof(uint32_t)) {
        const uint32_t typeCode = ReadU32(record + offset);
        if (typeCode == kAttributeTypeEnd) {
            haveEndMarker = true;
            break;
        }
        if (recordExtent - offset < 24) {
            return std::nullopt;
        }
        const uint32_t recordLength = ReadU32(record + offset + 4);
        if (recordLength < 24 || recordLength > recordExtent - offset) {
            return std::nullopt;
        }

        // Fragmented $MFT with an $ATTRIBUTE_LIST spans extension records;
        // fail closed so VolumeScanner transparently falls back to FSCTL_ENUM_USN_DATA.
        if (typeCode == kAttributeTypeAttributeList) {
            return std::nullopt;
        }

        const uint8_t formCode = record[offset + 8];
        const uint8_t attrNameLength = record[offset + 9];
        if (typeCode == kAttributeTypeData && attrNameLength == 0) {
            if (formCode != 1 /* non-resident */ || recordLength < 64) {
                return std::nullopt;
            }
            const uint16_t attrFlags = ReadU16(record + offset + 12);
            if ((attrFlags & (kAttributeFlagCompressed | kAttributeFlagSparse)) != 0) {
                return std::nullopt;
            }
            const uint64_t lowestVcn = ReadU64(record + offset + 16);
            if (lowestVcn != 0 || foundDataAttr) {
                return std::nullopt;
            }
            dataAttrOffset = offset;
            dataAttrLength = recordLength;
            foundDataAttr = true;
        }

        offset += recordLength;
    }

    if (!haveEndMarker || !foundDataAttr) {
        return std::nullopt;
    }

    const uint8_t* attr = record + dataAttrOffset;
    const size_t attrLen = dataAttrLength;
    const uint16_t dataRunsOffset = ReadU16(attr + 32);
    const uint64_t dataSize = ReadU64(attr + 48);
    const uint64_t validDataLength = ReadU64(attr + 56);
    if (dataRunsOffset < 64 || dataRunsOffset >= attrLen) {
        return std::nullopt;
    }

    std::vector<MftExtent> extents;
    uint64_t currentLcn = 0;
    uint64_t totalRunClusters = 0;
    size_t pos = dataRunsOffset;
    bool sawTerminator = false;

    while (pos < attrLen) {
        const uint8_t header = attr[pos++];
        if (header == 0x00) {
            sawTerminator = true;
            break;
        }

        const uint8_t lenBytes = header & 0x0Fu;
        const uint8_t offBytes = (header >> 4) & 0x0Fu;
        // Reject malformed nibble lengths and sparse runs (offBytes == 0).
        if (lenBytes == 0 || lenBytes > 8 || offBytes == 0 || offBytes > 8) {
            return std::nullopt;
        }
        if (static_cast<size_t>(lenBytes) + static_cast<size_t>(offBytes) > attrLen - pos) {
            return std::nullopt;
        }

        uint64_t runLength = 0;
        for (uint8_t i = 0; i < lenBytes; ++i) {
            runLength |= static_cast<uint64_t>(attr[pos + i]) << (static_cast<unsigned>(i) * 8u);
        }
        pos += lenBytes;

        uint64_t rawDelta = 0;
        for (uint8_t i = 0; i < offBytes; ++i) {
            rawDelta |= static_cast<uint64_t>(attr[pos + i]) << (static_cast<unsigned>(i) * 8u);
        }
        if (offBytes < 8 && (attr[pos + offBytes - 1] & 0x80u) != 0) {
            rawDelta |= (~0ull) << (static_cast<unsigned>(offBytes) * 8u);
        }
        pos += offBytes;

        const int64_t lcnDelta = static_cast<int64_t>(rawDelta);
        if (lcnDelta >= 0) {
            const uint64_t delta = static_cast<uint64_t>(lcnDelta);
            if (delta > (std::numeric_limits<uint64_t>::max)() - currentLcn) {
                return std::nullopt;
            }
            currentLcn += delta;
        } else {
            const uint64_t absDelta = 0ull - static_cast<uint64_t>(lcnDelta);
            if (absDelta > currentLcn) {
                return std::nullopt;
            }
            currentLcn -= absDelta;
        }

        if (runLength == 0 ||
            currentLcn >= totalVolumeClusters ||
            runLength > totalVolumeClusters - currentLcn ||
            runLength > totalVolumeClusters - totalRunClusters) {
            return std::nullopt;
        }
        if (extents.size() >= kMaxMftDataRunExtents) {
            return std::nullopt;
        }

        totalRunClusters += runLength;
        extents.push_back(MftExtent{currentLcn, runLength});
    }

    if (!sawTerminator || extents.empty()) {
        return std::nullopt;
    }

    if (outValidDataSize != nullptr) {
        *outValidDataSize = (validDataLength == 0) ? dataSize : (std::min)(dataSize, validDataLength);
    }
    return extents;
}

} // namespace ffindexsvc
