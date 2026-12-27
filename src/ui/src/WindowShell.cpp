#include "WindowShell.h"

#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <windowsx.h>
#include <winreg.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <filesystem>
#include <limits>
#include <memory>
#include <queue>
#include <unordered_set>
#include <utility>

#include "BatchRenameDialog.h"
#include "ConflictDialog.h"
#include "EngineStatusPolicy.h"
#include "ExtendedPath.h"
#include "OwnedMessageDrain.h"
#include "QuickActions.h"
#include "RecentFolders.h"
#include "ShellContextMenu.h"
#include "ShutdownDiagnostics.h"
#include "Util.h"
#include "ffprotocol/Diagnostics.h"
#include "ffprotocol/WindowsPath.h"
#include "ffsearch/Query.h"
#include "ffsearch/Search.h"
#include "ffui/DisplayPath.h"
#include "ffui/GuiShowCommand.h"
#include "ffui/SnapshotPathLookup.h"

#pragma comment(lib, "shlwapi.lib")

namespace ffui {
namespace {

constexpr wchar_t kWindowClassName[] = L"FastFilesMainWindow";

// Private shell-owned WM_APP messages (non-overlapping with FileOperations,
// IconCache, ThumbnailCache, QuickLookWindow, GalleryView, SettingsDialog).
constexpr UINT WM_APP_SNAPSHOT_UPDATED     = WM_APP + 80;
constexpr UINT WM_APP_ENGINE_STATUS        = WM_APP + 81;
constexpr UINT WM_APP_DIRECTORY_ERROR      = WM_APP + 82;
constexpr UINT WM_APP_FOLDER_AGGREGATE     = WM_APP + 83;
constexpr UINT WM_APP_PREVIEW_READY        = WM_APP + 84;
constexpr UINT WM_APP_LOCAL_FOLDER_READY   = WM_APP + 85;
constexpr UINT WM_APP_INDEXED_SEARCH_RESULT = WM_APP + 86;
constexpr UINT WM_APP_LOCAL_SEARCH_RESULT  = WM_APP + 87;
constexpr UINT WM_APP_STORAGE_PROGRESS     = WM_APP + 88;
constexpr UINT WM_APP_ARCHIVE_DONE         = WM_APP + 89;
constexpr UINT WM_APP_DRIVES_READY         = WM_APP + 90;
constexpr UINT WM_APP_STORAGE_SNAPSHOT_READY = WM_APP + 91;

// Timers
constexpr UINT_PTR kTimerSearchDebounce    = 1001;
constexpr UINT_PTR kTimerStatusNoticeClear = 1002;
constexpr UINT_PTR kTimerMarqueeScroll     = 1003;
constexpr UINT_PTR kTimerTypeAheadClear    = 1004;
constexpr UINT_PTR kTimerTreemapRebake     = 1005;

constexpr UINT kSearchDebounceMs           = 25;
constexpr UINT kStatusNoticeDurationMs     = 4000;
constexpr UINT kMarqueeScrollIntervalMs    = 16;
constexpr UINT kTypeAheadCheckIntervalMs   = 400;
constexpr UINT kTreemapRebakeDelayMs       = 65;

constexpr size_t kMaxClosedTabs            = 20;
constexpr size_t kMaxFolderAggregateBatch  = 64;
constexpr size_t kMaxStorageTreeCacheEntries = 6;
constexpr uint64_t kLocalSearchCacheTtlMs  = 60000;
constexpr uint32_t kMaxSearchResults       = 1000;
constexpr size_t kLocalFallbackMaxVisited  = 15000;
constexpr uint64_t kLocalFallbackBudgetMs  = 350;
constexpr float kSplitDividerDip           = 4.0f;

struct LocalFolderPayload {
    int paneIndex = 0;
    uint64_t generation = 0;
    std::wstring path;
    bool preserveSelection = false;
    std::wstring selectName;
    std::optional<ffprotocol::SnapshotDirectory> directory;
};

struct IndexedSearchPayload {
    uint64_t generation = 0;
    ffprotocol::IndexedSearchResponse response;
};

struct LocalSearchPayload {
    uint64_t generation = 0;
    std::vector<ffsearch::SearchResult> results;
    bool truncated = false;
    double elapsedMs = 0.0;
};

struct StorageProgressPayload {
    uint64_t generation = 0;
    uint64_t filesScanned = 0;
    uint64_t foldersScanned = 0;
    uint64_t totalBytes = 0;
    std::shared_ptr<const StorageTree> snapshot;
};

struct StorageSnapshotReadyPayload {
    uint64_t generation = 0;
    std::wstring scopePath;
    ffprotocol::StorageSnapshotStatus status = ffprotocol::StorageSnapshotStatus::Failed;
    std::shared_ptr<const StorageTree> tree;
};

struct PreviewReadyPayload {
    uint64_t requestId = 0;
    PreviewResult result;
};

struct DirectoryErrorMsgPayload {
    std::wstring path;
    ffprotocol::DirectoryErrorReason reason = ffprotocol::DirectoryErrorReason::AccessDenied;
};

struct DrivesReadyPayload {
    std::vector<DriveMetadata> drives;
};

std::wstring LowerWide(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t ch : text) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

std::wstring UpperWide(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t ch : text) {
        out.push_back(static_cast<wchar_t>(std::towupper(ch)));
    }
    return out;
}

std::wstring ExtractExtensionLower(std::wstring_view name) {
    const size_t dot = name.rfind(L'.');
    if (dot == std::wstring_view::npos || dot == 0 || dot + 1 >= name.size()) {
        return {};
    }
    return LowerWide(name.substr(dot));
}

std::wstring DescribeTypeLabel(bool isDirectory, const std::wstring& extLower) {
    if (isDirectory) return L"File folder";
    if (extLower.empty()) return L"File";
    if (extLower == L".txt") return L"Text Document";
    if (extLower == L".md") return L"Markdown Document";
    if (extLower == L".pdf") return L"PDF Document";
    if (extLower == L".doc" || extLower == L".docx") return L"Word Document";
    if (extLower == L".xls" || extLower == L".xlsx") return L"Excel Worksheet";
    if (extLower == L".ppt" || extLower == L".pptx") return L"PowerPoint Presentation";
    if (extLower == L".png") return L"PNG Image";
    if (extLower == L".jpg" || extLower == L".jpeg") return L"JPEG Image";
    if (extLower == L".webp") return L"WebP Image";
    if (extLower == L".gif") return L"GIF Image";
    if (extLower == L".svg") return L"SVG Image";
    if (extLower == L".mp4" || extLower == L".mkv" || extLower == L".mov" || extLower == L".avi") {
        return L"Video File";
    }
    if (extLower == L".mp3" || extLower == L".wav" || extLower == L".flac" || extLower == L".ogg") {
        return L"Audio File";
    }
    if (extLower == L".zip") return L"Compressed (zipped) Folder";
    if (extLower == L".7z" || extLower == L".rar" || extLower == L".tar" || extLower == L".gz") {
        return L"Archive File";
    }
    if (extLower == L".exe") return L"Application";
    if (extLower == L".dll") return L"Application extension";
    if (extLower == L".lnk") return L"Shortcut";
    if (extLower == L".json") return L"JSON File";
    if (extLower == L".xml") return L"XML File";
    if (extLower == L".html" || extLower == L".htm") return L"HTML Document";
    if (extLower == L".cpp" || extLower == L".cc" || extLower == L".cxx") return L"C++ Source";
    if (extLower == L".h" || extLower == L".hpp") return L"C/C++ Header";
    if (extLower == L".py") return L"Python Source";
    if (extLower == L".js" || extLower == L".ts") return L"Script File";
    if (extLower == L".ps1") return L"Windows PowerShell Script";
    if (extLower == L".bat" || extLower == L".cmd") return L"Windows Batch File";

    std::wstring upperExt = UpperWide(extLower.substr(1));
    return upperExt + L" File";
}

std::wstring FormatDisplayName(const std::wstring& rawName, bool isDirectory,
                               const std::wstring& extLower, bool showExtensions) {
    if (showExtensions || isDirectory || extLower.empty()) return rawName;
    if (rawName.size() > extLower.size()) {
        return rawName.substr(0, rawName.size() - extLower.size());
    }
    return rawName;
}

std::wstring NormalizeFolderPath(std::wstring path) {
    if (path.empty()) return path;
    std::replace(path.begin(), path.end(), L'/', L'\\');
    path = StripDisplayPathPrefix(std::move(path));
    if (path.size() == 2 && std::iswalpha(path[0]) && path[1] == L':') {
        path.push_back(L'\\');
        return path;
    }
    while (path.size() > 3 && path.back() == L'\\') {
        path.pop_back();
    }
    return path;
}

std::wstring ParentDirectoryOf(const std::wstring& path) {
    if (path.empty()) return {};
    const std::wstring norm = NormalizeFolderPath(path);
    if (norm.size() <= 3 && norm.size() >= 2 && norm[1] == L':') {
        return {};
    }
    const size_t sep = norm.find_last_of(L'\\');
    if (sep == std::wstring::npos) return {};
    if (sep == 2 && norm[1] == L':') {
        return norm.substr(0, 3);
    }
    if (sep == 0) return {};
    return norm.substr(0, sep);
}

std::wstring FileNameOf(const std::wstring& path) {
    if (path.empty()) return {};
    const std::wstring norm = NormalizeFolderPath(path);
    if (norm.size() <= 3 && norm.size() >= 2 && norm[1] == L':') {
        return norm;
    }
    const size_t sep = norm.find_last_of(L'\\');
    if (sep == std::wstring::npos || sep + 1 >= norm.size()) return norm;
    return norm.substr(sep + 1);
}

bool PathExistsOnDisk(const std::wstring& path) {
    if (path.empty()) return false;
    return GetFileAttributesW(ExtendedLengthPath(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool IsDirectoryOnDisk(const std::wstring& path) {
    if (path.empty()) return false;
    const DWORD attrs = GetFileAttributesW(ExtendedLengthPath(path).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::wstring ReadEnvVarString(const wchar_t* name) {
    if (!name || name[0] == L'\0') return {};
    const DWORD len = GetEnvironmentVariableW(name, nullptr, 0);
    if (len <= 1) return {};
    std::wstring buf(len, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, buf.data(), len);
    if (written == 0 || written >= len) return {};
    buf.resize(written);
    return buf;
}

std::wstring GetKnownFolderPathSafe(REFKNOWNFOLDERID folderId) {
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(folderId, KF_FLAG_DEFAULT, nullptr, &raw)) || raw == nullptr) {
        return {};
    }
    std::wstring result(raw);
    CoTaskMemFree(raw);
    return NormalizeFolderPath(std::move(result));
}

std::wstring DefaultSystemDriveRoot() {
    wchar_t winDir[MAX_PATH]{};
    const UINT n = GetWindowsDirectoryW(winDir, static_cast<UINT>(std::size(winDir)));
    if (n >= 2 && winDir[1] == L':') {
        return std::wstring{static_cast<wchar_t>(std::towupper(winDir[0])), L':', L'\\'};
    }
    return L"C:\\";
}

uint64_t FileTimeToU64(const FILETIME& ft) noexcept {
    ULARGE_INTEGER ui{};
    ui.LowPart = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    return ui.QuadPart;
}

std::wstring PickUniqueNameInFolder(const std::wstring& dir, const std::wstring& stem,
                                    const std::wstring& ext) {
    std::wstring candidate = stem + ext;
    if (!PathExistsOnDisk(JoinPath(dir, candidate))) {
        return candidate;
    }
    for (int i = 2; i < 10000; ++i) {
        candidate = stem + L" (" + std::to_wstring(i) + L")" + ext;
        if (!PathExistsOnDisk(JoinPath(dir, candidate))) {
            return candidate;
        }
    }
    return stem + L" (new)" + ext;
}

ExplorerFileItem SnapshotEntryToExplorerItem(const std::wstring& folderPath,
                                             const ffprotocol::SnapshotDirectoryEntry& entry,
                                             bool showExtensions) {
    ExplorerFileItem item{};
    item.isDirectory = entry.isDirectory;
    item.extension = item.isDirectory ? std::wstring{} : ExtractExtensionLower(entry.name);
    item.name = FormatDisplayName(entry.name, item.isDirectory, item.extension, showExtensions);
    item.parentPath = folderPath;
    item.fullPath = JoinPath(folderPath, entry.name);
    item.typeLabel = DescribeTypeLabel(item.isDirectory, item.extension);
    item.sizeBytes = entry.sizeBytes;
    item.allocatedSizeBytes = entry.allocatedSizeBytes;
    item.allocatedSizeKnown = entry.allocatedSizeKnown;
    item.modifiedTime = entry.lastModifiedTime;
    item.createdTime = entry.creationTime;
    item.attributes = entry.attributes;
    item.isCloudPlaceholder = IsCloudPlaceholderAttributes(entry.attributes);
    item.isHidden = (entry.attributes & FILE_ATTRIBUTE_HIDDEN) != 0;
    item.persistentIndexed = (entry.volumeRowId != 0);
    item.volumeRowId = entry.volumeRowId;
    item.frn = entry.fileIdLow;
    item.parentFrn = entry.parentIdLow;
    return item;
}

ExplorerFileItem IndexedCandidateToExplorerItem(const ffprotocol::IndexedSearchCandidate& cand,
                                                const std::wstring& primaryTerm,
                                                bool showExtensions) {
    ExplorerFileItem item{};
    item.isDirectory = cand.isDirectory;
    item.extension = item.isDirectory ? std::wstring{} : ExtractExtensionLower(cand.name);
    item.name = FormatDisplayName(cand.name, item.isDirectory, item.extension, showExtensions);
    item.parentPath = NormalizeFolderPath(cand.folder);
    item.fullPath = JoinPath(item.parentPath, cand.name);
    item.typeLabel = DescribeTypeLabel(item.isDirectory, item.extension);
    item.sizeBytes = cand.sizeBytes;
    item.allocatedSizeBytes = cand.allocatedSizeBytes;
    item.allocatedSizeKnown = cand.allocatedSizeKnown;
    item.modifiedTime = cand.modifiedTime;
    item.createdTime = cand.createdTime;
    item.persistentIndexed = cand.persistentIndexed;
    item.volumeRowId = cand.volumeId;
    item.frn = cand.id;
    item.parentFrn = cand.parentId;
    if (!primaryTerm.empty()) {
        ffsearch::Candidate c{};
        c.name = cand.name;
        c.folder = item.parentPath;
        item.matchTier = ffsearch::ClassifyMatch(c, primaryTerm);
    }
    return item;
}

ExplorerFileItem SearchResultToExplorerItem(const ffsearch::SearchResult& res,
                                            bool showExtensions) {
    ExplorerFileItem item{};
    item.isDirectory = res.candidate.isDirectory;
    item.extension = item.isDirectory ? std::wstring{} : ExtractExtensionLower(res.candidate.name);
    item.name = FormatDisplayName(res.candidate.name, item.isDirectory, item.extension, showExtensions);
    item.parentPath = NormalizeFolderPath(res.candidate.folder);
    item.fullPath = JoinPath(item.parentPath, res.candidate.name);
    item.typeLabel = DescribeTypeLabel(item.isDirectory, item.extension);
    item.sizeBytes = res.candidate.sizeBytes;
    item.allocatedSizeBytes = res.candidate.allocatedSizeBytes;
    item.allocatedSizeKnown = res.candidate.allocatedSizeKnown;
    item.modifiedTime = res.candidate.modifiedTime;
    item.createdTime = res.candidate.createdTime;
    item.persistentIndexed = res.candidate.persistentIndexed;
    item.volumeRowId = res.candidate.volumeId;
    item.frn = res.candidate.id;
    item.parentFrn = res.candidate.parentId;
    item.matchTier = res.tier;
    return item;
}

bool IsPathUnderPrefix(const std::wstring& path, const std::wstring& prefix) {
    if (prefix.empty()) return true;
    const std::wstring normPath = NormalizeFolderPath(path);
    const std::wstring normPrefix = NormalizeFolderPath(prefix);
    if (normPath.size() < normPrefix.size()) return false;
    if (_wcsnicmp(normPath.c_str(), normPrefix.c_str(), normPrefix.size()) != 0) return false;
    if (normPath.size() == normPrefix.size()) return true;
    if (normPrefix.back() == L'\\') return true;
    return normPath[normPrefix.size()] == L'\\';
}

bool HasVisibleMonitorIntersection(const RECT& r) {
    return MonitorFromRect(&r, MONITOR_DEFAULTTONULL) != nullptr;
}

// Cloud-placeholder-safe bounded BFS used only when FastFilesEngine is offline
// or lacks persistent coverage for the requested search scope. Never opens file
// content and skips reparse-point directories to prevent loops/hydration.
void CollectLocalSearchCandidates(std::stop_token stopToken,
                                  const std::vector<std::wstring>& roots,
                                  const std::shared_ptr<const SnapshotReadResult>& snapshot,
                                  const std::wstring& scopeFilterPath,
                                  std::vector<ffsearch::Candidate>& outCandidates) {
    std::unordered_set<std::wstring> seen;
    seen.reserve(2048);

    auto tryAdd = [&](ffsearch::Candidate&& c) {
        std::wstring key = LowerWide(JoinPath(c.folder, c.name));
        if (seen.insert(std::move(key)).second) {
            outCandidates.push_back(std::move(c));
        }
    };

    // 1. Seed instantaneously from cached engine snapshot directories.
    if (snapshot) {
        for (const auto& [dirPath, dir] : snapshot->directories) {
            if (stopToken.stop_requested()) return;
            if (dir.status != ffprotocol::DirectoryEnumerationStatus::Success) continue;
            if (!scopeFilterPath.empty() && !IsPathUnderPrefix(dirPath, scopeFilterPath)) continue;
            const std::wstring normDir = NormalizeFolderPath(dirPath);
            for (const auto& entry : dir.entries) {
                ffsearch::Candidate c{};
                c.name = entry.name;
                c.folder = normDir;
                c.sizeBytes = entry.sizeBytes;
                c.allocatedSizeBytes = entry.allocatedSizeBytes;
                c.allocatedSizeKnown = entry.allocatedSizeKnown;
                c.modifiedTime = entry.lastModifiedTime;
                c.createdTime = entry.creationTime;
                c.isDirectory = entry.isDirectory;
                c.volumeId = entry.volumeRowId;
                c.id = entry.fileIdLow;
                c.parentId = entry.parentIdLow;
                c.persistentIndexed = (entry.volumeRowId != 0);
                tryAdd(std::move(c));
                if (outCandidates.size() >= kLocalFallbackMaxVisited) return;
            }
        }
    }

    // 2. Bounded cloud-safe local BFS walk.
    const uint64_t deadlineMs = GetTickCount64() + kLocalFallbackBudgetMs;
    std::queue<std::pair<std::wstring, int>> dirQueue;
    std::unordered_set<std::wstring> visitedDirs;
    for (const auto& r : roots) {
        const std::wstring norm = NormalizeFolderPath(r);
        if (norm.empty()) continue;
        if (visitedDirs.insert(LowerWide(norm)).second) {
            dirQueue.emplace(norm, 0);
        }
    }

    constexpr int kMaxDepth = 10;
    size_t visitedCount = 0;

    while (!dirQueue.empty() && !stopToken.stop_requested()) {
        if ((visitedCount & 127u) == 0u && GetTickCount64() >= deadlineMs) {
            break;
        }
        auto [currentDir, depth] = std::move(dirQueue.front());
        dirQueue.pop();

        const std::wstring pattern = ExtendedLengthPath(JoinPath(currentDir, L"*"));
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd,
                                        FindExSearchNameMatch, nullptr,
                                        FIND_FIRST_EX_LARGE_FETCH);
        if (hFind == INVALID_HANDLE_VALUE) {
            continue;
        }

        do {
            if (stopToken.stop_requested()) break;
            if (fd.cFileName[0] == L'.' &&
                (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
                continue;
            }
            const bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            const bool isReparse = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

            ffsearch::Candidate c{};
            c.name = fd.cFileName;
            c.folder = currentDir;
            c.isDirectory = isDir;
            c.sizeBytes = isDir ? 0ULL : ((static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow);
            c.modifiedTime = FileTimeToU64(fd.ftLastWriteTime);
            c.createdTime = FileTimeToU64(fd.ftCreationTime);
            c.persistentIndexed = false;
            tryAdd(std::move(c));

            ++visitedCount;
            if (visitedCount >= kLocalFallbackMaxVisited) break;

            if (isDir && !isReparse && depth < kMaxDepth) {
                // Skip noisy system/VCS folders when doing broad user-profile fallback.
                const std::wstring lowerName = LowerWide(fd.cFileName);
                if (lowerName != L"$recycle.bin" && lowerName != L"system volume information" &&
                    lowerName != L"node_modules" && lowerName != L".git") {
                    std::wstring childDir = JoinPath(currentDir, fd.cFileName);
                    if (visitedDirs.insert(LowerWide(childDir)).second) {
                        dirQueue.emplace(std::move(childDir), depth + 1);
                    }
                }
            }
        } while (FindNextFileW(hFind, &fd) != FALSE);

        FindClose(hFind);
        if (visitedCount >= kLocalFallbackMaxVisited) break;
    }
}

std::shared_ptr<StorageTree> BuildStorageTreeFromSnapshot(
    const ffprotocol::StorageSnapshotPayload& payload,
    bool useAllocatedForOrder,
    uint64_t elapsedMs) {
    if (payload.nodes.empty()) {
        return nullptr;
    }

    auto tree = std::make_shared<StorageTree>();
    tree->rootPath = NormalizeFolderPath(payload.rootPath);
    tree->extensions.emplace_back(); // id 0 = none / folder
    tree->namePool = payload.namePool;

    const uint32_t nodeCount = static_cast<uint32_t>(payload.nodes.size());

    // Build CSR adjacency lists in O(N) so every directory's children are emitted
    // as a strictly contiguous slice [firstChildIdx, firstChildIdx + childCount),
    // matching StorageTree::FinalizeRollups()'s exact invariant.
    std::vector<uint32_t> childCounts(nodeCount, 0);
    for (uint32_t i = 1; i < nodeCount; ++i) {
        const uint32_t parent = payload.nodes[i].parentIdx;
        if (parent < nodeCount && parent != i) {
            ++childCounts[parent];
        }
    }
    std::vector<uint32_t> childOffsets(static_cast<size_t>(nodeCount) + 1u, 0);
    for (uint32_t i = 0; i < nodeCount; ++i) {
        childOffsets[static_cast<size_t>(i) + 1u] = childOffsets[i] + childCounts[i];
    }
    std::vector<uint32_t> childrenFlat(childOffsets[nodeCount]);
    std::vector<uint32_t> writeCursor = childOffsets;
    for (uint32_t i = 1; i < nodeCount; ++i) {
        const uint32_t parent = payload.nodes[i].parentIdx;
        if (parent < nodeCount && parent != i) {
            childrenFlat[writeCursor[parent]++] = i;
        }
    }

    std::unordered_map<std::wstring, uint16_t> extIntern;
    extIntern.reserve(256);
    auto internExt = [&tree, &extIntern](std::wstring_view fileName, uint8_t& outCat) -> uint16_t {
        std::wstring lowerExt = StorageTree::ExtractLowerExtension(fileName);
        if (lowerExt.empty()) {
            outCat = kStorageCategoryOther;
            return 0;
        }
        outCat = StorageTree::ClassifyExtension(lowerExt);
        const auto it = extIntern.find(lowerExt);
        if (it != extIntern.end()) {
            return it->second;
        }
        if (tree->extensions.size() >= static_cast<size_t>((std::numeric_limits<uint16_t>::max)())) {
            return 0;
        }
        const uint16_t id = static_cast<uint16_t>(tree->extensions.size());
        tree->extensions.push_back(lowerExt);
        extIntern.emplace(std::move(lowerExt), id);
        return id;
    };

    auto mapFlags = [](uint8_t wireFlags) noexcept -> uint8_t {
        uint8_t f = 0;
        if ((wireFlags & ffprotocol::kStorageSnapFlagDir) != 0) f |= kStorageFlagDir;
        if ((wireFlags & ffprotocol::kStorageSnapFlagCloudPlaceholder) != 0) f |= kStorageFlagCloudPlaceholder;
        if ((wireFlags & ffprotocol::kStorageSnapFlagAllocatedKnown) != 0) f |= kStorageFlagAllocatedKnown;
        if ((wireFlags & ffprotocol::kStorageSnapFlagPartial) != 0) f |= kStorageFlagPartial;
        if ((wireFlags & ffprotocol::kStorageSnapFlagSparseOrCompressed) != 0) f |= kStorageFlagSparseOrCompressed;
        return f;
    };

    auto makeNode = [&](uint32_t srcIdx, uint32_t dstParentIdx) -> StorageNode {
        const ffprotocol::StorageSnapshotNodeWire& w = payload.nodes[srcIdx];
        StorageNode node{};
        node.parentIdx = dstParentIdx;
        node.nameOffset = w.nameOffset;
        node.nameLen = w.nameLen;
        node.flags = mapFlags(w.flags);
        if (srcIdx == 0) {
            node.flags |= kStorageFlagDir;
            if (node.nameLen == 0) {
                const std::wstring rootLabel = FileNameOf(tree->rootPath);
                tree->AppendName(rootLabel, node.nameOffset, node.nameLen);
            }
        }
        node.logicalBytes = w.logicalBytes;
        node.allocatedBytes = w.allocatedBytes;
        node.modifiedTime = w.modifiedTime;

        if (!node.IsDir() && node.nameLen > 0 &&
            static_cast<size_t>(node.nameOffset) <= tree->namePool.size() &&
            static_cast<size_t>(node.nameLen) <= tree->namePool.size() - static_cast<size_t>(node.nameOffset)) {
            const std::wstring_view nameView(tree->namePool.data() + node.nameOffset, node.nameLen);
            node.extId = internExt(nameView, node.categoryIndex);
        }
        return node;
    };

    std::vector<uint8_t> visited(nodeCount, 0);
    tree->nodes.reserve(nodeCount);
    visited[0] = 1;
    tree->nodes.push_back(makeNode(0u, UINT32_MAX));

    struct PendingDir {
        uint32_t dstIdx;
        uint32_t srcIdx;
    };
    std::vector<PendingDir> queue;
    queue.reserve(static_cast<size_t>(nodeCount / 4u) + 16u);
    queue.push_back(PendingDir{0u, 0u});

    for (size_t cursor = 0; cursor < queue.size(); ++cursor) {
        const PendingDir cur = queue[cursor];
        const uint32_t begin = childOffsets[cur.srcIdx];
        const uint32_t end = childOffsets[static_cast<size_t>(cur.srcIdx) + 1u];
        if (begin >= end) {
            continue;
        }

        const uint32_t firstDstChild = static_cast<uint32_t>(tree->nodes.size());
        uint32_t emitted = 0;
        for (uint32_t k = begin; k < end; ++k) {
            const uint32_t childSrc = childrenFlat[k];
            if (childSrc >= nodeCount || visited[childSrc] != 0) {
                continue;
            }
            visited[childSrc] = 1;
            const uint32_t childDst = static_cast<uint32_t>(tree->nodes.size());
            StorageNode childNode = makeNode(childSrc, cur.dstIdx);
            const bool isDir = childNode.IsDir();
            tree->nodes.push_back(childNode);
            ++emitted;
            if (isDir && childOffsets[childSrc] < childOffsets[static_cast<size_t>(childSrc) + 1u]) {
                queue.push_back(PendingDir{childDst, childSrc});
            }
        }
        if (emitted > 0) {
            tree->nodes[cur.dstIdx].firstChildIdx = firstDstChild;
            tree->nodes[cur.dstIdx].childCount = emitted;
        }
    }

    tree->isPartial = payload.isPartial;
    tree->scanComplete = true;
    tree->scanElapsedMs = elapsedMs;
    tree->FinalizeRollups(useAllocatedForOrder);
    return tree;
}

} // namespace

// ============================================================================
// Construction, Destruction, Initialization & Message Loop
// ============================================================================

WindowShell::WindowShell()
    : previewController_([this](uint64_t requestId, PreviewResult result) {
          const HWND target = hwnd_.load(std::memory_order_acquire);
          if (!target) return;
          auto* payload = new PreviewReadyPayload{requestId, std::move(result)};
          if (!PostMessageW(target, WM_APP_PREVIEW_READY, 0, reinterpret_cast<LPARAM>(payload))) {
              delete payload;
          }
      }) {}

WindowShell::~WindowShell() {
    ShutdownAll();
}

bool WindowShell::Initialize(HINSTANCE instance, int showCommand) {
    instance_ = instance;
    settings_ = ffprotocol::LoadSettings(/*preserveCorruptFile=*/true);
    compactMode_ = (settings_.density == ffprotocol::DensityPreference::Compact);

    // Resolve initial dark/light theme before window creation.
    if (settings_.theme == ffprotocol::ThemePreference::Dark) {
        darkTheme_ = true;
    } else if (settings_.theme == ffprotocol::ThemePreference::Light) {
        darkTheme_ = false;
    } else {
        darkTheme_ = IsSystemDark();
    }
    gUiDarkTheme = darkTheme_;
    theme_ = GetUiTheme(darkTheme_);
    EnableNativeDarkPopupMenus(darkTheme_);

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES | ICC_LISTVIEW_CLASSES | ICC_TAB_CLASSES | ICC_TREEVIEW_CLASSES;
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = WndProcThunk;
    wc.hInstance = instance;
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(101));
    wc.hIconSm = LoadIconW(instance, MAKEINTRESOURCEW(101));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr; // DirectComposition swap chain owns all pixels
    wc.lpszClassName = kWindowClassName;
    if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    // Restore persisted window geometry or center 1340x840 DIP on primary work area.
    const float sysDpiScale = UiDpiScale();
    int winX = CW_USEDEFAULT;
    int winY = CW_USEDEFAULT;
    int winW = static_cast<int>(1340.0f * sysDpiScale + 0.5f);
    int winH = static_cast<int>(840.0f * sysDpiScale + 0.5f);
    bool startMaximized = false;

    const auto& ws = navigationWorkspace_.State();
    sidebarVisible_ = !ws.sidebarCollapsed;
    if (ws.hasWindowRect && ws.windowWidth >= 640 && ws.windowHeight >= 480) {
        RECT candidate{ws.windowLeft, ws.windowTop,
                       ws.windowLeft + ws.windowWidth, ws.windowTop + ws.windowHeight};
        if (HasVisibleMonitorIntersection(candidate)) {
            winX = ws.windowLeft;
            winY = ws.windowTop;
            winW = ws.windowWidth;
            winH = ws.windowHeight;
            startMaximized = ws.windowMaximized;
        }
    }
    if (winX == CW_USEDEFAULT) {
        RECT workArea{};
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0)) {
            const int workW = workArea.right - workArea.left;
            const int workH = workArea.bottom - workArea.top;
            winW = (std::min)(winW, workW - 40);
            winH = (std::min)(winH, workH - 40);
            winX = workArea.left + (workW - winW) / 2;
            winY = workArea.top + (workH - winH) / 2;
        }
    }

    // Do NOT use WS_EX_NOREDIRECTIONBITMAP: DCompositionCreateTargetForHwnd(..., FALSE)
    // composites Direct2D over Mica Alt while keeping native child EDIT controls
    // (searchEdit_, addressEdit_, inline F2 rename) fully visible and interactive.
    HWND created = CreateWindowExW(
        0,
        kWindowClassName,
        L"FastFiles",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        winX, winY, winW, winH,
        nullptr, nullptr, instance, this);
    if (!created) {
        return false;
    }
    hwnd_.store(created, std::memory_order_release);

    // Apply authentic Windows 11 Mica Alt custom-frame backdrop.
    micaActive_ = ApplyMicaAltBackdrop(created, darkTheme_);
    renderer_.SetMicaActive(micaActive_);
    if (!renderer_.Initialize(created)) {
        DestroyWindow(created);
        return false;
    }

    iconCache_ = std::make_unique<IconCache>(created);
    thumbnailCache_ = std::make_unique<ThumbnailCache>(created);

    // Initialize child chrome, views, commands, palette, settings, and OLE drag-drop.
    chrome_.Initialize(created);
    chrome_.ApplyTheme(darkTheme_);
    primaryFileList_.AttachParentHwnd(created);
    secondaryFileList_.AttachParentHwnd(created);
    primaryFileList_.SetCompactMode(compactMode_);
    secondaryFileList_.SetCompactMode(compactMode_);
    galleryView_.SetNotifyHwnd(created);
    diskMapView_.SetOwnerHwnd(created);
    storageAnalysisView_.SetOwnerHwnd(created);

    WireSubcomponentCallbacks();
    InitializeCommands();

    settingsDialog_.Initialize(
        created, &settings_, &commandRegistry_, &shortcuts_, &navigationWorkspace_,
        [this]() { SaveAndApplySettings(); });
    settingsDialog_.SetEngineClient(&engineClient_);
    settingsDialog_.SetDarkTheme(darkTheme_);

    commandPalette_.Initialize(
        created, &commandRegistry_, &shortcuts_,
        [this](const std::wstring& commandId) { InvokeCommand(commandId); });
    commandPalette_.SetDarkTheme(darkTheme_);

    // Register OLE Drop Target.
    if (SUCCEEDED(CreateFileDropTarget(
            [this](POINTL pt) { return ResolveDropDestination(pt); },
            [this](std::vector<std::wstring> paths, DWORD effect, std::wstring dest) {
                dragDropHandledInWindow_ = true;
                if (dest.empty() || paths.empty()) return;
                if (effect == DROPEFFECT_LINK) {
                    auto linkPlan = BuildLinkPlan(paths, dest, PathExistsOnDisk);
                    FileOperationRequest req{};
                    req.kind = FileOperationKind::Link;
                    req.sources = std::move(paths);
                    req.destination = std::move(dest);
                    req.transferPlan = std::move(linkPlan);
                    fileOperations_.Enqueue(std::move(req));
                } else {
                    const FileOperationKind kind =
                        (effect == DROPEFFECT_MOVE) ? FileOperationKind::Move : FileOperationKind::Copy;
                    QueueTransfer(paths, dest, kind);
                }
            },
            [this](bool active, POINTL pt, DWORD effect) { UpdateDropFeedback(active, pt, effect); },
            &dropTarget_)) && dropTarget_) {
        RegisterDragDrop(created, dropTarget_.Get());
    }

    // Start background FileOperations worker with safe pre-mutation watch/handle release.
    fileOperations_.SetPreMutationHook([this](const std::vector<std::wstring>& paths) {
        if (paths.empty()) return;
        engineClient_.ReleaseDirectoryWatches(paths, 750);
        previewController_.CancelAndWaitForPaths(paths, 750);
        if (thumbnailCache_) {
            thumbnailCache_->ReleaseMatchingPaths(paths, 750);
        }
        quickLook_.CloseIfMatchingPaths(paths);
    });
    fileOperations_.Start(created);

    // Populate Sidebar, Home, and This PC immediately (and refresh drives asynchronously).
    RefreshPinnedAndHomeViews();
    thisPcView_.RefreshDrives();
    diskMapView_.RefreshDrives();
    storageAnalysisView_.RefreshDrives();

    // Start FastFilesEngine client (non-blocking; local fallback works immediately if offline).
    const std::wstring pipeOverride = ReadEnvVarString(L"FASTFILES_UI_PIPE");
    engineClient_.Start(
        [this](uint64_t generation) {
            pendingSnapshotGeneration_.store(generation, std::memory_order_release);
            bool expected = false;
            if (snapshotRefreshPosted_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                const HWND target = hwnd_.load(std::memory_order_acquire);
                if (target) {
                    PostMessageW(target, WM_APP_SNAPSHOT_UPDATED, 0, 0);
                } else {
                    snapshotRefreshPosted_.store(false, std::memory_order_release);
                }
            }
        },
        [this](EngineConnectionState state, bool privilegedActive) {
            const HWND target = hwnd_.load(std::memory_order_acquire);
            if (target) {
                PostMessageW(target, WM_APP_ENGINE_STATUS,
                             static_cast<WPARAM>(state),
                             privilegedActive ? 1 : 0);
            }
        },
        [this](const std::wstring& path, ffprotocol::DirectoryErrorReason reason) {
            const HWND target = hwnd_.load(std::memory_order_acquire);
            if (!target) return;
            auto* payload = new DirectoryErrorMsgPayload{path, reason};
            if (!PostMessageW(target, WM_APP_DIRECTORY_ERROR, 0, reinterpret_cast<LPARAM>(payload))) {
                delete payload;
            }
        },
        pipeOverride);

    // Determine initial destination (CLI path argument takes priority, else Home/startup setting).
    ExplorerViewKind initialView = ExplorerViewKind::Home;
    std::wstring initialPath;
    int argc = 0;
    if (LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        for (int i = 1; i < argc; ++i) {
            if (argv[i] && argv[i][0] != L'-' && argv[i][0] != L'/') {
                const auto parsed = ParseNavigationPath(argv[i]);
                if (!parsed.path.empty() && IsDirectoryOnDisk(parsed.path)) {
                    initialView = ExplorerViewKind::Folder;
                    initialPath = NormalizeFolderPath(parsed.path);
                    break;
                }
            }
        }
        LocalFree(argv);
    }

    if (initialPath.empty()) {
        const std::wstring& startup = settings_.startupLocation;
        if (_wcsicmp(startup.c_str(), L"This PC") == 0) {
            initialView = ExplorerViewKind::ThisPc;
        } else if (_wcsicmp(startup.c_str(), L"Home") == 0 || startup.empty()) {
            initialView = ExplorerViewKind::Home;
        } else if (_wcsicmp(startup.c_str(), L"Gallery") == 0) {
            initialView = ExplorerViewKind::Gallery;
        } else {
            const auto parsed = ParseNavigationPath(startup);
            if (!parsed.path.empty() && IsDirectoryOnDisk(parsed.path)) {
                initialView = ExplorerViewKind::Folder;
                initialPath = NormalizeFolderPath(parsed.path);
            }
        }
    }

    CreateTab(initialView, initialPath, /*activate=*/true);

    // Force frame recalculation so WM_NCCALCSIZE applies immediately before first paint.
    SetWindowPos(created, nullptr, 0, 0, 0, 0,
                 SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);

    int effectiveShow = NormalizeGuiShowCommand(showCommand);
    if (startMaximized && effectiveShow == SW_SHOWNORMAL) {
        effectiveShow = SW_SHOWMAXIMIZED;
    }
    ShowWindow(created, effectiveShow);
    UpdateLayout();
    Render();
    UpdateWindow(created);

    RefreshDrivesAsync();
    return true;
}

int WindowShell::RunMessageLoop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (settingsDialog_.Visible() && settingsDialog_.HandleMessage(msg)) {
            continue;
        }
        if (commandPalette_.Visible() && commandPalette_.HandleMessage(msg)) {
            continue;
        }
        if (msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN) {
            const HWND targetHwnd = hwnd_.load(std::memory_order_acquire);
            if (targetHwnd && (msg.hwnd == targetHwnd || IsChild(targetHwnd, msg.hwnd))) {
                if (HandleGlobalShortcut(msg, IsNativeEditFocused())) {
                    continue;
                }
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

void WindowShell::ShutdownAll() {
    if (destroying_) return;
    destroying_ = true;

    const HWND window = hwnd_.exchange(nullptr, std::memory_order_acq_rel);

    if (window && IsWindow(window)) {
        KillTimer(window, kTimerSearchDebounce);
        KillTimer(window, kTimerStatusNoticeClear);
        KillTimer(window, kTimerMarqueeScroll);
        KillTimer(window, kTimerTypeAheadClear);
        KillTimer(window, kTimerTreemapRebake);
    }

    // Cancel all background scanners & workers before tearing down UI state.
    storageScanner_.CancelAndWait();
    galleryView_.StopScan();
    localSearchThread_.request_stop();
    if (localSearchThread_.joinable()) localSearchThread_.join();
    primaryFallbackThread_.request_stop();
    if (primaryFallbackThread_.joinable()) primaryFallbackThread_.join();
    secondaryFallbackThread_.request_stop();
    if (secondaryFallbackThread_.joinable()) secondaryFallbackThread_.join();
    drivesRefreshThread_.request_stop();
    if (drivesRefreshThread_.joinable()) drivesRefreshThread_.join();

    archiveWorker_.CancelAndJoin();
    previewController_.Clear();
    quickLook_.Close();
    settingsDialog_.Hide();
    commandPalette_.Hide();
    primaryFileList_.CancelInlineRename();
    secondaryFileList_.CancelInlineRename();
    chrome_.Shutdown();

    if (window && IsWindow(window)) {
        if (dropTarget_) {
            RevokeDragDrop(window);
        }
    }
    dropTarget_.Reset();

    fileOperations_.Stop();
    engineClient_.Stop();

    if (window && IsWindow(window)) {
        DrainOwnedMessages(window, WM_APP_FILE_OPERATION_EVENT, [](const MSG& m) {
            delete reinterpret_cast<FileOperationEvent*>(m.lParam);
        });
        DrainOwnedMessages(window, WM_APP_FOLDER_AGGREGATE, [](const MSG& m) {
            delete reinterpret_cast<ffprotocol::FolderAggregateResultV2Payload*>(m.lParam);
        });
        DrainOwnedMessages(window, WM_APP_PREVIEW_READY, [](const MSG& m) {
            delete reinterpret_cast<PreviewReadyPayload*>(m.lParam);
        });
        DrainOwnedMessages(window, WM_APP_LOCAL_FOLDER_READY, [](const MSG& m) {
            delete reinterpret_cast<LocalFolderPayload*>(m.lParam);
        });
        DrainOwnedMessages(window, WM_APP_INDEXED_SEARCH_RESULT, [](const MSG& m) {
            delete reinterpret_cast<IndexedSearchPayload*>(m.lParam);
        });
        DrainOwnedMessages(window, WM_APP_LOCAL_SEARCH_RESULT, [](const MSG& m) {
            delete reinterpret_cast<LocalSearchPayload*>(m.lParam);
        });
        DrainOwnedMessages(window, WM_APP_STORAGE_PROGRESS, [](const MSG& m) {
            delete reinterpret_cast<StorageProgressPayload*>(m.lParam);
        });
        DrainOwnedMessages(window, WM_APP_STORAGE_SNAPSHOT_READY, [](const MSG& m) {
            delete reinterpret_cast<StorageSnapshotReadyPayload*>(m.lParam);
        });
        DrainOwnedMessages(window, WM_APP_DIRECTORY_ERROR, [](const MSG& m) {
            delete reinterpret_cast<DirectoryErrorMsgPayload*>(m.lParam);
        });
        DrainOwnedMessages(window, WM_APP_ARCHIVE_DONE, [](const MSG& m) {
            delete reinterpret_cast<ArchiveOperationResult*>(m.lParam);
        });
        DrainOwnedMessages(window, WM_APP_DRIVES_READY, [](const MSG& m) {
            delete reinterpret_cast<DrivesReadyPayload*>(m.lParam);
        });
    }

    InvalidateLocalSearchCache();
    storageTreeCache_.clear();
    storageTreeCacheOrder_.clear();
    diskMapView_.ClearDeviceResources();
    storageAnalysisView_.ClearDeviceResources();
    inspectorPane_.ClearPreviewBitmap();
    thumbnailCache_.reset();
    iconCache_.reset();
}

// ============================================================================
// Theme, Layout & Direct2D Rendering
// ============================================================================

bool WindowShell::IsSystemDark() const {
    DWORD appsUseLightTheme = 1;
    DWORD dataSize = sizeof(appsUseLightTheme);
    const LONG status = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme",
        RRF_RT_REG_DWORD,
        nullptr,
        &appsUseLightTheme,
        &dataSize);
    if (status != ERROR_SUCCESS) {
        return true; // Default to modern Windows 11 dark theme
    }
    return appsUseLightTheme == 0;
}

void WindowShell::ApplyTheme() {
    if (settings_.theme == ffprotocol::ThemePreference::Dark) {
        darkTheme_ = true;
    } else if (settings_.theme == ffprotocol::ThemePreference::Light) {
        darkTheme_ = false;
    } else {
        darkTheme_ = IsSystemDark();
    }

    gUiDarkTheme = darkTheme_;
    theme_ = GetUiTheme(darkTheme_);
    const D2D1_COLOR_F accent = QuerySystemAccentColor(darkTheme_);
    theme_.accent = accent;
    theme_.focusStroke = accent;
    theme_.dropTargetStroke = accent;
    theme_.selectionFill = D2D1::ColorF(accent.r, accent.g, accent.b, darkTheme_ ? 0.16f : 0.11f);
    theme_.selectionStroke = D2D1::ColorF(accent.r, accent.g, accent.b, darkTheme_ ? 0.45f : 0.40f);
    theme_.selectionSoft = D2D1::ColorF(accent.r, accent.g, accent.b, darkTheme_ ? 0.10f : 0.08f);

    EnableNativeDarkPopupMenus(darkTheme_);

    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (window) {
        micaActive_ = ApplyMicaAltBackdrop(window, darkTheme_);
        renderer_.SetMicaActive(micaActive_);
    }

    chrome_.ApplyTheme(darkTheme_);
    settingsDialog_.SetDarkTheme(darkTheme_);
    commandPalette_.SetDarkTheme(darkTheme_);
    quickLook_.ApplyTheme(darkTheme_);
    RequestRepaint();
}

float WindowShell::CurrentDpiScale() const noexcept {
    const float s = renderer_.DpiScale();
    return s > 0.0f ? s : 1.0f;
}

POINT WindowShell::DipToScreen(float xDip, float yDip) const noexcept {
    const float scale = CurrentDpiScale();
    POINT pt{static_cast<LONG>(xDip * scale + 0.5f), static_cast<LONG>(yDip * scale + 0.5f)};
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (window) {
        ClientToScreen(window, &pt);
    }
    return pt;
}

void WindowShell::UpdateLayout() {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window) return;
    maximized_ = (IsZoomed(window) != FALSE);

    const bool searchStripVisible = !tabs_.empty() && ActiveTab().viewKind == ExplorerViewKind::Search;
    const bool inspectorVisible = (inspectorMode_ != InspectorPaneMode::None);

    rects_ = ComputeExplorerShellRects(
        renderer_.DipWidth(),
        renderer_.DipHeight(),
        maximized_,
        sidebarVisible_,
        sidebarWidthDip_,
        searchStripVisible,
        inspectorVisible,
        inspectorWidthDip_);

    ComputeSplitPaneRects();

    chrome_.UpdateLayout(rects_, CurrentDpiScale());
    homeView_.SetBounds(rects_.content);
    thisPcView_.SetBounds(rects_.content);
    galleryView_.SetBounds(rects_.content);
    diskMapView_.SetBounds(rects_.content);
    storageAnalysisView_.SetBounds(rects_.content);

    if (primaryFileList_.IsRenaming()) {
        primaryFileList_.UpdateInlineRenameBounds(primaryContentRect_, CurrentDpiScale());
    }
    if (secondaryFileList_.IsRenaming()) {
        secondaryFileList_.UpdateInlineRenameBounds(secondaryContentRect_, CurrentDpiScale());
    }
}

void WindowShell::ComputeSplitPaneRects() {
    if (!tabs_.empty() && ActiveTab().splitPaneActive &&
        ActiveTab().viewKind == ExplorerViewKind::Folder &&
        RectWidth(rects_.content) >= 480.0f) {
        const float midX = std::floor((rects_.content.left + rects_.content.right) * 0.5f);
        const float halfDiv = kSplitDividerDip * 0.5f;
        primaryContentRect_ = D2D1::RectF(rects_.content.left, rects_.content.top,
                                          midX - halfDiv, rects_.content.bottom);
        splitDividerRect_ = D2D1::RectF(midX - halfDiv, rects_.content.top,
                                        midX + halfDiv, rects_.content.bottom);
        secondaryContentRect_ = D2D1::RectF(midX + halfDiv, rects_.content.top,
                                            rects_.content.right, rects_.content.bottom);
    } else {
        primaryContentRect_ = rects_.content;
        splitDividerRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
        secondaryContentRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
}

void WindowShell::Render() {
    if (destroying_) return;
    ID2D1DeviceContext* ctx = renderer_.BeginFrame();
    if (!ctx) return;

    // Step 1: Clear full frame (transparent for Windows 11 Mica Alt, opaque fallback otherwise).
    if (renderer_.MicaActive() && !UiSystemHighContrast()) {
        ctx->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    } else {
        ctx->Clear(theme_.micaFallback);
    }

    const TabState& tab = ActiveTab();
    const bool hasSelection = !ActiveSelectedPaths().empty();
    const HWND window = hwnd_.load(std::memory_order_acquire);
    const bool canPaste = (tab.viewKind == ExplorerViewKind::Folder) &&
                          (window && HasFilesOnClipboard(window));

    // Step 2: Paint main content layer backdrop (Rung 2) so active view is crisp and legible.
    const D2D1_COLOR_F contentBg = (renderer_.MicaActive() && !UiSystemHighContrast())
                                       ? theme_.contentLayer
                                       : theme_.contentLayerOpaque;
    if (RectWidth(rects_.content) > 0.0f && RectHeight(rects_.content) > 0.0f) {
        ctx->FillRectangle(rects_.content, renderer_.SolidBrush(contentBg));
    }

    // Step 3: Left Navigation Sidebar (directly over translucent Mica Alt!).
    if (RectWidth(rects_.sidebar) > 0.0f) {
        sidebar_.Render(ctx, renderer_, theme_, rects_.sidebar, iconCache_.get());
        // Hairline structural divider on right edge of sidebar
        ctx->FillRectangle(
            D2D1::RectF(rects_.sidebar.right - 1.0f, rects_.sidebar.top,
                        rects_.sidebar.right, rects_.sidebar.bottom),
            renderer_.SolidBrush(theme_.dividerSubtle));
    }

    // Step 4: Active Main View (strictly isolated by viewKind).
    if (RectWidth(rects_.content) > 0.0f && RectHeight(rects_.content) > 0.0f) {
        ctx->PushAxisAlignedClip(rects_.content, D2D1_ANTIALIAS_MODE_ALIASED);
        switch (tab.viewKind) {
            case ExplorerViewKind::Home:
                homeView_.Render(ctx, renderer_, theme_, iconCache_.get());
                break;
            case ExplorerViewKind::ThisPc:
                thisPcView_.Render(ctx, renderer_, theme_, iconCache_.get());
                break;
            case ExplorerViewKind::Gallery:
                galleryView_.Render(ctx, renderer_, theme_, thumbnailCache_.get(), iconCache_.get());
                break;
            case ExplorerViewKind::Folder: {
                const bool split = tab.splitPaneActive && RectWidth(secondaryContentRect_) > 1.0f;
                primaryFileList_.SetFocused(!split || tab.activePaneIndex == 0);
                primaryFileList_.Render(renderer_, ctx, primaryContentRect_, theme_,
                                        iconCache_.get(), thumbnailCache_.get(), darkTheme_);
                if (split) {
                    // Accent 2 DIP top focus bar on active pane
                    const D2D1_RECT_F& activeRect =
                        (tab.activePaneIndex == 0) ? primaryContentRect_ : secondaryContentRect_;
                    ctx->FillRectangle(
                        D2D1::RectF(activeRect.left, activeRect.top,
                                    activeRect.right, activeRect.top + 2.0f),
                        renderer_.SolidBrush(theme_.accent));
                    // Center divider between primary and secondary panes
                    ctx->FillRectangle(splitDividerRect_, renderer_.SolidBrush(theme_.dividerSubtle));
                    secondaryFileList_.SetFocused(tab.activePaneIndex == 1);
                    secondaryFileList_.Render(renderer_, ctx, secondaryContentRect_, theme_,
                                              iconCache_.get(), thumbnailCache_.get(), darkTheme_);
                }
                break;
            }
            case ExplorerViewKind::Search:
                primaryFileList_.SetFocused(true);
                primaryFileList_.Render(renderer_, ctx, rects_.content, theme_,
                                        iconCache_.get(), thumbnailCache_.get(), darkTheme_);
                break;
            case ExplorerViewKind::DiskMap:
                diskMapView_.Render(ctx, renderer_, theme_, iconCache_.get(), darkTheme_);
                if (diskMapView_.NeedsRebake() && window) {
                    SetTimer(window, kTimerTreemapRebake, kTreemapRebakeDelayMs, nullptr);
                }
                break;
            case ExplorerViewKind::StorageAnalysis:
                storageAnalysisView_.Render(ctx, renderer_, theme_, iconCache_.get(), darkTheme_);
                break;
        }
        ctx->PopAxisAlignedClip();
    }

    // Step 5: Right Inspector Pane (Details / Preview).
    if (inspectorMode_ != InspectorPaneMode::None && RectWidth(rects_.inspector) > 0.0f) {
        inspectorPane_.Render(ctx, renderer_, theme_, rects_.inspector, inspectorMode_,
                              iconCache_.get(), thumbnailCache_.get());
    }

    // Step 6: Explorer Chrome (Tab Bar, Nav Bar, Command Bar, Search Strip, Status Bar).
    const std::wstring chromePath =
        (tab.viewKind == ExplorerViewKind::Folder) ? ActivePanePath()
        : (tab.viewKind == ExplorerViewKind::DiskMap || tab.viewKind == ExplorerViewKind::StorageAnalysis)
            ? tab.storageScopePath
            : tab.currentPath;

    chrome_.Render(
        renderer_, ctx, theme_, rects_,
        BuildTabInfoList(),
        chromePath,
        tab.viewKind,
        tab.search,
        BuildStatusInfo(),
        CanGoBack(),
        CanGoForward(),
        CanGoUp(),
        hasSelection,
        canPaste,
        tab.splitPaneActive,
        inspectorMode_,
        tab.displayMode,
        maximized_,
        windowActive_);

    renderer_.EndFrame();

    if (renderer_.ConsumeDeviceRecreated()) {
        OnDeviceRecreated();
    }
}

void WindowShell::RequestRepaint() {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (window && IsWindow(window)) {
        InvalidateRect(window, nullptr, FALSE);
    }
}

void WindowShell::OnDeviceRecreated() {
    primaryFileList_.OnDeviceLost();
    secondaryFileList_.OnDeviceLost();
    diskMapView_.ClearDeviceResources();
    storageAnalysisView_.ClearDeviceResources();
    inspectorPane_.ClearPreviewBitmap();
    if (iconCache_) iconCache_->Flush();
    if (thumbnailCache_) thumbnailCache_->Flush();
    RequestRepaint();
}

void WindowShell::UpdateWindowTitle() {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window || tabs_.empty()) return;

    const TabState& tab = ActiveTab();
    std::wstring label;
    switch (tab.viewKind) {
        case ExplorerViewKind::Home:
            label = L"Home";
            break;
        case ExplorerViewKind::Gallery:
            label = L"Gallery";
            break;
        case ExplorerViewKind::ThisPc:
            label = L"This PC";
            break;
        case ExplorerViewKind::Folder: {
            const std::wstring active = ActivePanePath();
            label = active.empty() ? L"This PC" : FileNameOf(active);
            break;
        }
        case ExplorerViewKind::Search:
            label = tab.search.query.empty() ? L"Search" : (L"Search: " + tab.search.query);
            break;
        case ExplorerViewKind::DiskMap:
            label = tab.storageScopePath.empty()
                        ? L"Disk Map"
                        : (L"Disk Map (" + tab.storageScopePath + L")");
            break;
        case ExplorerViewKind::StorageAnalysis:
            label = tab.storageScopePath.empty()
                        ? L"Storage Analysis"
                        : (L"Storage Analysis (" + tab.storageScopePath + L")");
            break;
    }
    const std::wstring title = label + L" \u2014 FastFiles";
    SetWindowTextW(window, title.c_str());
}

void WindowShell::ShowStatusNotice(const std::wstring& message) {
    statusNotice_ = message;
    statusNoticeUntilMs_ = GetTickCount64() + kStatusNoticeDurationMs;
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (window) {
        SetTimer(window, kTimerStatusNoticeClear, kStatusNoticeDurationMs, nullptr);
    }
    RequestRepaint();
}

ExplorerStatusInfo WindowShell::BuildStatusInfo() const {
    ExplorerStatusInfo info{};
    const TabState& tab = ActiveTab();

    switch (tab.viewKind) {
        case ExplorerViewKind::Folder: {
            const auto& fl = ActiveFileList();
            info.itemCount = fl.ItemCount();
            info.selectedCount = fl.SelectedCount();
            info.selectedBytes = fl.SelectedTotalBytes(&info.selectedBytesKnown);
            break;
        }
        case ExplorerViewKind::Search: {
            info.itemCount = primaryFileList_.ItemCount();
            info.selectedCount = primaryFileList_.SelectedCount();
            info.selectedBytes = primaryFileList_.SelectedTotalBytes(&info.selectedBytesKnown);
            break;
        }
        case ExplorerViewKind::Home:
            info.itemCount = homeView_.TotalItemCount();
            if (auto sel = homeView_.SelectedItem()) {
                info.selectedCount = 1;
                if (!sel->isDirectory) {
                    info.selectedBytes = sel->sizeBytes;
                    info.selectedBytesKnown = true;
                }
            }
            break;
        case ExplorerViewKind::ThisPc:
            info.itemCount = thisPcView_.TotalItemCount();
            if (auto sel = thisPcView_.SelectedItem()) {
                info.selectedCount = 1;
            }
            break;
        case ExplorerViewKind::Gallery:
            info.itemCount = galleryView_.ItemCount();
            if (auto sel = galleryView_.SelectedItem()) {
                info.selectedCount = 1;
                info.selectedBytes = sel->sizeBytes;
                info.selectedBytesKnown = true;
            }
            break;
        case ExplorerViewKind::DiskMap:
        case ExplorerViewKind::StorageAnalysis:
            if (activeStorageTree_ && !activeStorageTree_->Empty()) {
                info.itemCount = activeStorageTree_->nodes[0].fileCount +
                                 activeStorageTree_->nodes[0].folderCount;
            }
            break;
    }

    info.engineConnected = (engineConnectionState_ == EngineConnectionState::Connected);
    info.privilegedLiveIndex = privilegedPathActive_;
    info.backgroundIndexReady = info.engineConnected && engineClient_.HasPersistentCoverage();

    if (info.engineConnected && info.privilegedLiveIndex) {
        info.indexBadgeText = L"Live MFT";
    } else if (info.engineConnected) {
        info.indexBadgeText = info.backgroundIndexReady ? L"Fast Index" : L"Folder watch";
    } else if (engineConnectionState_ == EngineConnectionState::Starting) {
        info.indexBadgeText = L"Starting\u2026";
    } else {
        info.indexBadgeText = L"Local mode";
    }

    if (!statusNotice_.empty() && GetTickCount64() < statusNoticeUntilMs_) {
        info.transientNotice = statusNotice_;
    }
    return info;
}

std::vector<ExplorerTabInfo> WindowShell::BuildTabInfoList() const {
    std::vector<ExplorerTabInfo> result;
    result.reserve(tabs_.size());
    for (size_t i = 0; i < tabs_.size(); ++i) {
        const TabState& t = tabs_[i];
        ExplorerTabInfo info{};
        info.id = t.id;
        info.viewKind = t.viewKind;
        info.path = t.currentPath;
        info.active = (i == activeTabIndex_);
        info.loading = (t.viewKind == ExplorerViewKind::Search && t.search.searching) ||
                       ((t.viewKind == ExplorerViewKind::DiskMap ||
                         t.viewKind == ExplorerViewKind::StorageAnalysis) &&
                        (storageScanner_.IsScanning() || diskMapView_.IsScanning() ||
                         storageAnalysisView_.IsScanning()));
        switch (t.viewKind) {
            case ExplorerViewKind::Home:
                info.title = L"Home";
                break;
            case ExplorerViewKind::Gallery:
                info.title = L"Gallery";
                break;
            case ExplorerViewKind::ThisPc:
                info.title = L"This PC";
                break;
            case ExplorerViewKind::Folder:
                info.title = t.currentPath.empty() ? L"This PC" : FileNameOf(t.currentPath);
                break;
            case ExplorerViewKind::Search:
                info.title = t.search.query.empty() ? L"Search" : (L"Search: " + t.search.query);
                break;
            case ExplorerViewKind::DiskMap:
                info.title = L"Disk Map";
                break;
            case ExplorerViewKind::StorageAnalysis:
                info.title = L"Storage";
                break;
        }
        result.push_back(std::move(info));
    }
    return result;
}

// ============================================================================
// Tab Management
// ============================================================================

WindowShell::TabState& WindowShell::ActiveTab() {
    if (tabs_.empty()) {
        CreateTab(ExplorerViewKind::Home, {}, true);
    }
    return tabs_[activeTabIndex_];
}

const WindowShell::TabState& WindowShell::ActiveTab() const {
    return tabs_[activeTabIndex_];
}

FileListView& WindowShell::ActiveFileList() {
    const TabState& tab = ActiveTab();
    if (tab.viewKind == ExplorerViewKind::Folder && tab.splitPaneActive && tab.activePaneIndex == 1) {
        return secondaryFileList_;
    }
    return primaryFileList_;
}

const FileListView& WindowShell::ActiveFileList() const {
    const TabState& tab = ActiveTab();
    if (tab.viewKind == ExplorerViewKind::Folder && tab.splitPaneActive && tab.activePaneIndex == 1) {
        return secondaryFileList_;
    }
    return primaryFileList_;
}

D2D1_RECT_F WindowShell::ActiveFileListRect() const noexcept {
    if (!tabs_.empty() && ActiveTab().viewKind == ExplorerViewKind::Folder &&
        ActiveTab().splitPaneActive && ActiveTab().activePaneIndex == 1) {
        return secondaryContentRect_;
    }
    return primaryContentRect_;
}

std::wstring WindowShell::ActivePanePath() const {
    if (tabs_.empty()) return {};
    const TabState& tab = ActiveTab();
    if (tab.viewKind == ExplorerViewKind::Folder && tab.splitPaneActive && tab.activePaneIndex == 1) {
        return tab.secondaryPath;
    }
    return tab.currentPath;
}

void WindowShell::CreateTab(ExplorerViewKind viewKind, const std::wstring& path, bool activate) {
    TabState tab{};
    tab.id = nextTabId_++;
    tab.viewKind = viewKind;
    tab.currentPath = NormalizeFolderPath(path);
    tab.displayMode = (settings_.defaultViewMode == ffprotocol::BrowseViewMode::Grid)
                          ? FileDisplayMode::LargeIcons
                          : FileDisplayMode::Details;
    tab.sortField = ExplorerSortField::Name;
    tab.sortAscending = true;
    tab.history.push_back({viewKind, tab.currentPath});
    tab.historyIndex = 0;

    if (viewKind == ExplorerViewKind::DiskMap || viewKind == ExplorerViewKind::StorageAnalysis) {
        tab.storageScopePath = tab.currentPath.empty() ? DefaultSystemDriveRoot() : tab.currentPath;
    }

    tabs_.push_back(std::move(tab));
    if (activate) {
        activeTabIndex_ = tabs_.size() - 1;
        SyncTabViewToUi(/*reloadContent=*/true);
    } else {
        RequestRepaint();
    }
}

void WindowShell::SelectTab(size_t index) {
    if (index >= tabs_.size() || index == activeTabIndex_) return;
    primaryFileList_.CancelInlineRename();
    secondaryFileList_.CancelInlineRename();
    chrome_.CancelAddressEdit(/*restoreOwnerFocus=*/false);
    activeTabIndex_ = index;
    SyncTabViewToUi(/*reloadContent=*/true);
}

void WindowShell::CloseTab(size_t index) {
    if (index >= tabs_.size()) return;
    primaryFileList_.CancelInlineRename();
    secondaryFileList_.CancelInlineRename();

    const TabState closing = tabs_[index];
    closedTabs_.push_front({closing.viewKind, closing.currentPath});
    if (closedTabs_.size() > kMaxClosedTabs) {
        closedTabs_.pop_back();
    }

    if (tabs_.size() == 1) {
        const HWND window = hwnd_.load(std::memory_order_acquire);
        if (window) {
            PostMessageW(window, WM_CLOSE, 0, 0);
        }
        return;
    }

    tabs_.erase(tabs_.begin() + static_cast<ptrdiff_t>(index));
    if (activeTabIndex_ >= tabs_.size()) {
        activeTabIndex_ = tabs_.size() - 1;
    } else if (index < activeTabIndex_) {
        --activeTabIndex_;
    }
    SyncTabViewToUi(/*reloadContent=*/true);
}

void WindowShell::DuplicateTab(size_t index) {
    if (index >= tabs_.size()) return;
    const TabState& src = tabs_[index];
    CreateTab(src.viewKind,
              (src.viewKind == ExplorerViewKind::DiskMap || src.viewKind == ExplorerViewKind::StorageAnalysis)
                  ? src.storageScopePath
                  : src.currentPath,
              /*activate=*/true);
}

void WindowShell::ReopenClosedTab() {
    if (closedTabs_.empty()) {
        ShowStatusNotice(L"No recently closed tabs to reopen.");
        return;
    }
    const HistoryEntry entry = closedTabs_.front();
    closedTabs_.pop_front();
    CreateTab(entry.viewKind, entry.path, /*activate=*/true);
}

void WindowShell::ReorderTab(size_t fromIndex, size_t toIndex) {
    if (fromIndex >= tabs_.size() || toIndex >= tabs_.size() || fromIndex == toIndex) return;
    const uint64_t activeId = tabs_[activeTabIndex_].id;
    TabState moved = std::move(tabs_[fromIndex]);
    tabs_.erase(tabs_.begin() + static_cast<ptrdiff_t>(fromIndex));
    tabs_.insert(tabs_.begin() + static_cast<ptrdiff_t>(toIndex), std::move(moved));
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (tabs_[i].id == activeId) {
            activeTabIndex_ = i;
            break;
        }
    }
    RequestRepaint();
}

void WindowShell::CycleTab(int delta) {
    if (tabs_.size() <= 1) return;
    const size_t n = tabs_.size();
    const size_t next = (activeTabIndex_ + n + static_cast<size_t>(delta % static_cast<int>(n))) % n;
    SelectTab(next);
}

void WindowShell::ShowTabContextMenu(size_t index, POINT screenPt) {
    if (index >= tabs_.size()) return;
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window) return;

    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, 1, L"Duplicate tab");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 2, L"Close tab");
    AppendMenuW(menu, MF_STRING | (tabs_.size() <= 1 ? MF_GRAYED : 0), 3, L"Close other tabs");
    AppendMenuW(menu, MF_STRING | (index + 1 >= tabs_.size() ? MF_GRAYED : 0), 4, L"Close tabs to the right");
    if (!closedTabs_.empty()) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, 5, L"Reopen closed tab");
    }

    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                      screenPt.x, screenPt.y, window, nullptr);
    DestroyMenu(menu);

    if (cmd == 1) {
        DuplicateTab(index);
    } else if (cmd == 2) {
        CloseTab(index);
    } else if (cmd == 3) {
        TabState kept = std::move(tabs_[index]);
        tabs_.clear();
        tabs_.push_back(std::move(kept));
        activeTabIndex_ = 0;
        SyncTabViewToUi(/*reloadContent=*/true);
    } else if (cmd == 4) {
        tabs_.resize(index + 1);
        if (activeTabIndex_ >= tabs_.size()) {
            activeTabIndex_ = tabs_.size() - 1;
            SyncTabViewToUi(/*reloadContent=*/true);
        } else {
            RequestRepaint();
        }
    } else if (cmd == 5) {
        ReopenClosedTab();
    }
}

void WindowShell::SyncTabViewToUi(bool reloadContent) {
    TabState& tab = ActiveTab();

    // Sync Search Box text without firing redundant change events.
    if (tab.viewKind == ExplorerViewKind::Search) {
        chrome_.SetSearchText(tab.search.query, /*notify=*/false);
    } else {
        chrome_.SetSearchText(L"", /*notify=*/false);
    }

    primaryFileList_.SetDisplayMode(tab.displayMode);
    primaryFileList_.SetSort(tab.sortField, tab.sortAscending);
    primaryFileList_.SetCompactMode(compactMode_);
    primaryFileList_.SetShowCheckboxes(showCheckboxes_);

    secondaryFileList_.SetDisplayMode(tab.displayMode);
    secondaryFileList_.SetSort(tab.sortField, tab.sortAscending);
    secondaryFileList_.SetCompactMode(compactMode_);
    secondaryFileList_.SetShowCheckboxes(showCheckboxes_);

    const std::wstring sidebarPath =
        (tab.viewKind == ExplorerViewKind::Folder) ? ActivePanePath() : tab.storageScopePath;
    sidebar_.SetActiveDestination(tab.viewKind, sidebarPath);
    if (tab.viewKind == ExplorerViewKind::Folder && !sidebarPath.empty()) {
        sidebar_.ExpandPathInTree(sidebarPath);
    }

    UpdateLayout();
    UpdateWindowTitle();

    if (reloadContent) {
        switch (tab.viewKind) {
            case ExplorerViewKind::Home:
                RefreshPinnedAndHomeViews();
                break;
            case ExplorerViewKind::ThisPc:
                thisPcView_.RefreshDrives();
                break;
            case ExplorerViewKind::Gallery:
                galleryView_.StartRefresh();
                break;
            case ExplorerViewKind::Folder:
                primaryFileList_.SetSearchMode(false);
                LoadFolderIntoPane(0, tab.currentPath, /*preserveSelection=*/false, tab.pendingSelectName);
                tab.pendingSelectName.clear();
                if (tab.splitPaneActive) {
                    if (tab.secondaryPath.empty()) tab.secondaryPath = tab.currentPath;
                    secondaryFileList_.SetSearchMode(false);
                    LoadFolderIntoPane(1, tab.secondaryPath, /*preserveSelection=*/false);
                }
                break;
            case ExplorerViewKind::Search:
                TriggerSearchNow();
                break;
            case ExplorerViewKind::DiskMap:
                OpenDiskMap(tab.storageScopePath.empty() ? DefaultSystemDriveRoot() : tab.storageScopePath);
                break;
            case ExplorerViewKind::StorageAnalysis:
                OpenStorageAnalysis(tab.storageScopePath.empty() ? DefaultSystemDriveRoot() : tab.storageScopePath);
                break;
        }
    }

    SyncInspectorSelection();
    RequestRepaint();
}

// ============================================================================
// Navigation & Zero-Lag Browsing
// ============================================================================

void WindowShell::NavigateTo(ExplorerViewKind viewKind, const std::wstring& path,
                             bool pushHistory, const std::wstring& selectName) {
    primaryFileList_.CancelInlineRename();
    secondaryFileList_.CancelInlineRename();
    chrome_.CancelAddressEdit(/*restoreOwnerFocus=*/false);

    if (viewKind == ExplorerViewKind::DiskMap) {
        OpenDiskMap(path.empty() ? DefaultSystemDriveRoot() : path);
        return;
    }
    if (viewKind == ExplorerViewKind::StorageAnalysis) {
        OpenStorageAnalysis(path.empty() ? DefaultSystemDriveRoot() : path);
        return;
    }

    TabState& tab = ActiveTab();
    const std::wstring normPath = NormalizeFolderPath(path);

    if (viewKind == ExplorerViewKind::Folder && tab.splitPaneActive && tab.activePaneIndex == 1 &&
        tab.viewKind == ExplorerViewKind::Folder) {
        NavigateActivePaneFolder(normPath, pushHistory, selectName);
        return;
    }

    // Cancel any in-flight search when navigating away from Search.
    if (tab.viewKind == ExplorerViewKind::Search && viewKind != ExplorerViewKind::Search) {
        if (activeIndexedSearchId_ != 0) {
            engineClient_.CancelIndexedSearch(activeIndexedSearchId_);
            activeIndexedSearchId_ = 0;
        }
        localSearchThread_.request_stop();
        tab.search.active = false;
        tab.search.searching = false;
        tab.search.query.clear();
        tab.search.typeChip.clear();
        tab.search.sizeChip.clear();
        tab.search.dateChip.clear();
        tab.preSearchItems.clear();
        tab.instantFilteredQuery.clear();
    }

    const bool changed = (tab.viewKind != viewKind) ||
                         !ffprotocol::WindowsPathEqual(tab.currentPath, normPath);

    tab.viewKind = viewKind;
    tab.currentPath = (viewKind == ExplorerViewKind::Folder) ? normPath : std::wstring{};
    tab.pendingSelectName = selectName;

    if (pushHistory && changed) {
        if (tab.historyIndex + 1 < tab.history.size()) {
            tab.history.resize(tab.historyIndex + 1);
        }
        tab.history.push_back({tab.viewKind, tab.currentPath});
        tab.historyIndex = tab.history.size() - 1;
    }

    if (viewKind == ExplorerViewKind::Folder && !normPath.empty()) {
        RecentFolderHistory::Record(navigationWorkspace_.State().recentFolders, normPath);
        navigationWorkspace_.State().lastLocation = normPath;
        navigationWorkspace_.State().lastLocationIsHome = false;
        navigationWorkspace_.MarkStateDirty();
    } else if (viewKind == ExplorerViewKind::Home) {
        navigationWorkspace_.State().lastLocationIsHome = true;
        navigationWorkspace_.MarkStateDirty();
    }

    SyncTabViewToUi(/*reloadContent=*/true);
}

void WindowShell::NavigateActivePaneFolder(const std::wstring& path, bool pushHistory,
                                           const std::wstring& selectName) {
    const std::wstring normPath = NormalizeFolderPath(path);
    if (normPath.empty()) {
        NavigateTo(ExplorerViewKind::ThisPc, {}, pushHistory);
        return;
    }
    TabState& tab = ActiveTab();
    if (tab.viewKind == ExplorerViewKind::Folder && tab.splitPaneActive && tab.activePaneIndex == 1) {
        tab.secondaryPath = normPath;
        LoadFolderIntoPane(1, normPath, /*preserveSelection=*/false, selectName);
        sidebar_.SetActiveDestination(ExplorerViewKind::Folder, normPath);
        UpdateWindowTitle();
        SyncInspectorSelection();
        RequestRepaint();
        return;
    }
    NavigateTo(ExplorerViewKind::Folder, normPath, pushHistory, selectName);
}

bool WindowShell::CanGoBack() const noexcept {
    return !tabs_.empty() && ActiveTab().historyIndex > 0;
}

bool WindowShell::CanGoForward() const noexcept {
    return !tabs_.empty() && ActiveTab().historyIndex + 1 < ActiveTab().history.size();
}

bool WindowShell::CanGoUp() const noexcept {
    if (tabs_.empty()) return false;
    const TabState& tab = ActiveTab();
    if (tab.viewKind == ExplorerViewKind::Folder) return !ActivePanePath().empty();
    if (tab.viewKind == ExplorerViewKind::DiskMap) return diskMapView_.ZoomRootIdx() != 0;
    return false;
}

void WindowShell::NavigateBack() {
    if (!CanGoBack()) return;
    TabState& tab = ActiveTab();
    --tab.historyIndex;
    const HistoryEntry target = tab.history[tab.historyIndex];
    NavigateTo(target.viewKind, target.path, /*pushHistory=*/false);
}

void WindowShell::NavigateForward() {
    if (!CanGoForward()) return;
    TabState& tab = ActiveTab();
    ++tab.historyIndex;
    const HistoryEntry target = tab.history[tab.historyIndex];
    NavigateTo(target.viewKind, target.path, /*pushHistory=*/false);
}

void WindowShell::NavigateUp() {
    TabState& tab = ActiveTab();
    if (tab.viewKind == ExplorerViewKind::DiskMap) {
        diskMapView_.ZoomOut();
        return;
    }
    if (tab.viewKind == ExplorerViewKind::Search) {
        ClearSearch(/*restoreLocation=*/true);
        return;
    }
    if (tab.viewKind != ExplorerViewKind::Folder) return;

    const std::wstring current = ActivePanePath();
    if (current.empty()) return;
    const std::wstring parent = ParentDirectoryOf(current);
    const std::wstring childName = FileNameOf(current);
    if (parent.empty()) {
        NavigateTo(ExplorerViewKind::ThisPc, {}, /*pushHistory=*/true);
    } else {
        NavigateActivePaneFolder(parent, /*pushHistory=*/true, childName);
    }
}

void WindowShell::RefreshActiveView() {
    InvalidateLocalSearchCache();
    TabState& tab = ActiveTab();
    switch (tab.viewKind) {
        case ExplorerViewKind::Home:
            RefreshPinnedAndHomeViews();
            break;
        case ExplorerViewKind::ThisPc:
            thisPcView_.RefreshDrives();
            RefreshDrivesAsync();
            break;
        case ExplorerViewKind::Gallery:
            galleryView_.StartRefresh();
            break;
        case ExplorerViewKind::Folder:
            LoadFolderIntoPane(0, tab.currentPath, /*preserveSelection=*/true);
            if (tab.splitPaneActive && !tab.secondaryPath.empty()) {
                LoadFolderIntoPane(1, tab.secondaryPath, /*preserveSelection=*/true);
            }
            break;
        case ExplorerViewKind::Search:
            TriggerSearchNow();
            break;
        case ExplorerViewKind::DiskMap:
        case ExplorerViewKind::StorageAnalysis:
            StartStorageScan(tab.storageScopePath.empty() ? DefaultSystemDriveRoot() : tab.storageScopePath,
                             /*forceDiskRescan=*/true);
            break;
    }
    RequestRepaint();
}

void WindowShell::LoadFolderIntoPane(int paneIndex, const std::wstring& path,
                                     bool preserveSelection, const std::wstring& selectName) {
    const std::wstring normPath = NormalizeFolderPath(path);
    FileListView& listView = (paneIndex == 1) ? secondaryFileList_ : primaryFileList_;
    if (normPath.empty()) {
        listView.SetItems({}, false);
        listView.SetLoading(false);
        return;
    }

    // 1. Instant 0 ms synchronous read from cached memory-mapped snapshot!
    bool renderedFromSnapshot = false;
    if (auto snap = engineClient_.ReadSnapshotCached()) {
        if (const auto* dir = FindSnapshotDirectory(snap->directories, normPath)) {
            if (dir->status == ffprotocol::DirectoryEnumerationStatus::Success) {
                ApplyDirectoryEntriesToPane(paneIndex, normPath, *dir, preserveSelection, selectName);
                renderedFromSnapshot = true;
            }
        }
    }

    // 2. Always ask FastFilesEngine to enumerate/watch this folder for live updates.
    engineClient_.RequestDirectory(normPath);

    // 3. If not yet in snapshot (or engine offline/starting), enumerate locally on
    //    a background thread right away so browsing NEVER stalls!
    if (!renderedFromSnapshot) {
        if (!preserveSelection) {
            listView.SetItems({}, false);
            listView.SetLoading(true);
            listView.SetEmptyState(L"Loading folder\u2026");
        }
        StartLocalFolderFallback(paneIndex, normPath, preserveSelection, selectName);
    }
}

void WindowShell::StartLocalFolderFallback(int paneIndex, const std::wstring& path,
                                           bool preserveSelection, const std::wstring& selectName) {
    auto& genAtomic = (paneIndex == 1) ? secondaryFallbackGen_ : primaryFallbackGen_;
    auto& worker = (paneIndex == 1) ? secondaryFallbackThread_ : primaryFallbackThread_;
    const uint64_t gen = genAtomic.fetch_add(1, std::memory_order_acq_rel) + 1;
    worker.request_stop();

    const HWND targetHwnd = hwnd_.load(std::memory_order_acquire);
    worker = std::jthread([targetHwnd, paneIndex, gen, path, preserveSelection, selectName](std::stop_token st) {
        if (st.stop_requested()) return;
        auto dir = EngineClient::EnumerateDirectoryLocalFallback(path);
        if (st.stop_requested() || !targetHwnd) return;
        auto* payload = new LocalFolderPayload{
            paneIndex, gen, path, preserveSelection, selectName, std::move(dir)};
        if (!PostMessageW(targetHwnd, WM_APP_LOCAL_FOLDER_READY, 0, reinterpret_cast<LPARAM>(payload))) {
            delete payload;
        }
    });
}

void WindowShell::ApplyDirectoryEntriesToPane(int paneIndex, const std::wstring& path,
                                              const ffprotocol::SnapshotDirectory& dir,
                                              bool preserveSelection, const std::wstring& selectName) {
    FileListView& listView = (paneIndex == 1) ? secondaryFileList_ : primaryFileList_;
    const TabState& tab = ActiveTab();

    std::vector<ExplorerFileItem> items;
    items.reserve(dir.entries.size());
    for (const auto& entry : dir.entries) {
        const bool isHidden = (entry.attributes & FILE_ATTRIBUTE_HIDDEN) != 0;
        if (isHidden && !settings_.showHiddenFiles) {
            continue;
        }
        items.push_back(SnapshotEntryToExplorerItem(path, entry, showFileExtensions_));
    }

    SortExplorerItems(items, tab.sortField, tab.sortAscending);

    listView.SetLoading(false);
    listView.SetEmptyState(L"This folder is empty.");
    listView.SetItems(std::move(items), preserveSelection);

    if (!selectName.empty()) {
        const std::wstring targetFull = JoinPath(path, selectName);
        listView.SelectByPath(targetFull, /*scrollIntoView=*/true);
    }

    // Populate folder sizes asynchronously from the engine index for indexed folders.
    DispatchFolderAggregatesForPane(paneIndex, listView.Items());

    // If we just created a new folder or text file here, start inline F2 rename!
    if (pendingRenameAfterCreate_ && !pendingRenameAfterCreateDir_.empty() &&
        ffprotocol::WindowsPathEqual(path, pendingRenameAfterCreateDir_) &&
        !selectName.empty()) {
        pendingRenameAfterCreate_ = false;
        pendingRenameAfterCreateDir_.clear();
        const HWND window = hwnd_.load(std::memory_order_acquire);
        const D2D1_RECT_F rect = (paneIndex == 1) ? secondaryContentRect_ : primaryContentRect_;
        if (window) {
            listView.BeginInlineRename(window, rect, CurrentDpiScale(), darkTheme_);
        }
    }

    SyncInspectorSelection();
    RequestRepaint();
}

void WindowShell::SortExplorerItems(std::vector<ExplorerFileItem>& items,
                                    ExplorerSortField field, bool ascending) const {
    const bool foldersFirst = settings_.foldersFirst;
    const bool naturalSort = settings_.naturalSort;

    auto cmpStrings = [naturalSort](const std::wstring& a, const std::wstring& b) -> int {
        if (naturalSort) {
            return StrCmpLogicalW(a.c_str(), b.c_str());
        }
        return _wcsicmp(a.c_str(), b.c_str());
    };

    std::stable_sort(items.begin(), items.end(),
                     [&](const ExplorerFileItem& a, const ExplorerFileItem& b) {
                         if (foldersFirst && a.isDirectory != b.isDirectory) {
                             return a.isDirectory && !b.isDirectory;
                         }
                         int cmp = 0;
                         switch (field) {
                             case ExplorerSortField::Name:
                                 cmp = cmpStrings(a.name, b.name);
                                 break;
                             case ExplorerSortField::DateModified:
                                 if (a.modifiedTime != b.modifiedTime) {
                                     cmp = (a.modifiedTime < b.modifiedTime) ? -1 : 1;
                                 } else {
                                     cmp = cmpStrings(a.name, b.name);
                                 }
                                 break;
                             case ExplorerSortField::Type:
                                 cmp = cmpStrings(a.typeLabel, b.typeLabel);
                                 if (cmp == 0) cmp = cmpStrings(a.name, b.name);
                                 break;
                             case ExplorerSortField::Size: {
                                 const uint64_t sa = a.isDirectory ? (a.folderSizeKnown ? a.folderSizeBytes : 0) : a.sizeBytes;
                                 const uint64_t sb = b.isDirectory ? (b.folderSizeKnown ? b.folderSizeBytes : 0) : b.sizeBytes;
                                 if (sa != sb) {
                                     cmp = (sa < sb) ? -1 : 1;
                                 } else {
                                     cmp = cmpStrings(a.name, b.name);
                                 }
                                 break;
                             }
                             case ExplorerSortField::Path:
                                 cmp = cmpStrings(a.parentPath, b.parentPath);
                                 if (cmp == 0) cmp = cmpStrings(a.name, b.name);
                                 break;
                             case ExplorerSortField::Relevance:
                                 if (a.matchTier != b.matchTier) {
                                     cmp = (static_cast<int>(a.matchTier) < static_cast<int>(b.matchTier)) ? -1 : 1;
                                 } else {
                                     cmp = cmpStrings(a.name, b.name);
                                 }
                                 break;
                         }
                         return ascending ? (cmp < 0) : (cmp > 0);
                     });
}

void WindowShell::DispatchFolderAggregatesForPane(int paneIndex, const std::vector<ExplorerFileItem>& items) {
    if (engineConnectionState_ != EngineConnectionState::Connected) return;
    const HWND targetHwnd = hwnd_.load(std::memory_order_acquire);
    if (!targetHwnd) return;

    size_t dispatched = 0;
    for (const auto& item : items) {
        if (!item.isDirectory || item.volumeRowId == 0 || item.frn == 0 || item.folderSizeKnown) {
            continue;
        }
        const uint64_t reqId = engineClient_.RequestFolderAggregate(
            item.volumeRowId, item.frn, 0,
            [targetHwnd](uint64_t requestId, ffprotocol::FolderAggregateStatus status,
                         uint64_t itemCount, uint64_t totalSizeBytes,
                         uint64_t totalAllocatedSizeBytes, uint64_t allocKnown, uint64_t allocTotal) {
                PostFolderAggregateResult(targetHwnd, WM_APP_FOLDER_AGGREGATE, requestId, status,
                                          itemCount, totalSizeBytes, totalAllocatedSizeBytes,
                                          allocKnown, allocTotal);
            });
        if (reqId != 0) {
            pendingAggregates_[reqId] = PendingAggregateInfo{item.fullPath, paneIndex, false};
            if (++dispatched >= kMaxFolderAggregateBatch) break;
        }
    }
}

void WindowShell::RefreshVisibleFolderPanesFromSnapshot() {
    if (tabs_.empty()) return;
    const TabState& tab = ActiveTab();
    // CRITICAL: Never drop or overwrite active Search results on snapshot updates!
    if (tab.viewKind != ExplorerViewKind::Folder) return;

    auto snap = engineClient_.ReadSnapshotCached();
    if (!snap) return;

    if (!tab.currentPath.empty()) {
        if (const auto* dir = FindSnapshotDirectory(snap->directories, tab.currentPath)) {
            if (dir->status == ffprotocol::DirectoryEnumerationStatus::Success) {
                ApplyDirectoryEntriesToPane(0, tab.currentPath, *dir, /*preserveSelection=*/true, {});
            }
        }
    }
    if (tab.splitPaneActive && !tab.secondaryPath.empty()) {
        if (const auto* dir = FindSnapshotDirectory(snap->directories, tab.secondaryPath)) {
            if (dir->status == ffprotocol::DirectoryEnumerationStatus::Success) {
                ApplyDirectoryEntriesToPane(1, tab.secondaryPath, *dir, /*preserveSelection=*/true, {});
            }
        }
    }
}

// ============================================================================
// Integrated Character-1 Live Instant Search
// ============================================================================

void WindowShell::OnSearchTextChanged(const std::wstring& text) {
    TabState& tab = ActiveTab();
    tab.search.query = text;

    const bool hasAnyFilter = !tab.search.query.empty() || !tab.search.typeChip.empty() ||
                              !tab.search.sizeChip.empty() || !tab.search.dateChip.empty();
    if (!hasAnyFilter) {
        ClearSearch(/*restoreLocation=*/true);
        return;
    }

    if (tab.viewKind != ExplorerViewKind::Search) {
        tab.preSearchViewKind = tab.viewKind;
        tab.preSearchPath = (tab.viewKind == ExplorerViewKind::Folder) ? ActivePanePath() : tab.currentPath;
        if (tab.viewKind == ExplorerViewKind::Folder) {
            tab.preSearchItems = ActiveFileList().Items();
        } else {
            tab.preSearchItems.clear();
        }
        tab.instantFilteredQuery.clear();
        tab.viewKind = ExplorerViewKind::Search;
        tab.search.active = true;
        tab.search.scopeEverywhere = (tab.preSearchViewKind != ExplorerViewKind::Folder ||
                                      tab.preSearchPath.empty());
        UpdateLayout();
    }

    // 0 ms instant first-paint filter against the already-loaded current folder items
    // while the debounced full recursive/indexed search completes milliseconds later.
    if (!tab.search.scopeEverywhere && !tab.preSearchItems.empty()) {
        ApplyInstantPreSearchFilter(tab, BuildCombinedSearchQuery(tab.search));
    }

    UpdateWindowTitle();
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (window) {
        SetTimer(window, kTimerSearchDebounce, kSearchDebounceMs, nullptr);
    }
    RequestRepaint();
}

void WindowShell::ApplyInstantPreSearchFilter(TabState& tab, const std::wstring& combined) {
    if (tab.search.scopeEverywhere || tab.preSearchItems.empty() || combined.empty()) {
        return;
    }
    if (tab.instantFilteredQuery == combined && primaryFileList_.ItemCount() > 0) {
        tab.search.active = true;
        tab.search.searching = true;
        return;
    }

    const ffsearch::Query parsedQ = ffsearch::ParseQuery(combined, ffsearch::FilterRegistry::WithDefaults());
    std::vector<ExplorerFileItem> matches;
    matches.reserve((std::min)(tab.preSearchItems.size(), static_cast<size_t>(kMaxSearchResults)));

    for (const ExplorerFileItem& src : tab.preSearchItems) {
        ffsearch::Candidate c{};
        c.name = FileNameOf(src.fullPath);
        if (c.name.empty()) {
            c.name = src.name;
        }
        c.folder = src.parentPath;
        c.sizeBytes = src.sizeBytes;
        c.allocatedSizeBytes = src.allocatedSizeBytes;
        c.allocatedSizeKnown = src.allocatedSizeKnown;
        c.modifiedTime = src.modifiedTime;
        c.createdTime = src.createdTime;
        c.isDirectory = src.isDirectory;
        c.volumeId = src.volumeRowId;
        c.id = src.frn;
        c.parentId = src.parentFrn;
        c.persistentIndexed = src.persistentIndexed;

        if (!parsedQ.Matches(c)) {
            continue;
        }
        ExplorerFileItem hit = src;
        if (!parsedQ.primaryTerm.empty()) {
            hit.matchTier = ffsearch::ClassifyMatch(c, parsedQ.primaryTerm);
        }
        matches.push_back(std::move(hit));
        if (matches.size() >= kMaxSearchResults) {
            break;
        }
    }

    if (!parsedQ.primaryTerm.empty() && matches.size() > 1) {
        SortExplorerItems(matches, ExplorerSortField::Relevance, /*ascending=*/true);
    }

    tab.instantFilteredQuery = combined;
    tab.search.active = true;
    tab.search.searching = true;
    tab.search.resultCount = matches.size();
    tab.search.truncated = false;
    tab.search.elapsedMs = 0.0;

    primaryFileList_.SetSearchMode(true, combined, tab.search.scopeEverywhere);
    primaryFileList_.SetHighlightTerms(FileListView::ParseHighlightTerms(combined));
    if (!matches.empty()) {
        primaryFileList_.SetLoading(false);
    } else {
        primaryFileList_.SetLoading(true);
        primaryFileList_.SetEmptyState(L"Searching\u2026");
    }
    primaryFileList_.SetItems(std::move(matches), /*preserveSelection=*/false);
}

void WindowShell::InvalidateLocalSearchCache() {
    std::lock_guard<std::mutex> lock(localSearchCacheMutex_);
    cachedSearchRoot_.clear();
    cachedSearchTimestampMs_ = 0;
    cachedSearchCandidates_.clear();
}

std::wstring WindowShell::BuildCombinedSearchQuery(const ExplorerSearchState& search) const {
    std::wstring combined = search.query;
    auto appendToken = [&](const std::wstring& tok) {
        if (tok.empty()) return;
        if (!combined.empty() && combined.back() != L' ') combined.push_back(L' ');
        combined += tok;
    };

    if (!search.typeChip.empty()) {
        if (search.typeChip == L"folders") appendToken(L"folder:");
        else if (search.typeChip == L"images") appendToken(L"pic:");
        else if (search.typeChip == L"videos") appendToken(L"video:");
        else if (search.typeChip == L"audio") appendToken(L"audio:");
        else if (search.typeChip == L"docs") appendToken(L"doc:");
        else if (search.typeChip == L"code") appendToken(L"code:");
        else if (search.typeChip == L"archives") appendToken(L"zip:");
    }
    if (!search.sizeChip.empty()) {
        appendToken(L"size:" + search.sizeChip);
    }
    if (!search.dateChip.empty()) {
        appendToken(L"dm:" + search.dateChip);
    }
    return combined;
}

void WindowShell::TriggerSearchNow() {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (window) {
        KillTimer(window, kTimerSearchDebounce);
    }

    TabState& tab = ActiveTab();
    const std::wstring combined = BuildCombinedSearchQuery(tab.search);
    if (combined.empty()) {
        ClearSearch(/*restoreLocation=*/true);
        return;
    }

    if (activeIndexedSearchId_ != 0) {
        engineClient_.CancelIndexedSearch(activeIndexedSearchId_);
        activeIndexedSearchId_ = 0;
    }
    localSearchThread_.request_stop();

    const uint64_t generation = ++searchGeneration_;
    searchStartMs_ = GetTickCount64();

    tab.search.active = true;
    tab.search.searching = true;

    const bool scopeEverywhere = tab.search.scopeEverywhere || tab.preSearchPath.empty();
    const std::wstring scopePath = scopeEverywhere ? std::wstring{} : tab.preSearchPath;

    if (!scopeEverywhere && !tab.preSearchItems.empty()) {
        ApplyInstantPreSearchFilter(tab, combined);
    } else {
        primaryFileList_.SetSearchMode(true, combined, tab.search.scopeEverywhere);
        primaryFileList_.SetHighlightTerms(FileListView::ParseHighlightTerms(combined));
        primaryFileList_.SetLoading(true);
        primaryFileList_.SetEmptyState(L"Searching\u2026");
    }

    const bool useEngineIndexed =
        (engineConnectionState_ == EngineConnectionState::Connected) &&
        (engineClient_.HasPersistentCoverage() || scopeEverywhere);

    if (useEngineIndexed && window) {
        const uint8_t scopeByte = static_cast<uint8_t>(
            scopeEverywhere ? ffsearch::SearchScope::AllIndexedLocations
                            : ffsearch::SearchScope::CurrentFolderAndSubfolders);
        uint8_t sortByte = static_cast<uint8_t>(ffsearch::SortField::Relevance);
        switch (tab.sortField) {
            case ExplorerSortField::Name:         sortByte = static_cast<uint8_t>(ffsearch::SortField::Filename); break;
            case ExplorerSortField::DateModified: sortByte = static_cast<uint8_t>(ffsearch::SortField::Modified); break;
            case ExplorerSortField::Size:         sortByte = static_cast<uint8_t>(ffsearch::SortField::Size); break;
            case ExplorerSortField::Path:         sortByte = static_cast<uint8_t>(ffsearch::SortField::Path); break;
            default:                              sortByte = static_cast<uint8_t>(ffsearch::SortField::Relevance); break;
        }
        const bool descending = (tab.sortField == ExplorerSortField::Relevance) ? false : !tab.sortAscending;

        activeIndexedSearchId_ = engineClient_.RequestIndexedSearch(
            combined, scopeByte, scopePath, sortByte, descending, kMaxSearchResults,
            [window, generation](ffprotocol::IndexedSearchResponse response) {
                auto* payload = new IndexedSearchPayload{generation, std::move(response)};
                if (!PostMessageW(window, WM_APP_INDEXED_SEARCH_RESULT, 0, reinterpret_cast<LPARAM>(payload))) {
                    delete payload;
                }
            });
        if (activeIndexedSearchId_ != 0) {
            RequestRepaint();
            return;
        }
    }

    StartLocalFallbackSearch(generation, combined, scopeEverywhere, scopePath);
    RequestRepaint();
}

void WindowShell::StartLocalFallbackSearch(uint64_t generation,
                                           const std::wstring& combinedQuery,
                                           bool scopeEverywhere,
                                           const std::wstring& scopePath) {
    localSearchThread_.request_stop();
    const HWND targetHwnd = hwnd_.load(std::memory_order_acquire);
    if (!targetHwnd) return;

    auto snapshot = engineClient_.ReadSnapshotCached();
    std::vector<std::wstring> roots;
    if (!scopeEverywhere && !scopePath.empty()) {
        roots.push_back(scopePath);
    } else {
        const std::wstring desktop = GetKnownFolderPathSafe(FOLDERID_Desktop);
        const std::wstring downloads = GetKnownFolderPathSafe(FOLDERID_Downloads);
        const std::wstring documents = GetKnownFolderPathSafe(FOLDERID_Documents);
        const std::wstring profile = GetKnownFolderPathSafe(FOLDERID_Profile);
        if (!desktop.empty()) roots.push_back(desktop);
        if (!downloads.empty()) roots.push_back(downloads);
        if (!documents.empty()) roots.push_back(documents);
        if (!profile.empty()) roots.push_back(profile);
        if (roots.empty()) roots.push_back(DefaultSystemDriveRoot());
    }

    localSearchThread_ = std::jthread([this, targetHwnd, generation, combinedQuery, scopeEverywhere,
                                       scopePath, snapshot = std::move(snapshot),
                                       roots = std::move(roots)](std::stop_token st) {
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<ffsearch::Candidate> candidates;
        bool cacheHit = false;
        const std::wstring normScope = (!scopeEverywhere && !scopePath.empty())
                                           ? NormalizeFolderPath(scopePath)
                                           : std::wstring{};

        if (!normScope.empty()) {
            const uint64_t nowMs = GetTickCount64();
            std::lock_guard<std::mutex> lock(localSearchCacheMutex_);
            if (!cachedSearchRoot_.empty() &&
                ffprotocol::WindowsPathEqual(cachedSearchRoot_, normScope) &&
                nowMs >= cachedSearchTimestampMs_ &&
                (nowMs - cachedSearchTimestampMs_) < kLocalSearchCacheTtlMs &&
                !cachedSearchCandidates_.empty()) {
                candidates = cachedSearchCandidates_;
                cacheHit = true;
            }
        }

        if (!cacheHit) {
            CollectLocalSearchCandidates(st, roots, snapshot,
                                         scopeEverywhere ? std::wstring{} : normScope,
                                         candidates);
            if (st.stop_requested()) return;
            if (!normScope.empty() && !candidates.empty()) {
                const uint64_t nowMs = GetTickCount64();
                std::lock_guard<std::mutex> lock(localSearchCacheMutex_);
                cachedSearchRoot_ = normScope;
                cachedSearchTimestampMs_ = nowMs;
                cachedSearchCandidates_ = candidates;
            }
        }
        if (st.stop_requested()) return;

        ffsearch::SearchRequest req{};
        req.query = ffsearch::ParseQuery(combinedQuery, ffsearch::FilterRegistry::WithDefaults());
        req.scope = scopeEverywhere ? ffsearch::SearchScope::AllIndexedLocations
                                    : ffsearch::SearchScope::CurrentFolderAndSubfolders;
        req.scopePath = scopeEverywhere ? std::wstring{} : normScope;
        req.sortField = ffsearch::SortField::Relevance;
        req.descending = false;
        req.maxResults = kMaxSearchResults;

        ffsearch::SearchResponse resp = ffsearch::ExecuteSearch(
            candidates, req, [&st]() { return st.stop_requested(); });
        if (st.stop_requested() || resp.cancelled) return;

        const double elapsedMs = std::chrono::duration<double, std::milli>(
                                     std::chrono::steady_clock::now() - t0)
                                     .count();

        auto* payload = new LocalSearchPayload{
            generation, std::move(resp.results), resp.truncated, elapsedMs};
        if (!PostMessageW(targetHwnd, WM_APP_LOCAL_SEARCH_RESULT, 0, reinterpret_cast<LPARAM>(payload))) {
            delete payload;
        }
    });
}

void WindowShell::ClearSearch(bool restoreLocation) {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (window) {
        KillTimer(window, kTimerSearchDebounce);
    }
    if (activeIndexedSearchId_ != 0) {
        engineClient_.CancelIndexedSearch(activeIndexedSearchId_);
        activeIndexedSearchId_ = 0;
    }
    localSearchThread_.request_stop();
    ++searchGeneration_;

    TabState& tab = ActiveTab();
    const bool wasSearch = (tab.viewKind == ExplorerViewKind::Search);
    const ExplorerViewKind prevKind = tab.preSearchViewKind;
    const std::wstring prevPath = tab.preSearchPath;

    tab.search = ExplorerSearchState{};
    tab.preSearchItems.clear();
    tab.instantFilteredQuery.clear();
    chrome_.SetSearchText(L"", /*notify=*/false);
    primaryFileList_.SetSearchMode(false);
    primaryFileList_.SetHighlightTerms({});
    primaryFileList_.SetLoading(false);

    if (restoreLocation && wasSearch) {
        tab.viewKind = prevKind;
        tab.currentPath = (prevKind == ExplorerViewKind::Folder) ? prevPath : std::wstring{};
        SyncTabViewToUi(/*reloadContent=*/true);
        if (window) SetFocus(window);
    } else {
        UpdateLayout();
        UpdateWindowTitle();
        RequestRepaint();
    }
}

// ============================================================================
// WizTree Disk Map & Storage Analysis
// ============================================================================

void WindowShell::CacheStorageTree(const std::wstring& rootPath,
                                   std::shared_ptr<const StorageTree> tree) {
    if (!tree || tree->Empty() || rootPath.empty()) {
        return;
    }
    const std::wstring key = LowerWide(NormalizeFolderPath(rootPath));
    if (key.empty()) {
        return;
    }
    storageTreeCache_[key] = std::move(tree);
    storageTreeCacheOrder_.erase(
        std::remove(storageTreeCacheOrder_.begin(), storageTreeCacheOrder_.end(), key),
        storageTreeCacheOrder_.end());
    storageTreeCacheOrder_.push_back(key);
    while (storageTreeCache_.size() > kMaxStorageTreeCacheEntries && !storageTreeCacheOrder_.empty()) {
        const std::wstring oldest = std::move(storageTreeCacheOrder_.front());
        storageTreeCacheOrder_.pop_front();
        storageTreeCache_.erase(oldest);
    }
}

std::shared_ptr<const StorageTree> WindowShell::FindCachedStorageTree(
    const std::wstring& scopePath,
    std::wstring* outMatchedRoot) const {
    const std::wstring normScope = NormalizeFolderPath(scopePath);
    if (normScope.empty()) {
        return nullptr;
    }
    const std::wstring lowerScope = LowerWide(normScope);
    const auto exactIt = storageTreeCache_.find(lowerScope);
    if (exactIt != storageTreeCache_.end() && exactIt->second && !exactIt->second->Empty()) {
        if (outMatchedRoot != nullptr) {
            *outMatchedRoot = exactIt->second->rootPath.empty() ? normScope : exactIt->second->rootPath;
        }
        return exactIt->second;
    }

    std::shared_ptr<const StorageTree> best;
    size_t bestRootLen = 0;
    for (const auto& [cachedKey, cachedTree] : storageTreeCache_) {
        (void)cachedKey;
        if (!cachedTree || cachedTree->Empty() || cachedTree->rootPath.empty()) {
            continue;
        }
        if (IsPathUnderPrefix(normScope, cachedTree->rootPath) &&
            cachedTree->rootPath.size() > bestRootLen) {
            best = cachedTree;
            bestRootLen = cachedTree->rootPath.size();
        }
    }
    if (best && outMatchedRoot != nullptr) {
        *outMatchedRoot = best->rootPath;
    }
    return best;
}

void WindowShell::OpenDiskMap(const std::wstring& scopePath, uint16_t highlightExtId) {
    const std::wstring normScope = NormalizeFolderPath(
        scopePath.empty() ? DefaultSystemDriveRoot() : scopePath);

    TabState& tab = ActiveTab();
    const bool changed = (tab.viewKind != ExplorerViewKind::DiskMap) ||
                         !ffprotocol::WindowsPathEqual(tab.storageScopePath, normScope);
    tab.viewKind = ExplorerViewKind::DiskMap;
    tab.storageScopePath = normScope;
    if (changed) {
        if (tab.historyIndex + 1 < tab.history.size()) {
            tab.history.resize(tab.historyIndex + 1);
        }
        tab.history.push_back({ExplorerViewKind::DiskMap, normScope});
        tab.historyIndex = tab.history.size() - 1;
    }

    diskMapView_.SetScopePath(normScope);
    storageAnalysisView_.SetScopePath(normScope);
    if (highlightExtId != 0) {
        diskMapView_.SetHighlightExtension(highlightExtId);
    }

    sidebar_.SetActiveDestination(ExplorerViewKind::DiskMap, normScope);
    UpdateLayout();
    UpdateWindowTitle();

    bool resolvedFromCache = false;
    if (activeStorageTree_ && !activeStorageTree_->Empty() &&
        ffprotocol::WindowsPathEqual(activeStorageRoot_, normScope)) {
        diskMapView_.SetTree(activeStorageTree_);
        diskMapView_.SetScanProgress(storageScanner_.IsScanning(),
                                     storageScanner_.FilesScanned(),
                                     storageScanner_.FoldersScanned(),
                                     storageScanner_.BytesScanned());
        resolvedFromCache = true;
    } else if (activeStorageTree_ && !activeStorageTree_->Empty() &&
               IsPathUnderPrefix(normScope, activeStorageRoot_) &&
               diskMapView_.ZoomToPath(normScope)) {
        resolvedFromCache = true;
    } else {
        std::wstring matchedRoot;
        if (auto cached = FindCachedStorageTree(normScope, &matchedRoot)) {
            if (ffprotocol::WindowsPathEqual(matchedRoot, normScope)) {
                activeStorageTree_ = cached;
                activeStorageRoot_ = matchedRoot;
                diskMapView_.SetTree(activeStorageTree_);
                storageAnalysisView_.SetTree(activeStorageTree_);
                const auto& root = activeStorageTree_->nodes[0];
                diskMapView_.SetScanProgress(false, root.fileCount, root.folderCount, root.logicalBytes);
                storageAnalysisView_.SetScanProgress(false, root.fileCount, root.folderCount, root.logicalBytes);
                resolvedFromCache = true;
            } else {
                activeStorageTree_ = cached;
                activeStorageRoot_ = matchedRoot;
                diskMapView_.SetTree(activeStorageTree_);
                storageAnalysisView_.SetTree(activeStorageTree_);
                if (diskMapView_.ZoomToPath(normScope)) {
                    const auto& root = activeStorageTree_->nodes[0];
                    diskMapView_.SetScanProgress(false, root.fileCount, root.folderCount, root.logicalBytes);
                    storageAnalysisView_.SetScanProgress(false, root.fileCount, root.folderCount, root.logicalBytes);
                    resolvedFromCache = true;
                }
            }
        }
    }

    if (!resolvedFromCache) {
        StartStorageScan(normScope, /*forceDiskRescan=*/false);
    }

    SyncInspectorSelection();
    RequestRepaint();
}

void WindowShell::OpenStorageAnalysis(const std::wstring& scopePath) {
    const std::wstring normScope = NormalizeFolderPath(
        scopePath.empty() ? DefaultSystemDriveRoot() : scopePath);

    TabState& tab = ActiveTab();
    const bool changed = (tab.viewKind != ExplorerViewKind::StorageAnalysis) ||
                         !ffprotocol::WindowsPathEqual(tab.storageScopePath, normScope);
    tab.viewKind = ExplorerViewKind::StorageAnalysis;
    tab.storageScopePath = normScope;
    if (changed) {
        if (tab.historyIndex + 1 < tab.history.size()) {
            tab.history.resize(tab.historyIndex + 1);
        }
        tab.history.push_back({ExplorerViewKind::StorageAnalysis, normScope});
        tab.historyIndex = tab.history.size() - 1;
    }

    storageAnalysisView_.SetScopePath(normScope);
    diskMapView_.SetScopePath(normScope);

    sidebar_.SetActiveDestination(ExplorerViewKind::StorageAnalysis, normScope);
    UpdateLayout();
    UpdateWindowTitle();

    bool resolvedFromCache = false;
    if (activeStorageTree_ && !activeStorageTree_->Empty() &&
        ffprotocol::WindowsPathEqual(activeStorageRoot_, normScope)) {
        storageAnalysisView_.SetTree(activeStorageTree_);
        storageAnalysisView_.SetScanProgress(storageScanner_.IsScanning(),
                                             storageScanner_.FilesScanned(),
                                             storageScanner_.FoldersScanned(),
                                             storageScanner_.BytesScanned());
        resolvedFromCache = true;
    } else {
        std::wstring matchedRoot;
        if (auto cached = FindCachedStorageTree(normScope, &matchedRoot);
            cached && ffprotocol::WindowsPathEqual(matchedRoot, normScope)) {
            activeStorageTree_ = cached;
            activeStorageRoot_ = matchedRoot;
            storageAnalysisView_.SetTree(activeStorageTree_);
            diskMapView_.SetTree(activeStorageTree_);
            const auto& root = activeStorageTree_->nodes[0];
            storageAnalysisView_.SetScanProgress(false, root.fileCount, root.folderCount, root.logicalBytes);
            diskMapView_.SetScanProgress(false, root.fileCount, root.folderCount, root.logicalBytes);
            resolvedFromCache = true;
        }
    }

    if (!resolvedFromCache) {
        StartStorageScan(normScope, /*forceDiskRescan=*/false);
    }

    SyncInspectorSelection();
    RequestRepaint();
}

void WindowShell::StartStorageScan(const std::wstring& scopePath, bool forceDiskRescan) {
    const std::wstring normScope = NormalizeFolderPath(
        scopePath.empty() ? DefaultSystemDriveRoot() : scopePath);

    if (!forceDiskRescan) {
        std::wstring matchedRoot;
        if (auto cached = FindCachedStorageTree(normScope, &matchedRoot);
            cached && ffprotocol::WindowsPathEqual(matchedRoot, normScope)) {
            activeStorageTree_ = cached;
            activeStorageRoot_ = matchedRoot;
            diskMapView_.SetScopePath(normScope);
            storageAnalysisView_.SetScopePath(normScope);
            diskMapView_.SetTree(activeStorageTree_);
            storageAnalysisView_.SetTree(activeStorageTree_);
            const auto& root = activeStorageTree_->nodes[0];
            diskMapView_.SetScanProgress(false, root.fileCount, root.folderCount, root.logicalBytes);
            storageAnalysisView_.SetScanProgress(false, root.fileCount, root.folderCount, root.logicalBytes);
            SyncInspectorSelection();
            RequestRepaint();
            return;
        }
    }

    storageScanner_.Cancel();
    const uint64_t gen = ++storageScanGeneration_;

    if (!ffprotocol::WindowsPathEqual(activeStorageRoot_, normScope)) {
        activeStorageTree_.reset();
        diskMapView_.SetTree(nullptr);
        storageAnalysisView_.SetTree(nullptr);
    }
    activeStorageRoot_ = normScope;
    diskMapView_.SetScopePath(normScope);
    storageAnalysisView_.SetScopePath(normScope);
    diskMapView_.SetScanProgress(true, 0, 0, 0);
    storageAnalysisView_.SetScanProgress(true, 0, 0, 0);

    const HWND targetHwnd = hwnd_.load(std::memory_order_acquire);
    if (engineConnectionState_ == EngineConnectionState::Connected && targetHwnd) {
        const uint64_t t0 = GetTickCount64();
        const bool useAlloc = diskMapView_.UseAllocated();
        const uint64_t reqId = engineClient_.RequestStorageSnapshot(
            normScope,
            [targetHwnd, gen, normScope, useAlloc, t0](
                uint64_t /*requestId*/,
                ffprotocol::StorageSnapshotStatus status,
                std::optional<ffprotocol::StorageSnapshotPayload> payload) {
                std::shared_ptr<const StorageTree> tree;
                if (status == ffprotocol::StorageSnapshotStatus::Ready &&
                    payload.has_value() && !payload->nodes.empty()) {
                    const uint64_t elapsedMs = GetTickCount64() - t0;
                    tree = BuildStorageTreeFromSnapshot(*payload, useAlloc, elapsedMs);
                }
                auto* msgPayload = new StorageSnapshotReadyPayload{
                    gen, normScope, status, std::move(tree)};
                if (!PostMessageW(targetHwnd, WM_APP_STORAGE_SNAPSHOT_READY, 0,
                                  reinterpret_cast<LPARAM>(msgPayload))) {
                    delete msgPayload;
                }
            });
        if (reqId != 0) {
            RequestRepaint();
            return;
        }
    }

    StartParallelDiskScan(gen, normScope);
}

void WindowShell::StartParallelDiskScan(uint64_t generation, const std::wstring& normScope) {
    ParallelStorageScanner::ScanOptions opts{};
    opts.useAllocatedForOrder = diskMapView_.UseAllocated();
    opts.progressIntervalMs = 150;
    opts.snapshotIntervalMs = 750;
    opts.emitProgressiveSnapshots = true;

    const HWND targetHwnd = hwnd_.load(std::memory_order_acquire);
    storageScanner_.StartScan(
        normScope,
        [targetHwnd, generation](uint64_t files, uint64_t folders, uint64_t bytes,
                                 std::shared_ptr<const StorageTree> snap) {
            if (!targetHwnd) return;
            auto* payload = new StorageProgressPayload{generation, files, folders, bytes, std::move(snap)};
            if (!PostMessageW(targetHwnd, WM_APP_STORAGE_PROGRESS, 0, reinterpret_cast<LPARAM>(payload))) {
                delete payload;
            }
        },
        opts);
    RequestRepaint();
}

std::wstring WindowShell::PickFolderDialog(const std::wstring& title) const {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    Microsoft::WRL::ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&dialog))) || !dialog) {
        return {};
    }
    DWORD options = 0;
    if (SUCCEEDED(dialog->GetOptions(&options))) {
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    }
    if (!title.empty()) {
        dialog->SetTitle(title.c_str());
    }
    if (FAILED(dialog->Show(window))) {
        return {};
    }
    Microsoft::WRL::ComPtr<IShellItem> item;
    if (FAILED(dialog->GetResult(&item)) || !item) {
        return {};
    }
    PWSTR rawPath = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &rawPath)) || !rawPath) {
        return {};
    }
    std::wstring selected(rawPath);
    CoTaskMemFree(rawPath);
    return NormalizeFolderPath(std::move(selected));
}

void WindowShell::ShowStorageScopePicker(POINT screenPt) {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window) return;

    const auto drives = QueryAllDriveMetadata();
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    constexpr UINT kDriveBase = 100;
    constexpr UINT kCurrentFolderCmd = 500;
    constexpr UINT kChooseFolderCmd = 501;

    for (size_t i = 0; i < drives.size(); ++i) {
        std::wstring label = drives[i].DisplayName();
        if (drives[i].spaceKnown) {
            label += L"  \u2014  " + FormatSize(drives[i].freeBytes) + L" free of " +
                     FormatSize(drives[i].totalBytes);
        }
        const UINT flags = MF_STRING |
            (ffprotocol::WindowsPathEqual(drives[i].rootPath, activeStorageRoot_) ? MF_CHECKED : 0u);
        AppendMenuW(menu, flags, kDriveBase + static_cast<UINT>(i), label.c_str());
    }

    const std::wstring activeFolder = ActiveTab().currentPath;
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    if (!activeFolder.empty() && IsDirectoryOnDisk(activeFolder)) {
        const std::wstring curLabel = L"Current Folder (" + FileNameOf(activeFolder) + L")";
        AppendMenuW(menu, MF_STRING, kCurrentFolderCmd, curLabel.c_str());
    }
    AppendMenuW(menu, MF_STRING, kChooseFolderCmd, L"Choose Folder\u2026");

    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                      screenPt.x, screenPt.y, window, nullptr);
    DestroyMenu(menu);

    std::wstring chosen;
    if (cmd >= kDriveBase && static_cast<size_t>(cmd - kDriveBase) < drives.size()) {
        chosen = drives[static_cast<size_t>(cmd - kDriveBase)].rootPath;
    } else if (cmd == kCurrentFolderCmd) {
        chosen = activeFolder;
    } else if (cmd == kChooseFolderCmd) {
        chosen = PickFolderDialog(L"Select folder to analyze");
    }

    if (!chosen.empty()) {
        TabState& tab = ActiveTab();
        if (tab.viewKind == ExplorerViewKind::DiskMap) {
            OpenDiskMap(chosen);
        } else if (tab.viewKind == ExplorerViewKind::StorageAnalysis) {
            OpenStorageAnalysis(chosen);
        } else {
            tab.storageScopePath = chosen;
            StartStorageScan(chosen, /*forceDiskRescan=*/false);
            UpdateWindowTitle();
        }
    }
}

// ============================================================================
// Selection, Inspector Pane & Spacebar Quick Look
// ============================================================================

std::vector<ExplorerFileItem> WindowShell::ActiveSelectedItems() const {
    std::vector<ExplorerFileItem> out;
    if (tabs_.empty()) return out;
    const TabState& tab = ActiveTab();
    switch (tab.viewKind) {
        case ExplorerViewKind::Folder: {
            for (const auto* ptr : ActiveFileList().SelectedItems()) {
                if (ptr) out.push_back(*ptr);
            }
            break;
        }
        case ExplorerViewKind::Search: {
            for (const auto* ptr : primaryFileList_.SelectedItems()) {
                if (ptr) out.push_back(*ptr);
            }
            break;
        }
        case ExplorerViewKind::Home:
            if (auto item = homeView_.SelectedItem()) out.push_back(std::move(*item));
            break;
        case ExplorerViewKind::ThisPc:
            if (auto item = thisPcView_.SelectedItem()) out.push_back(std::move(*item));
            break;
        case ExplorerViewKind::Gallery:
            if (auto item = galleryView_.SelectedItem()) out.push_back(std::move(*item));
            break;
        case ExplorerViewKind::DiskMap:
            if (auto item = diskMapView_.SelectedItem()) out.push_back(std::move(*item));
            break;
        case ExplorerViewKind::StorageAnalysis:
            if (auto item = storageAnalysisView_.SelectedItem()) out.push_back(std::move(*item));
            break;
    }
    return out;
}

std::vector<std::wstring> WindowShell::ActiveSelectedPaths() const {
    const auto items = ActiveSelectedItems();
    std::vector<std::wstring> paths;
    paths.reserve(items.size());
    for (const auto& item : items) {
        if (!item.fullPath.empty()) {
            paths.push_back(item.fullPath);
        }
    }
    return paths;
}

void WindowShell::SyncInspectorSelection() {
    if (tabs_.empty()) return;
    const TabState& tab = ActiveTab();
    const auto selected = ActiveSelectedItems();

    std::wstring summaryTitle;
    std::wstring summaryPath;
    size_t summaryCount = 0;
    uint64_t summaryBytes = 0;
    bool summaryBytesKnown = false;

    if (tab.viewKind == ExplorerViewKind::Folder) {
        summaryPath = ActivePanePath();
        summaryTitle = summaryPath.empty() ? L"This PC" : FileNameOf(summaryPath);
        const auto& fl = ActiveFileList();
        summaryCount = fl.ItemCount();
        for (const auto& it : fl.Items()) {
            if (!it.isDirectory) {
                summaryBytes += it.sizeBytes;
                summaryBytesKnown = true;
            }
        }
    } else if (tab.viewKind == ExplorerViewKind::Home) {
        summaryTitle = L"Home";
        summaryCount = homeView_.TotalItemCount();
    } else if (tab.viewKind == ExplorerViewKind::ThisPc) {
        summaryTitle = L"This PC";
        summaryCount = thisPcView_.TotalItemCount();
    } else if (tab.viewKind == ExplorerViewKind::Gallery) {
        summaryTitle = L"Gallery";
        summaryCount = galleryView_.ItemCount();
    } else if (tab.viewKind == ExplorerViewKind::Search) {
        summaryTitle = tab.search.query.empty() ? L"Search" : (L"Search: " + tab.search.query);
        summaryCount = primaryFileList_.ItemCount();
    } else if (tab.viewKind == ExplorerViewKind::DiskMap ||
               tab.viewKind == ExplorerViewKind::StorageAnalysis) {
        summaryTitle = FileNameOf(tab.storageScopePath);
        summaryPath = tab.storageScopePath;
        if (activeStorageTree_ && !activeStorageTree_->Empty()) {
            summaryCount = activeStorageTree_->nodes[0].fileCount + activeStorageTree_->nodes[0].folderCount;
            summaryBytes = activeStorageTree_->nodes[0].logicalBytes;
            summaryBytesKnown = true;
        }
    }

    inspectorPane_.SetSelection(selected, summaryTitle, summaryCount,
                                summaryBytes, summaryBytesKnown, summaryPath);

    // Request async folder rollup for single inspected directory when available.
    const HWND targetHwnd = hwnd_.load(std::memory_order_acquire);
    if (inspectorMode_ != InspectorPaneMode::None && selected.size() == 1 &&
        selected[0].isDirectory && selected[0].volumeRowId != 0 && selected[0].frn != 0 &&
        engineConnectionState_ == EngineConnectionState::Connected && targetHwnd) {
        const uint64_t reqId = engineClient_.RequestFolderAggregate(
            selected[0].volumeRowId, selected[0].frn, 0,
            [targetHwnd](uint64_t requestId, ffprotocol::FolderAggregateStatus status,
                         uint64_t itemCount, uint64_t totalSizeBytes,
                         uint64_t totalAllocatedSizeBytes, uint64_t allocKnown, uint64_t allocTotal) {
                PostFolderAggregateResult(targetHwnd, WM_APP_FOLDER_AGGREGATE, requestId, status,
                                          itemCount, totalSizeBytes, totalAllocatedSizeBytes,
                                          allocKnown, allocTotal);
            });
        if (reqId != 0) {
            pendingAggregates_[reqId] = PendingAggregateInfo{selected[0].fullPath, -1, true};
        }
    }

    // Request Preview ONLY when Inspector is actively in Preview mode!
    if (inspectorMode_ == InspectorPaneMode::Preview && selected.size() == 1 &&
        !selected[0].isDirectory && !selected[0].fullPath.empty()) {
        if (!settings_.previewEnabled) {
            PreviewResult disabled{};
            disabled.kind = PreviewKind::None;
            disabled.state = PreviewState::Disabled;
            inspectorPane_.SetPreviewResult(disabled);
            previewController_.Clear();
            activePreviewRequestId_ = 0;
        } else if (selected[0].isCloudPlaceholder) {
            PreviewResult cloud{};
            cloud.kind = PreviewKind::None;
            cloud.state = PreviewState::CloudPlaceholder;
            inspectorPane_.SetPreviewResult(cloud);
            previewController_.Clear();
            activePreviewRequestId_ = 0;
        } else {
            FileDescriptor desc{};
            desc.path = selected[0].fullPath;
            desc.sizeBytes = selected[0].sizeBytes;
            desc.allocatedSizeBytes = selected[0].allocatedSizeBytes;
            desc.allocatedSizeKnown = selected[0].allocatedSizeKnown;
            desc.maxBytes = settings_.maxAutoPreviewBytes;
            desc.attributes = selected[0].attributes;
            desc.isDirectory = false;
            desc.fileIdLow = selected[0].frn;
            desc.volumeRowId = selected[0].volumeRowId;

            PreviewResult loading{};
            loading.kind = PreviewKind::None;
            loading.state = PreviewState::Loading;
            inspectorPane_.SetPreviewResult(loading);
            activePreviewRequestId_ = previewController_.Request(desc);
        }
    } else {
        previewController_.Clear();
        activePreviewRequestId_ = 0;
    }
}

void WindowShell::OpenQuickLookForSelection() {
    if (quickLook_.IsOpen()) {
        quickLook_.Close();
        return;
    }
    const auto selected = ActiveSelectedItems();
    if (selected.size() != 1 || selected[0].fullPath.empty()) return;

    const std::wstring targetPath = selected[0].fullPath;
    std::vector<std::wstring> siblings;
    size_t initialIndex = 0;
    bool found = false;

    const TabState& tab = ActiveTab();
    if (tab.viewKind == ExplorerViewKind::Folder || tab.viewKind == ExplorerViewKind::Search) {
        const auto& items = (tab.viewKind == ExplorerViewKind::Search)
                                ? primaryFileList_.Items()
                                : ActiveFileList().Items();
        siblings.reserve(items.size());
        for (const auto& item : items) {
            if (ffprotocol::WindowsPathEqual(item.fullPath, targetPath)) {
                initialIndex = siblings.size();
                found = true;
            }
            siblings.push_back(item.fullPath);
        }
    }
    if (!found) {
        siblings = {targetPath};
        initialIndex = 0;
    }

    const HWND window = hwnd_.load(std::memory_order_acquire);
    quickLook_.SetOpenFileCallback([this](const std::wstring& p) {
        const HWND w = hwnd_.load(std::memory_order_acquire);
        if (IsDirectoryOnDisk(p)) {
            quickLook_.Close();
            NavigateTo(ExplorerViewKind::Folder, p);
        } else if (w) {
            OpenWithDefaultApplication(w, p);
        }
    });
    quickLook_.SetCopyPathCallback([this](const std::wstring& p) {
        const HWND w = hwnd_.load(std::memory_order_acquire);
        if (w && CopyPathsToClipboard(w, {p})) {
            ShowStatusNotice(L"Copied path to clipboard.");
        }
    });
    quickLook_.Show(window, siblings, initialIndex, darkTheme_, settings_.maxAutoPreviewBytes);
}

void WindowShell::SetInspectorMode(InspectorPaneMode mode) {
    if (inspectorMode_ == mode) return;
    inspectorMode_ = mode;
    UpdateLayout();
    SyncInspectorSelection();
    RequestRepaint();
}

void WindowShell::ToggleSplitPane() {
    TabState& tab = ActiveTab();
    if (tab.viewKind != ExplorerViewKind::Folder) {
        NavigateTo(ExplorerViewKind::Folder,
                   tab.currentPath.empty() ? DefaultSystemDriveRoot() : tab.currentPath);
    }
    tab.splitPaneActive = !tab.splitPaneActive;
    if (tab.splitPaneActive) {
        if (tab.secondaryPath.empty()) {
            tab.secondaryPath = tab.currentPath.empty() ? DefaultSystemDriveRoot() : tab.currentPath;
        }
        LoadFolderIntoPane(1, tab.secondaryPath, /*preserveSelection=*/false);
    } else {
        tab.activePaneIndex = 0;
    }
    UpdateLayout();
    SyncInspectorSelection();
    RequestRepaint();
}

// ============================================================================
// Command Bar Menus & Context Menus
// ============================================================================

void WindowShell::ShowNewMenu(POINT screenPt) {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window) return;
    const std::wstring targetDir = (ActiveTab().viewKind == ExplorerViewKind::Folder) ? ActivePanePath() : L"";
    const UINT dis = targetDir.empty() ? MF_GRAYED : 0u;

    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING | dis, 1, L"Folder\tCtrl+Shift+N");
    AppendMenuW(menu, MF_STRING | dis, 2, L"Text Document");

    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                      screenPt.x, screenPt.y, window, nullptr);
    DestroyMenu(menu);

    if (cmd == 1) ExecuteNewFolder(targetDir);
    else if (cmd == 2) ExecuteNewTextFile(targetDir);
}

void WindowShell::ShowSortMenu(POINT screenPt) {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window) return;
    TabState& tab = ActiveTab();

    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    auto checkField = [&](ExplorerSortField f) -> UINT {
        return MF_STRING | (tab.sortField == f ? MF_CHECKED : 0u);
    };
    AppendMenuW(menu, checkField(ExplorerSortField::Name), 1, L"Name");
    AppendMenuW(menu, checkField(ExplorerSortField::DateModified), 2, L"Date modified");
    AppendMenuW(menu, checkField(ExplorerSortField::Type), 3, L"Type");
    AppendMenuW(menu, checkField(ExplorerSortField::Size), 4, L"Size");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (tab.sortAscending ? MF_CHECKED : 0u), 10, L"Ascending");
    AppendMenuW(menu, MF_STRING | (!tab.sortAscending ? MF_CHECKED : 0u), 11, L"Descending");

    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                      screenPt.x, screenPt.y, window, nullptr);
    DestroyMenu(menu);

    bool changed = false;
    if (cmd == 1) { tab.sortField = ExplorerSortField::Name; changed = true; }
    else if (cmd == 2) { tab.sortField = ExplorerSortField::DateModified; changed = true; }
    else if (cmd == 3) { tab.sortField = ExplorerSortField::Type; changed = true; }
    else if (cmd == 4) { tab.sortField = ExplorerSortField::Size; changed = true; }
    else if (cmd == 10) { tab.sortAscending = true; changed = true; }
    else if (cmd == 11) { tab.sortAscending = false; changed = true; }

    if (changed) {
        primaryFileList_.SetSort(tab.sortField, tab.sortAscending);
        secondaryFileList_.SetSort(tab.sortField, tab.sortAscending);
        if (tab.viewKind == ExplorerViewKind::Folder) {
            auto pItems = primaryFileList_.Items();
            SortExplorerItems(pItems, tab.sortField, tab.sortAscending);
            primaryFileList_.SetItems(std::move(pItems), true);
            if (tab.splitPaneActive) {
                auto sItems = secondaryFileList_.Items();
                SortExplorerItems(sItems, tab.sortField, tab.sortAscending);
                secondaryFileList_.SetItems(std::move(sItems), true);
            }
        } else if (tab.viewKind == ExplorerViewKind::Search) {
            auto pItems = primaryFileList_.Items();
            SortExplorerItems(pItems, tab.sortField, tab.sortAscending);
            primaryFileList_.SetItems(std::move(pItems), true);
        }
        RequestRepaint();
    }
}

void WindowShell::ShowViewMenu(POINT screenPt) {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window) return;
    TabState& tab = ActiveTab();

    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    auto checkMode = [&](FileDisplayMode m) -> UINT {
        return MF_STRING | (tab.displayMode == m ? MF_CHECKED : 0u);
    };
    AppendMenuW(menu, checkMode(FileDisplayMode::ExtraLargeIcons), 1, L"Extra large icons");
    AppendMenuW(menu, checkMode(FileDisplayMode::LargeIcons), 2, L"Large icons");
    AppendMenuW(menu, checkMode(FileDisplayMode::MediumIcons), 3, L"Medium icons");
    AppendMenuW(menu, checkMode(FileDisplayMode::SmallIcons), 4, L"Small icons");
    AppendMenuW(menu, checkMode(FileDisplayMode::List), 5, L"List");
    AppendMenuW(menu, checkMode(FileDisplayMode::Details), 6, L"Details");
    AppendMenuW(menu, checkMode(FileDisplayMode::Tiles), 7, L"Tiles");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (compactMode_ ? MF_CHECKED : 0u), 20, L"Compact view");
    AppendMenuW(menu, MF_STRING | (showCheckboxes_ ? MF_CHECKED : 0u), 21, L"Item check boxes");
    AppendMenuW(menu, MF_STRING | (showFileExtensions_ ? MF_CHECKED : 0u), 22, L"File name extensions");
    AppendMenuW(menu, MF_STRING | (settings_.showHiddenFiles ? MF_CHECKED : 0u), 23, L"Hidden items");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (sidebarVisible_ ? MF_CHECKED : 0u), 24, L"Navigation pane\tCtrl+B");
    AppendMenuW(menu, MF_STRING | (inspectorMode_ == InspectorPaneMode::Details ? MF_CHECKED : 0u), 25, L"Details pane\tAlt+Shift+P");
    AppendMenuW(menu, MF_STRING | (inspectorMode_ == InspectorPaneMode::Preview ? MF_CHECKED : 0u), 26, L"Preview pane\tAlt+P");
    AppendMenuW(menu, MF_STRING | (tab.splitPaneActive ? MF_CHECKED : 0u), 27, L"Split pane\tCtrl+Shift+2");

    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                      screenPt.x, screenPt.y, window, nullptr);
    DestroyMenu(menu);

    auto setMode = [&](FileDisplayMode m) {
        tab.displayMode = m;
        primaryFileList_.SetDisplayMode(m);
        secondaryFileList_.SetDisplayMode(m);
        RequestRepaint();
    };
    if (cmd == 1) setMode(FileDisplayMode::ExtraLargeIcons);
    else if (cmd == 2) setMode(FileDisplayMode::LargeIcons);
    else if (cmd == 3) setMode(FileDisplayMode::MediumIcons);
    else if (cmd == 4) setMode(FileDisplayMode::SmallIcons);
    else if (cmd == 5) setMode(FileDisplayMode::List);
    else if (cmd == 6) setMode(FileDisplayMode::Details);
    else if (cmd == 7) setMode(FileDisplayMode::Tiles);
    else if (cmd == 20) {
        compactMode_ = !compactMode_;
        settings_.density = compactMode_ ? ffprotocol::DensityPreference::Compact
                                         : ffprotocol::DensityPreference::Comfortable;
        primaryFileList_.SetCompactMode(compactMode_);
        secondaryFileList_.SetCompactMode(compactMode_);
        ffprotocol::SaveSettings(settings_);
        RequestRepaint();
    } else if (cmd == 21) {
        showCheckboxes_ = !showCheckboxes_;
        primaryFileList_.SetShowCheckboxes(showCheckboxes_);
        secondaryFileList_.SetShowCheckboxes(showCheckboxes_);
        RequestRepaint();
    } else if (cmd == 22) {
        showFileExtensions_ = !showFileExtensions_;
        RefreshActiveView();
    } else if (cmd == 23) {
        settings_.showHiddenFiles = !settings_.showHiddenFiles;
        ffprotocol::SaveSettings(settings_);
        RefreshActiveView();
    } else if (cmd == 24) {
        sidebarVisible_ = !sidebarVisible_;
        navigationWorkspace_.State().sidebarCollapsed = !sidebarVisible_;
        navigationWorkspace_.MarkStateDirty();
        UpdateLayout();
        RequestRepaint();
    } else if (cmd == 25) {
        SetInspectorMode(inspectorMode_ == InspectorPaneMode::Details
                             ? InspectorPaneMode::None
                             : InspectorPaneMode::Details);
    } else if (cmd == 26) {
        SetInspectorMode(inspectorMode_ == InspectorPaneMode::Preview
                             ? InspectorPaneMode::None
                             : InspectorPaneMode::Preview);
    } else if (cmd == 27) {
        ToggleSplitPane();
    }
}

void WindowShell::ShowMoreMenu(POINT screenPt) {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window) return;

    const auto selPaths = ActiveSelectedPaths();
    const bool isFolderView = (ActiveTab().viewKind == ExplorerViewKind::Folder);
    const std::wstring activeDir = isFolderView ? ActivePanePath() : std::wstring{};

    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING | (operationHistory_.Empty() ? MF_GRAYED : 0u), 1, L"Undo\tCtrl+Z");
    AppendMenuW(menu, MF_STRING | (redoStack_.empty() ? MF_GRAYED : 0u), 2, L"Redo\tCtrl+Y");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | ((isFolderView || ActiveTab().viewKind == ExplorerViewKind::Search) ? 0u : MF_GRAYED),
                3, L"Select all\tCtrl+A");
    AppendMenuW(menu, MF_STRING | (selPaths.empty() ? MF_GRAYED : 0u), 4, L"Copy path\tCtrl+Shift+C");
    AppendMenuW(menu, MF_STRING | (selPaths.size() < 2 ? MF_GRAYED : 0u), 5, L"Batch Rename\u2026\tCtrl+Shift+R");
    AppendMenuW(menu, MF_STRING | (selPaths.empty() ? MF_GRAYED : 0u), 6, L"Compress to ZIP");
    AppendMenuW(menu, MF_STRING | (selPaths.size() == 1 && IsSupportedArchivePath(selPaths[0]) ? 0u : MF_GRAYED),
                7, L"Extract Archive Here");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (activeDir.empty() ? MF_GRAYED : 0u), 8, L"Open in Terminal");
    AppendMenuW(menu, MF_STRING, 9, L"Analyze in Disk Map");
    AppendMenuW(menu, MF_STRING, 10, L"Storage Analysis");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 11, L"Command Palette\tCtrl+K");
    AppendMenuW(menu, MF_STRING, 12, darkTheme_ ? L"Switch to Light Theme\tF9" : L"Switch to Dark Theme\tF9");
    AppendMenuW(menu, MF_STRING, 13, L"Settings\u2026\tCtrl+,");

    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                      screenPt.x, screenPt.y, window, nullptr);
    DestroyMenu(menu);

    if (cmd == 1) ExecuteUndo();
    else if (cmd == 2) ExecuteRedo();
    else if (cmd == 3) { ActiveFileList().SelectAll(); SyncInspectorSelection(); RequestRepaint(); }
    else if (cmd == 4) {
        if (CopyPathsToClipboard(window, selPaths)) ShowStatusNotice(L"Copied path to clipboard.");
    } else if (cmd == 5) ExecuteBatchRename(selPaths);
    else if (cmd == 6) ExecuteCompressZip(selPaths);
    else if (cmd == 7 && selPaths.size() == 1) ExecuteExtractArchive(selPaths[0]);
    else if (cmd == 8 && !activeDir.empty()) LaunchTerminalHere(window, activeDir, settings_.preferredTerminal);
    else if (cmd == 9) OpenDiskMap(activeDir.empty() ? DefaultSystemDriveRoot() : activeDir);
    else if (cmd == 10) OpenStorageAnalysis(activeDir.empty() ? DefaultSystemDriveRoot() : activeDir);
    else if (cmd == 11) commandPalette_.Show(CurrentCommandContext());
    else if (cmd == 12) {
        settings_.theme = darkTheme_ ? ffprotocol::ThemePreference::Light : ffprotocol::ThemePreference::Dark;
        ffprotocol::SaveSettings(settings_);
        ApplyTheme();
    } else if (cmd == 13) {
        settingsDialog_.Show();
    }
}

void WindowShell::ShowBreadcrumbSubfolderMenu(const std::wstring& parentPath, POINT screenPt) {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window) return;

    std::vector<std::pair<std::wstring, std::wstring>> subdirs;
    if (parentPath.empty()) {
        for (const auto& d : QueryAllDriveMetadata()) {
            subdirs.emplace_back(d.DisplayName(), d.rootPath);
        }
    } else {
        const std::wstring pattern = ExtendedLengthPath(JoinPath(parentPath, L"*"));
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd,
                                        FindExSearchLimitToDirectories, nullptr,
                                        FIND_FIRST_EX_LARGE_FETCH);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
                if (fd.cFileName[0] == L'.' &&
                    (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
                    continue;
                }
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0 && !settings_.showHiddenFiles) {
                    continue;
                }
                subdirs.emplace_back(fd.cFileName, JoinPath(parentPath, fd.cFileName));
                if (subdirs.size() >= 60) break;
            } while (FindNextFileW(hFind, &fd) != FALSE);
            FindClose(hFind);
        }
        std::sort(subdirs.begin(), subdirs.end(), [](const auto& a, const auto& b) {
            return StrCmpLogicalW(a.first.c_str(), b.first.c_str()) < 0;
        });
    }

    if (subdirs.empty()) return;

    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    for (size_t i = 0; i < subdirs.size(); ++i) {
        AppendMenuW(menu, MF_STRING, static_cast<UINT>(i + 1), subdirs[i].first.c_str());
    }
    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                      screenPt.x, screenPt.y, window, nullptr);
    DestroyMenu(menu);

    if (cmd >= 1 && static_cast<size_t>(cmd) <= subdirs.size()) {
        NavigateActivePaneFolder(subdirs[static_cast<size_t>(cmd - 1)].second, /*pushHistory=*/true);
    }
}

void WindowShell::ShowItemContextMenu(const std::vector<std::wstring>& paths, bool isDir,
                                      POINT screenPt, bool fromSearch, bool fromDiskMap,
                                      bool fromStorage) {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window || paths.empty()) return;

    // Shift + Right-Click opens the native Windows Shell IContextMenu3 directly in 1 click!
    if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) {
        ShowNativeShellContextMenu(window, paths, screenPt);
        return;
    }

    const bool single = (paths.size() == 1);
    const std::wstring& primaryPath = paths.front();

    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    if (fromDiskMap && single && isDir) {
        AppendMenuW(menu, MF_STRING, 1, L"Zoom into Folder");
    }
    AppendMenuW(menu, MF_STRING, 2, L"Open");
    if (single && isDir) {
        AppendMenuW(menu, MF_STRING, 3, L"Open in New Tab");
    }
    if ((fromSearch || fromDiskMap || fromStorage) && single) {
        AppendMenuW(menu, MF_STRING, 4, L"Open file location");
    }
    if (single && !isDir) {
        AppendMenuW(menu, MF_STRING, 5, L"Quick Look\tSpace");
        AppendMenuW(menu, MF_STRING, 6, L"Open with\u2026");
    }
    if (single && isDir) {
        AppendMenuW(menu, MF_STRING, 7, L"Analyze in Disk Map");
        AppendMenuW(menu, MF_STRING, 8,
                    IsFolderPinned(primaryPath) ? L"Unpin from Quick Access" : L"Pin to Quick Access");
        AppendMenuW(menu, MF_STRING, 9, L"Open in Terminal");
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 10, L"Cut\tCtrl+X");
    AppendMenuW(menu, MF_STRING, 11, L"Copy\tCtrl+C");
    AppendMenuW(menu, MF_STRING, 12, L"Copy path\tCtrl+Shift+C");
    if (single) {
        AppendMenuW(menu, MF_STRING, 13, L"Rename\tF2");
    } else {
        AppendMenuW(menu, MF_STRING, 14, L"Batch Rename\u2026\tCtrl+Shift+R");
    }
    AppendMenuW(menu, MF_STRING, 15, L"Compress to ZIP");
    if (single && !isDir && IsSupportedArchivePath(primaryPath)) {
        AppendMenuW(menu, MF_STRING, 16, L"Extract Archive Here");
    }
    AppendMenuW(menu, MF_STRING, 17, L"Delete\tDel");

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 18, L"Show more options (Windows Shell Menu)\u2026");
    AppendMenuW(menu, MF_STRING, 19, L"Properties\tAlt+Enter");

    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                      screenPt.x, screenPt.y, window, nullptr);
    DestroyMenu(menu);

    switch (cmd) {
        case 1:
            diskMapView_.ZoomToPath(primaryPath);
            break;
        case 2:
            if (single && isDir) NavigateTo(ExplorerViewKind::Folder, primaryPath);
            else if (single) OpenWithDefaultApplication(window, primaryPath);
            break;
        case 3:
            if (single && isDir) CreateTab(ExplorerViewKind::Folder, primaryPath, /*activate=*/true);
            break;
        case 4: {
            const std::wstring parent = ParentDirectoryOf(primaryPath);
            const std::wstring leaf = FileNameOf(primaryPath);
            if (!parent.empty()) {
                NavigateTo(ExplorerViewKind::Folder, parent, /*pushHistory=*/true, leaf);
            } else if (isDir) {
                NavigateTo(ExplorerViewKind::Folder, primaryPath, /*pushHistory=*/true);
            }
            break;
        }
        case 5:
            OpenQuickLookForSelection();
            break;
        case 6:
            ShowOpenWithPicker(window, primaryPath);
            break;
        case 7:
            OpenDiskMap(primaryPath);
            break;
        case 8:
            TogglePinFolder(primaryPath);
            break;
        case 9:
            LaunchTerminalHere(window, primaryPath, settings_.preferredTerminal);
            break;
        case 10:
            ExecuteCopy(paths, /*cut=*/true);
            break;
        case 11:
            ExecuteCopy(paths, /*cut=*/false);
            break;
        case 12:
            if (CopyPathsToClipboard(window, paths)) ShowStatusNotice(L"Copied path to clipboard.");
            break;
        case 13:
            if (ActiveTab().viewKind == ExplorerViewKind::Folder) {
                ActiveFileList().BeginInlineRename(window, ActiveFileListRect(), CurrentDpiScale(), darkTheme_);
            } else {
                const auto name = PromptForLeafName(window, L"Rename", FileNameOf(primaryPath));
                if (name && !name->empty()) {
                    FileOperationRequest req{};
                    req.kind = FileOperationKind::Rename;
                    req.sources = {primaryPath};
                    req.destination = ParentDirectoryOf(primaryPath);
                    req.newName = *name;
                    fileOperations_.Enqueue(std::move(req));
                }
            }
            break;
        case 14:
            ExecuteBatchRename(paths);
            break;
        case 15:
            ExecuteCompressZip(paths);
            break;
        case 16:
            ExecuteExtractArchive(primaryPath);
            break;
        case 17:
            ExecuteDelete(paths, /*permanent=*/false);
            break;
        case 18:
            ShowNativeShellContextMenu(window, paths, screenPt);
            break;
        case 19:
            ShowItemProperties(paths);
            break;
        default:
            break;
    }
}

void WindowShell::ShowFolderBackgroundMenu(POINT screenPt) {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window) return;
    const std::wstring dir = ActivePanePath();
    if (dir.empty()) return;

    const bool canPaste = HasFilesOnClipboard(window);
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, 1, L"Refresh\tF5");
    AppendMenuW(menu, MF_STRING | (canPaste ? 0u : MF_GRAYED), 2, L"Paste\tCtrl+V");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 3, L"New Folder\tCtrl+Shift+N");
    AppendMenuW(menu, MF_STRING, 4, L"New Text Document");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 5, L"Open in Terminal");
    AppendMenuW(menu, MF_STRING, 6, L"Analyze in Disk Map");
    AppendMenuW(menu, MF_STRING, 7, IsFolderPinned(dir) ? L"Unpin from Quick Access" : L"Pin to Quick Access");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 8, L"Properties");

    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                      screenPt.x, screenPt.y, window, nullptr);
    DestroyMenu(menu);

    if (cmd == 1) RefreshActiveView();
    else if (cmd == 2) ExecutePaste(dir);
    else if (cmd == 3) ExecuteNewFolder(dir);
    else if (cmd == 4) ExecuteNewTextFile(dir);
    else if (cmd == 5) LaunchTerminalHere(window, dir, settings_.preferredTerminal);
    else if (cmd == 6) OpenDiskMap(dir);
    else if (cmd == 7) TogglePinFolder(dir);
    else if (cmd == 8) ShowItemProperties({dir});
}

void WindowShell::ShowSidebarContextMenu(const SidebarItem& item, POINT screenPt) {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window) return;

    if (!item.path.empty() && (GetKeyState(VK_SHIFT) & 0x8000) != 0) {
        ShowNativeShellContextMenu(window, {item.path}, screenPt);
        return;
    }

    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, 1, L"Open");
    AppendMenuW(menu, MF_STRING, 2, L"Open in New Tab");
    if (!item.path.empty()) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, 3, L"Analyze in Disk Map");
        AppendMenuW(menu, MF_STRING, 4, L"Storage Analysis");
        AppendMenuW(menu, MF_STRING, 5, L"Open in Terminal");
        AppendMenuW(menu, MF_STRING, 6, L"Copy path");
        if (item.kind == SidebarItemKind::Folder || item.kind == SidebarItemKind::PinnedFolder) {
            AppendMenuW(menu, MF_STRING, 7,
                        IsFolderPinned(item.path) ? L"Unpin from Quick Access" : L"Pin to Quick Access");
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, 8, L"Show more options (Windows Shell Menu)\u2026");
        AppendMenuW(menu, MF_STRING, 9, L"Properties");
    }

    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                      screenPt.x, screenPt.y, window, nullptr);
    DestroyMenu(menu);

    if (cmd == 1) NavigateTo(item.viewKind, item.path);
    else if (cmd == 2) CreateTab(item.viewKind, item.path, /*activate=*/true);
    else if (cmd == 3 && !item.path.empty()) OpenDiskMap(item.path);
    else if (cmd == 4 && !item.path.empty()) OpenStorageAnalysis(item.path);
    else if (cmd == 5 && !item.path.empty()) LaunchTerminalHere(window, item.path, settings_.preferredTerminal);
    else if (cmd == 6 && !item.path.empty()) {
        if (CopyPathsToClipboard(window, {item.path})) ShowStatusNotice(L"Copied path to clipboard.");
    } else if (cmd == 7 && !item.path.empty()) TogglePinFolder(item.path);
    else if (cmd == 8 && !item.path.empty()) ShowNativeShellContextMenu(window, {item.path}, screenPt);
    else if (cmd == 9 && !item.path.empty()) ShowItemProperties({item.path});
}

void WindowShell::ShowItemProperties(const std::vector<std::wstring>& paths) {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window || paths.empty()) return;

    if (paths.size() == 1) {
        SHObjectProperties(window, SHOP_FILEPATH, paths[0].c_str(), nullptr);
        return;
    }

    Microsoft::WRL::ComPtr<IDataObject> dataObj;
    if (SUCCEEDED(CreateFileDataObject(paths, &dataObj)) && dataObj) {
        SHMultiFileProperties(dataObj.Get(), 0);
    } else {
        SHObjectProperties(window, SHOP_FILEPATH, paths[0].c_str(), nullptr);
    }
}

// ============================================================================
// File Operations, Clipboard, Undo/Redo, Drag & Drop
// ============================================================================

void WindowShell::ExecuteCopy(const std::vector<std::wstring>& paths, bool cut) {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window || paths.empty()) return;
    if (!CopyFilesToClipboard(window, paths, cut)) {
        ShowStatusNotice(L"Could not place items on clipboard.");
        return;
    }
    localCutPaths_ = cut ? paths : std::vector<std::wstring>{};
    localClipboardCut_ = cut;
    localClipboardSeq_ = GetClipboardSequenceNumber();
    ShowStatusNotice(cut ? (L"Cut " + std::to_wstring(paths.size()) + L" item(s)")
                         : (L"Copied " + std::to_wstring(paths.size()) + L" item(s)"));
}

void WindowShell::ExecutePaste(const std::wstring& destinationDir) {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window || destinationDir.empty()) return;

    bool cut = false;
    std::vector<std::wstring> paths = ReadFilesFromClipboard(window, cut);
    if (paths.empty()) {
        ShowStatusNotice(L"Clipboard has no files to paste.");
        return;
    }

    const DWORD seq = GetClipboardSequenceNumber();
    if (!cut && CanUseLocalCutClipboardFallback(paths, localCutPaths_, cut,
                                                localClipboardCut_, seq, localClipboardSeq_)) {
        cut = true;
    }

    QueueTransfer(paths, destinationDir,
                  cut ? FileOperationKind::Move : FileOperationKind::Copy,
                  cut, seq);
}

void WindowShell::QueueTransfer(const std::vector<std::wstring>& paths,
                                const std::wstring& destination,
                                FileOperationKind kind,
                                bool clearsCutClipboard,
                                DWORD cutClipboardSeq) {
    if (paths.empty() || destination.empty()) return;
    const HWND window = hwnd_.load(std::memory_order_acquire);

    auto plan = BuildTransferPlan(
        paths, destination, PathExistsOnDisk,
        [window](const std::wstring& src, const std::wstring& dst) {
            return ShowConflictDialog(window, src, dst);
        });
    if (!plan || plan->empty()) return;

    FileOperationRequest req{};
    req.kind = kind;
    req.sources = paths;
    req.destination = destination;
    req.transferPlan = std::move(*plan);
    req.clearsCutClipboard = clearsCutClipboard;
    req.cutClipboardSequence = cutClipboardSeq;
    fileOperations_.Enqueue(std::move(req));
}

void WindowShell::ExecuteDelete(const std::vector<std::wstring>& paths, bool permanent) {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window || paths.empty()) return;

    if (permanent) {
        std::wstring prompt = (paths.size() == 1)
                                  ? (L"Permanently delete \"" + FileNameOf(paths[0]) + L"\"?\n\nThis cannot be undone.")
                                  : (L"Permanently delete " + std::to_wstring(paths.size()) + L" items?\n\nThis cannot be undone.");
        if (MessageBoxW(window, prompt.c_str(), L"Delete Permanently",
                        MB_OKCANCEL | MB_DEFBUTTON2 | MB_ICONWARNING) != IDOK) {
            return;
        }
    }

    FileOperationRequest req{};
    req.kind = FileOperationKind::Delete;
    req.sources = paths;
    req.recycle = !permanent;
    fileOperations_.Enqueue(std::move(req));
}

void WindowShell::ExecuteNewFolder(const std::wstring& parentDir) {
    if (parentDir.empty()) return;
    const std::wstring uniqueName = PickUniqueNameInFolder(parentDir, L"New folder", L"");
    pendingRenameAfterCreate_ = true;
    pendingRenameAfterCreateDir_ = parentDir;

    FileOperationRequest req{};
    req.kind = FileOperationKind::CreateFolder;
    req.destination = parentDir;
    req.newName = uniqueName;
    fileOperations_.Enqueue(std::move(req));
}

void WindowShell::ExecuteNewTextFile(const std::wstring& parentDir) {
    if (parentDir.empty()) return;
    const std::wstring uniqueName = PickUniqueNameInFolder(parentDir, L"New Text Document", L".txt");
    pendingRenameAfterCreate_ = true;
    pendingRenameAfterCreateDir_ = parentDir;

    FileOperationRequest req{};
    req.kind = FileOperationKind::CreateFile;
    req.destination = parentDir;
    req.newName = uniqueName;
    fileOperations_.Enqueue(std::move(req));
}

void WindowShell::ExecuteBatchRename(const std::vector<std::wstring>& paths) {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window || paths.size() < 2) return;
    auto pairs = ShowBatchRenameDialog(window, paths, darkTheme_);
    if (!pairs.empty()) {
        fileOperations_.EnqueueBatchRename(std::move(pairs), /*recordHistory=*/true, 0);
    }
}

void WindowShell::ExecuteCompressZip(const std::vector<std::wstring>& paths) {
    if (paths.empty()) return;
    std::wstring destDir = (ActiveTab().viewKind == ExplorerViewKind::Folder)
                               ? ActivePanePath()
                               : ParentDirectoryOf(paths.front());
    if (destDir.empty()) destDir = ParentDirectoryOf(paths.front());
    if (destDir.empty()) return;

    ShowStatusNotice(L"Compressing to ZIP\u2026");
    const HWND targetHwnd = hwnd_.load(std::memory_order_acquire);
    archiveWorker_.CompressToZipAsync(paths, destDir, [targetHwnd](ArchiveOperationResult result) {
        if (!targetHwnd) return;
        auto* payload = new ArchiveOperationResult(std::move(result));
        if (!PostMessageW(targetHwnd, WM_APP_ARCHIVE_DONE, 0, reinterpret_cast<LPARAM>(payload))) {
            delete payload;
        }
    });
}

void WindowShell::ExecuteExtractArchive(const std::wstring& archivePath) {
    if (archivePath.empty() || !IsSupportedArchivePath(archivePath)) {
        ShowStatusNotice(L"Selected file is not a supported archive.");
        return;
    }
    const std::wstring destDir = ParentDirectoryOf(archivePath);
    if (destDir.empty()) return;

    ShowStatusNotice(L"Extracting archive\u2026");
    const HWND targetHwnd = hwnd_.load(std::memory_order_acquire);
    archiveWorker_.ExtractArchiveAsync(archivePath, destDir, [targetHwnd](ArchiveOperationResult result) {
        if (!targetHwnd) return;
        auto* payload = new ArchiveOperationResult(std::move(result));
        if (!PostMessageW(targetHwnd, WM_APP_ARCHIVE_DONE, 0, reinterpret_cast<LPARAM>(payload))) {
            delete payload;
        }
    });
}

void WindowShell::ExecuteUndo() {
    auto undo = operationHistory_.Pop();
    if (!undo) {
        ShowStatusNotice(L"Nothing to undo.");
        return;
    }
    const uint64_t token = nextUndoToken_++;
    pendingUndos_.emplace(token, *undo);

    if (undo->kind == ReversibleOperationKind::RecycleDelete) {
        FileOperationRequest req{};
        req.kind = FileOperationKind::Restore;
        req.restorePaths = undo->paths;
        req.recordHistory = false;
        req.undoToken = token;
        for (const auto& p : undo->paths) req.sources.push_back(p.originalPath);
        fileOperations_.Enqueue(std::move(req));
    } else if (undo->kind == ReversibleOperationKind::Rename && undo->paths.size() == 1) {
        FileOperationRequest req{};
        req.kind = FileOperationKind::Rename;
        req.sources = {undo->paths.front().resultingPath};
        req.newName = FileNameOf(undo->paths.front().originalPath);
        req.recordHistory = false;
        req.undoToken = token;
        fileOperations_.Enqueue(std::move(req));
    } else if (undo->kind == ReversibleOperationKind::Rename && undo->paths.size() > 1) {
        std::vector<std::pair<std::wstring, std::wstring>> pairs;
        pairs.reserve(undo->paths.size());
        for (const auto& rp : undo->paths) {
            pairs.emplace_back(rp.resultingPath, FileNameOf(rp.originalPath));
        }
        fileOperations_.EnqueueBatchRename(std::move(pairs), /*recordHistory=*/false, token);
    } else {
        FileOperationRequest req{};
        req.kind = FileOperationKind::Move;
        req.restorePaths = undo->paths;
        for (const auto& p : undo->paths) req.sources.push_back(p.resultingPath);
        req.recordHistory = false;
        req.undoToken = token;
        fileOperations_.Enqueue(std::move(req));
    }
}

void WindowShell::ExecuteRedo() {
    if (redoStack_.empty()) {
        ShowStatusNotice(L"Nothing to redo.");
        return;
    }
    ReversibleOperation op = std::move(redoStack_.back());
    redoStack_.pop_back();

    if (op.kind == ReversibleOperationKind::Rename && op.paths.size() == 1) {
        FileOperationRequest req{};
        req.kind = FileOperationKind::Rename;
        req.sources = {op.paths.front().originalPath};
        req.newName = FileNameOf(op.paths.front().resultingPath);
        req.recordHistory = true;
        fileOperations_.Enqueue(std::move(req));
    } else if (op.kind == ReversibleOperationKind::Rename && op.paths.size() > 1) {
        std::vector<std::pair<std::wstring, std::wstring>> pairs;
        pairs.reserve(op.paths.size());
        for (const auto& rp : op.paths) {
            pairs.emplace_back(rp.originalPath, FileNameOf(rp.resultingPath));
        }
        fileOperations_.EnqueueBatchRename(std::move(pairs), /*recordHistory=*/true, 0);
    } else if (op.kind == ReversibleOperationKind::Move && !op.paths.empty()) {
        std::vector<std::wstring> sources;
        sources.reserve(op.paths.size());
        for (const auto& rp : op.paths) sources.push_back(rp.originalPath);
        const std::wstring dest = ParentDirectoryOf(op.paths.front().resultingPath);
        if (!dest.empty()) {
            QueueTransfer(sources, dest, FileOperationKind::Move);
        }
    } else if (op.kind == ReversibleOperationKind::RecycleDelete && !op.paths.empty()) {
        std::vector<std::wstring> sources;
        sources.reserve(op.paths.size());
        for (const auto& rp : op.paths) sources.push_back(rp.originalPath);
        ExecuteDelete(sources, /*permanent=*/false);
    }
}

DWORD WindowShell::ExecuteDragOut(const std::vector<std::wstring>& paths) {
    if (paths.empty()) return DROPEFFECT_NONE;
    dragDropHandledInWindow_ = false;
    DWORD keyState = 0;
    if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) keyState |= MK_CONTROL;
    if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) keyState |= MK_SHIFT;
    if ((GetKeyState(VK_MENU) & 0x8000) != 0) keyState |= MK_ALT;

    const DWORD effect = BeginFileDrag(paths, keyState);
    if (!dragDropHandledInWindow_) {
        const auto toDelete = SourcePathsToDeleteAfterDrag(effect, paths, PathExistsOnDisk);
        if (!toDelete.empty()) {
            ExecuteDelete(toDelete, /*permanent=*/false);
        }
    }
    return effect;
}

std::wstring WindowShell::ResolveDropDestination(POINTL screenPt) const {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window || tabs_.empty()) return {};

    POINT clientPt{screenPt.x, screenPt.y};
    ScreenToClient(window, &clientPt);
    const float scale = CurrentDpiScale();
    const float xDip = static_cast<float>(clientPt.x) / scale;
    const float yDip = static_cast<float>(clientPt.y) / scale;

    if (RectContainsPoint(rects_.sidebar, xDip, yDip)) {
        return sidebar_.HitTestDropPath(xDip, yDip, rects_.sidebar);
    }

    const TabState& tab = ActiveTab();
    if (tab.viewKind == ExplorerViewKind::Folder) {
        if (tab.splitPaneActive && RectContainsPoint(secondaryContentRect_, xDip, yDip)) {
            const int folderIdx = secondaryFileList_.HitTestDropFolder(xDip, yDip, secondaryContentRect_);
            if (folderIdx >= 0 && static_cast<size_t>(folderIdx) < secondaryFileList_.Items().size()) {
                return secondaryFileList_.Items()[static_cast<size_t>(folderIdx)].fullPath;
            }
            return tab.secondaryPath;
        }
        if (RectContainsPoint(primaryContentRect_, xDip, yDip)) {
            const int folderIdx = primaryFileList_.HitTestDropFolder(xDip, yDip, primaryContentRect_);
            if (folderIdx >= 0 && static_cast<size_t>(folderIdx) < primaryFileList_.Items().size()) {
                return primaryFileList_.Items()[static_cast<size_t>(folderIdx)].fullPath;
            }
            return tab.currentPath;
        }
    }
    return {};
}

void WindowShell::UpdateDropFeedback(bool active, POINTL screenPt, DWORD /*effect*/) {
    if (!active) {
        sidebar_.ClearDropTarget();
        primaryFileList_.SetDropTargetIndex(-1);
        secondaryFileList_.SetDropTargetIndex(-1);
        RequestRepaint();
        return;
    }
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (!window) return;

    POINT clientPt{screenPt.x, screenPt.y};
    ScreenToClient(window, &clientPt);
    const float scale = CurrentDpiScale();
    const float xDip = static_cast<float>(clientPt.x) / scale;
    const float yDip = static_cast<float>(clientPt.y) / scale;

    sidebar_.ClearDropTarget();
    primaryFileList_.SetDropTargetIndex(-1);
    secondaryFileList_.SetDropTargetIndex(-1);

    if (RectContainsPoint(rects_.sidebar, xDip, yDip)) {
        (void)sidebar_.SetDropTargetPoint(xDip, yDip, rects_.sidebar);
    } else if (!tabs_.empty() && ActiveTab().viewKind == ExplorerViewKind::Folder) {
        if (ActiveTab().splitPaneActive && RectContainsPoint(secondaryContentRect_, xDip, yDip)) {
            secondaryFileList_.SetDropTargetIndex(
                secondaryFileList_.HitTestDropFolder(xDip, yDip, secondaryContentRect_));
        } else if (RectContainsPoint(primaryContentRect_, xDip, yDip)) {
            primaryFileList_.SetDropTargetIndex(
                primaryFileList_.HitTestDropFolder(xDip, yDip, primaryContentRect_));
        }
    }
    RequestRepaint();
}

// ============================================================================
// Callback Wiring, Command System & Persistence
// ============================================================================

void WindowShell::WireSubcomponentCallbacks() {
    // --- ExplorerChrome ---
    ExplorerChrome::Callbacks cc{};
    cc.onBack = [this]() { NavigateBack(); };
    cc.onForward = [this]() { NavigateForward(); };
    cc.onUp = [this]() { NavigateUp(); };
    cc.onRefresh = [this]() { RefreshActiveView(); };
    cc.onNavigatePath = [this](const std::wstring& path) {
        if (path.empty() || _wcsicmp(path.c_str(), L"This PC") == 0) {
            NavigateTo(ExplorerViewKind::ThisPc);
            return;
        }
        if (_wcsicmp(path.c_str(), L"Home") == 0) {
            NavigateTo(ExplorerViewKind::Home);
            return;
        }
        if (_wcsicmp(path.c_str(), L"Gallery") == 0) {
            NavigateTo(ExplorerViewKind::Gallery);
            return;
        }
        const auto parsed = ParseNavigationPath(path);
        if (parsed.path.empty()) {
            ShowStatusNotice(parsed.error.empty() ? L"Invalid path." : parsed.error);
            return;
        }
        if (IsDirectoryOnDisk(parsed.path)) {
            NavigateActivePaneFolder(parsed.path, /*pushHistory=*/true);
        } else if (PathExistsOnDisk(parsed.path)) {
            const HWND w = hwnd_.load(std::memory_order_acquire);
            if (w) OpenWithDefaultApplication(w, parsed.path);
        } else {
            ShowStatusNotice(L"Path not found: " + parsed.path);
        }
    };
    cc.onShowBreadcrumbMenu = [this](const std::wstring& parentPath, POINT pt) {
        ShowBreadcrumbSubfolderMenu(parentPath, pt);
    };
    cc.onSelectTab = [this](size_t index) { SelectTab(index); };
    cc.onCloseTab = [this](size_t index) { CloseTab(index); };
    cc.onNewTab = [this]() { CreateTab(ExplorerViewKind::Home, {}, /*activate=*/true); };
    cc.onReorderTab = [this](size_t fromIdx, size_t toIdx) { ReorderTab(fromIdx, toIdx); };
    cc.onTabContextMenu = [this](size_t index, POINT pt) { ShowTabContextMenu(index, pt); };
    cc.onCommand = [this](ExplorerChrome::CommandId id) {
        const auto paths = ActiveSelectedPaths();
        const HWND w = hwnd_.load(std::memory_order_acquire);
        switch (id) {
            case ExplorerChrome::CommandId::Cut:
                ExecuteCopy(paths, /*cut=*/true);
                break;
            case ExplorerChrome::CommandId::Copy:
                ExecuteCopy(paths, /*cut=*/false);
                break;
            case ExplorerChrome::CommandId::Paste:
                if (ActiveTab().viewKind == ExplorerViewKind::Folder) {
                    ExecutePaste(ActivePanePath());
                }
                break;
            case ExplorerChrome::CommandId::Rename:
                if (paths.size() == 1 && ActiveTab().viewKind == ExplorerViewKind::Folder && w) {
                    ActiveFileList().BeginInlineRename(w, ActiveFileListRect(), CurrentDpiScale(), darkTheme_);
                }
                break;
            case ExplorerChrome::CommandId::Share:
                if (!paths.empty() && w && CopyPathsToClipboard(w, paths)) {
                    ShowStatusNotice(L"Copied path(s) to clipboard for sharing.");
                }
                break;
            case ExplorerChrome::CommandId::Delete:
                ExecuteDelete(paths, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
                break;
        }
    };
    cc.onShowNewMenu = [this](POINT pt) { ShowNewMenu(pt); };
    cc.onShowSortMenu = [this](POINT pt) { ShowSortMenu(pt); };
    cc.onShowViewMenu = [this](POINT pt) { ShowViewMenu(pt); };
    cc.onShowMoreMenu = [this](POINT pt) { ShowMoreMenu(pt); };
    cc.onToggleInspector = [this]() {
        SetInspectorMode(inspectorMode_ == InspectorPaneMode::None
                             ? InspectorPaneMode::Details
                             : InspectorPaneMode::None);
    };
    cc.onToggleSplitPane = [this]() { ToggleSplitPane(); };
    cc.onSearchTextChanged = [this](const std::wstring& text) { OnSearchTextChanged(text); };
    cc.onSearchSubmit = [this]() { TriggerSearchNow(); };
    cc.onSearchFocusResults = [this]() {
        const HWND w = hwnd_.load(std::memory_order_acquire);
        if (w) SetFocus(w);
        if (primaryFileList_.ItemCount() > 0) {
            primaryFileList_.SelectIndex(0, true);
            SyncInspectorSelection();
            RequestRepaint();
        }
    };
    cc.onSearchClear = [this]() { ClearSearch(/*restoreLocation=*/true); };
    cc.onToggleSearchScope = [this](bool everywhere) {
        TabState& tab = ActiveTab();
        tab.search.scopeEverywhere = everywhere;
        tab.instantFilteredQuery.clear();
        TriggerSearchNow();
    };
    cc.onToggleSearchChip = [this](ExplorerChrome::SearchChipCategory cat, const std::wstring& val) {
        TabState& tab = ActiveTab();
        auto toggleVal = [](std::wstring& field, const std::wstring& v) {
            field = (field == v) ? std::wstring{} : v;
        };
        if (cat == ExplorerChrome::SearchChipCategory::Type) toggleVal(tab.search.typeChip, val);
        else if (cat == ExplorerChrome::SearchChipCategory::Size) toggleVal(tab.search.sizeChip, val);
        else if (cat == ExplorerChrome::SearchChipCategory::Date) toggleVal(tab.search.dateChip, val);
        tab.instantFilteredQuery.clear();
        TriggerSearchNow();
    };
    cc.onSetDisplayMode = [this](FileDisplayMode mode) {
        TabState& tab = ActiveTab();
        tab.displayMode = mode;
        primaryFileList_.SetDisplayMode(mode);
        secondaryFileList_.SetDisplayMode(mode);
        RequestRepaint();
    };
    cc.onIndexBadgeClick = [this]() {
        if (engineConnectionState_ == EngineConnectionState::Unavailable) {
            engineClient_.RetryConnect();
            ShowStatusNotice(L"Reconnecting to FastFiles Engine\u2026");
        } else {
            settingsDialog_.Show();
        }
    };
    cc.onMinimize = [this]() {
        const HWND w = hwnd_.load(std::memory_order_acquire);
        if (w) ShowWindow(w, SW_MINIMIZE);
    };
    cc.onMaximizeRestore = [this]() {
        const HWND w = hwnd_.load(std::memory_order_acquire);
        if (w) ShowWindow(w, IsZoomed(w) ? SW_RESTORE : SW_MAXIMIZE);
    };
    cc.onClose = [this]() {
        const HWND w = hwnd_.load(std::memory_order_acquire);
        if (w) PostMessageW(w, WM_CLOSE, 0, 0);
    };
    cc.onRequestRepaint = [this]() { RequestRepaint(); };
    chrome_.SetCallbacks(std::move(cc));

    // --- ExplorerSidebar ---
    sidebar_.onNavigate = [this](const SidebarItem& item) {
        if (item.kind == SidebarItemKind::RecycleBin) {
            const HWND w = hwnd_.load(std::memory_order_acquire);
            if (w) ShellExecuteW(w, L"open", L"shell:RecycleBinFolder", nullptr, nullptr, SW_SHOWNORMAL);
            return;
        }
        if (item.kind == SidebarItemKind::Network) {
            const HWND w = hwnd_.load(std::memory_order_acquire);
            if (w) ShellExecuteW(w, L"open", L"shell:NetworkPlacesFolder", nullptr, nullptr, SW_SHOWNORMAL);
            return;
        }
        NavigateTo(item.viewKind, item.path);
    };
    sidebar_.onOpenInNewTab = [this](const SidebarItem& item) {
        CreateTab(item.viewKind, item.path, /*activate=*/true);
    };
    sidebar_.onContextMenu = [this](const SidebarItem& item, POINT pt) {
        ShowSidebarContextMenu(item, pt);
    };

    // --- Primary & Secondary FileListViews ---
    auto wireFileList = [this](FileListView& view, int paneIdx) {
        view.onActivateItem = [this, paneIdx](const ExplorerFileItem& item) {
            const HWND w = hwnd_.load(std::memory_order_acquire);
            if (item.isDirectory) {
                if (ActiveTab().viewKind == ExplorerViewKind::Folder && ActiveTab().splitPaneActive) {
                    ActiveTab().activePaneIndex = paneIdx;
                }
                NavigateActivePaneFolder(item.fullPath, /*pushHistory=*/true);
            } else if (w) {
                if (!OpenWithDefaultApplication(w, item.fullPath)) {
                    ShowStatusNotice(L"Could not open \"" + item.name + L"\".");
                }
            }
        };
        view.onSelectionChanged = [this]() {
            SyncInspectorSelection();
            RequestRepaint();
        };
        view.onSortChanged = [this](ExplorerSortField field, bool asc) {
            TabState& tab = ActiveTab();
            tab.sortField = field;
            tab.sortAscending = asc;
            primaryFileList_.SetSort(field, asc);
            secondaryFileList_.SetSort(field, asc);
            auto items0 = primaryFileList_.Items();
            SortExplorerItems(items0, field, asc);
            primaryFileList_.SetItems(std::move(items0), true);
            if (tab.splitPaneActive) {
                auto items1 = secondaryFileList_.Items();
                SortExplorerItems(items1, field, asc);
                secondaryFileList_.SetItems(std::move(items1), true);
            }
            RequestRepaint();
        };
        view.onStartDrag = [this](const std::vector<std::wstring>& paths) {
            ExecuteDragOut(paths);
        };
        view.onContextMenu = [this, paneIdx](int itemIndex, POINT screenPt) {
            const bool isSearch = (ActiveTab().viewKind == ExplorerViewKind::Search);
            if (!isSearch && ActiveTab().splitPaneActive) {
                ActiveTab().activePaneIndex = paneIdx;
            }
            FileListView& fl = (paneIdx == 1) ? secondaryFileList_ : primaryFileList_;
            if (itemIndex < 0) {
                if (!isSearch) ShowFolderBackgroundMenu(screenPt);
                return;
            }
            const auto paths = fl.SelectedPaths();
            const bool isDir = (static_cast<size_t>(itemIndex) < fl.Items().size()) &&
                               fl.Items()[static_cast<size_t>(itemIndex)].isDirectory;
            ShowItemContextMenu(paths, isDir, screenPt, isSearch, false, false);
        };
        view.onNavigateUp = [this]() { NavigateUp(); };
        view.onRenameItem = [this](const ExplorerFileItem& item, const std::wstring& newNameRaw) {
            std::wstring newName = newNameRaw;
            if (!showFileExtensions_ && !item.isDirectory && !item.extension.empty()) {
                if (ExtractExtensionLower(newName).empty()) {
                    newName += item.extension;
                }
            }
            std::wstring reason;
            if (!IsValidFileName(newName, &reason)) {
                ShowStatusNotice(reason);
                return;
            }
            if (newName == FileNameOf(item.fullPath)) return;
            FileOperationRequest req{};
            req.kind = FileOperationKind::Rename;
            req.sources = {item.fullPath};
            req.destination = item.parentPath;
            req.newName = std::move(newName);
            fileOperations_.Enqueue(std::move(req));
        };
        view.onSearchEverywhere = [this]() {
            TabState& tab = ActiveTab();
            tab.search.scopeEverywhere = true;
            TriggerSearchNow();
        };
        view.onRequestRepaint = [this]() { RequestRepaint(); };
    };
    wireFileList(primaryFileList_, 0);
    wireFileList(secondaryFileList_, 1);

    // --- HomeView ---
    HomeViewCallbacks hc{};
    hc.onOpenFolder = [this](const std::wstring& path) { NavigateTo(ExplorerViewKind::Folder, path); };
    hc.onOpenFile = [this](const std::wstring& path) {
        const HWND w = hwnd_.load(std::memory_order_acquire);
        if (w) OpenWithDefaultApplication(w, path);
    };
    hc.onSelectionChanged = [this](const std::optional<ExplorerFileItem>&) {
        SyncInspectorSelection();
        RequestRepaint();
    };
    hc.onContextMenu = [this](const std::wstring& path, POINT pt) {
        if (!path.empty()) ShowItemContextMenu({path}, IsDirectoryOnDisk(path), pt, false, false, false);
    };
    hc.onTogglePin = [this](const std::wstring& path, bool) { TogglePinFolder(path); };
    hc.onRequestRepaint = [this]() { RequestRepaint(); };
    homeView_.SetCallbacks(std::move(hc));

    // --- ThisPcView ---
    ThisPcViewCallbacks pc{};
    pc.onOpenPath = [this](const std::wstring& path) { NavigateTo(ExplorerViewKind::Folder, path); };
    pc.onOpenDiskMap = [this](const std::wstring& driveRoot) { OpenDiskMap(driveRoot); };
    pc.onSelectionChanged = [this](const std::optional<ExplorerFileItem>&) {
        SyncInspectorSelection();
        RequestRepaint();
    };
    pc.onContextMenu = [this](const std::wstring& path, POINT pt) {
        if (!path.empty()) ShowItemContextMenu({path}, true, pt, false, false, false);
    };
    pc.onRequestRepaint = [this]() { RequestRepaint(); };
    thisPcView_.SetCallbacks(std::move(pc));

    // --- GalleryView ---
    GalleryViewCallbacks gc{};
    gc.onOpenFile = [this](const std::wstring& path) {
        const HWND w = hwnd_.load(std::memory_order_acquire);
        if (w) OpenWithDefaultApplication(w, path);
    };
    gc.onSelectionChanged = [this](const std::optional<ExplorerFileItem>&) {
        SyncInspectorSelection();
        RequestRepaint();
    };
    gc.onQuickLook = [this](const ExplorerFileItem&) { OpenQuickLookForSelection(); };
    gc.onContextMenu = [this](const std::wstring& path, POINT pt) {
        if (!path.empty()) ShowItemContextMenu({path}, false, pt, false, false, false);
    };
    gc.onRequestRepaint = [this]() { RequestRepaint(); };
    galleryView_.SetCallbacks(std::move(gc));

    // --- DiskMapView ---
    DiskMapViewCallbacks dmc{};
    dmc.onPickDrive = [this](POINT pt) { ShowStorageScopePicker(pt); };
    dmc.onRequestScan = [this](const std::wstring& scope) {
        StartStorageScan(scope, /*forceDiskRescan=*/true);
    };
    dmc.onCancelScan = [this]() {
        ++storageScanGeneration_;
        storageScanner_.Cancel();
        diskMapView_.SetScanProgress(false, storageScanner_.FilesScanned(),
                                     storageScanner_.FoldersScanned(), storageScanner_.BytesScanned());
        storageAnalysisView_.SetScanProgress(false, storageScanner_.FilesScanned(),
                                             storageScanner_.FoldersScanned(), storageScanner_.BytesScanned());
        RequestRepaint();
    };
    dmc.onOpenPath = [this](const std::wstring& path, bool isDir) {
        const HWND w = hwnd_.load(std::memory_order_acquire);
        if (isDir) NavigateTo(ExplorerViewKind::Folder, path);
        else if (w) OpenWithDefaultApplication(w, path);
    };
    dmc.onRevealPath = [this](const std::wstring& path, bool isDir) {
        const std::wstring parent = ParentDirectoryOf(path);
        const std::wstring leaf = FileNameOf(path);
        if (!parent.empty()) NavigateTo(ExplorerViewKind::Folder, parent, true, leaf);
        else if (isDir) NavigateTo(ExplorerViewKind::Folder, path, true);
    };
    dmc.onContextMenu = [this](const std::wstring& path, bool isDir, POINT pt) {
        ShowItemContextMenu({path}, isDir, pt, false, /*fromDiskMap=*/true, false);
    };
    dmc.onSelectionChanged = [this](const std::optional<ExplorerFileItem>&) {
        SyncInspectorSelection();
        RequestRepaint();
    };
    dmc.onMetricModeChanged = [this](bool useAlloc) {
        storageAnalysisView_.SetUseAllocated(useAlloc);
        RequestRepaint();
    };
    dmc.onRequestRepaint = [this]() { RequestRepaint(); };
    diskMapView_.SetCallbacks(std::move(dmc));

    // --- StorageAnalysisView ---
    StorageAnalysisViewCallbacks sac{};
    sac.onPickScope = [this](POINT pt) { ShowStorageScopePicker(pt); };
    sac.onRequestScan = [this](const std::wstring& scope) {
        if (ffprotocol::WindowsPathEqual(scope, activeStorageRoot_)) {
            StartStorageScan(scope, /*forceDiskRescan=*/true);
        } else {
            OpenStorageAnalysis(scope);
        }
    };
    sac.onCancelScan = [this]() {
        ++storageScanGeneration_;
        storageScanner_.Cancel();
        diskMapView_.SetScanProgress(false, storageScanner_.FilesScanned(),
                                     storageScanner_.FoldersScanned(), storageScanner_.BytesScanned());
        storageAnalysisView_.SetScanProgress(false, storageScanner_.FilesScanned(),
                                             storageScanner_.FoldersScanned(), storageScanner_.BytesScanned());
        RequestRepaint();
    };
    sac.onOpenDiskMap = [this](const std::wstring& path) { OpenDiskMap(path); };
    sac.onOpenDiskMapExtension = [this](const std::wstring& scope, uint16_t extId) {
        OpenDiskMap(scope, extId);
    };
    sac.onOpenPath = [this](const std::wstring& path, bool isDir) {
        const HWND w = hwnd_.load(std::memory_order_acquire);
        if (isDir) NavigateTo(ExplorerViewKind::Folder, path);
        else if (w) OpenWithDefaultApplication(w, path);
    };
    sac.onRevealPath = [this](const std::wstring& path, bool isDir) {
        const std::wstring parent = ParentDirectoryOf(path);
        const std::wstring leaf = FileNameOf(path);
        if (!parent.empty()) NavigateTo(ExplorerViewKind::Folder, parent, true, leaf);
        else if (isDir) NavigateTo(ExplorerViewKind::Folder, path, true);
    };
    sac.onContextMenu = [this](const std::wstring& path, bool isDir, POINT pt) {
        ShowItemContextMenu({path}, isDir, pt, false, false, /*fromStorage=*/true);
    };
    sac.onSelectionChanged = [this](const std::optional<ExplorerFileItem>&) {
        SyncInspectorSelection();
        RequestRepaint();
    };
    sac.onMetricModeChanged = [this](bool useAlloc) {
        diskMapView_.SetUseAllocated(useAlloc);
        RequestRepaint();
    };
    sac.onRequestRepaint = [this]() { RequestRepaint(); };
    storageAnalysisView_.SetCallbacks(std::move(sac));

    // --- ExplorerInspectorPane ---
    inspectorPane_.onSetMode = [this](InspectorPaneMode mode) { SetInspectorMode(mode); };
    inspectorPane_.onClose = [this]() { SetInspectorMode(InspectorPaneMode::None); };
    inspectorPane_.onOpenItem = [this](const std::wstring& path) {
        const HWND w = hwnd_.load(std::memory_order_acquire);
        if (IsDirectoryOnDisk(path)) NavigateTo(ExplorerViewKind::Folder, path);
        else if (w) OpenWithDefaultApplication(w, path);
    };
    inspectorPane_.onCopyPath = [this](const std::wstring& path) {
        const HWND w = hwnd_.load(std::memory_order_acquire);
        if (w && CopyPathsToClipboard(w, {path})) ShowStatusNotice(L"Copied path to clipboard.");
    };
    inspectorPane_.onCopyText = [this](const std::wstring& text) {
        const HWND w = hwnd_.load(std::memory_order_acquire);
        if (w && CopyTextToClipboard(w, text)) ShowStatusNotice(L"Copied to clipboard.");
    };
    inspectorPane_.onProperties = [this](const std::vector<std::wstring>& paths) {
        ShowItemProperties(paths);
    };
    inspectorPane_.onOpenDiskMap = [this](const std::wstring& path) { OpenDiskMap(path); };
    inspectorPane_.onNavigateLocation = [this](const std::wstring& path) {
        if (!path.empty()) NavigateTo(ExplorerViewKind::Folder, path);
    };
    inspectorPane_.onQuickLook = [this](const std::wstring&) { OpenQuickLookForSelection(); };
    inspectorPane_.onDeleteItems = [this](const std::vector<std::wstring>& paths) {
        ExecuteDelete(paths, /*permanent=*/false);
    };
}

void WindowShell::InitializeCommands() {
    BaselineHandlers handlers{[this](const std::wstring& id) -> CommandHandler {
        return [this, id](const std::vector<std::wstring>& paths) {
            const HWND w = hwnd_.load(std::memory_order_acquire);
            const std::wstring activeDir = (ActiveTab().viewKind == ExplorerViewKind::Folder)
                                               ? ActivePanePath()
                                               : std::wstring{};
            if (id == L"file.new-folder") ExecuteNewFolder(activeDir);
            else if (id == L"file.new-file") ExecuteNewTextFile(activeDir);
            else if (id == L"file.copy") ExecuteCopy(paths, false);
            else if (id == L"file.cut") ExecuteCopy(paths, true);
            else if (id == L"file.paste") ExecutePaste(activeDir);
            else if (id == L"file.duplicate" && !paths.empty() && !activeDir.empty()) {
                QueueTransfer(paths, activeDir, FileOperationKind::Copy);
            } else if (id == L"file.rename" && paths.size() == 1 && w) {
                if (ActiveTab().viewKind == ExplorerViewKind::Folder) {
                    ActiveFileList().BeginInlineRename(w, ActiveFileListRect(), CurrentDpiScale(), darkTheme_);
                }
            } else if (id == L"file.batch-rename") ExecuteBatchRename(paths);
            else if (id == L"file.compress-zip") ExecuteCompressZip(paths);
            else if (id == L"file.extract-here" && paths.size() == 1) ExecuteExtractArchive(paths[0]);
            else if (id == L"file.delete") ExecuteDelete(paths, false);
            else if (id == L"file.delete-permanently") ExecuteDelete(paths, true);
            else if (id == L"file.cancel-operations") fileOperations_.CancelCurrent();
            else if (id == L"file.undo") ExecuteUndo();
            else if (id == L"navigation.back") NavigateBack();
            else if (id == L"navigation.forward") NavigateForward();
            else if (id == L"navigation.home") NavigateTo(ExplorerViewKind::Home);
            else if (id == L"navigation.up") NavigateUp();
            else if (id == L"navigation.refresh") RefreshActiveView();
            else if (id == L"navigation.focus-path") {
                chrome_.FocusAddressBar(ActiveTab().viewKind == ExplorerViewKind::Folder ? ActivePanePath() : L"");
            } else if (id == L"navigation.new-tab") CreateTab(ExplorerViewKind::Home, {}, true);
            else if (id == L"navigation.close-tab") CloseTab(activeTabIndex_);
            else if (id == L"navigation.next-tab") CycleTab(1);
            else if (id == L"navigation.previous-tab") CycleTab(-1);
            else if (id == L"navigation.reopen-tab") ReopenClosedTab();
            else if (id == L"navigation.duplicate-tab") DuplicateTab(activeTabIndex_);
            else if (id == L"navigation.add-bookmark" && !activeDir.empty()) TogglePinFolder(activeDir);
            else if (id == L"navigation.toggle-sidebar") {
                sidebarVisible_ = !sidebarVisible_;
                navigationWorkspace_.State().sidebarCollapsed = !sidebarVisible_;
                navigationWorkspace_.MarkStateDirty();
                UpdateLayout();
                RequestRepaint();
            } else if (id == L"navigation.toggle-dual-pane" || id == L"navigation.toggle-column-view") {
                ToggleSplitPane();
            } else if (id == L"view.toggle-details-pane") {
                SetInspectorMode(inspectorMode_ == InspectorPaneMode::Preview
                                     ? InspectorPaneMode::None
                                     : InspectorPaneMode::Preview);
            } else if (id == L"view.mode.details" || id == L"view.mode.columns") {
                ActiveTab().displayMode = FileDisplayMode::Details;
                primaryFileList_.SetDisplayMode(FileDisplayMode::Details);
                secondaryFileList_.SetDisplayMode(FileDisplayMode::Details);
                RequestRepaint();
            } else if (id == L"view.mode.grid") {
                ActiveTab().displayMode = FileDisplayMode::LargeIcons;
                primaryFileList_.SetDisplayMode(FileDisplayMode::LargeIcons);
                secondaryFileList_.SetDisplayMode(FileDisplayMode::LargeIcons);
                RequestRepaint();
            } else if (id == L"view.sort-menu") {
                ShowSortMenu(DipToScreen(rects_.commandBar.left + 280.0f, rects_.commandBar.bottom));
            } else if (id == L"view.toggle-hidden") {
                settings_.showHiddenFiles = !settings_.showHiddenFiles;
                ffprotocol::SaveSettings(settings_);
                RefreshActiveView();
            } else if (id == L"view.quick-filter" || id == L"search.focus") {
                chrome_.FocusSearchBox(true);
            } else if (id == L"view.quick-look") {
                OpenQuickLookForSelection();
            } else if (id == L"selection.select-all") {
                ActiveFileList().SelectAll();
                SyncInspectorSelection();
                RequestRepaint();
            } else if (id == L"storage.analyze") {
                OpenStorageAnalysis(activeDir.empty() ? DefaultSystemDriveRoot() : activeDir);
            } else if (id == L"item.properties") {
                ShowItemProperties(paths);
            } else if (id == L"item.open" && paths.size() == 1 && w) {
                if (IsDirectoryOnDisk(paths[0])) NavigateTo(ExplorerViewKind::Folder, paths[0]);
                else OpenWithDefaultApplication(w, paths[0]);
            } else if (id == L"item.open-with" && paths.size() == 1 && w) {
                ShowOpenWithPicker(w, paths[0]);
            } else if (id == L"item.copy-path" && w) {
                if (CopyPathsToClipboard(w, paths)) ShowStatusNotice(L"Copied path to clipboard.");
            } else if (id == L"item.copy-relative-path" && w) {
                bool fallback = false;
                const auto rel = PathsRelativeTo(paths, activeDir, fallback);
                if (CopyPathsToClipboard(w, rel)) ShowStatusNotice(L"Copied relative path.");
            } else if (id == L"item.open-containing-folder" && paths.size() == 1) {
                const std::wstring parent = ParentDirectoryOf(paths[0]);
                if (!parent.empty()) NavigateTo(ExplorerViewKind::Folder, parent, true, FileNameOf(paths[0]));
            } else if (id == L"item.reveal-in-explorer" && paths.size() == 1 && w) {
                RevealInExplorer(w, paths[0]);
            } else if (id == L"item.open-terminal" && w) {
                const std::wstring dir = (paths.size() == 1 && IsDirectoryOnDisk(paths[0])) ? paths[0] : activeDir;
                if (!dir.empty()) LaunchTerminalHere(w, dir, settings_.preferredTerminal);
            } else if (id == L"app.toggle-theme") {
                settings_.theme = darkTheme_ ? ffprotocol::ThemePreference::Light
                                             : ffprotocol::ThemePreference::Dark;
                ffprotocol::SaveSettings(settings_);
                ApplyTheme();
            } else if (id == L"app.settings") {
                settingsDialog_.Show();
            }
        };
    }};

    RegisterBaselineCommands(commandRegistry_, handlers);

    // Additional modern Explorer commands
    constexpr SelectionApplicability kAny =
        SelectionKind::Empty | SelectionKind::SingleFile | SelectionKind::SingleFolder |
        SelectionKind::MultipleFiles | SelectionKind::MultipleFolders | SelectionKind::Mixed;
    commandRegistry_.Register({
        L"view.disk-map", L"Open Disk Map (WizTree Treemap)", L"Storage",
        KeyChord{'D', static_cast<uint8_t>(ModifierControl | ModifierShift)}, kAny,
        ShortcutScope::Global, {},
        [this](const std::vector<std::wstring>&) {
            const std::wstring dir = (ActiveTab().viewKind == ExplorerViewKind::Folder) ? ActivePanePath() : L"";
            OpenDiskMap(dir.empty() ? DefaultSystemDriveRoot() : dir);
        }, {}, false});
    commandRegistry_.Register({
        L"view.this-pc", L"This PC", L"Navigation", std::nullopt, kAny, ShortcutScope::Global, {},
        [this](const std::vector<std::wstring>&) { NavigateTo(ExplorerViewKind::ThisPc); }, {}, false});
    commandRegistry_.Register({
        L"view.gallery", L"Gallery", L"Navigation", std::nullopt, kAny, ShortcutScope::Global, {},
        [this](const std::vector<std::wstring>&) { NavigateTo(ExplorerViewKind::Gallery); }, {}, false});
    commandRegistry_.Register({
        L"file.redo", L"Redo Last File Operation", L"File",
        KeyChord{'Y', ModifierControl}, kAny, ShortcutScope::ActiveView, {},
        [this](const std::vector<std::wstring>&) { ExecuteRedo(); }, {}, false});

    const auto shortcutPath = ffprotocol::ShortcutSettingsPath();
    std::error_code ec;
    if (!shortcutPath.empty() && std::filesystem::exists(shortcutPath, ec)) {
        shortcuts_.Load(shortcutPath, commandRegistry_);
    } else {
        shortcuts_.ResetDefaults(commandRegistry_);
    }
}

CommandContext WindowShell::CurrentCommandContext() const {
    CommandContext ctx{};
    const auto items = ActiveSelectedItems();
    std::vector<SelectionItem> sel;
    sel.reserve(items.size());
    for (const auto& item : items) {
        sel.push_back({item.fullPath, item.isDirectory});
    }
    ctx.selectionKind = ClassifySelection(sel);
    const HWND window = hwnd_.load(std::memory_order_acquire);
    ctx.clipboardCompatible = window && HasFilesOnClipboard(window);
    ctx.browseWorkspace = !tabs_.empty() && (ActiveTab().viewKind == ExplorerViewKind::Folder);
    ctx.fileOperationsOutstanding = fileOpOutstanding_;
    return ctx;
}

bool WindowShell::InvokeCommand(const std::wstring& commandId) {
    return commandRegistry_.Invoke(commandId, CurrentCommandContext(), ActiveSelectedPaths());
}

bool WindowShell::IsNativeEditFocused() const noexcept {
    const HWND focused = GetFocus();
    if (!focused) return false;
    return focused == chrome_.AddressEditHwnd() ||
           focused == chrome_.SearchEditHwnd() ||
           focused == primaryFileList_.RenameEditHwnd() ||
           focused == secondaryFileList_.RenameEditHwnd();
}

bool WindowShell::HandleGlobalShortcut(const MSG& msg, bool nativeEditFocused) {
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
    const WPARAM vk = msg.wParam;

    // Command Palette: Ctrl+K or Ctrl+Shift+P
    if ((ctrl && !alt && !shift && vk == 'K') || (ctrl && shift && !alt && vk == 'P')) {
        if (commandPalette_.Visible()) commandPalette_.Hide();
        else commandPalette_.Show(CurrentCommandContext());
        return true;
    }
    // Address bar focus: Ctrl+L or Alt+D or F4
    if ((ctrl && !shift && !alt && vk == 'L') || (!ctrl && !shift && alt && vk == 'D') ||
        (!ctrl && !shift && !alt && vk == VK_F4)) {
        chrome_.FocusAddressBar(ActiveTab().viewKind == ExplorerViewKind::Folder ? ActivePanePath() : L"");
        return true;
    }
    // Search box focus: Ctrl+F or Ctrl+E or F3
    if ((ctrl && !shift && !alt && (vk == 'F' || vk == 'E')) || (!ctrl && !shift && !alt && vk == VK_F3)) {
        chrome_.FocusSearchBox(true);
        return true;
    }
    // Split Pane: Ctrl+Shift+2 or Ctrl+\ (explicitly required!)
    if ((ctrl && shift && !alt && vk == '2') || (ctrl && !shift && !alt && vk == VK_OEM_5)) {
        ToggleSplitPane();
        return true;
    }
    // Details Pane (Alt+Shift+P) & Preview Pane (Alt+P)
    if (!ctrl && shift && alt && vk == 'P') {
        SetInspectorMode(inspectorMode_ == InspectorPaneMode::Details
                             ? InspectorPaneMode::None
                             : InspectorPaneMode::Details);
        return true;
    }
    if (!ctrl && !shift && alt && vk == 'P') {
        SetInspectorMode(inspectorMode_ == InspectorPaneMode::Preview
                             ? InspectorPaneMode::None
                             : InspectorPaneMode::Preview);
        return true;
    }
    // Tabs: Ctrl+T, Ctrl+W, Ctrl+Shift+T, Ctrl+Tab, Ctrl+Shift+Tab
    if (ctrl && !shift && !alt && vk == 'T') { CreateTab(ExplorerViewKind::Home, {}, true); return true; }
    if (ctrl && shift && !alt && vk == 'T') { ReopenClosedTab(); return true; }
    if (ctrl && !shift && !alt && vk == 'W') { CloseTab(activeTabIndex_); return true; }
    if (ctrl && !alt && vk == VK_TAB) { CycleTab(shift ? -1 : 1); return true; }
    // Alt+Left / Alt+Right / Alt+Up / Alt+Home
    if (!ctrl && !shift && alt && vk == VK_LEFT) { NavigateBack(); return true; }
    if (!ctrl && !shift && alt && vk == VK_RIGHT) { NavigateForward(); return true; }
    if (!ctrl && !shift && alt && vk == VK_UP) { NavigateUp(); return true; }
    if (!ctrl && !shift && alt && vk == VK_HOME) { NavigateTo(ExplorerViewKind::Home); return true; }
    // Settings: Ctrl+,
    if (ctrl && !shift && !alt && vk == VK_OEM_COMMA) { settingsDialog_.Show(); return true; }
    // Toggle Theme: F9
    if (!ctrl && !shift && !alt && vk == VK_F9) { InvokeCommand(L"app.toggle-theme"); return true; }
    // Toggle Sidebar: Ctrl+B
    if (ctrl && !shift && !alt && vk == 'B') { InvokeCommand(L"navigation.toggle-sidebar"); return true; }
    // Toggle Hidden Files: Ctrl+H
    if (ctrl && !shift && !alt && vk == 'H') { InvokeCommand(L"view.toggle-hidden"); return true; }
    // Disk Map: Ctrl+Shift+D, Storage Analysis: Ctrl+Shift+S
    if (ctrl && shift && !alt && vk == 'D') {
        const std::wstring dir = (ActiveTab().viewKind == ExplorerViewKind::Folder) ? ActivePanePath() : L"";
        OpenDiskMap(dir.empty() ? DefaultSystemDriveRoot() : dir);
        return true;
    }
    if (ctrl && shift && !alt && vk == 'S') {
        const std::wstring dir = (ActiveTab().viewKind == ExplorerViewKind::Folder) ? ActivePanePath() : L"";
        OpenStorageAnalysis(dir.empty() ? DefaultSystemDriveRoot() : dir);
        return true;
    }
    // Refresh: F5 or Ctrl+R
    if ((!ctrl && !shift && !alt && vk == VK_F5) || (ctrl && !shift && !alt && vk == 'R')) {
        RefreshActiveView();
        return true;
    }

    if (nativeEditFocused) {
        return false;
    }

    // Active-view shortcuts (only when no native EDIT has focus).
    if (!ctrl && !shift && !alt && vk == VK_SPACE) {
        if (ActiveTab().viewKind != ExplorerViewKind::Folder || !ActiveFileList().HasActiveTypeAhead()) {
            OpenQuickLookForSelection();
            return true;
        }
    }
    if (ctrl && !shift && !alt && vk == VK_RETURN && ActiveTab().viewKind == ExplorerViewKind::Search) {
        // Ctrl+Enter in Search -> Open file location
        const auto items = ActiveSelectedItems();
        if (items.size() == 1 && !items[0].parentPath.empty()) {
            NavigateTo(ExplorerViewKind::Folder, items[0].parentPath, true, FileNameOf(items[0].fullPath));
            return true;
        }
    }
    if (!ctrl && !shift && alt && vk == VK_RETURN) {
        ShowItemProperties(ActiveSelectedPaths());
        return true;
    }
    if (!ctrl && !shift && !alt && vk == VK_F2) {
        const HWND w = hwnd_.load(std::memory_order_acquire);
        if (ActiveTab().viewKind == ExplorerViewKind::Folder && ActiveFileList().SelectedCount() == 1 && w) {
            ActiveFileList().BeginInlineRename(w, ActiveFileListRect(), CurrentDpiScale(), darkTheme_);
            return true;
        }
    }
    if (ctrl && shift && !alt && vk == 'N' && ActiveTab().viewKind == ExplorerViewKind::Folder) {
        ExecuteNewFolder(ActivePanePath());
        return true;
    }
    if (ctrl && !shift && !alt && vk == 'C') { ExecuteCopy(ActiveSelectedPaths(), false); return true; }
    if (ctrl && !shift && !alt && vk == 'X') { ExecuteCopy(ActiveSelectedPaths(), true); return true; }
    if (ctrl && !shift && !alt && vk == 'V' && ActiveTab().viewKind == ExplorerViewKind::Folder) {
        ExecutePaste(ActivePanePath());
        return true;
    }
    if (ctrl && shift && !alt && vk == 'C') {
        const HWND w = hwnd_.load(std::memory_order_acquire);
        const auto paths = ActiveSelectedPaths();
        if (w && !paths.empty() && CopyPathsToClipboard(w, paths)) {
            ShowStatusNotice(L"Copied path to clipboard.");
        }
        return true;
    }
    if (ctrl && shift && !alt && vk == 'R') { ExecuteBatchRename(ActiveSelectedPaths()); return true; }
    if (ctrl && !shift && !alt && vk == 'Z') { ExecuteUndo(); return true; }
    if (ctrl && !shift && !alt && vk == 'Y') { ExecuteRedo(); return true; }
    if (!ctrl && !alt && vk == VK_DELETE) {
        const auto paths = ActiveSelectedPaths();
        if (!paths.empty()) {
            ExecuteDelete(paths, shift);
            return true;
        }
    }
    if (!ctrl && !shift && !alt && vk == VK_ESCAPE) {
        if (quickLook_.IsOpen()) {
            quickLook_.Close();
            return true;
        }
        if (ActiveTab().viewKind == ExplorerViewKind::Search) {
            ClearSearch(/*restoreLocation=*/true);
            return true;
        }
        if (fileOpOutstanding_) {
            fileOperations_.CancelCurrent();
            return true;
        }
    }
    return false;
}

void WindowShell::RefreshDrivesAsync() {
    drivesRefreshThread_.request_stop();
    const HWND targetHwnd = hwnd_.load(std::memory_order_acquire);
    if (!targetHwnd) return;
    drivesRefreshThread_ = std::jthread([targetHwnd](std::stop_token st) {
        if (st.stop_requested()) return;
        auto drives = QueryAllDriveMetadata();
        if (st.stop_requested() || !targetHwnd) return;
        auto* payload = new DrivesReadyPayload{std::move(drives)};
        if (!PostMessageW(targetHwnd, WM_APP_DRIVES_READY, 0, reinterpret_cast<LPARAM>(payload))) {
            delete payload;
        }
    });
}

std::vector<std::wstring> WindowShell::PinnedFolderPaths() const {
    std::vector<std::wstring> paths;
    const auto& bookmarks = navigationWorkspace_.State().bookmarks;
    paths.reserve(bookmarks.size());
    for (const auto& bm : bookmarks) {
        if (!bm.path.empty()) paths.push_back(bm.path);
    }
    return paths;
}

bool WindowShell::IsFolderPinned(const std::wstring& path) const {
    for (const auto& bm : navigationWorkspace_.State().bookmarks) {
        if (ffprotocol::WindowsPathEqual(bm.path, path)) return true;
    }
    return false;
}

void WindowShell::TogglePinFolder(const std::wstring& path) {
    if (path.empty()) return;
    const auto& bookmarks = navigationWorkspace_.State().bookmarks;
    for (size_t i = 0; i < bookmarks.size(); ++i) {
        if (ffprotocol::WindowsPathEqual(bookmarks[i].path, path)) {
            navigationWorkspace_.RemoveBookmark(i);
            navigationWorkspace_.FlushState();
            RefreshPinnedAndHomeViews();
            ShowStatusNotice(L"Unpinned from Quick Access.");
            return;
        }
    }
    navigationWorkspace_.AddBookmark(path, FileNameOf(path));
    navigationWorkspace_.FlushState();
    RefreshPinnedAndHomeViews();
    ShowStatusNotice(L"Pinned to Quick Access.");
}

void WindowShell::RefreshPinnedAndHomeViews() {
    const auto pinned = PinnedFolderPaths();
    const auto recents = navigationWorkspace_.RecentFoldersForHome(12);
    sidebar_.Refresh(pinned);
    homeView_.PopulateDefaults(pinned, recents);
    RequestRepaint();
}

void WindowShell::SaveAndApplySettings() {
    ffprotocol::SaveSettings(settings_);
    engineClient_.ReloadIndexingConfig();
    compactMode_ = (settings_.density == ffprotocol::DensityPreference::Compact);
    primaryFileList_.SetCompactMode(compactMode_);
    secondaryFileList_.SetCompactMode(compactMode_);
    ApplyTheme();
    RefreshActiveView();
}

void WindowShell::SaveSessionState() {
    const HWND window = hwnd_.load(std::memory_order_acquire);
    if (window && IsWindow(window)) {
        WINDOWPLACEMENT wp{};
        wp.length = sizeof(wp);
        if (GetWindowPlacement(window, &wp)) {
            const RECT& r = wp.rcNormalPosition;
            navigationWorkspace_.SetWindowGeometry(
                r.left, r.top, r.right - r.left, r.bottom - r.top,
                IsZoomed(window) != FALSE);
        }
    }
    navigationWorkspace_.State().sidebarCollapsed = !sidebarVisible_;
    navigationWorkspace_.FlushState();
}

// ============================================================================
// Window Procedure (Mica Alt Custom Frame + Isolated View Input Dispatch)
// ============================================================================

LRESULT CALLBACK WindowShell::WndProcThunk(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    WindowShell* self = reinterpret_cast<WindowShell*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<WindowShell*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self) {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    return self->HandleMessage(hwnd, message, wParam, lParam);
}

LRESULT WindowShell::HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_ERASEBKGND: {
            if (micaActive_ && !UiSystemHighContrast()) {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                FillRect(reinterpret_cast<HDC>(wParam), &rc,
                         static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            }
            return 1;
        }

        case WM_NCCALCSIZE: {
            if (wParam == TRUE) {
                auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
                const LONG origTop = params->rgrc[0].top;
                const LRESULT defRes = DefWindowProcW(hwnd, message, wParam, lParam);
                if (defRes != 0) return defRes;
                params->rgrc[0].top = origTop;
                if (IsZoomed(hwnd)) {
                    const int frameY = GetSystemMetrics(SM_CYFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
                    params->rgrc[0].top += frameY;
                    APPBARDATA abd{};
                    abd.cbSize = sizeof(abd);
                    if ((SHAppBarMessage(ABM_GETSTATE, &abd) & ABS_AUTOHIDE) != 0) {
                        params->rgrc[0].bottom -= 2;
                    }
                }
                return 0;
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_NCHITTEST: {
            const LRESULT defHit = DefWindowProcW(hwnd, message, wParam, lParam);
            if (defHit == HTLEFT || defHit == HTRIGHT || defHit == HTBOTTOM ||
                defHit == HTBOTTOMLEFT || defHit == HTBOTTOMRIGHT) {
                return defHit;
            }

            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ScreenToClient(hwnd, &pt);
            const float scale = CurrentDpiScale();
            const float xDip = static_cast<float>(pt.x) / scale;
            const float yDip = static_cast<float>(pt.y) / scale;
            const bool isMax = (IsZoomed(hwnd) != FALSE);

            if (!isMax && yDip >= 0.0f && yDip < 6.0f) {
                const float wDip = renderer_.DipWidth();
                if (xDip < 12.0f) return HTTOPLEFT;
                if (xDip > wDip - 12.0f) return HTTOPRIGHT;
                return HTTOP;
            }

            return chrome_.HitTestNonClient(xDip, yDip, rects_, isMax);
        }

        case WM_NCMOUSEMOVE: {
            if (wParam == HTMAXBUTTON) {
                if (!ncMouseTracking_) {
                    TRACKMOUSEEVENT tme{sizeof(tme), TME_NONCLIENT | TME_LEAVE, hwnd, 0};
                    TrackMouseEvent(&tme);
                    ncMouseTracking_ = true;
                }
                if (!chrome_.MaximizeHovered()) {
                    chrome_.SetMaximizeHovered(true);
                    RequestRepaint();
                }
            } else if (chrome_.MaximizeHovered()) {
                chrome_.SetMaximizeHovered(false);
                RequestRepaint();
            }
            // Let DefWindowProcW run so Windows 11 Snap Layouts flyout triggers on HTMAXBUTTON!
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_NCMOUSELEAVE: {
            ncMouseTracking_ = false;
            if (chrome_.MaximizeHovered() || chrome_.MaximizePressed()) {
                chrome_.SetMaximizeHovered(false);
                chrome_.SetMaximizePressed(false);
                RequestRepaint();
            }
            return 0;
        }

        case WM_NCLBUTTONDOWN: {
            if (wParam == HTMAXBUTTON) {
                chrome_.SetMaximizePressed(true);
                RequestRepaint();
                return 0;
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_NCLBUTTONUP: {
            if (wParam == HTMAXBUTTON) {
                const bool wasPressed = chrome_.MaximizePressed();
                chrome_.SetMaximizePressed(false);
                RequestRepaint();
                if (wasPressed) {
                    PostMessageW(hwnd, WM_SYSCOMMAND, IsZoomed(hwnd) ? SC_RESTORE : SC_MAXIMIZE, 0);
                }
                return 0;
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            const float scale = CurrentDpiScale();
            mmi->ptMinTrackSize.x = static_cast<LONG>(640.0f * scale);
            mmi->ptMinTrackSize.y = static_cast<LONG>(440.0f * scale);
            return 0;
        }

        case WM_SIZE: {
            if (wParam == SIZE_MINIMIZED) {
                renderer_.TrimMemory();
                return 0;
            }
            const UINT w = LOWORD(lParam);
            const UINT h = HIWORD(lParam);
            if (w > 0 && h > 0) {
                renderer_.Resize(w, h);
                UpdateLayout();
                commandPalette_.Reposition();
                RequestRepaint();
            }
            return 0;
        }

        case WM_DPICHANGED: {
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            SetWindowPos(hwnd, nullptr,
                         suggested->left, suggested->top,
                         suggested->right - suggested->left,
                         suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            renderer_.ApplyDpi();
            if (iconCache_) iconCache_->Flush();
            if (thumbnailCache_) thumbnailCache_->Flush();
            diskMapView_.ClearDeviceResources();
            storageAnalysisView_.ClearDeviceResources();
            settingsDialog_.OnDpiChanged();
            commandPalette_.OnDpiChanged();
            UpdateLayout();
            RequestRepaint();
            return 0;
        }

        case WM_ACTIVATE: {
            windowActive_ = (LOWORD(wParam) != WA_INACTIVE);
            if (!windowActive_) {
                chrome_.SetMaximizeHovered(false);
                chrome_.SetMaximizePressed(false);
            }
            RequestRepaint();
            return 0;
        }

        case WM_SETTINGCHANGE:
        case WM_THEMECHANGED:
        case WM_DWMCOLORIZATIONCOLORCHANGED: {
            ApplyTheme();
            return 0;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            if (micaActive_ && !UiSystemHighContrast() && hdc != nullptr) {
                FillRect(hdc, &ps.rcPaint, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            }
            Render();
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            HWND editHwnd = reinterpret_cast<HWND>(lParam);
            if (HBRUSH br = chrome_.HandleCtlColorEdit(hdc, editHwnd)) {
                return reinterpret_cast<LRESULT>(br);
            }
            HBRUSH renameBrush = nullptr;
            if (primaryFileList_.HandleCtlColorEdit(hdc, editHwnd, &renameBrush, darkTheme_) && renameBrush) {
                return reinterpret_cast<LRESULT>(renameBrush);
            }
            if (secondaryFileList_.HandleCtlColorEdit(hdc, editHwnd, &renameBrush, darkTheme_) && renameBrush) {
                return reinterpret_cast<LRESULT>(renameBrush);
            }
            if (LRESULT pal = commandPalette_.HandleCtlColor(message, wParam, lParam); pal != 0) {
                return pal;
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_CTLCOLORLISTBOX: {
            if (LRESULT pal = commandPalette_.HandleCtlColor(message, wParam, lParam); pal != 0) {
                return pal;
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_DRAWITEM: {
            if (commandPalette_.HandleDrawItem(lParam)) {
                return TRUE;
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_COMMAND: {
            if (chrome_.HandleCommand(wParam, lParam)) return 0;
            if (commandPalette_.HandleOwnerCommand(wParam, lParam)) return 0;
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_SETCURSOR: {
            if (LOWORD(lParam) != HTCLIENT) {
                return DefWindowProcW(hwnd, message, wParam, lParam);
            }
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            const float scale = CurrentDpiScale();
            const float xDip = static_cast<float>(pt.x) / scale;
            const float yDip = static_cast<float>(pt.y) / scale;

            HCURSOR cursor = LoadCursorW(nullptr, IDC_ARROW);
            if (pointerOwner_ == PointerOwner::SidebarSplitter ||
                pointerOwner_ == PointerOwner::InspectorSplitter ||
                RectContainsPoint(rects_.sidebarSplitter, xDip, yDip) ||
                RectContainsPoint(rects_.inspectorSplitter, xDip, yDip)) {
                cursor = LoadCursorW(nullptr, IDC_SIZEWE);
            } else if (inspectorMode_ != InspectorPaneMode::None &&
                       RectContainsPoint(rects_.inspector, xDip, yDip) &&
                       inspectorPane_.WantsHandCursor()) {
                cursor = LoadCursorW(nullptr, IDC_HAND);
            } else if (!tabs_.empty() && RectContainsPoint(rects_.content, xDip, yDip)) {
                const TabState& tab = ActiveTab();
                if (tab.viewKind == ExplorerViewKind::Folder) {
                    if (tab.splitPaneActive && RectContainsPoint(secondaryContentRect_, xDip, yDip)) {
                        cursor = secondaryFileList_.GetCursorForPoint(xDip, yDip, secondaryContentRect_);
                    } else {
                        cursor = primaryFileList_.GetCursorForPoint(xDip, yDip, primaryContentRect_);
                    }
                } else if (tab.viewKind == ExplorerViewKind::Search) {
                    cursor = primaryFileList_.GetCursorForPoint(xDip, yDip, rects_.content);
                } else if (tab.viewKind == ExplorerViewKind::DiskMap) {
                    cursor = diskMapView_.GetCursorForPoint(xDip, yDip);
                } else if (tab.viewKind == ExplorerViewKind::StorageAnalysis) {
                    cursor = storageAnalysisView_.GetCursorForPoint(xDip, yDip);
                }
            }
            SetCursor(cursor ? cursor : LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        }

        case WM_CAPTURECHANGED: {
            pointerOwner_ = PointerOwner::None;
            KillTimer(hwnd, kTimerMarqueeScroll);
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (!mouseTracking_) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                mouseTracking_ = true;
            }
            const float scale = CurrentDpiScale();
            const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
            const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;

            // Active splitter drags
            if (pointerOwner_ == PointerOwner::SidebarSplitter) {
                sidebarWidthDip_ = std::clamp(xDip, 180.0f, 360.0f);
                UpdateLayout();
                RequestRepaint();
                return 0;
            }
            if (pointerOwner_ == PointerOwner::InspectorSplitter) {
                inspectorWidthDip_ = std::clamp(renderer_.DipWidth() - xDip, 260.0f, 440.0f);
                UpdateLayout();
                RequestRepaint();
                return 0;
            }

            bool dirty = false;
            const TabState& tab = ActiveTab();

            // Captured pointer routes exclusively to its owning control.
            if (pointerOwner_ != PointerOwner::None) {
                switch (pointerOwner_) {
                    case PointerOwner::Chrome:
                        dirty = chrome_.OnMouseMove(xDip, yDip);
                        break;
                    case PointerOwner::Sidebar:
                        dirty = sidebar_.OnMouseMove(xDip, yDip, rects_.sidebar);
                        break;
                    case PointerOwner::Inspector:
                        dirty = inspectorPane_.OnMouseMove(xDip, yDip, rects_.inspector);
                        break;
                    case PointerOwner::PrimaryFileList:
                        dirty = primaryFileList_.OnMouseMove(xDip, yDip, primaryContentRect_, wParam);
                        break;
                    case PointerOwner::SecondaryFileList:
                        dirty = secondaryFileList_.OnMouseMove(xDip, yDip, secondaryContentRect_, wParam);
                        break;
                    case PointerOwner::Home:
                        dirty = homeView_.OnMouseMove(xDip, yDip);
                        break;
                    case PointerOwner::ThisPc:
                        dirty = thisPcView_.OnMouseMove(xDip, yDip);
                        break;
                    case PointerOwner::Gallery:
                        dirty = galleryView_.OnMouseMove(xDip, yDip);
                        break;
                    case PointerOwner::DiskMap:
                        dirty = diskMapView_.OnMouseMove(xDip, yDip);
                        break;
                    case PointerOwner::StorageAnalysis:
                        dirty = storageAnalysisView_.OnMouseMove(xDip, yDip);
                        break;
                    default:
                        break;
                }
                if (dirty) RequestRepaint();
                return 0;
            }

            // Uncaptured hover dispatch with strict view isolation.
            dirty |= chrome_.OnMouseMove(xDip, yDip);

            if (RectContainsPoint(rects_.sidebar, xDip, yDip)) {
                dirty |= sidebar_.OnMouseMove(xDip, yDip, rects_.sidebar);
            } else {
                sidebar_.OnMouseLeave();
            }

            if (inspectorMode_ != InspectorPaneMode::None &&
                RectContainsPoint(rects_.inspector, xDip, yDip)) {
                dirty |= inspectorPane_.OnMouseMove(xDip, yDip, rects_.inspector);
            } else {
                inspectorPane_.OnMouseLeave();
            }

            if (RectContainsPoint(rects_.content, xDip, yDip)) {
                switch (tab.viewKind) {
                    case ExplorerViewKind::Home:
                        dirty |= homeView_.OnMouseMove(xDip, yDip);
                        break;
                    case ExplorerViewKind::ThisPc:
                        dirty |= thisPcView_.OnMouseMove(xDip, yDip);
                        break;
                    case ExplorerViewKind::Gallery:
                        dirty |= galleryView_.OnMouseMove(xDip, yDip);
                        break;
                    case ExplorerViewKind::Folder:
                        if (tab.splitPaneActive && RectContainsPoint(secondaryContentRect_, xDip, yDip)) {
                            primaryFileList_.OnMouseLeave();
                            dirty |= secondaryFileList_.OnMouseMove(xDip, yDip, secondaryContentRect_, wParam);
                        } else {
                            secondaryFileList_.OnMouseLeave();
                            dirty |= primaryFileList_.OnMouseMove(xDip, yDip, primaryContentRect_, wParam);
                        }
                        break;
                    case ExplorerViewKind::Search:
                        dirty |= primaryFileList_.OnMouseMove(xDip, yDip, rects_.content, wParam);
                        break;
                    case ExplorerViewKind::DiskMap:
                        dirty |= diskMapView_.OnMouseMove(xDip, yDip);
                        break;
                    case ExplorerViewKind::StorageAnalysis:
                        dirty |= storageAnalysisView_.OnMouseMove(xDip, yDip);
                        break;
                }
            } else {
                switch (tab.viewKind) {
                    case ExplorerViewKind::Home: dirty |= homeView_.OnMouseLeave(); break;
                    case ExplorerViewKind::ThisPc: dirty |= thisPcView_.OnMouseLeave(); break;
                    case ExplorerViewKind::Gallery: dirty |= galleryView_.OnMouseLeave(); break;
                    case ExplorerViewKind::Folder:
                        primaryFileList_.OnMouseLeave();
                        secondaryFileList_.OnMouseLeave();
                        break;
                    case ExplorerViewKind::Search:
                        primaryFileList_.OnMouseLeave();
                        break;
                    case ExplorerViewKind::DiskMap: dirty |= diskMapView_.OnMouseLeave(); break;
                    case ExplorerViewKind::StorageAnalysis: dirty |= storageAnalysisView_.OnMouseLeave(); break;
                }
            }

            if (dirty) RequestRepaint();
            return 0;
        }

        case WM_MOUSELEAVE: {
            mouseTracking_ = false;
            bool dirty = chrome_.OnMouseLeave();
            sidebar_.OnMouseLeave();
            inspectorPane_.OnMouseLeave();
            primaryFileList_.OnMouseLeave();
            secondaryFileList_.OnMouseLeave();
            dirty |= homeView_.OnMouseLeave();
            dirty |= thisPcView_.OnMouseLeave();
            dirty |= galleryView_.OnMouseLeave();
            dirty |= diskMapView_.OnMouseLeave();
            dirty |= storageAnalysisView_.OnMouseLeave();
            if (dirty) RequestRepaint();
            return 0;
        }

        case WM_LBUTTONDOWN: {
            const float scale = CurrentDpiScale();
            const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
            const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;
            const bool ctrl = (wParam & MK_CONTROL) != 0;
            const bool shift = (wParam & MK_SHIFT) != 0;

            if (commandPalette_.Visible()) {
                commandPalette_.Hide();
            }
            if (chrome_.IsEditingAddress() && !RectContainsPoint(rects_.navBar, xDip, yDip)) {
                chrome_.CancelAddressEdit(/*restoreOwnerFocus=*/true);
            }
            if (primaryFileList_.IsRenaming()) primaryFileList_.CommitInlineRename();
            if (secondaryFileList_.IsRenaming()) secondaryFileList_.CommitInlineRename();

            SetFocus(hwnd);

            // Splitters first
            if (RectContainsPoint(rects_.sidebarSplitter, xDip, yDip)) {
                pointerOwner_ = PointerOwner::SidebarSplitter;
                SetCapture(hwnd);
                return 0;
            }
            if (inspectorMode_ != InspectorPaneMode::None &&
                RectContainsPoint(rects_.inspectorSplitter, xDip, yDip)) {
                pointerOwner_ = PointerOwner::InspectorSplitter;
                SetCapture(hwnd);
                return 0;
            }

            // Chrome zones (tab bar, nav bar, command bar, search strip, status bar)
            if (RectContainsPoint(rects_.tabBar, xDip, yDip) ||
                RectContainsPoint(rects_.navBar, xDip, yDip) ||
                RectContainsPoint(rects_.commandBar, xDip, yDip) ||
                RectContainsPoint(rects_.searchStrip, xDip, yDip) ||
                RectContainsPoint(rects_.statusBar, xDip, yDip)) {
                if (chrome_.OnLButtonDown(xDip, yDip)) {
                    pointerOwner_ = PointerOwner::Chrome;
                    SetCapture(hwnd);
                    RequestRepaint();
                }
                return 0;
            }

            // Sidebar
            if (RectContainsPoint(rects_.sidebar, xDip, yDip)) {
                if (sidebar_.OnLButtonDown(xDip, yDip, rects_.sidebar)) {
                    pointerOwner_ = PointerOwner::Sidebar;
                    SetCapture(hwnd);
                    RequestRepaint();
                }
                return 0;
            }

            // Inspector pane
            if (inspectorMode_ != InspectorPaneMode::None &&
                RectContainsPoint(rects_.inspector, xDip, yDip)) {
                if (inspectorPane_.OnLButtonDown(xDip, yDip, rects_.inspector)) {
                    pointerOwner_ = PointerOwner::Inspector;
                    SetCapture(hwnd);
                    RequestRepaint();
                }
                return 0;
            }

            // Active content view (strictly isolated!)
            if (RectContainsPoint(rects_.content, xDip, yDip)) {
                TabState& tab = ActiveTab();
                switch (tab.viewKind) {
                    case ExplorerViewKind::Home:
                        if (homeView_.OnLButtonDown(xDip, yDip, ctrl, shift)) {
                            pointerOwner_ = PointerOwner::Home;
                            SetCapture(hwnd);
                            RequestRepaint();
                        }
                        break;
                    case ExplorerViewKind::ThisPc:
                        if (thisPcView_.OnLButtonDown(xDip, yDip, ctrl, shift)) {
                            pointerOwner_ = PointerOwner::ThisPc;
                            SetCapture(hwnd);
                            RequestRepaint();
                        }
                        break;
                    case ExplorerViewKind::Gallery:
                        if (galleryView_.OnLButtonDown(xDip, yDip, ctrl, shift)) {
                            pointerOwner_ = PointerOwner::Gallery;
                            SetCapture(hwnd);
                            RequestRepaint();
                        }
                        break;
                    case ExplorerViewKind::Folder:
                        if (tab.splitPaneActive && RectContainsPoint(secondaryContentRect_, xDip, yDip)) {
                            if (tab.activePaneIndex != 1) {
                                tab.activePaneIndex = 1;
                                UpdateWindowTitle();
                                sidebar_.SetActiveDestination(ExplorerViewKind::Folder, tab.secondaryPath);
                            }
                            const bool dirty = secondaryFileList_.OnLButtonDown(
                                xDip, yDip, secondaryContentRect_, ctrl, shift);
                            if (dirty || secondaryFileList_.IsCapturingPointer()) {
                                pointerOwner_ = PointerOwner::SecondaryFileList;
                                SetCapture(hwnd);
                                if (secondaryFileList_.IsCapturingPointer()) {
                                    SetTimer(hwnd, kTimerMarqueeScroll, kMarqueeScrollIntervalMs, nullptr);
                                }
                                RequestRepaint();
                            }
                        } else {
                            if (tab.activePaneIndex != 0) {
                                tab.activePaneIndex = 0;
                                UpdateWindowTitle();
                                sidebar_.SetActiveDestination(ExplorerViewKind::Folder, tab.currentPath);
                            }
                            const bool dirty = primaryFileList_.OnLButtonDown(
                                xDip, yDip, primaryContentRect_, ctrl, shift);
                            if (dirty || primaryFileList_.IsCapturingPointer()) {
                                pointerOwner_ = PointerOwner::PrimaryFileList;
                                SetCapture(hwnd);
                                if (primaryFileList_.IsCapturingPointer()) {
                                    SetTimer(hwnd, kTimerMarqueeScroll, kMarqueeScrollIntervalMs, nullptr);
                                }
                                RequestRepaint();
                            }
                        }
                        break;
                    case ExplorerViewKind::Search: {
                        const bool dirty = primaryFileList_.OnLButtonDown(
                            xDip, yDip, rects_.content, ctrl, shift);
                        if (dirty || primaryFileList_.IsCapturingPointer()) {
                            pointerOwner_ = PointerOwner::PrimaryFileList;
                            SetCapture(hwnd);
                            if (primaryFileList_.IsCapturingPointer()) {
                                SetTimer(hwnd, kTimerMarqueeScroll, kMarqueeScrollIntervalMs, nullptr);
                            }
                            RequestRepaint();
                        }
                        break;
                    }
                    case ExplorerViewKind::DiskMap:
                        if (diskMapView_.OnLButtonDown(xDip, yDip)) {
                            pointerOwner_ = PointerOwner::DiskMap;
                            SetCapture(hwnd);
                            RequestRepaint();
                        }
                        break;
                    case ExplorerViewKind::StorageAnalysis:
                        if (storageAnalysisView_.OnLButtonDown(xDip, yDip)) {
                            pointerOwner_ = PointerOwner::StorageAnalysis;
                            SetCapture(hwnd);
                            RequestRepaint();
                        }
                        break;
                }
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            const float scale = CurrentDpiScale();
            const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
            const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;
            const bool ctrl = (wParam & MK_CONTROL) != 0;
            const bool shift = (wParam & MK_SHIFT) != 0;

            const PointerOwner owner = pointerOwner_;
            pointerOwner_ = PointerOwner::None;
            KillTimer(hwnd, kTimerMarqueeScroll);
            if (GetCapture() == hwnd) {
                ReleaseCapture();
            }

            bool dirty = false;
            switch (owner) {
                case PointerOwner::Chrome:
                    dirty = chrome_.OnLButtonUp(xDip, yDip);
                    break;
                case PointerOwner::Sidebar:
                    dirty = sidebar_.OnLButtonUp(xDip, yDip);
                    break;
                case PointerOwner::Inspector:
                    dirty = inspectorPane_.OnLButtonUp(xDip, yDip);
                    break;
                case PointerOwner::PrimaryFileList:
                    dirty = primaryFileList_.OnLButtonUp(xDip, yDip, primaryContentRect_, ctrl, shift);
                    break;
                case PointerOwner::SecondaryFileList:
                    dirty = secondaryFileList_.OnLButtonUp(xDip, yDip, secondaryContentRect_, ctrl, shift);
                    break;
                case PointerOwner::Home:
                    dirty = homeView_.OnLButtonUp(xDip, yDip);
                    break;
                case PointerOwner::ThisPc:
                    dirty = thisPcView_.OnLButtonUp(xDip, yDip);
                    break;
                case PointerOwner::Gallery:
                    dirty = galleryView_.OnLButtonUp(xDip, yDip);
                    break;
                case PointerOwner::DiskMap:
                    dirty = diskMapView_.OnLButtonUp(xDip, yDip);
                    break;
                case PointerOwner::StorageAnalysis:
                    dirty = storageAnalysisView_.OnLButtonUp(xDip, yDip);
                    break;
                default:
                    break;
            }
            if (dirty) RequestRepaint();
            return 0;
        }

        case WM_LBUTTONDBLCLK: {
            const float scale = CurrentDpiScale();
            const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
            const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;

            if (RectContainsPoint(rects_.sidebar, xDip, yDip)) {
                if (sidebar_.OnLButtonDblClk(xDip, yDip, rects_.sidebar)) RequestRepaint();
                return 0;
            }
            if (RectContainsPoint(rects_.content, xDip, yDip)) {
                const TabState& tab = ActiveTab();
                switch (tab.viewKind) {
                    case ExplorerViewKind::Home:
                        if (homeView_.OnLButtonDblClk(xDip, yDip)) RequestRepaint();
                        break;
                    case ExplorerViewKind::ThisPc:
                        if (thisPcView_.OnLButtonDblClk(xDip, yDip)) RequestRepaint();
                        break;
                    case ExplorerViewKind::Gallery:
                        if (galleryView_.OnLButtonDblClk(xDip, yDip)) RequestRepaint();
                        break;
                    case ExplorerViewKind::Folder:
                        if (tab.splitPaneActive && RectContainsPoint(secondaryContentRect_, xDip, yDip)) {
                            if (secondaryFileList_.OnLButtonDblClk(xDip, yDip, secondaryContentRect_)) RequestRepaint();
                        } else {
                            if (primaryFileList_.OnLButtonDblClk(xDip, yDip, primaryContentRect_)) RequestRepaint();
                        }
                        break;
                    case ExplorerViewKind::Search:
                        if (primaryFileList_.OnLButtonDblClk(xDip, yDip, rects_.content)) RequestRepaint();
                        break;
                    case ExplorerViewKind::DiskMap:
                        if (diskMapView_.OnLButtonDblClk(xDip, yDip)) RequestRepaint();
                        break;
                    case ExplorerViewKind::StorageAnalysis:
                        if (storageAnalysisView_.OnLButtonDblClk(xDip, yDip)) RequestRepaint();
                        break;
                }
            }
            return 0;
        }

        case WM_MBUTTONUP: {
            const float scale = CurrentDpiScale();
            const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
            const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;

            if (RectContainsPoint(rects_.tabBar, xDip, yDip)) {
                if (chrome_.OnMButtonUp(xDip, yDip)) RequestRepaint();
                return 0;
            }
            if (RectContainsPoint(rects_.sidebar, xDip, yDip)) {
                if (sidebar_.OnMButtonUp(xDip, yDip, rects_.sidebar)) RequestRepaint();
                return 0;
            }
            return 0;
        }

        case WM_RBUTTONDOWN: {
            const float scale = CurrentDpiScale();
            const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
            const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;
            if (RectContainsPoint(rects_.content, xDip, yDip)) {
                TabState& tab = ActiveTab();
                if (tab.viewKind == ExplorerViewKind::Folder) {
                    if (tab.splitPaneActive && RectContainsPoint(secondaryContentRect_, xDip, yDip)) {
                        tab.activePaneIndex = 1;
                        if (secondaryFileList_.OnRButtonDown(xDip, yDip, secondaryContentRect_)) RequestRepaint();
                    } else {
                        tab.activePaneIndex = 0;
                        if (primaryFileList_.OnRButtonDown(xDip, yDip, primaryContentRect_)) RequestRepaint();
                    }
                } else if (tab.viewKind == ExplorerViewKind::Search) {
                    if (primaryFileList_.OnRButtonDown(xDip, yDip, rects_.content)) RequestRepaint();
                } else if (tab.viewKind == ExplorerViewKind::DiskMap) {
                    if (diskMapView_.OnRButtonDown(xDip, yDip)) RequestRepaint();
                } else if (tab.viewKind == ExplorerViewKind::StorageAnalysis) {
                    if (storageAnalysisView_.OnRButtonDown(xDip, yDip)) RequestRepaint();
                }
            }
            return 0;
        }

        case WM_RBUTTONUP: {
            const float scale = CurrentDpiScale();
            const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
            const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;
            const POINT screenPt = DipToScreen(xDip, yDip);

            if (RectContainsPoint(rects_.tabBar, xDip, yDip)) {
                chrome_.OnRButtonUp(xDip, yDip);
                return 0;
            }
            if (RectContainsPoint(rects_.sidebar, xDip, yDip)) {
                sidebar_.OnRButtonUp(xDip, yDip, rects_.sidebar, screenPt);
                return 0;
            }
            if (RectContainsPoint(rects_.content, xDip, yDip)) {
                const TabState& tab = ActiveTab();
                switch (tab.viewKind) {
                    case ExplorerViewKind::Home:
                        homeView_.OnRButtonUp(xDip, yDip, screenPt);
                        break;
                    case ExplorerViewKind::ThisPc:
                        thisPcView_.OnRButtonUp(xDip, yDip, screenPt);
                        break;
                    case ExplorerViewKind::Gallery:
                        galleryView_.OnRButtonUp(xDip, yDip, screenPt);
                        break;
                    case ExplorerViewKind::Folder:
                        if (tab.splitPaneActive && RectContainsPoint(secondaryContentRect_, xDip, yDip)) {
                            secondaryFileList_.OnRButtonUp(xDip, yDip, secondaryContentRect_, screenPt);
                        } else {
                            primaryFileList_.OnRButtonUp(xDip, yDip, primaryContentRect_, screenPt);
                        }
                        break;
                    case ExplorerViewKind::Search:
                        primaryFileList_.OnRButtonUp(xDip, yDip, rects_.content, screenPt);
                        break;
                    case ExplorerViewKind::DiskMap:
                        diskMapView_.OnRButtonUp(xDip, yDip, screenPt);
                        break;
                    case ExplorerViewKind::StorageAnalysis:
                        storageAnalysisView_.OnRButtonUp(xDip, yDip, screenPt);
                        break;
                }
            }
            return 0;
        }

        case WM_XBUTTONUP: {
            const WORD btn = GET_XBUTTON_WPARAM(wParam);
            if (btn == XBUTTON1) { NavigateBack(); return TRUE; }
            if (btn == XBUTTON2) { NavigateForward(); return TRUE; }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_MOUSEWHEEL: {
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ScreenToClient(hwnd, &pt);
            const float scale = CurrentDpiScale();
            const float xDip = static_cast<float>(pt.x) / scale;
            const float yDip = static_cast<float>(pt.y) / scale;
            const int wheelDelta = GET_WHEEL_DELTA_WPARAM(wParam);

            bool dirty = false;
            if (RectContainsPoint(rects_.sidebar, xDip, yDip)) {
                dirty = sidebar_.OnMouseWheel(xDip, yDip, static_cast<float>(wheelDelta), rects_.sidebar);
            } else if (inspectorMode_ != InspectorPaneMode::None &&
                       RectContainsPoint(rects_.inspector, xDip, yDip)) {
                dirty = inspectorPane_.OnMouseWheel(xDip, yDip, static_cast<float>(wheelDelta), rects_.inspector);
            } else if (RectContainsPoint(rects_.content, xDip, yDip)) {
                const TabState& tab = ActiveTab();
                switch (tab.viewKind) {
                    case ExplorerViewKind::Home:
                        dirty = homeView_.OnMouseWheel(xDip, yDip, wheelDelta);
                        break;
                    case ExplorerViewKind::ThisPc:
                        dirty = thisPcView_.OnMouseWheel(xDip, yDip, wheelDelta);
                        break;
                    case ExplorerViewKind::Gallery:
                        dirty = galleryView_.OnMouseWheel(xDip, yDip, wheelDelta);
                        break;
                    case ExplorerViewKind::Folder:
                        if (tab.splitPaneActive && RectContainsPoint(secondaryContentRect_, xDip, yDip)) {
                            dirty = secondaryFileList_.OnMouseWheel(wheelDelta, xDip, yDip, secondaryContentRect_);
                        } else {
                            dirty = primaryFileList_.OnMouseWheel(wheelDelta, xDip, yDip, primaryContentRect_);
                        }
                        break;
                    case ExplorerViewKind::Search:
                        dirty = primaryFileList_.OnMouseWheel(wheelDelta, xDip, yDip, rects_.content);
                        break;
                    case ExplorerViewKind::DiskMap:
                        dirty = diskMapView_.OnMouseWheel(xDip, yDip, wheelDelta);
                        break;
                    case ExplorerViewKind::StorageAnalysis:
                        dirty = storageAnalysisView_.OnMouseWheel(xDip, yDip, wheelDelta);
                        break;
                }
            }
            if (dirty) RequestRepaint();
            return 0;
        }

        case WM_KEYDOWN: {
            if (IsNativeEditFocused()) {
                return DefWindowProcW(hwnd, message, wParam, lParam);
            }
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const TabState& tab = ActiveTab();
            bool handled = false;
            switch (tab.viewKind) {
                case ExplorerViewKind::Home:
                    handled = homeView_.OnKeyDown(static_cast<UINT>(wParam));
                    break;
                case ExplorerViewKind::ThisPc:
                    handled = thisPcView_.OnKeyDown(static_cast<UINT>(wParam));
                    break;
                case ExplorerViewKind::Gallery:
                    handled = galleryView_.OnKeyDown(static_cast<UINT>(wParam));
                    break;
                case ExplorerViewKind::Folder:
                    handled = ActiveFileList().OnKeyDown(wParam, ctrl, shift);
                    break;
                case ExplorerViewKind::Search:
                    handled = primaryFileList_.OnKeyDown(wParam, ctrl, shift);
                    break;
                case ExplorerViewKind::DiskMap:
                    handled = diskMapView_.OnKeyDown(wParam, ctrl, shift);
                    break;
                case ExplorerViewKind::StorageAnalysis:
                    handled = storageAnalysisView_.OnKeyDown(wParam, ctrl, shift);
                    break;
            }
            if (handled) {
                RequestRepaint();
                return 0;
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_CHAR: {
            if (IsNativeEditFocused()) {
                return DefWindowProcW(hwnd, message, wParam, lParam);
            }
            const TabState& tab = ActiveTab();
            if (tab.viewKind == ExplorerViewKind::Folder || tab.viewKind == ExplorerViewKind::Search) {
                if (ActiveFileList().OnChar(static_cast<wchar_t>(wParam))) {
                    SetTimer(hwnd, kTimerTypeAheadClear, kTypeAheadCheckIntervalMs, nullptr);
                    RequestRepaint();
                    return 0;
                }
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_TIMER: {
            if (wParam == kTimerSearchDebounce) {
                KillTimer(hwnd, kTimerSearchDebounce);
                TriggerSearchNow();
                return 0;
            }
            if (wParam == kTimerStatusNoticeClear) {
                KillTimer(hwnd, kTimerStatusNoticeClear);
                statusNotice_.clear();
                statusNoticeUntilMs_ = 0;
                RequestRepaint();
                return 0;
            }
            if (wParam == kTimerMarqueeScroll) {
                bool moved = false;
                if (pointerOwner_ == PointerOwner::PrimaryFileList) {
                    moved = primaryFileList_.TickMarqueeAutoScroll(primaryContentRect_);
                } else if (pointerOwner_ == PointerOwner::SecondaryFileList) {
                    moved = secondaryFileList_.TickMarqueeAutoScroll(secondaryContentRect_);
                } else {
                    KillTimer(hwnd, kTimerMarqueeScroll);
                }
                if (moved) RequestRepaint();
                return 0;
            }
            if (wParam == kTimerTypeAheadClear) {
                const uint64_t now = GetTickCount64();
                const bool c0 = primaryFileList_.ClearExpiredTypeAhead(now);
                const bool c1 = secondaryFileList_.ClearExpiredTypeAhead(now);
                if (!primaryFileList_.HasActiveTypeAhead() && !secondaryFileList_.HasActiveTypeAhead()) {
                    KillTimer(hwnd, kTimerTypeAheadClear);
                }
                if (c0 || c1) RequestRepaint();
                return 0;
            }
            if (wParam == kTimerTreemapRebake) {
                KillTimer(hwnd, kTimerTreemapRebake);
                RequestRepaint();
                return 0;
            }
            return 0;
        }

        // --- Async & Background Completion Messages ---

        case WM_APP_ICON_READY:
        case WM_APP_THUMBNAIL_READY: {
            RequestRepaint();
            return 0;
        }

        case WM_APP_GALLERY_ITEMS_READY: {
            if (galleryView_.ConsumePendingResults()) {
                RequestRepaint();
            }
            return 0;
        }

        case WM_APP_SNAPSHOT_UPDATED: {
            snapshotRefreshPosted_.store(false, std::memory_order_release);
            RefreshVisibleFolderPanesFromSnapshot();
            RequestRepaint();
            return 0;
        }

        case WM_APP_ENGINE_STATUS: {
            engineConnectionState_ = static_cast<EngineConnectionState>(wParam);
            privilegedPathActive_ = (lParam != 0);
            settingsDialog_.SetEngineActive(privilegedPathActive_);
            RequestRepaint();
            return 0;
        }

        case WM_APP_DIRECTORY_ERROR: {
            std::unique_ptr<DirectoryErrorMsgPayload> payload(
                reinterpret_cast<DirectoryErrorMsgPayload*>(lParam));
            if (payload && ActiveTab().viewKind == ExplorerViewKind::Folder &&
                ffprotocol::WindowsPathEqual(ActivePanePath(), payload->path)) {
                if (payload->reason == ffprotocol::DirectoryErrorReason::AccessDenied) {
                    ActiveFileList().SetLoading(false);
                    ActiveFileList().SetEmptyState(L"Access is denied.");
                } else if (payload->reason == ffprotocol::DirectoryErrorReason::NoLongerAvailable) {
                    ActiveFileList().SetLoading(false);
                    ActiveFileList().SetEmptyState(L"This folder is no longer available.");
                }
                RequestRepaint();
            }
            return 0;
        }

        case WM_APP_LOCAL_FOLDER_READY: {
            std::unique_ptr<LocalFolderPayload> payload(reinterpret_cast<LocalFolderPayload*>(lParam));
            if (!payload) return 0;

            const auto& genAtomic = (payload->paneIndex == 1) ? secondaryFallbackGen_ : primaryFallbackGen_;
            if (payload->generation != genAtomic.load(std::memory_order_acquire)) return 0;

            const TabState& tab = ActiveTab();
            if (tab.viewKind != ExplorerViewKind::Folder) return 0;
            const std::wstring expectedPath = (payload->paneIndex == 1) ? tab.secondaryPath : tab.currentPath;
            if (!ffprotocol::WindowsPathEqual(expectedPath, payload->path)) return 0;

            FileListView& fl = (payload->paneIndex == 1) ? secondaryFileList_ : primaryFileList_;
            if (payload->directory &&
                payload->directory->status == ffprotocol::DirectoryEnumerationStatus::Success) {
                ApplyDirectoryEntriesToPane(payload->paneIndex, payload->path, *payload->directory,
                                            payload->preserveSelection, payload->selectName);
            } else {
                fl.SetLoading(false);
                if (payload->directory &&
                    payload->directory->status == ffprotocol::DirectoryEnumerationStatus::AccessDenied) {
                    fl.SetEmptyState(L"Access is denied.");
                } else {
                    fl.SetEmptyState(L"This folder could not be opened.");
                }
                RequestRepaint();
            }
            return 0;
        }

        case WM_APP_FOLDER_AGGREGATE: {
            std::unique_ptr<ffprotocol::FolderAggregateResultV2Payload> payload(
                reinterpret_cast<ffprotocol::FolderAggregateResultV2Payload*>(lParam));
            if (!payload) return 0;

            const auto it = pendingAggregates_.find(payload->requestId);
            if (it == pendingAggregates_.end()) return 0;
            const PendingAggregateInfo meta = it->second;
            if (payload->status != ffprotocol::FolderAggregateStatus::Pending) {
                pendingAggregates_.erase(it);
            }

            if (payload->status == ffprotocol::FolderAggregateStatus::Resolved ||
                payload->status == ffprotocol::FolderAggregateStatus::Incomplete) {
                bool updated = false;
                if (meta.paneIndex == 0) {
                    updated = primaryFileList_.UpdateFolderSize(
                        meta.folderPath, payload->totalSizeBytes, payload->itemCount);
                } else if (meta.paneIndex == 1) {
                    updated = secondaryFileList_.UpdateFolderSize(
                        meta.folderPath, payload->totalSizeBytes, payload->itemCount);
                }
                const bool allocComplete = (payload->allocatedBytesTotalCount > 0 &&
                                            payload->allocatedBytesKnownCount == payload->allocatedBytesTotalCount);
                inspectorPane_.UpdateFolderAggregate(
                    meta.folderPath, payload->totalSizeBytes, payload->itemCount,
                    payload->totalAllocatedSizeBytes, allocComplete);
                if (updated || meta.forInspector) {
                    RequestRepaint();
                }
            }
            return 0;
        }

        case WM_APP_PREVIEW_READY: {
            std::unique_ptr<PreviewReadyPayload> payload(reinterpret_cast<PreviewReadyPayload*>(lParam));
            if (payload && payload->requestId == activePreviewRequestId_) {
                inspectorPane_.SetPreviewResult(payload->result);
                RequestRepaint();
            }
            return 0;
        }

        case WM_APP_INDEXED_SEARCH_RESULT: {
            std::unique_ptr<IndexedSearchPayload> payload(reinterpret_cast<IndexedSearchPayload*>(lParam));
            if (!payload || payload->generation != searchGeneration_) return 0;

            TabState& tab = ActiveTab();
            if (tab.viewKind != ExplorerViewKind::Search) return 0;

            const auto& resp = payload->response;
            const bool everywhere = tab.search.scopeEverywhere || tab.preSearchPath.empty();
            if (resp.status == ffprotocol::IndexedSearchStatus::Unavailable ||
                (resp.candidates.empty() && (!engineClient_.HasPersistentCoverage() || !everywhere))) {
                // Seamless automatic fallback to local + snapshot search (covers
                // drives/folders not yet reached by BackgroundVolumeCrawler)!
                const std::wstring combined = BuildCombinedSearchQuery(tab.search);
                StartLocalFallbackSearch(payload->generation, combined, everywhere,
                                         everywhere ? std::wstring{} : tab.preSearchPath);
                return 0;
            }
            if (resp.status == ffprotocol::IndexedSearchStatus::Cancelled) {
                return 0;
            }

            const std::wstring combined = BuildCombinedSearchQuery(tab.search);
            const auto parsedQ = ffsearch::ParseQuery(combined, ffsearch::FilterRegistry::WithDefaults());

            std::vector<ExplorerFileItem> items;
            items.reserve(resp.candidates.size());
            for (const auto& cand : resp.candidates) {
                items.push_back(IndexedCandidateToExplorerItem(cand, parsedQ.primaryTerm, showFileExtensions_));
            }

            tab.search.searching = false;
            tab.search.resultCount = items.size();
            tab.search.truncated = resp.truncated;
            tab.search.elapsedMs = static_cast<double>(GetTickCount64() - searchStartMs_);

            primaryFileList_.SetLoading(false);
            if (items.empty()) {
                primaryFileList_.SetEmptyState(
                    L"No items match \"" + tab.search.query + L"\"",
                    tab.search.scopeEverywhere ? std::wstring{} : L"Search Everywhere");
            }
            primaryFileList_.SetItems(std::move(items), /*preserveSelection=*/false);
            SyncInspectorSelection();
            RequestRepaint();
            return 0;
        }

        case WM_APP_LOCAL_SEARCH_RESULT: {
            std::unique_ptr<LocalSearchPayload> payload(reinterpret_cast<LocalSearchPayload*>(lParam));
            if (!payload || payload->generation != searchGeneration_) return 0;

            TabState& tab = ActiveTab();
            if (tab.viewKind != ExplorerViewKind::Search) return 0;

            std::vector<ExplorerFileItem> items;
            items.reserve(payload->results.size());
            for (const auto& r : payload->results) {
                items.push_back(SearchResultToExplorerItem(r, showFileExtensions_));
            }

            tab.search.searching = false;
            tab.search.resultCount = items.size();
            tab.search.truncated = payload->truncated;
            tab.search.elapsedMs = payload->elapsedMs;

            primaryFileList_.SetLoading(false);
            if (items.empty()) {
                primaryFileList_.SetEmptyState(
                    L"No items match \"" + tab.search.query + L"\"",
                    tab.search.scopeEverywhere ? std::wstring{} : L"Search Everywhere");
            }
            primaryFileList_.SetItems(std::move(items), /*preserveSelection=*/false);
            SyncInspectorSelection();
            RequestRepaint();
            return 0;
        }

        case WM_APP_STORAGE_PROGRESS: {
            std::unique_ptr<StorageProgressPayload> payload(reinterpret_cast<StorageProgressPayload*>(lParam));
            if (!payload || payload->generation != storageScanGeneration_) return 0;

            const bool stillScanning = !(payload->snapshot && payload->snapshot->scanComplete) &&
                                       storageScanner_.IsScanning();
            if (payload->snapshot) {
                activeStorageTree_ = payload->snapshot;
                if (payload->snapshot->scanComplete) {
                    const std::wstring cacheRoot = payload->snapshot->rootPath.empty()
                                                       ? activeStorageRoot_
                                                       : payload->snapshot->rootPath;
                    CacheStorageTree(cacheRoot, payload->snapshot);
                }
                diskMapView_.SetTree(activeStorageTree_);
                storageAnalysisView_.SetTree(activeStorageTree_);
            }
            diskMapView_.SetScanProgress(stillScanning, payload->filesScanned,
                                         payload->foldersScanned, payload->totalBytes);
            storageAnalysisView_.SetScanProgress(stillScanning, payload->filesScanned,
                                                 payload->foldersScanned, payload->totalBytes);
            if (!stillScanning) {
                SyncInspectorSelection();
            }
            RequestRepaint();
            return 0;
        }

        case WM_APP_STORAGE_SNAPSHOT_READY: {
            std::unique_ptr<StorageSnapshotReadyPayload> payload(
                reinterpret_cast<StorageSnapshotReadyPayload*>(lParam));
            if (!payload || payload->generation != storageScanGeneration_) return 0;

            if (payload->status == ffprotocol::StorageSnapshotStatus::Ready &&
                payload->tree && payload->tree->nodes.size() > 1) {
                activeStorageTree_ = payload->tree;
                activeStorageRoot_ = payload->tree->rootPath.empty()
                                         ? payload->scopePath
                                         : payload->tree->rootPath;
                CacheStorageTree(activeStorageRoot_, activeStorageTree_);
                diskMapView_.SetTree(activeStorageTree_);
                storageAnalysisView_.SetTree(activeStorageTree_);
                const auto& root = activeStorageTree_->nodes[0];
                diskMapView_.SetScanProgress(false, root.fileCount, root.folderCount, root.logicalBytes);
                storageAnalysisView_.SetScanProgress(false, root.fileCount, root.folderCount, root.logicalBytes);
                SyncInspectorSelection();
                RequestRepaint();
            } else {
                StartParallelDiskScan(payload->generation, payload->scopePath);
            }
            return 0;
        }

        case WM_APP_DRIVES_READY: {
            std::unique_ptr<DrivesReadyPayload> payload(reinterpret_cast<DrivesReadyPayload*>(lParam));
            if (payload) {
                sidebar_.SetDrives(payload->drives);
                thisPcView_.SetDrives(payload->drives);
                storageAnalysisView_.SetDrives(payload->drives);
                RequestRepaint();
            }
            return 0;
        }

        case WM_APP_ARCHIVE_DONE: {
            std::unique_ptr<ArchiveOperationResult> payload(reinterpret_cast<ArchiveOperationResult*>(lParam));
            if (payload) {
                ShowStatusNotice(payload->summary.empty()
                                     ? (payload->succeeded ? L"Archive operation completed." : L"Archive operation failed.")
                                     : payload->summary);
                RefreshActiveView();
            }
            return 0;
        }

        case WM_APP_FILE_OPERATION_CONFLICT: {
            std::unique_ptr<FileOperationConflictQuestionRef> posted(
                reinterpret_cast<FileOperationConflictQuestionRef*>(lParam));
            if (posted && *posted) {
                const ConflictDecision decision = ShowConflictDialog(hwnd, (*posted)->source, (*posted)->destination);
                {
                    std::lock_guard<std::mutex> lock((*posted)->mutex);
                    (*posted)->decision = decision;
                    (*posted)->answered = true;
                }
                (*posted)->answeredCondition.notify_one();
            }
            return 0;
        }

        case WM_APP_FILE_OPERATION_EVENT: {
            std::unique_ptr<FileOperationEvent> ev(reinterpret_cast<FileOperationEvent*>(lParam));
            if (!ev) return 0;

            RetainLastOperationFailures(lastOperationFailures_, *ev);
            if (ev->kind == FileOperationEventKind::Queued ||
                ev->kind == FileOperationEventKind::Started ||
                ev->kind == FileOperationEventKind::Progress) {
                fileOpOutstanding_ = true;
            } else if (ev->kind == FileOperationEventKind::Completed ||
                       ev->kind == FileOperationEventKind::Cancelled) {
                fileOpOutstanding_ = fileOperations_.HasOutstandingWork();

                if (ev->undoToken != 0) {
                    const auto uIt = pendingUndos_.find(ev->undoToken);
                    if (uIt != pendingUndos_.end()) {
                        if (ev->kind == FileOperationEventKind::Completed && ev->failures.empty()) {
                            redoStack_.push_back(std::move(uIt->second));
                        } else {
                            // Restore undo entry if undo failed/cancelled.
                            operationHistory_.Push(std::move(uIt->second));
                        }
                        pendingUndos_.erase(uIt);
                    }
                } else if (ev->kind == FileOperationEventKind::Completed && ev->reversibleOperation) {
                    operationHistory_.Push(std::move(*ev->reversibleOperation));
                    redoStack_.clear();
                }

                if (ev->kind == FileOperationEventKind::Completed && ev->clearsCutClipboard) {
                    WriteClipboardPerformedDropEffect(DROPEFFECT_MOVE, ev->cutClipboardSequence);
                    localCutPaths_.clear();
                    localClipboardCut_ = false;
                }

                // Surface crisp non-blocking status bar notice (NEVER touches window title!).
                if (!ev->failures.empty()) {
                    ShowStatusNotice(DescribeFileOperationFailure(ev->failures.front().error));
                } else if (ev->kind == FileOperationEventKind::Cancelled) {
                    ShowStatusNotice(L"Operation cancelled.");
                } else if (ev->completed > 0) {
                    const std::wstring countStr = std::to_wstring(ev->completed) +
                                                  (ev->completed == 1 ? L" item" : L" items");
                    switch (ev->operation) {
                        case FileOperationKind::Copy:   ShowStatusNotice(L"Copied " + countStr); break;
                        case FileOperationKind::Move:   ShowStatusNotice(L"Moved " + countStr); break;
                        case FileOperationKind::Delete: ShowStatusNotice(L"Deleted " + countStr); break;
                        case FileOperationKind::Rename:
                        case FileOperationKind::BatchRename:
                            ShowStatusNotice(L"Renamed " + countStr);
                            break;
                        case FileOperationKind::Restore: ShowStatusNotice(L"Restored " + countStr); break;
                        default: break;
                    }
                }

                if (ev->kind == FileOperationEventKind::Completed && ev->completed > 0) {
                    InvalidateLocalSearchCache();
                }

                // Refresh active folder view (and select newly created item for inline rename!).
                if (ActiveTab().viewKind == ExplorerViewKind::Folder) {
                    const bool isCreate = (ev->operation == FileOperationKind::CreateFolder ||
                                           ev->operation == FileOperationKind::CreateFile) &&
                                          ev->createdPaths.size() == 1;
                    const std::wstring createdLeaf = isCreate ? FileNameOf(ev->createdPaths[0]) : std::wstring{};
                    const std::wstring createdDir = isCreate ? ev->destinationDirectory : std::wstring{};

                    if (isCreate && ffprotocol::WindowsPathEqual(ActiveTab().currentPath, createdDir)) {
                        StartLocalFolderFallback(0, ActiveTab().currentPath, /*preserveSelection=*/false, createdLeaf);
                    } else {
                        LoadFolderIntoPane(0, ActiveTab().currentPath, /*preserveSelection=*/true);
                    }
                    if (ActiveTab().splitPaneActive && !ActiveTab().secondaryPath.empty()) {
                        if (isCreate && ffprotocol::WindowsPathEqual(ActiveTab().secondaryPath, createdDir)) {
                            StartLocalFolderFallback(1, ActiveTab().secondaryPath, /*preserveSelection=*/false, createdLeaf);
                        } else {
                            LoadFolderIntoPane(1, ActiveTab().secondaryPath, /*preserveSelection=*/true);
                        }
                    }
                } else if (ActiveTab().viewKind == ExplorerViewKind::Search && ev->completed > 0) {
                    TriggerSearchNow();
                }
            }
            RequestRepaint();
            return 0;
        }

        case WM_CLOSE: {
            SaveSessionState();
            DestroyWindow(hwnd);
            return 0;
        }

        case WM_DESTROY: {
            ShutdownAll();
            PostQuitMessage(0);
            return 0;
        }

        default:
            return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

} // namespace ffui
