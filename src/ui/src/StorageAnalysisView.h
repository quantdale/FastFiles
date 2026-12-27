#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "CushionTreemap.h"
#include "DriveInfo.h"
#include "ExplorerTypes.h"
#include "IconCache.h"
#include "Renderer.h"
#include "StorageTree.h"
#include "UITheme.h"

namespace ffui {

struct StorageAnalysisViewCallbacks {
    std::function<void(POINT screenPt)> onPickScope;
    std::function<void(const std::wstring& scopePath)> onRequestScan;
    std::function<void()> onCancelScan;
    std::function<void(const std::wstring& path)> onOpenDiskMap;
    std::function<void(const std::wstring& scopePath, uint16_t extId)> onOpenDiskMapExtension;
    std::function<void(const std::wstring& fullPath, bool isDir)> onOpenPath;
    std::function<void(const std::wstring& fullPath, bool isDir)> onRevealPath;
    std::function<void(const std::wstring& fullPath, bool isDir, POINT screenPt)> onContextMenu;
    std::function<void(const std::optional<ExplorerFileItem>& item)> onSelectionChanged;
    std::function<void(bool useAllocated)> onMetricModeChanged;
    std::function<void()> onRequestRepaint;
};

// Fluent 2 Storage Analytics Dashboard powered by the shared StorageTree and
// DriveInfo metadata, featuring mounted drive cards, inline KPI strip,
// interactive category breakdown with recursive leaderboard cross-filtering,
// and virtualized actionable leaderboards.
class StorageAnalysisView {
public:
    enum class LeaderboardTab : uint8_t {
        LargestFiles = 0,
        LargestFolders = 1,
        RecentLarge = 2,
        FileExtensions = 3,
    };

    StorageAnalysisView();
    ~StorageAnalysisView();

    StorageAnalysisView(const StorageAnalysisView&) = delete;
    StorageAnalysisView& operator=(const StorageAnalysisView&) = delete;

    void SetCallbacks(StorageAnalysisViewCallbacks callbacks);
    void SetOwnerHwnd(HWND hwnd) noexcept { ownerHwnd_ = hwnd; }

    void RefreshDrives();
    void SetDrives(std::vector<DriveMetadata> drives);
    [[nodiscard]] const std::vector<DriveMetadata>& Drives() const noexcept { return drives_; }

    void SetScopePath(const std::wstring& scopePath);
    [[nodiscard]] const std::wstring& ScopePath() const noexcept { return scopePath_; }

    void SetTree(std::shared_ptr<const StorageTree> tree);
    [[nodiscard]] const std::shared_ptr<const StorageTree>& Tree() const noexcept { return tree_; }

    void SetScanProgress(bool scanning, uint64_t files, uint64_t folders, uint64_t bytes);
    [[nodiscard]] bool IsScanning() const noexcept { return scanning_; }

    void SetUseAllocated(bool useAllocated);
    [[nodiscard]] bool UseAllocated() const noexcept { return useAllocated_; }

    void SetActiveCategoryFilter(int8_t categoryIndex);
    [[nodiscard]] int8_t ActiveCategoryFilter() const noexcept { return activeCategoryFilter_; }

    void SetActiveTab(LeaderboardTab tab);
    [[nodiscard]] LeaderboardTab ActiveTab() const noexcept { return activeTab_; }

    [[nodiscard]] std::optional<ExplorerFileItem> SelectedItem() const;
    [[nodiscard]] std::wstring SelectedPath() const;

    void ClearDeviceResources();
    void SetBounds(const D2D1_RECT_F& bounds);

    void Render(ID2D1DeviceContext* ctx,
                Renderer& renderer,
                const UiTheme& theme,
                IconCache* iconCache,
                bool darkTheme = gUiDarkTheme);

    // Input handlers (DIP coordinates).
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
        bool ScrollByWheel(int wheelDelta, float stepDip = 64.0f) noexcept;
        bool EnsureVisible(float topDip, float bottomDip, float padDip = 16.0f) noexcept;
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

    enum class HitKind : uint8_t {
        None = 0,
        ScopePicker,
        MetricLogical,
        MetricAllocated,
        ScanOrCancel,
        OpenDiskMap,
        DriveCardAnalyze,
        DriveCardDiskMap,
        KpiLargestFolder,
        CategoryBarSegment,
        CategoryChip,
        ClearCategoryFilter,
        LeaderboardTabBtn,
        LeaderboardRow,
    };

    struct HitTarget {
        HitKind kind = HitKind::None;
        int index = -1;
        bool operator==(const HitTarget& o) const noexcept = default;
    };

    struct DriveCardLayout {
        size_t driveIndex = 0;
        D2D1_RECT_F cardRect{};      // content-space
        D2D1_RECT_F analyzeRect{};   // content-space
        D2D1_RECT_F diskMapRect{};   // content-space
    };

    struct CategorySegmentLayout {
        uint8_t categoryIndex = 0;
        uint64_t bytes = 0;
        uint32_t fileCount = 0;
        float percent = 0.0f;
        D2D1_RECT_F barRect{};       // content-space
        D2D1_RECT_F chipRect{};      // content-space
    };

    struct LeaderboardRow {
        uint32_t nodeIdx = UINT32_MAX; // valid for file/folder tabs
        uint16_t extId = 0;            // valid for extension tab
        uint8_t categoryIndex = 0;
        bool isDir = false;
        bool isCloudPlaceholder = false;
        bool isSparseOrCompressed = false;
        std::wstring name;
        std::wstring secondaryText;    // parent path OR category label
        uint64_t logicalBytes = 0;
        uint64_t allocatedBytes = 0;
        bool allocatedKnown = false;
        uint64_t modifiedTime = 0;
        uint32_t fileCount = 0;
        float barRatio = 0.0f;         // 0..1 for inline proportional bar
    };

    struct LeaderboardCols {
        bool showModified = true;
        bool showLocation = true;
        D2D1_RECT_F name{};
        D2D1_RECT_F size{};
        D2D1_RECT_F onDisk{};
        D2D1_RECT_F location{};
        D2D1_RECT_F modified{};
    };

    void EnsureTextFormats(IDWriteFactory* dwriteFactory);
    void RebuildLeaderboardData();
    void RebuildLayout();
    LeaderboardCols ComputeLeaderboardCols(float left, float right, float top, float bottom) const noexcept;
    HitTarget HitTest(float xDip, float yDip) const noexcept;
    void ActivateHit(const HitTarget& hit);
    void ActivateLeaderboardRow(int rowIndex);
    void SelectLeaderboardRow(int rowIndex, bool ensureVisible);

    std::wstring DisplayScopeLabel() const;
    POINT DipPointToScreen(float xDip, float yDip) const noexcept;
    std::optional<ExplorerFileItem> BuildFileItemForRow(int rowIndex) const;
    void NotifyRepaint();

    // Render sections (zero per-frame brush allocations).
    void RenderHeader(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme,
                      float scrollY, bool darkTheme);
    void RenderDrivesSection(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme,
                             float scrollY, bool darkTheme);
    void RenderKpiStrip(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme,
                        float scrollY);
    void RenderCategorySection(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme,
                               float scrollY, bool darkTheme);
    void RenderLeaderboardSection(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme,
                                  IconCache* iconCache, float scrollY, bool darkTheme);

    StorageAnalysisViewCallbacks callbacks_{};
    HWND ownerHwnd_ = nullptr;
    float lastDpiScale_ = 1.0f;

    std::vector<DriveMetadata> drives_;
    std::wstring scopePath_;
    std::shared_ptr<const StorageTree> tree_;
    uint64_t treeGeneration_ = 0;

    bool scanning_ = false;
    uint64_t scanFiles_ = 0;
    uint64_t scanFolders_ = 0;
    uint64_t scanBytes_ = 0;

    bool useAllocated_ = false;
    int8_t activeCategoryFilter_ = -1; // -1 = all categories, 0..9 = specific category
    LeaderboardTab activeTab_ = LeaderboardTab::LargestFiles;

    // Cached leaderboard rows & tab counts for current filter + metric.
    std::vector<LeaderboardRow> leaderboardRows_;
    std::array<size_t, 4> tabCounts_{};
    uint32_t largestFolderNodeIdx_ = UINT32_MAX;
    bool dataDirty_ = true;

    // Cached cross-filtered category rollup across all 4 tabs so switching tabs
    // never re-runs the full O(N) tree rollup when filter/tree/metric are unchanged.
    uint64_t cachedCatTreeGen_ = 0;
    int8_t cachedCatFilter_ = -2;
    bool cachedCatAlloc_ = false;
    std::array<std::vector<LeaderboardRow>, 4> cachedCatTabRows_{};
    std::array<size_t, 4> cachedCatTabCounts_{};

    // Layout geometry (bounds in DIPs, inner section rects in content-space DIPs).
    D2D1_RECT_F bounds_{};
    ScrollbarState scrollbar_{};
    float contentHeight_ = 0.0f;
    bool layoutDirty_ = true;

    // Header rects (content-space).
    D2D1_RECT_F headerRowRect_{};
    D2D1_RECT_F scopePickerRect_{};
    D2D1_RECT_F metricLogicalRect_{};
    D2D1_RECT_F metricAllocatedRect_{};
    D2D1_RECT_F scanButtonRect_{};
    D2D1_RECT_F openDiskMapRect_{};

    // Drives section.
    float drivesTitleY_ = 0.0f;
    std::vector<DriveCardLayout> driveCards_;

    // KPI strip.
    D2D1_RECT_F kpiStripRect_{};
    D2D1_RECT_F kpiLargestFolderRect_{};

    // Category breakdown section.
    float catTitleY_ = 0.0f;
    D2D1_RECT_F clearFilterRect_{};
    D2D1_RECT_F catBarRect_{};
    std::vector<CategorySegmentLayout> categoryLayouts_;

    // Leaderboard section.
    float leaderboardTabsY_ = 0.0f;
    std::array<D2D1_RECT_F, 4> tabRects_{};
    D2D1_RECT_F leaderboardHeaderRect_{};
    float leaderboardRowsTopY_ = 0.0f;
    float contentLeft_ = 0.0f;
    float contentRight_ = 0.0f;

    // Pointer & selection state.
    HitTarget hovered_{};
    HitTarget pressed_{};
    int selectedRow_ = -1;

    // Device-independent DirectWrite text formats.
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textTitleLeft_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textSubtitleLeft_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textKpiValueLeft_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textBodyLeft_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textBodyRight_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textBodySemiboldLeft_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textBodyCenter_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textCaptionLeft_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textCaptionRight_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textCaptionCenter_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textCaptionSemiboldLeft_;
};

} // namespace ffui
