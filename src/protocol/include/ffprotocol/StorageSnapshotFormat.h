#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace ffprotocol {

// Compact immutable shared-memory format for exporting a complete folder/volume
// StorageTree directly from FastFilesEngine's in-RAM index to FastFiles UI
// (zero per-folder IPC storms, zero ffindexstore linkage in UI, strict
// uint64_t overflow-checked bounds).
inline constexpr uint32_t kStorageSnapshotMagic = 0x54534646u; // 'FFST'
inline constexpr uint32_t kStorageSnapshotVersion = 1u;
inline constexpr uint64_t kStorageSnapshotMaxBytes = 256ULL * 1024ULL * 1024ULL;
inline constexpr uint32_t kStorageSnapshotMaxNodes = 4000000u;

enum StorageSnapshotNodeFlags : uint8_t {
    kStorageSnapFlagDir = 1u << 0,
    kStorageSnapFlagCloudPlaceholder = 1u << 1,
    kStorageSnapFlagAllocatedKnown = 1u << 2,
    kStorageSnapFlagPartial = 1u << 3,
    kStorageSnapFlagSparseOrCompressed = 1u << 4,
};

#pragma pack(push, 1)

struct StorageSnapshotHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t nodeCount;
    uint32_t namePoolChars;
    uint32_t rootPathChars;
    uint32_t flags; // bit 0 = isPartial
    uint64_t payloadBytes;
};

struct StorageSnapshotNodeWire {
    uint32_t parentIdx;     // UINT32_MAX for root (node 0)
    uint32_t nameOffset;    // offset into UTF-16 namePool
    uint16_t nameLen;       // length in UTF-16 code units
    uint8_t  flags;         // StorageSnapshotNodeFlags
    uint8_t  reserved;
    uint64_t logicalBytes;
    uint64_t allocatedBytes;
    uint64_t modifiedTime;
};

#pragma pack(pop)

struct StorageSnapshotPayload {
    std::wstring rootPath;
    bool isPartial = false;
    std::vector<StorageSnapshotNodeWire> nodes;
    std::vector<wchar_t> namePool;
};

inline uint64_t ComputeStorageSnapshotByteSize(size_t rootPathChars,
                                               size_t nodeCount,
                                               size_t namePoolChars) noexcept {
    const uint64_t headerBytes = sizeof(StorageSnapshotHeader);
    const uint64_t rootBytes = static_cast<uint64_t>(rootPathChars) * sizeof(wchar_t);
    const uint64_t nodesBytes = static_cast<uint64_t>(nodeCount) * sizeof(StorageSnapshotNodeWire);
    const uint64_t poolBytes = static_cast<uint64_t>(namePoolChars) * sizeof(wchar_t);
    if (rootBytes / sizeof(wchar_t) != rootPathChars ||
        nodesBytes / sizeof(StorageSnapshotNodeWire) != nodeCount ||
        poolBytes / sizeof(wchar_t) != namePoolChars) {
        return UINT64_MAX;
    }
    if (headerBytes > kStorageSnapshotMaxBytes - rootBytes) return UINT64_MAX;
    const uint64_t a = headerBytes + rootBytes;
    if (a > kStorageSnapshotMaxBytes - nodesBytes) return UINT64_MAX;
    const uint64_t b = a + nodesBytes;
    if (b > kStorageSnapshotMaxBytes - poolBytes) return UINT64_MAX;
    return b + poolBytes;
}

inline bool SerializeStorageSnapshotInto(const StorageSnapshotPayload& data,
                                         uint8_t* dst,
                                         size_t dstSize) noexcept {
    if (dst == nullptr || data.nodes.size() > kStorageSnapshotMaxNodes) {
        return false;
    }
    const uint64_t totalBytes = ComputeStorageSnapshotByteSize(
        data.rootPath.size(), data.nodes.size(), data.namePool.size());
    if (totalBytes == UINT64_MAX || totalBytes > kStorageSnapshotMaxBytes ||
        totalBytes > static_cast<uint64_t>(dstSize)) {
        return false;
    }

    StorageSnapshotHeader hdr{};
    hdr.magic = kStorageSnapshotMagic;
    hdr.version = kStorageSnapshotVersion;
    hdr.nodeCount = static_cast<uint32_t>(data.nodes.size());
    hdr.namePoolChars = static_cast<uint32_t>(data.namePool.size());
    hdr.rootPathChars = static_cast<uint32_t>(data.rootPath.size());
    hdr.flags = data.isPartial ? 1u : 0u;
    hdr.payloadBytes = totalBytes;

    size_t offset = 0;
    std::memcpy(dst + offset, &hdr, sizeof(hdr));
    offset += sizeof(hdr);

    if (!data.rootPath.empty()) {
        const size_t bytes = data.rootPath.size() * sizeof(wchar_t);
        std::memcpy(dst + offset, data.rootPath.data(), bytes);
        offset += bytes;
    }
    if (!data.nodes.empty()) {
        const size_t bytes = data.nodes.size() * sizeof(StorageSnapshotNodeWire);
        std::memcpy(dst + offset, data.nodes.data(), bytes);
        offset += bytes;
    }
    if (!data.namePool.empty()) {
        const size_t bytes = data.namePool.size() * sizeof(wchar_t);
        std::memcpy(dst + offset, data.namePool.data(), bytes);
        offset += bytes;
    }
    return offset == static_cast<size_t>(totalBytes);
}

inline std::optional<StorageSnapshotPayload> ParseStorageSnapshot(const uint8_t* src,
                                                                  size_t srcSize) {
    if (src == nullptr || srcSize < sizeof(StorageSnapshotHeader)) {
        return std::nullopt;
    }
    StorageSnapshotHeader hdr{};
    std::memcpy(&hdr, src, sizeof(hdr));
    if (hdr.magic != kStorageSnapshotMagic ||
        hdr.version != kStorageSnapshotVersion ||
        hdr.nodeCount > kStorageSnapshotMaxNodes) {
        return std::nullopt;
    }
    const uint64_t expectedBytes = ComputeStorageSnapshotByteSize(
        hdr.rootPathChars, hdr.nodeCount, hdr.namePoolChars);
    if (expectedBytes == UINT64_MAX ||
        expectedBytes > kStorageSnapshotMaxBytes ||
        expectedBytes != hdr.payloadBytes ||
        expectedBytes > static_cast<uint64_t>(srcSize)) {
        return std::nullopt;
    }

    StorageSnapshotPayload out{};
    out.isPartial = (hdr.flags & 1u) != 0;
    size_t offset = sizeof(StorageSnapshotHeader);

    if (hdr.rootPathChars > 0) {
        out.rootPath.resize(hdr.rootPathChars);
        const size_t bytes = static_cast<size_t>(hdr.rootPathChars) * sizeof(wchar_t);
        std::memcpy(out.rootPath.data(), src + offset, bytes);
        offset += bytes;
    }
    if (hdr.nodeCount > 0) {
        out.nodes.resize(hdr.nodeCount);
        const size_t bytes = static_cast<size_t>(hdr.nodeCount) * sizeof(StorageSnapshotNodeWire);
        std::memcpy(out.nodes.data(), src + offset, bytes);
        offset += bytes;
        // Validate every node's parent index and namePool slice fail-closed.
        for (uint32_t i = 0; i < hdr.nodeCount; ++i) {
            const auto& n = out.nodes[i];
            if (i > 0 && n.parentIdx != UINT32_MAX && n.parentIdx >= hdr.nodeCount) {
                return std::nullopt;
            }
            const uint64_t nameEnd = static_cast<uint64_t>(n.nameOffset) + static_cast<uint64_t>(n.nameLen);
            if (nameEnd > static_cast<uint64_t>(hdr.namePoolChars)) {
                return std::nullopt;
            }
        }
    }
    if (hdr.namePoolChars > 0) {
        out.namePool.resize(hdr.namePoolChars);
        const size_t bytes = static_cast<size_t>(hdr.namePoolChars) * sizeof(wchar_t);
        std::memcpy(out.namePool.data(), src + offset, bytes);
        offset += bytes;
    }
    return out;
}

} // namespace ffprotocol
