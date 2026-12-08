#include <cstdio>
#include <cstring>
#include <vector>

#include "MftParser.h"
#include "../TestSupport.h"

using namespace fftest;

namespace {
using namespace ffindexsvc;

void WriteU16(std::vector<uint8_t>& buf, size_t offset, uint16_t v) { std::memcpy(buf.data() + offset, &v, 2); }
void WriteU32(std::vector<uint8_t>& buf, size_t offset, uint32_t v) { std::memcpy(buf.data() + offset, &v, 4); }
void WriteU64(std::vector<uint8_t>& buf, size_t offset, uint64_t v) { std::memcpy(buf.data() + offset, &v, 8); }

// Builds a synthetic, well-formed 1024-byte MFT record with a
// $STANDARD_INFORMATION and a $FILE_NAME attribute, including a correct
// Update Sequence Array, matching the on-disk layout MftParser.cpp
// expects. Used to validate the fixup algorithm and attribute-walking
// logic against a known-good input (and deliberately corrupted variants)
// without requiring an actual NTFS volume.
std::vector<uint8_t> BuildSyntheticRecord(uint16_t bytesPerSector, const std::u16string& name,
                                           uint64_t parentRef, uint64_t size, bool directory,
                                           uint64_t allocatedSize = 0) {
    constexpr size_t kRecordSize = 1024;
    std::vector<uint8_t> buf(kRecordSize, 0);

    const size_t sectorCount = kRecordSize / bytesPerSector;
    const uint16_t usaSize = static_cast<uint16_t>(sectorCount + 1);
    const uint16_t usaOffset = 0x30; // arbitrary, after the fixed header region
    const uint16_t firstAttributeOffset = static_cast<uint16_t>(usaOffset + usaSize * 2 + 6 /* pad */);

    std::memcpy(buf.data(), "FILE", 4);
    WriteU16(buf, 4, usaOffset);
    WriteU16(buf, 6, usaSize);
    WriteU16(buf, 20, firstAttributeOffset);
    WriteU16(buf, 22, static_cast<uint16_t>(0x0001 | (directory ? 0x0002 : 0)));

    // $STANDARD_INFORMATION (resident, type 0x10)
    size_t off = firstAttributeOffset;
    const size_t stdInfoValueLen = 48;
    const size_t stdInfoRecLen = 24 + stdInfoValueLen;
    WriteU32(buf, off + 0, 0x10);
    WriteU32(buf, off + 4, static_cast<uint32_t>(stdInfoRecLen));
    buf[off + 8] = 0; // resident
    WriteU32(buf, off + 16, static_cast<uint32_t>(stdInfoValueLen));
    WriteU16(buf, off + 20, 24);
    WriteU64(buf, off + 24 + 0, 111);  // creation time
    WriteU64(buf, off + 24 + 8, 222);  // last modified
    WriteU64(buf, off + 24 + 16, 333); // last change (unused)
    WriteU64(buf, off + 24 + 24, 444); // last access
    WriteU32(buf, off + 24 + 32, 0x20); // FILE_ATTRIBUTE_ARCHIVE
    off += stdInfoRecLen;

    // $FILE_NAME (resident, type 0x30)
    const size_t fileNameValueLen = 66 + name.size() * 2;
    const size_t fileNameRecLen = 24 + fileNameValueLen;
    WriteU32(buf, off + 0, 0x30);
    WriteU32(buf, off + 4, static_cast<uint32_t>(fileNameRecLen));
    buf[off + 8] = 0;
    WriteU32(buf, off + 16, static_cast<uint32_t>(fileNameValueLen));
    WriteU16(buf, off + 20, 24);
    WriteU64(buf, off + 24 + 0, parentRef);
    WriteU64(buf, off + 24 + 40, allocatedSize); // AllocatedSize (offset 0x20 of the value)
    WriteU64(buf, off + 24 + 48, size);          // RealSize (offset 0x28 of the value)
    buf[off + 24 + 64] = static_cast<uint8_t>(name.size());
    buf[off + 24 + 65] = 1; // Win32 namespace
    std::memcpy(buf.data() + off + 24 + 66, name.data(), name.size() * 2);
    off += fileNameRecLen;

    // End marker
    WriteU32(buf, off, 0xFFFFFFFFu);
    off += 8;

    WriteU32(buf, 24, static_cast<uint32_t>(off)); // BytesInUse

    // Update Sequence Array: entry[0] = USN marker, entry[1..N] = the real
    // last-2-bytes of each sector, which we now overwrite on-disk with the
    // USN marker (simulating what NTFS itself does before persisting).
    const uint16_t usn = 7;
    WriteU16(buf, usaOffset, usn);
    for (size_t sector = 0; sector < sectorCount; ++sector) {
        const size_t tailOffset = (sector + 1) * bytesPerSector - 2;
        uint16_t trueValue;
        std::memcpy(&trueValue, buf.data() + tailOffset, 2);
        WriteU16(buf, usaOffset + (sector + 1) * 2, trueValue);
        WriteU16(buf, tailOffset, usn);
    }

    return buf;
}

void TestWellFormedRecordParsesCorrectly() {
    auto record = BuildSyntheticRecord(512, u"hello.txt", 0x0005000000000005ULL, 12345, false, 99999);
    Check(ApplyFixupAndValidate(record.data(), record.size(), 512) == FixupResult::Ok,
          "a well-formed record passes fixup and validation");

    auto parsed = ParseMftAttributes(record.data(), record.size());
    Check(parsed.has_value(), "a well-formed record parses successfully");
    Check(parsed->fileName == u"hello.txt", "the $FILE_NAME name round-trips");
    Check(parsed->parentFileReferenceNumber == 0x0005000000000005ULL, "the parent FRN round-trips");
    Check(parsed->sizeBytes == 12345, "the $FILE_NAME RealSize round-trips as sizeBytes");
    // allocated-size-storage-accuracy 1.1/1.2: AllocatedSize (offset 0x20)
    // round-trips alongside RealSize (offset 0x28).
    Check(parsed->allocatedSizeBytes == 99999, "the $FILE_NAME AllocatedSize round-trips as allocatedSizeBytes");
    Check(parsed->creationTime == 111, "creation time round-trips");
    Check(parsed->lastModifiedTime == 222, "last-modified time round-trips");
    Check(parsed->lastAccessTime == 444, "last-access time round-trips");
    Check((parsed->fileAttributes & 0x20) != 0, "the archive attribute bit round-trips");
    Check((parsed->fileAttributes & 0x10) == 0, "a non-directory record does not get the directory bit synthesized");
}

void TestSizesEqualLogicalEqualsAllocated() {
    auto record = BuildSyntheticRecord(512, u"plain.bin", 5, 4096, false, 4096);
    Check(ApplyFixupAndValidate(record.data(), record.size(), 512) == FixupResult::Ok, "fixup succeeds");
    auto parsed = ParseMftAttributes(record.data(), record.size());
    Check(parsed.has_value() && parsed->sizeBytes == 4096 && parsed->allocatedSizeBytes == 4096,
          "a non-sparse, non-compressed file reports logical == allocated");
}

void TestSparseStyleDivergenceLogicalGreaterThanAllocated() {
    // Sparse/compressed-style divergence: a 40 GB logical sparse file
    // occupying only 8.3 GB on disk (allocated < logical).
    constexpr uint64_t kLogical = 40ULL * 1024 * 1024 * 1024;
    constexpr uint64_t kAllocated = 8ULL * 1024 * 1024 * 1024 + 300ULL * 1024 * 1024;
    auto record = BuildSyntheticRecord(512, u"sparse.vhdx", 5, kLogical, false, kAllocated);
    Check(ApplyFixupAndValidate(record.data(), record.size(), 512) == FixupResult::Ok, "fixup succeeds");
    auto parsed = ParseMftAttributes(record.data(), record.size());
    Check(parsed.has_value(), "sparse record parses");
    Check(parsed->sizeBytes == kLogical, "logical size carries the sparse file's full size");
    Check(parsed->allocatedSizeBytes == kAllocated, "allocated size carries the sparse file's real disk footprint");
}

void TestZeroSizesAreParsedAsKnownZeros() {
    auto record = BuildSyntheticRecord(512, u"empty.txt", 5, 0, false, 0);
    Check(ApplyFixupAndValidate(record.data(), record.size(), 512) == FixupResult::Ok, "fixup succeeds");
    auto parsed = ParseMftAttributes(record.data(), record.size());
    Check(parsed.has_value(), "zero-size record parses");
    Check(parsed->sizeBytes == 0 && parsed->allocatedSizeBytes == 0,
          "a zero-byte file yields zero logical and zero allocated -- both valid values, not absence");
}

void TestMaximalSizeValuesDoNotOverflow() {
    auto record = BuildSyntheticRecord(512, u"max.bin", 5, UINT64_MAX, false, UINT64_MAX);
    Check(ApplyFixupAndValidate(record.data(), record.size(), 512) == FixupResult::Ok, "fixup succeeds");
    auto parsed = ParseMftAttributes(record.data(), record.size());
    Check(parsed.has_value(), "maximal-size record parses");
    Check(parsed->sizeBytes == UINT64_MAX && parsed->allocatedSizeBytes == UINT64_MAX,
          "maximal NTFS size values are carried verbatim (downstream sums saturate, they do not overflow)");
}

void TestTruncatedFileNameValueIsRejected() {
    // allocated-size-storage-accuracy 1.2: a $FILE_NAME whose declared value
    // is too short to hold the fixed layout (name length/name fields) must
    // not be partially parsed -- the record is rejected unless another
    // well-formed $FILE_NAME exists (skip-and-continue preserves the
    // existing isolate-one-record semantics).
    auto record = BuildSyntheticRecord(512, u"truncated.txt", 5, 1234, false, 5678);
    Check(ApplyFixupAndValidate(record.data(), record.size(), 512) == FixupResult::Ok, "fixup succeeds");
    constexpr size_t kFirstAttributeOffset = 0x30 + 3 * 2 + 6;
    // $FILE_NAME header starts after $STANDARD_INFORMATION (24-byte header
    // + 48-byte value); valueLength is at +16 of that header.
    constexpr size_t kFileNameAttrOffset = kFirstAttributeOffset + 24 + 48;
    // Shrink the $FILE_NAME value to 60 bytes: covers both size fields
    // (48..56) but not the name fields at 64/66 -- must be rejected, so a
    // truncated attribute can never yield sizes with a garbage name.
    WriteU32(record, kFileNameAttrOffset + 16, 60);
    WriteU32(record, kFileNameAttrOffset + 4, 24 + 60);
    auto parsed = ParseMftAttributes(record.data(), record.size());
    Check(!parsed.has_value(),
          "a $FILE_NAME too short for its name fields rejects the record rather than parsing partial metadata");
}

void TestDirectoryFlagIsSynthesizedFromRecordHeader() {
    auto record = BuildSyntheticRecord(512, u"subdir", 5, 0, true);
    Check(ApplyFixupAndValidate(record.data(), record.size(), 512) == FixupResult::Ok, "a directory record passes validation");
    auto parsed = ParseMftAttributes(record.data(), record.size());
    Check(parsed.has_value() && (parsed->fileAttributes & 0x10) != 0,
          "the record header's directory flag is merged into fileAttributes ($STANDARD_INFORMATION never sets it)");
}

void TestNotInUseRecordIsRejectedBeforeParsing() {
    auto record = BuildSyntheticRecord(512, u"hello.txt", 5, 0, false);
    record[22] = 0; // clear the in-use bit of Flags (low byte)
    Check(ApplyFixupAndValidate(record.data(), record.size(), 512) == FixupResult::NotInUse,
          "a free/deleted record is rejected by its in-use flag before any attribute is read");
}

void TestWrongSignatureIsRejected() {
    auto record = BuildSyntheticRecord(512, u"hello.txt", 5, 0, false);
    record[0] = 'X';
    Check(ApplyFixupAndValidate(record.data(), record.size(), 512) == FixupResult::NotAFileRecord,
          "a buffer without the \"FILE\" signature is rejected outright");
}

void TestTornSectorIsDetectedAsMalformed() {
    auto record = BuildSyntheticRecord(512, u"hello.txt", 5, 0, false);
    record[510] ^= 0xFF; // corrupt the marker NTFS would have written at the first sector's tail
    Check(ApplyFixupAndValidate(record.data(), record.size(), 512) == FixupResult::Malformed,
          "a fixup marker mismatch (torn write) is detected rather than silently trusted");
}

void TestAlreadyRestoredFixupsAreAccepted() {
    auto record = BuildSyntheticRecord(512, u"restored.txt", 5, 42, false);
    constexpr size_t kUsaOffset = 0x30;
    for (size_t sector = 0; sector < 2; ++sector) {
        const uint16_t trueValue = static_cast<uint16_t>(record[kUsaOffset + (sector + 1) * 2])
            | static_cast<uint16_t>(record[kUsaOffset + (sector + 1) * 2 + 1] << 8);
        WriteU16(record, (sector + 1) * 512 - 2, trueValue);
    }
    Check(ApplyFixupAndValidate(record.data(), record.size(), 512) == FixupResult::Ok,
          "a record whose sector-tail fixups were already restored by the NTFS driver is accepted");
    const auto parsed = ParseMftAttributes(record.data(), record.size());
    Check(parsed && parsed->fileName == u"restored.txt", "an already-restored record remains parseable");
}

// tasks.md 9.8: a record with a resident $DATA attribute (small/resident
// file content, exactly the case design.md calls out as the trap -- "even
// for small files whose content is resident inside the MFT record
// itself") must still parse correctly using only $STANDARD_INFORMATION/
// $FILE_NAME, with the $DATA bytes never reaching ParsedMftRecord (whose
// fields structurally have no place to carry arbitrary attribute payload
// in the first place).
void TestResidentDataAttributeIsNeverSurfaced() {
    constexpr size_t kRecordSize = 1024;
    std::vector<uint8_t> buf(kRecordSize, 0);
    constexpr uint16_t bytesPerSector = 512;
    const size_t sectorCount = kRecordSize / bytesPerSector;
    const uint16_t usaSize = static_cast<uint16_t>(sectorCount + 1);
    const uint16_t usaOffset = 0x30;
    const uint16_t firstAttributeOffset = static_cast<uint16_t>(usaOffset + usaSize * 2 + 6);

    std::memcpy(buf.data(), "FILE", 4);
    WriteU16(buf, 4, usaOffset);
    WriteU16(buf, 6, usaSize);
    WriteU16(buf, 20, firstAttributeOffset);
    WriteU16(buf, 22, 0x0001);

    size_t off = firstAttributeOffset;
    // $STANDARD_INFORMATION
    WriteU32(buf, off + 0, 0x10);
    WriteU32(buf, off + 4, 24 + 48);
    buf[off + 8] = 0;
    WriteU32(buf, off + 16, 48);
    WriteU16(buf, off + 20, 24);
    WriteU64(buf, off + 24 + 32, 0x20);
    off += 24 + 48;

    // $FILE_NAME
    const std::u16string name = u"secret.txt";
    const size_t fileNameValueLen = 66 + name.size() * 2;
    WriteU32(buf, off + 0, 0x30);
    WriteU32(buf, off + 4, static_cast<uint32_t>(24 + fileNameValueLen));
    buf[off + 8] = 0;
    WriteU32(buf, off + 16, static_cast<uint32_t>(fileNameValueLen));
    WriteU16(buf, off + 20, 24);
    WriteU64(buf, off + 24 + 0, 5);
    buf[off + 24 + 64] = static_cast<uint8_t>(name.size());
    buf[off + 24 + 65] = 1;
    std::memcpy(buf.data() + off + 24 + 66, name.data(), name.size() * 2);
    off += 24 + fileNameValueLen;

    // $DATA (resident, type 0x80) -- a small file's content stored inline.
    const char secretContent[] = "SECRET_FILE_CONTENT_MUST_NEVER_BE_FORWARDED";
    const size_t dataValueLen = sizeof(secretContent);
    WriteU32(buf, off + 0, 0x80);
    WriteU32(buf, off + 4, static_cast<uint32_t>(24 + dataValueLen));
    buf[off + 8] = 0; // resident -- exactly the "small file" case
    WriteU32(buf, off + 16, static_cast<uint32_t>(dataValueLen));
    WriteU16(buf, off + 20, 24);
    std::memcpy(buf.data() + off + 24, secretContent, dataValueLen);
    off += 24 + dataValueLen;

    WriteU32(buf, off, 0xFFFFFFFFu);
    off += 8;
    WriteU32(buf, 24, static_cast<uint32_t>(off));

    const uint16_t usn = 7;
    WriteU16(buf, usaOffset, usn);
    for (size_t sector = 0; sector < sectorCount; ++sector) {
        const size_t tailOffset = (sector + 1) * bytesPerSector - 2;
        uint16_t trueValue;
        std::memcpy(&trueValue, buf.data() + tailOffset, 2);
        WriteU16(buf, usaOffset + (sector + 1) * 2, trueValue);
        WriteU16(buf, tailOffset, usn);
    }

    Check(ApplyFixupAndValidate(buf.data(), buf.size(), bytesPerSector) == FixupResult::Ok,
          "a record containing a $DATA attribute still passes fixup/validation");
    auto parsed = ParseMftAttributes(buf.data(), buf.size());
    Check(parsed.has_value() && parsed->fileName == u"secret.txt",
          "$STANDARD_INFORMATION/$FILE_NAME are still parsed correctly alongside an ignored $DATA attribute");
    // ParsedMftRecord has no field capable of carrying arbitrary
    // attribute payload -- this is a structural guarantee (the struct has
    // exactly the allowlisted fields and nothing else), confirmed here by
    // checking the one variable-length field it does have (fileName)
    // never picked up any fragment of the $DATA content.
    Check(parsed->fileName.find(u"SECRET") == std::u16string::npos,
          "no fragment of the $DATA content appears in the parsed record's name field");
}

void TestOversizedAttributeLengthIsRejectedNotOverread() {
    auto record = BuildSyntheticRecord(512, u"hello.txt", 5, 0, false);
    Check(ApplyFixupAndValidate(record.data(), record.size(), 512) == FixupResult::Ok, "fixup succeeds before corrupting the attribute stream");
    // firstAttributeOffset matches BuildSyntheticRecord's own formula for
    // these parameters (usaOffset=0x30, sectorCount=1024/512=2, usaSize=3).
    constexpr size_t kFirstAttributeOffset = 0x30 + 3 * 2 + 6;
    WriteU32(record, kFirstAttributeOffset + 4, 0xFFFFFFFFu); // absurd RecordLength
    auto parsed = ParseMftAttributes(record.data(), record.size());
    Check(!parsed.has_value(), "an attribute whose declared length overruns the record is rejected, not read out of bounds");
}

// Ported from the sibling implementation's TestMissingStandardInformationRejected:
// both allowlisted attributes must be present AND well-formed for a
// record to be considered valid -- a record whose $STANDARD_INFORMATION
// is missing or malformed is rejected even with a valid $FILE_NAME.
void TestMissingStandardInformationRejected() {
    // firstAttributeOffset matches BuildSyntheticRecord's own formula for
    // these parameters (usaOffset=0x30, sectorCount=1024/512=2, usaSize=3).
    constexpr size_t kFirstAttributeOffset = 0x30 + 3 * 2 + 6;

    // Missing entirely: relabel the $STANDARD_INFORMATION attribute's
    // type code as $OBJECT_ID so only $FILE_NAME remains.
    auto missing = BuildSyntheticRecord(512, u"x.txt", 5, 0, false);
    Check(ApplyFixupAndValidate(missing.data(), missing.size(), 512) == FixupResult::Ok, "fixup succeeds before corrupting the attribute stream");
    WriteU32(missing, kFirstAttributeOffset + 0, 0x40); // $OBJECT_ID instead of $STANDARD_INFORMATION
    Check(!ParseMftAttributes(missing.data(), missing.size()).has_value(),
          "a record missing $STANDARD_INFORMATION (even with a valid $FILE_NAME) is rejected");

    // Malformed: a $STANDARD_INFORMATION whose declared value is too
    // short to hold the fixed-layout prefix isolates the whole record
    // rather than being silently skipped.
    auto malformed = BuildSyntheticRecord(512, u"x.txt", 5, 0, false);
    Check(ApplyFixupAndValidate(malformed.data(), malformed.size(), 512) == FixupResult::Ok, "fixup succeeds before truncating the attribute value");
    WriteU32(malformed, kFirstAttributeOffset + 16, 20); // valueLength < the 36-byte fixed prefix
    Check(!ParseMftAttributes(malformed.data(), malformed.size()).has_value(),
          "a record with a malformed $STANDARD_INFORMATION is rejected, not parsed without it");
}

void TestFixupUsesNtfsStrideRatherThanVolumeSectorSize() {
    auto record = BuildSyntheticRecord(512, u"four-kn.txt", 5, 42, false);
    Check(ApplyFixupAndValidate(record.data(), record.size(), 4096) == FixupResult::Ok,
          "a 4K-sector volume still uses NTFS's 512-byte update sequence stride");
    const auto parsed = ParseMftAttributes(record.data(), record.size());
    Check(parsed && parsed->fileName == u"four-kn.txt",
          "a record from a 4K-sector volume retains its metadata");

    auto torn = BuildSyntheticRecord(512, u"torn.txt", 5, 42, false);
    torn[510] ^= 0xFF;
    Check(ApplyFixupAndValidate(torn.data(), torn.size(), 4096) == FixupResult::Malformed,
          "4K-sector geometry does not bypass torn-stride validation");

    auto unprotected = BuildSyntheticRecord(512, u"unprotected.txt", 5, 42, false);
    WriteU16(unprotected, 6, 1);
    Check(ApplyFixupAndValidate(unprotected.data(), unprotected.size(), 4096) == FixupResult::Malformed,
          "a marker-only update sequence array cannot claim an unprotected record is valid");

    auto partial = BuildSyntheticRecord(512, u"partial.txt", 5, 42, false);
    partial.push_back(0);
    Check(ApplyFixupAndValidate(partial.data(), partial.size(), 512) == FixupResult::Malformed,
          "a partial final protection stride is rejected rather than ignored");
}

void TestFixupArrayCannotOverlapHeaderOrProtectedTail() {
    auto headerOverlap = BuildSyntheticRecord(512, u"overlap.txt", 5, 42, false);
    WriteU16(headerOverlap, 4, 8);
    Check(ApplyFixupAndValidate(headerOverlap.data(), headerOverlap.size(), 512) == FixupResult::Malformed,
          "fixup replacement words cannot be sourced from fixed FILE header fields");

    auto tailOverlap = BuildSyntheticRecord(512, u"overlap.txt", 5, 42, false);
    WriteU16(tailOverlap, 4, 508);
    WriteU16(tailOverlap, 508, 7);
    Check(ApplyFixupAndValidate(tailOverlap.data(), tailOverlap.size(), 512) == FixupResult::Malformed,
          "the fixup array must end before the first protected tail");
}

void TestMalformedAttributeExtentsAreRejected() {
    constexpr size_t kFirstAttributeOffset = 0x30 + 3 * 2 + 6;
    auto record = BuildSyntheticRecord(512, u"extent.txt", 5, 42, false);
    Check(ApplyFixupAndValidate(record.data(), record.size(), 512) == FixupResult::Ok,
          "attribute-extent fixture starts from a valid fixed-up record");

    auto oversized = record;
    WriteU32(oversized, 24, static_cast<uint32_t>(record.size() + 1));
    Check(!ParseMftAttributes(oversized.data(), oversized.size()),
          "bytes-in-use beyond the supplied record is rejected, never clamped");

    auto overlapping = record;
    WriteU16(overlapping, kFirstAttributeOffset + 20, 0);
    Check(!ParseMftAttributes(overlapping.data(), overlapping.size()),
          "resident allowlisted values cannot reinterpret their attribute header as metadata");

    uint32_t bytesInUse = 0;
    std::memcpy(&bytesInUse, record.data() + 24, sizeof(bytesInUse));
    auto unterminated = record;
    WriteU32(unterminated, 24, bytesInUse - 8);
    Check(!ParseMftAttributes(unterminated.data(), unterminated.size()),
          "an attribute stream without its end marker is rejected");

    auto shortMarker = record;
    WriteU32(shortMarker, 24, bytesInUse - 4);
    Check(ParseMftAttributes(shortMarker.data(), shortMarker.size()).has_value(),
          "the complete four-byte end marker does not require reading padding beyond bytes-in-use");
}

void TestAdversarialMftFuzz() {
    uint64_t state = 0x9E3779B97F4A7C15ull;
    auto nextByte = [&]() -> uint8_t {
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        return static_cast<uint8_t>((state * 0x2545F4914F6CDD1Dull) >> 56);
    };
    for (int iter = 0; iter < 512; ++iter) {
        const size_t sz = (iter % 4 == 0) ? 1024 : static_cast<size_t>(iter % 1500);
        std::vector<uint8_t> buf(sz);
        for (auto& b : buf) b = nextByte();
        if (sz >= 4 && (iter & 1) == 0) {
            std::memcpy(buf.data(), "FILE", 4);
        }
        (void)ApplyFixupAndValidate(buf.data(), buf.size(), 512);
        (void)ParseMftAttributes(buf.data(), buf.size());
    }
    Check(true, "512 deterministic adversarial MFT fuzz inputs completed safely");
}

} // namespace

int main() {
    TestWellFormedRecordParsesCorrectly();
    TestSizesEqualLogicalEqualsAllocated();
    TestSparseStyleDivergenceLogicalGreaterThanAllocated();
    TestZeroSizesAreParsedAsKnownZeros();
    TestMaximalSizeValuesDoNotOverflow();
    TestTruncatedFileNameValueIsRejected();
    TestDirectoryFlagIsSynthesizedFromRecordHeader();
    TestNotInUseRecordIsRejectedBeforeParsing();
    TestWrongSignatureIsRejected();
    TestTornSectorIsDetectedAsMalformed();
    TestAlreadyRestoredFixupsAreAccepted();
    TestResidentDataAttributeIsNeverSurfaced();
    TestOversizedAttributeLengthIsRejectedNotOverread();
    TestMissingStandardInformationRejected();
    TestFixupUsesNtfsStrideRatherThanVolumeSectorSize();
    TestFixupArrayCannotOverlapHeaderOrProtectedTail();
    TestMalformedAttributeExtentsAreRejected();
    TestAdversarialMftFuzz();

    if (fftest::FailureCount() > 0) {
        std::fprintf(stderr, "%d test(s) failed\n", fftest::FailureCount());
        return 1;
    }
    std::printf("All tests passed.\n");
    return 0;
}
