#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ffui {

inline constexpr uint8_t kStorageFlagDir                = 1u << 0;
inline constexpr uint8_t kStorageFlagCloudPlaceholder   = 1u << 1;
inline constexpr uint8_t kStorageFlagAllocatedKnown     = 1u << 2;
inline constexpr uint8_t kStorageFlagPartial            = 1u << 3;
inline constexpr uint8_t kStorageFlagSparseOrCompressed = 1u << 4;

inline constexpr uint8_t kStorageCategoryOther     = 0;
inline constexpr uint8_t kStorageCategoryVideos    = 1;
inline constexpr uint8_t kStorageCategoryImages    = 2;
inline constexpr uint8_t kStorageCategoryAudio     = 3;
inline constexpr uint8_t kStorageCategoryDocuments = 4;
inline constexpr uint8_t kStorageCategoryCode      = 5;
inline constexpr uint8_t kStorageCategoryArchives  = 6;
inline constexpr uint8_t kStorageCategoryApps      = 7;
inline constexpr uint8_t kStorageCategoryVms       = 8;
inline constexpr uint8_t kStorageCategoryGames     = 9;
inline constexpr uint8_t kStorageCategoryCount     = 10;

// Compact flat-arena node representation (zero per-node heap allocations).
// Designed to hold 1M-3M+ files in a single contiguous vector with cache-friendly
// bottom-up rollups and contiguous per-directory child slices.
struct StorageNode {
    uint32_t parentIdx = UINT32_MAX;
    uint32_t firstChildIdx = 0;
    uint32_t childCount = 0;
    uint32_t nameOffset = 0;     // offset into StorageTree::namePool
    uint16_t nameLen = 0;
    uint16_t extId = 0;          // interned lowercase extension id (0 = none/folder)
    uint8_t  categoryIndex = 0;  // 0=Other..9=Games
    uint8_t  flags = 0;          // kStorageFlag* bitmask
    uint64_t logicalBytes = 0;   // file own size OR rolled-up subtree logical size
    uint64_t allocatedBytes = 0; // file own on-disk size OR rolled-up subtree allocated size
    uint32_t fileCount = 0;      // recursive files
    uint32_t folderCount = 0;    // recursive folders
    uint64_t modifiedTime = 0;   // Windows FILETIME (100ns since 1601-01-01 UTC)

    [[nodiscard]] bool IsDir() const noexcept { return (flags & kStorageFlagDir) != 0; }
    [[nodiscard]] bool IsCloudPlaceholder() const noexcept { return (flags & kStorageFlagCloudPlaceholder) != 0; }
    [[nodiscard]] bool IsAllocatedKnown() const noexcept { return (flags & kStorageFlagAllocatedKnown) != 0; }
    [[nodiscard]] bool IsPartial() const noexcept { return (flags & kStorageFlagPartial) != 0; }
    [[nodiscard]] bool IsSparseOrCompressed() const noexcept { return (flags & kStorageFlagSparseOrCompressed) != 0; }
};

struct ExtensionSummary {
    uint16_t extId = 0;
    uint8_t  categoryIndex = 0;
    uint64_t logicalBytes = 0;
    uint64_t allocatedBytes = 0;
    uint32_t fileCount = 0;
};

struct CategorySummary {
    uint8_t  categoryIndex = 0;
    std::wstring id;
    std::wstring label;
    uint64_t logicalBytes = 0;
    uint64_t allocatedBytes = 0;
    uint32_t fileCount = 0;
};

struct StorageTree {
    std::wstring rootPath;
    std::vector<StorageNode> nodes;        // index 0 is root
    std::vector<wchar_t> namePool;         // flat UTF-16 string pool
    std::vector<std::wstring> extensions;  // id -> lowercase ".ext" (index 0 is empty)

    std::vector<ExtensionSummary> extensionBreakdown; // sorted descending by bytes
    std::vector<CategorySummary> categoryBreakdown;   // sorted descending by bytes
    std::vector<uint32_t> topLargestFiles;            // top 500 file node indices, sorted desc by size
    std::vector<uint32_t> topLargestFolders;          // top 200 folder node indices, sorted desc by size
    std::vector<uint32_t> recentLargeFiles;           // top 200 files >= 10 MiB modified in last 30 days, desc

    uint64_t scanElapsedMs = 0;
    bool isPartial = false;     // true while scanning or if any directory was access-denied
    bool scanComplete = false;

    [[nodiscard]] bool Empty() const noexcept { return nodes.empty(); }

    [[nodiscard]] std::wstring_view NameOf(uint32_t nodeIdx) const noexcept;
    [[nodiscard]] std::wstring FullPathOf(uint32_t nodeIdx) const;
    [[nodiscard]] std::vector<uint32_t> AncestorChain(uint32_t nodeIdx) const;
    [[nodiscard]] uint64_t MetricBytes(uint32_t nodeIdx, bool useAllocated) const noexcept;
    [[nodiscard]] std::wstring_view ExtensionOf(uint16_t extId) const noexcept;

    // Appends UTF-16 characters into namePool and returns offset/length.
    void AppendName(std::wstring_view name, uint32_t& outOffset, uint16_t& outLen);

    // Computes O(N) bottom-up recursive sums (logicalBytes, allocatedBytes,
    // fileCount, folderCount), sorts each directory's contiguous child slice
    // descending by size while keeping parentIdx links consistent, and builds
    // extensionBreakdown, categoryBreakdown, topLargestFiles, topLargestFolders,
    // and recentLargeFiles. Safe to re-run when toggling logical vs. allocated order.
    void FinalizeRollups(bool useAllocatedForOrder = false);

    // Extracts lowercase extension with leading dot (e.g. L".mp4"), or empty string.
    [[nodiscard]] static std::wstring ExtractLowerExtension(std::wstring_view fileName);

    [[nodiscard]] static uint8_t ClassifyExtension(std::wstring_view extLower) noexcept;
    [[nodiscard]] static const wchar_t* CategoryLabel(uint8_t cat) noexcept;
    [[nodiscard]] static const wchar_t* CategoryId(uint8_t cat) noexcept;
};

} // namespace ffui
