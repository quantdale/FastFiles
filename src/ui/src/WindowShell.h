#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <wrl/client.h>

#include "ArchiveOperations.h"
#include "CommandPalette.h"
#include "CommandSystem.h"
#include "DiskMapView.h"
#include "DriveInfo.h"
#include "EngineClient.h"
#include "ExplorerChrome.h"
#include "ExplorerInspectorPane.h"
#include "ExplorerSidebar.h"
#include "ExplorerSpecialViews.h"
#include "ExplorerTypes.h"
#include "FileListView.h"
#include "FileOperationPolicy.h"
#include "FileOperations.h"
#include "IconCache.h"
#include "NavigationWorkspace.h"
#include "OleDragDrop.h"
#include "ParallelStorageScanner.h"
#include "Preview.h"
#include "QuickLookWindow.h"
#include "Renderer.h"
#include "SettingsDialog.h"
#include "StorageAnalysisView.h"
#include "StorageTree.h"
#include "ThumbnailCache.h"
#include "UITheme.h"
#include "ffprotocol/Settings.h"

namespace ffui {

// Authentic Windows 11 23H2/24H2 Fluent 2 Mica Alt desktop shell.
// Wires ExplorerChrome, ExplorerSidebar, dual FileListViews (with optional
// split pane), HomeView / ThisPcView / GalleryView, integrated instant search,
// DiskMapView + StorageAnalysisView (ParallelStorageScanner), ExplorerInspectorPane,
// QuickLookWindow, CommandPalette, SettingsDialog, native ShellContextMenu,
// OLE Drag & Drop, and FileOperations onto a Direct2D/DirectComposition surface.
class WindowShell {
public:
    WindowShell();
    ~WindowShell();

    WindowShell(const WindowShell&) = delete;
    WindowShell& operator=(const WindowShell&) = delete;

    bool Initialize(HINSTANCE instance, int showCommand);
    int RunMessageLoop();

private:
    enum class PointerOwner : uint8_t {
        None = 0,
        Chrome,
        Sidebar,
        SidebarSplitter,
        Inspector,
        InspectorSplitter,
        PrimaryFileList,
        SecondaryFileList,
        Home,
        ThisPc,
        Gallery,
        DiskMap,
        StorageAnalysis,
    };

    struct HistoryEntry {
        ExplorerViewKind viewKind = ExplorerViewKind::Home;
        std::wstring path;
    };

    struct TabState {
        uint64_t id = 0;
        ExplorerViewKind viewKind = ExplorerViewKind::Home;
        std::wstring currentPath;
        FileDisplayMode displayMode = FileDisplayMode::Details;
        ExplorerSortField sortField = ExplorerSortField::Name;
        bool sortAscending = true;
        std::vector<HistoryEntry> history;
        size_t historyIndex = 0;
        ExplorerSearchState search{};
        ExplorerViewKind preSearchViewKind = ExplorerViewKind::Home;
        std::wstring preSearchPath;
        std::vector<ExplorerFileItem> preSearchItems;
        std::wstring instantFilteredQuery;
        bool splitPaneActive = false;
        std::wstring secondaryPath;
        int activePaneIndex = 0; // 0 = primary, 1 = secondary
        std::wstring storageScopePath;
        std::wstring pendingSelectName;
    };

    struct PendingAggregateInfo {
        std::wstring folderPath;
        int paneIndex = 0; // 0 = primary, 1 = secondary, -1 = inspector only
        bool forInspector = false;
    };

    static LRESULT CALLBACK WndProcThunk(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

    // Layout, Theme & Rendering
    void ApplyTheme();
    bool IsSystemDark() const;
    void UpdateLayout();
    void ComputeSplitPaneRects();
    void Render();
    void RequestRepaint();
    void OnDeviceRecreated();
    float CurrentDpiScale() const noexcept;
    POINT DipToScreen(float xDip, float yDip) const noexcept;
    void UpdateWindowTitle();
    void ShowStatusNotice(const std::wstring& message);
    ExplorerStatusInfo BuildStatusInfo() const;
    std::vector<ExplorerTabInfo> BuildTabInfoList() const;

    // Tab Management
    TabState& ActiveTab();
    const TabState& ActiveTab() const;
    FileListView& ActiveFileList();
    const FileListView& ActiveFileList() const;
    D2D1_RECT_F ActiveFileListRect() const noexcept;
    std::wstring ActivePanePath() const;
    void CreateTab(ExplorerViewKind viewKind, const std::wstring& path, bool activate = true);
    void SelectTab(size_t index);
    void CloseTab(size_t index);
    void DuplicateTab(size_t index);
    void ReopenClosedTab();
    void ReorderTab(size_t fromIndex, size_t toIndex);
    void CycleTab(int delta);
    void ShowTabContextMenu(size_t index, POINT screenPt);
    void SyncTabViewToUi(bool reloadContent);

    // Navigation & Zero-Lag Folder Loading
    void NavigateTo(ExplorerViewKind viewKind, const std::wstring& path = {},
                    bool pushHistory = true, const std::wstring& selectName = {});
    void NavigateActivePaneFolder(const std::wstring& path, bool pushHistory = true,
                                  const std::wstring& selectName = {});
    void NavigateBack();
    void NavigateForward();
    void NavigateUp();
    void RefreshActiveView();
    bool CanGoBack() const noexcept;
    bool CanGoForward() const noexcept;
    bool CanGoUp() const noexcept;

    void LoadFolderIntoPane(int paneIndex, const std::wstring& path,
                            bool preserveSelection = false,
                            const std::wstring& selectName = {});
    void StartLocalFolderFallback(int paneIndex, const std::wstring& path,
                                  bool preserveSelection, const std::wstring& selectName);
    void ApplyDirectoryEntriesToPane(int paneIndex, const std::wstring& path,
                                     const ffprotocol::SnapshotDirectory& dir,
                                     bool preserveSelection, const std::wstring& selectName);
    void SortExplorerItems(std::vector<ExplorerFileItem>& items,
                           ExplorerSortField field, bool ascending) const;
    void DispatchFolderAggregatesForPane(int paneIndex, const std::vector<ExplorerFileItem>& items);
    void RefreshVisibleFolderPanesFromSnapshot();

    // Integrated Live Instant Search
    void OnSearchTextChanged(const std::wstring& text);
    void TriggerSearchNow();
    void ClearSearch(bool restoreLocation = true);
    std::wstring BuildCombinedSearchQuery(const ExplorerSearchState& search) const;
    void ApplyInstantPreSearchFilter(TabState& tab, const std::wstring& combined);
    void InvalidateLocalSearchCache();
    void StartLocalFallbackSearch(uint64_t generation, const std::wstring& combinedQuery,
                                  bool scopeEverywhere, const std::wstring& scopePath);

    // WizTree Disk Map & Storage Analysis
    void OpenDiskMap(const std::wstring& scopePath, uint16_t highlightExtId = 0);
    void OpenStorageAnalysis(const std::wstring& scopePath);
    void StartStorageScan(const std::wstring& scopePath, bool forceDiskRescan = false);
    void StartParallelDiskScan(uint64_t generation, const std::wstring& normScope);
    void CacheStorageTree(const std::wstring& rootPath, std::shared_ptr<const StorageTree> tree);
    std::shared_ptr<const StorageTree> FindCachedStorageTree(const std::wstring& scopePath,
                                                             std::wstring* outMatchedRoot = nullptr) const;
    void ShowStorageScopePicker(POINT screenPt);
    std::wstring PickFolderDialog(const std::wstring& title) const;

    // Selection, Inspector & Quick Look
    std::vector<ExplorerFileItem> ActiveSelectedItems() const;
    std::vector<std::wstring> ActiveSelectedPaths() const;
    void SyncInspectorSelection();
    void OpenQuickLookForSelection();
    void SetInspectorMode(InspectorPaneMode mode);
    void ToggleSplitPane();

    // Command Bar Menus & Context Menus
    void ShowNewMenu(POINT screenPt);
    void ShowSortMenu(POINT screenPt);
    void ShowViewMenu(POINT screenPt);
    void ShowMoreMenu(POINT screenPt);
    void ShowBreadcrumbSubfolderMenu(const std::wstring& parentPath, POINT screenPt);
    void ShowItemContextMenu(const std::vector<std::wstring>& paths, bool isDir,
                             POINT screenPt, bool fromSearch, bool fromDiskMap,
                             bool fromStorage);
    void ShowFolderBackgroundMenu(POINT screenPt);
    void ShowSidebarContextMenu(const SidebarItem& item, POINT screenPt);
    void ShowItemProperties(const std::vector<std::wstring>& paths);

    // File Operations, Clipboard, Undo/Redo, Drag & Drop
    void ExecuteCopy(const std::vector<std::wstring>& paths, bool cut);
    void ExecutePaste(const std::wstring& destinationDir);
    void ExecuteDelete(const std::vector<std::wstring>& paths, bool permanent);
    void ExecuteNewFolder(const std::wstring& parentDir);
    void ExecuteNewTextFile(const std::wstring& parentDir);
    void ExecuteBatchRename(const std::vector<std::wstring>& paths);
    void ExecuteCompressZip(const std::vector<std::wstring>& paths);
    void ExecuteExtractArchive(const std::wstring& archivePath);
    void ExecuteUndo();
    void ExecuteRedo();
    void QueueTransfer(const std::vector<std::wstring>& paths,
                       const std::wstring& destination,
                       FileOperationKind kind,
                       bool clearsCutClipboard = false,
                       DWORD cutClipboardSeq = 0);
    DWORD ExecuteDragOut(const std::vector<std::wstring>& paths);
    std::wstring ResolveDropDestination(POINTL screenPt) const;
    void UpdateDropFeedback(bool active, POINTL screenPt, DWORD effect);

    // Commands, Shortcuts, Persistence & Helpers
    void WireSubcomponentCallbacks();
    void InitializeCommands();
    CommandContext CurrentCommandContext() const;
    bool InvokeCommand(const std::wstring& commandId);
    bool HandleGlobalShortcut(const MSG& msg, bool nativeEditFocused);
    bool IsNativeEditFocused() const noexcept;
    void RefreshDrivesAsync();
    void RefreshPinnedAndHomeViews();
    std::vector<std::wstring> PinnedFolderPaths() const;
    bool IsFolderPinned(const std::wstring& path) const;
    void TogglePinFolder(const std::wstring& path);
    void SaveAndApplySettings();
    void SaveSessionState();
    void ShutdownAll();

    // Window & Core Render State
    std::atomic<HWND> hwnd_{nullptr};
    HINSTANCE instance_ = nullptr;
    Renderer renderer_;
    UiTheme theme_{};
    bool darkTheme_ = true;
    bool micaActive_ = false;
    bool windowActive_ = true;
    bool maximized_ = false;
    bool destroying_ = false;

    // Layout & Splitters
    ExplorerShellRects rects_{};
    D2D1_RECT_F primaryContentRect_{};
    D2D1_RECT_F secondaryContentRect_{};
    D2D1_RECT_F splitDividerRect_{};
    bool sidebarVisible_ = true;
    float sidebarWidthDip_ = UiMetrics::kSidebarDefaultWidth;
    InspectorPaneMode inspectorMode_ = InspectorPaneMode::None;
    float inspectorWidthDip_ = UiMetrics::kDetailsPaneDefaultWidth;
    bool compactMode_ = false;
    bool showCheckboxes_ = false;
    bool showFileExtensions_ = true;
    PointerOwner pointerOwner_ = PointerOwner::None;
    bool mouseTracking_ = false;
    bool ncMouseTracking_ = false;

    // UI Surfaces & Caches
    ExplorerChrome chrome_;
    ExplorerSidebar sidebar_;
    FileListView primaryFileList_;
    FileListView secondaryFileList_;
    HomeView homeView_;
    ThisPcView thisPcView_;
    GalleryView galleryView_;
    DiskMapView diskMapView_;
    StorageAnalysisView storageAnalysisView_;
    ExplorerInspectorPane inspectorPane_;
    std::unique_ptr<IconCache> iconCache_;
    std::unique_ptr<ThumbnailCache> thumbnailCache_;
    QuickLookWindow quickLook_;

    // Commands, Palette, Settings & Workspace Persistence
    ffprotocol::Settings settings_;
    NavigationWorkspace navigationWorkspace_{L""};
    CommandRegistry commandRegistry_;
    ShortcutMap shortcuts_;
    CommandPalette commandPalette_;
    SettingsDialog settingsDialog_;

    // Tabs
    std::vector<TabState> tabs_;
    size_t activeTabIndex_ = 0;
    uint64_t nextTabId_ = 1;
    std::deque<HistoryEntry> closedTabs_;

    // Engine, Preview, File Operations & Drag/Drop
    EngineClient engineClient_;
    EngineConnectionState engineConnectionState_ = EngineConnectionState::Starting;
    bool privilegedPathActive_ = false;
    std::atomic<bool> snapshotRefreshPosted_{false};
    std::atomic<uint64_t> pendingSnapshotGeneration_{0};

    PreviewController previewController_;
    uint64_t activePreviewRequestId_ = 0;

    FileOperations fileOperations_;
    OperationHistory operationHistory_;
    std::vector<ReversibleOperation> redoStack_;
    std::vector<FileOperationFailure> lastOperationFailures_;
    std::map<uint64_t, ReversibleOperation> pendingUndos_;
    uint64_t nextUndoToken_ = 1;
    bool fileOpOutstanding_ = false;
    std::wstring pendingRenameAfterCreateDir_;
    bool pendingRenameAfterCreate_ = false;
    ArchiveWorker archiveWorker_;

    std::vector<std::wstring> localCutPaths_;
    bool localClipboardCut_ = false;
    DWORD localClipboardSeq_ = 0;

    Microsoft::WRL::ComPtr<IDropTarget> dropTarget_;
    bool dragDropHandledInWindow_ = false;

    // Async Folder Aggregate Tracking
    std::unordered_map<uint64_t, PendingAggregateInfo> pendingAggregates_;

    // Search State & Workers
    uint64_t searchGeneration_ = 0;
    uint64_t activeIndexedSearchId_ = 0;
    uint64_t searchStartMs_ = 0;
    std::mutex localSearchCacheMutex_;
    std::wstring cachedSearchRoot_;
    uint64_t cachedSearchTimestampMs_ = 0;
    std::vector<ffsearch::Candidate> cachedSearchCandidates_;

    // Disk Map / Storage Analysis State
    ParallelStorageScanner storageScanner_;
    std::shared_ptr<const StorageTree> activeStorageTree_;
    std::wstring activeStorageRoot_;
    uint64_t storageScanGeneration_ = 0;
    std::map<std::wstring, std::shared_ptr<const StorageTree>> storageTreeCache_;
    std::deque<std::wstring> storageTreeCacheOrder_;

    // Transient Status Notice
    std::wstring statusNotice_;
    uint64_t statusNoticeUntilMs_ = 0;

    // Background Worker Threads (declared last so they join before state dies)
    std::atomic<uint64_t> primaryFallbackGen_{0};
    std::atomic<uint64_t> secondaryFallbackGen_{0};
    std::jthread primaryFallbackThread_;
    std::jthread secondaryFallbackThread_;
    std::jthread localSearchThread_;
    std::jthread drivesRefreshThread_;
};

} // namespace ffui
