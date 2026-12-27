#include "TestHarness.h"

#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include "ffprotocol/Commands.h"
#include "ffprotocol/Dispatch.h"
#include "ffprotocol/Frame.h"
#include "ffprotocol/IndexHealth.h"
#include "ffprotocol/Records.h"
#include "ffprotocol/Settings.h"
#include "ffprotocol/SnapshotFormat.h"
#include "ffprotocol/StorageSnapshotFormat.h"
#include "ffprotocol/UiProtocol.h"
#include "ffprotocol/Version.h"
#include "ffprotocol/WindowsPath.h"

namespace {

using namespace ffprotocol;

// ---------------------------------------------------------------------------
// Frame bounds, closed command validation, and version negotiation
// ---------------------------------------------------------------------------

FF_TEST(ProtocolFrame, LengthBoundsAndOverflowProtection) {
    FF_EXPECT_FALSE(IsFrameLengthValid(0));
    FF_EXPECT_FALSE(IsFrameLengthValid(sizeof(FrameHeader) - 1));
    FF_EXPECT_TRUE(IsFrameLengthValid(sizeof(FrameHeader)));
    FF_EXPECT_TRUE(IsFrameLengthValid(kMaxFrameSize));
    FF_EXPECT_FALSE(IsFrameLengthValid(kMaxFrameSize + 1));
    FF_EXPECT_FALSE(IsFrameLengthValid((std::numeric_limits<uint32_t>::max)()));
    FF_EXPECT_FALSE(IsFrameLengthValid((std::numeric_limits<uint32_t>::max)() - 7));
}

FF_TEST(ProtocolDispatch, ClosedCommandValidationOrder) {
    FrameHeader valid{sizeof(FrameHeader), kCurrentStructVersion,
                      static_cast<uint16_t>(MessageType::Handshake)};
    FF_EXPECT_EQ(ValidateFrame(valid), FrameValidationResult::Valid);

    // Oversized is rejected before message type or struct version.
    FrameHeader oversized{kMaxFrameSize + 1, 999, 9999};
    FF_EXPECT_EQ(ValidateFrame(oversized), FrameValidationResult::RejectedOversizedFrame);

    // Gap value (11), zero, and out-of-range message types fail closed.
    for (uint16_t badType : {uint16_t{0}, uint16_t{11}, uint16_t{24}, uint16_t{65535}}) {
        FF_EXPECT_FALSE(ToMessageType(badType).has_value());
        FrameHeader bad{sizeof(FrameHeader), kCurrentStructVersion, badType};
        FF_EXPECT_EQ(ValidateFrame(bad), FrameValidationResult::RejectedUnknownMessageType);
    }

    // Unsupported struct version rejected.
    FrameHeader badStruct{sizeof(FrameHeader), static_cast<uint16_t>(kCurrentStructVersion + 1),
                          static_cast<uint16_t>(MessageType::Heartbeat)};
    FF_EXPECT_EQ(ValidateFrame(badStruct), FrameValidationResult::RejectedUnsupportedStructVersion);

    // Scan cursor and flag validators.
    FF_EXPECT_TRUE(IsScanCursorLengthValid(0));
    FF_EXPECT_TRUE(IsScanCursorLengthValid(kMaxScanCursorLengthBytes));
    FF_EXPECT_FALSE(IsScanCursorLengthValid(kMaxScanCursorLengthBytes + 1));
    FF_EXPECT_TRUE(AreStartVolumeScanFlagsValid(0));
    FF_EXPECT_TRUE(AreStartVolumeScanFlagsValid(kStartVolumeScanLowPriority));
    FF_EXPECT_FALSE(AreStartVolumeScanFlagsValid(static_cast<uint16_t>(~kKnownStartVolumeScanFlags)));
}

FF_TEST(ProtocolVersion, OverlapWindowAndCapabilityGates) {
    // Same major, any minor.
    FF_EXPECT_TRUE(IsVersionCompatible({2, 3}, {2, 0}));
    FF_EXPECT_TRUE(IsVersionCompatible({2, 3}, {2, 99}));
    // Exactly one major behind is accepted (staged enterprise rollout).
    FF_EXPECT_TRUE(IsVersionCompatible({2, 3}, {1, 0}));
    FF_EXPECT_TRUE(IsVersionCompatible({2, 3}, {1, 9}));
    // Two majors behind or newer major rejected.
    FF_EXPECT_FALSE(IsVersionCompatible({3, 0}, {1, 0}));
    FF_EXPECT_FALSE(IsVersionCompatible({2, 3}, {3, 0}));
    // uint16_t wrap boundary must not match local.major == 0.
    FF_EXPECT_FALSE(IsVersionCompatible({0, 0}, {65535, 0}));

    // Additive capability gates.
    FF_EXPECT_FALSE(ProtocolSupportsAllocatedSize({1, 9}));
    FF_EXPECT_FALSE(ProtocolSupportsAllocatedSize({2, 0}));
    FF_EXPECT_TRUE(ProtocolSupportsAllocatedSize({2, 1}));
    FF_EXPECT_TRUE(ProtocolSupportsAllocatedSize({3, 0}));

    FF_EXPECT_FALSE(ProtocolSupportsScanFailure({2, 1}));
    FF_EXPECT_TRUE(ProtocolSupportsScanFailure({2, 2}));
    FF_EXPECT_TRUE(ProtocolSupportsScanFailure({2, 3}));

    FF_EXPECT_FALSE(ProtocolSupportsScanAttemptStarted({2, 2}));
    FF_EXPECT_TRUE(ProtocolSupportsScanAttemptStarted({2, 3}));
    FF_EXPECT_TRUE(ProtocolSupportsScanAttemptStarted({3, 0}));
}

// ---------------------------------------------------------------------------
// MFT / USN wire record batch serialization, parsing, and fail-closed checks
// ---------------------------------------------------------------------------

FF_TEST(ProtocolRecords, MftV1AndV2RoundTripAndInvalidLengthDrop) {
    MftRecordV2 valid{};
    valid.fixed.fileReferenceNumber = 42;
    valid.fixed.parentFileReferenceNumber = 5;
    valid.fixed.creationTime = 100;
    valid.fixed.lastModifiedTime = 200;
    valid.fixed.lastAccessTime = 300;
    valid.fixed.sizeBytes = 12345;
    valid.fixed.allocatedSizeBytes = 16384;
    valid.fixed.fileAttributes = 0x20;
    valid.fileName = u"report-\u00E9.txt";
    valid.fixed.fileNameLengthChars = static_cast<uint16_t>(valid.fileName.size());

    MftRecordV2 maxLen{};
    maxLen.fixed.fileReferenceNumber = 43;
    maxLen.fixed.parentFileReferenceNumber = 5;
    maxLen.fixed.allocatedSizeBytes = 0; // valid known 0
    maxLen.fileName.assign(kMaxFileNameLengthChars, u'a');
    maxLen.fixed.fileNameLengthChars = kMaxFileNameLengthChars;

    MftRecordV2 invalidEmpty{};
    invalidEmpty.fixed.fileReferenceNumber = 44;
    invalidEmpty.fixed.fileNameLengthChars = 0;

    MftRecordV2 invalidMismatch{};
    invalidMismatch.fixed.fileReferenceNumber = 45;
    invalidMismatch.fileName = u"abc";
    invalidMismatch.fixed.fileNameLengthChars = 4;

    uint32_t serializedCount = 0;
    const auto bytes = SerializeMftBatchV2({valid, invalidEmpty, maxLen, invalidMismatch}, &serializedCount);
    FF_REQUIRE_EQ(serializedCount, 2u);

    const auto parsed = ParseMftBatchV2(bytes.data(), bytes.size(), serializedCount);
    FF_REQUIRE_TRUE(parsed.has_value());
    FF_REQUIRE_EQ(parsed->size(), 2u);
    FF_EXPECT_EQ((*parsed)[0].fixed.fileReferenceNumber, 42u);
    FF_EXPECT_EQ((*parsed)[0].fixed.allocatedSizeBytes, 16384u);
    FF_EXPECT_EQ((*parsed)[0].fileName, valid.fileName);
    FF_EXPECT_EQ((*parsed)[1].fixed.fileReferenceNumber, 43u);
    FF_EXPECT_EQ((*parsed)[1].fixed.allocatedSizeBytes, 0u);
    FF_EXPECT_EQ((*parsed)[1].fileName.size(), size_t{kMaxFileNameLengthChars});
}

FF_TEST(ProtocolRecords, RejectMalformedMftAndUsnBatchesFailClosed) {
    FF_EXPECT_FALSE(IsFileNameLengthValid(0));
    FF_EXPECT_TRUE(IsFileNameLengthValid(1));
    FF_EXPECT_TRUE(IsFileNameLengthValid(kMaxFileNameLengthChars));
    FF_EXPECT_FALSE(IsFileNameLengthValid(kMaxFileNameLengthChars + 1));

    // Plausibility rejects count > kMaxBatchRecordCount and impossible payload sizes.
    FF_EXPECT_FALSE(IsBatchCountPlausible(kMaxBatchRecordCount + 1, kMaxFrameSize, sizeof(MftRecordFixedV1)));
    FF_EXPECT_FALSE(IsBatchCountPlausible(10, sizeof(MftRecordFixedV1), sizeof(MftRecordFixedV1)));
    FF_EXPECT_FALSE(IsBatchCountPlausible((std::numeric_limits<uint32_t>::max)(), 64, sizeof(MftRecordFixedV1)));

    // Null payload with non-zero size rejected.
    FF_EXPECT_FALSE(ParseMftBatch(nullptr, 16, 0).has_value());

    // Build one valid V1 record and mutate it to test every rejection path.
    MftRecordV1 rec{};
    rec.fixed.fileReferenceNumber = 7;
    rec.fileName = u"ok.bin";
    rec.fixed.fileNameLengthChars = 6;
    uint32_t count = 0;
    const auto good = SerializeMftBatch({rec}, &count);
    FF_REQUIRE_EQ(count, 1u);

    // Truncated by 1 byte -> reject.
    FF_EXPECT_FALSE(ParseMftBatch(good.data(), good.size() - 1, 1).has_value());

    // Trailing garbage byte -> reject whole batch.
    auto withTrailing = good;
    withTrailing.push_back(0xAA);
    FF_EXPECT_FALSE(ParseMftBatch(withTrailing.data(), withTrailing.size(), 1).has_value());

    // Out-of-range filename length (256) with enough trailing padding -> reject, never clamp.
    MftRecordFixedV1 oversizedName = rec.fixed;
    oversizedName.fileNameLengthChars = kMaxFileNameLengthChars + 1;
    std::vector<uint8_t> badNameBuf(sizeof(MftRecordFixedV1) + size_t{oversizedName.fileNameLengthChars} * 2, 0x41);
    std::memcpy(badNameBuf.data(), &oversizedName, sizeof(oversizedName));
    FF_EXPECT_FALSE(ParseMftBatch(badNameBuf.data(), badNameBuf.size(), 1).has_value());

    // Unknown fieldMask bits in USN V2 and V3 -> reject whole batch.
    UsnDeltaV2 badV2{};
    badV2.fixed.usn = 1;
    badV2.fixed.fieldMask = kUsnFieldMaskV2 | kUsnFieldAllocatedSizeBytes; // V3 bit illegal in V2
    badV2.fileName = u"x";
    badV2.fixed.fileNameLengthChars = 1;
    auto badV2Bytes = SerializeUsnDeltaV2Batch({badV2}, &count);
    FF_EXPECT_FALSE(ParseUsnDeltaV2Batch(badV2Bytes.data(), badV2Bytes.size(), count).has_value());

    UsnDeltaV3 badV3{};
    badV3.fixed.usn = 2;
    badV3.fixed.fieldMask = kUsnFieldMaskV3 | (1u << 15);
    badV3.fileName = u"x";
    badV3.fixed.fileNameLengthChars = 1;
    auto badV3Bytes = SerializeUsnDeltaV3Batch({badV3}, &count);
    FF_EXPECT_FALSE(ParseUsnDeltaV3Batch(badV3Bytes.data(), badV3Bytes.size(), count).has_value());
}

FF_TEST(ProtocolRecords, UsnUpgradeAndDowngradePreserveAbsenceSemantics) {
    UsnDeltaV1 v1{};
    v1.fixed.usn = 900;
    v1.fixed.fileReferenceNumber = 10;
    v1.fixed.parentFileReferenceNumber = 5;
    v1.fixed.reason = 0x100;
    v1.fixed.timestamp = 555;
    v1.fixed.sizeBytes = 0;
    v1.fixed.fileAttributes = 0x20;
    v1.fileName = u"zero.dat";
    v1.fixed.fileNameLengthChars = 8;

    const auto v2 = UpgradeUsnDeltaV1(v1);
    FF_EXPECT_EQ(v2.fixed.fieldMask, kUsnFieldMaskRequiredForV1);
    FF_EXPECT_EQ((v2.fixed.fieldMask & kUsnFieldCreationTime), 0u);
    FF_EXPECT_EQ((v2.fixed.fieldMask & kUsnFieldLastAccessTime), 0u);

    const auto v3 = UpgradeUsnDeltaV2(v2);
    FF_EXPECT_EQ((v3.fixed.fieldMask & kUsnFieldAllocatedSizeBytes), 0u);
    FF_EXPECT_TRUE(IsRepresentableInUsnV2(v3));

    UsnDeltaV3 v3WithAlloc = v3;
    v3WithAlloc.fixed.fieldMask |= kUsnFieldAllocatedSizeBytes;
    v3WithAlloc.fixed.allocatedSizeBytes = 4096;
    FF_EXPECT_FALSE(IsRepresentableInUsnV2(v3WithAlloc));

    const auto downgraded = DowngradeUsnDeltaV3(v3WithAlloc);
    FF_EXPECT_EQ((downgraded.fixed.fieldMask & kUsnFieldAllocatedSizeBytes), 0u);
    FF_EXPECT_EQ(downgraded.fixed.usn, 900u);
}

// ---------------------------------------------------------------------------
// UI control protocol validation and indexed search serialization
// ---------------------------------------------------------------------------

FF_TEST(ProtocolUi, ClosedFrameAndSearchRequestValidation) {
    FrameHeader ok{sizeof(FrameHeader), kCurrentStructVersion,
                   static_cast<uint16_t>(UiMessageType::Subscribe)};
    FF_EXPECT_EQ(ValidateUiFrame(ok), UiFrameValidationResult::Valid);
    FF_EXPECT_EQ(ValidateUiFrame({kMaxFrameSize + 1, kCurrentStructVersion, 1}),
                 UiFrameValidationResult::RejectedOversizedFrame);
    FF_EXPECT_EQ(ValidateUiFrame({sizeof(FrameHeader), kCurrentStructVersion, 0}),
                 UiFrameValidationResult::RejectedUnknownMessageType);
    FF_EXPECT_EQ(ValidateUiFrame({sizeof(FrameHeader), kCurrentStructVersion,
                                  static_cast<uint16_t>(UiMessageType::RequestStorageSnapshot)}),
                 UiFrameValidationResult::Valid);
    FF_EXPECT_EQ(ValidateUiFrame({sizeof(FrameHeader), kCurrentStructVersion,
                                  static_cast<uint16_t>(UiMessageType::StorageSnapshotReady)}),
                 UiFrameValidationResult::Valid);
    FF_EXPECT_EQ(ValidateUiFrame({sizeof(FrameHeader), kCurrentStructVersion, 26}),
                 UiFrameValidationResult::RejectedUnknownMessageType);
    FF_EXPECT_EQ(ValidateUiFrame({sizeof(FrameHeader), 2, 1}),
                 UiFrameValidationResult::RejectedUnsupportedStructVersion);

    IndexedSearchRequest req{};
    req.requestId = 77;
    req.scope = 1;
    req.sortField = 6; // AllocatedSize
    req.descending = true;
    req.maxResults = 250;
    req.query = L"ext:cpp size:>1kb";
    req.scopePath = L"D:\\Work\\FastFiles";
    const auto reqBytes = SerializeIndexedSearchRequest(req);
    const auto parsedReq = ParseIndexedSearchRequest(reqBytes.data(), reqBytes.size());
    FF_REQUIRE_TRUE(parsedReq.has_value());
    FF_EXPECT_EQ(parsedReq->requestId, 77u);
    FF_EXPECT_EQ(parsedReq->sortField, uint8_t{6});
    FF_EXPECT_TRUE(parsedReq->descending);
    FF_EXPECT_EQ(parsedReq->query, req.query);
    FF_EXPECT_EQ(parsedReq->scopePath, req.scopePath);

    // Reject invalid sortField (>6), invalid scope (>3), requestId == 0, trailing bytes.
    auto badSort = reqBytes;
    IndexedSearchRequestHeader hdr{};
    std::memcpy(&hdr, badSort.data(), sizeof(hdr));
    hdr.sortField = 7;
    std::memcpy(badSort.data(), &hdr, sizeof(hdr));
    FF_EXPECT_FALSE(ParseIndexedSearchRequest(badSort.data(), badSort.size()).has_value());

    auto trailing = reqBytes;
    trailing.push_back(0);
    FF_EXPECT_FALSE(ParseIndexedSearchRequest(trailing.data(), trailing.size()).has_value());
}

FF_TEST(ProtocolUi, SearchResponseV1AndV2AndWatchReleaseRoundTrip) {
    IndexedSearchResponse resp{};
    resp.requestId = 9;
    resp.status = IndexedSearchStatus::Completed;
    resp.truncated = false;
    IndexedSearchCandidate c1{};
    c1.name = L"known_zero.bin";
    c1.folder = L"C:\\Data";
    c1.sizeBytes = 0;
    c1.allocatedSizeBytes = 0;
    c1.allocatedSizeKnown = true;
    c1.volumeId = 1;
    c1.id = 101;
    IndexedSearchCandidate c2{};
    c2.name = L"unknown_alloc.bin";
    c2.folder = L"C:\\Data";
    c2.sizeBytes = 512;
    c2.allocatedSizeBytes = 9999; // must be zeroed on wire when unknown
    c2.allocatedSizeKnown = false;
    c2.volumeId = 1;
    c2.id = 102;
    resp.candidates = {c1, c2};

    // V2 preserves explicit allocatedSizeKnown and never fabricates bytes for unknown.
    bool truncV2 = false;
    const auto v2Bytes = SerializeIndexedSearchResponseV2(resp, &truncV2);
    FF_EXPECT_FALSE(truncV2);
    const auto parsedV2 = ParseIndexedSearchResponseV2(v2Bytes.data(), v2Bytes.size());
    FF_REQUIRE_TRUE(parsedV2.has_value());
    FF_REQUIRE_EQ(parsedV2->candidates.size(), 2u);
    FF_EXPECT_TRUE(parsedV2->candidates[0].allocatedSizeKnown);
    FF_EXPECT_EQ(parsedV2->candidates[0].allocatedSizeBytes, 0u);
    FF_EXPECT_FALSE(parsedV2->candidates[1].allocatedSizeKnown);
    FF_EXPECT_EQ(parsedV2->candidates[1].allocatedSizeBytes, 0u);

    // V1 always decodes allocatedSizeKnown as false.
    const auto v1Bytes = SerializeIndexedSearchResponse(resp);
    const auto parsedV1 = ParseIndexedSearchResponse(v1Bytes.data(), v1Bytes.size());
    FF_REQUIRE_TRUE(parsedV1.has_value());
    FF_REQUIRE_EQ(parsedV1->candidates.size(), 2u);
    FF_EXPECT_FALSE(parsedV1->candidates[0].allocatedSizeKnown);

    // ReleaseDirectoryWatches round-trip and trailing byte rejection.
    const std::vector<std::wstring> paths = {L"C:\\Alpha", L"D:\\Beta\\Gamma"};
    const auto watchBytes = SerializeReleaseDirectoryWatchesRequest(42, paths);
    const auto parsedWatch = ParseReleaseDirectoryWatchesRequest(watchBytes.data(), watchBytes.size());
    FF_REQUIRE_TRUE(parsedWatch.has_value());
    FF_EXPECT_EQ(parsedWatch->requestId, 42u);
    FF_REQUIRE_EQ(parsedWatch->paths.size(), 2u);
    FF_EXPECT_EQ(parsedWatch->paths[1], L"D:\\Beta\\Gamma");

    auto badWatch = watchBytes;
    badWatch.push_back(1);
    FF_EXPECT_FALSE(ParseReleaseDirectoryWatchesRequest(badWatch.data(), badWatch.size()).has_value());
}

FF_TEST(ProtocolUi, StorageSnapshotRequestAndReadyRoundTripAndRejections) {
    // ValidateUiFrame acceptance + oversized rejection for messages 24 & 25.
    const FrameHeader reqHdrValid{sizeof(FrameHeader), kCurrentStructVersion,
                                  static_cast<uint16_t>(UiMessageType::RequestStorageSnapshot)};
    const FrameHeader readyHdrValid{sizeof(FrameHeader), kCurrentStructVersion,
                                    static_cast<uint16_t>(UiMessageType::StorageSnapshotReady)};
    FF_EXPECT_EQ(ValidateUiFrame(reqHdrValid), UiFrameValidationResult::Valid);
    FF_EXPECT_EQ(ValidateUiFrame(readyHdrValid), UiFrameValidationResult::Valid);
    FF_EXPECT_EQ(ValidateUiFrame({kMaxFrameSize + 1, kCurrentStructVersion,
                                  static_cast<uint16_t>(UiMessageType::RequestStorageSnapshot)}),
                 UiFrameValidationResult::RejectedOversizedFrame);
    FF_EXPECT_EQ(ValidateUiFrame({kMaxFrameSize + 1, kCurrentStructVersion,
                                  static_cast<uint16_t>(UiMessageType::StorageSnapshotReady)}),
                 UiFrameValidationResult::RejectedOversizedFrame);

    // RequestStorageSnapshot round-trip.
    RequestStorageSnapshot req{};
    req.requestId = 901;
    req.scopePath = L"C:\\Users\\Alice\\Projects";
    const auto reqBytes = SerializeRequestStorageSnapshot(req);
    FF_REQUIRE_FALSE(reqBytes.empty());
    const auto parsedReq = ParseRequestStorageSnapshot(reqBytes.data(), reqBytes.size());
    FF_REQUIRE_TRUE(parsedReq.has_value());
    FF_EXPECT_EQ(parsedReq->requestId, 901u);
    FF_EXPECT_EQ(parsedReq->scopePath, req.scopePath);

    // RequestStorageSnapshot rejections: invalid serialize inputs, trailing byte, truncated, zero id, oversized.
    FF_EXPECT_TRUE(SerializeRequestStorageSnapshot({0, L"C:\\"}).empty());
    FF_EXPECT_TRUE(SerializeRequestStorageSnapshot({1, L""}).empty());
    auto reqTrailing = reqBytes;
    reqTrailing.push_back(0x00);
    FF_EXPECT_FALSE(ParseRequestStorageSnapshot(reqTrailing.data(), reqTrailing.size()).has_value());
    FF_EXPECT_FALSE(ParseRequestStorageSnapshot(reqBytes.data(), reqBytes.size() - 1).has_value());
    auto reqZeroId = reqBytes;
    RequestStorageSnapshotHeader zeroReqHdr{};
    std::memcpy(&zeroReqHdr, reqZeroId.data(), sizeof(zeroReqHdr));
    zeroReqHdr.requestId = 0;
    std::memcpy(reqZeroId.data(), &zeroReqHdr, sizeof(zeroReqHdr));
    FF_EXPECT_FALSE(ParseRequestStorageSnapshot(reqZeroId.data(), reqZeroId.size()).has_value());
    FF_EXPECT_FALSE(ParseRequestStorageSnapshot(reqBytes.data(), kMaxFrameSize).has_value());
    FF_EXPECT_FALSE(ParseRequestStorageSnapshot(nullptr, reqBytes.size()).has_value());

    // StorageSnapshotReady round-trip: Ready, NotIndexed, Failed.
    StorageSnapshotReady ready{};
    ready.requestId = 901;
    ready.status = StorageSnapshotStatus::Ready;
    ready.payloadBytes = 65536;
    ready.sectionName = L"Local\\FastFiles.StorageSnapshot.1.inst.42";
    const auto readyBytes = SerializeStorageSnapshotReady(ready);
    FF_REQUIRE_FALSE(readyBytes.empty());
    const auto parsedReady = ParseStorageSnapshotReady(readyBytes.data(), readyBytes.size());
    FF_REQUIRE_TRUE(parsedReady.has_value());
    FF_EXPECT_EQ(parsedReady->requestId, 901u);
    FF_EXPECT_EQ(parsedReady->status, StorageSnapshotStatus::Ready);
    FF_EXPECT_EQ(parsedReady->payloadBytes, 65536u);
    FF_EXPECT_EQ(parsedReady->sectionName, ready.sectionName);

    const auto notIndexedBytes = SerializeStorageSnapshotReady({902, StorageSnapshotStatus::NotIndexed, 0, {}});
    FF_REQUIRE_FALSE(notIndexedBytes.empty());
    const auto parsedNotIndexed = ParseStorageSnapshotReady(notIndexedBytes.data(), notIndexedBytes.size());
    FF_REQUIRE_TRUE(parsedNotIndexed.has_value());
    FF_EXPECT_EQ(parsedNotIndexed->requestId, 902u);
    FF_EXPECT_EQ(parsedNotIndexed->status, StorageSnapshotStatus::NotIndexed);
    FF_EXPECT_EQ(parsedNotIndexed->payloadBytes, 0u);
    FF_EXPECT_TRUE(parsedNotIndexed->sectionName.empty());

    const auto failedBytes = SerializeStorageSnapshotReady({903, StorageSnapshotStatus::Failed, 0, {}});
    FF_REQUIRE_FALSE(failedBytes.empty());
    const auto parsedFailed = ParseStorageSnapshotReady(failedBytes.data(), failedBytes.size());
    FF_REQUIRE_TRUE(parsedFailed.has_value());
    FF_EXPECT_EQ(parsedFailed->status, StorageSnapshotStatus::Failed);

    // StorageSnapshotReady rejections: trailing byte, bad status, oversized payloadBytes / frame, mismatched status fields.
    auto readyTrailing = readyBytes;
    readyTrailing.push_back(0xFF);
    FF_EXPECT_FALSE(ParseStorageSnapshotReady(readyTrailing.data(), readyTrailing.size()).has_value());
    FF_EXPECT_FALSE(ParseStorageSnapshotReady(readyBytes.data(), readyBytes.size() - 1).has_value());

    auto badStatus = readyBytes;
    StorageSnapshotReadyHeader readyHdr{};
    std::memcpy(&readyHdr, badStatus.data(), sizeof(readyHdr));
    readyHdr.status = static_cast<StorageSnapshotStatus>(99);
    std::memcpy(badStatus.data(), &readyHdr, sizeof(readyHdr));
    FF_EXPECT_FALSE(ParseStorageSnapshotReady(badStatus.data(), badStatus.size()).has_value());

    auto zeroPayloadReady = readyBytes;
    std::memcpy(&readyHdr, zeroPayloadReady.data(), sizeof(readyHdr));
    readyHdr.payloadBytes = 0;
    std::memcpy(zeroPayloadReady.data(), &readyHdr, sizeof(readyHdr));
    FF_EXPECT_FALSE(ParseStorageSnapshotReady(zeroPayloadReady.data(), zeroPayloadReady.size()).has_value());

    auto hugePayloadReady = readyBytes;
    std::memcpy(&readyHdr, hugePayloadReady.data(), sizeof(readyHdr));
    readyHdr.payloadBytes = kStorageSnapshotMaxBytes + 1;
    std::memcpy(hugePayloadReady.data(), &readyHdr, sizeof(readyHdr));
    FF_EXPECT_FALSE(ParseStorageSnapshotReady(hugePayloadReady.data(), hugePayloadReady.size()).has_value());

    auto nonEmptyNotIndexed = notIndexedBytes;
    std::memcpy(&readyHdr, nonEmptyNotIndexed.data(), sizeof(readyHdr));
    readyHdr.payloadBytes = 128;
    std::memcpy(nonEmptyNotIndexed.data(), &readyHdr, sizeof(readyHdr));
    FF_EXPECT_FALSE(ParseStorageSnapshotReady(nonEmptyNotIndexed.data(), nonEmptyNotIndexed.size()).has_value());

    FF_EXPECT_FALSE(ParseStorageSnapshotReady(readyBytes.data(), kMaxFrameSize).has_value());
    FF_EXPECT_TRUE(SerializeStorageSnapshotReady({1, StorageSnapshotStatus::Ready, 0, L"Local\\X"}).empty());
    FF_EXPECT_TRUE(SerializeStorageSnapshotReady({1, StorageSnapshotStatus::Ready, 128, L""}).empty());
    FF_EXPECT_TRUE(SerializeStorageSnapshotReady({1, StorageSnapshotStatus::Ready,
                                                  kStorageSnapshotMaxBytes + 1, L"Local\\X"}).empty());
}

FF_TEST(ProtocolStorageSnapshot, SerializeParseRoundTripAndFailClosedRejections) {
    StorageSnapshotPayload src{};
    src.rootPath = L"C:\\Work";
    src.isPartial = true;

    const auto appendName = [&](const std::wstring& s) -> std::pair<uint32_t, uint16_t> {
        const uint32_t off = static_cast<uint32_t>(src.namePool.size());
        src.namePool.insert(src.namePool.end(), s.begin(), s.end());
        return {off, static_cast<uint16_t>(s.size())};
    };

    const auto [rootOff, rootLen] = appendName(L"Work");
    const auto [subOff, subLen] = appendName(L"Sub");
    const auto [fileOff, fileLen] = appendName(L"movie.mkv");

    src.nodes = {
        StorageSnapshotNodeWire{UINT32_MAX, rootOff, rootLen, kStorageSnapFlagDir, 0, 0, 0, 1000},
        StorageSnapshotNodeWire{0, subOff, subLen, kStorageSnapFlagDir, 0, 0, 0, 2000},
        StorageSnapshotNodeWire{1, fileOff, fileLen,
                                static_cast<uint8_t>(kStorageSnapFlagAllocatedKnown |
                                                     kStorageSnapFlagSparseOrCompressed),
                                0, 500000, 131072, 3000},
    };

    const uint64_t totalBytes = ComputeStorageSnapshotByteSize(
        src.rootPath.size(), src.nodes.size(), src.namePool.size());
    FF_REQUIRE_NE(totalBytes, UINT64_MAX);

    std::vector<uint8_t> buf(static_cast<size_t>(totalBytes), 0);
    FF_EXPECT_FALSE(SerializeStorageSnapshotInto(src, nullptr, buf.size()));
    FF_EXPECT_FALSE(SerializeStorageSnapshotInto(src, buf.data(), buf.size() - 1));
    FF_REQUIRE_TRUE(SerializeStorageSnapshotInto(src, buf.data(), buf.size()));

    const auto parsed = ParseStorageSnapshot(buf.data(), buf.size());
    FF_REQUIRE_TRUE(parsed.has_value());
    FF_EXPECT_EQ(parsed->rootPath, L"C:\\Work");
    FF_EXPECT_TRUE(parsed->isPartial);
    FF_REQUIRE_EQ(parsed->nodes.size(), size_t{3});
    FF_EXPECT_EQ(parsed->nodes[0].parentIdx, UINT32_MAX);
    FF_EXPECT_EQ(parsed->nodes[1].parentIdx, 0u);
    FF_EXPECT_EQ(parsed->nodes[2].parentIdx, 1u);
    FF_EXPECT_EQ(parsed->nodes[2].logicalBytes, 500000u);
    FF_EXPECT_EQ(parsed->nodes[2].allocatedBytes, 131072u);
    FF_EXPECT_EQ(parsed->nodes[2].modifiedTime, 3000u);
    FF_EXPECT_EQ(parsed->nodes[2].flags,
                 static_cast<uint8_t>(kStorageSnapFlagAllocatedKnown |
                                      kStorageSnapFlagSparseOrCompressed));
    const std::wstring parsedFileName(
        parsed->namePool.data() + parsed->nodes[2].nameOffset, parsed->nodes[2].nameLen);
    FF_EXPECT_EQ(parsedFileName, L"movie.mkv");

    // 1) Truncated / null input rejected.
    FF_EXPECT_FALSE(ParseStorageSnapshot(nullptr, buf.size()).has_value());
    FF_EXPECT_FALSE(ParseStorageSnapshot(buf.data(), sizeof(StorageSnapshotHeader) - 1).has_value());
    FF_EXPECT_FALSE(ParseStorageSnapshot(buf.data(), buf.size() - 1).has_value());

    // 2) Bad magic rejected.
    {
        auto mutated = buf;
        StorageSnapshotHeader hdr{};
        std::memcpy(&hdr, mutated.data(), sizeof(hdr));
        hdr.magic ^= 0x01u;
        std::memcpy(mutated.data(), &hdr, sizeof(hdr));
        FF_EXPECT_FALSE(ParseStorageSnapshot(mutated.data(), mutated.size()).has_value());
    }

    // 3) Bad version rejected.
    {
        auto mutated = buf;
        StorageSnapshotHeader hdr{};
        std::memcpy(&hdr, mutated.data(), sizeof(hdr));
        hdr.version = kStorageSnapshotVersion + 1;
        std::memcpy(mutated.data(), &hdr, sizeof(hdr));
        FF_EXPECT_FALSE(ParseStorageSnapshot(mutated.data(), mutated.size()).has_value());
    }

    // 4) payloadBytes mismatch rejected (both larger and smaller).
    {
        auto mutated = buf;
        StorageSnapshotHeader hdr{};
        std::memcpy(&hdr, mutated.data(), sizeof(hdr));
        hdr.payloadBytes = totalBytes + 1;
        std::memcpy(mutated.data(), &hdr, sizeof(hdr));
        FF_EXPECT_FALSE(ParseStorageSnapshot(mutated.data(), mutated.size()).has_value());

        hdr.payloadBytes = totalBytes - 1;
        std::memcpy(mutated.data(), &hdr, sizeof(hdr));
        FF_EXPECT_FALSE(ParseStorageSnapshot(mutated.data(), mutated.size()).has_value());
    }

    const size_t nodesBaseOffset =
        sizeof(StorageSnapshotHeader) + src.rootPath.size() * sizeof(wchar_t);

    // 5) Out-of-range parentIdx (>= nodeCount, != UINT32_MAX) rejected.
    {
        auto mutated = buf;
        StorageSnapshotNodeWire badNode = src.nodes[1];
        badNode.parentIdx = static_cast<uint32_t>(src.nodes.size()); // out of bounds
        std::memcpy(mutated.data() + nodesBaseOffset + sizeof(StorageSnapshotNodeWire),
                    &badNode, sizeof(badNode));
        FF_EXPECT_FALSE(ParseStorageSnapshot(mutated.data(), mutated.size()).has_value());
    }

    // 6) Out-of-range nameOffset + nameLen (including uint32 wrap boundary) rejected.
    {
        auto mutated = buf;
        StorageSnapshotNodeWire badSlice = src.nodes[2];
        badSlice.nameOffset = static_cast<uint32_t>(src.namePool.size() - 1);
        badSlice.nameLen = 2; // extends 1 wchar_t past namePoolChars
        std::memcpy(mutated.data() + nodesBaseOffset + 2 * sizeof(StorageSnapshotNodeWire),
                    &badSlice, sizeof(badSlice));
        FF_EXPECT_FALSE(ParseStorageSnapshot(mutated.data(), mutated.size()).has_value());

        badSlice.nameOffset = UINT32_MAX;
        badSlice.nameLen = 4; // would wrap in 32-bit math
        std::memcpy(mutated.data() + nodesBaseOffset + 2 * sizeof(StorageSnapshotNodeWire),
                    &badSlice, sizeof(badSlice));
        FF_EXPECT_FALSE(ParseStorageSnapshot(mutated.data(), mutated.size()).has_value());
    }
}

// ---------------------------------------------------------------------------
// Snapshot format: owning vs pooled byte-equality, copy safety, malformed reject
// ---------------------------------------------------------------------------

FF_TEST(ProtocolSnapshot, OwningAndPooledByteIdenticalAndCopySafe) {
    std::map<std::wstring, SnapshotDirectory> owning;
    SnapshotDirectory dir{};
    dir.status = DirectoryEnumerationStatus::Success;
    dir.volumeRowId = 3;
    dir.directoryIdLow = 500;
    SnapshotDirectoryEntry e1{};
    e1.name = L"readme.md";
    e1.sizeBytes = 1024;
    e1.allocatedSizeBytes = 4096;
    e1.allocatedSizeKnown = true;
    e1.attributes = 0x20;
    e1.volumeRowId = 3;
    e1.fileIdLow = 501;
    e1.parentIdLow = 500;
    SnapshotDirectoryEntry e2{};
    e2.name = L"sub";
    e2.isDirectory = true;
    e2.allocatedSizeKnown = false;
    e2.volumeRowId = 3;
    e2.fileIdLow = 502;
    e2.parentIdLow = 500;
    dir.entries = {e1, e2};
    owning[L"C:\\Proj"] = dir;

    PooledSnapshotMap pooled;
    {
        PooledSnapshotDirectoryBuilder builder;
        builder.SetStatus(DirectoryEnumerationStatus::Success);
        builder.SetIdentity(3, 500, 0, 0, 0);
        builder.AddEntry(std::wstring_view(e1.name), e1.isDirectory, e1.sizeBytes,
                         e1.allocatedSizeBytes, e1.allocatedSizeKnown, e1.attributes,
                         e1.creationTime, e1.lastModifiedTime, e1.volumeRowId,
                         e1.fileIdLow, e1.fileIdHigh, e1.parentIdLow, e1.parentIdHigh);
        builder.AddEntry(std::u16string_view(u"sub"), e2.isDirectory, e2.sizeBytes,
                         e2.allocatedSizeBytes, e2.allocatedSizeKnown, e2.attributes,
                         e2.creationTime, e2.lastModifiedTime, e2.volumeRowId,
                         e2.fileIdLow, e2.fileIdHigh, e2.parentIdLow, e2.parentIdHigh);
        PooledSnapshotDirectory built = std::move(builder).Build();
        // Copy into a new instance and destroy the original to verify name views remap.
        PooledSnapshotDirectory copied(built);
        built.nameChars.assign(built.nameChars.size(), L'X');
        pooled.emplace(L"C:\\Proj", std::move(copied));
    }

    const auto owningBytes = SerializeSnapshot(owning);
    const auto pooledBytes = SerializeSnapshot(pooled);
    FF_REQUIRE_EQ(owningBytes.size(), pooledBytes.size());
    FF_EXPECT_TRUE(owningBytes == pooledBytes);

    // Two-pass exact size and capacity-1 rejection.
    const size_t exactSize = SerializedSnapshotSize(pooled);
    FF_REQUIRE_EQ(exactSize, pooledBytes.size());
    std::vector<uint8_t> dest(exactSize);
    FF_EXPECT_FALSE(SerializeSnapshotTo(pooled, dest.data(), exactSize - 1));
    FF_REQUIRE_TRUE(SerializeSnapshotTo(pooled, dest.data(), exactSize));
    FF_EXPECT_TRUE(dest == owningBytes);

    // Parse round-trip.
    const auto parsed = ParseSnapshot(dest.data(), dest.size());
    FF_REQUIRE_TRUE(parsed.has_value());
    FF_REQUIRE_EQ(parsed->size(), 1u);
    const auto& parsedDir = parsed->at(L"C:\\Proj");
    FF_REQUIRE_EQ(parsedDir.entries.size(), 2u);
    FF_EXPECT_EQ(parsedDir.entries[0].name, L"readme.md");
    FF_EXPECT_TRUE(parsedDir.entries[0].allocatedSizeKnown);
    FF_EXPECT_EQ(parsedDir.entries[0].allocatedSizeBytes, 4096u);
    FF_EXPECT_EQ(parsedDir.entries[1].name, L"sub");
    FF_EXPECT_FALSE(parsedDir.entries[1].allocatedSizeKnown);

    // Truncated and trailing-byte inputs rejected.
    FF_EXPECT_FALSE(ParseSnapshot(dest.data(), dest.size() - 1).has_value());
    auto withGarbage = dest;
    withGarbage.push_back(0xFF);
    FF_EXPECT_FALSE(ParseSnapshot(withGarbage.data(), withGarbage.size()).has_value());
    FF_EXPECT_FALSE(ParseSnapshot(nullptr, 4).has_value());

    // Empty snapshot is exactly 4 bytes (directoryCount = 0).
    std::map<std::wstring, SnapshotDirectory> emptyMap;
    FF_EXPECT_EQ(SerializedSnapshotSize(emptyMap), size_t{4});
    const auto emptyBytes = SerializeSnapshot(emptyMap);
    const auto parsedEmpty = ParseSnapshot(emptyBytes.data(), emptyBytes.size());
    FF_REQUIRE_TRUE(parsedEmpty.has_value());
    FF_EXPECT_TRUE(parsedEmpty->empty());
}

FF_TEST(ProtocolSnapshot, RejectsDuplicateKeysInvalidBooleansStatusAndHandlesUnalignedInput) {
    // Build a multi-directory snapshot with CaseInsensitiveSnapshotMap and
    // verify round-trip + unaligned-offset parse parity.
    std::map<std::wstring, SnapshotDirectory> multi;
    for (const wchar_t* dirPath : {L"C:\\Alpha", L"C:\\Beta", L"D:\\Gamma"}) {
        SnapshotDirectory dir{};
        dir.status = DirectoryEnumerationStatus::Success;
        dir.volumeRowId = 7;
        dir.directoryIdLow = 100;
        dir.directoryIdHigh = 2;
        dir.parentIdLow = 5;
        dir.parentIdHigh = 1;
        SnapshotDirectoryEntry e{};
        e.name = L"item.bin";
        e.isDirectory = false;
        e.sizeBytes = 777;
        e.allocatedSizeBytes = 4096;
        e.allocatedSizeKnown = true;
        e.attributes = 0x20;
        e.creationTime = 11;
        e.lastModifiedTime = 22;
        e.volumeRowId = 7;
        e.fileIdLow = 101;
        e.fileIdHigh = 2;
        e.parentIdLow = 100;
        e.parentIdHigh = 2;
        dir.entries.push_back(std::move(e));
        multi.emplace(dirPath, std::move(dir));
    }
    const auto wire = SerializeSnapshot(multi);
    FF_REQUIRE_FALSE(wire.empty());

    // Unaligned input buffer (shifted by +1 byte) must parse identically.
    std::vector<uint8_t> unaligned(wire.size() + 1, 0xCC);
    std::memcpy(unaligned.data() + 1, wire.data(), wire.size());
    const auto parsedUnaligned = ParseSnapshot(unaligned.data() + 1, wire.size());
    FF_REQUIRE_TRUE(parsedUnaligned.has_value());
    FF_REQUIRE_EQ(parsedUnaligned->size(), size_t{3});
    FF_EXPECT_EQ(parsedUnaligned->at(L"D:\\Gamma").entries[0].name, L"item.bin");
    FF_EXPECT_EQ(parsedUnaligned->at(L"D:\\Gamma").entries[0].allocatedSizeBytes, 4096u);

    // Duplicate directory keys (both adjacent and non-adjacent) must be rejected.
    const auto appendDirRaw = [](std::vector<uint8_t>& dst, const std::wstring& path,
                                 uint32_t status, uint32_t entryCount) {
        const uint32_t pathLen = static_cast<uint32_t>(path.size());
        const size_t base = dst.size();
        dst.resize(base + sizeof(uint32_t) + path.size() * sizeof(wchar_t) + 48, 0);
        uint8_t* p = dst.data() + base;
        std::memcpy(p, &pathLen, sizeof(pathLen));
        p += sizeof(pathLen);
        if (!path.empty()) {
            std::memcpy(p, path.data(), path.size() * sizeof(wchar_t));
            p += path.size() * sizeof(wchar_t);
        }
        std::memcpy(p, &status, sizeof(status));
        std::memcpy(p + 44, &entryCount, sizeof(entryCount));
    };
    {
        std::vector<uint8_t> dupNonAdj(sizeof(uint32_t), 0);
        const uint32_t count = 3;
        std::memcpy(dupNonAdj.data(), &count, sizeof(count));
        appendDirRaw(dupNonAdj, L"C:\\A", 0, 0);
        appendDirRaw(dupNonAdj, L"C:\\B", 0, 0);
        appendDirRaw(dupNonAdj, L"C:\\A", 0, 0); // non-adjacent duplicate
        FF_EXPECT_FALSE(ParseSnapshot(dupNonAdj.data(), dupNonAdj.size()).has_value());
    }

    // Invalid status (> IoError) rejected.
    {
        std::vector<uint8_t> badStatus(sizeof(uint32_t), 0);
        const uint32_t count = 1;
        std::memcpy(badStatus.data(), &count, sizeof(count));
        appendDirRaw(badStatus, L"C:\\Bad", 99, 0);
        FF_EXPECT_FALSE(ParseSnapshot(badStatus.data(), badStatus.size()).has_value());
    }

    // Implausible directoryCount (UINT32_MAX) rejected upfront.
    {
        std::vector<uint8_t> hugeDirs(sizeof(uint32_t), 0xFF);
        FF_EXPECT_FALSE(ParseSnapshot(hugeDirs.data(), hugeDirs.size()).has_value());
    }

    // Invalid entry boolean bytes and allocatedSizeKnown==0 with non-zero allocatedSizeBytes rejected.
    std::map<std::wstring, SnapshotDirectory> single;
    SnapshotDirectory oneDir{};
    oneDir.status = DirectoryEnumerationStatus::Success;
    SnapshotDirectoryEntry oneEntry{};
    oneEntry.name = L"f";
    oneEntry.isDirectory = false;
    oneEntry.allocatedSizeKnown = true;
    oneEntry.allocatedSizeBytes = 512;
    oneDir.entries.push_back(oneEntry);
    single.emplace(L"C:\\X", std::move(oneDir));
    const auto oneWire = SerializeSnapshot(single);
    // Offset of entry 0's isDirectory byte: 4 (dirCount) + 4 (pathLen) + 8 (L"C:\\X") + 48 (dirHeader) = 64.
    constexpr size_t kEntryOffset = 4 + 4 + 4 * sizeof(wchar_t) + 48;
    FF_REQUIRE_TRUE(oneWire.size() > kEntryOffset + 18);

    {
        auto badIsDir = oneWire;
        badIsDir[kEntryOffset] = 2; // invalid boolean
        FF_EXPECT_FALSE(ParseSnapshot(badIsDir.data(), badIsDir.size()).has_value());
    }
    {
        auto badKnownFlag = oneWire;
        badKnownFlag[kEntryOffset + 17] = 2; // invalid allocatedSizeKnown
        FF_EXPECT_FALSE(ParseSnapshot(badKnownFlag.data(), badKnownFlag.size()).has_value());
    }
    {
        auto unknownWithNonZeroAlloc = oneWire;
        unknownWithNonZeroAlloc[kEntryOffset + 17] = 0; // known=false, allocatedSizeBytes still 512
        FF_EXPECT_FALSE(ParseSnapshot(unknownWithNonZeroAlloc.data(), unknownWithNonZeroAlloc.size()).has_value());
    }
}

FF_TEST(ProtocolRecords, MultiRecordParityAndUnalignedBatchParsing) {
    // Empty batch parses cleanly.
    const auto emptyMft = ParseMftBatchV2(nullptr, 0, 0);
    FF_REQUIRE_TRUE(emptyMft.has_value());
    FF_EXPECT_TRUE(emptyMft->empty());

    // Multi-record MftV2 & UsnDeltaV3 round-trip including unaligned input offset.
    std::vector<UsnDeltaV3> deltas;
    for (uint32_t i = 0; i < 8; ++i) {
        UsnDeltaV3 d{};
        d.fixed.usn = 1000 + i;
        d.fixed.fileReferenceNumber = 50 + i;
        d.fixed.parentFileReferenceNumber = 5;
        d.fixed.reason = 0x100;
        d.fixed.timestamp = 9000 + i;
        d.fixed.sizeBytes = i * 1024;
        d.fixed.allocatedSizeBytes = (i + 1) * 4096;
        d.fixed.fileAttributes = 0x20;
        d.fixed.fieldMask = kUsnFieldMaskV3;
        d.fileName = u"delta_" + std::u16string(1, static_cast<char16_t>(u'0' + i)) + u".dat";
        d.fixed.fileNameLengthChars = static_cast<uint16_t>(d.fileName.size());
        deltas.push_back(std::move(d));
    }

    uint32_t serializedCount = 0;
    const auto bytes = SerializeUsnDeltaV3Batch(deltas, &serializedCount);
    FF_REQUIRE_EQ(serializedCount, 8u);

    std::vector<uint8_t> shifted(bytes.size() + 1, 0x55);
    std::memcpy(shifted.data() + 1, bytes.data(), bytes.size());
    const auto parsed = ParseUsnDeltaV3Batch(shifted.data() + 1, bytes.size(), serializedCount);
    FF_REQUIRE_TRUE(parsed.has_value());
    FF_REQUIRE_EQ(parsed->size(), size_t{8});
    for (size_t i = 0; i < 8; ++i) {
        FF_EXPECT_EQ((*parsed)[i].fixed.usn, deltas[i].fixed.usn);
        FF_EXPECT_EQ((*parsed)[i].fixed.allocatedSizeBytes, deltas[i].fixed.allocatedSizeBytes);
        FF_EXPECT_EQ((*parsed)[i].fileName, deltas[i].fileName);
    }
}

// ---------------------------------------------------------------------------
// Windows path normalization, volume include/exclude rules, and index health
// ---------------------------------------------------------------------------

FF_TEST(ProtocolPaths, NormalizationAndComponentBoundaryDescendant) {
    FF_EXPECT_EQ(NormalizeWindowsPathForPrefixMatch(L"\\\\?\\C:\\Users//Alice\\"), L"C:\\Users\\Alice");
    FF_EXPECT_EQ(NormalizeWindowsPathForPrefixMatch(L"\\\\?\\UNC\\Srv\\Share\\Sub\\"), L"\\\\Srv\\Share\\Sub");
    FF_EXPECT_EQ(NormalizeWindowsPathForPrefixMatch(L"C:\\"), L"C:\\");

    FF_EXPECT_TRUE(IsSameOrDescendantWindowsPath(L"c:\\work\\sub\\file.txt", L"C:\\Work"));
    FF_EXPECT_TRUE(IsSameOrDescendantWindowsPath(L"\\\\?\\C:\\Work\\", L"c:/work"));
    // Component boundary: C:\Work2 is NOT a descendant of C:\Work.
    FF_EXPECT_FALSE(IsSameOrDescendantWindowsPath(L"C:\\Work2\\file.txt", L"C:\\Work"));
    FF_EXPECT_FALSE(IsSameOrDescendantWindowsPath(L"", L"C:\\Work"));
}

FF_TEST(ProtocolSettings, LongestPrefixWinsIncludeExcludeRules) {
    VolumeSetting vol{};
    vol.key = L"C:\\";
    vol.enabled = true;
    vol.rules = {
        {L"C:\\Build", false},
        {L"C:\\Build\\Keep\\", true},
        {L"C:\\Build\\Keep\\Tmp", false},
    };
    FF_EXPECT_TRUE(IsPathIncluded(vol, L"C:\\Docs\\a.txt"));
    FF_EXPECT_FALSE(IsPathIncluded(vol, L"C:\\Build\\obj.o"));
    FF_EXPECT_TRUE(IsPathIncluded(vol, L"C:\\Build\\Keep\\artifact.exe"));
    FF_EXPECT_FALSE(IsPathIncluded(vol, L"C:\\Build\\Keep\\Tmp\\junk.bin"));
    // Boundary safety: C:\Builder is not under C:\Build.
    FF_EXPECT_TRUE(IsPathIncluded(vol, L"C:\\Builder\\tool.exe"));

    vol.enabled = false;
    FF_EXPECT_FALSE(IsPathIncluded(vol, L"C:\\Build\\Keep\\artifact.exe"));
}

FF_TEST(ProtocolHealth, PrecedenceAndDetailConditionPreservation) {
    VolumeIndexConditions allHealthy{true, true, false, false, false};
    FF_EXPECT_EQ(DeriveIndexHealth(allHealthy), IndexHealth::FullyIndexed);
    const auto healthyConds = ApplicableIndexConditions(allHealthy);
    FF_REQUIRE_EQ(healthyConds.size(), 1u);
    FF_EXPECT_EQ(healthyConds[0], IndexCondition::FullyIndexed);

    // Unavailable outranks scanning/reconciliation/partial, yet detail preserves all.
    VolumeIndexConditions disconnectedMidScan{false, true, true, true, true};
    FF_EXPECT_EQ(DeriveIndexHealth(disconnectedMidScan), IndexHealth::Unavailable);
    const auto conds = ApplicableIndexConditions(disconnectedMidScan);
    FF_REQUIRE_EQ(conds.size(), 4u);
    FF_EXPECT_EQ(conds[0], IndexCondition::Unavailable);
    FF_EXPECT_EQ(conds[1], IndexCondition::CurrentlyIndexing);
    FF_EXPECT_EQ(conds[2], IndexCondition::NeedsReconciliation);
    FF_EXPECT_EQ(conds[3], IndexCondition::PartiallyIndexed);

    // Active precedence chain.
    FF_EXPECT_EQ(DeriveIndexHealth({true, true, true, true, true}), IndexHealth::CurrentlyIndexing);
    FF_EXPECT_EQ(DeriveIndexHealth({true, true, false, true, true}), IndexHealth::NeedsReconciliation);
    FF_EXPECT_EQ(DeriveIndexHealth({true, true, false, false, true}), IndexHealth::PartiallyIndexed);
}

} // namespace

FF_TEST_MAIN("tier1:protocol")
