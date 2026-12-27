#include "ffprotocol/UiProtocol.h"

#include <algorithm>
#include <cstring>
#include <limits>

#include "ffprotocol/Dispatch.h"
#include "ffprotocol/StorageSnapshotFormat.h"

namespace ffprotocol {

std::optional<UiMessageType> ToUiMessageType(uint16_t raw) noexcept {
    switch (static_cast<UiMessageType>(raw)) {
        case UiMessageType::Subscribe:
        case UiMessageType::SubscribeAck:
        case UiMessageType::RequestDirectory:
        case UiMessageType::DirectoryError:
        case UiMessageType::NewGeneration:
        case UiMessageType::EngineStatus:
        case UiMessageType::ReloadIndexingConfig:
        case UiMessageType::RequestUnavailableVolumes:
        case UiMessageType::UnavailableVolumes:
        case UiMessageType::ForgetUnavailableVolume:
        case UiMessageType::ForgetUnavailableVolumeResult:
        case UiMessageType::RequestFolderAggregate:
        case UiMessageType::FolderAggregateResult:
        case UiMessageType::RequestVolumeStatus:
        case UiMessageType::VolumeStatus:
        case UiMessageType::SetIndexingPaused:
        case UiMessageType::RequestIndexedSearch:
        case UiMessageType::IndexedSearchResult:
        case UiMessageType::CancelIndexedSearch:
        case UiMessageType::FolderAggregateResultV2:
        case UiMessageType::IndexedSearchResultV2:
        case UiMessageType::ReleaseDirectoryWatches:
        case UiMessageType::ReleaseDirectoryWatchesAck:
        case UiMessageType::RequestStorageSnapshot:
        case UiMessageType::StorageSnapshotReady:
            return static_cast<UiMessageType>(raw);
        default:
            return std::nullopt;
    }
}

bool IsUiPathLengthValid(uint16_t lengthChars) noexcept {
    return lengthChars > 0 && lengthChars <= kMaxPathLengthChars;
}

bool IsForgetUnavailableVolumeStatusValid(ForgetUnavailableVolumeStatus status) noexcept {
    switch (status) {
        case ForgetUnavailableVolumeStatus::Removed:
        case ForgetUnavailableVolumeStatus::NotFound:
        case ForgetUnavailableVolumeStatus::VolumeAvailable:
        case ForgetUnavailableVolumeStatus::Failed:
            return true;
        default:
            return false;
    }
}

bool IsFolderAggregateStatusValid(FolderAggregateStatus status) noexcept {
    switch (status) {
        case FolderAggregateStatus::Resolved:
        case FolderAggregateStatus::Pending:
        case FolderAggregateStatus::NotFound:
        case FolderAggregateStatus::Incomplete:
            return true;
        default:
            return false;
    }
}

bool IsIndexedSearchStatusValid(IndexedSearchStatus status) noexcept {
    switch (status) {
        case IndexedSearchStatus::Completed:
        case IndexedSearchStatus::Unavailable:
        case IndexedSearchStatus::InvalidRequest:
        case IndexedSearchStatus::Cancelled:
            return true;
        default:
            return false;
    }
}

bool IsIndexedSearchScopeValid(uint8_t scope) noexcept {
    return scope <= 3;
}

bool IsIndexedSearchSortValid(uint8_t sortField) noexcept {
    // indexed-search-allocated-size D6: every pre-existing sort value (0..5,
    // Relevance..Created) keeps its exact numeric meaning, and the new
    // Size-on-Disk value (6) is validated explicitly rather than interpreted as
    // a continuation of the old range. A switch over the closed set keeps the
    // contract fail-closed: any value outside 0..6 is rejected.
    switch (sortField) {
        case 0: case 1: case 2: case 3: case 4: case 5: case 6: return true;
        default: return false;
    }
}

bool IsStorageSnapshotStatusValid(StorageSnapshotStatus status) noexcept {
    switch (status) {
        case StorageSnapshotStatus::Ready:
        case StorageSnapshotStatus::NotIndexed:
        case StorageSnapshotStatus::Failed:
            return true;
        default:
            return false;
    }
}

namespace {

bool AddBytes(size_t left, size_t right, size_t* result) noexcept {
    if (right > (std::numeric_limits<size_t>::max)() - left) {
        return false;
    }
    *result = left + right;
    return true;
}

bool LengthBytes(uint16_t chars, size_t* result) noexcept {
    if (static_cast<size_t>(chars) > (std::numeric_limits<size_t>::max)() / sizeof(wchar_t)) {
        return false;
    }
    *result = static_cast<size_t>(chars) * sizeof(wchar_t);
    return true;
}

bool AppendBytes(std::vector<uint8_t>& destination, const void* data, size_t size,
                 size_t maximum) {
    size_t nextSize = 0;
    if (!AddBytes(destination.size(), size, &nextSize) || nextSize > maximum) {
        return false;
    }
    const auto* bytes = static_cast<const uint8_t*>(data);
    destination.insert(destination.end(), bytes, bytes + size);
    return true;
}

bool IsCandidateLengthValid(uint16_t lengthChars, bool allowEmpty) noexcept {
    return (allowEmpty || lengthChars > 0) && lengthChars <= kMaxPathLengthChars;
}

} // namespace

std::optional<IndexedSearchRequest> ParseIndexedSearchRequest(const uint8_t* payload,
                                                              size_t payloadSize) {
    if (payload == nullptr || payloadSize < sizeof(IndexedSearchRequestHeader) ||
        payloadSize > kMaxFrameSize - sizeof(FrameHeader)) {
        return std::nullopt;
    }

    IndexedSearchRequestHeader header{};
    std::memcpy(&header, payload, sizeof(header));
    if (header.requestId == 0 || header.reserved != 0 || header.descending > 1 ||
        !IsIndexedSearchScopeValid(header.scope) || !IsIndexedSearchSortValid(header.sortField) ||
        !IsUiPathLengthValid(header.queryLengthChars) ||
        header.queryLengthChars > kMaxIndexedSearchQueryLengthChars ||
        header.scopePathLengthChars > kMaxPathLengthChars || header.maxResults == 0 ||
        header.maxResults > kMaxIndexedSearchRequestResults) {
        return std::nullopt;
    }

    size_t queryBytes = 0;
    size_t pathBytes = 0;
    if (!LengthBytes(header.queryLengthChars, &queryBytes) ||
        !LengthBytes(header.scopePathLengthChars, &pathBytes)) {
        return std::nullopt;
    }
    size_t expectedSize = sizeof(header);
    if (!AddBytes(expectedSize, queryBytes, &expectedSize) ||
        !AddBytes(expectedSize, pathBytes, &expectedSize) || expectedSize != payloadSize) {
        return std::nullopt;
    }

    IndexedSearchRequest result;
    result.requestId = header.requestId;
    result.scope = header.scope;
    result.sortField = header.sortField;
    result.descending = header.descending != 0;
    result.maxResults = header.maxResults;
    result.query.resize(header.queryLengthChars);
    if (queryBytes > 0) {
        std::memcpy(result.query.data(), payload + sizeof(header), queryBytes);
    }
    result.scopePath.resize(header.scopePathLengthChars);
    if (pathBytes > 0) {
        std::memcpy(result.scopePath.data(), payload + sizeof(header) + queryBytes, pathBytes);
    }
    return result;
}

std::optional<IndexedSearchResponse> ParseIndexedSearchResponse(const uint8_t* payload,
                                                                size_t payloadSize) {
    if (payload == nullptr || payloadSize < sizeof(IndexedSearchResultHeader) ||
        payloadSize > kMaxFrameSize - sizeof(FrameHeader)) {
        return std::nullopt;
    }

    IndexedSearchResultHeader header{};
    std::memcpy(&header, payload, sizeof(header));
    if (header.requestId == 0 || !IsIndexedSearchStatusValid(header.status) ||
        header.truncated > 1 || header.reserved != 0 ||
        header.count > kMaxIndexedSearchResultCount) {
        return std::nullopt;
    }
    if (header.status != IndexedSearchStatus::Completed && header.count > 0) {
        return std::nullopt;
    }
    const size_t bodyBytes = payloadSize - sizeof(header);
    const size_t minCandidateBytes = sizeof(IndexedSearchCandidateHeader) + sizeof(wchar_t);
    if (static_cast<uint64_t>(header.count) * minCandidateBytes > bodyBytes) {
        return std::nullopt;
    }

    IndexedSearchResponse result;
    result.requestId = header.requestId;
    result.status = header.status;
    result.truncated = header.truncated != 0;
    result.candidates.reserve(header.count);

    size_t offset = sizeof(header);
    for (uint32_t index = 0; index < header.count; ++index) {
        size_t fixedEnd = 0;
        if (!AddBytes(offset, sizeof(IndexedSearchCandidateHeader), &fixedEnd) ||
            fixedEnd > payloadSize) {
            return std::nullopt;
        }
        IndexedSearchCandidateHeader candidateHeader{};
        std::memcpy(&candidateHeader, payload + offset, sizeof(candidateHeader));
        if (!IsCandidateLengthValid(candidateHeader.nameLengthChars, false) ||
            !IsCandidateLengthValid(candidateHeader.folderLengthChars, true) ||
            (candidateHeader.flags & ~uint8_t{0x03}) != 0 ||
            candidateHeader.reserved[0] != 0 || candidateHeader.reserved[1] != 0 ||
            candidateHeader.reserved[2] != 0) {
            return std::nullopt;
        }
        size_t nameBytes = 0;
        size_t folderBytes = 0;
        if (!LengthBytes(candidateHeader.nameLengthChars, &nameBytes) ||
            !LengthBytes(candidateHeader.folderLengthChars, &folderBytes)) {
            return std::nullopt;
        }
        size_t stringEnd = fixedEnd;
        if (!AddBytes(stringEnd, nameBytes, &stringEnd) ||
            !AddBytes(stringEnd, folderBytes, &stringEnd) || stringEnd > payloadSize) {
            return std::nullopt;
        }

        IndexedSearchCandidate candidate;
        candidate.name.resize(candidateHeader.nameLengthChars);
        if (nameBytes > 0) {
            std::memcpy(candidate.name.data(), payload + fixedEnd, nameBytes);
        }
        candidate.folder.resize(candidateHeader.folderLengthChars);
        if (folderBytes > 0) {
            std::memcpy(candidate.folder.data(), payload + fixedEnd + nameBytes, folderBytes);
        }
        candidate.isDirectory = (candidateHeader.flags & 0x01) != 0;
        candidate.persistentIndexed = (candidateHeader.flags & 0x02) != 0;
        candidate.volumeId = candidateHeader.volumeId;
        candidate.id = candidateHeader.id;
        candidate.parentId = candidateHeader.parentId;
        candidate.sizeBytes = candidateHeader.sizeBytes;
        candidate.modifiedTime = candidateHeader.modifiedTime;
        candidate.createdTime = candidateHeader.createdTime;
        result.candidates.push_back(std::move(candidate));
        offset = stringEnd;
    }
    if (offset != payloadSize) {
        return std::nullopt;
    }
    return result;
}

std::vector<uint8_t> SerializeIndexedSearchRequest(const IndexedSearchRequest& request) {
    if (request.requestId == 0 || !IsIndexedSearchScopeValid(request.scope) ||
        !IsIndexedSearchSortValid(request.sortField) || request.query.empty() ||
        request.query.size() > kMaxIndexedSearchQueryLengthChars ||
        request.scopePath.size() > kMaxPathLengthChars || request.maxResults == 0 ||
        request.maxResults > kMaxIndexedSearchRequestResults) {
        return {};
    }
    IndexedSearchRequestHeader header{};
    header.requestId = request.requestId;
    header.scope = request.scope;
    header.sortField = request.sortField;
    header.descending = request.descending ? 1 : 0;
    header.queryLengthChars = static_cast<uint16_t>(request.query.size());
    header.scopePathLengthChars = static_cast<uint16_t>(request.scopePath.size());
    header.maxResults = request.maxResults;

    std::vector<uint8_t> payload(sizeof(header));
    std::memcpy(payload.data(), &header, sizeof(header));
    const size_t queryBytes = request.query.size() * sizeof(wchar_t);
    const size_t pathBytes = request.scopePath.size() * sizeof(wchar_t);
    const auto* queryData = reinterpret_cast<const uint8_t*>(request.query.data());
    payload.insert(payload.end(), queryData, queryData + queryBytes);
    const auto* pathData = reinterpret_cast<const uint8_t*>(request.scopePath.data());
    payload.insert(payload.end(), pathData, pathData + pathBytes);
    return payload;
}

std::vector<uint8_t> SerializeIndexedSearchResponse(const IndexedSearchResponse& response,
                                                    bool* outTruncated) {
    if (outTruncated != nullptr) {
        *outTruncated = false;
    }
    if (response.requestId == 0 || !IsIndexedSearchStatusValid(response.status) ||
        response.candidates.size() > kMaxIndexedSearchResultCount) {
        return {};
    }

    constexpr size_t kMaxPayload = kMaxFrameSize - sizeof(FrameHeader);
    std::vector<uint8_t> payload(sizeof(IndexedSearchResultHeader));
    uint32_t count = 0;
    bool truncated = response.truncated;
    for (const auto& candidate : response.candidates) {
        if (candidate.name.empty() || candidate.name.size() > kMaxPathLengthChars ||
            candidate.folder.size() > kMaxPathLengthChars) {
            return {};
        }
        IndexedSearchCandidateHeader candidateHeader{};
        candidateHeader.nameLengthChars = static_cast<uint16_t>(candidate.name.size());
        candidateHeader.folderLengthChars = static_cast<uint16_t>(candidate.folder.size());
        candidateHeader.flags = static_cast<uint8_t>((candidate.isDirectory ? 0x01 : 0) |
                                                     (candidate.persistentIndexed ? 0x02 : 0));
        candidateHeader.volumeId = candidate.volumeId;
        candidateHeader.id = candidate.id;
        candidateHeader.parentId = candidate.parentId;
        candidateHeader.sizeBytes = candidate.sizeBytes;
        candidateHeader.modifiedTime = candidate.modifiedTime;
        candidateHeader.createdTime = candidate.createdTime;

        size_t nameBytes = candidate.name.size() * sizeof(wchar_t);
        size_t folderBytes = candidate.folder.size() * sizeof(wchar_t);
        size_t candidateBytes = sizeof(candidateHeader);
        if (!AddBytes(candidateBytes, nameBytes, &candidateBytes) ||
            !AddBytes(candidateBytes, folderBytes, &candidateBytes) ||
            candidateBytes > kMaxPayload - payload.size()) {
            truncated = true;
            break;
        }
        const size_t previousSize = payload.size();
        if (!AppendBytes(payload, &candidateHeader, sizeof(candidateHeader), kMaxPayload)) {
            return {};
        }
        const auto* nameData = reinterpret_cast<const uint8_t*>(candidate.name.data());
        const auto* folderData = reinterpret_cast<const uint8_t*>(candidate.folder.data());
        if (!AppendBytes(payload, nameData, nameBytes, kMaxPayload) ||
            !AppendBytes(payload, folderData, folderBytes, kMaxPayload)) {
            payload.resize(previousSize);
            truncated = true;
            break;
        }
        ++count;
    }
    if (count < response.candidates.size()) {
        truncated = true;
    }
    IndexedSearchResultHeader header{};
    header.requestId = response.requestId;
    header.status = response.status;
    header.truncated = truncated ? 1 : 0;
    header.count = count;
    std::memcpy(payload.data(), &header, sizeof(header));
    if (outTruncated != nullptr) {
        *outTruncated = truncated;
    }
    return payload;
}

std::optional<IndexedSearchResponse> ParseIndexedSearchResponseV2(const uint8_t* payload,
                                                                  size_t payloadSize) {
    if (payload == nullptr || payloadSize < sizeof(IndexedSearchResultHeader) ||
        payloadSize > kMaxFrameSize - sizeof(FrameHeader)) {
        return std::nullopt;
    }

    IndexedSearchResultHeader header{};
    std::memcpy(&header, payload, sizeof(header));
    if (header.requestId == 0 || !IsIndexedSearchStatusValid(header.status) ||
        header.truncated > 1 || header.reserved != 0 ||
        header.count > kMaxIndexedSearchResultCount) {
        return std::nullopt;
    }
    if (header.status != IndexedSearchStatus::Completed && header.count > 0) {
        return std::nullopt;
    }
    const size_t bodyBytes = payloadSize - sizeof(header);
    const size_t minCandidateBytes = sizeof(IndexedSearchCandidateHeaderV2) + sizeof(wchar_t);
    if (static_cast<uint64_t>(header.count) * minCandidateBytes > bodyBytes) {
        return std::nullopt;
    }

    IndexedSearchResponse result;
    result.requestId = header.requestId;
    result.status = header.status;
    result.truncated = header.truncated != 0;
    result.candidates.reserve(header.count);

    size_t offset = sizeof(header);
    for (uint32_t index = 0; index < header.count; ++index) {
        size_t fixedEnd = 0;
        if (!AddBytes(offset, sizeof(IndexedSearchCandidateHeaderV2), &fixedEnd) ||
            fixedEnd > payloadSize) {
            return std::nullopt;
        }
        IndexedSearchCandidateHeaderV2 candidateHeader{};
        std::memcpy(&candidateHeader, payload + offset, sizeof(candidateHeader));
        if (!IsCandidateLengthValid(candidateHeader.nameLengthChars, false) ||
            !IsCandidateLengthValid(candidateHeader.folderLengthChars, true) ||
            (candidateHeader.flags & ~uint8_t{0x07}) != 0 ||
            candidateHeader.reserved[0] != 0 || candidateHeader.reserved[1] != 0 ||
            candidateHeader.reserved[2] != 0) {
            return std::nullopt;
        }
        // indexed-search-allocated-size D5: an unknown allocated size must never
        // carry fabricated on-disk bytes. Reject the contradiction rather than
        // decoding a value the engine is not allowed to emit.
        if (!((candidateHeader.flags & 0x04) != 0) && candidateHeader.allocatedSizeBytes != 0) {
            return std::nullopt;
        }
        size_t nameBytes = 0;
        size_t folderBytes = 0;
        if (!LengthBytes(candidateHeader.nameLengthChars, &nameBytes) ||
            !LengthBytes(candidateHeader.folderLengthChars, &folderBytes)) {
            return std::nullopt;
        }
        size_t stringEnd = fixedEnd;
        if (!AddBytes(stringEnd, nameBytes, &stringEnd) ||
            !AddBytes(stringEnd, folderBytes, &stringEnd) || stringEnd > payloadSize) {
            return std::nullopt;
        }

        IndexedSearchCandidate candidate;
        candidate.name.resize(candidateHeader.nameLengthChars);
        if (nameBytes > 0) {
            std::memcpy(candidate.name.data(), payload + fixedEnd, nameBytes);
        }
        candidate.folder.resize(candidateHeader.folderLengthChars);
        if (folderBytes > 0) {
            std::memcpy(candidate.folder.data(), payload + fixedEnd + nameBytes, folderBytes);
        }
        candidate.isDirectory = (candidateHeader.flags & 0x01) != 0;
        candidate.persistentIndexed = (candidateHeader.flags & 0x02) != 0;
        candidate.volumeId = candidateHeader.volumeId;
        candidate.id = candidateHeader.id;
        candidate.parentId = candidateHeader.parentId;
        candidate.sizeBytes = candidateHeader.sizeBytes;
        candidate.modifiedTime = candidateHeader.modifiedTime;
        candidate.createdTime = candidateHeader.createdTime;
        candidate.allocatedSizeKnown = (candidateHeader.flags & 0x04) != 0;
        candidate.allocatedSizeBytes = candidateHeader.allocatedSizeBytes;
        result.candidates.push_back(std::move(candidate));
        offset = stringEnd;
    }
    if (offset != payloadSize) {
        return std::nullopt;
    }
    return result;
}

std::vector<uint8_t> SerializeIndexedSearchResponseV2(const IndexedSearchResponse& response,
                                                      bool* outTruncated) {
    if (outTruncated != nullptr) {
        *outTruncated = false;
    }
    if (response.requestId == 0 || !IsIndexedSearchStatusValid(response.status) ||
        response.candidates.size() > kMaxIndexedSearchResultCount) {
        return {};
    }

    constexpr size_t kMaxPayload = kMaxFrameSize - sizeof(FrameHeader);
    std::vector<uint8_t> payload(sizeof(IndexedSearchResultHeader));
    uint32_t count = 0;
    bool truncated = response.truncated;
    for (const auto& candidate : response.candidates) {
        if (candidate.name.empty() || candidate.name.size() > kMaxPathLengthChars ||
            candidate.folder.size() > kMaxPathLengthChars) {
            return {};
        }
        IndexedSearchCandidateHeaderV2 candidateHeader{};
        candidateHeader.nameLengthChars = static_cast<uint16_t>(candidate.name.size());
        candidateHeader.folderLengthChars = static_cast<uint16_t>(candidate.folder.size());
        candidateHeader.flags = static_cast<uint8_t>((candidate.isDirectory ? 0x01 : 0) |
                                                     (candidate.persistentIndexed ? 0x02 : 0) |
                                                     (candidate.allocatedSizeKnown ? 0x04 : 0));
        candidateHeader.volumeId = candidate.volumeId;
        candidateHeader.id = candidate.id;
        candidateHeader.parentId = candidate.parentId;
        candidateHeader.sizeBytes = candidate.sizeBytes;
        candidateHeader.modifiedTime = candidate.modifiedTime;
        candidateHeader.createdTime = candidate.createdTime;
        // indexed-search-allocated-size D5: never emit fabricated on-disk bytes
        // for an unknown candidate -- collapse any stray value to zero.
        candidateHeader.allocatedSizeBytes = candidate.allocatedSizeKnown ? candidate.allocatedSizeBytes : 0;

        size_t nameBytes = candidate.name.size() * sizeof(wchar_t);
        size_t folderBytes = candidate.folder.size() * sizeof(wchar_t);
        size_t candidateBytes = sizeof(candidateHeader);
        if (!AddBytes(candidateBytes, nameBytes, &candidateBytes) ||
            !AddBytes(candidateBytes, folderBytes, &candidateBytes) ||
            candidateBytes > kMaxPayload - payload.size()) {
            truncated = true;
            break;
        }
        const size_t previousSize = payload.size();
        if (!AppendBytes(payload, &candidateHeader, sizeof(candidateHeader), kMaxPayload)) {
            return {};
        }
        const auto* nameData = reinterpret_cast<const uint8_t*>(candidate.name.data());
        const auto* folderData = reinterpret_cast<const uint8_t*>(candidate.folder.data());
        if (!AppendBytes(payload, nameData, nameBytes, kMaxPayload) ||
            !AppendBytes(payload, folderData, folderBytes, kMaxPayload)) {
            payload.resize(previousSize);
            truncated = true;
            break;
        }
        ++count;
    }
    if (count < response.candidates.size()) {
        truncated = true;
    }
    IndexedSearchResultHeader header{};
    header.requestId = response.requestId;
    header.status = response.status;
    header.truncated = truncated ? 1 : 0;
    header.count = count;
    std::memcpy(payload.data(), &header, sizeof(header));
    if (outTruncated != nullptr) {
        *outTruncated = truncated;
    }
    return payload;
}

UiFrameValidationResult ValidateUiFrame(const FrameHeader& header) noexcept {
    if (!IsFrameLengthValid(header.totalLength)) {
        return UiFrameValidationResult::RejectedOversizedFrame;
    }
    if (!ToUiMessageType(header.messageType).has_value()) {
        return UiFrameValidationResult::RejectedUnknownMessageType;
    }
    if (header.structVersion != kCurrentStructVersion) {
        return UiFrameValidationResult::RejectedUnsupportedStructVersion;
    }
    return UiFrameValidationResult::Valid;
}

std::optional<ReleaseDirectoryWatchesRequest> ParseReleaseDirectoryWatchesRequest(
    const uint8_t* payload, size_t payloadSize) {
    if (payload == nullptr || payloadSize < sizeof(ReleaseDirectoryWatchesHeader) ||
        payloadSize > kMaxFrameSize - sizeof(FrameHeader)) {
        return std::nullopt;
    }

    ReleaseDirectoryWatchesHeader header{};
    std::memcpy(&header, payload, sizeof(header));
    if (header.pathCount > kMaxReleaseWatchPaths) {
        return std::nullopt;
    }

    const size_t bodyBytes = payloadSize - sizeof(header);
    constexpr size_t kMinEntryBytes = sizeof(uint16_t) + sizeof(wchar_t);
    if (static_cast<uint64_t>(header.pathCount) * kMinEntryBytes > bodyBytes) {
        return std::nullopt;
    }

    ReleaseDirectoryWatchesRequest result;
    result.requestId = header.requestId;
    result.paths.reserve(header.pathCount);

    size_t offset = sizeof(header);
    for (uint32_t index = 0; index < header.pathCount; ++index) {
        size_t lenEnd = 0;
        if (!AddBytes(offset, sizeof(uint16_t), &lenEnd) || lenEnd > payloadSize) {
            return std::nullopt;
        }
        uint16_t pathLengthChars = 0;
        std::memcpy(&pathLengthChars, payload + offset, sizeof(pathLengthChars));
        if (!IsUiPathLengthValid(pathLengthChars)) {
            return std::nullopt;
        }
        size_t pathBytes = 0;
        if (!LengthBytes(pathLengthChars, &pathBytes)) {
            return std::nullopt;
        }
        size_t entryEnd = 0;
        if (!AddBytes(lenEnd, pathBytes, &entryEnd) || entryEnd > payloadSize) {
            return std::nullopt;
        }
        std::wstring path(pathLengthChars, L'\0');
        std::memcpy(path.data(), payload + lenEnd, pathBytes);
        result.paths.push_back(std::move(path));
        offset = entryEnd;
    }
    if (offset != payloadSize) {
        return std::nullopt;
    }
    return result;
}

std::vector<uint8_t> SerializeReleaseDirectoryWatchesRequest(
    uint64_t requestId, const std::vector<std::wstring>& paths) {
    if (paths.size() > kMaxReleaseWatchPaths) {
        return {};
    }
    constexpr size_t kMaxPayload = kMaxFrameSize - sizeof(FrameHeader);
    std::vector<uint8_t> payload(sizeof(ReleaseDirectoryWatchesHeader));
    ReleaseDirectoryWatchesHeader header{};
    header.requestId = requestId;
    header.pathCount = static_cast<uint32_t>(paths.size());
    std::memcpy(payload.data(), &header, sizeof(header));

    for (const auto& path : paths) {
        if (path.empty() || path.size() > kMaxPathLengthChars) {
            return {};
        }
        const uint16_t lenChars = static_cast<uint16_t>(path.size());
        size_t pathBytes = 0;
        if (!LengthBytes(lenChars, &pathBytes)) {
            return {};
        }
        if (!AppendBytes(payload, &lenChars, sizeof(lenChars), kMaxPayload) ||
            !AppendBytes(payload, path.data(), pathBytes, kMaxPayload)) {
            return {};
        }
    }
    return payload;
}

std::optional<RequestStorageSnapshot> ParseRequestStorageSnapshot(
    const uint8_t* payload, size_t payloadSize) {
    if (payload == nullptr || payloadSize < sizeof(RequestStorageSnapshotHeader) ||
        payloadSize > kMaxFrameSize - sizeof(FrameHeader)) {
        return std::nullopt;
    }

    RequestStorageSnapshotHeader header{};
    std::memcpy(&header, payload, sizeof(header));
    if (header.requestId == 0 || !IsUiPathLengthValid(header.scopePathLengthChars)) {
        return std::nullopt;
    }

    size_t pathBytes = 0;
    size_t expectedSize = sizeof(header);
    if (!LengthBytes(header.scopePathLengthChars, &pathBytes) ||
        !AddBytes(expectedSize, pathBytes, &expectedSize) ||
        expectedSize != payloadSize) {
        return std::nullopt;
    }

    RequestStorageSnapshot result;
    result.requestId = header.requestId;
    result.scopePath.resize(header.scopePathLengthChars);
    std::memcpy(result.scopePath.data(), payload + sizeof(header), pathBytes);
    return result;
}

std::vector<uint8_t> SerializeRequestStorageSnapshot(
    const RequestStorageSnapshot& request) {
    if (request.requestId == 0 || request.scopePath.empty() ||
        request.scopePath.size() > kMaxPathLengthChars) {
        return {};
    }

    constexpr size_t kMaxPayload = kMaxFrameSize - sizeof(FrameHeader);
    const uint16_t pathLenChars = static_cast<uint16_t>(request.scopePath.size());
    size_t pathBytes = 0;
    size_t totalBytes = sizeof(RequestStorageSnapshotHeader);
    if (!LengthBytes(pathLenChars, &pathBytes) ||
        !AddBytes(totalBytes, pathBytes, &totalBytes) ||
        totalBytes > kMaxPayload) {
        return {};
    }

    RequestStorageSnapshotHeader header{};
    header.requestId = request.requestId;
    header.scopePathLengthChars = pathLenChars;

    std::vector<uint8_t> payload;
    payload.reserve(totalBytes);
    if (!AppendBytes(payload, &header, sizeof(header), kMaxPayload) ||
        !AppendBytes(payload, request.scopePath.data(), pathBytes, kMaxPayload)) {
        return {};
    }
    return payload;
}

std::optional<StorageSnapshotReady> ParseStorageSnapshotReady(
    const uint8_t* payload, size_t payloadSize) {
    if (payload == nullptr || payloadSize < sizeof(StorageSnapshotReadyHeader) ||
        payloadSize > kMaxFrameSize - sizeof(FrameHeader)) {
        return std::nullopt;
    }

    StorageSnapshotReadyHeader header{};
    std::memcpy(&header, payload, sizeof(header));
    if (header.requestId == 0 || !IsStorageSnapshotStatusValid(header.status)) {
        return std::nullopt;
    }
    if (header.status == StorageSnapshotStatus::Ready) {
        if (!IsUiPathLengthValid(header.sectionNameLengthChars) ||
            header.payloadBytes == 0 || header.payloadBytes > kStorageSnapshotMaxBytes) {
            return std::nullopt;
        }
    } else {
        if (header.sectionNameLengthChars != 0 || header.payloadBytes != 0) {
            return std::nullopt;
        }
    }

    size_t sectionNameBytes = 0;
    size_t expectedSize = sizeof(header);
    if (!LengthBytes(header.sectionNameLengthChars, &sectionNameBytes) ||
        !AddBytes(expectedSize, sectionNameBytes, &expectedSize) ||
        expectedSize != payloadSize) {
        return std::nullopt;
    }

    StorageSnapshotReady result;
    result.requestId = header.requestId;
    result.status = header.status;
    result.payloadBytes = header.payloadBytes;
    if (sectionNameBytes > 0) {
        result.sectionName.resize(header.sectionNameLengthChars);
        std::memcpy(result.sectionName.data(), payload + sizeof(header), sectionNameBytes);
    }
    return result;
}

std::vector<uint8_t> SerializeStorageSnapshotReady(
    const StorageSnapshotReady& response) {
    if (response.requestId == 0 || !IsStorageSnapshotStatusValid(response.status)) {
        return {};
    }

    constexpr size_t kMaxPayload = kMaxFrameSize - sizeof(FrameHeader);
    StorageSnapshotReadyHeader header{};
    header.requestId = response.requestId;
    header.status = response.status;

    size_t sectionNameBytes = 0;
    if (response.status == StorageSnapshotStatus::Ready) {
        if (response.sectionName.empty() ||
            response.sectionName.size() > kMaxPathLengthChars ||
            response.payloadBytes == 0 ||
            response.payloadBytes > kStorageSnapshotMaxBytes) {
            return {};
        }
        header.sectionNameLengthChars = static_cast<uint16_t>(response.sectionName.size());
        header.payloadBytes = response.payloadBytes;
        if (!LengthBytes(header.sectionNameLengthChars, &sectionNameBytes)) {
            return {};
        }
    } else {
        header.sectionNameLengthChars = 0;
        header.payloadBytes = 0;
    }

    size_t totalBytes = sizeof(header);
    if (!AddBytes(totalBytes, sectionNameBytes, &totalBytes) || totalBytes > kMaxPayload) {
        return {};
    }

    std::vector<uint8_t> payload;
    payload.reserve(totalBytes);
    if (!AppendBytes(payload, &header, sizeof(header), kMaxPayload)) {
        return {};
    }
    if (sectionNameBytes > 0 &&
        !AppendBytes(payload, response.sectionName.data(), sectionNameBytes, kMaxPayload)) {
        return {};
    }
    return payload;
}

} // namespace ffprotocol
