#pragma once
#include <atomic>
#include <windows.h>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <optional>

#include "ffui/DetailsLayout.h"
#include "ffui/DetailsAggregateState.h"
#include "ffui/ShellLayout.h"
#include "ColumnView.h"
#include "CommandPalette.h"
#include "CommandSystem.h"
#include "EngineClient.h"
#include "FileOperations.h"
#include "Renderer.h"
#include "SearchPanel.h"
#include "OleDragDrop.h"
#include "ffprotocol/Settings.h"
#include "Preview.h"
#include "NavigationWorkspace.h"
#include "NavigationChrome.h"
#include "NavigationSidebar.h"
#include "StorageAnalysis.h"
#include "SettingsDialog.h"
#include "Gallery.h"
#include "IconCache.h"
#include "ThumbnailCache.h"
#include "DriveInfo.h"
#include "QuickLookWindow.h"
#include "UiAnimation.h"
#include "UiStyle.h"
#include "Util.h"

namespace ffui {

// Thread-safe, generation-versioned async file-attribute cache used by
// WindowShell so WM_PAINT / RenderDetails never calls synchronous
// GetFileAttributesExW while selection refreshes still pick up external file
// modifications, replacements, and unavailable->available retries without
// out-of-order completions overwriting newer metadata.
class AsyncFileAttributeCache {
public:
    struct Entry {
        WIN32_FILE_ATTRIBUTE_DATA data{};
        uint64_t generation = 0;
        bool valid = false;
        bool inFlight = false;
    };

    struct LookupRequest {
        bool shouldDispatch = false;
        uint64_t generation = 0;
    };

    explicit AsyncFileAttributeCache(size_t maxEntries = 4096)
        : maxEntries_(maxEntries) {}

    LookupRequest BeginLookup(const std::wstring& path, bool forceRefresh) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (entries_.size() >= maxEntries_ && !entries_.contains(path)) {
            entries_.clear();
        }
        auto& entry = entries_[path];
        if (!forceRefresh && (entry.valid || entry.inFlight)) {
            return {false, entry.generation};
        }
        entry.generation = ++nextGeneration_;
        entry.inFlight = true;
        return {true, entry.generation};
    }

    bool CompleteLookup(const std::wstring& path, uint64_t requestGeneration,
                        bool attrOk, const WIN32_FILE_ATTRIBUTE_DATA& attrData) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(path);
        if (it == entries_.end() || it->second.generation != requestGeneration) {
            return false;
        }
        it->second.inFlight = false;
        if (attrOk) {
            it->second.data = attrData;
            it->second.valid = true;
        } else {
            it->second.data = {};
            it->second.valid = false;
        }
        return true;
    }

    void CancelLookup(const std::wstring& path, uint64_t requestGeneration) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(path);
        if (it != entries_.end() && it->second.generation == requestGeneration) {
            it->second.inFlight = false;
        }
    }

    bool TryGet(const std::wstring& path, WIN32_FILE_ATTRIBUTE_DATA& outData) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(path);
        if (it == entries_.end() || !it->second.valid) {
            return false;
        }
        outData = it->second.data;
        return true;
    }

    void Clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.clear();
    }

private:
    size_t maxEntries_ = 4096;
    mutable std::mutex mutex_;
    uint64_t nextGeneration_ = 0;
    std::map<std::wstring, Entry> entries_;
};

// Task 5.1: the window shell -- HWND creation, resize handling, and the
// basic message loop -- plus wiring mouse/keyboard input and repaint
// requests to ColumnView and the engine connection.
class WindowShell {
public:
    WindowShell();
    ~WindowShell();
    bool Initialize(HINSTANCE instance, int showCommand);
    int RunMessageLoop();

private:
    static LRESULT CALLBACK WndProcThunk(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK InlineRenameProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                             UINT_PTR subclassId, DWORD_PTR referenceData);
    LRESULT HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

    void Render();
    void EnsureColumnVisible(int columnIndex, float viewportWidth);
    void EnsurePaneColumnVisible(int pane, int columnIndex, float viewportWidth);
    void ReconcileBrowseInteraction(bool revealFocusedColumn);
    void RequestRepaint();
    void ApplyTheme();
    void MarkDeviceDirty();
    void HandleAnimationTimer(bool ensureRunning);
    bool IsSystemDark() const;
    void SaveAndNotifySettings();
    void RefreshSelectionPresentation();
    // ui-overhaul phase 3: push the current cut/move intent to the browse
    // surface so cut rows render ghosted; clears on paste, copy, external
    // clipboard changes, and window re-activation.
    void SyncCutGhost();
    // Transient, non-modal status-line message (copy failures, degraded-mode
    // explanations). Auto-expires; never blocks input.
    void ShowStatusNotice(const std::wstring& message);
    void UpdateWindowTitle();
    void ApplyBrowseSettings();
    void RefreshDriveMetadataAsync();
    void ShowSortMenu(POINT screenPoint);
    void ShowHomeContextMenu(const HomeActivation& act, POINT screenPoint);
    void OpenQuickLookForSelection();
    void SaveWindowGeometryAndTabs();
    void UpdateResponsiveSidebar(float clientWidthDip);
    void RenderDetails(ID2D1DeviceContext* context, const ffui::DetailsLayout& layout);
    void RequestFileType(const std::wstring& path, bool forceAttributeRefresh = false);
    std::wstring FileTypeFor(const std::wstring& path) const;
    bool InitializeCommands();
    CommandContext CurrentCommandContext() const;
    std::vector<SelectionItem> CurrentCommandSelection() const;
    bool InvokeCommand(const std::wstring& commandId);
    bool InvokeCommandWithExplicitPaths(const std::wstring& commandId,
                                        const std::vector<std::wstring>& explicitPaths);
    bool InvokeCommandInternal(const std::wstring& commandId,
                               std::optional<std::vector<SelectionItem>> selectionOverride,
                               const std::vector<std::wstring>& explicitPaths);
    void EnqueueFileOperation(FileOperationRequest request, bool preservePriorFailures = false);
    void EnqueueBatchRenameOperation(std::vector<std::pair<std::wstring, std::wstring>> pairs,
                                     bool recordHistory = true,
                                     uint64_t undoToken = 0);
    DWORD ExecuteFileDragOut(const std::vector<std::wstring>& paths, DWORD keyState);
    void CancelFileOperations();
    bool DispatchShortcut(const MSG& message, ShortcutScope scope, bool nativeEditFocused);
    bool QueueTransfer(const std::vector<std::wstring>& paths, const std::wstring& destination, FileOperationKind kind);
    void BeginInlineRename(const std::wstring& path);
    void FinishInlineRename(bool commit, bool restoreFocus = true, bool allowModalError = true);
    int Scaled(int dipValue) const;
    float CurrentDpiScale() const;
    void ShowContextMenu(POINT screenPoint);
    void NavigateWorkspace(const std::wstring& path, const std::wstring& selectName = {});
    void NavigateColumnViewTo(const std::wstring& path);
    // quick-access-home 5.4: the single Home-aware navigation entry. Keeps the
    // model, the per-pane ColumnView Home kind, and the Home data snapshot in
    // lockstep for both Home and filesystem destinations. A filesystem caller
    // may supply its reconstructed hierarchy; the callback runs synchronously.
    void NavigateToLocation(const NavigationLocation& location,
                            const std::function<void()>& populateFileSystem = {});
    // quick-access-home 5.5: rebuild the Home snapshot from live workspace /
    // search state and push it into ColumnView (no polling).
    void RefreshHomeData();
    void SaveActiveTabViewState();
    void RestoreActiveTabViewState();
    void HideToolWorkspaces();
    void OpenSearchWorkspace();
    void OpenStorageWorkspace();
    void SyncWorkspaceChrome();
    float NavigationViewportWidth() const;
    ffui::MainShellLayout CurrentShellLayout() const;

    // Workers publish completion while WM_DESTROY retires the shell. Atomic
    // publication removes the C++ data race; it does not extend HWND lifetime.
    std::atomic<HWND> hwnd_{nullptr};
    bool uiaReady_ = false;
    bool uiaProviderHandedOut_ = false;
    Renderer renderer_;
    // Owns the bounded type-icon cache; the column view resolves icons through
    // it (SetIconCache) and the shell repaints on WM_APP_ICON_READY. Created in
    // Initialize once hwnd_ exists because the cache posts to its owner HWND.
    std::unique_ptr<ffui::IconCache> iconCache_;
    std::unique_ptr<ffui::ThumbnailCache> thumbnailCache_;
    QuickLookWindow quickLook_;
    std::vector<DriveMetadata> driveMetadata_;
    HBRUSH windowBgBrush_ = nullptr;
    COLORREF windowBgBrushColor_ = CLR_INVALID;
    HBRUSH inlineRenameBgBrush_ = nullptr;
    COLORREF inlineRenameBgBrushColor_ = CLR_INVALID;
    float detailsPreviewScrollY_ = 0.0f;
    float detailsPreviewMaxScrollY_ = 0.0f;
    D2D1_RECT_F statusCancelBtnRect_{};
    bool statusBarCancelVisible_ = false;
    // The initial ColumnView surface is the synthetic "This PC" drive root,
    // not C:\\ itself. Keep the workspace sentinel aligned with that model so
    // the first breadcrumb/address state cannot claim a directory that is not
    // the surface currently being rendered. A persisted or configured real
    // path replaces this sentinel during Initialize().
    NavigationWorkspace navigationWorkspace_{L""};
    NavigationChrome navigationChrome_;
    NavigationSidebar navigationSidebar_;
    ColumnView columnView_;
    EngineClient engineClient_;
    FileOperations fileOperations_;
    OperationHistory operationHistory_;
    Microsoft::WRL::ComPtr<IDropTarget> dropTarget_;
    CommandRegistry commandRegistry_;
    ShortcutMap shortcuts_;
    CommandPalette commandPalette_;
    std::vector<std::wstring> paletteTargets_;
    bool paletteStorage_ = false;
    bool paletteSearch_ = false;
    SearchPanel searchPanel_;
    StorageAnalysis storageAnalysis_;
    SettingsDialog settingsDialog_;
    bool engineActive_ = false;
    EngineConnectionState engineConnectionState_ = EngineConnectionState::Starting;
    std::atomic<bool> snapshotRefreshPosted_{false};
    std::atomic<uint64_t> pendingSnapshotGeneration_{0};
    std::vector<std::wstring> clipboardPaths_;
    std::vector<FileOperationFailure> lastOperationFailures_;
    std::deque<bool> pendingPreservePriorFailures_;
    bool clipboardIsCut_ = false;
    // GetClipboardSequenceNumber binds the app-local cut fallback to the exact
    // clipboard publication made by FastFiles. If a clipboard manager strips
    // Preferred DropEffect, a same-sequence path list still preserves Cut;
    // an external clipboard replacement can never inherit that move intent.
    DWORD clipboardSequenceNumber_ = 0;
    bool dragArmed_ = false;
    bool dragStartedInGesture_ = false;
    POINT dragOrigin_{};
    // complete-ole-drag-source-move-effect: set by this window's own drop
    // handler while a drag is in flight, so an intra-app MOVE (already queued
    // through QueueTransfer) is never re-completed as an external source delete.
    bool dragDropHandledInWindow_ = false;
    // Retained while Undo operations are in flight, keyed by monotonic token so
    // back-to-back Ctrl+Z and unrelated file operations cannot collide (FF-P1-11).
    uint64_t nextUndoToken_ = 1;
    std::map<uint64_t, ReversibleOperation> pendingUndos_;
    HWND inlineRename_ = nullptr;
    HFONT inlineRenameFont_ = nullptr;
    std::wstring inlineRenamePath_;
    float scrollOffset_ = 0.0f;
    // Animated scroll offsets: the FloatAnimation value IS the authoritative
    // offset; the render/hit-test paths sync from them (see Render).
    ffui::FloatAnimation scrollAnim_;
    ffui::FloatAnimation scrollAnim2_;
    uint64_t lastAnimTickMs_ = 0;
    ffprotocol::Settings settings_;
    std::mutex previewMutex_;
    // Published by the preview worker as an immutable snapshot; RenderDetails
    // only takes the shared_ptr under the lock (never a deep pixel copy).
    std::shared_ptr<const PreviewResult> preview_;
    uint64_t activePreviewRequest_ = 0;
    PreviewController previewController_;
    mutable std::mutex fileTypeMutex_;
    std::map<std::wstring, std::wstring> fileTypes_;
    AsyncFileAttributeCache fileAttributes_;
    // original-vision-journey-recovery 4.8: retain unfinished async states;
    // final destruction joins before fileTypes_ and fileTypeMutex_ die.
    std::vector<std::shared_future<void>> fileTypeWork_;
    std::vector<std::shared_future<void>> driveMetadataWork_;
    // Details-pane metadata is fetched off the UI thread with attempt tracking;
    // WM_PAINT never calls blocking GetFileAttributesExW (FF-P1-26).
    std::wstring attributesCachePath_;
    WIN32_FILE_ATTRIBUTE_DATA attributesCache_{};
    bool attributesCacheValid_ = false;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> previewBitmap_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> detailsBrush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> detailsTextBrush_;
    // ui-overhaul phase 7: secondary metadata label/brush pair so the details
    // pane carries a real hierarchy (title > values > labels/path).
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> detailsSecondaryBrush_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> detailsTextFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> statusLineLayout_;
    std::wstring statusLineText_;
    float statusLineWidth_ = 0.0f;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> detailsTitleFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> previewTextFormat_;
    // ui-v3 details: caption format + shared brush cache for the deliberate
    // preview-state panel (DrawUiStatePanel) so non-Ready previews never paint
    // as flat top-left text or empty boxes.
    Microsoft::WRL::ComPtr<IDWriteTextFormat> detailsCaptionFormat_;
    ffui::UiBrushCache detailsStateBrushes_;
    // ui-v3 drag/drop: presentation-only drop-destination emphasis state,
    // driven by the IDropTarget feedback sink and cleared on leave/drop.
    bool dropFeedbackActive_ = false;
    bool dropFeedbackValid_ = false;
    float dropFeedbackXDip = 0.0f;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> dropStrokeBrush_;
    void SetDropFeedback(bool active, POINTL point, DWORD effect = DROPEFFECT_COPY);
    void DrawDropTargetFeedback(ID2D1DeviceContext* context, const ffui::MainShellLayout& shellLayout);
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> dividerBrush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> progressBrush_;
    bool darkTheme_ = false;
    bool lastHighContrast_ = false;
    bool sidebarAutoCollapsed_ = false;
    bool updatingResponsiveSidebar_ = false;
    // The details surface is user-toggleable.  When hidden the navigation
    // viewport receives the reclaimed width; narrow windows may still
    // collapse it to a disclosure rail via DetailsLayout.
    bool detailsPaneVisible_ = true;
    bool galleryMode_ = false;
    bool frameRendered_ = false;
    bool crossFadeActive_ = false;
    uint64_t crossFadeStartMs_ = 0;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> crossFadeBitmap_;
    bool fileOpInProgress_ = false;
    float fileOpProgress_ = 0.0f;
    ffui::FolderAggregateRequestState aggregateRequest_;
    std::wstring pendingAggregatePath_;
    ffprotocol::FolderAggregateStatus pendingAggregateStatus_ = ffprotocol::FolderAggregateStatus::Resolved;
    uint64_t pendingAggregateItemCount_ = 0;
    uint64_t pendingAggregateTotalSize_ = 0;
    // allocated-size-storage-accuracy 6.3: the V2 aggregate payload's
    // size-on-disk fields, carried through to the details pane.
    uint64_t pendingAggregateAllocatedSize_ = 0;
    uint64_t pendingAggregateAllocatedKnownCount_ = 0;
    uint64_t pendingAggregateAllocatedTotalCount_ = 0;
    bool pendingAggregateComplete_ = true;
    // Transient status-line notice (message + expiry tick).
    std::wstring statusNotice_;
    uint64_t statusNoticeUntilMs_ = 0;
    // True between a Queued/Started file-operation event and its
    // Completed/Cancelled event; gates the Escape-to-cancel path so an idle
    // Escape never claims an operation is being cancelled.
    bool fileOpOutstanding_ = false;
    // semantic-uia-core-surfaces 2.5: bumped on every geometry push so the
    // provider layer can cheaply validate its cached view.
    uint64_t uiaGeometryRevision_ = 0;
};

} // namespace ffui
