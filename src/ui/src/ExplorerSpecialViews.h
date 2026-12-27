#pragma once

#include <atomic>
#include <cstdint>
#include <d2d1_1.h>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>

#include "DriveInfo.h"
#include "ExplorerTypes.h"
#include "IconCache.h"
#include "Renderer.h"
#include "ThumbnailCache.h"
#include "UITheme.h"

namespace ffui {

// Posted to the host HWND when GalleryView's background enumeration finishes
// a scan generation. Host calls GalleryView::ConsumePendingResults() and repaints.
inline constexpr UINT WM_APP_GALLERY_ITEMS_READY = WM_APP + 72;

// Reusable Windows 11 Fluent 2 interactive draggable vertical scrollbar used
// by HomeView, ThisPcView, and GalleryView. Zero per-frame brush allocations.
class SpecialViewScrollbar {
public:
    static constexpr float kTrackHitWidth = 14.0f;

    void SetMetrics(const D2D1_RECT_F& viewportRect, float contentHeightDip) noexcept;

    float Offset() const noexcept { return scrollY_; }
    float MaxOffset() const noexcept { return maxScrollY_; }
    bool Visible() const noexcept { return maxScrollY_ > 0.5f; }
    bool IsDragging() const noexcept { return dragging_; }
    bool IsHovered() const noexcept { return hovered_; }

    void SetOffset(float offsetDip) noexcept;
    bool ScrollBy(float deltaDip) noexcept;
    bool ScrollByWheel(int wheelDelta, float stepDip = 56.0f) noexcept;
    bool EnsureVisible(float itemTopDip, float itemBottomDip, float paddingDip = 12.0f) noexcept;

    bool HitTestTrack(float xDip, float yDip) const noexcept;
    bool OnMouseMove(float xDip, float yDip) noexcept;
    bool OnMouseLeave() noexcept;
    bool OnLButtonDown(float xDip, float yDip) noexcept;
    bool OnLButtonUp() noexcept;

    void Render(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme) const;

private:
    D2D1_RECT_F TrackRect() const noexcept;
    D2D1_RECT_F ThumbRect() const noexcept;

    D2D1_RECT_F viewport_{};
    float contentHeight_ = 0.0f;
    float scrollY_ = 0.0f;
    float maxScrollY_ = 0.0f;
    bool hovered_ = false;
    bool dragging_ = false;
    float dragGrabOffsetY_ = 0.0f;
};

// ---------------------------------------------------------------------------
// 1. HomeView (Windows 11 23H2 / 24H2 Explorer Home)
// ---------------------------------------------------------------------------

struct HomeQuickAccessItem {
    std::wstring name;
    std::wstring path;
    std::wstring parentCaption; // e.g., L"This PC" or parent folder name
    std::wstring iconGlyph;     // Fluent glyph fallback when IconCache not ready
    bool pinned = true;
};

struct HomeListItem {
    std::wstring name;
    std::wstring fullPath;
    std::wstring parentPath;
    std::wstring extension;     // lowercase with leading dot, e.g. L".pdf"
    uint64_t modifiedTime = 0;  // Windows FILETIME
    uint64_t sizeBytes = 0;
    uint32_t attributes = 0;
    bool isDirectory = false;
    bool isCloudPlaceholder = false;
    bool pinned = false;
};

struct HomeViewCallbacks {
    std::function<void(const std::wstring& path)> onOpenFolder;
    std::function<void(const std::wstring& path)> onOpenFile;
    std::function<void(const std::optional<ExplorerFileItem>& item)> onSelectionChanged;
    std::function<void(const std::wstring& path, POINT screenPt)> onContextMenu;
    std::function<void(const std::wstring& path, bool pinned)> onTogglePin;
    std::function<void()> onRequestRepaint;
};

class HomeView {
public:
    HomeView();

    void SetCallbacks(HomeViewCallbacks callbacks);
    void SetQuickAccessItems(std::vector<HomeQuickAccessItem> items);
    void SetFavoriteItems(std::vector<HomeListItem> items);
    void SetRecentItems(std::vector<HomeListItem> items);

    // Populates Quick Access (Desktop, Downloads, Documents, Pictures, Music,
    // Videos + user pinnedFolders), Favorites (pinnedItems), and Recent
    // (recentFolders + Windows %APPDATA%\Microsoft\Windows\Recent safely
    // without hydrating cloud files or touching offline network shares).
    void PopulateDefaults(const std::vector<std::wstring>& pinnedFolders = {},
                          const std::vector<std::wstring>& recentFolders = {},
                          const std::vector<HomeListItem>& favoriteItems = {});
    void Refresh();

    void SetBounds(const D2D1_RECT_F& bounds);
    void Render(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme, IconCache* iconCache);

    bool OnMouseMove(float xDip, float yDip);
    bool OnMouseLeave();
    bool OnLButtonDown(float xDip, float yDip, bool ctrlDown = false, bool shiftDown = false);
    bool OnLButtonUp(float xDip, float yDip);
    bool OnLButtonDblClk(float xDip, float yDip);
    bool OnRButtonUp(float xDip, float yDip, POINT screenPt);
    bool OnMouseWheel(float xDip, float yDip, int wheelDelta);
    bool OnKeyDown(UINT vk);

    bool IsScrollbarDragging() const noexcept { return scrollbar_.IsDragging(); }
    std::optional<ExplorerFileItem> SelectedItem() const;
    std::wstring SelectedPath() const;
    size_t TotalItemCount() const noexcept;
    void ClearSelection();

private:
    enum class HitKind : uint8_t {
        None,
        HeaderQuickAccess,
        HeaderFavorites,
        HeaderRecent,
        QuickAccessCard,
        QuickAccessPin,
        FavoriteRow,
        RecentRow,
    };

    struct HitResult {
        HitKind kind = HitKind::None;
        int index = -1;
    };

    struct LayoutEntry {
        HitKind kind = HitKind::None;
        int index = -1;
        D2D1_RECT_F rect{};    // content-space coordinates (scroll-unadjusted)
        D2D1_RECT_F pinRect{}; // optional pin button rect inside QuickAccessCard
    };

    void RebuildLayout();
    HitResult HitTest(float xDip, float yDip) const noexcept;
    void SelectItem(HitKind kind, int index, bool ensureVisible);
    void ActivateItem(HitKind kind, int index);
    std::optional<ExplorerFileItem> BuildFileItem(HitKind kind, int index) const;
    std::wstring PathForHit(HitKind kind, int index) const;
    void NotifyRepaint();

    HomeViewCallbacks callbacks_{};
    D2D1_RECT_F bounds_{};
    SpecialViewScrollbar scrollbar_{};

    std::vector<HomeQuickAccessItem> quickAccess_;
    std::vector<HomeListItem> favorites_;
    std::vector<HomeListItem> recent_;

    std::vector<std::wstring> lastPinnedFolders_;
    std::vector<std::wstring> lastRecentFolders_;
    std::vector<HomeListItem> lastFavoriteItems_;

    bool quickAccessExpanded_ = true;
    bool favoritesExpanded_ = true;
    bool recentExpanded_ = true;

    D2D1_RECT_F headerQuickAccessRect_{};
    D2D1_RECT_F headerFavoritesRect_{};
    D2D1_RECT_F headerRecentRect_{};
    D2D1_RECT_F favoritesEmptyRect_{};
    D2D1_RECT_F recentColumnHeaderRect_{};
    D2D1_RECT_F recentEmptyRect_{};
    int quickAccessCols_ = 3;
    std::vector<LayoutEntry> layoutEntries_;
    float contentHeight_ = 0.0f;
    bool layoutDirty_ = true;

    HitResult hovered_{};
    HitResult pressed_{};
    HitKind selectedKind_ = HitKind::None;
    int selectedIndex_ = -1;
};

// ---------------------------------------------------------------------------
// 2. ThisPcView (Windows 11 23H2 / 24H2 Explorer This PC)
// ---------------------------------------------------------------------------

struct ThisPcViewCallbacks {
    std::function<void(const std::wstring& path)> onOpenPath;
    std::function<void(const std::wstring& driveRoot)> onOpenDiskMap;
    std::function<void(const std::optional<ExplorerFileItem>& item)> onSelectionChanged;
    std::function<void(const std::wstring& path, POINT screenPt)> onContextMenu;
    std::function<void()> onRequestRepaint;
};

class ThisPcView {
public:
    ThisPcView();

    void SetCallbacks(ThisPcViewCallbacks callbacks);

    // Queries mounted drives safely via QueryAllDriveMetadata() (DriveInfo.h)
    // without blocking on offline network shares, and refreshes Quick Folders.
    void RefreshDrives();
    void SetDrives(std::vector<DriveMetadata> drives);
    void SetFolders(std::vector<HomeQuickAccessItem> folders);

    const std::vector<DriveMetadata>& Drives() const noexcept { return drives_; }

    void SetBounds(const D2D1_RECT_F& bounds);
    void Render(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme, IconCache* iconCache);

    bool OnMouseMove(float xDip, float yDip);
    bool OnMouseLeave();
    bool OnLButtonDown(float xDip, float yDip, bool ctrlDown = false, bool shiftDown = false);
    bool OnLButtonUp(float xDip, float yDip);
    bool OnLButtonDblClk(float xDip, float yDip);
    bool OnRButtonUp(float xDip, float yDip, POINT screenPt);
    bool OnMouseWheel(float xDip, float yDip, int wheelDelta);
    bool OnKeyDown(UINT vk);

    bool IsScrollbarDragging() const noexcept { return scrollbar_.IsDragging(); }
    std::optional<ExplorerFileItem> SelectedItem() const;
    std::wstring SelectedPath() const;
    size_t TotalItemCount() const noexcept { return drives_.size() + folders_.size(); }
    void ClearSelection();

private:
    enum class HitKind : uint8_t {
        None,
        HeaderDrives,
        HeaderFolders,
        DriveCard,
        DriveDiskMapButton,
        FolderCard,
    };

    struct HitResult {
        HitKind kind = HitKind::None;
        int index = -1;
    };

    struct DriveCardLayout {
        int driveIndex = -1;
        D2D1_RECT_F cardRect{};
        D2D1_RECT_F diskMapRect{};
    };

    struct FolderCardLayout {
        int folderIndex = -1;
        D2D1_RECT_F cardRect{};
    };

    void RebuildLayout();
    HitResult HitTest(float xDip, float yDip) const noexcept;
    void SelectItem(HitKind kind, int index, bool ensureVisible);
    void ActivateItem(HitKind kind, int index);
    std::optional<ExplorerFileItem> BuildFileItem(HitKind kind, int index) const;
    std::wstring PathForHit(HitKind kind, int index) const;
    bool IsSystemDrive(const DriveMetadata& drive) const noexcept;
    void NotifyRepaint();

    ThisPcViewCallbacks callbacks_{};
    D2D1_RECT_F bounds_{};
    SpecialViewScrollbar scrollbar_{};

    std::vector<DriveMetadata> drives_;
    std::vector<HomeQuickAccessItem> folders_;
    wchar_t systemDriveLetter_ = L'C';

    bool drivesExpanded_ = true;
    bool foldersExpanded_ = true;

    D2D1_RECT_F headerDrivesRect_{};
    D2D1_RECT_F headerFoldersRect_{};
    std::vector<DriveCardLayout> driveLayouts_;
    std::vector<FolderCardLayout> folderLayouts_;
    int driveCols_ = 3;
    int folderCols_ = 3;
    float contentHeight_ = 0.0f;
    bool layoutDirty_ = true;

    HitResult hovered_{};
    HitResult pressed_{};
    HitKind selectedKind_ = HitKind::None;
    int selectedIndex_ = -1;
};

// ---------------------------------------------------------------------------
// 3. GalleryView (Windows 11 23H2 / 24H2 Explorer Gallery)
// ---------------------------------------------------------------------------

enum class GalleryTileSize : uint8_t {
    Small,  // 104x104 DIP
    Medium, // 144x144 DIP (default)
    Large,  // 200x200 DIP
};

struct GalleryMonthGroup {
    uint16_t year = 0;
    uint16_t month = 0;
    std::wstring headerLabel; // e.g., L"December 2026"
    size_t startItemIndex = 0;
    size_t itemCount = 0;
};

struct GalleryViewCallbacks {
    std::function<void(const std::wstring& path)> onOpenFile;
    std::function<void(const std::optional<ExplorerFileItem>& item)> onSelectionChanged;
    std::function<void(const ExplorerFileItem& item)> onQuickLook;
    std::function<void(const std::wstring& path, POINT screenPt)> onContextMenu;
    std::function<void()> onRequestRepaint;
};

class GalleryView {
public:
    explicit GalleryView(HWND notifyHwnd = nullptr);
    ~GalleryView();

    GalleryView(const GalleryView&) = delete;
    GalleryView& operator=(const GalleryView&) = delete;

    void SetNotifyHwnd(HWND hwnd) noexcept;
    void SetCallbacks(GalleryViewCallbacks callbacks);

    // Optional custom source folders. Passing empty reverts to default
    // Pictures (+ optional Downloads when toggled from the source pill).
    void SetSourceFolders(std::vector<std::wstring> folders, std::wstring sourceLabel = {});
    void SetIncludeDownloads(bool includeDownloads);
    bool IncludeDownloads() const noexcept { return includeDownloads_; }

    void SetTileSize(GalleryTileSize size);
    GalleryTileSize TileSize() const noexcept { return tileSize_; }

    // Cancels any active background scan and launches a fresh asynchronous
    // cloud-placeholder-safe image enumeration on a background std::jthread.
    void StartRefresh();
    void StopScan();

    // Call on UI thread when WM_APP_GALLERY_ITEMS_READY arrives (also polled
    // lazily at the start of Render()). Returns true if new data was applied.
    bool ConsumePendingResults();

    void SetBounds(const D2D1_RECT_F& bounds);
    void Render(ID2D1DeviceContext* ctx, Renderer& renderer, const UiTheme& theme,
                ThumbnailCache* thumbnailCache, IconCache* iconCache);

    bool OnMouseMove(float xDip, float yDip);
    bool OnMouseLeave();
    bool OnLButtonDown(float xDip, float yDip, bool ctrlDown = false, bool shiftDown = false);
    bool OnLButtonUp(float xDip, float yDip);
    bool OnLButtonDblClk(float xDip, float yDip);
    bool OnRButtonUp(float xDip, float yDip, POINT screenPt);
    bool OnMouseWheel(float xDip, float yDip, int wheelDelta);
    bool OnKeyDown(UINT vk);

    bool IsScrollbarDragging() const noexcept { return scrollbar_.IsDragging(); }
    bool IsScanning() const noexcept { return scanning_.load(); }
    std::optional<ExplorerFileItem> SelectedItem() const;
    std::wstring SelectedPath() const;
    size_t ItemCount() const noexcept { return items_.size(); }
    void ClearSelection();

private:
    enum class HitKind : uint8_t {
        None,
        SourcePill,
        RefreshButton,
        SizeSmall,
        SizeMedium,
        SizeLarge,
        Tile,
    };

    struct HitResult {
        HitKind kind = HitKind::None;
        int index = -1;
    };

    struct GroupLayout {
        size_t groupIndex = 0;
        float headerTopY = 0.0f;
        float gridTopY = 0.0f;
        float bottomY = 0.0f;
        int rows = 0;
    };

    struct ScanPayload {
        uint64_t generation = 0;
        std::vector<ExplorerFileItem> items;
        std::vector<GalleryMonthGroup> groups;
    };

    static void ScanWorker(std::stop_token stopToken,
                           uint64_t generation,
                           std::vector<std::wstring> roots,
                           GalleryView* owner);

    float TileDipSize() const noexcept;
    UINT ThumbnailTargetPx(float dpiScale) const noexcept;
    std::vector<std::wstring> ResolveActiveRoots() const;
    std::wstring ActiveSourceLabel() const;

    void RebuildLayout();
    D2D1_RECT_F TileContentRect(size_t itemIndex) const noexcept;
    HitResult HitTest(float xDip, float yDip) const noexcept;
    void SelectTile(int index, bool ensureVisible);
    void MoveSelectionHorizontal(int delta);
    void MoveSelectionVertical(int rowDelta);
    void NotifyRepaint();

    GalleryViewCallbacks callbacks_{};
    std::atomic<HWND> notifyHwnd_{nullptr};
    D2D1_RECT_F bounds_{};
    D2D1_RECT_F topBarRect_{};
    D2D1_RECT_F gridViewport_{};
    SpecialViewScrollbar scrollbar_{};

    std::vector<std::wstring> customSourceFolders_;
    std::wstring customSourceLabel_;
    bool includeDownloads_ = false;
    GalleryTileSize tileSize_ = GalleryTileSize::Medium;

    // Top bar control rects (window DIP space).
    D2D1_RECT_F sourcePillRect_{};
    D2D1_RECT_F refreshButtonRect_{};
    D2D1_RECT_F sizeSegmentedRect_{};
    D2D1_RECT_F sizeSmallRect_{};
    D2D1_RECT_F sizeMediumRect_{};
    D2D1_RECT_F sizeLargeRect_{};

    std::vector<ExplorerFileItem> items_;
    std::vector<GalleryMonthGroup> groups_;
    std::vector<GroupLayout> groupLayouts_;
    int gridCols_ = 4;
    float gridLeftPadding_ = 24.0f;
    float contentHeight_ = 0.0f;
    bool layoutDirty_ = true;

    HitResult hovered_{};
    HitResult pressed_{};
    int selectedIndex_ = -1;

    // Async scan coordination. scanThread_ is declared last so it joins before
    // any mutex/atomic/pending state it accesses is destroyed.
    mutable std::mutex pendingMutex_;
    std::optional<ScanPayload> pendingPayload_;
    std::atomic<uint64_t> scanGeneration_{0};
    std::atomic<bool> scanning_{false};
    std::jthread scanThread_;
};

} // namespace ffui
