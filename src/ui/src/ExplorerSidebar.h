#pragma once

#include <cstdint>
#include <d2d1.h>
#include <functional>
#include <string>
#include <vector>
#include <windows.h>

#include "DriveInfo.h"
#include "ExplorerTypes.h"
#include "IconCache.h"
#include "Renderer.h"
#include "UITheme.h"

namespace ffui {

enum class SidebarItemKind : uint8_t {
    Home,
    Gallery,
    PinnedFolder,
    DiskMap,
    StorageAnalysis,
    ThisPc,
    Drive,
    Folder,
    Network,
    RecycleBin,
};

struct SidebarItem {
    SidebarItemKind kind = SidebarItemKind::Folder;
    ExplorerViewKind viewKind = ExplorerViewKind::Folder;
    std::wstring label;
    std::wstring path;
    bool isPinned = false;
    bool isCustomPin = false;
    bool isExpanded = false;
    bool canExpand = false;
    int depth = 0;
    UINT driveType = DRIVE_UNKNOWN;
    uint64_t driveTotalBytes = 0;
    uint64_t driveUsedBytes = 0;
    bool driveSpaceKnown = false;
};

// Windows 11 Fluent 2 Left Navigation Pane painted directly over the
// translucent Mica Alt sidebar region. Uses a flat visible-row projection over
// an arena-backed tree with bounded lazy subfolder enumeration, interactive
// draggable scrollbar, and OLE drag-drop target highlighting.
class ExplorerSidebar {
public:
    ExplorerSidebar();

    // Callbacks wired by the shell (zero focus traps).
    std::function<void(const SidebarItem& item)> onNavigate;
    std::function<void(const SidebarItem& item)> onOpenInNewTab;
    std::function<void(const SidebarItem& item, POINT screenPt)> onContextMenu;

    // Re-queries Windows known folders and mounted drives while preserving
    // expanded tree paths across refreshes.
    void Refresh(const std::vector<std::wstring>& pinnedPaths = {});

    // Replaces drive metadata (for callers querying drives off the UI thread)
    // and rebuilds the visible projection cleanly.
    void SetDrives(std::vector<DriveMetadata> drives);

    // Sets the active destination highlighted with the Fluent 2 accent pill.
    void SetActiveDestination(ExplorerViewKind viewKind, const std::wstring& activePath);

    // Expands This PC -> matching Drive -> ancestor subfolders for path.
    void ExpandPathInTree(const std::wstring& path);

    // Paints the navigation pane directly over bounds (zero per-frame brush
    // allocations via Renderer::SolidBrush and Renderer::GetTextFormat).
    void Render(ID2D1DeviceContext* ctx,
                Renderer& renderer,
                const UiTheme& theme,
                const D2D1_RECT_F& bounds,
                IconCache* iconCache = nullptr);

    // Pointer interaction handlers (return true only when repaint is needed).
    bool OnMouseMove(float xDip, float yDip, const D2D1_RECT_F& bounds);
    void OnMouseLeave();
    bool OnLButtonDown(float xDip, float yDip, const D2D1_RECT_F& bounds);
    bool OnLButtonDblClk(float xDip, float yDip, const D2D1_RECT_F& bounds);
    bool OnLButtonUp(float xDip, float yDip);
    bool OnMButtonUp(float xDip, float yDip, const D2D1_RECT_F& bounds);
    bool OnRButtonUp(float xDip, float yDip, const D2D1_RECT_F& bounds, POINT screenPt);
    bool OnMouseWheel(float xDip, float yDip, float wheelDelta, const D2D1_RECT_F& bounds);

    bool IsDraggingScrollbar() const noexcept { return draggingScrollbar_; }

    // OLE Drag-Drop target helpers: return the hovered filesystem folder path
    // (or empty string if none) and render a crisp dropTargetStroke outline.
    std::wstring HitTestDropPath(float xDip, float yDip, const D2D1_RECT_F& bounds) const;
    std::wstring SetDropTargetPoint(float xDip, float yDip);
    std::wstring SetDropTargetPoint(float xDip, float yDip, const D2D1_RECT_F& bounds);
    void ClearDropTarget();

    const std::vector<DriveMetadata>& Drives() const noexcept { return drives_; }

private:
    enum class RowKind : uint8_t {
        Item,
        Separator,
        SectionHeader,
    };

    struct TreeNode {
        int id = -1;
        int parentId = -1;
        RowKind rowKind = RowKind::Item;
        SidebarItem item{};
        wchar_t glyph = 0;
        bool useFolderBitmap = false;
        bool childrenLoaded = false;
        std::vector<int> children;
    };

    struct VisibleRow {
        int nodeId = -1;
        float top = 0.0f;
        float bottom = 0.0f;
    };

    struct RowGeometry {
        D2D1_RECT_F rowRect{};
        D2D1_RECT_F pillRect{};
        D2D1_RECT_F chevronRect{};
        D2D1_RECT_F iconRect{};
        D2D1_RECT_F textRect{};
        D2D1_RECT_F pinRect{};
        D2D1_RECT_F driveBarTrack{};
    };

    struct ScrollbarGeometry {
        bool visible = false;
        float maxScroll = 0.0f;
        D2D1_RECT_F hitRect{};
        D2D1_RECT_F trackRect{};
        D2D1_RECT_F thumbRect{};
        D2D1_RECT_F thumbHitRect{};
    };

    void RebuildTree(bool preserveExpandedState);
    int AddNode(TreeNode node);
    int AddSeparator();
    int AddSectionHeader(const std::wstring& title);
    void RebuildVisibleRows();
    void AppendVisibleSubtree(int nodeId, float& cursorY, bool& prevWasItem);
    void EnsureChildrenLoaded(int nodeId);
    bool ToggleExpandNode(int nodeId);
    void ClampScroll(const D2D1_RECT_F& bounds);
    void EnsureRowVisible(int rowIndex, const D2D1_RECT_F& bounds);

    ScrollbarGeometry ComputeScrollbarGeometry(const D2D1_RECT_F& bounds) const;
    RowGeometry ComputeRowGeometry(int rowIndex, const D2D1_RECT_F& bounds, bool scrollbarVisible) const;
    int HitTestRow(float xDip, float yDip, const D2D1_RECT_F& bounds) const;
    int FindActiveRowIndex() const;
    bool IsValidDropTargetNode(const TreeNode& node) const noexcept;

    bool initialized_ = false;
    bool thisPcExpanded_ = true;
    int thisPcNodeId_ = -1;

    std::vector<std::wstring> customPinnedPaths_;
    std::vector<DriveMetadata> drives_;
    std::vector<TreeNode> nodes_;
    std::vector<int> rootNodeIds_;
    std::vector<VisibleRow> rows_;

    ExplorerViewKind activeViewKind_ = ExplorerViewKind::Home;
    std::wstring activePath_;
    std::wstring activePathNormalized_;
    int lastActivatedNodeId_ = -1;

    D2D1_RECT_F lastBounds_{};
    float contentHeight_ = 0.0f;
    float scrollY_ = 0.0f;

    int hoveredRow_ = -1;
    int hoveredChevronRow_ = -1;
    int pressedRow_ = -1;
    int dropTargetRow_ = -1;

    bool scrollbarHovered_ = false;
    bool draggingScrollbar_ = false;
    float scrollbarDragAnchorY_ = 0.0f;
    float scrollbarDragStartScrollY_ = 0.0f;
};

} // namespace ffui
