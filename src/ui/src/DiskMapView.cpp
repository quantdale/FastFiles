#include "DiskMapView.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <limits>
#include <sstream>

#include "UiStyle.h"
#include "Util.h"

using Microsoft::WRL::ComPtr;

namespace ffui {
namespace {

constexpr float kHeaderHeight = 44.0f;
constexpr float kBreadcrumbHeight = 28.0f;
constexpr float kSplitterHeight = 6.0f;
constexpr float kTreeHeaderHeight = 30.0f;
constexpr float kTreeRowHeight = 28.0f;
constexpr float kLegendWidth = 240.0f;
constexpr float kLegendRowHeight = 30.0f;
constexpr uint64_t kResizeDebounceMs = 100ULL;

// Segoe Fluent Icons / Segoe MDL2 Assets glyphs.
constexpr const wchar_t* kGlyphDrive       = L"\xEDA2";
constexpr const wchar_t* kGlyphChevronDown = L"\xE70D";
constexpr const wchar_t* kGlyphChevronRight= L"\xE76C";
constexpr const wchar_t* kGlyphRefresh     = L"\xE72C";
constexpr const wchar_t* kGlyphCancel      = L"\xE711";
constexpr const wchar_t* kGlyphZoomIn      = L"\xE8A3";
constexpr const wchar_t* kGlyphZoomOut     = L"\xE71F";
constexpr const wchar_t* kGlyphFolder      = L"\xE8B7";
constexpr const wchar_t* kGlyphFile        = L"\xE8A5";
constexpr const wchar_t* kGlyphList        = L"\xE8FD";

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

std::wstring NormalizeComparePath(std::wstring_view path) {
    std::wstring out(path);
    while (out.size() > 3 && (out.back() == L'\\' || out.back() == L'/')) {
        out.pop_back();
    }
    for (wchar_t& ch : out) {
        if (ch == L'/') ch = L'\\';
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return out;
}

bool PathsEqualInsensitive(std::wstring_view a, std::wstring_view b) {
    return NormalizeComparePath(a) == NormalizeComparePath(b);
}

bool EqualsInsensitive(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) {
            return false;
        }
    }
    return true;
}

int CompareInsensitive(std::wstring_view a, std::wstring_view b) noexcept {
    const size_t minLen = (std::min)(a.size(), b.size());
    for (size_t i = 0; i < minLen; ++i) {
        const wchar_t ca = static_cast<wchar_t>(std::towlower(a[i]));
        const wchar_t cb = static_cast<wchar_t>(std::towlower(b[i]));
        if (ca < cb) return -1;
        if (ca > cb) return 1;
    }
    if (a.size() < b.size()) return -1;
    if (a.size() > b.size()) return 1;
    return 0;
}

uint32_t ResolveNodeByPath(const StorageTree& tree, const std::wstring& targetPath) {
    if (tree.Empty() || targetPath.empty()) {
        return UINT32_MAX;
    }
    const std::wstring rootNorm = NormalizeComparePath(tree.rootPath);
    const std::wstring targetNorm = NormalizeComparePath(targetPath);
    if (targetNorm == rootNorm) {
        return 0;
    }
    if (targetNorm.size() <= rootNorm.size() || targetNorm.compare(0, rootNorm.size(), rootNorm) != 0) {
        return UINT32_MAX;
    }
    size_t pos = rootNorm.size();
    while (pos < targetNorm.size() && targetNorm[pos] == L'\\') {
        ++pos;
    }

    uint32_t cur = 0;
    const size_t nodeCount = tree.nodes.size();
    while (pos < targetNorm.size()) {
        size_t nextSlash = targetNorm.find(L'\\', pos);
        if (nextSlash == std::wstring::npos) {
            nextSlash = targetNorm.size();
        }
        const std::wstring_view seg(targetNorm.data() + pos, nextSlash - pos);
        const StorageNode& dir = tree.nodes[cur];
        if (!dir.IsDir() || dir.childCount == 0 || dir.firstChildIdx >= nodeCount) {
            return UINT32_MAX;
        }
        const uint32_t end = (std::min)(static_cast<uint32_t>(nodeCount), dir.firstChildIdx + dir.childCount);
        uint32_t found = UINT32_MAX;
        for (uint32_t c = dir.firstChildIdx; c < end; ++c) {
            if (EqualsInsensitive(tree.NameOf(c), seg)) {
                found = c;
                break;
            }
        }
        if (found == UINT32_MAX) {
            return UINT32_MAX;
        }
        cur = found;
        pos = nextSlash;
        while (pos < targetNorm.size() && targetNorm[pos] == L'\\') {
            ++pos;
        }
    }
    return cur;
}

std::wstring BuildRelativePath(const StorageTree& tree, uint32_t zoomRootIdx, uint32_t nodeIdx) {
    if (tree.Empty() || nodeIdx >= tree.nodes.size()) {
        return {};
    }
    const std::vector<uint32_t> chain = tree.AncestorChain(nodeIdx);
    size_t startIdx = 0;
    for (size_t i = 0; i < chain.size(); ++i) {
        if (chain[i] == zoomRootIdx) {
            startIdx = i + 1;
            break;
        }
    }
    if (startIdx >= chain.size()) {
        return tree.FullPathOf(nodeIdx);
    }
    std::wstring rel;
    for (size_t i = startIdx; i < chain.size(); ++i) {
        if (!rel.empty()) {
            rel.push_back(L'\\');
        }
        const std::wstring_view name = tree.NameOf(chain[i]);
        rel.append(name.data(), name.size());
    }
    return rel;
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

float EstimateTextWidth(std::wstring_view text, float fontSizeDip, bool semibold = false) noexcept {
    const float charWidth = fontSizeDip * (semibold ? 0.56f : 0.52f);
    return static_cast<float>(text.size()) * charWidth;
}

} // namespace

// ===========================================================================
// ScrollbarState
// ===========================================================================

void DiskMapView::ScrollbarState::SetMetrics(const D2D1_RECT_F& vp, float totalHeight) noexcept {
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

void DiskMapView::ScrollbarState::SetOffset(float y) noexcept {
    scrollY = std::clamp(y, 0.0f, maxScrollY);
}

bool DiskMapView::ScrollbarState::ScrollBy(float delta) noexcept {
    const float next = std::clamp(scrollY + delta, 0.0f, maxScrollY);
    if (std::fabs(next - scrollY) < 0.1f) {
        return false;
    }
    scrollY = next;
    return true;
}

bool DiskMapView::ScrollbarState::ScrollByWheel(int wheelDelta, float stepDip) noexcept {
    if (maxScrollY <= 0.5f || wheelDelta == 0) {
        return false;
    }
    const float ticks = static_cast<float>(wheelDelta) / static_cast<float>(WHEEL_DELTA);
    return ScrollBy(-ticks * stepDip);
}

bool DiskMapView::ScrollbarState::EnsureVisible(float topDip, float bottomDip, float padDip) noexcept {
    const float vpH = RectHeight(viewport);
    if (vpH <= 1.0f) {
        return false;
    }
    float target = scrollY;
    if (topDip - padDip < scrollY) {
        target = topDip - padDip;
    } else if (bottomDip + padDip > scrollY + vpH) {
        target = bottomDip + padDip - vpH;
    }
    target = std::clamp(target, 0.0f, maxScrollY);
    if (std::fabs(target - scrollY) < 0.1f) {
        return false;
    }
    scrollY = target;
    return true;
}

D2D1_RECT_F DiskMapView::ScrollbarState::TrackRect() const noexcept {
    return D2D1::RectF(
        (std::max)(viewport.left, viewport.right - kTrackHitWidth),
        viewport.top + 2.0f,
        viewport.right - 1.0f,
        (std::max)(viewport.top + 2.0f, viewport.bottom - 2.0f));
}

D2D1_RECT_F DiskMapView::ScrollbarState::ThumbRect() const noexcept {
    const D2D1_RECT_F track = TrackRect();
    const float trackH = RectHeight(track);
    const float vpH = RectHeight(viewport);
    if (!Visible() || trackH <= 4.0f || contentHeight <= 1.0f) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
    const float thumbH = std::clamp(trackH * (vpH / contentHeight), 26.0f, trackH);
    const float travel = (std::max)(0.0f, trackH - thumbH);
    const float ratio = maxScrollY > 0.0f ? (scrollY / maxScrollY) : 0.0f;
    const float y = track.top + travel * ratio;
    const float barW = (hovered || dragging) ? 7.0f : 4.0f;
    const float right = track.right - 2.0f;
    return D2D1::RectF(right - barW, y, right, y + thumbH);
}

bool DiskMapView::ScrollbarState::HitTestTrack(float x, float y) const noexcept {
    return Visible() && RectContainsPoint(TrackRect(), x, y);
}

bool DiskMapView::ScrollbarState::OnMouseMove(float x, float y) noexcept {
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

bool DiskMapView::ScrollbarState::OnMouseLeave() noexcept {
    if (dragging) {
        return false;
    }
    if (hovered) {
        hovered = false;
        return true;
    }
    return false;
}

bool DiskMapView::ScrollbarState::OnLButtonDown(float x, float y) noexcept {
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
    // Click on track jumps thumb center to click point and begins dragging.
    const float travel = (std::max)(1.0f, RectHeight(track) - thumbH);
    const float desiredTop = y - thumbH * 0.5f;
    const float ratio = std::clamp((desiredTop - track.top) / travel, 0.0f, 1.0f);
    scrollY = ratio * maxScrollY;
    dragging = true;
    dragGrabOffsetY = thumbH * 0.5f;
    return true;
}

bool DiskMapView::ScrollbarState::OnLButtonUp() noexcept {
    if (!dragging) {
        return false;
    }
    dragging = false;
    return true;
}

void DiskMapView::ScrollbarState::Render(ID2D1DeviceContext* ctx,
                                         Renderer& renderer,
                                         const UiTheme& theme) const {
    if (!Visible()) {
        return;
    }
    if (hovered || dragging) {
        const D2D1_RECT_F track = TrackRect();
        UiFillRoundedRect(ctx, track, renderer.SolidBrush(WithAlpha(theme.surfaceSubtle, 0.45f)), 4.0f);
    }
    const D2D1_RECT_F thumb = ThumbRect();
    const float alpha = dragging ? 0.62f : (hovered ? 0.48f : 0.30f);
    const float radius = RectWidth(thumb) * 0.5f;
    UiFillRoundedRect(ctx, thumb, renderer.SolidBrush(WithAlpha(theme.textSecondary, alpha)), radius);
}

// ===========================================================================
// DiskMapView Lifecycle & Configuration
// ===========================================================================

DiskMapView::DiskMapView() {
    RefreshDrives();
}

DiskMapView::~DiskMapView() = default;

void DiskMapView::SetCallbacks(DiskMapViewCallbacks callbacks) {
    callbacks_ = std::move(callbacks);
}

void DiskMapView::SetScopePath(const std::wstring& scopePath) {
    if (scopePath_ == scopePath) {
        return;
    }
    scopePath_ = scopePath;
    RebuildHeaderLayout();
    NotifyRepaint();
}

void DiskMapView::RefreshDrives() {
    cachedDrives_ = QueryAllDriveMetadata();
    RebuildHeaderLayout();
}

void DiskMapView::SetTree(std::shared_ptr<const StorageTree> tree) {
    std::wstring prevZoomPath;
    std::wstring prevSelectedPath;
    std::vector<std::wstring> prevExpandedPaths;
    bool sameRoot = false;

    if (tree_ && !tree_->Empty() && tree && !tree->Empty() &&
        PathsEqualInsensitive(tree_->rootPath, tree->rootPath)) {
        sameRoot = true;
        if (zoomRootIdx_ < tree_->nodes.size() && zoomRootIdx_ != 0) {
            prevZoomPath = tree_->FullPathOf(zoomRootIdx_);
        }
        if (selectedNodeIdx_ < tree_->nodes.size()) {
            prevSelectedPath = tree_->FullPathOf(selectedNodeIdx_);
        }
        prevExpandedPaths.reserve((std::min)(expandedNodes_.size(), static_cast<size_t>(64)));
        for (uint32_t idx : expandedNodes_) {
            if (idx < tree_->nodes.size() && prevExpandedPaths.size() < 64) {
                prevExpandedPaths.push_back(tree_->FullPathOf(idx));
            }
        }
    }

    tree_ = std::move(tree);
    ++treeGeneration_;

    if (tree_ && !tree_->rootPath.empty()) {
        scopePath_ = tree_->rootPath;
    }

    expandedNodes_.clear();
    zoomStack_.clear();
    hoveredHit_ = {};
    cachedTooltip_.valid = false;
    hoveredTreeRow_ = -1;
    hoveredExtRow_ = -1;

    if (tree_ && !tree_->Empty()) {
        if (sameRoot) {
            zoomRootIdx_ = !prevZoomPath.empty() ? ResolveNodeByPath(*tree_, prevZoomPath) : 0u;
            if (zoomRootIdx_ >= tree_->nodes.size()) {
                zoomRootIdx_ = 0;
            }
            selectedNodeIdx_ = !prevSelectedPath.empty() ? ResolveNodeByPath(*tree_, prevSelectedPath) : UINT32_MAX;
            for (const std::wstring& expPath : prevExpandedPaths) {
                const uint32_t resolved = ResolveNodeByPath(*tree_, expPath);
                if (resolved < tree_->nodes.size() && tree_->nodes[resolved].IsDir()) {
                    expandedNodes_.insert(resolved);
                }
            }
            if (highlightExtId_ >= tree_->extensions.size()) {
                highlightExtId_ = 0;
            }
        } else {
            zoomRootIdx_ = 0;
            selectedNodeIdx_ = UINT32_MAX;
            highlightExtId_ = 0;
            treeScrollbar_.SetOffset(0.0f);
            extScrollbar_.SetOffset(0.0f);
        }
        expandedNodes_.insert(zoomRootIdx_);
    } else {
        zoomRootIdx_ = 0;
        selectedNodeIdx_ = UINT32_MAX;
        highlightExtId_ = 0;
        visibleRows_.clear();
        nodeToVisibleRow_.clear();
        sortedExtensions_.clear();
    }

    treeRowsDirty_ = true;
    extRowsDirty_ = true;
    RebuildHeaderLayout();
    RebuildBreadcrumbLayout();
    NotifyRepaint();
}

void DiskMapView::SetScanProgress(bool scanning, uint64_t files, uint64_t folders, uint64_t bytes) {
    const bool stateChanged = (scanning_ != scanning);
    scanning_ = scanning;
    scanFiles_ = files;
    scanFolders_ = folders;
    scanBytes_ = bytes;
    if (stateChanged) {
        RebuildHeaderLayout();
    }
    NotifyRepaint();
}

void DiskMapView::SetUseAllocated(bool useAllocated) {
    if (useAllocated_ == useAllocated) {
        return;
    }
    useAllocated_ = useAllocated;
    if (sortCol_ == TreeSortColumn::Size && useAllocated_) {
        sortCol_ = TreeSortColumn::OnDisk;
    } else if (sortCol_ == TreeSortColumn::OnDisk && !useAllocated_) {
        sortCol_ = TreeSortColumn::Size;
    }
    treeRowsDirty_ = true;
    extRowsDirty_ = true;
    RebuildHeaderLayout();
    if (callbacks_.onMetricModeChanged) {
        callbacks_.onMetricModeChanged(useAllocated_);
    }
    NotifyRepaint();
}

void DiskMapView::SetColorByExtension(bool colorByExtension) {
    if (colorByExtension_ == colorByExtension) {
        return;
    }
    colorByExtension_ = colorByExtension;
    RebuildHeaderLayout();
    NotifyRepaint();
}

void DiskMapView::SetColorblindSafe(bool colorblindSafe) {
    if (colorblindSafe_ == colorblindSafe) {
        return;
    }
    colorblindSafe_ = colorblindSafe;
    NotifyRepaint();
}

void DiskMapView::SetShowLegend(bool show) {
    if (showLegend_ == show) {
        return;
    }
    showLegend_ = show;
    UpdateSubRects();
    NotifyRepaint();
}

void DiskMapView::SetHighlightExtension(uint16_t extId) {
    if (highlightExtId_ == extId) {
        return;
    }
    highlightExtId_ = extId;
    RebuildBreadcrumbLayout();
    NotifyRepaint();
}

bool DiskMapView::ZoomToNode(uint32_t nodeIdx) {
    if (!tree_ || tree_->Empty() || nodeIdx >= tree_->nodes.size()) {
        return false;
    }
    if (!tree_->nodes[nodeIdx].IsDir()) {
        const uint32_t parent = tree_->nodes[nodeIdx].parentIdx;
        if (parent == UINT32_MAX || parent >= tree_->nodes.size()) {
            return false;
        }
        nodeIdx = parent;
    }
    if (nodeIdx == zoomRootIdx_) {
        return false;
    }
    zoomStack_.push_back(zoomRootIdx_);
    zoomRootIdx_ = nodeIdx;
    expandedNodes_.insert(zoomRootIdx_);
    hoveredHit_ = {};
    treeScrollbar_.SetOffset(0.0f);
    treeRowsDirty_ = true;
    RebuildHeaderLayout();
    RebuildBreadcrumbLayout();
    NotifyRepaint();
    return true;
}

bool DiskMapView::ZoomToPath(const std::wstring& fullPath) {
    if (!tree_ || tree_->Empty()) {
        return false;
    }
    const uint32_t idx = ResolveNodeByPath(*tree_, fullPath);
    if (idx == UINT32_MAX) {
        return false;
    }
    return ZoomToNode(idx);
}

bool DiskMapView::ZoomIn() {
    if (!tree_ || tree_->Empty() || selectedNodeIdx_ >= tree_->nodes.size()) {
        return false;
    }
    uint32_t target = selectedNodeIdx_;
    if (!tree_->nodes[target].IsDir()) {
        target = tree_->nodes[target].parentIdx;
    }
    if (target == UINT32_MAX || target == zoomRootIdx_) {
        return false;
    }
    return ZoomToNode(target);
}

bool DiskMapView::ZoomOut() {
    if (!tree_ || tree_->Empty()) {
        return false;
    }
    uint32_t target = UINT32_MAX;
    while (!zoomStack_.empty()) {
        const uint32_t popped = zoomStack_.back();
        zoomStack_.pop_back();
        if (popped < tree_->nodes.size() && popped != zoomRootIdx_) {
            target = popped;
            break;
        }
    }
    if (target == UINT32_MAX && zoomRootIdx_ != 0 && zoomRootIdx_ < tree_->nodes.size()) {
        const uint32_t parent = tree_->nodes[zoomRootIdx_].parentIdx;
        if (parent < tree_->nodes.size()) {
            target = parent;
        } else {
            target = 0;
        }
    }
    if (target == UINT32_MAX || target == zoomRootIdx_) {
        return false;
    }
    zoomRootIdx_ = target;
    expandedNodes_.insert(zoomRootIdx_);
    hoveredHit_ = {};
    treeScrollbar_.SetOffset(0.0f);
    treeRowsDirty_ = true;
    RebuildHeaderLayout();
    RebuildBreadcrumbLayout();
    NotifyRepaint();
    return true;
}

void DiskMapView::ResetZoom() {
    if (zoomRootIdx_ == 0 && zoomStack_.empty()) {
        return;
    }
    zoomStack_.clear();
    zoomRootIdx_ = 0;
    if (tree_ && !tree_->Empty()) {
        expandedNodes_.insert(0);
    }
    hoveredHit_ = {};
    treeScrollbar_.SetOffset(0.0f);
    treeRowsDirty_ = true;
    RebuildHeaderLayout();
    RebuildBreadcrumbLayout();
    NotifyRepaint();
}

std::optional<ExplorerFileItem> DiskMapView::SelectedItem() const {
    return BuildFileItem(selectedNodeIdx_);
}

std::wstring DiskMapView::SelectedPath() const {
    if (!tree_ || selectedNodeIdx_ >= tree_->nodes.size()) {
        return {};
    }
    return tree_->FullPathOf(selectedNodeIdx_);
}

void DiskMapView::ClearDeviceResources() {
    treemapBitmap_.Reset();
    bakedKey_ = {};
}

void DiskMapView::SetBounds(const D2D1_RECT_F& bounds) {
    if (bounds_.left == bounds.left && bounds_.top == bounds.top &&
        bounds_.right == bounds.right && bounds_.bottom == bounds.bottom) {
        return;
    }
    bounds_ = bounds;
    UpdateSubRects();
}

// ===========================================================================
// Layout & Tree/Extension Models
// ===========================================================================

void DiskMapView::UpdateSubRects() {
    const float x0 = bounds_.left;
    const float y0 = bounds_.top;
    const float x1 = bounds_.right;
    const float y1 = bounds_.bottom;
    const float totalW = RectWidth(bounds_);

    headerRect_ = D2D1::RectF(x0, y0, x1, (std::min)(y1, y0 + kHeaderHeight));
    breadcrumbRect_ = D2D1::RectF(x0, headerRect_.bottom, x1,
                                  (std::min)(y1, headerRect_.bottom + kBreadcrumbHeight));

    const float bodyTop = breadcrumbRect_.bottom;
    const float bodyH = (std::max)(0.0f, y1 - bodyTop);
    const float splitClamped = std::clamp(splitRatio_, 0.20f, 0.80f);

    float topH = (bodyH > kSplitterHeight + 120.0f)
                     ? std::round((bodyH - kSplitterHeight) * splitClamped)
                     : bodyH * 0.5f;
    if (bodyH > kSplitterHeight + 160.0f) {
        topH = std::clamp(topH, 80.0f, bodyH - kSplitterHeight - 80.0f);
    }

    topPaneRect_ = D2D1::RectF(x0, bodyTop, x1, bodyTop + topH);
    splitterRect_ = D2D1::RectF(x0, topPaneRect_.bottom, x1,
                                (std::min)(y1, topPaneRect_.bottom + kSplitterHeight));
    treemapRect_ = D2D1::RectF(x0, splitterRect_.bottom, x1, y1);

    const bool showLegendNow = showLegend_ && totalW >= 540.0f;
    const float legendW = showLegendNow ? (std::min)(kLegendWidth, totalW * 0.34f) : 0.0f;

    treePaneRect_ = D2D1::RectF(x0, topPaneRect_.top, x1 - legendW, topPaneRect_.bottom);
    treeHeaderRect_ = D2D1::RectF(treePaneRect_.left, treePaneRect_.top,
                                  treePaneRect_.right,
                                  (std::min)(treePaneRect_.bottom, treePaneRect_.top + kTreeHeaderHeight));
    treeViewportRect_ = D2D1::RectF(treePaneRect_.left, treeHeaderRect_.bottom,
                                    treePaneRect_.right, treePaneRect_.bottom);

    legendPaneRect_ = D2D1::RectF(treePaneRect_.right, topPaneRect_.top, x1, topPaneRect_.bottom);
    legendHeaderRect_ = D2D1::RectF(legendPaneRect_.left, legendPaneRect_.top,
                                    legendPaneRect_.right,
                                    (std::min)(legendPaneRect_.bottom, legendPaneRect_.top + kTreeHeaderHeight));
    legendViewportRect_ = D2D1::RectF(legendPaneRect_.left, legendHeaderRect_.bottom,
                                      legendPaneRect_.right, legendPaneRect_.bottom);

    treeScrollbar_.SetMetrics(treeViewportRect_,
                              static_cast<float>(visibleRows_.size()) * kTreeRowHeight);
    extScrollbar_.SetMetrics(legendViewportRect_,
                             static_cast<float>(sortedExtensions_.size()) * kLegendRowHeight);

    // Center empty/scanning action button inside body.
    const float centerX = x0 + totalW * 0.5f;
    const float centerY = bodyTop + bodyH * 0.5f + 46.0f;
    emptyActionRect_ = D2D1::RectF(centerX - 66.0f, centerY - 16.0f, centerX + 66.0f, centerY + 16.0f);

    RebuildHeaderLayout();
    RebuildBreadcrumbLayout();
}

void DiskMapView::RebuildHeaderLayout() {
    headerButtons_.clear();
    const float w = RectWidth(headerRect_);
    if (w < 60.0f) {
        return;
    }

    const float padX = 12.0f;
    const float btnH = 28.0f;
    const float top = headerRect_.top + (RectHeight(headerRect_) - btnH) * 0.5f;
    const float bot = top + btnH;

    // Left group: Drive/Scope picker pill + Scan/Cancel button.
    float lx = headerRect_.left + padX;
    const std::wstring scopeLabel = DisplayScopeLabel();
    const float scopeW = std::clamp(EstimateTextWidth(scopeLabel, 13.0f, true) + 46.0f, 128.0f,
                                    (std::min)(220.0f, w * 0.34f));
    headerButtons_.push_back({HeaderButton::Id::DrivePicker,
                              D2D1::RectF(lx, top, lx + scopeW, bot), true, false});
    lx += scopeW + 8.0f;

    const float scanW = scanning_ ? 88.0f : 92.0f;
    headerButtons_.push_back({HeaderButton::Id::ScanOrCancel,
                              D2D1::RectF(lx, top, lx + scanW, bot), true, scanning_});
    lx += scanW + 10.0f;

    // Right group laid out right-to-left while keeping space for left controls.
    float rx = headerRect_.right - padX;
    const float minRightX = lx + 12.0f;

    const bool hasTree = tree_ && !tree_->Empty();
    bool canZoomIn = false;
    if (hasTree && selectedNodeIdx_ < tree_->nodes.size()) {
        uint32_t target = selectedNodeIdx_;
        if (!tree_->nodes[target].IsDir()) {
            target = tree_->nodes[target].parentIdx;
        }
        canZoomIn = (target < tree_->nodes.size() && target != zoomRootIdx_);
    }
    const bool canZoomOut = hasTree && (zoomRootIdx_ != 0 || !zoomStack_.empty());

    // Zoom group: [ + ] [ - ] [ Reset ]
    if (rx - 116.0f >= minRightX) {
        const float resetW = 50.0f;
        headerButtons_.push_back({HeaderButton::Id::ZoomReset,
                                  D2D1::RectF(rx - resetW, top, rx, bot), canZoomOut, false});
        rx -= resetW + 4.0f;

        const float zW = 28.0f;
        headerButtons_.push_back({HeaderButton::Id::ZoomOut,
                                  D2D1::RectF(rx - zW, top, rx, bot), canZoomOut, false});
        rx -= zW + 2.0f;

        headerButtons_.push_back({HeaderButton::Id::ZoomIn,
                                  D2D1::RectF(rx - zW, top, rx, bot), canZoomIn, false});
        rx -= zW + 10.0f;
    }

    // Legend toggle (F8): [ Types ]
    if (rx - 66.0f >= minRightX) {
        const float legW = 64.0f;
        headerButtons_.push_back({HeaderButton::Id::ToggleLegend,
                                  D2D1::RectF(rx - legW, top, rx, bot), true, showLegend_});
        rx -= legW + 10.0f;
    }

    // Color mode segmented pills: [ Category | Extension ]
    if (rx - 148.0f >= minRightX) {
        const float extW = 74.0f;
        headerButtons_.push_back({HeaderButton::Id::ColorExtension,
                                  D2D1::RectF(rx - extW, top, rx, bot), true, colorByExtension_});
        rx -= extW;

        const float catW = 72.0f;
        headerButtons_.push_back({HeaderButton::Id::ColorCategory,
                                  D2D1::RectF(rx - catW, top, rx, bot), true, !colorByExtension_});
        rx -= catW + 10.0f;
    }

    // Metric mode segmented pills: [ Size | On Disk ]
    if (rx - 120.0f >= minRightX) {
        const float allocW = 66.0f;
        headerButtons_.push_back({HeaderButton::Id::MetricAllocated,
                                  D2D1::RectF(rx - allocW, top, rx, bot), true, useAllocated_});
        rx -= allocW;

        const float sizeW = 52.0f;
        headerButtons_.push_back({HeaderButton::Id::MetricLogical,
                                  D2D1::RectF(rx - sizeW, top, rx, bot), true, !useAllocated_});
        rx -= sizeW + 10.0f;
    }
}

void DiskMapView::RebuildBreadcrumbLayout() {
    breadcrumbs_.clear();
    breadcrumbClearFilterRect_ = {};

    if (!tree_ || tree_->Empty() || zoomRootIdx_ >= tree_->nodes.size()) {
        return;
    }

    const std::vector<uint32_t> chain = tree_->AncestorChain(zoomRootIdx_);
    const float maxRight = breadcrumbRect_.right - 220.0f;
    float x = breadcrumbRect_.left + 12.0f;
    const float top = breadcrumbRect_.top + 3.0f;
    const float bot = breadcrumbRect_.bottom - 3.0f;

    for (size_t i = 0; i < chain.size(); ++i) {
        const uint32_t idx = chain[i];
        std::wstring label;
        if (idx == 0) {
            label = tree_->rootPath.empty() ? std::wstring(tree_->NameOf(0)) : tree_->rootPath;
        } else {
            label = std::wstring(tree_->NameOf(idx));
        }
        const float segW = std::clamp(EstimateTextWidth(label, 12.0f, i + 1 == chain.size()) + 14.0f,
                                      28.0f, 180.0f);
        if (x + segW > maxRight && i > 0 && i + 1 < chain.size()) {
            // Skip middle segments gracefully if path is very deep.
            continue;
        }
        breadcrumbs_.push_back({idx, std::move(label), D2D1::RectF(x, top, x + segW, bot)});
        x += segW + 14.0f;
    }

    if (highlightExtId_ != 0 && highlightExtId_ < tree_->extensions.size()) {
        const std::wstring_view ext = tree_->ExtensionOf(highlightExtId_);
        const std::wstring chip = L"Filter: " + (ext.empty() ? std::wstring(L"(none)") : std::wstring(ext)) + L"  ✕";
        const float chipW = std::clamp(EstimateTextWidth(chip, 12.0f, true) + 18.0f, 76.0f, 160.0f);
        const float cx = (std::min)(x + 8.0f, (std::max)(x, breadcrumbRect_.right - 240.0f - chipW));
        if (cx + chipW < breadcrumbRect_.right - 160.0f) {
            breadcrumbClearFilterRect_ = D2D1::RectF(cx, top, cx + chipW, bot);
        }
    }
}

void DiskMapView::RebuildVisibleTreeRows() {
    visibleRows_.clear();
    nodeToVisibleRow_.clear();
    treeRowsDirty_ = false;

    if (!tree_ || tree_->Empty() || zoomRootIdx_ >= tree_->nodes.size()) {
        treeScrollbar_.SetMetrics(treeViewportRect_, 0.0f);
        return;
    }

    const uint64_t rootBytes = tree_->MetricBytes(zoomRootIdx_, useAllocated_);
    AppendTreeSubtree(zoomRootIdx_, 0, rootBytes);

    treeScrollbar_.SetMetrics(treeViewportRect_,
                              static_cast<float>(visibleRows_.size()) * kTreeRowHeight);
}

void DiskMapView::AppendTreeSubtree(uint32_t nodeIdx, uint16_t depth, uint64_t parentMetricBytes) {
    if (!tree_ || nodeIdx >= tree_->nodes.size() || depth > 64) {
        return;
    }
    // Cap flat visible rows for extreme expand-all scenarios so UI stays instantaneous.
    if (visibleRows_.size() >= 250000) {
        return;
    }

    const StorageNode& node = tree_->nodes[nodeIdx];
    const uint64_t myBytes = tree_->MetricBytes(nodeIdx, useAllocated_);
    float pct = 0.0f;
    if (depth == 0) {
        pct = 100.0f;
    } else if (parentMetricBytes > 0) {
        pct = static_cast<float>((static_cast<double>(myBytes) / static_cast<double>(parentMetricBytes)) * 100.0);
        pct = std::clamp(pct, 0.0f, 100.0f);
    }

    const bool hasChildren = node.IsDir() && node.childCount > 0 &&
                             node.firstChildIdx < tree_->nodes.size();
    const bool expanded = hasChildren && expandedNodes_.contains(nodeIdx);

    nodeToVisibleRow_[nodeIdx] = static_cast<int>(visibleRows_.size());
    visibleRows_.push_back({nodeIdx, node.parentIdx, depth, pct, node.IsDir(), hasChildren, expanded});

    if (!expanded) {
        return;
    }

    const size_t nodeCount = tree_->nodes.size();
    const uint32_t start = node.firstChildIdx;
    const uint32_t count = (std::min)(node.childCount, static_cast<uint32_t>(nodeCount - start));
    if (count == 0) {
        return;
    }

    const StorageTree* t = tree_.get();
    const bool alloc = useAllocated_;
    const TreeSortColumn col = sortCol_;
    const bool asc = sortAsc_;

    // Only copy & sort when order differs from StorageTree's pre-sorted logical-descending order.
    const bool alreadySorted = (!asc && !alloc &&
                                (col == TreeSortColumn::Size || col == TreeSortColumn::PercentOfParent));
    if (alreadySorted || count <= 1) {
        for (uint32_t i = 0; i < count; ++i) {
            AppendTreeSubtree(start + i, static_cast<uint16_t>(depth + 1), myBytes);
        }
        return;
    }

    std::vector<uint32_t> children(count);
    for (uint32_t i = 0; i < count; ++i) {
        children[i] = start + i;
    }

    std::sort(children.begin(), children.end(), [t, alloc, col, asc](uint32_t aIdx, uint32_t bIdx) noexcept {
        const StorageNode& a = t->nodes[aIdx];
        const StorageNode& b = t->nodes[bIdx];
        int cmp = 0;
        switch (col) {
            case TreeSortColumn::Name:
                cmp = CompareInsensitive(t->NameOf(aIdx), t->NameOf(bIdx));
                break;
            case TreeSortColumn::PercentOfParent: {
                const uint64_t ma = t->MetricBytes(aIdx, alloc);
                const uint64_t mb = t->MetricBytes(bIdx, alloc);
                cmp = (ma < mb) ? -1 : (ma > mb ? 1 : 0);
                break;
            }
            case TreeSortColumn::Size:
                cmp = (a.logicalBytes < b.logicalBytes) ? -1 : (a.logicalBytes > b.logicalBytes ? 1 : 0);
                break;
            case TreeSortColumn::OnDisk: {
                const uint64_t aa = a.IsAllocatedKnown() ? a.allocatedBytes : a.logicalBytes;
                const uint64_t ab = b.IsAllocatedKnown() ? b.allocatedBytes : b.logicalBytes;
                cmp = (aa < ab) ? -1 : (aa > ab ? 1 : 0);
                break;
            }
            case TreeSortColumn::Items: {
                const uint64_t ia = static_cast<uint64_t>(a.fileCount) + static_cast<uint64_t>(a.folderCount);
                const uint64_t ib = static_cast<uint64_t>(b.fileCount) + static_cast<uint64_t>(b.folderCount);
                cmp = (ia < ib) ? -1 : (ia > ib ? 1 : 0);
                break;
            }
            case TreeSortColumn::Files:
                cmp = (a.fileCount < b.fileCount) ? -1 : (a.fileCount > b.fileCount ? 1 : 0);
                break;
            case TreeSortColumn::Folders:
                cmp = (a.folderCount < b.folderCount) ? -1 : (a.folderCount > b.folderCount ? 1 : 0);
                break;
        }
        if (cmp == 0) {
            if (a.IsDir() != b.IsDir()) {
                return a.IsDir();
            }
            return CompareInsensitive(t->NameOf(aIdx), t->NameOf(bIdx)) < 0;
        }
        return asc ? (cmp < 0) : (cmp > 0);
    });

    for (uint32_t childIdx : children) {
        AppendTreeSubtree(childIdx, static_cast<uint16_t>(depth + 1), myBytes);
    }
}

void DiskMapView::RebuildExtensionList() {
    sortedExtensions_.clear();
    extRowsDirty_ = false;
    if (!tree_ || tree_->extensionBreakdown.empty()) {
        extScrollbar_.SetMetrics(legendViewportRect_, 0.0f);
        return;
    }

    sortedExtensions_ = tree_->extensionBreakdown;
    if (useAllocated_) {
        std::sort(sortedExtensions_.begin(), sortedExtensions_.end(),
                  [](const ExtensionSummary& a, const ExtensionSummary& b) noexcept {
                      if (a.allocatedBytes != b.allocatedBytes) return a.allocatedBytes > b.allocatedBytes;
                      if (a.logicalBytes != b.logicalBytes) return a.logicalBytes > b.logicalBytes;
                      return a.fileCount > b.fileCount;
                  });
    }

    extScrollbar_.SetMetrics(legendViewportRect_,
                             static_cast<float>(sortedExtensions_.size()) * kLegendRowHeight);
}

DiskMapView::TreeColLayout DiskMapView::ComputeTreeColumns() const noexcept {
    TreeColLayout c{};
    const float left = treePaneRect_.left;
    const float right = treePaneRect_.right - (treeScrollbar_.Visible() ? ScrollbarState::kTrackHitWidth : 4.0f);
    const float avail = (std::max)(0.0f, right - left);

    const float pctW = 112.0f;
    const float sizeW = 86.0f;
    const float onDiskW = 86.0f;
    const float itemsW = 68.0f;
    const float filesW = 68.0f;
    const float foldersW = 68.0f;
    const float minNameW = 176.0f;

    float used = minNameW + pctW + sizeW;
    c.showOnDisk = (avail >= used + onDiskW);
    if (c.showOnDisk) used += onDiskW;
    c.showItems = (avail >= used + itemsW);
    if (c.showItems) used += itemsW;
    c.showFiles = (avail >= used + filesW);
    if (c.showFiles) used += filesW;
    c.showFolders = (avail >= used + foldersW);

    float rx = right;
    const float top = treeHeaderRect_.top;
    const float bot = treeHeaderRect_.bottom;

    if (c.showFolders) {
        c.folders = D2D1::RectF(rx - foldersW, top, rx, bot);
        rx -= foldersW;
    }
    if (c.showFiles) {
        c.files = D2D1::RectF(rx - filesW, top, rx, bot);
        rx -= filesW;
    }
    if (c.showItems) {
        c.items = D2D1::RectF(rx - itemsW, top, rx, bot);
        rx -= itemsW;
    }
    if (c.showOnDisk) {
        c.onDisk = D2D1::RectF(rx - onDiskW, top, rx, bot);
        rx -= onDiskW;
    }
    c.size = D2D1::RectF(rx - sizeW, top, rx, bot);
    rx -= sizeW;

    c.percent = D2D1::RectF(rx - pctW, top, rx, bot);
    rx -= pctW;

    c.name = D2D1::RectF(left, top, (std::max)(left, rx), bot);
    return c;
}

// ===========================================================================
// Device Resources & Treemap Baking
// ===========================================================================

void DiskMapView::EnsureTextFormats(IDWriteFactory* dwriteFactory) {
    if (!dwriteFactory || textBodyLeft_) {
        return;
    }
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

void DiskMapView::EnsureStrokeStyles(ID2D1Factory1* d2dFactory) {
    if (!d2dFactory || dashedStrokeStyle_) {
        return;
    }
    const float dashes[] = {4.0f, 3.0f};
    const D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
        D2D1_LINE_JOIN_MITER, 10.0f, D2D1_DASH_STYLE_CUSTOM, 0.0f);
    d2dFactory->CreateStrokeStyle(props, dashes, static_cast<UINT32>(std::size(dashes)), &dashedStrokeStyle_);
}

bool DiskMapView::NeedsRebake() const noexcept {
    if (!tree_ || tree_->Empty()) {
        return false;
    }
    const float wDip = RectWidth(treemapRect_);
    const float hDip = RectHeight(treemapRect_);
    if (wDip < 4.0f || hDip < 4.0f) {
        return false;
    }
    const uint32_t targetW = std::clamp(
        static_cast<uint32_t>(std::lround(wDip * lastDpiScale_)), 0u, 8192u);
    const uint32_t targetH = std::clamp(
        static_cast<uint32_t>(std::lround(hDip * lastDpiScale_)), 0u, 8192u);
    if (targetW < 4 || targetH < 4) {
        return false;
    }
    TreemapBakeKey desired{};
    desired.treeGeneration = treeGeneration_;
    desired.zoomRootIdx = zoomRootIdx_;
    desired.pixelWidth = targetW;
    desired.pixelHeight = targetH;
    desired.useAllocated = useAllocated_;
    desired.colorByExtension = colorByExtension_;
    desired.colorblindSafe = colorblindSafe_;
    desired.highlightExtId = highlightExtId_;
    desired.darkTheme = lastDarkTheme_;
    return !treemapBitmap_ || !(desired == bakedKey_);
}

bool DiskMapView::RebakeIfNeeded(ID2D1DeviceContext* ctx, float dpiScale, bool darkTheme) {
    if (!ctx || !tree_ || tree_->Empty()) {
        return false;
    }
    lastDpiScale_ = dpiScale > 0.0f ? dpiScale : 1.0f;
    lastDarkTheme_ = darkTheme;

    const float wDip = RectWidth(treemapRect_);
    const float hDip = RectHeight(treemapRect_);
    if (wDip < 4.0f || hDip < 4.0f) {
        return false;
    }
    const uint32_t targetW = std::clamp(
        static_cast<uint32_t>(std::lround(wDip * lastDpiScale_)), 0u, 8192u);
    const uint32_t targetH = std::clamp(
        static_cast<uint32_t>(std::lround(hDip * lastDpiScale_)), 0u, 8192u);
    if (targetW < 4 || targetH < 4) {
        return false;
    }

    TreemapBakeKey desired{};
    desired.treeGeneration = treeGeneration_;
    desired.zoomRootIdx = zoomRootIdx_;
    desired.pixelWidth = targetW;
    desired.pixelHeight = targetH;
    desired.useAllocated = useAllocated_;
    desired.colorByExtension = colorByExtension_;
    desired.colorblindSafe = colorblindSafe_;
    desired.highlightExtId = highlightExtId_;
    desired.darkTheme = darkTheme;

    if (treemapBitmap_ && desired == bakedKey_) {
        return false;
    }

    const bool onlyDimensionsChanged =
        treemapBitmap_ != nullptr &&
        desired.treeGeneration == bakedKey_.treeGeneration &&
        desired.zoomRootIdx == bakedKey_.zoomRootIdx &&
        desired.useAllocated == bakedKey_.useAllocated &&
        desired.colorByExtension == bakedKey_.colorByExtension &&
        desired.colorblindSafe == bakedKey_.colorblindSafe &&
        desired.highlightExtId == bakedKey_.highlightExtId &&
        desired.darkTheme == bakedKey_.darkTheme;

    if (onlyDimensionsChanged) {
        const uint64_t now = GetTickCount64();
        if (targetW != pendingResizeW_ || targetH != pendingResizeH_) {
            pendingResizeW_ = targetW;
            pendingResizeH_ = targetH;
            lastResizeTickMs_ = now;
            return false;
        }
        if (now - lastResizeTickMs_ < kResizeDebounceMs) {
            return false;
        }
    }

    BakeTreemapBitmap(ctx, targetW, targetH, lastDpiScale_, darkTheme);
    bakedKey_ = desired;
    pendingResizeW_ = targetW;
    pendingResizeH_ = targetH;
    return true;
}

void DiskMapView::BakeTreemapBitmap(ID2D1DeviceContext* ctx,
                                    uint32_t pixelW,
                                    uint32_t pixelH,
                                    float dpiScale,
                                    bool darkTheme) {
    if (!ctx || !tree_ || tree_->Empty() || pixelW < 4 || pixelH < 4) {
        treemapBitmap_.Reset();
        return;
    }

    TreemapLayoutOptions opts{};
    opts.width = static_cast<float>(pixelW);
    opts.height = static_cast<float>(pixelH);
    opts.rootNodeIdx = zoomRootIdx_;
    opts.useAllocatedBytes = useAllocated_;
    opts.darkTheme = darkTheme;
    opts.colorblindSafe = colorblindSafe_;
    opts.colorByExtension = colorByExtension_;
    opts.showFolderHeaders = false;
    opts.minTileDimPx = (std::max)(2.0f, 2.0f * dpiScale);
    opts.minTileAreaPx = (std::max)(6.0f, 6.0f * dpiScale * dpiScale);
    opts.highlightExtId = highlightExtId_;
    opts.selectedNodeIdx = selectedNodeIdx_;

    treemap_.BuildLayout(*tree_, opts);

    uint32_t outW = 0;
    uint32_t outH = 0;
    treemap_.RenderToBgraBuffer(*tree_, opts, pixelScratch_, outW, outH);
    if (outW == 0 || outH == 0 || pixelScratch_.size() < static_cast<size_t>(outW) * static_cast<size_t>(outH)) {
        treemapBitmap_.Reset();
        return;
    }

    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f * dpiScale,
        96.0f * dpiScale);

    treemapBitmap_.Reset();
    ctx->CreateBitmap(D2D1::SizeU(outW, outH),
                      pixelScratch_.data(),
                      outW * 4u,
                      props,
                      &treemapBitmap_);
}

// ===========================================================================
// Rendering
// ===========================================================================

void DiskMapView::Render(ID2D1DeviceContext* ctx,
                         Renderer& renderer,
                         const UiTheme& theme,
                         IconCache* iconCache,
                         bool darkTheme) {
    if (!ctx || RectWidth(bounds_) <= 1.0f || RectHeight(bounds_) <= 1.0f) {
        return;
    }

    lastDpiScale_ = renderer.DpiScale();
    lastDarkTheme_ = darkTheme;
    EnsureTextFormats(renderer.DWriteFactory());
    EnsureStrokeStyles(renderer.D2DFactory());

    if (treeRowsDirty_) {
        RebuildVisibleTreeRows();
    }
    if (extRowsDirty_) {
        RebuildExtensionList();
    }

    ctx->PushAxisAlignedClip(bounds_, D2D1_ANTIALIAS_MODE_ALIASED);

    // Base surface fill.
    ctx->FillRectangle(bounds_, renderer.SolidBrush(theme.contentLayerOpaque));

    RenderHeader(ctx, renderer, theme, darkTheme);
    RenderBreadcrumbBar(ctx, renderer, theme);

    if (!tree_ || tree_->Empty()) {
        RenderEmptyOrScanningOverlay(ctx, renderer, theme);
        ctx->PopAxisAlignedClip();
        return;
    }

    RenderFolderTree(ctx, renderer, theme, iconCache, darkTheme);
    if (RectWidth(legendPaneRect_) > 10.0f) {
        RenderExtensionLegend(ctx, renderer, theme, darkTheme);
    }
    RenderSplitter(ctx, renderer, theme);
    RenderTreemapPane(ctx, renderer, theme, darkTheme);

    ctx->PopAxisAlignedClip();
}

void DiskMapView::RenderHeader(ID2D1DeviceContext* ctx,
                               Renderer& renderer,
                               const UiTheme& theme,
                               bool darkTheme) {
    ctx->PushAxisAlignedClip(headerRect_, D2D1_ANTIALIAS_MODE_ALIASED);
    ctx->FillRectangle(headerRect_, renderer.SolidBrush(theme.surfaceSubtle));
    ctx->DrawLine(D2D1::Point2F(headerRect_.left, headerRect_.bottom - 0.5f),
                  D2D1::Point2F(headerRect_.right, headerRect_.bottom - 0.5f),
                  renderer.SolidBrush(theme.dividerSubtle), 1.0f);

    float scanStatusLeft = headerRect_.left + 12.0f;
    float scanStatusRight = headerRect_.right - 12.0f;

    for (const HeaderButton& btn : headerButtons_) {
        const bool hovered = btn.enabled && (hoveredHeaderBtn_ == btn.id);
        const bool pressed = btn.enabled && (pressedHeaderBtn_ == btn.id);

        if (btn.id == HeaderButton::Id::ScanOrCancel) {
            scanStatusLeft = btn.rect.right + 12.0f;
        } else if (btn.id != HeaderButton::Id::DrivePicker && btn.rect.left < scanStatusRight) {
            scanStatusRight = btn.rect.left - 12.0f;
        }

        const bool isSegment =
            btn.id == HeaderButton::Id::MetricLogical ||
            btn.id == HeaderButton::Id::MetricAllocated ||
            btn.id == HeaderButton::Id::ColorCategory ||
            btn.id == HeaderButton::Id::ColorExtension;

        D2D1_COLOR_F fill = theme.controlFill;
        D2D1_COLOR_F stroke = theme.controlStroke;
        D2D1_COLOR_F fg = btn.enabled ? theme.text : theme.textDisabled;

        if (btn.id == HeaderButton::Id::ScanOrCancel && scanning_) {
            fill = pressed ? WithAlpha(theme.error, 0.24f)
                           : (hovered ? WithAlpha(theme.error, 0.20f) : WithAlpha(theme.error, 0.14f));
            stroke = WithAlpha(theme.error, 0.50f);
            fg = theme.error;
        } else if (btn.active) {
            fill = hovered ? WithAlpha(theme.accent, darkTheme ? 0.28f : 0.20f)
                           : WithAlpha(theme.accent, darkTheme ? 0.22f : 0.14f);
            stroke = WithAlpha(theme.accent, 0.55f);
            fg = theme.accent;
        } else if (pressed) {
            fill = theme.controlPress;
        } else if (hovered) {
            fill = theme.controlHover;
        }

        const float radius = isSegment ? 4.0f : 5.0f;
        UiFillRoundedRect(ctx, btn.rect, renderer.SolidBrush(fill), radius);
        UiDrawRoundedRect(ctx, btn.rect, renderer.SolidBrush(stroke), radius, 1.0f);

        auto* iconFmt = renderer.GetTextFormat(TextStyle::Icon12);
        auto* labelFmt = textBodyCenter_ ? textBodyCenter_.Get() : renderer.GetTextFormat(TextStyle::Caption);

        switch (btn.id) {
            case HeaderButton::Id::DrivePicker: {
                const D2D1_RECT_F iconR = D2D1::RectF(btn.rect.left + 8.0f, btn.rect.top,
                                                      btn.rect.left + 24.0f, btn.rect.bottom);
                DrawTextClipped(ctx, iconFmt, kGlyphDrive, iconR, renderer.SolidBrush(theme.accent));

                const D2D1_RECT_F textR = D2D1::RectF(btn.rect.left + 26.0f, btn.rect.top,
                                                      btn.rect.right - 20.0f, btn.rect.bottom);
                DrawTextClipped(ctx, textBodySemiboldLeft_.Get(), DisplayScopeLabel(), textR,
                                renderer.SolidBrush(fg));

                const D2D1_RECT_F chevR = D2D1::RectF(btn.rect.right - 20.0f, btn.rect.top,
                                                      btn.rect.right - 6.0f, btn.rect.bottom);
                DrawTextClipped(ctx, renderer.GetTextFormat(TextStyle::Icon10), kGlyphChevronDown,
                                chevR, renderer.SolidBrush(theme.textSecondary));
                break;
            }
            case HeaderButton::Id::ScanOrCancel: {
                const D2D1_RECT_F iconR = D2D1::RectF(btn.rect.left + 8.0f, btn.rect.top,
                                                      btn.rect.left + 24.0f, btn.rect.bottom);
                DrawTextClipped(ctx, iconFmt, scanning_ ? kGlyphCancel : kGlyphRefresh, iconR,
                                renderer.SolidBrush(fg));
                const std::wstring_view lbl = scanning_ ? L"Cancel" : (tree_ && !tree_->Empty() ? L"Rescan" : L"Scan");
                const D2D1_RECT_F textR = D2D1::RectF(btn.rect.left + 24.0f, btn.rect.top,
                                                      btn.rect.right - 6.0f, btn.rect.bottom);
                DrawTextClipped(ctx, labelFmt, lbl, textR, renderer.SolidBrush(fg));
                break;
            }
            case HeaderButton::Id::MetricLogical:
                DrawTextClipped(ctx, textCaptionCenter_.Get(), L"Size", btn.rect, renderer.SolidBrush(fg));
                break;
            case HeaderButton::Id::MetricAllocated:
                DrawTextClipped(ctx, textCaptionCenter_.Get(), L"On Disk", btn.rect, renderer.SolidBrush(fg));
                break;
            case HeaderButton::Id::ColorCategory:
                DrawTextClipped(ctx, textCaptionCenter_.Get(), L"Category", btn.rect, renderer.SolidBrush(fg));
                break;
            case HeaderButton::Id::ColorExtension:
                DrawTextClipped(ctx, textCaptionCenter_.Get(), L"Extension", btn.rect, renderer.SolidBrush(fg));
                break;
            case HeaderButton::Id::ToggleLegend: {
                const D2D1_RECT_F iconR = D2D1::RectF(btn.rect.left + 6.0f, btn.rect.top,
                                                      btn.rect.left + 20.0f, btn.rect.bottom);
                DrawTextClipped(ctx, iconFmt, kGlyphList, iconR, renderer.SolidBrush(fg));
                const D2D1_RECT_F textR = D2D1::RectF(btn.rect.left + 20.0f, btn.rect.top,
                                                      btn.rect.right - 4.0f, btn.rect.bottom);
                DrawTextClipped(ctx, textCaptionCenter_.Get(), L"Types", textR, renderer.SolidBrush(fg));
                break;
            }
            case HeaderButton::Id::ZoomIn:
                DrawTextClipped(ctx, iconFmt, kGlyphZoomIn, btn.rect, renderer.SolidBrush(fg));
                break;
            case HeaderButton::Id::ZoomOut:
                DrawTextClipped(ctx, iconFmt, kGlyphZoomOut, btn.rect, renderer.SolidBrush(fg));
                break;
            case HeaderButton::Id::ZoomReset:
                DrawTextClipped(ctx, textCaptionCenter_.Get(), L"Reset", btn.rect, renderer.SolidBrush(fg));
                break;
            default:
                break;
        }
    }

    // Live scanning status badge between Cancel and right-aligned pills.
    if (scanning_ && scanStatusRight - scanStatusLeft > 90.0f) {
        const std::wstring statusText = L"Scanning… " + FormatCount(scanFiles_) +
                                        L" files · " + FormatSize(scanBytes_);
        const float dotCy = (headerRect_.top + headerRect_.bottom) * 0.5f;
        const float pulse = 0.55f + 0.45f * std::sin(static_cast<float>(GetTickCount64() % 1400ULL) * 0.00448f);
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(scanStatusLeft + 4.0f, dotCy), 3.5f, 3.5f),
                         renderer.SolidBrush(WithAlpha(theme.accent, pulse)));
        const D2D1_RECT_F statusR = D2D1::RectF(scanStatusLeft + 13.0f, headerRect_.top,
                                                scanStatusRight, headerRect_.bottom);
        DrawTextClipped(ctx, textCaptionLeft_.Get(), statusText, statusR,
                        renderer.SolidBrush(theme.textSecondary));
    }

    ctx->PopAxisAlignedClip();
}

void DiskMapView::RenderBreadcrumbBar(ID2D1DeviceContext* ctx,
                                      Renderer& renderer,
                                      const UiTheme& theme) {
    ctx->PushAxisAlignedClip(breadcrumbRect_, D2D1_ANTIALIAS_MODE_ALIASED);
    ctx->FillRectangle(breadcrumbRect_, renderer.SolidBrush(theme.surface));
    ctx->DrawLine(D2D1::Point2F(breadcrumbRect_.left, breadcrumbRect_.bottom - 0.5f),
                  D2D1::Point2F(breadcrumbRect_.right, breadcrumbRect_.bottom - 0.5f),
                  renderer.SolidBrush(theme.dividerSubtle), 1.0f);

    if (tree_ && !tree_->Empty() && zoomRootIdx_ < tree_->nodes.size()) {
        for (size_t i = 0; i < breadcrumbs_.size(); ++i) {
            const BreadcrumbSegment& seg = breadcrumbs_[i];
            const bool isLast = (i + 1 == breadcrumbs_.size());
            const bool hovered = (static_cast<int>(i) == hoveredBreadcrumb_);

            if (hovered && !isLast) {
                UiFillRoundedRect(ctx, seg.rect, renderer.SolidBrush(theme.hoverOverlay), 4.0f);
            }
            const D2D1_COLOR_F fg = isLast ? theme.text : (hovered ? theme.accent : theme.textSecondary);
            IDWriteTextFormat* fmt = isLast ? textCaptionSemiboldLeft_.Get() : textCaptionLeft_.Get();
            const D2D1_RECT_F textR = D2D1::RectF(seg.rect.left + 6.0f, seg.rect.top,
                                                  seg.rect.right - 4.0f, seg.rect.bottom);
            DrawTextClipped(ctx, fmt, seg.label, textR, renderer.SolidBrush(fg));

            if (!isLast) {
                const D2D1_RECT_F chevR = D2D1::RectF(seg.rect.right + 1.0f, breadcrumbRect_.top,
                                                      seg.rect.right + 13.0f, breadcrumbRect_.bottom);
                DrawTextClipped(ctx, renderer.GetTextFormat(TextStyle::Icon10), kGlyphChevronRight,
                                chevR, renderer.SolidBrush(theme.textTertiary));
            }
        }

        // Active extension spotlight pill (clickable to clear).
        if (highlightExtId_ != 0 && RectWidth(breadcrumbClearFilterRect_) > 10.0f) {
            const D2D1_COLOR_F pillBg = breadcrumbClearHovered_
                                            ? WithAlpha(theme.accent, 0.28f)
                                            : WithAlpha(theme.accent, 0.18f);
            UiFillRoundedRect(ctx, breadcrumbClearFilterRect_, renderer.SolidBrush(pillBg), 4.0f);
            UiDrawRoundedRect(ctx, breadcrumbClearFilterRect_,
                              renderer.SolidBrush(WithAlpha(theme.accent, 0.50f)), 4.0f, 1.0f);
            const std::wstring_view ext = tree_->ExtensionOf(highlightExtId_);
            const std::wstring chip = L"Filter: " + (ext.empty() ? std::wstring(L"(none)") : std::wstring(ext)) + L"  ✕";
            DrawTextClipped(ctx, textCaptionCenter_.Get(), chip, breadcrumbClearFilterRect_,
                            renderer.SolidBrush(theme.accent));
        }

        // Right-aligned summary of current zoom root.
        const StorageNode& zRoot = tree_->nodes[zoomRootIdx_];
        const uint64_t bytes = tree_->MetricBytes(zoomRootIdx_, useAllocated_);
        std::wstring summary = FormatSize(bytes) + L"  ·  " +
                               FormatCount(zRoot.fileCount) + L" files  ·  " +
                               FormatCount(zRoot.folderCount) + L" folders";
        if (tree_->isPartial && !scanning_) {
            summary += L"  ·  Partial";
        }
        const D2D1_RECT_F sumR = D2D1::RectF(breadcrumbRect_.right - 340.0f, breadcrumbRect_.top,
                                             breadcrumbRect_.right - 12.0f, breadcrumbRect_.bottom);
        DrawTextClipped(ctx, textCaptionRight_.Get(), summary, sumR,
                        renderer.SolidBrush(theme.textSecondary));
    } else {
        const D2D1_RECT_F emptyR = D2D1::RectF(breadcrumbRect_.left + 12.0f, breadcrumbRect_.top,
                                               breadcrumbRect_.right - 12.0f, breadcrumbRect_.bottom);
        DrawTextClipped(ctx, textCaptionLeft_.Get(), DisplayScopeLabel(), emptyR,
                        renderer.SolidBrush(theme.textSecondary));
    }

    ctx->PopAxisAlignedClip();
}

void DiskMapView::RenderFolderTree(ID2D1DeviceContext* ctx,
                                   Renderer& renderer,
                                   const UiTheme& theme,
                                   IconCache* iconCache,
                                   bool darkTheme) {
    ctx->PushAxisAlignedClip(treePaneRect_, D2D1_ANTIALIAS_MODE_ALIASED);

    const TreeColLayout cols = ComputeTreeColumns();

    // Sticky column headers.
    ctx->FillRectangle(treeHeaderRect_, renderer.SolidBrush(theme.surfaceSubtle));
    ctx->DrawLine(D2D1::Point2F(treeHeaderRect_.left, treeHeaderRect_.bottom - 0.5f),
                  D2D1::Point2F(treeHeaderRect_.right, treeHeaderRect_.bottom - 0.5f),
                  renderer.SolidBrush(theme.dividerSubtle), 1.0f);

    auto drawHeaderCell = [&](int colIdx, const D2D1_RECT_F& r, std::wstring_view label, bool rightAlign) {
        if (RectWidth(r) < 12.0f) return;
        if (hoveredTreeHeaderCol_ == colIdx) {
            ctx->FillRectangle(r, renderer.SolidBrush(theme.hoverOverlay));
        }
        std::wstring text(label);
        if (static_cast<int>(sortCol_) == colIdx) {
            text += sortAsc_ ? L" ▲" : L" ▼";
        }
        const D2D1_RECT_F padded = D2D1::RectF(r.left + 8.0f, r.top, r.right - 8.0f, r.bottom);
        IDWriteTextFormat* fmt = rightAlign ? textCaptionRight_.Get() : textCaptionSemiboldLeft_.Get();
        const D2D1_COLOR_F fg = (static_cast<int>(sortCol_) == colIdx) ? theme.text : theme.textSecondary;
        DrawTextClipped(ctx, fmt, text, padded, renderer.SolidBrush(fg));
        ctx->DrawLine(D2D1::Point2F(r.right - 0.5f, r.top + 6.0f),
                      D2D1::Point2F(r.right - 0.5f, r.bottom - 6.0f),
                      renderer.SolidBrush(theme.dividerSubtle), 1.0f);
    };

    drawHeaderCell(static_cast<int>(TreeSortColumn::Name), cols.name, L"Name", false);
    drawHeaderCell(static_cast<int>(TreeSortColumn::PercentOfParent), cols.percent, L"% of Parent", true);
    drawHeaderCell(static_cast<int>(TreeSortColumn::Size), cols.size, L"Size", true);
    if (cols.showOnDisk) {
        drawHeaderCell(static_cast<int>(TreeSortColumn::OnDisk), cols.onDisk, L"On Disk", true);
    }
    if (cols.showItems) {
        drawHeaderCell(static_cast<int>(TreeSortColumn::Items), cols.items, L"Items", true);
    }
    if (cols.showFiles) {
        drawHeaderCell(static_cast<int>(TreeSortColumn::Files), cols.files, L"Files", true);
    }
    if (cols.showFolders) {
        drawHeaderCell(static_cast<int>(TreeSortColumn::Folders), cols.folders, L"Folders", true);
    }

    // Virtualized tree rows.
    ctx->PushAxisAlignedClip(treeViewportRect_, D2D1_ANTIALIAS_MODE_ALIASED);

    const float vpTop = treeViewportRect_.top;
    const float vpH = RectHeight(treeViewportRect_);
    const size_t totalRows = visibleRows_.size();
    const size_t firstRow = static_cast<size_t>((std::max)(0.0f, std::floor(treeScrollbar_.scrollY / kTreeRowHeight)));
    const size_t lastRow = (std::min)(
        totalRows,
        static_cast<size_t>(std::ceil((treeScrollbar_.scrollY + vpH) / kTreeRowHeight)) + 1u);

    const float rowRight = treeViewportRect_.right - (treeScrollbar_.Visible() ? ScrollbarState::kTrackHitWidth : 2.0f);

    for (size_t i = firstRow; i < lastRow; ++i) {
        const VisibleTreeRow& row = visibleRows_[i];
        if (row.nodeIdx >= tree_->nodes.size()) {
            continue;
        }
        const StorageNode& node = tree_->nodes[row.nodeIdx];

        const float y = vpTop + static_cast<float>(i) * kTreeRowHeight - treeScrollbar_.scrollY;
        const D2D1_RECT_F rowRect = D2D1::RectF(treeViewportRect_.left + 2.0f, y + 1.0f,
                                                rowRight - 2.0f, y + kTreeRowHeight - 1.0f);

        const bool isSelected = (row.nodeIdx == selectedNodeIdx_);
        const bool isHovered = (static_cast<int>(i) == hoveredTreeRow_);
        const bool matchesExtSpotlight = (highlightExtId_ != 0 && !node.IsDir() && node.extId == highlightExtId_);

        if (isSelected) {
            UiFillRoundedRect(ctx, rowRect, renderer.SolidBrush(theme.selectionFill), 4.0f);
            UiDrawRoundedRect(ctx, rowRect, renderer.SolidBrush(theme.selectionStroke), 4.0f, 1.0f);
        } else if (isHovered) {
            UiFillRoundedRect(ctx, rowRect, renderer.SolidBrush(theme.hoverOverlay), 4.0f);
        } else if (matchesExtSpotlight) {
            UiFillRoundedRect(ctx, rowRect, renderer.SolidBrush(WithAlpha(theme.accent, 0.10f)), 4.0f);
        }

        // Indentation + expand chevron + real shell icon + name.
        const float indent = static_cast<float>((std::min)(static_cast<uint16_t>(12), row.depth)) * 16.0f;
        float x = cols.name.left + 6.0f + indent;

        if (row.hasChildren) {
            const D2D1_RECT_F chevR = D2D1::RectF(x, y, x + 16.0f, y + kTreeRowHeight);
            DrawTextClipped(ctx, renderer.GetTextFormat(TextStyle::Icon10),
                            row.isExpanded ? kGlyphChevronDown : kGlyphChevronRight,
                            chevR, renderer.SolidBrush(theme.textSecondary));
        }
        x += 18.0f;

        const float iconSize = 15.0f;
        const float iconTop = y + (kTreeRowHeight - iconSize) * 0.5f;
        const D2D1_RECT_F iconR = D2D1::RectF(x, iconTop, x + iconSize, iconTop + iconSize);
        bool drewIcon = false;
        if (iconCache) {
            const std::wstring key = node.IsDir()
                                         ? std::wstring(FolderKey())
                                         : IconKeyForExtension(std::wstring(tree_->ExtensionOf(node.extId)));
            ComPtr<ID2D1Bitmap1> bmp;
            if (iconCache->Get(ctx, key, &bmp) && bmp) {
                ctx->DrawBitmap(bmp.Get(), iconR, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
                drewIcon = true;
            } else {
                iconCache->Prefetch(key);
            }
        }
        if (!drewIcon) {
            const D2D1_COLOR_F glyphColor = node.IsDir()
                                                ? theme.folderGlyph
                                                : CushionTreemap::CategoryColor(node.categoryIndex, darkTheme, colorblindSafe_);
            DrawTextClipped(ctx, renderer.GetTextFormat(TextStyle::Icon14),
                            node.IsDir() ? kGlyphFolder : kGlyphFile,
                            D2D1::RectF(x - 1.0f, y, x + iconSize + 1.0f, y + kTreeRowHeight),
                            renderer.SolidBrush(glyphColor));
        }
        x += iconSize + 6.0f;

        // Optional inline cloud / sparse badge on right edge of Name column.
        float nameRight = cols.name.right - 6.0f;
        if (node.IsCloudPlaceholder() && nameRight - x > 86.0f) {
            const D2D1_RECT_F badgeR = D2D1::RectF(nameRight - 46.0f, y + 6.0f, nameRight, y + kTreeRowHeight - 6.0f);
            UiFillRoundedRect(ctx, badgeR, renderer.SolidBrush(WithAlpha(theme.info, 0.16f)), 3.0f);
            DrawTextClipped(ctx, textCaptionCenter_.Get(), L"Cloud", badgeR, renderer.SolidBrush(theme.info));
            nameRight -= 52.0f;
        } else if (node.IsSparseOrCompressed() && !node.IsDir() && nameRight - x > 92.0f) {
            const D2D1_RECT_F badgeR = D2D1::RectF(nameRight - 52.0f, y + 6.0f, nameRight, y + kTreeRowHeight - 6.0f);
            UiFillRoundedRect(ctx, badgeR, renderer.SolidBrush(WithAlpha(theme.success, 0.16f)), 3.0f);
            DrawTextClipped(ctx, textCaptionCenter_.Get(), L"Sparse", badgeR, renderer.SolidBrush(theme.success));
            nameRight -= 58.0f;
        }

        const std::wstring_view displayName =
            (row.nodeIdx == 0 && !tree_->rootPath.empty()) ? std::wstring_view(tree_->rootPath) : tree_->NameOf(row.nodeIdx);
        const D2D1_RECT_F nameR = D2D1::RectF(x, y, nameRight, y + kTreeRowHeight);
        IDWriteTextFormat* nameFmt = node.IsDir() ? textBodySemiboldLeft_.Get() : textBodyLeft_.Get();
        DrawTextClipped(ctx, nameFmt, displayName, nameR, renderer.SolidBrush(theme.text));

        // Inline Fluent 2 proportional % of Parent progress bar behind percentage text.
        const D2D1_RECT_F barBg = D2D1::RectF(cols.percent.left + 8.0f, y + 5.0f,
                                              cols.percent.right - 8.0f, y + kTreeRowHeight - 5.0f);
        UiFillRoundedRect(ctx, barBg, renderer.SolidBrush(WithAlpha(theme.surfaceSubtle, darkTheme ? 0.70f : 0.85f)), 4.0f);
        const float fillW = RectWidth(barBg) * std::clamp(row.percentOfParent / 100.0f, 0.0f, 1.0f);
        if (fillW >= 1.5f) {
            const D2D1_COLOR_F barColor = node.IsDir()
                                              ? theme.accent
                                              : CushionTreemap::ExtensionColor(
                                                    tree_->ExtensionOf(node.extId), node.categoryIndex,
                                                    darkTheme, colorblindSafe_, colorByExtension_);
            const D2D1_RECT_F barFill = D2D1::RectF(barBg.left, barBg.top, barBg.left + fillW, barBg.bottom);
            UiFillRoundedRect(ctx, barFill, renderer.SolidBrush(WithAlpha(barColor, darkTheme ? 0.34f : 0.28f)), 4.0f);
        }
        const D2D1_RECT_F pctTextR = D2D1::RectF(barBg.left + 4.0f, y, barBg.right - 5.0f, y + kTreeRowHeight);
        DrawTextClipped(ctx, textCaptionRight_.Get(), FormatPercent(row.percentOfParent), pctTextR,
                        renderer.SolidBrush(theme.text));

        // Tabular numeric columns.
        auto drawNumCell = [&](const D2D1_RECT_F& colR, const std::wstring& txt, D2D1_COLOR_F color) {
            const D2D1_RECT_F cellR = D2D1::RectF(colR.left + 6.0f, y, colR.right - 8.0f, y + kTreeRowHeight);
            DrawTextClipped(ctx, textCaptionRight_.Get(), txt, cellR, renderer.SolidBrush(color));
        };

        drawNumCell(cols.size, FormatSize(node.logicalBytes), useAllocated_ ? theme.textSecondary : theme.text);

        if (cols.showOnDisk) {
            const uint64_t alloc = node.IsAllocatedKnown() ? node.allocatedBytes : node.logicalBytes;
            const D2D1_COLOR_F allocCol = node.IsCloudPlaceholder()
                                              ? theme.info
                                              : (useAllocated_ ? theme.text : theme.textSecondary);
            drawNumCell(cols.onDisk, FormatSize(alloc), allocCol);
        }
        if (cols.showItems) {
            const uint64_t items = node.IsDir()
                                       ? (static_cast<uint64_t>(node.fileCount) + static_cast<uint64_t>(node.folderCount))
                                       : 0ULL;
            drawNumCell(cols.items, node.IsDir() ? FormatCount(items) : L"—", theme.textSecondary);
        }
        if (cols.showFiles) {
            drawNumCell(cols.files, node.IsDir() ? FormatCount(node.fileCount) : L"—", theme.textSecondary);
        }
        if (cols.showFolders) {
            drawNumCell(cols.folders, node.IsDir() ? FormatCount(node.folderCount) : L"—", theme.textSecondary);
        }
    }

    treeScrollbar_.Render(ctx, renderer, theme);
    ctx->PopAxisAlignedClip();
    ctx->PopAxisAlignedClip();
}

void DiskMapView::RenderExtensionLegend(ID2D1DeviceContext* ctx,
                                        Renderer& renderer,
                                        const UiTheme& theme,
                                        bool darkTheme) {
    ctx->PushAxisAlignedClip(legendPaneRect_, D2D1_ANTIALIAS_MODE_ALIASED);

    // Left vertical hairline divider.
    ctx->DrawLine(D2D1::Point2F(legendPaneRect_.left + 0.5f, legendPaneRect_.top),
                  D2D1::Point2F(legendPaneRect_.left + 0.5f, legendPaneRect_.bottom),
                  renderer.SolidBrush(theme.dividerSubtle), 1.0f);

    // Sticky header.
    ctx->FillRectangle(legendHeaderRect_, renderer.SolidBrush(theme.surfaceSubtle));
    ctx->DrawLine(D2D1::Point2F(legendHeaderRect_.left, legendHeaderRect_.bottom - 0.5f),
                  D2D1::Point2F(legendHeaderRect_.right, legendHeaderRect_.bottom - 0.5f),
                  renderer.SolidBrush(theme.dividerSubtle), 1.0f);

    const std::wstring headerTitle = L"File Types (" + FormatCount(sortedExtensions_.size()) + L")";
    const D2D1_RECT_F titleR = D2D1::RectF(legendHeaderRect_.left + 10.0f, legendHeaderRect_.top,
                                           legendHeaderRect_.right - 56.0f, legendHeaderRect_.bottom);
    DrawTextClipped(ctx, textCaptionSemiboldLeft_.Get(), headerTitle, titleR,
                    renderer.SolidBrush(theme.textSecondary));

    extClearRect_ = {};
    if (highlightExtId_ != 0) {
        extClearRect_ = D2D1::RectF(legendHeaderRect_.right - 50.0f, legendHeaderRect_.top + 5.0f,
                                    legendHeaderRect_.right - 8.0f, legendHeaderRect_.bottom - 5.0f);
        UiFillRoundedRect(ctx, extClearRect_,
                          renderer.SolidBrush(extClearHovered_ ? WithAlpha(theme.accent, 0.24f)
                                                               : WithAlpha(theme.accent, 0.14f)),
                          4.0f);
        DrawTextClipped(ctx, textCaptionCenter_.Get(), L"Clear", extClearRect_,
                        renderer.SolidBrush(theme.accent));
    }

    // Virtualized extension rows.
    ctx->PushAxisAlignedClip(legendViewportRect_, D2D1_ANTIALIAS_MODE_ALIASED);

    uint64_t totalExtBytes = 0;
    if (tree_ && !tree_->Empty()) {
        totalExtBytes = tree_->MetricBytes(0, useAllocated_);
    }

    const float vpTop = legendViewportRect_.top;
    const float vpH = RectHeight(legendViewportRect_);
    const size_t totalRows = sortedExtensions_.size();
    const size_t firstRow = static_cast<size_t>((std::max)(0.0f, std::floor(extScrollbar_.scrollY / kLegendRowHeight)));
    const size_t lastRow = (std::min)(
        totalRows,
        static_cast<size_t>(std::ceil((extScrollbar_.scrollY + vpH) / kLegendRowHeight)) + 1u);
    const float rowRight = legendViewportRect_.right - (extScrollbar_.Visible() ? ScrollbarState::kTrackHitWidth : 4.0f);

    for (size_t i = firstRow; i < lastRow; ++i) {
        const ExtensionSummary& es = sortedExtensions_[i];
        const float y = vpTop + static_cast<float>(i) * kLegendRowHeight - extScrollbar_.scrollY;
        const D2D1_RECT_F rowR = D2D1::RectF(legendViewportRect_.left + 4.0f, y + 1.0f,
                                             rowRight - 2.0f, y + kLegendRowHeight - 1.0f);

        const bool isActive = (highlightExtId_ != 0 && es.extId == highlightExtId_);
        const bool isHovered = (static_cast<int>(i) == hoveredExtRow_);
        if (isActive) {
            UiFillRoundedRect(ctx, rowR, renderer.SolidBrush(theme.selectionFill), 4.0f);
            UiDrawRoundedRect(ctx, rowR, renderer.SolidBrush(theme.selectionStroke), 4.0f, 1.0f);
        } else if (isHovered) {
            UiFillRoundedRect(ctx, rowR, renderer.SolidBrush(theme.hoverOverlay), 4.0f);
        }

        const std::wstring_view extView = tree_->ExtensionOf(es.extId);
        const D2D1_COLOR_F swatchColor = CushionTreemap::ExtensionColor(
            extView, es.categoryIndex, darkTheme, colorblindSafe_, colorByExtension_);
        const D2D1_RECT_F swatchR = D2D1::RectF(rowR.left + 6.0f, y + 9.0f,
                                                rowR.left + 16.0f, y + 19.0f);
        UiFillRoundedRect(ctx, swatchR, renderer.SolidBrush(swatchColor), 3.0f);

        const std::wstring extLabel = extView.empty() ? std::wstring(L"(no ext)") : std::wstring(extView);
        const uint64_t bytes = useAllocated_ ? es.allocatedBytes : es.logicalBytes;
        const float pct = totalExtBytes > 0
                              ? static_cast<float>((static_cast<double>(bytes) / static_cast<double>(totalExtBytes)) * 100.0)
                              : 0.0f;

        const D2D1_RECT_F nameR = D2D1::RectF(rowR.left + 22.0f, y + 2.0f, rowR.right - 92.0f, y + 18.0f);
        DrawTextClipped(ctx, textCaptionSemiboldLeft_.Get(), extLabel, nameR, renderer.SolidBrush(theme.text));

        const D2D1_RECT_F sizeR = D2D1::RectF(rowR.right - 92.0f, y + 2.0f, rowR.right - 6.0f, y + 18.0f);
        DrawTextClipped(ctx, textCaptionRight_.Get(), FormatSize(bytes), sizeR,
                        renderer.SolidBrush(theme.text));

        const std::wstring sub = FormatPercent(pct) + L" · " + FormatCount(es.fileCount);
        const D2D1_RECT_F subR = D2D1::RectF(rowR.left + 22.0f, y + 16.0f, rowR.right - 6.0f, y + 28.0f);
        DrawTextClipped(ctx, textCaptionLeft_.Get(), sub, subR, renderer.SolidBrush(theme.textTertiary));

        // Subtle proportional progress hairline along row bottom.
        const float barMaxW = (std::max)(0.0f, RectWidth(rowR) - 28.0f);
        const float barW = barMaxW * std::clamp(pct / 100.0f, 0.0f, 1.0f);
        if (barW >= 2.0f) {
            ctx->FillRectangle(D2D1::RectF(rowR.left + 22.0f, rowR.bottom - 2.0f,
                                           rowR.left + 22.0f + barW, rowR.bottom - 0.5f),
                               renderer.SolidBrush(WithAlpha(swatchColor, 0.55f)));
        }
    }

    extScrollbar_.Render(ctx, renderer, theme);
    ctx->PopAxisAlignedClip();
    ctx->PopAxisAlignedClip();
}

void DiskMapView::RenderSplitter(ID2D1DeviceContext* ctx,
                                 Renderer& renderer,
                                 const UiTheme& theme) {
    ctx->FillRectangle(splitterRect_, renderer.SolidBrush(theme.surfaceSubtle));
    const float midY = (splitterRect_.top + splitterRect_.bottom) * 0.5f;
    ctx->DrawLine(D2D1::Point2F(splitterRect_.left, midY),
                  D2D1::Point2F(splitterRect_.right, midY),
                  renderer.SolidBrush(splitterDragging_ ? theme.accent : theme.dividerSubtle),
                  splitterDragging_ ? 1.5f : 1.0f);

    const float midX = (splitterRect_.left + splitterRect_.right) * 0.5f;
    const D2D1_RECT_F grip = D2D1::RectF(midX - 20.0f, midY - 1.5f, midX + 20.0f, midY + 1.5f);
    const D2D1_COLOR_F gripColor = splitterDragging_ ? theme.accent
                                                     : (splitterHovered_ ? theme.textSecondary : theme.border);
    UiFillRoundedRect(ctx, grip, renderer.SolidBrush(gripColor), 1.5f);
}

void DiskMapView::RenderTreemapPane(ID2D1DeviceContext* ctx,
                                    Renderer& renderer,
                                    const UiTheme& theme,
                                    bool darkTheme) {
    if (RectWidth(treemapRect_) < 4.0f || RectHeight(treemapRect_) < 4.0f) {
        return;
    }

    ctx->PushAxisAlignedClip(treemapRect_, D2D1_ANTIALIAS_MODE_ALIASED);

    // Ensure offscreen cushion bitmap is baked (debounced during live resize).
    RebakeIfNeeded(ctx, renderer.DpiScale(), darkTheme);

    if (treemapBitmap_) {
        ctx->DrawBitmap(treemapBitmap_.Get(), treemapRect_, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
    } else {
        ctx->FillRectangle(treemapRect_, renderer.SolidBrush(theme.background));
        DrawTextClipped(ctx, textBodyCenter_.Get(), L"No files with non-zero size in this folder.",
                        treemapRect_, renderer.SolidBrush(theme.textSecondary));
    }

    // 120 FPS Direct2D Vector Overlay: Selected node outline.
    if (selectedNodeIdx_ != UINT32_MAX && selectedNodeIdx_ != zoomRootIdx_) {
        D2D1_RECT_F rawSel{};
        if (treemap_.TryGetNodeRect(selectedNodeIdx_, rawSel)) {
            const D2D1_RECT_F selR = MapTreemapRectToDip(rawSel);
            if (RectWidth(selR) >= 1.0f && RectHeight(selR) >= 1.0f) {
                const D2D1_COLOR_F halo = darkTheme ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.65f)
                                                    : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.75f);
                ctx->DrawRectangle(selR, renderer.SolidBrush(halo), 4.0f);
                ctx->DrawRectangle(selR, renderer.SolidBrush(theme.accent), 2.0f);
            }
        }
    }

    // 120 FPS Direct2D Vector Overlay: Hovered tile + dashed parent folder outline.
    if (pointerInTreemap_ && hoveredHit_.hit) {
        if (hoveredHit_.parentNodeIdx != zoomRootIdx_ &&
            hoveredHit_.parentRect.right > hoveredHit_.parentRect.left + 2.0f) {
            const D2D1_RECT_F parentR = MapTreemapRectToDip(hoveredHit_.parentRect);
            const D2D1_COLOR_F parentStroke = darkTheme
                                                  ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.55f)
                                                  : D2D1::ColorF(0.10f, 0.14f, 0.22f, 0.50f);
            ctx->DrawRectangle(parentR, renderer.SolidBrush(parentStroke), 1.5f,
                               dashedStrokeStyle_.Get());
        }

        const D2D1_RECT_F tileR = MapTreemapRectToDip(hoveredHit_.tileRect);
        const D2D1_COLOR_F hoverHalo = darkTheme ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.55f)
                                                 : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.75f);
        const D2D1_COLOR_F hoverStroke = darkTheme ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f)
                                                   : theme.accent;
        ctx->DrawRectangle(tileR, renderer.SolidBrush(hoverHalo), 3.5f);
        ctx->DrawRectangle(tileR, renderer.SolidBrush(hoverStroke), 2.0f);

        RenderTreemapTooltip(ctx, renderer, theme, darkTheme);
    }

    ctx->PopAxisAlignedClip();
}

void DiskMapView::RenderTreemapTooltip(ID2D1DeviceContext* ctx,
                                       Renderer& renderer,
                                       const UiTheme& theme,
                                       bool darkTheme) {
    if (!tree_ || tree_->Empty() || !hoveredHit_.hit) {
        return;
    }

    const uint32_t displayIdx = hoveredHit_.isAggregated ? hoveredHit_.parentNodeIdx : hoveredHit_.nodeIdx;
    if (displayIdx >= tree_->nodes.size()) {
        return;
    }

    const bool cacheHit = cachedTooltip_.valid &&
                          cachedTooltip_.treeGeneration == treeGeneration_ &&
                          cachedTooltip_.zoomRootIdx == zoomRootIdx_ &&
                          cachedTooltip_.tileIndex == hoveredHit_.tileIndex &&
                          cachedTooltip_.displayIdx == displayIdx &&
                          cachedTooltip_.isAggregated == hoveredHit_.isAggregated &&
                          cachedTooltip_.useAllocated == useAllocated_ &&
                          cachedTooltip_.darkTheme == darkTheme &&
                          cachedTooltip_.colorblindSafe == colorblindSafe_ &&
                          cachedTooltip_.colorByExtension == colorByExtension_;

    if (!cacheHit) {
        const StorageNode& node = tree_->nodes[displayIdx];
        const TreemapLeafTile* leaf = (hoveredHit_.tileIndex < treemap_.LeafTiles().size())
                                          ? &treemap_.LeafTiles()[hoveredHit_.tileIndex]
                                          : nullptr;

        if (hoveredHit_.isAggregated) {
            cachedTooltip_.title = FormatCount(hoveredHit_.aggregatedCount) + L" small items in " +
                                   std::wstring(tree_->NameOf(displayIdx));
        } else {
            cachedTooltip_.title = std::wstring(tree_->NameOf(displayIdx));
        }

        if (hoveredHit_.isAggregated) {
            cachedTooltip_.badge = L"Collapsed";
            cachedTooltip_.swatchColor = theme.textSecondary;
        } else if (node.IsDir()) {
            cachedTooltip_.badge = L"Folder";
            cachedTooltip_.swatchColor = theme.folderGlyph;
        } else {
            const std::wstring_view ext = tree_->ExtensionOf(node.extId);
            cachedTooltip_.badge = StorageTree::CategoryLabel(node.categoryIndex);
            if (!ext.empty()) {
                cachedTooltip_.badge += L" · ";
                cachedTooltip_.badge.append(ext.data(), ext.size());
            }
            cachedTooltip_.swatchColor = CushionTreemap::ExtensionColor(ext, node.categoryIndex, darkTheme,
                                                                        colorblindSafe_, colorByExtension_);
        }

        cachedTooltip_.relPath = BuildRelativePath(*tree_, zoomRootIdx_, displayIdx);
        const uint64_t logicalBytes = hoveredHit_.isAggregated && leaf ? leaf->bytes : node.logicalBytes;
        const uint64_t allocBytes = hoveredHit_.isAggregated
                                        ? logicalBytes
                                        : (node.IsAllocatedKnown() ? node.allocatedBytes : node.logicalBytes);

        uint64_t parentBytes = 0;
        if (hoveredHit_.parentNodeIdx < tree_->nodes.size()) {
            parentBytes = tree_->MetricBytes(hoveredHit_.parentNodeIdx, useAllocated_);
        }
        const uint64_t metricBytes = hoveredHit_.isAggregated
                                         ? logicalBytes
                                         : tree_->MetricBytes(displayIdx, useAllocated_);
        const float pctOfParent = parentBytes > 0
                                      ? static_cast<float>((static_cast<double>(metricBytes) / static_cast<double>(parentBytes)) * 100.0)
                                      : 100.0f;

        std::wstring onDiskStr = FormatSize(allocBytes);
        if (!hoveredHit_.isAggregated && node.IsCloudPlaceholder()) {
            onDiskStr += L" (Cloud-only)";
        } else if (!hoveredHit_.isAggregated && node.IsSparseOrCompressed() && allocBytes < logicalBytes) {
            onDiskStr += L" (Sparse/Compressed)";
        }

        cachedTooltip_.metricsLine = L"Size: " + FormatSize(logicalBytes) +
                                     L"   ·   On disk: " + onDiskStr +
                                     L"   ·   " + FormatPercent(pctOfParent) + L" of parent";
        cachedTooltip_.titleEstW = EstimateTextWidth(cachedTooltip_.title, 13.0f, true);
        cachedTooltip_.badgeEstW = EstimateTextWidth(cachedTooltip_.badge, 11.5f, true);
        cachedTooltip_.metricsEstW = EstimateTextWidth(cachedTooltip_.metricsLine, 11.5f);
        cachedTooltip_.treeGeneration = treeGeneration_;
        cachedTooltip_.zoomRootIdx = zoomRootIdx_;
        cachedTooltip_.tileIndex = hoveredHit_.tileIndex;
        cachedTooltip_.displayIdx = displayIdx;
        cachedTooltip_.isAggregated = hoveredHit_.isAggregated;
        cachedTooltip_.useAllocated = useAllocated_;
        cachedTooltip_.darkTheme = darkTheme;
        cachedTooltip_.colorblindSafe = colorblindSafe_;
        cachedTooltip_.colorByExtension = colorByExtension_;
        cachedTooltip_.valid = true;
    }

    const std::wstring& title = cachedTooltip_.title;
    const std::wstring& badge = cachedTooltip_.badge;
    const std::wstring& relPath = cachedTooltip_.relPath;
    const std::wstring& metricsLine = cachedTooltip_.metricsLine;
    const D2D1_COLOR_F swatchColor = cachedTooltip_.swatchColor;
    constexpr std::wstring_view hintLine = L"Click to select in tree  ·  Double-click to zoom";

    const float cardW = std::clamp(
        (std::max)(cachedTooltip_.metricsEstW + 32.0f,
                   cachedTooltip_.titleEstW + cachedTooltip_.badgeEstW + 56.0f),
        270.0f,
        (std::min)(430.0f, (std::max)(270.0f, RectWidth(treemapRect_) - 16.0f)));
    const float cardH = 92.0f;

    // Position strictly relative to cursor, flipping before edges so center of large tiles stays unobstructed.
    float cardX = hoverMouseX_ + 16.0f;
    float cardY = hoverMouseY_ + 18.0f;
    if (cardX + cardW > treemapRect_.right - 8.0f) {
        cardX = hoverMouseX_ - cardW - 14.0f;
    }
    if (cardY + cardH > treemapRect_.bottom - 8.0f) {
        cardY = hoverMouseY_ - cardH - 14.0f;
    }
    cardX = std::clamp(cardX, treemapRect_.left + 8.0f, (std::max)(treemapRect_.left + 8.0f, treemapRect_.right - cardW - 8.0f));
    cardY = std::clamp(cardY, treemapRect_.top + 8.0f, (std::max)(treemapRect_.top + 8.0f, treemapRect_.bottom - cardH - 8.0f));

    const D2D1_RECT_F cardR = D2D1::RectF(cardX, cardY, cardX + cardW, cardY + cardH);

    // Subtle elevation shadow + crisp Fluent 2 card.
    const D2D1_RECT_F shadowR = D2D1::RectF(cardR.left + 1.0f, cardR.top + 3.0f,
                                            cardR.right + 1.0f, cardR.bottom + 5.0f);
    UiFillRoundedRect(ctx, shadowR,
                      renderer.SolidBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, darkTheme ? 0.42f : 0.16f)), 8.0f);
    UiFillRoundedRect(ctx, cardR,
                      renderer.SolidBrush(WithAlpha(theme.surfaceElevated, 0.96f)), 8.0f);
    UiDrawRoundedRect(ctx, cardR, renderer.SolidBrush(theme.border), 8.0f, 1.0f);

    // Row 1: Swatch + Filename + Badge.
    const float badgeW = std::clamp(cachedTooltip_.badgeEstW + 14.0f, 48.0f, 148.0f);
    const D2D1_RECT_F swatchR = D2D1::RectF(cardR.left + 12.0f, cardR.top + 13.0f,
                                            cardR.left + 22.0f, cardR.top + 23.0f);
    UiFillRoundedRect(ctx, swatchR, renderer.SolidBrush(swatchColor), 3.0f);

    const D2D1_RECT_F badgeR = D2D1::RectF(cardR.right - 10.0f - badgeW, cardR.top + 9.0f,
                                           cardR.right - 10.0f, cardR.top + 27.0f);
    UiFillRoundedRect(ctx, badgeR, renderer.SolidBrush(WithAlpha(swatchColor, darkTheme ? 0.22f : 0.16f)), 4.0f);
    DrawTextClipped(ctx, textCaptionCenter_.Get(), badge, badgeR,
                    renderer.SolidBrush(theme.text));

    const D2D1_RECT_F titleR = D2D1::RectF(cardR.left + 28.0f, cardR.top + 8.0f,
                                           badgeR.left - 8.0f, cardR.top + 28.0f);
    DrawTextClipped(ctx, textBodySemiboldLeft_.Get(), title, titleR, renderer.SolidBrush(theme.text));

    // Row 2: Relative path.
    const D2D1_RECT_F pathR = D2D1::RectF(cardR.left + 12.0f, cardR.top + 29.0f,
                                          cardR.right - 12.0f, cardR.top + 45.0f);
    DrawTextClipped(ctx, textCaptionLeft_.Get(), relPath, pathR, renderer.SolidBrush(theme.textSecondary));

    // Hairline divider.
    ctx->DrawLine(D2D1::Point2F(cardR.left + 12.0f, cardR.top + 49.0f),
                  D2D1::Point2F(cardR.right - 12.0f, cardR.top + 49.0f),
                  renderer.SolidBrush(theme.dividerSubtle), 1.0f);

    // Row 3: Metrics.
    const D2D1_RECT_F metricsR = D2D1::RectF(cardR.left + 12.0f, cardR.top + 52.0f,
                                             cardR.right - 12.0f, cardR.top + 69.0f);
    DrawTextClipped(ctx, textCaptionSemiboldLeft_.Get(), metricsLine, metricsR,
                    renderer.SolidBrush(theme.text));

    // Row 4: Action hint.
    const D2D1_RECT_F hintR = D2D1::RectF(cardR.left + 12.0f, cardR.top + 70.0f,
                                          cardR.right - 12.0f, cardR.bottom - 6.0f);
    DrawTextClipped(ctx, textCaptionLeft_.Get(), hintLine, hintR, renderer.SolidBrush(theme.textTertiary));
}

void DiskMapView::RenderEmptyOrScanningOverlay(ID2D1DeviceContext* ctx,
                                               Renderer& renderer,
                                               const UiTheme& theme) {
    const float bodyTop = breadcrumbRect_.bottom;
    const float cx = (bounds_.left + bounds_.right) * 0.5f;
    const float cy = (bodyTop + bounds_.bottom) * 0.5f;

    const D2D1_RECT_F card = D2D1::RectF(cx - 210.0f, cy - 92.0f, cx + 210.0f, cy + 92.0f);
    UiFillRoundedRect(ctx, card, renderer.SolidBrush(theme.cardFill), 10.0f);
    UiDrawRoundedRect(ctx, card, renderer.SolidBrush(theme.cardStroke), 10.0f, 1.0f);

    const D2D1_RECT_F iconR = D2D1::RectF(cx - 24.0f, card.top + 18.0f, cx + 24.0f, card.top + 58.0f);
    DrawTextClipped(ctx, renderer.GetTextFormat(TextStyle::Icon24), kGlyphDrive, iconR,
                    renderer.SolidBrush(theme.accent));

    const std::wstring headline = scanning_
                                      ? (L"Scanning " + DisplayScopeLabel() + L"…")
                                      : L"Disk Map Visualizer";
    const D2D1_RECT_F headR = D2D1::RectF(card.left + 16.0f, card.top + 62.0f,
                                          card.right - 16.0f, card.top + 86.0f);
    DrawTextClipped(ctx, textBodyCenter_.Get(), headline, headR, renderer.SolidBrush(theme.text));

    const std::wstring sub = scanning_
                                 ? (FormatCount(scanFiles_) + L" files  ·  " +
                                    FormatCount(scanFolders_) + L" folders  ·  " +
                                    FormatSize(scanBytes_))
                                 : L"Scan a drive or folder to inspect space with a live cushion treemap.";
    const D2D1_RECT_F subR = D2D1::RectF(card.left + 18.0f, card.top + 88.0f,
                                         card.right - 18.0f, card.top + 112.0f);
    DrawTextClipped(ctx, textCaptionCenter_.Get(), sub, subR, renderer.SolidBrush(theme.textSecondary));

    if (scanning_) {
        // Animated indeterminate sweep bar.
        const D2D1_RECT_F track = D2D1::RectF(card.left + 44.0f, card.top + 118.0f,
                                              card.right - 44.0f, card.top + 122.0f);
        UiFillRoundedRect(ctx, track, renderer.SolidBrush(theme.surfaceSubtle), 2.0f);
        const float phase = static_cast<float>(GetTickCount64() % 1400ULL) / 1400.0f;
        const float segW = RectWidth(track) * 0.30f;
        const float segX = track.left + (RectWidth(track) - segW) * phase;
        UiFillRoundedRect(ctx, D2D1::RectF(segX, track.top, segX + segW, track.bottom),
                          renderer.SolidBrush(theme.accent), 2.0f);
    }

    emptyActionRect_ = D2D1::RectF(cx - 66.0f, card.bottom - 46.0f, cx + 66.0f, card.bottom - 16.0f);
    const D2D1_COLOR_F btnBg = scanning_
                                   ? (emptyActionHovered_ ? theme.controlHover : theme.controlFill)
                                   : (emptyActionHovered_ ? theme.accentHover : theme.accent);
    const D2D1_COLOR_F btnFg = scanning_ ? theme.text : theme.textOnAccent;
    UiFillRoundedRect(ctx, emptyActionRect_, renderer.SolidBrush(btnBg), 5.0f);
    if (scanning_) {
        UiDrawRoundedRect(ctx, emptyActionRect_, renderer.SolidBrush(theme.controlStroke), 5.0f, 1.0f);
    }
    DrawTextClipped(ctx, textBodyCenter_.Get(), scanning_ ? L"Cancel" : L"Scan Now",
                    emptyActionRect_, renderer.SolidBrush(btnFg));
}

// ===========================================================================
// Coordinate Mapping Helpers
// ===========================================================================

D2D1_RECT_F DiskMapView::MapTreemapRectToDip(const D2D1_RECT_F& rawRect) const noexcept {
    const float tw = treemap_.Width();
    const float th = treemap_.Height();
    if (tw <= 0.0f || th <= 0.0f) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
    const float sx = RectWidth(treemapRect_) / tw;
    const float sy = RectHeight(treemapRect_) / th;
    return D2D1::RectF(
        treemapRect_.left + rawRect.left * sx,
        treemapRect_.top + rawRect.top * sy,
        treemapRect_.left + rawRect.right * sx,
        treemapRect_.top + rawRect.bottom * sy);
}

bool DiskMapView::MapDipToTreemapCoords(float xDip, float yDip, float& outTx, float& outTy) const noexcept {
    const float w = RectWidth(treemapRect_);
    const float h = RectHeight(treemapRect_);
    if (!RectContainsPoint(treemapRect_, xDip, yDip) || w <= 0.0f || h <= 0.0f ||
        treemap_.Width() <= 0.0f || treemap_.Height() <= 0.0f) {
        return false;
    }
    outTx = ((xDip - treemapRect_.left) / w) * treemap_.Width();
    outTy = ((yDip - treemapRect_.top) / h) * treemap_.Height();
    return true;
}

// ===========================================================================
// Input Handling (DIP Coordinates)
// ===========================================================================

bool DiskMapView::OnMouseMove(float xDip, float yDip) {
    bool dirty = false;

    if (splitterDragging_) {
        const float bodyTop = breadcrumbRect_.bottom;
        const float bodyH = (std::max)(1.0f, bounds_.bottom - bodyTop);
        const float nextRatio = std::clamp((yDip - bodyTop) / bodyH, 0.20f, 0.80f);
        if (std::fabs(nextRatio - splitRatio_) > 0.001f) {
            splitRatio_ = nextRatio;
            UpdateSubRects();
            dirty = true;
        }
        return dirty;
    }

    if (treeScrollbar_.dragging) {
        return treeScrollbar_.OnMouseMove(xDip, yDip);
    }
    if (extScrollbar_.dragging) {
        return extScrollbar_.OnMouseMove(xDip, yDip);
    }

    // Header buttons hover.
    HeaderButton::Id nextHeaderHover = HeaderButton::Id::None;
    if (RectContainsPoint(headerRect_, xDip, yDip)) {
        for (const HeaderButton& btn : headerButtons_) {
            if (btn.enabled && RectContainsPoint(btn.rect, xDip, yDip)) {
                nextHeaderHover = btn.id;
                break;
            }
        }
    }
    if (nextHeaderHover != hoveredHeaderBtn_) {
        hoveredHeaderBtn_ = nextHeaderHover;
        dirty = true;
    }

    // Breadcrumb hover.
    int nextBcHover = -1;
    bool nextBcClear = false;
    if (RectContainsPoint(breadcrumbRect_, xDip, yDip)) {
        for (size_t i = 0; i < breadcrumbs_.size(); ++i) {
            if (RectContainsPoint(breadcrumbs_[i].rect, xDip, yDip)) {
                nextBcHover = static_cast<int>(i);
                break;
            }
        }
        nextBcClear = RectWidth(breadcrumbClearFilterRect_) > 1.0f &&
                      RectContainsPoint(breadcrumbClearFilterRect_, xDip, yDip);
    }
    if (nextBcHover != hoveredBreadcrumb_ || nextBcClear != breadcrumbClearHovered_) {
        hoveredBreadcrumb_ = nextBcHover;
        breadcrumbClearHovered_ = nextBcClear;
        dirty = true;
    }

    // Empty/scanning CTA hover.
    if (!tree_ || tree_->Empty()) {
        const bool nextEmpty = RectContainsPoint(emptyActionRect_, xDip, yDip);
        if (nextEmpty != emptyActionHovered_) {
            emptyActionHovered_ = nextEmpty;
            dirty = true;
        }
        return dirty;
    }

    // Splitter hover.
    const bool nextSplitHover = RectContainsPoint(splitterRect_, xDip, yDip);
    if (nextSplitHover != splitterHovered_) {
        splitterHovered_ = nextSplitHover;
        dirty = true;
    }

    // Scrollbars hover.
    if (treeScrollbar_.OnMouseMove(xDip, yDip)) dirty = true;
    if (extScrollbar_.OnMouseMove(xDip, yDip)) dirty = true;

    // Tree column header hover.
    int nextTreeHeaderHover = -1;
    if (RectContainsPoint(treeHeaderRect_, xDip, yDip)) {
        const TreeColLayout cols = ComputeTreeColumns();
        if (RectContainsPoint(cols.name, xDip, yDip)) nextTreeHeaderHover = static_cast<int>(TreeSortColumn::Name);
        else if (RectContainsPoint(cols.percent, xDip, yDip)) nextTreeHeaderHover = static_cast<int>(TreeSortColumn::PercentOfParent);
        else if (RectContainsPoint(cols.size, xDip, yDip)) nextTreeHeaderHover = static_cast<int>(TreeSortColumn::Size);
        else if (cols.showOnDisk && RectContainsPoint(cols.onDisk, xDip, yDip)) nextTreeHeaderHover = static_cast<int>(TreeSortColumn::OnDisk);
        else if (cols.showItems && RectContainsPoint(cols.items, xDip, yDip)) nextTreeHeaderHover = static_cast<int>(TreeSortColumn::Items);
        else if (cols.showFiles && RectContainsPoint(cols.files, xDip, yDip)) nextTreeHeaderHover = static_cast<int>(TreeSortColumn::Files);
        else if (cols.showFolders && RectContainsPoint(cols.folders, xDip, yDip)) nextTreeHeaderHover = static_cast<int>(TreeSortColumn::Folders);
    }
    if (nextTreeHeaderHover != hoveredTreeHeaderCol_) {
        hoveredTreeHeaderCol_ = nextTreeHeaderHover;
        dirty = true;
    }

    // Tree row hover.
    int nextTreeRow = -1;
    if (RectContainsPoint(treeViewportRect_, xDip, yDip) && !treeScrollbar_.HitTestTrack(xDip, yDip)) {
        const float relY = (yDip - treeViewportRect_.top) + treeScrollbar_.scrollY;
        const int idx = static_cast<int>(std::floor(relY / kTreeRowHeight));
        if (idx >= 0 && idx < static_cast<int>(visibleRows_.size())) {
            nextTreeRow = idx;
        }
    }
    if (nextTreeRow != hoveredTreeRow_) {
        hoveredTreeRow_ = nextTreeRow;
        dirty = true;
    }

    // Extension legend hover.
    bool nextExtClear = RectWidth(extClearRect_) > 1.0f && RectContainsPoint(extClearRect_, xDip, yDip);
    if (nextExtClear != extClearHovered_) {
        extClearHovered_ = nextExtClear;
        dirty = true;
    }

    int nextExtRow = -1;
    if (RectWidth(legendViewportRect_) > 10.0f &&
        RectContainsPoint(legendViewportRect_, xDip, yDip) &&
        !extScrollbar_.HitTestTrack(xDip, yDip)) {
        const float relY = (yDip - legendViewportRect_.top) + extScrollbar_.scrollY;
        const int idx = static_cast<int>(std::floor(relY / kLegendRowHeight));
        if (idx >= 0 && idx < static_cast<int>(sortedExtensions_.size())) {
            nextExtRow = idx;
        }
    }
    if (nextExtRow != hoveredExtRow_) {
        hoveredExtRow_ = nextExtRow;
        dirty = true;
    }

    // 120 FPS Treemap hover (vector overlay only — never re-bakes bitmap!).
    float tx = 0.0f;
    float ty = 0.0f;
    if (MapDipToTreemapCoords(xDip, yDip, tx, ty)) {
        const TreemapHitResult hit = treemap_.HitTest(tx, ty);
        const bool moved = !pointerInTreemap_ ||
                           std::fabs(xDip - hoverMouseX_) >= 0.5f ||
                           std::fabs(yDip - hoverMouseY_) >= 0.5f ||
                           hit.hit != hoveredHit_.hit ||
                           hit.tileIndex != hoveredHit_.tileIndex;
        pointerInTreemap_ = true;
        hoverMouseX_ = xDip;
        hoverMouseY_ = yDip;
        hoveredHit_ = hit;
        if (moved && hit.hit) {
            dirty = true;
        }
    } else if (pointerInTreemap_) {
        pointerInTreemap_ = false;
        hoveredHit_ = {};
        dirty = true;
    }

    return dirty;
}

bool DiskMapView::OnMouseLeave() {
    bool dirty = false;
    if (hoveredHeaderBtn_ != HeaderButton::Id::None) { hoveredHeaderBtn_ = HeaderButton::Id::None; dirty = true; }
    if (hoveredBreadcrumb_ != -1) { hoveredBreadcrumb_ = -1; dirty = true; }
    if (breadcrumbClearHovered_) { breadcrumbClearHovered_ = false; dirty = true; }
    if (hoveredTreeRow_ != -1) { hoveredTreeRow_ = -1; dirty = true; }
    if (hoveredTreeHeaderCol_ != -1) { hoveredTreeHeaderCol_ = -1; dirty = true; }
    if (hoveredExtRow_ != -1) { hoveredExtRow_ = -1; dirty = true; }
    if (extClearHovered_) { extClearHovered_ = false; dirty = true; }
    if (splitterHovered_) { splitterHovered_ = false; dirty = true; }
    if (emptyActionHovered_) { emptyActionHovered_ = false; dirty = true; }
    if (pointerInTreemap_) { pointerInTreemap_ = false; hoveredHit_ = {}; dirty = true; }
    if (treeScrollbar_.OnMouseLeave()) dirty = true;
    if (extScrollbar_.OnMouseLeave()) dirty = true;
    return dirty;
}

bool DiskMapView::OnLButtonDown(float xDip, float yDip) {
    if (!RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }

    // Header buttons.
    if (RectContainsPoint(headerRect_, xDip, yDip)) {
        for (const HeaderButton& btn : headerButtons_) {
            if (btn.enabled && RectContainsPoint(btn.rect, xDip, yDip)) {
                pressedHeaderBtn_ = btn.id;
                return true;
            }
        }
        return true;
    }

    // Breadcrumb clicks.
    if (RectContainsPoint(breadcrumbRect_, xDip, yDip)) {
        if (RectWidth(breadcrumbClearFilterRect_) > 1.0f &&
            RectContainsPoint(breadcrumbClearFilterRect_, xDip, yDip)) {
            SetHighlightExtension(0);
            return true;
        }
        for (size_t i = 0; i < breadcrumbs_.size(); ++i) {
            if (RectContainsPoint(breadcrumbs_[i].rect, xDip, yDip)) {
                const uint32_t target = breadcrumbs_[i].nodeIdx;
                if (target != zoomRootIdx_) {
                    ZoomToNode(target);
                }
                return true;
            }
        }
        return true;
    }

    // Empty / Scanning button.
    if (!tree_ || tree_->Empty()) {
        if (RectContainsPoint(emptyActionRect_, xDip, yDip)) {
            ActivateHeaderButton(HeaderButton::Id::ScanOrCancel);
        }
        return true;
    }

    // Splitter drag start.
    if (RectContainsPoint(splitterRect_, xDip, yDip)) {
        splitterDragging_ = true;
        return true;
    }

    // Scrollbars.
    if (treeScrollbar_.OnLButtonDown(xDip, yDip)) {
        return true;
    }
    if (extScrollbar_.OnLButtonDown(xDip, yDip)) {
        return true;
    }

    // Tree header sort click.
    if (RectContainsPoint(treeHeaderRect_, xDip, yDip)) {
        const TreeColLayout cols = ComputeTreeColumns();
        int clickedCol = -1;
        if (RectContainsPoint(cols.name, xDip, yDip)) clickedCol = static_cast<int>(TreeSortColumn::Name);
        else if (RectContainsPoint(cols.percent, xDip, yDip)) clickedCol = static_cast<int>(TreeSortColumn::PercentOfParent);
        else if (RectContainsPoint(cols.size, xDip, yDip)) clickedCol = static_cast<int>(TreeSortColumn::Size);
        else if (cols.showOnDisk && RectContainsPoint(cols.onDisk, xDip, yDip)) clickedCol = static_cast<int>(TreeSortColumn::OnDisk);
        else if (cols.showItems && RectContainsPoint(cols.items, xDip, yDip)) clickedCol = static_cast<int>(TreeSortColumn::Items);
        else if (cols.showFiles && RectContainsPoint(cols.files, xDip, yDip)) clickedCol = static_cast<int>(TreeSortColumn::Files);
        else if (cols.showFolders && RectContainsPoint(cols.folders, xDip, yDip)) clickedCol = static_cast<int>(TreeSortColumn::Folders);

        if (clickedCol >= 0) {
            const auto col = static_cast<TreeSortColumn>(clickedCol);
            if (sortCol_ == col) {
                sortAsc_ = !sortAsc_;
            } else {
                sortCol_ = col;
                sortAsc_ = (col == TreeSortColumn::Name);
            }
            treeRowsDirty_ = true;
            NotifyRepaint();
        }
        return true;
    }

    // Tree row click (chevron toggles expand; row body selects + highlights treemap).
    if (RectContainsPoint(treeViewportRect_, xDip, yDip)) {
        const float relY = (yDip - treeViewportRect_.top) + treeScrollbar_.scrollY;
        const int idx = static_cast<int>(std::floor(relY / kTreeRowHeight));
        if (idx >= 0 && idx < static_cast<int>(visibleRows_.size())) {
            const VisibleTreeRow& row = visibleRows_[static_cast<size_t>(idx)];
            const float indent = static_cast<float>((std::min)(static_cast<uint16_t>(12), row.depth)) * 16.0f;
            const float chevLeft = treePaneRect_.left + 4.0f + indent;
            const float chevRight = chevLeft + 22.0f;
            if (row.hasChildren && xDip >= chevLeft && xDip <= chevRight) {
                ToggleExpandNode(row.nodeIdx);
                return true;
            }
            SelectNode(row.nodeIdx, /*expandAndScrollTree=*/false, /*notifySelection=*/true);
        }
        return true;
    }

    // Extension legend Clear button or row toggle.
    if (RectWidth(legendPaneRect_) > 10.0f && RectContainsPoint(legendPaneRect_, xDip, yDip)) {
        if (RectWidth(extClearRect_) > 1.0f && RectContainsPoint(extClearRect_, xDip, yDip)) {
            SetHighlightExtension(0);
            return true;
        }
        if (RectContainsPoint(legendViewportRect_, xDip, yDip)) {
            const float relY = (yDip - legendViewportRect_.top) + extScrollbar_.scrollY;
            const int idx = static_cast<int>(std::floor(relY / kLegendRowHeight));
            if (idx >= 0 && idx < static_cast<int>(sortedExtensions_.size())) {
                const uint16_t clickedExt = sortedExtensions_[static_cast<size_t>(idx)].extId;
                SetHighlightExtension(highlightExtId_ == clickedExt ? 0u : clickedExt);
            }
        }
        return true;
    }

    // Treemap click: bidirectional sync — select node, expand ancestors, scroll tree to it!
    float tx = 0.0f;
    float ty = 0.0f;
    if (MapDipToTreemapCoords(xDip, yDip, tx, ty)) {
        const TreemapHitResult hit = treemap_.HitTest(tx, ty);
        if (hit.hit) {
            const uint32_t target = hit.isAggregated ? hit.parentNodeIdx : hit.nodeIdx;
            if (target < tree_->nodes.size()) {
                SelectNode(target, /*expandAndScrollTree=*/true, /*notifySelection=*/true);
            }
        }
        return true;
    }

    return true;
}

bool DiskMapView::OnLButtonUp(float xDip, float yDip) {
    bool handled = false;
    if (splitterDragging_) {
        splitterDragging_ = false;
        handled = true;
    }
    if (treeScrollbar_.OnLButtonUp()) {
        handled = true;
    }
    if (extScrollbar_.OnLButtonUp()) {
        handled = true;
    }
    if (pressedHeaderBtn_ != HeaderButton::Id::None) {
        const HeaderButton::Id pressed = pressedHeaderBtn_;
        pressedHeaderBtn_ = HeaderButton::Id::None;
        for (const HeaderButton& btn : headerButtons_) {
            if (btn.id == pressed && btn.enabled && RectContainsPoint(btn.rect, xDip, yDip)) {
                ActivateHeaderButton(pressed);
                break;
            }
        }
        handled = true;
    }
    return handled;
}

bool DiskMapView::OnLButtonDblClk(float xDip, float yDip) {
    if (!tree_ || tree_->Empty() || !RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }

    // Double-click in Folder Tree: folder -> zoom (or toggle expand if root), file -> open.
    if (RectContainsPoint(treeViewportRect_, xDip, yDip) && !treeScrollbar_.HitTestTrack(xDip, yDip)) {
        const float relY = (yDip - treeViewportRect_.top) + treeScrollbar_.scrollY;
        const int idx = static_cast<int>(std::floor(relY / kTreeRowHeight));
        if (idx >= 0 && idx < static_cast<int>(visibleRows_.size())) {
            const VisibleTreeRow& row = visibleRows_[static_cast<size_t>(idx)];
            if (row.nodeIdx < tree_->nodes.size()) {
                if (row.isDir) {
                    if (row.nodeIdx == zoomRootIdx_) {
                        ToggleExpandNode(row.nodeIdx);
                    } else {
                        ZoomToNode(row.nodeIdx);
                    }
                } else if (callbacks_.onOpenPath) {
                    callbacks_.onOpenPath(tree_->FullPathOf(row.nodeIdx), false);
                }
            }
        }
        return true;
    }

    // Double-click in Cushion Treemap: zoom into folder tile (or file's parent folder).
    float tx = 0.0f;
    float ty = 0.0f;
    if (MapDipToTreemapCoords(xDip, yDip, tx, ty)) {
        const TreemapHitResult hit = treemap_.HitTest(tx, ty);
        if (hit.hit) {
            uint32_t target = hit.isAggregated ? hit.parentNodeIdx : hit.nodeIdx;
            if (target < tree_->nodes.size()) {
                if (!tree_->nodes[target].IsDir()) {
                    const uint32_t parent = tree_->nodes[target].parentIdx;
                    if (parent < tree_->nodes.size() && parent != zoomRootIdx_) {
                        ZoomToNode(parent);
                    } else if (callbacks_.onOpenPath) {
                        callbacks_.onOpenPath(tree_->FullPathOf(target), false);
                    }
                } else if (target != zoomRootIdx_) {
                    ZoomToNode(target);
                }
            }
        }
        return true;
    }

    return false;
}

bool DiskMapView::OnRButtonDown(float xDip, float yDip) {
    if (!tree_ || tree_->Empty() || !RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }

    if (RectContainsPoint(treeViewportRect_, xDip, yDip) && !treeScrollbar_.HitTestTrack(xDip, yDip)) {
        const float relY = (yDip - treeViewportRect_.top) + treeScrollbar_.scrollY;
        const int idx = static_cast<int>(std::floor(relY / kTreeRowHeight));
        if (idx >= 0 && idx < static_cast<int>(visibleRows_.size())) {
            SelectNode(visibleRows_[static_cast<size_t>(idx)].nodeIdx, false, true);
        }
        return true;
    }

    float tx = 0.0f;
    float ty = 0.0f;
    if (MapDipToTreemapCoords(xDip, yDip, tx, ty)) {
        const TreemapHitResult hit = treemap_.HitTest(tx, ty);
        if (hit.hit) {
            const uint32_t target = hit.isAggregated ? hit.parentNodeIdx : hit.nodeIdx;
            if (target < tree_->nodes.size()) {
                SelectNode(target, true, true);
            }
        }
        return true;
    }

    return false;
}

bool DiskMapView::OnRButtonUp(float xDip, float yDip, POINT screenPt) {
    if (!tree_ || tree_->Empty() || !callbacks_.onContextMenu || !RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }

    uint32_t targetIdx = UINT32_MAX;
    if (RectContainsPoint(treeViewportRect_, xDip, yDip) && !treeScrollbar_.HitTestTrack(xDip, yDip)) {
        const float relY = (yDip - treeViewportRect_.top) + treeScrollbar_.scrollY;
        const int idx = static_cast<int>(std::floor(relY / kTreeRowHeight));
        if (idx >= 0 && idx < static_cast<int>(visibleRows_.size())) {
            targetIdx = visibleRows_[static_cast<size_t>(idx)].nodeIdx;
        }
    } else {
        float tx = 0.0f;
        float ty = 0.0f;
        if (MapDipToTreemapCoords(xDip, yDip, tx, ty)) {
            const TreemapHitResult hit = treemap_.HitTest(tx, ty);
            if (hit.hit) {
                targetIdx = hit.isAggregated ? hit.parentNodeIdx : hit.nodeIdx;
            }
        }
    }

    if (targetIdx < tree_->nodes.size()) {
        SelectNode(targetIdx, false, true);
        callbacks_.onContextMenu(tree_->FullPathOf(targetIdx), tree_->nodes[targetIdx].IsDir(), screenPt);
        return true;
    }
    return false;
}

bool DiskMapView::OnMouseWheel(float xDip, float yDip, int wheelDelta) {
    if (!RectContainsPoint(bounds_, xDip, yDip)) {
        return false;
    }
    if (RectWidth(legendPaneRect_) > 10.0f && RectContainsPoint(legendPaneRect_, xDip, yDip)) {
        if (extScrollbar_.ScrollByWheel(wheelDelta, kLegendRowHeight * 3.0f)) {
            NotifyRepaint();
        }
        return true;
    }
    if (RectContainsPoint(treePaneRect_, xDip, yDip)) {
        if (treeScrollbar_.ScrollByWheel(wheelDelta, kTreeRowHeight * 3.0f)) {
            NotifyRepaint();
        }
        return true;
    }
    return false;
}

bool DiskMapView::OnKeyDown(WPARAM vk, bool /*ctrl*/, bool /*shift*/) {
    switch (vk) {
        case VK_F5:
            if (!scanning_ && callbacks_.onRequestScan) {
                callbacks_.onRequestScan(scopePath_);
            }
            return true;
        case VK_F8:
            SetShowLegend(!showLegend_);
            return true;
        case VK_F10:
            return ZoomIn();
        case VK_F11:
        case VK_BACK:
            return ZoomOut();
        case VK_ESCAPE:
            if (highlightExtId_ != 0) {
                SetHighlightExtension(0);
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
            if (visibleRows_.empty()) {
                return false;
            }
            int curRow = -1;
            const auto rowIt = nodeToVisibleRow_.find(selectedNodeIdx_);
            if (rowIt != nodeToVisibleRow_.end()) {
                curRow = rowIt->second;
            }
            const int maxIdx = static_cast<int>(visibleRows_.size()) - 1;
            const int pageRows = (std::max)(1, static_cast<int>(RectHeight(treeViewportRect_) / kTreeRowHeight) - 1);
            int nextRow = curRow;
            if (vk == VK_UP) nextRow = (curRow <= 0) ? 0 : curRow - 1;
            else if (vk == VK_DOWN) nextRow = (curRow < 0) ? 0 : (std::min)(maxIdx, curRow + 1);
            else if (vk == VK_PRIOR) nextRow = (std::max)(0, curRow - pageRows);
            else if (vk == VK_NEXT) nextRow = (std::min)(maxIdx, (curRow < 0 ? 0 : curRow) + pageRows);
            else if (vk == VK_HOME) nextRow = 0;
            else if (vk == VK_END) nextRow = maxIdx;

            if (nextRow >= 0 && nextRow <= maxIdx) {
                const uint32_t target = visibleRows_[static_cast<size_t>(nextRow)].nodeIdx;
                SelectNode(target, false, true);
                const float top = static_cast<float>(nextRow) * kTreeRowHeight;
                treeScrollbar_.EnsureVisible(top, top + kTreeRowHeight, 12.0f);
                return true;
            }
            return false;
        }
        case VK_RIGHT: {
            if (tree_ && selectedNodeIdx_ < tree_->nodes.size() && tree_->nodes[selectedNodeIdx_].IsDir()) {
                if (!expandedNodes_.contains(selectedNodeIdx_)) {
                    ToggleExpandNode(selectedNodeIdx_);
                    return true;
                }
            }
            return false;
        }
        case VK_LEFT: {
            if (tree_ && selectedNodeIdx_ < tree_->nodes.size()) {
                if (tree_->nodes[selectedNodeIdx_].IsDir() && expandedNodes_.contains(selectedNodeIdx_)) {
                    ToggleExpandNode(selectedNodeIdx_);
                    return true;
                }
                const uint32_t parent = tree_->nodes[selectedNodeIdx_].parentIdx;
                if (parent < tree_->nodes.size() && selectedNodeIdx_ != zoomRootIdx_) {
                    SelectNode(parent, true, true);
                    return true;
                }
            }
            return false;
        }
        case VK_RETURN: {
            if (tree_ && selectedNodeIdx_ < tree_->nodes.size()) {
                if (tree_->nodes[selectedNodeIdx_].IsDir()) {
                    if (selectedNodeIdx_ != zoomRootIdx_) {
                        return ZoomToNode(selectedNodeIdx_);
                    }
                    ToggleExpandNode(selectedNodeIdx_);
                    return true;
                }
                if (callbacks_.onOpenPath) {
                    callbacks_.onOpenPath(tree_->FullPathOf(selectedNodeIdx_), false);
                    return true;
                }
            }
            return false;
        }
        default:
            return false;
    }
}

HCURSOR DiskMapView::GetCursorForPoint(float xDip, float yDip) const noexcept {
    if (splitterDragging_ || (tree_ && !tree_->Empty() && RectContainsPoint(splitterRect_, xDip, yDip))) {
        return LoadCursorW(nullptr, IDC_SIZENS);
    }
    if (hoveredHeaderBtn_ != HeaderButton::Id::None ||
        hoveredBreadcrumb_ >= 0 ||
        breadcrumbClearHovered_ ||
        extClearHovered_ ||
        emptyActionHovered_) {
        return LoadCursorW(nullptr, IDC_HAND);
    }
    return LoadCursorW(nullptr, IDC_ARROW);
}

bool DiskMapView::IsCapturingPointer() const noexcept {
    return splitterDragging_ || treeScrollbar_.dragging || extScrollbar_.dragging ||
           pressedHeaderBtn_ != HeaderButton::Id::None;
}

// ===========================================================================
// Internal Helpers
// ===========================================================================

void DiskMapView::SelectNode(uint32_t nodeIdx, bool expandAndScrollTree, bool notifySelection) {
    if (!tree_ || nodeIdx >= tree_->nodes.size()) {
        return;
    }
    selectedNodeIdx_ = nodeIdx;
    if (expandAndScrollTree) {
        ExpandAncestorsAndScrollTo(nodeIdx);
    }
    RebuildHeaderLayout();
    if (notifySelection && callbacks_.onSelectionChanged) {
        callbacks_.onSelectionChanged(BuildFileItem(nodeIdx));
    }
    NotifyRepaint();
}

void DiskMapView::ExpandAncestorsAndScrollTo(uint32_t nodeIdx) {
    if (!tree_ || nodeIdx >= tree_->nodes.size()) {
        return;
    }
    const std::vector<uint32_t> chain = tree_->AncestorChain(nodeIdx);
    bool inZoomSubtree = false;
    for (size_t i = 0; i < chain.size(); ++i) {
        if (chain[i] == zoomRootIdx_) {
            inZoomSubtree = true;
        }
        if (inZoomSubtree && i + 1 < chain.size()) {
            expandedNodes_.insert(chain[i]);
        }
    }
    if (inZoomSubtree) {
        RebuildVisibleTreeRows();
        const auto rowIt = nodeToVisibleRow_.find(nodeIdx);
        if (rowIt != nodeToVisibleRow_.end()) {
            const float rowTop = static_cast<float>(rowIt->second) * kTreeRowHeight;
            treeScrollbar_.EnsureVisible(rowTop, rowTop + kTreeRowHeight, kTreeRowHeight);
        }
    }
}

void DiskMapView::ToggleExpandNode(uint32_t nodeIdx) {
    if (expandedNodes_.contains(nodeIdx)) {
        expandedNodes_.erase(nodeIdx);
    } else {
        expandedNodes_.insert(nodeIdx);
    }
    treeRowsDirty_ = true;
    NotifyRepaint();
}

void DiskMapView::ActivateHeaderButton(HeaderButton::Id id) {
    switch (id) {
        case HeaderButton::Id::DrivePicker:
            if (callbacks_.onPickDrive) {
                D2D1_RECT_F pillRect = headerRect_;
                for (const HeaderButton& btn : headerButtons_) {
                    if (btn.id == HeaderButton::Id::DrivePicker) {
                        pillRect = btn.rect;
                        break;
                    }
                }
                callbacks_.onPickDrive(DipPointToScreen(pillRect.left, pillRect.bottom + 2.0f));
            }
            break;
        case HeaderButton::Id::ScanOrCancel:
            if (scanning_) {
                if (callbacks_.onCancelScan) callbacks_.onCancelScan();
            } else {
                if (callbacks_.onRequestScan) callbacks_.onRequestScan(scopePath_);
            }
            break;
        case HeaderButton::Id::MetricLogical:
            SetUseAllocated(false);
            break;
        case HeaderButton::Id::MetricAllocated:
            SetUseAllocated(true);
            break;
        case HeaderButton::Id::ColorCategory:
            SetColorByExtension(false);
            break;
        case HeaderButton::Id::ColorExtension:
            SetColorByExtension(true);
            break;
        case HeaderButton::Id::ToggleLegend:
            SetShowLegend(!showLegend_);
            break;
        case HeaderButton::Id::ZoomIn:
            ZoomIn();
            break;
        case HeaderButton::Id::ZoomOut:
            ZoomOut();
            break;
        case HeaderButton::Id::ZoomReset:
            ResetZoom();
            break;
        case HeaderButton::Id::ClearExtFilter:
            SetHighlightExtension(0);
            break;
        default:
            break;
    }
}

std::wstring DiskMapView::DisplayScopeLabel() const {
    const std::wstring& path = !scopePath_.empty()
                                   ? scopePath_
                                   : (tree_ ? tree_->rootPath : std::wstring());
    if (path.empty()) {
        return L"Select Drive…";
    }
    if (path.size() <= 3 && path.size() >= 2 && path[1] == L':') {
        if (const DriveMetadata* drive = FindDriveMetadataForPath(cachedDrives_, path)) {
            return drive->DisplayName();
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

POINT DiskMapView::DipPointToScreen(float xDip, float yDip) const noexcept {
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

std::optional<ExplorerFileItem> DiskMapView::BuildFileItem(uint32_t nodeIdx) const {
    if (!tree_ || nodeIdx >= tree_->nodes.size()) {
        return std::nullopt;
    }
    const StorageNode& n = tree_->nodes[nodeIdx];
    ExplorerFileItem item{};
    item.name = std::wstring(tree_->NameOf(nodeIdx));
    item.fullPath = tree_->FullPathOf(nodeIdx);
    if (n.parentIdx < tree_->nodes.size()) {
        item.parentPath = tree_->FullPathOf(n.parentIdx);
    }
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

void DiskMapView::NotifyRepaint() {
    if (callbacks_.onRequestRepaint) {
        callbacks_.onRequestRepaint();
    }
}

} // namespace ffui
