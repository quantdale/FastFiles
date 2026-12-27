#include "StorageAnalysisView.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <queue>

#include "UiStyle.h"
#include "Util.h"

using Microsoft::WRL::ComPtr;

namespace ffui {
namespace {

constexpr float kPadX = 24.0f;
constexpr float kPadY = 20.0f;
constexpr float kSectionGap = 20.0f;
constexpr float kHeaderRowHeight = 36.0f;
constexpr float kDriveCardHeight = 108.0f;
constexpr float kDriveCardGap = 12.0f;
constexpr float kKpiStripHeight = 66.0f;
constexpr float kCatBarHeight = 22.0f;
constexpr float kCatChipHeight = 28.0f;
constexpr float kCatChipGap = 8.0f;
constexpr float kTabHeight = 32.0f;
constexpr float kLeaderboardHeaderHeight = 30.0f;
constexpr float kLeaderboardRowHeight = 34.0f;

// Segoe Fluent Icons / Segoe MDL2 Assets glyphs.
constexpr const wchar_t* kGlyphDrive       = L"\xEDA2";
constexpr const wchar_t* kGlyphChevronDown = L"\xE70D";
constexpr const wchar_t* kGlyphRefresh     = L"\xE72C";
constexpr const wchar_t* kGlyphCancel      = L"\xE711";
constexpr const wchar_t* kGlyphGrid        = L"\xF0E2";
constexpr const wchar_t* kGlyphFolder      = L"\xE8B7";
constexpr const wchar_t* kGlyphFile        = L"\xE8A5";

struct RankedIdx {
    uint64_t primary = 0;
    uint64_t secondary = 0;
    uint32_t nodeIdx = 0;
};

struct RankedIdxMinCmp {
    bool operator()(const RankedIdx& a, const RankedIdx& b) const noexcept {
        if (a.primary != b.primary) return a.primary > b.primary;
        if (a.secondary != b.secondary) return a.secondary > b.secondary;
        return a.nodeIdx < b.nodeIdx;
    }
};

void PushTopK(std::priority_queue<RankedIdx, std::vector<RankedIdx>, RankedIdxMinCmp>& heap,
              size_t k,
              const RankedIdx& item) {
    if (heap.size() < k) {
        heap.push(item);
        return;
    }
    const RankedIdx& top = heap.top();
    if (item.primary > top.primary ||
        (item.primary == top.primary && item.secondary > top.secondary)) {
        heap.pop();
        heap.push(item);
    }
}

std::vector<uint32_t> DrainTopKDesc(
    std::priority_queue<RankedIdx, std::vector<RankedIdx>, RankedIdxMinCmp>& heap) {
    std::vector<uint32_t> out;
    out.reserve(heap.size());
    while (!heap.empty()) {
        out.push_back(heap.top().nodeIdx);
        heap.pop();
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::wstring FormatCount(uint64_t value) {
    std::wstring raw = std::to_wstring(value);
    if (raw.size() <= 3) {
        return raw;
    }
    std::wstring out;
    out.reserve(raw.size() + raw.size() / 3);
    const size_t firstGroup = raw.size() % 3;
    size_t idx = 0;
    if (firstGroup > 0) {
        out.append(raw, 0, firstGroup);
        idx = firstGroup;
    }
    while (idx < raw.size()) {
        if (!out.empty()) {
            out.push_back(L',');
        }
        out.append(raw, idx, 3);
        idx += 3;
    }
    return out;
}

std::wstring FormatPercent(float pct) {
    if (!std::isfinite(pct) || pct <= 0.0f) {
        return L"0.0%";
    }
    if (pct >= 99.95f) {
        return L"100%";
    }
    if (pct < 0.1f) {
        return L"<0.1%";
    }
    wchar_t buf[32]{};
    swprintf_s(buf, L"%.1f%%", static_cast<double>(pct));
    return buf;
}

std::wstring FormatFileTimeShort(uint64_t ft64) {
    if (ft64 == 0) {
        return L"—";
    }
    FILETIME utcFt{};
    utcFt.dwLowDateTime = static_cast<DWORD>(ft64 & 0xFFFFFFFFULL);
    utcFt.dwHighDateTime = static_cast<DWORD>(ft64 >> 32);
    FILETIME localFt{};
    SYSTEMTIME st{};
    if (!FileTimeToLocalFileTime(&utcFt, &localFt) || !FileTimeToSystemTime(&localFt, &st)) {
        return L"—";
    }
    wchar_t buf[32]{};
    swprintf_s(buf, L"%04u-%02u-%02u %02u:%02u",
               static_cast<unsigned>(st.wYear),
               static_cast<unsigned>(st.wMonth),
               static_cast<unsigned>(st.wDay),
               static_cast<unsigned>(st.wHour),
               static_cast<unsigned>(st.wMinute));
    return buf;
}

std::wstring NormalizeDriveRoot(std::wstring_view path) {
    if (path.size() >= 2 && path[1] == L':') {
        std::wstring root;
        root.push_back(static_cast<wchar_t>(std::towupper(path[0])));
        root.push_back(L':');
        root.push_back(L'\\');
        return root;
    }
    return {};
}

ComPtr<IDWriteTextFormat> CreateCachedFormat(IDWriteFactory* factory,
                                             float sizeDip,
                                             DWRITE_FONT_WEIGHT weight,
                                             DWRITE_TEXT_ALIGNMENT align,
                                             bool ellipsis) {
    if (!factory) {
        return nullptr;
    }
    ComPtr<IDWriteTextFormat> fmt;
    const wchar_t* primary = ResolveUiTextFontFamily(factory);
    HRESULT hr = factory->CreateTextFormat(
        primary, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        sizeDip, L"", &fmt);
    if (FAILED(hr) || !fmt) {
        fmt.Reset();
        hr = factory->CreateTextFormat(
            L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            sizeDip, L"", &fmt);
    }
    if (FAILED(hr) || !fmt) {
        return nullptr;
    }
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    fmt->SetTextAlignment(align);
    if (ellipsis) {
        ComPtr<IDWriteInlineObject> sign;
        if (SUCCEEDED(factory->CreateEllipsisTrimmingSign(fmt.Get(), &sign)) && sign) {
            const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            fmt->SetTrimming(&trimming, sign.Get());
        }
    }
    return fmt;
}

void DrawTextClipped(ID2D1DeviceContext* ctx,
                     IDWriteTextFormat* fmt,
                     std::wstring_view text,
                     const D2D1_RECT_F& rect,
                     ID2D1Brush* brush) {
    if (!ctx || !fmt || !brush || text.empty()) {
        return;
    }
    if (rect.right <= rect.left + 1.0f || rect.bottom <= rect.top + 1.0f) {
        return;
    }
    ctx->DrawTextW(text.data(), static_cast<UINT32>(text.size()), fmt, rect, brush,
                   D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

D2D1_COLOR_F WithAlpha(D2D1_COLOR_F color, float alpha) noexcept {
    color.a = std::clamp(alpha, 0.0f, 1.0f);
    return color;
}

D2D1_RECT_F ShiftY(const D2D1_RECT_F& r, float dy) noexcept {
    return D2D1::RectF(r.left, r.top + dy, r.right, r.bottom + dy);
}

float EstimateTextWidth(std::wstring_view text, float fontSizeDip, bool semibold = false) noexcept {
    const float charW = fontSizeDip * (semibold ? 0.56f : 0.52f);
    return static_cast<float>(text.size()) * charW;
}

} // namespace

// ===========================================================================
// ScrollbarState
// ===========================================================================

void StorageAnalysisView::ScrollbarState::SetMetrics(const D2D1_RECT_F& vp, float totalHeight) noexcept {
    viewport = vp;
    contentHeight = (std::max)(0.0f, totalHeight);
    const float vpH = RectHeight(vp);
    maxScrollY = (std::max)(0.0f, contentHeight - vpH);
    scrollY = std::clamp(scrollY, 0.0f, maxScrollY);
    if (maxScrollY <= 0.5f) {
        dragging = false;
        hovered = false;
    }
}

void StorageAnalysisView::ScrollbarState::SetOffset(float y) noexcept {
    scrollY = std::clamp(y, 0.0f, maxScrollY);
}

bool StorageAnalysisView::ScrollbarState::ScrollBy(float delta) noexcept {
    const float next = std::clamp(scrollY + delta, 0.0f, maxScrollY);
    if (std::fabs(next - scrollY) < 0.1f) {
        return false;
    }
    scrollY = next;
    return true;
}

bool StorageAnalysisView::ScrollbarState::ScrollByWheel(int wheelDelta, float stepDip) noexcept {
    if (maxScrollY <= 0.5f || wheelDelta == 0) {
        return false;
    }
    const float ticks = static_cast<float>(wheelDelta) / static_cast<float>(WHEEL_DELTA);
    return ScrollBy(-ticks * stepDip);
}

bool StorageAnalysisView::ScrollbarState::EnsureVisible(float topDip, float bottomDip, float padDip) noexcept {
    const float vpH = RectHeight(viewport);
    if (vpH <= 1.0f) {
        return false;
    }
    const float relTop = topDip - viewport.top;
    const float relBot = bottomDip - viewport.top;
    float target = scrollY;
    if (relTop - padDip < scrollY) {
        target = relTop - padDip;
    } else if (relBot + padDip > scrollY + vpH) {
        target = relBot + padDip - vpH;
    }
    target = std::clamp(target, 0.0f, maxScrollY);
    if (std::fabs(target - scrollY) < 0.1f) {
        return false;
    }
    scrollY = target;
    return true;
}

D2D1_RECT_F StorageAnalysisView::ScrollbarState::TrackRect() const noexcept {
    return D2D1::RectF(
        (std::max)(viewport.left, viewport.right - kTrackHitWidth),
        viewport.top + 3.0f,
        viewport.right - 2.0f,
        (std::max)(viewport.top + 3.0f, viewport.bottom - 3.0f));
}

D2D1_RECT_F StorageAnalysisView::ScrollbarState::ThumbRect() const noexcept {
    const D2D1_RECT_F track = TrackRect();
    const float trackH = RectHeight(track);
    const float vpH = RectHeight(viewport);
    if (!Visible() || trackH <= 4.0f || contentHeight <= 1.0f) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
    const float thumbH = std::clamp(trackH * (vpH / contentHeight), 28.0f, trackH);
    const float travel = (std::max)(0.0f, trackH - thumbH);
    const float ratio = maxScrollY > 0.0f ? (scrollY / maxScrollY) : 0.0f;
    const float y = track.top + travel * ratio;
    const float barW = (hovered || dragging) ? 7.0f : 4.0f;
    const float right = track.right - 2.0f;
    return D2D1::RectF(right - barW, y, right, y + thumbH);
}

bool StorageAnalysisView::ScrollbarState::HitTestTrack(float x, float y) const noexcept {
    return Visible() && RectContainsPoint(TrackRect(), x, y);
}

bool StorageAnalysisView::ScrollbarState::OnMouseMove(float x, float y) noexcept {
    if (dragging) {
        const D2D1_RECT_F track = TrackRect();
        const D2D1_RECT_F thumb = ThumbRect();
        const float thumbH = RectHeight(thumb);
        const float travel = (std::max)(1.0f, RectHeight(track) - thumbH);
        const float desiredTop = y - dragGrabOffsetY;
        const float ratio = std::clamp((desiredTop - track.top) / travel, 0.0f, 1.0f);
        const float next = ratio * maxScrollY;
        if (std::fabs(next - scrollY) >= 0.1f) {
            scrollY = next;
            return true;
        }
        return false;
    }
    const bool nowHovered = HitTestTrack(x, y);
    if (nowHovered != hovered) {
        hovered = nowHovered;
        return true;
    }
    return false;
}

bool StorageAnalysisView::ScrollbarState::OnMouseLeave() noexcept {
    if (dragging) {
        return false;
    }
    if (hovered) {
        hovered = false;
        return true;
    }
    return false;
}

bool StorageAnalysisView::ScrollbarState::OnLButtonDown(float x, float y) noexcept {
    if (!HitTestTrack(x, y)) {
        return false;
    }
    const D2D1_RECT_F thumb = ThumbRect();
    const D2D1_RECT_F track = TrackRect();
    const float thumbH = RectHeight(thumb);
    if (y >= thumb.top && y <= thumb.bottom) {
        dragging = true;
        dragGrabOffsetY = y - thumb.top;
        return true;
    }
    const float travel = (std::max)(1.0f, RectHeight(track) - thumbH);
    const float desiredTop = y - thumbH * 0.5f;
    const float ratio = std::clamp((desiredTop - track.top) / travel, 0.0f, 1.0f);
    scrollY = ratio * maxScrollY;
    dragging = true;
    dragGrabOffsetY = thumbH * 0.5f;
    return true;
}

bool StorageAnalysisView::ScrollbarState::OnLButtonUp() noexcept {
    if (!dragging) {
        return false;
    }
    dragging = false;
    return true;
}

void StorageAnalysisView::ScrollbarState::Render(ID2D1DeviceContext* ctx,
                                                 Renderer& renderer,
                                                 const UiTheme& theme) const {
    if (!Visible()) {
        return;
    }
    if (hovered || dragging) {
        UiFillRoundedRect(ctx, TrackRect(), renderer.SolidBrush(WithAlpha(theme.surfaceSubtle, 0.45f)), 4.0f);
    }
    const D2D1_RECT_F thumb = ThumbRect();
    const float alpha = dragging ? 0.62f : (hovered ? 0.48f : 0.30f);
    UiFillRoundedRect(ctx, thumb, renderer.SolidBrush(WithAlpha(theme.textSecondary, alpha)),
                      RectWidth(thumb) * 0.5f);
}

// ===========================================================================
// StorageAnalysisView Lifecycle & Configuration
// ===========================================================================

StorageAnalysisView::StorageAnalysisView() {
    RefreshDrives();
}

StorageAnalysisView::~StorageAnalysisView() = default;

void StorageAnalysisView::SetCallbacks(StorageAnalysisViewCallbacks callbacks) {
    callbacks_ = std::move(callbacks);
}

void StorageAnalysisView::RefreshDrives() {
    drives_ = QueryAllDriveMetadata();
    if (scopePath_.empty() && !drives_.empty()) {
        scopePath_ = drives_.front().rootPath;
    }
    layoutDirty_ = true;
    NotifyRepaint();
}

void StorageAnalysisView::SetDrives(std::vector<DriveMetadata> drives) {
    drives_ = std::move(drives);
    layoutDirty_ = true;
    NotifyRepaint();
}

void StorageAnalysisView::SetScopePath(const std::wstring& scopePath) {
    if (scopePath_ == scopePath) {
        return;
    }
    scopePath_ = scopePath;
    layoutDirty_ = true;
    NotifyRepaint();
}

void StorageAnalysisView::SetTree(std::shared_ptr<const StorageTree> tree) {
    tree_ = std::move(tree);
    ++treeGeneration_;
    cachedCatFilter_ = -2;
    for (auto& rows : cachedCatTabRows_) {
        rows.clear();
    }
    if (tree_ && !tree_->rootPath.empty()) {
        scopePath_ = tree_->rootPath;
    }
    selectedRow_ = -1;
    dataDirty_ = true;
    layoutDirty_ = true;
    NotifyRepaint();
}

void StorageAnalysisView::SetScanProgress(bool scanning, uint64_t files, uint64_t folders, uint64_t bytes) {
    const bool changed = (scanning_ != scanning);
    scanning_ = scanning;
    scanFiles_ = files;
    scanFolders_ = folders;
    scanBytes_ = bytes;
    if (changed) {
        layoutDirty_ = true;
    }
    NotifyRepaint();
}

void StorageAnalysisView::SetUseAllocated(bool useAllocated) {
    if (useAllocated_ == useAllocated) {
        return;
    }
    useAllocated_ = useAllocated;
    dataDirty_ = true;
    layoutDirty_ = true;
    if (callbacks_.onMetricModeChanged) {
        callbacks_.onMetricModeChanged(useAllocated_);
    }
    NotifyRepaint();
}

void StorageAnalysisView::SetActiveCategoryFilter(int8_t categoryIndex) {
    if (categoryIndex < -1 || categoryIndex >= static_cast<int8_t>(kStorageCategoryCount)) {
        categoryIndex = -1;
    }
    if (activeCategoryFilter_ == categoryIndex) {
        return;
    }
    activeCategoryFilter_ = categoryIndex;
    selectedRow_ = -1;
    dataDirty_ = true;
    layoutDirty_ = true;
    NotifyRepaint();
}

void StorageAnalysisView::SetActiveTab(LeaderboardTab tab) {
    if (activeTab_ == tab) {
        return;
    }
    activeTab_ = tab;
    selectedRow_ = -1;
    if (activeCategoryFilter_ >= 0 &&
        cachedCatFilter_ == activeCategoryFilter_ &&
        cachedCatTreeGen_ == treeGeneration_ &&
        cachedCatAlloc_ == useAllocated_) {
        leaderboardRows_ = cachedCatTabRows_[static_cast<size_t>(activeTab_)];
        tabCounts_ = cachedCatTabCounts_;
        dataDirty_ = false;
    } else {
        dataDirty_ = true;
    }
    layoutDirty_ = true;
    NotifyRepaint();
}

std::optional<ExplorerFileItem> StorageAnalysisView::SelectedItem() const {
    return BuildFileItemForRow(selectedRow_);
}

std::wstring StorageAnalysisView::SelectedPath() const {
    if (!tree_ || selectedRow_ < 0 || static_cast<size_t>(selectedRow_) >= leaderboardRows_.size()) {
        return {};
    }
    const LeaderboardRow& row = leaderboardRows_[static_cast<size_t>(selectedRow_)];
    if (row.nodeIdx < tree_->nodes.size()) {
        return tree_->FullPathOf(row.nodeIdx);
    }
    return {};
}

void StorageAnalysisView::ClearDeviceResources() {
    // Device-independent text formats survive device loss; no device bitmaps owned directly.
}

void StorageAnalysisView::SetBounds(const D2D1_RECT_F& bounds) {
    if (bounds_.left == bounds.left && bounds_.top == bounds.top &&
        bounds_.right == bounds.right && bounds_.bottom == bounds.bottom) {
        return;
    }
    bounds_ = bounds;
    layoutDirty_ = true;
}

// ===========================================================================
// Recursive Cross-Filtered Leaderboard Engine
// ===========================================================================

void StorageAnalysisView::RebuildLeaderboardData() {
    leaderboardRows_.clear();
    tabCounts_ = {0, 0, 0, 0};
    largestFolderNodeIdx_ = UINT32_MAX;
    dataDirty_ = false;

    if (!tree_ || tree_->Empty()) {
        return;
    }

    const size_t nodeCount = tree_->nodes.size();
    const bool alloc = useAllocated_;

    // Locate overall largest top-level/subtree folder for the KPI strip.
    if (!tree_->topLargestFolders.empty()) {
        uint32_t bestIdx = tree_->topLargestFolders.front();
        if (alloc) {
            uint64_t bestBytes = 0;
            for (uint32_t idx : tree_->topLargestFolders) {
                if (idx < nodeCount) {
                    const uint64_t m = tree_->MetricBytes(idx, true);
                    if (m > bestBytes) {
                        bestBytes = m;
                        bestIdx = idx;
                    }
                }
            }
        }
        largestFolderNodeIdx_ = bestIdx;
    }

    constexpr size_t kMaxFileRows = 200;
    constexpr size_t kMaxFolderRows = 100;
    constexpr size_t kMaxRecentRows = 200;
    constexpr uint64_t kRecentMinBytes = 10ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kThirtyDaysFt = 30ULL * 24ULL * 60ULL * 60ULL * 10'000'000ULL;

    FILETIME nowFt{};
    GetSystemTimeAsFileTime(&nowFt);
    const uint64_t now64 = (static_cast<uint64_t>(nowFt.dwHighDateTime) << 32) | nowFt.dwLowDateTime;
    const uint64_t recentCutoff = now64 > kThirtyDaysFt ? (now64 - kThirtyDaysFt) : 0ULL;

    if (activeCategoryFilter_ < 0) {
        // Unfiltered fast path directly from finalized StorageTree leaderboards.
        tabCounts_[0] = (std::min)(kMaxFileRows, tree_->topLargestFiles.size());
        tabCounts_[1] = (std::min)(kMaxFolderRows, tree_->topLargestFolders.size());
        tabCounts_[2] = (std::min)(kMaxRecentRows, tree_->recentLargeFiles.size());
        tabCounts_[3] = tree_->extensionBreakdown.size();

        auto populateNodes = [&](const std::vector<uint32_t>& source, size_t maxRows) {
            std::vector<uint32_t> indices;
            indices.reserve((std::min)(maxRows, source.size()));
            for (uint32_t idx : source) {
                if (idx < nodeCount) {
                    indices.push_back(idx);
                }
            }
            if (alloc && indices.size() > 1) {
                std::sort(indices.begin(), indices.end(), [this](uint32_t a, uint32_t b) noexcept {
                    const uint64_t ma = tree_->MetricBytes(a, true);
                    const uint64_t mb = tree_->MetricBytes(b, true);
                    if (ma != mb) return ma > mb;
                    return tree_->nodes[a].logicalBytes > tree_->nodes[b].logicalBytes;
                });
            }
            if (indices.size() > maxRows) {
                indices.resize(maxRows);
            }
            uint64_t maxBytes = 0;
            for (uint32_t idx : indices) {
                maxBytes = (std::max)(maxBytes, tree_->MetricBytes(idx, alloc));
            }
            leaderboardRows_.reserve(indices.size());
            for (uint32_t idx : indices) {
                const StorageNode& n = tree_->nodes[idx];
                LeaderboardRow row{};
                row.nodeIdx = idx;
                row.extId = n.extId;
                row.categoryIndex = n.categoryIndex;
                row.isDir = n.IsDir();
                row.isCloudPlaceholder = n.IsCloudPlaceholder();
                row.isSparseOrCompressed = n.IsSparseOrCompressed();
                row.name = std::wstring(tree_->NameOf(idx));
                if (n.parentIdx < nodeCount) {
                    row.secondaryText = tree_->FullPathOf(n.parentIdx);
                }
                row.logicalBytes = n.logicalBytes;
                row.allocatedBytes = n.allocatedBytes;
                row.allocatedKnown = n.IsAllocatedKnown();
                row.modifiedTime = n.modifiedTime;
                row.fileCount = n.fileCount;
                const uint64_t metric = tree_->MetricBytes(idx, alloc);
                row.barRatio = maxBytes > 0
                                   ? static_cast<float>(static_cast<double>(metric) / static_cast<double>(maxBytes))
                                   : 0.0f;
                leaderboardRows_.push_back(std::move(row));
            }
        };

        switch (activeTab_) {
            case LeaderboardTab::LargestFiles:
                populateNodes(tree_->topLargestFiles, kMaxFileRows);
                break;
            case LeaderboardTab::LargestFolders:
                populateNodes(tree_->topLargestFolders, kMaxFolderRows);
                break;
            case LeaderboardTab::RecentLarge:
                populateNodes(tree_->recentLargeFiles, kMaxRecentRows);
                break;
            case LeaderboardTab::FileExtensions: {
                std::vector<ExtensionSummary> exts = tree_->extensionBreakdown;
                if (alloc) {
                    std::sort(exts.begin(), exts.end(), [](const ExtensionSummary& a, const ExtensionSummary& b) noexcept {
                        if (a.allocatedBytes != b.allocatedBytes) return a.allocatedBytes > b.allocatedBytes;
                        return a.logicalBytes > b.logicalBytes;
                    });
                }
                uint64_t maxBytes = 0;
                for (const ExtensionSummary& es : exts) {
                    maxBytes = (std::max)(maxBytes, alloc ? es.allocatedBytes : es.logicalBytes);
                }
                leaderboardRows_.reserve(exts.size());
                for (const ExtensionSummary& es : exts) {
                    const std::wstring_view extView = tree_->ExtensionOf(es.extId);
                    LeaderboardRow row{};
                    row.extId = es.extId;
                    row.categoryIndex = es.categoryIndex;
                    row.name = extView.empty() ? std::wstring(L"(no extension)") : std::wstring(extView);
                    row.secondaryText = StorageTree::CategoryLabel(es.categoryIndex);
                    row.logicalBytes = es.logicalBytes;
                    row.allocatedBytes = es.allocatedBytes;
                    row.allocatedKnown = true;
                    row.fileCount = es.fileCount;
                    const uint64_t metric = alloc ? es.allocatedBytes : es.logicalBytes;
                    row.barRatio = maxBytes > 0
                                       ? static_cast<float>(static_cast<double>(metric) / static_cast<double>(maxBytes))
                                       : 0.0f;
                    leaderboardRows_.push_back(std::move(row));
                }
                break;
            }
        }
        return;
    }

    // Active Category Cross-Filter: reuse cached rollup when only the tab changed.
    if (cachedCatFilter_ == activeCategoryFilter_ &&
        cachedCatTreeGen_ == treeGeneration_ &&
        cachedCatAlloc_ == alloc) {
        tabCounts_ = cachedCatTabCounts_;
        leaderboardRows_ = cachedCatTabRows_[static_cast<size_t>(activeTab_)];
        return;
    }

    const uint8_t targetCat = static_cast<uint8_t>(activeCategoryFilter_);

    // 1. Recursive bottom-up rollup strictly for targetCat so Largest Folders
    //    accurately ranks folders by their recursive total within this category.
    //    Detect parent-before-child BFS layout to skip allocating bfsOrder.
    const StorageNode* const nodesData = tree_->nodes.data();
    bool isParentBeforeChild = true;
    for (uint32_t u = 0; u < static_cast<uint32_t>(nodeCount); ++u) {
        const StorageNode& n = nodesData[u];
        if (n.IsDir() && n.childCount > 0) {
            if (n.firstChildIdx <= u || n.firstChildIdx >= nodeCount ||
                n.childCount > nodeCount - n.firstChildIdx) {
                isParentBeforeChild = false;
                break;
            }
        }
    }

    std::vector<uint64_t> catLogical(nodeCount, 0);
    std::vector<uint64_t> catAlloc(nodeCount, 0);
    std::vector<uint32_t> catFiles(nodeCount, 0);

    std::priority_queue<RankedIdx, std::vector<RankedIdx>, RankedIdxMinCmp> fileHeap;
    std::priority_queue<RankedIdx, std::vector<RankedIdx>, RankedIdxMinCmp> folderHeap;
    std::priority_queue<RankedIdx, std::vector<RankedIdx>, RankedIdxMinCmp> recentHeap;

    size_t matchingFiles = 0;
    size_t matchingFolders = 0;
    size_t matchingRecent = 0;

    auto processNode = [&](uint32_t u) {
        const StorageNode& n = nodesData[u];
        if (!n.IsDir()) {
            if (n.categoryIndex == targetCat) {
                const uint64_t aBytes = n.IsAllocatedKnown() ? n.allocatedBytes : n.logicalBytes;
                catLogical[u] = n.logicalBytes;
                catAlloc[u] = aBytes;
                catFiles[u] = 1;
                const uint64_t metric = alloc ? aBytes : n.logicalBytes;
                if (metric > 0 || n.logicalBytes > 0) {
                    ++matchingFiles;
                    PushTopK(fileHeap, kMaxFileRows, RankedIdx{metric, n.logicalBytes, u});
                    if (metric >= kRecentMinBytes && n.modifiedTime >= recentCutoff) {
                        ++matchingRecent;
                        PushTopK(recentHeap, kMaxRecentRows, RankedIdx{metric, n.logicalBytes, u});
                    }
                }
            }
            return;
        }

        uint64_t sumL = 0;
        uint64_t sumA = 0;
        uint32_t sumF = 0;
        if (n.childCount > 0 && n.firstChildIdx < nodeCount) {
            const uint32_t end = (std::min)(static_cast<uint32_t>(nodeCount), n.firstChildIdx + n.childCount);
            for (uint32_t c = n.firstChildIdx; c < end; ++c) {
                sumL += catLogical[c];
                sumA += catAlloc[c];
                sumF += catFiles[c];
            }
        }
        catLogical[u] = sumL;
        catAlloc[u] = sumA;
        catFiles[u] = sumF;

        const uint64_t metric = alloc ? sumA : sumL;
        if (u != 0 && metric > 0) {
            ++matchingFolders;
            PushTopK(folderHeap, kMaxFolderRows, RankedIdx{metric, sumL, u});
        }
    };

    if (isParentBeforeChild) {
        for (size_t i = nodeCount; i > 0; --i) {
            processNode(static_cast<uint32_t>(i - 1));
        }
    } else {
        std::vector<uint32_t> bfsOrder;
        bfsOrder.reserve(nodeCount);
        bfsOrder.push_back(0);
        for (size_t cursor = 0; cursor < bfsOrder.size(); ++cursor) {
            const uint32_t u = bfsOrder[cursor];
            const StorageNode& dir = nodesData[u];
            if (!dir.IsDir() || dir.childCount == 0 || dir.firstChildIdx >= nodeCount) {
                continue;
            }
            const uint32_t end = (std::min)(static_cast<uint32_t>(nodeCount), dir.firstChildIdx + dir.childCount);
            for (uint32_t c = dir.firstChildIdx; c < end; ++c) {
                if (bfsOrder.size() < nodeCount) {
                    bfsOrder.push_back(c);
                }
            }
        }
        for (size_t i = bfsOrder.size(); i > 0; --i) {
            processNode(bfsOrder[i - 1]);
        }
    }

    std::vector<ExtensionSummary> filteredExts;
    for (const ExtensionSummary& es : tree_->extensionBreakdown) {
        if (es.categoryIndex == targetCat) {
            filteredExts.push_back(es);
        }
    }
    if (alloc) {
        std::sort(filteredExts.begin(), filteredExts.end(),
                  [](const ExtensionSummary& a, const ExtensionSummary& b) noexcept {
                      if (a.allocatedBytes != b.allocatedBytes) return a.allocatedBytes > b.allocatedBytes;
                      return a.logicalBytes > b.logicalBytes;
                  });
    }

    tabCounts_[0] = (std::min)(kMaxFileRows, matchingFiles);
    tabCounts_[1] = (std::min)(kMaxFolderRows, matchingFolders);
    tabCounts_[2] = (std::min)(kMaxRecentRows, matchingRecent);
    tabCounts_[3] = filteredExts.size();

    auto buildRowsFromHeap = [&](std::priority_queue<RankedIdx, std::vector<RankedIdx>, RankedIdxMinCmp>& heap,
                                 bool useCategorySums) -> std::vector<LeaderboardRow> {
        std::vector<LeaderboardRow> rows;
        const std::vector<uint32_t> top = DrainTopKDesc(heap);
        uint64_t maxBytes = 0;
        for (uint32_t idx : top) {
            const uint64_t m = useCategorySums ? (alloc ? catAlloc[idx] : catLogical[idx])
                                               : tree_->MetricBytes(idx, alloc);
            maxBytes = (std::max)(maxBytes, m);
        }
        rows.reserve(top.size());
        for (uint32_t idx : top) {
            const StorageNode& n = nodesData[idx];
            LeaderboardRow row{};
            row.nodeIdx = idx;
            row.extId = n.extId;
            row.categoryIndex = targetCat;
            row.isDir = n.IsDir();
            row.isCloudPlaceholder = n.IsCloudPlaceholder();
            row.isSparseOrCompressed = n.IsSparseOrCompressed();
            row.name = std::wstring(tree_->NameOf(idx));
            if (n.parentIdx < nodeCount) {
                row.secondaryText = tree_->FullPathOf(n.parentIdx);
            }
            if (useCategorySums) {
                row.logicalBytes = catLogical[idx];
                row.allocatedBytes = catAlloc[idx];
                row.allocatedKnown = true;
                row.fileCount = catFiles[idx];
            } else {
                row.logicalBytes = n.logicalBytes;
                row.allocatedBytes = n.allocatedBytes;
                row.allocatedKnown = n.IsAllocatedKnown();
                row.fileCount = n.fileCount;
            }
            row.modifiedTime = n.modifiedTime;
            const uint64_t metric = alloc ? (row.allocatedKnown ? row.allocatedBytes : row.logicalBytes)
                                          : row.logicalBytes;
            row.barRatio = maxBytes > 0
                               ? static_cast<float>(static_cast<double>(metric) / static_cast<double>(maxBytes))
                               : 0.0f;
            rows.push_back(std::move(row));
        }
        return rows;
    };

    cachedCatTabRows_[0] = buildRowsFromHeap(fileHeap, false);
    cachedCatTabRows_[1] = buildRowsFromHeap(folderHeap, true);
    cachedCatTabRows_[2] = buildRowsFromHeap(recentHeap, false);
    {
        std::vector<LeaderboardRow> extRows;
        uint64_t maxBytes = 0;
        for (const ExtensionSummary& es : filteredExts) {
            maxBytes = (std::max)(maxBytes, alloc ? es.allocatedBytes : es.logicalBytes);
        }
        extRows.reserve(filteredExts.size());
        for (const ExtensionSummary& es : filteredExts) {
            const std::wstring_view extView = tree_->ExtensionOf(es.extId);
            LeaderboardRow row{};
            row.extId = es.extId;
            row.categoryIndex = es.categoryIndex;
            row.name = extView.empty() ? std::wstring(L"(no extension)") : std::wstring(extView);
            row.secondaryText = StorageTree::CategoryLabel(es.categoryIndex);
            row.logicalBytes = es.logicalBytes;
            row.allocatedBytes = es.allocatedBytes;
            row.allocatedKnown = true;
            row.fileCount = es.fileCount;
            const uint64_t metric = alloc ? es.allocatedBytes : es.logicalBytes;
            row.barRatio = maxBytes > 0
                               ? static_cast<float>(static_cast<double>(metric) / static_cast<double>(maxBytes))
                               : 0.0f;
            extRows.push_back(std::move(row));
        }
        cachedCatTabRows_[3] = std::move(extRows);
    }
    cachedCatTabCounts_ = tabCounts_;
    cachedCatTreeGen_ = treeGeneration_;
    cachedCatFilter_ = activeCategoryFilter_;
    cachedCatAlloc_ = alloc;

    leaderboardRows_ = cachedCatTabRows_[static_cast<size_t>(activeTab_)];
}

// ===========================================================================
// Responsive Content-Space Layout
// ===========================================================================

void StorageAnalysisView::RebuildLayout() {
    layoutDirty_ = false;
    driveCards_.clear();
    categoryLayouts_.clear();

    const float viewW = RectWidth(bounds_);
    if (viewW <= 1.0f) {
        contentHeight_ = 0.0f;
        scrollbar_.SetMetrics(bounds_, 0.0f);
        return;
    }

    const float scrollbarReserve = ScrollbarState::kTrackHitWidth + 2.0f;
    contentLeft_ = bounds_.left + kPadX;
    contentRight_ = (std::max)(contentLeft_ + 200.0f, bounds_.right - kPadX - scrollbarReserve);
    const float cw = contentRight_ - contentLeft_;

    float y = bounds_.top + kPadY;

    // 1. Header Bar.
    headerRowRect_ = D2D1::RectF(contentLeft_, y, contentRight_, y + kHeaderRowHeight);
    const float btnH = 30.0f;
    const float btnTop = y + (kHeaderRowHeight - btnH) * 0.5f;
    const float btnBot = btnTop + btnH;

    const std::wstring scopeLabel = DisplayScopeLabel();
    const float scopeW = std::clamp(EstimateTextWidth(scopeLabel, 14.0f, true) + 52.0f, 150.0f,
                                    (std::min)(260.0f, cw * 0.36f));
    scopePickerRect_ = D2D1::RectF(contentLeft_, btnTop, contentLeft_ + scopeW, btnBot);

    float rx = contentRight_;
    const float diskMapW = 148.0f;
    openDiskMapRect_ = D2D1::RectF(rx - diskMapW, btnTop, rx, btnBot);
    rx -= diskMapW + 8.0f;

    const float scanW = scanning_ ? 88.0f : 112.0f;
    scanButtonRect_ = D2D1::RectF(rx - scanW, btnTop, rx, btnBot);
    rx -= scanW + 10.0f;

    if (rx - 122.0f > scopePickerRect_.right + 16.0f) {
        const float allocW = 66.0f;
        metricAllocatedRect_ = D2D1::RectF(rx - allocW, btnTop, rx, btnBot);
        rx -= allocW;
        const float sizeW = 54.0f;
        metricLogicalRect_ = D2D1::RectF(rx - sizeW, btnTop, rx, btnBot);
    } else {
        metricLogicalRect_ = {};
        metricAllocatedRect_ = {};
    }

    y += kHeaderRowHeight + kSectionGap;

    // 2. Drives & Volumes Cards.
    drivesTitleY_ = y;
    y += 24.0f;

    if (!drives_.empty()) {
        int cols = static_cast<int>(std::floor((cw + kDriveCardGap) / (248.0f + kDriveCardGap)));
        cols = std::clamp(cols, 1, 4);
        const float cardW = (cw - static_cast<float>(cols - 1) * kDriveCardGap) / static_cast<float>(cols);

        for (size_t i = 0; i < drives_.size(); ++i) {
            const int rowIdx = static_cast<int>(i) / cols;
            const int colIdx = static_cast<int>(i) % cols;
            const float cx = contentLeft_ + static_cast<float>(colIdx) * (cardW + kDriveCardGap);
            const float cy = y + static_cast<float>(rowIdx) * (kDriveCardHeight + kDriveCardGap);

            DriveCardLayout card{};
            card.driveIndex = i;
            card.cardRect = D2D1::RectF(cx, cy, cx + cardW, cy + kDriveCardHeight);

            const float actH = 24.0f;
            const float actTop = card.cardRect.bottom - 10.0f - actH;
            const float actBot = actTop + actH;
            card.analyzeRect = D2D1::RectF(cx + 12.0f, actTop, cx + 82.0f, actBot);
            card.diskMapRect = D2D1::RectF(cx + 90.0f, actTop, cx + 168.0f, actBot);
            driveCards_.push_back(card);
        }

        const int totalRows = (static_cast<int>(drives_.size()) + cols - 1) / cols;
        y += static_cast<float>(totalRows) * kDriveCardHeight +
             static_cast<float>((std::max)(0, totalRows - 1)) * kDriveCardGap + kSectionGap;
    } else {
        y += 32.0f + kSectionGap;
    }

    // 3. KPI Summary Strip.
    kpiStripRect_ = D2D1::RectF(contentLeft_, y, contentRight_, y + kKpiStripHeight);
    const float kpiColW = cw / 5.0f;
    kpiLargestFolderRect_ = D2D1::RectF(contentLeft_ + kpiColW * 4.0f + 4.0f, y + 4.0f,
                                        contentRight_ - 4.0f, y + kKpiStripHeight - 4.0f);
    y += kKpiStripHeight + kSectionGap;

    // 4. Interactive Category Breakdown Bar + Chips.
    catTitleY_ = y;
    clearFilterRect_ = {};
    if (activeCategoryFilter_ >= 0) {
        clearFilterRect_ = D2D1::RectF(contentRight_ - 84.0f, y - 2.0f, contentRight_, y + 22.0f);
    }
    y += 26.0f;

    catBarRect_ = D2D1::RectF(contentLeft_, y, contentRight_, y + kCatBarHeight);
    y += kCatBarHeight + 12.0f;

    if (tree_ && !tree_->categoryBreakdown.empty()) {
        std::vector<CategorySummary> cats = tree_->categoryBreakdown;
        if (useAllocated_) {
            std::sort(cats.begin(), cats.end(), [](const CategorySummary& a, const CategorySummary& b) noexcept {
                if (a.allocatedBytes != b.allocatedBytes) return a.allocatedBytes > b.allocatedBytes;
                return a.logicalBytes > b.logicalBytes;
            });
        }

        uint64_t totalCatBytes = 0;
        for (const CategorySummary& cs : cats) {
            totalCatBytes += useAllocated_ ? cs.allocatedBytes : cs.logicalBytes;
        }

        float barX = catBarRect_.left;
        const float barTotalW = RectWidth(catBarRect_);
        float chipX = contentLeft_;
        float chipY = y;

        for (size_t i = 0; i < cats.size(); ++i) {
            const CategorySummary& cs = cats[i];
            const uint64_t bytes = useAllocated_ ? cs.allocatedBytes : cs.logicalBytes;
            if (bytes == 0) {
                continue;
            }
            const float ratio = totalCatBytes > 0
                                    ? static_cast<float>(static_cast<double>(bytes) / static_cast<double>(totalCatBytes))
                                    : 0.0f;
            float segW = barTotalW * ratio;
            if (segW < 3.0f) segW = 3.0f;
            if (i + 1 == cats.size() || barX + segW > catBarRect_.right) {
                segW = (std::max)(0.0f, catBarRect_.right - barX);
            }

            const std::wstring chipText = cs.label + L"  " + FormatSize(bytes) + L" · " + FormatPercent(ratio * 100.0f);
            const float chipW = std::clamp(EstimateTextWidth(chipText, 12.0f, true) + 30.0f, 118.0f,
                                           (std::min)(260.0f, cw));
            if (chipX > contentLeft_ && chipX + chipW > contentRight_) {
                chipX = contentLeft_;
                chipY += kCatChipHeight + kCatChipGap;
            }

            CategorySegmentLayout seg{};
            seg.categoryIndex = cs.categoryIndex;
            seg.bytes = bytes;
            seg.fileCount = cs.fileCount;
            seg.percent = ratio * 100.0f;
            seg.barRect = D2D1::RectF(barX, catBarRect_.top, barX + segW, catBarRect_.bottom);
            seg.chipRect = D2D1::RectF(chipX, chipY, chipX + chipW, chipY + kCatChipHeight);
            categoryLayouts_.push_back(seg);

            barX += segW;
            chipX += chipW + kCatChipGap;
        }

        y = chipY + kCatChipHeight + kSectionGap;
    } else {
        y += 28.0f + kSectionGap;
    }

    // 5. Tabbed Actionable Leaderboards.
    leaderboardTabsY_ = y;
    const std::array<std::wstring, 4> tabLabels = {
        L"Largest Files (" + FormatCount(tabCounts_[0]) + L")",
        L"Largest Folders (" + FormatCount(tabCounts_[1]) + L")",
        L"Recent Large >10 MB (" + FormatCount(tabCounts_[2]) + L")",
        L"File Extensions (" + FormatCount(tabCounts_[3]) + L")",
    };

    float tx = contentLeft_;
    for (size_t i = 0; i < 4; ++i) {
        const float tw = std::clamp(EstimateTextWidth(tabLabels[i], 12.5f, true) + 22.0f, 108.0f, 210.0f);
        tabRects_[i] = D2D1::RectF(tx, y, (std::min)(contentRight_, tx + tw), y + kTabHeight);
        tx += tw + 6.0f;
    }
    y += kTabHeight + 8.0f;

    leaderboardHeaderRect_ = D2D1::RectF(contentLeft_, y, contentRight_, y + kLeaderboardHeaderHeight);
    y += kLeaderboardHeaderHeight;
    leaderboardRowsTopY_ = y;

    const float rowsH = leaderboardRows_.empty()
                            ? 68.0f
                            : static_cast<float>(leaderboardRows_.size()) * kLeaderboardRowHeight;
    y += rowsH + kPadY;

    contentHeight_ = (std::max)(0.0f, y - bounds_.top);
    scrollbar_.SetMetrics(bounds_, contentHeight_);
}

StorageAnalysisView::LeaderboardCols StorageAnalysisView::ComputeLeaderboardCols(
    float left, float right, float top, float bottom) const noexcept {
    LeaderboardCols c{};
    const float w = (std::max)(0.0f, right - left);

    const float sizeW = 136.0f;
    const float onDiskW = 116.0f;
    const float modW = 114.0f;
    const float locMinW = 160.0f;
    const float nameMinW = 180.0f;

    c.showModified = (w >= nameMinW + sizeW + onDiskW + modW);
    c.showLocation = (w >= nameMinW + sizeW + onDiskW + (c.showModified ? modW : 0.0f) + locMinW);

    float rx = right;
    if (c.showModified) {
        c.modified = D2D1::RectF(rx - modW, top, rx, bottom);
        rx -= modW;
    }
    if (c.showLocation) {
        const float locW = std::clamp((rx - left - sizeW - onDiskW) * 0.42f, locMinW, 300.0f);
        c.location = D2D1::RectF(rx - locW, top, rx, bottom);
        rx -= locW;
    }
    c.onDisk = D2D1::RectF(rx - onDiskW, top, rx, bottom);
    rx -= onDiskW;

    c.size = D2D1::RectF(rx - sizeW, top, rx, bottom);
    rx -= sizeW;

    c.name = D2D1::RectF(left, top, (std::max)(left, rx), bottom);
    return c;
}

// ===========================================================================
// Text Formats & Rendering
// ===========================================================================

void StorageAnalysisView::EnsureTextFormats(IDWriteFactory* dwriteFactory) {
    if (!dwriteFactory || textBodyLeft_) {
        return;
    }
    textTitleLeft_ = CreateCachedFormat(dwriteFactory, 18.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                        DWRITE_TEXT_ALIGNMENT_LEADING, true);
    textSubtitleLeft_ = CreateCachedFormat(dwriteFactory, 14.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                           DWRITE_TEXT_ALIGNMENT_LEADING, true);
    textKpiValueLeft_ = CreateCachedFormat(dwriteFactory, 18.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                           DWRITE_TEXT_ALIGNMENT_LEADING, true);
    textBodyLeft_ = CreateCachedFormat(dwriteFactory, 13.0f, DWRITE_FONT_WEIGHT_REGULAR,
                                       DWRITE_TEXT_ALIGNMENT_LEADING, true);
    textBodyRight_ = CreateCachedFormat(dwriteFactory, 13.0f, DWRITE_FONT_WEIGHT_REGULAR,
                                        DWRITE_TEXT_ALIGNMENT_TRAILING, false);
    textBodySemiboldLeft_ = CreateCachedFormat(dwriteFactory, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                               DWRITE_TEXT_ALIGNMENT_LEADING, true);
    textBodyCenter_ = CreateCachedFormat(dwriteFactory, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                         DWRITE_TEXT_ALIGNMENT_CENTER, true);
    textCaptionLeft_ = CreateCachedFormat(dwriteFactory, 11.5f, DWRITE_FONT_WEIGHT_REGULAR,
                                          DWRITE_TEXT_ALIGNMENT_LEADING, true);
    textCaptionRight_ = CreateCachedFormat(dwriteFactory, 11.5f, DWRITE_FONT_WEIGHT_REGULAR,
                                           DWRITE_TEXT_ALIGNMENT_TRAILING, false);
    textCaptionCenter_ = CreateCachedFormat(dwriteFactory, 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                            DWRITE_TEXT_ALIGNMENT_CENTER, true);
    textCaptionSemiboldLeft_ = CreateCachedFormat(dwriteFactory, 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                  DWRITE_TEXT_ALIGNMENT_LEADING, true);
}

void StorageAnalysisView::Render(ID2D1DeviceContext* ctx,
                                 Renderer& renderer,
                                 const UiTheme& theme,
                                 IconCache* iconCache,
                                 bool darkTheme) {
    if (!ctx || RectWidth(bounds_) <= 1.0f || RectHeight(bounds_) <= 1.0f) {
        return;
    }

    lastDpiScale_ = renderer.DpiScale();
    EnsureTextFormats(renderer.DWriteFactory());

    if (dataDirty_) {
        RebuildLeaderboardData();
        layoutDirty_ = true;
    }
    if (layoutDirty_) {
        RebuildLayout();
    }

    ctx->PushAxisAlignedClip(bounds_, D2D1_ANTIALIAS_MODE_ALIASED);
    ctx->FillRectangle(bounds_, renderer.SolidBrush(theme.contentLayerOpaque));

    const float sy = scrollbar_.scrollY;

    RenderHeader(ctx, renderer, theme, sy, darkTheme);
    RenderDrivesSection(ctx, renderer, theme, sy, darkTheme);
    RenderKpiStrip(ctx, renderer, theme, sy);
    RenderCategorySection(ctx, renderer, theme, sy, darkTheme);
    RenderLeaderboardSection(ctx, renderer, theme, iconCache, sy, darkTheme);

    scrollbar_.Render(ctx, renderer, theme);
    ctx->PopAxisAlignedClip();
}

void StorageAnalysisView::RenderHeader(ID2D1DeviceContext* ctx,
                                       Renderer& renderer,
                                       const UiTheme& theme,
                                       float scrollY,
                                       bool darkTheme) {
    const D2D1_RECT_F rowR = ShiftY(headerRowRect_, -scrollY);
    if (rowR.bottom < bounds_.top || rowR.top > bounds_.bottom) {
        return;
    }

    // Scope selector pill.
    const D2D1_RECT_F scopeR = ShiftY(scopePickerRect_, -scrollY);
    const bool scopeHov = (hovered_.kind == HitKind::ScopePicker);
    const bool scopePrs = (pressed_.kind == HitKind::ScopePicker);
    UiFillRoundedRect(ctx, scopeR,
                      renderer.SolidBrush(scopePrs ? theme.controlPress
                                                   : (scopeHov ? theme.controlHover : theme.controlFill)),
                      6.0f);
    UiDrawRoundedRect(ctx, scopeR, renderer.SolidBrush(theme.controlStroke), 6.0f, 1.0f);
    DrawTextClipped(ctx, renderer.GetTextFormat(TextStyle::Icon14), kGlyphDrive,
                    D2D1::RectF(scopeR.left + 8.0f, scopeR.top, scopeR.left + 26.0f, scopeR.bottom),
                    renderer.SolidBrush(theme.accent));
    DrawTextClipped(ctx, textBodySemiboldLeft_.Get(), DisplayScopeLabel(),
                    D2D1::RectF(scopeR.left + 28.0f, scopeR.top, scopeR.right - 22.0f, scopeR.bottom),
                    renderer.SolidBrush(theme.text));
    DrawTextClipped(ctx, renderer.GetTextFormat(TextStyle::Icon10), kGlyphChevronDown,
                    D2D1::RectF(scopeR.right - 22.0f, scopeR.top, scopeR.right - 6.0f, scopeR.bottom),
                    renderer.SolidBrush(theme.textSecondary));

    // Status text between scope pill and right buttons.
    const float statusLeft = scopeR.right + 14.0f;
    const float statusRight = (RectWidth(metricLogicalRect_) > 1.0f ? metricLogicalRect_.left : scanButtonRect_.left) - 12.0f;
    if (statusRight - statusLeft > 90.0f) {
        if (scanning_) {
            const float cy = (rowR.top + rowR.bottom) * 0.5f;
            const float pulse = 0.55f + 0.45f * std::sin(static_cast<float>(GetTickCount64() % 1400ULL) * 0.00448f);
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(statusLeft + 4.0f, cy), 3.5f, 3.5f),
                             renderer.SolidBrush(WithAlpha(theme.accent, pulse)));
            const std::wstring msg = L"Scanning… " + FormatCount(scanFiles_) + L" files · " + FormatSize(scanBytes_);
            DrawTextClipped(ctx, textCaptionLeft_.Get(), msg,
                            D2D1::RectF(statusLeft + 14.0f, rowR.top, statusRight, rowR.bottom),
                            renderer.SolidBrush(theme.textSecondary));
        } else if (tree_ && !tree_->Empty()) {
            std::wstring msg;
            if (tree_->scanElapsedMs > 0) {
                wchar_t secBuf[32]{};
                swprintf_s(secBuf, L"%.1fs", static_cast<double>(tree_->scanElapsedMs) / 1000.0);
                msg = std::wstring(L"Scanned in ") + secBuf;
            } else {
                msg = L"Scan complete";
            }
            if (tree_->isPartial) {
                msg += L" · Partial";
            }
            DrawTextClipped(ctx, textCaptionLeft_.Get(), msg,
                            D2D1::RectF(statusLeft, rowR.top, statusRight, rowR.bottom),
                            renderer.SolidBrush(theme.textTertiary));
        }
    }

    // Metric segmented toggle ([ Size ] | [ On Disk ]).
    if (RectWidth(metricLogicalRect_) > 1.0f) {
        auto drawMetricPill = [&](const D2D1_RECT_F& baseRect, HitKind kind, std::wstring_view label, bool active) {
            const D2D1_RECT_F r = ShiftY(baseRect, -scrollY);
            const bool hov = (hovered_.kind == kind);
            const D2D1_COLOR_F bg = active
                                        ? WithAlpha(theme.accent, darkTheme ? 0.22f : 0.14f)
                                        : (hov ? theme.controlHover : theme.controlFill);
            const D2D1_COLOR_F br = active ? WithAlpha(theme.accent, 0.55f) : theme.controlStroke;
            UiFillRoundedRect(ctx, r, renderer.SolidBrush(bg), 4.0f);
            UiDrawRoundedRect(ctx, r, renderer.SolidBrush(br), 4.0f, 1.0f);
            DrawTextClipped(ctx, textCaptionCenter_.Get(), label, r,
                            renderer.SolidBrush(active ? theme.accent : theme.textSecondary));
        };
        drawMetricPill(metricLogicalRect_, HitKind::MetricLogical, L"Size", !useAllocated_);
        drawMetricPill(metricAllocatedRect_, HitKind::MetricAllocated, L"On Disk", useAllocated_);
    }

    // Scan / Refresh / Cancel button.
    const D2D1_RECT_F scanR = ShiftY(scanButtonRect_, -scrollY);
    const bool scanHov = (hovered_.kind == HitKind::ScanOrCancel);
    const bool scanPrs = (pressed_.kind == HitKind::ScanOrCancel);
    const D2D1_COLOR_F scanBg = scanning_
                                    ? (scanHov ? WithAlpha(theme.error, 0.22f) : WithAlpha(theme.error, 0.14f))
                                    : (scanPrs ? theme.controlPress
                                               : (scanHov ? theme.controlHover : theme.controlFill));
    const D2D1_COLOR_F scanStroke = scanning_ ? WithAlpha(theme.error, 0.50f) : theme.controlStroke;
    const D2D1_COLOR_F scanFg = scanning_ ? theme.error : theme.text;
    UiFillRoundedRect(ctx, scanR, renderer.SolidBrush(scanBg), 5.0f);
    UiDrawRoundedRect(ctx, scanR, renderer.SolidBrush(scanStroke), 5.0f, 1.0f);
    DrawTextClipped(ctx, renderer.GetTextFormat(TextStyle::Icon12),
                    scanning_ ? kGlyphCancel : kGlyphRefresh,
                    D2D1::RectF(scanR.left + 8.0f, scanR.top, scanR.left + 24.0f, scanR.bottom),
                    renderer.SolidBrush(scanFg));
    DrawTextClipped(ctx, textBodyCenter_.Get(),
                    scanning_ ? L"Cancel" : (tree_ && !tree_->Empty() ? L"Refresh" : L"Scan"),
                    D2D1::RectF(scanR.left + 22.0f, scanR.top, scanR.right - 6.0f, scanR.bottom),
                    renderer.SolidBrush(scanFg));

    // 1-Click Accent "Open in Disk Map" button.
    const D2D1_RECT_F mapR = ShiftY(openDiskMapRect_, -scrollY);
    const bool mapHov = (hovered_.kind == HitKind::OpenDiskMap);
    const bool mapPrs = (pressed_.kind == HitKind::OpenDiskMap);
    const D2D1_COLOR_F mapBg = mapPrs ? WithAlpha(theme.accent, 0.85f)
                                      : (mapHov ? theme.accentHover : theme.accent);
    UiFillRoundedRect(ctx, mapR, renderer.SolidBrush(mapBg), 5.0f);
    DrawTextClipped(ctx, renderer.GetTextFormat(TextStyle::Icon12), kGlyphGrid,
                    D2D1::RectF(mapR.left + 10.0f, mapR.top, mapR.left + 26.0f, mapR.bottom),
                    renderer.SolidBrush(theme.textOnAccent));
    DrawTextClipped(ctx, textBodyCenter_.Get(), L"Open in Disk Map",
                    D2D1::RectF(mapR.left + 24.0f, mapR.top, mapR.right - 8.0f, mapR.bottom),
                    renderer.SolidBrush(theme.textOnAccent));
}

void StorageAnalysisView::RenderDrivesSection(ID2D1DeviceContext* ctx,
                                              Renderer& renderer,
                                              const UiTheme& theme,
                                              float scrollY,
                                              bool darkTheme) {
    const float titleTop = drivesTitleY_ - scrollY;
    if (titleTop + 24.0f >= bounds_.top && titleTop <= bounds_.bottom) {
        DrawTextClipped(ctx, textSubtitleLeft_.Get(), L"Drives & Volumes",
                        D2D1::RectF(contentLeft_, titleTop, contentRight_, titleTop + 22.0f),
                        renderer.SolidBrush(theme.text));
    }

    const std::wstring activeRoot = NormalizeDriveRoot(scopePath_);

    for (size_t i = 0; i < driveCards_.size(); ++i) {
        const DriveCardLayout& card = driveCards_[i];
        const D2D1_RECT_F cardR = ShiftY(card.cardRect, -scrollY);
        if (cardR.bottom < bounds_.top || cardR.top > bounds_.bottom) {
            continue;
        }
        const DriveMetadata& drv = drives_[card.driveIndex];
        const bool isActiveScope = !activeRoot.empty() && NormalizeDriveRoot(drv.rootPath) == activeRoot;

        UiFillRoundedRect(ctx, cardR, renderer.SolidBrush(theme.cardFill), 8.0f);
        UiDrawRoundedRect(ctx, cardR,
                          renderer.SolidBrush(isActiveScope ? WithAlpha(theme.accent, 0.65f) : theme.cardStroke),
                          8.0f, isActiveScope ? 1.5f : 1.0f);

        // Top row: Drive icon + DisplayName + filesystem badge.
        DrawTextClipped(ctx, renderer.GetTextFormat(TextStyle::Icon16), kGlyphDrive,
                        D2D1::RectF(cardR.left + 12.0f, cardR.top + 10.0f, cardR.left + 32.0f, cardR.top + 32.0f),
                        renderer.SolidBrush(isActiveScope ? theme.accent : theme.textSecondary));

        float nameRight = cardR.right - 12.0f;
        if (!drv.fileSystem.empty()) {
            const float fsW = std::clamp(EstimateTextWidth(drv.fileSystem, 11.0f, true) + 14.0f, 38.0f, 64.0f);
            const D2D1_RECT_F fsR = D2D1::RectF(cardR.right - 12.0f - fsW, cardR.top + 12.0f,
                                                cardR.right - 12.0f, cardR.top + 30.0f);
            UiFillRoundedRect(ctx, fsR, renderer.SolidBrush(theme.surfaceSubtle), 4.0f);
            DrawTextClipped(ctx, textCaptionCenter_.Get(), drv.fileSystem, fsR,
                            renderer.SolidBrush(theme.textSecondary));
            nameRight = fsR.left - 8.0f;
        }
        DrawTextClipped(ctx, textBodySemiboldLeft_.Get(), drv.DisplayName(),
                        D2D1::RectF(cardR.left + 36.0f, cardR.top + 10.0f, nameRight, cardR.top + 32.0f),
                        renderer.SolidBrush(theme.text));

        // Usage bar (blue <75%, amber 75%-90%, red >90%).
        const double ratio = drv.UsedRatio();
        const D2D1_RECT_F trackR = D2D1::RectF(cardR.left + 12.0f, cardR.top + 40.0f,
                                               cardR.right - 12.0f, cardR.top + 46.0f);
        UiFillRoundedRect(ctx, trackR,
                          renderer.SolidBrush(WithAlpha(theme.surfaceSubtle, darkTheme ? 0.90f : 1.0f)), 3.0f);
        if (drv.spaceKnown && ratio > 0.002) {
            const D2D1_COLOR_F barCol = (ratio > 0.90)
                                            ? theme.driveBarCritical
                                            : (ratio >= 0.75 ? theme.driveBarCaution : theme.driveBarNormal);
            const float fillW = (std::max)(4.0f, RectWidth(trackR) * static_cast<float>(ratio));
            UiFillRoundedRect(ctx, D2D1::RectF(trackR.left, trackR.top, trackR.left + fillW, trackR.bottom),
                              renderer.SolidBrush(barCol), 3.0f);
        }

        // Free / Total caption.
        std::wstring capText;
        if (drv.spaceKnown) {
            const int pctInt = static_cast<int>(std::lround(ratio * 100.0));
            capText = FormatSize(drv.freeBytes) + L" free of " + FormatSize(drv.totalBytes) +
                      L" (" + std::to_wstring(pctInt) + L"% used)";
        } else {
            capText = L"Space information unavailable";
        }
        DrawTextClipped(ctx, textCaptionLeft_.Get(), capText,
                        D2D1::RectF(cardR.left + 12.0f, cardR.top + 50.0f, cardR.right - 12.0f, cardR.top + 66.0f),
                        renderer.SolidBrush(theme.textSecondary));

        // Action micro-buttons: Analyze + Disk Map.
        const D2D1_RECT_F anR = ShiftY(card.analyzeRect, -scrollY);
        const bool anHov = (hovered_.kind == HitKind::DriveCardAnalyze && hovered_.index == static_cast<int>(i));
        UiFillRoundedRect(ctx, anR,
                          renderer.SolidBrush(anHov ? theme.controlHover : theme.controlFill), 4.0f);
        UiDrawRoundedRect(ctx, anR, renderer.SolidBrush(theme.controlStroke), 4.0f, 1.0f);
        DrawTextClipped(ctx, textCaptionCenter_.Get(), L"Analyze", anR, renderer.SolidBrush(theme.text));

        const D2D1_RECT_F dmR = ShiftY(card.diskMapRect, -scrollY);
        const bool dmHov = (hovered_.kind == HitKind::DriveCardDiskMap && hovered_.index == static_cast<int>(i));
        UiFillRoundedRect(ctx, dmR,
                          renderer.SolidBrush(dmHov ? WithAlpha(theme.accent, 0.24f) : WithAlpha(theme.accent, 0.14f)),
                          4.0f);
        UiDrawRoundedRect(ctx, dmR, renderer.SolidBrush(WithAlpha(theme.accent, 0.45f)), 4.0f, 1.0f);
        DrawTextClipped(ctx, textCaptionCenter_.Get(), L"Disk Map", dmR, renderer.SolidBrush(theme.accent));
    }
}

void StorageAnalysisView::RenderKpiStrip(ID2D1DeviceContext* ctx,
                                         Renderer& renderer,
                                         const UiTheme& theme,
                                         float scrollY) {
    const D2D1_RECT_F stripR = ShiftY(kpiStripRect_, -scrollY);
    if (stripR.bottom < bounds_.top || stripR.top > bounds_.bottom) {
        return;
    }

    UiFillRoundedRect(ctx, stripR, renderer.SolidBrush(theme.cardFill), 8.0f);
    UiDrawRoundedRect(ctx, stripR, renderer.SolidBrush(theme.cardStroke), 8.0f, 1.0f);

    uint64_t totalLogical = 0;
    uint64_t totalAlloc = 0;
    uint64_t totalFiles = 0;
    uint64_t totalFolders = 0;
    std::wstring largestName = L"—";
    std::wstring largestSub;

    if (tree_ && !tree_->Empty()) {
        const StorageNode& root = tree_->nodes[0];
        totalLogical = root.logicalBytes;
        totalAlloc = root.IsAllocatedKnown() ? root.allocatedBytes : root.logicalBytes;
        totalFiles = root.fileCount;
        totalFolders = root.folderCount;
        if (largestFolderNodeIdx_ < tree_->nodes.size()) {
            largestName = std::wstring(tree_->NameOf(largestFolderNodeIdx_));
            largestSub = FormatSize(tree_->MetricBytes(largestFolderNodeIdx_, useAllocated_));
        }
    } else if (scanning_) {
        totalLogical = scanBytes_;
        totalAlloc = scanBytes_;
        totalFiles = scanFiles_;
        totalFolders = scanFolders_;
    }

    std::wstring onDiskSub;
    if (totalLogical > 0 && totalAlloc + (1024ULL * 1024ULL) < totalLogical) {
        onDiskSub = FormatSize(totalLogical - totalAlloc) + L" saved (cloud/compressed)";
    }

    const float colW = RectWidth(stripR) / 5.0f;
    struct KpiItem {
        std::wstring label;
        std::wstring value;
        std::wstring sub;
        bool clickable;
    };
    const std::array<KpiItem, 5> items = {{
        {L"TOTAL SCANNED", FormatSize(totalLogical), L"", false},
        {L"ON DISK", FormatSize(totalAlloc), onDiskSub, false},
        {L"FILES", FormatCount(totalFiles), L"", false},
        {L"FOLDERS", FormatCount(totalFolders), L"", false},
        {L"LARGEST FOLDER", largestName, largestSub, largestFolderNodeIdx_ != UINT32_MAX},
    }};

    for (size_t i = 0; i < 5; ++i) {
        const float x0 = stripR.left + static_cast<float>(i) * colW;
        const float x1 = x0 + colW;
        if (i > 0) {
            ctx->DrawLine(D2D1::Point2F(x0, stripR.top + 14.0f),
                          D2D1::Point2F(x0, stripR.bottom - 14.0f),
                          renderer.SolidBrush(theme.dividerSubtle), 1.0f);
        }
        if (items[i].clickable && hovered_.kind == HitKind::KpiLargestFolder) {
            UiFillRoundedRect(ctx, ShiftY(kpiLargestFolderRect_, -scrollY),
                              renderer.SolidBrush(theme.hoverOverlay), 6.0f);
        }
        DrawTextClipped(ctx, textCaptionSemiboldLeft_.Get(), items[i].label,
                        D2D1::RectF(x0 + 14.0f, stripR.top + 8.0f, x1 - 10.0f, stripR.top + 22.0f),
                        renderer.SolidBrush(theme.textTertiary));
        DrawTextClipped(ctx, textKpiValueLeft_.Get(), items[i].value,
                        D2D1::RectF(x0 + 14.0f, stripR.top + 23.0f, x1 - 10.0f, stripR.top + 48.0f),
                        renderer.SolidBrush(items[i].clickable ? theme.accent : theme.text));
        if (!items[i].sub.empty()) {
            DrawTextClipped(ctx, textCaptionLeft_.Get(), items[i].sub,
                            D2D1::RectF(x0 + 14.0f, stripR.top + 47.0f, x1 - 10.0f, stripR.bottom - 4.0f),
                            renderer.SolidBrush(theme.textSecondary));
        }
    }
}

void StorageAnalysisView::RenderCategorySection(ID2D1DeviceContext* ctx,
                                                Renderer& renderer,
                                                const UiTheme& theme,
                                                float scrollY,
                                                bool darkTheme) {
    const float titleY = catTitleY_ - scrollY;
    if (titleY + 26.0f >= bounds_.top && titleY <= bounds_.bottom) {
        std::wstring title = L"Storage by Category";
        if (activeCategoryFilter_ >= 0) {
            title += L"  —  Filtered: ";
            title += StorageTree::CategoryLabel(static_cast<uint8_t>(activeCategoryFilter_));
        }
        DrawTextClipped(ctx, textSubtitleLeft_.Get(), title,
                        D2D1::RectF(contentLeft_, titleY, contentRight_ - 96.0f, titleY + 22.0f),
                        renderer.SolidBrush(theme.text));

        if (activeCategoryFilter_ >= 0 && RectWidth(clearFilterRect_) > 1.0f) {
            const D2D1_RECT_F clrR = ShiftY(clearFilterRect_, -scrollY);
            const bool hov = (hovered_.kind == HitKind::ClearCategoryFilter);
            UiFillRoundedRect(ctx, clrR,
                              renderer.SolidBrush(hov ? WithAlpha(theme.accent, 0.26f) : WithAlpha(theme.accent, 0.16f)),
                              4.0f);
            UiDrawRoundedRect(ctx, clrR, renderer.SolidBrush(WithAlpha(theme.accent, 0.50f)), 4.0f, 1.0f);
            DrawTextClipped(ctx, textCaptionCenter_.Get(), L"Clear filter", clrR,
                            renderer.SolidBrush(theme.accent));
        }
    }

    const D2D1_RECT_F barR = ShiftY(catBarRect_, -scrollY);
    if (barR.bottom >= bounds_.top && barR.top <= bounds_.bottom) {
        UiFillRoundedRect(ctx, barR, renderer.SolidBrush(theme.surfaceSubtle), 6.0f);
        if (!categoryLayouts_.empty()) {
            ctx->PushAxisAlignedClip(barR, D2D1_ANTIALIAS_MODE_ALIASED);
            for (size_t i = 0; i < categoryLayouts_.size(); ++i) {
                const CategorySegmentLayout& seg = categoryLayouts_[i];
                const D2D1_RECT_F segR = ShiftY(seg.barRect, -scrollY);
                if (RectWidth(segR) < 0.5f) continue;

                D2D1_COLOR_F col = CushionTreemap::CategoryColor(seg.categoryIndex, darkTheme, false);
                const bool isSelected = (activeCategoryFilter_ >= 0 &&
                                         static_cast<uint8_t>(activeCategoryFilter_) == seg.categoryIndex);
                const bool isHovered = (hovered_.kind == HitKind::CategoryBarSegment &&
                                        hovered_.index == static_cast<int>(i));
                if (activeCategoryFilter_ >= 0 && !isSelected) {
                    col.a = 0.25f;
                } else if (isHovered) {
                    col.r = (std::min)(1.0f, col.r * 1.12f);
                    col.g = (std::min)(1.0f, col.g * 1.12f);
                    col.b = (std::min)(1.0f, col.b * 1.12f);
                }

                const float insetRight = (i + 1 < categoryLayouts_.size() && RectWidth(segR) > 4.0f) ? 1.0f : 0.0f;
                ctx->FillRectangle(D2D1::RectF(segR.left, segR.top, segR.right - insetRight, segR.bottom),
                                   renderer.SolidBrush(col));
                if (isSelected) {
                    ctx->DrawRectangle(D2D1::RectF(segR.left + 1.0f, segR.top + 1.0f,
                                                   segR.right - insetRight - 1.0f, segR.bottom - 1.0f),
                                       renderer.SolidBrush(darkTheme ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.90f)
                                                                     : D2D1::ColorF(0.05f, 0.05f, 0.05f, 0.85f)),
                                       1.5f);
                }
            }
            ctx->PopAxisAlignedClip();
            UiDrawRoundedRect(ctx, barR, renderer.SolidBrush(theme.cardStroke), 6.0f, 1.0f);
        }
    }

    // Category legend chips.
    if (categoryLayouts_.empty()) {
        const float emptyY = catBarRect_.bottom + 12.0f - scrollY;
        if (emptyY + 24.0f >= bounds_.top && emptyY <= bounds_.bottom) {
            DrawTextClipped(ctx, textCaptionLeft_.Get(),
                            scanning_ ? L"Categorizing files as scan progresses…"
                                      : L"Run a scan to view interactive category breakdown.",
                            D2D1::RectF(contentLeft_, emptyY, contentRight_, emptyY + 24.0f),
                            renderer.SolidBrush(theme.textSecondary));
        }
        return;
    }

    for (size_t i = 0; i < categoryLayouts_.size(); ++i) {
        const CategorySegmentLayout& seg = categoryLayouts_[i];
        const D2D1_RECT_F chipR = ShiftY(seg.chipRect, -scrollY);
        if (chipR.bottom < bounds_.top || chipR.top > bounds_.bottom) {
            continue;
        }
        const bool isSelected = (activeCategoryFilter_ >= 0 &&
                                 static_cast<uint8_t>(activeCategoryFilter_) == seg.categoryIndex);
        const bool isHovered = (hovered_.kind == HitKind::CategoryChip &&
                                hovered_.index == static_cast<int>(i));

        const D2D1_COLOR_F catCol = CushionTreemap::CategoryColor(seg.categoryIndex, darkTheme, false);
        const D2D1_COLOR_F bg = isSelected
                                    ? WithAlpha(catCol, darkTheme ? 0.26f : 0.20f)
                                    : (isHovered ? theme.controlHover : theme.controlFill);
        const D2D1_COLOR_F border = isSelected ? catCol : theme.controlStroke;

        UiFillRoundedRect(ctx, chipR, renderer.SolidBrush(bg), 6.0f);
        UiDrawRoundedRect(ctx, chipR, renderer.SolidBrush(border), 6.0f, isSelected ? 1.5f : 1.0f);

        const float dotCy = (chipR.top + chipR.bottom) * 0.5f;
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(chipR.left + 12.0f, dotCy), 4.0f, 4.0f),
                         renderer.SolidBrush(catCol));

        const std::wstring text = std::wstring(StorageTree::CategoryLabel(seg.categoryIndex)) +
                                  L"  " + FormatSize(seg.bytes) + L" · " + FormatPercent(seg.percent);
        DrawTextClipped(ctx, isSelected ? textCaptionSemiboldLeft_.Get() : textCaptionLeft_.Get(),
                        text,
                        D2D1::RectF(chipR.left + 22.0f, chipR.top, chipR.right - 8.0f, chipR.bottom),
                        renderer.SolidBrush(isSelected ? theme.text : theme.textSecondary));
    }
}

void StorageAnalysisView::RenderLeaderboardSection(ID2D1DeviceContext* ctx,
                                                   Renderer& renderer,
                                                   const UiTheme& theme,
                                                   IconCache* iconCache,
                                                   float scrollY,
                                                   bool darkTheme) {
    // 1. Segmented Tabs.
    const std::array<std::wstring, 4> tabLabels = {
        L"Largest Files (" + FormatCount(tabCounts_[0]) + L")",
        L"Largest Folders (" + FormatCount(tabCounts_[1]) + L")",
        L"Recent Large >10 MB (" + FormatCount(tabCounts_[2]) + L")",
        L"File Extensions (" + FormatCount(tabCounts_[3]) + L")",
    };

    for (size_t i = 0; i < 4; ++i) {
        const D2D1_RECT_F tr = ShiftY(tabRects_[i], -scrollY);
        if (tr.bottom < bounds_.top || tr.top > bounds_.bottom) {
            continue;
        }
        const bool active = (static_cast<size_t>(activeTab_) == i);
        const bool hov = (hovered_.kind == HitKind::LeaderboardTabBtn && hovered_.index == static_cast<int>(i));

        const D2D1_COLOR_F bg = active
                                    ? WithAlpha(theme.accent, darkTheme ? 0.22f : 0.14f)
                                    : (hov ? theme.controlHover : theme.controlFill);
        const D2D1_COLOR_F br = active ? WithAlpha(theme.accent, 0.55f) : theme.controlStroke;
        UiFillRoundedRect(ctx, tr, renderer.SolidBrush(bg), 6.0f);
        UiDrawRoundedRect(ctx, tr, renderer.SolidBrush(br), 6.0f, 1.0f);
        DrawTextClipped(ctx, textCaptionCenter_.Get(), tabLabels[i], tr,
                        renderer.SolidBrush(active ? theme.accent : theme.textSecondary));
    }

    // 2. Column Header Row.
    const D2D1_RECT_F hdrR = ShiftY(leaderboardHeaderRect_, -scrollY);
    const LeaderboardCols cols = ComputeLeaderboardCols(hdrR.left, hdrR.right, hdrR.top, hdrR.bottom);
    const bool isExtTab = (activeTab_ == LeaderboardTab::FileExtensions);

    if (hdrR.bottom >= bounds_.top && hdrR.top <= bounds_.bottom) {
        UiFillRoundedRect(ctx, hdrR, renderer.SolidBrush(theme.surfaceSubtle), 6.0f);
        DrawTextClipped(ctx, textCaptionSemiboldLeft_.Get(), isExtTab ? L"Extension" : L"Name",
                        D2D1::RectF(cols.name.left + 12.0f, hdrR.top, cols.name.right - 8.0f, hdrR.bottom),
                        renderer.SolidBrush(theme.textSecondary));
        DrawTextClipped(ctx, textCaptionRight_.Get(), L"Size",
                        D2D1::RectF(cols.size.left + 6.0f, hdrR.top, cols.size.right - 10.0f, hdrR.bottom),
                        renderer.SolidBrush(theme.textSecondary));
        DrawTextClipped(ctx, textCaptionRight_.Get(), L"On Disk",
                        D2D1::RectF(cols.onDisk.left + 6.0f, hdrR.top, cols.onDisk.right - 10.0f, hdrR.bottom),
                        renderer.SolidBrush(theme.textSecondary));
        if (cols.showLocation) {
            DrawTextClipped(ctx, textCaptionSemiboldLeft_.Get(), isExtTab ? L"Category" : L"Location",
                            D2D1::RectF(cols.location.left + 10.0f, hdrR.top, cols.location.right - 8.0f, hdrR.bottom),
                            renderer.SolidBrush(theme.textSecondary));
        }
        if (cols.showModified) {
            DrawTextClipped(ctx, textCaptionRight_.Get(), isExtTab ? L"Files" : L"Modified",
                            D2D1::RectF(cols.modified.left + 6.0f, hdrR.top, cols.modified.right - 12.0f, hdrR.bottom),
                            renderer.SolidBrush(theme.textSecondary));
        }
    }

    // 3. Empty state or Virtualized Rows.
    if (leaderboardRows_.empty()) {
        const float emptyY = leaderboardRowsTopY_ - scrollY;
        if (emptyY + 60.0f >= bounds_.top && emptyY <= bounds_.bottom) {
            const std::wstring msg = (!tree_ || tree_->Empty())
                                         ? (scanning_ ? L"Scanning drive… top items will appear shortly."
                                                      : L"Select a drive above and click Scan to analyze storage.")
                                         : L"No items match the current filter.";
            DrawTextClipped(ctx, textBodyCenter_.Get(), msg,
                            D2D1::RectF(contentLeft_, emptyY + 12.0f, contentRight_, emptyY + 52.0f),
                            renderer.SolidBrush(theme.textSecondary));
        }
        return;
    }

    const float rowsBaseScreenY = leaderboardRowsTopY_ - scrollY;
    const int firstIdx = (std::max)(
        0, static_cast<int>(std::floor((bounds_.top - rowsBaseScreenY) / kLeaderboardRowHeight)));
    const int lastIdx = (std::min)(
        static_cast<int>(leaderboardRows_.size()),
        static_cast<int>(std::ceil((bounds_.bottom - rowsBaseScreenY) / kLeaderboardRowHeight)) + 1);

    for (int i = firstIdx; i < lastIdx; ++i) {
        const LeaderboardRow& row = leaderboardRows_[static_cast<size_t>(i)];
        const float y = rowsBaseScreenY + static_cast<float>(i) * kLeaderboardRowHeight;
        const D2D1_RECT_F rowR = D2D1::RectF(contentLeft_, y + 1.0f, contentRight_, y + kLeaderboardRowHeight - 1.0f);

        const bool isSel = (i == selectedRow_);
        const bool isHov = (hovered_.kind == HitKind::LeaderboardRow && hovered_.index == i);
        if (isSel) {
            UiFillRoundedRect(ctx, rowR, renderer.SolidBrush(theme.selectionFill), 5.0f);
            UiDrawRoundedRect(ctx, rowR, renderer.SolidBrush(theme.selectionStroke), 5.0f, 1.0f);
        } else if (isHov) {
            UiFillRoundedRect(ctx, rowR, renderer.SolidBrush(theme.hoverOverlay), 5.0f);
        } else if ((i & 1) == 1) {
            UiFillRoundedRect(ctx, rowR, renderer.SolidBrush(WithAlpha(theme.surfaceSubtle, 0.30f)), 4.0f);
        }

        const D2D1_COLOR_F accentCol = row.isDir
                                           ? theme.accent
                                           : CushionTreemap::CategoryColor(row.categoryIndex, darkTheme, false);

        // Icon or swatch.
        float nameX = cols.name.left + 10.0f;
        if (isExtTab) {
            const D2D1_RECT_F swR = D2D1::RectF(nameX, y + 11.0f, nameX + 12.0f, y + 23.0f);
            UiFillRoundedRect(ctx, swR, renderer.SolidBrush(accentCol), 3.0f);
            nameX += 20.0f;
        } else {
            const float iconSz = 16.0f;
            const float iconY = y + (kLeaderboardRowHeight - iconSz) * 0.5f;
            const D2D1_RECT_F iconR = D2D1::RectF(nameX, iconY, nameX + iconSz, iconY + iconSz);
            bool drewIcon = false;
            if (iconCache && tree_) {
                const std::wstring key = row.isDir
                                             ? std::wstring(FolderKey())
                                             : IconKeyForExtension(std::wstring(tree_->ExtensionOf(row.extId)));
                ComPtr<ID2D1Bitmap1> bmp;
                if (iconCache->Get(ctx, key, &bmp) && bmp) {
                    ctx->DrawBitmap(bmp.Get(), iconR, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
                    drewIcon = true;
                } else {
                    iconCache->Prefetch(key);
                }
            }
            if (!drewIcon) {
                DrawTextClipped(ctx, renderer.GetTextFormat(TextStyle::Icon14),
                                row.isDir ? kGlyphFolder : kGlyphFile,
                                D2D1::RectF(nameX, y, nameX + iconSz, y + kLeaderboardRowHeight),
                                renderer.SolidBrush(row.isDir ? theme.folderGlyph : accentCol));
            }
            nameX += iconSz + 8.0f;
        }

        // Optional Cloud-only / Compressed badge inside Name column.
        float nameRight = cols.name.right - 8.0f;
        if (!isExtTab && row.isCloudPlaceholder && nameRight - nameX > 110.0f) {
            const D2D1_RECT_F badgeR = D2D1::RectF(nameRight - 66.0f, y + 8.0f, nameRight, y + kLeaderboardRowHeight - 8.0f);
            UiFillRoundedRect(ctx, badgeR, renderer.SolidBrush(WithAlpha(theme.info, 0.16f)), 4.0f);
            DrawTextClipped(ctx, textCaptionCenter_.Get(), L"Cloud-only", badgeR, renderer.SolidBrush(theme.info));
            nameRight -= 72.0f;
        } else if (!isExtTab && !row.isDir && row.isSparseOrCompressed &&
                   row.allocatedKnown && row.allocatedBytes < row.logicalBytes && nameRight - nameX > 120.0f) {
            const D2D1_RECT_F badgeR = D2D1::RectF(nameRight - 72.0f, y + 8.0f, nameRight, y + kLeaderboardRowHeight - 8.0f);
            UiFillRoundedRect(ctx, badgeR, renderer.SolidBrush(WithAlpha(theme.success, 0.16f)), 4.0f);
            DrawTextClipped(ctx, textCaptionCenter_.Get(), L"Compressed", badgeR, renderer.SolidBrush(theme.success));
            nameRight -= 78.0f;
        }

        DrawTextClipped(ctx, row.isDir || isExtTab ? textBodySemiboldLeft_.Get() : textBodyLeft_.Get(),
                        row.name,
                        D2D1::RectF(nameX, y, nameRight, y + kLeaderboardRowHeight),
                        renderer.SolidBrush(theme.text));

        // Size column with inline proportional bar behind right-aligned size text.
        const D2D1_RECT_F barBg = D2D1::RectF(cols.size.left + 8.0f, y + 6.0f,
                                              cols.size.right - 8.0f, y + kLeaderboardRowHeight - 6.0f);
        UiFillRoundedRect(ctx, barBg, renderer.SolidBrush(WithAlpha(theme.surfaceSubtle, darkTheme ? 0.65f : 0.85f)), 4.0f);
        const float fillW = RectWidth(barBg) * std::clamp(row.barRatio, 0.0f, 1.0f);
        if (fillW >= 2.0f) {
            UiFillRoundedRect(ctx, D2D1::RectF(barBg.left, barBg.top, barBg.left + fillW, barBg.bottom),
                              renderer.SolidBrush(WithAlpha(accentCol, darkTheme ? 0.34f : 0.26f)), 4.0f);
        }
        DrawTextClipped(ctx, textCaptionRight_.Get(), FormatSize(row.logicalBytes),
                        D2D1::RectF(barBg.left + 4.0f, y, barBg.right - 6.0f, y + kLeaderboardRowHeight),
                        renderer.SolidBrush(theme.text));

        // On Disk column.
        const uint64_t alloc = row.allocatedKnown ? row.allocatedBytes : row.logicalBytes;
        const std::wstring onDiskTxt = row.isCloudPlaceholder ? (FormatSize(alloc) + L" · Cloud") : FormatSize(alloc);
        const D2D1_COLOR_F onDiskCol = row.isCloudPlaceholder
                                           ? theme.info
                                           : (useAllocated_ ? theme.text : theme.textSecondary);
        DrawTextClipped(ctx, textCaptionRight_.Get(), onDiskTxt,
                        D2D1::RectF(cols.onDisk.left + 6.0f, y, cols.onDisk.right - 10.0f, y + kLeaderboardRowHeight),
                        renderer.SolidBrush(onDiskCol));

        // Location / Category column.
        if (cols.showLocation) {
            DrawTextClipped(ctx, textCaptionLeft_.Get(), row.secondaryText,
                            D2D1::RectF(cols.location.left + 10.0f, y, cols.location.right - 8.0f, y + kLeaderboardRowHeight),
                            renderer.SolidBrush(theme.textSecondary));
        }

        // Modified / File count column.
        if (cols.showModified) {
            const std::wstring rightVal = isExtTab ? FormatCount(row.fileCount)
                                                   : FormatFileTimeShort(row.modifiedTime);
            DrawTextClipped(ctx, textCaptionRight_.Get(), rightVal,
                            D2D1::RectF(cols.modified.left + 6.0f, y, cols.modified.right - 12.0f, y + kLeaderboardRowHeight),
                            renderer.SolidBrush(theme.textSecondary));
        }
    }
}

// ===========================================================================
// Hit Testing & Input Handling
// ===========================================================================

StorageAnalysisView::HitTarget StorageAnalysisView::HitTest(float xDip, float yDip) const noexcept {
    if (!RectContainsPoint(bounds_, xDip, yDip) || scrollbar_.HitTestTrack(xDip, yDip)) {
        return {};
    }

    const float cy = yDip + scrollbar_.scrollY;

    // Header buttons.
    if (RectContainsPoint(scopePickerRect_, xDip, cy)) return {HitKind::ScopePicker, 0};
    if (RectWidth(metricLogicalRect_) > 1.0f && RectContainsPoint(metricLogicalRect_, xDip, cy)) {
        return {HitKind::MetricLogical, 0};
    }
    if (RectWidth(metricAllocatedRect_) > 1.0f && RectContainsPoint(metricAllocatedRect_, xDip, cy)) {
        return {HitKind::MetricAllocated, 0};
    }
    if (RectContainsPoint(scanButtonRect_, xDip, cy)) return {HitKind::ScanOrCancel, 0};
    if (RectContainsPoint(openDiskMapRect_, xDip, cy)) return {HitKind::OpenDiskMap, 0};

    // Drive cards.
    for (size_t i = 0; i < driveCards_.size(); ++i) {
        const DriveCardLayout& card = driveCards_[i];
        if (!RectContainsPoint(card.cardRect, xDip, cy)) continue;
        if (RectContainsPoint(card.analyzeRect, xDip, cy)) return {HitKind::DriveCardAnalyze, static_cast<int>(i)};
        if (RectContainsPoint(card.diskMapRect, xDip, cy)) return {HitKind::DriveCardDiskMap, static_cast<int>(i)};
        return {};
    }

    // KPI largest folder link.
    if (largestFolderNodeIdx_ != UINT32_MAX && RectContainsPoint(kpiLargestFolderRect_, xDip, cy)) {
        return {HitKind::KpiLargestFolder, 0};
    }

    // Category clear filter, bar segments, chips.
    if (activeCategoryFilter_ >= 0 && RectWidth(clearFilterRect_) > 1.0f &&
        RectContainsPoint(clearFilterRect_, xDip, cy)) {
        return {HitKind::ClearCategoryFilter, 0};
    }
    for (size_t i = 0; i < categoryLayouts_.size(); ++i) {
        if (RectContainsPoint(categoryLayouts_[i].barRect, xDip, cy)) {
            return {HitKind::CategoryBarSegment, static_cast<int>(i)};
        }
        if (RectContainsPoint(categoryLayouts_[i].chipRect, xDip, cy)) {
            return {HitKind::CategoryChip, static_cast<int>(i)};
        }
    }

    // Leaderboard tabs.
    for (size_t i = 0; i < 4; ++i) {
        if (RectContainsPoint(tabRects_[i], xDip, cy)) {
            return {HitKind::LeaderboardTabBtn, static_cast<int>(i)};
        }
    }

    // Virtualized leaderboard rows.
    if (!leaderboardRows_.empty() && xDip >= contentLeft_ && xDip < contentRight_ && cy >= leaderboardRowsTopY_) {
        const int rowIdx = static_cast<int>(std::floor((cy - leaderboardRowsTopY_) / kLeaderboardRowHeight));
        if (rowIdx >= 0 && rowIdx < static_cast<int>(leaderboardRows_.size())) {
            return {HitKind::LeaderboardRow, rowIdx};
        }
    }

    return {};
}

bool StorageAnalysisView::OnMouseMove(float xDip, float yDip) {
    if (scrollbar_.dragging) {
        return scrollbar_.OnMouseMove(xDip, yDip);
    }
    bool dirty = scrollbar_.OnMouseMove(xDip, yDip);
    const HitTarget next = HitTest(xDip, yDip);
    if (!(next == hovered_)) {
        hovered_ = next;
        dirty = true;
    }
    return dirty;
}

bool StorageAnalysisView::OnMouseLeave() {
    bool dirty = scrollbar_.OnMouseLeave();
    if (hovered_.kind != HitKind::None) {
        hovered_ = {};
        dirty = true;
    }
    return dirty;
}

bool StorageAnalysisView::OnLButtonDown(float xDip, float yDip) {
    if (!RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }
    if (scrollbar_.OnLButtonDown(xDip, yDip)) {
        return true;
    }
    const HitTarget hit = HitTest(xDip, yDip);
    pressed_ = hit;
    if (hit.kind == HitKind::LeaderboardRow) {
        SelectLeaderboardRow(hit.index, false);
    }
    return true;
}

bool StorageAnalysisView::OnLButtonUp(float xDip, float yDip) {
    bool handled = scrollbar_.OnLButtonUp();
    if (pressed_.kind != HitKind::None) {
        const HitTarget wasPressed = pressed_;
        pressed_ = {};
        const HitTarget hit = HitTest(xDip, yDip);
        if (hit == wasPressed && hit.kind != HitKind::LeaderboardRow) {
            ActivateHit(hit);
        }
        handled = true;
    }
    return handled;
}

bool StorageAnalysisView::OnLButtonDblClk(float xDip, float yDip) {
    if (!RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }
    const HitTarget hit = HitTest(xDip, yDip);
    if (hit.kind == HitKind::LeaderboardRow) {
        SelectLeaderboardRow(hit.index, false);
        ActivateLeaderboardRow(hit.index);
        return true;
    }
    return false;
}

bool StorageAnalysisView::OnRButtonDown(float xDip, float yDip) {
    if (!RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }
    const HitTarget hit = HitTest(xDip, yDip);
    if (hit.kind == HitKind::LeaderboardRow) {
        SelectLeaderboardRow(hit.index, false);
        return true;
    }
    return false;
}

bool StorageAnalysisView::OnRButtonUp(float xDip, float yDip, POINT screenPt) {
    if (!tree_ || !callbacks_.onContextMenu || !RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }
    const HitTarget hit = HitTest(xDip, yDip);
    if (hit.kind == HitKind::LeaderboardRow &&
        hit.index >= 0 && static_cast<size_t>(hit.index) < leaderboardRows_.size()) {
        SelectLeaderboardRow(hit.index, false);
        const LeaderboardRow& row = leaderboardRows_[static_cast<size_t>(hit.index)];
        if (row.nodeIdx < tree_->nodes.size()) {
            callbacks_.onContextMenu(tree_->FullPathOf(row.nodeIdx), row.isDir, screenPt);
            return true;
        }
    }
    return false;
}

bool StorageAnalysisView::OnMouseWheel(float xDip, float yDip, int wheelDelta) {
    if (!RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }
    if (scrollbar_.ScrollByWheel(wheelDelta, kLeaderboardRowHeight * 2.5f)) {
        NotifyRepaint();
    }
    return true;
}

bool StorageAnalysisView::OnKeyDown(WPARAM vk, bool /*ctrl*/, bool /*shift*/) {
    switch (vk) {
        case VK_F5:
            if (!scanning_ && callbacks_.onRequestScan) {
                callbacks_.onRequestScan(scopePath_);
            }
            return true;
        case VK_ESCAPE:
            if (activeCategoryFilter_ >= 0) {
                SetActiveCategoryFilter(-1);
                return true;
            }
            if (scanning_ && callbacks_.onCancelScan) {
                callbacks_.onCancelScan();
                return true;
            }
            return false;
        case VK_UP:
        case VK_DOWN:
        case VK_PRIOR:
        case VK_NEXT:
        case VK_HOME:
        case VK_END: {
            if (leaderboardRows_.empty()) {
                return false;
            }
            const int maxIdx = static_cast<int>(leaderboardRows_.size()) - 1;
            const int page = (std::max)(1, static_cast<int>(RectHeight(bounds_) / kLeaderboardRowHeight) - 2);
            int next = selectedRow_;
            if (vk == VK_UP) next = (selectedRow_ <= 0) ? 0 : selectedRow_ - 1;
            else if (vk == VK_DOWN) next = (selectedRow_ < 0) ? 0 : (std::min)(maxIdx, selectedRow_ + 1);
            else if (vk == VK_PRIOR) next = (std::max)(0, (selectedRow_ < 0 ? 0 : selectedRow_) - page);
            else if (vk == VK_NEXT) next = (std::min)(maxIdx, (selectedRow_ < 0 ? 0 : selectedRow_) + page);
            else if (vk == VK_HOME) next = 0;
            else if (vk == VK_END) next = maxIdx;
            SelectLeaderboardRow(next, true);
            return true;
        }
        case VK_RETURN:
            if (selectedRow_ >= 0 && static_cast<size_t>(selectedRow_) < leaderboardRows_.size()) {
                ActivateLeaderboardRow(selectedRow_);
                return true;
            }
            return false;
        default:
            return false;
    }
}

HCURSOR StorageAnalysisView::GetCursorForPoint(float /*xDip*/, float /*yDip*/) const noexcept {
    if (hovered_.kind != HitKind::None && hovered_.kind != HitKind::LeaderboardRow) {
        return LoadCursorW(nullptr, IDC_HAND);
    }
    return LoadCursorW(nullptr, IDC_ARROW);
}

bool StorageAnalysisView::IsCapturingPointer() const noexcept {
    return scrollbar_.dragging || pressed_.kind != HitKind::None;
}

// ===========================================================================
// Actions & Helpers
// ===========================================================================

void StorageAnalysisView::ActivateHit(const HitTarget& hit) {
    switch (hit.kind) {
        case HitKind::ScopePicker:
            if (callbacks_.onPickScope) {
                callbacks_.onPickScope(DipPointToScreen(
                    scopePickerRect_.left, scopePickerRect_.bottom - scrollbar_.scrollY + 2.0f));
            }
            break;
        case HitKind::MetricLogical:
            SetUseAllocated(false);
            break;
        case HitKind::MetricAllocated:
            SetUseAllocated(true);
            break;
        case HitKind::ScanOrCancel:
            if (scanning_) {
                if (callbacks_.onCancelScan) callbacks_.onCancelScan();
            } else if (callbacks_.onRequestScan) {
                callbacks_.onRequestScan(scopePath_);
            }
            break;
        case HitKind::OpenDiskMap:
            if (callbacks_.onOpenDiskMap) {
                callbacks_.onOpenDiskMap(scopePath_);
            }
            break;
        case HitKind::DriveCardAnalyze:
            if (hit.index >= 0 && static_cast<size_t>(hit.index) < driveCards_.size()) {
                const std::wstring& root = drives_[driveCards_[static_cast<size_t>(hit.index)].driveIndex].rootPath;
                SetScopePath(root);
                if (callbacks_.onRequestScan) {
                    callbacks_.onRequestScan(root);
                }
            }
            break;
        case HitKind::DriveCardDiskMap:
            if (hit.index >= 0 && static_cast<size_t>(hit.index) < driveCards_.size()) {
                const std::wstring& root = drives_[driveCards_[static_cast<size_t>(hit.index)].driveIndex].rootPath;
                SetScopePath(root);
                if (callbacks_.onOpenDiskMap) {
                    callbacks_.onOpenDiskMap(root);
                }
            }
            break;
        case HitKind::KpiLargestFolder:
            if (tree_ && largestFolderNodeIdx_ < tree_->nodes.size() && callbacks_.onOpenDiskMap) {
                callbacks_.onOpenDiskMap(tree_->FullPathOf(largestFolderNodeIdx_));
            }
            break;
        case HitKind::CategoryBarSegment:
        case HitKind::CategoryChip:
            if (hit.index >= 0 && static_cast<size_t>(hit.index) < categoryLayouts_.size()) {
                const int8_t clickedCat = static_cast<int8_t>(categoryLayouts_[static_cast<size_t>(hit.index)].categoryIndex);
                SetActiveCategoryFilter(activeCategoryFilter_ == clickedCat ? -1 : clickedCat);
            }
            break;
        case HitKind::ClearCategoryFilter:
            SetActiveCategoryFilter(-1);
            break;
        case HitKind::LeaderboardTabBtn:
            if (hit.index >= 0 && hit.index < 4) {
                SetActiveTab(static_cast<LeaderboardTab>(hit.index));
            }
            break;
        default:
            break;
    }
}

void StorageAnalysisView::SelectLeaderboardRow(int rowIndex, bool ensureVisible) {
    if (rowIndex < 0 || static_cast<size_t>(rowIndex) >= leaderboardRows_.size()) {
        return;
    }
    selectedRow_ = rowIndex;
    if (ensureVisible) {
        const float top = leaderboardRowsTopY_ + static_cast<float>(rowIndex) * kLeaderboardRowHeight;
        scrollbar_.EnsureVisible(top, top + kLeaderboardRowHeight, 16.0f);
    }
    if (callbacks_.onSelectionChanged) {
        callbacks_.onSelectionChanged(BuildFileItemForRow(rowIndex));
    }
    NotifyRepaint();
}

void StorageAnalysisView::ActivateLeaderboardRow(int rowIndex) {
    if (!tree_ || rowIndex < 0 || static_cast<size_t>(rowIndex) >= leaderboardRows_.size()) {
        return;
    }
    const LeaderboardRow& row = leaderboardRows_[static_cast<size_t>(rowIndex)];

    if (activeTab_ == LeaderboardTab::FileExtensions) {
        if (callbacks_.onOpenDiskMapExtension) {
            callbacks_.onOpenDiskMapExtension(scopePath_, row.extId);
        } else if (callbacks_.onOpenDiskMap) {
            callbacks_.onOpenDiskMap(scopePath_);
        }
        return;
    }

    if (row.nodeIdx >= tree_->nodes.size()) {
        return;
    }
    const std::wstring fullPath = tree_->FullPathOf(row.nodeIdx);
    if (row.isDir) {
        if (callbacks_.onOpenDiskMap) {
            callbacks_.onOpenDiskMap(fullPath);
        } else if (callbacks_.onOpenPath) {
            callbacks_.onOpenPath(fullPath, true);
        } else if (callbacks_.onRevealPath) {
            callbacks_.onRevealPath(fullPath, true);
        }
    } else {
        if (callbacks_.onOpenPath) {
            callbacks_.onOpenPath(fullPath, false);
        } else if (callbacks_.onRevealPath) {
            callbacks_.onRevealPath(fullPath, false);
        }
    }
}

std::wstring StorageAnalysisView::DisplayScopeLabel() const {
    const std::wstring& path = !scopePath_.empty()
                                   ? scopePath_
                                   : (tree_ ? tree_->rootPath : std::wstring());
    if (path.empty()) {
        return L"Select Scope…";
    }
    if (path.size() <= 3 && path.size() >= 2 && path[1] == L':') {
        if (const DriveMetadata* drv = FindDriveMetadataForPath(drives_, path)) {
            return drv->DisplayName();
        }
    }
    std::wstring trimmed = path;
    while (trimmed.size() > 3 && trimmed.back() == L'\\') {
        trimmed.pop_back();
    }
    const size_t slash = trimmed.find_last_of(L'\\');
    if (slash != std::wstring::npos && slash + 1 < trimmed.size()) {
        return trimmed.substr(slash + 1);
    }
    return trimmed;
}

POINT StorageAnalysisView::DipPointToScreen(float xDip, float yDip) const noexcept {
    POINT pt{};
    if (ownerHwnd_ && IsWindow(ownerHwnd_)) {
        pt.x = static_cast<LONG>(std::lround(xDip * lastDpiScale_));
        pt.y = static_cast<LONG>(std::lround(yDip * lastDpiScale_));
        ClientToScreen(ownerHwnd_, &pt);
        return pt;
    }
    GetCursorPos(&pt);
    return pt;
}

std::optional<ExplorerFileItem> StorageAnalysisView::BuildFileItemForRow(int rowIndex) const {
    if (!tree_ || rowIndex < 0 || static_cast<size_t>(rowIndex) >= leaderboardRows_.size()) {
        return std::nullopt;
    }
    const LeaderboardRow& row = leaderboardRows_[static_cast<size_t>(rowIndex)];
    if (row.nodeIdx >= tree_->nodes.size()) {
        return std::nullopt;
    }
    const StorageNode& n = tree_->nodes[row.nodeIdx];
    ExplorerFileItem item{};
    item.name = row.name;
    item.fullPath = tree_->FullPathOf(row.nodeIdx);
    item.parentPath = row.secondaryText;
    item.isDirectory = n.IsDir();
    item.isCloudPlaceholder = n.IsCloudPlaceholder();
    item.sizeBytes = n.logicalBytes;
    item.allocatedSizeBytes = n.allocatedBytes;
    item.allocatedSizeKnown = n.IsAllocatedKnown();
    item.modifiedTime = n.modifiedTime;
    if (n.IsDir()) {
        item.typeLabel = L"File folder";
        item.folderSizeKnown = true;
        item.folderSizeBytes = n.logicalBytes;
        item.folderItemCount = static_cast<uint64_t>(n.fileCount) + static_cast<uint64_t>(n.folderCount);
    } else {
        item.extension = std::wstring(tree_->ExtensionOf(n.extId));
        item.typeLabel = StorageTree::CategoryLabel(n.categoryIndex);
    }
    return item;
}

void StorageAnalysisView::NotifyRepaint() {
    if (callbacks_.onRequestRepaint) {
        callbacks_.onRequestRepaint();
    }
}

} // namespace ffui
