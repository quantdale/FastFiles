#pragma once

#include <cstdint>
#include <d2d1_1.h>
#include <functional>
#include <string>
#include <vector>
#include <windows.h>

#include "ExplorerTypes.h"
#include "UITheme.h"

namespace ffui {

class Renderer;

// Windows 11 23H2/24H2 Fluent 2 Mica Alt Explorer chrome:
// - Zone A: Custom tab strip + caption buttons (with native HTMAXBUTTON Snap Layouts)
// - Zone B: Navigation buttons + interactive Breadcrumb Address Bar + live Search Box
// - Zone C: Command Bar (+ New, Cut/Copy/Paste/Rename/Share/Delete, Sort/View/Split/More, Details)
// - Zone C2: Contextual Search Scope & Quick Filter Chip Strip (visible during active search)
// - Zone G: Status Bar (item/selection summary, transient notice, live index pill, layout toggles)
//
// Hosts only two lightweight themed native EDIT controls (addressEdit_ and searchEdit_);
// all other chrome surfaces are rendered via Direct2D with zero per-frame brush allocations.
class ExplorerChrome {
public:
    enum class CommandId : uint8_t {
        Cut,
        Copy,
        Paste,
        Rename,
        Share,
        Delete,
    };

    enum class SearchChipCategory : uint8_t {
        Type,
        Size,
        Date,
    };

    struct Callbacks {
        std::function<void()> onBack;
        std::function<void()> onForward;
        std::function<void()> onUp;
        std::function<void()> onRefresh;
        std::function<void(const std::wstring& path)> onNavigatePath;
        std::function<void(const std::wstring& parentPath, POINT screenPt)> onShowBreadcrumbMenu;
        std::function<void(size_t index)> onSelectTab;
        std::function<void(size_t index)> onCloseTab;
        std::function<void()> onNewTab;
        std::function<void(size_t fromIndex, size_t toIndex)> onReorderTab;
        std::function<void(size_t index, POINT screenPt)> onTabContextMenu;
        std::function<void(CommandId command)> onCommand;
        std::function<void(POINT screenPt)> onShowNewMenu;
        std::function<void(POINT screenPt)> onShowSortMenu;
        std::function<void(POINT screenPt)> onShowViewMenu;
        std::function<void(POINT screenPt)> onShowMoreMenu;
        std::function<void()> onToggleInspector;
        std::function<void()> onToggleSplitPane;
        std::function<void(const std::wstring& text)> onSearchTextChanged;
        std::function<void()> onSearchSubmit;
        std::function<void()> onSearchFocusResults;
        std::function<void()> onSearchClear;
        std::function<void(bool scopeEverywhere)> onToggleSearchScope;
        std::function<void(SearchChipCategory category, const std::wstring& chipValue)> onToggleSearchChip;
        std::function<void(FileDisplayMode mode)> onSetDisplayMode;
        std::function<void()> onIndexBadgeClick;
        std::function<void()> onMinimize;
        std::function<void()> onMaximizeRestore;
        std::function<void()> onClose;
        std::function<void()> onRequestRepaint;
    };

    ExplorerChrome();
    ~ExplorerChrome();

    ExplorerChrome(const ExplorerChrome&) = delete;
    ExplorerChrome& operator=(const ExplorerChrome&) = delete;
    ExplorerChrome(ExplorerChrome&&) = delete;
    ExplorerChrome& operator=(ExplorerChrome&&) = delete;

    void SetCallbacks(Callbacks callbacks);

    // Lifecycle & Native Edit Controls
    void Initialize(HWND owner);
    void Shutdown();

    HBRUSH HandleCtlColorEdit(HDC hdc, HWND control);
    bool HandleCommand(WPARAM wParam, LPARAM lParam);

    void FocusAddressBar(const std::wstring& currentPath);
    void CancelAddressEdit(bool restoreOwnerFocus = true);
    void FocusSearchBox(bool selectAll = true);
    void SetSearchText(const std::wstring& text, bool notify = false);
    std::wstring SearchText() const;
    bool IsEditingAddress() const noexcept { return addressEditing_; }
    bool IsSearchFocused() const noexcept { return searchFocused_; }
    HWND AddressEditHwnd() const noexcept { return addressEdit_; }
    HWND SearchEditHwnd() const noexcept { return searchEdit_; }

    void ApplyTheme(bool dark);
    void UpdateLayout(const ExplorerShellRects& rects, float dpiScale);

    // Non-client hit testing for custom Mica Alt titlebar & native Win11 Snap Layouts.
    LRESULT HitTestNonClient(float clientXDip, float clientYDip,
                             const ExplorerShellRects& rects, bool maximized) const;
    void SetMaximizeHovered(bool hovered);
    void SetMaximizePressed(bool pressed);
    bool MaximizeHovered() const noexcept { return maximizeHovered_; }
    bool MaximizePressed() const noexcept { return maximizePressed_; }
    D2D1_RECT_F MaximizeButtonRect() const noexcept { return captionMaxRect_; }

    // Full Direct2D rendering across Zones A, B, C, C2, and G.
    void Render(Renderer& renderer,
                ID2D1DeviceContext* ctx,
                const UiTheme& theme,
                const ExplorerShellRects& rects,
                const std::vector<ExplorerTabInfo>& tabs,
                const std::wstring& currentPath,
                ExplorerViewKind viewKind,
                const ExplorerSearchState& search,
                const ExplorerStatusInfo& status,
                bool canBack,
                bool canForward,
                bool canUp,
                bool hasSelection,
                bool canPaste,
                bool splitPaneActive,
                InspectorPaneMode inspectorMode,
                FileDisplayMode displayMode,
                bool windowMaximized,
                bool windowActive);

    // Interactive mouse handling (returns true only when visual state changed).
    bool OnMouseMove(float xDip, float yDip);
    bool OnMouseLeave();
    bool OnLButtonDown(float xDip, float yDip);
    bool OnLButtonUp(float xDip, float yDip);
    bool OnMButtonUp(float xDip, float yDip);
    bool OnRButtonUp(float xDip, float yDip);
    bool IsDraggingTab() const noexcept { return draggingTab_; }

private:
    enum class HitKind : uint8_t {
        None,
        Tab,
        TabClose,
        NewTab,
        CaptionMinimize,
        CaptionMaximize,
        CaptionClose,
        NavBack,
        NavForward,
        NavUp,
        NavRefresh,
        BreadcrumbSegment,
        BreadcrumbChevron,
        AddressBarEmpty,
        SearchBoxArea,
        SearchClear,
        SearchIcon,
        CmdNew,
        CmdCut,
        CmdCopy,
        CmdPaste,
        CmdRename,
        CmdShare,
        CmdDelete,
        CmdSort,
        CmdView,
        CmdSplitPane,
        CmdMore,
        CmdDetails,
        SearchScopeFolder,
        SearchScopeEverywhere,
        SearchFilterChip,
        SearchStripClear,
        StatusIndexBadge,
        StatusViewDetails,
        StatusViewLargeIcons,
    };

    struct HitTarget {
        HitKind kind = HitKind::None;
        size_t index = 0;
        bool operator==(const HitTarget&) const = default;
    };

    struct TabLayoutItem {
        D2D1_RECT_F rect{};
        D2D1_RECT_F closeRect{};
        bool showClose = true;
    };

    struct BreadcrumbSegment {
        std::wstring label;
        std::wstring targetPath;
        float textWidthDip = 0.0f;
        D2D1_RECT_F segmentRect{};
        D2D1_RECT_F chevronRect{};
        bool hasChevron = false;
        bool visible = false;
    };

    struct FilterChipSpec {
        const wchar_t* label = L"";
        const wchar_t* value = L"";
        SearchChipCategory category = SearchChipCategory::Type;
        float textWidthDip = 0.0f;
        D2D1_RECT_F rect{};
        bool visible = false;
    };

    static LRESULT CALLBACK AddressEditSubclassProc(
        HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
        UINT_PTR uIdSubclass, DWORD_PTR dwRefData);
    static LRESULT CALLBACK SearchEditSubclassProc(
        HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
        UINT_PTR uIdSubclass, DWORD_PTR dwRefData);

    void RequestRepaint();
    void RecreateEditFont();
    void RecreateThemeBrushes();
    void DestroyGdiResources();
    void PositionNativeEdits();
    void UpdateNavBarGeometry(const D2D1_RECT_F& navRect);
    void UpdateTabBarGeometry(const D2D1_RECT_F& tabBarRect, const std::vector<ExplorerTabInfo>& tabs, bool maximized);
    void UpdateCommandBarGeometry(const D2D1_RECT_F& cmdRect);
    void UpdateSearchStripGeometry(const D2D1_RECT_F& stripRect, bool active, float statsWidthDip);
    void UpdateStatusBarGeometry(const D2D1_RECT_F& statusRect, float indexBadgeWidthDip);
    void RebuildBreadcrumbs(IDWriteFactory* dwriteFactory, IDWriteTextFormat* bodyFormat,
                            ExplorerViewKind viewKind, const std::wstring& currentPath);
    void LayoutBreadcrumbs();
    void EnsureStaticTextMetrics(Renderer& renderer);
    float MeasureTextWidth(IDWriteFactory* dwriteFactory, IDWriteTextFormat* format,
                           const std::wstring& text) const;
    void UpdateSearchPlaceholder(ExplorerViewKind viewKind, const std::wstring& currentPath);
    HitTarget HitTest(float xDip, float yDip) const;
    bool IsTargetEnabled(const HitTarget& target) const noexcept;
    POINT DipToScreenPoint(float xDip, float yDip) const;
    size_t ComputeTabDropIndex(float xDip) const noexcept;

    void RenderTabBar(Renderer& renderer, ID2D1DeviceContext* ctx, const UiTheme& theme,
                      const D2D1_RECT_F& tabBarRect, const std::vector<ExplorerTabInfo>& tabs,
                      bool windowMaximized, bool windowActive);
    void RenderNavBar(Renderer& renderer, ID2D1DeviceContext* ctx, const UiTheme& theme,
                      const D2D1_RECT_F& navRect, ExplorerViewKind viewKind,
                      bool canBack, bool canForward, bool canUp);
    void RenderCommandBar(Renderer& renderer, ID2D1DeviceContext* ctx, const UiTheme& theme,
                          const D2D1_RECT_F& cmdRect, bool hasSelection, bool canPaste,
                          bool splitPaneActive, InspectorPaneMode inspectorMode);
    void RenderSearchStrip(Renderer& renderer, ID2D1DeviceContext* ctx, const UiTheme& theme,
                           const D2D1_RECT_F& stripRect, const ExplorerSearchState& search);
    void RenderStatusBar(Renderer& renderer, ID2D1DeviceContext* ctx, const UiTheme& theme,
                         const D2D1_RECT_F& statusRect, const ExplorerStatusInfo& status,
                         FileDisplayMode displayMode);

    HWND owner_ = nullptr;
    HWND addressEdit_ = nullptr;
    HWND searchEdit_ = nullptr;
    HFONT editFont_ = nullptr;
    int editFontHeightPx_ = 18;
    float editFontDpiScale_ = 0.0f;

    HBRUSH editActiveBrush_ = nullptr;
    HBRUSH editRestBrush_ = nullptr;
    COLORREF editActiveBgColor_ = 0;
    COLORREF editRestBgColor_ = 0;
    COLORREF editTextColor_ = 0;
    COLORREF editPlaceholderColor_ = 0;
    D2D1_COLOR_F editActiveD2DColor_{};
    D2D1_COLOR_F editRestD2DColor_{};

    Callbacks callbacks_{};
    ExplorerShellRects lastRects_{};
    float dpiScale_ = 1.0f;
    bool dark_ = true;
    bool addressEditing_ = false;
    bool searchFocused_ = false;
    bool hasSearchText_ = false;
    bool suppressSearchNotify_ = false;
    bool maximizeHovered_ = false;
    bool maximizePressed_ = false;

    // Cached enablement flags from last Render() for hit testing & clicks.
    bool canBack_ = false;
    bool canForward_ = false;
    bool canUp_ = false;
    bool hasSelection_ = false;
    bool canPaste_ = false;
    bool searchStripVisible_ = false;
    std::wstring lastCurrentPath_;
    std::wstring searchPlaceholder_ = L"Search";

    // Cached static/dynamic text widths (DIPs) to keep Render allocation-free.
    bool staticMetricsMeasured_ = false;
    IDWriteFactory* measuredFactory_ = nullptr;
    float labelNewWidth_ = 28.0f;
    float labelSortWidth_ = 28.0f;
    float labelViewWidth_ = 30.0f;
    float labelDetailsWidth_ = 42.0f;
    float labelScopeFolderWidth_ = 64.0f;
    float labelScopeEverywhereWidth_ = 66.0f;
    float labelClearWidth_ = 30.0f;
    std::wstring cachedStatsText_;
    float cachedStatsWidth_ = 0.0f;
    std::wstring cachedIndexBadgeText_;
    float cachedIndexBadgeWidth_ = 60.0f;

    // Zone A layout rects
    std::vector<TabLayoutItem> tabLayouts_;
    D2D1_RECT_F newTabRect_{};
    D2D1_RECT_F captionMinRect_{};
    D2D1_RECT_F captionMaxRect_{};
    D2D1_RECT_F captionCloseRect_{};
    float tabStripLeftDip_ = 8.0f;
    float tabStripTopDip_ = 8.0f;
    float tabStripRightDip_ = 8.0f;

    // Zone B layout rects
    D2D1_RECT_F navBackRect_{};
    D2D1_RECT_F navForwardRect_{};
    D2D1_RECT_F navUpRect_{};
    D2D1_RECT_F navRefreshRect_{};
    D2D1_RECT_F addressBarRect_{};
    D2D1_RECT_F searchBoxRect_{};
    D2D1_RECT_F searchClearRect_{};
    D2D1_RECT_F searchIconRect_{};

    ExplorerViewKind cachedBreadcrumbViewKind_ = ExplorerViewKind::Home;
    std::wstring cachedBreadcrumbPath_;
    bool breadcrumbsBuilt_ = false;
    std::vector<BreadcrumbSegment> breadcrumbs_;

    // Zone C layout rects
    D2D1_RECT_F cmdNewRect_{};
    D2D1_RECT_F cmdCutRect_{};
    D2D1_RECT_F cmdCopyRect_{};
    D2D1_RECT_F cmdPasteRect_{};
    D2D1_RECT_F cmdRenameRect_{};
    D2D1_RECT_F cmdShareRect_{};
    D2D1_RECT_F cmdDeleteRect_{};
    D2D1_RECT_F cmdSortRect_{};
    D2D1_RECT_F cmdViewRect_{};
    D2D1_RECT_F cmdSplitRect_{};
    D2D1_RECT_F cmdMoreRect_{};
    D2D1_RECT_F cmdDetailsRect_{};
    bool cmdCompactLabels_ = false;
    float cmdDiv1X_ = 0.0f;
    float cmdDiv2X_ = 0.0f;

    // Zone C2 layout rects
    D2D1_RECT_F scopeContainerRect_{};
    D2D1_RECT_F scopeFolderRect_{};
    D2D1_RECT_F scopeEverywhereRect_{};
    D2D1_RECT_F searchStripClearRect_{};
    D2D1_RECT_F searchStripStatsRect_{};
    float searchStripDivX_ = 0.0f;
    std::vector<FilterChipSpec> filterChips_;

    // Zone G layout rects
    D2D1_RECT_F statusIndexBadgeRect_{};
    D2D1_RECT_F statusViewDetailsRect_{};
    D2D1_RECT_F statusViewIconsRect_{};
    float statusDivX_ = 0.0f;

    // Pointer interaction & tab drag-to-reorder state
    HitTarget hovered_{};
    HitTarget pressed_{};
    bool tabDragCandidate_ = false;
    bool draggingTab_ = false;
    size_t dragTabIndex_ = 0;
    size_t dragTargetIndex_ = 0;
    float dragStartXDip_ = 0.0f;
    float dragCurrentXDip_ = 0.0f;
};

} // namespace ffui
