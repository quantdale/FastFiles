#pragma once

#include <cstdint>
#include <d2d1.h>
#include <string>
#include <vector>

#include "ffsearch/Search.h"

namespace ffui {

// Primary destination / workspace displayed inside an Explorer tab.
enum class ExplorerViewKind : uint8_t {
    Home,
    Gallery,
    ThisPc,
    Folder,
    Search,
    DiskMap,
    StorageAnalysis,
};

// Windows 11 File Explorer view layouts for folder & search surfaces.
enum class FileDisplayMode : uint8_t {
    Details,
    ExtraLargeIcons,
    LargeIcons,
    MediumIcons,
    SmallIcons,
    List,
    Tiles,
};

// Sort columns for Explorer folder and search lists.
enum class ExplorerSortField : uint8_t {
    Name,
    DateModified,
    Type,
    Size,
    Path,
    Relevance,
};

// Right-side inspector mode (mutually exclusive, both collapsible).
enum class InspectorPaneMode : uint8_t {
    None,
    Details,
    Preview,
};

// Normalized item shown in Details / Icons / List / Tiles / Search views.
struct ExplorerFileItem {
    std::wstring name;
    std::wstring fullPath;
    std::wstring parentPath;
    std::wstring extension;        // lowercase with leading dot, e.g. L".cpp"
    std::wstring typeLabel;        // e.g. L"File folder", L"CPP File"
    uint64_t sizeBytes = 0;
    uint64_t allocatedSizeBytes = 0;
    bool allocatedSizeKnown = false;
    uint64_t modifiedTime = 0;     // Windows FILETIME
    uint64_t createdTime = 0;      // Windows FILETIME
    uint32_t attributes = 0;
    bool isDirectory = false;
    bool isCloudPlaceholder = false;
    bool isHidden = false;
    bool persistentIndexed = false;
    int64_t volumeRowId = 0;
    uint64_t frn = 0;
    uint64_t parentFrn = 0;
    // Recursive folder rollup populated asynchronously from the index/engine.
    bool folderSizeKnown = false;
    uint64_t folderSizeBytes = 0;
    uint64_t folderItemCount = 0;
    // Search-specific metadata.
    ffsearch::MatchTier matchTier = ffsearch::MatchTier::Substring;
};

// Summary for one tab displayed in the Mica Alt titlebar tab strip.
struct ExplorerTabInfo {
    uint64_t id = 0;
    ExplorerViewKind viewKind = ExplorerViewKind::Home;
    std::wstring title;
    std::wstring path;
    bool active = false;
    bool loading = false;
};

// Live search query & quick-filter state for the active tab.
struct ExplorerSearchState {
    bool active = false;
    std::wstring query;
    bool scopeEverywhere = false; // false = Current Folder, true = Everywhere / This PC
    std::wstring typeChip;        // "", "folders", "images", "videos", "audio", "docs", "code", "archives"
    std::wstring sizeChip;        // "", ">10mb", ">100mb", ">1gb"
    std::wstring dateChip;        // "", "today", "thisweek", "thismonth", "thisyear"
    size_t resultCount = 0;
    bool truncated = false;
    bool searching = false;
    double elapsedMs = 0.0;
};

// Status bar snapshot computed from the active view + engine state.
struct ExplorerStatusInfo {
    size_t itemCount = 0;
    size_t selectedCount = 0;
    uint64_t selectedBytes = 0;
    bool selectedBytesKnown = false;
    bool engineConnected = false;
    bool privilegedLiveIndex = false;
    bool backgroundIndexReady = false;
    std::wstring indexBadgeText;  // e.g. L"Live MFT", L"Fast Index", L"Folder watch"
    std::wstring transientNotice; // brief file-op notice (auto-clears)
};

// Pure DIP-space layout rectangles for the entire Windows 11 Explorer shell.
struct ExplorerShellRects {
    D2D1_RECT_F window{};
    D2D1_RECT_F tabBar{};         // 40 DIP windowed / 32 DIP maximized (bare Mica Alt)
    D2D1_RECT_F navBar{};         // 44 DIP (Back/Fwd/Up/Refresh + Breadcrumbs + Search Box)
    D2D1_RECT_F commandBar{};     // 44 DIP (+New | Cut/Copy/Paste/Rename/Share/Delete | Sort/View/More | Details)
    D2D1_RECT_F sidebar{};        // Left Navigation Pane (0 width when collapsed)
    D2D1_RECT_F sidebarSplitter{};// 5 DIP hit zone on right edge of sidebar
    D2D1_RECT_F searchStrip{};    // 36 DIP contextual scope + filter chips strip (0 height when not searching)
    D2D1_RECT_F content{};        // Main content surface (strictly above statusBar!)
    D2D1_RECT_F inspectorSplitter{}; // 5 DIP hit zone on left edge of Details/Preview pane
    D2D1_RECT_F inspector{};      // Right Details / Preview pane (0 width when hidden)
    D2D1_RECT_F statusBar{};      // 28 DIP bottom status bar (never overlaps content!)
};

inline ExplorerShellRects ComputeExplorerShellRects(
    float widthDip,
    float heightDip,
    bool maximized,
    bool sidebarVisible,
    float sidebarWidthDip,
    bool searchStripVisible,
    bool inspectorVisible,
    float inspectorWidthDip) noexcept {
    ExplorerShellRects r{};
    const float w = widthDip > 0.0f ? widthDip : 0.0f;
    const float h = heightDip > 0.0f ? heightDip : 0.0f;
    r.window = D2D1::RectF(0.0f, 0.0f, w, h);

    const float tabH = maximized ? 32.0f : 40.0f;
    const float navH = 44.0f;
    const float cmdH = 44.0f;
    const float statusH = 28.0f;
    const float stripH = searchStripVisible ? 36.0f : 0.0f;

    float y = 0.0f;
    r.tabBar = D2D1::RectF(0.0f, y, w, y + tabH);
    y += tabH;

    r.navBar = D2D1::RectF(0.0f, y, w, y + navH);
    y += navH;

    r.commandBar = D2D1::RectF(0.0f, y, w, y + cmdH);
    y += cmdH;

    const float bodyTop = y;
    const float bodyBottom = (h - statusH > bodyTop) ? (h - statusH) : bodyTop;
    r.statusBar = D2D1::RectF(0.0f, bodyBottom, w, h);

    float leftX = 0.0f;
    if (sidebarVisible && w >= 520.0f) {
        float sbW = sidebarWidthDip;
        if (sbW < 180.0f) sbW = 180.0f;
        if (sbW > 360.0f) sbW = 360.0f;
        if (sbW > w * 0.40f) sbW = w * 0.40f;
        r.sidebar = D2D1::RectF(0.0f, bodyTop, sbW, bodyBottom);
        r.sidebarSplitter = D2D1::RectF(sbW - 2.0f, bodyTop, sbW + 3.0f, bodyBottom);
        leftX = sbW;
    } else {
        r.sidebar = D2D1::RectF(0.0f, bodyTop, 0.0f, bodyBottom);
        r.sidebarSplitter = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }

    float rightX = w;
    if (inspectorVisible && (w - leftX) >= 560.0f) {
        float inspW = inspectorWidthDip;
        if (inspW < 260.0f) inspW = 260.0f;
        if (inspW > 440.0f) inspW = 440.0f;
        if (inspW > (w - leftX) * 0.45f) inspW = (w - leftX) * 0.45f;
        rightX = w - inspW;
        r.inspector = D2D1::RectF(rightX, bodyTop, w, bodyBottom);
        r.inspectorSplitter = D2D1::RectF(rightX - 3.0f, bodyTop, rightX + 2.0f, bodyBottom);
    } else {
        r.inspector = D2D1::RectF(w, bodyTop, w, bodyBottom);
        r.inspectorSplitter = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }

    float contentTop = bodyTop;
    if (stripH > 0.0f && (bodyBottom - bodyTop) > stripH) {
        r.searchStrip = D2D1::RectF(leftX, bodyTop, rightX, bodyTop + stripH);
        contentTop = bodyTop + stripH;
    } else {
        r.searchStrip = D2D1::RectF(leftX, bodyTop, rightX, bodyTop);
    }

    r.content = D2D1::RectF(leftX, contentTop, rightX, bodyBottom);
    return r;
}

inline bool RectContainsPoint(const D2D1_RECT_F& rect, float x, float y) noexcept {
    return x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom;
}

inline float RectWidth(const D2D1_RECT_F& rect) noexcept {
    return rect.right > rect.left ? (rect.right - rect.left) : 0.0f;
}

inline float RectHeight(const D2D1_RECT_F& rect) noexcept {
    return rect.bottom > rect.top ? (rect.bottom - rect.top) : 0.0f;
}

} // namespace ffui
