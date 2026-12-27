#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "CushionTreemap.h"
#include "DriveInfo.h"
#include "ExplorerTypes.h"
#include "IconCache.h"
#include "Renderer.h"
#include "StorageTree.h"
#include "UITheme.h"

namespace ffui {

struct DiskMapViewCallbacks {
    std::function<void(POINT screenPt)> onPickDrive;
    std::function<void(const std::wstring& scopePath)> onRequestScan;
    std::function<void()> onCancelScan;
    std::function<void(const std::wstring& fullPath, bool isDir)> onOpenPath;
    std::function<void(const std::wstring& fullPath, bool isDir)> onRevealPath;
    std::function<void(const std::wstring& fullPath, bool isDir, POINT screenPt)> onContextMenu;
    std::function<void(const std::optional<ExplorerFileItem>& item)> onSelectionChanged;
    std::function<void(bool useAllocated)> onMetricModeChanged;
    std::function<void()> onRequestRepaint;
};

// WizTree-style synchronized Folder Tree + File Types Legend + 120 FPS Cushion
// Squarified Treemap rendered in pure Direct2D Fluent 2.
class DiskMapView {
public:
    enum class TreeSortColumn : uint8_t {
        Name = 0,
        PercentOfParent = 1,
        Size = 2,
        OnDisk = 3,
        Items = 4,
        Files = 5,
        Folders = 6,
    };

    DiskMapView();
    ~DiskMapView();

    DiskMapView(const DiskMapView&) = delete;
    DiskMapView& operator=(const DiskMapView&) = delete;

    void SetCallbacks(DiskMapViewCallbacks callbacks);
    void SetOwnerHwnd(HWND hwnd) noexcept { ownerHwnd_ = hwnd; }

    void SetScopePath(const std::wstring& scopePath);
    [[nodiscard]] const std::wstring& ScopePath() const noexcept { return scopePath_; }
    void RefreshDrives();

    void SetTree(std::shared_ptr<const StorageTree> tree);
    [[nodiscard]] const std::shared_ptr<const StorageTree>& Tree() const noexcept { return tree_; }

    void SetScanProgress(bool scanning, uint64_t files, uint64_t folders, uint64_t bytes);
    [[nodiscard]] bool IsScanning() const noexcept { return scanning_; }

    void SetUseAllocated(bool useAllocated);
    [[nodiscard]] bool UseAllocated() const noexcept { return useAllocated_; }

    void SetColorByExtension(bool colorByExtension);
    [[nodiscard]] bool ColorByExtension() const noexcept { return colorByExtension_; }

    void SetColorblindSafe(bool colorblindSafe);
    [[nodiscard]] bool ColorblindSafe() const noexcept { return colorblindSafe_; }

    void SetShowLegend(bool show);
    [[nodiscard]] bool ShowLegend() const noexcept { return showLegend_; }

    void SetHighlightExtension(uint16_t extId);
    [[nodiscard]] uint16_t HighlightExtension() const noexcept { return highlightExtId_; }

    bool ZoomToNode(uint32_t nodeIdx);
    bool ZoomToPath(const std::wstring& fullPath);
    bool ZoomIn();
    bool ZoomOut();
    void ResetZoom();

    [[nodiscard]] uint32_t ZoomRootIdx() const noexcept { return zoomRootIdx_; }
    [[nodiscard]] uint32_t SelectedNodeIdx() const noexcept { return selectedNodeIdx_; }
    [[nodiscard]] std::optional<ExplorerFileItem> SelectedItem() const;
    [[nodiscard]] std::wstring SelectedPath() const;

    void ClearDeviceResources();
    void SetBounds(const D2D1_RECT_F& bounds);

    [[nodiscard]] bool NeedsRebake() const noexcept;
    bool RebakeIfNeeded(ID2D1DeviceContext* ctx, float dpiScale, bool darkTheme);

    void Render(ID2D1DeviceContext* ctx,
                Renderer& renderer,
                const UiTheme& theme,
                IconCache* iconCache,
                bool darkTheme = gUiDarkTheme);

    // Input handlers (all coordinates in DIPs).
    bool OnMouseMove(float xDip, float yDip);
    bool OnMouseLeave();
    bool OnLButtonDown(float xDip, float yDip);
    bool OnLButtonUp(float xDip, float yDip);
    bool OnLButtonDblClk(float xDip, float yDip);
    bool OnRButtonDown(float xDip, float yDip);
    bool OnRButtonUp(float xDip, float yDip, POINT screenPt);
    bool OnMouseWheel(float xDip, float yDip, int wheelDelta);
    bool OnKeyDown(WPARAM vk, bool ctrl = false, bool shift = false);

    [[nodiscard]] HCURSOR GetCursorForPoint(float xDip, float yDip) const noexcept;
    [[nodiscard]] bool IsCapturingPointer() const noexcept;

private:
    struct ScrollbarState {
        static constexpr float kTrackHitWidth = 14.0f;

        D2D1_RECT_F viewport{};
        float contentHeight = 0.0f;
        float scrollY = 0.0f;
        float maxScrollY = 0.0f;
        bool hovered = false;
        bool dragging = false;
        float dragGrabOffsetY = 0.0f;

        void SetMetrics(const D2D1_RECT_F& vp, float totalHeight) noexcept;
        void SetOffset(float y) noexcept;
        bool ScrollBy(float delta) noexcept;
        bool ScrollByWheel(int wheelDelta, float stepDip = 56.0f) noexcept;
        bool EnsureVisible(float topDip, float bottomDip, float padDip = 12.0f) noexcept;
        [[nodiscard]] bool Visible() const noexcept { return maxScrollY > 0.5f; }
        [[nodiscard]] D2D1_RECT_F TrackRect() const noexcept;
        [[nodiscard]] D2D1_RECT_F ThumbRect() const noexcept;
        [[nodiscard]] bool HitTestTrack(float x, float y) const noexcept;
        bool OnMouseMove(float x, float y) noexcept;
        bool OnMouseLeave() noexcept;
        bool OnLButtonDown(float x, float y) noexcept;
        bool OnLButtonUp() noexcept;
        void Render(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme) const;
    };

    struct VisibleTreeRow {
        uint32_t nodeIdx = UINT32_MAX;
        uint32_t parentIdx = UINT32_MAX;
        uint16_t depth = 0;
        float percentOfParent = 0.0f;
        bool isDir = false;
        bool hasChildren = false;
        bool isExpanded = false;
    };

    struct HeaderButton {
        enum class Id : uint8_t {
            None = 0,
            DrivePicker,
            ScanOrCancel,
            MetricLogical,
            MetricAllocated,
            ColorCategory,
            ColorExtension,
            ToggleLegend,
            ZoomIn,
            ZoomOut,
            ZoomReset,
            ClearExtFilter,
            EmptyScanAction,
        };
        Id id = Id::None;
        D2D1_RECT_F rect{};
        bool enabled = true;
        bool active = false;
    };

    struct BreadcrumbSegment {
        uint32_t nodeIdx = 0;
        std::wstring label;
        D2D1_RECT_F rect{};
    };

    struct TreeColLayout {
        bool showOnDisk = true;
        bool showItems = true;
        bool showFiles = true;
        bool showFolders = true;
        D2D1_RECT_F name{};
        D2D1_RECT_F percent{};
        D2D1_RECT_F size{};
        D2D1_RECT_F onDisk{};
        D2D1_RECT_F items{};
        D2D1_RECT_F files{};
        D2D1_RECT_F folders{};
    };

    struct TreemapBakeKey {
        uint64_t treeGeneration = 0;
        uint32_t zoomRootIdx = 0;
        uint32_t pixelWidth = 0;
        uint32_t pixelHeight = 0;
        bool useAllocated = false;
        bool colorByExtension = false;
        bool colorblindSafe = false;
        uint16_t highlightExtId = 0;
        bool darkTheme = true;

        bool operator==(const TreemapBakeKey& o) const noexcept = default;
    };

    void UpdateSubRects();
    void RebuildHeaderLayout();
    void RebuildBreadcrumbLayout();
    void RebuildVisibleTreeRows();
    void AppendTreeSubtree(uint32_t nodeIdx, uint16_t depth, uint64_t parentMetricBytes);
    void RebuildExtensionList();
    TreeColLayout ComputeTreeColumns() const noexcept;

    void EnsureTextFormats(IDWriteFactory* dwriteFactory);
    void EnsureStrokeStyles(ID2D1Factory1* d2dFactory);
    void BakeTreemapBitmap(ID2D1DeviceContext* ctx, uint32_t pixelW, uint32_t pixelH, float dpiScale, bool darkTheme);

    void SelectNode(uint32_t nodeIdx, bool expandAndScrollTree, bool notifySelection);
    void ExpandAncestorsAndScrollTo(uint32_t nodeIdx);
    void ToggleExpandNode(uint32_t nodeIdx);
    void ActivateHeaderButton(HeaderButton::Id id);
    std::wstring DisplayScopeLabel() const;
    POINT DipPointToScreen(float xDip, float yDip) const noexcept;
    std::optional<ExplorerFileItem> BuildFileItem(uint32_t nodeIdx) const;
    void NotifyRepaint();

    // Render passes (zero per-frame brush allocations).
    void RenderHeader(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme, bool darkTheme);
    void RenderBreadcrumbBar(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme);
    void RenderFolderTree(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme,
                          IconCache* iconCache, bool darkTheme);
    void RenderExtensionLegend(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme, bool darkTheme);
    void RenderSplitter(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme);
    void RenderTreemapPane(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme, bool darkTheme);
    void RenderTreemapTooltip(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme, bool darkTheme);
    void RenderEmptyOrScanningOverlay(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme);

    D2D1_RECT_F MapTreemapRectToDip(const D2D1_RECT_F& rawRect) const noexcept;
    bool MapDipToTreemapCoords(float xDip, float yDip, float& outTx, float& outTy) const noexcept;

    // Callbacks & host context.
    DiskMapViewCallbacks callbacks_{};
    HWND ownerHwnd_ = nullptr;
    float lastDpiScale_ = 1.0f;
    bool lastDarkTheme_ = true;

    // Data & scan state.
    std::wstring scopePath_;
    std::vector<DriveMetadata> cachedDrives_;
    std::shared_ptr<const StorageTree> tree_;
    uint64_t treeGeneration_ = 0;
    bool scanning_ = false;
    uint64_t scanFiles_ = 0;
    uint64_t scanFolders_ = 0;
    uint64_t scanBytes_ = 0;

    // View options & navigation state.
    bool useAllocated_ = false;
    bool colorByExtension_ = false;
    bool colorblindSafe_ = false;
    bool showLegend_ = true;
    uint16_t highlightExtId_ = 0;
    uint32_t zoomRootIdx_ = 0;
    std::vector<uint32_t> zoomStack_;
    uint32_t selectedNodeIdx_ = UINT32_MAX;

    // Folder tree state.
    TreeSortColumn sortCol_ = TreeSortColumn::Size;
    bool sortAsc_ = false;
    std::unordered_set<uint32_t> expandedNodes_;
    std::vector<VisibleTreeRow> visibleRows_;
    std::unordered_map<uint32_t, int> nodeToVisibleRow_;
    bool treeRowsDirty_ = true;
    ScrollbarState treeScrollbar_{};
    int hoveredTreeRow_ = -1;
    int hoveredTreeHeaderCol_ = -1;

    // Extension legend state.
    std::vector<ExtensionSummary> sortedExtensions_;
    bool extRowsDirty_ = true;
    ScrollbarState extScrollbar_{};
    int hoveredExtRow_ = -1;
    D2D1_RECT_F extClearRect_{};
    bool extClearHovered_ = false;

    // Layout geometry (DIPs).
    D2D1_RECT_F bounds_{};
    D2D1_RECT_F headerRect_{};
    D2D1_RECT_F breadcrumbRect_{};
    D2D1_RECT_F topPaneRect_{};
    D2D1_RECT_F treePaneRect_{};
    D2D1_RECT_F treeHeaderRect_{};
    D2D1_RECT_F treeViewportRect_{};
    D2D1_RECT_F legendPaneRect_{};
    D2D1_RECT_F legendHeaderRect_{};
    D2D1_RECT_F legendViewportRect_{};
    D2D1_RECT_F splitterRect_{};
    D2D1_RECT_F treemapRect_{};
    D2D1_RECT_F emptyActionRect_{};

    float splitRatio_ = 0.50f;
    bool splitterHovered_ = false;
    bool splitterDragging_ = false;

    std::vector<HeaderButton> headerButtons_;
    HeaderButton::Id hoveredHeaderBtn_ = HeaderButton::Id::None;
    HeaderButton::Id pressedHeaderBtn_ = HeaderButton::Id::None;

    std::vector<BreadcrumbSegment> breadcrumbs_;
    int hoveredBreadcrumb_ = -1;
    D2D1_RECT_F breadcrumbClearFilterRect_{};
    bool breadcrumbClearHovered_ = false;
    bool emptyActionHovered_ = false;

    // Cushion treemap + cached GPU bitmap + resize debounce.
    CushionTreemap treemap_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> treemapBitmap_;
    std::vector<uint32_t> pixelScratch_;
    TreemapBakeKey bakedKey_{};
    uint32_t pendingResizeW_ = 0;
    uint32_t pendingResizeH_ = 0;
    uint64_t lastResizeTickMs_ = 0;

    // 120 FPS treemap hover overlay state.
    struct CachedTooltip {
        uint64_t treeGeneration = 0;
        uint32_t zoomRootIdx = UINT32_MAX;
        uint32_t tileIndex = UINT32_MAX;
        uint32_t displayIdx = UINT32_MAX;
        bool isAggregated = false;
        bool useAllocated = false;
        bool darkTheme = true;
        bool colorblindSafe = false;
        bool colorByExtension = false;
        std::wstring title;
        std::wstring badge;
        std::wstring relPath;
        std::wstring metricsLine;
        D2D1_COLOR_F swatchColor{};
        float titleEstW = 0.0f;
        float badgeEstW = 0.0f;
        float metricsEstW = 0.0f;
        bool valid = false;
    };

    TreemapHitResult hoveredHit_{};
    CachedTooltip cachedTooltip_{};
    float hoverMouseX_ = 0.0f;
    float hoverMouseY_ = 0.0f;
    bool pointerInTreemap_ = false;

    // Device-independent DirectWrite text formats & D2D stroke style.
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textBodyLeft_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textBodyRight_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textBodySemiboldLeft_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textBodyCenter_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textCaptionLeft_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textCaptionRight_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textCaptionCenter_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textCaptionSemiboldLeft_;
    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> dashedStrokeStyle_;
};

} // namespace ffui
