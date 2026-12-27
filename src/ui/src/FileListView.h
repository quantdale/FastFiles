#pragma once

#include <array>
#include <cstdint>
#include <d2d1_1.h>
#include <dwrite.h>
#include <functional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <windows.h>
#include <wrl/client.h>

#include "ExplorerTypes.h"
#include "IconCache.h"
#include "Renderer.h"
#include "ThumbnailCache.h"
#include "UITheme.h"

namespace ffui {

// Virtualized 60-120 FPS Windows 11 File Explorer list & icon grid view.
// Supports Details (with interactive sortable/resizable columns, hover
// checkboxes, instant folder sizes with proportional bars, and Search Location
// column), ExtraLargeIcons, LargeIcons, MediumIcons, SmallIcons, Tiles, and
// List modes; multi-term Unicode search highlighting; draggable scrollbar;
// rubber-band marquee selection with auto-scroll; hit-tested single-fire
// double-click; OLE drag initiation & drop-target highlighting; full keyboard
// navigation + Unicode type-ahead; and native inline F2 rename.
class FileListView {
public:
    FileListView();
    ~FileListView();

    FileListView(const FileListView&) = delete;
    FileListView& operator=(const FileListView&) = delete;

    // --- Callbacks ---
    std::function<void(const ExplorerFileItem&)> onActivateItem;
    std::function<void()> onSelectionChanged;
    std::function<void(ExplorerSortField, bool)> onSortChanged;
    std::function<void(const std::vector<std::wstring>&)> onStartDrag;
    std::function<void(int, POINT)> onContextMenu;
    std::function<void()> onNavigateUp;
    std::function<void(const ExplorerFileItem&, const std::wstring&)> onRenameItem;
    std::function<void()> onSearchEverywhere;
    std::function<void()> onRequestRepaint;

    // --- Data & Mode Configuration ---
    void SetItems(std::vector<ExplorerFileItem> items, bool preserveSelection = false);
    bool UpdateFolderSize(const std::wstring& fullPath, uint64_t folderSizeBytes, uint64_t itemCount);
    const std::vector<ExplorerFileItem>& Items() const noexcept { return items_; }
    size_t ItemCount() const noexcept { return items_.size(); }

    void SetDisplayMode(FileDisplayMode mode);
    FileDisplayMode DisplayMode() const noexcept { return displayMode_; }

    void SetCompactMode(bool compact);
    bool CompactMode() const noexcept { return compactMode_; }

    void SetShowCheckboxes(bool show);
    bool ShowCheckboxes() const noexcept { return showCheckboxes_; }

    void SetShowFolderSizeBars(bool show) noexcept { showFolderSizeBars_ = show; }
    bool ShowFolderSizeBars() const noexcept { return showFolderSizeBars_; }

    void SetSort(ExplorerSortField field, bool ascending) noexcept;
    ExplorerSortField SortField() const noexcept { return sortField_; }
    bool SortAscending() const noexcept { return sortAscending_; }

    void SetSearchMode(bool searchMode, const std::wstring& queryText = {}, bool scopeEverywhere = false);
    bool IsSearchMode() const noexcept { return searchMode_; }
    void SetHighlightTerms(std::vector<std::wstring> terms);

    void SetLoading(bool loading) noexcept { loading_ = loading; }
    bool IsLoading() const noexcept { return loading_; }

    void SetFocused(bool focused) noexcept { isFocused_ = focused; }
    bool IsFocused() const noexcept { return isFocused_; }

    void SetEmptyState(std::wstring headline, std::wstring actionLabel = {});

    // --- Selection & Focus ---
    const std::set<int>& SelectedIndices() const noexcept { return selected_; }
    std::vector<std::wstring> SelectedPaths() const;
    std::vector<const ExplorerFileItem*> SelectedItems() const;
    size_t SelectedCount() const noexcept { return selected_.size(); }
    int FocusedIndex() const noexcept { return focusedIndex_; }
    const ExplorerFileItem* FocusedItem() const noexcept;
    uint64_t SelectedTotalBytes(bool* allKnown = nullptr) const noexcept;

    void SelectIndex(int index, bool scrollIntoView = true);
    void SelectByPath(const std::wstring& fullPath, bool scrollIntoView = true);
    void SelectAll();
    void ClearSelection();
    void InvertSelection();

    // --- Scroll & Geometry ---
    float ScrollY() const noexcept { return scrollY_; }
    void SetScrollY(float y);
    void EnsureIndexVisible(int index);
    D2D1_RECT_F GetItemRect(int index, const D2D1_RECT_F& bounds) const;
    int HitTestItem(float x, float y, const D2D1_RECT_F& bounds) const;

    // --- OLE Drop Target Support ---
    void SetDropTargetIndex(int index) noexcept { dropTargetIndex_ = index; }
    int DropTargetIndex() const noexcept { return dropTargetIndex_; }
    int HitTestDropFolder(float x, float y, const D2D1_RECT_F& bounds) const;

    // --- Type-Ahead ---
    bool HasActiveTypeAhead() const noexcept { return !typeAheadBuffer_.empty(); }
    bool ClearExpiredTypeAhead(uint64_t nowMs) noexcept;

    // --- Inline F2 Rename ---
    void AttachParentHwnd(HWND parentHwnd) noexcept { parentHwnd_ = parentHwnd; }
    bool BeginInlineRename(HWND parentHwnd, const D2D1_RECT_F& bounds, float dpiScale, bool darkTheme);
    bool BeginInlineRename();
    bool CommitInlineRename();
    void CancelInlineRename();
    bool IsRenaming() const noexcept { return renameEdit_ != nullptr && renameIndex_ >= 0; }
    HWND RenameEditHwnd() const noexcept { return renameEdit_; }
    bool HandleCtlColorEdit(HDC hdc, HWND hwndEdit, HBRUSH* outBrush, bool darkTheme);
    void UpdateInlineRenameBounds(const D2D1_RECT_F& bounds, float dpiScale);

    // --- Rendering ---
    void Render(Renderer& renderer,
                ID2D1DeviceContext* ctx,
                const D2D1_RECT_F& bounds,
                const UiTheme& theme,
                IconCache* iconCache,
                ThumbnailCache* thumbnailCache,
                bool darkTheme);
    void OnDeviceLost() noexcept;

    // --- Input Events (DIP coordinates) ---
    // OnMouseMove returns true ONLY when visual state changed (hover, resize,
    // scrollbar drag, or marquee) to avoid redundant per-pixel repaints.
    bool OnMouseMove(float x, float y, const D2D1_RECT_F& bounds, WPARAM wParam = 0);
    void OnMouseLeave();
    bool OnLButtonDown(float x, float y, const D2D1_RECT_F& bounds, bool ctrl, bool shift);
    bool OnLButtonUp(float x, float y, const D2D1_RECT_F& bounds, bool ctrl, bool shift);
    bool OnLButtonDblClk(float x, float y, const D2D1_RECT_F& bounds);
    bool OnRButtonDown(float x, float y, const D2D1_RECT_F& bounds);
    bool OnRButtonUp(float x, float y, const D2D1_RECT_F& bounds, POINT screenPt);
    bool OnMouseWheel(int wheelDelta, float x, float y, const D2D1_RECT_F& bounds);
    bool OnKeyDown(WPARAM vk, bool ctrl, bool shift);
    bool OnChar(wchar_t ch);

    HCURSOR GetCursorForPoint(float x, float y, const D2D1_RECT_F& bounds) const;
    bool TickMarqueeAutoScroll(const D2D1_RECT_F& bounds);
    bool IsMarqueeDragging() const noexcept { return marqueeActive_; }
    bool IsCapturingPointer() const noexcept {
        return marqueePending_ || marqueeActive_ || scrollbarDragging_ ||
               resizingColumn_ >= 0 || pendingDrag_;
    }

    // Utility exposed for testing/reuse.
    static std::vector<std::wstring> ParseHighlightTerms(const std::wstring& query);
    static std::vector<std::pair<uint32_t, uint32_t>> FindHighlightSpans(
        const std::wstring& text, const std::vector<std::wstring>& terms);

private:
    enum class DetailsCol : int {
        Name = 0,
        DateModified = 1,
        Type = 2,
        Size = 3,
        Location = 4,
        Count = 5
    };

    struct GridMetrics {
        float cellWidth = 0.0f;
        float cellHeight = 0.0f;
        float gapX = 0.0f;
        float gapY = 0.0f;
        float padX = 0.0f;
        float padY = 0.0f;
        int columns = 1;
        int totalRows = 0;
        float contentHeight = 0.0f;
    };

    struct ColumnLayout {
        int visibleCount = 4;
        std::array<float, 5> left{};
        std::array<float, 5> right{};
        float checkboxLeft = 0.0f;
        float checkboxRight = 0.0f;
    };

    struct ScrollbarGeometry {
        bool visible = false;
        D2D1_RECT_F track{};
        D2D1_RECT_F thumb{};
        float maxScrollY = 0.0f;
    };

    // Layout computation
    float ListTop(const D2D1_RECT_F& bounds) const noexcept;
    float DetailsRowHeight() const noexcept;
    GridMetrics ComputeGridMetrics(const D2D1_RECT_F& bounds) const noexcept;
    float ComputeContentHeight(const D2D1_RECT_F& bounds) const noexcept;
    float ComputeMaxScrollY(const D2D1_RECT_F& bounds) const noexcept;
    void ClampScrollY(const D2D1_RECT_F& bounds) noexcept;
    ColumnLayout ComputeDetailsColumns(const D2D1_RECT_F& bounds) const noexcept;
    ScrollbarGeometry ComputeScrollbar(const D2D1_RECT_F& bounds) const noexcept;
    D2D1_RECT_F ComputeCheckboxRect(int index, const D2D1_RECT_F& itemRect, const ColumnLayout& cols) const noexcept;
    D2D1_RECT_F ComputeEmptyActionRect(const D2D1_RECT_F& bounds) const noexcept;
    D2D1_RECT_F ComputeInlineRenameRect(int index, const D2D1_RECT_F& bounds) const;
    D2D1_RECT_F ComputeHeaderCheckboxRect(const D2D1_RECT_F& bounds, const ColumnLayout& cols) const noexcept;
    int HitTestDetailsHeader(float x, float y, const D2D1_RECT_F& bounds, int* outDividerCol) const noexcept;
    float MeasureDetailsNameEnd(int index, const ColumnLayout& cols) const;
    void AutoFitDetailsColumn(int colIndex, const D2D1_RECT_F& bounds);

    // Cached text formats (device-independent)
    void EnsureTextFormats(IDWriteFactory* dwriteFactory);

    // Rendering helpers
    void RenderDetailsHeader(Renderer& renderer, ID2D1DeviceContext* ctx,
                             const D2D1_RECT_F& bounds, const ColumnLayout& cols,
                             const UiTheme& theme);
    void RenderDetailsRows(Renderer& renderer, ID2D1DeviceContext* ctx,
                           const D2D1_RECT_F& bounds, const ColumnLayout& cols,
                           const UiTheme& theme, IconCache* iconCache, bool darkTheme);
    void RenderGridItems(Renderer& renderer, ID2D1DeviceContext* ctx,
                         const D2D1_RECT_F& bounds, const UiTheme& theme,
                         IconCache* iconCache, ThumbnailCache* thumbnailCache, bool darkTheme);
    void RenderCheckbox(Renderer& renderer, ID2D1DeviceContext* ctx,
                        const D2D1_RECT_F& boxRect, bool checked, bool hovered,
                        const UiTheme& theme);
    void RenderItemVisual(Renderer& renderer, ID2D1DeviceContext* ctx,
                          const ExplorerFileItem& item, const D2D1_RECT_F& iconRect,
                          UINT thumbPx, bool allowThumbnail,
                          const UiTheme& theme, IconCache* iconCache,
                          ThumbnailCache* thumbnailCache);
    void RenderHighlightedText(Renderer& renderer, ID2D1DeviceContext* ctx,
                               IDWriteTextFormat* format, const std::wstring& text,
                               const D2D1_RECT_F& rect, D2D1_COLOR_F textColor,
                               const UiTheme& theme, bool darkTheme);
    void RenderMarquee(Renderer& renderer, ID2D1DeviceContext* ctx,
                       const D2D1_RECT_F& bounds, const UiTheme& theme);
    void RenderScrollbar(Renderer& renderer, ID2D1DeviceContext* ctx,
                         const ScrollbarGeometry& sb, const UiTheme& theme, bool darkTheme);
    void RenderEmptyState(Renderer& renderer, ID2D1DeviceContext* ctx,
                          const D2D1_RECT_F& bounds, const UiTheme& theme);
    void RenderTypeAheadPill(Renderer& renderer, ID2D1DeviceContext* ctx,
                             const D2D1_RECT_F& bounds, const UiTheme& theme);

    // Selection & marquee helpers
    void UpdateMarqueeSelection(const D2D1_RECT_F& bounds);
    void RebuildPathLookup();
    void RecomputeMaxFolderSize() noexcept;
    void NotifySelectionChanged();

    // Inline rename subclass
    static LRESULT CALLBACK RenameEditSubclassProc(
        HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
        UINT_PTR subclassId, DWORD_PTR refData);

    // Data
    std::vector<ExplorerFileItem> items_;
    std::unordered_map<std::wstring, size_t> pathToIndex_;
    uint64_t maxFolderSizeBytes_ = 0;

    // Mode & sort state
    FileDisplayMode displayMode_ = FileDisplayMode::Details;
    bool compactMode_ = false;
    bool showCheckboxes_ = false;
    bool showFolderSizeBars_ = true;
    ExplorerSortField sortField_ = ExplorerSortField::Name;
    bool sortAscending_ = true;
    bool searchMode_ = false;
    std::wstring searchQuery_;
    bool searchScopeEverywhere_ = false;
    std::vector<std::wstring> highlightTerms_;
    bool loading_ = false;
    bool isFocused_ = true;
    std::wstring customEmptyHeadline_;
    std::wstring customEmptyActionLabel_;

    // Details column widths
    std::array<float, 5> colWidths_{340.0f, 156.0f, 136.0f, 108.0f, 240.0f};
    bool userResizedColumns_ = false;
    int resizingColumn_ = -1;
    float resizeStartX_ = 0.0f;
    float resizeStartWidth_ = 0.0f;

    // Selection & focus
    std::set<int> selected_;
    int anchorIndex_ = -1;
    int focusedIndex_ = -1;
    int dropTargetIndex_ = -1;

    // Hover state
    int hoveredIndex_ = -1;
    bool hoveredCheckbox_ = false;
    bool hoveredHeaderCheckbox_ = false;
    int hoveredHeaderCol_ = -1;
    int hoveredDividerCol_ = -1;
    bool hoveredScrollbar_ = false;
    bool hoveredEmptyAction_ = false;
    bool pressedEmptyAction_ = false;

    // Scroll state
    float scrollY_ = 0.0f;
    bool scrollbarDragging_ = false;
    float scrollbarDragOffsetY_ = 0.0f;

    // Drag & marquee state
    bool pendingDrag_ = false;
    int pendingDragIndex_ = -1;
    int deferredCollapseIndex_ = -1;
    float dragStartX_ = 0.0f;
    float dragStartY_ = 0.0f;

    struct MarqueeHitRange {
        int firstRow = -1;
        int lastRow = -1;
        int firstCol = -1;
        int lastCol = -1;
        bool valid = false;
        bool operator==(const MarqueeHitRange& o) const noexcept = default;
    };

    bool marqueePending_ = false;
    bool marqueeActive_ = false;
    bool marqueeCtrl_ = false;
    bool marqueeShift_ = false;
    int marqueeClickedRow_ = -1;
    float marqueeStartX_ = 0.0f;
    float marqueeStartContentY_ = 0.0f;
    float marqueeCurrentX_ = 0.0f;
    float marqueeCurrentY_ = 0.0f;
    float marqueeCurrentContentY_ = 0.0f;
    std::set<int> marqueeBaseSelection_;
    MarqueeHitRange lastMarqueeRange_{};

    // Type-ahead
    std::wstring typeAheadBuffer_;
    uint64_t typeAheadTimestampMs_ = 0;

    // Cached last paint context (for parameterless BeginInlineRename / EnsureIndexVisible)
    HWND parentHwnd_ = nullptr;
    D2D1_RECT_F lastBounds_{};
    float lastDpiScale_ = 1.0f;
    bool lastDarkTheme_ = false;

    // Inline F2 rename state
    HWND renameEdit_ = nullptr;
    HFONT renameFont_ = nullptr;
    HBRUSH renameBgBrush_ = nullptr;
    COLORREF renameBgColor_ = 0;
    int renameIndex_ = -1;
    bool inRenameTransition_ = false;

    // Device-independent cached DirectWrite formats
    Microsoft::WRL::ComPtr<IDWriteFactory> dwriteFactory_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> bodyLeftFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> bodyRightFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> captionRightFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> iconLabelWrapFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> emptyGlyphFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> emptyTitleFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> emptyBodyFormat_;
};

} // namespace ffui
