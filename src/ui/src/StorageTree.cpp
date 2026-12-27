#include "StorageTree.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cwctype>
#include <limits>
#include <queue>

namespace ffui {
namespace {

struct ExtensionCategoryEntry {
    std::wstring_view ext; // lowercase with leading dot, strictly sorted ascending
    uint8_t category;
};

// Strictly lexicographically sorted table for O(log K) lock-free lookup.
constexpr auto kExtensionCategoryTable = std::to_array<ExtensionCategoryEntry>({
    {L".3ds",         kStorageCategoryGames},
    {L".3gp",         kStorageCategoryVideos},
    {L".7z",          kStorageCategoryArchives},
    {L".aac",         kStorageCategoryAudio},
    {L".ai",          kStorageCategoryImages},
    {L".aif",         kStorageCategoryAudio},
    {L".aiff",        kStorageCategoryAudio},
    {L".alac",        kStorageCategoryAudio},
    {L".ape",         kStorageCategoryAudio},
    {L".apk",         kStorageCategoryApps},
    {L".appx",        kStorageCategoryApps},
    {L".appxbundle",  kStorageCategoryApps},
    {L".arw",         kStorageCategoryImages},
    {L".assets",      kStorageCategoryGames},
    {L".avhdx",       kStorageCategoryVms},
    {L".avi",         kStorageCategoryVideos},
    {L".avif",        kStorageCategoryImages},
    {L".ba2",         kStorageCategoryGames},
    {L".bash",        kStorageCategoryCode},
    {L".bat",         kStorageCategoryApps},
    {L".big",         kStorageCategoryGames},
    {L".bik",         kStorageCategoryGames},
    {L".bin",         kStorageCategoryGames},
    {L".bk2",         kStorageCategoryGames},
    {L".bmp",         kStorageCategoryImages},
    {L".braw",        kStorageCategoryVideos},
    {L".bsa",         kStorageCategoryGames},
    {L".bz2",         kStorageCategoryArchives},
    {L".c",           kStorageCategoryCode},
    {L".cab",         kStorageCategoryArchives},
    {L".cas",         kStorageCategoryGames},
    {L".cc",          kStorageCategoryCode},
    {L".cfg",         kStorageCategoryCode},
    {L".chd",         kStorageCategoryGames},
    {L".cjs",         kStorageCategoryCode},
    {L".class",       kStorageCategoryCode},
    {L".cmake",       kStorageCategoryCode},
    {L".cmd",         kStorageCategoryApps},
    {L".com",         kStorageCategoryApps},
    {L".conf",        kStorageCategoryCode},
    {L".cpl",         kStorageCategoryApps},
    {L".cpp",         kStorageCategoryCode},
    {L".cr2",         kStorageCategoryImages},
    {L".cr3",         kStorageCategoryImages},
    {L".cs",          kStorageCategoryCode},
    {L".csproj",      kStorageCategoryCode},
    {L".css",         kStorageCategoryCode},
    {L".csv",         kStorageCategoryDocuments},
    {L".cue",         kStorageCategoryGames},
    {L".cxx",         kStorageCategoryCode},
    {L".dart",        kStorageCategoryCode},
    {L".dds",         kStorageCategoryImages},
    {L".deb",         kStorageCategoryArchives},
    {L".dll",         kStorageCategoryApps},
    {L".dmg",         kStorageCategoryArchives},
    {L".dng",         kStorageCategoryImages},
    {L".doc",         kStorageCategoryDocuments},
    {L".docx",        kStorageCategoryDocuments},
    {L".drv",         kStorageCategoryApps},
    {L".dsf",         kStorageCategoryAudio},
    {L".dylib",       kStorageCategoryApps},
    {L".ear",         kStorageCategoryArchives},
    {L".eps",         kStorageCategoryImages},
    {L".epub",        kStorageCategoryDocuments},
    {L".esd",         kStorageCategoryVms},
    {L".esm",         kStorageCategoryGames},
    {L".esp",         kStorageCategoryGames},
    {L".exe",         kStorageCategoryApps},
    {L".exr",         kStorageCategoryImages},
    {L".flac",        kStorageCategoryAudio},
    {L".flv",         kStorageCategoryVideos},
    {L".forge",       kStorageCategoryGames},
    {L".fs",          kStorageCategoryCode},
    {L".gba",         kStorageCategoryGames},
    {L".gcf",         kStorageCategoryGames},
    {L".gif",         kStorageCategoryImages},
    {L".go",          kStorageCategoryCode},
    {L".gradle",      kStorageCategoryCode},
    {L".graphql",     kStorageCategoryCode},
    {L".gz",          kStorageCategoryArchives},
    {L".h",           kStorageCategoryCode},
    {L".heic",        kStorageCategoryImages},
    {L".heif",        kStorageCategoryImages},
    {L".hh",          kStorageCategoryCode},
    {L".hpp",         kStorageCategoryCode},
    {L".htm",         kStorageCategoryCode},
    {L".html",        kStorageCategoryCode},
    {L".hxx",         kStorageCategoryCode},
    {L".ico",         kStorageCategoryImages},
    {L".ilk",         kStorageCategoryCode},
    {L".img",         kStorageCategoryVms},
    {L".ini",         kStorageCategoryCode},
    {L".inl",         kStorageCategoryCode},
    {L".ipa",         kStorageCategoryApps},
    {L".ipch",        kStorageCategoryCode},
    {L".ipynb",       kStorageCategoryCode},
    {L".iso",         kStorageCategoryVms},
    {L".jar",         kStorageCategoryArchives},
    {L".java",        kStorageCategoryCode},
    {L".jfif",        kStorageCategoryImages},
    {L".jpeg",        kStorageCategoryImages},
    {L".jpg",         kStorageCategoryImages},
    {L".js",          kStorageCategoryCode},
    {L".json",        kStorageCategoryCode},
    {L".jsonc",       kStorageCategoryCode},
    {L".jsx",         kStorageCategoryCode},
    {L".key",         kStorageCategoryDocuments},
    {L".kt",          kStorageCategoryCode},
    {L".kts",         kStorageCategoryCode},
    {L".less",        kStorageCategoryCode},
    {L".lib",         kStorageCategoryCode},
    {L".log",         kStorageCategoryDocuments},
    {L".lua",         kStorageCategoryCode},
    {L".lz4",         kStorageCategoryArchives},
    {L".lzma",        kStorageCategoryArchives},
    {L".m",           kStorageCategoryCode},
    {L".m2ts",        kStorageCategoryVideos},
    {L".m4a",         kStorageCategoryAudio},
    {L".m4v",         kStorageCategoryVideos},
    {L".md",          kStorageCategoryDocuments},
    {L".mid",         kStorageCategoryAudio},
    {L".midi",        kStorageCategoryAudio},
    {L".mjs",         kStorageCategoryCode},
    {L".mkv",         kStorageCategoryVideos},
    {L".mm",          kStorageCategoryCode},
    {L".mobi",        kStorageCategoryDocuments},
    {L".mov",         kStorageCategoryVideos},
    {L".mp3",         kStorageCategoryAudio},
    {L".mp4",         kStorageCategoryVideos},
    {L".mpeg",        kStorageCategoryVideos},
    {L".mpg",         kStorageCategoryVideos},
    {L".msi",         kStorageCategoryApps},
    {L".msix",        kStorageCategoryApps},
    {L".msixbundle",  kStorageCategoryApps},
    {L".msp",         kStorageCategoryApps},
    {L".mst",         kStorageCategoryApps},
    {L".mts",         kStorageCategoryVideos},
    {L".mxf",         kStorageCategoryVideos},
    {L".n64",         kStorageCategoryGames},
    {L".ncf",         kStorageCategoryGames},
    {L".nds",         kStorageCategoryGames},
    {L".nef",         kStorageCategoryImages},
    {L".nsp",         kStorageCategoryGames},
    {L".numbers",     kStorageCategoryDocuments},
    {L".nupkg",       kStorageCategoryArchives},
    {L".nvram",       kStorageCategoryVms},
    {L".obj",         kStorageCategoryCode},
    {L".ocx",         kStorageCategoryApps},
    {L".odp",         kStorageCategoryDocuments},
    {L".ods",         kStorageCategoryDocuments},
    {L".odt",         kStorageCategoryDocuments},
    {L".ogg",         kStorageCategoryAudio},
    {L".ogv",         kStorageCategoryVideos},
    {L".one",         kStorageCategoryDocuments},
    {L".opus",        kStorageCategoryAudio},
    {L".ova",         kStorageCategoryVms},
    {L".ovf",         kStorageCategoryVms},
    {L".pages",       kStorageCategoryDocuments},
    {L".pak",         kStorageCategoryGames},
    {L".pb",          kStorageCategoryCode},
    {L".pch",         kStorageCategoryCode},
    {L".pck",         kStorageCategoryGames},
    {L".pdb",         kStorageCategoryCode},
    {L".pdf",         kStorageCategoryDocuments},
    {L".php",         kStorageCategoryCode},
    {L".pkg",         kStorageCategoryArchives},
    {L".png",         kStorageCategoryImages},
    {L".ppt",         kStorageCategoryDocuments},
    {L".pptx",        kStorageCategoryDocuments},
    {L".proto",       kStorageCategoryCode},
    {L".ps1",         kStorageCategoryApps},
    {L".psd",         kStorageCategoryImages},
    {L".psm1",        kStorageCategoryApps},
    {L".pub",         kStorageCategoryDocuments},
    {L".py",          kStorageCategoryCode},
    {L".pyc",         kStorageCategoryCode},
    {L".pyw",         kStorageCategoryCode},
    {L".qcow",        kStorageCategoryVms},
    {L".qcow2",       kStorageCategoryVms},
    {L".r",           kStorageCategoryCode},
    {L".r3d",         kStorageCategoryVideos},
    {L".rar",         kStorageCategoryArchives},
    {L".raw",         kStorageCategoryImages},
    {L".rb",          kStorageCategoryCode},
    {L".resource",    kStorageCategoryGames},
    {L".rom",         kStorageCategoryGames},
    {L".rpf",         kStorageCategoryGames},
    {L".rpm",         kStorageCategoryArchives},
    {L".rs",          kStorageCategoryCode},
    {L".rtf",         kStorageCategoryDocuments},
    {L".sav",         kStorageCategoryGames},
    {L".sb",          kStorageCategoryGames},
    {L".scala",       kStorageCategoryCode},
    {L".scr",         kStorageCategoryApps},
    {L".scss",        kStorageCategoryCode},
    {L".sfc",         kStorageCategoryGames},
    {L".sh",          kStorageCategoryCode},
    {L".sln",         kStorageCategoryCode},
    {L".smc",         kStorageCategoryGames},
    {L".so",          kStorageCategoryApps},
    {L".sql",         kStorageCategoryCode},
    {L".svelte",      kStorageCategoryCode},
    {L".svg",         kStorageCategoryImages},
    {L".swift",       kStorageCategoryCode},
    {L".swm",         kStorageCategoryVms},
    {L".sys",         kStorageCategoryApps},
    {L".tar",         kStorageCategoryArchives},
    {L".tex",         kStorageCategoryDocuments},
    {L".tga",         kStorageCategoryImages},
    {L".tgz",         kStorageCategoryArchives},
    {L".tif",         kStorageCategoryImages},
    {L".tiff",        kStorageCategoryImages},
    {L".toc",         kStorageCategoryGames},
    {L".toml",        kStorageCategoryCode},
    {L".ts",          kStorageCategoryCode},
    {L".tsv",         kStorageCategoryDocuments},
    {L".tsx",         kStorageCategoryCode},
    {L".txt",         kStorageCategoryDocuments},
    {L".uasset",      kStorageCategoryGames},
    {L".ucas",        kStorageCategoryGames},
    {L".umap",        kStorageCategoryGames},
    {L".unity3d",     kStorageCategoryGames},
    {L".upk",         kStorageCategoryGames},
    {L".utoc",        kStorageCategoryGames},
    {L".v64",         kStorageCategoryGames},
    {L".vb",          kStorageCategoryCode},
    {L".vbs",         kStorageCategoryApps},
    {L".vcxproj",     kStorageCategoryCode},
    {L".vdf",         kStorageCategoryGames},
    {L".vdi",         kStorageCategoryVms},
    {L".vhd",         kStorageCategoryVms},
    {L".vhdx",        kStorageCategoryVms},
    {L".vmdk",        kStorageCategoryVms},
    {L".vmem",        kStorageCategoryVms},
    {L".vmsn",        kStorageCategoryVms},
    {L".vob",         kStorageCategoryVideos},
    {L".vpk",         kStorageCategoryGames},
    {L".vsdx",        kStorageCategoryDocuments},
    {L".vue",         kStorageCategoryCode},
    {L".wad",         kStorageCategoryGames},
    {L".war",         kStorageCategoryArchives},
    {L".wasm",        kStorageCategoryCode},
    {L".wav",         kStorageCategoryAudio},
    {L".webm",        kStorageCategoryVideos},
    {L".webp",        kStorageCategoryImages},
    {L".whl",         kStorageCategoryArchives},
    {L".wim",         kStorageCategoryVms},
    {L".wma",         kStorageCategoryAudio},
    {L".wmv",         kStorageCategoryVideos},
    {L".wsf",         kStorageCategoryApps},
    {L".wv",          kStorageCategoryAudio},
    {L".xci",         kStorageCategoryGames},
    {L".xls",         kStorageCategoryDocuments},
    {L".xlsx",        kStorageCategoryDocuments},
    {L".xml",         kStorageCategoryCode},
    {L".xz",          kStorageCategoryArchives},
    {L".yaml",        kStorageCategoryCode},
    {L".yml",         kStorageCategoryCode},
    {L".z64",         kStorageCategoryGames},
    {L".zig",         kStorageCategoryCode},
    {L".zip",         kStorageCategoryArchives},
    {L".zsh",         kStorageCategoryCode},
    {L".zst",         kStorageCategoryArchives},
});

constexpr bool IsTableSorted() noexcept {
    for (size_t i = 1; i < kExtensionCategoryTable.size(); ++i) {
        if (!(kExtensionCategoryTable[i - 1].ext < kExtensionCategoryTable[i].ext)) {
            return false;
        }
    }
    return true;
}

static_assert(IsTableSorted(), "kExtensionCategoryTable must remain strictly sorted");

inline uint64_t NodeMetricBytes(const StorageNode& n, bool useAllocated) noexcept {
    if (!useAllocated) {
        return n.logicalBytes;
    }
    return n.IsAllocatedKnown() ? n.allocatedBytes : n.logicalBytes;
}

inline uint64_t CurrentUtcFileTime() noexcept {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    return uli.QuadPart;
}

struct RankedNode {
    uint64_t primaryBytes;
    uint64_t logicalBytes;
    uint32_t nodeIdx;
};

// Min-heap comparator (smallest item stays on top for O(N log K) top-K tracking).
struct MinHeapCompare {
    bool operator()(const RankedNode& a, const RankedNode& b) const noexcept {
        if (a.primaryBytes != b.primaryBytes) return a.primaryBytes > b.primaryBytes;
        if (a.logicalBytes != b.logicalBytes) return a.logicalBytes > b.logicalBytes;
        return a.nodeIdx < b.nodeIdx;
    }
};

void PushTopK(std::priority_queue<RankedNode, std::vector<RankedNode>, MinHeapCompare>& heap,
              size_t limit,
              const RankedNode& candidate) {
    if (heap.size() < limit) {
        heap.push(candidate);
        return;
    }
    const RankedNode& top = heap.top();
    const bool better = (candidate.primaryBytes > top.primaryBytes) ||
                        (candidate.primaryBytes == top.primaryBytes && candidate.logicalBytes > top.logicalBytes) ||
                        (candidate.primaryBytes == top.primaryBytes && candidate.logicalBytes == top.logicalBytes &&
                         candidate.nodeIdx < top.nodeIdx);
    if (better) {
        heap.pop();
        heap.push(candidate);
    }
}

std::vector<uint32_t> DrainTopKDescending(
    std::priority_queue<RankedNode, std::vector<RankedNode>, MinHeapCompare>& heap) {
    std::vector<RankedNode> items;
    items.reserve(heap.size());
    while (!heap.empty()) {
        items.push_back(heap.top());
        heap.pop();
    }
    std::sort(items.begin(), items.end(), [](const RankedNode& a, const RankedNode& b) noexcept {
        if (a.primaryBytes != b.primaryBytes) return a.primaryBytes > b.primaryBytes;
        if (a.logicalBytes != b.logicalBytes) return a.logicalBytes > b.logicalBytes;
        return a.nodeIdx < b.nodeIdx;
    });
    std::vector<uint32_t> result;
    result.reserve(items.size());
    for (const auto& item : items) {
        result.push_back(item.nodeIdx);
    }
    return result;
}

} // namespace

std::wstring_view StorageTree::NameOf(uint32_t nodeIdx) const noexcept {
    if (nodeIdx >= nodes.size()) {
        return {};
    }
    const StorageNode& node = nodes[nodeIdx];
    const size_t offset = static_cast<size_t>(node.nameOffset);
    const size_t len = static_cast<size_t>(node.nameLen);
    if (len == 0 || offset > namePool.size() || len > namePool.size() - offset) {
        return {};
    }
    return std::wstring_view(namePool.data() + offset, len);
}

std::vector<uint32_t> StorageTree::AncestorChain(uint32_t nodeIdx) const {
    std::vector<uint32_t> chain;
    if (nodeIdx >= nodes.size()) {
        return chain;
    }
    const size_t maxDepth = nodes.size();
    uint32_t cur = nodeIdx;
    while (cur < nodes.size() && chain.size() < maxDepth) {
        chain.push_back(cur);
        const uint32_t parent = nodes[cur].parentIdx;
        if (parent == UINT32_MAX || parent == cur) {
            break;
        }
        cur = parent;
    }
    std::reverse(chain.begin(), chain.end());
    return chain;
}

std::wstring StorageTree::FullPathOf(uint32_t nodeIdx) const {
    if (nodeIdx >= nodes.size()) {
        return {};
    }
    if (nodeIdx == 0) {
        return rootPath;
    }
    const std::vector<uint32_t> chain = AncestorChain(nodeIdx);
    if (chain.empty()) {
        return {};
    }

    size_t totalChars = rootPath.size();
    for (size_t i = 0; i < chain.size(); ++i) {
        if (chain[i] == 0) {
            continue;
        }
        totalChars += 1 + static_cast<size_t>(nodes[chain[i]].nameLen);
    }

    std::wstring result;
    result.reserve(totalChars);
    result.assign(rootPath);

    for (size_t i = 0; i < chain.size(); ++i) {
        const uint32_t idx = chain[i];
        if (idx == 0) {
            continue;
        }
        const std::wstring_view seg = NameOf(idx);
        if (seg.empty()) {
            continue;
        }
        if (!result.empty() && result.back() != L'\\' && result.back() != L'/') {
            result.push_back(L'\\');
        }
        result.append(seg);
    }
    return result;
}

uint64_t StorageTree::MetricBytes(uint32_t nodeIdx, bool useAllocated) const noexcept {
    if (nodeIdx >= nodes.size()) {
        return 0;
    }
    return NodeMetricBytes(nodes[nodeIdx], useAllocated);
}

std::wstring_view StorageTree::ExtensionOf(uint16_t extId) const noexcept {
    if (extId == 0 || extId >= extensions.size()) {
        return {};
    }
    return extensions[extId];
}

void StorageTree::AppendName(std::wstring_view name, uint32_t& outOffset, uint16_t& outLen) {
    const size_t maxNameLen = (std::min)(name.size(), static_cast<size_t>(std::numeric_limits<uint16_t>::max()));
    if (maxNameLen == 0 || namePool.size() > static_cast<size_t>(std::numeric_limits<uint32_t>::max()) - maxNameLen) {
        outOffset = 0;
        outLen = 0;
        return;
    }
    outOffset = static_cast<uint32_t>(namePool.size());
    outLen = static_cast<uint16_t>(maxNameLen);
    namePool.insert(namePool.end(), name.data(), name.data() + maxNameLen);
}

std::wstring StorageTree::ExtractLowerExtension(std::wstring_view fileName) {
    if (fileName.empty()) {
        return {};
    }
    const size_t dot = fileName.rfind(L'.');
    // Ignore files without an extension, dotfiles like ".gitignore", or trailing dots.
    if (dot == std::wstring_view::npos || dot == 0 || dot + 1 >= fileName.size()) {
        return {};
    }
    const size_t extLen = fileName.size() - dot;
    // Cap absurdly long pseudo-extensions (e.g. random dotted temp names).
    if (extLen > 24) {
        return {};
    }
    std::wstring ext;
    ext.reserve(extLen);
    for (size_t i = dot; i < fileName.size(); ++i) {
        wchar_t ch = fileName[i];
        if (ch == L'\\' || ch == L'/' || ch == L' ') {
            return {};
        }
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch + (L'a' - L'A'));
        } else if (static_cast<uint16_t>(ch) >= 128u) {
            ch = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(ch)));
        }
        ext.push_back(ch);
    }
    return ext;
}

uint8_t StorageTree::ClassifyExtension(std::wstring_view extLower) noexcept {
    if (extLower.empty()) {
        return kStorageCategoryOther;
    }
    wchar_t stackBuf[32]{};
    std::wstring_view key = extLower;
    if (extLower.front() != L'.') {
        if (extLower.size() + 1 >= std::size(stackBuf)) {
            return kStorageCategoryOther;
        }
        stackBuf[0] = L'.';
        for (size_t i = 0; i < extLower.size(); ++i) {
            stackBuf[i + 1] = extLower[i];
        }
        key = std::wstring_view(stackBuf, extLower.size() + 1);
    }

    const auto it = std::lower_bound(
        kExtensionCategoryTable.begin(), kExtensionCategoryTable.end(), key,
        [](const ExtensionCategoryEntry& entry, std::wstring_view target) noexcept {
            return entry.ext < target;
        });
    if (it != kExtensionCategoryTable.end() && it->ext == key) {
        return it->category;
    }
    return kStorageCategoryOther;
}

const wchar_t* StorageTree::CategoryLabel(uint8_t cat) noexcept {
    switch (cat) {
        case kStorageCategoryVideos:    return L"Videos";
        case kStorageCategoryImages:    return L"Images";
        case kStorageCategoryAudio:     return L"Audio";
        case kStorageCategoryDocuments: return L"Documents";
        case kStorageCategoryCode:      return L"Code";
        case kStorageCategoryArchives:  return L"Archives";
        case kStorageCategoryApps:      return L"Apps & Installers";
        case kStorageCategoryVms:       return L"VMs & Disk Images";
        case kStorageCategoryGames:     return L"Games";
        default:                        return L"Other";
    }
}

const wchar_t* StorageTree::CategoryId(uint8_t cat) noexcept {
    switch (cat) {
        case kStorageCategoryVideos:    return L"videos";
        case kStorageCategoryImages:    return L"images";
        case kStorageCategoryAudio:     return L"audio";
        case kStorageCategoryDocuments: return L"documents";
        case kStorageCategoryCode:      return L"code";
        case kStorageCategoryArchives:  return L"archives";
        case kStorageCategoryApps:      return L"apps";
        case kStorageCategoryVms:       return L"vms";
        case kStorageCategoryGames:     return L"games";
        default:                        return L"other";
    }
}

void StorageTree::FinalizeRollups(bool useAllocatedForOrder) {
    extensionBreakdown.clear();
    categoryBreakdown.clear();
    topLargestFiles.clear();
    topLargestFolders.clear();
    recentLargeFiles.clear();

    if (nodes.empty()) {
        return;
    }

    const size_t nodeCount = nodes.size();
    StorageNode* const nodesData = nodes.data();

    // Detect standard parent-before-child topological ordering (always produced by
    // ParallelStorageScanner BFS construction) and collect directory indices (~1% of nodes)
    // so Pass 1 and Pass 2 never re-scan file nodes.
    bool isParentBeforeChild = true;
    std::vector<uint32_t> dirIndices;
    dirIndices.reserve((std::min)(nodeCount / 16u + 64u, nodeCount));
    for (uint32_t u = 0; u < static_cast<uint32_t>(nodeCount); ++u) {
        const StorageNode& n = nodesData[u];
        if (!n.IsDir()) {
            continue;
        }
        dirIndices.push_back(u);
        if (n.childCount > 0) {
            if (n.firstChildIdx <= u || n.firstChildIdx >= nodeCount ||
                n.childCount > nodeCount - n.firstChildIdx) {
                isParentBeforeChild = false;
                break;
            }
        }
    }

    auto rollupDir = [nodesData, nodeCount](uint32_t u) noexcept {
        StorageNode& dir = nodesData[u];
        if (!dir.IsDir()) {
            return;
        }
        uint64_t sumLogical = 0;
        uint64_t sumAllocated = 0;
        uint32_t sumFiles = 0;
        uint32_t sumFolders = 0;
        bool anyAllocatedKnown = false;

        const uint32_t start = dir.firstChildIdx;
        const uint32_t count = dir.childCount;
        if (count > 0 && start < nodeCount && count <= nodeCount - start) {
            for (uint32_t c = start; c < start + count; ++c) {
                const StorageNode& child = nodesData[c];
                sumLogical += child.logicalBytes;
                if (child.IsAllocatedKnown()) {
                    sumAllocated += child.allocatedBytes;
                    anyAllocatedKnown = true;
                } else {
                    sumAllocated += child.logicalBytes;
                }
                if (child.IsDir()) {
                    sumFolders += 1u + child.folderCount;
                    sumFiles += child.fileCount;
                } else {
                    sumFiles += 1u;
                }
            }
        }

        dir.logicalBytes = sumLogical;
        dir.allocatedBytes = sumAllocated;
        dir.fileCount = sumFiles;
        dir.folderCount = sumFolders;
        if (anyAllocatedKnown || count == 0) {
            dir.flags |= kStorageFlagAllocatedKnown;
        } else {
            dir.flags &= static_cast<uint8_t>(~kStorageFlagAllocatedKnown);
        }
    };

    // Pass 1: O(N) bottom-up recursive sums.
    if (isParentBeforeChild) {
        for (size_t i = dirIndices.size(); i > 0; --i) {
            rollupDir(dirIndices[i - 1]);
        }
    } else {
        std::vector<uint32_t> bfsOrder;
        bfsOrder.reserve(nodeCount);
        bfsOrder.push_back(0);
        for (size_t cursor = 0; cursor < bfsOrder.size(); ++cursor) {
            const uint32_t u = bfsOrder[cursor];
            const StorageNode& dir = nodesData[u];
            if (!dir.IsDir() || dir.childCount == 0) {
                continue;
            }
            const uint32_t start = dir.firstChildIdx;
            const uint32_t count = dir.childCount;
            if (start >= nodeCount || count > nodeCount - start) {
                continue;
            }
            for (uint32_t c = start; c < start + count; ++c) {
                if (bfsOrder.size() < nodeCount) {
                    bfsOrder.push_back(c);
                }
            }
        }
        for (size_t i = bfsOrder.size(); i > 0; --i) {
            rollupDir(bfsOrder[i - 1]);
        }
    }

    // Pass 2: Top-down sorting of every directory's contiguous child slice
    // descending by size, repairing immediate grandchildren's parentIdx only
    // when a slice actually reorders and contains non-empty subdirectories.
    auto cmpLogical = [](const StorageNode& a, const StorageNode& b) noexcept {
        if (a.logicalBytes != b.logicalBytes) return a.logicalBytes > b.logicalBytes;
        if (a.IsDir() != b.IsDir()) return a.IsDir();
        return a.nameOffset < b.nameOffset;
    };
    auto cmpAlloc = [](const StorageNode& a, const StorageNode& b) noexcept {
        const uint64_t ma = a.IsAllocatedKnown() ? a.allocatedBytes : a.logicalBytes;
        const uint64_t mb = b.IsAllocatedKnown() ? b.allocatedBytes : b.logicalBytes;
        if (ma != mb) return ma > mb;
        if (a.logicalBytes != b.logicalBytes) return a.logicalBytes > b.logicalBytes;
        if (a.IsDir() != b.IsDir()) return a.IsDir();
        return a.nameOffset < b.nameOffset;
    };

    auto sortDirChildren = [&](uint32_t start, uint32_t count, std::vector<uint32_t>& nextDirs) {
        if (count == 0) {
            return;
        }
        if (count == 1) {
            if (nodesData[start].IsDir() && nodesData[start].childCount > 0) {
                nextDirs.push_back(start);
            }
            return;
        }
        StorageNode* const sliceBegin = nodesData + start;
        StorageNode* const sliceEnd = sliceBegin + count;

        bool alreadySorted = true;
        bool hasNonEmptySubdir = (sliceBegin[0].IsDir() && sliceBegin[0].childCount > 0);
        if (useAllocatedForOrder) {
            for (uint32_t k = 1; k < count; ++k) {
                if (sliceBegin[k].IsDir() && sliceBegin[k].childCount > 0) {
                    hasNonEmptySubdir = true;
                }
                if (alreadySorted && cmpAlloc(sliceBegin[k], sliceBegin[k - 1])) {
                    alreadySorted = false;
                }
            }
            if (!alreadySorted) {
                std::sort(sliceBegin, sliceEnd, cmpAlloc);
            }
        } else {
            for (uint32_t k = 1; k < count; ++k) {
                if (sliceBegin[k].IsDir() && sliceBegin[k].childCount > 0) {
                    hasNonEmptySubdir = true;
                }
                if (alreadySorted && cmpLogical(sliceBegin[k], sliceBegin[k - 1])) {
                    alreadySorted = false;
                }
            }
            if (!alreadySorted) {
                std::sort(sliceBegin, sliceEnd, cmpLogical);
            }
        }

        if (!hasNonEmptySubdir) {
            return;
        }

        // Enqueue child directories in final sorted positions and repair parentIdx
        // for immediate children of any moved subdirectory.
        for (uint32_t c = start; c < start + count; ++c) {
            const StorageNode& child = nodesData[c];
            if (!child.IsDir() || child.childCount == 0) {
                continue;
            }
            nextDirs.push_back(c);
            if (!alreadySorted) {
                const uint32_t gStart = child.firstChildIdx;
                const uint32_t gCount = child.childCount;
                if (gStart < nodeCount && gCount <= nodeCount - gStart && nodesData[gStart].parentIdx != c) {
                    for (uint32_t g = gStart; g < gStart + gCount; ++g) {
                        nodesData[g].parentIdx = c;
                    }
                }
            }
        }
    };

    {
        std::vector<uint32_t> sortQueue;
        sortQueue.reserve(dirIndices.size() + 16u);
        if (nodesData[0].IsDir() && nodesData[0].childCount > 0) {
            sortQueue.push_back(0);
        }
        for (size_t cursor = 0; cursor < sortQueue.size(); ++cursor) {
            const uint32_t u = sortQueue[cursor];
            const StorageNode& dir = nodesData[u];
            if (!dir.IsDir() || dir.childCount == 0) {
                continue;
            }
            const uint32_t start = dir.firstChildIdx;
            const uint32_t count = dir.childCount;
            if (start >= nodeCount || count > nodeCount - start) {
                continue;
            }
            sortDirChildren(start, count, sortQueue);
        }
    }

    // Pass 3: Build extension breakdown, category breakdown, and top-N leaderboards
    // using the final sorted node indices.
    std::vector<ExtensionSummary> extTotals((std::max)(extensions.size(), static_cast<size_t>(1)));
    for (size_t i = 0; i < extTotals.size(); ++i) {
        extTotals[i].extId = static_cast<uint16_t>(i);
    }

    std::array<CategorySummary, kStorageCategoryCount> catTotals{};
    for (uint8_t c = 0; c < kStorageCategoryCount; ++c) {
        catTotals[c].categoryIndex = c;
        catTotals[c].id = CategoryId(c);
        catTotals[c].label = CategoryLabel(c);
    }

    constexpr size_t kMaxLargestFiles = 500;
    constexpr size_t kMaxLargestFolders = 200;
    constexpr size_t kMaxRecentLargeFiles = 200;
    constexpr uint64_t kRecentLargeMinBytes = 10ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kThirtyDaysFileTime = 30ULL * 24ULL * 60ULL * 60ULL * 10'000'000ULL;

    const uint64_t nowFt = CurrentUtcFileTime();
    const uint64_t recentCutoffFt = nowFt > kThirtyDaysFileTime ? (nowFt - kThirtyDaysFileTime) : 0ULL;

    std::vector<RankedNode> fileHeapBuf;
    fileHeapBuf.reserve(kMaxLargestFiles + 1);
    std::priority_queue<RankedNode, std::vector<RankedNode>, MinHeapCompare> largestFileHeap(
        MinHeapCompare{}, std::move(fileHeapBuf));

    std::vector<RankedNode> folderHeapBuf;
    folderHeapBuf.reserve(kMaxLargestFolders + 1);
    std::priority_queue<RankedNode, std::vector<RankedNode>, MinHeapCompare> largestFolderHeap(
        MinHeapCompare{}, std::move(folderHeapBuf));

    std::vector<RankedNode> recentHeapBuf;
    recentHeapBuf.reserve(kMaxRecentLargeFiles + 1);
    std::priority_queue<RankedNode, std::vector<RankedNode>, MinHeapCompare> recentLargeHeap(
        MinHeapCompare{}, std::move(recentHeapBuf));

    uint64_t fileMinPrimary = 0;
    uint64_t folderMinPrimary = 0;
    uint64_t recentMinPrimary = 0;

    for (uint32_t idx = 0; idx < static_cast<uint32_t>(nodeCount); ++idx) {
        const StorageNode& n = nodesData[idx];
        const uint64_t alloc = n.IsAllocatedKnown() ? n.allocatedBytes : n.logicalBytes;
        const uint64_t metric = useAllocatedForOrder ? alloc : n.logicalBytes;

        if (n.IsDir()) {
            if (idx != 0 && (metric > 0 || n.logicalBytes > 0) &&
                (largestFolderHeap.size() < kMaxLargestFolders || metric >= folderMinPrimary)) {
                PushTopK(largestFolderHeap, kMaxLargestFolders, RankedNode{metric, n.logicalBytes, idx});
                if (largestFolderHeap.size() == kMaxLargestFolders) {
                    folderMinPrimary = largestFolderHeap.top().primaryBytes;
                }
            }
            continue;
        }

        const uint8_t cat = n.categoryIndex < kStorageCategoryCount ? n.categoryIndex : kStorageCategoryOther;
        CategorySummary& cs = catTotals[cat];
        cs.logicalBytes += n.logicalBytes;
        cs.allocatedBytes += alloc;
        cs.fileCount += 1u;

        if (n.extId >= extTotals.size()) {
            const size_t oldSize = extTotals.size();
            extTotals.resize(static_cast<size_t>(n.extId) + 1u);
            for (size_t i = oldSize; i < extTotals.size(); ++i) {
                extTotals[i].extId = static_cast<uint16_t>(i);
            }
        }
        ExtensionSummary& es = extTotals[n.extId];
        if (es.fileCount == 0) {
            es.categoryIndex = cat;
        }
        es.logicalBytes += n.logicalBytes;
        es.allocatedBytes += alloc;
        es.fileCount += 1u;

        if (metric > 0 || n.logicalBytes > 0) {
            if (largestFileHeap.size() < kMaxLargestFiles || metric >= fileMinPrimary) {
                PushTopK(largestFileHeap, kMaxLargestFiles, RankedNode{metric, n.logicalBytes, idx});
                if (largestFileHeap.size() == kMaxLargestFiles) {
                    fileMinPrimary = largestFileHeap.top().primaryBytes;
                }
            }
            if (metric >= kRecentLargeMinBytes && n.modifiedTime >= recentCutoffFt &&
                (recentLargeHeap.size() < kMaxRecentLargeFiles || metric >= recentMinPrimary)) {
                PushTopK(recentLargeHeap, kMaxRecentLargeFiles, RankedNode{metric, n.logicalBytes, idx});
                if (recentLargeHeap.size() == kMaxRecentLargeFiles) {
                    recentMinPrimary = recentLargeHeap.top().primaryBytes;
                }
            }
        }
    }

    extensionBreakdown.reserve(extTotals.size());
    for (const ExtensionSummary& es : extTotals) {
        if (es.fileCount > 0) {
            extensionBreakdown.push_back(es);
        }
    }
    std::sort(extensionBreakdown.begin(), extensionBreakdown.end(),
              [useAllocatedForOrder](const ExtensionSummary& a, const ExtensionSummary& b) noexcept {
                  const uint64_t ma = useAllocatedForOrder ? a.allocatedBytes : a.logicalBytes;
                  const uint64_t mb = useAllocatedForOrder ? b.allocatedBytes : b.logicalBytes;
                  if (ma != mb) return ma > mb;
                  if (a.logicalBytes != b.logicalBytes) return a.logicalBytes > b.logicalBytes;
                  return a.fileCount > b.fileCount;
              });

    categoryBreakdown.reserve(kStorageCategoryCount);
    for (CategorySummary& cs : catTotals) {
        if (cs.fileCount > 0) {
            categoryBreakdown.push_back(std::move(cs));
        }
    }
    std::sort(categoryBreakdown.begin(), categoryBreakdown.end(),
              [useAllocatedForOrder](const CategorySummary& a, const CategorySummary& b) noexcept {
                  const uint64_t ma = useAllocatedForOrder ? a.allocatedBytes : a.logicalBytes;
                  const uint64_t mb = useAllocatedForOrder ? b.allocatedBytes : b.logicalBytes;
                  if (ma != mb) return ma > mb;
                  if (a.logicalBytes != b.logicalBytes) return a.logicalBytes > b.logicalBytes;
                  return a.fileCount > b.fileCount;
              });

    topLargestFiles = DrainTopKDescending(largestFileHeap);
    topLargestFolders = DrainTopKDescending(largestFolderHeap);
    recentLargeFiles = DrainTopKDescending(recentLargeHeap);
}

} // namespace ffui
