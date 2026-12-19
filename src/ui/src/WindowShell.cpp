#include "WindowShell.h"
#include "ShutdownDiagnostics.h"
#include "ffui/AsyncWorkAdmission.h"
#include "IconCache.h"
#include "ThemeToggle.h"
#include "UITheme.h"
#include "UiComponents.h" // ui-v3: shared state-panel presentation for details

#include "ConflictDialog.h"
#include "ShellContextMenu.h"
#include "BatchRenameDialog.h"
#include "ArchiveOperations.h"
#include "ExtendedPath.h"
#include "OwnedMessageDrain.h"
#include "Util.h"
#include "ffprotocol/Diagnostics.h"
#include "ffui/DropFeedbackLayout.h" // ui-v3 drag/drop: pure feedback-geometry seam
#include "ffui/DisplayPath.h"
#include "ffui/ResponsiveLayout.h"
#include "ffui/SnapshotAggregate.h"
#include "ffui/StorageLayout.h"
#include "ffui/ColumnVisibility.h"
#include "UiaHostQuery.h"

#include <commctrl.h>
#include <commdlg.h>
#include <io.h>
#include <utility>
#include "QuickActions.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <limits>
#include <memory>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>
#include <winreg.h>

#ifdef _DEBUG
#include "ffui/SelectionDiagnostics.h"
#endif

namespace ffui {

namespace {
constexpr wchar_t kWindowClassName[] = L"FastFilesMainWindow";
constexpr UINT WM_APP_REPAINT = WM_APP + 1;
constexpr UINT WM_APP_SNAPSHOT_UPDATED = WM_APP + 11;
constexpr UINT kMenuCopy = 1001;
constexpr UINT kMenuCut = 1002;
constexpr UINT kMenuPaste = 1003;
constexpr UINT kMenuDelete = 1004;
constexpr UINT kMenuPermanentDelete = 1005;
constexpr UINT kMenuNewFolder = 1006;
constexpr UINT kMenuThemeLight = 40001;
constexpr UINT kMenuThemeDark = 40002;
constexpr UINT kMenuThemeSystem = 40003;
constexpr UINT kMenuResetSettings = 40004;
constexpr UINT kMenuOperationDetails = 40009;
constexpr UINT kMenuForgetUnavailableDrive = 40010;
constexpr UINT kMenuExportDiagnostics = 40011;
constexpr UINT kForgetDriveCommandBase = 41000;
constexpr size_t kMaxForgetDriveMenuItems = 1000;
constexpr UINT WM_APP_PREVIEW_READY = WM_APP + 3;
constexpr UINT WM_APP_UNAVAILABLE_VOLUMES = WM_APP + 4;
constexpr UINT WM_APP_FORGET_VOLUME_RESULT = WM_APP + 5;
constexpr UINT WM_APP_FOLDER_AGGREGATE = WM_APP + 9;
constexpr UINT WM_APP_ENGINE_STATUS = WM_APP + 7;
constexpr UINT WM_APP_DRIVES_READY = WM_APP + 62;
constexpr UINT WM_APP_ARCHIVE_DONE = WM_APP + 63;
constexpr UINT WM_APP_PRERELEASE_QUICKLOOK = WM_APP + 64;
constexpr UINT kContextCommandBase = 20000;
constexpr UINT kMenuMoreWindowsOptions = 40020;
constexpr UINT_PTR kWorkspaceSaveTimer = 0xF1F1;
constexpr UINT_PTR kUiScrollAnimTimer = 0xF1F2;
// Bounds for the per-path type-name cache and its in-flight lookup list.
constexpr size_t kMaxFileTypeCacheEntries = 4096;
constexpr size_t kMaxInFlightFileTypeLookups = 32;

struct ShellPreReleaseState {
    std::atomic<bool> shuttingDown{false};
    std::atomic<bool> uiWindowClosing{false};
    std::mutex mutex;
    uintptr_t nextToken = 1;
    std::map<uintptr_t, std::vector<std::wstring>> pendingQuickLook;
};

std::mutex gShellPreReleaseMapMutex;
std::map<const WindowShell*, std::shared_ptr<ShellPreReleaseState>> gShellPreReleaseStates;

std::shared_ptr<ShellPreReleaseState> GetOrCreatePreReleaseState(const WindowShell* shell) {
    std::lock_guard<std::mutex> lock(gShellPreReleaseMapMutex);
    auto& entry = gShellPreReleaseStates[shell];
    if (!entry) {
        entry = std::make_shared<ShellPreReleaseState>();
    }
    return entry;
}

std::shared_ptr<ShellPreReleaseState> FindPreReleaseState(const WindowShell* shell) {
    std::lock_guard<std::mutex> lock(gShellPreReleaseMapMutex);
    const auto it = gShellPreReleaseStates.find(shell);
    return it != gShellPreReleaseStates.end() ? it->second : nullptr;
}

void RemovePreReleaseState(const WindowShell* shell) {
    std::lock_guard<std::mutex> lock(gShellPreReleaseMapMutex);
    gShellPreReleaseStates.erase(shell);
}

bool IsNativeTextInput(HWND hwnd) {
    if (hwnd == nullptr) return false;
    wchar_t className[32]{};
    const int length = GetClassNameW(hwnd, className, static_cast<int>(std::size(className)));
    return length > 0 && (_wcsicmp(className, L"Edit") == 0 || _wcsicmp(className, L"RichEdit20W") == 0);
}

bool UiInteractionDiagnosticsEnabled() {
    wchar_t value[8]{};
    const DWORD length = GetEnvironmentVariableW(L"FASTFILES_UIA_DIAGNOSTICS", value,
                                                  static_cast<DWORD>(std::size(value)));
    return length == 1 && value[0] == L'1';
}

void AppendUiCommandDiagnostic(const std::wstring& commandId, bool accepted,
                               size_t workspacePaneCountBefore, size_t workspacePaneCountAfter,
                               size_t activePaneBefore, size_t activePaneAfter,
                               bool viewDualBefore, bool viewDualAfter) {
    if (!UiInteractionDiagnosticsEnabled()) return;
    ffprotocol::DiagnosticEvent event{};
    event.category = ffprotocol::DiagnosticCategory::UiInteraction;
    event.code = ffprotocol::DiagnosticCode::FFDIAG_UI_COMMAND_DISPATCHED;
    event.state = L"command=" + commandId + L";accepted=" + (accepted ? L"true" : L"false") +
        L";workspacePaneCountBefore=" + std::to_wstring(workspacePaneCountBefore) +
        L";workspacePaneCountAfter=" + std::to_wstring(workspacePaneCountAfter) +
        L";activePaneBefore=" + std::to_wstring(activePaneBefore) +
        L";activePaneAfter=" + std::to_wstring(activePaneAfter) +
        L";viewDualBefore=" + (viewDualBefore ? L"true" : L"false") +
        L";viewDualAfter=" + (viewDualAfter ? L"true" : L"false");
    event.outcome = accepted ? L"accepted" : L"rejected";
    ffprotocol::AppendDiagnostic(event, ffprotocol::DiagnosticFormat::Json);
}

std::wstring FileNameOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

std::wstring ExtensionOf(const std::wstring& path) {
    const std::wstring name = FileNameOf(path);
    const size_t dot = name.find_last_of(L'.');
    return dot == std::wstring::npos ? L"" : name.substr(dot);
}

std::wstring FormatTime(const FILETIME& time) {
    // A zero FILETIME is "no timestamp available" (e.g. a failed attribute
    // fetch), not the year 1601 -- render it as an em-dash.
    if (time.dwHighDateTime == 0 && time.dwLowDateTime == 0) return L"\u2014";
    FILETIME localFileTime{};
    SYSTEMTIME local{};
    if (!FileTimeToLocalFileTime(&time, &localFileTime) || !FileTimeToSystemTime(&localFileTime, &local)) return L"Unavailable";
    wchar_t buffer[64]{};
    swprintf_s(buffer, L"%04u-%02u-%02u %02u:%02u", local.wYear, local.wMonth, local.wDay, local.wHour, local.wMinute);
    return buffer;
}

std::wstring FormatAttributes(uint32_t attributes) {
    std::wstring result;
    const auto add = [&result](const wchar_t* name) { if (!result.empty()) result += L", "; result += name; };
    if ((attributes & FILE_ATTRIBUTE_READONLY) != 0) add(L"Read-only");
    if ((attributes & FILE_ATTRIBUTE_HIDDEN) != 0) add(L"Hidden");
    if ((attributes & FILE_ATTRIBUTE_SYSTEM) != 0) add(L"System");
    if ((attributes & FILE_ATTRIBUTE_ARCHIVE) != 0) add(L"Archive");
    return result.empty() ? L"Normal" : result;
}

std::wstring FormatUnavailableVolume(const ffprotocol::UnavailableVolumeRecord& record) {
    GUID guid{};
    static_assert(sizeof(guid) == sizeof(record.volumeGuid));
    std::memcpy(&guid, record.volumeGuid, sizeof(guid));
    wchar_t guidText[40]{};
    if (StringFromGUID2(guid, guidText, static_cast<int>(std::size(guidText))) == 0) {
        wcscpy_s(guidText, L"{unknown-volume-guid}");
    }
    wchar_t serialText[16]{};
    swprintf_s(serialText, L"%08X", record.serialNumber);
    return std::wstring(guidText) + L"  (serial " + serialText + L", "
        + std::to_wstring(record.entryCount) + L" indexed entries)";
}

#ifdef _DEBUG
std::wstring FormatSelectionProbeIdentity(const std::optional<SelectionIdentity>& identity) {
    if (!identity) return {};
    if (!identity->hasStableFileId) return L"path:" + identity->path;
    return L"indexed:" + std::to_wstring(identity->volumeRowId) + L":" +
           std::to_wstring(identity->fileIdHigh) + L":" + std::to_wstring(identity->fileIdLow);
}

std::wstring FormatSelectionProbeState(const SelectionDiagnostics& diagnostics) {
    const std::wstring selectedPath = diagnostics.selectedIdentity
        ? diagnostics.selectedIdentity->path : std::wstring{};
    const std::wstring focusedIdentity = FormatSelectionProbeIdentity(diagnostics.focusedIdentity);
    const std::wstring selectedIdentity = FormatSelectionProbeIdentity(diagnostics.selectedIdentity);
    std::wstring visibleItems;
    for (const auto& item : diagnostics.visibleItemNames) {
        if (!visibleItems.empty()) visibleItems += L"|";
        visibleItems += item;
    }
    return L"ActivePath=" + diagnostics.activePath + L"\n" +
           L"VisibleItems=" + visibleItems + L"\n" +
           L"SelectedPath=" + selectedPath + L"\n" +
           L"SelectedIdentity=" + selectedIdentity + L"\n" +
           L"SelectedIndex=" + std::to_wstring(diagnostics.selectedIndex) + L"\n" +
           L"FocusedIdentity=" + focusedIdentity + L"\n" +
           L"FocusedIndex=" + std::to_wstring(diagnostics.focusedIndex) + L"\n" +
           L"OperationTarget=" + diagnostics.operationTarget + L"\n";
}
#endif
}

WindowShell::WindowShell() : previewController_([this](uint64_t requestId, PreviewResult result) {
    // Publish immutably: RenderDetails takes only this shared_ptr under the
    // lock, so a large decoded image is never deep-copied per paint frame.
    const auto state = result.state;
    auto payload = std::make_shared<const PreviewResult>(std::move(result));
    std::lock_guard<std::mutex> lock(previewMutex_);
    if (requestId == activePreviewRequest_) {
        preview_ = std::move(payload);
        switch (state) {
            case PreviewState::Ready: columnView_.SetUiaDetailsStatus(L"Preview: Ready"); break;
            case PreviewState::TooLarge: columnView_.SetUiaDetailsStatus(L"Preview: Too large"); break;
            case PreviewState::PermissionDenied: columnView_.SetUiaDetailsStatus(L"Preview: Permission denied"); break;
            case PreviewState::Unavailable: columnView_.SetUiaDetailsStatus(L"Preview: Unavailable"); break;
            case PreviewState::CloudPlaceholder: columnView_.SetUiaDetailsStatus(L"Preview: Cloud-only file"); break;
            case PreviewState::Disabled: columnView_.SetUiaDetailsStatus(L"Preview: Disabled"); break;
            case PreviewState::Loading: columnView_.SetUiaDetailsStatus(L"Preview: Loading"); break;
            case PreviewState::Unsupported: columnView_.SetUiaDetailsStatus(L"Preview: Unsupported"); break;
        }
        const HWND target = hwnd_.load();
        if (target != nullptr) PostMessageW(target, WM_APP_PREVIEW_READY, 0, 0);
    }
}) {}

WindowShell::~WindowShell() {
    if (windowBgBrush_ != nullptr) {
        DeleteObject(windowBgBrush_);
        windowBgBrush_ = nullptr;
        windowBgBrushColor_ = CLR_INVALID;
    }
    if (inlineRenameBgBrush_ != nullptr) {
        DeleteObject(inlineRenameBgBrush_);
        inlineRenameBgBrush_ = nullptr;
        inlineRenameBgBrushColor_ = CLR_INVALID;
    }
}

void WindowShell::NavigateWorkspace(const std::wstring& path, const std::wstring& selectName) {
    if (path.empty()) return;
    // quick-access-home 5.4: delegate the model + view sync to the single
    // Home-aware entry, then re-apply the requested selection (NavigateToLocation
    // performs a plain path navigation that cannot carry it).
    NavigateToLocation(NavigationLocation::FromPath(path));
    if (!selectName.empty()) {
        columnView_.NavigateToPath(path, selectName);
        // ui-v3 hardening V3-03: a rebuilt column chain can leave the new leaf
        // off-screen; reveal it with the same animated ensure-visible path the
        // click/keyboard flows use.
        EnsureColumnVisible(columnView_.FocusedColumnIndex(), NavigationViewportWidth());
        RefreshSelectionPresentation();
        RequestRepaint();
    }
}

void WindowShell::NavigateColumnViewTo(const std::wstring& path) {
    // View-only filesystem navigation (the model is already in sync -- used by
    // back/forward where the model moved first). quick-access-home 5.4: clear
    // the pane's Home kind; an empty path is "This PC", not Home.
    columnView_.SetPaneHome(static_cast<int>(navigationWorkspace_.ActivePaneIndex()), false);
    if (path.empty()) columnView_.NavigateToComputerRoot();
    else columnView_.NavigateToPath(path);
    // ui-v3 hardening V3-03: back/forward rebuilds the whole chain too.
    EnsureColumnVisible(columnView_.FocusedColumnIndex(), NavigationViewportWidth());
}

void WindowShell::HideToolWorkspaces() {
    searchPanel_.Hide();
    storageAnalysis_.Hide();
    navigationChrome_.SetSearchActive(false);
    SyncWorkspaceChrome();
    SetFocus(hwnd_);
}

void WindowShell::OpenSearchWorkspace() {
    storageAnalysis_.Hide();
    searchPanel_.ShowAndFocus(columnView_.ActivePanePath(), engineActive_,
                              CurrentShellLayout().contentRect);
    navigationChrome_.SetSearchActive(true);
    SyncWorkspaceChrome();
    RequestRepaint();
}

void WindowShell::OpenStorageWorkspace() {
    searchPanel_.Hide();
    navigationChrome_.SetSearchActive(false);
    const std::wstring scope = columnView_.ActivePanePath();
    storageAnalysis_.ShowAndFocus(scope, engineActive_, CurrentShellLayout().contentRect);
    SyncWorkspaceChrome();
    RequestRepaint();
}

void WindowShell::SyncWorkspaceChrome() {
    columnView_.SetBrowseContentActive(!searchPanel_.Visible() && !storageAnalysis_.Visible());
    NavigationSidebar::ActiveWorkspace workspace = NavigationSidebar::ActiveWorkspace::Browse;
    if (searchPanel_.Visible()) workspace = NavigationSidebar::ActiveWorkspace::Search;
    else if (storageAnalysis_.Visible()) workspace = NavigationSidebar::ActiveWorkspace::Storage;
    else if (navigationWorkspace_.ActiveContext().isHomeLocation) {
        workspace = NavigationSidebar::ActiveWorkspace::Home;
    }
    navigationSidebar_.SetActiveWorkspace(workspace);
    navigationSidebar_.Refresh();
    navigationChrome_.SetActiveViewMode(static_cast<int>(columnView_.ViewMode()));
    navigationChrome_.SetDualPaneActive(columnView_.IsDualPane());
    navigationChrome_.SetDetailsPaneActive(detailsPaneVisible_);
    navigationChrome_.Refresh();
    UpdateWindowTitle();
}

void WindowShell::UpdateWindowTitle() {
    if (!hwnd_ || galleryMode_) return;
    if (fileOpOutstanding_) return; // active progress title owns caption until finished
    std::wstring label;
    if (searchPanel_.Visible()) label = L"Fast Search";
    else if (storageAnalysis_.Visible()) label = L"Storage Analysis";
    else if (navigationWorkspace_.ActiveContext().isHomeLocation) label = L"Home";
    else {
        const std::wstring path = columnView_.ActivePanePath();
        if (path.empty()) label = L"This PC";
        else {
            const std::wstring disp = NormalizeDisplayPath(path);
            const size_t slash = disp.find_last_of(L"\\/");
            label = (slash == std::wstring::npos || slash + 1 >= disp.size()) ? disp : disp.substr(slash + 1);
        }
    }
    const std::wstring full = label.empty() ? L"FastFiles" : (label + L" \u2014 FastFiles");
    SetWindowTextW(hwnd_, full.c_str());
}

void WindowShell::ApplyBrowseSettings() {
    columnView_.SetViewMode(settings_.defaultViewMode);
    columnView_.SetShowHiddenFiles(settings_.showHiddenFiles);
    columnView_.SetFoldersFirst(settings_.foldersFirst);
    columnView_.SetNaturalSort(settings_.naturalSort);
    navigationChrome_.SetActiveViewMode(static_cast<int>(settings_.defaultViewMode));
}

void WindowShell::RefreshDriveMetadataAsync() {
    const HWND initialTarget = hwnd_.load();
    if (initialTarget == nullptr || !IsWindow(initialTarget)) return;
    if (!AdmitAsyncWork(driveMetadataWork_, 4)) return;
    driveMetadataWork_.push_back(std::async(std::launch::async, [this]() {
        auto* drives = new std::vector<DriveMetadata>(QueryAllDriveMetadata());
        const HWND target = hwnd_.load();
        if (target == nullptr || !IsWindow(target) ||
            !PostMessageW(target, WM_APP_DRIVES_READY, 0, reinterpret_cast<LPARAM>(drives))) {
            delete drives;
        }
    }).share());
}

void WindowShell::SaveWindowGeometryAndTabs() {
    if (!hwnd_ || !IsWindow(hwnd_)) return;
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (GetWindowPlacement(hwnd_, &wp)) {
        const RECT& r = wp.rcNormalPosition;
        navigationWorkspace_.SetWindowGeometry(
            r.left, r.top, r.right - r.left, r.bottom - r.top, wp.showCmd == SW_SHOWMAXIMIZED);
    }
    SaveActiveTabViewState();
    navigationWorkspace_.CaptureOpenTabsForPersistence();
}

void WindowShell::ShowSortMenu(POINT screenPoint) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    const BrowseSortField cur = columnView_.SortField();
    const bool desc = columnView_.SortDescending();
    auto addRadio = [&](UINT id, const wchar_t* text, bool checked) {
        AppendMenuW(menu, MF_STRING | (checked ? MF_CHECKED : 0), id, text);
    };
    addRadio(1, L"Name", cur == BrowseSortField::Name);
    addRadio(2, L"Date Modified", cur == BrowseSortField::Modified);
    addRadio(3, L"Size", cur == BrowseSortField::Size);
    addRadio(4, L"Type", cur == BrowseSortField::Type);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    addRadio(5, L"Ascending", !desc);
    addRadio(6, L"Descending", desc);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (columnView_.FoldersFirst() ? MF_CHECKED : 0), 7, L"Folders First");
    AppendMenuW(menu, MF_STRING | (columnView_.NaturalSort() ? MF_CHECKED : 0), 8, L"Natural Number Sort");
    AppendMenuW(menu, MF_STRING | (columnView_.ShowHiddenFiles() ? MF_CHECKED : 0), 9, L"Show Hidden Files");
    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN,
                                      screenPoint.x, screenPoint.y, hwnd_, nullptr);
    DestroyMenu(menu);
    switch (cmd) {
        case 1: columnView_.SetSort(BrowseSortField::Name, desc); break;
        case 2: columnView_.SetSort(BrowseSortField::Modified, desc); break;
        case 3: columnView_.SetSort(BrowseSortField::Size, desc); break;
        case 4: columnView_.SetSort(BrowseSortField::Type, desc); break;
        case 5: columnView_.SetSort(cur, false); break;
        case 6: columnView_.SetSort(cur, true); break;
        case 7: settings_.foldersFirst = !settings_.foldersFirst; columnView_.SetFoldersFirst(settings_.foldersFirst); SaveAndNotifySettings(); break;
        case 8: settings_.naturalSort = !settings_.naturalSort; columnView_.SetNaturalSort(settings_.naturalSort); SaveAndNotifySettings(); break;
        case 9: settings_.showHiddenFiles = !settings_.showHiddenFiles; columnView_.SetShowHiddenFiles(settings_.showHiddenFiles); SaveAndNotifySettings(); break;
        default: return;
    }
    RequestRepaint();
}

void WindowShell::ShowHomeContextMenu(const HomeActivation& act, POINT screenPoint) {
    if (act.kind != HomeActionKind::Folder || act.value.empty()) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    const auto& bms = navigationWorkspace_.State().bookmarks;
    size_t pinnedIndex = std::wstring::npos;
    for (size_t i = 0; i < bms.size(); ++i) {
        if (_wcsicmp(bms[i].path.c_str(), act.value.c_str()) == 0) { pinnedIndex = i; break; }
    }
    const bool pinned = pinnedIndex != std::wstring::npos;
    AppendMenuW(menu, MF_STRING, 1, L"Open");
    AppendMenuW(menu, MF_STRING, 2, L"Open in New Tab");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 3, pinned ? L"Unpin from Home & Sidebar" : L"Pin to Home & Sidebar");
    AppendMenuW(menu, MF_STRING, 4, L"Analyze Storage");
    AppendMenuW(menu, MF_STRING, 5, L"Copy Path");
    AppendMenuW(menu, MF_STRING, 6, L"Open Terminal Here");
    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenPoint.x, screenPoint.y, hwnd_, nullptr);
    DestroyMenu(menu);
    if (cmd == 1) {
        NavigateToLocation(NavigationLocation::FromPath(act.value));
    } else if (cmd == 2) {
        SaveActiveTabViewState();
        navigationWorkspace_.OpenTab(act.value);
        RestoreActiveTabViewState();
        SyncWorkspaceChrome();
        RefreshHomeData();
        RequestRepaint();
    } else if (cmd == 3) {
        if (pinned) navigationWorkspace_.RemoveBookmark(pinnedIndex);
        else navigationWorkspace_.AddBookmark(act.value);
        navigationWorkspace_.FlushState();
        navigationSidebar_.Refresh();
        RefreshHomeData();
        RequestRepaint();
    } else if (cmd == 4) {
        searchPanel_.Hide();
        storageAnalysis_.ShowAndFocus(act.value, engineActive_, CurrentShellLayout().contentRect);
        SyncWorkspaceChrome();
        RequestRepaint();
    } else if (cmd == 5) {
        CopyPathsToClipboard(hwnd_, {act.value});
        ShowStatusNotice(L"Copied path to clipboard.");
    } else if (cmd == 6) {
        LaunchTerminalHere(hwnd_, act.value, settings_.preferredTerminal);
    }
}

void WindowShell::OpenQuickLookForSelection() {
    if (quickLook_.IsOpen()) {
        quickLook_.Close();
        return;
    }
    const auto selection = CurrentCommandSelection();
    if (selection.size() != 1) return;
    const std::wstring target = selection.front().path;
    if (target.empty()) return;
    std::vector<std::wstring> siblings;
    size_t initialIndex = 0;
    bool foundTarget = false;
    if (!searchPanel_.Visible() && !storageAnalysis_.Visible()) {
        for (const auto& p : columnView_.OrderedDisplayPaths()) {
            if (_wcsicmp(p.c_str(), target.c_str()) == 0) {
                initialIndex = siblings.size();
                foundTarget = true;
            }
            siblings.push_back(p);
        }
    }
    if (!foundTarget) {
        siblings.clear();
        siblings.push_back(target);
        initialIndex = 0;
    }
    quickLook_.SetOpenFileCallback([this](const std::wstring& p) { OpenWithDefaultApplication(hwnd_, p); });
    quickLook_.SetCopyPathCallback([this](const std::wstring& p) {
        CopyPathsToClipboard(hwnd_, {p});
        ShowStatusNotice(L"Copied path to clipboard.");
    });
    quickLook_.Show(hwnd_, siblings, initialIndex, darkTheme_, settings_.maxAutoPreviewBytes);
}

void WindowShell::NavigateToLocation(const NavigationLocation& location,
                                     const std::function<void()>& populateFileSystem) {
    HideToolWorkspaces();
    // quick-access-home 5.4: Home and filesystem destinations take separate
    // model + view paths. `Navigate` no-ops when the model is already at the
    // target location, so callers that moved the model first (back/forward,
    // address/drive/breadcrumb commits) stay history-safe here.
    const int activePane = static_cast<int>(navigationWorkspace_.ActivePaneIndex());
    if (location.IsHome()) {
        navigationWorkspace_.Navigate(NavigationLocation::Home());
        columnView_.SetPaneHome(activePane, true);
    } else {
        navigationWorkspace_.Navigate(location.path);
        columnView_.SetPaneHome(activePane, false);
        if (populateFileSystem) populateFileSystem();
        else if (location.path.empty()) columnView_.NavigateToComputerRoot();
        else columnView_.NavigateToPath(location.path);
        // ui-v3 hardening V3-03: address-bar/breadcrumb/drive/sidebar commits
        // rebuild the column chain from scratch, which used to keep the
        // horizontal scroll anchored at the old position and left the new leaf
        // column off-screen (the viewport kept showing stale root columns).
        EnsureColumnVisible(columnView_.FocusedColumnIndex(), NavigationViewportWidth());
    }
    RefreshSelectionPresentation();
    // original-vision-journey-recovery 3.1: workspace chrome must observe the
    // new location, after Home/filesystem state and the columns agree.
    SyncWorkspaceChrome();
    RefreshHomeData();
    RequestRepaint();
}

void WindowShell::RefreshHomeData() {
    // quick-access-home 5.5: rebuild the Home snapshot from live state. Called
    // from every data-mutation refresh point (navigation, back/forward, tabs,
    // panes, bookmarks, recents, search history, known-folder re-resolve).
    HomeData data;
    data.pinned = navigationWorkspace_.State().bookmarks;
    data.recentFolders = navigationWorkspace_.RecentFoldersForHome(10);
    data.recentSearches = searchPanel_.RecentQueries(10);
    data.knownFolders = navigationWorkspace_.EnumerateKnownFolders();
    data.showActions = true;
    columnView_.SetHomeData(data);
    RequestRepaint();
}

void WindowShell::SaveActiveTabViewState() {
    // A mouse click updates the workspace pane after ColumnView hit-testing;
    // keep the model's active-pane choice authoritative before persisting.
    navigationWorkspace_.ActivatePane(static_cast<size_t>(columnView_.ActivePane()));
    const size_t paneCount = navigationWorkspace_.ActivePaneCount();
    for (size_t pane = 0; pane < paneCount; ++pane) {
        auto& context = navigationWorkspace_.PaneContext(pane);
        std::vector<std::wstring> columnPaths;
        int focusedIndex = 0;
        float scrollOffset = 0.0f;
        columnView_.SavePaneState(static_cast<int>(pane), columnPaths, focusedIndex, scrollOffset);
        context.columnPaths = std::move(columnPaths);
        context.columnSelections = {focusedIndex};
        context.columnScrollOffsets = {scrollOffset};
        if (focusedIndex >= 0 && focusedIndex < static_cast<int>(context.columnPaths.size())) {
            context.currentPath = context.columnPaths[static_cast<size_t>(focusedIndex)];
        }
    }
}

void WindowShell::RestoreActiveTabViewState() {
    HideToolWorkspaces();
    const bool dualPane = navigationWorkspace_.ActivePaneCount() == 2;
    columnView_.SetDualPane(dualPane);
    for (size_t pane = 0; pane < navigationWorkspace_.ActivePaneCount(); ++pane) {
        const auto& context = navigationWorkspace_.PaneContext(pane);
        columnView_.ActivatePane(static_cast<int>(pane));
        if (context.isHomeLocation) {
            // quick-access-home 5.4: a Home pane carries no column state; keep
            // the pane in Home mode and skip column restoration entirely.
            columnView_.SetPaneHome(static_cast<int>(pane), true);
            continue;
        }
        columnView_.SetPaneHome(static_cast<int>(pane), false);
        if (context.columnPaths.empty() ||
            (context.columnPaths.size() == 1 && context.columnPaths.front().empty())) {
            if (context.currentPath.empty()) columnView_.NavigateToComputerRoot();
            else columnView_.NavigateToPath(context.currentPath);
            // ui-v3 hardening V3-03: same reveal for restored fallback chains.
            EnsureColumnVisible(columnView_.FocusedColumnIndex(), NavigationViewportWidth());
            continue;
        }
        columnView_.RestorePaneState(
            static_cast<int>(pane), context.columnPaths,
            context.columnSelections.empty() ? 0 : context.columnSelections.front(),
            context.columnScrollOffsets.empty() ? 0.0f : context.columnScrollOffsets.front());
    }
    columnView_.ActivatePane(static_cast<int>(navigationWorkspace_.ActivePaneIndex()));
}

float WindowShell::NavigationViewportWidth() const {
    return CurrentShellLayout().details.availableColumnWidthDip;
}

ffui::MainShellLayout WindowShell::CurrentShellLayout() const {
    RECT client{};
    GetClientRect(hwnd_, &client);
    const float scale = CurrentDpiScale();
    // Search and Storage are alternate workspace surfaces.  They replace the
    // browse/details board, so their native controls and treemap receive the
    // full post-navigation content rect rather than reserving a stale details
    // pane underneath them.
    const bool reserveDetails = detailsPaneVisible_ &&
        !searchPanel_.Visible() && !storageAnalysis_.Visible() &&
        !navigationWorkspace_.ActiveContext().isHomeLocation;
    return ffui::ComputeMainShellLayout(
        static_cast<float>((std::max)(0L, client.right - client.left)),
        static_cast<float>((std::max)(0L, client.bottom - client.top)),
        static_cast<float>(navigationSidebar_.Width()),
        ffui::UiMetrics::kChromeHeight,
        reserveDetails,
        scale,
        columnView_.IsDualPane());
}

CommandContext WindowShell::CurrentCommandContext() const {
    return {ClassifySelection(CurrentCommandSelection()),
            !clipboardPaths_.empty() || HasFilesOnClipboard(hwnd_),
            !storageAnalysis_.Visible() && !searchPanel_.Visible(),
            fileOperations_.HasOutstandingWork()};
}

std::vector<SelectionItem> WindowShell::CurrentCommandSelection() const {
    if (storageAnalysis_.Visible()) return storageAnalysis_.ActiveSelectionItems();
    if (searchPanel_.Visible()) return searchPanel_.ActiveSelectionItems();
    return columnView_.ActiveSelectionItems();
}

bool WindowShell::InitializeCommands() {
    const BaselineHandlers handlers{[this](const std::wstring& commandId) -> CommandHandler {
        return [this, commandId](const std::vector<std::wstring>& paths) {
            if (commandId == L"file.cancel-operations") {
                CancelFileOperations();
                return;
            }
            const std::wstring activePath = columnView_.ActivePanePath();
            if (!activePath.empty() && activePath != navigationWorkspace_.ActiveContext().currentPath) {
                navigationWorkspace_.Navigate(activePath);
                RefreshHomeData(); // quick-access-home 5.5: navigation records recents
            }
            if (commandId == L"file.copy" || commandId == L"file.cut") {
                clipboardPaths_ = paths;
                clipboardIsCut_ = commandId == L"file.cut";
                // Keep the app-local vector as a fallback for a clipboard that
                // is temporarily owned by another process, but publish the
                // normal shell format whenever possible so Explorer and other
                // file managers can paste this selection.
                const bool published = CopyFilesToClipboard(hwnd_, paths, clipboardIsCut_);
                clipboardSequenceNumber_ = published ? GetClipboardSequenceNumber() : 0;
                SyncCutGhost();
            } else if (commandId == L"file.paste") {
                const std::wstring destination = columnView_.ActivePanePath();
                // The shell clipboard is authoritative: read it fresh at paste
                // time so content copied elsewhere after our last app-local
                // copy wins. The app-local vector is only a fallback for a
                // clipboard another process temporarily owns or has cleared --
                // it must never shadow fresher clipboard content.
                bool externalCut = false;
                std::vector<std::wstring> pathsToPaste = ReadFilesFromClipboard(hwnd_, externalCut);
                // Preferred DropEffect is the interoperable source of truth,
                // but clipboard managers are allowed to preserve CF_HDROP and
                // drop that auxiliary format. Recover the app's own Cut only
                // while the sequence number and path list still match; this
                // cannot turn a later external clipboard copy into a move.
                const DWORD currentClipboardSeq = GetClipboardSequenceNumber();
                const bool localClipboardCut = CanUseLocalCutClipboardFallback(
                    pathsToPaste, clipboardPaths_, externalCut, clipboardIsCut_,
                    currentClipboardSeq, clipboardSequenceNumber_);
                bool cut = externalCut || localClipboardCut;
                if (pathsToPaste.empty() && !clipboardPaths_.empty()) {
                    if (clipboardSequenceNumber_ != 0 && currentClipboardSeq == clipboardSequenceNumber_) {
                        pathsToPaste = clipboardPaths_;
                        cut = clipboardIsCut_;
                    } else {
                        clipboardPaths_.clear();
                        clipboardIsCut_ = false;
                        clipboardSequenceNumber_ = 0;
                        SyncCutGhost();
                    }
                }
                if (!pathsToPaste.empty() && (!cut || (clipboardSequenceNumber_ != 0 && currentClipboardSeq != clipboardSequenceNumber_))) {
                    clipboardPaths_.clear();
                    clipboardIsCut_ = false;
                    clipboardSequenceNumber_ = 0;
                    SyncCutGhost();
                }
                if (!pathsToPaste.empty() && !destination.empty()) {
                    FileOperationRequest request{};
                    request.kind = cut ? FileOperationKind::Move : FileOperationKind::Copy;
                    request.sources = pathsToPaste;
                    request.destination = destination;
                    request.recordHistory = true;
                    // FF-P1-13: defer clearing Cut clipboard until Move actually completes.
                    request.clearsCutClipboard = cut;
                    request.cutClipboardSequence = cut ? currentClipboardSeq : 0;
                    EnqueueFileOperation(std::move(request));
                }
            } else if (commandId == L"file.new-folder") {
                const std::wstring destination = columnView_.ActivePanePath();
                if (!destination.empty()) {
                    const auto exists = [](const std::wstring& path) { return GetFileAttributesW(ExtendedLengthPath(path).c_str()) != INVALID_FILE_ATTRIBUTES; };
                    const std::wstring suggested = exists((std::filesystem::path(destination) / L"New folder").wstring())
                        ? GenerateKeepBothName(destination, L"New folder", exists) : L"New folder";
                    EnqueueFileOperation({FileOperationKind::CreateFolder, {}, destination, suggested, true});
                }
            } else if (commandId == L"file.new-file") {
                const std::wstring destination = columnView_.ActivePanePath();
                if (!destination.empty()) {
                    const auto exists = [](const std::wstring& path) { return GetFileAttributesW(ExtendedLengthPath(path).c_str()) != INVALID_FILE_ATTRIBUTES; };
                    const std::wstring suggested = exists((std::filesystem::path(destination) / L"New file.txt").wstring())
                        ? GenerateKeepBothName(destination, L"New file.txt", exists) : L"New file.txt";
                    EnqueueFileOperation({FileOperationKind::CreateFile, {}, destination, suggested, true});
                }
            } else if (commandId == L"file.duplicate" && !paths.empty()) {
                std::map<std::wstring, std::vector<std::wstring>, ffprotocol::CaseInsensitivePathLess> byParent;
                std::vector<std::wstring> parentOrder;
                for (const auto& p : paths) {
                    const std::wstring parent = std::filesystem::path(p).parent_path().wstring();
                    if (parent.empty()) continue;
                    if (!byParent.contains(parent)) parentOrder.push_back(parent);
                    byParent[parent].push_back(p);
                }
                for (size_t i = 0; i < parentOrder.size(); ++i) {
                    const auto& parent = parentOrder[i];
                    FileOperationRequest request{};
                    request.kind = FileOperationKind::Copy;
                    request.sources = std::move(byParent[parent]);
                    request.destination = parent;
                    request.recordHistory = true;
                    EnqueueFileOperation(std::move(request), /*preservePriorFailures=*/i > 0);
                }
            } else if (commandId == L"file.delete" || commandId == L"file.delete-permanently") {
                const bool permanent = commandId == L"file.delete-permanently";
                if (paths.empty()) return;
                if (permanent) {
                    std::wstring prompt = L"Permanently delete " + std::to_wstring(paths.size()) +
                        (paths.size() == 1 ? L" item" : L" items") + L"? This cannot be undone.\n";
                    constexpr size_t kMaxShown = 5;
                    const size_t shown = (std::min)(paths.size(), kMaxShown);
                    for (size_t i = 0; i < shown; ++i) {
                        prompt += L"\n\u2022 " + ffui::NormalizeDisplayPath(paths[i]);
                    }
                    if (paths.size() > kMaxShown) {
                        prompt += L"\n\u2026 and " + std::to_wstring(paths.size() - kMaxShown) + L" more";
                    }
                    if (MessageBoxW(hwnd_, prompt.c_str(), L"Delete permanently", MB_OKCANCEL | MB_DEFBUTTON2 | MB_ICONWARNING) != IDOK) return;
                }
                EnqueueFileOperation({FileOperationKind::Delete, paths, {}, {}, !permanent});
            } else if (commandId == L"file.undo") {
                const auto undo = operationHistory_.Pop();
                if (!undo) {
                    ShowStatusNotice(L"Nothing to undo in this session.");
                    return;
                }
                const uint64_t undoToken = nextUndoToken_++;
                pendingUndos_.emplace(undoToken, *undo);
                if (undo->kind == ReversibleOperationKind::RecycleDelete) {
                    FileOperationRequest request{};
                    request.kind = FileOperationKind::Restore;
                    request.restorePaths = undo->paths;
                    request.recordHistory = false;
                    request.undoToken = undoToken;
                    for (const auto& path : undo->paths) request.sources.push_back(path.originalPath);
                    EnqueueFileOperation(std::move(request));
                } else if (undo->kind == ReversibleOperationKind::Rename && undo->paths.size() == 1) {
                    FileOperationRequest request{};
                    request.kind = FileOperationKind::Rename;
                    request.sources = {undo->paths.front().resultingPath};
                    request.newName = std::filesystem::path(undo->paths.front().originalPath).filename().wstring();
                    request.recordHistory = false;
                    request.undoToken = undoToken;
                    EnqueueFileOperation(std::move(request));
                } else if (undo->kind == ReversibleOperationKind::Rename && undo->paths.size() > 1) {
                    std::vector<std::pair<std::wstring, std::wstring>> pairs;
                    pairs.reserve(undo->paths.size());
                    for (const auto& entry : undo->paths) {
                        pairs.emplace_back(
                            entry.resultingPath,
                            std::filesystem::path(entry.originalPath).filename().wstring());
                    }
                    EnqueueBatchRenameOperation(std::move(pairs), /*recordHistory=*/false, undoToken);
                } else {
                    FileOperationRequest request{};
                    request.kind = FileOperationKind::Move;
                    request.restorePaths = undo->paths;
                    for (const auto& path : undo->paths) request.sources.push_back(path.resultingPath);
                    request.recordHistory = false;
                    request.undoToken = undoToken;
                    EnqueueFileOperation(std::move(request));
                }
            } else if (commandId == L"item.open" && paths.size() == 1) {
                if (searchPanel_.Visible()) {
                    searchPanel_.ActivateSelection();
                    return;
                }
                const DWORD attributes = GetFileAttributesW(paths.front().c_str());
                if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) NavigateWorkspace(paths.front());
                else if (!OpenWithDefaultApplication(hwnd_, paths.front())) MessageBoxW(hwnd_, L"The item could not be opened.", L"Open", MB_OK | MB_ICONERROR);
            } else if (commandId == L"item.open-with" && paths.size() == 1) {
                if (!ShowOpenWithPicker(hwnd_, paths.front())) MessageBoxW(hwnd_, L"The application picker could not be opened.", L"Open with", MB_OK | MB_ICONERROR);
            } else if (commandId == L"item.copy-path") {
                if (!CopyPathsToClipboard(hwnd_, paths)) {
                    ShowStatusNotice(L"Could not copy the path to the clipboard.");
                }
            } else if (commandId == L"item.copy-relative-path") {
                // Base folder: the other pane's current location when dual-pane
                // mode is active, else the current view's root (leftmost)
                // column location (spec, "Copy Relative Path Action").
                // PathsRelativeTo falls back to the absolute path when no
                // relative path exists (cross-volume), surfaced to the user
                // via the notification below.
                const std::optional<std::wstring> otherPane = navigationWorkspace_.OtherPanePath();
                const std::wstring base = otherPane ? *otherPane : columnView_.RootPath();
                bool fallback = false;
                const auto relative = PathsRelativeTo(paths, base, fallback);
                if (!CopyPathsToClipboard(hwnd_, relative)) {
                    ShowStatusNotice(L"Could not copy the path to the clipboard.");
                }
                if (fallback) ShowStatusNotice(L"Cross-volume selection: copied absolute path instead.");
            } else if (commandId == L"item.open-containing-folder" && paths.size() == 1) {
                const std::filesystem::path selected(paths.front());
                NavigateWorkspace(selected.parent_path().wstring(), selected.filename().wstring());
            } else if (commandId == L"item.reveal-in-explorer" && paths.size() == 1) {
                if (!RevealInExplorer(hwnd_, paths.front())) {
                    ShowStatusNotice(L"Could not reveal the selected item in File Explorer.");
                }
            } else if (commandId == L"item.open-terminal") {
                const std::wstring target = paths.size() == 1 ? paths.front() : columnView_.ActivePanePath();
                if (!target.empty()) LaunchTerminalHere(hwnd_, target, settings_.preferredTerminal);
            } else if (commandId == L"item.properties") {
                bool ok = false;
                if (paths.size() == 1) {
                    ok = SHObjectProperties(hwnd_, SHOP_FILEPATH, paths.front().c_str(), nullptr) != FALSE;
                } else if (paths.size() > 1) {
                    std::vector<PIDLIST_ABSOLUTE> pidls;
                    pidls.reserve(paths.size());
                    for (const auto& p : paths) {
                        PIDLIST_ABSOLUTE pidl = nullptr;
                        if (SUCCEEDED(SHParseDisplayName(p.c_str(), nullptr, &pidl, 0, nullptr)) && pidl != nullptr) {
                            pidls.push_back(pidl);
                        }
                    }
                    if (!pidls.empty()) {
                        Microsoft::WRL::ComPtr<IShellItemArray> itemArray;
                        Microsoft::WRL::ComPtr<IDataObject> dataObject;
                        std::vector<LPCITEMIDLIST> constPidls(pidls.begin(), pidls.end());
                        if (SUCCEEDED(SHCreateShellItemArrayFromIDLists(
                                static_cast<UINT>(constPidls.size()), constPidls.data(), &itemArray)) &&
                            itemArray &&
                            SUCCEEDED(itemArray->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&dataObject))) &&
                            dataObject) {
                            ok = SUCCEEDED(SHMultiFileProperties(dataObject.Get(), 0));
                        }
                        for (PIDLIST_ABSOLUTE pidl : pidls) {
                            ILFree(pidl);
                        }
                    }
                }
                if (!paths.empty() && !ok) {
                    MessageBoxW(hwnd_, L"Windows could not open the item properties.",
                                L"Properties", MB_OK | MB_ICONERROR);
                }
            } else if (commandId == L"selection.select-all") {
                columnView_.SelectAll();
                RefreshSelectionPresentation();
                RequestRepaint();
            } else if (commandId == L"navigation.up") {
                // quick-access-home 5.4: from Home the active pane reports an
                // empty path, so ParentNavigationPath returns nullopt and Up is
                // a no-op -- Home has no filesystem parent.
                const auto parentPath = ParentNavigationPath(columnView_.ActivePanePath());
                if (parentPath.has_value()) {
                    if (parentPath->empty()) {
                        HideToolWorkspaces();
                        navigationWorkspace_.Navigate(std::wstring{});
                        columnView_.NavigateToComputerRoot();
                        RefreshSelectionPresentation();
                        SyncWorkspaceChrome();
                        RefreshHomeData(); // quick-access-home 5.5: navigation records recents
                        RequestRepaint();
                    } else {
                        NavigateWorkspace(*parentPath);
                    }
                }
            } else if (commandId == L"navigation.refresh") {
                columnView_.RefreshActiveColumn();
            } else if (commandId == L"search.focus") {
                OpenSearchWorkspace();
            } else if (commandId == L"storage.analyze") {
                OpenStorageWorkspace();
            } else if (commandId == L"app.settings") {
                settingsDialog_.Show();
            } else if (commandId == L"app.export-diagnostics") {
                SendMessageW(hwnd_, WM_COMMAND, kMenuExportDiagnostics, 0);
            } else if (commandId == L"app.forget-unavailable-drive") {
                SendMessageW(hwnd_, WM_COMMAND, kMenuForgetUnavailableDrive, 0);
            } else if (commandId == L"app.last-operation-errors") {
                SendMessageW(hwnd_, WM_COMMAND, kMenuOperationDetails, 0);
            } else if (commandId == L"app.command-palette") {
                paletteTargets_ = SelectionPaths(CurrentCommandSelection());
                paletteStorage_ = storageAnalysis_.Visible();
                paletteSearch_ = searchPanel_.Visible();
                commandPalette_.Show(CurrentCommandContext());
            } else if (commandId == L"navigation.focus-path") {
                navigationChrome_.FocusAddressBar();
            } else if (commandId == L"navigation.add-bookmark") {
                const std::wstring path = columnView_.ActivePanePath();
                if (!path.empty()) {
                    navigationWorkspace_.AddBookmark(path);
                    navigationWorkspace_.FlushState();
                    navigationSidebar_.Refresh();
                    RefreshHomeData(); // quick-access-home 5.5: keep Home Pinned in sync
                    RequestRepaint();
                }
            } else if (commandId == L"navigation.new-tab") {
                SaveActiveTabViewState();
                navigationWorkspace_.OpenTab(); // quick-access-home D7: Home default
                RestoreActiveTabViewState();
                RefreshSelectionPresentation();
                SyncWorkspaceChrome();
                RefreshHomeData();
                RequestRepaint();
            } else if (commandId == L"navigation.close-tab") {
                SaveActiveTabViewState();
                if (navigationWorkspace_.CloseActiveTab()) {
                    RestoreActiveTabViewState();
                    RefreshSelectionPresentation();
                    SyncWorkspaceChrome();
                    RefreshHomeData();
                    RequestRepaint();
                }
            } else if (commandId == L"navigation.next-tab" || commandId == L"navigation.previous-tab") {
                const size_t count = navigationWorkspace_.TabCount();
                if (count > 1) {
                    const size_t current = navigationWorkspace_.ActiveTabIndex();
                    SaveActiveTabViewState();
                    const size_t next = commandId == L"navigation.next-tab"
                        ? (current + 1) % count
                        : (current + count - 1) % count;
                    if (navigationWorkspace_.SwitchTab(next)) {
                        RestoreActiveTabViewState();
                        RefreshSelectionPresentation();
                        SyncWorkspaceChrome();
                        RefreshHomeData();
                        RequestRepaint();
                    }
                }
            } else if (commandId == L"navigation.reopen-tab") {
                if (navigationWorkspace_.ReopenClosedTab()) {
                    RestoreActiveTabViewState();
                    RefreshSelectionPresentation();
                    SyncWorkspaceChrome();
                    RefreshHomeData();
                    RequestRepaint();
                }
            } else if (commandId == L"navigation.back" || commandId == L"navigation.forward") {
                const bool moved = commandId == L"navigation.back" ? navigationWorkspace_.GoBack() : navigationWorkspace_.GoForward();
                if (moved) {
                    // quick-access-home 5.4: GoBack/GoForward already moved the
                    // model, so calling Navigate here would push a duplicate
                    // history entry. Sync the view only, restoring the pane's
                    // Home/FS kind from the active context.
                    const auto& context = navigationWorkspace_.ActiveContext();
                    const int activePane = static_cast<int>(navigationWorkspace_.ActivePaneIndex());
                    if (context.isHomeLocation) {
                        columnView_.SetPaneHome(activePane, true);
                    } else {
                        columnView_.SetPaneHome(activePane, false);
                        NavigateColumnViewTo(context.currentPath);
                    }
                    RefreshSelectionPresentation();
                    SyncWorkspaceChrome();
                    RefreshHomeData();
                    RequestRepaint();
                }
            } else if (commandId == L"navigation.home") {
                // quick-access-home 5.3: Alt+Home navigates the active context
                // to the Home surface.
                NavigateToLocation(NavigationLocation::Home());
            } else if (commandId == L"navigation.toggle-column-view" || commandId == L"navigation.toggle-dual-pane") {
                const bool enabled = !navigationWorkspace_.IsDualPane();
                if (enabled) navigationWorkspace_.EnableDualPane();
                else navigationWorkspace_.DisableDualPane();
                // Keep the rendered ColumnView model in lockstep with the
                // workspace state. Previously the command only changed the
                // model, leaving ColumnView's dual-pane renderer disabled.
                columnView_.SetDualPane(enabled);
                // quick-access-home 5.4: after a pane-count change, sync each
                // pane's Home kind so a Home pane stays Home and an FS pane
                // renders columns.
                for (size_t pane = 0; pane < navigationWorkspace_.ActivePaneCount(); ++pane) {
                    columnView_.SetPaneHome(static_cast<int>(pane),
                                            navigationWorkspace_.PaneContext(pane).isHomeLocation);
                }
                RefreshHomeData();
                navigationChrome_.Refresh();
                RequestRepaint();
            } else if (commandId == L"view.toggle-details-pane") {
                detailsPaneVisible_ = !detailsPaneVisible_;
                navigationChrome_.SetDetailsPaneActive(detailsPaneVisible_);
                RequestRepaint();
            } else if (commandId == L"navigation.toggle-sidebar") {
                updatingResponsiveSidebar_ = true;
                navigationSidebar_.ToggleCollapsed();
                updatingResponsiveSidebar_ = false;
                sidebarAutoCollapsed_ = false;
            } else if (commandId == L"navigation.duplicate-tab") {
                SaveActiveTabViewState();
                navigationWorkspace_.DuplicateTab(navigationWorkspace_.ActiveTabIndex());
                RestoreActiveTabViewState();
                RefreshSelectionPresentation();
                SyncWorkspaceChrome();
                RefreshHomeData();
                RequestRepaint();
            } else if (commandId == L"view.mode.columns" || commandId == L"view.mode.details" || commandId == L"view.mode.grid") {
                settings_.defaultViewMode = commandId == L"view.mode.details"
                    ? ffprotocol::BrowseViewMode::Details
                    : (commandId == L"view.mode.grid" ? ffprotocol::BrowseViewMode::Grid
                                                      : ffprotocol::BrowseViewMode::Columns);
                columnView_.SetViewMode(settings_.defaultViewMode);
                navigationChrome_.SetActiveViewMode(static_cast<int>(settings_.defaultViewMode));
                SaveAndNotifySettings();
                RequestRepaint();
            } else if (commandId == L"view.sort-menu") {
                POINT pt{};
                GetCursorPos(&pt);
                ShowSortMenu(pt);
            } else if (commandId == L"view.toggle-hidden") {
                settings_.showHiddenFiles = !settings_.showHiddenFiles;
                columnView_.SetShowHiddenFiles(settings_.showHiddenFiles);
                SaveAndNotifySettings();
                ShowStatusNotice(settings_.showHiddenFiles ? L"Showing hidden files." : L"Hiding hidden files.");
                RequestRepaint();
            } else if (commandId == L"view.quick-filter") {
                const auto filter = PromptForLeafName(hwnd_, L"Filter current folder (leave empty to clear)", columnView_.QuickFilter());
                if (filter.has_value()) {
                    columnView_.SetQuickFilter(*filter);
                    if (filter->empty()) ShowStatusNotice(L"Folder filter cleared.");
                    else ShowStatusNotice(L"Filtering folder by \"" + *filter + L"\".");
                    RequestRepaint();
                }
            } else if (commandId == L"view.quick-look") {
                OpenQuickLookForSelection();
            } else if (commandId == L"app.toggle-theme") {
                settings_.theme = ffui::NextThemeTogglePreference(settings_.theme, IsSystemDark());
                SaveAndNotifySettings();
                ApplyTheme();
            } else if (commandId == L"file.batch-rename" && paths.size() >= 2) {
                const auto renames = ShowBatchRenameDialog(hwnd_, paths, darkTheme_);
                if (!renames.empty()) {
                    EnqueueBatchRenameOperation(renames);
                }
            } else if (commandId == L"file.compress-zip" && !paths.empty()) {
                std::wstring destDir = (!searchPanel_.Visible() && !storageAnalysis_.Visible())
                    ? columnView_.ActivePanePath()
                    : std::filesystem::path(paths.front()).parent_path().wstring();
                if (destDir.empty()) {
                    destDir = std::filesystem::path(paths.front()).parent_path().wstring();
                }
                if (destDir.empty()) {
                    ShowStatusNotice(L"Cannot determine a destination folder for the ZIP archive.");
                    return;
                }
                ShowStatusNotice(L"Compressing to ZIP\u2026");
                const HWND targetHwnd = hwnd_.load();
                CompressToZipAsync(paths, destDir, [targetHwnd](ArchiveOperationResult result) {
                    auto* payload = new ArchiveOperationResult(std::move(result));
                    if (!targetHwnd || !PostMessageW(targetHwnd, WM_APP_ARCHIVE_DONE, 0, reinterpret_cast<LPARAM>(payload))) {
                        delete payload;
                    }
                });
            } else if (commandId == L"file.extract-here" && paths.size() == 1) {
                if (!IsSupportedArchivePath(paths.front())) {
                    ShowStatusNotice(L"Selected file is not a supported archive (.zip/.tar/.gz/.tgz/.jar/.nupkg/.whl).");
                    return;
                }
                ShowStatusNotice(L"Extracting archive\u2026");
                const HWND targetHwnd = hwnd_.load();
                const std::wstring destDir = std::filesystem::path(paths.front()).parent_path().wstring();
                ExtractArchiveAsync(paths.front(), destDir, [targetHwnd](ArchiveOperationResult result) {
                    auto* payload = new ArchiveOperationResult(std::move(result));
                    if (!targetHwnd || !PostMessageW(targetHwnd, WM_APP_ARCHIVE_DONE, 0, reinterpret_cast<LPARAM>(payload))) {
                        delete payload;
                    }
                });
            } else if (commandId == L"file.rename" && paths.size() == 1) {
                if (!searchPanel_.Visible() && !storageAnalysis_.Visible()) {
                    BeginInlineRename(paths.front());
                    return;
                }
                const std::filesystem::path source(paths.front());
                const auto name = PromptForLeafName(hwnd_, L"Rename", source.filename().wstring());
                if (name && !name->empty() && *name != source.filename().wstring()) {
                    std::wstring reason;
                    const auto sibling = source.parent_path() / *name;
                    const bool caseOnlyRename = _wcsicmp(name->c_str(), source.filename().c_str()) == 0;
                    if (!IsValidFileName(*name, &reason)) {
                        ShowStatusNotice(reason);
                    } else if (!caseOnlyRename && GetFileAttributesW(ExtendedLengthPath(sibling.wstring()).c_str()) != INVALID_FILE_ATTRIBUTES) {
                        ShowStatusNotice(L"An item with that name already exists in this folder.");
                    } else {
                        EnqueueFileOperation({FileOperationKind::Rename, paths, {}, *name, true});
                    }
                }
            }
        };
    }};
    if (!RegisterBaselineCommands(commandRegistry_, handlers)) return false;
    const auto shortcutPath = ffprotocol::ShortcutSettingsPath();
    std::error_code shortcutError;
    const bool canonicalExists = !shortcutPath.empty() && std::filesystem::exists(shortcutPath, shortcutError);
    if (canonicalExists) {
        shortcuts_.Load(shortcutPath, commandRegistry_, [](const std::wstring& message) {
            OutputDebugStringW((message + L"\n").c_str());
        });
    } else {
        shortcuts_.ResetDefaults(commandRegistry_);
        const ffprotocol::LegacyShortcutSettings legacy = ffprotocol::LoadLegacyShortcutSettings();
        if (legacy.sectionPresent) {
            if (!legacy.valid) {
                OutputDebugStringW(L"Legacy shortcut settings were malformed; defaults retained.\n");
            } else {
                shortcuts_.ImportLegacy(legacy.bindings, commandRegistry_, [](const std::wstring& message) {
                    OutputDebugStringW((message + L"\n").c_str());
                });
            }
            // Persist the migration result once. From this point forward the
            // general settings shortcut section is never consulted again.
            if (!shortcutPath.empty()) shortcuts_.Save(shortcutPath);
        }
    }
    if (!commandPalette_.Initialize(hwnd_, &commandRegistry_, &shortcuts_,
        [this](const std::wstring& id) {
            const auto* command = commandRegistry_.Find(id);
            if (command != nullptr && CommandUsesSelection(*command) &&
                (paletteStorage_ != storageAnalysis_.Visible() || paletteSearch_ != searchPanel_.Visible() ||
                 paletteTargets_ != SelectionPaths(CurrentCommandSelection()))) {
                ShowStatusNotice(L"The selection changed. Select the item again to run that command.");
                return;
            }
            InvokeCommand(id);
        })) return false;
    if (!searchPanel_.Initialize(hwnd_, &engineClient_, [this](const ffsearch::Candidate& candidate,
                                                                  const ffsearch::PathReconstruction& path) {
        const std::wstring navigationPath = candidate.isDirectory
            ? (std::filesystem::path(candidate.folder) / candidate.name).wstring()
            : candidate.folder;
        if (navigationPath.empty()) {
            SyncWorkspaceChrome();
            return;
        }
        // original-vision-journey-recovery 3.1: use the Home-aware shell
        // transition, retaining the engine's reconstructed ancestry without
        // first rebuilding/enumerating a second, path-only column chain.
        NavigateToLocation(NavigationLocation::FromPath(navigationPath), [this, &candidate, &path]() {
            if (path.complete) columnView_.NavigateToHierarchy(path.segments, candidate.isDirectory);
            else columnView_.NavigateToHierarchy(
                (std::filesystem::path(candidate.folder) / candidate.name).wstring(), candidate.isDirectory);
        });
    }, settings_.retainSearchHistory)) return false;
    searchPanel_.SetDefaultScope(settings_.defaultSearchScope);
    // quick-access-home 5.6: search history changes refresh Home's Recent
    // searches section.
    searchPanel_.SetHistoryChangedCallback([this] { RefreshHomeData(); });
    searchPanel_.SetDragOutCallback([this](const std::vector<std::wstring>& paths, DWORD keyState) {
        ExecuteFileDragOut(paths, keyState);
    });
    return true;
}

void WindowShell::EnqueueFileOperation(FileOperationRequest request, bool preservePriorFailures) {
    pendingPreservePriorFailures_.push_back(preservePriorFailures);
    fileOperations_.Enqueue(std::move(request));
}

void WindowShell::EnqueueBatchRenameOperation(std::vector<std::pair<std::wstring, std::wstring>> pairs,
                                              bool recordHistory, uint64_t undoToken) {
    pendingPreservePriorFailures_.push_back(false);
    fileOperations_.EnqueueBatchRename(std::move(pairs), recordHistory, undoToken);
}

DWORD WindowShell::ExecuteFileDragOut(const std::vector<std::wstring>& paths, DWORD keyState) {
    if (paths.empty()) return DROPEFFECT_NONE;
    dragDropHandledInWindow_ = false;
    // complete-ole-drag-source-move-effect D1 + FF-P0-03: consume the
    // negotiated drag effect ONLY for external targets. An intra-app
    // drop sets dragDropHandledInWindow_ = true and queues its own
    // transfer; the drag source must NEVER additionally delete the
    // still-unmoved source files!
    const DWORD dragEffect = BeginFileDrag(paths, keyState);
    if (!dragDropHandledInWindow_) {
        auto remainingSources = SourcePathsToDeleteAfterDrag(dragEffect, paths,
            [](const std::wstring& path) {
                return GetFileAttributesW(ExtendedLengthPath(path).c_str()) != INVALID_FILE_ATTRIBUTES;
            });
        if (!remainingSources.empty()) {
            EnqueueFileOperation({FileOperationKind::Delete, std::move(remainingSources), {}, {}, true});
        }
    }
    return dragEffect;
}

bool WindowShell::QueueTransfer(const std::vector<std::wstring>& paths, const std::wstring& destination,
                                FileOperationKind kind) {
    if (paths.empty() || destination.empty()) return false;
    EnqueueFileOperation({kind, paths, destination, {}, true});
    return true;
}

int WindowShell::Scaled(int dipValue) const {
    return static_cast<int>(ffui::UiScaleForWindow(hwnd_, static_cast<float>(dipValue)) + 0.5f);
}

float WindowShell::CurrentDpiScale() const {
    return (std::max)(0.01f, ffui::UiDpiScaleForWindow(hwnd_));
}

LRESULT CALLBACK WindowShell::InlineRenameProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                                UINT_PTR, DWORD_PTR referenceData) {
    auto* shell = reinterpret_cast<WindowShell*>(referenceData);
    if (message == WM_KEYDOWN && shell != nullptr) {
        if (wParam == VK_RETURN) {
            shell->FinishInlineRename(true);
            return 0;
        }
        if (wParam == VK_ESCAPE) {
            shell->FinishInlineRename(false);
            return 0;
        }
    }
    if (message == WM_KILLFOCUS && shell != nullptr && shell->inlineRename_ == hwnd) {
        // Do not steal focus back from the newly focused control/app and do
        // not spawn a modal MessageBox synchronously inside WM_KILLFOCUS.
        shell->FinishInlineRename(true, /*restoreFocus=*/false, /*allowModalError=*/false);
        return 0;
    }
    return DefSubclassProc(hwnd, message, wParam, lParam);
}

void WindowShell::BeginInlineRename(const std::wstring& path) {
    FinishInlineRename(false);
    inlineRenamePath_ = path;
    const auto shellLayout = CurrentShellLayout();
    const float viewportWidth = NavigationViewportWidth();
    const float scale = CurrentDpiScale();
    D2D1_RECT_F editRectDip{};
    int x = 0, y = 0, w = Scaled(205);
    const int editHeight = Scaled(static_cast<int>(ffui::GetUiDensity(ffui::gUiDensityProfile).controlHeight));
    if (columnView_.FocusedItemEditRect(scrollOffset_, viewportWidth, editRectDip)) {
        x = static_cast<int>((shellLayout.contentRect.left + editRectDip.left) * scale + 0.5f);
        y = static_cast<int>((shellLayout.contentRect.top + editRectDip.top) * scale + 0.5f);
        w = (std::max)(Scaled(140), static_cast<int>((editRectDip.right - editRectDip.left) * scale + 0.5f));
    } else {
        const int pane = columnView_.ActivePane();
        const float paneWidth = columnView_.IsDualPane() ? viewportWidth / 2.0f : viewportWidth;
        const float paneX = columnView_.IsDualPane() ? pane * paneWidth : 0.0f;
        const float paneScroll = pane == 0 ? scrollAnim_.Value() : columnView_.ScrollOffset2();
        const float verticalScroll = columnView_.VerticalScrollOffset(pane);
        x = static_cast<int>((shellLayout.contentRect.left + paneX +
                              columnView_.FocusedColumnIndex() * ColumnView::kColumnWidth -
                              paneScroll + 24.0f) * scale + 0.5f);
        const int itemIndex = (std::max)(0, columnView_.FocusedItemIndex());
        y = static_cast<int>((shellLayout.contentRect.top + ColumnView::kBadgeHeight +
                              static_cast<float>(itemIndex) * BrowseRowHeight() - verticalScroll) * scale + 0.5f);
    }
    const std::wstring leafName = std::filesystem::path(path).filename().wstring();
    inlineRename_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", leafName.c_str(),
                                    WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, x, y, w, editHeight, hwnd_,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(7201)), nullptr, nullptr);
    if (inlineRename_ == nullptr) {
        inlineRenamePath_.clear();
        return;
    }
    if (inlineRenameFont_ != nullptr) {
        DeleteObject(inlineRenameFont_);
        inlineRenameFont_ = nullptr;
    }
    inlineRenameFont_ = CreateFontW(-Scaled(static_cast<int>(ffui::UiTypeSize(ffui::UiTypeRole::Body))), 0, 0, 0,
                                    FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                    CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    SendMessageW(inlineRename_, WM_SETFONT,
                 reinterpret_cast<WPARAM>(inlineRenameFont_ != nullptr ? inlineRenameFont_ : GetStockObject(DEFAULT_GUI_FONT)),
                 TRUE);
    ffui::ApplyNativeExplorerTheme(inlineRename_, darkTheme_ && !ffui::UiSystemHighContrast(), ffui::NativeExplorerTheme::Combo);
    SetWindowSubclass(inlineRename_, InlineRenameProc, 1, reinterpret_cast<DWORD_PTR>(this));
    // Select stem only (excluding extension) for files; full name for folders!
    const DWORD attrs = GetFileAttributesW(ExtendedLengthPath(path).c_str());
    const bool isDir = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const size_t dot = isDir ? std::wstring::npos : leafName.find_last_of(L'.');
    const LPARAM selEnd = (dot != std::wstring::npos && dot > 0) ? static_cast<LPARAM>(dot) : static_cast<LPARAM>(-1);
    SendMessageW(inlineRename_, EM_SETSEL, 0, selEnd);
    SetFocus(inlineRename_);
}

void WindowShell::FinishInlineRename(bool commit, bool restoreFocus, bool allowModalError) {
    if (inlineRename_ == nullptr) return;
    const HWND edit = inlineRename_;
    inlineRename_ = nullptr;
    RemoveWindowSubclass(edit, InlineRenameProc, 1);
    std::wstring value(static_cast<size_t>(GetWindowTextLengthW(edit)) + 1, L'\0');
    GetWindowTextW(edit, value.data(), static_cast<int>(value.size()));
    value.resize(wcslen(value.c_str()));
    DestroyWindow(edit);
    if (inlineRenameFont_ != nullptr) {
        DeleteObject(inlineRenameFont_);
        inlineRenameFont_ = nullptr;
    }
    const std::wstring path = std::exchange(inlineRenamePath_, {});
    if (restoreFocus) {
        SetFocus(hwnd_);
    }
    if (!commit || value == std::filesystem::path(path).filename().wstring()) return;
    std::wstring reason;
    const auto sibling = std::filesystem::path(path).parent_path() / value;
    if (!IsValidFileName(value, &reason)) {
        if (allowModalError) {
            MessageBoxW(hwnd_, reason.c_str(), L"Invalid name", MB_OK | MB_ICONWARNING);
            BeginInlineRename(path);
        } else {
            ShowStatusNotice(reason.empty() ? L"Invalid file or folder name; rename cancelled." : reason);
        }
        return;
    }
    const bool caseOnlyRename = _wcsicmp(value.c_str(), std::filesystem::path(path).filename().c_str()) == 0;
    if (!caseOnlyRename && GetFileAttributesW(ExtendedLengthPath(sibling.wstring()).c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (allowModalError) {
            MessageBoxW(hwnd_, L"An item with that name already exists in this folder.", L"Rename", MB_OK | MB_ICONWARNING);
            BeginInlineRename(path);
        } else {
            ShowStatusNotice(L"An item with that name already exists in this folder.");
        }
        return;
    }
    EnqueueFileOperation({FileOperationKind::Rename, {path}, {}, value, true});
}

void WindowShell::CancelFileOperations() {
    if (!fileOperations_.HasOutstandingWork()) return;
    fileOperations_.CancelCurrent();
    // original-vision-journey-recovery 4.7: a terminal event can reach the UI
    // before the worker clears executing_. Request cancellation from live worker
    // state, but never overwrite an already presented terminal caption.
    if (fileOpOutstanding_) SetWindowTextW(hwnd_, L"FastFiles \u2014 cancelling operation\u2026");
}

bool WindowShell::InvokeCommand(const std::wstring& commandId) {
    return InvokeCommandInternal(commandId, CurrentCommandSelection(), {});
}

bool WindowShell::InvokeCommandWithExplicitPaths(const std::wstring& commandId,
                                                 const std::vector<std::wstring>& explicitPaths) {
    return InvokeCommandInternal(commandId, std::nullopt, explicitPaths);
}

bool WindowShell::InvokeCommandInternal(const std::wstring& commandId,
                                        std::optional<std::vector<SelectionItem>> selectionOverride,
                                        const std::vector<std::wstring>& explicitPaths) {
    const size_t workspacePaneCountBefore = navigationWorkspace_.ActivePaneCount();
    const size_t activePaneBefore = navigationWorkspace_.ActivePaneIndex();
    const bool viewDualBefore = columnView_.IsDualPane();
    const auto* descriptor = commandRegistry_.Find(commandId);
    const bool usesSelection = descriptor != nullptr && CommandUsesSelection(*descriptor);
    const std::vector<std::wstring> paths = !usesSelection
        ? std::vector<std::wstring>{}
        : (selectionOverride ? SelectionPaths(*selectionOverride) : explicitPaths);
    const bool browseWorkspace = !storageAnalysis_.Visible() && !searchPanel_.Visible();
    // Alternate-workspace rows may have become stale since rendering. Never
    // recover by borrowing a selection from the hidden browsing surface.
    const std::optional<std::vector<SelectionItem>> liveSelection = !usesSelection
        ? std::optional<std::vector<SelectionItem>>{std::vector<SelectionItem>{}}
        : ((browseWorkspace && selectionOverride) ? selectionOverride : ResolveExistingSelection(paths));
    if (!liveSelection) {
        ShowStatusNotice(L"The selected item is no longer available. Refresh its location and try again.");
        return false;
    }
    const CommandContext context{ClassifySelection(*liveSelection),
        !clipboardPaths_.empty() || HasFilesOnClipboard(hwnd_), browseWorkspace,
        fileOperations_.HasOutstandingWork()};
    const bool accepted = commandRegistry_.Invoke(commandId, context, paths);
    AppendUiCommandDiagnostic(commandId, accepted, workspacePaneCountBefore,
                              navigationWorkspace_.ActivePaneCount(), activePaneBefore,
                              navigationWorkspace_.ActivePaneIndex(), viewDualBefore,
                              columnView_.IsDualPane());
    if (!accepted) {
        const std::wstring reason = (descriptor && !descriptor->disabledReason.empty())
            ? descriptor->disabledReason : L"That command is not available for the current selection.";
        ShowStatusNotice(reason);
        return false;
    }
    return true;
}

bool WindowShell::DispatchShortcut(const MSG& message, ShortcutScope scope, bool nativeEditFocused) {
    if (message.message != WM_KEYDOWN && message.message != WM_SYSKEYDOWN) return false;
    if (!IsShortcutDispatchAllowed(scope, nativeEditFocused)) return false;
    uint8_t modifiers = ModifierNone;
    if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) modifiers |= ModifierControl;
    if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) modifiers |= ModifierShift;
    if ((GetKeyState(VK_MENU) & 0x8000) != 0) modifiers |= ModifierAlt;
    const ShortcutBinding* binding = shortcuts_.FindByChord({static_cast<uint16_t>(message.wParam), modifiers}, scope);
    return binding != nullptr && InvokeCommand(binding->commandId);
}

void WindowShell::ShowContextMenu(POINT screenPoint) {
    const auto expectedTargets = SelectionPaths(CurrentCommandSelection());
    const bool expectedStorage = storageAnalysis_.Visible();
    const bool expectedSearch = searchPanel_.Visible();

    // Shift+RightClick opens the real native Windows Shell context menu directly!
    if ((GetKeyState(VK_SHIFT) & 0x8000) != 0 && !expectedTargets.empty()) {
        if (ShowNativeShellContextMenu(hwnd_, expectedTargets, screenPoint)) {
            columnView_.RefreshActiveColumn();
            return;
        }
    }

    // Home item right-click context menu.
    if (!expectedStorage && !expectedSearch && columnView_.IsPaneHome(columnView_.ActivePane())) {
        POINT clientPt = screenPoint;
        ScreenToClient(hwnd_, &clientPt);
        const auto shellLayout = CurrentShellLayout();
        const float scale = CurrentDpiScale();
        D2D1_POINT_2F dipPt = D2D1::Point2F(
            static_cast<float>(clientPt.x) / scale - shellLayout.contentRect.left,
            static_cast<float>(clientPt.y) / scale - shellLayout.contentRect.top);
        if (const auto hit = columnView_.HitTestHomeItem(dipPt, shellLayout.details.availableColumnWidthDip)) {
            ShowHomeContextMenu(*hit, screenPoint);
        }
        return;
    }

    const CommandContext context = CurrentCommandContext();
    std::vector<const CommandDescriptor*> commands;
    for (const auto* command : commandRegistry_.Query(context)) {
        if (command->category != L"File" && command->category != L"Item") continue;
        if (command->commandId == L"file.cancel-operations" && !context.fileOperationsOutstanding) continue;
        if (command->commandId == L"file.extract-here" &&
            (expectedTargets.size() != 1 || !IsSupportedArchivePath(expectedTargets.front()))) continue;
        commands.push_back(command);
    }
    if (commands.empty()) return;
    HMENU menu = CreatePopupMenu();
    if (menu == nullptr) return;
    std::vector<std::wstring> commandIds;
    std::wstring previousCategory;
    for (const auto* command : commands) {
        if (!previousCategory.empty() && previousCategory != command->category) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        const bool enabled = CommandEnabled(*command, context);
        const UINT id = kContextCommandBase + static_cast<UINT>(commandIds.size());
        std::wstring label = command->displayName;
        if (const ShortcutBinding* binding = shortcuts_.FindByCommand(command->commandId)) {
            label += L"\t" + FormatKeyChord(binding->chord);
        }
        AppendMenuW(menu, MF_STRING | (enabled ? MF_ENABLED : MF_GRAYED), id, label.c_str());
        commandIds.push_back(command->commandId);
        previousCategory = command->category;
    }
    if (!expectedTargets.empty()) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING | MF_ENABLED, kMenuMoreWindowsOptions, L"More Windows Options\u2026");
    }
    if (!lastOperationFailures_.empty()) {
        if (!commandIds.empty()) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING | MF_ENABLED, kMenuOperationDetails, L"Last operation errors\u2026");
    }
    const UINT selected = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                           screenPoint.x, screenPoint.y, hwnd_, nullptr);
    DestroyMenu(menu);
    if (selected == kMenuMoreWindowsOptions) {
        if (ShowNativeShellContextMenu(hwnd_, expectedTargets, screenPoint)) {
            columnView_.RefreshActiveColumn();
        }
        return;
    }
    if (selected == kMenuOperationDetails) {
        SendMessageW(hwnd_, WM_COMMAND, MAKEWPARAM(kMenuOperationDetails, 0), 0);
        return;
    }
    if (selected >= kContextCommandBase && selected < kContextCommandBase + commandIds.size()) {
        const auto& id = commandIds[selected - kContextCommandBase];
        const auto* command = commandRegistry_.Find(id);
        if (command != nullptr && CommandUsesSelection(*command) &&
            (expectedStorage != storageAnalysis_.Visible() || expectedSearch != searchPanel_.Visible() ||
             expectedTargets != SelectionPaths(CurrentCommandSelection()))) {
            ShowStatusNotice(L"The selection changed. Select the item again to run that command.");
            return;
        }
        InvokeCommand(id);
    }
}

LRESULT CALLBACK WindowShell::WndProcThunk(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    WindowShell* self = nullptr;
    if (message == WM_NCCREATE) {
        auto* createStruct = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<WindowShell*>(createStruct->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<WindowShell*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self != nullptr) {
        return self->HandleMessage(hwnd, message, wParam, lParam);
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

bool WindowShell::Initialize(HINSTANCE instance, int showCommand) {
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    // Request the native double-click message sequence so a file's ordinary
    // file-manager gesture (select, then double-click to open) is distinct
    // from the single-click folder activation used by Column View.
    windowClass.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    windowClass.lpfnWndProc = &WindowShell::WndProcThunk;
    windowClass.hInstance = instance;
    constexpr int kAppIconResourceId = 101;
    windowClass.hIcon = static_cast<HICON>(LoadImageW(
        instance, MAKEINTRESOURCEW(kAppIconResourceId), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR | LR_SHARED));
    windowClass.hIconSm = static_cast<HICON>(LoadImageW(
        instance, MAKEINTRESOURCEW(kAppIconResourceId), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR | LR_SHARED));
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hbrBackground = nullptr; // Direct2D owns painting
    windowClass.lpszClassName = kWindowClassName;
    if (RegisterClassExW(&windowClass) == 0) {
        return false;
    }

    settings_ = ffprotocol::LoadSettings();
    galleryMode_ = ffui::IsGalleryAllowed();
    const wchar_t* windowTitle = galleryMode_ ? L"FastFiles \u2014 Gallery (debug)" : L"FastFiles";
    // Restore persisted window geometry if valid and visible on a current monitor.
    int initX = CW_USEDEFAULT, initY = CW_USEDEFAULT, initW = 1240, initH = 780;
    bool startMaximized = false;
    if (settings_.restorePreviousSession) {
        const auto& st = navigationWorkspace_.State();
        if (st.windowWidth >= 560 && st.windowHeight >= 400) {
            RECT proposed{st.windowLeft, st.windowTop, st.windowLeft + st.windowWidth, st.windowTop + st.windowHeight};
            HMONITOR mon = MonitorFromRect(&proposed, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (mon && GetMonitorInfoW(mon, &mi)) {
                initW = (std::min)(st.windowWidth, static_cast<int>(mi.rcWork.right - mi.rcWork.left));
                initH = (std::min)(st.windowHeight, static_cast<int>(mi.rcWork.bottom - mi.rcWork.top));
                initX = std::clamp(st.windowLeft, static_cast<int>(mi.rcWork.left),
                                   (std::max)(static_cast<int>(mi.rcWork.left), static_cast<int>(mi.rcWork.right) - initW));
                initY = std::clamp(st.windowTop, static_cast<int>(mi.rcWork.top),
                                   (std::max)(static_cast<int>(mi.rcWork.top), static_cast<int>(mi.rcWork.bottom) - initH));
                startMaximized = st.windowMaximized;
            }
        }
    }
    hwnd_ = CreateWindowExW(
        0, kWindowClassName, windowTitle, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        initX, initY, initW, initH,
        nullptr, nullptr, instance, this);
    if (hwnd_ == nullptr) {
        return false;
    }

    // final-product-completion-and-production-readiness: no native menubar.
    // Settings, diagnostics, and last-operation errors live in the Settings
    // dialog, command palette, and chrome gear — native menus stayed
    // system-light on dark D2D chrome.
    if (!renderer_.Initialize(hwnd_)) {
        return false;
    }
    // Restore persisted multi-tab session when restorePreviousSession is enabled.
    const bool restoredMultiTabs = settings_.restorePreviousSession && navigationWorkspace_.RestoreOpenTabsFromState();
    const auto& initCtx = navigationWorkspace_.ActiveContext();
    const NavigationLocation initialLocation = restoredMultiTabs
        ? (initCtx.isHomeLocation ? NavigationLocation::Home() : NavigationLocation::FromPath(initCtx.currentPath))
        : ResolveInitialNavigationLocation(settings_.restorePreviousSession, navigationWorkspace_.State(), settings_.startupLocation);
    if (!restoredMultiTabs && !initialLocation.IsHome() && !initialLocation.path.empty() &&
        initialLocation.path != navigationWorkspace_.ActiveContext().currentPath) {
        navigationWorkspace_.Navigate(initialLocation.path);
    }
    ApplyTheme();
    columnView_.Initialize(&engineClient_);
    ApplyBrowseSettings();
    columnView_.SetNavigateFolderCallback([this](const std::wstring& path) {
        if (!path.empty()) NavigateWorkspace(path);
    });
    // semantic-uia-core-surfaces 2.5: pane-0 horizontal scrolling from the UIA
    // Scroll pattern drives the same animated offset Shift+wheel uses.
    columnView_.SetUiaHorizontalScrollWriter([this](float offset) {
        const uint64_t now = GetTickCount64();
        scrollAnim_.Snap(scrollAnim_.Value());
        scrollAnim_.AnimateTo(offset, kUiAnimationDefaultMs, now);
        HandleAnimationTimer(true);
        RequestRepaint();
    });
    // selection-model-interactions click fix: pane-1 UIA Scroll-pattern writes
    // mutate ColumnView state directly (no animation bridge), so ColumnView
    // needs this repaint bridge to keep the painted frame, the pushed UIA
    // geometry, and the hit-test offsets in the same generation.
    columnView_.SetRepaintCallback([this] { RequestRepaint(); });
    columnView_.SetPendingInlineRenameCallback([this](const std::wstring& path) {
        if (!searchPanel_.Visible() && !storageAnalysis_.Visible()) {
            BeginInlineRename(path);
        }
    });
    // The icon cache posts WM_APP_ICON_READY to hwnd_ when a type icon resolves;
    // the shell repaints on that message. The column view draws the cached
    // bitmap (16 DIP) with a themed glyph placeholder until it arrives.
    iconCache_ = std::make_unique<ffui::IconCache>(hwnd_);
    columnView_.SetIconCache(iconCache_.get());
    thumbnailCache_ = std::make_unique<ffui::ThumbnailCache>(hwnd_);
    columnView_.SetThumbnailCache(thumbnailCache_.get());
    if (!navigationChrome_.Initialize(hwnd_, &navigationWorkspace_, [this](const ffui::NavigationLocation& location, bool restoreTabState) {
            // quick-access-home 5.2: restoreTabState restores a target tab's
            // saved view (Home-safe); otherwise route through the single
            // Home-aware navigation entry.
            if (restoreTabState) {
                RestoreActiveTabViewState();
                SyncWorkspaceChrome();
                RefreshHomeData();
            } else {
                NavigateToLocation(location);
            }
            RefreshSelectionPresentation();
            RequestRepaint();
        }, [this] { SaveActiveTabViewState(); },
        [this](const std::wstring& commandId) { InvokeCommand(commandId); })) return false;
    if (!navigationSidebar_.Initialize(hwnd_, &navigationWorkspace_, [this](const NavigationSidebar::NavigationTarget& target) {
            if (target.isSearch) {
                OpenSearchWorkspace();
                return;
            }
            if (target.isStorage) {
                OpenStorageWorkspace();
                return;
            }
            // quick-access-home 5.1: a Home target routes to Home navigation
            // (or a fresh Home tab on middle-click) before any filesystem
            // handling -- its path is empty and must not reach ShowUnavailableLocation.
            if (target.isHome) {
                if (target.openInNewTab) {
                    SaveActiveTabViewState();
                    navigationWorkspace_.OpenTab(); // Home default
                    RestoreActiveTabViewState();
                } else {
                    NavigateToLocation(NavigationLocation::Home());
                }
                RefreshSelectionPresentation();
                SyncWorkspaceChrome();
                RefreshHomeData();
                RequestRepaint();
                return;
            }
            HideToolWorkspaces();
            if (target.path.empty()) {
                columnView_.ShowUnavailableLocation(target.displayName);
                RefreshSelectionPresentation();
                RequestRepaint();
                return;
            }
            if (target.openInNewTab) {
                SaveActiveTabViewState();
                navigationWorkspace_.OpenTab(target.path);
                RestoreActiveTabViewState();
                RefreshSelectionPresentation();
                SyncWorkspaceChrome();
                RequestRepaint();
            } else {
                // Route filesystem targets through NavigateToLocation so Home
                // mode exits cleanly and breadcrumbs/sidebar/history stay synced.
                NavigateToLocation(NavigationLocation::FromPath(target.path));
            }
        })) return false;
    navigationSidebar_.SetLayoutChangedCallback([this] {
        if (!updatingResponsiveSidebar_ && sidebarAutoCollapsed_ && !navigationSidebar_.IsCollapsed()) {
            sidebarAutoCollapsed_ = false;
        }
        const auto shellLayout = CurrentShellLayout();
        searchPanel_.Reposition(shellLayout.contentRect);
        storageAnalysis_.Reposition(shellLayout.contentRect);
        commandPalette_.Reposition();
        RequestRepaint();
    });
    // quick-access-home 5.5: sidebar bookmark edits (context-menu rename/remove/
    // reorder) change Home's Pinned section; refresh the Home surface.
    navigationSidebar_.SetBookmarksChangedCallback([this] { RefreshHomeData(); });
    navigationSidebar_.SetActionCallback([this](const std::wstring& action, const std::wstring& path) {
        if (path.empty()) return;
        if (action == L"analyze") {
            searchPanel_.Hide();
            storageAnalysis_.ShowAndFocus(path, engineActive_, CurrentShellLayout().contentRect);
            SyncWorkspaceChrome();
            RequestRepaint();
        } else if (action == L"copy-path") {
            CopyPathsToClipboard(hwnd_, {path});
            ShowStatusNotice(L"Copied path to clipboard.");
        } else if (action == L"terminal") {
            LaunchTerminalHere(hwnd_, path, settings_.preferredTerminal);
        }
    });
    // quick-access-home 5.4: route Home item activation from ColumnView. Folder
    // -> navigate (new tab when flagged); Search -> open search and run the
    // query; QuickAction -> the named command; the two Clear* kinds empty the
    // corresponding history.
    columnView_.SetHomeActivateCallback([this](const HomeActivation& activation) {
        switch (activation.kind) {
            case HomeActionKind::Folder:
                // quick-access-home hardening (HOME-POST-02): defensive shell
                // boundary -- a missing folder destination must NEVER collapse
                // into the "This PC" root (which is only reachable through an
                // explicit This PC action). ColumnView already refuses to emit
                // empty Folder activations; this guards any other producer.
                if (activation.value.empty()) return;
                if (activation.openInNewTab) {
                    SaveActiveTabViewState();
                    navigationWorkspace_.OpenTab(activation.value);
                    RestoreActiveTabViewState();
                    RefreshSelectionPresentation();
                    navigationChrome_.Refresh();
                    navigationSidebar_.Refresh();
                    RefreshHomeData();
                    RequestRepaint();
                } else {
                    NavigateToLocation(NavigationLocation::FromPath(activation.value));
                }
                break;
            case HomeActionKind::Search:
                if (activation.openInNewTab) {
                    SaveActiveTabViewState();
                    navigationWorkspace_.OpenTab(); // Home default
                    RestoreActiveTabViewState();
                }
                // Scope stays the user's persisted default (SetDefaultScope at
                // init); from Home there is no folder context to fabricate, so
                // ShowAndFocus passes an empty path and the existing selection
                // governs the scope.
                storageAnalysis_.Hide();
                searchPanel_.ShowAndFocus(L"", engineActive_, CurrentShellLayout().contentRect);
                searchPanel_.SetQueryAndDispatch(activation.value);
                navigationChrome_.SetSearchActive(true);
                SyncWorkspaceChrome();
                RefreshSelectionPresentation();
                navigationChrome_.Refresh();
                navigationSidebar_.Refresh();
                RefreshHomeData();
                RequestRepaint();
                break;
            case HomeActionKind::QuickAction:
                InvokeCommand(activation.value);
                break;
            case HomeActionKind::ClearRecentFolders:
                navigationWorkspace_.ClearRecentFolders();
                // quick-access-home hardening: the spec's explicit Clear action
                // persists immediately (safe atomic flush). Normal navigation
                // recording still rides the 500 ms debounced writer.
                navigationWorkspace_.FlushState();
                RefreshHomeData();
                break;
            case HomeActionKind::ClearRecentSearches:
                searchPanel_.ClearHistory();
                RefreshHomeData();
                break;
        }
    });
    const auto preReleaseState = GetOrCreatePreReleaseState(this);
    fileOperations_.SetPreMutationHook([this, preReleaseState](const std::vector<std::wstring>& paths) {
        if (paths.empty() || preReleaseState->shuttingDown.load(std::memory_order_acquire)) {
            return;
        }
        previewController_.CancelAndWaitForPaths(paths, 1000);
        if (thumbnailCache_) {
            thumbnailCache_->ReleaseMatchingPaths(paths, 1000);
        }
        if (!preReleaseState->shuttingDown.load(std::memory_order_acquire) &&
            !preReleaseState->uiWindowClosing.load(std::memory_order_acquire)) {
            const HWND target = hwnd_.load(std::memory_order_acquire);
            if (target != nullptr) {
                uintptr_t token = 0;
                {
                    std::lock_guard<std::mutex> lock(preReleaseState->mutex);
                    while (preReleaseState->pendingQuickLook.size() >= 64) {
                        preReleaseState->pendingQuickLook.erase(preReleaseState->pendingQuickLook.begin());
                    }
                    token = preReleaseState->nextToken++;
                    preReleaseState->pendingQuickLook.emplace(token, paths);
                }
                DWORD_PTR smtoResult = 0;
                if (SendMessageTimeoutW(target, WM_APP_PRERELEASE_QUICKLOOK, 0,
                                        static_cast<LPARAM>(token),
                                        SMTO_ABORTIFHUNG, 500, &smtoResult) == 0 &&
                    GetLastError() != ERROR_TIMEOUT) {
                    std::lock_guard<std::mutex> lock(preReleaseState->mutex);
                    preReleaseState->pendingQuickLook.erase(token);
                }
            }
        }
        if (!preReleaseState->shuttingDown.load(std::memory_order_acquire)) {
            engineClient_.ReleaseDirectoryWatches(paths, 1000);
        }
    });
    if (!fileOperations_.Start(hwnd_)) return false;
    if (!InitializeCommands()) return false;
    if (!storageAnalysis_.Initialize(hwnd_, &engineClient_,
        [this](const std::wstring& path, bool isDirectory) {
            if (!path.empty()) {
                if (!isDirectory) {
                    // semantic-treemap-uia 29.x: a file tile activation opens
                    // the standard Column View at the file's CONTAINING
                    // FOLDER with the file selected (canonical
                    // storage-drilldown-and-treemap contract). The old
                    // OpenWithDefaultApplication behavior launched the file,
                    // contradicting the spec's navigate/select semantics.
                    const std::filesystem::path selected(path);
                    storageAnalysis_.Hide();
                    NavigateWorkspace(selected.parent_path().wstring(),
                                      selected.filename().wstring());
                    return;
                }
                navigationWorkspace_.Navigate(path);
                columnView_.SetPaneHome(static_cast<int>(navigationWorkspace_.ActivePaneIndex()), false);
                columnView_.NavigateToPath(path);
                EnsureColumnVisible(columnView_.FocusedColumnIndex(), NavigationViewportWidth());
                RefreshSelectionPresentation();
                navigationChrome_.Refresh();
                navigationSidebar_.Refresh();
                RefreshHomeData(); // quick-access-home 5.5: navigation records recents
                RequestRepaint();
            }
        },
        [this]() {
            HideToolWorkspaces();
            RequestRepaint();
        },
        [this](const std::wstring& commandId, const std::vector<std::wstring>& paths) {
            if (!storageAnalysis_.IsExpectedContextAction(commandId, paths)) return;
            InvokeCommandWithExplicitPaths(commandId, paths);
        })) return false;
    // semantic-treemap-uia 10.x: attach the Storage Analysis treemap surface
    // to the Column View fragment root so the UIA tree describes the treemap
    // while it is the visible workspace.
    columnView_.SetUiaTreemapSurface(&storageAnalysis_);
    storageAnalysis_.SetCategories(settings_.storageCategories);
    if (!settingsDialog_.Initialize(hwnd_, &settings_, &commandRegistry_, &shortcuts_, &navigationWorkspace_,
        [this]() {
            ffui::gUiDensityProfile = settings_.density == ffprotocol::DensityPreference::Comfortable
                ? ffui::UiDensityProfile::Comfortable
                : ffui::UiDensityProfile::Compact;
            SaveAndNotifySettings();
            ApplyBrowseSettings();
            searchPanel_.SetDefaultScope(settings_.defaultSearchScope);
            searchPanel_.SetRetainHistory(settings_.retainSearchHistory);
            ApplyTheme();
            RefreshSelectionPresentation();
            navigationChrome_.Refresh();
            navigationSidebar_.Refresh();
            RequestRepaint();
        })) return false;
    settingsDialog_.SetEngineClient(&engineClient_);
    IDropTarget* dropTarget = nullptr;
    if (FAILED(CreateFileDropTarget(
            [this](POINTL point) -> std::wstring {
                if (storageAnalysis_.Visible() || searchPanel_.Visible()) {
                    return {};
                }
                const auto shellLayout = CurrentShellLayout();
                const float scale = CurrentDpiScale();
                POINT clientOrigin{};
                ClientToScreen(hwnd_, &clientOrigin);
                const float clientX = DropPointClientXDip(point, clientOrigin, scale, shellLayout.contentRect.left);
                const float clientY = static_cast<float>(point.y - clientOrigin.y) / scale - shellLayout.contentRect.top;
                const float viewportWidth = shellLayout.details.availableColumnWidthDip;
                const float viewportHeight = shellLayout.details.viewportHeightDip;
                if (clientX < 0.0f || clientX >= viewportWidth || clientY < 0.0f || clientY >= viewportHeight) {
                    return {};
                }
                // Subfolder drop targeting: if hovering directly over a folder row, drop into that folder!
                const std::wstring hoveredFolder = columnView_.FolderPathAtPoint(
                    D2D1::Point2F(clientX, clientY), scrollOffset_, viewportWidth);
                if (!hoveredFolder.empty()) {
                    return hoveredFolder;
                }
                if (!columnView_.IsDualPane()) {
                    return columnView_.ActivePanePath();
                }
                return columnView_.PanePath(PaneIndexForDropPoint(clientX, viewportWidth));
            },
            [this](std::vector<std::wstring> paths, DWORD effect, std::wstring destination) {
                // stabilize-live-uia-e2e: destination comes from the drop
                // point (the pane the user dropped on), NOT from the active
                // pane: the drag's own mouse-down activated the source pane.
                if (destination.empty()) return;
                // complete-ole-drag-source-move-effect: an intra-app drop queues
                // its own transfer here; the drag source must not additionally
                // treat the returned MOVE as an external copy-then-delete.
                dragDropHandledInWindow_ = true;
                if (effect == DROPEFFECT_LINK) {
                    FileOperationRequest request{};
                    request.kind = FileOperationKind::Link;
                    request.sources = std::move(paths);
                    request.destination = destination;
                    // complete-ole-drag-source-move-effect D3: reserve planned
                    // destinations within the batch so two same-basename sources
                    // get distinct .lnk names instead of one overwriting the other.
                    const auto exists = [](const std::wstring& path) { return GetFileAttributesW(ExtendedLengthPath(path).c_str()) != INVALID_FILE_ATTRIBUTES; };
                    request.transferPlan = BuildLinkPlan(request.sources, destination, exists);
                    EnqueueFileOperation(std::move(request));
                } else {
                    QueueTransfer(paths, destination, effect == DROPEFFECT_MOVE ? FileOperationKind::Move : FileOperationKind::Copy);
                }
            // ui-v3 drag/drop: presentation-only feedback — the shell paints
            // destination emphasis while the drag is over the workspace and
            // clears it on leave/drop. No operation decisions flow through it.
            },
            [this](bool active, POINTL point, DWORD effect) { SetDropFeedback(active, point, effect); },
            &dropTarget)) || FAILED(RegisterDragDrop(hwnd_, dropTarget))) {
        if (dropTarget != nullptr) dropTarget->Release();
        return false;
    }
    dropTarget_.Attach(dropTarget);

    engineClient_.Start(
        [this](uint64_t generation) {
            // ReaderLoop must stay dedicated to draining the pipe. Snapshot
            // parsing and owner-window/ListView work can be expensive and
            // must run on the UI thread; doing it inline here can fill the
            // synchronous pipe and prevent the next directory request from
            // ever reaching UiServer.
            uint64_t pending = pendingSnapshotGeneration_.load();
            while (generation > pending &&
                   !pendingSnapshotGeneration_.compare_exchange_weak(pending, generation)) {
            }
            if (!snapshotRefreshPosted_.exchange(true)) {
                const HWND target = hwnd_.load();
                if (target != nullptr) PostMessageW(target, WM_APP_SNAPSHOT_UPDATED, 0, 0);
            }
        },
        [this](EngineConnectionState state, bool privilegedPathActive) {
            columnView_.SetEngineStatus(state, privilegedPathActive);
            const HWND target = hwnd_.load();
            if (target != nullptr) PostMessageW(target, WM_APP_ENGINE_STATUS, static_cast<WPARAM>(state), privilegedPathActive ? 1 : 0);
        },
        [this](const std::wstring& path, ffprotocol::DirectoryErrorReason reason) {
            columnView_.OnDirectoryError(path, reason);
            const HWND target = hwnd_.load();
            if (target != nullptr) PostMessageW(target, WM_APP_REPAINT, 0, 0);
        });

    // overnight-recovery-campaign: EngineClient drops directory requests until
    // Start publishes its running state. Restore the initial path only after
    // Start so a cold launch cannot strand every restored column on
    // "Refreshing…" until the user touches the address bar.
    if (initialLocation.IsHome()) {
        // original-vision-journey-recovery: resolving a typed Home location
        // must also restore its real pane/model/chrome presentation.
        NavigateToLocation(initialLocation);
    } else if (!initialLocation.path.empty()) {
        columnView_.NavigateToPath(initialLocation.path);
        // ui-overhaul phase 3: a deep startup location must reveal its leaf
        // column immediately, exactly like an address/sidebar navigation. The
        // window already owns its initial client size here, so the reveal uses
        // the real viewport instead of leaving the user stranded at the root
        // whenever the path chain is wider than the workspace.
        EnsureColumnVisible(columnView_.FocusedColumnIndex(), NavigationViewportWidth());
    }

    // recovery-degraded-browsing 3.2: the status chip's retry affordance for
    // the Engine unavailable state.
    columnView_.SetRetryEngineCallback([this] { engineClient_.RetryConnect(); });

    // selection-input-hardening: Enter over a focused non-directory opens the
    // item through the same command seam as double-click (ColumnView consumes
    // VK_RETURN before shortcut dispatch, so the shell must supply the open
    // action explicitly).
    columnView_.SetOpenFocusedItemCallback([this] {
        if (ShouldOpenSelectionOnDoubleClick(columnView_.ActiveSelectionItems())) {
            InvokeCommand(L"item.open");
        }
    });

    uiaReady_ = true;
    RefreshDriveMetadataAsync();
    SyncWorkspaceChrome();
    ShowWindow(hwnd_, startMaximized ? SW_SHOWMAXIMIZED : showCommand);
    {
        RECT initClient{};
        GetClientRect(hwnd_, &initClient);
        const float initWidthDip = static_cast<float>((std::max)(0L, initClient.right - initClient.left)) / CurrentDpiScale();
        UpdateResponsiveSidebar(initWidthDip);
    }
    UpdateWindow(hwnd_);
    SetTimer(hwnd_, kWorkspaceSaveTimer, 500, nullptr);
    return true;
}

int WindowShell::RunMessageLoop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (quickLook_.IsOpen() && msg.hwnd == quickLook_.Hwnd()) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            continue;
        }
        if (commandPalette_.HandleMessage(msg)) continue;
        if (settingsDialog_.HandleMessage(msg)) continue;
        const bool modalOpen = commandPalette_.Visible() || settingsDialog_.Visible();
        if (!modalOpen) {
            const HWND focused = GetFocus();
            const bool nativeEditFocused = IsNativeTextInput(focused) || IsNativeTextInput(msg.hwnd) ||
                (inlineRename_ != nullptr && (focused == inlineRename_ || msg.hwnd == inlineRename_));
            // Global shortcuts are checked before child-control routing. A
            // successful dispatch consumes this message exactly once, so it can
            // never fall through to a second command or the native edit.
            if (DispatchShortcut(msg, ShortcutScope::Global, nativeEditFocused)) continue;
            // Additional standard Windows File Manager / browser keyboard shortcuts.
            if (msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN) {
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
                const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                if ((alt && !ctrl && msg.wParam == 'D') || (!ctrl && !alt && !shift && msg.wParam == VK_F4 && !nativeEditFocused)) {
                    navigationChrome_.FocusAddressBar();
                    continue;
                }
                if (alt && !ctrl && !shift && msg.wParam == VK_UP && !nativeEditFocused) {
                    InvokeCommand(L"navigation.up");
                    continue;
                }
                if (ctrl && !alt && !shift && msg.wParam >= '1' && msg.wParam <= '9') {
                    const size_t idx = (msg.wParam == '9')
                        ? (navigationWorkspace_.TabCount() > 0 ? navigationWorkspace_.TabCount() - 1 : 0)
                        : static_cast<size_t>(msg.wParam - '1');
                    if (idx < navigationWorkspace_.TabCount() && idx != navigationWorkspace_.ActiveTabIndex()) {
                        SaveActiveTabViewState();
                        if (navigationWorkspace_.SwitchTab(idx)) {
                            RestoreActiveTabViewState();
                            RefreshSelectionPresentation();
                            SyncWorkspaceChrome();
                            RefreshHomeData();
                            RequestRepaint();
                        }
                    }
                    continue;
                }
                if (ctrl && !alt && !shift && (msg.wParam == VK_PRIOR || msg.wParam == VK_NEXT)) {
                    InvokeCommand(msg.wParam == VK_NEXT ? L"navigation.next-tab" : L"navigation.previous-tab");
                    continue;
                }
            }
            // Escape closes the search panel even while keyboard focus sits in the
            // query box or the result list (native child controls would otherwise
            // swallow the key before the main window's WM_KEYDOWN sees it). The
            // command palette and settings dialog above keep precedence.
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE && searchPanel_.Visible()) {
                HideToolWorkspaces();
                RequestRepaint();
                continue;
            }
            // original-vision-journey-recovery 4.6: native child controls do not
            // bubble WM_KEYDOWN to the shell. Preserve modal/search/edit Escape
            // ownership, then route a running operation's cancellation through the
            // same shell handler even when a navigation/preview child has focus.
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE &&
                fileOperations_.HasOutstandingWork() && !nativeEditFocused &&
                msg.hwnd != hwnd_ && IsChild(hwnd_, msg.hwnd)) {
                SendMessageW(hwnd_, WM_KEYDOWN, msg.wParam, msg.lParam);
                continue;
            }
            if (DispatchShortcut(msg, ShortcutScope::ActiveView, nativeEditFocused)) continue;
            // scan-generation-integrity-and-residual-certification-closure 6.4:
            // the shell is not a dialog and its message loop does not call
            // IsDialogMessage, so forward Tab focus movement to native chrome.
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_TAB && !nativeEditFocused &&
                navigationChrome_.HandleTabNavigation((GetKeyState(VK_SHIFT) & 0x8000) != 0)) {
                continue;
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    AppendShutdownPhase(L"message-loop-exit", L"observed");
    navigationWorkspace_.FlushState();
    fileOperations_.Stop();
    AppendShutdownPhase(L"engine-client-stop", L"begin");
    engineClient_.Stop();
    AppendShutdownPhase(L"engine-client-stop", L"end");
    return static_cast<int>(msg.wParam);
}

void WindowShell::RequestRepaint() {
    const HWND target = hwnd_.load();
    if (target != nullptr) InvalidateRect(target, nullptr, FALSE);
}

bool WindowShell::IsSystemDark() const {
    DWORD value = 1, size = sizeof(value);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size);
    return value == 0;
}

void WindowShell::ApplyTheme() {
    const bool prevDark = darkTheme_;
    const bool prevHighContrast = lastHighContrast_;
    const bool highContrast = ffui::UiSystemHighContrast();
    const bool dark = settings_.theme == ffprotocol::ThemePreference::Dark ||
        (settings_.theme == ffprotocol::ThemePreference::FollowSystem && IsSystemDark());
    ffui::gUiDarkTheme = dark;
    darkTheme_ = dark;
    lastHighContrast_ = highContrast;
    ffui::gUiDensityProfile = settings_.density == ffprotocol::DensityPreference::Comfortable
        ? ffui::UiDensityProfile::Comfortable
        : ffui::UiDensityProfile::Compact;
    // Theme and device-loss both invalidate device-dependent resources; the
    // MarkDeviceDirty fan-out marks every surface dirty so each recreates its
    // brushes/text-formats lazily in its own paint path. settings-and-appearance
    // 6.2 posture: the transition is non-blocking -- ApplyTheme never waits,
    // input stays responsive throughout; the chrome cross-fade below is the only
    // animation and it is gated on the Windows "Show animations" setting.
    ffui::EnableNativeDarkPopupMenus(dark && !highContrast);
    ffui::ApplyImmersiveDarkTitleBar(hwnd_, dark && !highContrast);
    quickLook_.ApplyTheme(dark);
    if (inlineRename_ != nullptr) {
        ffui::ApplyNativeExplorerTheme(inlineRename_, dark && !highContrast, ffui::NativeExplorerTheme::Combo);
        InvalidateRect(inlineRename_, nullptr, TRUE);
    }
    const ffui::UiTheme currentTheme = ffui::GetUiTheme(dark);
    const COLORREF desiredBgColor = highContrast ? GetSysColor(COLOR_WINDOW) : ffui::ToColorRef(currentTheme.background);
    if (windowBgBrush_ == nullptr || windowBgBrushColor_ != desiredBgColor) {
        if (windowBgBrush_ != nullptr) {
            DeleteObject(windowBgBrush_);
        }
        windowBgBrush_ = CreateSolidBrush(desiredBgColor);
        windowBgBrushColor_ = desiredBgColor;
    }
    const COLORREF desiredEditColor = highContrast ? GetSysColor(COLOR_WINDOW) : ffui::ToColorRef(currentTheme.surfaceElevated);
    if (inlineRenameBgBrush_ == nullptr || inlineRenameBgBrushColor_ != desiredEditColor) {
        if (inlineRenameBgBrush_ != nullptr) {
            DeleteObject(inlineRenameBgBrush_);
        }
        inlineRenameBgBrush_ = CreateSolidBrush(desiredEditColor);
        inlineRenameBgBrushColor_ = desiredEditColor;
    }
    MarkDeviceDirty();
    // Win11 Mica backdrop; attribute id is ignored on Windows 10.
    if (!highContrast) {
        if (HMODULE dwmapi = GetModuleHandleW(L"dwmapi.dll")) {
            using DwmSetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
            auto dwmSetAttribute = reinterpret_cast<DwmSetWindowAttributeFn>(GetProcAddress(dwmapi, "DwmSetWindowAttribute"));
            if (dwmSetAttribute) {
                const DWORD backdropType = 2; // DWMWA_SYSTEMBACKDROP_TYPE_MICA
                dwmSetAttribute(hwnd_, 38, &backdropType, sizeof(backdropType));
            }
        }
    }
    // Cross-fade the pre-change frame out over the newly themed scene (~150 ms).
    // Skipped entirely when system animations are off or before the first frame
    // exists (first launch paints the theme directly instead of fading from a
    // blank canvas). ApplyTheme never blocks; the animation timer drives the
    // repaints and stops itself once the fade completes.
    if ((dark != prevDark || highContrast != prevHighContrast) &&
        ffui::SystemAnimationsEnabled() && frameRendered_) {
        crossFadeActive_ = true;
        crossFadeStartMs_ = GetTickCount64();
        HandleAnimationTimer(true);
    }
    RequestRepaint();
}

void WindowShell::UpdateResponsiveSidebar(float clientWidthDip) {
    if (clientWidthDip <= 0.0f) return;
    const bool narrow = (clientWidthDip <= ffui::kUiNarrowBelowDip) ||
        (ffui::ClassifyContentWidth(clientWidthDip, false) == ffui::UiResponsiveState::Narrow);
    if (narrow) {
        if (!navigationSidebar_.IsCollapsed()) {
            sidebarAutoCollapsed_ = true;
            updatingResponsiveSidebar_ = true;
            navigationWorkspace_.State().sidebarCollapsed = true;
            navigationSidebar_.Refresh();
            updatingResponsiveSidebar_ = false;
        }
    } else if (sidebarAutoCollapsed_) {
        sidebarAutoCollapsed_ = false;
        if (navigationSidebar_.IsCollapsed()) {
            updatingResponsiveSidebar_ = true;
            navigationWorkspace_.State().sidebarCollapsed = false;
            navigationSidebar_.Refresh();
            updatingResponsiveSidebar_ = false;
        }
    }
}

void WindowShell::MarkDeviceDirty() {
    // Sync ColumnView theme state and unconditionally invalidate its D2D
    // resources even when darkTheme_ has not changed so recovery from
    // D2DERR_RECREATE_TARGET never leaves dead-device brushes intact (FF-P1-22).
    columnView_.SetDarkTheme(darkTheme_);
    columnView_.InvalidateDeviceResources();
    storageAnalysis_.SetDarkTheme(darkTheme_);
    searchPanel_.SetDarkTheme(darkTheme_);
    navigationSidebar_.SetDarkTheme(darkTheme_);
    navigationChrome_.SetDarkTheme(darkTheme_);
    commandPalette_.SetDarkTheme(darkTheme_);
    settingsDialog_.SetDarkTheme(darkTheme_);
    // Details-pane resources are (re)created lazily in RenderDetails; the text
    // formats are device-independent but reset for symmetry with ApplyTheme.
    detailsBrush_.Reset();
    detailsTextBrush_.Reset();
    detailsSecondaryBrush_.Reset();
    detailsTextFormat_.Reset();
    statusLineLayout_.Reset();
    detailsTitleFormat_.Reset();
    previewTextFormat_.Reset();
    // ui-v3 details: the caption format and state-panel brush cache follow the
    // same device/theme reset ladder as the other details resources.
    detailsCaptionFormat_.Reset();
    detailsStateBrushes_.Reset();
    dividerBrush_.Reset();
    progressBrush_.Reset();
    // Preview bitmaps are device-dependent: a bitmap created on the old
    // device cannot be drawn by the recreated context, so drop it and let
    // RenderDetails re-decode from the still-valid pixel snapshot.
    previewBitmap_.Reset();
    // ui-v3 drag/drop: the emphasis brush is device-dependent like the rest.
    dropStrokeBrush_.Reset();
    // Any in-flight cross-fade captured buffers on the old device; cancel it so
    // the next paint renders the current theme directly.
    crossFadeActive_ = false;
    crossFadeBitmap_.Reset();
    // Icon bitmaps are device-dependent; re-resolve them on demand after a
    // device-loss recovery (design D5) rather than reusing stale bitmaps.
    if (iconCache_) {
        iconCache_->Flush();
    }
    if (thumbnailCache_) {
        thumbnailCache_->Flush();
    }
}

void WindowShell::HandleAnimationTimer(bool ensureRunning) {
    if (ensureRunning) {
        SetTimer(hwnd_, kUiScrollAnimTimer, 16, nullptr);
    } else {
        KillTimer(hwnd_, kUiScrollAnimTimer);
    }
}

void WindowShell::SaveAndNotifySettings() {
    const bool settingsSaved = ffprotocol::SaveSettings(settings_);
    const auto shortcutPath = ffprotocol::ShortcutSettingsPath();
    const bool shortcutsSaved = !shortcutPath.empty() && shortcuts_.Save(shortcutPath);
    // Index-dependent consumers follow the general settings alone; a shortcut
    // save failure must not suppress indexing config reloads, and is surfaced
    // independently instead of silently swallowed.
    if (settingsSaved) {
        storageAnalysis_.SetCategories(settings_.storageCategories);
        engineClient_.ReloadIndexingConfig();
    }
    if (!shortcutsSaved) {
        ShowStatusNotice(L"Settings saved, but keyboard shortcuts could not be persisted.");
    }
}

void WindowShell::ShowStatusNotice(const std::wstring& message) {
    statusNotice_ = message;
    statusNoticeUntilMs_ = GetTickCount64() + 8000;
    RequestRepaint();
}

void WindowShell::SyncCutGhost() {
    // ui-overhaul phase 3: the browse surface ghosts its own cut selection until
    // the move is pasted. An external clipboard publication (different sequence
    // number) supersedes the app-local cut intent, so the ghost clears with it.
    // A copy/cut keyboard command changes no other visible state, so the ghost
    // transition itself must schedule the repaint; otherwise the dimmed rows
    // and dimmed icon would stay stale until the next unrelated invalidation.
    bool ghost = clipboardIsCut_ && !clipboardPaths_.empty();
    if (ghost && clipboardSequenceNumber_ != 0 &&
        GetClipboardSequenceNumber() != clipboardSequenceNumber_) {
        ghost = false;
    }
    const bool changed = ghost ? columnView_.SetCutPaths(clipboardPaths_) : columnView_.SetCutPaths({});
    if (changed) RequestRepaint();
}

void WindowShell::Render() {
    RECT clientRect{};
    GetClientRect(hwnd_, &clientRect);
    const float clientWidth = static_cast<float>((std::max)(0L, clientRect.right - clientRect.left));
    const float clientHeight = static_cast<float>((std::max)(0L, clientRect.bottom - clientRect.top));
    const auto shellLayout = CurrentShellLayout();
    const auto& detailsLayout = shellLayout.details;
    D2D1_SIZE_F viewportSize = D2D1::SizeF(
        detailsLayout.availableColumnWidthDip,
        detailsLayout.viewportHeightDip);

    // The eased scroll animations are the authoritative offsets; sync the values
    // the render/hit-test paths read so paints always reflect the eased position.
    // Pane 1's offset lives in ColumnView and is only touched mid-flight so its
    // idle state (tab restore, direct writes) is preserved untouched.
    scrollOffset_ = scrollAnim_.Value();
    if (scrollAnim2_.IsAnimating()) {
        columnView_.SetScrollOffset2(scrollAnim2_.Value());
    }
    const float pane1FrameScroll = columnView_.ScrollOffset2();

    // semantic-uia-core-surfaces 2.5/1.4: push the live geometry the UIA
    // providers convert to screen coordinates. Updated every render (plain
    // floats) so bounds always track the eased scroll offsets and layout.
    {
        UiaViewGeometry geometry;
        geometry.originXDip = shellLayout.contentRect.left;
        geometry.originYDip = shellLayout.contentRect.top;
        geometry.widthDip = detailsLayout.availableColumnWidthDip;
        geometry.heightDip = detailsLayout.viewportHeightDip;
        geometry.dpiScale = CurrentDpiScale();
        geometry.hScroll0Dip = scrollOffset_;
        geometry.hScroll1Dip = pane1FrameScroll;
        geometry.hwnd = hwnd_;
        geometry.keyboardFocus = GetFocus() == hwnd_;
        geometry.revision = ++uiaGeometryRevision_;
        columnView_.SetUiaGeometry(geometry);
    }
    if (storageAnalysis_.Visible() && storageAnalysis_.GetViewMode() == StorageAnalysis::ViewMode::Treemap) {
        const auto storageLayout = ffui::ComputeStorageSurfaceLayout(shellLayout.contentRect);
        const auto& treemapRect = storageLayout.list;
        UiaViewGeometry treemapGeometry;
        treemapGeometry.originXDip = treemapRect.left;
        treemapGeometry.originYDip = treemapRect.top;
        treemapGeometry.widthDip = treemapRect.Width();
        treemapGeometry.heightDip = treemapRect.Height();
        treemapGeometry.dpiScale = CurrentDpiScale();
        treemapGeometry.hwnd = hwnd_;
        treemapGeometry.keyboardFocus = GetFocus() == hwnd_;
        treemapGeometry.revision = uiaGeometryRevision_;
        storageAnalysis_.SetTreemapGeometry(treemapGeometry);
    }

    ID2D1DeviceContext* context = renderer_.BeginFrame();
    if (context == nullptr) {
        return;
    }

    // Cross-fade capture: on the first frame after a theme change the swap-chain
    // back buffer still holds the previous frame (the D2D command list is only
    // flushed at EndDraw). Snapshot it before drawing the new theme so the fade
    // can composite the old frame over the new one. Any failure degrades to an
    // instant theme switch (the fade simply does not run).
    if (crossFadeActive_ && !crossFadeBitmap_) {
        if (SUCCEEDED(context->CreateBitmap(
                D2D1::SizeU(static_cast<UINT32>(clientWidth), static_cast<UINT32>(clientHeight)), nullptr, 0,
                D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)),
                &crossFadeBitmap_))) {
            if (FAILED(crossFadeBitmap_->CopyFromRenderTarget(nullptr, context, nullptr))) {
                crossFadeBitmap_.Reset();
                crossFadeActive_ = false;
            }
        } else {
            crossFadeBitmap_.Reset();
            crossFadeActive_ = false;
        }
    }


    context->SetTransform(D2D1::Matrix3x2F::Translation(shellLayout.contentRect.left,
                                                        shellLayout.contentRect.top));
    if (galleryMode_) {
        const float scale = CurrentDpiScale();
        const D2D1_RECT_F galleryRect = D2D1::RectF(0.0f, 0.0f,
            clientWidth / scale, clientHeight / scale);
        if (!detailsTextBrush_) {
            context->CreateSolidColorBrush(ffui::GetUiTheme(ffui::gUiDarkTheme).text, &detailsTextBrush_);
        }
        if (!detailsBrush_) {
            context->CreateSolidColorBrush(ffui::GetUiTheme(ffui::gUiDarkTheme).textSecondary, &detailsBrush_);
        }
        if (!detailsTextFormat_) {
            renderer_.DWriteFactory()->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                ffui::UiTypeSize(ffui::UiTypeRole::Body), L"", &detailsTextFormat_);
        }
        if (!previewTextFormat_) {
            renderer_.DWriteFactory()->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                ffui::UiTypeSize(ffui::UiTypeRole::Subtitle), L"", &previewTextFormat_);
        }
        if (!detailsCaptionFormat_) {
            renderer_.DWriteFactory()->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                ffui::UiTypeSize(ffui::UiTypeRole::Caption), L"", &detailsCaptionFormat_);
        }
        ffui::RenderGallery(context, detailsTextBrush_.Get(), detailsBrush_.Get(),
            previewTextFormat_.Get(), detailsTextFormat_.Get(), detailsCaptionFormat_.Get(),
            galleryRect, ffui::gUiDarkTheme, CurrentDpiScale());
    } else if (storageAnalysis_.Visible() && storageAnalysis_.GetViewMode() == StorageAnalysis::ViewMode::Treemap) {
        storageAnalysis_.RenderTreemap(context, renderer_.DWriteFactory(), shellLayout.contentRect);
    } else if (!columnView_.BrowseContentActive()) {
        // ui-v3 hardening V3-01: search/storage own the workspace through native
        // child controls separated by inset gutters. Rendering browse pixels
        // beneath them leaked stale columns/headings through every gap between
        // those controls (left gutter, row bands, right sliver, bottom strip).
        // The alternate workspace surface paints nothing but the theme
        // background; Clear covers the full target regardless of transform.
        context->Clear(ffui::GetUiTheme(ffui::gUiDarkTheme).background);
    } else {
        columnView_.Render(context, renderer_.DWriteFactory(), viewportSize, scrollOffset_, pane1FrameScroll);
    }
    // Search and Storage own the alternate workspace surface, including its
    // status/control region.  Do not leave the browse Details/status layer
    // underneath their native children; it would create a stale overlapping
    // strip at the bottom of their lists.
    // quick-access-home 5.4: Home has no selection, so the details card must
    // not draw over it. ui-overhaul phase 12: the debug component gallery owns
    // the whole workspace and must not be overlaid by the details surface.
    if (!searchPanel_.Visible() && !storageAnalysis_.Visible() && !galleryMode_) {
        RenderDetails(context, detailsLayout);
    }
    context->SetTransform(D2D1::Matrix3x2F::Identity());
    // ui-v3 drag/drop: DrawDropTargetFeedback paints in root client DIP space
    // (ComputeDropFeedbackGeometry already includes shellLayout.contentRect),
    // so it MUST run after resetting the content-translation transform (FF-P2-05).
    DrawDropTargetFeedback(context, shellLayout);

    // Cross-fade composite: draw the captured previous frame over the freshly
    // themed scene, fading it out over ~150 ms.
    if (crossFadeActive_ && crossFadeBitmap_) {
        const float t = std::clamp(static_cast<float>(GetTickCount64() - crossFadeStartMs_) / kUiAnimationDefaultMs, 0.0f, 1.0f);
        if (t >= 1.0f) {
            crossFadeActive_ = false;
            crossFadeBitmap_.Reset();
        } else {
            const float scale = CurrentDpiScale();
            context->DrawBitmap(crossFadeBitmap_.Get(),
                D2D1::RectF(0.0f, 0.0f, clientWidth / scale, clientHeight / scale),
                1.0f - t, D2D1_INTERPOLATION_MODE_LINEAR);
        }
    }

    renderer_.EndFrame();
    frameRendered_ = true;

    // Device-loss fan-out: the renderer recreated its swap chain / target
    // bitmap during this frame; mark every surface dirty so the next paint
    // recreates device-dependent resources lazily (the same fan-out as a theme
    // change, without re-theming).
    if (renderer_.ConsumeDeviceRecreated()) {
        MarkDeviceDirty();
        RequestRepaint();
    }
}

void WindowShell::RefreshSelectionPresentation() {
    previewBitmap_.Reset();
    detailsPreviewScrollY_ = 0.0f;
    detailsPreviewMaxScrollY_ = 0.0f;
    attributesCachePath_.clear();
    attributesCacheValid_ = false;
    pendingAggregatePath_.clear();
    pendingAggregateComplete_ = true;
    const auto selection = columnView_.CurrentSelection();
    // Details aggregates are keyed by folder identity, but a cleared/file
    // selection must also invalidate the request so reselecting that folder
    // cannot reuse an old result after the selection context changed.
    if (!selection || !selection->isDirectory) {
        aggregateRequest_.Invalidate();
    }
    // Always schedule off-thread file type + attributes lookup for any
    // selection (even when preview is skipped or disabled) so RenderDetails
    // never blocks WM_PAINT with synchronous GetFileAttributesExW (FF-P1-26).
    if (selection && !selection->path.empty()) {
        RequestFileType(selection->path, /*forceAttributeRefresh=*/true);
    }
    const bool isCloudPlaceholder = selection && !selection->isDirectory &&
                                    ffui::IsCloudPlaceholderAttributes(selection->attributes);
    const bool isTooLarge = selection && !selection->isDirectory && !isCloudPlaceholder &&
                            selection->sizeBytes > settings_.maxAutoPreviewBytes;
    const bool canPreview = settings_.previewEnabled && selection && !selection->isDirectory &&
                            !isCloudPlaceholder && !isTooLarge;
    if (!canPreview) {
        {
            std::lock_guard<std::mutex> lock(previewMutex_);
            if (isCloudPlaceholder) {
                auto cloud = std::make_shared<PreviewResult>();
                cloud->kind = PreviewKind::None;
                cloud->state = PreviewState::CloudPlaceholder;
                preview_ = std::move(cloud);
            } else if (isTooLarge) {
                auto tooLarge = std::make_shared<PreviewResult>();
                tooLarge->kind = PreviewKind::None;
                tooLarge->state = PreviewState::TooLarge;
                preview_ = std::move(tooLarge);
            } else {
                preview_ = nullptr;
            }
            activePreviewRequest_ = 0;
            previewController_.Clear();
        }
        if (!settings_.previewEnabled) {
            columnView_.SetUiaDetailsStatus(L"Preview: Disabled");
        } else if (!selection) {
            columnView_.SetUiaDetailsStatus(L"Preview: No selection");
        } else if (selection->isDirectory) {
            columnView_.SetUiaDetailsStatus(L"Preview: Select a file");
        } else if (isCloudPlaceholder) {
            columnView_.SetUiaDetailsStatus(L"Preview: Cloud-only file");
        } else {
            columnView_.SetUiaDetailsStatus(L"Preview: Too large");
        }
        return;
    }
    columnView_.SetUiaDetailsStatus(L"Preview: Loading");
    // Forward the configured Preview Limit so text truncation follows the
    // advertised control, not just the auto-preview gate.
    FileDescriptor descriptor = *selection;
    descriptor.maxBytes = settings_.maxAutoPreviewBytes;
    {
        std::lock_guard<std::mutex> lock(previewMutex_);
        preview_ = nullptr;
        activePreviewRequest_ = previewController_.Request(descriptor);
    }
}

void WindowShell::RequestFileType(const std::wstring& path, bool forceAttributeRefresh) {
    bool needType = false;
    {
        std::lock_guard<std::mutex> lock(fileTypeMutex_);
        needType = !fileTypes_.contains(path);
    }
    if (!AdmitAsyncWork(fileTypeWork_, kMaxInFlightFileTypeLookups)) return;
    const auto attrRequest = fileAttributes_.BeginLookup(path, forceAttributeRefresh);
    if (!needType && !attrRequest.shouldDispatch) return;
    if (needType) {
        std::lock_guard<std::mutex> lock(fileTypeMutex_);
        if (fileTypes_.size() >= kMaxFileTypeCacheEntries) {
            fileTypes_.clear();
        }
        fileTypes_.emplace(path, L"");
    }
    const uint64_t requestGeneration = attrRequest.generation;
    const bool fetchAttributes = attrRequest.shouldDispatch;
    fileTypeWork_.push_back(std::async(std::launch::async, [this, path, needType, fetchAttributes, requestGeneration] {
        bool updated = false;
        if (needType) {
            // Use SHGFI_USEFILEATTRIBUTES so cloud-only placeholders are never
            // opened/hydrated just to query their type description (FF-P1-27).
            SHFILEINFOW info{};
            std::wstring description;
            if (SHGetFileInfoW(path.c_str(), FILE_ATTRIBUTE_NORMAL, &info, sizeof(info),
                               SHGFI_TYPENAME | SHGFI_USEFILEATTRIBUTES) != 0 &&
                info.szTypeName[0] != L'\0') {
                description = info.szTypeName;
            }
            std::lock_guard<std::mutex> lock(fileTypeMutex_);
            fileTypes_[path] = std::move(description);
            updated = true;
        }
        if (fetchAttributes) {
            WIN32_FILE_ATTRIBUTE_DATA attrData{};
            const bool attrOk = GetFileAttributesExW(ExtendedLengthPath(path).c_str(), GetFileExInfoStandard, &attrData) != FALSE;
            if (fileAttributes_.CompleteLookup(path, requestGeneration, attrOk, attrData)) {
                updated = true;
            }
        }
        if (updated) {
            const HWND target = hwnd_.load();
            if (target != nullptr) PostMessageW(target, WM_APP_REPAINT, 0, 0);
        }
    }).share());
}

std::wstring WindowShell::FileTypeFor(const std::wstring& path) const {
    const std::wstring extension = ExtensionOf(path);
    const std::wstring fallback = extension.empty() ? std::wstring(L"File") : extension + L" File";
    std::lock_guard<std::mutex> lock(fileTypeMutex_);
    const auto found = fileTypes_.find(path);
    return found == fileTypes_.end() || found->second.empty() ? fallback : found->second;
}

// ui-v3 drag/drop: presentation-only feedback state from the IDropTarget
// sink. Converts the screen drop point to content-space DIP exactly like the
// destination provider so the emphasis lands on the pane the drop would use.
void WindowShell::SetDropFeedback(bool active, POINTL point, DWORD effect) {
    if (!active || effect == DROPEFFECT_NONE || storageAnalysis_.Visible() || searchPanel_.Visible()) {
        columnView_.SetDropHoverPath({});
        if (!dropFeedbackActive_) return;
        dropFeedbackActive_ = false;
        dropFeedbackValid_ = false;
        RequestRepaint();
        return;
    }
    const auto shellLayout = CurrentShellLayout();
    const float scale = CurrentDpiScale();
    POINT clientOrigin{};
    ClientToScreen(hwnd_, &clientOrigin);
    const float clientX =
        DropPointClientXDip(point, clientOrigin, scale, shellLayout.contentRect.left);
    const float clientY =
        static_cast<float>(point.y - clientOrigin.y) / scale - shellLayout.contentRect.top;
    const float viewportWidth = shellLayout.details.availableColumnWidthDip;
    const float viewportHeight = shellLayout.details.viewportHeightDip;
    dropFeedbackXDip = clientX;
    dropFeedbackValid_ = clientX >= 0.0f && clientX < viewportWidth &&
                         clientY >= 0.0f && clientY < viewportHeight;
    dropFeedbackActive_ = true;
    if (dropFeedbackValid_) {
        columnView_.SetDropHoverPath(columnView_.FolderPathAtPoint(D2D1::Point2F(clientX, clientY), scrollOffset_, viewportWidth));
    } else {
        columnView_.SetDropHoverPath({});
    }
    RequestRepaint();
}

// ui-v3 drag/drop: canonical destination affordance using the shared
// dropTargetStroke token (shape + stroke redundancy; High Contrast falls back
// to the system highlight). Dual-pane draws a strip on the pane split at the
// drop point's x; single-pane outlines the whole column viewport. Shape
// decisions come from the headless DropFeedbackLayout seam so they stay
// unit-tested without a renderer.
void WindowShell::DrawDropTargetFeedback(ID2D1DeviceContext* context,
                                         const ffui::MainShellLayout& shellLayout) {
    if (!dropFeedbackActive_ || !dropFeedbackValid_ || context == nullptr) {
        return;
    }
    ffui::DropFeedbackInput input;
    input.shellLayout = shellLayout;
    input.dropXDip = dropFeedbackXDip;
    input.activePaneCount = navigationWorkspace_.ActivePaneCount();
    input.active = true;
    input.valid = true;
    const ffui::DropFeedbackGeometry shape = ffui::ComputeDropFeedbackGeometry(input);
    if (shape.kind == ffui::DropFeedbackKind::None) {
        return;
    }
    const ffui::UiTheme theme = GetUiTheme(darkTheme_);
    D2D1_COLOR_F strokeColor =
        ffui::UiSystemHighContrast() ? ffui::ToD2DColor(GetSysColor(COLOR_HIGHLIGHT))
                                     : theme.dropTargetStroke;
    if (FAILED(ffui::UiEnsureSolidBrush(context, strokeColor, &dropStrokeBrush_))) {
        return;
    }
    if (shape.kind == ffui::DropFeedbackKind::PaneSplitStrip) {
        context->FillRectangle(
            D2D1::RectF(shape.left, shape.top, shape.right, shape.bottom),
            dropStrokeBrush_.Get());
    } else {
        ffui::UiDrawRoundedRect(context,
                                D2D1::RectF(shape.left, shape.top, shape.right, shape.bottom),
                                dropStrokeBrush_.Get(), shape.cornerRadius,
                                shape.strokeWidth);
    }
}

void WindowShell::RenderDetails(ID2D1DeviceContext* context, const ffui::DetailsLayout& layout) {
    constexpr float kStatusHeight = 26.0f;
    constexpr float kProgressHeight = 3.0f;
    const float sceneWidth = layout.viewportWidthDip;
    const float sceneHeight = layout.viewportHeightDip;
    const bool isHomeActive = navigationWorkspace_.ActiveContext().isHomeLocation;
    const bool drawFullPane = !isHomeActive && layout.paneVisible && !layout.paneCollapsed &&
                              layout.detailsRect.right > layout.detailsRect.left;
    const float left = layout.detailsRect.left;
    // Elevated details card: the pane floats ~8 DIP inside the viewport as a
    // rounded surfaceElevated card; the status bar stays a full-width strip
    // below it, separated by a subtle divider.
    const float inset = ffui::UiMetrics::kSpaceS;
    const float statusTop = sceneHeight - kStatusHeight;
    const float cardLeft = left + inset;
    const float cardRight = layout.detailsRect.right - inset;
    const float cardTop = ColumnView::kBadgeHeight + inset;
    const float cardBottom = statusTop - inset;
    const float pad = inset;
    const ffui::UiTheme theme = ffui::GetUiTheme(darkTheme_);
    const bool highContrast = ffui::UiSystemHighContrast();
    // Text formats are device-independent; recreate only after ApplyTheme reset
    // them (brushes are handled by UiEnsureSolidBrush below, which also tracks
    // theme/device changes without an explicit reset).
    if (!detailsTextFormat_) {
        renderer_.DWriteFactory()->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, ffui::UiTypeSize(ffui::UiTypeRole::Body),
            L"", &detailsTextFormat_);
        renderer_.DWriteFactory()->CreateTextFormat(L"Consolas", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, 12.0f, L"", &previewTextFormat_);
        previewTextFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        // ui-v3 details: caption-size format for preview-state explanations.
        renderer_.DWriteFactory()->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, ffui::UiMetrics::kFontSizeCaption, L"", &detailsCaptionFormat_);
        // ui-overhaul phase 7: the selected item name is the pane's title and
        // must outrank every metadata row.
        renderer_.DWriteFactory()->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            ffui::UiTypeSize(ffui::UiTypeRole::Subtitle), L"", &detailsTitleFormat_);
    }
    if (highContrast) {
        // High contrast: suppress the rounded-token styling and fall back to
        // system colors so the user's accessibility palette is never overridden.
        ffui::UiEnsureSolidBrush(context, ffui::ToD2DColor(GetSysColor(COLOR_WINDOW)), &detailsBrush_);
        ffui::UiEnsureSolidBrush(context, ffui::ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)), &detailsTextBrush_);
        ffui::UiEnsureSolidBrush(context, ffui::ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)), &detailsSecondaryBrush_);
    } else {
        ffui::UiEnsureSolidBrush(context, theme.surfaceElevated, &detailsBrush_);
        ffui::UiEnsureSolidBrush(context, theme.text, &detailsTextBrush_);
        ffui::UiEnsureSolidBrush(context, theme.textSecondary, &detailsSecondaryBrush_);
        ffui::UiEnsureSolidBrush(context, theme.dividerSubtle, &dividerBrush_);
    }
    if (drawFullPane) {
        if (highContrast) {
            context->FillRectangle(D2D1::RectF(cardLeft, cardTop, cardRight, cardBottom), detailsBrush_.Get());
        } else {
            ffui::UiFillRoundedRect(context, D2D1::RectF(cardLeft, cardTop, cardRight, cardBottom), detailsBrush_.Get(), ffui::UiMetrics::kRadiusMedium);
        }
    } else if (!isHomeActive && layout.paneCollapsed) {
        context->FillRectangle(D2D1::RectF(layout.detailsRect.left, 0.0f,
                                           layout.detailsRect.right, sceneHeight), detailsBrush_.Get());
        // ui-overhaul phase 7: the rail is a real disclosure control. A
        // trailing chevron marks it as interactive; clicking it collapses the
        // details surface so the workspace reclaims the rail width (the
        // View > Toggle Details Pane command brings it back).
        const D2D1_RECT_F rail = D2D1::RectF(layout.detailsRect.left, cardTop,
                                             layout.detailsRect.right, cardBottom);
        ffui::UiDrawTextCentered(context, detailsCaptionFormat_.Get(), L"\u203A", rail,
                                 highContrast ? detailsTextBrush_.Get() : detailsSecondaryBrush_.Get());
    }
    const SelectionSummary summary = columnView_.CurrentSelectionSummary();
    const bool singleSelection = summary.items.size() == 1;
    const auto selection = singleSelection ? std::optional<FileDescriptor>(summary.items.front()) : std::nullopt;
    const bool previewAllowed = summary.items.size() == 1;
    if (drawFullPane) {
        // ui-overhaul phase 7: the details pane is an information hierarchy, not
        // a property dump. Item name (title) > type/size summary > the 4-6
        // highest-value metadata rows > path/attributes as quiet secondary
        // text. Every row is painted with the semantic text/caption formats so
        // the eye lands on identification first.
        ID2D1SolidColorBrush* primary = detailsTextBrush_.Get();
        ID2D1SolidColorBrush* secondary =
            detailsSecondaryBrush_ != nullptr ? detailsSecondaryBrush_.Get() : detailsTextBrush_.Get();
        IDWriteTextFormat* const titleFormat =
            detailsTitleFormat_ != nullptr ? detailsTitleFormat_.Get() : detailsTextFormat_.Get();
        const float contentLeft = cardLeft + pad;
        const float contentRight = cardRight - pad;
        const float contentWidth = (std::max)(0.0f, contentRight - contentLeft);
        const float captionHeight = ffui::UiMetrics::kFontSizeCaption * 1.5f;
        const float rowHeight = 20.0f;
        const float labelWidth = (std::min)(92.0f, contentWidth * 0.42f);
        float y = cardTop + pad;

        if (summary.items.empty()) {
            // native-precision-workspace: keep the no-selection prompt near
            // the top of the details card so it stays concise instead of
            // turning a quiet state into a centered empty card.
            const float stateBottom = (std::min)(cardBottom - pad, cardTop + pad + 96.0f);
            ffui::DrawUiStatePanel(
                context, D2D1::RectF(contentLeft, cardTop + pad, contentRight, stateBottom),
                titleFormat, L"Nothing selected", detailsCaptionFormat_.Get(),
                L"Select a file or folder to see its details and preview.", theme, highContrast,
                &detailsStateBrushes_, renderer_.DWriteFactory());
        } else if (!singleSelection) {
            // Multi-selection aggregate: count + total size. No preview promise
            // beyond an honest one-line explanation.
            const std::wstring title = std::to_wstring(summary.items.size()) + L" items selected";
            context->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), titleFormat,
                               D2D1::RectF(contentLeft, y, contentRight, y + 24.0f), primary,
                               D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            y += 28.0f;
            const auto drawRow = [&](const wchar_t* label, const std::wstring& value) {
                context->DrawTextW(label, static_cast<UINT32>(wcslen(label)), detailsCaptionFormat_.Get(),
                                   D2D1::RectF(contentLeft, y, contentLeft + labelWidth, y + rowHeight),
                                   secondary);
                context->DrawTextW(value.c_str(), static_cast<UINT32>(value.size()), detailsTextFormat_.Get(),
                                   D2D1::RectF(contentLeft + labelWidth, y, contentRight, y + rowHeight),
                                   primary, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                y += rowHeight;
            };
            size_t folderCount = 0;
            size_t fileCount = 0;
            for (const auto& item : summary.items) {
                if (item.isDirectory) ++folderCount;
                else ++fileCount;
            }
            std::wstring totalSizeLabel;
            if (folderCount > 0 && fileCount == 0 && summary.knownSizeBytes == 0) {
                totalSizeLabel = L"Folder size unknown";
            } else if (folderCount > 0) {
                totalSizeLabel = ffui::FormatSize(summary.knownSizeBytes) + L" (excludes folders)";
            } else {
                totalSizeLabel = ffui::FormatSize(summary.knownSizeBytes);
            }
            drawRow(L"Total size", totalSizeLabel);
            y += 6.0f;
            const wchar_t* hint = L"Preview is available for a single selection.";
            context->DrawTextW(hint, static_cast<UINT32>(wcslen(hint)), detailsCaptionFormat_.Get(),
                               D2D1::RectF(contentLeft, y, contentRight, y + captionHeight * 2.0f), secondary);
            y += captionHeight * 2.0f;
        } else {
            const std::wstring name = FileNameOf(selection->path);
            // Title: one bounded, character-trimmed layout per paint.
            const float nameHeight = 24.0f;
            Microsoft::WRL::ComPtr<IDWriteTextLayout> nameLayout;
            if (titleFormat != nullptr && contentWidth > 0.0f &&
                SUCCEEDED(renderer_.DWriteFactory()->CreateTextLayout(
                    name.c_str(), static_cast<UINT32>(name.size()), titleFormat, contentWidth,
                    nameHeight, &nameLayout)) &&
                nameLayout != nullptr) {
                // ui-overhaul phase 7: the layout needs the factory's ellipsis
                // trimming sign; a bare DWRITE_TRIMMING delimiter clips silently.
                Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
                const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                if (SUCCEEDED(renderer_.DWriteFactory()->CreateEllipsisTrimmingSign(nameLayout.Get(), &ellipsis)) &&
                    SUCCEEDED(nameLayout->SetTrimming(&trimming, ellipsis.Get()))) {
                    context->DrawTextLayout(D2D1::Point2F(contentLeft, y), nameLayout.Get(), primary,
                                            D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                }
            }
            y += nameHeight + 2.0f;

            // Type + size summary: the one line a user reads before the grid.
            std::wstring summaryLine = selection->isDirectory ? std::wstring(L"Folder")
                                                              : FileTypeFor(selection->path);
            if (!selection->isDirectory) {
                summaryLine += L"  \u2022  " + ffui::FormatSize(selection->sizeBytes);
            }
            context->DrawTextW(summaryLine.c_str(), static_cast<UINT32>(summaryLine.size()),
                               detailsCaptionFormat_.Get(),
                               D2D1::RectF(contentLeft, y, contentRight, y + captionHeight), secondary,
                               D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            y += captionHeight + 6.0f;
            if (!highContrast) {
                context->DrawLine(D2D1::Point2F(contentLeft, y), D2D1::Point2F(contentRight, y),
                                  dividerBrush_.Get(), 1.0f);
            }
            y += 8.0f;

            const auto drawRow = [&](const wchar_t* label, const std::wstring& value) {
                context->DrawTextW(label, static_cast<UINT32>(wcslen(label)), detailsCaptionFormat_.Get(),
                                   D2D1::RectF(contentLeft, y, contentLeft + labelWidth, y + rowHeight),
                                   secondary);
                context->DrawTextW(value.c_str(), static_cast<UINT32>(value.size()), detailsTextFormat_.Get(),
                                   D2D1::RectF(contentLeft + labelWidth, y, contentRight, y + rowHeight),
                                   primary, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                y += rowHeight;
            };

            // Attributes are resolved asynchronously by RequestFileType; never
            // invoke blocking GetFileAttributesExW inside WM_PAINT (FF-P1-26).
            WIN32_FILE_ATTRIBUTE_DATA attrData{};
            const bool haveAttributes = fileAttributes_.TryGet(selection->path, attrData);
            attributesCache_ = attrData;
            attributesCacheValid_ = haveAttributes;

            if (selection->isDirectory) {
                const bool useLocalSnapshotFallback =
                    selection->volumeRowId == 0 || engineConnectionState_ != EngineConnectionState::Connected;
                if (useLocalSnapshotFallback) {
                    if (pendingAggregatePath_ != selection->path) {
                        aggregateRequest_.Invalidate();
                        pendingAggregatePath_ = selection->path;
                        const auto snapshot = engineClient_.ReadSnapshot();
                        if (snapshot && ffui::FindSnapshotDirectory(*snapshot, selection->path) != nullptr) {
                            const auto agg = ffui::AggregateSnapshotDirectory(*snapshot, selection->path);
                            pendingAggregateStatus_ = ffprotocol::FolderAggregateStatus::Resolved;
                            pendingAggregateItemCount_ = agg.itemCount;
                            pendingAggregateTotalSize_ = agg.totalSizeBytes;
                            pendingAggregateAllocatedSize_ = agg.totalAllocatedSizeBytes;
                            pendingAggregateAllocatedKnownCount_ = agg.allocatedBytesKnownCount;
                            pendingAggregateAllocatedTotalCount_ = agg.allocatedBytesTotalCount;
                            pendingAggregateComplete_ = agg.complete;
                        } else {
                            pendingAggregateStatus_ = ffprotocol::FolderAggregateStatus::NotFound;
                            pendingAggregateItemCount_ = 0;
                            pendingAggregateTotalSize_ = 0;
                            pendingAggregateAllocatedSize_ = 0;
                            pendingAggregateAllocatedKnownCount_ = 0;
                            pendingAggregateAllocatedTotalCount_ = 0;
                            pendingAggregateComplete_ = false;
                        }
                    }
                } else {
                    const ffui::FolderAggregateKey aggregateKey{
                        static_cast<int64_t>(selection->volumeRowId), selection->fileIdLow, selection->fileIdHigh};
                    if (aggregateRequest_.NeedsRequest(aggregateKey)) {
                        aggregateRequest_.Begin(aggregateKey);
                        pendingAggregatePath_ = selection->path;
                        pendingAggregateComplete_ = true;
                        uint64_t requestId = 0;
                        pendingAggregateStatus_ = ffprotocol::FolderAggregateStatus::Pending;
                        pendingAggregateItemCount_ = 0;
                        pendingAggregateTotalSize_ = 0;
                        pendingAggregateAllocatedSize_ = 0;
                        pendingAggregateAllocatedKnownCount_ = 0;
                        pendingAggregateAllocatedTotalCount_ = 0;
                        requestId = engineClient_.RequestFolderAggregate(
                            static_cast<int64_t>(selection->volumeRowId),
                            selection->fileIdLow, selection->fileIdHigh,
                            [this](uint64_t engineRequestId, ffprotocol::FolderAggregateStatus status, uint64_t itemCount, uint64_t totalSizeBytes,
                                   uint64_t totalAllocatedSizeBytes, uint64_t allocatedBytesKnownCount, uint64_t allocatedBytesTotalCount) {
                                auto payload = std::make_unique<ffprotocol::FolderAggregateResultV2Payload>(
                                    ffprotocol::FolderAggregateResultV2Payload{engineRequestId, status, itemCount, totalSizeBytes,
                                                                               totalAllocatedSizeBytes, allocatedBytesKnownCount,
                                                                               allocatedBytesTotalCount});
                                const HWND target = hwnd_.load();
                                if (target != nullptr
                                    && PostMessageW(target, WM_APP_FOLDER_AGGREGATE, 0,
                                                    reinterpret_cast<LPARAM>(payload.get()))) {
                                    payload.release();
                                }
                            });
                        aggregateRequest_.SetRequestId(requestId);
                    }
                }
                if (pendingAggregateStatus_ == ffprotocol::FolderAggregateStatus::Pending) {
                    drawRow(L"Items", L"Calculating\u2026");
                    drawRow(L"Total size", L"Calculating\u2026");
                } else if (pendingAggregateStatus_ == ffprotocol::FolderAggregateStatus::Resolved) {
                    std::wstring itemsText = std::to_wstring(pendingAggregateItemCount_);
                    std::wstring totalText = ffui::FormatSize(pendingAggregateTotalSize_);
                    if (!pendingAggregateComplete_) {
                        itemsText += L" (partial)";
                        totalText += L" (partial)";
                    }
                    drawRow(L"Items", itemsText);
                    drawRow(L"Total size", totalText);
                    // allocated-size-storage-accuracy 6.3: size-on-disk is shown
                    // when known; unknown stays honestly absent, never 0 B.
                    if (pendingAggregateAllocatedKnownCount_ > 0) {
                        std::wstring diskText = ffui::FormatSize(pendingAggregateAllocatedSize_);
                        if (pendingAggregateAllocatedKnownCount_ < pendingAggregateAllocatedTotalCount_) {
                            diskText += L" (partial)";
                        }
                        drawRow(L"Size on disk", diskText);
                    }
                } else {
                    drawRow(L"Items", L"\u2014");
                    drawRow(L"Total size", L"\u2014");
                }
            } else {
                drawRow(L"Size", ffui::FormatSize(selection->sizeBytes));
                if (selection->allocatedSizeKnown) {
                    drawRow(L"Size on disk", ffui::FormatSize(selection->allocatedSizeBytes));
                }
            }
            // A failed attribute fetch renders em-dashes (FormatTime maps a
            // zero FILETIME to "—"), never epoch-zero 1601 timestamps.
            drawRow(L"Modified", haveAttributes ? FormatTime(attributesCache_.ftLastWriteTime) : L"\u2014");
            drawRow(L"Created", haveAttributes ? FormatTime(attributesCache_.ftCreationTime) : L"\u2014");
            if (!selection->isDirectory) {
                drawRow(L"Accessed", haveAttributes ? FormatTime(attributesCache_.ftLastAccessTime) : L"\u2014");
            }

            // Secondary block: the path (wrapped, bounded to three caption
            // lines) then extension/attributes. Progressively disclosed and
            // deliberately quieter than the grid above.
            y += 4.0f;
            const std::wstring displayPath = ffui::NormalizeDisplayPath(selection->path);
            float pathHeight = captionHeight;
            Microsoft::WRL::ComPtr<IDWriteTextLayout> pathLayout;
            if (detailsCaptionFormat_ != nullptr && contentWidth > 0.0f &&
                SUCCEEDED(renderer_.DWriteFactory()->CreateTextLayout(
                    displayPath.c_str(), static_cast<UINT32>(displayPath.size()),
                    detailsCaptionFormat_.Get(), contentWidth, captionHeight * 3.0f, &pathLayout)) &&
                pathLayout != nullptr) {
                Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
                const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                if (SUCCEEDED(renderer_.DWriteFactory()->CreateEllipsisTrimmingSign(pathLayout.Get(), &ellipsis)) &&
                    SUCCEEDED(pathLayout->SetTrimming(&trimming, ellipsis.Get()))) {
                    DWRITE_TEXT_METRICS pathMetrics{};
                    if (SUCCEEDED(pathLayout->GetMetrics(&pathMetrics))) {
                        pathHeight = (std::min)(pathMetrics.height, captionHeight * 3.0f);
                    }
                    context->DrawTextLayout(D2D1::Point2F(contentLeft, y), pathLayout.Get(), secondary,
                                            D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                }
            }
            y += pathHeight + 4.0f;
            const std::wstring extension = ExtensionOf(selection->path);
            std::wstring advanced = L"Extension: " + (extension.empty() ? std::wstring(L"(none)") : extension);
            advanced += L"  \u2022  Attributes: " + FormatAttributes(selection->attributes);
            context->DrawTextW(advanced.c_str(), static_cast<UINT32>(advanced.size()), detailsCaptionFormat_.Get(),
                               D2D1::RectF(contentLeft, y, contentRight, y + captionHeight * 2.0f), secondary,
                               D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            y += captionHeight * 2.0f;
        }

        // Preview occupies whatever remains beneath the metadata block; it never
        // pushes the metadata off the card.
        const float previewTop = (std::min)(cardBottom - pad, (std::max)(y + 6.0f, cardTop + 150.0f));
        const float previewBottom = cardBottom - pad;
        // ui-v3 details: non-Ready previews render through the shared state panel
        // (centered title + one-line explanation) instead of flat corner text —
        // deliberate states, never unexplained empty boxes.
        const auto drawPreviewStatePanel = [&](ffui::PreviewState state) {
            if (previewTop >= previewBottom - 8.0f || !detailsTextFormat_ || !detailsCaptionFormat_) {
                return;
            }
            const ffui::PreviewStatePresentation presentation =
                ffui::ResolvePreviewStatePresentation(state);
            if (presentation.title == nullptr) {
                return;
            }
            ffui::DrawUiStatePanel(context,
                                   D2D1::RectF(cardLeft + pad, previewTop, cardRight - pad, previewBottom),
                                   detailsTextFormat_.Get(), presentation.title,
                                   detailsCaptionFormat_.Get(), presentation.message, theme,
                                   highContrast, &detailsStateBrushes_, renderer_.DWriteFactory());
        };
        if (!previewAllowed || previewTop >= previewBottom - 8.0f) {
            // Empty/multi selection has no preview surface; the aggregate block
            // above already fills the pane, so nothing more is drawn.
        } else {
            std::shared_ptr<const PreviewResult> preview;
            { std::lock_guard<std::mutex> lock(previewMutex_); preview = preview_; }
            if (!settings_.previewEnabled) {
                drawPreviewStatePanel(ffui::PreviewState::Disabled);
            } else if (preview && preview->kind == PreviewKind::Image) {
                if (!previewBitmap_ && !preview->pixels.empty()) {
                    const D2D1_BITMAP_PROPERTIES properties = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                    context->CreateBitmap(D2D1::SizeU(preview->width, preview->height), preview->pixels.data(), preview->width * 4, &properties, &previewBitmap_);
                }
                if (previewBitmap_) {
                    const float imgBottom = (preview->sourceWidth > 0 && preview->sourceHeight > 0)
                        ? (std::max)(previewTop + 24.0f, previewBottom - 18.0f) : previewBottom;
                    const D2D1_RECT_F dest = ffui::ComputeLetterboxRect(
                        D2D1::RectF(cardLeft + pad, previewTop, cardRight - pad, imgBottom),
                        static_cast<float>(preview->width), static_cast<float>(preview->height));
                    context->DrawBitmap(previewBitmap_.Get(), dest);
                    if (preview->sourceWidth > 0 && preview->sourceHeight > 0 && detailsCaptionFormat_) {
                        const std::wstring dims = std::to_wstring(preview->sourceWidth) + L" \u00D7 " +
                            std::to_wstring(preview->sourceHeight) + L" px  \u2022  Space for Quick Look";
                        ffui::UiDrawTextCentered(context, detailsCaptionFormat_.Get(), dims.c_str(),
                            D2D1::RectF(cardLeft + pad, imgBottom + 2.0f, cardRight - pad, previewBottom),
                            detailsSecondaryBrush_.Get());
                    }
                }
            } else if (preview && preview->kind == PreviewKind::Text) {
                std::wstring text = preview->text;
                if (preview->truncated) text += L"\n\n[Preview truncated \u2014 press Space for Quick Look]";
                const D2D1_RECT_F textBox = D2D1::RectF(cardLeft + pad, previewTop, cardRight - pad, previewBottom);
                const float boxWidth = (std::max)(1.0f, textBox.right - textBox.left);
                const float boxHeight = (std::max)(0.0f, textBox.bottom - textBox.top);
                Microsoft::WRL::ComPtr<IDWriteTextLayout> textLayout;
                if (previewTextFormat_ != nullptr &&
                    SUCCEEDED(renderer_.DWriteFactory()->CreateTextLayout(
                        text.c_str(), static_cast<UINT32>(text.size()), previewTextFormat_.Get(),
                        boxWidth, 100000.0f, &textLayout)) &&
                    textLayout != nullptr) {
                    DWRITE_TEXT_METRICS metrics{};
                    if (SUCCEEDED(textLayout->GetMetrics(&metrics))) {
                        detailsPreviewMaxScrollY_ = (std::max)(0.0f, metrics.height - boxHeight);
                    } else {
                        detailsPreviewMaxScrollY_ = 0.0f;
                    }
                    detailsPreviewScrollY_ = std::clamp(detailsPreviewScrollY_, 0.0f, detailsPreviewMaxScrollY_);
                    context->PushAxisAlignedClip(textBox, D2D1_ANTIALIAS_MODE_ALIASED);
                    context->DrawTextLayout(D2D1::Point2F(textBox.left, textBox.top - detailsPreviewScrollY_),
                                            textLayout.Get(), detailsTextBrush_.Get(),
                                            D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                    context->PopAxisAlignedClip();
                } else {
                    detailsPreviewMaxScrollY_ = 0.0f;
                    detailsPreviewScrollY_ = 0.0f;
                    context->PushAxisAlignedClip(textBox, D2D1_ANTIALIAS_MODE_ALIASED);
                    context->DrawText(text.c_str(), static_cast<UINT32>(text.size()), previewTextFormat_.Get(),
                        D2D1::RectF(textBox.left, textBox.top, textBox.right, textBox.bottom),
                        detailsTextBrush_.Get(), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                    context->PopAxisAlignedClip();
                }
            } else {
                // No content: resolve the sharpest known cause. A
                // provider-supplied failure wins; a pending request shows
                // Loading; folders legitimately have no preview and stay silent
                // rather than nagging.
                bool haveState = true;
                ffui::PreviewState state = ffui::PreviewState::Unsupported;
                if (preview) {
                    state = preview->state;
                } else if (selection && !selection->isDirectory) {
                    state = ffui::PreviewState::Loading;
                } else {
                    haveState = false;
                }
                if (haveState) {
                    drawPreviewStatePanel(state);
                }
            }
        }
    }
    std::wstring status;
    if (isHomeActive) {
        status = L"Home  \u2022  " + std::to_wstring(driveMetadata_.size()) + L" drive(s)  \u2022  Ctrl+Shift+P Command Palette";
    } else {
        const size_t totalItems = columnView_.ActiveItemCount();
        status = std::to_wstring(totalItems) + (totalItems == 1 ? L" item" : L" items");
        if (!summary.items.empty()) {
            status += L"  \u2022  " + std::to_wstring(summary.items.size()) + L" selected";
            if (summary.knownSizeBytes > 0) status += L" (" + ffui::FormatSize(summary.knownSizeBytes) + L")";
        }
        if (const DriveMetadata* dm = FindDriveMetadataForPath(driveMetadata_, columnView_.ActivePanePath());
            dm && dm->spaceKnown) {
            status += L"  \u2022  " + ffui::FormatSize(dm->freeBytes) + L" free";
        }
        if (!columnView_.QuickFilter().empty()) {
            status += L"  \u2022  Filter: " + columnView_.QuickFilter();
        }
    }
    // Status bar: full-width strip under the workspace.
    context->FillRectangle(D2D1::RectF(0, statusTop, sceneWidth, sceneHeight), detailsBrush_.Get());
    if (!highContrast) {
        context->DrawLine(D2D1::Point2F(0, statusTop), D2D1::Point2F(sceneWidth, statusTop), dividerBrush_.Get(), 1.0f);
    }
    statusBarCancelVisible_ = false;
    float statusRightLimit = sceneWidth - 10.0f;
    if (fileOpInProgress_) {
        statusBarCancelVisible_ = true;
        statusCancelBtnRect_ = D2D1::RectF(sceneWidth - 72.0f, statusTop + 3.0f, sceneWidth - 8.0f, sceneHeight - 4.0f);
        statusRightLimit = statusCancelBtnRect_.left - 8.0f;
        if (!highContrast) {
            D2D1_ROUNDED_RECT rr{statusCancelBtnRect_, 4.0f, 4.0f};
            context->DrawRoundedRectangle(&rr, dividerBrush_.Get(), 1.0f);
        }
        if (detailsCaptionFormat_) {
            ffui::UiDrawTextCentered(context, detailsCaptionFormat_.Get(), L"Cancel", statusCancelBtnRect_, detailsTextBrush_.Get());
        }
        if (fileOpProgress_ > 0.001f) {
            const float progressWidth = sceneWidth * std::clamp(fileOpProgress_, 0.0f, 1.0f);
            const D2D1_RECT_F progressRect = D2D1::RectF(0, statusTop + kStatusHeight - kProgressHeight, progressWidth, statusTop + kStatusHeight);
            if (highContrast) {
                ffui::UiEnsureSolidBrush(context, ffui::ToD2DColor(GetSysColor(COLOR_HIGHLIGHT)), &progressBrush_);
                context->FillRectangle(progressRect, progressBrush_.Get());
            } else {
                ffui::UiEnsureSolidBrush(context, theme.accent, &progressBrush_);
                ffui::UiFillRoundedRect(context, progressRect, progressBrush_.Get(), ffui::UiMetrics::kRadiusSmall);
            }
        } else {
            const float phase = ffui::SystemAnimationsEnabled()
                ? static_cast<float>((GetTickCount64() % 1200) / 1200.0)
                : 0.5f;
            ffui::DrawUiProgressSurface(
                context,
                D2D1::RectF(0, statusTop + kStatusHeight - kProgressHeight, sceneWidth, statusTop + kStatusHeight),
                -1.0f, phase, theme, highContrast, &detailsStateBrushes_);
        }
    }
    std::wstring statusText = status;
    if (!statusNotice_.empty() && GetTickCount64() < statusNoticeUntilMs_) {
        statusText = statusNotice_ + L"  \u2022  " + status;
    }
    const D2D1_RECT_F statusRect = D2D1::RectF(10, statusTop, statusRightLimit, sceneHeight);
    const float statusWidth = statusRect.right - statusRect.left;
    if (statusWidth <= 0.0f) {
        statusLineLayout_.Reset();
        statusLineText_.clear();
        statusLineWidth_ = 0.0f;
    } else if (statusLineLayout_ == nullptr || statusLineText_ != statusText || statusLineWidth_ != statusWidth) {
        statusLineLayout_.Reset();
        UiCreateSingleLineTextLayout(renderer_.DWriteFactory(), detailsTextFormat_.Get(), statusText.c_str(),
            static_cast<UINT32>(statusText.size()), statusWidth, statusRect.bottom - statusRect.top,
            &statusLineLayout_);
        statusLineText_ = statusText;
        statusLineWidth_ = statusWidth;
    }
    if (statusLineLayout_ && statusWidth > 0.0f) {
        context->DrawTextLayout(D2D1::Point2F(statusRect.left, statusRect.top), statusLineLayout_.Get(),
            detailsTextBrush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    }
}


void WindowShell::EnsureColumnVisible(int columnIndex, float viewportWidth) {
    EnsurePaneColumnVisible(columnView_.ActivePane(), columnIndex, viewportWidth);
}

void WindowShell::EnsurePaneColumnVisible(int pane, int columnIndex, float viewportWidth) {
    if (viewportWidth <= 0.0f || columnIndex < 0 || pane < 0 ||
        pane >= (columnView_.IsDualPane() ? 2 : 1) || columnView_.IsPaneHome(pane)) return;
    const uint64_t now = GetTickCount64();
    if (columnView_.IsDualPane()) {
        const float paneWidth = viewportWidth / 2.0f;
        const float paneScroll = pane == 0 ? scrollAnim_.Value()
            : (scrollAnim2_.IsAnimating() ? scrollAnim2_.Value() : columnView_.ScrollOffset2());
        const float target = ColumnRevealScrollOffset(columnIndex, ColumnView::kColumnWidth,
            columnView_.PaneContentWidth(pane), paneWidth, paneScroll);
        if (pane == 0) scrollAnim_.AnimateTo(target, kUiAnimationDefaultMs, now);
        else {
            if (!scrollAnim2_.IsAnimating()) scrollAnim2_.Snap(columnView_.ScrollOffset2());
            scrollAnim2_.AnimateTo(target, kUiAnimationDefaultMs, now);
        }
    } else {
        const float target = ColumnRevealScrollOffset(columnIndex, ColumnView::kColumnWidth,
            columnView_.ContentWidth(), viewportWidth, scrollAnim_.Value());
        scrollAnim_.AnimateTo(target, kUiAnimationDefaultMs, now);
    }
    HandleAnimationTimer(true);
}

void WindowShell::ReconcileBrowseInteraction(bool revealFocusedColumn) {
    if (!columnView_.UiaBrowseContentActive()) return;
    navigationWorkspace_.ActivatePane(static_cast<size_t>(columnView_.ActivePane()));
    RefreshSelectionPresentation();
    // Home has no filesystem columns and its empty path never reaches Navigate.
    if (revealFocusedColumn && !columnView_.IsPaneHome(columnView_.ActivePane())) {
        EnsureColumnVisible(columnView_.FocusedColumnIndex(), NavigationViewportWidth());
    }
    const std::wstring activePath = columnView_.ActivePanePath();
    if (!activePath.empty() && activePath != navigationWorkspace_.ActiveContext().currentPath) {
        navigationWorkspace_.Navigate(activePath);
    }
    navigationChrome_.Refresh();
    RequestRepaint();
}

LRESULT WindowShell::HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_PARENTNOTIFY:
            if (LOWORD(wParam) == WM_CREATE) {
                const HWND child = reinterpret_cast<HWND>(lParam);
                if (child != nullptr && GetParent(child) == hwnd) {
                    // original-vision-journey-recovery: stable z-order alone
                    // does not clip native workspace paints under the palette.
                    // Apply the sibling paint contract to future children too.
                    const LONG_PTR style = GetWindowLongPtrW(child, GWL_STYLE);
                    SetWindowLongPtrW(child, GWL_STYLE, style | WS_CLIPSIBLINGS);
                }
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);

#ifdef _DEBUG
        case WM_COPYDATA: {
            const auto* request = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
            if (request == nullptr || request->dwData != ffui::kSelectionDiagnosticsQuery ||
                wParam == 0 || request->cbData != 0) {
                return DefWindowProcW(hwnd, message, wParam, lParam);
            }
            const std::wstring payload = FormatSelectionProbeState(columnView_.CurrentSelectionDiagnostics());
            COPYDATASTRUCT response{};
            response.dwData = ffui::kSelectionDiagnosticsResponse;
            response.cbData = static_cast<DWORD>((payload.size() + 1) * sizeof(wchar_t));
            response.lpData = const_cast<wchar_t*>(payload.c_str());
            SendMessageW(reinterpret_cast<HWND>(wParam), WM_COPYDATA,
                         reinterpret_cast<WPARAM>(hwnd), reinterpret_cast<LPARAM>(&response));
            return TRUE;
        }
#endif
        case WM_SIZE: {
            if (inlineRename_ != nullptr) FinishInlineRename(false);
            const UINT width = LOWORD(lParam);
            const UINT height = HIWORD(lParam);
            renderer_.Resize(width, height);
            if (wParam != SIZE_MINIMIZED && width > 0 && height > 0) {
                UpdateResponsiveSidebar(static_cast<float>(width) / CurrentDpiScale());
            }
            navigationChrome_.Reposition();
            navigationSidebar_.Reposition();
            const auto shellLayout = CurrentShellLayout();
            searchPanel_.Reposition(shellLayout.contentRect);
            storageAnalysis_.Reposition(shellLayout.contentRect);
            // Palette last so its HWND_TOP overlay stays above Search/Storage.
            commandPalette_.Reposition();
            RequestRepaint();
            return 0;
        }

        case WM_DPICHANGED: {
            const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                         suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
            // Size the swap chain from the new CLIENT rect, never from the
            // suggested window rect: the window rect includes non-client
            // chrome, so a composition swap chain sized from it overflows the
            // client area after a DPI change and clips the bottom of the
            // scene (status bar) off the visible surface. SetWindowPos above
            // raises WM_SIZE with this same client size; the explicit read
            // keeps the resize correct regardless of message coalescing.
            RECT clientAfterDpi{};
            GetClientRect(hwnd, &clientAfterDpi);
            const UINT clientWidthPx = static_cast<UINT>((std::max)(0L, clientAfterDpi.right - clientAfterDpi.left));
            const UINT clientHeightPx = static_cast<UINT>((std::max)(0L, clientAfterDpi.bottom - clientAfterDpi.top));
            renderer_.Resize(clientWidthPx, clientHeightPx);
            UpdateResponsiveSidebar(static_cast<float>(clientWidthPx) / CurrentDpiScale());
            navigationChrome_.OnDpiChanged();
            navigationSidebar_.OnDpiChanged();
            searchPanel_.OnDpiChanged();
            storageAnalysis_.OnDpiChanged();
            commandPalette_.OnDpiChanged();
            settingsDialog_.OnDpiChanged();
            const auto shellLayout = CurrentShellLayout();
            searchPanel_.Reposition(shellLayout.contentRect);
            storageAnalysis_.Reposition(shellLayout.contentRect);
            commandPalette_.Reposition();
            // Type icons and thumbnails are bitmap-resolution-dependent; drop
            // the cached bitmaps so they re-resolve at the new DPI scale.
            if (iconCache_) {
                iconCache_->Flush();
            }
            if (thumbnailCache_) {
                thumbnailCache_->Flush();
            }
            RequestRepaint();
            return 0;
        }

        // semantic-uia-core-surfaces 2.5: WM_GETOBJECT integration -- the
        // custom Column View / Home surface answers UIAutomationCore's
        // provider request with its fragment root (design D2).
        case WM_GETOBJECT: {
            if (static_cast<LONG>(lParam) == UiaRootObjectId) {
                static thread_local int serving = 0;
                if (!uiaReady_ || serving > 0 || UiaHostQueryGuard::Active(hwnd)) {
                    return DefWindowProcW(hwnd, message, wParam, lParam);
                }
                ++serving;
                LRESULT result = 0;
                Microsoft::WRL::ComPtr<IRawElementProviderFragmentRoot> root =
                    columnView_.UiaRootProvider(hwnd);
                if (root != nullptr) {
                    Microsoft::WRL::ComPtr<IRawElementProviderSimple> simple;
                    if (SUCCEEDED(root.As(&simple)) && simple != nullptr) {
                        uiaProviderHandedOut_ = true;
                        result = UiaReturnRawElementProvider(hwnd, wParam, lParam, simple.Get());
                    }
                }
                --serving;
                return result;
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        // semantic-uia-core-surfaces 2.5: real keyboard-focus ownership of the
        // main window, projected into HasKeyboardFocus by the providers.
        case WM_SETFOCUS: {
            columnView_.SetUiaKeyboardFocusOwned(true);
            // ui-overhaul phase 3: re-check the clipboard on activation so a cut
            // ghost left over an external clipboard change clears immediately.
            SyncCutGhost();
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_KILLFOCUS: {
            columnView_.SetUiaKeyboardFocusOwned(false);
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_THEMECHANGED:
            ApplyTheme();
            return 0;

        case WM_SETTINGCHANGE:
            ApplyTheme();
            navigationWorkspace_.ReResolveKnownFolders();
            navigationSidebar_.Refresh();
            RefreshHomeData(); // quick-access-home 5.5: known folders may have changed
            return 0;

        case WM_PAINT: {
            PAINTSTRUCT paint{};
            BeginPaint(hwnd, &paint);
            Render();
            EndPaint(hwnd, &paint);
            return 0;
        }

        case WM_APP_REPAINT:
            RequestRepaint();
            return 0;

        case WM_APP_SNAPSHOT_UPDATED: {
            snapshotRefreshPosted_ = false;
            // Folder aggregates are derived from the published projection,
            // so a new snapshot generation must not reuse the old Details
            // result even when the selected folder keeps the same identity.
            aggregateRequest_.Invalidate();
            pendingAggregatePath_.clear();
            pendingAggregateComplete_ = true;
            const auto selectionBeforeSnapshot = columnView_.CurrentSelection();
            {
                const uint64_t generation = pendingSnapshotGeneration_.exchange(0);
                columnView_.OnSnapshotUpdated(generation);
            }
            // A path activation can install a pending selection before the
            // asynchronous directory snapshot arrives.  OnSnapshotUpdated
            // materializes that row, but no pointer/keyboard event follows to
            // refresh Details; detect that model transition here so preview
            // requests cannot remain in the shell-resolved Loading state.
            if (!PreviewSelectionEquivalent(selectionBeforeSnapshot, columnView_.CurrentSelection())) {
                RefreshSelectionPresentation();
            }
            searchPanel_.OnSnapshotUpdated();
            storageAnalysis_.OnSnapshotUpdated();
            RequestRepaint();
            if (pendingSnapshotGeneration_.load() != 0 && !snapshotRefreshPosted_.exchange(true)) {
                PostMessageW(hwnd_, WM_APP_SNAPSHOT_UPDATED, 0, 0);
            }
            return 0;
        }

        case WM_APP_ENGINE_STATUS: {
            // wParam carries the EngineConnectionState; lParam is the
            // privileged-path-active flag fanned out to the index-dependent
            // surfaces. Keep all ColumnView model work on the owner thread:
            // this message is posted by EngineClient's management thread.
            const EngineConnectionState state = static_cast<EngineConnectionState>(wParam);
            const bool connectionChanged = engineConnectionState_ != state;
            engineConnectionState_ = state;
            if (connectionChanged) {
                aggregateRequest_.Invalidate();
                pendingAggregatePath_.clear();
            }
            columnView_.OnEngineConnectionState(state);
            searchPanel_.OnEngineConnectionState(state);
            if (state == EngineConnectionState::Connected) {
                // A restarted engine owns a fresh snapshot mapping. Replay
                // the visible columns so reconnects cannot leave the browser
                // showing empty/stale columns indefinitely.
                columnView_.RefreshAllColumns();
            }
            engineActive_ = lParam != 0;
            searchPanel_.SetEngineActive(engineActive_);
            settingsDialog_.SetEngineActive(engineActive_);
            storageAnalysis_.SetEngineActive(engineActive_);
            if (state == EngineConnectionState::Unavailable) {
                // First-run clarity: a rejected/unlaunchable engine (e.g. the
                // fail-closed unsigned-engine rejection in default builds) must
                // not read as a perpetual silent "Refreshing…". Messaging only
                // -- the fail-closed security boundary is never weakened.
                ShowStatusNotice(
                    L"Indexing enhancement unavailable in this configuration — browsing still works.");
            }
            RequestRepaint();
            return 0;
        }

        case WM_APP_SEARCH_COMPLETE:
            searchPanel_.HandleCompletion(lParam);
            return 0;

        case WM_APP_COLUMNVIEW_BROWSE_ACTION: {
            if (lParam == 0) return 0;
            const auto& request = *reinterpret_cast<const UiaBrowseActionRequest*>(lParam);
            if (!columnView_.HandleUiaBrowseAction(request)) return 0;
            // column-uia-identity-dispatch: owner-thread mutations must also
            // run the same visible navigation/preview/reveal boundary as input.
            if (request.kind == UiaBrowseActionKind::ScrollItem) {
                EnsurePaneColumnVisible(request.pane, request.column, NavigationViewportWidth());
                RequestRepaint();
            } else if (request.kind != UiaBrowseActionKind::FocusRoot) {
                if (request.kind == UiaBrowseActionKind::FocusItem) {
                    columnView_.EnsureFocusedItemVisible(CurrentShellLayout().details.viewportHeightDip);
                }
                ReconcileBrowseInteraction(true);
            }
            return 1;
        }

        case WM_APP_COLUMNVIEW_HOME_ACTION:
            return lParam != 0 && columnView_.HandleUiaHomeAction(
                *reinterpret_cast<const UiaHomeActionRequest*>(lParam)) ? 1 : 0;

        case WM_APP_INDEXED_SEARCH_COMPLETE:
            searchPanel_.HandleIndexedCompletion(lParam);
            return 0;

        case WM_TIMER:
            if (wParam == kWorkspaceSaveTimer) {
                navigationWorkspace_.FlushState();
                // Transient status/operation notices carry a wall-clock deadline;
                // without a repaint at expiry the text would linger on screen
                // until the next unrelated invalidation. This timer already
                // ticks at 500 ms, so piggyback instead of adding a new timer.
                if (!statusNotice_.empty() && GetTickCount64() >= statusNoticeUntilMs_) {
                    statusNotice_.clear();
                    statusNoticeUntilMs_ = 0;
                    RequestRepaint();
                }
                return 0;
            }
            if (wParam == kUiScrollAnimTimer) {
                const uint64_t now = GetTickCount64();
                lastAnimTickMs_ = now;
                scrollAnim_.Tick(now);
                const bool wasAnimating2 = scrollAnim2_.IsAnimating();
                scrollAnim2_.Tick(now);
                // Flush the settled pane-1 offset exactly once; Render only
                // syncs ColumnView's offset mid-flight so idle/restored state
                // survives without an animation running.
                if (wasAnimating2 && !scrollAnim2_.IsAnimating()) {
                    columnView_.SetScrollOffset2(scrollAnim2_.Value());
                }
                RequestRepaint();
                // Keep the timer alive only while an animation is in flight
                // (scroll, hover, or the theme cross-fade); once everything
                // settles it must not run while idle.
                if (!crossFadeActive_ && !scrollAnim_.IsAnimating() && !scrollAnim2_.IsAnimating() && !columnView_.HoverAnimating()) {
                    HandleAnimationTimer(false);
                }
                return 0;
            }
            if (searchPanel_.HandleTimer(wParam)) return 0;
            return DefWindowProcW(hwnd, message, wParam, lParam);

        case WM_NOTIFY: {
            if (searchPanel_.HandleNotify(lParam)) return 0;
            if (storageAnalysis_.HandleNotify(lParam)) return 0;
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_DRAWITEM:
            if (storageAnalysis_.HandleDrawItem(lParam)) return TRUE;
            if (commandPalette_.HandleDrawItem(lParam)) return TRUE;
            if (searchPanel_.HandleDrawItem(lParam)) return TRUE;
            return DefWindowProcW(hwnd, message, wParam, lParam);

        case WM_CTLCOLORSTATIC: {
            HDC dc = reinterpret_cast<HDC>(wParam);
            if (ffui::UiSystemHighContrast()) {
                SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
                SetBkColor(dc, GetSysColor(COLOR_WINDOW));
                return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
            }
            const UiTheme theme = GetUiTheme(darkTheme_);
            SetTextColor(dc, ToColorRef(theme.text));
            SetBkColor(dc, ToColorRef(theme.background));
            if (windowBgBrush_ == nullptr) {
                windowBgBrushColor_ = ToColorRef(theme.background);
                windowBgBrush_ = CreateSolidBrush(windowBgBrushColor_);
            }
            return reinterpret_cast<LRESULT>(windowBgBrush_ != nullptr ? windowBgBrush_
                                                                       : GetSysColorBrush(COLOR_WINDOW));
        }

        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX: {
            if (message == WM_CTLCOLOREDIT && inlineRename_ != nullptr &&
                reinterpret_cast<HWND>(lParam) == inlineRename_) {
                HDC dc = reinterpret_cast<HDC>(wParam);
                if (ffui::UiSystemHighContrast()) {
                    SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
                    SetBkColor(dc, GetSysColor(COLOR_WINDOW));
                    return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
                }
                if (inlineRenameBgBrush_ != nullptr) {
                    const UiTheme theme = GetUiTheme(darkTheme_);
                    SetTextColor(dc, ToColorRef(theme.text));
                    SetBkColor(dc, ToColorRef(theme.surfaceElevated));
                    return reinterpret_cast<LRESULT>(inlineRenameBgBrush_);
                }
            }
            const LRESULT paletteBrush = commandPalette_.HandleCtlColor(message, wParam, lParam);
            if (paletteBrush != 0) return paletteBrush;
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_APP_PREVIEW_READY:
            RequestRepaint();
            return 0;

        case WM_APP_ICON_READY:
        case WM_APP_THUMBNAIL_READY:
            RequestRepaint();
            return 0;

        case WM_APP_DRIVES_READY: {
            std::unique_ptr<std::vector<DriveMetadata>> drives(
                reinterpret_cast<std::vector<DriveMetadata>*>(lParam));
            if (drives) {
                driveMetadata_ = std::move(*drives);
                navigationSidebar_.SetDriveMetadata(driveMetadata_);
                columnView_.SetDriveMetadata(driveMetadata_);
                RequestRepaint();
            }
            return 0;
        }

        case WM_APP_ARCHIVE_DONE: {
            std::unique_ptr<ArchiveOperationResult> res(
                reinterpret_cast<ArchiveOperationResult*>(lParam));
            if (res) {
                ShowStatusNotice(res->summary);
                columnView_.RefreshActiveColumn();
                RequestRepaint();
            }
            return 0;
        }

        case WM_APP_PRERELEASE_QUICKLOOK: {
            const auto preReleaseState = FindPreReleaseState(this);
            if (!preReleaseState || preReleaseState->shuttingDown.load(std::memory_order_acquire)) {
                return 0;
            }
            std::vector<std::wstring> paths;
            {
                std::lock_guard<std::mutex> lock(preReleaseState->mutex);
                const auto it = preReleaseState->pendingQuickLook.find(static_cast<uintptr_t>(lParam));
                if (it != preReleaseState->pendingQuickLook.end()) {
                    paths = std::move(it->second);
                    preReleaseState->pendingQuickLook.erase(it);
                }
            }
            if (!paths.empty()) {
                quickLook_.CloseIfMatchingPaths(paths);
            }
            return 0;
        }

        case WM_DEVICECHANGE:
            RefreshDriveMetadataAsync();
            navigationSidebar_.Refresh();
            return DefWindowProcW(hwnd, message, wParam, lParam);

        case WM_APP_UNAVAILABLE_VOLUMES: {
            std::unique_ptr<std::vector<ffprotocol::UnavailableVolumeRecord>> records(
                reinterpret_cast<std::vector<ffprotocol::UnavailableVolumeRecord>*>(lParam));
            if (!records || records->empty()) {
                MessageBoxW(hwnd_, L"There are no unavailable drives with retained index data.",
                            L"Forget unavailable drive", MB_OK | MB_ICONINFORMATION);
                return 0;
            }

            HMENU choices = CreatePopupMenu();
            if (choices == nullptr) {
                return 0;
            }
            const size_t visibleCount = (std::min)(records->size(), kMaxForgetDriveMenuItems);
            for (size_t i = 0; i < visibleCount; ++i) {
                const std::wstring label = FormatUnavailableVolume((*records)[i]);
                AppendMenuW(choices, MF_STRING, kForgetDriveCommandBase + static_cast<UINT>(i), label.c_str());
            }
            RECT windowRect{};
            GetWindowRect(hwnd_, &windowRect);
            const UINT command = TrackPopupMenu(
                choices, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                (windowRect.left + windowRect.right) / 2, (windowRect.top + windowRect.bottom) / 2,
                0, hwnd_, nullptr);
            DestroyMenu(choices);
            if (command < kForgetDriveCommandBase
                || command >= kForgetDriveCommandBase + static_cast<UINT>(visibleCount)) {
                return 0;
            }

            const auto selected = (*records)[static_cast<size_t>(command - kForgetDriveCommandBase)];
            const std::wstring prompt = L"Permanently remove this unavailable drive's retained index data?\n\n"
                + FormatUnavailableVolume(selected) + L"\n\nThe drive itself will not be modified.";
            if (MessageBoxW(hwnd_, prompt.c_str(), L"Forget unavailable drive",
                            MB_OKCANCEL | MB_DEFBUTTON2 | MB_ICONWARNING) != IDOK) {
                return 0;
            }
            engineClient_.ForgetUnavailableVolume(selected.volumeRowId, [this](auto result) {
                auto owned = std::make_unique<ffprotocol::ForgetUnavailableVolumeResultPayload>(result);
                const HWND target = hwnd_;
                if (target != nullptr
                    && PostMessageW(target, WM_APP_FORGET_VOLUME_RESULT, 0,
                                    reinterpret_cast<LPARAM>(owned.get()))) {
                    owned.release();
                }
            });
            return 0;
        }

        case WM_APP_FORGET_VOLUME_RESULT: {
            std::unique_ptr<ffprotocol::ForgetUnavailableVolumeResultPayload> result(
                reinterpret_cast<ffprotocol::ForgetUnavailableVolumeResultPayload*>(lParam));
            if (!result) {
                return 0;
            }
            const wchar_t* messageText = L"The retained index data could not be removed.";
            UINT icon = MB_ICONERROR;
            switch (result->status) {
                case ffprotocol::ForgetUnavailableVolumeStatus::Removed:
                    messageText = L"The unavailable drive's retained index data was removed.";
                    icon = MB_ICONINFORMATION;
                    break;
                case ffprotocol::ForgetUnavailableVolumeStatus::NotFound:
                    messageText = L"That unavailable drive is no longer present in the index.";
                    icon = MB_ICONINFORMATION;
                    break;
                case ffprotocol::ForgetUnavailableVolumeStatus::VolumeAvailable:
                    messageText = L"The drive is currently available and cannot be forgotten.";
                    icon = MB_ICONWARNING;
                    break;
                case ffprotocol::ForgetUnavailableVolumeStatus::Failed:
                    break;
            }
            MessageBoxW(hwnd_, messageText, L"Forget unavailable drive", MB_OK | icon);
            return 0;
        }

        case WM_APP_FOLDER_AGGREGATE: {
            // allocated-size-storage-accuracy 6.3: the posted payload is the
            // additive V2 shape (logical + allocated + completeness pair).
            auto* payload = reinterpret_cast<ffprotocol::FolderAggregateResultV2Payload*>(lParam);
            if (!payload) {
                return 0;
            }
            // Stale-result gating: only accept the response that matches the
            // request the UI still considers current.
            if (aggregateRequest_.Accepts(payload->requestId)) {
                if (payload->status != ffprotocol::FolderAggregateStatus::Resolved &&
                    payload->status != ffprotocol::FolderAggregateStatus::Pending &&
                    !pendingAggregatePath_.empty()) {
                    const auto snapshot = engineClient_.ReadSnapshot();
                    if (snapshot && ffui::FindSnapshotDirectory(*snapshot, pendingAggregatePath_) != nullptr) {
                        const auto agg = ffui::AggregateSnapshotDirectory(*snapshot, pendingAggregatePath_);
                        pendingAggregateStatus_ = ffprotocol::FolderAggregateStatus::Resolved;
                        pendingAggregateItemCount_ = agg.itemCount;
                        pendingAggregateTotalSize_ = agg.totalSizeBytes;
                        pendingAggregateAllocatedSize_ = agg.totalAllocatedSizeBytes;
                        pendingAggregateAllocatedKnownCount_ = agg.allocatedBytesKnownCount;
                        pendingAggregateAllocatedTotalCount_ = agg.allocatedBytesTotalCount;
                        pendingAggregateComplete_ = agg.complete;
                        delete payload;
                        RequestRepaint();
                        return 0;
                    }
                }
                pendingAggregateStatus_ = payload->status;
                pendingAggregateItemCount_ = payload->itemCount;
                pendingAggregateTotalSize_ = payload->totalSizeBytes;
                pendingAggregateAllocatedSize_ = payload->totalAllocatedSizeBytes;
                pendingAggregateAllocatedKnownCount_ = payload->allocatedBytesKnownCount;
                pendingAggregateAllocatedTotalCount_ = payload->allocatedBytesTotalCount;
                pendingAggregateComplete_ = true;
                RequestRepaint();
            }
            delete payload;
            return 0;
        }

        case WM_APP_STORAGE_AGGREGATE: {
            storageAnalysis_.HandleCompletion(lParam);
            return 0;
        }

        case WM_APP_STORAGE_RANKING:
            storageAnalysis_.HandleRankingCompletion(lParam);
            return 0;

        case WM_APP_TREEMAP_AGGREGATE:
            storageAnalysis_.HandleTreemapCompletion(lParam);
            return 0;

        case WM_APP_TREEMAP_NAVIGATE:
            // semantic-treemap-uia 11.x: a UIA Invoke marshaled from a
            // UIAutomationCore worker thread; the value-only payload is
            // re-validated against current state on this (UI) thread.
            storageAnalysis_.HandleTreemapUiaNavigate(lParam);
            return 0;

        case WM_APP_FILE_OPERATION_CONFLICT: {
            // The worker posts a heap shared_ptr so the question stays alive
            // even when Stop()/WM_DESTROY runs inside the dialog's nested
            // message pump (close-file-ops-conflict-lifetime-and-outcome-truth D1).
            std::unique_ptr<FileOperationConflictQuestionRef> posted(
                reinterpret_cast<FileOperationConflictQuestionRef*>(lParam));
            if (!posted || !*posted) return 0;
            const FileOperationConflictQuestionRef question = *posted;
            const ConflictDecision decision = ShowConflictDialog(hwnd_, question->source, question->destination);
            {
                std::lock_guard lock(question->mutex);
                question->decision = decision;
                question->answered = true;
            }
            question->answeredCondition.notify_one();
            return 0;
        }

        case WM_APP_FILE_OPERATION_AVAILABILITY:
            if (commandPalette_.Visible()) commandPalette_.UpdateContext(CurrentCommandContext());
            return 0;

        case WM_APP_FILE_OPERATION_EVENT: {
            std::unique_ptr<FileOperationEvent> event(reinterpret_cast<FileOperationEvent*>(lParam));
            if (!event) return 0;
            // Progress cannot change availability; avoid rebuilding a potentially
            // large selection and clipboard context for every presentation tick.
            if (event->kind != FileOperationEventKind::Progress && commandPalette_.Visible()) {
                commandPalette_.UpdateContext(CurrentCommandContext());
            }
            if (event->kind == FileOperationEventKind::Queued || event->kind == FileOperationEventKind::Started) {
                SetWindowTextW(hwnd_, event->kind == FileOperationEventKind::Queued ? L"FastFiles — operation queued" : L"FastFiles — operation in progress");
                fileOpInProgress_ = true;
                fileOpProgress_ = 0.0f;
                // An operation is genuinely outstanding: Escape may cancel it.
                fileOpOutstanding_ = true;
                RequestRepaint();
            } else if (event->kind == FileOperationEventKind::Progress) {
                std::wstring notice = L"Working\u2026 " + std::to_wstring(event->percent) + L"%";
                if (!event->currentItem.empty()) notice += L" \u2022 " + event->currentItem;
                ShowStatusNotice(notice);
                fileOpProgress_ = std::clamp(static_cast<float>(event->percent) / 100.0f, 0.0f, 1.0f);
                RequestRepaint();
            } else if (event->kind == FileOperationEventKind::Completed || event->kind == FileOperationEventKind::Cancelled) {
                // The operation is no longer outstanding; Escape must not claim
                // Keep fileOpOutstanding_ aligned with live worker queue state
                // when back-to-back operations are queued (FF-P2-09).
                fileOpOutstanding_ = fileOperations_.HasOutstandingWork();
                // FF-P1-13: clear Cut clipboard only after Move actually completes
                // and only if the clipboard sequence has not changed in the meantime.
                if (event->clearsCutClipboard && event->kind == FileOperationEventKind::Completed &&
                    event->completed > 0 && event->failures.empty() &&
                    (event->cutClipboardSequence == 0 || GetClipboardSequenceNumber() == event->cutClipboardSequence)) {
                    WriteClipboardPerformedDropEffect(DROPEFFECT_MOVE, event->cutClipboardSequence);
                    clipboardPaths_.clear();
                    clipboardIsCut_ = false;
                    clipboardSequenceNumber_ = 0;
                    SyncCutGhost();
                    if (TryOpenClipboard(hwnd_)) {
                        EmptyClipboard();
                        CloseClipboard();
                    }
                }
                if (event->undoToken != 0) {
                    auto it = pendingUndos_.find(event->undoToken);
                    if (it != pendingUndos_.end()) {
                        if (event->kind == FileOperationEventKind::Cancelled && event->completed == 0) {
                            operationHistory_.Push(std::move(it->second));
                        }
                        pendingUndos_.erase(it);
                    }
                }
                bool preservePriorFailures = event->preservePriorFailures;
                if (!pendingPreservePriorFailures_.empty()) {
                    preservePriorFailures = preservePriorFailures || pendingPreservePriorFailures_.front();
                    pendingPreservePriorFailures_.pop_front();
                }
                RetainLastOperationFailures(lastOperationFailures_, *event, preservePriorFailures);
                std::wstring title = event->kind == FileOperationEventKind::Cancelled ? L"FastFiles — cancelled" : L"FastFiles — complete";
                if (!event->failures.empty()) {
                    title = event->kind == FileOperationEventKind::Cancelled
                        ? L"FastFiles — stopped with errors" : L"FastFiles — complete with errors";
                }
                title += L" — " + std::to_wstring(event->completed) + L" of " + std::to_wstring(event->total);
                if (event->skipped > 0) title += L" — " + std::to_wstring(event->skipped) + L" skipped";
                title += L" — " + std::to_wstring(event->failures.size()) + L" failed";
                if (!event->failures.empty()) {
                    title += L" (first: " + event->failures.front().path + L")";
                }
                SetWindowTextW(hwnd_, title.c_str());
                // ui-overhaul phase 8: completion, cancellation, and failure
                // also ride the non-modal status line, so an outcome is never
                // visible only in the window title. Failures stay actionable
                // through the existing last-operation-errors surface.
                if (!event->failures.empty()) {
                    std::wstring firstDetails;
                    for (const auto& failure : event->failures) {
                        if (!failure.details.empty()) {
                            firstDetails = failure.details;
                            break;
                        }
                    }
                    std::wstring notice = std::to_wstring(event->failures.size()) + L" of " +
                                          std::to_wstring(event->total) +
                                          L" item(s) failed. ";
                    if (!firstDetails.empty()) {
                        notice += firstDetails + L". ";
                    }
                    if (event->kind == FileOperationEventKind::Cancelled) {
                        notice += L"Operation stopped. ";
                    }
                    notice += L"Right-click for last operation errors.";
                    ShowStatusNotice(notice);
                } else if (event->kind == FileOperationEventKind::Cancelled) {
                    ShowStatusNotice(L"Cancelled after " + std::to_wstring(event->completed) + L" of " +
                                     std::to_wstring(event->total) + L" item(s).");
                } else if (event->skipped > 0) {
                    // Skipped items are a user decision, not a failure: an
                    // all-skip batch must not read as "0 item(s) completed".
                    ShowStatusNotice(std::to_wstring(event->completed) + L" item(s) completed, " +
                                     std::to_wstring(event->skipped) + L" skipped.");
                } else {
                    ShowStatusNotice(std::to_wstring(event->completed) + L" item(s) completed.");
                }
                if (event->reversibleOperation) {
                    auto& reversible = *event->reversibleOperation;
                    if (reversible.kind == ReversibleOperationKind::Rename) {
                        if (reversible.paths.size() == 1) {
                            operationHistory_.PushRename(std::move(reversible.paths.front().originalPath),
                                                         std::move(reversible.paths.front().resultingPath));
                        } else if (!reversible.paths.empty()) {
                            operationHistory_.Push(std::move(reversible));
                        }
                    } else if (reversible.kind == ReversibleOperationKind::Move) {
                        operationHistory_.PushMove(std::move(reversible.paths));
                    } else if (reversible.kind == ReversibleOperationKind::RecycleDelete) {
                        operationHistory_.PushRecycleDelete(std::move(reversible.paths));
                    }
                }
                if (event->operation == FileOperationKind::Restore && !event->failures.empty()) {
                    // Reflect partial success accurately: some items restored
                    // is a different message from "nothing could be restored".
                    if (event->completed > 0) {
                        MessageBoxW(hwnd_,
                                    (L"Restored " + std::to_wstring(event->completed) + L" of " +
                                     std::to_wstring(event->total) + L" item(s). " +
                                     std::to_wstring(event->failures.size()) +
                                     L" item(s) could no longer be restored from the Recycle Bin.").c_str(),
                                    L"Undo partially completed", MB_OK | MB_ICONWARNING);
                    } else {
                        MessageBoxW(hwnd_, L"The deleted item can no longer be restored. It may have been removed from the Recycle Bin.",
                                    L"Undo unavailable", MB_OK | MB_ICONWARNING);
                    }
                }
                if (!event->createdPaths.empty()) {
                    const std::filesystem::path created(event->createdPaths.front());
                    columnView_.SetPendingInlineRenamePath(created.wstring());
                    NavigateWorkspace(created.parent_path().wstring(), created.filename().wstring());
                }
                // The existing UI-to-engine control pipe has no blocking
                // request/reply path here.  Requesting affected directories
                // is deliberately best effort: it refreshes any live
                // listing while an unavailable engine cannot delay the UI.
                std::set<std::wstring, ffprotocol::CaseInsensitivePathLess> dirsToRefresh;
                if (!event->destinationDirectory.empty()) {
                    dirsToRefresh.insert(event->destinationDirectory);
                }
                for (const auto& affected : event->affectedPaths) {
                    if (affected.empty()) continue;
                    if (!event->destinationDirectory.empty() &&
                        ffprotocol::WindowsPathEqual(affected, event->destinationDirectory)) {
                        dirsToRefresh.insert(affected);
                        continue;
                    }
                    const std::wstring parent = std::filesystem::path(affected).parent_path().wstring();
                    if (!parent.empty()) dirsToRefresh.insert(parent);
                }
                for (const auto& dir : dirsToRefresh) {
                    engineClient_.RequestDirectory(dir);
                }
                fileOpInProgress_ = false;
                UpdateWindowTitle();
                columnView_.OnSnapshotUpdated();
                // ui-overhaul phase 3: a completed move/delete invalidates the
                // cut ghost for paths that no longer exist in place.
                SyncCutGhost();
                navigationChrome_.Refresh();
                RequestRepaint();
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            // Custom-rendered content handles the click itself and therefore
            // does not reach DefWindowProc's default focus activation. Keep
            // keyboard commands (F2, Delete, Enter, and pane shortcuts)
            // owned by the shell after a real pointer selection.
            SetFocus(hwnd_);
            if (storageAnalysis_.Visible() && storageAnalysis_.GetViewMode() == StorageAnalysis::ViewMode::Treemap) {
                // Treemap layout and hit-testing use DIPs, while WM mouse
                // coordinates are physical pixels.  Convert at the same
                // boundary as ColumnView so hover/click targets remain
                // aligned at 125%/150% DPI.
                const float scale = CurrentDpiScale();
                const int x = static_cast<int>(std::lround(static_cast<float>(GET_X_LPARAM(lParam)) / scale));
                const int y = static_cast<int>(std::lround(static_cast<float>(GET_Y_LPARAM(lParam)) / scale));
                if (storageAnalysis_.HandleLButtonDown(wParam, MAKELPARAM(x, y))) {
                    return 0;
                }
            }
            const auto shellLayout = CurrentShellLayout();
            const float scale = CurrentDpiScale();
            const float clientX = static_cast<float>(GET_X_LPARAM(lParam)) / scale;
            const float clientY = static_cast<float>(GET_Y_LPARAM(lParam)) / scale;
            // ui-overhaul phase 7: the collapsed details disclosure rail is a
            // real control; clicking anywhere on its strip collapses the
            // details surface entirely.
            if (!navigationWorkspace_.ActiveContext().isHomeLocation &&
                shellLayout.details.paneCollapsed && !shellLayout.detailsRect.Empty() &&
                clientX >= shellLayout.detailsRect.left && clientX <= shellLayout.detailsRect.right &&
                clientY >= shellLayout.contentRect.top && clientY <= shellLayout.contentRect.bottom) {
                detailsPaneVisible_ = false;
                RequestRepaint();
                return 0;
            }
            D2D1_POINT_2F point = D2D1::Point2F(
                static_cast<float>(GET_X_LPARAM(lParam)) / scale - shellLayout.contentRect.left,
                static_cast<float>(GET_Y_LPARAM(lParam)) / scale - shellLayout.contentRect.top);
            // Status-bar Cancel button click cancels running file ops immediately!
            if (statusBarCancelVisible_ &&
                point.x >= statusCancelBtnRect_.left && point.x <= statusCancelBtnRect_.right &&
                point.y >= statusCancelBtnRect_.top && point.y <= statusCancelBtnRect_.bottom) {
                CancelFileOperations();
                return 0;
            }
            const float viewportWidth = shellLayout.details.availableColumnWidthDip;
            const float viewportHeight = shellLayout.details.viewportHeightDip;
            if (point.x < 0.0f || point.x >= viewportWidth || point.y < 0.0f || point.y >= viewportHeight) {
                return 0;
            }
            // Column resize drag handle
            if (columnView_.BeginColumnResize(point, scrollOffset_, viewportWidth)) {
                SetCapture(hwnd_);
                return 0;
            }
            columnView_.OnMouseDown(
                point, scrollOffset_, viewportWidth,
                (GetKeyState(VK_CONTROL) & 0x8000) != 0,
                (GetKeyState(VK_SHIFT) & 0x8000) != 0);
            navigationWorkspace_.ActivatePane(static_cast<size_t>(columnView_.ActivePane()));
            dragOrigin_ = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            dragStartedInGesture_ = false;
            dragArmed_ = !columnView_.ActiveSelectionPaths().empty();
            if (!dragArmed_ && !columnView_.IsPaneHome(columnView_.ActivePane()) && point.y >= ColumnView::kBadgeHeight) {
                if (columnView_.BeginMarquee(point, scrollOffset_, viewportWidth)) {
                    SetCapture(hwnd_);
                }
            }
            ReconcileBrowseInteraction(true);
            return 0;
        }

        case WM_LBUTTONDBLCLK: {
            const auto shellLayout = CurrentShellLayout();
            const float scale = CurrentDpiScale();
            D2D1_POINT_2F point = D2D1::Point2F(
                static_cast<float>(GET_X_LPARAM(lParam)) / scale - shellLayout.contentRect.left,
                static_cast<float>(GET_Y_LPARAM(lParam)) / scale - shellLayout.contentRect.top);
            const float viewportWidth = shellLayout.details.availableColumnWidthDip;
            if (columnView_.IsOverColumnResizeEdge(point, scrollOffset_, viewportWidth)) {
                columnView_.AutoFitColumnAtEdge(point, scrollOffset_, viewportWidth);
                RequestRepaint();
                return 0;
            }
            columnView_.OnDoubleClick(point, scrollOffset_, viewportWidth);
            const auto selection = columnView_.ActiveSelectionItems();
            if (ShouldOpenSelectionOnDoubleClick(selection)) {
                InvokeCommand(L"item.open");
            }
            dragArmed_ = false;
            return 0;
        }

        case WM_SETCURSOR: {
            if (LOWORD(lParam) == HTCLIENT && !storageAnalysis_.Visible() && !searchPanel_.Visible()) {
                POINT pt{};
                GetCursorPos(&pt);
                ScreenToClient(hwnd_, &pt);
                const auto shellLayout = CurrentShellLayout();
                const float scale = CurrentDpiScale();
                D2D1_POINT_2F dipPt = D2D1::Point2F(
                    static_cast<float>(pt.x) / scale - shellLayout.contentRect.left,
                    static_cast<float>(pt.y) / scale - shellLayout.contentRect.top);
                if (columnView_.IsResizingColumn() ||
                    columnView_.IsOverColumnResizeEdge(dipPt, scrollOffset_, shellLayout.details.availableColumnWidthDip)) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                    return TRUE;
                }
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_XBUTTONDOWN: {
            const WORD xBtn = GET_XBUTTON_WPARAM(wParam);
            if (xBtn == XBUTTON1) { InvokeCommand(L"navigation.back"); return TRUE; }
            if (xBtn == XBUTTON2) { InvokeCommand(L"navigation.forward"); return TRUE; }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_MOUSEHWHEEL: {
            if (inlineRename_ != nullptr) FinishInlineRename(false);
            if (!storageAnalysis_.Visible() && !searchPanel_.Visible()) {
                const short delta = GET_WHEEL_DELTA_WPARAM(wParam);
                const auto shellLayout = CurrentShellLayout();
                const float viewportWidth = shellLayout.details.availableColumnWidthDip;
                const uint64_t now = GetTickCount64();
                const float maxScroll = (std::max)(0.0f, columnView_.ContentWidth() - viewportWidth);
                const float newScroll = std::clamp(scrollAnim_.Value() + static_cast<float>(delta) / 2.0f, 0.0f, maxScroll);
                scrollAnim_.AnimateTo(newScroll, kUiAnimationDefaultMs, now);
                HandleAnimationTimer(true);
                RequestRepaint();
                return 0;
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_CHAR: {
            if (!storageAnalysis_.Visible() && !searchPanel_.Visible() &&
                !commandPalette_.Visible() && inlineRename_ == nullptr) {
                const wchar_t ch = static_cast<wchar_t>(wParam);
                if (ch >= 33 && ch < 127 && (GetKeyState(VK_CONTROL) & 0x8000) == 0 && (GetKeyState(VK_MENU) & 0x8000) == 0) {
                    columnView_.OnChar(ch);
                    columnView_.EnsureFocusedItemVisible(CurrentShellLayout().details.viewportHeightDip);
                    RefreshSelectionPresentation();
                    RequestRepaint();
                    return 0;
                }
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_MOUSEMOVE: {
            const bool inTreemap = storageAnalysis_.Visible() && storageAnalysis_.GetViewMode() == StorageAnalysis::ViewMode::Treemap;
            if (inTreemap) {
                const float scale = CurrentDpiScale();
                const int x = static_cast<int>(std::lround(static_cast<float>(GET_X_LPARAM(lParam)) / scale));
                const int y = static_cast<int>(std::lround(static_cast<float>(GET_Y_LPARAM(lParam)) / scale));
                if (storageAnalysis_.HandleMouseMove(wParam, MAKELPARAM(x, y))) {
                    RequestRepaint();
                    return 0;
                }
            }
            if (columnView_.IsResizingColumn()) {
                const auto shellLayout = CurrentShellLayout();
                const float scale = CurrentDpiScale();
                D2D1_POINT_2F point = D2D1::Point2F(
                    static_cast<float>(GET_X_LPARAM(lParam)) / scale - shellLayout.contentRect.left,
                    static_cast<float>(GET_Y_LPARAM(lParam)) / scale - shellLayout.contentRect.top);
                columnView_.UpdateColumnResize(point);
                RequestRepaint();
                return 0;
            }
            if (columnView_.IsMarqueeActive()) {
                const auto shellLayout = CurrentShellLayout();
                const float scale = CurrentDpiScale();
                D2D1_POINT_2F point = D2D1::Point2F(
                    static_cast<float>(GET_X_LPARAM(lParam)) / scale - shellLayout.contentRect.left,
                    static_cast<float>(GET_Y_LPARAM(lParam)) / scale - shellLayout.contentRect.top);
                columnView_.UpdateMarquee(point, scrollOffset_, shellLayout.details.availableColumnWidthDip);
                RefreshSelectionPresentation();
                RequestRepaint();
                return 0;
            }
            if (dragArmed_ && (wParam & MK_LBUTTON) != 0 &&
                (std::abs(GET_X_LPARAM(lParam) - dragOrigin_.x) >= GetSystemMetrics(SM_CXDRAG) ||
                 std::abs(GET_Y_LPARAM(lParam) - dragOrigin_.y) >= GetSystemMetrics(SM_CYDRAG))) {
                dragArmed_ = false;
                dragStartedInGesture_ = true;
                const std::vector<std::wstring> selection = columnView_.ActiveSelectionPaths();
                ExecuteFileDragOut(selection, static_cast<DWORD>(wParam));
                dragStartedInGesture_ = false;
                return 0;
            }
            // Route hover into the column view (paint-only; hit-testing is
            // unchanged) so rows can animate a hover overlay. TME_LEAVE is
            // re-armed so the leave that must cancel the hover is observed.
            if (!inTreemap) {
                const auto shellLayout = CurrentShellLayout();
                const float scale = CurrentDpiScale();
                D2D1_POINT_2F point = D2D1::Point2F(
                    static_cast<float>(GET_X_LPARAM(lParam)) / scale - shellLayout.contentRect.left,
                    static_cast<float>(GET_Y_LPARAM(lParam)) / scale - shellLayout.contentRect.top);
                const float viewportWidth = shellLayout.details.availableColumnWidthDip;
                if (point.x < 0.0f || point.x >= viewportWidth || point.y < 0.0f) {
                    columnView_.OnMouseLeave();
                    return 0;
                }
                columnView_.OnMouseMove(point, scrollOffset_, viewportWidth);
                if (columnView_.HoverAnimating()) {
                    HandleAnimationTimer(true);
                }
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
                TrackMouseEvent(&tme);
                RequestRepaint();
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        case WM_MOUSELEAVE: {
            columnView_.OnMouseLeave();
            if (columnView_.HoverAnimating()) {
                HandleAnimationTimer(true);
            }
            RequestRepaint();
            return 0;
        }

        case WM_LBUTTONUP: {
            if (columnView_.IsResizingColumn()) {
                columnView_.EndColumnResize();
                ReleaseCapture();
                RequestRepaint();
                return 0;
            }
            if (columnView_.IsMarqueeActive()) {
                columnView_.EndMarquee();
                ReleaseCapture();
                RefreshSelectionPresentation();
                RequestRepaint();
                return 0;
            }
            const bool dragged = dragStartedInGesture_;
            dragArmed_ = false;
            dragStartedInGesture_ = false;
            columnView_.OnLeftMouseUp(dragged);
            if (!dragged) {
                ReconcileBrowseInteraction(false);
            }
            return 0;
        }

        case WM_RBUTTONDOWN: {
            SetFocus(hwnd_);
            if (storageAnalysis_.Visible() || searchPanel_.Visible()) {
                return 0;
            }
            const auto shellLayout = CurrentShellLayout();
            const float scale = CurrentDpiScale();
            D2D1_POINT_2F point = D2D1::Point2F(
                static_cast<float>(GET_X_LPARAM(lParam)) / scale - shellLayout.contentRect.left,
                static_cast<float>(GET_Y_LPARAM(lParam)) / scale - shellLayout.contentRect.top);
            const float viewportWidth = shellLayout.details.availableColumnWidthDip;
            const float viewportHeight = shellLayout.details.viewportHeightDip;
            if (point.x < 0.0f || point.x >= viewportWidth || point.y < 0.0f || point.y >= viewportHeight) {
                return 0;
            }
            columnView_.OnRightMouseDown(point, scrollOffset_, viewportWidth);
            navigationWorkspace_.ActivatePane(static_cast<size_t>(columnView_.ActivePane()));
            navigationChrome_.Refresh();
            RefreshSelectionPresentation();
            RequestRepaint();
            return 0;
        }

        case WM_MOUSEWHEEL: {
            if (inlineRename_ != nullptr) FinishInlineRename(false);
            const short delta = GET_WHEEL_DELTA_WPARAM(wParam);
            const auto shellLayout = CurrentShellLayout();
            const float viewportWidth = shellLayout.details.availableColumnWidthDip;
            const float viewportHeight = shellLayout.details.viewportHeightDip;
            if ((GET_KEYSTATE_WPARAM(wParam) & MK_SHIFT) == 0) {
                POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                ScreenToClient(hwnd_, &pt);
                const float scale = CurrentDpiScale();
                const float dipX = static_cast<float>(pt.x) / scale - shellLayout.contentRect.left;
                const float dipY = static_cast<float>(pt.y) / scale - shellLayout.contentRect.top;
                // Scroll Details Pane text preview if pointer is over Details Pane!
                if (detailsPaneVisible_ && !shellLayout.details.paneCollapsed &&
                    dipX >= shellLayout.details.detailsRect.left && dipX <= shellLayout.details.detailsRect.right) {
                    detailsPreviewScrollY_ = std::clamp(
                        detailsPreviewScrollY_ - static_cast<float>(delta) * 0.45f,
                        0.0f, detailsPreviewMaxScrollY_);
                    RequestRepaint();
                    return 0;
                }
                // Independent per-column vertical scroll!
                columnView_.ScrollVerticalAtPoint(D2D1::Point2F(dipX, dipY), scrollOffset_,
                                                  viewportWidth, -static_cast<float>(delta) / 2.0f, viewportHeight);
                RequestRepaint();
                return 0;
            }
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ScreenToClient(hwnd_, &pt);
            const float effectiveX = static_cast<float>(pt.x) / CurrentDpiScale() -
                                     shellLayout.contentRect.left;
            const uint64_t now = GetTickCount64();

            if (columnView_.IsDualPane()) {
                const float paneWidth = viewportWidth / 2.0f;
                const int pane = effectiveX < paneWidth ? 0 : 1;
                // Base the target on the currently displayed offset (the eased
                // value mid-flight, the stored offset when idle) so re-targets
                // never jump.
                const float paneScroll = pane == 0 ? scrollAnim_.Value()
                    : (scrollAnim2_.IsAnimating() ? scrollAnim2_.Value() : columnView_.ScrollOffset2());
                const float maxScroll = std::max(0.0f, columnView_.PaneContentWidth(pane) - paneWidth);
                const float newScroll = std::clamp(paneScroll - static_cast<float>(delta) / 2.0f, 0.0f, maxScroll);
                if (pane == 0) {
                    scrollAnim_.AnimateTo(newScroll, kUiAnimationDefaultMs, now);
                } else {
                    if (!scrollAnim2_.IsAnimating()) scrollAnim2_.Snap(columnView_.ScrollOffset2());
                    scrollAnim2_.AnimateTo(newScroll, kUiAnimationDefaultMs, now);
                }
            } else {
                const float maxScroll = std::max(0.0f, columnView_.ContentWidth() - viewportWidth);
                const float newScroll = std::clamp(scrollAnim_.Value() - static_cast<float>(delta) / 2.0f, 0.0f, maxScroll);
                scrollAnim_.AnimateTo(newScroll, kUiAnimationDefaultMs, now);
            }
            HandleAnimationTimer(true);
            RequestRepaint();
            return 0;
        }

        case WM_CONTEXTMENU: {
            if (storageAnalysis_.Visible()) {
                // Preserve WM_CONTEXTMENU's screen coordinates and keyboard
                // sentinel. Cancel/empty/summary clicks never open a hidden
                // browsing menu as a fallback.
                storageAnalysis_.HandleContextMenu(wParam, lParam);
                return 0;
            }
            POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (point.x == -1 && point.y == -1 && searchPanel_.Visible()) {
                RECT selected{};
                if (!searchPanel_.ActiveSelectionRect(selected)) return 0;
                point = {selected.left, selected.bottom};
            } else if (point.x == -1 && point.y == -1) {
                const auto shellLayout = CurrentShellLayout();
                const int column = columnView_.FocusedColumnIndex();
                const int item = columnView_.FocusedItemIndex();
                const float rowHeight = BrowseRowHeight();
                const float scale = CurrentDpiScale();
                point = {static_cast<LONG>((shellLayout.contentRect.left +
                                            column * ColumnView::kColumnWidth - scrollOffset_ + 24.0f) * scale + 0.5f),
                         static_cast<LONG>((shellLayout.contentRect.top +
                                            ColumnView::kBadgeHeight +
                                            static_cast<float>((std::max)(0, item)) * rowHeight + rowHeight) * scale + 0.5f)};
                ClientToScreen(hwnd_, &point);
            }
            ShowContextMenu(point);
            return 0;
        }

        case WM_KEYDOWN: {
            if (wParam == VK_ESCAPE) {
                if (searchPanel_.Visible()) {
                    HideToolWorkspaces();
                    return 0;
                }
                // Only cancel when an operation is actually outstanding; an
                // idle Escape must not claim "cancelling operation…".
                CancelFileOperations();
                return 0;
            }
            if (storageAnalysis_.Visible()) {
                storageAnalysis_.HandleTreemapKeyDown(static_cast<int>(wParam));
                return 0;
            }
            if (searchPanel_.Visible()) return 0;
            columnView_.OnKeyDown(static_cast<int>(wParam));
            if (wParam == VK_UP || wParam == VK_DOWN) {
                columnView_.EnsureFocusedItemVisible(CurrentShellLayout().details.viewportHeightDip);
            }
            ReconcileBrowseInteraction(wParam == VK_LEFT || wParam == VK_RIGHT || wParam == VK_RETURN);
            return 0;
        }

        case WM_COMMAND:
            if (searchPanel_.HandleOwnerCommand(wParam, lParam)) return 0;
            if (storageAnalysis_.HandleOwnerCommand(wParam, lParam)) return 0;
            if (commandPalette_.HandleOwnerCommand(wParam, lParam)) return 0;
            switch (LOWORD(wParam)) {
                case kMenuThemeLight: settings_.theme = ffprotocol::ThemePreference::Light; break;
                case kMenuThemeDark: settings_.theme = ffprotocol::ThemePreference::Dark; break;
                case kMenuThemeSystem: settings_.theme = ffprotocol::ThemePreference::FollowSystem; break;
                case kMenuForgetUnavailableDrive:
                    engineClient_.RequestUnavailableVolumes([this](auto records) {
                        auto owned = std::make_unique<std::vector<ffprotocol::UnavailableVolumeRecord>>(
                            std::move(records));
                        const HWND target = hwnd_.load();
                        if (target != nullptr
                            && PostMessageW(target, WM_APP_UNAVAILABLE_VOLUMES, 0,
                                            reinterpret_cast<LPARAM>(owned.get()))) {
                            owned.release();
                        }
                    });
                    return 0;
                case kMenuOperationDetails: {
                    std::wstring details;
                    for (const auto& failure : lastOperationFailures_) {
                        if (!details.empty()) details += L"\n\n";
                        details += (failure.path.empty() ? std::wstring(L"(operation)")
                                                         : ffui::NormalizeDisplayPath(failure.path)) +
                                    L"\n" + ffui::DescribeFileOperationFailure(failure.error);
                        if (!failure.details.empty()) {
                            details += L"\n" + failure.details;
                        }
                        if (FAILED(failure.cleanupError)) {
                            details += L"\nThe incomplete new file could not be removed: " +
                                       ffui::DescribeFileOperationFailure(failure.cleanupError);
                        }
                    }
                    if (!details.empty()) {
                        MessageBoxW(hwnd_, details.c_str(), L"Last operation errors", MB_OK | MB_ICONERROR);
                    } else {
                        ShowStatusNotice(L"No recent file-operation errors.");
                    }
                    return 0;
                }
                case kMenuExportDiagnostics: {
                    // settings-and-appearance 8.4: literal paths require an
                    // explicit opt-in at export time; the default bundle is
                    // aggregated/redacted. File content is excluded in both
                    // modes (the log never holds content).
                    const int optIn = MessageBoxW(hwnd_,
                        L"Include literal paths and filenames in the exported bundle?\n\n"
                        L"Yes: include literal paths (opt-in, redacted by default otherwise)\n"
                        L"No: aggregated/redacted bundle (recommended)\n\n"
                        L"File content is never included in either mode.",
                        L"Export Diagnostics Bundle", MB_YESNO | MB_ICONQUESTION);
                    const bool includeLiteralPaths = optIn == IDYES;
                    wchar_t destination[MAX_PATH]{};
                    const wchar_t* filter = L"Diagnostic bundle (*.txt)\0*.txt\0All files (*.*)\0*.*\0";
                    OPENFILENAMEW ofn{};
                    ofn.lStructSize = sizeof(ofn);
                    ofn.hwndOwner = hwnd_;
                    ofn.lpstrFilter = filter;
                    ofn.lpstrFile = destination;
                    ofn.nMaxFile = MAX_PATH;
                    ofn.lpstrDefExt = L"txt";
                    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
                    if (!GetSaveFileNameW(&ofn)) return 0;
                    const bool ok = ffprotocol::ExportDiagnosticBundle(destination, includeLiteralPaths);
                    // Distinguish an unwritable destination from a missing
                    // diagnostic log instead of reporting every failure as
                    // "no diagnostic log found".
                    std::wstring failureMessage;
                    if (!ok) {
                        if (_waccess(destination, 02) != 0) {
                            failureMessage = L"Export failed: the destination file could not be written.";
                        } else if (!ffprotocol::DiagnosticLogPath().empty() &&
                                   std::filesystem::exists(ffprotocol::DiagnosticLogPath())) {
                            failureMessage = L"Export failed: the diagnostic bundle could not be written.";
                        } else {
                            failureMessage = L"Export failed: no diagnostic log was available to export.";
                        }
                    }
                    MessageBoxW(hwnd_, ok ? L"Diagnostic bundle exported." : failureMessage.c_str(),
                                L"Export Diagnostics Bundle", MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONERROR));
                    return 0;
                }
                case kMenuResetSettings:
                    settings_ = ffprotocol::DefaultSettings();
                    SaveAndNotifySettings();
                    ApplyTheme();
                    return 0;
                default: return DefWindowProcW(hwnd, message, wParam, lParam);
            }
            SaveAndNotifySettings();
            ApplyBrowseSettings();
            // A changed Preview Limit must take effect on the current
            // selection immediately, not only on the next selection change.
            RefreshSelectionPresentation();
            ApplyTheme();
            return 0;

        case WM_CLOSE:
            if (const auto preReleaseState = FindPreReleaseState(this)) {
                preReleaseState->uiWindowClosing.store(true, std::memory_order_release);
            }
            SaveWindowGeometryAndTabs();
            quickLook_.Close();
            return DefWindowProcW(hwnd, message, wParam, lParam);

        case WM_DESTROY: {
            AppendShutdownPhase(L"wm-destroy", L"begin");
            uiaReady_ = false;
            const auto preReleaseState = FindPreReleaseState(this);
            if (preReleaseState) {
                preReleaseState->shuttingDown.store(true, std::memory_order_release);
                preReleaseState->uiWindowClosing.store(true, std::memory_order_release);
            }
            fileOperations_.CancelCurrent();
            quickLook_.Close();
            CancelAndJoinArchiveOperations();
            storageAnalysis_.DrainPendingMessages();
            for (auto& work : driveMetadataWork_) {
                if (work.valid()) {
                    work.wait();
                }
            }
            driveMetadataWork_.clear();
            for (auto& work : fileTypeWork_) {
                if (work.valid()) {
                    work.wait();
                }
            }
            fileTypeWork_.clear();
            KillTimer(hwnd, kWorkspaceSaveTimer);
            KillTimer(hwnd, kUiScrollAnimTimer);
            if (windowBgBrush_) {
                DeleteObject(windowBgBrush_);
                windowBgBrush_ = nullptr;
                windowBgBrushColor_ = CLR_INVALID;
            }
            if (inlineRenameBgBrush_) {
                DeleteObject(inlineRenameBgBrush_);
                inlineRenameBgBrush_ = nullptr;
                inlineRenameBgBrushColor_ = CLR_INVALID;
            }
            if (sidebarAutoCollapsed_) {
                navigationWorkspace_.State().sidebarCollapsed = false;
                sidebarAutoCollapsed_ = false;
            }
            navigationWorkspace_.FlushState();
            if (inlineRename_ != nullptr) FinishInlineRename(false, /*restoreFocus=*/false);
            RevokeDragDrop(hwnd);
            dropTarget_.Reset();
            fileOperations_.Stop();
            pendingPreservePriorFailures_.clear();
            if (preReleaseState) {
                std::lock_guard<std::mutex> lock(preReleaseState->mutex);
                preReleaseState->pendingQuickLook.clear();
            }
            RemovePreReleaseState(this);
            AppendShutdownPhase(L"wm-destroy-file-operations-stop", L"end");
            engineClient_.Stop();
            hwnd_ = nullptr;
            previewController_.Clear();
            AppendShutdownPhase(L"wm-destroy-preview-clear", L"end");
            DrainOwnedMessages(hwnd, WM_APP_ARCHIVE_DONE, [](const MSG& pending) {
                delete reinterpret_cast<ArchiveOperationResult*>(pending.lParam);
            });
            DrainOwnedMessages(hwnd, WM_APP_DRIVES_READY, [](const MSG& pending) {
                delete reinterpret_cast<std::vector<DriveMetadata>*>(pending.lParam);
            });
            DrainOwnedMessages(hwnd, WM_APP_FOLDER_AGGREGATE, [](const MSG& pending) {
                delete reinterpret_cast<ffprotocol::FolderAggregateResultV2Payload*>(pending.lParam);
            });
            DrainOwnedMessages(hwnd, WM_APP_UNAVAILABLE_VOLUMES, [](const MSG& pending) {
                delete reinterpret_cast<std::vector<ffprotocol::UnavailableVolumeRecord>*>(pending.lParam);
            });
            DrainOwnedMessages(hwnd, WM_APP_FORGET_VOLUME_RESULT, [](const MSG& pending) {
                delete reinterpret_cast<ffprotocol::ForgetUnavailableVolumeResultPayload*>(pending.lParam);
            });
            // semantic-uia-core-surfaces 2.5: release the app's provider
            // references; client-held elements become safe zombies via the
            // owner-lifetime token before the HWND is destroyed.
            const bool anyUiaHandedOut =
                uiaProviderHandedOut_ ||
                columnView_.HasUiaProvider() ||
                searchPanel_.HasUiaProvider() ||
                navigationSidebar_.HasUiaProvider() ||
                storageAnalysis_.HasUiaProvider();
            columnView_.ReleaseUiaProvider();
            searchPanel_.ReleaseUiaProvider();
            navigationSidebar_.ReleaseUiaProvider();
            storageAnalysis_.ReleaseUiaProviders();
            if (anyUiaHandedOut) {
                UiaDisconnectAllProviders();
            }
            AppendShutdownPhase(L"wm-destroy-providers-release", L"end");
            PostQuitMessage(0);
            return 0;
        }

        default:
            return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

} // namespace ffui
