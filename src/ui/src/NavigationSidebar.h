#pragma once

#include <functional>
#include <string>
#include <vector>
#include <windows.h>

#include "NavigationWorkspace.h"
#include "DriveInfo.h"
#include "UITheme.h"
#include "UiaProviderBase.h"

namespace ffui {

class NavigationSidebarUiaProvider;

class NavigationSidebar {
public:
    struct NavigationTarget {
        std::wstring path;
        std::wstring displayName;
        bool openInNewTab = false;
        // quick-access-home 5.1: true when the target is the Home surface (its
        // path is empty; checked by the shell before the filesystem branches).
        bool isHome = false;
        // final-product-completion-and-production-readiness 2.1: tool workspaces
        // also have empty paths and must not be treated as This PC / unavailable.
        bool isSearch = false;
        bool isStorage = false;
    };
    using NavigateHandler = std::function<void(const NavigationTarget&)>;

    ~NavigationSidebar();
    bool Initialize(HWND owner, NavigationWorkspace* workspace, NavigateHandler navigate);
    void Reposition();
    void Refresh();
    int Width() const;
    HWND Window() const { return window_; }
    void SetDarkTheme(bool dark);
    void OnDpiChanged();
    void SetLayoutChangedCallback(std::function<void()> cb) { layoutChanged_ = std::move(cb); }
    // ui-v3 hardening: true only when the selected glyph font maps the codepoint.
    bool GlyphMapped(wchar_t glyph);
    // quick-access-home 5.1: invoked after the context-menu bookmark edits
    // (rename/remove/reorder) commit so the shell can refresh the Home surface.
    void SetBookmarksChangedCallback(std::function<void()> cb);
    // ui-v3 sidebar: keyboard-focus seam. The shell can drive focus across nav
    // items without owning the row layout; -1 clears. The focus ring renders
    // independently of hover and selection.
    void SetFocusedRow(int row);
    int FocusedRow() const { return focusedRow_; }
    bool IsCollapsed() const;
    void ToggleCollapsed();
    void UpdateLayout();
    IRawElementProviderFragmentRoot* EnsureUiaProvider();
    void ReleaseUiaProvider();
    bool HasUiaProvider() const noexcept { return uiaHandedOut_; }
    // final-product-completion-and-production-readiness 2.2: selected-state for
    // Fast Search / Storage Analysis while those workspaces occupy contentRect.
    enum class ActiveWorkspace { Browse, Home, Search, Storage };
    void SetActiveWorkspace(ActiveWorkspace workspace);
    void SetDriveMetadata(std::vector<DriveMetadata> drives);
    void SetActionCallback(std::function<void(const std::wstring& action, const std::wstring& path)> cb) {
        actionCallback_ = std::move(cb);
    }

private:
    friend class NavigationSidebarUiaProvider;

    enum class RowKind { Section, Item };
    struct Row {
        RowKind kind;
        int section;
        size_t item;
        RECT bounds{};
        std::wstring label;
        std::wstring path;
        bool home = false;
        bool search = false;
        bool storage = false;
    };
    // ui-v3 sidebar: interactive targets of the collapsed icon rail.
    enum class RailHit { None, Home, Search, Storage, Expand };
    struct UiaRowSnapshot {
        int rowIndex = -1;
        int itemKind = 0;
        uint64_t identityHash = 0;
        std::wstring name;
        std::wstring automationId;
        RECT clientRect{};
        bool enabled = true;
        bool selected = false;
        bool focused = false;
        bool offscreen = false;
    };

    static LRESULT CALLBACK WindowProcThunk(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    void RebuildRows();
    void LayoutRows(const RECT& client);
    void Draw(HDC dc, const RECT& client);
    void ToggleSection(int section);

    // ui-v3 sidebar: density-driven row metrics (physical pixels).
    int ItemHeightPx() const;
    int SectionHeightPx() const;
    int Scaled(int dipValue) const;
    int Scaled(float dipValue) const;
    int HitTestRow(const POINT& point) const;
    int CurrentRowIndex() const;
    bool IsRowCurrent(const Row& row) const;
    void EnsureRowVisible(int index);
    void ClampScroll(int clientHeight);
    void ActivateRow(int index, bool openInNewTab);
    void ActivateRail(RailHit hit, bool openInNewTab);
    bool IsRailSelected(RailHit hit) const;
    RECT RailButtonClientRect(RailHit hit) const;
    std::vector<UiaRowSnapshot> BuildUiaActionableRows() const;
    bool FindUiaRowByIdentity(int itemKind, uint64_t identityHash, UiaRowSnapshot& out) const;
    bool FindUiaRowAtClientPoint(POINT clientPt, UiaRowSnapshot& out) const;
    bool FindFocusedUiaRow(UiaRowSnapshot& out) const;
    bool FindSelectedUiaRow(UiaRowSnapshot& out) const;
    void ActivateRowByIdentity(int itemKind, uint64_t identityHash);
    void FocusRowByIdentity(int itemKind, uint64_t identityHash);
    int NextItemRow(int current, int direction) const;
    void DrawRail(HDC dc, const RECT& client, const UiTheme& theme, bool highContrast, COLORREF background);
    RailHit HitTestRail(const POINT& point, const RECT& client) const;
    void EnsureFonts();
    void ReleaseFonts();
    void EnsureTooltip();
    void RefreshTools(const RECT& client);

    HWND owner_ = nullptr;
    HWND window_ = nullptr;
    HWND tooltip_ = nullptr;
    NavigationWorkspace* workspace_ = nullptr;
    NavigateHandler navigate_;
    std::function<void()> bookmarksChanged_;
    std::function<void()> layoutChanged_;
    std::vector<Row> rows_;
    bool darkTheme_ = false;
    int hoveredRow_ = -1;
    // ui-v3 sidebar: transient press feedback and keyboard-focus tracking.
    int pressedRow_ = -1;
    int focusedRow_ = -1;
    int scrollY_ = 0;
    int contentHeight_ = 0;
    RECT collapseButtonRect_{};
    bool collapseHovered_ = false;
    bool collapsePressed_ = false;
    UiaOwnerStatePtr uiaState_;
    IRawElementProviderSimple* uiaProvider_ = nullptr;
    bool uiaClosing_ = false;
    bool uiaHandedOut_ = false;
    RailHit hoveredRail_ = RailHit::None;
    RailHit pressedRail_ = RailHit::None;
    // ui-v3 sidebar: shared GDI fonts (body/caption/glyph), recreated on DPI change.
    HFONT bodyFont_ = nullptr;
    HFONT captionFont_ = nullptr;
    HFONT glyphFont_ = nullptr;
    bool glyphsAvailable_ = false;
    // ui-v3 hardening: per-glyph coverage (face-name match alone painted
    // tofu on builds where individual MDL2 codepoints are unmapped).
    bool glyphsHome_ = false;
    bool glyphsFolder_ = false;
    bool glyphsSearch_ = false;
    bool glyphsStorage_ = false;
    ActiveWorkspace activeWorkspace_ = ActiveWorkspace::Browse;
    float fontScale_ = 0.0f;
    // ui-v3 sidebar: tooltip tools are (re)added after the next paint lays out
    // row rects; tooltipIds_ tracks what must be removed first.
    bool toolsDirty_ = true;
    std::vector<UINT_PTR> tooltipIds_;
    std::wstring tooltipText_;
    std::vector<DriveMetadata> driveMetadata_;
    std::function<void(const std::wstring& action, const std::wstring& path)> actionCallback_;
};

} // namespace ffui
