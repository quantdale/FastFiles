#include "ExplorerSidebar.h"

#include "ExtendedPath.h"
#include "UiStyle.h"

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <knownfolders.h>
#include <shlobj.h>
#include <unordered_set>
#include <utility>
#include <wrl/client.h>

namespace ffui {
namespace {

constexpr float kItemRowHeight = 32.0f;
constexpr float kItemRowGap = 2.0f;
constexpr float kSeparatorHeight = 11.0f;
constexpr float kSectionHeaderHeight = 24.0f;
constexpr float kTopPadding = 6.0f;
constexpr float kBottomPadding = 8.0f;
constexpr float kPillMarginLeft = 8.0f;
constexpr float kPillMarginRight = 8.0f;
constexpr float kPillMarginRightScroll = 12.0f;
constexpr float kPillRadius = UiMetrics::kRadiusControl;
constexpr float kAccentPillWidth = 3.0f;
constexpr float kAccentPillHeight = 16.0f;
constexpr float kAccentPillRadius = 1.5f;
constexpr float kIconSize = 16.0f;
constexpr float kChevronWidth = 18.0f;
constexpr float kIndentStep = 12.0f;
constexpr int kMaxVisualIndentDepth = 8;
constexpr int kMaxTreeDepth = 12;
constexpr size_t kMaxExpandedChildFolders = 256;
constexpr size_t kMaxScanEntries = 8192;
constexpr float kScrollbarMinThumb = 28.0f;
constexpr float kScrollbarRestWidth = 3.0f;
constexpr float kScrollbarHoverWidth = 6.0f;
constexpr float kScrollbarHitWidth = 12.0f;
constexpr float kWheelScrollStep = 96.0f;

// Canonical Windows 11 Segoe Fluent Icons / Segoe MDL2 Assets codepoints.
constexpr wchar_t kGlyphHome = L'\uE80F';
constexpr wchar_t kGlyphGallery = L'\uE91B';
constexpr wchar_t kGlyphDesktop = L'\uE7F4';
constexpr wchar_t kGlyphDownloads = L'\uE896';
constexpr wchar_t kGlyphDocuments = L'\uE8A5';
constexpr wchar_t kGlyphPictures = L'\uE8B9';
constexpr wchar_t kGlyphMusic = L'\uE8D6';
constexpr wchar_t kGlyphVideos = L'\uE714';
constexpr wchar_t kGlyphPin = L'\uE718';
constexpr wchar_t kGlyphDiskMap = L'\uF0E2';
constexpr wchar_t kGlyphStorageAnalysis = L'\uEB05';
constexpr wchar_t kGlyphThisPc = L'\uE7F4';
constexpr wchar_t kGlyphDrive = L'\uEDA2';
constexpr wchar_t kGlyphFolder = L'\uE8B7';
constexpr wchar_t kGlyphChevronRight = L'\uE76C';
constexpr wchar_t kGlyphChevronDown = L'\uE70D';
constexpr wchar_t kGlyphNetwork = L'\uE774';
constexpr wchar_t kGlyphRecycleBin = L'\uE74D';

constexpr wchar_t kRecycleBinShellPath[] = L"shell:RecycleBinFolder";
constexpr wchar_t kNetworkShellPath[] = L"shell:NetworkPlacesFolder";

bool IsShellUri(const std::wstring& path) {
    return path.size() >= 6 && _wcsnicmp(path.c_str(), L"shell:", 6) == 0;
}

std::wstring CleanDisplayPath(const std::wstring& path) {
    if (path.empty() || IsShellUri(path)) {
        return path;
    }
    std::wstring clean = StripExtendedLengthPrefix(path);
    while (clean.size() > 3 && clean.back() == L'\\') {
        clean.pop_back();
    }
    if (clean.size() == 2 && std::iswalpha(clean[0]) != 0 && clean[1] == L':') {
        clean.push_back(L'\\');
    }
    return clean;
}

std::wstring NormalizePathForCompare(const std::wstring& path) {
    if (path.empty()) {
        return {};
    }
    std::wstring normalized = CleanDisplayPath(path);
    for (wchar_t& ch : normalized) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return normalized;
}

std::wstring ExtractLeafName(const std::wstring& path, const std::vector<DriveMetadata>& drives) {
    const std::wstring clean = CleanDisplayPath(path);
    if (clean.empty()) {
        return {};
    }
    if (clean.size() == 3 && std::iswalpha(clean[0]) != 0 && clean[1] == L':' && clean[2] == L'\\') {
        if (const DriveMetadata* drive = FindDriveMetadataForPath(drives, clean)) {
            return drive->DisplayName();
        }
        return clean.substr(0, 2);
    }
    const size_t pos = clean.find_last_of(L'\\');
    if (pos != std::wstring::npos && pos + 1 < clean.size()) {
        return clean.substr(pos + 1);
    }
    return clean;
}

std::wstring ResolveKnownFolderPath(REFKNOWNFOLDERID folderId) {
    PWSTR rawPath = nullptr;
    // KF_FLAG_DONT_VERIFY avoids probing or hydrating redirected OneDrive folders.
    const HRESULT hr = SHGetKnownFolderPath(folderId, KF_FLAG_DONT_VERIFY, nullptr, &rawPath);
    std::wstring result;
    if (SUCCEEDED(hr) && rawPath != nullptr && rawPath[0] != L'\0') {
        result = CleanDisplayPath(rawPath);
    }
    if (rawPath != nullptr) {
        CoTaskMemFree(rawPath);
    }
    return result;
}

std::vector<std::pair<std::wstring, std::wstring>> EnumerateImmediateSubfolders(const std::wstring& directoryPath) {
    std::vector<std::pair<std::wstring, std::wstring>> subfolders;
    if (directoryPath.empty() || IsShellUri(directoryPath)) {
        return subfolders;
    }

    const std::wstring cleanDir = CleanDisplayPath(directoryPath);
    std::wstring pattern = ExtendedLengthPath(cleanDir);
    if (pattern.empty()) {
        return subfolders;
    }
    if (pattern.back() != L'\\') {
        pattern.push_back(L'\\');
    }
    pattern.push_back(L'*');

    DWORD prevErrorMode = 0;
    const BOOL modeChanged = SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &prevErrorMode);

    WIN32_FIND_DATAW ffd{};
    HANDLE hFind = FindFirstFileExW(
        pattern.c_str(),
        FindExInfoBasic,
        &ffd,
        FindExSearchNameMatch,
        nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (hFind == INVALID_HANDLE_VALUE && GetLastError() == ERROR_INVALID_PARAMETER) {
        hFind = FindFirstFileExW(
            pattern.c_str(),
            FindExInfoBasic,
            &ffd,
            FindExSearchNameMatch,
            nullptr,
            0);
    }

    if (hFind != INVALID_HANDLE_VALUE) {
        size_t scanned = 0;
        do {
            ++scanned;
            if (scanned > kMaxScanEntries) {
                break;
            }
            const DWORD attrs = ffd.dwFileAttributes;
            if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                continue;
            }
            if ((attrs & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0) {
                continue;
            }
            if (ffd.cFileName[0] == L'.' &&
                (ffd.cFileName[1] == L'\0' || (ffd.cFileName[1] == L'.' && ffd.cFileName[2] == L'\0'))) {
                continue;
            }
            if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                // Allow OneDrive / cloud sync root reparse tags (0x9000xxxx)
                // without hydrating content; skip symlinks/junctions to prevent loops.
                const bool isCloudTag = (ffd.dwReserved0 & 0xFFFFF000u) == 0x90000000u;
                if (!isCloudTag) {
                    continue;
                }
            }

            std::wstring childName(ffd.cFileName);
            std::wstring childPath = cleanDir;
            if (!childPath.empty() && childPath.back() != L'\\') {
                childPath.push_back(L'\\');
            }
            childPath += childName;
            subfolders.emplace_back(std::move(childName), std::move(childPath));
            if (subfolders.size() >= kMaxExpandedChildFolders) {
                break;
            }
        } while (FindNextFileW(hFind, &ffd) != 0);
        FindClose(hFind);
    }

    if (modeChanged != 0) {
        SetThreadErrorMode(prevErrorMode, nullptr);
    }

    std::sort(subfolders.begin(), subfolders.end(), [](const auto& a, const auto& b) {
        return CompareStringOrdinal(a.first.c_str(), -1, b.first.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    return subfolders;
}

bool IsTreeItemKind(SidebarItemKind kind) noexcept {
    return kind == SidebarItemKind::ThisPc ||
           kind == SidebarItemKind::Drive ||
           kind == SidebarItemKind::Folder;
}

void DrawGlyph(ID2D1DeviceContext* ctx,
               Renderer& renderer,
               TextStyle style,
               wchar_t glyph,
               const D2D1_RECT_F& rect,
               D2D1_COLOR_F color) {
    if (ctx == nullptr || glyph == 0) {
        return;
    }
    IDWriteTextFormat* fmt = renderer.GetTextFormat(style);
    ID2D1SolidColorBrush* brush = renderer.SolidBrush(color);
    if (fmt == nullptr || brush == nullptr) {
        return;
    }
    const wchar_t text[2] = {glyph, L'\0'};
    ctx->DrawTextW(text, 1, fmt, rect, brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

} // namespace

ExplorerSidebar::ExplorerSidebar() = default;

void ExplorerSidebar::Refresh(const std::vector<std::wstring>& pinnedPaths) {
    customPinnedPaths_ = pinnedPaths;
    drives_ = QueryAllDriveMetadata();
    const bool preserveExpanded = initialized_;
    initialized_ = true;
    RebuildTree(preserveExpanded);
}

void ExplorerSidebar::SetDrives(std::vector<DriveMetadata> drives) {
    drives_ = std::move(drives);
    const bool preserveExpanded = initialized_;
    initialized_ = true;
    RebuildTree(preserveExpanded);
}

void ExplorerSidebar::SetActiveDestination(ExplorerViewKind viewKind, const std::wstring& activePath) {
    activeViewKind_ = viewKind;
    activePath_ = CleanDisplayPath(activePath);
    const std::wstring newNorm = NormalizePathForCompare(activePath_);
    if (newNorm != activePathNormalized_) {
        lastActivatedNodeId_ = -1;
    }
    activePathNormalized_ = newNorm;
}

void ExplorerSidebar::ExpandPathInTree(const std::wstring& path) {
    if (!initialized_) {
        Refresh(customPinnedPaths_);
    }
    if (path.empty() || IsShellUri(path) || thisPcNodeId_ < 0) {
        return;
    }

    const std::wstring clean = CleanDisplayPath(path);
    if (clean.size() < 3 || std::iswalpha(clean[0]) == 0 || clean[1] != L':' || clean[2] != L'\\') {
        return;
    }

    // Ensure This PC is expanded so drives are visible.
    thisPcExpanded_ = true;
    nodes_[static_cast<size_t>(thisPcNodeId_)].item.isExpanded = true;

    const std::wstring driveRootNorm = NormalizePathForCompare(clean.substr(0, 3));
    int currentNodeId = -1;
    const std::vector<int> driveIds = nodes_[static_cast<size_t>(thisPcNodeId_)].children;
    for (int childId : driveIds) {
        if (childId >= 0 && static_cast<size_t>(childId) < nodes_.size()) {
            if (NormalizePathForCompare(nodes_[static_cast<size_t>(childId)].item.path) == driveRootNorm) {
                currentNodeId = childId;
                break;
            }
        }
    }
    if (currentNodeId < 0) {
        RebuildVisibleRows();
        return;
    }

    // Extract path segments after "X:\".
    std::vector<std::wstring> segments;
    size_t pos = 3;
    while (pos < clean.size()) {
        while (pos < clean.size() && clean[pos] == L'\\') {
            ++pos;
        }
        if (pos >= clean.size()) {
            break;
        }
        const size_t nextSlash = clean.find(L'\\', pos);
        if (nextSlash == std::wstring::npos) {
            segments.push_back(clean.substr(pos));
            break;
        }
        segments.push_back(clean.substr(pos, nextSlash - pos));
        pos = nextSlash + 1;
    }

    int targetNodeId = currentNodeId;
    for (size_t i = 0; i < segments.size(); ++i) {
        if (nodes_[static_cast<size_t>(currentNodeId)].item.depth >= kMaxTreeDepth) {
            break;
        }
        EnsureChildrenLoaded(currentNodeId);
        if (nodes_[static_cast<size_t>(currentNodeId)].children.empty()) {
            break;
        }
        nodes_[static_cast<size_t>(currentNodeId)].item.isExpanded = true;

        int matchedChild = -1;
        const std::vector<int> childIds = nodes_[static_cast<size_t>(currentNodeId)].children;
        for (int childId : childIds) {
            if (childId >= 0 && static_cast<size_t>(childId) < nodes_.size()) {
                if (CompareStringOrdinal(
                        nodes_[static_cast<size_t>(childId)].item.label.c_str(), -1,
                        segments[i].c_str(), -1, TRUE) == CSTR_EQUAL) {
                    matchedChild = childId;
                    break;
                }
            }
        }
        if (matchedChild < 0) {
            break;
        }
        currentNodeId = matchedChild;
        targetNodeId = matchedChild;
    }

    RebuildVisibleRows();

    if (RectHeight(lastBounds_) > 0.0f) {
        for (size_t i = 0; i < rows_.size(); ++i) {
            if (rows_[i].nodeId == targetNodeId) {
                EnsureRowVisible(static_cast<int>(i), lastBounds_);
                break;
            }
        }
    }
}

void ExplorerSidebar::RebuildTree(bool preserveExpandedState) {
    std::unordered_set<std::wstring> expandedPaths;
    if (preserveExpandedState) {
        if (thisPcNodeId_ >= 0 && static_cast<size_t>(thisPcNodeId_) < nodes_.size()) {
            thisPcExpanded_ = nodes_[static_cast<size_t>(thisPcNodeId_)].item.isExpanded;
        }
        for (const TreeNode& node : nodes_) {
            if (node.rowKind == RowKind::Item &&
                node.item.isExpanded &&
                (node.item.kind == SidebarItemKind::Drive || node.item.kind == SidebarItemKind::Folder) &&
                !node.item.path.empty()) {
                expandedPaths.insert(NormalizePathForCompare(node.item.path));
            }
        }
    }

    nodes_.clear();
    rootNodeIds_.clear();
    thisPcNodeId_ = -1;
    hoveredRow_ = -1;
    hoveredChevronRow_ = -1;
    pressedRow_ = -1;
    dropTargetRow_ = -1;
    lastActivatedNodeId_ = -1;

    // 1. Primary Destinations: Home, Gallery
    {
        TreeNode home{};
        home.item.kind = SidebarItemKind::Home;
        home.item.viewKind = ExplorerViewKind::Home;
        home.item.label = L"Home";
        home.glyph = kGlyphHome;
        rootNodeIds_.push_back(AddNode(std::move(home)));

        TreeNode gallery{};
        gallery.item.kind = SidebarItemKind::Gallery;
        gallery.item.viewKind = ExplorerViewKind::Gallery;
        gallery.item.label = L"Gallery";
        gallery.glyph = kGlyphGallery;
        rootNodeIds_.push_back(AddNode(std::move(gallery)));
    }

    // 2. Hairline Separator
    rootNodeIds_.push_back(AddSeparator());

    // 3. Pinned Quick Access (Windows Known Folders + Custom User Pins)
    {
        struct KnownFolderDef {
            const wchar_t* label;
            const KNOWNFOLDERID* id;
            wchar_t glyph;
        };
        static const KnownFolderDef kKnownFolders[] = {
            {L"Desktop", &FOLDERID_Desktop, kGlyphDesktop},
            {L"Downloads", &FOLDERID_Downloads, kGlyphDownloads},
            {L"Documents", &FOLDERID_Documents, kGlyphDocuments},
            {L"Pictures", &FOLDERID_Pictures, kGlyphPictures},
            {L"Music", &FOLDERID_Music, kGlyphMusic},
            {L"Videos", &FOLDERID_Videos, kGlyphVideos},
        };

        std::unordered_set<std::wstring> seenPins;
        for (const KnownFolderDef& def : kKnownFolders) {
            const std::wstring folderPath = ResolveKnownFolderPath(*def.id);
            if (folderPath.empty()) {
                continue;
            }
            const std::wstring norm = NormalizePathForCompare(folderPath);
            if (!seenPins.insert(norm).second) {
                continue;
            }
            TreeNode pin{};
            pin.item.kind = SidebarItemKind::PinnedFolder;
            pin.item.viewKind = ExplorerViewKind::Folder;
            pin.item.label = def.label;
            pin.item.path = folderPath;
            pin.item.isPinned = true;
            pin.item.isCustomPin = false;
            pin.glyph = def.glyph;
            rootNodeIds_.push_back(AddNode(std::move(pin)));
        }

        for (const std::wstring& rawPin : customPinnedPaths_) {
            const std::wstring clean = CleanDisplayPath(rawPin);
            if (clean.empty() || IsShellUri(clean)) {
                continue;
            }
            const std::wstring norm = NormalizePathForCompare(clean);
            if (!seenPins.insert(norm).second) {
                continue;
            }
            TreeNode pin{};
            pin.item.kind = SidebarItemKind::PinnedFolder;
            pin.item.viewKind = ExplorerViewKind::Folder;
            pin.item.label = ExtractLeafName(clean, drives_);
            pin.item.path = clean;
            pin.item.isPinned = true;
            pin.item.isCustomPin = true;
            pin.glyph = kGlyphFolder;
            pin.useFolderBitmap = true;
            rootNodeIds_.push_back(AddNode(std::move(pin)));
        }
    }

    // 4. Hairline Separator
    rootNodeIds_.push_back(AddSeparator());

    // 5. FastFiles Tools
    {
        rootNodeIds_.push_back(AddSectionHeader(L"FASTFILES"));

        TreeNode diskMap{};
        diskMap.item.kind = SidebarItemKind::DiskMap;
        diskMap.item.viewKind = ExplorerViewKind::DiskMap;
        diskMap.item.label = L"Disk Map";
        diskMap.glyph = kGlyphDiskMap;
        rootNodeIds_.push_back(AddNode(std::move(diskMap)));

        TreeNode storage{};
        storage.item.kind = SidebarItemKind::StorageAnalysis;
        storage.item.viewKind = ExplorerViewKind::StorageAnalysis;
        storage.item.label = L"Storage Analysis";
        storage.glyph = kGlyphStorageAnalysis;
        rootNodeIds_.push_back(AddNode(std::move(storage)));
    }

    // 6. Hairline Separator
    rootNodeIds_.push_back(AddSeparator());

    // 7. This PC (expanded by default) -> Mounted Drives -> Lazy Subfolders
    {
        TreeNode thisPc{};
        thisPc.item.kind = SidebarItemKind::ThisPc;
        thisPc.item.viewKind = ExplorerViewKind::ThisPc;
        thisPc.item.label = L"This PC";
        thisPc.item.canExpand = !drives_.empty();
        thisPc.item.isExpanded = thisPcExpanded_ && !drives_.empty();
        thisPc.item.depth = 0;
        thisPc.glyph = kGlyphThisPc;
        thisPc.childrenLoaded = true;
        thisPcNodeId_ = AddNode(std::move(thisPc));
        rootNodeIds_.push_back(thisPcNodeId_);

        std::vector<int> driveNodeIds;
        driveNodeIds.reserve(drives_.size());
        for (const DriveMetadata& drive : drives_) {
            TreeNode driveNode{};
            driveNode.parentId = thisPcNodeId_;
            driveNode.item.kind = SidebarItemKind::Drive;
            driveNode.item.viewKind = ExplorerViewKind::Folder;
            driveNode.item.label = drive.DisplayName();
            driveNode.item.path = CleanDisplayPath(drive.rootPath);
            driveNode.item.canExpand = (drive.driveType != DRIVE_CDROM && drive.driveType != DRIVE_REMOTE);
            driveNode.item.isExpanded = false;
            driveNode.item.depth = 1;
            driveNode.item.driveType = drive.driveType;
            driveNode.item.driveTotalBytes = drive.totalBytes;
            driveNode.item.driveUsedBytes = drive.usedBytes;
            driveNode.item.driveSpaceKnown = drive.spaceKnown;
            driveNode.glyph = kGlyphDrive;
            driveNode.childrenLoaded = false;
            driveNodeIds.push_back(AddNode(std::move(driveNode)));
        }
        nodes_[static_cast<size_t>(thisPcNodeId_)].children = std::move(driveNodeIds);

        // Restore any previously expanded drive/subfolder branches.
        if (!expandedPaths.empty()) {
            std::vector<int> worklist = nodes_[static_cast<size_t>(thisPcNodeId_)].children;
            while (!worklist.empty()) {
                const int nodeId = worklist.back();
                worklist.pop_back();
                if (nodeId < 0 || static_cast<size_t>(nodeId) >= nodes_.size()) {
                    continue;
                }
                const std::wstring norm = NormalizePathForCompare(nodes_[static_cast<size_t>(nodeId)].item.path);
                if (expandedPaths.find(norm) != expandedPaths.end() &&
                    nodes_[static_cast<size_t>(nodeId)].item.depth < kMaxTreeDepth) {
                    EnsureChildrenLoaded(nodeId);
                    if (!nodes_[static_cast<size_t>(nodeId)].children.empty()) {
                        nodes_[static_cast<size_t>(nodeId)].item.isExpanded = true;
                        for (int childId : nodes_[static_cast<size_t>(nodeId)].children) {
                            worklist.push_back(childId);
                        }
                    }
                }
            }
        }
    }

    // 8. Network & Recycle Bin
    {
        TreeNode network{};
        network.item.kind = SidebarItemKind::Network;
        network.item.viewKind = ExplorerViewKind::Folder;
        network.item.label = L"Network";
        network.item.path = kNetworkShellPath;
        network.glyph = kGlyphNetwork;
        rootNodeIds_.push_back(AddNode(std::move(network)));

        TreeNode recycleBin{};
        recycleBin.item.kind = SidebarItemKind::RecycleBin;
        recycleBin.item.viewKind = ExplorerViewKind::Folder;
        recycleBin.item.label = L"Recycle Bin";
        recycleBin.item.path = kRecycleBinShellPath;
        recycleBin.glyph = kGlyphRecycleBin;
        rootNodeIds_.push_back(AddNode(std::move(recycleBin)));
    }

    RebuildVisibleRows();
}

int ExplorerSidebar::AddNode(TreeNode node) {
    const int id = static_cast<int>(nodes_.size());
    node.id = id;
    nodes_.push_back(std::move(node));
    return id;
}

int ExplorerSidebar::AddSeparator() {
    TreeNode sep{};
    sep.rowKind = RowKind::Separator;
    return AddNode(std::move(sep));
}

int ExplorerSidebar::AddSectionHeader(const std::wstring& title) {
    TreeNode hdr{};
    hdr.rowKind = RowKind::SectionHeader;
    hdr.item.label = title;
    return AddNode(std::move(hdr));
}

void ExplorerSidebar::RebuildVisibleRows() {
    rows_.clear();
    hoveredRow_ = -1;
    hoveredChevronRow_ = -1;
    pressedRow_ = -1;
    dropTargetRow_ = -1;
    float cursorY = kTopPadding;
    bool prevWasItem = false;
    for (int rootId : rootNodeIds_) {
        AppendVisibleSubtree(rootId, cursorY, prevWasItem);
    }
    contentHeight_ = cursorY + kBottomPadding;
    ClampScroll(lastBounds_);
}

void ExplorerSidebar::AppendVisibleSubtree(int nodeId, float& cursorY, bool& prevWasItem) {
    if (nodeId < 0 || static_cast<size_t>(nodeId) >= nodes_.size()) {
        return;
    }
    const TreeNode& node = nodes_[static_cast<size_t>(nodeId)];
    float height = kItemRowHeight;
    if (node.rowKind == RowKind::Separator) {
        height = kSeparatorHeight;
        prevWasItem = false;
    } else if (node.rowKind == RowKind::SectionHeader) {
        height = kSectionHeaderHeight;
        prevWasItem = false;
    } else {
        if (prevWasItem) {
            cursorY += kItemRowGap;
        }
        prevWasItem = true;
    }

    VisibleRow vr{};
    vr.nodeId = nodeId;
    vr.top = cursorY;
    vr.bottom = cursorY + height;
    rows_.push_back(vr);
    cursorY = vr.bottom;

    if (node.rowKind == RowKind::Item && node.item.isExpanded) {
        for (int childId : node.children) {
            AppendVisibleSubtree(childId, cursorY, prevWasItem);
        }
    }
}

void ExplorerSidebar::EnsureChildrenLoaded(int nodeId) {
    if (nodeId < 0 || static_cast<size_t>(nodeId) >= nodes_.size()) {
        return;
    }
    if (nodes_[static_cast<size_t>(nodeId)].childrenLoaded) {
        return;
    }
    const int depth = nodes_[static_cast<size_t>(nodeId)].item.depth;
    const std::wstring dirPath = nodes_[static_cast<size_t>(nodeId)].item.path;

    nodes_[static_cast<size_t>(nodeId)].childrenLoaded = true;
    if (depth >= kMaxTreeDepth) {
        nodes_[static_cast<size_t>(nodeId)].item.canExpand = false;
        return;
    }

    const auto subfolders = EnumerateImmediateSubfolders(dirPath);
    std::vector<int> childIds;
    childIds.reserve(subfolders.size());

    const int childDepth = depth + 1;
    const bool childCanExpand = childDepth < kMaxTreeDepth;
    for (const auto& [folderName, fullPath] : subfolders) {
        TreeNode child{};
        child.parentId = nodeId;
        child.item.kind = SidebarItemKind::Folder;
        child.item.viewKind = ExplorerViewKind::Folder;
        child.item.label = folderName;
        child.item.path = fullPath;
        child.item.canExpand = childCanExpand;
        child.item.isExpanded = false;
        child.item.depth = childDepth;
        child.glyph = kGlyphFolder;
        child.useFolderBitmap = true;
        child.childrenLoaded = false;
        childIds.push_back(AddNode(std::move(child)));
    }

    TreeNode& parent = nodes_[static_cast<size_t>(nodeId)];
    parent.children = std::move(childIds);
    parent.item.canExpand = !parent.children.empty();
}

bool ExplorerSidebar::ToggleExpandNode(int nodeId) {
    if (nodeId < 0 || static_cast<size_t>(nodeId) >= nodes_.size()) {
        return false;
    }
    TreeNode& node = nodes_[static_cast<size_t>(nodeId)];
    if (node.rowKind != RowKind::Item || !node.item.canExpand) {
        return false;
    }

    if (node.item.isExpanded) {
        node.item.isExpanded = false;
        if (nodeId == thisPcNodeId_) {
            thisPcExpanded_ = false;
        }
    } else {
        EnsureChildrenLoaded(nodeId);
        TreeNode& refreshed = nodes_[static_cast<size_t>(nodeId)];
        if (!refreshed.children.empty()) {
            refreshed.item.isExpanded = true;
            if (nodeId == thisPcNodeId_) {
                thisPcExpanded_ = true;
            }
        } else {
            refreshed.item.isExpanded = false;
            refreshed.item.canExpand = false;
        }
    }

    RebuildVisibleRows();
    return true;
}

void ExplorerSidebar::ClampScroll(const D2D1_RECT_F& bounds) {
    const float viewportH = RectHeight(bounds);
    if (viewportH <= 0.0f) {
        if (scrollY_ < 0.0f) {
            scrollY_ = 0.0f;
        }
        return;
    }
    const float maxScroll = (std::max)(0.0f, contentHeight_ - viewportH);
    scrollY_ = std::clamp(scrollY_, 0.0f, maxScroll);
}

void ExplorerSidebar::EnsureRowVisible(int rowIndex, const D2D1_RECT_F& bounds) {
    if (rowIndex < 0 || static_cast<size_t>(rowIndex) >= rows_.size()) {
        return;
    }
    const float viewportH = RectHeight(bounds);
    if (viewportH <= 0.0f) {
        return;
    }
    const VisibleRow& row = rows_[static_cast<size_t>(rowIndex)];
    if (row.top < scrollY_) {
        scrollY_ = row.top - kTopPadding;
    } else if (row.bottom > scrollY_ + viewportH) {
        scrollY_ = row.bottom - viewportH + kBottomPadding;
    }
    ClampScroll(bounds);
}

ExplorerSidebar::ScrollbarGeometry ExplorerSidebar::ComputeScrollbarGeometry(const D2D1_RECT_F& bounds) const {
    ScrollbarGeometry sb{};
    const float viewportH = RectHeight(bounds);
    if (viewportH <= 16.0f || contentHeight_ <= viewportH + 0.5f) {
        return sb;
    }

    sb.visible = true;
    sb.maxScroll = contentHeight_ - viewportH;

    const float trackTop = bounds.top + 4.0f;
    const float trackBottom = bounds.bottom - 4.0f;
    const float trackH = (std::max)(1.0f, trackBottom - trackTop);
    const float visibleRatio = viewportH / contentHeight_;
    const float thumbH = std::clamp(trackH * visibleRatio, kScrollbarMinThumb, trackH);
    const float maxThumbTravel = (std::max)(0.0f, trackH - thumbH);
    const float scrollFrac = sb.maxScroll > 0.0f ? std::clamp(scrollY_ / sb.maxScroll, 0.0f, 1.0f) : 0.0f;
    const float thumbTop = trackTop + maxThumbTravel * scrollFrac;
    const float thumbBottom = thumbTop + thumbH;

    const bool expanded = scrollbarHovered_ || draggingScrollbar_;
    const float thumbW = expanded ? kScrollbarHoverWidth : kScrollbarRestWidth;
    const float thumbRight = bounds.right - 2.0f;
    const float thumbLeft = thumbRight - thumbW;

    sb.hitRect = D2D1::RectF(bounds.right - kScrollbarHitWidth, bounds.top, bounds.right, bounds.bottom);
    sb.trackRect = D2D1::RectF(bounds.right - kScrollbarHoverWidth - 2.0f, trackTop, bounds.right - 2.0f, trackBottom);
    sb.thumbRect = D2D1::RectF(thumbLeft, thumbTop, thumbRight, thumbBottom);
    sb.thumbHitRect = D2D1::RectF(bounds.right - kScrollbarHitWidth, thumbTop - 2.0f, bounds.right, thumbBottom + 2.0f);
    return sb;
}

ExplorerSidebar::RowGeometry ExplorerSidebar::ComputeRowGeometry(
    int rowIndex, const D2D1_RECT_F& bounds, bool scrollbarVisible) const {
    RowGeometry geom{};
    if (rowIndex < 0 || static_cast<size_t>(rowIndex) >= rows_.size()) {
        return geom;
    }
    const VisibleRow& vr = rows_[static_cast<size_t>(rowIndex)];
    const TreeNode& node = nodes_[static_cast<size_t>(vr.nodeId)];

    const float rowTop = bounds.top + vr.top - scrollY_;
    const float rowBottom = bounds.top + vr.bottom - scrollY_;
    geom.rowRect = D2D1::RectF(bounds.left, rowTop, bounds.right, rowBottom);

    const float pillLeft = bounds.left + kPillMarginLeft;
    const float rightInset = scrollbarVisible ? kPillMarginRightScroll : kPillMarginRight;
    const float pillRight = (std::max)(pillLeft + 24.0f, bounds.right - rightInset);
    geom.pillRect = D2D1::RectF(pillLeft, rowTop, pillRight, rowBottom);

    if (node.rowKind != RowKind::Item) {
        return geom;
    }

    const float centerY = (rowTop + rowBottom) * 0.5f;
    float iconLeft = pillLeft + 11.0f;
    if (IsTreeItemKind(node.item.kind)) {
        const int visualDepth = std::clamp(node.item.depth, 0, kMaxVisualIndentDepth);
        const float indentX = pillLeft + 4.0f + static_cast<float>(visualDepth) * kIndentStep;
        if (node.item.canExpand) {
            geom.chevronRect = D2D1::RectF(indentX, rowTop, indentX + kChevronWidth, rowBottom);
        }
        iconLeft = indentX + kChevronWidth + 2.0f;
    }

    geom.iconRect = D2D1::RectF(
        iconLeft,
        centerY - kIconSize * 0.5f,
        iconLeft + kIconSize,
        centerY + kIconSize * 0.5f);

    const float textLeft = geom.iconRect.right + 9.0f;
    float textRight = (std::max)(textLeft, pillRight - 8.0f);

    if (node.item.isPinned) {
        geom.pinRect = D2D1::RectF(pillRight - 22.0f, rowTop, pillRight - 6.0f, rowBottom);
        textRight = (std::max)(textLeft, geom.pinRect.left - 4.0f);
    }

    if (node.item.kind == SidebarItemKind::Drive &&
        node.item.driveSpaceKnown &&
        node.item.driveTotalBytes > 0) {
        geom.textRect = D2D1::RectF(textLeft, rowTop + 1.0f, textRight, rowBottom - 7.0f);
        geom.driveBarTrack = D2D1::RectF(
            textLeft,
            rowBottom - 5.5f,
            (std::max)(textLeft, pillRight - 10.0f),
            rowBottom - 3.5f);
    } else {
        geom.textRect = D2D1::RectF(textLeft, rowTop, textRight, rowBottom);
    }

    return geom;
}

int ExplorerSidebar::HitTestRow(float xDip, float yDip, const D2D1_RECT_F& bounds) const {
    if (!RectContainsPoint(bounds, xDip, yDip)) {
        return -1;
    }
    const ScrollbarGeometry sb = ComputeScrollbarGeometry(bounds);
    if (sb.visible && RectContainsPoint(sb.hitRect, xDip, yDip)) {
        return -1;
    }
    const float contentY = (yDip - bounds.top) + scrollY_;
    for (size_t i = 0; i < rows_.size(); ++i) {
        const VisibleRow& vr = rows_[i];
        if (contentY < vr.top) {
            break;
        }
        if (contentY >= vr.top && contentY < vr.bottom) {
            const TreeNode& node = nodes_[static_cast<size_t>(vr.nodeId)];
            if (node.rowKind == RowKind::Item) {
                const RowGeometry geom = ComputeRowGeometry(static_cast<int>(i), bounds, sb.visible);
                if (xDip >= geom.pillRect.left && xDip < geom.pillRect.right) {
                    return static_cast<int>(i);
                }
            }
            return -1;
        }
    }
    return -1;
}

int ExplorerSidebar::FindActiveRowIndex() const {
    if (activeViewKind_ == ExplorerViewKind::Search) {
        return -1;
    }

    if (activeViewKind_ != ExplorerViewKind::Folder) {
        for (size_t i = 0; i < rows_.size(); ++i) {
            const TreeNode& node = nodes_[static_cast<size_t>(rows_[i].nodeId)];
            if (node.rowKind == RowKind::Item && node.item.viewKind == activeViewKind_) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    if (activePathNormalized_.empty()) {
        return -1;
    }

    int firstMatch = -1;
    for (size_t i = 0; i < rows_.size(); ++i) {
        const TreeNode& node = nodes_[static_cast<size_t>(rows_[i].nodeId)];
        if (node.rowKind != RowKind::Item || node.item.path.empty()) {
            continue;
        }
        if (NormalizePathForCompare(node.item.path) == activePathNormalized_) {
            if (node.id == lastActivatedNodeId_) {
                return static_cast<int>(i);
            }
            if (firstMatch < 0) {
                firstMatch = static_cast<int>(i);
            }
        }
    }
    return firstMatch;
}

bool ExplorerSidebar::IsValidDropTargetNode(const TreeNode& node) const noexcept {
    if (node.rowKind != RowKind::Item || node.item.path.empty()) {
        return false;
    }
    if (IsShellUri(node.item.path)) {
        return false;
    }
    return node.item.kind == SidebarItemKind::PinnedFolder ||
           node.item.kind == SidebarItemKind::Drive ||
           node.item.kind == SidebarItemKind::Folder;
}

void ExplorerSidebar::Render(ID2D1DeviceContext* ctx,
                             Renderer& renderer,
                             const UiTheme& theme,
                             const D2D1_RECT_F& bounds,
                             IconCache* iconCache) {
    if (ctx == nullptr || RectWidth(bounds) <= 1.0f || RectHeight(bounds) <= 1.0f) {
        return;
    }
    if (!initialized_) {
        Refresh(customPinnedPaths_);
    }

    lastBounds_ = bounds;
    ClampScroll(bounds);

    const ScrollbarGeometry sb = ComputeScrollbarGeometry(bounds);
    const int activeRow = FindActiveRowIndex();
    const bool highContrast = UiSystemHighContrast();

    ctx->PushAxisAlignedClip(bounds, D2D1_ANTIALIAS_MODE_ALIASED);

    IDWriteTextFormat* bodyFormat = renderer.GetTextFormat(TextStyle::Body);
    IDWriteTextFormat* bodySemiboldFormat = renderer.GetTextFormat(TextStyle::BodySemibold);
    IDWriteTextFormat* captionFormat = renderer.GetTextFormat(TextStyle::Caption);

    for (size_t i = 0; i < rows_.size(); ++i) {
        const int rowIndex = static_cast<int>(i);
        const VisibleRow& vr = rows_[i];
        const float rowTop = bounds.top + vr.top - scrollY_;
        const float rowBottom = bounds.top + vr.bottom - scrollY_;
        if (rowBottom < bounds.top) {
            continue;
        }
        if (rowTop > bounds.bottom) {
            break;
        }

        const TreeNode& node = nodes_[static_cast<size_t>(vr.nodeId)];

        if (node.rowKind == RowKind::Separator) {
            if (ID2D1SolidColorBrush* divBrush = renderer.SolidBrush(theme.dividerSubtle)) {
                const float sepY = std::floor((rowTop + rowBottom) * 0.5f) + 0.5f;
                const float rightMargin = sb.visible ? 16.0f : 12.0f;
                ctx->DrawLine(
                    D2D1::Point2F(bounds.left + 12.0f, sepY),
                    D2D1::Point2F((std::max)(bounds.left + 12.0f, bounds.right - rightMargin), sepY),
                    divBrush,
                    1.0f);
            }
            continue;
        }

        if (node.rowKind == RowKind::SectionHeader) {
            if (captionFormat != nullptr) {
                if (ID2D1SolidColorBrush* hdrBrush = renderer.SolidBrush(theme.textTertiary)) {
                    const float rightMargin = sb.visible ? 14.0f : 10.0f;
                    const D2D1_RECT_F hdrRect = D2D1::RectF(
                        bounds.left + 16.0f,
                        rowTop + 4.0f,
                        (std::max)(bounds.left + 16.0f, bounds.right - rightMargin),
                        rowBottom);
                    ctx->DrawTextW(
                        node.item.label.c_str(),
                        static_cast<UINT32>(node.item.label.size()),
                        captionFormat,
                        hdrRect,
                        hdrBrush,
                        D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
            }
            continue;
        }

        const RowGeometry geom = ComputeRowGeometry(rowIndex, bounds, sb.visible);
        const bool isActive = (rowIndex == activeRow);
        const bool isHovered = (rowIndex == hoveredRow_);
        const bool isPressed = (rowIndex == pressedRow_);
        const bool isDropTarget = (rowIndex == dropTargetRow_);

        // 1. Floating rounded pill background (active / hover / press / drop target).
        if (isDropTarget) {
            if (ID2D1SolidColorBrush* fillBrush = renderer.SolidBrush(theme.selectionFill)) {
                UiFillRoundedRect(ctx, geom.pillRect, fillBrush, kPillRadius);
            }
            if (ID2D1SolidColorBrush* strokeBrush = renderer.SolidBrush(theme.dropTargetStroke)) {
                UiDrawRoundedRect(ctx, geom.pillRect, strokeBrush, kPillRadius, 1.5f);
            }
        } else if (isPressed) {
            if (ID2D1SolidColorBrush* pressBrush = renderer.SolidBrush(theme.pressOverlay)) {
                UiFillRoundedRect(ctx, geom.pillRect, pressBrush, kPillRadius);
            }
        } else if (isActive) {
            const D2D1_COLOR_F activeFill = isHovered ? theme.controlHover : theme.hoverOverlay;
            if (ID2D1SolidColorBrush* activeBrush = renderer.SolidBrush(activeFill)) {
                UiFillRoundedRect(ctx, geom.pillRect, activeBrush, kPillRadius);
            }
        } else if (isHovered) {
            if (ID2D1SolidColorBrush* hoverBrush = renderer.SolidBrush(theme.hoverOverlay)) {
                UiFillRoundedRect(ctx, geom.pillRect, hoverBrush, kPillRadius);
            }
        }

        if (highContrast && (isActive || isHovered)) {
            if (ID2D1SolidColorBrush* hcBrush = renderer.SolidBrush(theme.focusStroke)) {
                UiDrawRoundedRect(ctx, geom.pillRect, hcBrush, kPillRadius, 1.0f);
            }
        }

        // 2. Signature Fluent 2 left-edge vertical accent pill (3 x 16 DIP, 1.5 DIP radius).
        if (isActive) {
            const float midY = (geom.pillRect.top + geom.pillRect.bottom) * 0.5f;
            const D2D1_RECT_F accentRect = D2D1::RectF(
                geom.pillRect.left,
                midY - kAccentPillHeight * 0.5f,
                geom.pillRect.left + kAccentPillWidth,
                midY + kAccentPillHeight * 0.5f);
            if (ID2D1SolidColorBrush* accentBrush = renderer.SolidBrush(theme.accent)) {
                UiFillRoundedRect(ctx, accentRect, accentBrush, kAccentPillRadius);
            }
        }

        // 3. Expandable chevron for tree nodes (This PC / Drives / Subfolders).
        if (node.item.canExpand && RectWidth(geom.chevronRect) > 0.0f) {
            const bool chevronHot = (rowIndex == hoveredChevronRow_);
            if (chevronHot) {
                const D2D1_RECT_F chevBg = D2D1::RectF(
                    geom.chevronRect.left + 1.0f,
                    geom.chevronRect.top + 6.0f,
                    geom.chevronRect.right - 1.0f,
                    geom.chevronRect.bottom - 6.0f);
                if (ID2D1SolidColorBrush* chevBgBrush = renderer.SolidBrush(theme.hoverOverlay)) {
                    UiFillRoundedRect(ctx, chevBg, chevBgBrush, 3.0f);
                }
            }
            const wchar_t chevGlyph = node.item.isExpanded ? kGlyphChevronDown : kGlyphChevronRight;
            const D2D1_COLOR_F chevColor = chevronHot ? theme.text : theme.textSecondary;
            DrawGlyph(ctx, renderer, TextStyle::Icon10, chevGlyph, geom.chevronRect, chevColor);
        }

        // 4. Icon (real Windows folder bitmap via IconCache when available, else Segoe Fluent Icons).
        bool drewBitmap = false;
        if (iconCache != nullptr && node.useFolderBitmap) {
            Microsoft::WRL::ComPtr<ID2D1Bitmap1> folderBmp;
            if (iconCache->Get(ctx, FolderKey(), &folderBmp) && folderBmp) {
                ctx->DrawBitmap(
                    folderBmp.Get(),
                    geom.iconRect,
                    1.0f,
                    D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                drewBitmap = true;
            } else {
                iconCache->Prefetch(FolderKey());
            }
        }
        if (!drewBitmap) {
            D2D1_COLOR_F iconColor = theme.textSecondary;
            if (highContrast) {
                iconColor = theme.text;
            } else if (isActive ||
                       node.item.kind == SidebarItemKind::DiskMap ||
                       node.item.kind == SidebarItemKind::StorageAnalysis) {
                iconColor = theme.accent;
            } else if (node.item.kind == SidebarItemKind::PinnedFolder ||
                       node.item.kind == SidebarItemKind::Folder) {
                iconColor = theme.folderGlyph;
            }
            DrawGlyph(ctx, renderer, TextStyle::Icon16, node.glyph, geom.iconRect, iconColor);
        }

        // 5. Row label (BodySemibold when active, Body at rest, ellipsis-trimmed).
        IDWriteTextFormat* labelFmt = isActive ? bodySemiboldFormat : bodyFormat;
        if (labelFmt != nullptr && RectWidth(geom.textRect) > 1.0f) {
            if (ID2D1SolidColorBrush* textBrush = renderer.SolidBrush(theme.text)) {
                ctx->DrawTextW(
                    node.item.label.c_str(),
                    static_cast<UINT32>(node.item.label.size()),
                    labelFmt,
                    geom.textRect,
                    textBrush,
                    D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }

        // 6. Subtle muted 10px Pin glyph on right of Pinned Quick Access rows.
        if (node.item.isPinned && RectWidth(geom.pinRect) > 0.0f) {
            DrawGlyph(ctx, renderer, TextStyle::Icon10, kGlyphPin, geom.pinRect, theme.textTertiary);
        }

        // 7. Optional subtle 2px mini usage bar underneath drive labels.
        if (node.item.kind == SidebarItemKind::Drive &&
            node.item.driveSpaceKnown &&
            node.item.driveTotalBytes > 0 &&
            RectWidth(geom.driveBarTrack) > 6.0f) {
            if (ID2D1SolidColorBrush* trackBrush = renderer.SolidBrush(theme.dividerSubtle)) {
                UiFillRoundedRect(ctx, geom.driveBarTrack, trackBrush, 1.0f);
            }
            const double ratioD = static_cast<double>(node.item.driveUsedBytes) /
                                  static_cast<double>(node.item.driveTotalBytes);
            const float ratio = static_cast<float>(std::clamp(ratioD, 0.0, 1.0));
            const float trackW = RectWidth(geom.driveBarTrack);
            const float fillW = ratio > 0.0f ? (std::max)(2.0f, trackW * ratio) : 0.0f;
            if (fillW > 0.0f) {
                D2D1_COLOR_F barColor = theme.driveBarNormal;
                if (ratio >= 0.90f) {
                    barColor = theme.driveBarCritical;
                } else if (ratio >= 0.75f) {
                    barColor = theme.driveBarCaution;
                }
                const D2D1_RECT_F fillRect = D2D1::RectF(
                    geom.driveBarTrack.left,
                    geom.driveBarTrack.top,
                    (std::min)(geom.driveBarTrack.right, geom.driveBarTrack.left + fillW),
                    geom.driveBarTrack.bottom);
                if (ID2D1SolidColorBrush* barBrush = renderer.SolidBrush(barColor)) {
                    UiFillRoundedRect(ctx, fillRect, barBrush, 1.0f);
                }
            }
        }
    }

    // Fluent 2 sleek thin overlay scrollbar (3px rest, 6px on hover/drag).
    if (sb.visible) {
        if (scrollbarHovered_ || draggingScrollbar_) {
            if (ID2D1SolidColorBrush* trackBrush = renderer.SolidBrush(theme.hoverOverlay)) {
                UiFillRoundedRect(ctx, sb.trackRect, trackBrush, kScrollbarHoverWidth * 0.5f);
            }
        }
        D2D1_COLOR_F thumbColor = draggingScrollbar_
            ? theme.textSecondary
            : (scrollbarHovered_ ? theme.textSecondary : theme.textTertiary);
        thumbColor.a = draggingScrollbar_ ? 0.88f : (scrollbarHovered_ ? 0.70f : 0.42f);
        if (ID2D1SolidColorBrush* thumbBrush = renderer.SolidBrush(thumbColor)) {
            const float thumbRadius = RectWidth(sb.thumbRect) * 0.5f;
            UiFillRoundedRect(ctx, sb.thumbRect, thumbBrush, thumbRadius);
        }
    }

    // Subtle 1px right vertical hairline divider.
    if (ID2D1SolidColorBrush* dividerBrush = renderer.SolidBrush(theme.dividerSubtle)) {
        const float divX = std::floor(bounds.right) - 0.5f;
        ctx->DrawLine(
            D2D1::Point2F(divX, bounds.top),
            D2D1::Point2F(divX, bounds.bottom),
            dividerBrush,
            1.0f);
    }

    ctx->PopAxisAlignedClip();
}

bool ExplorerSidebar::OnMouseMove(float xDip, float yDip, const D2D1_RECT_F& bounds) {
    lastBounds_ = bounds;

    if (draggingScrollbar_) {
        const ScrollbarGeometry sb = ComputeScrollbarGeometry(bounds);
        if (!sb.visible) {
            draggingScrollbar_ = false;
            return true;
        }
        const float trackH = RectHeight(sb.trackRect);
        const float thumbH = RectHeight(sb.thumbRect);
        const float maxThumbTravel = trackH - thumbH;
        if (maxThumbTravel <= 0.0f) {
            return false;
        }
        const float deltaY = yDip - scrollbarDragAnchorY_;
        const float nextScroll = std::clamp(
            scrollbarDragStartScrollY_ + (deltaY / maxThumbTravel) * sb.maxScroll,
            0.0f,
            sb.maxScroll);
        if (std::abs(nextScroll - scrollY_) > 0.01f) {
            scrollY_ = nextScroll;
            return true;
        }
        return false;
    }

    const ScrollbarGeometry sb = ComputeScrollbarGeometry(bounds);
    const bool nextScrollbarHovered = sb.visible && RectContainsPoint(sb.hitRect, xDip, yDip);
    int nextHoveredRow = -1;
    int nextHoveredChevronRow = -1;

    if (!nextScrollbarHovered && RectContainsPoint(bounds, xDip, yDip)) {
        nextHoveredRow = HitTestRow(xDip, yDip, bounds);
        if (nextHoveredRow >= 0) {
            const RowGeometry geom = ComputeRowGeometry(nextHoveredRow, bounds, sb.visible);
            if (RectWidth(geom.chevronRect) > 0.0f && RectContainsPoint(geom.chevronRect, xDip, yDip)) {
                nextHoveredChevronRow = nextHoveredRow;
            }
        }
    }

    const bool changed = (nextHoveredRow != hoveredRow_) ||
                         (nextHoveredChevronRow != hoveredChevronRow_) ||
                         (nextScrollbarHovered != scrollbarHovered_);
    hoveredRow_ = nextHoveredRow;
    hoveredChevronRow_ = nextHoveredChevronRow;
    scrollbarHovered_ = nextScrollbarHovered;
    return changed;
}

void ExplorerSidebar::OnMouseLeave() {
    hoveredRow_ = -1;
    hoveredChevronRow_ = -1;
    scrollbarHovered_ = false;
    if (!draggingScrollbar_) {
        pressedRow_ = -1;
    }
}

bool ExplorerSidebar::OnLButtonDown(float xDip, float yDip, const D2D1_RECT_F& bounds) {
    lastBounds_ = bounds;
    if (!RectContainsPoint(bounds, xDip, yDip)) {
        return false;
    }

    // 1. Check interactive scrollbar first (thumb drag or track jump + drag).
    const ScrollbarGeometry sb = ComputeScrollbarGeometry(bounds);
    if (sb.visible && RectContainsPoint(sb.hitRect, xDip, yDip)) {
        if (!RectContainsPoint(sb.thumbHitRect, xDip, yDip)) {
            const float trackTop = sb.trackRect.top;
            const float trackH = RectHeight(sb.trackRect);
            const float thumbH = RectHeight(sb.thumbRect);
            const float maxThumbTravel = (std::max)(0.0f, trackH - thumbH);
            const float targetThumbTop = std::clamp(yDip - thumbH * 0.5f, trackTop, trackTop + maxThumbTravel);
            scrollY_ = (maxThumbTravel > 0.0f)
                ? ((targetThumbTop - trackTop) / maxThumbTravel) * sb.maxScroll
                : 0.0f;
            ClampScroll(bounds);
        }
        draggingScrollbar_ = true;
        scrollbarHovered_ = true;
        scrollbarDragAnchorY_ = yDip;
        scrollbarDragStartScrollY_ = scrollY_;
        pressedRow_ = -1;
        return true;
    }

    // 2. Hit-test visible item rows.
    const int hitRow = HitTestRow(xDip, yDip, bounds);
    if (hitRow < 0 || static_cast<size_t>(hitRow) >= rows_.size()) {
        return false;
    }

    const int nodeId = rows_[static_cast<size_t>(hitRow)].nodeId;
    if (nodeId < 0 || static_cast<size_t>(nodeId) >= nodes_.size()) {
        return false;
    }

    // 3. Chevron click toggles expand/collapse without navigating.
    const RowGeometry geom = ComputeRowGeometry(hitRow, bounds, sb.visible);
    if (RectWidth(geom.chevronRect) > 0.0f && RectContainsPoint(geom.chevronRect, xDip, yDip)) {
        ToggleExpandNode(nodeId);
        // Refresh hover state against the rebuilt row list.
        OnMouseMove(xDip, yDip, bounds);
        return true;
    }

    // 4. Row body click activates destination immediately (native Windows 11 Explorer feel).
    pressedRow_ = hitRow;
    lastActivatedNodeId_ = nodeId;
    const SidebarItem itemCopy = nodes_[static_cast<size_t>(nodeId)].item;
    if (onNavigate) {
        onNavigate(itemCopy);
    }
    return true;
}

bool ExplorerSidebar::OnLButtonDblClk(float xDip, float yDip, const D2D1_RECT_F& bounds) {
    lastBounds_ = bounds;
    const int hitRow = HitTestRow(xDip, yDip, bounds);
    if (hitRow < 0 || static_cast<size_t>(hitRow) >= rows_.size()) {
        return false;
    }
    const int nodeId = rows_[static_cast<size_t>(hitRow)].nodeId;
    if (nodeId < 0 || static_cast<size_t>(nodeId) >= nodes_.size()) {
        return false;
    }
    if (nodes_[static_cast<size_t>(nodeId)].item.canExpand) {
        ToggleExpandNode(nodeId);
        OnMouseMove(xDip, yDip, bounds);
        return true;
    }
    return false;
}

bool ExplorerSidebar::OnLButtonUp(float xDip, float yDip) {
    const bool hadActiveState = draggingScrollbar_ || (pressedRow_ >= 0);
    draggingScrollbar_ = false;
    pressedRow_ = -1;
    bool hoverChanged = false;
    if (RectWidth(lastBounds_) > 0.0f && RectHeight(lastBounds_) > 0.0f) {
        hoverChanged = OnMouseMove(xDip, yDip, lastBounds_);
    }
    return hadActiveState || hoverChanged;
}

bool ExplorerSidebar::OnMButtonUp(float xDip, float yDip, const D2D1_RECT_F& bounds) {
    lastBounds_ = bounds;
    const int hitRow = HitTestRow(xDip, yDip, bounds);
    if (hitRow < 0 || static_cast<size_t>(hitRow) >= rows_.size()) {
        return false;
    }
    const int nodeId = rows_[static_cast<size_t>(hitRow)].nodeId;
    if (nodeId < 0 || static_cast<size_t>(nodeId) >= nodes_.size()) {
        return false;
    }
    const SidebarItem itemCopy = nodes_[static_cast<size_t>(nodeId)].item;
    if (onOpenInNewTab) {
        onOpenInNewTab(itemCopy);
        return true;
    }
    return false;
}

bool ExplorerSidebar::OnRButtonUp(float xDip, float yDip, const D2D1_RECT_F& bounds, POINT screenPt) {
    lastBounds_ = bounds;
    const int hitRow = HitTestRow(xDip, yDip, bounds);
    if (hitRow < 0 || static_cast<size_t>(hitRow) >= rows_.size()) {
        return false;
    }
    const int nodeId = rows_[static_cast<size_t>(hitRow)].nodeId;
    if (nodeId < 0 || static_cast<size_t>(nodeId) >= nodes_.size()) {
        return false;
    }
    const SidebarItem itemCopy = nodes_[static_cast<size_t>(nodeId)].item;
    if (onContextMenu) {
        onContextMenu(itemCopy, screenPt);
        return true;
    }
    return false;
}

bool ExplorerSidebar::OnMouseWheel(float xDip, float yDip, float wheelDelta, const D2D1_RECT_F& bounds) {
    lastBounds_ = bounds;
    if (!RectContainsPoint(bounds, xDip, yDip)) {
        return false;
    }
    const ScrollbarGeometry sb = ComputeScrollbarGeometry(bounds);
    if (!sb.visible || wheelDelta == 0.0f) {
        return false;
    }
    const float notches = wheelDelta / static_cast<float>(WHEEL_DELTA);
    const float nextScroll = std::clamp(scrollY_ - notches * kWheelScrollStep, 0.0f, sb.maxScroll);
    if (std::abs(nextScroll - scrollY_) <= 0.01f) {
        return false;
    }
    scrollY_ = nextScroll;
    OnMouseMove(xDip, yDip, bounds);
    return true;
}

std::wstring ExplorerSidebar::HitTestDropPath(float xDip, float yDip, const D2D1_RECT_F& bounds) const {
    const int hitRow = HitTestRow(xDip, yDip, bounds);
    if (hitRow < 0 || static_cast<size_t>(hitRow) >= rows_.size()) {
        return {};
    }
    const int nodeId = rows_[static_cast<size_t>(hitRow)].nodeId;
    if (nodeId < 0 || static_cast<size_t>(nodeId) >= nodes_.size()) {
        return {};
    }
    const TreeNode& node = nodes_[static_cast<size_t>(nodeId)];
    if (!IsValidDropTargetNode(node)) {
        return {};
    }
    return node.item.path;
}

std::wstring ExplorerSidebar::SetDropTargetPoint(float xDip, float yDip) {
    return SetDropTargetPoint(xDip, yDip, lastBounds_);
}

std::wstring ExplorerSidebar::SetDropTargetPoint(float xDip, float yDip, const D2D1_RECT_F& bounds) {
    lastBounds_ = bounds;
    const int hitRow = HitTestRow(xDip, yDip, bounds);
    if (hitRow >= 0 && static_cast<size_t>(hitRow) < rows_.size()) {
        const int nodeId = rows_[static_cast<size_t>(hitRow)].nodeId;
        if (nodeId >= 0 && static_cast<size_t>(nodeId) < nodes_.size()) {
            const TreeNode& node = nodes_[static_cast<size_t>(nodeId)];
            if (IsValidDropTargetNode(node)) {
                dropTargetRow_ = hitRow;
                return node.item.path;
            }
        }
    }
    dropTargetRow_ = -1;
    return {};
}

void ExplorerSidebar::ClearDropTarget() {
    dropTargetRow_ = -1;
}

} // namespace ffui
