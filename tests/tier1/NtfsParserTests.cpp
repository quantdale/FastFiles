#include "TestHarness.h"

#include <windows.h>
#include <winioctl.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "MftParser.h"
#include "UsnRecordParser.h"

namespace {

using namespace ffindexsvc;

void WriteU16(uint8_t* p, uint16_t v) { std::memcpy(p, &v, sizeof(v)); }
void WriteU32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, sizeof(v)); }
void WriteU64(uint8_t* p, uint64_t v) { std::memcpy(p, &v, sizeof(v)); }

struct SyntheticMftBuilder {
    std::vector<uint8_t> buf;
    size_t writePos = 56; // first attribute offset

    explicit SyntheticMftBuilder(size_t recordSize = 1024, uint16_t flags = 0x0001)
        : buf(recordSize, 0) {
        std::memcpy(buf.data(), "FILE", 4);
        WriteU16(buf.data() + 4, 48); // USA offset
        WriteU16(buf.data() + 6, static_cast<uint16_t>(recordSize / 512 + 1)); // USA size
        WriteU16(buf.data() + 20, static_cast<uint16_t>(writePos)); // first attribute offset
        WriteU16(buf.data() + 22, flags);
    }

    void AddStandardInfo(uint64_t created, uint64_t modified, uint64_t accessed, uint32_t attrs) {
        constexpr uint32_t kValueLen = 48;
        constexpr uint16_t kValueOff = 24;
        constexpr uint32_t kRecLen = kValueOff + kValueLen;
        uint8_t* a = buf.data() + writePos;
        WriteU32(a + 0, 0x10);
        WriteU32(a + 4, kRecLen);
        a[8] = 0; // resident
        WriteU32(a + 16, kValueLen);
        WriteU16(a + 20, kValueOff);
        uint8_t* v = a + kValueOff;
        WriteU64(v + 0, created);
        WriteU64(v + 8, modified);
        WriteU64(v + 24, accessed);
        WriteU32(v + 32, attrs);
        writePos += kRecLen;
    }

    void AddFileName(uint64_t parentRef, uint64_t allocSize, uint64_t realSize,
                     uint8_t nsType, const std::u16string& name) {
        const uint32_t valueLen = static_cast<uint32_t>(66 + name.size() * 2);
        constexpr uint16_t kValueOff = 24;
        const uint32_t recLen = (kValueOff + valueLen + 7u) & ~7u;
        uint8_t* a = buf.data() + writePos;
        WriteU32(a + 0, 0x30);
        WriteU32(a + 4, recLen);
        a[8] = 0; // resident
        WriteU32(a + 16, valueLen);
        WriteU16(a + 20, kValueOff);
        uint8_t* v = a + kValueOff;
        WriteU64(v + 0, parentRef);
        WriteU64(v + 40, allocSize);
        WriteU64(v + 48, realSize);
        v[64] = static_cast<uint8_t>(name.size());
        v[65] = nsType;
        if (!name.empty()) {
            std::memcpy(v + 66, name.data(), name.size() * 2);
        }
        writePos += recLen;
    }

    void SetBaseFileRecordSegment(uint64_t baseRef) {
        WriteU64(buf.data() + 32, baseRef);
    }

    void AddResidentData(const std::string& secretPayload, const std::u16string& streamName = {}) {
        const uint32_t nameBytes = static_cast<uint32_t>(streamName.size() * 2);
        const uint16_t nameOff = 24;
        const uint16_t valueOff = static_cast<uint16_t>((24u + nameBytes + 7u) & ~7u);
        const uint32_t valueLen = static_cast<uint32_t>(secretPayload.size());
        const uint32_t recLen = (valueOff + valueLen + 7u) & ~7u;
        uint8_t* a = buf.data() + writePos;
        WriteU32(a + 0, 0x80); // $DATA
        WriteU32(a + 4, recLen);
        a[8] = 0; // resident
        a[9] = static_cast<uint8_t>(streamName.size());
        WriteU16(a + 10, streamName.empty() ? uint16_t{0} : nameOff);
        WriteU32(a + 16, valueLen);
        WriteU16(a + 20, valueOff);
        if (!streamName.empty()) {
            std::memcpy(a + nameOff, streamName.data(), nameBytes);
        }
        if (!secretPayload.empty()) {
            std::memcpy(a + valueOff, secretPayload.data(), secretPayload.size());
        }
        writePos += recLen;
    }

    void AddNonResidentData(uint64_t lowestVcn, uint64_t allocLen, uint64_t dataSize,
                            const std::u16string& streamName = {}, uint16_t attrFlags = 0,
                            uint8_t compressionUnit = 0, uint64_t totalAllocated = 0) {
        const bool hasTotalAllocated =
            compressionUnit != 0 && (attrFlags & (0x0001u | 0x8000u)) != 0;
        const uint32_t baseHeaderLen = hasTotalAllocated ? 72u : 64u;
        const uint32_t nameBytes = static_cast<uint32_t>(streamName.size() * 2);
        const uint32_t recLen = (baseHeaderLen + nameBytes + 7u) & ~7u;
        uint8_t* a = buf.data() + writePos;
        WriteU32(a + 0, 0x80); // $DATA
        WriteU32(a + 4, recLen);
        a[8] = 1; // non-resident
        a[9] = static_cast<uint8_t>(streamName.size());
        WriteU16(a + 10, streamName.empty() ? uint16_t{0} : static_cast<uint16_t>(baseHeaderLen));
        WriteU16(a + 12, attrFlags);
        WriteU64(a + 16, lowestVcn);
        WriteU64(a + 24, lowestVcn);
        a[34] = compressionUnit;
        WriteU64(a + 40, allocLen);
        WriteU64(a + 48, dataSize);
        WriteU64(a + 56, dataSize);
        if (hasTotalAllocated) {
            WriteU64(a + 64, totalAllocated);
        }
        if (!streamName.empty()) {
            std::memcpy(a + baseHeaderLen, streamName.data(), nameBytes);
        }
        writePos += recLen;
    }

    void AddAttributeList() {
        constexpr uint32_t kRecLen = 32;
        uint8_t* a = buf.data() + writePos;
        WriteU32(a + 0, 0x20); // $ATTRIBUTE_LIST
        WriteU32(a + 4, kRecLen);
        a[8] = 0; // resident
        WriteU32(a + 16, 0);
        WriteU16(a + 20, 24);
        writePos += kRecLen;
    }

    void AddNonResidentDataWithRuns(const std::vector<uint8_t>& mappingPairs,
                                    uint64_t allocLen,
                                    uint64_t dataSize,
                                    uint64_t validDataLength,
                                    uint16_t attrFlags = 0,
                                    uint64_t lowestVcn = 0,
                                    uint16_t dataRunsOffset = 64) {
        const uint32_t rawLen =
            static_cast<uint32_t>(dataRunsOffset) + static_cast<uint32_t>(mappingPairs.size());
        const uint32_t recLen = (rawLen + 7u) & ~7u;
        uint8_t* a = buf.data() + writePos;
        WriteU32(a + 0, 0x80); // $DATA
        WriteU32(a + 4, recLen);
        a[8] = 1; // non-resident
        a[9] = 0; // unnamed
        WriteU16(a + 12, attrFlags);
        WriteU64(a + 16, lowestVcn);
        WriteU64(a + 24, lowestVcn);
        WriteU16(a + 32, dataRunsOffset);
        WriteU64(a + 40, allocLen);
        WriteU64(a + 48, dataSize);
        WriteU64(a + 56, validDataLength);
        if (!mappingPairs.empty()) {
            std::memcpy(a + dataRunsOffset, mappingPairs.data(), mappingPairs.size());
        }
        writePos += recLen;
    }

    void Finalize(uint16_t usn, bool writeOnDiskProtection = true) {
        WriteU32(buf.data() + writePos, 0xFFFFFFFFu);
        writePos += 8;
        WriteU32(buf.data() + 24, static_cast<uint32_t>(writePos)); // bytes in use

        const size_t sectorCount = buf.size() / 512;
        uint8_t* usa = buf.data() + 48;
        WriteU16(usa, usn);
        for (size_t s = 0; s < sectorCount; ++s) {
            uint8_t* tail = buf.data() + (s + 1) * 512 - 2;
            // Store true tail bytes into USA, and optionally stamp USN into tail.
            std::memcpy(usa + (s + 1) * 2, tail, 2);
            if (writeOnDiskProtection) {
                WriteU16(tail, usn);
            }
        }
    }
};

// ---------------------------------------------------------------------------
// MftParser tests
// ---------------------------------------------------------------------------

FF_TEST(MftParser, FixupRestores512ByteStridesEvenOn4KnGeometry) {
    SyntheticMftBuilder b(1024, 0x0001);
    b.AddStandardInfo(1000, 2000, 3000, 0x20);
    b.AddFileName(5, 4096, 1234, 1 /* Win32 */, u"notes.txt");
    // Put distinctive non-zero bytes at sector tails before Finalize saves them.
    WriteU16(b.buf.data() + 510, 0xCAFE);
    WriteU16(b.buf.data() + 1022, 0xBEEF);
    b.Finalize(0x1337, true);

    // 4Kn volume geometry (bytesPerSector=4096) must still fix up 512-byte strides.
    FF_REQUIRE_EQ(ApplyFixupAndValidate(b.buf.data(), b.buf.size(), 4096), FixupResult::Ok);
    uint16_t tail0 = 0;
    uint16_t tail1 = 0;
    std::memcpy(&tail0, b.buf.data() + 510, 2);
    std::memcpy(&tail1, b.buf.data() + 1022, 2);
    FF_EXPECT_EQ(tail0, uint16_t{0xCAFE});
    FF_EXPECT_EQ(tail1, uint16_t{0xBEEF});

    // Idempotent when NTFS driver already restored sector tails.
    FF_EXPECT_EQ(ApplyFixupAndValidate(b.buf.data(), b.buf.size(), 512), FixupResult::Ok);
}

FF_TEST(MftParser, FixupRejectsBadSignatureUnusedTornAndMalformedHeaders) {
    SyntheticMftBuilder badSig(1024, 0x0001);
    badSig.Finalize(0x0042, true);
    std::memcpy(badSig.buf.data(), "BAAD", 4);
    FF_EXPECT_EQ(ApplyFixupAndValidate(badSig.buf.data(), badSig.buf.size(), 512),
                 FixupResult::NotAFileRecord);

    SyntheticMftBuilder unused(1024, 0x0000);
    unused.Finalize(0x0042, true);
    FF_EXPECT_EQ(ApplyFixupAndValidate(unused.buf.data(), unused.buf.size(), 512),
                 FixupResult::NotInUse);

    // Torn sector: sector 0 has USN, sector 1 has mismatched garbage.
    SyntheticMftBuilder torn(1024, 0x0001);
    WriteU16(torn.buf.data() + 510, 0x1111);
    WriteU16(torn.buf.data() + 1022, 0x2222);
    torn.Finalize(0x0042, true);
    WriteU16(torn.buf.data() + 1022, 0x9999);
    FF_EXPECT_EQ(ApplyFixupAndValidate(torn.buf.data(), torn.buf.size(), 512),
                 FixupResult::Malformed);

    // Bad sizes and null buffer.
    FF_EXPECT_EQ(ApplyFixupAndValidate(nullptr, 1024, 512), FixupResult::Malformed);
    FF_EXPECT_EQ(ApplyFixupAndValidate(torn.buf.data(), 511, 512), FixupResult::Malformed);
    FF_EXPECT_EQ(ApplyFixupAndValidate(torn.buf.data(), 600, 512), FixupResult::Malformed);
    FF_EXPECT_EQ(ApplyFixupAndValidate(torn.buf.data(), 1024, 0), FixupResult::Malformed);

    // Unaligned / out-of-bounds USA offset.
    SyntheticMftBuilder badUsa(1024, 0x0001);
    badUsa.Finalize(0x0042, true);
    WriteU16(badUsa.buf.data() + 4, 49); // odd offset
    FF_EXPECT_EQ(ApplyFixupAndValidate(badUsa.buf.data(), badUsa.buf.size(), 512),
                 FixupResult::Malformed);
}

FF_TEST(MftParser, PrefersWin32NameMergesDirectoryFlagAndNeverForwardsData) {
    // Directory record: header flag 0x0002 set, $STANDARD_INFORMATION lacks 0x10.
    SyntheticMftBuilder dir(1024, 0x0001 | 0x0002);
    dir.AddStandardInfo(111, 222, 333, 0x00000001 /* READONLY */);
    dir.AddFileName(5, 0, 0, 2 /* DOS 8.3 */, u"LONGFO~1");
    dir.AddFileName(5, 8192, 4096, 1 /* Win32 */, u"LongFolderName");
    dir.AddResidentData("TOP_SECRET_RESIDENT_FILE_CONTENT");
    dir.Finalize(0x0101, true);

    FF_REQUIRE_EQ(ApplyFixupAndValidate(dir.buf.data(), dir.buf.size(), 512), FixupResult::Ok);
    const auto parsed = ParseMftAttributes(dir.buf.data(), dir.buf.size());
    FF_REQUIRE_TRUE(parsed.has_value());
    FF_EXPECT_EQ(parsed->fileName, u"LongFolderName");
    FF_EXPECT_EQ(parsed->parentFileReferenceNumber, 5u);
    FF_EXPECT_EQ(parsed->creationTime, 111u);
    FF_EXPECT_EQ(parsed->lastModifiedTime, 222u);
    FF_EXPECT_EQ(parsed->lastAccessTime, 333u);
    FF_EXPECT_EQ(parsed->sizeBytes, 4096u);
    FF_EXPECT_EQ(parsed->allocatedSizeBytes, 8192u);
    FF_EXPECT_EQ((parsed->fileAttributes & 0x10u), 0x10u);
    FF_EXPECT_EQ((parsed->fileAttributes & 0x01u), 0x01u);

    // DOS-only record still succeeds when no Win32 name exists.
    SyntheticMftBuilder dosOnly(1024, 0x0001);
    dosOnly.AddStandardInfo(1, 2, 3, 0x20);
    dosOnly.AddFileName(5, 512, 12, 2 /* DOS */, u"SHORT.TXT");
    dosOnly.Finalize(0x0202, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(dosOnly.buf.data(), dosOnly.buf.size(), 512), FixupResult::Ok);
    const auto parsedDos = ParseMftAttributes(dosOnly.buf.data(), dosOnly.buf.size());
    FF_REQUIRE_TRUE(parsedDos.has_value());
    FF_EXPECT_EQ(parsedDos->fileName, u"SHORT.TXT");

    // Win32-before-DOS keeps the first Win32 name (never overwritten by DOS or later Win32).
    SyntheticMftBuilder win32First(1024, 0x0001);
    win32First.AddStandardInfo(10, 20, 30, 0x20);
    win32First.AddFileName(5, 16384, 9001, 1 /* Win32 */, u"PrimaryWin32Name.cpp");
    win32First.AddFileName(5, 0, 0, 2 /* DOS */, u"PRIMAR~1.CPP");
    win32First.AddFileName(5, 4096, 100, 1 /* second Win32 hardlink */, u"AliasName.cpp");
    win32First.Finalize(0x0203, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(win32First.buf.data(), win32First.buf.size(), 512), FixupResult::Ok);
    const auto parsedWin32First = ParseMftAttributes(win32First.buf.data(), win32First.buf.size());
    FF_REQUIRE_TRUE(parsedWin32First.has_value());
    FF_EXPECT_EQ(parsedWin32First->fileName, u"PrimaryWin32Name.cpp");
    FF_EXPECT_EQ(parsedWin32First->sizeBytes, 9001u);
    FF_EXPECT_EQ(parsedWin32First->allocatedSizeBytes, 16384u);

    // DOS-before-Win32 followed by a second Win32 picks the first Win32 name.
    SyntheticMftBuilder dosThenTwoWin32(1024, 0x0001);
    dosThenTwoWin32.AddStandardInfo(10, 20, 30, 0x20);
    dosThenTwoWin32.AddFileName(5, 4096, 50, 2 /* DOS */, u"REPORT~1.PDF");
    dosThenTwoWin32.AddFileName(5, 8192, 5000, 3 /* Win32AndDos */, u"Report2026.pdf");
    dosThenTwoWin32.AddFileName(5, 16384, 9999, 1 /* Win32 */, u"Hardlink.pdf");
    dosThenTwoWin32.Finalize(0x0204, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(dosThenTwoWin32.buf.data(), dosThenTwoWin32.buf.size(), 512), FixupResult::Ok);
    const auto parsedDosThenWin32 = ParseMftAttributes(dosThenTwoWin32.buf.data(), dosThenTwoWin32.buf.size());
    FF_REQUIRE_TRUE(parsedDosThenWin32.has_value());
    FF_EXPECT_EQ(parsedDosThenWin32->fileName, u"Report2026.pdf");
    FF_EXPECT_EQ(parsedDosThenWin32->sizeBytes, 5000u);
    FF_EXPECT_EQ(parsedDosThenWin32->allocatedSizeBytes, 8192u);

    // A malformed second $FILE_NAME (out-of-bounds valueLength) STILL rejects
    // the whole record even after a valid Win32 name was already seen.
    SyntheticMftBuilder badSecondName(1024, 0x0001);
    badSecondName.AddStandardInfo(10, 20, 30, 0x20);
    badSecondName.AddFileName(5, 4096, 100, 1 /* Win32 */, u"GoodName.txt");
    const size_t secondFnPos = badSecondName.writePos;
    badSecondName.AddFileName(5, 0, 0, 2 /* DOS */, u"GOODNA~1.TXT");
    WriteU32(badSecondName.buf.data() + secondFnPos + 16, 4096); // valueLength exceeds recordLength
    badSecondName.Finalize(0x0205, false);
    FF_EXPECT_FALSE(ParseMftAttributes(badSecondName.buf.data(), badSecondName.buf.size()).has_value());
}

FF_TEST(MftParser, FixupRejectsMixedAndTornSectorsAcross1KiBAnd4KiBRecords) {
    // Mixed 1024B record: sector 0 has USN, sector 1 already has trueValue (partially written/torn).
    SyntheticMftBuilder mixed01(1024, 0x0001);
    WriteU16(mixed01.buf.data() + 510, 0x1111);
    WriteU16(mixed01.buf.data() + 1022, 0x2222);
    mixed01.Finalize(0x0042, true);
    WriteU16(mixed01.buf.data() + 1022, 0x2222); // sector 0 = USN (0x0042), sector 1 = trueValue (0x2222)
    FF_EXPECT_EQ(ApplyFixupAndValidate(mixed01.buf.data(), mixed01.buf.size(), 512), FixupResult::Malformed);

    // Mixed 1024B record: sector 0 has trueValue, sector 1 has USN.
    SyntheticMftBuilder mixed10(1024, 0x0001);
    WriteU16(mixed10.buf.data() + 510, 0x3333);
    WriteU16(mixed10.buf.data() + 1022, 0x4444);
    mixed10.Finalize(0x0043, true);
    WriteU16(mixed10.buf.data() + 510, 0x3333); // sector 0 = trueValue, sector 1 = USN
    FF_EXPECT_EQ(ApplyFixupAndValidate(mixed10.buf.data(), mixed10.buf.size(), 512), FixupResult::Malformed);

    // 4096B MFT record (8 x 512B strides): valid restore + torn sector 5 rejection.
    SyntheticMftBuilder bigRec(4096, 0x0001);
    bigRec.writePos = 72; // leave room for 9-entry USA [48..66)
    WriteU16(bigRec.buf.data() + 20, static_cast<uint16_t>(bigRec.writePos));
    bigRec.AddStandardInfo(1, 2, 3, 0x20);
    bigRec.AddFileName(5, 4096, 100, 1, u"big_mft_record.bin");
    for (size_t s = 0; s < 8; ++s) {
        WriteU16(bigRec.buf.data() + (s + 1) * 512 - 2, static_cast<uint16_t>(0xA000u + s));
    }
    bigRec.Finalize(0x0777, true);
    std::vector<uint8_t> tornBig = bigRec.buf;
    WriteU16(tornBig.data() + 6 * 512 - 2, 0xDEAD); // corrupt sector 5 tail
    FF_EXPECT_EQ(ApplyFixupAndValidate(tornBig.data(), tornBig.size(), 4096), FixupResult::Malformed);

    FF_REQUIRE_EQ(ApplyFixupAndValidate(bigRec.buf.data(), bigRec.buf.size(), 4096), FixupResult::Ok);
    for (size_t s = 0; s < 8; ++s) {
        uint16_t tail = 0;
        std::memcpy(&tail, bigRec.buf.data() + (s + 1) * 512 - 2, sizeof(tail));
        FF_EXPECT_EQ(tail, static_cast<uint16_t>(0xA000u + s));
    }
    // Idempotent second call when already restored, and attributes parse cleanly.
    FF_EXPECT_EQ(ApplyFixupAndValidate(bigRec.buf.data(), bigRec.buf.size(), 4096), FixupResult::Ok);
    const auto parsedBig = ParseMftAttributes(bigRec.buf.data(), bigRec.buf.size());
    FF_REQUIRE_TRUE(parsedBig.has_value());
    FF_EXPECT_EQ(parsedBig->fileName, u"big_mft_record.bin");
}

FF_TEST(MftParser, IsolatesMalformedAttributesWithoutInfiniteLoops) {
    // Zero-length attribute record must fail cleanly (no infinite loop).
    SyntheticMftBuilder zeroLen(1024, 0x0001);
    zeroLen.AddStandardInfo(1, 2, 3, 0);
    const size_t badAttrPos = zeroLen.writePos;
    WriteU32(zeroLen.buf.data() + badAttrPos, 0x30);
    WriteU32(zeroLen.buf.data() + badAttrPos + 4, 0); // invalid recordLength < 24
    WriteU32(zeroLen.buf.data() + 24, 512);
    FF_EXPECT_FALSE(ParseMftAttributes(zeroLen.buf.data(), zeroLen.buf.size()).has_value());

    // Truncated $STANDARD_INFORMATION (< 36 bytes) rejects the whole record.
    SyntheticMftBuilder shortSi(1024, 0x0001);
    uint8_t* a = shortSi.buf.data() + shortSi.writePos;
    WriteU32(a + 0, 0x10);
    WriteU32(a + 4, 48);
    a[8] = 0;
    WriteU32(a + 16, 20); // too short for $STANDARD_INFORMATION
    WriteU16(a + 20, 24);
    shortSi.writePos += 48;
    shortSi.AddFileName(5, 0, 0, 1, u"file.txt");
    shortSi.Finalize(0x0005, false);
    FF_EXPECT_FALSE(ParseMftAttributes(shortSi.buf.data(), shortSi.buf.size()).has_value());

    // Missing end marker rejects the record.
    SyntheticMftBuilder noEnd(1024, 0x0001);
    noEnd.AddStandardInfo(1, 2, 3, 0);
    noEnd.AddFileName(5, 0, 0, 1, u"file.txt");
    WriteU32(noEnd.buf.data() + 24, static_cast<uint32_t>(noEnd.writePos));
    FF_EXPECT_FALSE(ParseMftAttributes(noEnd.buf.data(), noEnd.buf.size()).has_value());

    // Value offset + value length exceeding attribute record length rejects the record.
    SyntheticMftBuilder overflowVal(1024, 0x0001);
    overflowVal.AddStandardInfo(1, 2, 3, 0);
    const size_t fnPos = overflowVal.writePos;
    overflowVal.AddFileName(5, 0, 0, 1, u"abc");
    WriteU32(overflowVal.buf.data() + fnPos + 16, 999); // valueLength > recordLength
    overflowVal.Finalize(0x0007, false);
    FF_EXPECT_FALSE(ParseMftAttributes(overflowVal.buf.data(), overflowVal.buf.size()).has_value());
}

FF_TEST(MftParser, UnnamedResidentDataHeaderSuppliesRoundedSizeWithoutForwardingContent) {
    // Stale $FILE_NAME sizes (0/0) overridden by unnamed resident $DATA header.
    SyntheticMftBuilder b13(1024, 0x0001);
    b13.AddStandardInfo(10, 20, 30, 0x20);
    b13.AddFileName(5, 0, 0, 1, u"small.txt");
    b13.AddResidentData("SECRET_13BYTE");
    b13.Finalize(0x0301, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(b13.buf.data(), b13.buf.size(), 512), FixupResult::Ok);
    const auto p13 = ParseMftAttributes(b13.buf.data(), b13.buf.size());
    FF_REQUIRE_TRUE(p13.has_value());
    FF_EXPECT_EQ(p13->fileName, u"small.txt");
    FF_EXPECT_EQ(p13->sizeBytes, 13u);
    FF_EXPECT_EQ(p13->allocatedSizeBytes, 16u); // (13 + 7) & ~7

    // 0-byte resident $DATA yields 0 logical and 0 allocated.
    SyntheticMftBuilder b0(1024, 0x0001);
    b0.AddStandardInfo(10, 20, 30, 0x20);
    b0.AddFileName(5, 4096, 999, 1, u"empty.txt");
    b0.AddResidentData("");
    b0.Finalize(0x0302, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(b0.buf.data(), b0.buf.size(), 512), FixupResult::Ok);
    const auto p0 = ParseMftAttributes(b0.buf.data(), b0.buf.size());
    FF_REQUIRE_TRUE(p0.has_value());
    FF_EXPECT_EQ(p0->sizeBytes, 0u);
    FF_EXPECT_EQ(p0->allocatedSizeBytes, 0u);

    // 8-byte exact resident $DATA stays 8 allocated.
    SyntheticMftBuilder b8(1024, 0x0001);
    b8.AddStandardInfo(10, 20, 30, 0x20);
    b8.AddFileName(5, 0, 0, 1, u"exact8.bin");
    b8.AddResidentData("12345678");
    b8.Finalize(0x0303, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(b8.buf.data(), b8.buf.size(), 512), FixupResult::Ok);
    const auto p8 = ParseMftAttributes(b8.buf.data(), b8.buf.size());
    FF_REQUIRE_TRUE(p8.has_value());
    FF_EXPECT_EQ(p8->sizeBytes, 8u);
    FF_EXPECT_EQ(p8->allocatedSizeBytes, 8u);
}

FF_TEST(MftParser, NonResidentDataOverridesStaleFileNameIgnoresAdsAndRejectsMalformed) {
    // Primary unnamed non-resident $DATA (lowestVcn == 0) overrides stale $FILE_NAME sizes.
    SyntheticMftBuilder primary(1024, 0x0001);
    primary.AddStandardInfo(100, 200, 300, 0x20);
    primary.AddFileName(5, 4096, 100, 1, u"growing.log");
    primary.AddNonResidentData(0, 65536, 54321);
    primary.Finalize(0x0401, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(primary.buf.data(), primary.buf.size(), 512), FixupResult::Ok);
    const auto parsedPrimary = ParseMftAttributes(primary.buf.data(), primary.buf.size());
    FF_REQUIRE_TRUE(parsedPrimary.has_value());
    FF_EXPECT_EQ(parsedPrimary->sizeBytes, 54321u);
    FF_EXPECT_EQ(parsedPrimary->allocatedSizeBytes, 65536u);

    // Compressed non-resident primary extent reads TotalAllocated (offset 64).
    SyntheticMftBuilder compressed(1024, 0x0001);
    compressed.AddStandardInfo(100, 200, 300, 0x20);
    compressed.AddFileName(5, 4096, 100, 1, u"compressed.bin");
    compressed.AddNonResidentData(0, 65536, 54321, {}, 0x0001 /* compressed */, 4, 16384);
    compressed.Finalize(0x0402, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(compressed.buf.data(), compressed.buf.size(), 512), FixupResult::Ok);
    const auto parsedComp = ParseMftAttributes(compressed.buf.data(), compressed.buf.size());
    FF_REQUIRE_TRUE(parsedComp.has_value());
    FF_EXPECT_EQ(parsedComp->sizeBytes, 54321u);
    FF_EXPECT_EQ(parsedComp->allocatedSizeBytes, 16384u);

    // Named ADS (nameLength != 0) and non-zero lowestVcn extents are ignored in favor of primary unnamed $DATA.
    SyntheticMftBuilder adsAndExtents(1024, 0x0001);
    adsAndExtents.AddStandardInfo(100, 200, 300, 0x20);
    adsAndExtents.AddFileName(5, 4096, 100, 1, u"video.mp4");
    adsAndExtents.AddResidentData("ZoneId=3", u"Zone.Identifier");
    adsAndExtents.AddNonResidentData(0, 1048576, 999999, u"AltStream");
    adsAndExtents.AddNonResidentData(16 /* non-zero lowestVcn */, 888888, 777777);
    adsAndExtents.AddNonResidentData(0 /* primary extent */, 32768, 25000);
    adsAndExtents.Finalize(0x0403, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(adsAndExtents.buf.data(), adsAndExtents.buf.size(), 512), FixupResult::Ok);
    const auto parsedMixed = ParseMftAttributes(adsAndExtents.buf.data(), adsAndExtents.buf.size());
    FF_REQUIRE_TRUE(parsedMixed.has_value());
    FF_EXPECT_EQ(parsedMixed->sizeBytes, 25000u);
    FF_EXPECT_EQ(parsedMixed->allocatedSizeBytes, 32768u);

    // Only named ADS + non-zero lowestVcn (no primary unnamed $DATA) -> falls back to $FILE_NAME.
    SyntheticMftBuilder adsOnly(1024, 0x0001);
    adsOnly.AddStandardInfo(100, 200, 300, 0x20);
    adsOnly.AddFileName(5, 8192, 2500, 1, u"fallback.dat");
    adsOnly.AddNonResidentData(0, 1048576, 999999, u"Zone.Identifier");
    adsOnly.AddNonResidentData(8, 65536, 40000);
    adsOnly.Finalize(0x0404, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(adsOnly.buf.data(), adsOnly.buf.size(), 512), FixupResult::Ok);
    const auto parsedFallback = ParseMftAttributes(adsOnly.buf.data(), adsOnly.buf.size());
    FF_REQUIRE_TRUE(parsedFallback.has_value());
    FF_EXPECT_EQ(parsedFallback->sizeBytes, 2500u);
    FF_EXPECT_EQ(parsedFallback->allocatedSizeBytes, 8192u);

    // Malformed unnamed $DATA headers MUST be rejected safely (std::nullopt):
    // 1) Resident unnamed $DATA with valueOffset + valueLength > recordLength.
    SyntheticMftBuilder badResLen(1024, 0x0001);
    badResLen.AddStandardInfo(1, 2, 3, 0x20);
    badResLen.AddFileName(5, 0, 0, 1, u"bad1.bin");
    const size_t badResPos = badResLen.writePos;
    badResLen.AddResidentData("abcd");
    WriteU32(badResLen.buf.data() + badResPos + 16, 512); // exceeds recordLength
    badResLen.Finalize(0x0405, false);
    FF_EXPECT_FALSE(ParseMftAttributes(badResLen.buf.data(), badResLen.buf.size()).has_value());

    // 2) Resident unnamed $DATA with valueOffset < 24.
    SyntheticMftBuilder badResOff(1024, 0x0001);
    badResOff.AddStandardInfo(1, 2, 3, 0x20);
    badResOff.AddFileName(5, 0, 0, 1, u"bad2.bin");
    const size_t badOffPos = badResOff.writePos;
    badResOff.AddResidentData("abcd");
    WriteU16(badResOff.buf.data() + badOffPos + 20, 16); // valueOffset < 24
    badResOff.Finalize(0x0406, false);
    FF_EXPECT_FALSE(ParseMftAttributes(badResOff.buf.data(), badResOff.buf.size()).has_value());

    // 3) Non-resident unnamed $DATA with recordLength < 64.
    SyntheticMftBuilder badNrShort(1024, 0x0001);
    badNrShort.AddStandardInfo(1, 2, 3, 0x20);
    badNrShort.AddFileName(5, 0, 0, 1, u"bad3.bin");
    uint8_t* nrShort = badNrShort.buf.data() + badNrShort.writePos;
    WriteU32(nrShort + 0, 0x80);
    WriteU32(nrShort + 4, 48); // < 64
    nrShort[8] = 1; // non-resident
    badNrShort.writePos += 48;
    badNrShort.Finalize(0x0407, false);
    FF_EXPECT_FALSE(ParseMftAttributes(badNrShort.buf.data(), badNrShort.buf.size()).has_value());

    // 4) Compressed non-resident unnamed $DATA with recordLength == 64 (< 72).
    SyntheticMftBuilder badCompShort(1024, 0x0001);
    badCompShort.AddStandardInfo(1, 2, 3, 0x20);
    badCompShort.AddFileName(5, 0, 0, 1, u"bad4.bin");
    uint8_t* nrComp = badCompShort.buf.data() + badCompShort.writePos;
    WriteU32(nrComp + 0, 0x80);
    WriteU32(nrComp + 4, 64); // < 72 required for TotalAllocated
    nrComp[8] = 1;
    WriteU16(nrComp + 12, 0x0001); // compressed
    WriteU64(nrComp + 16, 0);      // lowestVcn == 0
    nrComp[34] = 4;                // compressionUnit != 0
    badCompShort.writePos += 64;
    badCompShort.Finalize(0x0408, false);
    FF_EXPECT_FALSE(ParseMftAttributes(badCompShort.buf.data(), badCompShort.buf.size()).has_value());

    // 5) Unnamed $DATA with invalid formCode (2).
    SyntheticMftBuilder badForm(1024, 0x0001);
    badForm.AddStandardInfo(1, 2, 3, 0x20);
    badForm.AddFileName(5, 0, 0, 1, u"bad5.bin");
    uint8_t* nrBadForm = badForm.buf.data() + badForm.writePos;
    WriteU32(nrBadForm + 0, 0x80);
    WriteU32(nrBadForm + 4, 64);
    nrBadForm[8] = 2; // invalid formCode
    badForm.writePos += 64;
    badForm.Finalize(0x0409, false);
    FF_EXPECT_FALSE(ParseMftAttributes(badForm.buf.data(), badForm.buf.size()).has_value());
}

FF_TEST(MftParser, RejectsExtensionRecordsWithNonZeroBaseFileRecordSegment) {
    // MFT extension record: BaseFileRecordSegment has non-zero 48-bit segment number.
    SyntheticMftBuilder ext(1024, 0x0001);
    ext.SetBaseFileRecordSegment(0x000100000000002AULL); // seq=1, segment=42
    ext.AddStandardInfo(10, 20, 30, 0x20);
    ext.AddFileName(5, 4096, 123, 1, u"extension_child.txt");
    ext.Finalize(0x0501, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(ext.buf.data(), ext.buf.size(), 512), FixupResult::Ok);
    FF_EXPECT_FALSE(ParseMftAttributes(ext.buf.data(), ext.buf.size()).has_value());

    // Minimal non-zero segment number (1) is also rejected.
    SyntheticMftBuilder extMin(1024, 0x0001);
    extMin.SetBaseFileRecordSegment(1ULL);
    extMin.AddStandardInfo(10, 20, 30, 0x20);
    extMin.AddFileName(5, 4096, 123, 1, u"ext_min.txt");
    extMin.Finalize(0x0502, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(extMin.buf.data(), extMin.buf.size(), 512), FixupResult::Ok);
    FF_EXPECT_FALSE(ParseMftAttributes(extMin.buf.data(), extMin.buf.size()).has_value());

    // Base record (BaseFileRecordSegment == 0) parses cleanly.
    SyntheticMftBuilder base(1024, 0x0001);
    base.SetBaseFileRecordSegment(0ULL);
    base.AddStandardInfo(10, 20, 30, 0x20);
    base.AddFileName(5, 4096, 123, 1, u"base_record.txt");
    base.Finalize(0x0503, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(base.buf.data(), base.buf.size(), 512), FixupResult::Ok);
    const auto parsedBase = ParseMftAttributes(base.buf.data(), base.buf.size());
    FF_REQUIRE_TRUE(parsedBase.has_value());
    FF_EXPECT_EQ(parsedBase->fileName, u"base_record.txt");
}

FF_TEST(MftParser, ParseMftDataRunsDecodesMultiRunDeltasAndClampsValidDataSize) {
    // 4 contiguous/fragmented runs exercising positive and negative 1/2/3-byte
    // two's-complement LCN deltas:
    //   Run 0: len=16   (0x10),   delta=+4660  (0x1234)   -> lcn=4660
    //   Run 1: len=300  (0x012C), delta=-200   (0xFF38)   -> lcn=4460
    //   Run 2: len=5    (0x05),   delta=-60    (0xC4)     -> lcn=4400
    //   Run 3: len=8    (0x08),   delta=+65536 (0x010000) -> lcn=69936
    const std::vector<uint8_t> runs = {
        0x21, 0x10, 0x34, 0x12,
        0x22, 0x2C, 0x01, 0x38, 0xFF,
        0x11, 0x05, 0xC4,
        0x31, 0x08, 0x00, 0x00, 0x01,
        0x00, // terminator
    };

    // Case 1: validDataLength == 0 -> falls back to dataSize.
    SyntheticMftBuilder zeroVdl(1024, 0x0001);
    zeroVdl.AddStandardInfo(10, 20, 30, 0x06);
    zeroVdl.AddFileName(5, 0, 0, 1, u"$MFT");
    zeroVdl.AddNonResidentDataWithRuns(runs, 1347584, 1048576, 0);
    zeroVdl.Finalize(0x0601, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(zeroVdl.buf.data(), zeroVdl.buf.size(), 512), FixupResult::Ok);

    uint64_t validDataSize = 0;
    const auto extents = ParseMftDataRuns(zeroVdl.buf.data(), zeroVdl.buf.size(), 100000, &validDataSize);
    FF_REQUIRE_TRUE(extents.has_value());
    FF_REQUIRE_EQ(extents->size(), size_t{4});
    FF_EXPECT_EQ((*extents)[0].lcn, 4660u);
    FF_EXPECT_EQ((*extents)[0].clusterCount, 16u);
    FF_EXPECT_EQ((*extents)[1].lcn, 4460u);
    FF_EXPECT_EQ((*extents)[1].clusterCount, 300u);
    FF_EXPECT_EQ((*extents)[2].lcn, 4400u);
    FF_EXPECT_EQ((*extents)[2].clusterCount, 5u);
    FF_EXPECT_EQ((*extents)[3].lcn, 69936u);
    FF_EXPECT_EQ((*extents)[3].clusterCount, 8u);
    FF_EXPECT_EQ(validDataSize, 1048576u);

    // Case 2: 0 < validDataLength < dataSize -> clamps to validDataLength.
    SyntheticMftBuilder smallerVdl(1024, 0x0001);
    smallerVdl.AddStandardInfo(10, 20, 30, 0x06);
    smallerVdl.AddFileName(5, 0, 0, 1, u"$MFT");
    smallerVdl.AddNonResidentDataWithRuns(runs, 1347584, 1048576, 524288);
    smallerVdl.Finalize(0x0602, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(smallerVdl.buf.data(), smallerVdl.buf.size(), 512), FixupResult::Ok);

    uint64_t clampedVdl = 0;
    const auto extentsSmaller = ParseMftDataRuns(
        smallerVdl.buf.data(), smallerVdl.buf.size(), 100000, &clampedVdl);
    FF_REQUIRE_TRUE(extentsSmaller.has_value());
    FF_EXPECT_EQ(extentsSmaller->size(), size_t{4});
    FF_EXPECT_EQ(clampedVdl, 524288u);

    // Case 3: validDataLength > dataSize -> clamps to dataSize.
    SyntheticMftBuilder largerVdl(1024, 0x0001);
    largerVdl.AddStandardInfo(10, 20, 30, 0x06);
    largerVdl.AddFileName(5, 0, 0, 1, u"$MFT");
    largerVdl.AddNonResidentDataWithRuns(runs, 1347584, 1048576, 2097152);
    largerVdl.Finalize(0x0603, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(largerVdl.buf.data(), largerVdl.buf.size(), 512), FixupResult::Ok);

    uint64_t clampedDataSize = 0;
    const auto extentsLarger = ParseMftDataRuns(
        largerVdl.buf.data(), largerVdl.buf.size(), 100000, &clampedDataSize);
    FF_REQUIRE_TRUE(extentsLarger.has_value());
    FF_EXPECT_EQ(clampedDataSize, 1048576u);
}

FF_TEST(MftParser, ParseMftDataRunsRejectsAttributeListSparseNegativeOutOfVolumeAndTruncated) {
    const std::vector<uint8_t> simpleRun = {0x11, 0x32, 0x64, 0x00}; // lcn=100, count=50

    // 1) $ATTRIBUTE_LIST (0x20) present -> fail closed (fragmented $MFT).
    SyntheticMftBuilder withAttrList(1024, 0x0001);
    withAttrList.AddStandardInfo(10, 20, 30, 0x06);
    withAttrList.AddAttributeList();
    withAttrList.AddNonResidentDataWithRuns(simpleRun, 204800, 204800, 204800);
    withAttrList.Finalize(0x0701, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(withAttrList.buf.data(), withAttrList.buf.size(), 512), FixupResult::Ok);
    FF_EXPECT_FALSE(ParseMftDataRuns(withAttrList.buf.data(), withAttrList.buf.size(), 1000).has_value());

    // 2) Sparse run (offBytes == 0) -> fail closed.
    SyntheticMftBuilder sparseRun(1024, 0x0001);
    sparseRun.AddStandardInfo(10, 20, 30, 0x06);
    sparseRun.AddNonResidentDataWithRuns({0x01, 0x10, 0x00}, 65536, 65536, 65536);
    sparseRun.Finalize(0x0702, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(sparseRun.buf.data(), sparseRun.buf.size(), 512), FixupResult::Ok);
    FF_EXPECT_FALSE(ParseMftDataRuns(sparseRun.buf.data(), sparseRun.buf.size(), 1000).has_value());

    // 3) Negative accumulated LCN (+10 then -11 = -1) -> fail closed.
    SyntheticMftBuilder negativeLcn(1024, 0x0001);
    negativeLcn.AddStandardInfo(10, 20, 30, 0x06);
    negativeLcn.AddNonResidentDataWithRuns({0x11, 0x04, 0x0A, 0x11, 0x04, 0xF5, 0x00}, 32768, 32768, 32768);
    negativeLcn.Finalize(0x0703, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(negativeLcn.buf.data(), negativeLcn.buf.size(), 512), FixupResult::Ok);
    FF_EXPECT_FALSE(ParseMftDataRuns(negativeLcn.buf.data(), negativeLcn.buf.size(), 1000).has_value());

    // 4) Out-of-volume extent (lcn=100, count=50 -> requires >= 150 clusters).
    SyntheticMftBuilder outOfVol(1024, 0x0001);
    outOfVol.AddStandardInfo(10, 20, 30, 0x06);
    outOfVol.AddNonResidentDataWithRuns(simpleRun, 204800, 204800, 204800);
    outOfVol.Finalize(0x0704, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(outOfVol.buf.data(), outOfVol.buf.size(), 512), FixupResult::Ok);
    FF_EXPECT_FALSE(ParseMftDataRuns(outOfVol.buf.data(), outOfVol.buf.size(), 149).has_value());
    FF_EXPECT_FALSE(ParseMftDataRuns(outOfVol.buf.data(), outOfVol.buf.size(), 0).has_value());
    FF_EXPECT_TRUE(ParseMftDataRuns(outOfVol.buf.data(), outOfVol.buf.size(), 150).has_value());

    // 5) Truncated mapping pair (declares 4+4=8 payload bytes when only 7 remain in attribute).
    SyntheticMftBuilder truncatedRun(1024, 0x0001);
    truncatedRun.AddStandardInfo(10, 20, 30, 0x06);
    truncatedRun.AddNonResidentDataWithRuns({0x44, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07},
                                            4096, 4096, 4096);
    truncatedRun.Finalize(0x0705, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(truncatedRun.buf.data(), truncatedRun.buf.size(), 512), FixupResult::Ok);
    FF_EXPECT_FALSE(ParseMftDataRuns(truncatedRun.buf.data(), truncatedRun.buf.size(), 100000).has_value());

    // 6) Missing 0x00 terminator before end of attribute (exact 8-byte runs with no 0x00 byte).
    SyntheticMftBuilder noTerminator(1024, 0x0001);
    noTerminator.AddStandardInfo(10, 20, 30, 0x06);
    noTerminator.AddNonResidentDataWithRuns({0x21, 0x04, 0x0A, 0x00, 0x21, 0x04, 0x05, 0x00},
                                            32768, 32768, 32768);
    noTerminator.Finalize(0x0706, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(noTerminator.buf.data(), noTerminator.buf.size(), 512), FixupResult::Ok);
    FF_EXPECT_FALSE(ParseMftDataRuns(noTerminator.buf.data(), noTerminator.buf.size(), 100000).has_value());

    // 7) Resident $DATA and null/too-small buffers -> fail closed.
    SyntheticMftBuilder residentOnly(1024, 0x0001);
    residentOnly.AddStandardInfo(10, 20, 30, 0x06);
    residentOnly.AddResidentData("not_nonresident");
    residentOnly.Finalize(0x0707, true);
    FF_REQUIRE_EQ(ApplyFixupAndValidate(residentOnly.buf.data(), residentOnly.buf.size(), 512), FixupResult::Ok);
    FF_EXPECT_FALSE(ParseMftDataRuns(residentOnly.buf.data(), residentOnly.buf.size(), 1000).has_value());
    FF_EXPECT_FALSE(ParseMftDataRuns(nullptr, 1024, 1000).has_value());
}

// ---------------------------------------------------------------------------
// UsnRecordParser tests
// ---------------------------------------------------------------------------

FF_TEST(UsnRecordParser, DecodesValidV2AndV3Records) {
    const std::u16string name = u"delta.log";
    const uint16_t nameBytes = static_cast<uint16_t>(name.size() * 2);

    // USN_RECORD_V2
    const size_t v2Off = offsetof(USN_RECORD_V2, FileName);
    std::vector<uint8_t> v2Buf(v2Off + nameBytes, 0);
    USN_RECORD_V2 v2{};
    v2.RecordLength = static_cast<DWORD>(v2Buf.size());
    v2.MajorVersion = 2;
    v2.MinorVersion = 0;
    v2.FileReferenceNumber = 0x1000000000042ULL;
    v2.ParentFileReferenceNumber = 5;
    v2.Usn = 987654;
    v2.TimeStamp.QuadPart = 1337000000;
    v2.Reason = USN_REASON_DATA_EXTEND;
    v2.FileAttributes = FILE_ATTRIBUTE_ARCHIVE;
    v2.FileNameLength = nameBytes;
    v2.FileNameOffset = static_cast<WORD>(v2Off);
    std::memcpy(v2Buf.data(), &v2, v2Off);
    std::memcpy(v2Buf.data() + v2Off, name.data(), nameBytes);

    const auto decodedV2 = DecodeUsnRecord(v2Buf.data(), v2Buf.size());
    FF_REQUIRE_TRUE(decodedV2.has_value());
    FF_EXPECT_EQ(decodedV2->usn, 987654u);
    FF_EXPECT_EQ(decodedV2->fileReferenceNumber, 0x1000000000042ULL);
    FF_EXPECT_EQ(decodedV2->parentFileReferenceNumber, 5u);
    FF_EXPECT_EQ(decodedV2->fileNameLength, nameBytes);
    FF_EXPECT_EQ(decodedV2->fileNameOffset, static_cast<uint16_t>(v2Off));

    // USN_RECORD_V3 with zero high 64 bits (NTFS representation).
    const size_t v3Off = offsetof(USN_RECORD_V3, FileName);
    std::vector<uint8_t> v3Buf(v3Off + nameBytes, 0);
    USN_RECORD_V3 v3{};
    v3.RecordLength = static_cast<DWORD>(v3Buf.size());
    v3.MajorVersion = 3;
    const uint64_t frnLow = 0x2000000000099ULL;
    const uint64_t parentLow = 5;
    std::memcpy(&v3.FileReferenceNumber, &frnLow, sizeof(frnLow));
    std::memcpy(&v3.ParentFileReferenceNumber, &parentLow, sizeof(parentLow));
    v3.Usn = 112233;
    v3.Reason = USN_REASON_FILE_CREATE;
    v3.FileNameLength = nameBytes;
    v3.FileNameOffset = static_cast<WORD>(v3Off);
    std::memcpy(v3Buf.data(), &v3, v3Off);
    std::memcpy(v3Buf.data() + v3Off, name.data(), nameBytes);

    const auto decodedV3 = DecodeUsnRecord(v3Buf.data(), v3Buf.size());
    FF_REQUIRE_TRUE(decodedV3.has_value());
    FF_EXPECT_EQ(decodedV3->fileReferenceNumber, frnLow);
    FF_EXPECT_EQ(decodedV3->parentFileReferenceNumber, parentLow);
    FF_EXPECT_EQ(decodedV3->usn, 112233u);
}

FF_TEST(UsnRecordParser, RejectsNonZeroHighFileIdUnsupportedVersionsAndBadBounds) {
    // V3 with non-zero high 64 bits in FileReferenceNumber must fail closed (never truncate).
    const size_t v3Off = offsetof(USN_RECORD_V3, FileName);
    std::vector<uint8_t> v3Buf(v3Off + 4, 0);
    USN_RECORD_V3 v3{};
    v3.RecordLength = static_cast<DWORD>(v3Buf.size());
    v3.MajorVersion = 3;
    const uint64_t nonZeroHigh = 1;
    std::memcpy(reinterpret_cast<uint8_t*>(&v3.FileReferenceNumber) + 8, &nonZeroHigh, 8);
    v3.FileNameLength = 4;
    v3.FileNameOffset = static_cast<WORD>(v3Off);
    std::memcpy(v3Buf.data(), &v3, v3Off);
    FF_EXPECT_FALSE(DecodeUsnRecord(v3Buf.data(), v3Buf.size()).has_value());

    // Unsupported major version (V4).
    std::vector<uint8_t> v4Buf(v3Buf);
    USN_RECORD_COMMON_HEADER hdr{};
    hdr.RecordLength = static_cast<DWORD>(v4Buf.size());
    hdr.MajorVersion = 4;
    std::memcpy(v4Buf.data(), &hdr, sizeof(hdr));
    FF_EXPECT_FALSE(DecodeUsnRecord(v4Buf.data(), v4Buf.size()).has_value());

    // Odd UTF-16 byte length, RecordLength > recordSize, FileNameOffset inside fixed header.
    const size_t v2Off = offsetof(USN_RECORD_V2, FileName);
    std::vector<uint8_t> badV2(v2Off + 6, 0);
    USN_RECORD_V2 rec{};
    rec.RecordLength = static_cast<DWORD>(badV2.size());
    rec.MajorVersion = 2;
    rec.FileNameOffset = static_cast<WORD>(v2Off);
    rec.FileNameLength = 3; // odd byte count
    std::memcpy(badV2.data(), &rec, v2Off);
    FF_EXPECT_FALSE(DecodeUsnRecord(badV2.data(), badV2.size()).has_value());

    rec.FileNameLength = 4;
    rec.FileNameOffset = static_cast<WORD>(v2Off - 2); // overlaps fixed fields
    std::memcpy(badV2.data(), &rec, v2Off);
    FF_EXPECT_FALSE(DecodeUsnRecord(badV2.data(), badV2.size()).has_value());

    rec.FileNameOffset = static_cast<WORD>(v2Off);
    rec.RecordLength = static_cast<DWORD>(badV2.size() + 8); // exceeds buffer
    std::memcpy(badV2.data(), &rec, v2Off);
    FF_EXPECT_FALSE(DecodeUsnRecord(badV2.data(), badV2.size()).has_value());

    FF_EXPECT_FALSE(DecodeUsnRecord(nullptr, 64).has_value());
    FF_EXPECT_FALSE(DecodeUsnRecord(badV2.data(), 4).has_value());
}

} // namespace

FF_TEST_MAIN("tier1:ntfs-parsers")
